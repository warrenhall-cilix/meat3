// fgbridge <-> fghelper: the game's frames for a frame generator that runs as a Windows program under Wine.
//
// The layer's exporter hands out dma-bufs (pair_tw_proto.h). A Wine/D3D12 program cannot import those, so the native bridge
// (tools/fgbridge, Vulkan on the frame-generation card) copies each new frame into one plain file, /dev/shm/wdb-fgb, which the
// helper (tools/fghelper) maps as Z:\dev\shm\wdb-fgb. Header-only, no Vulkan, no Windows, no <atomic>: plain C types so that
// GCC on Linux and mingw agree on the layout. All integers little-endian.
//
// Layout of the file: one FgbHeader, then two data slots. A slot holds colour, then motion, then depth, each tightly packed
// (row pitch = width * bytes per pixel, no padding). The bridge writes the slot that is NOT header.slot, then publishes it
// under the seqlock (seq odd while the header is being changed). The reader copies the header until seq is even and unchanged,
// uses the slot it names, and afterwards checks that frame_id has not advanced by 2 or more (then the slot was overwritten
// under it: drop that frame).
#pragma once
#include <stdint.h>

#define FGB_MAGIC 0x31424746u  /* "FGB1" */
#define FGB_SHM_PATH "/dev/shm/wdb-fgb"
#define FGB_SHM_PATH_WINE "Z:\\dev\\shm\\wdb-fgb"

#define FGB_FLAG_MV 1u      /* motion vectors valid in this frame */
#define FGB_FLAG_DEPTH 2u   /* depth valid in this frame */

#pragma pack(push, 4)
struct FgbHeader {
    uint32_t magic;       // FGB_MAGIC
    uint32_t gen;         // changes whenever sizes or formats change: the reader re-reads everything and re-creates textures
    volatile uint32_t seq;  // seqlock: odd = header being written
    uint32_t slot;        // 0 or 1: the newest complete data slot
    uint64_t frame_id;    // the layer's frame id (TwShm::frame_id)
    uint64_t present_ns;  // CLOCK_MONOTONIC at the game's present (TwShm::present_ns)
    uint64_t bridge_ns;   // CLOCK_MONOTONIC when the bridge finished the copy
    // colour: the game's final frame, 4 bytes per pixel
    uint32_t color_w, color_h;
    uint32_t color_vkformat;  // VkFormat of the bytes (e.g. 44 = B8G8R8A8_UNORM, 37 = R8G8B8A8_UNORM, 64 = A2B10G10R10_UNORM_PACK32)
    // motion vectors and depth at render size (0 x 0 when the game gives none)
    uint32_t mv_w, mv_h;
    uint32_t mv_bpp;          // 4 (R16G16_SFLOAT) or 8 (R16G16B16A16_SFLOAT, xy used)
    uint32_t mv_vkformat;
    uint32_t depth_bpp;       // 4: float32
    uint32_t flags;           // FGB_FLAG_*
    float jitter_x, jitter_y; // the upscaler's jitter for this frame, in render pixels
    float mv_scale_x, mv_scale_y;  // the scale the game passed to its upscaler: vector * scale = pixels at render size
    uint32_t render_w, render_h;   // the upscaler's render size (= mv_w x mv_h normally)
    // byte offsets from the start of the file, per slot
    uint64_t color_off[2], mv_off[2], depth_off[2];
    uint64_t color_bytes, mv_bytes, depth_bytes;  // size of one slot's part
    uint64_t file_bytes;      // total size of the file
    uint32_t bridge_pid;      // so a reader can tell a stale file (no such process)
    uint32_t pad;
};
#pragma pack(pop)

#ifdef __cplusplus
static_assert(sizeof(FgbHeader) == 188, "FgbHeader is a wire format");
#endif
