// Test-only: a small discrete-time model of a game running under AFR with the layer's deferred present (P1), a
// D7-style pacer and a frame-start policy (the gate of afr_gate.h, or a naive one), used by test_afr_gate.cpp and
// test_afr_latency.cpp. It models; it measures nothing real. Integer nanoseconds, a seeded LCG, deterministic.
//
// Per frame N (owner o = N % 2, pattern ab):
//   gated call   vkd3d: the frame-latency token of frame N-L returns (complete(N-L)), the game thread also needs its
//                previous frame's CPU work done (call(N-1)); loop: the application's present N-1 returns (ret(N-1),
//                which waits for D2 headroom), then the game waits for its own fence of frame N-L.
//                start(N) = max(other constraint, gated return + policy delay). Input is sampled at start(N).
//   CPU          kick = start + ck, call = start + c (with jitter)
//   GPU          done(N) = max(max(kick, done(N-2)) + svc, call)  (work streams in from the first submit)
//   complete(N)  max(done(N), done(N-1)): what the application's fences and the vkd3d token see (both devices)
//   present thr. takes N at head = max(call, release(N-1)); sees the owner's fence at obs = max(done, head)
//                (exact when it had to wait); B frames then copy for x on the host; ready = obs (+ x). With poll_ns,
//                the thread also polls queued records' fences every poll_ns (on a fixed grid): the layer's stamp
//                `seen` of a frame completed before its head is the first poll after done (exact when an earlier poll
//                saw it unsignalled); the thread's actions (obs, ready) are unchanged
//   render thr.  App::RenderThread: a game thread samples input at start(N) = max(its previous frame done, the render
//                thread took N-rt_ahead) and works cg; the render thread takes N at max(game done, its present N-1 returned
//                + policy delay), waits for its fence of frame N-L, then submits (ck) and presents (c). The gated call
//                is the render thread's present return, which is NOT where input is sampled. rt_ahead = 0: the game
//                thread waits for its fence of N-L itself and the render thread only for the game thread
//   pacer        release = max(ready, min(release(N-1) + 0.9 I, ready + I)) with the true I, after 16 frames, bypassed
//                for a late frame (ready > release(N-1) + 2 I) and, when gate_priority, for a frame the gate delayed
//   observations reach the policy in time order: on_call at call, on_done at obs, on_release at release, on_start at
//                the gated return; decide runs at the gated call's natural return.
#pragma once

#include "layer/mirror/afr_gate.h"
#include "layer/mirror/afr_latency.h"

#include <algorithm>
#include <cstdint>
#include <vector>

namespace afrsim {

using u64 = uint64_t;
inline constexpr u64 kMs = 1'000'000;

struct Policy {
    virtual ~Policy() = default;
    virtual void on_call(u64, uint8_t, u64, u64) {}
    virtual void on_done(u64, uint8_t, u64, bool) {}
    virtual void on_release(u64, u64, u64) {}
    virtual u64 decide(u64 now, u64, uint8_t) { return now; }
    virtual void on_start(u64, u64) {}
};

struct Cfg {
    enum class App { Vkd3d, Loop, RenderThread } app = App::Vkd3d;
    uint32_t latency = 3;            // vkd3d: frame latency (default 3); loop: frames in flight the game allows
    uint32_t depth = 2;              // D2 records per swapchain (loop app's present blocks beyond it)
    u64 svc[2] = {20 * kMs, 20 * kMs};
    u64 x = 1 * kMs;                 // host copy of a B frame on the present thread
    u64 ck = 1 * kMs, c = 4 * kMs;   // game CPU: start -> first submit, start -> present call
    uint32_t svc_jitter_pm = 0, cpu_jitter_pm = 0;
    uint32_t frames = 600;
    u64 seed = 1;
    bool pace = true;
    bool gate_priority = true;       // a frame the gate delayed is released when ready (integration note, section 5)
    int64_t stall_frame = -1;        // this frame's GPU work takes stall_ns instead
    u64 stall_ns = 0;
    int64_t cpu_from = -1;           // from this frame on, c and ck use c2 / ck2 (a scene change)
    u64 c2 = 0, ck2 = 0;
    u64 poll_ns = 0;                 // the present thread polls queued records' fences (0: only at the head)
    u64 cg = 6 * kMs;                // RenderThread: the game thread's CPU time per frame
    uint32_t rt_ahead = 1;           // RenderThread: frames the game thread may run ahead of the render thread; 0: the
                                     // game thread is throttled by its own fence of frame N-L instead, and the render
                                     // thread waits for nothing but the game thread
};

struct Frame {
    u64 b = 0, a = 0, start = 0, kick = 0, call = 0, ret = 0, gstart = 0, done = 0, head = 0, obs = 0, xs = 0, xe = 0;
    u64 ready = 0, release = 0, pret = 0, delay = 0;
    u64 seen = 0, gend = 0, rtake = 0;
    bool exact = false, seen_exact = false;
    uint8_t owner = 0;
};

struct Result {
    std::vector<Frame> f;
    Cfg::App app = Cfg::App::Vkd3d;
    u64 warm = 0;
    // over [warm, frames): true age (release - start, input sampled at start) and cadence
    u64 age_p50 = 0, age_p99 = 0, age_avg = 0;
    u64 period_avg = 0;                // mean release interval
    u64 idle_ns[2] = {};               // card waited for work (gstart > done of its previous frame)
    u64 busy_ns[2] = {};
    u64 anim_err_avg = 0;              // |start delta - release delta|
    u64 gated = 0;
};

inline u64 pct(std::vector<u64> v, unsigned p) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    size_t i = (v.size() * p + 99) / 100;
    if (i) --i;
    return v[std::min(i, v.size() - 1)];
}

