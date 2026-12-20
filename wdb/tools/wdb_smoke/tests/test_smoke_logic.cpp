#include "doctest/doctest.h"

#include "smoke_logic.h"

using namespace smoke;

TEST_CASE("xform: known values and bias") {
    CHECK(xform(0, 0, 7) == 0u);
    CHECK(xform(64, 3, 2) == ((64u * 2u + 3u) ^ 2u));  // 131 ^ 2 = 129
    CHECK(xform(64, 3, 2) == 129u);
    CHECK(xform(1, 0, 3, 10) == ((3u ^ 0u) + 10u));
    CHECK(xform(0xffffffffu, 1, 3) == (((0xffffffffu * 3u) + 1u) ^ 0x07ffffffu));  // wraps modulo 2^32
}

TEST_CASE("input_word: deterministic, stream and seed sensitive") {
    CHECK(input_word(1, 2, 3) == input_word(1, 2, 3));
    CHECK(input_word(1, 2, 3) != input_word(2, 2, 3));
    CHECK(input_word(1, 2, 3) != input_word(1, 3, 3));
    CHECK(input_word(1, 2, 3) != input_word(1, 2, 4));
}

TEST_CASE("rect: NDC corners and reference image") {
    float n[4];
    rect_to_ndc({64, 32, 192, 96}, 256, 256, n);
    CHECK(n[0] == -0.5f);
    CHECK(n[1] == -0.75f);
    CHECK(n[2] == 0.5f);
    CHECK(n[3] == -0.25f);
    const auto img = ref_rect_image(4, 4, {1, 1, 3, 2}, 7, 9);
    REQUIRE(img.size() == 16);
    int fg = 0;
    for (uint32_t v : img) fg += v == 9;
    CHECK(fg == 2);
    CHECK(img[1 * 4 + 1] == 9u);
    CHECK(img[1 * 4 + 2] == 9u);
    CHECK(img[0] == 7u);
    CHECK(ref_rect_image(4, 4, {-5, -5, 99, 99}, 0, 1)[15] == 1u);  // clipped to the image
    auto two = ref_rect_image(4, 4, {0, 0, 2, 2}, 0, 1);
    paint_rect(two, 4, 4, {1, 1, 4, 4}, 2);  // a later rectangle overwrites an earlier one
    CHECK(two[0] == 1u);
    CHECK(two[1 * 4 + 1] == 2u);
    CHECK(two[3 * 4 + 3] == 2u);
}

TEST_CASE("rgba8: packing and tolerance") {
    CHECK(pack_rgba8(1, 2, 3, 4) == 0x04030201u);
    CHECK(rgba8_close(pack_rgba8(10, 10, 10, 255), pack_rgba8(11, 9, 10, 255), 1));
    CHECK_FALSE(rgba8_close(pack_rgba8(10, 10, 10, 255), pack_rgba8(12, 10, 10, 255), 1));
}

TEST_CASE("timestamps: monotonic with masking") {
    CHECK(timestamps_monotonic({1, 2, 2, 5}, 64));
    CHECK_FALSE(timestamps_monotonic({1, 5, 4}, 64));
    CHECK(timestamps_monotonic({}, 36));
    CHECK_FALSE(timestamps_monotonic({0x100000010ull, 0x100000005ull}, 36));
    CHECK(timestamps_monotonic({0x1000000010ull, 0x20ull}, 36));  // bits above valid_bits are ignored
}

TEST_CASE("timestamps: only the spec-guaranteed order is required") {
    // The queries scenario writes TOP, BOTTOM, TOP, BOTTOM.
    const std::vector<bool> tbtb = {false, true, false, true};
    // The tester's RX 9070 XT (RADV), round 0: the TOP_OF_PIPE stamp after the render pass is 36 ticks below the
    // BOTTOM_OF_PIPE stamp before it. Allowed: a TOP_OF_PIPE timestamp waits for nothing.
    const std::vector<uint64_t> radv = {2283105488346ull, 2283105488874ull, 2283105488838ull, 2283105488910ull};
    CHECK_FALSE(timestamps_monotonic(radv, 64));  // what the scenario asserted before
    CHECK(timestamps_order_violation(radv, tbtb, 64) == -1);
    CHECK(timestamps_order_violation({1, 2, 3, 4}, tbtb, 64) == -1);
    CHECK(timestamps_order_violation({5, 4, 9, 9}, tbtb, 64) == 1);  // BOTTOM below the TOP before it
    CHECK(timestamps_order_violation({1, 5, 9, 6}, tbtb, 64) == 3);  // BOTTOM below an earlier TOP
    CHECK(timestamps_order_violation({1, 5, 2, 4}, tbtb, 64) == 3);  // BOTTOM below an earlier BOTTOM
    CHECK(timestamps_order_violation({7, 8, 1, 9}, tbtb, 64) == -1); // a TOP stamp may even precede everything
    CHECK(timestamps_order_violation({}, tbtb, 36) == -1);
    CHECK(timestamps_order_violation({0x1000000010ull, 0x20ull}, {false, true}, 36) == -1);  // bits above valid_bits ignored
    CHECK(timestamps_order_violation({0x10ull, 0x1000000005ull}, {false, true}, 36) == 1);
}

