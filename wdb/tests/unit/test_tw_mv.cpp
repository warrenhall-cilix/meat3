// Motion-vector tap: the wire format (pair_tw_proto.h v2), the layer's probe logic (pair_tw_mvlogic.h) and the viewer's pure helpers
// (tools/twviewer/twmath.h mv_*).
#include <cmath>
#include <cstring>

#include "doctest/doctest.h"
#include "layer/pair/pair_tw_mvlogic.h"
#include "layer/pair/pair_tw_proto.h"
#include "../../tools/twviewer/twmath.h"

using namespace wdb::tw;
using wdb::pair::tw::Pending;
using wdb::pair::tw::Probe;
using wdb::pair::tw::ProbeRegion;
using wdb::pair::tw::Tap;
using wdb::pair::tw::TapQueue;

namespace {
WdbMvTapMarker good_marker() {
    WdbMvTapMarker m{};
    std::memcpy(m.magic, WDB_MVTAP_MAGIC, 8);
    m.frame = 7;
    m.render_w = 1705;
    m.render_h = 960;
    m.out_w = 2560;
    m.out_h = 1440;
    m.mv_scale_x = m.mv_scale_y = 1.0f;
    return m;
}
Pending pending(uint8_t phase, uint64_t tap = 42) {
    Pending p;
    p.phase = phase;
    p.tap_buf = tap;
    p.marker = good_marker();
    return p;
}
const ProbeRegion kMotionProbe{wdb::pair::tw::kAspectColor, 1, 1, 1};
const ProbeRegion kDepthProbe{wdb::pair::tw::kAspectDepth, 1, 1, 1};
}  // namespace

TEST_CASE("tw v2: the magic differs from v1 and the config is a 96 byte wire format") {
    CHECK(kMagic == 0x32575457u);
    CHECK(kMagic != 0x31575457u);
    CHECK(sizeof(TwConfig) == 96);
    CHECK(kMaxFds == kMaxBufs + 2 * kMaxMv);
}

TEST_CASE("tw v2: fd counts follow the config and are bounded") {
    TwConfig c{};
    c.nbuf = 3;
    uint32_t n = 0;
    REQUIRE(cfg_fd_count(c, n));
    CHECK(n == 3);  // v1 shape: colour only
    c.mv_count = c.depth_count = 4;
    c.mv_w = 1705;
    c.mv_h = 960;
    c.mv_bpp = 4;
    REQUIRE(cfg_fd_count(c, n));
    CHECK(n == 11);
    CHECK(n <= kMaxFds);
    c.mv_bpp = 8;
    CHECK(cfg_fd_count(c, n));
    c.mv_bpp = 2;
    CHECK_FALSE(cfg_fd_count(c, n));  // not a format the layer exports
    c.mv_bpp = 4;
    c.depth_count = 3;
    CHECK_FALSE(cfg_fd_count(c, n));  // depth rings are as deep as the motion rings or absent
    c.depth_count = 4;
    c.mv_count = 5;
    CHECK_FALSE(cfg_fd_count(c, n));
    c.mv_count = c.depth_count = 4;
    c.nbuf = 5;
    CHECK_FALSE(cfg_fd_count(c, n));
    c.nbuf = 3;
    c.mv_w = 0;
    CHECK_FALSE(cfg_fd_count(c, n));
}

TEST_CASE("tw v2 seqlock: the motion fields come with the colour frame, and a frame without a tap says none") {
    TwShm s{};
    TwFrame f;
    TwMv mv;
    mv.slot = 2;
    mv.frame = 99;
    mv.flags = 5;
    mv.render_w = 1705;
    mv.render_h = 960;
    mv.out_w = 2560;
    mv.out_h = 1440;
    mv.jitter_x = 0.25f;
    mv.jitter_y = -0.5f;
    mv.scale_x = 1.0f;
    mv.scale_y = -1.0f;
    publish(s, 4, 1, 1000, 55, mv);
    REQUIRE(read(s, f));
    CHECK(f.gen == 4);
    CHECK(f.buf == 1);
    CHECK(f.mv.slot == 2);
    CHECK(f.mv.frame == 99);
    CHECK(f.mv.flags == 5);
    CHECK(f.mv.render_w == 1705);
    CHECK(f.mv.out_h == 1440);
    CHECK(f.mv.jitter_y == -0.5f);
    CHECK(f.mv.scale_y == -1.0f);
    publish(s, 4, 2, 1001, 56);  // the v1 call shape: no motion
    REQUIRE(read(s, f));
    CHECK(f.mv.slot == kNoSlot);
    CHECK(f.frame_id == 1001);
}

