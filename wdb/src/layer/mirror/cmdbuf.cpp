// Mirror mode, command pools and command buffers. A command buffer is two real command buffers: the application's
// handle is A's, B's is kept in the CbState (keyed by A's handle in cb_map(), see cbmap.h). B's command buffers carry
// the loader dispatch stub (prepare_icd_dispatchable) because no loader hands them out.
//
// Stage 2b P3: next to each recording the layer may record an xfer variant per device (CbEntry::xcb, runtime.h xfer_cb),
// allocated lazily from the application's own pool. Everything below runs under the application's external
// synchronisation of the command buffer and of its pool (the spec requires both for every vkCmd*, begin, end and reset),
// which is what makes the lazy allocation legal and race-free.
#include "common/log.h"
#include "generated/enum_strings.h"
#include "generated/mirror_cmds.h"
#include "generated/mirror_unwrap.h"
#include "layer/mirror/afr_depsync.h"
#include "layer/mirror/dep.h"
#include "layer/mirror/cached_src_logic.h"
#include "layer/mirror/gpu_written_logic.h"
#include "layer/mirror/state.h"

namespace wdb::mirror {
namespace {

CmdPoolExt* pool_ext(Wrapped* pool) {
    if (!pool->ext) pool->ext = new (std::nothrow) CmdPoolExt{};  // a pool is externally synchronised: no race on first use
    return static_cast<CmdPoolExt*>(pool->ext);
}

void link_cb(CmdPoolExt* pe, CbEntry* e) {
    SpinGuard g(pe->mu);
    e->prev = nullptr;
    e->next = pe->head;
    if (pe->head) pe->head->prev = e;
    pe->head = e;
}
void unlink_cb(CmdPoolExt* pe, CbEntry* e) {
    SpinGuard g(pe->mu);
    if (e->prev) e->prev->next = e->next;
    else if (pe->head == e) pe->head = e->next;
    if (e->next) e->next->prev = e->prev;
    e->prev = e->next = nullptr;
}

void reset_cb_state(CbEntry* e) {
    e->b_active = false;
    e->suppress_depth = 0;
    for (uint32_t& s : e->suppress) s = 0;
    for (uint32_t& s : e->suppress_present) s = 0;
    e->afr = 0;
    e->afr_why = 0;
    e->bufw_pipe[0] = e->bufw_pipe[1] = 0;  // ruling 60
    if (e->afr_rec) e->afr_rec->clear();  // Stage 2b P4: capacity kept (no heap once warm)
    if (e->csrc) e->csrc->clear();        // Stage 2b P10: likewise
    if (e->shw) e->shw->clear();          // review F3: likewise
    for (uint32_t i = 0; i < 2; ++i) {    // review F3: no pipeline, no set bound
        e->shw_pipe[i] = nullptr;
        e->shw_setmask[i] = 0;
        e->shw_dirty[i] = 0;
    }
    // The variants' handles are kept: the driver resets them with the application's (pool reset, the implicit reset at the
    // next begin) or hw_vkResetCommandBuffer resets them. A recording command buffer only reaches here through a reset, which
    // returns ours to the initial state too, so nothing is open.
    e->xrec = 0;
    e->rdepth = 0;
    e->xs[0] = e->xs[1] = afr::kXOff;
    e->xdrop = 0;
    e->xcmds[0] = e->xcmds[1] = 0;
    e->xopen = 0;
    e->continue_ = false;
}

uint32_t dev_index(const MDev* md) { return md && md->data ? md->data->index : 0; }

// AFR_XFER_FAIL (WARN, at most kXferFailLogCap per process): device d's variant of this recording is unusable from now on.
void xfer_fail(CbEntry* e, uint32_t d, const char* step, VkResult r) {
    e->xs[d] = afr::kXBad;
    afr::Stats& as = afr::stats();
    if (as.xfer_fail_logged.fetch_add(1, std::memory_order_relaxed) < afr::kXferFailLogCap)
        WDB_LOG_WARN("AFR_XFER_FAIL dev=D%u side=%s step=%s result=%s cb=0x%llx", dev_index(static_cast<const MDev*>(e->dev)), d ? "b" : "a", step,
                     gen::enum_name_VkResult(static_cast<int64_t>(r)), static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(e->cb[0])));
}

// Frees the variants of `n` entries of one pool (vkFreeCommandBuffers, and begin when the variant is not wanted). A's go now;
// B's only while B is in use (invariant 22), else they stay allocated and go with B's pool. Either way the handles leave the
// entries and xfer_live counts them out here, once (critique 7).
void free_xfer(MDev* md, Wrapped* pool, CbEntry* const* ents, uint32_t n) {
    uint32_t na = 0, nb = 0;
    for (uint32_t i = 0; i < n; ++i) {
        na += ents[i]->xcb[0] != VK_NULL_HANDLE;
        nb += ents[i]->xcb[1] != VK_NULL_HANDLE;
    }
    if (na + nb == 0) return;
    ArenaScope arena;
    VkCommandBuffer* xa = thread_arena().alloc_array<VkCommandBuffer>(na ? na : 1);
    VkCommandBuffer* xb = thread_arena().alloc_array<VkCommandBuffer>(nb ? nb : 1);
    if (!xa || !xb) return;  // out of arena memory: keep the handles (they go with the pool), the count stays right
    na = nb = 0;
    for (uint32_t i = 0; i < n; ++i) {
        if (ents[i]->xcb[0]) xa[na++] = ents[i]->xcb[0];
        if (ents[i]->xcb[1]) xb[nb++] = ents[i]->xcb[1];
        ents[i]->xcb[0] = ents[i]->xcb[1] = VK_NULL_HANDLE;
        ents[i]->xopen = 0;
    }
    if (na) md->tab[0]->FreeCommandBuffers(md->dev[0], handle_from<VkCommandPool>(pool->real[0]), na, xa);
    if (nb && (pool->mask & kMaskB) && md->b_usable()) {
        const BSanctioned bs;  // gated: in flight
        dtab(md, 1)->FreeCommandBuffers(md->dev[1], handle_from<VkCommandPool>(pool->real[1]), nb, xb);
    }
    afr::stats().xfer_live.fetch_sub(static_cast<int64_t>(na + nb), std::memory_order_relaxed);
}

// Removes every command buffer of a pool from the map and frees the entries (the epoch moves once, before any free).
void drop_pool_cbs(CmdPoolExt* pe) {
    if (!pe) return;
    CbEntry* list;
    {
        SpinGuard g(pe->mu);
        list = pe->head;
        pe->head = nullptr;
    }
    for (CbEntry* e = list; e; e = e->next) cb_map().erase(reinterpret_cast<uintptr_t>(e->cb[0]), /*bump=*/false);
    cb_map().bump_epoch();
    int64_t xlive = 0;  // the xfer variants die with the pool (the driver frees them; B's pool destroy is deferred after a degrade)
    for (CbEntry* e = list; e;) {
        CbEntry* nx = e->next;
        xlive += (e->xcb[0] != VK_NULL_HANDLE) + (e->xcb[1] != VK_NULL_HANDLE);
        dep::log_free(e);  // the recon's access log goes with the command buffer
        delete e->afr_rec;  // Stage 2b P4
        delete e->csrc;     // Stage 2b P10
        delete e->shw;      // review F3
        cb_slab().release(e);
        e = nx;
    }
    if (xlive) afr::stats().xfer_live.fetch_sub(xlive, std::memory_order_relaxed);
}

// vkEndCommandBuffer of a recording with xrec: ends the open variants and counts what the recording produced.
void end_xfer(MDev* md, CbEntry* e) {
    afr::Stats& as = afr::stats();
    for (uint32_t d = 0; d < 2; ++d) {
        const uint8_t bit = static_cast<uint8_t>(1u << d);
        if (e->xopen & bit) {
            e->xopen = static_cast<uint8_t>(e->xopen & ~bit);
            if (d == 1 && !md->b_usable()) {
                e->xs[1] = afr::kXBad;  // invariant 22: no B call; it stays recording and goes with B's pool
            } else {
                const BSanctioned bs(d == 1);  // B: gated just above
                const VkResult r = (d ? dtab(md, 1) : md->tab[0])->EndCommandBuffer(e->xcb[d]);
                e->xs[d] = afr::xstate_at_end(e->xs[d], r >= 0, (e->xdrop & bit) != 0);
                if (r < 0) xfer_fail(e, d, "end", r);
            }
        } else if (e->xs[d] == afr::kXRec) {
            e->xs[d] = afr::kXBad;  // cannot happen: recording without an open command buffer
        }
        as.xfer_cbs.fetch_add(e->xs[d] == afr::kXReady, std::memory_order_relaxed);
        as.xfer_partial.fetch_add(e->xs[d] == afr::kXPartial, std::memory_order_relaxed);
        as.xfer_empty.fetch_add(e->xs[d] == afr::kXIdle, std::memory_order_relaxed);
        as.xfer_bad.fetch_add(e->xs[d] == afr::kXBad, std::memory_order_relaxed);
        as.xfer_cmds.fetch_add(e->xcmds[d], std::memory_order_relaxed);
    }
    WDB_LOG_DEBUG("AFR_XFER_CB cb=0x%llx level=%s a=%s:%u b=%s:%u afr=0x%x", static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(e->cb[0])),
                  e->level == VK_COMMAND_BUFFER_LEVEL_SECONDARY ? "s" : "p", afr::xstate_name(e->xs[0]), e->xcmds[0], afr::xstate_name(e->xs[1]),
                  e->xcmds[1], static_cast<unsigned>(e->afr));
}

}  // namespace

