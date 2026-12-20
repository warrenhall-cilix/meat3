// Mirror mode, device B bring-up: load the Vulkan ICD directly (below all layers, invisible to the
// loader), pick the ICD and physical device that match device A, and create a private VkInstance.
// Line formats: docs/MIRROR_LOG_FORMAT.md.
//
// Mini-loader dispatch handling. ICD dispatchable objects (instance, physical device, device, queue,
// command buffer) begin with a pointer-sized word. The ICD initialises it to ICD_LOADER_MAGIC
// (vk_icd.h set_loader_magic_value); the real loader later overwrites it with a pointer to its
// dispatch table: `static inline void loader_set_dispatch(void* obj, const void* data) { *((const void**)obj) = data; }`
// (Vulkan-Loader loader/loader_common.h:49), applied to the objects it hands to the application:
//   - trampoline physical devices -> inst->disp (loader.c setup_loader_tramp_phys_devs, ~l.6612);
//   - the device                  -> &dev->loader_dispatch (loader.c vkSetDeviceDispatch ~l.244, trampoline vkCreateDevice);
//   - queues                      -> the device dispatch (trampoline.c vkGetDeviceQueue, ~l.1153);
//   - command buffers             -> the device dispatch (trampoline.c vkAllocateCommandBuffers, ~l.2028).
// No ICD reads that word (Mesa only writes the magic), so for calls made straight into the ICD
// it is never dereferenced; it must nevertheless hold a valid, non-magic pointer so that a B object
// handed to code expecting a loader-dispatched handle (a layer chain, dispatch_key()) never sees
// ICD_LOADER_MAGIC. prepare_icd_dispatchable() does exactly `*(void**)obj = stub_dispatch`, where the
// stub is a block of trap entries (we are the loader: there is no table to point at, and any call
// through it is a bug that aborts loudly). Instance, physical devices and the device are prepared by
// bring-up; queues by icd_get_queue(); command buffers by the caller via prepare_icd_dispatchable().
#pragma once

#include <vulkan/vulkan.h>
#include <vulkan/utility/vk_dispatch_table.h>
#include <vulkan/vk_icd.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "common/config.h"
#include "common/pci.h"
#include "layer/mirror/isolate.h"

