// pace_serial: the serialised-queue case of the pacing study (docs/stage2b/background/pacing-study.md, section 12).
// One in-order queue on A carries A's frames AND every copy-in of a B frame; two real cards render in parallel (service
// T_a, T_b, 5 % jitter); pattern ab; layer depth 2. Measured at the ON-SCREEN side: an image is on screen at
// max(release, image complete) and in order (IMMEDIATE, no vblank). Plain C++20, no Vulkan; not layer code.
//
// Policies (section 12.2):
//   a     today's: the present thread in order; B: wait B's fence + host step, pacer hold, copy-in, present (ruling 23)
//   b     copy-in submitted as soon as B's frame is handed over (independent of the present thread); B presented when its
//         copy-in completes; A held to the midpoint between the previous B image and its projection one LAST interval on
//   c     what the layer can build (WDB_AFR_PACE_POLICY=image): the present thread in order, B's copy-in submitted before
//         the hold and waited for; the pacer's ready time is image completion for both owners; hold = prev_release + I
//   d     b's early copy-in plus a forwarding gate: A's first submit of frame k+1 is held until B's frame k copy-in is
//         submitted, at most W ms; the pacer as c (on image completion)
//   f     what the layer builds (WDB_AFR_PACE_POLICY=image): c's order (in-order present thread, B's copy-in before the
//         hold, waited for), B released at image completion, A held to B's last image + half an EMA (1/4) of B's image
//         interval, never more than that half past A's own readiness
//   e     d, but the gate only when B's frame k is expected within W (from the B estimate), else no wait at all
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <vector>

namespace {

struct Cfg {
    double Ta = 12, Tb = 12, Tc = 0.6, X = 0.6, C = 2;  // ms: A, B service; copy-in on A; host step; game CPU per frame
    double jit = 0.05;
    int late_every = 0;    // every Nth B frame takes late_ms extra
    double late_ms = 0;
    double W = 4;          // gate bound (d, e)
    int n = 3000;
    unsigned seed = 1;
};

struct Out {
    std::vector<double> scr, start, sub;  // on-screen, CPU start, first submit (kick)
    std::vector<double> rel;
};

struct Queue {  // in-order GPU queue
    double end = 0;
    double run(double t_sub, double dur) {
        end = std::max(end, t_sub) + dur;
        return end;
    }
};

double pct(std::vector<double> v, double p) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    size_t i = static_cast<size_t>(std::ceil(p / 100.0 * static_cast<double>(v.size())));
    if (i == 0) i = 1;
    return v[std::min(i, v.size()) - 1];
}

// The interval estimate as the layer's pacer forms it, simplified: EMA (1/4) of each card's observed service, I = max/2.
struct Est {
    double S[2] = {0, 0};
    int n[2] = {0, 0};
    void add(int d, double s) {
        if (n[d]++ == 0) S[d] = s;
        else S[d] += (s - S[d]) / 4;
    }
    double I() const { return std::max(S[0], S[1]) / 2; }
};