TEST_CASE("tw mv: formats and sizes the layer accepts") {
    using namespace wdb::pair::tw;
    CHECK(motion_bpp(kFmtR16G16Sfloat) == 4);
    CHECK(motion_bpp(kFmtR16G16B16A16Sfloat) == 8);
    CHECK(motion_bpp(37) == 0);  // R8G8B8A8_UNORM
    CHECK(depth_bpp(kFmtD32Sfloat) == 4);
    CHECK(depth_bpp(kFmtD32SfloatS8Uint) == 4);
    CHECK(depth_bpp(129) == 0);  // D24_UNORM_S8_UINT
    CHECK(tight_bytes(1705, 960, 4) == 6547200ull);
    CHECK(tight_bytes(16384, 16384, 8) == 2147483648ull);  // no 32-bit wrap
}

TEST_CASE("tw mv: the marker is recognised by size and magic only") {
    using namespace wdb::pair::tw;
    WdbMvTapMarker m = good_marker();
    CHECK(is_marker(&m, sizeof m));
    CHECK_FALSE(is_marker(&m, sizeof m - 4));
    CHECK_FALSE(is_marker(&m, sizeof m + 4));
    CHECK_FALSE(is_marker(nullptr, sizeof m));
    m.magic[7] = '2';
    CHECK_FALSE(is_marker(&m, sizeof m));
}

TEST_CASE("tw mv: marker sanity") {
    using namespace wdb::pair::tw;
    WdbMvTapMarker m = good_marker();
    CHECK(marker_ok(m));
    m.render_w = 0;
    CHECK_FALSE(marker_ok(m));
    m = good_marker();
    m.render_h = kMaxRenderDim + 1;
    CHECK_FALSE(marker_ok(m));
    m = good_marker();
    m.out_w = 0;
    CHECK_FALSE(marker_ok(m));
    m = good_marker();
    m.mv_scale_x = 0.0f;
    CHECK_FALSE(marker_ok(m));
    m = good_marker();
    m.mv_scale_y = std::nanf("");
    CHECK_FALSE(marker_ok(m));
    m = good_marker();
    m.jitter_x = INFINITY;
    CHECK_FALSE(marker_ok(m));
    m = good_marker();
    m.mv_scale_x = -1.0f;  // a negative scale is a sign convention, not garbage
    CHECK(marker_ok(m));
}

TEST_CASE("tw mv: the subrect must lie inside the image, without wrapping") {
    using namespace wdb::pair::tw;
    CHECK(region_fits(0, 0, 1705, 960, 1705, 960));
    CHECK(region_fits(100, 50, 1705, 960, 1920, 1080));
    CHECK_FALSE(region_fits(300, 0, 1705, 960, 1920, 1080));
    CHECK_FALSE(region_fits(0, 121, 1705, 960, 1920, 1080));
    CHECK_FALSE(region_fits(UINT32_MAX, 0, 2, 1, 100, 100));  // base + size wraps in 32 bits
    CHECK_FALSE(region_fits(0, 0, 0, 5, 100, 100));
}

TEST_CASE("tw mv: probes are taken in order, motion first, then depth") {
    Pending p = pending(1);
    CHECK(classify(p, 42, 1, kMotionProbe) == Probe::Motion);
    p.phase = 2;
    CHECK(classify(p, 42, 1, kDepthProbe) == Probe::Depth);
}

