// uffd_probe: decides which dirty-page tracking path WDB can use for host-visible memory
// shadowing as a fallback to dma-buf shared system memory. Linux only; no dependencies
// beyond glibc. Runs on the host and inside the Steam Linux Runtime (pressure-vessel).
//
// Every sub-test runs in a forked child so a hang (killed by the parent's deadline) or a
// crash cannot stop the rest of the run. Results are key=value lines (stdout and a file),
// followed by a '#'-prefixed human summary and the RECOMMENDED_PATH verdict.
//
// The kernel interfaces (userfaultfd, PAGEMAP_SCAN) are declared locally under k* names, so
// the build does not depend on how old the SDK's kernel headers are.
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <exception>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "probe_logic.h"

extern char** environ;

using namespace uffdprobe;

namespace {

// ---- kernel ABI (declared locally) --------------------------------------------------------

#ifdef SYS_userfaultfd
constexpr long kSysUserfaultfd = SYS_userfaultfd;
#elif defined(__x86_64__)
constexpr long kSysUserfaultfd = 323;
#elif defined(__aarch64__)
constexpr long kSysUserfaultfd = 282;
#else
#error "unknown userfaultfd syscall number"
#endif

constexpr uint64_t kUffdApi = 0xAA;
constexpr int kUffdUserModeOnly = 1;

constexpr uint64_t kFeatPagefaultFlagWp = 1ull << 0;
constexpr uint64_t kFeatWpHugetlbfsShmem = 1ull << 12;
constexpr uint64_t kFeatWpUnpopulated = 1ull << 13;
constexpr uint64_t kFeatWpAsync = 1ull << 15;

constexpr uint64_t kRegisterModeWp = 1ull << 1;
constexpr uint64_t kWpModeWp = 1ull << 0;

constexpr uint8_t kEventPagefault = 0x12;
constexpr uint64_t kPagefaultFlagWp = 1ull << 1;

// Bit numbers of the ioctls the kernel reports (1 << n).
constexpr unsigned kIoctlBitApi = 0x3F, kIoctlBitRegister = 0x00, kIoctlBitUnregister = 0x01,
                   kIoctlBitWake = 0x02, kIoctlBitCopy = 0x03, kIoctlBitZeropage = 0x04,
                   kIoctlBitWriteprotect = 0x06, kIoctlBitContinue = 0x07, kIoctlBitPoison = 0x08;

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
constexpr unsigned long kIocWriteprotect = static_cast<unsigned long>(_IOWR(0xAA, 0x06, UffdioWriteprotect));
constexpr unsigned long kIocNew = static_cast<unsigned long>(_IO(0xAA, 0x00));  // USERFAULTFD_IOC_NEW

struct PageRegion { uint64_t start, end, categories; };
struct PmScanArg {
    uint64_t size, flags, start, end, walk_end, vec, vec_len, max_pages;
    uint64_t category_inverted, category_mask, category_anyof_mask, return_mask;
};
constexpr unsigned long kIocPagemapScan = static_cast<unsigned long>(_IOWR('f', 16, PmScanArg));
constexpr uint64_t kPmScanWpMatching = 1ull << 0;
constexpr uint64_t kPmScanCheckWpAsync = 1ull << 1;
constexpr uint64_t kPageIsWritten = 1ull << 1;

constexpr uint64_t kPmSoftDirty = 1ull << 55;
constexpr uint64_t kPmUffdWp = 1ull << 57;
constexpr uint64_t kPmPresent = 1ull << 63;

constexpr size_t kPage = 4096;
constexpr size_t kMiB = 1024 * 1024;

// ---- small helpers ------------------------------------------------------------------------

uint64_t now_ns() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}

std::string read_file(const char* path, size_t max = 65536) {
    std::string out;
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return out;
    char buf[4096];
    for (;;) {
        const ssize_t n = read(fd, buf, sizeof buf);
        if (n <= 0) break;
        out.append(buf, static_cast<size_t>(n));
        if (out.size() >= max) break;
    }
    close(fd);
    return out;
}

std::string trim(std::string s) {
    while (!s.empty() && (s.back() == '\n' || s.back() == ' ' || s.back() == '\t')) s.pop_back();
    return s;
}

std::string errstr(int e) {
    return std::string(errno_name(e)) + "(" + std::to_string(e) + ")";
}

// ---- reporting ----------------------------------------------------------------------------

class Report {
public:
    bool open_file(const std::string& dir) {
        mkdir(dir.c_str(), 0755);
        char ts[32];
        const std::time_t t = std::time(nullptr);
        std::tm tm{};
        localtime_r(&t, &tm);
        std::strftime(ts, sizeof ts, "%Y%m%d-%H%M%S", &tm);
        path_ = dir;
        if (!path_.empty() && path_.back() != '/') path_ += '/';
        path_ += std::string("uffd_probe-") + ts + "-" + std::to_string(getpid()) + ".txt";
        f_ = std::fopen(path_.c_str(), "w");
        return f_ != nullptr;
    }
    ~Report() { if (f_) std::fclose(f_); }
    const std::string& path() const { return path_; }

    void kv(const std::string& k, const std::string& v) {
        const std::string line = kv_line(k, v);
        vals_[sanitise_key(k)] = v;
        put(line);
    }
    __attribute__((format(printf, 2, 3))) void human(const char* fmt, ...) {
        char buf[1024];
        va_list ap;
        va_start(ap, fmt);
        std::vsnprintf(buf, sizeof buf, fmt, ap);
        va_end(ap);
        put(std::string("# ") + buf + "\n");
    }
    bool has(const std::string& k) const { return vals_.count(k) != 0; }
    std::string get(const std::string& k, const std::string& def = "") const {
        const auto it = vals_.find(k);
        return it == vals_.end() ? def : it->second;
    }
    bool is1(const std::string& k) const { return get(k) == "1"; }
    double num(const std::string& k) const {
        const auto it = vals_.find(k);
        if (it == vals_.end() || it->second.empty()) return std::numeric_limits<double>::quiet_NaN();
        return std::strtod(it->second.c_str(), nullptr);
    }

private:
    void put(const std::string& s) {
        std::fputs(s.c_str(), stdout);
        std::fflush(stdout);
        if (f_) { std::fputs(s.c_str(), f_); std::fflush(f_); }
    }
    std::FILE* f_ = nullptr;
    std::string path_;
    std::map<std::string, std::string> vals_;
};

// Writes prefixed key=value records either to the parent's Report or, in a child, to the pipe.
class Emit {
public:
    Emit(Report* rep, int fd, std::string prefix) : rep_(rep), fd_(fd), prefix_(std::move(prefix)) {}
    void s(const std::string& k, const std::string& v) {
        const std::string key = prefix_.empty() ? k : prefix_ + "." + k;
        if (fd_ >= 0) {
            const std::string line = kv_line(key, v);
            size_t off = 0;
            while (off < line.size()) {
                const ssize_t n = write(fd_, line.data() + off, line.size() - off);
                if (n <= 0) break;
                off += static_cast<size_t>(n);
            }
        } else if (rep_) {
            rep_->kv(key, v);
        }
    }
    void i(const std::string& k, int64_t v) { s(k, std::to_string(v)); }
    void u(const std::string& k, uint64_t v) { s(k, std::to_string(v)); }
    void d(const std::string& k, double v, int prec = 3) { s(k, fmt_double(v, prec)); }
    void b(const std::string& k, bool v) { s(k, v ? "1" : "0"); }

private:
    Report* rep_;
    int fd_;
    std::string prefix_;
};

