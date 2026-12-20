#include "doctest/doctest.h"

#include "gamelike_logic.h"

using namespace smoke;

TEST_CASE("gamelike: lit + history never clamps and the history restarts every period") {
    for (uint32_t k = 0; k < 3 * kGlPeriod; ++k) {
        const AfrRgb l0 = gl_lit_px0(k), lc = gl_lit_pxc(k), h = gl_hist(k);
        CHECK(static_cast<uint32_t>(l0.r) + h.r < 256);
        CHECK(static_cast<uint32_t>(lc.b) + h.b < 256);
        CHECK(gl_px0(k, true).r == static_cast<uint8_t>(l0.r + h.r));
        CHECK(gl_pxc(k, false).g == lc.g);
    }
    CHECK(gl_hist_reset(0));
    CHECK(gl_hist_reset(kGlPeriod));
    CHECK(gl_hist(0).r == 3);
    CHECK(gl_hist(kGlPeriod + 1).b == 10);
    // px0 and pxc differ (the centre quad is visible) and a missing history step changes the pixel.
    for (uint32_t k = 1; k < kGlPeriod; ++k) {
        CHECK(gl_px0(k, true).r != gl_add(gl_lit_px0(k), gl_hist(k - 1)).r);
    }
}

TEST_CASE("gamelike: tiles never touch texel (0,0) nor the centre texel, and stay inside the target") {
    const uint32_t sizes[][2] = {{2560, 1440}, {1920, 1080}, {640, 360}, {64, 64}, {33, 17}, {16, 16}};
    for (const auto& s : sizes) {
        const uint32_t w = s[0], h = s[1];
        for (uint32_t n : {0u, 1u, 7u, 100u, 3000u, 20000u}) {
            const GlGrid g = gl_grid(n, w, h);
            CHECK(g.draws <= n);
            for (uint32_t i = 0; i < g.draws; ++i) {
                const Rect r = gl_tile(g, i, w, h);
                CHECK(!gl_rect_has(r, 0, 0));
                CHECK(!gl_rect_has(r, w / 2, h / 2));
                CHECK(r.x0 >= 0);
                CHECK(r.y0 >= 0);
                CHECK(r.x1 <= static_cast<int>(w));
                CHECK(r.y1 <= static_cast<int>(h));
                CHECK(r.x1 > r.x0);
                CHECK(r.y1 > r.y0);
            }
        }
    }
    CHECK(gl_grid(3000, 2560, 1440).draws == 3000);
}

TEST_CASE("gamelike: percentiles and the GPU-time controller") {
    CHECK(gl_pct({}, 50) == 0);
    CHECK(gl_pct({5, 1, 3}, 50) == 3);
    CHECK(gl_pct({5, 1, 3}, 100) == 5);
    CHECK(gl_pct({5, 1, 3}, 0) == 1);
    CHECK(gl_next_iters(1000, 0.0, 5.0) == 1000);
    CHECK(gl_next_iters(1000, 10.0, 5.0) == 500);
    CHECK(gl_next_iters(1000, 1.0, 5.0) == 2000);
    CHECK(gl_next_iters(1000, 4.0, 5.0) == 1250);
    CHECK(gl_next_iters(0, 1.0, 5.0) == 32);
}

