// AFR Stage 2b P4 pure logic (src/layer/mirror/afr_results_logic.h, afr_results_ring.h): why bits, ranges and masking,
// footprints, query bookkeeping and runs, the AFR_RESULTS line, the record ring and the delivery state machine. Each
// scenario of docs/stage2b/P4-results.md and of its critique (problems 1-12) that pure logic can carry is a test here;
// the critique's problem number is in the test name.
#include <doctest/doctest.h>

#include <map>
#include <random>
#include <set>
#include <string>

#include "layer/mirror/afr_results_logic.h"
#include "layer/mirror/afr_results_ring.h"

using namespace wdb::mirror::afr;

// ---- why bits --------------------------------------------------------------------------------------------------------

TEST_CASE("afr results: why names round trip, forcing mask") {
    std::set<std::string> names;
    for (uint32_t b = 0; b < kWhyBits; ++b) {
        const uint32_t bit = 1u << b;
        const std::string n = why_name(bit);
        CHECK(n != "?");
        CHECK(names.insert(n).second);
        CHECK(why_from_name(n.c_str()) == bit);
    }
    CHECK(std::string(why_name(0)) == "?");
    CHECK(std::string(why_name(kWhyTimestamp | kWhyEvent)) == "?");
    CHECK(std::string(why_name(kWhyRbGpuRead)) == "rb_gpu_read");
    CHECK(why_from_name("nonsense") == 0);
    CHECK((kWhyForcingMask & kWhyQuery) == 0);
    CHECK((kWhyForcingMask & kWhyRb) == 0);
    for (uint32_t bit : {kWhyTimestamp, kWhyEvent, kWhyQueryOther, kWhyRbUnpaired, kWhyRbShadow, kWhyRbUnsized, kWhyRbStorage,
                         kWhyRecFull, kWhyOther, kWhyQueryProbation, kWhyQueryCross, kWhyRingFull, kWhyQueueOverflow, kWhyRbGpuRead,
                         kWhyBufStorage, kWhyBufUnreflected, kWhyBufBda, kWhyBufXfer}) {
        CHECK((kWhyForcingMask & bit) == bit);
        CHECK(rs_both(bit) != RS::kCount);
        CHECK(std::string(rs_name(rs_both(bit))) == std::string("both_") + why_name(bit));
    }
    CHECK(rs_both(kWhyQuery) == RS::kCount);
    CHECK(rs_both(kWhyRb) == RS::kCount);
    // Ruling 60: the buffer-write reasons force, have names, and stay below the recon's kP4Both bit (dep.h, bit 31).
    CHECK(std::string(why_name(kWhyBufStorage)) == "buf_storage");
    CHECK(std::string(why_name(kWhyBufXfer)) == "buf_xfer");
    CHECK((kWhyForcingMask & kWhyBufMask) == kWhyBufMask);
    CHECK(kWhyBits <= 31);
}

TEST_CASE("afr results: count_both_reasons counts once per forcing reason, never the informational bits") {
    uint64_t v[kResStatCount] = {};
    count_both_reasons(kWhyTimestamp | kWhyQueryCross | kWhyQuery | kWhyRb, v);
    count_both_reasons(kWhyTimestamp, v);
    CHECK(v[static_cast<size_t>(RS::both_timestamp)] == 2);
    CHECK(v[static_cast<size_t>(RS::both_query_cross)] == 1);
    uint64_t sum = 0;
    for (uint64_t x : v) sum += x;
    CHECK(sum == 3);
}

// ---- ranges ----------------------------------------------------------------------------------------------------------

namespace {
std::vector<bool> bitmap(const StridedRange& r, size_t n) {
    std::vector<bool> m(n, false);
    if (sr_empty(r)) return m;
    for (uint32_t i = 0; i < r.count; ++i)
        for (uint64_t b = 0; b < r.len; ++b) {
            const uint64_t p = r.off + uint64_t{i} * r.pitch + b;
            if (p < n) m[p] = true;
        }
    return m;
}
StridedRange rand_range(std::mt19937& g, uint64_t span) {
    std::uniform_int_distribution<uint64_t> off(0, span / 2), len(0, 12), pitch(0, 20);
    std::uniform_int_distribution<uint32_t> cnt(0, 6);
    return StridedRange{off(g), len(g), pitch(g), cnt(g)};
}
}  // namespace

TEST_CASE("afr results: sr_hits and overlaps agree with a byte map") {
    std::mt19937 g(1234);
    const size_t N = 256;
    for (int it = 0; it < 20000; ++it) {
        const StridedRange a = rand_range(g, N), b = rand_range(g, N);
        const auto ma = bitmap(a, N), mb = bitmap(b, N);
        bool any = false;
        for (size_t i = 0; i < N; ++i) any = any || (ma[i] && mb[i]);
        CHECK(overlaps(a, b) == any);
        CHECK(overlaps(b, a) == any);
        std::uniform_int_distribution<uint64_t> p(0, N - 1);
        uint64_t s = p(g), e = p(g);
        if (s > e) std::swap(s, e);
        bool hit = false;
        for (uint64_t i = s; i < e; ++i) hit = hit || ma[i];
        CHECK(sr_hits(a, s, e) == hit);
    }
}

TEST_CASE("afr results: subtract_row cases") {
    Span out[8];
    const StridedRange row{100, 50, 0, 1};
    SUBCASE("no mask") {
        REQUIRE(subtract_row(row, 0, nullptr, 0, out, 8) == 1);
        CHECK(out[0] == Span{100, 50});
    }
    SUBCASE("full mask") {
        const StridedRange m = sr_span(90, 100);
        CHECK(subtract_row(row, 0, &m, 1, out, 8) == 0);
    }
    SUBCASE("middle hole") {
        const StridedRange m = sr_span(110, 10);
        REQUIRE(subtract_row(row, 0, &m, 1, out, 8) == 2);
        CHECK(out[0] == Span{100, 10});
        CHECK(out[1] == Span{120, 30});
    }
    SUBCASE("multiple masks, overlapping and touching") {
        const StridedRange m[3] = {sr_span(105, 5), sr_span(108, 4), sr_span(140, 20)};
        REQUIRE(subtract_row(row, 0, m, 3, out, 8) == 2);
        CHECK(out[0] == Span{100, 5});
        CHECK(out[1] == Span{112, 28});
    }
    SUBCASE("strided mask crossing rows") {
        const StridedRange r{0, 16, 32, 4};             // rows at 0, 32, 64, 96
        const StridedRange m{8, 4, 16, 8};               // 4 bytes every 16 from 8
        REQUIRE(subtract_row(r, 2, &m, 1, out, 8) == 2);  // row 64..80 minus 72..76
        CHECK(out[0] == Span{64, 8});
        CHECK(out[1] == Span{76, 4});
    }
    SUBCASE("row index past the range") { CHECK(subtract_row(row, 1, nullptr, 0, out, 8) == 0); }
    SUBCASE("overflow -> cap + 1") {
        const StridedRange comb{101, 1, 2, 24};  // 24 one-byte holes: 25 pieces
        CHECK(subtract_row(row, 0, &comb, 1, out, 8) == 9);
    }
    SUBCASE("too many mask intervals -> cap + 1") {
        const StridedRange big{0, 100000, 0, 1};
        const StridedRange comb{0, 1, 2, 50000};
        std::vector<Span> o(60000);
        CHECK(subtract_row(big, 0, &comb, 1, o.data(), o.size()) == o.size() + 1);
    }
}

TEST_CASE("afr results: subtract_row agrees with a byte map") {
    std::mt19937 g(99);
    const size_t N = 256;
    for (int it = 0; it < 5000; ++it) {
        const StridedRange r = rand_range(g, N);
        StridedRange m[4];
        std::uniform_int_distribution<size_t> nm(0, 4);
        const size_t k = nm(g);
        std::vector<bool> masked(N, false);
        for (size_t i = 0; i < k; ++i) {
            m[i] = rand_range(g, N);
            const auto b = bitmap(m[i], N);
            for (size_t j = 0; j < N; ++j) masked[j] = masked[j] || b[j];
        }
        for (uint32_t row = 0; row < r.count; ++row) {
            Span out[64];
            const size_t n = subtract_row(r, row, m, k, out, 64);
            REQUIRE(n <= 64);
            std::vector<bool> got(N, false);
            uint64_t prev_end = 0;
            for (size_t i = 0; i < n; ++i) {
                CHECK(out[i].len > 0);
                CHECK(out[i].off >= prev_end);  // sorted, disjoint
                prev_end = out[i].off + out[i].len;
                for (uint64_t b = out[i].off; b < out[i].off + out[i].len; ++b)
                    if (b < N) got[b] = true;
            }
            const Span rw = sr_row(r, row);
            for (uint64_t b = rw.off; b < rw.off + rw.len && b < N; ++b) CHECK(got[b] == !masked[b]);
        }
    }
}

// ---- footprints ------------------------------------------------------------------------------------------------------

TEST_CASE("afr results: transfer footprints") {
    Footprint f = fp_buffer_copy(VkBufferCopy{0, 256, 64});
    REQUIRE(f.ok);
    REQUIRE(f.n == 1);
    CHECK(f.r[0].off == 256);
    CHECK(sr_bytes(f.r[0]) == 64);

    f = fp_fill(16, VK_WHOLE_SIZE, 103);  // (103 - 16) & ~3 = 84
    REQUIRE(f.ok);
    CHECK(sr_bytes(f.r[0]) == 84);
    CHECK(!fp_fill(200, VK_WHOLE_SIZE, 100).ok);
    f = fp_fill(100, VK_WHOLE_SIZE, 100);
    CHECK(f.ok);
    CHECK(f.n == 0);
    f = fp_fill(8, 12, 100);
    CHECK(f.r[0].off == 8);
    CHECK(sr_bytes(f.r[0]) == 12);
    f = fp_update(4, 8);
    CHECK(f.r[0].off == 4);
    CHECK(sr_bytes(f.r[0]) == 8);
    f = fp_marker(40);
    CHECK(f.r[0].off == 40);
    CHECK(sr_bytes(f.r[0]) == 4);

    // fp_place: clip check against the requirement size, then allocation offsets
    f = fp_update(96, 8);
    CHECK(!fp_place(f, 1000, 100));
    f = fp_update(92, 8);
    REQUIRE(fp_place(f, 1000, 100));
    CHECK(f.r[0].off == 1092);
    Footprint bad;
    CHECK(!fp_place(bad, 0, 100));
}

