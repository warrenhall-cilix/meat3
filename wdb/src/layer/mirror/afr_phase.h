// AFR phase offset between the two devices' frames (ruling 51, DECISIONS addendum 4; WDB_AFR_PHASE). Pure and
// clock-injected, like the pacer (afr_pace.h) and the frame-start gate (afr_gate.h): it reads no clock, calls no Vulkan,
// takes no lock, allocates nothing and uses no libm. Every call is made with AfrDev::pace_mu held; PhaseStats is relaxed
// atomics read lock-free. Unit-tested: tests/unit/test_afr_phase.cpp.
//
// The problem (pacing study 13-14). Throttled at deferred depth 2, a GPU-bound application starts device A's frame k
// and device B's frame k+1 within half a millisecond of each other, so the two images COMPLETE together (image-ready
// alternation about 1980 per mille) and only the pacer's hold on the present thread spaces the releases; an occasional
// release then slips a whole period. Depth 3, the image policy and the latency gates do not break that lock.
//
// What this decides. At the start of each application frame (the integration's site: the return of the application's
// acquire, afr.cpp phase_start), whether to delay that start, and by how much, so that the two devices' images complete
// half a pair period apart (or `pm` per mille of it). Only the delay of a frame START can move a device's phase.
//
// The signal: IMAGE COMPLETIONS, not frame starts. What reaches the screen evenly is what completes evenly; frame starts
// are exact CPU times but say nothing about a device that is slower (unequal cards, a heavier frame), where even starts
// give uneven completions. The completion times are the pacer's own (the present thread's ready time, or an earlier poll's
// completion when it has one): the same samples it estimates the service times from. Phase x = (B's completion of frame
// k+1 - A's completion of frame k) mod P, one sample per pair. P is the MEASURED pair period (B-to-B completions, EMA 1/4),
// not the pacer's estimate 2 I: a hold that stretches the cadence would otherwise be measured against a period the
// application no longer runs at (seen on the pair: 13.1 ms estimated against 20 ms run).
//
// The controller (pure feedback on the measured phase, not a fixed sleep):
//   e = target - x, wrapped into [-P/2, P/2); |e| <= P/40: nothing.
//   The mover (the device whose start is delayed), chosen whenever no hold is pending: by default the early one (e > 0:
//   B completes too soon after A -> B, else A), so a hold is at most P/2; test knob WDB_TEST_AFR_PHASE_MOVER: second
//   (the device whose frame the application starts right after the other's present), a, b, faster (smaller service
//   estimate); a fixed mover takes the long way round (up to one period).
//   Mode shift (default): the correction is held at ONE start of the mover's frames, then nothing until a phase sample
//   from a pair whose B frame is at or after the held frame has been measured (the effect shows when that frame
//   completes, two or three frames later). A one-off shift lasts while both devices stay busy; when the application's
//   throttle pulls the starts back into pairs the next sample shows it and the shift is made again.
//   Mode hold (WDB_AFR_PHASE_MODE=hold): h applied at EVERY start of the mover's frames, h += (mover B ? e : -e)
//   per measured sample, clamped to [0, one period]; one change in flight as above.
//   Mode space (WDB_AFR_PHASE_MODE=space, formerly only WDB_TEST_AFR_PHASE_MODE=space; space()): open loop on the starts, both
//   devices: every frame start is held to the previous frame's start + target x P x 15/16 (at most P/2), the same drops; even
//   starts, which give even completions only when the two devices' frames take the same time. P is the shorter of the
//   measured period and the pacer's 2 I, or the pacer's 2 I alone with WDB_TEST_AFR_PHASE_SPACE_REF=pacer (ruling 59).
//   Never accumulating: a hold is the delay of one frame start, measured from that frame's own acquire; it is bounded by
//   one period (the shorter of the pacer's 2 I and the measured period, and 50 ms); nothing integrates across frames
//   except h in the hold mode, which is itself clamped.
// Dropped (no hold, nothing pending) whenever: the knob is off; the ownership pattern is not ab; the pacer is warming up
// or has no period; the pacer is not GPU-bound (a CPU-bound application has nothing to offset; the pacer's cadence input
// excludes these holds, afr.cpp pace_boundary). Where the latency gate already delayed this start by at least the hold
// nothing is held, otherwise the remainder.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string_view>

