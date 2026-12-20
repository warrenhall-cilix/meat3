// AFR phase offset (src/layer/mirror/afr_phase.h, ruling 51): the knob, the rules, and the controller on a small model of
// a GPU-bound application under AFR at deferred depth 2. The model is the mechanism of pacing study 13 (the application,
// released in pairs by the depth bound, starts both devices' frames together, so their images complete together); it shows
// what the logic does with such inputs, nothing about a real display.
#include <doctest/doctest.h>

#include "layer/mirror/afr_phase.h"

#include <cstdint>
#include <string>
#include <vector>

using namespace wdb::mirror::afr;
using u64 = uint64_t;

namespace {
constexpr u64 kMs = 1'000'000;

// One application thread: [acquire, phase hold] -> CPU c -> first submit -> present (returns once the frame `depth`
// earlier was released); devices A (even frames) and B (odd) run their frames in order; the present thread releases in
// frame order as soon as a frame is complete (no pacer hold: the controller must work without it).
struct Sim {
    u64 svc[2] = {10 * kMs, 10 * kMs};
    u64 cpu = kMs / 2;
    uint32_t depth = 2;
    bool gpu_bound = true, alternating = true;
};
struct Run {
    std::vector<u64> done, rel, hold, call;
    std::vector<uint8_t> why;
    u64 max_hold = 0;
    uint32_t holds = 0, holds_without_sample = 0;  // frames held; hold changes not preceded by a new phase sample
    uint32_t changes_late = 0;                     // holds in the second half of the run
};

// `change` is called before every frame (n, sim) so a test can alter the load, the pattern or the bound state.
template <class Change>
Run simulate(phase::Ctl* ctl, uint32_t frames, Sim s, Change change) {
    Run r;
    r.done.resize(frames);
    r.rel.resize(frames);
    r.hold.resize(frames);
    r.call.resize(frames);
    r.why.resize(frames);
    u64 app = 0, free_at[2] = {0, 0};
    uint32_t fed = 0;
    uint64_t samples_at_last_hold = 0, last_h = 0;
    for (uint32_t n = 0; n < frames; ++n) {
        change(n, s);
        const uint8_t o = s.alternating ? (n & 1) : 0;
        const u64 period = s.svc[0] > s.svc[1] ? s.svc[0] : s.svc[1];
        // the present thread's releases up to now reach the controller in frame order
        while (ctl && fed < n && r.rel[fed] <= app) {
            ctl->on_done(fed, s.alternating ? (fed & 1) : 0, r.done[fed], r.call[fed]);
            ++fed;
        }
        u64 h = 0;
        if (ctl) {
            phase::Inputs in;
            in.period_ns = period;
            in.gpu_bound = s.gpu_bound;
            in.alternating = s.alternating;
            in.warm = n >= 8;
            in.svc_a_ns = s.svc[0];
            in.svc_b_ns = s.svc[1];
            const phase::Decision d = ctl->decide(n, o, in);
            h = d.hold_ns;
            r.why[n] = static_cast<uint8_t>(d.why);
            if (d.why == phase::Why::Held) {
                // a hold decided before the previous one's effect was measured (shift mode), or a change of the held
                // amount without a new sample (hold mode)
                const u64 smp = ctl->stats().samples.load();
                if (r.holds && smp == samples_at_last_hold && (ctl->hold_ns() == 0 || ctl->hold_ns() != last_h)) ++r.holds_without_sample;
                samples_at_last_hold = smp;
                last_h = ctl->hold_ns();
                ++r.holds;
                if (n >= frames / 2) ++r.changes_late;
            }
        }
        r.hold[n] = h;
        if (h > r.max_hold) r.max_hold = h;
        const u64 start = app + h, kick = start + s.cpu;
        r.call[n] = kick;
        const u64 begin = kick > free_at[o] ? kick : free_at[o];
        r.done[n] = begin + s.svc[o];
        free_at[o] = r.done[n];
        r.rel[n] = n ? (r.done[n] > r.rel[n - 1] ? r.done[n] : r.rel[n - 1]) : r.done[n];
        const u64 gate = n >= s.depth ? r.rel[n - s.depth] : 0;
        app = kick > gate ? kick : gate;
    }
    return r;
}
Run simulate(phase::Ctl* ctl, uint32_t frames, Sim s) {
    return simulate(ctl, frames, s, [](uint32_t, Sim&) {});
}

// Image-ready alternation over frames [from, to): sum |d_k - d_k-1| / sum d_k of the intervals between consecutive
// frames' completions in frame order, in per mille (0 = even; a locked pair about 2000).
u64 alt_pm(const std::vector<u64>& done, size_t from, size_t to) {
    u64 num = 0, den = 0;
    int64_t prev = -1;
    for (size_t k = from + 1; k < to; ++k) {
        const int64_t d = static_cast<int64_t>(done[k]) - static_cast<int64_t>(done[k - 1]);
        const int64_t ad = d < 0 ? -d : d;
        if (prev >= 0) num += static_cast<u64>(ad > prev ? ad - prev : prev - ad);
        den += static_cast<u64>(ad);
        prev = ad;
    }
    return den ? num * 1000 / den : 0;
}
// Mean release interval over whole pairs [from, to) (to - from even).
u64 rate_ns(const std::vector<u64>& rel, size_t from, size_t to) { return (rel[to - 1] - rel[from - 1]) / (to - from); }
}  // namespace

