// Unit tests for mirror mode routing and policy (src/layer/mirror/policy.cpp): what GetInstanceProcAddr /
// GetDeviceProcAddr return, which extensions the application may see, and the choice of GPU A.
#include "doctest/doctest.h"

#include <string>
#include <vector>

#include "generated/mirror_cmds.h"
#include "generated/mirror_policy.h"
#include "layer/mirror/policy.h"

using namespace wdb::mirror;

TEST_CASE("route: instance level") {
    // A mirrored device-level command is offered through GIPA (the gate is applied per device by GDPA).
    CHECK(route_instance_proc("vkCmdDraw").kind == RouteKind::Mirror);
    CHECK(route_instance_proc("vkCmdDraw").fn != nullptr);
    CHECK(route_instance_proc("vkQueueSubmit").kind == RouteKind::Mirror);  // hand-written
    CHECK(route_instance_proc("vkEnumeratePhysicalDevices").kind == RouteKind::Mirror);
    // Instance-level commands the layer does not mirror pass through to the next layer.
    CHECK(route_instance_proc("vkGetPhysicalDeviceQueueFamilyProperties").kind == RouteKind::Passthrough);
    CHECK(route_instance_proc("vkEnumerateInstanceExtensionProperties").kind == RouteKind::Passthrough);
    // Unknown names and device commands the layer does not mirror are hidden (invariant 2).
    CHECK(route_instance_proc("vkNotACommand").kind == RouteKind::Hidden);
    CHECK(route_instance_proc("vkCmdBuildAccelerationStructuresKHR").kind == RouteKind::Hidden);
    CHECK(route_instance_proc("vkCmdBuildAccelerationStructuresKHR").fn == nullptr);
}

TEST_CASE("route: device level is gated by core version and enabled extension") {
    const std::vector<std::string> none;
    CHECK(route_device_proc("vkCmdDraw", VK_API_VERSION_1_0, none).kind == RouteKind::Mirror);
    // Core 1.3 command: needs api >= 1.3 ...
    CHECK(route_device_proc("vkCmdBeginRendering", VK_API_VERSION_1_1, none).kind == RouteKind::Hidden);
    CHECK(route_device_proc("vkCmdBeginRendering", VK_API_VERSION_1_3, none).kind == RouteKind::Mirror);
    // ... and its extension alias needs the extension.
    CHECK(route_device_proc("vkCmdBeginRenderingKHR", VK_API_VERSION_1_1, none).kind == RouteKind::Hidden);
    CHECK(route_device_proc("vkCmdBeginRenderingKHR", VK_API_VERSION_1_1, {"VK_KHR_dynamic_rendering"}).kind == RouteKind::Mirror);
    // Instance-level commands are never offered by GDPA.
    CHECK(route_device_proc("vkGetPhysicalDeviceProperties", VK_API_VERSION_1_3, none).kind == RouteKind::Hidden);
    CHECK(route_device_proc("vkNotACommand", VK_API_VERSION_1_3, none).kind == RouteKind::Hidden);
    // A device command is never a next-layer pointer: the only non-null answers are mirror entry points.
    CHECK(route_device_proc("vkQueueSubmit", VK_API_VERSION_1_0, none).fn != nullptr);
}

TEST_CASE("route: every mirror table entry the device gate lets through is a mirror function") {
    const std::vector<std::string> all = {};
    size_t mirrored = 0;
    for (const char* n : {"vkCreateBuffer", "vkCmdCopyBuffer", "vkAllocateMemory", "vkCreateFence", "vkWaitForFences", "vkQueuePresentKHR"}) {
        Route r = route_device_proc(n, VK_API_VERSION_1_0, {"VK_KHR_swapchain"});
        CHECK(r.kind == RouteKind::Mirror);
        CHECK(r.fn == find_mirror_cmd(n, nullptr, nullptr));
        ++mirrored;
    }
    CHECK(mirrored == 6);
    (void)all;
}

TEST_CASE("policy: extension visibility") {
    CHECK(ext_visible_to_app("VK_KHR_swapchain"));
    CHECK(ext_visible_to_app("VK_KHR_timeline_semaphore"));
    CHECK_FALSE(ext_visible_to_app("VK_KHR_acceleration_structure"));  // hidden by D5
    CHECK_FALSE(ext_visible_to_app("VK_EXT_external_memory_host"));    // internal: the layer enables it itself
    CHECK_FALSE(ext_visible_to_app("VK_NOT_AN_EXTENSION"));            // unknown
    CHECK(mirror_ext_visibility("VK_KHR_swapchain") == ExtVisibility::App);
    CHECK(mirror_ext_visibility("VK_EXT_external_memory_host") == ExtVisibility::Internal);
    CHECK(mirror_ext_visibility("VK_NOT_AN_EXTENSION") == ExtVisibility::Hidden);
}

