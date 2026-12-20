#include "common/config.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cctype>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "common/log.h"
#include "common/process_filter.h"

extern char** environ;

namespace wdb {
namespace {

bool is_known(const std::string& name) {
    for (const Knob& k : known_knobs()) {
        if (name == k.name) return true;
    }
    return false;
}

// Variables of the kit's scripts and of the test programs (wdb_smoke), set in the environment of the processes they start. They are not
// layer knobs and must not draw "unknown environment variable" from the layer's own check (environment only: a config file is the
// layer's own and keeps the strict check).
bool is_test_side(const std::string& name) {
    static const char* const exact[] = {"WDB_GPU_WAIT", "WDB_SYSFS_ROOT", "WDB_PROC_ROOT", "WDB_LIBRARY_PATH", "WDB_VERSION"};
    for (const char* e : exact) {
        if (name == e) return true;
    }
    static const char* const prefixes[] = {"WDB_CHAOS_", "WDB_SMOKE_", "WDB_STAGE0_", "WDB_STAGE1_", "WDB_STAGE2_", "WDB_STAGE3_"};
    for (const char* p : prefixes) {
        if (name.compare(0, std::strlen(p), p) == 0) return true;
    }
    return false;
}

const Knob* find_knob(const std::string& name) {
    for (const Knob& k : known_knobs()) {
        if (name == k.name) return &k;
    }
    return nullptr;
}

std::string lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool parse_u64(const std::string& s, uint64_t* out) {
    if (s.empty()) return false;
    uint64_t v = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
        uint64_t d = static_cast<uint64_t>(c - '0');
        if (v > (UINT64_MAX - d) / 10) return false;
        v = v * 10 + d;
    }
    *out = v;
    return true;
}

}  // namespace

