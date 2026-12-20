#include "doctest/doctest.h"

#include <cstring>

#include "layer/mirror/icd.h"

using namespace wdb;
using namespace wdb::mirror;

namespace {

DeviceIdentity dev(uint32_t vendor, uint32_t device, uint32_t drv_id, uint8_t drv_uuid, uint8_t dev_uuid, int bus = -1) {
    DeviceIdentity d;
    d.name = "gpu";
    d.vendor_id = vendor;
    d.device_id = device;
    d.driver_version = 100;
    d.has_driver = true;
    d.driver_id = drv_id;
    d.has_id = true;
    d.driver_uuid.fill(drv_uuid);
    d.device_uuid.fill(dev_uuid);
    if (bus >= 0) {
        d.has_pci = true;
        d.bdf = {0, bus, 0, 0};
    }
    d.mem_types = {{1, 0}, {6, 1}};
    d.heaps = {{1000, 1}, {2000, 0}};
    d.limits = {{"maxImageDimension2D", 16384}, {"maxPushConstantsSize", 256}};
    return d;
}

IcdRecord rec(const char* path, std::vector<DeviceIdentity> devs) {
    IcdRecord r;
    r.path = path;
    r.iface = 7;
    r.devices = std::move(devs);
    return r;
}

}  // namespace

TEST_CASE("icd: select_icd picks the ICD that enumerates A") {
    DeviceIdentity a = dev(0x1002, 0x73bf, 1, 0xaa, 0x01, 3);
    std::vector<IcdRecord> icds = {rec("/lib/libvulkan_lvp.so", {dev(0x10005, 0, 13, 0xcc, 0x77)}),
                                   rec("/lib/libvulkan_radeon.so", {dev(0x1002, 0x73bf, 1, 0xaa, 0x01, 3), dev(0x1002, 0x73bf, 1, 0xaa, 0x02, 4)})};
    IcdSelection s = select_icd(icds, a);
    REQUIRE(s.status.ok());
    CHECK(s.icd == 1);
    CHECK(s.device == 0);
    CHECK(s.how == "bdf");
}

TEST_CASE("icd: select_icd needs the driver to match") {
    DeviceIdentity a = dev(0x1002, 0x73bf, 1, 0xaa, 0x01);
    std::vector<IcdRecord> icds = {rec("/lib/lvp.so", {dev(0x10005, 0, 13, 0xcc, 0x77)}),
                                   rec("/lib/other.so", {dev(0x1002, 0x73bf, 1, 0xbb, 0x01)})};  // driverUUID differs
    IcdSelection s = select_icd(icds, a);
    CHECK(s.status.code == IcdError::NoMatchingIcd);
    CHECK(s.status.detail.find("/lib/lvp.so") != std::string::npos);
    CHECK(select_icd({}, a).status.code == IcdError::NoMatchingIcd);
}

TEST_CASE("icd: select_icd prefers an ICD that enumerates A over one that only shares the driver") {
    DeviceIdentity a = dev(0x1002, 0x73bf, 1, 0xaa, 0x05);
    std::vector<IcdRecord> icds = {rec("/lib/first.so", {dev(0x1002, 0x73bf, 1, 0xaa, 0x09)}),  // same driver, not A
                                   rec("/lib/second.so", {dev(0x1002, 0x73bf, 1, 0xaa, 0x05)})};
    IcdSelection s = select_icd(icds, a);
    REQUIRE(s.status.ok());
    CHECK(s.icd == 1);
    CHECK(s.how == "deviceUUID");
    // Only the driver-sharing ICD is available: accepted, flagged "driver".
    s = select_icd({icds[0]}, a);
    REQUIRE(s.status.ok());
    CHECK(s.how == "driver");
}

