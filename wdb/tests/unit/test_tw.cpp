// Async timewarp prototype: the seqlock (layer/pair/pair_tw_proto.h) and the homography (tools/twviewer/twmath.h).
#include <cmath>
#include <thread>

#include "doctest/doctest.h"
#include "layer/pair/pair_tw_proto.h"
#include "../../tools/twviewer/twmath.h"

using namespace wdb::tw;

TEST_CASE("tw seqlock: publish then read") {
    TwShm s{};
    TwFrame f;
    publish(s, 3, 2, 99, 12345);
    REQUIRE(read(s, f));
    CHECK(f.gen == 3);
    CHECK(f.buf == 2);
    CHECK(f.frame_id == 99);
    CHECK(f.present_ns == 12345);
    CHECK((s.seq.load() & 1u) == 0);
}

TEST_CASE("tw seqlock: a write in flight is refused") {
    TwShm s{};
    s.seq.store(5);
    TwFrame f;
    CHECK_FALSE(read(s, f));
}

TEST_CASE("tw seqlock: a reader never sees a torn record") {
    TwShm s{};
    std::atomic<bool> stop{false};
    std::thread w([&] {
        for (uint64_t i = 1; i < 200000; ++i) publish(s, static_cast<uint32_t>(i), static_cast<uint32_t>(i), i, i);
        stop = true;
    });
    uint64_t torn = 0, got = 0;
    while (!stop) {
        TwFrame f;
        if (!read(s, f)) continue;
        ++got;
        if (f.frame_id != f.present_ns || f.gen != static_cast<uint32_t>(f.frame_id) || f.buf != f.gen) ++torn;
    }
    w.join();
    CHECK(torn == 0);
    CHECK(got > 0);
}

TEST_CASE("tw homography: zero rotation is the identity") {
    const M3 H = homography(1920, 1080, 90 * M_PI / 180, 0, 0);
    double x, y;
    apply(H, 100, 200, x, y);
    CHECK(x == doctest::Approx(100));
    CHECK(y == doctest::Approx(200));
}

TEST_CASE("tw homography: the centre moves by f*tan(d), and turning right moves content left") {
    const double w = 1920, h = 1080, fov = 90 * M_PI / 180, d = 0.05;
    const double f = focal(w, fov);
    CHECK(f == doctest::Approx(960));
    double x, y;
    apply(homography(w, h, fov, d, 0), w / 2, h / 2, x, y);
    CHECK(x == doctest::Approx(w / 2 + f * std::tan(d)));  // the output centre samples right of the source centre: content slid left
    CHECK(y == doctest::Approx(h / 2));
    apply(homography(w, h, fov, 0, d), w / 2, h / 2, x, y);
    CHECK(x == doctest::Approx(w / 2));
    CHECK(y == doctest::Approx(h / 2 + f * std::tan(d)));
}

TEST_CASE("tw homography: a rotation followed by its transpose cancels") {
    const double w = 1280, h = 720, fov = 100 * M_PI / 180;
    const M3 r = rotation(0.1, -0.03);
    const M3 rt{{r.m[0], r.m[3], r.m[6], r.m[1], r.m[4], r.m[7], r.m[2], r.m[5], r.m[8]}};
    const M3 back = mul(k_matrix(w, h, fov), mul(rt, k_inverse(w, h, fov)));
    const M3 P = mul(homography(w, h, fov, 0.1, -0.03), back);
    double x, y;
    apply(P, 300, 400, x, y);
    CHECK(x == doctest::Approx(300).epsilon(1e-6));
    CHECK(y == doctest::Approx(400).epsilon(1e-6));
}

TEST_CASE("tw fg median: a constant field is unchanged, an outlier vanishes") {
    const int bw = 5, bh = 4;
    int vx[bw * bh], vy[bw * bh], ox[bw * bh], oy[bw * bh];
    for (int i = 0; i < bw * bh; ++i) vx[i] = 3, vy[i] = -2;
    vx[2 * bw + 2] = 16;  // one wild block
    vy[2 * bw + 2] = -16;
    median3x3(vx, vy, bw, bh, ox, oy);
    for (int i = 0; i < bw * bh; ++i) {
        CHECK(ox[i] == 3);
        CHECK(oy[i] == -2);
    }
}

