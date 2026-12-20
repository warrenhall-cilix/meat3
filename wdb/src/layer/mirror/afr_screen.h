// AFR screen timing (WDB_AFR_SCREEN, lane w4-screen-timing): when frames really reach the screen. Pure: timestamps in,
// statistics out. It reads no clock, calls no Vulkan, takes no lock and allocates nothing after construction (no libm:
// scripts/check-abi.sh). Unit-tested on synthetic traces: tests/unit/test_afr_screen.cpp.
//
// The instrument: the layer chains a present id onto every real vkQueuePresentKHR of a measured swapchain (VK_KHR_present_id)
// and a helper thread waits for each id in order (vkWaitForPresentKHR, bounded) or reads the actual present time
// (VK_EXT_present_timing, the better source). Two halves meet here:
//   - the present path (one producer per swapchain: its present calls are serialised by the A-queue mutex) pushes one
//     Released record per present into a fixed single-producer / single-consumer ring: no lock, no allocation, never
//     blocks; a full ring drops the record and counts it (`dropped`);
//   - the helper thread (the single consumer) pops the records in release order and reports each one's screen time or
//     its failure; it is the only writer of ScreenStats, which the log reader reads lock-free (relaxed atomics, as
//     pace::PaceStats).
// Definitions (AFR_SCREEN in docs/AFR.md):
//   interval   between the screen times of two consecutively released frames that both reported (a frame that never
//              reported breaks the chain, so no interval is ever doubled);
//   alt_pm     sum |d_i - d_{i-1}| / sum d_i over consecutive intervals, in per mille: the pacer's alt_pm definition
//              (afr_pace.h) applied to screen intervals;
//   age        screen time minus the application's first submit of the frame (AFR_LAT's t_kick), per owning device;
//   rel2scr    screen time minus the layer's release (its vkQueuePresentKHR call): what the compositor and display add;
//   reorder    a frame whose screen time is earlier than that of the previously released frame that reported;
//   missed     released, never reported (wait failed or timed out, swapchain retired / destroyed, device lost).
// Judder (ruling 59, appended 2026-11-19): what the application sees, not only what the screen shows.
//   start      the moment the application can first sample its clock for the frame: the return of the previous frame's
//              vkQueuePresentKHR to the application (after every hold of the layer in that call); 0 when unknown (the
//              first frame). The frame's first acquire return and first submit are kept beside it for the DEBUG line.
//   latency    screen time minus start, per owning device (lat_a / lat_b);
//   anim_err   (screen[k] - screen[k-1]) - (start[k] - start[k-1]) for consecutive frames that both reported and both have
//              a start: how far the on-screen step differs from the step the application advanced its world by. Its
//              absolute value is recorded (AnimHist, 50 us buckets, percentiles at the lower edge); anim_pm = anim_err / mean on-screen interval;
//   start_alt  the alt_pm formula applied to start intervals;
//   lat_ab_diff |mean latency of A's frames - mean latency of B's frames|.
//   anim_acq   the same error with the frame's first acquire return as the start (an application that samples its clock after its
//              own frame-in-flight wait or its acquire); acq_alt the alternation of those starts.
// Note that anim_err[k] = latency[k] - latency[k-1]: equal latencies on both devices give even starts on an even screen.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string_view>

#include <vulkan/vulkan_core.h>

#include "layer/mirror/afr_pace.h"  // IntervalHist, per_mille