TEST_CASE("icd: select_b by BDF") {
    DeviceIdentity a = dev(0x1002, 1, 1, 0xaa, 0x01, 3);
    std::vector<DeviceIdentity> v = {dev(0x1002, 1, 1, 0xaa, 0x01, 3), dev(0x1002, 1, 1, 0xaa, 0x02, 4)};
    BSelection b = select_b(v, a, "0000:04:00.0", false);
    REQUIRE(b.status.ok());
    CHECK(b.device == 1);
    CHECK(b.how == "bdf");
    // WDB_GPU_B wins over same-device mode.
    CHECK(select_b(v, a, "04:00.0", true).device == 1);
    CHECK(select_b(v, a, "0000:09:00.0", false).status.code == IcdError::GpuBNotFound);
    CHECK(select_b(v, a, "bogus", false).status.code == IcdError::BadGpuBSpec);
    CHECK(select_b(v, a, "03:20.0", false).status.code == IcdError::BadGpuBSpec);
}

TEST_CASE("icd: select_b without PCI info and a BDF request") {
    DeviceIdentity a = dev(0x10005, 0, 13, 0xcc, 0x77);
    std::vector<DeviceIdentity> v = {a};
    BSelection b = select_b(v, a, "0000:03:00.0", false);
    CHECK(b.status.code == IcdError::GpuBNotFound);
    CHECK(b.status.detail.find("PCI") != std::string::npos);
}

TEST_CASE("icd: select_b same-device mode") {
    DeviceIdentity a = dev(0x1002, 1, 1, 0xaa, 0x02, 4);
    std::vector<DeviceIdentity> v = {dev(0x1002, 1, 1, 0xaa, 0x01, 3), dev(0x1002, 1, 1, 0xaa, 0x02, 4)};
    BSelection b = select_b(v, a, "", true);
    REQUIRE(b.status.ok());
    CHECK(b.device == 1);
    CHECK(b.how == "same-device-bdf");
    // No PCI info (lavapipe): by deviceUUID.
    DeviceIdentity l = dev(0x10005, 0, 13, 0xcc, 0x77);
    b = select_b({l}, l, "", true);
    REQUIRE(b.status.ok());
    CHECK(b.how == "same-device-uuid");
    // A is not enumerated by the ICD.
    CHECK(select_b({dev(0x1002, 1, 1, 0xaa, 0x01, 3)}, a, "", true).status.code == IcdError::NoSecondDevice);
}

TEST_CASE("icd: select_b rule picks the first other identical device") {
    DeviceIdentity a = dev(0x1002, 1, 1, 0xaa, 0x01, 3);
    DeviceIdentity other_model = dev(0x1002, 2, 1, 0xaa, 0x03, 5);
    std::vector<DeviceIdentity> v = {a, other_model, dev(0x1002, 1, 1, 0xaa, 0x02, 4)};
    BSelection b = select_b(v, a, "", false);
    REQUIRE(b.status.ok());
    CHECK(b.device == 2);
    CHECK(b.how == "rule");
    CHECK(select_b({a, other_model}, a, "", false).status.code == IcdError::NoSecondDevice);
    CHECK(select_b({a}, a, "", false).status.code == IcdError::NoSecondDevice);
}