const std::vector<Knob>& known_knobs() {
    // Heap-allocated and deliberately leaked: lookups from late threads during exit must never see a destroyed vector.
    static const std::vector<Knob>& k = *new std::vector<Knob>{
        {"WDB_ENABLE", "", "1 loads the layer (loader manifest enable_environment)"},
        {"WDB_DISABLE", "", "1 prevents the layer loading (loader manifest disable_environment)"},
        {"WDB_TW_EXPORT", "0", "async timewarp prototype (pair_tw_export.cpp): 1 = copy each presented swapchain image into dma-buf buffers sent to tools/twviewer over $XDG_RUNTIME_DIR/wdb-tw.sock, frame ids and present times in /dev/shm/wdb-tw; TW_EXPORT / TW_BUFFERS / TW_CLIENT lines (boolean)"},
        {"WDB_TW_MV", "0", "motion-vector tap (pair_tw_mv.cpp, needs WDB_TW_EXPORT=1 and the patched game shim of pair_tw_mvtap.h): 1 = hook vkCmdUpdateBuffer / vkCmdCopyImageToBuffer and the command buffer lifetime calls, copy the game's motion and depth subrects into dma-buf VkBuffers (4 + 4 ring) sent with the colour buffers (protocol WTW2) for twviewer --mv; TW_MV / TW_MV_BUFFERS lines (boolean)"},
        {"WDB_MODE", "recon", "operating mode: recon | mirror | afr | off (loaded but a pass-through, as if absent: meat3's OFF switch; decided at instance creation)"},
        {"WDB_LIVE", "on", "mirror / afr: on | off. The switch for running games, re-read from the WDB_CONFIG file about every 250 ms: off drops a running game to device A at its next present (AFR_OFF reason=live_off / MIRROR_B_DEGRADED reason=live_off); back to on is not applied to a running game (LIVE_ON_RESTART_NEEDED; statistics live=off_restart_needed)"},
        {"WDB_PROCESS", "", "comma list of process names the layer is active in (empty = all)"},
        {"WDB_GPU_A", "", "PCI address of GPU A, e.g. 0000:03:00.0 (default: the only discrete GPU the application sees; several: the boot_vga one, else the lowest address; none: the boot_vga device)"},
        {"WDB_GPU_B", "", "PCI address of GPU B (under WDB_TEST_CHAOS=1 it may be on another driver: every ICD is searched)"},
        {"WDB_HIDE", "", "comma list of items to hide from the application"},
        {"WDB_PROBE", "", "comma list of probes to run"},
        {"WDB_VERIFY", "0", "mirror: 1 compares device B's results with A's when work is observed complete (VERIFY_OK / VERIFY_MISMATCH; boolean)"},
        {"WDB_TEST_SAME_DEVICE", "0", "1 uses one physical device as both A and B (testing)"},
        {"WDB_RECON", "0", "mirror: 1 adds the recon logging overlay on top of mirror (boolean)"},
        {"WDB_TEST_ISOLATE", "none", "testing: how device B's driver is isolated: none | got (bypass libdrm_amdgpu device dedup for B's vkCreateDevice so B gets its own VM; one-card RADV only, falls back to record_only on any failure) | dlmopen (not implemented)"},
        {"WDB_TEST_CHAOS", "0", "testing: 1 makes a physical device that is not identical to A device B (WDB_GPU_B, possibly on another driver: every ICD is searched; else the only other device on A's ICD) and B executes: the application sees what both support (extensions, features, limits, formats), memory types and queue families are mapped, and any B failure degrades B (MIRROR_CHAOS* lines, docs/CHAOS_EXEC.md; boolean; needs a discrete A or WDB_GPU_A; not with WDB_TEST_SAME_DEVICE)"},
        {"WDB_TEST_CHAOS_B_MAX_MB", "256", "testing, chaos only: the most the layer allocates on device B, in MiB (1..65536); past it B degrades (reason=chaos_b_budget) before the driver is asked"},
        {"WDB_TEST_XREPLAY", "", "testing, chaos only (ruling 42): probe = on a cross-driver TwoCard pair with RADV as device B, try once per process to place B's blocks at A's device addresses (MIRROR_ICD_DIAG probe name=bda_replay_x); off (default) = H11 as written"},
        {"WDB_TEST_B_EXEC", "auto", "testing: how device B executes work: auto | full | record_only"},
        {"WDB_TEST_DEFER_SIGNAL", "on", "testing: on | off. on (ruling 47): Wine's thread-ending SIGQUIT is deferred while a thread is inside a layer call and re-raised when it leaves the layer (SIG_DEFER lines); off installs nothing (a SIGQUIT inside the layer then runs the application's handler at once)"},
        {"WDB_TEST_REPLAY_PROBE", "auto", "testing: the BDA replay probe: auto (not run on NVIDIA proprietary, one physical device: ruling 32) | force | skip"},
        {"WDB_MIRROR_STRICT", "0", "mirror: 1 fails instead of degrading on a mirror setup problem (boolean)"},
        {"WDB_WAIT_LIMIT_MS", "20000", "mirror: longest layer-internal wait on device B (consume submits, internal fences, teardown) before it is declared failed, in ms; app waits are not capped"},
        {"WDB_B_LAG_MS", "3000", "mirror: how far device B may lag device A before it counts as lagging, in ms"},
        {"WDB_B_TRACE", "0", "mirror / afr (diagnostics): 1 keeps a bounded trace of the queue operations of both devices (the application's submits as each device got them, the layer's own submits, host signals) and of the threads inside a layer wait, and at the first B failure (a B lag timeout: B did not reach a value A reached) writes the MIRROR_B_STALL lines once: which submit should have signalled that value on B, which of its waits B has not reached, and so on (docs/MIRROR_LOG_FORMAT.md). 0 (default): off, nothing recorded (boolean)"},
        {"WDB_TEST_B_LAG_PER_OBJECT", "0", "TEST ONLY (the stall lane's negative control, bench 6.3): 1 brings back 9dde745's vkGetSemaphoreCounterValue lag timer, which ended only at a poll that found B level with A (a B that trails at every poll degrades after WDB_B_LAG_MS); 0 (default): per value (boolean)"},
        {"WDB_TEST_B_TRACE_DUMP_AT", "0", "testing, with WDB_B_TRACE=1: also write the MIRROR_B_STALL lines (once) when the present of this frame number returns; 0 = never"},
        {"WDB_B_FAIL", "degrade", "mirror: when device B fails: degrade (continue on A) | lost (report VK_ERROR_DEVICE_LOST)"},
        {"WDB_AFR_PATTERN", "ab", "afr: which device renders each frame, a string of a|b repeated: ab (alternate) | a (every frame on A) | b (every frame on B, handed over) | e.g. aab (B every third frame); 1-32 characters"},
        {"WDB_AFR_BACKEND", "devices", "afr: which AFR backend (ruling 75 Q2, pairmode/PAIR-MODE-DESIGN.md 2.1): devices (the default: the two-device mode, device B brought up and mirrored) | pair (pair mode: one VkDevice of the patched pair driver spans two identical cards, VK_WDB_pair; the layer only tags each submit and present with its card; no device B is brought up; a device that is not a healthy pair is passed through with one PAIR_INIT state=off line) | auto (pair when a physical device lists VK_WDB_pair, else devices)"},
        {"WDB_TEST_PAIR_OFF_AT", "0", "testing, WDB_AFR_BACKEND=pair: stop pair mode at the present of this frame (ruling 81d: PAIR_FATAL reason=test, fatal unless DRY; every later submit and present tagged card A); 0 = never"},
        {"WDB_TEST_PAIR_THROW_AT", "0", "TEST ONLY, WDB_AFR_BACKEND=pair (ruling 81d): the layer throws inside its submit path at this submit (1-based): PAIR_FATAL reason=exception, every batch of the call tagged card A; 0 = never"},
        {"WDB_TEST_PAIR_THROW_INSTANCE", "0", "TEST ONLY, WDB_AFR_BACKEND=pair|auto (M1R-15): the pair decision at vkCreateInstance throws: the instance must be a pass-through (no device B, no pair mode) (boolean)"},
        {"WDB_PAIR_DRY", "0", "afr, WDB_AFR_BACKEND=pair (rulings 76c, 81e-f): card B executes nothing; every command buffer is classified, placed, planned and twinned and every count kept as in a real run. 1 = the driver gets each application batch as it is, tagged card A; 2 = the driver gets the plan with the shadow rewrite active (shadow timelines on, waits on both lanes' values), every batch tagged card A, twins as sinks on A; 3 = ghost mode (P4-DIAG, SN2-FASTER-AFR.md C6b, diagnostic): 2's plan with card B's command buffers dropped, so one card runs card A's real stream; a card-B list with a query, event, marker, host-visible write (copy or shader store), device-address store or GPU-side wait is kept on A (counted ghost_kept_side); one whose only side effect is timestamps is replaced by a replay of its timestamp writes and pool resets (ghost_ts_stub, ghost_ts_writes; ghost_ts_overflow when the note is unusable and the list is kept whole), twin batches for card A are sent on A (ghost_twin_a), waits and signals of dropped batches ride on an empty batch on A; refused with a PAIR_KNOB line (2 stays) under a one-card pattern, solo, WDB_PAIR_GPUWAIT_B, without the shadow timelines and with WDB_PAIR_SPLIT active; PAIR_STATS ghost= ghost_dropped_cbs= ghost_kept_side= ghost_kept_side_ms_f= ghost_twin_a=; 0 (default) = off"},
        {"WDB_PAIR_CONFLICT", "", "afr, WDB_AFR_BACKEND=pair (rulings 81c, G1): where a buffer-writing command buffer with a host-visible side effect (a conflict) runs. all (the default when the frame pattern gives frames to both cards) = on both cards, its host-visible stores / readbacks / queries / timestamps written twice, last writer wins, except one with events (owner only, counted cf_event_kept); both (the default otherwise, e.g. pattern b) = only one whose only side effect is a readback into host-visible memory runs on both cards, every other conflict owner-only; owner = every conflict on the frame's owner only; owner_big (ruling 89d) = as all, but a big conflict (WDB_PAIR_BIG_*) on its frame's owner only; owner_small = the inverse (the big one on both cards, every other conflict owner-only)"},
        {"WDB_PAIR_BIG_DISPATCHES", "30", "afr, WDB_AFR_BACKEND=pair, WDB_PAIR_CONFLICT=owner_big|owner_small (ruling 89d): a conflict command buffer with at least this many vkCmdDispatch* (secondaries included) is big; 0 = dispatches do not make it big"},
        {"WDB_PAIR_BIG_DRAWS", "0", "afr, WDB_AFR_BACKEND=pair, WDB_PAIR_CONFLICT=owner_big|owner_small (ruling 89d): a conflict command buffer with at least this many draws is big too; 0 (the default) = draws are not counted (no draw interception)"},
        {"WDB_PAIR_BIG_TS", "1", "afr, WDB_AFR_BACKEND=pair, WDB_PAIR_CONFLICT=owner_big|owner_small (ruling 89d): 1 = only a command buffer that writes timestamps can be big; 0 = any (boolean)"},
        {"WDB_PAIR_FORMS", "auto", "afr, WDB_AFR_BACKEND=pair, the shadow plan (WDB_PAIR_SHADOW=1 or WDB_PAIR_DRY=2), round 3: auto = use the driver's VK_WDB_pair spec-4 forms (VkPairBatchInfoWDB: tagged empty batches instead of sinks, per-signal scopes instead of empty signal batches) when the driver reports spec 4 or later; old = the spec-3 shapes always"},
        {"WDB_PAIR_SPLIT_WAIT", "other", "afr, WDB_AFR_BACKEND=pair, WDB_PAIR_SHADOW=0 (ruling 81f): how a split batch with a binary wait holds both cards: other (default) = card A's batch first with the waits, card B's first batch with waitOtherCard (INTERFACE.md 2.2; no extra driver batch); batch = a leading empty batch with the waits (one more driver batch)"},
        {"WDB_PAIR_TIMING", "1", "afr, WDB_AFR_BACKEND=pair: 1 (default) = PAIR_STATS measures the layer's processor time per frame (classify, record hooks, twin capture, split, present) with the CPU's own counter; 0 = no clock reads (boolean)"},
        {"WDB_PAIR_SHADOW", "0", "afr, WDB_AFR_BACKEND=pair (design 3.6, ruling 81e): 1 = per-card shadow timelines: a GPU wait on an application semaphore becomes a wait on the waiting card's own share of the producing work (adds sinks, signal batches and owed waits); 0 (default) = every wait and signal is the application's own, the fewest driver batches (ruling 81f). WDB_PAIR_DRY=2 turns it on (boolean)"},
        {"WDB_PAIR_DIAG_GPUTIME", "0", "afr, WDB_AFR_BACKEND=pair (round 2 diagnostics, measurement only): 1 = a top-of-pipe and a bottom-of-pipe timestamp before and after every application command buffer of each one-card batch (small layer command buffers put between the application's, the layer's own query pool), read back a few frames later: PAIR_GPUTIME (GPU ms per frame by card and placement class), PAIR_GPUTOP (per list signature; with a pipeline hash on, WDB_PAIR_DIAG_PIPES / _SPV / PIPE_OWNER / IMG_OWNER: pipes=<h1+h2+...> the round-19 hashes of the first 16 pipelines the signature binds, - for an unhashed one); both-card batches are not stamped (boolean)"},
        {"WDB_PAIR_DIAG_LISTS", "0", "afr, WDB_AFR_BACKEND=pair (round 2 diagnostics): 1 = draws, dispatches, push constants, buffer device addresses and debug-utils names are intercepted, descriptor writes tracked; one PAIR_LIST line per new buffer-writing command buffer with a host-visible side effect (what it is, why its pipelines write, which buffers it can reach) (boolean)"},
        {"WDB_PAIR_DIAG_SUBMIT", "0", "afr, WDB_AFR_BACKEND=pair (round 2 diagnostics): 1 = time inside the driver's vkQueueSubmit* per thread (PAIR_DIAG_SUBMIT lines; needs WDB_PAIR_TIMING=1) (boolean)"},
        {"WDB_PAIR_DIAG_BUFCMP", "0", "afr, WDB_AFR_BACKEND=pair (round 2 diagnostics): N > 0 = every N frames, at the present, device-local storage / indirect / vertex / index buffers are copied to host-visible staging on EACH card (two batches tagged A and B) and compared on a worker thread (PAIR_BUFCMP, PAIR_BUFDIFF, PAIR_BUFDIFF_SUM at destroy); no copies under WDB_PAIR_DRY; 0 (default) = off"},
        {"WDB_PAIR_EXP_BOTHWAIT_PERCARD", "0", "afr, WDB_AFR_BACKEND=pair: round 4's experiment knob, now the shadow plan's default (WDB_PAIR_BOTHWAIT=percard, round 5); no effect (boolean)"},
        {"WDB_PAIR_BOTHWAIT", "percard", "afr, WDB_AFR_BACKEND=pair, the shadow plan (WDB_PAIR_SHADOW=1; not DRY), round 5 (M5.md; round 4's experiment made the default): percard (default) = an application wait with a known producer never goes onto a batch that reaches both cards (a both-card batch that is a card's first of the application batch, or an application batch without command buffers): each card waits for its OWN share of the producer on a tagged empty batch (spec 4) or sink of that card before it; a binary is consumed by card B's; merged = round 3's form (the control): the application's merged wait on that batch, so a card waits for the other card's share too; PAIR_INIT bothwait="},
        {"WDB_PAIR_ONECARD", "solo", "afr, WDB_AFR_BACKEND=pair, a pattern that gives every frame to one card (b, a), round 5: solo (default) = after Loading every command buffer runs on its frame's owner alone, no twin recorded or sent and nothing on both cards (the other card shows no frame and executes nothing); twins = rounds 1-4's placement (twins, buffer writers on both cards: the control); PAIR_INIT onecard="},
        {"WDB_PAIR_RT", "0", "afr, WDB_AFR_BACKEND=pair, round 5: 1 = ray tracing is shown to the application (VK_KHR_acceleration_structure, ray_query, ray_tracing_pipeline, ray_tracing_maintenance1, ray_tracing_position_fetch, deferred_host_operations; hidden by default); a command buffer that builds, updates or copies an acceleration structure then runs on both cards in every WDB_PAIR_CONFLICT setting (PAIR_ACCEL lines); PAIR_INIT rt=shown (boolean)"},
        {"WDB_PAIR_DIAG_PIPE", "0", "afr, WDB_AFR_BACKEND=pair (round 4 diagnostics, measurement only; turns WDB_PAIR_DIAG_GPUTIME on): 2 = as 1 and PROBES: a both-card batch with command buffers gets one-card stamp batches before and after it on each card (card B first: B, A, the batch, B, A; four more kernel jobs each; their timestamps only), so both-card work is seen too; 1 = one raw record per driver call and per driver batch (processor time handed to the driver, card, waits, signals, fence), the GPU start / end of every stamped batch on its card, and both cards' clocks calibrated against the processor's (a thread polls a fresh stamp until it lands), written to <the layer log>.pipe.txt; analysed off line (PAIR_LOG_FORMAT.md 'Pipeline'); nothing a card executes changes beyond GPUTIME's stamps (and with 2 the probe batches) (0, 1, 2)"},
        {"WDB_PAIR_DIAG_APPWAIT", "0", "afr, WDB_AFR_BACKEND=pair (round 4 diagnostics, measurement only): 1 = every call in which an application thread can block or poll for the GPU (vkWaitSemaphores, vkWaitForFences, vkGetSemaphoreCounterValue, vkGetFenceStatus, vkAcquireNextImageKHR, vkQueuePresentKHR, vkQueueWaitIdle, vkDeviceWaitIdle, vkQueueSubmit) timed per thread, one raw record per wait (polls aggregated per semaphore / fence value), into the same .pipe.txt file (boolean)"},
        {"WDB_PAIR_DIAG_ASCMP", "0", "afr, WDB_AFR_BACKEND=pair (round 6 diagnostic, M5-REVIEW F3): N > 0 = every N frames, at the present, the compacted size of up to 64 acceleration structures whose compacted size the application queried in the last 2N frames is written by EACH card into its own slots of a layer query pool (two batches tagged A and B, after the frame's work) and compared at a later present (PAIR_ASCMP with every PAIR_STATS, PAIR_ASDIFF per difference: ERROR); not under WDB_PAIR_DRY nor in a one-card pattern under WDB_PAIR_ONECARD=solo; 0 (default) = off"},
        {"WDB_PAIR_SEGMODEL", "0", "afr, WDB_AFR_BACKEND=pair (stage 0 of SUBLIST-DESIGN.md, measurement only): 1 = the per-command class model: every draw, dispatch, trace, transfer, query, timestamp and structure command gets a class, BOTH (writes a buffer the GPU keeps, any structure work, or undecidable) or OWNER (image-only work, one-writer host-visible results); class changes counted per list (PAIR_SEGMODEL with every PAIR_STATS); installs draw / dispatch intercepts (cost: PAIR_STATS us_hooks); refused with WDB_PAIR_DIAG_LISTS; changes no placement (boolean)"},
        {"WDB_PAIR_DIAG_SEGTIME", "0", "afr, WDB_AFR_BACKEND=pair (stage 0 diagnostic, SUBLIST-DESIGN.md 4.4; implies WDB_PAIR_SEGMODEL=1; WDB_PAIR_DRY=1|2 only): 1 = timestamps written INTO the application's primary command buffers at their start, at every change of the class model's span (class, structure work, trace) and at their end, read back a few frames later: GPU time per span class, per list and per GPU-time class (PAIR_SEGTIME, PAIR_SEG with every PAIR_STATS) (boolean)"},
        {"WDB_TEST_PAIR_SEG_WRONGCLASS", "0", "TEST ONLY, WDB_AFR_BACKEND=pair (the negative control of the stage-0 class model): 1 = every command's class inverted (BOTH <-> OWNER); the pair mock (WDBPAIR_SEG=1) reports seg_bufw_owner, seg_side_both, seg_accel_owner, seg_trace_unbuilt (boolean)"},
        {"WDB_PAIR_RT_REFLECT", "0", "afr, WDB_AFR_BACKEND=pair, with WDB_PAIR_RT=1 (stage 0): 1 = a ray-tracing pipeline is PLACED by its reflection (a list whose only buffer-writing candidate is an image-only ray-tracing pipeline may run on its owner); 0 (default) = every ray-tracing pipeline is placed as a buffer writer, as before stage 0 (the class model reflects them either way) (boolean)"},
        {"WDB_PAIR_XWAIT", "0", "afr, WDB_AFR_BACKEND=pair (PM-2 of REVIEW9, for a driver without card B's implicit wait for card A): 1 = on each queue, after a batch on card A with a command buffer that writes host-visible (shared) memory, the next batch with command buffers on card B carries waitOtherCard (a card-B sink with it before a both-card batch); only adds waits; PAIR_XWAIT with every PAIR_STATS; not in DRY (boolean). Round 9 (REVIEW10B R10B-L1): when the driver reports its RADV_PAIR_XSYNC switch on (VK_WDB_pair spec 5; a spec-4 driver: RADV_PAIR_XSYNC=1|true in the environment) the knob is forced on (one PAIR_XWAIT_FORCED line) unless it was set; an explicit 0 with the switch on and card B able to execute stops pair mode (PAIR_INIT state=off reason=xsync_no_xwait, one PAIR_XSYNC line); under DRY the explicit 0 is kept; PAIR_INIT xsync= xsync_src= xwait_why="},
        {"WDB_PAIR_SPLIT", "0", "afr, WDB_AFR_BACKEND=pair, round 10 (sub-list stage 1, SUBLIST-DESIGN.md 8; M9-SPLIT.md; a driver with VK_WDB_pair spec 6 that reports split support): 1 = each pipeline's class (OWNER: it writes no buffer, BOTH otherwise) handed to the driver at creation, the class of transfers / clears / queries / timestamps / markers handed where it changes (uploads a twin would replay, buffer writes and structure work BOTH; readbacks, queries, timestamps, swapchain and in-render writes OWNER), the driver's answer read after vkEndCommandBuffer, and every list placed on both cards in a frame that the driver split and the layer can vouch for (no events, no GPU-side wait, known, anchored, no structure work or traces unless WDB_PAIR_SPLIT_RT=1) sent with VkPairOwnerInfoWDB {the frame's owner}: the other card skips its OWNER-class work. Under WDB_PAIR_DRY the classes are handed and the split counted, no owner is sent. PAIR_INIT split= split_drv= split_rt= split_wrong=; PAIR_SUBLIST with every PAIR_STATS. 0 (default) = nothing of it (boolean)"},
        {"WDB_PAIR_SPLIT_RT", "0", "afr, WDB_AFR_BACKEND=pair, with WDB_PAIR_SPLIT=1 (round 10, TESTS ONLY: the ray-tracing gate has not read it): 1 = lists with structure work or traces may run split too (structure commands stay BOTH; traces by their pipeline's class) (boolean)"},
        {"WDB_TEST_PAIR_SPLIT_WRONGCLASS", "0", "TEST ONLY, WDB_AFR_BACKEND=pair, with WDB_PAIR_SPLIT=1 (round 10's negative control): 1 = every class handed to the driver inverted (pipelines and non-pipeline commands); the pair mock (WDBPAIR_SPEC=6 WDBPAIR_SPLIT=1) must report seg_bufw_owner (boolean)"},
        {"WDB_TEST_PAIR_NO_QPOOL_RULE", "0", "TEST ONLY, WDB_AFR_BACKEND=pair, with WDB_PAIR_SPLIT=1 (round 11's negative control of REVIEW11 R11-F1): 1 = the one-class-per-query-pool rule off (no pool blocks a split, no pool is marked, no list stops at a mixed pool): what the layer did before round 11; the pair mock's split_qmix must fail on afr_split with WDB_SMOKE_SPLIT_QMIX=1 (boolean)"},
        {"WDB_TEST_PAIR_QP_ROUND11", "0", "TEST ONLY, WDB_AFR_BACKEND=pair, with WDB_PAIR_SPLIT=1 (round 12b's negative control of REVIEW-L11 L11-1 / L11-2 / L11-3): 1 = round 11's query-pool rule exactly: a list kept whole by the pool rule marks none of its pools, whole touches in Loading and in a pool's first frames are not ordered before its first split use, no lock; the pair mock's split_qmix must fail on afr_split with WDB_SMOKE_SPLIT_QMIX=taint (and plain afr_split) (boolean)"},
        {"WDB_TEST_PAIR_QP_NOPRUNE", "0", "TEST ONLY, WDB_AFR_BACKEND=pair, with WDB_PAIR_SPLIT=1 (round 12b, REVIEW-L11 L11-2): 1 = a pending whole touch of a query pool is never dropped because the host saw its completion value reached, so every split use of the pool puts the wait batch in front (the GPU-side order path; on lavapipe the work is usually done before the next frame's submit) (boolean)"},
        {"WDB_PAIR_QP_TS", "0", "afr, WDB_AFR_BACKEND=pair, with WDB_PAIR_SPLIT=1 (round 13, M9-SPLIT.md 13): 1 = in a split list every command on a TIMESTAMP query pool (timestamp writes, its resets and result copies) is handed BOTH (both cards write the slot, as both do in a list run whole on both cards since round 1, ruling 75 PMR-1) and timestamp pools are left out of the one-class-per-query-pool rule, so a list whose only query use is timestamps may split; occlusion and every other pool stay under the round-12b rule. PAIR_INIT qp_ts=; PAIR_SUBLIST qp_ts_split= (and qp_ts_would= with it off). 0 (default) = round 12b's rule: every query command OWNER in a split list (boolean)"},
        {"WDB_PAIR_GPUWAIT_B", "0", "afr, WDB_AFR_BACKEND=pair, a pattern that gives frames to both cards (round 14, M14-GPUWAIT.md): 1 = a list of a card-A frame whose only host-visible writes are query-result copies with VK_QUERY_RESULT_WAIT_BIT into readback buffers (host-cached, not device-local) and that holds nothing else one-card runs in full on card B and its twin on card A (card B never makes card A wait; with the default driver card B waits for card A's earlier work anyway). PAIR_INIT gw_b=; PAIR_GWB moved=. 0 (default) = such a list runs on its frame's owner, as before (boolean)"},
        {"WDB_PAIR_IMG_BOTH", "off", "afr, WDB_AFR_BACKEND=pair, a pattern that gives frames to both cards (SN2-IMAGE-STATE-PLAN.md P2): all = a command buffer that writes an image (a graphics or compute pipeline bound, a render scope, vkCmdClearAttachments) counts as a buffer write for the placement, so it runs on both cards (a list with events stays on its owner). off (default) = image writes do not decide the placement. Ignored (off) for a one-card pattern, solo, WDB_PAIR_SPLIT=1, WDB_PAIR_GPUWAIT_B=1 and WDB_PAIR_CF_OTHER=twin / twinhv (enum: off | all)"},
        {"WDB_PAIR_CF_OTHER", "full", "afr, WDB_AFR_BACKEND=pair, WDB_PAIR_CONFLICT=all, a pattern that gives frames to both cards (round 16, M16-PICTURE.md; pair_cfother.h): what the card that does not own the frame runs for an event-free conflict list placed on both cards. full (default) = the whole list (or its split); twin = the list on its frame's owner, the other card its transfer twin (uploads, barriers; no draw, dispatch, readback, query or timestamp); twinhv = as twin, the twin also carrying the list's copies into host-visible buffers (two writers of the readbacks, no shader work on the other card); nohv = with WDB_PAIR_SPLIT=1 active, every pipeline and vkCmdClearAttachments handed BOTH (in a split list the other card runs all draws and dispatches and skips only the readbacks, queries and other OWNER-class non-pipeline commands). Refused (PAIR_KNOB, full) with ray tracing or descriptor buffers shown while card B may execute. PAIR_CFOTHER"},
        {"WDB_PAIR_CF_OTHER_MAX", "0", "afr, with WDB_PAIR_CF_OTHER=twin|twinhv (round 16): only lists with FEWER dispatches than this (counted while recording); 0 (default) = no upper limit"},
        {"WDB_PAIR_CF_OTHER_MIN", "0", "afr, with WDB_PAIR_CF_OTHER=twin|twinhv (round 16): only lists with AT LEAST this many dispatches; 0 (default) = no lower limit"},
        {"WDB_PAIR_CF_OTHER_TS", "any", "afr, with WDB_PAIR_CF_OTHER=twin|twinhv (round 16): any (default) | ts (only lists with timestamps) | nots (only lists without)"},
        {"WDB_PAIR_PIPE_OWNER", "", "afr, WDB_AFR_BACKEND=pair, with WDB_PAIR_SPLIT=1 active, a pattern that gives frames to both cards (round 19, M19-PIPE-OWNER.md; pair_pipeown.h): hashes of graphics / compute pipelines (16 hex digits each, separated by '+', ':', ',', ';' or blanks; at most 64) whose class is handed OWNER at creation when it would be BOTH (a buffer writer): in a list the driver splits, the card that does not own the frame skips their draws and dispatches. The hash: FNV-1a 64 over the stages' SPIR-V hashes, entry points and specialization (PAIR_PIPEHASH / PAIR_PIPESET with WDB_PAIR_DIAG_PIPES=1 name them). Empty (default) = off. Refused (PAIR_KNOB, off) when malformed, with more than 64 hashes, without the split active, in a one-card pattern, with ray tracing or descriptor buffers shown, or together with WDB_PAIR_CF_OTHER. PAIR_PIPEOWN"},
        {"WDB_PAIR_IMG_OWNER", "", "afr, with WDB_PAIR_IMG_BOTH=all (SN2-IMAGE-STATE-PLAN.md P3): hashes (the round-19 pipeline hash, 16 hex digits, separated by + : , ; or blanks; WDB_PAIR_DIAG_PIPES prints them as PAIR_PIPEHASH imgpipe=1) of \"demoted\" graphics / compute pipelines: binding one does not mark the command buffer as an image writer. A command buffer goes back to its old (owner) placement only when every pipeline it binds is demoted and it has no pipeline-less image write (vkCmdClearAttachments, a render scope without a pipeline bind). Empty = nothing demoted. Ignored when WDB_PAIR_IMG_BOTH is off or the list is malformed"},
        {"WDB_PAIR_IMG_PROMOTE", "", "afr, with WDB_PAIR_IMG_BOTH off: hashes (as WDB_PAIR_IMG_OWNER) of \"promoted\" graphics / compute pipelines: only binding one marks the command buffer as an image writer (the list then runs on both cards, as under WDB_PAIR_IMG_BOTH=all); pipeline-less image writes (vkCmdClearAttachments, a render scope without a pipeline) are ignored, a list that writes a swapchain image or holds an event keeps today's placement. Empty = off. Refused with WDB_PAIR_IMG_BOTH=all, with WDB_PAIR_IMG_OWNER and when malformed"},
        {"WDB_PAIR_PIPE_KEEP", "", "afr, with WDB_PAIR_PIPE_OWNER (round 19): hashes taken out of WDB_PAIR_PIPE_OWNER's list (they keep today's class): OWNER = a dry run's PAIR_PIPESET big= set, KEEP = the shaders to keep on both cards. Alone: refused"},
        {"WDB_PAIR_PIPE_BIG_MIN", "30", "afr, round 19 (counters only, never a class): a split both-card list with at least this many dispatches (and WDB_PAIR_PIPE_BIG_TS) counts as the big list in PAIR_PIPEOWN / PAIR_PIPESET / PAIR_PIPEUSE"},
        {"WDB_PAIR_PIPE_BIG_TS", "ts", "afr, round 19 (counters only): ts (default: the big list writes timestamps) | nots | any"},
        {"WDB_PAIR_DIAG_PIPES", "0", "afr, WDB_AFR_BACKEND=pair (round 19 diagnostic, measurement only): 1 = PAIR_PIPEHASH (one line per buffer-writing pipeline at its first use in a list placed on both cards in a frame: hash, stages, entry points, local size, OpSource / OpName / OpString, descriptor bindings with read / write and runtime arrays), PAIR_PIPESET (every second: the big list's writers as a WDB_PAIR_PIPE_OWNER value; those also in other split lists), PAIR_PIPEUSE (every 10 s: per hash, lists / dispatches / draws a frame by kind of list and position); every PAIR_PIPEHASH line ends with stores=ssbo:<0/1>,texel:<0/1>,img:<0/1>,bda:<0/1>,atom:<0/1> (what the module's SPIR-V stores to; diagnostic only, anything unclassified counts as 1)"},
        {"WDB_PAIR_DIAG_WSET", "0", "afr, WDB_AFR_BACKEND=pair (diagnostic, measurement only; allowed under WDB_PAIR_DRY; SN2-FASTER-AFR.md option C2): 1 = how many BYTES of GPU state each frame's buffer-writing command buffers may write: the storage / texel buffers (bound range), storage images (mip 0) and transfer destinations they bind, each counted once per frame; PAIR_WSET (with every PAIR_GPUTIME cadence: the last complete frame frame_bytes= buf_bytes= img_bytes= xfer_bytes= nres=) and PAIR_WSET_TOP (the 10 largest with the list signature, as PAIR_GPUTOP sig=). An upper bound: whole bound ranges, every writable descriptor of every bound set; buffer-device-address stores and descriptor buffers are not seen. 0 (default) = off, no work (boolean)"},
        {"WDB_PAIR_DIAG_SPV", "0", "afr, WDB_AFR_BACKEND=pair (round 19 diagnostic): 1 = the SPIR-V of each buffer-writing pipeline used in a list placed on both cards in a frame, once, into <log directory>/spv/<hash>.<stage>.spv (at most 2048 files and 256 MiB; written with the periodic line, never in the submit path; SPIR-V kept for it up to 128 MiB). PAIR_SPV. Game content: it stays on the machine"},
        {"WDB_PAIR_PACE", "0", "afr, WDB_AFR_BACKEND=pair, a pattern that alternates the cards (round 16, M16-PACE.md): N in 1..100 = an event (a present, or with WDB_PAIR_PACE_AT=release the presenting queue's per-present signal wait) that comes earlier than forwarded(previous) + N % of half the smoothed two-frame period is held until then (100 = even spacing); each hold capped at min(half the period, WDB_PAIR_PACE_MAX_US); never while pair mode is off, DRY, the cards do not alternate, the period is over 50 ms or unstable, or within 16 events of a gap over 100 ms; a governor probes short unpaced windows and lowers N when holding costs frame rate (PAIR_PACE gov_*). 0 (default) = no hold; the PAIR_PACE statistics are written either way"},
        {"WDB_PAIR_PACE_AT", "present", "afr, WDB_AFR_BACKEND=pair, with WDB_PAIR_PACE (round 16): present (default) = hold in vkQueuePresentKHR before the driver's call (the presenting thread; under vkd3d-proton it also submits the next frame's work on its queue: those submits wait too); release = hold the return of the one-semaphore wait on the presenting queue's per-present signal (learned: vkd3d-proton's swapchain wait thread; the application's next frame starts later)"},
        {"WDB_PAIR_PACE_MAX_US", "6000", "afr, WDB_AFR_BACKEND=pair, with WDB_PAIR_PACE (round 16): the longest hold in microseconds (also never more than half the two-frame period; 1..50000)"},
        {"WDB_PAIR_PACE_GOV", "1", "afr, WDB_AFR_BACKEND=pair, with WDB_PAIR_PACE (round 16): 0 = the governor off (holds are made whatever they cost; measurement only, logged as a warning); 1 (default) = on (boolean)"},
        {"WDB_PAIR_PRESENT_SCOPE", "merged", "afr, WDB_AFR_BACKEND=pair, round 18 (M18-PRESENT-SCOPE.md): merged (default) = the binary semaphore a present waits on is signalled with the merged scope (every card the queue used), as before; owner = with the scope of the card that drew the frame alone (VK_PAIR_SIGNAL_SCOPE_CARD_A/B_WDB), so the present's copy no longer waits for the other card's share of the frame. Acts only with pair mode on, not DRY, the shadow plan (WDB_PAIR_SHADOW=1) and the spec-4 forms; PAIR_INIT present_scope= present_scope_active=; PAIR_PSCOPE"},
        {"WDB_TEST_PAIR_PS_WRONG", "0", "TEST ONLY, WDB_AFR_BACKEND=pair, with WDB_PAIR_PRESENT_SCOPE=owner (round 18's negative control for the pair mock): 1 = the OTHER card's scope is sent (the mock must fail present_early / signal_place)"},
        {"WDB_TEST_PAIR_PS_NOCOMP", "0", "TEST ONLY, WDB_AFR_BACKEND=pair, with WDB_PAIR_PRESENT_SCOPE=owner (round 18's negative control for the pair mock): 1 = a GPU wait on an owner-scoped present semaphore gets no compensating lane wait (the mock must fail ps_consumer)"},
        {"WDB_PAIR_CHAIN_SCOPE", "merged", "afr, WDB_AFR_BACKEND=pair, round 22 (M22-CHAIN-SCOPE.md): merged (default) = a queue's chaining binary semaphore (vkd3d-proton: every submit call signals it, the next call on that queue waits for it) is signalled with the merged scope (every card the queue used), as before; card = once learned (its own queue's GPU waits only, at least twice), with card B's scope alone (VK_PAIR_SIGNAL_SCOPE_CARD_B_WDB): card B consumes it (W2) and no longer waits through it for card A's fence; card A keeps its own lane wait. Acts only with pair mode on, not DRY, the shadow plan (WDB_PAIR_SHADOW=1), the spec-4 forms, and neither WDB_PAIR_PRESENT_SCOPE=owner nor WDB_PAIR_PIPE_OWNER acting; PAIR_INIT chain_scope= chain_scope_active=; PAIR_CSCOPE"},
        {"WDB_TEST_PAIR_CS_WRONG", "0", "TEST ONLY, WDB_AFR_BACKEND=pair, with WDB_PAIR_CHAIN_SCOPE=card (round 22's negative control for the pair mock): 1 = card A's scope is sent for a chain signal (the mock must fail signal_place; card B's cross-card waits do not drop)"},
        {"WDB_TEST_PAIR_CS_NOLEARN", "0", "TEST ONLY, WDB_AFR_BACKEND=pair, with WDB_PAIR_CHAIN_SCOPE=card (round 22's negative control for the pair mock): 1 = every recorded binary signal gets card B's scope, learned or not (a present semaphore too: the mock must fail present_early on card-A frames)"},
        {"WDB_TEST_PAIR_QP_TS", "", "TEST ONLY, WDB_AFR_BACKEND=pair, with WDB_PAIR_SPLIT=1 WDB_PAIR_QP_TS=1 (round 13's negative controls for the pair mock): any = every query pool left out of the pool rule (an occlusion pool too: split_qmix must fail on afr_split WDB_SMOKE_SPLIT_QMIX=occ); half = only the timestamp write BOTH, its reset and copy OWNER (two classes on one pool: split_qmix must fail on plain afr_split); occ = every query command BOTH and every pool left out (an occlusion query BOTH around OWNER draws: split_qocc must fail on afr_split WDB_SMOKE_SPLIT_QUERY=1). Empty (default) = none"},
        {"WDB_PAIR_SHOW", "", "afr, WDB_AFR_BACKEND=pair, round 12 (M11-EXTENSIONS.md; ruling 109c(a)): extensions pair mode lists beyond the two-device mode's allow-list, as tokens separated by ',' (or 'all'): descriptor_buffer (VK_EXT_descriptor_buffer: a list that binds descriptor buffers is taken to hold a host-visible storage descriptor), present_id (VK_KHR_present_id, _id2), present_wait (VK_KHR_present_wait, _wait2; implies present_id), swapchain_maintenance1 (EXT and KHR), present_timing (VK_EXT_present_timing; implies present_id and calibrated_timestamps), calibrated_timestamps (KHR and EXT: card A's clock), maintenance9, maintenance10, shader_module_identifier (pipelines without SPIR-V count as writing), device_address_commands (dry only, always). In this round shown only while card B executes nothing (WDB_PAIR_DRY=1|2); otherwise refused with a PAIR_KNOB line. PAIR_INIT show= show_refused= show_def= show_new=; PAIR_EXT lines. Empty (default) = only the default-shown extensions (shader-only / host-only ones, M11-EXTENSIONS.md)"},
        {"WDB_PAIR_SHOW_DEFAULTS", "1", "afr, WDB_AFR_BACKEND=pair, round 12b (REVIEW-L11 L11-5): 0 = the extensions round 12 shows BY DEFAULT (pair_logic.h kShowDefault: AMD_shader_explicit_vertex_parameter, EXT_shader_float8, NV_compute_shader_derivatives, NV_cooperative_matrix2, VALVE_shader_mixed_float_dot_product, EXT_hdr_metadata, KHR_maintenance11) are hidden as before round 12, so one build can be measured with and without them (with WDB_PAIR_SHOW unset too, the extension list is 5e1e100's); PAIR_INIT show_defaults=0|1. 1 (default) = shown (boolean)"},
        {"WDB_TEST_PAIR_SHOW_TWOCARD", "0", "TEST ONLY, WDB_AFR_BACKEND=pair (round 12): 1 = WDB_PAIR_SHOW's tokens are shown also while card B may execute (the pair mock's two-card checks of the descriptor-buffer rule); never device_address_commands (boolean)"},
        {"WDB_TEST_PAIR_NO_DB_RULE", "0", "TEST ONLY, WDB_AFR_BACKEND=pair (round 12's negative control): 1 = a descriptor-buffer bind does NOT mark the list as holding a host-visible storage descriptor (kPcHvSet); the pair mock's side_both must then fail on afr_descbuf hv under WDB_PAIR_CONFLICT=owner (boolean)"},
        {"WDB_PAIR_DIAG_BUFCMP_MB", "64", "afr, WDB_AFR_BACKEND=pair: WDB_PAIR_DIAG_BUFCMP's bytes per scan and card in MiB (1-1024; each card gets its own staging buffer of this size)"},
        {"WDB_TEST_PAIR_KEEP_WAITS", "0", "TEST ONLY, WDB_AFR_BACKEND=pair: 1 = the shadow plan keeps every application wait as the application made it on every card's first batch (the negative control of the shadow timelines: the pair mock reports cross_wait); 0 (default) (boolean)"},
        {"WDB_TEST_PAIR_DROP_WAITS", "0", "TEST ONLY, WDB_AFR_BACKEND=pair: 1 = the shadow plan leaves the rewritten waits out (the negative control of the rewrite: the pair mock reports lost_wait); 0 (default) (boolean)"},
        {"WDB_TEST_PAIR_NO_OWED", "0", "TEST ONLY, WDB_AFR_BACKEND=pair, shadow off (the negative control of G2): 1 = round 1b's lean plan: a card an application batch does not reach gets none of its waits (no owed timeline wait, no waitOtherCard, no leading wait batch); the pair mock then reports lost_inherited; 0 (default) (boolean)"},
        {"WDB_TEST_PAIR_NO_RT_RULE", "0", "TEST ONLY, WDB_AFR_BACKEND=pair (the negative control of round 6's ray-tracing rule, M5-REVIEW F2): 1 = with WDB_PAIR_RT=1 a buffer-writing list may still run on one card (the conflict setting is kept, the size rule applies; the pair mock reports cf_single / rt_bufw_single) (boolean)"},
        {"WDB_TEST_PAIR_NO_ACCEL_HV_RULE", "0", "TEST ONLY, WDB_AFR_BACKEND=pair (the negative control of round 6's shared-memory structure rule, M5-REVIEW F4 / F9): 1 = a list that writes an acceleration structure, its scratch or a serialization into host-visible memory may run on both cards (the pair mock reports accel_shared) (boolean)"},
        {"WDB_TEST_PAIR_OFF_TO_A", "0", "TEST ONLY, WDB_AFR_BACKEND=pair (the negative control of round 6's fallback route, M5-REVIEW F1): 1 = after a fatal stop every batch goes to card A with its command buffers, as before round 6 (the pair mock reports as_stale under a one-card pattern) (boolean)"},
        {"WDB_TEST_PAIR_NO_ACCEL_RULE", "0", "TEST ONLY, WDB_AFR_BACKEND=pair (the negative control of round 5's acceleration-structure rule): 1 = a list that builds, updates or copies an acceleration structure is placed by its other classes, so it may run on one card (the pair mock reports accel_single) (boolean)"},
        {"WDB_TEST_PAIR_GHOST_DROP_SIDE", "0", "TEST ONLY, WDB_PAIR_DRY=3 (the negative control of ghost mode): 1 = a card-B command buffer that holds a query or a timestamp is dropped like any other (the mock's wait checker must fail: a wait for the query goes unanswered)"},
        {"WDB_TEST_PAIR_NO_TWIN", "0", "TEST ONLY, WDB_AFR_BACKEND=pair (the negative control of the twin): 1 = twins are recorded but never submitted, so an upload recorded in one card's frame never reaches the other card (the pair mock reports twin_missing; on the two cards the streamed-texture scene shows wrong pixels); 0 (default) (boolean)"},
        {"WDB_AFR_EXEC", "owner", "afr: owner (only a frame's owner executes its render work) | both (both devices execute everything, only the presented image alternates: no speed-up, for verification)"},
        {"WDB_AFR_HANDOVER", "host", "afr: how a frame rendered on B reaches A's swapchain: host (B copies to host memory, CPU copy, A uploads; the present waits for B)"},
        {"WDB_AFR_VERIFY", "0", "afr: with WDB_AFR_EXEC=both, 1 compares every frame handed over from B with A's own rendering of it (AFR_VERIFY lines; boolean)"},
        {"WDB_AFR_VERIFY_TOL", "auto", "afr: per-channel tolerance (0..255) of WDB_AFR_VERIFY; auto = 2 for a chaos pair (WDB_TEST_CHAOS with a mismatched B), 0 otherwise; with a tolerance a frame passes with at most 0.5 % of its pixels outside it, a one-colour frame only when exact"},
        {"WDB_TEST_AFR_MARK", "0", "testing: 1 stamps a 32x32 marker block into the top-left corner of every frame handed over from B (boolean)"},
        {"WDB_AFR_XFER", "on", "afr: on | off. With WDB_AFR_EXEC=owner the device that does not render a frame runs its xfer variant of the frame's command buffers (barriers, transfers, legacy render passes emptied, query state, labels); off is Stage 2a (it runs nothing of them)"},
        {"WDB_TEST_AFR_XFER_RECORD", "0", "testing: 1 records the xfer variants whenever WDB_MODE=afr, also with AFR off or WDB_AFR_EXEC=both (submitted only when an owner route selects them): measures their record cost (boolean)"},
        {"WDB_AFR_DEPTH", "", "afr: frames per swapchain the application's present may run ahead of the real present (deferred present; 0-3; default 2 with WDB_AFR_EXEC=owner, 0 with both; 0 = the blocking Stage 2a handover)"},
        {"WDB_TEST_AFR_MAX_IMAGES", "0", "testing: afr behaves as if the surface's maxImageCount were this (shrinks the depth; 0 = off)"},
        {"WDB_TEST_AFR_PT_DELAY_MS", "0", "testing: afr's present thread sleeps this long (0-1000 ms) before every real present"},
        {"WDB_TEST_AFR_PRESENT_RESULT", "", "testing: <frame>:<suboptimal|out_of_date|surface_lost>[,...] (up to 4): the result afr reports for that frame's real present when it succeeded"},
        {"WDB_AFR_TRANSPORT", "auto", "afr: the highest transport rung the device may use, for testing: auto | dmabuf | hostptr | memcpy (the rung is still the self-tested capability at or below it)"},
        {"WDB_TEST_XFER_HANDLE", "dma_buf", "testing: opaque_fd runs the dmabuf transport rung with OPAQUE_FD handles; only when A and B are the same physical device"},
        {"WDB_TEST_XFER_MEM", "cached", "testing: cached | wc: the memory the dmabuf transport rung exports (cached GTT, or write-combined as Mesa PRIME)"},
        {"WDB_TEST_XFER_FAIL", "", "testing: <dmabuf|hostptr|memcpy>:<n>: the n-th transport channel creation on that rung fails at its import step (self-test excluded)"},
        {"WDB_TEST_XFER_BENCH", "", "testing: WxH[,WxH...] (1-4): after the transport self-test, time every rung that passed (and memcpy) at these extents (AFR_XFER_BENCH lines)"},
        {"WDB_AFR_PACE_POLICY", "release", "afr: what the pacer evens under WDB_AFR_EXEC=owner: release (release times; B's copy-in follows the hold) | image (image-complete times: B's copy-in is submitted and waited for before the hold, A is held to the middle of B's image interval; for drivers whose queues are serialised; best with WDB_AFR_DEPTH=3)"},
        {"WDB_AFR_PHASE", "off", "afr: under WDB_AFR_EXEC=owner pattern ab, delay the start of one device's frames (at the application's acquire) so the two devices' images complete half a pair period apart: off | half | <1-999: per mille of the pair period>; only while the pacer is GPU-bound (ruling 51; a tuning knob)"},
        {"WDB_TEST_AFR_PHASE_MOVER", "early", "testing: which device WDB_AFR_PHASE delays: early (the one that completes too early after the other) | second (the one whose frame the application starts right after the other's present) | a | b | faster (the smaller service estimate)"},
        {"WDB_AFR_PHASE_MODE", "", "afr: how WDB_AFR_PHASE holds frame starts: shift | hold | space (every frame start, either device, held to the previous start + target x period x 15/16: start spacing); unset: WDB_TEST_AFR_PHASE_MODE, its earlier test name, else shift (ruling 59)"},
        {"WDB_TEST_AFR_PHASE_SITE", "acquire", "testing: where WDB_AFR_PHASE_MODE=space holds a frame start: acquire (the return of the application's acquire) | present (the return of its previous vkQueuePresentKHR; ruling 59)"},
        {"WDB_TEST_AFR_PHASE_SPACE_REF", "measured", "testing: the period WDB_AFR_PHASE_MODE=space spaces by: measured (the shorter of the measured pair period and the pacer's 2 I) | pacer (the pacer's 2 I; ruling 59)"},
        {"WDB_TEST_AFR_PHASE_MODE", "shift", "testing: the earlier name of WDB_AFR_PHASE_MODE (used when that is unset): how WDB_AFR_PHASE holds: shift (each correction at one frame start of the delayed device, then nothing until its effect is measured) | hold (the controlled delay at every frame start of the delayed device) | space (every frame start, either device, held to the previous start + target x period x 15/16)"},
        {"WDB_AFR_TRUE_DONE", "0", "afr: measurement only, under WDB_AFR_EXEC=owner: 1 stamps when each frame's work really completes on the device that rendered it (a fence of the layer's own on an empty submit at the start of the present call, one watcher thread per device; AFR_PACE td_* fields, DEBUG AFR_TDONE lines; docs/AFR.md 19.4); 0 off"},
        {"WDB_AFR_PT_POLL", "start", "afr (diagnostics): when the present thread looks at the fences of records queued behind the one it waits for: start (only when one needed polling as the wait began; the default) | always (every wait slice polls, so a record queued during the wait is seen within about 1 ms; it also feeds the pacer's A estimator, about 1.2-1.5 ms high: docs/AFR.md 19.4)"},
        {"WDB_AFR_PACE", "auto", "afr: frame pacing under WDB_AFR_EXEC=owner: auto (hold a ready frame up to one target interval to even out the frame times) | off (present every frame when ready; statistics still collected)"},
        {"WDB_AFR_PROFILE", "", "afr: path of a dependency profile (docs/stage2b/P6-depsync-audit.md section 4); with WDB_AFR_EXEC=owner its policy=transfer images are copied to the next frame's owner at each present. Unset: nothing is tracked or copied"},
        {"WDB_AFR_DEPSYNC", "auto", "afr: dependency synchronisation beyond the profile (default auto since ruling 54: without a profile a game's cross-frame images are synchronised; the default does nothing where nothing can be copied: exec=both, AFR off, mirror mode, no device B): off (a game with a complete profile or no history, for speed) | written (the recon runs, at WDB_AFR_REPORT=1 if unset, and an image is copied only when its owner wrote it since the other device's copy was made current) | auto (written, and without a profile every image render wrote is synchronised unless each later frame's first visible access to it was a full overwrite, together with what the recon sees read: the conservative rule, docs/AFR.md 17.6; AFR_DEP_AUTO lines)"},
        {"WDB_AFR_DEPSYNC_PRESENTED", "skip", "afr: WDB_AFR_DEPSYNC=auto and presented images (contents copied into, or drawn last before, a swapchain image in the frame that wrote them: DXGI back buffers): skip (not selected unless a later frame is seen reading them) | sync (selected as any other image)"},
        {"WDB_AFR_DEPSYNC_WAIT", "auto", "afr: how a dependency copy at a change of owner is waited for (rulings 57 and 67, docs/AFR.md 17.10, 17.18): auto (the default: gpu on a pair of two RADV devices (ruling 67a), cpu otherwise, one physical device used as both included) | cpu (inside the present call) | gpu (the present returns at once; the next frame's work on the receiving device waits for the copy on the GPU through a layer timeline semaphore; falls back to cpu where a device lacks timeline semaphores, with one WARN when gpu was asked)"},
        {"WDB_AFR_DEPSYNC_AT", "start", "afr: under the GPU-waited copy, where the copy-in lands on the receiving device (ruling 67, docs/AFR.md 17.18): start (the default: ahead of the next frame) | touch (held, and submitted just before the first application submit that may touch an image of the copy, at the latest at the next present)"},
        {"WDB_AFR_HISTORY", "sync", "afr: history images under exec=owner (ruling 66, docs/AFR.md 17.15): sync (the default: every image a later frame reads is copied to the next frame's owner) | own (an image both devices write in at least 3/4 of their own frames is copied once, then each device keeps the history it wrote itself, two frames old: no copy, the picture may shimmer, ghost or double on movement; images written less often are still copied). A profile line policy=own does the same for one image | own_pairs (ruling 68.10, docs/AFR.md 17.19: what own does, and a ping-pong pair - two images of one size and format written in alternate frames, each by one device only - is copied once, then after each of its frames a card copies the half it wrote into the other half on the same card: no copy between the cards, the picture is two interleaved accumulations, so moving objects may show double edges or shimmer and fine detail may flicker). A profile line policy=own_pair does the same for one half"},
        {"WDB_AFR_PROFILE_UNCERTAIN", "transfer", "afr: images a learned profile marks evidence=uncertain (ruling 64): transfer (the default: copied as needed images) | discard (left out, as policy=discard: followed by the audit, promoted if found different)"},
        {"WDB_AFR_LEARN", "0", "afr: the learning run (ruling 63, docs/AFR.md 17.14), with WDB_AFR_EXEC=both and WDB_AFR_VERIFY=1 on two devices that give bit-equal frames: 1 spoils each image the automatic selection would synchronise on device B (alone or in halving groups), compares B's frames with A's (every frame: the pattern becomes b), and writes a dependency profile for WDB_AFR_PROFILE (needed: policy=transfer, not needed: policy=discard); A's picture is shown when B's differs. 0 off"},
        {"WDB_AFR_LEARN_FRAMES", "30", "afr: WDB_AFR_LEARN: compared frames per trial (4-1000)"},
        {"WDB_AFR_LEARN_GROUP", "8", "afr: WDB_AFR_LEARN: candidates spoiled together in a first trial, halved when the frame changes (1-64; 1 = one at a time)"},
        {"WDB_AFR_LEARN_SETTLE", "6", "afr: WDB_AFR_LEARN: frames after a trial's repair (every candidate copied from A to B) before the next trial (2-1000)"},
        {"WDB_AFR_LEARN_BASELINE", "30", "afr: WDB_AFR_LEARN: compared frames with nothing spoiled before the first trial: the noise floor (4-10000)"},
        {"WDB_AFR_LEARN_REPEATS", "3", "afr: WDB_AFR_LEARN: an image a trial of its own judged uncertain is tried again this many times, each a control trial (nothing spoiled) then the image spoiled alone, WDB_AFR_LEARN_RETRY_FRAMES compared frames each, judged by comparing the two sets of frames; uncertain stays only when the repeats disagree (ruling 64; 0-9, 0 = no retries)"},
        {"WDB_AFR_LEARN_RETRY_FRAMES", "90", "afr: WDB_AFR_LEARN: compared frames of each retry's control and spoiled trial (8-2000)"},
        {"WDB_AFR_LEARN_LEVELS", "1", "afr: WDB_AFR_LEARN: 1 learns a needed image with several mip levels or array layers level by level (halving subsets spoiled; the profile line names the needed ones, need_mips= / need_layers=; ruling 65) | 0 whole images only"},
        {"WDB_AFR_LEARN_TILES", "1", "afr: WDB_AFR_LEARN: 1 measures, for each needed image, the share of 64x64 tiles of its base level that change between consecutive writes (A's copy read back on pairs of consecutive frames; AFR_LEARN_TABLE tiles_changed_pct=min/median/max; a measurement only, nothing is copied by tiles) | 0 off"},
        {"WDB_TEST_LEARN_NOISE", "", "testing: WDB_AFR_LEARN: <per mille>:<texels>: that share of compared frames that were equal count as differing in 1..<texels> texels by 1 (a noisy pair on lavapipe; the bench's retry cases)"},
        {"WDB_AFR_LEARN_OUT", "", "afr: WDB_AFR_LEARN: the profile file written (after each decided trial, when every candidate is decided, and at exit); unset: <WDB_LOG_DIR or .>/wdb-learned-<pid>.profile"},
        {"WDB_TEST_DSYNC_HOLD_MS", "0", "testing: WDB_AFR_DEPSYNC_WAIT=gpu: the helper thread sleeps this long before it waits for each copy-out (a late copy)"},
        {"WDB_AFR_XFER_PACK", "off", "afr: packed transfers between the devices (ruling 58, docs/AFR.md section 21; an experiment, lossless): off (the default: nothing changes) | raw (timestamps and AFR_XFER_PACK_STATS only, every transfer raw: the baseline) | drop (step 1: the alpha of an opaque presented image is not sent) | auto (step 1 plus the block coder, back to step 1 or raw when the image does not shrink)"},
        {"WDB_TEST_DSYNC_RING", "2", "testing: WDB_AFR_DEPSYNC_WAIT=gpu: overlapped copies in flight at once, 2 (default) | 3 | 4, with 1, 2, 2 transport slots per image and direction (the open item of ruling 57: back-pressure)"},
        {"WDB_TEST_OWN_PAIR_FAULT", "", "testing (ruling 68.10): skip (no same-card pair copy once a pair is own) | cross (a pair kept own is still synchronised across the cards): negative controls of the own-pairs picture check"},
        {"WDB_TEST_DSYNC_FAIL", "0", "testing: WDB_AFR_DEPSYNC_WAIT=gpu: the n-th overlapped copy (from 1) fails at its host step (AFR_DEP_FAIL, AFR off); throw:<n>, the helper throws inside that copy's job (AFR_DEP_FAIL step=helper_exception)"},
        {"WDB_TEST_DEPSYNC_RULE", "auto", "testing: the automatic selection's rule: auto (= exact since ruling 56) | exact | conservative | reads (only images the recon sees read: the benches' negative control)"},
        {"WDB_TEST_AFR_BREAK", "off", "testing: a deliberate ordering fault for the validation benches: off | copyin_no_wait | write_after_present | present_no_acquire_wait"},
        {"WDB_AFR_AUDIT", "0", "afr: dependency audit every n-th frame (docs/AFR.md section 18): under WDB_AFR_EXEC=owner that frame runs on both devices and every candidate image is read back and compared between A and B; 0 = off"},
        {"WDB_AFR_AUDIT_SCOPE", "written", "afr: audit set: written (every candidate image) or profile (only images a WDB_AFR_PROFILE rule matched)"},
        {"WDB_AFR_AUDIT_MAX_MB", "256", "afr: readback memory the audit's own channels may take per device (MiB)"},
        {"WDB_AFR_AUDIT_DELTA", "0", "afr: audit tolerance per component (8-bit: integer steps; 16/32-bit float: ULPs; other formats: per byte)"},
        {"WDB_AFR_AUDIT_PPM", "0", "afr: audit tolerance: differing texels per million texels of an image"},
        {"WDB_AFR_AUDIT_BUF_MB", "64", "afr: audit, ruling 60: the buffers written through storage buffer descriptors in device-local memory are compared too, the largest first, at most 16 of them and this many MiB per audit (0: no buffer is compared)"},
        {"WDB_AFR_SCREEN", "0", "mirror / afr / recon: screen timing (measurement only): 1 chains a present id onto every real present and times each frame's arrival on screen (VK_KHR_present_id + present_wait; AFR_SCREEN lines); 0 off"},
        {"WDB_TEST_SCREEN_WAIT_US", "20000", "TEST ONLY (screen timing): one vkWaitForPresentKHR call's bound in microseconds (100-1000000); a short bound makes Mesa's misreported deadline under FIFO frequent (AFR.md 19)"},
        {"WDB_AFR_REPORT", "0", "mirror / afr: dependency recon (observe only): 0 off | 1 AFR_DEP per frame, totals and the top table | 2 also AFR_DEP_RES detail lines"},
        {"WDB_AFR_REPORT_TOP", "24", "dependency recon: rows of the AFR_DEP_TOP table (1-256)"},
        {"WDB_AFR_REPORT_PERIOD_S", "60", "dependency recon: seconds between periodic AFR_DEP_TOTAL / AFR_DEP_TOP (0 = only at device destroy)"},
        {"WDB_AFR_REPORT_BUFFERS", "1", "dependency recon: 0 tracks images only (if buffer tracking costs too much on a title)"},
        {"WDB_AFR_RESULTS", "auto", "afr: auto | off. auto (with WDB_AFR_EXEC=owner, AFR on and WDB_AFR_XFER=on): query results and readback bytes come from the device that ran the work, so command buffers with covered queries or readback copies run on their frame's owner only; off is Stage 2a (they run on both devices)"},
        {"WDB_AFR_BUFWRITE", "both", "afr: both | owner. both (with WDB_AFR_EXEC=owner): a command buffer whose work can write a buffer on the GPU in a way the owner route does not replicate (a draw or dispatch whose pipeline may write a storage buffer, could not be reflected or stores through a device address; image-to-buffer copies, query result copies and buffer markers into non-readback buffers; transform feedback) runs on both devices, so GPU-kept buffer state stays equal (docs/AFR.md 5.4); owner: such work runs on the frame's owner only (faster, wrong for GPU simulations)"},
        {"WDB_AFR_TS", "both", "afr: both | raw. both: command buffers with timestamp writes run on both devices; raw: timestamp pools are covered like occlusion pools and answered from the executing device's own clock, untranslated (measurement only)"},
        {"WDB_TEST_AFR_RB_LATE", "0", "testing: 1 delivers readback bytes from B only where the application proves the work finished (fence / semaphore / idle waits), never at the present or a poll (boolean)"},
        {"WDB_TEST_AFR_RING", "0", "testing: caps the device's readback record ring at this many records (0 = the default 256)"},
        {"WDB_TEST_PACE_FORCE", "0", "testing: 1 makes the pacer treat the pair as GPU-bound always, so lavapipe meters (boolean; never in a kit run)"},
        {"WDB_SPARSE", "mirror", "mirror / afr: mirror | hide. mirror: when devices A and B report the same sparse features, properties and per-format sparse properties (always on one card), sparse resources are shown to the application and every vkQueueBindSparse is carried out on both devices with each device's own memory (ruling 61; MIRROR_SPARSE); hide: sparse stays hidden (the behaviour before ruling 61; Direct3D 12 games then cannot reach feature level 12_0)"},
        {"WDB_TEST_SPARSE_B_SKIP", "0", "TEST ONLY (ruling 61, the benches' negative control): 1 sends device B the semaphores and the fence of every vkQueueBindSparse but none of its binds, as if binds were owner-only (boolean; never in a kit run)"},
        {"WDB_CACHED_SRC", "auto", "mirror / afr: auto | off. auto (whenever B executes work): the bytes A's transfer commands read from CPU-written readback-class (HOST_CACHED) memory are copied from A's mapping to B's at every submit (Stage 2b P10, D3D11 STAGING uploads); off: B's copy of that memory stays stale"},
        {"WDB_TEST_AFR_COPYIN_FAIL", "0", "testing: 1 makes the present thread's copy-in of every B frame fail to record, so ruling 28's deferred fallback (the stale barrier) runs (bench 17.5; boolean)"},
        {"WDB_TEST_AFR_STALE_OFF", "0", "testing: 1 skips the layer's transition of a frame A did not render to PRESENT_SRC_KHR before its present (the bench's negative control for ruling 28; boolean)"},
        {"WDB_AFR_LATENCY", "off", "afr: frame-start gate under exec=owner: off | low (the next frame's first submit finds 1/4 frame of its card's work queued) | ultra (1/16 frame); trades frame-rate headroom for younger frames. Acts only where WDB_AFR_LATENCY_SITE allows"},
        {"WDB_AFR_PRESENT_QUEUE", "auto", "afr: where the deferred present's copy-in and real present run on A: auto (own once the present probe has confirmed it on the real machine; app until then) | app (the application's present queue) | own (a queue of another family the layer takes at device creation; falls back to app with one WARN when there is none)"},
        {"WDB_TEST_AFR_OWN_SAME_FAMILY", "0", "testing: 1 lets WDB_AFR_PRESENT_QUEUE=own take a queue of the application's present family (a second queue when the driver has one, else the application's own queue, shared): the lavapipe bench's stand-in for the own queue (boolean; never in a kit run)"},
        {"WDB_AFR_LATENCY_SITE", "auto", "afr: where the frame-start gate acts: auto (the token site when the frame-end detection is confident: one frame-end timeline, waited on with rising values by a thread that does not present; nothing otherwise) | present (the application's present return; only for games that start frames on the presenting thread) | token (the application's wait on the detected frame-end timeline, whichever thread waits) | none"},
        {"WDB_DIRTY", "auto",
         "mirror: dirty-page tracking of shadowed host-visible memory: auto (uffd_async, uffd_sync, fullcopy) | uffd_async | uffd_sync | fullcopy | soft_dirty (explicit only: it can lose writes)"},
        {"WDB_BUDGET_PCT", "",
         "mirror: percentage of the heap sizes / memory budget shown to the application (1-100; default 50 when A and B are one physical device, else 100); "
         "recon: the same scaling, only when set"},
        {"WDB_BUDGET_PCT_HOST", "",
         "mirror: the same percentage for heaps that are not DEVICE_LOCAL (1-100; default: WDB_BUDGET_PCT on one physical device; "
         "on two cards the lower of WDB_BUDGET_PCT and 50, since both cards draw on one system RAM)"},
        {"WDB_TEST_MEM", "",
         "testing: comma list: shadow_cached (shadow HOST_CACHED types too; copied as non-coherent) | refuse (every upload type is refused: A mapped directly, B stale) | no_shared (never the dmabuf / hostptr rung) | noncoherent (copy shadowed memory as if it were non-coherent, and show those types without HOST_COHERENT so the application flushes/invalidates) | verify (compare the shadow with A and B after every pass) | hostptr | dmabuf (use that host rung wherever its probe passed) | dirty_init (A and B start as 0xA5 garbage before a shadow is initialised) | shadow (the shadow rung: shadow host memory even when B only records, and never the dmabuf / hostptr rung, as no_shared) | no_probe (skip the hostptr and dmabuf probes: reported as skipped, so the host rung is shadow, or direct_a when B only records) | no_gpu_readback (ruling 60: GPU-written shadowed upload memory is not reclassified, so the CPU never sees the GPU's bytes: REALAPPS U3's negative control: no GPU write into shadowed upload memory is ever merged) | d3d_upload_rule / no_d3d_upload_rule (review F3: apply D3D12's upload rule, an upload buffer without TRANSFER_DST is never GPU-written, to any engine / to none; by default it applies to vkd3d-proton only). Items are whole tokens"},
        {"WDB_HIDE_REBAR", "0", "mirror: 1 hides HOST_VISIBLE on device-local (ReBAR) memory types (boolean)"},
        {"WDB_VSYNC", "app", "mirror and afr: the swapchain's present mode (ruling 55): app (the game's own, untouched) | off (IMMEDIATE, else MAILBOX if the surface does not offer it, else the game's with one WARN; no frame-rate cap, may tear) | on (FIFO: capped at the display's refresh rate); MIRROR_VSYNC line per swapchain; not applied in recon mode"},
        {"WDB_TEST_B_STALL", "0", "testing: 1 makes device B's next submit stall; handover stalls the first AFR handover copy-out on B instead; after_present:<frame> stalls the first application B submit once afr's present thread runs and that frame was reached"},
        {"WDB_TEST_B_ABANDON", "0", "testing: device B abandoned at teardown on purpose. 1: a B out of use at vkDestroyDevice is abandoned without the idle wait; hold: B never goes idle (no WDB_TEST_B_STALL stall is released, and a B still in use at vkDestroyDevice gets a stall on every queue first), so the bounded waits time out and B is abandoned"},
        {"WDB_TEST_B_CORRUPT", "0", "testing: with WDB_VERIFY=1, flips one byte of B's copy to prove VERIFY_MISMATCH fires (boolean)"},
        {"WDB_VERIFY_SAMPLE", "64", "verification: pages of shadow memory compared per check (1-256)"},
        {"WDB_HUD", "",
         "HUD (docs/HUD.md): unset/0 = off | log (HUD_STATS / HUD_LAYER log lines only) | 1/compact | full (drawn overlay: HUD-2; until then as log)"},
        {"WDB_HUD_POS", "top-right", "HUD position: top-right | top-left | bottom-left | bottom-right | x,y (pixels)"},
        {"WDB_HUD_SCALE", "auto", "HUD scale: auto | 1-4"},
        {"WDB_HUD_PERIOD_MS", "500", "HUD sampling period in ms (100-5000); HUD_* log lines at most once a second"},
        {"WDB_TEST_SYSFS_ROOT", "", "testing: HUD reads <root>/bus/pci/devices/<bdf>/ instead of /sys/..."},
        {"WDB_TEST_HUD_BDF", "", "testing: HUD PCI address of a device without PCI bus info: A=0000:03:00.0,B=0000:0a:00.0"},
        {"WDB_RECON_CMDS", "", "recon: 1 traces every vkCmd* inside the WDB_RECON_FRAMES window (boolean)"},
        {"WDB_RECON_FRAMES", "", "recon: frame range to capture, a-b inclusive"},
        {"WDB_RECON_CMDBUF", "interesting", "recon: CMDBUF lines: interesting | all | off"},
        {"WDB_RECON_SUBMIT_FRAMES", "1200",
         "recon: per-submit SUBMIT/BATCH lines only for the first N frames (and the WDB_RECON_FRAMES window)"},
        {"WDB_HOSTSHARE", "", "host-visible shared memory selection"},
        {"WDB_LOG", "", "full log file path (overrides WDB_LOG_DIR)"},
        {"WDB_LOG_DIR", "", "run directory for log files (default $HOME/wdb-logs/<timestamp>/)"},
        {"WDB_LOG_LEVEL", "info", "error | warn | info | debug | trace"},
        {"WDB_LOG_MAX_MB", "1024", "log file size cap in MiB (0 = unlimited); at the cap only STATS (and HUD_STATS / HUD_LAYER) lines continue"},
        {"WDB_CONFIG", "",
         "path of a key=value config file (environment wins); read only when a regular file owned by root or the user, not group/other writable, at most 64 KiB, and (outside $HOME) in a directory owned by root or the user, not group/other writable; "
         "inside a user namespace an owner shown as the overflow uid is accepted, but such a file sets only the knobs meat3 writes"},
    };
    return k;
}

