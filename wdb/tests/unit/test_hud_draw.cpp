// HUD-2 pure parts: colour encoding (src/layer/hud/color.h), the overlay layout, placement, the glyph batch and the frame
// statistics (src/layer/hud/layout.h), and the WDB_HUD values that decide drawing.
#include "doctest/doctest.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <limits>
#include <thread>
#include <cstdint>
#include <string>
#include <vector>

#include "common/config.h"
#include "layer/hud/color.h"
#include "layer/hud/layout.h"
#include "layer/hud/parse.h"
#include "layer/hud/seqlock.h"

using namespace wdb;
using namespace wdb::hud;

namespace {

// The grid as text; the missing-value glyph is shown as U+2014 and a frame-owner strip cell as '#', so the goldens read
// like the screen.
std::vector<std::string> text(const layout::Grid& g) {
    std::vector<std::string> out;
    for (const std::string& l : layout::lines(g)) {
        std::string s;
        for (char c : l)
            s += c == static_cast<char>(layout::kDash)          ? std::string("\xE2\x80\x94")
                 : c == static_cast<char>(layout::kStripGlyph) ? std::string("#")
                                                               : std::string(1, c);
        while (!s.empty() && s.back() == ' ') s.pop_back();
        out.push_back(s);
    }
    return out;
}

layout::GpuView gpu(char label) {
    layout::GpuView v;
    v.label = label;
    v.busy = 91;
    v.gfx_act = 87;
    v.umc_act = 34;
    v.sclk_mhz = 2510;
    v.mclk_mhz = 1258;
    v.vram_used_mib = 4096;
    v.vram_total_mib = 16368;
    v.t_edge_c = 54;
    v.t_junc_c = 70;
    v.t_mem_c = 66;
    v.power_w = 230;
    v.fan_rpm = 1600;
    v.proc_gfx_pct = 12.4;
    v.proc_cmp_pct = 0;
    v.proc_vram_mib = 1024;
    return v;
}

layout::View mirror_view() {
    layout::View v;
    v.dev_index = 0;
    v.mirror = true;
    v.topo = "SameShared";
    v.b_exec = "full";
    v.host_rung = "shadow";
    v.dirty = "fullcopy";
    v.b_state = "healthy";
    v.degrade_events = 0;
    v.b_lag_p50_us = 120;
    v.b_lag_p99_us = 450;
    v.budget_pct = 50;
    v.gpu_count = 2;
    v.gpu[0] = gpu('A');
    v.gpu[1] = gpu('B');
    v.gpu[1].proc_alias = true;
    v.fps = 60.0;
    v.frame_ms = 16.7;
    return v;
}

// AFR on, pattern ab: the last 50 frames alternate, the newest (strip[kStripMax - 1]) was B's.
layout::View afr_view() {
    layout::View v = mirror_view();
    layout::AfrView& a = v.afr;
    a.shown = true;
    a.known = true;
    a.on = true;
    a.off_reason = "none";
    a.pattern = "ab";
    a.exec = "owner";
    a.fps_a = 30.1;
    a.fps_b = 29.9;
    a.handover_p50_ms = 1.024;
    a.handover_p99_ms = 4.096;
    a.handover_fail = 0;
    a.skip_a_pct = 49.6;
    a.skip_b_pct = 50.4;
    for (uint32_t i = layout::kStripMax - 50; i < layout::kStripMax; ++i) a.strip[i] = (i % 2) ? layout::kOwnerB : layout::kOwnerA;
    return v;
}

layout::View recon_view() {
    layout::View v;
    v.dev_index = 1;
    v.mirror = false;
    v.budget_pct = 100;
    v.gpu_count = 1;
    v.gpu[0] = gpu('A');
    v.fps = 144.0;
    v.frame_ms = 6.94;
    return v;
}

}  // namespace

// ---- colour ----------------------------------------------------------------------------------------------------------

TEST_CASE("hud draw: colour mode from the swapchain format and colour space") {
    CHECK(decide_color(VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR).mode == ColorMode::Unorm);
    CHECK(decide_color(VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR).mode == ColorMode::Unorm);
    CHECK(decide_color(VK_FORMAT_B8G8R8A8_SRGB, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR).mode == ColorMode::Srgb);
    CHECK(decide_color(VK_FORMAT_R8G8B8A8_SRGB, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR).mode == ColorMode::Srgb);
    CHECK(decide_color(VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_COLOR_SPACE_HDR10_ST2084_EXT).mode == ColorMode::Pq);
    CHECK(decide_color(VK_FORMAT_A2R10G10B10_UNORM_PACK32, VK_COLOR_SPACE_HDR10_ST2084_EXT).mode == ColorMode::Pq);
    CHECK(decide_color(VK_FORMAT_R16G16B16A16_SFLOAT, VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT).mode == ColorMode::Scrgb);
    for (const ColorDecision& d : {decide_color(VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR),
                                   decide_color(VK_FORMAT_B8G8R8A8_SRGB, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)})
        CHECK_FALSE(d.unknown_cs);
    // Any other colour space: unorm (sRGB-encoded values), flagged so the caller logs it once.
    const ColorDecision o = decide_color(VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_DISPLAY_P3_NONLINEAR_EXT);
    CHECK(o.mode == ColorMode::Unorm);
    CHECK(o.unknown_cs);
    const ColorDecision o2 = decide_color(VK_FORMAT_R16G16B16A16_SFLOAT, VK_COLOR_SPACE_HDR10_ST2084_EXT);
    CHECK(o2.mode == ColorMode::Unorm);
    CHECK(o2.unknown_cs);
    CHECK(std::string(to_string(ColorMode::Unorm)) == "unorm");
    CHECK(std::string(to_string(ColorMode::Srgb)) == "srgb");
    CHECK(std::string(to_string(ColorMode::Pq)) == "pq");
    CHECK(std::string(to_string(ColorMode::Scrgb)) == "scrgb");
}

