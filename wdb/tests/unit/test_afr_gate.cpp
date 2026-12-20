// AFR frame-start gate (src/layer/mirror/afr_gate.h): rules, bounds, and behaviour on synthetic traces from the model in
// afr_frame_sim.h. The traces are a model of a game under AFR, not a measurement: they show what the logic does with
// the inputs the layer will see, nothing about a real display.
#include <doctest/doctest.h>

#include "afr_frame_sim.h"
#include "layer/mirror/afr_gate.h"

#include <cstdio>
#include <cstdlib>
#include <string>

using namespace wdb::mirror::afr;
using afrsim::kMs;
using afrsim::u64;

namespace {

// Mean |D(n) - D(n-2)| / mean D over the second half of a delay series, in per mille: how much a gate's delay for one
// card swings from one of that card's frames to the next.
u64 osc_pm(const std::vector<u64>& d) {
    u64 diff = 0, sum = 0, k = 0;
    for (size_t i = d.size() / 2; i < d.size(); ++i) {
        sum += d[i];
        if (i >= 2) {
            diff += d[i] > d[i - 2] ? d[i] - d[i - 2] : d[i - 2] - d[i];
            ++k;
        }
    }
    const u64 n = d.size() - d.size() / 2;
    if (!k || !sum) return 0;
    return (diff / k) * 1000 / (sum / n);
}
u64 idle_pm(const afrsim::Result& r) {
    const u64 idle = r.idle_ns[0] + r.idle_ns[1], busy = r.busy_ns[0] + r.busy_ns[1];
    return idle + busy ? idle * 1000 / (idle + busy) : 0;
}
afrsim::Cfg gpu_bound(uint32_t jitter_pm = 50) {
    afrsim::Cfg c;
    c.svc_jitter_pm = jitter_pm;
    c.cpu_jitter_pm = 100;
    c.frames = 1200;
    return c;
}
size_t count(const std::vector<gate::Why>& w, gate::Why x, size_t from = 0) {
    size_t n = 0;
    for (size_t i = from; i < w.size(); ++i) n += w[i] == x;
    return n;
}

}  // namespace

TEST_CASE("gate: names") {
    CHECK(gate::parse_mode("off") == gate::Mode::Off);
    CHECK(gate::parse_mode("low") == gate::Mode::Low);
    CHECK(gate::parse_mode("ultra") == gate::Mode::Ultra);
    CHECK(!gate::parse_mode(""));
    CHECK(!gate::parse_mode("Low"));
    CHECK(!gate::parse_mode("on"));
    CHECK(std::string(gate::to_string(gate::Mode::Ultra)) == "ultra");
    for (uint8_t i = 0; i < static_cast<uint8_t>(gate::Why::kCount); ++i)
        CHECK(std::string(gate::to_string(static_cast<gate::Why>(i))) != "?");
    CHECK(std::string(gate::to_string(gate::Why::NoQueue)) == "no_queue");
    for (uint8_t i = 0; i < static_cast<uint8_t>(gate::Bound::kCount); ++i)
        CHECK(std::string(gate::to_string(static_cast<gate::Bound>(i))) != "?");
}

TEST_CASE("gate: the site is opt-in, never vkd3d-proton's or DXVK's present, and refused on a contradiction") {
    CHECK(gate::parse_site_knob("auto") == gate::SiteKnob::Auto);
    CHECK(gate::parse_site_knob("present") == gate::SiteKnob::Present);
    CHECK(gate::parse_site_knob("none") == gate::SiteKnob::None);
    CHECK(gate::parse_site_knob("token") == gate::SiteKnob::Token);
    CHECK(!gate::parse_site_knob("tokens"));
    CHECK(!gate::parse_site_knob(""));
    CHECK(gate::classify_engine(nullptr) == gate::Engine::Unknown);
    CHECK(gate::classify_engine("") == gate::Engine::Unknown);
    CHECK(gate::classify_engine("vkd3d") == gate::Engine::Vkd3d);
    CHECK(gate::classify_engine("DXVK") == gate::Engine::Dxvk);
    CHECK(gate::classify_engine("Unreal Engine") == gate::Engine::Other);
    CHECK(std::string(gate::to_string(gate::Site::Present)) == "present");

    // one thread presents and makes the next frame's first submit; workers submit to another queue: passes after 64
    gate::SiteProbe loop;
    constexpr u64 kMain = 1, kWorker = 2, kRender = 3, kQ = 0x10, kQ2 = 0x20;
    loop.on_submit(kWorker, kQ);  // loading, before any present: ignored
    for (uint32_t i = 0; i < gate::SiteProbe::kFrames; ++i) {
        CHECK(loop.state() == gate::SiteProbe::State::Probing);
        loop.on_present(kMain, kQ);
        loop.on_submit(kMain, kQ);
        loop.on_submit(kWorker, kQ2);
        loop.on_submit(kMain, kQ);
    }
    CHECK(loop.state() == gate::SiteProbe::State::Ok);

    // the first submit after a present from another thread: refused for good
    gate::SiteProbe split;
    split.on_present(kRender, kQ);
    split.on_submit(kMain, kQ2);
    CHECK(split.state() == gate::SiteProbe::State::Refused);
    CHECK(std::string(split.why()) == "first_submit_thread");
    for (int i = 0; i < 100; ++i) split.on_present(kRender, kQ);
    CHECK(split.state() == gate::SiteProbe::State::Refused);
    // another thread submits to the queue the application presents on (it would wait on the app's queue lock while
    // the presenting thread sleeps)
    gate::SiteProbe shared;
    shared.on_present(kMain, kQ);
    shared.on_submit(kMain, kQ);
    shared.on_submit(kWorker, kQ);
    CHECK(std::string(shared.why()) == "other_thread_on_present_queue");
    gate::SiteProbe moved;
    moved.on_present(kMain, kQ);
    moved.on_present(kWorker, kQ);
    CHECK(std::string(moved.why()) == "present_thread");

    // choose_site: auto never chooses present; vkd3d and DXVK never get it; present needs the probe's pass
    using K = gate::SiteKnob;
    using E = gate::Engine;
    gate::SiteProbe probing;
    for (E e : {E::Unknown, E::Vkd3d, E::Dxvk, E::Other})
        for (const gate::SiteProbe* pr : {&loop, &split, &probing}) {
            CHECK(gate::choose_site(K::Auto, e, *pr).site == gate::Site::None);
            CHECK(gate::choose_site(K::None, e, *pr).site == gate::Site::None);
        }
    CHECK(gate::choose_site(K::Present, E::Vkd3d, loop).site == gate::Site::None);
    CHECK(gate::choose_site(K::Present, E::Dxvk, loop).site == gate::Site::None);
    CHECK(gate::choose_site(K::Present, E::Other, loop).site == gate::Site::Present);
    CHECK(gate::choose_site(K::Present, E::Unknown, loop).site == gate::Site::Present);
    CHECK(gate::choose_site(K::Present, E::Other, probing).site == gate::Site::None);
    CHECK(std::string(gate::choose_site(K::Present, E::Other, probing).why) == "probing");
    CHECK(std::string(gate::choose_site(K::Present, E::Other, split).why) == "first_submit_thread");
    CHECK(std::string(gate::choose_site(K::Auto, E::Other, loop).why) == "no_frame_end");
    CHECK(std::string(gate::choose_site(K::Present, E::Vkd3d, loop).why) == "vkd3d");
}