namespace wdb::mirror {

// How device B's driver is isolated from A on one card (WDB_TEST_ISOLATE).
//   none    - no isolation; on one card B shares A's kernel VM (SameShared), so B only records (D2).
//   got     - WP12: bypass libdrm_amdgpu's device dedup for B's vkCreateDevice only, so B gets its own VM (isolate.*).
//   dlmopen - running the ICD in its own dlmopen namespace; not implemented (bring-up returns IcdError::NotImplemented).
enum class IsolationMode { None, Got, Dlmopen };
std::optional<IsolationMode> parse_isolation(const std::string& s);  // "" / none / got / dlmopen (case-insensitive)
const char* to_string(IsolationMode m);

enum class IcdError {
    None,
    NotImplemented,      // IsolationMode::Dlmopen
    NoIcd,               // no loaded object exports the ICD entry points, or none could be brought up
    NoMatchingIcd,       // ICDs found but none matches A's driver identity
    BadGpuBSpec,         // WDB_GPU_B is not a PCI address
    GpuBNotFound,        // WDB_GPU_B matches no physical device of the selected ICD
    NoSecondDevice,      // no suitable B (no other identical device / same-device lookup failed)
    IdentityMismatch,    // B differs from A (deviceID, vendorID, driverVersion, ..)
    InstanceFailed,      // vkCreateInstance on the ICD failed
    DeviceFailed,        // vkCreateDevice on the ICD failed
    BadInput,            // A not queryable, etc.
    ChaosNoB,            // WDB_TEST_CHAOS=1: no physical device other than A on A's ICD (or WDB_GPU_B names A)
    ChaosAmbiguousB,     // WDB_TEST_CHAOS=1: two or more candidates for B and no WDB_GPU_B
    ChaosAIntegrated,    // WDB_TEST_CHAOS=1: A is not a discrete GPU and WDB_GPU_A does not name it
    ChaosConflict,       // WDB_TEST_CHAOS=1 together with WDB_TEST_SAME_DEVICE=1
};
const char* to_string(IcdError e);

struct IcdStatus {
    IcdError code = IcdError::None;
    VkResult vk = VK_SUCCESS;  // the Vulkan result behind InstanceFailed / DeviceFailed
    std::string detail;
    bool ok() const { return code == IcdError::None; }
};

struct LimitEntry {
    const char* name;
    uint64_t value;
};
struct MemTypeId {
    uint32_t flags = 0;
    uint32_t heap = 0;
};
struct HeapId {
    uint64_t size = 0;
    uint32_t flags = 0;
};

// Everything compared or logged about one physical device. Plain data so that matching is testable.
struct DeviceIdentity {
    std::string name;
    uint32_t vendor_id = 0, device_id = 0, driver_version = 0, api_version = 0, device_type = 0;
    bool has_driver = false;  // VkPhysicalDeviceDriverProperties was available
    uint32_t driver_id = 0;
    std::string driver_name, driver_info;
    bool has_id = false;  // VkPhysicalDeviceIDProperties was available
    std::array<uint8_t, 16> driver_uuid{}, device_uuid{};
    bool has_pci = false;  // VK_EXT_pci_bus_info
    Bdf bdf;
    bool has_drm = false;  // VK_EXT_physical_device_drm
    bool drm_has_primary = false, drm_has_render = false;
    int64_t drm_primary_major = 0, drm_primary_minor = 0, drm_render_major = 0, drm_render_minor = 0;
    std::vector<MemTypeId> mem_types;
    std::vector<HeapId> heaps;
    std::vector<LimitEntry> limits;  // the compared subset
};

// One ICD found loaded in the process, with the devices its private instance enumerated.
struct IcdRecord {
    std::string path;
    std::string build_id;
    uint32_t iface = 0;
    std::vector<DeviceIdentity> devices;
};

// ---- pure matching (no Vulkan calls; unit-tested) ------------------------------------------------

struct IcdSelection {
    IcdStatus status;
    size_t icd = 0;     // index into the records
    size_t device = 0;  // index into that record's devices: the physical device that is A itself
    std::string how;    // "deviceUUID" | "driver" : what matched
};
// Chooses the ICD whose driver is A's: driverID and driverUUID equal (when both sides report them), and
// preferably one that enumerates A itself (deviceUUID equal; else vendor/device ID + driver version).
// An ICD that enumerates A beats one that only shares the driver. NoMatchingIcd if none qualifies.
IcdSelection select_icd(const std::vector<IcdRecord>& icds, const DeviceIdentity& a);

struct BSelection {
    IcdStatus status;
    size_t device = 0;
    std::string how;  // "bdf" | "same-device-bdf" | "same-device-uuid" | "rule"
};
// Chooses B among the selected ICD's devices: by `gpu_b_spec` (a BDF, matched via PCI bus info), else in
// same-device mode by A's BDF (falling back to A's deviceUUID when there is no PCI info), else the first
// device that is not A with identical deviceID/driverVersion.
BSelection select_b(const std::vector<DeviceIdentity>& devices, const DeviceIdentity& a, const std::string& gpu_b_spec,
                    bool same_device);

bool same_physical_device(const DeviceIdentity& a, const DeviceIdentity& b);
// "ok", or a comma separated list of what differs (no spaces): deviceID, vendorID, driverVersion, driverUUID,
// memory types/heaps, limits. Refused: any difference in memory type count/flags/heap index, heap count/flags,
// limits, IDs. Tolerated (two identical cards on one board): a heap SIZE difference within kHeapSizeTolerancePm of
// the larger heap (firmware reserving a few MiB differently, a GTT heap sized from the same RAM). Tolerated
// differences do not change the result; they are listed in `*tolerated` (same format, "" when none) for the log.
// Heap sizes outside the margin are refused: the mirror sizes B's allocations from A's view.
constexpr uint32_t kHeapSizeTolerancePm = 20;  // 2 %
bool heap_size_tolerated(uint64_t a, uint64_t b);
std::string compare_identity(const DeviceIdentity& a, const DeviceIdentity& b, std::string* tolerated = nullptr);
// True when a non-"ok" compare_identity result names only memory types/heaps: on two identical cards that is almost
// always a Resizable BAR difference between the slots (RADV splits VRAM into a visible and an invisible heap).
bool identity_diff_is_memory_only(const std::string& match);

// ---- chaos mode (WDB_TEST_CHAOS=1): pure logic ---------------------------------------------------
// Test-only: a second, different physical device on A's ICD (the CPU's iGPU next to a discrete card) becomes B, so the
// mirror can be tested against hardware that is not identical to A. C0/C1: B is selected and the differences are reported
// (chaos.h); B never executes (docs/DESIGN.md "Chaos mode").
struct ChaosPlan {
    bool active = false;             // chaos is on and usable
    bool conflict = false;           // chaos together with WDB_TEST_SAME_DEVICE=1: refused (chaos_conflict)
    bool isolation_ignored = false;  // WDB_TEST_ISOLATE=got under chaos: A and B are two cards, so it is a no-op (TwoCardNoop)
};
ChaosPlan resolve_chaos(bool chaos, bool same_device, IsolationMode isolation);
// B under chaos: WDB_GPU_B (a BDF) when set, else the only device of the ICD that is not A. Errors: BadGpuBSpec,
// GpuBNotFound, ChaosNoB (none, or WDB_GPU_B names A), ChaosAmbiguousB (two or more; the detail lists them).
BSelection select_b_chaos(const std::vector<DeviceIdentity>& devices, const DeviceIdentity& a, const std::string& gpu_b_spec);
// A under chaos: a discrete GPU, or named explicitly by WDB_GPU_A. On false `*why` says what A is.
bool chaos_a_allowed(const DeviceIdentity& a, bool gpu_a_explicit, std::string* why = nullptr);
const char* device_type_name(uint32_t vk_physical_device_type);  // "discrete" | "integrated" | "virtual" | "cpu" | "other"
// "name,bdf,0xdevice,type" with no spaces (the MIRROR_CHAOS a= / b= value).
std::string chaos_device_str(const DeviceIdentity& d);

// Instance extensions the private instance must not enable (surface / display / swapchain-colourspace).
bool is_wsi_instance_extension(const std::string& name);
// "VK_KHR_a" ... filtered to non-WSI names the ICD supports, in the app's order, no duplicates.
std::vector<std::string> filter_instance_extensions(const std::vector<std::string>& app, const std::vector<std::string>& icd_supported);

// GNU build-id (NT_GNU_BUILD_ID) from the bytes of a PT_NOTE segment, as lowercase hex; "" if absent.
std::string parse_build_id(const uint8_t* notes, size_t len);
std::string format_mem_flags(uint32_t vk_memory_property_flags);  // "DL|HV|HC", "-" when 0
// VkPhysicalDeviceProperties::driverVersion decoded by the driver's own packing (the `driver_ver=` field of MIRROR_ICD_DIAG
// device): NVIDIA's proprietary driver packs 10.8.8.6 bits ("615.78.8.0", as vulkan.gpuinfo.org shows it); Mesa and the rest
// use VK_MAKE_VERSION's 10.10.12 ("26.2.4"). NVIDIA is recognised by driverID, else (no driver properties) by vendor 0x10de.
std::string driver_version_string(uint32_t vendor_id, bool has_driver, uint32_t driver_id, uint32_t driver_version);

struct RenderFd {
    int fd = 0;
    std::string target;
};
// Open fds that point at /dev/dri nodes (Linux only; empty elsewhere).
std::vector<RenderFd> snapshot_render_fds();
// Number of fds present in `after` but not `before` (by fd number and target).
int count_new_fds(const std::vector<RenderFd>& before, const std::vector<RenderFd>& after);

// ---- configuration -------------------------------------------------------------------------------

struct IcdConfig {
    std::string gpu_b_spec;  // WDB_GPU_B
    bool same_device = false;  // WDB_TEST_SAME_DEVICE
    IsolationMode isolation = IsolationMode::None;  // WDB_TEST_ISOLATE
    bool chaos = false;        // WDB_TEST_CHAOS
    std::string gpu_a_spec;    // WDB_GPU_A (only whether A was named explicitly matters here)
    std::string bad_isolation;  // non-empty when WDB_TEST_ISOLATE was unparsable (reported by bring-up)
    static IcdConfig from_config(const Config& cfg);
};

// ---- bring-up ------------------------------------------------------------------------------------

// Device A as the down-chain sees it.
// Which spelling of vkGetPhysicalDeviceProperties2 a caller may use on an instance: the core command only exists for
// an application at api 1.1+, the KHR one when it enabled VK_KHR_get_physical_device_properties2, and a 1.0 instance
// with neither has neither (a validation layer below the layer flags the call). Auto: core, else KHR (B's own instance).
enum class Props2 : uint8_t { Auto, Core, Khr, None };

struct ADevice {
    PFN_vkGetInstanceProcAddr gipa = nullptr;
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    Props2 props2 = Props2::Auto;  // what A's instance allows (see Props2)
};
// What the application passed to vkCreateInstance.
struct AppView {
    const VkApplicationInfo* app_info = nullptr;
    std::vector<std::string> instance_exts;
};

struct IcdBringup {
    bool valid = false;
    std::string path, build_id;
    uint32_t iface = 0;
    size_t icd_index = 0, phys_index = 0;
    size_t icd_count = 0;
    void* handle = nullptr;  // dlopen(RTLD_NOLOAD) reference
    PFN_vkGetInstanceProcAddr gipa = nullptr;
    PFN_vk_icdGetPhysicalDeviceProcAddr gpdpa = nullptr;  // optional
    VkInstance instance = VK_NULL_HANDLE;
    VkuInstanceDispatchTable itab{};
    VkPhysicalDevice phys = VK_NULL_HANDLE;  // B
    uint32_t api_version = VK_API_VERSION_1_0;
    std::vector<std::string> enabled_exts;
    DeviceIdentity a, b;
    VkPhysicalDeviceMemoryProperties b_mem{};
    bool same_physical = false;
    std::string select_how, b_how;
    std::string match;       // compare_identity(a, b)
    std::string match_tolerated;  // compare_identity's tolerated differences ("" = none); logged as MIRROR_ICD_TOLERATED
    bool chaos_report_due = false;  // chaos only: this bring-up owns the once-per-process C1 report (claim_chaos_report)
    bool hetero = false;     // chaos only: B differs from A (`match` is the diff); the identity gate is evidence, not refusal
    bool b_icd_other = false;  // chaos exec (H2): B's ICD is not A's (then always hetero); path/instance/itab/gipa are B's ICD's
    std::string b_icd_path;
    int new_render_fds = 0;  // DRM fds opened while B's instance was brought up
    bool a_pci_known() const { return a.has_pci; }
};

// Fills `out` (valid=true) or returns the structured error and leaves `out` torn down. Logs MIRROR_ICD and the
// MIRROR_ICD_DIAG block. On IdentityMismatch the caller decides whether to fall back to pass-through. Under chaos a
// mismatch is not an error: the pair is kept with `hetero` set (and MIRROR_CHAOS is logged).
IcdStatus bring_up_icd(const IcdConfig& cfg, const ADevice& a, const AppView& app, IcdBringup* out);
void tear_down_icd(IcdBringup* b);  // destroys the private instance, drops the dlopen reference (both kept after an abandon)

struct IcdDevice {
    VkDevice device = VK_NULL_HANDLE;
    PFN_vkGetDeviceProcAddr gdpa = nullptr;
    VkuDeviceDispatchTable table{};
    VkInstance instance = VK_NULL_HANDLE;  // B's private instance (IcdBringup::instance) the device was made from
};
// With iso_mode==Got and B on the same physical device, patches the driver's amdgpu_device_initialize GOT slot for the
// duration of B's vkCreateDevice so B gets its own kernel VM, then verifies it (isolate.*). `iso` receives the evidence
// (state/fail/client/...); it may be null. On any isolation failure B is still created (on the shared VM) and the caller
// falls back to record_only. iso_mode==None leaves everything unchanged.
IcdStatus icd_create_device(IcdBringup& b, const VkDeviceCreateInfo* ci, IcdDevice* out,
                            IsolationMode iso_mode = IsolationMode::None, IsoEvidence* iso = nullptr);
void icd_destroy_device(IcdDevice* d);
// Device B is abandoned (it did not go idle at teardown, invariant 22): its driver may keep running on its own threads for
// the life of the process, so nothing it uses may go. Pins the shared objects behind B's entry points and the layer itself
// (RTLD_NODELETE: no dlclose, the loader's included, unmaps them) and marks B's private instance as kept (tear_down_icd then
// neither destroys it nor drops its reference). `d` keeps its contents; the caller never calls into B again.
struct IcdAbandon {
    uint32_t pinned = 0;      // shared objects pinned (ICD, its dependencies reached through B's entry points, the layer)
    uint32_t pin_failed = 0;  // ones that could not be pinned
};
IcdAbandon icd_abandon_device(const IcdDevice& d);
bool icd_instance_abandoned(VkInstance b_instance);  // a device made from it was abandoned
// Pins the layer's own shared object (RTLD_NODELETE) for a thread of the layer that is left running past vkDestroyDevice (an
// abandoned present thread still inside an A call). False off Linux or when it could not be pinned.
bool icd_pin_layer();
VkQueue icd_get_queue(const IcdDevice& d, uint32_t family, uint32_t index);  // prepared
// Physical-device-level function the instance table lacks (vk_icdGetPhysicalDeviceProcAddr, when offered).
PFN_vkVoidFunction icd_get_physdev_proc(const IcdBringup& b, const char* name);

// Mini-loader: writes the stub loader dispatch pointer into the first word of an ICD dispatchable object.
void prepare_icd_dispatchable(void* obj);
// True if the object's first word is a prepared (stub) dispatch pointer.
bool is_icd_dispatchable_prepared(const void* obj);

// Queries A's or B's identity through any instance-level GetInstanceProcAddr. False if even
// vkGetPhysicalDeviceProperties is unavailable.
bool query_identity(PFN_vkGetInstanceProcAddr gipa, VkInstance instance, VkPhysicalDevice pd, DeviceIdentity* out,
                    VkPhysicalDeviceMemoryProperties* mem_out = nullptr, Props2 props2 = Props2::Auto);

}  // namespace wdb::mirror
