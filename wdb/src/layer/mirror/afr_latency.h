// AFR frame-age accounting (Stage 2b, lane latency-gate; integration: docs/stage2b/P8-latency.integration.md). Pure and
// clock-injected: the timestamps the layer observes for one frame in, the frame's age and its split out, plus fixed
// histograms for the AFR_LAT line and the meat3 monitor. It reads no clock, calls no Vulkan, takes no lock, allocates
// nothing after construction and uses no libm (the layer must not link libm, scripts/check-abi.sh). Every mutating call
// is made with the caller's leaf lock held (the integration note proposes AfrDev::pace_mu); the statistics are relaxed
// atomics read lock-free, as sync::LagHistogram (syncstate.h). Unit-tested: tests/unit/test_afr_latency.cpp.
//
// WHAT THIS MEASURES, AND WHAT IT DOES NOT. Every age here ends at the layer's RELEASE: the moment the present thread
// (or the inline path) is about to call A's real vkQueuePresentKHR for a frame whose image is complete. It begins at a
// moment the layer sees: the frame's first forwarded submit (k2rel), the application's present call (c2rel), or the
// return of the call that let the game start the frame (s2rel: the "gated call" of afr_gate.h). None of these is
// input-to-photon:
//   - input sampling happens inside the game, at a time the layer cannot see. If the game samples input after its frame
//     starts, s2rel bounds the age of that input at release from above, but only when t_start really is a frame start:
//     the return of vkQueuePresentKHR for a game that presents from its frame loop, or the return of the frame-latency
//     token wait under vkd3d-proton. The return of vkQueuePresentKHR on vkd3d-proton's queue thread is NOT a frame
//     start (the game thread is elsewhere); an integration that cannot see the token leaves t_start 0 there, and then
//     only k2rel / c2rel are reported;
//   - after the release come A's own work for the frame (the copy-in of a B frame, behind whatever A has queued), the
//     compositor and scan-out (a whole refresh on a fixed-rate display). The first of these is seen: post = the copy-in
//     seen complete minus the release (record_a_done), and k2img = first submit to that moment. A frame released earlier
//     can simply wait longer there, so an age saved at the release is not necessarily saved at the screen: read k2img
//     next to k2rel. present_us is only the duration of the vkQueuePresentKHR call itself;
//   - a frame presented before its image is known to be complete (an A-owned frame presented inline from the
//     application's thread, or a record without a completion time) is counted as `unready` and kept out of every age
//     histogram: its release does not mean what the others' means.
// So the fields are named for their end points (k2rel = kick to release), never "latency" or "input lag".
//
// THE SPLIT. c2rel = render + queue + xfer + hold + other, exactly, frame by frame:
//   render  from the present call until the owner's work was seen complete (GPU still busy with this frame or, before
//           it, with the owner's previous frame; on B this includes the copy-out, which is in B's submit);
//   queue   from then until the present thread took the frame (it was waiting behind earlier frames, F12 order). Only
//           visible when the completion was seen BEFORE the present thread took the frame, which needs the present
//           thread to poll the fences of queued records (vkGetFenceStatus, integration note 4.3); a frame whose fence
//           was first looked at when it reached the head and found signalled is `blind`: its render contains an
//           unknown queue part (counted per owner, blind_<o>). Without that polling every frame is blind and queue is 0;
//   xfer    the host-side part of the handover the present thread performs (memcpy rung); 0 on GPU-side rungs;
//   hold    from the frame being ready (after xfer) until release: the pacer's hold plus the thread's wake-up;
//   other   the gap between the present thread taking the frame and starting xfer (scheduling), normally ~0.
// Segments are attributed to the earliest cause: time before the present thread took the frame counts as render while
// the GPU was still busy, so `queue` is only the time a finished frame waited for earlier ones.
//
// OWN AND ADDED. own = the owner's service time for this frame: from max(kick, owner's previous frame complete) to this
// frame complete, from exact completion times only. It is about what the frame would take from its kick on one idle
// card with nothing queued ahead of it (the floor an Anti-Lag style limiter approaches); for B it still contains the
// copy-out. added = k2rel - own: what AFR (GPU queueing, transfer, ordering, pacing) put on top. It is NOT a comparison
// with a real single-card run, which renders at roughly half the rate with its own queue.
#pragma once