TEST_CASE("icd: select_b on two identical cards (one name, one ID, distinct PCI address and deviceUUID)") {
    // RADV's deviceUUID is the PCI address (ac_compute_device_uuid: domain, bus, dev, func), so two identical cards differ there too.
    DeviceIdentity c3 = dev(0x1002, 0x7550, 3, 0xaa, 0x03, 3);
    DeviceIdentity ca = dev(0x1002, 0x7550, 3, 0xaa, 0x0a, 0x0a);
    DeviceIdentity igpu = dev(0x1002, 0x13c0, 3, 0xaa, 0x7c, 0x7c);
    // Either order, iGPU anywhere: B is the other card, never A, never the iGPU.
    for (const DeviceIdentity& a : {c3, ca}) {
        const DeviceIdentity& other = a.bdf == c3.bdf ? ca : c3;
        for (const std::vector<DeviceIdentity>& v : {std::vector<DeviceIdentity>{c3, ca, igpu}, std::vector<DeviceIdentity>{igpu, ca, c3},
                                                     std::vector<DeviceIdentity>{ca, igpu, c3}}) {
            BSelection b = select_b(v, a, "", false);
            REQUIRE(b.status.ok());
            CHECK(b.how == "rule");
            CHECK(v[b.device].bdf == other.bdf);
            CHECK_FALSE(same_physical_device(a, v[b.device]));
        }
    }
    // Without PCI information the deviceUUID tells them apart; the name and IDs never do.
    DeviceIdentity n3 = c3, na = ca;
    n3.has_pci = na.has_pci = false;
    BSelection u = select_b({n3, na}, n3, "", false);
    REQUIRE(u.status.ok());
    CHECK(u.device == 1);
    // One card in the private instance (the other hidden or gone): refuse, never A twice.
    CHECK(select_b({c3, igpu}, c3, "", false).status.code == IcdError::NoSecondDevice);
    // WDB_GPU_B naming A itself: refused unless WDB_TEST_SAME_DEVICE=1 asks for one card as both.
    BSelection self = select_b({c3, ca}, c3, "0000:03:00.0", false);
    CHECK(self.status.code == IcdError::NoSecondDevice);
    CHECK(self.status.detail.find("names device A itself") != std::string::npos);
    BSelection same = select_b({c3, ca}, c3, "0000:03:00.0", true);
    REQUIRE(same.status.ok());
    CHECK(same.device == 0);
    // WDB_GPU_B naming the other card, A being the higher address (WDB_GPU_A = the card without the monitor): fine.
    BSelection other = select_b({c3, ca}, ca, "03:00.0", false);
    REQUIRE(other.status.ok());
    CHECK(other.device == 0);
    // The two are the same model: the identity gate passes (bit-exact verification expected).
    CHECK(compare_identity(c3, ca, nullptr) == "ok");
}

TEST_CASE("icd: compare_identity") {
    DeviceIdentity a = dev(0x1002, 1, 1, 0xaa, 0x01, 3);
    DeviceIdentity b = dev(0x1002, 1, 1, 0xaa, 0x02, 4);  // another card of the same model: matches
    CHECK(compare_identity(a, b) == "ok");
    CHECK(same_physical_device(a, a));
    CHECK_FALSE(same_physical_device(a, b));

    DeviceIdentity c = b;
    c.device_id = 7;
    c.driver_version = 101;
    c.driver_uuid.fill(0x55);
    std::string r = compare_identity(a, c);
    CHECK(r.find("deviceID") != std::string::npos);
    CHECK(r.find("driverVersion") != std::string::npos);
    CHECK(r.find("driverUUID") != std::string::npos);
    CHECK(r.find(' ') == std::string::npos);

    c = b;
    c.mem_types[1].flags = 7;
    c.heaps[0].size = 5;
    r = compare_identity(a, c);
    CHECK(r.find("memtype1") != std::string::npos);
    CHECK(r.find("memheap0") != std::string::npos);
    c = b;
    c.mem_types.pop_back();
    CHECK(compare_identity(a, c).find("memory(types=2/1") != std::string::npos);
    c = b;
    c.limits[1].value = 128;
    CHECK(compare_identity(a, c).find("limit:maxPushConstantsSize(256!=128)") != std::string::npos);
}