std::string trim(const std::string& s) {
    size_t b = 0, e = s.size();
    while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return s.substr(b, e - b);
}

std::optional<bool> parse_bool(const std::string& s) {
    std::string t = lower(trim(s));
    if (t == "1" || t == "true" || t == "yes" || t == "on") return true;
    if (t == "0" || t == "false" || t == "no" || t == "off") return false;
    return std::nullopt;
}

std::vector<std::string> split_list(const std::string& s) {
    std::vector<std::string> out;
    size_t i = 0;
    while (i <= s.size()) {
        size_t j = s.find(',', i);
        if (j == std::string::npos) j = s.size();
        std::string item = trim(s.substr(i, j - i));
        if (!item.empty()) out.push_back(std::move(item));
        i = j + 1;
    }
    return out;
}

namespace {

// One "[...]" header line (trimmed, comment stripped). Global: "[all]"; Process: "[process <names>]" with a comma list as
// WDB_PROCESS takes; anything else is an Error.
struct Section {
    enum Kind { Global, Process, Error } kind = Error;
    std::vector<std::string> names;
    std::string why;
};

Section parse_section(const std::string& line) {
    Section s;
    if (line.size() < 2 || line.back() != ']') {
        s.why = "a section header must end with ']'";
        return s;
    }
    const std::string inner = trim(line.substr(1, line.size() - 2));
    size_t sp = 0;
    while (sp < inner.size() && !std::isspace(static_cast<unsigned char>(inner[sp]))) ++sp;
    const std::string word = lower(inner.substr(0, sp));
    const std::string rest = trim(inner.substr(sp));
    if (word == "all" && rest.empty()) {
        s.kind = Section::Global;
    } else if (word == "process") {
        s.names = split_list(rest);
        if (s.names.empty()) s.why = "[process] names no process";
        else s.kind = Section::Process;
    } else {
        s.why = "unknown section '" + inner.substr(0, 64) + "' (expected [process <names>] or [all])";
    }
    return s;
}

}  // namespace

