// AFR Stage 2b P6 pure logic (src/layer/mirror/afr_dep_audit.h): comparison formats and tolerances, classification,
// aggregates and suggestions, the budgeted round-robin audit set (critique 7), and the result line texts.
#include <doctest/doctest.h>

#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "layer/mirror/afr_dep_audit.h"

using namespace wdb::mirror::afr::dep;

namespace {
std::vector<uint8_t> f32s(std::initializer_list<uint32_t> bits) {
    std::vector<uint8_t> v;
    for (uint32_t b : bits)
        for (int i = 0; i < 4; ++i) v.push_back(static_cast<uint8_t>(b >> (8 * i)));
    return v;
}
std::vector<uint8_t> f16s(std::initializer_list<uint16_t> bits) {
    std::vector<uint8_t> v;
    for (uint16_t b : bits) {
        v.push_back(static_cast<uint8_t>(b));
        v.push_back(static_cast<uint8_t>(b >> 8));
    }
    return v;
}
CmpResult cmp(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b, CmpFormat f, uint64_t delta = 0) {
    REQUIRE(a.size() == b.size());
    return compare(a.data(), b.data(), a.size(), f, delta);
}
}  // namespace

TEST_CASE("dep audit: comparison formats") {
    CHECK(cmp_format(VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT).kind == CmpFormat::U8);
    CHECK(cmp_format(VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT).texel_bytes == 4);
    CHECK(cmp_format(VK_FORMAT_B8G8R8A8_SRGB, VK_IMAGE_ASPECT_COLOR_BIT).kind == CmpFormat::U8);
    CHECK(cmp_format(VK_FORMAT_R8G8_UINT, VK_IMAGE_ASPECT_COLOR_BIT).kind == CmpFormat::U8);
    CHECK(cmp_format(VK_FORMAT_R8G8B8A8_SNORM, VK_IMAGE_ASPECT_COLOR_BIT).kind == CmpFormat::I8);
    CHECK(cmp_format(VK_FORMAT_R8_SINT, VK_IMAGE_ASPECT_COLOR_BIT).kind == CmpFormat::I8);
    CHECK(cmp_format(VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_ASPECT_COLOR_BIT).kind == CmpFormat::F16);
    CHECK(cmp_format(VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_ASPECT_COLOR_BIT).texel_bytes == 8);
    CHECK(cmp_format(VK_FORMAT_R32_SFLOAT, VK_IMAGE_ASPECT_COLOR_BIT).kind == CmpFormat::F32);
    CHECK(cmp_format(VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_IMAGE_ASPECT_COLOR_BIT).kind == CmpFormat::Bytes);
    CHECK(cmp_format(VK_FORMAT_B10G11R11_UFLOAT_PACK32, VK_IMAGE_ASPECT_COLOR_BIT).kind == CmpFormat::Bytes);
    CHECK(cmp_format(VK_FORMAT_BC7_UNORM_BLOCK, VK_IMAGE_ASPECT_COLOR_BIT).kind == CmpFormat::Bytes);
    CHECK(cmp_format(VK_FORMAT_BC7_UNORM_BLOCK, VK_IMAGE_ASPECT_COLOR_BIT).texel_bytes == 16);
    CHECK(cmp_format(VK_FORMAT_R16_UNORM, VK_IMAGE_ASPECT_COLOR_BIT).kind == CmpFormat::Bytes);
    CHECK(cmp_format(VK_FORMAT_D32_SFLOAT, VK_IMAGE_ASPECT_DEPTH_BIT).kind == CmpFormat::F32);
    CHECK(cmp_format(VK_FORMAT_D32_SFLOAT_S8_UINT, VK_IMAGE_ASPECT_DEPTH_BIT).kind == CmpFormat::F32);
    CHECK(cmp_format(VK_FORMAT_D32_SFLOAT_S8_UINT, VK_IMAGE_ASPECT_STENCIL_BIT).kind == CmpFormat::U8);
    const CmpFormat d16 = cmp_format(VK_FORMAT_D16_UNORM, VK_IMAGE_ASPECT_DEPTH_BIT);
    CHECK(d16.kind == CmpFormat::Packed);
    CHECK(d16.texel_bytes == 2);
    CHECK(d16.mask == 0xffffu);
    const CmpFormat d24 = cmp_format(VK_FORMAT_D24_UNORM_S8_UINT, VK_IMAGE_ASPECT_DEPTH_BIT);
    CHECK(d24.kind == CmpFormat::Packed);
    CHECK(d24.texel_bytes == 4);
    CHECK(d24.mask == 0xffffffu);
    CHECK(std::string(to_string(CmpFormat::Packed)) == "packed");
}

