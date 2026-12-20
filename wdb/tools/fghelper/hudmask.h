// Takes a fixed HUD shape (the crosshair) out of a copy of the middle of the picture, for AMD's HUDLessColor input: the generator
// then moves the scene only and puts the HUD back unmoved.
// The crosshair may be see-through (Subnautica 2: a ring that covers about 20 %), so its pixels change with the scene. What stays the
// same is the blend:  shown = a * scene + b,  with a and b fixed per pixel. The scene under a HUD pixel is not known, the average of
// the HUD-free pixels around it is close enough over many frames; a and b are the straight-line fit of one against the other. Then
// scene = (shown - b) / a. Nearly solid pixels (small a) get the surroundings instead.
// Learned only from frames in which the area moves: a still picture cannot tell HUD from scene. Checked on every frame: when the
// shape is not there (menu, cut-scene), the copy is left as it is.
// Pixels are 4 bytes: 8-bit channels, or 10:10:10:2 with ten=true.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>
struct HudMask {
    static constexpr int R = 10, FIT = 60, GONE = 400, READY = 3;   // radius of the surroundings, learned frames per fit, frames without the shape before starting over
    uint32_t w = 0, h = 0; bool ten = false; int masked = 0, fits = 0; float presence = 0;
    std::vector<uint32_t> out;
    void init(uint32_t W, uint32_t H, bool Ten) {
        w = W; h = H; ten = Ten; const size_t n = (size_t)W * H; out.assign(n, 0); prev.assign(n, 0);
        px.assign(n * 3, 0); rf.assign(n * 3, 0); sat.assign((size_t)(W + 1) * (H + 1) * 4, 0); tick = 0; have = false; forget();
    }
    // src: the area's first pixel inside the full picture, pitch in bytes. Returns true when out holds a picture without the shape.
    bool update(const uint8_t* src, size_t pitch) {
        const size_t n = (size_t)w * h; for (uint32_t y = 0; y < h; y++) memcpy(&out[(size_t)y * w], src + y * pitch, (size_t)w * 4);
        tick++; const bool learnTick = (tick & 1) == 0; if (!masked && !learnTick) return false;
        for (size_t i = 0; i < n; i++) for (int c = 0; c < 3; c++) px[i * 3 + c] = ch(out[i], c);
        surroundings();
        bool there = false;
        if (masked) {
            double st = 0, tt = 0;                  // how much of the learned shape is in this picture: 1 = all of it, 0 = none
            for (size_t i = 0; i < n; i++) if (core[i]) for (int c = 0; c < 3; c++) { const float x = rf[i * 3 + c], t = B[i * 3 + c] - (1 - A[i]) * x; st += (px[i * 3 + c] - x) * t; tt += t * t; }
            const float s = tt > 1e-4 * masked ? (float)(st / tt) : presence; presence += 0.1f * (std::clamp(s, -1.f, 2.f) - presence);
            // one picture says little over a busy scene (0.4 to 0.6 in play, 2026-12-19): slow average, and off only well below where it goes on
            on = on ? presence > 0.2f : presence > 0.5f; there = on;
        }
        if (learnTick) {
            size_t moved = 0; if (have) for (size_t i = 0; i < n; i++) moved += out[i] != prev[i] && differs(out[i], prev[i]);
            const bool moving = have && moved * 4 > n; prev = out; have = true;
            if (moving) { if (!masked || there) { gone = 0; learn(); } else if (++gone > GONE) forget(); }
        }
        if (!there || !masked || fits < READY) return false;   // the first fits still hold traces of the scene
        for (size_t i = 0; i < n; i++) if (wide[i]) {
            uint32_t v = out[i] & (ten ? 0xc0000000u : 0xff000000u);
            for (int c = 0; c < 3; c++) { const float q = A[i] < 0.25f ? rf[i * 3 + c] : (px[i * 3 + c] - B[i * 3 + c]) / A[i]; const int top = ten ? 1023 : 255; v |= (uint32_t)std::clamp((int)std::lround(q * top), 0, top) << ((ten ? 10 : 8) * c); }
            out[i] = v;
        }
        return true;
    }
private:
    uint32_t tick = 0; bool have = false, on = false; int cnt = 0, gone = 0, since = 0;
    std::vector<uint32_t> prev; std::vector<uint8_t> core, wide; std::vector<float> px, rf, sat, A, B;
    std::vector<double> acc;   // per pixel: sum x[3], sum y[3], sum xx, sum xy, sum d, sum dd
    float ch(uint32_t p, int c) const { return ten ? ((p >> (10 * c)) & 1023) / 1023.f : ((p >> (8 * c)) & 255) / 255.f; }
    bool differs(uint32_t a, uint32_t b) const { for (int c = 0; c < 3; c++) if (std::fabs(ch(a, c) - ch(b, c)) > 6 / 255.f) return true; return false; }
    void forget() { const size_t n = (size_t)w * h; core.assign(n, 0); wide.assign(n, 0); A.assign(n, 1); B.assign(n * 3, 0); acc.assign(n * 10, 0); cnt = gone = since = masked = fits = 0; presence = 0; on = false; }
    void surroundings() {      // rf = mean of the pixels within R that are not HUD (a summed-area table; the 4th value counts pixels)
        const size_t sw = w + 1;
        for (uint32_t y = 0; y < h; y++) { float run[4] = {}; for (uint32_t x = 0; x < w; x++) {
            const size_t i = (size_t)y * w + x; if (!wide[i]) { for (int c = 0; c < 3; c++) run[c] += px[i * 3 + c]; run[3] += 1; }
            for (int c = 0; c < 4; c++) sat[((y + 1) * sw + x + 1) * 4 + c] = sat[(y * sw + x + 1) * 4 + c] + run[c]; } }
        for (uint32_t y = 0; y < h; y++) for (uint32_t x = 0; x < w; x++) {
            const size_t x0 = x > (uint32_t)R ? x - R : 0, x1 = std::min(w, x + R + 1), y0 = y > (uint32_t)R ? y - R : 0, y1 = std::min(h, y + R + 1);
            const float *a = &sat[(y0 * sw + x0) * 4], *b = &sat[(y0 * sw + x1) * 4], *d = &sat[(y1 * sw + x0) * 4], *e = &sat[(y1 * sw + x1) * 4];
            const float k = e[3] - b[3] - d[3] + a[3]; const size_t i = ((size_t)y * w + x) * 3;
            for (int c = 0; c < 3; c++) rf[i + c] = k > 0 ? (e[c] - b[c] - d[c] + a[c]) / k : px[i + c];
        }
    }
    void learn() {
        const size_t n = (size_t)w * h;
        for (size_t i = 0; i < n; i++) { double* s = &acc[i * 10]; double d = 0; for (int c = 0; c < 3; c++) { const double x = rf[i * 3 + c], y = px[i * 3 + c]; s[c] += x; s[3 + c] += y; s[6] += x * x; s[7] += x * y; d += (y - x) / 3; } s[8] += d; s[9] += d * d; }
        cnt++; if (++since < FIT) return;
        since = 0;
        std::vector<uint8_t> m(n, 0), m2(n, 0), g(n, 0); std::vector<float> na(n, 1), nb(n * 3, 0); const double N = cnt, need = std::max(0.25, 4.6 / std::sqrt(N));   // a steady small tint counts more the longer it was watched
        // An average varies less than a single pixel, so the fit of plain scene is a little off 1 as well: take every slope relative to the typical one.
        std::vector<float> sl(n); for (size_t i = 0; i < n; i++) { const double* s = &acc[i * 10]; double cov = s[7], var = s[6]; for (int c = 0; c < 3; c++) { cov -= s[c] * s[3 + c] / N; var -= s[c] * s[c] / N; } sl[i] = (float)(cov / std::max(var, 1e-6)); }
        std::vector<float> md0 = sl; std::nth_element(md0.begin(), md0.begin() + n / 2, md0.end()); const double typ = std::clamp((double)md0[n / 2], 0.5, 2.0);
        for (size_t i = 0; i < n; i++) {
            const double* s = &acc[i * 10];
            const double a = std::clamp(sl[i] / typ, 0.0, 1.0), md = s[8] / N, sd = std::sqrt(std::max(s[9] / N - md * md, 1e-9)); double tint = 0;
            na[i] = (float)a; for (int c = 0; c < 3; c++) { nb[i * 3 + c] = (float)((s[3 + c] - a * s[c]) / N); tint = std::max(tint, std::fabs((double)nb[i * 3 + c])); }
            m[i] = a < 0.88 && tint > 0.04 && std::fabs(md) / (sd + 0.01) > need;
        }
        int count = 0;
        for (uint32_t y = 1; y + 1 < h; y++) for (uint32_t x = 1; x + 1 < w; x++) {      // no lone pixels; one pixel of margin for soft edges
            const size_t i = (size_t)y * w + x; if (!m[i]) continue; int k = 0; for (int dy = -1; dy <= 1; dy++) for (int dx = -1; dx <= 1; dx++) k += m[i + dy * (int)w + dx];
            if (k >= 4) { m2[i] = 1; count++; for (int dy = -1; dy <= 1; dy++) memset(&g[i + dy * (int)w - 1], 1, 3); }
        }
        // The first two fits only find the shape, with surroundings that still had it in them: start again without it. After that the
        // sums are kept and halved now and then, so that old scenes fade.
        const bool few = count < 12, many = (size_t)count * 5 > n;
        if (fits < 2 && !few) { std::fill(acc.begin(), acc.end(), 0.0); cnt = 0; }
        else if (cnt >= FIT * 8) { for (double& v : acc) v *= 0.5; cnt /= 2; }
        if (many) { forget(); return; }   // far too much for a crosshair
        if (few) return;                  // nothing yet: keep watching
        if (!masked) { presence = 1; on = true; }
        core = m2; wide = g; A = na; B = nb; masked = count; fits++;
    }
};