namespace wdb::mirror::afr::phase {

// ---- WDB_AFR_PHASE: off | half | <per mille of the pair period, 1-999> ----------------------------------------------
struct Knob {
    bool on = false;
    uint32_t pm = 500;  // target: B completes this far (per mille of the pair period) after A
};
inline std::optional<Knob> parse_knob(std::string_view s) {
    if (s == "off") return Knob{false, 500};
    if (s == "half") return Knob{true, 500};
    if (s.empty() || s.size() > 3) return std::nullopt;
    uint32_t v = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return std::nullopt;
        v = v * 10 + static_cast<uint32_t>(c - '0');
    }
    if (v == 0 || v >= 1000) return std::nullopt;
    return Knob{true, v};
}
// "off", "half" or the number.
inline const char* to_string(const Knob& k, char* buf, size_t n) {
    if (!k.on) return "off";
    if (k.pm == 500) return "half";
    std::snprintf(buf, n, "%u", k.pm);
    return buf;
}

enum class Why : uint8_t { Held, Off, Pattern, Warmup, NotBound, InFlight, InBand, Gate, NotOwner, Ahead, NoWait, kCount };
inline const char* to_string(Why w) {
    static const char* const k[] = {"held", "off", "pattern", "warmup", "not_bound", "in_flight", "in_band", "gate", "not_owner", "ahead", "no_wait"};
    return static_cast<size_t>(w) < sizeof(k) / sizeof(k[0]) ? k[static_cast<size_t>(w)] : "?";
}

// What the pacer knows at the moment of a decision (read under pace_mu from pace::Pacer).
struct Inputs {
    uint64_t period_ns = 0;  // the pair period: 2 x the pacer's target interval I (= max(S_A, S_B))
    bool gpu_bound = false;  // the pacer's GPU-bound test
    bool alternating = false;
    bool warm = false;       // the pacer's warm-up is over
    uint64_t gate_ns = 0;    // the latency gate's delay already applied to this frame's start (0: none)
    uint64_t svc_a_ns = 0, svc_b_ns = 0;  // the pacer's service-time estimates (0: unknown)
};

struct Params {
    uint32_t band_pm = 25;          // dead band: |e| <= P / 40 is left alone
    uint32_t min_samples = 4;       // phase samples before the first hold (and after a reset)
    uint32_t gain_pm = 1000;        // the hold moves by this share of the measured error per step
    uint64_t cap_ns = 50'000'000;   // absolute bound on one hold
    bool space = false;             // WDB_TEST_AFR_PHASE_MODE=space: every frame start (either device) is held until the previous
                                    // start + target x period (half: P/2) x 15/16: start spacing, not a one-device offset
    uint8_t mover = 1;              // WDB_TEST_AFR_PHASE_MOVER: 1 early (default: the device that completes early), 0 second (the
                                    // device whose frame the application starts right after the other's), 2 a, 3 b, 4 faster
    bool space_pacer = false;       // WDB_TEST_AFR_PHASE_SPACE_REF=pacer (ruling 59): the space mode's period is the pacer's 2 I
                                    // alone, not the shorter of it and the measured period
    bool shift = true;              // WDB_AFR_PHASE_MODE: shift (default): each correction is held at ONE frame start of
                                    // the mover, then nothing until its effect is measured; hold: at every start of its frames
};
inline std::optional<uint8_t> parse_mover(std::string_view s) {
    if (s == "second") return 0;
    if (s == "early") return 1;
    if (s == "a") return 2;
    if (s == "b") return 3;
    if (s == "faster") return 4;
    return std::nullopt;
}