TEST_CASE("gate: the token site: auto takes it only when the frame-end detection is confident; the knob when it is found") {
    using K = gate::SiteKnob;
    using E = gate::Engine;
    gate::SiteProbe probe;
    constexpr u64 kPresent = 7, kSync = 9;
    int sem_obj = 0;
    gate::TokenFacts sep;  // vkd3d-proton's shape: a dedicated thread waits with rising values
    sep.found = true;
    sep.sem = &sem_obj;
    sep.candidates = 1;
    sep.sig_tid = kPresent;
    sep.waiter_tid = kSync;
    sep.waits_seq = gate::kTokenMinWaits;
    for (E e : {E::Unknown, E::Vkd3d, E::Other}) {
        CHECK(gate::choose_site(K::Auto, e, probe, sep).site == gate::Site::Token);
        CHECK(std::string(gate::choose_site(K::Auto, e, probe, sep).why) == "token_confident");
        CHECK(gate::choose_site(K::Token, e, probe, sep).site == gate::Site::Token);
        CHECK(gate::choose_site(K::None, e, probe, sep).site == gate::Site::None);
        CHECK(gate::choose_site(K::Present, e, probe, sep).site != gate::Site::Token);  // present never becomes token
    }
    CHECK(gate::choose_site(K::Auto, E::Dxvk, probe, sep).site == gate::Site::None);
    CHECK(gate::choose_site(K::Token, E::Dxvk, probe, sep).site == gate::Site::None);
    // auto refuses each unconfident shape, naming why; the explicit knob needs only a frame end and a waiter
    auto why = [&](K k, const gate::TokenFacts& t) { return std::string(gate::choose_site(k, E::Other, probe, t).why); };
    gate::TokenFacts t = sep;
    t.found = false;
    CHECK(why(K::Auto, t) == "no_frame_end");
    CHECK(why(K::Token, t) == "no_frame_end");
    t = sep;
    t.waiter_tid = 0;
    CHECK(why(K::Auto, t) == "no_waiter");
    CHECK(why(K::Token, t) == "no_waiter");
    t = sep;
    t.candidates = 2;
    CHECK(why(K::Auto, t) == "frame_end_ambiguous");
    CHECK(why(K::Token, t) == "token_knob");
    t = sep;
    t.waits_seq = gate::kTokenMinWaits - 1;
    CHECK(why(K::Auto, t) == "token_waits");
    t = sep;
    t.waiter_tid = kPresent;  // the presenting thread waits: a frame loop or a submission thread, not told apart
    CHECK(why(K::Auto, t) == "waiter_presents");
    CHECK(gate::choose_site(K::Token, E::Other, probe, t).site == gate::Site::Token);
    // the 3-argument form is the one with no detection
    CHECK(gate::choose_site(K::Auto, E::Other, probe).site == gate::Site::None);
}

TEST_CASE("gate: the token wait is the frame-end semaphore, alone, from its waiter, with a rising value") {
    int a = 0, b = 0;
    gate::TokenFacts t;
    t.found = true;
    t.sem = &a;
    t.waiter_tid = 9;
    CHECK(gate::is_token_wait(t, 1, &a, 9, 5, 4));
    CHECK(!gate::is_token_wait(t, 2, &a, 9, 5, 4));  // several semaphores: not the token
    CHECK(!gate::is_token_wait(t, 1, &b, 9, 5, 4));  // another semaphore
    CHECK(!gate::is_token_wait(t, 1, &a, 8, 5, 4));  // another thread (a drain, a counter poll elsewhere)
    CHECK(!gate::is_token_wait(t, 1, &a, 9, 4, 4));  // not above the last token: a drain waiting for an older value
    CHECK(!gate::is_token_wait(t, 1, &a, 0, 5, 4));
    t.found = false;
    CHECK(!gate::is_token_wait(t, 1, &a, 9, 5, 4));
}

TEST_CASE("gate: the token-to-frame map learns the lead as a mode over 8 tokens") {
    gate::TokenMap m;
    u64 f = 0;
    int64_t l = 0;
    // a frame loop with depth 3 waits at the top of frame k for value k - 2: the next present call is v + 2
    for (u64 k = 3; k < 3 + gate::TokenMap::kSamples; ++k) {
        CHECK(!m.next_frame(k - 2, &f));  // warm-up
        m.on_token(k - 2);
        m.on_call(k);
    }
    REQUIRE(m.next_frame(100, &f));
    CHECK(f == 102);
    REQUIRE(m.lead(&l));
    CHECK(l == 2);
    // a present call without a token closes nothing; one outlier does not move the mode
    m.on_call(50);
    m.on_token(20);
    m.on_call(30);
    REQUIRE(m.lead(&l));
    CHECK(l == 2);
    // a lasting change wins once it is the majority
    for (int i = 0; i < 5; ++i) {
        m.on_token(40 + 2 * static_cast<u64>(i));
        m.on_call(41 + 2 * static_cast<u64>(i));
    }
    REQUIRE(m.lead(&l));
    CHECK(l == 1);
    // a lead that would give a negative frame is refused; reset warms up again
    gate::TokenMap neg;
    for (int i = 0; i < 8; ++i) {
        neg.on_token(10);
        neg.on_call(5);
    }
    CHECK(!neg.next_frame(2, &f));
    CHECK(neg.next_frame(10, &f));
    CHECK(f == 5);
    m.reset();
    CHECK(!m.next_frame(100, &f));
}

