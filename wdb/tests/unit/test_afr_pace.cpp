// AFR frame pacer (src/layer/mirror/afr_pace.h): the release rule, its bounds, the estimators and the statistics, on
// synthetic traces. Spec: docs/stage2b/P7-pacer-twin-icd.md A9.1 as corrected by its critique (items 1, 4, 6, 7, 8).
#include <doctest/doctest.h>

#include <cstring>
#include <functional>
#include <string>
#include <vector>

#include "layer/mirror/afr_pace.h"

using namespace wdb::mirror::afr::pace;

namespace {

constexpr uint64_t kMs = 1'000'000;
constexpr uint64_t kUs = 1'000;
constexpr uint64_t kT0 = 1'000'000'000;  // traces start at 1 s: 0 means "unknown" to the pacer

// ---- the trace driver -------------------------------------------------------------------------------------------
// One swapchain, frames alternate A, B, A, ... (frame 0 is A). The application builds frame n from start(n) for
// `cadence` and presents at t_boundary(n) = start(n) + cadence; it cannot start frame n before frame n-L was released
// (its frame-latency limit, which also stands for D2's depth bound), so its boundaries are the blocked ones and c_app is
// measured from them. Its first submit (t_kick) is half way through the frame. Device d starts the frame at
// max(kick, the end of its previous frame) and renders for svc[d]; the frame's fence (B: the copy-out, A: the forward
// submit) is submitted at the present, so it signals at max(render end, t_boundary) (+ X on B for the copy-out).
//
// Present-thread model (D2): an A frame whose present finds no record queued is presented inline at t_boundary
// (on_inline, ready unknown). Every other frame is a record: the present thread looks at it at
// max(t_boundary, previous release). If the fence has not signalled yet it blocks: t_ready is the true completion and the
// sample is good. If it has, t_ready is the time of the look (late by up to the previous hold) and sample_ok is false
// (critique 4: the honest observation; `oracle` gives the pacer the true time instead). next_ready: the following frame
// is already queued and its fence has signalled. A record pushed while the head is held makes the thread re-decide.
struct SimCfg {
    uint64_t svc[2] = {10 * kMs, 10 * kMs};
    uint64_t X = 0;
    uint64_t cadence = 2 * kMs;
    uint32_t L = 3;
    uint64_t jitter = 0;                                       // +- uniform on each service time
    bool oracle = false;                                       // true completion times, always sample_ok
    bool rand_next_ready = false;                              // bounds property: a coin decides next_ready
    std::function<uint64_t(uint64_t)> cadence_of;              // per frame override of `cadence`
    std::function<uint64_t(uint64_t)> extra_svc;               // per frame extra render time (stalls, late frames)
};

struct FrameOut {
    FrameIn in;
    Decision d;                 // final decision (records only)
    Decision first;             // first decision
    bool redecided = false;
    bool next_ready = false;
    bool is_inline = false;
    uint64_t t_release = 0;
    Why why = Why::Off;         // as counted (g_last_why after the release)
    uint64_t true_ready = 0;
};

struct Sim {
    SimCfg c;
    std::vector<uint64_t> start, bound, kick, ready_true, release;
    std::vector<bool> have_app, released;
    uint64_t gpu_free[2] = {0, 0};
    uint64_t lcg = 12345;
    uint64_t gpu_upto = 0;  // frames whose GPU timing is computed

    explicit Sim(SimCfg cfg) : c(std::move(cfg)) {}

    uint64_t rnd() {
        lcg = lcg * 6364136223846793005ull + 1442695040888963407ull;
        return lcg >> 33;
    }
    static uint8_t owner(uint64_t n) { return static_cast<uint8_t>(n & 1); }

    void grow(uint64_t n) {
        if (start.size() > n) return;
        const size_t s = static_cast<size_t>(n + 1);
        start.resize(s, 0); bound.resize(s, 0); kick.resize(s, 0); ready_true.resize(s, 0); release.resize(s, 0);
        have_app.resize(s, false); released.resize(s, false);
    }
    bool computable(uint64_t n) {
        grow(n);
        if (have_app[n]) return true;
        if (n > 0 && !computable(n - 1)) return false;
        if (n >= c.L && !released[n - c.L]) return false;
        uint64_t s = n == 0 ? kT0 : bound[n - 1];
        if (n >= c.L && release[n - c.L] > s) s = release[n - c.L];
        const uint64_t cad = c.cadence_of ? c.cadence_of(n) : c.cadence;
        start[n] = s;
        bound[n] = s + cad;
        kick[n] = s + cad / 2;
        have_app[n] = true;
        // GPU, in frame order per device
        const uint8_t d = owner(n);
        uint64_t svc = c.svc[d];
        if (c.jitter) svc = svc - c.jitter + rnd() % (2 * c.jitter + 1);
        if (c.extra_svc) svc += c.extra_svc(n);
        const uint64_t gs = kick[n] > gpu_free[d] ? kick[n] : gpu_free[d];
        uint64_t done = gs + svc;
        if (done < bound[n]) done = bound[n];
        if (d == 1) done += c.X;
        ready_true[n] = done;
        gpu_free[d] = done;
        return true;
    }