Out simulate(const Cfg& c, char polc) {
    // An upper-case policy letter: the same policy at layer depth 3 (the game may run one more frame ahead of the holds).
    const int depth = (polc >= 'A' && polc <= 'Z') ? 3 : 2;
    const char pol = static_cast<char>(polc | 0x20);
    std::mt19937 rng(c.seed);
    std::normal_distribution<double> nd(0, 1);
    const int N = c.n;
    std::vector<double> svc(N);
    for (int k = 0; k < N; ++k) {  // every policy sees the same drawn workload
        const double T = k % 2 ? c.Tb : c.Ta;
        svc[k] = std::max(0.2 * T, T * (1 + c.jit * nd(rng)));
        if (k % 2 && c.late_every && (k / 2) % c.late_every == c.late_every - 1) svc[k] += c.late_ms;
    }
    Out o;
    o.scr.assign(N, 0); o.start.assign(N, 0); o.sub.assign(N, 0); o.rel.assign(N, 0);
    std::vector<double> img(N, 0), kick(N, 0);
    Queue qa, qb;
    Est est;
    double cpu = 0, pt_free = 0, prev_rel = -1, scr_prev = 0;
    double last_ready[2] = {0, 0};
    double b_img_iv = 0;  // f: EMA of B's image intervals
    int b_img_n = 0;
    auto game = [&](int k) {  // depth 2: frame k starts once frame k-2 is released
        double t0 = cpu;
        if (k >= depth) t0 = std::max(t0, o.rel[k - depth]);
        o.start[k] = t0;
        kick[k] = t0 + 0.25 * c.C;
        cpu = t0 + c.C;
    };
    auto sample = [&](int d, int k, double ready) {  // the layer's service sample: ready - max(kick, previous ready)
        const double st = std::max(kick[k], last_ready[d]);
        if (ready > st) est.add(d, ready - st);
        last_ready[d] = ready;
    };
    // The pacer: hold to prev_release + I, never more than I past the time the present thread had the frame ready.
    auto pace = [&](double t_have) {
        const double I = est.n[1] >= 8 ? est.I() : 0;
        double r = t_have;
        if (prev_rel >= 0 && I > 0) r = std::max(r, std::min(prev_rel + I, t_have + I));
        return r;
    };
    auto release = [&](int k, double t_rel, double t_img) {
        o.rel[k] = t_rel;
        prev_rel = t_rel;
        pt_free = t_rel;
        o.scr[k] = std::max({t_rel, t_img, scr_prev});
        scr_prev = o.scr[k];
    };
    // frame 0 (A) alone
    game(0);
    o.sub[0] = kick[0];
    img[0] = qa.run(kick[0], svc[0]);
    sample(0, 0, img[0]);
    release(0, img[0], img[0]);
    for (int k = 1; k < N; k += 2) {
        const int a = k + 1;  // the A frame after B's frame k
        // B frame k
        game(k);
        o.sub[k] = kick[k];
        const double b_done = qb.run(kick[k], svc[k]);
        const double handed = b_done + c.X;
        const double t_have_b = std::max(handed, pt_free);  // the present thread reaches the record and B is handed over
        // The copy-in's submit time and, for today's order, the B release.
        double t_cin = 0, rel_b = 0;
        if (pol == 'a') {
            rel_b = pace(t_have_b);
            t_cin = rel_b;
        } else if (pol == 'c' || pol == 'f') {
            t_cin = t_have_b;
        } else {
            t_cin = handed;
        }
        // A frame k+1
        double a_fwd = 0;
        if (a < N) {
            game(a);
            a_fwd = kick[a];
            if (pol == 'd' || (pol == 'e' && b_done - svc[k] + est.S[1] + c.X <= kick[a] + c.W && est.n[1] >= 8))
                a_fwd = std::max(kick[a], std::min(t_cin, kick[a] + c.W));
            o.sub[a] = a_fwd;
        }
        // A's in-order queue: the copy-in and A's frame by submit time.
        double a_done = 0;
        if (a < N && a_fwd < t_cin) {
            a_done = qa.run(a_fwd, svc[a]);
            img[k] = qa.run(t_cin, c.Tc);
        } else {
            img[k] = qa.run(t_cin, c.Tc);
            if (a < N) a_done = qa.run(a_fwd, svc[a]);
        }
        // B's release
        if (pol == 'a') {
            sample(1, k, handed);
            release(k, rel_b, img[k]);
        } else if (pol == 'b' || pol == 'f') {
            sample(1, k, img[k]);
            release(k, std::max(img[k], pt_free), img[k]);
        } else {  // c, d, e: the pacer on image completion
            const double have = std::max(img[k], pt_free);
            sample(1, k, img[k]);
            release(k, pace(have), img[k]);
        }
        if (a >= N) break;
        img[a] = a_done;
        const double t_have_a = std::max(a_done, pt_free);
        sample(0, a, a_done);
        double rel_a;
        if (pol == 'b') {
            // the midpoint between B's image k and its projection one last B interval on
            const double iv = k >= 3 ? img[k] - img[k - 2] : 0;
            rel_a = std::max(t_have_a, img[k] + iv / 2);
        } else if (pol == 'f') {
            // the layer's form: an EMA (1/4) of B's image intervals; A held to half of it past B's last image, at most one
            // estimate past the time it was ready
            if (k >= 3) {
                const double iv = img[k] - img[k - 2];
                b_img_iv = b_img_n++ ? b_img_iv + (iv - b_img_iv) / 4 : iv;
            }
            const double target = img[k] + b_img_iv / 2;
            rel_a = std::max(t_have_a, std::min(target, t_have_a + b_img_iv / 2));
        } else {
            rel_a = pace(t_have_a);
        }
        release(a, rel_a, a_done);
    }
    return o;
}

