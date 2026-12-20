// WDB HUD-2 (docs/HUD.md): the overlay's colours, pre-encoded on the CPU for the swapchain's format and colour space so
// the fragment shader writes them as they are. Pure (no Vulkan calls, no logging); unit-tested
// (tests/unit/test_hud_draw.cpp).
#pragma once

#include <vulkan/vulkan.h>

#include <cstdint>

namespace wdb::hud {

// unorm: an sRGB-nonlinear surface with a UNORM format; the values written are the sRGB code values.
// srgb:  a *_SRGB format; the values written are linear (the hardware encodes on store, and blends in linear).
// pq:    A2B10G10R10 / A2R10G10B10 with HDR10_ST2084: sRGB -> linear -> BT.2020 -> nits (UI white 200) -> PQ.
// scrgb: R16G16B16A16_SFLOAT with EXTENDED_SRGB_LINEAR: linear BT.709, 1.0 = 80 nits, so UI white = 2.5.
enum class ColorMode { Unorm, Srgb, Pq, Scrgb };
const char* to_string(ColorMode m);  // unorm | srgb | pq | scrgb

struct ColorDecision {
    ColorMode mode = ColorMode::Unorm;
    bool unknown_cs = false;  // a colour space (or format / colour space pair) not listed above: unorm, the caller logs it once
};
ColorDecision decide_color(VkFormat format, VkColorSpaceKHR cs);

constexpr double kUiWhiteNits = 200.0;  // HDR: where SDR UI white sits
constexpr double kScrgbWhite = kUiWhiteNits / 80.0;  // 2.5

// x^y for x > 0, to within about 1e-13 relative; defined everywhere: 0 for x <= 0 or a NaN argument, 1 for y == 0, the
// IEEE limits for infinities. The layer does not link libm (no new
// NEEDED entry: scripts/check-abi.sh), so the functions below use this instead of std::pow.
double pow_pos(double x, double y);
// sRGB transfer function (IEC 61966-2-1), on [0, 1].
double srgb_to_linear(double v);
double linear_to_srgb(double v);
// SMPTE ST 2084 inverse EOTF: absolute luminance in cd/m2 (0-10000) -> PQ signal (0-1), and back.
double pq_from_nits(double nits);
double nits_from_pq(double pq);
// Linear BT.709 / sRGB primaries -> linear BT.2020 primaries (ITU-R BT.2087 matrix).
void bt709_to_bt2020(const double in[3], double out[3]);

struct Rgba {
    float v[4];
};
// An sRGB colour (8-bit code values) with alpha, as the shader must write it for `mode`.
Rgba encode_color(uint8_t r, uint8_t g, uint8_t b, float alpha, ColorMode mode);

// The overlay palette (indices: layout.h Color), encoded for `mode`. 7 x 16 bytes: with the extent scale (8 bytes) it
// fits the 128-byte push-constant minimum.
constexpr int kPaletteSize = 7;
void encode_palette(ColorMode mode, Rgba out[kPaletteSize]);

}  // namespace wdb::hud