TEST_CASE("gate: AFR_GATE appends the token fields") {
    gate::GateStats st;
    char buf[4352];
    gate::format_gate_line(buf, sizeof buf, st, gate::Mode::Ultra, "token", "periodic", 0, "token_knob");
    std::string line(buf);
    CHECK(line.find(" site_why=token_knob token_waits=0 token_held=0 token_warmup=0 token_L=- fend=none fend_cand=0 fend_waiter=none fend_waits=0") != std::string::npos);
    gate::TokenLine tk;
    tk.waits = 40;
    tk.held = 30;
    tk.warmup = 8;
    tk.have_lead = true;
    tk.lead = 2;
    tk.facts.found = true;
    tk.facts.candidates = 1;
    tk.facts.sig_tid = tk.facts.waiter_tid = 7;
    tk.facts.waits_seq = 39;
    gate::format_gate_line(buf, sizeof buf, st, gate::Mode::Ultra, "token", "periodic", 0, "token_knob", &tk);
    line = buf;
    CHECK(line.find(" token_waits=40 token_held=30 token_warmup=8 token_L=2 fend=found fend_cand=1 fend_waiter=same fend_waits=39") != std::string::npos);
    CHECK(line.size() < 4352);
}

TEST_CASE("gate: the sleep is sliced, never passes start_at, and opens when the epoch moves") {
    const u64 s = 2 * kMs;
    CHECK(gate::sleep_until_slice(100 * kMs, 107 * kMs, s, 5, 5) == 102 * kMs);
    CHECK(gate::sleep_until_slice(106 * kMs, 107 * kMs, s, 5, 5) == 107 * kMs);
    CHECK(gate::sleep_until_slice(107 * kMs, 107 * kMs, s, 5, 5) == 0);
    CHECK(gate::sleep_until_slice(108 * kMs, 107 * kMs, s, 5, 5) == 0);
    CHECK(gate::sleep_until_slice(100 * kMs, 107 * kMs, s, 5, 6) == 0);  // device lost, swapchain gone, wait-idle
    CHECK(gate::sleep_until_slice(100 * kMs, 107 * kMs, 0, 5, 5) == 107 * kMs);
    // a full sleep in slices: every wake within (now, start_at], ends exactly at start_at
    u64 now = 0, wakes = 0;
    while (const u64 w = gate::sleep_until_slice(now, 15 * kMs, s, 1, 1)) {
        CHECK(w > now);
        CHECK(w <= 15 * kMs);
        now = w;
        ++wakes;
    }
    CHECK(now == 15 * kMs);
    CHECK(wakes == 8);
}

TEST_CASE("gate: off, AFR off, pattern and warm-up never delay") {
    // mode off: the trace is exactly the ungated one, decisions still counted
    {
        afrsim::Cfg c = gpu_bound();
        afrsim::NoGate none;
        afrsim::GatePolicy off(gate::Mode::Off);
        const auto a = afrsim::Sim(c).run(none);
        const auto b = afrsim::Sim(c).run(off);
        for (size_t n = 0; n < a.f.size(); ++n) REQUIRE(a.f[n].start == b.f[n].start);
        CHECK(off.violations == 0);
        CHECK(off.g.stats().gated.load() == 0);
        CHECK(off.g.stats().by_why[static_cast<size_t>(gate::Why::Off)].load() == c.frames - 1);
    }
    // a non-alternating pattern
    {
        afrsim::GatePolicy p(gate::Mode::Ultra, {}, false);
        afrsim::Sim(gpu_bound()).run(p);
        CHECK(p.g.stats().gated.load() == 0);
        CHECK(count(p.whys, gate::Why::Pattern) == p.whys.size());
    }
    // warm-up: the first warmup_frames decisions, whatever the trace
    {
        afrsim::GatePolicy p(gate::Mode::Ultra);
        afrsim::Sim(gpu_bound()).run(p);
        const gate::Params d;
        for (size_t i = 0; i + 1 < d.warmup_frames; ++i) CHECK(p.whys[i] == gate::Why::Warmup);
        CHECK(p.g.stats().gated.load() > 1000);
        CHECK(p.violations == 0);
    }
    // set_off mid-run: no delay from then on, for good, and a hard reset does not bring it back
    {
        struct OffAt : afrsim::GatePolicy {
            using GatePolicy::GatePolicy;
            u64 n = 0;
            u64 decide(u64 now, u64 f, uint8_t o) override {
                if (++n == 300) g.set_off();
                if (n == 400) g.reset(gate::Reset::Hard);
                return GatePolicy::decide(now, f, o);
            }
        } p(gate::Mode::Ultra);
        afrsim::Sim(gpu_bound()).run(p);
        CHECK(count(p.whys, gate::Why::Gated, 0) > 200);
        CHECK(count(p.whys, gate::Why::AfrOff, 299) == p.whys.size() - 299);
        CHECK(p.g.mode() == gate::Mode::Off);
    }
}

