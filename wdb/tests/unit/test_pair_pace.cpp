// Pair mode round 16 (M16-PACE.md): the pacer and the release learner (src/layer/pair/pair_pace.h) on synthetic traces.
#include <doctest/doctest.h>

#include <algorithm>
#include <cstdint>
#include <vector>

#include "layer/pair/pair_pace.h"

using namespace wdb::pair::pace;

namespace {

constexpr uint64_t us(double x) { return static_cast<uint64_t>(x * 1000.0); }
constexpr uint64_t ms(double x) { return static_cast<uint64_t>(x * 1000000.0); }

// One simulated hook point. Open loop: event k's arrival is given; the presenting thread cannot take event k before it has handed on
// event k-1 (arrival = max(given, previous forward)). Cards alternate A, B, A, ... unless `cards` says otherwise.
struct Sim {
    Pacer p;
    std::vector<uint64_t> arr, fwd;
    std::vector<uint8_t> card;
    std::vector<Decision> dec;
    explicit Sim(const Config& c) : p(c) {}
    void event(uint64_t given, uint8_t c, bool stats_ok = true, bool pace_ok = true) {
        const uint64_t a = fwd.empty() ? given : (given > fwd.back() ? given : fwd.back());
        const Decision d = p.arrive(a, c, stats_ok, pace_ok);
        const uint64_t f = d.hold ? d.until : a;
        p.forwarded(f);
        arr.push_back(a);
        fwd.push_back(f);
        card.push_back(c);
        dec.push_back(d);
    }
    // forwarded intervals over [from, to): those ending at a card-A / card-B event
    void fwd_iv(size_t from, size_t to, std::vector<uint64_t>& a, std::vector<uint64_t>& b) const {
        for (size_t i = from < 1 ? 1 : from; i < to; ++i) (card[i] == 2 ? b : a).push_back(fwd[i] - fwd[i - 1]);
    }
};

uint8_t ab(size_t k) { return k % 2 ? 2 : 1; }

// The game's l-lkf-ts-2 shape (MINFPS.md 3.2): short 3.80 ms ending at card A, long 9.12 ms ending at card B (REVIEW-P16 3.2).
std::vector<uint64_t> zigzag(size_t n, uint64_t t0 = ms(1000)) {
    std::vector<uint64_t> t;
    uint64_t x = t0;
    for (size_t k = 0; k < n; ++k) {
        t.push_back(x);
        x += (k % 2 == 0) ? ms(9.12) : ms(3.80);  // event 0 is A; A->B long (ends at B), B->A short (ends at A)
    }
    return t;
}

Config cfg(uint32_t pct, bool gov = false) {
    Config c;
    c.pct = pct;
    c.gov = gov;
    return c;
}

}  // namespace

TEST_CASE("round 16 pacing: the histogram's mean and 95th percentile") {
    Hist h;
    h.clear();
    CHECK(h.pct_ns(950) == 0);
    for (int i = 0; i < 95; ++i) h.add(ms(3.8));
    for (int i = 0; i < 5; ++i) h.add(ms(9.12));
    CHECK(h.n == 100);
    CHECK(h.mean_ns() == (95 * ms(3.8) + 5 * ms(9.12)) / 100);
    CHECK(h.pct_ns(950) == ms(3.9));   // the 95th sample is still a short one (bucket 3.8-3.9 ms)
    CHECK(h.pct_ns(960) == ms(9.2));   // the 96th is long
    h.add(ms(80));                     // overflow
    CHECK(h.pct_ns(1000) == Hist::kBuckets * Hist::kWidth);
}