TEST_CASE("hud draw: pow_pos (no libm in the layer) matches std::pow") {
    const double xs[] = {1e-12, 1e-6, 0.001, 0.0031308, 0.02, 0.04045, 0.1, 0.5, 0.58, 0.9999, 1.0, 1.5, 2.0, 37.5, 1e6};
    const double ys[] = {0.0, 0.1593017578125, 1.0 / 78.84375, 1.0 / 2.4, 0.5, 1.0, 2.4, 6.277394636015326, 78.84375};
    for (double x : xs) {
        for (double y : ys) {
            const double want = std::pow(x, y);
            if (want < 1e-300 || want > 1e300) continue;
            CAPTURE(x);
            CAPTURE(y);
            CHECK(std::fabs(pow_pos(x, y) - want) <= 1e-12 * want);
        }
    }
    CHECK(pow_pos(0.0, 2.4) == 0.0);
    CHECK(pow_pos(-1.0, 2.4) == 0.0);
}

TEST_CASE("hud draw: pow_pos is defined for NaN, infinities and x <= 0") {
    const double inf = std::numeric_limits<double>::infinity(), nan = std::numeric_limits<double>::quiet_NaN();
    CHECK(pow_pos(nan, 2.0) == 0.0);
    CHECK(pow_pos(2.0, nan) == 0.0);
    CHECK(pow_pos(nan, nan) == 0.0);
    CHECK(pow_pos(nan, 0.0) == 0.0);  // NaN wins over y == 0
    CHECK(pow_pos(-inf, 2.0) == 0.0);
    CHECK(pow_pos(-0.0, 2.0) == 0.0);
    CHECK(pow_pos(-2.0, 0.5) == 0.0);
    CHECK(pow_pos(0.0, 0.0) == 1.0);
    CHECK(pow_pos(inf, 2.0) == inf);
    CHECK(pow_pos(inf, -2.0) == 0.0);
    CHECK(pow_pos(inf, 0.0) == 1.0);
    CHECK(pow_pos(2.0, inf) == inf);
    CHECK(pow_pos(0.5, inf) == 0.0);
    CHECK(pow_pos(1.0, inf) == 1.0);
    CHECK(pow_pos(2.0, -inf) == 0.0);
    CHECK(pow_pos(0.5, -inf) == inf);
    CHECK(pow_pos(1e300, 2.0) == inf);  // overflow
    CHECK(pow_pos(1e-300, 2.0) == 0.0);  // underflow
    CHECK(pow_pos(4.9e-324, 0.5) == doctest::Approx(std::pow(4.9e-324, 0.5)).epsilon(1e-12));  // subnormal x
    // The colour functions stay in range for any input.
    CHECK(srgb_to_linear(nan) >= 0.0);
    CHECK(pq_from_nits(inf) == doctest::Approx(1.0));
    CHECK(nits_from_pq(nan) >= 0.0);
}

TEST_CASE("hud draw: sRGB transfer function round trip") {
    CHECK(srgb_to_linear(0.0) == doctest::Approx(0.0));
    CHECK(srgb_to_linear(1.0) == doctest::Approx(1.0));
    CHECK(srgb_to_linear(0.5) == doctest::Approx(0.214041).epsilon(1e-5));
    CHECK(srgb_to_linear(0.04) == doctest::Approx(0.04 / 12.92));  // linear segment
    for (int i = 0; i <= 255; ++i) {
        const double v = i / 255.0;
        CHECK(linear_to_srgb(srgb_to_linear(v)) == doctest::Approx(v).epsilon(1e-9));
    }
}

TEST_CASE("hud draw: PQ (SMPTE ST 2084) and BT.709 -> BT.2020") {
    CHECK(pq_from_nits(0.0) == doctest::Approx(7.3e-7).epsilon(0.05));  // c1^m2: PQ has a tiny non-zero floor
    CHECK(pq_from_nits(10000.0) == doctest::Approx(1.0));
    CHECK(pq_from_nits(100.0) == doctest::Approx(0.5081).epsilon(1e-3));
    CHECK(pq_from_nits(kUiWhiteNits) == doctest::Approx(0.58).epsilon(0.01));
    for (double n : {0.5, 10.0, 200.0, 1000.0, 4000.0}) CHECK(nits_from_pq(pq_from_nits(n)) == doctest::Approx(n).epsilon(1e-6));
    double w[3], o[3];
    const double white[3] = {1, 1, 1};
    bt709_to_bt2020(white, w);  // white stays white
    for (double c : w) CHECK(c == doctest::Approx(1.0).epsilon(1e-4));
    const double red[3] = {1, 0, 0};
    bt709_to_bt2020(red, o);
    CHECK(o[0] == doctest::Approx(0.6274).epsilon(1e-3));
    CHECK(o[1] == doctest::Approx(0.0691).epsilon(1e-3));
    CHECK(o[2] == doctest::Approx(0.0164).epsilon(1e-2));
}