    // Runs frames [0, n). `before(k, pacer)` may act on the pacer before frame k; `after(k, out, pacer)` sees each result.
    std::vector<FrameOut> run(Pacer& p, uint64_t n, const std::function<void(uint64_t, Pacer&)>& before = {},
                              const std::function<void(uint64_t, const FrameOut&, Pacer&)>& after = {}) {
        std::vector<FrameOut> out;
        out.reserve(static_cast<size_t>(n));
        for (uint64_t k = 0; k < n; ++k) {
            if (before) before(k, p);
            REQUIRE(computable(k));
            p.on_boundary(bound[k]);
            FrameOut o;
            o.true_ready = ready_true[k];
            o.in.frame = k;
            o.in.owner = owner(k);
            o.in.t_boundary = bound[k];
            o.in.t_kick = kick[k];
            const uint64_t prev_rel = k ? release[k - 1] : 0;
            const bool queue_empty = k == 0 || prev_rel <= bound[k];
            if (owner(k) == 0 && queue_empty) {
                o.is_inline = true;
                o.in.t_ready = bound[k];
                o.in.ready_known = false;
                o.t_release = bound[k];
                p.on_inline(o.in, o.t_release);
            } else {
                const uint64_t look = bound[k] > prev_rel ? bound[k] : prev_rel;
                uint64_t t_dec;
                if (c.oracle) {
                    o.in.t_ready = ready_true[k];
                    o.in.sample_ok = true;
                    t_dec = ready_true[k] > look ? ready_true[k] : look;
                } else if (ready_true[k] > look) {
                    o.in.t_ready = ready_true[k];
                    o.in.sample_ok = true;
                    t_dec = ready_true[k];
                } else {
                    o.in.t_ready = look;
                    o.in.sample_ok = false;
                    t_dec = look;
                }
                o.in.ready_known = true;
                // The following frame: queued and signalled by now?
                bool next_q = false, nr = false;
                if (computable(k + 1)) {
                    next_q = bound[k + 1] <= t_dec;
                    nr = next_q && ready_true[k + 1] <= t_dec;
                }
                if (c.rand_next_ready) nr = (rnd() & 3) == 0;
                o.next_ready = nr;
                o.first = o.d = p.decide(o.in, nr);
                uint64_t now = t_dec;
                // A record pushed while the head is held: the thread wakes and re-decides.
                if (!c.rand_next_ready && !next_q && o.d.release_at > t_dec && computable(k + 1) && bound[k + 1] < o.d.release_at) {
                    now = bound[k + 1] > t_dec ? bound[k + 1] : t_dec;
                    o.d = p.decide(o.in, ready_true[k + 1] <= now);
                    o.redecided = true;
                }
                o.t_release = o.d.release_at > now ? o.d.release_at : now;
                p.on_release(o.in, o.t_release, o.d.why);
            }
            o.why = static_cast<Why>(p.stats().g_last_why.load());
            release[k] = o.t_release;
            released[k] = true;
            if (after) after(k, o, p);
            out.push_back(o);
        }
        return out;
    }
};

Params forced(bool on = true) {
    Params q;
    q.force_gpu_bound = on;
    return q;
}

uint64_t ld(const std::atomic<uint64_t>& a) { return a.load(); }
uint64_t why_count(const Pacer& p, Why w) { return p.stats().by_why[static_cast<size_t>(w)].load(); }

// Cumulative alternation (alt_pm) from a stats snapshot at `from` to the end, as a per-mille figure.
struct AltSnap {
    uint64_t num = 0, den = 0;
};
AltSnap alt_of(const Pacer& p) { return {ld(p.stats().alt_num_ns), ld(p.stats().alt_den_ns)}; }
uint64_t alt_pm_since(const Pacer& p, AltSnap s) { return per_mille(ld(p.stats().alt_num_ns) - s.num, ld(p.stats().alt_den_ns) - s.den); }

FrameIn frame(uint64_t n, uint8_t owner, uint64_t t_ready, uint64_t t_kick = 0, bool sample_ok = true, uint64_t t_boundary = 0) {
    FrameIn f;
    f.frame = n;
    f.owner = owner;
    f.t_boundary = t_boundary ? t_boundary : t_ready;
    f.t_kick = t_kick;
    f.t_ready = t_ready;
    f.ready_known = true;
    f.sample_ok = sample_ok;
    return f;
}

// Warms a pacer: `n` B frames with an exact service time `svc` (each kicked when the previous finished), released at
// ready; returns the time of the last release.
uint64_t warm_b(Pacer& p, uint64_t svc, uint32_t n, uint64_t& frame_no, uint64_t t = kT0) {
    for (uint32_t i = 0; i < n; ++i) {
        const FrameIn f = frame(frame_no++, 1, t + svc, t, true);
        const Decision d = p.decide(f, false);
        p.on_release(f, d.release_at, d.why);
        t += svc;
    }
    return t;
}

}  // namespace

TEST_CASE("pace: names") {
    CHECK(parse_mode("auto") == Mode::Auto);
    CHECK(parse_mode("off") == Mode::Off);
    CHECK(!parse_mode(""));
    CHECK(!parse_mode("Auto"));
    CHECK(!parse_mode("x"));
    CHECK(std::string(to_string(Mode::Auto)) == "auto");
    CHECK(std::string(to_string(Mode::Off)) == "off");
    const char* want[] = {"metered", "off", "pattern", "warmup", "late", "cpu_bound", "next_ready", "flush", "inline", "display_bound"};
    for (size_t i = 0; i < static_cast<size_t>(Why::kCount); ++i) CHECK(std::string(to_string(static_cast<Why>(i))) == want[i]);
}

TEST_CASE("pace: histogram") {
    IntervalHist h;
    CHECK(h.count() == 0);
    CHECK(h.percentile_ns(50) == 0);
    CHECK(h.percentile_ns(99) == 0);
    for (int i = 0; i < 99; ++i) h.record(1 * kMs + 100 * kUs);  // bucket 4 (1.0 - 1.25 ms)
    h.record(150 * kMs);                                         // overflow bucket
    CHECK(h.count() == 100);
    CHECK(h.max_ns() == 150 * kMs);
    CHECK(h.sum_ns() == 99 * (1 * kMs + 100 * kUs) + 150 * kMs);
    CHECK(h.percentile_ns(50) == 1250 * kUs);   // upper edge of bucket 4
    CHECK(h.percentile_ns(99) == 1250 * kUs);   // rank 99 is still in bucket 4
    CHECK(h.percentile_ns(100) == 150 * kMs);   // overflow: the max
    IntervalHist one;
    one.record(10 * kUs);
    CHECK(one.percentile_ns(50) == 10 * kUs);   // clamped to the max, not the bucket edge (250 us)
    HistSnap s;
    h.snapshot(s, true);
    CHECK(s.n == 100);
    CHECK(s.percentile_ns(50) == 1250 * kUs);
    CHECK(s.max_ns == 150 * kMs);
    CHECK(h.count() == 0);
    CHECK(h.max_ns() == 0);
    CHECK(h.percentile_ns(50) == 0);
    h.record(5 * kMs);
    h.clear();
    CHECK(h.count() == 0);
    CHECK(h.sum_ns() == 0);
    CHECK(per_mille(0, 0) == 0);
    CHECK(per_mille(28, 16) == 1750);
    CHECK(per_mille(UINT64_MAX / 2, UINT64_MAX / 4) == 2000);
}

TEST_CASE("pace: alternation arithmetic, owner split and runts") {
    Pacer p(Mode::Auto, true);
    uint64_t n = 0;
    uint64_t t = warm_b(p, 32 * kMs, 8, n);  // S_B = 32 ms: I = 16 ms
    REQUIRE(p.interval_ns() == 16 * kMs);
    // Intervals 30, 2, 30, 2 ... ms, ending alternately in an A and a B release (inline, ready unknown: no samples). The
    // first one (30 ms after the warm-up's 32 ms) is outside the measured span.
    auto inline_at = [&](uint64_t at, uint8_t owner) {
        FrameIn f = frame(n++, owner, at);
        f.ready_known = false;
        p.on_inline(f, at);
    };
    t += 30 * kMs;
    inline_at(t, 0);
    const AltSnap a0 = alt_of(p);
    const uint64_t runts0 = ld(p.stats().runts);
    const uint64_t fa0 = p.stats().ft_a.count(), fb0 = p.stats().ft_b.count();
    for (int i = 0; i < 20; ++i) {
        t += (i % 2 == 0) ? 2 * kMs : 30 * kMs;
        inline_at(t, static_cast<uint8_t>((i + 1) % 2));
    }
    CHECK(alt_pm_since(p, a0) == 1750);
    CHECK(p.stats().ft_a.count() - fa0 == 10);
    CHECK(p.stats().ft_b.count() - fb0 == 10);
    CHECK(ld(p.stats().runts) - runts0 == 10);  // 4 * 2 ms < 16 ms
    CHECK(p.interval_ns() == 16 * kMs);         // inline frames take no samples
}