TEST_CASE("align_up") {
    CHECK(align_up(0, 64) == 0u);
    CHECK(align_up(1, 64) == 64u);
    CHECK(align_up(64, 64) == 64u);
    CHECK(align_up(65, 64) == 128u);
    CHECK(align_up(5, 0) == 5u);
}

TEST_CASE("MismatchLog: counts all, keeps the first 16") {
    MismatchLog m;
    CHECK(m.check("a", 1, 1));
    CHECK(m.ok());
    for (int i = 0; i < 40; ++i) m.check("w[" + std::to_string(i) + "]", 5, 6);
    CHECK_FALSE(m.ok());
    CHECK(m.total() == 40);
    CHECK(m.checks() == 41);
    REQUIRE(m.lines().size() == 16);
    CHECK(m.lines()[0].find("w[0]: expected 0x5 (5) got 0x6 (6)") == 0);
    CHECK(m.summary() == "40 of 41 checks mismatched (first 16 shown)");
    MismatchLog e;
    e.fail("boom");
    CHECK(e.summary() == "1 of 1 checks mismatched");
    const std::vector<uint32_t> exp{1, 2, 3};
    const uint32_t act[3] = {1, 9, 3};
    MismatchLog w;
    w.check_words("x", exp, act, 3);
    CHECK(w.total() == 1);
    CHECK(w.lines()[0].find("x[1]") == 0);
}

TEST_CASE("select_scenarios") {
    const std::vector<std::string> known{"compute", "fences", "bda"};
    std::vector<std::string> out;
    std::string err;
    CHECK(select_scenarios("all", known, &out, &err));
    CHECK(out == known);
    CHECK(select_scenarios("bda,compute,bda", known, &out, &err));
    CHECK(out == (std::vector<std::string>{"compute", "bda"}));  // known order, no duplicates
    CHECK_FALSE(select_scenarios("compute,nope", known, &out, &err));
    CHECK(err == "unknown scenario 'nope'");
    CHECK_FALSE(select_scenarios("", known, &out, &err));
    // An explicit-only scenario is left out of "all" but can be named.
    const std::vector<bool> explicit_only{false, true, false};
    CHECK(select_scenarios("all", known, &out, &err, explicit_only));
    CHECK(out == (std::vector<std::string>{"compute", "bda"}));
    CHECK(select_scenarios("all,fences", known, &out, &err, explicit_only));
    CHECK(out == known);
}

TEST_CASE("result lines") {
    CHECK(quote_reason("") == "-");
    CHECK(quote_reason("no \"BDA\"\n") == "\"no _BDA__\"");
    CHECK(smoke_line("compute", "pass", "", 12, 0) == "SMOKE scenario=compute result=pass reason=- dur_ms=12 val_errors=0");
    CHECK(smoke_line("bda", "skip", "bufferDeviceAddress unsupported", 3, 0) ==
          "SMOKE scenario=bda result=skip reason=\"bufferDeviceAddress unsupported\" dur_ms=3 val_errors=0");
    CHECK(smoke_result_line(3, 1, 2) == "SMOKE_RESULT pass=3 fail=1 skip=2");
}

TEST_CASE("mesa_version") {
    CHECK(mesa_version("llvmpipe", "Mesa 25.0.7-2 (LLVM 19.1.7)") == "25.0.7-2");
    CHECK(mesa_version("radv", "Mesa 25.1.0") == "25.1.0");
    CHECK(mesa_version("NVIDIA", "575.57") == "");
}

TEST_CASE("child result codec") {
    std::string r, why;
    uint32_t v = 0;
    CHECK(decode_child_result(encode_child_result("fail", "bad\tvalue\nhere", 3), &r, &why, &v));
    CHECK(r == "fail");
    CHECK(why == "bad value here");
    CHECK(v == 3u);
    CHECK_FALSE(decode_child_result("pass", &r, &why, &v));
    CHECK_FALSE(decode_child_result("weird\tx\t0\n", &r, &why, &v));
}

