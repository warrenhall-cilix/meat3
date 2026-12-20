// The pure decisions of the layer against one NVIDIA RTX 5080 on the proprietary Linux driver, A and B being two devices of the
// one card (WDB_TEST_SAME_DEVICE=1), as on the owner's CachyOS machine (docs/stage2b/background/nvidia-one-card.md).
//
// Source of the fixture: vulkan.gpuinfo.org report 52376 ("NVIDIA GeForce RTX 5080", driver 615.78.8.0, driverInfo
// "615.78.08", api 1.4.351, Gentoo x86_64; fetched 2026-11-18 as displayreport.php?id=52376 and api/v3/getprofile.php?id=52376).
// Verified from it: vendor 0x10de, device 0x2c02, driverID NVIDIA_PROPRIETARY, PCI 0000:01:00.0, DRM primary 226:0 / render
// 226:128, minImportedHostPointerAlignment 4096, bufferDeviceAddressCaptureReplay true, the six queue families and the two heaps
// with their types per heap (heap 0, 17094934528 bytes, DEVICE_LOCAL: DL and DL|HV|HC; heap 1, 50408137728 bytes: none, HV|HC,
// HV|HC|HCH). The report lists the types per heap, not their global indices: the order below (0 none/h1, 1 DL/h0, 2 HV|HC/h1,
// 3 HV|HC|HCH/h1, 4 DL|HV|HC/h0) is NVIDIA's usual Linux layout, an expectation. The tests that depend on an index say so.
#include "doctest/doctest.h"

#include <string>
#include <vector>

#include "layer/mirror/afr_own_queue.h"
#include "layer/mirror/icd.h"
#include "layer/mirror/memory.h"
#include "layer/mirror/topology.h"
#include "layer/mirror/xfer_logic.h"

using namespace wdb;
using namespace wdb::mirror;

namespace {

constexpr VkMemoryPropertyFlags DL = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, HV = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
                                HC = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, HCH = VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
constexpr VkQueueFlags G = VK_QUEUE_GRAPHICS_BIT, C = VK_QUEUE_COMPUTE_BIT, T = VK_QUEUE_TRANSFER_BIT, S = VK_QUEUE_SPARSE_BINDING_BIT;
constexpr VkQueueFlags kDecode = 0x20, kEncode = 0x40, kOpticalFlow = 0x100;  // VIDEO_DECODE/ENCODE_KHR, OPTICAL_FLOW_NV

// driverVersion 615.78.8.0 in NVIDIA's 10.8.8.6 packing.
constexpr uint32_t kNvDriverVersion = (615u << 22) | (78u << 14) | (8u << 6);

VkPhysicalDeviceMemoryProperties rtx5080_mem() {
    VkPhysicalDeviceMemoryProperties mp{};
    const VkMemoryType types[] = {{0, 1}, {DL, 0}, {HV | HC, 1}, {HV | HC | HCH, 1}, {DL | HV | HC, 0}};
    for (const VkMemoryType& t : types) mp.memoryTypes[mp.memoryTypeCount++] = t;
    mp.memoryHeaps[0] = {17094934528ull, VK_MEMORY_HEAP_DEVICE_LOCAL_BIT};
    mp.memoryHeaps[1] = {50408137728ull, 0};
    mp.memoryHeapCount = 2;
    return mp;
}

// Queue families as reported: 0 GCTS x16, 1 TS x2, 2 CTS x8, 3 TS+decode x2, 4 TS+encode x2, 5 TS+optical flow x1. Unlike RADV,
// NVIDIA's video and optical-flow families also carry TRANSFER.
const std::vector<afr::ownq::Family> kRtx5080Families = {{G | C | T | S, 16}, {T | S, 2},           {C | T | S, 8},
                                                         {T | S | kDecode, 2}, {T | S | kEncode, 2}, {T | S | kOpticalFlow, 1}};

DeviceIdentity rtx5080(const char* name = "NVIDIA GeForce RTX 5080") {
    DeviceIdentity d;
    d.name = name;
    d.vendor_id = 0x10de;
    d.device_id = 0x2c02;
    d.driver_version = kNvDriverVersion;
    d.api_version = VK_MAKE_API_VERSION(0, 1, 4, 351);
    d.device_type = VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;
    d.has_driver = true;
    d.driver_id = static_cast<uint32_t>(VK_DRIVER_ID_NVIDIA_PROPRIETARY);
    d.driver_name = "NVIDIA";
    d.driver_info = "615.78.08";
    d.has_id = true;
    const uint8_t dev_uuid[16] = {83, 192, 78, 26, 186, 147, 129, 249, 144, 31, 39, 64, 51, 29, 150, 141};
    const uint8_t drv_uuid[16] = {173, 99, 37, 16, 138, 102, 88, 200, 170, 12, 159, 253, 63, 111, 151, 254};
    for (size_t i = 0; i < 16; ++i) d.device_uuid[i] = dev_uuid[i], d.driver_uuid[i] = drv_uuid[i];
    d.has_pci = true;
    d.bdf = {0, 1, 0, 0};
    d.has_drm = true;
    d.drm_has_primary = d.drm_has_render = true;
    d.drm_primary_major = 226;
    d.drm_primary_minor = 0;
    d.drm_render_major = 226;
    d.drm_render_minor = 128;
    const VkPhysicalDeviceMemoryProperties mp = rtx5080_mem();
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) d.mem_types.push_back({mp.memoryTypes[i].propertyFlags, mp.memoryTypes[i].heapIndex});
    for (uint32_t i = 0; i < mp.memoryHeapCount; ++i) d.heaps.push_back({mp.memoryHeaps[i].size, mp.memoryHeaps[i].flags});
    d.limits = {{"nonCoherentAtomSize", 64}, {"bufferImageGranularity", 1024}};
    return d;
}

}  // namespace