TEST_CASE("pace: bunched pairs are spread to I +- 10 %") {
    // The AMD 30/2 pattern: A and B 32 ms each, B ready ~2 ms after A, GPU-bound (the application presents every 2 ms
    // until its latency limit blocks it).
    SimCfg cfg;
    cfg.svc[0] = cfg.svc[1] = 32 * kMs;
    cfg.cadence = 2 * kMs;
    cfg.L = 3;
    Pacer p(Mode::Auto, true);
    Sim sim(cfg);
    AltSnap a20;
    uint64_t held20 = 0;
    std::vector<FrameOut> out = sim.run(p, 200, {}, [&](uint64_t k, const FrameOut&, Pacer& q) {
        if (k == 20) { a20 = alt_of(q); held20 = ld(q.stats().held); }
    });
    // The estimate is the true pair cadence: S = 32 ms, I = 16 ms (the honest observation, critique 4).
    CHECK(p.service_ns(1) >= 31 * kMs);
    CHECK(p.service_ns(1) <= 33 * kMs);
    CHECK(p.interval_ns() >= 15500 * kUs);
    CHECK(p.interval_ns() <= 16500 * kUs);
    // Critique 8: every interval in [0.45, 0.55] x 32 ms (I +- 10 %), with 0.2 ms for the estimate's own error.
    for (size_t k = 21; k < out.size(); ++k) {
        const uint64_t d = out[k].t_release - out[k - 1].t_release;
        CAPTURE(k);
        CAPTURE(d);
        CHECK(d >= 14400 * kUs - 200 * kUs);
        CHECK(d <= 17600 * kUs + 200 * kUs);
    }
    // alpha = 0.95 settles a perfectly bunched pair at 0.475 / 0.525 of the pair: |d - prev_d| / d = 2 (1 - alpha) = 100 pm.
    // (The bound below is alpha 0.9's floor, 200, plus the estimate's error: it holds for either constant.)
    const uint64_t alt = alt_pm_since(p, a20);
    CAPTURE(alt);
    CHECK(alt <= 230);
    CHECK(ld(p.stats().held) > held20);
    for (const FrameOut& o : out)
        if (o.why == Why::Metered) CHECK(o.t_release - o.in.t_ready <= o.d.interval_ns);

    // The same trace without pacing: the 30 / 2 pattern.
    Pacer off(Mode::Off, true);
    Sim sim_off(cfg);
    AltSnap o20;
    sim_off.run(off, 200, {}, [&](uint64_t k, const FrameOut&, Pacer& q) { if (k == 20) o20 = alt_of(q); });
    const uint64_t alt_off = alt_pm_since(off, o20);
    CAPTURE(alt_off);
    CHECK(alt_off > 1500);
    CHECK(ld(off.stats().held) == 0);
}

TEST_CASE("pace: the honest ready time does not inflate the estimate (critique 4)") {
    // Same bunched trace. With a fence already signalled at the first look t_ready is late by the previous hold; taking
    // samples from it (the uncorrected rule) measures the pacer's own output. Here the pacer gets sample_ok as the present
    // thread would set it and must still converge to the true S / 2.
    SimCfg cfg;
    cfg.svc[0] = cfg.svc[1] = 24 * kMs;
    cfg.cadence = 1 * kMs;
    cfg.L = 3;
    cfg.jitter = 1 * kMs;
    Pacer p(Mode::Auto, true);
    Sim sim(cfg);
    uint64_t late_obs = 0;
    sim.run(p, 400, {}, [&](uint64_t, const FrameOut& o, Pacer&) { if (!o.is_inline && !o.in.sample_ok) ++late_obs; });
    CHECK(late_obs > 0);  // the trace does produce late observations
    CHECK(p.samples(1) >= 8);
    const uint64_t I = p.interval_ns();
    CAPTURE(I);
    CHECK(I >= 11 * kMs);
    CHECK(I <= 13 * kMs);

    // The oracle (true completion times) agrees.
    cfg.oracle = true;
    Pacer q(Mode::Auto, true);
    Sim so(cfg);
    so.run(q, 400);
    CHECK(q.interval_ns() >= 11 * kMs);
    CHECK(q.interval_ns() <= 13 * kMs);
}

TEST_CASE("pace: uneven service") {
    SimCfg cfg;
    cfg.svc[0] = 20 * kMs;
    cfg.svc[1] = 20 * kMs;
    cfg.X = 6 * kMs;  // B's handover: S_B = 26 ms
    cfg.cadence = 2 * kMs;
    cfg.L = 3;
    Pacer p(Mode::Auto, true);
    Sim sim(cfg);
    std::vector<FrameOut> out = sim.run(p, 300);
    const uint64_t I = p.interval_ns();
    CAPTURE(I);
    CAPTURE(p.service_ns(0));
    CAPTURE(p.service_ns(1));
    CHECK(I >= 12500 * kUs);
    CHECK(I <= 13500 * kUs);
    for (size_t k = 0; k < out.size(); ++k) {
        if (out[k].is_inline) continue;
        CHECK(out[k].t_release - out[k].in.t_ready <= out[k].d.interval_ns);
    }
    // After warm-up the pair splits no worse than 45 / 55.
    for (size_t k = 40; k + 1 < out.size(); k += 2) {
        const uint64_t d1 = out[k].t_release - out[k - 1].t_release, d2 = out[k + 1].t_release - out[k].t_release;
        CAPTURE(k);
        CHECK(d1 * 1000 >= (d1 + d2) * 440);
        CHECK(d1 * 1000 <= (d1 + d2) * 560);
    }
}

TEST_CASE("pace: warm-up") {
    SimCfg cfg;
    cfg.svc[0] = cfg.svc[1] = 20 * kMs;
    cfg.cadence = 2 * kMs;
    Pacer p(Mode::Auto, true);
    Sim sim(cfg);
    std::vector<FrameOut> out = sim.run(p, 80);
    uint32_t b_seen = 0;
    bool metered_after = false;
    for (const FrameOut& o : out) {
        if (o.in.owner != 1) continue;
        ++b_seen;
        if (b_seen <= 8) {
            CHECK(o.why == Why::Warmup);
            CHECK(o.d.release_at == o.in.t_ready);
        } else if (o.why == Why::Metered) {
            metered_after = true;
        }
    }
    CHECK(metered_after);
    // Before the first sample there is no interval at all.
    Pacer fresh(Mode::Auto, true);
    CHECK(fresh.decide(frame(0, 1, kT0), false).why == Why::Warmup);
    CHECK(fresh.decide(frame(0, 1, kT0), false).interval_ns == 0);
}

TEST_CASE("pace: a late frame") {
    SimCfg cfg;
    cfg.svc[0] = cfg.svc[1] = 20 * kMs;
    cfg.cadence = 2 * kMs;
    const uint64_t late_frame = 61;  // a B frame
    cfg.extra_svc = [&](uint64_t n) { return n == late_frame ? 40 * kMs : 0; };  // 3 x I after the previous release
    Pacer p(Mode::Auto, true);
    Sim sim(cfg);
    std::vector<FrameOut> out = sim.run(p, 120);
    const FrameOut& lf = out[late_frame];
    CAPTURE(lf.in.t_ready - out[late_frame - 1].t_release);
    CHECK(lf.why == Why::Late);
    CHECK(lf.t_release == lf.in.t_ready);
    CHECK(out[late_frame + 1].t_release - out[late_frame + 1].in.t_ready <= out[late_frame + 1].d.interval_ns);
    CHECK(ld(p.stats().late) == 1);
}

