// AFR frame pacer (Stage 2b, ARCH D7; build spec docs/stage2b/P7-pacer-twin-icd.md part A and its critique). Pure and
// clock-injected: timestamps in, a release time out. It reads no clock, calls no Vulkan, takes no lock, allocates nothing
// after construction and uses no libm (the layer must not link libm, scripts/check-abi.sh). Every method is called with
// AfrDev::pace_mu held (afr.cpp, the afr::pace_* wrappers), which serialises the plain fields; PaceStats is written under
// that lock and read lock-free with relaxed atomics. Unit-tested on synthetic traces: tests/unit/test_afr_pace.cpp.
//
// What it decides: for each frame the present thread is about to present on A, when the real vkQueuePresentKHR may be
// issued. It never reorders, never drops, and never holds a frame longer than one target interval (nor 100 ms). A-owned
// frames presented inline from the application's thread are recorded (on_inline), never held.
//
// Wave 2 (DECISIONS 24, the pacing study's defects D1-D5, docs/stage2b/background/pacing-study.md section 9):
//   D1 warm-up ends on the samples the interval uses: B's exact samples, or A's once B has been observed `warmup` times
//      (A the slower card: B's fence is always signalled at the first look and B never yields an exact sample);
//   D2 on_image_done: the same interval statistics from the time A's image was seen complete (img_* fields), next to the
//      release-time ones, which describe the release and not the screen;
//   D3 `late` is judged only against a previous release whose ready time was known (an inline A frame's release is its
//      present call); a frame that is not GPU-bound while the application was blocked by the display or the depth bound
//      is `display_bound`, not `cpu_bound`;
//   D4 exact samples, accepted upper bounds and observations are counted per device (exact_*, ub_*, obs_*);
//   D5 alpha_pm 950 with ema_shift 2 (model evidence only; the two-card run re-examines them).
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string_view>

