// AFR (Stage 2): frames alternate between device A and device B. AFR is mirror mode plus an ownership policy: both
// devices hold every object and every recording (the mirror module), a frame's render work is submitted to its owner
// only, and a frame rendered on B is handed over to A's swapchain image at the present (the application and the
// present always stay on A). Design, work packages, log lines and invariants: docs/AFR.md.
//
// Who implements what:
//   afr_logic.h      pure decisions (pattern, exec policy, routing), unit-tested
//   afr.cpp          options, per-device state, the frame clock, health, statistics            (work package E1)
//   sync.cpp         submit routing: which device executes which command buffer                  (work package E2)
//   afr_present.cpp  B's backbuffer proxies and the handover at the present                      (work package E3)
//   afr_pace.h       the frame pacer (Stage 2b D7), pure; afr.cpp wraps it (pace_* below)
//   afr_latency.h    frame-age accounting (Stage 2b P8, DECISIONS 25), pure; afr.cpp wraps it (lat_* below)
//   afr_gate.h       the frame-start gate (P8), pure; afr.cpp wraps it (gate_* below); opt-in at its present site only
#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

#include <vulkan/vulkan.h>

#include "common/config.h"
#include "layer/mirror/afr_handover_split.h"
#include "layer/mirror/afr_logic.h"
#include "layer/mirror/afr_present_logic.h"
#include "layer/mirror/afr_gate.h"
#include "layer/mirror/afr_latency.h"
#include "layer/mirror/afr_learn_logic.h"
#include "layer/mirror/afr_own_history.h"
#include "layer/mirror/afr_own_queue.h"
#include "layer/mirror/afr_pace.h"
#include "layer/mirror/afr_phase.h"
#include "layer/mirror/syncstate.h"
#include "layer/mirror/xfer_logic.h"
#include "layer/mirror/xfer_pack_logic.h"

