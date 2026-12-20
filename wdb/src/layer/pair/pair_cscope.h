// Pair mode round 22 (M22-CHAIN-SCOPE.md; BREAKDOWN-5MS row 4, "remove a false dependency"): WDB_PAIR_CHAIN_SCOPE=merged|card, the pure
// logic. No Vulkan calls: unit-tested in tests/unit/test_pair_cscope.cpp; the layer side is pair_submit.cpp (plan_call: learning at the
// waits, the decision at the signals, the bits after forms4; sig_scopes), pair_sync.cpp (cscope_present, PAIR_CSCOPE) and pair_present.cpp.
//
// What it changes (card; merged = every batch and line before round 22, bit for bit, apart from two PAIR_INIT fields): vkd3d-proton keeps
// one binary semaphore per queue that chains the queue's vkQueueSubmit calls: every call's last application batch signals it and the next
// call's first application batch waits for it. The shadow plan consumes such a binary on card B (W2, pair_sync.h) and rewrites card A's
// wait to card A's own lane (W1). Before round 22 the signal had the merged scope (both cards' work on the queue), so card B's consumer
// waited, through one sync file, for card A's fence AND its own previous job: in the kernel a merged sync file is a dma_fence_array, which
// the GPU scheduler treats as a full dependency (no "scheduled" shortcut for the same ring, REVIEW7 / sched_entity.c), so card B's next job
// reaches its hardware ring only after its previous job has FINISHED and the processor has run the fence callback and the scheduler:
// a bubble on card B's ring at the first card-B batch of almost every call (M22 section 1). With `card` the chain binary's signal gets
// card B's scope alone (VK_PAIR_SIGNAL_SCOPE_CARD_B_WDB in VkPairBatchInfoWDB::pSignalScopes): card B's queue syncobj on that ring, one
// fence of card B's own scheduler, which the kernel may pipeline. Card A never consumes it (W1 lanes), and card B's own order on its queue
// is the ring's order: per-card consumption keeps each card's order on the queue (M22 section 3).
//
// Which semaphores (ChainSems): binary semaphores LEARNED as a queue's chain: consumed by a GPU wait on the same queue that signalled them,
// at least kLearnMin times, and never otherwise. DEMOTED for good (merged from then on) when a GPU wait on another queue, a present, or a
// wait whose signal the layer did not record consumes it. A demoted or unlearned semaphore keeps the merged scope. A consumer of a
// card-scoped record anywhere gets plan_sync's compensating lane waits (`comp`, round 18) for every card the signal did not cover.
//
// When (cs_decide, first failing reason wins; any reason = merged for that signal, counted):
//   inactive   the knob is card but the device cannot use it: pair mode off, DRY (card B idle: a no-op by rule), the lean plan (no lanes to
//              compensate), the old forms (no per-signal scopes), WDB_PAIR_PRESENT_SCOPE=owner or WDB_PAIR_PIPE_OWNER acting on the device
//              (one new behaviour per launch: refused together, never combined)
//   demoted    the semaphore was consumed by something other than its own queue's GPU submits
//   unlearned  not yet consumed kLearnMin times by its own queue
//   loading    frame 0 (Loading: both cards draw it)
//   limit      the call's batches skip the spec-4 forms (an application batch with more than 62 signals)
//   kept       an application binary wait of the signalling batch that the plan keeps unrewritten (no record) is not on a batch that runs
//              on card B (card B's share would not be ordered after it)
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include "layer/pair/pair_pscope.h"

