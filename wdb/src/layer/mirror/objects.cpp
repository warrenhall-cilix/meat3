// Mirror mode, per-object hand-written commands: descriptor pools and sets, descriptor update templates (blob
// rewrite per device), debug names and tags, private data, and the wrapper extension teardown hook.
#include <mutex>
#include <unordered_map>

#include "generated/mirror_cmds.h"
#include "generated/mirror_unwrap.h"
#include "layer/mirror/afr_depsync.h"
#include "layer/mirror/afr_results.h"
#include "layer/mirror/chain.h"
#include "layer/mirror/memory.h"
#include "layer/mirror/dep.h"
#include "layer/mirror/state.h"
#include "layer/mirror/storage_rw.h"
#include "layer/mirror/template_blob.h"

namespace wdb::mirror {
namespace {

// ---- descriptor pools and sets ---------------------------------------------------------------------------

DescPoolExt* dpool_ext(Wrapped* pool) {
    if (!pool->ext) pool->ext = new (std::nothrow) DescPoolExt{};
    return static_cast<DescPoolExt*>(pool->ext);
}
DescSetExt* set_ext(Wrapped* set) { return static_cast<DescSetExt*>(set->ext); }

bool link_set(DescPoolExt* pe, Wrapped* pool, Wrapped* set, DslInfo* layout) {
    DescSetExt* se = descset_slab().alloc();
    if (!se) return false;
    se->pool = pool;
    se->layout = layout;  // a reference (released with the set)
    if (layout) layout->retain();
    SpinGuard g(pe->mu);
    se->next = pe->head;
    if (pe->head) set_ext(pe->head)->prev = set;
    pe->head = set;
    set->ext = se;
    return true;
}

void unlink_set(Wrapped* set) {
    DescSetExt* se = set_ext(set);
    if (!se || !se->pool) return;  // the pool was reset or destroyed: the list is gone
    auto* pe = static_cast<DescPoolExt*>(se->pool->ext);
    if (!pe) return;
    SpinGuard g(pe->mu);
    if (se->prev) set_ext(se->prev)->next = se->next;
    else if (pe->head == set) pe->head = se->next;
    if (se->next) set_ext(se->next)->prev = se->prev;
    se->prev = se->next = nullptr;
}

// Releases every set wrapper allocated from the pool (reset / destroy: the sets die with the pool).
void release_pool_sets(Wrapped* pool) {
    auto* pe = static_cast<DescPoolExt*>(pool->ext);
    if (!pe) return;
    Wrapped* list;
    {
        SpinGuard g(pe->mu);
        list = pe->head;
        pe->head = nullptr;
    }
    while (list) {
        Wrapped* nx = set_ext(list)->next;
        set_ext(list)->pool = nullptr;  // do not unlink from the (gone) list
        release_wrapped(list);
        list = nx;
    }
}

// ---- layer-side private data ------------------------------------------------------------------------------
// Keyed by the application's object handle (a Wrapped* for wrapped types), then by slot. The store lives here, not on
// the devices: a Wrapped being released purges its entries (kFlagPrivData, wrapped_priv_free). Limitation: destroying a
// private data slot does not purge the entries written through it (the generated vkDestroyPrivateDataSlot has no hook).
struct PrivStore {
    std::mutex mu;
    std::unordered_multimap<uint64_t, std::pair<uint64_t, uint64_t>> by_obj;  // object -> (slot, data)
};
PrivStore& priv_store() {
    static PrivStore* p = new PrivStore;
    return *p;
}

void priv_set(uint64_t obj, uint64_t slot, uint64_t data) {
    PrivStore& s = priv_store();
    std::lock_guard<std::mutex> lk(s.mu);
    auto r = s.by_obj.equal_range(obj);
    for (auto it = r.first; it != r.second; ++it)
        if (it->second.first == slot) {
            it->second.second = data;
            return;
        }
    s.by_obj.emplace(obj, std::make_pair(slot, data));
}
uint64_t priv_get(uint64_t obj, uint64_t slot) {
    PrivStore& s = priv_store();
    std::lock_guard<std::mutex> lk(s.mu);
    auto r = s.by_obj.equal_range(obj);
    for (auto it = r.first; it != r.second; ++it)
        if (it->second.first == slot) return it->second.second;
    return 0;
}

// ---- object type -> wrapper type ------------------------------------------------------------------------

// WrapType (1..kWrapTypeCount) of a VkObjectType, 0 if the type is not a wrapped one.
uint32_t wrap_type_of(VkObjectType t) {
    for (uint32_t i = 1; i <= kWrapTypeCount; ++i)
        if (kWrapObjectType[i] == t) return i;
    return 0;
}

// VkDebugReportObjectTypeEXT -> VkObjectType: identical numbers for the core types and the extension types the
// layer wraps; the swapchain (and the instance-level ones) differ.
VkObjectType object_type_of_report(VkDebugReportObjectTypeEXT t) {
    if (t == VK_DEBUG_REPORT_OBJECT_TYPE_SWAPCHAIN_KHR_EXT) return VK_OBJECT_TYPE_SWAPCHAIN_KHR;
    if (t == VK_DEBUG_REPORT_OBJECT_TYPE_SURFACE_KHR_EXT) return VK_OBJECT_TYPE_SURFACE_KHR;
    if (t == VK_DEBUG_REPORT_OBJECT_TYPE_DEBUG_REPORT_CALLBACK_EXT_EXT) return VK_OBJECT_TYPE_DEBUG_REPORT_CALLBACK_EXT;
    return static_cast<VkObjectType>(static_cast<int>(t));
}

enum class Obj : uint8_t { Mapped, Missing };

// The handle of an application object on device d. Wrapped types map through the wrapper; the device, queues and
// command buffers map to B's counterparts; everything else (instance-level) is A's and exists only on A.
Obj resolve_object(MDev& md, VkObjectType type, uint64_t handle, uint32_t d, uint64_t* out) {
    if (uint32_t wt = wrap_type_of(type)) {
        Wrapped* w = as_wrapped(handle);
        if (!handle || (w->magic_type & 0xffffu) != wt || (w->magic_type & 0xffff0000u) != kWrapMagic) return Obj::Missing;
        if (((static_cast<uint32_t>(w->mask) >> d) & 1u) == 0) return Obj::Missing;
        *out = w->real[d];
        return Obj::Mapped;
    }
    if (d == 0) {
        *out = handle;
        return Obj::Mapped;
    }
    switch (type) {
        case VK_OBJECT_TYPE_DEVICE: *out = handle_bits(md.dev[1]); return Obj::Mapped;
        case VK_OBJECT_TYPE_QUEUE: {
            QueueEntry e;
            if (!find_queue(md, handle_from<VkQueue>(handle), &e)) return Obj::Missing;
            *out = handle_bits(e.b);
            return Obj::Mapped;
        }
        case VK_OBJECT_TYPE_COMMAND_BUFFER: {
            CbState* st = cb_state(handle_from<VkCommandBuffer>(handle));
            if (!st || !st->cb[1]) return Obj::Missing;
            *out = handle_bits(st->cb[1]);
            return Obj::Mapped;
        }
        default: return Obj::Missing;  // instance-level objects (surface, messenger, ...) have no B counterpart
    }
}

template <class Info, class Set>
VkResult set_object_info(MDev& md, const Info* info, VkObjectType type, uint64_t handle, Set&& set_field, PFN_vkVoidFunction const fns[2],
                         VkResult (*call)(PFN_vkVoidFunction, VkDevice, const Info*)) {
    VkResult res = VK_SUCCESS;
    for (uint32_t d = 0; d < 2; ++d) {
        if (d == 1 && !md.b_usable()) break;
        const BSanctioned bs(d == 1);  // gated: in flight (runtime.h)
        uint64_t real;
        if (resolve_object(md, type, handle, d, &real) != Obj::Mapped) continue;
        Info copy = *info;
        set_field(copy, real);
        if (!fns[d]) continue;
        VkResult r = call(fns[d], md.dev[d], &copy);
        if (d == 0) res = r;  // names / tags are debugging aids: a B failure does not fail the call
    }
    return res;
}

VkResult name_call(PFN_vkVoidFunction f, VkDevice dev, const VkDebugUtilsObjectNameInfoEXT* i) { return reinterpret_cast<PFN_vkSetDebugUtilsObjectNameEXT>(f)(dev, i); }
VkResult tag_call(PFN_vkVoidFunction f, VkDevice dev, const VkDebugUtilsObjectTagInfoEXT* i) { return reinterpret_cast<PFN_vkSetDebugUtilsObjectTagEXT>(f)(dev, i); }
VkResult mname_call(PFN_vkVoidFunction f, VkDevice dev, const VkDebugMarkerObjectNameInfoEXT* i) { return reinterpret_cast<PFN_vkDebugMarkerSetObjectNameEXT>(f)(dev, i); }
VkResult mtag_call(PFN_vkVoidFunction f, VkDevice dev, const VkDebugMarkerObjectTagInfoEXT* i) { return reinterpret_cast<PFN_vkDebugMarkerSetObjectTagEXT>(f)(dev, i); }

PFN_vkVoidFunction as_void(PFN_vkSetDebugUtilsObjectNameEXT f) { return reinterpret_cast<PFN_vkVoidFunction>(f); }
PFN_vkVoidFunction as_void(PFN_vkSetDebugUtilsObjectTagEXT f) { return reinterpret_cast<PFN_vkVoidFunction>(f); }
PFN_vkVoidFunction as_void(PFN_vkDebugMarkerSetObjectNameEXT f) { return reinterpret_cast<PFN_vkVoidFunction>(f); }
PFN_vkVoidFunction as_void(PFN_vkDebugMarkerSetObjectTagEXT f) { return reinterpret_cast<PFN_vkVoidFunction>(f); }

// A VkCommandBuffer-level command's two real targets, for the push-template commands below.
struct CbTargets {
    CbEntry* e = nullptr;
    bool ok = false;
};

}  // namespace

// ---- wrapper teardown hooks (runtime.h) --------------------------------------------------------------------

void wrapped_ext_free(Wrapped* w) {
    switch (static_cast<WrapType>(w->magic_type & 0xffffu)) {
        case WrapType::VkCommandPool: wrapped_pool_free(w); break;
        case WrapType::VkDescriptorPool:
            release_pool_sets(w);
            delete static_cast<DescPoolExt*>(w->ext);
            break;
        case WrapType::VkDescriptorSet:
            unlink_set(w);
            if (DescSetExt* se = set_ext(w)) {
                if (se->layout) se->layout->release();
                delete __atomic_load_n(&se->rec, __ATOMIC_ACQUIRE);  // upload-class storage entries (memory.cpp)
            }
            descset_slab().release(set_ext(w));
            break;
        case WrapType::VkDescriptorUpdateTemplate: delete static_cast<TemplateInfo*>(w->ext); break;
        case WrapType::VkSwapchainKHR: wrapped_swapchain_free(w); break;
        case WrapType::VkQueryPool: afr_query_pool_free(w); break;  // Stage 2b P4: a covered pool's owners (afr_results.cpp)
        case WrapType::VkDeviceMemory:
        case WrapType::VkBuffer:  // BufExt: GPU-write detector accounting and the WDB_VERIFY twin
        case WrapType::VkImage:
        case WrapType::VkFramebuffer: wrapped_memory_free(w); break;  // memory.cpp
        case WrapType::VkShaderModule:
        case WrapType::VkDescriptorSetLayout:
        case WrapType::VkPipelineLayout:
        case WrapType::VkPipeline: wrapped_storage_free(w); break;  // storage_rw.cpp (a pipeline's PipeRw, review F3)
        // VkBufferView / VkImageView: ext names the buffer / image wrapper (inherit_upload_flag), not owned
        default: break;
    }
    w->ext = nullptr;
}

void wrapped_priv_free(Wrapped* w) {
    PrivStore& s = priv_store();
    std::lock_guard<std::mutex> lk(s.mu);
    s.by_obj.erase(handle_bits(reinterpret_cast<uintptr_t>(w)));
}

// ---- descriptor set layout support (chaos exec I17: under a pair B is asked too; supported AND, variable count min) ------------
namespace {
void layout_support(VkDevice device, const VkDescriptorSetLayoutCreateInfo* ci, VkDescriptorSetLayoutSupport* out, bool khr, const char* name, uint32_t id) {
    MDev* md = md_of_device(device);
    if (!md || !ci || !out) return;
    ArenaScope arena;
    const VkDescriptorSetLayoutCreateInfo* a[2] = {};
    for (uint32_t d = 0; d < 2; ++d) {
        if (d == 1 && !(md->hetero && b_live(md))) break;
        UnwrapCtx c(name, id);
        c.filter_ok = true;
        a[d] = fix_ptr(ci, d, c, fix_VkDescriptorSetLayoutCreateInfo);
        if (!c.ok() || c.missing) {
            if (d == 0) {
                count_drop(id, c.ok() ? DropReason::MissingOnA : c.err_reason);
                return;
            }
            a[1] = nullptr;  // an immutable sampler that is not on B: A's answer stands
        }
    }
    auto fn = [&](uint32_t d) { return khr ? dtab(md, d)->GetDescriptorSetLayoutSupportKHR : dtab(md, d)->GetDescriptorSetLayoutSupport; };
    if (!fn(0)) {
        count_drop(id, DropReason::NoEntryPoint);
        return;
    }
    fn(0)(md->dev[0], a[0], out);
    if (!a[1]) return;
    auto* va = const_cast<VkDescriptorSetVariableDescriptorCountLayoutSupport*>(reinterpret_cast<const VkDescriptorSetVariableDescriptorCountLayoutSupport*>(
        find_chain_node(out->pNext, VK_STRUCTURE_TYPE_DESCRIPTOR_SET_VARIABLE_DESCRIPTOR_COUNT_LAYOUT_SUPPORT)));
    VkDescriptorSetVariableDescriptorCountLayoutSupport vb{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_VARIABLE_DESCRIPTOR_COUNT_LAYOUT_SUPPORT, nullptr, 0};
    VkDescriptorSetLayoutSupport b{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_SUPPORT, va ? &vb : nullptr, VK_FALSE};
    auto fb = fn(1) ? fn(1) : (khr ? dtab(md, 1)->GetDescriptorSetLayoutSupport : dtab(md, 1)->GetDescriptorSetLayoutSupportKHR);
    if (!fb) return;
    {
        const BSanctioned bs;  // gated: in flight
        fb(md->dev[1], a[1], &b);
    }
    const hetero::LayoutSupport m = hetero::merge_layout_support({out->supported == VK_TRUE, va != nullptr, va ? va->maxVariableDescriptorCount : 0},
                                                                {b.supported == VK_TRUE, va != nullptr, vb.maxVariableDescriptorCount});
    out->supported = m.supported ? VK_TRUE : VK_FALSE;
    if (va) va->maxVariableDescriptorCount = m.max_var;
}
}  // namespace

VKAPI_ATTR void VKAPI_CALL hw_vkGetDescriptorSetLayoutSupport(VkDevice device, const VkDescriptorSetLayoutCreateInfo* ci, VkDescriptorSetLayoutSupport* out) {
    guard_void("vkGetDescriptorSetLayoutSupport", [&] { layout_support(device, ci, out, false, "vkGetDescriptorSetLayoutSupport", kCmd_vkGetDescriptorSetLayoutSupport); });
}
VKAPI_ATTR void VKAPI_CALL hw_vkGetDescriptorSetLayoutSupportKHR(VkDevice device, const VkDescriptorSetLayoutCreateInfo* ci, VkDescriptorSetLayoutSupport* out) {
    guard_void("vkGetDescriptorSetLayoutSupportKHR", [&] {
        layout_support(device, ci, out, true, "vkGetDescriptorSetLayoutSupportKHR", kCmd_vkGetDescriptorSetLayoutSupportKHR);
    });
}

// ---- descriptor pools and sets ------------------------------------------------------------------------------

VKAPI_ATTR VkResult VKAPI_CALL hw_vkAllocateDescriptorSets(VkDevice device, const VkDescriptorSetAllocateInfo* ai, VkDescriptorSet* out) {
    return guard_ret<VkResult>("vkAllocateDescriptorSets", VK_ERROR_OUT_OF_HOST_MEMORY, [&]() -> VkResult {
        MDev* md = md_of_device(device);
        if (!md || !ai || !out) return VK_ERROR_UNKNOWN;
        Wrapped* pool = checked(ai->descriptorPool);
        if (!pool) {
            log_bad_magic("vkAllocateDescriptorSets");
            count_drop(kCmd_vkAllocateDescriptorSets, DropReason::BadMagic);
            return VK_ERROR_UNKNOWN;
        }
        const uint32_t n = ai->descriptorSetCount;
        ArenaScope arena;
        VkDescriptorSet* real[2] = {thread_arena().alloc_array<VkDescriptorSet>(n ? n : 1), thread_arena().alloc_array<VkDescriptorSet>(n ? n : 1)};
        if (!real[0] || !real[1]) return VK_ERROR_OUT_OF_HOST_MEMORY;
        for (uint32_t i = 0; i < n; ++i) real[0][i] = real[1][i] = VK_NULL_HANDLE;
        uint8_t mask = kMaskBoth;
        VkResult r[2] = {VK_SUCCESS, VK_SUCCESS};
        for (uint32_t d = 0; d < 2; ++d) {
            UnwrapCtx c("vkAllocateDescriptorSets", kCmd_vkAllocateDescriptorSets);
            auto* a = fix_ptr(ai, d, c, fix_VkDescriptorSetAllocateInfo);
            if (a) const_cast<VkDescriptorSetAllocateInfo*>(a)->pNext = walk_pnext(ai->pNext, d, c);
            if (!c.ok()) {
                count_drop(kCmd_vkAllocateDescriptorSets, c.err_reason);
                return c.err;
            }
            if (d == 0) {
                mask = c.in_mask;
                if (!md->b_usable()) mask = static_cast<uint8_t>(mask & kMaskA);
            }
            if (((static_cast<uint32_t>(mask) >> d) & 1u) == 0) continue;
            const BSanctioned bs(d == 1);  // B was in use when `mask` was taken: in flight
            r[d] = dtab(md, d)->AllocateDescriptorSets(md->dev[d], a, real[d]);
            if (r[d] != VK_SUCCESS) break;
        }
        if (md->report.caps.hetero && (mask & kMaskB) && r[0] == VK_SUCCESS && r[1] != VK_SUCCESS) {
            // chaos exec (3.8.1 item 7, VII8): pool accounting differs between drivers; a B-only pool failure degrades B and the
            // sets are A's alone
            (void)b_failed(*md, "vkAllocateDescriptorSets", r[1], r[0], "chaos_b_error");
            mask = kMaskA;
            r[1] = VK_SUCCESS;
            for (uint32_t i = 0; i < n; ++i) real[1][i] = VK_NULL_HANDLE;
        }
        VkResult res = worse(r[0], r[1]);
        auto undo = [&](uint32_t upto) {  // frees what was allocated (best effort: needs FREE_DESCRIPTOR_SET_BIT on the pool)
            const BSanctioned rollback;
            for (int d = 1; d >= 0; --d) {
                if (r[d] != VK_SUCCESS || !real[d][0] || !((mask >> d) & 1)) continue;
                dtab(md, static_cast<uint32_t>(d))->FreeDescriptorSets(md->dev[d], handle_from<VkDescriptorPool>(pool->real[d]), upto, real[d]);
            }
        };
        if (res != VK_SUCCESS) {
            for (uint32_t i = 0; i < n; ++i) out[i] = VK_NULL_HANDLE;
            if (r[0] == VK_SUCCESS || r[1] == VK_SUCCESS) undo(n);
            return res;
        }
        DescPoolExt* pe = dpool_ext(pool);
        uint32_t made = 0;
        for (; pe && made < n; ++made) {
            VkDescriptorSet w = new_wrapped<VkDescriptorSet>(handle_bits(real[0][made]), handle_bits(real[1][made]), mask);
            if (!w) break;
            if (!link_set(pe, pool, as_wrapped(w), set_layout_info(ai->pSetLayouts ? checked(ai->pSetLayouts[made]) : nullptr))) {
                release_wrapped(as_wrapped(w));
                break;
            }
            out[made] = w;
        }
        if (made != n) {
            for (uint32_t i = 0; i < made; ++i) {
                release_wrapped(as_wrapped(out[i]));
                out[i] = VK_NULL_HANDLE;
            }
            undo(n);
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        return VK_SUCCESS;
    });
}

VKAPI_ATTR VkResult VKAPI_CALL hw_vkFreeDescriptorSets(VkDevice device, VkDescriptorPool descriptorPool, uint32_t n, const VkDescriptorSet* sets) {
    return guard_ret<VkResult>("vkFreeDescriptorSets", VK_ERROR_OUT_OF_HOST_MEMORY, [&]() -> VkResult {
        MDev* md = md_of_device(device);
        Wrapped* pool = checked(descriptorPool);
        if (!md || !pool) return VK_ERROR_UNKNOWN;
        ArenaScope arena;
        VkDescriptorSet* real[2] = {thread_arena().alloc_array<VkDescriptorSet>(n ? n : 1), thread_arena().alloc_array<VkDescriptorSet>(n ? n : 1)};
        if (!real[0] || !real[1]) return VK_ERROR_OUT_OF_HOST_MEMORY;
        uint32_t k[2] = {0, 0};
        for (uint32_t i = 0; i < n; ++i) {
            Wrapped* w = checked(sets[i]);
            if (!w) continue;
            for (uint32_t d = 0; d < 2; ++d)
                if ((w->mask >> d) & 1u) real[d][k[d]++] = handle_from<VkDescriptorSet>(w->real[d]);
        }
        VkResult res = VK_SUCCESS;
        for (int d = 1; d >= 0; --d) {  // B then A
            if (!k[d] || (d == 1 && !md->b_usable())) continue;  // invariant 22: B's sets go with B's pool
            const BSanctioned bs(d == 1);
            const VkResult rd = dtab(md, static_cast<uint32_t>(d))->FreeDescriptorSets(md->dev[d], handle_from<VkDescriptorPool>(pool->real[d]), k[d], real[d]);
            if (d == 1 && rd < 0 && md->report.caps.hetero) (void)b_failed(*md, "vkFreeDescriptorSets", rd, VK_SUCCESS, "chaos_b_error");  // VII9
            else res = worse(rd, res);
        }
        for (uint32_t i = 0; i < n; ++i)
            if (Wrapped* w = checked(sets[i])) release_wrapped(w);
        return res;
    });
}

VKAPI_ATTR VkResult VKAPI_CALL hw_vkResetDescriptorPool(VkDevice device, VkDescriptorPool descriptorPool, VkDescriptorPoolResetFlags flags) {
    return guard_ret<VkResult>("vkResetDescriptorPool", VK_ERROR_OUT_OF_HOST_MEMORY, [&]() -> VkResult {
        MDev* md = md_of_device(device);
        Wrapped* pool = checked(descriptorPool);
        if (!md || !pool) return VK_ERROR_UNKNOWN;
        VkResult res = VK_SUCCESS;
        for (int d = 1; d >= 0; --d) {
            if (!((pool->mask >> d) & 1) || (d == 1 && !md->b_usable())) continue;  // invariant 22
            const BSanctioned bs(d == 1);
            const VkResult rd = dtab(md, static_cast<uint32_t>(d))->ResetDescriptorPool(md->dev[d], handle_from<VkDescriptorPool>(pool->real[d]), flags);
            if (d == 1 && rd < 0 && md->report.caps.hetero) (void)b_failed(*md, "vkResetDescriptorPool", rd, VK_SUCCESS, "chaos_b_error");  // VII9
            else res = worse(rd, res);
        }
        release_pool_sets(pool);
        return res;
    });
}

VKAPI_ATTR void VKAPI_CALL hw_vkDestroyDescriptorPool(VkDevice device, VkDescriptorPool descriptorPool, const VkAllocationCallbacks* alloc) {
    guard_void("vkDestroyDescriptorPool", [&] {
        if (!descriptorPool) return;
        MDev* md = md_of_device(device);
        Wrapped* pool = checked(descriptorPool);
        if (!pool) {
            log_bad_magic("vkDestroyDescriptorPool");
            return;
        }
        if (!md) return;
        for (int d = 1; d >= 0; --d) {
            if (!((pool->mask >> d) & 1)) continue;
            const VkDescriptorPool h = handle_from<VkDescriptorPool>(pool->real[d]);
            if (d == 1 && b_defer(*md, deferred_destroy(md->tab[1]->DestroyDescriptorPool, h, alloc))) continue;  // invariant 22
            md->tab[d]->DestroyDescriptorPool(md->dev[d], h, alloc);
        }
        release_wrapped(pool);  // its sets go with it (wrapped_ext_free)
    });
}

// ---- descriptor update templates -----------------------------------------------------------------------------

namespace {
VkResult create_template(VkDevice device, const VkDescriptorUpdateTemplateCreateInfo* ci, const VkAllocationCallbacks* alloc,
                         VkDescriptorUpdateTemplate* out, bool khr) {
    MDev* md = md_of_device(device);
    if (!md || !ci || !out) return VK_ERROR_UNKNOWN;
    const uint32_t id = khr ? kCmd_vkCreateDescriptorUpdateTemplateKHR : kCmd_vkCreateDescriptorUpdateTemplate;
    auto info = std::make_unique<TemplateInfo>();
    VkDescriptorType bad{};
    if (!make_template_info(*ci, info.get(), &bad)) {
        count_drop(id, DropReason::Unsupported);
        return VK_ERROR_FEATURE_NOT_PRESENT;
    }
    ArenaScope arena;
    UnwrapCtx c[2] = {UnwrapCtx(khr ? "vkCreateDescriptorUpdateTemplateKHR" : "vkCreateDescriptorUpdateTemplate", id),
                      UnwrapCtx(khr ? "vkCreateDescriptorUpdateTemplateKHR" : "vkCreateDescriptorUpdateTemplate", id)};
    const VkDescriptorUpdateTemplateCreateInfo* a[2];
    for (uint32_t d = 0; d < 2; ++d) {
        a[d] = fix_ptr(ci, d, c[d], fix_VkDescriptorUpdateTemplateCreateInfo);
        if (!c[d].ok()) {
            count_drop(id, c[d].err_reason);
            return c[d].err;
        }
    }
    Wrapped* w = nullptr;
    VkResult r = create_wrapped<VkDescriptorUpdateTemplate>(
        *md, c[0].in_mask, out,
        [&](uint32_t d, VkDescriptorUpdateTemplate* h) {
            const VkuDeviceDispatchTable* tb = dtab(md, d);
            auto fn = khr ? tb->CreateDescriptorUpdateTemplateKHR : tb->CreateDescriptorUpdateTemplate;
            return fn ? fn(md->dev[d], a[d], alloc, h) : VK_ERROR_EXTENSION_NOT_PRESENT;
        },
        [&](uint32_t d, VkDescriptorUpdateTemplate h) {
            const VkuDeviceDispatchTable* tb = dtab(md, d);
            auto fn = khr ? tb->DestroyDescriptorUpdateTemplateKHR : tb->DestroyDescriptorUpdateTemplate;
            if (fn) fn(md->dev[d], h, alloc);
        },
        &w);
    if (r >= 0 && w) w->ext = info.release();
    return r;
}

void destroy_template(VkDevice device, VkDescriptorUpdateTemplate t, const VkAllocationCallbacks* alloc, bool khr) {
    if (!t) return;
    MDev* md = md_of_device(device);
    Wrapped* w = checked(t);
    if (!w) {
        log_bad_magic("vkDestroyDescriptorUpdateTemplate");
        return;
    }
    if (!md) return;
    for (int d = 1; d >= 0; --d) {
        if (!((w->mask >> d) & 1)) continue;
        auto fn = khr ? md->tab[d]->DestroyDescriptorUpdateTemplateKHR : md->tab[d]->DestroyDescriptorUpdateTemplate;
        if (!fn) continue;
        const VkDescriptorUpdateTemplate h = handle_from<VkDescriptorUpdateTemplate>(w->real[d]);
        if (d == 1 && b_defer(*md, deferred_destroy(fn, h, alloc))) continue;  // invariant 22
        fn(md->dev[d], h, alloc);
    }
    release_wrapped(w);
}

void update_with_template(VkDevice device, VkDescriptorSet set, VkDescriptorUpdateTemplate t, const void* data, bool khr) {
    MDev* md = md_of_device(device);
    Wrapped* sw = checked(set);
    Wrapped* tw = checked(t);
    const uint32_t id = khr ? kCmd_vkUpdateDescriptorSetWithTemplateKHR : kCmd_vkUpdateDescriptorSetWithTemplate;
    if (!md || !sw || !tw || !tw->ext) {
        count_drop(id, md ? DropReason::BadMagic : DropReason::NoState);
        return;
    }
    const auto& info = *static_cast<const TemplateInfo*>(tw->ext);
    for (uint32_t d = 0; d < 2; ++d) {
        if (d == 1 && !md->b_usable()) break;
        const BSanctioned bs(d == 1);  // gated: in flight
        if (!(((sw->mask & tw->mask) >> d) & 1)) {
            count_drop(id, d ? DropReason::MissingOnB : DropReason::MissingOnA);
            continue;
        }
        ArenaScope arena;
        UnwrapCtx c(khr ? "vkUpdateDescriptorSetWithTemplateKHR" : "vkUpdateDescriptorSetWithTemplate", id);
        c.tmpl_set = sw;
        const void* blob = rewrite_template_blob(info, data, d, c);
        if (!c.ok()) {
            count_drop(id, c.err_reason);
            return;
        }
        if (c.missing) {
            count_drop(id, d ? DropReason::MissingOnB : DropReason::MissingOnA);  // a descriptor names an object that is not on d
            continue;
        }
        const VkuDeviceDispatchTable* tb = dtab(md, d);
        auto fn = khr ? tb->UpdateDescriptorSetWithTemplateKHR : tb->UpdateDescriptorSetWithTemplate;
        if (!fn) {
            count_drop(id, DropReason::NoEntryPoint);
            continue;
        }
        fn(md->dev[d], handle_from<VkDescriptorSet>(sw->real[d]), handle_from<VkDescriptorUpdateTemplate>(tw->real[d]), blob);
    }
}

void push_with_template(VkCommandBuffer cb, VkDescriptorUpdateTemplate t, VkPipelineLayout layout, uint32_t set, const void* data, uint32_t id, const char* name,
                        bool khr) {
    CbEntry* e = cb_map().find(reinterpret_cast<uintptr_t>(cb));
    Wrapped* tw = checked(t);
    Wrapped* lw = checked(layout);
    if (!e || !tw || !lw || !tw->ext) {
        count_drop(id, e ? DropReason::BadMagic : DropReason::NoState);
        return;
    }
    const MDev* md = static_cast<const MDev*>(e->dev);
    const auto& info = *static_cast<const TemplateInfo*>(tw->ext);
    static constexpr CmdScope kScope{ScopeRole::None, ScopeKind::Render, false};
    for (uint32_t d = 0; d < 2; ++d) {
        if (d == 1 && !b_gate(e, id, kScope)) break;
        const BSanctioned bs(d == 1);  // gated: in flight
        if (!(((tw->mask & lw->mask) >> d) & 1)) {
            if (d == 1) b_dropped_missing(e, id, kScope);
            else count_drop(id, DropReason::MissingOnA);
            continue;
        }
        ArenaScope arena;
        UnwrapCtx c(name, id);
        c.push_layout = lw;
        c.push_set = set;
        c.push_st = e;
        const void* blob = rewrite_template_blob(info, data, d, c);
        if (!c.ok()) {
            count_drop(id, c.err_reason);
            break;
        }
        if (c.missing) {
            if (d == 1) b_dropped_missing(e, id, kScope);
            else count_drop(id, DropReason::MissingOnA);
            continue;
        }
        const VkuDeviceDispatchTable* tb = dtab(md, d);
        auto fn = khr ? tb->CmdPushDescriptorSetWithTemplateKHR : tb->CmdPushDescriptorSetWithTemplate;
        if (!fn) {
            count_drop(id, DropReason::NoEntryPoint);
            continue;
        }
        fn(d ? e->cb[1] : cb, handle_from<VkDescriptorUpdateTemplate>(tw->real[d]), handle_from<VkPipelineLayout>(lw->real[d]), set, blob);
    }
}

void push_with_template2(VkCommandBuffer cb, const VkPushDescriptorSetWithTemplateInfo* pi, uint32_t id, const char* name, bool khr) {
    CbEntry* e = cb_map().find(reinterpret_cast<uintptr_t>(cb));
    Wrapped* tw = pi ? checked(pi->descriptorUpdateTemplate) : nullptr;
    if (!e || !tw || !tw->ext) {
        count_drop(id, e ? DropReason::BadMagic : DropReason::NoState);
        return;
    }
    const MDev* md = static_cast<const MDev*>(e->dev);
    const auto& info = *static_cast<const TemplateInfo*>(tw->ext);
    static constexpr CmdScope kScope{ScopeRole::None, ScopeKind::Render, false};
    for (uint32_t d = 0; d < 2; ++d) {
        if (d == 1 && !b_gate(e, id, kScope)) break;
        const BSanctioned bs(d == 1);  // gated: in flight
        ArenaScope arena;
        UnwrapCtx c(name, id);
        c.push_layout = checked(pi->layout);
        c.push_set = pi->set;
        c.push_st = e;
        auto* o = fix_ptr(pi, d, c, fixo_VkPushDescriptorSetWithTemplateInfo);
        const void* blob = o ? rewrite_template_blob(info, pi->pData, d, c) : nullptr;
        if (!c.ok()) {
            count_drop(id, c.err_reason);
            break;
        }
        if (c.missing) {
            if (d == 1) b_dropped_missing(e, id, kScope);
            else count_drop(id, DropReason::MissingOnA);
            continue;
        }
        VkPushDescriptorSetWithTemplateInfo copy = *o;
        copy.pData = blob;
        const VkuDeviceDispatchTable* tb = dtab(md, d);
        auto fn = khr ? tb->CmdPushDescriptorSetWithTemplate2KHR : tb->CmdPushDescriptorSetWithTemplate2;
        if (!fn) {
            count_drop(id, DropReason::NoEntryPoint);
            continue;
        }
        fn(d ? e->cb[1] : cb, &copy);
    }
}
}  // namespace

VKAPI_ATTR VkResult VKAPI_CALL hw_vkCreateDescriptorUpdateTemplate(VkDevice d, const VkDescriptorUpdateTemplateCreateInfo* ci, const VkAllocationCallbacks* a, VkDescriptorUpdateTemplate* o) {
    return guard_ret<VkResult>("vkCreateDescriptorUpdateTemplate", VK_ERROR_OUT_OF_HOST_MEMORY, [&] { return create_template(d, ci, a, o, false); });
}
VKAPI_ATTR VkResult VKAPI_CALL hw_vkCreateDescriptorUpdateTemplateKHR(VkDevice d, const VkDescriptorUpdateTemplateCreateInfo* ci, const VkAllocationCallbacks* a, VkDescriptorUpdateTemplate* o) {
    return guard_ret<VkResult>("vkCreateDescriptorUpdateTemplateKHR", VK_ERROR_OUT_OF_HOST_MEMORY, [&] { return create_template(d, ci, a, o, true); });
}
VKAPI_ATTR void VKAPI_CALL hw_vkDestroyDescriptorUpdateTemplate(VkDevice d, VkDescriptorUpdateTemplate t, const VkAllocationCallbacks* a) {
    guard_void("vkDestroyDescriptorUpdateTemplate", [&] { destroy_template(d, t, a, false); });
}
VKAPI_ATTR void VKAPI_CALL hw_vkDestroyDescriptorUpdateTemplateKHR(VkDevice d, VkDescriptorUpdateTemplate t, const VkAllocationCallbacks* a) {
    guard_void("vkDestroyDescriptorUpdateTemplateKHR", [&] { destroy_template(d, t, a, true); });
}
VKAPI_ATTR void VKAPI_CALL hw_vkUpdateDescriptorSetWithTemplate(VkDevice d, VkDescriptorSet s, VkDescriptorUpdateTemplate t, const void* data) {
    guard_void("vkUpdateDescriptorSetWithTemplate", [&] { update_with_template(d, s, t, data, false); });
}
VKAPI_ATTR void VKAPI_CALL hw_vkUpdateDescriptorSetWithTemplateKHR(VkDevice d, VkDescriptorSet s, VkDescriptorUpdateTemplate t, const void* data) {
    guard_void("vkUpdateDescriptorSetWithTemplateKHR", [&] { update_with_template(d, s, t, data, true); });
}
VKAPI_ATTR void VKAPI_CALL hw_vkCmdPushDescriptorSetWithTemplate(VkCommandBuffer cb, VkDescriptorUpdateTemplate t, VkPipelineLayout l, uint32_t set, const void* data) {
    guard_void("vkCmdPushDescriptorSetWithTemplate", [&] {
        dep::note_push_template(cb);  // Stage 2b P5: push_tmpl
        push_with_template(cb, t, l, set, data, kCmd_vkCmdPushDescriptorSetWithTemplate, "vkCmdPushDescriptorSetWithTemplate", false); });
}
VKAPI_ATTR void VKAPI_CALL hw_vkCmdPushDescriptorSetWithTemplateKHR(VkCommandBuffer cb, VkDescriptorUpdateTemplate t, VkPipelineLayout l, uint32_t set, const void* data) {
    guard_void("vkCmdPushDescriptorSetWithTemplateKHR", [&] {
        dep::note_push_template(cb);  // Stage 2b P5: push_tmpl
        push_with_template(cb, t, l, set, data, kCmd_vkCmdPushDescriptorSetWithTemplateKHR, "vkCmdPushDescriptorSetWithTemplateKHR", true); });
}
VKAPI_ATTR void VKAPI_CALL hw_vkCmdPushDescriptorSetWithTemplate2(VkCommandBuffer cb, const VkPushDescriptorSetWithTemplateInfo* pi) {
    guard_void("vkCmdPushDescriptorSetWithTemplate2", [&] {
        dep::note_push_template(cb);  // Stage 2b P5: push_tmpl
        push_with_template2(cb, pi, kCmd_vkCmdPushDescriptorSetWithTemplate2, "vkCmdPushDescriptorSetWithTemplate2", false); });
}
VKAPI_ATTR void VKAPI_CALL hw_vkCmdPushDescriptorSetWithTemplate2KHR(VkCommandBuffer cb, const VkPushDescriptorSetWithTemplateInfo* pi) {
    guard_void("vkCmdPushDescriptorSetWithTemplate2KHR", [&] {
        dep::note_push_template(cb);  // Stage 2b P5: push_tmpl
        push_with_template2(cb, pi, kCmd_vkCmdPushDescriptorSetWithTemplate2KHR, "vkCmdPushDescriptorSetWithTemplate2KHR", true); });
}

// ---- debug names / tags ----------------------------------------------------------------------------------------

VKAPI_ATTR VkResult VKAPI_CALL hw_vkSetDebugUtilsObjectNameEXT(VkDevice device, const VkDebugUtilsObjectNameInfoEXT* info) {
    return guard_ret<VkResult>("vkSetDebugUtilsObjectNameEXT", VK_ERROR_OUT_OF_HOST_MEMORY, [&]() -> VkResult {
        MDev* md = md_of_device(device);
        if (!md || !info) return VK_ERROR_UNKNOWN;
        PFN_vkVoidFunction fns[2] = {as_void(md->tab[0]->SetDebugUtilsObjectNameEXT), as_void(md->tab[1]->SetDebugUtilsObjectNameEXT)};
        mem_note_name(*md, info->objectType, info->objectHandle, info->pObjectName);  // GPU-write detector log lines (name=)
        dep::on_name(*md, info->objectType, info->objectHandle, info->pObjectName);   // the recon's AFR_DEP_TOP / AFR_DEP_RES name=
        afr::dsync::on_name(*md, info->objectType, info->objectHandle, info->pObjectName);  // Stage 2b P6 (first cut: logged only)
        return set_object_info<VkDebugUtilsObjectNameInfoEXT>(*md, info, info->objectType, info->objectHandle,
                                                              [](VkDebugUtilsObjectNameInfoEXT& c, uint64_t h) { c.objectHandle = h; }, fns, name_call);
    });
}
VKAPI_ATTR VkResult VKAPI_CALL hw_vkSetDebugUtilsObjectTagEXT(VkDevice device, const VkDebugUtilsObjectTagInfoEXT* info) {
    return guard_ret<VkResult>("vkSetDebugUtilsObjectTagEXT", VK_ERROR_OUT_OF_HOST_MEMORY, [&]() -> VkResult {
        MDev* md = md_of_device(device);
        if (!md || !info) return VK_ERROR_UNKNOWN;
        PFN_vkVoidFunction fns[2] = {as_void(md->tab[0]->SetDebugUtilsObjectTagEXT), as_void(md->tab[1]->SetDebugUtilsObjectTagEXT)};
        return set_object_info<VkDebugUtilsObjectTagInfoEXT>(*md, info, info->objectType, info->objectHandle,
                                                             [](VkDebugUtilsObjectTagInfoEXT& c, uint64_t h) { c.objectHandle = h; }, fns, tag_call);
    });
}
VKAPI_ATTR VkResult VKAPI_CALL hw_vkDebugMarkerSetObjectNameEXT(VkDevice device, const VkDebugMarkerObjectNameInfoEXT* info) {
    return guard_ret<VkResult>("vkDebugMarkerSetObjectNameEXT", VK_ERROR_OUT_OF_HOST_MEMORY, [&]() -> VkResult {
        MDev* md = md_of_device(device);
        if (!md || !info) return VK_ERROR_UNKNOWN;
        PFN_vkVoidFunction fns[2] = {as_void(md->tab[0]->DebugMarkerSetObjectNameEXT), as_void(md->tab[1]->DebugMarkerSetObjectNameEXT)};
        mem_note_name(*md, object_type_of_report(info->objectType), info->object, info->pObjectName);
        dep::on_name(*md, object_type_of_report(info->objectType), info->object, info->pObjectName);
        return set_object_info<VkDebugMarkerObjectNameInfoEXT>(*md, info, object_type_of_report(info->objectType), info->object,
                                                               [](VkDebugMarkerObjectNameInfoEXT& c, uint64_t h) { c.object = h; }, fns, mname_call);
    });
}
VKAPI_ATTR VkResult VKAPI_CALL hw_vkDebugMarkerSetObjectTagEXT(VkDevice device, const VkDebugMarkerObjectTagInfoEXT* info) {
    return guard_ret<VkResult>("vkDebugMarkerSetObjectTagEXT", VK_ERROR_OUT_OF_HOST_MEMORY, [&]() -> VkResult {
        MDev* md = md_of_device(device);
        if (!md || !info) return VK_ERROR_UNKNOWN;
        PFN_vkVoidFunction fns[2] = {as_void(md->tab[0]->DebugMarkerSetObjectTagEXT), as_void(md->tab[1]->DebugMarkerSetObjectTagEXT)};
        return set_object_info<VkDebugMarkerObjectTagInfoEXT>(*md, info, object_type_of_report(info->objectType), info->object,
                                                              [](VkDebugMarkerObjectTagInfoEXT& c, uint64_t h) { c.object = h; }, fns, mtag_call);
    });
}

// ---- private data (layer side) ---------------------------------------------------------------------------------

namespace {
VkResult set_private(VkObjectType type, uint64_t obj, VkPrivateDataSlot slot, uint64_t data) {
    (void)type;
    Wrapped* sw = checked(slot);
    if (!sw) return VK_ERROR_UNKNOWN;
    if (uint32_t wt = wrap_type_of(type)) {
        Wrapped* w = as_wrapped(obj);
        if (!obj || (w->magic_type & 0xffffu) != wt || (w->magic_type & 0xffff0000u) != kWrapMagic) return VK_ERROR_UNKNOWN;
        wflags_or(w, kFlagPrivData);  // released wrappers purge their data
    }
    priv_set(obj, handle_bits(reinterpret_cast<uintptr_t>(sw)), data);
    return VK_SUCCESS;
}
void get_private(uint64_t obj, VkPrivateDataSlot slot, uint64_t* out) {
    Wrapped* sw = checked(slot);
    *out = sw ? priv_get(obj, handle_bits(reinterpret_cast<uintptr_t>(sw))) : 0;
}
}  // namespace

VKAPI_ATTR VkResult VKAPI_CALL hw_vkSetPrivateData(VkDevice, VkObjectType t, uint64_t o, VkPrivateDataSlot s, uint64_t d) {
    return guard_ret<VkResult>("vkSetPrivateData", VK_ERROR_OUT_OF_HOST_MEMORY, [&] { return set_private(t, o, s, d); });
}
VKAPI_ATTR VkResult VKAPI_CALL hw_vkSetPrivateDataEXT(VkDevice, VkObjectType t, uint64_t o, VkPrivateDataSlot s, uint64_t d) {
    return guard_ret<VkResult>("vkSetPrivateDataEXT", VK_ERROR_OUT_OF_HOST_MEMORY, [&] { return set_private(t, o, s, d); });
}
VKAPI_ATTR void VKAPI_CALL hw_vkGetPrivateData(VkDevice, VkObjectType, uint64_t o, VkPrivateDataSlot s, uint64_t* out) {
    if (out) guard_void("vkGetPrivateData", [&] { get_private(o, s, out); });
}
VKAPI_ATTR void VKAPI_CALL hw_vkGetPrivateDataEXT(VkDevice, VkObjectType, uint64_t o, VkPrivateDataSlot s, uint64_t* out) {
    if (out) guard_void("vkGetPrivateDataEXT", [&] { get_private(o, s, out); });
}

}  // namespace wdb::mirror