namespace wdb::mirror {

struct MDev;
struct QueueEntry;
struct Wrapped;
struct CbState;

namespace xfer {
struct Dev;  // xfer.h: the device's transport state (AfrDev::xd)
}

namespace afr {
namespace dsync {
struct Dev;         // afr_depsync.cpp: Stage 2b P6's per-device state (AfrDev::dsync)
struct ProfileRef;  // afr_depsync.cpp: the parsed WDB_AFR_PROFILE (afr_dep_profile.h; not named here: afr::dep would hide the recon's dep::)
}
namespace audit {
struct Dev;  // afr_audit.cpp: Stage 2b P6's dependency audit, per device (AfrDev::audit)
}

// ---- options: per instance, parsed once (afr.cpp) ------------------------------------------------------
struct Options {
    bool requested = false;  // WDB_MODE=afr
    Pattern pattern;         // WDB_AFR_PATTERN
    Exec exec = Exec::Owner;                 // WDB_AFR_EXEC
    Handover handover = Handover::Host;      // WDB_AFR_HANDOVER
    bool verify = false;     // WDB_AFR_VERIFY (only meaningful with exec=both)
    int32_t verify_tol = -1; // WDB_AFR_VERIFY_TOL: -1 = auto (2 under a chaos pair, 0 otherwise; AfrDev::verify_tol), else 0..255
    bool test_mark = false;  // WDB_TEST_AFR_MARK
    bool xfer = true;           // WDB_AFR_XFER (on|off), Stage 2b P3: the non-owner runs the xfer variant (exec=owner only)
    bool xfer_record = false;   // WDB_TEST_AFR_XFER_RECORD: record the variants whenever md.afr exists (cost measurement)
    // Stage 2b, the deferred present (docs/stage2b/P1-present-thread.md section 10). Downstream code reads AfrSwap::depth and
    // AfrDev::pt, never these (invariant 11).
    uint32_t depth = 0;             // WDB_AFR_DEPTH: records per swapchain the present may run ahead (0 = Stage 2a)
    uint32_t test_max_images = 0;   // WDB_TEST_AFR_MAX_IMAGES: behave as if the surface's maxImageCount were this
    uint32_t test_pt_delay_ms = 0;  // WDB_TEST_AFR_PT_DELAY_MS: the present thread sleeps this long before each real present
    PresentResultHook test_result[kMaxResultHooks] = {};  // WDB_TEST_AFR_PRESENT_RESULT
    uint32_t n_test_result = 0;
    // Stage 2b transport (xfer.h; docs/stage2b/P2-transport.md 6.4). Inputs of the capability decision only (invariant 11).
    xfer::Cap xfer_cap = xfer::Cap::Auto;                   // WDB_AFR_TRANSPORT
    xfer::Handle xfer_handle = xfer::Handle::DmaBuf;        // WDB_TEST_XFER_HANDLE
    xfer::ExportMem xfer_mem = xfer::ExportMem::Cached;     // WDB_TEST_XFER_MEM
    std::optional<xfer::FailKnob> xfer_fail;                // WDB_TEST_XFER_FAIL
    std::optional<xfer::BenchKnob> xfer_bench;              // WDB_TEST_XFER_BENCH
    xfer::pack::Knob xfer_pack = xfer::pack::Knob::Off;     // WDB_AFR_XFER_PACK (ruling 58, xfer_pack.h): off by default
    pace::Mode pace = pace::Mode::Auto;  // WDB_AFR_PACE (Stage 2b D7; only under exec=owner)
    pace::Policy pace_policy = pace::Policy::Release;  // WDB_AFR_PACE_POLICY (pacing study section 12)
    bool pace_force = false;             // WDB_TEST_PACE_FORCE: the pacer treats the pair as GPU-bound (benches only)
    phase::Knob phase;                   // WDB_AFR_PHASE (ruling 51): off by default
    uint8_t phase_mover = 1;             // WDB_TEST_AFR_PHASE_MOVER (phase::Params::mover; 1 = early)
    bool phase_shift = true;             // WDB_AFR_PHASE_MODE (phase::Params::shift; true = shift)
    bool phase_space = false;            // WDB_AFR_PHASE_MODE=space (phase::Params::space; WDB_TEST_AFR_PHASE_MODE, the old name, still works)
    bool phase_site_present = false;     // WDB_TEST_AFR_PHASE_SITE=present (ruling 59: space mode held at the present's return)
    bool phase_space_pacer = false;      // WDB_TEST_AFR_PHASE_SPACE_REF=pacer (phase::Params::space_pacer, ruling 59)
    bool true_done = false;              // WDB_AFR_TRUE_DONE: per-device true completion times (docs/AFR.md 19.4), off by default
    bool pt_poll_always = false;         // WDB_AFR_PT_POLL: start (P8's rule, the default) | always (every present-thread wait slice polls)
    // Stage 2b P4, results from the device that did the work (docs/stage2b/P4-results.md section 2). Inputs of the decision at
    // device_created only; downstream code reads AfrDev::res (invariant 11).
    bool results = true;         // WDB_AFR_RESULTS: auto (true) | off
    bool bufw = true;            // WDB_AFR_BUFWRITE: both (true, ruling 60: GPU buffer writes run on both devices) | owner
    bool ts_raw = false;         // WDB_AFR_TS: both (false) | raw
    bool test_rb_late = false;   // WDB_TEST_AFR_RB_LATE: readback delivered only where the application proves the work finished
    uint32_t test_ring = 0;      // WDB_TEST_AFR_RING: record ring capacity (0 = default)
    // Stage 2b P8 (DECISIONS 25; docs/stage2b/P8-latency.integration.md section 3). The gate acts only at its `present` site,
    // only when asked for (WDB_AFR_LATENCY_SITE=present); the token site is not built.
    gate::Mode latency = gate::Mode::Off;            // WDB_AFR_LATENCY
    gate::SiteKnob latency_site = gate::SiteKnob::Auto;  // WDB_AFR_LATENCY_SITE
    gate::Engine engine = gate::Engine::Unknown;     // VkApplicationInfo::pEngineName (mirror/instance.cpp)
    bool test_stale_off = false;  // WDB_TEST_AFR_STALE_OFF: ruling 28's transition is skipped (the bench's negative control)
    bool test_copyin_fail = false;  // WDB_TEST_AFR_COPYIN_FAIL: the present thread's B copy-ins fail to record (ruling 28's fallback)
    // Stage 2b P9 (DECISIONS 22, 23): the layer's own present queue on A. Read at device creation (device.cpp) only.
    ownq::Knob present_queue = ownq::Knob::Auto;  // WDB_AFR_PRESENT_QUEUE
    bool test_own_same_family = false;            // WDB_TEST_AFR_OWN_SAME_FAMILY: the bench's stand-in (afr_own_queue.h choose)
    // Stage 2b P6 (afr_depsync.cpp): WDB_AFR_PROFILE, parsed once; null when unset, unreadable or fatal.
    std::shared_ptr<const dsync::ProfileRef> profile;
    uint8_t depsync = 2;  // WDB_AFR_DEPSYNC (afr_depsync_logic.h dsync::Mode): 0 off, 1 written, 2 auto (default, ruling 54)
    bool depsync_set = false;  // WDB_AFR_DEPSYNC was given (env or file); false: the default. Ruling 54: only a given auto selects
                               // for the log where nothing can be copied (measure-only, 17.6), and only a given value keeps the
                               // recon on a device where nothing can be copied (AFR off at creation, exec=both, no transport)
    uint8_t depsync_rule = 0;  // WDB_TEST_DEPSYNC_RULE (test only; dsync::RuleKnob): 0 auto, 1 reads, 2 conservative
    uint8_t depsync_presented = 0;  // WDB_AFR_DEPSYNC_PRESENTED (ruling 43): 0 skip (presented images not selected), 1 sync
    uint8_t depsync_wait = 2;  // WDB_AFR_DEPSYNC_WAIT (ruling 57, afr_depsync_overlap.h overlap::Wait): 0 cpu, 1 gpu, 2 auto (default,
                               // ruling 67a: gpu on a pair of two RADV devices, cpu otherwise)
    uint8_t depsync_at = 0;    // WDB_AFR_DEPSYNC_AT (ruling 67, afr_depsync_touch.h touch::At): 0 start (default), 1 touch
    uint8_t history = 0;       // WDB_AFR_HISTORY (ruling 66, afr_own_history.h own::Knob): 0 sync (default), 1 own, 2 own_pairs (ruling 68.10)
    bool profile_uncertain_discard = false;  // WDB_AFR_PROFILE_UNCERTAIN=discard (ruling 64); default transfer
    // Ruling 63, the learning run (afr_learn_logic.h; docs/AFR.md 17.14): WDB_AFR_LEARN=1 with exec=both and verify. The pattern
    // is then b (every frame handed over and compared); learn_pattern keeps the one asked for (the would-transfer counts).
    learn::Knobs learn;
    Pattern learn_pattern;
    // Stage 2b P6 audit (afr_audit.cpp, docs/AFR.md section 18): WDB_AFR_AUDIT=<n>, 0 = off (nothing exists or runs).
    uint32_t audit_every = 0;          // WDB_AFR_AUDIT
    bool audit_scope_profile = false;  // WDB_AFR_AUDIT_SCOPE=profile (default written)
    uint32_t audit_max_mb = 256;       // WDB_AFR_AUDIT_MAX_MB
    uint32_t audit_delta = 0;          // WDB_AFR_AUDIT_DELTA
    uint32_t audit_ppm = 0;            // WDB_AFR_AUDIT_PPM
    uint32_t audit_buf_mb = 64;        // WDB_AFR_AUDIT_BUF_MB (ruling 60): bytes of written storage buffers compared per audit; 0 = none
    // WDB_TEST_AFR_BREAK: TEST ONLY, never for users. One deliberate, real ordering fault, made once per process, so the
    // validation benches can show that their checker (scripts/sanitize/vvl_check.py) rejects a real fault instead of
    // absorbing it under the documented validation-layer exceptions (docs/SANITIZE.md section 4.2). Off by default.
    enum class Break : uint8_t { Off, CopyinNoWait, WriteAfterPresent, PresentNoAcquireWait };
    Break test_break = Break::Off;
};
// Malformed values log one WARN each and keep the default (the pattern of mirror/instance.cpp).
Options parse_options(const Config& cfg, bool afr_mode);

struct HandoverDev;    // afr_present.cpp: the layer's own command pools and sync objects on A and B
struct PresentThread;  // afr_present_thread.cpp: the deferred present's thread, FIFO and watchdog
struct AfrSwap;      // afr_present.cpp: per swapchain: B's proxy images, the staging buffers (SwapchainExt::afr)
struct ResDev;       // afr_results.h: Stage 2b P4 results tracking (queries, readback)
namespace td {
struct Dev;          // afr_truedone.cpp: WDB_AFR_TRUE_DONE's fence pools and watcher threads (docs/AFR.md 19.4)
}

// ---- per device (MDev::afr; null when WDB_MODE is not afr) -----------------------------------------------
struct AfrDev {
    Options opt;
    std::atomic<uint64_t> frame{0};       // presents completed on this device == index of the frame being built
    std::atomic<uint8_t> owner{0};        // owner of the frame being built: 0 = A, 1 = B. Always 0 while AFR is off
    std::atomic<uint8_t> off{0};          // OffReason; None: AFR is running
    std::atomic<uint8_t> off_pending{0};  // review F4: an OffReason a helper thread found mid-frame, applied at the next end_present
    std::atomic<uint32_t> swapchains{0};  // live swapchains that have proxies on B
    std::atomic<uint32_t> incomplete_run{0};  // render command buffers B could not run in the B-owned frame being built
                                              // (bumped by the submit path; end_present takes it back to 0)
    std::atomic<uint32_t> incomplete_frames{0};  // consecutive B-owned frames with incomplete_run > 0 (afr.cpp end_present)
    const char* xfer_mode = "off";        // AFR_INIT / AFR_STATS xfer=: on | off | inactive (exec=both or AFR off at init) | record
    const char* bufw_mode = "inactive";  // ruling 60, AFR_INIT bufwrite=: both (g_afr_bufw set) | owner (the knob) | inactive
    uint32_t verify_tol = 0;              // WDB_AFR_VERIFY's per-channel tolerance, resolved at device_created (chaos exec H9)
    std::mutex ho_mu;                     // guards `ho` creation / destruction
    HandoverDev* ho = nullptr;
    // Stage 2b (P1 section 2.2)
    std::mutex pt_mu;                              // creation / stop of the present thread
    std::atomic<PresentThread*> pt{nullptr};       // set once by present_thread_start; freed by device_free, leaked when it cannot be stopped
    std::atomic<bool> a_lost{false};               // A returned DEVICE_LOST to a layer present: sticky
    xfer::Dev* xd = nullptr;              // the transport (xfer::select at device_created; freed at device_free)
    // Stage 2b D7, the pacer (exec=owner only; null otherwise). pace_mu is a leaf lock: every Pacer call is made under it
    // (the pace_* wrappers), nothing else is locked or called while it is held. Lock order: aq_mutex -> the present
    // queue's lock -> pace_mu. Deleted in device_free, after the present thread has been joined.
    std::atomic<uint64_t> kick_ns{0};           // first forwarded submit since the last present (note_kick), 0 = none
    std::atomic<uint64_t> last_boundary_ns{0};  // t_boundary of the previous present: the kick fallback (critique 5)
    std::mutex pace_mu;
    pace::Pacer* pacer = nullptr;
    // Stage 2b P4 (afr_results.cpp): results tracking, created at device_created when it is on (exec=owner, AFR on, the xfer
    // variant on, WDB_AFR_RESULTS=auto), drained in device_destroying, freed in device_free. Null otherwise.
    ResDev* res = nullptr;
    // Stage 2b P8 (DECISIONS 25): frame-age accounting and the frame-start gate, made and freed with the pacer (exec=owner, AFR
    // on at creation; no line otherwise, F14). Every Accounting / Gate / SiteProbe call is made under pace_mu.
    lat::Accounting* lat = nullptr;
    gate::Gate* gate = nullptr;
    // Ruling 51 (WDB_AFR_PHASE): the phase offset between the two devices' frames, made with the pacer when the knob is on.
    phase::Ctl* phase = nullptr;
    // WDB_AFR_TRUE_DONE (docs/AFR.md 19.4): made after the pacer when the knob is on; watchers joined at before_device_destroy.
    td::Dev* td = nullptr;
    std::atomic<uint64_t> phase_frame{UINT64_MAX};  // the frame whose start phase_start last decided (one decision per frame)
    phase::AcquireTrack phase_acq;           // acquires not yet presented (only counted while phase is made)
    std::atomic<uint64_t> phase_held_ns{0};  // every phase hold so far: taken out of the application's cadence (c_app)
    gate::SiteProbe probe;                       // under pace_mu
    std::atomic<uint8_t> probe_refused{0};       // a relaxed copy: the submit path stops feeding the probe once it refused
    std::atomic<uint64_t> gate_epoch{0};         // device loss, swapchain created / destroyed / replaced, wait-idle, AFR off
    std::atomic<uint64_t> start_ns{0};           // the gated return that let the frame being built start (0: none)
    std::atomic<uint64_t> gate_ns{0};            // ... the delay it carried
    // P8 token site (integration note 4.4): the token-to-frame map and the last token (under pace_mu); AFR_GATE token_* counts.
    gate::TokenMap tmap;
    const void* token_sem = nullptr;
    uint64_t token_last_v = 0;
    std::atomic<uint64_t> token_waits{0}, token_held{0}, token_warmup{0};
    std::atomic<int64_t> token_lead{0};       // the lead the last token decision used (AFR_GATE token_L; kept across resets)
    std::atomic<uint8_t> token_lead_set{0};
    // Ruling 28: the frame being built had render work left out of A's batches (an owner route B). Its image on A is then not
    // rendered nor transitioned by A, so a present of it that is not handed over transitions it first. end_present clears it.
    std::atomic<uint8_t> a_skipped{0};
    // D3: an acquire waited for the present thread since the last present (the application was held by the display or the
    // depth bound; the pacer's display_bound). The next deferred present takes it.
    std::atomic<uint8_t> app_blocked{0};
    // P9 (DECISIONS 22): records may go to the layer's own queue (MDev::own) instead of the application's. Set at creation:
    // the queue exists and AFR was on with a present thread possible.
    bool own_on = false;
    std::atomic<bool> own_swap_warned{false};  // AFR_PRESENT_QUEUE fallback for a swapchain: logged once per device
    // Stage 2b P6 (afr_depsync.cpp): dependency transfers; made at device_created when the profile asks for them under exec=owner
    // with AFR on, freed in device_destroying. Null otherwise.
    dsync::Dev* dsync = nullptr;
    // Stage 2b P6 audit: made with dsync when WDB_AFR_AUDIT > 0; audit_now: the frame being built is an audit frame (end_present
    // of the previous frame chose it; route_now returns Route::Mirror and A presents it).
    audit::Dev* audit = nullptr;
    std::atomic<bool> audit_now{false};
    // WDB_LIVE=off (sync.cpp live_apply): the frame index at the live_off turn-off (MIRROR_B_DEGRADED waited_presents=).
    std::atomic<uint64_t> live_off_frame{0};