TEST_CASE("mt_submit: queue assignment and submit-path rotation") {
    for (uint32_t t = 0; t < 8; ++t) CHECK(mt_submit_queue(0, t, 3) == 0u);  // phase 0: all on queue 0
    CHECK(mt_submit_queue(1, 0, 3) == 0u);
    CHECK(mt_submit_queue(1, 1, 3) == 1u);
    CHECK(mt_submit_queue(1, 4, 3) == 1u);
    CHECK(mt_submit_queue(1, 5, 1) == 0u);
    CHECK(mt_submit_queue(1, 5, 0) == 0u);  // degenerate: no queues reported
    CHECK(mt_submit_path(0, true, true) == SubmitPath::Fence);
    CHECK(mt_submit_path(1, true, true) == SubmitPath::Timeline);
    CHECK(mt_submit_path(2, true, true) == SubmitPath::Submit2);
    CHECK(mt_submit_path(4, false, true) == SubmitPath::Fence);  // no timeline: falls back to a fence
    CHECK(mt_submit_path(5, true, false) == SubmitPath::Fence);  // no sync2: falls back to a fence
    CHECK(mt_submit_k(0, 0) != mt_submit_k(0, 1));
    CHECK(mt_submit_k(0, 1) != mt_submit_k(1, 1));
    CHECK(mt_submit_k(7, 63) % 2u == 1u);  // odd, so the transform stays a bijection on the input
}

TEST_CASE("afr colours: pure function of the frame, texel bytes in memory order") {
    CHECK(afr_clear_rgb(0).r == 16);
    CHECK(afr_clear_rgb(0).g == 64);
    CHECK(afr_clear_rgb(0).b == 200);
    CHECK(afr_clear_rgb(7).r == static_cast<uint8_t>(7 * 37 + 16));
    for (uint32_t k = 0; k < 600; ++k) {
        const AfrRgb a = afr_clear_rgb(k), b = afr_clear_rgb(k + 1), q = afr_quad_rgb(k);
        CHECK((a.r != b.r && a.g != b.g && a.b != b.b));
        CHECK((a.r != q.r && a.g != q.g && a.b != q.b));
    }
    const AfrRgb c{0x10, 0x40, 0xc8};
    CHECK(afr_texel_hex(c, true) == "c84010ff");   // B8G8R8A8: B G R A
    CHECK(afr_texel_hex(c, false) == "1040c8ff");  // R8G8B8A8: R G B A
    CHECK(afr_texel_word(c, true) == 0xff1040c8u);
    CHECK(afr_texel_word(c, false) == 0xffc84010u);
}

TEST_CASE("afr linear clear values: UNORM identity, SRGB decode round-trips to the byte") {
    CHECK(afr_linear_value(0, false) == 0.0f);
    CHECK(afr_linear_value(255, false) == 1.0f);
    CHECK(afr_linear_value(0, true) == 0.0f);
    CHECK(afr_linear_value(255, true) == doctest::Approx(1.0f));
    CHECK(afr_linear_value(128, true) == doctest::Approx(0.2158605f));
    for (int b = 0; b < 256; ++b) {  // the standard encode of the decoded value gives the byte back
        const double l = afr_linear_value(static_cast<uint8_t>(b), true);
        const double s = l <= 0.0031308 ? l * 12.92 : 1.055 * std::pow(l, 1.0 / 2.4) - 0.055;
        CHECK(static_cast<int>(std::lround(s * 255.0)) == b);
    }
}

TEST_CASE("afr_gpuload: owner under the frame pattern, and the calibrated load") {
    CHECK(!afr_owner_is_b("ab", 0));
    CHECK(afr_owner_is_b("ab", 1));
    CHECK(!afr_owner_is_b("", 2));
    CHECK(afr_owner_is_b("x", 3));  // invalid -> ab
    CHECK(afr_owner_is_b("aab", 2));
    CHECK(!afr_owner_is_b("aab", 4));
    CHECK(!afr_owner_is_b("a", 7));
    // 1 ms base + 0.01 ms per unit: 12 ms -> 1100
    CHECK(calib_load(1.64, 64, 3.56, 256, 12.0) == 1100u);
    // flat slope: proportional to the second point
    CHECK(calib_load(2.0, 64, 2.0, 256, 4.0) == 512u);
    CHECK(calib_load(0.0, 64, 0.0, 256, 4.0) == 256u);
    CHECK(calib_load(1.0, 64, 1000.0, 256, 0.001) == 1u);
    CHECK(calib_load(0.001, 64, 0.002, 256, 1000.0, 5000) == 5000u);
    CHECK(median_ms({3.0, 1.0, 2.0}) == 2.0);
    CHECK(median_ms({}) == 0.0);
}