Config Config::build(const std::vector<std::string>& env, const std::string& file_text, const ProcessIdentity& who) {
    Config c;
    // File: key=value lines, '#' starts a comment (whole line or trailing), whitespace trimmed. Section headers scope the
    // lines after them: "[process <names>]" lines apply only in a process those names match (as WDB_PROCESS matches),
    // "[all]" returns to the global block, and a bad header is reported and its block (up to the next good header)
    // ignored. The lines of a block that does not match are still checked, so a typo shows in every game's log.
    enum class Block { Global, Match, NoMatch, Error } block = Block::Global;
    size_t pos = 0;
    int lineno = 0;
    while (pos <= file_text.size()) {
        size_t nl = file_text.find('\n', pos);
        if (nl == std::string::npos) nl = file_text.size();
        std::string line = file_text.substr(pos, nl - pos);
        pos = nl + 1;
        ++lineno;
        size_t hash = line.find('#');
        if (hash != std::string::npos) line.erase(hash);
        line = trim(line);
        if (line.empty()) continue;
        if (is_section_line(line)) {
            const Section sec = parse_section(line);
            if (sec.kind == Section::Error) {
                c.warnings_.push_back("config file line " + std::to_string(lineno) + ": " + sec.why + "; ignoring the lines up to the next section");
                block = Block::Error;
            } else if (sec.kind == Section::Global) {
                block = Block::Global;
            } else {
                const FilterDecision d = evaluate_filter(sec.names, who.exe, who.argv);
                block = d.active && !d.matched.empty() ? Block::Match : Block::NoMatch;
                if (block == Block::Match) {
                    std::string names;
                    for (const std::string& n : sec.names) names += (names.empty() ? "" : ",") + n;
                    c.matched_.push_back("[process " + names + "] (line " + std::to_string(lineno) + ", matched '" + path_basename(d.matched) + "')");
                }
            }
            continue;
        }
        if (block == Block::Error) continue;
        size_t eq = line.find('=');
        if (eq == std::string::npos) {
            c.warnings_.push_back("config file line " + std::to_string(lineno) + ": expected key=value");
            continue;
        }
        std::string key = trim(line.substr(0, eq));
        std::string val = trim(line.substr(eq + 1));
        if (key.compare(0, 4, "WDB_") != 0) {
            c.warnings_.push_back("config file line " + std::to_string(lineno) + ": ignoring non-WDB_ key " + key);
            continue;
        }
        if (!is_known(key)) c.warnings_.push_back("unknown config key " + key + " in config file");
        // later entries win (find() scans backwards)
        if (block == Block::Global) c.file_.emplace_back(key, val);
        else if (block == Block::Match) c.proc_.emplace_back(key, val);
    }
    for (const std::string& kv : env) {
        if (kv.compare(0, 4, "WDB_") != 0) continue;
        size_t eq = kv.find('=');
        if (eq == std::string::npos) continue;
        std::string key = kv.substr(0, eq);
        if (!is_known(key) && !is_test_side(key)) c.warnings_.push_back("unknown environment variable " + key);
        c.env_.emplace_back(key, kv.substr(eq + 1));
    }
    return c;
}