TEST_CASE("phase: WDB_AFR_PHASE parses off, half and per mille 1-999 only") {
    CHECK(!phase::parse_knob("off")->on);
    CHECK(phase::parse_knob("half")->on);
    CHECK(phase::parse_knob("half")->pm == 500);
    CHECK(phase::parse_knob("400")->pm == 400);
    CHECK(phase::parse_knob("1")->pm == 1);
    CHECK(phase::parse_knob("999")->pm == 999);
    CHECK_FALSE(phase::parse_knob("0"));
    CHECK_FALSE(phase::parse_knob("1000"));
    CHECK_FALSE(phase::parse_knob("-5"));
    CHECK_FALSE(phase::parse_knob("4x"));
    CHECK_FALSE(phase::parse_knob(""));
    CHECK_FALSE(phase::parse_knob("auto"));
    char b[8];
    CHECK(std::string(phase::to_string(*phase::parse_knob("off"), b, sizeof b)) == "off");
    CHECK(std::string(phase::to_string(*phase::parse_knob("half"), b, sizeof b)) == "half");
    CHECK(std::string(phase::to_string(*phase::parse_knob("300"), b, sizeof b)) == "300");
}

TEST_CASE("phase: the model locks without the offset (the premise)") {
    const Run r = simulate(nullptr, 200, Sim{});
    CHECK(alt_pm(r.done, 100, 200) > 1700);
}

TEST_CASE("phase: converges from the locked state, bounded, one correction in flight, no throughput cost") {
    phase::Ctl ctl(phase::Knob{true, 500});
    const Run off = simulate(nullptr, 300, Sim{});
    const Run r = simulate(&ctl, 300, Sim{});
    CHECK(alt_pm(r.done, 150, 300) < 100);
    CHECK(r.max_hold <= 5 * kMs);                    // equal devices: <= half the pair period
    CHECK(r.holds >= 1);
    CHECK(r.changes_late <= 2);                       // converges: the hold settles
    CHECK(r.holds_without_sample == 0);               // never a change before the previous one's effect was measured
    CHECK(rate_ns(r.rel, 150, 300) <= rate_ns(off.rel, 150, 300) + kMs / 100);
    // the measured phase sits near the target
    const u64 pm = ctl.last_pm();
    CHECK(pm >= 438);
    CHECK(pm <= 562);
    CHECK(ctl.stats().p50_pm() >= 450);
    CHECK(ctl.stats().p50_pm() <= 575);
}

