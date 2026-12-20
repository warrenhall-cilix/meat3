// Pair mode round 16 (M16-PACE.md): even frame pacing (WDB_PAIR_PACE, off by default) and the per-card interval statistics (PAIR_PACE,
// logged whenever pair mode alternates, the knob on or off). Pure and clock-injected: times in (ns, one monotonic clock), a decision
// out. It reads no clock, calls no Vulkan, takes no lock, allocates nothing and uses no libm (scripts/check-abi.sh). Its caller
// (pair_pace.cpp) serialises each Pacer with a non-blocking flag and sleeps OUTSIDE it. Unit test: tests/unit/test_pair_pace.cpp.
//
// The model (the lead's design, ruling 129c, with the changes M16-PACE.md part 2 gives reasons for):
//   - one Pacer per hook point: the present (vkQueuePresentKHR, before the driver's call) or the release (the return of the wait on
//     the semaphore the presenting queue signals right after each present; vkd3d-proton's swapchain wait thread waits on it);
//   - each event k has an arrival time and a card (the frame's owner); P = a smoothed two-frame period (the time between FORWARDED
//     events two apart); target(k) = forwarded(k-1) + (P/2) * pct / 100; an event that arrives before its target is held until it;
//   - each hold is capped at min(P/2, max_ns); none below a dead band of P/32 (noise is not paced);
//   - never paced: not allowed by the caller (pair state not on, DRY, fatal), the cards do not alternate, fewer than `warm` events
//     since a discontinuity (an interval over gap_ns), P over p_max_ns, the last kRing two-frame periods spread more than stable_pm;
//   - the governor: every gov_every events a probe window of gov_skip + gov_win events runs UNPACED, bracketed by paced windows of the
//     same size; the mean two-frame ARRIVAL period of the paced windows against the probe's: more than gov_tol_pm per mille longer ->
//     the percentage drops by gov_down (to 0 at worst: then only probes run); gov_up_after good verdicts in a row -> it rises by
//     gov_up, never above the asked value. Counted: checks, steps down, steps up, the last periods compared.
#pragma once

#include <cstdint>

namespace wdb::pair::pace {

inline constexpr uint64_t kUs = 1000ull, kMs = 1000000ull;

struct Config {
    uint32_t pct = 0;              // WDB_PAIR_PACE (0 = off, 100 = even spacing; clamped to 100)
    uint64_t max_ns = 6 * kMs;     // WDB_PAIR_PACE_MAX_US
    uint32_t warm = 16;            // events after a discontinuity before any hold
    uint64_t p_max_ns = 50 * kMs;  // no hold while P is above this (loading, menus)
    uint64_t gap_ns = 100 * kMs;   // an interval above this is a discontinuity: state reset
    uint32_t stable_pm = 1500;     // stable: the largest of the last kRing two-frame periods <= the smallest * stable_pm / 1000
    bool gov = true;               // WDB_PAIR_PACE_GOV (tests and an explicit, logged opt-out only)
    // a cycle of gov_every + 2 * (gov_skip + gov_win) events (about 7 s at 150 fps); the probe is gov_skip + gov_win of them unpaced
    // (1.9 %: about 1 % of all intervals stay long, below the 5 % that sets a 95th percentile); the first cycle is shortened to
    // gov_first paced events so the first verdict comes early
    uint32_t gov_every = 1024, gov_first = 240, gov_win = 16, gov_skip = 4, gov_tol_pm = 20, gov_down = 50, gov_up = 10, gov_up_after = 3;
};

// Interval histogram: 100 us buckets up to 51.2 ms and one overflow bucket; the mean from the exact sum.
struct Hist {
    static constexpr uint32_t kBuckets = 512;
    static constexpr uint64_t kWidth = 100 * kUs;
    uint32_t b[kBuckets + 1] = {};
    uint64_t n = 0, sum = 0;
    void clear() { *this = Hist{}; }
    void add(uint64_t ns) {
        const uint64_t i = ns / kWidth;
        ++b[i < kBuckets ? i : kBuckets];
        ++n;
        sum += ns;
    }
    uint64_t mean_ns() const { return n ? sum / n : 0; }
    // The upper edge of the bucket that holds the sample of rank ceil(n * pm / 1000) (p95: pm 950); the overflow bucket reads as its
    // lower edge. 0 when empty. Resolution 100 us.
    uint64_t pct_ns(uint32_t pm) const {
        if (!n) return 0;
        uint64_t rank = (n * pm + 999) / 1000;
        if (rank == 0) rank = 1;
        uint64_t c = 0;
        for (uint32_t i = 0; i <= kBuckets; ++i) {
            c += b[i];
            if (c >= rank) return i < kBuckets ? (i + 1) * kWidth : kBuckets * kWidth;
        }
        return kBuckets * kWidth;
    }
};

// What one hook point saw. `iv` is per PAIR_PACE interval (the caller clears it after each line); the counters are totals.
struct Stats {
    struct Iv {
        Hist arr[2], fwd[2];  // [0] card A, [1] card B: the interval that ENDS at this card's event, arrival-to-arrival / forwarded-to-forwarded
    } iv{};
    uint64_t events = 0, sleeps = 0, sleep_ns = 0, capped = 0, late = 0, small = 0, warm = 0, unstable = 0, slow = 0, probe = 0, noalt = 0,
             resets = 0, off = 0;
    uint64_t gov_checks = 0, gov_down = 0, gov_up = 0, gov_thin = 0, gov_probe_ns = 0, gov_paced_ns = 0;
};

// Why an event went on when it did.
enum class Why : uint8_t { NotAllowed, Off, NoAlt, Warm, Slow, Unstable, Probe, Late, Small, Hold };
inline const char* to_string(Why w) {
    static const char* const k[] = {"not_allowed", "off", "noalt", "warm", "slow", "unstable", "probe", "late", "small", "hold"};
    return k[static_cast<uint8_t>(w)];
}

struct Decision {
    Why why = Why::Off;
    bool hold = false;    // sleep until `until`, then forward
    bool capped = false;  // the hold was cut to min(P/2, max_ns)
    uint64_t until = 0;
};

class Pacer {
public:
    static constexpr uint32_t kRing = 8;

