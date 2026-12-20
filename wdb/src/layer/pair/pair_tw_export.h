// Async timewarp prototype, layer side (WDB_TW_EXPORT=1; off: nothing here runs). On each vkQueuePresentKHR the presented swapchain
// image is copied into a layer-owned linear image (dma-buf exportable, kBufs of them per swapchain); the buffers' fds go once over
// $XDG_RUNTIME_DIR/wdb-tw.sock and {buffer, frame id, present time} per frame through the seqlock in /dev/shm/wdb-tw
// (pair_tw_proto.h). Works with or without the pair driver: the hooks are in recon (stock) and in pair_present.cpp.
#pragma once

#include <vulkan/vulkan.h>

#include <vector>

#include "layer/dispatch.h"

namespace wdb::pair::tw {

bool enabled();  // WDB_TW_EXPORT=1 (read once)

// vkCreateDevice: adds the external-memory extensions. Returns `ci` or &info (which points into `exts`).
const VkDeviceCreateInfo* prepare_device_create(const VkDeviceCreateInfo* ci, VkDeviceCreateInfo& info, std::vector<const char*>& exts);
void on_device_destroying(DeviceData& dd);
void note_queue(DeviceData& dd, VkQueue q, uint32_t family);

// vkCreateSwapchainKHR: `ci` gets TRANSFER_SRC usage (edit in place, on the layer's copy); note_swapchain after success.
void patch_swapchain(VkSwapchainCreateInfoKHR& ci);
void note_swapchain(DeviceData& dd, VkSwapchainKHR sc, const VkSwapchainCreateInfoKHR& ci);
void on_swapchain_destroy(DeviceData& dd, VkSwapchainKHR sc);

// vkQueuePresentKHR, before the driver's call: submits the copy on `q`, waiting on x's wait semaphores, and rewrites x to wait on
// the copy's semaphore. Returns true if it did (x is changed); false leaves x as it was.
bool before_present(DeviceData& dd, VkQueue q, VkPresentInfoKHR& x);

// WDB_TW_MV=1 (pair_tw_mv.cpp): the motion/depth buffer set changed. Re-sends the config (colour fds again, then the new motion and depth
// fds) with a new generation, once the colour side has been announced; a no-op before that (the first announcement includes the set).
void reannounce(DeviceData& dd);

}  // namespace wdb::pair::tw
