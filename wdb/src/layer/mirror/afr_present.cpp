// AFR: device B's backbuffer proxies, the transport's stage slots, the layer's per-present objects on A and B, and the
// Stage 2a blocking handover of a frame rendered on B to A's swapchain image at the present. Interface: afr.h; shared
// structures: afr_present_internal.h; design: docs/AFR.md section 6 (invariants F4-F8) and docs/stage2b/P1-present-thread.md
// (the deferred present, whose present thread is afr_present_thread.cpp).
//
// Objects (all made by the layer, never wrapped, never seen by the application):
//   AfrSwap (per swapchain, SwapchainExt::afr): B's proxy image + device-local memory per swapchain image, `nstage` stage
//            slots (depth + 1) of the transport (memcpy rung: SB on B, SA on A, SV on A for WDB_AFR_VERIFY, persistently
//            mapped), and one A semaphore per swapchain image that every layer present waits for instead of the
//            application's semaphores.
//   HandoverDev (per device, AfrDev::ho, made at the first make_proxies): per queue family a Slot: Stage 2a's command pools
//            on A (copy-in, verify) and B (copy-out) with A's fence, and the deferred path's ring entries (each with its own
//            pools, fences and forward semaphore, P1 critique 1). Families are made at the first present on a queue of that
//            family (only the present knows it).
//
// The Stage 2a handover (depth 0) runs under HandoverDev::mu and blocks the present until B finished the frame (A9). The
// deferred path holds HandoverDev::mu only to create objects and to move ring entries and stage slots between owners.
// Every wait is bounded by WDB_WAIT_LIMIT_MS (F5). A is called through md.tab[0] with real handles; every B call is gated
// on md.b_usable() and goes through dtab(&md, 1) inside BSanctioned (invariant 22); B queue submits take B's queue mutex
// (b_queue_lock) and re-check b_usable() under it (invariant 9).
#include "layer/mirror/btrace.h"
#include "layer/mirror/afr.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <new>
#include <vector>

#include <vulkan/utility/vk_format_utils.h>

#include "common/log.h"
#include "generated/enum_strings.h"
#include "layer/mirror/afr_depsync.h"
#include "layer/mirror/afr_present_internal.h"
#include "layer/mirror/state.h"

namespace wdb::mirror::afr {

namespace {

constexpr size_t kGraveyardMax = 64;                          // retired A semaphores kept until the device goes
constexpr uint64_t kDestroyWaitNs = 2000ull * 1000 * 1000;    // swapchain destroy: bounded wait for an A copy-in
constexpr uint32_t kMarkPx = 32;                              // WDB_TEST_AFR_MARK: the stamped corner block

unsigned long long u(uint64_t v) { return static_cast<unsigned long long>(v); }
const char* res_name(VkResult r) {
    const char* s = gen::enum_name_VkResult(static_cast<int64_t>(r));
    return s ? s : "?";
}

}  // namespace

namespace {

thread_local VkImageUsageFlags t_usage_added = 0;  // edit_swapchain_ci -> swapchain_created, same application call
thread_local DepthPlan t_depth{0, 0, DepthReason::AfrOff};
thread_local bool t_depth_set = false;
// P9: edit_swapchain_ci -> swapchain_created (same application call): the sharing edit for the layer's own queue, the
// application's own sharing (kept for the proxies and the app-queue checks), and the family list A gets (outlives the call).
struct OwnEdit {
    bool set = false;
    ownq::Sharing sh;
    VkSharingMode app_mode = VK_SHARING_MODE_EXCLUSIVE;
    uint32_t app_n = 0;
    uint32_t app_fam[ownq::kMaxShareFamilies] = {};
};
thread_local OwnEdit t_own;

// What the last handover on this thread signalled (after_present replaces the semaphores of a failed present).
struct Last {
    const VkPresentInfoKHR* pi = nullptr;
    uint32_t k = 0;
    AfrSwap* s[kMaxHand] = {};
    uint32_t idx[kMaxHand] = {};
};
thread_local Last t_last;
// Ruling 28's AFR_DROP lines of the application-side stale present (the present thread logs its own first 8).
constexpr uint32_t kStaleLines = 8;
std::atomic<uint32_t> g_stale_lines{0};

struct Item {
    AfrSwap* s;
    uint32_t idx;
};

// A memory type allowed by `bits` with `need`, preferring one that also has `prefer`; never a protected one.
uint32_t pick_type(const VkPhysicalDeviceMemoryProperties& mp, uint32_t bits, VkMemoryPropertyFlags need, VkMemoryPropertyFlags prefer) {
    for (int pass = 0; pass < 2; ++pass) {
        const VkMemoryPropertyFlags want = pass == 0 ? (need | prefer) : need;
        for (uint32_t i = 0; i < mp.memoryTypeCount && i < 32; ++i) {
            const VkMemoryPropertyFlags f = mp.memoryTypes[i].propertyFlags;
            if ((bits >> i & 1u) && (f & want) == want && !(f & VK_MEMORY_PROPERTY_PROTECTED_BIT)) return i;
        }
    }
    return UINT32_MAX;
}

// A destroy of a B handle: through b_defer (invariant 22). md.tab[1] is read directly, as every deferred destroy does.
// `teardown` (device destroy, after the B drain): a B that is out of use and not proven idle gets no idle probe any more;
// the destroy is queued and goes (or is leaked) with B.
template <class H, class PFN>
void b_release(MDev& md, PFN fn, H h, bool teardown) {
    if (!h || !fn) return;
    const Deferred e = deferred_destroy(fn, h, nullptr);
    if (teardown && !md.b_usable() && !md.deferred.settled()) {
        if (md.deferred.push(e)) return;
    } else if (b_defer(md, e)) {
        return;
    }
    fn(md.dev[1], h, nullptr);
}

void free_staging_a(MDev& md, Staging& s) {
    if (s.buf) md.tab[0]->DestroyBuffer(md.dev[0], s.buf, nullptr);
    if (s.mem) md.tab[0]->FreeMemory(md.dev[0], s.mem, nullptr);  // unmaps
    s = Staging{};
}

// A host-visible buffer of `bytes` on device d, bound and mapped. B callers hold a BSanctioned scope after their gate.
// nullptr on success, else the step that failed (*r: its result).
const char* make_staging(MDev& md, uint32_t d, VkDeviceSize bytes, VkBufferUsageFlags usage, VkMemoryPropertyFlags prefer,
                         const VkPhysicalDeviceMemoryProperties& mp, Staging* s, VkResult* r) {
    const VkuDeviceDispatchTable* t = dtab(&md, d);
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, bytes, usage, VK_SHARING_MODE_EXCLUSIVE, 0, nullptr};
    if ((*r = t->CreateBuffer(md.dev[d], &bci, nullptr, &s->buf)) != VK_SUCCESS) return "staging_buffer";
    VkMemoryRequirements mr{};
    t->GetBufferMemoryRequirements(md.dev[d], s->buf, &mr);
    const uint32_t type = pick_type(mp, mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, prefer);
    if (type == UINT32_MAX) {
        *r = VK_ERROR_FEATURE_NOT_PRESENT;
        return "staging_memory_type";
    }
    s->coherent = (mp.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, type};
    if ((*r = t->AllocateMemory(md.dev[d], &mai, nullptr, &s->mem)) != VK_SUCCESS) return "staging_memory";
    if ((*r = t->BindBufferMemory(md.dev[d], s->buf, s->mem, 0)) != VK_SUCCESS) return "staging_bind";
    void* p = nullptr;
    if ((*r = t->MapMemory(md.dev[d], s->mem, 0, VK_WHOLE_SIZE, 0, &p)) != VK_SUCCESS || !p) {
        if (*r == VK_SUCCESS) *r = VK_ERROR_MEMORY_MAP_FAILED;
        return "staging_map";
    }
    s->map = static_cast<uint8_t*>(p);
    return nullptr;
}

}  // namespace

// Waits for A fences of the layer's: a layer-internal wait, WDB_WAIT_LIMIT_MS in 50 ms slices.
VkResult wait_a(MDev& md, uint32_t n, const VkFence* f, uint64_t limit_ns) {
    if (!n) return VK_SUCCESS;
    const sync::BoundedResult w =
        sync::bounded_wait(mono_ns, limit_ns, limit_ns, [&](uint64_t slice) { return md.tab[0]->WaitForFences(md.dev[0], n, f, VK_TRUE, slice); });
    mirror::stats().wait_slices.fetch_add(w.slices, std::memory_order_relaxed);
    if (w.result == VK_TIMEOUT) mirror::stats().wait_timeouts.fetch_add(1, std::memory_order_relaxed);
    return w.result;
}

namespace {

// Waits (bounded) for the last copy-in and verify of every queue family. SA, SV and the image semaphores belong to the
// swapchain, not to a family, so a family's fence alone does not free them. A slot whose fence was reset and never
// submitted (a_dead) is idle and skipped; one already seen not to finish (a_busy) is waited for again. VK_TIMEOUT: still
// in use, every waited slot is a_busy. Another error (device lost) counts as idle: nothing runs on A any more. Caller
// holds ho.mu.
// The deferred path's ring entries count too when they are InFlightA with a submitted fence (Queued and Claimed ones belong to
// a record or a present in progress, and are not freed here).
VkResult wait_slots(MDev& md, HandoverDev& ho, uint64_t limit_ns) {
    constexpr uint32_t kMaxWait = 64;
    VkFence fs[kMaxWait];
    uint32_t n = 0;
    bool over = false;
    auto add = [&](VkFence f) {
        if (n < kMaxWait) fs[n++] = f;
        else over = true;
    };
    for (const Slot& sl : ho.slots) {
        if (sl.a_fence && !sl.a_dead) add(sl.a_fence);
        if (sl.s_fence && !sl.s_idle) add(sl.s_fence);
        for (const RingEntry& e : sl.ring) {
            if (!e.made || (e.state != RingEntry::InFlightA && e.state != RingEntry::Parked)) continue;
            if (!e.a_fence_idle) add(e.a_fence);
            if (!e.a_ffence_idle) add(e.a_ffence);
        }
    }
    VkResult r = wait_a(md, n, fs, limit_ns);
    if (r == VK_SUCCESS && over) r = VK_TIMEOUT;  // more fences than one wait takes: not proven idle
    for (Slot& sl : ho.slots) {
        if (sl.a_fence && !sl.a_dead) sl.a_busy = r == VK_TIMEOUT;
        if (r == VK_SUCCESS) sl.s_idle = true;
        if (r == VK_SUCCESS)
            for (RingEntry& e : sl.ring)
                if (e.made && (e.state == RingEntry::InFlightA || e.state == RingEntry::Parked)) e.a_fence_idle = e.a_ffence_idle = true;
    }
    return r;
}

// Everything a swapchain's AFR state holds on A and B. Caller holds ho->mu when there is a HandoverDev. A objects wait
// for the last copy-in first (bounded; leaked on a timeout rather than freed under the GPU).
void release_swap(MDev& md, AfrSwap& s, HandoverDev* ho, bool teardown) {
    if (s.released) return;
    s.released = true;
    bool a_idle = true;
    if (ho && wait_slots(md, *ho, std::min<uint64_t>(kDestroyWaitNs, md.wait_limit_ns)) == VK_TIMEOUT) {
        a_idle = false;
        WDB_LOG_WARN("AFR_SWAPCHAIN sc=0x%llx destroy: a copy-in on A did not finish in time; its A staging and semaphores are leaked", u(s.app));
    }
    if (a_idle) {
        for (Stage& st : s.stage) free_staging_a(md, st.sv);
        for (VkSemaphore x : s.sem) {
            if (!x) continue;
            if (ho && !teardown) {
                ho->graveyard.push_back(x);  // a present may still wait for it
            } else {
                md.tab[0]->DestroySemaphore(md.dev[0], x, nullptr);
            }
        }
        if (ho)
            while (ho->graveyard.size() > kGraveyardMax) {
                md.tab[0]->DestroySemaphore(md.dev[0], ho->graveyard.front(), nullptr);
                ho->graveyard.erase(ho->graveyard.begin());
            }
    }
    s.sem.clear();
    for (size_t i = 0; i < s.proxy.size(); ++i) {
        b_release(md, md.tab[1]->DestroyImage, s.proxy[i], teardown);  // the image before its memory
        if (i < s.proxy_mem.size()) {
            hetero::b_alloc_free(md, s.proxy_mem[i]);  // chaos exec: B's budget (no-op outside hetero)
            b_release(md, md.tab[1]->FreeMemory, s.proxy_mem[i], teardown);
        }
    }
    s.proxy.clear();
    s.proxy_mem.clear();
    // The transport's slots: A sides only when the last copy-in is seen finished (else leaked), B sides through b_release.
    if (s.ch) {
        xfer::destroy(md, s.ch, a_idle ? xfer::kBusyNone : xfer::kBusyA, teardown);
        s.ch = nullptr;
    }
    if (s.counted && md.afr) md.afr->swapchains.fetch_sub(1, std::memory_order_acq_rel);
    s.counted = false;
    s.made = false;
}

// The device's HandoverDev, made at the first use. nullptr: it could not be made (*r, *step say why).
HandoverDev* get_ho(MDev& md, const char** step, VkResult* r) {
    AfrDev& ad = *md.afr;
    std::lock_guard<std::mutex> lk(ad.ho_mu);
    if (ad.ho) return ad.ho;
    const VkuInstanceDispatchTable* it = md.inst && md.inst->inst ? &md.inst->inst->table : nullptr;
    if (!it || !it->GetPhysicalDeviceMemoryProperties || !md.data || !md.data->set_loader_data) {
        *step = !md.data || !md.data->set_loader_data ? "no_loader_data_callback" : "no_instance_table";
        *r = VK_ERROR_INITIALIZATION_FAILED;
        return nullptr;
    }
    auto* h = new (std::nothrow) HandoverDev;
    if (!h) {
        *step = "host_memory";
        *r = VK_ERROR_OUT_OF_HOST_MEMORY;
        return nullptr;
    }
    it->GetPhysicalDeviceMemoryProperties(md.phys_a, &h->mem_a);
    if (!md.b_usable()) {
        delete h;
        *step = "b_out_of_use";
        *r = VK_ERROR_DEVICE_LOST;
        return nullptr;
    }
    {
        const BSanctioned bs;  // gated above
        VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, 0};
        *r = dtab(&md, 1)->CreateFence(md.dev[1], &fci, nullptr, &h->b_fence);
    }
    if (*r != VK_SUCCESS) {
        delete h;
        *step = "b_fence";
        return nullptr;
    }
    ad.ho = h;
    return h;
}