TEST_CASE("pace: a cpu-bound stretch") {
    // GPUs 10 ms each (+1 ms handover on B), the application at 40 ms for 100 frames, then asking for 3 ms: throttled by
    // its latency limit to the pair's ~5.5 ms, so c_app (measured from the blocked boundaries) falls to about I.
    SimCfg cfg;
    cfg.svc[0] = cfg.svc[1] = 10 * kMs;
    cfg.X = 1 * kMs;
    cfg.L = 3;
    cfg.cadence_of = [](uint64_t n) { return n < 100 ? 40 * kMs : 3 * kMs; };
    Pacer p(Mode::Auto, true);
    Sim sim(cfg);
    std::vector<FrameOut> out = sim.run(p, 200);
    // No metering and no hold in the first stretch. With every A frame inline (the queue is empty at each A present) a B
    // frame is ready about a whole cadence after the inline release before it, so rule 4 (late) applies before rule 5
    // (cpu_bound); the regime itself shows in gpu_bound() and in c_app.
    for (size_t k = 20; k < 100; ++k) {
        CAPTURE(k);
        CHECK(out[k].why != Why::Metered);
        if (!out[k].is_inline) CHECK(out[k].t_release == out[k].in.t_ready);
    }
    uint64_t sim_k = 0;
    bool gpu_bound_at_99 = true;
    Pacer probe(Mode::Auto, true);
    Sim sim2(cfg);
    sim2.run(probe, 100, {}, [&](uint64_t k, const FrameOut&, Pacer& q) { if (k == 99) { gpu_bound_at_99 = q.gpu_bound(); sim_k = k; } });
    CHECK(sim_k == 99);
    CHECK(!gpu_bound_at_99);
    size_t first_metered = 0;
    for (size_t k = 100; k < out.size(); ++k)
        if (out[k].why == Why::Metered) { first_metered = k; break; }
    CAPTURE(first_metered);
    CHECK(first_metered >= 100);
    CHECK(first_metered < 124);  // within 24 frames of the switch
    CHECK(p.gpu_bound());
}

TEST_CASE("pace: a 500 ms stall") {
    SimCfg cfg;
    cfg.svc[0] = cfg.svc[1] = 20 * kMs;
    cfg.cadence = 2 * kMs;
    const uint64_t stall = 81;  // B
    cfg.extra_svc = [&](uint64_t n) { return n == stall ? 500 * kMs : 0; };
    Pacer p(Mode::Auto, true);
    Sim sim(cfg);
    uint64_t s_before = 0, s_after = 0, I_before = 0;
    std::vector<FrameOut> out = sim.run(p, 160, [&](uint64_t k, Pacer& q) {
        if (k == stall) { s_before = q.service_ns(1); I_before = q.interval_ns(); }
        if (k == stall + 1) s_after = q.service_ns(1);
    });
    CHECK(out[stall].why == Why::Late);
    CAPTURE(s_before);
    CAPTURE(s_after);
    CHECK(s_after * 100 <= s_before * 150);  // 3x clamp, weight 1/4 (ema_shift 2, DECISIONS 24)
    for (const FrameOut& o : out) CHECK(o.d.interval_ns <= 100 * kMs);
    const uint64_t I_end = out[stall + 30].d.interval_ns ? out[stall + 30].d.interval_ns : p.interval_ns();
    CAPTURE(I_before);
    CAPTURE(I_end);
    CHECK(I_end * 100 <= I_before * 110);
    CHECK(I_end * 100 >= I_before * 90);
}

TEST_CASE("pace: next frame already ready") {
    Pacer p(Mode::Auto, true, forced());
    uint64_t n = 0;
    const uint64_t t = warm_b(p, 20 * kMs, 8, n);
    const FrameIn f = frame(n, 0, t + 1 * kMs);
    const Decision d = p.decide(f, true);
    CHECK(d.why == Why::NextReady);
    CHECK(d.release_at == f.t_ready);
    p.on_release(f, d.release_at, d.why);
    CHECK(ld(p.stats().held) == 0);
    CHECK(why_count(p, Why::NextReady) == 1);
}

TEST_CASE("pace: re-decision never moves the release later") {
    Pacer p(Mode::Auto, true, forced());
    uint64_t n = 0;
    const uint64_t t = warm_b(p, 20 * kMs, 8, n);  // I = 10 ms; previous release at t
    const FrameIn f = frame(n, 0, t + 1 * kMs);
    const Decision a = p.decide(f, false);
    CHECK(a.why == Why::Metered);
    CHECK(a.release_at == t + 9500 * kUs);  // prev + 0.95 I (alpha_pm 950, DECISIONS 24)
    const Decision same = p.decide(f, false);
    CHECK(same.release_at == a.release_at);
    CHECK(same.why == Why::Metered);
    const Decision b = p.decide(f, true);
    CHECK(b.release_at <= a.release_at);
    CHECK(b.why == Why::NextReady);
    const Decision c = p.decide(f, false);  // the rule would say metered again: the earlier time stays
    CHECK(c.release_at == b.release_at);
    CHECK(c.why == Why::NextReady);
}

TEST_CASE("pace: flush") {
    Pacer p(Mode::Auto, true, forced());
    uint64_t n = 0;
    const uint64_t t = warm_b(p, 20 * kMs, 8, n);
    const FrameIn f = frame(n, 0, t + 1 * kMs);
    const Decision a = p.decide(f, false);
    REQUIRE(a.release_at > f.t_ready);
    p.flush();
    const Decision b = p.decide(f, false);
    CHECK(b.why == Why::Flush);
    CHECK(b.release_at == f.t_ready);
    p.on_release(f, f.t_ready + 10 * kUs, Why::Flush);
    CHECK(why_count(p, Why::Flush) == 1);
    CHECK(ld(p.stats().held) == 0);
    // No interval spans a soft reset.
    const uint64_t ft = p.stats().ft_all.count();
    p.reset(Reset::Soft);
    const FrameIn g = frame(n + 1, 1, t + 500 * kMs);
    const Decision dg = p.decide(g, false);
    CHECK(dg.why == Why::Warmup);  // no previous release
    p.on_release(g, dg.release_at, dg.why);
    CHECK(p.stats().ft_all.count() == ft);
}

TEST_CASE("pace: a pattern that does not alternate") {
    SimCfg cfg;
    cfg.svc[0] = cfg.svc[1] = 20 * kMs;
    Pacer p(Mode::Auto, false, forced());
    Sim sim(cfg);
    std::vector<FrameOut> out = sim.run(p, 60);
    for (const FrameOut& o : out) {
        if (o.is_inline) { CHECK(o.why == Why::Inline); continue; }
        CHECK(o.why == Why::Pattern);
        CHECK(o.t_release == (o.d.release_at > o.in.t_ready ? o.d.release_at : o.in.t_ready));
        CHECK(o.d.release_at == o.in.t_ready);
    }
    CHECK(ld(p.stats().held) == 0);
}

