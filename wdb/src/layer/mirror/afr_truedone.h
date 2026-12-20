// AFR true completion times (WDB_AFR_TRUE_DONE, docs/AFR.md section 19.4): the statistics half, pure. No clock, no Vulkan,
// no lock, no allocation after construction. The runtime half (afr_truedone.cpp) feeds it from two watcher threads (one per
// device) and from the present thread under one leaf mutex (td::Dev::mu); tests/unit/test_afr_truedone.cpp.
//
// Why: the only completion time the pacer and AFR_LAT have for a frame is the present thread's look, which goes through the
// records in order (and stops polling while it waits for B's frame when the next record was not queued yet at that wait's
// start), so A's frame k+1 is "seen done" right behind B's frame k whatever A's own work took. The watchers instead wait on a
// fence of the layer's own, submitted at the very start of the application's vkQueuePresentKHR on the queue of the device
// that owns the frame (an empty batch: it signals once every batch submitted before it on that queue is complete, i.e. once
// the frame's work on its own device is done), each in its own thread, so a stamp is the true completion within one thread
// wake-up, independent of the other device and of the present thread.
//
// What is kept (per process, per device of the pair; frames in frame order):
//   done series   the true completion of each frame on the device that rendered it, in frame order: intervals, their
//                 alternation (the AFR_SCREEN / AFR_PACE alt_pm definition: sum |d_i - d_(i-1)| / sum d_i, per mille), and
//                 frames that completed before the frame ahead of them (`reorder`, interval 0)
//   img series    the frame's image complete ON A: an A frame at its true completion, a B frame when the present thread saw
//                 its copy-in fence signalled (own queue: it blocks on that fence, so this is exact too). What the screen can
//                 follow at best
//   per owner     present call -> true completion (c2d, signed: a frame can complete before its present call), kick -> true
//                 completion (k2d), and the true service: completion - max(kick, the same device's previous completion)
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string_view>

#include "layer/mirror/afr_pace.h"

namespace wdb::mirror::afr::td {

// WDB_AFR_TRUE_DONE: 0 | 1 (also off | on). Default 0.
inline std::optional<bool> parse_knob(std::string_view s) {
    if (s == "1" || s == "on" || s == "true" || s == "yes") return true;
    if (s == "0" || s == "off" || s == "false" || s == "no") return false;
    return std::nullopt;
}

// Frames of one series in frame order, from stamps that may arrive out of order (two watcher threads). A window of kWin
// frames; a frame that never comes (no stamp: a full fence pool, a wait error) breaks the chain once the stamps run kWin / 2
// frames past it (a stamp kWin or more ahead gives up on every frame before it at once), so no interval ever spans a
// missing frame.
class Series {
public:
    static constexpr uint32_t kWin = 16;

    // Frame `frame` completed at t. Returns nothing; the statistics move as consecutive frames become known.
    void add(uint64_t frame, uint64_t t) {
        if (have_next_ && frame < next_) {  // older than the chain (it was given up): counted, not used
            ++late_;
            return;
        }
        if (!have_next_) {
            next_ = frame;
            have_next_ = true;
        }
        if (frame >= next_ + kWin) skip_to(frame);  // far ahead: give up on everything before it
        Slot& s = win_[frame % kWin];
        s.frame = frame;
        s.t = t;
        s.valid = true;
        if (frame > max_seen_ || !have_max_) {
            max_seen_ = frame;
            have_max_ = true;
        }
        advance();
        while (have_max_ && max_seen_ >= next_ + kWin / 2) {  // the frame at next_ is overdue: break the chain there
            skip_to(next_ + 1);
            advance();
        }
    }

    uint64_t n() const { return n_; }
    uint64_t reorder() const { return reorder_; }
    uint64_t gaps() const { return gaps_; }
    uint64_t late() const { return late_; }
    uint64_t alt_pm() const { return pace::per_mille(alt_num_, alt_den_); }
    const pace::IntervalHist& ft() const { return ft_; }

private:
    struct Slot {
        uint64_t frame = 0, t = 0;
        bool valid = false;
    };

    void advance() {
        for (;;) {
            Slot& s = win_[next_ % kWin];
            if (!s.valid || s.frame != next_) return;
            s.valid = false;
            ++n_;
            if (have_prev_) {
                uint64_t d = 0;
                if (s.t >= prev_t_) d = s.t - prev_t_;
                else ++reorder_;
                ft_.record(d);
                if (have_prev_d_) {
                    alt_num_ += d > prev_d_ ? d - prev_d_ : prev_d_ - d;
                    alt_den_ += d;
                }
                prev_d_ = d;
                have_prev_d_ = true;
            }
            // The chain's time is the later of the two (a reordered frame does not move it back).
            prev_t_ = have_prev_ && prev_t_ > s.t ? prev_t_ : s.t;
            have_prev_ = true;
            ++next_;
        }
    }
    void skip_to(uint64_t f) {
        while (next_ < f) {
            Slot& s = win_[next_ % kWin];
            if (s.valid && s.frame == next_) {
                advance();
                if (next_ >= f) break;
                continue;
            }
            ++gaps_;
            have_prev_ = false;  // an interval never spans a missing frame
            have_prev_d_ = false;
            ++next_;
        }
    }

