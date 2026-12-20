// Async timewarp prototype (WDB_TW_EXPORT=1): what the layer's exporter (pair_tw_export.cpp) and the viewer (tools/twviewer) share.
// Header-only, no Vulkan: a unix socket ($XDG_RUNTIME_DIR/wdb-tw.sock) carries one TwConfig plus the buffers' dma-buf fds (SCM_RIGHTS)
// each time the layer (re)allocates them; a shm segment (/dev/shm/wdb-tw) carries the latest frame through a seqlock.
// Version 2 ("WTW2", WDB_TW_MV=1): the config also describes the game's motion-vector and depth buffers (plain VkBuffers, tightly packed),
// their fds follow the colour fds in the same SCM_RIGHTS message (colour, then motion, then depth), and the shm record carries the
// slot of the newest motion/depth pair plus the marker fields of pair_tw_mvtap.h, under the same seqlock as the colour frame.
#pragma once

#include <atomic>
#include <cstdint>

namespace wdb::tw {

constexpr uint32_t kMagic = 0x32575457u;  // "WTW2" (v1 was 0x31575457 "WTW1": an old peer is refused at the first message)
constexpr uint32_t kMaxBufs = 4;    // colour buffers
constexpr uint32_t kMaxMv = 4;      // motion buffers, and as many depth buffers
constexpr uint32_t kMaxFds = kMaxBufs + 2 * kMaxMv;  // fds in one message: size the receiver's cmsg buffer with this
constexpr uint32_t kNoSlot = UINT32_MAX;  // TwShm::mv_slot: no motion for this frame
constexpr const char* kShmPath = "/dev/shm/wdb-tw";
constexpr const char* kSockName = "wdb-tw.sock";  // under $XDG_RUNTIME_DIR

// The socket message: this struct, with nbuf fds (one per buffer) as SCM_RIGHTS ancillary data.
struct TwConfig {
    uint32_t magic;
    uint32_t gen;     // allocation generation (also in TwShm::gen)
    uint32_t nbuf;
    uint32_t width, height;
    uint32_t format;  // VkFormat of the buffers
    uint32_t stride;  // row pitch in bytes
    uint32_t pad;
    uint64_t modifier;  // DRM format modifier (0 = LINEAR)
    uint64_t size;      // bytes of each buffer's memory
    // v2: the motion and depth buffers (VkBuffers, row pitch = mv_w * bpp, no padding). mv_count = 0: none. The fds are
    // [0, nbuf) colour, [nbuf, nbuf + mv_count) motion, then depth_count depth fds.
    uint32_t mv_count;
    uint32_t mv_w, mv_h;       // the valid region (the marker's render size); both buffer kinds have it
    uint32_t mv_bpp;           // 4 (R16G16_SFLOAT) or 8 (R16G16B16A16_SFLOAT)
    uint32_t mv_format;        // VkFormat of the game's motion image: how to read the bytes
    uint32_t depth_count;      // = mv_count or 0
    uint32_t depth_bpp;        // 4: float32 depth, whichever of D32_SFLOAT / D32_SFLOAT_S8_UINT the game has
    uint32_t depth_format;     // VkFormat describing the stored bytes (R32_SFLOAT)
    uint64_t mv_size;          // bytes of each motion buffer's memory (>= mv_w * mv_h * mv_bpp)
    uint64_t depth_size;       // likewise for depth
};
static_assert(sizeof(TwConfig) == 96, "TwConfig is a wire format");

// Fds that go with a config; false if the counts are out of range (a receiver breaks the connection then).
inline bool cfg_fd_count(const TwConfig& c, uint32_t& n) {
    if (c.nbuf > kMaxBufs || c.mv_count > kMaxMv || c.depth_count > kMaxMv) return false;
    if (c.depth_count != 0 && c.depth_count != c.mv_count) return false;
    if (c.mv_count != 0 && (c.mv_w == 0 || c.mv_h == 0 || (c.mv_bpp != 4 && c.mv_bpp != 8))) return false;
    n = c.nbuf + c.mv_count + c.depth_count;
    return true;
}

// What the shm carries about the game's motion for one presented frame (the marker of pair_tw_mvtap.h, minus the subrect bases).
struct TwMv {
    uint32_t slot = kNoSlot;  // motion/depth buffer index in the config's rings, or kNoSlot
    uint32_t frame = 0;       // the shim's evaluate counter
    uint32_t flags = 0;       // WDB_MVTAP_FLAG_*
    uint32_t render_w = 0, render_h = 0, out_w = 0, out_h = 0;
    float jitter_x = 0, jitter_y = 0, scale_x = 0, scale_y = 0;
};

// The shm segment. seq is even when stable.
struct TwShm {
    uint32_t magic;
    uint32_t gen;
    std::atomic<uint32_t> seq;
    uint32_t buf;        // index of the newest complete buffer
    uint64_t frame_id;
    uint64_t present_ns;  // CLOCK_MONOTONIC at the application's vkQueuePresentKHR
    uint32_t mv_slot, mv_frame, mv_flags;  // TwMv, field by field (plain words: the seqlock copies them)
    uint32_t mv_render_w, mv_render_h, mv_out_w, mv_out_h;
    float mv_jitter_x, mv_jitter_y, mv_scale_x, mv_scale_y;
    uint32_t pad;
};

struct TwFrame {
    uint32_t gen = 0, buf = 0;
    uint64_t frame_id = 0, present_ns = 0;
    TwMv mv;
};

inline void publish(TwShm& s, uint32_t gen, uint32_t buf, uint64_t frame_id, uint64_t present_ns, const TwMv& mv = TwMv{}) {
    const uint32_t q = s.seq.load(std::memory_order_relaxed);
    s.seq.store(q + 1, std::memory_order_relaxed);  // odd: writing
    std::atomic_thread_fence(std::memory_order_release);
    s.gen = gen;
    s.buf = buf;
    s.frame_id = frame_id;
    s.present_ns = present_ns;
    s.mv_slot = mv.slot;
    s.mv_frame = mv.frame;
    s.mv_flags = mv.flags;
    s.mv_render_w = mv.render_w;
    s.mv_render_h = mv.render_h;
    s.mv_out_w = mv.out_w;
    s.mv_out_h = mv.out_h;
    s.mv_jitter_x = mv.jitter_x;
    s.mv_jitter_y = mv.jitter_y;
    s.mv_scale_x = mv.scale_x;
    s.mv_scale_y = mv.scale_y;
    std::atomic_thread_fence(std::memory_order_release);
    s.seq.store(q + 2, std::memory_order_release);
}

// A consistent snapshot, or false (a write was in flight on every try).
inline bool read(const TwShm& s, TwFrame& out) {
    for (int i = 0; i < 16; ++i) {
        const uint32_t a = s.seq.load(std::memory_order_acquire);
        if (a & 1u) continue;
        TwFrame f;
        f.gen = s.gen;
        f.buf = s.buf;
        f.frame_id = s.frame_id;
        f.present_ns = s.present_ns;
        f.mv.slot = s.mv_slot;
        f.mv.frame = s.mv_frame;
        f.mv.flags = s.mv_flags;
        f.mv.render_w = s.mv_render_w;
        f.mv.render_h = s.mv_render_h;
        f.mv.out_w = s.mv_out_w;
        f.mv.out_h = s.mv_out_h;
        f.mv.jitter_x = s.mv_jitter_x;
        f.mv.jitter_y = s.mv_jitter_y;
        f.mv.scale_x = s.mv_scale_x;
        f.mv.scale_y = s.mv_scale_y;
        std::atomic_thread_fence(std::memory_order_acquire);
        if (s.seq.load(std::memory_order_relaxed) == a) {
            out = f;
            return true;
        }
    }
    return false;
}

}  // namespace wdb::tw