TEST_CASE("nvidia: driverVersion is decoded with NVIDIA's packing, Mesa's with VK_MAKE_VERSION") {
    const uint32_t nv = static_cast<uint32_t>(VK_DRIVER_ID_NVIDIA_PROPRIETARY);
    CHECK(driver_version_string(0x10de, true, nv, kNvDriverVersion) == "615.78.8.0");  // gpuinfo 52376 shows 615.78.8.0
    CHECK(driver_version_string(0x10de, false, 0, kNvDriverVersion) == "615.78.8.0");  // no driver properties: by vendor
    // RADV on the RX 9070 XT (facts.md: driverVersion=0x6802004, "Mesa 26.2.4-arch1.1").
    CHECK(driver_version_string(0x1002, true, static_cast<uint32_t>(VK_DRIVER_ID_MESA_RADV), 0x6802004) == "26.2.4");
    // NVK (Mesa) on an NVIDIA card packs like Mesa, not like NVIDIA's driver.
    CHECK(driver_version_string(0x10de, true, static_cast<uint32_t>(VK_DRIVER_ID_MESA_NVK), VK_MAKE_VERSION(26, 2, 4)) == "26.2.4");
}

TEST_CASE("nvidia: the ICD, and B on the same card by its PCI address") {
    const DeviceIdentity a = rtx5080();
    // The driver ships two objects that can act as the Vulkan ICD (libGLX_nvidia.so.0 named by nvidia_icd.json, and
    // libEGL_nvidia.so.0); a process that has loaded both offers the same device twice. Either is A's driver; the first wins.
    IcdRecord glx{"/usr/lib/libGLX_nvidia.so.0", "", 7, {rtx5080()}};
    IcdRecord egl{"/usr/lib/libEGL_nvidia.so.0", "", 7, {rtx5080()}};
    IcdRecord lvp{"/usr/lib/libvulkan_lvp.so", "", 7, {}};
    DeviceIdentity cpu;
    cpu.vendor_id = 0x10005;
    cpu.has_driver = true;
    cpu.driver_id = static_cast<uint32_t>(VK_DRIVER_ID_MESA_LLVMPIPE);
    lvp.devices.push_back(cpu);
    const IcdSelection s = select_icd({lvp, glx, egl}, a);
    REQUIRE(s.status.ok());
    CHECK(s.icd == 1);
    CHECK(s.how == "bdf");

    const BSelection b = select_b(glx.devices, a, "", true);
    REQUIRE(b.status.ok());
    CHECK(b.how == "same-device-bdf");
    CHECK(same_physical_device(a, glx.devices[b.device]));
    CHECK(compare_identity(a, glx.devices[b.device]) == "ok");
    CHECK(select_b(glx.devices, a, "0000:01:00.0", true).how == "bdf");
    // WDB_GPU_B naming A without WDB_TEST_SAME_DEVICE: refused (never one card twice by accident)
    CHECK(select_b(glx.devices, a, "0000:01:00.0", false).status.code == IcdError::NoSecondDevice);
    // Without WDB_TEST_SAME_DEVICE one card has no B.
    CHECK(select_b(glx.devices, a, "", false).status.code == IcdError::NoSecondDevice);
}