TEST_CASE("pace: off") {
    SimCfg cfg;
    cfg.svc[0] = cfg.svc[1] = 20 * kMs;
    cfg.cadence = 2 * kMs;
    Pacer off(Mode::Off, true, forced());
    Sim s1(cfg);
    for (const FrameOut& o : s1.run(off, 80)) {
        CHECK(o.why == Why::Off);  // inline frames too (critique 7a)
        if (!o.is_inline) CHECK(o.d.release_at == o.in.t_ready);
    }
    CHECK(ld(off.stats().releases) == 80);
    CHECK(ld(off.stats().held) == 0);
    CHECK(off.stats().ft_all.count() == 79);  // statistics are still collected

    // set_off on an auto pacer mid-trace: a hard reset, then everything off.
    Pacer p(Mode::Auto, true, forced());
    Sim s2(cfg);
    uint64_t metered_before = 0;
    std::vector<FrameOut> out = s2.run(p, 120, [&](uint64_t k, Pacer& q) {
        if (k == 60) {
            metered_before = why_count(q, Why::Metered);
            q.set_off();
            CHECK(q.samples(0) == 0);
            CHECK(q.samples(1) == 0);
            CHECK(q.mode() == Mode::Off);
        }
    });
    CHECK(metered_before > 0);
    CHECK(why_count(p, Why::Metered) == metered_before);
    for (size_t k = 60; k < out.size(); ++k) CHECK(out[k].why == Why::Off);
}

TEST_CASE("pace: set_off while a metered frame is held (critique 7a)") {
    Pacer p(Mode::Auto, true, forced());
    uint64_t n = 0;
    const uint64_t t = warm_b(p, 20 * kMs, 8, n);
    const FrameIn f = frame(n, 0, t + 1 * kMs);
    const Decision d = p.decide(f, false);
    REQUIRE(d.why == Why::Metered);
    const uint64_t held = ld(p.stats().held);
    p.set_off();  // AFR turned off from another thread while the present thread sleeps
    p.on_release(f, d.release_at, d.why);
    CHECK(static_cast<Why>(p.stats().g_last_why.load()) == Why::Off);
    CHECK(ld(p.stats().held) == held);
    CHECK(why_count(p, Why::Metered) == 0);

    // A flush pending when AFR turns off is released as a flush.
    Pacer q(Mode::Auto, true, forced());
    n = 0;
    const uint64_t t2 = warm_b(q, 20 * kMs, 8, n);
    const FrameIn g = frame(n, 0, t2 + 1 * kMs);
    q.decide(g, false);
    q.flush();
    q.set_off();
    CHECK(q.decide(g, false).why == Why::Flush);
    q.on_release(g, g.t_ready, Why::Metered);
    CHECK(why_count(q, Why::Flush) == 1);
}

TEST_CASE("pace: resets") {
    SimCfg cfg;
    cfg.svc[0] = cfg.svc[1] = 20 * kMs;
    cfg.cadence = 2 * kMs;
    Pacer p(Mode::Auto, true, forced());
    Sim sim(cfg);
    uint64_t s_soft = 0, samples_soft = 0;
    std::vector<uint64_t> ft_at;
    std::vector<FrameOut> out = sim.run(p, 160, [&](uint64_t k, Pacer& q) {
        if (k == 60) {
            s_soft = q.service_ns(1);
            samples_soft = q.samples(1);
            q.reset(Reset::Soft);
            CHECK(q.service_ns(1) == s_soft);
            CHECK(q.samples(1) == samples_soft);
            ft_at.push_back(q.stats().ft_all.count());
        }
        if (k == 61) ft_at.push_back(q.stats().ft_all.count());
        if (k == 100) {
            q.reset(Reset::Hard);
            CHECK(q.service_ns(0) == 0);
            CHECK(q.service_ns(1) == 0);
            CHECK(q.samples(0) == 0);
            CHECK(q.samples(1) == 0);
            CHECK(q.c_app_ns() == 0);
        }
    });
    CHECK(out[60].why == Why::Warmup);   // no previous release after the soft reset
    CHECK(ft_at[1] == ft_at[0]);         // no interval spans it
    bool metered_soon = false;
    for (size_t k = 61; k < 70; ++k) metered_soon |= out[k].why == Why::Metered;
    CHECK(metered_soon);                 // samples kept: no new warm-up
    uint32_t b_warm = 0;
    for (size_t k = 100; k < out.size() && b_warm < 8; ++k)
        if (out[k].in.owner == 1) { CHECK(out[k].why == Why::Warmup); ++b_warm; }
    CHECK(b_warm == 8);
    CHECK(ld(p.stats().resets_soft) == 1);
    CHECK(ld(p.stats().resets_hard) == 1);
}

TEST_CASE("pace: inline A frames") {
    // D2's shape where every A frame is presented inline: the application waits for each frame's release before starting
    // the next (L = 1), so no record is ever queued in front of an A present.
    SimCfg cfg;
    cfg.svc[0] = 8 * kMs;
    cfg.svc[1] = 20 * kMs;
    cfg.X = 1 * kMs;
    cfg.cadence = 4 * kMs;
    cfg.L = 1;
    Pacer p(Mode::Auto, true, forced());
    Sim sim(cfg);
    uint64_t checked = 0;
    sim.run(p, 100, {}, [&](uint64_t k, const FrameOut& o, Pacer&) {
        if (o.in.owner == 1 && k > 0) {
            // B frames are metered against the inline A release before them.
            CHECK(sim.release[k - 1] == sim.bound[k - 1]);
            ++checked;
        }
    });
    CHECK(checked == 50);
    CHECK(why_count(p, Why::Inline) == ld(p.stats().releases_a));
    CHECK(p.samples(0) == 0);
    CHECK(p.samples(1) >= 8);
    CHECK(p.interval_ns() == p.service_ns(1) / 2);
    CHECK(ld(p.stats().hold_sum_ns) <= ld(p.stats().releases_b) * p.interval_ns());
}

TEST_CASE("pace: depth-0 B frames (critique 6)") {
    // Without deferral a B frame is presented from the application's thread after the blocking handover wait: on_inline
    // with owner B and a known ready time. It takes service samples, is never held, and counts as a B release.
    Pacer p(Mode::Auto, true);
    uint64_t t = kT0;
    for (uint64_t n = 0; n < 40; ++n) {
        const uint8_t owner = static_cast<uint8_t>(n & 1);
        FrameIn f = frame(n, owner, t + 18 * kMs, t, owner == 1, t + 2 * kMs);
        f.ready_known = owner == 1;
        p.on_boundary(f.t_boundary);
        p.on_inline(f, owner ? f.t_ready + 50 * kUs : f.t_boundary);
        t += 18 * kMs;
    }
    CHECK(ld(p.stats().releases_b) == 20);
    CHECK(ld(p.stats().releases_a) == 20);
    CHECK(why_count(p, Why::Inline) == 40);
    CHECK(p.samples(1) == 20);
    CHECK(p.samples(0) == 0);
    CHECK(p.stats().hold.count() == 0);
}