VkCommandBuffer xfer_cb(CbState* st, uint32_t d) {
    auto* e = static_cast<CbEntry*>(st);
    switch (e->xs[d]) {
        case afr::kXRec: ++e->xcmds[d]; return e->xcb[d];
        case afr::kXIdle: break;
        case afr::kXBad: return VK_NULL_HANDLE;
        default:  // off / ready / partial while xrec is set: a state bug. Never leave a command out of a variant that is still selected
            xfer_fail(e, d, "state", VK_ERROR_UNKNOWN);
            return VK_NULL_HANDLE;
    }
    MDev* md = const_cast<MDev*>(static_cast<const MDev*>(e->dev));
    if (d == 1 && (!e->b_active || !md->b_usable())) {  // the generated gate already passed: belt and braces (invariant 22)
        e->xs[1] = afr::kXBad;
        return VK_NULL_HANDLE;
    }
    const BSanctioned bs(d == 1);  // B: gated just above (and the generated code's own scope is open)
    if (!e->xcb[d]) {
        if (d == 1 && !(e->pool->mask & kMaskB)) {
            xfer_fail(e, d, "alloc", VK_ERROR_UNKNOWN);
            return VK_NULL_HANDLE;
        }
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, handle_from<VkCommandPool>(e->pool->real[d]), e->level, 1};
        VkCommandBuffer x = VK_NULL_HANDLE;
        VkResult r = (d ? dtab(md, 1) : md->tab[0])->AllocateCommandBuffers(md->dev[d], &ai, &x);
        if (r < 0 || !x) {
            xfer_fail(e, d, "alloc", r < 0 ? r : VK_ERROR_UNKNOWN);
            return VK_NULL_HANDLE;
        }
        if (d == 0) {  // made below the loader: the loader's dispatch pointer before any call on it (as the HUD, H7)
            r = md->data && md->data->set_loader_data ? md->data->set_loader_data(md->dev[0], x) : VK_ERROR_INITIALIZATION_FAILED;
            if (r < 0) {
                md->tab[0]->FreeCommandBuffers(md->dev[0], ai.commandPool, 1, &x);
                xfer_fail(e, d, "loader_data", r);
                return VK_NULL_HANDLE;
            }
        } else {
            prepare_icd_dispatchable(x);  // B is an ICD loaded directly (icd.h)
        }
        e->xcb[d] = x;
        afr::stats().xfer_live.fetch_add(1, std::memory_order_relaxed);
    }
    VkCommandBufferInheritanceInfo inh{VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO, nullptr, VK_NULL_HANDLE, 0, VK_NULL_HANDLE, VK_FALSE, 0, 0};
    inh.occlusionQueryEnable = e->x_occl;
    inh.queryFlags = e->x_qflags;
    inh.pipelineStatistics = e->x_pstats;
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, e->xflags, nullptr};
    if (e->level == VK_COMMAND_BUFFER_LEVEL_SECONDARY) bi.pInheritanceInfo = &inh;
    const VkResult r = (d ? dtab(md, 1) : md->tab[0])->BeginCommandBuffer(e->xcb[d], &bi);
    if (r < 0) {
        xfer_fail(e, d, "begin", r);
        return VK_NULL_HANDLE;
    }
    e->xopen = static_cast<uint8_t>(e->xopen | (1u << d));
    e->xs[d] = afr::kXRec;
    ++e->xcmds[d];
    return e->xcb[d];
}

