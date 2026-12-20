#include "doctest/doctest.h"

#include "afr_dep_logic.h"

using namespace smoke;

TEST_CASE("afr accum: the sum is a pure function of k and restarts every period") {
    CHECK(afr_dep_accum_reset(0));
    CHECK(!afr_dep_accum_reset(1));
    CHECK(afr_dep_accum_reset(kAccumPeriod));
    CHECK(afr_dep_accum_count(0) == 1);
    CHECK(afr_dep_accum_count(kAccumPeriod - 1) == kAccumPeriod);
    CHECK(afr_dep_accum_count(kAccumPeriod) == 1);
    const AfrRgb a = afr_dep_accum_px0(0), c = afr_dep_accum_pxc(0);
    CHECK(a.r == 3);
    CHECK(a.g == 2);
    CHECK(a.b == 5);
    CHECK(c.r == 5);
    CHECK(c.g == 6);
    CHECK(c.b == 6);
    CHECK(afr_dep_accum_px0(4).r == 15);
    CHECK(afr_dep_accum_px0(kAccumPeriod + 4).r == 15);
}

TEST_CASE("afr accum: never clamps and every frame of a period differs from its neighbour in every channel") {
    for (uint32_t k = 0; k < 3 * kAccumPeriod; ++k) {
        const AfrRgb p = afr_dep_accum_pxc(k);
        CHECK(p.r == afr_dep_accum_count(k) * (kAccumStepFull.r + kAccumStepCentre.r));  // no wrap of the byte
        CHECK(afr_dep_accum_count(k) * (kAccumStepFull.g + kAccumStepCentre.g) < 256);
        CHECK(afr_dep_accum_count(k) * (kAccumStepFull.b + kAccumStepCentre.b) < 256);
        if (!afr_dep_accum_reset(k + 1)) {
            const AfrRgb q = afr_dep_accum_pxc(k + 1);
            CHECK(q.r != p.r);
            CHECK(q.g != p.g);
            CHECK(q.b != p.b);
        }
    }
}

TEST_CASE("afr accum: skipping one frame (a stale predecessor) shows by more than the 1-count tolerance") {
    // A frame built on the image of frame k-2 instead of k-1 is one step short in every channel of the centre.
    for (uint32_t k = 2; k < kAccumPeriod; ++k) {
        const AfrRgb good = afr_dep_accum_pxc(k), stale = afr_dep_accum_pxc(k - 1);
        CHECK(good.r - stale.r >= 2);
        CHECK(good.g - stale.g >= 2);
        CHECK(good.b - stale.b >= 2);
    }
    CHECK(afr_dep_accum_px0(1).g - afr_dep_accum_px0(0).g >= 2);
}

TEST_CASE("afr centre quad and occlusion samples") {
    const Rect r = afr_centre_quad(640, 360);
    CHECK(r.x0 == 160);
    CHECK(r.y0 == 90);
    CHECK(r.x1 == 480);
    CHECK(r.y1 == 270);
    CHECK(afr_dep_occlusion_samples(640, 360) == 320u * 180u);
    CHECK(afr_dep_occlusion_samples(1280, 720) == 640u * 360u);
    CHECK(afr_dep_occlusion_ok(320u * 180u, 320u * 180u, true));
    CHECK(!afr_dep_occlusion_ok(320u * 180u - 1, 320u * 180u, true));
    CHECK(afr_dep_occlusion_ok(1, 320u * 180u, false));  // imprecise: any non-zero value
    CHECK(!afr_dep_occlusion_ok(0, 320u * 180u, false));
    CHECK(afr_dep_occlusion_ok(0, 0, false));
}

TEST_CASE("afr mixed: texel and pixel are functions of the frame, the texture tiles the target") {
    constexpr uint32_t T = kMixedTex;
    CHECK(afr_dep_mixed_texel(5, 0, 0).r == afr_clear_rgb(5).r);
    CHECK(afr_dep_mixed_texel(5, 2, 2).r == afr_clear_rgb(5 + 2 + T * 2).r);
    CHECK(afr_dep_mixed_px(7, 7, 5).b == afr_dep_mixed_texel(7, 7 % T, 5 % T).b);
    // The texels of one frame differ from each other (so a wrong texel offset shows).
    for (uint32_t k = 0; k < 40; ++k)
        for (uint32_t a = 0; a < T * T; ++a)
            for (uint32_t b = a + 1; b < T * T; ++b) CHECK(afr_dep_mixed_texel(k, a % T, a / T).r != afr_dep_mixed_texel(k, b % T, b / T).r);
}

TEST_CASE("afr mixed: px0 and pxc check different texels for the usual extents") {
    const uint32_t ext[][2] = {{640, 360}, {1280, 720}, {1920, 1080}, {800, 600}, {2560, 1440}, {3840, 2160}, {256, 256}};
    for (const auto& e : ext) {
        const bool same_texel = (e[0] / 2) % kMixedTex == 0 && (e[1] / 2) % kMixedTex == 0;
        CHECK(!same_texel);
        for (uint32_t k = 0; k < 8; ++k) {
            const AfrRgb a = afr_dep_mixed_px(k, 0, 0), c = afr_dep_mixed_px(k, e[0] / 2, e[1] / 2);
            CHECK((a.r != c.r || a.g != c.g || a.b != c.b));
        }
    }
}

TEST_CASE("afr timestamps: only end stamps are ordered, across frames too") {
    // pairs: (start0, end0, start1, end1)
    CHECK(afr_dep_timestamps_violation({10, 20, 15, 30}, 64) == -1);
    CHECK(afr_dep_timestamps_violation({10, 20, 5, 30}, 64) == -1);   // a TOP_OF_PIPE stamp below the previous end: allowed
    CHECK(afr_dep_timestamps_violation({10, 20, 25, 22}, 64) == 3);   // end below this frame's start: a violation
    CHECK(afr_dep_timestamps_violation({10, 20, 5, 19}, 64) == 3);    // end below the previous frame's end
    CHECK(afr_dep_timestamps_violation({10, 5}, 64) == 1);
    // valid bits: only the low bits count
    CHECK(afr_dep_timestamps_violation({0x1ff, 0x100}, 8) == 1);
    CHECK(afr_dep_timestamps_violation({0x100, 0x1ff}, 8) == -1);  // 0x00 then 0xff
    CHECK(afr_dep_timestamps_violation({0x1ff, 0x100}, 9) == 1);   // 0x1ff then 0x100
}

TEST_CASE("frame tally") {
    FrameTally t;
    t.record(0, true);
    t.record(1, true);
    CHECK(t.bad() == 0);
    CHECK(t.first_bad() == -1);
    t.record(2, false);
    t.record(3, true);
    t.record(4, false);
    CHECK(t.frames() == 5);
    CHECK(t.bad() == 2);
    CHECK(t.first_bad() == 2);
    CHECK(t.line("x") == "AFR_SELFCHECK scenario=x frames=5 bad=2 first_bad=2");
}