namespace wdb::mirror::afr::screen {

// ---- WDB_AFR_SCREEN ------------------------------------------------------------------------------------------------
inline std::optional<bool> parse_knob(std::string_view s) {
    if (s == "0" || s == "off") return false;
    if (s == "1" || s == "on") return true;
    return std::nullopt;
}

// Where a run's screen times came from (AFR_SCREEN src=).
enum class Source : uint8_t { None, PresentWait, PresentTiming, Release };
inline const char* to_string(Source s) {
    switch (s) {
    case Source::PresentWait: return "present_wait";
    case Source::PresentTiming: return "present_timing";
    case Source::Release: return "release";  // ruling 59: no present_wait on the device; the layer's release stands in
    default: return "none";
    }
}

// Why a swapchain is not measured although the knob asked (AFR_SCREEN_OFF reason=).
enum class Off : uint8_t { None, NoExtension, NoFeature, AppPresentId, Disabled };
inline const char* to_string(Off o) {
    switch (o) {
    case Off::NoExtension: return "no_extension";      // the driver lacks VK_KHR_present_id / VK_KHR_present_wait
    case Off::NoFeature: return "no_feature";          // extensions present, presentId / presentWait features false
    case Off::AppPresentId: return "app_present_id";   // the application chains its own present ids: never touched
    case Off::Disabled: return "disabled";
    default: return "none";
    }
}

// What the layer can do for a device, decided once at vkCreateDevice. Pure: the caller fills the inputs from the
// extension list and the feature query. The measurement needs both present_id and present_wait (enabled by the layer if
// the application did not); present_timing is used only if the application or the layer enabled it.
struct DeviceCaps {
    bool has_present_id = false, has_present_wait = false, feat_present_id = false, feat_present_wait = false;
    bool has_present_timing = false;
};
inline Off device_off(bool knob, const DeviceCaps& c) {
    if (!knob) return Off::Disabled;
    if (!c.has_present_id || !c.has_present_wait) return Off::NoExtension;
    if (!c.feat_present_id || !c.feat_present_wait) return Off::NoFeature;
    return Off::None;
}

// Per present: does the layer chain its own id? Never when the application already chains a present id for this
// swapchain (VkPresentIdKHR / VkPresentId2KHR with a non-zero id): its ids pass through unchanged and the swapchain is
// marked unmeasured (ids must increase per swapchain; mixing ours with the application's would corrupt them).
inline bool layer_owns_ids(bool device_ok, bool app_chained_id_ever) { return device_ok && !app_chained_id_ever; }

// ---- the record and the ring --------------------------------------------------------------------------------------
struct Released {
    uint64_t id = 0;         // the present id the layer chained (strictly increasing per swapchain, from 1)
    uint64_t frame = 0;      // AfrDev::frame (0 outside afr)
    uint64_t t_release = 0;  // mono_ns() just before the real vkQueuePresentKHR
    uint64_t t_kick = 0;     // the application's first submit of the frame (AFR_LAT), 0 when unknown
    uint64_t t_start = 0;    // ruling 59: the return of the previous vkQueuePresentKHR to the application, 0 when unknown
    uint64_t t_acq = 0;      // ruling 59: the return of the frame's first successful acquire, 0 when unknown (DEBUG line only)
    uint8_t owner = 0;       // 0 = A, 1 = B (always 0 outside afr)
    uint8_t failed = 0;      // the present itself failed: the id will never be presented (the consumer counts it missed)
};

// Single producer (the present path, under the A-queue mutex), single consumer (the helper thread). Fixed capacity.
template <size_t N>
class SpscRing {
    static_assert(N >= 2 && (N & (N - 1)) == 0, "power of two");

public:
    bool push(const Released& r) {
        const uint64_t h = head_.load(std::memory_order_relaxed);
        if (h - tail_.load(std::memory_order_acquire) >= N) return false;
        slot_[h & (N - 1)] = r;
        head_.store(h + 1, std::memory_order_release);
        return true;
    }
    bool pop(Released& out) {
        const uint64_t t = tail_.load(std::memory_order_relaxed);
        if (t == head_.load(std::memory_order_acquire)) return false;
        out = slot_[t & (N - 1)];
        tail_.store(t + 1, std::memory_order_release);
        return true;
    }
    size_t size() const { return static_cast<size_t>(head_.load(std::memory_order_acquire) - tail_.load(std::memory_order_acquire)); }

private:
    Released slot_[N] = {};
    std::atomic<uint64_t> head_{0}, tail_{0};
};

// ---- the statistics -----------------------------------------------------------------------------------------------
// Ruling 59: |animation error| at 50 us resolution (the pacer's 250 us buckets are as wide as a quarter of a 1 ms error), up to
// 20 ms; the last bucket is the overflow (only the max is known there). Relaxed atomics, single writer.
class AnimHist {
public:
    static constexpr uint32_t kBuckets = 401;
    static constexpr uint64_t kBucketNs = 50'000;
    void record(uint64_t ns) {
        const uint64_t b = ns / kBucketNs;
        b_[b >= kBuckets - 1 ? kBuckets - 1 : b].fetch_add(1, std::memory_order_relaxed);
        n_.fetch_add(1, std::memory_order_relaxed);
        sum_.fetch_add(ns, std::memory_order_relaxed);
        if (ns > max_.load(std::memory_order_relaxed)) max_.store(ns, std::memory_order_relaxed);
    }
    uint64_t count() const { return n_.load(std::memory_order_relaxed); }
    uint64_t max_ns() const { return max_.load(std::memory_order_relaxed); }
    uint64_t sum_ns() const { return sum_.load(std::memory_order_relaxed); }
    // LOWER edge of the bucket holding rank ceil(n * pct / 100) (an error under 50 us reads 0; the figure is at most 50 us low),
    // the max for the overflow bucket; 0 when empty.
    uint64_t percentile_ns(uint32_t pct) const {
        const uint64_t n = count();
        if (n == 0) return 0;
        uint64_t rank = (n * pct + 99) / 100;
        if (rank == 0) rank = 1;
        uint64_t cum = 0;
        for (uint32_t i = 0; i < kBuckets; ++i) {
            cum += b_[i].load(std::memory_order_relaxed);
            if (cum >= rank) return i + 1 == kBuckets ? max_ns() : static_cast<uint64_t>(i) * kBucketNs;
        }
        return max_ns();
    }

private:
    std::atomic<uint64_t> b_[kBuckets] = {};
    std::atomic<uint64_t> n_{0}, sum_{0}, max_{0};
};

struct ScreenStats {
    std::atomic<uint64_t> released{0}, dropped{0}, reported{0}, missed{0}, reorder{0}, late_report{0};
    std::atomic<uint64_t> alt_num_ns{0}, alt_den_ns{0};
    pace::IntervalHist interval, rel2scr, age[2];
    std::atomic<uint64_t> age_n[2] = {};
    // Appended (2026-11-18, pacing study 14): the helper's vkWaitForPresentKHR outcomes other than success. wait_timeouts:
    // frames whose wait ran out its whole bound; wait_errors: waits that returned an error; wait_err: the first error's
    // VkResult (0 = none); wait_retired: 1 when the swapchain stopped being measured (kRetireAfterErrors errors in a row).
    std::atomic<uint64_t> wait_timeouts{0}, wait_errors{0}, wait_retired{0};
    std::atomic<int32_t> wait_err{0};
    // Appended (lane w7-handover): VK_ERROR_DEVICE_LOST returns at the call's deadline taken as a timeout (lost_is_timeout).
    std::atomic<uint64_t> wait_lost_timeouts{0};
    // Appended (ruling 59, judder): animation error, start-to-screen latency per device, start alternation (header comment).
    AnimHist anim;
    pace::IntervalHist lat[2];
    std::atomic<uint64_t> start_alt_num_ns{0}, start_alt_den_ns{0};
    // The same error with the frame's first acquire return as its start (an application that samples its clock after its own
    // frame-in-flight wait or its acquire), and that start's alternation.
    AnimHist anim_acq;
    std::atomic<uint64_t> acq_alt_num_ns{0}, acq_alt_den_ns{0};
};

// Ruling 59: one frame's animation error from the previous frame's (start, screen) and its own. Signed: > 0 the screen
// stepped further than the application advanced.
inline int64_t anim_error_ns(uint64_t start_prev, uint64_t scr_prev, uint64_t start, uint64_t scr) {
    return (static_cast<int64_t>(scr) - static_cast<int64_t>(scr_prev)) - (static_cast<int64_t>(start) - static_cast<int64_t>(start_prev));
}

// The appended judder figures as the line prints them (pure; tests and format_line).
struct Judder {
    uint64_t anim_n = 0, anim_p50_ns = 0, anim_p95_ns = 0, anim_p99_ns = 0;
    uint64_t anim_pm_p50 = 0, anim_pm_p95 = 0;  // per mille of the mean on-screen interval
    uint64_t lat_n[2] = {}, lat_p50_ns[2] = {}, lat_p95_ns[2] = {};
    uint64_t lat_ab_diff_ns = 0;                // |mean A - mean B|, 0 unless both devices have frames
    uint64_t start_alt_pm = 0;
    uint64_t anim_acq_n = 0, anim_acq_p50_ns = 0, anim_acq_p95_ns = 0, anim_acq_pm_p95 = 0, acq_alt_pm = 0;
};
inline Judder judder(const ScreenStats& s) {
    Judder j;
    j.anim_n = s.anim.count();
    j.anim_p50_ns = s.anim.percentile_ns(50);
    j.anim_p95_ns = s.anim.percentile_ns(95);
    j.anim_p99_ns = s.anim.percentile_ns(99);
    const uint64_t in = s.interval.count();
    const uint64_t mean_int = in ? s.interval.sum_ns() / in : 0;
    j.anim_pm_p50 = pace::per_mille(j.anim_p50_ns, mean_int);
    j.anim_pm_p95 = pace::per_mille(j.anim_p95_ns, mean_int);
    uint64_t mean[2] = {};
    for (int o = 0; o < 2; ++o) {
        j.lat_n[o] = s.lat[o].count();
        j.lat_p50_ns[o] = s.lat[o].percentile_ns(50);
        j.lat_p95_ns[o] = s.lat[o].percentile_ns(95);
        mean[o] = j.lat_n[o] ? s.lat[o].sum_ns() / j.lat_n[o] : 0;
    }
    if (j.lat_n[0] && j.lat_n[1]) j.lat_ab_diff_ns = mean[0] > mean[1] ? mean[0] - mean[1] : mean[1] - mean[0];
    j.start_alt_pm = pace::per_mille(s.start_alt_num_ns.load(std::memory_order_relaxed), s.start_alt_den_ns.load(std::memory_order_relaxed));
    j.anim_acq_n = s.anim_acq.count();
    j.anim_acq_p50_ns = s.anim_acq.percentile_ns(50);
    j.anim_acq_p95_ns = s.anim_acq.percentile_ns(95);
    j.anim_acq_pm_p95 = pace::per_mille(j.anim_acq_p95_ns, mean_int);
    j.acq_alt_pm = pace::per_mille(s.acq_alt_num_ns.load(std::memory_order_relaxed), s.acq_alt_den_ns.load(std::memory_order_relaxed));
    return j;
}

// Pacing study 14: what a wait outcome does to the swapchain's measurement. A wait error is that frame's (missed); the
// measurement ends only after kRetireAfterErrors errors in a row (a wait that fails at once for every id). Until 2026-11-18
// the first VK_ERROR_DEVICE_LOST or VK_ERROR_SURFACE_LOST_KHR from a present WAIT ended it: under FIFO on X11 (RADV, Xwayland,
// The tester's PC) vkWaitForPresentKHR returns VK_ERROR_DEVICE_LOST for one of the first ids while the device and the presents are
// fine (mirror mode 3 of 3 runs: released=3 reported=0 missed=3 wait_err=-4), and the swapchain then stayed unmeasured for
// the rest of the run (13 of 39 FIFO runs of the 2026-11-18 sweep). A device really lost fails its presents too, which count
// those frames missed (Released::failed).
constexpr uint32_t kRetireAfterErrors = 16;
inline bool wait_error_retires(uint32_t errors_in_a_row) { return errors_in_a_row >= kRetireAfterErrors; }

// Root cause of that VK_ERROR_DEVICE_LOST (2026-11-18, lane w7-handover; docs/AFR.md 19): Mesa's X11 WSI before 26.2.6 / 26.3.0
// (src/vulkan/wsi/wsi_common_x11.c x11_wait_for_present; fixed upstream by e102ea9f "vulkan/wsi: fix a bunch of incorrect
// error code checks") waits for the present-id semaphore, then for the X server's completion event on a condition variable
// until the call's deadline. u_cnd_monotonic_timedwait reports a timeout as thrd_timedout (1); the WSI compared it with
// ETIMEDOUT (110), so a deadline passed in that second phase returned VK_ERROR_DEVICE_LOST instead of VK_TIMEOUT. It needs the
// GPU work done but the X completion later than the deadline: FIFO (the completion waits for a refresh), never immediate in
// the runs. Such a return comes at the deadline; a lost device fails at once. So a VK_ERROR_DEVICE_LOST (-4) that took
// 90 per cent of the call's timeout or more is that timeout: the helper keeps waiting for the id (wait_lost_timeouts counts
// them). Any other error stays that frame's miss, as above; the device's state is never taken from this wait.
inline bool lost_is_timeout(int32_t vk_result, uint64_t elapsed_ns, uint64_t timeout_ns) {
    return vk_result == -4 && timeout_ns != 0 && elapsed_ns / 9 >= timeout_ns / 10;
}

// The consumer's bookkeeping. Single writer (the helper thread); readers see ScreenStats.
class Tracker {
public:
    ScreenStats& stats() { return st_; }
    const ScreenStats& stats() const { return st_; }