enum class Outcome { Pass = 0, Fail = 1, Skip = 3 };

struct Options {
    std::string out;
    int timeout_s = 60;          // per correctness sub-test
    int total_timeout_s = 1500;  // no new sub-test starts after this
    int frames = 20;
    int budget_ms = 2500;        // per throughput scenario
    int heap_mib = 256;
    double max_overhead_ms = 1.0;
    bool quick = false;
};

// Runs fn in a forked child with a deadline. Returns the status string written to <name>.status.
std::string run_isolated(Report& rep, const Options& opt, const std::string& name, int timeout_s,
                         const std::function<Outcome(Emit&)>& fn) {
    static const uint64_t t_start = now_ns();
    if (now_ns() - t_start > static_cast<uint64_t>(opt.total_timeout_s) * 1000000000ull) {
        rep.kv(name + ".status", "SKIP_TOTAL_TIMEOUT");
        rep.human("FAIL %s: global time limit (%d s) reached, sub-test not run", name.c_str(), opt.total_timeout_s);
        return "SKIP_TOTAL_TIMEOUT";
    }
    int p[2];
    if (pipe2(p, O_CLOEXEC) != 0) {
        rep.kv(name + ".status", "FAIL_PIPE");
        rep.human("FAIL %s: pipe2: %s", name.c_str(), errstr(errno).c_str());
        return "FAIL_PIPE";
    }
    std::fflush(nullptr);
    const pid_t pid = fork();
    if (pid < 0) {
        const int e = errno;
        close(p[0]); close(p[1]);
        rep.kv(name + ".status", "FAIL_FORK");
        rep.human("FAIL %s: fork: %s", name.c_str(), errstr(e).c_str());
        return "FAIL_FORK";
    }
    if (pid == 0) {
        close(p[0]);
        prctl(PR_SET_PDEATHSIG, SIGKILL);
        Emit e(nullptr, p[1], name);
        Outcome o = Outcome::Fail;
        try {
            o = fn(e);
        } catch (const std::exception& ex) {
            e.s("exception", ex.what());
        }
        _exit(static_cast<int>(o));
    }
    close(p[1]);
    const uint64_t deadline = now_ns() + static_cast<uint64_t>(timeout_s) * 1000000000ull;
    std::string buf;
    bool timed_out = false;
    auto drain_lines = [&](bool final_flush) {
        size_t pos;
        while ((pos = buf.find('\n')) != std::string::npos) {
            std::string k, v;
            if (parse_kv(buf.substr(0, pos), &k, &v)) rep.kv(k, v);
            buf.erase(0, pos + 1);
        }
        if (final_flush && !buf.empty()) {
            std::string k, v;
            if (parse_kv(buf, &k, &v)) rep.kv(k, v);
            buf.clear();
        }
    };
    for (;;) {
        const uint64_t now = now_ns();
        if (now >= deadline) { timed_out = true; break; }
        pollfd pfd{p[0], POLLIN, 0};
        const int ms = static_cast<int>(std::min<uint64_t>((deadline - now) / 1000000ull + 1, 1000));
        const int pr = poll(&pfd, 1, ms);
        if (pr < 0 && errno != EINTR) break;
        if (pr > 0) {
            char tmp[4096];
            const ssize_t n = read(p[0], tmp, sizeof tmp);
            if (n > 0) { buf.append(tmp, static_cast<size_t>(n)); drain_lines(false); }
            else if (n == 0) break;
        }
    }
    drain_lines(true);
    if (timed_out) kill(pid, SIGKILL);
    close(p[0]);
    int st = 0;
    bool reaped = false;
    for (int i = 0; i < 500; ++i) {  // up to ~5 s; a child stuck in the kernel is abandoned, not waited on
        const pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid) { reaped = true; break; }
        usleep(10000);
    }
    std::string status;
    if (timed_out) status = "FAIL_TIMEOUT";
    else if (!reaped) status = "FAIL_UNREAPED";
    else if (WIFSIGNALED(st)) status = "FAIL_SIGNAL_" + std::to_string(WTERMSIG(st));
    else if (WIFEXITED(st) && WEXITSTATUS(st) == static_cast<int>(Outcome::Pass)) status = "PASS";
    else if (WIFEXITED(st) && WEXITSTATUS(st) == static_cast<int>(Outcome::Skip)) status = "SKIP";
    else status = "FAIL";
    rep.kv(name + ".status", status);
    if (status == "FAIL_TIMEOUT") rep.human("FAIL %s: timed out after %d s (child killed)", name.c_str(), timeout_s);
    else if (status.rfind("FAIL", 0) == 0)
        rep.human("FAIL %s: %s %s", name.c_str(), status.c_str(), rep.get(name + ".reason").c_str());
    return status;
}

// ---- memory region ------------------------------------------------------------------------

struct Region {
    uint8_t* base = nullptr;
    size_t len = 0;
    uint32_t npages() const { return static_cast<uint32_t>(len / kPage); }
    Region() = default;
    Region(const Region&) = delete;
    Region& operator=(const Region&) = delete;
    ~Region() { if (base) munmap(base, len); }

    // Private anonymous, THP disabled (so tracking is at 4 KiB), every page populated.
    bool create(size_t bytes, std::string& err) {
        void* p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) { err = "mmap: " + errstr(errno); return false; }
        base = static_cast<uint8_t*>(p);
        len = bytes;
#ifdef MADV_NOHUGEPAGE
        madvise(base, len, MADV_NOHUGEPAGE);
#endif
        for (size_t i = 0; i < len; i += kPage) base[i] = static_cast<uint8_t>(i / kPage | 1);
        return true;
    }
};

bool read_pagemap(int fd, const uint8_t* base, size_t npages, std::vector<uint64_t>& out) {
    out.resize(npages);
    size_t done = 0;
    while (done < npages) {
        const off_t off = static_cast<off_t>(((reinterpret_cast<uintptr_t>(base) / kPage) + done) * 8);
        const ssize_t n = pread(fd, out.data() + done, (npages - done) * 8, off);
        if (n <= 0) return false;
        done += static_cast<size_t>(n) / 8;
    }
    return true;
}

// ---- userfaultfd open ---------------------------------------------------------------------

enum class Flavour { UserMode, Full, DevNode };
const char* flavour_name(Flavour f) {
    switch (f) {
        case Flavour::UserMode: return "usermode";
        case Flavour::Full: return "full";
        case Flavour::DevNode: return "devnode";
    }
    return "?";
}
const Flavour kFlavours[] = {Flavour::UserMode, Flavour::Full, Flavour::DevNode};
bool flavour_from(const std::string& s, Flavour* f) {
    for (Flavour x : kFlavours) if (s == flavour_name(x)) { *f = x; return true; }
    return false;
}

