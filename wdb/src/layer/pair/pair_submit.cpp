// Pair mode: the submit path (design 3.2, 3.3, 3.5, 3.6, 9.1 pair_submit.cpp; ruling 75 PMR-4, PMR-7, PMR-12, PMR-18, PMR-19, Q4, Q10;
// ruling 76c items 2 and 3).
//
// One application vkQueueSubmit / vkQueueSubmit2(KHR) is ONE driver call. Every driver batch carries a VkPairSubmitInfoWDB
// (nothing relies on the untagged default, ruling 73.2) and every application command buffer is in exactly one driver batch.
//
// 1. Frame attribution (pair_sync.h attribute): the presenting thread's submits take the frame counter (rule 1); any other submit
//    takes max(its producers' frames, the counter) when it has a producer on another queue (a GPU wait on a signal the layer
//    recorded, or its thread's processor edges since its previous submit), else it is unanchored: the counter, and its command
//    buffers run on both cards unless single-card (Q4). PAIR_XQ counts it per queue.
// 2. Placement of every command buffer (pair_logic.h place_cb), then per application batch the runs (plan_batch) and the shadow
//    plan (pair_sync.h plan_sync): waits rewritten per card (W1 / W2), owed waits, sinks, the application's signals on an empty
//    batch of their own after the last batch made from that application batch (PMR-18), every application signal recorded.
//    WDB_PAIR_SHADOW=off: the stage-2 plan instead (a leading empty both-card batch with the waits, signals merged on the last batch).
// 3. The call's fence: its last batch must be merged scope; if it is not, one more empty batch.
// 4. DRY (WDB_PAIR_DRY=1): everything above is done and counted as planned; then every batch is tagged card A and each twin batch
//    becomes a sink on A (or goes, if it carries nothing), so card B executes nothing. WDB_TEST_PAIR_NO_TWIN=1: twins are recorded
//    but never planned (the negative control the mock must catch).
// A batch whose plan is one batch with its own waits and signals unchanged keeps the application's pNext chain with the tag in
// front (nothing copied). Any other gets a rebuilt chain: the tag, the test frame id (pair_test_frame.h), and for vkQueueSubmit a
// VkTimelineSemaphoreSubmitInfo with the batch's values; anything else in the application's chain is dropped with one line.
// Timing (PAIR_STATS us_*): classify = attribution and the placement of every command buffer; split = planning and building.
//
// Pair mode off (refused at entry, PAIR_OFF, or PAIR_FATAL): every batch tagged card A, the application's batches unchanged.
// PAIR_FATAL (PMR-4): the submit still goes to the driver (so its fences and semaphores signal and nothing hangs) and the application
// is told VK_ERROR_DEVICE_LOST. Round 6 (M5-REVIEW F1): to the card off_route names (pair_logic.h): card A in a two-card pattern, the
// pattern's card in a one-card pattern, or (after a driver-side loss under b) card A WITHOUT the command buffers.
#include <algorithm>
#include <cinttypes>
#include <cstring>
#include <deque>
#include <stdexcept>
#include <vector>

#include "common/log.h"
#include "common/sigdefer.h"
#include "layer/guard.h"
#include "layer/pair/pair_diag.h"
#include "layer/pair/pair_internal.h"
#include "layer/pair/pair_test_frame.h"

