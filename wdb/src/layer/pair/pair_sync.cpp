// Pair mode, stage 3 (ruling 76c item 3): the layer side of pair_sync.h. Queues, the shadow timelines and the sink command buffers,
// the semaphore records, the processor edges of each thread (vkWaitSemaphores, vkGetSemaphoreCounterValue, vkQueueWaitIdle,
// vkDeviceWaitIdle), and the PAIR_SYNC / PAIR_XQ lines. The submit path (pair_submit.cpp) uses them under SyncState::mu.
//
// What is intercepted here (only on a paired device):
//   vkGetDeviceQueue / vkGetDeviceQueue2   the queue's family (for its sink command buffer)
//   vkCreateSemaphore / vkDestroySemaphore which semaphores are timelines; a destroyed semaphore's records go (PMR-16)
//   vkWaitSemaphores(KHR)                  a processor edge for the thread's next submit (wait-all only)
//   vkGetSemaphoreCounterValue(KHR)        a processor edge: the newest recorded signal the value proves done (PMR-7 c)
//   vkQueueWaitIdle / vkDeviceWaitIdle     passed through (both act on both cards on the pair driver); processor edges; the device
//                                          idle also clears every owed wait (all work is done)
//   vkAcquireNextImageKHR / 2KHR           the acquire semaphore's old record goes (the presentation engine signals it)
//   vkSignalSemaphore(KHR)                 a host signal is recorded as "no GPU work" (M1R-9): a later wait for that value needs nothing
//                                          from either card, instead of the next GPU signal's shadow (an over-wait, or a deadlock)
#include <algorithm>
#include <cinttypes>
#include <cstring>

#include "common/log.h"
#include "common/sigdefer.h"
#include "layer/guard.h"
#include "layer/pair/pair_internal.h"
#include "layer/pair/pair_tw_export.h"

