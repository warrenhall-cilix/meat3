// Pair mode round 16 (lane "pic", M16-PICTURE.md; ruling 129b): WDB_PAIR_CF_OTHER, what the card that does NOT own the frame runs for an
// event-free conflict list that WDB_PAIR_CONFLICT=all places on both cards. Pure logic (no Vulkan call, no layer state): unit-tested in
// tests/unit/test_pair_cfother.cpp. The submit path applies it right after place_cb and BEFORE the split decision (pair_submit.cpp
// place_batch), so with WDB_PAIR_SPLIT=1 a treated list is not split (M16-PICTURE.md 2: the lists that hold the brightness and the counter
// text are graphics-queue lists that SPLIT; the lists left whole are the compute-queue list and non-conflict unanchored lists).
//
//   full    (default) nothing changes: the list runs whole on both cards (or split).
//   twin    the list runs on its frame's owner only; the other card runs its TWIN (pair_cmd.cpp: barriers, transfers into device-local
//           buffers and images, empty legacy render-pass replays; never a draw, a dispatch, a transfer into host-visible memory, a query,
//           a timestamp, an event or a marker). The same placement as WDB_PAIR_CONFLICT=owner_small for a "small" list, with its own
//           selection (dispatch count range, timestamps or not) and counters.
//   twinhv  as twin, and the twin ALSO carries the list's copies into host-visible BUFFERS (vkCmdCopyBuffer*, vkCmdFillBuffer,
//           vkCmdUpdateBuffer, vkCmdCopyImageToBuffer*) recorded outside a render scope after a buffer-writing pipeline was bound in the
//           recording (pair_cmd.cpp hv_twin). The other card then writes the readbacks from contents it did not compute in this list:
//           mechanism X (two writers of a transfer readback) present, the shader work (X' / Y) absent.
//   nohv    not a placement: with WDB_PAIR_SPLIT=1 active every pipeline is handed BOTH (and vkCmdClearAttachments BOTH), so in a split
//           list the other card runs every draw and dispatch and skips only the OWNER-class non-pipeline commands (copies into
//           host-visible memory, query commands of non-timestamp pools, timestamps unless WDB_PAIR_QP_TS=1, swapchain / host-visible
//           image transfers, markers). Lists the driver does not split (the compute queue, ...) stay whole (PAIR_SUBLIST says why).
//
// Selection (twin / twinhv): WDB_PAIR_CF_OTHER_MAX=<n> only lists with fewer than n dispatches (0: no upper limit),
// WDB_PAIR_CF_OTHER_MIN=<n> only lists with at least n dispatches (0: no lower limit), WDB_PAIR_CF_OTHER_TS=any|ts|nots only lists with /
// without timestamps. Dispatches are counted while recording (the owner_small counter, pair_cmd.cpp count_work), secondaries' added.
//
// Left alone (full, counted by reason), whatever the selection:
//   - not a candidate: not Frame, unknown, not on both cards, not an event-free conflict (cf_both), pair mode stops at it, exec=both,
//     structure work moved it (accel) or ray tracing moved it (rt_moved);
//   - kCfBlock: a list whose completion the twin placement cannot place: events, GPU-side waits, non-timestamp queries, query-result
//     reads, markers, structure work, transform feedback, descriptor buffers, unknown secondaries (Cyberpunk 2077's conflict lists hold
//     none of these: M16-PICTURE.md 1);
//   - its twin could not be made while it holds twin-class work (the other card would lose an upload).
#pragma once

#include <atomic>
#include <cstdint>
#include <optional>
#include <string_view>

#include "layer/pair/pair_logic.h"

