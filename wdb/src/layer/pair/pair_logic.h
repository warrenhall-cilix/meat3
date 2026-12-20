// Pair mode, pure logic: the decisions of the layer above one VkDevice that spans two identical cards (the pair driver,
// VK_WDB_pair). No Vulkan calls and no layer state, so it is unit-tested on its own (tests/unit/test_pair_logic.cpp).
// Design: reports-2616904/twocard/pairmode/PAIR-MODE-DESIGN.md, as corrected by DESIGN-REVIEW.md and ruling 75
// (DECISIONS-addendum-4.md); where they disagree, ruling 75 wins. The handover notes are pairmode/M1-NOTES.md.
#pragma once

#include <atomic>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "layer/mirror/afr_logic.h"
#include "layer/mirror/spirv_reflect.h"
#include "layer/pair/vk_wdb_pair.h"

namespace wdb::pair {

using Pattern = mirror::afr::Pattern;

// ---- cards: the values are VkPairSubmitInfoWDB::targetMask bits (vk_wdb_pair.h) ---------------------------------------
inline constexpr uint8_t kCardA = 1, kCardB = 2, kCardBoth = 3;
inline uint8_t card_of(uint8_t owner) { return owner ? kCardB : kCardA; }  // afr_logic.h owner (0 = A, 1 = B) -> card
inline uint8_t other_card(uint8_t c) { return c == kCardB ? kCardA : kCardB; }
inline const char* card_name(uint8_t c) {
    switch (c) {
        case kCardA: return "a";
        case kCardB: return "b";
        case kCardBoth: return "both";
        default: return "none";
    }
}

// ---- WDB_AFR_BACKEND (ruling 75 Q2) ---------------------------------------------------------------------------------------
// devices: the two-device mode (the mirror; the default). pair: pair mode on a pair device, pass-through (one line) on any other.
// auto: pair mode when a physical device of the instance lists VK_WDB_pair, else the two-device mode.
enum class Backend : uint8_t { Devices, Pair, Auto };
inline std::optional<Backend> parse_backend(std::string_view s) {
    std::string t;
    for (char c : s)
        if (c != ' ' && c != '\t') t += static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
    if (t.empty() || t == "devices") return Backend::Devices;
    if (t == "pair") return Backend::Pair;
    if (t == "auto") return Backend::Auto;
    return std::nullopt;
}
inline const char* to_string(Backend b) { return b == Backend::Pair ? "pair" : b == Backend::Auto ? "auto" : "devices"; }
// The decision at vkCreateInstance: true = pair mode for this instance (the mirror's device-B bring-up never runs).
inline bool use_pair(Backend b, bool any_pair_device) { return b == Backend::Pair || (b == Backend::Auto && any_pair_device); }

// ---- the driver's health (VkPairDeviceInfoWDB) ------------------------------------------------------------------------------
struct InfoSnap {
    bool ok = false;  // vkGetPairInfoWDB returned VK_SUCCESS
    uint32_t cards = 0;
    bool lost[2] = {false, false};
    bool device_lost = false;
    uint64_t fallback = 0, refused = 0;
    std::optional<uint64_t> a_only;  // live card-A-only objects, once the driver reports them (ruling 72b); nullopt: not reported
    bool diverged = false;           // spec 3 (ruling 72b): card B missed work, sticky
    std::optional<uint32_t> untagged;  // spec 3: the driver's untagged default (VK_PAIR_TARGET_BOTH_WDB, or A with RADV_PAIR_TARGET=a)
    uint32_t spec = 0;               // the driver's VK_WDB_pair spec version
    std::optional<bool> xsync;       // spec 5 (round 9, R10B-L1): VkPairDeviceSyncInfoWDB::noImplicitCrossCardWait; nullopt: not reported
};

// Why a pair device does not run pair mode (PAIR_INIT reason=), or why it stopped (PAIR_FATAL reason=).
enum class Reason : uint8_t {
    Ok,
    NoExt,             // the physical device does not list VK_WDB_pair
    NoEntry,           // vkGetDeviceProcAddr(device, "vkGetPairInfoWDB") is null
    InfoFailed,        // vkGetPairInfoWDB failed
    OneCard,           // cardCount != 2 (card B could not be attached)
    CardLost,          // cardLost[0] or [1]
    DeviceLost,        // deviceLost
    Fallback,          // fallbackSubmits > 0: a both-card submit ran on card A alone (card B diverged)
    Refused,           // refusedSubmits > 0
    AOnly,             // a card-A-only object is alive (ruling 72b's count): nothing may run on card B
    TargetEnv,         // RADV_PAIR_TARGET is set in the environment (REVIEW2 R2-4)
    HiddenExtEnabled,  // the application enabled an extension pair mode hides (design 2.2 step 4)
    Diverged,          // spec 3: the driver says card B has diverged (sticky: every later card-B-only submit is refused)
    UntaggedA,         // spec 3: the driver's untagged default is card A (RADV_PAIR_TARGET=a): every card-B-only submit is refused
    OldSpec,           // the driver's VK_WDB_pair spec version is below 3 (its VkPairDeviceInfoWDB is smaller; stage 4 needs 3)
    XsyncNoXwait,      // round 9 (REVIEW10B R10B-L1): the driver's RADV_PAIR_XSYNC switch is on (card B does not implicitly wait for card A),
                       // WDB_PAIR_XWAIT=0 was set explicitly and card B may execute: never a silent mix (xwait_decision)
    kCount,
};
inline const char* to_string(Reason r) {
    static const char* const k[] = {"ok",       "no_ext",  "no_entry", "info_failed", "one_card",   "card_lost",
                                    "device_lost", "fallback", "refused", "a_only", "target_env", "hidden_ext_enabled",
                                    "diverged", "untagged_a", "old_spec", "xsync_no_xwait"};
    return static_cast<size_t>(r) < sizeof(k) / sizeof(k[0]) ? k[static_cast<size_t>(r)] : "?";
}

// The first reason a snapshot forbids pair mode; Ok when two healthy cards and no counter moved. At entry every counter must be
// zero, so a later non-zero value is always news. Ruling 75 / PMR-4: from a running pair device any non-Ok result is FATAL
// (a fallback cannot be recovered from: card B has diverged), never a quiet switch to card A.
// Round 17 (ruling 131d, FIX12 C): card_b_idle = card B idle BY PLAN (WDB_PAIR_DRY=1|2: every batch and present is tagged card A).
// Then a card-A-only object (the driver's RADV_PAIR_STOCK=desc|cs|upload|shader measurement objects) can do no harm and does
// NOT stop pair mode; every other reason is unchanged, and without the plan the stop is exactly as before (a_only_dry_ok).
inline bool a_only_dry_ok(bool card_b_idle) { return card_b_idle; }
inline Reason health(const InfoSnap& s, bool card_b_idle = false) {
    if (!s.ok) return Reason::InfoFailed;
    if (s.device_lost) return Reason::DeviceLost;
    if (s.cards != 2) return Reason::OneCard;
    if (s.lost[0] || s.lost[1]) return Reason::CardLost;
    if (s.fallback) return Reason::Fallback;
    if (s.refused) return Reason::Refused;
    if (s.diverged) return Reason::Diverged;
    if (s.untagged && *s.untagged != VK_PAIR_TARGET_BOTH_WDB) return Reason::UntaggedA;
    if (s.a_only && *s.a_only && !a_only_dry_ok(card_b_idle)) return Reason::AOnly;
    return Reason::Ok;
}

struct EntryIn {
    bool has_ext = false;         // VK_WDB_pair listed by the physical device
    bool has_entry = false;       // vkGetPairInfoWDB found
    bool target_env = false;      // RADV_PAIR_TARGET set (any value)
    bool hidden_enabled = false;  // the application enabled a hidden extension
    bool card_b_idle = false;     // round 17: WDB_PAIR_DRY=1|2 (health's card_b_idle: a card-A-only object does not refuse entry)
    InfoSnap info;
};
// Design 2.2 with ruling 73.1: VK_WDB_pair advertised, the entry point, RADV_PAIR_TARGET unset, no hidden extension enabled,
// two cards, nothing lost, no counter moved, no card-A-only object.
inline Reason entry_decision(const EntryIn& e) {
    if (!e.has_ext) return Reason::NoExt;
    if (!e.has_entry) return Reason::NoEntry;
    if (e.target_env) return Reason::TargetEnv;
    if (e.hidden_enabled) return Reason::HiddenExtEnabled;
    if (e.info.spec < 3) return Reason::OldSpec;
    return health(e.info, e.card_b_idle);
}

// ---- round 9 (REVIEW10B R10B-L1): the interlock between the driver's RADV_PAIR_XSYNC switch and WDB_PAIR_XWAIT ----------------------
// Under the switch card B no longer waits implicitly for card A on never-exported memory; WDB_PAIR_XWAIT is what keeps those orders
// (M8-XWAIT.md). So the layer must never run card B with the switch on and the knob off.
// Where the layer learns the switch: the driver's report (VK_WDB_pair spec >= 5: VkPairDeviceSyncInfoWDB chained into vkGetPairInfoWDB),
// else the process environment (RADV_PAIR_XSYNC=1|true: a spec-4 driver of rounds 9-10b turns the switch on from exactly that).
enum class XsyncSrc : uint8_t { Driver, Env };
inline const char* to_string(XsyncSrc s) { return s == XsyncSrc::Driver ? "driver" : "env"; }
// RADV_PAIR_XSYNC as the driver parses it (INTERFACE.md 1, round 10): only "1" and "true" turn it on.
inline bool xsync_env_on(const char* v) { return v && (!std::strcmp(v, "1") || !std::strcmp(v, "true")); }
struct XwaitIn {
    bool xsync = false;            // the switch is on (from the driver's report, else the environment)
    bool knob_set = false;         // WDB_PAIR_XWAIT was set (environment or config file)
    bool knob = false;             // its value
    bool card_b_may_execute = true;  // paired and not DRY (DRY=1|2: card B executes nothing)
};
struct XwaitOut {
    bool xwait = false;            // pd.xwait
    bool forced = false;           // the switch turned the knob on (one PAIR_XWAIT_FORCED line)
    bool stop = false;             // pair mode does not start (Reason::XsyncNoXwait)
    const char* why = "default";   // PAIR_INIT xwait_why=: default | knob | forced_xsync | refused_xsync | knob_off_card_b_idle
};
inline XwaitOut xwait_decision(const XwaitIn& in) {
    XwaitOut o;
    if (!in.xsync) {
        o.xwait = in.knob_set && in.knob;
        o.why = in.knob_set ? "knob" : "default";
        return o;
    }
    if (!in.knob_set) {  // the switch on, the knob not set: forced on
        o.xwait = o.forced = true;
        o.why = "forced_xsync";
        return o;
    }
    if (in.knob) {
        o.xwait = true;
        o.why = "knob";
        return o;
    }
    if (in.card_b_may_execute) {  // the switch on, WDB_PAIR_XWAIT=0 explicitly, card B may run: pair mode stops (never a silent mix)
        o.stop = true;
        o.why = "refused_xsync";
        return o;
    }
    o.why = "knob_off_card_b_idle";  // DRY: card B executes nothing, so the explicit 0 is a control measurement and is kept
    return o;
}

// ---- what an application command buffer holds (PCb::flags, set while it is recorded) -------------------------------------
// Each class has its own bit so that PAIR_STATS can say why a command buffer ran where it ran; kPcSide and kPcBufw are the masks the
// placement reads.
inline constexpr uint32_t kPcRender = 1u << 0;    // a render scope, a pipeline bind (a draw / dispatch may follow), ClearAttachments
inline constexpr uint32_t kPcQuery = 1u << 1;     // occlusion / statistics / other queries: begin, end, reset of a non-timestamp pool
inline constexpr uint32_t kPcTs = 1u << 2;        // timestamp writes (and resets of timestamp pools)
inline constexpr uint32_t kPcBufwBind = 1u << 3;  // ruling 60 bufw_bind/draw/dispatch: a bound pipeline may write a storage buffer or
                                                  // store through an address (reflection at creation; unreflected pipelines count)
inline constexpr uint32_t kPcXfer = 1u << 4;      // the twin holds commands (a twin-class command outside a render scope)
inline constexpr uint32_t kPcUnknown = 1u << 5;   // it executed a secondary the layer has no state for (PMR-12)
inline constexpr uint32_t kPcEvent = 1u << 6;     // set / reset / wait events
inline constexpr uint32_t kPcMarker = 1u << 7;    // a buffer marker into host-visible memory
inline constexpr uint32_t kPcHvDst = 1u << 8;     // a transfer (or query-result copy) into host-visible memory, an image in host-visible
                                                  // memory, or a buffer the layer does not know or that is not bound (the safe side)
inline constexpr uint32_t kPcBufwDst = 1u << 9;   // ruling 60 bufw_dst: image-to-buffer copy, query-result copy or marker into a buffer
                                                  // that is not host-visible (PMR-2)
inline constexpr uint32_t kPcBufwXfb = 1u << 10;  // ruling 60 bufw_xfb: transform feedback (PMR-2)
inline constexpr uint32_t kPcHvSet = 1u << 11;    // a descriptor set (or push descriptors) with a storage-buffer / storage-texel-buffer
                                                  // descriptor in host-visible memory was bound (or a set the layer cannot see into)
inline constexpr uint32_t kPcHvStore = 1u << 12;  // derived at placement (hv_store): kPcHvSet and a buffer-writing pipeline (kPcBufwBind):
                                                  // a shader may store into host-visible memory (M1R-11 / PMR-8): a side effect
// Round 5 (ruling 93b): the command buffer builds, updates or copies an acceleration structure (vkCmdBuildAccelerationStructuresKHR,
// ...IndirectKHR, vkCmdCopyAccelerationStructureKHR, vkCmdCopyAccelerationStructureToMemoryKHR, vkCmdCopyMemoryToAccelerationStructureKHR).
// Such a list is NEVER owner-only (place_cb): a card that traces against a structure it never built can hang, and the kernel then resets
// that card. Its scratch and structure buffers count as written (it is a buffer write the GPU keeps, like ruling 60's classes).
inline constexpr uint32_t kPcAccel = 1u << 13;
// Round 6 (M5-REVIEW F4 / F9): the list writes an acceleration structure, its build scratch or a serialization into HOST-VISIBLE memory
// (the pair driver's SHARED or PEER class: ONE object both cards see). The both-card rule above assumes per-card memory; run on both cards
// such a list has both cards build into one object at once (a corrupt structure). place_cb never runs it on both cards: pair mode stops
// (OffWhy::AccelShared). Set at record time from the structure's buffer (vkCreateAccelerationStructureKHR) and the scratch / destination
// address (vkGetBufferDeviceAddress*); an address the layer cannot map to a buffer is counted (as_addr_unknown), not flagged.
inline constexpr uint32_t kPcAccelHv = 1u << 14;
// Round 8 (M8-XWAIT.md; read only by WDB_PAIR_XWAIT and the counters, never by the placement):
//   kPcAddrStore  a bound pipeline may store through a buffer device address (PM-2 row 12: the layer cannot see where; with host-visible
//                 device-address memory alive such a list may write shared memory)
//   kPcGpuWait    a GPU-side wait on memory another command may write: vkCmdWaitEvents*, vkCmdCopyQueryPoolResults with
//                 VK_QUERY_RESULT_WAIT_BIT (REVIEW10 R10-F6: under RADV_PAIR_XSYNC its writer can be on the other card)
inline constexpr uint32_t kPcAddrStore = 1u << 15;
inline constexpr uint32_t kPcGpuWait = 1u << 16;
//   kPcQRead      a query-result copy (it READS a query pool, memory only the GPU writes): a card-A read the other card's later reset must
//                 follow (write after read on a shared object; M8-XWAIT.md 4)
inline constexpr uint32_t kPcQRead = 1u << 17;
// Round 12 (M11-EXTENSIONS.md; VK_EXT_descriptor_buffer, shown only with WDB_PAIR_SHOW=descriptor_buffer): the recording bound descriptor
// buffers (vkCmdBindDescriptorBuffersEXT, vkCmdSetDescriptorBufferOffsets(2)EXT). The application wrote those descriptors into its own
// memory, so the layer does not know which buffers (or images) a pipeline bound with them reaches. Read by the counters and the L3 count;
// the placement's safe side is that such a recording also gets kPcHvSet (set where the binds are intercepted: pair_cmd.cpp desc_buf;
// REVIEW-L11 L11-11: there is no descbuf_flags function): with a buffer-writing pipeline it may store
// into host-visible memory (hv_store), exactly as a descriptor set the layer never saw allocated.
inline constexpr uint32_t kPcDescBuf = 1u << 18;
// SN2-IMAGE-STATE-PLAN.md P1 (WDB_PAIR_IMG_BOTH=all): the command buffer writes an image the other card's later frames may read (a write the
// owner-only placement leaves stale on the other card). Not part of kPcBufw and not a side effect: with PlaceIn::img_both it counts as a
// buffer write for the placement (Both; an event list stays on the owner), without it nothing reads it.
inline constexpr uint32_t kPcImgW = 1u << 19;
// a host-visible side effect other than timestamps: one card runs it (73.6), except in Loading (ruling 81b)
inline constexpr uint32_t kPcSide = kPcQuery | kPcEvent | kPcMarker | kPcHvDst | kPcHvStore;
// ruling 60's four classes: the command buffer writes a buffer the GPU keeps, so both cards run it
inline constexpr uint32_t kPcBufw = kPcBufwBind | kPcBufwDst | kPcBufwXfb;
// M1R-11: a shader store into host-visible storage needs both a set with such a descriptor and a pipeline that may write. The layer
// sees bindings, not the pipeline's use of each one, so any such pair in one command buffer counts (the safe side); stores through a
// buffer device address are not visible to the layer at all (counted nowhere; docs/PAIR_LOG_FORMAT.md).
inline uint32_t hv_store(uint32_t flags) { return ((flags & kPcHvSet) && (flags & kPcBufwBind)) ? (flags | kPcHvStore) : flags; }

// P4-DIAG G (ghost mode, WDB_PAIR_DRY=3): what ghost routing does with one card-B command buffer. Drop: nothing in it a one-card run needs.
// Keep: it runs on card A as recorded (a query, event, buffer marker, host-visible write, shader store into host-visible memory (hv_store),
// store through a device address, GPU-side wait, or a recording the layer holds no state for). Stub: its only side effect is timestamp
// writes (and resets of timestamp pools), noted at record time (ts_ok: the note is complete and its replay stub was built): card A runs
// the stub, which replays exactly those. Over: the same, but the note is unusable (too long, a timestamp in a render scope, a secondary's):
// kept whole. test_drop: WDB_TEST_PAIR_GHOST_DROP_SIDE (negative control), a query or timestamp list is dropped.
enum class GhostCls : uint8_t { Drop, Keep, Stub, Over };
inline constexpr uint32_t kGhostKeepFlags = kPcQuery | kPcEvent | kPcMarker | kPcHvDst | kPcGpuWait | kPcHvStore | kPcAddrStore | kPcUnknown;
// Whether a recording's timestamp note could ever be replayed as a stub: not when it is kept whole for another reason, or writes buffers (such a list
// runs on both cards, never as a card-B-only list). The image-writer-on-both-cards case is not decidable here, so it builds the stub.
inline bool ghost_stub_possible(uint32_t flags) { return (flags & kPcTs) && !(hv_store(flags) & kGhostKeepFlags) && !(flags & kPcBufw); }
inline GhostCls ghost_cls(uint32_t flags, bool ts_ok, bool test_drop) {
    if (test_drop && (flags & (kPcQuery | kPcTs))) return GhostCls::Drop;
    const uint32_t f = hv_store(flags);
    if (f & kGhostKeepFlags) return GhostCls::Keep;
    if (!(f & kPcTs)) return GhostCls::Drop;
    return ts_ok ? GhostCls::Stub : GhostCls::Over;
}

// vkCmdExecuteCommands (PMR-12): the secondaries' flags are ORed into the primary; a secondary without state makes the primary
// unknown (and so pair mode turns off at its submit, PMR-19).
inline uint32_t merge_secondary(uint32_t primary, bool secondary_known, uint32_t secondary) {
    return primary | (secondary_known ? secondary : kPcUnknown);
}

// WDB_PAIR_IMG_BOTH (SN2-IMAGE-STATE-PLAN.md P2): the flags of a recording at its vkEndCommandBuffer. The hooks set kPcImgW on every pipeline
// bind, render scope and clear of attachments; a recording that wrote a swapchain image (swap_w: a render scope with a swapchain view, a
// transfer into one) gives it up, so the whole list keeps today's placement. Knob off: nothing is touched.
inline uint32_t img_flag(bool knob, bool swap_w, uint32_t flags) { return (knob && swap_w) ? (flags & ~kPcImgW) : flags; }

// WDB_PAIR_IMG_OWNER (SN2-IMAGE-STATE-PLAN.md P3; only used with WDB_PAIR_IMG_BOTH=all AND a non-empty demotion list): the per-recording facts
// that decide whether a recording gets kPcImgW when some pipelines are "demoted" (their binds do not set it). A bind of a pipeline that is not
// demoted still sets kPcImgW at once (bind() answers true), exactly as P2; a demoted bind sets nothing but is remembered. Image writes without a
// pipeline of their own (vkCmdClearAttachments, a render scope in which no pipeline was bound: load / clear ops only) cannot be left to a demoted
// pipeline, so they leave `bare` and finish() answers true for them. Everything is per recording: no allocation, no lock.
struct ImgDem {
    bool demoted = false;      // bound at least one demoted pipeline
    bool other = false;        // bound at least one pipeline that is not demoted
    bool bare = false;         // a pipeline-less image write
    bool scope = false;        // a render scope with non-swapchain attachments is open
    bool scope_bound = false;  // the scope has a pipeline: bound since it opened, or (no clear / resolve op) still bound from before; a secondary's bind counts
    bool gfx_cur = false;      // a graphics pipeline is bound (demoted or not; set by every graphics bind, nothing un-binds it)
    uint32_t dem_binds = 0;    // binds of demoted pipelines (this recording's own)
    bool bind(bool dem, bool gfx) {  // true: the caller adds kPcImgW. gfx: the graphics bind point (a compute bind says nothing about a render scope)
        if (gfx) gfx_cur = scope_bound = true;
        if (dem) {
            demoted = true;
            ++dem_binds;
            return false;
        }
        other = true;
        return true;
    }
    void clear_att() { bare = true; }
    void close_scope() {
        if (scope && !scope_bound) bare = true;
        scope = scope_bound = false;
    }
    // clears: a colour / depth / stencil attachment with loadOp CLEAR or a resolve (the scope writes images without any draw): such a scope needs a
    // bind of its own; one with LOAD / DONT_CARE ops only is covered by the graphics pipeline still bound from before it
    void open_scope(bool clears) {
        close_scope();  // (a scope opened inside an open one: invalid, but the first is settled)
        scope = true;
        scope_bound = gfx_cur && !clears;
    }
    void merge(const ImgDem& s) {  // vkCmdExecuteCommands: the secondary's facts into the primary (its own dem_binds were counted at its end)
        demoted = demoted || s.demoted;
        other = other || s.other;
        bare = bare || s.bare;
        if (s.demoted || s.other) scope_bound = true;  // it bound pipelines inside the primary's open scope
    }
    bool finish() {  // vkEndCommandBuffer: true = add kPcImgW (a pipeline-less image write)
        close_scope();
        return bare;
    }
    bool mixed() const { return demoted && other; }  // binds both kinds: stays flagged
};
// The flags of a recording at its vkEndCommandBuffer with the demotion list in use: kPcImgW for a pipeline-less image write, then P2's swapchain
// rule (swap_w wins). `flags` already holds kPcImgW from every bind of a pipeline that is not demoted.
inline uint32_t img_end(bool swap_w, uint32_t flags, ImgDem& r) {
    if (r.finish()) flags |= kPcImgW;
    return img_flag(true, swap_w, flags);
}

// ---- the frame clock --------------------------------------------------------------------------------------------------------
// frame = presents made so far on the device (design 3.5 rule 1; ruling 75 keeps the present count as the frame clock for
// M1-M2). Frame 0 is Loading: everything before the first present.
enum class Phase : uint8_t { Loading, Frame };
inline Phase phase_of(uint64_t frame) { return frame == 0 ? Phase::Loading : Phase::Frame; }
// The card that owns frame `frame`: the pattern's owner (frame 0: A). In Loading every command buffer runs on both cards (ruling 81b) and A is
// only the card that shows the loading frame (present_card).
inline uint8_t frame_owner(const Pattern& p, uint64_t frame) {
    return frame == 0 ? kCardA : card_of(mirror::afr::pattern_owner(p, frame));
}
// The tag of the present that ends frame `frame`: the card that drew it (INTERFACE.md 2.1); the loading frame is drawn on both
// (or A), so A shows it. After pair mode turned off, A.
inline uint8_t present_card(const Pattern& p, uint64_t frame, bool on) { return on ? frame_owner(p, frame) : kCardA; }

// ---- the placement of one application command buffer (design 3.1 as corrected) ------------------------------------------
// Owner: the command buffer runs in full on `card`; the other card runs its twin (stage 2; nothing while the twin is empty).
// Both:  it runs in full on both cards in one both-card batch.
enum class Run : uint8_t { Owner, Both };
// WDB_PAIR_CONFLICT (rulings 81c, G1 of M1B-REVIEW): where a "conflict" command buffer runs (ruling 60 buffer writes AND a non-timestamp
// side effect):
//   owner  every conflict on its frame's owner only (its twin on the other card)
//   both   ruling 81c: one whose ONLY side effect is a readback into host-visible memory (kPcHvDst) on both cards; any other on the owner
//   all    the lead's G1 ruling: EVERY conflict on both cards (its host-visible stores, readbacks, queries and timestamps are written
//          twice, last writer wins; the processor reads after the merged signal), EXCEPT one that sets, resets or waits on an event:
//          that one stays on the owner, counted apart (cf_event_kept). Why: events are ONE shared host-visible word on the pair driver
//          (INTERFACE.md 6). Run on both cards, card A's vkCmdResetEvent can land between card B's vkCmdSetEvent and card B's
//          vkCmdWaitEvents of the same command buffer, and card B then waits for a set that never comes (a GPU hang: ring timeout,
//          reset); the other order lets card A's set release card B's wait before card B's own work is done (a race). Both can happen,
//          so it is never run on both cards outside Loading.
//   owner_big    ruling 89d: as `all`, except that a BIG conflict (BigRule, judged when the command buffer is placed from what the
//                layer counted while it was recorded) runs on its frame's owner only (its twin on the other card)
//   owner_small  the inverse, for the experiment that finds the list holding the state that breaks the picture: a big conflict on
//                both cards, every other conflict on its owner only
// Events stay on the owner in all three (cf_event_kept).
// The default is `all` whenever the pattern gives frames to both cards, else `both` (default_conflict).
enum class ConflictMode : uint8_t { Owner, Both, All, OwnerBig, OwnerSmall };
inline const char* to_string(ConflictMode m) {
    switch (m) {
        case ConflictMode::Owner: return "owner";
        case ConflictMode::All: return "all";
        case ConflictMode::OwnerBig: return "owner_big";
        case ConflictMode::OwnerSmall: return "owner_small";
        default: return "both";
    }
}
// The modes that put each event-free conflict on both cards unless the size rule says otherwise.
inline bool conflict_all_like(ConflictMode m) { return m == ConflictMode::All || m == ConflictMode::OwnerBig || m == ConflictMode::OwnerSmall; }
inline bool conflict_sized(ConflictMode m) { return m == ConflictMode::OwnerBig || m == ConflictMode::OwnerSmall; }

// ---- what makes a command buffer "big" (ruling 89d; M2-DIAG.md section 2: the one big list of Cyberpunk 2077 holds timestamps and
// 38-380 dispatches, the small ones 5-20) -----------------------------------------------------------------------------------------
// Counted while the command buffer is recorded (pair_cmd.cpp: vkCmdDispatch* always under owner_big / owner_small; draws only when
// `draws` > 0, since intercepting every draw costs processor time), secondaries' counts added at vkCmdExecuteCommands. Big when the
// timestamp condition holds AND (dispatches >= `dispatches` (0: not used) OR draws >= `draws` (0: not used)). Knobs
// WDB_PAIR_BIG_DISPATCHES (default 30), WDB_PAIR_BIG_DRAWS (default 0), WDB_PAIR_BIG_TS (default 1: timestamps required).
struct BigRule {
    uint32_t dispatches = 30;
    uint32_t draws = 0;
    bool ts = true;
};
inline bool is_big(const BigRule& r, uint32_t ndisp, uint32_t ndraw, uint32_t flags) {
    if (r.ts && !(flags & kPcTs)) return false;
    return (r.dispatches && ndisp >= r.dispatches) || (r.draws && ndraw >= r.draws);
}
// PAIR_INIT big=: "d<dispatches>w<draws>t<0|1>", e.g. d30w0t1 (or "-" when the mode does not size conflicts)
inline std::string big_name(const BigRule& r) {
    return "d" + std::to_string(r.dispatches) + "w" + std::to_string(r.draws) + "t" + (r.ts ? "1" : "0");
}
// AccelEvent (round 5): a list that builds / updates / copies an acceleration structure AND sets, resets or waits on an event: neither
// placement is safe (owner-only leaves the other card without the structure; both cards share the event word, ConflictMode), so pair mode stops.
// Round 6: AccelShared (M5-REVIEW F4 / F9): a list with kPcAccelHv would run on both cards (Loading, the structure rule, exec=both).
// RtBufwEvent (F2): with ray tracing shown, a buffer-writing list would run on one card only (a conflict with an event: neither card
// placement is safe: the other card could build a structure from what it did not write, and events cannot run on both cards).
// Round 11 (REVIEW11 R11-F1, WDB_PAIR_SPLIT=1 only): QueryMix: a list that would run WHOLE on both cards in a frame touches a query pool
// whose slots a split list's OWNER-class commands wrote on one card only (INTERFACE.md 2.9 rule (1)); it runs on card A alone and pair mode
// stops (a lagging card's reset could erase the owner's result and a WAIT copy then spins: a ring timeout). Not under DRY (counted).
enum class OffWhy : uint8_t { None, UnknownCb, TwinLost, AccelEvent, AccelShared, RtBufwEvent, QueryMix };
inline const char* to_string(OffWhy w) {
    switch (w) {
        case OffWhy::UnknownCb: return "unknown_cb";
        case OffWhy::TwinLost: return "twin_lost";
        case OffWhy::AccelEvent: return "accel_event";
        case OffWhy::AccelShared: return "accel_shared";
        case OffWhy::RtBufwEvent: return "rt_bufw_event";
        case OffWhy::QueryMix: return "query_mix";
        default: return "none";
    }
}

struct PlaceIn {
    Phase phase = Phase::Frame;
    uint8_t owner = kCardA;  // the frame's owner card (frame_owner)
    uint32_t flags = 0;
    bool known = true;       // the layer has state for this command buffer
    bool exec_both = false;  // WDB_AFR_EXEC=both: the oracle
    bool unanchored = false; // the submit has no producer edge on another queue (pair_sync.h attribute, rule 3; decision Q4): both
    bool twin_ok = true;     // the twin exists or is not needed (false: allocation / begin / end of a needed twin failed)
    ConflictMode conflict = ConflictMode::Both;  // WDB_PAIR_CONFLICT (default_conflict): where conflicts run
    bool big = false;        // is_big(): read only under owner_big / owner_small
    // Round 5 (task 2): WDB_PAIR_ONECARD=solo in a pattern that gives every frame to one card (b, a): after Loading every command buffer
    // runs on its frame's owner alone, with no twin and nothing on both cards: the other card shows no frame and reads nothing it would
    // need (pairshim's shape). Acceleration structures included: the other card never traces either.
    bool solo = false;
    bool no_accel_rule = false;  // WDB_TEST_PAIR_NO_ACCEL_RULE=1 (negative control only): the round-5 rule off
    // Round 6 (M5-REVIEW F2): WDB_PAIR_RT=1 (ray tracing shown) outside solo: NO buffer-writing list runs on one card (place_cb). Every input
    // of a structure build is a buffer; the layer cannot tell which buffers feed a build, so a buffer written on one card only could feed
    // the other card's build (stale instance descriptors can name freed structure memory: a GPU fault / hang).
    bool rt = false;
    bool no_rt_rule = false;     // WDB_TEST_PAIR_NO_RT_RULE=1 (negative control only): the round-6 ray-tracing rule off
    bool no_hv_rule = false;     // WDB_TEST_PAIR_NO_ACCEL_HV_RULE=1 (negative control only): kPcAccelHv does not stop pair mode
    bool img_both = false;       // WDB_PAIR_IMG_BOTH=all: kPcImgW counts as a buffer write (place_cb_base); off: kPcImgW is not read
};
struct Place {
    Run run = Run::Owner;
    uint8_t card = kCardA;   // Owner: the card that runs it in full; Both: kCardBoth
    bool twin = false;       // Owner: the other card runs the twin
    bool conflict = false;   // buffer writes (ruling 60) and a non-timestamp side effect: owner only, counted (ruling 75 PMR-1)
    bool cf_both = false;    // a conflict run on both cards: ruling 81c (its only side effect a readback into host-visible memory, under
                             // WDB_PAIR_CONFLICT=both or all) or G1 (any conflict without an event, under all); written twice, last
                             // writer wins, the processor reads after a merged signal
    bool cf_event = false;   // WDB_PAIR_CONFLICT=all / owner_big / owner_small: a conflict kept on the owner because it uses events
    bool cf_big = false;     // owner_big / owner_small: a conflict judged big (wherever it ran; PAIR_STATS cf_big_*)
    bool cf_sized = false;   // owner_big / owner_small: an event-free conflict placed by its size (on the owner: the size rule put it there)
    bool accel = false;      // round 5: it builds / updates / copies an acceleration structure: on both cards (or pair mode stops: AccelEvent)
    bool accel_moved = false;  // ... and the placement without the round-5 rule would have run it on one card (owner, twin, conflict, size rule)
    bool solo = false;       // round 5: WDB_PAIR_ONECARD=solo placed it on the owner alone (no twin, not both)
    bool img_moved = false;  // WDB_PAIR_IMG_BOTH: Both only because of kPcImgW (the same input without img_both is not Both)
    bool rt_moved = false;   // round 6 (F2): ray tracing shown, a buffer writer the placement would have run on one card: on both instead
    bool ts_both = false;    // timestamps written by both cards (ruling 75 PMR-1: a buffer-writing cb whose only side effects are
                             // timestamps runs on both; last writer wins, the processor reads after a merged fence)
    OffWhy off = OffWhy::None;  // pair mode must stop at this submit (fatal while card B may execute, ruling 81d); the command buffer
                                // runs on A alone
    // round 10 (sub-list stage 1, WDB_PAIR_SPLIT=1; split_decide below): a Both placement whose OWNER-class work only the frame's owner
    // runs (the driver predicates it off on the other card: VkPairOwnerInfoWDB on its batch). Set by the submit path, never by place_cb;
    // plan_batch keeps split and whole command buffers in separate runs (one owner structure per driver batch)
    bool split = false;
    // round 13 (M9-SPLIT.md 13; WDB_PAIR_SPLIT=1 only, set by the submit path): split_decide's answer for this list (SplitWhy; kSwNone: not
    // decided, the knob off) for the time-weighted diagnostic (PAIR_SPLITTIME); the pool rule held it whole only through timestamp-only
    // pools (it would split with WDB_PAIR_QP_TS=1: counted qp_ts_would); it runs split with its timestamp-only pools BOTH-class (qp_ts_split)
    uint8_t sw = 0xff;
    bool qp_ts_would = false, qp_ts_split = false;
    // round 14 (WDB_PAIR_GPUWAIT_B=1, gw_to_b below): a list of a card-A frame that waits on the GPU for query results, run in full on
    // card B (card = kCardB, its twin on card A). Set by the submit path, never by place_cb
    bool gw_b = false;
};
inline constexpr uint8_t kSwNone = 0xff;

// Rows (ruling 75 over the design's table, with rulings 81b-c):
//   Loading (before the first present): EVERYTHING on both cards, whatever it holds (ruling 81b: as pairshim ran the game; side
//                                       effects are written twice, last writer wins; an unknown command buffer too)
//   unknown (no state, or an unknown secondary)            -> A alone, pair mode stops (PMR-19; fatal while card B may execute)
//   side = kPcSide (with kPcHvStore derived by hv_store)
//   conflict = kPcBufw and side; not single when it runs on both cards: under `both` (81c) one whose only side bit is kPcHvDst, under
//              `all` (G1) every one without kPcEvent
//   single = side (unless that conflict), or kPcTs without kPcBufw  (73.6: one writer of host-visible results)
//   (WDB_PAIR_IMG_BOTH=all: kPcImgW counts as kPcBufw in the rows below, so an image write is Both; a list with kPcEvent stays on the
//   owner (single); img_moved marks a list that is Both only because of it)
//   Frame, exec=both, unanchored or kPcBufw, not single     -> both (kPcTs with kPcBufw included: PMR-1; unanchored: Q4)
//   Frame, otherwise                                        -> owner full, other twin; conflict counted
//   a needed twin is bad (kPcXfer and !twin_ok): not single -> both; single -> pair mode stops (twin_lost)
inline Place place_cb_base(const PlaceIn& in);
inline Place place_cb_r5(const PlaceIn& in);
// Round 5 (ruling 93b, task 4): the acceleration-structure rule over every conflict setting. A list with kPcAccel runs on BOTH cards in a
// frame (owner_big, owner_small, owner, both and all alike; exec=both and Loading already put it there); its side effects (a compacted-size
// query, a readback of it) are then written by both cards, last writer wins, as under WDB_PAIR_CONFLICT=all. With an event it cannot run on
// both cards (one shared event word, ConflictMode) nor on one: pair mode stops (AccelEvent; fatal while card B may execute).
// WDB_PAIR_ONECARD=solo (a one-card pattern): the owner alone, as everything else there: the other card executes nothing after Loading.
inline Place place_cb_r5(const PlaceIn& in) {
    Place p = place_cb_base(in);
    if (in.phase == Phase::Loading || !in.known || (in.flags & kPcUnknown)) return p;
    if (in.solo) {
        if (p.off != OffWhy::None) return p;  // (twin_lost cannot happen without a twin; unknown handled above)
        Place s;
        s.run = Run::Owner;
        s.card = in.owner;
        s.twin = false;
        s.solo = true;
        s.accel = (in.flags & kPcAccel) != 0;
        return s;
    }
    if (!(in.flags & kPcAccel) || in.no_accel_rule) return p;
    p.accel = true;
    if (in.flags & kPcEvent) {
        p.accel_moved = p.run != Run::Both;
        p.run = Run::Owner;
        p.card = kCardA;
        p.twin = false;
        p.off = OffWhy::AccelEvent;
        return p;
    }
    if (p.run == Run::Both && p.off == OffWhy::None) return p;  // the rule already held for this list
    const uint32_t flags = hv_store(in.flags);
    p.accel_moved = true;
    p.run = Run::Both;
    p.card = kCardBoth;
    p.twin = false;
    p.off = OffWhy::None;
    p.ts_both = (flags & kPcTs) != 0;
    p.cf_both = (flags & kPcSide) != 0;  // its side effects written by both cards (counted as a conflict on both)
    p.conflict = false;
    p.cf_event = false;
    return p;
}
// Round 6 over round 5's placement (M5-REVIEW F2, F4, F9):
//   F2  ray tracing shown (in.rt) in a frame, not solo: a list with ruling 60's buffer writes (kPcBufw) that would run on one card runs on
//       BOTH cards (rt_moved; its side effects written by both, as under WDB_PAIR_CONFLICT=all); one with an event cannot: pair mode stops
//       (RtBufwEvent). pair_device.cpp also makes the conflict setting `all` under ray tracing (owner / both / owner_big / owner_small
//       refused with a PAIR_KNOB line), so only the event case is left for this rule in practice.
//   F4 / F9  a list with kPcAccelHv never runs on both cards (Loading, exec=both and the structure rule included): pair mode stops
//       (AccelShared). On one card (solo) it is harmless: one writer.
inline Place place_cb(const PlaceIn& in) {
    Place p = place_cb_r5(in);
    const bool known = in.known && !(in.flags & kPcUnknown);
    // (a twin that could not be made does not matter on both cards: TwinLost is replaced too)
    if (known && in.rt && !in.no_rt_rule && in.phase == Phase::Frame && !in.solo && (in.flags & kPcBufw) && p.run != Run::Both &&
        (p.off == OffWhy::None || p.off == OffWhy::TwinLost)) {
        if (in.flags & kPcEvent) {
            p.twin = false;
            p.card = kCardA;
            p.off = OffWhy::RtBufwEvent;
        } else {
            const uint32_t flags = hv_store(in.flags);
            p.rt_moved = true;
            p.off = OffWhy::None;
            p.run = Run::Both;
            p.card = kCardBoth;
            p.twin = false;
            p.ts_both = (flags & kPcTs) != 0;
            p.cf_both = (flags & kPcSide) != 0;
            p.conflict = false;
            p.cf_event = false;
        }
    }
    if (known && (in.flags & kPcAccelHv) && !in.no_hv_rule && p.run == Run::Both && p.off == OffWhy::None) {
        p.run = Run::Owner;
        p.card = kCardA;
        p.twin = false;
        p.off = OffWhy::AccelShared;
    }
    return p;
}
inline Place place_cb_base(const PlaceIn& in) {
    Place p;
    if (in.phase == Phase::Loading) {
        p.run = Run::Both;
        p.card = kCardBoth;
        p.ts_both = (in.flags & kPcTs) != 0;
        return p;
    }
    if (!in.known || (in.flags & kPcUnknown)) {
        p.card = kCardA;
        p.off = OffWhy::UnknownCb;
        return p;
    }
    const uint32_t flags = hv_store(in.flags);
    const uint32_t side_bits = flags & kPcSide;
    // WDB_PAIR_IMG_BOTH: an image write counts as ruling 60's buffer write (Both; with a side effect the conflict rules; an event list
    // stays on the owner through `single`). img_both off: kPcImgW is not read.
    const bool ts = flags & kPcTs, bufw = (flags & kPcBufw) || (in.img_both && (flags & kPcImgW));
    const bool conflict = bufw && side_bits;
    const bool event = (side_bits & kPcEvent) != 0;
    // owner_big: a big conflict on the owner; owner_small: a small one on the owner; every other event-free conflict on both cards
    const bool sized_owner = conflict && !event && ((in.conflict == ConflictMode::OwnerBig && in.big) ||
                                                    (in.conflict == ConflictMode::OwnerSmall && !in.big));
    const bool cf_both = conflict && !sized_owner &&
                         ((conflict_all_like(in.conflict) && !event) ||
                          (in.conflict != ConflictMode::Owner && side_bits == kPcHvDst));
    const bool single = (side_bits && !cf_both) || (ts && !bufw);
    const bool both_wanted = in.exec_both || in.unanchored || bufw;
    if (conflict && conflict_sized(in.conflict)) {
        p.cf_big = in.big;
        p.cf_sized = !event;
    }
    if (both_wanted && !single) {
        p.run = Run::Both;
        p.card = kCardBoth;
        p.ts_both = ts;
        p.cf_both = cf_both;
        if (in.img_both) {
            PlaceIn off = in;
            off.img_both = false;
            p.img_moved = place_cb_base(off).run != Run::Both;
        }
        return p;
    }
    p.run = Run::Owner;
    p.card = in.owner;
    p.twin = true;
    p.conflict = conflict;
    p.cf_event = conflict && event && conflict_all_like(in.conflict);
    if (!in.twin_ok && (flags & kPcXfer)) {
        if (!single) {
            p.run = Run::Both;
            p.card = kCardBoth;
            p.twin = false;
            p.ts_both = ts;
            p.conflict = false;
            p.cf_event = false;
        } else {
            p.twin = false;
            p.off = OffWhy::TwinLost;
        }
    }
    return p;
}

// ---- round 14 (M14-GPUWAIT.md; WDB_PAIR_GPUWAIT_B=1): the card for a list that waits on the GPU for query results -----------------
// Measured (M14-GPUWAIT.md): in Cyberpunk 2077 a card-A frame opens with a pipeline-less list that copies into a readback buffer; on card A
// it lasts 0.3-0.7 ms where the same list on card B lasts 28 us, and in 97 % of the long cases it ends within 30 us of the end of a card-B
// batch of the PREVIOUS frame: card A's graphics ring waits there (a query-result copy with VK_QUERY_RESULT_WAIT_BIT on slots card B wrote)
// until card B gets there. Nothing else ever makes card A wait for card B. Card B is the card whose waits never depend on the other card:
// with the default driver every card-B job waits for card A's earlier jobs (INTERFACE.md 5); under RADV_PAIR_XSYNC, WDB_PAIR_XWAIT (forced
// on there) orders card B after card A's earlier timestamp and query writes (pair_submit.cpp: rows 1 / 2 mark kPcTs / kPcSide lists). So
// with the knob such a list, placed on card A (the owner) in a card-A frame, runs in full on card B and its twin (the transfers into
// device-local memory it holds) on card A: each card ends with the contents it would have after a card-B-owned list. Only when:
//   - every host-visible write in it is a query-result copy with WAIT into a READBACK buffer (kBufHvRb: host-cached system memory, ONE
//     object both cards and the processor see, which no GPU command reads in Direct3D 12): one writer, card B; the application reads it
//     after its own signal of that submit, which is merged (it covers card B's work on the queue: PMR-18);
//   - nothing else in it is one-card work: no render scope or pipeline, no buffer writes, no timestamps or queries written, no events,
//     markers or structures (flags within kGwMovable): what remains is twin-class work, which the twin gives card A.
// Everything else stays where place_cb put it (counted by reason: PAIR_GWB).
inline constexpr uint32_t kGwMovable = kPcXfer | kPcHvDst | kPcQRead | kPcGpuWait;
enum class GwWhy : uint8_t { Move, NoWait, NotA, Side, Dst, Other };
inline GwWhy gw_to_b(const PlaceIn& in, const Place& p, uint32_t hv_side, uint32_t gw_rb) {
    if (!(in.flags & kPcGpuWait) || !(in.flags & kPcQRead)) return GwWhy::NoWait;
    if (in.phase != Phase::Frame || !in.known || in.solo || in.exec_both || in.owner != kCardA || p.run != Run::Owner || p.card != kCardA ||
        p.off != OffWhy::None)
        return GwWhy::NotA;
    if (in.flags & ~kGwMovable) return GwWhy::Other;
    if (gw_rb == 0) return GwWhy::Dst;
    if (hv_side != gw_rb) return GwWhy::Side;
    return GwWhy::Move;
}
inline void gw_apply(Place& p) {
    p.card = kCardB;
    p.gw_b = true;
}

// ---- where the batches go once pair mode is off (round 6, M5-REVIEW F1) ---------------------------------------------------------
// Before round 6 every batch went to card A after a stop or a fatal state. Under a one-card pattern (b) card A has executed nothing since
// Loading (solo) or only twins and buffer writers (twins): it holds none of the frames' images and, with ray tracing, none of the
// structures built since Loading, so it would build from, refit and trace structures it never had (a GPU hang / reset on the desktop
// card). The rule: the card that has everything keeps the work, or the device is reported lost with no work run:
//   not fatal (pair mode refused at entry, or a stop under DRY: card B executed nothing) -> card A, as before (card A has everything)
//   a pattern that gives frames to both cards -> card A, as before: card A ran every buffer writer and every structure list (rulings 60 /
//       round 5, and under ray tracing round 6's F2 rule); it lacks only the images of card B's frames (a wrong picture, no fault)
//   a one-card pattern -> its card (the frame's owner: it ran every command buffer since Loading); card B only while the driver is
//       healthy: after a driver-side loss (fallback, refusal, divergence, a lost card) card B's batches would be refused, so the batches
//       keep their waits, signals and fence and LOSE their command buffers, tagged card A (the application already gets
//       VK_ERROR_DEVICE_LOST; nothing runs on a card that lacks the frames' inputs)
// WDB_TEST_PAIR_OFF_TO_A=1 (negative control only): every batch to card A as before round 6.
struct OffRoute {
    uint8_t card = kCardA;
    bool drop_cbs = false;  // send the batches' waits, signals and fence only
};
inline OffRoute off_route(const Pattern& p, bool fatal, bool dry, bool driver_ok, bool test_to_a) {
    OffRoute r;
    if (!fatal || dry || test_to_a) return r;
    bool a = false, b = false;
    for (uint64_t f = 0; f < p.len; ++f) (mirror::afr::pattern_owner(p, f) ? b : a) = true;
    if (a && b) return r;  // a two-card pattern: card A
    if (!b) return r;      // pattern a: card A ran everything
    if (driver_ok) r.card = kCardB;
    else r.drop_cbs = true;
    return r;
}
inline const char* route_name(const OffRoute& r) { return r.drop_cbs ? "none" : card_name(r.card); }

// ---- the split of one application batch into driver batches (design 3.2 as corrected) ------------------------------------
// The hard rule: an application command buffer is in exactly one driver batch. The other card only ever gets layer twins.
enum class BKind : uint8_t { App, Twin, Wait };
struct DBatch {
    uint8_t card = kCardBoth;
    BKind kind = BKind::App;
    uint32_t first = 0, count = 0;  // App / Twin: the application command buffers [first, first + count) of the batch (Twin: their
                                    // twins, those that have one)
    bool waits = false;             // carries the application batch's waits
    bool signals = false;           // carries the application batch's signals (merged scope)
};
struct CbIn {
    Place place;
    bool has_twin = false;  // a twin with commands exists for it (stage 2)
};
// 1. Consecutive command buffers with the same (run, card) form a run. An Owner run emits [owner: cbs], then [other: twins] if
//    any of them has a twin; a Both run emits [both: cbs]. Round 10: split and whole Both command buffers never share a run (Place::split;
//    always false without WDB_PAIR_SPLIT, so the runs are those of before).
// 2. Waits (M1 has no shadow timelines, design 3.6 is M2): one driver batch -> it carries them. Several -> a leading batch with
//    no command buffers, tagged both, carries them: such a batch acts on both cards' queue timelines (INTERFACE.md 2.2), so every
//    later batch of the queue on either card waits, and a binary semaphore is still consumed once.
// 3. Signals: on the last driver batch made from THIS application batch (PMR-18: a later application batch of the same submit may
//    wait for them). The fence: the submit is one driver call, so it covers every batch of it.
// An application batch with no command buffers is passed as one batch tagged both (the driver acts on both cards anyway).
inline std::vector<DBatch> plan_batch(const std::vector<CbIn>& cbs, bool has_waits, bool has_signals) {
    std::vector<DBatch> out;
    if (cbs.empty()) {
        DBatch b;
        b.waits = has_waits;
        b.signals = has_signals;
        out.push_back(b);
        return out;
    }
    const uint32_t n = static_cast<uint32_t>(cbs.size());
    for (uint32_t i = 0; i < n;) {
        uint32_t j = i;
        bool twins = false;
        while (j < n && cbs[j].place.run == cbs[i].place.run && cbs[j].place.card == cbs[i].place.card && cbs[j].place.split == cbs[i].place.split) {
            twins = twins || (cbs[j].place.run == Run::Owner && cbs[j].place.twin && cbs[j].has_twin);
            ++j;
        }
        DBatch a;
        a.card = cbs[i].place.card;
        a.kind = BKind::App;
        a.first = i;
        a.count = j - i;
        out.push_back(a);
        if (twins) {
            DBatch t = a;
            t.card = other_card(a.card);
            t.kind = BKind::Twin;
            out.push_back(t);
        }
        i = j;
    }
    if (has_waits) {
        if (out.size() == 1) {
            out[0].waits = true;
        } else {
            DBatch w;
            w.kind = BKind::Wait;
            w.waits = true;
            out.insert(out.begin(), w);
        }
    }
    if (has_signals) out.back().signals = true;
    return out;
}

// PAIR_SPLIT shape=: "W" a wait-only batch, "A<n>" / "B<n>" / "X<n>" application command buffers on A / B / both, "tA<n>" / "tB<n>"
// twins on that card (n = the application command buffers the twin batch covers).
inline std::string shape_of(const std::vector<DBatch>& v) {
    std::string s;
    for (const DBatch& b : v) {
        if (!s.empty()) s += ',';
        if (b.kind == BKind::Wait) {
            s += 'W';
            continue;
        }
        if (b.kind == BKind::Twin) s += 't';
        s += b.card == kCardA ? 'A' : b.card == kCardB ? 'B' : 'X';
        s += std::to_string(b.count);
    }
    return s;
}

// ---- DRY mode (WDB_PAIR_DRY, ruling 76c item 4; ruling 81e) ------------------------------------------------------------------
// Everything is classified, placed, planned and twinned as in a real run and counted as planned; card B executes nothing.
//   1: what goes to the driver is each application batch AS IT IS, tagged card A (the plan's extra batches are what card B and the
//      card split need; on card A alone they would only add driver batches: ruling 81f). The application's waits order everything.
//   2: the plan's batches (shadow rewrite active: W1 / W2, owed waits, sinks, the application's signals placed as in a real run), every
//      one tagged A, twin batches as sinks on A or dropped (pair_sync.h dry_sync); a shadow wait waits for BOTH lanes' values, since
//      both lanes' work ran on card A (ruling 81e: the machinery meets the game's real semaphore graph with card B idle).
enum class Dry : uint8_t { Off = 0, App = 1, Rewrite = 2 };
inline std::optional<Dry> parse_dry(std::string_view s) {
    if (s.empty() || s == "0" || s == "off" || s == "false" || s == "no") return Dry::Off;
    if (s == "1" || s == "on" || s == "true" || s == "yes") return Dry::App;
    if (s == "2") return Dry::Rewrite;
    return std::nullopt;
}

// WDB_PAIR_CONFLICT=all|both|owner|owner_big|owner_small (rulings 81c, G1, 89d). Unset: default_conflict(pattern).
inline bool pattern_uses_both(const Pattern& p) {
    bool a = false, b = false;
    for (uint64_t f = 0; f < p.len; ++f) (mirror::afr::pattern_owner(p, f) ? b : a) = true;
    return a && b;
}
inline ConflictMode default_conflict(const Pattern& p) { return pattern_uses_both(p) ? ConflictMode::All : ConflictMode::Both; }
inline std::optional<ConflictMode> parse_conflict(std::string_view s, const Pattern& p) {
    if (s.empty()) return default_conflict(p);
    if (s == "all") return ConflictMode::All;
    if (s == "both") return ConflictMode::Both;
    if (s == "owner") return ConflictMode::Owner;
    if (s == "owner_big") return ConflictMode::OwnerBig;
    if (s == "owner_small") return ConflictMode::OwnerSmall;
    return std::nullopt;
}

// ---- statistics (docs/PAIR_LOG_FORMAT.md) -----------------------------------------------------------------------------------
// The placement of one command buffer as PAIR_STATS counts it:
//   owner     owner card in full, nothing for the other card (its twin is empty)
//   twin      owner card in full, its twin on the other card
//   both      both cards in full
//   conflict  ruling 60 buffer writes with a non-timestamp side effect: owner only (and its twin), counted (ruling 75 PMR-1)
//   unknown   no state for it (or an unknown secondary): pair mode turned off at its submit (PMR-19)
enum class Cat : uint8_t { Owner, Twin, Both, Conflict, Unknown, kCount };
inline Cat category(const Place& p, bool has_twin) {
    if (p.off == OffWhy::UnknownCb) return Cat::Unknown;
    if (p.run == Run::Both) return Cat::Both;
    if (p.conflict) return Cat::Conflict;
    return p.twin && has_twin ? Cat::Twin : Cat::Owner;
}
// Why a command buffer ran on both cards: bits, as many as apply (a buffer-writing command buffer in Loading counts for both).
inline constexpr uint32_t kWhyLoading = 1u << 0, kWhyExecBoth = 1u << 1, kWhyBufwBind = 1u << 2, kWhyBufwDst = 1u << 3, kWhyBufwXfb = 1u << 4,
                          kWhyTwinBad = 1u << 5, kWhyTsBoth = 1u << 6, kWhyUnanchored = 1u << 7, kWhyCfHvDst = 1u << 8, kWhyLoadingSide = 1u << 9,
                          kWhyCfAll = 1u << 10, kWhyLoadingEvent = 1u << 11, kWhyAccel = 1u << 12,
                          kWhyRt = 1u << 13;  // round 6 (F2): ray tracing shown, a buffer writer moved to both cards
inline uint32_t both_why(const PlaceIn& in, const Place& p) {
    if (p.run != Run::Both) return 0;
    uint32_t w = 0;
    if (in.phase == Phase::Loading) {
        w |= kWhyLoading;
        if (hv_store(in.flags) & kPcSide) w |= kWhyLoadingSide;  // ruling 81b: a side effect written by both cards
        if (in.flags & kPcEvent) w |= kWhyLoadingEvent;           // ruling 81b runs events on both cards too (the hazard of ConflictMode)
    }
    if (in.exec_both) w |= kWhyExecBoth;
    if (in.unanchored && in.phase == Phase::Frame) w |= kWhyUnanchored;
    if (in.flags & kPcBufwBind) w |= kWhyBufwBind;
    if (in.flags & kPcBufwDst) w |= kWhyBufwDst;
    if (in.flags & kPcBufwXfb) w |= kWhyBufwXfb;
    if (!in.twin_ok && (in.flags & kPcXfer) && in.phase == Phase::Frame) w |= kWhyTwinBad;
    if (p.ts_both) w |= kWhyTsBoth;
    if (p.cf_both) w |= (hv_store(in.flags) & kPcSide) == kPcHvDst ? kWhyCfHvDst : kWhyCfAll;
    if (p.accel) w |= kWhyAccel;
    if (p.rt_moved) w |= kWhyRt;
    return w;
}
// Which side effects made a buffer-writing command buffer a conflict that runs on its owner only: the kPcSide bits it carries
// (kPcHvStore derived). A readback-only conflict run on both cards (ruling 81c) is counted by both_why (kWhyCfHvDst) instead.
inline uint32_t conflict_why(const PlaceIn& in, const Place& p) { return p.conflict ? (hv_store(in.flags) & kPcSide) : 0; }
// Which side effects a conflict run on BOTH cards carries (G1 statistics: conflicts per reason and per placement; 81c's readback-only
// ones included).
inline uint32_t conflict_both_why(const PlaceIn& in, const Place& p) { return p.cf_both ? (hv_store(in.flags) & kPcSide) : 0; }

// ---- which cards hold a render write as current (design 4.2 currency rule, with PMR-5 and ruling 81b) -------------------------
// Frame: the frame's owner only (a both-run is taken as the owner's, AFR.md 17.5). Loading: both cards (ruling 81b: everything before
// the first present runs on both, so PMR-5's "split seen" case no longer exists). Used by the dependency selection (deferred, ruling
// 76b); kept here so the rule is tested with the placement.
struct LoadBook {
    uint8_t render_write(Phase ph, const Place& p, uint32_t /*flags*/, uint8_t owner) const {
        if (ph == Phase::Frame) return p.run == Run::Both ? owner : p.card;
        return kCardBoth;
    }
};

// PAIR_SPLIT lines: the first 64 and every 1000th.
inline bool split_sampled(uint64_t n) { return n < 64 || n % 1000 == 0; }

// ---- stage 0 of SUBLIST-DESIGN.md (ruling 95d): the class of each COMMAND, BOTH or OWNER (section 4.1) ------------------------------
// What the other card would have to run if a command list could be split (mechanism P, stage 1; no driver change in stage 0: the classes
// are only computed, counted, timed in DRY (WDB_PAIR_DIAG_SEGTIME) and checked by the pair mock):
//   BOTH   it writes something the other card's later frames may read and cannot get otherwise: a buffer the GPU keeps (a draw / dispatch /
//          trace whose pipeline may write a buffer, transform feedback, a copy / fill / update / image-to-buffer copy into a buffer that is
//          not host-visible, a buffer marker into such a buffer), every acceleration-structure build, update and copy (the driver will
//          force these anyway), and whatever cannot be decided (a pipeline the layer did not see created, a secondary command buffer, work
//          under the application's conditional rendering)
//   OWNER  it writes only this frame's images (unless WDB_PAIR_IMG_BOTH, which runs a list holding kPcImgW on both cards) (draws / dispatches / traces with an image-only pipeline, clears, copies, blits and
//          resolves into images: the twin and owner-only placement already assume them per frame), or host-visible results that must
//          have ONE writer (timestamps, query begin / end / reset, query-result copies, readbacks, property writes, markers into
//          host-visible memory)
// Barriers and render-pass / state commands carry no class (they run wherever the next command runs). Events are not classed: a list
// with events is placed whole as before (kPcEvent).
enum class CCls : uint8_t { None = 0, Owner = 1, Both = 2 };
inline const char* to_string(CCls c) { return c == CCls::Owner ? "owner" : c == CCls::Both ? "both" : "none"; }
inline CCls invert(CCls c) { return c == CCls::Owner ? CCls::Both : c == CCls::Both ? CCls::Owner : c; }
// The command kinds (also the numbers the layer passes to the pair mock's test entry point, pair_test_frame.h).
enum class CKind : uint8_t {
    None = 0,
    Draw = 1,         // any draw (the bound graphics pipeline)
    Dispatch = 2,     // any dispatch (the bound compute pipeline)
    Trace = 3,        // vkCmdTraceRays* (the bound ray-tracing pipeline)
    XferBuf = 4,      // copy / fill / update into a buffer
    XferImg = 5,      // copy / blit / resolve / clear / buffer-to-image copy into an image
    I2B = 6,          // image-to-buffer copy
    QueryCopy = 7,    // vkCmdCopyQueryPoolResults
    Ts = 8,           // vkCmdWriteTimestamp*
    Query = 9,        // query begin / end / reset
    Marker = 10,      // vkCmdWriteBufferMarker*AMD
    AccelBuild = 11,  // acceleration-structure build / update (direct or indirect)
    AccelCopy = 12,   // acceleration-structure copy (to a structure, to memory, from memory)
    AccelProps = 13,  // vkCmdWriteAccelerationStructuresPropertiesKHR
    ClearAtt = 14,    // vkCmdClearAttachments
    ExecSec = 15,     // vkCmdExecuteCommands
    kCount
};
inline const char* to_string(CKind k) {
    static const char* const n[] = {"none", "draw", "dispatch", "trace", "xfer_buf", "xfer_img", "i2b", "query_copy", "ts", "query", "marker",
                                    "accel_build", "accel_copy", "accel_props", "clear_att", "exec_sec"};
    return static_cast<size_t>(k) < sizeof(n) / sizeof(n[0]) ? n[static_cast<size_t>(k)] : "?";
}
struct CmdIn {
    CKind kind = CKind::None;
    bool pipe_known = false;   // Draw / Dispatch / Trace: a pipeline the layer saw created is bound at that bind point
    bool pipe_writes = false;  // ... and its reflection says it may write a buffer (ray-tracing pipelines reflected since stage 0)
    bool dst_hv = false;       // XferBuf / XferImg / I2B / Marker: the destination is host-visible, unknown or unbound (a side effect)
    bool xfb = false;          // Draw: transform feedback was begun in this command buffer
    bool cond = false;         // Draw / Dispatch / Trace: inside the application's conditional rendering (one predicate per stream: forced BOTH)
};
struct CmdOut {
    CCls cls = CCls::None;
    bool work = false;    // GPU work that starts a span (a class change at it is a cut); the rest are points (timestamps, queries ...)
    bool side = false;    // a host-visible result with one writer (OWNER)
    bool bufw = false;    // writes a buffer the GPU keeps (BOTH)
    bool accel = false;   // a structure build / update / copy (BOTH)
    bool forced = false;  // BOTH only because of conditional rendering (counted: the driver would force it too)
    bool undecided = false;  // BOTH because the layer cannot decide (unknown pipeline, a secondary)
    uint8_t span = 0;     // the SEGTIME span key (seg_key): 0 for a point
};
// SEGTIME span keys: class 1 owner / 2 both, plus 0 plain, 4 structure work, 8 trace (key = class | sub).
inline constexpr uint8_t kSpanAccel = 4, kSpanTrace = 8;
inline uint8_t seg_key(CCls c, CKind k) {
    return static_cast<uint8_t>(static_cast<uint8_t>(c) | (k == CKind::AccelBuild || k == CKind::AccelCopy ? kSpanAccel : 0) |
                                (k == CKind::Trace ? kSpanTrace : 0));
}
inline CmdOut cmd_class(const CmdIn& in) {
    CmdOut o;
    switch (in.kind) {
        case CKind::Draw:
        case CKind::Dispatch:
        case CKind::Trace: {
            o.work = true;
            const bool writes = !in.pipe_known || in.pipe_writes || (in.kind == CKind::Draw && in.xfb);
            o.undecided = !in.pipe_known;
            o.bufw = writes;
            o.cls = writes ? CCls::Both : CCls::Owner;
            if (!writes && in.cond) {
                o.cls = CCls::Both;
                o.forced = true;
            }
            break;
        }
        case CKind::XferBuf:
        case CKind::I2B:
            o.work = true;
            o.side = in.dst_hv;
            o.bufw = !in.dst_hv;
            o.cls = in.dst_hv ? CCls::Owner : CCls::Both;
            break;
        case CKind::XferImg:
        case CKind::ClearAtt:
            o.work = true;
            o.side = in.dst_hv;
            o.cls = CCls::Owner;
            break;
        case CKind::Marker:
            o.side = in.dst_hv;
            o.bufw = !in.dst_hv;
            o.cls = in.dst_hv ? CCls::Owner : CCls::Both;
            break;
        case CKind::QueryCopy:
        case CKind::Ts:
        case CKind::Query:
        case CKind::AccelProps:
            o.side = true;
            o.cls = CCls::Owner;
            break;
        case CKind::AccelBuild:
        case CKind::AccelCopy:
            o.work = true;
            o.accel = true;
            o.cls = CCls::Both;
            break;
        case CKind::ExecSec:
            o.work = true;
            o.undecided = true;
            o.cls = CCls::Both;
            break;
        default: break;
    }
    o.span = o.work ? seg_key(o.cls, in.kind) : 0;
    return o;
}

// Ruling 60's reflection (pair_obj.cpp, the pair mock): may this module write a buffer? A writable storage buffer or storage texel buffer, a
// store through a buffer device address, or (stage 0: ray-tracing stages) a store into the shader record (ShaderRecordBufferKHR, the shader
// binding table: GLSL forbids it, SPIR-V may not). A module that cannot be reflected counts as writing (the safe direction).
inline bool module_may_write_buffer(const uint32_t* w, size_t bytes) {
    const size_t n = bytes / 4;
    std::vector<mirror::spirv::StorageBinding> sb;
    if (!mirror::spirv::reflect_storage(w, n, &sb)) return true;
    for (const mirror::spirv::StorageBinding& b : sb)
        if (b.writable && (!b.image || b.texel)) return true;
    return mirror::spirv::stores_physical(w, n) || mirror::spirv::stores_class(w, n, mirror::spirv::kScShaderRecordBufferKHR);
}

// The class model of one command buffer while it is recorded (PCb::seg): the current span, the class changes, the counts. step() is
// called for every classed command and returns the span key the command ENDS (non-zero: SEGTIME writes a timestamp before it).
struct SegState {
    uint8_t cur = 0;            // the span key in force (0: no work yet in this command buffer)
    CCls last_work = CCls::None;
    CCls last_any = CCls::None;
    uint32_t changes = 0;       // class changes between consecutive work commands (the cuts mechanism S would make)
    uint32_t changes_any = 0;   // class changes between consecutive classed commands, points included
    uint32_t key_changes = 0;   // span-key changes (class, structure work, trace): the stamps SEGTIME writes
    uint32_t in_render_changes = 0, in_query_changes = 0, in_cond_changes = 0;
    uint32_t runs[3] = {0, 0, 0};  // runs of work commands per class
    uint32_t n[static_cast<size_t>(CKind::kCount)][3] = {};  // commands per kind and class
    uint32_t forced = 0, undecided = 0, side_both = 0, bufw_owner = 0;  // (side_both / bufw_owner only under the negative control)
    void reset() { *this = SegState{}; }
    uint8_t step(const CmdOut& o, CKind kind, bool in_render, bool in_query, bool in_cond) {
        const size_t c = static_cast<size_t>(o.cls);
        ++n[static_cast<size_t>(kind)][c];
        if (o.forced) ++forced;
        if (o.undecided) ++undecided;
        if (o.side && o.cls == CCls::Both) ++side_both;
        if ((o.bufw || o.accel) && o.cls == CCls::Owner) ++bufw_owner;
        if (last_any != CCls::None && o.cls != last_any) ++changes_any;
        last_any = o.cls;
        if (!o.work) return 0;
        if (o.cls != last_work) {
            if (last_work != CCls::None) {
                ++changes;
                if (in_render) ++in_render_changes;
                if (in_query) ++in_query_changes;
                if (in_cond) ++in_cond_changes;
            }
            ++runs[c];
            last_work = o.cls;
        }
        if (cur == 0) {
            cur = o.span;
            return 0;
        }
        if (o.span == cur) return 0;
        const uint8_t ended = cur;
        cur = o.span;
        ++key_changes;
        return ended;
    }
};

// ---- round 10: sub-list stage 1 (SUBLIST-DESIGN.md 4 and 8 "Stage 1"; driver VK_WDB_pair spec 6, INTERFACE.md 2.9; WDB_PAIR_SPLIT=1) ----
// ONE command stream that both cards execute; the card that is not the batch's owner skips the OWNER-class work (the driver's PM4
// predication / COND_EXEC). What the layer hands the driver, all of it from the class model of stage 0 (cmd_class above):
//   - each pipeline's class ONCE, right after its creation (vkSetPipelinePairClassWDB): OWNER when neither the placement's bit
//     (kPipeWrites: every ray-tracing pipeline unless WDB_PAIR_RT_REFLECT=1) nor the model's (kPipeClassW) says it may write a buffer;
//     draws, dispatches and traces need no layer call (no draw intercept is installed for this);
//   - the class of the next NON-pipeline command where it changes (vkCmdSetPairClassWDB, one compare in an intercept that exists):
//     split_npc below;
//   - VkPairOwnerInfoWDB { the frame's owner } on a driver batch for both cards whose command buffers are all split (split_decide).
// What it reads back: vkGetCommandBufferPairInfoWDB after vkEndCommandBuffer (split or not, why, the work counts).
enum class SplitState : uint8_t { Off, On, Dry, OldSpec, NoEntry, Unsupported, NotPaired };
inline const char* to_string(SplitState s) {
    switch (s) {
        case SplitState::On: return "on";
        case SplitState::Dry: return "on_dry";
        case SplitState::OldSpec: return "old_spec";
        case SplitState::NoEntry: return "no_entry";
        case SplitState::Unsupported: return "unsupported";
        case SplitState::NotPaired: return "not_paired";
        default: return "off";
    }
}
struct SplitEntry {
    bool knob = false;         // WDB_PAIR_SPLIT=1
    bool paired = false;       // pair mode runs on this device
    uint32_t spec = 0;         // the driver's VK_WDB_pair spec version
    bool entries = false;      // the three spec-6 entry points were found
    bool supported = false;    // VkPairSplitPropertiesWDB::splitSupported && graphicsQueue
    bool dry = false;          // WDB_PAIR_DRY: classes handed (the driver predicates with 1 on card A: its cost is measured), no owner sent
};
// Whether the layer hands classes (On / Dry) and why not.
inline SplitState split_state(const SplitEntry& e) {
    if (!e.knob) return SplitState::Off;
    if (!e.paired) return SplitState::NotPaired;
    if (e.spec < 6) return SplitState::OldSpec;
    if (!e.entries) return SplitState::NoEntry;
    if (!e.supported) return SplitState::Unsupported;
    return e.dry ? SplitState::Dry : SplitState::On;
}
inline bool split_active(SplitState s) { return s == SplitState::On || s == SplitState::Dry; }

// A pipeline's class. `may_write`: the placement's or the model's reflection says it may write a buffer (pair_state.h kPipeWrites |
// kPipeClassW). `wrong`: the negative control WDB_TEST_PAIR_SPLIT_WRONGCLASS=1 (every class handed over inverted; the pair mock must
// fail seg_bufw_owner).
// SN2-FASTER-AFR.md C4: under WDB_PAIR_IMG_BOTH=all (`img_both`) an image-writing pipeline runs on both cards (the image state is carried), so a
// pipeline with no buffer write is BOTH unless it is demoted (`img_own`: kPipeImgOwn); a demoted one that may write a buffer stays BOTH.
// WDB_PAIR_PIPE_OWNER's named pipelines are handed OWNER afterwards (po_class), whatever they write.
// WDB_PAIR_IMG_PROMOTE (`promote`; img_own then means "promoted"): the reverse: only a buffer writer or a promoted pipeline is BOTH.
inline uint32_t split_pipe_class(bool may_write, bool wrong, bool img_both = false, bool img_own = false, bool promote = false) {
    const bool owner = promote ? (!may_write && !img_own) : img_both ? (img_own && !may_write) : !may_write;
    return (owner != wrong) ? VK_PAIR_CLASS_OWNER_WDB : VK_PAIR_CLASS_BOTH_WDB;
}
// The class of a NON-pipeline command (CCls::None: a pipeline command, or one the driver classes by itself: no call). The stage-0 model
// with two changes for stage 1:
//   - twin-class transfers are BOTH (`twin`: the command would go into the transfer twin: outside a render scope, into device-local
//     memory or a device-local image that is not a swapchain image). The twin replays exactly these on the other card when a list runs
//     on its owner; a split list has no twin, so the other card must run them in the list itself, or an upload recorded in one card's
//     frame never reaches the other card (the model's "image writes are OWNER" holds for render work, not for uploads);
//   - every structure command (build, update, copy, property write) is BOTH, as the driver forces anyway (INTERFACE.md 2.9 floor).
// Round 11 (REVIEW11 R11-F2): `unknown`: the destination is a buffer the layer does not know or sees unbound (or the info structure is
// missing): the command is BOTH (a skipped buffer write on the other card is the unsafe side); only a KNOWN host-visible destination (a
// readback) is OWNER.
// Round 13 (M9-SPLIT.md 13, WDB_PAIR_QP_TS=1): `ts_both`: a timestamp write, or the reset / result copy of a TIMESTAMP query pool, is
// BOTH (both cards write the slot, exactly as a list run whole on both cards does today: same commands, same order, on each card); every
// other query command stays OWNER (an occlusion query around OWNER draws would count nothing on the other card).
// C4: `img_both` (WDB_PAIR_IMG_BOTH=all): vkCmdClearAttachments writes the other card's attachments as a draw does, so it is BOTH.
inline CCls split_npc(CKind k, bool dst_hv, bool twin, bool unknown = false, bool ts_both = false, bool img_both = false) {
    switch (k) {
        case CKind::XferBuf:
        case CKind::I2B:
        case CKind::Marker: return (dst_hv && !unknown) ? CCls::Owner : CCls::Both;
        case CKind::XferImg: return unknown ? CCls::Both : dst_hv ? CCls::Owner : twin ? CCls::Both : CCls::Owner;
        case CKind::ClearAtt: return img_both ? CCls::Both : CCls::Owner;
        case CKind::QueryCopy:
        case CKind::Ts:
        case CKind::Query: return ts_both ? CCls::Both : CCls::Owner;
        case CKind::AccelBuild:
        case CKind::AccelCopy:
        case CKind::AccelProps: return CCls::Both;
        default: return CCls::None;
    }
}
// Whether a driver batch may carry VkPairOwnerInfoWDB (split_owner): an application batch tagged both cards, never under DRY (a one-card batch runs
// everything), except ghost mode (DRY=3 with WDB_PAIR_SPLIT, which needs RADV_PAIR_TEST_SPLIT_ONECARD=1): its both-card batches (`planned_both`:
// the plan's card, before ghost_route tags them A) keep the owner, so ghost predicates on card A as a real run does on the non-owner card.
inline bool split_owner_ok(bool split_on, bool dry, bool ghost, bool app, bool planned_both, uint8_t tag) {
    if (!split_on || !app) return false;
    if (!dry) return tag == kCardBoth;
    return ghost && planned_both && tag == kCardA;
}
inline uint32_t split_wire(CCls c, bool wrong) {
    const bool owner = c == CCls::Owner;
    return (owner != wrong) ? VK_PAIR_CLASS_OWNER_WDB : VK_PAIR_CLASS_BOTH_WDB;
}

// Which command buffers run split (both cards, the owner named): a Frame placement on both cards that the layer can vouch for and the
// driver reported split. Anything else runs as before (a Both placement whole on both cards, no owner on its batch).
enum class SplitWhy : uint8_t {
    Split = 0,
    NotBoth,     // placed on one card (owner, twin, conflict on its owner, solo) or pair mode stops at it: nothing to split
    Loading,     // before the first present: everything on both cards (ruling 81b)
    Unknown,     // no state, or an unknown secondary
    ExecBoth,    // WDB_AFR_EXEC=both: the oracle runs everything everywhere
    Unanchored,  // its frame (so its owner) is a guess (Q4): whole on both
    Event,       // events (never on both cards in a frame anyway)
    GpuWait,     // a GPU-side wait (vkCmdWaitEvents*, a query-result copy with WAIT): INTERFACE.md 2.9 rule (1) is not checked per pool
    Accel,       // structure work or traces: stage 2 (SUBLIST-DESIGN.md 8) unless WDB_PAIR_SPLIT_RT=1 (tests)
    NoInfo,      // the driver's answer could not be read (vkGetCommandBufferPairInfoWDB failed, or not recorded under split)
    Driver,      // the driver did not split it (VkPairCommandBufferInfoWDB::notSplitReason)
    QueryPool,   // round 11 (R11-F1): it touches a query pool that a list run whole on both cards touches (or may: qp_blocks_split)
    kCount
};
inline const char* to_string(SplitWhy w) {
    static const char* const n[] = {"split", "not_both", "loading", "unknown", "exec_both", "unanchored", "event", "gpuwait", "accel", "noinfo", "driver",
                                    "qpool"};
    return static_cast<size_t>(w) < sizeof(n) / sizeof(n[0]) ? n[static_cast<size_t>(w)] : "?";
}
struct SplitIn {
    Phase phase = Phase::Frame;
    Run run = Run::Owner;
    OffWhy off = OffWhy::None;
    bool known = true;
    uint32_t flags = 0;
    bool exec_both = false, unanchored = false;
    bool trace = false;      // traces recorded in it (PCb::ntrace)
    bool rt_lists = false;   // WDB_PAIR_SPLIT_RT=1: structure / trace lists may be split (test only: the ray-tracing gate has not read it)
    bool info = false;       // the driver's answer was read after its last vkEndCommandBuffer
    bool drv_split = false;  // ... and it said split
    bool qp_block = false;   // round 11 (R11-F1): one of its query pools blocks a split (qp_blocks_split)
    bool swap_w = false;     // C4 (WDB_PAIR_IMG_BOTH): the recording wrote a swapchain image: never split (it keeps today's placement, whole)
};
inline SplitWhy split_decide(const SplitIn& in) {
    if (in.phase == Phase::Loading) return SplitWhy::Loading;
    if (in.run != Run::Both || in.off != OffWhy::None) return SplitWhy::NotBoth;
    if (!in.known || (in.flags & kPcUnknown) || in.swap_w) return SplitWhy::Unknown;
    if (in.exec_both) return SplitWhy::ExecBoth;
    if (in.unanchored) return SplitWhy::Unanchored;
    if (in.flags & kPcEvent) return SplitWhy::Event;
    if (in.flags & kPcGpuWait) return SplitWhy::GpuWait;
    if (((in.flags & kPcAccel) || in.trace) && !in.rt_lists) return SplitWhy::Accel;
    if (!in.info) return SplitWhy::NoInfo;
    if (!in.drv_split) return SplitWhy::Driver;
    if (in.qp_block) return SplitWhy::QueryPool;
    return SplitWhy::Split;
}

// ---- round 11 (REVIEW11 R11-F1): INTERFACE.md 2.9 rule (1) ENFORCED per query pool (WDB_PAIR_SPLIT=1 only) ------------------------------
// Query pools are system memory both cards see. In a split list every query command is OWNER (only the owner writes the slots); in a list
// run WHOLE on both cards every query command runs on both. Mixed on one pool, a lagging card's reset can land after the owner's write
// (availability lost for good) and a WAIT copy then spins (an unbounded shader loop for occlusion on GFX12, WAIT_REG_MEM for timestamps):
// a ring timeout, possibly on card A. The rule, per pool (Tables::qpools value bits, beside kQpKnown / kQpTs):
//   kQpWhole  a list that runs (or may run) whole on both cards touches it: set at that list's vkEndCommandBuffer when its contents alone
//             keep it whole if it is placed on both cards (events, a GPU-side wait, an unknown secondary, structure work or traces
//             without WDB_PAIR_SPLIT_RT, the driver's "not split" or no answer; every secondary), and at the submit of every list that runs
//             whole on both cards in a frame (round 12b, L11-1: whatever the reason; only the young pools of a list held back solely
//             by the age test are not marked: qp_whole_touch below). Sticky until the pool is destroyed (a re-created handle starts clean).
//   kQpSplit  a split list touched it (its OWNER-class query commands ran on the owner only; counted as planned under DRY).
//   seen      the frame (the device's present count + 1, 24 bits, clamped) in which a recording that touches it first ENDED.
// A list touching a pool is split only if the pool has no kQpWhole and was first seen at least two frames earlier (a list recorded in
// the same frames as the first split one has ended, so its kQpWhole is already set: the steady-state pattern of a game is caught before
// any split). A list that runs whole on both cards in a frame and touches a kQpSplit pool is the one case left (a whole list that first
// appears later): it runs on card A alone and pair mode stops (OffWhy::QueryMix), counted qp_stop; under DRY only counted (qp_mix).
// Loading (before the first present) does not set kQpWhole: every list runs whole there and no list has been split yet (REVIEW11 names
// lists in frames). Round 11's residual (a list run whole in Loading or in its pool's first two frames, still running on the non-owner
// card when the owner of a split list two or more frames later writes the same slots) is closed in round 12b by ordering (below).
inline constexpr uint32_t kQpWhole = 4, kQpSplit = 8;
inline constexpr uint32_t kQpSeenShift = 8, kQpSeenMax = (1u << 24) - 1u, kQpSeenMask = kQpSeenMax << kQpSeenShift;
inline uint32_t qp_seen_field(uint64_t frame) {
    const uint64_t f = frame + 1;
    return static_cast<uint32_t>(f > kQpSeenMax ? kQpSeenMax : f) << kQpSeenShift;
}
// Whether a pool's state forbids splitting a list that touches it now (`frame`: the device's present count).
inline bool qp_blocks_split(uint32_t v, uint64_t frame) {
    if (v & kQpWhole) return true;
    const uint32_t s = (v & kQpSeenMask) >> kQpSeenShift;  // first seen in frame s - 1
    if (!s) return true;                                    // never seen at a vkEndCommandBuffer (or unknown): young
    return frame + 1 < static_cast<uint64_t>(s) + 2;        // fewer than two frames since
}
// ---- round 12b (REVIEW-L11 L11-1, L11-2, L11-3): every whole touch either marks the pool or is ordered before its first split use --------
// L11-1: round 11 let a whole both-card list kept whole by SplitWhy::QueryPool skip marking ANY of its pools, which also covered a list
// held back because ANOTHER of its pools carries kQpWhole: its other, old pools stayed unmarked and a split list could use them in the same
// frame. Now a whole both-card list in a frame marks every pool it touches (kQpWhole), with one exception: a list held back SOLELY by
// youth (no pool of it carries kQpWhole or cannot be ordered) leaves its YOUNG pools unmarked (marking them would stop every split: the
// age rule's own whole frames) and records a PENDING whole touch on each instead; its old pools are marked.
// L11-2: a pending whole touch (such a young-pool touch, and every touch of a list run on both cards in Loading) is the stated residual
// of round 11: its reset could still be running on the non-owner card when a later split list's owner writes the same slots. Now each
// call that makes one signals the queue's own completion timeline (a layer timeline semaphore per queue, MERGED scope on an empty batch
// after the call's work: reached when the queue's work so far is done on BOTH cards) and the pool keeps (semaphore, value). A list
// that uses the pool split is preceded on its queue by an empty batch WAITING for every such value not yet reached (an empty batch's
// waits hold every later batch of the queue on both cards: INTERFACE.md 2.2), so the owner's writes come after the non-owner's resets
// on the GPU, not by timing. A reached value is dropped (vkGetSemaphoreCounterValue). Without a semaphore (the application did not
// enable timeline semaphores, or creation failed) the pending touch cannot be ordered: the pool never runs split (counted qp_nosem).
// Under DRY nothing is signalled or waited (card B executes nothing): the waits are counted as planned (qp_wait) and the record dropped.
// L11-3: the pool part of the decision (check, split or mark, pending) runs under one device mutex for lists that touch a query pool,
// so a split list and a whole list submitted at the same time on two queues are decided in one order.
inline bool qp_young(uint32_t v, uint64_t frame) { return !(v & kQpWhole) && qp_blocks_split(v, frame); }
enum class QpTouch : uint8_t { Mark, Pend };
// What a list run WHOLE on both cards in a frame does to one of its pools. `w`: why it is whole; `held`: one of its pools carries kQpWhole
// (or a pending touch that cannot be ordered), i.e. it is not held back solely by youth.
inline QpTouch qp_whole_touch(SplitWhy w, bool held, uint32_t v, uint64_t frame) {
    if (w != SplitWhy::QueryPool || held) return QpTouch::Mark;
    return qp_young(v, frame) ? QpTouch::Pend : QpTouch::Mark;
}
// A pool's pending whole touches: per completion timeline (handle key; 0: none could be given) the largest value. Round 13 (REVIEW-L12
// L12-2): the queue that reserved it (its index; kQpNoQueue: unknown) and that queue's "sent" watermark (the largest completion value
// whose driver call has returned: PQueue::qdone_sent; null: none): a split call must not wait on a value whose signalling call has not
// reached the driver yet (the driver would wait on the processor for a point not yet submitted). Entries are kept per (timeline, queue).
inline constexpr uint32_t kQpNoQueue = 0xffffffffu;
struct QpPendEntry {
    uint64_t sem = 0, val = 0;
    uint32_t q = kQpNoQueue;
    const std::atomic<uint64_t>* sent = nullptr;
};
using QpPend = std::vector<QpPendEntry>;
inline void qp_pend_add(QpPend& p, uint64_t sem, uint64_t val, uint32_t q = kQpNoQueue, const std::atomic<uint64_t>* sent = nullptr) {
    for (QpPendEntry& e : p)
        if (e.sem == sem && e.q == q) {
            if (val > e.val) e.val = val;
            if (sent) e.sent = sent;
            return;
        }
    p.push_back({sem, val, q, sent});
}
// L12-2: a pending touch with a completion value its queue has not sent yet (the reserving call is still being prepared or sent on
// another thread): a split use now would put a wait-before-signal on the driver. The list stays whole this once (counted qp_unsent).
inline bool qp_pend_unsent(const QpPend& p) {
    for (const QpPendEntry& e : p)
        if (e.sem && e.sent && e.val > e.sent->load(std::memory_order_acquire)) return true;
    return false;
}
// The planned waits of a split use on another queue's completion timeline (counted qp_xq; DRY too, where nothing is reserved).
inline uint32_t qp_pend_xq(const QpPend& p, uint32_t q) {
    uint32_t n = 0;
    for (const QpPendEntry& e : p)
        if (e.q != kQpNoQueue && e.q != q) ++n;
    return n;
}
// The distinct timelines of a pool's pending touches (DRY's qp_wait counts these, as round 12b did: entries are per queue since round 13).
inline uint32_t qp_pend_sems(const QpPend& p) {
    uint32_t n = 0;
    for (size_t i = 0; i < p.size(); ++i) {
        bool dup = false;
        for (size_t j = 0; j < i; ++j)
            if (p[j].sem == p[i].sem) dup = true;
        if (!dup) ++n;
    }
    return n;
}
// A pending touch no semaphore orders (sem 0) blocks a split while card B may execute.
inline bool qp_pend_unordered(const QpPend& p) {
    for (const QpPendEntry& e : p)
        if (!e.sem) return true;
    return false;
}

// ---- round 13 (M9-SPLIT.md 13): timestamp-only pools BOTH-class in split lists (WDB_PAIR_QP_TS=1, off by default) ---------------------
// A timestamp write in a list run whole on both cards is made by both cards into the same slot of the shared pool: the two-card mode has
// done that for every such list since round 1 (ruling 75 PMR-1: "timestamps written by both cards, last writer wins"). With the knob, in
// a SPLIT list every command on a TIMESTAMP pool (vkCmdWriteTimestamp*, vkCmdResetQueryPool, vkCmdCopyQueryPoolResults of it) is BOTH:
// each card runs exactly the pool commands it runs in the whole list, in the same order, so the pool sees no owner-only write and such a
// pool no longer holds a list back (it is left out of the pool rule: no mark, no split use, no pending touch, no age test). A pool's
// type is fixed at creation (Vulkan allows a timestamp write only into a TIMESTAMP pool), so "timestamp-only" is kQpTs; every other pool
// (occlusion, statistics, structure properties, a pool not created through the layer) stays under the round-12 rule.
// The test knob WDB_TEST_PAIR_QP_TS (negative controls of the pair mock): `any` leaves EVERY pool out of the rule (an occlusion pool too),
// `half` hands BOTH to the timestamp write only (its reset and copy stay OWNER: two classes on one pool), `occ` hands BOTH to every query
// command and leaves every pool out (an occlusion query BOTH around OWNER draws).
enum class QpTsTest : uint8_t { None, Any, Half, Occ };
inline const char* to_string(QpTsTest t) {
    switch (t) {
        case QpTsTest::Any: return "any";
        case QpTsTest::Half: return "half";
        case QpTsTest::Occ: return "occ";
        default: return "-";
    }
}
inline QpTsTest parse_qp_ts_test(std::string_view s) {
    if (s == "any") return QpTsTest::Any;
    if (s == "half") return QpTsTest::Half;
    if (s == "occ") return QpTsTest::Occ;
    return QpTsTest::None;
}
// Whether a pool (its Tables::qpools value) is left out of the pool rule.
inline bool qp_exempt(uint32_t v, bool ts_knob, QpTsTest test) {
    if (!ts_knob) return false;
    if (test == QpTsTest::Any || test == QpTsTest::Occ) return v != 0;
    return (v & 2u) != 0;  // kQpTs (pair_state.h): created with VK_QUERY_TYPE_TIMESTAMP
}
// Whether a query command on a pool (its Tables::qpools value) is handed BOTH in a split list. `ts_cmd`: a timestamp write (the others:
// reset, begin / end, result copy). A pool the layer did not see created (value 0) keeps OWNER (and, young for good, never splits).
inline bool qp_cmd_both(uint32_t v, bool ts_knob, QpTsTest test, bool ts_cmd) {
    if (!ts_knob) return false;
    if (test == QpTsTest::Occ) return true;
    if (!(v & 2u)) return false;
    return test != QpTsTest::Half || ts_cmd;
}

// A recording's contents alone keep it whole when it is placed on both cards (its pools get kQpWhole at vkEndCommandBuffer).
inline bool qp_may_run_whole(uint32_t flags, bool trace, bool rt_lists, bool secondary, bool info, bool drv_split) {
    if (secondary) return true;  // a primary that executes secondaries is never split (the driver's reason 3)
    if (flags & (kPcEvent | kPcGpuWait | kPcUnknown)) return true;
    if (((flags & kPcAccel) || trace) && !rt_lists) return true;
    return !info || !drv_split;
}


// ---- round 12 (M11-EXTENSIONS.md; ruling 109c(a), ONECARD-COST.md): what pair mode shows beyond the two-device mode's allow-list ---------
// Pair mode started from the two-device mode's allow-list (codegen/mirror_allow.txt + ext_policy.txt HIDE): there the layer had to mirror
// every object to a second VkDevice, so anything it did not understand was hidden. Under the pair driver there is ONE device and the layer
// only decides which card runs what, so an extension is a problem only if it adds a way to write a buffer, to wait or signal, to present,
// a command the class model does not class, memory the twins would have to replay, or something the driver's pair mode does not support.
// The audit of the 38 extensions Cyberpunk 2077 enables on the stock driver but not through the layer is M11-EXTENSIONS.md.
//
// Shown by DEFAULT in pair mode (each adds shader capabilities, features or a host-side query only: nothing the layer classes, no new
// command, no memory, no wait or signal; the driver offers them in pair mode):
inline constexpr const char* kShowDefault[] = {
    "VK_AMD_shader_explicit_vertex_parameter",  // SPIR-V: explicit vertex parameters in fragment shaders
    "VK_EXT_shader_float8",                     // SPIR-V: 8-bit float types (cooperative-matrix component types)
    "VK_NV_compute_shader_derivatives",         // SPIR-V: the NV name of VK_KHR_compute_shader_derivatives (already shown)
    "VK_NV_cooperative_matrix2",                // SPIR-V: tensor addressing; its one store (OpCooperativeMatrixStoreTensorNV) is reflected
    "VK_VALVE_shader_mixed_float_dot_product",  // SPIR-V: mixed-precision dot products
    "VK_EXT_hdr_metadata",                      // vkSetHdrMetadataEXT: swapchain metadata for the compositor, no GPU work
    "VK_KHR_maintenance11",                     // features / properties and creation flags only (no command)
};
inline bool show_default(const char* name) {
    if (!name) return false;
    for (const char* e : kShowDefault)
        if (!std::strcmp(e, name)) return true;
    return false;
}
// Shown only behind ONE knob, WDB_PAIR_SHOW=<token>[,<token>...] (or "all"), and in this round only while card B executes nothing (the dry
// modes: WDB_PAIR_DRY=1|2); refused (one PAIR_KNOB line, PAIR_INIT show_refused=) when card B may execute, except under the test-only
// WDB_TEST_PAIR_SHOW_TWOCARD=1 (the pair mock's two-card checks), which never lifts it for the tokens marked dry_always.
inline constexpr uint32_t kShowDescBuf = 1u << 0, kShowPresentId = 1u << 1, kShowPresentWait = 1u << 2, kShowSwapMaint1 = 1u << 3,
                          kShowPresentTiming = 1u << 4, kShowCalibrated = 1u << 5, kShowMaint9 = 1u << 6, kShowMaint10 = 1u << 7,
                          kShowModuleId = 1u << 8, kShowAddrCmds = 1u << 9;
struct ShowDef {
    const char* token;
    uint32_t bit;
    const char* exts[2];
    uint32_t implies;   // tokens shown with it (the extension's dependencies)
    bool dry_always;    // never shown while card B may execute, test override included (the layer does not class its commands)
};
inline constexpr ShowDef kShowDefs[] = {
    {"descriptor_buffer", kShowDescBuf, {"VK_EXT_descriptor_buffer", nullptr}, 0, false},
    {"present_id", kShowPresentId, {"VK_KHR_present_id", "VK_KHR_present_id2"}, 0, false},
    {"present_wait", kShowPresentWait, {"VK_KHR_present_wait", "VK_KHR_present_wait2"}, kShowPresentId, false},
    {"swapchain_maintenance1", kShowSwapMaint1, {"VK_EXT_swapchain_maintenance1", "VK_KHR_swapchain_maintenance1"}, 0, false},
    {"present_timing", kShowPresentTiming, {"VK_EXT_present_timing", nullptr}, kShowPresentId | kShowCalibrated, false},
    {"calibrated_timestamps", kShowCalibrated, {"VK_KHR_calibrated_timestamps", "VK_EXT_calibrated_timestamps"}, 0, false},
    {"maintenance9", kShowMaint9, {"VK_KHR_maintenance9", nullptr}, 0, false},
    {"maintenance10", kShowMaint10, {"VK_KHR_maintenance10", nullptr}, 0, false},
    {"shader_module_identifier", kShowModuleId, {"VK_EXT_shader_module_identifier", nullptr}, 0, false},
    {"device_address_commands", kShowAddrCmds, {"VK_KHR_device_address_commands", nullptr}, 0, true},
};
inline constexpr uint32_t kShowAll = (1u << (sizeof(kShowDefs) / sizeof(kShowDefs[0]))) - 1u;
// The knob's bit for an extension name (0: not a knob extension).
inline uint32_t show_bit_of(const char* name) {
    if (!name) return 0;
    for (const ShowDef& d : kShowDefs)
        for (const char* e : d.exts)
            if (e && !std::strcmp(e, name)) return d.bit;
    return 0;
}
// "descriptor_buffer,present_wait" (in table order); "-" for none.
inline std::string show_tokens(uint32_t mask) {
    std::string s;
    for (const ShowDef& d : kShowDefs)
        if (mask & d.bit) {
            if (!s.empty()) s += ',';
            s += d.token;
        }
    return s.empty() ? std::string("-") : s;
}
struct ShowParse {
    uint32_t mask = 0;     // the tokens asked for, their implied tokens added
    std::string unknown;   // tokens not understood (comma-separated; one PAIR_KNOB line)
};
// WDB_PAIR_SHOW: tokens separated by ',' or ' ' (case-insensitive; "all" = every token; "0", "none", "off" or empty = none).
inline ShowParse parse_show(std::string_view s) {
    ShowParse p;
    size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && (s[i] == ',' || s[i] == ' ' || s[i] == '\t')) ++i;
        size_t j = i;
        while (j < s.size() && s[j] != ',' && s[j] != ' ' && s[j] != '\t') ++j;
        if (j > i) {
            std::string t;
            for (size_t k = i; k < j; ++k) t += static_cast<char>(s[k] >= 'A' && s[k] <= 'Z' ? s[k] - 'A' + 'a' : s[k]);
            bool ok = t == "0" || t == "none" || t == "off";
            if (t == "all") {
                p.mask |= kShowAll;
                ok = true;
            }
            for (const ShowDef& d : kShowDefs)
                if (t == d.token) {
                    p.mask |= d.bit;
                    ok = true;
                }
            if (!ok) {
                if (!p.unknown.empty()) p.unknown += ',';
                p.unknown += t;
            }
        }
        i = j;
    }
    for (const ShowDef& d : kShowDefs)
        if (p.mask & d.bit) p.mask |= d.implies;
    return p;
}
struct ShowDecision {
    uint32_t shown = 0;    // the tokens whose extensions pair mode lists (and whose features it leaves)
    uint32_t refused = 0;  // asked for and refused (card B may execute)
};
// `card_b_may_execute`: pair mode with WDB_PAIR_DRY unset (decided at vkCreateInstance, before any extension is listed). A refused token
// takes the tokens that imply it along (present_id refused refuses present_wait and present_timing).
inline ShowDecision show_decide(uint32_t asked, bool card_b_may_execute, bool test_twocard) {
    ShowDecision d;
    if (!card_b_may_execute) {
        d.shown = asked;
        return d;
    }
    for (const ShowDef& x : kShowDefs)
        if ((asked & x.bit) && (!test_twocard || x.dry_always)) d.refused |= x.bit;
    for (bool again = true; again;) {
        again = false;
        for (const ShowDef& x : kShowDefs)
            if ((asked & x.bit) && !(d.refused & x.bit) && (x.implies & d.refused)) {
                d.refused |= x.bit;
                again = true;
            }
    }
    d.shown = asked & ~d.refused;
    return d;
}

}  // namespace wdb::pair