#include <atomic>
#include <bit>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>

namespace wdb::mirror::afr::lat {

// ---- histogram ----------------------------------------------------------------------------------------------------
// LagHistogram's approach (relaxed atomics, upper bucket edge clamped to the largest sample) with a finer grid: frame
// ages need better than a factor of two. Microsecond domain; values below 16 us are exact, above that each power of two
// is split into 16 buckets (an upper edge is at most 6.25 % above any sample in its bucket); up to 2^30 us (~18 min),
// beyond that one overflow bucket (whose percentile is the max).
inline constexpr uint32_t kSubBits = 4;
inline constexpr uint32_t kSub = 1u << kSubBits;   // 16
inline constexpr uint32_t kTopOctave = 30;          // 2^30 us
inline constexpr uint32_t kBuckets = kSub + (kTopOctave - kSubBits) * kSub + 1;  // 433: the last is the overflow

inline uint32_t bucket_of_us(uint64_t us) {
    if (us < kSub) return static_cast<uint32_t>(us);
    const uint32_t o = static_cast<uint32_t>(63 - std::countl_zero(us));  // floor(log2(us)) >= 4
    if (o >= kTopOctave) return kBuckets - 1;
    const uint32_t sub = static_cast<uint32_t>((us >> (o - kSubBits)) & (kSub - 1));
    return kSub + (o - kSubBits) * kSub + sub;
}
// Exclusive upper edge of bucket b, in us.
inline uint64_t bucket_edge_us(uint32_t b) {
    if (b < kSub) return uint64_t{b} + 1;
    const uint32_t o = kSubBits + (b - kSub) / kSub, sub = (b - kSub) % kSub;
    return (uint64_t{kSub} + sub + 1) << (o - kSubBits);
}

class Hist {
public:
    void record(uint64_t ns) {
        b_[bucket_of_us(ns / 1000)].fetch_add(1, std::memory_order_relaxed);
        n_.fetch_add(1, std::memory_order_relaxed);
        sum_.fetch_add(ns, std::memory_order_relaxed);
        uint64_t m = max_.load(std::memory_order_relaxed);
        while (ns > m && !max_.compare_exchange_weak(m, ns, std::memory_order_relaxed)) {
        }
    }
    uint64_t count() const { return n_.load(std::memory_order_relaxed); }
    uint64_t max_ns() const { return max_.load(std::memory_order_relaxed); }
    uint64_t sum_ns() const { return sum_.load(std::memory_order_relaxed); }
    uint64_t avg_ns() const { const uint64_t n = count(); return n ? sum_ns() / n : 0; }
    // Upper edge of the bucket holding rank ceil(n*pct/100), clamped to the max; 0 when empty.
    uint64_t percentile_ns(uint32_t pct) const {
        const uint64_t n = count();
        if (n == 0) return 0;
        if (pct > 100) pct = 100;
        uint64_t want = (n * pct + 99) / 100;
        if (want == 0) want = 1;
        uint64_t seen = 0;
        for (uint32_t b = 0; b < kBuckets; ++b) {
            seen += b_[b].load(std::memory_order_relaxed);
            if (seen >= want) {
                if (b == kBuckets - 1) return max_ns();  // the overflow bucket: only the max is known
                const uint64_t edge = bucket_edge_us(b) * 1000;
                return edge < max_ns() ? edge : max_ns();
            }
        }
        return max_ns();  // a reader raced a writer: the max is still an upper bound
    }
    void clear() {
        for (auto& x : b_) x.store(0, std::memory_order_relaxed);
        n_.store(0, std::memory_order_relaxed);
        sum_.store(0, std::memory_order_relaxed);
        max_.store(0, std::memory_order_relaxed);
    }

private:
    std::atomic<uint64_t> b_[kBuckets] = {};
    std::atomic<uint64_t> n_{0}, sum_{0}, max_{0};
};

// ---- one frame as the layer observed it ----------------------------------------------------------------------------
// All times are mono_ns() (src/layer/mirror/state.h); 0 = not observed. t_call and t_release are required.
struct FrameTimes {
    uint64_t frame = 0;          // AfrDev::frame of the presented frame
    uint8_t owner = 0;           // 0 = A, 1 = B
    uint64_t t_start = 0;        // the gated call that let this frame start returned (after any gate delay); 0 = not seen
    uint64_t t_kick = 0;         // the frame's first forwarded submit, resolved as for the pacer (P7 critique 5)
    uint64_t t_call = 0;         // the application's vkQueuePresentKHR for this frame entered the layer
    uint64_t t_gpu_done = 0;     // the owner's work for this frame was seen complete (B copy-out fence, A forward fence):
                                 // by the present thread's wait at the head, or earlier by its poll of queued records
    bool gpu_done_exact = false; // known to within one poll period: the caller blocked on the fence, or an earlier look
                                 // (wait or poll) found it unsignalled (pace::FrameIn::sample_ok, extended to polls)
    uint64_t t_head = 0;         // the present thread took the record (its predecessor was released); inline: t_call
    uint64_t t_xfer_start = 0;   // host-side handover copy (memcpy rung) started / finished on the present thread
    uint64_t t_xfer_done = 0;
    uint64_t t_release = 0;      // immediately before A's real vkQueuePresentKHR
    uint64_t t_present_ret = 0;  // A's real vkQueuePresentKHR returned
    uint64_t gate_ns = 0;        // delay the frame-start gate applied before this frame started (afr_gate.h)
    bool inline_present = false; // presented from the application's thread
    bool a_work = false;         // A work for the image was submitted at the release (B copy-in, stale barrier): its
                                 // completion comes later through record_a_done; false = the image was complete on A
};

// What record() derived for one frame (the AFR_LAT_FRAME line).
struct FrameSplit {
    bool ready = false;          // the release followed a known completion: the ages below are meaningful
    uint64_t s2rel = 0, k2rel = 0, c2rel = 0;
    uint64_t render = 0, queue = 0, xfer = 0, hold = 0, other = 0;
    uint64_t cpu = 0;            // t_call - t_kick
    uint64_t present = 0;        // t_present_ret - t_release
    uint64_t own = 0, added = 0; // 0 when own is unknown
    bool own_known = false;
    uint32_t ahead = 0;          // frames presented earlier and not yet released when this frame's present call came
    bool blind = false;          // completion first seen at the head: render may contain queue
};

inline constexpr uint32_t kAheadRing = 8;  // >= kMaxRecords of P1 plus the frame on the inline path
inline constexpr uint32_t kAheadBuckets = 4;
inline constexpr uint32_t kPostRing = 8;   // released frames whose A-side completion is still to come

// Everything AFR_LAT prints. Written under the caller's lock, read lock-free.
struct LatStats {
    std::atomic<uint64_t> frames{0}, recorded[2] = {}, unready{0}, out_of_order{0}, own_unknown{0}, resets{0};
    std::atomic<uint64_t> ahead_hist[kAheadBuckets] = {}, ahead_sum{0};
    // per owner (index 0 = A, 1 = B), ready frames only
    Hist k2rel[2], c2rel[2], s2rel[2], render[2], queue[2], xfer[2], hold[2], other[2], own[2], added[2];
    Hist post[2], k2img[2];         // release -> A's work for the image seen complete; first submit -> that moment
    std::atomic<uint64_t> blind[2] = {}, post_lost{0};
    Hist cpu, present;              // all frames with the end points known
    Hist win_k2rel, win_added;      // since the previous AFR_LAT line of this device (cleared by the reader under the lock)
    std::atomic<uint64_t> win_frames{0};
};

// ---- the accounting -------------------------------------------------------------------------------------------------
class Accounting {
public:
    // One frame, at its release (present thread after A's present returned; inline path likewise). Frames normally
    // arrive in frame order; one that arrives after a later frame (the inline path overtook the present thread's
    // bookkeeping, P7 critique 1) is still recorded, but feeds neither the owner's previous-completion chain nor the
    // in-flight ring.
    FrameSplit record(const FrameTimes& f) {
        FrameSplit s;
        st_.frames.fetch_add(1, std::memory_order_relaxed);
        const bool in_order = !have_last_ || f.frame > last_frame_;
        if (!in_order) st_.out_of_order.fetch_add(1, std::memory_order_relaxed);
        const uint8_t o = f.owner ? 1 : 0;

        // frames ahead at the present call: earlier frames released after it
        for (uint32_t i = 0; i < kAheadRing; ++i)
            if (ring_[i] != 0 && ring_[i] > f.t_call) ++s.ahead;
        st_.ahead_hist[s.ahead < kAheadBuckets ? s.ahead : kAheadBuckets - 1].fetch_add(1, std::memory_order_relaxed);
        st_.ahead_sum.fetch_add(s.ahead, std::memory_order_relaxed);

        if (f.t_kick && f.t_call >= f.t_kick) {
            s.cpu = f.t_call - f.t_kick;
            st_.cpu.record(s.cpu);
        }
        if (f.t_present_ret >= f.t_release && f.t_present_ret) {
            s.present = f.t_present_ret - f.t_release;
            st_.present.record(s.present);
        }

        s.ready = !f.inline_present && f.t_gpu_done != 0 && f.t_release >= f.t_gpu_done;
        // a B frame presented inline after the blocking (depth-0) handover wait is ready too: its fence was waited for
        if (f.inline_present && o == 1 && f.t_gpu_done != 0 && f.t_release >= f.t_gpu_done) s.ready = true;

        // the owner's service time, from exact completions only
        if (f.t_gpu_done && f.gpu_done_exact && prev_done_exact_[o] && prev_done_[o] && f.t_kick) {
            const uint64_t from = f.t_kick > prev_done_[o] ? f.t_kick : prev_done_[o];
            if (f.t_gpu_done > from) {
                s.own = f.t_gpu_done - from;
                s.own_known = true;
            }
        }

        if (s.ready && f.t_release >= f.t_call) {
            st_.recorded[o].fetch_add(1, std::memory_order_relaxed);
            s.c2rel = f.t_release - f.t_call;
            // critical-path split of [t_call, t_release]
            const uint64_t g = clamp(f.t_gpu_done, f.t_call, f.t_release);
            const uint64_t h = clamp(f.t_head ? f.t_head : f.t_call, f.t_call, f.t_release);
            s.render = g - f.t_call;
            const uint64_t post = g > h ? g : h;  // the thread has the frame and the GPU is done
            s.queue = h > g ? h - g : 0;
            // first seen complete at or after the head without an earlier unsignalled look: when it completed is
            // unknown, so the queue part (if any) is inside render
            s.blind = !f.gpu_done_exact && f.t_gpu_done >= (f.t_head ? f.t_head : f.t_call);
            if (s.blind) st_.blind[o].fetch_add(1, std::memory_order_relaxed);
            uint64_t xs = post, xe = post;
            if (f.t_xfer_done) {
                xs = clamp(f.t_xfer_start ? f.t_xfer_start : post, post, f.t_release);
                xe = clamp(f.t_xfer_done, xs, f.t_release);
            }
            s.other = xs - post;
            s.xfer = xe - xs;
            s.hold = f.t_release - xe;
            st_.c2rel[o].record(s.c2rel);
            st_.render[o].record(s.render);
            st_.queue[o].record(s.queue);
            st_.xfer[o].record(s.xfer);
            st_.hold[o].record(s.hold);
            st_.other[o].record(s.other);
            if (f.t_kick && f.t_release >= f.t_kick) {
                s.k2rel = f.t_release - f.t_kick;
                st_.k2rel[o].record(s.k2rel);
                st_.win_k2rel.record(s.k2rel);
            }
            if (f.t_start && f.t_release >= f.t_start) {
                s.s2rel = f.t_release - f.t_start;
                st_.s2rel[o].record(s.s2rel);
            }
            if (s.own_known && s.k2rel) {
                s.added = s.k2rel > s.own ? s.k2rel - s.own : 0;
                st_.own[o].record(s.own);
                st_.added[o].record(s.added);
                st_.win_added.record(s.added);
            } else {
                st_.own_unknown.fetch_add(1, std::memory_order_relaxed);
            }
            st_.win_frames.fetch_add(1, std::memory_order_relaxed);
            // An inline frame with A work behind its release (a depth-0 handover's copy-in, a stale barrier) is left out of
            // post / k2img: nothing ever looks at that A submit's completion for it (record_a_done is the present thread's).
            if (s.k2rel && !(f.inline_present && f.a_work)) {
                if (!f.a_work) {  // the image was complete on A at the release
                    st_.post[o].record(0);
                    st_.k2img[o].record(s.k2rel);
                } else {
                    PostEntry& pe = post_[post_next_++ % kPostRing];
                    if (pe.valid) st_.post_lost.fetch_add(1, std::memory_order_relaxed);
                    pe = {true, o, f.frame, f.t_kick, f.t_release};
                }
            }
        } else {
            st_.unready.fetch_add(1, std::memory_order_relaxed);
        }

        if (in_order) {
            have_last_ = true;
            last_frame_ = f.frame;
            ring_[ring_next_++ % kAheadRing] = f.t_release;
            // the next frame of this owner measures its service from here; an inline A frame (completion unknown)
            // breaks the chain rather than lend it a wrong start
            prev_done_[o] = f.t_gpu_done;
            prev_done_exact_[o] = f.t_gpu_done != 0 && f.gpu_done_exact;
        }
        return s;
    }