TEST_CASE("tw fg median: edges clamp, components are independent") {
    // 3x1 field: x components 0,10,0 ; y components 5,5,-7
    const int vx[3] = {0, 10, 0}, vy[3] = {5, 5, -7};
    int ox[3], oy[3];
    median3x3(vx, vy, 3, 1, ox, oy);
    CHECK(ox[0] == 0);   // window (clamped): 0,0,10 x3 rows -> 0,0,0,0,0,0,10,10,10 -> median 0
    CHECK(ox[1] == 0);
    CHECK(oy[1] == 5);
    CHECK(oy[2] == -7);  // window 5,-7,-7 (x3): sorted -7,-7,-7,-7,-7,-7,5,5,5 -> -7
}

TEST_CASE("tw fg pacing: the EMA converges and shrugs off one stall") {
    double e = 0;
    e = ema_update(e, 16e6);
    CHECK(e == doctest::Approx(16e6));
    for (int i = 0; i < 100; ++i) e = ema_update(e, 20e6);
    CHECK(e == doctest::Approx(20e6).epsilon(0.01));
    const double before = e;
    e = ema_update(e, 500e6);  // a stall: clamped to 2x, then weighted 1/8
    CHECK(e <= before * (1 + 0.125) + 1);
    CHECK(e > before);
}

TEST_CASE("tw fg pacing: real frame first, generated midpoint from half an interval, held until the next arrival") {
    const uint64_t t0 = 1000000000ull;
    const double T = 20e6;
    CHECK(fg_show(t0, t0, 0) == FgShow::Real);                    // no interval known yet
    CHECK(fg_show(t0, t0, T) == FgShow::Real);
    CHECK(fg_show(t0 + 9999999, t0, T) == FgShow::Real);
    CHECK(fg_show(t0 + 10000000, t0, T) == FgShow::Gen);
    CHECK(fg_show(t0 + 19000000, t0, T) == FgShow::Gen);
    CHECK(fg_show(t0 + 90000000, t0, T) == FgShow::Gen);          // a late next frame: hold the midpoint
    CHECK(fg_show(t0 - 1, t0, T) == FgShow::Real);
}

TEST_CASE("tw fg mult: t = k/N") {
    CHECK(fg_t(1, 2) == doctest::Approx(0.5));
    CHECK(fg_t(1, 3) == doctest::Approx(1.0 / 3));
    CHECK(fg_t(2, 3) == doctest::Approx(2.0 / 3));
    CHECK(fg_t(3, 4) == doctest::Approx(0.75));
}

TEST_CASE("tw fg mult: the slots of one interval are even, the last is held") {
    const uint64_t t0 = 5000000000ull;
    const double T = 30e6;
    // N = 3: slot edges at 0, 10 ms, 20 ms
    CHECK(fg_slot(t0, t0, T, 3) == 0);
    CHECK(fg_slot(t0 + 9999999, t0, T, 3) == 0);
    CHECK(fg_slot(t0 + 10000000, t0, T, 3) == 1);
    CHECK(fg_slot(t0 + 19999999, t0, T, 3) == 1);
    CHECK(fg_slot(t0 + 20000000, t0, T, 3) == 2);
    CHECK(fg_slot(t0 + 500000000, t0, T, 3) == 2);  // a late next frame: hold the last generated one
    // N = 4 over 40 ms: 0, 10, 20, 30
    for (int k = 0; k < 4; ++k) CHECK(fg_slot(t0 + static_cast<uint64_t>(k) * 10000000 + 1, t0, 40e6, 4) == k);
    // no interval yet, or before the arrival: the real frame
    CHECK(fg_slot(t0, t0, 0, 4) == 0);
    CHECK(fg_slot(t0 - 1, t0, T, 4) == 0);
    // N = 2 agrees with fg_show
    for (uint64_t d = 0; d < 40000000; d += 1000000)
        CHECK((fg_slot(t0 + d, t0, 20e6, 2) == 1) == (fg_show(t0 + d, t0, 20e6) == FgShow::Gen));
}