ProcessIdentity self_identity() { return {read_self_exe(), read_self_argv()}; }

Config Config::from_process() {
    std::vector<std::string> env;
    for (char** e = environ; e && *e; ++e) env.emplace_back(*e);
    std::string file_text, file_warning, file_note;
    for (const std::string& kv : env) {
        if (kv.compare(0, 11, "WDB_CONFIG=") != 0) continue;
        std::string path = kv.substr(11);
        if (path.empty()) break;
        std::string why;
        bool via_unmapped = false;
        std::vector<std::string> ignored;
        if (!read_config_file(path, config_process(), &file_text, &why, &via_unmapped, &ignored)) {
            file_text.clear();
            file_warning = "WDB_CONFIG file '" + path + "' " + why + "; using the environment only";
        } else if (via_unmapped) {
            file_note = "WDB_CONFIG file '" + path +
                        "' accepted: its owner is not visible in this user namespace (root or another user outside the container); "
                        "only the knobs meat3 writes apply from it";
            if (!ignored.empty()) {
                std::string names;
                for (const std::string& n : ignored) names += (names.empty() ? "" : ", ") + n;
                file_warning = "WDB_CONFIG file '" + path + "': ignoring " + names +
                               " (its owner is not visible in this user namespace, so it may set only the knobs meat3 writes)";
            }
        }
        break;
    }
    Config c = build(env, file_text, file_text.empty() ? ProcessIdentity{} : self_identity());
    if (!file_warning.empty()) c.warnings_.push_back(file_warning);
    if (!file_note.empty()) c.notes_.push_back(file_note);
    return c;
}

