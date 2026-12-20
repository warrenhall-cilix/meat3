// Mirror mode, chaos exec (WDB_TEST_CHAOS=1 with a mismatched pair that executes; docs/CHAOS_EXEC.md): the pure decisions.
// No Vulkan calls, no logging; unit-tested in tests/unit/test_hetero.cpp against the real pairs' tables. The Vulkan glue (building
// the pair, the merged queries, the per-device state, the log lines) is hetero.cpp.
//
// Everything here is used only when the instance has a HeteroPair (IcdBringup::hetero): outside it nothing calls these.
#pragma once

#include <vulkan/vulkan.h>

#include <cstdint>
#include <string>
#include <vector>

#include "generated/feature_names.h"
#include "generated/hetero_props.h"
#include "layer/hide.h"
#include "layer/mirror/icd.h"

namespace wdb::mirror::hetero {

inline constexpr uint32_t kNone = UINT32_MAX;

// ---- H5: the memory-type map (3.5) ---------------------------------------------------------------------------------------
// The flags that decide a memory type's class: B may add HOST_COHERENT to A's flags and nothing else in this set.
inline constexpr VkMemoryPropertyFlags kClassBits = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                     VK_MEMORY_PROPERTY_HOST_CACHED_BIT | VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT |
                                                     VK_MEMORY_PROPERTY_PROTECTED_BIT | VK_MEMORY_PROPERTY_DEVICE_COHERENT_BIT_AMD |
                                                     VK_MEMORY_PROPERTY_DEVICE_UNCACHED_BIT_AMD | VK_MEMORY_PROPERTY_RDMA_CAPABLE_BIT_NV;
enum class MapHow : uint8_t { Equal, Class, None };
const char* to_string(MapHow h);
struct MemTypeMap {  // A memory type index -> B memory type index
    uint32_t count_a = 0;
    uint32_t b[VK_MAX_MEMORY_TYPES];  // kNone = no B type
    MapHow how[VK_MAX_MEMORY_TYPES];
    MemTypeMap();
    uint32_t at(uint32_t a) const { return a < count_a && a < VK_MAX_MEMORY_TYPES ? b[a] : kNone; }
};
// For each A type: the first B type whose flags equal A's (Equal); else the first B type whose flags contain A's and whose class bits
// equal A's (Class); else kNone. A type with no flags maps only to a B type without class bits.
MemTypeMap map_memory_types(const std::vector<MemTypeId>& a, const std::vector<MemTypeId>& b);

// ---- H6: the queue map (3.6) ---------------------------------------------------------------------------------------------
inline constexpr VkQueueFlags kUsedQueueBits = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT;
struct QFam {
    VkQueueFlags flags = 0;
    uint32_t count = 0;
    VkExtent3D gran{1, 1, 1};  // minImageTransferGranularity
    uint32_t ts_bits = 0;      // timestampValidBits
};
struct QueueMap {  // A family -> B family
    uint32_t count_a = 0;
    uint32_t b_family[32];  // kNone = no B family qualifies
    QueueMap();
    uint32_t at(uint32_t a) const { return a < count_a && a < 32 ? b_family[a] : kNone; }
};
struct QSlot {
    uint32_t family = kNone, index = 0;
};
// B's granularity is no coarser than A's in every dimension; A's (0,0,0) (whole mips only) matches only B's (0,0,0).
bool granularity_ok(VkExtent3D a, VkExtent3D b);
// For each A family: needed = flags & kUsedQueueBits; the lowest B family whose flags (plus TRANSFER when it has GRAPHICS or COMPUTE)
// contain needed, whose granularity is granularity_ok against A's and which has timestamps when A's family has them. A sparse-only
// family needs SPARSE_BINDING (its semaphore-only submits mirror). needed == 0 (video, optical flow): kNone.
QueueMap map_queue_families(const std::vector<QFam>& a, const std::vector<QFam>& b);
// index = min(a_index, b.count - 1); an unmapped family: {kNone, 0}.
QSlot map_queue(const QueueMap& m, const std::vector<QFam>& b, uint32_t a_family, uint32_t a_index);

// B's queue create infos (3.6.2): one per B family a created A queue maps to; count = 1 + the largest mapped index; prio[i] = the
// largest priority of the A queues mapped to (family, i). Protected (flags != 0) A infos are skipped. Returns the number written.
struct BQueueInfo {
    uint32_t family = 0;
    uint32_t count = 0;
    float prio[16] = {};
};
uint32_t plan_b_queue_infos(const VkDeviceQueueCreateInfo* app, uint32_t n, const QueueMap& m, const std::vector<QFam>& b, BQueueInfo* out,
                            uint32_t cap);

// CONCURRENT with A families -> B families (mapped, kNone dropped, duplicates removed). Fewer than two left: EXCLUSIVE, n = 0 (3.6.5).
struct Sharing {
    VkSharingMode mode = VK_SHARING_MODE_EXCLUSIVE;
    uint32_t n = 0;
};
Sharing map_sharing(VkSharingMode mode, const uint32_t* fams, uint32_t n, const QueueMap& m, uint32_t* out, uint32_t cap);

// Barrier family fields for B (3.6.4). src/dst: A families or IGNORED / EXTERNAL / FOREIGN; cb_family: the A family of the recording
// command buffer's pool (UINT32_MAX: unknown).
struct BarrierRewrite {
    uint32_t src, dst;
    bool keep_transition;
};
BarrierRewrite rewrite_barrier_families(uint32_t src, uint32_t dst, uint32_t cb_family, const QueueMap& m);
// A family index as B sees it: special values unchanged; an unmapped one becomes IGNORED (*unmapped set).
uint32_t map_family_value(uint32_t a_family, const QueueMap& m, bool* unmapped);

// ---- H4: merged requirements (3.4) ---------------------------------------------------------------------------------------
struct Reqs {
    uint64_t size = 0, alignment = 0;
    uint32_t bits = 0;
    bool prefers_dedicated = false, requires_dedicated = false;
};
struct MergedReqs {
    Reqs out;
    bool b_unmapped = false;  // no A type of A's bits maps to a B type B allows: out = a, the caller degrades B
    bool differ = false;      // a and b were not identical
};
uint32_t restrict_type_bits(uint32_t a_bits, uint32_t b_bits, const MemTypeMap& m);
MergedReqs merge_reqs(const Reqs& a, const Reqs& b, const MemTypeMap& m);
// 3.4.1: a dedicated allocation of app_size (the merged size). Per side: keep the dedicated info (with that side's own size) or drop it
// (the side allocates app_size plainly). A side whose own size is larger keeps the dedicated info with its own size: valid on its
// driver (allocationSize equals its own requirement) and it covers every range of the application's. A side that requires a
// dedicated allocation of a smaller size gets that size: never A (merge_reqs shows A's size then), and B degrades
// (chaos_dedicated_size).
struct DedicatedPlan {
    bool keep[2] = {true, true};
    uint64_t size[2] = {0, 0};
};
DedicatedPlan merge_dedicated(uint64_t app_size, uint64_t a_size, uint64_t b_size, bool a_requires, bool b_requires);
// 3.7 item 4 (IV3, IV4): B's memory type for its import of host memory (a host pointer, or A's dma-buf) under a pair. `flags` is B's
// table, `bits` what B allows for this import, `hint` the mapped B type (H5), `want` B's own flags of it. First the hint when its flags
// are `want`, then any allowed type with exactly `want`, then any allowed type that keeps want's HOST_VISIBLE | HOST_COHERENT and adds
// at most HOST_CACHED (dropping DEVICE_LOCAL is allowed): imported memory is system memory whatever the type says, B's GPU sees the
// CPU's writes through a coherent type, and the layer never CPU-maps B's import. RADV allows only its HV|HC|HCACHED type for a host
// pointer (owner's iGPU: bits 0x20), while the upload types map to its HV|HC type. kNone when nothing qualifies.
uint32_t pick_import_type_b(const VkMemoryPropertyFlags* flags, uint32_t count, uint32_t bits, uint32_t hint, VkMemoryPropertyFlags want);
// 3.5.1: a LINEAR image in host-visible memory is written by the CPU at A's offsets and read by B at B's. Equal when every subresource
// has the same offset, rowPitch, arrayPitch and depthPitch (size is not compared: the merged requirement covers both). Vulkan leaves
// arrayPitch undefined for a non-array image and depthPitch for a non-3D one: normalise_linear_layout zeroes them first.
void normalise_linear_layout(VkSubresourceLayout* l, uint32_t array_layers, VkImageType type);
bool linear_layouts_equal(const VkSubresourceLayout* a, const VkSubresourceLayout* b, uint32_t n);

// ---- H3: properties and limits (section 4): the generated tables of codegen/hetero.py, interpreted here ---------------------
struct MergeReport {
    uint32_t changed = 0;                // members whose value differs from A's after the merge
    std::vector<std::string> unmerged;   // "Struct.member": rule eq with differing values (A's kept)
    std::vector<std::string> nonpow2;    // "Struct.member": an alignment-like max of a value that is not a power of two
};
// a := merge(a, b) member by member by the table (nested structs included). b and a are whole structs of s.size bytes; for a struct
// with sType / pNext the header is never touched.
void merge_struct(const gen::MergeStruct& s, void* a, const void* b, MergeReport* rep);

// ---- H3: what the application sees (3.3) ---------------------------------------------------------------------------------
// Extensions on both lists that `hide` does not hide; specVersion = min.
std::vector<VkExtensionProperties> intersect_exts(const std::vector<VkExtensionProperties>& a, const std::vector<VkExtensionProperties>& b,
                                                  const HideSet& hide);
// a := a AND b for every VkBool32 member of fi; b == null: B cannot be asked, all zero. Returns the number of members cleared.
uint32_t and_features(const gen::FeatureStructInfo& fi, void* a, const void* b);
VkFormatProperties merge_format(const VkFormatProperties& a, const VkFormatProperties& b);
VkFormatProperties3 merge_format3(const VkFormatProperties3& a, const VkFormatProperties3& b);
// FORMAT_NOT_SUPPORTED when either side returned it; else extents, mips, layers, resource size min, samples AND. Other errors: the worse.
VkResult merge_image_format(VkResult ra, const VkImageFormatProperties& a, VkResult rb, const VkImageFormatProperties& b,
                            VkImageFormatProperties* out);
// vkGetDescriptorSetLayoutSupport (I17): supported AND, maxVariableDescriptorCount min (has_var: the struct was chained).
struct LayoutSupport {
    bool supported = false;
    bool has_var = false;
    uint32_t max_var = 0;
};
LayoutSupport merge_layout_support(const LayoutSupport& a, const LayoutSupport& b);
// 3.3.5: force A's subgroup size on B's copy of a shader stage.
bool force_subgroup(uint32_t a_size, uint32_t b_min, uint32_t b_max, VkShaderStageFlags b_stages, VkShaderStageFlagBits stage,
                    VkPipelineShaderStageCreateFlags flags, bool has_required);

// ---- H8: failure, budget (3.8) -------------------------------------------------------------------------------------------
// "b_error" -> "chaos_b_error"; a reason already starting with chaos_ is unchanged.
std::string chaos_reason(const std::string& reason);
// used + size <= cap without overflow; cap == 0: always.
bool budget_admit(uint64_t used, uint64_t size, uint64_t cap);

// ---- H10: B's backbuffer proxy (3.10) --------------------------------------------------------------------------------------
// B's answer for the proxy's image format (format, 2D, OPTIMAL, the swapchain's usage | TRANSFER_SRC, MUTABLE / EXTENDED_USAGE when
// mutable): usable when it is VK_SUCCESS and its extent and layers hold the swapchain's.
bool proxy_fits_b(VkResult r, const VkImageFormatProperties& p, uint32_t width, uint32_t height, uint32_t layers);
// The B family that runs the layer's own B work for a queue of A family `a_family` (3.6.6): the map's, or A's own without a pair.
uint32_t b_family_or_same(const QueueMap* m, uint32_t a_family);
// WDB_TEST_CHAOS_B_MAX_MB: 1..65536, else 256 (*bad set when the text was given and is not valid).
uint64_t parse_b_max_mb(const std::string& text, bool* bad);

// ---- H11 and the pair gate -----------------------------------------------------------------------------------------------
// Both report the same driverID, and the same driverUUID when both report one.
bool same_driver(const DeviceIdentity& a, const DeviceIdentity& b);
bool replay_allowed(const DeviceIdentity& a, const DeviceIdentity& b, bool a_capture_replay, bool b_capture_replay);

// ---- Ruling 42: address replay across drivers, once, behind WDB_TEST_XREPLAY=probe ---------------------------------------
// WDB_TEST_XREPLAY: "probe" -> true; unset, empty or "off" -> false; anything else -> false with *bad set.
bool parse_xreplay(const std::string& text, bool* bad);
// nullptr when the cross-driver probe may run on this hetero (test-mode) pair, otherwise why not (the skip note). Every condition
// of ruling 42: the knob, a cross-driver pair (a same-driver pair replays under H11 already), two physical devices (`two_card`:
// the caller's same_physical_device, TwoCard),
// both report bufferDeviceAddressCaptureReplay, and B's driver is RADV (it refuses an address cleanly). B's own driver decides
// it, never A's: NVIDIA's driver as B is refused by name (ruling 32: it crashed in its driver on an occupied address).
struct XReplayRun {
    bool run = false;            // the probe runs at this device's creation (and, on yes, alloc_paired substitutes A's device address)
    const char* skip = nullptr;  // why not, only when the knob is set (nullptr with the knob off: nothing is logged)
};
// At device creation: the pair's verdict (xreplay / xreplay_skip), H11's own replay_allowed (wins: the same-driver path), whether the
// application enables bufferDeviceAddress ("app_no_bda" otherwise) and whether both devices were created with capture/replay
// ("not_created" otherwise).
XReplayRun xreplay_run(bool pair_xreplay, const char* pair_skip, bool replay_allowed, bool app_bda, bool created_with_replay);
const char* xreplay_refusal(bool knob, bool two_card, const DeviceIdentity& a, const DeviceIdentity& b, bool a_capture_replay, bool b_capture_replay);

// 3.6.7: a timeline wait before B's half on a shared B queue that only a later submit could satisfy.
bool shared_queue_wait_unsafe(bool b_queue_shared, uint64_t wait_value, uint64_t b_known);
struct TimelineOp {
    uint64_t sem = 0;  // the semaphore (any key)
    uint64_t value = 0;
};
struct BatchOps {
    const TimelineOp* waits = nullptr;
    uint32_t n_waits = 0;
    const TimelineOp* signals = nullptr;
    uint32_t n_signals = 0;
};
// One submit's batches in order on a shared B queue: each batch's waits are checked against what B is known to reach before it
// (`known(sem)`, plus the signals of the batches already checked); its signals count only afterwards. Returns the first unsafe
// batch's index and the semaphore in *sem, or -1.
template <class Known>
int submit_waits_unsafe(bool shared, const BatchOps* batches, uint32_t n, Known&& known, uint64_t* sem) {
    if (!shared) return -1;
    std::vector<TimelineOp> added;
    for (uint32_t i = 0; i < n; ++i) {
        const BatchOps& b = batches[i];
        for (uint32_t w = 0; w < b.n_waits; ++w) {
            uint64_t k = known(b.waits[w].sem);
            for (const TimelineOp& s : added)
                if (s.sem == b.waits[w].sem && s.value > k) k = s.value;
            if (shared_queue_wait_unsafe(true, b.waits[w].value, k)) {
                if (sem) *sem = b.waits[w].sem;
                return static_cast<int>(i);
            }
        }
        for (uint32_t s = 0; s < b.n_signals; ++s) added.push_back(b.signals[s]);
    }
    return -1;
}

// Under an owner route (AFR: B's half follows A's, which leaves out what B runs) the shared-queue check must run before A's half is
// built: refused there, A's half is built as the whole frame (the failed-handover remedy). In mirror mode (B's half is a copy of
// A's) it runs before B's half, as always. Pure, so the order is tested (test_hetero.cpp).
enum class SharedWaitCheck : uint8_t { BeforeA, BeforeB };
inline SharedWaitCheck shared_wait_check_at(bool owner_route_holds_b) { return owner_route_holds_b ? SharedWaitCheck::BeforeA : SharedWaitCheck::BeforeB; }

// ---- H8 at the application's create calls (check.defects a) ------------------------------------------------------------------
// WDB_MIRROR_STRICT=1 turns a failure of device B into a failure of the application's vkCreateInstance / vkCreateDevice. Under chaos
// exec a failure of the test's B (a chaos_* reason, or any reason once B is a mismatched device) never does: strict is ignored, B
// is not used. `chaos`: WDB_TEST_CHAOS=1; `hetero`: B was found to be a mismatched device.
bool strict_fails(bool strict, bool chaos, bool hetero, const std::string& reason);

// ---- 3.3.1: an extension the application enables (check.defects c) -----------------------------------------------------------
// The application is shown the intersection; what it enables anyway still reaches A when the mirror lets the application see it
// at all (visible). B gets it only when B has it: B follows as far as it can and degrades where it cannot (a create without B's
// entry point fails on B: chaos_b_error; a command buffer that misses a command on B is B-incomplete and AFR runs it on A).
struct AppExtRoute {
    bool a = false, b = false;
    const char* why = nullptr;  // MIRROR_EXT_DROPPED reason: hidden_in_mirror_mode (both), chaos_not_on_b (B only), null = none
};
AppExtRoute route_app_ext(bool visible, bool pair, bool b_has);

// The pair gate (3.1 step 5): A's first graphics family must map, and some DEVICE_LOCAL and some HOST_VISIBLE A type must map.
bool pair_usable(const std::vector<MemTypeId>& a_types, const MemTypeMap& mem, const std::vector<QFam>& a_fams, const QueueMap& q,
                 std::string* why);

// ---- H2: B across drivers (3.2) ------------------------------------------------------------------------------------------
struct CrossSel {
    IcdStatus status;
    size_t icd = 0, device = 0;
    std::string how;  // "bdf" | "bdf-other-icd" | "chaos-only"
};
// With gpu_b_spec: the device whose PCI address matches, A's ICD first, then the others in record order; it must not be A itself
// (ChaosNoB). Without: select_b_chaos on A's ICD (the C0 rule). Errors: BadGpuBSpec, GpuBNotFound (detail lists every ICD with its
// BDFs, "-" for a device without PCI information), ChaosNoB, ChaosAmbiguousB.
CrossSel select_b_cross(const std::vector<IcdRecord>& icds, size_t a_icd, const DeviceIdentity& a, const std::string& gpu_b_spec);

// ---- MIRROR_STATS / log helpers ------------------------------------------------------------------------------------------
std::string queue_flags_str(VkQueueFlags f);  // "G|C|T|SB|VD|VE|OF", "-" when 0

}  // namespace wdb::mirror::hetero
