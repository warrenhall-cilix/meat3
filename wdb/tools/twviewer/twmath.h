// Timewarp maths (header-only, unit-tested in tests/unit/test_tw.cpp). Row-major 3x3, column vectors: p' = H p.
// Pinhole camera, horizontal FOV `fov_h`, image of w x h pixels: K = [f 0 w/2; 0 f h/2; 0 0 1], f = (w/2) / tan(fov_h/2).
// A view rotation of (dyaw, dpitch) moves the picture by H = K R K^-1, R = Rx(dpitch) Ry(dyaw) (yaw about +y, pitch about +x,
// camera looking down +z, +y down: positive dyaw turns right, positive dpitch looks down; R maps the new forward ray into the old frame).
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace wdb::tw {

struct M3 {
    double m[9];
};

inline M3 mul(const M3& a, const M3& b) {
    M3 r{};
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j)
            for (int k = 0; k < 3; ++k) r.m[i * 3 + j] += a.m[i * 3 + k] * b.m[k * 3 + j];
    return r;
}

inline double focal(double w, double fov_h) { return (w * 0.5) / std::tan(fov_h * 0.5); }

inline M3 k_matrix(double w, double h, double fov_h) {
    const double f = focal(w, fov_h);
    return {{f, 0, w * 0.5, 0, f, h * 0.5, 0, 0, 1}};
}

inline M3 k_inverse(double w, double h, double fov_h) {
    const double f = focal(w, fov_h);
    return {{1 / f, 0, -(w * 0.5) / f, 0, 1 / f, -(h * 0.5) / f, 0, 0, 1}};
}

inline M3 rotation(double dyaw, double dpitch) {
    const double cy = std::cos(dyaw), sy = std::sin(dyaw), cp = std::cos(dpitch), sp = std::sin(dpitch);
    const M3 ry{{cy, 0, sy, 0, 1, 0, -sy, 0, cy}};
    const M3 rx{{1, 0, 0, 0, cp, sp, 0, -sp, cp}};
    return mul(rx, ry);
}

// Maps a pixel of the OUTPUT (the warped picture) to the pixel of the SOURCE frame it shows: the new view's forward ray, expressed in
// the old camera's frame, is R times the old one, so H = K R K^-1. Turned right by dyaw, the output centre samples right of the
// source centre (the content slides left).
inline M3 homography(double w, double h, double fov_h, double dyaw, double dpitch) {
    return mul(k_matrix(w, h, fov_h), mul(rotation(dyaw, dpitch), k_inverse(w, h, fov_h)));
}

inline void apply(const M3& H, double x, double y, double& ox, double& oy) {
    const double px = H.m[0] * x + H.m[1] * y + H.m[2], py = H.m[3] * x + H.m[4] * y + H.m[5], pw = H.m[6] * x + H.m[7] * y + H.m[8];
    ox = px / pw;
    oy = py / pw;
}

// ---- frame generation (--fg) ----

// 3x3 median of a block vector field (bw x bh, one int per block per component), per component, edges clamped. Reference for
// fg_median.comp.
inline int median9(int v[9]) {
    std::sort(v, v + 9);
    return v[4];
}
inline void median3x3(const int* vx, const int* vy, int bw, int bh, int* ox, int* oy) {
    for (int y = 0; y < bh; ++y)
        for (int x = 0; x < bw; ++x) {
            int a[9], b[9], n = 0;
            for (int j = -1; j <= 1; ++j)
                for (int i = -1; i <= 1; ++i) {
                    const int qx = std::clamp(x + i, 0, bw - 1), qy = std::clamp(y + j, 0, bh - 1);
                    a[n] = vx[qy * bw + qx];
                    b[n++] = vy[qy * bw + qx];
                }
            ox[y * bw + x] = median9(a);
            oy[y * bw + x] = median9(b);
        }
}

// The source frame interval (ns): an EMA of the gaps between source frames. A gap outside [ema/2, 2*ema] (a stall, a dropped
// export) is clamped to that range first, so one outlier moves it by at most a factor (1 + alpha); the first sample starts it.
inline double ema_update(double ema, double sample, double alpha = 0.125) {
    if (ema <= 0) return sample;
    sample = std::clamp(sample, ema * 0.5, ema * 2.0);
    return ema + alpha * (sample - ema);
}