// Acquires not yet followed by a present (afr.cpp phase_start / end_present). AfrDev::frame and owner advance at the
// present, so they name the frame an acquire starts only when no earlier acquire is still waiting for its present: an
// application that acquires frame k+1 before presenting frame k (a present on another thread, an early acquire) would
// otherwise have frame k's device held for frame k+1's start. Such a start is not decided (Why::Ahead).
struct AcquireTrack {
    std::atomic<uint32_t> n{0};
    // A successful acquire: true when it is the only one outstanding (AfrDev::frame is the frame it starts).
    bool acquire() { return n.fetch_add(1, std::memory_order_acq_rel) == 0; }
    void present() {
        uint32_t v = n.load(std::memory_order_acquire);
        while (v && !n.compare_exchange_weak(v, v - 1, std::memory_order_acq_rel)) {
        }
    }
    void reset() { n.store(0, std::memory_order_release); }
};

struct Decision {
    uint64_t hold_ns = 0;
    Why why = Why::Off;
};

inline constexpr uint32_t kPhaseBuckets = 40;  // 25 per mille each
inline constexpr uint64_t kMaxPeriodNs = 1'000'000'000;  // a B-to-B gap above this is a stall, not a period

struct PhaseStats {
    std::atomic<uint64_t> samples{0}, holds{0}, holds_a{0}, holds_b{0}, held_ns{0}, max_hold_ns{0};
    std::atomic<uint64_t> by_why[static_cast<size_t>(Why::kCount)] = {};
    std::atomic<uint64_t> hist[kPhaseBuckets] = {};
    std::atomic<uint64_t> last_pm{0};
    // p50 of the measured phase in per mille (upper edge of the median bucket); 0 without samples.
    uint32_t p50_pm() const {
        uint64_t n = 0, h[kPhaseBuckets];
        for (uint32_t i = 0; i < kPhaseBuckets; ++i) n += (h[i] = hist[i].load(std::memory_order_relaxed));
        if (!n) return 0;
        const uint64_t want = (n + 1) / 2;
        uint64_t seen = 0;
        for (uint32_t i = 0; i < kPhaseBuckets; ++i) {
            seen += h[i];
            if (seen >= want) return (i + 1) * (1000 / kPhaseBuckets);
        }
        return 1000;
    }
};

class Ctl {
public:
    explicit Ctl(Knob k, Params p = {}) : k_(k), p_(p) {}

    // A frame's completion as the pacer saw it (its release, in frame order) and the application's present call for it.
    // `t_done` 0 = unknown (an inline A frame): the chain breaks. Feeds one phase sample per (A frame k, B frame k+1)
    // pair, the measured pair period (B-to-B completions), and which device's frame the application starts right after
    // the other's (the present-call gaps).
    void on_done(uint64_t frame, uint8_t owner, uint64_t t_done, uint64_t t_call) {
        const uint8_t o = owner ? 1 : 0;
        if (t_done == 0) {
            have_[0] = have_[1] = false;
            return;
        }
        const uint8_t q = o ^ 1;
        if (have_[q] && frame == frame_[q] + 1 && t_call >= call_[q]) ema(gap_[o], ngap_[o], t_call - call_[q]);
        if (o == 1 && have_[1] && frame == frame_[1] + 2 && t_done > done_[1] && nper_ >= 2 &&
            (t_done - done_[1] > 4 * per_ || t_done - done_[1] > kMaxPeriodNs)) {
            reset();  // a stall (no presents, a loading screen): the measured period starts again, not from an inflated EMA
        }
        if (o == 1) {
            if (have_[1] && frame == frame_[1] + 2 && t_done > done_[1] && t_done - done_[1] <= kMaxPeriodNs)
                ema(per_, nper_, t_done - done_[1]);
            if (have_[0] && frame == frame_[0] + 1 && nper_ >= 2) sample(frame, static_cast<int64_t>(t_done) - static_cast<int64_t>(done_[0]));
        }
        have_[o] = true;
        frame_[o] = frame;
        done_[o] = t_done;
        call_[o] = t_call;
    }