TEST_CASE("tw fg queue: real frame at arrival, the midpoint at half an interval, one entry per call") {
    FgQueue q;
    const uint64_t t0 = 1000000000ull;
    const int gens[3] = {10, 11, 12};
    q.push_interval(t0, 20e6, 2, 1, 5, gens);
    FgEntry en;
    REQUIRE(q.pop_due(t0, en));
    CHECK(en.kind == 0);
    CHECK(en.id == 5);
    CHECK_FALSE(q.pop_due(t0 + 9999999, en));  // the midpoint is not due yet
    REQUIRE(q.pop_due(t0 + 10000000, en));
    CHECK(en.kind == 1);
    CHECK(en.id == 10);
    CHECK_FALSE(q.pop_due(t0 + 50000000, en));  // empty: the caller keeps the last shown
}

TEST_CASE("tw fg queue: an early next arrival still shows the pending midpoint first, then the new real frame") {
    FgQueue q;
    const uint64_t t0 = 1000000000ull;
    const int g1[1] = {10}, g2[1] = {13};
    FgEntry en;
    q.push_interval(t0, 20e6, 2, 1, 5, g1);
    REQUIRE(q.pop_due(t0, en));  // real shown
    // the next source frame comes after 4 ms, long before the midpoint (due at 10 ms)
    q.push_interval(t0 + 4000000, 20e6, 2, 2, 6, g2);
    REQUIRE(q.pop_due(t0 + 4000000, en));
    CHECK(en.kind == 1);  // interval 1's midpoint goes out first, one vblank
    CHECK(en.id == 10);
    CHECK(en.seq == 1);
    REQUIRE(q.pop_due(t0 + 4000001, en));
    CHECK(en.kind == 0);  // then interval 2's real frame
    CHECK(en.id == 6);
    CHECK_FALSE(q.pop_due(t0 + 13999999, en));
    REQUIRE(q.pop_due(t0 + 14000000, en));
    CHECK(en.id == 13);  // interval 2's midpoint at half its interval
}

TEST_CASE("tw fg queue: x3 order, stale real frames and older generated frames are dropped, the queue is capped") {
    FgQueue q;
    const uint64_t t0 = 1000000000ull;
    const int g[3] = {10, 11, 12};
    FgEntry en;
    q.push_interval(t0, 30e6, 3, 1, 5, g);
    REQUIRE(q.pop_due(t0, en));
    REQUIRE(q.pop_due(t0 + 10000000, en));
    CHECK(en.id == 10);
    REQUIRE(q.pop_due(t0 + 20000000, en));
    CHECK(en.id == 11);
    // two arrivals in a row without anything shown: only the previous interval's generated frames survive
    q.push_interval(t0 + 21000000, 30e6, 3, 2, 6, g);
    q.push_interval(t0 + 22000000, 30e6, 3, 3, 7, g);
    int stale = 0;
    while (q.pop_due(t0 + 1000000000ull, en)) {
        if (en.seq < 2) ++stale;
        CHECK(en.seq >= 2);
        CHECK(en.id != 6);  // the old real frame
    }
    CHECK(stale == 0);
    for (uint32_t s = 1; s <= 20; ++s) q.push_interval(t0 + s, 30e6, 4, s, 1, g);
    CHECK(q.n <= 8);
}

