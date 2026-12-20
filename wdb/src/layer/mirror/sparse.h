// Mirror / afr mode: sparse resources (ruling 61, docs/DESIGN.md "D8 reversed: the sparse mirror"). The capability decision (shown
// when A and B report the same sparse features, properties and per-format sparse properties; WDB_SPARSE=hide keeps the old hiding),
// the counters of the MIRROR_STATS line, and the translation of a VkBindSparseInfo's resource binds to one device.
//
// The pure parts (knob, comparison, per-bind plan) are inline here so that they are unit-tested without a device
// (tests/unit/test_sparse.cpp).
#pragma once

#include <vulkan/vulkan.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

namespace wdb::mirror {
struct MDev;
struct Wrapped;
struct UnwrapCtx;
}  // namespace wdb::mirror

namespace wdb::mirror::sparse {

// ---- WDB_SPARSE ---------------------------------------------------------------------------------------------------------------
enum class Knob : uint8_t { Mirror, Hide };
inline std::optional<Knob> parse_knob(const std::string& v) {
    if (v.empty() || v == "mirror") return Knob::Mirror;
    if (v == "hide") return Knob::Hide;
    return std::nullopt;
}
inline const char* to_string(Knob k) { return k == Knob::Hide ? "hide" : "mirror"; }

// ---- what one physical device reports ------------------------------------------------------------------------------------------
// The per-format part: for every core 1.0 format, image type 2D and 3D, OPTIMAL tiling, usage kProbeUsage and every sample count
// the sparse residency features allow, the answer of vkGetPhysicalDeviceImageFormatProperties with the three sparse create flags
// and, where that succeeds for the sample count, every VkSparseImageFormatProperties of the format.
inline constexpr VkImageUsageFlags kProbeUsage =
    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
inline constexpr VkImageCreateFlags kSparseImageFlags =
    VK_IMAGE_CREATE_SPARSE_BINDING_BIT | VK_IMAGE_CREATE_SPARSE_RESIDENCY_BIT | VK_IMAGE_CREATE_SPARSE_ALIASED_BIT;
inline constexpr uint32_t kLastCoreFormat = 184;  // VK_FORMAT_ASTC_12x12_SRGB_BLOCK

struct FormatEntry {
    uint32_t format = 0, type = 0, samples = 0;
    int32_t ifp_result = 0;          // vkGetPhysicalDeviceImageFormatProperties with the sparse flags
    uint32_t sample_counts = 0;      // its sampleCounts (0 when it failed)
    std::vector<VkSparseImageFormatProperties> props;  // empty when not asked (ifp failed or the sample count is not allowed)
    bool operator==(const FormatEntry& o) const {
        if (format != o.format || type != o.type || samples != o.samples || ifp_result != o.ifp_result ||
            sample_counts != o.sample_counts || props.size() != o.props.size())
            return false;
        for (size_t i = 0; i < props.size(); ++i) {
            const VkSparseImageFormatProperties &a = props[i], &b = o.props[i];
            if (a.aspectMask != b.aspectMask || a.flags != b.flags || a.imageGranularity.width != b.imageGranularity.width ||
                a.imageGranularity.height != b.imageGranularity.height || a.imageGranularity.depth != b.imageGranularity.depth)
                return false;
        }
        return true;
    }
};

struct Caps {
    VkBool32 features[9] = {};  // sparseBinding .. sparseResidencyAliased, in VkPhysicalDeviceFeatures order
    VkPhysicalDeviceSparseProperties props{};
    VkDeviceSize address_space = 0;  // limits.sparseAddressSpaceSize
    bool sparse_family = false;      // some queue family has VK_QUEUE_SPARSE_BINDING_BIT
    std::vector<FormatEntry> formats;
    bool any() const { return features[0] != VK_FALSE; }
};
inline constexpr const char* kFeatureNames[9] = {"sparseBinding",          "sparseResidencyBuffer",   "sparseResidencyImage2D",
                                                 "sparseResidencyImage3D", "sparseResidency2Samples", "sparseResidency4Samples",
                                                 "sparseResidency8Samples", "sparseResidency16Samples", "sparseResidencyAliased"};
inline void features_of(const VkPhysicalDeviceFeatures& f, VkBool32 out[9]) {
    const VkBool32 v[9] = {f.sparseBinding,           f.sparseResidencyBuffer,   f.sparseResidencyImage2D,
                           f.sparseResidencyImage3D,  f.sparseResidency2Samples, f.sparseResidency4Samples,
                           f.sparseResidency8Samples, f.sparseResidency16Samples, f.sparseResidencyAliased};
    for (int i = 0; i < 9; ++i) out[i] = v[i] ? VK_TRUE : VK_FALSE;
}

// The first difference between A's and B's sparse capabilities, "" when they agree.
inline std::string compare(const Caps& a, const Caps& b) {
    for (int i = 0; i < 9; ++i)
        if (a.features[i] != b.features[i]) return std::string("feature:") + kFeatureNames[i];
    const VkPhysicalDeviceSparseProperties &pa = a.props, &pb = b.props;
    if (!pa.residencyStandard2DBlockShape != !pb.residencyStandard2DBlockShape) return "property:residencyStandard2DBlockShape";
    if (!pa.residencyStandard2DMultisampleBlockShape != !pb.residencyStandard2DMultisampleBlockShape)
        return "property:residencyStandard2DMultisampleBlockShape";
    if (!pa.residencyStandard3DBlockShape != !pb.residencyStandard3DBlockShape) return "property:residencyStandard3DBlockShape";
    if (!pa.residencyAlignedMipSize != !pb.residencyAlignedMipSize) return "property:residencyAlignedMipSize";
    if (!pa.residencyNonResidentStrict != !pb.residencyNonResidentStrict) return "property:residencyNonResidentStrict";
    if (a.address_space != b.address_space) return "limit:sparseAddressSpaceSize";
    if (a.sparse_family != b.sparse_family) return "queue:sparse_binding_family";
    if (a.formats.size() != b.formats.size()) return "formats:count";
    for (size_t i = 0; i < a.formats.size(); ++i)
        if (!(a.formats[i] == b.formats[i]))
            return "format:" + std::to_string(a.formats[i].format) + "/type" + std::to_string(a.formats[i].type) + "/samples" +
                   std::to_string(a.formats[i].samples);
    return "";
}

// The decision at instance creation (MIRROR_SPARSE). reason: knob_hide | no_sparse (A has no sparseBinding: nothing to show) |
// same_device (A and B are one physical device: they agree by construction) | agree (two devices, compared equal) | mismatch
// (two devices that differ: `detail` names the first difference) | b_unknown (B's queries could not be made).
struct Decision {
    bool shown = false;
    const char* reason = "knob_hide";
    std::string detail;
};
inline Decision decide(Knob k, bool same_physical, const Caps* a, const Caps* b) {
    Decision d;
    if (k == Knob::Hide) return d;
    if (a && !a->any()) {
        d.reason = "no_sparse";
        return d;
    }
    if (same_physical) {
        d.shown = true;
        d.reason = "same_device";
        return d;
    }
    if (!a || !b) {
        d.reason = "b_unknown";
        return d;
    }
    d.detail = compare(*a, *b);
    d.shown = d.detail.empty();
    d.reason = d.shown ? "agree" : "mismatch";
    return d;
}

// ---- one bind on device B ----------------------------------------------------------------------------------------------------
// What B gets for a memory object named in a bind (the application's VkDeviceMemory, or none: an unbind):
//   Unbind      memory VK_NULL_HANDLE: unbound on B too
//   Use          B's own allocation of the application's memory object: device memory, and host-visible memory on the shadow rung,
//                readback / refused memory and direct_a (B's real allocation, which B's own GPU work and the layer's copies fill, as
//                for an image bound with vkBindImageMemory)
//   Missing      the memory object has no B half (created while B was out of use, or A-only)
//   SharedPages  the dmabuf / hostptr rungs: B's allocation is A's pages imported, so B would write the same bytes in its own
//                layout (whole-memory binds of OPTIMAL images get private B memory there, memory.cpp bind_image_private_b; a
//                sparse bind has no such way out): refused, B degrades (counted sparse_refused_shared_memory)
enum class MemPlan : uint8_t { Unbind, Use, Missing, SharedPages };
inline MemPlan plan_memory(bool null_memory, bool on_b, bool shared_pages) {
    if (null_memory) return MemPlan::Unbind;
    if (!on_b) return MemPlan::Missing;
    if (shared_pages) return MemPlan::SharedPages;
    return MemPlan::Use;
}

// ---- counters (MIRROR_STATS, appended; docs/MIRROR_LOG_FORMAT.md) -----------------------------------------------------------
struct Counters {
    std::atomic<uint64_t> calls{0};             // vkQueueBindSparse calls of the application
    std::atomic<uint64_t> binds{0};             // bind entries in them (buffer, opaque image and image binds)
    std::atomic<uint64_t> binds_a{0};           // of those, carried out on A (calls A accepted)
    std::atomic<uint64_t> binds_b{0};           // carried out on B with B's own memory
    std::atomic<uint64_t> unbinds_b{0};         // of binds_b: memory VK_NULL_HANDLE (unbound on B too)
    std::atomic<uint64_t> skip_record_only{0};  // not bound on B: B is record-only (it executes nothing; its semaphores still go)
    std::atomic<uint64_t> skip_b_out_of_use{0}; // not bound on B: B is degraded / lost / absent, or the queue has no B queue
    std::atomic<uint64_t> refused_shared_memory{0};  // a bind to memory both devices map (dmabuf / hostptr rung): refused on B, B degraded
    std::atomic<uint64_t> refused_no_sparse_queue{0};  // B's queue family of the queue has no SPARSE_BINDING: refused on B, B degraded
    std::atomic<uint64_t> missing_on_b{0};      // the resource or the memory has no B half: B degraded
    std::atomic<uint64_t> b_failures{0};        // B's vkQueueBindSparse returned an error: B degraded (or lost under WDB_B_FAIL=lost)
    std::atomic<uint64_t> a_failures{0};        // A's vkQueueBindSparse returned an error (returned to the application)
    std::atomic<uint64_t> images{0};            // sparse images created (SPARSE_BINDING flag)
    std::atomic<uint64_t> buffers{0};           // sparse buffers created
    std::atomic<uint64_t> reqs_differ{0};       // a sparse image whose sparse requirements differ on B: B degraded
    std::atomic<uint64_t> excluded_transfer{0}; // sparse images kept out of the dependency transfer / its audit (afr) and the recon's copies
};
Counters& counters();
// " sparse=<shown|hidden> sparse_bind_calls=<n> ..." for MIRROR_STATS (empty-safe; the decision of the device's instance).
std::string stats_fields(const MDev* md);

// ---- glue (sparse.cpp) ---------------------------------------------------------------------------------------------------------
// Collects one physical device's sparse capabilities through its instance-level entry points (any may be null: then that part stays
// empty and the comparison will see it).
struct InstanceFns {
    PFN_vkGetPhysicalDeviceFeatures features = nullptr;
    PFN_vkGetPhysicalDeviceProperties properties = nullptr;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties families = nullptr;
    PFN_vkGetPhysicalDeviceImageFormatProperties image_format = nullptr;
    PFN_vkGetPhysicalDeviceSparseImageFormatProperties sparse_format = nullptr;
};
Caps collect(const InstanceFns& fn, VkPhysicalDevice pd);

// Device d's copy of the application's resource binds of one VkBindSparseInfo (semaphores and pNext are the caller's): handles
// translated to device d's, memory per plan_memory on B. On A a missing handle sets *missing (the caller fails the call). On B the
// first bind that cannot be mirrored stops the copy with *refuse set to the reason (sparse_shared_memory | sparse_missing_on_b);
// with `no_binds` (record-only B) the copy has no binds at all. *nbinds / *nunbinds count the binds copied. Arena memory of c.
struct BindCopy {
    uint32_t buffer_count = 0, opaque_count = 0, image_count = 0;
    const VkSparseBufferMemoryBindInfo* buffers = nullptr;
    const VkSparseImageOpaqueMemoryBindInfo* opaques = nullptr;
    const VkSparseImageMemoryBindInfo* images = nullptr;
    uint64_t nbinds = 0, nunbinds = 0;
    bool missing = false;          // A: a handle that is not on A
    const char* refuse = nullptr;  // B: why B cannot take these binds
    bool oom = false;
};
BindCopy copy_binds(const VkBindSparseInfo& in, uint32_t d, bool no_binds, UnwrapCtx& c);
// The bind entries of one VkBindSparseInfo (buffer + opaque image + image binds).
uint64_t count_binds(const VkBindSparseInfo& in);

// After a sparse image's creation on both devices: compares A's and B's vkGetImageSparseMemoryRequirements (a difference degrades
// B: the application lays its binds out by A's answer). No-op unless the image exists on both and B is live.
void check_image_reqs(MDev& md, Wrapped* img);

}  // namespace wdb::mirror::sparse
