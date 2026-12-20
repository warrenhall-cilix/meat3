// AFR Stage 2b: the deferred present (docs/stage2b/P1-present-thread.md, ARCH D2). The application's vkQueuePresentKHR of a
// frame B rendered (and of any frame queued behind one) returns once the application's semaphores are consumed on both
// devices; the layer's present thread `wdb-present` then waits for B, copies the frame into A's image and makes the real
// present, in the application's order. The queue protocol is afr_present_queue.h, the pure decisions afr_present_logic.h,
// the layer's objects afr_present.cpp.
//
// Threads: application threads plan, enqueue (forward submit on A under the queue's mutex, copy-out on B under B's queue
// mutex), drain and acquire; the present thread processes records. Lock order (P1 section 4):
//   aq(Q) -> sc_mu(s) [address order] -> HandoverDev::mu -> bq(qB) -> stall / internal fences / idle probe
//   the record queue's mutex and PresentThread::wd_mu are leaves (no Vulkan call, no GPU wait, no other lock under them).
// aq can be held across a bounded B wait by the Stage 2a depth-0 block only; the present thread takes aq in 50 ms slices
// and runs the B-submit watchdog between them, so a thread blocked inside B's driver cannot stop the watchdog (critique 2).
#include <pthread.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>

#include "common/log.h"
#include "common/sigblock.h"
#include "generated/enum_strings.h"
#include "layer/hud/hud.h"
#include "layer/mirror/btrace.h"
#include "layer/mirror/afr_present_internal.h"
#include "layer/mirror/afr_results.h"
#include "layer/mirror/afr_screen_rt.h"
#include "layer/mirror/afr_truedone_rt.h"

namespace wdb::mirror::afr {

namespace {

constexpr uint64_t kMs = 1000ull * 1000;
constexpr uint64_t kWakeNs = 100 * kMs;    // the present thread wakes at least this often (watchdog)
constexpr uint64_t kSliceNs = 50 * kMs;    // application-side waits for the present thread
constexpr size_t kStackBytes = 256 * 1024;
constexpr uint32_t kDropLines = 8;         // AFR_DROP lines logged, then only counted
constexpr uint64_t kPollNs = kMs;          // P8: queued records' fences are polled about this often (DECISIONS 25)

unsigned long long u(uint64_t v) { return static_cast<unsigned long long>(v); }
const char* res_name(VkResult r) {
    const char* s = gen::enum_name_VkResult(static_cast<int64_t>(r));
    return s ? s : "?";
}
uint32_t dev_index(const MDev& md) { return md.data ? md.data->index : 0; }
hud::Ctx hud_ctx(MDev& md) { return hud::Ctx{md.data, md.tab[0], md.dev[0], md.phys_a}; }
void max_store(std::atomic<uint64_t>& a, uint64_t v) {
    uint64_t m = a.load(std::memory_order_relaxed);
    while (v > m && !a.compare_exchange_weak(m, v, std::memory_order_relaxed)) {
    }
}
PresentThread* thread_of(const MDev& md) { return md.afr ? md.afr->pt.load(std::memory_order_acquire) : nullptr; }

std::atomic<uint32_t> g_drop_lines{0};

void set_head(PresentThread& pt, PresentThread::Head h) {
    pt.head.store(static_cast<uint8_t>(h), std::memory_order_relaxed);
    pt.head_since_ns.store(mono_ns(), std::memory_order_relaxed);
}
PresentThread::Head head_of(const PresentThread& pt) { return static_cast<PresentThread::Head>(pt.head.load(std::memory_order_relaxed)); }

// The test hook WDB_TEST_AFR_PRESENT_RESULT: the result of `frame`'s real present when it succeeded.
VkResult result_hook(const AfrDev& ad, uint64_t frame, VkResult r) {
    if (r != VK_SUCCESS) return r;
    for (uint32_t i = 0; i < ad.opt.n_test_result; ++i)
        if (ad.opt.test_result[i].frame == frame) return ad.opt.test_result[i].r;
    return r;
}

// ---- TEST ONLY: WDB_TEST_AFR_BREAK (Options::test_break; docs/SANITIZE.md section 4.2) --------------------------------------
// The validation benches' end-to-end negative controls: each value makes exactly one real ordering fault, once per process,
// and the bench requires its checker to reject it. Nothing here runs unless the knob asks (it is off by default).
constexpr uint64_t kBreakFrame = 10;  // late enough that every swapchain image has been presented once (its layout is known)
bool test_break_take(const AfrDev& ad, Options::Break b) {
    static std::atomic<bool> taken{false};
    return ad.opt.test_break == b && !taken.exchange(true, std::memory_order_acq_rel);
}
// After `rec`'s real present on `q` (the caller holds the queue's mutex and the swapchains'):
//   write_after_present      one more layout transition (UNDEFINED -> PRESENT_SRC) on the image just presented, in a submit
//                            that waits for nothing, so it writes the image while the presentation engine owns it;
//   present_no_acquire_wait  the layer acquires an image itself with its own semaphore and presents it at once without any
//                            wait: the acquire's semaphore is never waited (it is destroyed after the present).
void test_break_after_present(MDev& md, const AfrDev& ad, PresentRecord& rec, RingEntry& e, VkQueue q, VkCommandBuffer cb, VkResult presented) {
    if (ad.opt.test_break == Options::Break::Off || presented < 0 || rec.frame < kBreakFrame) return;
    const VkuDeviceDispatchTable& ta = *md.tab[0];
    if (test_break_take(ad, Options::Break::WriteAfterPresent)) {
        VkResult r = e.a_fence_idle ? VK_SUCCESS : wait_a(md, 1, &e.a_fence, md.wait_limit_ns);  // `cb` is free again
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
        if (r == VK_SUCCESS) r = ta.BeginCommandBuffer(cb, &bi);
        if (r == VK_SUCCESS) {
            cmd_stale_barrier(ta, cb, rec.as[0]->a_img[rec.idx[0]], rec.as[0]->layers, VK_IMAGE_LAYOUT_UNDEFINED);
            r = ta.EndCommandBuffer(cb);
        }
        if (r == VK_SUCCESS) r = ta.ResetFences(md.dev[0], 1, &e.a_fence);
        if (r == VK_SUCCESS) {
            VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &cb, 0, nullptr};
            r = ta.QueueSubmit(q, 1, &si, e.a_fence);
            if (btrace::on()) btrace::layer_submit(md, 0, q, "pt_a", 1, &si, r);
            if (r == VK_SUCCESS) e.a_fence_idle = false;
        }
        WDB_LOG_WARN("AFR_TEST_BREAK kind=write_after_present frame=%llu image=%u vk=%s", u(rec.frame), rec.idx[0], res_name(r));
    } else if (ad.opt.test_break == Options::Break::PresentNoAcquireWait) {
        static std::atomic<bool> done{false};  // taken only when the poll below got an image (FIFO may have none free)
        if (done.load(std::memory_order_acquire)) return;
        VkSemaphoreCreateInfo ci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, nullptr, 0};
        VkSemaphore x = VK_NULL_HANDLE;
        uint32_t idx = UINT32_MAX;
        VkResult r = ta.CreateSemaphore(md.dev[0], &ci, nullptr, &x);
        if (r == VK_SUCCESS) r = ta.AcquireNextImageKHR(md.dev[0], rec.sc[0], 0, x, VK_NULL_HANDLE, &idx);
        if (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR) {
            done.store(true, std::memory_order_release);
            VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, nullptr, 0, nullptr, 1, &rec.sc[0], &idx, nullptr};
            r = ta.QueuePresentKHR(q, &pi);
        }
        if (idx != UINT32_MAX) WDB_LOG_WARN("AFR_TEST_BREAK kind=present_no_acquire_wait frame=%llu image=%d vk=%s", u(rec.frame), idx == UINT32_MAX ? -1 : static_cast<int>(idx), res_name(r));
        if (x != VK_NULL_HANDLE) ta.DestroySemaphore(md.dev[0], x, nullptr);
    }
}
// ---- end TEST ONLY ---------------------------------------------------------------------------------------------------------

// A late result delivered to the application (logged after the queue mutex is released).
struct Late {
    uint64_t sc = 0, frame = 0;
    VkResult r = VK_SUCCESS;
};
void log_late(const Late* l, uint32_t n, const char* by, uint64_t frame_now) {
    for (uint32_t i = 0; i < n; ++i) {
        stats().late_results.fetch_add(1, std::memory_order_relaxed);
        WDB_LOG_INFO("AFR_LATE_RESULT sc=0x%llx frame=%llu result=%s delivered_by=%s frame_now=%llu", u(l[i].sc), u(l[i].frame), res_name(l[i].r), by,
                     u(frame_now));
    }
}
// Delivers a swapchain's pending result to a present (caller holds the queue mutex). The last real result is returned too
// (P1.d), but only a pending one is "late".
VkResult deliver_for_present(AfrSwap& s, Late* late, uint32_t* nl) {
    const bool had = s.report.has_pending;
    const VkResult pending = s.report.pending;
    const VkResult r = report_for_present(s.report);
    if (had && pending != VK_SUCCESS) late[(*nl)++] = Late{s.app, s.pending_frame, pending};
    return r;
}

// ---- pNext of a deferred present (P1 section 1.1, critique 11) -----------------------------------------------------------
// VkPresentRegionsKHR is copied into the record (dropped when it has more rectangles than the record holds: presenting without
// regions is always valid); a LOCAL VkDeviceGroupPresentInfoKHR with every mask 1 and a VkFrameBoundaryEXT (a capture marker)
// are dropped; anything else is not deferrable (the present drains and takes Stage 2a).
bool pnext_deferrable(const void* pnext, uint32_t n, VkStructureType* bad) {
    for (auto* p = static_cast<const VkBaseInStructure*>(pnext); p; p = p->pNext) {
        switch (p->sType) {
            case VK_STRUCTURE_TYPE_PRESENT_REGIONS_KHR: break;
            case VK_STRUCTURE_TYPE_FRAME_BOUNDARY_EXT: break;
            case VK_STRUCTURE_TYPE_DEVICE_GROUP_PRESENT_INFO_KHR: {
                const auto* g = reinterpret_cast<const VkDeviceGroupPresentInfoKHR*>(p);
                bool ok = g->mode == VK_DEVICE_GROUP_PRESENT_MODE_LOCAL_BIT_KHR && (g->swapchainCount == 0 || g->swapchainCount == n);
                for (uint32_t i = 0; ok && g->pDeviceMasks && i < g->swapchainCount; ++i) ok = g->pDeviceMasks[i] == 1;
                if (!ok) {
                    *bad = p->sType;
                    return false;
                }
                break;
            }
            default: *bad = p->sType; return false;
        }
    }
    return true;
}
void copy_regions(PresentRecord& rec, const void* pnext) {
    rec.has_regions = false;
    for (auto* p = static_cast<const VkBaseInStructure*>(pnext); p; p = p->pNext) {
        if (p->sType != VK_STRUCTURE_TYPE_PRESENT_REGIONS_KHR) continue;
        const auto* pr = reinterpret_cast<const VkPresentRegionsKHR*>(p);
        if (pr->swapchainCount != rec.n || !pr->pRegions) return;
        uint32_t total = 0;
        for (uint32_t i = 0; i < rec.n; ++i) total += pr->pRegions[i].pRectangles ? pr->pRegions[i].rectangleCount : 0;
        if (total > kMaxRects) return;
        uint32_t at = 0;
        for (uint32_t i = 0; i < rec.n; ++i) {
            const VkPresentRegionKHR& in = pr->pRegions[i];
            const uint32_t c = in.pRectangles ? in.rectangleCount : 0;
            for (uint32_t j = 0; j < c; ++j) rec.rect[at + j] = in.pRectangles[j];
            rec.reg[i] = VkPresentRegionKHR{c, c ? rec.rect + at : nullptr};
            at += c;
        }
        rec.regions = VkPresentRegionsKHR{VK_STRUCTURE_TYPE_PRESENT_REGIONS_KHR, nullptr, rec.n, rec.reg};
        rec.has_regions = true;
        return;
    }
}