TEST_CASE("round 16 pacing: even input is left untouched") {
    for (uint32_t pct : {0u, 50u, 100u}) {
        CAPTURE(pct);
        Sim s(cfg(pct, true));
        uint64_t t = ms(1000);
        uint32_t jit = 12345;
        for (size_t k = 0; k < 3000; ++k) {
            jit = jit * 1103515245u + 12345u;
            const int64_t j = static_cast<int64_t>((jit >> 8) % 401) - 200;  // +-200 us jitter (+-2.6 %)
            s.event(static_cast<uint64_t>(static_cast<int64_t>(t) + j), ab(k));
            t += us(7700);
        }
        CHECK(s.p.stats().sleeps == 0);
        CHECK(s.p.stats().gov_down == 0);
        for (size_t k = 0; k < s.arr.size(); ++k) CHECK(s.fwd[k] == s.arr[k]);
        if (pct) {
            CHECK(s.p.stats().small + s.p.stats().late > 2500);  // judged, and nothing held
            CHECK(s.p.period_ns() > ms(15.3));
            CHECK(s.p.period_ns() < ms(15.5));
        } else {
            CHECK(s.p.stats().off == 3000);
        }
    }
}

TEST_CASE("round 16 pacing: a 3.8 / 9.12 ms alternation converges to even forwarded intervals; the two-frame period does not grow") {
    const auto t = zigzag(3000);
    Sim s(cfg(100, true));
    for (size_t k = 0; k < t.size(); ++k) s.event(t[k], ab(k));
    const Stats& st = s.p.stats();
    // every hold on the early card (A), none on B
    size_t holds_a = 0, holds_b = 0;
    for (size_t k = 0; k < s.dec.size(); ++k)
        if (s.dec[k].hold) (s.card[k] == 1 ? holds_a : holds_b)++;
    CHECK(holds_a > 1400);  // of 1500 card-A events: all but the warm-up and the probes
    CHECK(holds_b == 0);
    CHECK(st.capped == 0);  // 2.66 ms < min(P/2 = 6.46, 6.0)
    // converged: after the warm-up the paced forwarded intervals are 6.46 ms within 0.1 ms
    std::vector<uint64_t> a, b;
    s.fwd_iv(100, s.fwd.size(), a, b);
    size_t even = 0, total = a.size() + b.size();
    for (uint64_t x : a) even += (x > us(6360) && x < us(6560));
    for (uint64_t x : b) even += (x > us(6360) && x < us(6560));
    // only the governor's unpaced probe windows keep the old shape: under 3 % of intervals
    CHECK(even * 1000 > total * 970);
    // the two-frame period: forwarded = arrival = 12.92 ms (open loop: the hold never delays the next arrival)
    CHECK(s.p.period_ns() > ms(12.85));
    CHECK(s.p.period_ns() < ms(12.99));
    for (size_t k = 2; k < s.arr.size(); ++k) CHECK(s.arr[k] == t[k]);
    // per-card statistics: arrival intervals ending at A short, at B long; forwarded mean even
    CHECK(st.iv.arr[0].mean_ns() > ms(3.75));
    CHECK(st.iv.arr[0].mean_ns() < ms(3.85));
    CHECK(st.iv.arr[1].mean_ns() > ms(9.07));
    CHECK(st.iv.arr[1].mean_ns() < ms(9.17));
    CHECK(st.iv.fwd[0].pct_ns(950) <= ms(6.6));
    CHECK(st.iv.fwd[1].pct_ns(950) <= ms(6.6));
    CHECK(st.sleep_ns > 1400 * us(2600));
    CHECK(st.gov_checks >= 2);
    CHECK(st.gov_down == 0);  // open loop: holding costs no rate
    CHECK(s.p.pct_now() == 100);
}

TEST_CASE("round 16 pacing: pct 50 moves half way") {
    const auto t = zigzag(2000);
    Sim s(cfg(50));
    for (size_t k = 0; k < t.size(); ++k) s.event(t[k], ab(k));
    // target = fwd(B) + 6.46 * 0.5 = 3.23 ms < 3.80: never held
    CHECK(s.p.stats().sleeps == 0);
    // pct 75: target = fwd(B) + 6.46 * 0.75 = 4.845 ms > 3.80: card A held about 1.045 ms
    Sim s2(cfg(75));
    for (size_t k = 0; k < t.size(); ++k) s2.event(t[k], ab(k));
    std::vector<uint64_t> a, b;
    s2.fwd_iv(200, s2.fwd.size(), a, b);
    for (uint64_t x : a) CHECK(x > us(4790));
    for (uint64_t x : a) CHECK(x < us(4900));
}

