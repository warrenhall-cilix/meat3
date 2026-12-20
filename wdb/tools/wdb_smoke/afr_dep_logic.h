// Pure expectations for the AFR dependency scenarios (sc_afr_dep.cpp): no Vulkan, unit-tested natively. Every value the
// scenarios print as "AFR_EXPECT" is computed here as a function of the frame number k (counted from 0, one present per frame).
#pragma once

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include "smoke_logic.h"

namespace smoke {

// ---- afr_dep_accum / afr_dep_accum_rp / afr_dep_pingpong: a running sum over frames ---------------------------------------------------
//
// Each frame adds a fixed step to the previous frame's image, so the image after frame k depends on every earlier frame. The
// sum restarts every kAccumPeriod frames (frame k with k % period == 0 does not read the previous contents) so it never
// saturates, however many frames run. Steps are per channel, stored byte values; alpha stays 255.
constexpr uint32_t kAccumPeriod = 32;
constexpr AfrRgb kAccumStepFull{3, 2, 5};    // added over the whole image
constexpr AfrRgb kAccumStepCentre{2, 4, 1};  // added again inside the centred quad
// Largest channel sum is 32 * (5 + 1) = 192 < 255: nothing clamps.

inline bool afr_dep_accum_reset(uint32_t k) { return k % kAccumPeriod == 0; }
inline uint32_t afr_dep_accum_count(uint32_t k) { return k % kAccumPeriod + 1; }

inline AfrRgb afr_dep_accum_px0(uint32_t k) {
    const uint32_t n = afr_dep_accum_count(k);
    return {static_cast<uint8_t>(n * kAccumStepFull.r), static_cast<uint8_t>(n * kAccumStepFull.g), static_cast<uint8_t>(n * kAccumStepFull.b)};
}
inline AfrRgb afr_dep_accum_pxc(uint32_t k) {
    const uint32_t n = afr_dep_accum_count(k);
    return {static_cast<uint8_t>(n * (kAccumStepFull.r + kAccumStepCentre.r)), static_cast<uint8_t>(n * (kAccumStepFull.g + kAccumStepCentre.g)),
            static_cast<uint8_t>(n * (kAccumStepFull.b + kAccumStepCentre.b))};
}

// The centred quad of the accumulation scenarios, the same rectangle as afr_draw's: [W/4, 3W/4) x [H/4, 3H/4).
inline Rect afr_centre_quad(uint32_t w, uint32_t h) {
    return {static_cast<int>(w / 4), static_cast<int>(h / 4), static_cast<int>(3 * w / 4), static_cast<int>(3 * h / 4)};
}

// ---- afr_dep_mixed: a texture whose contents change every frame -----------------------------------------------------------------

// The texture is 7 x 7 and tiles the target. Prime on purpose: with 4 the centre texel (w/2, h/2) lands on texel (0,0) for the usual
// extents, and with 3 or 5 it does for 1920x1080, so px0 / pxc would check one texel twice (tests/test_afr_dep_logic.cpp).
constexpr uint32_t kMixedTex = 7;

// Texel (i, j) of the texture uploaded in frame k.
inline AfrRgb afr_dep_mixed_texel(uint32_t k, uint32_t i, uint32_t j) { return afr_clear_rgb(k + i + kMixedTex * j); }
// The pixel (x, y) of the frame's image: the texture repeated from the target's origin.
inline AfrRgb afr_dep_mixed_px(uint32_t k, uint32_t x, uint32_t y) { return afr_dep_mixed_texel(k, x % kMixedTex, y % kMixedTex); }

// ---- afr_dep_occlusion ------------------------------------------------------------------------------------------------------------

// Samples that pass for the centred quad on a w x h target: the quad's pixel count (its edges are on pixel boundaries).
inline uint64_t afr_dep_occlusion_samples(uint32_t w, uint32_t h) {
    const Rect r = afr_centre_quad(w, h);
    return static_cast<uint64_t>(r.x1 - r.x0) * static_cast<uint64_t>(r.y1 - r.y0);
}

// A query result is right when it equals the pixel count (precise queries), or, for an imprecise one, when it is non-zero
// exactly when the draw covered pixels (the specification allows any non-zero value then).
inline bool afr_dep_occlusion_ok(uint64_t got, uint64_t expected, bool precise) { return precise ? got == expected : (got != 0) == (expected != 0); }

// ---- afr_dep_timestamps -----------------------------------------------------------------------------------------------------------

// What the specification guarantees for the stamps of consecutive frames of one queue, in recording order: for each frame a
// TOP_OF_PIPE stamp at the start of the command buffer (its first scope is empty: nothing is promised about its value) and a
// BOTTOM_OF_PIPE stamp at the end (first scope ALL_COMMANDS: never below an earlier stamp of this queue, the previous frame's
// included). Returns the index (into the flat 2 * frames list) of the first end stamp that is below an earlier stamp, or -1.
inline int afr_dep_timestamps_violation(const std::vector<uint64_t>& start_end_pairs, uint32_t valid_bits) {
    std::vector<bool> waits(start_end_pairs.size(), false);
    for (size_t i = 1; i < waits.size(); i += 2) waits[i] = true;
    return timestamps_order_violation(start_end_pairs, waits, valid_bits);
}

// ---- Self-check tally -----------------------------------------------------------------------------------------------------

// Counts the frames whose read-back check failed, so a run can report "bad=<n> first_bad=<k>" for the baseline table instead
// of stopping at the first one.
class FrameTally {
public:
    void record(uint32_t frame, bool ok) {
        ++frames_;
        if (ok) return;
        if (bad_ == 0) first_bad_ = static_cast<int64_t>(frame);
        ++bad_;
    }
    uint32_t frames() const { return frames_; }
    uint32_t bad() const { return bad_; }
    int64_t first_bad() const { return bad_ ? first_bad_ : -1; }
    std::string line(const std::string& scenario) const {
        return "AFR_SELFCHECK scenario=" + scenario + " frames=" + std::to_string(frames_) + " bad=" + std::to_string(bad_) +
               " first_bad=" + std::to_string(first_bad());
    }

private:
    uint32_t frames_ = 0, bad_ = 0;
    int64_t first_bad_ = -1;
};

}  // namespace smoke
