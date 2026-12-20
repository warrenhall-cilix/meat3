// Pair mode round 18 (M18-PRESENT-SCOPE.md; PERF18 / REVIEW-P18 lever 1; ruling 134f): WDB_PAIR_PRESENT_SCOPE=merged|owner, the pure logic.
// No Vulkan calls: unit-tested in tests/unit/test_pair_pscope.cpp; the layer side is pair_submit.cpp (plan_call), pair_sync.cpp
// (pscope_present, sync_on_present, PAIR_PSCOPE) and pair_present.cpp.
//
// What it changes (owner; merged = every line before round 18, bit for bit): the application's binary semaphore that a PRESENT waits on
// is signalled by the frame's last application batch on the presenting queue. Before round 18 that signal had the merged scope
// (VK_PAIR_SIGNAL_SCOPE_MERGED_WDB in VkPairBatchInfoWDB::pSignalScopes: every card the queue used), so the present's PRIME copy on the
// frame's card waited for the OTHER card's share of the frame too (twins, its part of both-card lists). With owner that one signal gets the
// scope of the card that drew the frame alone (VK_PAIR_SIGNAL_SCOPE_CARD_A/B_WDB: that card's work on the queue up to and including the
// batch, INTERFACE.md 2.6). Nothing else changes: the batch's other signals (the application's timelines, the layer's shadows), the call's
// fence (always the batch scope, merged), every other batch, the release semaphore vkd3d waits on (another submit), the query-pool
// completion signal.
//
// Which semaphores: binary semaphores a present has waited on before (learned at the present; vkd3d-proton keeps one per swapchain
// image). A learned semaphore that a GPU submit waits on (anything but a present) is DEMOTED for good (merged from then on) and that wait
// gets a compensating lane wait (pair_sync.h plan_sync `comp`), so the consumer still waits for both cards' shares as with merged.
//
// When (ps_decide, first failing reason wins; any reason = merged for that signal, counted):
//   inactive   the knob is owner but the device cannot use it: pair mode off, DRY (card B idle: a no-op by rule), the lean plan
//              (WDB_PAIR_SHADOW=0: no shadow lanes to compensate a GPU consumer), the old forms (WDB_PAIR_FORMS=old or a driver below spec 4:
//              no per-signal scope)
//   demoted    the semaphore was waited on by a GPU submit before
//   unlearned  no present has waited on it yet (the first frames of each swapchain image)
//   loading    frame 0 (Loading: both cards draw it; the present shows card A)
//   thread     the submit was not made by the presenting thread (attribution rule 1 only: its frame is the counter the present will use)
//   limit      the call's batches skip the spec-4 forms (an application batch with more than 62 signals)
//   shape      the signalling application batch has no command buffer of its own on the owner card (its owner-card work is not on this
//              queue in this batch: the signal would cover nothing of the frame)
//   kept       an application binary wait of that batch that the plan keeps unrewritten (no record: the presentation engine's acquire) is
//              not on a batch that runs on the owner card (the owner's work would not be ordered after it)
//   pending    an owner-scoped present signal for the OTHER card, of the last 8 frames, is not consumed yet (one card at a time)
// At the present (ps_present): the planned tag is the frame's owner. When no wait semaphore's record covers that card (none merged,
// none with that card's scope) but owner-scoped ones name another card (another thread presented in between), the present is RETAGGED to
// that card (the image it covers), counted; never while pair mode is off.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

#include "layer/pair/pair_sync.h"