    // The application is about to start frame `frame`, owned by `owner`: how long to delay that start.
    Decision decide(uint64_t frame, uint8_t owner, const Inputs& in) {
        Decision d;
        d.why = rule(frame, owner ? 1 : 0, in, &d.hold_ns);
        count(d.why);
        if (d.why == Why::Held) {
            st_.holds.fetch_add(1, std::memory_order_relaxed);
            (owner ? st_.holds_b : st_.holds_a).fetch_add(1, std::memory_order_relaxed);
            st_.held_ns.fetch_add(d.hold_ns, std::memory_order_relaxed);
            if (d.hold_ns > st_.max_hold_ns.load(std::memory_order_relaxed)) st_.max_hold_ns.store(d.hold_ns, std::memory_order_relaxed);
        }
        return d;
    }

    // WDB_TEST_AFR_PHASE_MODE=space: the hold for a frame start at `now` so that it comes at least target x P x 15/16 after
    // the previous frame's start (either device), P the measured period; the same drops as decide(); at most P/2.
    Decision space(uint64_t frame, uint64_t now, const Inputs& in) {
        Decision d;
        uint64_t h = 0;
        d.why = rule(frame, 0, in, &h);  // the drop rules (and the phase statistics); its hold is not used
        if (d.why == Why::Off || d.why == Why::Pattern || d.why == Why::Warmup || d.why == Why::NotBound) {
            count(d.why);
            return d;
        }
        h_ = 0;
        in_flight_ = false;
        const uint64_t P = p_.space_pacer || per_ >= in.period_ns ? in.period_ns : per_;
        const uint64_t gap = P * k_.pm / 1000 * 15 / 16;
        if (last_start_ && now < last_start_ + gap) d.hold_ns = last_start_ + gap - now;
        if (d.hold_ns > P / 2) d.hold_ns = P / 2;
        if (d.hold_ns > p_.cap_ns) d.hold_ns = p_.cap_ns;  // the absolute bound, as for decide()
        if (in.gate_ns >= d.hold_ns) d.hold_ns = 0;
        else d.hold_ns -= in.gate_ns;
        d.why = d.hold_ns ? Why::Held : Why::InBand;
        count(d.why);
        if (d.hold_ns) {
            st_.holds.fetch_add(1, std::memory_order_relaxed);
            st_.held_ns.fetch_add(d.hold_ns, std::memory_order_relaxed);
            if (d.hold_ns > st_.max_hold_ns.load(std::memory_order_relaxed)) st_.max_hold_ns.store(d.hold_ns, std::memory_order_relaxed);
        }
        return d;
    }
    // The frame start the integration let happen (after any hold): the space mode's reference.
    void on_start(uint64_t t) { last_start_ = t; }
    // A frame start the integration did not decide (Why::Ahead, Why::NoWait): counted only.
    void note(Why w) { count(w); }
    bool space_mode() const { return p_.space; }

    // A swapchain destroyed or created, a wait-idle drain, AFR off: the chain, the hold and any correction in flight are
    // forgotten.
    void reset() {
        have_[0] = have_[1] = have_x_ = fresh_ = in_flight_ = false;
        n_samples_ = nper_ = ngap_[0] = ngap_[1] = 0;
        h_ = 0;
    }