struct OpenResult { int fd; int err; };
OpenResult open_uffd(Flavour f) {
    const int base_flags = O_CLOEXEC | O_NONBLOCK;
    if (f == Flavour::UserMode || f == Flavour::Full) {
        const int flags = base_flags | (f == Flavour::UserMode ? kUffdUserModeOnly : 0);
        const long fd = syscall(kSysUserfaultfd, flags);
        return {static_cast<int>(fd), fd < 0 ? errno : 0};
    }
    const int dev = open("/dev/userfaultfd", O_RDWR | O_CLOEXEC);
    if (dev < 0) return {-1, errno};
    const int fd = ioctl(dev, kIocNew, base_flags);
    const int e = fd < 0 ? errno : 0;
    close(dev);
    return {fd, e};
}

// ---- trackers -----------------------------------------------------------------------------

class Tracker {
public:
    virtual ~Tracker() = default;
    virtual bool arm(const Region& r, std::string& err) = 0;
    // Snapshots the dirty set (one byte per page, resized and zeroed here), re-arms tracking and
    // returns the number of dirty pages.
    virtual bool collect(std::vector<uint8_t>& dirty, uint64_t& count, std::string& err) = 0;
    virtual uint64_t fault_events() const { return 0; }
    virtual bool tracks() const { return true; }
    virtual void describe(Emit&) {}
    virtual void disarm() {}  // stop helper threads; called before the tracked region is unmapped
    bool unsupported = false;  // arm() failed because the kernel lacks the feature (not an error)
};

class NoTracker : public Tracker {
public:
    bool arm(const Region&, std::string&) override { return true; }
    bool collect(std::vector<uint8_t>&, uint64_t& count, std::string&) override { count = 0; return true; }
    bool tracks() const override { return false; }
};

class UffdTracker : public Tracker {
public:
    explicit UffdTracker(Flavour f) : fl_(f) {}
    ~UffdTracker() override { if (fd_ >= 0) close(fd_); }

protected:
    bool init(uint64_t want, const Region& r, std::string& err) {
        r_ = &r;
        const OpenResult o = open_uffd(fl_);
        if (o.fd < 0) { err = std::string("open(") + flavour_name(fl_) + "): " + errstr(o.err); return false; }
        fd_ = o.fd;
        UffdioApi api{kUffdApi, want, 0};
        if (ioctl(fd_, kIocApi, &api) < 0) {
            const int e = errno;
            err = "UFFDIO_API features=" + hex64(want) + ": " + errstr(e);
            unsupported = e == EINVAL;
            return false;
        }
        features_ = api.features;
        UffdioRegister reg{{reinterpret_cast<uint64_t>(r.base), r.len}, kRegisterModeWp, 0};
        if (ioctl(fd_, kIocRegister, &reg) < 0) {
            const int e = errno;
            err = "UFFDIO_REGISTER WP: " + errstr(e);
            unsupported = e == EINVAL;
            return false;
        }
        reg_ioctls_ = reg.ioctls;
        if (!(reg_ioctls_ & (1ull << kIoctlBitWriteprotect))) {
            err = "registered range lacks UFFDIO_WRITEPROTECT (ioctls=" + hex64(reg_ioctls_) + ")";
            unsupported = true;
            return false;
        }
        return protect(true, err);
    }
    bool protect(bool wp, std::string& err) {
        UffdioWriteprotect w{{reinterpret_cast<uint64_t>(r_->base), r_->len}, wp ? kWpModeWp : 0};
        if (ioctl(fd_, kIocWriteprotect, &w) < 0) { err = "UFFDIO_WRITEPROTECT: " + errstr(errno); return false; }
        return true;
    }
    void describe(Emit& e) override {
        e.s("flavour", flavour_name(fl_));
        e.s("features_negotiated", hex64(features_));
        e.s("register_ioctls", hex64(reg_ioctls_));
    }
    Flavour fl_;
    int fd_ = -1;
    const Region* r_ = nullptr;
    uint64_t features_ = 0, reg_ioctls_ = 0;
};

class SyncUffd : public UffdTracker {
public:
    explicit SyncUffd(Flavour f) : UffdTracker(f) {}
    ~SyncUffd() override { stop_handler(); }
    void disarm() override { stop_handler(); }

    bool arm(const Region& r, std::string& err) override {
        bitmap_ = std::vector<std::atomic<uint8_t>>(r.npages());
        if (!init(kFeatPagefaultFlagWp, r, err)) return false;
        th_ = std::thread([this] { run(); });
        running_ = true;
        return true;
    }
    bool collect(std::vector<uint8_t>& dirty, uint64_t& count, std::string& err) override {
        dirty.assign(bitmap_.size(), 0);
        count = 0;
        for (size_t i = 0; i < bitmap_.size(); ++i) {
            if (bitmap_[i].load(std::memory_order_acquire)) { dirty[i] = 1; ++count; bitmap_[i].store(0, std::memory_order_relaxed); }
        }
        return protect(true, err);  // writer is idle here, so the handler has nothing in flight
    }
    uint64_t fault_events() const override { return faults_.load(); }
    void describe(Emit& e) override {
        UffdTracker::describe(e);
        e.u("handler_faults", faults_.load());
        e.u("handler_unexpected", unexpected_.load());
        e.u("handler_wp_errors", wp_errors_.load());
    }

private:
    void stop_handler() {
        if (!running_) return;
        stop_.store(true);
        th_.join();
        running_ = false;
    }
    void run() {
        UffdMsg msgs[32];
        pollfd pfd{fd_, POLLIN, 0};
        const uint64_t base = reinterpret_cast<uint64_t>(r_->base);
        while (!stop_.load(std::memory_order_acquire)) {
            if (poll(&pfd, 1, 10) <= 0) continue;
            const ssize_t n = read(fd_, msgs, sizeof msgs);
            if (n <= 0) continue;
            for (size_t i = 0; i < static_cast<size_t>(n) / sizeof(UffdMsg); ++i) {
                const UffdMsg& m = msgs[i];
                const uint64_t a = m.address & ~(static_cast<uint64_t>(kPage) - 1);
                if (m.event != kEventPagefault || a < base || a >= base + r_->len || !(m.flags & kPagefaultFlagWp)) {
                    unexpected_.fetch_add(1);
                    continue;
                }
                bitmap_[(a - base) / kPage].store(1, std::memory_order_release);
                faults_.fetch_add(1, std::memory_order_relaxed);
                UffdioWriteprotect w{{a, kPage}, 0};  // un-protect and wake the faulting thread
                if (ioctl(fd_, kIocWriteprotect, &w) < 0) wp_errors_.fetch_add(1);
            }
        }
    }
    std::vector<std::atomic<uint8_t>> bitmap_;
    std::thread th_;
    bool running_ = false;
    std::atomic<bool> stop_{false};
    std::atomic<uint64_t> faults_{0}, unexpected_{0}, wp_errors_{0};
};

enum class AsyncScan { PagemapScan, Bit57 };

class AsyncUffd : public UffdTracker {
public:
    AsyncUffd(Flavour f, AsyncScan s) : UffdTracker(f), scan_(s) {}
    ~AsyncUffd() override { if (pm_ >= 0) close(pm_); }

