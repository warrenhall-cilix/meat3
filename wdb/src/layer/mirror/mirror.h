// Mirror mode: the interface between the loader-facing layer (src/layer/entry.cpp) and the mirror module.
// entry.cpp keeps the per-instance / per-device registries and the chain plumbing; everything that is specific to
// driving device B lives behind these calls.
#pragma once

#include <vulkan/vulkan.h>

#include <string>
#include <vector>

#include "common/config.h"
#include "layer/dispatch.h"
#include "layer/mirror/hetero_pair.h"
#include "layer/mirror/runtime.h"

namespace wdb::mirror {

// ---- instance ----------------------------------------------------------------------------------------
// What the next layer's vkCreateInstance gets in mirror mode: the application's create info, plus VK_KHR_get_physical_device_properties2
// when the application is below Vulkan 1.1 without it (the layer needs vkGetPhysicalDeviceProperties2 for A's identity; the
// application does not see the addition). Nothing is queried here: before the instance exists the next layer's
// vkGetInstanceProcAddr may not be called for anything but vkCreateInstance (Mesa's device_select layer dereferences its
// instance record for any other name and crashed every API 1.0 program, docs/REALAPPS.md). The caller creates with the addition
// and, when the chain answers VK_ERROR_EXTENSION_NOT_PRESENT, once more with the application's own create info
// (wdb_CreateInstance, entry.cpp). MIRROR_INSTANCE_EXT is logged by the caller once the instance exists with the addition.
struct InstanceCreate {
    VkInstanceCreateInfo info{};
    std::vector<const char*> exts;
    bool props2_added = false;
};
// Returns `app` itself when nothing is added (out is untouched), else &out.info.
const VkInstanceCreateInfo* prepare_instance_create(const VkInstanceCreateInfo* app, InstanceCreate& out);
// The MIRROR_INSTANCE_EXT line for an instance created with the addition.
void log_instance_ext(const VkInstanceCreateInfo* app);

// Called after the next layer created the instance (WDB_MODE=mirror, process filter active). Selects GPU A, brings up
// device B's private instance (icd.h). On failure: WDB_MIRROR_STRICT=1 returns the error (the caller destroys the
// instance); otherwise logs ERROR MIRROR_FALLBACK and leaves `inst.mirror` null: this instance is a pass-through (D3).
// With `recon_overlay` the instance forward table is pointed at the mirror front.
VkResult on_instance_created(InstanceData& inst, const VkInstanceCreateInfo* ci, const Config& cfg, bool recon_overlay);
// Chaos exec (H8): WDB_MIRROR_STRICT is ignored for a failure of the test's device B (hetero::strict_fails); one WARN per process.
void chaos_strict_ignored(const std::string& why);
// Before the next layer destroys the instance: tears down B's private instance.
void on_instance_destroying(InstanceData& inst);
// GetInstanceProcAddr for an instance with a mirror: the mirror entry point, the next layer's pointer for an
// instance-level command, or nullptr (hidden / unknown / device-level command that is not mirrored).
PFN_vkVoidFunction get_instance_proc(InstanceData& inst, const char* name);

// ---- device ------------------------------------------------------------------------------------------
// What the device create path hands between prepare_device_create and on_device_created. Owns the arena scope that
// keeps the edited create infos alive.
struct DeviceCreate {
    DeviceCreate() = default;
    DeviceCreate(const DeviceCreate&) = delete;
    DeviceCreate& operator=(const DeviceCreate&) = delete;
    ArenaScope scope;
    VkDeviceCreateInfo a_info{};  // what the next layer gets: the app's create info filtered, plus the internal requirements
    VkDeviceCreateInfo b_info{};  // what device B gets (no loader structures)
    std::vector<const char*> a_exts;
    std::vector<const char*> b_exts;
    std::vector<std::string> app_exts;  // the extensions the application asked for and may keep
    uint32_t api_version = VK_API_VERSION_1_0;
    bool app_bda = false;
    bool bda_replay = false;
    bool b_capture_off = false;  // ruling 32: B never gets a capture/replay feature or an application capture address
    uint32_t b_capture_cleared = 0;  // application capture/replay features cleared in B's chain
    bool ext_host = false, ext_dmabuf = false;
    bool ext_foreign = false;  // VK_EXT_queue_family_foreign on A and B (afr mode only: the transport's FOREIGN ownership)
    bool timeline = false;      // ruling 57: timelineSemaphore on A and B (asked only under WDB_AFR_DEPSYNC_WAIT=gpu)
    uint8_t timeline_why = 0;   // ... else why not (afr::dsync::overlap::Fallback)
    bool pair_two = false;      // ruling 67: A and B are two physical devices (icd.cpp same_physical_device false)
    bool pair_radv = false;     // ruling 67a: both driven by RADV (auto means gpu only on such a pair of two devices)
    bool a_bda = false;  // bufferDeviceAddress enabled on A (by the app or by the layer)
    // AFR P9 (DECISIONS 22): the layer's own present queue on A (afr_own_queue.h). A's queue infos are the application's first
    // `app_queue_infos`, then the layer's own when own_how is NewInfo; B gets the application's only.
    uint32_t app_queue_infos = 0;
    bool own = false;
    uint8_t own_how = 0;  // afr::ownq::How
    uint32_t own_family = UINT32_MAX, own_index = 0;
    const char* own_why = "knob";
    // Screen timing (WDB_AFR_SCREEN, AFR.md 19): present id / wait enabled on A by the layer; else why not (screen::Off).
    bool screen = false;
    uint8_t screen_off = 0;
    // chaos exec (docs/CHAOS_EXEC.md 3.6.2): B's own queue infos and extensions when the instance has a mismatched pair
    hetero::BCreate b_plan;
    bool b_planned = false;
};
// Filters the application's create info for mirror mode and adds the internal requirements (bufferDeviceAddress +
// capture/replay, external memory / semaphore fd and dma-buf extensions) where both devices support them. The
// loader's layer-link structure inside app->pNext must already be advanced for the next layer.
VkResult prepare_device_create(InstanceData& inst, VkPhysicalDevice pd, const VkDeviceCreateInfo* app, DeviceCreate& out);
// After the next layer created device A (and `dev` is registered): creates device B, runs the topology probe, logs
// MIRROR_TOPOLOGY and stores the MirrorDevice in dev.mirror. B failure: strict returns the error, otherwise
// ERROR MIRROR_FALLBACK and dev.mirror stays null (pass-through device).
VkResult on_device_created(InstanceData& inst, DeviceData& dev, DeviceCreate& dc, bool recon_overlay);
// First thing in vkDestroyDevice, before the HUD's and recon's hooks: AFR's deferred presents are drained and the present
// thread stopped (docs/stage2b/P1-present-thread.md section 8), so that no present reaches the HUD's freed state.
void before_device_destroy(DeviceData& dev);
// Before the next layer destroys device A: drains B (bounded), reports leaks and statistics, destroys B.
void on_device_destroying(DeviceData& dev);
// GetDeviceProcAddr for a device with a mirror. nullptr: hidden / unknown.
PFN_vkVoidFunction get_device_proc(DeviceData& dev, const char* name);

}  // namespace wdb::mirror
