// Motion-vector tap, layer side (WDB_TW_EXPORT=1 and WDB_TW_MV=1; otherwise nothing here runs and no hook is handed to the application).
// The game's shim records a marker plus two 1x1 probe copies (pair_tw_mvtap.h) in its command buffers; this module recognises them,
// records full copies of the motion and depth subrects into dma-buf exportable VkBuffers right after the probes, and gives the exporter
// (pair_tw_export.cpp) the newest recorded tap at each present. See pair_tw_mv.cpp for ordering, lifetime and threading.
#pragma once

#include <vulkan/vulkan.h>

#include "layer/dispatch.h"
#include "layer/pair/pair_tw_mvtap.h"

namespace wdb::pair::tw {

bool mv_enabled();  // WDB_TW_EXPORT=1 and WDB_TW_MV=1 (read once)

// vkGetDeviceProcAddr: `next` is what the layer would return for `name` (an intercept of recon / pair, or the next layer's function).
// For the seven names the tap needs, returns the tap's hook (which calls `next`); for every other name returns `next` unchanged.
PFN_vkVoidFunction mv_wrap_proc(DeviceData& dd, const char* name, PFN_vkVoidFunction next);

// The live buffer set, for the config message. false: no set (yet, or MV gave up). The fds stay owned by the module.
struct MvDesc {
    uint32_t set_id = 0, count = 0, w = 0, h = 0, mv_bpp = 0, mv_format = 0, depth_bpp = 0, depth_format = 0;
    uint64_t mv_size = 0, depth_size = 0;
    int mv_fd[4] = {-1, -1, -1, -1}, depth_fd[4] = {-1, -1, -1, -1};
};
bool mv_describe(DeviceData& dd, MvDesc& out);

// The newest recorded tap since the last call, if it belongs to the live set; consumes it.
struct MvTap {
    uint32_t set_id = 0, slot = 0;
    WdbMvTapMarker marker{};
};
bool mv_take_tap(DeviceData& dd, MvTap& out);

void mv_on_device_destroying(DeviceData& dd);  // after the swapchains are gone; waits for the device to be idle

}  // namespace wdb::pair::tw