TEST_CASE("dep audit: U8, I8 and per-byte deltas") {
    const CmpFormat u8{CmpFormat::U8, 4};
    std::vector<uint8_t> a = {10, 20, 30, 40, 1, 2, 3, 4, 9, 9, 9, 9};
    std::vector<uint8_t> b = a;
    CmpResult r = cmp(a, b, u8);
    CHECK(r.texels == 3);
    CHECK(r.diff_texels == 0);
    CHECK(r.max_delta == 0);
    CHECK(r.first_diff == UINT64_MAX);
    b[5] = 4;   // texel 1, delta 2
    b[11] = 0;  // texel 2, delta 9
    r = cmp(a, b, u8);
    CHECK(r.diff_texels == 2);
    CHECK(r.max_delta == 9);
    CHECK(r.first_diff == 4);
    r = cmp(a, b, u8, 2);  // delta 2 tolerated: only texel 2 differs
    CHECK(r.diff_texels == 1);
    CHECK(r.first_diff == 8);
    CHECK(r.max_delta == 9);
    r = cmp(a, b, u8, 9);
    CHECK(r.diff_texels == 0);
    CHECK(r.max_delta == 9);
    // Signed: 0x7f against 0x80 is 255 steps apart, unsigned it is 1.
    const std::vector<uint8_t> s1 = {0x7f}, s2 = {0x80};
    CHECK(cmp(s1, s2, CmpFormat{CmpFormat::I8, 1}).max_delta == 255);
    CHECK(cmp(s1, s2, CmpFormat{CmpFormat::U8, 1}).max_delta == 1);
    // A trailing partial texel is compared per byte.
    const std::vector<uint8_t> t1 = {1, 1, 1, 1, 5, 6}, t2 = {1, 1, 1, 1, 5, 9};
    r = cmp(t1, t2, u8);
    CHECK(r.texels == 2);
    CHECK(r.diff_texels == 1);
    CHECK(r.max_delta == 3);
    CHECK(r.first_diff == 4);
}

TEST_CASE("dep audit: float ULP distance, signs and NaNs") {
    const CmpFormat f32{CmpFormat::F32, 4};
    // 1.0f and its successor: 1 ULP.
    CHECK(cmp(f32s({0x3f800000}), f32s({0x3f800001}), f32).max_delta == 1);
    // +0 and -0 differ in bits: at least 1 (delta 0 is bit-exact), within delta 1.
    CmpResult r = cmp(f32s({0x00000000}), f32s({0x80000000}), f32);
    CHECK(r.max_delta == 1);
    CHECK(r.diff_texels == 1);
    CHECK(cmp(f32s({0x00000000}), f32s({0x80000000}), f32, 1).diff_texels == 0);
    // Across the sign boundary: smallest positive denormal against smallest negative denormal is 2 ULPs.
    CHECK(cmp(f32s({0x00000001}), f32s({0x80000001}), f32).max_delta == 2);
    // -1.0 and its neighbour towards zero.
    CHECK(cmp(f32s({0xbf800000}), f32s({0xbf7fffff}), f32).max_delta == 1);
    // Two NaNs with different payloads differ, unless delta covers it.
    CHECK(cmp(f32s({0x7fc00000}), f32s({0x7fc00001}), f32).diff_texels == 1);
    CHECK(cmp(f32s({0x7fc00000}), f32s({0x7fc00001}), f32, 1).diff_texels == 0);
    // NaN against a number: far apart.
    CHECK(cmp(f32s({0x7fc00000}), f32s({0x3f800000}), f32, 1000000).diff_texels == 1);
    // Multi-component: the worst component counts.
    r = cmp(f32s({0x3f800000, 0x40000000}), f32s({0x3f800002, 0x40000005}), CmpFormat{CmpFormat::F32, 8});
    CHECK(r.texels == 1);
    CHECK(r.max_delta == 5);
    const CmpFormat f16{CmpFormat::F16, 2};
    CHECK(cmp(f16s({0x3c00}), f16s({0x3c01}), f16).max_delta == 1);
    CHECK(cmp(f16s({0x0001}), f16s({0x8001}), f16).max_delta == 2);
    CHECK(cmp(f16s({0x0000}), f16s({0x8000}), f16).max_delta == 1);
    CHECK(cmp(f16s({0x7e00}), f16s({0x7e01}), f16).diff_texels == 1);
    // Packed D24 in 32 bits: the undefined top byte is ignored.
    const CmpFormat d24{CmpFormat::Packed, 4, 0xffffffu};
    const std::vector<uint8_t> da = {0x10, 0x00, 0x00, 0xaa}, db = {0x12, 0x00, 0x00, 0x55};
    r = cmp(da, db, d24);
    CHECK(r.max_delta == 2);
    const std::vector<uint8_t> dc = {0x10, 0x00, 0x00, 0x55};
    CHECK(cmp(da, dc, d24).diff_texels == 0);
    CHECK(cmp(da, dc, d24).max_delta == 0);
}

