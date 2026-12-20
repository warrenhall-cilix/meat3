// AFR true completion times (WDB_AFR_TRUE_DONE, docs/AFR.md section 19.4), the runtime half (afr_truedone_rt.h).
//
// Objects (made at device creation when the knob is on and the device has a pacer, never on the present path): per device of
// the pair a pool of kSlots fences of the layer's own (created unsignalled) and one watcher thread. The application thread, at
// the start of its afr present, takes a free fence (an atomic claim, no lock), submits an EMPTY batch with it on the queue of
// the device that owns the frame (A: under the queue's aq; B: under its bq lock, B gated) and queues a job for that device's
// watcher. The watcher waits for the fence (20 ms slices, so a stop is seen), stamps mono_ns(), resets the fence and frees
// the slot. Only the watcher waits on, resets or frees a pool fence after its submit, and nothing else in the layer ever
// sees these fences, so no fence is reset or destroyed under a waiter: the pool goes at device_destroying, after the
// watchers were joined (stop, at before_device_destroy) and after B's drain. A full pool or a failed submit is counted
// (td_miss_*) and leaves that frame without a stamp.
// Review F10: the batch goes to the queue of the owner device's last submit that carried render work (on_submit, from the submit
// hook), when that is not the present's queue (td_render_q): an empty batch on the present queue alone completes when that queue's
// work does, before the frame's rendering on another queue. A render queue the layer cannot submit to on the owner device (no
// matching B queue) leaves the frame unstamped (td_other_queue).
// Review F7: the render queue is noted after the submit returned and is this frame's only (cleared at the present: a frame with no
// render submit fences the present queue). A frame whose render work went to more than one queue (graphics, then async compute)
// is left unstamped too (td_other_queue): one empty batch cannot stand for the last of several queues.
//
// Cost when on (both devices): one vkQueueSubmit of an empty batch per frame on the owner's queue in the application's
// present call, one condition-variable signal, two threads that sleep in vkWaitForFences, one leaf mutex per stamp. Off (the
// default): device_created returns at the knob; every hook is one pointer test.
#include "layer/mirror/afr_truedone_rt.h"

#include <pthread.h>

#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <new>

#include "common/log.h"
#include "common/sigblock.h"
#include "layer/mirror/afr.h"
#include "layer/mirror/afr_truedone.h"
#include "layer/mirror/runtime.h"
#include "layer/mirror/state.h"