    explicit Pacer(const Config& c = Config{}) { configure(c); }
    void configure(const Config& c) {
        cfg_ = c;
        if (cfg_.pct > 100) cfg_.pct = 100;
        if (cfg_.gov_win == 0) cfg_.gov_win = 1;
        pct_now_ = cfg_.pct;
        reset_run();
    }
    const Config& config() const { return cfg_; }
    uint32_t pct_now() const { return pct_now_; }
    uint64_t period_ns() const { return p_; }
    const Stats& stats() const { return st_; }
    void clear_interval() { st_.iv = Stats::Iv{}; }

    // An event arrives at `now` for `card` (1 = A, 2 = B). stats_ok: pair mode alternates here (the statistics are kept); pace_ok: a hold
    // is allowed (pair state on, not DRY, the knob at this hook point). Every arrive() is followed by one forwarded().
    Decision arrive(uint64_t now, uint8_t card, bool stats_ok, bool pace_ok) {
        Decision d;
        pend_hold_ = false;
        pend_ok_ = false;
        if (!stats_ok) {
            reset_run();
            d.why = Why::NotAllowed;
            return d;
        }
        const uint32_t ci = card == 2 ? 1 : 0;
        bool cont = have_arr_;
        if (cont && now - last_arr_ > cfg_.gap_ns) {
            ++st_.resets;
            reset_run();
            cont = false;
        }
        if (cont && card == last_card_) {  // the cards do not alternate here
            ++st_.noalt;
            reset_run();
            cont = false;
        }
        ++st_.events;
        pend_ok_ = true;
        pend_ci_ = ci;
        pend_arr_ = now;
        pend_a2_ = (cont && have_arr2_) ? now - prev_arr_ : 0;
        if (cont) st_.iv.arr[ci].add(now - last_arr_);
        if (have_arr_ && cont) {
            prev_arr_ = last_arr_;
            have_arr2_ = true;
        } else {
            have_arr2_ = false;
        }
        last_arr_ = now;
        have_arr_ = true;
        last_card_ = card;
        ++run_;
        pend_cont_ = cont;
        // the governor's place in its cycle (only while the knob asks for pacing at this hook point)
        const bool gov_on = cfg_.gov && cfg_.pct > 0 && pace_ok;
        const bool probe = gov_on && in_probe();
        d.why = classify(now, pace_ok, probe, d);
        if (d.hold) {
            ++st_.sleeps;
            if (d.capped) ++st_.capped;
            pend_hold_ = true;
        }
        pend_why_ = d.why;
        pend_gov_ = gov_on;
        return d;
    }