TEST_CASE("dep audit: comparing a whole plan, tolerance in ppm") {
    ImageDesc d;
    d.format = VK_FORMAT_D24_UNORM_S8_UINT;
    d.w = 4;
    d.h = 4;
    const CopyPlan p = plan_copy(d);
    std::vector<uint8_t> a(p.bytes, 0), b(p.bytes, 0);
    for (size_t i = 3; i < 64; i += 4) b[i] = 0x77;  // the undefined byte of every depth texel
    CmpResult r = compare_plan(a.data(), b.data(), p, d, 0);
    CHECK(r.texels == 32);
    CHECK(r.diff_texels == 0);
    b[p.regions[1].bufferOffset + 5] = 1;  // stencil texel 5
    r = compare_plan(a.data(), b.data(), p, d, 0);
    CHECK(r.diff_texels == 1);
    CHECK(r.first_diff == p.regions[1].bufferOffset + 5);
    const Where w = locate(p, d, r.first_diff);
    CHECK(w.aspect == VK_IMAGE_ASPECT_STENCIL_BIT);
    CHECK(w.x == 1);
    CHECK(w.y == 1);
    // Padding between regions is not compared.
    ImageDesc d16;
    d16.format = VK_FORMAT_D16_UNORM_S8_UINT;
    d16.w = 10;
    d16.h = 1;
    const CopyPlan p16 = plan_copy(d16);
    REQUIRE(p16.regions[1].bufferOffset == 32);  // 20 bytes of depth, then padding
    std::vector<uint8_t> x(p16.bytes, 0), y(p16.bytes, 0);
    y[25] = 0xff;
    CHECK(compare_plan(x.data(), y.data(), p16, d16, 0).diff_texels == 0);
    CHECK(compare_plan(x.data(), y.data(), p16, d16, 0).texels == 20);

    CmpResult t;
    t.texels = 1000000;
    t.diff_texels = 0;
    CHECK(within_tolerance(t, 0));
    CHECK(eq_of(t, 0) == Eq::Equal);
    t.diff_texels = 10;
    CHECK(!within_tolerance(t, 0));
    CHECK(!within_tolerance(t, 9));
    CHECK(within_tolerance(t, 10));
    CHECK(eq_of(t, 10) == Eq::Within);
    CHECK(eq_of(t, 9) == Eq::Differ);
    t.texels = 3;
    t.diff_texels = 1;
    CHECK(!within_tolerance(t, 333332));
    CHECK(within_tolerance(t, 333334));
}

