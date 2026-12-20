// Mirror mode, dirty-page tracking backends. Design and backend order: dirty.h. Line format: docs/MIRROR_LOG_FORMAT.md.
#include "layer/mirror/dirty.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <initializer_list>
#include <mutex>
#include <new>
#include <vector>

#include "common/log.h"
#include "common/sigblock.h"

#if defined(__linux__) || defined(__APPLE__)
#include <sys/mman.h>
#include <unistd.h>
#endif
#if defined(__linux__)
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#include <unistd.h>

#include <thread>

namespace {
// Forced unwind (2026-11-18, DESIGN.md "Forced unwind"): glibc declares ioctl noexcept (__THROW), so a direct call leaves no
// call-site entry in a caller that has cleanups (scan's lock_guard), and a forced unwind started by a signal while the thread is
// inside it (Wine's quit_handler -> pthread_exit, seen in UffdAsync::scan's PAGEMAP_SCAN under Proton) makes the C++ personality
// call std::terminate. Called through a pointer the compiler cannot see through, the call may unwind: the lock is released.
using IoctlFn = int (*)(int, unsigned long, ...);
IoctlFn volatile g_ioctl = &::ioctl;
template <class... A>
int unwindable_ioctl(int fd, unsigned long req, A... a) {
    return g_ioctl(fd, req, a...);
}
}  // namespace
#endif

