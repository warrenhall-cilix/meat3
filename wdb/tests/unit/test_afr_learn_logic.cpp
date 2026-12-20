// Ruling 63, the learning run (src/layer/mirror/afr_learn_logic.h): which images can be spoiled, the noise floor and the
// judgement, the search schedule, and the profile it writes read back by the profile parser.
#include <cmath>
#include <doctest/doctest.h>

#include <string>
#include <vector>

#include "layer/mirror/afr_dep_profile.h"
#include "layer/mirror/afr_learn_logic.h"

using namespace wdb::mirror::afr;
using namespace wdb::mirror::afr::learn;

TEST_CASE("learn: knob counts") {
    uint32_t v = 7;
    CHECK(parse_count("30", 4, 1000, &v));
    CHECK(v == 30);
    CHECK_FALSE(parse_count("3", 4, 1000, &v));
    CHECK_FALSE(parse_count("x", 4, 1000, &v));
    CHECK_FALSE(parse_count("", 4, 1000, &v));
    CHECK_FALSE(parse_count("-5", 0, 1000, &v));
    CHECK_FALSE(parse_count("12a", 0, 1000, &v));
    CHECK(v == 30);
}

TEST_CASE("learn: how an image is spoiled, and which cannot be") {
    CHECK(spoil_kind("R16G16B16A16_SFLOAT", 0, 1).k == Spoil::Float);
    CHECK(spoil_kind("B10G11R11_UFLOAT_PACK32", 0, 1).k == Spoil::Float);
    CHECK(spoil_kind("R8G8B8A8_UNORM", 0, 1).k == Spoil::Float);
    CHECK(spoil_kind("R32_UINT", 0, 1).k == Spoil::Uint);
    CHECK(spoil_kind("R16G16_SINT", 0, 1).k == Spoil::Sint);
    CHECK(spoil_kind("D32_SFLOAT", 0, 1).k == Spoil::Depth);
    CHECK(spoil_kind("D16_UNORM", 0, 1).k == Spoil::Depth);
    CHECK(spoil_kind("D24_UNORM_S8_UINT", 0, 1).k == Spoil::DepthStencil);
    CHECK(spoil_kind("D32_SFLOAT_S8_UINT", 0, 1).k == Spoil::DepthStencil);
    CHECK(spoil_kind("S8_UINT", 0, 1).k == Spoil::Stencil);
    CHECK(std::string(spoil_kind("BC7_UNORM_BLOCK", 0, 1).why) == "compressed");
    CHECK(spoil_kind("BC7_UNORM_BLOCK", 0, 1).k == Spoil::No);
    CHECK(std::string(spoil_kind("G8_B8R8_2PLANE_420_UNORM", 0, 1).why) == "multiplanar");
    CHECK(std::string(spoil_kind("R8G8B8A8_UNORM", 0, 4).why) == "multisampled");
    CHECK(std::string(spoil_kind("R8G8B8A8_UNORM", 0x1, 1).why) == "sparse");
    CHECK(std::string(spoil_kind("", 0, 1).why) == "unknown_format");
}

namespace {
Sample eq(uint64_t f) {
    Sample s;
    s.frame = f;
    s.px = 10000;
    return s;
}
Sample df(uint64_t f, uint64_t px_diff, uint32_t delta, bool measured = true) {
    Sample s = eq(f);
    s.exact = false;
    s.measured = measured;
    s.diff_px = px_diff;
    s.max_delta = delta;
    return s;
}
}  // namespace

TEST_CASE("learn: an exact floor makes any difference needed, equal frames not needed") {
    Floor f;
    for (int i = 0; i < 30; ++i) add_floor(f, eq(i));
    CHECK(f.exact);
    std::vector<Sample> s(30, eq(100));
    Judgement j = judge(f, s, 15);
    CHECK(j.v == Verdict::NotNeeded);
    CHECK(std::string(j.why) == "equal");
    s[7] = df(107, 1, 1);
    j = judge(f, s, 15);
    CHECK(j.v == Verdict::Needed);
    CHECK(j.differ == 1);
    CHECK(j.above == 1);
    CHECK(j.max_diff_px == 1);
}

TEST_CASE("learn: too few compared frames is uncertain, never not needed") {
    Floor f;
    add_floor(f, eq(0));
    std::vector<Sample> s(3, eq(10));
    const Judgement j = judge(f, s, 15);
    CHECK(j.v == Verdict::Uncertain);
    CHECK(std::string(j.why) == "too_few_frames");
}