TEST_CASE("gamelike: the single history, synchronised and kept own by each of two devices (ruling 66), and the static image") {
    // Simulate the scenario's update H = (reset ? 0 : H) + 1 step, once with one shared copy, once with a copy per device under ab.
    uint32_t shared = 0, dev[2] = {77, 5};  // the devices' copies start from anything (the run copied them before they became own)
    for (uint32_t k = 0; k < 4 * kGlPeriod; ++k) {
        shared = (gl_hist_reset_single(k) ? 0 : shared) + 1;
        uint32_t& mine = dev[k % 2];
        mine = (gl_hist_reset_single(k) ? 0 : mine) + 1;
        CHECK(gl_steps(shared).b == gl_hist_single(k).b);
        if (k >= kGlPeriod) CHECK(gl_steps(mine).r == gl_hist_own(k).r);  // exact from the first reset on
        CHECK(gl_hist_own(k).g <= gl_hist_single(k).g);                     // a two-frame-old history is never ahead
        for (bool st : {false, true})
            for (bool c : {false, true}) {
                const AfrRgb e = gl_expect(k, c, GlHist::Single, st), o = gl_expect(k, c, GlHist::Single, st, true);
                const AfrRgb l = c ? gl_lit_pxc(k) : gl_lit_px0(k);
                CHECK(static_cast<uint32_t>(l.b) + (st ? kGlStatic.b : 0) + gl_hist_single(k).b < 256);  // never clamps
                CHECK(e.r == static_cast<uint8_t>(l.r + (st ? kGlStatic.r : 0) + gl_hist_single(k).r));
                CHECK(o.b == static_cast<uint8_t>(l.b + (st ? kGlStatic.b : 0) + gl_hist_own(k).b));
            }
    }
    // the difference is the history term alone, zero in the two reset frames and the frame after them, growing after
    CHECK(gl_hist_own(0).r == gl_hist_single(0).r);
    CHECK(gl_hist_own(1).r == gl_hist_single(1).r);
    CHECK(gl_hist_own(2).r == gl_hist_single(2).r);
    CHECK(gl_hist_own(3).r < gl_hist_single(3).r);
    CHECK(gl_expect(5, false, GlHist::On, false).r == gl_px0(5, true).r);
    CHECK(gl_expect(5, true, GlHist::Off, false).g == gl_pxc(5, false).g);
}

TEST_CASE("gamelike: the mip images (ruling 65): what each frame reads, never clamped, and a stale read is visible") {
    for (uint32_t k = 0; k < 2 * kGlPeriod; ++k) {
        for (bool c : {false, true}) {
            const AfrRgb e = gl_expect(k, c, GlHist::On, false, false, true), l = c ? gl_lit_pxc(k) : gl_lit_px0(k), m = gl_mip_read(k, c);
            CHECK(static_cast<uint32_t>(l.g) + gl_hist(k).g + m.g < 256);
            CHECK(static_cast<uint32_t>(l.b) + gl_hist(k).b + m.b < 256);
            CHECK(e.g == static_cast<uint8_t>(l.g + gl_hist(k).g + m.g));
        }
        if (k >= 2) {  // the device that did not write frame k-1 would read k-2's value (or the setup's): a different pixel
            CHECK(gl_mip_a(k - 1).r != gl_mip_a(k - 2).r);
            CHECK(gl_mip_b(k - 1).g != gl_mip_b(k - 2).g);
        }
    }
    CHECK(gl_mip_read(0, false).r == 1);
    CHECK(gl_mip_read(5, true).b == gl_mip_b(4).b);
    CHECK(gl_mip_other(3, 1, false).r != gl_mip_a(3).r);
}

