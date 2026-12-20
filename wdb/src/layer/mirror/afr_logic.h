// AFR (Stage 2), pure logic: the frame-ownership pattern, the execution policy and the per-command-buffer routing
// decision. No Vulkan and no layer state, so it is unit-tested on its own (tests/unit/test_afr_logic.cpp).
// Design: docs/AFR.md.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace wdb::mirror::afr {

// ---- WDB_AFR_PATTERN -------------------------------------------------------------------------------
// Which device renders each frame: a string of 'a' / 'b' (case-insensitive), 1..32 characters, repeated for ever.
// "ab" alternates, "a" keeps every frame on A, "b" hands every frame over from B, "aab" gives B every third frame.
struct Pattern {
    uint32_t bits = 0b10;  // bit i = owner of frame i % len (0 = A, 1 = B)
    uint8_t len = 2;
};
inline std::optional<Pattern> parse_pattern(std::string_view s) {
    if (s.empty() || s.size() > 32) return std::nullopt;
    Pattern p{0, static_cast<uint8_t>(s.size())};
    for (size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (c == 'b' || c == 'B') p.bits |= 1u << i;
        else if (c != 'a' && c != 'A') return std::nullopt;
    }
    return p;
}
inline uint8_t pattern_owner(const Pattern& p, uint64_t frame) { return static_cast<uint8_t>((p.bits >> (frame % p.len)) & 1u); }
inline std::string to_string(const Pattern& p) {
    std::string s;
    for (uint8_t i = 0; i < p.len; ++i) s.push_back(((p.bits >> i) & 1u) ? 'b' : 'a');
    return s;
}

// ---- WDB_AFR_EXEC ----------------------------------------------------------------------------------
// Owner: only the device that owns a frame executes the frame's render work; the other gets the sync and the
//        command buffers that carry no render work. This is AFR.
// Both:  both devices execute everything, exactly as mirror does; only the presented image alternates. No speed-up.
//        It is the correctness oracle (WDB_AFR_VERIFY) and the mode every application is right in.
enum class Exec : uint8_t { Owner, Both };
inline std::optional<Exec> parse_exec(std::string_view s) {
    if (s == "owner") return Exec::Owner;
    if (s == "both") return Exec::Both;
    return std::nullopt;
}
inline const char* to_string(Exec e) { return e == Exec::Owner ? "owner" : "both"; }

// ---- WDB_AFR_HANDOVER ------------------------------------------------------------------------------
// How a frame rendered on B reaches A's swapchain image.
// Host: B copies its backbuffer proxy into host-visible memory, the CPU copies it into A's staging buffer, A copies that
//       into the swapchain image. The present waits for B's frame (bounded). Works on every driver.
enum class Handover : uint8_t { Host };
inline std::optional<Handover> parse_handover(std::string_view s) {
    if (s == "host") return Handover::Host;
    return std::nullopt;
}
inline const char* to_string(Handover) { return "host"; }

// ---- why AFR is not running on a device (AFR_OFF reason=) --------------------------------------------
enum class OffReason : uint8_t {
    None,         // AFR is on
    RecordOnly,   // B does not execute (b_exec=record_only: one card with a shared VM and BDA, or a refused BDA replay)
    Hetero,       // B is not identical to A (chaos)
    NoB,          // the device has no device B (bring-up fell back to pass-through)
    BDegraded,    // B failed (D1): every later frame is A's
    Proxy,        // B's backbuffer proxies could not be created
    Usage,        // A's swapchain cannot take TRANSFER_DST
    Format,       // the swapchain format has no known texel size
    HandoverFail, // a handover failed (B did not finish in time, or a layer submit failed)
    BIncomplete,  // too many frames whose recording on B was incomplete
    Internal,     // the layer's own objects could not be made
    NoHostMirror, // B does not receive the application's CPU writes (no dirty tracker: upload memory is A's only)
    XferLost,     // a device that skipped a frame's render work could run neither its xfer variant nor the full recording
                  // (Stage 2b P3): its layouts and uploads would diverge from the owner's
    DepTransfer,  // a dependency transfer (Stage 2b P6, WDB_AFR_PROFILE) failed: the next frame would read stale data
    LiveOff,      // the owner's switch: WDB_LIVE=off in the WDB_CONFIG file (layer/live_logic.h; applied at a present)
    kCount,
};
inline const char* to_string(OffReason r) {
    static const char* const k[] = {"none", "record_only", "hetero", "no_b", "b_degraded", "proxy", "usage", "format", "handover", "b_incomplete", "internal", "no_host_mirror",
                                    "xfer_lost", "dep_transfer", "live_off"};
    return static_cast<size_t>(r) < sizeof(k) / sizeof(k[0]) ? k[static_cast<size_t>(r)] : "?";
}