TEST_CASE("learn: a noisy floor (Cyberpunk-like 1.3 per cent) - within it, clearly above it, and in between") {
    Floor f;
    add_floor(f, eq(0));
    add_floor(f, df(1, 130, 60));  // 1.3 % of 10000 texels differ by up to 60 with nothing spoiled
    add_floor(f, df(2, 80, 20));
    CHECK_FALSE(f.exact);
    CHECK(f.diff_px == 130);
    CHECK(f.max_delta == 60);
    CHECK(compare(f, eq(9)) == Cmp::Within);
    CHECK(compare(f, df(9, 100, 50)) == Cmp::Within);
    CHECK(compare(f, df(9, 2 * 130 + 10 + 1, 255)) == Cmp::Above);  // more than twice the floor + 0.1 %
    CHECK(compare(f, df(9, 200, 61)) == Cmp::Uncertain);
    CHECK(compare(f, df(9, 120, 61)) == Cmp::Uncertain);           // fewer texels, a larger delta: doubtful
    CHECK(compare(f, df(9, 50, 10, false)) == Cmp::Uncertain);     // not measured
    std::vector<Sample> s{df(1, 100, 40), eq(2), df(3, 90, 60)};
    CHECK(judge(f, s, 3).v == Verdict::NotNeeded);
    CHECK(std::string(judge(f, s, 3).why) == "within_floor");
    s.push_back(df(4, 200, 61));
    CHECK(judge(f, s, 3).v == Verdict::Uncertain);  // counted as needed in the profile
    CHECK(synchronise(State::Uncertain));
    s.push_back(df(5, 5000, 255));
    CHECK(judge(f, s, 3).v == Verdict::Needed);
}

TEST_CASE("learn: search one at a time") {
    Search sr(1);
    for (uint32_t i = 0; i < 3; ++i) sr.add(i);
    std::vector<uint32_t> g = sr.next();
    REQUIRE(g.size() == 1);
    CHECK(g[0] == 0);
    sr.result(g, {true}, Verdict::Needed);
    CHECK(sr.state(0) == State::Needed);
    g = sr.next();
    sr.result(g, {true}, Verdict::NotNeeded);
    CHECK(sr.state(1) == State::NotNeeded);
    g = sr.next();
    sr.result(g, {true}, Verdict::Uncertain);
    CHECK(sr.state(2) == State::Uncertain);
    CHECK(sr.idle());
    CHECK(sr.next().empty());
}

TEST_CASE("learn: halving groups find the needed images among many") {
    Search sr(8);
    const uint32_t n = 20;
    for (uint32_t i = 0; i < n; ++i) sr.add(i);
    auto truth = [](uint32_t i) { return i == 3 || i == 17; };
    uint32_t trials = 0;
    for (std::vector<uint32_t> g = sr.next(); !g.empty(); g = sr.next()) {
        ++trials;
        bool any = false;
        for (uint32_t i : g) any = any || truth(i);
        sr.result(g, std::vector<bool>(g.size(), true), any ? Verdict::Needed : Verdict::NotNeeded);
        REQUIRE(trials < 100);
    }
    for (uint32_t i = 0; i < n; ++i) CHECK(sr.state(i) == (truth(i) ? State::Needed : State::NotNeeded));
    CHECK(trials < n);  // fewer trials than one at a time (3 groups + 2 x (2 + 2 + 2) splits = 15)
    CHECK(sr.count(State::Needed) == 2);
}

TEST_CASE("learn: a member never spoiled is tried again, then not learnable; B failing makes the group needed") {
    Search sr(4);
    for (uint32_t i = 0; i < 2; ++i) sr.add(i);
    std::vector<uint32_t> g = sr.next();
    REQUIRE(g.size() == 2);
    sr.result(g, {true, false}, Verdict::NotNeeded);
    CHECK(sr.state(0) == State::NotNeeded);
    CHECK(sr.state(1) == State::Pending);
    g = sr.next();
    REQUIRE(g.size() == 1);
    sr.result(g, {false}, Verdict::NotNeeded);
    CHECK(sr.state(1) == State::NotLearnable);
    sr.add(5);
    sr.not_learnable(5);
    CHECK(sr.state(5) == State::NotLearnable);
    CHECK(sr.idle());
    Search s2(4);
    s2.add(0), s2.add(1);
    g = s2.next();
    s2.result(g, {true, true}, Verdict::NotNeeded, true);
    CHECK(s2.state(0) == State::Needed);
    CHECK(s2.state(1) == State::Needed);
}

