// Stage 0 recon: logs exactly what the application / vkd3d-proton does through Vulkan, so a
// frame-ownership heuristic for AFR can be chosen. Pass-through apart from WDB_HIDE.
// Line formats: docs/RECON_LOG_FORMAT.md.
#pragma once

#include <vulkan/vulkan.h>

#include <string>
#include <vector>

#include "common/config.h"
#include "layer/dispatch.h"

namespace wdb::recon {

// Reads WDB_MODE, WDB_HIDE, WDB_RECON_CMDS, WDB_RECON_FRAMES, WDB_RECON_SUBMIT_FRAMES, WDB_PROBE. Call once, after the log is
// initialised, and only when wdb::active(). Recon is enabled iff WDB_MODE is a known mode (recon, the default; mirror
// and afr run recon until those modes exist). Forwards through InstanceData::fwd / DeviceData::fwd.
void init(const Config& cfg);
bool enabled();
// WDB_BUDGET_PCT applied in recon mode (0 = not scaled). Set once by init().
uint32_t budget_pct();

// Name -> intercept for the layer's GIPA / GDPA. nullptr = not intercepted (return the next layer's
// pointer). find_device_intercept covers vkCmd* too; the caller must already have checked that the
// next layer exposes the function.
PFN_vkVoidFunction find_instance_intercept(const char* name);
PFN_vkVoidFunction find_device_intercept(const char* name);

void on_instance_created(const VkInstanceCreateInfo* ci, InstanceData& inst);

// vkCreateDevice: logs the request, strips extensions named by WDB_HIDE. Returns the create info to
// pass down (== ci when nothing changed; otherwise points into `edit`).
struct CreateDeviceEdit {
    VkDeviceCreateInfo info{};
    std::vector<const char*> exts;
};
const VkDeviceCreateInfo* prepare_create_device(InstanceData& inst, VkPhysicalDevice pd, const VkDeviceCreateInfo* ci,
                                                CreateDeviceEdit& edit);
void on_device_create_failed(VkResult res);
void on_device_created(InstanceData& inst, DeviceData& dev);  // fills dev.mem_type_*, logs, runs probes
void on_device_destroying(DeviceData& dev);

// ---- WDB_PROBE extension point (WP4) ----
struct ProbeContext {
    VkInstance instance;
    VkPhysicalDevice physical_device;
    VkDevice device;
    const VkuInstanceDispatchTable* instance_table;  // next-layer tables: calls bypass this layer
    const VkuDeviceDispatchTable* device_table;
    PFN_vkGetInstanceProcAddr gipa;
    PFN_vkGetDeviceProcAddr gdpa;
    const std::vector<std::string>* probes;  // WDB_PROBE tokens (may be empty)
};
// Called at the end of every successful vkCreateDevice, in recon mode. Replace the stub body in recon.cpp.
void run_probes(const ProbeContext& ctx);

}  // namespace wdb::recon