    // The producer counts every present it tried to record (pushed or dropped).
    void count_release(bool pushed) {
        st_.released.fetch_add(1, std::memory_order_relaxed);
        if (!pushed) st_.dropped.fetch_add(1, std::memory_order_relaxed);
    }

    // Frame `r` reached the screen at `t` (the wait's return, or the actual present time). Records are fed in release
    // order; a record the producer dropped is a gap in the ids and breaks the interval chain like a missed one.
    void on_screen(const Released& r, uint64_t t) {
        ScreenStats& s = st_;
        s.reported.fetch_add(1, std::memory_order_relaxed);
        if (t >= r.t_release) s.rel2scr.record(t - r.t_release);
        else s.late_report.fetch_add(1, std::memory_order_relaxed);  // a clock-domain mismatch: counted, never recorded
        if (r.t_kick != 0 && t >= r.t_kick) {
            const uint8_t o = r.owner ? 1 : 0;
            s.age[o].record(t - r.t_kick);
            s.age_n[o].fetch_add(1, std::memory_order_relaxed);
        }
        if (have_prev_ && t < max_t_) s.reorder.fetch_add(1, std::memory_order_relaxed);
        // Ruling 59: latency, animation error and start alternation (a frame with no start breaks their chain).
        const uint8_t lo = r.owner ? 1 : 0;
        if (r.t_start != 0 && t >= r.t_start) s.lat[lo].record(t - r.t_start);
        const bool chain = prev_reported_ && r.id == prev_id_ + 1 && t >= prev_t_;
        if (chain && r.t_start != 0 && prev_start_ != 0 && r.t_start >= prev_start_) {
            const int64_t e = anim_error_ns(prev_start_, prev_t_, r.t_start, t);
            s.anim.record(static_cast<uint64_t>(e < 0 ? -e : e));
            const uint64_t ds = r.t_start - prev_start_;
            if (have_prev_ds_) {
                s.start_alt_num_ns.fetch_add(ds > prev_ds_ ? ds - prev_ds_ : prev_ds_ - ds, std::memory_order_relaxed);
                s.start_alt_den_ns.fetch_add(ds, std::memory_order_relaxed);
            }
            prev_ds_ = ds;
            have_prev_ds_ = true;
        } else {
            have_prev_ds_ = false;
        }
        prev_start_ = r.t_start;
        if (chain && r.t_acq != 0 && prev_acq_ != 0 && r.t_acq >= prev_acq_) {  // the acquire-based figures
            const int64_t e = anim_error_ns(prev_acq_, prev_t_, r.t_acq, t);
            s.anim_acq.record(static_cast<uint64_t>(e < 0 ? -e : e));
            const uint64_t da = r.t_acq - prev_acq_;
            if (have_prev_da_) {
                s.acq_alt_num_ns.fetch_add(da > prev_da_ ? da - prev_da_ : prev_da_ - da, std::memory_order_relaxed);
                s.acq_alt_den_ns.fetch_add(da, std::memory_order_relaxed);
            }
            prev_da_ = da;
            have_prev_da_ = true;
        } else {
            have_prev_da_ = false;
        }
        prev_acq_ = r.t_acq;
        if (prev_reported_ && r.id == prev_id_ + 1 && t >= prev_t_) {
            const uint64_t d = t - prev_t_;
            s.interval.record(d);
            if (have_prev_d_) {
                s.alt_num_ns.fetch_add(d > prev_d_ ? d - prev_d_ : prev_d_ - d, std::memory_order_relaxed);
                s.alt_den_ns.fetch_add(d, std::memory_order_relaxed);
            }
            prev_d_ = d;
            have_prev_d_ = true;
        } else {
            have_prev_d_ = false;
        }
        // Intervals are taken from the previous frame's own time; the reorder reference keeps the latest screen time
        // seen, so one early frame is counted once.
        if (!have_prev_ || t >= max_t_) max_t_ = t;
        prev_t_ = t;
        prev_id_ = r.id;
        have_prev_ = true;
        prev_reported_ = true;
    }