// Whether AFR can start on a device, from what the bring-up decided (afr.cpp device_created). The first that applies
// wins: a hetero B is also record_only, and the more specific reason is the useful one.
inline OffReason initial_off_reason(bool has_b, bool hetero, bool b_usable, bool b_executes) {
    if (!has_b) return OffReason::NoB;
    if (hetero) return OffReason::Hetero;
    if (!b_usable) return OffReason::BDegraded;
    if (!b_executes) return OffReason::RecordOnly;
    return OffReason::None;
}

// B-owned frames in a row that had a render command buffer B could not run (A ran it instead). At the limit AFR stops
// for the device (BIncomplete). The limit is 1: such a frame is split across the devices (frame_split below), so neither
// B's proxy nor A's image holds all of it; AFR stops at the first one (one bad frame, A11), never after a run of them.
inline constexpr uint32_t kIncompleteFramesLimit = 1;
inline uint32_t next_incomplete_frames(uint32_t run, bool frame_incomplete) { return frame_incomplete ? run + 1 : 0; }

// ---- CbState::afr: what a command buffer contains, noted while device A's half is recorded ---------------
inline constexpr uint8_t kCbRender = 1;       // render-class work: draws, dispatches, render scopes, ray tracing
inline constexpr uint8_t kCbBoth = 2;         // must run on both devices whoever owns the frame: queries, events, writes the CPU reads
                                              // back, acceleration structure builds
inline constexpr uint8_t kCbBIncomplete = 4;  // a command was dropped from B's recording: B cannot execute it faithfully
inline constexpr uint8_t kCbXfer = 8;         // Stage 2b P3: an xfer-class command was recorded outside a render scope (noted in
                                              // every mode; with kCbRender the command buffer is "mixed"). Ignored by the routing

// ---- the xfer variant (Stage 2b P3, ARCH D4) ----------------------------------------------------------
// Per application command buffer and device the layer may record a second command buffer, the xfer variant: barriers and
// transfers outside render scopes, legacy render passes emptied, query state and debug labels. Under an owner route the
// device that does not run a frame's render work runs it instead of nothing, so layouts, uploads and query availability stay
// in step. State of one device's variant (CbState::xs[d]):
enum : uint8_t {
    kXOff = 0,      // not recorded (mirror, exec=both, WDB_AFR_XFER=off, AFR off at begin, a render-pass-continue secondary)
    kXIdle = 1,     // wanted, nothing recorded yet (at the end: empty, nothing to replay)
    kXRec = 2,      // begun, recording
    kXReady = 3,    // ended with at least one command: can be submitted
    kXBad = 4,      // unusable: allocation, loader data, begin or end failed, a secondary without a usable variant
    kXPartial = 5,  // ended, but an xfer-class command was dropped on this device (an input missing there): submitted like
                    // kXReady (the dropped command named an object the device does not have, so its layouts are unaffected)
};
inline const char* xstate_name(uint8_t s) {
    static const char* const k[] = {"off", "idle", "rec", "ready", "bad", "partial"};
    return s < sizeof(k) / sizeof(k[0]) ? k[s] : "?";
}
// At begin: `want` = the variant is recorded for this recording; `device_recording` = the device's full recording was begun.
inline uint8_t xstate_at_begin(bool want, bool device_recording) { return !want ? kXOff : device_recording ? kXIdle : kXBad; }
// At end: `end_ok` = the variant's vkEndCommandBuffer succeeded; `dropped` = an xfer-class command was dropped on the device.
inline uint8_t xstate_at_end(uint8_t s, bool end_ok, bool dropped) {
    if (s != kXRec) return s;
    return !end_ok ? kXBad : dropped ? kXPartial : kXReady;
}
inline bool xstate_submittable(uint8_t s) { return s == kXReady || s == kXPartial; }

// ---- routing a submit ------------------------------------------------------------------------------
// Mirror: both devices execute every command buffer (what mirror mode does). OwnerA / OwnerB: the frame being built
// belongs to that device.
enum class Route : uint8_t { Mirror, OwnerA, OwnerB };

// afr_on: AFR is running on the device. has_swapchain: at least one swapchain with proxies is alive (before the first
// swapchain, and in headless applications, there are no frames: everything runs on both devices).
inline Route route_for(bool afr_on, Exec exec, bool has_swapchain, uint8_t owner) {
    if (!afr_on || exec == Exec::Both || !has_swapchain) return Route::Mirror;
    return owner ? Route::OwnerB : Route::OwnerA;
}