TEST_CASE("hud draw: palette encoding per colour mode") {
    // White text in each mode.
    const Rgba un = encode_color(255, 255, 255, 1.0f, ColorMode::Unorm);
    const Rgba sr = encode_color(255, 255, 255, 1.0f, ColorMode::Srgb);
    const Rgba pq = encode_color(255, 255, 255, 1.0f, ColorMode::Pq);
    const Rgba sc = encode_color(255, 255, 255, 1.0f, ColorMode::Scrgb);
    for (int i = 0; i < 3; ++i) {
        CHECK(un.v[i] == doctest::Approx(1.0));
        CHECK(sr.v[i] == doctest::Approx(1.0));
        CHECK(pq.v[i] == doctest::Approx(pq_from_nits(200.0)).epsilon(1e-4));
        CHECK(pq.v[i] == doctest::Approx(0.58).epsilon(0.01));
        CHECK(sc.v[i] == doctest::Approx(2.5));
    }
    // Mid grey: unorm keeps the sRGB code value, srgb and scrgb are linear.
    const Rgba ug = encode_color(128, 128, 128, 1.0f, ColorMode::Unorm);
    const Rgba sg = encode_color(128, 128, 128, 1.0f, ColorMode::Srgb);
    const Rgba cg = encode_color(128, 128, 128, 1.0f, ColorMode::Scrgb);
    CHECK(ug.v[0] == doctest::Approx(128 / 255.0));
    CHECK(sg.v[0] == doctest::Approx(srgb_to_linear(128 / 255.0)));
    CHECK(cg.v[0] == doctest::Approx(2.5 * srgb_to_linear(128 / 255.0)));
    // Alpha passes through; black is 0 in every mode but PQ's floor.
    const Rgba bg = encode_color(0, 0, 0, 0.6f, ColorMode::Unorm);
    CHECK(bg.v[3] == doctest::Approx(0.6));
    CHECK(bg.v[0] == doctest::Approx(0.0));
    Rgba pal[kPaletteSize];
    encode_palette(ColorMode::Unorm, pal);
    CHECK(pal[layout::kWhite].v[0] == doctest::Approx(1.0));
    CHECK(pal[layout::kBg].v[3] < 1.0f);
    CHECK(sizeof(Rgba) * kPaletteSize + 8 <= 128);  // palette + extent scale fit the push-constant minimum
}

// ---- layout ----------------------------------------------------------------------------------------------------------

TEST_CASE("hud draw: full layout, mirror (golden)") {
    const layout::Grid g = layout::build(mirror_view(), Mode::Full);
    const std::vector<std::string> want = {
        "WDB mirror D0               60.0 fps 16.7 ms",
        "               A             B",
        "busy %         91            91",
        "gfx/umc %      87/34         87/34",
        "sclk/mclk MHz  2510/1258     2510/1258",
        "vram GiB       4.0/16.0      4.0/16.0",
        "edge/jct/mem C 54/70/66      54/70/66",
        "power W        230           230",
        "fan rpm        1600          1600",
        "proc gfx/cmp % 12/0          =A",
        "proc vram GiB  1.0           =A",
        "topo SameShared b_exec full",
        "host shadow dirty fullcopy",
        "B healthy lag 120/450 us",
        "degrade 0 budget 50%",
    };
    CHECK(g.cols == 44);
    CHECK(g.rows == 15);
    CHECK(text(g) == want);
}

TEST_CASE("hud draw: full layout, recon, missing values show the dash glyph") {
    layout::View v = recon_view();
    v.gpu[0].gfx_act = layout::kNone;
    v.gpu[0].t_mem_c = layout::kNone;
    v.gpu[0].proc_gfx_pct = layout::kNone;
    v.gpu[0].proc_cmp_pct = layout::kNone;
    v.gpu[0].proc_vram_mib = layout::kNone;
    v.gpu[0].fan_rpm = layout::kNone;
    v.fps = layout::kNone;
    v.frame_ms = layout::kNone;
    const layout::Grid g = layout::build(v, Mode::Full);
    const std::vector<std::string> want = {
        "WDB recon D1                      \xE2\x80\x94 fps \xE2\x80\x94 ms",
        "               A",
        "busy %         91",
        "gfx/umc %      \xE2\x80\x94" "/34",
        "sclk/mclk MHz  2510/1258",
        "vram GiB       4.0/16.0",
        "edge/jct/mem C 54/70/\xE2\x80\x94",
        "power W        230",
        "fan rpm        \xE2\x80\x94",
        "proc gfx/cmp % \xE2\x80\x94/\xE2\x80\x94",
        "proc vram GiB  \xE2\x80\x94",
        "recon budget 100%",
    };
    CHECK(g.cols == 44);
    CHECK(g.rows == 12);
    CHECK(text(g) == want);
}

TEST_CASE("hud draw: compact layout (golden, three lines, fixed width)") {
    const layout::Grid m = layout::build(mirror_view(), Mode::Compact);
    const std::vector<std::string> want_m = {
        "A  91% 2510MHz  70C 230W  4.0G",
        "B  91% 2510MHz  70C 230W  4.0G",
        " 60.0fps  16.7ms healthy",
    };
    CHECK(m.rows == 3);
    CHECK(m.cols == 30);
    CHECK(text(m) == want_m);
    layout::View r = recon_view();
    r.gpu[0].busy = 100;
    r.gpu[0].t_junc_c = layout::kNone;
    const layout::Grid g = layout::build(r, Mode::Compact);
    const std::vector<std::string> want_r = {
        "A 100% 2510MHz   \xE2\x80\x94" "C 230W  4.0G",
        "recon budget 100%",
        "144.0fps   6.9ms",
    };
    CHECK(g.rows == 3);
    CHECK(g.cols == 30);
    CHECK(text(g) == want_r);
    // Values change, the panel does not.
    r.gpu[0].busy = 7;
    r.gpu[0].sclk_mhz = 500;
    CHECK(layout::build(r, Mode::Compact).cols == 30);
}

TEST_CASE("hud draw: colours (labels grey, values white, B state and junction temperature coloured)") {
    layout::View v = mirror_view();
    v.b_state = "degraded";
    v.gpu[0].t_junc_c = 101;
    const layout::Grid g = layout::build(v, Mode::Full);
    auto at = [&](uint32_t r, uint32_t c) { return g.cells[r * g.cols + c]; };
    CHECK(at(2, 0).color == layout::kGrey);   // "busy %"
    CHECK(at(2, 15).color == layout::kWhite);  // 91
    CHECK(at(1, 15).color == layout::kCyan);   // column header A
    CHECK(at(6, 15).color == layout::kYellow); // 54/101/66 (junction >= 95)
    CHECK(at(13, 2).color == layout::kYellow); // "degraded"
    v.gpu[0].t_junc_c = 106;
    v.b_state = "lost";
    const layout::Grid g2 = layout::build(v, Mode::Full);
    CHECK(g2.cells[6 * g2.cols + 15].color == layout::kRed);
    CHECK(g2.cells[13 * g2.cols + 2].color == layout::kRed);
    v.b_state = "healthy";
    CHECK(layout::build(v, Mode::Full).cells[13 * 44 + 2].color == layout::kGreen);
}

