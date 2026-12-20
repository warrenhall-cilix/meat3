#include "layer/hud/color.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <limits>

#include "layer/hud/layout.h"

namespace wdb::hud {

const char* to_string(ColorMode m) {
    switch (m) {
        case ColorMode::Unorm: return "unorm";
        case ColorMode::Srgb: return "srgb";
        case ColorMode::Pq: return "pq";
        case ColorMode::Scrgb: return "scrgb";
    }
    return "unorm";
}

namespace {
bool srgb_format(VkFormat f) {
    switch (f) {
        case VK_FORMAT_R8G8B8A8_SRGB:
        case VK_FORMAT_B8G8R8A8_SRGB:
        case VK_FORMAT_A8B8G8R8_SRGB_PACK32:
        case VK_FORMAT_R8G8B8_SRGB:
        case VK_FORMAT_B8G8R8_SRGB:
            return true;
        default:
            return false;
    }
}
bool a2_format(VkFormat f) { return f == VK_FORMAT_A2B10G10R10_UNORM_PACK32 || f == VK_FORMAT_A2R10G10B10_UNORM_PACK32; }
}  // namespace

ColorDecision decide_color(VkFormat format, VkColorSpaceKHR cs) {
    ColorDecision d;
    if (cs == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
        d.mode = srgb_format(format) ? ColorMode::Srgb : ColorMode::Unorm;
    } else if (cs == VK_COLOR_SPACE_HDR10_ST2084_EXT && a2_format(format)) {
        d.mode = ColorMode::Pq;
    } else if (cs == VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT && format == VK_FORMAT_R16G16B16A16_SFLOAT) {
        d.mode = ColorMode::Scrgb;
    } else {
        d.mode = ColorMode::Unorm;
        d.unknown_cs = true;
    }
    return d;
}

namespace {
constexpr double kLn2 = 0.69314718055994530942;

double bits_to_double(uint64_t b) {
    double d;
    std::memcpy(&d, &b, sizeof d);
    return d;
}

// ln(x) for a finite x > 0: x = m * 2^e with m in [sqrt(1/2), sqrt(2)], ln(m) = 2 atanh((m - 1) / (m + 1)) as a series.
double ln_pos(double x) {
    uint64_t b;
    std::memcpy(&b, &x, sizeof b);
    int e = static_cast<int>((b >> 52) & 0x7ff);
    if (e == 0) {  // subnormal: scale by 2^54 first
        x *= 18014398509481984.0;
        std::memcpy(&b, &x, sizeof b);
        e = static_cast<int>((b >> 52) & 0x7ff) - 54;
    }
    e -= 1023;
    double m = bits_to_double((b & 0x000fffffffffffffULL) | 0x3ff0000000000000ULL);
    if (m > 1.4142135623730951) {
        m *= 0.5;
        ++e;
    }
    const double s = (m - 1.0) / (m + 1.0), s2 = s * s;  // |s| <= 0.172
    double sum = 0.0, term = s;
    for (int k = 1; k < 40; k += 2) {
        sum += term / k;
        term *= s2;
    }
    return 2.0 * sum + e * kLn2;
}

// 2^k for -1074 <= k <= 1023.
double pow2i(int k) {
    if (k >= -1022) return bits_to_double(static_cast<uint64_t>(k + 1023) << 52);
    return bits_to_double(static_cast<uint64_t>(k + 1023 + 54) << 52) / 18014398509481984.0;
}

// e^y: y = k ln2 + r with |r| <= ln2 / 2, e^r as a Taylor series.
double exp_(double y) {
    if (y < -745.0) return 0.0;
    if (y > 709.0) return std::numeric_limits<double>::infinity();
    const double kf = y / kLn2;
    const int k = static_cast<int>(kf >= 0.0 ? kf + 0.5 : kf - 0.5);
    const double r = y - k * kLn2;
    double sum = 1.0, term = 1.0;
    for (int i = 1; i <= 24; ++i) {
        term *= r / i;
        sum += term;
    }
    if (k < -1022) return sum * pow2i(k + 54) / 18014398509481984.0;
    return sum * pow2i(k);
}
}  // namespace

double pow_pos(double x, double y) {
    constexpr double kInf = std::numeric_limits<double>::infinity();
    if (x != x || y != y) return 0.0;  // NaN
    if (y == 0.0) return 1.0;
    if (!(x > 0.0)) return 0.0;
    if (x == kInf) return y > 0.0 ? kInf : 0.0;
    if (y == kInf || y == -kInf) {
        if (x == 1.0) return 1.0;
        return (x > 1.0) == (y > 0.0) ? kInf : 0.0;
    }
    return exp_(y * ln_pos(x));
}

double srgb_to_linear(double v) {
    v = std::clamp(v, 0.0, 1.0);
    return v <= 0.04045 ? v / 12.92 : pow_pos((v + 0.055) / 1.055, 2.4);
}

double linear_to_srgb(double v) {
    v = std::clamp(v, 0.0, 1.0);
    return v <= 0.0031308 ? v * 12.92 : 1.055 * pow_pos(v, 1.0 / 2.4) - 0.055;
}

namespace {
constexpr double kM1 = 2610.0 / 16384.0, kM2 = 2523.0 / 4096.0 * 128.0;
constexpr double kC1 = 3424.0 / 4096.0, kC2 = 2413.0 / 4096.0 * 32.0, kC3 = 2392.0 / 4096.0 * 32.0;
}  // namespace

double pq_from_nits(double nits) {
    const double y = std::clamp(nits / 10000.0, 0.0, 1.0);
    const double p = pow_pos(y, kM1);
    return pow_pos((kC1 + kC2 * p) / (1.0 + kC3 * p), kM2);
}

double nits_from_pq(double pq) {
    const double e = pow_pos(std::clamp(pq, 0.0, 1.0), 1.0 / kM2);
    const double num = std::max(e - kC1, 0.0);
    return 10000.0 * pow_pos(num / (kC2 - kC3 * e), 1.0 / kM1);
}

void bt709_to_bt2020(const double in[3], double out[3]) {
    static const double m[3][3] = {{0.6274040, 0.3292820, 0.0433136},
                                   {0.0690970, 0.9195400, 0.0113612},
                                   {0.0163916, 0.0880132, 0.8955950}};
    for (int r = 0; r < 3; ++r) out[r] = m[r][0] * in[0] + m[r][1] * in[1] + m[r][2] * in[2];
}

Rgba encode_color(uint8_t r, uint8_t g, uint8_t b, float alpha, ColorMode mode) {
    const double s[3] = {r / 255.0, g / 255.0, b / 255.0};
    double lin[3];
    for (int i = 0; i < 3; ++i) lin[i] = srgb_to_linear(s[i]);
    Rgba o{};
    o.v[3] = alpha;
    switch (mode) {
        case ColorMode::Unorm:
            for (int i = 0; i < 3; ++i) o.v[i] = static_cast<float>(s[i]);
            break;
        case ColorMode::Srgb:
            for (int i = 0; i < 3; ++i) o.v[i] = static_cast<float>(lin[i]);
            break;
        case ColorMode::Scrgb:
            for (int i = 0; i < 3; ++i) o.v[i] = static_cast<float>(lin[i] * kScrgbWhite);
            break;
        case ColorMode::Pq: {
            double w[3];
            bt709_to_bt2020(lin, w);
            for (int i = 0; i < 3; ++i) o.v[i] = static_cast<float>(pq_from_nits(std::max(w[i], 0.0) * kUiWhiteNits));
            break;
        }
    }
    return o;
}

void encode_palette(ColorMode mode, Rgba out[kPaletteSize]) {
    struct C {
        uint8_t r, g, b;
        float a;
    };
    // Indices: layout::Color. The background darkens what is under the panel (blended where the format allows it).
    static const C pal[kPaletteSize] = {
        {0, 0, 0, 0.6f},        // kBg
        {255, 255, 255, 1.0f},  // kWhite
        {165, 165, 165, 1.0f},  // kGrey
        {90, 220, 110, 1.0f},   // kGreen
        {245, 200, 70, 1.0f},   // kYellow
        {245, 85, 75, 1.0f},    // kRed
        {110, 200, 245, 1.0f},  // kCyan
    };
    static_assert(layout::kColorCount == kPaletteSize, "one palette entry per layout colour");
    for (int i = 0; i < kPaletteSize; ++i) out[i] = encode_color(pal[i].r, pal[i].g, pal[i].b, pal[i].a, mode);
}

}  // namespace wdb::hud
