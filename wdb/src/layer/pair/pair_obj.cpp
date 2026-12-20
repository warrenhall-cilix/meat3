// Pair mode: the per-handle tables (design 9.1 pair_obj.cpp). Every kind of object a table keys on has its create and its destroy
// hook here (PMR-16): create overwrites the whole entry, destroy erases it BEFORE the driver call (after it the handle may be
// reused by another thread's create). Keys are the application's raw handles.
//   memory           its property flags (a transfer into host-visible memory is a side effect: one card)
//   buffers          bound, host-visible, storage usage (unbound or unknown counts as host-visible: the safe direction); PMR-8's
//                    storage buffers on host-visible, host-cached (non-upload) memory are counted while they live
//   images           bound to host-visible memory (a transfer into one is a side effect), swapchain images (left out of twins)
//   query pools      their type (timestamp pools: kPcTs, the rest kPcQuery)
//   shader modules   may write a buffer (ruling 60's reflection, spirv_reflect.h)
//   pipelines        may write a buffer (their stages, inline SPIR-V and pipeline libraries included: PMR-3)
//   command pools    their command buffers (destroying a pool frees them)
//   command buffers  PCb (pair_state.h); their twins are freed with them
//   swapchains       their images
//   descriptor sets  whether a storage (texel) buffer descriptor written into them is in host-visible memory (M1R-11: a shader store
//                    into host-visible memory from both cards); buffer views and update templates for it. A set is overwritten at
//                    allocation (a reused handle starts clean) and only ever gains the bit while it lives (the safe side)
#include <algorithm>
#include <cstring>
#include <mutex>
#include <type_traits>
#include <vector>

#include "common/log.h"
#include "common/sigdefer.h"
#include "layer/guard.h"
#include "layer/mirror/spirv_reflect.h"
#include "layer/pair/pair_diag.h"
#include "layer/pair/pair_internal.h"