TEST_CASE("hud draw: the panel's size does not depend on the values (no re-record per sampler period)") {
    // Every value as wide as it gets (fps past 999.9, 5-digit clocks, 4-digit temperatures and power, huge VRAM, a long
    // B state) against the ordinary snapshot: same cells, same rectangle, in both modes and both device kinds.
    for (int mirror = 0; mirror < 2; ++mirror) {
        layout::View small = mirror ? mirror_view() : recon_view();
        layout::View big = small;
        big.fps = 12345.6;
        big.frame_ms = 1234.5;
        big.b_state = "degraded_b_lag_timeout";
        big.b_lag_p50_us = 123456789;
        big.b_lag_p99_us = 987654321;
        big.degrade_events = 99999;
        for (int k = 0; k < big.gpu_count; ++k) {
            big.gpu[k].busy = 100;
            big.gpu[k].sclk_mhz = 99999;
            big.gpu[k].mclk_mhz = 99999;
            big.gpu[k].t_junc_c = 1234;
            big.gpu[k].t_edge_c = 1234;
            big.gpu[k].t_mem_c = 1234;
            big.gpu[k].power_w = 12345;
            big.gpu[k].fan_rpm = 123456;
            big.gpu[k].vram_used_mib = 1e7;
            big.gpu[k].vram_total_mib = 1e7;
        }
        for (Mode m : {Mode::Full, Mode::Compact}) {
            CAPTURE(mirror);
            CAPTURE(static_cast<int>(m));
            const layout::Grid a = layout::build(small, m), b = layout::build(big, m);
            CHECK(a.cols == b.cols);
            CHECK(a.rows == b.rows);
            const layout::Rect ra = layout::place(2560, 1440, a.cols, a.rows, Pos{}, 0);
            const layout::Rect rb = layout::place(2560, 1440, b.cols, b.rows, Pos{}, 0);
            CHECK(ra.x == rb.x);
            CHECK(ra.y == rb.y);
            CHECK(ra.w == rb.w);
            CHECK(ra.h == rb.h);
        }
    }
    // Overflowing compact fields saturate rather than widen.
    layout::View big = recon_view();
    big.fps = 12345.6;
    big.gpu[0].sclk_mhz = 99999;
    const std::vector<std::string> l = layout::lines(layout::build(big, Mode::Compact));
    CHECK(l[0].find(">999MHz") != std::string::npos);
    CHECK(l.back().find(">9999fps") != std::string::npos);
}

TEST_CASE("hud draw: placement and extents (2560x1440 scale 2, 1280x720)") {
    CHECK(layout::auto_scale(720) == 1);
    CHECK(layout::auto_scale(1080) == 2);
    CHECK(layout::auto_scale(1440) == 2);
    CHECK(layout::auto_scale(2160) == 3);
    CHECK(layout::auto_scale(4320) == 4);
    CHECK(layout::auto_scale(360) == 1);
    Pos tr;  // top-right (default)
    layout::Rect r = layout::place(2560, 1440, 44, 15, tr, 0);
    CHECK(r.scale == 2);
    CHECK(r.w == 704);
    CHECK(r.h == 300);
    CHECK(r.x == 2560 - 16 - 704);
    CHECK(r.y == 16);
    r = layout::place(2560, 1440, 44, 15, tr, 2);
    CHECK(r.x == 1840);
    r = layout::place(1280, 720, 44, 15, tr, 0);
    CHECK(r.scale == 1);
    CHECK(r.w == 352);
    CHECK(r.h == 150);
    CHECK(r.x == 1280 - 8 - 352);
    CHECK(r.y == 8);
    Pos bl;
    bl.anchor = Anchor::BottomLeft;
    r = layout::place(1280, 720, 30, 3, bl, 0);
    CHECK(r.x == 8);
    CHECK(r.y == 720 - 8 - 30);
    Pos br;
    br.anchor = Anchor::BottomRight;
    r = layout::place(2560, 1440, 30, 3, br, 3);
    CHECK(r.x == 2560 - 24 - 720);
    CHECK(r.y == 1440 - 24 - 90);
    Pos tl;
    tl.anchor = Anchor::TopLeft;
    r = layout::place(2560, 1440, 30, 3, tl, 4);
    CHECK(r.x == 32);
    CHECK(r.y == 32);
    Pos xy;
    xy.anchor = Anchor::Xy;
    xy.x = 100;
    xy.y = 50;
    r = layout::place(1280, 720, 30, 3, xy, 1);
    CHECK(r.x == 100);
    CHECK(r.y == 50);
    xy.x = 5000;  // kept inside the image
    xy.y = 5000;
    r = layout::place(1280, 720, 30, 3, xy, 1);
    CHECK(r.x == 1280 - 240);
    CHECK(r.y == 720 - 30);
    r = layout::place(200, 100, 44, 15, tr, 1);  // larger than the image: pinned to the origin
    CHECK(r.x == 0);
    CHECK(r.y == 0);
}

TEST_CASE("hud draw: glyph batch") {
    const layout::Grid g = layout::build(mirror_view(), Mode::Full);
    Pos p;
    p.anchor = Anchor::BottomLeft;
    layout::Batch b;
    layout::encode(g, p, 3, &b);
    CHECK(b.count == 44 * 15);  // every cell, spaces too: the panel background is one solid rectangle
    CHECK(b.cols == 44);
    CHECK(b.rows == 15);
    CHECK(b.anchor == static_cast<uint8_t>(Anchor::BottomLeft));
    CHECK(b.scale == 3);
    CHECK(layout::batch_bytes(b) == layout::kBatchHeaderBytes + 4 * b.count);
    CHECK(layout::batch_bytes(b) <= layout::kSliceBytes - layout::kSliceGlyphOffset + layout::kBatchHeaderBytes);
    // Glyph 0 is 'W' at (0, 0) in cyan (the title).
    const uint32_t g0 = b.glyph[0];
    CHECK((g0 & 0xFFu) == 0);
    CHECK(((g0 >> 8) & 0x3Fu) == 0);
    CHECK(((g0 >> 14) & 0x7Fu) == 'W');
    CHECK(((g0 >> 21) & 0xFu) == layout::kCyan);
    CHECK(layout::pack_glyph(43, 14, 0x7F, layout::kRed) == (43u | (14u << 8) | (0x7Fu << 14) | (uint32_t{layout::kRed} << 21)));
    static_assert(layout::kMaxGlyphs * 4 + layout::kSliceGlyphOffset <= layout::kSliceBytes, "glyphs fit the 16 KiB slice");
}