TEST_CASE("tw fg mult: the cycle 2, 3, 4, 8, 16, 25") {
    CHECK(fg_next_mult(2) == 3);
    CHECK(fg_next_mult(3) == 4);
    CHECK(fg_next_mult(4) == 8);
    CHECK(fg_next_mult(8) == 16);
    CHECK(fg_next_mult(16) == 25);
    CHECK(fg_next_mult(25) == 2);
    CHECK(fg_next_mult(32) == 2);
    CHECK(fg_next_mult(5) == 8);  // off the list: the next one up
}

TEST_CASE("tw fg quantisation: x25 on a 6.6 fps source and a 165 Hz display shows every k once, in order") {
    const double T = 1e9 / 6.6;       // source interval
    const double vb = 1e9 / 165.0;    // vblank
    const int N = 25;
    const uint64_t t0 = 4000000000ull;
    int last = -1, distinct = 0, maxstep = 0, top = 0;
    for (double t = 0.5e6; t < T; t += vb) {  // a vblank phase of 0.5 ms
        const int k = fg_slot(t0 + static_cast<uint64_t>(t), t0, T, N);
        CHECK(k >= last);
        if (last >= 0) maxstep = std::max(maxstep, k - last);
        if (k != last) ++distinct;
        last = k;
        top = std::max(top, k);
        CHECK(fg_t(k, N) == doctest::Approx(static_cast<double>(k) / N));
    }
    CHECK(maxstep <= 2);   // N / T equals the refresh here, so a vblank never jumps far
    CHECK(distinct >= 24);  // (the boundary-exact rounding may merge one)
    CHECK(top == N - 1);
}

TEST_CASE("tw fg quantisation: when N x source fps is over the refresh only what a vblank can show is made") {
    const double T = 1e9 / 20.0;    // 20 fps source
    const double vb = 1e9 / 165.0;
    const int N = 25;               // 500 fps wanted, 165 Hz shown
    const uint64_t t0 = 4000000000ull;
    int distinct = 0, last = -1;
    for (double t = 0.5e6; t < T; t += vb) {
        const int k = fg_slot(t0 + static_cast<uint64_t>(t), t0, T, N);
        if (k != last) ++distinct;
        last = k;
    }
    CHECK(distinct <= static_cast<int>(T / vb) + 1);  // one per vblank at most
    CHECK(distinct < N - 1);                         // and fewer than the N-1 asked for
}

TEST_CASE("tw fg queue: each entry carries the game time its picture stands for (for the warp on frame generation)") {
    FgQueue q;
    const uint64_t t0 = 1000000000ull, prev = 900000000ull, cur = 920000000ull;
    const int gens[3] = {10, 11, 12};
    q.push_interval(t0, 20e6, 4, 1, 5, gens, prev, cur);
    FgEntry en;
    REQUIRE(q.pop_due(t0, en));
    CHECK(en.kind == 0);
    CHECK(en.content_ns == prev);  // the real previous frame
    REQUIRE(q.pop_due(t0 + 5000000, en));
    CHECK(en.content_ns == prev + 5000000);  // t = 1/4 of the 20 ms between the two
    REQUIRE(q.pop_due(t0 + 10000000, en));
    CHECK(en.content_ns == prev + 10000000);
    // a generated frame kept over the next interval keeps its own time
    const int g2[3] = {20, 21, 22};
    q.push_interval(t0 + 12000000, 20e6, 4, 2, 6, g2, cur, cur + 20000000);
    REQUIRE(q.pop_due(t0 + 12000000, en));
    CHECK(en.kind == 1);
    CHECK(en.id == 12);
    CHECK(en.content_ns == prev + 15000000);
    REQUIRE(q.pop_due(t0 + 12000000, en));
    CHECK(en.kind == 0);
    CHECK(en.content_ns == cur);
    // without the two times (the old call) the entries say 0
    FgQueue q0;
    q0.push_interval(t0, 20e6, 2, 1, 5, gens);
    REQUIRE(q0.pop_due(t0, en));
    CHECK(en.content_ns == 0);
}