    // A's work submitted at the release of `frame` (a_work) was seen complete at t (the present thread's look at that
    // fence: a poll, or the ring entry's reuse check). Frames whose completion never comes are counted post_lost when
    // their slot is reused.
    void record_a_done(uint64_t frame, uint64_t t) {
        for (PostEntry& pe : post_) {
            if (!pe.valid || pe.frame != frame) continue;
            pe.valid = false;
            if (t < pe.release) return;
            st_.post[pe.owner].record(t - pe.release);
            if (pe.kick && t >= pe.kick) st_.k2img[pe.owner].record(t - pe.kick);
            return;
        }
    }

    // Swapchain destroy / recreate, wait-idle drains, AFR off: forget the chains, keep the statistics.
    void reset() {
        for (auto& r : ring_) r = 0;
        for (auto& pe : post_) pe.valid = false;
        prev_done_[0] = prev_done_[1] = 0;
        prev_done_exact_[0] = prev_done_exact_[1] = false;
        have_last_ = false;
        st_.resets.fetch_add(1, std::memory_order_relaxed);
    }

    LatStats& stats() { return st_; }
    const LatStats& stats() const { return st_; }

private:
    static uint64_t clamp(uint64_t v, uint64_t lo, uint64_t hi) { return v < lo ? lo : (v > hi ? hi : v); }
    struct PostEntry {
        bool valid = false;
        uint8_t owner = 0;
        uint64_t frame = 0, kick = 0, release = 0;
    };