// ---- the present thread ---------------------------------------------------------------------------------------------------

void log_drop(const PresentRecord& rec) {
    for (uint32_t i = 0; i < rec.n; ++i) {
        if (g_drop_lines.fetch_add(1, std::memory_order_relaxed) >= kDropLines) return;
        WDB_LOG_WARN("AFR_DROP frame=%llu sc=0x%llx idx=%u reason=%s shown=stale", u(rec.frame), u(rec.key[i]), rec.idx[i],
                     rec.stale_reason ? rec.stale_reason : "?");
    }
}

// ---- P8: polling queued records' fences (DECISIONS 25; integration note 4.3) -------------------------------------------------
// A frame that finishes while the frame ahead of it is waited for or held would otherwise be first seen at the head, its wait
// there read as `render`. While such a record (or a released record whose A work is not seen complete) exists, every wake of
// the present thread, every slice of its B / A waits and every slice of its pacing hold is cut to kPollNs and polls (never
// blocking) each of their fences. Stamps are written and read by this thread only. Only where the accounting exists
// (exec=owner with AFR on at creation): exec=both keeps Stage 2a's waits (F14).
void post_seen(PresentThread& pt, uint32_t i, uint64_t t) {
    lat_a_done(*pt.md, pt.post[i].frame, t);
    pt.post[i] = pt.post[--pt.nposts];
}

// The record about to reuse entry `e` resets its a_fence: a post of that entry gets its last look now (the entry's reuse check).
void retire_post(PresentThread& pt, RingEntry* e) {
    MDev& md = *pt.md;
    for (uint32_t i = 0; i < pt.nposts; ++i) {
        if (pt.post[i].e != e) continue;
        const VkResult r = md.tab[0]->GetFenceStatus(md.dev[0], e->a_fence);
        if (r == VK_SUCCESS) post_seen(pt, i, mono_ns());
        else pt.post[i] = pt.post[--pt.nposts];  // not seen complete before its reuse: Accounting counts it post_lost
        return;
    }
}

void add_post(PresentThread& pt, RingEntry* e, uint64_t frame) {
    if (!lat_enabled(*pt.md)) return;
    if (pt.nposts == PresentThread::kPosts) pt.post[0] = pt.post[--pt.nposts];  // the oldest goes (post_lost)
    pt.post[pt.nposts++] = PresentThread::Post{e, frame};
}

// WDB_AFR_PT_POLL=always (off by default; afr_present_logic.h pt_wait_slice_ns): every wait slice of the thread polls, so a
// record queued during a wait is looked at within kPollNs. Only where the accounting exists (lat_enabled); `start` (the
// default) is the P8 rule.
bool poll_always(const MDev& md) { return md.afr && md.afr->opt.pt_poll_always && lat_enabled(md); }

// True while something is left to poll. `head_seq`: the record the thread is processing (polled by its own wait), 0 = none.
bool poll_fences(PresentThread& pt, uint64_t head_seq) {
    MDev& md = *pt.md;
    if (!lat_enabled(md)) return false;
    struct Look {
        uint64_t seq;
        VkFence f;
        bool on_b;
    };
    Look look[kMaxRecords];
    uint32_t n = 0;
    {
        std::lock_guard<std::mutex> lk(pt.q.mu);  // the payload of a queued record is stable under it (written before the push)
        const uint64_t front = pt.q.fifo.front_seq();
        for (uint32_t i = 0; front && i < pt.q.fifo.size() && n < kMaxRecords; ++i) {
            const uint64_t sq = front + i;
            if (sq == head_seq) continue;
            const PresentRecord& r = pt.q.rec[sq % kMaxRecords];
            if (r.t_done_ns || !r.ring) continue;
            if (r.kind == RecKind::B && r.b_submitted && r.ring->b_fence) look[n++] = Look{sq, r.ring->b_fence, true};
            else if (r.kind == RecKind::A && r.ring->a_ffence) look[n++] = Look{sq, r.ring->a_ffence, false};
        }
    }
    bool left = false;
    for (uint32_t i = 0; i < n; ++i) {
        VkResult r;
        if (look[i].on_b) {
            if (!md.b_usable()) continue;
            const BSanctioned bs;
            r = dtab(&md, 1)->GetFenceStatus(md.dev[1], look[i].f);
        } else {
            r = md.tab[0]->GetFenceStatus(md.dev[0], look[i].f);
        }
        PresentRecord& rec = pt.q.rec[look[i].seq % kMaxRecords];  // queued: only this thread touches the stamps
        if (r == VK_NOT_READY) {
            rec.polled_unsignalled = true;
            left = true;
        } else if (r == VK_SUCCESS) {
            rec.t_done_ns = mono_ns();
            rec.done_exact = rec.polled_unsignalled;
            lat_gpu_done(md, rec.frame, look[i].on_b ? 1 : 0, rec.t_done_ns, rec.done_exact);
        }
    }
    for (uint32_t i = 0; i < pt.nposts;) {
        const VkResult r = md.tab[0]->GetFenceStatus(md.dev[0], pt.post[i].e->a_fence);
        if (r == VK_SUCCESS) {
            post_seen(pt, i, mono_ns());
        } else if (r != VK_NOT_READY) {
            pt.post[i] = pt.post[--pt.nposts];  // an error (device lost): nothing more to see
        } else {
            ++i;
            left = true;
        }
    }
    return left;
}

// B's copy-out fence (P1 section 1.4 step 1): bounded, sliced, gated; the watchdog runs between slices.
void wait_b(PresentThread& pt, PresentRecord& rec, uint64_t seq, uint64_t* wait_ns, bool* sample_ok) {
    MDev& md = *pt.md;
    if (!md.b_usable() || !rec.ring || !rec.ring->b_fence) {
        rec.kind = RecKind::Stale;
        rec.stale_reason = "b_out_of_use";
        return;
    }
    const uint64_t t0 = mono_ns();
    VkResult first;
    {
        const BSanctioned bs;  // gated above; the fence was submitted while B was in use
        first = dtab(&md, 1)->GetFenceStatus(md.dev[1], rec.ring->b_fence);
    }
    VkResult res = first;
    bool degraded = false;
    if (first == VK_NOT_READY) {
        *sample_ok = true;
        const btrace::WaitMark wm("pt_wait_b_frame", handle_bits(rec.ring->b_fence));  // WDB_B_TRACE
        bool polling = poll_fences(pt, seq);
        const bool always = poll_always(md);
        const sync::BoundedResult w = sync::bounded_wait(mono_ns, md.wait_limit_ns, md.wait_limit_ns, [&](uint64_t slice) -> VkResult {
            watchdog_tick(md);
            if (pt.stop_hard.load(std::memory_order_acquire) || !md.b_usable()) {
                degraded = true;
                return VK_ERROR_DEVICE_LOST;  // no call: B went out of use (or the device is going), the bytes may be incomplete
            }
            VkResult r;
            {
                const BSanctioned bs;
                r = dtab(&md, 1)->WaitForFences(md.dev[1], 1, &rec.ring->b_fence, VK_TRUE, pt_wait_slice_ns(always, polling, slice, kPollNs));
            }
            if (r == VK_TIMEOUT && (polling || always)) polling = poll_fences(pt, seq);
            return r;
        });
        res = w.result;
        // In 50 ms slices as before (MIRROR_STATS wait_slices), however finely the wait was cut for polling.
        mirror::stats().wait_slices.fetch_add(std::min<uint64_t>(w.slices, 1 + (mono_ns() - t0) / kSliceNs), std::memory_order_relaxed);
    }
    rec.t_wait_end_ns = mono_ns();
    *wait_ns = rec.t_wait_end_ns - t0;
    stats().pt_wait_b.record(*wait_ns);
    if (res == VK_SUCCESS) {
        rec.ring->b_signalled = true;
        // AFR.md 12.9: B's copy-out on B's GPU. The fence covers the copy-out, so the results are available (no wait).
        rec.b_ts_ok = false;
        if (rec.ring->b_ts && rec.ring->b_ts_written && md.b_usable()) {
            uint64_t ts[2] = {};
            VkResult q;
            {
                const BSanctioned bs;
                q = dtab(&md, 1)->GetQueryPoolResults(md.dev[1], rec.ring->b_ts, 0, 2, sizeof ts, ts, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT);
            }
            rec.b_ts_ok = q == VK_SUCCESS && split::ticks_to_ns(ts[0], ts[1], rec.ring->b_ts_bits, md.b_ts_period, &rec.b_copyout_ns);
        }
        if (!rec.t_done_ns) {  // not stamped by a poll: the head's own look (exact when it waited)
            rec.t_done_ns = mono_ns();
            rec.done_exact = *sample_ok || rec.polled_unsignalled;
            lat_gpu_done(md, rec.frame, 1, rec.t_done_ns, rec.done_exact);
        }
        return;
    }
    rec.kind = RecKind::Stale;
    if (degraded) {
        rec.stale_reason = "b_out_of_use";
        return;
    }
    if (res == VK_TIMEOUT) mirror::stats().wait_timeouts.fetch_add(1, std::memory_order_relaxed);
    rec.stale_reason = res == VK_TIMEOUT ? "handover_timeout" : "b_error";
    // AFR off first: the application thread's next begin_present must not name B's degrade as the reason (the handover is).
    stats().handover_fail.fetch_add(1, std::memory_order_relaxed);
    turn_off(md, OffReason::HandoverFail);
    char obj[48];
    std::snprintf(obj, sizeof obj, "fence:0x%llx", u(handle_bits(rec.ring->b_fence)));
    (void)fail_b(md, "afr present wait", obj, rec.stale_reason, res, VK_SUCCESS);
}

// aq of the record's queue, in 50 ms slices with the watchdog between them. False: the device is going (stop_hard).
bool lock_aq(PresentThread& pt, wdb::UTimedMutex* m) {
    if (!m) return true;
    const uint64_t t0 = mono_ns();
    for (;;) {
        if (m->try_lock_for(std::chrono::milliseconds(50))) {
            stats().aq_wait_pt.record(mono_ns() - t0);
            return true;
        }
        watchdog_tick(*pt.md);
        if (pt.stop_hard.load(std::memory_order_acquire)) return false;
    }
}

// Whether the record after `rec` is ready (pacing). The fence handle is copied under the queue mutex, queried outside it.
bool next_ready(PresentThread& pt, uint64_t seq) {
    MDev& md = *pt.md;
    VkFence f = VK_NULL_HANDLE;
    bool on_b = false;
    {
        std::lock_guard<std::mutex> lk(pt.q.mu);
        if (pt.q.fifo.size() < 2) return false;
        const PresentRecord& n = pt.q.rec[(seq + 1) % kMaxRecords];
        if (!n.ring) return false;
        on_b = n.kind == RecKind::B;
        f = on_b ? n.ring->b_fence : n.ring->a_ffence;
    }
    if (!f) return false;
    if (on_b) {
        if (!md.b_usable()) return false;
        const BSanctioned bs;
        return dtab(&md, 1)->GetFenceStatus(md.dev[1], f) == VK_SUCCESS;
    }
    return md.tab[0]->GetFenceStatus(md.dev[0], f) == VK_SUCCESS;
}

// The record's stage slots and ring entry go back once (process, or the exception path of thread_main).
void settle(PresentRecord& rec, bool copied_in, bool park) {
    if (rec.settled) return;
    rec.settled = true;
    release_stages(rec, copied_in);
    release_ring(rec, park);
}