TEST_CASE("pace: out-of-order release (critique 1)") {
    Pacer p(Mode::Auto, true);
    uint64_t n = 0;
    const uint64_t t = warm_b(p, 20 * kMs, 8, n);  // frames 0..7 released, the last at t
    const AltSnap a0 = alt_of(p);
    const uint64_t ft0 = p.stats().ft_all.count();
    // The inline present of frame 9 (A) reaches the pacer before the present thread's release of frame 8 (B), which
    // happened earlier.
    FrameIn a9 = frame(9, 0, t + 12 * kMs);
    a9.ready_known = false;
    p.on_inline(a9, t + 12 * kMs);
    const FrameIn b8 = frame(8, 1, t + 9 * kMs, t, true);
    p.on_release(b8, t + 10 * kMs, Why::Metered);
    CHECK(ld(p.stats().stale_releases) == 1);
    CHECK(ld(p.stats().releases) == 10);
    CHECK(p.stats().ft_all.count() == ft0 + 1);       // only frame 9's interval
    CHECK(p.stats().ft_all.max_ns() < 100 * kMs);     // nothing wrapped around
    CHECK(p.prev_release_ns() == t + 12 * kMs);       // did not move back
    CHECK(alt_pm_since(p, a0) < 1000);
    // A release time earlier than the previous one, with a newer frame number, is stale too.
    const FrameIn b10 = frame(10, 1, t + 11 * kMs, t, true);
    p.on_release(b10, t + 11 * kMs, Why::Warmup);
    CHECK(ld(p.stats().stale_releases) == 2);
    CHECK(p.prev_release_ns() == t + 12 * kMs);
}

TEST_CASE("pace: bounds hold on random traces") {
    uint64_t lcg = 777;
    auto rnd = [&]() {
        lcg = lcg * 6364136223846793005ull + 1442695040888963407ull;
        return lcg >> 33;
    };
    uint64_t decisions = 0, metered = 0;
    for (int trace = 0; trace < 20; ++trace) {
        SimCfg cfg;
        cfg.svc[0] = (2 + rnd() % 59) * kMs;
        cfg.svc[1] = (2 + rnd() % 59) * kMs;
        cfg.X = (rnd() % 5) * kMs;
        cfg.L = static_cast<uint32_t>(1 + rnd() % 4);
        cfg.jitter = (rnd() % 3) * kMs;
        cfg.rand_next_ready = trace % 2 == 1;
        const uint64_t base_cad = (1 + rnd() % 80) * kMs;
        const uint64_t seed = rnd();
        cfg.cadence_of = [base_cad, seed](uint64_t f) { return base_cad + ((f * 2654435761u + seed) % 7) * kMs / 3; };
        cfg.extra_svc = [seed](uint64_t f) { return ((f * 40503u + seed) % 200) == 0 ? (100 + (seed % 400)) * kMs : 0; };  // ~0.5 % stalls
        Pacer p(Mode::Auto, true, forced(trace % 3 == 0));
        Sim sim(cfg);
        uint64_t last_release = 0;
        sim.run(p, 1000, {}, [&](uint64_t, const FrameOut& o, Pacer&) {
            CHECK(o.t_release >= last_release);  // release times monotone
            last_release = o.t_release;
            if (o.is_inline) return;
            ++decisions;
            metered += o.why == Why::Metered;
            CHECK(o.d.release_at >= o.in.t_ready);
            CHECK(o.d.release_at <= o.in.t_ready + o.d.interval_ns);
            CHECK(o.d.interval_ns <= 100 * kMs);
            CHECK(o.d.release_at <= o.first.release_at);  // re-decisions never later
        });
    }
    CHECK(decisions > 10000);
    CHECK(metered > 0);
}

TEST_CASE("pace: log lines") {
    Pacer p(Mode::Auto, true, forced());
    char buf[4096];
    format_init_line(buf, sizeof buf, 3, p);
    CHECK(std::string(buf) == "AFR_PACE_INIT dev=D3 mode=auto alternating=1 force=1 alpha_pm=950 warmup=8 max_interval_us=100000 policy=release");

    uint64_t n = 0;
    warm_b(p, 20 * kMs, 8, n);
    WindowSnap w;
    p.take_window(w);
    CHECK(w.releases == 8);
    CHECK(w.ft.n == 7);
    WindowSnap w2;
    p.take_window(w2);
    CHECK(w2.releases == 0);  // cleared by the first reader
    CHECK(w2.ft.n == 0);
    const int len = format_pace_line(buf, sizeof buf, "periodic", 0, p.mode(), p.stats(), w);
    REQUIRE(len > 0);
    REQUIRE(static_cast<size_t>(len) < sizeof buf);
    const std::string line(buf);
    // The keys, in this order (fields are only ever appended).
    const char* keys[] = {"why", "dev", "mode", "I_us", "svc_a_us", "svc_b_us", "samples_a", "samples_b", "c_app_us", "gpu_bound", "releases",
                          "releases_a", "releases_b", "held", "late", "runts", "w_metered", "w_off", "w_pattern", "w_warmup", "w_late", "w_cpu_bound",
                          "w_next_ready", "w_flush", "w_inline", "resets_soft", "resets_hard", "hold_us_avg", "hold_us_p50", "hold_us_p99",
                          "hold_us_max", "ft_us_p50", "ft_us_p95", "ft_us_p99", "ft_us_max", "ft_a_us_p50", "ft_a_us_p99", "ft_b_us_p50",
                          "ft_b_us_p99", "alt_pm", "anim_err_us_p50", "anim_err_us_p99", "win_releases", "win_ft_us_p50", "win_ft_us_p99",
                          "win_alt_pm", "win_hold_us_p99", "stale_releases", "w_display_bound", "exact_a", "exact_b", "ub_a", "ub_b",
                          "obs_a", "obs_b", "img_n", "img_ft_us_p50", "img_ft_us_p99", "img_alt_pm", "hr_I_us", "hr_svc_a_us",
                          "hr_svc_b_us", "hr_samples_a", "hr_samples_b", "hr_c_app_us"};
    size_t pos = std::strlen("AFR_PACE");
    for (const char* k : keys) {
        const std::string want = std::string(" ") + k + "=";
        const size_t at = line.find(want, pos);
        CAPTURE(k);
        REQUIRE(at != std::string::npos);
        pos = at + want.size();
    }
    CHECK(line.rfind("AFR_PACE why=periodic dev=D0 mode=auto I_us=10000 svc_a_us=0 svc_b_us=20000 samples_a=0 samples_b=8 ", 0) == 0);
    CHECK(line.find(" releases=8 releases_a=0 releases_b=8 ") != std::string::npos);
    CHECK(line.find(" w_warmup=8 ") != std::string::npos);
    CHECK(line.find(" win_releases=8 win_ft_us_p50=20000 ") != std::string::npos);
    CHECK(line.find(" exact_a=0 exact_b=8 ub_a=0 ub_b=0 obs_a=0 obs_b=8 img_n=0 ") != std::string::npos);
    CHECK(line.find(" hr_I_us=0 hr_svc_a_us=0 hr_svc_b_us=0 hr_samples_a=0 hr_samples_b=0 hr_c_app_us=0") != std::string::npos);
    // A hard reset (the swapchain went) clears the gauges; the hr_* fields keep what the estimator had, and a second hard reset of
    // an empty estimator (AFR off after the swapchain) does not overwrite them.
    p.reset(Reset::Hard);
    p.reset(Reset::Hard);
    WindowSnap w3;
    p.take_window(w3);
    REQUIRE(format_pace_line(buf, sizeof buf, "destroy", 0, p.mode(), p.stats(), w3) > 0);
    const std::string after(buf);
    CHECK(after.find(" I_us=0 svc_a_us=0 svc_b_us=0 samples_a=0 samples_b=0 ") != std::string::npos);
    CHECK(after.find(" hr_I_us=10000 hr_svc_a_us=0 hr_svc_b_us=20000 hr_samples_a=0 hr_samples_b=8 ") != std::string::npos);

    FrameLog l;
    l.frame = 41;
    l.owner = 1;
    l.why = Why::Metered;
    l.interval_ns = 16 * kMs;
    l.t_boundary = kT0;
    l.t_ready = kT0 + 20 * kMs;
    l.ready_known = true;
    l.t_release = kT0 + 23 * kMs;
    l.prev_release = kT0 + 8 * kMs;
    format_frame_line(buf, sizeof buf, l);
    CHECK(std::string(buf) == "AFR_PACE_FRAME frame=41 owner=b why=metered I_us=16000 ready_us=20000 hold_us=3000 interval_us=15000 lat_us=23000");
}