// A ring entry's objects. `a_idle`: nothing on A uses its A objects (else they are leaked). Its B fence goes with B through
// b_release like every B object; a Parked entry's fence may still be pending there.
void free_ring_entry(MDev& md, RingEntry& e, bool a_idle, bool teardown) {
    if (!e.made) return;
    if (a_idle) {
        if (e.a_pool) md.tab[0]->DestroyCommandPool(md.dev[0], e.a_pool, nullptr);
        if (e.o_pool) md.tab[0]->DestroyCommandPool(md.dev[0], e.o_pool, nullptr);
        if (e.a_fence) md.tab[0]->DestroyFence(md.dev[0], e.a_fence, nullptr);
        if (e.a_ffence) md.tab[0]->DestroyFence(md.dev[0], e.a_ffence, nullptr);
        if (e.fwd) md.tab[0]->DestroySemaphore(md.dev[0], e.fwd, nullptr);
    }
    b_release(md, md.tab[1]->DestroyCommandPool, e.b_pool, teardown);
    b_release(md, md.tab[1]->DestroyFence, e.b_fence, teardown);
    b_release(md, md.tab[1]->DestroyQueryPool, e.b_ts, teardown);
    e = RingEntry{};
}

void free_slot(MDev& md, Slot& sl, bool teardown) {
    if (sl.a_pool) md.tab[0]->DestroyCommandPool(md.dev[0], sl.a_pool, nullptr);  // frees its command buffers
    if (sl.a_fence) md.tab[0]->DestroyFence(md.dev[0], sl.a_fence, nullptr);
    if (sl.s_fence) md.tab[0]->DestroyFence(md.dev[0], sl.s_fence, nullptr);
    b_release(md, md.tab[1]->DestroyCommandPool, sl.b_pool, teardown);  // no FreeCommandBuffers on B (invariant 22)
    sl.a_pool = VK_NULL_HANDLE;
    sl.a_fence = VK_NULL_HANDLE;
    sl.s_fence = VK_NULL_HANDLE;
    sl.a_stale = VK_NULL_HANDLE;
    sl.b_pool = VK_NULL_HANDLE;
    sl.a_in = sl.a_verify = sl.b_out = VK_NULL_HANDLE;
}

// The command pools of `family` (caller holds ho.mu). Made at the first handover on a queue of that family: the present
// queue is only known at the present, and the layer may only submit to it (the application holds its external sync).
Slot* slot_for(MDev& md, HandoverDev& ho, uint32_t family, const char** step, VkResult* r) {
    for (Slot& s : ho.slots)
        if (s.family == family) return &s;
    Slot& sl = ho.slots.emplace_back();  // a deque: records keep pointers to slots and their ring entries
    sl.family = family;
    const VkuDeviceDispatchTable& ta = *md.tab[0];
    *r = VK_SUCCESS;
    *step = nullptr;
    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, family};
    VkCommandBuffer acb[2] = {};
    if ((*r = ta.CreateCommandPool(md.dev[0], &pci, nullptr, &sl.a_pool)) != VK_SUCCESS) {
        *step = "a_command_pool";
    } else {
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, sl.a_pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 2};
        if ((*r = ta.AllocateCommandBuffers(md.dev[0], &ai, acb)) != VK_SUCCESS) *step = "a_command_buffer";
    }
    // Dispatchable objects made below the loader: the loader's dispatch pointer before any call on them (HUD H7).
    for (int i = 0; i < 2 && !*step; ++i)
        if ((*r = md.data->set_loader_data(md.dev[0], acb[i])) != VK_SUCCESS) *step = "loader_data";
    if (!*step) {
        sl.a_in = acb[0];
        sl.a_verify = acb[1];
        VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, VK_FENCE_CREATE_SIGNALED_BIT};
        if ((*r = ta.CreateFence(md.dev[0], &fci, nullptr, &sl.a_fence)) != VK_SUCCESS) *step = "a_fence";
    }
    if (!*step) {
        if (!md.b_usable()) {
            *step = "b_out_of_use";
            *r = VK_ERROR_DEVICE_LOST;
        } else if (b_family_of(md, family) == hetero::kNone) {  // chaos exec: no B family for this one (never on the real pairs)
            *step = "b_family";
            *r = VK_ERROR_FEATURE_NOT_PRESENT;
        } else {
            const BSanctioned bs;  // gated above
            const VkuDeviceDispatchTable* tb = dtab(&md, 1);
            // Chaos exec (3.6.6): B's pool on the B family the present queue's family maps to (A's own outside hetero).
            const VkCommandPoolCreateInfo bpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
                                               b_family_of(md, family)};
            if ((*r = tb->CreateCommandPool(md.dev[1], &bpci, nullptr, &sl.b_pool)) != VK_SUCCESS) {
                *step = "b_command_pool";
            } else {
                VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, sl.b_pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
                if ((*r = tb->AllocateCommandBuffers(md.dev[1], &ai, &sl.b_out)) != VK_SUCCESS) *step = "b_command_buffer";
                else prepare_icd_dispatchable(sl.b_out);  // B is an ICD loaded directly: the stub dispatch pointer (icd.h)
            }
        }
    }
    if (*step) {
        {
            const BSanctioned rollback;
            free_slot(md, sl, false);
        }
        ho.slots.pop_back();
        return nullptr;
    }
    return &sl;
}

VkImageSubresourceRange full_range(uint32_t layers) { return VkImageSubresourceRange{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers}; }
VkBufferImageCopy full_copy(const AfrSwap& s) {
    return VkBufferImageCopy{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, s.layers}, {0, 0, 0}, {s.extent.width, s.extent.height, 1}};
}
VkImageMemoryBarrier image_barrier(VkImage img, uint32_t layers, VkAccessFlags src, VkAccessFlags dst, VkImageLayout from, VkImageLayout to) {
    return VkImageMemoryBarrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, src, dst, from, to, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
                                img, full_range(layers)};
}
// Device writes into a mapped buffer, then read by the host after the fence.
VkBufferMemoryBarrier to_host(VkBuffer b) {
    return VkBufferMemoryBarrier{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, nullptr, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT,
                                 VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, b, 0, VK_WHOLE_SIZE};
}
constexpr VkAccessFlags kAnyAccess = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;

// Image (in PRESENT_SRC_KHR) -> buffer, and back to PRESENT_SRC_KHR. Used on B for the proxy and on A for verify. The
// first barrier's ALL_COMMANDS source orders the copy after everything submitted to the queue before it (a present
// without wait semaphores included).
void cmd_copy_out(const VkuDeviceDispatchTable& t, VkCommandBuffer cb, VkImage img, const AfrSwap& s, VkBuffer dst) {
    const VkImageMemoryBarrier in = image_barrier(img, s.layers, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                                                  VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    t.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &in);
    const VkBufferImageCopy reg = full_copy(s);
    t.CmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst, 1, &reg);
    const VkImageMemoryBarrier back = image_barrier(img, s.layers, 0, kAnyAccess, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    const VkBufferMemoryBarrier host = to_host(dst);
    t.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &back);
    t.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, nullptr, 1, &host, 0, nullptr);
}

void fail(MDev& md, OffReason why, bool counted_fail) {
    if (counted_fail) stats().handover_fail.fetch_add(1, std::memory_order_relaxed);
    turn_off(md, why);
}

// First texel (up to 4 bytes, memory order) as 8 hex digits.
void hex_px(const uint8_t* p, uint32_t texel, char out[9]) {
    uint8_t b[4] = {};
    std::memcpy(b, p, std::min<uint32_t>(texel, 4));
    std::snprintf(out, 9, "%02x%02x%02x%02x", b[0], b[1], b[2], b[3]);
}

// A copy of `a` for A's present with `n` waits (0: none).
const VkPresentInfoKHR* present_copy(const VkPresentInfoKHR* a, uint32_t n, const VkSemaphore* sems) {
    VkPresentInfoKHR* p = thread_arena().alloc_array<VkPresentInfoKHR>(1);
    if (!p) return nullptr;
    *p = *a;
    p->waitSemaphoreCount = n;
    p->pWaitSemaphores = n ? sems : nullptr;
    return p;
}