TEST_CASE("dep audit: the classification table and the policy overlay") {
    using C = AuditClass;
    const Eq E = Eq::Equal, W = Eq::Within, D = Eq::Differ, S = Eq::Skip;
    const Policy N = Policy::None;
    for (bool claim : {false, true}) {
        CHECK(classify(N, E, E, claim) == C::Ok);
        CHECK(classify(N, W, E, claim) == C::Ok);
        CHECK(classify(N, E, W, claim) == C::Ok);
        CHECK(classify(N, E, D, claim) == C::Diverged);
        CHECK(classify(N, W, D, claim) == C::Diverged);
        CHECK(classify(N, S, E, claim) == C::Ok);
        CHECK(classify(N, S, W, claim) == C::Ok);
        CHECK(classify(N, S, D, claim) == C::Diverged);
        CHECK(classify(N, S, S, claim) == C::Skipped);
        CHECK(classify(N, E, S, claim) == C::Skipped);
    }
    CHECK(classify(N, D, E, true) == C::ClaimBroken);
    CHECK(classify(N, D, D, true) == C::ClaimBroken);
    CHECK(classify(N, D, S, true) == C::ClaimBroken);
    CHECK(classify(N, D, S, false) == C::Skipped);
    CHECK(classify(N, D, E, false) == C::StaleHarmless);
    CHECK(classify(N, D, W, false) == C::StaleHarmless);
    CHECK(classify(N, D, D, false) == C::StalePropagated);
    // Overlay.
    CHECK(classify(Policy::Tolerate, D, D, false) == C::Tolerated);
    CHECK(classify(Policy::Tolerate, D, E, true) == C::Tolerated);
    CHECK(classify(Policy::Tolerate, E, D, false) == C::Tolerated);
    CHECK(classify(Policy::Tolerate, E, E, false) == C::Ok);
    CHECK(classify(Policy::Tolerate, S, S, false) == C::Skipped);
    CHECK(classify(Policy::Discard, D, E, false) == C::Ok);
    CHECK(classify(Policy::Discard, D, D, false) == C::StalePropagated);
    CHECK(classify(Policy::Transfer, D, E, true) == C::ClaimBroken);
    CHECK(is_mismatch(C::Diverged));
    CHECK(!is_mismatch(C::StaleHarmless));
    CHECK(!is_mismatch(C::Tolerated));
    CHECK(std::string(to_string(C::StalePropagated)) == "stale_propagated");
    CHECK(std::string(to_string(Eq::Within)) == "within");

    const C ok[] = {C::Ok, C::StaleHarmless, C::Skipped};
    CHECK(frame_result(ok, 3, Eq::Equal, false) == FrameResult::Ok);
    CHECK(frame_result(ok, 3, Eq::Within, false) == FrameResult::Ok);
    CHECK(frame_result(ok, 3, Eq::Skip, false) == FrameResult::Ok);
    CHECK(frame_result(ok, 3, Eq::Differ, false) == FrameResult::Mismatch);  // a differing backbuffer with no image named
    const C tol[] = {C::Ok, C::Tolerated};
    CHECK(frame_result(tol, 2, Eq::Equal, false) == FrameResult::Tolerated);
    const C bad[] = {C::Tolerated, C::StalePropagated};
    CHECK(frame_result(bad, 2, Eq::Equal, false) == FrameResult::Mismatch);
    CHECK(frame_result(bad, 2, Eq::Equal, true) == FrameResult::Incomplete);
    CHECK(frame_result(nullptr, 0, Eq::Equal, false) == FrameResult::Ok);
    CHECK(std::string(to_string(FrameResult::Incomplete)) == "incomplete");
}

TEST_CASE("dep audit: aggregates and suggestions") {
    AuditAgg a;
    CHECK(std::string(suggest(Policy::None, When::Written, a)) == "keep");
    a.add(AuditClass::StalePropagated);
    a.add(AuditClass::Ok);
    CHECK(a.audits == 2);
    CHECK(a.stale_propagated == 1);
    CHECK(a.rank() == 1);
    CHECK(std::string(suggest(Policy::None, When::Written, a)) == "transfer");
    CHECK(std::string(suggest(Policy::Discard, When::Written, a)) == "transfer");  // a wrong discard
    CHECK(std::string(suggest(Policy::Transfer, When::Written, a)) == "keep");
    AuditAgg cb;
    cb.add(AuditClass::ClaimBroken);
    CHECK(cb.rank() == 0);
    CHECK(std::string(suggest(Policy::Transfer, When::Written, cb)) == "transfer_always");  // invisible writes
    CHECK(std::string(suggest(Policy::Transfer, When::Always, cb)) == "keep");
    CHECK(std::string(suggest(Policy::Replicate, When::Written, cb)) == "transfer");
    AuditAgg sh;
    sh.add(AuditClass::StaleHarmless);
    sh.add(AuditClass::Ok);
    CHECK(std::string(suggest(Policy::Transfer, When::Written, sh)) == "keep");  // fewer than 3 audits
    sh.add(AuditClass::Ok);
    CHECK(std::string(suggest(Policy::Transfer, When::Written, sh)) == "discard");
    CHECK(std::string(suggest(Policy::None, When::Written, sh)) == "keep");
    AuditAgg dv;
    dv.add(AuditClass::Diverged);
    CHECK(dv.rank() == 2);
    CHECK(std::string(suggest(Policy::None, When::Written, dv)) == "victim");
    AuditAgg all;
    for (int c = 0; c <= static_cast<int>(AuditClass::Skipped); ++c) all.add(static_cast<AuditClass>(c));
    CHECK(all.audits == 7);
    CHECK(all.ok == 1);
    CHECK(all.tolerated == 1);
    CHECK(all.skipped == 1);
}