// ---- wave 2: the pacing study's defects D1-D4 (docs/stage2b/background/pacing-study.md section 9) -------------------

TEST_CASE("pace: D1 warm-up ends when A is the slower card") {
    // A 1.4 x B: every B record waits behind the slower A frame ahead of it, so its fence is signalled at the first look
    // and B never yields an exact sample. A's records do (the present thread blocks on them). Before the fix every frame
    // was released `warmup` for the whole run.
    SimCfg cfg;
    cfg.svc[0] = 28 * kMs;
    cfg.svc[1] = 20 * kMs;
    cfg.cadence = 2 * kMs;
    cfg.L = 3;
    Pacer p(Mode::Auto, true, forced());
    Sim sim(cfg);
    std::vector<FrameOut> out = sim.run(p, 200);
    uint64_t b_exact = 0;
    for (const FrameOut& o : out)
        if (o.in.owner == 1 && !o.is_inline && o.in.sample_ok) ++b_exact;
    CHECK(b_exact <= 2);                           // the trace really starves B of exact samples
    CHECK(p.samples(1) < 8);
    CHECK(p.samples(0) >= 8);
    CHECK(p.warm());
    CHECK(why_count(p, Why::Warmup) < 40);
    CHECK(why_count(p, Why::Metered) > 50);
    // The interval follows the slower card: I = S_A / 2.
    CHECK(p.interval_ns() >= 13 * kMs);
    CHECK(p.interval_ns() <= 15 * kMs);
    // D4: the counts say why.
    CHECK(ld(p.stats().exact[0]) >= 8);
    CHECK(ld(p.stats().exact[1]) == b_exact);
    CHECK(ld(p.stats().obs[1]) == ld(p.stats().releases_b));

    // B observed fewer than `warmup` times: still warm-up, whatever A has.
    Pacer q(Mode::Auto, true, forced());
    uint64_t t = kT0;
    for (uint64_t n = 0; n < 16; n += 2) {
        FrameIn a = frame(n, 0, t + 28 * kMs, t, true);
        q.on_release(a, a.t_ready, q.decide(a, false).why);
        t += 28 * kMs;
    }
    CHECK(q.samples(0) == 8);
    CHECK(q.observations(1) == 0);
    CHECK(!q.warm());
    CHECK(q.decide(frame(17, 1, t + 1 * kMs, t, false), false).why == Why::Warmup);
}

TEST_CASE("pace: D1 a polled completion is a service sample") {
    // The present thread saw the record's fence unsignalled at a poll before the head, then signalled: t_done is the
    // completion within a poll period, and the estimator takes it although the head's look found the fence signalled.
    Pacer p(Mode::Auto, true, forced());
    uint64_t t = kT0;
    for (uint64_t n = 1; n < 40; n += 2) {
        FrameIn f = frame(n, 1, t + 30 * kMs, t, false);  // the head saw it late: 30 ms after its kick
        f.t_done = t + 20 * kMs;                           // the poll saw it complete 20 ms after its kick
        f.done_exact = true;
        p.on_release(f, f.t_ready, p.decide(f, false).why);
        t += 30 * kMs;
    }
    CHECK(p.samples(1) == 20);
    CHECK(ld(p.stats().exact[1]) == 20);
    CHECK(p.service_ns(1) == 20 * kMs);
    // The same without done_exact is only an upper bound: no exact sample.
    Pacer q(Mode::Auto, true, forced());
    t = kT0;
    for (uint64_t n = 1; n < 40; n += 2) {
        FrameIn f = frame(n, 1, t + 30 * kMs, t, false);
        f.t_done = t + 20 * kMs;
        q.on_release(f, f.t_ready, q.decide(f, false).why);
        t += 30 * kMs;
    }
    CHECK(ld(q.stats().exact[1]) == 0);
    CHECK(q.samples(1) == 0);
}

TEST_CASE("pace: D3 late only against a known ready time; display_bound") {
    Pacer p(Mode::Auto, true);
    uint64_t n = 0;
    uint64_t t = warm_b(p, 20 * kMs, 8, n);  // I = 10 ms, previous release at t (known ready)
    // A frame ready 3 I after a release with a known ready time: late.
    FrameIn b = frame(n++, 1, t + 30 * kMs, t, true);
    CHECK(p.decide(b, false).why == Why::Late);
    p.on_release(b, b.t_ready, Why::Late);
    t = b.t_ready;
    // An inline A frame (its release is its present call), then a B frame ready 3 I after that call: not late.
    FrameIn a = frame(n++, 0, t + 5 * kMs);
    a.ready_known = false;
    p.on_inline(a, a.t_ready);
    FrameIn b2 = frame(n++, 1, a.t_ready + 30 * kMs, a.t_ready, true);
    b2.app_blocked = true;
    const Decision d2 = p.decide(b2, false);
    CHECK(d2.why != Why::Late);
    // Not GPU-bound (no cadence fed: c_app has no samples) while the application was blocked: display_bound.
    CHECK(d2.why == Why::DisplayBound);
    CHECK(d2.release_at == b2.t_ready);
    p.on_release(b2, b2.t_ready, d2.why);
    CHECK(why_count(p, Why::DisplayBound) == 1);
    // The same without the block: cpu_bound.
    FrameIn a3 = frame(n++, 0, b2.t_ready + 1 * kMs, b2.t_ready, true);
    CHECK(p.decide(a3, false).why == Why::CpuBound);
}

TEST_CASE("pace: D2 intervals at the image-complete time") {
    Pacer p(Mode::Auto, true);
    // A bunched pair on screen: 2 ms / 30 ms, frames 0..20.
    uint64_t t = kT0;
    for (uint64_t f = 0; f <= 20; ++f) {
        p.on_image_done(f, t);
        t += (f % 2 == 0) ? 2 * kMs : 30 * kMs;
    }
    CHECK(ld(p.stats().img_n) == 20);
    // as alt_pm: 19 differences of 28 ms over the 19 intervals after the first (9 x 2 + 10 x 30 ms)
    CHECK(per_mille(ld(p.stats().img_alt_num_ns), ld(p.stats().img_alt_den_ns)) == 19 * 28 * 1000 / 318);
    // A gap in the frames (an inline A frame has no such time) breaks the chain: no interval across it.
    p.on_image_done(22, t + 100 * kMs);
    CHECK(ld(p.stats().img_n) == 20);
    p.on_image_done(23, t + 116 * kMs);
    CHECK(ld(p.stats().img_n) == 21);
    CHECK(p.stats().img_ft.max_ns() < 40 * kMs);
    // Out of order or repeated: ignored.
    p.on_image_done(23, t + 200 * kMs);
    p.on_image_done(5, t + 300 * kMs);
    CHECK(ld(p.stats().img_n) == 21);
    // A reset forgets the chain.
    p.reset(Reset::Soft);
    p.on_image_done(24, t + 132 * kMs);
    CHECK(ld(p.stats().img_n) == 21);
}

