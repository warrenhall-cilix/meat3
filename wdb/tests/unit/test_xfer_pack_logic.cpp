// Ruling 58, packed transfers (src/layer/mirror/xfer_pack_logic.h; docs/AFR.md section 21): the reference coder against edge
// cases (zeros, ones, noise, gradients, NaN / infinity / denormal half floats, odd sizes that do not fill a block), the layout,
// the in-place decode, the knob, the formats and the auto back-off.
#include <doctest/doctest.h>

#include <cstring>
#include <vector>

#include "common/content_gen.h"
#include "layer/mirror/xfer_pack_logic.h"

using namespace wdb::mirror::xfer::pack;

namespace {

// Round trip: encode, decode, compare every byte of every channel kept (the unsent alpha must come back as the fill).
// Returns the sent bytes.
uint64_t round_trip(const std::vector<uint8_t>& raw, VkFormat f, bool opaque, bool fixed) {
    const Fmt m = classify(f, opaque);
    REQUIRE(m.texel != 0);
    const std::optional<Plan> p = plan(m, raw.size(), fixed);
    REQUIRE(p.has_value());
    std::vector<uint8_t> slot(p->slot_bytes, 0xA5);  // stale bytes in the unused parts of block regions
    const uint64_t counter = encode(raw.data(), *p, slot.data());
    CHECK(rd32(slot.data()) == kMagic);
    CHECK(rd32(slot.data() + 8) == counter);
    std::vector<uint8_t> out(raw.size(), 0x5A);
    decode(slot.data(), *p, out.data());
    std::vector<uint8_t> want = raw;
    if (m.nch == 3)
        for (uint64_t t = 0; t < p->ntex; ++t) set_elem(want.data(), m, t, 3, m.fill);
    CHECK(out == want);
    // The in-place decode gives the same raw stream at data_off, and a decode afterwards (raw_all) still gives it.
    std::vector<uint8_t> s2 = slot;
    const uint8_t* view = decode_in_place(s2.data(), *p);
    CHECK(std::memcmp(view, want.data(), want.size()) == 0);
    CHECK(rd32(s2.data() + 12) == 1u);
    std::vector<uint8_t> out2(raw.size(), 0);
    decode(s2.data(), *p, out2.data());
    CHECK(out2 == want);
    return sent_bytes(*p, counter);
}

std::vector<uint8_t> gen(wdb::content::Kind k, uint32_t w, uint32_t h, uint32_t texel, uint32_t seed = 1) {
    std::vector<uint8_t> v(size_t{w} * h * texel);
    wdb::content::fill(k, w, h, texel, seed, v.data());
    return v;
}

}  // namespace

TEST_CASE("xfer_pack: the knob") {
    CHECK(parse_knob("off") == Knob::Off);
    CHECK(parse_knob(" AUTO ") == Knob::Auto);
    CHECK(parse_knob("drop") == Knob::Drop);
    CHECK(parse_knob("raw") == Knob::Raw);
    CHECK_FALSE(parse_knob("lossy").has_value());
    CHECK(std::string(to_string(Knob::Auto)) == "auto");
    CHECK(std::string(to_string(Why::Backoff)) == "backoff");
}

TEST_CASE("xfer_pack: formats: 8-bit and 16-bit four-channel only; alpha left out only for an opaque presented image") {
    CHECK(classify(VK_FORMAT_B8G8R8A8_SRGB, false).texel == 4);
    CHECK(classify(VK_FORMAT_B8G8R8A8_SRGB, false).nch == 4);
    CHECK(classify(VK_FORMAT_B8G8R8A8_SRGB, true).nch == 3);
    CHECK(classify(VK_FORMAT_B8G8R8A8_SRGB, true).fill == 0xFFu);
    CHECK(classify(VK_FORMAT_R16G16B16A16_SFLOAT, true).fill == 0x3C00u);
    CHECK(classify(VK_FORMAT_R16G16B16A16_SFLOAT, false).esize == 16);
    CHECK(classify(VK_FORMAT_R8G8B8A8_UINT, true).nch == 4);  // integer: alpha kept
    CHECK(classify(VK_FORMAT_A2B10G10R10_UNORM_PACK32, true).texel == 0);
    CHECK(classify(VK_FORMAT_R32_SFLOAT, false).texel == 0);
    CHECK(classify(VK_FORMAT_D32_SFLOAT, false).texel == 0);
    CHECK(classify(VK_FORMAT_R8G8B8_UNORM, false).texel == 0);
}

TEST_CASE("xfer_pack: layout") {
    const Fmt m = classify(VK_FORMAT_R8G8B8A8_UNORM, false);
    const Plan p = *plan(m, 2560ull * 1440 * 4, false);
    CHECK(p.ntex == 2560ull * 1440);
    CHECK(p.nblocks == 57600);
    CHECK(p.hdr_words == 2);
    CHECK(p.data_off % kDataAlign == 0);
    CHECK(p.data_off >= kStreamHeader + 57600ull * 8);
    CHECK(p.slot_bytes == p.data_off + 57600ull * 256);
    const Plan q = *plan(m, 67ull * 33 * 4, true);
    CHECK(q.hdr_words == 0);
    CHECK(q.data_off == kDataAlign);
    CHECK(q.nblocks == (67 * 33 + 63) / 64);
    CHECK_FALSE(plan(m, 6, false).has_value());  // not a whole number of texels
    CHECK_FALSE(plan(Fmt{}, 64, false).has_value());
}