TEST_CASE("nvidia: memory classes (only the one HOST_CACHED type is readback)") {
    const VkPhysicalDeviceMemoryProperties mp = rtx5080_mem();
    const MemClass want[] = {MemClass::Device, MemClass::Device, MemClass::Upload, MemClass::Readback, MemClass::Upload};
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
        CAPTURE(i);
        const MemClassification c = classify_mem(mp.memoryTypes[i].propertyFlags, {});
        CHECK(c.cls == want[i]);
        CHECK_FALSE(c.reclassified);
    }
    // A type with no property flags at all (NVIDIA's type on the system heap) is not host visible: nothing to copy.
    CHECK_FALSE(decide_alloc(0, false, HostRung::Dmabuf).host_visible);
    // ReBAR (DL|HV|HC, the whole 16 GiB heap) is upload like RADV's types 3 and 4: shared without, shadowed with an address.
    CHECK(decide_alloc(DL | HV | HC, false, HostRung::Hostptr).shared());
    CHECK(decide_alloc(DL | HV | HC, true, HostRung::Hostptr).shadowed());
    // The readback type is mapped from A; it is the only AFR host-read destination and the only cached source (AFR.md 16).
    CHECK(decide_alloc(HV | HC | HCH, false, HostRung::Dmabuf).readback);
    CHECK(afr_host_read(MemClass::Readback, false, true));
    CHECK_FALSE(afr_host_read(MemClass::Upload, false, false));
    // WDB_HIDE_REBAR=1 strips the host bits of type 4 only (the expected index of DL|HV|HC).
    VkPhysicalDeviceMemoryProperties h = mp;
    CHECK(hide_rebar(&h) == 1);
    CHECK(h.memoryTypes[4].propertyFlags == DL);
    // Same-device budget: both heaps halved.
    VkPhysicalDeviceMemoryProperties b = mp;
    scale_heaps(&b, default_budget_pct(true));
    CHECK(b.memoryHeaps[0].size == 8547467264ull);
    CHECK(b.memoryHeaps[1].size == 25204068864ull);
}

TEST_CASE("nvidia: transport memory-type picks (indices as in the expected order)") {
    using namespace wdb::mirror::xfer;
    const VkPhysicalDeviceMemoryProperties mp = rtx5080_mem();
    const uint32_t all = ~0u;
    CHECK(pick_export_type(mp, all, ExportMem::Cached) == 3);
    CHECK(pick_export_type(mp, all, ExportMem::Wc) == 2);
    CHECK(pick_hostptr_type(mp, all) == 3);
    CHECK(pick_staging_type(mp, all, true) == 3);   // producer: HOST_CACHED
    CHECK(pick_staging_type(mp, all, false) == 2);  // consumer: the first HOST_COHERENT type, system memory (not ReBAR)
    CHECK(pick_import_type(mp, all, HV | HC | HCH) == 3);
    // An import whose bits lack the exporter's exact flags takes the host-visible type sharing the most of them, never the
    // flagless type 0: on the RTX 5080 (615.78) a dma-buf import into type 0 fails with OUT_OF_DEVICE_MEMORY and can break every
    // later allocation of the process (nv-dbg-xfer, measured). The driver reports bits 0x9 (types 0 and 3) for a system-memory
    // dma-buf; the write-combined export (type 2) then imports into type 3.
    CHECK(pick_import_type(mp, (1u << 0) | (1u << 2), HV | HC | HCH) == 2);
    CHECK(pick_import_type(mp, 0x9u, HV | HC | HCH) == 3);
    CHECK(pick_import_type(mp, 0x9u, HV | HC) == 3);
    CHECK(pick_import_type(mp, 0x1u, HV | HC) == UINT32_MAX);
    // The mirror host rung (memory.cpp alloc_dmabuf) uses the same rule with B's type of the application's index preferred:
    // a write-combined upload (type 2) lands on type 3, never type 0.
    CHECK(pick_import_type(mp, 0x9u, HV | HC, 2) == 3);
    CHECK(pick_import_type(mp, 0x9u, HV | HC | HCH, 3) == 3);
    CHECK(pick_import_type(mp, 0x9u, HV | HC, 0) == 3);
    CHECK(host_align(4096, 4096, 4096) == 4096);  // minImportedHostPointerAlignment 4096 on both sides
}