TEST_CASE("learn: the written profile reads back: needed -> transfer, not needed -> discard, the rest unknown") {
    std::vector<Learned> v(4);
    v[0].sig = "2d:R16G16B16A16_SFLOAT:1920x1080x1:m1:l1:s1:u0x17:f0x0:t0";
    v[0].ord = 0;
    v[0].st = State::Needed;
    v[1].sig = v[0].sig;
    v[1].ord = 1;
    v[1].st = State::NotNeeded;
    v[2].sig = "2d:D32_SFLOAT:1920x1080x1:m1:l1:s1:u0x26:f0x0:t0";
    v[2].ord = 0;
    v[2].st = State::NotLearnable;
    v[2].why = "no_channel";
    v[3].sig = "2d:R8G8B8A8_UNORM:960x540x1:m1:l1:s1:u0x15:f0x0:t0";
    v[3].ord = 2;
    v[3].st = State::Uncertain;
    const std::string text = profile_text(v, {"a header line"});
    const dep::Profile p = dep::parse_profile(text);
    REQUIRE_FALSE(p.fatal);
    CHECK(p.errors.empty());
    CHECK(p.rules.size() == 4);  // the uncertain image has its evidence=uncertain line and the plain line after it (ruling 64)
    CHECK(p.has_transfer);
    dep::ImageDesc d;
    auto m = dep::match_image(p, d, v[0].sig, 0, {});
    CHECK(m.policy == dep::Policy::Transfer);
    CHECK(m.when == dep::When::Written);
    m = dep::match_image(p, d, v[1].sig, 1, {});
    CHECK(m.policy == dep::Policy::Discard);
    m = dep::match_image(p, d, v[0].sig, 2, {});  // an image the profile never saw: no rule, the cautious rule decides
    CHECK(m.policy == dep::Policy::None);
    CHECK(m.rule == -1);
    m = dep::match_image(p, d, v[2].sig, 0, {});  // not learnable: a comment only
    CHECK(m.policy == dep::Policy::None);
    m = dep::match_image(p, d, v[3].sig, 2, {});  // uncertain counts as needed
    CHECK(m.policy == dep::Policy::Transfer);
    CHECK(m.uncertain);
    CHECK(text.find("# a header line\n") != std::string::npos);
}

TEST_CASE("learn: an image written rarely is not left out even when spoiling it changed nothing") {
    Learned l;
    l.sig = "2d:R8G8B8A8_UNORM:4096x2048x1:m13:l1:s1:u0x97:f0x8:t0";
    l.st = State::NotNeeded;
    l.seen = 1000;
    l.written = 1;  // rendered once, at loading
    CHECK(rarely_written(l));
    Learned every = l;
    every.ord = 1;
    every.written = 500;  // every other frame (a ping-pong target)
    CHECK_FALSE(rarely_written(every));
    Learned young = l;
    young.seen = 4;  // too few looks to say
    CHECK_FALSE(rarely_written(young));
    const std::string text = profile_text({l, every}, {});
    const dep::Profile p = dep::parse_profile(text);
    REQUIRE_FALSE(p.fatal);
    CHECK(p.rules.size() == 1);  // only the frequently written one is policy=discard
    dep::ImageDesc d;
    CHECK(dep::match_image(p, d, l.sig, 1, {}).policy == dep::Policy::Discard);
    CHECK(dep::match_image(p, d, l.sig, 0, {}).policy == dep::Policy::None);
    CHECK(text.find("# rarely written, not_needed image") != std::string::npos);
}

// ---- ruling 64: the retries ---------------------------------------------------------------------------------------------------------
namespace {
// n frames: `differ` of them differing in px_lo..px_hi texels (spread evenly) by up to `delta`, the rest exact.
std::vector<Sample> frames(uint32_t n, uint32_t differ, uint64_t px_lo, uint64_t px_hi, uint32_t delta, uint32_t seed = 1) {
    std::vector<Sample> v;
    uint32_t x = seed;
    for (uint32_t i = 0; i < n; ++i) {
        Sample s;
        s.frame = i;
        s.px = 1920ull * 1080;
        x = x * 1103515245u + 12345u;
        if (i * differ / n != (i + 1) * differ / n) {
            s.exact = false;
            s.diff_px = px_lo + (x >> 8) % (px_hi - px_lo + 1);
            s.max_delta = delta;
        }
        v.push_back(s);
    }
    return v;
}
}  // namespace