namespace wdb::mirror::afr::td {
namespace {

constexpr uint32_t kSlots = 8;                 // frames in flight per device: depth 3 + the application's own lead, with room
constexpr uint64_t kWaitStepNs = 20'000'000;   // one vkWaitForFences call (a stop is seen within one)
constexpr uint64_t kDestroyWaitNs = 100'000'000;  // destroy: the longest wait for a fence still in a pending empty submit

struct Job {
    uint32_t slot = 0;
    Done d;
};

struct Watcher {
    Dev* dev = nullptr;
    uint32_t d = 0;  // 0 = A, 1 = B
    VkFence fence[kSlots] = {};
    std::atomic<uint8_t> busy[kSlots] = {};  // 0 free (unsignalled, in no submit); 1 claimed / submitted / being waited for
    std::atomic<uint32_t> next{0};           // where the next claim starts looking
    std::mutex mu;                           // the job queue (a leaf)
    std::condition_variable cv;
    Job q[kSlots];
    uint32_t head = 0, count = 0;
    bool stop = false;
    pthread_t th{};
    bool th_ok = false;
};

}  // namespace

struct Dev {
    MDev* md = nullptr;
    Watcher w[2];
    std::atomic<VkQueue> render_q[2] = {};  // review F10: the application queue of the frame's last render submit per device
    std::atomic<uint8_t> render_multi[2] = {};  // review F7: this frame's render submits went to more than one queue (cleared at
                                                // each present of that device's frame, as render_q)
    std::mutex mu;  // Stats (a leaf: no Vulkan call, no log, no other lock while held)
    Stats stats;
};

namespace {

uint32_t dev_index(const MDev& md) { return md.data ? md.data->index : 0; }

// The watcher's calls on its device. B: only while B is in use, in a sanctioned scope.
VkResult wait_fence(MDev& md, uint32_t d, VkFence f, uint64_t ns) {
    if (d == 0) return md.tab[0]->WaitForFences(md.dev[0], 1, &f, VK_TRUE, ns);
    if (!md.b_usable()) return VK_ERROR_DEVICE_LOST;
    const BSanctioned bs;
    return dtab(&md, 1)->WaitForFences(md.dev[1], 1, &f, VK_TRUE, ns);
}
VkResult reset_fence(MDev& md, uint32_t d, VkFence f) {
    if (d == 0) return md.tab[0]->ResetFences(md.dev[0], 1, &f);
    if (!md.b_usable()) return VK_ERROR_DEVICE_LOST;
    const BSanctioned bs;
    return dtab(&md, 1)->ResetFences(md.dev[1], 1, &f);
}

void* watcher_main(void* p) {
    Watcher& w = *static_cast<Watcher*>(p);
    Dev& dv = *w.dev;
    MDev& md = *dv.md;
#if defined(__APPLE__)
    pthread_setname_np(w.d ? "wdb-tdone-b" : "wdb-tdone-a");
#else
    pthread_setname_np(pthread_self(), w.d ? "wdb-tdone-b" : "wdb-tdone-a");
#endif
    bool dead = false;  // the device returned an error (lost) or B went out of use: no more waits, jobs are dropped
    for (;;) {
        Job j;
        {
            std::unique_lock<std::mutex> lk(w.mu);
            w.cv.wait(lk, [&] { return w.stop || w.count > 0; });
            if (w.count == 0) break;  // stop, nothing left
            if (w.stop && dead) break;
            j = w.q[w.head];
            w.head = (w.head + 1) % kSlots;
            --w.count;
        }
        VkResult r = VK_TIMEOUT;
        while (!dead) {
            r = wait_fence(md, w.d, w.fence[j.slot], kWaitStepNs);
            if (r != VK_TIMEOUT) break;
            std::lock_guard<std::mutex> lk(w.mu);
            if (w.stop) break;
        }
        if (r == VK_SUCCESS) {
            j.d.t_done = mono_ns();
            uint64_t svc;
            {
                std::lock_guard<std::mutex> lk(dv.mu);
                svc = dv.stats.on_done(j.d);
            }
            if (log::enabled(log::Level::Debug)) {
                char line[256];
                format_frame_line(line, sizeof line, j.d, svc);
                WDB_LOG_DEBUG("%s", line);
            }
            if (reset_fence(md, w.d, w.fence[j.slot]) == VK_SUCCESS) w.busy[j.slot].store(0, std::memory_order_release);
            else dead = true;  // the slot stays claimed: never submitted again
        } else {
            if (r != VK_TIMEOUT) dead = true;  // a stop leaves the fence pending: it stays claimed and goes at destroy
            std::lock_guard<std::mutex> lk(dv.mu);
            dv.stats.on_miss(static_cast<uint8_t>(w.d));
        }
    }
    return nullptr;
}

Dev* dev_of(const MDev& md) { return md.afr ? md.afr->td : nullptr; }

}  // namespace

void device_created(MDev& md) {
    AfrDev* a = md.afr;
    if (!a || !a->opt.true_done) return;
    if (!a->pacer) {
        WDB_LOG_INFO("AFR_TDONE_INIT dev=D%u state=off reason=no_pacer", dev_index(md));
        return;
    }
    if (!md.b_usable()) {
        WDB_LOG_INFO("AFR_TDONE_INIT dev=D%u state=off reason=b_out_of_use", dev_index(md));
        return;
    }
    Dev* dv = new (std::nothrow) Dev;
    if (!dv) return;
    dv->md = &md;
    const VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, 0};
    const char* fail = nullptr;
    for (uint32_t d = 0; d < 2 && !fail; ++d) {
        Watcher& w = dv->w[d];
        w.dev = dv;
        w.d = d;
        for (uint32_t i = 0; i < kSlots && !fail; ++i) {
            VkResult r;
            if (d == 0) {
                r = md.tab[0]->CreateFence(md.dev[0], &fci, nullptr, &w.fence[i]);
            } else {
                const BSanctioned bs;
                r = dtab(&md, 1)->CreateFence(md.dev[1], &fci, nullptr, &w.fence[i]);
            }
            if (r != VK_SUCCESS) {
                w.fence[i] = VK_NULL_HANDLE;
                fail = "fence";
            }
        }
    }
    for (uint32_t d = 0; d < 2 && !fail; ++d) {
        Watcher& w = dv->w[d];
        BlockAllSignals block;  // the thread is born with process-directed signals blocked (common/sigblock.h)
        w.th_ok = pthread_create(&w.th, nullptr, &watcher_main, &w) == 0;
        if (!w.th_ok) fail = "thread";
    }
    a->td = dv;  // published before the first present (device creation has not returned to the application yet)
    if (fail) {
        WDB_LOG_WARN("AFR_TDONE_INIT dev=D%u state=failed step=%s", dev_index(md), fail);
        stop(md);
        destroy(md);
        dev_free(md);
        return;
    }
    WDB_LOG_INFO("AFR_TDONE_INIT dev=D%u state=on pool=%u site=present_call", dev_index(md), kSlots);
}

