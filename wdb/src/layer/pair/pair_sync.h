// Pair mode, stage 3 pure logic (ruling 76c item 3: what a Direct3D 12 game's queues and semaphores need): the per-card shadow
// timelines (design 3.6, rules W1 / W2), frame attribution on other queues (design 3.5 as corrected by DESIGN-REVIEW.md PMR-7 and
// ruling 75), empty batches (decision Q10 a) and the signal placement of PMR-18. No Vulkan calls: unit-tested in
// tests/unit/test_pair_sync.cpp; the layer side is pair_sync.cpp / pair_submit.cpp. Handover: pairmode/M1-NOTES.md "Stage 3".
//
// The driver facts this rests on (INTERFACE.md 2.2, 5; REVIEW2 C):
//   - signalScope is per BATCH: "this card" makes every signal of the batch wait only for the queue's work on the card(s) the batch
//     ran on; "merged" for the queue's work on every card it has used. So one batch cannot carry a this-card shadow signal and a
//     merged application signal: the application's signals go on an empty batch of their own (empty batches always merge).
//   - a batch with no command buffers acts on both cards whatever its tag: its waits go to both cards' queues (and so hold every
//     later batch of the queue on both cards), its signals merge both cards.
//   - two batches of one queue that land on different cards are unordered; each card runs its own batches of a queue in order.
//   - the fence of a vkQueueSubmit is signalled by the call's last batch, with that batch's scope.
//
// Shadow timelines. Per application queue q and card c the layer owns a timeline semaphore L[q][c]. A one-card batch that ends a
// card's work in an application batch that signals carries L[q][c] = ++n[q][c] (this-card scope); so do the layer's "sink"
// batches (one empty layer command buffer tagged one card). At every application signal the layer records, per card, the shadow
// value that covers that card's share of the queue's work so far (SigRec). A GPU wait on an application semaphore in a one-card
// batch on card c then becomes a wait on (L[q][c], n_c): card c waits for its own share of the producer only (W1). A binary
// semaphore is still consumed exactly once (W2): in a both-card batch of the application batch if one is first on some card, else
// in its first card-B batch, else in a card-B sink at the end; card B already waits for card A's earlier work in the driver's
// default mode (INTERFACE.md 5), so consuming the merged binary there loses nothing. A wait whose producer the layer did not submit
// (a host signal, the presentation engine's acquire, wait-before-signal) is kept as the application made it.
// A card that an application batch does not reach still owes its waits to its later work on that queue (Vulkan orders a wait
// before everything later in submission order): they are carried (pending) to the card's next batch on the queue, or to a sink on
// that card when the queue signals before then.
#pragma once

#include <algorithm>
#include <cstdint>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

#include "layer/pair/pair_logic.h"

namespace wdb::pair {

// Card index: 0 = A, 1 = B (arrays); masks are kCardA / kCardB / kCardBoth (pair_logic.h).
inline int cidx(uint8_t card) { return card == kCardB ? 1 : 0; }
inline uint8_t card_at(int i) { return i ? kCardB : kCardA; }
inline bool on_card(uint8_t mask, int c) { return (mask & card_at(c)) != 0; }

// ---- the record of one application signal ----------------------------------------------------------------------------------
// q: the dense index of the signalling queue. n[c]: the value of L[q][c] at which card c's share of everything the queue ran up to
// the signal is done (0: card c never ran anything on q, nothing to wait for). frame: the producing submit's frame.
inline constexpr uint32_t kHostQ = UINT32_MAX;  // SigRec::q of a host signal (vkSignalSemaphore, M1R-9): no GPU work, no producer queue
// xa (round 8, WDB_PAIR_XWAIT=1, M8-XWAIT.md): card A's share of the producer queue wrote shared memory (or waited for such a write on
// another queue) before the signal: the shadow plan's L[q][A] value that covers the latest such work, the lean plan's epoch of it (only
// compared); 0: none. A card-B wait rewritten to card B's own share (W1) then also waits L[q][A] >= xa.
// own / ps_why (round 18, WDB_PAIR_PRESENT_SCOPE=owner, pair_pscope.h; M18-PRESENT-SCOPE.md): own = kCardA / kCardB when this BINARY
// signal was sent with that card's scope alone (VK_PAIR_SIGNAL_SCOPE_CARD_A/B_WDB: that card's work on the queue up to the signal), 0 = merged
// (every card the queue used: every record before round 18). ps_why: why a present semaphore's signal was (PsWhy::Owner) or was not owner-
// scoped (pair_pscope.h; 0 = owner, read only at the present that consumes it).
struct SigRec {
    uint32_t q = 0;
    uint64_t n[2] = {0, 0};
    uint64_t frame = 0;
    uint64_t xa = 0;
    uint8_t own = 0;
    uint8_t ps_why = 0;
    // round 22 (WDB_PAIR_CHAIN_SCOPE=card, pair_cscope.h; M22-CHAIN-SCOPE.md): 1 when `own` was set because this binary is a queue's learned
    // chain semaphore (card B's scope alone), not a present semaphore (round 18)
    uint8_t cs = 0;
};
// Per producer queue, the largest value seen (QState::xa_seen / xb_waited): a short list, a game has a handful of queues.
using XSeen = std::vector<std::pair<uint32_t, uint64_t>>;
inline uint64_t xseen_get(const XSeen& v, uint32_t q) {
    for (const auto& e : v)
        if (e.first == q) return e.second;
    return 0;
}
// raises the entry of q to x; true when x was above it
inline bool xseen_raise(XSeen& v, uint32_t q, uint64_t x) {
    for (auto& e : v)
        if (e.first == q) {
            if (x <= e.second) return false;
            e.second = x;
            return true;
        }
    v.push_back({q, x});
    return true;
}

// Records per application semaphore. Timeline: the recorded values in increasing order (the newest kKeep). Binary: the latest
// signal, consumed by its wait. Every lookup is O(log kKeep).
class SemBook {
public:
    static constexpr size_t kKeep = 64;