TEST_CASE("gate: hard reset warms up again, soft reset keeps the estimators") {
    gate::Gate g(gate::Mode::Ultra, true);
    afrsim::Cfg c = gpu_bound();
    c.frames = 200;
    struct Fwd : afrsim::Policy {
        gate::Gate& g;
        explicit Fwd(gate::Gate& gg) : g(gg) {}
        void on_call(u64 f, uint8_t o, u64 k, u64 t) override { g.on_call(f, o, k, t); }
        void on_done(u64 f, uint8_t o, u64 t, bool e) override { g.on_done(f, o, t, e); }
        void on_release(u64 f, u64 r, u64 t) override { g.on_release(f, r, t); }
        void on_start(u64 f, u64 t) override { g.on_start(f, t); }
        u64 decide(u64 now, u64 f, uint8_t o) override { return g.decide(now, f, o).start_at; }
    } fwd(g);
    afrsim::Sim(c).run(fwd);
    REQUIRE(g.stats().gated.load() > 100);
    const u64 I = g.interval();
    CHECK(I > 9 * kMs);
    CHECK(I < 11 * kMs);
    g.reset(gate::Reset::Soft);
    CHECK(g.interval() == I);
    CHECK(g.stats().resets_soft.load() == 1);
    g.reset(gate::Reset::Hard);
    CHECK(g.interval() == 0);
    CHECK(g.decide(1'000 * kMs, 1, 1).why == gate::Why::Warmup);
    CHECK(g.stats().resets_hard.load() == 1);
}

TEST_CASE("gate: bounds hold on random traces (delay only, <= I, <= cap)") {
    uint64_t seed = 7;
    auto rnd = [&](u64 lo, u64 hi) {
        seed = seed * 6364136223846793005ull + 1442695040888963407ull;
        return lo + (seed >> 33) % (hi - lo + 1);
    };
    u64 total_gated = 0;
    for (int run = 0; run < 40; ++run) {
        afrsim::Cfg c;
        c.app = rnd(0, 1) ? afrsim::Cfg::App::Vkd3d : afrsim::Cfg::App::Loop;
        c.latency = static_cast<uint32_t>(rnd(2, 4));
        c.svc[0] = rnd(2, 60) * kMs;
        c.svc[1] = rnd(2, 60) * kMs;
        c.x = rnd(0, 3) * kMs;
        c.ck = rnd(0, 5) * kMs;
        c.c = c.ck + rnd(0, 40) * kMs;
        c.svc_jitter_pm = static_cast<uint32_t>(rnd(0, 300));
        c.cpu_jitter_pm = static_cast<uint32_t>(rnd(0, 300));
        c.frames = 500;
        c.seed = static_cast<u64>(run) + 1;
        if (rnd(0, 3) == 0) {
            c.stall_frame = static_cast<int64_t>(rnd(50, 400));
            c.stall_ns = rnd(100, 500) * kMs;
        }
        gate::Params p;
        p.cap_ns = rnd(5, 30) * kMs;
        for (auto m : {gate::Mode::Low, gate::Mode::Ultra}) {
            afrsim::GatePolicy g(m, p);
            const auto r = afrsim::Sim(c).run(g);
            CHECK(g.violations == 0);
            for (size_t n = 1; n < r.f.size(); ++n) CHECK(r.f[n].delay <= p.cap_ns);
            total_gated += g.g.stats().gated.load();
        }
    }
    CHECK(total_gated > 500);  // the property was exercised (many of the random traces are CPU-bound)
}

TEST_CASE("gate: a GPU-bound vkd3d-shaped game gets younger frames at the same frame rate") {
    const afrsim::Cfg c = gpu_bound();
    afrsim::NoGate none;
    afrsim::GatePolicy low(gate::Mode::Low), ultra(gate::Mode::Ultra);
    const auto r0 = afrsim::Sim(c).run(none);
    const auto rl = afrsim::Sim(c).run(low);
    const auto ru = afrsim::Sim(c).run(ultra);
    // age at release from the (modelled) input sample
    CHECK(rl.age_p50 * 100 < r0.age_p50 * 95);
    CHECK(ru.age_p50 * 100 < r0.age_p50 * 80);
    CHECK(ru.age_p99 < r0.age_p99);
    // frame rate: the mean release interval grows by less than 0.5 %
    CHECK(rl.period_avg * 1000 <= r0.period_avg * 1005);
    CHECK(ru.period_avg * 1000 <= r0.period_avg * 1005);
    // the spacing term evens the game's frame starts against the releases (animation error)
    CHECK(ru.anim_err_avg * 2 < r0.anim_err_avg);
    CHECK(low.violations == 0);
    CHECK(ultra.violations == 0);
    const auto& st = ultra.g.stats();
    CHECK(st.starved.load() == 0);
    // the estimate of what was saved is of the right size (the truth is the age difference)
    REQUIRE(st.observed_gated.load() > 0);
    const u64 saved_avg = st.saved_ns.load() / st.observed_gated.load();
    const u64 truth = r0.age_avg - ru.age_avg;
    CHECK(saved_avg * 2 > truth);
    CHECK(saved_avg < truth * 2);
}

TEST_CASE("gate: the same holds for a game that presents from its frame loop (three frames in flight)") {
    afrsim::Cfg c = gpu_bound();
    c.app = afrsim::Cfg::App::Loop;
    c.latency = 3;
    afrsim::NoGate none;
    afrsim::GatePolicy ultra(gate::Mode::Ultra);
    const auto r0 = afrsim::Sim(c).run(none);
    const auto ru = afrsim::Sim(c).run(ultra);
    CHECK(ru.age_p50 * 100 < r0.age_p50 * 85);
    CHECK(ru.period_avg * 1000 <= r0.period_avg * 1005);
    CHECK(ultra.violations == 0);
}

TEST_CASE("gate: a game that already starts just in time is left alone (no_queue)") {
    // two frames in flight: the game waits for its previous frame on the same card before starting
    afrsim::Cfg c = gpu_bound();
    c.app = afrsim::Cfg::App::Loop;
    c.latency = 2;
    afrsim::NoGate none;
    afrsim::GatePolicy ultra(gate::Mode::Ultra);
    const auto r0 = afrsim::Sim(c).run(none);
    const auto ru = afrsim::Sim(c).run(ultra);
    CHECK(ultra.g.stats().gated.load() == 0);
    CHECK(count(ultra.whys, gate::Why::NoQueue, 100) == ultra.whys.size() - 100);
    for (size_t n = 0; n < r0.f.size(); ++n) REQUIRE(r0.f[n].start == ru.f[n].start);
}

TEST_CASE("gate: off while CPU-bound, and across a change of scene") {
    // CPU-bound throughout: never a delay, the trace is the ungated one
    {
        afrsim::Cfg c = gpu_bound();
        c.c = 30 * kMs;
        c.ck = 5 * kMs;
        afrsim::NoGate none;
        afrsim::GatePolicy ultra(gate::Mode::Ultra);
        const auto r0 = afrsim::Sim(c).run(none);
        const auto ru = afrsim::Sim(c).run(ultra);
        CHECK(ultra.g.stats().gated.load() == 0);
        CHECK(count(ultra.whys, gate::Why::NoQueue, 100) == ultra.whys.size() - 100);
        CHECK(ru.period_avg == r0.period_avg);
        CHECK(ultra.g.stats().g_no_queue.load() == 1);
    }
    // GPU-bound, then CPU-bound from frame 600: the gate stops within 40 decisions and costs no frame rate there
    {
        afrsim::Cfg c = gpu_bound();
        c.cpu_from = 600;
        c.c2 = 30 * kMs;
        c.ck2 = 5 * kMs;
        afrsim::GatePolicy ultra(gate::Mode::Ultra);
        afrsim::Sim(c).run(ultra);
        CHECK(count(ultra.whys, gate::Why::Gated, 300) > 250);
        CHECK(count(ultra.whys, gate::Why::Gated, 640) == 0);
        CHECK(ultra.violations == 0);
    }
    // CPU-bound, then GPU-bound from frame 600: it starts again within 60 decisions
    {
        afrsim::Cfg c = gpu_bound();
        c.c = 30 * kMs;
        c.ck = 5 * kMs;
        c.cpu_from = 600;
        c.c2 = 4 * kMs;
        c.ck2 = 1 * kMs;
        afrsim::GatePolicy ultra(gate::Mode::Ultra);
        afrsim::Sim(c).run(ultra);
        CHECK(count(ultra.whys, gate::Why::Gated, 0) < 600);
        size_t first = 0;
        for (size_t i = 599; i < ultra.whys.size(); ++i)
            if (ultra.whys[i] == gate::Why::Gated) {
                first = i;
                break;
            }
        CHECK(first > 0);
        CHECK(first < 660);
        CHECK(count(ultra.whys, gate::Why::Gated, 700) > 400);
    }
}

TEST_CASE("gate: a late frame pauses it, and the estimates survive the stall") {
    afrsim::Cfg c = gpu_bound();
    c.stall_frame = 501;  // a B frame
    c.stall_ns = 300 * kMs;
    afrsim::GatePolicy ultra(gate::Mode::Ultra);
    const auto r = afrsim::Sim(c).run(ultra);
    const auto& st = ultra.g.stats();
    CHECK(st.late.load() >= 1);
    CHECK(count(ultra.whys, gate::Why::Late) >= 1);
    CHECK(ultra.violations == 0);
    // the 3x clamp keeps one stall from inflating the interval; gating resumes
    CHECK(ultra.g.interval() < 12 * kMs);
    CHECK(count(ultra.whys, gate::Why::Gated, 600) > 500);
    // no frame after the stall is held more than the cap
    for (size_t n = 500; n < r.f.size(); ++n) CHECK(r.f[n].delay <= gate::Params{}.cap_ns);
}

TEST_CASE("gate: naive gates oscillate or starve a card; this one does neither") {
    // Naive 1 (proportional, gain 1): delay the next start by the last queue seen on that card. The effect of a delay
    // shows up two frames later on the same card, so the delay for one card alternates high / low.
    // Naive 2 (integral): add each observed queue to the delay. It winds up past zero queue and idles the cards.
    // Zero margin: this gate's prediction aimed at zero queue, no adaptation: every bit of jitter idles a card.
    for (uint32_t jitter : {50u, 150u}) {
        CAPTURE(jitter);
        const afrsim::Cfg c = gpu_bound(jitter);
        afrsim::NoGate none;
        afrsim::GatePolicy ultra(gate::Mode::Ultra);
        afrsim::NaiveLastQueue np(c.frames);
        afrsim::NaiveIntegral ni(c.frames);
        gate::Params z;
        z.ultra_q_pm = 0;
        z.min_margin_ns = 0;
        z.idle_tolerance_ns = ~0ull;  // never adapts
        afrsim::GatePolicy zero(gate::Mode::Ultra, z);
        const auto r0 = afrsim::Sim(c).run(none);
        const auto ru = afrsim::Sim(c).run(ultra);
        const auto rp = afrsim::Sim(c).run(np);
        const auto ri = afrsim::Sim(c).run(ni);
        const auto rz = afrsim::Sim(c).run(zero);
        // oscillation: naive 1 swings by most of its mean delay from one frame of a card to the next
        CHECK(osc_pm(np.delays) > 600);
        CHECK(osc_pm(ultra.delays) < 300);
        // starvation: naive 2 idles the cards for more than 3 % of their time, costing frame rate
        CHECK(idle_pm(ri) > idle_pm(r0) + 30);
        CHECK(ri.period_avg * 1000 > r0.period_avg * 1030);
        // zero margin idles them more than this gate does
        CHECK(idle_pm(rz) > idle_pm(ru));
        // this gate: at most 0.6 % more idle and frame interval than no gate
        CHECK(idle_pm(ru) <= idle_pm(r0) + 6);
        CHECK(ru.period_avg * 1000 <= r0.period_avg * 1006);
        CHECK(ru.age_p50 < r0.age_p50);
    }
}

TEST_CASE("gate: uneven cards (B slower) never wait longer than the interval") {
    afrsim::Cfg c = gpu_bound();
    c.svc[0] = 16 * kMs;
    c.svc[1] = 22 * kMs;
    afrsim::NoGate none;
    afrsim::GatePolicy ultra(gate::Mode::Ultra);
    const auto r0 = afrsim::Sim(c).run(none);
    const auto ru = afrsim::Sim(c).run(ultra);
    CHECK(ultra.violations == 0);
    const u64 I = ultra.g.interval();
    CHECK(I > 10 * kMs);
    CHECK(I < 12 * kMs);
    REQUIRE(ultra.delays.size() == ultra.intervals.size());
    for (size_t i = 0; i < ultra.delays.size(); ++i) CHECK(ultra.delays[i] <= ultra.intervals[i]);  // I when decided
    CHECK(count(ultra.whys, gate::Why::Gated) > 400);
    CHECK(ru.age_avg <= r0.age_avg);
    CHECK(ru.age_p99 < r0.age_p99);
    CHECK(ru.period_avg * 1000 <= r0.period_avg * 1005);
}

TEST_CASE("gate: delay the game's own wait absorbed is reported, and kept out of the no-queue estimate") {
    // vkd3d-shaped game whose CPU time (8 ms) is close to the pair's period (10 ms): the game thread's previous present
    // often comes after the token, so part of each delay is spent waiting on the game itself
    afrsim::Cfg c = gpu_bound();
    c.c = 8 * kMs;
    afrsim::NoGate none;
    afrsim::GatePolicy ultra(gate::Mode::Ultra);
    const auto r0 = afrsim::Sim(c).run(none);
    const auto ru = afrsim::Sim(c).run(ultra);
    const auto& st = ultra.g.stats();
    REQUIRE(st.observed_gated.load() > 500);
    CHECK(st.absorbed.load() * 2 > st.gated.load());
    CHECK(st.absorbed_ns.load() / st.absorbed.load() > 3 * kMs);
    // the truth, frame by frame: how much later the game started than it would have at the same token
    u64 eff = 0, raw = 0;
    for (size_t n = 40; n < ru.f.size(); ++n) {
        const auto& f = ru.f[n];
        if (!f.delay) continue;
        eff += std::max(f.b + f.delay, f.a) - std::max(f.b, f.a);
        raw += f.delay;
    }
    // what the gate reports as absorbed is what the model says (within 5 %)
    const u64 absorbed_truth = raw - eff;
    CHECK(st.absorbed_ns.load() * 100 > absorbed_truth * 90);
    CHECK(st.absorbed_ns.load() * 100 < absorbed_truth * 110);
    // saved (from the raw delay) is within 25 % of the true age reduction; the effective delay alone would read
    // under a third of it, because the game's own constraint was itself moved by the gate's earlier delays
    const u64 saved = st.saved_ns.load() / st.observed_gated.load();
    const u64 truth = r0.age_avg - ru.age_avg;
    CHECK(saved * 100 > truth * 75);
    CHECK(saved * 100 < truth * 125);
    CHECK((saved - st.absorbed_ns.load() / st.observed_gated.load()) * 3 < truth);
    // the no-queue estimate uses the effective delay: lower than queue + raw delay
    CHECK(st.g_qn_ns.load() > 0);
    CHECK(st.g_no_queue.load() == 0);
    CHECK(ultra.violations == 0);

    // a frame-loop game at site present: the gated call is the previous present itself, nothing is absorbed
    afrsim::Cfg l = gpu_bound();
    l.app = afrsim::Cfg::App::Loop;
    l.latency = 3;
    afrsim::GatePolicy lu(gate::Mode::Ultra);
    afrsim::Sim(l).run(lu);
    CHECK(lu.g.stats().gated.load() > 1000);
    CHECK(lu.g.stats().absorbed.load() * 100 < lu.g.stats().gated.load());
}

TEST_CASE("gate: at a render thread's present the gate can remove nothing and still report savings") {
    // The reason site `present` is opt-in. A render thread presents and submits everything (SiteProbe passes), while
    // the game thread samples input and is throttled by its own fence, not by the render thread: delaying the render
    // thread's present only delays work whose input is already sampled.
    afrsim::Cfg c = gpu_bound();
    c.app = afrsim::Cfg::App::RenderThread;
    c.rt_ahead = 0;
    afrsim::NoGate none;
    afrsim::GatePolicy ultra(gate::Mode::Ultra);
    const auto r0 = afrsim::Sim(c).run(none);
    const auto ru = afrsim::Sim(c).run(ultra);
    CHECK(ultra.g.stats().gated.load() > 1000);
    CHECK(ru.age_avg + kMs > r0.age_avg);  // less than 1 ms younger
    const auto& st = ultra.g.stats();
    CHECK(st.saved_ns.load() / st.observed_gated.load() > 3 * kMs);  // while the gate believes it saved > 3 ms
    CHECK(ultra.violations == 0);
    // the same engine with its game thread held by the render thread (one frame ahead): back-pressure carries the
    // delay to the input sample, and the frames do get younger in this model
    c.rt_ahead = 1;
    afrsim::NoGate none1;
    afrsim::GatePolicy ultra1(gate::Mode::Ultra);
    const auto s0 = afrsim::Sim(c).run(none1);
    const auto s1 = afrsim::Sim(c).run(ultra1);
    CHECK(s1.age_p50 + 5 * kMs < s0.age_p50);
}

TEST_CASE("gate: the AFR_GATE line") {
    afrsim::GatePolicy ultra(gate::Mode::Ultra);
    afrsim::Sim(gpu_bound()).run(ultra);
    char buf[4352];
    const size_t n = gate::format_gate_line(buf, sizeof buf, ultra.g.stats(), ultra.g.mode(), "present", "periodic", 0);
    const std::string s(buf, n);
    CHECK(n < 2000);
    CHECK(s.rfind("AFR_GATE why=periodic dev=D0 mode=ultra site=present decisions=1199 gated=", 0) == 0);
    for (const char* f : {" w_gated=", " w_off=", " w_afr_off=", " w_pattern=", " w_warmup=", " w_no_queue=", " w_late=",
                          " w_no_slack=", " b_queue=", " b_spacing=", " b_interval=", " b_cap=", " delay_us_p50=",
                          " delay_us_p99=", " delay_us_max=", " delay_us_avg=", " starved=0 ", " late=", " observed=",
                          " observed_gated=", " saved_us_avg=", " idle_us_total=", " cost_pm=", " svc_a_us=", " svc_b_us=",
                          " ck_us=", " I_us=", " q_target_us=", " extra_us=", " qn_us=", " no_queue=0 ", " absorbed=",
                          " absorbed_us_total=", " site_why=-"})
        CHECK_MESSAGE(s.find(f) != std::string::npos, f);
    // a tiny buffer is never overrun
    char small[16];
    CHECK(gate::format_gate_line(small, sizeof small, ultra.g.stats(), ultra.g.mode(), "present", "periodic", 0) == 15);
}

// Not a test: WDB_GATE_EVAL=1 prints the table quoted in docs/stage2b/P8-latency.integration.md. `site` says where the
// gate decides in that scenario: `token` (vkd3d-shaped: the frame-latency token, not buildable yet) or `present` (the
// return of the application's present: the only site the integration can build, and only opt-in).
TEST_CASE("gate: evaluation table (WDB_GATE_EVAL=1)") {
    if (!std::getenv("WDB_GATE_EVAL")) return;
    struct Sc {
        const char* name;
        const char* site;
        afrsim::Cfg c;
        bool naive;
    };
    std::vector<Sc> sc;
    sc.push_back({"vkd3d L3, 20/20 ms, c 4 ms, jitter 5%", "token", gpu_bound(50), true});
    sc.push_back({"vkd3d L3, 20/20 ms, jitter 15%", "token", gpu_bound(150), true});
    {
        auto c = gpu_bound();
        c.svc[0] = c.svc[1] = 8 * kMs;
        c.c = 3 * kMs;
        sc.push_back({"vkd3d L3, 8/8 ms, c 3 ms", "token", c, false});
    }
    {
        auto c = gpu_bound();
        c.svc[0] = c.svc[1] = 50 * kMs;
        c.c = 6 * kMs;
        sc.push_back({"vkd3d L3, 50/50 ms, c 6 ms", "token", c, false});
    }
    {
        auto c = gpu_bound();
        c.svc[0] = 16 * kMs;
        c.svc[1] = 22 * kMs;
        sc.push_back({"vkd3d L3, 16/22 ms (B slower)", "token", c, false});
    }
    {
        auto c = gpu_bound();
        c.c = 8 * kMs;
        sc.push_back({"vkd3d L3, 20/20 ms, c 8 ms", "token", c, false});
    }
    auto loop = [](uint32_t jitter) {
        auto c = gpu_bound(jitter);
        c.app = afrsim::Cfg::App::Loop;
        c.latency = 3;
        return c;
    };
    sc.push_back({"loop, 3 in flight, 20/20 ms", "present", loop(50), true});
    sc.push_back({"loop, 3 in flight, 20/20 ms, jitter 15%", "present", loop(150), false});
    {
        auto c = loop(50);
        c.svc[0] = c.svc[1] = 8 * kMs;
        c.c = 3 * kMs;
        sc.push_back({"loop, 3 in flight, 8/8 ms, c 3 ms", "present", c, false});
    }
    {
        auto c = loop(50);
        c.svc[0] = 16 * kMs;
        c.svc[1] = 22 * kMs;
        sc.push_back({"loop, 3 in flight, 16/22 ms (B slower)", "present", c, false});
    }
    {
        auto c = loop(50);
        c.c = 8 * kMs;
        sc.push_back({"loop, 3 in flight, 20/20 ms, c 8 ms", "present", c, false});
    }
    {
        auto c = gpu_bound();
        c.app = afrsim::Cfg::App::Loop;
        c.latency = 2;
        sc.push_back({"loop, 2 in flight, 20/20 ms", "present", c, false});
    }
    {
        auto c = gpu_bound();
        c.app = afrsim::Cfg::App::RenderThread;
        c.rt_ahead = 1;
        sc.push_back({"render thread, game 1 ahead, 20/20 ms", "present", c, false});
    }
    {
        auto c = gpu_bound();
        c.app = afrsim::Cfg::App::RenderThread;
        c.rt_ahead = 0;
        sc.push_back({"render thread, game on its own fence, 20/20 ms", "present", c, false});
    }
    {
        auto c = gpu_bound();
        c.c = 30 * kMs;
        c.ck = 5 * kMs;
        sc.push_back({"vkd3d L3, CPU-bound (c 30 ms)", "token", c, false});
    }
    std::printf("| scenario | site | policy | age p50 ms | age p99 ms | age avg saved ms (true) | saved_us_avg (gate's estimate) ms | fps | card idle %% | anim err ms | queue at kick (frames) | ahead at call | gated |\n");
    std::printf("|---|---|---|---|---|---|---|---|---|---|---|---|---|\n");
    for (auto& s : sc) {
        u64 base_avg = 0;
        auto row = [&](const char* pol, afrsim::Policy& p, const gate::GateStats* gs) {
            afrsim::Cfg c = s.c;
            const auto r = afrsim::Sim(c).run(p);
            if (!base_avg) base_avg = r.age_avg;
            long long qsum = 0;
            u64 ahead = 0, k = 0;
            for (size_t n = r.warm; n < r.f.size(); ++n) {
                qsum += (static_cast<long long>(r.f[n - 2].done) - static_cast<long long>(r.f[n].kick)) * 1000 /
                        static_cast<long long>(s.c.svc[n % 2]);
                for (size_t m = n > 8 ? n - 8 : 0; m < n; ++m) ahead += r.f[m].release > r.f[n].call;
                ++k;
            }
            const double saved_true = (static_cast<double>(base_avg) - static_cast<double>(r.age_avg)) / 1e6;
            char est[32] = "-";
            if (gs && gs->observed_gated.load())
                std::snprintf(est, sizeof est, "%.1f",
                              static_cast<double>(gs->saved_ns.load() / gs->observed_gated.load()) / 1e6);
            std::printf("| %s | %s | %s | %.1f | %.1f | %.1f | %s | %.1f | %.1f | %.1f | %.2f | %.2f | %llu |\n", s.name,
                        s.site, pol, static_cast<double>(r.age_p50) / 1e6, static_cast<double>(r.age_p99) / 1e6,
                        saved_true, est, r.period_avg ? 1e9 / static_cast<double>(r.period_avg) : 0.0,
                        static_cast<double>(idle_pm(r)) / 10.0, static_cast<double>(r.anim_err_avg) / 1e6,
                        static_cast<double>(qsum) / 1000.0 / static_cast<double>(k),
                        static_cast<double>(ahead) / static_cast<double>(k), static_cast<unsigned long long>(r.gated));
        };
        afrsim::NoGate none;
        afrsim::GatePolicy low(gate::Mode::Low), ultra(gate::Mode::Ultra), held(gate::Mode::Ultra);
        row("off", none, nullptr);
        row("low", low, &low.g.stats());
        row("ultra", ultra, &ultra.g.stats());
        {
            const bool keep = s.c.gate_priority;
            s.c.gate_priority = false;  // the pacer may hold gated frames too (the alternative of note section 6)
            row("ultra, pacer holds", held, &held.g.stats());
            s.c.gate_priority = keep;
        }
        if (s.naive) {
            afrsim::NaiveLastQueue np(s.c.frames);
            afrsim::NaiveIntegral ni(s.c.frames);
            row("naive proportional", np, nullptr);
            row("naive integral", ni, nullptr);
        }
    }
}

// ---- the gate in the pacing lane's model (tests/bench/pace_model.h, merged from on-pace-sim) ----------------------------
// That model has vkd3d-proton's game thread and queue worker, P1's present thread and records, in-order GPU queues, the
// link, the display and the real pacer of afr_pace.h. The gate sits at the frame-latency token (site `token`): the hook
// delays the moment the token for present n is reported, which is when the game may start frame n + L.
#include "../bench/pace_model.h"

namespace {

namespace ps = wdb::pacesim;

struct GateHook : ps::StartHook {
    gate::Gate g;
    std::vector<uint8_t> gated;
    bool exempt_gated;
    GateHook(gate::Mode m, int frames, bool exempt) : g(m, true), gated(static_cast<size_t>(frames) + 8, 0), exempt_gated(exempt) {}
    static u64 U(ps::ns_t t) { return static_cast<u64>(t); }
    void on_call(int n, int o, ps::ns_t k, ps::ns_t t) override { g.on_call(U(n), static_cast<uint8_t>(o), U(k), U(t)); }
    void on_done(int n, int o, ps::ns_t t, bool e) override { g.on_done(U(n), static_cast<uint8_t>(o), U(t), e); }
    void on_release(int n, ps::ns_t r, ps::ns_t t) override { g.on_release(U(n), U(r), U(t)); }
    ps::ns_t token_at(int n, ps::ns_t now) override {
        const auto d = g.decide(U(now), U(n), static_cast<uint8_t>(n & 1));
        gated[static_cast<size_t>(n)] = d.delay_ns > 0;
        g.on_start(U(n), d.start_at);
        return static_cast<ps::ns_t>(d.start_at);
    }
    bool exempt(int n) const override { return exempt_gated && gated[static_cast<size_t>(n)]; }
};

struct PsRes {
    double fps = 0, age_p50 = 0, age_p99 = 0, elig_p50 = 0, ft_p99 = 0, alt = 0;
    u64 gated = 0;
};
PsRes ps_run(const ps::Model& m, gate::Mode mode, bool exempt) {
    ps::RealPolicy pol;
    GateHook hook(mode, m.frames, exempt);
    ps::Sim sim(m, pol, mode == gate::Mode::Off ? nullptr : &hook);
    sim.run();
    const auto& F = sim.frames();
    std::vector<u64> age, elig, ft;
    double alt_num = 0, alt_den = 0, prev_d = -1;
    for (int n = m.warm; n < sim.done_frames(); ++n) {
        const auto& f = F[static_cast<size_t>(n)];
        age.push_back(static_cast<u64>(f.t_release - f.start));
        elig.push_back(static_cast<u64>(f.eligible - f.start));
        if (n > m.warm) {
            const double d = static_cast<double>(F[static_cast<size_t>(n)].t_release - F[static_cast<size_t>(n - 1)].t_release);
            ft.push_back(static_cast<u64>(d));
            if (prev_d >= 0) {
                alt_num += d > prev_d ? d - prev_d : prev_d - d;
                alt_den += d;
            }
            prev_d = d;
        }
    }
    PsRes r;
    const int last = sim.done_frames() - 1;
    r.fps = 1e9 * static_cast<double>(last - m.warm) /
            static_cast<double>(F[static_cast<size_t>(last)].t_release - F[static_cast<size_t>(m.warm)].t_release);
    r.age_p50 = static_cast<double>(afrsim::pct(age, 50)) / 1e6;
    r.age_p99 = static_cast<double>(afrsim::pct(age, 99)) / 1e6;
    r.elig_p50 = static_cast<double>(afrsim::pct(elig, 50)) / 1e6;
    r.ft_p99 = static_cast<double>(afrsim::pct(ft, 99)) / 1e6;
    r.alt = alt_den > 0 ? alt_num / alt_den : 0;
    r.gated = hook.g.stats().gated.load();
    return r;
}
ps::Model ps_gpu_bound(double fps) {  // pace_sim.cpp's gpu_bound(): CPU at 60 % of the pair's period, 1440p RGBA8, 2 passes
    ps::Model m;
    const double T = 2000.0 / fps;
    m.gpu_ms[0] = m.gpu_ms[1] = T;
    m.cpu_ms = 0.6 * T / 2;
    const double mb = 2560.0 * 1440 * 4 / 1e6;
    m.xfer_out_ms = m.xfer_in_ms = mb / (31.5 * 0.8);
    return m;
}
void ps_fixed(ps::Model& m) {  // the pacing study's recommended pipeline: own A present queue, copy-in before the hold
    m.present_queue_own = true;
    m.copyin_first = true;
}

}  // namespace

TEST_CASE("gate: in the pacing lane's model, at the frame-latency token") {
    for (bool fixed : {false, true}) {
        CAPTURE(fixed);
        ps::Model m = ps_gpu_bound(144);
        m.seed = 12;
        if (fixed) ps_fixed(m);
        const PsRes off = ps_run(m, gate::Mode::Off, true);
        const PsRes ultra = ps_run(m, gate::Mode::Ultra, true);       // the pacer does not hold gated frames (the brief)
        const PsRes both = ps_run(m, gate::Mode::Ultra, false);       // the pacer holds them too
        CHECK(ultra.gated > 1000);
        CHECK(ultra.age_p50 < off.age_p50 * 0.95);
        CHECK(ultra.fps > off.fps * 0.995);
        CHECK(both.age_p50 < off.age_p50 * 0.95);
        CHECK(both.fps > off.fps * 0.995);
        CHECK(both.alt < off.alt + 0.02);  // with the pacer holding, alternation stays where the pacer puts it
        // the brief's rule (the pacer never holds a gated frame) costs smoothness: recorded so that adopting it is a
        // decision taken with this number in view (integration note, section 6). The model is floating point and
        // its figures differ a little between compilers: g144 recommended pipeline 0.328 (AppleClang) / 0.293 (GCC 12
        // arm64) against 0.200 off
        CHECK(ultra.alt > off.alt + (fixed ? 0.05 : 0.2));
    }
    // CPU-bound: nothing to remove, nothing done
    ps::Model m = ps_gpu_bound(144);
    m.cpu_ms = 9.0;
    m.seed = 14;
    ps_fixed(m);
    const PsRes off = ps_run(m, gate::Mode::Off, true);
    const PsRes ultra = ps_run(m, gate::Mode::Ultra, true);
    CHECK(ultra.gated < 30);
    CHECK(ultra.fps > off.fps * 0.995);
}

// Not a test: WDB_GATE_EVAL=1 also prints the table of the gate in the pacing lane's model.
TEST_CASE("gate: evaluation table in the pacing lane's model (WDB_GATE_EVAL=1)") {
    if (!std::getenv("WDB_GATE_EVAL")) return;
    struct Sc {
        const char* name;
        ps::Model m;
    };
    std::vector<Sc> sc;
    auto add = [&](const char* n, ps::Model m, uint64_t seed) {
        m.seed = seed;
        sc.push_back({n, m});
    };
    add("g90", ps_gpu_bound(90), 11);
    add("g144", ps_gpu_bound(144), 12);
    {
        auto m = ps_gpu_bound(144);
        m.gpu_ms[1] *= 1.15;
        add("bslow", m, 18);
    }
    {
        auto m = ps_gpu_bound(144);
        m.xfer_out_ms = m.xfer_in_ms = 1.5;
        add("x3", m, 3);
    }
    {
        auto m = ps_gpu_bound(144);
        m.latency = 2;
        add("lat2", m, 37);
    }
    {
        auto m = ps_gpu_bound(144);
        m.cpu_ms = 9.0;
        add("cpu", m, 14);
    }
    {
        auto m = ps_gpu_bound(144);
        m.display = ps::Display::Fifo;
        add("fifo165", m, 32);
    }
    std::printf("\n| scenario | pipeline | gate | pacer holds gated | fps | age p50 ms | age p99 ms | eligible p50 ms | release ft p99 ms | alt idx | gated |\n");
    std::printf("|---|---|---|---|---|---|---|---|---|---|---|\n");
    for (auto& s : sc)
        for (bool fixed : {false, true}) {
            ps::Model m = s.m;
            if (fixed) ps_fixed(m);
            auto row = [&](const char* g, gate::Mode mode, bool exempt) {
                const PsRes r = ps_run(m, mode, exempt);
                std::printf("| %s | %s | %s | %s | %.1f | %.2f | %.2f | %.2f | %.2f | %.3f | %llu |\n", s.name,
                            fixed ? "own queue + copy-in first" : "as specified", g, mode == gate::Mode::Off ? "-" : (exempt ? "no" : "yes"),
                            r.fps, r.age_p50, r.age_p99, r.elig_p50, r.ft_p99, r.alt, static_cast<unsigned long long>(r.gated));
            };
            row("off", gate::Mode::Off, true);
            row("low", gate::Mode::Low, true);
            row("ultra", gate::Mode::Ultra, true);
            row("ultra", gate::Mode::Ultra, false);
        }
}