void on_present(MDev& md, const QueueEntry& qe, VkQueue queue_a, uint8_t owner, uint64_t frame, uint64_t t_call, uint64_t t_kick) {
    Dev* dv = dev_of(md);
    if (!dv) return;
    const uint32_t d = owner ? 1 : 0;
    Watcher& w = dv->w[d];
    auto miss = [&] {
        std::lock_guard<std::mutex> lk(dv->mu);
        dv->stats.on_miss(static_cast<uint8_t>(d));
    };
    // Review F10: the fence goes behind the frame's last render submit on the owner device, which may be on another queue.
    // Review F7: this frame's only (cleared here: a frame without a render submit fences the present queue); several render queues
    // in one frame leave it unstamped.
    const VkQueue rq = dv->render_q[d].exchange(VK_NULL_HANDLE, std::memory_order_acq_rel);
    const bool multi = dv->render_multi[d].exchange(0, std::memory_order_acq_rel) != 0;
    QueueEntry rqe;
    const bool rq_found = rq && rq != queue_a && find_queue(md, rq, &rqe);
    const FenceQ fq = fence_queue(reinterpret_cast<uint64_t>(rq), reinterpret_cast<uint64_t>(queue_a), rq_found && (d == 0 || rqe.b), multi);
    if (fq == FenceQ::Unstamped) {
        std::lock_guard<std::mutex> lk(dv->mu);
        dv->stats.on_other_queue();
        return;
    }
    const QueueEntry& fqe = fq == FenceQ::Render ? rqe : qe;
    const VkQueue fqa = fq == FenceQ::Render ? rq : queue_a;
    if (!w.th_ok || (d == 1 && (!fqe.b || !md.b_usable())) || (d == 0 && !fqa)) return miss();
    uint32_t slot = kSlots;
    const uint32_t start = w.next.fetch_add(1, std::memory_order_relaxed);
    for (uint32_t i = 0; i < kSlots; ++i) {
        const uint32_t k = (start + i) % kSlots;
        uint8_t expect = 0;
        if (w.busy[k].compare_exchange_strong(expect, 1, std::memory_order_acq_rel)) {
            slot = k;
            break;
        }
    }
    if (slot == kSlots) return miss();
    VkResult r = VK_ERROR_UNKNOWN;
    if (d == 0) {
        const AqGuard aq(fqe);
        r = md.tab[0]->QueueSubmit(fqa, 0, nullptr, w.fence[slot]);
    } else {
        std::unique_lock<wdb::UTimedMutex> qlk;
        if (b_queue_lock(md, fqe.b, &qlk) && md.b_usable()) {
            const BSanctioned bs;
            const BWatch watch(md);
            r = dtab(&md, 1)->QueueSubmit(fqe.b, 0, nullptr, w.fence[slot]);
        }
    }
    if (r != VK_SUCCESS) {
        w.busy[slot].store(0, std::memory_order_release);  // nothing was submitted with it: still unsignalled
        return miss();
    }
    if (fq == FenceQ::Render) {
        std::lock_guard<std::mutex> lk(dv->mu);
        dv->stats.on_render_q();
    }
    {
        std::lock_guard<std::mutex> lk(w.mu);
        Job& j = w.q[(w.head + w.count) % kSlots];  // count < kSlots: every queued job holds a claimed slot
        j.slot = slot;
        j.d = Done{frame, static_cast<uint8_t>(d), t_call, t_kick, 0};
        ++w.count;
    }
    w.cv.notify_one();
}