TEST_CASE("hud draw: frame statistics from the present ring") {
    std::vector<uint64_t> ts;
    const uint64_t ms = 1000000;
    for (int i = 0; i < 61; ++i) ts.push_back(10000 * ms + static_cast<uint64_t>(i) * 16 * ms + static_cast<uint64_t>(i % 2) * ms / 2);  // ~16 ms frames
    const layout::FrameStats f = layout::frame_stats(ts.data(), ts.size(), 10000 * ms + 60 * 16 * ms, 1000 * ms);
    CHECK(f.frames >= 60);
    CHECK(f.fps == doctest::Approx(62.5).epsilon(0.02));
    CHECK(f.frame_ms == doctest::Approx(16.0).epsilon(0.02));
    CHECK(f.frame_p99_ms == doctest::Approx(16.5).epsilon(0.02));
    // Out-of-window and empty (zero) ring entries are ignored; fewer than two frames give no rate.
    std::vector<uint64_t> few = {0, 0, 5 * ms};
    const layout::FrameStats n = layout::frame_stats(few.data(), few.size(), 6 * ms, 1000 * ms);
    CHECK(std::isnan(n.fps));
    CHECK(std::isnan(n.frame_ms));
    std::vector<uint32_t> cost = {10, 20, 30, 40, 1000};
    CHECK(layout::percentile(cost, 50) == 30);
    CHECK(layout::percentile(cost, 99) == 1000);
    CHECK(layout::percentile({}, 99) == 0);
    // Nearest rank: ceil(p * n / 100), integer only.
    std::vector<uint32_t> hundred;
    for (uint32_t i = 1; i <= 100; ++i) hundred.push_back(i);
    CHECK(layout::percentile(hundred, 99) == 99);
    CHECK(layout::percentile(hundred, 50) == 50);
    CHECK(layout::percentile(hundred, 100) == 100);
    CHECK(layout::percentile({7, 8, 9, 10}, 50) == 8);
    CHECK(layout::percentile({7, 8, 9, 10}, 1) == 7);
    CHECK(layout::percentile({7, 8, 9, 10, 11}, 99) == 11);
}

// ---- AFR: the AFR lines and the frame-owner strip -----------------------------------------------------------------------

TEST_CASE("hud draw: full layout, afr (golden: four AFR lines and the strip at the bottom)") {
    const layout::Grid g = layout::build(afr_view(), Mode::Full);
    const std::vector<std::string> want = {
        "WDB afr D0                  60.0 fps 16.7 ms",
        "               A             B",
        "busy %         91            91",
        "gfx/umc %      87/34         87/34",
        "sclk/mclk MHz  2510/1258     2510/1258",
        "vram GiB       4.0/16.0      4.0/16.0",
        "edge/jct/mem C 54/70/66      54/70/66",
        "power W        230           230",
        "fan rpm        1600          1600",
        "proc gfx/cmp % 12/0          =A",
        "proc vram GiB  1.0           =A",
        "topo SameShared b_exec full",
        "host shadow dirty fullcopy",
        "B healthy lag 120/450 us",
        "degrade 0 budget 50%",
        "AFR on pattern ab exec owner",
        "fps A 30.1 B 29.9",
        "handover 1.02/4.10 ms fail 0",
        "cb skip A 50% B 50%",
        std::string(44, '#'),
    };
    CHECK(g.cols == 44);
    CHECK(g.rows == 20);
    CHECK(text(g) == want);
    // Not afr: no AFR lines, no strip (the mirror golden above is unchanged).
    CHECK(layout::build(mirror_view(), Mode::Full).rows == 15);
}

TEST_CASE("hud draw: compact layout, afr (golden: one AFR line and the strip)") {
    const layout::Grid g = layout::build(afr_view(), Mode::Compact);
    const std::vector<std::string> want = {
        "A  91% 2510MHz  70C 230W  4.0G",
        "B  91% 2510MHz  70C 230W  4.0G",
        " 60.0fps  16.7ms healthy",
        "AFR on A 30 B 30 ho  4.10ms",
        std::string(30, '#'),
    };
    CHECK(g.cols == 30);
    CHECK(g.rows == 5);
    CHECK(text(g) == want);
    // Off: the reason instead of the rates; the strip stays (the pattern's B frames that A took show in it).
    layout::View off = afr_view();
    off.afr.on = false;
    off.afr.off_reason = "handover";
    const std::vector<std::string> l = text(layout::build(off, Mode::Compact));
    CHECK(l[3] == "AFR off handover");
    const std::vector<std::string> f = text(layout::build(off, Mode::Full));
    CHECK(f[15] == "AFR off handover pattern ab exec owner");
    CHECK(std::string(layout::afr_state_field(off.afr)) == "off");
    CHECK(std::string(layout::afr_reason_field(off.afr)) == "handover");
    CHECK(std::string(layout::afr_state_field(afr_view().afr)) == "on");
    CHECK(std::string(layout::afr_reason_field(afr_view().afr)) == "none");
    // Nothing known yet: dashes, same rows.
    layout::View unknown = mirror_view();
    unknown.afr.shown = true;
    const layout::Grid u = layout::build(unknown, Mode::Full);
    CHECK(u.rows == 20);
    CHECK(text(u)[16] == "fps A \xE2\x80\x94 B \xE2\x80\x94");
    CHECK(text(u)[19].empty());  // no frame yet: an empty strip (background only)
    // No AFR state on the device: neither on nor off (HUD_LAYER afr=- afr_off_reason=-, docs/HUD.md).
    CHECK(text(u)[15] == "AFR - pattern - exec -");
    CHECK(text(layout::build(unknown, Mode::Compact))[3] == "AFR -");
    CHECK(std::string(layout::afr_state_field(unknown.afr)) == "-");
    CHECK(std::string(layout::afr_reason_field(unknown.afr)) == "-");
}