namespace wdb::mirror::afr::pace {

// ---- WDB_AFR_PACE ------------------------------------------------------------------------------------------------
enum class Mode : uint8_t { Auto, Off };
inline std::optional<Mode> parse_mode(std::string_view s) {
    if (s == "auto") return Mode::Auto;
    if (s == "off") return Mode::Off;
    return std::nullopt;
}
inline const char* to_string(Mode m) { return m == Mode::Off ? "off" : "auto"; }

// ---- WDB_AFR_PACE_POLICY (pacing study section 12) ---------------------------------------------------------------
// release: today's (DECISIONS 23): even RELEASE times; on the application's queue B's copy-in follows the hold.
// image: even IMAGE times on a device whose queues are serialised (one queue on A carries A's frames and B's copy-ins).
//   The present thread submits B's copy-in before the hold and waits for it (as on the own queue); B is released as soon as
//   its image is complete; A is held to B's last image plus half the running estimate of B's image interval, never more
//   than that half past A's own readiness. Recommended with WDB_AFR_DEPTH=3 (at depth 2 the holds throttle the game).
enum class Policy : uint8_t { Release, Image };
inline std::optional<Policy> parse_policy(std::string_view s) {
    if (s == "release") return Policy::Release;
    if (s == "image") return Policy::Image;
    return std::nullopt;
}
inline const char* to_string(Policy p) { return p == Policy::Image ? "image" : "release"; }

// Why a frame was released when it was (the first rule of decide() that applied, or the path that released it).
enum class Why : uint8_t { Metered, Off, Pattern, Warmup, Late, CpuBound, NextReady, Flush, Inline, DisplayBound, kCount };
inline const char* to_string(Why w) {
    static const char* const k[] = {"metered", "off", "pattern", "warmup", "late", "cpu_bound", "next_ready", "flush", "inline", "display_bound"};
    return static_cast<size_t>(w) < sizeof(k) / sizeof(k[0]) ? k[static_cast<size_t>(w)] : "?";
}

enum class Reset : uint8_t { Soft, Hard };

// Compile-time defaults, not knobs: the two-card day measures them through the statistics (spec A3.7). alpha_pm and
// ema_shift as DECISIONS 24 (pacing study 8.5: model evidence); gpu_bound_pm stays 1100.
struct Params {
    uint32_t alpha_pm = 950, ema_shift = 2, outlier_mult = 3, warmup = 8, late_mult = 2, gpu_bound_pm = 1100;
    uint64_t max_interval_ns = 100'000'000;
    bool force_gpu_bound = false;  // WDB_TEST_PACE_FORCE (benches only)
    Policy policy = Policy::Release;  // WDB_AFR_PACE_POLICY (a knob, unlike the constants above)
};

// One frame as the caller saw it. All times are mono_ns() (src/layer/mirror/state.h).
struct FrameIn {
    uint64_t frame = 0;         // AfrDev::frame of the presented frame
    uint8_t owner = 0;          // 0 = A, 1 = B
    uint64_t t_boundary = 0;    // the application's vkQueuePresentKHR entered the layer
    uint64_t t_kick = 0;        // resolved by the caller (afr::pace_boundary): the frame's first forwarded submit, else the
                                // previous present's t_boundary; 0 only before the first present of the device
    uint64_t t_ready = 0;       // the frame's image is complete as far as the caller can tell
    bool ready_known = false;   // t_ready is a readiness time (a fence was seen signalled), not just "now"
    bool sample_ok = false;     // t_ready is an accurate completion time: the caller blocked in the fence wait, or its first
                                // poll found the fence unsignalled. A fence already signalled at the first look only bounds
                                // the completion from above: no service sample then (critique 4)
    uint64_t t_done = 0;        // the completion as an earlier poll of the queued record saw it (0: none). When set, the
                                // estimators take it (exact when done_exact) instead of t_ready; the release rule keeps t_ready
    bool done_exact = false;    // an earlier look found the fence unsignalled: t_done is within one poll period
    bool app_blocked = false;   // the application's present of this frame (or an acquire before it) waited for the display
                                // or the depth bound: its cadence is back-pressure, not its own CPU time (D3)
};

struct Decision {
    uint64_t release_at = 0;
    uint64_t interval_ns = 0;   // I at decision time (0 before any service sample)
    Why why = Why::Off;
};

// ---- histograms -------------------------------------------------------------------------------------------------
// Fixed linear histogram for frame-scale durations: 400 buckets of 250 us (0..100 ms) plus one overflow bucket.
inline constexpr uint32_t kHistBuckets = 401;
inline constexpr uint64_t kHistBucketNs = 250'000;

namespace detail {
// Upper edge of the bucket holding rank ceil(n*pct/100), clamped to max; 0 when empty. `at(i)` reads bucket i.
template <class At>
uint64_t percentile(At at, uint64_t n, uint64_t max_ns, uint32_t pct) {
    if (n == 0) return 0;
    if (pct > 100) pct = 100;
    uint64_t rank = (n * pct + 99) / 100;
    if (rank == 0) rank = 1;
    uint64_t cum = 0;
    for (uint32_t i = 0; i < kHistBuckets; ++i) {
        cum += at(i);
        if (cum >= rank) {
            if (i + 1 == kHistBuckets) return max_ns;  // overflow bucket: only the max is known
            const uint64_t edge = static_cast<uint64_t>(i + 1) * kHistBucketNs;
            return edge < max_ns ? edge : max_ns;
        }
    }
    return max_ns;  // a reader raced a writer (count ahead of the buckets): the max is still an upper bound
}
inline uint32_t bucket_of(uint64_t ns) {
    const uint64_t b = ns / kHistBucketNs;
    return b >= kHistBuckets - 1 ? kHistBuckets - 1 : static_cast<uint32_t>(b);
}
}  // namespace detail

// A plain copy of a histogram (window statistics: taken under pace_mu, formatted after it is released).
struct HistSnap {
    uint64_t b[kHistBuckets] = {};
    uint64_t n = 0, sum_ns = 0, max_ns = 0;
    uint64_t percentile_ns(uint32_t pct) const {
        return detail::percentile([this](uint32_t i) { return b[i]; }, n, max_ns, pct);
    }
};

// Single writer (calls are serialised by AfrDev::pace_mu), lock-free readers (log_stats); relaxed atomics: a reader may
// see a sample half-recorded, which only ever skews a percentile by one sample.
class IntervalHist {
public:
    static constexpr uint32_t kBuckets = kHistBuckets;
    static constexpr uint64_t kBucketNs = kHistBucketNs;
    void record(uint64_t ns) {
        b_[detail::bucket_of(ns)].fetch_add(1, std::memory_order_relaxed);
        n_.fetch_add(1, std::memory_order_relaxed);
        sum_.fetch_add(ns, std::memory_order_relaxed);
        if (ns > max_.load(std::memory_order_relaxed)) max_.store(ns, std::memory_order_relaxed);
    }
    uint64_t count() const { return n_.load(std::memory_order_relaxed); }
    uint64_t max_ns() const { return max_.load(std::memory_order_relaxed); }
    uint64_t sum_ns() const { return sum_.load(std::memory_order_relaxed); }
    uint64_t percentile_ns(uint32_t pct) const {
        return detail::percentile([this](uint32_t i) { return b_[i].load(std::memory_order_relaxed); }, count(), max_ns(), pct);
    }
    void clear() {
        for (auto& x : b_) x.exchange(0, std::memory_order_relaxed);
        n_.exchange(0, std::memory_order_relaxed);
        sum_.exchange(0, std::memory_order_relaxed);
        max_.exchange(0, std::memory_order_relaxed);
    }
    // Copies into `out` and, with `clear_after`, empties the histogram (the window fields; under pace_mu).
    void snapshot(HistSnap& out, bool clear_after) {
        for (uint32_t i = 0; i < kBuckets; ++i)
            out.b[i] = clear_after ? b_[i].exchange(0, std::memory_order_relaxed) : b_[i].load(std::memory_order_relaxed);
        out.n = clear_after ? n_.exchange(0, std::memory_order_relaxed) : count();
        out.sum_ns = clear_after ? sum_.exchange(0, std::memory_order_relaxed) : sum_ns();
        out.max_ns = clear_after ? max_.exchange(0, std::memory_order_relaxed) : max_ns();
    }

private:
    std::atomic<uint64_t> b_[kBuckets] = {};
    std::atomic<uint64_t> n_{0}, sum_{0}, max_{0};
};

// Everything AFR_PACE prints; written under pace_mu, read lock-free (the window fields: snapshot under pace_mu).
struct PaceStats {
    std::atomic<uint64_t> releases{0}, releases_a{0}, releases_b{0}, held{0}, late{0}, runts{0};
    std::atomic<uint64_t> by_why[static_cast<size_t>(Why::kCount)] = {};
    std::atomic<uint64_t> hold_sum_ns{0}, alt_num_ns{0}, alt_den_ns{0};
    std::atomic<uint64_t> resets_soft{0}, resets_hard{0};
    std::atomic<uint64_t> stale_releases{0};  // releases that arrived out of order (critique 1): counted, no interval
    IntervalHist ft_all, ft_a, ft_b, hold, anim_err;  // cumulative
    IntervalHist win_ft, win_hold;                     // since the previous AFR_PACE line of this device
    std::atomic<uint64_t> win_alt_num_ns{0}, win_alt_den_ns{0}, win_releases{0};
    // gauges, refreshed by every decide / release
    std::atomic<uint64_t> g_interval_ns{0}, g_svc_a_ns{0}, g_svc_b_ns{0}, g_c_app_ns{0};
    std::atomic<uint32_t> g_samples_a{0}, g_samples_b{0};
    std::atomic<uint8_t> g_gpu_bound{0}, g_last_why{0};
    // D4: per device, exact service samples, upper bounds that lowered the estimate, frames observed with a ready time
    std::atomic<uint64_t> exact[2] = {}, ub[2] = {}, obs[2] = {};
    // D2: intervals between consecutive frames' "image complete on A" times (on_image_done), cumulative
    IntervalHist img_ft;
    std::atomic<uint64_t> img_n{0}, img_alt_num_ns{0}, img_alt_den_ns{0};
    // WDB_AFR_PACE_POLICY=image: the running estimate of B's image interval (gauge) and the A frames held by its rule
    std::atomic<uint64_t> g_bimg_iv_ns{0}, img_held_a{0};
    // The estimator as the last hard reset that cleared one with samples found it (a swapchain destroyed or created, AFR off).
    // The gauges above are current and therefore 0 on the line logged at device destruction, after the swapchain went: these
    // keep what the pacer had learnt. 0 until such a reset.
    std::atomic<uint64_t> hr_interval_ns{0}, hr_svc_a_ns{0}, hr_svc_b_ns{0}, hr_c_app_ns{0};
    std::atomic<uint32_t> hr_samples_a{0}, hr_samples_b{0};
};

// The window part of PaceStats, copied and cleared in one go (Pacer::take_window, under pace_mu).
struct WindowSnap {
    HistSnap ft, hold;
    uint64_t alt_num_ns = 0, alt_den_ns = 0, releases = 0;
};

// 1000 * num / den without overflow for any realistic run; 0 when den == 0.
inline uint64_t per_mille(uint64_t num, uint64_t den) {
    if (den == 0) return 0;
    if (num <= UINT64_MAX / 1000) return num * 1000 / den;
    const uint64_t d = den / 1000;
    return d ? num / d : UINT64_MAX;
}

// ---- the pacer ---------------------------------------------------------------------------------------------------
class Pacer {
public:
    Pacer(Mode m, bool alternating, Params p = {}) : p_(p), mode_(m), alternating_(alternating) {
        if (p_.warmup == 0) p_.warmup = 1;
        refresh_gauges(0);
    }

