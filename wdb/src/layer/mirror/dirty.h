// Mirror mode, dirty-page tracking for shadowed host-visible memory (docs/DESIGN.md D7, owner note 1).
// Line format: docs/MIRROR_LOG_FORMAT.md ("MIRROR_DIRTY").
//
// A Tracker watches page-aligned anonymous ranges (the shadows the application writes) and reports which pages were
// written since the previous scan(). Backends, in the order auto picks them (WDB_DIRTY overrides; auto never picks soft_dirty):
//   uffd_async  userfaultfd write-protect in WP_ASYNC mode; PAGEMAP_SCAN with PM_SCAN_WP_MATCHING returns the written
//               pages and re-protects them atomically. No fault is ever delivered, so no handler thread and no EFAULT.
//   uffd_sync   userfaultfd write-protect with a handler thread: the first write to a protected page faults, the handler
//               records the page in a lock-free bitmap and un-protects it; scan() re-protects the recorded pages.
//   soft_dirty  /proc/self/clear_refs "4" + pagemap bit 55. clear_refs is PROCESS-WIDE: scan() reads every active range
//               first and clears once per pass, so no range loses its bits to another range's pass. NOT exact: a write that
//               lands between the pagemap read and the clear is lost, and that cannot be fixed. Used only when WDB_DIRTY
//               names it (a one-time WARN says so); never chosen by auto and never a fall-back.
//   fullcopy    every active range is reported fully dirty on every scan.
//   diff        (testing only, never picked by auto) a private twin of each range is compared page by page: exact on any
//               kernel, costs a second copy of the touched pages and a read of every active page per scan.
// Selection is decided once per process with a functional self-test of each candidate (a real write on a throw-away
// range must be reported exactly). Nothing here installs a signal handler or blocks without a bound.
//
// The ABI of userfaultfd / PAGEMAP_SCAN is declared locally (as in tools/probes/uffd_probe) so the build needs no
// particular kernel header version.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace wdb::mirror::dirty {

enum class Backend : uint8_t { UffdAsync, UffdSync, SoftDirty, FullCopy, Diff };
const char* to_string(Backend b);  // uffd_async | uffd_sync | soft_dirty | fullcopy | diff
// WDB_DIRTY value: "" / auto -> ok with *autosel = true; a backend name -> ok with *b; anything else -> false.
bool parse_backend(std::string_view s, Backend* b, bool* autosel);

size_t page_size();  // the kernel page size (tracking granularity)

// ---- pure logic (unit-tested) --------------------------------------------------------------------------------------

// One bit per page. Words are atomic so the uffd handler thread can set bits while another thread takes them.
class PageBits {
public:
    PageBits() = default;
    PageBits(const PageBits&) = delete;
    PageBits& operator=(const PageBits&) = delete;
    bool init(size_t npages);  // allocates once; false on out of memory
    size_t npages() const { return n_; }
    void set(size_t page) { w_[page >> 6].fetch_or(uint64_t{1} << (page & 63), std::memory_order_acq_rel); }
    bool test(size_t page) const { return (w_[page >> 6].load(std::memory_order_acquire) >> (page & 63)) & 1; }
    void set_range(size_t first, size_t count);  // clamped to npages
    void set_all() { set_range(0, n_); }
    size_t count() const;
    // Calls f(first_page, page_count) for every maximal run of set bits, clearing them (exchange per word, so a bit set
    // concurrently is either in this call's runs or left for the next one). Returns the number of pages taken.
    template <class F>
    size_t take_runs(F&& f) {
        size_t taken = 0, run_start = 0, run_len = 0;
        for (size_t wi = 0; wi < nwords_; ++wi) {
            uint64_t w = w_[wi].exchange(0, std::memory_order_acq_rel);
            if (w == 0) {
                if (run_len) { f(run_start, run_len); run_len = 0; }
                continue;
            }
            if (w == ~uint64_t{0}) {  // fast path: the whole word
                if (!run_len) run_start = wi << 6;
                run_len += 64;
                taken += 64;
                continue;
            }
            for (unsigned b = 0; b < 64; ++b) {
                if ((w >> b) & 1) {
                    if (!run_len) run_start = (wi << 6) + b;
                    ++run_len;
                    ++taken;
                } else if (run_len) {
                    f(run_start, run_len);
                    run_len = 0;
                }
            }
        }
        if (run_len) f(run_start, run_len);
        return taken;
    }
    // Same as take_runs() without clearing (const; for tests and diagnostics).
    template <class F>
    void for_each_run(F&& f) const {
        size_t run_start = 0, run_len = 0;
        for (size_t p = 0; p < n_; ++p) {
            if (test(p)) {
                if (!run_len) run_start = p;
                ++run_len;
            } else if (run_len) {
                f(run_start, run_len);
                run_len = 0;
            }
        }
        if (run_len) f(run_start, run_len);
    }

private:
    std::unique_ptr<std::atomic<uint64_t>[]> w_;
    size_t n_ = 0, nwords_ = 0;
};