    // Frame `r` never reported (wait error or timeout, swapchain retired or destroyed, device lost, teardown).
    void on_missed(const Released& r) {
        st_.missed.fetch_add(1, std::memory_order_relaxed);
        prev_id_ = r.id;  // breaks the interval chain: the next frame's predecessor has no screen time of its own
        prev_reported_ = false;
        have_prev_d_ = false;
        have_prev_ds_ = false;
        prev_start_ = 0;
        have_prev_da_ = false;
        prev_acq_ = 0;
    }

private:
    ScreenStats st_;
    uint64_t prev_id_ = 0, prev_t_ = 0, prev_d_ = 0, max_t_ = 0;
    bool have_prev_ = false, have_prev_d_ = false, prev_reported_ = false;
    uint64_t prev_start_ = 0, prev_ds_ = 0, prev_acq_ = 0, prev_da_ = 0;  // ruling 59
    bool have_prev_ds_ = false, have_prev_da_ = false;
};

// ---- AFR_SCREEN ---------------------------------------------------------------------------------------------------
// INFO, next to every AFR_STATS line of a device with a measured swapchain (periodic, forced, destroy). One line per
// swapchain; fields are only ever appended. Units: microseconds; alt_pm per mille.
inline int format_line(char* buf, size_t cap, const char* why, unsigned dev, unsigned long long sc, Source src, const char* present_mode,
                       const ScreenStats& s) {
    auto ld = [](const std::atomic<uint64_t>& a) { return static_cast<unsigned long long>(a.load(std::memory_order_relaxed)); };
    auto us = [](uint64_t ns) { return static_cast<unsigned long long>(ns / 1000); };
    const int n = std::snprintf(
        buf, cap,
        "AFR_SCREEN why=%s dev=D%u sc=0x%llx src=%s present_mode=%s released=%llu reported=%llu missed=%llu dropped=%llu "
        "reorder=%llu late_report=%llu int_n=%llu int_us_p50=%llu int_us_p95=%llu int_us_p99=%llu int_us_max=%llu alt_pm=%llu "
        "rel2scr_us_p50=%llu rel2scr_us_p99=%llu age_a_n=%llu age_a_us_p50=%llu age_a_us_p95=%llu age_a_us_p99=%llu age_b_n=%llu "
        "age_b_us_p50=%llu age_b_us_p95=%llu age_b_us_p99=%llu wait_timeouts=%llu wait_errors=%llu wait_err=%d wait_retired=%llu "
        "wait_lost_timeouts=%llu",
        why, dev, sc, to_string(src), present_mode, ld(s.released), ld(s.reported), ld(s.missed), ld(s.dropped), ld(s.reorder),
        ld(s.late_report), static_cast<unsigned long long>(s.interval.count()), us(s.interval.percentile_ns(50)),
        us(s.interval.percentile_ns(95)), us(s.interval.percentile_ns(99)), us(s.interval.max_ns()),
        static_cast<unsigned long long>(pace::per_mille(s.alt_num_ns.load(std::memory_order_relaxed), s.alt_den_ns.load(std::memory_order_relaxed))),
        us(s.rel2scr.percentile_ns(50)), us(s.rel2scr.percentile_ns(99)), ld(s.age_n[0]), us(s.age[0].percentile_ns(50)),
        us(s.age[0].percentile_ns(95)), us(s.age[0].percentile_ns(99)), ld(s.age_n[1]), us(s.age[1].percentile_ns(50)),
        us(s.age[1].percentile_ns(95)), us(s.age[1].percentile_ns(99)), ld(s.wait_timeouts), ld(s.wait_errors),
        static_cast<int>(s.wait_err.load(std::memory_order_relaxed)), ld(s.wait_retired), ld(s.wait_lost_timeouts));
    if (n < 0 || static_cast<size_t>(n) >= cap) return n;
    // Appended (ruling 59, judder; docs/AFR.md 19.5).
    const Judder j = judder(s);
    const int m = std::snprintf(
        buf + n, cap - static_cast<size_t>(n),
        " anim_n=%llu anim_err_us_p50=%llu anim_err_us_p95=%llu anim_err_us_p99=%llu anim_pm_p50=%llu anim_pm_p95=%llu lat_a_n=%llu "
        "lat_a_us_p50=%llu lat_a_us_p95=%llu lat_b_n=%llu lat_b_us_p50=%llu lat_b_us_p95=%llu lat_ab_diff_us=%llu start_alt_pm=%llu "
        "anim_acq_n=%llu anim_acq_us_p50=%llu anim_acq_us_p95=%llu anim_acq_pm_p95=%llu acq_alt_pm=%llu",
        static_cast<unsigned long long>(j.anim_n), us(j.anim_p50_ns), us(j.anim_p95_ns), us(j.anim_p99_ns),
        static_cast<unsigned long long>(j.anim_pm_p50), static_cast<unsigned long long>(j.anim_pm_p95), static_cast<unsigned long long>(j.lat_n[0]),
        us(j.lat_p50_ns[0]), us(j.lat_p95_ns[0]), static_cast<unsigned long long>(j.lat_n[1]), us(j.lat_p50_ns[1]), us(j.lat_p95_ns[1]),
        us(j.lat_ab_diff_ns), static_cast<unsigned long long>(j.start_alt_pm), static_cast<unsigned long long>(j.anim_acq_n),
        us(j.anim_acq_p50_ns), us(j.anim_acq_p95_ns), static_cast<unsigned long long>(j.anim_acq_pm_p95), static_cast<unsigned long long>(j.acq_alt_pm));
    return m < 0 ? m : n + m;
}

// DEBUG, one per reported frame from the helper thread (ruling 59): the three candidate start times side by side.
// Absolute mono_ns() in microseconds; 0 = unknown.
inline int format_frame_line(char* buf, size_t cap, unsigned dev, const Released& r, uint64_t t_screen) {
    auto us = [](uint64_t ns) { return static_cast<unsigned long long>(ns / 1000); };
    const long long lat = r.t_start && t_screen >= r.t_start ? static_cast<long long>((t_screen - r.t_start) / 1000) : -1;
    return std::snprintf(buf, cap,
                         "AFR_SCREEN_FRAME dev=D%u id=%llu frame=%llu owner=%c t_start_us=%llu t_acq_us=%llu t_kick_us=%llu t_release_us=%llu "
                         "t_screen_us=%llu lat_us=%lld",
                         dev, static_cast<unsigned long long>(r.id), static_cast<unsigned long long>(r.frame), r.owner ? 'b' : 'a', us(r.t_start),
                         us(r.t_acq), us(r.t_kick), us(r.t_release), us(t_screen), lat);
}

}  // namespace wdb::mirror::afr::screen