TEST_CASE("round 16 pacing: a 300 ms gap resets; 16 events pass before any hold") {
    auto t = zigzag(400);
    for (size_t k = 200; k < t.size(); ++k) t[k] += ms(300);
    Sim s(cfg(100));
    for (size_t k = 0; k < t.size(); ++k) s.event(t[k], ab(k));
    CHECK(s.p.stats().resets == 1);
    // after the gap: no hold for the first 16 events (warm), and none before 8 two-frame periods are known
    for (size_t k = 200; k < 200 + 16; ++k) CHECK_FALSE(s.dec[k].hold);
    CHECK(s.dec[200].why == Why::Warm);
    bool held_later = false;
    for (size_t k = 230; k < 400; ++k) held_later |= s.dec[k].hold;
    CHECK(held_later);
    // the gap interval is in no histogram: the largest arrival interval recorded is the long half
    CHECK(s.p.stats().iv.arr[0].pct_ns(1000) < ms(10));
    CHECK(s.p.stats().iv.arr[1].pct_ns(1000) < ms(10));
}

TEST_CASE("round 16 pacing: the caps (P/2, WDB_PAIR_PACE_MAX_US), slow, unstable, not allowed, no alternation") {
    SUBCASE("max_us") {
        // 1 ms / 20 ms: P = 21, P/2 = 10.5: wanted hold 9.5 ms, capped at 6 ms
        Sim s(cfg(100));
        uint64_t x = ms(1000);
        for (size_t k = 0; k < 400; ++k) {
            s.event(x, ab(k));
            x += k % 2 == 0 ? ms(20) : ms(1);
        }
        CHECK(s.p.stats().capped > 150);
        for (size_t k = 0; k < s.dec.size(); ++k)
            if (s.dec[k].hold) CHECK(s.dec[k].until - s.arr[k] <= ms(6));
    }
    SUBCASE("P/2") {
        Config c = cfg(100);
        c.max_ns = ms(40);
        Sim s(c);
        uint64_t x = ms(1000);
        for (size_t k = 0; k < 400; ++k) {
            s.event(x, ab(k));
            x += k % 2 == 0 ? ms(20) : ms(1);
        }
        CHECK(s.p.stats().capped == 0);  // the hold is 9.5 < 10.5
        Config c2 = cfg(100);
        c2.max_ns = ms(40);
        c2.p_max_ns = ms(100);
        Sim s2(c2);
        // a zigzag that also drifts: holds wanted beyond P/2 are cut to P/2
        x = ms(1000);
        for (size_t k = 0; k < 400; ++k) {
            s2.event(x, ab(k));
            x += k % 2 == 0 ? ms(20) : ms(1);
        }
        for (size_t k = 0; k < s2.dec.size(); ++k)
            if (s2.dec[k].hold) CHECK(s2.dec[k].until - s2.arr[k] <= s2.p.period_ns() / 2 + ms(1));
    }
    SUBCASE("slow: P over 50 ms") {
        Sim s(cfg(100));
        uint64_t x = ms(1000);
        for (size_t k = 0; k < 200; ++k) {
            s.event(x, ab(k));
            x += k % 2 == 0 ? ms(50) : ms(10);
        }
        CHECK(s.p.stats().sleeps == 0);
        CHECK(s.p.stats().slow > 150);
    }
    SUBCASE("unstable") {
        Sim s(cfg(100));
        uint64_t x = ms(1000);
        for (size_t k = 0; k < 400; ++k) {
            s.event(x, ab(k));
            x += (k / 2) % 2 ? ms(4) : ms(12);  // two-frame periods alternate 8 / 24 ms
        }
        CHECK(s.p.stats().sleeps == 0);
        CHECK(s.p.stats().unstable > 300);
    }
    SUBCASE("not allowed (pair state off, DRY) and the knob off: never held, the statistics only when allowed") {
        const auto t = zigzag(400);
        Sim s(cfg(100));
        for (size_t k = 0; k < t.size(); ++k) s.event(t[k], ab(k), true, false);
        CHECK(s.p.stats().sleeps == 0);
        CHECK(s.p.stats().iv.arr[0].n > 190);
        Sim s2(cfg(100));
        for (size_t k = 0; k < t.size(); ++k) s2.event(t[k], ab(k), false, false);
        CHECK(s2.p.stats().events == 0);
        CHECK(s2.p.stats().iv.arr[0].n == 0);
    }
    SUBCASE("pattern aab: the cards do not alternate, never held") {
        const auto t = zigzag(600);
        Sim s(cfg(100));
        for (size_t k = 0; k < t.size(); ++k) s.event(t[k], k % 3 == 2 ? 2 : 1);
        CHECK(s.p.stats().sleeps == 0);
        CHECK(s.p.stats().noalt > 150);
    }
}