void xfer_exec_secondaries(CbState* st, uint32_t d, const VkCommandBuffer* app_cbs, uint32_t n) {
    auto* e = static_cast<CbEntry*>(st);
    if (e->xs[d] == afr::kXBad || !app_cbs || n == 0) return;
    VkCommandBuffer* arr = thread_arena().alloc_array<VkCommandBuffer>(n);
    if (!arr) {
        xfer_fail(e, d, "secondary", VK_ERROR_OUT_OF_HOST_MEMORY);
        return;
    }
    uint32_t k = 0;
    for (uint32_t i = 0; i < n; ++i) {
        const auto* s = static_cast<const CbEntry*>(cb_state(app_cbs[i]));
        const uint8_t xs = s ? s->xs[d] : afr::kXBad;
        if (xs == afr::kXReady || xs == afr::kXPartial) {
            arr[k++] = s->xcb[d];
            if (xs == afr::kXPartial) xfer_drop(e, d);  // the secondary lost a command on d: so does the primary
        } else if (xs == afr::kXIdle || (xs == afr::kXOff && s->continue_)) {
            continue;  // nothing to replay (a continue secondary cannot be executed outside a scope anyway)
        } else {
            // unknown, still recording, bad, or recorded while the variant was not wanted: the primary's variant is incomplete
            xfer_fail(e, d, "secondary", VK_ERROR_UNKNOWN);
            return;
        }
    }
    if (k == 0) return;  // do not begin the primary's variant for nothing
    VkCommandBuffer x = xfer_cb(st, d);
    if (!x) return;
    MDev* md = const_cast<MDev*>(static_cast<const MDev*>(e->dev));
    const BSanctioned bs(d == 1);  // B: xfer_cb passed the gate
    if (auto fn = (d ? dtab(md, 1) : md->tab[0])->CmdExecuteCommands) fn(x, k, arr);
}