TEST_CASE("learn retries: the Mann-Whitney statistic") {
    CHECK(mw_z({}, {1, 2}) == 0.0);
    // sqrt_pos (no libm in the layer) against std::sqrt: within one part in 1e15 over many magnitudes
    for (double x : {1e-300, 3e-200, 1e-12, 0.0625, 0.5, 1.0, 2.0, 3.0, 10.0, 12.25, 1234.5678, 1e9 + 7, 4.5e15, 1e200, 1.7e308}) {
        const double r = std::sqrt(x), m = sqrt_pos(x);
        CHECK(std::abs(m - r) <= 1e-15 * r);
    }
    CHECK(sqrt_pos(0.0) == 0.0);
    CHECK(sqrt_pos(-4.0) == 0.0);
    CHECK(sqrt_pos(16.0) == 4.0);
    CHECK(mw_z({0, 0, 0}, {0, 0, 0}) == 0.0);
    CHECK(mw_z({5, 6, 7, 8, 9, 10, 11, 12}, {0, 0, 0, 0, 0, 0, 0, 1}) > 3.0);
    CHECK(mw_z({0, 0, 0, 0, 0, 0, 0, 1}, {5, 6, 7, 8, 9, 10, 11, 12}) < -3.0);
    CHECK(std::abs(mw_z({1, 2, 3, 4}, {1, 2, 3, 4})) < 1e-9);
}

TEST_CASE("learn retries: Superposition's uncertain R8G8B8A8 targets (spoiled: up to 26 texels by 1; nothing spoiled: 4-7 texels by 1)") {
    Floor floor;  // the run's floor after its control trials: noisy, 4-7 texels by 1
    for (const Sample& s : frames(30, 0, 0, 0, 0)) add_floor(floor, s);
    for (const Sample& s : frames(30, 3, 4, 7, 1)) add_floor(floor, s);
    REQUIRE_FALSE(floor.exact);
    CHECK(floor.diff_px >= 4);
    CHECK(floor.diff_px <= 7);
    // the old judgement could only say uncertain: above the floor's texels, below twice the floor plus 0.1 % of the frame
    CHECK(judge(floor, frames(30, 20, 8, 26, 1), 15).v == Verdict::Uncertain);
    // the image matters: most spoiled frames differ by 8-26 texels, the control's few by 4-7
    const SetJudgement need = judge_sets(floor, frames(90, 60, 8, 26, 1, 7), frames(90, 9, 4, 7, 1, 9), 45);
    CHECK(need.v == Verdict::Needed);
    CHECK(std::string(need.why) == "more_texels");
    CHECK(need.z > 5.0);  // far above kRetryZ
    // the image does not matter: the spoiled frames look like the control's (the same noise)
    const SetJudgement same = judge_sets(floor, frames(90, 9, 4, 7, 1, 3), frames(90, 10, 4, 7, 1, 5), 45);
    CHECK(same.v == Verdict::NotNeeded);
    CHECK(std::string(same.why) == "like_control");
    // a larger difference than nothing spoiled ever showed is needed at once, and an exact control with an exact floor too
    CHECK(std::string(judge_sets(floor, frames(90, 2, 4, 7, 9), frames(90, 9, 4, 7, 1), 45).why) == "larger_delta");
    Floor exact;
    for (const Sample& s : frames(30, 0, 0, 0, 0)) add_floor(exact, s);
    CHECK(std::string(judge_sets(exact, frames(90, 1, 1, 1, 1), frames(90, 0, 0, 0, 0), 45).why) == "above_exact");
    CHECK(judge_sets(exact, frames(90, 0, 0, 0, 0), frames(90, 0, 0, 0, 0), 45).v == Verdict::NotNeeded);
    CHECK(std::string(judge_sets(floor, frames(10, 5, 8, 26, 1), frames(90, 9, 4, 7, 1), 45).why) == "too_few_frames");
    std::vector<Sample> um = frames(90, 30, 8, 26, 1);
    um[1].exact = false, um[1].measured = false;
    CHECK(judge_sets(floor, um, frames(90, 9, 4, 7, 1), 45).v == Verdict::Uncertain);
    // the repeats: uncertain only when they disagree
    CHECK(settle({Verdict::Needed, Verdict::Needed, Verdict::Needed}) == Verdict::Needed);
    CHECK(settle({Verdict::NotNeeded, Verdict::NotNeeded, Verdict::NotNeeded}) == Verdict::NotNeeded);
    CHECK(settle({Verdict::Needed, Verdict::NotNeeded, Verdict::Needed}) == Verdict::Uncertain);
    CHECK(settle({Verdict::NotNeeded, Verdict::Uncertain}) == Verdict::Uncertain);
    CHECK(settle({}) == Verdict::Uncertain);
    Search s(8);
    s.add(0);
    s.decide(0, State::NotNeeded);
    CHECK(s.state(0) == State::NotNeeded);
}