    bool arm(const Region& r, std::string& err) override {
        if (!init(kFeatPagefaultFlagWp | kFeatWpAsync | kFeatWpUnpopulated, r, err)) return false;
        pm_ = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
        if (pm_ < 0) { err = "open /proc/self/pagemap: " + errstr(errno); return false; }
        if (scan_ == AsyncScan::PagemapScan) {
            regions_.resize(r.npages());
            PmScanArg a = make_arg(reinterpret_cast<uint64_t>(r.base), reinterpret_cast<uint64_t>(r.base) + r.len, kPmScanCheckWpAsync);
            if (ioctl(pm_, kIocPagemapScan, &a) < 0) {
                const int e = errno;
                err = "PAGEMAP_SCAN: " + errstr(e);
                unsupported = e == ENOTTY || e == EINVAL || e == ENOSYS;
                return false;
            }
        } else {
            std::vector<uint64_t> bits;
            if (!read_pagemap(pm_, r.base, r.npages(), bits)) { err = "pagemap read failed"; return false; }
            size_t wp = 0;
            for (uint64_t b : bits) wp += (b & kPmUffdWp) != 0;
            if (wp * 10 < bits.size() * 9) {
                err = "pagemap bit 57 set on only " + std::to_string(wp) + "/" + std::to_string(bits.size()) + " protected pages";
                unsupported = true;
                return false;
            }
        }
        return true;
    }
    bool collect(std::vector<uint8_t>& dirty, uint64_t& count, std::string& err) override {
        dirty.assign(r_->npages(), 0);
        count = 0;
        const uint64_t base = reinterpret_cast<uint64_t>(r_->base);
        if (scan_ == AsyncScan::PagemapScan) {
            uint64_t cur = base;
            const uint64_t end = base + r_->len;
            while (cur < end) {
                PmScanArg a = make_arg(cur, end, kPmScanWpMatching | kPmScanCheckWpAsync);
                const long n = ioctl(pm_, kIocPagemapScan, &a);
                if (n < 0) { err = "PAGEMAP_SCAN: " + errstr(errno); return false; }
                for (long i = 0; i < n; ++i) {
                    const PageRegion& pr = regions_[static_cast<size_t>(i)];
                    for (uint64_t p = pr.start; p < pr.end; p += kPage) { dirty[(p - base) / kPage] = 1; ++count; }
                }
                if (a.walk_end <= cur) { err = "PAGEMAP_SCAN made no progress"; return false; }
                cur = a.walk_end;
            }
            return true;
        }
        if (!read_pagemap(pm_, r_->base, r_->npages(), bits_)) { err = "pagemap read failed"; return false; }
        for (size_t i = 0; i < bits_.size(); ++i) {
            if ((bits_[i] & kPmPresent) && !(bits_[i] & kPmUffdWp)) { dirty[i] = 1; ++count; }
        }
        return protect(true, err);
    }
    void describe(Emit& e) override {
        UffdTracker::describe(e);
        e.s("scan_method", scan_ == AsyncScan::PagemapScan ? "pagemap_scan" : "pagemap_bit57");
    }

private:
    PmScanArg make_arg(uint64_t start, uint64_t end, uint64_t flags) {
        PmScanArg a{};
        a.size = sizeof a;
        a.flags = flags;
        a.start = start;
        a.end = end;
        a.vec = reinterpret_cast<uint64_t>(regions_.data());
        a.vec_len = regions_.size();
        a.category_mask = kPageIsWritten;
        a.return_mask = kPageIsWritten;
        return a;
    }
    AsyncScan scan_;
    int pm_ = -1;
    std::vector<PageRegion> regions_;
    std::vector<uint64_t> bits_;
};

class SoftDirty : public Tracker {
public:
    ~SoftDirty() override {
        if (cr_ >= 0) close(cr_);
        if (pm_ >= 0) close(pm_);
    }
    bool arm(const Region& r, std::string& err) override {
        r_ = &r;
        pm_ = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
        if (pm_ < 0) { err = "open /proc/self/pagemap: " + errstr(errno); return false; }
        cr_ = open("/proc/self/clear_refs", O_WRONLY | O_CLOEXEC);
        if (cr_ < 0) { err = "open /proc/self/clear_refs: " + errstr(errno); unsupported = errno == ENOENT; return false; }
        std::vector<uint64_t> bits;
        if (!read_pagemap(pm_, r.base, r.npages(), bits)) { err = "pagemap read failed"; return false; }
        for (uint64_t b : bits) prefault_sd_ += (b & kPmSoftDirty) != 0;  // freshly written pages are soft-dirty if configured
        return clear(err);
    }
    bool collect(std::vector<uint8_t>& dirty, uint64_t& count, std::string& err) override {
        dirty.assign(r_->npages(), 0);
        count = 0;
        if (!read_pagemap(pm_, r_->base, r_->npages(), bits_)) { err = "pagemap read failed"; return false; }
        for (size_t i = 0; i < bits_.size(); ++i) {
            if (bits_[i] & kPmSoftDirty) { dirty[i] = 1; ++count; }
        }
        if (count) ever_set_ = true;
        return clear(err);
    }
    void describe(Emit& e) override {
        e.u("prefault_pages_soft_dirty", prefault_sd_);
        e.b("bit55_ever_set", ever_set_ || prefault_sd_ > 0);
    }

private:
    bool clear(std::string& err) {
        if (write(cr_, "4", 1) != 1) { err = "write clear_refs: " + errstr(errno); return false; }
        return true;
    }
    const Region* r_ = nullptr;
    int cr_ = -1, pm_ = -1;
    uint64_t prefault_sd_ = 0;
    bool ever_set_ = false;
    std::vector<uint64_t> bits_;
};

std::unique_ptr<Tracker> make_tracker(const std::string& name, const std::string& fl) {
    Flavour f = Flavour::UserMode;
    if (!fl.empty()) flavour_from(fl, &f);
    if (name == "sync") return std::make_unique<SyncUffd>(f);
    if (name == "async_pmscan") return std::make_unique<AsyncUffd>(f, AsyncScan::PagemapScan);
    if (name == "async_bit57") return std::make_unique<AsyncUffd>(f, AsyncScan::Bit57);
    if (name == "soft_dirty") return std::make_unique<SoftDirty>();
    return std::make_unique<NoTracker>();
}

// Arms `t` over `r`; emits the reason and returns the outcome to use on failure.
bool arm_or_report(Emit& e, Tracker& t, const Region& r, Outcome* why) {
    std::string err;
    if (t.arm(r, err)) { e.b("armed", true); return true; }
    e.b("armed", false);
    e.s("reason", err);
    t.describe(e);
    *why = t.unsupported ? Outcome::Skip : Outcome::Fail;
    return false;
}

struct DisarmGuard {
    Tracker& t;
    ~DisarmGuard() { t.disarm(); }
};

void touch(uint8_t* page, uint64_t v) { *reinterpret_cast<volatile uint64_t*>(page) = v; }

// ---- correctness --------------------------------------------------------------------------