TEST_CASE("tw mv: a probe must be one 1x1 region of the right aspect, else the tap is dropped") {
    CHECK(classify(pending(1), 42, 2, kMotionProbe) == Probe::Drop);                                  // two regions
    CHECK(classify(pending(1), 42, 0, kMotionProbe) == Probe::Drop);                                  // none
    CHECK(classify(pending(1), 42, 1, ProbeRegion{wdb::pair::tw::kAspectColor, 2, 1, 1}) == Probe::Drop);  // 2x1
    CHECK(classify(pending(1), 42, 1, ProbeRegion{wdb::pair::tw::kAspectColor, 1, 1, 2}) == Probe::Drop);  // 3D
    CHECK(classify(pending(1), 42, 1, kDepthProbe) == Probe::Drop);                                   // depth first: wrong order
    CHECK(classify(pending(2), 42, 1, kMotionProbe) == Probe::Drop);                                  // motion twice
}

TEST_CASE("tw mv: copies into other buffers, or with nothing pending, are not probes") {
    CHECK(classify(pending(1), 43, 1, kMotionProbe) == Probe::Ignore);  // the game's own copy elsewhere: not consumed, nothing dropped
    CHECK(classify(pending(1), 43, 7, ProbeRegion{}) == Probe::Ignore);
    CHECK(classify(pending(0), 42, 1, kMotionProbe) == Probe::Ignore);
    CHECK(classify(pending(3), 42, 1, kMotionProbe) == Probe::Ignore);
}

TEST_CASE("tw mv: the ring advances once per tap and wraps") {
    using namespace wdb::pair::tw;
    uint32_t c = 0;
    uint32_t seen[9];
    for (uint32_t& s : seen) s = next_slot(c);
    CHECK(seen[0] == 0);
    CHECK(seen[3] == 3);
    CHECK(seen[4] == 0);
    CHECK(seen[8] == 0);
    for (uint32_t s : seen) CHECK(s < kMvRing);
    c = UINT32_MAX;  // the counter itself may wrap: still in range
    CHECK(next_slot(c) < kMvRing);
    CHECK(next_slot(c) < kMvRing);
}

TEST_CASE("tw mv: each present gets the tap of its own frame, also when the next frame is recorded early") {
    TapQueue q;
    Tap out;
    CHECK_FALSE(q.take(1, out));  // nothing recorded: "none"
    WdbMvTapMarker a = good_marker(), b = good_marker();
    a.frame = 10;
    b.frame = 11;
    q.record(100, 1, 0, a);
    q.record(200, 1, 1, b);       // frame 11 is recorded before frame 10 is submitted
    CHECK_FALSE(q.take(1, out));  // not submitted: not this present's
    q.submit_cb(100);
    REQUIRE(q.take(1, out));
    CHECK(out.marker.frame == 10);
    CHECK(out.slot == 0);
    CHECK_FALSE(q.take(1, out));  // consumed
    q.submit_cb(200);
    q.forget_cb(200);  // reset after it was submitted: the copy ran, the tap stays
    REQUIRE(q.take(1, out));
    CHECK(out.marker.frame == 11);
    CHECK_FALSE(q.any());
}

TEST_CASE("tw mv: a tap dies with a command buffer that is never submitted, and the later of two submits wins") {
    TapQueue q;
    Tap out;
    q.record(100, 1, 2, good_marker());
    q.forget_cb(200);  // somebody else's command buffer: no effect
    CHECK(q.any());
    q.forget_cb(100);  // begun again / reset / freed
    q.submit_cb(100);
    CHECK_FALSE(q.take(1, out));
    q.record(1, 1, 0, good_marker());
    q.record(1, 1, 3, good_marker());  // the same command buffer again: one entry
    q.record(2, 1, 1, good_marker());
    CHECK(q.n == 2);
    q.submit_cb(1);
    q.submit_cb(2);
    REQUIRE(q.take(1, out));
    CHECK(out.slot == 1);
    for (uint64_t cb = 1; cb <= 40; ++cb) q.record(cb, 1, 0, good_marker());  // never submitted: bounded, the newest kept
    CHECK(q.n == TapQueue::kMaxRecorded);
    q.submit_cb(1);
    CHECK_FALSE(q.take(1, out));
    q.submit_cb(40);
    CHECK(q.take(1, out));
}

