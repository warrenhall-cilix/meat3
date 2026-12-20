// Chaos exec (docs/CHAOS_EXEC.md 3.6.4, VI1): the hooks the generated fixers call on B's copy of a struct under a mismatched pair.
// Reached only when UnwrapCtx::md->hetero is set; linked into the layer and the generated code's unit test.
#include <cstring>

#include "layer/mirror/chain.h"
#include "layer/mirror/hetero_pair.h"
#include "layer/mirror/runtime.h"

namespace wdb::mirror {

uint32_t hetero_map_family(const UnwrapCtx& c, uint32_t a_family) {
    const hetero::HeteroDev* h = c.md ? c.md->hetero : nullptr;
    if (!h || !h->pair) return a_family;
    bool unmapped = false;
    const uint32_t f = hetero::map_family_value(a_family, h->pair->queues, &unmapped);
    if (unmapped) h->family_unmapped.fetch_add(1, std::memory_order_relaxed);
    if (f != a_family) h->family_rewrites.fetch_add(1, std::memory_order_relaxed);
    return f;
}

void hetero_barrier(const UnwrapCtx& c, uint32_t* src, uint32_t* dst, VkImageLayout* old_layout, const VkImageLayout* new_layout) {
    const hetero::HeteroDev* h = c.md ? c.md->hetero : nullptr;
    if (!h || !h->pair || !src || !dst) return;
    const hetero::BarrierRewrite r = hetero::rewrite_barrier_families(*src, *dst, c.cb_family, h->pair->queues);
    if (r.src != *src || r.dst != *dst) h->family_rewrites.fetch_add(1, std::memory_order_relaxed);
    *src = r.src;
    *dst = r.dst;
    if (!r.keep_transition && old_layout && new_layout) *old_layout = *new_layout;  // the acquire half: B transitions once
}

namespace {
// B's cache is always cold under hetero: a create that may fail on a cache miss on B is made to compile there (VI1). The flags are
// cleared in `flags` and in a VkPipelineCreateFlags2CreateInfo of the chain (copied into the arena with the nodes before it).
constexpr VkPipelineCreateFlags kNoCompile = VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT | VK_PIPELINE_CREATE_EARLY_RETURN_ON_FAILURE_BIT;
template <class CI>
void clear_flags(UnwrapCtx& c, CI* o) {
    o->flags &= ~kNoCompile;
    if (!find_chain_node(o->pNext, VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO)) return;
    VkBaseOutStructure* first = nullptr;
    VkBaseOutStructure* last = nullptr;
    for (auto* n = static_cast<const VkBaseInStructure*>(o->pNext); n; n = n->pNext) {
        VkBaseOutStructure* cp = copy_chain_node(n, c);
        if (!cp) return;  // leave the chain as it is
        if (n->sType == VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO) {
            auto* f2 = reinterpret_cast<VkPipelineCreateFlags2CreateInfo*>(cp);
            f2->flags &= ~static_cast<VkPipelineCreateFlags2>(VK_PIPELINE_CREATE_2_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT | VK_PIPELINE_CREATE_2_EARLY_RETURN_ON_FAILURE_BIT);
            if (last) last->pNext = cp;
            else first = cp;
            last = cp;
            break;  // the rest of the chain is shared (as with_bda does)
        }
        if (last) last->pNext = cp;
        else first = cp;
        last = cp;
    }
    if (first) o->pNext = first;
}
}  // namespace

void hetero_pipeline_flags(UnwrapCtx& c, VkGraphicsPipelineCreateInfo* o) { clear_flags(c, o); }
void hetero_pipeline_flags(UnwrapCtx& c, VkComputePipelineCreateInfo* o) { clear_flags(c, o); }
void hetero_stage(UnwrapCtx& c, VkPipelineShaderStageCreateInfo* o) {
    const hetero::HeteroDev* h = c.md ? c.md->hetero : nullptr;
    if (!h || !h->pair || !h->sg_force) return;
    const hetero::HeteroPair& p = *h->pair;
    const bool has_req = find_chain_node(o->pNext, VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO) != nullptr;
    if (!hetero::force_subgroup(p.sg_a.size, p.sg_b.min_size, p.sg_b.max_size, p.b_sg_required_stages, o->stage, o->flags, has_req)) {
        if (!has_req && !(p.b_sg_required_stages & o->stage)) h->sg_unforced.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    auto* r = c.alloc<VkPipelineShaderStageRequiredSubgroupSizeCreateInfo>(1);
    if (!r) return;
    *r = VkPipelineShaderStageRequiredSubgroupSizeCreateInfo{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO,
                                                             const_cast<void*>(o->pNext), p.sg_a.size};
    o->pNext = r;
    h->sg_forced.fetch_add(1, std::memory_order_relaxed);
}

void hetero_pipeline_cache(UnwrapCtx&, VkPipelineCacheCreateInfo* o) {
    o->initialDataSize = 0;
    o->pInitialData = nullptr;
}

}  // namespace wdb::mirror
