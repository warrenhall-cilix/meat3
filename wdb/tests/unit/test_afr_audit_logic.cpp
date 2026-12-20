// AFR Stage 2b P6, the audit's runtime decisions (src/layer/mirror/afr_audit_logic.h) and the comparison as the audit uses it:
// a channel's readback regions, A's bytes against B's, exact and with tolerance for each format class of spec 9.4.
#include <doctest/doctest.h>

#include <cstring>
#include <string>
#include <vector>

#include "layer/mirror/afr_audit_logic.h"

using namespace wdb::mirror::afr;
using namespace wdb::mirror::afr::audit;

TEST_CASE("audit: candidates, scope and the cap") {
    CHECK(is_candidate(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, 1));
    CHECK(is_candidate(VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, 1));
    CHECK(is_candidate(VK_IMAGE_USAGE_STORAGE_BIT, 1));
    CHECK_FALSE(is_candidate(VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, 1));  // an upload
    CHECK_FALSE(is_candidate(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, 4));                         // multisample: not copyable
    CHECK(wants_image(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, 1, false, 0));                      // scope written: every candidate
    CHECK_FALSE(wants_image(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, 1, true, 0));                 // scope profile: matched only
    CHECK(wants_image(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, 1, true, 3));
    CHECK(admit(0, 1u << 20, 1));
    CHECK_FALSE(admit(1, 1u << 20, 1));
    CHECK_FALSE(admit(0, (2u << 20), 1));
    CHECK(admit((1u << 20) - 16, 16, 1));
    CHECK_FALSE(admit(0, 1, 0));
}

TEST_CASE("audit: the pre phase runs at the present before an audit frame, the post phase at its own") {
    // every 8: frames 8, 16, ... are audit frames. end_present of 7 chooses 8.
    CHECK(phase_for(true, false, 7, 8) == Phase::Pre);
    CHECK(phase_for(true, true, 8, 8) == Phase::Post);
    CHECK(phase_for(true, false, 8, 8) == Phase::None);
    CHECK(phase_for(true, false, 6, 8) == Phase::None);
    CHECK(phase_for(true, false, 0, 1) == Phase::Pre);   // frame 1 is the first audit frame for every=1 (f >= every)
    CHECK(phase_for(true, true, 3, 1) == Phase::Post);   // every=1: post always, no pre (the frame before was an audit too)
    CHECK(phase_for(false, false, 7, 8) == Phase::None);
    CHECK(phase_for(true, true, 8, 0) == Phase::None);
    CHECK(next_is_audit(true, true, 7, 8));
    CHECK_FALSE(next_is_audit(true, false, 7, 8));  // no device state: never
    CHECK_FALSE(next_is_audit(false, true, 7, 8));
    CHECK_FALSE(next_is_audit(true, true, 6, 8));
    uint32_t n = 0;
    for (uint64_t f = 0; f < 40; ++f) n += next_is_audit(true, true, f, 8);
    CHECK(n == 5);  // 8, 16, 24, 32, 40
}

TEST_CASE("audit: line levels and knob parsing") {
    CHECK(res_level(dep::AuditClass::Ok) == Level::Debug);
    CHECK(res_level(dep::AuditClass::StalePropagated) == Level::Warn);
    CHECK(res_level(dep::AuditClass::Diverged) == Level::Warn);
    CHECK(res_level(dep::AuditClass::ClaimBroken) == Level::Error);
    CHECK(res_level(dep::AuditClass::StaleHarmless) == Level::Info);
    uint32_t v = 7;
    CHECK(parse_u32("300", &v));
    CHECK(v == 300);
    CHECK_FALSE(parse_u32("", &v));
    CHECK_FALSE(parse_u32("-1", &v));
    CHECK_FALSE(parse_u32("4294967296", &v));
    CHECK_FALSE(parse_u32("8x", &v));
    CHECK(v == 300);
}