    Slot win_[kWin];
    uint64_t next_ = 0, max_seen_ = 0;
    bool have_next_ = false, have_max_ = false;
    uint64_t prev_t_ = 0, prev_d_ = 0;
    bool have_prev_ = false, have_prev_d_ = false;
    uint64_t n_ = 0, reorder_ = 0, gaps_ = 0, late_ = 0;
    uint64_t alt_num_ = 0, alt_den_ = 0;
    pace::IntervalHist ft_;
};

// One frame's true completion as a watcher saw it.
struct Done {
    uint64_t frame = 0;
    uint8_t owner = 0;     // 0 = A, 1 = B: the device whose queue the fence went to
    uint64_t t_call = 0;   // the application's vkQueuePresentKHR entered the layer
    uint64_t t_kick = 0;   // the pacer's kick (the frame's first forwarded submit, else the previous present); 0 = none
    uint64_t t_done = 0;   // the watcher's stamp
};

// Everything AFR_PACE's td_* fields print. Every method is called under td::Dev::mu.
class Stats {
public:
    // The returned service (0 when unknown) is for the DEBUG line.
    uint64_t on_done(const Done& d) {
        const uint32_t o = d.owner ? 1 : 0;
        ++n_[o];
        done_.add(d.frame, d.t_done);
        if (o == 0) img_.add(d.frame, d.t_done);
        if (d.t_done >= d.t_call) c2d_[o].record(d.t_done - d.t_call);
        else ++early_[o];  // completed before its present call: c2d 0 is recorded nowhere, counted
        uint64_t svc = 0;
        if (d.t_kick && d.t_done > d.t_kick) {
            k2d_[o].record(d.t_done - d.t_kick);
            const uint64_t start = have_last_[o] && last_done_[o] > d.t_kick ? last_done_[o] : d.t_kick;
            if (d.t_done > start) {
                svc = d.t_done - start;
                svc_[o].record(svc);
            }
        }
        if (!have_last_[o] || d.t_done > last_done_[o]) last_done_[o] = d.t_done;
        have_last_[o] = true;
        return svc;
    }
    // A B frame's image complete on A (the present thread saw its copy-in fence signalled).
    void on_b_image(uint64_t frame, uint64_t t) { img_.add(frame, t); }
    void on_miss(uint8_t owner) { ++miss_[owner ? 1 : 0]; }
    // Review F10: a frame whose fence went to its last render submit's queue (not the present's), and a frame left unstamped
    // because that queue could not take it (td_render_q, td_other_queue).
    void on_render_q() { ++render_q_; }
    void on_other_queue() { ++other_q_; }

