// Mirror mode policy, pure logic (no device state): command routing for GetInstanceProcAddr /
// GetDeviceProcAddr, which extensions and features the application may see, and which physical device is A.
#pragma once

#include <vulkan/vulkan.h>

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "common/pci.h"
#include "layer/hide.h"
#include "layer/mirror/icd.h"

namespace wdb::mirror {

// What GIPA / GDPA does with a command name in mirror mode.
//   Mirror       the mirror entry point `fn` (generated mirror_* or hand-written hw_*)
//   Passthrough  an instance-level command: the next layer's pointer is returned (never a device-level one)
//   Hidden       nullptr: hidden, gated off, or unknown (invariant 2: no next-layer pointer for a device command)
enum class RouteKind : uint8_t { Mirror, Passthrough, Hidden };
struct Route {
    RouteKind kind = RouteKind::Hidden;
    PFN_vkVoidFunction fn = nullptr;
};

// GetInstanceProcAddr: a device-level command is offered when the layer mirrors it (the device and its
// extensions are not known yet, so the core version / extension gate is not applied).
Route route_instance_proc(const char* name);

// GetDeviceProcAddr: the command must be a mirrored device-level command whose core version the application
// requested (api_version, VK_MAKE_API_VERSION) or whose providing extension it enabled on this device.
Route route_device_proc(const char* name, uint32_t api_version, const std::vector<std::string>& app_enabled_exts);

// True when the application may see (list, enable) this device extension.
bool ext_visible_to_app(const char* name);

// The hide policy handed to the feature filters (hide.h): every device extension the application may not see, plus
// sparse. Built once.
const HideSet& mirror_hide_set();
// The same without the sparse token: what an instance whose sparse decision is "shown" (ruling 61, sparse.h) filters with.
const HideSet& mirror_hide_set_sparse_shown();

// Clears the features the extension-based hide set cannot reach: protected memory (core 1.1) and host image copy
// (core 1.4 members). Walks the chain of a VkPhysicalDeviceFeatures2.
void clear_core_hidden_features(VkPhysicalDeviceFeatures2* f2);

// How GPU A was chosen (MIRROR_GPU_SELECT how=).
//   knob               WDB_GPU_A names it
//   only_discrete      the one discrete GPU the application's instance enumerates
//   boot_vga_discrete  several discrete GPUs: the boot_vga one
//   first_discrete     several discrete GPUs, none boot_vga: the first by PCI address
//   boot_vga           no discrete GPU: the boot_vga device
//   first              no discrete GPU and no boot_vga match: the first enumerated
struct GpuAChoice {
    std::optional<size_t> index;  // into `devices`; nullopt with `error` set on failure
    const char* how = "first";
    bool ambiguous = false;       // several discrete candidates and no WDB_GPU_A: worth a WARN
    std::string connectors;       // several discrete candidates: "bdf:connected connectors,..." (what the order saw), else empty
    std::string candidates;       // the discrete candidates, comma separated BDFs (or #index without PCI info)
    std::string error;
};

// Chooses GPU A among the physical devices of the next layer's instance (the application's own instance).
// WDB_GPU_A (a PCI address) wins. Otherwise a discrete GPU, because the boot display device is often the CPU's
// integrated GPU while games run on the discrete card: exactly one discrete -> it ("only_discrete"); several (ruling
// 53) -> the one with the most connected display connectors ("connected_display"; PciGpu::connectors), among equals
// the boot_vga one ("boot_vga_discrete"), else the lowest PCI address ("first_discrete"); none -> the boot_vga
// device, else the first. One physical
// device enumerated twice (two ICDs) counts once. `gpus` is the sysfs listing (may be empty: no PCI information,
// e.g. a container).
GpuAChoice choose_gpu_a(const std::vector<DeviceIdentity>& devices, const std::vector<PciGpu>& gpus, const std::string& spec);

// choose_gpu_a's index. nullopt with *error set when WDB_GPU_A is malformed or matches no device.
std::optional<size_t> select_gpu_a(const std::vector<DeviceIdentity>& devices, const std::vector<PciGpu>& gpus,
                                   const std::string& spec, std::string* error);

}  // namespace wdb::mirror