const std::string* Config::find(const std::string& name, Source* src) const {
    for (size_t i = env_.size(); i-- > 0;) {
        if (env_[i].first == name) {
            if (src) *src = Source::Env;
            return &env_[i].second;
        }
    }
    for (size_t i = proc_.size(); i-- > 0;) {
        if (proc_[i].first == name) {
            if (src) *src = Source::Process;
            return &proc_[i].second;
        }
    }
    for (size_t i = file_.size(); i-- > 0;) {
        if (file_[i].first == name) {
            if (src) *src = Source::File;
            return &file_[i].second;
        }
    }
    return nullptr;
}

bool Config::is_set(const std::string& name) const { return find(name, nullptr) != nullptr; }

Source Config::source(const std::string& name) const {
    Source s = Source::Default;
    find(name, &s);
    return s;
}

std::string Config::get_string(const std::string& name) const {
    if (const std::string* v = find(name, nullptr)) return *v;
    const Knob* k = find_knob(name);
    return k ? k->def : "";
}

bool Config::get_bool(const std::string& name, bool fallback) const {
    std::optional<bool> b = parse_bool(get_string(name));
    return b ? *b : fallback;
}

std::optional<int64_t> Config::get_int(const std::string& name) const {
    std::string s = trim(get_string(name));
    if (s.empty()) return std::nullopt;
    errno = 0;
    char* end = nullptr;
    long long v = std::strtoll(s.c_str(), &end, 0);
    if (errno != 0 || end == s.c_str() || *end != '\0') return std::nullopt;
    return static_cast<int64_t>(v);
}

