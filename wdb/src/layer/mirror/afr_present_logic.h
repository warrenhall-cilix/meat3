// AFR Stage 2b, the deferred present (docs/stage2b/P1-present-thread.md): the pure decisions, no layer state. Which path a
// present takes, how deep a swapchain may run ahead, how late real results are reported, the device FIFO of records and
// the B-submit watchdog's scan. Includes Vulkan for the enums only; unit-tested in tests/unit/test_afr_present_logic.cpp.
#pragma once

#include <vulkan/vulkan_core.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string_view>

namespace wdb::mirror::afr {

// vkDestroySemaphore / vkDestroyFence under the deferred present: drain first when a present thread runs and records are
// queued (the application's presents precede its destroy; the real ones must too). Nothing queued: no wait at all.
constexpr bool destroy_needs_drain(bool thread_running, uint32_t queued) { return thread_running && queued > 0; }

inline constexpr uint32_t kMaxHand = 8;             // swapchains in one deferrable present
inline constexpr uint32_t kMaxRecords = 8;          // queued records per device
inline constexpr uint32_t kMaxDepth = 3;            // WDB_AFR_DEPTH upper bound
inline constexpr uint32_t kRing = kMaxRecords + 2;  // ring entries per queue family
inline constexpr uint32_t kMaxRects = 64;           // VkPresentRegionsKHR rectangles copied into a record
inline constexpr uint32_t kBWatchSlots = 8;         // B submits watched at once (BWatch)

// WDB_TEST_AFR_PRESENT_RESULT: the present thread reports `r` for the record of `frame` after a successful real present.
struct PresentResultHook {
    uint64_t frame = 0;
    VkResult r = VK_SUCCESS;
};
inline constexpr uint32_t kMaxResultHooks = 4;
// WDB_AFR_DEPTH's default under exec=owner (exec=both: 0, so that the oracle stays Stage 2a, DECISIONS item 4).
inline constexpr uint32_t kDefaultDepthOwner = 2;

// "0".."3" (kMaxDepth). False: malformed or out of range.
// The handover figures the layer reports leave out what only the diagnostics add (pre-mortem 5): the DEBUG pixel scan, the
// WDB_AFR_VERIFY compare and its wait for A's own copy. `span` is the measured interval, `excluded` the time those took
// inside it (timestamps around them); never below 0.
// WDB_AFR_PT_POLL (docs/AFR.md 19.4): how long one slice of a present-thread wait may be. P8 cut a wait to the poll period
// only when a queued record needed its fence polled when the wait BEGAN; a record queued during the wait (on the pair: the next
// A frame, let through the depth bound by the release just made) was then first looked at when the wait ended, its completion
// stamped late and inexact, so the pacer's A estimator got 1-3 samples a run (all from the first frames) and AFR_LAT's render_a
// read 11 ms for 7 ms of work. `always` (WDB_AFR_PT_POLL=always, off by default: measured no better on every configuration,
// docs/AFR.md 19.4; exec=owner with the accounting): every slice is cut to the poll period, so a record queued mid-wait is
// polled within one period.
inline uint64_t pt_wait_slice_ns(bool always, bool polling, uint64_t slice_ns, uint64_t poll_ns) {
    return (always || polling) && poll_ns < slice_ns ? poll_ns : slice_ns;
}

inline uint64_t minus_diag(uint64_t span, uint64_t excluded) { return excluded >= span ? 0 : span - excluded; }
// The present thread's diagnostics clock: its total time in diagnostics up to `now` (an interval in progress counts up to
// now), so a record's handover figure also leaves out the diagnostics it queued behind. Written by the present thread only;
// a reader racing diag_end can count the finishing interval twice: the exclusion is then smaller, never larger, than the
// truth (the reported handover errs high).
struct DiagClock {
    std::atomic<uint64_t> total_ns{0};
    std::atomic<uint64_t> start_ns{0};  // 0 = not in a diagnostic now
};
inline uint64_t diag_clock(const DiagClock& c, uint64_t now) {
    const uint64_t tot = c.total_ns.load(std::memory_order_acquire);
    const uint64_t s = c.start_ns.load(std::memory_order_acquire);
    return tot + (s && now > s ? now - s : 0);
}
inline void diag_begin(DiagClock& c, uint64_t now) { c.start_ns.store(now, std::memory_order_release); }
inline void diag_end(DiagClock& c, uint64_t now) {
    const uint64_t s = c.start_ns.load(std::memory_order_relaxed);
    if (s && now > s) c.total_ns.fetch_add(now - s, std::memory_order_release);
    c.start_ns.store(0, std::memory_order_release);
}

inline bool parse_depth(std::string_view v, uint32_t* out) {
    if (v.size() != 1 || v[0] < '0' || v[0] > static_cast<char>('0' + kMaxDepth)) return false;
    *out = static_cast<uint32_t>(v[0] - '0');
    return true;
}
// "<frame>:<suboptimal|out_of_date|surface_lost>[,...]", up to kMaxResultHooks entries. False: malformed (nothing kept).
inline bool parse_present_results(std::string_view v, PresentResultHook* out, uint32_t* n) {
    *n = 0;
    while (!v.empty()) {
        const size_t comma = v.find(',');
        const std::string_view item = v.substr(0, comma);
        v = comma == std::string_view::npos ? std::string_view{} : v.substr(comma + 1);
        const size_t colon = item.find(':');
        if (colon == std::string_view::npos || colon == 0 || *n == kMaxResultHooks) return *n = 0, false;
        uint64_t f = 0;
        for (char c : item.substr(0, colon)) {
            if (c < '0' || c > '9' || f > (UINT64_MAX - 9) / 10) return *n = 0, false;
            f = f * 10 + static_cast<uint64_t>(c - '0');
        }
        const std::string_view r = item.substr(colon + 1);
        VkResult res;
        if (r == "suboptimal") res = VK_SUBOPTIMAL_KHR;
        else if (r == "out_of_date") res = VK_ERROR_OUT_OF_DATE_KHR;
        else if (r == "surface_lost") res = VK_ERROR_SURFACE_LOST_KHR;
        else return *n = 0, false;
        out[(*n)++] = PresentResultHook{f, res};
    }
    return *n > 0;
}

// ---- swapchain depth (minImageCount raise) ----------------------------------------------------------------------------
enum class DepthReason : uint8_t { Ok, CapsMax, TestMax, SharedMode, Knob, AfrOff };
inline const char* to_string(DepthReason r) {
    switch (r) {
        case DepthReason::Ok: return "ok";
        case DepthReason::CapsMax: return "caps_max";
        case DepthReason::TestMax: return "test_max";
        case DepthReason::SharedMode: return "shared_mode";
        case DepthReason::Knob: return "knob";
        case DepthReason::AfrOff: return "afr_off";
    }
    return "?";
}
struct DepthPlan {
    uint32_t min_images;
    uint32_t depth;
    DepthReason why;
};
// want = max(app_min, caps_min) + knob, capped by caps_max (0 = none) and by test_max when set; never below app_min. The depth
// is what the raise actually bought. Shared present modes keep one image and get no depth.
inline DepthPlan plan_depth(uint32_t app_min, uint32_t caps_min, uint32_t caps_max, uint32_t knob, bool shared, uint32_t test_max) {
    if (shared) return DepthPlan{app_min, 0, DepthReason::SharedMode};
    if (knob == 0) return DepthPlan{app_min, 0, DepthReason::Knob};
    const uint32_t base = app_min > caps_min ? app_min : caps_min;
    const uint32_t want = base + knob;
    uint32_t cap = caps_max;
    DepthReason why = DepthReason::Ok;
    if (cap && want > cap) why = DepthReason::CapsMax;
    if (test_max && (!cap || test_max < cap)) {
        cap = test_max;
        if (want > cap) why = DepthReason::TestMax;
    }
    uint32_t min_images = cap && want > cap ? cap : want;
    if (min_images < app_min) min_images = app_min;
    const uint32_t bought = min_images > base ? min_images - base : 0;
    const uint32_t depth = bought < knob ? bought : knob;
    return DepthPlan{min_images, depth, why};
}

// ---- which path a present takes (P1 section 1.1) ----------------------------------------------------------------------
enum class RecKind : uint8_t { A, B, Stale };
inline const char* to_string(RecKind k) { return k == RecKind::A ? "a" : k == RecKind::B ? "b" : "stale"; }
enum class PresentPath : uint8_t { Stage2a, Inline, DrainThenStage2a, DeferA, DeferB };
inline const char* to_string(PresentPath p) {
    switch (p) {
        case PresentPath::Stage2a: return "stage2a";
        case PresentPath::Inline: return "inline";
        case PresentPath::DrainThenStage2a: return "drain_stage2a";
        case PresentPath::DeferA: return "a";
        case PresentPath::DeferB: return "b";
    }
    return "?";
}
// One presented swapchain as the plan sees it. `made`: it has B proxies and the layer's per-image semaphores, which every
// deferred present waits for; a swapchain without them is never deferred (its present drains the others first).
struct ScView {
    bool afr = false;     // has an AfrSwap
    bool made = false;    // proxies and semaphores exist
    uint32_t depth = 0;   // records it may have queued
    uint32_t queued = 0;  // records it has queued
    bool dead = false;    // its report holds an error that ends the swapchain
};

inline PresentPath plan_present(bool deferral, uint8_t owner, bool b_usable, bool has_b_queue, bool pnext_ok, const ScView* sc, uint32_t n) {
    if (!deferral) return PresentPath::Stage2a;
    bool any_queued = false, any_made = false, blocking = n > kMaxHand || !pnext_ok, any_dead = false;
    for (uint32_t i = 0; i < n; ++i) {
        any_queued = any_queued || sc[i].queued > 0;
        any_made = any_made || sc[i].made;
        any_dead = any_dead || sc[i].dead;
        if (!sc[i].afr || !sc[i].made || sc[i].depth == 0) blocking = true;
    }
    if (blocking) return any_queued ? PresentPath::DrainThenStage2a : PresentPath::Stage2a;
    const bool can_b = owner == 1 && any_made && b_usable && has_b_queue;
    if (!can_b && !any_queued) return PresentPath::Inline;
    if (can_b && !any_dead) return PresentPath::DeferB;
    return PresentPath::DeferA;
}

// The application's present must wait before it may enqueue: a swapchain is at its depth, or the device FIFO is full.
inline bool needs_headroom(const ScView* sc, uint32_t n, uint32_t fifo_count, uint32_t fifo_cap) {
    if (fifo_count >= fifo_cap) return true;
    for (uint32_t i = 0; i < n; ++i)
        if (sc[i].queued >= sc[i].depth) return true;
    return false;
}

// ---- late results (P1 section 6.2) ------------------------------------------------------------------------------------
inline int result_rank(VkResult r) {
    switch (r) {
        case VK_SUCCESS: return 0;
        case VK_SUBOPTIMAL_KHR: return 1;
        case VK_ERROR_DEVICE_LOST: return 7;
        case VK_ERROR_SURFACE_LOST_KHR: return 6;
        case VK_ERROR_OUT_OF_DATE_KHR: return 5;
        case VK_ERROR_FULL_SCREEN_EXCLUSIVE_MODE_LOST_EXT: return 4;
        default: return r < 0 ? 3 : 0;
    }
}
inline VkResult worse(VkResult a, VkResult b) { return result_rank(b) > result_rank(a) ? b : a; }
inline bool ends_swapchain(VkResult r) {
    return r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_ERROR_SURFACE_LOST_KHR || r == VK_ERROR_FULL_SCREEN_EXCLUSIVE_MODE_LOST_EXT;
}

// Per swapchain: the last real present result and the worst one not yet delivered to the application.
struct Report {
    VkResult last = VK_SUCCESS;
    VkResult pending = VK_SUCCESS;
    bool has_pending = false;
};
inline void report_real(Report& r, VkResult real) {
    r.last = real;
    if (real != VK_SUCCESS) {
        r.pending = r.has_pending ? worse(r.pending, real) : real;
        r.has_pending = true;
    }
}
inline VkResult report_for_present(Report& r) {
    const VkResult out = r.has_pending ? worse(r.pending, r.last) : r.last;
    r.has_pending = false;
    r.pending = VK_SUCCESS;
    return out;
}
// An acquire delivers only the results that end the swapchain (no A call then); everything else waits for the next present.
inline VkResult report_for_acquire(Report& r) {
    if (r.has_pending && ends_swapchain(r.pending)) {
        const VkResult out = r.pending;
        r.has_pending = false;
        r.pending = VK_SUCCESS;
        return out;
    }
    return VK_SUCCESS;
}
// A's own acquire result merged with the report: a pending SUBOPTIMAL turns SUCCESS into SUBOPTIMAL; an acquire that itself
// fails delivers (and clears) any pending result it outranks or equals.
inline VkResult acquire_merge(Report& r, VkResult a) {
    if (!r.has_pending) return a;
    if (a == VK_SUCCESS && r.pending == VK_SUBOPTIMAL_KHR) {
        r.has_pending = false;
        r.pending = VK_SUCCESS;
        return VK_SUBOPTIMAL_KHR;
    }
    if (a != VK_SUCCESS && result_rank(r.pending) <= result_rank(a)) {
        r.has_pending = false;
        r.pending = VK_SUCCESS;
    }
    return a;
}

// ---- the device FIFO of records ---------------------------------------------------------------------------------------
// Order and per-key counts only; the payload of seq s lives in the caller's array at s % N. seq starts at 1.
template <uint32_t N>
class RecordFifo {
public:
    bool full() const { return count_ == N; }
    bool empty() const { return count_ == 0; }
    uint32_t size() const { return count_; }
    uint64_t next_seq() const { return next_; }
    uint64_t push(const uint64_t* keys, uint32_t n) {
        const uint64_t s = next_++;
        Entry& e = e_[s % N];
        e.seq = s;
        e.n = n > kMaxHand ? kMaxHand : n;
        for (uint32_t i = 0; i < e.n; ++i) e.keys[i] = keys[i];
        ++count_;
        return s;
    }
    uint64_t front_seq() const { return count_ ? next_ - count_ : 0; }
    void pop() {
        if (count_) --count_;
    }
    uint32_t count(uint64_t key) const {
        uint32_t c = 0;
        for (uint64_t s = next_ - count_; s < next_; ++s) {
            const Entry& e = e_[s % N];
            for (uint32_t i = 0; i < e.n; ++i)
                if (e.keys[i] == key) {
                    ++c;
                    break;
                }
        }
        return c;
    }
    // The newest seq whose record satisfies p(seq, keys, n), 0 when none.
    template <class Pred>
    uint64_t last_matching(Pred p) const {
        for (uint64_t s = next_; s-- > next_ - count_;) {
            const Entry& e = e_[s % N];
            if (p(s, e.keys, e.n)) return s;
        }
        return 0;
    }

private:
    struct Entry {
        uint64_t seq = 0;
        uint32_t n = 0;
        uint64_t keys[kMaxHand] = {};
    };
    Entry e_[N];
    uint64_t next_ = 1;
    uint32_t count_ = 0;
};

// ---- the B-submit watchdog (P1 section 9) -----------------------------------------------------------------------------
// slots[i]: mono_ns at the entry of a B submit in progress, 0 = free. tripped[i]: the entry time a trip was already reported
// for (one trip per submit). Returns the number of new trips, the oldest age in *age_ns.
inline uint32_t watchdog_scan(const std::atomic<uint64_t>* slots, uint64_t* tripped, uint32_t n, uint64_t now, uint64_t limit_ns, uint64_t* age_ns) {
    uint32_t trips = 0;
    for (uint32_t i = 0; i < n; ++i) {
        const uint64_t t = slots[i].load(std::memory_order_acquire);
        if (!t || t == tripped[i] || now < t || now - t <= limit_ns) continue;
        tripped[i] = t;
        if (!trips || now - t > *age_ns) *age_ns = now - t;
        ++trips;
    }
    return trips;
}

// ---- WDB_AFR_VERIFY across different rasterisers (chaos exec H9, docs/CHAOS_EXEC.md 3.9) --------------------------------------
// The size of the difference between A's rendering of a frame (a) and B's (b), `texels` tightly packed texels of format f.
// px: texels compared; diff_px: texels with a channel delta above the tolerance; max_delta: the largest channel delta on the
// 0..255 scale; supported: the format is decoded per channel (else the caller compares bytes only); exact: a == b byte for byte.
struct VerifyDiff {
    uint64_t px = 0, diff_px = 0;
    uint32_t max_delta = 0;
    bool supported = true;
    bool exact = true;
};

namespace vdiff {
inline float half_to_float(uint16_t h) {
    const int e = (h >> 10) & 0x1f;
    const int m = h & 0x3ff;
    // No std::ldexp: the layer must not need libm (scripts/check-abi.sh). A normal half is rebuilt as a float's bits; a
    // subnormal is m * 2^-24, exact as a multiplication by that power of two.
    float v;
    if (e == 0) v = static_cast<float>(m) * (1.0f / 16777216.0f);  // zero / subnormal
    else if (e == 31) v = m ? std::numeric_limits<float>::quiet_NaN() : std::numeric_limits<float>::infinity();
    else {
        const uint32_t bits = (static_cast<uint32_t>(e - 15 + 127) << 23) | (static_cast<uint32_t>(m) << 13);
        std::memcpy(&v, &bits, sizeof v);
    }
    return (h & 0x8000) ? -v : v;
}
// Per-channel layout of the formats decoded: kind 0 = bytes (UNORM / SRGB / UINT, 8 bits a channel), 1 = A2R10G10B10-style
// packed 32 bits, 2 = four halves. size = bytes per texel; 0 = not decoded.
struct Layout {
    uint32_t size = 0;
    uint32_t kind = 0;
};
inline Layout layout_of(VkFormat f) {
    switch (f) {
        case VK_FORMAT_R8_UNORM: case VK_FORMAT_R8_SRGB: case VK_FORMAT_R8_UINT: return {1, 0};
        case VK_FORMAT_R8G8_UNORM: case VK_FORMAT_R8G8_SRGB: case VK_FORMAT_R8G8_UINT: return {2, 0};
        case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SRGB: case VK_FORMAT_R8G8B8A8_UINT:
        case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_B8G8R8A8_SRGB: case VK_FORMAT_B8G8R8A8_UINT:
        case VK_FORMAT_A8B8G8R8_UNORM_PACK32: case VK_FORMAT_A8B8G8R8_SRGB_PACK32: case VK_FORMAT_A8B8G8R8_UINT_PACK32: return {4, 0};
        case VK_FORMAT_A2R10G10B10_UNORM_PACK32: case VK_FORMAT_A2B10G10R10_UNORM_PACK32: return {4, 1};
        case VK_FORMAT_R16G16B16A16_SFLOAT: return {8, 2};
        default: return {0, 0};
    }
}
inline uint32_t absdiff(uint32_t a, uint32_t b) { return a > b ? a - b : b - a; }
}  // namespace vdiff

// Per texel of format f, per channel |a - b|: 8-bit channels on the byte; A2R10G10B10 / A2B10G10R10 (UNORM): the 10-bit channels
// in native units against ceil(tol * 1023 / 255) (a 1-LSB difference never vanishes by rounding), the 2-bit alpha against tol on the
// 0..255 scale (one step = 85); R16G16B16A16_SFLOAT: |a - b| of the halves as floats, times 255, rounded up (NaN or infinity on one
// side only: 255). A texel differs when a channel is above the tolerance. Any other format: supported = false, exact from the bytes.
inline VerifyDiff verify_diff(const uint8_t* a, const uint8_t* b, size_t texels, VkFormat f, uint32_t tol) {
    VerifyDiff d;
    d.px = texels;
    const vdiff::Layout l = vdiff::layout_of(f);
    if (!l.size) {
        d.supported = false;
        for (size_t i = 0; i < texels && d.exact; ++i) d.exact = a[i] == b[i];  // caller passes bytes as texels for an unknown format
        return d;
    }
    const uint32_t tol10 = (tol * 1023u + 254u) / 255u;  // ceil(tol * 1023 / 255)
    for (size_t t = 0; t < texels; ++t) {
        const uint8_t* pa = a + t * l.size;
        const uint8_t* pb = b + t * l.size;
        bool same = true;
        for (uint32_t i = 0; i < l.size && same; ++i) same = pa[i] == pb[i];
        if (same) continue;
        d.exact = false;
        uint32_t mx = 0;  // 0..255 scale
        bool over = false;
        if (l.kind == 0) {
            for (uint32_t c = 0; c < l.size; ++c) {
                const uint32_t dl = vdiff::absdiff(pa[c], pb[c]);
                mx = dl > mx ? dl : mx;
                over = over || dl > tol;
            }
        } else if (l.kind == 1) {
            const uint32_t va = static_cast<uint32_t>(pa[0]) | static_cast<uint32_t>(pa[1]) << 8 | static_cast<uint32_t>(pa[2]) << 16 | static_cast<uint32_t>(pa[3]) << 24;
            const uint32_t vb = static_cast<uint32_t>(pb[0]) | static_cast<uint32_t>(pb[1]) << 8 | static_cast<uint32_t>(pb[2]) << 16 | static_cast<uint32_t>(pb[3]) << 24;
            for (uint32_t c = 0; c < 3; ++c) {
                const uint32_t dl = vdiff::absdiff(va >> (10 * c) & 0x3ffu, vb >> (10 * c) & 0x3ffu);
                const uint32_t s = (dl * 255u + 511u) / 1023u;  // rounded, for the report only
                mx = s > mx ? s : mx;
                over = over || dl > tol10;
            }
            const uint32_t da = vdiff::absdiff(va >> 30, vb >> 30) * 85u;
            mx = da > mx ? da : mx;
            over = over || da > tol;
        } else {
            for (uint32_t c = 0; c < 4; ++c) {
                const uint16_t ha = static_cast<uint16_t>(pa[2 * c] | pa[2 * c + 1] << 8), hb = static_cast<uint16_t>(pb[2 * c] | pb[2 * c + 1] << 8);
                if (ha == hb) continue;
                const float fa = vdiff::half_to_float(ha), fb = vdiff::half_to_float(hb);
                uint32_t s = 255;
                const float df = fa > fb ? fa - fb : fb - fa;
                if (df == df && df < 1.0f) {  // finite and below one: scaled; NaN, infinity or a full step: 255
                    const float x = df * 255.0f;
                    s = static_cast<uint32_t>(x);
                    if (static_cast<float>(s) < x) ++s;
                }
                mx = s > mx ? s : mx;
                over = over || s > tol;
            }
        }
        d.max_delta = mx > d.max_delta ? mx : d.max_delta;
        if (over) ++d.diff_px;
    }
    return d;
}

// tol == 0: exact only. tol > 0: exact, or (!flat && supported && diff_px * 1000 <= px * 5). flat: A's frame is one colour, which must
// match exactly whatever the tolerance (H9).
inline bool verify_ok(const VerifyDiff& d, bool flat, uint32_t tol) {
    if (d.exact) return true;
    if (tol == 0 || flat || !d.supported) return false;
    return d.diff_px * 1000 <= d.px * 5;
}

// True when every texel of p (n bytes, texel bytes each) equals the first: one overlapping compare.
inline bool frame_flat(const uint8_t* p, size_t n, uint32_t texel) {
    if (!p || !texel || n <= texel) return true;
    return std::memcmp(p, p + texel, n - texel) == 0;  // p[i] == p[i + texel] for every i: periodic with the texel
}

// WDB_AFR_VERIFY_TOL: "auto" (-1) or 0..255. False: malformed.
inline bool parse_verify_tol(std::string_view v, int32_t* out) {
    if (v == "auto") {
        *out = -1;
        return true;
    }
    if (v.empty() || v.size() > 3) return false;
    int32_t x = 0;
    for (char c : v) {
        if (c < '0' || c > '9') return false;
        x = x * 10 + (c - '0');
    }
    if (x > 255) return false;
    *out = x;
    return true;
}
// auto: 2 under a chaos pair (caps.hetero), 0 otherwise.
inline uint32_t resolve_verify_tol(int32_t knob, bool hetero) { return knob >= 0 ? static_cast<uint32_t>(knob) : hetero ? 2u : 0u; }

}  // namespace wdb::mirror::afr