TEST_CASE("icd: compare_identity tolerates small heap size differences and still refuses layout differences") {
    DeviceIdentity a = dev(0x1002, 0x7550, 1, 0xaa, 0x01, 3);
    // An RX 9070 XT pair: 16 GiB VRAM heap, GTT heap from system RAM.
    a.heaps = {{16ull << 30, 1}, {31ull << 30, 0}};
    DeviceIdentity b = dev(0x1002, 0x7550, 1, 0xaa, 0x02, 4);
    b.heaps = a.heaps;
    b.heaps[0].size -= 64ull << 20;  // 64 MiB less VRAM reported on B: 0.4 %
    b.heaps[1].size += 4096;
    std::string tol;
    CHECK(compare_identity(a, b, &tol) == "ok");
    CHECK(tol.find("memheap0_size(") != std::string::npos);
    CHECK(tol.find("memheap1_size(") != std::string::npos);
    CHECK(tol.find(' ') == std::string::npos);
    CHECK(compare_identity(a, a, &tol) == "ok");
    CHECK(tol.empty());

    // Beyond the margin: refused.
    b.heaps[0].size = a.heaps[0].size / 2;
    std::string r = compare_identity(a, b, &tol);
    CHECK(r == "memheap0");
    CHECK(identity_diff_is_memory_only(r));
    // Heap flags differ: refused whatever the size.
    b.heaps = a.heaps;
    b.heaps[0].flags = 0;
    CHECK(compare_identity(a, b) == "memheap0");
    // One card with a 256 MiB BAR: RADV exposes an extra visible-VRAM heap and more types -> refused, memory only.
    b = dev(0x1002, 0x7550, 1, 0xaa, 0x02, 4);
    b.heaps = {{(16ull << 30) - (256ull << 20), 1}, {31ull << 30, 0}, {256ull << 20, 1}};
    b.mem_types.push_back({7, 2});
    r = compare_identity(a, b);
    CHECK(r.find("memory(types=2/3,heaps=2/3)") != std::string::npos);
    CHECK(identity_diff_is_memory_only(r));
    // Memory type flags differ: refused.
    b = dev(0x1002, 0x7550, 1, 0xaa, 0x02, 4);
    b.heaps = a.heaps;
    b.mem_types[0].flags = 7;
    CHECK(compare_identity(a, b) == "memtype0");
    // A non-memory difference is not "memory only".
    CHECK_FALSE(identity_diff_is_memory_only("memheap0,limit:maxPushConstantsSize(256!=128)"));
    CHECK_FALSE(identity_diff_is_memory_only("deviceID(0x1!=0x2)"));
    CHECK_FALSE(identity_diff_is_memory_only("ok"));
    CHECK(heap_size_tolerated(1000, 980));
    CHECK_FALSE(heap_size_tolerated(1000, 979));
}

TEST_CASE("icd: instance extension filtering") {
    CHECK(is_wsi_instance_extension("VK_KHR_surface"));
    CHECK(is_wsi_instance_extension("VK_KHR_xcb_surface"));
    CHECK(is_wsi_instance_extension("VK_EXT_swapchain_colorspace"));
    CHECK(is_wsi_instance_extension("VK_KHR_wayland_surface"));
    CHECK_FALSE(is_wsi_instance_extension("VK_KHR_get_physical_device_properties2"));
    CHECK_FALSE(is_wsi_instance_extension("VK_EXT_debug_utils"));
    std::vector<std::string> app = {"VK_KHR_surface", "VK_KHR_get_physical_device_properties2", "VK_EXT_debug_utils",
                                    "VK_KHR_get_physical_device_properties2", "VK_KHR_external_memory_capabilities"};
    std::vector<std::string> icd = {"VK_KHR_surface", "VK_KHR_get_physical_device_properties2", "VK_KHR_external_memory_capabilities"};
    auto out = filter_instance_extensions(app, icd);
    REQUIRE(out.size() == 2);
    CHECK(out[0] == "VK_KHR_get_physical_device_properties2");
    CHECK(out[1] == "VK_KHR_external_memory_capabilities");
}

TEST_CASE("icd: parse_build_id from an ELF note") {
    uint8_t n[36] = {};
    uint32_t hdr[3] = {4, 8, 3};
    std::memcpy(n, hdr, 12);
    std::memcpy(n + 12, "GNU", 4);
    for (uint8_t i = 0; i < 8; ++i) n[16 + i] = static_cast<uint8_t>(0xa0 + i);
    CHECK(parse_build_id(n, 24) == "a0a1a2a3a4a5a6a7");
    // Another note first, then the build-id.
    uint8_t m[60] = {};
    uint32_t h1[3] = {4, 4, 1};
    std::memcpy(m, h1, 12);
    std::memcpy(m + 12, "ABI", 4);
    std::memcpy(m + 20, n, 24);
    CHECK(parse_build_id(m, 44) == "a0a1a2a3a4a5a6a7");
    CHECK(parse_build_id(n, 20) == "");  // truncated
    CHECK(parse_build_id(n, 0) == "");
}