namespace {
// One region per aspect, packed back to back at 16-byte aligned offsets, as the transport plans a single-mip image.
dep::CopyPlan plan_of(VkFormat f, uint32_t w, uint32_t h, std::vector<VkImageAspectFlags> aspects) {
    dep::CopyPlan p;
    uint64_t off = 0;
    for (VkImageAspectFlags a : aspects) {
        VkBufferImageCopy r{};
        r.bufferOffset = off;
        r.imageSubresource.aspectMask = a;
        r.imageSubresource.layerCount = 1;
        r.imageExtent = {w, h, 1};
        p.regions.push_back(r);
        off = (off + uint64_t{w} * h * dep::aspect_block_bytes(f, a) + 15) / 16 * 16;
    }
    p.bytes = off;
    return p;
}
dep::ImageDesc desc_of(VkFormat f, uint32_t w, uint32_t h) {
    dep::ImageDesc d;
    d.format = static_cast<uint32_t>(f);
    d.w = w;
    d.h = h;
    return d;
}
uint16_t half_bits(int steps) { return static_cast<uint16_t>(0x3c00 + steps); }  // 1.0 and its neighbours
}  // namespace

TEST_CASE("audit: A against B per format class, exact and within the tolerance") {
    SUBCASE("8-bit UNORM: integer steps") {
        const auto p = plan_of(VK_FORMAT_R8G8B8A8_UNORM, 4, 2, {VK_IMAGE_ASPECT_COLOR_BIT});
        const auto d = desc_of(VK_FORMAT_R8G8B8A8_UNORM, 4, 2);
        std::vector<uint8_t> a(p.bytes, 100), b = a;
        auto r = dep::compare_plan(a.data(), b.data(), p, d, 0);
        CHECK(r.texels == 8);
        CHECK(r.diff_texels == 0);
        b[5] = 103;  // texel 1, green, 3 steps
        r = dep::compare_plan(a.data(), b.data(), p, d, 0);
        CHECK(r.diff_texels == 1);
        CHECK(r.max_delta == 3);
        CHECK(r.first_diff == 4);
        CHECK(dep::eq_of(r, 0) == dep::Eq::Differ);
        CHECK(dep::compare_plan(a.data(), b.data(), p, d, 3).diff_texels == 0);  // WDB_AFR_AUDIT_DELTA=3
        CHECK(dep::eq_of(r, 125000) == dep::Eq::Within);                          // 1 of 8 texels = 125000 ppm
    }
    SUBCASE("16-bit SFLOAT: ULPs") {
        const auto p = plan_of(VK_FORMAT_R16G16B16A16_SFLOAT, 2, 2, {VK_IMAGE_ASPECT_COLOR_BIT});
        const auto d = desc_of(VK_FORMAT_R16G16B16A16_SFLOAT, 2, 2);
        std::vector<uint16_t> a(p.bytes / 2, half_bits(0)), b = a;
        b[6] = half_bits(2);
        const auto* pa = reinterpret_cast<const uint8_t*>(a.data());
        const auto* pb = reinterpret_cast<const uint8_t*>(b.data());
        auto r = dep::compare_plan(pa, pb, p, d, 0);
        CHECK(r.diff_texels == 1);
        CHECK(r.max_delta == 2);
        CHECK(dep::compare_plan(pa, pb, p, d, 2).diff_texels == 0);
        CHECK(dep::compare_plan(pa, pa, p, d, 0).diff_texels == 0);
    }
    SUBCASE("32-bit SFLOAT colour and D32 depth: ULPs") {
        for (VkFormat f : {VK_FORMAT_R32_SFLOAT, VK_FORMAT_D32_SFLOAT}) {
            const VkImageAspectFlags asp = f == VK_FORMAT_D32_SFLOAT ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
            const auto p = plan_of(f, 3, 1, {asp});
            const auto d = desc_of(f, 3, 1);
            float fa[3] = {0.5f, 1.0f, 2.0f}, fb[3] = {0.5f, 1.0f, 2.0f};
            uint32_t bits;
            std::memcpy(&bits, &fb[2], 4);
            bits += 1;
            std::memcpy(&fb[2], &bits, 4);
            auto r = dep::compare_plan(reinterpret_cast<uint8_t*>(fa), reinterpret_cast<uint8_t*>(fb), p, d, 0);
            CHECK(r.diff_texels == 1);
            CHECK(r.max_delta == 1);
            CHECK(dep::compare_plan(reinterpret_cast<uint8_t*>(fa), reinterpret_cast<uint8_t*>(fb), p, d, 1).diff_texels == 0);
        }
    }
    SUBCASE("D24 + stencil: two regions, packed depth and 8-bit stencil") {
        const auto p = plan_of(VK_FORMAT_D24_UNORM_S8_UINT, 2, 2, {VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_ASPECT_STENCIL_BIT});
        const auto d = desc_of(VK_FORMAT_D24_UNORM_S8_UINT, 2, 2);
        REQUIRE(p.regions.size() == 2);
        std::vector<uint8_t> a(p.bytes, 0), b = a;
        b[3] = 0xff;  // the undefined top byte of a D24 texel: masked, equal
        CHECK(dep::compare_plan(a.data(), b.data(), p, d, 0).diff_texels == 0);
        b[p.regions[1].bufferOffset + 1] = 2;  // stencil of texel 1
        auto r = dep::compare_plan(a.data(), b.data(), p, d, 0);
        CHECK(r.diff_texels == 1);
        CHECK(r.max_delta == 2);
        CHECK(dep::compare_plan(a.data(), b.data(), p, d, 2).diff_texels == 0);
    }
    SUBCASE("other formats: per byte") {
        const auto p = plan_of(VK_FORMAT_A2B10G10R10_UNORM_PACK32, 2, 1, {VK_IMAGE_ASPECT_COLOR_BIT});
        const auto d = desc_of(VK_FORMAT_A2B10G10R10_UNORM_PACK32, 2, 1);
        std::vector<uint8_t> a(p.bytes, 0), b = a;
        b[4] = 5;
        auto r = dep::compare_plan(a.data(), b.data(), p, d, 0);
        CHECK(r.diff_texels == 1);
        CHECK(r.max_delta == 5);
        CHECK(dep::compare_plan(a.data(), b.data(), p, d, 5).diff_texels == 0);
    }
}