// aq of the record's queue and its swapchains' sc_mu, in address order, released on every exit (an exception included).
// disarm(): the thread was abandoned and the mutexes may be gone with the device: touch nothing.
struct PresentLocks {
    wdb::UTimedMutex* aq = nullptr;
    AfrSwap* v[kMaxHand] = {};
    uint32_t n = 0;
    bool armed = false;
    void lock_swaps(const PresentRecord& rec) {
        AfrSwap* want[kMaxHand];
        uint32_t nw = 0;
        for (uint32_t i = 0; i < rec.n && i < kMaxHand; ++i) {  // insertion into an ordered, duplicate-free list
            AfrSwap* p = rec.as[i];
            if (!p) continue;
            uint32_t at = 0;
            while (at < nw && want[at] < p) ++at;
            if (at < nw && want[at] == p) continue;
            for (uint32_t j = nw; j > at; --j) want[j] = want[j - 1];
            want[at] = p;
            ++nw;
        }
        for (uint32_t i = 0; i < nw; ++i) {
            want[i]->sc_mu.lock();
            v[n++] = want[i];
        }
    }
    void unlock() {
        if (!armed) return;
        armed = false;
        for (uint32_t i = n; i-- > 0;) v[i]->sc_mu.unlock();
        if (aq) aq->unlock();
    }
    void disarm() { armed = false; }
    ~PresentLocks() { unlock(); }
};