void wrapped_pool_free(Wrapped* w) {
    auto* pe = static_cast<CmdPoolExt*>(w->ext);
    drop_pool_cbs(pe);
    delete pe;
    w->ext = nullptr;
}

// Chaos exec (post_create vkCreateCommandPool): the pool's A family, which the generated barrier rewrite needs. Only under a mismatched
// pair (nothing is allocated otherwise).
void on_create_command_pool(VkDevice device, const VkCommandPoolCreateInfo* ci, const VkAllocationCallbacks*, VkCommandPool* pool) {
    guard_void("on_create_command_pool", [&] {
        MDev* md = md_of_device(device);
        Wrapped* w = pool ? checked(*pool) : nullptr;
        if (!md || !md->hetero || !w || !ci) return;
        if (CmdPoolExt* pe = pool_ext(w)) pe->family_a = ci->queueFamilyIndex;
    });
}

VKAPI_ATTR VkResult VKAPI_CALL hw_vkAllocateCommandBuffers(VkDevice device, const VkCommandBufferAllocateInfo* ai, VkCommandBuffer* out) {
    return guard_ret<VkResult>("vkAllocateCommandBuffers", VK_ERROR_OUT_OF_HOST_MEMORY, [&]() -> VkResult {
        MDev* md = md_of_device(device);
        if (!md || !ai || !out) return VK_ERROR_UNKNOWN;
        Wrapped* pool = checked(ai->commandPool);
        if (!pool) {
            log_bad_magic("vkAllocateCommandBuffers");
            count_drop(kCmd_vkAllocateCommandBuffers, DropReason::BadMagic);
            return VK_ERROR_UNKNOWN;
        }
        const uint32_t n = ai->commandBufferCount;
        ArenaScope arena;
        VkCommandBufferAllocateInfo a = *ai;
        a.commandPool = handle_from<VkCommandPool>(pool->real[0]);
        VkResult ra = md->tab[0]->AllocateCommandBuffers(md->dev[0], &a, out);
        if (ra != VK_SUCCESS) return ra;

        VkCommandBuffer* bcb = nullptr;
        const bool with_b = md->b_usable() && (pool->mask & kMaskB);
        if (with_b) {
            bcb = thread_arena().alloc_array<VkCommandBuffer>(n ? n : 1);
            VkResult rb = bcb ? VK_SUCCESS : VK_ERROR_OUT_OF_HOST_MEMORY;
            if (bcb) {
                const BSanctioned bs;  // gated above (with_b): in flight
                VkCommandBufferAllocateInfo b = *ai;
                b.commandPool = handle_from<VkCommandPool>(pool->real[1]);
                rb = dtab(md, 1)->AllocateCommandBuffers(md->dev[1], &b, bcb);
            }
            if (rb != VK_SUCCESS && md->report.caps.hetero) {
                // chaos exec (3.8.1 item 7, VII5): B degrades, A's command buffers stay (B's side null)
                (void)b_failed(*md, "vkAllocateCommandBuffers", rb, ra, "chaos_b_error");
                bcb = nullptr;
            } else if (rb != VK_SUCCESS) {  // undo A: partial success is not allowed (invariant 7)
                md->tab[0]->FreeCommandBuffers(md->dev[0], a.commandPool, n, out);
                for (uint32_t i = 0; i < n; ++i) out[i] = VK_NULL_HANDLE;
                return rb;
            }
            for (uint32_t i = 0; bcb && i < n; ++i) prepare_icd_dispatchable(bcb[i]);
        }

        CmdPoolExt* pe = pool_ext(pool);
        bool oom = pe == nullptr;
        uint32_t made = 0;
        for (; !oom && made < n; ++made) {
            CbEntry* e = cb_slab().alloc();
            if (!e) {
                oom = true;
                break;
            }
            e->dev = md;
            e->family_a = pe->family_a;  // chaos exec: the barrier rewrite's release / acquire half (3.6.4)
            e->cb[0] = out[made];
            e->cb[1] = bcb ? bcb[made] : VK_NULL_HANDLE;
            e->pool = pool;
            e->level = ai->level;
            link_cb(pe, e);
            cb_map().insert(reinterpret_cast<uintptr_t>(out[made]), e);
        }
        if (oom) {
            for (uint32_t i = 0; i < made; ++i) {
                CbEntry* e = cb_map().erase(reinterpret_cast<uintptr_t>(out[i]));
                if (e) {
                    unlink_cb(pe, e);
                    cb_slab().release(e);
                }
            }
            const BSanctioned rollback;
            if (bcb) dtab(md, 1)->FreeCommandBuffers(md->dev[1], handle_from<VkCommandPool>(pool->real[1]), n, bcb);
            md->tab[0]->FreeCommandBuffers(md->dev[0], a.commandPool, n, out);
            for (uint32_t i = 0; i < n; ++i) out[i] = VK_NULL_HANDLE;
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        return VK_SUCCESS;
    });
}

VKAPI_ATTR void VKAPI_CALL hw_vkFreeCommandBuffers(VkDevice device, VkCommandPool commandPool, uint32_t n, const VkCommandBuffer* cbs) {
    guard_void("vkFreeCommandBuffers", [&] {
        MDev* md = md_of_device(device);
        Wrapped* pool = checked(commandPool);
        if (!md || !pool || !cbs) return;
        ArenaScope arena;
        VkCommandBuffer* bcb = thread_arena().alloc_array<VkCommandBuffer>(n ? n : 1);
        uint32_t nb = 0;
        CbEntry** ents = thread_arena().alloc_array<CbEntry*>(n ? n : 1);
        if (!bcb || !ents) return;
        uint32_t ne = 0;
        for (uint32_t i = 0; i < n; ++i) {
            if (!cbs[i]) continue;
            CbEntry* e = cb_map().erase(reinterpret_cast<uintptr_t>(cbs[i]), /*bump=*/false);
            if (!e) continue;
            if (e->cb[1]) bcb[nb++] = e->cb[1];
            ents[ne++] = e;
        }
        if (ne) cb_map().bump_epoch();  // before the entries are freed
        // Invariant 22: once B is out of use its command buffers stay allocated (B may still be running them); they go with B's pool.
        if (nb && (pool->mask & kMaskB) && md->b_usable()) {
            const BSanctioned bs;  // gated: in flight
            dtab(md, 1)->FreeCommandBuffers(md->dev[1], handle_from<VkCommandPool>(pool->real[1]), nb, bcb);
        }
        md->tab[0]->FreeCommandBuffers(md->dev[0], handle_from<VkCommandPool>(pool->real[0]), n, cbs);
        free_xfer(md, pool, ents, ne);  // Stage 2b P3: the variants go with the application's command buffers
        auto* pe = static_cast<CmdPoolExt*>(pool->ext);
        for (uint32_t i = 0; i < ne; ++i) {
            if (pe) unlink_cb(pe, ents[i]);
            dep::log_free(ents[i]);
            delete ents[i]->afr_rec;  // Stage 2b P4
            delete ents[i]->csrc;     // Stage 2b P10
            delete ents[i]->shw;      // review F3
            cb_slab().release(ents[i]);
        }
    });
}

VKAPI_ATTR VkResult VKAPI_CALL hw_vkResetCommandPool(VkDevice device, VkCommandPool commandPool, VkCommandPoolResetFlags flags) {
    return guard_ret<VkResult>("vkResetCommandPool", VK_ERROR_OUT_OF_HOST_MEMORY, [&]() -> VkResult {
        MDev* md = md_of_device(device);
        Wrapped* pool = checked(commandPool);
        if (!md || !pool) return VK_ERROR_UNKNOWN;
        VkResult rb = VK_SUCCESS;
        if ((pool->mask & kMaskB) && md->b_usable()) {  // invariant 22
            const BSanctioned bs;
            rb = dtab(md, 1)->ResetCommandPool(md->dev[1], handle_from<VkCommandPool>(pool->real[1]), flags);
            if (rb < 0 && md->report.caps.hetero) rb = b_failed(*md, "vkResetCommandPool", rb, VK_SUCCESS, "chaos_b_error");  // VII7
        }
        VkResult ra = md->tab[0]->ResetCommandPool(md->dev[0], handle_from<VkCommandPool>(pool->real[0]), flags);
        if (auto* pe = static_cast<CmdPoolExt*>(pool->ext)) {
            SpinGuard g(pe->mu);
            for (CbEntry* e = pe->head; e; e = e->next) reset_cb_state(e);  // every command buffer of the pool is initial again
        }
        return worse(ra, rb);
    });
}

VKAPI_ATTR void VKAPI_CALL hw_vkDestroyCommandPool(VkDevice device, VkCommandPool commandPool, const VkAllocationCallbacks* alloc) {
    guard_void("vkDestroyCommandPool", [&] {
        if (!commandPool) return;
        MDev* md = md_of_device(device);
        Wrapped* pool = checked(commandPool);
        if (!pool) {
            log_bad_magic("vkDestroyCommandPool");
            return;
        }
        if (!md) return;
        drop_pool_cbs(static_cast<CmdPoolExt*>(pool->ext));  // the pool's command buffers are freed with it
        if (pool->mask & kMaskB) {
            const VkCommandPool bp = handle_from<VkCommandPool>(pool->real[1]);
            if (!b_defer(*md, deferred_destroy(md->tab[1]->DestroyCommandPool, bp, alloc))) md->tab[1]->DestroyCommandPool(md->dev[1], bp, alloc);  // invariant 22
        }
        md->tab[0]->DestroyCommandPool(md->dev[0], handle_from<VkCommandPool>(pool->real[0]), alloc);
        release_wrapped(pool);
    });
}

VKAPI_ATTR VkResult VKAPI_CALL hw_vkBeginCommandBuffer(VkCommandBuffer cb, const VkCommandBufferBeginInfo* info) {
    return guard_ret<VkResult>("vkBeginCommandBuffer", VK_ERROR_OUT_OF_HOST_MEMORY, [&]() -> VkResult {
        CbEntry* e = cb_map().find(reinterpret_cast<uintptr_t>(cb));
        if (!e || !info) {
            count_drop(kCmd_vkBeginCommandBuffer, DropReason::NoState);
            return VK_ERROR_UNKNOWN;
        }
        MDev* md = const_cast<MDev*>(static_cast<const MDev*>(e->dev));
        reset_cb_state(e);  // beginning an executable / recording buffer implicitly resets it
        note_arena();
        ArenaScope arena;

        // The inheritance info is only read for secondary command buffers; for a primary one the pointer is ignored
        // by the spec and must not be dereferenced.
        const bool secondary = e->level == VK_COMMAND_BUFFER_LEVEL_SECONDARY;
        VkCommandBufferBeginInfo infos[2] = {*info, *info};
        VkCommandBufferInheritanceInfo inh[2] = {};
        bool missing_b = false;
        for (uint32_t d = 0; d < 2; ++d) {
            if (!secondary || !info->pInheritanceInfo) continue;
            UnwrapCtx c("vkBeginCommandBuffer", kCmd_vkBeginCommandBuffer);
            c.render_pass_continue = (info->flags & VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT) != 0;
            inh[d] = *info->pInheritanceInfo;
            fix_VkCommandBufferInheritanceInfo(&inh[d], d, c);
            if (!c.ok()) {
                count_drop(kCmd_vkBeginCommandBuffer, c.err_reason);
                return c.err;
            }
            if (d == 1 && c.missing) missing_b = true;
            infos[d].pInheritanceInfo = &inh[d];
        }
        VkResult ra = md->tab[0]->BeginCommandBuffer(cb, &infos[0]);
        if (ra < 0) return ra;
        if (md->b_usable() && e->cb[1]) {
            if (missing_b) {
                count_drop(kCmd_vkBeginCommandBuffer, DropReason::MissingOnB);  // an object it inherits is not on B
                afr_note(e, afr::kCbBIncomplete);
            } else {
                const BSanctioned bs;  // gated: in flight
                VkResult rb = dtab(md, 1)->BeginCommandBuffer(e->cb[1], &infos[1]);
                if (rb < 0 && md->report.caps.hetero) {
                    (void)b_failed(*md, "vkBeginCommandBuffer", rb, ra, "chaos_b_error");  // chaos exec (VII6): A's recording goes on
                    afr_note(e, afr::kCbBIncomplete);
                } else if (rb < 0) {
                    return rb;  // not a device failure: a command buffer cannot be begun (out of memory)
                } else {
                    e->b_active = true;
                }
            }
        }
        // Stage 2b P3: whether this recording records the xfer variant. A render-pass-continue secondary has none (it runs
        // inside a render scope, which the variant never contains) and starts inside a render scope (rdepth, every mode).
        // Nothing is allocated or begun here: the first xfer-class command does it (xfer_cb).
        const bool cont = secondary && (info->flags & VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT) != 0;
        const bool want = !cont && afr::xfer_record_now(*md);
        e->continue_ = cont;
        e->rdepth = cont ? 1 : 0;
        e->xrec = want;
        e->xs[0] = afr::xstate_at_begin(want, true);
        e->xs[1] = afr::xstate_at_begin(want, e->b_active && e->cb[1]);  // B not begun (inheritance missing, B out of use): bad
        e->xflags = info->flags & ~static_cast<VkCommandBufferUsageFlags>(VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT);
        const VkCommandBufferInheritanceInfo* ii = secondary ? info->pInheritanceInfo : nullptr;
        e->x_occl = ii ? ii->occlusionQueryEnable : VK_FALSE;
        e->x_qflags = ii ? ii->queryFlags : 0;
        e->x_pstats = ii ? ii->pipelineStatistics : 0;
        if (!want && (e->xcb[0] || e->xcb[1])) {  // left from a recording made while AFR was on: reclaim it
            CbEntry* one = e;
            free_xfer(md, e->pool, &one, 1);
        }
        dep::log_begin(*md, e, secondary, cont);  // Stage 2b P5: the recon's access log (nothing without WDB_AFR_REPORT)
        afr::dsync::begin(*md, e);                // Stage 2b P6: layout notes (nothing without WDB_AFR_PROFILE)
        return ra;
    });
}

VKAPI_ATTR VkResult VKAPI_CALL hw_vkEndCommandBuffer(VkCommandBuffer cb) {
    return guard_ret<VkResult>("vkEndCommandBuffer", VK_ERROR_OUT_OF_HOST_MEMORY, [&]() -> VkResult {
        CbEntry* e = cb_map().find(reinterpret_cast<uintptr_t>(cb));
        if (!e) {
            count_drop(kCmd_vkEndCommandBuffer, DropReason::NoState);
            drops_fold_thread();
            return VK_ERROR_UNKNOWN;
        }
        MDev* md = const_cast<MDev*>(static_cast<const MDev*>(e->dev));
        note_arena();
        VkResult ra = md->tab[0]->EndCommandBuffer(cb);
        VkResult rb = VK_SUCCESS;
        if (e->b_active && e->cb[1] && !md->b_usable()) {  // invariant 22: B out of use, it is never submitted there
            e->b_active = false;
            afr_note(e, afr::kCbBIncomplete);
        }
        if (e->b_active && e->cb[1]) {
            const BSanctioned bs;  // gated: in flight
            rb = dtab(md, 1)->EndCommandBuffer(e->cb[1]);
            if (rb < 0) {  // the B recording is broken: it will not be submitted
                e->b_active = false;
                afr_note(e, afr::kCbBIncomplete);
                if (md->report.caps.hetero) rb = b_failed(*md, "vkEndCommandBuffer", rb, VK_SUCCESS, "chaos_b_error");  // VII7
            }
        }
        if (e->xrec) end_xfer(md, e);
        dep::log_end(e);
        drops_fold_thread();  // ruling 30: this thread's drop counts reach the totals once per recording, not per command
        return worse(ra, rb);  // the variants never change the application's result: cb_variant routes around a bad one
    });
}

VKAPI_ATTR VkResult VKAPI_CALL hw_vkResetCommandBuffer(VkCommandBuffer cb, VkCommandBufferResetFlags flags) {
    return guard_ret<VkResult>("vkResetCommandBuffer", VK_ERROR_OUT_OF_HOST_MEMORY, [&]() -> VkResult {
        CbEntry* e = cb_map().find(reinterpret_cast<uintptr_t>(cb));
        if (!e) {
            count_drop(kCmd_vkResetCommandBuffer, DropReason::NoState);
            return VK_ERROR_UNKNOWN;
        }
        MDev* md = const_cast<MDev*>(static_cast<const MDev*>(e->dev));
        VkResult rb = VK_SUCCESS;
        if (e->cb[1] && md->b_usable()) {  // invariant 22
            const BSanctioned bs;
            rb = dtab(md, 1)->ResetCommandBuffer(e->cb[1], flags);
            if (rb < 0 && md->report.caps.hetero) rb = b_failed(*md, "vkResetCommandBuffer", rb, VK_SUCCESS, "chaos_b_error");  // VII7
        }
        VkResult ra = md->tab[0]->ResetCommandBuffer(cb, flags);
        // Stage 2b P3: the variants are reset with it (legal because the application's reset is: same pool, never pending
        // while the application's is not). A failure only means the next lazy begin resets it implicitly: logged, not returned.
        if (e->xcb[0]) {
            const VkResult rx = md->tab[0]->ResetCommandBuffer(e->xcb[0], flags);
            if (rx < 0) WDB_LOG_DEBUG("AFR_XFER reset side=a result=%s", gen::enum_name_VkResult(static_cast<int64_t>(rx)));
        }
        if (e->xcb[1] && md->b_usable()) {  // invariant 22
            const BSanctioned bs;
            const VkResult rx = dtab(md, 1)->ResetCommandBuffer(e->xcb[1], flags);
            if (rx < 0) WDB_LOG_DEBUG("AFR_XFER reset side=b result=%s", gen::enum_name_VkResult(static_cast<int64_t>(rx)));
        }
        reset_cb_state(e);
        return worse(ra, rb);
    });
}

}  // namespace wdb::mirror