// A ring entry's objects (caller holds ho.mu): its own A pool (copy-in, verify), fences and forward semaphore, and, while B is
// in use, its own B pool and fence. B objects are optional: an entry without them serves A frames and stale records.
const char* ring_entry_make(MDev& md, Slot& sl, RingEntry& e, VkResult* r) {
    const VkuDeviceDispatchTable& ta = *md.tab[0];
    const char* step = nullptr;
    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, sl.family};
    VkCommandBuffer acb[2] = {};
    if ((*r = ta.CreateCommandPool(md.dev[0], &pci, nullptr, &e.a_pool)) != VK_SUCCESS) {
        step = "ring_a_command_pool";
    } else {
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, e.a_pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 2};
        if ((*r = ta.AllocateCommandBuffers(md.dev[0], &ai, acb)) != VK_SUCCESS) step = "ring_a_command_buffer";
    }
    for (int i = 0; i < 2 && !step; ++i)
        if ((*r = md.data->set_loader_data(md.dev[0], acb[i])) != VK_SUCCESS) step = "ring_loader_data";
    if (!step) {
        e.a_in = acb[0];
        e.a_verify = acb[1];
        VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, VK_FENCE_CREATE_SIGNALED_BIT};
        if ((*r = ta.CreateFence(md.dev[0], &fci, nullptr, &e.a_fence)) != VK_SUCCESS) step = "ring_a_fence";
        else if ((*r = ta.CreateFence(md.dev[0], &fci, nullptr, &e.a_ffence)) != VK_SUCCESS) step = "ring_a_fence";
    }
    if (!step) {
        VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, nullptr, 0};
        if ((*r = ta.CreateSemaphore(md.dev[0], &si, nullptr, &e.fwd)) != VK_SUCCESS) step = "ring_semaphore";
    }
    // P9: the copy-in's command buffer for the layer's own queue when that is of another family (the present thread's).
    // Optional: without it the entry's records stay on the application's queue (defer_present, own_fallbacks), as when the own
    // queue is unavailable; the entry itself is fine.
    if (!step && md.afr && md.afr->own_on && md.own.family != sl.family) {
        VkCommandPoolCreateInfo opci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, md.own.family};
        const char* ostep = nullptr;
        VkResult ro = ta.CreateCommandPool(md.dev[0], &opci, nullptr, &e.o_pool);
        if (ro != VK_SUCCESS) {
            ostep = "ring_own_command_pool";
            e.o_pool = VK_NULL_HANDLE;
        } else {
            VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, e.o_pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
            if ((ro = ta.AllocateCommandBuffers(md.dev[0], &ai, &e.o_in)) != VK_SUCCESS) ostep = "ring_own_command_buffer";
            else if ((ro = md.data->set_loader_data(md.dev[0], e.o_in)) != VK_SUCCESS) ostep = "ring_loader_data";
            if (ostep) {
                ta.DestroyCommandPool(md.dev[0], e.o_pool, nullptr);  // frees o_in with it
                e.o_pool = VK_NULL_HANDLE;
                e.o_in = VK_NULL_HANDLE;
            }
        }
        if (ostep) {
            static std::atomic<bool> once{false};
            if (!once.exchange(true))
                WDB_LOG_WARN("AFR_RING own_queue_objects step=%s vk=%d (this entry's records use the application's queue)", ostep, static_cast<int>(ro));
        }
    }
    if (!step && md.b_usable() && b_family_of(md, sl.family) != hetero::kNone) {
        const BSanctioned bs;  // gated above
        const VkuDeviceDispatchTable* tb = dtab(&md, 1);
        const VkCommandPoolCreateInfo bpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
                                           b_family_of(md, sl.family)};  // chaos exec (3.6.6): B's family
        VkResult rb = tb->CreateCommandPool(md.dev[1], &bpci, nullptr, &e.b_pool);
        if (rb == VK_SUCCESS) {
            VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, e.b_pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
            rb = tb->AllocateCommandBuffers(md.dev[1], &ai, &e.b_out);
            if (rb == VK_SUCCESS) prepare_icd_dispatchable(e.b_out);
        }
        if (rb == VK_SUCCESS) {
            VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, 0};
            rb = tb->CreateFence(md.dev[1], &fci, nullptr, &e.b_fence);
        }
        // Optional (AFR.md 12.9): B's timestamps around the copy-out. Without them the handover split reports no B legs.
        const uint32_t bfam = b_family_of(md, sl.family);
        if (rb == VK_SUCCESS && md.b_ts_period > 0.0f && bfam < 16 && md.b_ts_bits[bfam] && tb->CreateQueryPool && tb->CmdWriteTimestamp) {
            const VkQueryPoolCreateInfo qci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, nullptr, 0, VK_QUERY_TYPE_TIMESTAMP, 2, 0};
            if (tb->CreateQueryPool(md.dev[1], &qci, nullptr, &e.b_ts) == VK_SUCCESS) e.b_ts_bits = md.b_ts_bits[bfam];
            else e.b_ts = VK_NULL_HANDLE;
        }
        if (rb != VK_SUCCESS) {  // no B objects: the entry still serves A frames; a B frame on it goes stale
            b_release(md, md.tab[1]->DestroyCommandPool, e.b_pool, false);
            e.b_pool = VK_NULL_HANDLE;
            e.b_out = VK_NULL_HANDLE;
            e.b_fence = VK_NULL_HANDLE;
            b_release(md, md.tab[1]->DestroyQueryPool, e.b_ts, false);
            e.b_ts = VK_NULL_HANDLE;
        }
    }
    if (step) {
        const BSanctioned rollback;
        free_ring_entry(md, e, true, false);
        e.made = false;
        return step;
    }
    e.made = true;
    e.a_fence_idle = e.a_ffence_idle = true;
    // The present thread's A command buffer by handle: lets a validation-layer message be attributed to the layer (bench 13.2).
    WDB_LOG_DEBUG("AFR_RING family=%u entry=%u a_in=0x%llx a_verify=0x%llx o_in=0x%llx", sl.family, static_cast<unsigned>(&e - sl.ring),
                  u(handle_bits(e.a_in)), u(handle_bits(e.a_verify)), u(handle_bits(e.o_in)));
    return nullptr;
}

}  // namespace

// ---- the transport (P1 section 7) over the swapchain's xfer channel (P2-transport.port.md) ------------------------------------

namespace {

// Before slot k is produced again: a slot whose last transfer ended without its release goes back to Free. Consuming: the
// copy-in is seen finished (claim_stage waited for its entry's a_fence, or for Stage 2a's Slot fence on stage 0; Stage 2a's own
// reuse of stage 0: wait_slots). Producing / Ready: a
// transfer that went stale before its copy-in, with B seen finished or never submitted (a B that may still write was
// aborted with kBusyB at the failure, transport_abort_b, and stays Lost).
void settle_slot(xfer::Channel& ch, uint32_t k) {
    switch (ch.slot[k].state) {
        case xfer::SlotState::Consuming: (void)xfer::release_slot(ch, k); break;
        case xfer::SlotState::Producing:
        case xfer::SlotState::Ready: xfer::abort_slot(ch, k, xfer::kBusyNone); break;
        default: break;
    }
}

void handover_hook_fn(void* ctx, uint8_t* bytes, VkDeviceSize n) {
    HandoverHook& h = *static_cast<HandoverHook*>(ctx);
    AfrSwap& s = *h.s;
    if (n < s.bytes) return;  // never: the channel was planned for this image
    const uint64_t t_diag = (h.debug || h.verify) ? mono_ns() : 0;
    if (t_diag && h.pt) diag_begin(h.pt->diag, t_diag);
    if (h.debug) frame_pixels(s, bytes, h.px0, h.pxc, &h.uniform);
    if (h.verify) verify_compare(*h.md, s, h.k, bytes, h.frame, h.idx);
    if (t_diag) {
        const uint64_t t1 = mono_ns();
        h.diag_ns += t1 - t_diag;
        if (h.pt) diag_end(h.pt->diag, t1);
    }
    if (h.md->afr && h.md->afr->opt.test_mark) {
        const uint32_t rows = std::min(kMarkPx, s.extent.height), cols = std::min(kMarkPx, s.extent.width);
        const size_t pitch = size_t{s.extent.width} * s.texel, layer = pitch * s.extent.height;
        for (uint32_t l = 0; l < s.layers; ++l)
            for (uint32_t y = 0; y < rows; ++y) std::memset(bytes + l * layer + y * pitch, 0xFF, size_t{cols} * s.texel);
    }
}

}  // namespace

const char* transport_make_stages(MDev& md, AfrSwap& s, uint32_t nstage, VkResult* r) {
    static thread_local char step_buf[64];
    xfer::ChannelDesc d;
    d.shape.format = s.format;
    d.shape.extent = {s.extent.width, s.extent.height, 1};
    d.shape.mips = 1;
    d.shape.layers = s.layers;
    d.shape.aspects = VK_IMAGE_ASPECT_COLOR_BIT;
    d.dir = xfer::Dir::BtoA;
    d.slots = nstage;
    d.client = "handover";
    d.tag = s.app;
    d.opaque = s.composite == VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;  // ruling 58 (packing only; the transport ignores it otherwise)
    const char* step = nullptr;
    s.ch = xfer::create(md, d, &step, r);
    if (!s.ch) {
        std::snprintf(step_buf, sizeof step_buf, "xfer:%s", step ? step : "?");
        return step_buf;
    }
    s.bytes = xfer::slot_bytes(*s.ch);  // 2a's w * h * layers * texel for every format it accepts (one tightly packed region)
    // SV (verify): A writes, the host reads. Not a transfer: it stays a staging buffer (P2 critique 7).
    const AfrDev* ad = md.afr;
    if (ad && ad->opt.verify && ad->opt.exec == Exec::Both && (s.usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT))
        for (uint32_t k = 0; k < nstage; ++k)
            if (const char* st = make_staging(md, 0, s.bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_HOST_CACHED_BIT, s.ho->mem_a,
                                              &s.stage[k].sv, r))
                return st;
    return nullptr;
}

bool transport_record_out(MDev& md, const VkuDeviceDispatchTable& tb, VkCommandBuffer cb, uint32_t family, AfrSwap& s, uint32_t img, uint32_t k) {
    if (!s.ch || k >= xfer::slots(*s.ch) || b_family_of(md, family) == hetero::kNone) return false;
    settle_slot(*s.ch, k);
    // proxy[img] is in PRESENT_SRC_KHR (the application's frame) and is left there.
    const xfer::ImageUse out{s.proxy[img], VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                             VK_ACCESS_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, kAnyAccess};
    return xfer::record_produce(*s.ch, k, tb, cb, b_family_of(md, family), out);  // B's command buffer: B's family (chaos exec 3.6.6)
}

bool transport_b_to_a(MDev&, AfrSwap& s, uint32_t k, bool b_usable, HandoverHook* hook, uint64_t* copy_ns) {
    *copy_ns = 0;
    if (!s.ch) return false;
    // A non-coherent B view needs an invalidate on B, which is out of use: the bytes are not trustworthy (P1 1.4 step 1).
    if (!b_usable && !xfer::producer_coherent(*s.ch)) return false;
    xfer::HostHook hh;
    if (hook) {
        hh.fn = &handover_hook_fn;
        hh.ctx = hook;
        // Ruling 58: only these read or write the bytes (a packed slot is decoded in place for them).
        hh.reads = hook->debug || hook->verify || (hook->md && hook->md->afr && hook->md->afr->opt.test_mark);
    }
    return xfer::host_step(*s.ch, k, hook ? &hh : nullptr, copy_ns) == VK_SUCCESS;
}

bool transport_record_in(MDev&, const VkuDeviceDispatchTable& ta, VkCommandBuffer cb, uint32_t family, AfrSwap& s, uint32_t img, uint32_t k) {
    if (!s.ch) return false;
    // A's swapchain image from UNDEFINED (overwritten whole), left in PRESENT_SRC_KHR.
    const xfer::ImageUse in{s.a_img[img], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                            VK_ACCESS_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, kAnyAccess};
    return xfer::record_consume(*s.ch, k, ta, cb, family, in);
}

const uint8_t* transport_b_bytes(AfrSwap& s, uint32_t k) { return s.ch ? xfer::peek(*s.ch, k) : nullptr; }

void transport_abort_b(AfrSwap& s, uint32_t k) {
    if (s.ch && k < xfer::slots(*s.ch)) xfer::abort_slot(*s.ch, k, xfer::kBusyB);
}

// ---- helpers of the deferred path --------------------------------------------------------------------------------------------

