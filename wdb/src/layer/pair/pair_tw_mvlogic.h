// Motion-vector tap, the layer's pure logic (no Vulkan, no I/O; unit-tested in tests/unit/test_tw_mv.cpp). The hooks that use it are in
// pair_tw_mv.cpp; the contract with the game's shim is pair_tw_mvtap.h.
#pragma once

#include <cmath>
#include <cstdint>
#include <cstring>

#include "layer/pair/pair_tw_mvtap.h"

namespace wdb::pair::tw {

// VkFormat values, spelled out so this header needs no Vulkan (pair_tw_mv.cpp static_asserts them against the real enum).
constexpr uint32_t kFmtR16G16Sfloat = 83;
constexpr uint32_t kFmtR16G16B16A16Sfloat = 97;
constexpr uint32_t kFmtR32Sfloat = 100;
constexpr uint32_t kFmtD32Sfloat = 126;
constexpr uint32_t kFmtD32SfloatS8Uint = 130;
// VkImageAspectFlagBits
constexpr uint32_t kAspectColor = 1, kAspectDepth = 2;

constexpr uint32_t kMvRing = 4;           // motion buffers (and depth buffers) in a set
constexpr uint32_t kMaxRenderDim = 16384;  // a marker claiming more is garbage
constexpr uint32_t kMaxRetiredSets = 8;    // reallocations kept alive (see pair_tw_mv.cpp "Lifetime")

// Bytes per pixel of the motion image we accept, 0 = refuse.
inline uint32_t motion_bpp(uint32_t vk_format) {
    if (vk_format == kFmtR16G16Sfloat) return 4;
    if (vk_format == kFmtR16G16B16A16Sfloat) return 8;
    return 0;
}
// Bytes per pixel the depth copy writes (DEPTH aspect of either format is a 32-bit float), 0 = refuse.
inline uint32_t depth_bpp(uint32_t vk_format) { return vk_format == kFmtD32Sfloat || vk_format == kFmtD32SfloatS8Uint ? 4 : 0; }

inline bool is_marker(const void* data, uint64_t size) {
    return data && size == sizeof(WdbMvTapMarker) && std::memcmp(data, WDB_MVTAP_MAGIC, 8) == 0;
}

// Sanity of the numbers a marker claims (not of the images: see region_fits). A bad marker is dropped, never trusted.
inline bool marker_ok(const WdbMvTapMarker& m) {
    const auto dim = [](uint32_t v) { return v >= 1 && v <= kMaxRenderDim; };
    const auto scale = [](float v) { return std::isfinite(v) && std::fabs(v) > 1e-9f && std::fabs(v) < 1e6f; };
    if (!dim(m.render_w) || !dim(m.render_h) || !dim(m.out_w) || !dim(m.out_h)) return false;
    if (!scale(m.mv_scale_x) || !scale(m.mv_scale_y)) return false;
    if (!std::isfinite(m.jitter_x) || !std::isfinite(m.jitter_y)) return false;
    return true;
}

// Does the subrect [x, x+w) x [y, y+h) lie inside an image of ew x eh? (64-bit: a hostile base cannot wrap.)
inline bool region_fits(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t ew, uint32_t eh) {
    return w >= 1 && h >= 1 && static_cast<uint64_t>(x) + w <= ew && static_cast<uint64_t>(y) + h <= eh;
}

inline uint64_t tight_bytes(uint32_t w, uint32_t h, uint32_t bpp) { return static_cast<uint64_t>(w) * h * bpp; }

// ---- the probe sequence on one command buffer ----
// After a marker (vkCmdUpdateBuffer, 64 bytes, magic) the next vkCmdCopyImageToBuffer into the tap buffer is the motion probe, the one
// after is the depth probe.
struct Pending {
    uint8_t phase = 0;  // 0 none, 1 expecting the motion probe, 2 expecting the depth probe, 3 both seen (the tap is complete)
    uint64_t tap_buf = 0;  // the VkBuffer the marker was written to: the probes copy into it
    uint32_t set_id = 0, slot = 0;  // chosen at the motion probe
    uint32_t mv_bpp = 0;
    WdbMvTapMarker marker{};
};

struct ProbeRegion {
    uint32_t aspect = 0;  // VkImageAspectFlags of imageSubresource
    uint32_t ex = 0, ey = 0, ez = 0;  // imageExtent
};

enum class Probe {
    Ignore,  // not for us (a copy into another buffer, or no tap pending): forward only
    Motion,  // this call is the motion probe
    Depth,   // this call is the depth probe
    Drop,    // it was meant to be a probe but is malformed: forget the pending tap
};

// What a vkCmdCopyImageToBuffer(dstBuffer, regionCount, regions[0]) means for a command buffer in state `p`.
inline Probe classify(const Pending& p, uint64_t dst_buffer, uint32_t region_count, const ProbeRegion& r) {
    if (p.phase != 1 && p.phase != 2) return Probe::Ignore;
    if (dst_buffer != p.tap_buf) return Probe::Ignore;  // the game's own copies between the markers do not matter
    if (region_count != 1 || r.ex != 1 || r.ey != 1 || r.ez != 1) return Probe::Drop;
    if (p.phase == 1) return r.aspect == kAspectColor ? Probe::Motion : Probe::Drop;
    return r.aspect == kAspectDepth ? Probe::Depth : Probe::Drop;
}

// ---- which tap belongs to a present ----
// A game records frame N+1 while frame N still waits to be submitted, so "the latest recorded" can be a frame too new (N gets N+1's
// motion and N+1 gets none: 15 % of the frames in The Witcher 3 on a busy card, 2026-12-19). What counts is the order of the SUBMITS,
// which is the order of the presents: a tap waits with its command buffer until that is submitted; the next present then takes it.
struct Tap {
    uint32_t set_id = 0, slot = 0;
    WdbMvTapMarker marker{};
};

struct TapQueue {
    static constexpr uint32_t kMaxRecorded = 16;  // complete taps whose command buffer was neither submitted, reset nor freed
    struct Rec {
        uint64_t cb = 0;
        Tap tap;
    };
    Rec rec[kMaxRecorded];
    uint32_t n = 0;
    bool has_submitted = false;
    Tap submitted;