TEST_CASE("phase: the hold mode (WDB_TEST_AFR_PHASE_MODE=hold) converges too and stays bounded") {
    phase::Params pp;
    pp.shift = false;
    phase::Ctl ctl(phase::Knob{true, 500}, pp);
    const Run r = simulate(&ctl, 300, Sim{});
    CHECK(alt_pm(r.done, 150, 300) < 150);
    CHECK(r.max_hold <= 10 * kMs);  // never more than one period
    CHECK(r.holds_without_sample == 0);
    for (int slow = 0; slow < 2; ++slow) {
        phase::Ctl c2(phase::Knob{true, 500}, pp);
        const Run r2 = simulate(&c2, 400, Sim{}, [slow](uint32_t n, Sim& s) {
            if (n == 200) s.svc[slow] = 13 * kMs;
        });
        CAPTURE(slow);
        CHECK(r2.max_hold <= 13 * kMs);  // never more than one period
        CHECK(c2.hold_ns() <= 13 * kMs);
    }
}

TEST_CASE("phase: another target (300 per mille) is reached too") {
    phase::Ctl ctl(phase::Knob{true, 300});
    const Run r = simulate(&ctl, 300, Sim{});
    const u64 pm = ctl.last_pm();
    CHECK(pm >= 238);
    CHECK(pm <= 362);
    CHECK(r.max_hold <= 5 * kMs);
}

TEST_CASE("phase: a period change (both devices 10 -> 14 ms) is followed") {
    phase::Ctl ctl(phase::Knob{true, 500});
    const Run r = simulate(&ctl, 400, Sim{}, [](uint32_t n, Sim& s) {
        if (n == 200) s.svc[0] = s.svc[1] = 14 * kMs;
    });
    const Run off = simulate(nullptr, 400, Sim{}, [](uint32_t n, Sim& s) {
        if (n == 200) s.svc[0] = s.svc[1] = 14 * kMs;
    });
    CHECK(alt_pm(r.done, 300, 400) < alt_pm(off.done, 300, 400) / 2);
    CHECK(r.max_hold <= 7 * kMs);
    CHECK(r.holds_without_sample == 0);
}

TEST_CASE("phase: one device suddenly slower stays stable and bounded") {
    for (int slow = 0; slow < 2; ++slow) {
        phase::Ctl ctl(phase::Knob{true, 500});
        const Run off = simulate(nullptr, 400, Sim{}, [slow](uint32_t n, Sim& s) {
            if (n == 200) s.svc[slow] = 13 * kMs;
        });
        const Run r = simulate(&ctl, 400, Sim{}, [slow](uint32_t n, Sim& s) {
            if (n == 200) s.svc[slow] = 13 * kMs;
        });
        CAPTURE(slow);
        CHECK(r.max_hold <= 13 * kMs);                // unequal devices: <= one period
        CHECK(r.holds_without_sample == 0);
        // stable, not necessarily better: in this model the slower device's queue absorbs a shift of its frames
        CHECK(alt_pm(r.done, 300, 400) <= alt_pm(off.done, 300, 400) + 150);
        // no lasting cost: the slower device sets the rate either way
        CHECK(rate_ns(r.rel, 300, 400) <= rate_ns(off.rel, 300, 400) + kMs / 10);
        // and it settles: the hold of the last 100 frames changes little
        u64 lo = UINT64_MAX, hi = 0;
        for (size_t k = 300; k < 400; ++k)
            if (r.hold[k]) {
                lo = r.hold[k] < lo ? r.hold[k] : lo;
                hi = r.hold[k] > hi ? r.hold[k] : hi;
            }
        CHECK(hi - (lo == UINT64_MAX ? hi : lo) <= kMs);
    }
}

TEST_CASE("phase: no hold when the pattern is not ab; a correction in flight is dropped") {
    phase::Ctl ctl(phase::Knob{true, 500});
    const Run r = simulate(&ctl, 300, Sim{}, [](uint32_t n, Sim& s) {
        if (n == 12) s.alternating = false;
    });
    for (size_t k = 12; k < 300; ++k) CHECK(r.hold[k] == 0);
    CHECK(ctl.stats().by_why[static_cast<size_t>(phase::Why::Pattern)].load() > 0);
    CHECK_FALSE(ctl.in_flight());
}