TEST_CASE("gamelike: --gl-history pairs and the own judge of --gl-expect own (ruling 68.10)") {
    // the synchronised and the own picture of the pairs mode are single's; the reset is over two frames
    for (uint32_t k = 0; k < 96; ++k) {
        CHECK(gl_expect(k, false, GlHist::Pairs, false).r == gl_expect(k, false, GlHist::Single, false).r);
        CHECK(gl_expect(k, true, GlHist::Pairs, false, true).b == gl_expect(k, true, GlHist::Single, false, true).b);
        CHECK(gl_hist_reset_mode(GlHist::Pairs, k) == (k % kGlPeriod < 2));
        CHECK(gl_hist_reset_mode(GlHist::On, k) == (k % kGlPeriod == 0));
    }
    // Two cards under ab: each holds both halves; frame k writes H[k % 2] from H[(k + 1) % 2] (+1 step), reset over two frames.
    // From the pair's qualification at frame q (the owner's present) the reader of q + 1 gets the one-time copy, then each card
    // copies the half it wrote into the other half on its own card. fault: 1 a missed same-card copy, 2 a stray cross-card copy.
    auto run = [](uint32_t q, int fault, uint32_t fault_at) {
        uint32_t h[2][2] = {};
        GlOwnJudge j;
        auto word = [](uint32_t steps) {
            const AfrRgb v = gl_add(gl_lit_px0(0), gl_steps(steps));  // the lit part is the same in every model; frame 0's colour
            return afr_texel_word(v, false);
        };
        for (uint32_t k = 0; k < 160; ++k) {
            const uint32_t o = k % 2, w = k % 2, r = (k + 1) % 2;
            if (k <= q + 1 || (fault == 2 && k == fault_at)) h[o][r] = h[o ^ 1][r];  // synchronised (frame q + 1 reads the last cross-card copy)
            const uint32_t v = (k % kGlPeriod < 2 ? 0 : h[o][r]) + 1;
            h[o][w] = v;
            if (k >= q && !(fault == 1 && k == fault_at)) h[o][r] = h[o][w];  // the same-card copy after the owner's frame
            const uint32_t sync = std::max<uint32_t>(k % kGlPeriod, 1), own = k % kGlPeriod / 2 + 1;
            j.judge(k, word(v), word(v), word(sync), word(sync), word(own), word(own));
        }
        return j;
    };
    for (uint32_t q : {5u, 20u, 31u, 33u, 40u}) {
        const GlOwnJudge j = run(q, 0, 0);
        CHECK(j.bad == 0);
        CHECK(j.own_n > 0);
        CHECK(j.first_dev > static_cast<int64_t>(q));
        const GlOwnJudge m = run(q, 1, 100);  // a missed copy in the own phase
        CHECK(m.bad > 0);
        const GlOwnJudge x = run(q, 2, 101);  // a stray copy from the other card in the own phase
        CHECK(x.bad > 0);
    }
    // never own: every frame synchronised, nothing judged own (the bench requires own frames)
    const GlOwnJudge n = run(1000, 0, 0);
    CHECK(n.bad == 0);
    CHECK(n.own_n == 0);
    CHECK(n.first_dev == -1);
}

TEST_CASE("gamelike: --gl-tex on (PMR-9): each frame shows the last upload, never clamped, and a missing upload is visible") {
    for (uint32_t every : {1u, 2u, 3u, 4u}) {
        for (uint32_t k = 0; k < 200; ++k) {
            const uint32_t u = gl_tex_frame(k, every);
            CHECK(u <= k);
            CHECK(u % every == 0);
            CHECK(k - u < every);
            for (bool c : {false, true}) {
                for (GlHist h : {GlHist::Off, GlHist::On, GlHist::Single, GlHist::Pairs}) {
                    const AfrRgb with = gl_expect(k, c, h, false, false, false, every), without = gl_expect(k, c, h, false);
                    const uint8_t v = gl_tex_value(u, every);
                    CHECK(v >= 4);
                    CHECK(v <= 28);
                    CHECK(with.r == without.r + v);  // no clamp: the sum fits in a byte
                    CHECK(with.g == without.g + v);
                    CHECK(with.b == without.b + v);
                }
            }
        }
    }
    // every = 2 under ab: the uploads are in even frames (card A's); an odd frame (card B's) shows the value of the upload of the frame
    // before it, and differs from what a card that never got that upload would show (its previous upload, two frames earlier)
    for (uint32_t k = 3; k < 100; k += 2) CHECK(gl_tex_value(gl_tex_frame(k, 2), 2) != gl_tex_value(gl_tex_frame(k - 2, 2), 2));
    CHECK(gl_expect(0, false, GlHist::On, false).r == gl_expect(0, false, GlHist::On, false, false, false, 0).r);  // off: unchanged
}