TEST_CASE("hud draw: the frame-owner strip (colours, newest at the right, empty cells)") {
    layout::View v = afr_view();
    v.afr.strip[layout::kStripMax - 1] = layout::kOwnerForcedA;  // the newest: a B frame that A had to take
    v.afr.strip[layout::kStripMax - 2] = layout::kOwnerB;
    v.afr.strip[layout::kStripMax - 3] = layout::kOwnerA;
    for (uint32_t i = 0; i < layout::kStripMax - 40; ++i) v.afr.strip[i] = layout::kOwnerNone;  // only 40 frames so far
    for (Mode m : {Mode::Full, Mode::Compact}) {
        CAPTURE(static_cast<int>(m));
        const layout::Grid g = layout::build(v, m);
        const uint32_t r = g.rows - 1, n = g.cols;
        auto at = [&](uint32_t c) { return g.cells[r * g.cols + c]; };
        CHECK(at(n - 1).ch == static_cast<char>(layout::kStripGlyph));
        CHECK(at(n - 1).color == layout::kYellow);
        CHECK(at(n - 2).color == layout::kGreen);
        CHECK(at(n - 3).color == layout::kCyan);
        // Alternating before that (pattern ab).
        for (uint32_t c = n - 40; c + 4 < n; ++c) CHECK(at(c).color == (at(c + 1).color == layout::kCyan ? layout::kGreen : layout::kCyan));
        // Fewer frames than cells: the oldest cells are empty (full: 44 cells, 40 frames).
        for (uint32_t c = 0; c + 40 < n; ++c) CHECK(at(c).ch == ' ');
    }
    CHECK(layout::owner_color(layout::kOwnerA) == layout::kCyan);
    CHECK(layout::owner_color(layout::kOwnerB) == layout::kGreen);
    CHECK(layout::owner_color(layout::kOwnerForcedA) == layout::kYellow);
    // The strip glyph is drawn from font slot 0x01 (shaders/hud_font.glsl), which encode keeps.
    layout::Batch b;
    layout::encode(layout::build(v, Mode::Full), Pos{}, 0, &b);
    const uint32_t last = b.glyph[b.count - 1];
    CHECK(((last >> 14) & 0x7Fu) == layout::kStripGlyph);
    CHECK(((last >> 21) & 0xFu) == layout::kYellow);
    CHECK((last & 0xFFu) == 43);
    CHECK(((last >> 8) & 0x3Fu) == 19);
}

TEST_CASE("hud draw: strip geometry (cell pixels at 1280x720 and 2560x1440, top-right)") {
    // The strip is the panel's last row: cell c of it covers x + c * 8 * scale .. + 7 * scale, y + (rows - 1) * 10 *
    // scale + scale .. + 8 * scale (the glyph's 7x8 block inside its 8x10 cell). scripts/test-hud-lavapipe.sh step 6.12
    // samples the centres of these cells.
    const layout::Grid g = layout::build(afr_view(), Mode::Full);
    layout::Rect r = layout::place(640, 360, g.cols, g.rows, Pos{}, 0);
    CHECK(r.scale == 1);
    CHECK(r.x == 640 - 8 - 352);
    CHECK(r.y == 8);
    CHECK(r.h == 200);
    const int32_t strip_y = r.y + static_cast<int32_t>((g.rows - 1) * layout::kCellH * r.scale);
    CHECK(strip_y == 198);
    r = layout::place(2560, 1440, g.cols, g.rows, Pos{}, 0);
    CHECK(r.scale == 2);
    CHECK(r.w == 704);
    CHECK(r.h == 400);
    const layout::Grid c = layout::build(afr_view(), Mode::Compact);
    r = layout::place(2560, 1440, c.cols, c.rows, Pos{}, 0);
    CHECK(r.w == 480);
    CHECK(r.h == 100);
}

TEST_CASE("hud draw: the AFR panel's size does not depend on the values or on AFR being on") {
    layout::View small = afr_view();
    layout::View big = small;
    big.afr.on = false;
    big.afr.off_reason = "no_host_mirror";
    big.afr.pattern = "abababababababababababababababab";  // 32 letters: cut at the panel's edge
    big.afr.fps_a = 123456.7;
    big.afr.fps_b = 123456.7;
    big.afr.handover_p50_ms = 99999.9;
    big.afr.handover_p99_ms = 99999.9;
    big.afr.handover_fail = 1e12;
    layout::View on_big = big;
    on_big.afr.on = true;
    for (Mode m : {Mode::Full, Mode::Compact}) {
        for (const layout::View* v : {&big, &on_big}) {
            const layout::Grid a = layout::build(small, m), b = layout::build(*v, m);
            CHECK(a.cols == b.cols);
            CHECK(a.rows == b.rows);
        }
    }
    // Compact saturates its fixed-width fields.
    const std::vector<std::string> l = text(layout::build(on_big, Mode::Compact));
    CHECK(l[3] == "AFR on A>99 B>99 ho>99999ms");
    // Failed handovers are yellow (the last cell of the handover line).
    auto fail_color = [](const layout::Grid& g) {
        const uint32_t r = 17;
        uint32_t c = g.cols - 1;
        while (c > 0 && g.cells[r * g.cols + c].ch == ' ') --c;
        return g.cells[r * g.cols + c].color;
    };
    CHECK(fail_color(layout::build(big, Mode::Full)) == layout::kYellow);
    CHECK(fail_color(layout::build(small, Mode::Full)) == layout::kWhite);
}