TEST_CASE("tw mv: a tap of a retired buffer set is never published") {
    TapQueue q;
    Tap out;
    q.record(1, 3, 2, good_marker());
    q.submit_cb(1);
    CHECK_FALSE(q.take(4, out));  // the live set is 4 now
    CHECK_FALSE(q.any());         // and the stale tap is gone either way
}

TEST_CASE("tw mv: how many retired sets are kept") {
    using namespace wdb::pair::tw;
    CHECK(may_retire(0));
    CHECK(may_retire(kMaxRetiredSets - 1));
    CHECK_FALSE(may_retire(kMaxRetiredSets));
}

// ---- the viewer ----

TEST_CASE("tw mv: displacement is minus the motion, scaled to output pixels, and --mv-sign flips it") {
    double ax, ay;
    mv_axis_factors(1.0, 1.0, 1.0, 1705, 960, 2560, 1440, ax, ay);
    CHECK(ax == doctest::Approx(-1.5016).epsilon(1e-3));
    CHECK(ay == doctest::Approx(-1.5).epsilon(1e-9));
    // "previous = current + motion": a texel of (+4, -2) render px means the content was 4 px right of here, so it moved 4 px LEFT
    // (dx < 0) and 2 px DOWN (dy > 0) to get here: v = cur - prev
    CHECK(4 * ax < 0);
    CHECK(-2 * ay > 0);
    mv_axis_factors(1.0, 1.0, -1.0, 1705, 960, 2560, 1440, ax, ay);
    CHECK(4 * ax > 0);
    mv_axis_factors(0.5, -2.0, 1.0, 1000, 1000, 2000, 1000, ax, ay);  // the marker's own scale enters, per axis
    CHECK(ax == doctest::Approx(-1.0));
    CHECK(ay == doctest::Approx(2.0));
}

TEST_CASE("tw mv: the footprint of a block of output pixels in render texels") {
    int r0, r1;
    mv_footprint(0, 8, 1705, 2560, 1, r0, r1);  // the first block: clamped at 0
    CHECK(r0 == 0);
    CHECK(r1 == (8 * 1705 + 2559) / 2560 + 1);
    mv_footprint(800, 808, 1705, 2560, 1, r0, r1);
    CHECK(r0 == 800 * 1705 / 2560 - 1);
    CHECK(r1 > r0 + 5);
    CHECK(r1 - r0 <= 10);
    mv_footprint(2552, 2560, 1705, 2560, 1, r0, r1);  // the last block ends at the image
    CHECK(r1 == 1705);
    CHECK(r0 < r1);
    mv_footprint(0, 8, 8, 8, 1, r0, r1);  // 1:1
    CHECK(r0 == 0);
    CHECK(r1 == 8);
    for (int x = 0; x < 2560; x += 8) {  // never empty, never outside, the whole output is covered
        mv_footprint(x, std::min(x + 8, 2560), 1705, 2560, 1, r0, r1);
        CHECK(r0 >= 0);
        CHECK(r1 <= 1705);
        CHECK(r1 > r0);
        CHECK(r1 - r0 < 64);  // the shader's sample index has 12 bits for a footprint of up to 64 x 64
    }
}

TEST_CASE("tw mv: the block takes the largest-magnitude vector, the later sample on a tie") {
    const float vx[] = {1, 0, -3, 2, 0};
    const float vy[] = {0, 1, 0, 2, 0};
    CHECK(mv_pick_max(vx, vy, 5) == 2);  // |(-3,0)|^2 = 9 beats |(2,2)|^2 = 8
    const float tx[] = {3, 0, -3};
    const float ty[] = {0, 3, 0};
    CHECK(mv_pick_max(tx, ty, 3) == 2);  // a three-way tie: the last
    const float zx[] = {0, 0}, zy[] = {0, 0};
    CHECK(mv_pick_max(zx, zy, 2) == 1);  // all zero: any, the later (the vector is zero either way)
    const float nx[] = {NAN, 1}, ny[] = {0, 0};
    CHECK(mv_pick_max(nx, ny, 2) == 1);  // a NaN texel counts as no motion
    const float ix[] = {INFINITY, 0.5f}, iy[] = {0, 0};
    CHECK(mv_pick_max(ix, iy, 2) == 1);
}