namespace wdb::mirror::dirty {

// ---- pure logic ----------------------------------------------------------------------------------------------------

const char* to_string(Backend b) {
    switch (b) {
        case Backend::UffdAsync: return "uffd_async";
        case Backend::UffdSync: return "uffd_sync";
        case Backend::SoftDirty: return "soft_dirty";
        case Backend::FullCopy: return "fullcopy";
        case Backend::Diff: return "diff";
    }
    return "?";
}

bool parse_backend(std::string_view s, Backend* b, bool* autosel) {
    *autosel = false;
    if (s.empty() || s == "auto") {
        *autosel = true;
        return true;
    }
    for (Backend x : {Backend::UffdAsync, Backend::UffdSync, Backend::SoftDirty, Backend::FullCopy, Backend::Diff}) {
        if (s == to_string(x)) {
            *b = x;
            return true;
        }
    }
    return false;
}

size_t page_size() {
#if defined(__linux__)
    static const size_t ps = [] {
        long v = sysconf(_SC_PAGESIZE);
        return v > 0 ? static_cast<size_t>(v) : size_t{4096};
    }();
    return ps;
#else
    return 4096;
#endif
}

bool PageBits::init(size_t npages) {
    n_ = npages;
    nwords_ = (npages + 63) / 64;
    w_.reset(new (std::nothrow) std::atomic<uint64_t>[nwords_ ? nwords_ : 1]);
    if (!w_) {
        n_ = nwords_ = 0;
        return false;
    }
    for (size_t i = 0; i < nwords_; ++i) w_[i].store(0, std::memory_order_relaxed);
    return true;
}

void PageBits::set_range(size_t first, size_t count) {
    if (first >= n_) return;
    const size_t end = std::min(n_, first + count);
    for (size_t p = first; p < end;) {
        if ((p & 63) == 0 && end - p >= 64) {
            w_[p >> 6].store(~uint64_t{0}, std::memory_order_release);  // a plain overwrite is fine: the word becomes all set
            p += 64;
        } else {
            set(p);
            ++p;
        }
    }
}

size_t PageBits::count() const {
    size_t c = 0;
    for (size_t wi = 0; wi < nwords_; ++wi) c += static_cast<size_t>(__builtin_popcountll(w_[wi].load(std::memory_order_acquire)));
    return c;
}

PageSpan pages_for_range(uint64_t off, uint64_t size, uint64_t alloc_size, size_t page) {
    PageSpan s;
    if (off >= alloc_size || size == 0 || page == 0) return s;
    uint64_t end = (size == ~uint64_t{0} || size > alloc_size - off) ? alloc_size : off + size;
    s.first = static_cast<size_t>(off / page);
    s.count = static_cast<size_t>((end + page - 1) / page) - s.first;
    return s;
}

ByteRun bytes_for_pages(size_t first, size_t count, uint64_t alloc_size, size_t page) {
    ByteRun r;
    const uint64_t off = static_cast<uint64_t>(first) * page;
    if (off >= alloc_size || count == 0) return r;
    r.off = off;
    r.len = std::min<uint64_t>(static_cast<uint64_t>(count) * page, alloc_size - off);
    return r;
}

bool pagemap_entry_dirty(uint64_t entry) {
    constexpr uint64_t kSoftDirty = uint64_t{1} << 55, kSwapped = uint64_t{1} << 62, kPresent = uint64_t{1} << 63;
    return (entry & kSoftDirty) && (entry & (kPresent | kSwapped));
}

size_t candidate_chain(bool requested_auto, Backend requested, Backend out[5]) {
    size_t n = 0;
    if (!requested_auto && requested == Backend::Diff) {
        out[n++] = Backend::Diff;
        out[n++] = Backend::FullCopy;
        return n;
    }
    const unsigned start = requested_auto ? 0u : static_cast<unsigned>(requested);
    for (unsigned i = start; i <= static_cast<unsigned>(Backend::FullCopy); ++i) {
        // soft_dirty loses a write that lands between its pagemap scan and its clear_refs, so it is never a fall-back and
        // never part of auto: it is used only when it is the explicit request.
        if (static_cast<Backend>(i) == Backend::SoftDirty && (requested_auto || requested != Backend::SoftDirty)) continue;
        out[n++] = static_cast<Backend>(i);
    }
    return n;
}

// ---- backends ------------------------------------------------------------------------------------------------------

namespace {

std::string tok(std::string s) {  // one token of the log grammar
    for (char& c : s)
        if (c == ' ' || c == '"' || c == '\t' || c == '\n') c = '_';
    return s;
}

// The ranges of a tracker plus the lock that serialises add / remove / scan (and, for uffd_sync, the fault handler).
class BaseTracker : public Tracker {
public:
    Range* add(uint8_t* base, size_t len, std::string* err) override {
        const size_t ps = page_size();
        if (!base || len == 0 || (reinterpret_cast<uintptr_t>(base) % ps) || (len % ps)) {
            *err = "range not page-aligned";
            return nullptr;
        }
        auto r = std::make_unique<Range>();
        r->base = base;
        r->len = len;
        r->npages = len / ps;
        if (!r->pending.init(r->npages)) {
            *err = "out of memory (bitmap)";
            return nullptr;
        }
        std::lock_guard<std::mutex> lk(mu_);
        // Ranges never overlap (the uffd_sync handler attributes a fault to the first range containing it): a stale range at a
        // reused address would otherwise take the new range's faults.
        for (const Range* o : ranges_) {
            if (base < o->base + o->len && o->base < base + len) {
                *err = "overlaps a tracked range";
                return nullptr;
            }
        }
        if (!arm(*r, err)) return nullptr;
        ranges_.push_back(r.get());
        return r.release();
    }
    void remove(Range* r) override {
        if (!r) return;
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto it = std::find(ranges_.begin(), ranges_.end(), r);
            if (it != ranges_.end()) ranges_.erase(it);
            disarm(*r);
        }
        delete r;
    }

protected:
    virtual bool arm(Range&, std::string*) { return true; }
    virtual void disarm(Range&) {}
    std::mutex mu_;
    std::vector<Range*> ranges_;
};

// ---- fullcopy ----
class FullCopy final : public BaseTracker {
public:
    Backend backend() const override { return Backend::FullCopy; }
    bool scan(std::string*) override {
        std::lock_guard<std::mutex> lk(mu_);
        for (Range* r : ranges_)
            if (r->active.load(std::memory_order_acquire)) r->pending.set_all();
        return true;
    }
};

// ---- diff (testing) ----
#if defined(__linux__) || defined(__APPLE__)
class Diff final : public BaseTracker {
public:
    Backend backend() const override { return Backend::Diff; }
    bool scan(std::string*) override {
        std::lock_guard<std::mutex> lk(mu_);
        const size_t ps = page_size();
        for (Range* r : ranges_) {
            if (!r->active.load(std::memory_order_acquire)) continue;
            uint8_t* twin = static_cast<uint8_t*>(r->priv);
            for (size_t i = 0; i < r->npages; ++i) {
                uint8_t* live = r->base + i * ps;
                if (std::memcmp(live, twin + i * ps, ps) == 0) continue;
                r->pending.set(i);
                std::memcpy(twin + i * ps, live, ps);  // a write racing this copy is caught by the next scan
            }
        }
        return true;
    }

protected:
    bool arm(Range& r, std::string* err) override {
        void* t = mmap(nullptr, r.len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (t == MAP_FAILED) {
            *err = "mmap(twin)";
            return false;
        }
        r.priv = t;
        return true;
    }
    void disarm(Range& r) override {
        if (r.priv) munmap(r.priv, r.len);
        r.priv = nullptr;
    }
};
#endif

#if defined(__linux__)

// ---- kernel ABI (declared locally, same as tools/probes/uffd_probe/uffd_probe.cpp) ---------------------------------

#ifdef SYS_userfaultfd
constexpr long kSysUserfaultfd = SYS_userfaultfd;
#elif defined(__x86_64__)
constexpr long kSysUserfaultfd = 323;
#elif defined(__aarch64__)
constexpr long kSysUserfaultfd = 282;
#else
constexpr long kSysUserfaultfd = -1;
#endif

constexpr uint64_t kUffdApi = 0xAA;
constexpr int kUffdUserModeOnly = 1;

constexpr uint64_t kFeatPagefaultFlagWp = 1ull << 0;
constexpr uint64_t kFeatWpUnpopulated = 1ull << 13;
constexpr uint64_t kFeatWpAsync = 1ull << 15;

constexpr uint64_t kRegisterModeWp = 1ull << 1;
constexpr uint64_t kWpModeWp = 1ull << 0;
constexpr unsigned kIoctlBitWriteprotect = 0x06;

constexpr uint8_t kEventPagefault = 0x12;
constexpr uint64_t kPagefaultFlagWp = 1ull << 1;

struct UffdioApi { uint64_t api, features, ioctls; };
struct UffdioRange { uint64_t start, len; };
struct UffdioRegister { UffdioRange range; uint64_t mode, ioctls; };
struct UffdioWriteprotect { UffdioRange range; uint64_t mode; };
struct UffdMsg {
    uint8_t event, r1;
    uint16_t r2;
    uint32_t r3;
    uint64_t flags, address, pad;  // arg.pagefault {flags, address, feat.ptid}
};
static_assert(sizeof(UffdMsg) == 32, "uffd_msg is 32 bytes");

constexpr unsigned long kIocApi = static_cast<unsigned long>(_IOWR(0xAA, 0x3F, UffdioApi));
constexpr unsigned long kIocRegister = static_cast<unsigned long>(_IOWR(0xAA, 0x00, UffdioRegister));
constexpr unsigned long kIocUnregister = static_cast<unsigned long>(_IOR(0xAA, 0x01, UffdioRange));
constexpr unsigned long kIocWriteprotect = static_cast<unsigned long>(_IOWR(0xAA, 0x06, UffdioWriteprotect));
constexpr unsigned long kIocNew = static_cast<unsigned long>(_IO(0xAA, 0x00));  // USERFAULTFD_IOC_NEW (/dev/userfaultfd)

struct PageRegion { uint64_t start, end, categories; };
struct PmScanArg {
    uint64_t size, flags, start, end, walk_end, vec, vec_len, max_pages;
    uint64_t category_inverted, category_mask, category_anyof_mask, return_mask;
};
constexpr unsigned long kIocPagemapScan = static_cast<unsigned long>(_IOWR('f', 16, PmScanArg));
constexpr uint64_t kPmScanWpMatching = 1ull << 0;
constexpr uint64_t kPmScanCheckWpAsync = 1ull << 1;
constexpr uint64_t kPageIsWritten = 1ull << 1;

enum class Flavour { UserMode, Full, DevNode };
const char* flavour_name(Flavour f) {
    switch (f) {
        case Flavour::UserMode: return "usermode";
        case Flavour::Full: return "full";
        case Flavour::DevNode: return "devnode";
    }
    return "?";
}

struct OpenResult { int fd; int err; };
OpenResult open_uffd(Flavour f) {
    const int base_flags = O_CLOEXEC | O_NONBLOCK;
    if (f == Flavour::UserMode || f == Flavour::Full) {
        if (kSysUserfaultfd < 0) return {-1, ENOSYS};
        const long fd = syscall(kSysUserfaultfd, base_flags | (f == Flavour::UserMode ? kUffdUserModeOnly : 0));
        return {static_cast<int>(fd), fd < 0 ? errno : 0};
    }
    const int dev = open("/dev/userfaultfd", O_RDWR | O_CLOEXEC);
    if (dev < 0) return {-1, errno};
    const int fd = unwindable_ioctl(dev, kIocNew, base_flags);
    const int e = fd < 0 ? errno : 0;
    close(dev);
    return {fd, e};
}

// The UFFDIO_API handshake with `features`; closes the fd and returns -1 + *err on failure.
int open_with_features(Flavour f, uint64_t features, uint64_t* got, std::string* err) {
    const OpenResult o = open_uffd(f);
    if (o.fd < 0) {
        *err = std::string("open(") + flavour_name(f) + "):" + tok(std::strerror(o.err));
        return -1;
    }
    UffdioApi api{kUffdApi, features, 0};
    if (unwindable_ioctl(o.fd, kIocApi, &api) < 0) {
        *err = std::string("api(") + flavour_name(f) + "):" + tok(std::strerror(errno));
        close(o.fd);
        return -1;
    }
    *got = api.features;
    return o.fd;
}

// Opens the first flavour of `order` whose handshake accepts `features`.
int open_first(const Flavour* order, size_t n, uint64_t features, Flavour* used, uint64_t* got, std::string* err) {
    std::string all;
    for (size_t i = 0; i < n; ++i) {
        std::string e;
        const int fd = open_with_features(order[i], features, got, &e);
        if (fd >= 0) {
            *used = order[i];
            return fd;
        }
        all += (all.empty() ? "" : "/") + e;
    }
    *err = all;
    return -1;
}

bool uffd_register(int fd, const Range& r, std::string* err) {
    UffdioRegister reg{{reinterpret_cast<uint64_t>(r.base), r.len}, kRegisterModeWp, 0};
    if (unwindable_ioctl(fd, kIocRegister, &reg) < 0) {
        *err = std::string("register:") + tok(std::strerror(errno));
        return false;
    }
    if (!(reg.ioctls & (1ull << kIoctlBitWriteprotect))) {
        *err = "register:no_writeprotect_ioctl";
        unwindable_ioctl(fd, kIocUnregister, &reg.range);
        return false;
    }
    return true;
}
bool uffd_wp(int fd, uint64_t start, uint64_t len, bool protect) {
    UffdioWriteprotect w{{start, len}, protect ? kWpModeWp : 0};
    return unwindable_ioctl(fd, kIocWriteprotect, &w) == 0;
}

// ---- uffd async ----
class UffdAsync final : public BaseTracker {
public:
    ~UffdAsync() override {
        if (pm_ >= 0) close(pm_);
        if (fd_ >= 0) close(fd_);
    }
    bool init(std::string* err) {
        static const Flavour order[] = {Flavour::UserMode, Flavour::Full, Flavour::DevNode};  // async delivers no fault: the least privileged first
        uint64_t got = 0;
        fd_ = open_first(order, 3, kFeatPagefaultFlagWp | kFeatWpAsync | kFeatWpUnpopulated, &fl_, &got, err);
        if (fd_ < 0) return false;
        pm_ = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
        if (pm_ < 0) {
            *err = std::string("open_pagemap:") + tok(std::strerror(errno));
            return false;
        }
        // PAGEMAP_SCAN support is established by the self-test (the ioctl needs a registered async range to be probed).
        return true;
    }
    Backend backend() const override { return Backend::UffdAsync; }
    const char* flavour() const override { return flavour_name(fl_); }
    bool scan(std::string* err) override {
        std::lock_guard<std::mutex> lk(mu_);
        const size_t ps = page_size();
        for (Range* r : ranges_) {
            if (!r->active.load(std::memory_order_acquire)) continue;
            const uint64_t base = reinterpret_cast<uint64_t>(r->base), end = base + r->len;
            uint64_t cur = base;
            while (cur < end) {
                PmScanArg a{};
                a.size = sizeof a;
                a.flags = kPmScanWpMatching | kPmScanCheckWpAsync;
                a.start = cur;
                a.end = end;
                a.vec = reinterpret_cast<uint64_t>(regions_);
                a.vec_len = kRegions;
                a.category_mask = kPageIsWritten;
                a.return_mask = kPageIsWritten;
                const long n = unwindable_ioctl(pm_, kIocPagemapScan, &a);
                if (n < 0) {
                    *err = std::string("pagemap_scan:") + tok(std::strerror(errno));
                    return false;
                }
                for (long i = 0; i < n; ++i) {
                    const PageRegion& pr = regions_[i];
                    r->pending.set_range(static_cast<size_t>((pr.start - base) / ps), static_cast<size_t>((pr.end - pr.start) / ps));
                }
                if (a.walk_end <= cur) {
                    *err = "pagemap_scan:no_progress";
                    return false;
                }
                cur = a.walk_end;
            }
        }
        return true;
    }

protected:
    bool arm(Range& r, std::string* err) override {
        if (!uffd_register(fd_, r, err)) return false;
        if (!uffd_wp(fd_, reinterpret_cast<uint64_t>(r.base), r.len, true)) {
            *err = std::string("writeprotect:") + tok(std::strerror(errno));
            UffdioRange rg{reinterpret_cast<uint64_t>(r.base), r.len};
            unwindable_ioctl(fd_, kIocUnregister, &rg);
            return false;
        }
        return true;
    }
    void disarm(Range& r) override {
        UffdioRange rg{reinterpret_cast<uint64_t>(r.base), r.len};
        unwindable_ioctl(fd_, kIocUnregister, &rg);
    }

private:
    static constexpr size_t kRegions = 512;
    int fd_ = -1, pm_ = -1;
    Flavour fl_ = Flavour::UserMode;
    PageRegion regions_[kRegions];  // scratch, used under mu_
};

// ---- uffd sync ----
struct SyncPriv {
    PageBits faults;  // set by the handler thread
};

class UffdSync final : public BaseTracker {
public:
    ~UffdSync() override { stop(); }
    bool init(bool strict, std::string* err) {
        static const Flavour order_open[] = {Flavour::DevNode, Flavour::Full, Flavour::UserMode};
        const size_t n = strict ? 2 : 3;
        uint64_t got = 0;
        // Prefer WP_UNPOPULATED (the first write to a never-touched page is then tracked); without it add() prefaults.
        std::string e1, e2;
        fd_ = open_first(order_open, n, kFeatPagefaultFlagWp | kFeatWpUnpopulated, &fl_, &got, &e1);
        if (fd_ < 0) fd_ = open_first(order_open, n, kFeatPagefaultFlagWp, &fl_, &got, &e2);
        if (fd_ < 0) {
            *err = e2.empty() ? e1 : e2;
            if (strict && n == 2) *err += "/usermode_refused(read(2)_into_a_protected_page_would_fail_with_EFAULT)";
            return false;
        }
        unpopulated_ = (got & kFeatWpUnpopulated) != 0;
        try {
            BlockAllSignals block;  // the handler is born with all but the fault signals blocked (common/sigblock.h)
            th_ = std::thread([this] { run(); });
        } catch (...) {
            *err = "handler_thread";
            return false;
        }
        running_ = true;
        return true;
    }
    Backend backend() const override { return Backend::UffdSync; }
    const char* flavour() const override { return flavour_name(fl_); }
    bool user_mode_only() const { return fl_ == Flavour::UserMode; }
    void shutdown() { stop(); }