// NVIDIA-only extensions the RTX 5080 offers (vulkan.gpuinfo.org report 52376, driver 615.78.8.0) and that DXVK, vkd3d-proton
// or DXVK-NVAPI would use: none is on the mirror allow-list, so none is enumerated to the application, an application that
// enables one anyway has it dropped (MIRROR_EXT_DROPPED), its commands get no entry point and its structs are stripped.
TEST_CASE("policy: NVIDIA-only extensions are hidden (fail closed)") {
    for (const char* e : {"VK_NV_low_latency2", "VK_NV_low_latency", "VK_NVX_binary_import", "VK_NVX_image_view_handle",
                          "VK_NV_device_diagnostic_checkpoints", "VK_NV_device_diagnostics_config", "VK_NV_device_generated_commands",
                          "VK_NV_device_generated_commands_compute", "VK_NV_ray_tracing", "VK_NV_ray_tracing_invocation_reorder",
                          "VK_NV_shader_subgroup_partitioned", "VK_NV_optical_flow", "VK_NV_cuda_kernel_launch", "VK_NV_memory_decompression",
                          "VK_NV_mesh_shader", "VK_NV_fragment_shading_rate_enums", "VK_NV_extended_sparse_address_space",
                          "VK_NV_descriptor_pool_overallocation", "VK_NV_copy_memory_indirect", "VK_NV_cooperative_matrix"}) {
        CAPTURE(e);
        CHECK_FALSE(ext_visible_to_app(e));
    }
    // vkd3d-proton prefers these on NVIDIA; hidden too, so it takes its descriptor-set and no-present-wait paths.
    CHECK_FALSE(ext_visible_to_app("VK_EXT_descriptor_buffer"));
    CHECK_FALSE(ext_visible_to_app("VK_KHR_present_wait"));
    CHECK_FALSE(ext_visible_to_app("VK_KHR_present_id"));
    // The only vendor-prefixed extensions offered are AMD/MESA/VALVE ones on the allow-list; their absence on NVIDIA is harmless.
    CHECK(ext_visible_to_app("VK_AMD_buffer_marker"));  // NVIDIA exposes it as well (report 52376)
}

TEST_CASE("policy: the hide set names every extension the application may not see") {
    const wdb::HideSet& h = mirror_hide_set();
    CHECK(h.sparse);
    bool accel = false, host = false, swap = false;
    for (const std::string& e : h.exts) {
        accel |= e == "VK_KHR_acceleration_structure";
        host |= e == "VK_EXT_external_memory_host";
        swap |= e == "VK_KHR_swapchain";
    }
    CHECK(accel);
    CHECK(host);
    CHECK_FALSE(swap);
}

TEST_CASE("policy: robustness2 features stay visible (VK_EXT_robustness2 is allowed, its KHR twin is not)") {
    CHECK(ext_visible_to_app("VK_EXT_robustness2"));
    const wdb::HideSet& h = mirror_hide_set();
    VkPhysicalDeviceRobustness2FeaturesEXT rb{};
    rb.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT;
    rb.robustBufferAccess2 = rb.robustImageAccess2 = rb.nullDescriptor = VK_TRUE;
    VkPhysicalDeviceFeatures2 f2{};
    f2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    f2.pNext = &rb;
    wdb::filter_features2(h, &f2, nullptr);
    CHECK(rb.robustBufferAccess2 == VK_TRUE);
    CHECK(rb.robustImageAccess2 == VK_TRUE);
    CHECK(rb.nullDescriptor == VK_TRUE);
    // A struct whose only provider is hidden is still cleared.
    VkPhysicalDeviceDescriptorBufferFeaturesEXT db{};
    db.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_FEATURES_EXT;
    db.descriptorBuffer = VK_TRUE;
    f2.pNext = &db;
    wdb::filter_features2(h, &f2, nullptr);
    CHECK(db.descriptorBuffer == VK_FALSE);
}

TEST_CASE("policy: core features the extension hide set cannot reach are cleared") {
    VkPhysicalDeviceVulkan14Features f14{};
    f14.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_FEATURES;
    f14.hostImageCopy = VK_TRUE;
    VkPhysicalDeviceVulkan11Features f11{};
    f11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
    f11.protectedMemory = VK_TRUE;
    f11.pNext = &f14;
    VkPhysicalDeviceFeatures2 f2{};
    f2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    f2.pNext = &f11;
    clear_core_hidden_features(&f2);
    CHECK(f11.protectedMemory == VK_FALSE);
    CHECK(f14.hostImageCopy == VK_FALSE);
}