// Does device d (0 = A, 1 = B) execute a command buffer with CbState::afr flags `f` under route r?
// b_ok: B executes work and holds an active recording of this command buffer (what mirror mode requires of it).
inline bool cb_runs_on(Route r, uint32_t d, uint8_t f, bool b_ok) {
    if (r == Route::Mirror) return d == 0 || b_ok;
    const bool frame_work = (f & kCbRender) != 0 && (f & kCbBoth) == 0;
    if (!frame_work) return d == 0 || b_ok;                // uploads, copies, barriers, queries: both devices, always
    const bool b_runs = r == Route::OwnerB && b_ok && (f & kCbBIncomplete) == 0;
    return d == 1 ? b_runs : !b_runs;                      // exactly one device renders it; A when B cannot
}

// What device d executes of an application command buffer (Stage 2b P3): its full recording, its xfer variant, or nothing.
enum class Variant : uint8_t { None, Full, Xfer };
inline const char* to_string(Variant v) { return v == Variant::Full ? "full" : v == Variant::Xfer ? "xfer" : "none"; }

// f: CbState::afr flags; b_ok: as cb_runs_on; d_exec: device d executes work in this submit (d == 0, or the submit has a
// B half and B executes); xs: device d's xfer state. Full exactly when cb_runs_on says so, with one addition: a non-owner
// whose variant is bad runs the full recording when it can (both devices then render the frame, which is correct). Under
// Route::Mirror, for work that is not frame work, and with no usable variant the answer is Stage 2a's (None).
inline Variant cb_variant(Route r, uint32_t d, uint8_t f, bool b_ok, bool d_exec, uint8_t xs) {
    if (cb_runs_on(r, d, f, b_ok)) return Variant::Full;
    if (r == Route::Mirror || !d_exec) return Variant::None;
    if ((f & kCbRender) == 0 || (f & kCbBoth) != 0) return Variant::None;  // not frame work: only B-cannot cases reach here
    if (xstate_submittable(xs)) return Variant::Xfer;
    if (xs == kXBad) return (d == 0 || (b_ok && (f & kCbBIncomplete) == 0)) ? Variant::Full : Variant::None;
    return Variant::None;  // kXOff (not recorded: Stage 2a behaviour) or kXIdle (nothing to replay)
}

// The non-owner needed its variant (frame work, owner route, the device executes) but it was bad and the full recording
// could not run either: the device's layouts and uploads now differ from the owner's (the submit path turns AFR off).
inline bool xfer_lost(Route r, uint32_t d, uint8_t f, bool b_ok, bool d_exec, uint8_t xs) {
    return r != Route::Mirror && d_exec && (f & kCbRender) != 0 && (f & kCbBoth) == 0 && xs == kXBad && !cb_runs_on(r, d, f, b_ok) &&
           cb_variant(r, d, f, b_ok, d_exec, xs) == Variant::None;
}

// Forward: used by route_cb below.
inline bool frame_split(Route r, uint8_t f, bool b_ok);

// Everything the submit path decides and counts for one application command buffer on device d (sync.cpp cb_for).
// The Stage 2a counters (both, split) depend on the flags and the route only, never on the variant: an A-side variant that
// is bad under OwnerB makes A render too, which is not a B-incomplete frame (critique 6).
struct CbRoute {
    Variant v = Variant::None;
    bool both = false;       // cbs_both: render work both devices run because of kCbBoth (A's pass)
    bool split = false;      // cbs_b_incomplete: frame_split (A's pass)
    bool xfer_full = false;  // cbs_xfer_full: the non-owner runs the full recording because its variant is bad
    bool xfer_lost = false;  // cbs_xfer_lost: the non-owner needed its variant and runs nothing
};
inline CbRoute route_cb(Route r, uint32_t d, uint8_t f, bool b_ok, bool d_exec, uint8_t xs) {
    CbRoute o;
    o.v = cb_variant(r, d, f, b_ok, d_exec, xs);
    if (r == Route::Mirror) return o;
    o.both = d == 0 && (f & kCbRender) != 0 && (f & kCbBoth) != 0;
    o.split = d == 0 && frame_split(r, f, b_ok);
    o.xfer_full = o.v == Variant::Full && !cb_runs_on(r, d, f, b_ok);
    o.xfer_lost = xfer_lost(r, d, f, b_ok, d_exec, xs);
    return o;
}

// Does a command buffer split a B-owned frame across the devices? Render work B does not execute faithfully (B cannot run
// it, or B's recording of it is incomplete, kCbBoth or not) is then A's only, while the rest of the frame is B's: the
// handover would present B's proxy without it, and A's image lacks B's part. The submit path turns AFR off at the first
// one (BIncomplete), so the frame is presented from A and later frames are mirror.
inline bool frame_split(Route r, uint8_t f, bool b_ok) {
    return r == Route::OwnerB && (f & kCbRender) != 0 && (!b_ok || (f & kCbBIncomplete) != 0);
}

}  // namespace wdb::mirror::afr