Outcome test_correct(Emit& e, Tracker& t) {
    Region r;
    std::string err;
    if (!r.create(64 * kMiB, err)) { e.s("reason", err); return Outcome::Fail; }
    Outcome why = Outcome::Fail;
    if (!arm_or_report(e, t, r, &why)) return why;
    DisarmGuard guard{t};
    bool ok = true;
    std::vector<uint8_t> dirty;
    for (int round = 0; round < 3; ++round) {  // later rounds prove re-arming works
        const std::vector<uint8_t> want = random_subset(r.npages(), r.npages() / 3, 1000 + static_cast<uint64_t>(round));
        for (uint32_t i = 0; i < r.npages(); ++i) if (want[i]) touch(r.base + i * kPage, 0xABCD0000u + i);
        uint64_t n = 0;
        if (!t.collect(dirty, n, err)) { e.s("reason", err); ok = false; break; }
        const DirtyDiff d = compare_dirty(want, dirty);
        const std::string k = "round" + std::to_string(round);
        e.u(k + ".written", d.expected);
        e.u(k + ".reported", d.reported);
        e.u(k + ".missing", d.missing);
        e.u(k + ".extra", d.extra);
        if (!d.exact()) {
            ok = false;
            e.i(k + ".first_bad_page", d.first_bad);
            e.s("reason", "dirty set differs from written set in " + k);
        }
    }
    e.b("exact", ok);
    e.u("fault_events", t.fault_events());
    t.describe(e);
    return ok ? Outcome::Pass : Outcome::Fail;
}

// ---- read(2) into a protected page --------------------------------------------------------

Outcome test_kread(Emit& e, Tracker& t) {
    Region r;
    std::string err;
    if (!r.create(64 * kMiB, err)) { e.s("reason", err); return Outcome::Fail; }
    Outcome why = Outcome::Fail;
    if (!arm_or_report(e, t, r, &why)) return why;
    DisarmGuard guard{t};

    struct Case { const char* name; bool pipe; uint32_t page; size_t off, len; };
    const Case cases[] = {{"file_aligned", false, 10, 0, 4096},  {"file_span", false, 20, 100, 10000},
                          {"pipe_aligned", true, 30, 0, 4096},   {"pipe_span", true, 40, 100, 10000}};
    bool all_ok = true, efault = false;
    std::vector<uint8_t> dirty;
    uint64_t n = 0;
    for (const Case& c : cases) {
        t.collect(dirty, n, err);  // drain and re-arm so only this case is visible
        uint8_t* dst = r.base + c.page * kPage + c.off;
        std::vector<uint8_t> ref(c.len);
        int src = -1, wr = -1;
        std::string srcname;
        if (c.pipe) {
            int pp[2];
            if (pipe2(pp, O_CLOEXEC) != 0) { e.s("reason", "pipe2"); return Outcome::Fail; }
            for (size_t i = 0; i < c.len; ++i) ref[i] = static_cast<uint8_t>(i * 7 + 3);
            if (write(pp[1], ref.data(), ref.size()) != static_cast<ssize_t>(ref.size())) { e.s("reason", "pipe write"); return Outcome::Fail; }
            src = pp[0]; wr = pp[1];
        } else {
            srcname = "/proc/self/exe";
            src = open(srcname.c_str(), O_RDONLY | O_CLOEXEC);
            if (src < 0) { srcname = "/dev/zero"; src = open(srcname.c_str(), O_RDONLY | O_CLOEXEC); }
            if (src < 0) { e.s("reason", "cannot open a source file"); return Outcome::Fail; }
            if (pread(src, ref.data(), ref.size(), 0) != static_cast<ssize_t>(ref.size())) { e.s("reason", "source file too short"); return Outcome::Fail; }
        }
        const ssize_t got = read(src, dst, c.len);  // kernel writes into the protected page
        const int rerr = got < 0 ? errno : 0;
        close(src);
        if (wr >= 0) close(wr);
        const bool data_ok = got == static_cast<ssize_t>(c.len) && std::memcmp(dst, ref.data(), c.len) == 0;
        std::vector<uint8_t> want(r.npages(), 0);
        for (size_t p = c.page; p <= c.page + (c.off + c.len - 1) / kPage; ++p) want[p] = 1;
        DirtyDiff d;
        if (t.collect(dirty, n, err)) d = compare_dirty(want, dirty);
        else { d.missing = want.size(); e.s("reason", err); }
        const bool tracked = d.missing == 0;
        const std::string k = c.name;
        e.i(k + ".ret", got);
        e.s(k + ".errno", errstr(rerr));
        e.b(k + ".data_ok", data_ok);
        e.b(k + ".tracked", tracked);
        e.u(k + ".extra_pages", d.extra);
        if (!c.pipe) e.s(k + ".source", srcname);
        efault = efault || rerr == EFAULT;
        if (!(data_ok && tracked)) all_ok = false;
    }
    e.b("efault", efault);
    e.b("ok", all_ok);
    t.describe(e);
    if (!all_ok) e.s("reason", efault ? "read(2) into protected page failed with EFAULT" : "read(2) data or tracking wrong");
    return all_ok ? Outcome::Pass : Outcome::Fail;
}

// ---- throughput ---------------------------------------------------------------------------

enum class Pattern { Seq, Rand, Memcpy };
struct Scenario {
    std::string name;
    uint32_t dirty_mib;
    Pattern pat;
    size_t chunk;
};

std::vector<Scenario> make_scenarios(bool quick) {
    std::vector<Scenario> s;
    for (uint32_t mib : {1u, 8u, 32u, 128u}) {
        if (quick && mib == 128) continue;
        s.push_back({"d" + std::to_string(mib) + "_seq", mib, Pattern::Seq, 0});
        s.push_back({"d" + std::to_string(mib) + "_rand", mib, Pattern::Rand, 0});
    }
    if (!quick) {
        for (size_t kib : {64u, 256u, 1024u, 4096u}) {
            const std::string nm = kib >= 1024 ? std::to_string(kib / 1024) + "m" : std::to_string(kib) + "k";
            s.push_back({"d32_memcpy" + nm, 32, Pattern::Memcpy, kib * 1024});
        }
    }
    return s;
}

