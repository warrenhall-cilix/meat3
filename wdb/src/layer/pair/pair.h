// Pair mode: the hooks entry.cpp calls (design 9.1). Pair mode is the second AFR backend (WDB_MODE=afr, WDB_AFR_BACKEND=pair|auto):
// the application, the loader and the patched RADV see ONE VkDevice that spans two identical cards; the layer creates no device B,
// wraps no handle, mirrors no memory and records nothing twice. It decides per submit and per present which card runs what, and
// tags it (VkPairSubmitInfoWDB, vk_wdb_pair.h). Everything it does not intercept is the driver's own pointer.
#pragma once

#include <vulkan/vulkan.h>

#include "common/config.h"
#include "layer/dispatch.h"
#include "layer/pair/pair_logic.h"

namespace wdb::pair {

// WDB_AFR_BACKEND (one WARN for a malformed value: devices).
Backend backend_of(const Config& cfg);

// vkCreateInstance, after the next layer created it and before the mirror's bring-up would run. Under `pair`, or `auto` with a
// physical device that lists VK_WDB_pair, makes InstanceData::pair and returns true: the caller then skips
// mirror::on_instance_created (no device B is ever chosen). False: the two-device mode (or pass-through) as before.
bool on_instance_created(InstanceData& inst, const Config& cfg, Backend backend);
void on_instance_destroying(InstanceData& inst);
// Physical-device intercepts of a pair instance (extension list and features filtered, design 2.4 / PMR-3), or null.
PFN_vkVoidFunction get_instance_proc(InstanceData& inst, const char* name);

// vkCreateDevice, after the driver created it (a pair instance only). Decides entry (design 2.2): on a pair device makes
// DeviceData::pair (on, or off with every submit tagged A); on any other device logs one line and leaves it a pass-through.
void on_device_created(InstanceData& inst, DeviceData& dev, const VkDeviceCreateInfo* ci);
// vkDestroyDevice, before the driver's: PAIR_STATS why=destroy, frees the state.
void on_device_destroying(DeviceData& dev);
// The pair intercept for `name` on a pair device (only where the next layer exposes `name`), or null.
PFN_vkVoidFunction get_device_proc(DeviceData& dev, const char* name);

}  // namespace wdb::pair