TEST_CASE("nvidia: the layer's own present queue among six families") {
    namespace ownq = wdb::mirror::afr::ownq;
    using ownq::Knob;
    using ownq::How;
    using ownq::Choice;
    using ownq::choose;
    const float prio[16] = {1.0f};
    auto qi = [&](uint32_t f, uint32_t n) { return VkDeviceQueueCreateInfo{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, f, n, prio}; };
    auto pick = [&](Knob k, const std::vector<VkDeviceQueueCreateInfo>& app, bool test = false) {
        return choose(k, ownq::Driver::NvidiaProprietary, true, test, kRtx5080Families.data(), static_cast<uint32_t>(kRtx5080Families.size()), app.data(),
                      static_cast<uint32_t>(app.size()));
    };
    SUBCASE("a game on family 0: the compute family 2, never a video or optical-flow family") {
        const Choice c = pick(Knob::Own, {qi(0, 1)});
        REQUIRE(c.own);
        CHECK(c.family == 2);
        CHECK(c.how == How::NewInfo);
        CHECK(c.present_family == 0);
    }
    SUBCASE("DXVK-like: graphics plus the dedicated transfer family 1: still family 2") {
        const Choice c = pick(Knob::Own, {qi(0, 1), qi(1, 1)});
        CHECK(c.family == 2);
        CHECK(c.how == How::NewInfo);
    }
    SUBCASE("vkd3d-proton-like: several family 0 queues and every compute queue: family 2 shared") {
        const Choice c = pick(Knob::Own, {qi(0, 4), qi(2, 8)});
        CHECK(c.family == 2);
        CHECK(c.how == How::Shared);
        CHECK(c.index == 7);
    }
    SUBCASE("the same-family stand-in: a second queue of family 0 exists, so it is not shared") {
        const Choice c = pick(Knob::Own, {qi(0, 1)}, true);
        REQUIRE(c.own);
        CHECK(c.family == 0);
        CHECK(c.how == How::ExtraIndex);
        CHECK(c.index == 1);
    }
    SUBCASE("auto stays app on NVIDIA's proprietary driver (ruling 46: measured serialised)") {
        const Choice c = pick(Knob::Auto, {qi(0, 1)});
        CHECK_FALSE(c.own);
        CHECK(std::string(c.why) == "auto_nvidia_serialised");
    }
}

TEST_CASE("nvidia: topology on one card (the replay probe decides; the amdgpu fd heuristic does not apply)") {
    const DeviceIdentity a = rtx5080();
    CHECK_FALSE(drm_dedup_driver(&a));
    // Whatever B's bring-up did to /dev/dri, it proves nothing about NVIDIA's address spaces.
    CHECK(drm_heuristic(true, true, 0, false) == Tri::Unknown);
    CHECK(drm_heuristic(true, true, 1, false) == Tri::Unknown);

    ProbeInput in;
    in.a_id = &a;
    in.b_id = &a;
    in.app_bda = true;
    in.new_render_fds = 1;  // the case that used to read as "isolated" without a replay

    SUBCASE("replay not run (an API 1.0 application): unknown, so shared; no false isolation from the fd count") {
        TopologyReport r;
        decide_report(in, &r);
        CHECK(r.drm_heur == Tri::Unknown);
        CHECK(r.caps.vm_isolated == Tri::Unknown);
        CHECK(r.topology == Topology::SameShared);
        CHECK(r.basis == "none");
        CHECK_FALSE(r.conflict);
        CHECK(r.caps.b_exec == BExec::RecordOnly);
    }
    SUBCASE("B replays A's capture address (each VkDevice its own GPU address space): SameIso, B executes BDA work") {
        TopologyReport r;
        r.replay = ProbeResult{true, Tri::Yes, VK_SUCCESS, ""};
        r.dmabuf = ProbeResult{true, Tri::No, VK_ERROR_INVALID_EXTERNAL_HANDLE, ""};
        r.hostptr = ProbeResult{true, Tri::Yes, VK_SUCCESS, ""};
        decide_report(in, &r);
        CHECK(r.topology == Topology::SameIso);
        CHECK(r.basis == "replay");
        CHECK_FALSE(r.conflict);
        CHECK(r.caps.b_exec == BExec::Full);
        CHECK(r.caps.host_rung == HostRung::Hostptr);
        CHECK_FALSE(r.lavapipe);
    }
    SUBCASE("B cannot take A's address (one shared address space): SameShared, record_only, direct_a, as on RADV") {
        TopologyReport r;
        r.replay = ProbeResult{true, Tri::No, VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS, ""};
        decide_report(in, &r);
        CHECK(r.topology == Topology::SameShared);
        CHECK(r.caps.b_exec == BExec::RecordOnly);
        CHECK(r.caps.host_rung == HostRung::DirectA);
        CHECK_FALSE(r.conflict);
    }
    SUBCASE("WDB_TEST_ISOLATE=got on NVIDIA: no amdgpu slot, so the fallback forces record_only even over a replay yes") {
        TopologyReport r;
        r.replay = ProbeResult{true, Tri::Yes, VK_SUCCESS, ""};
        ProbeInput iso = in;
        iso.iso.state = IsoState::Ran;
        iso.iso.fail = IsoFail::NoSlot;
        decide_report(iso, &r);
        CHECK(r.iso.fail == IsoFail::NoSlot);
        CHECK(r.caps.b_exec == BExec::RecordOnly);
        CHECK(r.topology == Topology::SameIso);  // the probes' topology stays; only b_exec falls back
    }
}

TEST_CASE("nvidia: the amdgpu heuristic is unchanged for AMD") {
    DeviceIdentity radv;
    radv.vendor_id = 0x1002;
    CHECK(drm_dedup_driver(&radv));
    CHECK_FALSE(drm_dedup_driver(nullptr));
    CHECK(drm_heuristic(true, true, 0, true) == Tri::No);
    CHECK(drm_heuristic(true, true, 1, true) == Tri::Yes);
}