TEST_CASE("tw warp calibration: pixels per count from whole sweeps, whatever the counts per frame and the game's lag") {
    WarpCal c;
    double k, rx, ry;
    CHECK_FALSE(c.kx(k));
    CHECK_FALSE(c.rad_per_count(2560, M_PI / 2, rx, ry));
    // sweeps right and left; the picture follows one frame late (the movement of frame i belongs to the counts of frame i - 1)
    const auto sweep = [&](WarpCal& w, double per_frame, int frames, double kk) {
        double last = 0;
        for (int i = 0; i < frames; ++i) {
            w.add(per_frame, 0, kk * last, 0);
            last = per_frame;
        }
        w.add(0, 0, kk * last, 0);
        for (int i = 0; i < 3; ++i) w.add(0, 0, 0, 0);
    };
    for (int i = 0; i < 4; ++i) sweep(c, i % 2 ? -3.0 : 3.0, 80, -5.0);  // slow: 3 counts a frame
    REQUIRE(c.kx(k));
    CHECK(k == doctest::Approx(-5.0));
    for (int i = 0; i < 4; ++i) sweep(c, i % 2 ? -40.0 : 40.0, 20, -5.0);  // fast
    REQUIRE(c.kx(k));
    CHECK(k == doctest::Approx(-5.0));
    sweep(c, 5, 60, -1.0);  // a sweep with a fifth of the movement (a menu opening): the gate closes, it is no sample
    sweep(c, 2, 20, -9.0);  // 40 counts: too short to be a sample
    REQUIRE(c.kx(k));
    CHECK(k == doctest::Approx(-5.0));
    CHECK(c.x.n == 8);
    REQUIRE(c.rad_per_count(2560, M_PI / 2, rx, ry));
    CHECK(rx == doctest::Approx(5.0 / 1280));  // focal = 1280 at 90 degrees; positive: mouse right turns right
    CHECK(ry == doctest::Approx(5.0 / 1280));  // no vertical sweeps yet: the horizontal value
    WarpCal d;
    for (int j = 0; j < 3; ++j) {
        double last = 0;
        for (int i = 0; i < 30; ++i) {
            d.add(10, j % 2 ? -8.0 : 8.0, -5.0 * 10, -4.0 * last);
            last = j % 2 ? -8.0 : 8.0;
        }
        d.add(0, 0, 0, -4.0 * last);
        for (int i = 0; i < 3; ++i) d.add(0, 0, 0, 0);
    }
    REQUIRE(d.rad_per_count(2560, M_PI / 2, rx, ry));
    CHECK(ry == doctest::Approx(4.0 / 1280));
}

TEST_CASE("tw warp calibration: the gate closes when the mouse moves and the picture does not (a menu), opens on the next turn") {
    WarpCal c;
    for (int j = 0; j < 4; ++j) {
        for (int i = 0; i < 20; ++i) c.add(j % 2 ? -12 : 12, 0, j % 2 ? 60 : -60, 0);
        for (int i = 0; i < 3; ++i) c.add(0, 0, 0, 0);
    }
    double k;
    REQUIRE(c.kx(k));
    CHECK(k == doctest::Approx(-5.0));
    CHECK_FALSE(c.gated);
    for (int i = 0; i < 3; ++i) c.add(12, 0, 0, 0);
    CHECK_FALSE(c.gated);  // three frames are not enough (the start of a turn looks the same)
    c.add(12, 0, 0, 0);
    CHECK(c.gated);
    for (int i = 0; i < 40; ++i) c.add(12, 0, 0, 0);  // a long stay in the menu
    c.add(1, 0, 0, 0);  // a still mouse says nothing
    CHECK(c.gated);
    c.add(12, 0, -60, 0);
    CHECK(c.gated);
    c.add(12, 0, -58, 0);
    CHECK_FALSE(c.gated);
    REQUIRE(c.kx(k));
    CHECK(k == doctest::Approx(-5.0).epsilon(0.02));  // the menu did not move the calibration
    CHECK(mv_central_blocks(2560, 1440, 8) == 80 * 45);
}