Outcome test_throughput(Emit& e, Tracker& t, const Scenario& sc, const Options& opt) {
    Region heap;
    std::string err;
    if (!heap.create(static_cast<size_t>(opt.heap_mib) * kMiB, err)) { e.s("reason", err); return Outcome::Fail; }
    std::vector<uint8_t> src(4 * kMiB);
    for (size_t i = 0; i < src.size(); ++i) src[i] = static_cast<uint8_t>(i * 31 + 7);
    Outcome why = Outcome::Fail;
    if (!arm_or_report(e, t, heap, &why)) return why;
    DisarmGuard guard{t};

    const uint32_t npages = heap.npages();
    const uint32_t want_pages = std::min<uint32_t>(sc.dirty_mib * static_cast<uint32_t>(kMiB / kPage), npages);
    const uint32_t chunk_pages = sc.pat == Pattern::Memcpy ? static_cast<uint32_t>(sc.chunk / kPage) : 1;
    const uint32_t nchunks = npages / chunk_pages;
    const uint32_t per_frame = want_pages / chunk_pages;  // pages (seq/rand) or chunks (memcpy)
    const std::vector<uint32_t> perm = make_permutation(sc.pat == Pattern::Memcpy ? nchunks : npages, 99);

    // Cost of one clock read, subtracted from every per-page sample.
    std::vector<uint64_t> cal;
    for (int i = 0; i < 2001; ++i) { const uint64_t a = now_ns(); cal.push_back(now_ns() - a); }
    std::sort(cal.begin(), cal.end());
    const uint64_t clock_ns = cal[cal.size() / 2];

    std::vector<uint64_t> samples, write_ns, scan_ns;
    std::vector<uint8_t> dirty;
    uint64_t pages_written = 0, mismatch = 0, count = 0;
    const uint64_t faults0 = t.fault_events();
    const uint64_t t_begin = now_ns();
    int frames = 0;
    for (int f = 0; f < opt.frames; ++f) {
        if (f >= 3 && now_ns() - t_begin > static_cast<uint64_t>(opt.budget_ms) * 1000000ull) break;
        const uint64_t t0 = now_ns();
        if (sc.pat == Pattern::Memcpy) {
            for (uint32_t i = 0; i < per_frame; ++i) {
                const uint32_t ci = perm[(static_cast<uint64_t>(f) * per_frame + i) % nchunks];
                const uint64_t a = now_ns();
                std::memcpy(heap.base + static_cast<size_t>(ci) * sc.chunk, src.data(), sc.chunk);
                const uint64_t ns = now_ns() - a;
                samples.push_back((ns > clock_ns ? ns - clock_ns : 0) / chunk_pages);
            }
        } else {
            const uint64_t first = static_cast<uint64_t>(f) * per_frame;
            for (uint32_t i = 0; i < per_frame; ++i) {
                const uint32_t pg = sc.pat == Pattern::Seq ? static_cast<uint32_t>((first + i) % npages)
                                                           : perm[(first + i) % npages];
                const uint64_t a = now_ns();
                std::memcpy(heap.base + static_cast<size_t>(pg) * kPage, src.data(), kPage);
                const uint64_t ns = now_ns() - a;
                samples.push_back(ns > clock_ns ? ns - clock_ns : 0);
            }
        }
        const uint64_t t1 = now_ns();
        if (!t.collect(dirty, count, err)) { e.s("reason", err); return Outcome::Fail; }
        const uint64_t t2 = now_ns();
        write_ns.push_back(t1 - t0);
        scan_ns.push_back(t2 - t1);
        pages_written += static_cast<uint64_t>(per_frame) * chunk_pages;
        if (t.tracks() && count != static_cast<uint64_t>(per_frame) * chunk_pages) ++mismatch;
        ++frames;
    }
    const Stats st = compute_stats(samples);
    auto mean_ms = [](const std::vector<uint64_t>& v) {
        double s = 0;
        for (uint64_t x : v) s += static_cast<double>(x);
        return v.empty() ? 0.0 : s / static_cast<double>(v.size()) / 1e6;
    };
    double write_total_s = 0;
    for (uint64_t x : write_ns) write_total_s += static_cast<double>(x) / 1e9;
    const uint64_t faults = t.fault_events() - faults0;
    e.i("frames", frames);
    e.u("pages_per_frame", static_cast<uint64_t>(per_frame) * chunk_pages);
    e.d("write_ms_mean", mean_ms(write_ns));
    e.d("scan_ms_mean", mean_ms(scan_ns));
    e.d("frame_ms_mean", mean_ms(write_ns) + mean_ms(scan_ns));
    e.d("page_ns_mean", st.mean, 1);
    e.u("page_ns_p50", st.p50);
    e.u("page_ns_p99", st.p99);
    e.u("fault_events", faults);
    e.d("faults_per_s", write_total_s > 0 ? static_cast<double>(faults ? faults : pages_written) / write_total_s : 0, 0);
    e.u("clock_ns", clock_ns);
    e.u("mismatch_frames", mismatch);
    t.describe(e);
    return Outcome::Pass;
}

// ---- environment --------------------------------------------------------------------------

void report_environment(Report& rep) {
    utsname u{};
    uname(&u);
    rep.kv("env.uname_r", u.release);
    rep.kv("env.uname_m", u.machine);
    const bool pv_dir = access("/run/pressure-vessel", F_OK) == 0;
    int pv_env = 0;
    for (char** p = environ; p && *p; ++p) if (std::strncmp(*p, "PRESSURE_VESSEL_", 16) == 0) ++pv_env;
    const char* cont = getenv("container");
    rep.kv("env.pressure_vessel_dir", pv_dir ? "1" : "0");
    rep.kv("env.pressure_vessel_env_count", std::to_string(pv_env));
    rep.kv("env.container_env", cont ? cont : "");
    rep.kv("env.in_pressure_vessel", (pv_dir || pv_env > 0 || (cont && std::strstr(cont, "pressure-vessel"))) ? "1" : "0");
    rep.kv("env.flatpak_info", access("/.flatpak-info", F_OK) == 0 ? "1" : "0");

    const std::string sysctl = trim(read_file("/proc/sys/vm/unprivileged_userfaultfd"));
    rep.kv("env.unprivileged_userfaultfd", sysctl.empty() ? "unreadable" : sysctl);

    struct stat st{};
    if (stat("/dev/userfaultfd", &st) == 0) {
        char mode[16];
        std::snprintf(mode, sizeof mode, "%04o", static_cast<unsigned>(st.st_mode & 07777));
        rep.kv("env.dev_userfaultfd.exists", "1");
        rep.kv("env.dev_userfaultfd.mode", mode);
        rep.kv("env.dev_userfaultfd.uid", std::to_string(st.st_uid));
        rep.kv("env.dev_userfaultfd.gid", std::to_string(st.st_gid));
        rep.kv("env.dev_userfaultfd.access_rw", access("/dev/userfaultfd", R_OK | W_OK) == 0 ? "1" : "0");
        const int fd = open("/dev/userfaultfd", O_RDWR | O_CLOEXEC);
        rep.kv("env.dev_userfaultfd.open", fd >= 0 ? "OK" : errstr(errno));
        if (fd >= 0) close(fd);
    } else {
        rep.kv("env.dev_userfaultfd.exists", "0");
        rep.kv("env.dev_userfaultfd.stat_errno", errstr(errno));
    }

    const std::string status = read_file("/proc/self/status");
    rep.kv("env.seccomp", status_field(status, "Seccomp"));
    rep.kv("env.seccomp_filters", status_field(status, "Seccomp_filters"));
    rep.kv("env.no_new_privs", status_field(status, "NoNewPrivs"));
    const std::string capeff = status_field(status, "CapEff");
    rep.kv("env.cap_eff", capeff);
    const uint64_t caps = std::strtoull(capeff.c_str(), nullptr, 16);
    rep.kv("env.cap_sys_ptrace", (caps >> 19) & 1 ? "1" : "0");
    rep.kv("env.cap_sys_admin", (caps >> 21) & 1 ? "1" : "0");
    rep.kv("env.uid", std::to_string(getuid()));
    rep.kv("env.euid", std::to_string(geteuid()));
    rep.kv("env.thp_enabled", trim(read_file("/sys/kernel/mm/transparent_hugepage/enabled")));
}