    bool any() const { return n != 0 || has_submitted; }
    void drop(uint32_t i) {
        for (; i + 1 < n; ++i) rec[i] = rec[i + 1];
        --n;
    }
    // The command buffer holds a complete tap now (its last one, if it had one).
    void record(uint64_t cb, uint32_t set, uint32_t slot, const WdbMvTapMarker& m) {
        forget_cb(cb);
        if (n == kMaxRecorded) drop(0);  // the oldest: never submitted
        rec[n].cb = cb;
        rec[n].tap = Tap{set, slot, m};
        ++n;
    }
    // Begun again, reset or freed. A tap that was submitted already stays: its copy has run or will run.
    void forget_cb(uint64_t cb) {
        for (uint32_t i = 0; i < n; ++i)
            if (rec[i].cb == cb) return drop(i);
    }
    // The command buffer goes to a queue, in submission order; a later tap replaces one that no present took.
    void submit_cb(uint64_t cb) {
        for (uint32_t i = 0; i < n; ++i)
            if (rec[i].cb == cb) {
                submitted = rec[i].tap;
                has_submitted = true;
                return drop(i);
            }
    }
    // The tap for this present, if it belongs to the live buffer set; consumes it either way.
    bool take(uint32_t live_set_id, Tap& out) {
        const bool ok = has_submitted && submitted.set_id == live_set_id;
        if (ok) out = submitted;
        has_submitted = false;
        return ok;
    }
};

// Slot choice: the ring advances once per tap.
inline uint32_t next_slot(uint32_t& counter) { return counter++ % kMvRing; }

// How many sets may be kept before the layer gives up on motion (a game that resizes its render target every frame).
inline bool may_retire(uint32_t retired_now) { return retired_now < kMaxRetiredSets; }

}  // namespace wdb::pair::tw