namespace {
DeviceIdentity pci_dev(uint8_t bus) {
    DeviceIdentity d;
    d.has_pci = true;
    d.bdf.domain = 0;
    d.bdf.bus = bus;
    d.bdf.device = 0;
    d.bdf.function = 0;
    return d;
}
}  // namespace

TEST_CASE("policy: GPU A selection") {
    std::string err;
    std::vector<DeviceIdentity> devs = {pci_dev(0x03), pci_dev(0x04)};
    // No sysfs listing, no WDB_GPU_A: the first device.
    CHECK(select_gpu_a(devs, {}, "", &err) == 0u);
    // WDB_GPU_A names a bus address, matched against the Vulkan PCI bus info.
    CHECK(select_gpu_a(devs, {}, "0000:04:00.0", &err) == 1u);
    // Malformed / unknown.
    CHECK_FALSE(select_gpu_a(devs, {}, "banana", &err).has_value());
    CHECK(err.find("not a PCI address") != std::string::npos);
    CHECK_FALSE(select_gpu_a(devs, {}, "0000:09:00.0", &err).has_value());
    CHECK(err.find("matches no physical device") != std::string::npos);
    CHECK_FALSE(select_gpu_a({}, {}, "", &err).has_value());
}

using wdb::format_bdf;
using wdb::PciGpu;

namespace {
// A fake physical device as the application's instance enumerates it.
DeviceIdentity fake_gpu(const char* name, uint32_t vendor, uint32_t type, int bus, int dev = 0) {
    DeviceIdentity d;
    d.name = name;
    d.vendor_id = vendor;
    d.device_type = type;
    d.has_pci = true;
    d.bdf.bus = bus;
    d.bdf.device = dev;
    return d;
}
DeviceIdentity lavapipe() {
    DeviceIdentity d;
    d.name = "llvmpipe (LLVM 20.1.8, 256 bits)";
    d.vendor_id = 0x10005;
    d.device_type = VK_PHYSICAL_DEVICE_TYPE_CPU;
    return d;
}
// The sysfs entry for a card: only the address and boot_vga matter to the choice.
PciGpu sysfs_gpu(int bus, bool boot_vga, int dev = 0, uint32_t class_code = 0x030000, int connectors = 0) {
    PciGpu g;
    g.connectors = connectors;
    g.addr.bus = bus;
    g.addr.device = dev;
    g.bdf = format_bdf(g.addr);
    g.boot_vga = boot_vga;
    g.class_code = class_code;
    return g;
}
constexpr uint32_t kDiscrete = VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;
constexpr uint32_t kIntegrated = VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;
}  // namespace

TEST_CASE("policy: GPU A default, the owner's machine (integrated AMD boot_vga + RTX 5080)") {
    const DeviceIdentity rtx = fake_gpu("NVIDIA GeForce RTX 5080", 0x10de, kDiscrete, 0x01);
    const DeviceIdentity igpu = fake_gpu("AMD Ryzen 9 9950X3D (RADV RAPHAEL_MENDOCINO)", 0x1002, kIntegrated, 0x79);
    const std::vector<PciGpu> sys = {sysfs_gpu(0x01, false), sysfs_gpu(0x79, true)};
    // Either ICD order: the discrete card, never the boot display device.
    for (const std::vector<DeviceIdentity>& devs : {std::vector<DeviceIdentity>{igpu, rtx}, std::vector<DeviceIdentity>{rtx, igpu},
                                                   std::vector<DeviceIdentity>{igpu, lavapipe(), rtx}}) {
        GpuAChoice c = choose_gpu_a(devs, sys, "");
        REQUIRE(c.index.has_value());
        CHECK(devs[*c.index].vendor_id == 0x10de);
        CHECK(std::string(c.how) == "only_discrete");
        CHECK_FALSE(c.ambiguous);
        CHECK(c.candidates == "0000:01:00.0");
    }
    // The knob still wins, even for the integrated GPU.
    std::vector<DeviceIdentity> devs = {rtx, igpu};
    GpuAChoice k = choose_gpu_a(devs, sys, "0000:79:00.0");
    REQUIRE(k.index.has_value());
    CHECK(*k.index == 1u);
    CHECK(std::string(k.how) == "knob");
    CHECK(choose_gpu_a(devs, sys, " 01:00.0 ").index == 0u);  // whitespace and the short form
    CHECK(choose_gpu_a(devs, sys, " \t").index == 0u);        // whitespace only is unset
}

