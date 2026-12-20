// Per-instance / per-device dispatch data shared by entry.cpp and the recon intercepts.
#pragma once

#include <vulkan/vulkan.h>
#include <vulkan/vk_layer.h>
#include <vulkan/utility/vk_dispatch_table.h>

#include <cstdint>

#include "layer/mode.h"

namespace wdb {

namespace mirror {
struct InstanceState;  // mirror mode, per instance (src/layer/mirror/state.h); null = pass-through
struct MDev;           // mirror mode, per device
}  // namespace mirror
namespace pair {
struct PInst;  // pair mode (WDB_AFR_BACKEND=pair|auto, src/layer/pair/pair_state.h), per instance; null = not pair mode
struct PDev;   // pair mode, per pair device; null = not a pair device (or not pair mode)
}  // namespace pair
namespace pair::tw {
struct MvDev;  // WDB_TW_MV=1: the motion-vector tap's state of a device (src/layer/pair/pair_tw_mv.cpp)
}
namespace hud {
struct HudDev;  // HUD-2 drawing state of a device (src/layer/hud/render.cpp); null unless WDB_HUD was on at init
}  // namespace hud

struct InstanceData {
    VkInstance instance = VK_NULL_HANDLE;
    PFN_vkGetInstanceProcAddr next_gipa = nullptr;
    uint32_t api_version = VK_API_VERSION_1_0;  // as requested by the application
    Mode mode = Mode::Recon;                    // WDB_MODE at vkCreateInstance
    VkuInstanceDispatchTable table{};           // the next layer's entry points
    // What recon forwards through: &table, or in mirror mode (WDB_RECON=1) the "mirror front" table.
    const VkuInstanceDispatchTable* fwd = &table;
    mirror::InstanceState* mirror = nullptr;  // set when WDB_MODE=mirror and device B came up; owned by the mirror module
    pair::PInst* pair = nullptr;  // pair mode chosen at vkCreateInstance (then mirror stays null); owned by the pair module
};

struct DeviceData {
    VkDevice device = VK_NULL_HANDLE;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    VkInstance instance = VK_NULL_HANDLE;
    PFN_vkGetDeviceProcAddr next_gdpa = nullptr;
    uint32_t index = 0;  // creation order, 0-based; names this device in logs ("D0")
    uint32_t mem_type_count = 0;
    uint32_t mem_type_flags[VK_MAX_MEMORY_TYPES] = {};  // VkMemoryPropertyFlags per type
    uint32_t mem_type_heap[VK_MAX_MEMORY_TYPES] = {};
    uint32_t queues_named = 0;  // guarded by the recon state mutex
    VkuDeviceDispatchTable table{};  // the next layer's entry points
    const VkuDeviceDispatchTable* fwd = &table;  // what recon forwards through (see InstanceData::fwd)
    mirror::MDev* mirror = nullptr;              // mirror mode: the A/B pair behind this device; owned by the mirror module
    // The loader's VK_LOADER_DATA_CALLBACK: every dispatchable object the layer creates below itself (the HUD's command
    // buffers) gets the loader's dispatch pointer through it. Null when the loader did not provide one.
    PFN_vkSetDeviceLoaderData set_loader_data = nullptr;
    hud::HudDev* hud = nullptr;  // owned by the HUD (on_device_created / on_device_destroying)
    pair::PDev* pair = nullptr;  // pair mode on a pair device; owned by the pair module (on_device_created / on_device_destroying)
    pair::tw::MvDev* tw_mv = nullptr;  // WDB_TW_MV=1: created when the first hook is handed out, freed at vkDestroyDevice (pair_tw_mv.cpp)
};

// Every dispatchable handle begins with the loader's dispatch pointer.
inline void* dispatch_key(const void* dispatchable) { return *static_cast<void* const*>(dispatchable); }

// Lookups by dispatch key (instance, physical device / device, queue, command buffer).
// find_device is lock-free for the first few devices: it runs on every vkCmd* intercept.
InstanceData* find_instance(void* key);
DeviceData* find_device(void* key);

// True when the process filter accepted this process (valid after the first vkCreateInstance).
bool active();

}  // namespace wdb

// Entry points of the layer proper, for the hand-written mirror commands that the generated routing table names
// (hw_vkCreateInstance and friends): the loader-facing logic lives in entry.cpp.
namespace wdb {
VkResult layer_create_instance(const VkInstanceCreateInfo* ci, const VkAllocationCallbacks* alloc, VkInstance* out);
void layer_destroy_instance(VkInstance instance, const VkAllocationCallbacks* alloc);
VkResult layer_create_device(VkPhysicalDevice pd, const VkDeviceCreateInfo* ci, const VkAllocationCallbacks* alloc, VkDevice* out);
void layer_destroy_device(VkDevice device, const VkAllocationCallbacks* alloc);
PFN_vkVoidFunction layer_get_instance_proc_addr(VkInstance instance, const char* name);
PFN_vkVoidFunction layer_get_device_proc_addr(VkDevice device, const char* name);
}  // namespace wdb