void cmd_stale_barrier(const VkuDeviceDispatchTable& t, VkCommandBuffer cb, VkImage img, uint32_t layers, VkImageLayout old_layout) {
    const VkImageMemoryBarrier b = image_barrier(img, layers, VK_ACCESS_MEMORY_WRITE_BIT, 0, old_layout, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    t.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
}

void cmd_verify_copy(const VkuDeviceDispatchTable& t, VkCommandBuffer cb, AfrSwap& s, uint32_t img, uint32_t k) {
    cmd_copy_out(t, cb, s.a_img[img], s, s.stage[k].sv.buf);
}

void frame_pixels(const AfrSwap& s, const uint8_t* p, char px0[9], char pxc[9], bool* uniform) {
    *uniform = false;
    px0[0] = pxc[0] = '-';
    px0[1] = pxc[1] = 0;
    if (!p || !s.texel) return;
    const size_t n = static_cast<size_t>(s.bytes) / s.texel;
    const size_t c = size_t{s.extent.height / 2} * s.extent.width + s.extent.width / 2;
    hex_px(p, s.texel, px0);
    hex_px(p + std::min(c, n ? n - 1 : 0) * s.texel, s.texel, pxc);
    bool uni = true;
    for (size_t x = 1; x < n && uni; ++x) uni = std::memcmp(p, p + x * s.texel, s.texel) == 0;
    *uniform = uni;
}

void verify_compare(MDev& md, AfrSwap& s, uint32_t k, uint8_t* b, uint64_t frame, uint32_t idx) {
    Stage& st = s.stage[k];
    if (!st.sv.coherent) {
        const VkMappedMemoryRange mr{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr, st.sv.mem, 0, VK_WHOLE_SIZE};
        (void)md.tab[0]->InvalidateMappedMemoryRanges(md.dev[0], 1, &mr);
    }
    const size_t n = static_cast<size_t>(s.bytes);
    if (!b || !st.sv.map) return;
    // Chaos exec H9 (docs/CHAOS_EXEC.md 3.9): memcmp first; the per-texel difference only when the bytes differ and a tolerance is
    // set (tol 0, every non-chaos run: exact only, as before). flat: A's frame is one colour, which must match exactly.
    const uint32_t tol = md.afr ? md.afr->verify_tol : 0;
    const size_t texels = s.texel ? n / s.texel : 0;
    const bool flat = frame_flat(st.sv.map, n, s.texel);
    // Ruling 63, the learning run (docs/AFR.md 17.14): every compared frame is a sample, measured at tolerance 0; a frame of B that
    // differs is not shown: A's own picture goes to the screen (the bytes the copy-in carries are A's), and the line is INFO.
    if (dsync::learning(md)) {
        const bool same = std::memcmp(st.sv.map, b, n) == 0;
        VerifyDiff vd;
        if (!same) vd = verify_diff(st.sv.map, b, vdiff::layout_of(s.format).size ? texels : n, s.format, 0);
        dsync::learn_sample(md, frame, same, same || vd.supported, texels, same ? 0 : vd.diff_px, same ? 0 : vd.max_delta);
        if (same) {
            stats().verify_ok.fetch_add(1, std::memory_order_relaxed);
            WDB_LOG_DEBUG("AFR_VERIFY frame=%llu sc=0x%llx idx=%u result=ok bytes=%zu first_diff=- tol=0 px=%zu diff_px=0 max_delta=0 flat=%d exact=1 learn=1", u(frame),
                          u(s.app), idx, n, texels, flat ? 1 : 0);
            return;
        }
        stats().verify_mismatch.fetch_add(1, std::memory_order_relaxed);
        size_t d0 = 0;
        while (d0 < n && st.sv.map[d0] == b[d0]) ++d0;
        WDB_LOG_INFO("AFR_VERIFY frame=%llu sc=0x%llx idx=%u result=mismatch bytes=%zu first_diff=%zu tol=0 px=%zu diff_px=%llu max_delta=%u flat=%d exact=0 learn=1 shown=a",
                     u(frame), u(s.app), idx, n, d0, texels, u(vd.diff_px), vd.max_delta, flat ? 1 : 0);
        std::memcpy(b, st.sv.map, n);
        return;
    }
    if (std::memcmp(st.sv.map, b, n) == 0) {
        stats().verify_ok.fetch_add(1, std::memory_order_relaxed);
        WDB_LOG_INFO("AFR_VERIFY frame=%llu sc=0x%llx idx=%u result=ok bytes=%zu first_diff=- tol=%u px=%zu diff_px=0 max_delta=0 flat=%d exact=1", u(frame),
                     u(s.app), idx, n, tol, texels, flat ? 1 : 0);
        return;
    }
    size_t d = 0;
    while (d < n && st.sv.map[d] == b[d]) ++d;
    if (tol == 0) {
        stats().verify_mismatch.fetch_add(1, std::memory_order_relaxed);
        WDB_LOG_ERROR("AFR_VERIFY frame=%llu sc=0x%llx idx=%u result=mismatch bytes=%zu first_diff=%zu tol=0 px=%zu diff_px=- max_delta=- flat=%d exact=0", u(frame),
                      u(s.app), idx, n, d, texels, flat ? 1 : 0);
        return;
    }
    VerifyDiff vd = verify_diff(st.sv.map, b, vdiff::layout_of(s.format).size ? texels : n, s.format, tol);
    vd.px = texels;
    const bool ok = verify_ok(vd, flat, tol);
    char dpx[24] = "-", mxd[16] = "-";
    if (vd.supported) {
        std::snprintf(dpx, sizeof dpx, "%llu", u(vd.diff_px));
        std::snprintf(mxd, sizeof mxd, "%u", vd.max_delta);
    }
    if (ok) {
        stats().verify_ok.fetch_add(1, std::memory_order_relaxed);
        stats().verify_ok_tol.fetch_add(1, std::memory_order_relaxed);
        WDB_LOG_INFO("AFR_VERIFY frame=%llu sc=0x%llx idx=%u result=ok bytes=%zu first_diff=%zu tol=%u px=%zu diff_px=%s max_delta=%s flat=%d exact=0", u(frame),
                     u(s.app), idx, n, d, tol, texels, dpx, mxd, flat ? 1 : 0);
    } else {
        stats().verify_mismatch.fetch_add(1, std::memory_order_relaxed);
        WDB_LOG_ERROR("AFR_VERIFY frame=%llu sc=0x%llx idx=%u result=mismatch bytes=%zu first_diff=%zu tol=%u px=%zu diff_px=%s max_delta=%s flat=%d exact=0",
                      u(frame), u(s.app), idx, n, d, tol, texels, dpx, mxd, flat ? 1 : 0);
    }
}

HandoverDev* handover_dev(MDev& md) {
    if (!md.afr) return nullptr;
    std::lock_guard<std::mutex> lk(md.afr->ho_mu);
    return md.afr->ho;
}

Slot* present_slot(MDev& md, HandoverDev& ho, uint32_t family, const char** step, VkResult* r) {
    std::lock_guard<std::mutex> lk(ho.mu);
    return slot_for(md, ho, family, step, r);
}

RingEntry* claim_ring(MDev& md, HandoverDev& ho, Slot& sl, const char** step, VkResult* r) {
    RingEntry* e = nullptr;
    VkFence wait[2];
    uint32_t nwait = 0;
    *step = nullptr;
    *r = VK_SUCCESS;
    {
        std::lock_guard<std::mutex> lk(ho.mu);
        for (uint32_t i = 0; i < kRing && !e; ++i) {
            const uint32_t at = (sl.ring_next + i) % kRing;
            RingEntry& c = sl.ring[at];
            if (c.state != RingEntry::Free && c.state != RingEntry::InFlightA) continue;
            if (!c.made && (*step = ring_entry_make(md, sl, c, r)) != nullptr) return nullptr;
            e = &c;
            sl.ring_next = at + 1;
        }
        if (!e) {
            *step = "ring_full";
            *r = VK_ERROR_TOO_MANY_OBJECTS;
            return nullptr;
        }
        if (!e->a_fence_idle) wait[nwait++] = e->a_fence;
        if (!e->a_ffence_idle) wait[nwait++] = e->a_ffence;
        e->state = RingEntry::Claimed;
        if (!nwait) ++e->gen;  // nothing pending: its last copy-in is known done
    }
    // Its last use must be done on A (normally long since: the ring is deeper than the FIFO). A-only, bounded. gen moves
    // only once the wait succeeded: claim_stage skips its own wait on a changed gen (the copy-in is then known done).
    if (nwait) {
        *r = wait_a(md, nwait, wait, md.wait_limit_ns);
        std::lock_guard<std::mutex> lk(ho.mu);
        if (*r != VK_SUCCESS) {
            e->state = RingEntry::InFlightA;
            *step = "ring_a_previous";
            return nullptr;
        }
        e->a_fence_idle = e->a_ffence_idle = true;
        ++e->gen;
    }
    return e;
}

void unclaim_ring(HandoverDev& ho, RingEntry& e) {
    std::lock_guard<std::mutex> lk(ho.mu);
    e.state = RingEntry::Free;
}

bool claim_stage(MDev& md, HandoverDev& ho, AfrSwap& s, uint64_t token, uint32_t* k, VkResult* r) {
    RingEntry* last = nullptr;
    uint64_t gen = 0;
    VkFence wait[2];
    uint32_t nwait = 0;
    *r = VK_SUCCESS;
    {
        std::lock_guard<std::mutex> lk(ho.mu);
        uint32_t found = UINT32_MAX;
        for (uint32_t i = 0; i < s.nstage && found == UINT32_MAX; ++i) {
            const uint32_t at = (s.stage_next + i) % s.nstage;
            if (!s.stage[at].owner) found = at;
        }
        if (found == UINT32_MAX) return false;  // every slot belongs to a queued record (P1 critique 3)
        s.stage_next = found + 1;
        Stage& st = s.stage[found];
        st.owner = token;
        *k = found;
        // A Stage 2a copy-in that read this slot (stage 0) must be done. Its fence is the family Slot's, which Stage 2a resets
        // and waits for under this mutex, so it is waited for here under the mutex too (A-only, bounded, as Stage 2a's own
        // wait_slots). A later Stage 2a submit on that Slot waited for it first (a_seq moved): nothing to wait for then.
        if (Slot* sl = st.last_2a) {
            if (sl->a_seq == st.last_2a_seq && !sl->a_dead) {
                *r = wait_a(md, 1, &sl->a_fence, md.wait_limit_ns);
                if (*r != VK_SUCCESS) {
                    sl->a_busy = true;
                    st.owner = 0;
                    return false;
                }
            }
            st.last_2a = nullptr;
        }
        // The copy-in that last read SA must be done, unless its entry was claimed again since (that claim's wait saw it
        // finished: claim_ring moves gen only after a successful wait).
        last = st.last;
        if (last && last->gen == st.last_gen && !last->a_fence_idle) {
            wait[nwait++] = last->a_fence;
            gen = last->gen;
        }
    }
    if (nwait) {
        *r = wait_a(md, nwait, wait, md.wait_limit_ns);
        std::lock_guard<std::mutex> lk(ho.mu);
        // The fence may have been reset and resubmitted meanwhile (the entry was claimed again, after its claimer saw it
        // signalled): a moved gen proves the copy-in this stage cares about is done.
        if (*r != VK_SUCCESS && last->gen != gen) *r = VK_SUCCESS;
        if (*r != VK_SUCCESS) {
            s.stage[*k].owner = 0;
            return false;
        }
    }
    return true;
}

void release_stages(PresentRecord& rec, bool copied_in) {
    HandoverDev* ho = rec.as[0] ? rec.as[0]->ho : nullptr;
    if (!ho) return;
    std::lock_guard<std::mutex> lk(ho->mu);
    for (uint32_t i = 0; i < rec.n; ++i) {
        if (!rec.handed[i] || !rec.as[i]) continue;
        Stage& st = rec.as[i]->stage[rec.stage[i]];
        st.owner = 0;
        if (copied_in && rec.ring) {
            st.last = rec.ring;
            st.last_gen = rec.ring->gen;
        }
    }
}

void release_ring(PresentRecord& rec, bool park) {
    HandoverDev* ho = rec.as[0] ? rec.as[0]->ho : nullptr;
    if (!ho || !rec.ring) return;
    std::lock_guard<std::mutex> lk(ho->mu);
    if (rec.ring->state != RingEntry::Parked) rec.ring->state = park ? RingEntry::Parked : RingEntry::InFlightA;
}

void retire_after_present(MDev& md, PresentRecord& rec, const VkPresentInfoKHR* pi, const VkPresentInfoKHR* used, VkResult r, bool waited_fwd) {
    if (waited_fwd) {  // the present (or the HUD's submit) waits for fwd: never signal it again, whatever happens
        release_ring(rec, true);
        return;
    }
    if (used != pi || r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR || r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_ERROR_SURFACE_LOST_KHR ||
        r == VK_ERROR_FULL_SCREEN_EXCLUSIVE_MODE_LOST_EXT || r == VK_ERROR_DEVICE_LOST)
        return;
    HandoverDev* ho = rec.as[0] ? rec.as[0]->ho : nullptr;
    if (!ho) return;
    std::lock_guard<std::mutex> lk(ho->mu);
    for (uint32_t i = 0; i < rec.n; ++i) {
        AfrSwap* s = rec.as[i];
        if (!s || s->released || rec.idx[i] >= s->sem.size()) continue;
        VkSemaphore fresh = VK_NULL_HANDLE;
        const VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, nullptr, 0};
        if (md.tab[0]->CreateSemaphore(md.dev[0], &si, nullptr, &fresh) != VK_SUCCESS) {
            fail(md, OffReason::Internal, false);
            return;
        }
        ho->graveyard.push_back(s->sem[rec.idx[i]]);
        s->sem[rec.idx[i]] = fresh;
    }
    WDB_LOG_INFO("AFR_HANDOVER semaphores_replaced present_result=%s", res_name(r));
}