    // The event was handed on at `t` (after its hold, or at once).
    void forwarded(uint64_t t) {
        if (!pend_ok_) return;
        pend_ok_ = false;
        if (pend_hold_ && t > pend_arr_) st_.sleep_ns += t - pend_arr_;
        if (pend_cont_ && have_fwd_) st_.iv.fwd[pend_ci_].add(t - last_fwd_);
        if (pend_cont_ && have_fwd2_) {
            const uint64_t f2 = t - prev_fwd_;
            p_ = p_ ? static_cast<uint64_t>(static_cast<int64_t>(p_) + (static_cast<int64_t>(f2) - static_cast<int64_t>(p_)) / 8) : f2;
            ring_[ring_i_++ % kRing] = f2;
            if (ring_n_ < kRing) ++ring_n_;
        }
        if (pend_cont_ && have_fwd_) {
            prev_fwd_ = last_fwd_;
            have_fwd2_ = true;
        } else {
            have_fwd2_ = false;
        }
        last_fwd_ = t;
        have_fwd_ = true;
        if (pend_gov_) gov_step();
    }

private:
    bool stable() const {
        if (ring_n_ < kRing) return false;
        uint64_t lo = ring_[0], hi = ring_[0];
        for (uint32_t i = 1; i < kRing; ++i) {
            if (ring_[i] < lo) lo = ring_[i];
            if (ring_[i] > hi) hi = ring_[i];
        }
        return hi * 1000 <= lo * cfg_.stable_pm;
    }
    bool in_probe() const { return gpos_ >= cfg_.gov_every && gpos_ < cfg_.gov_every + cfg_.gov_skip + cfg_.gov_win; }
    Why classify(uint64_t now, bool pace_ok, bool probe, Decision& d) {
        if (!pace_ok || cfg_.pct == 0) {
            ++st_.off;
            return Why::Off;
        }
        if (run_ < cfg_.warm || !p_) {
            ++st_.warm;
            return Why::Warm;
        }
        if (p_ > cfg_.p_max_ns) {
            ++st_.slow;
            return Why::Slow;
        }
        if (!stable()) {
            ++st_.unstable;
            return Why::Unstable;
        }
        if (probe) {
            ++st_.probe;
            return Why::Probe;
        }
        if (pct_now_ == 0 || !have_fwd_) {
            ++st_.off;
            return Why::Off;
        }
        const uint64_t half = p_ / 2;
        const uint64_t target = last_fwd_ + half * pct_now_ / 100;
        if (now >= target) {
            ++st_.late;
            return Why::Late;
        }
        uint64_t wait = target - now;
        if (wait < p_ / 32) {
            ++st_.small;
            return Why::Small;
        }
        const uint64_t cap = half < cfg_.max_ns ? half : cfg_.max_ns;
        if (wait > cap) {
            wait = cap;
            d.capped = true;
        }
        d.hold = true;
        d.until = now + wait;
        return Why::Hold;
    }
    // One event through the governor's cycle: paced [0, every) (its last gov_win events measured: pre), probe [every, every + skip +
    // win) (after skip: measured), paced again for skip + win (after skip: post); then the verdict.
    void gov_step() {
        const uint32_t E = cfg_.gov_every, S = cfg_.gov_skip, W = cfg_.gov_win;
        // only events in the active state measure (no warm-up, stable, not slow): pacing decisions or probes
        const bool active = pend_why_ == Why::Late || pend_why_ == Why::Small || pend_why_ == Why::Hold || pend_why_ == Why::Probe ||
                            (pend_why_ == Why::Off && pct_now_ == 0);
        if (active && pend_a2_) {
            if (gpos_ < E && gpos_ + W >= E) {
                pre_sum_ += pend_a2_;
                ++pre_n_;
            } else if (gpos_ >= E + S && gpos_ < E + S + W) {
                probe_sum_ += pend_a2_;
                ++probe_n_;
            } else if (gpos_ >= E + 2 * S + W && gpos_ < E + 2 * S + 2 * W) {
                post_sum_ += pend_a2_;
                ++post_n_;
            }
        }
        if (++gpos_ < E + 2 * S + 2 * W) return;
        const uint32_t need = W / 2 ? W / 2 : 1;
        if (pre_n_ >= need && probe_n_ >= need && post_n_ >= need) {
            ++st_.gov_checks;
            const uint64_t paced = (pre_sum_ / pre_n_ + post_sum_ / post_n_) / 2;
            const uint64_t probe = probe_sum_ / probe_n_;
            st_.gov_paced_ns = paced;
            st_.gov_probe_ns = probe;
            if (paced * 1000 > probe * (1000 + cfg_.gov_tol_pm)) {
                if (pct_now_ > 0) {
                    pct_now_ = pct_now_ > cfg_.gov_down ? pct_now_ - cfg_.gov_down : 0;
                    ++st_.gov_down;
                }
                good_ = 0;
            } else if (++good_ >= cfg_.gov_up_after) {
                good_ = 0;
                if (pct_now_ < cfg_.pct) {
                    pct_now_ = pct_now_ + cfg_.gov_up < cfg_.pct ? pct_now_ + cfg_.gov_up : cfg_.pct;
                    ++st_.gov_up;
                }
            }
        } else {
            ++st_.gov_thin;
        }
        gov_clear();
    }
    void gov_clear(bool first = false) {
        gpos_ = first && cfg_.gov_every > cfg_.gov_first ? cfg_.gov_every - cfg_.gov_first : 0;
        pre_sum_ = probe_sum_ = post_sum_ = 0;
        pre_n_ = probe_n_ = post_n_ = 0;
    }
    void reset_run() {
        run_ = 0;
        p_ = 0;
        ring_n_ = ring_i_ = 0;
        have_arr_ = have_arr2_ = have_fwd_ = have_fwd2_ = false;
        last_card_ = 0;
        gov_clear(true);
    }

