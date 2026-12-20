// Pure expectations and layout for afr_gamelike (sc_afr_gamelike.cpp): no Vulkan, unit-tested natively
// (tests/test_gamelike_logic.cpp). The image of frame k is computable from k alone:
//   G-buffer   cleared to L0(k), the centred quad drawn in Lc(k), then n small tiles that never touch texel (0,0) nor the
//              centre texel (w/2, h/2);
//   lighting   lit = G-buffer, texel for texel (the passes cost time, not value);
//   temporal   hist[k % 2] = (k % kGlPeriod == 0 ? 0 : hist[(k + 1) % 2]) + kGlStep: reads LAST frame's history target;
//   post       swapchain = lit + hist[k % 2] (history on) or lit (history off).
// So px0 = L0(k) + H(k), pxc = Lc(k) + H(k) with H(k) = (k % kGlPeriod + 1) * kGlStep. A device that did not see the previous
// frame's history (alternate-frame rendering without dependency synchronisation) shows a wrong H, deterministically.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

#include "smoke_logic.h"

namespace smoke {

constexpr uint32_t kGlPeriod = 32;
constexpr AfrRgb kGlStep{3, 2, 5};  // largest history byte: 32 * 5 = 160; plus a quarter colour (<= 63): 223, never clamps

// The lit colours are a quarter of afr_draw's, so lit + history stays below 256.
inline AfrRgb gl_quarter(const AfrRgb& c) { return {static_cast<uint8_t>(c.r >> 2), static_cast<uint8_t>(c.g >> 2), static_cast<uint8_t>(c.b >> 2)}; }
inline AfrRgb gl_lit_px0(uint32_t k) { return gl_quarter(afr_clear_rgb(k)); }
inline AfrRgb gl_lit_pxc(uint32_t k) { return gl_quarter(afr_quad_rgb(k)); }

inline bool gl_hist_reset(uint32_t k) { return k % kGlPeriod == 0; }
inline AfrRgb gl_hist(uint32_t k) {
    const uint32_t n = k % kGlPeriod + 1;
    return {static_cast<uint8_t>(n * kGlStep.r), static_cast<uint8_t>(n * kGlStep.g), static_cast<uint8_t>(n * kGlStep.b)};
}
inline AfrRgb gl_add(const AfrRgb& a, const AfrRgb& b) {
    return {static_cast<uint8_t>(a.r + b.r), static_cast<uint8_t>(a.g + b.g), static_cast<uint8_t>(a.b + b.b)};
}
inline AfrRgb gl_px0(uint32_t k, bool history) { return history ? gl_add(gl_lit_px0(k), gl_hist(k)) : gl_lit_px0(k); }
inline AfrRgb gl_pxc(uint32_t k, bool history) { return history ? gl_add(gl_lit_pxc(k), gl_hist(k)) : gl_lit_pxc(k); }

// --gl-history single (ruling 66): one history image H, updated in place every frame: H = (reset ? 0 : H) + step, the reset over
// two frames (k % kGlPeriod < 2) so that under alternate frames both devices restart it. Synchronised: n = max(k % kGlPeriod, 1)
// steps. Each device reading the history it wrote itself two frames earlier (WDB_AFR_HISTORY=own, any two-device alternation):
// n = k % kGlPeriod / 2 + 1 steps, from the first reset after the history became own.
inline bool gl_hist_reset_single(uint32_t k) { return k % kGlPeriod < 2; }
inline AfrRgb gl_steps(uint32_t n) {
    return {static_cast<uint8_t>(n * kGlStep.r), static_cast<uint8_t>(n * kGlStep.g), static_cast<uint8_t>(n * kGlStep.b)};
}
inline AfrRgb gl_hist_single(uint32_t k) { return gl_steps(std::max<uint32_t>(k % kGlPeriod, 1)); }
inline AfrRgb gl_hist_own(uint32_t k) { return gl_steps(k % kGlPeriod / 2 + 1); }
// --gl-static on: the image rendered in frame 0 adds this to every texel of the lighting.
constexpr AfrRgb kGlStatic{4, 8, 12};
// --gl-mips on (ruling 65): two images of kGlMips levels, every level cleared each frame (after the frame read them); the next frame
// adds the base level of the first to texel (0,0) and the last level of the second to the centre texel. Values written in frame k;
// frame 0 reads the setup's values (1, 1, 1). The other levels hold values nothing reads.
constexpr uint32_t kGlMips = 4;
inline AfrRgb gl_mip_a(uint32_t k) { return {static_cast<uint8_t>(k % 8 + 1), static_cast<uint8_t>(2 * (k % 8) + 1), 3}; }
inline AfrRgb gl_mip_b(uint32_t k) { return {5, static_cast<uint8_t>(k % 8 + 1), static_cast<uint8_t>(2 * (k % 8) + 2)}; }
inline AfrRgb gl_mip_other(uint32_t k, uint32_t level, bool b) {
    return {static_cast<uint8_t>(b ? 70 : 40 + level), static_cast<uint8_t>(50 + k % 16), static_cast<uint8_t>(b ? 10 + level : 60)};
}
inline AfrRgb gl_mip_read(uint32_t k, bool centre) { return k == 0 ? AfrRgb{1, 1, 1} : centre ? gl_mip_b(k - 1) : gl_mip_a(k - 1); }
// --gl-history pairs (ruling 68.10): the ping-pong history of --gl-history on (hist[k % 2] from hist[(k + 1) % 2]), restarted over
// two frames (k % kGlPeriod < 2) as single's, so that under alternate frames each device restarts its own accumulation.
// Synchronised: H = (reset ? 0 : H(k - 1)) + step = max(k % kGlPeriod, 1) steps (gl_hist_single). With own pairs
// (WDB_AFR_HISTORY=own_pairs: each device copies the half it wrote into the other half on its own card, so its next frame reads
// its own two-frames-old history): H = (reset ? 0 : H(k - 2)) + step = k % kGlPeriod / 2 + 1 steps (gl_hist_own), from the first
// reset after the pair qualified. Two interleaved accumulations: the picture --gl-expect own checks.
enum class GlHist : uint8_t { Off, On, Single, Pairs };
inline bool gl_hist_reset_mode(GlHist h, uint32_t k) { return h == GlHist::On ? gl_hist_reset(k) : gl_hist_reset_single(k); }
// --gl-tex on (pair mode, DESIGN-REVIEW.md PMR-9): the lighting adds the streamed texture, texel for texel, so the checked texels show
// the last upload. An upload happens in frame k when k % every == 0 and fills every byte with gl_tex_value of that frame; frame k reads
// the upload of frame gl_tex_frame(k). With every = 2 under pattern ab the uploads are all in card A's frames: card B's frames show the
// value only if the transfer twin replayed the upload on card B (on one card, or the mock, always right).
inline uint32_t gl_tex_frame(uint32_t k, uint32_t every) { return every ? k - k % every : 0; }
inline uint8_t gl_tex_value(uint32_t upload_frame, uint32_t every) {
    return static_cast<uint8_t>(4 + 4 * ((every ? upload_frame / every : 0) % 7));  // 4..28: lit (<= 63) + history (<= 160) + 28 < 256
}
inline AfrRgb gl_tex_read(uint32_t k, uint32_t every) {
    const uint8_t v = gl_tex_value(gl_tex_frame(k, every), every);
    return {v, v, v};
}
// The expected texels of frame k for every mode. own: the history as each device keeps it (AFR_EXPECT_OWN; single and pairs).
// tex_every: --gl-tex on with that --gl-upload-every (0: off).
inline AfrRgb gl_expect(uint32_t k, bool centre, GlHist h, bool stat, bool own = false, bool mips = false, uint32_t tex_every = 0) {
    AfrRgb v = centre ? gl_lit_pxc(k) : gl_lit_px0(k);
    if (stat) v = gl_add(v, kGlStatic);
    if (mips) v = gl_add(v, gl_mip_read(k, centre));
    if (tex_every) v = gl_add(v, gl_tex_read(k, tex_every));
    if (h == GlHist::On) v = gl_add(v, gl_hist(k));
    if (h == GlHist::Single || h == GlHist::Pairs) v = gl_add(v, own ? gl_hist_own(k) : gl_hist_single(k));
    return v;
}

// --gl-expect own (ruling 68.10): the application's self-check judges every frame against the picture of two interleaved
// accumulations. The frames before the history becomes own equal the synchronised picture; from the first frame that does not
// (the history went own somewhere before it, at a time the application cannot know) until the next restart of the
// accumulation, each channel lies between the own and the synchronised value; from that restart on every frame equals the own
// picture exactly. A same-card copy that did not run (a stale history on one card) or a copy from the other card after the
// history went own breaks the last rule. Texel words as afr_texel_word gives them (byte 3 not compared).
struct GlOwnJudge {
    int64_t first_dev = -1;  // the first frame that differed from the synchronised picture
    int64_t own_from = -1;   // the first frame judged against the own picture alone (the restart after first_dev)
    uint32_t sync_n = 0, between_n = 0, own_n = 0, bad = 0;
    int64_t first_bad = -1;
    uint32_t bad_list[8] = {};  // the first eight wrong frames (AFR_SELFCHECK_OWN bad_frames=)
    static bool between_word(uint32_t g, uint32_t lo, uint32_t hi) {
        for (int i = 0; i < 3; ++i) {
            const uint32_t gv = (g >> (8 * i)) & 255u, a = (lo >> (8 * i)) & 255u, b = (hi >> (8 * i)) & 255u;
            if (gv < std::min(a, b) || gv > std::max(a, b)) return false;
        }
        return true;
    }
    static bool eq3(uint32_t a, uint32_t b) { return (a & 0xFFFFFFu) == (b & 0xFFFFFFu); }
    // Frame k (in order) read back as g0 / gc; s0 / sc the synchronised picture, o0 / oc the own one. True: the frame is right.
    bool judge(uint32_t k, uint32_t g0, uint32_t gc, uint32_t s0, uint32_t sc, uint32_t o0, uint32_t oc) {
        bool ok;
        if (first_dev < 0 && eq3(g0, s0) && eq3(gc, sc)) {
            ++sync_n;
            return true;
        }
        if (first_dev < 0) {
            first_dev = k;
            own_from = (k / kGlPeriod + 1) * kGlPeriod;
        }
        if (static_cast<int64_t>(k) < own_from) {
            ++between_n;
            ok = between_word(g0, o0, s0) && between_word(gc, oc, sc);
        } else {
            ++own_n;
            ok = eq3(g0, o0) && eq3(gc, oc);
        }
        if (!ok) {
            if (bad < 8) bad_list[bad] = k;
            ++bad;
            if (first_bad < 0) first_bad = k;
        }
        return ok;
    }
};

// ---- The small draws: a grid of cells, each tile its cell inset by one pixel ----------------------------------------------

struct GlGrid {
    uint32_t cols = 1, rows = 1, cw = 0, ch = 0;
    uint32_t draws = 0;  // tiles that fit (<= the number asked for)
};

// A grid of at least n + 2 cells (two cells are skipped: the ones holding texel (0,0) and the centre texel), cells of at least
// 3 x 3 pixels; fewer tiles when the target is too small for n.
inline GlGrid gl_grid(uint32_t n, uint32_t w, uint32_t h) {
    GlGrid g;
    const uint32_t want = n + 2;
    const double aspect = h ? static_cast<double>(w) / h : 1.0;
    g.cols = std::max<uint32_t>(1, static_cast<uint32_t>(std::ceil(std::sqrt(want * aspect))));
    g.cols = std::min(g.cols, std::max<uint32_t>(1, w / 3));
    g.rows = std::max<uint32_t>(1, (want + g.cols - 1) / g.cols);
    g.rows = std::min(g.rows, std::max<uint32_t>(1, h / 3));
    g.cw = w / g.cols;
    g.ch = h / g.rows;
    const uint32_t cells = g.cols * g.rows;
    g.draws = std::min(n, cells >= 2 ? cells - 2 : 0);
    return g;
}

// Tile i (0 <= i < g.draws) in pixels: cells in row-major order, the two reserved cells skipped.
inline Rect gl_tile(const GlGrid& g, uint32_t i, uint32_t w, uint32_t h) {
    const uint32_t c0 = 0;
    const uint32_t cc = std::min((h / 2) / g.ch, g.rows - 1) * g.cols + std::min((w / 2) / g.cw, g.cols - 1);
    uint32_t cell = i;
    // skip the reserved cells (c0 < cc always: the centre cell is never cell 0 for w, h >= 6)
    if (cell >= c0) ++cell;
    if (cell >= cc) ++cell;
    const uint32_t x = (cell % g.cols) * g.cw, y = (cell / g.cols) * g.ch;
    return {static_cast<int>(x + 1), static_cast<int>(y + 1), static_cast<int>(x + g.cw - 1), static_cast<int>(y + g.ch - 1)};
}

inline bool gl_rect_has(const Rect& r, uint32_t x, uint32_t y) {
    return static_cast<int>(x) >= r.x0 && static_cast<int>(x) < r.x1 && static_cast<int>(y) >= r.y0 && static_cast<int>(y) < r.y1;
}

// A pseudo-random tile colour (it never reaches px0 / pxc, so any value works; it changes per frame like a game's).
inline uint32_t gl_tile_seed(uint32_t k, uint32_t i) {
    uint32_t x = k * 0x9E3779B1u ^ (i * 0x85EBCA77u + 0x165667B1u);
    x ^= x >> 15;
    x *= 0x2C1B3C6Du;
    x ^= x >> 12;
    return x;
}

// ---- Frame-time statistics ---------------------------------------------------------------------------------------------

// The p-th percentile (nearest rank, p in 0..100) of `v` (copied: the caller keeps its order).
inline uint64_t gl_pct(std::vector<uint64_t> v, uint32_t p) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    const size_t r = (v.size() * p + 99) / 100;
    return v[r ? r - 1 : 0];
}

// The next fragment-loop iteration count for --gl-gpu-ms: scales `iters` by target / measured GPU time, at most x2 / x0.5 per
// step, within [0, 1e6]. Unchanged when nothing was measured.
inline uint32_t gl_next_iters(uint32_t iters, double measured_ms, double target_ms) {
    if (target_ms <= 0.0 || measured_ms <= 0.0) return iters;
    double f = target_ms / measured_ms;
    f = std::min(2.0, std::max(0.5, f));
    double n = std::max(16.0, static_cast<double>(iters)) * f;
    n = std::min(1e6, std::max(0.0, n));
    return static_cast<uint32_t>(n);
}

}  // namespace smoke