TEST_CASE("tw mv: the sort key orders by magnitude, then index, and saturates") {
    CHECK(mv_key(4.0f, 0) > mv_key(1.0f, 4095));
    CHECK(mv_key(4.0f, 7) > mv_key(4.0f, 6));
    CHECK(mv_key(1e12f, 5) == (1048575u << 12 | 5u));  // saturated, the index still in the low 12 bits
    CHECK(mv_key(0.0f, 0) == 0u);
    CHECK((mv_key(100.0f, 300) & 4095u) == 300u);
}

TEST_CASE("tw mv: the stored pixel vector is rounded and clamped") {
    CHECK(mv_to_px(0.4f) == 0);
    CHECK(mv_to_px(0.5f) == 1);
    CHECK(mv_to_px(-0.4f) == 0);
    CHECK(mv_to_px(-1.6f) == -2);
    CHECK(mv_to_px(1e9f) == 511);
    CHECK(mv_to_px(-1e9f) == -511);
}

TEST_CASE("tw mv: what to do with a source frame's motion") {
    // (mode, usable, has_mv, flags, prev_had, prev_frame, frame)
    CHECK(mv_decide(MvMode::Auto, true, true, 0, true, 9, 10).use == MvUse::Use);
    CHECK(mv_decide(MvMode::On, true, true, 0, true, 9, 10).use == MvUse::Use);
    CHECK(mv_decide(MvMode::Off, true, true, 0, true, 9, 10).use == MvUse::Me);
    CHECK(mv_decide(MvMode::Auto, false, true, 0, true, 9, 10).use == MvUse::Me);  // not importable: v1 behaviour
    // no motion with the frame: auto falls back to ME, on holds
    CHECK(mv_decide(MvMode::Auto, true, false, 0, true, 9, 10).use == MvUse::Me);
    CHECK(mv_decide(MvMode::On, true, false, 0, true, 9, 10).use == MvUse::Hold);
    // RESET: hold in both (no honest midpoint of two scenes), whatever else is true
    CHECK(mv_decide(MvMode::Auto, true, true, 1, true, 9, 10).use == MvUse::Hold);
    CHECK(mv_decide(MvMode::On, true, true, 1 | 2 | 4, true, 9, 10).use == MvUse::Hold);
    CHECK(mv_decide(MvMode::Auto, true, true, 2 | 4, true, 9, 10).use == MvUse::Use);  // the other flags are not reasons to refuse
    // frame gaps: the vectors point at a frame the viewer does not hold as "previous"
    CHECK(mv_decide(MvMode::Auto, true, true, 0, true, 9, 11).use == MvUse::Me);
    CHECK(mv_decide(MvMode::On, true, true, 0, true, 9, 11).use == MvUse::Hold);
    CHECK(mv_decide(MvMode::Auto, true, true, 0, true, 9, 9).use == MvUse::Me);   // a repeat
    CHECK(mv_decide(MvMode::Auto, true, true, 0, true, 9, 3).use == MvUse::Me);   // the shim's counter restarted
    CHECK(mv_decide(MvMode::Auto, true, true, 0, false, 0, 10).use == MvUse::Me);  // the previous source frame had no tap
    CHECK(mv_decide(MvMode::Auto, true, true, 0, true, UINT32_MAX, 0).use == MvUse::Use);  // the counter wrapping is still "+1"
}

TEST_CASE("tw mv: mean vector length from the shader's counters") {
    CHECK(mv_mean_px(0, 0) == 0.0);
    CHECK(mv_mean_px(16 * 10, 1) == doctest::Approx(10.0));
    CHECK(mv_mean_px(16ull * 30 + 16ull * 10, 2) == doctest::Approx(20.0));
}