TEST_CASE("hud draw: strip_from_ring (newest last, laps, claimed but unwritten slots)") {
    uint16_t ring[layout::kOwnerRing] = {};
    uint64_t total = 0;
    auto note = [&](uint8_t o) {
        ring[total % layout::kOwnerRing] = layout::owner_entry(total, o);
        ++total;
    };
    uint8_t out[8];
    layout::strip_from_ring(ring, total, 8, out);
    for (uint8_t o : out) CHECK(o == layout::kOwnerNone);
    note(layout::kOwnerA);
    note(layout::kOwnerB);
    note(layout::kOwnerForcedA);
    layout::strip_from_ring(ring, total, 8, out);
    const uint8_t want3[8] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, layout::kOwnerA, layout::kOwnerB, layout::kOwnerForcedA};
    for (int i = 0; i < 8; ++i) CHECK(out[i] == want3[i]);
    // Many laps later (pattern ab), the last 8 alternate and end with the newest.
    for (int i = 0; i < 1000; ++i) note(static_cast<uint8_t>(total % 2));
    layout::strip_from_ring(ring, total, 8, out);
    for (int i = 0; i < 8; ++i) CHECK(out[i] == static_cast<uint8_t>((total - 8 + static_cast<uint64_t>(i)) % 2));
    // A slot claimed (the counter moved) but not written yet still holds the previous lap: shown as no frame.
    ++total;
    layout::strip_from_ring(ring, total, 8, out);
    CHECK(out[7] == layout::kOwnerNone);
    CHECK(out[6] == static_cast<uint8_t>((total - 2) % 2));
    // Never more than the ring holds; values the strip does not know are no frame.
    uint8_t wide[200];
    layout::strip_from_ring(ring, total, 200, wide);
    for (int i = 0; i < 200 - static_cast<int>(layout::kOwnerRing); ++i) CHECK(wide[i] == layout::kOwnerNone);
    ring[(total - 2) % layout::kOwnerRing] = layout::owner_entry(total - 2, 7);
    layout::strip_from_ring(ring, total, 8, out);
    CHECK(out[6] == layout::kOwnerNone);
}

TEST_CASE("hud draw: AFR rates over about a second of cumulative counters") {
    const uint64_t ms = 1000000;
    layout::CounterWindow w;
    uint64_t dt = 0, dv[layout::kRateCounters] = {};
    CHECK_FALSE(w.delta(&dt, dv));
    // 100 ms samples, 3 frames each on A and B per sample (60 fps total), A skips 1 of 2 command buffers.
    for (uint64_t k = 0; k <= 30; ++k) {
        const uint64_t v[layout::kRateCounters] = {3 * k, 3 * k, 2 * k, 2 * k, 2 * k, 2 * k};
        w.add(k * 100 * ms, v, 1000 * ms);
    }
    REQUIRE(w.delta(&dt, dv));
    CHECK(dt == 1000 * ms);  // the newest sample at least 1 s old is the reference
    CHECK(dv[0] == 30);
    CHECK(static_cast<double>(dv[0]) * 1e9 / static_cast<double>(dt) == doctest::Approx(30.0));
    CHECK(w.s.size() == 11);
    CHECK(layout::share_pct(dv[2], dv[3]) == doctest::Approx(50.0));
    CHECK(std::isnan(layout::share_pct(0, 0)));
    CHECK(layout::share_pct(0, 5) == doctest::Approx(100.0));
    // A counter going backwards restarts the window.
    const uint64_t back[layout::kRateCounters] = {0, 0, 0, 0, 0, 0};
    w.add(3100 * ms, back, 1000 * ms);
    CHECK_FALSE(w.delta(&dt, dv));
    w.add(3600 * ms, back, 1000 * ms);
    REQUIRE(w.delta(&dt, dv));
    CHECK(dt == 500 * ms);
}

// ---- the published batch (seqlock) -----------------------------------------------------------------------------------

TEST_CASE("hud draw: seqlock publishes and reads a batch") {
    static BatchPub pub;
    layout::BatchHeader hdr{};
    static uint32_t glyphs[layout::kMaxGlyphs];
    CHECK(pub.latest() == 0);
    static layout::Batch b;
    b.count = 3;
    b.cols = 44;
    b.rows = 15;
    b.anchor = 2;
    b.scale = 2;
    b.x = 11;
    b.y = 12;
    b.glyph[0] = 5;
    b.glyph[1] = 6;
    b.glyph[2] = 7;
    pub.publish(b);
    REQUIRE(pub.latest() == 1);
    REQUIRE(pub.read(1, &hdr, glyphs));
    CHECK(hdr.count == 3);
    CHECK(hdr.cols == 44);
    CHECK(hdr.rows == 15);
    CHECK(hdr.anchor == 2);
    CHECK(hdr.scale == 2);
    CHECK(hdr.x == 11);
    CHECK(hdr.y == 12);
    CHECK(glyphs[0] == 5);
    CHECK(glyphs[2] == 7);
    b.count = layout::kMaxGlyphs;  // a full batch round-trips too
    for (uint32_t i = 0; i < layout::kMaxGlyphs; ++i) b.glyph[i] = i;
    pub.publish(b);
    REQUIRE(pub.latest() == 2);
    REQUIRE(pub.read(2, &hdr, glyphs));
    CHECK(hdr.count == layout::kMaxGlyphs);
    CHECK(glyphs[layout::kMaxGlyphs - 1] == layout::kMaxGlyphs - 1);
}