namespace wdb::pair {
namespace {

// A plan invariant broken: counted and logged once (never an abort in a game).
#define WDB_ASSERT_PAIR(cond)                                                                                         \
    do {                                                                                                              \
        if (!(cond)) {                                                                                                \
            static std::atomic<int> once_{0};                                                                         \
            if (once_.fetch_add(1) == 0) WDB_LOG_ERROR("PAIR_ASSERT %s at %s:%d", #cond, __FILE__, __LINE__);          \
        }                                                                                                             \
    } while (0)

template <class T>
T sinit(VkStructureType t) {
    T x{};
    x.sType = t;
    return x;
}

// What the application's chain of one batch holds.
struct ChainInfo {
    const VkTimelineSemaphoreSubmitInfo* tl = nullptr;
    const VkPairTestFrameWDB* frame = nullptr;
    bool app_tag = false;     // a VkPairSubmitInfoWDB of the application's own (VK_WDB_pair is hidden: removed, one line)
    uint32_t others = 0;      // structs a rebuilt chain drops
    VkStructureType first_other = VK_STRUCTURE_TYPE_MAX_ENUM;
};
ChainInfo scan(const void* pnext) {
    ChainInfo ci;
    int guard = 0;
    for (auto* s = static_cast<const VkBaseInStructure*>(pnext); s && guard < 64; s = s->pNext, ++guard) {
        if (s->sType == VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO) ci.tl = reinterpret_cast<const VkTimelineSemaphoreSubmitInfo*>(s);
        else if (s->sType == VK_STRUCTURE_TYPE_PAIR_TEST_FRAME_WDB) ci.frame = reinterpret_cast<const VkPairTestFrameWDB*>(s);
        else if (s->sType == VK_STRUCTURE_TYPE_PAIR_SUBMIT_INFO_WDB) ci.app_tag = true;
        else {
            if (!ci.others) ci.first_other = s->sType;
            ++ci.others;
        }
    }
    return ci;
}

// One application batch, either flavour.
struct AppView {
    const VkSubmitInfo* s1 = nullptr;
    const VkSubmitInfo2* s2 = nullptr;
    ChainInfo ci;
    uint32_t nwait = 0, ncb = 0, nsig = 0;
    const void* pnext() const { return s1 ? s1->pNext : s2->pNext; }
    VkSemaphore wsem(uint32_t j) const { return s1 ? s1->pWaitSemaphores[j] : s2->pWaitSemaphoreInfos[j].semaphore; }
    uint64_t wval(uint32_t j) const {
        if (s2) return s2->pWaitSemaphoreInfos[j].value;
        return ci.tl && ci.tl->pWaitSemaphoreValues && j < ci.tl->waitSemaphoreValueCount ? ci.tl->pWaitSemaphoreValues[j] : 0;
    }
    uint64_t wstage(uint32_t j) const { return s1 ? (s1->pWaitDstStageMask ? s1->pWaitDstStageMask[j] : 0) : s2->pWaitSemaphoreInfos[j].stageMask; }
    VkSemaphore ssem(uint32_t k) const { return s1 ? s1->pSignalSemaphores[k] : s2->pSignalSemaphoreInfos[k].semaphore; }
    uint64_t sval(uint32_t k) const {
        if (s2) return s2->pSignalSemaphoreInfos[k].value;
        return ci.tl && ci.tl->pSignalSemaphoreValues && k < ci.tl->signalSemaphoreValueCount ? ci.tl->pSignalSemaphoreValues[k] : 0;
    }
    VkCommandBuffer cb(uint32_t i) const { return s1 ? s1->pCommandBuffers[i] : s2->pCommandBufferInfos[i].commandBuffer; }
};
AppView view(const VkSubmitInfo& s) {
    AppView v;
    v.s1 = &s;
    v.ci = scan(s.pNext);
    v.nwait = s.waitSemaphoreCount;
    v.ncb = s.commandBufferCount;
    v.nsig = s.signalSemaphoreCount;
    return v;
}
AppView view(const VkSubmitInfo2& s) {
    AppView v;
    v.s2 = &s;
    v.ci = scan(s.pNext);
    v.nwait = s.waitSemaphoreInfoCount;
    v.ncb = s.commandBufferInfoCount;
    v.nsig = s.signalSemaphoreInfoCount;
    return v;
}

// Storage of one driver call: everything a driver batch points to lives here until the call returns.
struct Build {
    std::deque<VkPairSubmitInfoWDB> tags;
    std::deque<VkPairTestFrameWDB> frames;
    std::deque<VkTimelineSemaphoreSubmitInfo> tls;
    std::deque<std::vector<VkCommandBuffer>> cbs;
    std::deque<std::vector<VkCommandBufferSubmitInfo>> cbis;
    std::deque<std::vector<VkSemaphore>> sems;
    std::deque<std::vector<VkPipelineStageFlags>> stages;
    std::deque<std::vector<uint64_t>> vals;
    std::deque<std::vector<VkSemaphoreSubmitInfo>> ssis;
    std::deque<VkPairBatchInfoWDB> binfos;        // spec-4 forms
    std::deque<VkPairOwnerInfoWDB> owners;        // round 10 (spec 6): the frame's owner of a split batch
    std::deque<std::vector<uint32_t>> scopes;
    // VkPairBatchInfoWDB (spec 4): the D7 flag on a tagged empty batch, and / or one scope per signal semaphore
    const void* batch_info(bool d7, std::vector<uint32_t>&& sc, const void* next) {
        VkPairBatchInfoWDB x{};
        x.sType = VK_STRUCTURE_TYPE_PAIR_BATCH_INFO_WDB;
        x.pNext = next;
        x.flags = d7 ? VK_PAIR_BATCH_EMPTY_TAGGED_BIT_WDB : 0u;
        if (!sc.empty()) {
            scopes.push_back(std::move(sc));
            x.signalScopeCount = static_cast<uint32_t>(scopes.back().size());
            x.pSignalScopes = scopes.back().data();
        }
        binfos.push_back(x);
        return &binfos.back();
    }
    const void* tag(uint8_t card, const void* next, bool this_card = false, bool wait_other = false, uint8_t owner = 0) {
        if (owner) {  // round 10 (WDB_PAIR_SPLIT=1, INTERFACE.md 2.9): VkPairOwnerInfoWDB right after the tag (the driver reads it anywhere)
            VkPairOwnerInfoWDB o{};
            o.sType = VK_STRUCTURE_TYPE_PAIR_OWNER_INFO_WDB;
            o.pNext = next;
            o.ownerCard = owner;
            owners.push_back(o);
            next = &owners.back();
        }
        VkPairSubmitInfoWDB t{};
        t.sType = VK_STRUCTURE_TYPE_PAIR_SUBMIT_INFO_WDB;
        t.pNext = next;
        t.targetMask = card;
        t.signalScope = this_card ? VK_PAIR_SIGNAL_SCOPE_THIS_CARD_WDB : VK_PAIR_SIGNAL_SCOPE_MERGED_WDB;
        // the lean plan's split batch with a binary wait (pair_sync.h lean_plan, SplitWait::Other): card B's first batch waits for card A's
        // earlier work on the queue (INTERFACE.md 2.2, proven in v3); never otherwise
        t.waitOtherCard = wait_other ? VK_TRUE : VK_FALSE;
        tags.push_back(t);
        return &tags.back();
    }
    const void* frame(const VkPairTestFrameWDB* f, const void* next) {
        if (!f) return next;
        VkPairTestFrameWDB c = *f;
        c.pNext = next;
        frames.push_back(c);
        return &frames.back();
    }
};

void count_batch(PDev& pd, uint8_t card, bool empty) {
    Counters& c = pd.c;
    if (empty) c.batches_empty.fetch_add(1, std::memory_order_relaxed);
    if (card == kCardA) c.batches_a.fetch_add(1, std::memory_order_relaxed);
    else if (card == kCardB) c.batches_b.fetch_add(1, std::memory_order_relaxed);
    else c.batches_both.fetch_add(1, std::memory_order_relaxed);
}
void count_sent(PDev& pd, uint8_t card) {
    Counters& c = pd.c;
    (card == kCardA ? c.sent_a : card == kCardB ? c.sent_b : c.sent_both).fetch_add(1, std::memory_order_relaxed);
}
// The kind of a driver batch sent (PAIR_STATS drv_*, ruling 81f).
void count_kind(PDev& pd, OKind k, EKind ek) {
    Counters& c = pd.c;
    std::atomic<uint64_t>* a = &c.drv_app;
    switch (k) {
        case OKind::App: a = &c.drv_app; break;
        case OKind::Twin: a = &c.drv_twin; break;
        case OKind::Sink: a = &c.drv_sink; break;
        case OKind::Empty:
            a = ek == EKind::Wait ? &c.drv_wait : ek == EKind::Sig ? &c.drv_sig : ek == EKind::Fence ? &c.drv_fence : &c.drv_appempty;
            break;
    }
    a->fetch_add(1, std::memory_order_relaxed);
}
// A batch planned and sent as it is (the pair-off path, the empty submit, the one-target batch).
void count_both_ways(PDev& pd, uint8_t card, bool empty) {
    count_batch(pd, card, empty);
    count_sent(pd, card);
}

void note_chain(PDev& pd, const ChainInfo& ci, bool rebuilt, bool v2) {
    if (ci.app_tag) {
        pd.c.app_tags.fetch_add(1, std::memory_order_relaxed);
        if (pd.app_tag_lines.fetch_add(1) == 0)
            WDB_LOG_WARN("PAIR_APP_TAG dev=D%u: the application chained its own VkPairSubmitInfoWDB (VK_WDB_pair is hidden): removed, the layer's tag "
                         "is used",
                         pd.index);
    }
    // a VkTimelineSemaphoreSubmitInfo on a VkSubmitInfo2 is ignored by the driver; on a rebuilt vkQueueSubmit batch it is rebuilt
    const uint32_t others = ci.others + (v2 && ci.tl ? 1u : 0u);
    if (rebuilt && others) {
        pd.c.pnext_dropped.fetch_add(others, std::memory_order_relaxed);
        if (pd.pnext_lines.fetch_add(1) == 0)
            WDB_LOG_WARN("PAIR_PNEXT dev=D%u dropped=%u first_stype=%d: a split batch carried structs pair mode does not rebuild; they were "
                         "dropped (first time only)",
                         pd.index, others, static_cast<int>(ci.first_other));
    }
}

// Stage 0 (PAIR_SEGMODEL): one submitted command buffer's class model, summed. Lists by what they hold: OWNER-class work only, BOTH-class
// work only, both (mixed: a sub-list split would cut it), no classed work; the conflict lists, the structure lists and the lists placed on
// both cards apart (their changes are what mechanism S would cut and P would predicate).
void seg_count(PDev& pd, const PCb& cb, const Place& pl, uint32_t flags) {
    Counters& c = pd.c;
    const SegState& st = cb.seg;
    c.seg_cbs.fetch_add(1, std::memory_order_relaxed);
    if (cb.secondary) c.seg_secondary.fetch_add(1, std::memory_order_relaxed);
    for (size_t k = 0; k < static_cast<size_t>(CKind::kCount); ++k)
        for (size_t j = 1; j < 3; ++j)
            if (st.n[k][j]) c.seg_cmds[k][j].fetch_add(st.n[k][j], std::memory_order_relaxed);
    c.seg_changes.fetch_add(st.changes, std::memory_order_relaxed);
    c.seg_changes_any.fetch_add(st.changes_any, std::memory_order_relaxed);
    c.seg_key_changes.fetch_add(st.key_changes, std::memory_order_relaxed);
    c.seg_in_render.fetch_add(st.in_render_changes, std::memory_order_relaxed);
    c.seg_in_query.fetch_add(st.in_query_changes, std::memory_order_relaxed);
    c.seg_in_cond.fetch_add(st.in_cond_changes, std::memory_order_relaxed);
    c.seg_forced.fetch_add(st.forced, std::memory_order_relaxed);
    c.seg_undecided.fetch_add(st.undecided, std::memory_order_relaxed);
    c.seg_runs_owner.fetch_add(st.runs[1], std::memory_order_relaxed);
    c.seg_runs_both.fetch_add(st.runs[2], std::memory_order_relaxed);
    c.seg_side_both.fetch_add(st.side_both, std::memory_order_relaxed);
    c.seg_bufw_owner.fetch_add(st.bufw_owner, std::memory_order_relaxed);
    c.seg_unstamped.fetch_add(cb.seg_unstamped, std::memory_order_relaxed);
    const bool mixed = st.runs[1] && st.runs[2];
    (mixed ? c.seg_lists_mixed : st.runs[1] ? c.seg_lists_owner : st.runs[2] ? c.seg_lists_both : c.seg_lists_none).fetch_add(1, std::memory_order_relaxed);
    const uint32_t f = hv_store(flags);
    if ((f & kPcBufw) && (f & kPcSide)) {
        c.seg_cf_cbs.fetch_add(1, std::memory_order_relaxed);
        c.seg_cf_changes.fetch_add(st.changes, std::memory_order_relaxed);
        if (mixed) c.seg_cf_mixed.fetch_add(1, std::memory_order_relaxed);
    }
    if (flags & kPcAccel) {
        c.seg_accel_cbs.fetch_add(1, std::memory_order_relaxed);
        c.seg_accel_changes.fetch_add(st.changes, std::memory_order_relaxed);
    }
    if (pl.run == Run::Both) {
        c.seg_both_cbs.fetch_add(1, std::memory_order_relaxed);
        c.seg_both_changes.fetch_add(st.changes, std::memory_order_relaxed);
        if (mixed) c.seg_both_mixed.fetch_add(1, std::memory_order_relaxed);
    }
}

// Round 12b (REVIEW-L11 L11-2): the value this call signals on its queue's query-pool completion timeline (reserved once per call; the
// trailing empty merged batch: qp_batches). {null, 0}: none can be given (DRY: nothing is sent; no timeline feature; creation failed).
std::pair<VkSemaphore, uint64_t> qp_reserve(PDev& pd, PQueue& pq) {
    if (pd.dry) return {VK_NULL_HANDLE, 0};
    if (!pq.qdone && !pq.qdone_bad) {
        if (pd.sync.tl_feature) pq.qdone = make_timeline(pd);
        if (!pq.qdone) {
            pq.qdone_bad = true;
            WDB_LOG_WARN("PAIR_KNOB dev=D%u q=%u: no query-pool completion timeline (%s): pools touched whole in Loading or in their first frames never "
                         "run split on this device (counted qp_nosem; REVIEW-L11 L11-2)",
                         pd.index, pq.st.idx, pd.sync.tl_feature ? "creation failed" : "the application did not enable timeline semaphores");
        }
    }
    if (!pq.qdone) return {VK_NULL_HANDLE, 0};
    if (!pq.qp_sig) pq.qp_sig = ++pq.qdone_n;
    return {pq.qdone, pq.qp_sig};
}
// whether the both-card work behind a completion value is done (the merged signal was reached)
bool qp_reached(PDev& pd, uint64_t sem, uint64_t val) {
    DeviceData& dd = *pd.dd;
    const PFN_vkGetSemaphoreCounterValue f = dd.table.GetSemaphoreCounterValue ? dd.table.GetSemaphoreCounterValue : dd.table.GetSemaphoreCounterValueKHR;
    uint64_t v = 0;
    return f && f(dd.device, reinterpret_cast<VkSemaphore>(static_cast<uintptr_t>(sem)), &v) == VK_SUCCESS && v >= val;
}
// a pending whole touch of `pool` by this call (under qp_mu)
void qp_pend_touch(PDev& pd, PQueue& pq, uint64_t pool) {
    const auto [sem, val] = qp_reserve(pd, pq);
    qp_pend_add(pd.qp_pend[pool], handle_key(sem), val, pq.st.idx, &pq.qdone_sent);  // round 13 (L12-2): the queue and its sent watermark
    pd.c.sl_qp_pend.fetch_add(1, std::memory_order_relaxed);
}
// a split list uses `pool` (under qp_mu): its call waits, in front, for every pending whole touch not yet complete; DRY: counted, dropped
void qp_split_use(PDev& pd, PQueue& pq, uint64_t pool) {
    auto it = pd.qp_pend.find(pool);
    if (it == pd.qp_pend.end()) return;
    Counters& c = pd.c;
    QpPend& p = it->second;
    c.sl_qp_xq.fetch_add(qp_pend_xq(p, pq.st.idx), std::memory_order_relaxed);  // round 13 (L12-2): waits on another queue's value
    if (pd.dry) {
        c.sl_qp_wait.fetch_add(qp_pend_sems(p), std::memory_order_relaxed);  // (one per timeline, as round 12b counted)
        pd.qp_pend.erase(it);
        return;
    }
    for (size_t k = 0; k < p.size();) {
        const QpPendEntry e = p[k];
        if (e.sem && !pd.qp_noprune && qp_reached(pd, e.sem, e.val)) {
            c.sl_qp_done.fetch_add(1, std::memory_order_relaxed);
            p.erase(p.begin() + static_cast<std::ptrdiff_t>(k));
            continue;
        }
        if (e.sem) {  // (an unordered entry, sem 0, blocks the split before this is reached)
            const VkSemaphore sv = reinterpret_cast<VkSemaphore>(static_cast<uintptr_t>(e.sem));
            bool have = false;
            for (auto& w : pq.qp_waits)
                if (w.first == sv) {
                    w.second = std::max(w.second, e.val);
                    have = true;
                }
            if (!have) pq.qp_waits.push_back({sv, e.val});
            c.sl_qp_wait.fetch_add(1, std::memory_order_relaxed);
        }
        ++k;
    }
    if (p.empty()) pd.qp_pend.erase(it);
}

// Round 10 (sub-list stage 1, WDB_PAIR_SPLIT=1): the driver's answer for one submitted command buffer (counted in frames), and whether
// its Both placement runs split (pair_logic.h split_decide; counted per answer for the lists placed on both cards in frames).
// Round 11 / 12b: the query-pool rule (pair_logic.h qp_blocks_split, qp_whole_touch): decided under pd.qp_mu for a list with query pools.
void split_place(PDev& pd, PQueue& pq, Phase ph, const PlaceIn& in, const PCb* cb, Place& pl) {
    Counters& c = pd.c;
    const SplitRb* rb = cb && cb->split_rb.valid ? &cb->split_rb : nullptr;
    if (ph == Phase::Frame && rb) {
        c.sl_cbs_frame.fetch_add(1, std::memory_order_relaxed);
        (rb->split ? c.sl_drv_split : c.sl_drv_unsplit).fetch_add(1, std::memory_order_relaxed);
        if (!rb->split && rb->reason < 10) c.sl_reason[rb->reason].fetch_add(1, std::memory_order_relaxed);
        c.sl_owner_work.fetch_add(rb->owner_work, std::memory_order_relaxed);
        c.sl_both_work.fetch_add(rb->both_work, std::memory_order_relaxed);
        c.sl_owner_writes.fetch_add(rb->owner_writes, std::memory_order_relaxed);
        c.sl_forced_both.fetch_add(rb->forced_both, std::memory_order_relaxed);
    }
    SplitIn s;
    s.phase = ph;
    s.run = pl.run;
    s.off = pl.off;
    s.known = cb != nullptr;
    s.flags = in.flags;
    s.exec_both = in.exec_both;
    s.unanchored = in.unanchored;
    s.trace = cb && cb->ntrace;
    s.rt_lists = pd.split_rt;
    s.swap_w = cb && cb->swap_w;  // C4 (WDB_PAIR_IMG_BOTH): a swapchain writer is never split
    if (s.swap_w && ph == Phase::Frame && pl.run == Run::Both) c.sl_swap_whole.fetch_add(1, std::memory_order_relaxed);
    s.info = rb != nullptr;
    s.drv_split = rb && rb->split;
    // round 11 (R11-F1): the list's query pools (one read each); round 12b (L11-3): read, decided and marked under one mutex
    const bool qrule = cb && !cb->qps.empty() && !pd.no_qpool_rule;
    std::unique_lock<std::mutex> lk(pd.qp_mu, std::defer_lock);
    if (qrule && !pd.qp_r11) lk.lock();
    const uint64_t now = pd.frame.load(std::memory_order_relaxed);
    bool held = false;  // round 12b: a pool of it carries kQpWhole, or a pending touch no semaphore orders (not youth alone)
    // round 13: a pool's pending touch whose completion value its queue has not sent yet (L12-2): whole this once, not marked
    bool unsent = false;
    // round 13 (WDB_PAIR_QP_TS): timestamp-only pools are left out of the rule with the knob (ts_pools: the list has one); with it off,
    // whether the rule holds the list only through such pools (ts_block without other_block: it would split with the knob)
    bool ts_pools = false, ts_block = false, other_block = false;
    const auto exempt = [&](uint32_t v) { return qp_exempt(v, pd.qp_ts, pd.qp_ts_test); };
    if (qrule && ph == Phase::Frame)
        for (const auto& e : cb->qps) {
            const uint32_t v = pd.t.qpools.get(e.first);
            if (exempt(v)) {
                ts_pools = true;
                continue;
            }
            const bool blk = qp_blocks_split(v, now);
            if (blk) s.qp_block = true;
            (v & kQpTs ? ts_block : other_block) |= blk;
            if (v & kQpWhole) held = true;
            if (!pd.qp_r11 && !pd.dry) {
                auto it = pd.qp_pend.find(e.first);
                if (it != pd.qp_pend.end() && qp_pend_unordered(it->second)) {
                    if (!s.qp_block && !(v & kQpWhole)) c.sl_qp_nosem.fetch_add(1, std::memory_order_relaxed);
                    s.qp_block = held = true;
                    (v & kQpTs ? ts_block : other_block) = true;
                } else if (it != pd.qp_pend.end() && !blk && qp_pend_unsent(it->second)) {
                    unsent = true;
                }
            }
            if (pd.qp_r11 && s.qp_block) break;  // round 11 read no further
        }
    // L12-2: held back only by a value not yet sent: whole this once (its pools get pending touches below, not marks)
    const bool unsent_only = unsent && !s.qp_block;
    if (unsent_only) s.qp_block = true;
    const SplitWhy w = split_decide(s);
    if (w != SplitWhy::Loading && w != SplitWhy::NotBoth) c.sl_why[static_cast<size_t>(w)].fetch_add(1, std::memory_order_relaxed);
    pl.split = w == SplitWhy::Split;
    pl.sw = static_cast<uint8_t>(w);  // round 13: PAIR_SPLITTIME (the time-weighted split decision)
    if (w == SplitWhy::QueryPool && unsent_only) c.sl_qp_unsent.fetch_add(1, std::memory_order_relaxed);
    if (w == SplitWhy::QueryPool && !pd.qp_ts && ts_block && !other_block && !unsent_only) {  // round 13: freed by WDB_PAIR_QP_TS=1
        pl.qp_ts_would = true;
        c.sl_qp_ts_would.fetch_add(1, std::memory_order_relaxed);
    }
    if (pl.split && ts_pools) {
        pl.qp_ts_split = true;
        c.sl_qp_ts_split.fetch_add(1, std::memory_order_relaxed);
    }
    if (!pl.split && ph == Phase::Frame && pl.run == Run::Both && (in.flags & kPcGpuWait)) c.sl_gw_whole.fetch_add(1, std::memory_order_relaxed);
    if (!qrule) return;
    if (ph == Phase::Loading) {  // round 12b (L11-2): every pool of a list run on both cards in Loading: a pending whole touch
        if (!pd.qp_r11 && pl.run == Run::Both && pl.off == OffWhy::None)
            for (const auto& e : cb->qps)
                if (!exempt(pd.t.qpools.get(e.first))) qp_pend_touch(pd, pq, e.first);
        return;
    }
    if (ph != Phase::Frame) return;
    if (pl.split) {  // its OWNER-class query commands run on the owner only
        bool any = false;
        for (const auto& e : cb->qps) {
            const uint32_t v = pd.t.qpools.get(e.first);
            if (exempt(v)) continue;  // round 13: BOTH-class on both cards, as a whole list's: not a split use
            any = true;
            if (!(v & kQpSplit) && (pd.t.qpools.update(e.first, kQpSplit) & kQpSplit))
                c.sl_qp_split_pools.fetch_add(1, std::memory_order_relaxed);
            if (!pd.qp_r11) qp_split_use(pd, pq, e.first);  // round 12b (L11-2): after every pending whole touch, on the GPU
            // round 13 (REVIEW-L12 L12-3, counted only): the pool's last ONE-card touch was on the other card in an earlier frame
            auto l1 = pd.qp_last1.find(e.first);
            if (l1 != pd.qp_last1.end() && l1->second.first != in.owner && l1->second.second < now)
                c.sl_qp_xcard.fetch_add(1, std::memory_order_relaxed);
        }
        if (any) c.sl_qp_split_lists.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (pl.run != Run::Both || pl.off != OffWhy::None) {
        // round 13 (L12-3): a list on ONE card in a frame: its pools' last one-card touch (card, frame)
        if (pl.run != Run::Both && !pd.qp_r11)
            for (const auto& e : cb->qps)
                if (!exempt(pd.t.qpools.get(e.first))) pd.qp_last1[e.first] = {pl.card, now};
        return;
    }
    // whole on both cards: every query command of it runs on both cards
    c.sl_qp_whole_lists.fetch_add(1, std::memory_order_relaxed);
    bool mix = false;
    for (const auto& e : cb->qps) {
        const uint32_t v = pd.t.qpools.get(e.first);
        if (exempt(v)) continue;  // round 13: a timestamp-only pool (WDB_PAIR_QP_TS=1) is not under the rule
        if (v & kQpSplit) mix = true;
        if (pd.qp_r11) {  // round 11 exactly: a list kept whole by the pool rule marks nothing (REVIEW-L11 L11-1)
            if (w != SplitWhy::QueryPool && v && !(v & kQpWhole)) {
                pd.t.qpools.update(e.first, kQpWhole);
                c.sl_qp_taint_sub.fetch_add(1, std::memory_order_relaxed);
            }
            continue;
        }
        if ((unsent_only && w == SplitWhy::QueryPool) || qp_whole_touch(w, held, v, now) == QpTouch::Pend) {  // (round 13, L12-2: held once by an unsent value: ordered too)
            qp_pend_touch(pd, pq, e.first);  // a young pool of a list held back solely by youth: ordered before its first split use
        } else if (!(v & kQpWhole) && pd.t.qpools.update(e.first, kQpWhole)) {  // round 12b (L11-1): whatever the reason (an unknown pool,
            c.sl_qp_taint_sub.fetch_add(1, std::memory_order_relaxed);             // value 0, cannot be marked: it always blocks as young)
            if (w == SplitWhy::QueryPool) c.sl_qp_taint_qp.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (!mix) return;
    c.sl_qp_mix.fetch_add(1, std::memory_order_relaxed);
    if (pd.dry) return;  // DRY: card B executes nothing (counted: what a two-card run would stop at)
    c.sl_qp_stop.fetch_add(1, std::memory_order_relaxed);
    pl.run = Run::Owner;  // the list runs on card A alone and pair mode stops at this submit (as every OffWhy)
    pl.card = kCardA;
    pl.twin = false;
    pl.off = OffWhy::QueryMix;
}

// Round 11 (REVIEW10B R10B-L3 / L4, WDB_PAIR_XWAIT only; counted, as planned, so DRY measures what a two-card run would do): a list in a
// frame placed on card A or on both cards that writes a host-visible image or transform feedback into a host-visible buffer (L3); a list
// with a GPU-side wait whose waited object (an event, a query pool) a list placed on card B or on both cards in an earlier frame wrote,
// by where it runs (L4; then this list's own event / pool writes are noted, by where it runs).
void l34_count(PDev& pd, Phase ph, const PCb* cb, const Place& pl, uint32_t flags) {
    if (!cb || ph != Phase::Frame) return;
    Counters& c = pd.c;
    const bool both = pl.run == Run::Both;
    const bool on_a = both || pl.card == kCardA;
    const bool on_b = both || pl.card == kCardB;
    // round 12 (descriptor buffers): the layer cannot see which image a storage-image descriptor in a descriptor buffer names; while any
    // image in host-visible memory lives such a list counts as writing one (the safe side), counted apart in PAIR_EXT db_l3
    const bool db_img = (flags & kPcDescBuf) && pd.hv_img_live.load(std::memory_order_relaxed) > 0;
    if (on_a && (cb->hv_img || db_img)) c.l3_hv_img.fetch_add(1, std::memory_order_relaxed);
    if (on_a && db_img && !cb->hv_img) c.db_l3.fetch_add(1, std::memory_order_relaxed);
    if (on_a && cb->xfb_hv) c.l3_xfb_hv.fetch_add(1, std::memory_order_relaxed);
    if (flags & kPcGpuWait) {
        bool wb = false;
        for (const auto& e : cb->evs)
            if ((e.second & kUseWait) && (pd.t.events.get(e.first) & kEvWb)) wb = true;
        for (const auto& e : cb->qps)
            if ((e.second & kUseWait) && (pd.t.qpools.get(e.first) & kQpWb)) wb = true;
        if (wb) (both ? c.l4_gw_both_wb : on_a ? c.l4_gw_a_wb : c.l4_gw_b).fetch_add(1, std::memory_order_relaxed);
    }
    if (!on_b) return;
    for (const auto& e : cb->evs)
        if ((e.second & kUseW) && !(pd.t.events.get(e.first) & kEvWb)) pd.t.events.add(e.first, kEvKnown | kEvWb);
    for (const auto& e : cb->qps)
        if ((e.second & (kUseW | kUseBoth)) && !(pd.t.qpools.get(e.first) & kQpWb)) pd.t.qpools.update(e.first, kQpWb);
}

// Round 16 (WDB_PAIR_CF_OTHER=twin|twinhv; pair_cfother.h, M16-PICTURE.md): the knob's decision for one placed list, counted (frames only;
// the decision is Frame-only by cf_candidate). Returns true when the list was moved to its owner (its twin on the other card).
bool cfo_place(PDev& pd, Phase ph, const PlaceIn& in, const PCb* cb, bool unanchored, Place& pl) {
    const CfWhy w = cf_decide(pd.cfo, in, pl, cb ? cb->ndisp : 0);
    if (w == CfWhy::NotCand || ph != Phase::Frame) return false;
    CfoCounters& c = pd.cfoc;
    c.cand.fetch_add(1, std::memory_order_relaxed);
    if (w != CfWhy::Treat) {
        c.left[static_cast<size_t>(w)].fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    cf_apply(pl, in.owner);
    c.treated.fetch_add(1, std::memory_order_relaxed);
    (pl.card == kCardB ? c.owner_b : c.owner_a).fetch_add(1, std::memory_order_relaxed);
    if (unanchored) c.unanch.fetch_add(1, std::memory_order_relaxed);
    if (in.flags & kPcTs) c.ts.fetch_add(1, std::memory_order_relaxed);
    if (in.flags & kCfBlock) c.mz_block.fetch_add(1, std::memory_order_relaxed);
    return true;
}
// After the split decision and the twin choice: what a treated list became, and (twinhv) a twin with host-visible copies sent for a list the
// knob did not treat (must not happen).
void cfo_after(PDev& pd, bool treated, bool send, const PCb* cb, const Place& pl) {
    CfoCounters& c = pd.cfoc;
    if (!treated) {
        c.mz_hv_other.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (pl.run == Run::Both) c.mz_both.fetch_add(1, std::memory_order_relaxed);
    if (pl.split) c.mz_split.fetch_add(1, std::memory_order_relaxed);
    if (pl.off != OffWhy::None) c.mz_off.fetch_add(1, std::memory_order_relaxed);
    if (send) c.twin_sent.fetch_add(1, std::memory_order_relaxed);
    if (pd.cfo_hv && cb) {
        if (cb->cfo_hv_in) c.hv_lists.fetch_add(1, std::memory_order_relaxed);
        c.hv_out_treated.fetch_add(cb->cfo_hv_out, std::memory_order_relaxed);
    }
}

// The command buffers of one application batch, placed (no lock: CbMap), and counted. Returns the first `off` placement, or None.
// twins[i]: the twin to submit for command buffer i (null: none, or WDB_TEST_PAIR_NO_TWIN).
OffWhy place_batch(PDev& pd, PQueue& pq, Phase ph, uint8_t owner, bool unanchored, const AppView& a, std::vector<CbIn>& out,
                   std::vector<VkCommandBuffer>& twins) {
    OffWhy off = OffWhy::None;
    Counters& c = pd.c;
    const uint32_t n = a.ncb;
    out.resize(n);
    twins.assign(n, VK_NULL_HANDLE);
    const bool hvs = pd.hv_storage_live.load(std::memory_order_relaxed) > 0;
    for (uint32_t i = 0; i < n; ++i) {
        PlaceIn in;
        in.phase = ph;
        in.owner = owner;
        in.exec_both = pd.exec_both;
        in.img_both = pd.img_both;            // SN2-IMAGE-STATE-PLAN.md P2 (kPcImgW is read only with it)
        in.unanchored = unanchored;
        in.conflict = pd.conflict;
        const PCb* cb = pd.t.cbs.find(reinterpret_cast<uintptr_t>(a.cb(i)));
        in.known = cb != nullptr;
        in.flags = cb ? cb->flags : 0;
        in.big = cb && pd.count_work && is_big(pd.big, cb->ndisp, cb->ndraw, cb->flags);  // ruling 89d
        in.twin_ok = !(cb && cb->twin_bad);
        in.solo = pd.solo;
        in.no_accel_rule = pd.no_accel_rule;  // round 5: WDB_PAIR_ONECARD=solo (a one-card pattern; Loading stays both)
        in.rt = pd.rt;                        // round 6 (F2): ray tracing shown: no buffer writer on one card outside solo
        in.no_rt_rule = pd.no_rt_rule;
        in.no_hv_rule = pd.no_hv_rule;        // round 6 (F4 / F9)
        const bool twin = cb && cb->twin_live && !cb->twin_bad && cb->twin_cmds > 0;
        out[i].place = place_cb(in);
        if (pd.img_both && ph == Phase::Frame && (in.flags & kPcImgW)) {  // WDB_PAIR_IMG_BOTH: counted only
            if (out[i].place.img_moved && out[i].place.run == Run::Both) c.why_imgw.fetch_add(1, std::memory_order_relaxed);
            if (in.flags & kPcEvent) c.img_event_kept.fetch_add(1, std::memory_order_relaxed);
        }
        if (pd.rec_gw && cb && ph == Phase::Frame && (in.flags & kPcGpuWait) && (in.flags & kPcQRead)) {
            // round 14 (M14-GPUWAIT.md, PAIR_GWB): a list that waits on the GPU for query results: where it runs; WDB_PAIR_GPUWAIT_B=1 moves
            // the card-A frame's one to card B (pair_logic.h gw_to_b)
            Place& pl = out[i].place;
            c.gwb_lists.fetch_add(1, std::memory_order_relaxed);
            const GwWhy w = gw_to_b(in, pl, cb->hv_side, cb->gw_rb);
            if (w == GwWhy::Move && pd.gw_b) {
                gw_apply(pl);
                c.gwb_moved.fetch_add(1, std::memory_order_relaxed);
            } else if (w == GwWhy::Move) {
                c.gwb_would.fetch_add(1, std::memory_order_relaxed);
            } else if (w == GwWhy::Side) {
                c.gwb_a_side.fetch_add(1, std::memory_order_relaxed);
            } else if (w == GwWhy::Dst) {
                c.gwb_a_dst.fetch_add(1, std::memory_order_relaxed);
            } else if (pl.run == Run::Both) {
                c.gwb_both.fetch_add(1, std::memory_order_relaxed);
            } else if (pl.card == kCardB) {
                c.gwb_b_own.fetch_add(1, std::memory_order_relaxed);
            } else {
                c.gwb_a_other.fetch_add(1, std::memory_order_relaxed);
            }
        }
        // round 16 (WDB_PAIR_CF_OTHER=twin|twinhv, pair_cfother.h): a selected event-free conflict on its owner, before the split decision
        const bool cfo_t = cf_places(pd.cfo.mode) && cfo_place(pd, ph, in, cb, unanchored, out[i].place);
        if (pd.split_on()) split_place(pd, pq, ph, in, cb, out[i].place);  // round 10: off by default (place.split stays false)
        if (pd.wset && cb && cb->ws && ph == Phase::Frame && ((in.flags & kPcBufw) || (pd.img_both && (in.flags & kPcImgW))))
            pd.wset->submit(*cb->ws, cb->dsig, pd.frame.load(std::memory_order_relaxed));  // WDB_PAIR_DIAG_WSET: a buffer writer's write set (counted only)
        if (pd.po && cb) po_submit(pd, pq, ph, *cb, out[i].place);       // round 19: counted only (WDB_PAIR_PIPE_OWNER / DIAG_PIPES / SPV)
        if (pd.xwait) l34_count(pd, ph, cb, out[i].place, in.flags);    // round 11 (R10B-L3 / L4): counted only
        if ((in.flags & kPcDescBuf) && ph == Phase::Frame) {  // round 12 (PAIR_EXT): lists that bound descriptor buffers
            c.db_lists.fetch_add(1, std::memory_order_relaxed);
            (out[i].place.run == Run::Both ? c.db_lists_both : c.db_lists_one).fetch_add(1, std::memory_order_relaxed);
            if (hv_store(in.flags) & kPcHvStore) c.db_hvstore.fetch_add(1, std::memory_order_relaxed);
        }
        if (cb && (cb->flags & kPcAccel)) {  // round 5: acceleration-structure lists (PAIR_ACCEL)
            if (ph == Phase::Loading) {
                c.accel_loading.fetch_add(1, std::memory_order_relaxed);
            } else {
                c.cb_accel.fetch_add(1, std::memory_order_relaxed);
                if (out[i].place.run == Run::Both) c.accel_both.fetch_add(1, std::memory_order_relaxed);
                if (out[i].place.accel_moved) c.accel_moved.fetch_add(1, std::memory_order_relaxed);
                if (hv_store(cb->flags) & kPcSide) c.accel_side.fetch_add(1, std::memory_order_relaxed);
                if (out[i].place.off == OffWhy::AccelEvent) c.accel_off.fetch_add(1, std::memory_order_relaxed);
            }
            c.as_build.fetch_add(cb->as_build, std::memory_order_relaxed);
            c.as_update.fetch_add(cb->as_update, std::memory_order_relaxed);
            c.as_cmds.fetch_add(cb->as_cmds, std::memory_order_relaxed);
            c.as_indirect.fetch_add(cb->as_indirect, std::memory_order_relaxed);
            c.as_copy.fetch_add(cb->as_copy, std::memory_order_relaxed);
            c.as_copy_mem.fetch_add(cb->as_copy_mem, std::memory_order_relaxed);
        }
        if (cb && cb->as_props) c.as_props.fetch_add(cb->as_props, std::memory_order_relaxed);
        if (cb) {  // round 6 (PAIR_ACCEL): F2, F3, F4, F9
            const Place& pl = out[i].place;
            if (pl.rt_moved) c.rt_moved.fetch_add(1, std::memory_order_relaxed);
            if (pl.off == OffWhy::RtBufwEvent) c.rt_off.fetch_add(1, std::memory_order_relaxed);
            if (cb->flags & kPcAccelHv) c.as_hv.fetch_add(1, std::memory_order_relaxed);
            if (pl.off == OffWhy::AccelShared) c.as_hv_off.fetch_add(1, std::memory_order_relaxed);
            if (cb->as_compact) c.as_compact.fetch_add(cb->as_compact, std::memory_order_relaxed);
            if (cb->as_props_compact) {
                c.as_props_compact.fetch_add(cb->as_props_compact, std::memory_order_relaxed);
                if (ph == Phase::Frame && pl.run == Run::Both && pl.off == OffWhy::None)
                    c.as_props_compact_both.fetch_add(cb->as_props_compact, std::memory_order_relaxed);
            }
            if (cb->as_ser_hv) c.as_ser_hv.fetch_add(cb->as_ser_hv, std::memory_order_relaxed);
            if (cb->as_addr_unknown) c.as_addr_unknown.fetch_add(cb->as_addr_unknown, std::memory_order_relaxed);
        }
        if (cb && cb->ntrace) {
            c.cb_trace.fetch_add(1, std::memory_order_relaxed);
            c.trace_cmds.fetch_add(cb->ntrace, std::memory_order_relaxed);
        }
        if (out[i].place.solo) c.cb_solo.fetch_add(1, std::memory_order_relaxed);
        if (in.flags & kPcGpuWait) {  // round 8 (R10-F6, WDB_PAIR_XWAIT only): where a list with a GPU-side wait runs
            if (out[i].place.run != Run::Both) c.gw_one.fetch_add(1, std::memory_order_relaxed);
            else (ph == Phase::Loading ? c.gw_both_loading : c.gw_both_frame).fetch_add(1, std::memory_order_relaxed);
        }
        if (cb && pd.segmodel && ph == Phase::Frame) seg_count(pd, *cb, out[i].place, in.flags);  // stage 0: PAIR_SEGMODEL
        const bool send = twin && out[i].place.run == Run::Owner && out[i].place.twin;  // the plan has a twin for it
        if (cfo_t || (pd.cfo_hv && send && cb->cfo_hv_in)) cfo_after(pd, cfo_t, send, cb, out[i].place);  // round 16: counted
        out[i].has_twin = send && !pd.no_twin;
        if (out[i].has_twin) twins[i] = cb->twin;
        if (send && pd.no_twin) c.twins_dropped.fetch_add(1, std::memory_order_relaxed);
        if (out[i].place.off != OffWhy::None && off == OffWhy::None) off = out[i].place.off;
        c.cat[static_cast<size_t>(category(out[i].place, send))].fetch_add(1, std::memory_order_relaxed);
        if (const uint32_t w = both_why(in, out[i].place)) {
            if (w & kWhyLoading) c.why_loading.fetch_add(1, std::memory_order_relaxed);
            if (w & kWhyExecBoth) c.why_exec.fetch_add(1, std::memory_order_relaxed);
            if (w & kWhyBufwBind) c.why_bufw_bind.fetch_add(1, std::memory_order_relaxed);
            if (w & kWhyBufwDst) c.why_bufw_dst.fetch_add(1, std::memory_order_relaxed);
            if (w & kWhyBufwXfb) c.why_bufw_xfb.fetch_add(1, std::memory_order_relaxed);
            if (w & kWhyTwinBad) c.why_twin_bad.fetch_add(1, std::memory_order_relaxed);
            if (w & kWhyTsBoth) c.why_ts_both.fetch_add(1, std::memory_order_relaxed);
            if (w & kWhyUnanchored) pq.x.both_unanchored.fetch_add(1, std::memory_order_relaxed);
            if (w & kWhyCfHvDst) c.why_cf_hvdst.fetch_add(1, std::memory_order_relaxed);
            if (w & kWhyLoadingSide) c.why_loading_side.fetch_add(1, std::memory_order_relaxed);
            if (w & kWhyCfAll) c.why_cf_all.fetch_add(1, std::memory_order_relaxed);
            if (w & kWhyLoadingEvent) c.why_loading_event.fetch_add(1, std::memory_order_relaxed);
        }
        if (const uint32_t w = conflict_both_why(in, out[i].place)) {  // G1: conflicts on both cards, by reason
            if (w & kPcQuery) c.cfb_query.fetch_add(1, std::memory_order_relaxed);
            if (w & kPcMarker) c.cfb_marker.fetch_add(1, std::memory_order_relaxed);
            if (w & kPcHvDst) c.cfb_hvdst.fetch_add(1, std::memory_order_relaxed);
            if (w & kPcHvStore) c.cfb_hvstore.fetch_add(1, std::memory_order_relaxed);
        }
        if (out[i].place.cf_event) c.cf_event_kept.fetch_add(1, std::memory_order_relaxed);
        if (out[i].place.cf_sized && ph == Phase::Frame) {  // ruling 89d: by size and by where it ran
            const bool both = out[i].place.run == Run::Both;
            (out[i].place.cf_big ? (both ? c.cf_big_both : c.cf_big_owner) : (both ? c.cf_small_both : c.cf_small_owner))
                .fetch_add(1, std::memory_order_relaxed);
        }
        if (const uint32_t w = conflict_why(in, out[i].place)) {
            if (w & kPcQuery) c.cf_query.fetch_add(1, std::memory_order_relaxed);
            if (w & kPcEvent) c.cf_event.fetch_add(1, std::memory_order_relaxed);
            if (w & kPcMarker) c.cf_marker.fetch_add(1, std::memory_order_relaxed);
            if (w & kPcHvDst) c.cf_hvdst.fetch_add(1, std::memory_order_relaxed);
            if (w & kPcHvStore) c.cf_hvstore.fetch_add(1, std::memory_order_relaxed);
        }
        if (hv_store(in.flags) & kPcSide) c.cbs_side.fetch_add(1, std::memory_order_relaxed);
        if (in.flags & kPcTs) c.cbs_ts.fetch_add(1, std::memory_order_relaxed);
        if (hvs && (in.flags & kPcBufw)) c.bufw_hvs.fetch_add(1, std::memory_order_relaxed);
        if (send) {
            c.twins_sub.fetch_add(1, std::memory_order_relaxed);
            c.twin_cmds_sub.fetch_add(cb->twin_cmds, std::memory_order_relaxed);
        }
    }
    c.cbs.fetch_add(n, std::memory_order_relaxed);
    pq.x.cbs.fetch_add(n, std::memory_order_relaxed);
    return off;
}

void split_line(PDev& pd, const void* q, uint64_t frame, uint8_t owner, const std::string& shape, uint32_t waits, uint32_t sigs) {
    const uint64_t n = pd.c.split_lines.fetch_add(1, std::memory_order_relaxed);
    if (!split_sampled(n)) return;
    WDB_LOG_DEBUG("PAIR_SPLIT dev=D%u q=%p frame=%" PRIu64 " owner=%s shape=%s waits=%u sigs=%u dry=%d shadow=%d n=%" PRIu64, pd.index, q, frame,
                  card_name(owner), shape.c_str(), waits, sigs, pd.dry ? 1 : 0, pd.sync.shadow ? 1 : 0, n);
}

VkResult after_call(PDev& pd, VkResult r) {
    if (r < 0) {
        pd.c.submit_errors.fetch_add(1, std::memory_order_relaxed);
        if (pd.paired && !pd.fatal.load()) poll_info(pd, "submit_error");
    }
    if (pd.fatal.load()) return r < 0 ? r : VK_ERROR_DEVICE_LOST;
    return r;
}

// What one driver call sends; prepared under guarded(), sent outside it (guard.h: the driver call happens exactly once).
template <class Info>
struct Prep {
    Build b;
    std::vector<Info> out;
    uint64_t frame = 0;     // round 4 (PIPE / APPWAIT records): the frame the call was attributed to, its queue's index
    uint32_t qidx = 0;
    PQueue* pq = nullptr;   // round 12b: its queue (the query-pool completion signal must be sent even on the exception path)
    uint64_t qsig = 0;      // round 13 (L12-2): the completion value this call signals (0: none): the queue's sent watermark after the call
};

// Round 12b (REVIEW-L11 L11-2): the call's query-pool order batches. In front: one empty batch (both cards: its waits hold every later batch
// of the queue on both cards, INTERFACE.md 2.2) waiting for the completion values of the pending whole touches of the pools this call's
// split lists use. At the end: one empty batch, merged scope, signalling the queue's completion timeline with the value pending touches
// of this call recorded (reached when the queue's work up to it is done on both cards). Neither under DRY (nothing is reserved there).
// `waits`: false on the pair-off path (card A only from now on: nothing to order).
// Returns the completion value signalled (0: none).
template <class Info>
uint64_t qp_batches(PDev& pd, PQueue& pq, Build& b, std::vector<Info>& out, bool waits) {
    uint64_t sent = 0;
    constexpr bool v1 = std::is_same_v<Info, VkSubmitInfo>;
    if (waits && !pq.qp_waits.empty()) {
        Info x{};
        if constexpr (v1) {
            x.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
            b.sems.emplace_back();
            b.stages.emplace_back();
            b.vals.emplace_back();
            for (const auto& w : pq.qp_waits) {
                b.sems.back().push_back(w.first);
                b.stages.back().push_back(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
                b.vals.back().push_back(w.second);
            }
            auto t = sinit<VkTimelineSemaphoreSubmitInfo>(VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO);
            t.waitSemaphoreValueCount = static_cast<uint32_t>(b.vals.back().size());
            t.pWaitSemaphoreValues = b.vals.back().data();
            b.tls.push_back(t);
            x.waitSemaphoreCount = static_cast<uint32_t>(b.sems.back().size());
            x.pWaitSemaphores = b.sems.back().data();
            x.pWaitDstStageMask = b.stages.back().data();
            x.pNext = b.tag(kCardBoth, &b.tls.back());
        } else {
            x.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2;
            b.ssis.emplace_back();
            for (const auto& w : pq.qp_waits) {
                auto si = sinit<VkSemaphoreSubmitInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO);
                si.semaphore = w.first;
                si.value = w.second;
                si.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
                b.ssis.back().push_back(si);
            }
            x.waitSemaphoreInfoCount = static_cast<uint32_t>(b.ssis.back().size());
            x.pWaitSemaphoreInfos = b.ssis.back().data();
            x.pNext = b.tag(kCardBoth, nullptr);
        }
        out.insert(out.begin(), x);
        count_both_ways(pd, kCardBoth, true);
        count_kind(pd, OKind::Empty, EKind::Wait);
    }
    if (pq.qp_sig && pq.qdone) {
        Info x{};
        if constexpr (v1) {
            x.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
            b.sems.emplace_back(1, pq.qdone);
            b.vals.emplace_back(1, pq.qp_sig);
            auto t = sinit<VkTimelineSemaphoreSubmitInfo>(VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO);
            t.signalSemaphoreValueCount = 1;
            t.pSignalSemaphoreValues = b.vals.back().data();
            b.tls.push_back(t);
            x.signalSemaphoreCount = 1;
            x.pSignalSemaphores = b.sems.back().data();
            x.pNext = b.tag(kCardBoth, &b.tls.back());
        } else {
            x.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2;
            auto si = sinit<VkSemaphoreSubmitInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO);
            si.semaphore = pq.qdone;
            si.value = pq.qp_sig;
            si.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            b.ssis.emplace_back(1, si);
            x.signalSemaphoreInfoCount = 1;
            x.pSignalSemaphoreInfos = b.ssis.back().data();
            x.pNext = b.tag(kCardBoth, nullptr);
        }
        out.push_back(x);
        count_both_ways(pd, kCardBoth, true);
        count_kind(pd, OKind::Empty, EKind::Sig);
        pd.c.sl_qp_sigs.fetch_add(1, std::memory_order_relaxed);
        sent = pq.qp_sig;
    }
    pq.qp_sig = 0;
    pq.qp_waits.clear();
    return sent;
}

void add_ticks(std::atomic<uint64_t>& a, uint64_t from, uint64_t to) {
    if (from && to > from) a.fetch_add(to - from, std::memory_order_relaxed);
}

void add_counts(PDev& pd, PQueue& pq, const SyncCount& n) {
    SyncCounters& c = pd.sync.c;
    auto add = [](std::atomic<uint64_t>& a, uint32_t v) {
        if (v) a.fetch_add(v, std::memory_order_relaxed);
    };
    add(c.sh_waits, n.sh_waits);
    add(c.sh_free, n.sh_free);
    add(c.kept, n.kept);
    add(c.kept_known, n.kept_known);
    add(c.kept_unreached, n.kept_unreached);
    add(c.in_both, n.in_both);
    add(c.both_percard, n.both_percard);
    add(c.bin_both, n.bin_both);
    add(c.bin_b, n.bin_b);
    add(c.bin_sink, n.bin_sink);
    add(c.bin_kept, n.bin_kept);
    add(c.sinks, n.sinks);
    add(c.sinks_pre, n.sinks_pre);
    add(c.empty_sig, n.empty_sig);
    add(c.empty_app, n.empty_app);
    add(c.empty_waits, n.empty_waits);
    add(c.empty_signals, n.empty_signals);
    add(c.owed, n.owed);
    add(c.owed_used, n.owed_used);
    add(c.owed_app, n.owed_app);
    add(c.lean_w, n.lean_w);
    add(c.wait_dup, n.wait_dup);
    add(c.wait_other, n.wait_other);
    add(c.lean_owed, n.lean_owed);
    add(c.lean_owed_used, n.lean_owed_used);
    add(c.owe_other, n.owe_other);
    add(c.owe_other_used, n.owe_other_used);
    add(c.owe_other_sink, n.owe_other_sink);
    add(c.lean_w_one, n.lean_w_one);
    add(c.wait_other_unseen, n.wait_other_unseen);
    add(c.shadow_sigs, n.shadow_sigs);
    add(pd.c.xw_xq, n.xw_xq);  // round 8 (row 2)
    add(pd.c.xw_xq_dedup, n.xw_xq_dedup);
    add(pd.ps.comp, n.ps_comp);  // round 18 (PAIR_PSCOPE comp)
    if (pd.cs_active) add(pd.cs.comp, n.ps_comp);  // round 22 (PAIR_CSCOPE comp: the same lane waits; the two knobs never act together)
    add(pq.x.sinks, n.sinks);
    add(pq.x.sh_waits, n.sh_waits);
    add(pq.x.kept, n.kept);
    add(pq.x.empty_app, n.empty_app);
}

// ---- the batches of one call, before they become Vulkan structs --------------------------------------------------------------
struct CallPlan {
    std::vector<OBatch> b;
    std::vector<uint32_t> app;   // the application batch each driver batch is made from (UINT32_MAX: the fence's empty batch)
    std::vector<bool> keep;      // the application batch passes as it is (tag in front)
};
constexpr uint32_t kNoApp = UINT32_MAX;

// One application batch's plan is "the application's own batch": one batch, its own command buffers, waits and signals unchanged.
bool unchanged(const std::vector<OBatch>& v, const AppView& a) {
    if (v.size() != 1 || a.ci.app_tag) return false;
    const OBatch& b = v[0];
    if (b.shadow || b.wait_other || b.d7 || b.scoped()) return false;  // G2: an owed waitOtherCard needs the rebuilt tag; spec-4 forms too
    if (a.ncb ? (b.kind != OKind::App || b.first != 0 || b.count != a.ncb) : b.kind != OKind::Empty) return false;
    if (b.app_signals != (a.nsig > 0)) return false;
    if (b.waits.size() != a.nwait) return false;
    for (uint32_t j = 0; j < a.nwait; ++j)
        if (b.waits[j].shadow || b.waits[j].app != j) return false;
    return true;
}

// ---- P4-DIAG G: ghost mode (WDB_PAIR_DRY=3, SN2-FASTER-AFR.md C6b) --------------------------------------------------------------------
// DRY=2's plan, then routed so that one card runs card A's real stream: a card-B command buffer is dropped unless it holds a query, an event,
// a buffer marker, a write into host-visible memory (a copy, or a shader store: hv_store), a store through a device address or a GPU-side wait
// (an application command buffer the layer holds no record of, or one that ran a secondary the layer has no state for, is kept too: the safe
// side). One whose only side effect is timestamps is replaced on card A by its replay stub (pair_cmd.cpp ts_stub_build). The classes:
// pair_logic.h ghost_cls. Placement is not touched: this runs on the plan after place_batch / plan_sync, where dry_sync would run.
GhostCls ghost_class(const PDev& pd, const PCb* cb) {
    if (!cb) return GhostCls::Keep;
    return ghost_cls(cb->flags, !cb->tsn_bad && cb->tsstub_ok && !cb->tsn.empty(), pd.ghost_test_drop);
}
// Rules 1-3: batches for card A or both cards are sent tagged A; a card-B application batch keeps its side-effect command buffers on A (runs
// of them, in order); its waits and signals ride on the first / last kept piece, or on a sink on A when those pieces are dropped; a twin batch
// for card A stays a batch of command buffers on A; a twin batch for card B is a sink on A when it carries waits or signals (as dry_sync), else gone.
// Returns the twin batches for card B that were removed or replaced.
uint32_t ghost_route(PDev& pd, const std::vector<AppView>& views, CallPlan& cp) {
    uint32_t gone = 0;
    std::vector<OBatch> out;
    std::vector<uint32_t> app_out;
    out.reserve(cp.b.size());
    auto put = [&](OBatch b, uint32_t ai) {
        b.tag = kCardA;  // `card` still names the shadow timeline it signals (L[q][A] and L[q][B] stay apart)
        out.push_back(std::move(b));
        app_out.push_back(ai);
    };
    for (size_t k = 0; k < cp.b.size(); ++k) {
        OBatch b = std::move(cp.b[k]);
        const uint32_t ai = cp.app[k];
        if (b.kind == OKind::Twin) {
            if (b.card == kCardA) {
                pd.c.ghost_twin_a.fetch_add(1, std::memory_order_relaxed);
                put(std::move(b), ai);
                continue;
            }
            ++gone;
            if (b.waits.empty() && !b.shadow && !b.app_signals) continue;
            b.kind = OKind::Sink;
            b.count = 0;
            put(std::move(b), ai);
            continue;
        }
        if (b.kind != OKind::App || b.card != kCardB || !b.count || ai == kNoApp) {
            put(std::move(b), ai);
            continue;
        }
        const AppView& a = views[ai];
        std::vector<char> keep(b.count, 0);
        uint32_t nkeep = 0, nstub = 0, nwrites = 0, nover = 0, nnostub = 0;
        for (uint32_t j = 0; j < b.count; ++j) {
            const PCb* cb = pd.t.cbs.find(reinterpret_cast<uintptr_t>(a.cb(b.first + j)));
            switch (ghost_class(pd, cb)) {
                case GhostCls::Drop: break;
                case GhostCls::Over:
                    if (cb && cb->tsstub_skipped) ++nnostub;  // classed stub-able after all: kept whole (stub_or never sees it)
                    else ++nover;
                    [[fallthrough]];
                case GhostCls::Keep: keep[j] = 1; ++nkeep; break;
                case GhostCls::Stub:
                    keep[j] = 2;
                    ++nstub;
                    for (const PCb::TsNote& e : cb->tsn) nwrites += e.n ? 0 : 1;
                    break;
            }
        }
        pd.c.ghost_kept_side.fetch_add(nkeep, std::memory_order_relaxed);
        pd.c.ghost_ts_stub.fetch_add(nstub, std::memory_order_relaxed);
        pd.c.ghost_ts_writes.fetch_add(nwrites, std::memory_order_relaxed);
        pd.c.ghost_ts_overflow.fetch_add(nover, std::memory_order_relaxed);
        pd.c.ghost_ts_nostub.fetch_add(nnostub, std::memory_order_relaxed);
        pd.c.ghost_dropped_cbs.fetch_add(b.count - nkeep - nstub, std::memory_order_relaxed);
        cp.keep[ai] = false;  // the application's batch no longer goes as it is
        std::vector<OBatch> pieces;
        ghost_pieces(b, keep, pieces);
        for (OBatch& p : pieces) put(std::move(p), ai);
    }
    cp.b = std::move(out);
    cp.app = std::move(app_out);
    return gone;
}

// Plans every application batch of the call (under pd.sync.mu): the shadow plan or the stage-2 plan, the records of every signal,
// the fence's batch, the sinks' command buffer. `per` / views: the placements and the batches.
void plan_call(PDev& pd, PQueue& pq, uint64_t frame, uint8_t owner, const std::vector<AppView>& views, const std::vector<std::vector<CbIn>>& per,
               bool fence, const void* q, bool presenter, CallPlan& cp) {
    SyncState& sy = pd.sync;
    const uint32_t n = static_cast<uint32_t>(views.size());
    cp.keep.assign(n, false);
    // round 18 (WDB_PAIR_PRESENT_SCOPE=owner, pair_pscope.h): the application signals of present semaphores sent with the owner card's scope
    // (bit k of own_bits[i]: application batch i's k-th signal); decided per signal below, applied after the spec-4 forms. Knob merged:
    // nothing of this runs (ps_knob false).
    std::vector<uint64_t> own_bits;
    bool ps_limit_ok = true;
    if (pd.ps_knob) {
        own_bits.assign(n, 0);
        uint32_t most = 0;
        for (const AppView& a : views) most = std::max(most, a.nsig);
        ps_limit_ok = most + 2 <= VK_PAIR_MAX_SIGNAL_SCOPES_WDB;  // the forms4 condition below (it also bounds k < 64)
    }
    // round 22 (WDB_PAIR_CHAIN_SCOPE=card, pair_cscope.h): the application signals of learned chain semaphores sent with card B's scope (bit k
    // of cs_bits[i]); decided per signal below, applied after the spec-4 forms. Knob merged: nothing of this runs (cs_knob false).
    std::vector<uint64_t> cs_bits;
    bool cs_limit_ok = true;
    if (pd.cs_knob) {
        cs_bits.assign(n, 0);
        uint32_t most = 0;
        for (const AppView& a : views) most = std::max(most, a.nsig);
        cs_limit_ok = most + 2 <= VK_PAIR_MAX_SIGNAL_SCOPES_WDB;
    }
    for (uint32_t i = 0; i < n; ++i) {
        const AppView& a = views[i];
        std::vector<OBatch> v;
        SigRec rec;
        rec.q = pq.st.idx;
        rec.frame = frame;
        std::vector<WaitIn> wi(a.nwait);
        for (uint32_t j = 0; j < a.nwait; ++j) {
            const VkSemaphore s = a.wsem(j);
            wi[j].timeline = is_timeline_locked(pd, s);
            wi[j].unseen = !seen_locked(pd, s);
            wi[j].stage = a.wstage(j);
            wi[j].sem = handle_key(s);
            wi[j].value = a.wval(j);
            // the book stays right for attribution with shadows off too (a binary is consumed by its wait)
            wi[j].rec = wi[j].timeline ? sy.book.find(handle_key(s), a.wval(j)) : sy.book.take_binary(handle_key(s));
            // G4: what is counted as which kind
            (wi[j].timeline ? sy.c.waits_tl : sy.c.waits_bin).fetch_add(1, std::memory_order_relaxed);
            if (wi[j].rec) (wi[j].timeline ? sy.c.waits_tl_rec : sy.c.waits_bin_rec).fetch_add(1, std::memory_order_relaxed);
            // round 18: a GPU wait on a present semaphore: merged for good from now on (its consumer here gets plan_sync's compensation
            // when this signal was owner-scoped: wi[j].rec->own)
            if (pd.ps_knob && !wi[j].timeline && (sy.psems.is_learned(wi[j].sem) || sy.psems.is_demoted(wi[j].sem))) {
                pd.ps.gpu_waits.fetch_add(1, std::memory_order_relaxed);
                if (sy.psems.demote(wi[j].sem)) pd.ps.demoted.fetch_add(1, std::memory_order_relaxed);
            }
            // round 22: a GPU wait on a binary: a chain semaphore is learned by its own queue's waits and demoted for good by any other
            // consumer (its consumer here gets plan_sync's compensation when this signal was card-scoped: wi[j].rec->own)
            if (pd.cs_active && !wi[j].timeline) {
                if (wi[j].rec && wi[j].rec->cs) {
                    pd.cs.consumed.fetch_add(1, std::memory_order_relaxed);
                    if (wi[j].rec->q != pq.st.idx) pd.cs.consumed_other.fetch_add(1, std::memory_order_relaxed);
                }
                const bool was = sy.csems.is_learned(wi[j].sem);
                if (sy.csems.on_wait(wi[j].sem, wi[j].rec.has_value(), wi[j].rec ? wi[j].rec->q : kHostQ, pq.st.idx))
                    pd.cs.demoted.fetch_add(1, std::memory_order_relaxed);
                else if (!was && sy.csems.is_learned(wi[j].sem))
                    pd.cs.learned.fetch_add(1, std::memory_order_relaxed);
            }
            if (wi[j].unseen) {
                sy.c.waits_unseen.fetch_add(1, std::memory_order_relaxed);
                if (sy.unseen_logged.size() < 8 &&
                    std::find(sy.unseen_logged.begin(), sy.unseen_logged.end(), wi[j].sem) == sy.unseen_logged.end()) {
                    sy.unseen_logged.push_back(wi[j].sem);
                    WDB_LOG_INFO("PAIR_SEM_UNSEEN dev=D%u sem=0x%" PRIx64 " q=%u frame=%" PRIu64 " value=%" PRIu64 " v2=%d: a wait on a semaphore the "
                                 "layer never saw created: counted binary (the safe side)",
                                 pd.index, wi[j].sem, pq.st.idx, frame, wi[j].value, a.s2 ? 1 : 0);
                }
            }
        }
        if (sy.shadow) {
            // DRY=1: every batch runs on card A as the application made it (below): the waits are kept in the plan, so nothing is owed or
            // rewritten that the sent batches would not carry. DRY=2: the rewrite is active and waits for both lanes' values (all work
            // runs on card A)
            SyncOpts o = sy.opts;
            if (pd.dry_level == Dry::App) o.keep_waits = true;
            if (pd.dry_level == Dry::Rewrite) o.both_lanes = true;
            o.xwait = pd.xwait && !pd.dry;  // round 8: row 2 (card B also waits card A's share of another queue's producer when it wrote shared memory)
            SyncOut so = plan_sync(pq.st, plan_batch(per[i], false, false), wi, a.nsig > 0, o, frame);
            add_counts(pd, pq, so.n);
            v = std::move(so.b);
            rec = so.rec;
        } else {
            SyncCount cnt;
            v = lean_plan(pq.st, plan_batch(per[i], false, false), wi, a.nsig > 0, cnt, pd.split_wait_batch ? SplitWait::Batch : SplitWait::Other, pd.no_owed);
            add_counts(pd, pq, cnt);
        }
        if (pd.xwait && (!pd.dry || pd.dry_level == Dry::App)) {
            // PM-2 (WDB_PAIR_XWAIT=1): card B waits explicitly for card A's earlier shared-memory writes on this queue (row 1), and, round 8,
            // for those card A waited for on other queues (inherited); the record of this batch's signals carries xa for the card-B waits
            // of other queues (row 2, plan_sync). Before the records: they carry it. Round 8: under DRY=1 too, for the counts only (DRY=1 sends
            // every application batch as it is, below: what a real run would add is counted in PAIR_XWAIT, nothing of it is sent).
            XwaitCount xc;
            const bool bda = pd.hv_bda_live.load(std::memory_order_relaxed) > 0;
            uint64_t addr = 0;
            rec.xa = xwait_plan(pq.st, v, wi, sy.shadow, [&](const OBatch& b) {
                for (uint32_t j = b.first; j < b.first + b.count && j < a.ncb; ++j) {
                    const PCb* cb = pd.t.cbs.find(reinterpret_cast<uintptr_t>(a.cb(j)));
                    if (!cb || (hv_store(cb->flags) & (kPcSide | kPcTs | kPcQRead))) return true;  // (an unknown one: the safe side;
                    // round 8: a query-result copy reads a pool the other card may reset next)
                    // row 12: a store through a buffer device address while host-visible memory with device addresses lives (the layer
                    // cannot see the address: any such store may land in shared memory)
                    if (bda && (cb->flags & kPcAddrStore)) {
                        ++addr;
                        return true;
                    }
                }
                return false;
            }, xc);
            pd.c.xw_marks.fetch_add(xc.marks, std::memory_order_relaxed);
            pd.c.xw_flags.fetch_add(xc.flags, std::memory_order_relaxed);
            pd.c.xw_sinks.fetch_add(xc.sinks, std::memory_order_relaxed);
            pd.c.xw_had.fetch_add(xc.had, std::memory_order_relaxed);
            pd.c.xw_inherit.fetch_add(xc.inherit, std::memory_order_relaxed);
            pd.c.xw_addr.fetch_add(addr, std::memory_order_relaxed);
            if (rec.xa && a.nsig) pd.c.xw_rec_xa.fetch_add(1, std::memory_order_relaxed);
        }
        // round 18: the shape of this application batch's plan, for its present semaphore signals (computed once, only when one is decided)
        std::optional<PsShape> shape;
        std::optional<PsShape> cs_shape;  // round 22: the same test for card B (kept_off)
        for (uint32_t k = 0; k < a.nsig; ++k) {
            const VkSemaphore s = a.ssem(k);
            if (is_timeline_locked(pd, s)) {
                sy.book.timeline(handle_key(s), a.sval(k), rec);
            } else if (pd.ps_knob) {
                SigRec r = rec;
                const uint64_t key = handle_key(s);
                PsSigIn in;
                in.active = pd.ps_active && sy.shadow;  // REVIEW-L22 L22-1 note (round 18): after a run-time PAIR_SYNC_OFF, merged (inactive)
                in.learned = sy.psems.is_learned(key);
                in.demoted = sy.psems.is_demoted(key);
                PsWhy why = PsWhy::Unlearned;
                if (in.learned || in.demoted || !in.active) {
                    if (!shape) shape = ps_shape(v, wi, owner);
                    in.frame = frame;
                    in.presenter = presenter;
                    in.limit_ok = ps_limit_ok && k < 64;
                    in.shape = *shape;
                    in.pending_other = sy.book.own_pending(other_card(owner), frame > kPsPendingFrames ? frame - kPsPendingFrames : 0);
                    why = ps_decide(in);
                }
                r.ps_why = static_cast<uint8_t>(why);
                if (why == PsWhy::Owner) {
                    r.own = owner;
                    own_bits[i] |= 1ull << k;
                    pd.ps.sig_owner.fetch_add(1, std::memory_order_relaxed);
                } else if (in.learned || in.demoted) {
                    pd.ps.sig_merged.fetch_add(1, std::memory_order_relaxed);
                }
                sy.book.binary(key, r);
            } else if (pd.cs_knob) {
                // round 22 (WDB_PAIR_CHAIN_SCOPE=card): a learned chain semaphore's signal with card B's scope alone (pair_cscope.h cs_decide)
                SigRec r = rec;
                const uint64_t key = handle_key(s);
                const bool learned = sy.csems.is_learned(key), demoted = sy.csems.is_demoted(key);
                const bool counted = learned || demoted || sy.csems.is_cand(key) || pd.cs_test_nolearn;
                CsWhy why = CsWhy::Inactive;
                if (pd.cs_active && sy.shadow) {  // REVIEW-L22 L22-1: after a run-time PAIR_SYNC_OFF (lean plan: no lanes, no forms4): merged, counted inactive
                    if (!cs_shape) cs_shape = ps_shape(v, wi, kChainCard);
                    CsSigIn in;
                    in.active = true;
                    in.learned = learned || pd.cs_test_nolearn;     // the control narrows every recorded binary
                    in.demoted = demoted && !pd.cs_test_nolearn;
                    in.frame = frame;
                    in.limit_ok = cs_limit_ok && k < 64;
                    in.shape = *cs_shape;
                    if (pd.cs_test_nolearn) in.shape = PsShape{};  // the control: no shape test either
                    why = cs_decide(in);
                }
                if (why == CsWhy::Card) {
                    r.own = kChainCard;
                    r.cs = 1;
                    cs_bits[i] |= 1ull << k;
                }
                if (counted) {
                    pd.cs.sigs.fetch_add(1, std::memory_order_relaxed);
                    (why == CsWhy::Card ? pd.cs.card : pd.cs.merged).fetch_add(1, std::memory_order_relaxed);
                    pd.cs.why[static_cast<size_t>(why)].fetch_add(1, std::memory_order_relaxed);
                }
                sy.book.binary(key, r);
            } else {
                sy.book.binary(handle_key(s), rec);
            }
            sy.c.records.fetch_add(1, std::memory_order_relaxed);
        }
        if (v.size() > 1) {
            pd.c.splits.fetch_add(1, std::memory_order_relaxed);
            split_line(pd, q, frame, owner, shape_of(v), a.nwait, a.nsig);
        }
        cp.keep[i] = unchanged(v, a);
        for (OBatch& b : v) {
            cp.b.push_back(std::move(b));
            cp.app.push_back(i);
        }
    }
    if (fence && fence_needs_batch(cp.b)) {
        OBatch e;
        e.kind = OKind::Empty;
        e.ek = EKind::Fence;
        cp.b.push_back(e);
        cp.app.push_back(kNoApp);
        sy.c.fence_batches.fetch_add(1, std::memory_order_relaxed);
    }
    // round 10: the driver batches that carry (DRY: would carry) the frame's owner: application batches for both cards of split runs
    if (pd.split_on())
        for (size_t k = 0; k < cp.b.size(); ++k) {
            const OBatch& d = cp.b[k];
            if (d.kind != OKind::App || d.card != kCardBoth || !d.count || cp.app[k] == kNoApp) continue;
            const std::vector<CbIn>& v = per[cp.app[k]];
            if (d.first < v.size() && v[d.first].place.split) {
                pd.c.sl_owner_batches.fetch_add(1, std::memory_order_relaxed);
                pd.c.sl_owner_cbs.fetch_add(d.count, std::memory_order_relaxed);
            }
        }
    // planned (what a real run sends)
    for (const OBatch& d : cp.b) {
        count_batch(pd, d.kind == OKind::Empty ? kCardBoth : d.card, d.kind == OKind::Empty || d.kind == OKind::Sink);
        if (d.kind == OKind::Empty && !d.waits.empty()) pd.c.batches_wait.fetch_add(1, std::memory_order_relaxed);
        if (d.kind == OKind::Twin) pd.c.batches_twin.fetch_add(1, std::memory_order_relaxed);
    }
    pq.x.batches.fetch_add(cp.b.size(), std::memory_order_relaxed);
    if (pd.dry_level == Dry::Rewrite && sy.shadow) {
        // DRY=2: every batch tagged card A; twin batches become sinks on A (or go); card B executes nothing
        const uint64_t gone = pd.ghost ? ghost_route(pd, views, cp) : dry_sync(cp.b, &cp.app);  // ghost mode (P4-DIAG G): the same, card B's lists dropped
        pd.c.dry_twin_batches.fetch_add(gone, std::memory_order_relaxed);
    } else if (pd.dry) {
        // DRY=1 (and DRY=2 without the shadow timelines): each application batch as it is, tagged card A (ruling 81f: on card A alone
        // the plan's extra batches only cost driver time)
        if (pd.ghost) {  // P4-DIAG G: ghost was asked but the shadow plan is gone: card A runs everything (PAIR_STATS ghost=0)
            pd.c.ghost_fallback.fetch_add(n, std::memory_order_relaxed);
            if (!pd.ghost_warned) {
                pd.ghost_warned = true;  // (under sync.mu)
                WDB_LOG_WARN("PAIR_GHOST_FALLBACK dev=D%u: the shadow plan is off, so WDB_PAIR_DRY=3 routes as DRY=1 (card A runs every command buffer; "
                             "ghost_fallback counts the batches) (first time only)",
                             pd.index);
            }
        }
        uint64_t tw = 0;
        for (const OBatch& d : cp.b) tw += d.kind == OKind::Twin;
        pd.c.dry_twin_batches.fetch_add(tw, std::memory_order_relaxed);
        cp.b.clear();
        cp.app.clear();
        for (uint32_t i = 0; i < n; ++i) {
            OBatch d;
            d.kind = views[i].ncb ? OKind::App : OKind::Empty;
            d.card = kCardA;
            d.tag = kCardA;
            d.count = views[i].ncb;
            cp.b.push_back(d);
            cp.app.push_back(i);
            cp.keep[i] = true;
        }
    }
    // spec-4 forms (WDB_PAIR_FORMS=auto, driver spec >= 4; pair_sync.h forms4): on the shadow plan (real runs and DRY=2), after
    // dry_sync. The batches_* counts above stay the spec-3 plan's; the drv_* counts are what is sent. Not when an application batch has
    // so many signals that its scopes would pass the driver's limit (64) with the two shadow signals added (none seen in games).
    if (pd.forms4 && sy.shadow && pd.dry_level != Dry::App) {
        uint32_t most = 0;
        for (const AppView& a : views) most = std::max(most, a.nsig);
        if (most + 2 <= VK_PAIR_MAX_SIGNAL_SCOPES_WDB) {
            const bool had_fence = !cp.app.empty() && cp.app.back() == kNoApp;
            if (had_fence) {  // the fence carrier is decided again below (the forms leave no this-card batch scope)
                cp.b.pop_back();
                cp.app.pop_back();
            }
            const F4Count f = forms4(cp.b, &cp.app);
            pd.c.f4_sinks_d7.fetch_add(f.sinks_d7, std::memory_order_relaxed);
            pd.c.f4_sinks_gone.fetch_add(f.sinks_gone, std::memory_order_relaxed);
            pd.c.f4_empties_gone.fetch_add(f.empties_gone + (had_fence ? 1u : 0u), std::memory_order_relaxed);
            if (fence && fence_needs_batch(cp.b)) {  // (not reached: kept for the rule's sake)
                OBatch e;
                e.kind = OKind::Empty;
                e.ek = EKind::Fence;
                if (pd.dry) e.tag = kCardA;
                cp.b.push_back(e);
                cp.app.push_back(kNoApp);
            }
        }
    }
    // round 18 (WDB_PAIR_PRESENT_SCOPE=owner): the owner-scoped signals on the batch that carries their application batch's signals (after the
    // forms: the batch they were merged into). ps_decide made them only where the forms ran (active: shadow plan, spec 4, not DRY; limit_ok).
    for (uint32_t i = 0; i < own_bits.size(); ++i) {
        if (!own_bits[i]) continue;
        bool placed = false;
        for (size_t k = 0; k < cp.b.size(); ++k)
            if (cp.app[k] == i && cp.b[k].app_signals) {
                WDB_ASSERT_PAIR(!cp.b[k].shadow);  // emit() lists a shadow signal first: never with the spec-4 forms
                cp.b[k].own_mask = own_bits[i];
                cp.b[k].own_card = owner;
                placed = true;
                break;
            }
        cp.keep[i] = false;
        // (not reached: the signal then stays merged, which covers the owner's share too; the record says owner: counted, safe)
        if (!placed) pd.ps.nocarrier.fetch_add(1, std::memory_order_relaxed);
    }
    // round 22 (WDB_PAIR_CHAIN_SCOPE=card): the card-scoped chain signals on the batch that carries their application batch's signals (after the
    // forms). Never on the same batch as round 18's bits: the two knobs never act on one device (cs_inactive_why "pscope").
    for (uint32_t i = 0; i < cs_bits.size(); ++i) {
        if (!cs_bits[i]) continue;
        bool placed = false;
        for (size_t k = 0; k < cp.b.size(); ++k)
            if (cp.app[k] == i && cp.b[k].app_signals) {
                WDB_ASSERT_PAIR(!cp.b[k].shadow);
                WDB_ASSERT_PAIR(!cp.b[k].own_mask);
                cp.b[k].own_mask = cs_bits[i];
                cp.b[k].own_card = kChainCard;
                cp.b[k].own_cs = true;
                placed = true;
                break;
            }
        cp.keep[i] = false;
        // (not reached: the signal then stays merged, which covers card B's share too; the record says card B: counted, safe)
        if (!placed) pd.cs.nocarrier.fetch_add(1, std::memory_order_relaxed);
    }
}

// Round 10 (WDB_PAIR_SPLIT=1): the owner a driver batch carries: an application batch tagged both cards whose command buffers run split
// (plan_batch keeps them in their own runs); 0 otherwise, and always under DRY (nothing for card B: a one-card batch runs everything).
uint8_t split_owner(PDev& pd, const OBatch& ob, uint8_t tag, const std::vector<CbIn>* per, uint8_t owner) {
    // C4: ghost mode (DRY=3, accepted with WDB_PAIR_SPLIT only under RADV_PAIR_TEST_SPLIT_ONECARD=1) sends the both-card batches tagged A; they
    // keep the owner, so the driver predicates on A as it would on the non-owner card (a one-card batch runs everything under any other DRY)
    if (!split_owner_ok(pd.split_on(), pd.dry, pd.ghost, ob.kind == OKind::App, ob.card == kCardBoth, tag) || !ob.count || !per || ob.first >= per->size()) return 0;
    const bool split = (*per)[ob.first].place.split;
    for (uint32_t j = ob.first; j < ob.first + ob.count && j < per->size(); ++j) WDB_ASSERT_PAIR((*per)[j].place.split == split);
    if (split && pd.ghost) pd.c.ghost_split_owner.fetch_add(1, std::memory_order_relaxed);  // (ghost: split_owner_ok passed for a both-card batch)
    return split ? owner : 0;
}

// The driver tag of a planned batch (DRY: A; an empty batch: both, the driver acts on both for it anyway).
uint8_t tag_of(const PDev& pd, const OBatch& ob) {
    if (ob.tag) return ob.tag;
    return ob.kind == OKind::Empty && !ob.d7 ? (pd.dry ? kCardA : kCardBoth) : ob.card;  // a tagged empty batch (spec 4): its card
}
// spec 4: the scopes of a batch's signals in the order emit() lists them (the application's, merged; then lanes A and B), when it needs
// any (an empty vector: none)
std::vector<uint32_t> sig_scopes(const PDev& pd, const OBatch& ob, uint32_t napp) {
    std::vector<uint32_t> v;
    if (!ob.scoped()) return v;
    v.assign(napp, VK_PAIR_SIGNAL_SCOPE_MERGED_WDB);
    // round 18 (WDB_PAIR_PRESENT_SCOPE=owner): a present semaphore's signal with the owner card's scope alone (never under DRY: ps_active);
    // WDB_TEST_PAIR_PS_WRONG=1 (negative control) sends the other card's
    if (ob.own_mask && !pd.dry)
        for (uint32_t k = 0; k < napp && k < 64; ++k)
            if ((ob.own_mask >> k) & 1u)
                v[k] = ob.own_cs ? cs_scope(pd.cs_test_wrong)  // round 22: card B's (the control WDB_TEST_PAIR_CS_WRONG: card A's)
                                 : ps_scope(pd.ps_test_wrong ? other_card(ob.own_card) : ob.own_card);
    for (int c = 0; c < 2; ++c)
        if (ob.sig4[c]) v.push_back(sig4_scope(c, pd.dry));
    return v;
}
void count_forms(PDev& pd, const OBatch& ob) {
    if (ob.d7) pd.c.drv_d7.fetch_add(1, std::memory_order_relaxed);
    if (ob.scoped()) pd.c.drv_scoped.fetch_add(1, std::memory_order_relaxed);
}

// The layer's own semaphores of a planned wait or signal.
VkSemaphore shadow_of(PDev& pd, uint32_t q, uint8_t card) {
    const auto& qs = pd.sync.queues;
    return q < qs.size() ? qs[q]->L[cidx(card)] : VK_NULL_HANDLE;
}

// ---- WDB_PAIR_DIAG_GPUTIME / LISTS (pair_diag.h): what the diagnostics know of each command buffer, and the stamps ------------------
// One CbMeta per application command buffer of one application batch (only built when a diagnostic is on).
void make_metas(const PDev& pd, Phase ph, const AppView& a, const std::vector<CbIn>& per, std::vector<CbMeta>& out) {
    out.resize(a.ncb);
    for (uint32_t i = 0; i < a.ncb; ++i) {
        const PCb* cb = pd.t.cbs.find(reinterpret_cast<uintptr_t>(a.cb(i)));
        CbMeta& m = out[i];
        m.cb = a.cb(i);
        m.flags = cb ? cb->flags : 0;
        m.ndraw = cb ? cb->ndraw : 0;
        m.ndisp = cb ? cb->ndisp : 0;
        m.bpm = cb ? cb->bpm : 0;
        m.cls = gcls_of(per[i].place, per[i].has_twin, ph, m.flags);
        m.sw = per[i].place.sw;  // round 13 (PAIR_SPLITTIME)
        m.qp_ts_would = per[i].place.qp_ts_would;
        m.qp_ts_split = per[i].place.qp_ts_split;
        if (cb && cb->split_rb.valid) {
            m.own_w = cb->split_rb.owner_work;
            m.both_w = cb->split_rb.both_work;
        }
        // the signature: the pipelines bound, the class, and for a list that binds none its flags
        uint64_t h = cb ? cb->dsig : 0;
        if (!h) h = 0x9e3779b97f4a7c15ull * (static_cast<uint64_t>(m.flags) + 1);
        m.sig = h ^ (static_cast<uint64_t>(m.cls) << 56);
        if (pd.ghost && pd.sync.shadow && per[i].place.card == kCardB) {  // (after a fallback to the DRY=1 route nothing is dropped or replaced)
            const GhostCls gc = ghost_class(pd, cb);
            m.ghost_side = gc == GhostCls::Keep || gc == GhostCls::Over;  // (a replay stub is not side-effect work)
            m.ghost_stub = gc == GhostCls::Stub;
        }  // P4-DIAG G
        if (cb && cb->dpipes) m.pipes = diag_pipe_hashes(pd, *cb);  // P4-DIAG H
    }
}
// Puts the stamps between the command buffers of one driver batch that runs on one card (x is changed only if it is stamped).
template <class Info>
void stamp_info(PDev& pd, const PQueue& pq, Build& b, Info& x, uint8_t card, uint64_t frame, const CbMeta* meta) {
    if (!pq.known) return;  // the stamp command buffers need the queue's family
    std::vector<VkCommandBuffer> cbs, out;
    if constexpr (std::is_same_v<Info, VkSubmitInfo>) {
        if (!x.commandBufferCount) return;
        cbs.assign(x.pCommandBuffers, x.pCommandBuffers + x.commandBufferCount);
    } else {
        if (!x.commandBufferInfoCount) return;
        for (uint32_t i = 0; i < x.commandBufferInfoCount; ++i) cbs.push_back(x.pCommandBufferInfos[i].commandBuffer);
    }
    if (!diag_stamp(pd, pq.family, pq.st.idx, card, frame, cbs.data(), static_cast<uint32_t>(cbs.size()), meta, out)) return;
    if constexpr (std::is_same_v<Info, VkSubmitInfo>) {
        b.cbs.push_back(std::move(out));
        x.commandBufferCount = static_cast<uint32_t>(b.cbs.back().size());
        x.pCommandBuffers = b.cbs.back().data();
    } else {
        b.cbis.emplace_back();
        for (VkCommandBuffer c : out) {
            auto ci = sinit<VkCommandBufferSubmitInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO);
            ci.commandBuffer = c;
            b.cbis.back().push_back(ci);
        }
        x.commandBufferInfoCount = static_cast<uint32_t>(b.cbis.back().size());
        x.pCommandBufferInfos = b.cbis.back().data();
    }
}

// WDB_PAIR_DIAG_PIPE=2 (round 4): a probe batch, one stamp command buffer tagged with one card (no waits, no signals)
template <class Info>
bool probe_info(PDev& pd, const PQueue& pq, Build& b, uint8_t card, uint64_t frame, Info& x) {
    if (!pq.known) return false;
    const VkCommandBuffer cb = diag_probe(pd, pq.family, pq.st.idx, card, frame);
    if (!cb) return false;
    x = Info{};
    if constexpr (std::is_same_v<Info, VkSubmitInfo>) {
        x.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        b.cbs.emplace_back(1, cb);
        x.commandBufferCount = 1;
        x.pCommandBuffers = b.cbs.back().data();
    } else {
        x.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2;
        auto ci = sinit<VkCommandBufferSubmitInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO);
        ci.commandBuffer = cb;
        b.cbis.emplace_back(1, ci);
        x.commandBufferInfoCount = 1;
        x.pCommandBufferInfos = b.cbis.back().data();
    }
    x.pNext = b.tag(card, nullptr);
    return true;
}
// Puts probes for card B then card A at position `at` of `out` (before a both-card batch) or at its end (after it).
template <class Info>
void probes(PDev& pd, const PQueue& pq, Build& b, uint64_t frame, std::vector<Info>& out, size_t at) {
    for (uint8_t card : {kCardB, kCardA}) {
        Info x{};
        if (!probe_info(pd, pq, b, card, frame, x)) continue;
        out.insert(out.begin() + static_cast<std::ptrdiff_t>(at), x);
        ++at;
    }
}
template <class Info>
uint32_t ncbs(const Info& x) {
    if constexpr (std::is_same_v<Info, VkSubmitInfo>) return x.commandBufferCount;
    else return x.commandBufferInfoCount;
}

// ---- vkQueueSubmit -------------------------------------------------------------------------------------------------------------
// Pair mode off: refused at entry, a stop under DRY (card A, everything as the application made it), or the fatal state. Round 6 (M5-REVIEW
// F1): after a fatal stop the batches go where off_route says: card A in a two-card pattern (it ran every buffer writer and structure
// list), the pattern's card in a one-card pattern (card B under b: it ran everything since Loading; card A holds nothing of the frames),
// or, after a driver-side loss under b, nowhere: the batches keep their waits, signals and fence, tagged card A, without command buffers.
OffRoute route_now(const PDev& pd) { return off_route(pd.pattern, pd.fatal.load(), pd.dry, !pd.driver_bad.load(), pd.off_to_a); }
void count_route(PDev& pd, const OffRoute& r, uint32_t napp_cbs) {
    if (!napp_cbs) return;
    if (r.drop_cbs) pd.c.off_dropped.fetch_add(1, std::memory_order_relaxed);
    else if (r.card == kCardB) pd.c.off_b.fetch_add(1, std::memory_order_relaxed);
}
void a_path1(PDev& pd, uint32_t n, const VkSubmitInfo* s, Prep<VkSubmitInfo>& p) {
    pd.c.a_path_submits.fetch_add(1, std::memory_order_relaxed);
    const OffRoute r = route_now(pd);
    Build& b = p.b;
    std::vector<VkSubmitInfo>& out = p.out;
    out.assign(n ? n : 1, VkSubmitInfo{});
    if (!n) {
        out[0] = sinit<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
        out[0].pNext = b.tag(r.card, nullptr);
        count_both_ways(pd, r.card, true);
        count_kind(pd, OKind::Empty, EKind::AppEmpty);
    }
    for (uint32_t i = 0; i < n; ++i) {
        out[i] = s[i];
        out[i].pNext = b.tag(r.card, s[i].pNext);
        count_route(pd, r, s[i].commandBufferCount);
        if (r.drop_cbs) {
            out[i].commandBufferCount = 0;
            out[i].pCommandBuffers = nullptr;
        }
        count_both_ways(pd, r.card, out[i].commandBufferCount == 0);
        count_kind(pd, out[i].commandBufferCount ? OKind::App : OKind::Empty, EKind::AppEmpty);
    }
}
void a_path2(PDev& pd, uint32_t n, const VkSubmitInfo2* s, Prep<VkSubmitInfo2>& p) {
    pd.c.a_path_submits.fetch_add(1, std::memory_order_relaxed);
    const OffRoute r = route_now(pd);
    Build& b = p.b;
    std::vector<VkSubmitInfo2>& out = p.out;
    out.assign(n ? n : 1, VkSubmitInfo2{});
    if (!n) {
        out[0] = sinit<VkSubmitInfo2>(VK_STRUCTURE_TYPE_SUBMIT_INFO_2);
        out[0].pNext = b.tag(r.card, nullptr);
        count_both_ways(pd, r.card, true);
        count_kind(pd, OKind::Empty, EKind::AppEmpty);
    }
    for (uint32_t i = 0; i < n; ++i) {
        out[i] = s[i];
        out[i].pNext = b.tag(r.card, s[i].pNext);
        count_route(pd, r, s[i].commandBufferInfoCount);
        if (r.drop_cbs) {
            out[i].commandBufferInfoCount = 0;
            out[i].pCommandBufferInfos = nullptr;
        }
        count_both_ways(pd, r.card, out[i].commandBufferInfoCount == 0);
        count_kind(pd, out[i].commandBufferInfoCount ? OKind::App : OKind::Empty, EKind::AppEmpty);
    }
}
void a_path(PDev& pd, uint32_t n, const VkSubmitInfo* s, Prep<VkSubmitInfo>& p) { a_path1(pd, n, s, p); }
void a_path(PDev& pd, uint32_t n, const VkSubmitInfo2* s, Prep<VkSubmitInfo2>& p) { a_path2(pd, n, s, p); }

// Driver structs of one planned batch.
// P4-DIAG G: the replay stub of the application's command buffer `cb` when `use` (the command buffer itself when it has none: the safe side)
VkCommandBuffer stub_or(const PDev& pd, VkCommandBuffer cb, char use) {
    if (!use) return cb;
    const PCb* p = pd.t.cbs.find(reinterpret_cast<uintptr_t>(cb));
    return p && p->tsstub && p->tsstub_ok ? p->tsstub : cb;
}
void emit(PDev& pd, PQueue& pq, Build& b, const OBatch& ob, const AppView* a, const std::vector<VkCommandBuffer>* twins, VkCommandBuffer sink,
          uint8_t owner, std::vector<VkSubmitInfo>& out) {
    auto x = sinit<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
    const uint32_t napp = ob.app_signals && a ? a->nsig : 0u;
    const uint32_t ns = (ob.shadow ? 1u : 0u) + napp + (ob.sig4[0] ? 1u : 0u) + (ob.sig4[1] ? 1u : 0u);
    const uint32_t nw = static_cast<uint32_t>(ob.waits.size());
    bool tl = a && a->ci.tl;
    std::vector<uint64_t>* waitv = nullptr;
    if (nw) {
        b.sems.emplace_back();
        b.stages.emplace_back();
        b.vals.emplace_back();
        auto& sv = b.sems.back();
        auto& st = b.stages.back();
        auto& vv = b.vals.back();
        waitv = &vv;
        for (const OWait& w : ob.waits) {
            if (w.shadow || w.sem) {
                sv.push_back(w.sem ? reinterpret_cast<VkSemaphore>(static_cast<uintptr_t>(w.sem)) : shadow_of(pd, w.q, w.card));
                const uint64_t m = w.stage;
                st.push_back((m && !(m >> 32)) ? static_cast<VkPipelineStageFlags>(m) : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
                vv.push_back(w.value);
                tl = true;
            } else {
                sv.push_back(a->wsem(w.app));
                st.push_back(a->s1->pWaitDstStageMask ? a->s1->pWaitDstStageMask[w.app] : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
                vv.push_back(a->wval(w.app));
            }
        }
        x.waitSemaphoreCount = nw;
        x.pWaitSemaphores = sv.data();
        x.pWaitDstStageMask = st.data();
    }
    if (ob.kind == OKind::App && !ob.stub.empty()) {  // ghost mode: some of the command buffers go as their replay stubs
        b.cbs.emplace_back();
        for (uint32_t k = 0; k < ob.count; ++k) b.cbs.back().push_back(stub_or(pd, a->s1->pCommandBuffers[ob.first + k], ob.stub[k]));
        x.commandBufferCount = ob.count;
        x.pCommandBuffers = b.cbs.back().data();
    } else if (ob.kind == OKind::App) {
        x.commandBufferCount = ob.count;
        x.pCommandBuffers = a->s1->pCommandBuffers + ob.first;
    } else if (ob.kind == OKind::Twin) {
        b.cbs.emplace_back();
        for (uint32_t k = ob.first; k < ob.first + ob.count; ++k)
            if ((*twins)[k]) b.cbs.back().push_back((*twins)[k]);
        x.commandBufferCount = static_cast<uint32_t>(b.cbs.back().size());
        x.pCommandBuffers = b.cbs.back().data();
    } else if (ob.kind == OKind::Sink && sink) {
        b.cbs.emplace_back(1, sink);
        x.commandBufferCount = 1;
        x.pCommandBuffers = b.cbs.back().data();
    }
    std::vector<uint64_t>* sigv = nullptr;
    if (ns) {
        b.sems.emplace_back();
        b.vals.emplace_back();
        auto& sv = b.sems.back();
        sigv = &b.vals.back();
        if (ob.shadow) {
            sv.push_back(shadow_of(pd, pq.st.idx, ob.card));
            sigv->push_back(ob.shadow);
            tl = true;
        }
        if (ob.app_signals && a)
            for (uint32_t k = 0; k < a->nsig; ++k) {
                sv.push_back(a->ssem(k));
                sigv->push_back(a->sval(k));
            }
        for (int c = 0; c < 2; ++c)  // spec 4: the shadow signals with their card's scope (sig_scopes), after the application's
            if (ob.sig4[c]) {
                sv.push_back(shadow_of(pd, pq.st.idx, card_at(c)));
                sigv->push_back(ob.sig4[c]);
                tl = true;
            }
        x.signalSemaphoreCount = ns;
        x.pSignalSemaphores = sv.data();
    }
    const void* next = nullptr;
    if (tl && (nw || ns)) {
        auto t = sinit<VkTimelineSemaphoreSubmitInfo>(VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO);
        if (nw) {
            t.waitSemaphoreValueCount = nw;
            t.pWaitSemaphoreValues = waitv->data();
        }
        if (ns) {
            t.signalSemaphoreValueCount = ns;
            t.pSignalSemaphoreValues = sigv->data();
        }
        b.tls.push_back(t);
        next = &b.tls.back();
    }
    next = b.frame(a ? a->ci.frame : nullptr, next);
    if (ob.d7 || ob.scoped()) next = b.batch_info(ob.d7, sig_scopes(pd, ob, napp), next);  // spec 4
    const uint8_t card = tag_of(pd, ob);
    x.pNext = b.tag(card, next, ob.this_card(), ob.wait_other && !pd.dry, owner);
    out.push_back(x);
    count_sent(pd, card);
    count_kind(pd, ob.kind, ob.ek);
    count_forms(pd, ob);
}
void emit(PDev& pd, PQueue& pq, Build& b, const OBatch& ob, const AppView* a, const std::vector<VkCommandBuffer>* twins, VkCommandBuffer sink,
          uint8_t owner, std::vector<VkSubmitInfo2>& out) {
    auto x = sinit<VkSubmitInfo2>(VK_STRUCTURE_TYPE_SUBMIT_INFO_2);
    if (a && (ob.kind == OKind::App || ob.kind == OKind::Twin)) x.flags = a->s2->flags;
    const uint32_t nw = static_cast<uint32_t>(ob.waits.size());
    if (nw) {
        b.ssis.emplace_back();
        auto& v = b.ssis.back();
        for (const OWait& w : ob.waits) {
            if (w.shadow || w.sem) {
                auto si = sinit<VkSemaphoreSubmitInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO);
                si.semaphore = w.sem ? reinterpret_cast<VkSemaphore>(static_cast<uintptr_t>(w.sem)) : shadow_of(pd, w.q, w.card);
                si.value = w.value;
                si.stageMask = w.stage ? w.stage : VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
                v.push_back(si);
            } else {
                v.push_back(a->s2->pWaitSemaphoreInfos[w.app]);
            }
        }
        x.waitSemaphoreInfoCount = nw;
        x.pWaitSemaphoreInfos = v.data();
    }
    if (ob.kind == OKind::App && !ob.stub.empty()) {  // ghost mode: some of the command buffers go as their replay stubs
        b.cbis.emplace_back();
        for (uint32_t k = 0; k < ob.count; ++k) {
            VkCommandBufferSubmitInfo ci = a->s2->pCommandBufferInfos[ob.first + k];
            if (ob.stub[k]) {
                ci.pNext = nullptr;
                ci.commandBuffer = stub_or(pd, ci.commandBuffer, true);
            }
            b.cbis.back().push_back(ci);
        }
        x.commandBufferInfoCount = ob.count;
        x.pCommandBufferInfos = b.cbis.back().data();
    } else if (ob.kind == OKind::App) {
        x.commandBufferInfoCount = ob.count;
        x.pCommandBufferInfos = a->s2->pCommandBufferInfos + ob.first;
    } else if (ob.kind == OKind::Twin) {
        b.cbis.emplace_back();
        for (uint32_t k = ob.first; k < ob.first + ob.count; ++k) {
            if (!(*twins)[k]) continue;
            VkCommandBufferSubmitInfo ti = a->s2->pCommandBufferInfos[k];  // the application's device mask (none on a pair device)
            ti.pNext = nullptr;
            ti.commandBuffer = (*twins)[k];
            b.cbis.back().push_back(ti);
        }
        x.commandBufferInfoCount = static_cast<uint32_t>(b.cbis.back().size());
        x.pCommandBufferInfos = b.cbis.back().data();
    } else if (ob.kind == OKind::Sink && sink) {
        auto ci = sinit<VkCommandBufferSubmitInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO);
        ci.commandBuffer = sink;
        b.cbis.emplace_back(1, ci);
        x.commandBufferInfoCount = 1;
        x.pCommandBufferInfos = b.cbis.back().data();
    }
    // (plan_sync never puts a shadow signal and the application's signals on one batch: signalScope is per batch)
    WDB_ASSERT_PAIR(!(ob.shadow && ob.app_signals && a && a->nsig));
    if (ob.shadow) {
        auto si = sinit<VkSemaphoreSubmitInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO);
        si.semaphore = shadow_of(pd, pq.st.idx, ob.card);
        si.value = ob.shadow;
        si.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        b.ssis.emplace_back(1, si);
        x.signalSemaphoreInfoCount = 1;
        x.pSignalSemaphoreInfos = b.ssis.back().data();
    } else if (ob.scoped()) {  // spec 4: the application's signals (merged), then the shadow signals with their card's scope
        b.ssis.emplace_back();
        auto& v = b.ssis.back();
        if (ob.app_signals && a) v.assign(a->s2->pSignalSemaphoreInfos, a->s2->pSignalSemaphoreInfos + a->nsig);
        for (int c = 0; c < 2; ++c)
            if (ob.sig4[c]) {
                auto si = sinit<VkSemaphoreSubmitInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO);
                si.semaphore = shadow_of(pd, pq.st.idx, card_at(c));
                si.value = ob.sig4[c];
                si.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
                v.push_back(si);
            }
        x.signalSemaphoreInfoCount = static_cast<uint32_t>(v.size());
        x.pSignalSemaphoreInfos = v.data();
    } else if (ob.app_signals && a) {
        x.signalSemaphoreInfoCount = a->nsig;
        x.pSignalSemaphoreInfos = a->s2->pSignalSemaphoreInfos;
    }
    const uint8_t card = tag_of(pd, ob);
    const void* next = b.frame(a ? a->ci.frame : nullptr, nullptr);
    if (ob.d7 || ob.scoped()) next = b.batch_info(ob.d7, sig_scopes(pd, ob, ob.app_signals && a ? a->nsig : 0u), next);  // spec 4
    x.pNext = b.tag(card, next, ob.this_card(), ob.wait_other && !pd.dry, owner);
    out.push_back(x);
    count_sent(pd, card);
    count_kind(pd, ob.kind, ob.ek);
    count_forms(pd, ob);
}

template <class Info>
void prep(PDev& pd, VkQueue q, uint32_t n, const Info* s, VkFence fence, Prep<Info>& p) {
    pd.c.submits.fetch_add(1, std::memory_order_relaxed);
    pd.c.app_batches.fetch_add(n, std::memory_order_relaxed);
    if (!pd.on.load()) return a_path(pd, n, s, p);
    if (pd.test_throw_at && pd.c.submits.load(std::memory_order_relaxed) == pd.test_throw_at)
        throw std::runtime_error("WDB_TEST_PAIR_THROW_AT");  // ruling 81d test: the exception path of the submit
    SyncState& sy = pd.sync;
    const uint64_t t0 = stamp(pd);
    std::vector<AppView> views(n);
    for (uint32_t i = 0; i < n; ++i) views[i] = view(s[i]);

    // 1. frame attribution (design 3.5 / PMR-7): the thread's processor edges and the GPU waits on recorded signals
    PQueue* pq = nullptr;
    Attr at;
    {
        const auto lk = lock_counted(sy.mu, pd.c.syn, pd.c.syn_cont);  // round 15: counted
        pq = &queue_locked(pd, q);
        ThreadEdges& te = thread_edges(pd);
        std::vector<Edge> edges = te.v;
        te.clear();
        for (const AppView& a : views)
            for (uint32_t j = 0; j < a.nwait; ++j) {
                const VkSemaphore sem = a.wsem(j);
                const std::optional<SigRec> r =
                    is_timeline_locked(pd, sem) ? sy.book.find(handle_key(sem), a.wval(j)) : sy.book.peek_binary(handle_key(sem));
                if (r && r->q != kHostQ) edges.push_back({r->q, r->frame, Rule::GpuWait});
            }
        AttrIn in;
        in.counter = pd.frame.load();
        in.presenter = sy.presenter.load(std::memory_order_relaxed) == thread_id();
        in.q = pq->st.idx;
        in.edges = edges.data();
        in.nedges = edges.size();
        at = attribute(in);
    }
    XqCount& x = pq->x;
    x.submits.fetch_add(1, std::memory_order_relaxed);
    x.rule[static_cast<size_t>(at.rule)].fetch_add(1, std::memory_order_relaxed);
    if (at.ahead) x.ahead.fetch_add(1, std::memory_order_relaxed);
    if (at.same_q) x.same_q.fetch_add(at.same_q, std::memory_order_relaxed);
    const uint64_t frame = at.frame;
    p.frame = frame;
    p.qidx = pq->st.idx;
    p.pq = pq;
    pq->qp_sig = 0;  // round 12b: this call's query-pool order (split_place fills them)
    pq->qp_waits.clear();
    const Phase ph = phase_of(frame);
    const uint8_t owner = frame_owner(pd.pattern, frame);

    // 2. placement
    std::vector<std::vector<CbIn>> per(n);
    std::vector<std::vector<VkCommandBuffer>> twins(n);
    OffWhy off = OffWhy::None;
    for (uint32_t i = 0; i < n; ++i) {
        const OffWhy o = place_batch(pd, *pq, ph, owner, at.unanchored, views[i], per[i], twins[i]);
        if (off == OffWhy::None) off = o;
    }
    // WDB_PAIR_DIAG_*: per command buffer what the diagnostics need (class, signature); LISTS logs each new conflict signature
    std::vector<std::vector<CbMeta>> metas;
    const bool stamping = diag_stamping(pd);
    const bool probing = stamping && diag_probing(pd);
    if (pd.diag && off == OffWhy::None) {
        metas.resize(n);
        for (uint32_t i = 0; i < n; ++i) {
            make_metas(pd, ph, views[i], per[i], metas[i]);
            diag_conflicts(pd, pq->st.idx, metas[i].data(), views[i].ncb, frame);
            if (pd.segtime) diag_seg_submit(pd, metas[i].data(), views[i].ncb, pq->st.idx, frame);  // stage 0 (DRY): read a few frames later
        }
    }
    const uint64_t t1 = t0 ? clk::ticks() : 0;
    if (t0) {
        add_ticks(pd.c.t_classify, t0, t1);
        pd.c.stamps.fetch_add(2, std::memory_order_relaxed);
    }
    if (off != OffWhy::None) {
        stop_pair(pd, to_string(off), "submit");  // ruling 81d: fatal while card B may execute; every batch of this call tagged A
        a_path(pd, n, s, p);
        p.qsig = qp_batches(pd, *pq, p.b, p.out, false);  // round 12b: a completion value reserved by this call is still signalled
        return;
    }

    // 3. the plan and the driver structs
    Build& b = p.b;
    std::vector<Info>& out = p.out;
    {
        const auto lk = lock_counted(sy.mu, pd.c.syn, pd.c.syn_cont);  // round 15: counted
        pq->last_frame.store(frame, std::memory_order_relaxed);
        if (!n) {  // a fence alone: one empty batch, tagged both (the driver acts on both cards for it anyway); DRY: A
            const uint8_t card = pd.dry ? kCardA : kCardBoth;
            Info e{};
            if constexpr (std::is_same_v<Info, VkSubmitInfo>) e.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
            else e.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2;
            e.pNext = b.tag(card, nullptr);
            out.push_back(e);
            count_batch(pd, kCardBoth, true);
            count_sent(pd, card);
            count_kind(pd, OKind::Empty, EKind::AppEmpty);
        } else {
            CallPlan cp;
            plan_call(pd, *pq, frame, owner, views, per, fence != VK_NULL_HANDLE, q, at.rule == Rule::Presenter, cp);
            VkCommandBuffer sink = VK_NULL_HANDLE;
            for (const OBatch& d : cp.b)
                if (d.kind == OKind::Sink) {
                    sink = sink_locked(pd, pq->family);
                    break;
                }
            out.reserve(cp.b.size());
            std::vector<bool> noted(n, false);
            bool carry_other = false;  // a lean sink with waitOtherCard that could not be made: the flag goes on the next batch (G2)
            for (size_t k = 0; k < cp.b.size(); ++k) {
                if (carry_other && cp.b[k].kind != OKind::Empty) {
                    cp.b[k].wait_other = true;
                    carry_other = false;
                }
                const uint32_t ai = cp.app[k];
                const AppView* a = ai == kNoApp ? nullptr : &views[ai];
                if (a && cp.keep[ai]) {  // the application's own batch, the tag in front
                    Info xi = s[ai];
                    const uint8_t card = tag_of(pd, cp.b[k]);
                    xi.pNext = b.tag(card, s[ai].pNext, false, false, split_owner(pd, cp.b[k], card, &per[ai], owner));
                    if (stamping && cp.b[k].kind == OKind::App && cp.b[k].count == a->ncb) stamp_info(pd, *pq, b, xi, card, frame, metas[ai].data());
                    const bool probe = probing && card == kCardBoth && ncbs(xi) > 0;  // WDB_PAIR_DIAG_PIPE=2
                    if (probe) probes(pd, *pq, b, frame, out, out.size());
                    out.push_back(xi);
                    if (probe) probes(pd, *pq, b, frame, out, out.size());
                    count_sent(pd, card);
                    count_kind(pd, cp.b[k].kind, cp.b[k].ek);
                    note_chain(pd, a->ci, false, std::is_same_v<Info, VkSubmitInfo2>);
                    continue;
                }
                if (a && !noted[ai]) {
                    noted[ai] = true;
                    note_chain(pd, a->ci, true, std::is_same_v<Info, VkSubmitInfo2>);
                }
                OBatch ob = cp.b[k];
                if (ob.kind == OKind::Sink && !sink && ob.wait_other && ob.waits.empty() && !ob.shadow && !ob.app_signals) {
                    carry_other = true;  // the flag is ignored on an empty batch: put it on the next batch instead (it then also makes card A
                    continue;            // wait for card B's earlier work on the queue: slower, never wrong)
                }
                if (ob.kind == OKind::Sink && !sink) ob.kind = OKind::Empty;  // no sink command buffer (shadows now off): the safe side
                emit(pd, *pq, b, ob, a, a ? &twins[ai] : nullptr, sink, split_owner(pd, ob, tag_of(pd, ob), a ? &per[ai] : nullptr, owner), out);
                const bool post_probe = probing && tag_of(pd, ob) == kCardBoth && ncbs(out.back()) > 0;  // WDB_PAIR_DIAG_PIPE=2: B, A, the batch, B, A
                if (post_probe) probes(pd, *pq, b, frame, out, out.size() - 1);
                if (stamping && a && (ob.kind == OKind::App || ob.kind == OKind::Twin)) {
                    const uint8_t card = tag_of(pd, ob);
                    if (ob.kind == OKind::App) {
                        stamp_info(pd, *pq, b, out.back(), card, frame, metas[ai].data() + ob.first);
                    } else {  // the twins emitted (those that exist), class twin
                        std::vector<CbMeta> tm;
                        for (uint32_t j = ob.first; j < ob.first + ob.count; ++j)
                            if (twins[ai][j]) {
                                CbMeta m = metas[ai][j];
                                m.cls = GCls::Twin;
                                m.sig ^= 0x7417417417417417ull;
                                tm.push_back(m);
                            }
                        stamp_info(pd, *pq, b, out.back(), card, frame, tm.data());
                    }
                }
                if (post_probe) probes(pd, *pq, b, frame, out, out.size());  // after the stamping above (it works on out.back())
            }
        }
    }
    p.qsig = qp_batches(pd, *pq, b, out, true);  // round 12b (L11-2): the query-pool order, in front and at the end of the call
    if (t1) {
        add_ticks(pd.c.t_split, t1, clk::ticks());
        pd.c.stamps.fetch_add(2, std::memory_order_relaxed);
    }
}

// The driver's own call, timed apart (us_drv_submit).
template <class F>
VkResult timed_driver(PDev& pd, F&& f) {
    const uint64_t t0 = stamp(pd);
    const VkResult r = f();
    if (t0) {
        const uint64_t t1 = clk::ticks();
        add_ticks(pd.c.t_driver_submit, t0, t1);
        pd.c.stamps.fetch_add(2, std::memory_order_relaxed);
        if (pd.diag_submit && t1 > t0) diag_submit_time(pd, t1 - t0);  // WDB_PAIR_DIAG_SUBMIT: per thread
    }
    return r;
}

// A layer exception in the submit path (ruling 81d, M1R-5): the application's batches are NEVER sent untagged (untagged means both
// cards on the pair driver: DRY would not be dry, side effects would run twice). Pair mode stops (fatal while card B may execute,
// the application then gets VK_ERROR_DEVICE_LOST; under DRY not fatal: one PAIR_FATAL line with dry=1|2 either way, plus guarded()'s
// EXCEPTION line) and every batch goes to card A, one batch per driver call with the tag on the stack (no allocation: the exception
// may have been bad_alloc), the fence on the last call so it still covers every batch. Records the plan made for this call point at
// shadow values that are never signalled; once pair mode is off nothing waits on a shadow again.
template <class Info, class Fn>
VkResult exception_path(PDev& pd, VkQueue q, uint32_t n, const Info* s, VkFence f, PQueue* pq, Fn&& submit) {
    pd.c.exceptions.fetch_add(1, std::memory_order_relaxed);
    guarded("pair::stop_pair", [&] { stop_pair(pd, "exception", "submit"); });
    if (!pd.dry) pd.fatal.store(true);  // stop_pair sets it; again here in case its line could not be written
    pd.on.store(false);
    const OffRoute rt = route_now(pd);  // round 6 (F1)
    VkPairSubmitInfoWDB t{};
    t.sType = VK_STRUCTURE_TYPE_PAIR_SUBMIT_INFO_WDB;
    t.targetMask = rt.card;
    t.signalScope = VK_PAIR_SIGNAL_SCOPE_MERGED_WDB;
    VkResult r = VK_SUCCESS;
    if (!n) {
        Info x{};
        if constexpr (std::is_same_v<Info, VkSubmitInfo>) x.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        else x.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2;
        x.pNext = &t;
        r = submit(q, 1u, &x, f);
    }
    for (uint32_t i = 0; i < n && r >= 0; ++i) {
        Info x = s[i];
        t.pNext = s[i].pNext;
        x.pNext = &t;
        if constexpr (std::is_same_v<Info, VkSubmitInfo>) {
            count_route(pd, rt, x.commandBufferCount);
            if (rt.drop_cbs) {
                x.commandBufferCount = 0;
                x.pCommandBuffers = nullptr;
            }
        } else {
            count_route(pd, rt, x.commandBufferInfoCount);
            if (rt.drop_cbs) {
                x.commandBufferInfoCount = 0;
                x.pCommandBufferInfos = nullptr;
            }
        }
        r = submit(q, 1u, &x, i + 1 == n ? f : VK_NULL_HANDLE);
    }
    if (pq && pq->qp_sig && pq->qdone) {  // round 12b: a completion value this call reserved before the exception is still signalled
        VkPairSubmitInfoWDB et{};       // (an empty batch: it merges both cards whatever its tag; on the stack: no allocation)
        et.sType = VK_STRUCTURE_TYPE_PAIR_SUBMIT_INFO_WDB;
        et.targetMask = kCardBoth;
        et.signalScope = VK_PAIR_SIGNAL_SCOPE_MERGED_WDB;
        Info x{};
        VkSemaphore sem = pq->qdone;
        const uint64_t val = pq->qp_sig;
        VkTimelineSemaphoreSubmitInfo tl{};
        VkSemaphoreSubmitInfo si{};
        if constexpr (std::is_same_v<Info, VkSubmitInfo>) {
            tl.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
            tl.signalSemaphoreValueCount = 1;
            tl.pSignalSemaphoreValues = &val;
            et.pNext = &tl;
            x.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
            x.signalSemaphoreCount = 1;
            x.pSignalSemaphores = &sem;
        } else {
            si.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
            si.semaphore = sem;
            si.value = val;
            si.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            x.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2;
            x.signalSemaphoreInfoCount = 1;
            x.pSignalSemaphoreInfos = &si;
        }
        x.pNext = &et;
        (void)submit(q, 1u, &x, VK_NULL_HANDLE);
        if (val > pq->qdone_sent.load(std::memory_order_relaxed)) pq->qdone_sent.store(val, std::memory_order_release);  // round 13 (L12-2)
        pq->qp_sig = 0;
        pq->qp_waits.clear();
    }
    pd.c.a_path_submits.fetch_add(1, std::memory_order_relaxed);
    return after_call(pd, r);
}

// ---- round 4 (WDB_PAIR_DIAG_PIPE / APPWAIT): what each driver batch of a call is, for the raw records -------------------------------
void pipe_tag(const void* next, PipeBatch& o) {
    for (auto* x = static_cast<const VkBaseInStructure*>(next); x; x = x->pNext) {
        if (x->sType == VK_STRUCTURE_TYPE_PAIR_SUBMIT_INFO_WDB) {
            const auto* t = reinterpret_cast<const VkPairSubmitInfoWDB*>(x);
            o.tag = static_cast<uint8_t>(t->targetMask);
            o.scope = t->signalScope;
            o.wait_other = t->waitOtherCard == VK_TRUE;
        } else if (x->sType == VK_STRUCTURE_TYPE_PAIR_BATCH_INFO_WDB) {
            const auto* t = reinterpret_cast<const VkPairBatchInfoWDB*>(x);
            o.scoped = t->signalScopeCount > 0;
            o.nsc = std::min(t->signalScopeCount, PipeBatch::kMax);  // round 18: the O record
            for (uint32_t k = 0; k < o.nsc && t->pSignalScopes; ++k) o.sc[k] = static_cast<uint8_t>(std::min<uint32_t>(t->pSignalScopes[k], 255u));
            o.d7 = (t->flags & VK_PAIR_BATCH_EMPTY_TAGGED_BIT_WDB) != 0;
        }
    }
}
PipeBatch pipe_of(const VkSubmitInfo& x) {
    PipeBatch o;
    pipe_tag(x.pNext, o);
    const VkTimelineSemaphoreSubmitInfo* tl = nullptr;
    for (auto* e = static_cast<const VkBaseInStructure*>(x.pNext); e; e = e->pNext)
        if (e->sType == VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO) tl = reinterpret_cast<const VkTimelineSemaphoreSubmitInfo*>(e);
    o.ncb = x.commandBufferCount;
    o.first_cb = x.commandBufferCount ? x.pCommandBuffers[0] : VK_NULL_HANDLE;
    o.nw = x.waitSemaphoreCount;
    o.ns = x.signalSemaphoreCount;
    for (uint32_t i = 0; i < std::min(o.nw, PipeBatch::kMax); ++i) {
        o.w[i][0] = handle_key(x.pWaitSemaphores[i]);
        o.w[i][1] = tl && tl->pWaitSemaphoreValues && i < tl->waitSemaphoreValueCount ? tl->pWaitSemaphoreValues[i] : 0;
    }
    for (uint32_t i = 0; i < std::min(o.ns, PipeBatch::kMax); ++i) {
        o.s[i][0] = handle_key(x.pSignalSemaphores[i]);
        o.s[i][1] = tl && tl->pSignalSemaphoreValues && i < tl->signalSemaphoreValueCount ? tl->pSignalSemaphoreValues[i] : 0;
    }
    return o;
}
PipeBatch pipe_of(const VkSubmitInfo2& x) {
    PipeBatch o;
    pipe_tag(x.pNext, o);
    o.ncb = x.commandBufferInfoCount;
    o.first_cb = x.commandBufferInfoCount ? x.pCommandBufferInfos[0].commandBuffer : VK_NULL_HANDLE;
    o.nw = x.waitSemaphoreInfoCount;
    o.ns = x.signalSemaphoreInfoCount;
    for (uint32_t i = 0; i < std::min(o.nw, PipeBatch::kMax); ++i) {
        o.w[i][0] = handle_key(x.pWaitSemaphoreInfos[i].semaphore);
        o.w[i][1] = x.pWaitSemaphoreInfos[i].value;
    }
    for (uint32_t i = 0; i < std::min(o.ns, PipeBatch::kMax); ++i) {
        o.s[i][0] = handle_key(x.pSignalSemaphoreInfos[i].semaphore);
        o.s[i][1] = x.pSignalSemaphoreInfos[i].value;
    }
    return o;
}
// The driver call, with the round-4 records around it when a PIPE / APPWAIT knob is on (S + D records; nothing changes otherwise).
// Round 13 (REVIEW-L12 L12-2): after the driver call has returned, the completion value it signals counts as sent (a split call on
// another queue may then wait on it: the signal is already in the driver's queue, so the wait is not a wait-before-signal).
template <class Info>
void mark_sent(Prep<Info>& p) {
    if (p.pq && p.qsig && p.qsig > p.pq->qdone_sent.load(std::memory_order_relaxed)) p.pq->qdone_sent.store(p.qsig, std::memory_order_release);
}
template <class Info, class Call>
VkResult send(PDev& pd, VkQueue q, Prep<Info>& p, VkFence f, uint64_t t_entry, Call&& call) {
    if (!diag_pipe_on(pd)) {
        const VkResult r = timed_driver(pd, call);
        mark_sent(p);
        return after_call(pd, r);
    }
    const uint64_t t0 = diag_ns();
    const VkResult r = timed_driver(pd, call);
    mark_sent(p);
    const uint64_t t1 = diag_ns();
    guarded("pair::diag_call_end", [&] {
        std::vector<PipeBatch> v;
        v.reserve(p.out.size());
        for (const Info& x : p.out) v.push_back(pipe_of(x));
        diag_call_end(pd, q, p.qidx, p.frame, t_entry, t0, t1, f, v.data(), static_cast<uint32_t>(v.size()), static_cast<int>(r));
    });
    return after_call(pd, r);
}

VKAPI_ATTR VkResult VKAPI_CALL pair_QueueSubmit(VkQueue q, uint32_t n, const VkSubmitInfo* s, VkFence f) {
    Hit h = hit(q);
    if (!h.pd) return h.dd->table.QueueSubmit(q, n, s, f);
    const uint64_t t_entry = diag_pipe_on(*h.pd) ? diag_ns() : 0;
    Prep<VkSubmitInfo> p;
    if (!guarded("pair_QueueSubmit", [&] { prep(*h.pd, q, n, s, f, p); }))
        return exception_path(*h.pd, q, n, s, f, p.pq, [&](VkQueue qq, uint32_t nn, const VkSubmitInfo* ss, VkFence ff) { return h.dd->table.QueueSubmit(qq, nn, ss, ff); });
    return send(*h.pd, q, p, f, t_entry, [&] { return h.dd->table.QueueSubmit(q, static_cast<uint32_t>(p.out.size()), p.out.data(), f); });
}
VkResult submit2(VkQueue q, uint32_t n, const VkSubmitInfo2* s, VkFence f, PFN_vkQueueSubmit2 VkuDeviceDispatchTable::*fn, const char* where) {
    Hit h = hit(q);
    if (!h.pd) return (h.dd->table.*fn)(q, n, s, f);
    const uint64_t t_entry = diag_pipe_on(*h.pd) ? diag_ns() : 0;
    Prep<VkSubmitInfo2> p;
    if (!guarded(where, [&] { prep(*h.pd, q, n, s, f, p); }))
        return exception_path(*h.pd, q, n, s, f, p.pq, [&](VkQueue qq, uint32_t nn, const VkSubmitInfo2* ss, VkFence ff) { return (h.dd->table.*fn)(qq, nn, ss, ff); });
    return send(*h.pd, q, p, f, t_entry, [&] { return (h.dd->table.*fn)(q, static_cast<uint32_t>(p.out.size()), p.out.data(), f); });
}
VKAPI_ATTR VkResult VKAPI_CALL pair_QueueSubmit2(VkQueue q, uint32_t n, const VkSubmitInfo2* s, VkFence f) {
    return submit2(q, n, s, f, &VkuDeviceDispatchTable::QueueSubmit2, "pair_QueueSubmit2");
}
VKAPI_ATTR VkResult VKAPI_CALL pair_QueueSubmit2KHR(VkQueue q, uint32_t n, const VkSubmitInfo2* s, VkFence f) {
    return submit2(q, n, s, f, &VkuDeviceDispatchTable::QueueSubmit2KHR, "pair_QueueSubmit2KHR");
}

struct NamedFn {
    const char* name;
    PFN_vkVoidFunction fn;
};
const NamedFn kSubmitFns[] = {
    {"vkQueueSubmit", WDB_ENTRY(pair_QueueSubmit)},
    {"vkQueueSubmit2", WDB_ENTRY(pair_QueueSubmit2)},
    {"vkQueueSubmit2KHR", WDB_ENTRY(pair_QueueSubmit2KHR)},
};

}  // namespace

PFN_vkVoidFunction submit_proc(const char* name) {
    for (const NamedFn& f : kSubmitFns)
        if (!std::strcmp(f.name, name)) return f.fn;
    return nullptr;
}

}  // namespace wdb::pair