class Sim {
public:
    explicit Sim(const Cfg& c) : c_(c), rng_(c.seed * 6364136223846793005ull + 1442695040888963407ull) {}

    Result run(Policy& pol) {
        Result r;
        r.app = c_.app;
        r.f.resize(c_.frames);
        auto& F = r.f;
        struct Ev {
            u64 t;
            int kind;  // 0 start, 1 call, 2 done, 3 release
            u64 n;
        };
        std::vector<Ev> pend;
        auto flush = [&](u64 now) {
            std::stable_sort(pend.begin(), pend.end(), [](const Ev& x, const Ev& y) { return x.t < y.t; });
            size_t k = 0;
            for (; k < pend.size() && pend[k].t <= now; ++k) {
                const Ev& e = pend[k];
                const Frame& fr = F[e.n];
                if (e.kind == 0) pol.on_start(e.n, fr.b + fr.delay);
                else if (e.kind == 1) pol.on_call(e.n, fr.owner, fr.kick, fr.call);
                else if (e.kind == 2) pol.on_done(e.n, fr.owner, fr.obs, fr.exact);
                else pol.on_release(e.n, fr.ready, fr.release);
            }
            pend.erase(pend.begin(), pend.begin() + static_cast<long>(k));
        };
        const u64 I = std::max(c_.svc[0], c_.svc[1]) / 2;
        auto complete = [&](int64_t m) -> u64 {
            if (m < 0) return 0;
            const u64 d = F[static_cast<size_t>(m)].done;
            return m >= 1 ? std::max(d, F[static_cast<size_t>(m - 1)].done) : d;
        };
        for (uint32_t n = 0; n < c_.frames; ++n) {
            Frame& fr = F[n];
            fr.owner = static_cast<uint8_t>(n % 2);
            const int64_t N = n;
            if (c_.app == Cfg::App::Vkd3d) {
                fr.b = complete(N - static_cast<int64_t>(c_.latency));
                fr.a = n ? F[n - 1].call : 0;
            } else {  // Loop, RenderThread: the gated call is the present return of the thread that presents
                fr.b = n ? F[n - 1].ret : 0;
                fr.a = complete(N - static_cast<int64_t>(c_.latency));
            }
            if (n) {
                flush(fr.b);
                const u64 at = pol.decide(fr.b, n, fr.owner);
                fr.delay = at > fr.b ? at - fr.b : 0;
                if (fr.delay) ++r.gated;
            }
            pend.push_back({fr.b + fr.delay, 0, n});
            u64 cpu0;  // where the CPU work that leads to the first submit and the present call begins
            if (c_.app == Cfg::App::RenderThread) {
                const u64 thr = c_.rt_ahead ? (n >= c_.rt_ahead ? F[n - c_.rt_ahead].rtake : 0) : fr.a;
                fr.start = n ? std::max(F[n - 1].gend, thr) : 0;
                fr.gend = fr.start + jit(c_.cg, c_.cpu_jitter_pm);
                fr.rtake = std::max(fr.gend, fr.b + fr.delay);
                cpu0 = c_.rt_ahead ? std::max(fr.rtake, fr.a) : fr.rtake;
            } else {
                fr.start = std::max(fr.a, fr.b + fr.delay);
                cpu0 = fr.start;
            }
            const bool scene2 = c_.cpu_from >= 0 && N >= c_.cpu_from;
            const u64 ck = jit(scene2 ? c_.ck2 : c_.ck, c_.cpu_jitter_pm);
            const u64 c = std::max(ck, jit(scene2 ? c_.c2 : c_.c, c_.cpu_jitter_pm));
            fr.kick = cpu0 + ck;
            fr.call = cpu0 + c;
            fr.ret = std::max(fr.call, n >= c_.depth ? F[n - c_.depth].release : 0);
            const u64 prev_done = n >= 2 ? F[n - 2].done : 0;
            fr.gstart = std::max(fr.kick, prev_done);
            if (n >= 2) {
                if (fr.kick > prev_done) r.idle_ns[fr.owner] += (n >= 40 ? fr.kick - prev_done : 0);
            }
            const u64 svc = N == c_.stall_frame ? c_.stall_ns : jit(c_.svc[fr.owner], c_.svc_jitter_pm);
            if (n >= 40) r.busy_ns[fr.owner] += svc;
            fr.done = std::max(fr.gstart + svc, fr.call + 200'000);  // the GPU finishes a little after the last submit
            const u64 prev_rel = n ? F[n - 1].release : 0;
            fr.head = std::max(fr.call, prev_rel);
            fr.obs = std::max(fr.done, fr.head);
            fr.exact = fr.done > fr.head;
            fr.seen = fr.obs;
            fr.seen_exact = fr.exact;
            if (c_.poll_ns && fr.done < fr.head) {
                const u64 P = c_.poll_ns, g = (fr.done + P - 1) / P * P;  // first poll at or after done
                fr.seen = std::min(g, fr.head);
                fr.seen_exact = g >= P && g - P >= fr.call;  // the poll before saw the record unsignalled
            }
            if (fr.owner == 1) {
                fr.xs = fr.obs;
                fr.xe = fr.obs + c_.x;
                fr.ready = fr.xe;
            } else {
                fr.ready = fr.obs;
            }
            u64 rel = fr.ready;
            const bool late = n && fr.ready > prev_rel + 2 * I;
            if (c_.pace && n >= 16 && !late && !(c_.gate_priority && fr.delay)) {
                const u64 target = prev_rel + I * 9 / 10;
                rel = std::max(fr.ready, std::min(target, fr.ready + I));
            }
            fr.release = std::max(rel, prev_rel);
            fr.pret = fr.release + 100'000;
            pend.push_back({fr.call, 1, n});
            pend.push_back({fr.obs, 2, n});
            pend.push_back({fr.release, 3, n});
        }
        flush(~0ull);
        // truth over the steady window
        r.warm = std::min<u64>(40, c_.frames);
        std::vector<u64> ages;
        u64 sum = 0, aerr = 0, an = 0;
        for (u64 n = r.warm; n < c_.frames; ++n) {
            const u64 age = F[n].release - F[n].start;
            ages.push_back(age);
            sum += age;
            if (n > r.warm) {
                const int64_t ds = static_cast<int64_t>(F[n].start - F[n - 1].start);
                const int64_t dr = static_cast<int64_t>(F[n].release - F[n - 1].release);
                aerr += static_cast<u64>(ds > dr ? ds - dr : dr - ds);
                ++an;
            }
        }
        if (!ages.empty()) {
            r.age_p50 = pct(ages, 50);
            r.age_p99 = pct(ages, 99);
            r.age_avg = sum / ages.size();
        }
        if (c_.frames > r.warm + 1) r.period_avg = (F[c_.frames - 1].release - F[r.warm].release) / (c_.frames - 1 - r.warm);
        r.anim_err_avg = an ? aerr / an : 0;
        return r;
    }

    // The layer's view of frame n, as the present thread would hand it to lat::Accounting.
    static wdb::mirror::afr::lat::FrameTimes times(const Result& r, size_t n) {
        const Frame& f = r.f[n];
        wdb::mirror::afr::lat::FrameTimes t;
        t.frame = n;
        t.owner = f.owner;
        t.t_start = r.app == Cfg::App::RenderThread ? 0 : f.b + f.delay;  // not a frame start there
        t.t_kick = f.kick;
        t.t_call = f.call;
        t.t_gpu_done = f.seen;
        t.gpu_done_exact = f.seen_exact;
        t.t_head = f.head;
        t.t_xfer_start = f.xs;
        t.t_xfer_done = f.xe;
        t.t_release = f.release;
        t.t_present_ret = f.pret;
        t.gate_ns = f.delay;
        return t;
    }

private:
    u64 next() {
        rng_ = rng_ * 6364136223846793005ull + 1442695040888963407ull;
        return rng_ >> 33;
    }
    // v +- jitter_pm per mille, uniform
    u64 jit(u64 v, uint32_t jitter_pm) {
        if (!jitter_pm || !v) return v;
        const u64 span = v * jitter_pm / 1000;
        const u64 r = next() % (2 * span + 1);
        return v - span + r;
    }

    Cfg c_;
    u64 rng_;
};

// ---- policies -------------------------------------------------------------------------------------------------------
struct NoGate : Policy {};

// The gate of afr_gate.h, with the bound checks every decision must pass.
struct GatePolicy : Policy {
    wdb::mirror::afr::gate::Gate g;
    u64 violations = 0, decisions = 0;
    std::vector<wdb::mirror::afr::gate::Why> whys;
    std::vector<u64> delays, intervals;
    explicit GatePolicy(wdb::mirror::afr::gate::Mode m, wdb::mirror::afr::gate::Params p = {}, bool alternating = true)
        : g(m, alternating, p), p_(p) {}
    void on_call(u64 f, uint8_t o, u64 k, u64 c) override { g.on_call(f, o, k, c); }
    void on_done(u64 f, uint8_t o, u64 t, bool e) override { g.on_done(f, o, t, e); }
    void on_release(u64 f, u64 r, u64 t) override { g.on_release(f, r, t); }
    void on_start(u64 f, u64 t) override { g.on_start(f, t); }
    u64 decide(u64 now, u64 f, uint8_t o) override {
        const auto d = g.decide(now, f, o);
        ++decisions;
        const u64 lim = std::min(d.interval_ns, p_.cap_ns);
        if (d.start_at < now || d.start_at - now != d.delay_ns || d.delay_ns > lim) ++violations;
        if (d.why != wdb::mirror::afr::gate::Why::Gated && d.delay_ns != 0) ++violations;
        whys.push_back(d.why);
        delays.push_back(d.delay_ns);
        intervals.push_back(d.interval_ns);
        return d.start_at;
    }

private:
    wdb::mirror::afr::gate::Params p_;
};

// Naive gate 1: delay the next start by the last queue observed on the next frame's card (gain 1, no state).
struct NaiveLastQueue : Policy {
    std::vector<u64> kick, done;
    int64_t last_q[2] = {};
    bool fresh[2] = {};
    u64 cap = ~0ull;
    std::vector<u64> delays;
    explicit NaiveLastQueue(size_t frames, u64 cap_ns = ~0ull) : kick(frames + 2, 0), done(frames + 2, 0), cap(cap_ns) {}
    void observe(u64 f) {
        if (f >= 2 && kick[f] && done[f - 2])
        {
            last_q[f % 2] = static_cast<int64_t>(done[f - 2]) - static_cast<int64_t>(kick[f]);
            fresh[f % 2] = true;
        }
    }
    void on_call(u64 f, uint8_t, u64 k, u64) override {
        kick[f] = k;
        observe(f);
    }
    void on_done(u64 f, uint8_t, u64 t, bool) override {
        done[f] = t;
        observe(f + 2);
    }
    u64 decide(u64 now, u64, uint8_t o) override {
        u64 d = last_q[o] > 0 ? static_cast<u64>(last_q[o]) : 0;
        if (d > cap) d = cap;
        delays.push_back(d);
        return now + d;
    }
};

// Naive gate 2: integrate the observed queue (delay += last queue seen on that card), no model of the two-frame lag.
struct NaiveIntegral : NaiveLastQueue {
    int64_t acc[2] = {};
    using NaiveLastQueue::NaiveLastQueue;
    u64 decide(u64 now, u64, uint8_t o) override {
        if (fresh[o]) acc[o] += last_q[o];
        fresh[o] = false;
        if (acc[o] < 0) acc[o] = 0;
        if (static_cast<u64>(acc[o]) > cap) acc[o] = static_cast<int64_t>(cap);
        const u64 d = static_cast<u64>(acc[o]);
        delays.push_back(d);
        return now + d;
    }
};

}  // namespace afrsim