// False: the thread was abandoned at device destroy while inside an A call; it must exit touching nothing.
bool process(PresentThread& pt, PresentRecord& rec, uint64_t seq) {
    MDev& md = *pt.md;
    AfrDev& ad = *md.afr;
    Stats& st = stats();
    uint64_t wait_ns = 0, copy_ns[kMaxHand] = {}, t_ready = 0;
    uint64_t verify_wait_ns = 0;  // waiting for A's verify copy: a diagnostic, left out of handover_us (pre-mortem 5)
    bool sample_ok = false, ready_known = false;
    const bool routed_b = rec.kind == RecKind::B;  // counted in frames_b by end_present at the enqueue
    rec.t_head_ns = mono_ns();  // P8: the thread took the record (its predecessor was released)

    // A lost, or the device is going past its bound: released without any A or B call (P1-5).
    if (ad.a_lost.load(std::memory_order_acquire) || pt.stop_hard.load(std::memory_order_acquire)) {
        settle(rec, false, rec.b_submitted && !(rec.ring && rec.ring->b_signalled));
        for (uint32_t i = 0; i < rec.n; ++i) rec.res[i] = ad.a_lost.load() ? VK_ERROR_DEVICE_LOST : VK_SUCCESS;
        return true;
    }

    // ---- 1. B's frame --------------------------------------------------------------------------------------------------
    if (rec.kind == RecKind::B) {
        set_head(pt, PresentThread::Head::WaitB);
        wait_b(pt, rec, seq, &wait_ns, &sample_ok);
        if (rec.kind == RecKind::B) results_poll(md, Trigger::Present);  // Stage 2b P4: B finished the frame; before aq_mutex
        // A copy-out not seen finished (B failed, timed out or went out of use): B may still write its slots.
        if (rec.kind == RecKind::Stale && rec.b_submitted && !(rec.ring && rec.ring->b_signalled))
            for (uint32_t i = 0; i < rec.n; ++i)
                if (rec.handed[i] && rec.as[i]) transport_abort_b(*rec.as[i], rec.stage[i]);
    }
    // ---- 2. the bytes to A: the transport's host step, with the DEBUG pixels and the verify compare in its hook ----------
    HandoverHook hook[kMaxHand];
    if (rec.kind == RecKind::B) {
        set_head(pt, PresentThread::Head::Copy);
        const bool debug = log::enabled(log::Level::Debug);
        bool verify = false;
        if (rec.verify) {
            // A's own rendering (the forward submit copied it into SV) must be complete before the hook compares: exec=both,
            // the pixel oracle.
            const uint64_t tv0 = mono_ns();
            diag_begin(pt.diag, tv0);
            const VkResult r = wait_a(md, 1, &rec.ring->a_ffence, md.wait_limit_ns);
            const uint64_t tv1 = mono_ns();
            diag_end(pt.diag, tv1);
            verify_wait_ns = tv1 - tv0;
            if (r == VK_SUCCESS) verify = true;
            else WDB_LOG_WARN("AFR_HANDOVER fail step=verify_wait vk=%s", res_name(r));
        }
        for (uint32_t i = 0; i < rec.n && rec.kind == RecKind::B; ++i) {
            if (!rec.handed[i]) continue;
            AfrSwap& s = *rec.as[i];
            // A non-coherent B view would need an invalidate on B, which is out of use now: its bytes are not trustworthy.
            if (!s.ch || (!xfer::producer_coherent(*s.ch) && !md.b_usable())) {
                rec.kind = RecKind::Stale;
                rec.stale_reason = "b_out_of_use";
                break;
            }
            HandoverHook& h = hook[i];
            h.md = &md;
            h.s = &s;
            h.k = rec.stage[i];
            h.idx = rec.idx[i];
            h.frame = rec.frame;
            h.debug = debug;
            h.verify = verify;
            h.pt = &pt;
            if (!rec.t_xfer_start_ns) rec.t_xfer_start_ns = mono_ns();
            if (!transport_b_to_a(md, s, rec.stage[i], md.b_usable(), &h, &copy_ns[i])) {
                rec.kind = RecKind::Stale;
                rec.stale_reason = "transport";
                st.handover_fail.fetch_add(1, std::memory_order_relaxed);
                turn_off(md, OffReason::HandoverFail);
                break;
            }
        }
        t_ready = mono_ns();
        if (rec.t_xfer_start_ns) rec.t_xfer_done_ns = t_ready;
        ready_known = true;
    } else if (rec.kind == RecKind::A && rec.ring) {
        // A frame queued behind others: its forward submit's fence is its ready time (P7 critique 3). A-only (invariant 8):
        // bounded only to keep the thread responsive; the present is ordered after it on the GPU anyway.
        const VkResult first = md.tab[0]->GetFenceStatus(md.dev[0], rec.ring->a_ffence);
        if (first == VK_NOT_READY) {
            sample_ok = true;
            const bool always = poll_always(md);
            if (poll_fences(pt, seq) || always) {  // P8: in kPollNs slices while other records need (or may need) their fences polled
                const uint64_t t0 = mono_ns();
                for (VkResult r = VK_TIMEOUT; r == VK_TIMEOUT && mono_ns() - t0 < md.wait_limit_ns;) {
                    r = md.tab[0]->WaitForFences(md.dev[0], 1, &rec.ring->a_ffence, VK_TRUE, kPollNs);
                    if (r == VK_TIMEOUT && !poll_fences(pt, seq) && !always)
                        r = wait_a(md, 1, &rec.ring->a_ffence, md.wait_limit_ns - std::min(md.wait_limit_ns, mono_ns() - t0));
                }
            } else {
                (void)wait_a(md, 1, &rec.ring->a_ffence, md.wait_limit_ns);
            }
        }
        t_ready = mono_ns();
        ready_known = first == VK_SUCCESS || first == VK_NOT_READY;
        if (ready_known && !rec.t_done_ns) {
            rec.t_done_ns = t_ready;
            rec.done_exact = sample_ok || rec.polled_unsignalled;
            lat_gpu_done(md, rec.frame, 0, rec.t_done_ns, rec.done_exact);
        }
    } else {
        t_ready = mono_ns();
    }

    // ---- 2b. P9 / ruling 23: on the layer's own queue, A's work goes first and the frame is ready when it is complete -----
    // The copy-in (or the stale barrier, or the bare wait on fwd) is submitted on the own queue before the pacer's hold; the
    // pacer's ready time is its fence. On the application's queue the order stays P1's (pace, copy-in, present): there the
    // copy-in waits behind the game's later frames, and holding before it is the pacing study's worst variant.
    const VkuDeviceDispatchTable& ta = *md.tab[0];
    RingEntry& e = *rec.ring;
    const bool own = rec.own;
    VkQueue const pq = own ? md.own.q : rec.queue;
    const uint32_t pfam = own ? md.own.family : rec.qe.family;
    wdb::UTimedMutex* const paq = own ? md.own.aq : rec.qe.aq;
    VkCommandBuffer const in_cb = own && e.o_in ? e.o_in : e.a_in;
    VkSemaphore sig[kMaxHand];
    for (uint32_t i = 0; i < rec.n; ++i) sig[i] = rec.as[i]->sem[rec.idx[i]];
    // One fenced A submit for every kind (critique 9): it consumes fwd, so a_fence covers fwd's wait before the entry is
    // reused. The caller holds paq. False: the thread was abandoned inside the submit (touch nothing more).
    bool submitted = false;
    bool copyin_failed = false;  // ruling 28 fallback taken: the copy-in failed and the stale barrier went instead
    VkResult r = VK_SUCCESS;
    auto submit_once = [&](bool retry) -> bool {
        VkCommandBuffer cb = VK_NULL_HANDLE;
        if (rec.kind != RecKind::A) {
            VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
            r = ta.BeginCommandBuffer(in_cb, &bi);
            if (r == VK_SUCCESS) {
                for (uint32_t i = 0; i < rec.n; ++i) {
                    AfrSwap& s = *rec.as[i];
                    if (rec.kind == RecKind::B && rec.handed[i]) {
                        if (ad.opt.test_copyin_fail || !transport_record_in(md, ta, in_cb, pfam, s, rec.idx[i], rec.stage[i]))
                            r = VK_ERROR_UNKNOWN;  // AFR_XFER_MISUSE (or the bench's WDB_TEST_AFR_COPYIN_FAIL)
                    } else if (rec.kind == RecKind::Stale) {
                        cmd_stale_barrier(ta, in_cb, s.a_img[rec.idx[i]], s.layers,
                                          ad.opt.exec == Exec::Both ? VK_IMAGE_LAYOUT_PRESENT_SRC_KHR : VK_IMAGE_LAYOUT_UNDEFINED);
                    }
                }
                const VkResult re = ta.EndCommandBuffer(in_cb);
                if (r == VK_SUCCESS) r = re;
            }
            cb = in_cb;
        }
        if (!retry) retire_post(pt, &e);  // P8: the last look at this entry's previous A submit before its fence is reset
        if (r == VK_SUCCESS) r = ta.ResetFences(md.dev[0], 1, &e.a_fence);
        if (r == VK_SUCCESS) {
            const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
            VkSubmitInfo si[2] = {{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 1, &e.fwd, &stage, cb ? 1u : 0u, cb ? &cb : nullptr, rec.n, sig},
                                  {VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 1, &e.fwd, &stage, 0, nullptr, 0, nullptr}};
            // TEST ONLY (WDB_TEST_AFR_BREAK=copyin_no_wait): the copy-in waits for nothing; fwd is consumed by a second batch.
            const bool brk = rec.kind == RecKind::B && cb && rec.frame >= kBreakFrame && test_break_take(ad, Options::Break::CopyinNoWait);
            if (brk) {
                si[0].waitSemaphoreCount = 0;
                WDB_LOG_WARN("AFR_TEST_BREAK kind=copyin_no_wait frame=%llu image=%u", u(rec.frame), rec.idx[0]);
            }
            r = ta.QueueSubmit(pq, brk ? 2u : 1u, si, e.a_fence);
            if (btrace::on()) btrace::layer_submit(md, 0, pq, "pt_copy_in", brk ? 2u : 1u, si, r);
            if (pt.abandoned.load(std::memory_order_acquire)) return false;  // the device went while A's submit blocked (critique 8)
            submitted = r == VK_SUCCESS;
            if (submitted) e.a_fence_idle = false;
        }
        return true;
    };
    auto submit_a_work = [&]() -> bool {
        if (!submit_once(false)) return false;
        // Ruling 28 on the deferred path (as present_stage2a's stale_present inline): under exec=owner A skipped this B frame's
        // render work, so a copy-in that could not be recorded or submitted must not leave A's image as A left it. The frame
        // becomes stale and the barrier from UNDEFINED goes instead; only if that fails too is the image presented on fwd alone.
        if (!submitted && rec.kind == RecKind::B && ad.opt.exec == Exec::Owner) {
            WDB_LOG_WARN("AFR_HANDOVER fail step=present_thread_copy_in vk=%s frame=%llu (presented stale)", res_name(r), u(rec.frame));
            st.handover_fail.fetch_add(1, std::memory_order_relaxed);
            turn_off(md, OffReason::HandoverFail);
            copyin_failed = true;
            rec.kind = RecKind::Stale;
            rec.stale_reason = "copy_in";
            r = VK_SUCCESS;
            if (!submit_once(true)) return false;
        }
        return true;
    };
    // WDB_AFR_PACE_POLICY=image (pacing study 12): on the application's queue too, a B frame's copy-in goes before the hold and
    // is waited for, so the pacer's ready time is the image's completion. Today's order otherwise (ruling 23).
    const bool pre = own || (rec.kind == RecKind::B && ad.opt.pace_policy == pace::Policy::Image && ad.opt.pace == pace::Mode::Auto);
    bool pre_done = false;     // own queue (or the image policy): A's work went before the pacer
    uint64_t own_done_ns = 0;  // ... and its fence was seen signalled then
    uint64_t t_copyin = 0;
    if (pre) {
        set_head(pt, PresentThread::Head::Copy);
        if (!lock_aq(pt, paq)) {  // the device is going and the queue is held: released without a present
            settle(rec, false, true);
            return true;
        }
        PresentLocks own_held;  // paq, released on every exit (an unwind included, ruling 33); not when abandoned
        own_held.aq = paq;
        own_held.armed = true;
        if (!submit_a_work()) {  // abandoned: paq may be gone with the device
            own_held.disarm();
            return false;
        }
        own_held.unlock();
        pre_done = true;
        t_copyin = mono_ns();
        if (submitted) {
            // A-only (invariant 8): bounded only to keep the thread responsive, in kPollNs slices while records need polling.
            VkResult w = md.tab[0]->GetFenceStatus(md.dev[0], e.a_fence);
            const btrace::WaitMark wm("pt_wait_a_copy_in", handle_bits(e.a_fence));  // WDB_B_TRACE
            for (const uint64_t t0 = t_copyin; w == VK_NOT_READY || (w == VK_TIMEOUT && mono_ns() - t0 < md.wait_limit_ns);) {
                const bool polling = poll_fences(pt, seq);
                w = md.tab[0]->WaitForFences(md.dev[0], 1, &e.a_fence, VK_TRUE,
                                             pt_wait_slice_ns(poll_always(md), polling, std::min<uint64_t>(kSliceNs, md.wait_limit_ns), kPollNs));
                watchdog_tick(md);
                if (pt.stop_hard.load(std::memory_order_acquire)) break;
            }
            const uint64_t t = mono_ns();
            // The A frames released before this submit are complete now (one queue, or the own queue's wait on fwd): their
            // completions are seen before this frame's, so the pacer's image chain (img_*) keeps the frames' order.
            if (w == VK_SUCCESS) poll_fences(pt, seq);
            st.own_copyin.record(t - t_copyin);
            if (w == VK_SUCCESS) {
                own_done_ns = t;
                if (ready_known) t_ready = t;
            }
        }
    }
    rec.t_ready_ns = t_ready;

    // ---- 3. pacing (D7; call sequence of the P7 build report) and the test delay -----------------------------------------------
    // No lock is held while the pacer decides (pace_mu is a leaf); the hold waits on the queue's condition variable and ends
    // early with a flush on stop, a drain, AFR off or B out of use, or is re-decided (only ever earlier) when a record arrives.
    set_head(pt, PresentThread::Head::Pace);
    pace::FrameIn pf{rec.frame, static_cast<uint8_t>(rec.kind == RecKind::B ? 1 : 0), rec.t_call_ns, rec.t_kick_ns, t_ready, ready_known, sample_ok};
    // D1: an earlier poll's completion is the estimators' sample (the head's look may be late by the frame ahead's wait).
    if (ready_known && rec.t_done_ns && rec.t_done_ns < t_ready) {
        pf.t_done = rec.t_done_ns;
        pf.done_exact = rec.done_exact;
    }
    pf.app_blocked = rec.app_blocked;  // D3
    pace::Decision pd = pace_decide(md, pf, next_ready(pt, seq));
    bool polling = poll_fences(pt, seq);
    bool flushed = false;
    {
        auto must_flush = [&] {
            return pt.q.stop || !ad.on() || pt.stop_hard.load(std::memory_order_acquire) || pt.draining.load(std::memory_order_acquire) || !md.b_usable();
        };
        std::unique_lock<std::mutex> lk(pt.q.mu);
        for (uint64_t now = mono_ns(); now < pd.release_at; now = mono_ns()) {
            if (must_flush()) {
                flushed = true;
                break;
            }
            const uint32_t size0 = pt.q.fifo.size();
            pt.q.cv_work.wait_for(lk, std::chrono::nanoseconds(std::min<uint64_t>(pd.release_at - now, polling ? kPollNs : kWakeNs)));
            const bool grew = pt.q.fifo.size() != size0;
            if (grew || polling) {
                lk.unlock();
                if (grew && !must_flush()) pd = pace_decide(md, pf, next_ready(pt, seq));  // a new record: the next one may be ready now
                polling = poll_fences(pt, seq);
                lk.lock();
            }
        }
        if (flushed) {
            lk.unlock();
            pace_flush(md);
            lk.lock();
        }
        const uint32_t delay = ad.opt.test_pt_delay_ms;
        if (delay) {
            const uint64_t until = mono_ns() + delay * kMs;
            while (!pt.stop_hard.load(std::memory_order_acquire) && mono_ns() < until) {
                pt.q.cv_work.wait_for(lk, std::chrono::nanoseconds(std::min<uint64_t>(until - mono_ns(), polling ? kPollNs : kWakeNs)));
                if (polling) {  // P8: this sleep is a hold too; queued records behind it are polled
                    lk.unlock();
                    polling = poll_fences(pt, seq);
                    lk.lock();
                }
            }
        }
    }

    // ---- 4. A's work and the real present ------------------------------------------------------------------------------------
    set_head(pt, PresentThread::Head::PresentA);
    if (!lock_aq(pt, paq)) {  // the device is going and the queue is held: released without a present
        settle(rec, pre_done && submitted && rec.kind == RecKind::B, true);
        return true;
    }
    PresentLocks held;
    held.aq = paq;
    held.armed = true;
    held.lock_swaps(rec);  // the swapchains' mutexes, in address order (the application's acquire takes them one at a time)

    if (!pre_done) {
        for (uint32_t i = 0; i < rec.n; ++i) sig[i] = rec.as[i]->sem[rec.idx[i]];  // read under the locks, as before P9
        if (!submit_a_work()) {
            held.disarm();
            return false;
        }
        t_copyin = mono_ns();
    }
    const bool copied_in = submitted && rec.kind == RecKind::B;
    if (!submitted) {
        // A presents its image as it is, waiting for the forward semaphore (the application's work is behind it).
        WDB_LOG_WARN("AFR_HANDOVER fail step=present_thread_submit vk=%s frame=%llu", res_name(r), u(rec.frame));
        if (!copyin_failed) st.handover_fail.fetch_add(1, std::memory_order_relaxed);
        turn_off(md, OffReason::HandoverFail);
    }
    for (uint32_t i = 0; i < rec.n; ++i) rec.res[i] = VK_RESULT_MAX_ENUM;
    VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, rec.has_regions ? &rec.regions : nullptr, submitted ? rec.n : 1u, submitted ? sig : &e.fwd,
                        rec.n, rec.sc, rec.idx, rec.res};
    const bool hud_on = md.data && md.data->hud;
    // The HUD draws on the queue that presents; on a family it did not record for (a compute-only own queue) it skips the
    // frame (HUD_SKIP reason=queue_no_graphics, AFR.md 12.8).
    const VkPresentInfoKHR* used = hud_on ? hud::filter_present(hud_ctx(md), pq, pfam, &pi) : &pi;
    if (hud_on && pt.abandoned.load(std::memory_order_acquire)) {  // the HUD's submit blocked past the destroy bound
        held.disarm();
        return false;
    }
    // The HUD's frame-owner strip, fed at the real present (end_present skipped it at the enqueue): as the counts, a B frame
    // not copied in is A's (forced A, as Stage 2a's failed handover). Computed before the present: after it, an abandoned
    // thread may not read the device; note_frame_owner itself touches only a process-wide ring.
    const uint8_t strip_owner =
        copied_in ? hud::kFrameOwnerB : pattern_owner(ad.opt.pattern, rec.frame) ? hud::kFrameOwnerForcedA : hud::kFrameOwnerA;
    screen_rt::Edit scr;  // AFR.md 19: the layer's present id (a no-op without WDB_AFR_SCREEN)
    const VkPresentInfoKHR* scr_used = screen_rt::before_present(md, used, scr);
    const uint64_t t_release = mono_ns();
    r = note_a_result(md, "vkQueuePresentKHR (afr)", ta.QueuePresentKHR(pq, scr_used));
    const uint64_t t_done = mono_ns();
    screen_rt::after_present(scr, scr_used, r, rec.frame, copied_in ? 1 : 0, rec.t_kick_ns, rec.t_app_start_ns, rec.t_app_acq_ns);
    hud::note_frame_owner(strip_owner);
    if (pt.abandoned.load(std::memory_order_acquire)) {  // the device went without us (critique 8): touch nothing
        held.disarm();
        return false;
    }
    if (hud_on) hud::after_present(hud_ctx(md), used, r);
    retire_after_present(md, rec, &pi, used, r, !submitted);
    test_break_after_present(md, ad, rec, e, pq, in_cb, r);  // TEST ONLY (WDB_TEST_AFR_BREAK); returns at once when off
    held.unlock();

    const VkResult hooked = result_hook(ad, rec.frame, r);
    for (uint32_t i = 0; i < rec.n; ++i) {
        if (rec.res[i] == VK_RESULT_MAX_ENUM) rec.res[i] = r;
        if (hooked != r) rec.res[i] = hooked;
    }
    if (r == VK_ERROR_DEVICE_LOST) {
        ad.a_lost.store(true, std::memory_order_release);
        note_a_lost(md);  // a sleeping frame-start gate opens
    }
    if (r < 0) st.pt_present_errors.fetch_add(1, std::memory_order_relaxed);
    // P8 (integration note 4.3): the frame's age at this release, recorded with the pacer's release. A stale record is unready.
    lat::FrameTimes lt;
    lt.frame = rec.frame;
    lt.owner = rec.owner;
    lt.t_start = rec.t_start_ns;
    lt.t_kick = rec.t_kick_ns;
    lt.t_call = rec.t_call_ns;
    lt.t_gpu_done = rec.kind == RecKind::Stale ? 0 : rec.t_done_ns;
    lt.gpu_done_exact = rec.done_exact;
    lt.t_head = rec.t_head_ns;
    lt.t_xfer_start = rec.t_xfer_start_ns;
    lt.t_xfer_done = rec.t_xfer_done_ns;
    // Own queue: A's submit (copy-in, stale barrier, bare wait) ran and was waited for before the pacer decided, so it is part of
    // the transfer, not of the hold (AFR_PACE hold_us starts at the same point).
    if (own_done_ns && own_done_ns > lt.t_xfer_done) lt.t_xfer_done = own_done_ns;
    lt.t_release = t_release;
    lt.t_present_ret = t_done;
    lt.gate_ns = rec.gate_ns;
    lt.a_work = submitted && !own_done_ns;  // own queue: the image was complete on A before the release (post 0)
    pace_released(md, pf, t_release, flushed ? pace::Why::Flush : pd.why, &lt);  // before the record is popped (P7 critique 1)
    if (own_done_ns) {
        lat_a_done(md, rec.frame, own_done_ns);  // the pacer's image intervals (D2); no post entry to match
        if (copied_in) td::on_b_image(md, rec.frame, own_done_ns);  // WDB_AFR_TRUE_DONE (AFR.md 19.4); off: a pointer test
    } else if (submitted) add_post(pt, &e, rec.frame);  // its A work's completion: post / k2img, the pacer's image intervals (D2)
    if (own) st.presents_own.fetch_add(1, std::memory_order_relaxed);

    // ---- 5. statistics and logs -------------------------------------------------------------------------------------------------
    st.release_lat.record(t_done - rec.t_call_ns);
    uint64_t diag_ns = verify_wait_ns;
    for (uint32_t i = 0; i < rec.n; ++i) diag_ns += hook[i].diag_ns;
    if (copied_in) {
        st.handover_diag_us.record(diag_ns);
        if (rec.t_xfer_start_ns && rec.t_xfer_done_ns)
            st.handover_host_leg_us.record(minus_diag(rec.t_xfer_done_ns - rec.t_xfer_start_ns, diag_ns - verify_wait_ns));
        uint32_t first_handed = rec.n;
        for (uint32_t i = 0; i < rec.n && first_handed == rec.n; ++i)
            if (rec.handed[i]) first_handed = i;
        for (uint32_t i = 0; i < rec.n; ++i) {
            if (!rec.handed[i]) continue;
            const AfrSwap& s = *rec.as[i];
            st.handovers.fetch_add(1, std::memory_order_relaxed);
            st.handover_bytes.fetch_add(s.bytes, std::memory_order_relaxed);
            st.handover_wait_ns.fetch_add(wait_ns, std::memory_order_relaxed);
            st.handover_copy_ns.fetch_add(copy_ns[i], std::memory_order_relaxed);
            // Without the DEBUG scan and the verify: this record's own and those of the records it queued behind.
            const uint64_t ho_ns = minus_diag(t_copyin - rec.t_enq_ns, minus_diag(diag_clock(pt.diag, t_copyin), rec.diag_at_enq_ns));
            st.handover_us.record(ho_ns);
            // AFR.md 12.9: the legs (once per record: the split's B legs are the record's, not per swapchain)
            const split::Legs lg = split::legs(rec.t_enq_ns, rec.t_head_ns, wait_ns, rec.t_wait_end_ns, t_copyin, diag_ns, ho_ns, rec.b_ts_ok,
                                               rec.b_copyout_ns, own_done_ns ? own_done_ns - t_copyin : 0);
            if (i == first_handed) st.handover_split.add(lg);
            WDB_LOG_DEBUG("AFR_FRAME frame=%llu owner=b sc=0x%llx idx=%u wait_us=%llu copy_us=%llu total_us=%llu px0=%s pxc=%s uniform=%d diag_us=%llu "
                          "queued_us=%llu b_render_us=%llu b_copyout_us=%llu after_b_us=%llu copyin_us=%llu ts=%d",
                          u(rec.frame), u(s.app), rec.idx[i], u(wait_ns / 1000), u(copy_ns[i] / 1000), u(ho_ns / 1000), hook[i].px0,
                          hook[i].pxc, hook[i].uniform ? 1 : 0, u(diag_ns / 1000), u(lg.queued_ns / 1000), u(lg.b_render_ns / 1000),
                          u(lg.b_copyout_ns / 1000), u(lg.after_b_ns / 1000), u(lg.copyin_ns / 1000), lg.ts ? 1 : 0);
        }
    }
    if (rec.kind == RecKind::Stale) {
        st.presents_stale.fetch_add(1, std::memory_order_relaxed);
        log_drop(rec);
    }
    if (routed_b && !copied_in) {
        // B's frame was not shown: as Stage 2a's failed handover (end_present(0)), it is A's frame in the counts.
        st.frames_b.fetch_sub(1, std::memory_order_relaxed);
        st.frames_a.fetch_add(1, std::memory_order_relaxed);
        st.owner_forced_a.fetch_add(1, std::memory_order_relaxed);
    }
    uint64_t copy_total = 0;
    for (uint32_t i = 0; i < rec.n; ++i) copy_total += copy_ns[i];
    WDB_LOG_DEBUG("AFR_PRESENT frame=%llu seq=%llu owner=%s kind=%s nsc=%u sc=0x%llx idx=%u queued=%u call_us=%llu wait_b_us=%llu copy_us=%llu present_us=%llu "
                  "release_lat_us=%llu result=%s reported=%s queue=%s",
                  u(rec.frame), u(seq), rec.owner ? "b" : "a", to_string(rec.kind), rec.n, u(rec.key[0]), rec.idx[0], rec.queued_at_enq,
                  u((rec.t_enq_ns - rec.t_call_ns) / 1000), u(wait_ns / 1000), u(copy_total / 1000), u((t_done - t_release) / 1000),
                  u((t_done - rec.t_call_ns) / 1000), res_name(rec.res[0]), res_name(rec.reported), own ? "own" : "app");

    // ---- 6. the entry and the stage slots -----------------------------------------------------------------------------------------
    // A copy-out that was never seen finished keeps its entry for good (its B fence goes with B).
    settle(rec, copied_in, rec.b_submitted && !e.b_signalled);
    return true;
}