// What a vblank shows when the display runs one source frame behind: from a new source frame's arrival the real previous frame for
// half an interval, then the generated midpoint until the next arrival. Without an interval yet: the real frame.
enum class FgShow { Real, Gen };
inline FgShow fg_show(uint64_t now_ns, uint64_t arrival_ns, double ema_ns) {
    if (ema_ns <= 0 || now_ns < arrival_ns) return FgShow::Real;
    return static_cast<double>(now_ns - arrival_ns) >= ema_ns * 0.5 ? FgShow::Gen : FgShow::Real;
}

// N-times generation: N-1 frames at t = k/N between prev (t = 0) and cur (t = 1), k = 1..N-1, shown at k/N of the source interval.
inline double fg_t(int k, int n) { return static_cast<double>(k) / n; }
// Which of the N slots of the interval a vblank falls in: 0 = the real previous frame, k = the generated frame at t = k/N. The last
// slot is held until the next source frame arrives. Without an interval yet (or n < 2): 0.
inline int fg_slot(uint64_t now_ns, uint64_t arrival_ns, double ema_ns, int n) {
    if (n < 2 || ema_ns <= 0 || now_ns < arrival_ns) return 0;
    const int k = static_cast<int>(static_cast<double>(now_ns - arrival_ns) / (ema_ns / n));
    return std::clamp(k, 0, n - 1);
}

// What the display shows, as a queue of timed entries (one entry per vblank at most). A new source frame (interval `seq`) pushes the
// real previous frame (due at once) and the N-1 generated frames (due at k*ema/N). So a generated frame is never skipped when the next
// source frame arrives early: the generated frames of the previous interval still waiting are kept, made due at once, and go out first
// (one per vblank), in content order. Entries of older intervals, and stale real frames, are dropped (their images are overwritten).
struct FgEntry {
    uint64_t due_ns = 0;
    int kind = 0;  // 0 real frame, 1 generated frame
    int id = 0;    // what to draw (the caller's image index)
    uint32_t seq = 0;
    uint64_t content_ns = 0;  // the game time the picture stands for (for the late warp): the real frame's present time, or between the two
};
struct FgQueue {
    static constexpr int kCap = 16;
    FgEntry e[kCap];
    int n = 0;
    void clear() { n = 0; }
    // prev_ns / cur_ns: the present times of the interval's two source frames (0, 0: not wanted)
    void push_interval(uint64_t now_ns, double ema_ns, int mult, uint32_t seq, int real_id, const int* gen_ids, uint64_t prev_ns = 0,
                       uint64_t cur_ns = 0) {
        int m = 0;
        for (int i = 0; i < n; ++i)
            if (e[i].kind == 1 && e[i].seq + 1 == seq) {
                e[i].due_ns = std::min(e[i].due_ns, now_ns);
                e[m++] = e[i];
            }
        n = m;
        e[n++] = FgEntry{now_ns, 0, real_id, seq, prev_ns};
        for (int k = 1; k < mult && n < kCap; ++k) {
            const double off = ema_ns > 0 ? ema_ns * fg_t(k, mult) : 0.0;
            const uint64_t content = cur_ns > prev_ns ? prev_ns + static_cast<uint64_t>(static_cast<double>(cur_ns - prev_ns) * fg_t(k, mult)) : prev_ns;
            e[n++] = FgEntry{now_ns + static_cast<uint64_t>(off), 1, gen_ids[k - 1], seq, content};
        }
        while (n > 2 * mult) {  // a stall: the oldest go
            for (int i = 1; i < n; ++i) e[i - 1] = e[i];
            --n;
        }
    }
    // The next entry whose time has come (at most one per call), removed from the queue.
    bool pop_due(uint64_t now_ns, FgEntry& out) {
        if (n == 0 || e[0].due_ns > now_ns) return false;
        out = e[0];
        for (int i = 1; i < n; ++i) e[i - 1] = e[i];
        --n;
        return true;
    }
};

// How many blk-sized blocks of a w x h picture start in its central quarter (the same test as fg_mv.comp's).
inline int mv_central_blocks(int w, int h, int blk) {
    int nx = 0, ny = 0;
    for (int x = 0; x < w; x += blk) nx += x * 8 >= w * 3 && x * 8 < w * 5;
    for (int y = 0; y < h; y += blk) ny += y * 8 >= h * 3 && y * 8 < h * 5;
    return nx * ny;
}