TEST_CASE("dep audit: the audit set admits large persistent images first and covers the rest round robin (critique 7)") {
    constexpr uint64_t MB = 1 << 20;
    SUBCASE("everything fits") {
        std::vector<AuditCand> c = {{1, MB, 2, nullptr}, {2, 2 * MB, 2, nullptr}, {3, 3 * MB, 0, nullptr}};
        const AuditPick p = select_audit_set(c, 64 * MB, 0);
        REQUIRE(p.set.size() == 3);
        CHECK(p.cap.empty());
        CHECK(p.used == 12 * MB);
        // Buffer layout in slot order, pre then post, 256-aligned and disjoint.
        CHECK(p.set[0].id == 1);
        CHECK(p.set[0].pre_off == 0);
        CHECK(p.set[0].post_off == MB);
        CHECK(p.set[1].pre_off == 2 * MB);
        CHECK(p.set[2].post_off == 9 * MB);
    }
    SUBCASE("the 57 MB history beats hundreds of small targets") {
        // Darktide-like: 300 small render targets (2 MB each) and one FSR history (57 MB) the profile's recon calls
        // persistent, in a 256 MB budget. Ascending size (the spec) would never read the history.
        std::vector<AuditCand> c;
        for (uint32_t i = 1; i <= 300; ++i) c.push_back({i, 2 * MB, 2, nullptr});
        c.push_back({301, 57 * MB, 1, nullptr});
        const AuditPick p = select_audit_set(c, 256 * MB, 0);
        bool hist = false;
        for (const auto& s : p.set) hist |= s.id == 301;
        CHECK(hist);
        CHECK(p.used <= 256 * MB);
    }
    SUBCASE("every candidate that fits the budget is audited within a bounded number of audits") {
        // No profile, no recon: 50 candidates of 1..50 MB, 64 MB budget (both phases: an image of i MB costs 2i MB).
        // Images up to 32 MB fit; the larger ones can never be read back and are reported skip=cap every time.
        std::vector<AuditCand> c;
        for (uint32_t i = 1; i <= 50; ++i) c.push_back({i, i * MB, 2, nullptr});
        std::map<uint32_t, int> seen, cap;
        uint32_t cursor = 0;
        int audits = 0;
        for (; audits < 200 && seen.size() < 32; ++audits) {
            const AuditPick p = select_audit_set(c, 64 * MB, cursor);
            CHECK(p.used <= 64 * MB);
            CHECK(!p.set.empty());
            for (const auto& s : p.set) ++seen[s.id];
            for (uint32_t id : p.cap) ++cap[id];
            CHECK(p.set.size() + p.cap.size() == 50);
            cursor = p.next_cursor;
        }
        CHECK(seen.size() == 32);
        CHECK(seen.rbegin()->first == 32);  // the 32 MB image needs a whole audit to itself: still reached
        CHECK(audits <= 32);
        for (uint32_t i = 33; i <= 50; ++i) CHECK(cap[i] == audits);
    }
    SUBCASE("an image larger than the budget is passed over, never blocking the walk") {
        std::vector<AuditCand> c = {{1, 100 * MB, 2, nullptr}, {2, MB, 2, nullptr}, {3, MB, 2, nullptr}};
        uint32_t cursor = 0;
        for (int k = 0; k < 3; ++k) {
            const AuditPick p = select_audit_set(c, 8 * MB, cursor);
            REQUIRE(p.set.size() == 2);
            CHECK(p.set[0].id == 2);
            CHECK(p.cap == std::vector<uint32_t>{1});
            cursor = p.next_cursor;
        }
    }
    SUBCASE("profile-matched first, ineligible ones reported with their reason") {
        std::vector<AuditCand> c = {{1, 10 * MB, 2, nullptr}, {2, 10 * MB, 0, nullptr}, {3, 10 * MB, 2, "layout"}, {4, 30 * MB, 0, nullptr}};
        const AuditPick p = select_audit_set(c, 80 * MB, 0, 100);
        REQUIRE(p.set.size() == 2);
        CHECK(p.set[0].id == 2);
        CHECK(p.set[1].id == 4);
        CHECK(p.cap == std::vector<uint32_t>{1});
        CHECK(p.skipped == std::vector<uint32_t>{3});
    }
    SUBCASE("priority images are capped to their share, so the round robin always moves") {
        std::vector<AuditCand> c = {{1, 20 * MB, 0, nullptr}, {2, 20 * MB, 0, nullptr}, {3, 20 * MB, 0, nullptr}, {4, 10 * MB, 2, nullptr}};
        // Prio share 50 MB admits one 20 MB image (cost 40); the round robin takes the rest in turn.
        AuditPick p = select_audit_set(c, 100 * MB, 0);
        REQUIRE(p.set.size() == 2);
        CHECK(p.set[0].id == 1);
        CHECK(p.set[1].id == 2);
        CHECK(p.next_cursor == 3);
        p = select_audit_set(c, 100 * MB, p.next_cursor);
        REQUIRE(p.set.size() == 3);
        CHECK(p.set[2].id == 4);  // reached on the second audit
        CHECK(p.used == 100 * MB);
    }
    CHECK(audit_cost(1) == 512);
    CHECK(audit_cost(256) == 512);
    CHECK(select_audit_set({}, MB, 5).set.empty());
}