// Under the queue mutex, before the pop: the reports and the per-swapchain counts.
void release_record(PresentRecord& rec) {
    for (uint32_t i = 0; i < rec.n; ++i) {
        AfrSwap* s = rec.as[i];
        if (!s) continue;
        const VkResult real = rec.res[i] == VK_RESULT_MAX_ENUM ? VK_SUCCESS : rec.res[i];
        const bool had = s->report.has_pending;
        report_real(s->report, real);
        if (real != VK_SUCCESS && (!had || s->report.pending == real)) s->pending_frame = rec.frame;
        s->queued.fetch_sub(1, std::memory_order_acq_rel);
    }
}

void* thread_main(void* arg) {
    auto* pt = static_cast<PresentThread*>(arg);
#if defined(__APPLE__)
    pthread_setname_np("wdb-present");
#else
    pthread_setname_np(pthread_self(), "wdb-present");
#endif
    pt->q.run(
        [&](PresentRecord& rec, uint64_t seq) {
            ArenaScope arena;
            bool keep = true;
            try {
                keep = process(*pt, rec, seq);
            }
            WDB_RETHROW_FORCED_UNWIND
            catch (const std::exception& ex) {
                log_caught("afr::present_record", ex.what());
                turn_off(*pt->md, OffReason::Internal);
            } catch (...) {
                log_caught("afr::present_record", "unknown exception");
                turn_off(*pt->md, OffReason::Internal);
            }
            // After an exception (process' locks are released by now): the stages wait for the entry's copy-in, the entry
            // is kept for good (its state is not known).
            if (keep) {
                try {
                    settle(rec, true, true);
                }
                WDB_RETHROW_FORCED_UNWIND
                catch (...) {
                    log_caught("afr::present_record", "settle");
                }
            }
            if (keep) set_head(*pt, PresentThread::Head::Idle);
            return keep;
        },
        [&](PresentRecord& rec) { release_record(rec); },
        [&] {
            watchdog_tick(*pt->md);
            pt->q.idle_wake_ns = poll_fences(*pt, 0) ? kPollNs : 0;  // P8: idle, but posts or queued fences to look at
        },
        kWakeNs);
    return nullptr;
}

uint64_t stop_bound_ns(const MDev& md) { return std::min<uint64_t>(2000 * kMs + md.wait_limit_ns, 2 * md.wait_limit_ns); }

// Drains every record that satisfies pred. Logs and counts as P1 section 1.5. `max_ns`: 0 = unbounded (A-only waits).
template <class Pred>
uint32_t drain_impl(MDev& md, Pred&& pred, const char* why, uint64_t max_ns) {
    PresentThread* pt = thread_of(md);
    if (!pt) return 0;
    uint32_t records = 0;
    uint64_t waited = 0;
    pt->draining.fetch_add(1, std::memory_order_acq_rel);
    pt->q.kick();  // a pacing hold ends now (flush)
    const bool ok = pt->q.drain(
        pred, kSliceNs, md.wait_limit_ns, max_ns,
        [&](uint64_t w, uint32_t n) {
            WDB_LOG_WARN("AFR_DRAIN slow why=%s waited_ms=%llu head=%s records=%u", why, u(w / kMs), to_string(head_of(*pt)), n);
        },
        &records, &waited);
    pt->draining.fetch_sub(1, std::memory_order_acq_rel);
    if (!records) return 0;
    Stats& st = stats();
    st.drains.fetch_add(1, std::memory_order_relaxed);
    max_store(st.drain_us_max, waited / 1000);
    if (!ok) {
        WDB_LOG_ERROR("AFR_DRAIN abandoned why=%s waited_ms=%llu head=%s records=%u", why, u(waited / kMs), to_string(head_of(*pt)), records);
        return records;
    }
    WDB_LOG_DEBUG("AFR_DRAIN why=%s records=%u waited_us=%llu", why, records, u(waited / 1000));
    return records;
}

}  // namespace

const char* to_string(PresentThread::Head h) {
    switch (h) {
        case PresentThread::Head::Idle: return "idle";
        case PresentThread::Head::WaitB: return "wait_b";
        case PresentThread::Head::Copy: return "copy";
        case PresentThread::Head::Pace: return "pace";
        case PresentThread::Head::PresentA: return "present_a";
    }
    return "?";
}

AfrSwap* afr_swap(const Wrapped* w) {
    auto* e = w ? static_cast<SwapchainExt*>(w->ext) : nullptr;
    return e ? e->afr : nullptr;
}

// ---- the B-submit watchdog (P1 section 9) ---------------------------------------------------------------------------------------

BWatch::BWatch(MDev& md, bool on) {
    if (!on) return;
    PresentThread* pt = thread_of(md);
    if (!pt) return;
    const uint64_t now = mono_ns();
    for (std::atomic<uint64_t>& s : pt->bwatch) {
        uint64_t expect = 0;
        if (s.compare_exchange_strong(expect, now, std::memory_order_acq_rel)) {
            slot_ = &s;
            return;
        }
    }
    stats().bwatch_full.fetch_add(1, std::memory_order_relaxed);
}
BWatch::~BWatch() {
    if (slot_) slot_->store(0, std::memory_order_release);
}

void watchdog_tick(MDev& md) {
    PresentThread* pt = thread_of(md);
    if (!pt || !md.b_usable()) return;
    uint64_t age = 0;
    uint32_t trips;
    {
        std::lock_guard<std::mutex> lk(pt->wd_mu);
        trips = watchdog_scan(pt->bwatch, pt->tripped, kBWatchSlots, mono_ns(), md.wait_limit_ns, &age);
    }
    if (!trips) return;
    stats().b_submit_watch_trips.fetch_add(trips, std::memory_order_relaxed);
    WDB_LOG_WARN("AFR_B_SUBMIT_BLOCKED dev=D%u age_ms=%llu", dev_index(md), u(age / kMs));
    // b_fail releases the stall gadget, which lets lavapipe execute, which lets Mesa flush the blocked submit.
    (void)fail_b(md, "b submit", "queue", "b_submit_blocked", VK_TIMEOUT, VK_SUCCESS);
}

// ---- thread lifetime ---------------------------------------------------------------------------------------------------------