    // Every present on the device (inline or queued), at entry: the application's cadence.
    // The sample is the mean of the last two intervals: a GPU-bound application under AFR presents in bunched pairs
    // (2 / 30 ms), and an EMA of single intervals with weight 1/4 (DECISIONS 24) swings by about 12 % around the mean,
    // across the 1.1 x I GPU-bound threshold, every frame. Over a pair the cadence is steady.
    void on_boundary(uint64_t t_boundary) {
        if (prev_boundary_ != 0 && prev2_boundary_ != 0 && t_boundary >= prev2_boundary_) {
            const uint64_t dt = (t_boundary - prev2_boundary_) / 2;
            if (c_samples_ == 0) c_app_ = dt;
            else c_app_ = static_cast<uint64_t>(ema(static_cast<int64_t>(c_app_), static_cast<int64_t>(dt)));
            if (c_samples_ < 0xFFFF) ++c_samples_;
            st_.g_c_app_ns.store(c_app_, std::memory_order_relaxed);
        }
        if (t_boundary >= prev_boundary_) {
            prev2_boundary_ = prev_boundary_;
            prev_boundary_ = t_boundary;
        }
    }

    // The release time for frame f (spec A3.2). A re-decision for the same frame never moves the time later.
    Decision decide(const FrameIn& f, bool next_ready) {
        const uint64_t I = interval_ns();
        const bool gb = gpu_bound(I);
        refresh_gauges(I);
        Decision d{f.t_ready, I, Why::Off};
        if (mode_ == Mode::Off) d.why = Why::Off;
        else if (!alternating_) d.why = Why::Pattern;
        else if (!have_prev_release_ || !warm()) d.why = Why::Warmup;
        else if (prev_ready_known_ && f.t_ready > prev_release_ + static_cast<uint64_t>(p_.late_mult) * I) d.why = Why::Late;
        else if (!gb) d.why = f.app_blocked ? Why::DisplayBound : Why::CpuBound;
        else if (p_.policy == Policy::Image && f.owner == 1) d.why = Why::Metered;  // B: released when its image is complete
        else if (p_.policy == Policy::Image && have_bimg_iv_) {
            // A: half of B's image interval after B's last image. No next_ready bypass: the hold is bounded by that half.
            const uint64_t half = bimg_iv_ / 2;
            const uint64_t target = bimg_t_ + half;
            const uint64_t cap = f.t_ready + half;
            const uint64_t at = target < cap ? target : cap;
            d.release_at = at > f.t_ready ? at : f.t_ready;
            d.why = Why::Metered;
        } else if (next_ready) d.why = Why::NextReady;
        else {
            const uint64_t target = prev_release_ + I * p_.alpha_pm / 1000;
            const uint64_t cap = f.t_ready + I;
            const uint64_t at = target < cap ? target : cap;
            d.release_at = at > f.t_ready ? at : f.t_ready;
            d.why = Why::Metered;
        }
        if (pending_ && pending_frame_ == f.frame) {
            if (d.release_at < pending_release_at_) {
                pending_release_at_ = d.release_at;
                pending_why_ = d.why;
            }
        } else {
            pending_ = true;
            pending_frame_ = f.frame;
            pending_t_ready_ = f.t_ready;
            pending_release_at_ = d.release_at;
            pending_why_ = d.why;
        }
        d.release_at = pending_release_at_;
        d.why = pending_why_;
        st_.g_last_why.store(static_cast<uint8_t>(d.why), std::memory_order_relaxed);
        return d;
    }