struct Row {
    double p50, p99, alt, age_a, age_b, fps;
};

Row measure(const Out& o, int skip) {
    std::vector<double> d;
    double num = 0, den = 0, prev = -1, sa = 0, sb = 0;
    int na = 0, nb = 0;
    for (size_t k = skip + 1; k < o.scr.size(); ++k) {
        const double x = o.scr[k] - o.scr[k - 1];
        d.push_back(x);
        if (prev >= 0) { num += std::fabs(x - prev); den += x; }
        prev = x;
        const double age = o.scr[k] - o.start[k];
        if (k % 2) { sb += age; ++nb; } else { sa += age; ++na; }
    }
    Row r;
    r.p50 = pct(d, 50); r.p99 = pct(d, 99);
    r.alt = den > 0 ? 1000 * num / den : 0;
    r.age_a = na ? sa / na : 0; r.age_b = nb ? sb / nb : 0;
    r.fps = 1000.0 * static_cast<double>(o.scr.size() - 1 - static_cast<size_t>(skip)) / (o.scr.back() - o.scr[skip]);
    return r;
}

struct Scn { const char* name; Cfg c; };

std::vector<Scn> scenarios() {
    std::vector<Scn> v;
    Cfg base;  // two equal cards, GPU-bound at 12 ms each: about 6 ms per frame
    v.push_back({"equal", base});
    Cfg s = base; s.Tb = 10; v.push_back({"bfast10", s});
    s = base; s.Tb = 14; v.push_back({"bslow14", s});
    s = base; s.Ta = 8; s.Tb = 16; v.push_back({"a8b16", s});
    s = base; s.late_every = 10; s.late_ms = 8; v.push_back({"blate8", s});
    s = base; s.C = 9; v.push_back({"cpu9", s});
    s = base; s.C = 6.5; v.push_back({"cpu6.5", s});
    s = base; s.X = 2.5; s.Tc = 1.2; v.push_back({"x2.5", s});
    return v;
}

}  // namespace

int main(int argc, char** argv) {
    const char* pols = argc > 1 ? argv[1] : "abcdfABCF";
    std::printf("| scenario | policy | scr p50 | scr p99 | img alt pm | age A | age B | +age A | +age B | fps | fps vs a |\n");
    std::printf("|---|---|---|---|---|---|---|---|---|---|---|\n");
    for (const Scn& s : scenarios()) {
        Row base{};
        for (const char* p = pols; *p; ++p) {
            Row r{};
            const int seeds = 3;
            for (int sd = 1; sd <= seeds; ++sd) {
                Cfg c = s.c;
                c.seed = sd;
                Row x = measure(simulate(c, *p), 100);
                r.p50 += x.p50 / seeds; r.p99 += x.p99 / seeds; r.alt += x.alt / seeds;
                r.age_a += x.age_a / seeds; r.age_b += x.age_b / seeds; r.fps += x.fps / seeds;
            }
            if (*p == pols[0]) base = r;
            std::printf("| %s | %c%s | %.2f | %.2f | %.0f | %.2f | %.2f | %+.2f | %+.2f | %.1f | %+.1f%% |\n", s.name, *p | 0x20, (*p >= 'A' && *p <= 'Z') ? " d3" : "", r.p50, r.p99, r.alt, r.age_a,
                        r.age_b, r.age_a - base.age_a, r.age_b - base.age_b, r.fps, base.fps > 0 ? 100 * (r.fps / base.fps - 1) : 0);
        }
    }
    return 0;
}