bool present_thread_start(MDev& md) {
    AfrDev* ad = md.afr;
    if (!ad) return false;
    std::lock_guard<std::mutex> lk(ad->pt_mu);
    if (ad->pt.load(std::memory_order_acquire)) return true;
    auto* pt = new (std::nothrow) PresentThread(&md);
    if (!pt) return false;
    pt->q.mark_started();
    ad->pt.store(pt, std::memory_order_release);  // before the thread runs: BWatch and drains see it
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, kStackBytes);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_t th;
    int rc;
    {
        BlockAllSignals block;  // the thread is born with process-directed signals blocked (common/sigblock.h)
        rc = pthread_create(&th, &attr, &thread_main, pt);
    }
    pthread_attr_destroy(&attr);
    if (rc != 0) {
        ad->pt.store(nullptr, std::memory_order_release);
        WDB_LOG_WARN("AFR_PRESENT_THREAD dev=D%u state=start_failed errno=%d", dev_index(md), rc);
        delete pt;
        return false;
    }
    WDB_LOG_INFO("AFR_PRESENT_THREAD dev=D%u state=started depth=%u", dev_index(md), ad->opt.depth);
    return true;
}

void present_thread_kick(MDev& md) {
    if (PresentThread* pt = thread_of(md)) pt->q.kick();
}

uint32_t records_queued(const MDev& md) {
    PresentThread* pt = thread_of(md);
    return pt ? pt->q.size_now.load(std::memory_order_acquire) : 0;
}

bool present_thread_running(const MDev& md) { return thread_of(md) != nullptr; }

void before_device_destroy(MDev& md) {
    PresentThread* pt = thread_of(md);
    if (!pt) return;
    const uint64_t t0 = mono_ns();
    const uint64_t bound = stop_bound_ns(md);
    drain_impl(md, [](uint64_t, const uint64_t*, uint32_t) { return true; }, "device_destroy", bound);
    // Stop: drain what is left, then exit. Past half the bound the thread stops waiting for B (stop_hard) and releases what
    // is left without A or B calls; a thread still inside an A call after the whole bound is abandoned (critique 8).
    bool ok = pt->q.stop_and_wait(bound / 2);
    if (!ok) {
        pt->stop_hard.store(true, std::memory_order_release);
        pt->q.kick();
        std::unique_lock<std::mutex> lk(pt->q.mu);
        ok = pt->q.cv_done.wait_for(lk, std::chrono::nanoseconds(bound / 2), [&] { return pt->q.exited.load(std::memory_order_acquire); });
    }
    const uint64_t waited = mono_ns() - t0;
    if (!ok) {
        pt->abandoned.store(true, std::memory_order_release);
        WDB_LOG_WARN("AFR_PRESENT_THREAD dev=D%u state=stuck head=%s waited_ms=%llu", dev_index(md), to_string(head_of(*pt)), u(waited / kMs));
        return;
    }
    uint32_t left;
    {
        std::lock_guard<std::mutex> lk(pt->q.mu);
        left = pt->q.fifo.size();
    }
    WDB_LOG_INFO("AFR_PRESENT_THREAD dev=D%u state=stopped records_left=%u waited_ms=%llu", dev_index(md), left, u(waited / kMs));
}

bool present_thread_stuck(const MDev& md) {
    PresentThread* pt = thread_of(md);
    return pt && pt->abandoned.load(std::memory_order_acquire);
}

void present_thread_free(MDev& md) {
    PresentThread* pt = thread_of(md);
    // exited is the thread's last write to the object (under the queue mutex, which the stop wait then took): nothing of
    // the thread touches it after. A thread that never exited (abandoned, or never stopped) keeps it.
    if (!pt || pt->abandoned.load(std::memory_order_acquire) || !pt->q.exited.load(std::memory_order_acquire)) return;
    md.afr->pt.store(nullptr, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(pt->q.mu);  // the thread's final unlock of the queue mutex is behind us
    }
    delete pt;
}

// ---- drains -----------------------------------------------------------------------------------------------------------------

void drain_swapchain(MDev& md, Wrapped* sw, const char* why) {
    const uint64_t key = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(sw));
    drain_impl(
        md,
        [key](uint64_t, const uint64_t* k, uint32_t n) {
            for (uint32_t i = 0; i < n; ++i)
                if (k[i] == key) return true;
            return false;
        },
        why, 0);
}

void drain_queue(MDev& md, VkQueue queue, const char* why) {
    PresentThread* pt = thread_of(md);
    if (!pt) return;
    // The predicate runs under the queue mutex, where the payload of a queued record is stable.
    drain_impl(md, [pt, queue](uint64_t seq, const uint64_t*, uint32_t) { return pt->q.rec[seq % kMaxRecords].queue == queue; }, why, 0);
}

void drain_all(MDev& md, const char* why) { drain_impl(md, [](uint64_t, const uint64_t*, uint32_t) { return true; }, why, 0); }

void drain_for_destroy(MDev& md, const char* why) {
    PresentThread* pt = thread_of(md);
    if (!destroy_needs_drain(pt != nullptr, pt ? pt->q.size_now.load(std::memory_order_acquire) : 0)) return;
    if (drain_impl(md, [](uint64_t, const uint64_t*, uint32_t) { return true; }, why, 0)) stats().drains_destroy.fetch_add(1, std::memory_order_relaxed);
}

void drain_present(MDev& md, const VkPresentInfoKHR* app, const char* why) {
    uint64_t keys[kMaxHand];
    const uint32_t n = std::min(app->swapchainCount, kMaxHand);
    for (uint32_t i = 0; i < n; ++i) keys[i] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(checked(app->pSwapchains[i])));
    if (app->swapchainCount > kMaxHand) {  // more than a record holds: every record
        drain_all(md, why);
        return;
    }
    drain_impl(
        md,
        [&](uint64_t, const uint64_t* k, uint32_t kn) {
            for (uint32_t i = 0; i < kn; ++i)
                for (uint32_t j = 0; j < n; ++j)
                    if (k[i] == keys[j]) return true;
            return false;
        },
        why, 0);
}

// ---- the application's present ----------------------------------------------------------------------------------------------

PresentPath plan_app_present(MDev& md, const QueueEntry& qe, const VkPresentInfoKHR* app, uint8_t owner) {
    AfrDev& ad = *md.afr;
    PresentThread* pt = thread_of(md);
    const uint32_t n = app->swapchainCount;
    VkStructureType bad = VK_STRUCTURE_TYPE_MAX_ENUM;
    const bool pnext_ok = pnext_deferrable(app->pNext, n, &bad);
    ScView sv[kMaxHand];
    bool deferral = false;
    if (pt) {
        std::lock_guard<std::mutex> lk(pt->q.mu);
        deferral = pt->q.alive.load(std::memory_order_acquire) && !pt->q.stop && !ad.a_lost.load(std::memory_order_acquire);
        for (uint32_t i = 0; i < n && i < kMaxHand; ++i) {
            AfrSwap* s = afr_swap(checked(app->pSwapchains[i]));
            if (!s) continue;
            sv[i].afr = true;
            sv[i].made = s->made && !s->released && app->pImageIndices[i] < s->sem.size();
            sv[i].depth = s->depth;
            sv[i].queued = s->queued.load(std::memory_order_acquire);
            sv[i].dead = s->report.has_pending && ends_swapchain(s->report.pending);
        }
    }
    if (n > kMaxHand) {  // the plan's own rule, without reading past sv[]
        bool queued = false;
        for (uint32_t i = 0; i < kMaxHand; ++i) queued = queued || sv[i].queued;
        if (pt) {
            for (uint32_t i = kMaxHand; i < n; ++i)
                if (AfrSwap* s = afr_swap(checked(app->pSwapchains[i]))) queued = queued || s->queued.load(std::memory_order_acquire);
        }
        return deferral && queued ? PresentPath::DrainThenStage2a : PresentPath::Stage2a;
    }
    if (deferral && !pnext_ok) {
        Stats& st = stats();
        st.presents_not_deferrable.fetch_add(1, std::memory_order_relaxed);
        const uint32_t prev = st.not_deferrable_stype.exchange(static_cast<uint32_t>(bad), std::memory_order_relaxed);
        if (prev != static_cast<uint32_t>(bad)) WDB_LOG_WARN("AFR_PRESENT pnext_not_deferrable stype=%u", static_cast<uint32_t>(bad));
    }
    return plan_present(deferral, owner, md.b_usable(), qe.b != VK_NULL_HANDLE, pnext_ok, sv, n);
}

VkResult finish_inline(MDev& md, PresentPath path, const VkPresentInfoKHR* app, VkResult r, uint64_t t_call_ns, uint8_t owner, const InlinePace& ip) {
    AfrDev& ad = *md.afr;
    Stats& st = stats();
    (path == PresentPath::Inline ? st.presents_inline : st.presents_stage2a).fetch_add(1, std::memory_order_relaxed);
    const uint64_t frame = ad.frame.load(std::memory_order_relaxed) - 1;  // end_present already moved the clock
    const VkResult hooked = result_hook(ad, frame, r);
    if (hooked != r && app->pResults)
        for (uint32_t i = 0; i < app->swapchainCount; ++i) app->pResults[i] = hooked;
    r = hooked;
    VkResult out = r;
    PresentThread* pt = thread_of(md);
    Late late[kMaxHand];
    uint32_t nl = 0;
    if (pt && app->swapchainCount <= kMaxHand) {
        // A's result goes to the application now; a result still pending from an earlier deferred present goes with it.
        std::lock_guard<std::mutex> lk(pt->q.mu);
        for (uint32_t i = 0; i < app->swapchainCount; ++i) {
            AfrSwap* s = afr_swap(checked(app->pSwapchains[i]));
            if (!s) continue;
            const VkResult real = app->pResults ? app->pResults[i] : r;
            const VkResult old = s->report.has_pending ? deliver_for_present(*s, late, &nl) : VK_SUCCESS;
            s->report.last = real;
            const VkResult mine = worse(real, old);
            if (app->pResults) app->pResults[i] = mine;
            out = worse(out, mine);
        }
    }
    log_late(late, nl, "present", frame);
    const uint64_t now = mono_ns();
    if (pt && log::enabled(log::Level::Debug)) {  // no present thread (exec=both at depth 0): Stage 2a's lines only (F14)
        const Wrapped* w0 = app->swapchainCount ? checked(app->pSwapchains[0]) : nullptr;
        WDB_LOG_DEBUG("AFR_PRESENT frame=%llu seq=0 owner=%s kind=%s nsc=%u sc=0x%llx idx=%u queued=0 call_us=%llu wait_b_us=0 copy_us=0 present_us=0 "
                      "release_lat_us=%llu result=%s reported=%s",
                      u(frame), owner ? "b" : "a", path == PresentPath::Inline ? "inline" : "stage2a", app->swapchainCount,
                      u(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(w0))), app->swapchainCount ? app->pImageIndices[0] : 0,
                      u((now - t_call_ns) / 1000), u((now - t_call_ns) / 1000), res_name(r), res_name(out));
    }
    if (pt) st.release_lat.record(now - t_call_ns);
    // The pacer (D7): an inline A frame is recorded, never held (DECISIONS 20; its ready time is unknown); a depth-0 B frame
    // brings B's ready time and, when B was still working at the first look, a service sample (P7 critique 6).
    const uint64_t t_release = ip.t_release ? ip.t_release : now;
    // P8 (integration note 4.2): the same release, as frame age. An inline A frame is `unready` (its image is not known
    // complete); a depth-0 B frame brings its fence and host step, and the gate learns B's completion.
    lat::FrameTimes lt;
    lt.frame = frame;
    lt.owner = ip.handed ? 1 : 0;
    lt.t_start = ip.t_start;
    lt.t_kick = ip.t_kick;
    lt.t_call = t_call_ns;
    lt.t_head = t_call_ns;
    lt.t_release = t_release;
    lt.t_present_ret = ip.t_present_ret;
    lt.gate_ns = ip.gate_ns;
    lt.inline_present = true;
    lt.a_work = ip.a_work;
    if (ip.handed) {
        lt.t_gpu_done = ip.t_done ? ip.t_done : ip.t_ready;
        lt.gpu_done_exact = ip.sample_ok;
        lt.t_xfer_start = ip.t_xfer_start;
        lt.t_xfer_done = ip.t_xfer_done;
        lat_gpu_done(md, frame, 1, lt.t_gpu_done, ip.sample_ok);
    }
    if (ip.handed) pace_inline(md, pace::FrameIn{frame, 1, t_call_ns, ip.t_kick, ip.t_ready, true, ip.sample_ok}, t_release, &lt);
    else pace_inline(md, pace::FrameIn{frame, 0, t_call_ns, ip.t_kick, t_release, false, false}, t_release, &lt);
    return out;
}

