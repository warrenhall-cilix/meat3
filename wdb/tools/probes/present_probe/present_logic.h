// Pure logic of present_probe (no Vulkan, no OS calls), unit-tested natively: which queue families are candidates for
// the layer's own present queue, whether a copy region respects a family's minImageTransferGranularity, the backlog
// calibration loop, the deadline budget, percentile summaries, how a test 2 run is classified and the verdict rule.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "logic.h"

namespace wdbt::pp {

// VkQueueFlagBits values, repeated so this header needs no Vulkan headers.
constexpr uint32_t kQGraphics = 0x1, kQCompute = 0x2, kQTransfer = 0x4;

struct QFam {
    uint32_t index = 0;
    uint32_t flags = 0;  // VkQueueFlags
    uint32_t count = 0;
    bool present = false;  // vkGetPhysicalDeviceSurfaceSupportKHR for the probe's surface
};

// Graphics and compute families support transfer even when they do not report TRANSFER (Vulkan spec, "Queues").
inline bool can_transfer(uint32_t flags) { return (flags & (kQGraphics | kQCompute | kQTransfer)) != 0; }

struct QueuePlan {
    int g = -1;                         // the family a game presents on: first graphics family with present support,
                                        // else the first graphics family (-1: none)
    std::vector<uint32_t> x_present;    // other transfer-capable families that report present support (candidates X)
    std::vector<uint32_t> x_nopresent;  // other transfer-capable families without present support
};

inline QueuePlan plan_queues(const std::vector<QFam>& fams) {
    QueuePlan p;
    for (const QFam& f : fams)
        if ((f.flags & kQGraphics) && f.count > 0 && f.present) { p.g = static_cast<int>(f.index); break; }
    if (p.g < 0)
        for (const QFam& f : fams)
            if ((f.flags & kQGraphics) && f.count > 0) { p.g = static_cast<int>(f.index); break; }
    for (const QFam& f : fams) {
        if (static_cast<int>(f.index) == p.g || f.count == 0 || !can_transfer(f.flags)) continue;
        (f.present ? p.x_present : p.x_nopresent).push_back(f.index);
    }
    return p;
}

struct Ext3 {
    uint32_t w = 0, h = 0, d = 0;
};

// vkCmdCopyBufferToImage / ImageToBuffer region rule for a queue family's minImageTransferGranularity (spec,
// "Copying Data Between Buffers and Images"): granularity (0,0,0) allows whole mip levels only; otherwise offsets must be
// multiples of the granularity and each extent a multiple of it unless the region reaches the image's edge.
inline bool copy_region_ok(Ext3 gran, Ext3 off, Ext3 ext, Ext3 img) {
    if (gran.w == 0 && gran.h == 0 && gran.d == 0)
        return off.w == 0 && off.h == 0 && off.d == 0 && ext.w == img.w && ext.h == img.h && ext.d == img.d;
    auto axis = [](uint32_t g, uint32_t o, uint32_t e, uint32_t full) {
        if (g == 0) return o == 0 && e == full;
        if (o % g) return false;
        return e % g == 0 || o + e == full;
    };
    return axis(gran.w, off.w, ext.w, img.w) && axis(gran.h, off.h, ext.h, img.h) && axis(gran.d, off.d, ext.d, img.d);
}

// ---- Backlog calibration ----------------------------------------------------------------------------------------------
// One batch = `passes` full-screen draws of a fragment shader looping `iters` times per pixel. Each round measures a batch
// and scales passes towards the target; iters moves only when passes hits a bound (one pass already too slow, or the pass
// cap too cheap). Always terminates: at most max_rounds measurements.

struct CalibLimits {
    double target_ms = 20.0;
    double tol = 0.25;  // accept [target*(1-tol), target*(1+tol)]
    uint32_t max_passes = 4096;
    uint32_t min_iters = 1, max_iters = 1u << 16;
    int max_rounds = 10;
};

struct Calib {
    uint32_t passes = 1, iters = 64;
    int rounds = 0;
    bool done = false, converged = false;
    double last_ms = 0;
    std::string note;
};

inline void calib_next(Calib& c, double ms, const CalibLimits& lim) {
    if (c.done) return;
    ++c.rounds;
    c.last_ms = ms;
    const double lo = lim.target_ms * (1.0 - lim.tol), hi = lim.target_ms * (1.0 + lim.tol);
    if (ms >= lo && ms <= hi) {
        c.done = c.converged = true;
        return;
    }
    if (c.rounds >= lim.max_rounds) {
        c.done = true;
        c.note = "not converged after " + std::to_string(c.rounds) + " rounds";
        return;
    }
    // A zero or unmeasurable time: grow by 16x (passes first) rather than divide by zero.
    const double scale = ms > 0 ? lim.target_ms / ms : 16.0;
    const double want = static_cast<double>(c.passes) * scale;
    if (want < 1.0) {
        if (c.passes > 1) {
            c.passes = 1;
            return;
        }
        if (c.iters <= lim.min_iters) {
            c.done = true;
            c.note = "one pass at the cheapest shader setting already exceeds the target";
            return;
        }
        const double it = std::max(static_cast<double>(lim.min_iters), std::floor(static_cast<double>(c.iters) * scale));
        c.iters = static_cast<uint32_t>(it);
        return;
    }
    if (want > static_cast<double>(lim.max_passes)) {
        const double extra = want / static_cast<double>(lim.max_passes);
        if (c.passes >= lim.max_passes && c.iters >= lim.max_iters) {
            c.done = true;
            c.note = "the pass cap at the most expensive shader setting stays below the target";
            return;
        }
        c.passes = lim.max_passes;
        const double it = std::min(static_cast<double>(lim.max_iters), std::ceil(static_cast<double>(c.iters) * extra));
        c.iters = std::max(c.iters, static_cast<uint32_t>(it));
        return;
    }
    c.passes = std::max<uint32_t>(1, static_cast<uint32_t>(std::lround(want)));
}

// ---- Summaries --------------------------------------------------------------------------------------------------------

struct Summary {
    size_t n = 0;
    double p50 = 0, p95 = 0, p99 = 0, mean = 0, max = 0;
};

inline Summary summarise(const Stats& s) {
    Summary o;
    o.n = s.size();
    if (!o.n) return o;
    o.p50 = s.percentile(50);
    o.p95 = s.percentile(95);
    o.p99 = s.percentile(99);
    o.mean = s.mean();
    o.max = s.max();
    return o;
}

inline double safe_ratio(double num, double den) { return den > 0 ? num / den : 0.0; }

inline size_t count_at_least(const std::vector<double>& v, double thr) {
    return static_cast<size_t>(std::count_if(v.begin(), v.end(), [thr](double x) { return x >= thr; }));
}

// ---- Deadlines --------------------------------------------------------------------------------------------------------
// Each sub-test gets its configured cap, or its weighted share of what is left of the run's budget if that is smaller, so
// the sum of the deadlines stays inside the watchdog however many candidates there are. Never below `floor_s`.
inline double share_deadline(double remaining_s, double weight, double remaining_weight, double cap_s, double floor_s) {
    const double share = remaining_weight > 0 ? remaining_s * weight / remaining_weight : remaining_s;
    return std::max(floor_s, std::min(cap_s, share));
}

// ---- Test 2 outcome ---------------------------------------------------------------------------------------------------

struct T2Counts {
    bool swap_created = false;
    bool swap_refused = false;      // vkCreateSwapchainKHR returned an error
    bool window_unusable = false;   // 0x0 extent, or OUT_OF_DATE persisting after one recreation
    bool deadline_hit = false;
    bool exception = false;         // a driver call other than create / present failed (the run's first_error says which)
    bool verify_possible = true;    // TRANSFER_SRC on swapchain images
    uint32_t want = 0, frames = 0, presents_ok = 0, present_errors = 0, acquire_fail = 0, verify_ok = 0, verify_bad = 0;
};

// Pass: every frame presented; Throttled: the deadline cut a run short with no error after enough verified presents
// (FIFO behind a hidden or covered window on Xwayland runs at about 1 fps); Refused: the driver refused the swapchain or a
// present; Mismatch: a readback differed; Broken: anything else (the environment or the probe, not an answer).
enum class T2Outcome { Pass, Throttled, Refused, Mismatch, Broken };
constexpr uint32_t kMinThrottledPresents = 8;

inline T2Outcome t2_outcome(const T2Counts& c) {
    if (c.swap_refused) return T2Outcome::Refused;
    if (c.verify_bad) return T2Outcome::Mismatch;
    if (c.present_errors) return T2Outcome::Refused;
    if (!c.swap_created || c.window_unusable || c.exception || c.acquire_fail) return T2Outcome::Broken;
    if (c.frames == c.want && c.presents_ok == c.want) return T2Outcome::Pass;
    if (c.deadline_hit && c.presents_ok >= kMinThrottledPresents && (c.verify_ok > 0 || !c.verify_possible))
        return T2Outcome::Throttled;
    return T2Outcome::Broken;
}

inline bool t2_ok(T2Outcome o) { return o == T2Outcome::Pass || o == T2Outcome::Throttled; }

inline const char* t2_outcome_name(T2Outcome o) {
    switch (o) {
        case T2Outcome::Pass: return "pass";
        case T2Outcome::Throttled: return "pass_throttled";
        case T2Outcome::Refused: return "refused";
        case T2Outcome::Mismatch: return "readback_mismatch";
        case T2Outcome::Broken: break;
    }
    return "incomplete";
}

// ---- Verdict ----------------------------------------------------------------------------------------------------------

// Timing of one candidate X against the graphics backlog (milliseconds; CPU submit to fence signalled).
struct Timing {
    bool ok = false;           // enough samples of every series
    Summary x_alone, x_behind, backlog;
    size_t x_behind_late = 0;  // x_behind samples at or above kSerialP50 x backlog p50 (they waited for the backlog)
};

// Serialisation thresholds, relative to the backlog's own duration (three batches, about 60 ms).
constexpr double kOkP50 = 0.25, kSerialP50 = 0.5;
// Tail rule: at most this fraction of the copies behind the backlog may have waited for at least half of it. A count, not
// p99, so one scheduling hiccup on a live desktop does not flip the verdict.
constexpr double kMaxLateFrac = 0.02;
// Absolute rule for own_queue_ok: behind the backlog the copy may grow to max(3x, +2 ms) of its time alone at p50, and its
// p95 must fit well inside a 144 Hz frame (6.9 ms), or the queue does not help pacing even though it is not serialised.
constexpr double kOkSlowdownFactor = 3.0, kOkSlowdownAddMs = 2.0, kOkP95AbsMs = 4.0;
// The backlog must be clearly longer than the copy, or "behind" and "alone" cannot be told apart.
constexpr double kMinBacklogOverCopy = 5.0, kMinBacklogMs = 10.0;

inline size_t max_late(size_t n) { return static_cast<size_t>(std::floor(kMaxLateFrac * static_cast<double>(n))); }

enum class Rank { Fail = 0, Inconclusive, Skip, NoSecondFamily, PresentRefused, Serialised, Slowed, Ok };

struct Verdict {
    Rank rank = Rank::Fail;
    std::string reason;
};

inline const char* verdict_name(Rank r) {
    switch (r) {
        case Rank::Ok: return "own_queue_ok";
        case Rank::Slowed: return "own_queue_concurrent_but_slowed";
        case Rank::Serialised: return "own_queue_presents_but_serialised";
        case Rank::NoSecondFamily: return "no_second_family";
        case Rank::PresentRefused: return "present_refused";
        case Rank::Skip: return "skip";
        case Rank::Inconclusive: return "inconclusive";
        case Rank::Fail: break;
    }
    return "fail";
}

// Timing rule alone, for a candidate whose present worked.
inline Verdict timing_verdict(const Timing& t) {
    if (!t.ok) return {Rank::Fail, "timing test incomplete"};
    const double bl = t.backlog.p50;
    if (bl < kMinBacklogMs || bl < kMinBacklogOverCopy * std::max(t.x_alone.p50, 0.1))
        return {Rank::Fail, "graphics backlog too short to tell queued from concurrent"};
    const double r50 = safe_ratio(t.x_behind.p50, bl);
    char b[300];
    std::snprintf(b, sizeof b,
                  "copy behind backlog p50 %.2f ms / p95 %.2f ms / p99 %.2f ms (n=%zu, %zu waited >= half the backlog) "
                  "against a %.2f ms backlog; alone p50 %.2f ms",
                  t.x_behind.p50, t.x_behind.p95, t.x_behind.p99, t.x_behind.n, t.x_behind_late, bl, t.x_alone.p50);
    if (r50 >= kSerialP50) return {Rank::Serialised, std::string(b) + ": waits for the backlog"};
    if (r50 >= kOkP50) return {Rank::Serialised, std::string(b) + ": partly delayed (median between the thresholds)"};
    if (t.x_behind_late > max_late(t.x_behind.n))
        return {Rank::Serialised, std::string(b) + ": more than 2% of the copies waited for the backlog"};
    const double p50_cap = std::max(kOkSlowdownFactor * t.x_alone.p50, t.x_alone.p50 + kOkSlowdownAddMs);
    if (t.x_behind.p50 > p50_cap)
        return {Rank::Slowed, std::string(b) + ": not serialised, but the median exceeds max(3x alone, alone + 2 ms)"};
    if (t.x_behind.p95 > kOkP95AbsMs)
        return {Rank::Slowed, std::string(b) + ": not serialised, but p95 exceeds 4 ms (a 144 Hz frame is 6.9 ms)"};
    return {Rank::Ok, b};
}

struct CandidateResult {
    uint32_t family = 0;
    bool present_ok = false;    // in at least one sharing mode both x_only and g_render_x_present passed (or throttled)
    bool throttled = false;     // ... but in every such mode the deadline cut a run short
    bool refused = false;       // the driver refused a swapchain or a present in some run
    bool verify_bad = false;    // a readback did not match: the copy did not deliver the frame
    std::string modes_ok;       // "concurrent,exclusive": the sharing modes behind present_ok
    std::string g_render_ok;    // sharing modes in which a G-rendered image presented from X passed
    std::string present_error;  // first error, when !present_ok
    std::string timing_error;   // test 3 failed or wedged (the present evidence above still stands)
    Timing timing;
};

struct VerdictIn {
    bool setup_ok = true;
    std::string setup_error;
    bool surface_real = true;    // a window surface (xcb), not headless or none
    bool g_control_ok = true;    // the G-only control run of test 2 presented (pass or pass_throttled)
    std::vector<QFam> fams;
    std::vector<CandidateResult> cands;  // one per tested candidate X
    // The window size asked for, and the first swapchain extent that differed from it ("" when every swapchain had the
    // requested size). A smaller surface makes every copy small: the timing then says nothing about a full-size frame.
    uint32_t req_w = 0, req_h = 0;
    std::string surface_mismatch;
};

// What test 2 established, for a reason that would otherwise lose it (a later timeout, a failed timing test).
inline std::string present_evidence(const std::vector<CandidateResult>& cands) {
    std::string s;
    for (const CandidateResult& c : cands) {
        if (!c.present_ok) continue;
        if (!s.empty()) s += "; ";
        s += "family " + std::to_string(c.family) + " present ok (" + c.modes_ok + (c.throttled ? ", throttled" : "") + ")";
    }
    return s;
}

inline Verdict decide(const VerdictIn& in) {
    if (!in.setup_ok) {
        std::string r = in.setup_error.empty() ? "setup failed" : in.setup_error;
        const std::string ev = present_evidence(in.cands);
        if (!ev.empty()) r = ev + "; then " + r;
        return {Rank::Fail, r};
    }
    const QueuePlan p = plan_queues(in.fams);
    if (p.g < 0) return {Rank::Fail, "no graphics queue family"};
    if (p.x_present.empty() && p.x_nopresent.empty())
        return {Rank::NoSecondFamily, "no queue family other than the graphics family supports transfer"};
    if (!in.surface_real) return {Rank::Skip, "no window surface: present support for a real surface is unknown"};
    if (p.x_present.empty())
        return {Rank::PresentRefused, "no transfer-capable family other than the graphics family reports present support"};
    if (in.cands.empty()) return {Rank::Fail, "no candidate was tested"};
    if (!in.surface_mismatch.empty()) {
        std::string r = "inconclusive: surface " + in.surface_mismatch + " (requested " + std::to_string(in.req_w) + "x" +
                        std::to_string(in.req_h) + "): the window manager resized the window";
        const std::string ev = present_evidence(in.cands);
        if (!ev.empty()) r += "; " + ev + " at that size";
        return {Rank::Inconclusive, r};
    }
    Verdict best{Rank::Fail, ""};
    for (const CandidateResult& c : in.cands) {
        const std::string fam = "family " + std::to_string(c.family) + ": ";
        const std::string err = c.present_error.empty() ? "present failed" : c.present_error;
        Verdict v;
        if (c.verify_bad) v = {Rank::Fail, fam + "swapchain readback did not match the frame"};
        else if (!c.present_ok && !in.g_control_ok)
            v = {Rank::Fail, fam + err + "; environment: the G-only control also failed, so this says nothing about X"};
        else if (!c.present_ok && c.refused) v = {Rank::PresentRefused, fam + err};
        else if (!c.present_ok) v = {Rank::Fail, fam + "presents did not complete without a refusal: " + err};
        else {
            v = timing_verdict(c.timing);
            std::string pre = fam + "present ok (" + c.modes_ok + (c.throttled ? ", throttled" : "") + "); ";
            if (!c.timing_error.empty()) pre += "timing: " + c.timing_error + "; ";
            v.reason = pre + v.reason;
        }
        if (best.reason.empty() || v.rank > best.rank) best = v;
    }
    return best;
}

// Exit status: a definite answer is a successful measurement (0), skip 3, fail and inconclusive 1.
inline int exit_code(Rank r) { return r == Rank::Fail || r == Rank::Inconclusive ? 1 : r == Rank::Skip ? 3 : 0; }

// "2560x1440" -> (2560, 1440); false on anything else or a zero side.
inline bool parse_wxh(const std::string& s, uint32_t* w, uint32_t* h) {
    const size_t x = s.find('x');
    if (x == std::string::npos || x == 0 || x + 1 >= s.size()) return false;
    const auto a = parse_u64(s.substr(0, x)), b = parse_u64(s.substr(x + 1));
    if (!a || !b || !*a || !*b || *a > 16384 || *b > 16384) return false;
    *w = static_cast<uint32_t>(*a);
    *h = static_cast<uint32_t>(*b);
    return true;
}

}  // namespace wdbt::pp