    const Knob& knob() const { return k_; }
    const PhaseStats& stats() const { return st_; }
    bool in_flight() const { return in_flight_; }
    uint64_t hold_ns() const { return h_; }
    uint8_t mover() const { return mover_; }
    uint64_t period_ns() const { return nper_ ? per_ : 0; }
    // The latest measured phase in per mille (tests); 1000 = none.
    uint64_t last_pm() const { return have_x_ && x_period_ ? static_cast<uint64_t>(x_ns_) * 1000 / x_period_ : 1000; }

private:
    void count(Why w) { st_.by_why[static_cast<size_t>(w)].fetch_add(1, std::memory_order_relaxed); }
    static void ema(uint64_t& v, uint32_t& n, uint64_t x) {
        v = n == 0 ? x : static_cast<uint64_t>(static_cast<int64_t>(v) + (static_cast<int64_t>(x) - static_cast<int64_t>(v)) / 4);
        if (n < 0xFFFF) ++n;
    }

    void sample(uint64_t frame, int64_t d) {
        const int64_t P = static_cast<int64_t>(per_);
        d %= P;
        if (d < 0) d += P;
        x_ns_ = d;
        x_period_ = per_;
        have_x_ = fresh_ = true;
        if (n_samples_ < 0xFFFF) ++n_samples_;
        const uint64_t pm = static_cast<uint64_t>(d) * 1000 / per_;
        st_.samples.fetch_add(1, std::memory_order_relaxed);
        st_.last_pm.store(pm, std::memory_order_relaxed);
        st_.hist[pm * kPhaseBuckets / 1000 < kPhaseBuckets ? pm * kPhaseBuckets / 1000 : kPhaseBuckets - 1].fetch_add(
            1, std::memory_order_relaxed);
        if (in_flight_ && frame >= flight_frame_) in_flight_ = false;  // the changed hold's effect is now measured
    }

    Why rule(uint64_t frame, uint8_t o, const Inputs& in, uint64_t* hold) {
        *hold = 0;
        if (!k_.on) return Why::Off;
        if (!in.alternating) return drop(Why::Pattern);
        if (!in.warm || in.period_ns == 0 || !have_x_ || n_samples_ < p_.min_samples) return drop(Why::Warmup);
        if (!in.gpu_bound) return drop(Why::NotBound);
        // bounded by one period: the pacer's (its GPU-bound estimate) and the measured one, whichever is shorter (a hold that
        // stretched the measured cadence cannot raise its own bound)
        uint64_t cap = per_ < in.period_ns ? per_ : in.period_ns;
        if (cap > p_.cap_ns) cap = p_.cap_ns;
        if (h_ > cap) h_ = cap;  // the period shrank
        if (fresh_ && !in_flight_) update(frame, in, cap);
        fresh_ = false;
        if (h_ == 0) return in_flight_ ? Why::InFlight : Why::InBand;
        if (o != mover_) return Why::NotOwner;
        if (in.gate_ns >= h_) return Why::Gate;  // the latency gate already holds this start as long
        *hold = h_ - in.gate_ns;
        if (p_.shift) {
            h_ = 0;  // one frame only; in flight until measured
            in_flight_ = true;
            flight_frame_ = frame;
        }
        return Why::Held;
    }

    // One step of the controller on the latest phase sample (once per sample, never while a change is in flight).
    void update(uint64_t frame, const Inputs& in, uint64_t cap) {
        const int64_t P = static_cast<int64_t>(per_);
        const int64_t x = x_ns_ * P / static_cast<int64_t>(x_period_ ? x_period_ : per_);
        const int64_t target = P * static_cast<int64_t>(k_.pm) / 1000;
        int64_t e = target - x;  // > 0: B early after A; < 0: A early after B
        while (e >= P / 2) e -= P;
        while (e < -P / 2) e += P;
        const int64_t band = P * static_cast<int64_t>(p_.band_pm) / 1000;
        if (e <= band && e >= -band) return;
        if (h_ == 0) {
            const uint64_t sa = in.svc_a_ns, sb = in.svc_b_ns;
            switch (p_.mover) {
                case 1: mover_ = e > 0 ? 1 : 0; break;
                case 2: mover_ = 0; break;
                case 3: mover_ = 1; break;
                case 4: mover_ = sa && sb && sa != sb ? (sa < sb ? 0 : 1) : (e > 0 ? 1 : 0); break;
                default:  // second: the device the application starts right after the other's present
                    mover_ = ngap_[0] && ngap_[1] ? (gap_[0] < gap_[1] ? 0 : 1) : (e > 0 ? 1 : 0);
            }
        }
        int64_t need = mover_ == 1 ? e : -e;  // how much later the mover's completions should come
        if (h_ == 0 && need < 0) need += P;   // the long way round
        int64_t h = static_cast<int64_t>(h_) + need * static_cast<int64_t>(p_.gain_pm) / 1000;
        if (h < 0) h = 0;
        if (h > static_cast<int64_t>(cap)) h = static_cast<int64_t>(cap);
        if (static_cast<uint64_t>(h) != h_) {
            h_ = static_cast<uint64_t>(h);
            in_flight_ = true;
            flight_frame_ = frame;
        }
    }
    Why drop(Why w) {
        in_flight_ = fresh_ = false;
        h_ = 0;
        return w;
    }