DeferResult defer_present(MDev& md, const QueueEntry& qe, VkQueue queue, const VkPresentInfoKHR* app, const VkPresentInfoKHR* a, PresentPath path,
                          uint64_t t_call_ns, uint64_t t_kick_ns, uint64_t t_start_ns, uint64_t gate_ns) {
    DeferResult out;
    AfrDev& ad = *md.afr;
    PresentThread* pt = thread_of(md);
    Stats& st = stats();
    const uint32_t n = app->swapchainCount;  // <= kMaxHand: plan_present said so
    if (!pt || n > kMaxHand) {
        out.fallback = true;
        return out;
    }
    AfrSwap* as[kMaxHand];
    uint64_t keys[kMaxHand];
    for (uint32_t i = 0; i < n; ++i) {
        Wrapped* w = checked(app->pSwapchains[i]);
        as[i] = afr_swap(w);
        keys[i] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(w));
    }
    const uint64_t frame = ad.frame.load(std::memory_order_relaxed);
    const uint8_t owner = ad.owner.load(std::memory_order_acquire);
    RecKind kind = path == PresentPath::DeferB ? RecKind::B : RecKind::A;
    const char* stale_reason = nullptr;
    bool app_blocked = ad.app_blocked.exchange(0, std::memory_order_acq_rel) != 0;  // D3: an acquire waited since the last present

    // ---- 1. headroom (P1 section 1.5) -------------------------------------------------------------------------------------------
    {
        std::unique_lock<std::mutex> lk(pt->q.mu);
        uint64_t waited = 0;
        const RecordQueue::Room room = pt->q.wait_room(
            lk,
            [&] {
                if (pt->q.fifo.full()) return true;
                for (uint32_t i = 0; i < n; ++i)
                    if (as[i]->queued.load(std::memory_order_acquire) >= as[i]->depth) return true;
                return false;
            },
            md.wait_limit_ns + 1000 * kMs, kSliceNs,
            [&](uint64_t w) { WDB_LOG_WARN("AFR_PRESENT blocked_ms=%llu head=%s frame=%llu", u(w / kMs), to_string(head_of(*pt)), u(frame)); }, &waited);
        if (waited) {
            st.present_blocked.fetch_add(1, std::memory_order_relaxed);
            max_store(st.present_blocked_us_max, waited / 1000);
            app_blocked = true;
        }
        if (room == RecordQueue::Room::Gone) {
            out.fallback = true;
            return out;
        }
        if (room == RecordQueue::Room::Overflow) {
            st.depth_overflow.fetch_add(1, std::memory_order_relaxed);
            for (uint32_t i = 0; i < n; ++i)
                if (as[i]->queued.load() >= as[i]->depth && !as[i]->overflow_warned) {
                    as[i]->overflow_warned = true;
                    lk.unlock();
                    WDB_LOG_WARN("AFR_PRESENT depth_overflow sc=0x%llx queued=%u depth=%u", u(keys[i]), as[i]->queued.load(), as[i]->depth);
                    lk.lock();
                }
        }
    }

    // ---- 2. ring entry -----------------------------------------------------------------------------------------------------------------
    const char* step = nullptr;
    VkResult r = VK_SUCCESS;
    HandoverDev* ho = handover_dev(md);
    Slot* sl = ho ? present_slot(md, *ho, qe.family, &step, &r) : nullptr;
    RingEntry* e = sl ? claim_ring(md, *ho, *sl, &step, &r) : nullptr;
    if (!e) {
        WDB_LOG_WARN("AFR_HANDOVER fail step=%s vk=%s family=%u", step ? step : "no_handover_objects", res_name(r), qe.family);
        st.handover_fail.fetch_add(1, std::memory_order_relaxed);
        turn_off(md, OffReason::HandoverFail);
        out.fallback = true;
        return out;
    }

    // ---- 3. stage slots (B frames) -----------------------------------------------------------------------------------------------------
    uint8_t handed[kMaxHand] = {}, stage[kMaxHand] = {};
    auto release_claimed = [&] {
        std::lock_guard<std::mutex> lk(ho->mu);
        for (uint32_t i = 0; i < n; ++i)
            if (handed[i]) as[i]->stage[stage[i]].owner = 0;
    };
    if (kind == RecKind::B) {
        uint32_t nh = 0, missing = 0;
        for (uint32_t i = 0; i < n && kind == RecKind::B; ++i) {
            AfrSwap& s = *as[i];
            const bool family_ok =
                s.sharing != VK_SHARING_MODE_CONCURRENT || std::find(s.families.begin(), s.families.end(), qe.family) != s.families.end();
            if (!s.made || app->pImageIndices[i] >= s.proxy.size() || !family_ok) {
                ++missing;
                continue;
            }
            uint32_t k = 0;
            VkResult rs = VK_SUCCESS;
            if (!claim_stage(md, *ho, s, frame + 1, &k, &rs)) {
                if (rs != VK_SUCCESS) {
                    WDB_LOG_WARN("AFR_HANDOVER fail step=stage_previous_copy_in vk=%s", res_name(rs));
                    st.handover_fail.fetch_add(1, std::memory_order_relaxed);
                    turn_off(md, OffReason::HandoverFail);
                }
                kind = RecKind::Stale;  // never share a stage slot with a queued record (critique 3)
                stale_reason = rs != VK_SUCCESS ? "stage" : "overflow";
                break;
            }
            handed[i] = 1;
            stage[i] = static_cast<uint8_t>(k);
            ++nh;
        }
        if (kind == RecKind::B && missing && ad.opt.exec == Exec::Owner) {
            // As Stage 2a: a presented swapchain that cannot be handed over ends AFR (one bad frame, A11).
            WDB_LOG_WARN("AFR_HANDOVER fail step=swapchain_not_handed_over swapchains=%u handed=%u family=%u", n, nh, qe.family);
            st.handover_fail.fetch_add(1, std::memory_order_relaxed);
            turn_off(md, OffReason::HandoverFail);
            kind = RecKind::A;
        }
        if (kind != RecKind::B || !nh) {
            release_claimed();
            for (uint32_t i = 0; i < n; ++i) handed[i] = 0;
            if (kind == RecKind::B) kind = RecKind::A;
        }
    }
    bool verify = false;
    if (kind == RecKind::B && ad.opt.verify && ad.opt.exec == Exec::Both) {
        verify = true;
        for (uint32_t i = 0; i < n; ++i) verify = verify && (!handed[i] || as[i]->stage[stage[i]].sv.buf);
    }

    // ---- 4. the forward submit on A: consumes the application's semaphores, signals fwd (P1.c) ----------------------------------------------
    const VkuDeviceDispatchTable& ta = *md.tab[0];
    const uint32_t nw = a->waitSemaphoreCount;
    VkPipelineStageFlags stages[16];
    VkPipelineStageFlags* stp = nw <= 16 ? stages : thread_arena().alloc_array<VkPipelineStageFlags>(nw);
    if (!stp) r = VK_ERROR_OUT_OF_HOST_MEMORY;
    for (uint32_t i = 0; stp && i < nw; ++i) stp[i] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    bool forwarded = false;
    if (r == VK_SUCCESS) {
        const AqGuard aq(qe);
        if (verify) {
            VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
            r = ta.BeginCommandBuffer(e->a_verify, &bi);
            for (uint32_t i = 0; r == VK_SUCCESS && i < n; ++i)
                if (handed[i]) cmd_verify_copy(ta, e->a_verify, *as[i], app->pImageIndices[i], stage[i]);
            if (r == VK_SUCCESS) r = ta.EndCommandBuffer(e->a_verify);
        }
        if (r == VK_SUCCESS) r = ta.ResetFences(md.dev[0], 1, &e->a_ffence);
        if (r == VK_SUCCESS) {
            VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, nw, nw ? a->pWaitSemaphores : nullptr, nw ? stp : nullptr, verify ? 1u : 0u,
                            verify ? &e->a_verify : nullptr, 1, &e->fwd};
            r = ta.QueueSubmit(queue, 1, &si, e->a_ffence);
            if (btrace::on()) btrace::layer_submit(md, 0, queue, "pt_forward", 1, &si, r);
            forwarded = r == VK_SUCCESS;
        }
    }
    if (!forwarded) {
        // Nothing was consumed (critique 5): the entry and the slots go back, the present drains and takes Stage 2a.
        WDB_LOG_WARN("AFR_HANDOVER fail step=forward_submit vk=%s", res_name(note_a_result(md, "vkQueueSubmit (afr forward)", r)));
        release_claimed();
        unclaim_ring(*ho, *e);
        st.handover_fail.fetch_add(1, std::memory_order_relaxed);
        turn_off(md, OffReason::HandoverFail);
        out.fallback = true;
        return out;
    }
    e->a_ffence_idle = false;
    for (uint32_t i = 0; i < nw; ++i)
        if (Wrapped* w = checked(app->pWaitSemaphores[i]); w && !(wflags(w) & kFlagTimeline)) wr_and_not(w, sync::bit(0));

    // ---- 5. B's copy-out, behind the application's semaphores that are pending on B -------------------------------------------------------
    bool b_submitted = false;
    if (kind == RecKind::B) {
        const char* fail_step = nullptr;
        VkResult rb = VK_SUCCESS;
        if (!e->b_out || !e->b_fence) {
            fail_step = "ring_no_b_objects";
        } else if (!md.b_usable()) {
            stale_reason = "b_out_of_use";
        } else {
            {
                const BSanctioned bs;  // gated above
                const VkuDeviceDispatchTable& tb = *dtab(&md, 1);
                VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
                rb = tb.BeginCommandBuffer(e->b_out, &bi);
                // AFR.md 12.9: the first timestamp is written when all earlier work on B's queue is complete (B's rendering of
                // the frame), the second after the copy-out.
                e->b_ts_written = rb == VK_SUCCESS && e->b_ts;
                if (e->b_ts_written) {
                    tb.CmdResetQueryPool(e->b_out, e->b_ts, 0, 2);
                    tb.CmdWriteTimestamp(e->b_out, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, e->b_ts, 0);
                }
                bool recorded = true;
                for (uint32_t i = 0; rb == VK_SUCCESS && recorded && i < n; ++i)
                    if (handed[i]) recorded = transport_record_out(md, tb, e->b_out, qe.family, *as[i], app->pImageIndices[i], stage[i]);
                if (e->b_ts_written) tb.CmdWriteTimestamp(e->b_out, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, e->b_ts, 1);
                if (rb == VK_SUCCESS) rb = tb.EndCommandBuffer(e->b_out);
                if (!recorded) fail_step = "copy_out_slot";  // the transport refused the slot (AFR_XFER_MISUSE): not B's fault
            }
            if (!fail_step && rb != VK_SUCCESS) fail_step = "copy_out_record";
            VkSemaphore bw[16];
            VkSemaphore* bwp = nw <= 16 ? bw : thread_arena().alloc_array<VkSemaphore>(nw);
            if (!fail_step && !bwp) {
                fail_step = "host_memory";
                rb = VK_ERROR_OUT_OF_HOST_MEMORY;
            }
            if (!fail_step) {
                std::unique_lock<wdb::UTimedMutex> qlk;
                if (b_queue_lock(md, qe.b, &qlk) && md.b_usable()) {  // declared failed meanwhile: the idle probe may be behind us
                    const BSanctioned bs;
                    if (e->b_signalled) rb = dtab(&md, 1)->ResetFences(md.dev[1], 1, &e->b_fence);
                    if (rb == VK_SUCCESS) {
                        e->b_signalled = false;
                        uint32_t nb = 0;
                        for (uint32_t i = 0; i < nw; ++i) {
                            Wrapped* w = checked(app->pWaitSemaphores[i]);
                            if (!w || (wflags(w) & kFlagTimeline) || !(w->mask & kMaskB) || !sync::needs_b_consume(wr_bits(w))) continue;
                            wr_and_not(w, sync::bit(1));  // consumed on B by this submit
                            bwp[nb++] = handle_from<VkSemaphore>(w->real[1]);
                        }
                        VkCommandBuffer cbs[2] = {test_stall_handover(md, qe), e->b_out};  // [0]: WDB_TEST_B_STALL=handover, else null
                        const uint32_t first = cbs[0] ? 0 : 1;
                        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, nb, bwp, nb ? stp : nullptr, 2 - first, cbs + first, 0, nullptr};
                        const BWatch watch(md);
                        rb = dtab(&md, 1)->QueueSubmit(qe.b, 1, &si, e->b_fence);
                        if (btrace::on()) btrace::layer_submit(md, 1, qe.b, "pt_copy_out", 1, &si, rb);
                        b_submitted = rb == VK_SUCCESS;
                    }
                    if (!b_submitted) fail_step = "copy_out";
                } else {
                    stale_reason = "b_out_of_use";
                }
            }
        }
        if (fail_step) {
            char obj[48];
            std::snprintf(obj, sizeof obj, "queue:0x%llx", u(handle_bits(qe.b)));
            WDB_LOG_WARN("AFR_HANDOVER fail step=%s vk=%s", fail_step, res_name(rb));
            st.handover_fail.fetch_add(1, std::memory_order_relaxed);
            turn_off(md, OffReason::HandoverFail);  // before D1, so that AFR_OFF names the handover
            if (rb != VK_SUCCESS) (void)fail_b(md, "afr present copy-out", obj, "b_error", rb, VK_SUCCESS);
            stale_reason = "copy_out";
        }
        if (!b_submitted) {
            turn_off(md, OffReason::BDegraded);  // no-op when the failure above turned it off already
            kind = RecKind::Stale;  // fwd is signalled already: the record is still queued and shown stale (P1.f)
        }
    }
    // Ruling 28: an A record of a frame whose render work A skipped (B rendered it, or began to, and AFR stopped since, or a
    // presented swapchain could not be handed over) is shown with its image put into PRESENT_SRC_KHR (Stale), never UNDEFINED.
    if (kind == RecKind::A && ad.opt.exec == Exec::Owner && frame_a_skipped(md) && !ad.opt.test_stale_off) {
        kind = RecKind::Stale;
        stale_reason = owner ? "handover_failed" : "a_skipped";
    }
    if (kind == RecKind::Stale) {
        release_claimed();
        for (uint32_t i = 0; i < n; ++i) handed[i] = 0;
        if (!stale_reason) stale_reason = "overflow";
    }

    // P9 (DECISIONS 22): the record's copy-in and real present go to the layer's own queue when every swapchain can use it.
    bool own_ok = true;
    for (uint32_t i = 0; i < n; ++i) own_ok = own_ok && as[i]->own_ok;
    if (md.own.family != sl->family && !e->o_in) own_ok = false;  // the entry has no copy-in buffer of the own family (ring_entry_make)
    const bool own = ownq::use_own(ad.own_on, own_ok, queue == md.own.q, ad.opt.test_own_same_family);
    if (ad.own_on && !own) st.own_fallbacks.fetch_add(1, std::memory_order_relaxed);

    // ---- 7. enqueue, 8. what the application gets ---------------------------------------------------------------------------------------
    Late late[kMaxHand];
    uint32_t nl = 0;
    VkResult res = VK_SUCCESS;
    uint32_t size_after = 0;
    // Queued before the push, outside the queue mutex: that mutex is a leaf, and HandoverDev::mu is held by paths that end
    // in turn_off -> present_thread_kick (Stage 2a's handover, retire_after_present). The present thread cannot see the
    // entry before the push, so the early state change is invisible to it.
    {
        std::lock_guard<std::mutex> hl(ho->mu);
        e->state = RingEntry::Queued;
    }
    {
        std::unique_lock<std::mutex> lk(pt->q.mu);
        if (pt->q.fifo.full()) {  // another application thread took the room meanwhile: the head is in an A call (invariant 8)
            uint64_t waited = 0;
            (void)pt->q.wait_room(lk, [&] { return pt->q.fifo.full(); }, md.wait_limit_ns, kSliceNs,
                                  [&](uint64_t w) { WDB_LOG_WARN("AFR_PRESENT blocked_ms=%llu head=%s frame=%llu", u(w / kMs), to_string(head_of(*pt)), u(frame)); },
                                  &waited);
        }
        if (!pt->q.fifo.full()) {
            PresentRecord& rec = pt->q.next_rec();
            rec = PresentRecord{};
            rec.frame = frame;
            rec.owner = owner;
            rec.kind = kind;
            rec.stale_reason = stale_reason;
            rec.queue = queue;
            rec.qe = qe;
            rec.slot = sl;
            rec.ring = e;
            rec.n = n;
            for (uint32_t i = 0; i < n; ++i) {
                rec.sc[i] = as[i]->real;
                rec.idx[i] = app->pImageIndices[i];
                rec.as[i] = as[i];
                rec.key[i] = keys[i];
                rec.handed[i] = handed[i];
                rec.stage[i] = stage[i];
            }
            copy_regions(rec, a->pNext);
            rec.verify = verify;
            for (uint32_t i = 0; i < n; ++i) rec.res[i] = VK_SUCCESS;
            rec.b_submitted = b_submitted;
            rec.t_call_ns = t_call_ns;
            rec.t_kick_ns = t_kick_ns;
            screen_rt::app_times(md, app, &rec.t_app_start_ns, &rec.t_app_acq_ns);  // ruling 59 (0 without WDB_AFR_SCREEN), per swapchain
            rec.t_start_ns = t_start_ns;
            rec.gate_ns = gate_ns;
            rec.app_blocked = app_blocked;
            rec.own = own;
            rec.t_enq_ns = mono_ns();
            rec.diag_at_enq_ns = diag_clock(pt->diag, rec.t_enq_ns);
            rec.queued_at_enq = pt->q.fifo.size() + 1;
            for (uint32_t i = 0; i < n; ++i) {
                as[i]->queued.fetch_add(1, std::memory_order_acq_rel);
                const VkResult ri = deliver_for_present(*as[i], late, &nl);
                if (app->pResults) app->pResults[i] = ri;
                res = i ? worse(res, ri) : ri;
            }
            rec.reported = res;
            rec.seq = pt->q.push(keys, n);
            size_after = pt->q.fifo.size();
        }
    }
    if (!size_after) {
        // The thread is gone (device destroy) and the FIFO full: nothing will present this frame. Not reachable while the
        // device lives; the entry stays Claimed (leaked with the device).
        WDB_LOG_ERROR("AFR_PRESENT dropped frame=%llu (the present thread is gone)", u(frame));
        {
            std::lock_guard<std::mutex> hl(ho->mu);
            e->state = RingEntry::Claimed;
        }
        release_claimed();
        out.res = VK_SUCCESS;
        return out;
    }
    st.depth_hist[std::min<uint32_t>(size_after, 4) - 1].fetch_add(1, std::memory_order_relaxed);
    (kind == RecKind::B ? st.presents_deferred_b : st.presents_deferred_a).fetch_add(1, std::memory_order_relaxed);
    if (kind != RecKind::B) WDB_LOG_DEBUG("AFR_FRAME frame=%llu owner=a", u(frame));
    log_late(late, nl, "present", frame);
    out.b_frame = kind == RecKind::B;
    if (md.lost() || ad.a_lost.load(std::memory_order_acquire)) res = VK_ERROR_DEVICE_LOST;  // WDB_B_FAIL=lost (D1), or A lost
    out.res = res;
    return out;
}