    Config cfg_;
    Stats st_;
    uint32_t pct_now_ = 0, good_ = 0;
    uint64_t run_ = 0, p_ = 0;
    uint64_t ring_[kRing] = {};
    uint32_t ring_n_ = 0, ring_i_ = 0;
    uint64_t last_arr_ = 0, prev_arr_ = 0, last_fwd_ = 0, prev_fwd_ = 0;
    bool have_arr_ = false, have_arr2_ = false, have_fwd_ = false, have_fwd2_ = false;
    uint8_t last_card_ = 0;
    // the event between arrive() and forwarded()
    bool pend_ok_ = false, pend_hold_ = false, pend_cont_ = false, pend_gov_ = false;
    uint32_t pend_ci_ = 0;
    uint64_t pend_arr_ = 0, pend_a2_ = 0;
    Why pend_why_ = Why::Off;
    // governor
    uint32_t gpos_ = 0, pre_n_ = 0, probe_n_ = 0, post_n_ = 0;
    uint64_t pre_sum_ = 0, probe_sum_ = 0, post_sum_ = 0;
};

// The release point: which semaphore wait is "the presenting queue's signal right after a present has completed". A candidate is a
// one-semaphore timeline wait whose value's recorded signal (pair_sync.h SemBook) was submitted on the presenting queue, in a frame at
// most `near` presents back, by a thread that waits on no other semaphore and is not the presenting thread; its value rises by exactly 1
// from one wait to the next and (signal frame - value) stays constant. `lock_after` such waits in a row lock it: from then on only
// that (semaphore, thread) is the release. A locked thread that waits on anything else, or `stale` presents without the release, unlock it.
class RelLearn {
public:
    static constexpr uint32_t kCands = 4, kBad = 32;
    uint32_t lock_after = 16, near = 4, stale = 64;