// Open every flavour once, record errno, and read the supported feature set (features=0 handshake).
void probe_uffd_open(Report& rep) {
    for (Flavour f : kFlavours) {
        const std::string k = std::string("uffd.") + flavour_name(f);
        const OpenResult o = open_uffd(f);
        rep.kv(k + ".open", o.fd >= 0 ? "OK" : "FAIL");
        rep.kv(k + ".open_errno", errstr(o.err));
        rep.kv(k + ".open_ok", o.fd >= 0 ? "1" : "0");
        if (o.fd < 0) continue;
        UffdioApi api{kUffdApi, 0, 0};
        if (ioctl(o.fd, kIocApi, &api) < 0) {
            rep.kv(k + ".api", "FAIL");
            rep.kv(k + ".api_errno", errstr(errno));
        } else {
            rep.kv(k + ".api", "OK");
            rep.kv(k + ".features_supported", hex64(api.features));
            rep.kv(k + ".ioctls", hex64(api.ioctls));
            rep.kv(k + ".feature.pagefault_flag_wp", api.features & kFeatPagefaultFlagWp ? "1" : "0");
            rep.kv(k + ".feature.wp_hugetlbfs_shmem", api.features & kFeatWpHugetlbfsShmem ? "1" : "0");
            rep.kv(k + ".feature.wp_unpopulated", api.features & kFeatWpUnpopulated ? "1" : "0");
            rep.kv(k + ".feature.wp_async", api.features & kFeatWpAsync ? "1" : "0");
            struct { const char* n; unsigned bit; } io[] = {
                {"api", kIoctlBitApi}, {"register", kIoctlBitRegister}, {"unregister", kIoctlBitUnregister},
                {"wake", kIoctlBitWake}, {"copy", kIoctlBitCopy}, {"zeropage", kIoctlBitZeropage},
                {"writeprotect", kIoctlBitWriteprotect}, {"continue", kIoctlBitContinue}, {"poison", kIoctlBitPoison}};
            for (const auto& x : io) rep.kv(k + ".ioctl." + x.n, (api.ioctls >> x.bit) & 1 ? "1" : "0");
        }
        close(o.fd);
    }
}

// ---- orchestration ------------------------------------------------------------------------

struct Variant {
    std::string tracker, fl;
    int score = -1;  // 0 armed, 1 exact, 2 exact + read(2) ok; -1 unusable
};

std::string tn(const std::string& prefix, const std::string& t, const std::string& fl) {
    return prefix + "." + t + (fl.empty() ? "" : "." + fl);
}

Variant pick_variant(const Report& rep, const std::vector<std::pair<std::string, std::string>>& options) {
    Variant best;
    for (const auto& o : options) {
        Variant v{o.first, o.second, -1};
        if (rep.is1(tn("corr", o.first, o.second) + ".armed")) v.score = 0;
        if (rep.is1(tn("corr", o.first, o.second) + ".exact")) v.score = 1;
        if (v.score == 1 && rep.is1(tn("kread", o.first, o.second) + ".ok")) v.score = 2;
        if (v.score > best.score) best = v;
    }
    return best;
}

void usage() {
    std::puts(
        "usage: uffd_probe [--out DIR] [--timeout SEC] [--total-timeout SEC] [--frames N]\n"
        "                  [--budget-ms MS] [--heap-mib N] [--max-overhead-ms X] [--quick]\n"
        "Reports dirty-page tracking viability (userfaultfd WP sync/async, soft-dirty) as key=value\n"
        "lines plus a '#' summary, to stdout and DIR/uffd_probe-<time>-<pid>.txt\n"
        "(DIR defaults to $WDB_LOG_DIR, else ./).");
}

}  // namespace