// ---- the application's acquire (P1 section 1.6) ---------------------------------------------------------------------------------

bool acquire_afr(MDev& md, Wrapped* sw, uint64_t timeout, AcquireCall call, void* ctx, VkResult* out) {
    AfrDev* ad = md.afr;
    AfrSwap* s = afr_swap(sw);
    if (!ad || !s) return false;
    if (ad->a_lost.load(std::memory_order_acquire)) {
        *out = VK_ERROR_DEVICE_LOST;
        return true;
    }
    PresentThread* pt = thread_of(md);
    if (!pt) return false;
    const uint64_t frame_now = ad->frame.load(std::memory_order_relaxed);
    Stats& st = stats();
    {
        Late l;
        VkResult r;
        {
            std::lock_guard<std::mutex> lk(pt->q.mu);
            l = Late{s->app, s->pending_frame, s->report.pending};
            r = report_for_acquire(s->report);
        }
        if (r != VK_SUCCESS) {  // a late error that ends the swapchain: no A call, semaphore and fence untouched
            st.acquire_late_errors.fetch_add(1, std::memory_order_relaxed);
            log_late(&l, 1, "acquire", frame_now);
            *out = r;
            return true;
        }
    }
    const uint64_t t0 = mono_ns();
    const uint64_t deadline = timeout == UINT64_MAX ? UINT64_MAX : sync::add_sat(t0, timeout);
    VkResult r;
    bool polled = false;
    for (;;) {
        {
            std::lock_guard<std::mutex> lk(s->sc_mu);
            if (s->queued.load(std::memory_order_acquire) == 0) {
                // Nothing queued: the present thread cannot need sc_mu while this blocks (the application cannot present the
                // swapchain while it acquires on it).
                const uint64_t now = mono_ns();
                r = call(ctx, deadline == UINT64_MAX ? UINT64_MAX : (now >= deadline ? 0 : deadline - now));
                break;
            }
            if (!polled) {
                polled = true;
                st.acquire_poll_path.fetch_add(1, std::memory_order_relaxed);
            }
            r = call(ctx, 0);
        }
        if (r != VK_NOT_READY && r != VK_TIMEOUT) break;
        const uint64_t now = mono_ns();
        if (now >= deadline) {
            r = timeout == 0 ? VK_NOT_READY : VK_TIMEOUT;
            break;
        }
        st.acquire_polls.fetch_add(1, std::memory_order_relaxed);
        ad->app_blocked.store(1, std::memory_order_relaxed);  // D3: the application waits for the display or the depth bound
        std::unique_lock<std::mutex> lk(pt->q.mu);
        pt->q.cv_done.wait_for(lk, std::chrono::nanoseconds(std::min<uint64_t>(2 * kMs, deadline - now)));
    }
    Late l;
    bool late = false;
    {
        std::lock_guard<std::mutex> lk(pt->q.mu);
        const VkResult merged = acquire_merge(s->report, r);
        if (merged != r) {
            late = true;
            l = Late{s->app, s->pending_frame, merged};
        }
        r = merged;
    }
    if (late) log_late(&l, 1, "acquire", frame_now);
    *out = r;
    return true;
}

}  // namespace wdb::mirror::afr