std::vector<std::string> Config::get_list(const std::string& name) const { return split_list(get_string(name)); }

std::optional<FrameRange> Config::get_range(const std::string& name) const {
    std::string s = trim(get_string(name));
    if (s.empty()) return std::nullopt;
    FrameRange r;
    size_t dash = s.find('-');
    if (dash == std::string::npos) {
        if (!parse_u64(s, &r.first)) return std::nullopt;
        r.last = r.first;
    } else if (!parse_u64(trim(s.substr(0, dash)), &r.first) || !parse_u64(trim(s.substr(dash + 1)), &r.last)) {
        return std::nullopt;
    }
    if (r.first > r.last) return std::nullopt;
    return r;
}

std::vector<std::string> Config::effective_lines() const {
    std::vector<std::string> out;
    for (const Knob& k : known_knobs()) {
        const char* src = "default";
        switch (source(k.name)) {
            case Source::Env: src = "env"; break;
            case Source::File: src = "file"; break;
            case Source::Process: src = "process"; break;
            case Source::Default: break;
        }
        out.push_back(std::string(k.name) + "=" + get_string(k.name) + " (" + src + ")");
    }
    return out;
}

void Config::log_summary() const {
    for (const std::string& w : warnings_) WDB_LOG_WARN("config: %s", w.c_str());
    for (const std::string& n : notes_) WDB_LOG_INFO("config: %s", n.c_str());
    for (const std::string& m : matched_) WDB_LOG_INFO("config: process block %s applies", m.c_str());
    for (const std::string& l : effective_lines()) WDB_LOG_INFO("config: %s", l.c_str());
}