TEST_CASE("hud draw: seqlock stress, one writer and one reader: every snapshot read is consistent") {
    // Batch k: count = 1 + k % 509, x = k & 0xFFFF, y = (k >> 16) & 0xFFFF, every glyph = k. A torn copy would mix two
    // batches (glyphs differing, or not matching the header); read() must report every such copy as torn.
    static BatchPub pub;
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> written{0};
    std::thread writer([&] {
        static layout::Batch b;
        for (uint32_t k = 1; !stop.load(std::memory_order_relaxed) && k < 2000000; ++k) {
            b.count = 1 + k % 509;
            b.x = static_cast<uint16_t>(k & 0xFFFF);
            b.y = static_cast<uint16_t>((k >> 16) & 0xFFFF);
            for (uint32_t i = 0; i < b.count; ++i) b.glyph[i] = k;
            pub.publish(b);
            written.store(k, std::memory_order_relaxed);
        }
    });
    static uint32_t glyphs[layout::kMaxGlyphs];
    uint64_t ok = 0, torn = 0, bad = 0;
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(700);
    while (std::chrono::steady_clock::now() < until) {
        const uint64_t g = pub.latest();
        if (!g) continue;
        layout::BatchHeader hdr{};
        if (!pub.read(g, &hdr, glyphs)) {
            ++torn;
            continue;
        }
        ++ok;
        const uint32_t k = glyphs[0];
        bool good = hdr.count == 1 + k % 509 && hdr.x == (k & 0xFFFF) && hdr.y == ((k >> 16) & 0xFFFF) && (k & 1u) == (g & 1u) && k >= g;
        for (uint32_t i = 1; good && i < hdr.count; ++i) good = glyphs[i] == k;
        if (!good) ++bad;
    }
    stop.store(true);
    writer.join();
    MESSAGE("seqlock stress: published " << written.load() << ", consistent reads " << ok << ", torn (rejected) " << torn);
    CHECK(bad == 0);
    CHECK(ok > 100);
    CHECK(written.load() > 100);
}

// ---- config ----------------------------------------------------------------------------------------------------------

TEST_CASE("hud draw: WDB_HUD values that draw (off by default, 1 = compact)") {
    CHECK(settings_from(Config::build({}, "")).mode == Mode::Off);
    CHECK(settings_from(Config::build({"WDB_HUD=1"}, "")).mode == Mode::Compact);
    CHECK(settings_from(Config::build({"WDB_HUD=compact"}, "")).mode == Mode::Compact);
    CHECK(settings_from(Config::build({"WDB_HUD=full"}, "")).mode == Mode::Full);
    CHECK(settings_from(Config::build({"WDB_HUD=log"}, "")).mode == Mode::Log);
    CHECK(settings_from(Config::build({"WDB_HUD=0"}, "")).mode == Mode::Off);
    CHECK(draws(Mode::Compact));
    CHECK(draws(Mode::Full));
    CHECK_FALSE(draws(Mode::Log));
    CHECK_FALSE(draws(Mode::Off));
}

// ---- NVIDIA (NVML) columns ---------------------------------------------------------------------------------------------

namespace {
// What the sampler fills for an NVIDIA card (sampler.cpp sample_nvml / gpu_view): no gfx activity, edge / junction / memory
// sensors or fan RPM; the GPU sensor and the fan's duty instead.
layout::GpuView nv_gpu(char label) {
    layout::GpuView v;
    v.label = label;
    v.nvml = true;
    v.busy = 97;
    v.umc_act = 41;
    v.sclk_mhz = 2737;
    v.mclk_mhz = 15001;
    v.vram_used_mib = 3072;
    v.vram_total_mib = 16303;
    v.t_gpu_c = 62;
    v.power_w = 301.5;
    v.fan_pct = 45;
    v.proc_vram_mib = 512;
    return v;
}
}  // namespace

TEST_CASE("hud draw: full layout, NVIDIA recon column (golden)") {
    layout::View v = recon_view();
    v.gpu[0] = nv_gpu('A');
    const layout::Grid g = layout::build(v, Mode::Full);
    const std::vector<std::string> want = {
        "WDB recon D1                144.0 fps 6.9 ms",
        "               A",
        "busy %         97",
        "gfx/umc %      \xE2\x80\x94" "/41",
        "sclk/mclk MHz  2737/15001",
        "vram GiB       3.0/15.9",
        "gpu C          62",
        "power W        302",
        "fan %          45%",
        "proc gfx/cmp % \xE2\x80\x94/\xE2\x80\x94",
        "proc vram GiB  0.5",
        "recon budget 100%",
    };
    CHECK(g.cols == 44);
    CHECK(g.rows == 12);
    CHECK(text(g) == want);
}

TEST_CASE("hud draw: full layout, mirror with an NVIDIA A and an amdgpu B keeps the amdgpu labels") {
    layout::View v = mirror_view();
    v.gpu[0] = nv_gpu('A');
    const std::vector<std::string> t = text(layout::build(v, Mode::Full));
    REQUIRE(t.size() == 15);
    CHECK(t[6] == "edge/jct/mem C 62            54/70/66");
    CHECK(t[8] == "fan rpm        45%           1600");
    // Both NVIDIA (one card as A and B): the NVIDIA labels.
    v.gpu[1] = nv_gpu('B');
    const std::vector<std::string> t2 = text(layout::build(v, Mode::Full));
    CHECK(t2[6] == "gpu C          62            62");
    CHECK(t2[8] == "fan %          45%           45%");
}

TEST_CASE("hud draw: compact layout, NVIDIA shows the GPU sensor, coloured at its own limits") {
    layout::View r = recon_view();
    r.gpu[0] = nv_gpu('A');
    const layout::Grid g = layout::build(r, Mode::Compact);
    CHECK(g.cols == 30);
    CHECK(text(g)[0] == "A  97% 2737MHz  62C 302W  3.0G");
    auto temp_color = [&](double t) {
        r.gpu[0].t_gpu_c = t;
        const layout::Grid x = layout::build(r, Mode::Compact);
        return x.cells[16].color;  // a digit of the temperature (row 0, column 16)
    };
    CHECK(temp_color(62) == layout::kWhite);
    CHECK(temp_color(86) == layout::kYellow);
    CHECK(temp_color(91) == layout::kRed);
    // An amdgpu junction of 91 C is still white (its limits are 95 / 105).
    layout::View a = recon_view();
    a.gpu[0].t_junc_c = 91;
    CHECK(layout::build(a, Mode::Compact).cells[16].color == layout::kWhite);
}
