// Mirror / afr mode: sparse resources (ruling 61; sparse.h, docs/DESIGN.md "D8 reversed: the sparse mirror").
#include "layer/mirror/sparse.h"

#include <cstdio>

#include "layer/mirror/memory.h"
#include "layer/mirror/state.h"

namespace wdb::mirror::sparse {

Counters& counters() {
    static Counters* c = new Counters;  // leaked: application threads may bind during exit
    return *c;
}

namespace {
unsigned long long u(uint64_t v) { return static_cast<unsigned long long>(v); }
}  // namespace

std::string stats_fields(const MDev* md) {
    const Counters& c = counters();
    const bool shown = md && md->inst && md->inst->sparse_shown;
    char buf[640];
    std::snprintf(buf, sizeof buf,
                  " sparse=%s sparse_bind_calls=%llu sparse_binds=%llu sparse_binds_a=%llu sparse_binds_b=%llu sparse_unbinds_b=%llu"
                  " sparse_skipped_record_only=%llu sparse_skipped_b_out_of_use=%llu sparse_refused_shared_memory=%llu sparse_refused_queue_family=%llu sparse_missing_on_b=%llu"
                  " sparse_b_failures=%llu sparse_a_failures=%llu sparse_images=%llu sparse_buffers=%llu sparse_reqs_differ=%llu"
                  " sparse_excluded_transfer=%llu",
                  shown ? "shown" : "hidden", u(c.calls.load()), u(c.binds.load()), u(c.binds_a.load()), u(c.binds_b.load()),
                  u(c.unbinds_b.load()), u(c.skip_record_only.load()), u(c.skip_b_out_of_use.load()), u(c.refused_shared_memory.load()),
                  u(c.refused_no_sparse_queue.load()), u(c.missing_on_b.load()), u(c.b_failures.load()), u(c.a_failures.load()), u(c.images.load()), u(c.buffers.load()),
                  u(c.reqs_differ.load()), u(c.excluded_transfer.load()));
    return buf;
}

Caps collect(const InstanceFns& fn, VkPhysicalDevice pd) {
    Caps c;
    if (!pd) return c;
    VkPhysicalDeviceFeatures f{};
    if (fn.features) fn.features(pd, &f);
    features_of(f, c.features);
    if (fn.properties) {
        VkPhysicalDeviceProperties p{};
        fn.properties(pd, &p);
        c.props = p.sparseProperties;
        c.address_space = p.limits.sparseAddressSpaceSize;
    }
    if (fn.families) {
        uint32_t n = 0;
        fn.families(pd, &n, nullptr);
        std::vector<VkQueueFamilyProperties> q(n);
        if (n) fn.families(pd, &n, q.data());
        for (uint32_t i = 0; i < n; ++i) c.sparse_family = c.sparse_family || (q[i].queueFlags & VK_QUEUE_SPARSE_BINDING_BIT);
    }
    if (!c.features[0] || !fn.image_format || !fn.sparse_format) return c;
    // Sample counts the residency features allow for 2D images (index 4..7 of features: 2, 4, 8, 16 samples).
    const VkSampleCountFlagBits counts[5] = {VK_SAMPLE_COUNT_1_BIT, VK_SAMPLE_COUNT_2_BIT, VK_SAMPLE_COUNT_4_BIT, VK_SAMPLE_COUNT_8_BIT,
                                             VK_SAMPLE_COUNT_16_BIT};
    for (uint32_t fmt = 1; fmt <= kLastCoreFormat; ++fmt) {
        for (VkImageType type : {VK_IMAGE_TYPE_2D, VK_IMAGE_TYPE_3D}) {
            const bool type_ok = type == VK_IMAGE_TYPE_2D ? c.features[2] : c.features[3];
            if (!type_ok) continue;
            VkImageFormatProperties ifp{};
            const VkResult r = fn.image_format(pd, static_cast<VkFormat>(fmt), type, VK_IMAGE_TILING_OPTIMAL, kProbeUsage, kSparseImageFlags, &ifp);
            for (int s = 0; s < 5; ++s) {
                if (s > 0 && (type != VK_IMAGE_TYPE_2D || !c.features[3 + s])) continue;
                FormatEntry e;
                e.format = fmt;
                e.type = static_cast<uint32_t>(type);
                e.samples = static_cast<uint32_t>(counts[s]);
                e.ifp_result = static_cast<int32_t>(r);
                e.sample_counts = r == VK_SUCCESS ? ifp.sampleCounts : 0;
                if (r == VK_SUCCESS && (ifp.sampleCounts & counts[s])) {
                    uint32_t n = 0;
                    fn.sparse_format(pd, static_cast<VkFormat>(fmt), type, counts[s], kProbeUsage, VK_IMAGE_TILING_OPTIMAL, &n, nullptr);
                    e.props.resize(n);
                    if (n) fn.sparse_format(pd, static_cast<VkFormat>(fmt), type, counts[s], kProbeUsage, VK_IMAGE_TILING_OPTIMAL, &n, e.props.data());
                    e.props.resize(n);
                }
                c.formats.push_back(std::move(e));
            }
        }
    }
    return c;
}

uint64_t count_binds(const VkBindSparseInfo& in) {
    uint64_t n = 0;
    for (uint32_t i = 0; i < in.bufferBindCount && in.pBufferBinds; ++i) n += in.pBufferBinds[i].bindCount;
    for (uint32_t i = 0; i < in.imageOpaqueBindCount && in.pImageOpaqueBinds; ++i) n += in.pImageOpaqueBinds[i].bindCount;
    for (uint32_t i = 0; i < in.imageBindCount && in.pImageBinds; ++i) n += in.pImageBinds[i].bindCount;
    return n;
}

namespace {
// Device d's memory handle for a bind; false (with *why on B) when it cannot be given.
bool map_memory(VkDeviceMemory m, uint32_t d, VkDeviceMemory* out, BindCopy* bc, uint64_t* unbinds) {
    if (!m) {
        *out = VK_NULL_HANDLE;
        ++*unbinds;
        return true;
    }
    Wrapped* w = checked(m);
    if (!w) {
        if (d == 0) bc->missing = true;
        else bc->refuse = "sparse_missing_on_b";
        return false;
    }
    const bool on_d = ((w->mask >> d) & 1) != 0;
    if (d == 0) {
        if (!on_d) {
            bc->missing = true;
            return false;
        }
        *out = handle_from<VkDeviceMemory>(w->real[0]);
        return true;
    }
    switch (plan_memory(false, on_d, mem_shared_pages(w))) {
        case MemPlan::Use: *out = handle_from<VkDeviceMemory>(w->real[1]); return true;
        case MemPlan::Missing: bc->refuse = "sparse_missing_on_b"; return false;
        case MemPlan::SharedPages: bc->refuse = "sparse_shared_memory"; return false;
        case MemPlan::Unbind: break;
    }
    return false;
}

template <class H>
bool map_resource(H h, uint32_t d, H* out, BindCopy* bc) {
    Wrapped* w = checked(h);
    if (!w || !((w->mask >> d) & 1)) {
        if (d == 0) bc->missing = true;
        else bc->refuse = "sparse_missing_on_b";
        return false;
    }
    *out = handle_from<H>(w->real[d]);
    return true;
}

template <class Info, class Bind, class H>
bool copy_list(const Info* in, uint32_t n, uint32_t d, UnwrapCtx& c, BindCopy* bc, const Info** out, H Info::*res) {
    if (!n || !in) return true;
    Info* o = c.alloc<Info>(n);
    if (!o) {
        bc->oom = true;
        return false;
    }
    for (uint32_t i = 0; i < n; ++i) {
        o[i] = in[i];
        if (!map_resource(in[i].*res, d, &(o[i].*res), bc)) return false;
        Bind* b = in[i].bindCount ? c.alloc<Bind>(in[i].bindCount) : nullptr;
        if (in[i].bindCount && !b) {
            bc->oom = true;
            return false;
        }
        for (uint32_t k = 0; k < in[i].bindCount; ++k) {
            b[k] = in[i].pBinds[k];
            if (!map_memory(in[i].pBinds[k].memory, d, &b[k].memory, bc, &bc->nunbinds)) return false;
            ++bc->nbinds;
        }
        o[i].pBinds = b;
    }
    *out = o;
    return true;
}
}  // namespace

BindCopy copy_binds(const VkBindSparseInfo& in, uint32_t d, bool no_binds, UnwrapCtx& c) {
    BindCopy bc;
    if (no_binds) return bc;
    if (!copy_list<VkSparseBufferMemoryBindInfo, VkSparseMemoryBind>(in.pBufferBinds, in.bufferBindCount, d, c, &bc, &bc.buffers,
                                                                      &VkSparseBufferMemoryBindInfo::buffer))
        return bc;
    if (!copy_list<VkSparseImageOpaqueMemoryBindInfo, VkSparseMemoryBind>(in.pImageOpaqueBinds, in.imageOpaqueBindCount, d, c, &bc, &bc.opaques,
                                                                           &VkSparseImageOpaqueMemoryBindInfo::image))
        return bc;
    if (!copy_list<VkSparseImageMemoryBindInfo, VkSparseImageMemoryBind>(in.pImageBinds, in.imageBindCount, d, c, &bc, &bc.images,
                                                                          &VkSparseImageMemoryBindInfo::image))
        return bc;
    bc.buffer_count = in.pBufferBinds ? in.bufferBindCount : 0;
    bc.opaque_count = in.pImageOpaqueBinds ? in.imageOpaqueBindCount : 0;
    bc.image_count = in.pImageBinds ? in.imageBindCount : 0;
    return bc;
}

void check_image_reqs(MDev& md, Wrapped* img) {
    if (!img || img->mask != kMaskBoth || !md.b_usable() || !b_live(&md)) return;
    const auto fa = md.tab[0]->GetImageSparseMemoryRequirements;
    std::vector<VkSparseImageMemoryRequirements> q[2];
    {
        const BSanctioned bs;  // gated: in flight
        const auto fb = dtab(&md, 1)->GetImageSparseMemoryRequirements;
        if (!fa || !fb) return;
        for (uint32_t d = 0; d < 2; ++d) {
            const auto f = d ? fb : fa;
            uint32_t n = 0;
            f(md.dev[d], handle_from<VkImage>(img->real[d]), &n, nullptr);
            q[d].resize(n);
            if (n) f(md.dev[d], handle_from<VkImage>(img->real[d]), &n, q[d].data());
            q[d].resize(n);
        }
    }
    bool same = q[0].size() == q[1].size();
    for (size_t i = 0; same && i < q[0].size(); ++i) {
        const VkSparseImageMemoryRequirements &a = q[0][i], &b = q[1][i];
        same = a.formatProperties.aspectMask == b.formatProperties.aspectMask && a.formatProperties.flags == b.formatProperties.flags &&
               a.formatProperties.imageGranularity.width == b.formatProperties.imageGranularity.width &&
               a.formatProperties.imageGranularity.height == b.formatProperties.imageGranularity.height &&
               a.formatProperties.imageGranularity.depth == b.formatProperties.imageGranularity.depth &&
               a.imageMipTailFirstLod == b.imageMipTailFirstLod && a.imageMipTailSize == b.imageMipTailSize &&
               a.imageMipTailOffset == b.imageMipTailOffset && a.imageMipTailStride == b.imageMipTailStride;
    }
    if (same) return;
    counters().reqs_differ.fetch_add(1, std::memory_order_relaxed);
    char o[48];
    std::snprintf(o, sizeof o, "image:0x%llx", u(reinterpret_cast<uintptr_t>(img)));
    (void)b_failed(md, "vkCreateImage", VK_ERROR_FEATURE_NOT_PRESENT, VK_SUCCESS, "sparse_reqs_differ", o);
}

}  // namespace wdb::mirror::sparse