    struct Seen {
        uint64_t tid = 0;          // the layer's thread id of the waiter
        uint64_t sem = 0;          // 0: not a one-semaphore timeline wait-all
        uint64_t value = 0;
        bool rec = false;          // the SemBook knew the signal
        bool on_present_q = false; // ... and it was submitted on the presenting queue
        uint64_t sig_frame = 0;    // ... in this frame (the frame clock at its submit)
        uint64_t frame_now = 0;    // the frame clock now
        uint64_t presenter = 0;    // the presenting thread's id
    };
    // Returns true when this wait is the locked release (sig_frame - 1 is then the frame whose completion it shows).
    bool see(const Seen& s) {
        if (locked_) {
            if (s.tid != ltid_) return false;
            if (s.sem == lsem_ && s.rec && s.on_present_q) {
                last_frame_ = s.frame_now;
                return true;
            }
            unlock();  // the release thread waited on something else: not a pure release waiter
            mark_bad(s.tid);
            return false;
        }
        if (is_bad(s.tid)) return false;
        if (s.tid == s.presenter || !s.sem) {
            mark_bad(s.tid);
            drop_tid(s.tid);
            return false;
        }
        if (!s.rec || !s.on_present_q || s.sig_frame == 0 || s.frame_now < s.sig_frame || s.frame_now - s.sig_frame > near) {
            mark_bad(s.tid);  // waits on another queue's signal (or an unknown one): not a pure release waiter
            drop_tid(s.tid);
            return false;
        }
        for (const Cand& o : c_)
            if (o.streak && o.tid == s.tid && o.sem != s.sem) {  // this thread waits on more than one semaphore
                mark_bad(s.tid);
                drop_tid(s.tid);
                return false;
            }
        Cand* c = find(s.sem, s.tid);
        const int64_t off = static_cast<int64_t>(s.sig_frame) - static_cast<int64_t>(s.value);
        if (c && s.value == c->last_v + 1 && off == c->off) {
            c->last_v = s.value;
            if (++c->streak >= lock_after) {
                locked_ = true;
                lsem_ = s.sem;
                ltid_ = s.tid;
                last_frame_ = s.frame_now;
                ++locks_;
                for (Cand& x : c_) x = Cand{};
            }
            return locked_;
        }
        if (!c) c = &c_[next_++ % kCands];
        c->sem = s.sem;
        c->tid = s.tid;
        c->last_v = s.value;
        c->off = off;
        c->streak = 1;
        return false;
    }
    // At a present: a lock not seen for `stale` presents is dropped (a new swapchain, a new semaphore).
    void on_present(uint64_t frame_now) {
        if (locked_ && frame_now > last_frame_ + stale) unlock();
    }
    bool locked() const { return locked_; }
    uint64_t sem() const { return locked_ ? lsem_ : 0; }
    uint64_t tid() const { return locked_ ? ltid_ : 0; }
    uint64_t locks() const { return locks_; }
    uint64_t unlocks() const { return unlocks_; }

private:
    struct Cand {
        uint64_t sem, tid, last_v;
        int64_t off;
        uint32_t streak;
    };
    Cand* find(uint64_t sem, uint64_t tid) {
        for (Cand& c : c_)
            if (c.streak && c.sem == sem && c.tid == tid) return &c;
        return nullptr;
    }
    void drop_tid(uint64_t tid) {
        for (Cand& c : c_)
            if (c.tid == tid) c = Cand{};
    }
    bool is_bad(uint64_t tid) const {
        for (uint32_t i = 0; i < kBad && i < nbad_; ++i)
            if (bad_[i] == tid) return true;
        return false;
    }
    void mark_bad(uint64_t tid) {
        if (is_bad(tid)) return;
        bad_[nbad_ % kBad] = tid;  // the oldest falls out once kBad threads were seen
        ++nbad_;
    }
    void unlock() {
        locked_ = false;
        lsem_ = ltid_ = 0;
        ++unlocks_;
    }
    Cand c_[kCands] = {};
    uint32_t next_ = 0;
    uint64_t bad_[kBad] = {};
    uint32_t nbad_ = 0;
    bool locked_ = false;
    uint64_t lsem_ = 0, ltid_ = 0, last_frame_ = 0, locks_ = 0, unlocks_ = 0;
};

}  // namespace wdb::pair::pace