namespace {

void handover_impl(MDev& md, const QueueEntry& qe, VkQueue queue, const VkPresentInfoKHR* app, const VkPresentInfoKHR* a, HandoverResult* res) {
    AfrDev* ad = md.afr;
    t_last.k = 0;
    t_last.pi = nullptr;
    if (!ad || !ad->on() || !app || !a || !app->pSwapchains || !app->pImageIndices) return;
    if (!md.b_usable() || !md.b_executes()) {
        turn_off(md, md.b_usable() ? OffReason::RecordOnly : OffReason::BDegraded);
        return;
    }
    // exec=owner with proxies: the frame's render work went to B only, so A's image lacks it. A swapchain that is presented
    // but cannot be handed over then ends AFR (one bad frame, A11) rather than show an unrendered image every B frame.
    // exec=both: A rendered the frame too, and presenting A's image is right.
    const bool a_lacks_frame = ad->opt.exec == Exec::Owner && ad->swapchains.load(std::memory_order_acquire) > 0;
    if (!qe.b) {  // a queue without a B twin: this frame is A's (owner_forced_a)
        if (a_lacks_frame) {
            WDB_LOG_WARN("AFR_HANDOVER fail step=no_b_queue family=%u", qe.family);
            fail(md, OffReason::HandoverFail, true);
        }
        return;
    }
    HandoverDev* ho;
    {
        std::lock_guard<std::mutex> lk(ad->ho_mu);
        ho = ad->ho;
    }
    if (!ho) return;  // no swapchain got proxies
    const uint64_t t0 = mono_ns();
    std::lock_guard<std::mutex> lk(ho->mu);
    if (ho->b_fence_lost) return;  // an earlier handover failed (AFR is off by now)

    Item it[kMaxHand];
    uint32_t k = 0, missing = 0;
    for (uint32_t i = 0; i < app->swapchainCount; ++i) {
        Wrapped* w = checked(app->pSwapchains[i]);
        auto* e = w ? static_cast<SwapchainExt*>(w->ext) : nullptr;
        AfrSwap* s = e ? e->afr : nullptr;
        // CONCURRENT: the copy-in runs on the present queue's family, which must be one of the swapchain's (as the HUD checks).
        const bool family_ok = !s || s->sharing != VK_SHARING_MODE_CONCURRENT ||
                               std::find(s->families.begin(), s->families.end(), qe.family) != s->families.end();
        if (!s || !s->made || s->released || app->pImageIndices[i] >= s->proxy.size() || !family_ok || k == kMaxHand) {
            ++missing;
            continue;
        }
        it[k++] = Item{s, app->pImageIndices[i]};
    }
    if (missing && a_lacks_frame) {
        WDB_LOG_WARN("AFR_HANDOVER fail step=swapchain_not_handed_over swapchains=%u handed=%u family=%u", app->swapchainCount, k, qe.family);
        fail(md, OffReason::HandoverFail, true);
        return;
    }
    if (!k) return;

    // Everything the present needs from the arena, before anything is submitted: a failure later must not leave the
    // application's semaphores consumed and the present waiting for them (or the layer's left signalled).
    const uint32_t nw = app->waitSemaphoreCount;
    VkSemaphore* bw = thread_arena().alloc_array<VkSemaphore>(nw ? nw : 1);
    VkPipelineStageFlags* stages = thread_arena().alloc_array<VkPipelineStageFlags>(nw ? nw : 1);
    VkSemaphore* sig = thread_arena().alloc_array<VkSemaphore>(k);
    const VkPresentInfoKHR* p_layer = sig ? present_copy(a, k, sig) : nullptr;  // waits for the copy-in
    const VkPresentInfoKHR* p_none = present_copy(a, 0, nullptr);               // the application's waits were spent
    if (!bw || !stages || !p_layer || !p_none) {
        WDB_LOG_WARN("AFR_HANDOVER fail step=host_memory");
        fail(md, OffReason::Internal, true);
        return;
    }
    for (uint32_t i = 0; i < (nw ? nw : 1); ++i) stages[i] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    for (uint32_t j = 0; j < k; ++j) sig[j] = it[j].s->sem[it[j].idx];

    const char* step = nullptr;
    VkResult r = VK_SUCCESS;
    Slot* sl = slot_for(md, *ho, qe.family, &step, &r);
    if (!sl) {
        WDB_LOG_WARN("AFR_HANDOVER fail step=%s vk=%s family=%u", step ? step : "?", res_name(r), qe.family);
        fail(md, OffReason::Internal, true);
        return;
    }
    // The last copy-in (and verify) of every family must be done: this family's command buffers are reused, and SA and the
    // image semaphores are the swapchain's, whichever family last used them. Normally they are: each ran before its present.
    if ((r = wait_slots(md, *ho, md.wait_limit_ns)) != VK_SUCCESS) {
        WDB_LOG_WARN("AFR_HANDOVER fail step=a_previous_copy_in vk=%s", res_name(r));
        fail(md, OffReason::HandoverFail, true);
        return;
    }

    // ---- 1. B copy-out on qe.b, behind the application's present semaphores that are pending on B -------------------
    {
        const BSanctioned bs;  // gated on entry (b_usable)
        const VkuDeviceDispatchTable& tb = *dtab(&md, 1);
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
        r = tb.BeginCommandBuffer(sl->b_out, &bi);
        if (r == VK_SUCCESS) {
            bool recorded = true;
            for (uint32_t j = 0; j < k && recorded; ++j) recorded = transport_record_out(md, tb, sl->b_out, qe.family, *it[j].s, it[j].idx, 0);
            r = tb.EndCommandBuffer(sl->b_out);
            if (!recorded) {  // the transport refused the slot (misuse, AFR_XFER_MISUSE): a layer fault, not B's
                WDB_LOG_WARN("AFR_HANDOVER fail step=copy_out_slot");
                fail(md, OffReason::Internal, true);
                return;
            }
        }
    }
    if (r != VK_SUCCESS) {
        (void)fail_b(md, "afr handover record", "command_buffer", "b_error", r, VK_SUCCESS);
        fail(md, OffReason::HandoverFail, true);
        return;
    }
    uint32_t nb = 0;
    bool sent = false;
    {
        std::unique_lock<wdb::UTimedMutex> qlk;
        if (b_queue_lock(md, qe.b, &qlk) && md.b_usable()) {  // declared failed meanwhile: the idle probe may be behind us (invariant 22)
            for (uint32_t i = 0; i < nw; ++i) {
                Wrapped* w = checked(app->pWaitSemaphores[i]);
                if (!w || (wflags(w) & kFlagTimeline) || !(w->mask & kMaskB) || !sync::needs_b_consume(wr_bits(w))) continue;
                wr_and_not(w, sync::bit(1));  // consumed on B by this submit
                bw[nb++] = handle_from<VkSemaphore>(w->real[1]);
            }
            const BSanctioned bs;
            VkCommandBuffer cbs[2] = {test_stall_handover(md, qe), sl->b_out};  // [0]: WDB_TEST_B_STALL=handover, else null
            const uint32_t first = cbs[0] ? 0 : 1;
            VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, nb, bw, stages, 2 - first, cbs + first, 0, nullptr};
            const BWatch watch(md);
            r = dtab(&md, 1)->QueueSubmit(qe.b, 1, &si, ho->b_fence);
            if (btrace::on()) btrace::layer_submit(md, 1, qe.b, "handover_out", 1, &si, r);
            sent = true;
        }
    }
    if (!sent) {
        turn_off(md, OffReason::BDegraded);
        return;
    }
    res->consumed_b = nb > 0;
    if (r != VK_SUCCESS) {
        char obj[48];
        std::snprintf(obj, sizeof obj, "queue:0x%llx", u(handle_bits(qe.b)));
        (void)fail_b(md, "afr handover copy-out", obj, "b_error", r, VK_SUCCESS);
        fail(md, OffReason::HandoverFail, true);
        return;
    }

    // ---- 2. wait for B (bounded, F5) ------------------------------------------------------------------------------------
    const uint64_t tw0 = mono_ns();
    if (ad->pacer) {  // the pacer's service sample: only when B was still working at the first look (P7 critique 4)
        const BSanctioned bs;  // in flight: gated before the submit
        res->sample_ok = dtab(&md, 1)->GetFenceStatus(md.dev[1], ho->b_fence) == VK_NOT_READY;
    }
    const sync::BoundedResult bw_res = sync::bounded_wait(mono_ns, md.wait_limit_ns, md.wait_limit_ns, [&](uint64_t slice) {
        const BSanctioned bs;  // in flight: gated before the submit
        return dtab(&md, 1)->WaitForFences(md.dev[1], 1, &ho->b_fence, VK_TRUE, slice);
    });
    mirror::stats().wait_slices.fetch_add(bw_res.slices, std::memory_order_relaxed);
    const uint64_t wait_ns = mono_ns() - tw0;
    if (bw_res.result == VK_SUCCESS) res->t_done_ns = tw0 + wait_ns;  // P8: B's copy-out seen complete
    if (bw_res.result != VK_SUCCESS) {
        ho->b_fence_lost = true;  // pending: never reset or reused; destroyed after B's drain (handover_dev_destroy)
        for (uint32_t j = 0; j < k; ++j) transport_abort_b(*it[j].s, 0);  // B may still write the slots
        if (bw_res.result == VK_TIMEOUT) mirror::stats().wait_timeouts.fetch_add(1, std::memory_order_relaxed);
        char obj[48];
        std::snprintf(obj, sizeof obj, "fence:0x%llx", u(handle_bits(ho->b_fence)));
        (void)fail_b(md, "afr handover wait", obj, bw_res.result == VK_TIMEOUT ? "handover_timeout" : "b_error", bw_res.result, VK_SUCCESS);
        fail(md, OffReason::HandoverFail, true);
        return;
    }
    if (md.b_usable()) {
        const BSanctioned bs;
        r = dtab(&md, 1)->ResetFences(md.dev[1], 1, &ho->b_fence);
    } else {
        r = VK_ERROR_DEVICE_LOST;  // degraded by another thread meanwhile: no reset on B any more (invariant 22)
    }
    // B's frame is complete either way; a fence that cannot be reset ends AFR after this handover.
    const bool stop_after = r != VK_SUCCESS;
    if (stop_after) ho->b_fence_lost = true;