TEST_CASE("round 16 pacing: the governor steps down when holding costs rate, and restores slowly when it does not") {
    // Closed loop, processor-serial: the next event comes a fixed time after the previous one was FORWARDED (the hold delays the
    // whole chain). Unpaced: 3.8 / 9.12 (12.92 per two frames); paced at 100: 6.46 + 9.12 ... the rate drops.
    Config c = cfg(100, true);
    Sim s(c);
    for (size_t k = 0; k < 6000; ++k) {
        const uint64_t prev = s.fwd.empty() ? ms(1000) : s.fwd.back();
        s.event(prev + (k % 2 == 0 ? ms(9.12) : ms(3.80)), ab(k));
    }
    const Stats& st = s.p.stats();
    CHECK(st.gov_checks >= 4);
    CHECK(st.gov_down >= 1);
    CHECK(st.gov_paced_ns > 0);
    // it settles where a hold costs nothing here: at pct <= 58 the target (fwd + 6.46 * pct / 100 <= 3.80 + the dead band) is not
    // ahead of the short arrival; above it each hold lengthens the chain and the next verdict steps down by 50
    CHECK(s.p.pct_now() <= 70);
    // over the last 1000 events the mean two-frame period is within 8 % of the unpaced 12.92 ms (the governor gave the rate back;
    // what is left is its slow restore and the probes)
    const uint64_t span = s.arr.back() - s.arr[s.arr.size() - 1001];
    CHECK(span / 500 < ms(12.92 * 1.08));

    // the same pacer once holding is free again (open loop): it climbs back, never above the asked value
    const auto t = zigzag(12000, s.fwd.back() + ms(500));
    for (size_t k = 0; k < t.size(); ++k) s.event(t[k], ab(k));
    CHECK(s.p.stats().gov_up >= 1);
    CHECK(s.p.pct_now() > 50);
    CHECK(s.p.pct_now() <= 100);
}

TEST_CASE("round 16 pacing: the governor off (WDB_PAIR_PACE_GOV=0) holds regardless; no probes") {
    Config c = cfg(100, false);
    Sim s(c);
    for (size_t k = 0; k < 3000; ++k) {
        const uint64_t prev = s.fwd.empty() ? ms(1000) : s.fwd.back();
        s.event(prev + (k % 2 == 0 ? ms(9.12) : ms(3.80)), ab(k));
    }
    CHECK(s.p.stats().gov_checks == 0);
    CHECK(s.p.stats().probe == 0);
    CHECK(s.p.pct_now() == 100);
    CHECK(s.p.stats().sleeps > 1000);
}