TEST_CASE("phase: no hold while the pacer is not GPU-bound; resumes when it is again") {
    phase::Ctl ctl(phase::Knob{true, 500});
    const Run r = simulate(&ctl, 400, Sim{}, [](uint32_t n, Sim& s) { s.gpu_bound = n >= 200; });
    for (size_t k = 0; k < 200; ++k) CHECK(r.hold[k] == 0);
    CHECK(ctl.stats().by_why[static_cast<size_t>(phase::Why::NotBound)].load() > 0);
    CHECK(alt_pm(r.done, 300, 400) < 100);
    // leaving the GPU-bound state again: nothing held from then on
    phase::Ctl c2(phase::Knob{true, 500});
    const Run r2 = simulate(&c2, 300, Sim{}, [](uint32_t n, Sim& s) { s.gpu_bound = n < 9; });
    for (size_t k = 9; k < 300; ++k) CHECK(r2.hold[k] == 0);
}

TEST_CASE("phase: off holds nothing and counts nothing but `off`") {
    phase::Ctl ctl(phase::Knob{false, 500});
    const Run r = simulate(&ctl, 200, Sim{});
    for (u64 h : r.hold) CHECK(h == 0);
    CHECK(ctl.stats().holds.load() == 0);
    CHECK(alt_pm(r.done, 100, 200) > 1700);
}

TEST_CASE("phase: rules on single decisions (warm-up, period, owner, latency gate, in flight, bound, reset)") {
    phase::Params pp;
    pp.min_samples = 2;
    pp.shift = false;  // the controlled hold: every start of the mover's frames
    phase::Ctl ctl(phase::Knob{true, 500}, pp);
    phase::Inputs in;
    in.period_ns = 10 * kMs;
    in.gpu_bound = in.alternating = in.warm = true;
    // no sample yet: warm-up
    CHECK(ctl.decide(1, 1, in).why == phase::Why::Warmup);
    // locked pairs every 10 ms: A's frame k and B's frame k+1 complete 0.5 ms apart; B's present call comes 0.2 ms after A's
    for (u64 k = 0; k < 8; k += 2) {
        ctl.on_done(k, 0, 100 * kMs + k * 5 * kMs, 90 * kMs + k * 5 * kMs);
        ctl.on_done(k + 1, 1, 100 * kMs + k * 5 * kMs + kMs / 2, 90 * kMs + k * 5 * kMs + kMs / 5);
    }
    CHECK(ctl.period_ns() == 10 * kMs);
    CHECK(ctl.last_pm() == 50);
    // the mover is B (started right after A's present); A's start is not held
    CHECK(ctl.decide(8, 0, in).why == phase::Why::NotOwner);
    CHECK(ctl.mover() == 1);
    CHECK(ctl.hold_ns() == 4 * kMs + kMs / 2);
    CHECK(ctl.in_flight());
    // the latency gate already held B's start 6 ms: nothing more; 1 ms: the remainder
    in.gate_ns = 6 * kMs;
    CHECK(ctl.decide(9, 1, in).why == phase::Why::Gate);
    in.gate_ns = kMs;
    phase::Decision d = ctl.decide(9, 1, in);
    CHECK(d.why == phase::Why::Held);
    CHECK(d.hold_ns == 3 * kMs + kMs / 2);
    in.gate_ns = 0;
    // B at 7 ms after A, measured on frame 9 (>= 8: the change is measured): the hold shrinks by 2 ms
    ctl.on_done(8, 0, 133 * kMs + kMs / 2, 125 * kMs);
    ctl.on_done(9, 1, 140 * kMs + kMs / 2, 126 * kMs);
    CHECK_FALSE(ctl.in_flight());
    CHECK(ctl.decide(11, 1, in).hold_ns == 2 * kMs + kMs / 2);
    // never more than one period
    CHECK(ctl.hold_ns() <= ctl.period_ns());
    // leaving the GPU-bound state drops the hold
    in.gpu_bound = false;
    CHECK(ctl.decide(12, 0, in).why == phase::Why::NotBound);
    CHECK(ctl.hold_ns() == 0);
    in.gpu_bound = true;
    // a B completion before A's (negative difference) wraps into the period
    ctl.reset();
    for (u64 k = 20; k < 26; k += 2) {
        ctl.on_done(k, 0, 200 * kMs + k * 5 * kMs, 190 * kMs + k * 5 * kMs);
        ctl.on_done(k + 1, 1, 199 * kMs + k * 5 * kMs, 191 * kMs + k * 5 * kMs);
    }
    CHECK(ctl.last_pm() == 900);
    // an inline A frame (completion unknown) breaks the pair
    ctl.on_done(26, 0, 0, 0);
    ctl.on_done(27, 1, 335 * kMs, 330 * kMs);
    CHECK(ctl.last_pm() == 900);
    char line[1024];
    CHECK(phase::format_fields(line, sizeof line, &ctl) > 0);
    CHECK(std::string(line).find(" phase=half phase_target_pm=500 phase_pm_p50=") == 0);
    CHECK(phase::format_fields(line, sizeof line, nullptr) > 0);
    CHECK(std::string(line) == " phase=off");
}