    // ---- 3. WDB_AFR_VERIFY (exec=both): A's own rendering of the frame into SV, before the host step ---------------------
    const VkuDeviceDispatchTable& ta = *md.tab[0];
    const uint64_t frame = ad->frame.load(std::memory_order_relaxed);
    bool a_consumed = false;  // the application's present semaphores were consumed on A by the verify submit
    bool verified = false;    // A's copy into SV is finished: the host step compares
    uint64_t verify_wait_ns = 0;  // waiting for A's verify copy: a diagnostic, left out of handover_us
    if (ad->opt.verify && ad->opt.exec == Exec::Both) {
        bool can = true;
        for (uint32_t j = 0; j < k; ++j) can = can && it[j].s->stage[0].sv.buf != VK_NULL_HANDLE;
        if (can) {
            VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
            r = ta.BeginCommandBuffer(sl->a_verify, &bi);
            if (r == VK_SUCCESS) {
                for (uint32_t j = 0; j < k; ++j) cmd_verify_copy(ta, sl->a_verify, *it[j].s, it[j].idx, 0);
                r = ta.EndCommandBuffer(sl->a_verify);
            }
            if (r == VK_SUCCESS) r = ta.ResetFences(md.dev[0], 1, &sl->a_fence);
            if (r == VK_SUCCESS) {
                VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, a->waitSemaphoreCount, a->pWaitSemaphores, stages, 1, &sl->a_verify, 0, nullptr};
                r = ta.QueueSubmit(queue, 1, &si, sl->a_fence);
                if (r != VK_SUCCESS) sl->a_dead = true;  // reset, never submitted
                else ++sl->a_seq;
            }
            if (r != VK_SUCCESS) {
                WDB_LOG_WARN("AFR_HANDOVER fail step=verify_submit vk=%s", res_name(r));
                fail(md, OffReason::HandoverFail, true);
                return;  // the application's semaphores were not consumed: A presents its own image
            }
            a_consumed = true;
            for (uint32_t i = 0; i < nw; ++i)
                if (Wrapped* w = checked(app->pWaitSemaphores[i]); w && !(wflags(w) & kFlagTimeline)) wr_and_not(w, sync::bit(0));
            const uint64_t tv0 = mono_ns();
            r = wait_a(md, 1, &sl->a_fence, md.wait_limit_ns);
            verify_wait_ns = mono_ns() - tv0;
            if (r != VK_SUCCESS) {
                sl->a_busy = true;  // submitted, not seen finished: SV and SA are not freed under it (release_swap)
                WDB_LOG_WARN("AFR_HANDOVER fail step=verify_wait vk=%s", res_name(r));
                fail(md, OffReason::HandoverFail, true);
                res->present = p_none;  // the waits are spent
                return;
            }
            verified = true;  // compared in the host step (the hook), before the test mark
        }
    }

    // ---- 3b. the transport's host step: DEBUG pixels of B's frame, the verify compare, the test mark (one hook) --------
    const bool debug = log::enabled(log::Level::Debug);
    uint64_t copy_ns[kMaxHand] = {};
    HandoverHook hook[kMaxHand];
    res->t_xfer_start_ns = mono_ns();
    for (uint32_t j = 0; j < k; ++j) {
        hook[j].md = &md;
        hook[j].s = it[j].s;
        hook[j].k = 0;
        hook[j].idx = it[j].idx;
        hook[j].frame = frame;
        hook[j].debug = debug;
        hook[j].verify = verified;
        if (!transport_b_to_a(md, *it[j].s, 0, md.b_usable(), &hook[j], &copy_ns[j])) {
            WDB_LOG_WARN("AFR_HANDOVER fail step=host_step");
            fail(md, OffReason::HandoverFail, true);
            if (a_consumed) res->present = p_none;  // the waits are spent
            return;
        }
    }

    res->t_ready_ns = res->t_xfer_done_ns = mono_ns();  // B's frame complete and its bytes on A's side (the pacer's ready time)

    // ---- 4. A copy-in on the application's present queue -----------------------------------------------------------------
    {
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
        r = ta.BeginCommandBuffer(sl->a_in, &bi);
        if (r == VK_SUCCESS) {
            bool recorded = true;
            for (uint32_t j = 0; j < k && recorded; ++j) recorded = transport_record_in(md, ta, sl->a_in, qe.family, *it[j].s, it[j].idx, 0);
            r = ta.EndCommandBuffer(sl->a_in);
            if (r == VK_SUCCESS && !recorded) r = VK_ERROR_UNKNOWN;  // the transport refused the slot (AFR_XFER_MISUSE)
        }
        if (r == VK_SUCCESS) r = ta.ResetFences(md.dev[0], 1, &sl->a_fence);
        if (r == VK_SUCCESS) {
            const uint32_t naw = a_consumed ? 0 : a->waitSemaphoreCount;
            VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, naw, naw ? a->pWaitSemaphores : nullptr, stages, 1, &sl->a_in, k, sig};
            r = ta.QueueSubmit(queue, 1, &si, sl->a_fence);
            if (r != VK_SUCCESS) {
                sl->a_dead = true;  // reset, never submitted
            } else {
                // The deferred path may claim stage 0 next: its claim waits for this copy-in (claim_stage).
                ++sl->a_seq;
                for (uint32_t j = 0; j < k; ++j) {
                    it[j].s->stage[0].last_2a = sl;
                    it[j].s->stage[0].last_2a_seq = sl->a_seq;
                }
            }
        }
    }
    if (r != VK_SUCCESS) {
        // A failed submit leaves the application's semaphores as they were: the present still waits for them (unless
        // verify spent them). A presents its own image; one frame, then AFR stops (A11).
        WDB_LOG_WARN("AFR_HANDOVER fail step=copy_in vk=%s", res_name(r));
        fail(md, OffReason::HandoverFail, true);
        if (a_consumed) res->present = p_none;
        return;
    }
    if (!a_consumed)  // consumed on A by the copy-in: not again after the present (sync.cpp)
        for (uint32_t i = 0; i < nw; ++i)
            if (Wrapped* w = checked(app->pWaitSemaphores[i]); w && !(wflags(w) & kFlagTimeline)) wr_and_not(w, sync::bit(0));
    const VkPresentInfoKHR* p = p_layer;
    res->present = p;
    res->handed_over = true;
    t_last.pi = p;
    t_last.k = k;
    for (uint32_t j = 0; j < k; ++j) {
        t_last.s[j] = it[j].s;
        t_last.idx[j] = it[j].idx;
    }

    // ---- statistics, AFR_FRAME ------------------------------------------------------------------------------------------
    const uint64_t t_end = mono_ns();
    Stats& st = stats();
    uint64_t diag_ns = verify_wait_ns;
    for (uint32_t j = 0; j < k; ++j) diag_ns += hook[j].diag_ns;
    const uint64_t total = minus_diag(t_end - t0, diag_ns);  // without the DEBUG scan and the verify (pre-mortem 5)
    st.handover_diag_us.record(diag_ns);
    st.handover_host_leg_us.record(minus_diag(res->t_xfer_done_ns - res->t_xfer_start_ns, diag_ns - verify_wait_ns));
    st.stage2a_held_us.record(t_end - t0);  // the application's present and A's queue mutex held for the whole handover
    for (uint32_t j = 0; j < k; ++j) {
        const AfrSwap& s = *it[j].s;
        st.handovers.fetch_add(1, std::memory_order_relaxed);
        st.handover_bytes.fetch_add(s.bytes, std::memory_order_relaxed);
        st.handover_wait_ns.fetch_add(wait_ns, std::memory_order_relaxed);
        st.handover_copy_ns.fetch_add(copy_ns[j], std::memory_order_relaxed);
        st.handover_us.record(total);
        WDB_LOG_DEBUG("AFR_FRAME frame=%llu owner=b sc=0x%llx idx=%u wait_us=%llu copy_us=%llu total_us=%llu px0=%s pxc=%s uniform=%d diag_us=%llu "
                      "held_us=%llu",
                      u(frame), u(s.app), it[j].idx, u(wait_ns / 1000), u(copy_ns[j] / 1000), u(total / 1000), hook[j].px0, hook[j].pxc,
                      hook[j].uniform ? 1 : 0, u(diag_ns / 1000), u((t_end - t0) / 1000));
    }
    if (stop_after) fail(md, OffReason::HandoverFail, false);
}

}  // namespace

void edit_swapchain_ci(MDev& md, VkSwapchainCreateInfoKHR* a) {
    t_usage_added = 0;
    t_depth_set = false;
    t_own.set = false;
    AfrDev* ad = md.afr;
    if (!ad || !ad->on() || !a) return;
    const VkImageUsageFlags want = VK_IMAGE_USAGE_TRANSFER_DST_BIT | (ad->opt.verify ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0);
    const VkImageUsageFlags add = want & ~a->imageUsage;
    // The surface's capabilities: the usage the handover needs, and the image counts the depth comes from (P1 section 1.7).
    // Not asked when neither is needed (Stage 2a asked only for the usage).
    if (!add && ad->opt.depth == 0) return;
    const VkuInstanceDispatchTable* it = md.inst && md.inst->inst ? &md.inst->inst->table : nullptr;
    VkSurfaceCapabilitiesKHR caps{};
    VkResult r = VK_ERROR_EXTENSION_NOT_PRESENT;
    if (it && it->GetPhysicalDeviceSurfaceCapabilitiesKHR) r = it->GetPhysicalDeviceSurfaceCapabilitiesKHR(md.phys_a, a->surface, &caps);
    if (ad->opt.depth > 0 && r == VK_SUCCESS) {
        const bool shared = a->presentMode == VK_PRESENT_MODE_SHARED_DEMAND_REFRESH_KHR || a->presentMode == VK_PRESENT_MODE_SHARED_CONTINUOUS_REFRESH_KHR;
        t_depth = plan_depth(a->minImageCount, caps.minImageCount, caps.maxImageCount, ad->opt.depth, shared, ad->opt.test_max_images);
        t_depth_set = true;
        a->minImageCount = t_depth.min_images;
    }
    // P9 (DECISIONS 22): a swapchain whose records may go to the layer's own queue: that family must present to this surface,
    // and the images must be usable from it (afr_own_queue.h plan_sharing). Only with a deferred present (depth > 0).
    if (ad->own_on && t_depth_set && t_depth.depth > 0 && it && it->GetPhysicalDeviceSurfaceSupportKHR) {
        VkBool32 sup = VK_FALSE;
        const VkResult rs = it->GetPhysicalDeviceSurfaceSupportKHR(md.phys_a, md.own.family, a->surface, &sup);
        OwnEdit& oe = t_own;
        oe.set = true;
        oe.app_mode = a->imageSharingMode;
        oe.app_n = a->imageSharingMode == VK_SHARING_MODE_CONCURRENT && a->pQueueFamilyIndices ? std::min(a->queueFamilyIndexCount, ownq::kMaxShareFamilies) : 0;
        for (uint32_t i = 0; i < oe.app_n; ++i) oe.app_fam[i] = a->pQueueFamilyIndices[i];
        oe.sh = ownq::plan_sharing(a->imageSharingMode, a->pQueueFamilyIndices, a->imageSharingMode == VK_SHARING_MODE_CONCURRENT ? a->queueFamilyIndexCount : 0,
                                   md.families.data(), static_cast<uint32_t>(md.families.size()), md.own.family, rs == VK_SUCCESS && sup == VK_TRUE);
        if (oe.sh.ok && oe.sh.changed) {
            a->imageSharingMode = oe.sh.mode;
            a->queueFamilyIndexCount = oe.sh.n;
            a->pQueueFamilyIndices = oe.sh.fam;  // thread-local: lives until this thread's next swapchain creation
        }
        if (!oe.sh.ok && !ad->own_swap_warned.exchange(true, std::memory_order_relaxed))
            WDB_LOG_WARN("AFR_PRESENT_QUEUE dev=D%u fallback=app sc=- family=%u why=%s vk=%s (this swapchain's frames stay on the application's queue)",
                         md.data ? md.data->index : 0, md.own.family, oe.sh.why, res_name(rs));
    }
    if (!add) return;
    if (r != VK_SUCCESS || (caps.supportedUsageFlags & add) != add) {
        WDB_LOG_WARN("AFR_SWAPCHAIN sc=- usage_missing=0x%x supported=0x%x vk=%s (the surface cannot take the handover's copies)", add,
                     caps.supportedUsageFlags, res_name(r));
        turn_off(md, OffReason::Usage);
        return;
    }
    a->imageUsage |= add;  // decided once, at creation, and logged with AFR_SWAPCHAIN (as the HUD's H3)
    t_usage_added = add;
}