void on_submit(MDev& md, VkQueue queue, uint8_t owner, int kind, uint32_t n, const void* subs) {
    Dev* dv = dev_of(md);
    if (!dv || !subs) return;
    bool render = false;
    for (uint32_t b = 0; b < n && !render; ++b) {
        const uint32_t nc = kind == 0 ? static_cast<const VkSubmitInfo*>(subs)[b].commandBufferCount : static_cast<const VkSubmitInfo2*>(subs)[b].commandBufferInfoCount;
        for (uint32_t i = 0; i < nc && !render; ++i) {
            const VkCommandBuffer cb = kind == 0 ? static_cast<const VkSubmitInfo*>(subs)[b].pCommandBuffers[i]
                                                 : static_cast<const VkSubmitInfo2*>(subs)[b].pCommandBufferInfos[i].commandBuffer;
            const CbState* st = cb ? cb_state(cb) : nullptr;
            render = st && (st->afr & kCbRender) && !(st->afr & kCbBoth);  // frame work: it runs on the owner only
        }
    }
    if (!render) return;
    const uint32_t d = owner ? 1 : 0;
    const VkQueue prev = dv->render_q[d].exchange(queue, std::memory_order_acq_rel);
    if (prev && prev != queue) dv->render_multi[d].store(1, std::memory_order_release);  // review F7
}

void on_b_image(MDev& md, uint64_t frame, uint64_t t) {
    Dev* dv = dev_of(md);
    if (!dv) return;
    {
        std::lock_guard<std::mutex> lk(dv->mu);
        dv->stats.on_b_image(frame, t);
    }
    if (log::enabled(log::Level::Debug)) {
        char line[128];
        format_img_line(line, sizeof line, frame, t);
        WDB_LOG_DEBUG("%s", line);
    }
}

void stop(MDev& md) {
    Dev* dv = dev_of(md);
    if (!dv) return;
    for (Watcher& w : dv->w) {
        if (!w.th_ok) continue;
        {
            std::lock_guard<std::mutex> lk(w.mu);
            w.stop = true;
        }
        w.cv.notify_all();
        pthread_join(w.th, nullptr);  // within one wait step per job left (each ends at its fence or the step)
        w.th_ok = false;
    }
}

void destroy(MDev& md) {
    Dev* dv = dev_of(md);
    if (!dv) return;
    stop(md);  // idempotent: joined already at before_device_destroy unless that was skipped
    for (uint32_t d = 0; d < 2; ++d) {
        Watcher& w = dv->w[d];
        for (uint32_t i = 0; i < kSlots; ++i) {
            VkFence& f = w.fence[i];
            if (!f) continue;
            // A claimed slot may still be in a pending empty submit (a stop dropped its job): the watchers are joined, so this
            // is the only waiter; a bounded wait so the fence is not destroyed while a queue still holds it (the application
            // should have idled the device; this covers one that did not). B: only while usable.
            if (w.busy[i].load(std::memory_order_acquire) && (d == 0 || md.b_usable()))
                (void)wait_fence(md, d, f, kDestroyWaitNs);
            if (d == 0) {
                md.tab[0]->DestroyFence(md.dev[0], f, nullptr);
            } else if (md.b_usable()) {  // B drained (device_destroying runs after b_device_idle)
                const BSanctioned bs;
                dtab(&md, 1)->DestroyFence(md.dev[1], f, nullptr);
            }  // else left with B (at most kSlots fences; B is not usable for a call)
            f = VK_NULL_HANDLE;
        }
    }
}

void dev_free(MDev& md) {
    if (!md.afr) return;
    delete md.afr->td;
    md.afr->td = nullptr;
}

int format_fields(char* buf, size_t cap, const MDev& md) {
    Dev* dv = dev_of(md);
    if (!dv) return td::format_fields(buf, cap, nullptr);
    std::lock_guard<std::mutex> lk(dv->mu);
    return td::format_fields(buf, cap, &dv->stats);
}

}  // namespace wdb::mirror::afr::td