TEST_CASE("afr results: query copy footprints") {
    Footprint f = fp_query_copy(0, 16, 4, 1, 0);  // 4-byte value, stride 16
    REQUIRE(f.ok);
    CHECK(f.r[0].len == 4);
    CHECK(f.r[0].pitch == 16);
    CHECK(f.r[0].count == 4);
    f = fp_query_copy(8, 32, 2, 1, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
    CHECK(f.r[0].off == 8);
    CHECK(f.r[0].len == 16);
    f = fp_query_copy(0, 64, 3, 2, VK_QUERY_RESULT_WITH_STATUS_BIT_KHR);  // xfb: 2 values + status
    CHECK(f.r[0].len == 12);
    f = fp_query_copy(0, 0, 1, 1, 0);  // stride 0 with one query
    REQUIRE(f.ok);
    CHECK(sr_bytes(f.r[0]) == 4);
    CHECK(!fp_query_copy(0, 0, 2, 1, 0).ok);  // stride 0 with several: invalid
    CHECK(!fp_query_copy(0, 8, 1, 0, 0).ok);  // unknown value count
    // stride smaller than the element: rows overlap, treated as one block
    f = fp_query_copy(0, 4, 3, 2, 0);
    CHECK(sr_contiguous(f.r[0]));
    CHECK(sr_bytes(f.r[0]) == 16);
}

// Found on RADV (one card as two devices, exec=owner, 2026-11-20): a swapchain image's reserved bits were kResPresent = 1 and
// read as VK_FORMAT_R4G4_UNORM_PACK8, so a copy of two texels into a 16-byte readback buffer delivered bytes 0 and 4 only.
// The wrapper bits (wr_set_image_format / wr_image_format, runtime.h) are tested in test_mirror_unwrap.cpp ("wrapper reserved
// bits"); this is the footprint the right format gives, and the one the wrong format gave.
TEST_CASE("afr results: a swapchain image copy's footprint follows the swapchain's format") {
    VkBufferImageCopy c{};
    c.bufferOffset = 4;
    c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    c.imageExtent = {1, 1, 1};
    const Footprint f = fp_buffer_image_copy(c, VK_FORMAT_B8G8R8A8_UNORM);
    REQUIRE(f.ok);
    REQUIRE(f.n == 1);
    CHECK(f.r[0].off == 4);
    CHECK(f.r[0].len == 4);
    const Footprint bad = fp_buffer_image_copy(c, VK_FORMAT_R4G4_UNORM_PACK8);  // the old misreading: one byte per texel
    REQUIRE(bad.ok);
    CHECK(bad.r[0].len == 1);
    CHECK(copy_texel_bytes(VK_FORMAT_UNDEFINED, VK_IMAGE_ASPECT_COLOR_BIT) == 0);  // format unknown: the copy is unsized
}

TEST_CASE("afr results: copy_texel_bytes") {
    CHECK(copy_texel_bytes(VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT) == 4);
    CHECK(copy_texel_bytes(VK_FORMAT_R32G32B32A32_SFLOAT, VK_IMAGE_ASPECT_COLOR_BIT) == 16);
    CHECK(copy_texel_bytes(VK_FORMAT_BC1_RGB_UNORM_BLOCK, VK_IMAGE_ASPECT_COLOR_BIT) == 8);
    CHECK(copy_texel_bytes(VK_FORMAT_D16_UNORM, VK_IMAGE_ASPECT_DEPTH_BIT) == 2);
    CHECK(copy_texel_bytes(VK_FORMAT_X8_D24_UNORM_PACK32, VK_IMAGE_ASPECT_DEPTH_BIT) == 4);
    CHECK(copy_texel_bytes(VK_FORMAT_D24_UNORM_S8_UINT, VK_IMAGE_ASPECT_DEPTH_BIT) == 4);
    CHECK(copy_texel_bytes(VK_FORMAT_D24_UNORM_S8_UINT, VK_IMAGE_ASPECT_STENCIL_BIT) == 1);
    CHECK(copy_texel_bytes(VK_FORMAT_D32_SFLOAT_S8_UINT, VK_IMAGE_ASPECT_DEPTH_BIT) == 4);
    CHECK(copy_texel_bytes(VK_FORMAT_D32_SFLOAT_S8_UINT, VK_IMAGE_ASPECT_STENCIL_BIT) == 1);
    CHECK(copy_texel_bytes(VK_FORMAT_D16_UNORM_S8_UINT, VK_IMAGE_ASPECT_DEPTH_BIT) == 2);
    CHECK(copy_texel_bytes(VK_FORMAT_S8_UINT, VK_IMAGE_ASPECT_STENCIL_BIT) == 1);
    CHECK(copy_texel_bytes(VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_DEPTH_BIT) == 0);
    CHECK(copy_texel_bytes(VK_FORMAT_D32_SFLOAT, VK_IMAGE_ASPECT_COLOR_BIT) == 0);
    CHECK(copy_texel_bytes(VK_FORMAT_G8_B8R8_2PLANE_420_UNORM, VK_IMAGE_ASPECT_COLOR_BIT) == 0);
    CHECK(copy_texel_bytes(VK_FORMAT_G8_B8R8_2PLANE_420_UNORM, VK_IMAGE_ASPECT_PLANE_0_BIT) == 0);
    CHECK(copy_texel_bytes(VK_FORMAT_UNDEFINED, VK_IMAGE_ASPECT_COLOR_BIT) == 0);
    CHECK(copy_texel_bytes(static_cast<VkFormat>(0x7FFF0000), VK_IMAGE_ASPECT_COLOR_BIT) == 0);
}

namespace {
VkBufferImageCopy bic(uint64_t off, uint32_t row_len, uint32_t img_h, uint32_t w, uint32_t h, uint32_t d, uint32_t layers,
                      VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT) {
    VkBufferImageCopy c{};
    c.bufferOffset = off;
    c.bufferRowLength = row_len;
    c.bufferImageHeight = img_h;
    c.imageSubresource = {aspect, 0, 0, layers};
    c.imageExtent = {w, h, d};
    return c;
}
}  // namespace

TEST_CASE("afr results: buffer-image copy footprints") {
    SUBCASE("tight rows (rowLength 0): one contiguous block per slice") {
        Footprint f = fp_buffer_image_copy(bic(64, 0, 0, 16, 8, 1, 1), VK_FORMAT_R8G8B8A8_UNORM);
        REQUIRE(f.ok);
        REQUIRE(f.n == 1);
        CHECK(f.r[0].off == 64);
        CHECK(f.r[0].len == 64);
        CHECK(f.r[0].pitch == 64);
        CHECK(f.r[0].count == 8);
        CHECK(sr_contiguous(f.r[0]));
        CHECK(sr_bytes(f.r[0]) == 512);
    }
    SUBCASE("rowLength 32 for a 16-wide copy: strided rows, gaps untouched (the afr_readback scenario)") {
        Footprint f = fp_buffer_image_copy(bic(0, 32, 0, 16, 8, 1, 1), VK_FORMAT_R8G8B8A8_UNORM);
        REQUIRE(f.ok);
        CHECK(f.r[0].len == 64);
        CHECK(f.r[0].pitch == 128);
        CHECK(!sr_contiguous(f.r[0]));
        CHECK(sr_bytes(f.r[0]) == 512);
        CHECK(sr_end(f.r[0]) == 7 * 128 + 64);
    }
    SUBCASE("BC1: 4x4 blocks of 8 bytes, partial blocks round up") {
        Footprint f = fp_buffer_image_copy(bic(0, 0, 0, 10, 6, 1, 1), VK_FORMAT_BC1_RGBA_UNORM_BLOCK);
        REQUIRE(f.ok);
        CHECK(f.r[0].len == 3 * 8);
        CHECK(f.r[0].count == 2);
    }
    SUBCASE("depth / stencil aspects of D24S8") {
        Footprint d = fp_buffer_image_copy(bic(0, 0, 0, 4, 4, 1, 1, VK_IMAGE_ASPECT_DEPTH_BIT), VK_FORMAT_D24_UNORM_S8_UINT);
        Footprint s = fp_buffer_image_copy(bic(0, 0, 0, 4, 4, 1, 1, VK_IMAGE_ASPECT_STENCIL_BIT), VK_FORMAT_D24_UNORM_S8_UINT);
        REQUIRE(d.ok);
        REQUIRE(s.ok);
        CHECK(sr_bytes(d.r[0]) == 64);
        CHECK(sr_bytes(s.r[0]) == 16);
    }
    SUBCASE("3D depth slices with an image height") {
        Footprint f = fp_buffer_image_copy(bic(0, 8, 6, 4, 4, 3, 1), VK_FORMAT_R8_UNORM);
        REQUIRE(f.ok);
        REQUIRE(f.n == 3);
        CHECK(f.r[1].off == 48);  // slice pitch = imageHeight 6 * row pitch 8
        CHECK(f.r[2].off == 96);
        CHECK(f.r[0].pitch == 8);
        CHECK(f.r[0].len == 4);
    }
    SUBCASE("array layers") {
        Footprint f = fp_buffer_image_copy(bic(16, 0, 0, 2, 2, 1, 5), VK_FORMAT_R32_UINT);
        REQUIRE(f.ok);
        REQUIRE(f.n == 5);
        CHECK(f.r[4].off == 16 + 4 * 16);
    }
    SUBCASE("unsized cases") {
        CHECK(!fp_buffer_image_copy(bic(0, 0, 0, 4, 4, 1, VK_REMAINING_ARRAY_LAYERS), VK_FORMAT_R8_UNORM).ok);
        CHECK(!fp_buffer_image_copy(bic(0, 0, 0, 4, 4, 1, 1), VK_FORMAT_UNDEFINED).ok);
        CHECK(!fp_buffer_image_copy(bic(0, 0, 0, 4, 4, 1, 65), VK_FORMAT_R8_UNORM).ok);
        CHECK(fp_buffer_image_copy(bic(0, 0, 0, 4, 4, 1, 64), VK_FORMAT_R8_UNORM).ok);
        CHECK(!fp_buffer_image_copy(bic(0, 0, 0, 4, 4, 1, 1), VK_FORMAT_G8_B8R8_2PLANE_420_UNORM).ok);
        CHECK(!fp_buffer_image_copy(bic(0, 0, 0, 4, 4, 1, 1, VK_IMAGE_ASPECT_PLANE_1_BIT), VK_FORMAT_G8_B8R8_2PLANE_420_UNORM).ok);
        CHECK(!fp_buffer_image_copy(bic(0, 2, 0, 4, 4, 1, 1), VK_FORMAT_R8_UNORM).ok);  // rowLength < width
        CHECK(!fp_buffer_image_copy(bic(0, 0, 0, 4, 4, 1, 1, VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT),
                                    VK_FORMAT_D24_UNORM_S8_UINT)
                   .ok);
    }
    SUBCASE("copy2 matches copy") {
        VkBufferImageCopy2 c2{};
        c2.sType = VK_STRUCTURE_TYPE_BUFFER_IMAGE_COPY_2;
        c2.bufferOffset = 8;
        c2.bufferRowLength = 32;
        c2.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        c2.imageExtent = {16, 8, 1};
        Footprint a = fp_buffer_image_copy2(c2, VK_FORMAT_R8G8B8A8_UNORM);
        Footprint b = fp_buffer_image_copy(bic(8, 32, 0, 16, 8, 1, 1), VK_FORMAT_R8G8B8A8_UNORM);
        REQUIRE(a.ok);
        CHECK(a.r[0].off == b.r[0].off);
        CHECK(a.r[0].pitch == b.r[0].pitch);
    }
}

// ---- queries: types --------------------------------------------------------------------------------------------------

TEST_CASE("afr results: query_values and coverage for every VkQueryType") {
    struct T {
        VkQueryType t;
        uint32_t values;
        bool covered, covered_raw;
    };
    const VkQueryPipelineStatisticFlags three = VK_QUERY_PIPELINE_STATISTIC_INPUT_ASSEMBLY_VERTICES_BIT |
                                                VK_QUERY_PIPELINE_STATISTIC_FRAGMENT_SHADER_INVOCATIONS_BIT |
                                                VK_QUERY_PIPELINE_STATISTIC_COMPUTE_SHADER_INVOCATIONS_BIT;
    const T table[] = {
        {VK_QUERY_TYPE_OCCLUSION, 1, true, true},
        {VK_QUERY_TYPE_PIPELINE_STATISTICS, 3, true, true},
        {VK_QUERY_TYPE_TIMESTAMP, 1, false, true},
        {VK_QUERY_TYPE_RESULT_STATUS_ONLY_KHR, 0, false, false},
        {VK_QUERY_TYPE_TRANSFORM_FEEDBACK_STREAM_EXT, 2, true, true},
        {VK_QUERY_TYPE_PERFORMANCE_QUERY_KHR, 0, false, false},
        {VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR, 0, false, false},
        {VK_QUERY_TYPE_ACCELERATION_STRUCTURE_SERIALIZATION_SIZE_KHR, 0, false, false},
        {VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_NV, 0, false, false},
        {VK_QUERY_TYPE_TIME_ELAPSED_QCOM, 0, false, false},
        {VK_QUERY_TYPE_PERFORMANCE_QUERY_INTEL, 0, false, false},
        {VK_QUERY_TYPE_VIDEO_ENCODE_FEEDBACK_KHR, 0, false, false},
        {VK_QUERY_TYPE_MESH_PRIMITIVES_GENERATED_EXT, 1, true, true},
        {VK_QUERY_TYPE_PRIMITIVES_GENERATED_EXT, 1, true, true},
        {VK_QUERY_TYPE_ACCELERATION_STRUCTURE_SERIALIZATION_BOTTOM_LEVEL_POINTERS_KHR, 0, false, false},
        {VK_QUERY_TYPE_ACCELERATION_STRUCTURE_SIZE_KHR, 0, false, false},
        {VK_QUERY_TYPE_MICROMAP_SERIALIZATION_SIZE_EXT, 0, false, false},
        {VK_QUERY_TYPE_MICROMAP_COMPACTED_SIZE_EXT, 0, false, false},
    };
    for (const T& x : table) {
        CAPTURE(x.t);
        CHECK(query_values(x.t, three) == x.values);
        CHECK(query_type_covered(x.t, false) == x.covered);
        CHECK(query_type_covered(x.t, true) == x.covered_raw);
        if (x.covered_raw) CHECK(query_values(x.t, three) > 0);  // every covered type can be lost-filled and sized
    }
}

TEST_CASE("afr results: owner packing") {
    const uint64_t p = qown_pack(kOwnB, 13, 123456789);
    CHECK(qown_owner(p) == kOwnB);
    CHECK(qown_slot(p) == 13);
    CHECK(qown_seq(p) == 123456789);
    CHECK(qown_seq(qown_pack(kOwnA, 63, kQownSeqMax)) == kQownSeqMax);
    CHECK(qown_after(kDevA | kDevB, 5, 9) == qown_pack(kOwnBoth, 0, 0));
    CHECK(qown_after(kDevA, 5, 9) == qown_pack(kOwnA, 0, 0));
    CHECK(qown_after(kDevB, 5, 9) == qown_pack(kOwnB, 5, 9));
    CHECK(qown_after(0, 5, 9) == 0);
}

// ---- record time -----------------------------------------------------------------------------------------------------

TEST_CASE("afr results: record-time query notes, self-contained copies, Cross at record time") {
    QueryPoolCore p(VK_QUERY_TYPE_OCCLUSION, 0, 16);
    AfrCbRec r;
    CHECK(rec_note_query(r, &p, 0, 4, QueryOp::Reset, 0, true).why == kWhyQuery);
    rec_note_query(r, &p, 0, 1, QueryOp::Begin, 0, true);
    rec_note_query(r, &p, 0, 1, QueryOp::End, 0, true);
    rec_note_query(r, &p, 1, 1, QueryOp::Begin, 0, true);
    rec_note_query(r, &p, 1, 1, QueryOp::End, 0, true);
    NoteOut o = rec_note_query(r, &p, 0, 2, QueryOp::Copy, VK_QUERY_RESULT_WAIT_BIT, true);
    CHECK(r.q.back().self);
    CHECK(r.q.back().wait);
    CHECK(!o.cross_first);
    CHECK(p.st() == PoolState::Probation);
    CHECK(r.has_ends());

    SUBCASE("a reset after the end makes the copy not self-contained") {
        rec_note_query(r, &p, 1, 1, QueryOp::Reset, 0, true);
        o = rec_note_query(r, &p, 0, 2, QueryOp::Copy, 0, true);
        CHECK(!r.q.back().self);
        CHECK(o.cross_first);
        CHECK(p.st() == PoolState::Cross);
        CHECK(!rec_note_query(r, &p, 0, 3, QueryOp::Copy, 0, true).cross_first);  // logged once per pool
    }
    SUBCASE("a copy of queries ended elsewhere: Cross in a primary") {
        o = rec_note_query(r, &p, 0, 3, QueryOp::Copy, 0, true);
        CHECK(!r.q.back().self);
        CHECK(o.cross_first);
    }
    SUBCASE("critique 11d: in a secondary the decision waits for the merge") {
        QueryPoolCore p2(VK_QUERY_TYPE_OCCLUSION, 0, 8);
        AfrCbRec sec;
        o = rec_note_query(sec, &p2, 2, 1, QueryOp::Copy, VK_QUERY_RESULT_WAIT_BIT, false);
        CHECK(!o.cross_first);
        CHECK(p2.st() == PoolState::Probation);
        // the primary ended query 2 before vkCmdExecuteCommands: self-contained, never Cross
        AfrCbRec prim;
        rec_note_query(prim, &p2, 2, 1, QueryOp::Begin, 0, true);
        rec_note_query(prim, &p2, 2, 1, QueryOp::End, 0, true);
        QueryPoolCore* crossed[4];
        size_t nc = 9;
        NoteOut m = rec_merge_secondary(prim, sec, crossed, 4, &nc);
        CHECK(nc == 0);
        CHECK(prim.q.back().self);
        CHECK((m.why & kWhyQuery) != 0);
        CHECK(p2.st() == PoolState::Probation);
        // merged into a primary that did not end it: Cross at the merge
        AfrCbRec prim2;
        m = rec_merge_secondary(prim2, sec, crossed, 4, &nc);
        CHECK(nc == 1);
        CHECK(crossed[0] == &p2);
        CHECK(p2.st() == PoolState::Cross);
    }
}

TEST_CASE("afr results: ended intervals merge across separate ends") {
    QueryPoolCore p(VK_QUERY_TYPE_OCCLUSION, 0, 64);
    AfrCbRec r;
    for (uint32_t q : {5u, 3u, 4u, 7u, 6u}) rec_note_query(r, &p, q, 1, QueryOp::End, 0, true);
    CHECK(r.ended.size() == 1);
    rec_note_query(r, &p, 3, 5, QueryOp::Copy, 0, true);
    CHECK(r.q.back().self);
    rec_note_query(r, &p, 2, 5, QueryOp::Copy, 0, true);
    CHECK(!r.q.back().self);
    rec_note_query(r, &p, 5, 1, QueryOp::Reset, 0, true);  // splits 3..8 into 3..5 and 6..8
    CHECK(r.ended.size() == 2);
    rec_note_query(r, &p, 6, 2, QueryOp::Copy, 0, true);
    CHECK(r.q.back().self);
}

TEST_CASE("afr results: record caps give kWhyRecFull") {
    QueryPoolCore p(VK_QUERY_TYPE_OCCLUSION, 0, 4);
    AfrCbRec r;
    for (size_t i = 0; i < kMaxCbQueryUses; ++i) rec_note_query(r, &p, 0, 1, QueryOp::Begin, 0, true);
    CHECK(rec_note_query(r, &p, 0, 1, QueryOp::End, 0, true).why == kWhyRecFull);
    CHECK(r.q.size() == kMaxCbQueryUses);

    AfrCbRec w;
    int alloc = 0;
    Footprint f = fp_update(0, 4);
    for (size_t i = 0; i < kMaxCbRanges; ++i) CHECK(rec_note_rb(w, &alloc, f) == kWhyRb);
    CHECK(rec_note_rb(w, &alloc, f) == kWhyRecFull);
    CHECK(w.rb.size() == kMaxCbRanges);
    Footprint empty = fp_fill(4, VK_WHOLE_SIZE, 4);
    AfrCbRec e;
    CHECK(rec_note_rb(e, &alloc, empty) == 0);

    AfrCbRec rd;
    std::vector<int> allocs(kMaxCbReads + 1);
    for (size_t i = 0; i < kMaxCbReads; ++i) rec_note_read(rd, &allocs[i]);
    rec_note_read(rd, &allocs[0]);  // dedup
    CHECK(rd.reads.size() == kMaxCbReads);
    CHECK(!rd.reads_all);
    rec_note_read(rd, &allocs[kMaxCbReads]);
    CHECK(rd.reads_all);
    CHECK(rd.reads.empty());
    for (size_t i = 0; i <= kMaxCbSets; ++i) rec_note_set(rd, &allocs[i % allocs.size()]);
    CHECK(rd.sets_all);
    rd.clear();
    CHECK(!rd.reads_all);
    CHECK(!rd.sets_all);
    CHECK(!rd.has_results());
}

TEST_CASE("afr results: secondary merge carries ranges, reads, sets and overflow") {
    int a = 0, b = 0, s = 0;
    AfrCbRec sec, prim;
    rec_note_rb(sec, &a, fp_update(0, 16));
    rec_note_read(sec, &b);
    rec_note_set(sec, &s);
    size_t nc = 0;
    NoteOut m = rec_merge_secondary(prim, sec, nullptr, 0, &nc);
    CHECK(m.why == kWhyRb);
    CHECK(prim.rb.size() == 1);
    CHECK(prim.reads.size() == 1);
    CHECK(prim.sets.size() == 1);
    sec.reads_all = true;
    rec_merge_secondary(prim, sec, nullptr, 0, &nc);
    CHECK(prim.reads_all);
    AfrCbRec big;
    big.rb.resize(kMaxCbRanges);
    CHECK((rec_merge_secondary(prim, big, nullptr, 0, &nc).why & kWhyRecFull) != 0);
}

// ---- submit time: query owner bookkeeping ----------------------------------------------------------------------------

namespace {
AfrCbRec frame_rec(QueryPoolCore& p, uint32_t q, bool copy_self = false) {
    AfrCbRec r;
    rec_note_query(r, &p, q, 1, QueryOp::Reset, 0, true);
    rec_note_query(r, &p, q, 1, QueryOp::Begin, 0, true);
    rec_note_query(r, &p, q, 1, QueryOp::End, 0, true);
    if (copy_self) rec_note_query(r, &p, q, 1, QueryOp::Copy, VK_QUERY_RESULT_WAIT_BIT, true);
    return r;
}
}  // namespace

TEST_CASE("afr results: probation for kQueryProbationFrames frames, then Owned") {
    QueryPoolCore p(VK_QUERY_TYPE_OCCLUSION, 0, 4);
    AfrCbRec r = frame_rec(p, 0);
    CHECK(query_dyn_reasons(&r, 10) == kWhyQueryProbation);
    CHECK(p.first_frame.load() == 10);
    CHECK(query_dyn_reasons(&r, 11) == kWhyQueryProbation);
    CHECK(query_dyn_reasons(&r, 10 + kQueryProbationFrames) == 0);
    CHECK(p.st() == PoolState::Owned);
    CHECK(query_dyn_reasons(&r, 100) == 0);
    p.make_cross();
    CHECK(query_dyn_reasons(&r, 101) == kWhyQueryCross);
    CHECK(query_dyn_reasons(nullptr, 1) == 0);
}

TEST_CASE("afr results: owner table per op and device set") {
    QueryPoolCore p(VK_QUERY_TYPE_OCCLUSION, 0, 8);
    QueryApplyOut o;
    AfrCbRec r = frame_rec(p, 2);
    query_apply(&r, kDevB, 0, 41, 3, &o);
    CHECK(p.own(2) == qown_pack(kOwnB, 3, 41));
    CHECK(o.ends_b == 1);
    query_apply(&r, kDevA, 0, 42, 3, &o);
    CHECK(p.own(2) == qown_pack(kOwnA, 0, 0));
    query_apply(&r, kDevA | kDevB, 0, 43, 3, &o);
    CHECK(p.own(2) == qown_pack(kOwnBoth, 0, 0));
    CHECK(o.ends_b == 1);
    CHECK(p.own(0) == 0);  // untouched
    // queries past the pool's end are ignored (a malformed use never writes out of bounds)
    AfrCbRec bad;
    rec_note_query(bad, &p, 7, 4, QueryOp::End, 0, true);
    query_apply(&bad, kDevB, 0, 50, 0, &o);
    CHECK(qown_owner(p.own(7)) == kOwnB);
    // full = 0 (ran nowhere in full): nothing changes
    query_apply(&r, 0, 0, 51, 0, &o);
    CHECK(p.own(2) == qown_pack(kOwnBoth, 0, 0));
    // host reset
    p.host_reset(0, 8);
    for (uint32_t i = 0; i < 8; ++i) CHECK(p.own(i) == 0);
}

TEST_CASE("afr results: critique 1c - a reset sets the owner, so a WAIT read never targets B for a query B will not end") {
    QueryPoolCore p(VK_QUERY_TYPE_OCCLUSION, 0, 4);
    QueryApplyOut o;
    AfrCbRec ended_on_b = frame_rec(p, 0);
    query_apply(&ended_on_b, kDevB, 0, 10, 1, &o);  // frame N: End B-only
    CHECK(qown_owner(p.own(0)) == kOwnB);
    AfrCbRec reset_only;
    rec_note_query(reset_only, &p, 0, 1, QueryOp::Reset, 0, true);
    query_apply(&reset_only, kDevA | kDevB, 0, 11, 1, &o);  // frame N+1's reset runs on both
    CHECK(qown_owner(p.own(0)) == kOwnNone);  // answered by A, where the End of N+1 will run
    QueryRun runs[2];
    uint8_t owners[1] = {qown_owner(p.own(0))};
    REQUIRE(split_query_runs(owners, 1, 0, true, runs, 2) == 1);
    CHECK(runs[0].dev == RunDev::A);
    // a reset run B-only owns the query for B with its seq
    query_apply(&reset_only, kDevB, 0, 12, 2, &o);
    CHECK(p.own(0) == qown_pack(kOwnB, 2, 12));
    query_apply(&reset_only, kDevA, 0, 13, 2, &o);
    CHECK(qown_owner(p.own(0)) == kOwnA);
}

TEST_CASE("afr results: critique 4 - bookkeeping on the Mirror route after a degrade moves queries back to A") {
    QueryPoolCore p(VK_QUERY_TYPE_OCCLUSION, 0, 2);
    QueryApplyOut o;
    AfrCbRec r = frame_rec(p, 1);
    query_apply(&r, kDevB, 0, 500, 0, &o);  // frame 500, B-only; then B degrades
    QueryRun runs[2];
    REQUIRE(split_query_runs(p, 1, 1, false, runs, 2) == 1);
    CHECK(runs[0].dev == RunDev::Lost);  // the one glitched read (C3)
    query_apply(&r, kDevA, 0, 501, 0, &o);  // frame 501 routes Mirror with no B half: D = {A}
    REQUIRE(split_query_runs(p, 1, 1, false, runs, 2) == 1);
    CHECK(runs[0].dev == RunDev::A);
    // resets recorded before the first swapchain are recorded too (Mirror, both devices): owner none
    AfrCbRec load;
    rec_note_query(load, &p, 0, 2, QueryOp::Reset, 0, true);
    query_apply(&load, kDevA | kDevB, 0, 1, 0, &o);
    CHECK(p.own(0) == 0);
    CHECK(p.own(1) == 0);
}

TEST_CASE("afr results: copy hazard makes the pool Cross and counts the glitch") {
    QueryPoolCore p(VK_QUERY_TYPE_OCCLUSION, 0, 4);
    QueryApplyOut o;
    AfrCbRec frame_n = frame_rec(p, 0);
    query_apply(&frame_n, kDevB, 0, 20, 0, &o);  // ended on B
    AfrCbRec resolve;
    rec_note_query(resolve, &p, 0, 1, QueryOp::Copy, VK_QUERY_RESULT_WAIT_BIT, false);  // recorded as a secondary: no record-time Cross
    REQUIRE(p.st() != PoolState::Cross);
    SUBCASE("resolved on the owner: no hazard") {
        query_apply(&resolve, kDevB, 0, 21, 0, &o);
        CHECK(o.glitch == 0);
        CHECK(p.st() != PoolState::Cross);
    }
    SUBCASE("resolved on A: hazard") {
        query_apply(&resolve, kDevA, 0, 21, 0, &o);
        CHECK(o.glitch == 1);
        CHECK(o.cross_new == 1);
        CHECK(o.ncrossed == 1);
        CHECK(o.crossed[0] == &p);
        CHECK(p.st() == PoolState::Cross);
    }
    SUBCASE("resolved on both: A reads a meaningless value, hazard") {
        query_apply(&resolve, kDevA | kDevB, 0, 21, 0, &o);
        CHECK(o.glitch == 1);
    }
    SUBCASE("kOwnNone and kOwnBoth are never a hazard") {
        p.host_reset(0, 4);
        query_apply(&resolve, kDevA, 0, 21, 0, &o);
        AfrCbRec both = frame_rec(p, 0);
        query_apply(&both, kDevA | kDevB, 0, 22, 0, &o);
        query_apply(&resolve, kDevA, 0, 23, 0, &o);
        query_apply(&resolve, kDevB, 0, 24, 0, &o);
        CHECK(o.glitch == 0);
    }
}

TEST_CASE("afr results: a device that ran neither variant of a query command buffer makes its pools Cross (q_desync)") {
    QueryPoolCore p(VK_QUERY_TYPE_OCCLUSION, 0, 4);
    QueryApplyOut o;
    AfrCbRec r = frame_rec(p, 0);
    query_apply(&r, kDevA, kDevB, 5, 0, &o);
    CHECK(o.desync == 1);
    CHECK(p.st() == PoolState::Cross);
    query_apply(&r, kDevA, kDevB, 6, 0, &o);
    CHECK(o.desync == 1);  // counted once per pool
}

// The ruling (DECISIONS.md, query conflict): the device that skips a frame runs vkCmdResetQueryPool and empty
// vkCmdBeginQuery / vkCmdEndQuery pairs (and vkCmdWriteTimestamp, P3's xfer_always) from the xfer variant, never
// vkCmdCopyQueryPoolResults. This models both devices' query availability through random valid application frames and
// owners, and checks the two things the spec's reset and availability fills existed for: no device begins a query that
// is not reset, and no device copies with WAIT a query that is not available. It also shows that without the xfer variant
// (WDB_AFR_XFER=off) the hazard is real, which is why results tracking requires it (results_decision, reason=xfer_off).
namespace {
enum class Avail : uint8_t { Unreset, Reset, Active, Available };
struct Dev {
    std::vector<Avail> q;
    bool bad_begin = false, bad_copy = false;
    void run(const AfrQueryUse& u, bool full) {
        for (uint32_t i = u.first; i < u.first + u.count; ++i) {
            Avail& a = q[i];
            switch (u.op) {
                case QueryOp::Reset: a = Avail::Reset; break;
                case QueryOp::Begin:
                    if (a != Avail::Reset) bad_begin = true;
                    a = Avail::Active;
                    break;
                case QueryOp::End: a = Avail::Available; break;
                case QueryOp::Write:
                    if (a != Avail::Reset) bad_begin = true;
                    a = Avail::Available;
                    break;
                case QueryOp::Copy:
                    if (full && u.wait && a != Avail::Available) bad_copy = true;
                    break;
            }
        }
    }
};
// xfer: the non-owner's variant per the ruling (P3 table 2.2); none: WDB_AFR_XFER=off.
void run_cb(Dev& d, const AfrCbRec& r, bool full, bool xfer) {
    for (const AfrQueryUse& u : r.q) {
        if (full) d.run(u, true);
        else if (xfer && u.op != QueryOp::Copy) d.run(u, false);
    }
}
bool simulate(bool xfer, uint32_t seed) {
    std::mt19937 g(seed);
    QueryPoolCore p(VK_QUERY_TYPE_OCCLUSION, 0, 8);
    Dev dev[2];
    for (Dev& d : dev) d.q.assign(8, Avail::Unreset);
    std::uniform_int_distribution<int> coin(0, 1), q(0, 7), kind(0, 3);
    std::vector<uint32_t> ended_prev;
    for (int frame = 0; frame < 200; ++frame) {
        const int owner = coin(g);
        AfrCbRec r;
        std::vector<uint32_t> ended;
        const int nq = 1 + q(g) % 3;
        for (int k = 0; k < nq; ++k) {
            const uint32_t x = static_cast<uint32_t>(q(g));
            if (std::find(ended.begin(), ended.end(), x) != ended.end()) continue;
            if (kind(g) == 0) {  // a timestamp (ts_raw): reset, write
                rec_note_query(r, &p, x, 1, QueryOp::Reset, 0, true);
                rec_note_query(r, &p, x, 1, QueryOp::Write, 0, true);
            } else {
                rec_note_query(r, &p, x, 1, QueryOp::Reset, 0, true);
                rec_note_query(r, &p, x, 1, QueryOp::Begin, 0, true);
                rec_note_query(r, &p, x, 1, QueryOp::End, 0, true);
            }
            ended.push_back(x);
        }
        // resolves with WAIT: this frame's queries, and the previous frame's (vkd3d-proton's later command list)
        for (uint32_t x : ended)
            if (coin(g)) rec_note_query(r, &p, x, 1, QueryOp::Copy, VK_QUERY_RESULT_WAIT_BIT, true);
        for (uint32_t x : ended_prev)
            if (coin(g) && std::find(ended.begin(), ended.end(), x) == ended.end())
                rec_note_query(r, &p, x, 1, QueryOp::Copy, VK_QUERY_RESULT_WAIT_BIT, true);
        run_cb(dev[0], r, owner == 0, xfer);
        run_cb(dev[1], r, owner == 1, xfer);
        ended_prev = ended;
    }
    return !(dev[0].bad_begin || dev[0].bad_copy || dev[1].bad_begin || dev[1].bad_copy);
}
}  // namespace

TEST_CASE("afr results: the ruling's xfer variant makes the reset and availability fills unnecessary") {
    for (uint32_t seed = 1; seed <= 200; ++seed) {
        CAPTURE(seed);
        CHECK(simulate(true, seed));
    }
    bool hazard_without_xfer = false;
    for (uint32_t seed = 1; seed <= 200 && !hazard_without_xfer; ++seed) hazard_without_xfer = !simulate(false, seed);
    CHECK(hazard_without_xfer);
}

TEST_CASE("afr results: results_decision and AFR_RESULTS_INIT") {
    CHECK(results_decision(false, true, true, true, true) == ResOff::NoAfr);
    CHECK(results_decision(true, true, true, false, true) == ResOff::KnobOff);
    CHECK(results_decision(true, true, false, true, true) == ResOff::ExecBoth);
    CHECK(results_decision(true, false, true, true, true) == ResOff::AfrOff);
    CHECK(results_decision(true, true, true, true, false) == ResOff::XferOff);
    CHECK(results_decision(true, true, true, true, true) == ResOff::On);
    char buf[256];
    format_results_init(buf, sizeof buf, 0, ResOff::ExecBoth, false, false, 256, 4096, 256);
    CHECK(std::string(buf) == "AFR_RESULTS_INIT dev=D0 results=off reason=exec_both ts=both late=0 ring_recs=256 ring_ranges=4096 marks=256");
    format_results_init(buf, sizeof buf, 1, ResOff::On, true, true, 2, 16, 8);
    CHECK(std::string(buf) == "AFR_RESULTS_INIT dev=D1 results=on reason=on ts=raw late=1 ring_recs=2 ring_ranges=16 marks=8");
    CHECK(format_results_init(buf, 0, 0, ResOff::On, false, false, 0, 0, 0) == 0);
}

// ---- vkGetQueryPoolResults -------------------------------------------------------------------------------------------

TEST_CASE("afr results: split_query_runs") {
    QueryRun runs[8];
    const uint8_t all_a[4] = {kOwnA, kOwnNone, kOwnBoth, kOwnA};
    REQUIRE(split_query_runs(all_a, 4, 10, true, runs, 8) == 1);
    CHECK(runs[0].first == 10);
    CHECK(runs[0].count == 4);
    CHECK(runs[0].dev == RunDev::A);
    const uint8_t all_b[3] = {kOwnB, kOwnB, kOwnB};
    REQUIRE(split_query_runs(all_b, 3, 0, true, runs, 8) == 1);
    CHECK(runs[0].dev == RunDev::B);
    REQUIRE(split_query_runs(all_b, 3, 0, false, runs, 8) == 1);
    CHECK(runs[0].dev == RunDev::Lost);
    const uint8_t alt[5] = {kOwnA, kOwnB, kOwnB, kOwnNone, kOwnB};
    REQUIRE(split_query_runs(alt, 5, 4, true, runs, 8) == 4);
    CHECK(runs[1].first == 5);
    CHECK(runs[1].count == 2);
    CHECK(runs[2].dev == RunDev::A);
    CHECK(runs[3].first == 8);
    CHECK(split_query_runs(alt, 5, 4, true, runs, 3) == 4);  // cap + 1
    CHECK(split_query_runs(alt, 0, 4, true, runs, 3) == 0);

    QueryPoolCore p(VK_QUERY_TYPE_OCCLUSION, 0, 4);
    p.set_own(1, qown_pack(kOwnB, 0, 3));
    REQUIRE(split_query_runs(p, 0, 4, true, runs, 8) == 3);
    CHECK(runs[1].dev == RunDev::B);
    // a range past the pool's end reads as A (the driver reports the error)
    REQUIRE(split_query_runs(p, 2, 6, true, runs, 8) == 1);
    CHECK(runs[0].dev == RunDev::A);
}

TEST_CASE("afr results: combine_query_result precedence, run sizes, B flags") {
    CHECK(combine_query_result(VK_SUCCESS, VK_SUCCESS) == VK_SUCCESS);
    CHECK(combine_query_result(VK_SUCCESS, VK_NOT_READY) == VK_NOT_READY);
    CHECK(combine_query_result(VK_NOT_READY, VK_SUCCESS) == VK_NOT_READY);
    CHECK(combine_query_result(VK_NOT_READY, VK_ERROR_DEVICE_LOST) == VK_ERROR_DEVICE_LOST);
    CHECK(combine_query_result(VK_ERROR_OUT_OF_HOST_MEMORY, VK_ERROR_DEVICE_LOST) == VK_ERROR_OUT_OF_HOST_MEMORY);
    CHECK(combine_query_result(VK_ERROR_DEVICE_LOST, VK_SUCCESS) == VK_ERROR_DEVICE_LOST);
    CHECK(query_run_bytes(0, 16, 1, 0) == 0);
    CHECK(query_run_bytes(3, 16, 1, 0) == 36);
    CHECK(query_run_bytes(2, 24, 2, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT) == 48);
    CHECK(b_read_flags(VK_QUERY_RESULT_WAIT_BIT | VK_QUERY_RESULT_PARTIAL_BIT | VK_QUERY_RESULT_64_BIT |
                       VK_QUERY_RESULT_WITH_AVAILABILITY_BIT) == (VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT));
}

TEST_CASE("afr results: lost_fill") {
    uint32_t w[8];
    std::fill(std::begin(w), std::end(w), 0xEEEEEEEEu);
    CHECK(lost_fill(w, sizeof w, 8, 2, 1, VK_QUERY_RESULT_WAIT_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT) == VK_SUCCESS);
    CHECK(w[0] == 0);
    CHECK(w[1] == 1);
    CHECK(w[2] == 0);
    CHECK(w[3] == 1);
    CHECK(w[4] == 0xEEEEEEEEu);
    std::fill(std::begin(w), std::end(w), 0xEEEEEEEEu);
    CHECK(lost_fill(w, sizeof w, 8, 2, 1, VK_QUERY_RESULT_WITH_AVAILABILITY_BIT) == VK_NOT_READY);
    CHECK(w[1] == 0);
    std::fill(std::begin(w), std::end(w), 0xEEEEEEEEu);
    CHECK(lost_fill(w, sizeof w, 4, 2, 1, 0) == VK_NOT_READY);
    CHECK(w[0] == 0);
    uint64_t d[6];
    std::fill(std::begin(d), std::end(d), ~uint64_t{0});
    CHECK(lost_fill(d, sizeof d, 24, 2, 2, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT | VK_QUERY_RESULT_WITH_STATUS_BIT_KHR) == VK_SUCCESS);
    CHECK(d[0] == 0);
    CHECK(d[1] == 0);
    CHECK(d[2] == 1);
    CHECK(d[5] == 1);
    // never writes past data_size
    std::fill(std::begin(w), std::end(w), 0xEEEEEEEEu);
    lost_fill(w, 12, 8, 2, 1, VK_QUERY_RESULT_WAIT_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
    CHECK(w[2] == 0xEEEEEEEEu);
    CHECK(lost_fill(w, sizeof w, 8, 1, 0, VK_QUERY_RESULT_WAIT_BIT) == VK_ERROR_DEVICE_LOST);
    CHECK(lost_fill(w, sizeof w, 8, 1, 0, 0) == VK_NOT_READY);
}

// ---- AFR_RESULTS line ------------------------------------------------------------------------------------------------

TEST_CASE("afr results: the AFR_RESULTS line names every counter once, in order") {
    uint64_t v[kResStatCount];
    for (size_t i = 0; i < kResStatCount; ++i) v[i] = i * 3;
    char buf[4096];
    const size_t n = format_results_line(buf, sizeof buf, "periodic", true, v);
    const std::string s(buf, n);
    CHECK(s.rfind("AFR_RESULTS why=periodic results=on pairs=0 pair_fail=3 res_cbs_b=6 ", 0) == 0);
    size_t pos = 0;
    std::set<std::string> seen;
    for (size_t i = 0; i < kResStatCount; ++i) {
        const std::string f = std::string(" ") + rs_name(static_cast<RS>(i)) + "=" + std::to_string(i * 3);
        const size_t at = s.find(f, pos);
        CHECK(at != std::string::npos);
        pos = at + 1;
        CHECK(seen.insert(rs_name(static_cast<RS>(i))).second);
    }
    CHECK(s.find('\n') == std::string::npos);
    char tiny[24];
    volatile size_t tiny_cap = sizeof tiny;  // not a constant: truncation is the point here, not a compile-time warning
    const size_t t = format_results_line(tiny, tiny_cap, "destroy", false, v);
    CHECK(t == sizeof tiny - 1);
    CHECK(tiny[t] == 0);
    CHECK(format_results_line(tiny, 0, "x", false, v) == 0);
    CHECK(std::string(rs_name(RS::kCount)) == "?");
    CHECK(rs_is_gauge(RS::rb_undelivered));
    CHECK(rs_is_max(RS::rb_copy_us_max));
    CHECK(!rs_is_max(RS::rb_recs));
}

// ---- the ring and delivery -------------------------------------------------------------------------------------------

namespace {
// Two devices' memory for a few allocations, and the copy the sink makes: B's bytes into A's.
struct Mem {
    std::map<const void*, std::vector<uint8_t>> a, b;
    bool b_gone = false;
    uint64_t copies = 0;
    std::vector<std::pair<uint64_t, Span>> log;  // (seq, span)
    static int64_t copy(void* ctx, const void* alloc, uint64_t seq, const Span* s, size_t n) {
        Mem& m = *static_cast<Mem*>(ctx);
        if (m.b_gone) return -1;
        int64_t bytes = 0;
        for (size_t i = 0; i < n; ++i) {
            std::copy(m.b[alloc].begin() + static_cast<ptrdiff_t>(s[i].off), m.b[alloc].begin() + static_cast<ptrdiff_t>(s[i].off + s[i].len),
                      m.a[alloc].begin() + static_cast<ptrdiff_t>(s[i].off));
            bytes += static_cast<int64_t>(s[i].len);
            m.log.push_back({seq, s[i]});
        }
        ++m.copies;
        return bytes;
    }
    CopySink sink() { return CopySink{this, &Mem::copy}; }
    void write(std::map<const void*, std::vector<uint8_t>>& side, const void* alloc, const StridedRange& r, uint8_t v) {
        for (uint32_t i = 0; i < r.count; ++i)
            for (uint64_t k = 0; k < r.len; ++k) side[alloc][r.off + uint64_t{i} * r.pitch + k] = v;
    }
};
struct Fences {
    std::set<Handle> signalled;
    bool fail = false;
    static int status(void* ctx, Handle f) {
        Fences& x = *static_cast<Fences*>(ctx);
        if (x.fail) return -1;
        return x.signalled.count(f) ? 1 : 0;
    }
    FenceProbe probe() { return FenceProbe{this, &Fences::status}; }
};
uint64_t get(const ResStats& s, RS r) { return s.get(r); }

// A small harness: one device, slot 0 = (B queue 100, A queue 200).
struct H {
    ResStats st;
    ResCore core;
    Mem mem;
    Fences fences;
    Actions act;
    int alloc0 = 0, alloc1 = 0;
    const void* X = &alloc0;
    const void* Y = &alloc1;
    uint8_t slot;
    uint64_t aq = 200;  // the A queue submit_b / submit_a use (slot 0's is 200)
    explicit H(uint32_t recs = 16, uint32_t ranges = 64, uint32_t marks = 16) : core(recs, ranges, marks, &st) {
        mem.a[X].assign(256, 0);
        mem.b[X].assign(256, 0);
        mem.a[Y].assign(256, 0);
        mem.b[Y].assign(256, 0);
        slot = core.slot_for(100, 200);
    }
    // A submit with one B-only command buffer writing r (value v on B, executed now on B when `run`), fence `fence`.
    uint64_t submit_b(const void* alloc, StridedRange r, uint8_t v, Handle fence, uint64_t app_fence = 0, bool commit = true) {
        SubmitRes sr;
        sr.seq = core.next_seq();
        sr.slot = slot;
        sr.aq = aq;
        AfrCbRec rec;
        Footprint f = fp_one(r);
        rec_note_rb(rec, alloc, f);
        QueryApplyOut qo;
        REQUIRE(core.room_for(sr, rec.rb.size()));
        plan_cb(core, sr, 0, &rec, kDevB, 0, &qo);
        if (app_fence && core.needs_marks(slot, sr.seq)) core.mark_fence(app_fence, sr);
        mem.write(mem.b, alloc, r, v);
        REQUIRE(sr.rec >= 0);
        if (commit) core.commit(static_cast<uint64_t>(sr.rec), fence, 1000);
        return static_cast<uint64_t>(sr.rec);
    }
    // A submit with one command buffer A runs in full (writes A's memory when `landed`), fence `app_fence`.
    uint64_t submit_a(const void* alloc, StridedRange r, uint8_t v, uint64_t app_fence = 0, bool landed = true) {
        SubmitRes sr;
        sr.seq = core.next_seq();
        sr.slot = slot;
        sr.aq = aq;
        AfrCbRec rec;
        rec_note_rb(rec, alloc, fp_one(r));
        QueryApplyOut qo;
        plan_cb(core, sr, 0, &rec, kDevA, 0, &qo);
        if (app_fence && core.needs_marks(slot, sr.seq)) core.mark_fence(app_fence, sr);
        if (landed) mem.write(mem.a, alloc, r, v);
        return sr.seq;
    }
    void poll(bool late = false, Trigger t = Trigger::Poll) { core.poll(kSlotNone, fences.probe(), 2000, 0, late, t, mem.sink(), act); }
    void wait(uint64_t app_fence, Proof p = {true, true}) { core.prove_fence(app_fence, p, Trigger::Wait, mem.sink(), act); }
    uint8_t a_at(const void* alloc, uint64_t off) { return mem.a[alloc][off]; }
};
}  // namespace

TEST_CASE("afr results ring: a B-only readback is copied at the application's wait and its fence comes back") {
    H h;
    h.submit_b(h.X, sr_span(16, 8), 0x11, /*fence*/ 7, /*app fence*/ 1001);
    CHECK(h.core.undelivered() == 1);
    CHECK(h.core.undelivered_atomic().load() == 1);
    CHECK(get(h.st, RS::rb_recs) == 1);
    CHECK(h.a_at(h.X, 16) == 0);
    h.wait(1001);
    CHECK(h.a_at(h.X, 16) == 0x11);
    CHECK(h.a_at(h.X, 23) == 0x11);
    CHECK(h.a_at(h.X, 24) == 0);
    CHECK(h.core.undelivered() == 0);
    CHECK(get(h.st, RS::rb_delivered) == 1);
    CHECK(get(h.st, RS::rb_delivered_bytes) == 8);
    CHECK(get(h.st, RS::rb_flush_wait) == 1);
    CHECK(h.core.marks() == 0);
    // Final but the fence was never seen: it stays until a poll sees it, then it is given back
    CHECK(h.core.live_records() == 1);
    h.fences.signalled.insert(7);
    h.poll();
    CHECK(h.core.live_records() == 0);
    CHECK(h.core.live_ranges() == 0);
    REQUIRE(h.act.ngive == 1);
    CHECK(h.act.give[0] == 7);
    CHECK(get(h.st, RS::rb_recopy) == 0);
}

TEST_CASE("afr results ring: poll delivers Provisional, the wait copies again (critique 2)") {
    // Pattern ab: frame N-1 (A, slow) and frame N (B, fast) both write range R. B finishes first; the present / poll copies
    // N's bytes; then A's older write lands over them. The application waits on fence N: the mandatory point copies again.
    H h;
    const StridedRange R = sr_span(0, 16);
    h.submit_a(h.X, R, 0xAA, 1000, /*landed*/ false);  // N-1 on A, still running
    h.submit_b(h.X, R, 0xBB, 8, 1001);                  // N on B
    h.fences.signalled.insert(8);
    h.poll(false, Trigger::Present);
    CHECK(h.a_at(h.X, 0) == 0xBB);
    CHECK(get(h.st, RS::rb_provisional) == 1);
    CHECK(get(h.st, RS::rb_flush_present) == 1);
    CHECK(h.core.undelivered() == 1);  // Provisional is not done
    CHECK(h.core.live_records() == 1);  // and is not retired
    h.mem.write(h.mem.a, h.X, R, 0xAA);  // A's older write lands after the copy
    CHECK(h.a_at(h.X, 0) == 0xAA);
    h.wait(1001);
    CHECK(h.a_at(h.X, 0) == 0xBB);
    CHECK(get(h.st, RS::rb_recopy) == 1);
    CHECK(get(h.st, RS::rb_delivered) == 1);  // one record, delivered once in the accounting
    CHECK(h.core.undelivered() == 0);
    CHECK(h.core.live_records() == 0);
    CHECK(h.act.ngive == 1);
}

TEST_CASE("afr results ring: a later A write masks an older B record (the end-of-run masking check)") {
    // afr_readback's shared range S: frame N (B) and N+1 (A) both fill S; the application waits only the newest fence.
    H h;
    const StridedRange S = sr_span(64, 16);
    h.submit_b(h.X, S, 0x0B, 9, 1001);
    h.submit_a(h.X, S, 0x0A, 1002);
    h.wait(1002);  // proves N+1 and so N (same queue)
    CHECK(h.a_at(h.X, 64) == 0x0A);
    CHECK(get(h.st, RS::rb_masked_bytes) == 16);
    CHECK(h.core.undelivered() == 0);
}

TEST_CASE("afr results ring: a partial later write leaves a hole in the copy") {
    H h;
    h.submit_b(h.X, sr_span(0, 32), 0x0B, 9, 1001);
    h.submit_a(h.X, sr_span(8, 8), 0x0A, 1002);
    h.wait(1001);
    CHECK(h.a_at(h.X, 0) == 0x0B);
    CHECK(h.a_at(h.X, 8) == 0x0A);
    CHECK(h.a_at(h.X, 15) == 0x0A);
    CHECK(h.a_at(h.X, 16) == 0x0B);
    CHECK(get(h.st, RS::rb_masked_bytes) == 8);
    CHECK(get(h.st, RS::rb_delivered_bytes) == 24);
}

TEST_CASE("afr results ring: a newer B record masks an older one (delivery order does not matter)") {
    H h;
    const uint8_t s1 = h.core.slot_for(101, 201);
    REQUIRE(s1 == 1);
    // older on slot 0
    h.submit_b(h.X, sr_span(0, 16), 0x01, 10, 1001);
    // newer on slot 1, same bytes
    SubmitRes sr;
    sr.seq = h.core.next_seq();
    sr.slot = s1;
    AfrCbRec rec;
    rec_note_rb(rec, h.X, fp_one(sr_span(0, 16)));
    QueryApplyOut qo;
    plan_cb(h.core, sr, 0, &rec, kDevB, 0, &qo);
    h.core.mark_fence(1002, sr);
    h.mem.write(h.mem.b, h.X, sr_span(0, 16), 0x02);
    h.core.commit(static_cast<uint64_t>(sr.rec), 11, 1000);
    h.wait(1002);  // newer first
    CHECK(h.a_at(h.X, 0) == 0x02);
    h.wait(1001);  // older afterwards: fully masked
    CHECK(h.a_at(h.X, 0) == 0x02);
    CHECK(get(h.st, RS::rb_masked_bytes) == 16);
}

TEST_CASE("afr results ring: masking follows (seq, command buffer) order inside one submit") {
    H h;
    SUBCASE("B-only cb 0 then A-run cb 1: masked") {
        SubmitRes sr{h.core.next_seq(), h.slot, -1};
        AfrCbRec b, a;
        rec_note_rb(b, h.X, fp_one(sr_span(0, 8)));
        rec_note_rb(a, h.X, fp_one(sr_span(0, 8)));
        QueryApplyOut qo;
        plan_cb(h.core, sr, 0, &b, kDevB, 0, &qo);
        plan_cb(h.core, sr, 1, &a, kDevA | kDevB, 0, &qo);
        h.core.mark_fence(1, sr);
        h.core.commit(static_cast<uint64_t>(sr.rec), 3, 0);
        h.mem.write(h.mem.b, h.X, sr_span(0, 8), 0x0B);  // B's final bytes are the both-run cb's... on B too
        h.mem.write(h.mem.a, h.X, sr_span(0, 8), 0x0A);
        h.wait(1);
        CHECK(h.a_at(h.X, 0) == 0x0A);
        CHECK(get(h.st, RS::rb_masked_bytes) == 8);
    }
    SUBCASE("A-run cb 0 then B-only cb 1: B is later, copied") {
        SubmitRes sr{h.core.next_seq(), h.slot, -1};
        AfrCbRec a, b;
        rec_note_rb(a, h.X, fp_one(sr_span(0, 8)));
        rec_note_rb(b, h.X, fp_one(sr_span(0, 8)));
        QueryApplyOut qo;
        plan_cb(h.core, sr, 0, &a, kDevA, 0, &qo);
        plan_cb(h.core, sr, 1, &b, kDevB, 0, &qo);
        h.core.mark_fence(1, sr);
        h.core.commit(static_cast<uint64_t>(sr.rec), 3, 0);
        h.mem.write(h.mem.a, h.X, sr_span(0, 8), 0x0A);
        h.mem.write(h.mem.b, h.X, sr_span(0, 8), 0x0B);
        h.wait(1);
        CHECK(h.a_at(h.X, 0) == 0x0B);
        CHECK(get(h.st, RS::rb_masked_bytes) == 0);
    }
    SUBCASE("two ranges of one B-only cb overlap: both copied (same key)") {
        SubmitRes sr{h.core.next_seq(), h.slot, -1};
        AfrCbRec b;
        rec_note_rb(b, h.X, fp_one(sr_span(0, 8)));
        rec_note_rb(b, h.X, fp_one(sr_span(4, 8)));
        QueryApplyOut qo;
        plan_cb(h.core, sr, 0, &b, kDevB, 0, &qo);
        h.core.mark_fence(1, sr);
        h.core.commit(static_cast<uint64_t>(sr.rec), 3, 0);
        h.mem.write(h.mem.b, h.X, sr_span(0, 12), 0x0B);
        h.wait(1);
        CHECK(get(h.st, RS::rb_masked_bytes) == 0);
        CHECK(get(h.st, RS::rb_delivered_bytes) == 16);
        CHECK(h.a_at(h.X, 11) == 0x0B);
    }
    SUBCASE("different allocations never mask each other") {
        h.submit_b(h.X, sr_span(0, 8), 0x0B, 3, 1);
        h.submit_a(h.Y, sr_span(0, 8), 0x0A, 2);
        h.wait(2);
        CHECK(h.a_at(h.X, 0) == 0x0B);
        CHECK(h.a_at(h.Y, 0) == 0x0A);
    }
}

TEST_CASE("afr results ring: strided image rows keep the gap bytes (afr_readback's rowLength 32)") {
    H h;
    for (auto& x : h.mem.a[h.X]) x = 0xCD;
    Footprint f = fp_buffer_image_copy(bic(0, 8, 0, 4, 4, 1, 1), VK_FORMAT_R8_UNORM);  // 4 rows of 4 bytes every 8
    REQUIRE(f.ok);
    h.submit_b(h.X, f.r[0], 0x5A, 3, 1);
    h.mem.write(h.mem.b, h.X, sr_span(0, 32), 0x77);  // B's memory also has other bytes there: never copied
    h.mem.write(h.mem.b, h.X, f.r[0], 0x5A);
    h.wait(1);
    for (uint64_t i = 0; i < 32; ++i) CHECK(h.a_at(h.X, i) == ((i % 8) < 4 ? 0x5A : 0xCD));
    CHECK(get(h.st, RS::rb_delivered_bytes) == 16);
}

TEST_CASE("afr results ring: critique 3 - a waiter that sees the fence before the B-half commit still delivers") {
    H h;
    const uint64_t rec = h.submit_b(h.X, sr_span(0, 4), 0x33, 0, 1001, /*commit*/ false);
    CHECK(h.core.rec(rec).state == RecState::Reserved);
    CHECK(h.core.undelivered_atomic().load(std::memory_order_acquire) == 1);  // raised at reservation
    SUBCASE("the wait proved B: delivered while Reserved, the commit does not copy again") {
        h.wait(1001);
        CHECK(h.a_at(h.X, 0) == 0x33);
        CHECK(get(h.st, RS::rb_reserved_delivered) == 1);
        CHECK(h.core.undelivered() == 0);
        CHECK(h.core.live_records() == 1);  // not retired while Reserved: the commit still writes it
        h.core.commit(rec, 12, 0);
        CHECK(h.core.rec(rec).state == RecState::Submitted);
        CHECK(h.core.rec(rec).point == Point::Final);
        CHECK(h.mem.copies == 1);
        h.fences.signalled.insert(12);
        h.poll();
        CHECK(h.core.live_records() == 0);
        CHECK(get(h.st, RS::rb_recs) == 1);
        CHECK(get(h.st, RS::rb_delivered) == 1);
    }
    SUBCASE("the wait did not prove B: nothing copied, the mark stays") {
        h.wait(1001, Proof{true, false});
        CHECK(h.a_at(h.X, 0) == 0);
        CHECK(h.core.marks() == 1);
        h.core.commit(rec, 12, 0);
        h.wait(1001);
        CHECK(h.a_at(h.X, 0) == 0x33);
    }
}

TEST_CASE("afr results ring: on a shared slot a fence proof is Final for its own A queue only; a Reserved record of another submit waits") {
    H h;
    CHECK(h.core.slot_for(100, 999) == h.slot);  // a second A queue on the same B queue
    CHECK(h.core.slot_shared(h.slot));
    h.aq = 999;
    const uint64_t r1 = h.submit_b(h.X, sr_span(0, 4), 0x01, 0, 1001, false);  // queue 999's submit, in flight
    h.aq = 200;
    const uint64_t r2 = h.submit_b(h.X, sr_span(8, 4), 0x02, 21, 1002);
    h.wait(1002);
    CHECK(h.a_at(h.X, 8) == 0x02);
    CHECK(h.core.rec(r2).point == Point::Final);  // the mark's own A queue
    CHECK(h.a_at(h.X, 0) == 0);  // Reserved, seq != the mark's: left
    CHECK(get(h.st, RS::rb_provisional) == 0);
    CHECK(h.core.undelivered() == 1);
    h.core.commit(r1, 20, 0);
    h.fences.signalled.insert(20);
    h.fences.signalled.insert(21);
    h.poll();
    CHECK(h.a_at(h.X, 0) == 0x01);
    CHECK(h.core.rec(r1).point == Point::Provisional);  // B proven, queue 999 not
    h.core.prove_slot(h.slot, 200, Proof{true, true}, Trigger::Idle, h.mem.sink(), h.act);  // the other queue's idle
    CHECK(h.core.rec(r1).point == Point::Provisional);
    h.core.prove_slot(h.slot, 999, Proof{true, true}, Trigger::Idle, h.mem.sink(), h.act);
    CHECK(h.core.undelivered() == 0);
    CHECK(h.core.live_records() == 0);
    CHECK(h.act.ngive == 2);
}

TEST_CASE("afr results ring: review - a shared slot does not fill the ring while the application waits on its fences") {
    // Two A queues on one B queue. Each frame: a B-only readback on one of the queues, the application waits on that
    // frame's fence. Before the per-record A queue, proofs on a shared slot stayed Provisional and nothing retired.
    H h(8, 64, 16);
    REQUIRE(h.core.slot_for(100, 999) == h.slot);
    for (Handle f = 1; f <= 40; ++f) {
        h.aq = (f % 2) ? 200 : 999;
        h.poll();  // plan_submit's step 1: reaps the previous frame's fence
        SubmitRes probe{h.core.seq_now() + 1, h.slot, -1, h.aq};
        REQUIRE(h.core.room_for(probe, 1));
        h.submit_b(h.X, sr_span((f * 8) % 200, 8), static_cast<uint8_t>(f), f, 1000 + f);
        h.fences.signalled.insert(f);
        h.wait(1000 + f);
        CHECK(h.core.live_records() <= 1);
    }
    CHECK(h.core.undelivered() == 0);
    CHECK(get(h.st, RS::rb_provisional) == 0);
}

TEST_CASE("afr results ring: queue idle proves its own slot only") {
    H h;
    const uint8_t s1 = h.core.slot_for(101, 201);
    h.submit_b(h.X, sr_span(0, 4), 0x01, 31);
    SubmitRes sr{h.core.next_seq(), s1, -1};
    AfrCbRec rec;
    rec_note_rb(rec, h.X, fp_one(sr_span(8, 4)));
    QueryApplyOut qo;
    plan_cb(h.core, sr, 0, &rec, kDevB, 0, &qo);
    h.mem.write(h.mem.b, h.X, sr_span(8, 4), 0x02);
    h.core.commit(static_cast<uint64_t>(sr.rec), 32, 0);
    h.core.prove_slot(s1, 0, Proof{true, true}, Trigger::Idle, h.mem.sink(), h.act);
    CHECK(h.a_at(h.X, 8) == 0x02);
    CHECK(h.a_at(h.X, 0) == 0);
    CHECK(get(h.st, RS::rb_flush_idle) == 1);
    // the ring retires from its head: slot 0's record is first and still pending
    CHECK(h.core.live_records() == 2);
    h.core.prove_slot(h.slot, 200, Proof{true, true}, Trigger::Idle, h.mem.sink(), h.act);
    CHECK(h.core.live_records() == 0);
}

TEST_CASE("afr results ring: timeline marks deliver up to the proven value") {
    H h;
    SubmitRes sr{h.core.next_seq(), h.slot, -1};
    AfrCbRec rec;
    rec_note_rb(rec, h.X, fp_one(sr_span(0, 4)));
    QueryApplyOut qo;
    plan_cb(h.core, sr, 0, &rec, kDevB, 0, &qo);
    REQUIRE(h.core.needs_marks(h.slot, sr.seq));
    h.core.mark_timeline(555, 10, sr);
    h.mem.write(h.mem.b, h.X, sr_span(0, 4), 0x44);
    h.core.commit(static_cast<uint64_t>(sr.rec), 40, 0);
    h.core.prove_timeline(555, 9, Proof{true, true}, Trigger::Sem, h.mem.sink(), h.act);
    CHECK(h.a_at(h.X, 0) == 0);
    h.core.prove_timeline(555, 12, Proof{true, true}, Trigger::Sem, h.mem.sink(), h.act);
    CHECK(h.a_at(h.X, 0) == 0x44);
    CHECK(get(h.st, RS::rb_flush_sem) == 1);
}

TEST_CASE("afr results ring: marks only while needed; overflow drops the oldest") {
    H h(16, 64, 2);
    CHECK(!h.core.needs_marks(h.slot, 5));
    h.submit_b(h.X, sr_span(0, 4), 1, 51, 1001);
    h.submit_a(h.X, sr_span(100, 4), 2, 1002);  // needs a mark: an older record is pending
    CHECK(h.core.marks() == 2);
    h.submit_a(h.X, sr_span(104, 4), 3, 1003);
    CHECK(h.core.marks() == 2);
    CHECK(get(h.st, RS::rb_mark_overflow) == 1);
    h.wait(1001);  // its mark was dropped: nothing
    CHECK(h.a_at(h.X, 0) == 0);
    h.wait(1003);  // a later point on the slot still delivers
    CHECK(h.a_at(h.X, 0) == 1);
    CHECK(h.core.marks() == 0);  // nothing pending: the rest are dropped at retire
}

TEST_CASE("afr results ring: a re-submitted fence keeps one mark with the newest seq") {
    H h;
    h.submit_b(h.X, sr_span(0, 4), 1, 61, 1001);
    h.wait(1001);
    h.submit_b(h.X, sr_span(8, 4), 2, 62, 1001);
    h.submit_b(h.X, sr_span(16, 4), 3, 63, 1002);
    h.submit_a(h.X, sr_span(200, 4), 4, 1002);
    CHECK(h.core.marks() == 2);
    h.wait(1001);
    CHECK(h.a_at(h.X, 8) == 2);
    CHECK(h.a_at(h.X, 16) == 0);
}

TEST_CASE("afr results ring: RB_LATE - polls only reap fences, mandatory points deliver") {
    H h;
    h.submit_b(h.X, sr_span(0, 4), 0x21, 71, 1001);
    h.fences.signalled.insert(71);
    h.poll(/*late*/ true);
    CHECK(h.a_at(h.X, 0) == 0);
    CHECK(h.core.rec(0).fence_done);
    h.wait(1001);
    CHECK(h.a_at(h.X, 0) == 0x21);
    CHECK(h.core.live_records() == 0);
}

TEST_CASE("afr results ring: critique 5 - full rings: the plan sees no room, A writes still mask without ring space") {
    H h(2, 4, 16);
    h.submit_b(h.X, sr_span(0, 16), 0x0B, 81, 1001);
    h.submit_b(h.X, sr_span(32, 4), 0x0B, 82, 1002);
    SubmitRes sr{h.core.next_seq(), h.slot, -1};
    CHECK(!h.core.room_for(sr, 1));  // record ring full: the caller adds kWhyRingFull and runs it on both
    // the both-run command buffer writes the shared range: its A write masks the older record with no ring entry
    AfrCbRec both;
    rec_note_rb(both, h.X, fp_one(sr_span(0, 16)));
    QueryApplyOut qo;
    plan_cb(h.core, sr, 0, &both, kDevA | kDevB, 0, &qo);
    h.core.mark_fence(1003, sr);
    h.mem.write(h.mem.a, h.X, sr_span(0, 16), 0x0A);
    h.mem.write(h.mem.b, h.X, sr_span(0, 16), 0x0A);
    h.wait(1003);
    CHECK(h.a_at(h.X, 0) == 0x0A);
    CHECK(h.a_at(h.X, 32) == 0x0B);
    CHECK(h.core.live_ranges() == 2);
    // the range ring alone can be the limit
    H r(16, 2, 16);
    SubmitRes s2{r.core.next_seq(), r.slot, -1};
    CHECK(r.core.room_for(s2, 2));
    CHECK(!r.core.room_for(s2, 3));
}

TEST_CASE("afr results ring: more masks than an entry holds merge into a hull (errs towards copying less)") {
    H h;
    h.submit_b(h.X, sr_span(0, 64), 0x0B, 91, 1001);
    for (uint64_t i = 0; i < 6; ++i) h.submit_a(h.X, sr_span(4 + i * 10, 2), 0x0A);
    CHECK(get(h.st, RS::rb_mask_overflow) == 2);
    h.wait(1001);
    // the first three holes are exact; the hull covers 34..56: those bytes stay A's
    CHECK(h.a_at(h.X, 0) == 0x0B);
    CHECK(h.a_at(h.X, 4) == 0x0A);
    CHECK(h.a_at(h.X, 6) == 0x0B);
    CHECK(h.a_at(h.X, 30) == 0x0B);
    CHECK(h.a_at(h.X, 34) == 0x0A);
    CHECK(h.a_at(h.X, 40) == 0);  // inside the hull, never written by A: not copied (the documented cost)
    CHECK(h.a_at(h.X, 60) == 0x0B);
    // a later write that covers the whole entry kills it outright
    H k;
    k.submit_b(k.X, sr_span(8, 8), 0x0B, 92, 1001);
    k.submit_a(k.X, sr_span(0, 32), 0x0A);
    k.wait(1001);
    CHECK(k.a_at(k.X, 8) == 0x0A);
    CHECK(k.mem.copies == 0);
}

TEST_CASE("afr results ring: critique 1 - query-only B submits get a record; WAIT reads wait by seq, never with WAIT on B") {
    H h;
    QueryPoolCore p(VK_QUERY_TYPE_OCCLUSION, 0, 4);
    AfrCbRec rec = frame_rec(p, 0);
    REQUIRE(needs_record(&rec));
    SubmitRes sr{h.core.next_seq(), h.slot, -1};
    QueryApplyOut qo;
    REQUIRE(h.core.room_for(sr, rec.rb.size()));
    plan_cb(h.core, sr, 0, &rec, kDevB, 0, &qo);
    REQUIRE(sr.rec >= 0);  // no readback, still a record
    CHECK(h.core.rec(static_cast<uint64_t>(sr.rec)).nq == 1);
    const uint64_t own = p.own(0);
    CHECK(qown_owner(own) == kOwnB);
    CHECK(qown_seq(own) == sr.seq);
    CHECK(qown_slot(own) == h.slot);
    Handle f = 0;
    uint64_t at = 0;
    CHECK(h.core.query_wait(qown_slot(own), qown_seq(own), &f, &at) == QWait::Pending);  // Reserved: no fence yet
    h.core.commit(static_cast<uint64_t>(sr.rec), 101, 0);
    REQUIRE(h.core.query_wait(qown_slot(own), qown_seq(own), &f, &at) == QWait::Fence);
    CHECK(f == 101);
    // pinned: a poll that sees the fence and would retire it cannot recycle the handle under the reader
    h.fences.signalled.insert(101);
    h.core.prove_fence(0, Proof{true, true}, Trigger::Wait, h.mem.sink(), h.act);  // nothing
    h.poll();
    h.core.prove_all(Proof{true, true}, Trigger::Idle, h.mem.sink(), h.act);
    CHECK(h.core.live_records() == 1);
    CHECK(h.act.ngive == 0);
    h.core.note_fence_done(at);
    h.core.unpin(at);
    h.poll();
    CHECK(h.core.live_records() == 0);
    CHECK(h.act.ngive == 1);
    // retired: "not in the ring" is answered by b_done, which is past it
    CHECK(h.core.query_wait(qown_slot(own), qown_seq(own), &f, &at) == QWait::Ready);
    CHECK(h.core.b_done(h.slot) >= qown_seq(own));
}

TEST_CASE("afr results ring: critique 1 - a seq that is not in the ring is never taken as done while b_done is behind it") {
    H h;
    Handle f = 0;
    uint64_t at = 0;
    SUBCASE("an older Reserved record holds b_done at its seq - 1") {
        h.submit_b(h.X, sr_span(0, 4), 1, 0, 0, /*commit*/ false);  // seq 1, Reserved
        CHECK(h.core.b_done(h.slot) == 0);
        const uint64_t s2 = h.submit_a(h.X, sr_span(8, 4), 2);       // seq 2, no record
        CHECK(h.core.b_done(h.slot) == 0);
        CHECK(h.core.query_wait(h.slot, s2, &f, &at) == QWait::Pending);
        h.core.commit(0, 41, 0);
        REQUIRE(h.core.query_wait(h.slot, s2, &f, &at) == QWait::Fence);  // wait on the record holding b_done back
        CHECK(f == 41);
        CHECK(at == 0);
        h.core.note_fence_done(at);
        h.core.unpin(at);
        CHECK(h.core.b_done(h.slot) == 2);
        CHECK(h.core.query_wait(h.slot, s2, &f, &at) == QWait::Ready);
    }
    SUBCASE("an older Submitted record without a proven fence: Fence on it, not Ready") {
        h.submit_b(h.X, sr_span(0, 4), 1, 42);
        const uint64_t s2 = h.submit_a(h.X, sr_span(8, 4), 2);
        CHECK(h.core.query_wait(h.slot, s2, &f, &at) == QWait::Fence);
        CHECK(f == 42);
        h.core.unpin(at);
    }
    SUBCASE("a seq beyond every submit, or on a slot never made, is not Ready") {
        CHECK(h.core.query_wait(h.slot, h.core.seq_now() + 5, &f, &at) == QWait::Pending);
        CHECK(h.core.query_wait(7, 1, &f, &at) == QWait::Lost);
    }
}

TEST_CASE("afr results ring: b_done is a per-slot low watermark and never goes back") {
    H h;
    const uint8_t s1 = h.core.slot_for(101, 201);
    CHECK(h.core.b_done(h.slot) == 0);
    h.submit_b(h.X, sr_span(0, 4), 1, 111);     // seq 1, slot 0
    SubmitRes sr{h.core.next_seq(), s1, -1};    // seq 2, slot 1
    AfrCbRec r1;
    rec_note_rb(r1, h.X, fp_one(sr_span(8, 4)));
    QueryApplyOut qo;
    plan_cb(h.core, sr, 0, &r1, kDevB, 0, &qo);
    h.core.commit(static_cast<uint64_t>(sr.rec), 112, 0);
    h.submit_b(h.X, sr_span(16, 4), 3, 113);    // seq 3, slot 0
    CHECK(h.core.b_done(h.slot) == 0);
    CHECK(h.core.b_done(s1) == 1);
    h.fences.signalled.insert(111);
    h.poll(true);
    CHECK(h.core.b_done(h.slot) == 2);  // seq 1 done; seq 2 is another slot's; seq 3 pending
    h.fences.signalled.insert(113);
    h.poll(true);
    CHECK(h.core.b_done(h.slot) == 3);
    CHECK(h.core.b_done(s1) == 1);
    CHECK(h.core.b_done(kSlotNone) == 0);  // no slot proves nothing
    // a dropped record does not hold the watermark (its queries are Lost before any wait)
    const uint64_t r = h.submit_b(h.X, sr_span(20, 4), 4, 0, 0, false);
    h.core.drop(r, true);
    CHECK(h.core.b_done(h.slot) == 4);
    Handle f;
    uint64_t at;
    CHECK(h.core.query_wait(h.slot, 4, &f, &at) == QWait::Lost);
}

TEST_CASE("afr results ring: a record without a fence asks for a degrade, never answers Ready, and retires once Final") {
    H h;
    const uint64_t r = h.submit_b(h.X, sr_span(0, 4), 1, 0, 1001, false);
    CHECK(!h.core.commit(r, 0, 0));  // the caller: b_fail(..., "rb_no_fence")
    CHECK(get(h.st, RS::rb_no_fence) == 1);
    Handle f;
    uint64_t at;
    // B's own query availability is not asked: the reader backs off until a proof or the degrade arrives
    CHECK(h.core.query_wait(h.slot, h.core.rec(r).seq, &f, &at) == QWait::Pending);
    h.wait(1001);
    CHECK(h.core.live_records() == 0);
    CHECK(h.act.ngive == 0);
    CHECK(h.core.query_wait(h.slot, 1, &f, &at) == QWait::Ready);
}

TEST_CASE("afr results ring: critique 11a - a fence that never signals is reported once, the caller degrades") {
    H h;
    h.submit_b(h.X, sr_span(0, 4), 1, 121, 1001);
    h.core.poll(kSlotNone, h.fences.probe(), 1000 + 50, 100, false, Trigger::Poll, h.mem.sink(), h.act);
    CHECK(!h.act.fence_timeout);
    h.core.poll(kSlotNone, h.fences.probe(), 1000 + 150, 100, false, Trigger::Poll, h.mem.sink(), h.act);
    CHECK(h.act.fence_timeout);
    CHECK(h.act.timeout_seq == 1);
    Actions again;
    h.core.poll(kSlotNone, h.fences.probe(), 1000 + 250, 100, false, Trigger::Poll, h.mem.sink(), again);
    CHECK(!again.fence_timeout);
    CHECK(get(h.st, RS::rb_fence_timeout) == 1);
    // the caller: b_fail(..., "rb_fence_timeout") outside the lock, then b_unusable under it
    Actions deg;
    CHECK(h.core.b_unusable(deg) == 1);
    CHECK(deg.npark == 1);
    CHECK(deg.park[0] == 121);
    CHECK(deg.ngive == 0);
    CHECK(get(h.st, RS::rb_lost) == 1);
    CHECK(h.core.live_records() == 0);
}

TEST_CASE("afr results ring: a failing fence probe asks for b_fail") {
    H h;
    h.submit_b(h.X, sr_span(0, 4), 1, 131);
    h.fences.fail = true;
    h.poll();
    CHECK(h.act.b_error);
}

TEST_CASE("afr results ring: B lost - not-yet-copied records are lost, Provisional ones stay delivered, fences parked") {
    H h;
    h.submit_b(h.X, sr_span(0, 4), 1, 141, 1001);   // will be Provisional
    h.submit_b(h.X, sr_span(8, 4), 2, 142, 1002);   // never copied
    const uint64_t r3 = h.submit_b(h.X, sr_span(16, 4), 3, 0, 1003, false);  // Reserved
    h.fences.signalled.insert(141);
    h.poll();
    CHECK(h.a_at(h.X, 0) == 1);
    Actions deg;
    CHECK(h.core.b_unusable(deg) == 2);
    CHECK(h.core.undelivered() == 0);
    CHECK(deg.ngive == 0);  // after B is gone nothing is recycled
    CHECK(deg.npark == 2);
    // the late commit of the Reserved record parks its fence
    CHECK(h.core.live_records() == 1);  // the Reserved one keeps its position until its submit thread lets go
    h.core.commit(r3, 143, 0);
    Actions later;
    h.core.prove_all(Proof{true, false}, Trigger::Idle, h.mem.sink(), later);
    CHECK(later.npark == 1);
    CHECK(later.park[0] == 143);
    CHECK(get(h.st, RS::rb_delivered) + get(h.st, RS::rb_lost) == get(h.st, RS::rb_recs));
    CHECK(get(h.st, RS::rb_recs) == 3);
    CHECK(h.core.live_records() == 0);
}

TEST_CASE("afr results ring: the copy finding B unusable stops and asks for b_unusable") {
    H h;
    h.submit_b(h.X, sr_span(0, 4), 1, 151, 1001);
    h.mem.b_gone = true;
    h.wait(1001);
    CHECK(h.act.b_gone);
    CHECK(h.core.undelivered() == 1);
    Actions deg;
    h.core.b_unusable(deg);
    CHECK(get(h.st, RS::rb_lost) == 1);
}

TEST_CASE("afr results ring: B half skipped or failed, and the application's submit failing") {
    H h;
    const uint64_t r1 = h.submit_b(h.X, sr_span(0, 4), 1, 0, 0, false);
    h.core.drop(r1, true);
    CHECK(get(h.st, RS::rb_lost) == 1);
    CHECK(get(h.st, RS::rb_recs) == 1);
    const uint64_t r2 = h.submit_b(h.X, sr_span(0, 4), 1, 0, 0, false);
    h.core.drop(r2, false);
    CHECK(get(h.st, RS::rb_lost) == 1);
    CHECK(get(h.st, RS::rb_recs) == 1);
    h.core.drop(r2, true);  // idempotent
    CHECK(get(h.st, RS::rb_lost) == 1);
    CHECK(h.core.undelivered() == 0);
    h.poll();
    CHECK(h.core.live_records() == 0);
}

TEST_CASE("afr results ring: freeing an allocation drops its ranges") {
    H h;
    h.submit_b(h.X, sr_span(0, 4), 1, 161, 1001);
    h.submit_b(h.Y, sr_span(0, 4), 2, 162, 1002);
    h.core.alloc_freed(h.X);
    CHECK(get(h.st, RS::rb_dropped_freed) == 1);
    h.wait(1002);
    CHECK(h.a_at(h.X, 0) == 0);
    CHECK(h.a_at(h.Y, 0) == 2);
    CHECK(h.core.undelivered() == 0);  // the record of X is delivered with nothing to copy
}

TEST_CASE("afr results ring: critique 8 - an A command buffer reading readback memory syncs the B record first") {
    H h;
    const uint64_t r = h.submit_b(h.X, sr_span(0, 16), 0x5E, 171, 1001);  // frame N (B) writes indirect arguments
    uint64_t deps[4];
    const void* reads[1] = {h.Y};
    CHECK(h.core.gpu_read_deps(reads, 1, false, h.core.seq_now() + 1, deps, 4) == 0);
    reads[0] = h.X;
    REQUIRE(h.core.gpu_read_deps(reads, 1, false, h.core.seq_now() + 1, deps, 4) == 1);  // frame N+1 (A) draws indirect from it
    CHECK(deps[0] == r);
    CHECK(h.core.rec(r).pins == 1);
    // the caller waits for the fence outside the lock (bounded), then:
    CHECK(h.core.rec_fence(deps[0]) == 171);
    h.core.sync_deliver(deps[0], h.mem.sink(), h.act);
    CHECK(h.a_at(h.X, 0) == 0x5E);
    CHECK(h.core.rec(r).pins == 0);
    CHECK(get(h.st, RS::rb_gpu_read_sync) == 1);
    CHECK(get(h.st, RS::rb_flush_gpu_read) == 1);
    CHECK(h.core.gpu_read_deps(reads, 1, false, h.core.seq_now() + 1, deps, 4) == 0);  // already copied
    CHECK(h.core.gpu_read_deps(nullptr, 0, true, h.core.seq_now() + 1, deps, 0) == 0);
    h.submit_b(h.Y, sr_span(0, 4), 1, 172);
    CHECK(h.core.gpu_read_deps(nullptr, 0, true, h.core.seq_now() + 1, deps, 0) == 1);  // cap + 1
    // a record of a later submit (planned after the reader) is never one of its dependencies (the deps_all rounds re-gather)
    const uint64_t later = h.core.seq_now();
    CHECK(h.core.gpu_read_deps(nullptr, 0, true, later - 1, deps, 4) == 0);
    REQUIRE(h.core.gpu_read_deps(nullptr, 0, true, later + 1, deps, 4) == 1);
    h.core.unpin(deps[0]);
}

TEST_CASE("afr results ring: more than the caller's room - the rest is gathered round after round") {
    H h;
    uint64_t recs[6];
    for (uint32_t i = 0; i < 6; ++i) recs[i] = h.submit_b(h.X, sr_span(uint64_t{i} * 4, 4), 0x10 + i, 300 + i);
    const uint64_t reader = h.core.seq_now() + 1;
    uint64_t deps[4];
    CHECK(h.core.gpu_read_deps(nullptr, 0, true, reader, deps, 4) == 5);  // cap + 1: four pinned and written
    size_t rounds = 0, delivered = 0;
    for (;;) {  // as results_gpu_read_sync's deps_all rounds: deliver what a round took, then gather again
        const size_t k = rounds == 0 ? 4 : h.core.gpu_read_deps(nullptr, 0, true, reader, deps, 4);
        const size_t took = std::min<size_t>(k, 4);
        for (size_t i = 0; i < took; ++i) h.core.sync_deliver(deps[i], h.mem.sink(), h.act);
        delivered += took;
        ++rounds;
        if (took == 0 || rounds > 4) break;
    }
    CHECK(delivered == 6);
    CHECK(rounds == 3);  // 4, then 2, then none left
    for (uint32_t i = 0; i < 6; ++i) CHECK(h.a_at(h.X, i * 4) == 0x10 + i);
    (void)recs;
}

TEST_CASE("afr results: rb_read_later - a writer read later in the same submit") {
    int x = 0, y = 0;
    AfrCbRec w, r, other, all;
    rec_note_rb(w, &x, fp_update(0, 16));
    rec_note_read(r, &x);
    rec_note_read(other, &y);
    all.reads_all = true;
    {
        const AfrCbRec* recs[] = {&w, &r};
        CHECK(rb_read_later(recs, 2, 0));
        CHECK(!rb_read_later(recs, 2, 1));  // the reader writes nothing
    }
    {
        const AfrCbRec* recs[] = {&r, &w};  // read before the write: it never sees it
        CHECK(!rb_read_later(recs, 2, 1));
    }
    {
        const AfrCbRec* recs[] = {&w, nullptr, &other};
        CHECK(!rb_read_later(recs, 3, 0));
    }
    {
        const AfrCbRec* recs[] = {&w, &all};
        CHECK(rb_read_later(recs, 2, 0));
    }
    CHECK(!rb_read_later(nullptr, 0, 0));
}

TEST_CASE("afr results: rb_read_later - a writer that reads its own write later in the same command buffer") {
    int x = 0, y = 0;
    AfrCbRec w;
    rec_note_read(w, &x);  // read before the write: not a self read
    rec_note_rb(w, &x, fp_update(0, 16));
    CHECK(!w.rb_self_read);
    const AfrCbRec* one[] = {&w};
    CHECK(!rb_read_later(one, 1, 0));
    rec_note_read(w, &y);  // another allocation
    CHECK(!w.rb_self_read);
    rec_note_read(w, &x);  // after the write
    CHECK(w.rb_self_read);
    CHECK(rb_read_later(one, 1, 0));
    w.clear();
    CHECK(!w.rb_self_read);
    // through a secondary: the flag travels with the merge
    AfrCbRec sec, prim;
    rec_note_rb(sec, &x, fp_update(0, 4));
    rec_note_read(sec, &x);
    REQUIRE(sec.rb_self_read);
    rec_merge_secondary(prim, sec, nullptr, 0, nullptr);
    CHECK(prim.rb_self_read);
}

TEST_CASE("afr results ring: review of critique 8 - a B-only writer and an A reader in one submit") {
    // cb 0 writes indirect arguments into readback memory X, cb 1 (forced to both, e.g. a timestamp) draws indirect from X.
    H h;
    AfrCbRec w, r;
    rec_note_rb(w, h.X, fp_one(sr_span(0, 16)));
    rec_note_read(r, h.X);
    const AfrCbRec* recs[] = {&w, &r};
    uint64_t deps[4];
    const void* reads[1] = {h.X};
    SUBCASE("planned as rb_read_later says: the writer runs on both, nothing to wait for") {
        SubmitRes sr{h.core.next_seq(), h.slot, -1, h.aq};
        const uint32_t why0 = rb_read_later(recs, 2, 0) ? kWhyRbGpuRead : 0;
        REQUIRE((why0 & kWhyForcingMask) != 0);
        QueryApplyOut qo;
        plan_cb(h.core, sr, 0, &w, kDevA | kDevB, 0, &qo);
        plan_cb(h.core, sr, 1, &r, kDevA | kDevB, 0, &qo);
        CHECK(sr.rec == -1);
        bool same = true;
        CHECK(h.core.gpu_read_deps(reads, 1, false, sr.seq, deps, 4, &same) == 0);
        CHECK(!same);
    }
    SUBCASE("planned wrongly: the submit's own Reserved record is never returned as a dependency") {
        SubmitRes sr{h.core.next_seq(), h.slot, -1, h.aq};
        QueryApplyOut qo;
        plan_cb(h.core, sr, 0, &w, kDevB, 0, &qo);
        plan_cb(h.core, sr, 1, &r, kDevA | kDevB, 0, &qo);
        REQUIRE(sr.rec >= 0);
        bool same = false;
        CHECK(h.core.gpu_read_deps(reads, 1, false, sr.seq, deps, 4, &same) == 0);  // waiting for it could only time out
        CHECK(same);  // reported: the caller logs the planning error
        CHECK(h.core.rec(static_cast<uint64_t>(sr.rec)).pins == 0);
        // an earlier submit's record is still a dependency
        CHECK(h.core.gpu_read_deps(reads, 1, false, sr.seq + 1, deps, 4, &same) == 1);
        CHECK(!same);
    }
}

TEST_CASE("afr results ring: review - a fence re-submitted on another slot proves A for the old submit, not B") {
    H h;
    const uint8_t s1 = h.core.slot_for(101, 201);
    const uint64_t r1 = h.submit_b(h.X, sr_span(0, 4), 0x01, 7, /*app fence F*/ 1001);  // seq 1, slot 0
    // the application learns seq 1 finished on A some other way, resets F and submits it on queue 201 (slot 1)
    SubmitRes sr{h.core.next_seq(), s1, -1, 201};
    AfrCbRec rec;
    rec_note_rb(rec, h.Y, fp_one(sr_span(0, 4)));
    QueryApplyOut qo;
    plan_cb(h.core, sr, 0, &rec, kDevB, 0, &qo);
    REQUIRE(h.core.needs_marks(s1, sr.seq));
    h.core.mark_fence(1001, sr);
    h.mem.write(h.mem.b, h.Y, sr_span(0, 4), 0x02);
    h.core.commit(static_cast<uint64_t>(sr.rec), 8, 0);
    CHECK(h.core.marks() == 1);
    CHECK(h.core.rec(r1).a_proven);
    // a wait on F proves slot 1's submit on B, never slot 0's: B's queue 100 may still be running seq 1
    h.wait(1001);
    CHECK(h.a_at(h.Y, 0) == 0x02);
    CHECK(h.a_at(h.X, 0) == 0);
    CHECK(h.core.rec(r1).point == Point::None);
    // once B is seen done with seq 1, A being already proven makes the copy Final at once
    h.fences.signalled.insert(7);
    h.poll();
    CHECK(h.a_at(h.X, 0) == 0x01);
    CHECK(h.core.undelivered() == 0);
    CHECK(get(h.st, RS::rb_provisional) == 0);
}

TEST_CASE("afr results ring: slots - kMaxSlots B queues, then none") {
    ResStats st;
    ResCore c(4, 4, 4, &st);
    for (uint8_t i = 0; i < kMaxSlots; ++i) CHECK(c.slot_for(1000 + i, 2000 + i) == i);
    CHECK(c.slot_for(1000, 2000) == 0);
    CHECK(!c.slot_shared(0));
    CHECK(c.slot_for(9999, 1) == kSlotNone);
    // with no slot the plan makes no record (the caller adds kWhyQueueOverflow and runs it on both)
    SubmitRes sr{c.next_seq(), kSlotNone, -1};
    AfrCbRec rec;
    int a = 0;
    rec_note_rb(rec, &a, fp_update(0, 4));
    QueryApplyOut qo;
    CHECK(plan_cb(c, sr, 0, &rec, kDevA | kDevB, 0, &qo));  // routed to both: fine
    CHECK(sr.rec == -1);
    CHECK(st.get(RS::res_no_slot) == 0);
}

TEST_CASE("afr results ring: review - a results command buffer run B-only on a queue without a slot answers Lost, never Ready") {
    ResStats st;
    ResCore c(4, 4, 4, &st);
    for (uint8_t i = 0; i < kMaxSlots; ++i) c.slot_for(1000 + i, 2000 + i);
    REQUIRE(c.slot_for(9999, 1) == kSlotNone);
    QueryPoolCore p(VK_QUERY_TYPE_OCCLUSION, 0, 4);
    AfrCbRec rec = frame_rec(p, 0);
    int a = 0;
    rec_note_rb(rec, &a, fp_update(0, 4));
    SubmitRes sr{c.next_seq(), kSlotNone, -1, 1};
    QueryApplyOut qo;
    CHECK(!plan_cb(c, sr, 0, &rec, kDevB, 0, &qo));  // the caller forgot kWhyQueueOverflow
    CHECK(sr.rec == -1);
    CHECK(st.get(RS::res_no_slot) == 1);
    const uint64_t own = p.own(0);
    CHECK(qown_owner(own) == kOwnB);
    CHECK(qown_slot(own) == kQownNoSlot);
    Handle f = 0;
    uint64_t at = 0;
    CHECK(c.query_wait(qown_slot(own), qown_seq(own), &f, &at) == QWait::Lost);
    CHECK(c.query_wait(kSlotNone, qown_seq(own), &f, &at) == QWait::Lost);
}

TEST_CASE("afr results ring: drain at destroy hands back every fence and balances the accounting") {
    H h;
    h.submit_b(h.X, sr_span(0, 4), 1, 181, 1001);
    h.submit_b(h.X, sr_span(8, 4), 2, 182, 1002);
    h.fences.signalled.insert(181);
    h.fences.signalled.insert(182);
    h.core.prove_all(Proof{true, true}, Trigger::Idle, h.mem.sink(), h.act);  // results_device_idle
    Actions d;
    h.core.drain(d);
    CHECK(h.core.live_records() == 0);
    CHECK(h.act.ngive + d.ngive == 2);
    CHECK(h.core.undelivered() == 0);
    CHECK(get(h.st, RS::rb_undelivered) == 0);
    CHECK(get(h.st, RS::rb_delivered) + get(h.st, RS::rb_lost) == get(h.st, RS::rb_recs));
}

TEST_CASE("afr results ring: Actions overflow leaves the rest for the next call") {
    H h(128, 256, 16);
    for (Handle f = 1; f <= kMaxActions + 6; ++f) {
        h.submit_b(h.X, sr_span(f % 200, 1), 1, f);
        h.fences.signalled.insert(f);
    }
    Actions a1;
    h.core.prove_all(Proof{true, true}, Trigger::Idle, h.mem.sink(), a1);
    CHECK(a1.ngive == kMaxActions);
    CHECK(h.core.live_records() == 6);
    Actions a2;
    h.core.poll(kSlotNone, h.fences.probe(), 0, 0, false, Trigger::Poll, h.mem.sink(), a2);
    CHECK(a2.ngive == 6);
    CHECK(h.core.live_records() == 0);
}

// A randomised model of one queue pair: submits of B-only and A-run command buffers writing overlapping ranges of two
// allocations, devices finishing their work in order but at independent times, polls, waits on any finished submit's
// fence, and degrade. Checks F16: no copy carries bytes other than the newest planned write's (so never bytes a later
// submission wrote), and after everything finished and was proven, A holds the newest write of every byte.
namespace {
struct Write {
    uint64_t seq;
    uint32_t cb;
    bool b_only;
    const void* alloc;
    StridedRange r;
    uint8_t v;
};
struct Model {
    H h{32, 128, 64};
    std::vector<Write> writes;
    std::map<std::pair<const void*, uint64_t>, size_t> newest;  // byte -> index of the newest planned write
    uint64_t a_done = 0, b_done = 0, seq = 0;
    std::vector<std::vector<size_t>> by_seq{1};
    std::map<uint64_t, Handle> rec_fence;
    bool failed = false;
    static int64_t check_copy(void* ctx, const void* alloc, uint64_t seq, const Span* s, size_t n) {
        Model& m = *static_cast<Model*>(ctx);
        for (size_t i = 0; i < n; ++i)
            for (uint64_t b = s[i].off; b < s[i].off + s[i].len; ++b) {
                const auto it = m.newest.find({alloc, b});
                if (it == m.newest.end()) {
                    m.failed = true;
                    continue;
                }
                const Write& w = m.writes[it->second];
                if (!(w.b_only && w.seq == seq)) m.failed = true;  // a later write was planned: masking failed
                if (m.b_done < seq) m.failed = true;                  // copied before B finished
            }
        return Mem::copy(&m.h.mem, alloc, seq, s, n);
    }
    CopySink sink() { return CopySink{this, &Model::check_copy}; }
    void run_a_to(uint64_t s) {
        for (; a_done < s; ++a_done)
            for (size_t i : by_seq[a_done + 1])
                if (!writes[i].b_only) h.mem.write(h.mem.a, writes[i].alloc, writes[i].r, writes[i].v);
    }
    void run_b_to(uint64_t s) {
        for (; b_done < s; ++b_done) {
            for (size_t i : by_seq[b_done + 1]) h.mem.write(h.mem.b, writes[i].alloc, writes[i].r, writes[i].v);
            auto f = rec_fence.find(b_done + 1);
            if (f != rec_fence.end()) h.fences.signalled.insert(f->second);
        }
    }
};
}  // namespace

TEST_CASE("afr results ring: randomised model of F16 (masking, provisional copies, late A writes)") {
    for (uint32_t seed = 1; seed <= 300; ++seed) {
        CAPTURE(seed);
        Model m;
        std::mt19937 g(seed);
        std::uniform_int_distribution<int> pct(0, 99), ncb(1, 3), off(0, 120), len(1, 24), pitch(0, 40), cnt(1, 4);
        const void* allocs[2] = {m.h.X, m.h.Y};
        Handle next_fence = 1;
        for (int step = 0; step < 60; ++step) {
            const int what = pct(g);
            if (what < 45) {  // a submit
                SubmitRes sr{m.h.core.next_seq(), m.h.slot, -1};
                m.seq = sr.seq;
                m.by_seq.emplace_back();
                const int n = ncb(g);
                for (int cb = 0; cb < n; ++cb) {
                    const bool b_only = pct(g) < 55;
                    AfrCbRec rec;
                    const StridedRange r{static_cast<uint64_t>(off(g)), static_cast<uint64_t>(len(g)), static_cast<uint64_t>(pitch(g)),
                                         static_cast<uint32_t>(cnt(g))};
                    if (sr_end(r) > 256) continue;
                    const void* al = allocs[pct(g) % 2];
                    rec_note_rb(rec, al, fp_one(r));
                    QueryApplyOut qo;
                    if (b_only && !m.h.core.room_for(sr, 1)) continue;  // ring full: would run on both; skip the write
                    plan_cb(m.h.core, sr, static_cast<uint32_t>(cb), &rec, b_only ? kDevB : kDevA, 0, &qo);
                    const Write w{sr.seq, static_cast<uint32_t>(cb), b_only, al, r, static_cast<uint8_t>(sr.seq * 4 + static_cast<uint64_t>(cb) + 1)};
                    m.writes.push_back(w);
                    m.by_seq.back().push_back(m.writes.size() - 1);
                    for (uint32_t i = 0; i < r.count; ++i)
                        for (uint64_t k = 0; k < r.len; ++k) m.newest[{al, r.off + uint64_t{i} * r.pitch + k}] = m.writes.size() - 1;
                }
                if (m.h.core.needs_marks(m.h.slot, sr.seq)) m.h.core.mark_fence(5000 + sr.seq, sr);
                if (sr.rec >= 0) {
                    m.rec_fence[sr.seq] = next_fence;
                    m.h.core.commit(static_cast<uint64_t>(sr.rec), next_fence++, 0);
                }
            } else if (what < 60) {
                std::uniform_int_distribution<uint64_t> to(m.b_done, m.seq);
                m.run_b_to(to(g));
            } else if (what < 75) {
                std::uniform_int_distribution<uint64_t> to(m.a_done, m.seq);
                m.run_a_to(to(g));
            } else if (what < 88) {
                m.h.core.poll(kSlotNone, m.h.fences.probe(), 0, 0, pct(g) < 30, Trigger::Poll, m.sink(), m.h.act);
                m.h.act = Actions{};
            } else {  // the application waits on a submit both devices finished
                const uint64_t done = std::min(m.a_done, m.b_done);
                if (done) {
                    std::uniform_int_distribution<uint64_t> w(1, done);
                    m.h.core.prove_fence(5000 + w(g), Proof{true, true}, Trigger::Wait, m.sink(), m.h.act);
                    m.h.act = Actions{};
                }
            }
            REQUIRE(!m.failed);
        }
        m.run_a_to(m.seq);
        m.run_b_to(m.seq);
        m.h.core.prove_all(Proof{true, true}, Trigger::Idle, m.sink(), m.h.act);
        REQUIRE(!m.failed);
        CHECK(m.h.core.undelivered() == 0);
        // every byte of A: the newest write's value, except bytes a hull over-masked (an older B write's value was then
        // not copied; counted rb_mask_overflow, never a newer value overwritten)
        for (const auto& [key, idx] : m.newest) {
            const Write& w = m.writes[idx];
            const uint8_t got = m.h.mem.a[key.first][key.second];
            if (got != w.v) {
                CHECK(w.b_only);
                CHECK(get(m.h.st, RS::rb_mask_overflow) > 0);
            }
        }
        Actions d;
        m.h.core.drain(d);
        CHECK(get(m.h.st, RS::rb_delivered) + get(m.h.st, RS::rb_lost) == get(m.h.st, RS::rb_recs));
        CHECK(m.h.core.live_records() == 0);
    }
}

TEST_CASE("afr results: queries_on_b counts the queries whose result lives on B only (the WDB_LIVE rest)") {
    const int64_t base = queries_on_b().load();
    {
        QueryPoolCore p(VK_QUERY_TYPE_OCCLUSION, 0, 8);
        p.set_own(0, qown_after(kDevB, 1, 7));
        p.set_own(1, qown_after(kDevB, 1, 7));
        CHECK(queries_on_b().load() == base + 2);
        p.set_own(0, qown_after(kDevB, 2, 9));  // B again: no change
        CHECK(queries_on_b().load() == base + 2);
        p.set_own(0, qown_after(kDevA | kDevB, 0, 0));  // both ran it (Route::Mirror after AFR off): A answers
        CHECK(queries_on_b().load() == base + 1);
        p.set_own(2, qown_after(kDevA, 0, 0));
        CHECK(queries_on_b().load() == base + 1);
        p.host_reset(0, 8);
        CHECK(queries_on_b().load() == base);
        p.set_own(5, qown_after(kDevB, 1, 3));
        CHECK(queries_on_b().load() == base + 1);
    }
    CHECK(queries_on_b().load() == base);  // a freed pool owes nothing
}
