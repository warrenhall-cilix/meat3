// The pacing study's pipeline model (tests/bench/pace_model.h): conservation and ordering checks on the model itself,
// so that the study's tables (docs/stage2b/background/pacing-study.md) rest on a model that loses no frame, shows them
// in order and keeps time monotonic. The model is a test tool; nothing here tests the layer.
#include <doctest/doctest.h>

#include <string>
#include <vector>

#include "../bench/pace_model.h"

using namespace wdb::pacesim;

namespace {

Model base(double fps_pair = 144) {
    Model m;
    const double T = 2000.0 / fps_pair;
    m.gpu_ms[0] = m.gpu_ms[1] = T;
    m.cpu_ms = 0.6 * T / 2;
    m.frames = 1200;
    m.warm = 200;
    return m;
}

struct Case {
    std::string name;
    Model m;
};

std::vector<Case> cases() {
    std::vector<Case> v;
    v.push_back({"gfx vrr", base()});
    {
        Model m = base();
        m.present_queue_own = m.copyin_first = m.gate = true;
        v.push_back({"own+first+gate vrr", m});
    }
    {
        Model m = base(90);
        m.display = Display::Fifo;
        m.hz = 60;
        v.push_back({"fifo 60", m});
    }
    {
        Model m = base();
        m.display = Display::Mailbox;
        m.present_queue_own = true;
        v.push_back({"mailbox", m});
    }
    {
        Model m = base();
        m.cpu_ms = 9;
        v.push_back({"cpu-bound", m});
    }
    {
        Model m = base();
        m.latency = 1;
        v.push_back({"latency 1", m});
    }
    {
        Model m = base();
        m.depth = 1;
        m.long_p = 0.05;
        m.cpu_hitch_every = 100;
        m.cpu_hitch_ms = 40;
        v.push_back({"depth 1, long frames, hitches", m});
    }
    {
        Model m = base();
        m.inline_a = false;
        m.transport = Transport::Memcpy;
        m.memcpy_ms = 1.0;
        v.push_back({"every frame a record, memcpy rung", m});
    }
    {
        Model m = base();
        m.afr = false;
        v.push_back({"one card", m});
    }
    return v;
}

// Runs one policy over a model and checks every conservation property the study relies on.
void check_run(const Model& m, Policy& p) {
    Sim s(m, p);
    s.run();
    const auto& fr = s.frames();
    REQUIRE(s.done_frames() == m.frames);  // every frame shown or (mailbox only) dropped: none lost
    CHECK_FALSE(s.order_violation());
    const int images = m.base_images + (m.afr ? m.depth : 0);
    CHECK(s.max_images_held() <= images);
    CHECK(s.max_records() <= m.depth);
    ns_t prev_start = 0, prev_release = 0, prev_flip = 0;
    int dropped = 0;
    for (int n = 0; n < m.frames; ++n) {
        const Frame& f = fr[static_cast<size_t>(n)];
        INFO("frame " << n);
        CHECK(f.owner == (m.afr ? (n & 1) : 0));
        // per frame, time runs forward through the pipeline
        CHECK(f.start >= prev_start);
        CHECK(f.start <= f.game_present);
        CHECK(f.kick >= f.start);
        CHECK(f.boundary >= f.kick);
        CHECK(f.t_release >= f.boundary);
        CHECK(f.eligible >= f.t_release);
        CHECK(f.token > 0);
        if (!f.is_inline) {
            CHECK(f.pt_seen >= f.boundary);
            CHECK(f.t_ready >= f.pt_seen);
            CHECK(f.t_ready >= f.owner_done);  // never ready before the fence
            CHECK(f.t_release >= f.t_ready);   // never released early
        }
        // in-order release and presentation
        CHECK(f.t_release > prev_release);
        prev_release = f.t_release;
        prev_start = f.start;
        if (f.dropped) {
            CHECK(m.display == Display::Mailbox);
            ++dropped;
            continue;
        }
        CHECK(f.flip >= f.eligible);
        CHECK(f.flip > prev_flip);
        if (prev_flip && m.display != Display::Mailbox) {
            const ns_t P = static_cast<ns_t>(1e9 / m.hz);
            CHECK(f.flip - prev_flip >= P - 1);  // one scan-out per refresh at most
        }
        prev_flip = f.flip;
    }
    if (m.display != Display::Mailbox) CHECK(dropped == 0);
}

}  // namespace

TEST_CASE("pace model: no frame lost, presented in order, times monotonic, bounds kept, for every policy") {
    for (const Case& c : cases()) {
        INFO(c.name);
        NonePolicy none;
        check_run(c.m, none);
        ResearchPolicy research;
        check_run(c.m, research);
        RealPolicy real;
        check_run(c.m, real);
        OraclePolicy oracle(ms(7.0));
        check_run(c.m, oracle);
    }
}