    bool on() const { return off.load(std::memory_order_acquire) == static_cast<uint8_t>(OffReason::None); }
};

// ---- process-wide statistics (AFR_STATS, docs/AFR.md) ----------------------------------------------------
struct Stats {
    std::atomic<uint64_t> frames{0};            // presents seen while a device had AFR state
    std::atomic<uint64_t> frames_a{0};          // of those: owned by A
    std::atomic<uint64_t> frames_b{0};          // of those: owned by B
    std::atomic<uint64_t> owner_forced_a{0};    // frames the pattern gave to B that A had to take (AFR off, no proxy)
    std::atomic<uint64_t> handovers{0};         // swapchain images handed over from B to A
    std::atomic<uint64_t> handover_fail{0};
    std::atomic<uint64_t> handover_bytes{0};
    std::atomic<uint64_t> handover_wait_ns{0};  // waiting for B to finish the frame and its copy-out
    std::atomic<uint64_t> handover_copy_ns{0};  // the host copy
    std::atomic<uint64_t> a_cbs_exec{0};        // command buffers put into A's batches while an owner route was active
    std::atomic<uint64_t> a_cbs_skipped{0};     // ... left out of A's (B rendered them)
    std::atomic<uint64_t> b_cbs_exec{0};
    std::atomic<uint64_t> b_cbs_skipped{0};
    std::atomic<uint64_t> cbs_both{0};          // render command buffers both devices executed because of kCbBoth
    std::atomic<uint64_t> cbs_b_incomplete{0};  // render command buffers of B-owned frames that A had to run
    // Ruling 60 (AFR_BUFW): A's half of every submit under an owner route. cbs_submitted: application command buffers; cbs_render:
    // of them render work (kCbRender); cbs_both counts the render ones both devices ran. bufw_both: render work that ran on both
    // devices and carries a buffer-write reason (afr::kWhyBufMask); bufw_only: ... and no other record-time or submit-time reason.
    std::atomic<uint64_t> cbs_submitted{0}, cbs_render{0}, bufw_both{0}, bufw_only{0};
    std::atomic<uint64_t> bufw_storage{0}, bufw_unreflected{0}, bufw_bda{0}, bufw_xfer{0};  // per reason (a command buffer may count in several)
    std::atomic<uint64_t> verify_ok{0};         // WDB_AFR_VERIFY
    std::atomic<uint64_t> verify_mismatch{0};
    std::atomic<uint64_t> verify_ok_tol{0};     // ... of verify_ok: frames that passed only by WDB_AFR_VERIFY_TOL (chaos exec H9)
    sync::LagHistogram handover_us;             // whole handover, per image (deferred path: enqueue to copy-in submitted)
    // Stage 2b deferred present (docs/stage2b/P1-present-thread.md section 11). All stay 0 without a present thread.
    std::atomic<uint64_t> presents_stage2a{0};     // presents that took the Stage 2a blocking path (depth 0, no thread)
    std::atomic<uint64_t> presents_inline{0};      // A frames presented in the application's call with nothing queued
    std::atomic<uint64_t> presents_deferred_b{0};  // records of B frames
    std::atomic<uint64_t> presents_deferred_a{0};  // records of A frames queued behind others
    std::atomic<uint64_t> presents_stale{0};       // records shown with A's image as it was (B failed, overflow, transport)
    std::atomic<uint64_t> presents_not_deferrable{0};  // presents that could not be deferred because of their pNext
    std::atomic<uint32_t> not_deferrable_stype{0};     // ... the last such sType
    std::atomic<uint64_t> present_blocked{0};      // application presents that waited for room in the queue
    std::atomic<uint64_t> present_blocked_us_max{0};
    std::atomic<uint64_t> depth_overflow{0};       // enqueued past the depth after the headroom wait expired
    std::atomic<uint64_t> depth_hist[4] = {};      // FIFO size right after each deferred enqueue: 1, 2, 3, 4+
    std::atomic<uint64_t> late_results{0};         // real present results that differed from the one the application got
    std::atomic<uint64_t> acquire_polls{0};        // acquires that waited between timeout-0 polls (information)
    std::atomic<uint64_t> acquire_poll_path{0};    // acquires that took the polling branch (records were queued)
    std::atomic<uint64_t> acquire_late_errors{0};  // acquires that returned a late swapchain-ending error without calling A
    std::atomic<uint64_t> drains{0};
    std::atomic<uint64_t> drain_us_max{0};
    std::atomic<uint64_t> drains_destroy{0};      // vkDestroySemaphore / vkDestroyFence that found records queued and drained them
    std::atomic<uint64_t> b_submit_watch_trips{0};
    std::atomic<uint64_t> bwatch_full{0};
    std::atomic<uint64_t> pt_present_errors{0};    // real presents on the present thread that returned an error
    sync::LagHistogram pt_wait_b;                  // present thread: waiting for B's copy-out fence
    sync::LagHistogram release_lat;                // application's call -> real present returned
    sync::LagHistogram app_present;                // the application's vkQueuePresentKHR in afr mode, every path
    sync::LagHistogram aq_wait_app;                // waiting for an A queue's layer mutex: application calls
    sync::LagHistogram aq_wait_pt;                 // ... the present thread
    // Stage 2b P3, the xfer variant (AFR_STATS, appended)
    std::atomic<uint64_t> xfer_cbs{0};          // device recordings whose variant ended ready
    std::atomic<uint64_t> xfer_empty{0};        // ... wanted but ended with nothing in it (idle)
    std::atomic<uint64_t> xfer_bad{0};          // ... ended bad
    std::atomic<uint64_t> xfer_partial{0};      // ... ended partial (an xfer-class command was dropped on the device)
    std::atomic<uint64_t> xfer_cmds{0};         // commands recorded into variants (both devices)
    std::atomic<int64_t> xfer_live{0};          // variant command buffers currently allocated (both devices)
    std::atomic<uint64_t> a_cbs_xfer{0};        // variants put into A's batches (owner routes)
    std::atomic<uint64_t> b_cbs_xfer{0};        // ... into B's
    std::atomic<uint64_t> cbs_xfer_partial{0};  // of those: partial variants
    std::atomic<uint64_t> cbs_xfer_full{0};     // a non-owner ran the full recording because its variant was bad
    std::atomic<uint64_t> cbs_xfer_lost{0};     // a non-owner ran nothing although it needed its (bad) variant: AFR turns off
    std::atomic<uint32_t> xfer_fail_logged{0};  // AFR_XFER_FAIL lines logged (at most kXferFailLogCap per process)
    // Stage 2b transport (xfer.cpp); channels of the self-test and the bench are not counted, demotions are.
    std::atomic<uint64_t> xfer_channels{0};      // channels made
    std::atomic<uint64_t> xfer_channel_fail{0};  // channel creations that failed on a rung (each try of the ladder)
    std::atomic<uint64_t> xfer_fallbacks{0};     // device demotions (AFR_XFER_FALLBACK)
    std::atomic<uint64_t> xfer_bytes{0};         // bytes of completed host steps
    std::atomic<uint64_t> xfer_host_ns{0};       // host-step copy time (memcpy rung; about 0 on the shared rungs)
    std::atomic<uint64_t> xfer_host_steps{0};
    std::atomic<uint64_t> xfer_misuse{0};        // slot state misuse (AFR_XFER_MISUSE)
    // Stage 2b P9 (DECISIONS 22, 23; AFR_STATS, appended)
    std::atomic<uint64_t> presents_own{0};       // records whose copy-in and real present ran on the layer's own queue
    std::atomic<uint64_t> own_fallbacks{0};      // records of a device with its own queue that stayed on the application's
    sync::LagHistogram own_copyin;               // own queue: the copy-in (or stale barrier, or bare wait) submitted -> its fence seen
    // Pre-mortem 5, 7, 8 (AFR_STATS, appended). handover_us leaves out handover_diag_us since these were added.
    sync::LagHistogram handover_diag_us;      // per handover: DEBUG pixel scan + verify compare + the verify's wait for A
    sync::LagHistogram handover_host_leg_us;  // per handover: the transport's host step alone (memcpy rung: the copy; shared rungs:
                                              // the invalidate/flush), without the diagnostics
    sync::LagHistogram stage2a_held_us;       // Stage 2a (exec=both, depth 0): the application's present holding A's queue mutex
                                              // across B's wait, the host step, the verify and the copy-in submit
    // AFR.md 12.9 (AFR_STATS, appended 2026-11-18): the deferred handover's legs, B's rendering separated from the transfer
    split::Sums handover_split;
};
inline constexpr uint32_t kXferFailLogCap = 8;
Stats& stats();

// ---- E1: afr.cpp ---------------------------------------------------------------------------------
// End of mirror::on_device_created (after probe_topology and mem_device_created): creates md.afr when the instance
// asked for AFR, decides whether it can run (caps.b_exec == Full, not hetero) and logs AFR_INIT.
void device_created(MDev& md);
// mirror::on_device_destroying, after the B drain and before log_stats(md, "destroy"), which writes the final AFR_STATS
// next to the final MIRROR_STATS: destroys the handover objects (E3 handover_dev_destroy). md.afr itself stays
// readable until device_free.
void device_destroying(MDev& md);
// mirror::on_device_destroying, last, just before the MDev goes: frees md.afr.
void device_free(MDev& md);
// Stops AFR on this device for good: every later frame is A's. Logs AFR_OFF once. Safe from any thread.
void turn_off(MDev& md, OffReason why);
// Review F4: a turn-off found off the application's present path (the overlapped copy's helper thread) takes effect at the
// next frame boundary (end_present), so the frame being submitted is not split between the devices. The first reason wins.
void turn_off_at_boundary(MDev& md, OffReason why);
// Start of a present: the owner of the frame being presented, after re-checking B's health (a B that degraded or
// stopped executing turns AFR off and gives 0). 0 without AFR state.
uint8_t begin_present(MDev& md);
// End of a present: counts the frame (`owner` as presented), advances the frame clock, publishes the next owner,
// feeds the HUD's frame-owner ring. `deferred`: the frame's real present happens later on the present thread, which feeds
// the HUD's ring itself then (process() in afr_present_thread.cpp), once per presented frame.
void end_present(MDev& md, uint8_t owner, bool deferred = false);
// The route of a submit made now (afr_logic.h route_for with this device's state). Mirror without AFR state.
Route route_now(const MDev& md);
// One AFR_STATS line (called next to MIRROR_STATS: stats.cpp log_stats), and an AFR_PACE line after it when the device
// has a pacer. Silent without AFR state.
void log_stats(const MDev* md, const char* why);
// Stage 2b P3: whether a command buffer begun now on this device records the xfer variant:
// md.afr && (opt.xfer_record || (opt.xfer && opt.exec == Exec::Owner && on())).
bool xfer_record_now(const MDev& md);
// Stage 2b P3 hook for later packages (D5 query owner, D8 current-on-device tracking): device d executed `st` (an application
// command buffer) as `v` in a submit routed `route`. Called by the submit path after device d's vkQueueSubmit* returned >= 0,
// once per application command buffer, for owner routes only. Route::Mirror is never reported: there every device that
// executes the submit runs every command buffer in full, so after a Mirror submit both devices are current. Empty in P3.
inline void on_cb_routed(const MDev&, Route, uint32_t /*d*/, const CbState* /*st*/, Variant) {}
// mirror::before_device_destroy (device.cpp), called by vkDestroyDevice before the HUD's hook: drains the deferred presents
// and stops the present thread (P1 section 8). A thread that does not stop leaves the MDev to be leaked
// (present_thread_stuck).
void before_device_destroy(MDev& md);
bool present_thread_stuck(const MDev& md);
// device_free: deletes the present thread's object once its thread has exited (an abandoned one is leaked with the MDev).
void present_thread_free(MDev& md);

// ---- Stage 2b D7: the pacer (afr.cpp; logic in afr_pace.h; call sequence: docs/stage2b/P7-pacer-twin-icd.md A5.3 and
// the P7 build report). Every function is a no-op (pace_decide: release at t_ready, why=off) without a pacer: mirror
// mode, exec=both, AFR off at creation.
// sync.cpp submit_impl, when route != Route::Mirror: notes the first forwarded submit of the frame being built.
void note_kick(MDev& md);
// The frame's raw kick (0 = no submit since the last present), reset to 0. pace_boundary calls it; exposed for tests.
uint64_t take_kick(MDev& md);
bool pace_enabled(const MDev& md);
// First thing in the AFR branch of every present (inline, deferred, depth 0), in the application's thread: feeds the
// application cadence and returns the frame's t_kick, resolved: the first forwarded submit since the previous present,
// else that present's t_boundary (0 only on the first present of the device). The caller stores it in the record.
uint64_t pace_boundary(MDev& md, uint64_t t_boundary);
pace::Decision pace_decide(MDev& md, const pace::FrameIn& f, bool next_ready);
// The present thread released a record (DEBUG AFR_PACE_FRAME). Call it after A's present returned and before the record
// is popped (while the swapchain still shows a queued record, so no inline present of a later frame can come first).
// `lt` (P8): the frame's timestamps, recorded in the same pace_mu section (AFR_LAT_FRAME at DEBUG after it).
void pace_released(MDev& md, const pace::FrameIn& f, uint64_t t_release, pace::Why why, const lat::FrameTimes* lt = nullptr);
// A frame presented from the application's thread (inline A, or a depth-0 B frame after its handover wait), after A's
// present returned, still under aq_mutex (DEBUG AFR_PACE_FRAME).
void pace_inline(MDev& md, const pace::FrameIn& f, uint64_t t_release, const lat::FrameTimes* lt = nullptr);
void pace_flush(MDev& md);
// Also resets the frame-age chains and the gate (Hard: warm-up again) and opens a sleeping gate (gate_epoch).
void pace_reset(MDev& md, pace::Reset r);

// ---- Stage 2b P8: frame-age accounting and the frame-start gate (afr.cpp; logic in afr_latency.h / afr_gate.h; call sites:
// docs/stage2b/P8-latency.integration.md section 4). No-ops without the objects (they exist where the pacer does).
bool lat_enabled(const MDev& md);
// The application's present of `frame` (owner, its resolved kick, t_call), right after begin_present: the gate learns the
// frame; *t_start / *gate_ns get the gated return that started it and its delay (0 when the gate is not at its present site).
void lat_call(MDev& md, uint64_t frame, uint8_t owner, uint64_t kick, uint64_t t_call, VkQueue queue, uint64_t* t_start, uint64_t* gate_ns);
// The owner's work for `frame` was seen complete at t (exact: an earlier look found it unsignalled).
void lat_gpu_done(MDev& md, uint64_t frame, uint8_t owner, uint64_t t, bool exact);
// A's work for a released frame's image was seen complete at t (the present thread's poll): post / k2img and the pacer's
// image-complete intervals (D2).
void lat_a_done(MDev& md, uint64_t frame, uint64_t t);
// The site the gate acts at now (choose_site), for AFR_GATE and the present path.
gate::SiteChoice gate_site(MDev& md);
// The end of the application's present (afr mode, no layer lock held): at site `present` only, delays the return so that the
// next frame starts just in time (bounded by I and 20 ms, sliced, opened by gate_epoch). `res`: the present's result (an error
// is never delayed).
void gate_hold(MDev& md, uint64_t next_frame, VkResult res);
// P8 token site: the application's successful vkWaitSemaphores (sync.cpp, no layer lock held). When it is the token (the recon's
// frame-end timeline, its waiter, a rising value) and the site is `token`, delays the return so that the frame it lets start
// starts just in time, with the present site's bounds (I, 20 ms, 2 ms slices, gate_epoch, device loss).
void gate_token(MDev& md, const VkSemaphoreWaitInfo* info);
// The gate may act at the token site (gate on, WDB_AFR_LATENCY_SITE auto or token): dep.cpp then keeps the frame-end detection
// running without the recon (MDev::fend).
bool gate_wants_token(const MDev& md);
// The frame-end detection as the gate sees it (dep::frame_end_of; empty without a tracker).
gate::TokenFacts token_facts(const MDev& md);
// Ruling 51 (WDB_AFR_PHASE): the application's acquire of the frame being built succeeded (sync.cpp, no layer lock held).
// Delays the return so that the frame starts half a pair period after the other device's (afr_phase.h): sliced at 2 ms,
// opened by gate_epoch and device loss, at most one period. A no-op with the knob off.
void phase_start(MDev& md, uint64_t timeout);
// Ruling 59, WDB_TEST_AFR_PHASE_SITE=present (space mode only): the same hold at the return of the application's present, whose
// next frame is `next`; phase_start does nothing then. Sliced and opened as phase_start; a no-op otherwise.
void phase_present_return(MDev& md, uint64_t next, VkResult res);
// Device A reported VK_ERROR_DEVICE_LOST (sync.cpp note_lost, the present thread): a sleeping gate opens at its next slice.
void note_a_lost(MDev& md);
// Every forwarded application submit (sync.cpp, owner routes): the site probe's view. Takes pace_mu only while the probe is
// still deciding at WDB_AFR_LATENCY_SITE=present.
void note_submit_thread(MDev& md, VkQueue queue);
// Ruling 28: sync.cpp, after A's half of a submit left render work out (owner route B).
void note_a_skipped(MDev& md);
bool frame_a_skipped(const MDev& md);

// ---- E3: afr_present.cpp ---------------------------------------------------------------------------
// vkCreateSwapchainKHR, before A's create: adds TRANSFER_DST (and TRANSFER_SRC under WDB_AFR_VERIFY) to imageUsage
// when the surface allows it; turns AFR off (Usage) when it does not. `a` is the arena copy that goes to A.
void edit_swapchain_ci(MDev& md, VkSwapchainCreateInfoKHR* a);
// After A's swapchain exists: remembers what the proxies need (format, extent, layers, usage, flags) and the depth plan in
// SwapchainExt::afr. Every swapchain of an afr device gets it (P1). `app_min_images`: the application's minImageCount.
void swapchain_created(MDev& md, Wrapped* sw, const VkSwapchainCreateInfoKHR* a, uint32_t app_min_images);
// First vkGetSwapchainImagesKHR: makes B's proxy image for each of A's images and the staging buffers. On success
// b_real[i] is the proxy's handle for a_real[i] (the image wrappers then get mask A|B); on any failure b_real is all
// zero, the wrappers stay A-only, and AFR is turned off for the device.
void make_proxies(MDev& md, Wrapped* sw, const std::vector<VkImage>& a_real, std::vector<uint64_t>* b_real);
// vkDestroySwapchainKHR, before A's destroy: B's proxies and staging go through b_defer (invariant 22), A's directly.
void swapchain_destroying(MDev& md, Wrapped* sw);
// wrapped_swapchain_free: releases what is left of SwapchainExt::afr (no Vulkan calls: swapchain_destroying made them).
void swapchain_free(Wrapped* sw);
// device_destroying (afr.cpp), after the B drain: destroys md.afr->ho (the layer's pools, command buffers and fence on
// A and B) and sets it null. Nothing to do when no handover ever happened.
void handover_dev_destroy(MDev& md);

struct HandoverResult {
    const VkPresentInfoKHR* present = nullptr;  // what A must present with (arena copy whose wait semaphores are the layer's)
    bool handed_over = false;                   // at least one image came from B
    bool consumed_b = false;                    // the application's present semaphores were consumed on B by the copy-out
    uint64_t t_ready_ns = 0;                    // handed over: B's frame seen complete and its bytes on A's side (pacer, D7)
    bool sample_ok = false;                     // ... B's fence was not yet signalled at the first look (P7 critique 4)
    uint64_t t_done_ns = 0;                     // B's copy-out fence seen signalled (P8 t_gpu_done; 0: not reached)
    uint64_t t_xfer_start_ns = 0, t_xfer_done_ns = 0;  // the host step (P8 xfer)
    bool stale = false;                         // ruling 28: a layer submit put A's images into PRESENT_SRC_KHR (stale_present)
};
// vkQueuePresentKHR for a frame B owns, before the HUD and A's present. For every presented swapchain that has
// proxies: B copies the proxy out (its submit waits for the application's present semaphores that are pending on B),
// the host copies, A copies into the swapchain image (waiting for the application's semaphores on A) and signals a
// layer semaphore that the returned present info waits for instead. `app` is the application's present info (wrapped
// handles), `a` its copy for A (real handles). On failure AFR is turned off and `a` is returned unchanged.
HandoverResult handover(MDev& md, const QueueEntry& qe, VkQueue queue, const VkPresentInfoKHR* app, const VkPresentInfoKHR* a);
// After A's present of a handed-over frame (`used`: what A presented with, after the HUD). A present error that may
// have left the layer's semaphores signalled retires them and makes new ones (the HUD's after_present rule).
void after_present(MDev& md, const HandoverResult& hr, const VkPresentInfoKHR* used, VkResult r);
// Ruling 28, the application's thread under the queue's aq (depth 0, Stage 2a, inline): a frame whose render work A skipped
// (frame_a_skipped) and that was not handed over. One layer submit on `queue` waits for `a`'s semaphores, moves each presented
// swapchain image that has the layer's objects UNDEFINED -> PRESENT_SRC_KHR (contents undefined: one bad frame, A11) and
// signals the image's layer semaphore; the returned present waits for those (stale = true; after_present handles it). On any
// failure `a` is returned unchanged (and a WARN): A presents as Stage 2a did.
HandoverResult stale_present(MDev& md, const QueueEntry& qe, VkQueue queue, const VkPresentInfoKHR* app, const VkPresentInfoKHR* a, uint64_t frame,
                             const char* reason);

// ---- Stage 2b, P1: afr_present_thread.cpp ----------------------------------------------------------------------
// RAII around every B QueueSubmit in afr mode (P1 section 9): while it runs, the submit is visible to the present thread's
// watchdog, which declares B failed (D1, reason b_submit_blocked) when one stays inside B's driver longer than
// WDB_WAIT_LIMIT_MS. No-op without a present thread (mirror mode, exec=both at depth 0, before the first swapchain: B submits
// made then are unwatched, as in Stage 2a) or when `on` is false.
class BWatch {
public:
    explicit BWatch(MDev& md, bool on = true);
    ~BWatch();
    BWatch(const BWatch&) = delete;
    BWatch& operator=(const BWatch&) = delete;

private:
    std::atomic<uint64_t>* slot_ = nullptr;
};
// One watchdog scan, from any thread that is waiting for B (bounded waits call it between slices). No-op without a thread.
void watchdog_tick(MDev& md);

// The application's vkQueuePresentKHR in afr mode (sync.cpp), P1 section 1.1. plan_app_present: the path (pure decision on
// the device's state). drain_present: DrainThenStage2a's drain. finish_inline: after a Stage2a / Inline present, merges A's
// result into the swapchains' reports (when a present thread exists), counts and logs; returns what the application gets.
PresentPath plan_app_present(MDev& md, const QueueEntry& qe, const VkPresentInfoKHR* app, uint8_t owner);
void drain_present(MDev& md, const VkPresentInfoKHR* app, const char* why);
// The pacer's view of an inline / Stage 2a present (D7): t_kick from pace_boundary, t_release just before A's present; for a
// depth-0 B frame (handed) B's ready time and whether it is a service sample.
struct InlinePace {
    uint64_t t_kick = 0, t_release = 0, t_ready = 0;
    bool handed = false, sample_ok = false;
    // P8: the gated start of the frame, A's present returned, B's fence seen signalled and the host step (depth-0 B frames)
    uint64_t t_start = 0, gate_ns = 0, t_present_ret = 0, t_done = 0, t_xfer_start = 0, t_xfer_done = 0;
    bool a_work = false;  // a layer submit on A (copy-in or ruling 28's transition) precedes the present
};
VkResult finish_inline(MDev& md, PresentPath path, const VkPresentInfoKHR* app, VkResult r, uint64_t t_call_ns, uint8_t owner, const InlinePace& ip);
// DeferA / DeferB (P1 section 1.3): the forward submit on A, B's copy-out, the record. `fallback`: nothing was consumed, the
// present must take DrainThenStage2a instead (critique 5). `b_frame`: the frame was handed to B (end_present's owner).
struct DeferResult {
    bool fallback = false;
    bool b_frame = false;
    VkResult res = VK_SUCCESS;
};
DeferResult defer_present(MDev& md, const QueueEntry& qe, VkQueue queue, const VkPresentInfoKHR* app, const VkPresentInfoKHR* a, PresentPath path,
                          uint64_t t_call_ns, uint64_t t_kick_ns, uint64_t t_start_ns = 0, uint64_t gate_ns = 0);
// The application's acquire on a swapchain with records queued (P1 section 1.6). False: not handled here (the caller makes
// its own A call). `call(ctx, timeout)` makes A's acquire.
using AcquireCall = VkResult (*)(void* ctx, uint64_t timeout);
bool acquire_afr(MDev& md, Wrapped* sw, uint64_t timeout, AcquireCall call, void* ctx, VkResult* out);
// Drain points (P1 section 1.5): every record of the swapchain / of the queue / of the device is presented first.
void drain_swapchain(MDev& md, Wrapped* sw, const char* why);
void drain_queue(MDev& md, VkQueue queue, const char* why);
void drain_all(MDev& md, const char* why);
// vkDestroySemaphore / vkDestroyFence: every queued record is presented first (destroy_needs_drain). The application made its
// present before this destroy; without the drain the real present runs in the driver concurrently with (or after) the destroy
// on another thread, which the NVIDIA driver does not survive (AFR.md 12.1, drains: the teardown crash). No-op with nothing queued.
void drain_for_destroy(MDev& md, const char* why);
// Records queued on the device now (atomic read; D6 frames-in-flight).
uint32_t records_queued(const MDev& md);
// The device's present thread exists (WDB_TEST_B_STALL=after_present).
bool present_thread_running(const MDev& md);
// Wakes the present thread (turn_off: a pacing hold must not outlive AFR, P7 critique 7).
void present_thread_kick(MDev& md);

}  // namespace afr
}  // namespace wdb::mirror