    // The pending decision becomes "release now" (drain, destroy, AFR off, B degraded with records queued, shutdown).
    void flush() {
        if (!pending_) return;
        pending_release_at_ = pending_t_ready_;
        pending_why_ = Why::Flush;
    }

    // The present thread released frame f at t_release (after A's present was issued) for reason `why` (the decision's,
    // or Flush when the hold was cut short).
    void on_release(const FrameIn& f, uint64_t t_release, Why why) { release(f, t_release, why, false); }

    // A frame presented from the application's thread: an A-owned frame with nothing deferred (ready_known false), or a
    // B-owned frame on the depth-0 path after the blocking handover wait (ready_known true, sample_ok per the wait). It
    // moves prev_release and records intervals; never a hold.
    void on_inline(const FrameIn& f, uint64_t t_release) { release(f, t_release, Why::Inline, true); }

    // D2: frame `frame` was seen complete on A at t (the copy-in or stale barrier submitted at its release, or the forward
    // submit of an A record: the present thread's poll of the released entry's A fence). Intervals are taken only between
    // consecutive frames, so a frame without such a time (an inline A frame) breaks the chain instead of doubling an interval.
    void on_image_done(uint64_t frame, uint64_t t) {
        PaceStats& s = st_;
        if (have_img_ && frame == img_frame_ + 1 && t >= img_t_) {
            const uint64_t d = t - img_t_;
            s.img_ft.record(d);
            s.img_n.fetch_add(1, std::memory_order_relaxed);
            if (have_img_d_) {
                s.img_alt_num_ns.fetch_add(d > img_d_ ? d - img_d_ : img_d_ - d, std::memory_order_relaxed);
                s.img_alt_den_ns.fetch_add(d, std::memory_order_relaxed);
            }
            img_d_ = d;
            have_img_d_ = true;
        } else {
            have_img_d_ = false;
        }
        if (!have_img_ || frame > img_frame_) {
            img_frame_ = frame;
            img_t_ = t;
            have_img_ = true;
        }
    }

    void reset(Reset r) {
        have_prev_release_ = false;
        prev_release_ = 0;
        prev_d_ = 0;
        have_prev_d_ = false;
        prev_boundary_rel_ = 0;
        prev_boundary_ = prev2_boundary_ = 0;
        last_ready_[0] = last_ready_[1] = 0;
        last_exact_[0] = last_exact_[1] = false;
        last_unknown_[0] = last_unknown_[1] = false;
        prev_ready_known_ = false;
        have_img_ = have_img_d_ = false;
        have_bimg_ = false;
        pending_ = false;
        if (r == Reset::Hard) {
            if (samples_[0] || samples_[1] || c_samples_) {
                st_.hr_interval_ns.store(interval_ns(), std::memory_order_relaxed);
                st_.hr_svc_a_ns.store(service_ns(0), std::memory_order_relaxed);
                st_.hr_svc_b_ns.store(service_ns(1), std::memory_order_relaxed);
                st_.hr_c_app_ns.store(c_app_, std::memory_order_relaxed);
                st_.hr_samples_a.store(samples_[0], std::memory_order_relaxed);
                st_.hr_samples_b.store(samples_[1], std::memory_order_relaxed);
            }
            S_[0] = S_[1] = 0;
            samples_[0] = samples_[1] = 0;
            obs_[0] = obs_[1] = 0;
            c_app_ = 0;
            c_samples_ = 0;
            bimg_iv_ = 0;
            have_bimg_iv_ = false;
            st_.g_bimg_iv_ns.store(0, std::memory_order_relaxed);
            st_.resets_hard.fetch_add(1, std::memory_order_relaxed);
        } else {
            st_.resets_soft.fetch_add(1, std::memory_order_relaxed);
        }
        refresh_gauges(interval_ns());
    }

    // AFR turned off on the device (F7: for good): a hard reset and mode off. A pending flush is kept.
    void set_off() {
        const bool flushed = pending_ && pending_why_ == Why::Flush;
        const uint64_t pf = pending_frame_, pt = pending_t_ready_;
        reset(Reset::Hard);
        mode_ = Mode::Off;
        if (flushed) {
            pending_ = true;
            pending_frame_ = pf;
            pending_t_ready_ = pending_release_at_ = pt;
            pending_why_ = Why::Flush;
        }
    }

