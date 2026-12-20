// Pure bookkeeping for the recon layer (WP3): no Vulkan calls, no logging, handles are plain
// uint64_t. Everything here is unit-tested without a driver. Hot-path pieces (LineBuf, DeltaCounters,
// TrackedFilter, CmdSummaryTable) never allocate once warm.
#pragma once

#include <atomic>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/config.h"
#include "common/log.h"
#include "layer/umutex.h"
#include "generated/ext_table.h"

namespace wdb::recon {

// ---- fixed-capacity line builder (stack, no heap; truncates with a trailing "...") ----
template <size_t N>
class LineBuf {
public:
    LineBuf() { buf_[0] = '\0'; }
    WDB_PRINTF(2, 3) void add(const char* fmt, ...) {
        if (pos_ >= N - 1) return;
        va_list ap;
        va_start(ap, fmt);
        int w = std::vsnprintf(buf_ + pos_, N - pos_, fmt, ap);
        va_end(ap);
        if (w < 0) return;
        if (static_cast<size_t>(w) >= N - pos_) {
            pos_ = N - 1;
            truncated_ = true;
            buf_[N - 4] = '.';
            buf_[N - 3] = '.';
            buf_[N - 2] = '.';
        } else {
            pos_ += static_cast<size_t>(w);
        }
    }
    const char* c_str() const { return buf_; }
    size_t size() const { return pos_; }
    bool truncated() const { return truncated_; }

private:
    char buf_[N];
    size_t pos_ = 0;
    bool truncated_ = false;
};

// ---- short names (S0, F1, SC0, I3, Q0, ...) ----
struct ShortName {
    char s[24] = {};
    const char* c_str() const { return s; }
};

class NameTable {
public:
    enum Kind : int { Semaphore = 0, Fence, Swapchain, Image, Queue, Memory, PhysicalDevice, kKinds };
    struct Entry {
        uint32_t seq = 0;    // per-kind creation sequence
        uint32_t flags = 0;  // caller-defined
        uint32_t group = 0;  // caller-defined, normally the device index (see erase_group)
        ShortName name;
    };