    const Series& done() const { return done_; }
    const Series& img() const { return img_; }
    uint64_t n(uint32_t o) const { return n_[o & 1]; }
    uint64_t miss(uint32_t o) const { return miss_[o & 1]; }
    uint64_t early(uint32_t o) const { return early_[o & 1]; }
    uint64_t render_q() const { return render_q_; }
    uint64_t other_queue() const { return other_q_; }
    const pace::IntervalHist& c2d(uint32_t o) const { return c2d_[o & 1]; }
    const pace::IntervalHist& k2d(uint32_t o) const { return k2d_[o & 1]; }
    const pace::IntervalHist& svc(uint32_t o) const { return svc_[o & 1]; }

private:
    Series done_, img_;
    uint64_t n_[2] = {}, miss_[2] = {}, early_[2] = {};
    uint64_t render_q_ = 0, other_q_ = 0;
    uint64_t last_done_[2] = {};
    bool have_last_[2] = {};
    pace::IntervalHist c2d_[2], k2d_[2], svc_[2];
};

// AFR_PACE's appended fields (docs/MIRROR_LOG_FORMAT.md). `s` null: the knob is off (` td=0` only).
inline int format_fields(char* buf, size_t cap, const Stats* s) {
    if (!s) return std::snprintf(buf, cap, " td=0");
    auto us = [](uint64_t ns) { return static_cast<unsigned long long>(ns / 1000); };
    auto ull = [](uint64_t v) { return static_cast<unsigned long long>(v); };
    const Series& d = s->done();
    const Series& m = s->img();
    return std::snprintf(
        buf, cap,
        " td=1 td_n_a=%llu td_n_b=%llu td_miss_a=%llu td_miss_b=%llu td_n=%llu td_reorder=%llu td_gaps=%llu td_alt_pm=%llu"
        " td_ft_us_p50=%llu td_ft_us_p95=%llu td_ft_us_p99=%llu td_img_n=%llu td_img_reorder=%llu td_img_alt_pm=%llu"
        " td_img_ft_us_p50=%llu td_img_ft_us_p95=%llu td_img_ft_us_p99=%llu"
        " td_c2d_a_us_p50=%llu td_c2d_a_us_p99=%llu td_c2d_b_us_p50=%llu td_c2d_b_us_p99=%llu td_early_a=%llu td_early_b=%llu"
        " td_k2d_a_us_p50=%llu td_k2d_b_us_p50=%llu td_svc_a_us_p50=%llu td_svc_a_us_avg=%llu td_svc_b_us_p50=%llu td_svc_b_us_avg=%llu"
        " td_render_q=%llu td_other_queue=%llu",
        ull(s->n(0)), ull(s->n(1)), ull(s->miss(0)), ull(s->miss(1)), ull(d.n()), ull(d.reorder()), ull(d.gaps()), ull(d.alt_pm()),
        us(d.ft().percentile_ns(50)), us(d.ft().percentile_ns(95)), us(d.ft().percentile_ns(99)), ull(m.n()), ull(m.reorder()),
        ull(m.alt_pm()), us(m.ft().percentile_ns(50)), us(m.ft().percentile_ns(95)), us(m.ft().percentile_ns(99)),
        us(s->c2d(0).percentile_ns(50)), us(s->c2d(0).percentile_ns(99)), us(s->c2d(1).percentile_ns(50)), us(s->c2d(1).percentile_ns(99)),
        ull(s->early(0)), ull(s->early(1)), us(s->k2d(0).percentile_ns(50)), us(s->k2d(1).percentile_ns(50)),
        us(s->svc(0).percentile_ns(50)), us(s->svc(0).count() ? s->svc(0).sum_ns() / s->svc(0).count() : 0),
        us(s->svc(1).percentile_ns(50)), us(s->svc(1).count() ? s->svc(1).sum_ns() / s->svc(1).count() : 0), ull(s->render_q()),
        ull(s->other_queue()));
}

// Review F10: the queue a frame's true-completion fence goes to. A game may render on one queue and present on another; an empty
// batch on the present queue then completes when that queue's own work does, which can be before the frame's rendering. render_q:
// the application queue of the last submit that carried render work for the owner device (0: none seen); present_q: the present's
// queue; render_ok: that queue can take the fence on the owner device (A: it is a queue of the device; B: it has a matching B queue).
// Present: the present's queue (it is the render queue, or no render submit was seen). Render: the render queue. Unstamped: the
// frame is left without a stamp and counted (td_other_queue): a stamp from the present queue could be too early.
enum class FenceQ : uint8_t { Present = 0, Render = 1, Unstamped = 2 };
// multi (review F7): render work for the owner went to more than one queue during the frame: one empty batch cannot stand for
// the last of them, the frame is Unstamped.
inline FenceQ fence_queue(uint64_t render_q, uint64_t present_q, bool render_ok, bool multi = false) {
    if (multi) return FenceQ::Unstamped;
    if (!render_q || render_q == present_q) return FenceQ::Present;
    return render_ok ? FenceQ::Render : FenceQ::Unstamped;
}

// AFR_TDONE (DEBUG, one per stamped frame): absolute mono_ns() times in microseconds, so a timeline can join it with the
// AFR_LAT_FRAME legs (which count from the same present call) and the log's own timestamps.
inline int format_frame_line(char* buf, size_t cap, const Done& d, uint64_t svc_ns) {
    return std::snprintf(buf, cap, "AFR_TDONE frame=%llu owner=%c t_kick_us=%llu t_call_us=%llu t_done_us=%llu c2d_us=%lld svc_us=%llu",
                         static_cast<unsigned long long>(d.frame), d.owner ? 'b' : 'a', static_cast<unsigned long long>(d.t_kick / 1000),
                         static_cast<unsigned long long>(d.t_call / 1000), static_cast<unsigned long long>(d.t_done / 1000),
                         static_cast<long long>(static_cast<int64_t>(d.t_done / 1000) - static_cast<int64_t>(d.t_call / 1000)),
                         static_cast<unsigned long long>(svc_ns / 1000));
}

// AFR_TDONE_IMG (DEBUG, one per B frame copied in, only with the knob on): the B frame's image complete on A.
inline int format_img_line(char* buf, size_t cap, uint64_t frame, uint64_t t) {
    return std::snprintf(buf, cap, "AFR_TDONE_IMG frame=%llu owner=b t_img_us=%llu", static_cast<unsigned long long>(frame),
                         static_cast<unsigned long long>(t / 1000));
}

}  // namespace wdb::mirror::afr::td