namespace wdb::pair {

enum class CScope : uint8_t { Merged, Card };
inline std::optional<CScope> parse_cscope(const std::string& s) {
    if (s.empty() || s == "merged") return CScope::Merged;
    if (s == "card") return CScope::Card;
    return std::nullopt;
}
inline const char* to_string(CScope c) { return c == CScope::Card ? "card" : "merged"; }

// The card whose scope a chain signal gets: card B (its consumer under W2). The scope value sent (VK_PAIR_SIGNAL_SCOPE_CARD_B_WDB).
inline constexpr uint8_t kChainCard = kCardB;
inline uint32_t cs_scope(bool wrong) { return wrong ? 2u : 3u; }  // WDB_TEST_PAIR_CS_WRONG=1 (negative control): card A's scope

// Why the knob does nothing on a device (nullptr: active). Read once at vkCreateDevice.
struct CsDevIn {
    CScope knob = CScope::Merged;
    bool paired = false;
    bool dry = false;
    bool shadow = false;
    bool forms4 = false;
    bool pscope = false;      // WDB_PAIR_PRESENT_SCOPE=owner acts on the device (round 18)
    bool pipe_owner = false;  // WDB_PAIR_PIPE_OWNER acts on the device (round 19)
};
inline const char* cs_inactive_why(const CsDevIn& d) {
    if (d.knob != CScope::Card) return "knob";
    if (!d.paired) return "pair_off";
    if (d.dry) return "dry";
    if (!d.shadow) return "lean";
    if (!d.forms4) return "forms";
    if (d.pscope) return "pscope";
    if (d.pipe_owner) return "pipe_owner";
    return nullptr;
}

enum class CsWhy : uint8_t { Card, Inactive, Demoted, Unlearned, Loading, Limit, Kept, kCount };
inline constexpr size_t kCsWhyCount = static_cast<size_t>(CsWhy::kCount);
inline const char* to_string(CsWhy w) {
    static const char* const k[] = {"card", "inactive", "demoted", "unlearned", "loading", "limit", "kept"};
    return static_cast<size_t>(w) < kCsWhyCount ? k[static_cast<size_t>(w)] : "?";
}

// The chain semaphores (under SyncState::mu).
struct ChainSems {
    static constexpr size_t kMax = 256;
    static constexpr uint32_t kLearnMin = 2;
    struct Ent {
        uint32_t q = 0;     // the queue that signals and consumes it
        uint32_t same = 0;  // GPU waits on it by that queue (capped)
    };
    std::unordered_map<uint64_t, Ent> cand;
    std::unordered_set<uint64_t> demoted;
    std::unordered_set<uint64_t> presented;  // waited on by a present before any GPU wait: never learned, not counted (a present semaphore)
    uint64_t full = 0;  // a candidate refused: kMax reached (counted; the semaphore stays merged)
    bool is_learned(uint64_t s) const {
        auto it = cand.find(s);
        return it != cand.end() && it->second.same >= kLearnMin;
    }
    bool is_demoted(uint64_t s) const { return demoted.count(s) != 0; }
    bool is_cand(uint64_t s) const { return cand.count(s) != 0; }
    // A GPU wait on binary `s` whose recorded signal came from queue `sig_q` (kHostQ: a host signal), made on queue `wait_q`; `recorded`
    // false: the layer has no record of its signal. Returns true when this wait demoted a learned semaphore.
    bool on_wait(uint64_t s, bool recorded, uint32_t sig_q, uint32_t wait_q) {
        if (demoted.count(s) || presented.count(s)) return false;
        if (!recorded || sig_q == kHostQ || sig_q != wait_q) return demote(s);
        auto it = cand.find(s);
        if (it == cand.end()) {
            if (cand.size() >= kMax) {
                ++full;
                return false;
            }
            it = cand.emplace(s, Ent{wait_q, 0}).first;
        }
        if (it->second.q != wait_q) return demote(s);
        if (it->second.same < 1000000) ++it->second.same;
        return false;
    }
    // a present (or anything but its own queue's GPU submit) consumed it: merged for good; true when it was learned
    bool demote(uint64_t s) {
        const bool was = is_learned(s);
        cand.erase(s);
        if (demoted.size() < 4 * kMax) demoted.insert(s);
        return was;
    }
    // a present waited on it: a candidate (or learned) one is demoted (true when learned); any other is never learned from now on
    bool on_present(uint64_t s) {
        if (cand.count(s)) return demote(s);
        if (!demoted.count(s) && presented.size() < 4 * kMax) presented.insert(s);
        return false;
    }
    void forget(uint64_t s) {
        cand.erase(s);
        demoted.erase(s);
        presented.erase(s);
    }
};

// One chain-semaphore signal in plan_call.
struct CsSigIn {
    bool active = false;
    bool demoted = false;
    bool learned = false;
    uint64_t frame = 0;
    bool limit_ok = true;
    PsShape shape;  // ps_shape(plan, waits, kChainCard): kept_off
};
inline CsWhy cs_decide(const CsSigIn& in) {
    if (!in.active) return CsWhy::Inactive;
    if (in.demoted) return CsWhy::Demoted;
    if (!in.learned) return CsWhy::Unlearned;
    if (in.frame == 0) return CsWhy::Loading;
    if (!in.limit_ok) return CsWhy::Limit;
    if (in.shape.kept_off) return CsWhy::Kept;
    return CsWhy::Card;
}

// At a present: a wait semaphore whose last signal was chain-scoped (card B alone) on a present tagged another card would show an image
// whose own card's work is not covered. Never made by a learned chain semaphore in vkd3d; counted (KILL) and the semaphore demoted.
inline bool cs_present_bad(uint8_t present_card, const std::optional<SigRec>& r) {
    return r && r->cs && r->own && r->own != present_card;
}

}  // namespace wdb::pair