    // Re-arms the pages the handler recorded. The whole pass holds mu_, which the handler needs to record and un-protect
    // a page: a write cannot slip between "take the bit" and "protect the page".
    bool scan(std::string* err) override {
        std::lock_guard<std::mutex> lk(mu_);
        const size_t ps = page_size();
        for (Range* r : ranges_) {
            if (!r->active.load(std::memory_order_acquire)) continue;
            SyncPriv* sp = static_cast<SyncPriv*>(r->priv);
            bool ok = true;
            sp->faults.take_runs([&](size_t first, size_t count) {
                r->pending.set_range(first, count);
                if (!uffd_wp(fd_, reinterpret_cast<uint64_t>(r->base) + first * ps, count * ps, true)) ok = false;
            });
            if (!ok) {
                *err = std::string("writeprotect:") + tok(std::strerror(errno));
                return false;
            }
        }
        return true;
    }
    uint64_t faults() const { return faults_.load(std::memory_order_relaxed); }

protected:
    bool arm(Range& r, std::string* err) override {
        auto sp = std::make_unique<SyncPriv>();
        if (!sp->faults.init(r.npages)) {
            *err = "out of memory (bitmap)";
            return false;
        }
        if (!unpopulated_) {  // without WP_UNPOPULATED only populated pages can be protected: map the zero page everywhere
            const size_t ps = page_size();
            for (size_t i = 0; i < r.len; i += ps) (void)*reinterpret_cast<volatile uint8_t*>(r.base + i);
        }
        if (!uffd_register(fd_, r, err)) return false;
        if (!uffd_wp(fd_, reinterpret_cast<uint64_t>(r.base), r.len, true)) {
            *err = std::string("writeprotect:") + tok(std::strerror(errno));
            UffdioRange rg{reinterpret_cast<uint64_t>(r.base), r.len};
            unwindable_ioctl(fd_, kIocUnregister, &rg);
            return false;
        }
        r.priv = sp.release();
        return true;
    }
    void disarm(Range& r) override {
        UffdioRange rg{reinterpret_cast<uint64_t>(r.base), r.len};
        unwindable_ioctl(fd_, kIocUnregister, &rg);  // also wakes any thread still waiting on a fault in the range
        delete static_cast<SyncPriv*>(r.priv);
        r.priv = nullptr;
    }

private:
    void stop() {
        if (running_) {
            stop_.store(true, std::memory_order_release);
            th_.join();  // the loop polls with a 20 ms timeout
            running_ = false;
        }
        if (fd_ >= 0) {
            close(fd_);
            fd_ = -1;
        }
    }
    void run() {
        pthread_setname_np(pthread_self(), "wdb-uffd");
        const size_t ps = page_size();
        UffdMsg msgs[32];
        pollfd pfd{fd_, POLLIN, 0};
        while (!stop_.load(std::memory_order_acquire)) {
            if (poll(&pfd, 1, 20) <= 0) continue;
            const ssize_t n = read(fd_, msgs, sizeof msgs);
            if (n <= 0) continue;
            std::lock_guard<std::mutex> lk(mu_);
            for (size_t i = 0; i < static_cast<size_t>(n) / sizeof(UffdMsg); ++i) {
                const UffdMsg& m = msgs[i];
                if (m.event != kEventPagefault) continue;
                const uint64_t a = m.address & ~(static_cast<uint64_t>(ps) - 1);
                if (m.flags & kPagefaultFlagWp) {
                    for (Range* r : ranges_) {
                        const uint64_t base = reinterpret_cast<uint64_t>(r->base);
                        if (a >= base && a < base + r->len) {
                            static_cast<SyncPriv*>(r->priv)->faults.set(static_cast<size_t>((a - base) / ps));
                            break;
                        }
                    }
                }
                faults_.fetch_add(1, std::memory_order_relaxed);
                uffd_wp(fd_, a, ps, false);  // un-protect and wake the faulting thread (always, even for an unknown page)
            }
        }
    }
    int fd_ = -1;
    Flavour fl_ = Flavour::Full;
    bool unpopulated_ = false, running_ = false;
    std::thread th_;
    std::atomic<bool> stop_{false};
    std::atomic<uint64_t> faults_{0};
};

// ---- soft-dirty ----
class SoftDirty final : public BaseTracker {
public:
    ~SoftDirty() override {
        if (cr_ >= 0) close(cr_);
        if (pm_ >= 0) close(pm_);
    }
    bool init(std::string* err) {
        pm_ = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
        if (pm_ < 0) {
            *err = std::string("open_pagemap:") + tok(std::strerror(errno));
            return false;
        }
        cr_ = open("/proc/self/clear_refs", O_WRONLY | O_CLOEXEC);
        if (cr_ < 0) {
            *err = std::string("open_clear_refs:") + tok(std::strerror(errno));
            return false;
        }
        return true;
    }
    Backend backend() const override { return Backend::SoftDirty; }
    // Every active range is read first; clear_refs (process-wide) is written once, after the last range.
    bool scan(std::string* err) override {
        std::lock_guard<std::mutex> lk(mu_);
        bool any = false;
        const size_t ps = page_size();
        for (Range* r : ranges_) {
            if (!r->active.load(std::memory_order_acquire)) continue;
            any = true;
            size_t done = 0;
            while (done < r->npages) {
                const size_t n = std::min(kChunk, r->npages - done);
                const off_t off = static_cast<off_t>((reinterpret_cast<uintptr_t>(r->base) / ps + done) * sizeof(uint64_t));
                const ssize_t got = pread(pm_, entries_, n * sizeof(uint64_t), off);
                if (got != static_cast<ssize_t>(n * sizeof(uint64_t))) {
                    *err = std::string("pagemap_read:") + tok(got < 0 ? std::strerror(errno) : "short_read");
                    return false;
                }
                for (size_t i = 0; i < n; ++i)
                    if (pagemap_entry_dirty(entries_[i])) r->pending.set(done + i);
                done += n;
            }
        }
        if (any && write(cr_, "4", 1) != 1) {
            *err = std::string("clear_refs:") + tok(std::strerror(errno));
            return false;
        }
        return true;
    }

private:
    static constexpr size_t kChunk = 4096;
    int cr_ = -1, pm_ = -1;
    uint64_t entries_[kChunk];  // scratch, used under mu_
};

#endif  // __linux__

std::unique_ptr<Tracker> make_tracker_impl(Backend b, bool sync_strict, std::string* err) {
    switch (b) {
        case Backend::FullCopy: return std::make_unique<FullCopy>();
        case Backend::Diff:
#if defined(__linux__) || defined(__APPLE__)
            return std::make_unique<Diff>();
#else
            break;
#endif
#if defined(__linux__)
        case Backend::UffdAsync: {
            auto t = std::make_unique<UffdAsync>();
            if (!t->init(err)) return nullptr;
            return t;
        }
        case Backend::UffdSync: {
            auto t = std::make_unique<UffdSync>();
            if (!t->init(sync_strict, err)) return nullptr;
            return t;
        }
        case Backend::SoftDirty: {
            auto t = std::make_unique<SoftDirty>();
            if (!t->init(err)) return nullptr;
            return t;
        }
#else
        default: break;
#endif
    }
    (void)sync_strict;
    *err = "not_linux";
    return nullptr;
}

}  // namespace

std::unique_ptr<Tracker> make_tracker(Backend b, bool sync_strict, std::string* err) { return make_tracker_impl(b, sync_strict, err); }

bool self_test(Tracker& t, std::string* why) {
#if defined(__linux__) || defined(__APPLE__)
    if (t.backend() == Backend::FullCopy) return true;
    const size_t ps = page_size();
    constexpr size_t kPages = 16;
    void* mem = mmap(nullptr, kPages * ps, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) {
        *why = "selftest_mmap";
        return false;
    }
#ifdef MADV_NOHUGEPAGE
    madvise(mem, kPages * ps, MADV_NOHUGEPAGE);
#endif
    uint8_t* base = static_cast<uint8_t*>(mem);
    bool ok = false;
    std::string err;
    Range* r = t.add(base, kPages * ps, &err);
    if (!r) {
        *why = "add:" + err;
    } else {
        r->active.store(true, std::memory_order_release);
        uint8_t stamp = 0;  // every write stores a new value (the diff backend only sees changes; a same-value write needs no copy)
        auto touch = [&](size_t page) { *reinterpret_cast<volatile uint8_t*>(base + page * ps + 7) = ++stamp; };
        auto expect = [&](std::initializer_list<size_t> pages, const char* step) -> bool {
            if (!t.scan(&err)) {
                *why = std::string("scan(") + step + "):" + err;
                return false;
            }
            std::vector<size_t> got;
            r->pending.take_runs([&](size_t first, size_t n) {
                for (size_t i = 0; i < n; ++i) got.push_back(first + i);
            });
            std::vector<size_t> want(pages);
            if (got != want) {
                std::string g, w;
                for (size_t p : got) g += (g.empty() ? "" : ",") + std::to_string(p);
                for (size_t p : want) w += (w.empty() ? "" : ",") + std::to_string(p);
                *why = std::string("selftest(") + step + "):got=[" + g + "]:want=[" + w + "]";
                return false;
            }
            return true;
        };
        touch(1);
        touch(5);
        touch(5);
        ok = expect({1, 5}, "first") && expect({}, "idle");
        if (ok) {
            touch(3);
            touch(1);  // a re-write of an already reported page must be reported again
            ok = expect({1, 3}, "rearm");
        }
        t.remove(r);
    }
    munmap(mem, kPages * ps);
    return ok;
#else
    (void)t;
    *why = "not_linux";
    return false;
#endif
}

// ---- selection and the shared tracker ----------------------------------------------------------------------------------

namespace {
std::mutex g_sel_mu;
std::optional<Selection> g_sel;
// to_string(g_sel->backend), a static literal, published once g_sel is set. Trivially destructible: a detached HUD
// sampler may read it during static destruction, after g_sel is gone.
std::atomic<const char*> g_sel_name{nullptr};

std::mutex g_tr_mu;
std::unique_ptr<Tracker> g_tracker;
int g_refs = 0;
}  // namespace

const char* selected_backend_name() { return g_sel_name.load(std::memory_order_acquire); }

const Selection& select_backend(std::string_view knob) {
    std::lock_guard<std::mutex> lk(g_sel_mu);
    if (g_sel) return *g_sel;
    Selection s;
    Backend req = Backend::FullCopy;
    bool autosel = true;
    if (!parse_backend(knob, &req, &autosel)) {
        WDB_LOG_WARN("mirror: WDB_DIRTY='%.*s' is not auto|uffd_async|uffd_sync|soft_dirty|fullcopy; using auto", static_cast<int>(knob.size()), knob.data());
        autosel = true;
    }
    s.requested_auto = autosel;
    s.requested = autosel ? Backend::UffdAsync : req;
    s.sync_strict = autosel;
    Backend chain[5];
    const size_t n = candidate_chain(autosel, req, chain);
    bool found = false;
    for (size_t i = 0; i < n && !found; ++i) {
        std::string err;
        std::unique_ptr<Tracker> t = make_tracker(chain[i], s.sync_strict, &err);
        bool ok = t != nullptr;
        if (ok) ok = self_test(*t, &err);
        if (ok) {
            s.backend = chain[i];
            s.flavour = t->flavour();
            found = true;
        } else {
            s.tried += (s.tried.empty() ? "" : ",") + std::string(to_string(chain[i])) + ":" + tok(err);
        }
    }
    if (!found) s.backend = Backend::FullCopy;  // cannot happen: fullcopy always builds
    s.as_requested = autosel || s.backend == req;
    std::string kernel = "-";
#if defined(__linux__)
    utsname u;
    if (uname(&u) == 0) kernel = tok(u.release);
#endif
    WDB_LOG_INFO("MIRROR_DIRTY backend=%s requested=%s as_requested=%d flavour=%s page_size=%zu kernel=%s tried=%s", to_string(s.backend),
                 autosel ? "auto" : to_string(req), s.as_requested ? 1 : 0, s.flavour.c_str(), page_size(), kernel.c_str(), s.tried.empty() ? "-" : s.tried.c_str());
    if (!s.as_requested) WDB_LOG_WARN("MIRROR_DIRTY requested backend %s is unavailable here (%s); using %s", to_string(req), s.tried.c_str(), to_string(s.backend));
    if (s.backend == Backend::SoftDirty)
        WDB_LOG_WARN("MIRROR_DIRTY soft_dirty was requested explicitly and is racy: a write that lands between the pagemap scan and clear_refs is lost "
                     "(and vkd3d-proton writes upload heaps concurrently with submits), so B can miss data; use uffd_async or uffd_sync for anything but diagnosis");
    g_sel = std::move(s);
    g_sel_name.store(to_string(g_sel->backend), std::memory_order_release);
    return *g_sel;
}

Tracker* acquire(std::string_view knob) {
    const Selection& s = select_backend(knob);
    std::lock_guard<std::mutex> lk(g_tr_mu);
    if (!g_tracker) {
        std::string err;
        g_tracker = make_tracker(s.backend, s.sync_strict, &err);
        if (!g_tracker) {
            WDB_LOG_ERROR("MIRROR_DIRTY backend=%s could not be recreated (%s); using fullcopy", to_string(s.backend), err.c_str());
            g_tracker = make_tracker(Backend::FullCopy, true, &err);
        }
    }
    if (g_tracker) ++g_refs;
    return g_tracker.get();
}

void release() {
    std::unique_ptr<Tracker> dead;
    {
        std::lock_guard<std::mutex> lk(g_tr_mu);
        if (g_refs > 0 && --g_refs == 0) dead = std::move(g_tracker);
    }
    // destroyed outside the lock: the uffd handler thread is stopped and joined by the destructor (bounded: 20 ms poll)
}

}  // namespace wdb::mirror::dirty