    // Copies the window statistics and clears them (log_stats, under pace_mu: two readers must not both clear).
    void take_window(WindowSnap& w) {
        st_.win_ft.snapshot(w.ft, true);
        st_.win_hold.snapshot(w.hold, true);
        w.alt_num_ns = st_.win_alt_num_ns.exchange(0, std::memory_order_relaxed);
        w.alt_den_ns = st_.win_alt_den_ns.exchange(0, std::memory_order_relaxed);
        w.releases = st_.win_releases.exchange(0, std::memory_order_relaxed);
    }

    Mode mode() const { return mode_; }
    bool alternating() const { return alternating_; }
    const Params& params() const { return p_; }
    PaceStats& stats() { return st_; }
    const PaceStats& stats() const { return st_; }

    // Current estimates (tests, gauges).
    uint64_t interval_ns() const {
        const int64_t sb = S_[1], sa = S_[0];
        const int64_t s = samples_[0] >= p_.warmup ? (sa > sb ? sa : sb) : sb;  // DECISIONS 20: B's until A has samples
        const uint64_t I = s > 0 ? static_cast<uint64_t>(s) / 2 : 0;
        return I < p_.max_interval_ns ? I : p_.max_interval_ns;
    }
    uint64_t service_ns(uint32_t d) const { return S_[d & 1] > 0 ? static_cast<uint64_t>(S_[d & 1]) : 0; }
    uint32_t samples(uint32_t d) const { return samples_[d & 1]; }
    uint32_t observations(uint32_t d) const { return obs_[d & 1]; }
    // D1: warm-up is over once the estimate the interval uses has `warmup` samples: B's own, or A's (interval_ns() then
    // uses max(S_A, S_B)) once B has been seen running for as long. When A is the slower card B's fence is already signalled
    // whenever the present thread reaches it, so B may never yield an exact sample; A's then carry the interval.
    bool warm() const { return samples_[1] >= p_.warmup || (samples_[0] >= p_.warmup && obs_[1] >= p_.warmup); }
    uint64_t c_app_ns() const { return c_app_; }
    bool gpu_bound() const { return gpu_bound(interval_ns()); }
    uint64_t prev_release_ns() const { return have_prev_release_ ? prev_release_ : 0; }
    uint64_t b_image_interval_ns() const { return have_bimg_iv_ ? bimg_iv_ : 0; }

private:
    // Policy::Image: B's ready time is its image's completion (the copy-in's fence). Intervals between consecutive B frames
    // (pattern ab: two frames apart) feed an EMA with the service estimator's weight and outlier clamp.
    void note_b_image(uint64_t frame, uint64_t t) {
        if (have_bimg_ && frame == bimg_frame_ + 2 && t > bimg_t_) {
            int64_t iv = static_cast<int64_t>(t - bimg_t_);
            if (!have_bimg_iv_) {
                bimg_iv_ = static_cast<uint64_t>(iv);
                have_bimg_iv_ = true;
            } else {
                const int64_t cap = static_cast<int64_t>(p_.outlier_mult) * static_cast<int64_t>(bimg_iv_);
                if (iv > cap) iv = cap;
                bimg_iv_ = static_cast<uint64_t>(ema(static_cast<int64_t>(bimg_iv_), iv));
            }
            if (bimg_iv_ > 2 * p_.max_interval_ns) bimg_iv_ = 2 * p_.max_interval_ns;
            st_.g_bimg_iv_ns.store(bimg_iv_, std::memory_order_relaxed);
        }
        if (!have_bimg_ || frame > bimg_frame_) {
            bimg_frame_ = frame;
            bimg_t_ = t;
            have_bimg_ = true;
        }
    }

    int64_t ema(int64_t cur, int64_t sample) const { return cur + (sample - cur) / (int64_t{1} << p_.ema_shift); }

    bool gpu_bound(uint64_t I) const {
        if (p_.force_gpu_bound) return true;
        return c_samples_ >= p_.warmup && I > 0 && c_app_ * 1000 < static_cast<uint64_t>(p_.gpu_bound_pm) * I;
    }

    void refresh_gauges(uint64_t I) {
        st_.g_interval_ns.store(I, std::memory_order_relaxed);
        st_.g_svc_a_ns.store(service_ns(0), std::memory_order_relaxed);
        st_.g_svc_b_ns.store(service_ns(1), std::memory_order_relaxed);
        st_.g_c_app_ns.store(c_app_, std::memory_order_relaxed);
        st_.g_samples_a.store(samples_[0], std::memory_order_relaxed);
        st_.g_samples_b.store(samples_[1], std::memory_order_relaxed);
        st_.g_gpu_bound.store(gpu_bound(I) ? 1 : 0, std::memory_order_relaxed);
    }

