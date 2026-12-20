// Motion-vector tap: the contract between a patched d4r NGX shim (inside the game, a Windows DLL under Wine) and this layer.
// The shim cannot call the layer (winevulkan only passes real Vulkan commands), so it records, in the game's own command buffer,
// once per DLSS evaluate:
//   1. vkCmdUpdateBuffer(cb, tapBuffer, 0, sizeof(WdbMvTapMarker), &marker)      -- the layer recognises size + magic
//   2. vkCmdCopyImageToBuffer(cb, motionImage, layout, tapBuffer, 1 region 1x1)   -- "probe": shows the layer the real VkImage
//   3. vkCmdCopyImageToBuffer(cb, depthImage,  layout, tapBuffer, 1 region 1x1)   -- depth aspect
// Both images are in a transfer-source layout (the one given in the call) for the duration. The layer adds its own full copies
// right after each probe. Plain C, no Vulkan types, so the shim can include a copy of this file.
#pragma once
#include <stdint.h>

#define WDB_MVTAP_MAGIC "WDBMV001"  /* 8 bytes, no terminator */
#define WDB_MVTAP_FLAG_RESET 1u          /* DLSS "Reset": history invalid (camera cut) */
#define WDB_MVTAP_FLAG_DEPTH_INVERTED 2u /* reversed Z (NGX feature flag 0x8) */
#define WDB_MVTAP_FLAG_MV_JITTERED 4u    /* NGX feature flag 0x4 */

struct WdbMvTapMarker {
    char magic[8];
    uint32_t frame;          /* the shim's evaluate counter, from 1 */
    uint32_t flags;
    uint32_t render_w, render_h; /* the DLSS render subrect: valid size of the motion and depth data */
    uint32_t out_w, out_h;       /* DLSS output size (the presented frame) */
    float jitter_x, jitter_y;    /* render pixels */
    float mv_scale_x, mv_scale_y; /* motion texel * scale = render pixels; previous position = current + motion */
    uint32_t mv_x, mv_y;         /* subrect base inside the motion image */
    uint32_t depth_x, depth_y;   /* subrect base inside the depth image */
};
/* sizeof == 64 */