// ---- WDB_CONFIG file trust ----------------------------------------------------------------------------------------

namespace {

bool owner_ok(uint32_t owner, const ConfigFileFacts& f, bool* via_unmapped) {
    if (owner == 0 || owner == f.uid) return true;
    if (f.unmapped_owner_ok && owner == f.unmapped_uid) {
        *via_unmapped = true;
        return true;
    }
    return false;
}

constexpr uint32_t kGroupOtherWrite = S_IWGRP | S_IWOTH;

// `dir` is `home` or below it (both canonical, absolute). A home of "/" or "" puts nothing under it.
bool path_under(const std::string& dir, const std::string& home) {
    if (home.empty() || home == "/") return false;
    return dir == home || (dir.size() > home.size() && dir.compare(0, home.size(), home) == 0 && dir[home.size()] == '/');
}

std::string canonical(const std::string& p) {
    if (p.empty()) return std::string();
    char* r = ::realpath(p.c_str(), nullptr);
    if (!r) return std::string();
    std::string out(r);
    std::free(r);
    return out;
}

// A small /proc file, or "" when it cannot be read.
std::string read_small(const char* path) {
    std::string out;
    const int fd = ::open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return out;
    char buf[1024];
    for (;;) {
        const ssize_t n = ::read(fd, buf, sizeof buf);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0 || out.size() > 16384) break;
        out.append(buf, static_cast<size_t>(n));
    }
    ::close(fd);
    return out;
}

std::string mode_text(uint32_t mode) {
    char b[16];
    std::snprintf(b, sizeof b, "%04o", mode & 07777u);
    return b;
}

}  // namespace

ConfigTrust config_file_trust(const ConfigFileFacts& f) {
    ConfigTrust t;
    bool via = false;
    if (!S_ISREG(f.file_mode)) t.refusal = ConfigRefusal::NotRegular;
    else if (!owner_ok(f.file_uid, f, &via)) t.refusal = ConfigRefusal::FileOwner;
    else if (f.file_mode & kGroupOtherWrite) t.refusal = ConfigRefusal::FileMode;
    else if (!f.under_home && !owner_ok(f.dir_uid, f, &via)) t.refusal = ConfigRefusal::DirOwner;
    else if (!f.under_home && (f.dir_mode & kGroupOtherWrite)) t.refusal = ConfigRefusal::DirMode;
    t.via_unmapped = t.refusal == ConfigRefusal::None && via;
    return t;
}

ConfigProcess config_process() {
    ConfigProcess p;
    if (const char* h = std::getenv("HOME")) p.home = h;
    p.uid = static_cast<uint32_t>(::geteuid());
    // /proc/self/uid_map: "inside outside count" per line; the initial namespace maps everything ("0 0 4294967295").
    // Root is unmapped when no line's outside range holds uid 0. Not Linux, or unreadable: nothing is unmapped.
    const std::string map = read_small("/proc/self/uid_map");
    if (!map.empty()) {
        bool root_mapped = false;
        size_t pos = 0;
        while (pos < map.size()) {
            size_t nl = map.find('\n', pos);
            if (nl == std::string::npos) nl = map.size();
            unsigned long long in = 0, out = 0, count = 0;
            if (std::sscanf(map.substr(pos, nl - pos).c_str(), "%llu %llu %llu", &in, &out, &count) == 3 && out == 0 && count > 0)
                root_mapped = true;
            pos = nl + 1;
        }
        p.unmapped_owner_ok = !root_mapped;
        const std::string ov = trim(read_small("/proc/sys/kernel/overflowuid"));
        uint64_t v = 0;
        if (parse_u64(ov, &v) && v <= UINT32_MAX) p.unmapped_uid = static_cast<uint32_t>(v);
    }
    return p;
}

bool unmapped_file_may_set(const std::string& name) {
    // BEGIN unmapped-file knobs (tests/test_baconator.py: meat3/core/baconator.py OWN_KNOBS without WDB_ENABLE,
    // WDB_DISABLE and WDB_CONFIG, plus EXTRA_KNOBS). Never WDB_LOG, WDB_LOG_DIR, WDB_LOG_MAX_MB, WDB_TEST_SYSFS_ROOT.
    static const char* const kKnobs[] = {
        "WDB_MODE", "WDB_GPU_A", "WDB_GPU_B", "WDB_AFR_PATTERN", "WDB_AFR_EXEC", "WDB_HUD", "WDB_HUD_POS", "WDB_PROCESS",
        "WDB_TEST_SAME_DEVICE", "WDB_TEST_B_EXEC", "WDB_LOG_LEVEL",
        "WDB_HIDE", "WDB_PROBE", "WDB_VERIFY", "WDB_RECON", "WDB_MIRROR_STRICT", "WDB_WAIT_LIMIT_MS", "WDB_B_LAG_MS",
        "WDB_B_FAIL", "WDB_AFR_HANDOVER", "WDB_AFR_VERIFY", "WDB_DIRTY", "WDB_BUDGET_PCT", "WDB_HIDE_REBAR",
        "WDB_VERIFY_SAMPLE", "WDB_HUD_SCALE", "WDB_HUD_PERIOD_MS", "WDB_RECON_CMDS", "WDB_RECON_FRAMES", "WDB_RECON_CMDBUF",
        "WDB_RECON_SUBMIT_FRAMES", "WDB_HOSTSHARE",
        "WDB_AFR_DEPTH", "WDB_AFR_PACE", "WDB_AFR_PACE_POLICY", "WDB_AFR_LATENCY", "WDB_AFR_LATENCY_SITE", "WDB_AFR_PRESENT_QUEUE",
        "WDB_AFR_REPORT", "WDB_AFR_TRANSPORT", "WDB_AFR_XFER",
        "WDB_AFR_DEPSYNC", "WDB_AFR_AUDIT", "WDB_AFR_BUFWRITE",
        "WDB_VSYNC",  // ruling 55
        "WDB_AFR_HISTORY",  // ruling 66
        // A path, written by meat3 only (OWN_KNOBS, never through `extra`): the root-owned wdb-dep-<hash>.txt next to wdb.conf.
        "WDB_AFR_PROFILE",
        "WDB_LIVE",
        // Measurement only (docs/AFR.md section 19): meat3 offers it through `extra`.
        "WDB_AFR_SCREEN",
        "WDB_SPARSE",  // ruling 61: mirror | hide, through `extra`
    };
    // END unmapped-file knobs
    for (const char* k : kKnobs) {
        if (name == k) return true;
    }
    return false;
}

std::string keep_unmapped_knobs(const std::string& text, std::vector<std::string>* ignored) {
    std::string out;
    size_t pos = 0;
    while (pos <= text.size()) {
        size_t nl = text.find('\n', pos);
        if (nl == std::string::npos) nl = text.size();
        const std::string raw = text.substr(pos, nl - pos);
        pos = nl + 1;
        // As Config::build: '#' starts a comment, then trim, then key = trimmed text before the first '='.
        std::string line = raw.substr(0, raw.find('#'));
        line = trim(line);
        if (line.empty()) continue;
        if (is_section_line(line)) {  // scoping only: the allowlist below applies inside every block
            out += raw;
            out += '\n';
            continue;
        }
        const size_t eq = line.find('=');
        const std::string key = eq == std::string::npos ? std::string() : trim(line.substr(0, eq));
        if (eq != std::string::npos && unmapped_file_may_set(key)) {
            out += raw;
            out += '\n';
            continue;
        }
        if (ignored) {
            const std::string name = key.empty() ? "a line that is not key=value" : key;
            bool seen = false;
            for (const std::string& n : *ignored) seen = seen || n == name;
            if (!seen) ignored->push_back(name);
        }
    }
    return out;
}

bool read_config_file(const std::string& path, const ConfigProcess& p, std::string* text, std::string* why, bool* via_unmapped,
                      std::vector<std::string>* ignored) {
    text->clear();
    if (via_unmapped) *via_unmapped = false;
    if (ignored) ignored->clear();
    const size_t slash = path.rfind('/');
    const std::string dir = slash == std::string::npos ? "." : (slash == 0 ? "/" : path.substr(0, slash));
    const std::string base = slash == std::string::npos ? path : path.substr(slash + 1);
    if (base.empty() || base == "." || base == "..") {
        *why = "refused: not a regular file";
        return false;
    }
    // The directory first: the file is then opened relative to the very directory whose owner and mode are checked.
    const std::string rdir = canonical(dir);
    if (rdir.empty()) {
        *why = std::string("cannot be read: ") + std::strerror(errno);
        return false;
    }
    const int dfd = ::open(rdir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd < 0) {
        *why = std::string("cannot be read: ") + std::strerror(errno);
        return false;
    }
    // O_NONBLOCK: a FIFO planted at the path must not block the game here (it is refused below as not a regular file).
    const int fd = ::openat(dfd, base.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK | O_NOCTTY);
    if (fd < 0) {
        const int e = errno;
        ::close(dfd);
        *why = e == ELOOP ? std::string("refused: it is a symbolic link") : std::string("cannot be read: ") + std::strerror(e);
        return false;
    }
    struct stat fs{}, ds{};
    const bool stat_ok = ::fstat(fd, &fs) == 0 && ::fstat(dfd, &ds) == 0;
    ::close(dfd);
    if (!stat_ok) {
        const int e = errno;
        ::close(fd);
        *why = std::string("cannot be read: ") + std::strerror(e);
        return false;
    }
    ConfigFileFacts f;
    f.file_mode = static_cast<uint32_t>(fs.st_mode);
    f.file_uid = static_cast<uint32_t>(fs.st_uid);
    f.dir_mode = static_cast<uint32_t>(ds.st_mode);
    f.dir_uid = static_cast<uint32_t>(ds.st_uid);
    f.uid = p.uid;
    f.under_home = path_under(rdir, canonical(p.home));
    f.unmapped_owner_ok = p.unmapped_owner_ok;
    f.unmapped_uid = p.unmapped_uid;
    const ConfigTrust t = config_file_trust(f);
    const std::string users = "root or uid " + std::to_string(p.uid);
    switch (t.refusal) {
        case ConfigRefusal::None: break;
        case ConfigRefusal::NotRegular: *why = "refused: not a regular file"; break;
        case ConfigRefusal::FileOwner: *why = "refused: owned by uid " + std::to_string(f.file_uid) + ", not " + users; break;
        case ConfigRefusal::FileMode: *why = "refused: writable by group or others (mode " + mode_text(f.file_mode) + ")"; break;
        case ConfigRefusal::DirOwner:
            *why = "refused: its directory " + rdir + " is owned by uid " + std::to_string(f.dir_uid) + ", not " + users;
            break;
        case ConfigRefusal::DirMode:
            *why = "refused: its directory " + rdir + " is writable by group or others (mode " + mode_text(f.dir_mode) + ")";
            break;
    }
    if (t.refusal == ConfigRefusal::None && fs.st_size > static_cast<off_t>(kConfigFileMax))
        *why = "refused: larger than " + std::to_string(kConfigFileMax / 1024) + " KiB";
    if (t.refusal != ConfigRefusal::None || fs.st_size > static_cast<off_t>(kConfigFileMax)) {
        ::close(fd);
        return false;
    }
    // At most kConfigFileMax bytes, whatever the file grows to after the fstat.
    char buf[4096];
    for (;;) {
        const ssize_t n = ::read(fd, buf, sizeof buf);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) {
            const int e = errno;
            ::close(fd);
            text->clear();
            *why = std::string("cannot be read: ") + std::strerror(e);
            return false;
        }
        if (n == 0) break;
        text->append(buf, static_cast<size_t>(n));
        if (text->size() > kConfigFileMax) {
            ::close(fd);
            text->clear();
            *why = "refused: larger than " + std::to_string(kConfigFileMax / 1024) + " KiB";
            return false;
        }
    }
    ::close(fd);
    if (t.via_unmapped) *text = keep_unmapped_knobs(*text, ignored);
    if (via_unmapped) *via_unmapped = t.via_unmapped;
    return true;
}

}  // namespace wdb