    // Service estimate for the frame's owner (spec A3.1, with critique 4 and 5). start = max(kick, last_ready): the card
    // was busy with its previous frame.
    // - Exact sample: an accurate t_ready (sample_ok) and an accurate start: the previous frame of this device had an
    //   accurate t_ready too, or the kick came after even its upper bound (the card was idle then).
    // - Otherwise t_ready is an upper bound of the completion and the kick a lower bound of the start, so t_ready - kick is
    //   an upper bound of the service. It is used only when it is below the estimate: it can pull an overestimate down but
    //   never inflate it or push it below the truth. Without it an overestimated I locks itself in: the holds throttle the
    //   application, every fence is then signalled at the first look, and no exact sample ever comes.
    // An inline frame (ready unknown) leaves its card busy for an unknown time: the next frame of that device gets no
    // exact sample.
    void update_estimators(const FrameIn& f) {
        const uint32_t d = f.owner ? 1 : 0;
        if (!f.ready_known) {
            last_unknown_[d] = true;
            last_exact_[d] = false;
            return;
        }
        // An earlier poll's completion time, when the present thread has one, is closer to the truth than t_ready (the
        // frame may have waited behind the one ahead of it): the estimators take it.
        const uint64_t done = f.t_done ? f.t_done : f.t_ready;
        const bool exact = f.t_done ? f.done_exact : f.sample_ok;
        if (obs_[d] < 0xFFFF) ++obs_[d];
        PaceStats& s = st_;
        s.obs[d].fetch_add(1, std::memory_order_relaxed);
        const uint64_t lr = last_ready_[d];
        const bool start_exact = !last_unknown_[d] && (lr == 0 ? f.t_kick != 0 : (last_exact_[d] || f.t_kick >= lr));
        if (exact && start_exact) {
            const uint64_t start = f.t_kick > lr ? f.t_kick : lr;
            if (done > start) {
                int64_t svc = static_cast<int64_t>(done - start);
                if (samples_[d] == 0) {
                    S_[d] = svc;
                } else {
                    const int64_t cap = static_cast<int64_t>(p_.outlier_mult) * S_[d];
                    if (svc > cap) svc = cap;  // one stall cannot blow up I
                    S_[d] = ema(S_[d], svc);
                }
                if (samples_[d] < 0xFFFF) ++samples_[d];
                s.exact[d].fetch_add(1, std::memory_order_relaxed);
            }
        } else if (samples_[d] > 0 && f.t_kick != 0 && done > f.t_kick) {
            const int64_t ub = static_cast<int64_t>(done - f.t_kick);
            if (ub < S_[d]) {
                S_[d] = ema(S_[d], ub);
                if (samples_[d] < 0xFFFF) ++samples_[d];
                s.ub[d].fetch_add(1, std::memory_order_relaxed);
            }
        }
        last_ready_[d] = done;
        last_exact_[d] = exact;
        last_unknown_[d] = false;
    }

    void release(const FrameIn& f, uint64_t t_release, Why why, bool is_inline) {
        const bool matched = pending_ && pending_frame_ == f.frame;
        const uint64_t release_at = matched ? pending_release_at_ : f.t_ready;
        if (mode_ == Mode::Off) why = (why == Why::Flush || (matched && pending_why_ == Why::Flush)) ? Why::Flush : Why::Off;
        PaceStats& s = st_;
        s.releases.fetch_add(1, std::memory_order_relaxed);
        (f.owner ? s.releases_b : s.releases_a).fetch_add(1, std::memory_order_relaxed);
        s.by_why[static_cast<size_t>(why)].fetch_add(1, std::memory_order_relaxed);
        s.win_releases.fetch_add(1, std::memory_order_relaxed);
        s.g_last_why.store(static_cast<uint8_t>(why), std::memory_order_relaxed);
        if (matched) pending_ = false;

        // Critique 1: a release that arrives after a later frame's (two threads, no common order) records no interval and
        // moves nothing; it is only counted.
        if ((have_last_frame_ && f.frame <= last_frame_) || (have_prev_release_ && t_release < prev_release_)) {
            s.stale_releases.fetch_add(1, std::memory_order_relaxed);
            return;
        }

        const uint64_t I = interval_ns();
        if (have_prev_release_) {
            const uint64_t d = t_release - prev_release_;
            s.ft_all.record(d);
            (f.owner ? s.ft_b : s.ft_a).record(d);
            s.win_ft.record(d);
            if (have_prev_d_) {
                const uint64_t diff = d > prev_d_ ? d - prev_d_ : prev_d_ - d;
                s.alt_num_ns.fetch_add(diff, std::memory_order_relaxed);
                s.alt_den_ns.fetch_add(d, std::memory_order_relaxed);
                s.win_alt_num_ns.fetch_add(diff, std::memory_order_relaxed);
                s.win_alt_den_ns.fetch_add(d, std::memory_order_relaxed);
            }
            if (I > 0 && 4 * d < I) s.runts.fetch_add(1, std::memory_order_relaxed);
            if (prev_boundary_rel_ != 0 && f.t_boundary >= prev_boundary_rel_) {
                const uint64_t anim = f.t_boundary - prev_boundary_rel_;
                s.anim_err.record(anim > d ? anim - d : d - anim);
            }
            prev_d_ = d;
            have_prev_d_ = true;
        }
        if (!is_inline) {
            const uint64_t h = t_release > f.t_ready ? t_release - f.t_ready : 0;
            s.hold.record(h);
            s.win_hold.record(h);
            s.hold_sum_ns.fetch_add(h, std::memory_order_relaxed);
            if (why == Why::Metered && release_at > f.t_ready) {
                s.held.fetch_add(1, std::memory_order_relaxed);
                if (p_.policy == Policy::Image && f.owner == 0) s.img_held_a.fetch_add(1, std::memory_order_relaxed);
            }
        }
        if (p_.policy == Policy::Image && f.owner == 1 && f.ready_known) note_b_image(f.frame, f.t_ready);
        if (why == Why::Late) s.late.fetch_add(1, std::memory_order_relaxed);
        update_estimators(f);
        prev_release_ = t_release;
        have_prev_release_ = true;
        prev_ready_known_ = f.ready_known;  // D3: an inline A frame's release is its present call, not its readiness
        prev_boundary_rel_ = f.t_boundary;
        last_frame_ = f.frame;
        have_last_frame_ = true;
        refresh_gauges(interval_ns());
    }