// The warp's calibration from the game itself. For each source frame: the mouse counts of the interval (cx, cy) and the mean movement
// of the picture's centre between the two frames (vx, vy, output pixels, previous -> current, from the game's motion vectors). While
// the player turns, v = k * c with k (pixels per count, negative for an ordinary mouse: turning right moves the picture left) fixed by
// the game's sensitivity and field of view. The warp's angle per count is then -k / focal.
// k is measured per SWEEP: counts and movement are summed for as long as the mouse keeps going one way, and a sweep of at least
// kSweep counts gives one ratio. (Ratios of single frames were biased: with few counts per frame only the frames in which counts
// bunched passed the threshold, and the game's one-frame lag put their movement in the next frame: 3.6 px/count on a slow turn
// against 5.0 on a fast one, 2026-12-14.) k is the median of the last sweeps, so a sweep in which something else moved the picture
// (walking, a cutscene) does not decide it.
// The same pairs tell when the mouse is NOT turning the camera (a menu, the inventory: counts but no movement), where a warp would
// drag the still picture around: `gated`.
struct WarpCal {
    static constexpr int kN = 31, kMin = 3;
    static constexpr double kSweep = 150;
    struct Axis {
        float r[kN]{};
        int n = 0, i = 0, idle = 0;
        double c = 0, v = 0;
        void finish() {
            if (std::fabs(c) >= kSweep) {
                r[i] = static_cast<float>(v / c);
                i = (i + 1) % kN;
                n = std::min(n + 1, kN);
            }
            c = v = 0;
            idle = 0;
        }
        void add(double dc, double dv) {
            if (std::fabs(dc) < 0.5) {  // the mouse rests: the game's lagging movement still belongs to the sweep
                if (c != 0) {
                    v += dv;
                    if (++idle >= 3) finish();
                }
                return;
            }
            if (c != 0 && (dc > 0) != (c > 0)) finish();
            c += dc;
            v += dv;
            idle = 0;
        }
        bool k(double& out) const {
            if (n < kMin) return false;
            float t[kN];
            std::copy(r, r + n, t);
            std::nth_element(t, t + n / 2, t + n);
            out = t[n / 2];
            return true;
        }
    };
    Axis x, y;
    int miss = 0, hit = 0;
    bool gated = false;
    bool kx(double& k) const { return x.k(k); }
    bool ky(double& k) const { return y.k(k); }
    void add(double cx, double cy, double vx, double vy) {
        // the gate first, with the calibration as it stands
        double k;
        if (kx(k)) {
            const double expect = std::fabs(k) * std::hypot(cx, cy), got = std::hypot(vx, vy);
            if (expect >= 4) {
                if (got < 0.25 * expect) {
                    ++miss;
                    hit = 0;
                } else if (got >= 0.5 * expect) {
                    ++hit;
                    miss = 0;
                }
                if (miss >= 4) gated = true;
                if (hit >= 2) gated = false;
            }
        }
        if (gated) return;  // a menu's sweeps (counts, no movement) are not turns
        x.add(cx, vx);
        y.add(cy, vy);
    }
    // Radians of turn per mouse count for the homography (twmath.h homography: positive yaw samples to the right, so the picture moves
    // left: v = -focal * angle). False until calibrated. The vertical axis falls back to the horizontal one.
    bool rad_per_count(double w, double fov_h, double& rad_x, double& rad_y) const {
        double k, k2;
        if (!kx(k)) return false;
        const double focal = (w / 2) / std::tan(fov_h / 2);
        rad_x = -k / focal;
        rad_y = ky(k2) ? -k2 / focal : rad_x;
        return true;
    }
};

// The multipliers F10 / M cycle through (--fg-mult takes anything from 2 to 32); from a value off the list, the next one up.
inline int fg_next_mult(int n) {
    static const int kList[] = {2, 3, 4, 8, 16, 25};
    for (int m : kList)
        if (m > n) return m;
    return kList[0];
}
// Up to this multiplier the generated frames of an interval are made when the source frame arrives (and queued); above it they are made
// per presented frame, at t = k/N from the elapsed time (fg_slot), so frames that could not be shown are never made.
constexpr int kFgPregenMax = 4;