namespace wdb::pair {
namespace {

using Lock = std::lock_guard<CountedMutex>;  // Tables::mu / amu (round 15: counted)

const void* find_struct(const void* chain, VkStructureType t) {
    for (auto* s = static_cast<const VkBaseInStructure*>(chain); s; s = s->pNext)
        if (s->sType == t) return s;
    return nullptr;
}

// One stage: its module from the table, else inline SPIR-V in its pNext (maintenance5), else unknown (counts as writing).
bool stage_writes(const Tables& t, const VkPipelineShaderStageCreateInfo& st) {
    if (st.module != VK_NULL_HANDLE) {
        auto it = t.modules.find(st.module);
        return it == t.modules.end() || it->second;
    }
    if (auto* mci = static_cast<const VkShaderModuleCreateInfo*>(find_struct(st.pNext, VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO)))
        return module_may_write_buffer(mci->pCode, mci->codeSize);
    return true;
}

// Round 12 (VK_EXT_shader_module_identifier, WDB_PAIR_SHOW=shader_module_identifier): a stage with no module and no inline SPIR-V (made from
// a module identifier) cannot be reflected; stage_writes / stage_addr already take it as writing (the safe side): counted.
bool stage_unreflected(const VkPipelineShaderStageCreateInfo& st) {
    return st.module == VK_NULL_HANDLE && !find_struct(st.pNext, VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
}

// Round 8 (row 12): may this stage store through a buffer device address? An unknown module, or inline SPIR-V that cannot be read: yes.
bool stage_addr(const Tables& t, const VkPipelineShaderStageCreateInfo& st) {
    if (st.module != VK_NULL_HANDLE) return t.modules.find(st.module) == t.modules.end() || t.modules_addr.count(st.module) != 0;
    if (auto* mci = static_cast<const VkShaderModuleCreateInfo*>(find_struct(st.pNext, VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO)))
        return mirror::spirv::stores_physical(mci->pCode, mci->codeSize / 4);
    return true;
}

// A pipeline's libraries: `bit` is kPipeWrites (the placement) or kPipeClassW (the class model); an unknown library counts as writing.
bool libs_write(const Tables& t, const VkPipelineLibraryCreateInfoKHR* li, uint32_t bit) {
    if (!li) return false;
    for (uint32_t i = 0; i < li->libraryCount; ++i) {
        const uint32_t v = t.pipes.get(handle_key(li->pLibraries[i]));
        if (!v || (v & bit)) return true;
    }
    return false;
}
bool libraries_write(const Tables& t, const void* pnext, uint32_t bit = kPipeWrites) {
    return libs_write(t, static_cast<const VkPipelineLibraryCreateInfoKHR*>(find_struct(pnext, VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR)), bit);
}

// ---- memory, buffers, images -------------------------------------------------------------------------------------------------
VKAPI_ATTR VkResult VKAPI_CALL pair_AllocateMemory(VkDevice d, const VkMemoryAllocateInfo* ai, const VkAllocationCallbacks* a, VkDeviceMemory* m) {
    Hit h = hit(d);
    const VkResult r = h.dd->table.AllocateMemory(d, ai, a, m);
    if (r == VK_SUCCESS && h.pd && ai) {
        guarded("pair_AllocateMemory", [&] {
            uint32_t f = ai->memoryTypeIndex < h.pd->mem_count ? h.pd->mem_flags[ai->memoryTypeIndex] : VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
            // round 8 (row 12): host-visible memory with device addresses (a store through an address may land there); device-local memory
            // allocated for export (per card on the pair driver, whose export of it is refused: counted only)
            auto* fi = static_cast<const VkMemoryAllocateFlagsInfo*>(find_struct(ai->pNext, VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO));
            if ((f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) && fi && (fi->flags & VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT)) {
                f |= kMemHvBda;
                h.pd->hv_bda_live.fetch_add(1, std::memory_order_relaxed);
            }
            if (!(f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) && find_struct(ai->pNext, VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO))
                h.pd->c.mem_export_dl.fetch_add(1, std::memory_order_relaxed);
            Lock lk(h.pd->t.mu);
            h.pd->t.mem[*m] = f;
        });
    }
    return r;
}
VKAPI_ATTR void VKAPI_CALL pair_FreeMemory(VkDevice d, VkDeviceMemory m, const VkAllocationCallbacks* a) {
    Hit h = hit(d);
    if (h.pd && m) guarded("pair_FreeMemory", [&] {
        if (h.pd->diag) diag_memory_gone(*h.pd, m);  // WDB_PAIR_DIAG_BUFCMP: a copy in flight that reads it is waited for
        Lock lk(h.pd->t.mu);
        auto it = h.pd->t.mem.find(m);
        if (it != h.pd->t.mem.end() && (it->second & kMemHvBda)) h.pd->hv_bda_live.fetch_sub(1, std::memory_order_relaxed);
        if (it != h.pd->t.mem.end()) h.pd->t.mem.erase(it);
    });
    h.dd->table.FreeMemory(d, m, a);
}
// Unknown memory counts as host-visible (the safe side for a transfer destination).
uint32_t mem_flags(PDev& pd, VkDeviceMemory m) {
    Lock lk(pd.t.mu);
    auto it = pd.t.mem.find(m);
    return it == pd.t.mem.end() ? VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT : it->second;
}
VKAPI_ATTR VkResult VKAPI_CALL pair_CreateBuffer(VkDevice d, const VkBufferCreateInfo* ci, const VkAllocationCallbacks* a, VkBuffer* b) {
    Hit h = hit(d);
    const VkResult r = h.dd->table.CreateBuffer(d, ci, a, b);
    if (r == VK_SUCCESS && h.pd) guarded("pair_CreateBuffer", [&] {
        const bool storage = ci && (ci->usage & (VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT));
        h.pd->t.bufs.set(handle_key(*b), kBufKnown | (storage ? kBufStorage : 0u));
        if (h.pd->rt && ci) {  // round 6 (F4 / F9): the size, for the address map
            Lock lk(h.pd->t.amu);
            h.pd->t.buf_size[handle_key(*b)] = ci->size;
        }
        if (h.pd->diag) diag_buffer(*h.pd, *b, ci);
        if (h.pd->wset && ci) h.pd->wset->buffer_made(handle_key(*b), ci->size);  // WDB_PAIR_DIAG_WSET
    });
    return r;
}
VKAPI_ATTR void VKAPI_CALL pair_DestroyBuffer(VkDevice d, VkBuffer b, const VkAllocationCallbacks* a) {
    Hit h = hit(d);
    if (h.pd && b) guarded("pair_DestroyBuffer", [&] {
        if (h.pd->diag) diag_buffer_gone(*h.pd, b);
        if (h.pd->wset) h.pd->wset->buffer_gone(handle_key(b));
        if (h.pd->t.bufs.erase(handle_key(b)) & kBufHvStorage) h.pd->hv_storage_live.fetch_sub(1, std::memory_order_relaxed);
        if (h.pd->rt) {  // round 6: its address leaves the map
            Lock lk(h.pd->t.amu);
            const uint64_t k = handle_key(b);
            h.pd->t.buf_size.erase(k);
            auto it = h.pd->t.buf_addr.find(k);
            if (it != h.pd->t.buf_addr.end()) {
                auto at = h.pd->t.addrs.find(it->second);
                if (at != h.pd->t.addrs.end() && at->second.second == k) h.pd->t.addrs.erase(at);
                h.pd->t.buf_addr.erase(it);
            }
        }
    });
    h.dd->table.DestroyBuffer(d, b, a);
}
void note_bind(PDev& pd, VkBuffer b, VkDeviceMemory m) {
    const uint32_t f = mem_flags(pd, m);
    const uint32_t before = pd.t.bufs.get(handle_key(b));
    uint32_t bits = kBufKnown | kBufBound | ((f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) ? kBufHv : 0u);
    // round 14 (M14-GPUWAIT.md): readback-class memory (host-cached system memory, not device-local): pair_logic.h gw_to_b
    if ((f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) && (f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) && !(f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
        bits |= kBufHvRb;
    // PMR-8: a storage buffer on host-visible, host-cached memory (not the write-combined type a Direct3D upload heap uses) can be written
    // by a both-run shader from both cards; counted while it lives
    if ((before & kBufStorage) && (f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) && (f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) && !(before & kBufHvStorage)) {
        bits |= kBufHvStorage;
        pd.hv_storage_live.fetch_add(1, std::memory_order_relaxed);
    }
    pd.t.bufs.add(handle_key(b), bits);
    if (pd.diag) diag_buffer_bind(pd, b, m, f);
}
VKAPI_ATTR VkResult VKAPI_CALL pair_BindBufferMemory(VkDevice d, VkBuffer b, VkDeviceMemory m, VkDeviceSize off) {
    Hit h = hit(d);
    const VkResult r = h.dd->table.BindBufferMemory(d, b, m, off);
    if (r == VK_SUCCESS && h.pd) guarded("pair_BindBufferMemory", [&] { note_bind(*h.pd, b, m); });
    return r;
}
VkResult bind2(VkDevice d, uint32_t n, const VkBindBufferMemoryInfo* bi, PFN_vkBindBufferMemory2 VkuDeviceDispatchTable::*fn) {
    Hit h = hit(d);
    const VkResult r = (h.dd->table.*fn)(d, n, bi);
    if (r == VK_SUCCESS && h.pd) guarded("pair_BindBufferMemory2", [&] {
        for (uint32_t i = 0; i < n; ++i) note_bind(*h.pd, bi[i].buffer, bi[i].memory);
    });
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL pair_BindBufferMemory2(VkDevice d, uint32_t n, const VkBindBufferMemoryInfo* bi) {
    return bind2(d, n, bi, &VkuDeviceDispatchTable::BindBufferMemory2);
}
VKAPI_ATTR VkResult VKAPI_CALL pair_BindBufferMemory2KHR(VkDevice d, uint32_t n, const VkBindBufferMemoryInfo* bi) {
    return bind2(d, n, bi, &VkuDeviceDispatchTable::BindBufferMemory2KHR);
}
VKAPI_ATTR VkResult VKAPI_CALL pair_CreateImage(VkDevice d, const VkImageCreateInfo* ci, const VkAllocationCallbacks* a, VkImage* i) {
    Hit h = hit(d);
    const VkResult r = h.dd->table.CreateImage(d, ci, a, i);
    if (r == VK_SUCCESS && h.pd) guarded("pair_CreateImage", [&] {
        h.pd->t.images.set(handle_key(*i), kImgKnown);
        if (h.pd->wset && ci) h.pd->wset->image_made(handle_key(*i), *ci);  // WDB_PAIR_DIAG_WSET
    });
    return r;
}
VKAPI_ATTR void VKAPI_CALL pair_DestroyImage(VkDevice d, VkImage i, const VkAllocationCallbacks* a) {
    Hit h = hit(d);
    if (h.pd && i) guarded("pair_DestroyImage", [&] {
        if (h.pd->t.images.erase(handle_key(i)) & kImgHvLive) h.pd->hv_img_live.fetch_sub(1, std::memory_order_relaxed);  // round 12
        if (h.pd->wset) h.pd->wset->image_gone(handle_key(i));
    });
    h.dd->table.DestroyImage(d, i, a);
}
void note_image_bind(PDev& pd, VkImage i, VkDeviceMemory m) {
    const uint32_t f = mem_flags(pd, m);
    const bool hv = (f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0;
    // round 12: images in host-visible memory alive (with descriptor buffers the L3 count asks only whether one lives)
    const bool count = hv && !(pd.t.images.get(handle_key(i)) & kImgHvLive);
    pd.t.images.add(handle_key(i), kImgKnown | kImgBound | (hv ? kImgHv : 0u) | (count ? kImgHvLive : 0u));
    if (count) pd.hv_img_live.fetch_add(1, std::memory_order_relaxed);
}
VKAPI_ATTR VkResult VKAPI_CALL pair_BindImageMemory(VkDevice d, VkImage i, VkDeviceMemory m, VkDeviceSize off) {
    Hit h = hit(d);
    const VkResult r = h.dd->table.BindImageMemory(d, i, m, off);
    if (r == VK_SUCCESS && h.pd) guarded("pair_BindImageMemory", [&] { note_image_bind(*h.pd, i, m); });
    return r;
}
VkResult ibind2(VkDevice d, uint32_t n, const VkBindImageMemoryInfo* bi, PFN_vkBindImageMemory2 VkuDeviceDispatchTable::*fn) {
    Hit h = hit(d);
    const VkResult r = (h.dd->table.*fn)(d, n, bi);
    if (r == VK_SUCCESS && h.pd) guarded("pair_BindImageMemory2", [&] {
        for (uint32_t k = 0; k < n; ++k)
            if (bi[k].memory) note_image_bind(*h.pd, bi[k].image, bi[k].memory);  // a swapchain bind (VkBindImageMemorySwapchainInfoKHR) has none
    });
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL pair_BindImageMemory2(VkDevice d, uint32_t n, const VkBindImageMemoryInfo* bi) {
    return ibind2(d, n, bi, &VkuDeviceDispatchTable::BindImageMemory2);
}
VKAPI_ATTR VkResult VKAPI_CALL pair_BindImageMemory2KHR(VkDevice d, uint32_t n, const VkBindImageMemoryInfo* bi) {
    return ibind2(d, n, bi, &VkuDeviceDispatchTable::BindImageMemory2KHR);
}
// Swapchain images: a transfer into one is left out of the twin (design 4.5: the other card's copy is never presented; vkd3d's
// present blit)
VKAPI_ATTR VkResult VKAPI_CALL pair_GetSwapchainImagesKHR(VkDevice d, VkSwapchainKHR sc, uint32_t* n, VkImage* out) {
    Hit h = hit(d);
    const VkResult r = h.dd->table.GetSwapchainImagesKHR(d, sc, n, out);
    if (r >= 0 && out && n && h.pd) guarded("pair_GetSwapchainImagesKHR", [&] {
        Lock lk(h.pd->t.mu);
        std::vector<VkImage>& v = h.pd->t.swapchains[sc];
        for (uint32_t i = 0; i < *n; ++i) {
            h.pd->t.images.set(handle_key(out[i]), kImgKnown | kImgBound | kImgSwap);
            if (std::find(v.begin(), v.end(), out[i]) == v.end()) v.push_back(out[i]);
        }
    });
    return r;
}
VKAPI_ATTR void VKAPI_CALL pair_DestroySwapchainKHR(VkDevice d, VkSwapchainKHR sc, const VkAllocationCallbacks* a) {
    Hit h = hit(d);
    if (h.pd && sc) guarded("pair_DestroySwapchainKHR", [&] {
        Lock lk(h.pd->t.mu);
        auto it = h.pd->t.swapchains.find(sc);
        if (it == h.pd->t.swapchains.end()) return;
        for (VkImage i : it->second) h.pd->t.images.erase(handle_key(i));
        h.pd->t.swapchains.erase(it);
    });
    h.dd->table.DestroySwapchainKHR(d, sc, a);
}

// ---- query pools --------------------------------------------------------------------------------------------------------------
VKAPI_ATTR VkResult VKAPI_CALL pair_CreateQueryPool(VkDevice d, const VkQueryPoolCreateInfo* ci, const VkAllocationCallbacks* a, VkQueryPool* q) {
    Hit h = hit(d);
    const VkResult r = h.dd->table.CreateQueryPool(d, ci, a, q);
    if (r == VK_SUCCESS && h.pd && ci) guarded("pair_CreateQueryPool", [&] {
        h.pd->t.qpools.set(handle_key(*q), kQpKnown | (ci->queryType == VK_QUERY_TYPE_TIMESTAMP ? kQpTs : 0u));
    });
    return r;
}
VKAPI_ATTR void VKAPI_CALL pair_DestroyQueryPool(VkDevice d, VkQueryPool q, const VkAllocationCallbacks* a) {
    Hit h = hit(d);
    if (h.pd && q) guarded("pair_DestroyQueryPool", [&] {
        h.pd->t.qpools.erase(handle_key(q));
        std::lock_guard<std::mutex> lk(h.pd->qp_mu);  // round 12b: its pending whole touches (a re-created handle starts clean)
        h.pd->qp_pend.erase(handle_key(q));
        h.pd->qp_last1.erase(handle_key(q));  // round 13 (L12-3)
    });
    h.dd->table.DestroyQueryPool(d, q, a);
}

// ---- shader modules, pipelines ------------------------------------------------------------------------------------------------
VKAPI_ATTR VkResult VKAPI_CALL pair_CreateShaderModule(VkDevice d, const VkShaderModuleCreateInfo* ci, const VkAllocationCallbacks* a,
                                                       VkShaderModule* m) {
    Hit h = hit(d);
    const VkResult r = h.dd->table.CreateShaderModule(d, ci, a, m);
    if (r == VK_SUCCESS && h.pd && ci) guarded("pair_CreateShaderModule", [&] {
        const bool w = module_may_write_buffer(ci->pCode, ci->codeSize);
        const bool addr = h.pd->xwait && (!ci->pCode || mirror::spirv::stores_physical(ci->pCode, ci->codeSize / 4));  // round 8 (row 12)
        if (h.pd->diag) diag_module(*h.pd, *m, ci->pCode, ci->codeSize);
        if (h.pd->po) po_module(*h.pd, *m, ci->pCode, ci->codeSize, w);  // round 19: its hash (WDB_PAIR_PIPE_OWNER / DIAG_PIPES / DIAG_SPV)
        Lock lk(h.pd->t.mu);
        h.pd->t.modules[*m] = w;
        if (addr) h.pd->t.modules_addr.insert(*m);
        else h.pd->t.modules_addr.erase(*m);
    });
    return r;
}
VKAPI_ATTR void VKAPI_CALL pair_DestroyShaderModule(VkDevice d, VkShaderModule m, const VkAllocationCallbacks* a) {
    Hit h = hit(d);
    if (h.pd && m) guarded("pair_DestroyShaderModule", [&] {
        if (h.pd->po) po_module_gone(*h.pd, m);  // round 19
        Lock lk(h.pd->t.mu);
        h.pd->t.modules.erase(m);
        h.pd->t.modules_addr.erase(m);
    });
    h.dd->table.DestroyShaderModule(d, m, a);
}
template <class CI>
void note_pipes(PDev& pd, uint32_t n, const CI* ci, const VkPipeline* out) {
    Lock lk(pd.t.mu);
    for (uint32_t i = 0; i < n; ++i) {
        if (!out[i]) continue;  // VK_PIPELINE_COMPILE_REQUIRED and friends leave a null handle
        bool w = libraries_write(pd.t, ci[i].pNext);
        bool ad = pd.xwait && libraries_write(pd.t, ci[i].pNext, kPipeAddr);  // round 8 (row 12; only WDB_PAIR_XWAIT reads kPipeAddr)
        bool unrefl = false;  // round 12
        if constexpr (std::is_same_v<CI, VkComputePipelineCreateInfo>) {
            w = w || stage_writes(pd.t, ci[i].stage);
            ad = ad || (pd.xwait && stage_addr(pd.t, ci[i].stage));
            unrefl = stage_unreflected(ci[i].stage);
        } else {
            for (uint32_t s = 0; s < ci[i].stageCount && !w; ++s) w = stage_writes(pd.t, ci[i].pStages[s]);
            for (uint32_t s = 0; s < ci[i].stageCount && pd.xwait && !ad; ++s) ad = stage_addr(pd.t, ci[i].pStages[s]);
            for (uint32_t s = 0; s < ci[i].stageCount && ci[i].pStages && !unrefl; ++s) unrefl = stage_unreflected(ci[i].pStages[s]);
        }
        if (unrefl) pd.c.pipes_unrefl.fetch_add(1, std::memory_order_relaxed);
        // (stage 0: the class model reads kPipeClassW; for graphics / compute pipelines it is the placement's answer; a graphics library
        // that links a ray-tracing one cannot happen)
        pd.t.pipes.set(handle_key(out[i]), kPipeKnown | (w ? kPipeWrites | kPipeClassW : 0u) | (ad ? kPipeAddr : 0u));
    }
}
// Round 10 (sub-list stage 1, WDB_PAIR_SPLIT=1): each new pipeline's class, handed to the driver once, right after creation (outside t.mu):
// OWNER when neither the placement's reflection (kPipeWrites: every ray-tracing pipeline unless WDB_PAIR_RT_REFLECT=1) nor the model's
// (kPipeClassW) says it may write a buffer; BOTH otherwise (also the driver's default, so a pipeline the layer did not note stays BOTH).
void split_pipes(PDev& pd, uint32_t n, const VkPipeline* out) {
    if (!pd.split_on() || !out) return;
    for (uint32_t i = 0; i < n; ++i) {
        if (!out[i]) continue;
        const uint32_t v = pd.t.pipes.get(handle_key(out[i]));
        if (!v) continue;
        const uint32_t r15 = split_pipe_class((v & (kPipeWrites | kPipeClassW)) != 0, pd.split_wrong, pd.img_both, (v & kPipeImgOwn) != 0, pd.img_promote);
        uint32_t cls = cf_pipe_class(pd.cfo_nohv, r15);  // round 16 (WDB_PAIR_CF_OTHER=nohv): every pipeline BOTH
        if (cls != r15) pd.cfoc.nohv_pipes.fetch_add(1, std::memory_order_relaxed);
        if (pd.po) cls = po_class(pd, out[i], v, cls);  // round 19 (WDB_PAIR_PIPE_OWNER): a named buffer writer OWNER
        if (pd.img_both && (v & kPipeImgOwn)) pd.c.sl_pipe_imgown.fetch_add(1, std::memory_order_relaxed);  // C4
        pd.set_pipe_class(pd.dd->device, out[i], cls);
        (cls == VK_PAIR_CLASS_OWNER_WDB ? pd.c.sl_pipe_owner : pd.c.sl_pipe_both).fetch_add(1, std::memory_order_relaxed);
    }
}
// WDB_PAIR_DIAG_LISTS: why each pipeline writes (outside t.mu: the diagnostics have their own lock)
template <class CI>
void diag_pipes(PDev& pd, uint32_t n, const CI* ci, const VkPipeline* out) {
    if (!pd.diag) return;
    for (uint32_t i = 0; i < n; ++i) {
        if (!out[i]) continue;
        if constexpr (std::is_same_v<CI, VkComputePipelineCreateInfo>) diag_pipeline(pd, out[i], &ci[i].stage, 1);
        else diag_pipeline(pd, out[i], ci[i].pStages, ci[i].stageCount);
    }
}
VKAPI_ATTR VkResult VKAPI_CALL pair_CreateGraphicsPipelines(VkDevice d, VkPipelineCache c, uint32_t n, const VkGraphicsPipelineCreateInfo* ci,
                                                            const VkAllocationCallbacks* a, VkPipeline* p) {
    Hit h = hit(d);
    const VkResult r = h.dd->table.CreateGraphicsPipelines(d, c, n, ci, a, p);
    if (r >= 0 && h.pd) guarded("pair_CreateGraphicsPipelines", [&] {
        note_pipes(*h.pd, n, ci, p);
        if (h.pd->po) po_pipes(*h.pd, n, ci, p);  // round 19: the hash, before the class
        split_pipes(*h.pd, n, p);
        diag_pipes(*h.pd, n, ci, p);
    });
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL pair_CreateComputePipelines(VkDevice d, VkPipelineCache c, uint32_t n, const VkComputePipelineCreateInfo* ci,
                                                           const VkAllocationCallbacks* a, VkPipeline* p) {
    Hit h = hit(d);
    const VkResult r = h.dd->table.CreateComputePipelines(d, c, n, ci, a, p);
    if (r >= 0 && h.pd) guarded("pair_CreateComputePipelines", [&] {
        note_pipes(*h.pd, n, ci, p);
        if (h.pd->po) po_pipes(*h.pd, n, ci, p);  // round 19: the hash, before the class
        split_pipes(*h.pd, n, p);
        diag_pipes(*h.pd, n, ci, p);
    });
    return r;
}
// Stage 0 (SUBLIST-DESIGN.md 8, item 1): ray-tracing pipelines are reflected, every stage and every library (pLibraryInfo, the
// VkPipelineLibraryCreateInfoKHR of the create info itself), so that the class model classes a trace by what the pipeline writes and not
// as "writes a buffer" wholesale. A stage the layer cannot reflect, an unknown library: writing. A pipeline created with a deferred
// operation that was actually deferred (VK_OPERATION_DEFERRED_KHR) has no valid handle yet: not noted (it stays unknown = writing; counted
// rt_deferred). The PLACEMENT keeps treating every ray-tracing pipeline as a buffer writer (as before: unreflected = writing) unless
// WDB_PAIR_RT_REFLECT=1: an owner-only placement of trace lists is a placement change the ray-tracing gate (ruling 94e) has not read.
VKAPI_ATTR VkResult VKAPI_CALL pair_CreateRayTracingPipelinesKHR(VkDevice d, VkDeferredOperationKHR op, VkPipelineCache c, uint32_t n,
                                                                const VkRayTracingPipelineCreateInfoKHR* ci, const VkAllocationCallbacks* a,
                                                                VkPipeline* p) {
    Hit h = hit(d);
    const VkResult r = h.dd->table.CreateRayTracingPipelinesKHR(d, op, c, n, ci, a, p);
    if (r >= 0 && h.pd && ci && p) guarded("pair_CreateRayTracingPipelinesKHR", [&] {
        PDev& pd = *h.pd;
        if (op != VK_NULL_HANDLE && r == VK_OPERATION_DEFERRED_KHR) {
            pd.c.rt_deferred.fetch_add(n, std::memory_order_relaxed);
            return;
        }
        {
        Lock lk(pd.t.mu);
        for (uint32_t i = 0; i < n; ++i) {
            if (!p[i]) continue;
            bool w = libs_write(pd.t, ci[i].pLibraryInfo, kPipeClassW) || libraries_write(pd.t, ci[i].pNext, kPipeClassW);
            for (uint32_t s = 0; s < ci[i].stageCount && !w; ++s) w = stage_writes(pd.t, ci[i].pStages[s]);
            const bool place_w = !pd.rt_reflect || w;
            bool ad = pd.xwait && (libs_write(pd.t, ci[i].pLibraryInfo, kPipeAddr) || libraries_write(pd.t, ci[i].pNext, kPipeAddr));  // round 8
            for (uint32_t s = 0; s < ci[i].stageCount && pd.xwait && !ad; ++s) ad = stage_addr(pd.t, ci[i].pStages[s]);
            pd.t.pipes.set(handle_key(p[i]), kPipeKnown | kPipeRt | (w ? kPipeClassW : 0u) | (place_w ? kPipeWrites : 0u) | (ad ? kPipeAddr : 0u));
            pd.c.rt_pipes.fetch_add(1, std::memory_order_relaxed);
            if (w) pd.c.rt_pipes_write.fetch_add(1, std::memory_order_relaxed);
            if (ci[i].flags & VK_PIPELINE_CREATE_LIBRARY_BIT_KHR) pd.c.rt_libs.fetch_add(1, std::memory_order_relaxed);
        }
        }
        split_pipes(pd, n, p);  // round 10: outside t.mu
    });
    return r;
}
VKAPI_ATTR void VKAPI_CALL pair_DestroyPipeline(VkDevice d, VkPipeline p, const VkAllocationCallbacks* a) {
    Hit h = hit(d);
    if (h.pd && p) guarded("pair_DestroyPipeline", [&] {
        if (h.pd->po) po_pipe_gone(*h.pd, p);  // round 19
        h.pd->t.pipes.erase(handle_key(p));
    });
    h.dd->table.DestroyPipeline(d, p, a);
}

// ---- command pools and buffers ------------------------------------------------------------------------------------------------
// Takes the state out of both tables (under t.mu); the caller deletes it after the CbMap's epoch moved (erase bumps it).
std::unique_ptr<PCb> take_cb(Tables& t, VkCommandBuffer cb, bool bump) {
    std::unique_ptr<PCb> p;
    auto it = t.cb_own.find(cb);
    if (it != t.cb_own.end()) {
        p = std::move(it->second);
        t.cb_own.erase(it);
    }
    t.cbs.erase(reinterpret_cast<uintptr_t>(cb), bump);
    return p;
}

VKAPI_ATTR VkResult VKAPI_CALL pair_AllocateCommandBuffers(VkDevice d, const VkCommandBufferAllocateInfo* ai, VkCommandBuffer* out) {
    Hit h = hit(d);
    const VkResult r = h.dd->table.AllocateCommandBuffers(d, ai, out);
    if (r == VK_SUCCESS && h.pd && ai) guarded("pair_AllocateCommandBuffers", [&] {
        Lock lk(h.pd->t.mu);
        auto& pool = h.pd->t.pools[ai->commandPool];
        for (uint32_t i = 0; i < ai->commandBufferCount; ++i) {
            std::unique_ptr<PCb> old = take_cb(h.pd->t, out[i], true);  // a reused handle never inherits an entry
            auto p = std::make_unique<PCb>();
            p->pool = ai->commandPool;
            p->secondary = ai->level == VK_COMMAND_BUFFER_LEVEL_SECONDARY;
            h.pd->t.cbs.insert(reinterpret_cast<uintptr_t>(out[i]), p.get());
            h.pd->t.cb_own[out[i]] = std::move(p);
            pool.insert(out[i]);
        }
    });
    return r;
}
VKAPI_ATTR void VKAPI_CALL pair_FreeCommandBuffers(VkDevice d, VkCommandPool pool, uint32_t n, const VkCommandBuffer* cbs) {
    Hit h = hit(d);
    std::vector<VkCommandBuffer> twins;
    std::vector<std::unique_ptr<PCb>> gone;
    if (h.pd) guarded("pair_FreeCommandBuffers", [&] {
        Lock lk(h.pd->t.mu);
        auto pit = h.pd->t.pools.find(pool);
        for (uint32_t i = 0; i < n; ++i) {
            if (!cbs[i]) continue;
            std::unique_ptr<PCb> p = take_cb(h.pd->t, cbs[i], false);
            if (p && h.pd->segtime) diag_seg_release(*h.pd, *p);  // stage 0 (SEGTIME): its stamp chunks (pending reads keep their own refs)
            if (p && p->twin) twins.push_back(p->twin);
            if (p && p->tsstub) twins.push_back(p->tsstub);  // P4-DIAG G: the ghost replay stub goes the same way
            if (p) gone.push_back(std::move(p));
            if (pit != h.pd->t.pools.end()) pit->second.erase(cbs[i]);
        }
        h.pd->t.cbs.bump_epoch();
    });
    // the twins go with their command buffers (the pool is the application's, externally synchronised by this very call)
    if (!twins.empty()) h.dd->table.FreeCommandBuffers(d, pool, static_cast<uint32_t>(twins.size()), twins.data());
    h.dd->table.FreeCommandBuffers(d, pool, n, cbs);
}
VKAPI_ATTR void VKAPI_CALL pair_DestroyCommandPool(VkDevice d, VkCommandPool pool, const VkAllocationCallbacks* a) {
    Hit h = hit(d);
    std::vector<std::unique_ptr<PCb>> gone;
    if (h.pd && pool) guarded("pair_DestroyCommandPool", [&] {
        Lock lk(h.pd->t.mu);
        auto pit = h.pd->t.pools.find(pool);
        if (pit != h.pd->t.pools.end()) {
            for (VkCommandBuffer cb : pit->second)
                if (std::unique_ptr<PCb> p = take_cb(h.pd->t, cb, false)) {
                    if (h.pd->segtime) diag_seg_release(*h.pd, *p);  // stage 0 (SEGTIME)
                    gone.push_back(std::move(p));
                }
            h.pd->t.pools.erase(pit);
        }
        h.pd->t.cbs.bump_epoch();
    });
    h.dd->table.DestroyCommandPool(d, pool, a);  // frees the twins with the application's command buffers
}
VKAPI_ATTR VkResult VKAPI_CALL pair_ResetCommandPool(VkDevice d, VkCommandPool pool, VkCommandPoolResetFlags f) {
    Hit h = hit(d);
    if (h.pd) guarded("pair_ResetCommandPool", [&] {
        Lock lk(h.pd->t.mu);
        auto pit = h.pd->t.pools.find(pool);
        if (pit == h.pd->t.pools.end()) return;
        for (VkCommandBuffer cb : pit->second) {
            auto it = h.pd->t.cb_own.find(cb);
            if (it != h.pd->t.cb_own.end()) it->second->reset_recording();  // the twins are reset with the pool
        }
    });
    return h.dd->table.ResetCommandPool(d, pool, f);
}

struct NamedFn {
    const char* name;
    PFN_vkVoidFunction fn;
};
// ---- descriptor sets (M1R-11) -------------------------------------------------------------------------------------------------
bool storage_buffer_type(VkDescriptorType t) {
    return t == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER || t == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
}
// A buffer in host-visible memory, or unknown / unbound (the safe side, as for a transfer destination)
bool buf_hv(const PDev& pd, VkBuffer b) {
    if (!b) return false;  // a null descriptor (nullDescriptor) stores nothing
    const uint32_t v = pd.t.bufs.get(handle_key(b));
    return !v || !(v & kBufBound) || (v & kBufHv);
}
bool view_hv(const PDev& pd, VkBufferView v) {
    if (!v) return false;
    const uint32_t x = pd.t.bviews.get(handle_key(v));
    return !x || (x & kBvHv);
}
}  // namespace
// Round 6 (F4 / F9): the memory class of a buffer device address: 0 = the layer cannot map it to a buffer, 1 = per card, 2 = host-visible
// (SHARED / PEER: one object both cards see) or a buffer that is unknown / unbound.
int addr_class(const PDev& pd, uint64_t addr) {
    if (!addr) return 0;
    uint64_t buf = 0;
    {
        Lock lk(pd.t.amu);
        auto it = pd.t.addrs.upper_bound(addr);
        if (it == pd.t.addrs.begin()) return 0;
        --it;
        if (addr >= it->second.first) return 0;
        buf = it->second.second;
    }
    const uint32_t v = pd.t.bufs.get(buf);
    return (!v || !(v & kBufBound) || (v & kBufHv)) ? 2 : 1;
}
// A structure in host-visible memory, or one the layer never saw created (the safe side).
bool accel_hv(const PDev& pd, uint64_t as) {
    const uint32_t v = pd.t.accels.get(as);
    return !v || (v & kAsHv);
}
// Is one descriptor write a storage store target in host-visible memory? (also used by the push-descriptor intercepts in pair_cmd.cpp)
bool write_hv(const PDev& pd, const VkWriteDescriptorSet& w) {
    if (storage_buffer_type(w.descriptorType) && w.pBufferInfo) {
        for (uint32_t k = 0; k < w.descriptorCount; ++k)
            if (buf_hv(pd, w.pBufferInfo[k].buffer)) return true;
    } else if (w.descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER && w.pTexelBufferView) {
        for (uint32_t k = 0; k < w.descriptorCount; ++k)
            if (view_hv(pd, w.pTexelBufferView[k])) return true;
    }
    return false;
}
// The same for template data (vkUpdateDescriptorSetWithTemplate, vkCmdPushDescriptorSetWithTemplate). An unknown template counts.
// Round 15 (M15-LOCKS.md): the template is an immutable snapshot read without a lock or a copy (SnapMap); every read is counted (TStat::tpl).
bool template_hv(PDev& pd, uint64_t tpl, const void* data) {
    tbump(tstat(pd).tpl);
    const std::vector<TplEntry>* es = pd.t.templates.get(tpl);
    if (!es) return true;
    if (!data) return false;
    const auto* base = static_cast<const unsigned char*>(data);
    for (const TplEntry& e : *es) {
        for (uint32_t k = 0; k < e.count; ++k) {
            const unsigned char* at = base + e.offset + k * e.stride;
            if (storage_buffer_type(e.type)) {
                VkDescriptorBufferInfo bi;
                std::memcpy(&bi, at, sizeof bi);
                if (buf_hv(pd, bi.buffer)) return true;
            } else if (e.type == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER) {
                VkBufferView v;
                std::memcpy(&v, at, sizeof v);
                if (view_hv(pd, v)) return true;
            }
        }
    }
    return false;
}
// Round 11 (REVIEW10B R10B-L3, WDB_PAIR_XWAIT only): an image view of an image in host-visible memory (the pair driver's SHARED / PEER
// class: one object both cards see); a storage-image descriptor of one; the same in template data.
bool iview_hv(const PDev& pd, VkImageView v) {
    if (!v) return false;
    return (pd.t.iviews.get(handle_key(v)) & kIvHv) != 0;  // (an unknown view: not counted; views are created through the hook)
}
bool write_hv_img(const PDev& pd, const VkWriteDescriptorSet& w) {
    if (w.descriptorType != VK_DESCRIPTOR_TYPE_STORAGE_IMAGE || !w.pImageInfo) return false;
    for (uint32_t k = 0; k < w.descriptorCount; ++k)
        if (iview_hv(pd, w.pImageInfo[k].imageView)) return true;
    return false;
}
bool template_hv_img(PDev& pd, uint64_t tpl, const void* data) {
    tbump(tstat(pd).tpl);
    const std::vector<TplEntry>* es = pd.t.templates.get(tpl);
    if (!es) return false;
    if (!data) return false;
    const auto* base = static_cast<const unsigned char*>(data);
    for (const TplEntry& e : *es) {
        if (e.type != VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) continue;
        for (uint32_t k = 0; k < e.count; ++k) {
            VkDescriptorImageInfo ii;
            std::memcpy(&ii, base + e.offset + k * e.stride, sizeof ii);
            if (iview_hv(pd, ii.imageView)) return true;
        }
    }
    return false;
}
// WDB_PAIR_DIAG_WSET: template data into a set (`set` != 0) or, for push descriptors, into the recording `cb` (also used by pair_cmd.cpp)
void wset_template(PDev& pd, uint64_t tpl, const void* data, uint64_t set, WsetCb* cb) {
    const std::vector<TplEntry>* es = pd.t.templates.get(tpl);
    if (!es || !data || !pd.wset) return;
    const auto* base = static_cast<const unsigned char*>(data);
    for (const TplEntry& e : *es) pd.wset->desc_template_entry(set, e.binding, e.arr, e.type, e.count, base + e.offset, e.stride, cb);
}
namespace {
VKAPI_ATTR VkResult VKAPI_CALL pair_AllocateDescriptorSets(VkDevice d, const VkDescriptorSetAllocateInfo* ai, VkDescriptorSet* sets) {
    Hit h = hit(d);
    const VkResult r = h.dd->table.AllocateDescriptorSets(d, ai, sets);
    if (r == VK_SUCCESS && h.pd && ai) guarded("pair_AllocateDescriptorSets", [&] {
        // round 15: no lock when a reused handle already reads kDsKnown alone (LfMap::set); counted per call
        LockNote ln;
        for (uint32_t i = 0; i < ai->descriptorSetCount; ++i) h.pd->t.dsets.set(handle_key(sets[i]), kDsKnown, &ln);
        TStat& ts = tstat(*h.pd);
        tbump(ts.dsa);
        if (ln.locked) tbump(ts.dsa_lock);
        if (ln.contended) tbump(ts.dsa_cont);
    });
    return r;
}
VKAPI_ATTR void VKAPI_CALL pair_UpdateDescriptorSets(VkDevice d, uint32_t nw, const VkWriteDescriptorSet* w, uint32_t nc, const VkCopyDescriptorSet* c) {
    Hit h = hit(d);
    if (h.pd) guarded("pair_UpdateDescriptorSets", [&] {
        PDev& pd = *h.pd;
        // round 15 (M15-LOCKS.md): LfMap::add takes no lock when the set already has the bits (the common case: a set gains kDsHv once);
        // the calls, those that took a lock and those that found it contended are counted in the thread's own TStat
        LockNote ln;
        for (uint32_t i = 0; i < nw; ++i)
            if (write_hv(pd, w[i])) pd.t.dsets.add(handle_key(w[i].dstSet), kDsKnown | kDsHv, &ln);
        for (uint32_t i = 0; i < nc; ++i) {
            const uint32_t v = pd.t.dsets.get(handle_key(c[i].srcSet));
            if (!v || (v & kDsHv)) pd.t.dsets.add(handle_key(c[i].dstSet), kDsKnown | kDsHv, &ln);
        }
        if (pd.xwait) {  // round 11 (R10B-L3): storage-image descriptors of host-visible images (counted only)
            for (uint32_t i = 0; i < nw; ++i)
                if (write_hv_img(pd, w[i])) pd.t.dsets.add(handle_key(w[i].dstSet), kDsKnown | kDsHvImg, &ln);
            for (uint32_t i = 0; i < nc; ++i)
                if (pd.t.dsets.get(handle_key(c[i].srcSet)) & kDsHvImg) pd.t.dsets.add(handle_key(c[i].dstSet), kDsKnown | kDsHvImg, &ln);
        }
        TStat& ts = tstat(pd);
        tbump(ts.dsu);
        if (ln.locked) tbump(ts.dsu_lock);
        if (ln.contended) tbump(ts.dsu_cont);
        if (pd.diag) diag_desc_update(pd, nw, w, nc, c);
        if (pd.wset) pd.wset->desc_update(nw, w, nc, c);  // WDB_PAIR_DIAG_WSET
    });
    h.dd->table.UpdateDescriptorSets(d, nw, w, nc, c);
}
VkResult create_tpl(VkDevice d, const VkDescriptorUpdateTemplateCreateInfo* ci, const VkAllocationCallbacks* a, VkDescriptorUpdateTemplate* t,
                    PFN_vkCreateDescriptorUpdateTemplate VkuDeviceDispatchTable::*fn) {
    Hit h = hit(d);
    const VkResult r = (h.dd->table.*fn)(d, ci, a, t);
    if (r == VK_SUCCESS && h.pd && ci) guarded("pair_CreateDescriptorUpdateTemplate", [&] {
        auto es = std::make_unique<std::vector<TplEntry>>();
        es->reserve(ci->descriptorUpdateEntryCount);
        for (uint32_t i = 0; i < ci->descriptorUpdateEntryCount; ++i) {
            const VkDescriptorUpdateTemplateEntry& e = ci->pDescriptorUpdateEntries[i];
            es->push_back({e.descriptorType, e.descriptorCount, e.offset, e.stride, e.dstBinding, e.dstArrayElement});
        }
        h.pd->t.templates.put(handle_key(*t), std::move(es));  // round 15: an immutable snapshot (full: reads as unknown, the safe side)
    });
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL pair_CreateDescriptorUpdateTemplate(VkDevice d, const VkDescriptorUpdateTemplateCreateInfo* ci, const VkAllocationCallbacks* a,
                                                                   VkDescriptorUpdateTemplate* t) {
    return create_tpl(d, ci, a, t, &VkuDeviceDispatchTable::CreateDescriptorUpdateTemplate);
}
VKAPI_ATTR VkResult VKAPI_CALL pair_CreateDescriptorUpdateTemplateKHR(VkDevice d, const VkDescriptorUpdateTemplateCreateInfo* ci, const VkAllocationCallbacks* a,
                                                                      VkDescriptorUpdateTemplate* t) {
    return create_tpl(d, ci, a, t, &VkuDeviceDispatchTable::CreateDescriptorUpdateTemplateKHR);
}
void destroy_tpl(VkDevice d, VkDescriptorUpdateTemplate t, const VkAllocationCallbacks* a, PFN_vkDestroyDescriptorUpdateTemplate VkuDeviceDispatchTable::*fn) {
    Hit h = hit(d);
    if (h.pd && t) guarded("pair_DestroyDescriptorUpdateTemplate", [&] { h.pd->t.templates.erase(handle_key(t)); });  // (the snapshot stays: SnapMap)
    (h.dd->table.*fn)(d, t, a);
}
VKAPI_ATTR void VKAPI_CALL pair_DestroyDescriptorUpdateTemplate(VkDevice d, VkDescriptorUpdateTemplate t, const VkAllocationCallbacks* a) {
    destroy_tpl(d, t, a, &VkuDeviceDispatchTable::DestroyDescriptorUpdateTemplate);
}
VKAPI_ATTR void VKAPI_CALL pair_DestroyDescriptorUpdateTemplateKHR(VkDevice d, VkDescriptorUpdateTemplate t, const VkAllocationCallbacks* a) {
    destroy_tpl(d, t, a, &VkuDeviceDispatchTable::DestroyDescriptorUpdateTemplateKHR);
}
void update_tpl(VkDevice d, VkDescriptorSet s, VkDescriptorUpdateTemplate t, const void* data, PFN_vkUpdateDescriptorSetWithTemplate VkuDeviceDispatchTable::*fn) {
    Hit h = hit(d);
    if (h.pd) guarded("pair_UpdateDescriptorSetWithTemplate", [&] {
        LockNote ln;  // round 15: counted as pair_UpdateDescriptorSets
        if (template_hv(*h.pd, handle_key(t), data)) h.pd->t.dsets.add(handle_key(s), kDsKnown | kDsHv, &ln);
        if (h.pd->xwait && template_hv_img(*h.pd, handle_key(t), data)) h.pd->t.dsets.add(handle_key(s), kDsKnown | kDsHvImg, &ln);  // round 11
        if (h.pd->wset) wset_template(*h.pd, handle_key(t), data, handle_key(s), nullptr);  // WDB_PAIR_DIAG_WSET
        TStat& ts = tstat(*h.pd);
        tbump(ts.dsu);
        if (ln.locked) tbump(ts.dsu_lock);
        if (ln.contended) tbump(ts.dsu_cont);
    });
    (h.dd->table.*fn)(d, s, t, data);
}
VKAPI_ATTR void VKAPI_CALL pair_UpdateDescriptorSetWithTemplate(VkDevice d, VkDescriptorSet s, VkDescriptorUpdateTemplate t, const void* data) {
    update_tpl(d, s, t, data, &VkuDeviceDispatchTable::UpdateDescriptorSetWithTemplate);
}
VKAPI_ATTR void VKAPI_CALL pair_UpdateDescriptorSetWithTemplateKHR(VkDevice d, VkDescriptorSet s, VkDescriptorUpdateTemplate t, const void* data) {
    update_tpl(d, s, t, data, &VkuDeviceDispatchTable::UpdateDescriptorSetWithTemplateKHR);
}
VKAPI_ATTR VkResult VKAPI_CALL pair_CreateBufferView(VkDevice d, const VkBufferViewCreateInfo* ci, const VkAllocationCallbacks* a, VkBufferView* v) {
    Hit h = hit(d);
    const VkResult r = h.dd->table.CreateBufferView(d, ci, a, v);
    if (r == VK_SUCCESS && h.pd && ci) guarded("pair_CreateBufferView", [&] {
        h.pd->t.bviews.set(handle_key(*v), kBvKnown | (buf_hv(*h.pd, ci->buffer) ? kBvHv : 0u));
        if (h.pd->diag) diag_bview(*h.pd, *v, ci->buffer);
        if (h.pd->wset) h.pd->wset->bview_made(handle_key(*v), handle_key(ci->buffer), ci->offset, ci->range);
    });
    return r;
}
VKAPI_ATTR void VKAPI_CALL pair_DestroyBufferView(VkDevice d, VkBufferView v, const VkAllocationCallbacks* a) {
    Hit h = hit(d);
    if (h.pd && v) guarded("pair_DestroyBufferView", [&] {
        h.pd->t.bviews.erase(handle_key(v));
        if (h.pd->wset) h.pd->wset->bview_gone(handle_key(v));
    });
    h.dd->table.DestroyBufferView(d, v, a);
}
// Round 11 (REVIEW10B R10B-L3, WDB_PAIR_XWAIT only): image views and framebuffers, for the count of render-target and storage-image writes
// into host-visible images (the image's memory is known when the view is created: it must be bound by then)
VKAPI_ATTR VkResult VKAPI_CALL pair_CreateImageView(VkDevice d, const VkImageViewCreateInfo* ci, const VkAllocationCallbacks* a, VkImageView* v) {
    Hit h = hit(d);
    const VkResult r = h.dd->table.CreateImageView(d, ci, a, v);
    if (r == VK_SUCCESS && h.pd && h.pd->wset && ci && v) guarded("pair_CreateImageView", [&] { h.pd->wset->iview_made(handle_key(*v), handle_key(ci->image)); });
    if (r == VK_SUCCESS && h.pd && (h.pd->xwait || h.pd->img_both) && ci && v) guarded("pair_CreateImageView", [&] {
        const uint32_t iv = h.pd->t.images.get(handle_key(ci->image));  // WDB_PAIR_IMG_BOTH: kIvSwap for a swapchain image's view
        h.pd->t.iviews.set(handle_key(*v), kIvKnown | ((iv & kImgHv) ? kIvHv : 0u) | ((iv & kImgSwap) ? kIvSwap : 0u));
    });
    return r;
}
VKAPI_ATTR void VKAPI_CALL pair_DestroyImageView(VkDevice d, VkImageView v, const VkAllocationCallbacks* a) {
    Hit h = hit(d);
    if (h.pd && h.pd->wset && v) guarded("pair_DestroyImageView", [&] { h.pd->wset->iview_gone(handle_key(v)); });
    if (h.pd && (h.pd->xwait || h.pd->img_both) && v) guarded("pair_DestroyImageView", [&] { h.pd->t.iviews.erase(handle_key(v)); });
    h.dd->table.DestroyImageView(d, v, a);
}
VKAPI_ATTR VkResult VKAPI_CALL pair_CreateFramebuffer(VkDevice d, const VkFramebufferCreateInfo* ci, const VkAllocationCallbacks* a, VkFramebuffer* f) {
    Hit h = hit(d);
    const VkResult r = h.dd->table.CreateFramebuffer(d, ci, a, f);
    if (r == VK_SUCCESS && h.pd && (h.pd->xwait || h.pd->img_both) && ci && f) guarded("pair_CreateFramebuffer", [&] {
        bool hv = false, sw = false;  // sw (WDB_PAIR_IMG_BOTH): an attachment is a swapchain image's view
        if (!(ci->flags & VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT) && ci->pAttachments)
            for (uint32_t i = 0; i < ci->attachmentCount && !(hv && sw); ++i) {
                hv = hv || iview_hv(*h.pd, ci->pAttachments[i]);
                sw = sw || (h.pd->t.iviews.get(handle_key(ci->pAttachments[i])) & kIvSwap) != 0;
            }
        h.pd->t.fbs.set(handle_key(*f), kFbKnown | (hv ? kFbHv : 0u) | (sw ? kFbSwap : 0u));
    });
    return r;
}
VKAPI_ATTR void VKAPI_CALL pair_DestroyFramebuffer(VkDevice d, VkFramebuffer f, const VkAllocationCallbacks* a) {
    Hit h = hit(d);
    if (h.pd && (h.pd->xwait || h.pd->img_both) && f) guarded("pair_DestroyFramebuffer", [&] { h.pd->t.fbs.erase(handle_key(f)); });
    h.dd->table.DestroyFramebuffer(d, f, a);
}

// ---- round 6 (M5-REVIEW F4 / F9): acceleration structures and buffer device addresses ----------------------------------------------
// A structure's memory class is its buffer's (bound before the structure is created): host-visible (SHARED / PEER on the pair driver),
// or unknown / unbound, counts as shared (kAsHv: the safe side). Buffer device addresses are mapped back to their buffer so that a
// build's scratch address and a serialization's destination address can be classified (pair_cmd.cpp).
VKAPI_ATTR VkResult VKAPI_CALL pair_CreateAccelerationStructureKHR(VkDevice d, const VkAccelerationStructureCreateInfoKHR* ci, const VkAllocationCallbacks* a,
                                                                   VkAccelerationStructureKHR* as) {
    Hit h = hit(d);
    const VkResult r = h.dd->table.CreateAccelerationStructureKHR(d, ci, a, as);
    if (r == VK_SUCCESS && h.pd && ci && as) guarded("pair_CreateAccelerationStructureKHR", [&] {
        h.pd->t.accels.set(handle_key(*as), kAsKnown | (buf_hv(*h.pd, ci->buffer) ? kAsHv : 0u));
    });
    return r;
}
VKAPI_ATTR void VKAPI_CALL pair_DestroyAccelerationStructureKHR(VkDevice d, VkAccelerationStructureKHR as, const VkAllocationCallbacks* a) {
    Hit h = hit(d);
    if (h.pd && as) guarded("pair_DestroyAccelerationStructureKHR", [&] {
        if (h.pd->diag) diag_as_gone(*h.pd, as);  // WDB_PAIR_DIAG_ASCMP: a comparison in flight that names it is waited for first
        h.pd->t.accels.erase(handle_key(as));
    });
    h.dd->table.DestroyAccelerationStructureKHR(d, as, a);
}
VkDeviceAddress buffer_address(VkDevice d, const VkBufferDeviceAddressInfo* i, PFN_vkGetBufferDeviceAddress VkuDeviceDispatchTable::*fn, const char* where) {
    Hit h = hit(d);
    const VkDeviceAddress addr = (h.dd->table.*fn)(d, i);
    if (addr && h.pd && h.pd->rt && i && i->buffer) guarded(where, [&] {
        PDev& pd = *h.pd;
        const uint64_t k = handle_key(i->buffer);
        Lock lk(pd.t.amu);
        auto sz = pd.t.buf_size.find(k);
        const uint64_t size = sz == pd.t.buf_size.end() || !sz->second ? 1 : sz->second;
        pd.t.addrs[addr] = {addr + size, k};
        pd.t.buf_addr[k] = addr;
    });
    return addr;
}
VKAPI_ATTR VkDeviceAddress VKAPI_CALL pair_GetBufferDeviceAddress(VkDevice d, const VkBufferDeviceAddressInfo* i) {
    return buffer_address(d, i, &VkuDeviceDispatchTable::GetBufferDeviceAddress, "pair_GetBufferDeviceAddress");
}
VKAPI_ATTR VkDeviceAddress VKAPI_CALL pair_GetBufferDeviceAddressKHR(VkDevice d, const VkBufferDeviceAddressInfo* i) {
    return buffer_address(d, i, &VkuDeviceDispatchTable::GetBufferDeviceAddressKHR, "pair_GetBufferDeviceAddressKHR");
}
VKAPI_ATTR VkDeviceAddress VKAPI_CALL pair_GetBufferDeviceAddressEXT(VkDevice d, const VkBufferDeviceAddressInfo* i) {
    return buffer_address(d, i, &VkuDeviceDispatchTable::GetBufferDeviceAddressEXT, "pair_GetBufferDeviceAddressEXT");
}

const NamedFn kObjFns[] = {
    // round 6 (F4 / F9)
    {"vkCreateAccelerationStructureKHR", WDB_ENTRY(pair_CreateAccelerationStructureKHR)},
    {"vkDestroyAccelerationStructureKHR", WDB_ENTRY(pair_DestroyAccelerationStructureKHR)},
    {"vkGetBufferDeviceAddress", WDB_ENTRY(pair_GetBufferDeviceAddress)},
    {"vkGetBufferDeviceAddressKHR", WDB_ENTRY(pair_GetBufferDeviceAddressKHR)},
    {"vkGetBufferDeviceAddressEXT", WDB_ENTRY(pair_GetBufferDeviceAddressEXT)},
    {"vkAllocateMemory", WDB_ENTRY(pair_AllocateMemory)},
    {"vkFreeMemory", WDB_ENTRY(pair_FreeMemory)},
    {"vkCreateBuffer", WDB_ENTRY(pair_CreateBuffer)},
    {"vkDestroyBuffer", WDB_ENTRY(pair_DestroyBuffer)},
    {"vkBindBufferMemory", WDB_ENTRY(pair_BindBufferMemory)},
    {"vkBindBufferMemory2", WDB_ENTRY(pair_BindBufferMemory2)},
    {"vkBindBufferMemory2KHR", WDB_ENTRY(pair_BindBufferMemory2KHR)},
    {"vkCreateImage", WDB_ENTRY(pair_CreateImage)},
    {"vkDestroyImage", WDB_ENTRY(pair_DestroyImage)},
    {"vkBindImageMemory", WDB_ENTRY(pair_BindImageMemory)},
    {"vkBindImageMemory2", WDB_ENTRY(pair_BindImageMemory2)},
    {"vkBindImageMemory2KHR", WDB_ENTRY(pair_BindImageMemory2KHR)},
    {"vkGetSwapchainImagesKHR", WDB_ENTRY(pair_GetSwapchainImagesKHR)},
    {"vkDestroySwapchainKHR", WDB_ENTRY(pair_DestroySwapchainKHR)},
    {"vkCreateQueryPool", WDB_ENTRY(pair_CreateQueryPool)},
    {"vkDestroyQueryPool", WDB_ENTRY(pair_DestroyQueryPool)},
    {"vkCreateShaderModule", WDB_ENTRY(pair_CreateShaderModule)},
    {"vkDestroyShaderModule", WDB_ENTRY(pair_DestroyShaderModule)},
    {"vkCreateGraphicsPipelines", WDB_ENTRY(pair_CreateGraphicsPipelines)},
    {"vkCreateComputePipelines", WDB_ENTRY(pair_CreateComputePipelines)},
    {"vkCreateRayTracingPipelinesKHR", WDB_ENTRY(pair_CreateRayTracingPipelinesKHR)},  // stage 0
    {"vkDestroyPipeline", WDB_ENTRY(pair_DestroyPipeline)},
    {"vkAllocateCommandBuffers", WDB_ENTRY(pair_AllocateCommandBuffers)},
    {"vkFreeCommandBuffers", WDB_ENTRY(pair_FreeCommandBuffers)},
    {"vkDestroyCommandPool", WDB_ENTRY(pair_DestroyCommandPool)},
    {"vkResetCommandPool", WDB_ENTRY(pair_ResetCommandPool)},
    {"vkAllocateDescriptorSets", WDB_ENTRY(pair_AllocateDescriptorSets)},
    {"vkUpdateDescriptorSets", WDB_ENTRY(pair_UpdateDescriptorSets)},
    {"vkCreateDescriptorUpdateTemplate", WDB_ENTRY(pair_CreateDescriptorUpdateTemplate)},
    {"vkCreateDescriptorUpdateTemplateKHR", WDB_ENTRY(pair_CreateDescriptorUpdateTemplateKHR)},
    {"vkDestroyDescriptorUpdateTemplate", WDB_ENTRY(pair_DestroyDescriptorUpdateTemplate)},
    {"vkDestroyDescriptorUpdateTemplateKHR", WDB_ENTRY(pair_DestroyDescriptorUpdateTemplateKHR)},
    {"vkUpdateDescriptorSetWithTemplate", WDB_ENTRY(pair_UpdateDescriptorSetWithTemplate)},
    {"vkUpdateDescriptorSetWithTemplateKHR", WDB_ENTRY(pair_UpdateDescriptorSetWithTemplateKHR)},
    {"vkCreateBufferView", WDB_ENTRY(pair_CreateBufferView)},
    {"vkDestroyBufferView", WDB_ENTRY(pair_DestroyBufferView)},
    // round 11 (R10B-L3)
    {"vkCreateImageView", WDB_ENTRY(pair_CreateImageView)},
    {"vkDestroyImageView", WDB_ENTRY(pair_DestroyImageView)},
    {"vkCreateFramebuffer", WDB_ENTRY(pair_CreateFramebuffer)},
    {"vkDestroyFramebuffer", WDB_ENTRY(pair_DestroyFramebuffer)},
};

}  // namespace

PFN_vkVoidFunction obj_proc(const char* name) {
    for (const NamedFn& f : kObjFns)
        if (!std::strcmp(f.name, name)) return f.fn;
    return nullptr;
}

}  // namespace wdb::pair