TEST_CASE("policy: GPU A default, the reference rig (RX 9070 XT boot_vga + integrated AMD)") {
    std::vector<DeviceIdentity> devs = {fake_gpu("AMD Radeon RX 9070 XT (RADV GFX1201)", 0x1002, kDiscrete, 0x03),
                                        fake_gpu("AMD Ryzen 7 9800X3D (RADV RAPHAEL_MENDOCINO)", 0x1002, kIntegrated, 0x0e)};
    GpuAChoice c = choose_gpu_a(devs, {sysfs_gpu(0x03, true), sysfs_gpu(0x0e, false)}, "");
    CHECK(c.index == 0u);
    CHECK(std::string(c.how) == "only_discrete");
    CHECK_FALSE(c.ambiguous);
}

TEST_CASE("policy: GPU A default, two identical RX 9070 XT") {
    const DeviceIdentity c3 = fake_gpu("AMD Radeon RX 9070 XT (RADV GFX1201)", 0x1002, kDiscrete, 0x03);
    const DeviceIdentity ca = fake_gpu("AMD Radeon RX 9070 XT (RADV GFX1201)", 0x1002, kDiscrete, 0x0a);
    std::vector<DeviceIdentity> devs = {ca, c3};  // the ICD lists the higher address first
    // boot_vga among the candidates: that one, with a WARN.
    GpuAChoice b = choose_gpu_a(devs, {sysfs_gpu(0x03, false), sysfs_gpu(0x0a, true)}, "");
    CHECK(b.index == 0u);
    CHECK(std::string(b.how) == "boot_vga_discrete");
    CHECK(b.ambiguous);
    CHECK(b.candidates == "0000:0a:00.0,0000:03:00.0");
    b = choose_gpu_a(devs, {sysfs_gpu(0x03, true), sysfs_gpu(0x0a, false)}, "");
    CHECK(b.index == 1u);
    CHECK(std::string(b.how) == "boot_vga_discrete");
    // boot_vga elsewhere (an iGPU) or no sysfs: the lowest PCI address, not the first enumerated.
    devs.push_back(fake_gpu("AMD Ryzen iGPU", 0x1002, kIntegrated, 0x7c));
    for (const std::vector<PciGpu>& sys : {std::vector<PciGpu>{}, std::vector<PciGpu>{sysfs_gpu(0x03, false), sysfs_gpu(0x0a, false), sysfs_gpu(0x7c, true)}}) {
        GpuAChoice f = choose_gpu_a(devs, sys, "");
        CHECK(f.index == 1u);
        CHECK(std::string(f.how) == "first_discrete");
        CHECK(f.ambiguous);
    }
    // The knob settles it: no WARN.
    GpuAChoice k = choose_gpu_a(devs, {}, "0000:0a:00.0");
    CHECK(k.index == 0u);
    CHECK_FALSE(k.ambiguous);
}

