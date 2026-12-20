// Test content for packed transfers (ruling 58; docs/GAMELIKE.md "Content modes", docs/AFR.md section 21): images of known
// character, the same bytes on every machine. Used by wdb_smoke's --content modes, the transport's pack self-test and bench,
// and the coder's unit tests. Header-only, no dependencies.
//   noise      every bit random: the coder's worst case
//   gradient   a smooth gradient with a one-step dither (banding-free): smooth content, the best realistic case
//   scene      several octaves of value noise, a few hard-edged shapes and fine texture: the nearest to a game frame that can be
//              made without a game (an assumption, not a measurement of games)
//   zero, ones, saw (the self-test's byte ramp), special16 (half floats: NaN with payloads, both infinities, denormals, -0)
// 8-bit images (texel 4) are RGBA bytes; 16-bit images (texel 8) are four IEEE half floats. Alpha is 1.0 except in noise,
// saw and special16.
#pragma once

#include <cmath>
#include <cstdint>
#include <cstring>

namespace wdb::content {

enum class Kind : uint8_t { Zero, Ones, Noise, Gradient, Scene, Saw, Special16 };

inline const char* to_string(Kind k) {
    switch (k) {
        case Kind::Zero: return "zero";
        case Kind::Ones: return "ones";
        case Kind::Noise: return "noise";
        case Kind::Gradient: return "gradient";
        case Kind::Scene: return "scene";
        case Kind::Saw: return "saw";
        case Kind::Special16: return "special16";
    }
    return "?";
}
inline bool parse(const char* s, Kind* k) {
    for (Kind c : {Kind::Zero, Kind::Ones, Kind::Noise, Kind::Gradient, Kind::Scene, Kind::Saw, Kind::Special16})
        if (std::strcmp(s, to_string(c)) == 0) {
            *k = c;
            return true;
        }
    return false;
}

inline uint32_t hash(uint32_t x) {
    x ^= x >> 16;
    x *= 0x7feb352dU;
    x ^= x >> 15;
    x *= 0x846ca68bU;
    x ^= x >> 16;
    return x;
}
inline uint32_t hash3(uint32_t a, uint32_t b, uint32_t c) { return hash(a * 0x9E3779B1u ^ hash(b * 0x85EBCA77u ^ hash(c + 0x165667B1u))); }
inline float unit(uint32_t h) { return static_cast<float>(h >> 8) * (1.0f / 16777216.0f); }

// Value noise in [0, 1): bilinear between hashed lattice values, smoothstep weights.
inline float value_noise(float x, float y, uint32_t seed) {
    const float fx = std::floor(x), fy = std::floor(y);
    const int32_t ix = static_cast<int32_t>(fx), iy = static_cast<int32_t>(fy);
    float tx = x - fx, ty = y - fy;
    tx = tx * tx * (3 - 2 * tx);
    ty = ty * ty * (3 - 2 * ty);
    auto at = [&](int32_t a, int32_t b) { return unit(hash3(static_cast<uint32_t>(a), static_cast<uint32_t>(b), seed)); };
    const float a = at(ix, iy), b = at(ix + 1, iy), c = at(ix, iy + 1), d = at(ix + 1, iy + 1);
    return (a + (b - a) * tx) + ((c + (d - c) * tx) - (a + (b - a) * tx)) * ty;
}

// The scene's colour channel c at (x, y) in [0, 1].
inline float scene_value(uint32_t x, uint32_t y, uint32_t c, uint32_t seed) {
    const float fx = static_cast<float>(x), fy = static_cast<float>(y);
    float v = 0, amp = 0.5f, scale = 1.0f / 160.0f;
    for (int o = 0; o < 5; ++o) {  // octaves: 160, 80, 40, 20, 10 pixel features
        v += amp * value_noise(fx * scale, fy * scale, seed * 131u + c * 17u + static_cast<uint32_t>(o));
        amp *= 0.5f;
        scale *= 2.0f;
    }
    // Hard-edged shapes: a cell grid where some cells hold a flat-shaded block (walls, signs, UI).
    const uint32_t cx = x / 96, cy = y / 72;
    const uint32_t hc = hash3(cx, cy, seed + 7);
    if ((hc & 3u) == 0) {
        const uint32_t lx = x % 96, ly = y % 72;
        if (lx > 8 && lx < 88 && ly > 6 && ly < 66) v = 0.15f + 0.7f * unit(hash3(cx, cy, seed * 3 + c)) + 0.05f * value_noise(fx / 3, fy / 3, seed + c);
    }
    // Fine texture (film grain, surface detail): +-2 per cent.
    v += 0.04f * (unit(hash3(x, y, seed * 7 + c)) - 0.5f);
    return v < 0 ? 0 : v > 1 ? 1 : v;
}

inline uint16_t half_bits(float f) {
    uint32_t x;
    std::memcpy(&x, &f, 4);
    const uint32_t sign = (x >> 16) & 0x8000u;
    int32_t e = static_cast<int32_t>((x >> 23) & 0xFF) - 127 + 15;
    uint32_t m = x & 0x7FFFFFu;
    if (e <= 0) return static_cast<uint16_t>(sign);  // the generator never makes values that small
    if (e >= 31) return static_cast<uint16_t>(sign | 0x7C00u);
    m += 0x1000u;  // round
    if (m & 0x800000u) m = 0, ++e;
    return static_cast<uint16_t>(sign | static_cast<uint32_t>(e) << 10 | m >> 13);
}

// Fills a w x h image (texel 4 or 8 bytes) with `k`. `seed` varies the content (frames, slots).
inline void fill(Kind k, uint32_t w, uint32_t h, uint32_t texel, uint32_t seed, uint8_t* out) {
    const size_t n = static_cast<size_t>(w) * h * texel;
    switch (k) {
        case Kind::Zero: std::memset(out, 0, n); return;
        case Kind::Ones: std::memset(out, 0xFF, n); return;
        case Kind::Noise:
            for (size_t i = 0; i < n; i += 4) {
                const uint32_t r = hash3(static_cast<uint32_t>(i), seed, 99);
                std::memcpy(out + i, &r, n - i < 4 ? n - i : 4);
            }
            return;
        case Kind::Saw:
            for (size_t i = 0; i < n; ++i) out[i] = static_cast<uint8_t>((i * 131 + seed * 17 + 7) & 0xff);
            return;
        case Kind::Special16: {
            static const uint16_t sp[] = {0x7C00u, 0xFC00u, 0x7E00u, 0x7C01u, 0xFFFFu, 0x7FFFu, 0x0001u, 0x03FFu, 0x8000u, 0x0000u, 0x3C00u, 0xBC00u, 0x7BFFu, 0x8001u};
            const size_t ns = sizeof sp / sizeof sp[0];
            for (size_t i = 0; i + 1 < n; i += 2) {
                const uint16_t v = sp[(hash3(static_cast<uint32_t>(i / 2), seed, 5) >> 4) % ns];
                out[i] = static_cast<uint8_t>(v), out[i + 1] = static_cast<uint8_t>(v >> 8);
            }
            return;
        }
        case Kind::Gradient:
        case Kind::Scene:
            break;
    }
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) {
            float v[4];
            if (k == Kind::Gradient) {
                const float gx = static_cast<float>(x) / static_cast<float>(w > 1 ? w - 1 : 1);
                const float gy = static_cast<float>(y) / static_cast<float>(h > 1 ? h - 1 : 1);
                v[0] = gx, v[1] = gy, v[2] = 0.5f * (gx + gy) * (0.75f + 0.25f * static_cast<float>(seed % 4) / 3.0f), v[3] = 1;
            } else {
                for (uint32_t c = 0; c < 3; ++c) v[c] = scene_value(x, y, c, seed);
                v[3] = 1;
            }
            uint8_t* p = out + (static_cast<size_t>(y) * w + x) * texel;
            for (uint32_t c = 0; c < 4; ++c) {
                if (texel == 4) {
                    // One-step dither for the gradient (a value between two steps rounds either way by a hash).
                    const float d = (k == Kind::Gradient && c < 3) ? unit(hash3(x, y, seed * 4 + c)) - 0.5f : 0.0f;
                    const float s = v[c] * 255.0f + d + 0.5f;
                    p[c] = static_cast<uint8_t>(s < 0 ? 0 : s > 255 ? 255 : s);
                } else {
                    const uint16_t hb = half_bits(c < 3 ? v[c] * 4.0f : v[c]);  // HDR: up to 4.0
                    p[2 * c] = static_cast<uint8_t>(hb), p[2 * c + 1] = static_cast<uint8_t>(hb >> 8);
                }
            }
        }
}

}  // namespace wdb::content