TEST_CASE("learn levels: the profile names the needed levels, with a plain line for an older reader") {
    CHECK(ranges_text({}) == "*");
    CHECK(ranges_text({0}) == "0");
    CHECK(ranges_text({3, 0, 1, 2, 7, 5, 7}) == "0-3,5,7");
    std::vector<Learned> v(3);
    v[0].sig = "2d:R16G16B16A16_SFLOAT:1920x1080x1:m11:l1:s1:u0x97:f0x0:t0";
    v[0].st = State::Needed;
    v[0].need_mips = ranges_text({0});
    v[1].sig = "2d:R8G8B8A8_UNORM:1920x1080x1:m1:l1:s1:u0x97:f0x0:t0";
    v[1].st = State::Uncertain;
    v[1].retried = true;
    v[1].rep_needed = 1, v[1].rep_not = 2;
    v[2].sig = "2d:B10G11R11_UFLOAT_PACK32:960x540x1:m1:l6:s1:u0x97:f0x0:t0";
    v[2].st = State::Needed;
    v[2].need_layers = "2-3";
    const std::string text = profile_text(v, {});
    const dep::Profile p = dep::parse_profile(text);
    REQUIRE_FALSE(p.fatal);
    CHECK(p.errors.empty());
    CHECK(p.rules.size() == 6);
    dep::ImageDesc d;
    dep::Match m = dep::match_image(p, d, v[0].sig, 0, {});
    CHECK(m.policy == dep::Policy::Transfer);
    CHECK(m.mips.text() == "0");
    CHECK(m.layers.all());
    m = dep::match_image(p, d, v[1].sig, 0, {});
    CHECK(m.uncertain);
    m = dep::match_image(p, d, v[2].sig, 0, {});
    CHECK(m.layers.text() == "2-3");
    CHECK(text.find("retries=1n/2nn/0u") != std::string::npos);
    // A reader that does not know the new keys skips those lines and copies each image whole by the plain line after it.
    std::string old = text;
    for (const char* k : {"need_mips=", "need_layers=", "evidence="})
        for (size_t at = old.find(k); at != std::string::npos; at = old.find(k, at + 1))
            if (old.rfind('#', at) == std::string::npos || old.rfind('#', at) < old.rfind('\n', at)) old.replace(at, 3, "zz_");
    const dep::Profile po = dep::parse_profile(old);
    CHECK(po.rules.size() == 3);
    CHECK(po.errors.size() == 3);
    for (const Learned& l : v) {
        const dep::Match mo = dep::match_image(po, d, l.sig, 0, {});
        CHECK(mo.policy == dep::Policy::Transfer);
        CHECK(mo.mips.all());
        CHECK(mo.layers.all());
        CHECK_FALSE(mo.uncertain);
    }
}

TEST_CASE("learn tiles (measurement D): the share of 64x64 tiles that changed between two read-backs") {
    const uint32_t w = 200, h = 130, bpp = 4;  // 4 x 3 tiles, the last row and column partial
    std::vector<uint8_t> a(size_t{w} * h * bpp * 2, 7), b = a;
    CHECK(tiles_changed_pct(a.data(), b.data(), w, h, 1, bpp) == 0.0);
    b[(size_t{129} * w + 199) * bpp] = 8;  // the last texel: the last, partial tile
    CHECK(tiles_changed_pct(a.data(), b.data(), w, h, 1, bpp) == doctest::Approx(100.0 / 12));
    b[(size_t{0} * w + 64) * bpp + 3] = 9;  // tile (1, 0)
    CHECK(tiles_changed_pct(a.data(), b.data(), w, h, 1, bpp) == doctest::Approx(200.0 / 12));
    // a second plane (array layer): 24 tiles, its first texel changed
    std::vector<uint8_t> c = a;
    c[size_t{w} * h * bpp] = 1;
    CHECK(tiles_changed_pct(a.data(), c.data(), w, h, 2, bpp) == doctest::Approx(100.0 / 24));
    CHECK(tiles_changed_pct(nullptr, c.data(), w, h, 2, bpp) == 0.0);
    CHECK(pct_summary({}) == "-");
    CHECK(pct_summary({30.0, 2.5, 100.0}) == "2.5/30.0/100.0");
    Learned l;
    l.sig = "2d:R8G8B8A8_UNORM:4x4x1:m1:l1:s1:u0x14:f0x0:t0";
    l.st = State::Needed;
    l.tiles = "1.0/2.0/3.0";
    CHECK(profile_text({l}, {}).find("tiles_changed_pct=1.0/2.0/3.0") != std::string::npos);
}