void swapchain_created(MDev& md, Wrapped* sw, const VkSwapchainCreateInfoKHR* a, uint32_t app_min_images) {
    const VkImageUsageFlags added = t_usage_added;
    const bool depth_set = t_depth_set;
    const DepthPlan dp = t_depth;
    const OwnEdit oe = t_own;
    t_usage_added = 0;
    t_depth_set = false;
    t_own.set = false;
    AfrDev* ad = md.afr;
    auto* e = sw ? static_cast<SwapchainExt*>(sw->ext) : nullptr;
    // Every swapchain gets one in afr mode (P1 section 2.4): its sc_mu and report exist whatever AFR's state; one made while
    // AFR is off never gets proxies and is never deferred.
    if (!ad || !e || !a || e->afr) return;
    auto* s = new (std::nothrow) AfrSwap;
    if (!s) return;  // no proxies for it: its images stay A-only
    s->app = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(sw));
    s->real = handle_from<VkSwapchainKHR>(sw->real[0]);
    s->min_app = app_min_images;
    s->min_set = a->minImageCount;
    if (depth_set) {
        s->depth = dp.depth;
        s->depth_why = dp.why;
    } else {
        s->depth = 0;
        s->depth_why = ad->on() ? DepthReason::Knob : DepthReason::AfrOff;
    }
    s->nstage = s->depth + 1;
    s->format = a->imageFormat;
    s->extent = a->imageExtent;
    s->layers = std::max(1u, a->imageArrayLayers);
    s->usage = a->imageUsage;
    s->usage_added = added;
    s->flags = a->flags;
    s->composite = a->compositeAlpha;
    s->sharing = a->imageSharingMode;
    if (a->imageSharingMode == VK_SHARING_MODE_CONCURRENT && a->pQueueFamilyIndices)
        s->families.assign(a->pQueueFamilyIndices, a->pQueueFamilyIndices + a->queueFamilyIndexCount);
    if (oe.set) {
        // P9: the proxies and the application-queue checks keep the application's sharing; A's swapchain has the edited one.
        s->sharing = oe.app_mode;
        s->families.assign(oe.app_fam, oe.app_fam + oe.app_n);
        s->own_ok = oe.sh.ok;
        s->own_edit = oe.sh.edit;
        s->own_why = oe.sh.why;
    }
    if (a->flags & VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR)
        for (auto* p = static_cast<const VkBaseInStructure*>(a->pNext); p; p = p->pNext)
            if (p->sType == VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO) {
                const auto* fl = reinterpret_cast<const VkImageFormatListCreateInfo*>(p);
                if (fl->pViewFormats) s->view_formats.assign(fl->pViewFormats, fl->pViewFormats + fl->viewFormatCount);
            }
    e->afr = s;
}

void make_proxies(MDev& md, Wrapped* sw, const std::vector<VkImage>& a_real, std::vector<uint64_t>* b_real) {
    if (!b_real) return;
    b_real->assign(a_real.size(), 0);
    AfrDev* ad = md.afr;
    auto* e = sw ? static_cast<SwapchainExt*>(sw->ext) : nullptr;
    AfrSwap* s = e ? e->afr : nullptr;
    if (!ad || !s || a_real.empty()) return;
    std::lock_guard<std::mutex> lk(s->mu);
    if (s->made) {  // another thread made them first: the same proxies
        if (s->proxy.size() == a_real.size())
            for (size_t i = 0; i < a_real.size(); ++i) (*b_real)[i] = handle_bits(s->proxy[i]);
        return;
    }
    if (s->tried || s->released || !ad->on() || !md.b_usable() || !md.b_executes()) return;  // begin_present turns AFR off for B's health
    if (!s->nstage) s->nstage = 1;
    s->tried = true;

    const char* step = nullptr;
    VkResult r = VK_SUCCESS;
    OffReason why = OffReason::Internal;
    const uint32_t n = static_cast<uint32_t>(a_real.size());
    HandoverDev* ho = nullptr;
    // Texel size of the swapchain's format: only plain single-plane, uncompressed colour formats are copied.
    const VkFormat f = s->format;
    s->texel = vkuFormatIsCompressed(f) || vkuFormatIsMultiplane(f) || vkuFormatIsDepthOrStencil(f) || vkuFormatTexelsPerBlock(f) != 1
                   ? 0
                   : vkuFormatTexelBlockSize(f);
    s->bytes = VkDeviceSize{s->extent.width} * s->extent.height * s->layers * s->texel;
    if (!s->texel || !s->bytes) {
        step = "format";
        r = VK_ERROR_FORMAT_NOT_SUPPORTED;
        why = OffReason::Format;
    } else if (s->flags & VK_SWAPCHAIN_CREATE_PROTECTED_BIT_KHR) {
        step = "protected";
        r = VK_ERROR_FEATURE_NOT_PRESENT;
        why = OffReason::Proxy;
    } else if (!(ho = get_ho(md, &step, &r))) {
        why = OffReason::Internal;
    }
    if (!step) {
        s->ho = ho;
        s->a_img = a_real;
        s->proxy.assign(n, VK_NULL_HANDLE);
        s->proxy_mem.assign(n, VK_NULL_HANDLE);
        s->sem.assign(n, VK_NULL_HANDLE);
        if (!md.b_usable()) {
            step = "b_out_of_use";
            r = VK_ERROR_DEVICE_LOST;
            why = OffReason::BDegraded;
        } else {
            const BSanctioned bs;  // gated above: the creates are in flight even if B degrades meanwhile
            const VkuDeviceDispatchTable* tb = dtab(&md, 1);
            const VkPhysicalDeviceMemoryProperties& mb = md.inst->bring.b_mem;
            const bool mutable_fmt = (s->flags & VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR) != 0;
            VkImageFormatListCreateInfo fl{VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO, nullptr, static_cast<uint32_t>(s->view_formats.size()),
                                           s->view_formats.data()};
            // MUTABLE_FORMAT swapchain images are MUTABLE_FORMAT + EXTENDED_USAGE (VK_KHR_swapchain_mutable_format): the usage
            // may hold bits only a view format supports. Sharing as the swapchain's: B's queue families are A's.
            const bool concurrent = s->sharing == VK_SHARING_MODE_CONCURRENT && !s->families.empty();
            VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                                  mutable_fmt && !s->view_formats.empty() ? &fl : nullptr,
                                  mutable_fmt ? VkImageCreateFlags{VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT}
                                              : VkImageCreateFlags{0},
                                  VK_IMAGE_TYPE_2D,
                                  f,
                                  {s->extent.width, s->extent.height, 1},
                                  1,
                                  s->layers,
                                  VK_SAMPLE_COUNT_1_BIT,
                                  VK_IMAGE_TILING_OPTIMAL,
                                  s->usage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                                  concurrent ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE,
                                  concurrent ? static_cast<uint32_t>(s->families.size()) : 0u,
                                  concurrent ? s->families.data() : nullptr,
                                  VK_IMAGE_LAYOUT_UNDEFINED};
            why = OffReason::Proxy;
            uint32_t bfam[32] = {};
            if (md.hetero && md.hetero->pair) {
                // Chaos exec (H10, docs/CHAOS_EXEC.md 3.10): B is asked first whether it can make the proxy (a format, usage or
                // extent B cannot hold turns AFR off with step=b_format, never an error to the application), and the proxy's
                // CONCURRENT families are B's (3.6.5).
                const hetero::HeteroPair& hp = *md.hetero->pair;
                VkImageFormatProperties fp{};
                VkResult rf = VK_ERROR_FORMAT_NOT_SUPPORTED;
                if (hp.b_ifmt2) {
                    VkImageFormatListCreateInfo bfl = fl;
                    const VkPhysicalDeviceImageFormatInfo2 fi{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2, ici.pNext ? &bfl : nullptr, f,
                                                             VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL, ici.usage, ici.flags};
                    VkImageFormatProperties2 fp2{VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2, nullptr, {}};
                    rf = hp.b_ifmt2(hp.b_phys, &fi, &fp2);
                    fp = fp2.imageFormatProperties;
                } else if (hp.b_ifmt) {
                    rf = hp.b_ifmt(hp.b_phys, f, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL, ici.usage, ici.flags, &fp);
                }
                if (!hetero::proxy_fits_b(rf, fp, s->extent.width, s->extent.height, s->layers)) {
                    step = "b_format";
                    r = VK_ERROR_FORMAT_NOT_SUPPORTED;
                    why = OffReason::Format;
                }
                if (concurrent) {
                    const hetero::Sharing sh = hetero::map_sharing(ici.sharingMode, ici.pQueueFamilyIndices, ici.queueFamilyIndexCount, hp.queues, bfam,
                                                                   static_cast<uint32_t>(sizeof bfam / sizeof bfam[0]));
                    ici.sharingMode = sh.mode;
                    ici.queueFamilyIndexCount = sh.n;
                    ici.pQueueFamilyIndices = sh.n ? bfam : nullptr;
                }
            }
            for (uint32_t i = 0; i < n && !step; ++i) {
                if ((r = tb->CreateImage(md.dev[1], &ici, nullptr, &s->proxy[i])) != VK_SUCCESS) {
                    step = "proxy_image";
                    break;
                }
                VkMemoryRequirements mr{};
                tb->GetImageMemoryRequirements(md.dev[1], s->proxy[i], &mr);
                const uint32_t type = pick_type(mb, mr.memoryTypeBits, 0, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
                if (type == UINT32_MAX) {
                    step = "proxy_memory_type";
                    r = VK_ERROR_FEATURE_NOT_PRESENT;
                    break;
                }
                VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, type};
                if (!hetero::b_alloc_admit(md, mr.size, "afr_proxy")) {  // chaos exec: B's budget (3.8.3); B is degraded
                    step = "b_budget";
                    r = VK_ERROR_OUT_OF_DEVICE_MEMORY;
                    why = OffReason::BDegraded;
                    break;
                }
                if ((r = tb->AllocateMemory(md.dev[1], &mai, nullptr, &s->proxy_mem[i])) != VK_SUCCESS) {
                    step = "proxy_memory";
                    break;
                }
                hetero::b_alloc_done(md, s->proxy_mem[i], mr.size);
                if ((r = tb->BindImageMemory(md.dev[1], s->proxy[i], s->proxy_mem[i], 0)) != VK_SUCCESS) step = "proxy_bind";
            }
            if (!step) {
                why = OffReason::Internal;
                step = transport_make_stages(md, *s, s->nstage, &r);  // inside BSanctioned: B's part of the stage slots
                // chaos exec: B's budget refused a slot and degraded B. Under hetero only: outside it a B lost here is reported
                // as before (reason=internal), so nothing outside caps.hetero changes.
                if (step && md.hetero && !md.b_usable()) why = OffReason::BDegraded;
            }
        }
    }
    if (!step) {
        for (uint32_t i = 0; i < n && !step; ++i) {
            VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, nullptr, 0};
            if ((r = md.tab[0]->CreateSemaphore(md.dev[0], &si, nullptr, &s->sem[i])) != VK_SUCCESS) step = "semaphore";
        }
    }
    const char* fmt = gen::enum_name_VkFormat(static_cast<int64_t>(f));
    if (step) {
        WDB_LOG_WARN("AFR_SWAPCHAIN sc=0x%llx images=%u format=%s extent=%ux%u layers=%u usage_added=0x%x staging_bytes=%llu proxy=fail step=%s vk=%s "
                     "min_images_app=%u min_images=%u depth=%u depth_reason=%s transport=%s slots=%u present_queue=%s sharing_edit=%s present_queue_why=%s",
                     u(s->app), n, fmt ? fmt : "?", s->extent.width, s->extent.height, s->layers, s->usage_added, u(s->bytes), step, res_name(r), s->min_app,
                     s->min_set, s->depth, to_string(s->depth_why), s->ch ? xfer::to_string(xfer::rung(*s->ch)) : "-", s->ch ? xfer::slots(*s->ch) : 0u,
                     s->own_ok ? "own" : "app", s->own_edit, s->own_why);
        {
            const BSanctioned rollback;  // what was made while B was in use
            release_swap(md, *s, nullptr, false);  // nothing was submitted: no wait, semaphores destroyed directly
        }
        turn_off(md, why);
        return;
    }
    s->made = true;
    s->counted = true;
    ad->swapchains.fetch_add(1, std::memory_order_acq_rel);
    {
        std::lock_guard<std::mutex> hl(ho->mu);
        ho->live.push_back(s);
    }
    for (uint32_t i = 0; i < n; ++i) (*b_real)[i] = handle_bits(s->proxy[i]);
    WDB_LOG_INFO("AFR_SWAPCHAIN sc=0x%llx images=%u format=%s extent=%ux%u layers=%u usage_added=0x%x staging_bytes=%llu proxy=ok "
                 "min_images_app=%u min_images=%u depth=%u depth_reason=%s transport=%s slots=%u present_queue=%s sharing_edit=%s present_queue_why=%s",
                 u(s->app), n, fmt ? fmt : "?", s->extent.width, s->extent.height, s->layers, s->usage_added, u(s->bytes), s->min_app, s->min_set,
                 s->depth, to_string(s->depth_why), xfer::to_string(xfer::rung(*s->ch)), xfer::slots(*s->ch), s->own_ok ? "own" : "app", s->own_edit,
                 s->own_why);
    pace_reset(md, pace::Reset::Hard);  // a swapchain with proxies: the pacer's cadence starts again (P7)
    // The present thread runs from the first swapchain that can defer (P1.b). Without it the swapchain behaves as depth 0.
    if (s->depth > 0) (void)present_thread_start(md);
}