TEST_CASE("icd: isolation mode, error names, mem flags, fd delta") {
    CHECK(parse_isolation("") == IsolationMode::None);
    CHECK(parse_isolation("NONE") == IsolationMode::None);
    CHECK(parse_isolation("dlmopen") == IsolationMode::Dlmopen);
    CHECK_FALSE(parse_isolation("chroot"));
    CHECK(std::string(to_string(IcdError::IdentityMismatch)) == "identity_mismatch");
    CHECK(format_mem_flags(0) == "-");
    CHECK(format_mem_flags(VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) == "DL|HV");
    std::vector<RenderFd> before = {{3, "/dev/dri/renderD128"}};
    std::vector<RenderFd> after = {{3, "/dev/dri/renderD128"}, {9, "/dev/dri/renderD128"}};
    CHECK(count_new_fds(before, after) == 1);
    CHECK(count_new_fds(after, after) == 0);
}

TEST_CASE("icd: dlmopen isolation is not implemented") {
    IcdConfig cfg;
    cfg.isolation = IsolationMode::Dlmopen;
    IcdBringup out;
    IcdStatus s = bring_up_icd(cfg, ADevice{}, AppView{}, &out);
    CHECK(s.code == IcdError::NotImplemented);
    CHECK_FALSE(out.valid);
}

TEST_CASE("icd: prepare_icd_dispatchable replaces the loader magic") {
    void* obj[2] = {reinterpret_cast<void*>(uintptr_t{0x01CDC0DE}), nullptr};
    CHECK_FALSE(is_icd_dispatchable_prepared(obj));
    prepare_icd_dispatchable(obj);
    CHECK(is_icd_dispatchable_prepared(obj));
    CHECK(obj[0] != nullptr);
    CHECK(reinterpret_cast<uintptr_t>(obj[0]) != uintptr_t{0x01CDC0DE});
}

// ---- abandoned B (invariant 22, teardown) -----------------------------------------------------------------------------------

namespace {
int g_destroy_instance_calls = 0;
VKAPI_ATTR void VKAPI_CALL fake_destroy_instance(VkInstance, const VkAllocationCallbacks*) { ++g_destroy_instance_calls; }
VkInstance fake_instance(uintptr_t v) { return reinterpret_cast<VkInstance>(v); }
}  // namespace

TEST_CASE("icd: tear_down_icd keeps the private instance of an abandoned B and destroys any other") {
    g_destroy_instance_calls = 0;
    IcdBringup kept;
    kept.valid = true;
    kept.instance = fake_instance(0x1000);
    kept.itab.DestroyInstance = &fake_destroy_instance;
    IcdBringup other = kept;
    other.instance = fake_instance(0x2000);

    IcdDevice d;
    d.device = reinterpret_cast<VkDevice>(uintptr_t{0x3000});
    d.instance = kept.instance;
    CHECK_FALSE(icd_instance_abandoned(kept.instance));
    (void)icd_abandon_device(d);
    (void)icd_abandon_device(d);  // twice: still one entry, still kept
    CHECK(icd_instance_abandoned(kept.instance));
    CHECK_FALSE(icd_instance_abandoned(other.instance));
    CHECK_FALSE(icd_instance_abandoned(VK_NULL_HANDLE));

    tear_down_icd(&kept);
    CHECK(g_destroy_instance_calls == 0);  // the abandoned device's threads may still use it
    CHECK_FALSE(kept.valid);
    CHECK(kept.instance == VK_NULL_HANDLE);  // the layer forgets it either way
    tear_down_icd(&other);
    CHECK(g_destroy_instance_calls == 1);
}

TEST_CASE("icd: abandoning a device without an instance records nothing") {
    IcdDevice d;
    d.device = reinterpret_cast<VkDevice>(uintptr_t{0x4000});
    const IcdAbandon a = icd_abandon_device(d);
    CHECK_FALSE(icd_instance_abandoned(VK_NULL_HANDLE));
#if defined(__linux__)
    CHECK(a.pinned + a.pin_failed >= 1);  // at least the object holding the layer's code was tried
#else
    CHECK(a.pinned == 0);
    CHECK(a.pin_failed == 0);
#endif
}