    // Returns the existing name for (kind, handle), or creates one: "<prefix><seq>", or `custom`.
    ShortName assign(Kind kind, uint64_t handle, uint32_t flags = 0, uint32_t group = 0, const char* custom = nullptr);
    // Same, but never changes an existing entry.
    ShortName name(Kind kind, uint64_t handle);
    Entry entry(Kind kind, uint64_t handle);  // like name(), but returns the whole entry
    std::optional<Entry> lookup(Kind kind, uint64_t handle) const;
    // lookup() for n handles under ONE lock acquisition: out[i] / found[i] describe handles[i].
    void lookup_many(Kind kind, const uint64_t* handles, size_t n, Entry* out, bool* found) const;
    bool contains(Kind kind, uint64_t handle) const;
    bool erase(Kind kind, uint64_t handle);
    size_t erase_group(Kind kind, uint32_t group);
    size_t size(Kind kind) const;
    static const char* prefix(Kind kind);

private:
    mutable wdb::UMutex mu_;
    std::unordered_map<uint64_t, Entry> map_[kKinds];
    uint32_t next_seq_[kKinds] = {};
};

// ---- lock-free "might be tracked" filter (64 Kbit Bloom, never cleared; false positives are
// resolved against the exact table by the caller) ----
class TrackedFilter {
public:
    void add(uint64_t handle);
    bool maybe(uint64_t handle) const;

private:
    static constexpr size_t kWords = 1024;  // 65536 bits
    static void probes(uint64_t h, size_t* w1, uint64_t* m1, size_t* w2, uint64_t* m2);
    std::atomic<uint64_t> bits_[kWords] = {};
};

// ---- image view -> image, readable without a lock (vkCmdBeginRendering looks up every colour attachment) ----
// Fixed table of 8-slot buckets. Readers scan one bucket with relaxed/acquire loads; writers (view create /
// destroy of tracked images, rare) serialise on a private mutex. A full bucket drops the insert and counts it.
// A reader racing the destruction of the very view it is looking up may see the old or no mapping.
class ViewImageMap {
public:
    static constexpr size_t kBuckets = 1024;
    static constexpr size_t kWays = 8;
    void insert(uint64_t view, uint64_t image);
    void erase(uint64_t view);
    uint64_t find(uint64_t view) const;  // 0 if unknown
    uint64_t dropped() const { return dropped_.load(std::memory_order_relaxed); }

private:
    struct Slot {
        std::atomic<uint64_t> view{0};
        std::atomic<uint64_t> image{0};
    };
    static size_t bucket(uint64_t view) { return static_cast<size_t>((view >> 3) * 0x9E3779B97F4A7C15ull >> 54) % kBuckets; }
    wdb::UMutex mu_;  // writers only
    std::atomic<uint64_t> dropped_{0};
    Slot slots_[kBuckets * kWays];
};

// ---- frame window (WDB_RECON_FRAMES) ----
struct FrameWindow {
    bool has = false;
    uint64_t first = 0, last = 0;
    static FrameWindow from(const std::optional<FrameRange>& r) {
        FrameWindow w;
        if (r) {
            w.has = true;
            w.first = r->first;
            w.last = r->last;
        }
        return w;
    }
    // No window configured means "never": command logging needs an explicit range.
    bool contains(uint64_t frame) const { return has && frame >= first && frame <= last; }
};

// ---- feature struct -> extension ----
struct FeatureOrigin {
    const gen::ExtInfo* ext = nullptr;  // matching extension in ext_table (by naming convention), or null
    uint32_t core_minor = 0;            // 1..4 for VkPhysicalDeviceVulkan1xFeatures; 0 otherwise
};
FeatureOrigin feature_origin(const char* struct_name);

// ---- swapchain / frames-in-flight bookkeeping ----
class SwapchainTracker {
public:
    static constexpr uint32_t kMaxImages = 32;
    static constexpr uint32_t kPacingRing = 1024;  // present-to-present intervals kept per swapchain (4 KiB, no allocation per present)
    struct PresentInfo {
        bool known = false;           // swapchain known
        bool had_acquire = false;     // an acquire timestamp existed for this image index
        uint64_t latency_ns = 0;      // acquire -> present
        uint32_t outstanding = 0;     // acquired but not yet presented, after this present
        uint64_t presents = 0;        // presents on this swapchain, including this one
    };
    // Present pacing over the last kPacingRing intervals (PRESENT_TIMING).
    struct Pacing {
        uint64_t sc = 0;
        uint32_t w = 0, h = 0;
        int32_t present_mode = -1;  // VkPresentModeKHR at creation
        int64_t refresh_ns = -1;    // VK_GOOGLE_display_timing refresh cycle, -1 = unavailable
        uint64_t presents = 0;
        uint32_t samples = 0;       // intervals in the window
        double median_ms = 0, p5_ms = 0, p95_ms = 0, p99_ms = 0;
        double hz = 0;              // 1000 / median_ms
    };
    void on_create(uint64_t sc, uint32_t w, uint32_t h, int32_t present_mode = -1);
    void set_refresh(uint64_t sc, int64_t refresh_ns);
    bool pacing(uint64_t sc, Pacing* out) const;  // false if the swapchain is unknown
    // Swapchains with presents since their last report (marked reported); at most `max`. Copies each ring under the lock.
    size_t take_pacing_due(Pacing* out, size_t max);
    void on_images(uint64_t sc, uint32_t count);
    // Returns outstanding count after the acquire (0 if unknown swapchain).
    uint32_t on_acquire(uint64_t sc, uint32_t index, uint64_t now_ns);
    PresentInfo on_present(uint64_t sc, uint32_t index, uint64_t now_ns);
    void on_destroy(uint64_t sc);
    bool matches_extent(uint32_t w, uint32_t h) const;
    uint32_t outstanding(uint64_t sc) const;
    std::vector<std::pair<uint64_t, uint32_t>> outstanding_all() const;  // (swapchain, outstanding), sorted
    uint64_t presents(uint64_t sc) const;

private:
    struct Sc {
        uint32_t w = 0, h = 0, images = 0;
        uint64_t presents = 0;
        uint64_t acquire_ns[kMaxImages] = {};  // 0 = not acquired
        uint32_t outstanding = 0;
        int32_t present_mode = -1;
        int64_t refresh_ns = -1;
        uint64_t last_present_ns = 0;
        uint64_t reported_presents = 0;  // presents at the last take_pacing_due
        uint32_t ring_n = 0, ring_pos = 0;
        uint32_t ring[kPacingRing] = {};  // interval ns, saturated at UINT32_MAX
    };
    static void fill_pacing(uint64_t sc, const Sc& s, Pacing* out);
    mutable wdb::UMutex mu_;
    std::unordered_map<uint64_t, Sc> map_;
};

// Sorts `ns[0..n)` in place and fills the sample count, nearest-rank percentiles (ms) and implied Hz of `out`.
void summarise_intervals(uint32_t* ns, uint32_t n, SwapchainTracker::Pacing* out);

// ---- per-command-buffer summary ----
enum TargetKind : uint8_t {
    TK_BlitDst = 1,
    TK_CopyDst = 2,
    TK_Rt = 4,
    TK_Barrier = 8,
    TK_ToPresent = 16,  // barrier whose newLayout is PRESENT_SRC_KHR
    TK_Clear = 32,
    TK_Swapchain = 64,  // hint set by the hooks: the Bloom filter says "swapchain image"; kept in preference when full
};

struct CmdSummary {
    static constexpr int kMaxTargets = 6;
    struct Target {
        uint64_t image = 0;
        uint8_t kinds = 0;
    };
    uint64_t pool = 0;  // owning VkCommandPool, 0 if unknown (kept across reset)
    uint64_t rec = 0;  // recording sequence (1-based, increments at every vkBeginCommandBuffer)
    uint32_t draws = 0, dispatches = 0, copies = 0, blits = 0, clears = 0, barriers = 0, renderings = 0;
    Target targets[kMaxTargets];
    uint8_t ntargets = 0;
    uint32_t dropped_targets = 0;
    void reset(uint64_t rec_seq);
    void note_target(uint64_t image, uint8_t kind);
};

class CmdSummaryTable {
public:
    // Locks the shard of `cb`, finds or creates its summary and calls f(CmdSummary&).
    template <class F>
    void with(uint64_t cb, F&& f) {
        Shard& s = shard(cb);
        std::lock_guard<wdb::UMutex> lock(s.mu);
        f(s.map[cb]);
    }
    // Pointer to the (found or created) summary. Stable until the entry is erased, which bumps
    // generation(); hot paths cache it per thread, keyed by (cb, generation). Command buffers are
    // externally synchronised, so the caller needs no lock to update its own summary.
    CmdSummary* get(uint64_t cb);
    uint64_t generation() const { return gen_.load(std::memory_order_relaxed); }
    uint64_t begin(uint64_t cb);        // resets, returns the new recording sequence
    CmdSummary snapshot(uint64_t cb);   // copy (zero summary if unknown)
    void erase(uint64_t cb);
    size_t erase_pool(uint64_t pool);   // vkDestroyCommandPool
    size_t size() const;

private:
    static constexpr size_t kShards = 32;
    std::atomic<uint64_t> gen_{1};
    struct Shard {
        mutable wdb::UMutex mu;
        std::unordered_map<uint64_t, CmdSummary> map;
    };
    static size_t index(uint64_t cb) { return static_cast<size_t>((cb >> 4) * 0x9E3779B97F4A7C15ull >> 59) % kShards; }
    Shard& shard(uint64_t cb) { return shards_[index(cb)]; }
    Shard shards_[kShards];
};

// ---- small per-thread cache of command buffer summaries ----
// Each thread records into a handful of command buffers; a single entry thrashes as soon as two are
// interleaved. Fully associative over kEntries with round-robin replacement; entries are only valid for
// the CmdSummaryTable generation they were stored under (any erase bumps it and empties the cache).
// Not thread safe: one instance per thread (thread_local).
class SummaryCache {
public:
    static constexpr size_t kEntries = 8;
    CmdSummary* find(uint64_t cb, uint64_t generation) {
        if (gen_ != generation) return nullptr;
        if (cb_[last_] == cb && p_[last_]) return p_[last_];
        for (size_t i = 0; i < kEntries; ++i) {
            if (cb_[i] == cb && p_[i]) {
                last_ = i;
                return p_[i];
            }
        }
        return nullptr;
    }
    void put(uint64_t cb, uint64_t generation, CmdSummary* p) {
        if (gen_ != generation) {
            for (size_t i = 0; i < kEntries; ++i) p_[i] = nullptr;
            gen_ = generation;
        }
        last_ = next_;
        next_ = (next_ + 1) % kEntries;
        cb_[last_] = cb;
        p_[last_] = p;
    }

private:
    uint64_t gen_ = 0;
    uint64_t cb_[kEntries] = {};
    CmdSummary* p_[kEntries] = {};
    size_t last_ = 0, next_ = 0;
};

// ---- WDB_RECON_CMDBUF ----
enum class CmdbufMode { Interesting, All, Off };
// "interesting" (default, also for empty/unknown input), "all", "off"; case-insensitive.
// `ok` (optional) is false when a non-empty value was not recognised.
CmdbufMode parse_cmdbuf_mode(const std::string& s, bool* ok = nullptr);
const char* to_string(CmdbufMode m);

// True if the summary writes an image for which `is_tracked(image)` holds (copy/blit/resolve/clear
// destination or colour attachment; barriers alone do not count).
template <class Pred>
bool writes_tracked(const CmdSummary& s, Pred&& is_tracked) {
    constexpr uint8_t kWrites = TK_Rt | TK_BlitDst | TK_CopyDst | TK_Clear;
    for (int i = 0; i < s.ntargets; ++i) {
        if ((s.targets[i].kinds & kWrites) && is_tracked(s.targets[i].image)) return true;
    }
    return false;
}

// Full per-submit SUBMIT/BATCH lines: the first `first_n` frames and anything inside the WDB_RECON_FRAMES window.
// After that only the aggregated FRAME_CMDBUFS / STATS / present / acquire lines remain.
inline bool submit_lines_enabled(uint64_t frame, uint64_t first_n, const FrameWindow& w) {
    return frame < first_n || w.contains(frame);
}

// Whether a CMDBUF line is emitted for a command buffer.
inline bool should_log_cmdbuf(CmdbufMode m, bool in_frame_window, bool writes_tracked_image) {
    switch (m) {
        case CmdbufMode::All: return true;
        case CmdbufMode::Off: return false;
        case CmdbufMode::Interesting: return in_frame_window || writes_tracked_image;
    }
    return false;
}

// ---- per-frame, per-queue aggregation (FRAME_CMDBUFS) ----
struct FrameTotals {
    uint64_t submits = 0, cmdbufs = 0, draws = 0, dispatches = 0, copies = 0, blits = 0, barriers = 0;
};
class FrameAggregator {
public:
    void add_submit(uint64_t queue);  // one vkQueueSubmit* call
    void add_batch(uint64_t queue, uint32_t cmdbufs, uint32_t draws, uint32_t dispatches, uint32_t copies, uint32_t blits,
                   uint32_t barriers);
    static constexpr size_t kMaxQueues = 32;
    using Entry = std::pair<uint64_t, FrameTotals>;
    // Calls f(queue, const FrameTotals&) for every queue with activity since the previous drain, sorted by queue
    // key, and resets. No heap allocation: a snapshot is taken into a fixed array under the lock, f runs outside it.
    // Queues beyond kMaxQueues fold into the last slot.
    template <class F>
    void drain(F&& f) {
        Entry tmp[kMaxQueues];
        size_t n = take(tmp);
        for (size_t i = 0; i < n; ++i) f(tmp[i].first, tmp[i].second);
    }

private:
    size_t take(Entry* out);  // active entries sorted by queue, resets all
    wdb::UMutex mu_;
    Entry v_[kMaxQueues];
    size_t n_ = 0;
    FrameTotals& slot(uint64_t queue);
};

// ---- accumulate-and-drain counters keyed by a non-zero id (thread id, queue index + 1, ...) ----
class DeltaCounters {
public:
    static constexpr size_t kSlots = 64;
    void add(uint64_t key, uint64_t n = 1);
    // Returns (key, count) for every key with a non-zero count since the last drain, and zeroes them.
    std::vector<std::pair<uint64_t, uint64_t>> drain();
    uint64_t take_overflow() { return overflow_.exchange(0, std::memory_order_relaxed); }

private:
    struct Slot {
        std::atomic<uint64_t> key{0};
        std::atomic<uint64_t> count{0};
    };
    Slot slots_[kSlots];
    std::atomic<uint64_t> overflow_{0};
};

// ---- "is it time yet" gate, lock-free; the first call arms it ----
class PeriodicGate {
public:
    bool due(uint64_t now_ns, uint64_t period_ns);

private:
    std::atomic<uint64_t> next_{0};
};

// ---- at most `max_per_window` events per window; counts what it suppressed ----
class RateLimiter {
public:
    RateLimiter(uint32_t max_per_window, uint64_t window_ns) : max_(max_per_window), window_(window_ns) {}
    bool allow(uint64_t now_ns);
    uint64_t take_suppressed();

private:
    wdb::UMutex mu_;
    uint32_t max_;
    uint64_t window_;
    uint64_t start_ = 0;
    uint32_t count_ = 0;
    uint64_t suppressed_ = 0;
};

// ---- per-memory-type running totals ----
class MemTotals {
public:
    struct Key {
        uint32_t dev, type;
        bool operator<(const Key& o) const { return dev != o.dev ? dev < o.dev : type < o.type; }
    };
    struct Total {
        uint64_t allocs = 0, bytes = 0, frees = 0, freed_bytes = 0;
        bool dirty = false;
    };
    void on_alloc(uint32_t dev, uint32_t type, uint64_t size);
    void on_free(uint32_t dev, uint32_t type, uint64_t size);
    // Totals for every key changed since the previous call.
    std::vector<std::pair<Key, Total>> drain_dirty();

private:
    wdb::UMutex mu_;
    std::vector<std::pair<Key, Total>> v_;
};

uint64_t mono_ns();
uint64_t current_tid();

}  // namespace wdb::recon