TEST_CASE("round 16 pacing: the release learner") {
    using S = RelLearn::Seen;
    auto rel = [](uint64_t tid, uint64_t sem, uint64_t v, uint64_t frame_now, uint64_t presenter = 5) {
        S s;
        s.tid = tid;
        s.sem = sem;
        s.value = v;
        s.rec = true;
        s.on_present_q = true;
        s.sig_frame = v;  // vkd3d-proton: value v is signalled right after present v-1 (frame clock v)
        s.frame_now = frame_now;
        s.presenter = presenter;
        return s;
    };
    SUBCASE("a pure waiter locks after 16 waits in a row and stays locked") {
        RelLearn l;
        for (uint64_t v = 100; v < 115; ++v) CHECK_FALSE(l.see(rel(15, 0xabc, v, v + 2)));
        CHECK(l.see(rel(15, 0xabc, 115, 117)));
        CHECK(l.locked());
        CHECK(l.sem() == 0xabc);
        CHECK(l.tid() == 15);
        CHECK(l.see(rel(15, 0xabc, 116, 118)));
        CHECK_FALSE(l.see(rel(6, 0xdef, 50, 118)));  // another thread: not the release, the lock stays
        CHECK(l.locked());
        l.on_present(118 + 65);
        CHECK_FALSE(l.locked());  // stale
        CHECK(l.unlocks() == 1);
    }
    SUBCASE("a thread that waits on two semaphores (vkd3d_fence) never locks") {
        RelLearn l;
        for (uint64_t v = 100; v < 140; ++v) {
            CHECK_FALSE(l.see(rel(6, 0x111, v, v + 1)));
            CHECK_FALSE(l.see(rel(6, 0x222, v + 7, v + 8)));
        }
        CHECK_FALSE(l.locked());
    }
    SUBCASE("the presenting thread, another queue's signal, an old signal, values that do not rise by 1") {
        RelLearn l;
        for (uint64_t v = 100; v < 140; ++v) CHECK_FALSE(l.see(rel(5, 0x111, v, v + 1)));  // the presenter itself
        RelLearn l2;
        for (uint64_t v = 100; v < 140; ++v) {
            S s = rel(7, 0x111, v, v + 1);
            s.on_present_q = false;
            CHECK_FALSE(l2.see(s));
        }
        RelLearn l3;
        for (uint64_t v = 100; v < 140; ++v) CHECK_FALSE(l3.see(rel(8, 0x111, v, v + 10)));  // 10 frames old
        RelLearn l4;
        for (uint64_t v = 100; v < 180; v += 2) CHECK_FALSE(l4.see(rel(9, 0x111, v, v + 1)));
        CHECK_FALSE(l.locked());
        CHECK_FALSE(l2.locked());
        CHECK_FALSE(l3.locked());
        CHECK_FALSE(l4.locked());
    }
    SUBCASE("the locked thread waiting on anything else unlocks it for good") {
        RelLearn l;
        for (uint64_t v = 100; v < 116; ++v) l.see(rel(15, 0xabc, v, v + 2));
        CHECK(l.locked());
        S other = rel(15, 0x999, 3, 120);
        CHECK_FALSE(l.see(other));
        CHECK_FALSE(l.locked());
        for (uint64_t v = 117; v < 160; ++v) CHECK_FALSE(l.see(rel(15, 0xabc, v, v + 2)));
    }
}