// ---- WDB_AFR_PACE_POLICY (pacing study section 12) -----------------------------------------------------------------------
// Serialised queue: B's image k completes only just before A's image k+1 (both behind A's frame k+1 on one queue), so the
// images arrive in pairs: B at 12 ms * j + 11, A at + 0.3 ms. Image policy: B released when ready, A held to B's last image
// plus half of B's image interval (6 ms), never more than that half past its own readiness.
TEST_CASE("pace: image policy evens a paired image cadence") {
    CHECK(parse_policy("release") == Policy::Release);
    CHECK(parse_policy("image") == Policy::Image);
    CHECK_FALSE(parse_policy("Image").has_value());
    CHECK(std::string(to_string(Policy::Image)) == "image");
    CHECK(Params{}.policy == Policy::Release);  // the default is today's behaviour

    Params p;
    p.policy = Policy::Image;
    p.force_gpu_bound = true;
    Pacer pc(Mode::Auto, true, p);
    std::vector<uint64_t> rel;
    for (uint64_t n = 0; n < 60; ++n) {
        const uint8_t o = static_cast<uint8_t>(n & 1);
        const uint64_t pair = (n + 1) / 2;  // B frame 2j-1 and A frame 2j complete together
        const uint64_t t_ready = kT0 + pair * 12 * kMs + 11 * kMs + (o ? 0 : 300 * kUs);
        pc.on_boundary(t_ready - 8 * kMs);
        FrameIn f{n, o, t_ready - 8 * kMs, t_ready - 12 * kMs, t_ready, true, true};
        Decision d = pc.decide(f, n > 20 && !o);  // next_ready set for A: the image policy must still hold
        const uint64_t t_rel = d.release_at > t_ready ? d.release_at : t_ready;
        if (n > 30) {
            if (o) CHECK(d.release_at == t_ready);  // B: never held
            else {
                CHECK(d.why == Why::Metered);
                CHECK(d.release_at == t_ready - 300 * kUs + 6 * kMs);  // B's image + half of 12 ms
            }
        }
        pc.on_release(f, t_rel, d.why);
        rel.push_back(t_rel);
    }
    CHECK(pc.b_image_interval_ns() == 12 * kMs);
    for (size_t n = 32; n < rel.size(); ++n) CHECK(rel[n] - rel[n - 1] == 6 * kMs);
    CHECK(pc.stats().img_held_a.load() > 0);

    // A late B frame: the A frame after it is held at most half the estimate past its own readiness.
    FrameIn b{61, 1, 0, 0, rel.back() + 30 * kMs, true, true};
    pc.on_release(b, b.t_ready, pc.decide(b, false).why);
    FrameIn a{62, 0, 0, 0, b.t_ready + 1 * kMs, true, true};
    const Decision da = pc.decide(a, false);
    CHECK(da.release_at <= a.t_ready + pc.b_image_interval_ns() / 2);
    CHECK(da.release_at >= a.t_ready);

    // A hard reset forgets the estimate: the next A frame is paced by today's rule until B's images are seen again.
    pc.reset(Reset::Hard);
    CHECK(pc.b_image_interval_ns() == 0);

    char buf[4096];
    WindowSnap w;
    pc.take_window(w);
    format_pace_line(buf, sizeof buf, "test", 0, Mode::Auto, pc.stats(), w);
    CHECK(std::strstr(buf, " img_alt_pm=") != nullptr);
    CHECK(std::strstr(buf, " img_held_a=") != nullptr);
    CHECK(std::strstr(buf, " bimg_iv_us=0") != nullptr);
    format_init_line(buf, sizeof buf, 0, pc);
    CHECK(std::strstr(buf, " policy=image") != nullptr);
}

TEST_CASE("pace: release policy ignores B's image times") {
    Params p;
    p.force_gpu_bound = true;
    Pacer pc(Mode::Auto, true, p);
    for (uint64_t n = 0; n < 20; ++n) {
        FrameIn f{n, static_cast<uint8_t>(n & 1), 0, kT0 + n * 6 * kMs, kT0 + n * 6 * kMs + 5 * kMs, true, true};
        const Decision d = pc.decide(f, false);
        pc.on_release(f, d.release_at, d.why);
    }
    CHECK(pc.b_image_interval_ns() == 0);
    CHECK(pc.stats().img_held_a.load() == 0);
}

// docs/AFR.md 19.4 (lane w7-svc): why hr_svc_a read 5.7-8.4 ms on the RX 9070 XT + iGPU pair while A's frames truly took
// 7.0-7.4 ms. The estimator measures the right interval (completion - max(kick, the device's previous completion)); what
// starved it was its input: with the present thread looking at A's record only when B's frame ahead of it was ready, A's
// completion was never "polled unsignalled" (no exact sample) and its upper bound (seen - kick, about 11 ms) is above the
// estimate, so it is ignored by design. S_A then stays at the first exact samples of the run. Exact samples (the present
// thread polling every wait slice, WDB_AFR_PT_POLL=always) let it track A's true service.
TEST_CASE("pacer: A's service estimate starves on late inexact looks and tracks exact samples (AFR.md 19.4)") {
    auto run = [](bool exact_looks) {
        Pacer p(Mode::Auto, true);
        uint64_t t = kT0;
        for (uint64_t f = 0; f < 200; ++f) {
            const bool b = f & 1;
            // pair (A k+1, B k) kicked together; B takes 11.3 ms, A 7.2 ms (the first two A frames 5.8 ms: start-up clocks)
            const uint64_t kick = t + (b ? 0 : 600 * kUs);
            const uint64_t svc = b ? 11300 * kUs : (f < 4 ? 5800 * kUs : 7200 * kUs);
            const uint64_t done = kick + svc;
            FrameIn in{f, static_cast<uint8_t>(b ? 1 : 0), kick + 50 * kUs, kick, done, true, true};
            if (!b) {
                // A's record: looked at when B's previous frame was ready (late), unless the look is exact
                const uint64_t seen = exact_looks || f < 4 ? done : done + 4000 * kUs;  // seen about 4 ms late (the pair's figure)
                in.t_ready = seen;
                in.sample_ok = exact_looks || f < 4;
                in.t_done = in.t_ready;
                in.done_exact = in.sample_ok;
            }
            p.on_boundary(kick + 50 * kUs);
            const Decision d = p.decide(in, false);
            p.on_release(in, d.release_at > in.t_ready ? d.release_at : in.t_ready, d.why);
            if (b) t += 11400 * kUs;
        }
        return p.service_ns(0);
    };
    const uint64_t starved = run(false), fed = run(true);
    CHECK(starved < 6000 * kUs);              // the start-up frames' 5.8 ms, never updated
    CHECK(fed > 7000 * kUs);
    CHECK(fed < 7400 * kUs);                  // A's true 7.2 ms
}