namespace wdb::pair {

enum class CfOther : uint8_t { Full, Twin, TwinHv, NoHv };
inline const char* to_string(CfOther m) {
    switch (m) {
        case CfOther::Twin: return "twin";
        case CfOther::TwinHv: return "twinhv";
        case CfOther::NoHv: return "nohv";
        default: return "full";
    }
}
inline std::optional<CfOther> parse_cf_other(std::string_view s) {
    if (s.empty() || s == "full") return CfOther::Full;
    if (s == "twin") return CfOther::Twin;
    if (s == "twinhv") return CfOther::TwinHv;
    if (s == "nohv") return CfOther::NoHv;
    return std::nullopt;
}
// twin and twinhv change the placement; nohv changes the classes handed to the driver
inline bool cf_places(CfOther m) { return m == CfOther::Twin || m == CfOther::TwinHv; }

enum class CfTs : uint8_t { Any, Ts, NoTs };
inline const char* to_string(CfTs t) { return t == CfTs::Ts ? "ts" : t == CfTs::NoTs ? "nots" : "any"; }
inline std::optional<CfTs> parse_cf_ts(std::string_view s) {
    if (s.empty() || s == "any") return CfTs::Any;
    if (s == "ts") return CfTs::Ts;
    if (s == "nots") return CfTs::NoTs;
    return std::nullopt;
}

struct CfOtherCfg {
    CfOther mode = CfOther::Full;
    uint32_t max = 0;  // only lists with fewer dispatches (0: none excluded)
    uint32_t min = 0;  // only lists with at least this many dispatches (0: none excluded)
    CfTs ts = CfTs::Any;
};

// The flags whose completion the twin placement cannot vouch for (left alone, counted): see the header comment.
inline constexpr uint32_t kCfBlock = kPcEvent | kPcGpuWait | kPcQuery | kPcQRead | kPcMarker | kPcAccel | kPcAccelHv | kPcBufwXfb | kPcDescBuf |
                                     kPcUnknown;

// Why a list ended where it did (PAIR_CFOTHER; NotCand is not counted per reason).
enum class CfWhy : uint8_t { Treat = 0, NotCand, Size, Ts, Block, TwinBad, kCount };
inline const char* to_string(CfWhy w) {
    static const char* const n[] = {"treat", "not_cand", "size", "ts", "block", "twin_bad"};
    return w < CfWhy::kCount ? n[static_cast<size_t>(w)] : "?";
}

// A candidate: an event-free conflict run whole on both cards in a frame by WDB_PAIR_CONFLICT=all (place_cb's cf_both), nothing else
// moved it there, and pair mode does not stop at it.
inline bool cf_candidate(const PlaceIn& in, const Place& p) {
    return in.phase == Phase::Frame && in.known && !(in.flags & kPcUnknown) && !in.exec_both && !in.solo && in.conflict == ConflictMode::All &&
           p.run == Run::Both && p.cf_both && p.off == OffWhy::None && !p.accel && !p.rt_moved && !p.split;
}

// The decision for one list (placed by place_cb; ndisp = the dispatches counted while it was recorded).
inline CfWhy cf_decide(const CfOtherCfg& c, const PlaceIn& in, const Place& p, uint32_t ndisp) {
    if (!cf_places(c.mode) || !cf_candidate(in, p)) return CfWhy::NotCand;
    if ((c.max && ndisp >= c.max) || (c.min && ndisp < c.min)) return CfWhy::Size;
    const bool ts = (in.flags & kPcTs) != 0;
    if ((c.ts == CfTs::Ts && !ts) || (c.ts == CfTs::NoTs && ts)) return CfWhy::Ts;
    if (in.flags & kCfBlock) return CfWhy::Block;
    if (!in.twin_ok && (in.flags & kPcXfer)) return CfWhy::TwinBad;
    return CfWhy::Treat;
}

// The placement of a treated list: on its frame's owner in full, its twin on the other card; counted as an owner-only conflict (as
// owner_small's small lists). An unanchored submit's owner is the frame counter's (pair_sync.h attribute: frame = the counter).
inline void cf_apply(Place& p, uint8_t owner) {
    p.run = Run::Owner;
    p.card = owner;
    p.twin = true;
    p.conflict = true;
    p.cf_both = false;
    p.ts_both = false;
    p.cf_event = false;
    p.split = false;
}

// nohv: the class of a pipeline (every pipeline BOTH: the other card runs every draw and dispatch of a split list) and of a non-pipeline
// command (vkCmdClearAttachments BOTH: it writes the other card's device-local attachments as a draw would). Anything else unchanged.
inline uint32_t cf_pipe_class(bool nohv, uint32_t cls) { return nohv ? VK_PAIR_CLASS_BOTH_WDB : cls; }
inline CCls cf_npc(bool nohv, CKind k, CCls c) { return (nohv && k == CKind::ClearAtt && c == CCls::Owner) ? CCls::Both : c; }

// twinhv: a copy into host-visible memory goes into the twin too only when it is a BUFFER destination the layer knows, outside a render
// scope, after a buffer-writing pipeline was bound in this recording (a conflict list's readback; a list without such a pipeline is never a
// conflict, so its twin keeps round 15's contents)
inline bool cf_hv_to_twin(bool twinhv, bool buffer_dst, bool unknown_dst, bool outside, uint32_t flags_so_far) {
    return twinhv && buffer_dst && !unknown_dst && outside && (flags_so_far & kPcBufwBind);
}

// PAIR_CFOTHER counters (frames only; written by the submit path with relaxed increments, only while the knob places lists; the
// record-time twinhv counts only under twinhv). mz_* must stay 0.
struct CfoCounters {
    std::atomic<uint64_t> cand{0};     // candidates (event-free conflict lists on both cards in frames)
    std::atomic<uint64_t> treated{0};  // of them placed on the owner (twin or twinhv)
    std::atomic<uint64_t> left[static_cast<size_t>(CfWhy::kCount)]{};  // of them left whole / split, by reason (Size, Ts, Block, TwinBad)
    std::atomic<uint64_t> unanch{0};   // treated lists of a submit without a producer edge (owner: the frame counter's)
    std::atomic<uint64_t> owner_a{0}, owner_b{0};  // treated lists by owner card
    std::atomic<uint64_t> twin_sent{0};            // treated lists whose twin went to the other card (a twin with commands)
    std::atomic<uint64_t> ts{0};                   // treated lists with timestamps (written by the owner only)
    // twinhv: copies into host-visible buffers recorded into twins (record time, every recording) and those of a TREATED list that were not
    // (inside a render scope, an image or unknown destination, or before a buffer-writing pipeline was bound: that readback stays one-writer)
    std::atomic<uint64_t> hv_in{0}, hv_out_treated{0}, hv_lists{0};
    // must stay 0: a twin carrying host-visible copies sent for a list the knob did not treat (twinhv; e.g. a conflict with an event);
    // a treated list holding a kCfBlock flag, still placed on both cards, split, or one at which pair mode stops
    std::atomic<uint64_t> mz_hv_other{0}, mz_block{0}, mz_both{0}, mz_split{0}, mz_off{0};
    std::atomic<uint64_t> nohv_pipes{0};  // nohv: pipelines handed BOTH that round 15 would have handed OWNER
};

}  // namespace wdb::pair