// A MODEL (not a measurement) of the game loop M16-PACE.md part 1 found on older runs: present k arrives delta after the release of
// frame k-2 (the end of the wait on the per-present signal); frame k's GPU work is submitted when the queue thread has forwarded
// present k-1; card B's frame waits for card A's earlier frame (the kernel's implicit order); the per-present signal completes when
// both cards finished everything before it (merged scope) and not before it was submitted (forwarded present + 0). Used to show where
// each hook point acts, not to predict a frame rate.
namespace {
struct Model {
    uint64_t dur_a = us(7500), dur_b = us(7500), delta = us(800);
    enum class At { None, Present, Release } at = At::None;
    uint32_t pct = 100;
    bool gov = true;
    std::vector<uint64_t> P, fwd, R, Rf;  // present arrival, forwarded, release, release forwarded (= the game's wake-up)
    Stats sp, sr;
    uint32_t pct_p = 0, pct_r = 0;
    void run(size_t n) {
        Config c = cfg(pct, gov);
        Pacer pp(c), pr(c);
        std::vector<uint64_t> end(n, 0);
        uint64_t endA = 0, endB = 0;
        P.assign(n, 0);
        fwd.assign(n, 0);
        R.assign(n, 0);
        Rf.assign(n, 0);
        for (size_t k = 0; k < n; ++k) {
            const uint8_t card = k % 2 ? 2 : 1;
            const uint64_t wake = k >= 2 ? Rf[k - 2] : ms(1000) + k * us(100);
            P[k] = wake + delta;
            if (k && P[k] < fwd[k - 1]) P[k] = fwd[k - 1];  // one presenting thread
            const Decision d = pp.arrive(P[k], card, true, at == At::Present);
            fwd[k] = d.hold ? d.until : P[k];
            pp.forwarded(fwd[k]);
            // frame k's work: submitted by the queue thread after it forwarded present k-1, and not before the game woke for it
            const uint64_t S = std::max<uint64_t>(k ? fwd[k - 1] : 0, wake + delta / 2);
            if (card == 1) {
                endA = std::max(S, endA) + dur_a;
                end[k] = endA;
            } else {
                endB = std::max({S, endB, k ? end[k - 1] : 0}) + dur_b;  // B after A's earlier frame
                end[k] = endB;
            }
            // the per-present signal: both cards' earlier work done (merged) and the signal submitted (after the forwarded present)
            R[k] = std::max({end[k], k ? end[k - 1] : 0, fwd[k]});
            if (k && R[k] < Rf[k - 1]) R[k] = Rf[k - 1];  // one waiting thread, in value order
            const Decision e = pr.arrive(R[k], card, true, at == At::Release);
            Rf[k] = e.hold ? e.until : R[k];
            pr.forwarded(Rf[k]);
        }
        sp = pp.stats();
        sr = pr.stats();
        pct_p = pp.pct_now();
        pct_r = pr.pct_now();
    }
    // median of the intervals ending at card A / card B over [from, to) of series x, and the mean two-frame period
    static void shape(const std::vector<uint64_t>& x, size_t from, size_t to, uint64_t& a, uint64_t& b, uint64_t& two) {
        std::vector<uint64_t> va, vb;
        for (size_t k = from; k < to; ++k) (k % 2 ? vb : va).push_back(x[k] - x[k - 1]);
        std::sort(va.begin(), va.end());
        std::sort(vb.begin(), vb.end());
        a = va[va.size() / 2];
        b = vb[vb.size() / 2];
        two = (x[to - 1] - x[from - 1]) * 2 / (to - from);
    }
};
}  // namespace

TEST_CASE("round 16 pacing: MODEL of the game loop (present k = release of k-2 + delta): where each hook point acts, and the governor") {
    const size_t n = 4000, from = 1500, to = 3500;
    auto diff = [](uint64_t x, uint64_t y) { return x > y ? x - y : y - x; };
    uint64_t a, b, two;
    Model m0;
    m0.run(n);
    Model::shape(m0.P, from, to, a, b, two);
    MESSAGE("model, unpaced: arrival A/B " << a / 1000 << " / " << b / 1000 << " us, two-frame " << two / 1000 << " us");
    CHECK(diff(a, b) > us(1000));  // the model pairs the frames (the implicit B-after-A order, two frames in flight)
    for (int at = 0; at < 2; ++at) {
        for (int gov = 0; gov < 2; ++gov) {
            Model x;
            x.gov = gov;
            x.at = at ? Model::At::Release : Model::At::Present;
            x.run(n);
            uint64_t xa, xb, xt, ya, yb, yt;
            Model::shape(x.P, from, to, xa, xb, xt);
            Model::shape(at ? x.Rf : x.fwd, from, to, ya, yb, yt);
            const Stats& st = at ? x.sr : x.sp;
            MESSAGE("model, at=" << (at ? "release" : "present") << " gov=" << gov << ": game arrivals A/B " << xa / 1000 << " / " << xb / 1000
                                 << " us, two-frame " << xt / 1000 << " us; held events A/B " << ya / 1000 << " / " << yb / 1000 << " us; pct_now "
                                 << (at ? x.pct_r : x.pct_p) << " gov_down " << st.gov_down << " gov_up " << st.gov_up);
            if (!gov) {
                CHECK(diff(ya, yb) < us(600));  // what the hook point hands on is even ...
                CHECK(xt * 100 > two * 102);    // ... and in this model it costs rate (the next frame's submits / wake-up come later)
                if (at) CHECK(diff(xa, xb) < us(600));  // only the release point evens the game's own arrivals
                else CHECK(diff(xa, xb) > us(1000));
            } else {
                CHECK(st.gov_down >= 1);       // the governor sees the cost ...
                CHECK(xt * 1000 <= two * 1030);  // ... and gives the rate back (within 3 %)
            }
        }
    }
}