namespace wdb::pair {

uint64_t thread_id() {
    static std::atomic<uint64_t> next{0};
    static thread_local uint64_t id = ++next;
    return id;
}

ThreadEdges& thread_edges(PDev& pd) {
    struct Slot {
        uint64_t serial = 0;
        ThreadEdges e;
    };
    static thread_local Slot cache[2];
    for (Slot& c : cache)
        if (c.serial == pd.serial) return c.e;
    cache[1] = std::move(cache[0]);
    cache[0] = Slot{};
    cache[0].serial = pd.serial;
    return cache[0].e;
}

VkSemaphore make_timeline(PDev& pd) {
    DeviceData& dd = *pd.dd;
    VkSemaphoreTypeCreateInfo ti{};
    ti.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
    ti.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    ti.initialValue = 0;
    VkSemaphoreCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    ci.pNext = &ti;
    VkSemaphore s = VK_NULL_HANDLE;
    if (!dd.table.CreateSemaphore || dd.table.CreateSemaphore(dd.device, &ci, nullptr, &s) != VK_SUCCESS) return VK_NULL_HANDLE;
    return s;
}

namespace {

void shadow_off(PDev& pd, const char* why) {
    if (!pd.sync.shadow) return;
    pd.sync.shadow = false;
    pd.sync.shadow_why = why;
    WDB_LOG_WARN("PAIR_SYNC_OFF dev=D%u reason=%s: the shadow timelines are off from now on; every wait and signal is the application's own (the "
                 "stage-2 plan: cross-card waits stay)",
                 pd.index, why);
}

}  // namespace

PQueue& queue_locked(PDev& pd, VkQueue q) {
    SyncState& s = pd.sync;
    auto it = s.qmap.find(q);
    if (it != s.qmap.end()) return *it->second;
    auto pq = std::make_unique<PQueue>();
    pq->q = q;
    auto qi = s.qinfo.find(q);
    if (qi != s.qinfo.end()) {
        pq->family = qi->second.first;
        pq->index = qi->second.second;
        pq->known = true;
    } else {
        s.c.unknown_queue.fetch_add(1, std::memory_order_relaxed);
    }
    pq->st.idx = static_cast<uint32_t>(s.queues.size());
    if (s.shadow) {
        pq->L[0] = make_timeline(pd);
        pq->L[1] = make_timeline(pd);
        if (!pq->L[0] || !pq->L[1]) shadow_off(pd, "create_failed");
    }
    PQueue* raw = pq.get();
    s.queues.push_back(std::move(pq));
    s.qmap[q] = raw;
    return *raw;
}

VkCommandBuffer sink_locked(PDev& pd, uint32_t family) {
    SyncState& s = pd.sync;
    SyncState::Sink& k = s.sinks[family];
    if (k.cb || k.bad) return k.cb;
    DeviceData& dd = *pd.dd;
    const char* what = nullptr;
    VkCommandPoolCreateInfo pci{};
    pci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pci.queueFamilyIndex = family;
    if (dd.table.CreateCommandPool(dd.device, &pci, nullptr, &k.pool) != VK_SUCCESS) what = "pool";
    VkCommandBuffer cb = VK_NULL_HANDLE;
    if (!what) {
        VkCommandBufferAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        ai.commandPool = k.pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        if (dd.table.AllocateCommandBuffers(dd.device, &ai, &cb) != VK_SUCCESS || !cb) what = "allocate";
    }
    if (!what) {
        if (dd.set_loader_data) {
            if (dd.set_loader_data(dd.device, cb) != VK_SUCCESS) what = "set_loader_data";
        } else {
            *reinterpret_cast<void**>(cb) = *reinterpret_cast<void* const*>(dd.device);
        }
    }
    if (!what) {
        VkCommandBufferBeginInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        bi.flags = VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT;
        if (dd.table.BeginCommandBuffer(cb, &bi) != VK_SUCCESS || dd.table.EndCommandBuffer(cb) != VK_SUCCESS) what = "record";
    }
    if (what) {
        k.bad = true;
        if (k.pool) dd.table.DestroyCommandPool(dd.device, k.pool, nullptr);
        k.pool = VK_NULL_HANDLE;
        WDB_LOG_WARN("PAIR_SINK_FAIL dev=D%u family=%u step=%s", pd.index, family, what);
        shadow_off(pd, "sink_failed");
        return VK_NULL_HANDLE;
    }
    k.cb = cb;
    return cb;
}

bool is_timeline_locked(const PDev& pd, VkSemaphore s) {
    auto it = pd.sync.timeline.find(handle_key(s));
    return it != pd.sync.timeline.end() && it->second;
}
bool seen_locked(const PDev& pd, VkSemaphore s) { return pd.sync.timeline.count(handle_key(s)) != 0; }

void sync_init(PDev& pd, const VkDeviceCreateInfo* ci, bool shadow_knob, bool keep_waits, bool drop_waits) {
    SyncState& s = pd.sync;
    s.opts.keep_waits = keep_waits;
    s.opts.drop_waits = drop_waits;
    bool timeline = false;
    for (auto* p = ci ? static_cast<const VkBaseInStructure*>(ci->pNext) : nullptr; p; p = p->pNext) {
        if (p->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES)
            timeline = timeline || reinterpret_cast<const VkPhysicalDeviceVulkan12Features*>(p)->timelineSemaphore;
        else if (p->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES)
            timeline = timeline || reinterpret_cast<const VkPhysicalDeviceTimelineSemaphoreFeatures*>(p)->timelineSemaphore;
    }
    s.tl_feature = timeline;  // round 12b: the query-pool completion timelines need it too
    if (!shadow_knob) {
        s.shadow = false;
        s.shadow_why = "off_knob";
    } else if (!timeline) {
        // the layer's shadows are timeline semaphores, which need the feature the application enables
        s.shadow = false;
        s.shadow_why = "no_timeline_feature";
    } else {
        s.shadow = true;
        s.shadow_why = "on";
    }
}

void sync_destroy(PDev& pd) {
    SyncState& s = pd.sync;
    DeviceData& dd = *pd.dd;
    std::lock_guard<std::mutex> lk(s.mu);
    for (auto& q : s.queues)
        for (VkSemaphore L : q->L)
            if (L && dd.table.DestroySemaphore) dd.table.DestroySemaphore(dd.device, L, nullptr);
    for (auto& q : s.queues)  // round 12b: the query-pool completion timelines
        if (q->qdone && dd.table.DestroySemaphore) dd.table.DestroySemaphore(dd.device, q->qdone, nullptr);
    for (auto& [fam, k] : s.sinks)
        if (k.pool && dd.table.DestroyCommandPool) dd.table.DestroyCommandPool(dd.device, k.pool, nullptr);
    s.sinks.clear();
}

// The present (pair_present.cpp): rule 1's thread, and the binaries it consumes.
void sync_on_present(PDev& pd, const VkPresentInfoKHR* pi) {
    SyncState& s = pd.sync;
    s.presenter.store(thread_id(), std::memory_order_relaxed);
    if (!pi || !pi->waitSemaphoreCount) return;
    const auto lk = lock_counted(s.mu, pd.c.syn, pd.c.syn_cont);  // round 15: counted
    for (uint32_t i = 0; i < pi->waitSemaphoreCount; ++i) s.book.take_binary(handle_key(pi->pWaitSemaphores[i]));
    s.c.present_waits.fetch_add(pi->waitSemaphoreCount, std::memory_order_relaxed);
    // round 18 (WDB_PAIR_PRESENT_SCOPE=owner): every binary a present waited on is a present semaphore from now on (a demoted one stays
    // merged; PresentSems::learn). Only with the knob acting: off, nothing of round 18 runs.
    if (pd.ps_active)
        for (uint32_t i = 0; i < pi->waitSemaphoreCount; ++i) {
            const VkSemaphore sem = pi->pWaitSemaphores[i];
            if (sem && !is_timeline_locked(pd, sem)) s.psems.learn(handle_key(sem));
        }
}

// Round 18: the present's tag and its count (pair_pscope.h ps_present). Before the driver's call; the records are only peeked (the present
// consumes them in sync_on_present, after the call).
uint8_t pscope_present(PDev& pd, const VkPresentInfoKHR* pi, uint8_t card, bool on) {
    PsCounters& c = pd.ps;
    if (!pd.ps_active) {  // the knob is owner but does not act on this device (PAIR_PSCOPE off=): counted, nothing looked at
        c.presents.fetch_add(1, std::memory_order_relaxed);
        c.merged.fetch_add(1, std::memory_order_relaxed);
        c.why[static_cast<size_t>(PsWhy::Inactive)].fetch_add(1, std::memory_order_relaxed);
        return card;
    }
    std::optional<SigRec> recs[8];
    const uint32_t n = pi ? std::min<uint32_t>(pi->waitSemaphoreCount, 8u) : 0u;
    if (n) {
        const auto lk = lock_counted(pd.sync.mu, pd.c.syn, pd.c.syn_cont);
        for (uint32_t i = 0; i < n; ++i) recs[i] = pd.sync.book.peek_binary(handle_key(pi->pWaitSemaphores[i]));
    }
    // (more than 8 wait semaphores: the rest are not looked at; a retag needs every covering record, so none is made then)
    PsPresentOut o = ps_present(card, on, recs, n);
    if (pi && pi->waitSemaphoreCount > 8 && o.retag) {
        o.retag = false;
        o.card = card;
        o.uncovered = true;
    }
    c.presents.fetch_add(1, std::memory_order_relaxed);
    if (o.owner) c.owner.fetch_add(1, std::memory_order_relaxed);
    else {
        c.merged.fetch_add(1, std::memory_order_relaxed);
        c.why[static_cast<size_t>(o.why)].fetch_add(1, std::memory_order_relaxed);
    }
    if (o.retag) c.retag.fetch_add(1, std::memory_order_relaxed);
    if (o.uncovered) c.uncovered.fetch_add(1, std::memory_order_relaxed);
    if (o.own_off) c.own_off.fetch_add(1, std::memory_order_relaxed);
    if (o.retag || o.uncovered) {
        static std::atomic<int> lines{0};
        if (lines.fetch_add(1) < 4)
            WDB_LOG_WARN("PAIR_PSCOPE_RETAG dev=D%u frame=%" PRIu64 " planned=%s sent=%s uncovered=%d: no wait semaphore's signal covers the frame's "
                         "card; an owner-scoped one names the other (round 18)",
                         pd.index, pd.frame.load(), card_name(card), card_name(o.card), o.uncovered ? 1 : 0);
    }
    return o.card;
}

void pscope_log(PDev& pd, const char* why) {
    PsCounters& c = pd.ps;
    uint64_t pending_a = 0, pending_b = 0, learned = 0, demoted_sems = 0, full = 0;
    {
        std::lock_guard<std::mutex> lk(pd.sync.mu);
        pending_a = pd.sync.book.own_pending(kCardA, 0);
        pending_b = pd.sync.book.own_pending(kCardB, 0);
        learned = pd.sync.psems.learned.size();
        demoted_sems = pd.sync.psems.demoted.size();
        full = pd.sync.psems.full;
    }
    const uint64_t pr = c.presents.load(), ow = c.owner.load(), me = c.merged.load(), rt = c.retag.load();
    uint64_t w[kPsWhyCount];
    for (size_t i = 0; i < kPsWhyCount; ++i) w[i] = c.why[i].load();
    auto d = [&](size_t i) { return w[i] - c.l_why[i]; };
    // the totals of the merged reasons, the non-zero ones only ("-": none), e.g. t_why=unlearned:4,loading:1
    char tw[256] = "-";
    for (size_t i = 1, at = 0; i < kPsWhyCount; ++i)
        if (w[i] && at + 32 < sizeof tw) {
            const int k = std::snprintf(tw + at, sizeof tw - at, "%s%s:%" PRIu64, at ? "," : "", to_string(static_cast<PsWhy>(i)), w[i]);
            if (k > 0) at += static_cast<size_t>(k);
        }
    auto W = [](PsWhy x) { return static_cast<size_t>(x); };
    WDB_LOG_INFO("PAIR_PSCOPE dev=D%u why=%s knob=owner active=%d off=%s presents=%" PRIu64 " owner=%" PRIu64 " merged=%" PRIu64 " m_inactive=%" PRIu64
                 " m_demoted=%" PRIu64 " m_unlearned=%" PRIu64 " m_loading=%" PRIu64 " m_thread=%" PRIu64 " m_limit=%" PRIu64 " m_shape=%" PRIu64
                 " m_kept=%" PRIu64 " m_pending=%" PRIu64 " m_norec=%" PRIu64 " m_off=%" PRIu64 " retag=%" PRIu64 " t_presents=%" PRIu64 " t_owner=%" PRIu64
                 " t_merged=%" PRIu64 " t_retag=%" PRIu64 " t_why=%s uncovered=%" PRIu64 " own_off=%" PRIu64 " sig_owner=%" PRIu64 " sig_merged=%" PRIu64
                 " gpu_waits=%" PRIu64 " demoted=%" PRIu64 " comp=%" PRIu64 " nocarrier=%" PRIu64 " learned=%" PRIu64 " demoted_sems=%" PRIu64
                 " learn_full=%" PRIu64 " pending_a=%" PRIu64 " pending_b=%" PRIu64 " test_wrong=%d test_nocomp=%d",
                 pd.index, why, pd.ps_active ? 1 : 0, pd.ps_off, pr - c.l_presents, ow - c.l_owner, me - c.l_merged, d(W(PsWhy::Inactive)),
                 d(W(PsWhy::Demoted)), d(W(PsWhy::Unlearned)), d(W(PsWhy::Loading)), d(W(PsWhy::Thread)), d(W(PsWhy::Limit)), d(W(PsWhy::Shape)),
                 d(W(PsWhy::Kept)), d(W(PsWhy::Pending)), d(W(PsWhy::NoRec)), d(W(PsWhy::Off)), rt - c.l_retag, pr, ow, me, rt, tw, c.uncovered.load(),
                 c.own_off.load(), c.sig_owner.load(), c.sig_merged.load(), c.gpu_waits.load(), c.demoted.load(), c.comp.load(), c.nocarrier.load(),
                 learned, demoted_sems, full, pending_a, pending_b, pd.ps_test_wrong ? 1 : 0, pd.sync.opts.ps_nocomp ? 1 : 0);
    c.l_presents = pr;
    c.l_owner = ow;
    c.l_merged = me;
    c.l_retag = rt;
    for (size_t i = 0; i < kPsWhyCount; ++i) c.l_why[i] = w[i];
}

// Round 22 (WDB_PAIR_CHAIN_SCOPE=card): before the driver's present. A present that waits on a semaphore the layer treats as a chain semaphore
// demotes it for good (merged from then on); a present tagged another card than a card-scoped chain signal it waits on is counted (MUST stay
// 0: the image's own card would not be covered; never seen with vkd3d, whose chain semaphores only its own queue waits on) with a WARN.
void cscope_present(PDev& pd, const VkPresentInfoKHR* pi, uint8_t card) {
    if (!pd.cs_active || !pi || !pi->waitSemaphoreCount) return;
    CsCounters& c = pd.cs;
    uint32_t bad = 0, hit = 0;
    {
        const auto lk = lock_counted(pd.sync.mu, pd.c.syn, pd.c.syn_cont);
        for (uint32_t i = 0; i < pi->waitSemaphoreCount; ++i) {
            const uint64_t key = handle_key(pi->pWaitSemaphores[i]);
            const std::optional<SigRec> r = pd.sync.book.peek_binary(key);
            if (r && r->cs) ++hit;
            if (cs_present_bad(card, r)) ++bad;
            if (pd.sync.csems.on_present(key)) c.demoted.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (hit) c.present_hit.fetch_add(hit, std::memory_order_relaxed);
    if (bad) {
        c.present_bad.fetch_add(bad, std::memory_order_relaxed);
        static std::atomic<int> lines{0};
        if (lines.fetch_add(1) < 4)
            WDB_LOG_WARN("PAIR_CSCOPE_PRESENT dev=D%u frame=%" PRIu64 " card=%s bad=%u: a present waits on a chain semaphore signalled with card B's "
                         "scope alone (round 22): its own card's work is not covered; the semaphore is demoted",
                         pd.index, pd.frame.load(), card_name(card), bad);
    }
}

void cscope_log(PDev& pd, const char* why) {
    CsCounters& c = pd.cs;
    uint64_t learned = 0, cand = 0, demoted_sems = 0, full = 0;
    {
        std::lock_guard<std::mutex> lk(pd.sync.mu);
        for (const auto& e : pd.sync.csems.cand) {
            ++cand;
            learned += e.second.same >= ChainSems::kLearnMin;
        }
        demoted_sems = pd.sync.csems.demoted.size();
        full = pd.sync.csems.full;
    }
    const uint64_t sg = c.sigs.load(), cd = c.card.load(), me = c.merged.load(), co = c.consumed.load();
    uint64_t w[kCsWhyCount];
    for (size_t i = 0; i < kCsWhyCount; ++i) w[i] = c.why[i].load();
    char tw[256] = "-";
    for (size_t i = 1, at = 0; i < kCsWhyCount; ++i)
        if (w[i] && at + 32 < sizeof tw) {
            const int k = std::snprintf(tw + at, sizeof tw - at, "%s%s:%" PRIu64, at ? "," : "", to_string(static_cast<CsWhy>(i)), w[i]);
            if (k > 0) at += static_cast<size_t>(k);
        }
    WDB_LOG_INFO("PAIR_CSCOPE dev=D%u why=%s knob=card active=%d off=%s sigs=%" PRIu64 " card=%" PRIu64 " merged=%" PRIu64 " consumed=%" PRIu64
                 " t_sigs=%" PRIu64 " t_card=%" PRIu64 " t_merged=%" PRIu64 " t_why=%s t_consumed=%" PRIu64 " consumed_other=%" PRIu64
                 " learned=%" PRIu64 " demoted=%" PRIu64 " comp=%" PRIu64 " nocarrier=%" PRIu64 " present_hit=%" PRIu64 " present_bad=%" PRIu64
                 " chain_sems=%" PRIu64 " cand_sems=%" PRIu64 " demoted_sems=%" PRIu64 " learn_full=%" PRIu64 " test_wrong=%d test_nolearn=%d",
                 pd.index, why, pd.cs_active ? 1 : 0, pd.cs_off, sg - c.l_sigs, cd - c.l_card, me - c.l_merged, co - c.l_consumed, sg, cd, me, tw, co,
                 c.consumed_other.load(), c.learned.load(), c.demoted.load(), c.comp.load(), c.nocarrier.load(), c.present_hit.load(),
                 c.present_bad.load(), learned, cand, demoted_sems, full, pd.cs_test_wrong ? 1 : 0, pd.cs_test_nolearn ? 1 : 0);
    c.l_sigs = sg;
    c.l_card = cd;
    c.l_merged = me;
    c.l_consumed = co;
}

void sync_log(PDev& pd, const char* why) {
    SyncState& s = pd.sync;
    const SyncCounters& c = s.c;
    std::vector<PQueue*> qs;
    size_t sems = 0;
    {
        std::lock_guard<std::mutex> lk(s.mu);
        for (auto& q : s.queues) qs.push_back(q.get());
        sems = s.book.semaphores();
    }
    WDB_LOG_INFO("PAIR_SYNC dev=D%u why=%s shadow=%s queues=%zu sh_waits=%" PRIu64 " sh_free=%" PRIu64 " wait_kept=%" PRIu64 " kept_known=%" PRIu64 " kept_unreached=%" PRIu64
                 " in_both=%" PRIu64 " both_percard=%" PRIu64 " bin_both=%" PRIu64 " bin_b=%" PRIu64 " bin_sink=%" PRIu64 " bin_kept=%" PRIu64 " sinks=%" PRIu64 " sinks_pre=%" PRIu64
                 " shadow_sigs=%" PRIu64 " empty_sig=%" PRIu64 " empty_app=%" PRIu64 " empty_waits=%" PRIu64 " empty_signals=%" PRIu64 " owed=%" PRIu64
                 " owed_used=%" PRIu64 " owed_app=%" PRIu64 " lean_w=%" PRIu64 " wait_dup=%" PRIu64 " wait_other=%" PRIu64 " lean_owed=%" PRIu64
                 " lean_owed_used=%" PRIu64 " owe_other=%" PRIu64 " owe_other_used=%" PRIu64 " owe_other_sink=%" PRIu64 " lean_w_one=%" PRIu64
                 " wait_other_unseen=%" PRIu64 " waits_tl=%" PRIu64 " waits_bin=%" PRIu64 " waits_unseen=%" PRIu64 " waits_tl_rec=%" PRIu64
                 " waits_bin_rec=%" PRIu64 " sems_tl=%" PRIu64 " sems_bin=%" PRIu64 " host_signals=%" PRIu64 " fence_batches=%" PRIu64 " records=%" PRIu64 " sems_recorded=%zu present_waits=%" PRIu64 " cpu_waits=%" PRIu64
                 " cpu_wait_edges=%" PRIu64 " counter_reads=%" PRIu64 " counter_edges=%" PRIu64 " idles=%" PRIu64 " wait_idle_q=%" PRIu64
                 " wait_idle_dev=%" PRIu64 " acquire_forgets=%" PRIu64 " unknown_queue=%" PRIu64 " keep_waits=%d drop_waits=%d",
                 pd.index, why, s.shadow ? "on" : s.shadow_why, qs.size(), c.sh_waits.load(), c.sh_free.load(), c.kept.load(), c.kept_known.load(), c.kept_unreached.load(),
                 c.in_both.load(), c.both_percard.load(), c.bin_both.load(), c.bin_b.load(), c.bin_sink.load(), c.bin_kept.load(), c.sinks.load(), c.sinks_pre.load(),
                 c.shadow_sigs.load(), c.empty_sig.load(), c.empty_app.load(), c.empty_waits.load(), c.empty_signals.load(), c.owed.load(),
                 c.owed_used.load(), c.owed_app.load(), c.lean_w.load(), c.wait_dup.load(), c.wait_other.load(), c.lean_owed.load(),
                 c.lean_owed_used.load(), c.owe_other.load(), c.owe_other_used.load(), c.owe_other_sink.load(), c.lean_w_one.load(),
                 c.wait_other_unseen.load(), c.waits_tl.load(), c.waits_bin.load(), c.waits_unseen.load(), c.waits_tl_rec.load(),
                 c.waits_bin_rec.load(), c.sems_tl.load(), c.sems_bin.load(), c.host_signals.load(), c.fence_batches.load(), c.records.load(), sems, c.present_waits.load(), c.cpu_waits.load(), c.cpu_wait_edges.load(),
                 c.counter_reads.load(), c.counter_edges.load(), c.idles.load(), c.wait_idle_q.load(), c.wait_idle_dev.load(), c.acquire_forgets.load(),
                 c.unknown_queue.load(), s.opts.keep_waits ? 1 : 0, s.opts.drop_waits ? 1 : 0);
    for (PQueue* q : qs) {
        const XqCount& x = q->x;
        auto r = [&](Rule k) { return x.rule[static_cast<size_t>(k)].load(); };
        WDB_LOG_INFO("PAIR_XQ dev=D%u why=%s q=%u family=%u index=%u known=%d submits=%" PRIu64 " loading=%" PRIu64 " presenter=%" PRIu64
                     " gpu_wait=%" PRIu64 " cpu_wait=%" PRIu64 " counter_read=%" PRIu64 " idle=%" PRIu64 " unanchored=%" PRIu64 " ahead=%" PRIu64
                     " same_q_edges=%" PRIu64 " cbs=%" PRIu64 " both_unanchored=%" PRIu64 " batches=%" PRIu64 " sinks=%" PRIu64 " sh_waits=%" PRIu64
                     " wait_kept=%" PRIu64 " empty_app=%" PRIu64 " n_a=%" PRIu64 " n_b=%" PRIu64,
                     pd.index, why, q->st.idx, q->family, q->index, q->known ? 1 : 0, x.submits.load(), r(Rule::Loading), r(Rule::Presenter),
                     r(Rule::GpuWait), r(Rule::CpuWait), r(Rule::CounterRead), r(Rule::Idle), r(Rule::Unanchored), x.ahead.load(), x.same_q.load(),
                     x.cbs.load(), x.both_unanchored.load(), x.batches.load(), x.sinks.load(), x.sh_waits.load(), x.kept.load(), x.empty_app.load(),
                     q->st.n[0], q->st.n[1]);
    }
}

namespace {

// ---- intercepts --------------------------------------------------------------------------------------------------------------
void note_queue(PDev& pd, VkQueue q, uint32_t family, uint32_t index) {
    if (!q) return;
    std::lock_guard<std::mutex> lk(pd.sync.mu);
    pd.sync.qinfo[q] = {family, index};
    auto it = pd.sync.qmap.find(q);
    if (it != pd.sync.qmap.end() && !it->second->known) {
        it->second->family = family;
        it->second->index = index;
        it->second->known = true;
    }
}
VKAPI_ATTR void VKAPI_CALL pair_GetDeviceQueue(VkDevice d, uint32_t family, uint32_t index, VkQueue* q) {
    Hit h = hit(d);
    h.dd->table.GetDeviceQueue(d, family, index, q);
    if (h.pd && q) guarded("pair_GetDeviceQueue", [&] { note_queue(*h.pd, *q, family, index); });
    if (q && tw::enabled()) guarded("pair_tw_queue", [&] { tw::note_queue(*h.dd, *q, family); });
}
VKAPI_ATTR void VKAPI_CALL pair_GetDeviceQueue2(VkDevice d, const VkDeviceQueueInfo2* qi, VkQueue* q) {
    Hit h = hit(d);
    h.dd->table.GetDeviceQueue2(d, qi, q);
    if (h.pd && q && qi) guarded("pair_GetDeviceQueue2", [&] { note_queue(*h.pd, *q, qi->queueFamilyIndex, qi->queueIndex); });
    if (q && qi && tw::enabled()) guarded("pair_tw_queue2", [&] { tw::note_queue(*h.dd, *q, qi->queueFamilyIndex); });
}

VKAPI_ATTR VkResult VKAPI_CALL pair_CreateSemaphore(VkDevice d, const VkSemaphoreCreateInfo* ci, const VkAllocationCallbacks* a, VkSemaphore* s) {
    Hit h = hit(d);
    const VkResult r = h.dd->table.CreateSemaphore(d, ci, a, s);
    if (r != VK_SUCCESS || !h.pd || !s) return r;
    guarded("pair_CreateSemaphore", [&] {
        bool tl = false;
        for (auto* p = ci ? static_cast<const VkBaseInStructure*>(ci->pNext) : nullptr; p; p = p->pNext)
            if (p->sType == VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO)
                tl = reinterpret_cast<const VkSemaphoreTypeCreateInfo*>(p)->semaphoreType == VK_SEMAPHORE_TYPE_TIMELINE;
        std::lock_guard<std::mutex> lk(h.pd->sync.mu);
        const uint64_t k = handle_key(*s);
        h.pd->sync.book.forget(k);  // a reused handle never inherits records (PMR-16)
        h.pd->sync.psems.forget(k);  // round 18: nor what a present / GPU wait taught about the old one
        h.pd->sync.csems.forget(k);  // round 22: nor its chain learning
        h.pd->sync.timeline[k] = tl;  // binaries too: a handle never seen created is told apart (G4)
        (tl ? h.pd->sync.c.sems_tl : h.pd->sync.c.sems_bin).fetch_add(1, std::memory_order_relaxed);
    });
    return r;
}
VKAPI_ATTR void VKAPI_CALL pair_DestroySemaphore(VkDevice d, VkSemaphore s, const VkAllocationCallbacks* a) {
    Hit h = hit(d);
    if (h.pd && s) guarded("pair_DestroySemaphore", [&] {
        std::lock_guard<std::mutex> lk(h.pd->sync.mu);
        const uint64_t k = handle_key(s);
        h.pd->sync.timeline.erase(k);
        h.pd->sync.book.forget(k);
        h.pd->sync.psems.forget(k);  // round 18
        h.pd->sync.csems.forget(k);  // round 22
        // an owed wait on the application's semaphore (M1R-8) must never reach the driver after the handle is gone
        for (auto& q : h.pd->sync.queues)
            for (auto& pend : q->st.pending)
                pend.erase(std::remove_if(pend.begin(), pend.end(), [k](const PendWait& w) { return w.sem == k; }), pend.end());
    });
    h.dd->table.DestroySemaphore(d, s, a);
}

// round 16: `one` (when not null) gets the recorded signal of a one-semaphore wait (the release learner, pair_pace.cpp); returns whether
bool cpu_edges(PDev& pd, const VkSemaphoreWaitInfo* wi, SigRec* one = nullptr) {
    SyncState& s = pd.sync;
    s.c.cpu_waits.fetch_add(1, std::memory_order_relaxed);
    if (!wi || (wi->flags & VK_SEMAPHORE_WAIT_ANY_BIT)) return false;  // which one was reached is not known: no edge
    ThreadEdges& te = thread_edges(pd);
    bool got = false;
    const auto lk = lock_counted(s.mu, pd.c.syn, pd.c.syn_cont);  // round 15: counted
    for (uint32_t i = 0; i < wi->semaphoreCount; ++i)
        if (std::optional<SigRec> r = s.book.find(handle_key(wi->pSemaphores[i]), wi->pValues[i]); r && r->q != kHostQ) {
            te.add({r->q, r->frame, Rule::CpuWait});
            s.c.cpu_wait_edges.fetch_add(1, std::memory_order_relaxed);
            if (one && wi->semaphoreCount == 1) {
                *one = *r;
                got = true;
            }
        }
    return got;
}
template <class Fn>
VkResult wait_sems(VkDevice d, const VkSemaphoreWaitInfo* wi, uint64_t timeout, Fn VkuDeviceDispatchTable::*fn, const char* where) {
    Hit h = hit(d);
    const VkResult r = (h.dd->table.*fn)(d, wi, timeout);
    SigRec one{};
    bool got = false;
    if (r == VK_SUCCESS && h.pd) guarded(where, [&] { got = cpu_edges(*h.pd, wi, h.pd->pace ? &one : nullptr); });
    // round 16 (M16-PACE.md): the release learner / WDB_PAIR_PACE_AT=release's hold, after SyncState::mu was released above
    if (r == VK_SUCCESS && h.pd && h.pd->pace) guarded("pair::pace_release", [&] { pace_release(*h.pd, wi, got ? &one : nullptr); });
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL pair_WaitSemaphores(VkDevice d, const VkSemaphoreWaitInfo* wi, uint64_t t) {
    return wait_sems(d, wi, t, &VkuDeviceDispatchTable::WaitSemaphores, "pair_WaitSemaphores");
}
VKAPI_ATTR VkResult VKAPI_CALL pair_WaitSemaphoresKHR(VkDevice d, const VkSemaphoreWaitInfo* wi, uint64_t t) {
    return wait_sems(d, wi, t, &VkuDeviceDispatchTable::WaitSemaphoresKHR, "pair_WaitSemaphoresKHR");
}

template <class Fn>
VkResult counter(VkDevice d, VkSemaphore sem, uint64_t* v, Fn VkuDeviceDispatchTable::*fn, const char* where) {
    Hit h = hit(d);
    const VkResult r = (h.dd->table.*fn)(d, sem, v);
    if (r == VK_SUCCESS && h.pd && v) guarded(where, [&] {
        PDev& pd = *h.pd;
        pd.sync.c.counter_reads.fetch_add(1, std::memory_order_relaxed);
        std::optional<SigRec> rec;
        {
            const auto lk = lock_counted(pd.sync.mu, pd.c.syn, pd.c.syn_cont);  // round 15: counted
            rec = pd.sync.book.reached(handle_key(sem), *v);
        }
        if (rec && rec->q != kHostQ) {
            thread_edges(pd).add({rec->q, rec->frame, Rule::CounterRead});
            pd.sync.c.counter_edges.fetch_add(1, std::memory_order_relaxed);
        }
    });
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL pair_GetSemaphoreCounterValue(VkDevice d, VkSemaphore s, uint64_t* v) {
    return counter(d, s, v, &VkuDeviceDispatchTable::GetSemaphoreCounterValue, "pair_GetSemaphoreCounterValue");
}
VKAPI_ATTR VkResult VKAPI_CALL pair_GetSemaphoreCounterValueKHR(VkDevice d, VkSemaphore s, uint64_t* v) {
    return counter(d, s, v, &VkuDeviceDispatchTable::GetSemaphoreCounterValueKHR, "pair_GetSemaphoreCounterValueKHR");
}

// Empty batches act on both cards on the pair driver, so the idles need nothing from the layer; they are processor edges.
VKAPI_ATTR VkResult VKAPI_CALL pair_QueueWaitIdle(VkQueue q) {
    Hit h = hit(q);
    const VkResult r = h.dd->table.QueueWaitIdle(q);
    if (r == VK_SUCCESS && h.pd) guarded("pair_QueueWaitIdle", [&] {
        PDev& pd = *h.pd;
        pd.sync.c.wait_idle_q.fetch_add(1, std::memory_order_relaxed);
        std::lock_guard<std::mutex> lk(pd.sync.mu);
        auto it = pd.sync.qmap.find(q);
        if (it != pd.sync.qmap.end()) {
            thread_edges(pd).add({it->second->st.idx, it->second->last_frame.load(), Rule::Idle});
            pd.sync.c.idles.fetch_add(1, std::memory_order_relaxed);
            // the queue is idle on both cards (the call waits for both): every wait stated on it so far is met, nothing is owed on it
            it->second->st.clear_owed();
        }
    });
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL pair_DeviceWaitIdle(VkDevice d) {
    Hit h = hit(d);
    const VkResult r = h.dd->table.DeviceWaitIdle(d);
    if (r == VK_SUCCESS && h.pd) guarded("pair_DeviceWaitIdle", [&] {
        PDev& pd = *h.pd;
        pd.sync.c.wait_idle_dev.fetch_add(1, std::memory_order_relaxed);
        std::lock_guard<std::mutex> lk(pd.sync.mu);
        for (auto& q : pd.sync.queues) {
            thread_edges(pd).add({q->st.idx, q->last_frame.load(), Rule::Idle});
            pd.sync.c.idles.fetch_add(1, std::memory_order_relaxed);
            // every queue is idle on both cards and externally synchronised by the application during this call: nothing is owed
            q->st.clear_owed();
        }
    });
    return r;
}

// M1R-9: vkSignalSemaphore sets the value on the host now: a wait for it (or less) that is submitted later waits for no GPU work.
void host_signal(PDev& pd, const VkSemaphoreSignalInfo* si) {
    if (!si || !si->semaphore) return;
    const auto lk = lock_counted(pd.sync.mu, pd.c.syn, pd.c.syn_cont);  // round 15: counted
    SigRec r;
    r.q = kHostQ;
    r.frame = pd.frame.load();
    pd.sync.book.timeline(handle_key(si->semaphore), si->value, r);
    pd.sync.c.host_signals.fetch_add(1, std::memory_order_relaxed);
}
template <class Fn>
VkResult signal_sem(VkDevice d, const VkSemaphoreSignalInfo* si, Fn VkuDeviceDispatchTable::*fn, const char* where) {
    Hit h = hit(d);
    // recorded before the driver call: a submit racing with it on another thread may then see the record a moment early, which
    // only drops a wait the host signal is about to satisfy anyway
    if (h.pd) guarded(where, [&] { host_signal(*h.pd, si); });
    return (h.dd->table.*fn)(d, si);
}
VKAPI_ATTR VkResult VKAPI_CALL pair_SignalSemaphore(VkDevice d, const VkSemaphoreSignalInfo* si) {
    return signal_sem(d, si, &VkuDeviceDispatchTable::SignalSemaphore, "pair_SignalSemaphore");
}
VKAPI_ATTR VkResult VKAPI_CALL pair_SignalSemaphoreKHR(VkDevice d, const VkSemaphoreSignalInfo* si) {
    return signal_sem(d, si, &VkuDeviceDispatchTable::SignalSemaphoreKHR, "pair_SignalSemaphoreKHR");
}

void forget_acquire(PDev& pd, VkSemaphore s) {
    if (!s) return;
    std::lock_guard<std::mutex> lk(pd.sync.mu);
    pd.sync.book.forget(handle_key(s));
    pd.sync.c.acquire_forgets.fetch_add(1, std::memory_order_relaxed);
}
VKAPI_ATTR VkResult VKAPI_CALL pair_AcquireNextImageKHR(VkDevice d, VkSwapchainKHR sc, uint64_t t, VkSemaphore s, VkFence f, uint32_t* i) {
    Hit h = hit(d);
    const VkResult r = h.dd->table.AcquireNextImageKHR(d, sc, t, s, f, i);
    if ((r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR) && h.pd) guarded("pair_AcquireNextImageKHR", [&] { forget_acquire(*h.pd, s); });
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL pair_AcquireNextImage2KHR(VkDevice d, const VkAcquireNextImageInfoKHR* ai, uint32_t* i) {
    Hit h = hit(d);
    const VkResult r = h.dd->table.AcquireNextImage2KHR(d, ai, i);
    if ((r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR) && h.pd && ai) guarded("pair_AcquireNextImage2KHR", [&] { forget_acquire(*h.pd, ai->semaphore); });
    return r;
}

struct NamedFn {
    const char* name;
    PFN_vkVoidFunction fn;
};
const NamedFn kSyncFns[] = {
    {"vkGetDeviceQueue", WDB_ENTRY(pair_GetDeviceQueue)},
    {"vkGetDeviceQueue2", WDB_ENTRY(pair_GetDeviceQueue2)},
    {"vkCreateSemaphore", WDB_ENTRY(pair_CreateSemaphore)},
    {"vkDestroySemaphore", WDB_ENTRY(pair_DestroySemaphore)},
    {"vkWaitSemaphores", WDB_ENTRY(pair_WaitSemaphores)},
    {"vkWaitSemaphoresKHR", WDB_ENTRY(pair_WaitSemaphoresKHR)},
    {"vkGetSemaphoreCounterValue", WDB_ENTRY(pair_GetSemaphoreCounterValue)},
    {"vkGetSemaphoreCounterValueKHR", WDB_ENTRY(pair_GetSemaphoreCounterValueKHR)},
    {"vkQueueWaitIdle", WDB_ENTRY(pair_QueueWaitIdle)},
    {"vkDeviceWaitIdle", WDB_ENTRY(pair_DeviceWaitIdle)},
    {"vkAcquireNextImageKHR", WDB_ENTRY(pair_AcquireNextImageKHR)},
    {"vkAcquireNextImage2KHR", WDB_ENTRY(pair_AcquireNextImage2KHR)},
    {"vkSignalSemaphore", WDB_ENTRY(pair_SignalSemaphore)},
    {"vkSignalSemaphoreKHR", WDB_ENTRY(pair_SignalSemaphoreKHR)},
};

}  // namespace

PFN_vkVoidFunction sync_proc(const char* name) {
    for (const NamedFn& f : kSyncFns)
        if (!std::strcmp(f.name, name)) return f.fn;
    return nullptr;
}

}  // namespace wdb::pair