// Ruling 53, the order shared with meat3 (meat3/core/baconator.py choose_a) and the kit (scripts/kit_gpus.sh gpu_a_bdf);
// tests/tools/test_pick_a_crosscheck.py feeds the same trees to all three. The cases here are the C++ side of it.
TEST_CASE("policy: GPU A default, ruling 53 (connected display, boot_vga, lowest address)") {
    const DeviceIdentity c3 = fake_gpu("AMD Radeon RX 9070 XT (RADV GFX1201)", 0x1002, kDiscrete, 0x03);
    const DeviceIdentity ca = fake_gpu("AMD Radeon RX 9070 XT (RADV GFX1201)", 0x1002, kDiscrete, 0x0a);
    const std::vector<DeviceIdentity> devs = {ca, c3};
    // Two identical cards, the monitor on the higher address, boot_vga on the lower: the monitor wins.
    GpuAChoice c = choose_gpu_a(devs, {sysfs_gpu(0x03, true), sysfs_gpu(0x0a, false, 0, 0x030000, 1)}, "");
    CHECK(c.index == 0u);
    CHECK(std::string(c.how) == "connected_display");
    CHECK_FALSE(c.ambiguous);
    CHECK(c.connectors == "0000:0a:00.0:1,0000:03:00.0:0");
    // Both with monitors: the most connectors; equal: boot_vga; equal and no boot_vga: the lowest address.
    c = choose_gpu_a(devs, {sysfs_gpu(0x03, true, 0, 0x030000, 1), sysfs_gpu(0x0a, false, 0, 0x030000, 2)}, "");
    CHECK(c.index == 0u);
    CHECK(std::string(c.how) == "connected_display");
    c = choose_gpu_a(devs, {sysfs_gpu(0x03, false, 0, 0x030000, 1), sysfs_gpu(0x0a, true, 0, 0x030000, 1)}, "");
    CHECK(c.index == 0u);
    CHECK(std::string(c.how) == "boot_vga_discrete");
    CHECK(c.ambiguous);
    c = choose_gpu_a(devs, {sysfs_gpu(0x03, false, 0, 0x030000, 1), sysfs_gpu(0x0a, false, 0, 0x030000, 1)}, "");
    CHECK(c.index == 1u);
    CHECK(std::string(c.how) == "first_discrete");
    CHECK(c.ambiguous);
    // Neither with a monitor: boot_vga, then the lowest address.
    c = choose_gpu_a(devs, {sysfs_gpu(0x03, false), sysfs_gpu(0x0a, true)}, "");
    CHECK(c.index == 0u);
    CHECK(std::string(c.how) == "boot_vga_discrete");
    c = choose_gpu_a(devs, {sysfs_gpu(0x03, false), sysfs_gpu(0x0a, false)}, "");
    CHECK(c.index == 1u);
    CHECK(std::string(c.how) == "first_discrete");
    // An integrated GPU with the only monitor and boot_vga, two discrete cards without: the integrated one never counts.
    std::vector<DeviceIdentity> three = devs;
    three.push_back(fake_gpu("AMD Ryzen iGPU", 0x1002, kIntegrated, 0x7c));
    c = choose_gpu_a(three, {sysfs_gpu(0x03, false), sysfs_gpu(0x0a, false), sysfs_gpu(0x7c, true, 0, 0x030000, 1)}, "");
    CHECK(c.index == 1u);
    CHECK(std::string(c.how) == "first_discrete");
    // The knob still wins over a monitor.
    c = choose_gpu_a(devs, {sysfs_gpu(0x03, false), sysfs_gpu(0x0a, false, 0, 0x030000, 3)}, "0000:03:00.0");
    CHECK(c.index == 1u);
    CHECK(std::string(c.how) == "knob");
}

TEST_CASE("policy: GPU A default, a laptop (Intel integrated boot_vga + NVIDIA 3D controller)") {
    std::vector<DeviceIdentity> devs = {fake_gpu("Intel(R) Graphics (RPL-P)", 0x8086, kIntegrated, 0x00, 0x02),
                                        fake_gpu("NVIDIA GeForce RTX 4060 Laptop GPU", 0x10de, kDiscrete, 0x01)};
    GpuAChoice c = choose_gpu_a(devs, {sysfs_gpu(0x00, true, 0x02), sysfs_gpu(0x01, false, 0, 0x030200)}, "");
    CHECK(c.index == 1u);
    CHECK(std::string(c.how) == "only_discrete");
}

TEST_CASE("policy: GPU A default, no discrete GPU") {
    // lavapipe only: no PCI information anywhere.
    GpuAChoice l = choose_gpu_a({lavapipe()}, {}, "");
    CHECK(l.index == 0u);
    CHECK(std::string(l.how) == "first");
    CHECK(l.candidates.empty());
    // An iGPU enumerated after lavapipe: the boot_vga device.
    std::vector<DeviceIdentity> devs = {lavapipe(), fake_gpu("Intel(R) Graphics", 0x8086, kIntegrated, 0x00, 0x02)};
    GpuAChoice b = choose_gpu_a(devs, {sysfs_gpu(0x00, true, 0x02)}, "");
    CHECK(b.index == 1u);
    CHECK(std::string(b.how) == "boot_vga");
    // boot_vga names a card Vulkan does not report: the first.
    CHECK(std::string(choose_gpu_a(devs, {sysfs_gpu(0x05, true)}, "").how) == "first");
}

TEST_CASE("policy: GPU A default, one card through two ICDs counts once") {
    DeviceIdentity radv = fake_gpu("AMD Radeon RX 9070 XT (RADV GFX1201)", 0x1002, kDiscrete, 0x03);
    DeviceIdentity amdvlk = fake_gpu("AMD Radeon RX 9070 XT", 0x1002, kDiscrete, 0x03);
    GpuAChoice c = choose_gpu_a({radv, amdvlk}, {}, "");
    CHECK(c.index == 0u);
    CHECK(std::string(c.how) == "only_discrete");
    CHECK_FALSE(c.ambiguous);
    // Without PCI information two discrete devices are two candidates, in enumeration order.
    radv.has_pci = amdvlk.has_pci = false;
    GpuAChoice n = choose_gpu_a({radv, amdvlk}, {}, "");
    CHECK(n.index == 0u);
    CHECK(std::string(n.how) == "first_discrete");
    CHECK(n.candidates == "#0,#1");
}
