// AFR Stage 2b P6, first runtime cut ("sync at present", docs/AFR.md "Dependency synchronisation"): the pure decisions of
// afr_depsync.cpp. No Vulkan calls, no layer state; unit-tested in tests/unit/test_afr_depsync_logic.cpp.
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>

#include "layer/mirror/afr_dep_logic.h"
#include "layer/mirror/afr_dep_profile.h"
#include "layer/mirror/dep_logic.h"

namespace wdb::mirror::afr::dsync {

// Why a present synchronises nothing (AFR_DEP_SYNC skip=, counted per reason).
enum class Skip : uint8_t { None, Off, ExecBoth, SameOwner, NoImages };
inline const char* to_string(Skip s) {
    switch (s) {
        case Skip::Off: return "afr_off";
        case Skip::ExecBoth: return "exec_both";
        case Skip::SameOwner: return "same_owner";
        case Skip::NoImages: return "no_images";
        case Skip::None: break;
    }
    return "none";
}

// The present of a frame `owner` rendered: its transfer-policy images go to the other device when the next frame belongs to
// that device. exec=both runs every frame on both devices, so nothing is ever stale there.
inline Skip present_decision(bool afr_on, bool exec_owner, uint8_t owner, uint8_t next_owner, uint32_t tracked) {
    if (!afr_on) return Skip::Off;
    if (!exec_owner) return Skip::ExecBoth;
    if (owner == next_owner) return Skip::SameOwner;
    if (tracked == 0) return Skip::NoImages;
    return Skip::None;
}

// One image's layout as the application's submitted work leaves it. Unknown (0, VK_IMAGE_LAYOUT_UNDEFINED) until a submitted
// recording sets it; a recording whose notes overflowed makes every tracked image unknown until its next note (a transfer
// needs the real layout as the source of its copy-out barrier).
inline constexpr uint32_t kLayoutUnknown = 0;
inline constexpr uint32_t kLayoutPreinit = 8;  // VK_IMAGE_LAYOUT_PREINITIALIZED: never a copy source layout
inline bool copyable_layout(uint32_t layout) { return layout != kLayoutUnknown && layout != kLayoutPreinit; }

// promote()'s candidates for one present (at most `max`). The images the proof left out come first (up to max / 2 of them, in their
// own rotation): when a proof breaks, the image must be promoted at the next present, not when the round robin over every
// candidate reaches it. The rest: round robin over the others from *scan. any_left: some image was left out (else no first pass).
template <class C, class T, class Eligible, class Left>
uint32_t pick_candidates(const C& v, size_t* scan, size_t* left_scan, T** out, uint32_t max, bool any_left, Eligible eligible, Left left) {
    uint32_t n = 0;
    const size_t total = v.size();
    if (any_left && total) {
        size_t i = 0;
        for (; i < total && n < max / 2; ++i) {
            T* x = v[(*left_scan + i) % total];
            if (eligible(x) && left(x)) out[n++] = x;
        }
        *left_scan = (*left_scan + i) % total;
    }
    size_t i = 0;
    for (; i < total && n < max; ++i) {
        T* x = v[(*scan + i) % total];
        if (eligible(x) && !(any_left && left(x))) out[n++] = x;
    }
    *scan = total ? (*scan + i) % total : 0;
    return n;
}

// The layouts promote() records for each device's copy of a newly promoted image. `out` holds, on entry, the layouts the layer
// followed per device at submit while the image had no channels (afr_depsync.cpp apply_notes: each device's copy changes layout
// only by the recordings that device runs, the full one or its xfer variant). After the proof broke (proof_break) those followed
// layouts are kept: the frames run while it was left out may have left the two copies in different layouts, and the next owner
// changes repair what differs (a transfer from the device that holds the contents, or layout_fix). Otherwise (a first promotion
// or a learning window) both are taken to be in the application's layout, as before the followed layouts existed.
inline void promoted_layouts(bool proof_break, uint32_t layout, uint32_t out[2]) {
    if (!proof_break) out[0] = out[1] = layout;
}

// F6 (review of the joined code): at a present after which the next frame belongs to another device, one tracked image after the
// fold (written_decision). The reader holds the newest contents (cur & next_dev) and nothing is sent, but its copy rests in another
// layout than the one the next frame was recorded against (next_layout != layout: the owner's frames changed the layout and the
// reader did not run those barriers, WDB_AFR_XFER=off or a recording it could not run). Barrier: the layer moves the reader's copy
// from next_layout to layout on the reader's half of the present queue, before the next frame (contents kept). Unknown: the reader's
// layout is not known (a transition from UNDEFINED would discard the contents): nothing can be done, the image is counted
// (skip_layout). None: nothing to do (a transfer replaces the reader's copy in the right layout anyway).
enum class Fix : uint8_t { None = 0, Barrier = 1, Unknown = 2 };
inline Fix layout_fix(bool transfer, uint8_t cur, uint8_t next_dev, uint32_t layout, uint32_t next_layout) {
    if (transfer || !(cur & next_dev) || !copyable_layout(layout) || next_layout == layout) return Fix::None;
    return copyable_layout(next_layout) ? Fix::Barrier : Fix::Unknown;
}

// Which devices a submitted command buffer changes the layouts of (bit 0: A, bit 1: B): those that run its full recording or its
// xfer variant (afr_logic.h cb_variant; the variant holds every barrier recorded outside a render scope and replays legacy render
// passes empty, so every layout change of the full recording). sync.cpp computes it per command buffer with the submit's route.
inline constexpr uint8_t kRunsA = 1, kRunsB = 2;

// Ruling 65: a profile line's needed levels and layers as the transport's subset (xfer::Shape mip_mask / layer_base / layer_count;
// 0 = all). Levels: a mask of the named levels; a named level the image does not have (or one past 31) keeps the image whole
// (why "subset_out_of_range"). Layers: one range, the smallest that holds every named layer (why "layers_hull" when that is more
// than was named); a layer the image does not have keeps it whole. A subset that names everything is "all" (why "").
struct SubsetOut {
    uint32_t mip_mask = 0, layer_base = 0, layer_count = 0;
    const char* why = "";
};
inline SubsetOut subset_of(const dep::Subset& mips, const dep::Subset& layers, uint32_t n_mips, uint32_t n_layers) {
    SubsetOut o;
    if (!mips.all()) {
        uint32_t mask = 0;
        bool bad = false;
        for (const auto& r : mips.r)
            for (uint32_t m = r.first; m <= r.second && !bad; ++m) {
                if (m >= n_mips || m >= 32) bad = true;
                else mask |= 1u << m;
            }
        if (bad) return o.why = "subset_out_of_range", o;
        const uint32_t all = n_mips >= 32 ? 0xffffffffu : (1u << n_mips) - 1u;
        o.mip_mask = mask == all ? 0u : mask;
    }
    if (!layers.all()) {
        uint32_t lo = UINT32_MAX, hi = 0;
        uint64_t named = 0;
        for (const auto& r : layers.r) lo = std::min(lo, r.first), hi = std::max(hi, r.second), named += uint64_t{r.second} - r.first + 1;
        if (hi >= n_layers) return SubsetOut{0, 0, 0, "subset_out_of_range"};
        if (named < uint64_t{hi} - lo + 1) o.why = "layers_hull";
        if (!(lo == 0 && hi + 1 == n_layers)) o.layer_base = lo, o.layer_count = hi - lo + 1;
    }
    return o;
}

// Image usage the transport needs on both devices: TRANSFER_SRC (copy-out) | TRANSFER_DST (copy-in).
inline constexpr uint32_t kUsageXfer = 0x1u | 0x2u;
inline uint32_t edited_usage(uint32_t usage) { return usage | kUsageXfer; }

// ---- second cut: when=written currency and the automatic selection ----------------------------------------------------

// WDB_AFR_DEPSYNC: off (default) | written | auto. written: the recon runs (WDB_AFR_REPORT=1 if unset) and a rule's when=written
// is honoured; auto: written, plus images the recon finds read in a frame after the frame that wrote them are synchronised
// without a profile. False: malformed (the caller keeps Off and warns).
enum class Mode : uint8_t { Off = 0, Written = 1, Auto = 2 };
inline bool parse_mode(const char* s, Mode* out) {
    if (!s || !*s || !std::strcmp(s, "off") || !std::strcmp(s, "0")) return *out = Mode::Off, true;
    if (!std::strcmp(s, "written")) return *out = Mode::Written, true;
    if (!std::strcmp(s, "auto")) return *out = Mode::Auto, true;
    return false;
}
inline const char* to_string(Mode m) { return m == Mode::Auto ? "auto" : m == Mode::Written ? "written" : "off"; }

// The present of a frame `owner_dev` (dep::kDevA / kDevB) rendered, for one tracked image under when=written. cur: the devices
// holding its newest contents (dep::Currency::cur). written: the recon saw a write or discard of it since the previous present,
// or could not follow every submit (an unobserved recording, lost events; for a storage image, a bindless bind). The writes
// of the frame are the owner's (exec=owner; a both-device command buffer is taken as the owner's: one transfer too many at
// worst). layout_changed: the reader's copy was left in another layout than the one the owner's frame ends in (a barrier is
// as good as a write: the next frame on the reader was recorded against the new layout). always: the rule's when=always.
struct WrittenIn {
    uint8_t cur = dep::kDevBoth;
    uint8_t owner_dev = dep::kDevA, next_dev = dep::kDevB;
    bool written = false, layout_changed = false, always = false;
};
struct WrittenOut {
    bool transfer = false;
    bool diverged = false;      // the owner did not hold the newest contents: after its write, its copy is sent (nobody holds
                                // all of it); without a write, nothing is sent
    uint8_t cur = dep::kDevBoth;  // after the fold (before the transfer; the caller adds next_dev once the copy-in is done)
};
inline WrittenOut written_decision(const WrittenIn& in) {
    WrittenOut o;
    uint8_t cur = in.cur;
    // C2 (owner & cur). A layout change alone counts only on an owner that holds the contents: on a stale owner it moves
    // nothing worth sending.
    if (in.written || (in.layout_changed && (cur & in.owner_dev))) cur = dep::apply_write(cur, in.owner_dev, in.owner_dev, false).cur;
    dep::SchedIn si{};
    si.cur = cur;
    si.owner_dev = in.owner_dev;
    si.next_exec = in.next_dev;
    si.policy = dep::Policy::Transfer;
    si.when = in.always ? dep::When::Always : dep::When::Written;
    si.copyable = true;
    si.owner_rendered = true;
    const dep::SchedOut so = dep::decide(si);
    cur = so.cur_after_always;
    if (so.kind == dep::SchedOut::Diverged) {  // the owner wrote over contents it did not hold: its copy is the best there is
        o.diverged = true;
        o.transfer = in.owner_dev != in.next_dev;
        o.cur = in.owner_dev;
        return o;
    }
    if (so.kind == dep::SchedOut::NotOnWriter) {  // the reader holds the newest contents, the owner does not: nothing to send
        o.diverged = true;
        o.cur = cur;
        return o;
    }
    o.transfer = so.kind == dep::SchedOut::Transfer;
    o.cur = cur;
    return o;
}

// The automatic selection. Candidates (their usage gets the transport's bits at creation; channels come at promotion): an
// image with a colour, depth/stencil or storage usage, single-sampled, not transient, that no profile rule names. Promoted:
// a candidate the recon classes persistent (read or partly rewritten the frame after render wrote it), cache (read two or more
// frames after render wrote it) or uav (rewritten by a shader over its previous contents).
// Presents an auto candidate the owner rendered is synchronised for before the recon's class decides (afr_depsync.cpp promote).
inline constexpr uint64_t kLearnFrames = 8;
inline constexpr uint32_t kUsageColor = 0x10, kUsageDepth = 0x20, kUsageStorage = 0x8, kUsageTransient = 0x40;
inline bool auto_candidate(uint32_t usage, uint32_t samples) {
    return (usage & (kUsageColor | kUsageDepth | kUsageStorage)) && !(usage & kUsageTransient) && samples <= 1;
}
inline bool auto_promote(::wdb::mirror::dep::ResClass c) {
    using RC = ::wdb::mirror::dep::ResClass;
    return c == RC::Persistent || c == RC::Cache || c == RC::Uav;
}
// The profile line that freezes a promotion (AFR_DEP_AUTO_PROFILE): exact signature and ordinal, policy=transfer.
inline std::string auto_profile_line(const std::string& sig, uint32_t ord) {
    return "image sig=" + sig + " ord=" + std::to_string(ord) + " policy=transfer when=written";
}

// ---- the selection rule (DECISIONS rulings 41, 43, 44) ----------------------------------------------------------------------
// conservative (the default of WDB_AFR_DEPSYNC=auto on every device from the first frame, ruling 44): an image render wrote is
// synchronised unless every later frame's first visible access to it was a full overwrite (cons_verdict), together with what
// the recon does see (an image the reads rule would promote is promoted too). reads: promote only what the recon classes
// persistent / cache / uav (auto_promote): it needs the next frame's read to be SEEN, and the recon never sees a read made
// through a descriptor; it remains as the test knob WDB_TEST_DEPSYNC_RULE=reads (the benches' negative control).
// exact (DECISIONS ruling 56, afr_depsync_proof.h): the conservative rule, except that an image the layer can prove is discarded or
// fully replaced at its first use in every frame (and never rests in a readable layout before it) is left out; a broken proof
// promotes an image it had left out for good. kAutoRule says what auto (the default) means; WDB_TEST_DEPSYNC_RULE=exact names it.
enum class Rule : uint8_t { Reads = 0, Conservative = 1, Exact = 2 };
inline const char* to_string(Rule r) { return r == Rule::Exact ? "exact" : r == Rule::Conservative ? "conservative" : "reads"; }
enum class RuleKnob : uint8_t { Auto = 0, Reads = 1, Conservative = 2, Exact = 3 };
inline bool parse_rule_knob(const char* s, RuleKnob* out) {
    if (!s || !*s || !std::strcmp(s, "auto")) return *out = RuleKnob::Auto, true;
    if (!std::strcmp(s, "reads")) return *out = RuleKnob::Reads, true;
    if (!std::strcmp(s, "conservative")) return *out = RuleKnob::Conservative, true;
    if (!std::strcmp(s, "exact")) return *out = RuleKnob::Exact, true;
    return false;
}
inline const char* to_string(RuleKnob k) {
    return k == RuleKnob::Reads ? "reads" : k == RuleKnob::Conservative ? "conservative" : k == RuleKnob::Exact ? "exact" : "auto";
}
// What WDB_TEST_DEPSYNC_RULE=auto (the default) means. Ruling 56: exact, because every bench, the audit and the Direct3D programs
// on the pair stayed exact with it (docs/AFR.md 17.9); WDB_TEST_DEPSYNC_RULE=conservative keeps the old selection for comparison.
inline constexpr Rule kAutoRule = Rule::Exact;

// "Blind to descriptor reads" as ruling 41 defined it: at least one submitted recording bound a bindless-style set
// (Tracker::bindless_submits: a binding of 1024 or more descriptors, a MUTABLE_EXT binding, or an UPDATE_AFTER_BIND_POOL layout).
// Since ruling 44 it is reported only (AFR_DEP_SYNC_TOTAL blind=, blind_frame=): it no longer chooses the rule.
inline bool blind_declared(uint64_t bindless_submits) { return bindless_submits > 0; }
inline Rule rule_in_use(RuleKnob k) {
    return k == RuleKnob::Reads ? Rule::Reads : k == RuleKnob::Conservative ? Rule::Conservative : k == RuleKnob::Exact ? Rule::Exact : kAutoRule;
}

// WDB_AFR_DEPSYNC_PRESENTED (ruling 43's escape hatch): skip (default) | sync (presented images are selected as any other).
inline bool parse_presented(const char* s, bool* sync) {
    if (!s || !*s || !std::strcmp(s, "skip")) return *sync = false, true;
    if (!std::strcmp(s, "sync")) return *sync = true, true;
    return false;
}

// Ruling 43: a presented image. Every frame that wrote it (render, frames_w > 0) also presented it (frames_pres: its contents
// went into a real swapchain image in that frame, see dep::ResCounts::frames_pres). Counts cover the run so far, so one frame that
// writes it without presenting it ends it for good.
inline bool presented(const ::wdb::mirror::dep::ResCounts& c) { return c.frames_w > 0 && c.frames_pres >= c.frames_w; }

// The conservative rule as a pure function of an image's observed run counts (dep::ResCounts: per frame-to-frame edge after a
// render write, the next frame's first visible access to it). Select: render wrote it and some later frame's first visible access
// was not a full overwrite: a read (read, read of older data: old_odd / old_even), a partial overwrite (rmw), a shader write over
// it (uav), or nothing at all (unk: the frame after left it untouched, which is how a read through a descriptor looks), unless the
// image is presented (ruling 43) and "untouched" is all there is: then Skip, first=presented (sync_presented: the escape hatch
// WDB_AFR_DEPSYNC_PRESENTED=sync selects it). Skip: every edge seen so far was a full overwrite (over: a clear of the whole image,
// a load operation that discards or clears over the full render area, a whole-image copy into it). Wait: no edge yet (render wrote
// it in the latest frame only), or never written by render (xfer_only: uploads are replicated, not a dependency).
enum class Cons : uint8_t { Wait = 0, Select = 1, Skip = 2 };
struct ConsOut {
    Cons v = Cons::Wait;
    const char* first = "none";  // what made the choice: read | partial | untouched | presented | overwrite | none | unwritten
};
inline ConsOut cons_verdict(const ::wdb::mirror::dep::ResCounts& c, bool sync_presented = false) {
    ConsOut o;
    if (c.frames_w == 0) return o.first = "unwritten", o;
    if (c.e_read || c.old_odd || c.old_even) return o.v = Cons::Select, o.first = "read", o;
    if (c.e_rmw || c.e_uav) return o.v = Cons::Select, o.first = "partial", o;
    if (c.e_unk && !sync_presented && presented(c)) return o.v = Cons::Skip, o.first = "presented", o;
    if (c.e_unk) return o.v = Cons::Select, o.first = "untouched", o;
    if (c.e_over) return o.v = Cons::Skip, o.first = "overwrite", o;
    return o;
}

// One candidate under the rule in use: promote now? (reads: the recon's class; conservative: cons_verdict Select, or what the
// reads rule would promote: ruling 44's "together with what the recon does see". exact: the same as conservative here; the proof,
// which needs the tracker's per-image state, is applied before it in afr_depsync.cpp selects: proof::exact_choice.)
inline bool rule_selects(Rule r, bool classed, ::wdb::mirror::dep::ResClass c, const ::wdb::mirror::dep::ResCounts& counts,
                         bool sync_presented = false) {
    const bool by_reads = classed && auto_promote(c);
    if (r == Rule::Reads) return by_reads;
    return by_reads || cons_verdict(counts, sync_presented).v == Cons::Select;
}

// A recording's layout notes (runtime.h CbState::dsync_note; afr_depsync.cpp note): a barrier note (aux null) for an image that
// already has one replaces it: the earlier note is removed and the new one appended, so the notes stay in recording order and an
// image transitioned several times in one recording takes one slot (ruling 54: with auto the default, every candidate image's
// barriers are noted; a game-like frame transitions each target twice and overflowed 8 slots, leaving images out of transfers as
// skip_layout). Render pass notes (aux set) are never merged. False: no slot left (the caller marks the recording overflowed).
template <class Note>
inline bool add_layout_note(Note* notes, uint8_t* n, uint32_t cap, const void* key, const void* aux, uint32_t layout) {
    if (!aux) {
        for (uint32_t i = 0; i < *n; ++i) {
            if (notes[i].key != key || notes[i].aux) continue;
            for (uint32_t j = i + 1; j < *n; ++j) notes[j - 1] = notes[j];
            notes[*n - 1] = Note{key, aux, layout};
            return true;
        }
    }
    if (*n >= cap) return false;
    notes[(*n)++] = Note{key, aux, layout};
    return true;
}

}  // namespace wdb::mirror::afr::dsync