    void timeline(uint64_t sem, uint64_t value, const SigRec& r) {
        auto& v = tl_[sem];
        auto it = std::lower_bound(v.begin(), v.end(), value, [](const std::pair<uint64_t, SigRec>& e, uint64_t x) { return e.first < x; });
        if (it != v.end() && it->first == value) it->second = r;
        else v.insert(it, {value, r});
        if (v.size() > kKeep) v.erase(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(v.size() - kKeep));
    }
    void binary(uint64_t sem, const SigRec& r) {
        bin_[sem] = r;
        own_note(sem, r);
    }
    // The signal a timeline wait for `v` waits for: the smallest recorded value >= v (values only rise, so it is the first signal
    // that reaches v). nullopt: no submitted signal reaches v (a host signal, or wait-before-signal): the wait is kept.
    std::optional<SigRec> find(uint64_t sem, uint64_t v) const {
        auto t = tl_.find(sem);
        if (t == tl_.end()) return std::nullopt;
        auto it = std::lower_bound(t->second.begin(), t->second.end(), v, [](const std::pair<uint64_t, SigRec>& e, uint64_t x) { return e.first < x; });
        if (it == t->second.end()) return std::nullopt;
        return it->second;
    }
    // The newest signal a counter value `c` proves done: the largest recorded value <= c (a counter read or a CPU wait).
    std::optional<SigRec> reached(uint64_t sem, uint64_t c) const {
        auto t = tl_.find(sem);
        if (t == tl_.end()) return std::nullopt;
        auto it = std::upper_bound(t->second.begin(), t->second.end(), c, [](uint64_t x, const std::pair<uint64_t, SigRec>& e) { return x < e.first; });
        if (it == t->second.begin()) return std::nullopt;
        return std::prev(it)->second;
    }
    std::optional<SigRec> peek_binary(uint64_t sem) const {
        auto b = bin_.find(sem);
        if (b == bin_.end()) return std::nullopt;
        return b->second;
    }
    std::optional<SigRec> take_binary(uint64_t sem) {
        auto b = bin_.find(sem);
        if (b == bin_.end()) return std::nullopt;
        SigRec r = b->second;
        bin_.erase(b);
        own_drop(sem);
        return r;
    }
    // vkDestroySemaphore, or a signal the layer did not submit (vkAcquireNextImageKHR's binary).
    void forget(uint64_t sem) {
        tl_.erase(sem);
        bin_.erase(sem);
        own_drop(sem);
    }
    size_t semaphores() const { return tl_.size() + bin_.size(); }
    // Round 18 (WDB_PAIR_PRESENT_SCOPE=owner): binary signals sent with ONE card's scope (SigRec::own) not yet consumed (by a present, a GPU
    // wait), forgotten or signalled again, whose frame is at least `min_frame`: how many name card `card`. A short list (a few present
    // semaphores at most).
    uint32_t own_pending(uint8_t card, uint64_t min_frame) const {
        uint32_t n = 0;
        for (const auto& e : own_)
            if (e.card == card && e.frame >= min_frame) ++n;
        return n;
    }
    size_t own_live() const { return own_.size(); }

private:
    struct Own {
        uint64_t sem;
        uint8_t card;
        uint64_t frame;
    };
    void own_drop(uint64_t sem) {
        for (size_t i = 0; i < own_.size(); ++i)
            if (own_[i].sem == sem) {
                own_[i] = own_.back();
                own_.pop_back();
                return;
            }
    }
    void own_note(uint64_t sem, const SigRec& r) {
        own_drop(sem);  // signalled again before a wait (not valid Vulkan, but never counted twice)
        if (r.own && own_.size() < 1024) own_.push_back({sem, r.own, r.frame});
    }
    std::unordered_map<uint64_t, std::vector<std::pair<uint64_t, SigRec>>> tl_;
    std::unordered_map<uint64_t, SigRec> bin_;
    std::vector<Own> own_;
};

// ---- per application queue --------------------------------------------------------------------------------------------------
// A wait a card owes on this queue: L[q][lane] >= value (a shadow lane: `lane` is the card whose timeline, normally the owing card;
// DRY=2 owes both lanes), or, with `sem` set, the application's timeline semaphore `sem` >= value (M1R-8: a kept wait whose producer
// the layer did not see is carried as itself).
struct PendWait {
    uint32_t q = 0;
    uint64_t value = 0;
    uint64_t stage = 0;  // VkPipelineStageFlags2
    int lane = -1;       // -1: the owing card's own lane
    uint64_t sem = 0;    // != 0: the application's semaphore (handle_key), not a shadow
};
struct QState {
    uint32_t idx = 0;
    uint64_t n[2] = {0, 0};          // the last value submitted on L[idx][c]
    bool dirty[2] = {false, false};  // card c ran work on this queue after its last shadow signal
    std::vector<PendWait> pending[2];
    // The lean plan (shadow off, G2 of M1B-REVIEW): card c's next batch with command buffers on this queue must wait for the other card's
    // earlier work on the queue (waitOtherCard): an application batch that ran on the other card alone consumed a binary wait there.
    bool owe_other[2] = {false, false};
    // PM-2 (REVIEW9 4.3, WDB_PAIR_XWAIT=1, xwait_apply): card A ran a command buffer on this queue that writes host-visible (shared) memory
    // since card B last waited for card A's earlier work here
    bool xw_a = false;
    // Round 8 (WDB_PAIR_XWAIT=1, xwait_plan): card A's shared-memory work on this queue for the waits of OTHER queues' card-B batches
    bool xa_dirty = false;  // shadow plan: card A did such work (or inherited it) since lane A's last shadow value
    uint64_t xa_val = 0;    // shadow plan: the L[idx][A] value covering card A's latest such work; lean plan: its epoch (0: none yet)
    bool xa_owed = false;   // card A waited (on its later work: owed) for another queue's card-A shared write: inherited by its next batch
    XSeen xa_seen;          // per producer queue: the largest xa card A on this queue inherited already (marks are not repeated)
    XSeen xb_waited;        // per producer queue: the largest L[q][A] card B on this queue already waits for (waits are not repeated)
    void clear_owed() {
        pending[0].clear();
        pending[1].clear();
        owe_other[0] = owe_other[1] = false;
        xw_a = false;
        xa_owed = false;  // (an idle: everything earlier is done on both cards)
    }
    // One entry per source queue (the larger value covers the smaller: values only rise).
    void owe(int c, const PendWait& w) {
        for (PendWait& p : pending[c])
            if (p.sem == w.sem && (w.sem || (p.q == w.q && p.lane == w.lane))) {
                p.value = std::max(p.value, w.value);
                p.stage |= w.stage;
                return;
            }
        pending[c].push_back(w);
    }
};

// ---- the plan of one application batch ----------------------------------------------------------------------------------------
struct WaitIn {
    bool timeline = false;
    uint64_t stage = 0;          // VkPipelineStageFlags2 (vkQueueSubmit: the 32-bit mask)
    std::optional<SigRec> rec;   // the producer, when the layer submitted the signal this wait waits for
    uint64_t sem = 0, value = 0; // the application's semaphore (handle_key) and value: a kept timeline wait is owed as itself (M1R-8)
    bool unseen = false;         // G4: the layer never saw this semaphore created (classified binary, the safe side)
};

enum class OKind : uint8_t { App, Twin, Sink, Empty };
// What an Empty batch is for (PAIR_STATS drv_* columns, ruling 81f)
enum class EKind : uint8_t { AppEmpty, Wait, Sig, Fence };
struct OWait {
    bool shadow = false;   // false: the application's wait number `app`, unchanged
    uint32_t app = 0;
    uint32_t q = 0;        // shadow: L[q][card] >= value
    uint8_t card = kCardA;
    uint64_t value = 0;
    uint64_t stage = 0;
    uint64_t sem = 0;      // != 0 (shadow false): an owed wait on the application's semaphore `sem` >= value (M1R-8), not wait `app`
};
struct OBatch {
    OKind kind = OKind::App;
    uint8_t card = kCardBoth;        // App / Twin / Sink: the tag; Empty: kCardBoth (the driver acts on both for it)
    uint32_t first = 0, count = 0;   // App / Twin: the application command buffers [first, first + count) (Twin: their twins)
    std::vector<char> stub;          // App (ghost mode only): empty, or per command buffer of the range 1 = sent as its replay stub (P4-DIAG G)
    std::vector<OWait> waits;
    uint8_t tag = 0;                 // the driver tag when it is not `card` (DRY: A); `card` keeps naming the shadow timeline
    uint64_t shadow = 0;             // > 0: signals L[queue][card] = shadow, this-card scope (one-card batches only)
    bool app_signals = false;        // the application batch's signals (merged scope; always an Empty batch in the shadow plan)
    EKind ek = EKind::AppEmpty;      // Empty: the application's own empty batch, or a layer-made wait / signal / fence carrier
    bool wait_other = false;         // VkPairSubmitInfoWDB::waitOtherCard (the lean plan's binary waits, SplitWait::Other)
    // spec-4 forms (forms4 below; VK_WDB_pair spec 4, VkPairBatchInfoWDB)
    bool d7 = false;                 // Empty: its tag (tag, else card) is honoured by the driver (VK_PAIR_BATCH_EMPTY_TAGGED_BIT_WDB): its
                                     // waits go to that card's queue only, no kernel job
    uint64_t sig4[2] = {0, 0};       // > 0: signals L[queue][c] = sig4[c] with a per-signal scope naming ONE card (sig4_scope), in the same
                                     // batch as the application's signals (merged) and the other lane's
    // round 18 (WDB_PAIR_PRESENT_SCOPE=owner, pair_pscope.h): bit k set = the application's k-th signal (of this batch's app_signals) is sent
    // with own_card's scope alone (VK_PAIR_SIGNAL_SCOPE_CARD_A/B_WDB) instead of merged; set only after forms4, never with a shadow signal
    uint64_t own_mask = 0;
    uint8_t own_card = 0;
    bool own_cs = false;  // round 22 (WDB_PAIR_CHAIN_SCOPE=card): own_mask holds chain-semaphore signals (own_card = card B), not present ones
    bool this_card() const { return shadow != 0; }
    bool scoped() const { return sig4[0] || sig4[1] || own_mask; }
};
// The per-signal scope of a spec-4 shadow signal of lane c: card c's work on the queue (VK_PAIR_SIGNAL_SCOPE_CARD_A/B_WDB); under DRY=2
// every batch runs on card A, so card A's.
inline uint32_t sig4_scope(int lane, bool dry) { return (dry || lane == 0) ? 2u : 3u; }

struct SyncOpts {
    bool keep_waits = false;  // every wait kept as the application made it: WDB_TEST_PAIR_KEEP_WAITS (negative control: cross_wait), and
                              // DRY mode (every batch runs on card A there, so a card-B share alone would not cover the producer)
    bool drop_waits = false;  // WDB_TEST_PAIR_DROP_WAITS: shadow waits left out (negative control: lost_wait)
    bool both_lanes = false;  // DRY=2: every batch runs on card A, so a rewritten wait waits for both lanes' values of its producer
    // round 4 experiment WDB_PAIR_EXP_BOTHWAIT_PERCARD=1 (M4-PIPELINE; CHANGES WHEN A CARD'S WORK MAY START): a both-card batch that is a
    // card's first batch of the application batch no longer carries the application's waits on recorded producers. A timeline wait
    // becomes, per card, a wait on that card's share of the producer (L[q][c] >= n_c, W1) on a sink of that card just before the
    // both-card batch (spec 4: a tagged empty batch, D7); a binary is consumed by card B's sink there and card A waits for its own share.
    // Likewise an application batch without command buffers: its recorded waits per card on sinks (its unrecorded waits stay on it).
    // Without it the both-card batch waits for the application's merged signal: card A for card B's share of the producer too.
    bool both_percard = false;
    // Round 8 (WDB_PAIR_XWAIT=1, never under DRY; M7-STAGE0.md 5 row 2): a card-B wait rewritten to card B's own share of a producer on
    // ANOTHER queue (W1; owed, on a sink, on an empty batch's per-card sink alike) also waits L[q][A] >= SigRec::xa when card A's share
    // wrote shared memory: without the driver's implicit B-after-A wait (RADV_PAIR_XSYNC) nothing else orders it
    bool xwait = false;
    // Round 18 (WDB_TEST_PAIR_PS_NOCOMP=1, a negative control only): a GPU wait on a binary signalled with one card's scope (SigRec::own) gets
    // no compensating lane wait (ps_comp below)
    bool ps_nocomp = false;
};
struct SyncCount {
    uint32_t sh_waits = 0;      // waits rewritten to a shadow (one per card that got one)
    uint32_t sh_free = 0;       // a known producer had nothing on the waiting card: no wait needed for that card
    uint32_t kept = 0;          // waits kept as the application made them (unknown producer, or keep_waits)
    uint32_t kept_known = 0;    // ... of which the producer was known (keep_waits / DRY: what a real run would have rewritten)
    uint32_t kept_unreached = 0;  // ... of which a card the batch does not reach got nothing (kept timeline waits are not carried)
    uint32_t in_both = 0;       // waits passed unchanged to a both-card batch
    uint32_t both_percard = 0;  // round 4 experiment: waits of a both-card batch made per card (lane waits / a binary on card B's sink)
    uint32_t bin_both = 0, bin_b = 0, bin_sink = 0, bin_kept = 0;  // where a binary wait was consumed
    uint32_t sinks = 0, sinks_pre = 0;  // sink batches (sinks_pre: before a both-card batch, carrying owed waits)
    uint32_t empty_sig = 0;     // empty batches made to carry the application's signals
    uint32_t empty_app = 0, empty_waits = 0, empty_signals = 0;  // application batches without command buffers (Q10 a), with waits, with signals
    uint32_t owed = 0, owed_used = 0;  // waits carried to a card's later work (added / applied)
    uint32_t owed_app = 0;      // ... of which kept timeline waits carried as the application's own semaphore (M1R-8)
    uint32_t shadow_sigs = 0;
    uint32_t lean_w = 0;        // shadow off: leading empty batches carrying the waits of a split batch with a binary wait (81f)
    uint32_t wait_dup = 0;      // shadow off: timeline waits repeated on the first batch of the second card of a split batch (81f)
    uint32_t wait_other = 0;    // shadow off: card-B batches given waitOtherCard instead of a leading wait batch (81f, SplitWait::Other)
    // G2 (shadow off): what a card an application batch does not reach owes to its later work on the queue
    uint32_t lean_owed = 0;       // timeline waits carried to that card's next batch with command buffers (the application's semaphore)
    uint32_t lean_owed_used = 0;  // ... put on such a batch
    uint32_t owe_other = 0;       // a binary consumed on card A by a card-A-only batch: card B's next batch carries waitOtherCard
    uint32_t owe_other_used = 0;  // ... put on a card-B batch
    uint32_t owe_other_sink = 0;  // ... card B's next batch ran on both cards: a card-B sink with waitOtherCard before it
    uint32_t lean_w_one = 0;      // a card-B-only batch with a binary wait: the waits on a leading empty batch (part of lean_w)
    uint32_t wait_other_unseen = 0;  // G4: waitOtherCard / owe_other / a wait batch made because of a wait on a semaphore never seen created
    uint32_t xw_xq = 0;        // round 8 (o.xwait): card-B waits on L[q][A] >= xa added (row 2)
    uint32_t xw_xq_dedup = 0;  // ... not added: card B on this queue already waits for that value or a later one
    uint32_t ps_comp = 0;      // round 18: lane waits added because a consumed binary covered one card only (SigRec::own)
};
struct SyncOut {
    std::vector<OBatch> b;
    SigRec rec;  // what the application batch's signals cover (valid when it signals)
    SyncCount n;
};

// One application batch on the queue `qs`: `runs` is plan_batch(cbs, false, false) (the App / Twin batches, no waits, no signals),
// `waits` its waits in order, `has_signals` whether it signals. The batches come out in submission order; the caller sends them
// in that order, records rec for every application signal and, for a call with a fence, ends it with fence_batch().
inline SyncOut plan_sync(QState& qs, const std::vector<DBatch>& all_runs, const std::vector<WaitIn>& waits, bool has_signals, const SyncOpts& o,
                         uint64_t frame) {
    std::vector<DBatch> runs;  // plan_batch gives one batch without command buffers for an empty application batch
    runs.reserve(all_runs.size());
    for (const DBatch& r : all_runs)
        if (r.count) runs.push_back(r);
    SyncOut out;
    SyncCount& n = out.n;
    const uint32_t nw = static_cast<uint32_t>(waits.size());
    std::vector<OBatch> d;  // the batches of the runs (below)
    auto d_ref = [&]() -> std::vector<OBatch>& { return d; };
    auto lane_wait = [](uint32_t q, int lane, uint64_t value, uint64_t stage) {
        OWait w;
        w.shadow = true;
        w.q = q;
        w.card = card_at(lane);
        w.value = value;
        w.stage = stage;
        return w;
    };
    // Round 8 (o.xwait): the extra wait of card B on card A's share of a producer on another queue that wrote shared memory (SigRec::xa);
    // false when none is needed (no such write, the same queue: xwait_plan's waitOtherCard orders that, or card B here waits for it already)
    auto xa_for_b = [&](const SigRec& r, uint64_t stage, OWait* out) {
        if (!o.xwait || o.drop_waits || o.both_lanes || !r.xa || r.q == qs.idx || r.q == kHostQ) return false;
        if (!xseen_raise(qs.xb_waited, r.q, r.xa)) {
            ++n.xw_xq_dedup;
            return false;
        }
        ++n.xw_xq;
        *out = lane_wait(r.q, 0, r.xa, stage);
        return true;
    };
    // W1 for card c of batch `at`: L[q][c] >= n_c (DRY=2: both lanes' values); none needed when the producer had nothing there
    auto rewrite = [&](int at, const SigRec& r, int c, uint64_t stage) {
        if (OWait x; c == 1 && xa_for_b(r, stage, &x)) d_ref()[at].waits.push_back(x);
        if (o.drop_waits) {
            if (r.n[c] || (o.both_lanes && r.n[1 - c])) return;
            ++n.sh_free;
            return;
        }
        bool any = false;
        for (int l = 0; l < 2; ++l) {
            if ((l != c && !o.both_lanes) || !r.n[l]) continue;
            d_ref()[at].waits.push_back(lane_wait(r.q, l, r.n[l], stage));
            ++n.sh_waits;
            any = true;
        }
        if (!any) ++n.sh_free;
    };
    // a card the batch does not reach owes the wait to its later work on the queue
    auto owe_rec = [&](const SigRec& r, int c, uint64_t stage) {
        if (OWait x; c == 1 && xa_for_b(r, stage, &x)) {  // round 8: card B owes the wait on card A's share too
            PendWait p;
            p.q = x.q;
            p.value = x.value;
            p.stage = stage;
            p.lane = 0;
            qs.owe(1, p);
        }
        bool any = false;
        for (int l = 0; l < 2; ++l) {
            if ((l != c && !o.both_lanes) || !r.n[l]) continue;
            PendWait p;
            p.q = r.q;
            p.value = r.n[l];
            p.stage = stage;
            p.lane = l;
            if (!o.drop_waits) qs.owe(c, p);
            any = true;
        }
        if (any) ++n.owed;
    };
    auto pend_wait = [&](const PendWait& p, int c) {
        OWait w;
        if (p.sem) {
            w.sem = p.sem;
            w.value = p.value;
            w.stage = p.stage;
            return w;
        }
        return lane_wait(p.q, p.lane < 0 ? c : p.lane, p.value, p.stage);
    };
    auto app_wait = [](uint32_t j, uint64_t stage) {
        OWait w;
        w.app = j;
        w.stage = stage;
        return w;
    };
    // Round 18 (WDB_PAIR_PRESENT_SCOPE=owner): a binary whose recorded signal covered ONE card (SigRec::own, normally consumed by a present)
    // consumed here by a GPU wait instead. The merged signal it replaced covered both cards' shares; W1 needs, for each card the consuming
    // batch runs on (`cards`), that card's own share: the card the signal covered has it; any other card gets L[q][c] >= n_c next to the
    // binary (a value already submitted: it cannot wait forever). Nothing for a merged record (every record before round 18).
    auto comp = [&](const WaitIn& w, uint8_t cards, std::vector<OWait>& dst) {
        if (w.timeline || !w.rec || !w.rec->own || o.drop_waits || o.ps_nocomp) return;
        for (int c = 0; c < 2; ++c) {
            if (!on_card(cards, c) || card_at(c) == w.rec->own || !w.rec->n[c]) continue;
            dst.push_back(lane_wait(w.rec->q, c, w.rec->n[c], w.stage));
            ++n.ps_comp;
        }
    };
    auto sink = [&](int c) {
        OBatch s;
        s.kind = OKind::Sink;
        s.card = card_at(c);
        for (const PendWait& p : qs.pending[c]) {
            s.waits.push_back(pend_wait(p, c));
            ++n.owed_used;
        }
        qs.pending[c].clear();
        return s;
    };
    auto finish = [&]() {
        // shadow values in submission order, dirty flags, the record
        std::vector<OBatch>& v = out.b;
        int last[2] = {-1, -1};
        for (int i = 0; i < static_cast<int>(v.size()); ++i)
            if (v[i].kind != OKind::Empty)
                for (int c = 0; c < 2; ++c)
                    if (on_card(v[i].card, c)) last[c] = i;
        for (int i = 0; i < static_cast<int>(v.size()); ++i) {
            OBatch& b = v[i];
            if (b.kind == OKind::Empty) continue;
            if (b.card == kCardBoth) {
                qs.dirty[0] = qs.dirty[1] = true;
                continue;
            }
            const int c = cidx(b.card);
            if (b.kind == OKind::Sink || (has_signals && i == last[c])) {
                b.shadow = ++qs.n[c];
                qs.dirty[c] = false;
                ++n.shadow_sigs;
            } else {
                qs.dirty[c] = true;
            }
        }
        if (has_signals) {
            OBatch e;
            e.kind = OKind::Empty;
            e.ek = EKind::Sig;
            e.app_signals = true;
            v.push_back(e);
            ++n.empty_sig;
        }
        out.rec.q = qs.idx;
        out.rec.n[0] = qs.n[0];
        out.rec.n[1] = qs.n[1];
        out.rec.frame = frame;
    };

    // ---- an application batch with no command buffers (Q10 a): passed merged with its own waits; acting on both cards, it owes
    // nothing later. Its signals need each card's share covered first: a sink on every card with uncovered work (after the waits,
    // so the sinks follow them in each card's queue order), then the signals on an empty batch of their own.
    if (runs.empty()) {
        ++n.empty_app;
        if (nw) ++n.empty_waits;
        if (has_signals) ++n.empty_signals;
        // round 4 experiment (o.both_percard): the batch's recorded waits per card, on a sink of each card (spec 4: a tagged empty batch),
        // instead of on the empty batch, whose waits reach both cards' queues: card A would wait for card B's share of the producer.
        // Waits without a record stay on the empty batch (as before).
        bool any_rec = false;
        for (uint32_t j = 0; j < nw; ++j) any_rec = any_rec || (waits[j].rec && !o.keep_waits);
        if (o.both_percard && any_rec && !o.drop_waits && !o.both_lanes) {
            std::vector<OWait> pw[2];
            OBatch e;
            e.kind = OKind::Empty;
            for (uint32_t j = 0; j < nw; ++j) {
                const WaitIn& w = waits[j];
                if (!w.rec || o.keep_waits) {
                    e.waits.push_back(app_wait(j, w.stage));
                    ++n.in_both;
                    ++n.kept;
                    continue;
                }
                if (w.timeline) {
                    if (OWait x; xa_for_b(*w.rec, w.stage, &x)) pw[1].push_back(x);  // round 8
                    for (int c = 0; c < 2; ++c) {
                        if (w.rec->n[c]) {
                            pw[c].push_back(lane_wait(w.rec->q, c, w.rec->n[c], w.stage));
                            ++n.sh_waits;
                        } else {
                            ++n.sh_free;
                        }
                    }
                } else {  // a binary: consumed once, on card B's sink; card A waits for its own share
                    pw[1].push_back(app_wait(j, w.stage));
                    comp(w, kCardB, pw[1]);  // round 18
                    ++n.bin_b;
                    if (w.rec->n[0]) {
                        pw[0].push_back(lane_wait(w.rec->q, 0, w.rec->n[0], w.stage));
                        ++n.sh_waits;
                    }
                }
                ++n.both_percard;
            }
            for (int c = 0; c < 2; ++c) {
                if (pw[c].empty()) continue;
                OBatch sk = sink(c);
                for (const OWait& x : pw[c]) sk.waits.push_back(x);
                out.b.push_back(sk);
                ++n.sinks;
            }
            if (!e.waits.empty()) {  // the waits without a record fold into both cards' queues, as before
                qs.dirty[0] = qs.dirty[1] = true;
                out.b.push_back(e);
            }
            // a card whose work is not covered before the signals (no sink of its own here): a sink, as below
            for (int c = 0; c < 2; ++c)
                if (has_signals && pw[c].empty() && (qs.dirty[c] || !qs.pending[c].empty())) {
                    out.b.push_back(sink(c));
                    ++n.sinks;
                }
            finish();  // numbers the sinks (their shadow signals cover each card) and adds the signals' empty batch
            return out;
        }
        // its waits fold into both cards' queues: the cards' later work follows them, but no earlier shadow value covers them
        if (nw) qs.dirty[0] = qs.dirty[1] = true;
        bool need[2] = {false, false};
        for (int c = 0; c < 2; ++c) need[c] = has_signals && (qs.dirty[c] || !qs.pending[c].empty());
        OBatch e;
        e.kind = OKind::Empty;
        for (uint32_t j = 0; j < nw; ++j) {
            e.waits.push_back(app_wait(j, waits[j].stage));
            comp(waits[j], kCardBoth, e.waits);  // round 18 (an empty batch's waits reach both cards' queues)
            ++n.in_both;
        }
        if (!need[0] && !need[1]) {
            e.app_signals = has_signals;
            out.b.push_back(e);
            out.rec.q = qs.idx;
            out.rec.n[0] = qs.n[0];
            out.rec.n[1] = qs.n[1];
            out.rec.frame = frame;
            return out;
        }
        if (nw) out.b.push_back(e);
        for (int c = 0; c < 2; ++c)
            if (need[c]) {
                out.b.push_back(sink(c));
                ++n.sinks;
            }
        // finish() would add the signals' empty batch and number the sinks
        finish();
        return out;
    }

    // ---- the one-card / both-card batches of the runs
    d.reserve(runs.size() + 4);
    for (const DBatch& r : runs) {
        OBatch b;
        b.kind = r.kind == BKind::Twin ? OKind::Twin : OKind::App;
        b.card = r.card;
        b.first = r.first;
        b.count = r.count;
        d.push_back(b);
    }
    int f[2] = {-1, -1};  // the first batch on each card
    for (int i = 0; i < static_cast<int>(d.size()); ++i)
        for (int c = 0; c < 2; ++c)
            if (f[c] < 0 && on_card(d[i].card, c)) f[c] = i;
    auto both_at = [&](int i) { return i >= 0 && d[i].card == kCardBoth; };
    auto add_once = [&](int i, const OWait& w) {
        for (const OWait& x : d[i].waits)
            if (!x.shadow && !w.shadow && x.app == w.app) return false;
        d[i].waits.push_back(w);
        return true;
    };

    // owed waits of a card reached by this batch: on its first one-card batch, or a sink before its first both-card batch
    bool pre_sink[2] = {false, false};
    for (int c = 0; c < 2; ++c) {
        if (f[c] < 0 || qs.pending[c].empty()) continue;
        if (!both_at(f[c])) {
            for (const PendWait& p : qs.pending[c]) {
                d[f[c]].waits.push_back(pend_wait(p, c));
                ++n.owed_used;
            }
            qs.pending[c].clear();
        } else {
            pre_sink[c] = true;
        }
    }

    // the application's waits
    std::vector<uint32_t> bin_sink;  // binary waits a card-B sink consumes
    std::vector<OWait> pre_w[2];     // round 4 experiment (o.both_percard): waits for a sink of card c right before its first (both-card) batch
    auto pre_rewrite = [&](const SigRec& r, int c, uint64_t stage) {  // W1 onto that sink
        if (OWait x; c == 1 && xa_for_b(r, stage, &x)) pre_w[1].push_back(x);  // round 8
        if (!r.n[c]) {
            ++n.sh_free;
            return;
        }
        pre_w[c].push_back(lane_wait(r.q, c, r.n[c], stage));
        ++n.sh_waits;
    };
    for (uint32_t j = 0; j < nw; ++j) {
        const WaitIn& w = waits[j];
        const bool keep = o.keep_waits || !w.rec;
        if (keep && w.rec) ++n.kept_known;
        if (o.both_percard && !keep && !o.drop_waits && !o.both_lanes && (both_at(f[0]) || both_at(f[1]))) {
            // the experiment: no wait of this application batch on its both-card batch; each card waits for its own share
            if (w.timeline) {
                for (int c = 0; c < 2; ++c) {
                    if (f[c] >= 0 && both_at(f[c])) pre_rewrite(*w.rec, c, w.stage);
                    else if (f[c] >= 0) rewrite(f[c], *w.rec, c, w.stage);
                    else owe_rec(*w.rec, c, w.stage);
                }
            } else {  // a binary: consumed once, by card B's sink before the both-card batch (or B's first one-card batch); card A: its share
                std::vector<OWait>& dst = (f[1] >= 0 && !both_at(f[1])) ? d[f[1]].waits : pre_w[1];
                dst.push_back(app_wait(j, w.stage));
                comp(w, kCardB, dst);  // round 18
                ++n.bin_b;
                if (f[0] >= 0 && both_at(f[0])) pre_rewrite(*w.rec, 0, w.stage);
                else if (f[0] >= 0) rewrite(f[0], *w.rec, 0, w.stage);
                else owe_rec(*w.rec, 0, w.stage);
            }
            ++n.both_percard;
            continue;
        }
        if (w.timeline) {
            if (keep) {
                ++n.kept;
                for (int c = 0; c < 2; ++c) {
                    if (f[c] >= 0) {
                        add_once(f[c], app_wait(j, w.stage));
                        continue;
                    }
                    // M1R-8: a card this batch does not reach owes the wait to its later work on the queue (Vulkan orders a wait before
                    // everything later in submission order); with no record to rewrite it to, it is carried as the application's own
                    ++n.kept_unreached;
                    if (w.sem) {
                        PendWait p;
                        p.sem = w.sem;
                        p.value = w.value;
                        p.stage = w.stage;
                        qs.owe(c, p);
                        ++n.owed;
                        ++n.owed_app;
                    }
                }
                continue;
            }
            for (int c = 0; c < 2; ++c) {
                if (f[c] >= 0 && both_at(f[c])) {
                    if (add_once(f[c], app_wait(j, w.stage))) ++n.in_both;
                } else if (f[c] >= 0) {
                    rewrite(f[c], *w.rec, c, w.stage);
                } else {
                    owe_rec(*w.rec, c, w.stage);
                }
            }
            continue;
        }
        // binary: consumed once
        if (keep) {
            ++n.kept;
            ++n.bin_kept;
            d[0].waits.push_back(app_wait(j, w.stage));
            comp(w, d[0].card, d[0].waits);  // round 18
            continue;
        }
        int at = -1;  // where it is consumed
        if (both_at(f[0])) at = f[0];
        else if (both_at(f[1])) at = f[1];
        if (at >= 0) {
            d[at].waits.push_back(app_wait(j, w.stage));
            comp(w, kCardBoth, d[at].waits);  // round 18
            ++n.bin_both;
        } else if (f[1] >= 0) {
            at = f[1];
            d[at].waits.push_back(app_wait(j, w.stage));
            comp(w, kCardB, d[at].waits);  // round 18
            ++n.bin_b;
        } else {
            bin_sink.push_back(j);
            ++n.bin_sink;
        }
        for (int c = 0; c < 2; ++c) {
            if (f[c] >= 0 && f[c] == at) continue;          // the consuming batch covers this card
            if (c == 1 && at < 0) continue;                  // the card-B sink consumes it
            if (f[c] >= 0 && both_at(f[c])) continue;        // (not reached: at is that batch)
            if (f[c] >= 0) rewrite(f[c], *w.rec, c, w.stage);
            else owe_rec(*w.rec, c, w.stage);
        }
    }

    // sinks before a card's first both-card batch (owed waits must not reach the other card; the experiment's per-card waits)
    if (!pre_w[1].empty() && f[1] < 0) {  // (a binary card B must consume when this batch does not reach card B: never with both_at)
        OBatch s = sink(1);
        for (const OWait& x : pre_w[1]) s.waits.push_back(x);
        d.push_back(s);
        ++n.sinks;
        pre_w[1].clear();
    }
    for (int c = 0; c < 2; ++c) {
        if (!pre_sink[c] && pre_w[c].empty()) continue;
        OBatch s = sink(c);
        for (const OWait& x : pre_w[c]) s.waits.push_back(x);
        d.insert(d.begin() + f[c], s);
        ++n.sinks;
        ++n.sinks_pre;
        for (int k = 0; k < 2; ++k)
            if (f[k] >= f[c] && k != c) ++f[k];
        ++f[c];
    }

    // sinks at the end: the card-B sink of a binary wait; and, when the batch signals, every card whose work is not yet covered
    int last[2] = {-1, -1};
    for (int i = 0; i < static_cast<int>(d.size()); ++i)
        for (int c = 0; c < 2; ++c)
            if (on_card(d[i].card, c)) last[c] = i;
    bool tail[2] = {false, false};
    for (int c = 0; c < 2; ++c) {
        if (c == 1 && !bin_sink.empty()) tail[c] = true;
        if (!has_signals) continue;
        if (last[c] >= 0 && d[last[c]].card == kCardBoth) tail[c] = true;
        if (last[c] < 0 && (qs.dirty[c] || !qs.pending[c].empty())) tail[c] = true;
    }
    for (int c = 0; c < 2; ++c) {
        if (!tail[c]) continue;
        OBatch s = sink(c);
        if (c == 1)
            for (uint32_t j : bin_sink) {
                s.waits.push_back(app_wait(j, waits[j].stage));
                comp(waits[j], kCardB, s.waits);  // round 18
            }
        d.push_back(s);
        ++n.sinks;
    }
    out.b = std::move(d);
    finish();
    return out;
}

// ---- WDB_PAIR_SHADOW=0 (the default, ruling 81e): the lean plan (ruling 81f) ----------------------------------------------------
// No shadow timeline, no sink, no owed wait: every wait and signal is the application's own. Fewest driver batches:
//   - one run (all command buffers on one card, or all on both) or none: ONE batch with the application's waits and signals (passed
//     as the application made it, the tag in front);
//   - a split batch: its signals on its last batch (merged scope: they wait for the queue's work on every card, PMR-18); its waits
//       * on the first batch when that one runs on both cards (its waits then hold both cards);
//       * else, when every wait is a timeline wait: on the first batch of EACH card (a timeline wait may be made twice);
//       * else (a binary wait: it may be consumed once, and a one-card batch's waits reach only its card, INTERFACE.md 2.2):
//         SplitWait::Other (the default): card A's first batch goes first (two batches on different cards may change places: each
//           card keeps its own order) and carries every wait; card B's first batch repeats the timeline waits and carries
//           waitOtherCard, so card B waits for card A's earlier work on the queue, that batch's waits included (INTERFACE.md 2.2,
//           proven in v3: pairtest `waitother`). In the driver's default mode card B waits for card A's earlier work anyway
//           (INTERFACE.md 5): the flag makes it explicit and keeps it under RADV_PAIR_UPTR=1. Not possible when card A's first batch
//           comes after a card-B batch that is not directly before it, or card B's first batch is a both-card one: then the extra
//           batch below.
//         SplitWait::Batch: the waits on a leading empty batch, which acts on both cards (one more driver batch).
// What waitOtherCard waits for, from the driver source (wdb-pair a4cb173 = prefix-v4, unchanged in 2828f93: radv_amdgpu_pair_cs_submit,
// radv_amdgpu_pair_export_ring): for a batch WITH command buffers, before card B's kernel submit the driver exports card A's queue
// syncobj of the same ring (the fence of card A's last kernel submit on it, with the waits of any empty batch since merged into it) and
// adds it to card B's queue wait. Card A's batch was submitted to the kernel before (same queue, in order; batches of different tags are
// never merged), and its kernel job waits for the application's waits (binary included) before it signals, so card B's batch cannot
// start before those waits are met: no wait is lost. It cannot wait forever: it waits only for work already submitted (a fence of a
// job that hangs is signalled by the kernel's timeout); the repeated timeline waits keep the driver's 5 s wait-before-signal limit
// (device lost). The flag is IGNORED on a batch without command buffers: the plan never sets it there (card B's first batch here
// always carries command buffers). Cost: it waits for ALL of card A's earlier work on the queue (the previous A frame included), the
// same ordering the kernel's implicit B-after-A wait gives in the driver's default mode (measured round 1b: afr_gpuload ab 1.89x with
// either form); under RADV_PAIR_UPTR=1 it would keep that pairing where a wait batch would not.
// A card an application batch does not reach still owes that batch's waits to its later work on the queue (Vulkan orders a wait before
// everything later in the queue's submission order; card A never waits for card B on its own, and RADV does not order card A's rings
// for it). G2 of M1B-REVIEW, the shapes (only a batch whose plan is ONE one-card batch leaves a card unreached; a split reaches both):
//   - only timeline waits: the batch carries them; the other card OWES each one as the application's own semaphore and value
//     (PendWait::sem), put on that card's next batch with command buffers on this queue (a timeline wait may be made twice; it waits
//     for a value already waited for, so it cannot wait on that card's own later work: no deadlock the application's own submission
//     order would not have);
//   - a binary wait on a card-A-only batch (SplitWait::Other): the batch carries every wait and consumes the binary once; card B OWES
//     "the other card" (owe_other): its next batch with command buffers on this queue carries waitOtherCard, so it waits for card A's
//     earlier work on the queue, which includes the batch that consumed the binary after its waits (the same argument as the split shape
//     above; waitOtherCard waits only for work already submitted, so it cannot deadlock). If that next batch runs on both cards, a
//     card-B sink with waitOtherCard goes right before it (the flag on a both-card batch would also make card A wait for card B);
//   - a binary wait on a card-B-only batch, or any binary under SplitWait::Batch: the waits go on a leading empty batch, which acts on
//     both cards' queues and consumes the binary once (INTERFACE.md 2.2); nothing is owed. (Card A owing "the other card" would make
//     card A wait for card B's earlier work: the next A frame behind the B frame, which alternate frames cannot afford.)
// The device idle (and the queue's own idle) clears what is owed: everything earlier is done. `kept_unreached` counts the waits of
// batches that left a card unreached (now carried, not lost).
enum class SplitWait : uint8_t { Other, Batch };
// no_owed (WDB_TEST_PAIR_NO_OWED=1, a negative control only): round 1b's plan, nothing carried to an unreached card.
inline std::vector<OBatch> lean_plan(QState& qs, const std::vector<DBatch>& all_runs, const std::vector<WaitIn>& waits, bool has_signals,
                                     SyncCount& n, SplitWait sw = SplitWait::Other, bool no_owed = false) {
    std::vector<OBatch> v;
    for (const DBatch& r : all_runs) {
        if (!r.count) continue;
        OBatch b;
        b.kind = r.kind == BKind::Twin ? OKind::Twin : OKind::App;
        b.card = r.card;
        b.first = r.first;
        b.count = r.count;
        v.push_back(b);
    }
    const uint32_t nw = static_cast<uint32_t>(waits.size());
    bool unseen = false;
    for (const WaitIn& w : waits) unseen = unseen || (!w.timeline && w.unseen);
    auto add_waits = [&](OBatch& b, bool timeline_only) {
        for (uint32_t j = 0; j < nw; ++j) {
            if (timeline_only && !waits[j].timeline) continue;
            OWait w;
            w.app = j;
            w.stage = waits[j].stage;
            b.waits.push_back(w);
        }
    };
    auto wait_batch = [&]() {
        OBatch w;
        w.kind = OKind::Empty;
        w.ek = EKind::Wait;
        add_waits(w, false);
        v.insert(v.begin(), w);
        ++n.lean_w;
        if (unseen) ++n.wait_other_unseen;
    };
    if (v.empty()) {
        OBatch e;
        e.kind = OKind::Empty;
        add_waits(e, false);
        e.app_signals = has_signals;
        ++n.empty_app;
        if (nw) ++n.empty_waits;
        if (has_signals) ++n.empty_signals;
        v.push_back(e);
        return v;  // it acts on both cards: nothing owed by it; what is owed from earlier waits for a batch with command buffers
    }
    n.kept += nw;
    bool binary = false;
    for (const WaitIn& w : waits) binary = binary || !w.timeline;
    if (nw) {
        auto first_on = [&](int c) {
            for (int i = 0; i < static_cast<int>(v.size()); ++i)
                if (on_card(v[i].card, c)) return i;
            return -1;
        };
        if (v.size() == 1 && v[0].card != kCardBoth) {
            // one card only: the other card is not reached (G2)
            const int y = 1 - cidx(v[0].card);
            n.kept_unreached += nw;
            if (no_owed) {
                add_waits(v[0], false);
            } else if (binary && (v[0].card == kCardB || sw == SplitWait::Batch)) {
                wait_batch();
                if (v[1].card == kCardB) ++n.lean_w_one;
            } else {
                add_waits(v[0], false);
                if (binary) {  // card A consumed it: card B waits for card A's earlier work at its next batch
                    qs.owe_other[y] = true;
                    ++n.owe_other;
                    if (unseen) ++n.wait_other_unseen;
                } else {
                    for (const WaitIn& w : waits) {
                        if (!w.sem) continue;  // (tests without a semaphore handle)
                        PendWait p;
                        p.sem = w.sem;
                        p.value = w.value;
                        p.stage = w.stage;
                        qs.owe(y, p);
                        ++n.lean_owed;
                    }
                }
            }
        } else if (v.size() == 1 || v[0].card == kCardBoth) {
            add_waits(v[0], false);
        } else {
            // a card-B batch directly followed by a card-A batch: A first (different cards: each card's order is unchanged)
            if (binary && sw == SplitWait::Other && v[0].card == kCardB && v[1].card == kCardA) std::swap(v[0], v[1]);
            const int fa = first_on(0), fb = first_on(1);
            if (!binary || (sw == SplitWait::Other && fa >= 0 && fb >= 0 && fa < fb && v[static_cast<size_t>(fa)].card == kCardA &&
                            v[static_cast<size_t>(fb)].card == kCardB)) {
                const int first = fa >= 0 && (fb < 0 || fa < fb) ? fa : fb;
                add_waits(v[static_cast<size_t>(first)], false);
                const int second = first == fa ? fb : fa;
                if (second >= 0 && second != first) {
                    add_waits(v[static_cast<size_t>(second)], true);
                    for (const WaitIn& w : waits) n.wait_dup += w.timeline ? 1 : 0;
                    if (binary) {
                        v[static_cast<size_t>(second)].wait_other = true;  // second is card B's first batch here
                        ++n.wait_other;
                        if (unseen) ++n.wait_other_unseen;
                    }
                } else {
                    n.kept_unreached += nw;  // (not reached: a split always has a batch on each card)
                }
            } else {
                wait_batch();
            }
        }
    }
    // what each card owes from EARLIER application batches on this queue: on its first batch with command buffers here (after this
    // batch's own waits on it: the order of waits within one batch does not matter)
    for (int c = 0; c < 2; ++c) {
        if (qs.pending[c].empty() && !qs.owe_other[c]) continue;
        int f = -1;
        for (int i = 0; i < static_cast<int>(v.size()); ++i)
            if (v[i].kind != OKind::Empty && on_card(v[i].card, c)) {
                f = i;
                break;
            }
        if (f < 0) continue;  // not reached now either: still owed
        for (const PendWait& p : qs.pending[c]) {
            OWait w;
            w.sem = p.sem;
            w.value = p.value;
            w.stage = p.stage;
            v[static_cast<size_t>(f)].waits.push_back(w);
            ++n.lean_owed_used;
        }
        qs.pending[c].clear();
        if (qs.owe_other[c]) {
            qs.owe_other[c] = false;
            ++n.owe_other_used;
            if (v[static_cast<size_t>(f)].card == card_at(c)) {
                v[static_cast<size_t>(f)].wait_other = true;
            } else {  // a both-card batch: a sink on card c alone carries the flag
                OBatch k;
                k.kind = OKind::Sink;
                k.card = card_at(c);
                k.wait_other = true;
                v.insert(v.begin() + f, k);
                ++n.owe_other_sink;
            }
        }
    }
    if (has_signals) v.back().app_signals = true;
    return v;
}

// The fence of a call is signalled by its last batch, with that batch's scope: a call whose last batch has this-card scope gets one
// more empty batch (merged) for the fence (PMR-18: "the fence on the submit's last batch").
inline bool fence_needs_batch(const std::vector<OBatch>& all) { return !all.empty() && all.back().this_card(); }

// ---- PM-2 (REVIEW9 4.3): an explicit "card B after card A" where the plans relied on the kernel's implicit one (WDB_PAIR_XWAIT=1) -------
// In the driver's default mode card B's every kernel job waits for all of card A's earlier work (INTERFACE.md 5: the shared objects in
// every list). Round 9's RADV_PAIR_XSYNC=1 removes that wait. What then loses its order (M7-STAGE0.md section 5 has the whole list):
// two batches of ONE queue that land on different cards are unordered, so data a card-A batch writes into host-visible (shared / PEER)
// memory and a LATER card-B batch on the same queue reads (a query pool reset on A and written on B, a readback buffer, a host-visible
// store, an event word, a timestamp) was ordered only by that wait. Data in per-card memory is not affected (each card has its own copy,
// written in its own queue order), nor anything ordered by the application's semaphores (their signals are merged).
// The rule built here: on each queue, after a batch that runs on card A (alone or on both) with a command buffer that writes shared memory
// (shared_on_a), the next batch with command buffers that runs on card B carries waitOtherCard (card B alone), or a card-B sink with
// waitOtherCard goes right before it (a both-card batch: the flag there would also make card A wait for card B). Only ever ADDS waits on
// card B for work already submitted (no deadlock, no lost wait). Not covered (described in M7-STAGE0.md): the A part and the B part of ONE
// both-card batch (both write: last writer wins), card A after card B (card A never waited for card B, in either mode), other queues
// (the application's semaphores order those).
struct XwaitCount {
    uint32_t marks = 0;  // batches on card A that wrote shared memory (set xw_a), inherited marks included
    uint32_t flags = 0;  // card-B batches given waitOtherCard
    uint32_t sinks = 0;  // card-B sinks with waitOtherCard put before a both-card batch
    uint32_t had = 0;    // ... of which the batch already carried waitOtherCard (nothing added)
    uint32_t inherit = 0;  // round 8: card-A batches marked because card A waited there for another queue's card-A shared write
    uint32_t records = 0;  // round 8: application batches whose signals carry xa (computed for every batch; used when it signals)
};
// The waitOtherCard rule above, given which batches of v are marked (mark[i]: v[i] writes shared memory on card A).
inline void xwait_flags(QState& qs, std::vector<OBatch>& v, const std::vector<bool>& mark, XwaitCount& n) {
    std::vector<OBatch> out;
    out.reserve(v.size() + 1);
    for (size_t i = 0; i < v.size(); ++i) {
        OBatch b = std::move(v[i]);
        const bool cbs = b.kind == OKind::App || b.kind == OKind::Twin;
        if (cbs && on_card(b.card, 1) && qs.xw_a) {
            if (b.card == kCardB) {
                if (b.wait_other) ++n.had;
                else ++n.flags;
                b.wait_other = true;
            } else {
                OBatch k;
                k.kind = OKind::Sink;
                k.card = kCardB;
                k.wait_other = true;
                out.push_back(k);
                ++n.sinks;
            }
            qs.xw_a = false;
        }
        if (i < mark.size() && mark[i]) {
            qs.xw_a = true;
            ++n.marks;
        }
        out.push_back(std::move(b));
    }
    v = std::move(out);
}
template <class SharedOnA>
inline void xwait_apply(QState& qs, std::vector<OBatch>& v, SharedOnA&& shared_on_a, XwaitCount& n) {
    std::vector<bool> mark(v.size(), false);
    for (size_t i = 0; i < v.size(); ++i) mark[i] = v[i].kind == OKind::App && on_card(v[i].card, 0) && shared_on_a(v[i]);
    xwait_flags(qs, v, mark, n);
}

// ---- round 8 (M8-XWAIT.md; M7-STAGE0.md 5 rows 2, 5-8 on other queues; WDB_PAIR_XWAIT=1): the orders ACROSS queues ---------------------
// Under RADV_PAIR_XSYNC card B no longer waits for card A's work on OTHER queues either. Two ways an order between queues reaches card B:
//   (a) a card-B wait on an application semaphore whose producer queue's card-A share wrote shared memory: the lean plan waits on the
//       application's semaphore itself (merged: it covers card A's share), the shadow plan rewrites it to card B's own share (W1). For the
//       shadow plan the signal's record carries xa (the L[q][A] value covering card A's latest shared write on q) and plan_sync adds
//       L[q][A] >= xa to the card-B wait (SyncOpts::xwait). The driver supports it: a timeline semaphore of the device waited by a card-B
//       batch and signalled by a card-A batch with the this-card / card-A scope (INTERFACE.md 2.2 "waits on application semaphores work on
//       either card"; the layer's shadows are ordinary timeline semaphores; proven card A waiting on card B's this-card signal: pairtest
//       peervis b, empty7 w1; the other direction is the same code, masked by the implicit wait until the switch);
//   (b) TRANSITIVELY: card A on queue P waited (directly or owed) for such a write on queue Q; a later card-B batch on P relies on P's own
//       order (a barrier in a later command buffer covers everything earlier on the queue, and so what that earlier batch waited for).
//       The first card-A batch that carries the wait is MARKED as if it wrote shared memory itself: row 1 then gives card B's next batch on P
//       waitOtherCard, and P's own records carry xa for queues further down.
// xwait_plan runs after the plan of one application batch (shadow values numbered) and BEFORE its signals are recorded: it marks (written
// shared memory on card A: shared_on_a; inherited: the waits' records), applies row 1, advances xa and returns the xa the batch's signals
// carry. `shadow`: the shadow plan (xa is a lane-A value) or the lean plan (xa an epoch, only compared).
template <class SharedOnA>
inline uint64_t xwait_plan(QState& qs, std::vector<OBatch>& v, const std::vector<WaitIn>& waits, bool shadow, SharedOnA&& shared_on_a,
                           XwaitCount& n) {
    bool inherit = qs.xa_owed;
    for (const WaitIn& w : waits)
        if (w.rec && w.rec->xa && w.rec->q != qs.idx && w.rec->q != kHostQ && xseen_raise(qs.xa_seen, w.rec->q, w.rec->xa)) inherit = true;
    std::vector<bool> mark(v.size(), false);
    int first_a = -1;
    for (size_t i = 0; i < v.size() && first_a < 0; ++i)
        if (v[i].kind != OKind::Empty && on_card(v[i].card, 0)) first_a = static_cast<int>(i);
    if (inherit) {
        if (first_a >= 0) {
            mark[static_cast<size_t>(first_a)] = true;
            qs.xa_owed = false;
            ++n.inherit;
        } else {
            qs.xa_owed = true;  // card A is not reached: its owed waits carry it to its next batch on this queue
        }
    }
    bool any = false;
    for (size_t i = 0; i < v.size(); ++i) {
        if (v[i].kind == OKind::App && on_card(v[i].card, 0) && shared_on_a(v[i])) mark[i] = true;
        if (mark[i]) {
            qs.xa_dirty = true;
            any = true;
        }
        // the shadow plan: the first card-A shadow value at or after the marked work covers it
        if (shadow && qs.xa_dirty && v[i].kind != OKind::Empty && v[i].card == kCardA && v[i].shadow) {
            qs.xa_val = v[i].shadow;
            qs.xa_dirty = false;
        }
    }
    if (!shadow && any) {
        ++qs.xa_val;
        qs.xa_dirty = false;
    }
    xwait_flags(qs, v, mark, n);
    ++n.records;
    // (a batch that signals always ends each card's covered by a shadow value; a mark still uncovered here means no signal follows yet: the
    // queue's latest card-A value is the safe answer for a record made anyway)
    return shadow && qs.xa_dirty ? std::max(qs.xa_val, qs.n[0]) : qs.xa_val;
}

// DRY=2 (WDB_PAIR_DRY=2, ruling 81e): every batch tagged card A (OBatch::tag; card keeps naming the shadow lane); a twin batch loses its
// twins: it becomes a sink (one empty layer command buffer on A) when it carries waits, a shadow signal (values must not be skipped)
// or the application's signals, else it is dropped. Returns the twin batches removed or replaced.
template <class Tag = uint32_t>
inline uint32_t dry_sync(std::vector<OBatch>& v, std::vector<Tag>* app = nullptr) {
    uint32_t n = 0;
    std::vector<OBatch> out;
    std::vector<Tag> app_out;
    out.reserve(v.size());
    for (size_t k = 0; k < v.size(); ++k) {
        OBatch b = std::move(v[k]);
        if (b.kind == OKind::Twin) {
            ++n;
            if (b.waits.empty() && !b.shadow && !b.app_signals) continue;
            b.kind = OKind::Sink;
            b.count = 0;
        }
        b.tag = kCardA;  // `card` still names the shadow timeline it signals (L[q][A] and L[q][B] stay apart)
        out.push_back(std::move(b));
        if (app) app_out.push_back((*app)[k]);
    }
    v = std::move(out);
    if (app) *app = std::move(app_out);
    return n;
}

// ---- P4-DIAG G: the pieces of one card-B application batch under ghost mode (WDB_PAIR_DRY=3) -----------------------------------
// `keep[j]` for the batch's j-th command buffer: 0 dropped, 1 kept whole, 2 replaced by its replay stub (it still runs on card A, as a
// kept one does). Appends to `out`, in order: a piece (App, card B, tagged by the caller) per run of kept / stubbed command buffers; the
// batch's waits on the first piece, or on a sink before it when the first command buffer is dropped; its shadow signal and application
// signals on the last piece, or on a sink after it when the last one is dropped; with nothing kept, one sink with both (or nothing at
// all when it carried none). A sink keeps the batch's `card`: the shadow lane it signals stays card B's.
inline void ghost_pieces(const OBatch& b, const std::vector<char>& keep, std::vector<OBatch>& out) {
    auto sink_of = [&b]() {
        OBatch s;
        s.kind = OKind::Sink;
        s.card = b.card;
        return s;
    };
    std::vector<OBatch> pieces;
    for (uint32_t j = 0; j < b.count;) {
        uint32_t e = j;
        while (e < b.count && (keep[e] != 0) == (keep[j] != 0)) ++e;
        if (keep[j]) {
            OBatch p;
            p.kind = OKind::App;
            p.card = kCardB;
            p.first = b.first + j;
            p.count = e - j;
            bool any = false;
            for (uint32_t k = j; k < e; ++k) any = any || keep[k] == 2;
            if (any)
                for (uint32_t k = j; k < e; ++k) p.stub.push_back(keep[k] == 2 ? 1 : 0);
            pieces.push_back(std::move(p));
        }
        j = e;
    }
    const bool carries_head = !b.waits.empty(), carries_tail = b.shadow || b.app_signals;
    if (pieces.empty()) {
        if (!carries_head && !carries_tail) return;
        OBatch s = sink_of();
        s.waits = b.waits;
        s.shadow = b.shadow;
        s.app_signals = b.app_signals;
        out.push_back(std::move(s));
        return;
    }
    if (carries_head) {
        if (keep[0]) {
            pieces.front().waits = b.waits;
        } else {
            OBatch s = sink_of();
            s.waits = b.waits;
            pieces.insert(pieces.begin(), std::move(s));
        }
    }
    if (carries_tail) {
        if (keep[b.count - 1]) {
            pieces.back().shadow = b.shadow;
            pieces.back().app_signals = b.app_signals;
        } else {
            OBatch s = sink_of();
            s.shadow = b.shadow;
            s.app_signals = b.app_signals;
            pieces.push_back(std::move(s));
        }
    }
    for (OBatch& p : pieces) out.push_back(std::move(p));
}

// ---- spec-4 forms (WDB_PAIR_FORMS=auto and the driver's VK_WDB_pair spec >= 4; INTERFACE-v7.md 2.6 / 2.7) ------------------------
// Applied to a call's planned batches (the shadow plan, after dry_sync under DRY=2), `app[k]` naming the application batch of v[k]:
//   1. every shadow signal (a one-card batch's this-card signal of L[q][card]) becomes a per-signal-scoped signal sig4[card] (scope:
//      that card's work on the queue up to and including this batch, the same point; sig4_scope), so the batch's own scope stays merged;
//   2. every sink (a one-card batch with one trivial layer command buffer, i.e. a kernel job, made only to carry waits or a shadow
//      signal for one card) becomes an EMPTY batch tagged with that card and the D7 flag: its waits go to that card's queue only, no
//      kernel job, no command buffer. A sink with waitOtherCard (the lean plan only) stays: the driver ignores the flag on an empty batch;
//   3. an empty batch that carries no waits (a converted sink with only its shadow signal, the shadow plan's empty batch for the
//      application's signals, the empty fence carrier) is merged into the PREVIOUS batch of the same application batch: its signals go
//      there (the application's with merged scope, the shadow's with their card's scope). Exactly the same point in each card's queue
//      order: the merged batch is adjacent and an empty batch without waits adds nothing to either card's queue. Two values of one lane
//      in one batch keep the larger (both mean the same point; a wait for the smaller is met by it).
// What remains as its own batch: every batch with command buffers (application, twin), an empty batch with waits (the application's
// own empty batch, the stage-2 wait batch, a converted sink carrying owed waits or a binary card B consumes), the first batch of an
// application batch when it is empty, and the lean plan's waitOtherCard sinks.
struct F4Count {
    uint32_t sinks_d7 = 0;      // sinks made tagged empty batches (that stayed: they carry waits, or nothing came before them)
    uint32_t sinks_gone = 0;    // sinks merged away (their signals ride on the previous batch)
    uint32_t empties_gone = 0;  // empty signal / fence carriers merged away
};
inline F4Count forms4(std::vector<OBatch>& v, std::vector<uint32_t>* app = nullptr) {
    F4Count n;
    std::vector<bool> was_sink(v.size(), false);
    for (size_t k = 0; k < v.size(); ++k) {
        OBatch& b = v[k];
        if (b.shadow) {
            const int c = cidx(b.card);
            b.sig4[c] = std::max(b.sig4[c], b.shadow);
            b.shadow = 0;
        }
        if (b.kind == OKind::Sink && !b.wait_other) {
            b.kind = OKind::Empty;
            b.d7 = true;
            b.count = 0;
            b.ek = b.waits.empty() ? EKind::Sig : EKind::Wait;
            was_sink[k] = true;
        }
    }
    std::vector<OBatch> out;
    std::vector<uint32_t> app_out;
    out.reserve(v.size());
    for (size_t k = 0; k < v.size(); ++k) {
        OBatch& b = v[k];
        const bool same_app = !out.empty() && (!app || (*app)[k] == app_out.back());
        const bool carrier = b.kind == OKind::Empty && b.waits.empty() && !b.wait_other &&
                             (b.d7 || b.ek == EKind::Sig || b.ek == EKind::Fence);
        if (carrier && same_app && !(b.app_signals && out.back().app_signals)) {
            OBatch& p = out.back();
            for (int c = 0; c < 2; ++c) p.sig4[c] = std::max(p.sig4[c], b.sig4[c]);
            p.app_signals = p.app_signals || b.app_signals;
            if (was_sink[k]) ++n.sinks_gone;
            else ++n.empties_gone;
            continue;
        }
        if (was_sink[k]) ++n.sinks_d7;
        out.push_back(std::move(b));
        if (app) app_out.push_back((*app)[k]);
    }
    v = std::move(out);
    if (app) *app = std::move(app_out);
    return n;
}

// Shape for PAIR_SPLIT: "E" an empty batch ("Ea" / "Eb" tagged A / B with the D7 flag; with "w" waits / "s" signals), "A<n>" / "B<n>" / "X<n>" application command buffers on
// A / B / both, "tA<n>" / "tB<n>" twins, "kA" / "kB" sinks; "+" a shadow signal, "^a" / "^b" a
// spec-4 scoped shadow signal of lane A / B, "s" after them the application's signals on the same batch, "~<k>" k waits.
inline std::string shape_of(const std::vector<OBatch>& v) {
    std::string s;
    for (const OBatch& b : v) {
        if (!s.empty()) s += ',';
        switch (b.kind) {
            case OKind::Empty:
                s += 'E';
                if (b.d7) s += b.card == kCardB ? 'b' : 'a';  // spec 4: tagged empty (D7)
                if (!b.waits.empty()) s += 'w';
                if (b.app_signals) s += 's';
                if (b.sig4[0]) s += "^a";
                if (b.sig4[1]) s += "^b";
                if (b.own_mask) s += b.own_card == kCardB ? "@b" : "@a";  // round 18
                continue;
            case OKind::Sink: s += 'k'; break;
            case OKind::Twin: s += 't'; break;
            case OKind::App: break;
        }
        s += b.card == kCardA ? 'A' : b.card == kCardB ? 'B' : 'X';
        if (b.kind != OKind::Sink) s += std::to_string(b.count);
        if (!b.waits.empty()) {
            s += '~';
            s += std::to_string(b.waits.size());
        }
        if (b.shadow) s += '+';
        if (b.sig4[0]) s += "^a";  // spec 4: a scoped shadow signal of lane A / B in this batch
        if (b.sig4[1]) s += "^b";
        if (b.app_signals && b.scoped()) s += 's';  // spec 4: the application's signals ride on this batch (old shapes unchanged)
        if (b.own_mask) s += b.own_card == kCardB ? "@b" : "@a";  // round 18: one of them with that card's scope alone
    }
    return s;
}

// ---- frame attribution (design 3.5; PMR-7; ruling 75) -------------------------------------------------------------------------
// rule 1: a submit by the thread that presents: frame = the frame counter (presents so far). Exact for vkd3d-proton's queue thread.
// rule 2: any other submit: frame = max(producer frames, frame counter), where a producer is the submit that signalled what this
//         submit waits for on the GPU, or what its thread waited for on the processor (vkWaitSemaphores), read as reached
//         (vkGetSemaphoreCounterValue) or idled (vkQueueWaitIdle / vkDeviceWaitIdle) since its previous submit. A producer on the
//         submitting queue itself is not an edge (vkd3d's serialising binary and transition timeline only chain a queue to itself).
// rule 3: no edge ("unanchored"): frame = the counter; its command buffers run on both cards unless single-card (decision Q4).
// With the present count as the frame clock (ruling 75 for M1-M2), a producer's frame is never above the counter (it was the
// counter, or less, when the producer was submitted), so rule 2's max is the counter: the edge decides anchored or not, and
// `ahead` (a producer frame above the counter) counts what would contradict that.
enum class Rule : uint8_t { Loading, Presenter, GpuWait, CpuWait, CounterRead, Idle, Unanchored, kCount };
inline const char* to_string(Rule r) {
    static const char* const k[] = {"loading", "presenter", "gpu_wait", "cpu_wait", "counter_read", "idle", "unanchored"};
    return static_cast<size_t>(r) < sizeof(k) / sizeof(k[0]) ? k[static_cast<size_t>(r)] : "?";
}
struct Edge {
    uint32_t q = 0;
    uint64_t frame = 0;
    Rule kind = Rule::GpuWait;
};
struct AttrIn {
    uint64_t counter = 0;    // presents so far on the device
    bool presenter = false;  // the submitting thread is the one that presents
    uint32_t q = 0;          // the submitting queue
    const Edge* edges = nullptr;
    size_t nedges = 0;
};
struct Attr {
    uint64_t frame = 0;
    Rule rule = Rule::Loading;
    bool unanchored = false;
    bool ahead = false;      // a producer's frame was above the counter
    uint32_t same_q = 0;     // edges ignored: their producer was on the submitting queue
};
inline Attr attribute(const AttrIn& in) {
    Attr a;
    a.frame = in.counter;
    for (size_t i = 0; i < in.nedges; ++i)
        if (in.edges[i].q == in.q) ++a.same_q;
    if (in.counter == 0) {
        a.rule = Rule::Loading;
        return a;
    }
    if (in.presenter) {
        a.rule = Rule::Presenter;
        return a;
    }
    bool any = false;
    uint64_t pf = 0;
    Rule best = Rule::Unanchored;
    for (size_t i = 0; i < in.nedges; ++i) {
        const Edge& e = in.edges[i];
        if (e.q == in.q) continue;
        any = true;
        pf = std::max(pf, e.frame);
        if (static_cast<uint8_t>(e.kind) < static_cast<uint8_t>(best)) best = e.kind;  // gpu_wait before cpu_wait before counter_read ...
    }
    if (!any) {
        a.rule = Rule::Unanchored;
        a.unanchored = true;
        return a;
    }
    a.rule = best;
    a.ahead = pf > in.counter;
    a.frame = std::max(pf, in.counter);
    return a;
}

// The processor edges of one thread since its previous submit (vkWaitSemaphores, counter reads, idles): at most one per (queue,
// kind), the newest frame kept.
struct ThreadEdges {
    static constexpr size_t kMax = 16;
    std::vector<Edge> v;
    void add(const Edge& e) {
        for (Edge& x : v)
            if (x.q == e.q && x.kind == e.kind) {
                x.frame = std::max(x.frame, e.frame);
                return;
            }
        if (v.size() < kMax) v.push_back(e);
    }
    void clear() { v.clear(); }
};

}  // namespace wdb::pair