    Params p_;
    Mode mode_;
    bool alternating_;
    int64_t S_[2] = {0, 0};
    uint32_t samples_[2] = {0, 0};   // estimator samples: exact ones plus upper bounds that lowered the estimate
    uint32_t obs_[2] = {0, 0};       // frames released with a ready time (D1's "B was seen running")
    uint64_t last_ready_[2] = {0, 0};
    bool last_exact_[2] = {false, false};    // last_ready_ is the true completion (else an upper bound of it)
    bool last_unknown_[2] = {false, false};  // the last frame of the device was inline with no ready time
    uint64_t c_app_ = 0;
    uint32_t c_samples_ = 0;
    uint64_t prev_boundary_ = 0, prev2_boundary_ = 0;  // c_app chain: the last two boundaries
    uint64_t prev_release_ = 0;
    bool have_prev_release_ = false;
    bool prev_ready_known_ = false;  // the previous release had a known ready time (D3: `late` is judged against it only)
    uint64_t img_frame_ = 0, img_t_ = 0, img_d_ = 0;  // D2: the last on_image_done and the interval that ended there
    bool have_img_ = false, have_img_d_ = false;
    uint64_t bimg_frame_ = 0, bimg_t_ = 0, bimg_iv_ = 0;  // Policy::Image: B's last image and the interval estimate
    bool have_bimg_ = false, have_bimg_iv_ = false;
    uint64_t prev_d_ = 0;
    bool have_prev_d_ = false;
    uint64_t prev_boundary_rel_ = 0;  // t_boundary of the previous release (anim_err)
    uint64_t last_frame_ = 0;         // frame number of the last in-order release (kept across resets: frames only grow)
    bool have_last_frame_ = false;
    bool pending_ = false;
    uint64_t pending_frame_ = 0, pending_t_ready_ = 0, pending_release_at_ = 0;
    Why pending_why_ = Why::Off;
    PaceStats st_;
};

// ---- log lines (docs/stage2b/P7-pacer-twin-icd.md A7; written by afr.cpp) -----------------------------------------
inline unsigned long long ull(uint64_t v) { return static_cast<unsigned long long>(v); }
inline unsigned long long us(uint64_t ns) { return static_cast<unsigned long long>(ns / 1000); }

// AFR_PACE_INIT: once per device at creation, only when the pacer exists.
inline int format_init_line(char* buf, size_t cap, uint32_t dev, const Pacer& p) {
    const Params& q = p.params();
    return std::snprintf(buf, cap, "AFR_PACE_INIT dev=D%u mode=%s alternating=%d force=%d alpha_pm=%u warmup=%u max_interval_us=%llu policy=%s", dev,
                         to_string(p.mode()), p.alternating() ? 1 : 0, q.force_gpu_bound ? 1 : 0, q.alpha_pm, q.warmup, us(q.max_interval_ns),
                         to_string(q.policy));
}

// AFR_PACE: next to every AFR_STATS line. `s` is read lock-free; `w` was taken under pace_mu. Fields are only ever
// appended (stale_releases is the first appended one; w_display_bound to img_alt_pm came with wave 2's D2-D4; hr_* with the
// first NVIDIA run, where every line at destruction read I_us=0 samples_a=0 samples_b=0 after the swapchain's hard reset;
// img_ft_us_p95 to img_held_a with WDB_AFR_PACE_POLICY: the image cadence's tail, B's image-interval estimate, A frames held).
inline int format_pace_line(char* buf, size_t cap, const char* why, uint32_t dev, Mode mode, const PaceStats& s, const WindowSnap& w) {
    auto ld = [](const std::atomic<uint64_t>& a) { return ull(a.load(std::memory_order_relaxed)); };
    auto bw = [&s](Why x) { return ull(s.by_why[static_cast<size_t>(x)].load(std::memory_order_relaxed)); };
    const uint64_t hn = s.hold.count();
    return std::snprintf(
        buf, cap,
        "AFR_PACE why=%s dev=D%u mode=%s I_us=%llu svc_a_us=%llu svc_b_us=%llu samples_a=%u samples_b=%u c_app_us=%llu gpu_bound=%u "
        "releases=%llu releases_a=%llu releases_b=%llu held=%llu late=%llu runts=%llu "
        "w_metered=%llu w_off=%llu w_pattern=%llu w_warmup=%llu w_late=%llu w_cpu_bound=%llu w_next_ready=%llu w_flush=%llu w_inline=%llu "
        "resets_soft=%llu resets_hard=%llu hold_us_avg=%llu hold_us_p50=%llu hold_us_p99=%llu hold_us_max=%llu "
        "ft_us_p50=%llu ft_us_p95=%llu ft_us_p99=%llu ft_us_max=%llu ft_a_us_p50=%llu ft_a_us_p99=%llu ft_b_us_p50=%llu ft_b_us_p99=%llu "
        "alt_pm=%llu anim_err_us_p50=%llu anim_err_us_p99=%llu win_releases=%llu win_ft_us_p50=%llu win_ft_us_p99=%llu win_alt_pm=%llu "
        "win_hold_us_p99=%llu stale_releases=%llu w_display_bound=%llu exact_a=%llu exact_b=%llu ub_a=%llu ub_b=%llu obs_a=%llu obs_b=%llu "
        "img_n=%llu img_ft_us_p50=%llu img_ft_us_p99=%llu img_alt_pm=%llu hr_I_us=%llu hr_svc_a_us=%llu hr_svc_b_us=%llu hr_samples_a=%u "
        "hr_samples_b=%u hr_c_app_us=%llu img_ft_us_p95=%llu img_ft_us_max=%llu bimg_iv_us=%llu img_held_a=%llu",
        why, dev, to_string(mode), us(s.g_interval_ns.load(std::memory_order_relaxed)), us(s.g_svc_a_ns.load(std::memory_order_relaxed)),
        us(s.g_svc_b_ns.load(std::memory_order_relaxed)), s.g_samples_a.load(std::memory_order_relaxed), s.g_samples_b.load(std::memory_order_relaxed),
        us(s.g_c_app_ns.load(std::memory_order_relaxed)), static_cast<unsigned>(s.g_gpu_bound.load(std::memory_order_relaxed)), ld(s.releases),
        ld(s.releases_a), ld(s.releases_b), ld(s.held), ld(s.late), ld(s.runts), bw(Why::Metered), bw(Why::Off), bw(Why::Pattern), bw(Why::Warmup),
        bw(Why::Late), bw(Why::CpuBound), bw(Why::NextReady), bw(Why::Flush), bw(Why::Inline), ld(s.resets_soft), ld(s.resets_hard),
        us(hn ? s.hold_sum_ns.load(std::memory_order_relaxed) / hn : 0), us(s.hold.percentile_ns(50)), us(s.hold.percentile_ns(99)),
        us(s.hold.max_ns()), us(s.ft_all.percentile_ns(50)), us(s.ft_all.percentile_ns(95)), us(s.ft_all.percentile_ns(99)), us(s.ft_all.max_ns()),
        us(s.ft_a.percentile_ns(50)), us(s.ft_a.percentile_ns(99)), us(s.ft_b.percentile_ns(50)), us(s.ft_b.percentile_ns(99)),
        ull(per_mille(s.alt_num_ns.load(std::memory_order_relaxed), s.alt_den_ns.load(std::memory_order_relaxed))), us(s.anim_err.percentile_ns(50)),
        us(s.anim_err.percentile_ns(99)), ull(w.releases), us(w.ft.percentile_ns(50)), us(w.ft.percentile_ns(99)),
        ull(per_mille(w.alt_num_ns, w.alt_den_ns)), us(w.hold.percentile_ns(99)), ld(s.stale_releases), bw(Why::DisplayBound), ld(s.exact[0]),
        ld(s.exact[1]), ld(s.ub[0]), ld(s.ub[1]), ld(s.obs[0]), ld(s.obs[1]), ld(s.img_n), us(s.img_ft.percentile_ns(50)),
        us(s.img_ft.percentile_ns(99)), ull(per_mille(s.img_alt_num_ns.load(std::memory_order_relaxed), s.img_alt_den_ns.load(std::memory_order_relaxed))),
        us(s.hr_interval_ns.load(std::memory_order_relaxed)), us(s.hr_svc_a_ns.load(std::memory_order_relaxed)), us(s.hr_svc_b_ns.load(std::memory_order_relaxed)),
        s.hr_samples_a.load(std::memory_order_relaxed), s.hr_samples_b.load(std::memory_order_relaxed), us(s.hr_c_app_ns.load(std::memory_order_relaxed)),
        us(s.img_ft.percentile_ns(95)), us(s.img_ft.max_ns()), us(s.g_bimg_iv_ns.load(std::memory_order_relaxed)), ld(s.img_held_a));
}

// AFR_PACE_FRAME (DEBUG, one per release), formatted from a copy after pace_mu is released.
struct FrameLog {
    uint64_t frame = 0;
    uint8_t owner = 0;
    Why why = Why::Off;
    uint64_t interval_ns = 0;     // I after the release
    uint64_t t_boundary = 0, t_ready = 0, t_release = 0;
    bool ready_known = false;
    uint64_t prev_release = 0;    // 0 after a reset (or before the first release)
};
inline int format_frame_line(char* buf, size_t cap, const FrameLog& l) {
    const uint64_t ready = l.ready_known && l.t_ready > l.t_boundary ? l.t_ready - l.t_boundary : 0;
    const uint64_t hold = l.why != Why::Inline && l.t_release > l.t_ready ? l.t_release - l.t_ready : 0;
    const uint64_t iv = l.prev_release && l.t_release > l.prev_release ? l.t_release - l.prev_release : 0;
    const uint64_t lat = l.t_release > l.t_boundary ? l.t_release - l.t_boundary : 0;
    return std::snprintf(buf, cap, "AFR_PACE_FRAME frame=%llu owner=%c why=%s I_us=%llu ready_us=%llu hold_us=%llu interval_us=%llu lat_us=%llu",
                         ull(l.frame), l.owner ? 'b' : 'a', to_string(l.why), us(l.interval_ns), us(ready), us(hold), us(iv), us(lat));
}

}  // namespace wdb::mirror::afr::pace
