// c++ -std=c++17 -O2 test_hudmask.cpp -o t && ./t [recording made with --hud-dump]
#include "hudmask.h"
#include <chrono>
#include <cstdio>
static int bad = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); bad++; } } while (0)
static const uint32_t W = 128, H = 128; static float alpha = 0.2f;   // cover of the test crosshair
static bool cross(uint32_t x, uint32_t y) { return (x >= 63 && x <= 65 && y >= 54 && y <= 74) || (y >= 63 && y <= 65 && x >= 54 && x <= 74); }
static int scene(int x, int y, int c) { return (int)(110 + 50 * std::sin(x * .09 + c) + 40 * std::sin(y * .13 + x * .05 + c * 2)); }
static void frame(std::vector<uint32_t>& f, int s, bool hud) { for (uint32_t y = 0; y < H; y++) for (uint32_t x = 0; x < W; x++) { uint32_t v = 0xff000000u; for (int c = 0; c < 3; c++) { float q = (float)scene((int)x + s, (int)y + s / 2, c); if (hud && cross(x, y)) q = q * (1 - alpha) + 240 * alpha; v |= (uint32_t)(q + .5f) << (8 * c); } f[y * W + x] = v; } }
static double err(const std::vector<uint32_t>& a, int s) { double e = 0; int k = 0; for (uint32_t y = 0; y < H; y++) for (uint32_t x = 0; x < W; x++) if (cross(x, y)) for (int c = 0; c < 3; c++) { e += std::abs((int)((a[y * W + x] >> (8 * c)) & 255) - scene((int)x + s, (int)y + s / 2, c)); k++; } return e / k; }
int main(int argc, char** argv) {
    std::vector<uint32_t> f(W * H); auto run = [&](HudMask& m, int s, bool hud) { frame(f, s, hud); return m.update((uint8_t*)f.data(), W * 4); };
    for (float al : { 0.2f, 0.5f, 1.0f }) { alpha = al; HudMask m; m.init(W, H, false); bool u = false; int s = 0; for (int i = 0; i < 900; i++) u = run(m, s += 4, true);
        printf("cover %.1f: found %d of 117, error %.1f -> %.1f of 255\n", al, m.masked, err(f, s), err(m.out, s)); CHECK(u); CHECK(err(m.out, s) < err(f, s) * 0.35);
        for (int i = 0; i < 100; i++) u = run(m, s, true); CHECK(u);                       // standing still: kept
        for (int i = 0; i < 30; i++) u = run(m, s += 4, false); CHECK(!u); CHECK(m.out == f);  // shape gone: copy untouched
        for (int i = 0; i < 30; i++) u = run(m, s += 4, true); CHECK(u); }                   // back again: used at once
    alpha = 0.2f;
    { HudMask m; m.init(W, H, false); bool any = false; for (int i = 0; i < 900; i++) any |= run(m, i * 4, false); CHECK(!any); }   // no HUD
    { HudMask m; m.init(W, H, false); bool any = false; for (int i = 0; i < 900; i++) any |= run(m, 7, true); CHECK(!any); }       // a still picture teaches nothing
    {   // a busy scene of hard-edged blocks: once in use it stays in use
        HudMask m; m.init(W, H, false); int s = 0, used = 0, flips = 0; bool was = false;
        for (int i = 0; i < 1500; i++) { s += 3; frame(f, s, false); for (uint32_t y = 0; y < H; y++) for (uint32_t x = 0; x < W; x++) { uint32_t k = ((x + s) / 7) * 2654435761u ^ ((y + s / 2) / 7) * 40503u * 65537u; k ^= k >> 15; k *= 0x5bd1e995u; k ^= k >> 13; uint32_t v = 0xff000000u; for (int c = 0; c < 3; c++) { float q = (float)((k >> (8 * c)) & 255); if (cross(x, y)) q = q * .8f + 48; v |= (uint32_t)(q + .5f) << (8 * c); } f[y * W + x] = v; }
            const bool u = m.update((uint8_t*)f.data(), W * 4); flips += u != was; was = u; used += u; }
        printf("busy scene: used %d of 1500, switched %d times, found %d\n", used, flips, m.masked); CHECK(used > 900); CHECK(flips <= 3); }
    if (argc > 1) {                                                                          // a real recording (256x256, 10:10:10:2)
        FILE* r = fopen(argv[1], "rb"); if (!r) return 2; std::vector<uint32_t> g(256 * 256); uint64_t id; HudMask m; m.init(128, 128, true); int i = 0, used = 0, last = -1; double ms = 0, worst = 0; FILE* o = argc > 2 ? fopen(argv[2], "wb") : nullptr;
        while (fread(&id, 8, 1, r) == 1 && fread(g.data(), 4, g.size(), r) == g.size()) {
            auto t = std::chrono::steady_clock::now(); const bool u = m.update((uint8_t*)&g[64 * 256 + 64], 256 * 4); const double d = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count(); ms += d; worst = std::max(worst, d); used += u;
            if (o) { for (int y = 0; y < 128; y++) fwrite(&g[(64 + y) * 256 + 64], 4, 128, o); fwrite(m.out.data(), 4, m.out.size(), o); }
            if (i % 60 == 59) { printf("clip %2d: used %2d/60, pixels %d, presence %.2f\n", i / 60, used, m.masked, m.presence); used = 0; } (void)last; i++; }
        printf("%d frames, %.3f ms each, worst %.3f ms\n", i, ms / i, worst); if (o) fclose(o); fclose(r);
    }
    puts(bad ? "FAILED" : "all ok"); return bad != 0;
}
