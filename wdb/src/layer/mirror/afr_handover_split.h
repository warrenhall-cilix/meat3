// The legs of one deferred handover (AFR_STATS, appended 2026-11-18; docs/AFR.md 12.9). Pure: no Vulkan, no state.
//
// A deferred B frame on the present thread:
//   t_enq     the application's present enqueued the record (B's render work and the layer's copy-out are on B's queue)
//   t_head    the present thread took it (the record ahead of it was released)
//   t_wait_end  B's fence seen signalled (B's render work AND the copy-out are complete)
//   t_copyin  A's copy-in submitted (handover_us ends here, as before)
//   own queue: the copy-in's fence seen (own_copyin)
// B's copy-out is timed on B's GPU: a timestamp at its start written when all earlier work on B's queue has completed (B's own
// rendering of the frame) and one after the copy. So the wait for B splits into the part before B's copy-out began (B still
// rendering: not a handover cost) and the copy-out inside the wait. The fence-to-wake latency is counted in b_render (a few
// microseconds; the GPU and host clocks are not correlated, so the copy-out is placed at the end of the wait).
#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>

namespace wdb::mirror::afr::split {

struct Legs {
    uint64_t queued_ns = 0;    // t_head - t_enq: behind the record ahead of it
    uint64_t wait_ns = 0;      // the wait for B's fence (handover_wait_us)
    uint64_t b_render_ns = 0;  // the part of the wait before B's copy-out began (B's own work on the frame); 0 without timestamps
    uint64_t b_copyout_ns = 0; // B's copy-out on B's GPU (timestamps); 0 without
    uint64_t after_b_ns = 0;   // B's fence seen -> A's copy-in submitted (host step, diagnostics left out, submit)
    uint64_t copyin_ns = 0;    // own queue: the copy-in submitted -> its fence seen; 0 on the application's queue
    uint64_t total_ns = 0;     // handover_us: t_enq -> copy-in submitted, diagnostics left out
    bool ts = false;           // B's timestamps were read
};

// GPU ticks -> ns. `bits` timestampValidBits (64 or less), `period` ns per tick. False when unusable (no bits, a zero period, the
// end before the start after masking).
inline bool ticks_to_ns(uint64_t t0, uint64_t t1, uint32_t bits, float period, uint64_t* ns) {
    if (bits == 0 || !(period > 0.0f)) return false;
    const uint64_t mask = bits >= 64 ? ~0ull : ((1ull << bits) - 1);
    t0 &= mask;
    t1 &= mask;
    const uint64_t d = (t1 - t0) & mask;  // one wrap is allowed
    if (bits >= 64 && t1 < t0) return false;
    *ns = static_cast<uint64_t>(static_cast<double>(d) * static_cast<double>(period));
    return true;
}

// The legs from the present thread's stamps. `diag_ns`: diagnostics inside [t_wait_end, t_copyin) (DEBUG scan, verify),
// left out of after_b as handover_us leaves them out. Every difference saturates at 0.
inline Legs legs(uint64_t t_enq, uint64_t t_head, uint64_t wait_ns, uint64_t t_wait_end, uint64_t t_copyin, uint64_t diag_ns,
                 uint64_t total_ns, bool ts, uint64_t copyout_ns, uint64_t copyin_ns) {
    auto sub = [](uint64_t a, uint64_t b) { return a > b ? a - b : 0; };
    Legs l;
    l.queued_ns = t_head ? sub(t_head, t_enq) : 0;
    l.wait_ns = wait_ns;
    l.ts = ts;
    if (ts) {
        l.b_copyout_ns = copyout_ns;
        l.b_render_ns = sub(wait_ns, std::min(wait_ns, copyout_ns));
    }
    l.after_b_ns = t_wait_end ? sub(sub(t_copyin, t_wait_end), diag_ns) : 0;
    l.copyin_ns = copyin_ns;
    l.total_ns = total_ns;
    return l;
}

// Sums over the deferred path's handovers (AFR_STATS). n: handovers counted; n_ts: those with B's timestamps; n_own: those whose
// copy-in was waited for on the own queue.
struct Sums {
    std::atomic<uint64_t> n{0}, n_ts{0}, n_own{0};
    std::atomic<uint64_t> queued{0}, total{0}, after_b{0}, b_render{0}, b_copyout{0}, copyin{0}, xfer{0};
    void add(const Legs& l) {
        n.fetch_add(1, std::memory_order_relaxed);
        queued.fetch_add(l.queued_ns, std::memory_order_relaxed);
        total.fetch_add(l.total_ns, std::memory_order_relaxed);
        after_b.fetch_add(l.after_b_ns, std::memory_order_relaxed);
        if (l.copyin_ns) {
            n_own.fetch_add(1, std::memory_order_relaxed);
            copyin.fetch_add(l.copyin_ns, std::memory_order_relaxed);
        }
        if (l.ts) {
            n_ts.fetch_add(1, std::memory_order_relaxed);
            b_render.fetch_add(l.b_render_ns, std::memory_order_relaxed);
            b_copyout.fetch_add(l.b_copyout_ns, std::memory_order_relaxed);
            // The transfer itself: B's copy-out + B's fence to A's copy-in submitted + A's copy-in (own queue).
            xfer.fetch_add(l.b_copyout_ns + l.after_b_ns + l.copyin_ns, std::memory_order_relaxed);
        }
    }
};

// The appended AFR_STATS fields (leading space, no trailing one). Averages in us; 0 when nothing was counted.
inline int format(char* buf, size_t cap, const Sums& s) {
    auto ld = [](const std::atomic<uint64_t>& a) { return a.load(std::memory_order_relaxed); };
    auto avg = [](uint64_t sum, uint64_t n) { return static_cast<unsigned long long>(n ? sum / n / 1000 : 0); };
    const uint64_t n = ld(s.n), nt = ld(s.n_ts), no = ld(s.n_own);
    return std::snprintf(buf, cap,
                         " handover_split=%llu handover_ts=%llu handover_us_avg=%llu handover_queued_us_avg=%llu handover_b_render_us_avg=%llu "
                         "handover_b_copyout_us_avg=%llu handover_after_b_us_avg=%llu handover_copyin_us_avg=%llu handover_xfer_us_avg=%llu",
                         static_cast<unsigned long long>(n), static_cast<unsigned long long>(nt), avg(ld(s.total), n), avg(ld(s.queued), n),
                         avg(ld(s.b_render), nt), avg(ld(s.b_copyout), nt), avg(ld(s.after_b), n), avg(ld(s.copyin), no), avg(ld(s.xfer), nt));
}

}  // namespace wdb::mirror::afr::split