TEST_CASE("xfer_pack: round trips, 8-bit") {
    using wdb::content::Kind;
    for (bool opaque : {false, true})
        for (bool fixed : {false, true})
            for (Kind k : {Kind::Zero, Kind::Ones, Kind::Noise, Kind::Gradient, Kind::Scene, Kind::Saw})
                for (auto wh : {std::pair<uint32_t, uint32_t>{67, 33}, {1, 1}, {63, 1}, {65, 1}, {128, 2}, {7, 9}}) {
                    CAPTURE(opaque);
                    CAPTURE(fixed);
                    CAPTURE(wh.first);
                    CAPTURE(wh.second);
                    INFO("content " << wdb::content::to_string(k));
                    round_trip(gen(k, wh.first, wh.second, 4), VK_FORMAT_B8G8R8A8_UNORM, opaque, fixed);
                }
}

TEST_CASE("xfer_pack: round trips, 16-bit float: NaN, infinity, denormals, negative zero") {
    using wdb::content::Kind;
    for (bool opaque : {false, true})
        for (bool fixed : {false, true})
            for (Kind k : {Kind::Zero, Kind::Ones, Kind::Noise, Kind::Gradient, Kind::Scene, Kind::Special16})
                for (auto wh : {std::pair<uint32_t, uint32_t>{67, 33}, {1, 1}, {65, 1}, {13, 5}}) {
                    CAPTURE(opaque);
                    CAPTURE(fixed);
                    INFO("content " << wdb::content::to_string(k));
                    round_trip(gen(k, wh.first, wh.second, 8), VK_FORMAT_R16G16B16A16_SFLOAT, opaque, fixed);
                }
}

TEST_CASE("xfer_pack: sizes: constant blocks cost their headers, noise costs raw plus headers, drop costs three quarters") {
    using wdb::content::Kind;
    const uint32_t w = 256, h = 64;
    const uint64_t raw = uint64_t{w} * h * 4;
    const uint64_t nb = uint64_t{w} * h / 64;
    // All zeros: every width 0: only the headers.
    CHECK(round_trip(gen(Kind::Zero, w, h, 4), VK_FORMAT_R8G8B8A8_UNORM, false, false) == kStreamHeader + nb * 8);
    // Noise: every width 8: raw plus the headers.
    CHECK(round_trip(gen(Kind::Noise, w, h, 4), VK_FORMAT_R8G8B8A8_UNORM, false, false) == kStreamHeader + nb * 8 + raw);
    // Drop on an opaque image: three bytes per texel, no headers.
    CHECK(round_trip(gen(Kind::Noise, w, h, 4), VK_FORMAT_R8G8B8A8_UNORM, true, true) == kStreamHeader + raw * 3 / 4);
    // A smooth gradient shrinks a lot; the scene shrinks less.
    const uint64_t grad = round_trip(gen(Kind::Gradient, w, h, 4), VK_FORMAT_R8G8B8A8_UNORM, true, false);
    CHECK(grad < raw / 2);
}

TEST_CASE("xfer_pack: one block by hand") {
    // Two texels of RGBA8 (a partial block): channel 0 = 10, 13 (base 10, width 2), channel 1 = 7, 7 (width 0),
    // channel 2 = 0, 255 (width 8), channel 3 = 1, 0 (width 1).
    const uint8_t raw[8] = {10, 7, 0, 1, 13, 7, 255, 0};
    const Plan p = *plan(classify(VK_FORMAT_R8G8B8A8_UNORM, false), 8, false);
    std::vector<uint8_t> slot(p.slot_bytes, 0);
    const uint64_t counter = encode(raw, p, slot.data());
    const BlockHdr b = read_hdr(slot.data() + kStreamHeader, p.fmt);
    CHECK(b.base[0] == 10);
    CHECK(b.width[0] == 2);
    CHECK(b.width[1] == 0);
    CHECK(b.base[1] == 7);
    CHECK(b.width[2] == 8);
    CHECK(b.width[3] == 1);
    CHECK(counter == 4 * 2 * (2 + 0 + 8 + 1));
    const uint8_t* d = slot.data() + p.data_off;
    CHECK(rd32(d) == (0u | 3u << 2));             // plane 0: 0, 3 at 2 bits each
    CHECK(rd32(d + 16) == (0u | 255u << 8));      // plane 2 starts after plane 0's 4 words
    CHECK(rd32(d + 16 + 64) == 1u);               // plane 3 after plane 2's 16 words
}

TEST_CASE("xfer_pack: auto back-off") {
    Backoff b;
    for (uint32_t i = 0; i < kBadRun - 1; ++i) {
        CHECK(backoff_pack(&b));
        backoff_observe(&b, 90, 100);
    }
    CHECK(b.hold == 0);
    backoff_observe(&b, 50, 100);  // a good one resets the run
    CHECK(b.bad_run == 0);
    for (uint32_t i = 0; i < kBadRun; ++i) backoff_observe(&b, 86, 100);
    CHECK(b.hold == kHold);
    uint32_t raw = 0;
    for (uint32_t i = 0; i < kHold + 1; ++i) raw += backoff_pack(&b) ? 0 : 1;
    CHECK(raw == kHold);
    backoff_observe(&b, 85, 100);  // exactly 15 per cent smaller: good
    CHECK(b.bad_run == 0);
}

TEST_CASE("xfer_pack: push constants") {
    const Plan p = *plan(classify(VK_FORMAT_R16G16B16A16_SFLOAT, true), 3840ull * 2160 * 8, false);
    const Push pc = push_for(p, 1234);
    CHECK(pc.ntex == 3840u * 2160u);
    CHECK(pc.nch == 3);
    CHECK(pc.fill == 0x3C00u);
    CHECK(pc.hdr_words == 4);
    CHECK(pc.data_word * 4ull == p.data_off);
    CHECK(groups_y(p) * uint64_t{kGx} >= p.nblocks);
    CHECK(groups_y(p) <= 65535u);
}
