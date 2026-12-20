// Mirror mode, writability of storage descriptor bindings (storage_rw.h, docs/DESIGN.md WP11b): the post_create hooks that
// reflect shader modules and pipelines and hang the results off the wrappers.
//
//   VkShaderModule        ShaderInfo: the module's storage bindings, reflected once at creation (cached by module).
//   VkDescriptorSetLayout DslInfo (shared with the pipeline layouts and descriptor sets made from it).
//   VkPipelineLayout      PlInfo.
// A pipeline maps each stage's bindings through its layout to the set layouts. Shader objects (VK_EXT_shader_object) are
// hidden by the mirror allow-list and are not reflected; ray tracing pipelines are not reflected (their bindings stay unknown,
// counted as possibly written).
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <new>
#include <vector>

#include "common/log.h"
#include "generated/mirror_cmds.h"
#include "layer/mirror/chain.h"
#include "layer/mirror/runtime.h"
#include "layer/mirror/spirv_reflect.h"
#include "layer/mirror/state.h"
#include "layer/mirror/storage_rw.h"

namespace wdb::mirror {

namespace {

struct ShaderInfo {
    bool ok = false;  // the module parsed (false: its bindings stay unknown)
    bool bda = false;  // Stage 2b P5: OpCapability PhysicalStorageBufferAddresses (the recon's bda_cmds)
    bool bdaw = false;  // ruling 60: it writes through a PhysicalStorageBuffer pointer (spirv::stores_physical)
    std::vector<spirv::StorageBinding> found;
};

// Reflection cost (MIRROR_REFLECT, at device destroy).
struct ReflectTotals {
    std::atomic<uint64_t> modules{0}, inline_stages{0}, words{0}, ns_total{0}, ns_max{0}, failed{0};
    // Ruling 60: pipelines (compute, and graphics with shader stages) by what they may write (kFlagPipeBufW, kFlagPipeNoReflect,
    // kFlagPipeBdaW), and how many were made at all.
    std::atomic<uint64_t> pipes{0}, pipes_bufw{0}, pipes_unreflected{0}, pipes_bdaw{0};
};
ReflectTotals& totals() {
    static ReflectTotals t;
    return t;
}

void reflect(const uint32_t* code, size_t bytes, ShaderInfo* out) {
    const uint64_t t0 = mono_ns();
    out->ok = spirv::reflect_storage(code, bytes / 4, &out->found);
    out->bda = spirv::has_capability(code, bytes / 4, spirv::kCapPhysicalStorageBufferAddresses);
    out->bdaw = out->bda && spirv::stores_physical(code, bytes / 4);
    const uint64_t dt = mono_ns() - t0;
    ReflectTotals& t = totals();
    t.words.fetch_add(bytes / 4, std::memory_order_relaxed);
    t.ns_total.fetch_add(dt, std::memory_order_relaxed);
    uint64_t prev = t.ns_max.load(std::memory_order_relaxed);
    while (dt > prev && !t.ns_max.compare_exchange_weak(prev, dt, std::memory_order_relaxed)) {
    }
    if (!out->ok) t.failed.fetch_add(1, std::memory_order_relaxed);
}

template <class H>
Wrapped* checked_out(const H* out) {
    return out ? checked(*out) : nullptr;
}

PlInfo* pl_info(const Wrapped* w) { return w && w->magic_type == wrap_magic<VkPipelineLayout>() ? static_cast<PlInfo*>(w->ext) : nullptr; }

// A reflected stage changed a binding's class. For a MUTABLE_EXT binding (vkd3d-proton's bindless heaps: SRVs and UAVs alias one
// binding) the split is coarse: one writing shader makes the whole heap binding writable. Logged at the first classification
// and when it becomes writable (at most two lines per binding).
void on_rw_change(const DslInfo& d, uint32_t binding, BindRw now) {
    if (!d.is_mutable(binding)) return;
    WDB_LOG_INFO("MIRROR_REFLECT mutable_binding layout=%u binding=%u rw=%s", d.id(), binding, to_string(now));
}

// One stage of a pipeline made with `pl`: its module's cached bindings, or an inline module (maintenance5) reflected now.
// A module identifier (VK_EXT_shader_module_identifier) has no code: its bindings stay unknown.
// Stage 2b P5: the recon's pipeline flags of one stage (kFlagPipeUav: it may write storage descriptors or could not be reflected;
// kFlagPipeBda: it may access device addresses).
uint8_t stage_flags(const ShaderInfo& si, const PlInfo*) {
    uint8_t f = si.bda ? kFlagPipeBda : 0;
    if (si.bdaw) f = static_cast<uint8_t>(f | kFlagPipeBdaW);
    if (!si.ok) return static_cast<uint8_t>(f | kFlagPipeUav | kFlagPipeNoReflect);
    for (const spirv::StorageBinding& b : si.found) {
        if (!b.writable) continue;
        f = static_cast<uint8_t>(f | kFlagPipeUav);
        if (may_write_buffer(b)) f = static_cast<uint8_t>(f | kFlagPipeBufW);
    }
    return f;
}
constexpr uint8_t kNoReflect = kFlagPipeUav | kFlagPipeNoReflect;  // a stage the layer could not read
void count_pipe(uint8_t f) {
    ReflectTotals& t = totals();
    t.pipes.fetch_add(1, std::memory_order_relaxed);
    if (f & kFlagPipeBufW) t.pipes_bufw.fetch_add(1, std::memory_order_relaxed);
    if (f & kFlagPipeNoReflect) t.pipes_unreflected.fetch_add(1, std::memory_order_relaxed);
    if (f & kFlagPipeBdaW) t.pipes_bdaw.fetch_add(1, std::memory_order_relaxed);
}

// Review F3: what the stage may write, into the pipeline's PipeRw (bindings a stage declares writable that may hold a buffer; a
// stage that could not be read counts as writing every binding).
void note_stage_rw(const ShaderInfo* si, PipeRw* pr) {
    if (!pr) return;
    if (!si || !si->ok) {
        pr->all = true;
        return;
    }
    if (si->bdaw) pr->bdaw = true;
    for (const spirv::StorageBinding& b : si->found)
        if (b.writable && may_write_buffer(b)) pr->add(b.set, b.binding);
}

// Returns the stage's recon flags (stage_flags).
uint8_t apply_stage(const PlInfo* pl, const VkPipelineShaderStageCreateInfo& st, PipeRw* pr) {
    if (const Wrapped* m = checked(st.module)) {
        const auto* si = static_cast<const ShaderInfo*>(m->ext);
        if (si && si->ok && pl) pl->apply(si->found, on_rw_change);
        note_stage_rw(si, pr);
        return si ? stage_flags(*si, pl) : kNoReflect;
    }
    const auto* inl = reinterpret_cast<const VkShaderModuleCreateInfo*>(find_chain_node(st.pNext, VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO));
    if (!inl || !inl->pCode) {
        note_stage_rw(nullptr, pr);
        return kNoReflect;
    }
    totals().inline_stages.fetch_add(1, std::memory_order_relaxed);
    ShaderInfo si;
    reflect(inl->pCode, inl->codeSize, &si);
    if (si.ok && pl) pl->apply(si.found, on_rw_change);
    note_stage_rw(&si, pr);
    return stage_flags(si, pl);
}

// Hangs pr off the pipeline wrapper when it says the pipeline may write something (else frees it).
void attach_rw(Wrapped* pw, PipeRw* pr) {
    if (!pr) return;
    pr->finish();
    if (!pw || !pr->any() || pw->ext) {
        delete pr;
        return;
    }
    pw->ext = pr;
}

}  // namespace

void on_create_shader_module(VkDevice, const VkShaderModuleCreateInfo* ci, const VkAllocationCallbacks*, VkShaderModule* out) {
    guard_void("on_create_shader_module", [&] {
        Wrapped* w = checked_out(out);
        if (!w || !ci || !ci->pCode) return;
        auto* si = new (std::nothrow) ShaderInfo;
        if (!si) return;
        totals().modules.fetch_add(1, std::memory_order_relaxed);
        reflect(ci->pCode, ci->codeSize, si);
        w->ext = si;
    });
}

void on_create_set_layout(VkDevice, const VkDescriptorSetLayoutCreateInfo* ci, const VkAllocationCallbacks*, VkDescriptorSetLayout* out) {
    guard_void("on_create_set_layout", [&] {
        Wrapped* w = checked_out(out);
        if (!w || !ci) return;
        w->ext = DslInfo::make(ci->pBindings, ci->bindingCount);
        if (w->ext) static_cast<DslInfo*>(w->ext)->set_update_after_bind((ci->flags & VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT) != 0);
    });
}

void on_create_pipeline_layout(VkDevice, const VkPipelineLayoutCreateInfo* ci, const VkAllocationCallbacks*, VkPipelineLayout* out) {
    guard_void("on_create_pipeline_layout", [&] {
        Wrapped* w = checked_out(out);
        if (!w || !ci) return;
        std::vector<DslInfo*> sets(ci->setLayoutCount, nullptr);
        for (uint32_t i = 0; ci->pSetLayouts && i < ci->setLayoutCount; ++i) sets[i] = set_layout_info(checked(ci->pSetLayouts[i]));
        w->ext = PlInfo::make(sets.data(), ci->setLayoutCount);
    });
}

void on_create_graphics_pipelines(VkDevice, VkPipelineCache, uint32_t n, const VkGraphicsPipelineCreateInfo* ci, const VkAllocationCallbacks*, VkPipeline* out) {
    guard_void("on_create_graphics_pipelines", [&] {
        for (uint32_t i = 0; ci && out && i < n; ++i) {
            if (!out[i]) continue;
            // A pipeline library without shader stages ignores pStages and layout (runtime.h gpl_needs).
            Wrapped* pw = checked(out[i]);
            uint8_t f = 0;
            auto* pr = new (std::nothrow) PipeRw;  // review F3 (null on out of memory: the pipeline then counts as writing everything bound)
            if (!pr && pw) wflags_or(pw, kFlagPipeNoReflect);
            // A pipeline linked from libraries carries their flags (Stage 2b P5, the recon's uav_cmds / bda_cmds) and what they write.
            if (const auto* li = reinterpret_cast<const VkPipelineLibraryCreateInfoKHR*>(find_chain_node(ci[i].pNext, VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR)))
                for (uint32_t k = 0; li->pLibraries && k < li->libraryCount; ++k)
                    if (const Wrapped* lw = checked(li->pLibraries[k])) {
                        f = static_cast<uint8_t>(f | (wflags(lw) & (kFlagPipeUav | kFlagPipeBda | kFlagPipeBufAny)));
                        if (pr && lw->ext) pr->merge(*static_cast<const PipeRw*>(lw->ext));
                        if (pr && (wflags(lw) & kFlagPipeNoReflect)) pr->all = true;
                    }
            if (gpl_needs(ci[i].pNext, VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT | VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT)) {
                const PlInfo* pl = pl_info(checked(ci[i].layout));
                for (uint32_t s = 0; ci[i].pStages && s < ci[i].stageCount; ++s) f = static_cast<uint8_t>(f | apply_stage(pl, ci[i].pStages[s], pr));
                count_pipe(f);
            }
            if (pw && f) wflags_or(pw, f);
            attach_rw(pw, pr);
        }
    });
}

void on_create_compute_pipelines(VkDevice, VkPipelineCache, uint32_t n, const VkComputePipelineCreateInfo* ci, const VkAllocationCallbacks*, VkPipeline* out) {
    guard_void("on_create_compute_pipelines", [&] {
        for (uint32_t i = 0; ci && out && i < n; ++i) {
            if (!out[i]) continue;
            auto* pr = new (std::nothrow) PipeRw;  // review F3
            const uint8_t f = apply_stage(pl_info(checked(ci[i].layout)), ci[i].stage, pr);
            count_pipe(f);
            Wrapped* pw = checked(out[i]);
            if (pw && f) wflags_or(pw, f);
            if (!pr && pw) wflags_or(pw, kFlagPipeNoReflect);
            attach_rw(pw, pr);
        }
    });
}

DslInfo* set_layout_info(const Wrapped* layout) {
    return layout && layout->magic_type == wrap_magic<VkDescriptorSetLayout>() ? static_cast<DslInfo*>(layout->ext) : nullptr;
}

const DslInfo* storage_layout_of(const UnwrapCtx& c, const Wrapped* set) {
    if (set) {
        if (set->magic_type != wrap_magic<VkDescriptorSet>() || !set->ext) return nullptr;
        return static_cast<const DescSetExt*>(set->ext)->layout;
    }
    const PlInfo* pl = pl_info(c.push_layout);
    return pl ? pl->set(c.push_set) : nullptr;
}

void wrapped_storage_free(Wrapped* w) {
    if (!w->ext) return;
    switch (static_cast<WrapType>(w->magic_type & 0xffffu)) {
        case WrapType::VkShaderModule: delete static_cast<ShaderInfo*>(w->ext); break;
        case WrapType::VkDescriptorSetLayout: static_cast<DslInfo*>(w->ext)->release(); break;
        case WrapType::VkPipelineLayout: static_cast<PlInfo*>(w->ext)->release(); break;
        case WrapType::VkPipeline: delete static_cast<PipeRw*>(w->ext); break;
        default: break;
    }
}

void log_reflect_totals() {
    const ReflectTotals& t = totals();
    const uint64_t mods = t.modules.load(std::memory_order_relaxed), inl = t.inline_stages.load(std::memory_order_relaxed);
    if (mods == 0 && inl == 0) return;
    WDB_LOG_INFO("MIRROR_REFLECT modules=%llu inline_stages=%llu words=%llu us_total=%llu us_max=%llu failed=%llu pipes=%llu pipes_bufw=%llu "
                 "pipes_unreflected=%llu pipes_bdaw=%llu", static_cast<unsigned long long>(mods),
                 static_cast<unsigned long long>(inl), static_cast<unsigned long long>(t.words.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(t.ns_total.load(std::memory_order_relaxed) / 1000),
                 static_cast<unsigned long long>(t.ns_max.load(std::memory_order_relaxed) / 1000), static_cast<unsigned long long>(t.failed.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(t.pipes.load(std::memory_order_relaxed)), static_cast<unsigned long long>(t.pipes_bufw.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(t.pipes_unreflected.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(t.pipes_bdaw.load(std::memory_order_relaxed)));
}

}  // namespace wdb::mirror