void swapchain_destroying(MDev& md, Wrapped* sw) {
    auto* e = sw ? static_cast<SwapchainExt*>(sw->ext) : nullptr;
    AfrSwap* s = e ? e->afr : nullptr;
    if (!s || s->released) return;
    std::lock_guard<std::mutex> lk(s->mu);
    HandoverDev* ho = s->ho;
    if (!ho) {
        s->released = true;
        return;
    }
    std::lock_guard<std::mutex> hl(ho->mu);
    ho->live.erase(std::remove(ho->live.begin(), ho->live.end(), s), ho->live.end());
    release_swap(md, *s, ho, false);
}

void swapchain_free(Wrapped* sw) {
    auto* e = sw ? static_cast<SwapchainExt*>(sw->ext) : nullptr;
    if (!e || !e->afr) return;
    AfrSwap* s = e->afr;
    e->afr = nullptr;
    if (s->ho && !s->released) {  // never destroyed through vkDestroySwapchainKHR: its objects are left to the device
        std::lock_guard<std::mutex> hl(s->ho->mu);
        s->ho->live.erase(std::remove(s->ho->live.begin(), s->ho->live.end(), s), s->ho->live.end());
    }
    delete s;
}

// Also destroys what swapchains the application never destroyed still hold; B objects follow invariant 22 (b_release).
void handover_dev_destroy(MDev& md) {
    AfrDev* ad = md.afr;
    if (!ad) return;
    HandoverDev* ho;
    {
        std::lock_guard<std::mutex> lk(ad->ho_mu);
        ho = ad->ho;
        ad->ho = nullptr;
    }
    if (!ho) return;
    {
        std::lock_guard<std::mutex> lk(ho->mu);
        for (AfrSwap* s : ho->live) {  // swapchains the application did not destroy
            release_swap(md, *s, ho, true);
            s->ho = nullptr;
        }
        ho->live.clear();
        const bool a_idle = wait_slots(md, *ho, std::min<uint64_t>(kDestroyWaitNs, md.wait_limit_ns)) != VK_TIMEOUT;
        if (!a_idle) WDB_LOG_WARN("AFR_HANDOVER destroy: a copy-in on A did not finish in time; the A command pools are leaked");
        for (Slot& sl : ho->slots) {
            if (!a_idle) sl.a_pool = VK_NULL_HANDLE, sl.a_fence = VK_NULL_HANDLE, sl.s_fence = VK_NULL_HANDLE;
            free_slot(md, sl, true);
            // The deferred path's entries: their A objects only when A is idle and no record can still use them (a present
            // thread abandoned inside an A call keeps its record's entry: leaked, P1 critique 8).
            for (RingEntry& e : sl.ring) free_ring_entry(md, e, a_idle && e.state != RingEntry::Queued && e.state != RingEntry::Claimed, true);
        }
        ho->slots.clear();
        for (VkSemaphore x : ho->graveyard) md.tab[0]->DestroySemaphore(md.dev[0], x, nullptr);
        ho->graveyard.clear();
        // A lost fence too: B is drained by now (idle or lost); for a B out of use the destroy is queued and device.cpp runs it
        // after this, or drops it with an abandoned B (invariant 22).
        b_release(md, md.tab[1]->DestroyFence, ho->b_fence, true);
    }
    delete ho;
}

HandoverResult handover(MDev& md, const QueueEntry& qe, VkQueue queue, const VkPresentInfoKHR* app, const VkPresentInfoKHR* a) {
    HandoverResult r;
    r.present = a;
    try {
        handover_impl(md, qe, queue, app, a, &r);
    }
    WDB_RETHROW_FORCED_UNWIND
    catch (const std::exception& ex) {
        log_caught("afr::handover", ex.what());
        fail(md, OffReason::Internal, true);
    } catch (...) {
        log_caught("afr::handover", "unknown exception");
        fail(md, OffReason::Internal, true);
    }
    return r;
}

void after_present(MDev& md, const HandoverResult& hr, const VkPresentInfoKHR* used, VkResult r) {
    Last& l = t_last;
    if (!(hr.handed_over || hr.stale) || l.pi != hr.present || !l.k) return;
    const uint32_t k = l.k;
    l.k = 0;
    l.pi = nullptr;
    // The HUD drew: its submit consumed the layer's semaphores, whatever the present did. These results leave the
    // present's waits enqueued (the spec); DEVICE_LOST: nothing runs again.
    if (used != hr.present || r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR || r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_ERROR_SURFACE_LOST_KHR ||
        r == VK_ERROR_FULL_SCREEN_EXCLUSIVE_MODE_LOST_EXT || r == VK_ERROR_DEVICE_LOST)
        return;
    guard_void("afr::after_present", [&] {
        HandoverDev* ho = l.s[0] ? l.s[0]->ho : nullptr;
        if (!ho) return;
        std::lock_guard<std::mutex> lk(ho->mu);
        // Any other error: the present may not have waited, the semaphores may stay signalled and may not be signalled
        // again. Retired (destroyed with the device) and replaced.
        for (uint32_t j = 0; j < k; ++j) {
            AfrSwap* s = l.s[j];
            if (!s || s->released || l.idx[j] >= s->sem.size()) continue;
            VkSemaphore fresh = VK_NULL_HANDLE;
            const VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, nullptr, 0};
            if (md.tab[0]->CreateSemaphore(md.dev[0], &si, nullptr, &fresh) != VK_SUCCESS) {
                fail(md, OffReason::Internal, false);
                return;
            }
            ho->graveyard.push_back(s->sem[l.idx[j]]);
            s->sem[l.idx[j]] = fresh;
        }
        WDB_LOG_INFO("AFR_HANDOVER semaphores_replaced present_result=%s", res_name(r));
    });
}

}  // namespace wdb::mirror::afr

namespace wdb::mirror::afr {

// Ruling 28 (sanitizer-findings.md finding 1). Caller holds the queue's aq; takes ho->mu (lock order aq -> HandoverDev::mu).
HandoverResult stale_present(MDev& md, const QueueEntry& qe, VkQueue queue, const VkPresentInfoKHR* app, const VkPresentInfoKHR* a, uint64_t frame,
                             const char* reason) {
    HandoverResult res;
    res.present = a;
    t_last.k = 0;
    t_last.pi = nullptr;
    AfrDev* ad = md.afr;
    if (!ad || ad->opt.exec != Exec::Owner || ad->opt.test_stale_off || !app || !a || !app->pSwapchains || !app->pImageIndices) return res;
    HandoverDev* ho = handover_dev(md);
    if (!ho) return res;
    guard_void("afr::stale_present", [&] {
        std::lock_guard<std::mutex> lk(ho->mu);
        Item it[kMaxHand];
        uint32_t k = 0;
        for (uint32_t i = 0; i < app->swapchainCount && k < kMaxHand; ++i) {
            AfrSwap* s = afr_swap(checked(app->pSwapchains[i]));
            const uint32_t idx = app->pImageIndices[i];
            const bool family_ok = !s || s->sharing != VK_SHARING_MODE_CONCURRENT ||
                                   std::find(s->families.begin(), s->families.end(), qe.family) != s->families.end();
            if (!s || !s->made || s->released || idx >= s->a_img.size() || idx >= s->sem.size() || !family_ok) continue;
            it[k++] = Item{s, idx};
        }
        const char* step = nullptr;
        VkResult r = VK_SUCCESS;
        Slot* sl = k ? slot_for(md, *ho, qe.family, &step, &r) : nullptr;
        const VkuDeviceDispatchTable& ta = *md.tab[0];
        if (sl && !sl->a_stale) {  // first use on this family: one more command buffer from the Slot's pool, and its fence
            VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, sl->a_pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
            VkCommandBuffer cb = VK_NULL_HANDLE;
            if ((r = ta.AllocateCommandBuffers(md.dev[0], &ai, &cb)) != VK_SUCCESS) step = "stale_command_buffer";
            else if ((r = md.data->set_loader_data(md.dev[0], cb)) != VK_SUCCESS) step = "loader_data";  // HUD H7
            if (!step && !sl->s_fence) {
                VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, VK_FENCE_CREATE_SIGNALED_BIT};
                if ((r = ta.CreateFence(md.dev[0], &fci, nullptr, &sl->s_fence)) != VK_SUCCESS) step = "stale_fence";
            }
            if (!step) sl->a_stale = cb;
            else if (cb) ta.FreeCommandBuffers(md.dev[0], sl->a_pool, 1, &cb);
        }
        // Its last use must be done (A-only, bounded): normally long since, it ran before the previous such present.
        if (sl && !step && !sl->s_idle) {
            if ((r = wait_a(md, 1, &sl->s_fence, md.wait_limit_ns)) != VK_SUCCESS) step = "stale_previous";
            else sl->s_idle = true;
        }
        VkSemaphore* sig = k ? thread_arena().alloc_array<VkSemaphore>(k) : nullptr;
        const uint32_t nw = a->waitSemaphoreCount;
        VkPipelineStageFlags* stages = thread_arena().alloc_array<VkPipelineStageFlags>(nw ? nw : 1);
        const VkPresentInfoKHR* p = sig ? present_copy(a, k, sig) : nullptr;
        if (sl && !step && (!sig || !stages || !p)) {
            step = "host_memory";
            r = VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        if (!k || !sl || step) {
            WDB_LOG_WARN("AFR_HANDOVER fail step=%s vk=%s frame=%llu (the image is presented as it is)", !k ? "stale_no_layer_image" : step ? step : "?",
                         res_name(r), u(frame));
            return;
        }
        for (uint32_t i = 0; i < (nw ? nw : 1); ++i) stages[i] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
        r = ta.BeginCommandBuffer(sl->a_stale, &bi);
        if (r == VK_SUCCESS) {
            for (uint32_t j = 0; j < k; ++j) {
                cmd_stale_barrier(ta, sl->a_stale, it[j].s->a_img[it[j].idx], it[j].s->layers, VK_IMAGE_LAYOUT_UNDEFINED);
                sig[j] = it[j].s->sem[it[j].idx];
            }
            r = ta.EndCommandBuffer(sl->a_stale);
        }
        if (r == VK_SUCCESS) r = ta.ResetFences(md.dev[0], 1, &sl->s_fence);
        if (r == VK_SUCCESS) {
            VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, nw, nw ? a->pWaitSemaphores : nullptr, stages, 1, &sl->a_stale, k, sig};
            r = ta.QueueSubmit(queue, 1, &si, sl->s_fence);
            if (r != VK_SUCCESS) sl->s_idle = true;  // reset, never submitted: nothing waits for it
            else sl->s_idle = false;
        }
        if (r != VK_SUCCESS) {
            // Nothing was consumed: the present still waits for the application's semaphores, as Stage 2a did.
            WDB_LOG_WARN("AFR_HANDOVER fail step=stale_submit vk=%s frame=%llu (the image is presented as it is)", res_name(r), u(frame));
            return;
        }
        res.present = p;
        res.stale = true;
        t_last.pi = p;
        t_last.k = k;
        for (uint32_t j = 0; j < k; ++j) {
            t_last.s[j] = it[j].s;
            t_last.idx[j] = it[j].idx;
        }
        stats().presents_stale.fetch_add(1, std::memory_order_relaxed);
        for (uint32_t j = 0; j < k; ++j)
            if (g_stale_lines.fetch_add(1, std::memory_order_relaxed) < kStaleLines)
                WDB_LOG_WARN("AFR_DROP frame=%llu sc=0x%llx idx=%u reason=%s shown=stale", u(frame), u(it[j].s->app), it[j].idx, reason);
    });
    return res;
}

}  // namespace wdb::mirror::afr