TEST_CASE("dep audit: line texts") {
    ResLine l;
    l.frame = 16;
    l.img = 0xabc;
    l.name = "TAA \"History\"";
    l.sig = "2d:R8_UNORM:4x4x1:m1:l1:s1:u0x13:f0x0:t0";
    l.ord = 2;
    l.policy = Policy::Transfer;
    l.claim = kDevA;
    l.pre = Eq::Differ;
    l.post = Eq::Differ;
    l.cls = AuditClass::StalePropagated;
    l.res.texels = 16;
    l.res.diff_texels = 3;
    l.res.max_delta = 7;
    l.where = Where{true, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1, 2, 0};
    CHECK(format_res(l) ==
          "frame=16 img=0xabc name=\"TAA \\\"History\\\"\" sig=2d:R8_UNORM:4x4x1:m1:l1:s1:u0x13:f0x0:t0 ord=2 policy=transfer claim=a "
          "pre=differ post=differ class=stale_propagated diff_texels=3 texels=16 max_delta=7 first_diff=0/0/1,2,0 skip=-");
    l.where = Where{};
    l.skip = "cap";
    CHECK(format_res(l).find("first_diff=- skip=cap") != std::string::npos);

    AuditAgg a;
    a.add(AuditClass::StalePropagated);
    a.add(AuditClass::StalePropagated);
    a.add(AuditClass::Ok);
    a.skipped_cap = 4;
    const std::string sig = "2d:B8G8R8A8_UNORM:1280x720x1:m1:l1:s1:u0x13:f0x0:t0";
    CHECK(format_suggest(sig, 3, "", "transfer", a) ==
          "image sig=" + sig + " ord=3 policy=transfer   # from 3 audits: ok=1 stale_harmless=0 stale_propagated=2 diverged=0 claim_broken=0 tolerated=0 skipped=0 skipped_cap=4");
    CHECK(format_suggest(sig, 3, "h", "transfer_always", a).rfind("image sig=" + sig + " name=\"h\" policy=transfer when=always   # from", 0) == 0);
    CHECK(format_suggest(sig, 3, "h", "discard", a).find(" policy=discard ") != std::string::npos);
    CHECK(format_suggest(sig, 3, "h", "keep", a).empty());
    CHECK(format_suggest(sig, 3, "h", "victim", a).empty());
    // The suggestion is a valid rule (afr_profile.py make copies it into the next profile).
    const Profile p = parse_profile("version 1\n" + format_suggest(sig, 3, "a \"q\"", "transfer_always", a) + "\n");
    REQUIRE(p.errors.empty());
    REQUIRE(p.rules.size() == 1);
    CHECK(p.rules[0].sel.name_glob == "a \"q\"");
    CHECK(p.rules[0].when == When::Always);
    CHECK(format_summary(0x10, "h", sig, 3, Policy::None, When::Written, a, 3686400) ==
          "img=0x10 name=\"h\" sig=" + sig + " ord=3 policy=none when=written audits=3 ok=1 stale_harmless=0 stale_propagated=2 diverged=0 claim_broken=0 tolerated=0 skipped=0 skipped_cap=4 bytes=3686400 suggest=transfer own_history=0");
}