// Page span [first, first+count) covering bytes [off, off+size) of an allocation of `alloc_size` bytes
// (size == ~0ull: to the end). Empty (count 0) when off is past the end or size is 0.
struct PageSpan {
    size_t first = 0, count = 0;
};
PageSpan pages_for_range(uint64_t off, uint64_t size, uint64_t alloc_size, size_t page);
// Byte range of a run of pages clamped to the allocation: {offset, length}; length 0 when the run lies past the end.
struct ByteRun {
    uint64_t off = 0, len = 0;
};
ByteRun bytes_for_pages(size_t first, size_t count, uint64_t alloc_size, size_t page);

// A /proc/self/pagemap entry (soft-dirty backend): written since the last clear_refs, and holding data. A page that is
// neither present nor swapped was never written (new VMAs report bit 55 until the first clear_refs; those pages must not
// be copied).
bool pagemap_entry_dirty(uint64_t entry);

// ---- the tracker -----------------------------------------------------------------------------------------------------

// A tracked range. `pending` accumulates the pages scan() found written; the owner takes them with take_runs().
struct Range {
    uint8_t* base = nullptr;
    size_t len = 0;  // page-aligned
    size_t npages = 0;
    std::atomic<bool> active{false};  // scanned only while set (the application has the memory mapped)
    PageBits pending;
    void* priv = nullptr;  // backend state
};

class Tracker {
public:
    virtual ~Tracker() = default;
    virtual Backend backend() const = 0;
    virtual const char* flavour() const { return "-"; }
    // Registers [base, base+len) (page-aligned, anonymous private memory) and arms it. nullptr + *err on failure. The
    // pending bitmap is allocated here. Not a submit-path call.
    virtual Range* add(uint8_t* base, size_t len, std::string* err) = 0;
    virtual void remove(Range* r) = 0;
    // One pass over EVERY active range of the process: afterwards each range's `pending` holds the pages written since
    // the previous scan and not yet taken, and tracking is re-armed. Serialised internally. false + *err: the pass
    // failed; the caller must treat all active ranges as dirty. No heap allocation.
    virtual bool scan(std::string* err) = 0;
    virtual void describe(std::string* out) const { out->clear(); }
};

// Creates a tracker of a given backend (not yet validated). nullptr + *err when the backend cannot exist here (kernel,
// seccomp, permissions). `sync_strict`: for uffd_sync, refuse a userfaultfd that is user-mode-only (a kernel-mode write
// into a protected page, e.g. read(2) into the shadow, would fail with EFAULT instead of faulting).
std::unique_ptr<Tracker> make_tracker(Backend b, bool sync_strict, std::string* err);

// Functional self-test: arms a throw-away range, writes known pages and checks that scan() reports exactly them, twice.
bool self_test(Tracker& t, std::string* why);

struct Selection {
    Backend backend = Backend::FullCopy;
    bool requested_auto = true;
    Backend requested = Backend::FullCopy;
    bool as_requested = true;  // false: the requested backend was unavailable and a lower one was used
    bool sync_strict = true;   // uffd_sync refuses a user-mode-only userfaultfd (auto); an explicit request accepts it
    std::string flavour = "-";
    std::string tried;  // "uffd_async:unavailable(...),uffd_sync:...": what failed and why (no spaces)
};
// The order of the fall-back chain for a request: auto -> uffd_async, uffd_sync, fullcopy; an explicit backend -> itself,
// then those below it, skipping soft_dirty unless it is the request (diff -> diff, fullcopy).
// Pure; unit-tested.
size_t candidate_chain(bool requested_auto, Backend requested, Backend out[5]);
// Decided once per process (the first call wins; later calls return the same selection). `knob` is the WDB_DIRTY value.
// Logs one MIRROR_DIRTY line.
const Selection& select_backend(std::string_view knob);
// The backend select_backend chose (a static literal), or nullptr when it has not run yet. Read-only (never selects),
// lock-free, and safe during static destruction; for the HUD.
const char* selected_backend_name();

// Shared tracker of the process (reference counted by devices): the first acquire creates it (starting the uffd handler
// thread when the backend has one), the last release destroys it (stopping and joining the thread). nullptr only when
// even fullcopy could not be created.
Tracker* acquire(std::string_view knob);
void release();

}  // namespace wdb::mirror::dirty