int main(int argc, char** argv) {
    Options opt;
    if (const char* d = getenv("WDB_LOG_DIR")) opt.out = d;
    if (opt.out.empty()) opt.out = "./";
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto val = [&](const char* name) -> const char* {
            if (a == name && i + 1 < argc) return argv[++i];
            return nullptr;
        };
        const char* v;
        if (a == "--help" || a == "-h") { usage(); return 0; }
        else if (a == "--quick") opt.quick = true;
        else if ((v = val("--out"))) opt.out = v;
        else if ((v = val("--timeout"))) opt.timeout_s = std::atoi(v);
        else if ((v = val("--total-timeout"))) opt.total_timeout_s = std::atoi(v);
        else if ((v = val("--frames"))) opt.frames = std::atoi(v);
        else if ((v = val("--budget-ms"))) opt.budget_ms = std::atoi(v);
        else if ((v = val("--heap-mib"))) opt.heap_mib = std::atoi(v);
        else if ((v = val("--max-overhead-ms"))) opt.max_overhead_ms = std::atof(v);
        else { std::fprintf(stderr, "uffd_probe: unknown or incomplete argument '%s'\n", a.c_str()); usage(); return 2; }
    }
    if (opt.quick) { opt.frames = std::min(opt.frames, 8); opt.heap_mib = std::min(opt.heap_mib, 64); opt.budget_ms = std::min(opt.budget_ms, 1000); }
    if (opt.timeout_s < 1) opt.timeout_s = 60;
    if (opt.frames < 1) opt.frames = 1;
    if (opt.heap_mib < 4) opt.heap_mib = 4;

    Report rep;
    const bool file_ok = rep.open_file(opt.out);
    rep.kv("tool", "uffd_probe");
    rep.kv("started_unix", std::to_string(std::time(nullptr)));
    rep.kv("out.file", file_ok ? rep.path() : "unavailable (stdout only)");
    rep.kv("cfg.timeout_s", std::to_string(opt.timeout_s));
    rep.kv("cfg.frames", std::to_string(opt.frames));
    rep.kv("cfg.heap_mib", std::to_string(opt.heap_mib));
    rep.kv("cfg.budget_ms", std::to_string(opt.budget_ms));
    rep.kv("cfg.max_overhead_ms_32mib", fmt_double(opt.max_overhead_ms));
    rep.kv("cfg.quick", opt.quick ? "1" : "0");
    if (!file_ok) rep.human("WARN cannot write report file in '%s'; stdout only", opt.out.c_str());

    // The parent stays single-threaded so fork() is safe; all threads live in the children.
    report_environment(rep);
    probe_uffd_open(rep);

    // Correctness and read(2) behaviour, per flavour that opened.
    const char* uffd_trackers[] = {"sync", "async_pmscan", "async_bit57"};
    auto run_correctness = [&](const std::string& t, const std::string& fl) {
        run_isolated(rep, opt, tn("corr", t, fl), opt.timeout_s, [&](Emit& e) {
            auto tr = make_tracker(t, fl);
            return test_correct(e, *tr);
        });
        run_isolated(rep, opt, tn("kread", t, fl), opt.timeout_s, [&](Emit& e) {
            auto tr = make_tracker(t, fl);
            return test_kread(e, *tr);
        });
    };
    for (Flavour f : kFlavours) {
        if (!rep.is1(std::string("uffd.") + flavour_name(f) + ".open_ok")) continue;
        for (const char* t : uffd_trackers) run_correctness(t, flavour_name(f));
    }
    run_correctness("soft_dirty", "");

    // Choose, per candidate path, the variant (tracker/flavour) with the best correctness score.
    std::vector<std::pair<std::string, std::string>> sync_opts, async_opts;
    for (Flavour f : kFlavours) {
        if (!rep.is1(std::string("uffd.") + flavour_name(f) + ".open_ok")) continue;
        sync_opts.push_back({"sync", flavour_name(f)});
    }
    for (const char* t : {"async_pmscan", "async_bit57"})
        for (Flavour f : kFlavours)
            if (rep.is1(std::string("uffd.") + flavour_name(f) + ".open_ok")) async_opts.push_back({t, flavour_name(f)});
    struct Cand { std::string name; Variant v; };
    std::vector<Cand> cands = {{"uffd_async", pick_variant(rep, async_opts)},
                               {"uffd_sync", pick_variant(rep, sync_opts)},
                               {"soft_dirty", pick_variant(rep, {{"soft_dirty", ""}})}};
    for (const Cand& c : cands) {
        rep.kv("variant." + c.name + ".tracker", c.v.score >= 0 ? c.v.tracker : "none");
        rep.kv("variant." + c.name + ".flavour", c.v.fl);
        rep.kv("variant." + c.name + ".score", std::to_string(c.v.score));
    }

    // Throughput: baseline plus each exact candidate, same scenarios.
    const std::vector<Scenario> scenarios = make_scenarios(opt.quick);
    const int tp_timeout = opt.budget_ms / 1000 + 40;
    auto run_tp = [&](const std::string& label, const std::string& tracker, const std::string& fl) {
        for (const Scenario& sc : scenarios) {
            run_isolated(rep, opt, "tp." + label + "." + sc.name, tp_timeout, [&](Emit& e) {
                auto tr = make_tracker(tracker, fl);
                return test_throughput(e, *tr, sc, opt);
            });
        }
    };
    run_tp("baseline", "baseline", "");
    for (const Cand& c : cands) {
        if (c.v.score < 1) {
            rep.kv("tp." + c.name + ".status", "SKIP_NOT_EXACT_OR_UNAVAILABLE");
            continue;
        }
        run_tp(c.name, c.v.tracker, c.v.fl);
    }
    for (const Cand& c : cands) {
        for (const Scenario& sc : scenarios) {
            const double base = rep.num("tp.baseline." + sc.name + ".frame_ms_mean");
            const double mine = rep.num("tp." + c.name + "." + sc.name + ".frame_ms_mean");
            if (std::isnan(base) || std::isnan(mine)) continue;
            rep.kv("tp." + c.name + "." + sc.name + ".overhead_ms", fmt_double(mine - base));
            rep.kv("tp." + c.name + "." + sc.name + ".overhead_ms_100frames", fmt_double((mine - base) * 100));
        }
    }

    // Verdict.
    std::vector<Candidate> vc;
    for (const Cand& c : cands) {
        Candidate x;
        x.name = c.name;
        x.available = c.v.score >= 0;
        x.exact = c.v.score >= 1;
        x.kread_ok = c.v.score >= 2;
        const double a = rep.num("tp." + c.name + ".d32_seq.overhead_ms");
        const double b = rep.num("tp." + c.name + ".d32_rand.overhead_ms");
        if (!std::isnan(a) && !std::isnan(b)) x.overhead_ms = std::max(a, b);
        vc.push_back(x);
    }
    Thresholds th;
    th.max_overhead_ms_32mib = opt.max_overhead_ms;
    const Verdict vd = choose_path(vc, th);

    rep.human("---- summary ----");
    rep.human("kernel %s, in_pressure_vessel=%s, unprivileged_userfaultfd=%s, seccomp=%s, uid=%s, CapEff=%s",
              rep.get("env.uname_r").c_str(), rep.get("env.in_pressure_vessel").c_str(),
              rep.get("env.unprivileged_userfaultfd").c_str(), rep.get("env.seccomp").c_str(),
              rep.get("env.uid").c_str(), rep.get("env.cap_eff").c_str());
    rep.human("/dev/userfaultfd: exists=%s open=%s", rep.get("env.dev_userfaultfd.exists").c_str(),
              rep.get("env.dev_userfaultfd.open", "n/a").c_str());
    for (Flavour f : kFlavours) {
        const std::string k = std::string("uffd.") + flavour_name(f);
        rep.human("userfaultfd %-8s open=%s (%s) wp=%s wp_async=%s wp_unpopulated=%s", flavour_name(f),
                  rep.get(k + ".open").c_str(), rep.get(k + ".open_errno").c_str(),
                  rep.get(k + ".feature.pagefault_flag_wp", "-").c_str(), rep.get(k + ".feature.wp_async", "-").c_str(),
                  rep.get(k + ".feature.wp_unpopulated", "-").c_str());
    }
    auto line = [&](const std::string& t, const std::string& fl) {
        rep.human("%-22s corr=%s exact=%s | kread=%s ok=%s efault=%s", tn("", t, fl).substr(1).c_str(),
                  rep.get(tn("corr", t, fl) + ".status", "-").c_str(), rep.get(tn("corr", t, fl) + ".exact", "-").c_str(),
                  rep.get(tn("kread", t, fl) + ".status", "-").c_str(), rep.get(tn("kread", t, fl) + ".ok", "-").c_str(),
                  rep.get(tn("kread", t, fl) + ".efault", "-").c_str());
    };
    for (const auto& o : sync_opts) line(o.first, o.second);
    for (const auto& o : async_opts) line(o.first, o.second);
    line("soft_dirty", "");
    for (const Cand& c : cands) {
        rep.human("%-11s variant=%s/%s score=%d  overhead ms/frame (vs no tracking): d1 %s d8 %s d32 seq %s rand %s d128 %s",
                  c.name.c_str(), c.v.tracker.c_str(), c.v.fl.c_str(), c.v.score,
                  rep.get("tp." + c.name + ".d1_seq.overhead_ms", "-").c_str(), rep.get("tp." + c.name + ".d8_seq.overhead_ms", "-").c_str(),
                  rep.get("tp." + c.name + ".d32_seq.overhead_ms", "-").c_str(), rep.get("tp." + c.name + ".d32_rand.overhead_ms", "-").c_str(),
                  rep.get("tp." + c.name + ".d128_seq.overhead_ms", "-").c_str());
        rep.human("            first-write ns/page at d32_rand: mean %s p99 %s, faults/s %s, scan ms/frame %s",
                  rep.get("tp." + c.name + ".d32_rand.page_ns_mean", "-").c_str(), rep.get("tp." + c.name + ".d32_rand.page_ns_p99", "-").c_str(),
                  rep.get("tp." + c.name + ".d32_rand.faults_per_s", "-").c_str(), rep.get("tp." + c.name + ".d32_rand.scan_ms_mean", "-").c_str());
    }
    rep.human("baseline (no tracking) d32_rand frame ms: %s", rep.get("tp.baseline.d32_rand.frame_ms_mean", "-").c_str());
    const std::string sdk = tn("corr", "soft_dirty", "");
    rep.human("soft-dirty: bit55 ever set=%s (CONFIG_MEM_SOFT_DIRTY %s). clear_refs is PROCESS-WIDE: it clears soft-dirty for ALL mappings "
              "in the process, so inside Wine it would disturb any other soft-dirty user.",
              rep.get(sdk + ".bit55_ever_set", "-").c_str(),
              rep.is1(sdk + ".bit55_ever_set") ? "appears enabled" : "appears DISABLED or untested");
    rep.human("note: sync-mode handler runs on another core; its CPU time is not in frame overhead. Per-page samples write a full 4 KiB.");
    rep.human("thresholds: reject if per-frame overhead at 32 MiB dirty (worst of seq/rand) > %.3f ms; path must be exact and read(2)-safe",
              opt.max_overhead_ms);

    rep.kv("THRESHOLD_MAX_OVERHEAD_MS_32MIB", fmt_double(opt.max_overhead_ms));
    rep.kv("BEST_EFFORT_PATH", vd.best_effort);
    rep.kv("RECOMMENDED_REASON", vd.reason);
    rep.kv("RECOMMENDED_PATH", vd.path);
    rep.human("RECOMMENDED_PATH=%s : %s", vd.path.c_str(), vd.reason.c_str());
    return 0;
}