// ---- the game's motion vectors (--mv, fg_mv.comp) ----
// The marker (pair_tw_mvtap.h) says: texel * mv_scale = render pixels, previous position = current position + motion, one vector per pixel
// of the CURRENT frame, in the render-sized subrect. fg_warp.comp wants the displacement prev -> cur in OUTPUT pixels, v = cur - prev
// = -(texel * mv_scale) * (out / render). `sign` (--mv-sign, +1 as the contract says) flips it if a first real run shows the opposite.
inline void mv_axis_factors(double scale_x, double scale_y, double sign, double render_w, double render_h, double out_w, double out_h, double& ax,
                            double& ay) {
    ax = -sign * scale_x * (out_w / render_w);
    ay = -sign * scale_y * (out_h / render_h);
}

// The render-texel range [r0, r1) that covers the output pixel range [x0, x1) of an output `out` pixels wide (render `render` wide), plus
// `margin` texels each side, clamped. Integer arithmetic only so the shader (fg_mv.comp) and this agree exactly.
inline void mv_footprint(int x0, int x1, int render, int out, int margin, int& r0, int& r1) {
    r0 = std::clamp(x0 * render / out - margin, 0, render - 1);
    r1 = std::clamp((x1 * render + out - 1) / out + margin, r0 + 1, render);
}

// The sort key fg_mv.comp takes the max of: squared length in output pixels (x16, 20 bits) over the sample index (12 bits). The largest
// vector wins; a tie goes to the later sample.
inline uint32_t mv_key(float mag2, uint32_t idx) {
    const float q = std::min(mag2 * 16.0f, 1048575.0f);
    return (static_cast<uint32_t>(q) << 12) | (idx & 4095u);
}
// Reference of the block reduction: the index of the largest-magnitude vector among n samples (NaN / infinite samples count as zero).
inline uint32_t mv_pick_max(const float* vx, const float* vy, uint32_t n) {
    uint32_t best = 0, idx = 0;
    for (uint32_t i = 0; i < n; ++i) {
        float x = vx[i], y = vy[i];
        if (!std::isfinite(x) || !std::isfinite(y)) x = y = 0;
        const uint32_t k = mv_key(x * x + y * y, i);
        if (k >= best) {
            best = k;
            idx = i;
        }
    }
    return idx;
}
// The integer pixel vector stored in the per-pixel field (clamped to +-511 like the shader).
inline int mv_to_px(float v) { return static_cast<int>(std::floor(std::clamp(v, -511.0f, 511.0f) + 0.5f)); }

// What to do with one new source frame's motion.
enum class MvMode { Off, On, Auto };  // --mv
// Me: the image-based motion estimation of --fg me (v1 behaviour). Hold: no generation, the real frames are shown. Use: the game's motion.
enum class MvUse { Me, Hold, Use };
struct MvDecision {
    MvUse use;
    const char* why;
};
// usable: the motion buffers were imported and this frame's slot / render size match them. has_mv: the frame came with a tap.
// prev_had / prev_frame: the previous SOURCE frame's tap (any frame, used or not). Rules, in order:
//  - off, or nothing importable: ME (as before the feature existed).
//  - no motion with this frame: ME in auto (ME is what v1 did; a missing tap is not a scene cut), Hold in on (so the gaps are visible).
//  - RESET (DLSS history invalid, a camera cut): Hold in both modes. The generated midpoint of two unrelated scenes is a ghost whatever
//    makes it, ME included, and the real frames are the honest picture.
//  - marker frame number not exactly previous + 1 (or the previous source frame had no tap): the vectors are relative to a frame that is
//    not the one the viewer holds as "previous": ME in auto, Hold in on.
inline MvDecision mv_decide(MvMode mode, bool usable, bool has_mv, uint32_t flags, bool prev_had, uint32_t prev_frame, uint32_t frame) {
    if (mode == MvMode::Off || !usable) return {MvUse::Me, "off"};
    const MvUse miss = mode == MvMode::On ? MvUse::Hold : MvUse::Me;
    if (!has_mv) return {miss, "no motion"};
    if (flags & 1u) return {MvUse::Hold, "reset"};
    if (!prev_had || frame != prev_frame + 1u) return {miss, "frame gap"};
    return {MvUse::Use, "ok"};
}

// Mean |v| in output pixels from the shader's counters: sum of length * 16 (fixed point) over `count` blocks.
inline double mv_mean_px(uint64_t sum_q, uint64_t count) { return count ? static_cast<double>(sum_q) / 16.0 / static_cast<double>(count) : 0.0; }

}  // namespace wdb::tw