TEST_CASE("phase: the space mode holds every frame start to the previous start + P/2 x 15/16, bounded, with the drops") {
    phase::Params pp;
    pp.space = true;
    pp.min_samples = 2;
    phase::Ctl ctl(phase::Knob{true, 500}, pp);
    phase::Inputs in;
    in.period_ns = 10 * kMs;
    in.gpu_bound = in.alternating = in.warm = true;
    CHECK(ctl.space_mode());
    CHECK(ctl.space(0, 50 * kMs, in).why == phase::Why::Warmup);  // no measured period yet
    for (u64 k = 0; k < 8; k += 2) {
        ctl.on_done(k, 0, 100 * kMs + k * 5 * kMs, 90 * kMs + k * 5 * kMs);
        ctl.on_done(k + 1, 1, 100 * kMs + k * 5 * kMs + kMs / 2, 90 * kMs + k * 5 * kMs + kMs / 5);
    }
    ctl.on_start(200 * kMs);
    // 0.5 ms after the previous start: held to 200 + 5 x 15/16 = 204.6875 ms
    phase::Decision d = ctl.space(8, 200 * kMs + kMs / 2, in);
    CHECK(d.why == phase::Why::Held);
    CHECK(d.hold_ns == 4 * kMs + 687500 - kMs / 2);
    // already later than that: nothing
    ctl.on_start(210 * kMs);
    CHECK(ctl.space(9, 216 * kMs, in).hold_ns == 0);
    // the latency gate's delay counts
    ctl.on_start(220 * kMs);
    in.gate_ns = 2 * kMs;
    d = ctl.space(10, 220 * kMs, in);
    CHECK(d.hold_ns == 4 * kMs + 687500 - 2 * kMs);
    in.gate_ns = 0;
    // a stale previous start never gives more than half a period
    ctl.on_start(300 * kMs);
    CHECK(ctl.space(11, 300 * kMs, in).hold_ns <= 5 * kMs);
    // drops: not GPU-bound, pattern
    in.gpu_bound = false;
    CHECK(ctl.space(12, 301 * kMs, in).hold_ns == 0);
    in.gpu_bound = true;
    in.alternating = false;
    CHECK(ctl.space(13, 301 * kMs, in).why == phase::Why::Pattern);
}