TEST_CASE("pace model: FIFO flips land on the vertical blanks") {
    Model m = base(90);
    m.display = Display::Fifo;
    m.hz = 60;
    NonePolicy p;
    Sim s(m, p);
    s.run();
    const ns_t P = static_cast<ns_t>(1e9 / m.hz);
    for (const Frame& f : s.frames()) CHECK((f.flip - kT0) % P == 0);
}

TEST_CASE("pace model: the real pacer's holds stay within its interval, and its re-decisions never move later") {
    // Latency 3 with depth 2 keeps the record queue full while a frame is held, so no push (and no re-decision) happens
    // during a hold; latency 2 without the gate leaves room for one, which exercises spec A3.2.
    for (int lat : {3, 2}) {
        INFO("latency " << lat);
        Model m = base(90);
        m.present_queue_own = m.copyin_first = true;
        m.gate = lat == 3;
        m.latency = lat;
        RealPolicy p;
        Sim s(m, p);
        s.run();
        int metered = 0, redecided = 0;
        for (size_t n = 0; n < s.frames().size(); ++n) {
            const Frame& f = s.frames()[n];
            if (f.is_inline) continue;
            INFO("frame " << n);
            CHECK(f.decisions >= 1);
            CHECK(f.raw_max <= f.t_ready + static_cast<ns_t>(f.interval_ns));
            // the pacer's own answers, before the simulator's clamp: a re-decision never returns a later time
            CHECK(f.raw_max == f.raw_first);
            if (f.decisions > 1) ++redecided;
            if (f.why == pace::Why::Metered && f.t_release > f.t_ready) ++metered;
        }
        CHECK(metered > 100);
        if (lat == 2) CHECK(redecided > 50);  // the property above was exercised, not vacuous
    }
}

TEST_CASE("pace model: deterministic per seed, and every policy sees the same workload") {
    Model m = base();
    NonePolicy a, b;
    Sim s1(m, a), s2(m, b);
    s1.run();
    s2.run();
    RealPolicy r;
    Sim s3(m, r);
    s3.run();
    for (size_t i = 0; i < s1.frames().size(); ++i) {
        CHECK(s1.frames()[i].flip == s2.frames()[i].flip);
        CHECK(s1.frames()[i].gpu == s3.frames()[i].gpu);
        CHECK(s1.frames()[i].cpu == s3.frames()[i].cpu);
    }
}

TEST_CASE("pace model: one card reproduces the textbook figures") {
    // GPU-bound single card at frame latency 3: period T (+ the blit), frame age about 3 T (research 4.1).
    Model m = base();
    m.afr = false;
    m.gpu_ms[0] = 14;
    m.gpu_jitter = 0;
    m.frames = 1500;
    NonePolicy p;
    Sim s(m, p);
    s.run();
    const Result r = summarize(s, p);
    CHECK(r.ft_mean == doctest::Approx(14.1).epsilon(0.01));
    CHECK(r.age_p50 == doctest::Approx(3 * 14.1).epsilon(0.05));
    CHECK(r.alt_idx < 0.01);
}

TEST_CASE("pace model: two cards with an own present queue: pair throughput, and age between T + X and 2 T (research 4.1)") {
    Model m = base(90);
    m.present_queue_own = true;
    m.gpu_jitter = 0;
    m.cpu_jitter = 0;
    NonePolicy p;
    Sim s(m, p);
    s.run();
    const Result r = summarize(s, p);
    const double T = 2000.0 / 90;
    CHECK(r.fps == doctest::Approx(1000.0 / ((T + 0.1 + 0.1 + 0.59) / 2)).epsilon(0.03));
    // a frame cannot be shown before its own render and handover; the phase of the two cards decides where in between
    CHECK(r.age_p50 >= T + 2 * 0.59);
    CHECK(r.age_p50 <= 2 * T);
}

// Pacing study finding: when A is the slower card, B's fence is always signalled by the time the present thread reaches
// it, so B never takes an exact sample, the upper-bound path only ever lowers S_B, samples_[1] stays below warm-up and
// every frame was released as `warmup` for the whole run (docs/stage2b/background/pacing-study.md, defect 1). Fixed in
// wave 2: warm-up also ends on A's samples once B has been observed as often (Pacer::warm).
TEST_CASE("pace model: the real pacer leaves warm-up when A is the slower card") {
    Model m = base();
    m.gpu_ms[0] *= 1.4;
    m.present_queue_own = m.copyin_first = m.gate = true;
    m.frames = 1500;
    RealPolicy p;
    Sim s(m, p);
    s.run();
    const Result r = summarize(s, p);
    CHECK(r.why[static_cast<int>(pace::Why::Warmup)] < 100);
    CHECK(r.alt_idx < 0.3);
}