    Knob k_;
    Params p_;
    PhaseStats st_;
    bool have_[2] = {false, false};
    uint64_t frame_[2] = {}, done_[2] = {}, call_[2] = {};
    uint64_t gap_[2] = {}, per_ = 0;  // present-call gap before each device's frame; the pair period (B-to-B completions)
    uint32_t ngap_[2] = {}, nper_ = 0;
    int64_t x_ns_ = 0;
    uint64_t x_period_ = 0;
    bool have_x_ = false, fresh_ = false;
    uint32_t n_samples_ = 0;
    bool in_flight_ = false;
    uint64_t flight_frame_ = 0;
    uint64_t h_ = 0;      // the hold applied at every start of the mover's frames
    uint8_t mover_ = 1;   // the device whose frame starts are delayed
    uint64_t last_start_ = 0;  // space mode: the previous frame start
};

// Fields appended to the AFR_PACE line (only ever appended): phase (the knob), phase_target_pm, phase_pm_p50 (the
// measured phase of B's completion after A's, per mille of the pair period, median bucket's upper edge, 25 pm buckets),
// phase_samples, phase_holds (a / b), phase_held_us (total microseconds held), phase_hold_us_max, and the reasons no hold
// was made (phase_w_<why>).
inline int format_fields(char* buf, size_t cap, const Ctl* c) {
    if (!c) return std::snprintf(buf, cap, " phase=off");
    const PhaseStats& s = c->stats();
    auto ld = [](const std::atomic<uint64_t>& a) { return static_cast<unsigned long long>(a.load(std::memory_order_relaxed)); };
    auto bw = [&s](Why w) { return static_cast<unsigned long long>(s.by_why[static_cast<size_t>(w)].load(std::memory_order_relaxed)); };
    char kb[8];
    return std::snprintf(buf, cap,
                         " phase=%s phase_target_pm=%u phase_pm_p50=%u phase_samples=%llu phase_holds=%llu phase_holds_a=%llu"
                         " phase_holds_b=%llu phase_held_us=%llu phase_hold_us_max=%llu phase_w_in_band=%llu phase_w_in_flight=%llu"
                         " phase_w_not_owner=%llu phase_w_not_bound=%llu phase_w_pattern=%llu phase_w_warmup=%llu phase_w_gate=%llu"
                         " phase_w_ahead=%llu phase_w_no_wait=%llu",
                         to_string(c->knob(), kb, sizeof kb), c->knob().on ? c->knob().pm : 0, s.p50_pm(), ld(s.samples), ld(s.holds),
                         ld(s.holds_a), ld(s.holds_b), ld(s.held_ns) / 1000, ld(s.max_hold_ns) / 1000, bw(Why::InBand),
                         bw(Why::InFlight), bw(Why::NotOwner), bw(Why::NotBound), bw(Why::Pattern), bw(Why::Warmup), bw(Why::Gate),
                         bw(Why::Ahead), bw(Why::NoWait));
}

}  // namespace wdb::mirror::afr::phase