// Review of ruling 51: AfrDev::frame advances at the present, so an acquire made before the previous acquire's present
// must not be decided against frame/owner (they name the earlier frame).
TEST_CASE("phase: an acquire ahead of the previous acquire's present is not decided") {
    phase::AcquireTrack t;
    CHECK(t.acquire());   // acquire(0): frame 0 is the frame it starts
    t.present();          // present(0)
    CHECK(t.acquire());   // acquire(1) after present(0)
    CHECK_FALSE(t.acquire());  // acquire(2) before present(1): ahead
    t.present();          // present(1)
    CHECK_FALSE(t.acquire());  // acquire(3) while acquire(2) is outstanding: still ahead
    t.present();
    t.present();
    t.present();          // extra presents never wrap the count
    CHECK(t.n.load() == 0);
    CHECK(t.acquire());
    t.reset();            // a swapchain or wait-idle reset forgets an acquire that was never presented
    CHECK(t.acquire());
    phase::Ctl ctl(phase::Knob{true, 500});
    ctl.note(phase::Why::Ahead);
    ctl.note(phase::Why::NoWait);
    ctl.note(phase::Why::NoWait);
    char line[1024];
    CHECK(phase::format_fields(line, sizeof line, &ctl) > 0);
    CHECK(std::string(line).find(" phase_w_ahead=1 phase_w_no_wait=2") != std::string::npos);
    CHECK(ctl.stats().holds.load() == 0);
}

TEST_CASE("phase: a stall does not leave the measured pair period inflated") {
    phase::Ctl ctl(phase::Knob{true, 500});
    u64 t = 100 * kMs;
    u64 k = 0;
    for (; k < 20; k += 2, t += 20 * kMs) {
        ctl.on_done(k, 0, t, t);
        ctl.on_done(k + 1, 1, t + 10 * kMs, t + kMs);
    }
    CHECK(ctl.period_ns() == 20 * kMs);
    t += 20'000 * kMs;  // 20 s without a frame
    for (u64 e = k + 6; k < e; k += 2, t += 20 * kMs) {
        ctl.on_done(k, 0, t, t);
        ctl.on_done(k + 1, 1, t + 10 * kMs, t + kMs);
    }
    CHECK(ctl.period_ns() == 20 * kMs);
}

TEST_CASE("phase: the space mode keeps the absolute 50 ms bound on a hold") {
    phase::Params pp;
    pp.space = true;
    pp.min_samples = 2;
    phase::Ctl ctl(phase::Knob{true, 500}, pp);
    phase::Inputs in;
    in.period_ns = 200 * kMs;  // the pacer's I at its 100 ms clamp
    in.gpu_bound = in.alternating = in.warm = true;
    u64 t = 1000 * kMs;
    for (u64 k = 0; k < 8; k += 2, t += 200 * kMs) {
        ctl.on_done(k, 0, t, t);
        ctl.on_done(k + 1, 1, t + 100 * kMs, t + kMs);
    }
    ctl.on_start(t);
    phase::Decision d = ctl.space(8, t + kMs, in);
    CHECK(d.why == phase::Why::Held);
    CHECK(d.hold_ns == 50 * kMs);
}

TEST_CASE("phase: the space mode by the pacer's interval (WDB_TEST_AFR_PHASE_SPACE_REF=pacer, ruling 59)") {
    for (bool pacer : {false, true}) {
        phase::Params pp;
        pp.space = true;
        pp.space_pacer = pacer;
        pp.min_samples = 2;
        phase::Ctl ctl(phase::Knob{true, 500}, pp);
        phase::Inputs in;
        in.period_ns = 12 * kMs;  // the pacer's 2 I, longer than the measured 10 ms
        in.gpu_bound = in.alternating = in.warm = true;
        for (u64 k = 0; k < 8; k += 2) {
            ctl.on_done(k, 0, 100 * kMs + k * 5 * kMs, 90 * kMs + k * 5 * kMs);
            ctl.on_done(k + 1, 1, 100 * kMs + k * 5 * kMs + kMs / 2, 90 * kMs + k * 5 * kMs + kMs / 5);
        }
        ctl.on_start(200 * kMs);
        const phase::Decision d = ctl.space(8, 200 * kMs, in);
        CHECK(d.why == phase::Why::Held);
        CHECK(d.hold_ns == (pacer ? 5'625'000u : 4'687'500u));  // 12 ms or 10 ms x 1/2 x 15/16
    }
}