namespace wdb::pair {

enum class PScope : uint8_t { Merged, Owner };
inline std::optional<PScope> parse_pscope(const std::string& s) {
    if (s.empty() || s == "merged") return PScope::Merged;
    if (s == "owner") return PScope::Owner;
    return std::nullopt;
}
inline const char* to_string(PScope p) { return p == PScope::Owner ? "owner" : "merged"; }

// Why the knob does nothing on a device (nullptr: active). Read once at vkCreateDevice.
struct PsDevIn {
    PScope knob = PScope::Merged;
    bool paired = false;  // pair mode on at entry
    bool dry = false;     // WDB_PAIR_DRY=1|2 (card B executes nothing: the knob is a no-op by rule)
    bool shadow = false;  // the shadow plan (its lanes carry the compensation)
    bool forms4 = false;  // the driver's spec-4 per-signal scopes are used
};
inline const char* ps_inactive_why(const PsDevIn& d) {
    if (d.knob != PScope::Owner) return "knob";
    if (!d.paired) return "pair_off";
    if (d.dry) return "dry";
    if (!d.shadow) return "lean";
    if (!d.forms4) return "forms";
    return nullptr;
}

enum class PsWhy : uint8_t { Owner, Inactive, Demoted, Unlearned, Loading, Thread, Limit, Shape, Kept, Pending, NoRec, Off, kCount };
inline constexpr size_t kPsWhyCount = static_cast<size_t>(PsWhy::kCount);
inline const char* to_string(PsWhy w) {
    static const char* const k[] = {"owner", "inactive", "demoted", "unlearned", "loading", "thread", "limit", "shape", "kept", "pending", "norec", "off"};
    return static_cast<size_t>(w) < kPsWhyCount ? k[static_cast<size_t>(w)] : "?";
}

// The present semaphores (under SyncState::mu): learned at presents, demoted at a GPU wait, forgotten at create / destroy.
struct PresentSems {
    static constexpr size_t kMax = 256;
    std::unordered_set<uint64_t> learned, demoted;
    uint64_t full = 0;  // learn() refused: kMax reached (counted; the semaphore stays merged)
    bool is_learned(uint64_t s) const { return learned.count(s) != 0; }
    bool is_demoted(uint64_t s) const { return demoted.count(s) != 0; }
    void learn(uint64_t s) {
        if (demoted.count(s) || learned.count(s)) return;
        if (learned.size() >= kMax) {
            ++full;
            return;
        }
        learned.insert(s);
    }
    // a GPU submit waits on it: merged from now on; true when it was learned (a demotion)
    bool demote(uint64_t s) {
        const bool was = learned.erase(s) != 0;
        if (was && demoted.size() < 4 * kMax) demoted.insert(s);
        return was;
    }
    void forget(uint64_t s) {
        learned.erase(s);
        demoted.erase(s);
    }
};

// The plan of the signalling application batch (pair_sync.h plan_sync / lean_plan output, before forms4) as the decision needs it.
struct PsShape {
    bool owner_app = false;  // a batch of the application's own command buffers runs on the owner card
    bool kept_off = false;   // an unrewritten application binary wait (no record) sits on a batch that does not run on the owner card
};
inline PsShape ps_shape(const std::vector<OBatch>& v, const std::vector<WaitIn>& waits, uint8_t owner) {
    PsShape s;
    const int oc = cidx(owner);
    for (const OBatch& b : v) {
        if (b.kind == OKind::App && b.count && on_card(b.card, oc)) s.owner_app = true;
        const bool reaches = (b.kind == OKind::Empty && !b.d7) || on_card(b.card, oc);
        for (const OWait& w : b.waits) {
            if (w.shadow || w.sem || w.app >= waits.size()) continue;
            const WaitIn& in = waits[w.app];
            if (!in.timeline && !in.rec && !reaches) s.kept_off = true;
        }
    }
    return s;
}

// One present semaphore's signal in plan_call.
struct PsSigIn {
    bool active = false;     // ps_inactive_why() == nullptr
    bool demoted = false;    // PresentSems::is_demoted
    bool learned = false;    // PresentSems::is_learned
    uint64_t frame = 0;      // the submit's frame (attribution)
    bool presenter = false;  // attribution rule 1 (the presenting thread)
    bool limit_ok = true;    // the spec-4 forms run for this call
    PsShape shape;
    uint32_t pending_other = 0;  // SemBook::own_pending(the other card, frame - 8)
};
inline PsWhy ps_decide(const PsSigIn& in) {
    if (!in.active) return PsWhy::Inactive;
    if (in.demoted) return PsWhy::Demoted;
    if (!in.learned) return PsWhy::Unlearned;
    if (in.frame == 0) return PsWhy::Loading;
    if (!in.presenter) return PsWhy::Thread;
    if (!in.limit_ok) return PsWhy::Limit;
    if (!in.shape.owner_app) return PsWhy::Shape;
    if (in.shape.kept_off) return PsWhy::Kept;
    if (in.pending_other) return PsWhy::Pending;
    return PsWhy::Owner;
}
inline constexpr uint64_t kPsPendingFrames = 8;

// The per-signal scope sent for an owner-scoped application signal (VK_PAIR_SIGNAL_SCOPE_CARD_A_WDB / _CARD_B_WDB).
inline uint32_t ps_scope(uint8_t card) { return card == kCardB ? 3u : 2u; }

// The present: `recs` = the layer's records of its wait semaphores (peeked before the driver's call; nullopt: no record).
struct PsPresentOut {
    uint8_t card = kCardA;  // the tag to send (the planned one unless retagged)
    bool owner = false;     // every wait semaphore's signal had one card's scope (counted owner)
    PsWhy why = PsWhy::NoRec;  // !owner: the first reason found
    bool retag = false;     // the planned card was not covered; owner-scoped records name `card` instead
    bool uncovered = false; // no record covers the tag sent (MUST stay 0 while pair mode is on)
    bool own_off = false;   // pair mode is off and an owner-scoped record does not cover the tag (the fatal path: counted)
};
inline PsPresentOut ps_present(uint8_t card, bool on, const std::optional<SigRec>* recs, size_t n) {
    PsPresentOut o;
    o.card = card;
    if (!on) o.why = PsWhy::Off;
    bool all_own = n > 0, covered = false, any_own = false;
    uint8_t other = 0;
    bool agree = true;
    bool why_set = !on;
    for (size_t i = 0; i < n; ++i) {
        const std::optional<SigRec>& r = recs[i];
        if (!r) {
            all_own = false;
            if (!why_set) o.why = PsWhy::NoRec, why_set = true;
            continue;
        }
        if (!r->own) {
            all_own = false;
            covered = true;
            // (a merged record without a decision, ps_why 0: made while the knob was not deciding: norec)
            if (!why_set) o.why = (r->ps_why && r->ps_why < kPsWhyCount) ? static_cast<PsWhy>(r->ps_why) : PsWhy::NoRec, why_set = true;
            continue;
        }
        any_own = true;
        if (r->own == card) {
            covered = true;
        } else {
            if (other && other != r->own) agree = false;
            other = r->own;
        }
    }
    o.owner = on && all_own;
    if (o.owner) o.why = PsWhy::Owner;
    if (any_own && !covered && other) {
        if (on && agree) {
            o.card = other;
            o.retag = true;
        } else if (on) {
            o.uncovered = true;
        } else {
            o.own_off = true;
        }
    }
    return o;
}

}  // namespace wdb::pair