TEST_CASE("audit: an unsynchronised history is stale_propagated and suggests transfer; with the profile it is ok") {
    // Without a profile: pre differs (each device holds its own history), post differs (it reached the output).
    dep::AuditAgg no_prof;
    for (int i = 0; i < 3; ++i) no_prof.add(dep::classify(dep::Policy::None, dep::Eq::Differ, dep::Eq::Differ, false));
    CHECK(std::string(dep::suggest(dep::Policy::None, dep::When::Written, no_prof)) == "transfer");
    const std::string line = dep::format_suggest("2d:R8G8B8A8_UNORM:320x240", 0, "", "transfer", no_prof);
    CHECK(line.rfind("image sig=2d:R8G8B8A8_UNORM:320x240 ord=0 policy=transfer", 0) == 0);
    // With the profile: the transfer at the present before made both current.
    dep::AuditAgg prof;
    for (int i = 0; i < 3; ++i) prof.add(dep::classify(dep::Policy::Transfer, dep::Eq::Equal, dep::Eq::Equal, true));
    CHECK(prof.ok == 3);
    CHECK(std::string(dep::suggest(dep::Policy::Transfer, dep::When::Written, prof)) == "keep");
    // A target fully rewritten every frame: stale at frame start, equal after: harmless, no line.
    dep::AuditAgg rt;
    rt.add(dep::classify(dep::Policy::None, dep::Eq::Differ, dep::Eq::Equal, false));
    CHECK(rt.stale_harmless == 1);
    CHECK(dep::format_suggest("s", 0, "", dep::suggest(dep::Policy::None, dep::When::Written, rt), rt).empty());
}