    LatStats st_;
    PostEntry post_[kPostRing];
    uint32_t post_next_ = 0;
    uint64_t ring_[kAheadRing] = {};
    uint32_t ring_next_ = 0;
    uint64_t prev_done_[2] = {};
    bool prev_done_exact_[2] = {};
    uint64_t last_frame_ = 0;
    bool have_last_ = false;
};

// ---- log lines ------------------------------------------------------------------------------------------------------
// A small appender over a caller buffer: never overflows, always NUL-terminated, stops adding once full.
struct LineBuf {
    char* p;
    size_t cap, len = 0;
    LineBuf(char* buf, size_t n) : p(buf), cap(n) { if (cap) p[0] = 0; }
    void add(const char* fmt, ...) __attribute__((format(printf, 2, 3))) {
        if (len + 1 >= cap) return;
        va_list ap;
        va_start(ap, fmt);
        const int w = std::vsnprintf(p + len, cap - len, fmt, ap);
        va_end(ap);
        if (w > 0) len = (len + static_cast<size_t>(w) < cap) ? len + static_cast<size_t>(w) : cap - 1;
    }
};

inline uint64_t us(uint64_t ns) { return ns / 1000; }
inline void clear_window_stats(LatStats& st);

// INFO, next to every AFR_STATS line (periodic, forced, destroy). One line; fields are only ever appended. Units are in
// the names: _us = microseconds, _pm = per mille. Owner suffix _a / _b = frames rendered on A / B. Per owner, ready frames
// only:
//   k2rel_<o>_us_p50|p99|max   first forwarded submit -> release
//   c2rel_<o>_us_p50|p99|max   application's present call -> release
//   s2rel_<o>_us_p50|p99       gated call returned (the frame could start) -> release; 0 when the integration sees no
//                              frame start (see the top of this file)
//   render|queue|xfer|hold|other_<o>_us_avg|p99   the split of c2rel (averages add up to c2rel's average)
//   own_<o>_us_p50, added_<o>_us_p50|p99           service time alone, and k2rel minus it
//   blind_<o>                  ready frames whose completion was first seen at the head (queue unknown, inside render)
//   post_<o>_us_avg|p99        release -> A's work for the image (copy-in) seen complete; 0 for an image complete on A
//   k2img_<o>_us_p50|p99       first submit -> that moment: the latest point the layer sees; still before the
//                              compositor and scan-out
// All frames: cpu_us_p50|p99 (kick -> present call), present_us_p50|p99 (A's vkQueuePresentKHR call), ahead_avg_pm and
// ahead_hist=<0>/<1>/<2>/<3+> (frames presented and not yet released at each present call). Window (since the previous
// AFR_LAT line of this device): win_frames, win_k2rel_us_p50|p99, win_added_us_p50|p99. Counters: frames, rec_a, rec_b,
// unready (released without a known completion: inline A frames; excluded from every age), ooo (out of order),
// own_unknown, resets, post_lost (A-side completions never seen). `excl=` restates what no field contains. The fields
// from blind_a on were appended after the first version (P8 review).
inline size_t format_lat_line(char* buf, size_t n, LatStats& st, const char* why, uint32_t dev, bool clear_window) {
    LineBuf b(buf, n);
    b.add("AFR_LAT why=%s dev=D%u excl=input_sampling,compositor,scanout frames=%llu rec_a=%llu rec_b=%llu unready=%llu"
          " ooo=%llu own_unknown=%llu resets=%llu",
          why, dev, static_cast<unsigned long long>(st.frames.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(st.recorded[0].load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(st.recorded[1].load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(st.unready.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(st.out_of_order.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(st.own_unknown.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(st.resets.load(std::memory_order_relaxed)));
    auto P = [&](const char* name, const Hist& h, uint32_t pct) {
        b.add(" %s=%llu", name, static_cast<unsigned long long>(us(h.percentile_ns(pct))));
    };
    char nm[48];
    for (int o = 0; o < 2; ++o) {
        const char c = o ? 'b' : 'a';
        auto N = [&](const char* stem, const char* tail) {
            std::snprintf(nm, sizeof nm, "%s_%c_us_%s", stem, c, tail);
            return nm;
        };
        P(N("k2rel", "p50"), st.k2rel[o], 50);
        P(N("k2rel", "p99"), st.k2rel[o], 99);
        b.add(" %s=%llu", N("k2rel", "max"), static_cast<unsigned long long>(us(st.k2rel[o].max_ns())));
        P(N("c2rel", "p50"), st.c2rel[o], 50);
        P(N("c2rel", "p99"), st.c2rel[o], 99);
        b.add(" %s=%llu", N("c2rel", "max"), static_cast<unsigned long long>(us(st.c2rel[o].max_ns())));
        P(N("s2rel", "p50"), st.s2rel[o], 50);
        P(N("s2rel", "p99"), st.s2rel[o], 99);
        const Hist* parts[] = {&st.render[o], &st.queue[o], &st.xfer[o], &st.hold[o], &st.other[o]};
        const char* names[] = {"render", "queue", "xfer", "hold", "other"};
        for (int i = 0; i < 5; ++i) {
            b.add(" %s=%llu", N(names[i], "avg"), static_cast<unsigned long long>(us(parts[i]->avg_ns())));
            P(N(names[i], "p99"), *parts[i], 99);
        }
        P(N("own", "p50"), st.own[o], 50);
        P(N("added", "p50"), st.added[o], 50);
        P(N("added", "p99"), st.added[o], 99);
    }
    P("cpu_us_p50", st.cpu, 50);
    P("cpu_us_p99", st.cpu, 99);
    P("present_us_p50", st.present, 50);
    P("present_us_p99", st.present, 99);
    uint64_t hn = 0, hq[kAheadBuckets];
    for (uint32_t i = 0; i < kAheadBuckets; ++i) hn += (hq[i] = st.ahead_hist[i].load(std::memory_order_relaxed));
    b.add(" ahead_avg_pm=%llu ahead_hist=%llu/%llu/%llu/%llu",
          static_cast<unsigned long long>(hn ? st.ahead_sum.load(std::memory_order_relaxed) * 1000 / hn : 0),
          static_cast<unsigned long long>(hq[0]), static_cast<unsigned long long>(hq[1]),
          static_cast<unsigned long long>(hq[2]), static_cast<unsigned long long>(hq[3]));
    b.add(" win_frames=%llu", static_cast<unsigned long long>(st.win_frames.load(std::memory_order_relaxed)));
    P("win_k2rel_us_p50", st.win_k2rel, 50);
    P("win_k2rel_us_p99", st.win_k2rel, 99);
    P("win_added_us_p50", st.win_added, 50);
    P("win_added_us_p99", st.win_added, 99);
    b.add(" blind_a=%llu blind_b=%llu", static_cast<unsigned long long>(st.blind[0].load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(st.blind[1].load(std::memory_order_relaxed)));
    for (int o = 0; o < 2; ++o) {
        const char c = o ? 'b' : 'a';
        b.add(" post_%c_us_avg=%llu post_%c_us_p99=%llu k2img_%c_us_p50=%llu k2img_%c_us_p99=%llu", c,
              static_cast<unsigned long long>(us(st.post[o].avg_ns())), c,
              static_cast<unsigned long long>(us(st.post[o].percentile_ns(99))), c,
              static_cast<unsigned long long>(us(st.k2img[o].percentile_ns(50))), c,
              static_cast<unsigned long long>(us(st.k2img[o].percentile_ns(99))));
    }
    b.add(" post_lost=%llu", static_cast<unsigned long long>(st.post_lost.load(std::memory_order_relaxed)));
    if (clear_window) clear_window_stats(st);
    return b.len;
}

// Empties the window fields. Call it under the accounting's lock (two concurrent readers must not both clear); a frame
// recorded between formatting and clearing is lost from the window, never double-counted. Formatting itself needs no
// lock, so the integration formats with clear_window = false outside the lock and clears under it.
inline void clear_window_stats(LatStats& st) {
    st.win_k2rel.clear();
    st.win_added.clear();
    st.win_frames.store(0, std::memory_order_relaxed);
}

// DEBUG, one per release, formatted from the FrameSplit after the lock is released.
inline size_t format_frame_line(char* buf, size_t n, const FrameTimes& f, const FrameSplit& s) {
    LineBuf b(buf, n);
    b.add("AFR_LAT_FRAME frame=%llu owner=%c ready=%d inline=%d s2rel_us=%llu k2rel_us=%llu c2rel_us=%llu render_us=%llu"
          " queue_us=%llu xfer_us=%llu hold_us=%llu other_us=%llu cpu_us=%llu present_us=%llu own_us=%llu added_us=%llu"
          " ahead=%u gate_us=%llu blind=%d",
          static_cast<unsigned long long>(f.frame), f.owner ? 'b' : 'a', s.ready ? 1 : 0, f.inline_present ? 1 : 0,
          static_cast<unsigned long long>(us(s.s2rel)), static_cast<unsigned long long>(us(s.k2rel)),
          static_cast<unsigned long long>(us(s.c2rel)), static_cast<unsigned long long>(us(s.render)),
          static_cast<unsigned long long>(us(s.queue)), static_cast<unsigned long long>(us(s.xfer)),
          static_cast<unsigned long long>(us(s.hold)), static_cast<unsigned long long>(us(s.other)),
          static_cast<unsigned long long>(us(s.cpu)), static_cast<unsigned long long>(us(s.present)),
          static_cast<unsigned long long>(us(s.own)), static_cast<unsigned long long>(us(s.added)), s.ahead,
          static_cast<unsigned long long>(us(f.gate_ns)), s.blind ? 1 : 0);
    return b.len;
}

}  // namespace wdb::mirror::afr::lat
