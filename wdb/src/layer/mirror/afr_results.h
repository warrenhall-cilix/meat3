// AFR Stage 2b P4: results come from the device that did the work (ARCH D5). The layer side of the pure core
// (afr_results_logic.h, afr_results_ring.h): per-device state, the submit plan, the delivery points and the hand-written
// vkGetQueryPoolResults / vkResetQueryPool / vkGetEventStatus (afr_results.cpp). Design: docs/stage2b/P4-results.md, its
// critique, DECISIONS.md "The query conflict between P3 and P4"; how the layer calls the core:
// docs/stage2b/P4-results.integration.md; as built: docs/AFR.md "Stage 2b: results".
//
// Locks: ResDev::mu is a leaf. Order aq_mutex -> B queue mutex -> ResDev::mu. Under it only B GetFenceStatus, the B -> A copy
// (Invalidate on B, memcpy, Flush on A) and the core run; fences to return or park and B failures are handled after it is
// released (critique 11b, 11c).
#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>

#include <vulkan/vulkan.h>

#include "layer/mirror/afr_logic.h"
#include "layer/mirror/afr_results_ring.h"

namespace wdb::mirror {

struct MDev;
struct QueueEntry;
struct Wrapped;

namespace afr {

struct ResDev {
    std::mutex mu;  // leaf; order aq_mutex -> bq_mutex -> ResDev::mu
    ResCore core;
    bool late = false, ts_raw = false;
    uint64_t wait_limit_ns = 0;
    uint32_t dev = 0;  // D<n> in the log lines
    std::atomic<bool> lost_logged{false};        // AFR_RB_LOST: WARN the first time, DEBUG after
    std::atomic<bool> qlost_logged{false};       // AFR_QUERY_LOST: likewise
    std::atomic<uint32_t> both_logged{0};        // AFR_BOTH_REASON: bit per reason (process-wide lines, logged once each)
    ResDev(uint32_t recs, ResStats* st) : core(recs, kDefaultRingRanges, kDefaultMarks, st) {}
};

// Process-wide counters of the AFR_RESULTS line.
ResStats& res_stats();
// The device has results tracking (md.afr && md.afr->res).
bool results_on(const MDev& md);
ResDev* results_of(const MDev& md);

// afr.cpp device_created, after AFR_INIT: AFR_RESULTS_INIT and, when results tracking is on, the ResDev. `afr_on`: AFR is on
// at creation.
void results_device_created(MDev& md, bool afr_on);
// afr.cpp device_destroying (B drained): a final delivery when B is usable, then every record dropped and every fence handed
// back. Leaves the ResDev for the final AFR_RESULTS line.
void results_device_destroying(MDev& md);
void results_device_free(MDev& md);
// afr.cpp log_stats: the AFR_RESULTS line after AFR_STATS (only with results tracking).
void results_log_stats(const MDev& md, const char* why);

// ---- the submit plan (sync.cpp submit_impl) -----------------------------------------------------------------------------
// One per application submit on a device with results tracking. Made before the device loop, after B's queue mutex was taken
// when the route holds it (so plan order is B-queue order on the slot). `force[i]` (flattened command buffer index, batch
// order) is kCbBoth when a submit-time reason makes command buffer i run on both devices; null when none does.
struct ResPlan {
    bool active = false;   // a plan was made: results_commit / results_drop must follow (results_finish does it)
    bool closed = false;   // commit or drop done
    SubmitRes sr;
    const uint8_t* force = nullptr;
    uint32_t ncb = 0;
    // Per command buffer in submit order, for the dependency recon (dep::on_submit): dep::kP4Both when it is render work that runs
    // on both devices (what both_* count), with its afr::kWhy* forcing bits. Null when no plan was made or under Route::Mirror.
    const uint32_t* both = nullptr;
    uint64_t deps[16] = {};  // records of earlier submits A's GPU reads need first (pinned)
    uint32_t ndeps = 0;
    bool deps_all = false;   // more than fit: results_gpu_read_sync then copies every earlier record first, 16 at a time
    bool oom = false;        // no plan for want of arena memory: submit_impl fails the submit (VK_ERROR_OUT_OF_HOST_MEMORY)
};
// route / b_half as submit_impl decided them; `fence`: the application's fence wrapper (or null).
void results_plan(MDev& md, Route route, bool b_half, const QueueEntry& qe, VkQueue queue, int kind, uint32_t n, const void* subs, Wrapped* fence,
                  ResPlan* p);
// results_plan left p->oom: counted (res_oom) and logged once (AFR_RESULTS_OOM) before submit_impl fails the submit.
void results_note_oom(MDev& md);
// Before A's submit: B-only writes of earlier submits that A's GPU reads in this one are waited for (bounded) and copied.
void results_gpu_read_sync(MDev& md, ResPlan* p);
// In B's half, under B's queue mutex, right after B's vkQueueSubmit* returned r: the layer fence behind it and the commit (r >= 0),
// or the drop (r < 0).
void results_b_submitted(MDev& md, ResPlan* p, VkQueue qb, VkResult r);
// Every other way out of submit_impl: a_failed (the application's own submit failed: the record never existed for it) or the
// B half was not sent (counted as lost). No-op when closed or inactive.
void results_finish(MDev& md, ResPlan* p, bool a_failed);

// ---- delivery points --------------------------------------------------------------------------------------------------
// Each first checks the device's undelivered count (one acquire load) and does nothing when it is 0.
// vkWaitForFences / vkGetFenceStatus: fence `w` is done on A; `b` it is done on B too (it took part there).
void results_fence_done(MDev& md, const Wrapped* w, bool b, Trigger t);
// vkWaitSemaphores / vkGetSemaphoreCounterValue: timeline `w` reached `value` on A; `b` on B too.
void results_timeline_done(MDev& md, const Wrapped* w, uint64_t value, bool b);
// vkQueueWaitIdle(a_queue) with B's queue drained too.
void results_queue_idle(MDev& md, VkQueue a_queue, VkQueue b_queue);
// vkDeviceWaitIdle with B drained too.
void results_device_idle(MDev& md);
// Opportunistic (present, acquire, event SET): non-blocking fence probes and Provisional copies.
void results_poll(MDev& md, Trigger t);

// vkFreeMemory of a paired allocation (memory.cpp), before anything else: its recorded ranges are never copied.
void results_alloc_freed(MDev& md, const void* alloc);

// ---- I6 for later packages (P6 / P7): the device(s) that ran a query's last End (kOwn*), kOwnNone for an uncovered pool.
uint8_t query_owner(const Wrapped* pool, uint32_t q);

}  // namespace afr

// objects.cpp wrapped_ext_free of a VkQueryPool wrapper: its per-query owners (afr_on_create_query_pool).
void afr_query_pool_free(Wrapped* w);

// The layer's internal fence pool on B (sync.cpp; addendum 5: a fence handed out here is never pushed onto the consume list).
// take: unsignalled fence; give: signalled, reset and pooled; park: may never signal, destroyed once B is idle.
VkResult afr_take_internal_fence(MDev& md, VkFence* out);
void afr_give_internal_fence(MDev& md, VkFence f);
void afr_park_internal_fence(MDev& md, VkFence f);

}  // namespace wdb::mirror
