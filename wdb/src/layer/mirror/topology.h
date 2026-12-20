// Mirror mode: how device B relates to device A, and what that allows.
// Line formats: docs/MIRROR_LOG_FORMAT.md.
//
// Topology {TwoCard | SameIso | SameShared}: two physical devices; one physical device in two separate
// GPU virtual-address spaces; one physical device in one shared address space.
//
// Isolation is detected at run time with three independent probes whose results are all logged:
//   1. BDA capture/replay: allocate a capture/replay block on A, take its opaque address, allocate on B at
//      that address. Success => separate VM; VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS => shared VM.
//      VK_ERROR_OUT_OF_DEVICE_MEMORY (NVIDIA: the range is taken) is confirmed by freeing A's block and replaying again:
//      success at A's address => shared VM (replay_confirm_verdict). That collision makes NVIDIA's kernel module log one
//      "VA Space alloc failed" line, so a verdict reached this way is kept for the process (same A and B device UUIDs) and later
//      devices reuse it instead of colliding again (note "cached ...").
//   2. DRM render-node identity (VK_EXT_physical_device_drm major:minor of A and B) together with the number of
//      DRM fds the bring-up of B opened. Same node and no new fd => shared (libdrm_amdgpu dedups by node: assumed).
//      AMD devices only (drm_dedup_driver); on NVIDIA it gives unknown and the replay probe decides (vm_basis=replay).
//   3. VA overlap: allocate on both with BDA; the same address range on both is only possible in separate VMs.
// Unknown is treated as shared (the conservative reading).
//
// Host-memory rung (how CPU-written memory reaches B): baseline is shadow copies with dirty tracking; host-shared
// dma-buf and host-pointer import are optimisations, chosen only when the capability probe proves them. RADV ignores
// opaqueCaptureAddress on dma-buf / fd import (radv_device_memory.c: radv_bo_from_fd has no replay address), so for an
// allocation that carries DEVICE_ADDRESS neither can give B the same address: the rung is decided per allocation
// (host_rung_for_alloc), the device-level rung is only the ceiling.
// direct_a: when B only records (b_exec=record_only) it never executes, so its memory contents do not matter. Nothing is
// shadowed: the application maps A's real memory, with no dirty tracking and no copies (a full-copy pass could otherwise
// overwrite GPU-written bytes in persistently mapped memory, hurting A for no benefit). WDB_TEST_MEM=shadow means the shadow
// rung (2026-11-17): here it only keeps the normal ladder instead of direct_a (shadow on lavapipe, dmabuf / hostptr on a driver
// whose probe passes, such as RADV); memory.h mem_test_flags then caps the shared rungs per allocation, as no_shared does.
#pragma once

#include <vulkan/vulkan.h>
#include <vulkan/utility/vk_dispatch_table.h>

#include <optional>
#include <string>

#include "layer/mirror/icd.h"
#include "layer/mirror/xfer_logic.h"

namespace wdb::mirror {

enum class Tri { No, Yes, Unknown };
enum class Topology { TwoCard, SameIso, SameShared };
enum class HostRung { Dmabuf, Hostptr, Shadow, DirectA };
enum class BExec { Full, RecordOnly };
enum class ExecForce { Auto, Full, RecordOnly };  // WDB_TEST_B_EXEC

const char* to_string(Tri t);
const char* to_string(Topology t);
const char* to_string(HostRung r);
const char* to_string(BExec e);
const char* to_string(ExecForce e);
std::optional<ExecForce> parse_b_exec(const std::string& s);  // "" / auto / full / record_only
// WDB_TEST_MEM is a comma list: is `item` one of its tokens (whole token, case-insensitive; "shadow" != "shadow_cached")?
bool test_mem_has(const std::string& list, const char* item);

struct Capabilities {
    Tri bda_replay_b = Tri::Unknown;  // B can allocate at an address captured on A
    Tri vm_isolated = Tri::Unknown;
    HostRung host_rung = HostRung::Shadow;  // device-level ceiling; see host_rung_for_alloc
    BExec b_exec = BExec::Full;
    // Chaos mode (WDB_TEST_CHAOS=1): B is a physical device that differs from A (IcdBringup::hetero). Like the isolation
    // verdict, downstream code reads this, never the knob. Chaos exec (docs/CHAOS_EXEC.md): a hetero B executes through the
    // memory-type and queue maps; an application that uses buffer device addresses gets record_only unless B replayed A's
    // addresses (chaos_bda_unreplayed, H11); every B failure degrades (H8).
    bool hetero = false;
    // AFR Stage 2b transport (ARCH D3): the highest rung whose prerequisites and functional self-test passed (xfer_select.cpp,
    // afr mode only; memcpy otherwise). Downstream code reads this, never WDB_AFR_TRANSPORT (invariant 11).
    XferRung xfer = XferRung::Memcpy;
};

// ---- pure decision tables (unit-tested) ----------------------------------------------------------

// Replay probe -> Yes (allocation at A's address worked) / No (INVALID_OPAQUE_CAPTURE_ADDRESS) / Unknown.
Tri replay_outcome(bool ran, VkResult r);
// The replay probe's verdict with its confirmation step. `first`: B's allocation at A's opaque address while A's block is live.
// A driver whose two devices share one VA space answers either INVALID_OPAQUE_CAPTURE_ADDRESS (RADV: No at once) or
// OUT_OF_DEVICE_MEMORY because the range is taken (NVIDIA 615.78: the kernel logs "NVRM: ... VA Space alloc failed"). Only that
// second answer is confirmed (replay_confirm_wanted): A's block is freed and B replays the same address again. Success there at
// exactly A's address (`retry_same_addr`) proves the range was refused only because A's live block held it in the VA space B
// allocates from: No (shared). Separate VMs would have answered the first attempt the same way as the retry. Anything else
// stays Unknown, as before. The probe passes this result on through replay_verdict (below).
bool replay_confirm_wanted(VkResult first);
Tri replay_confirm_verdict(VkResult first, bool retried, VkResult retry, bool retry_same_addr);
// The replay probe's verdict from the addresses it saw: Yes only when A gave a capture address and on B both the capture-replay
// buffer and a plain buffer (as the pairing creates the app's buffers) bound at offset 0 of the replayed memory land on A's
// address. A driver whose buffer addresses do not follow the memory's would otherwise run BDA work on B with wrong pointers.
// `why` is a note suffix, or null.
Tri replay_verdict(Tri outcome, uint64_t a_opaque, uint64_t a_addr, uint64_t b_addr, uint64_t b_plain_addr, const char** why);
// Same DRM render node, and did B's bring-up open a new DRM fd? Unknown without DRM info, for distinct nodes, and when the
// driver is not amdgpu's (`amdgpu` false): the reading rests on libdrm_amdgpu's per-node dedup. NVIDIA's driver reaches the GPU
// through /dev/nvidia* and may open a render node or not for reasons unrelated to its address spaces, so a new fd (or none)
// proves nothing there.
Tri drm_heuristic(bool both_have_render_node, bool same_render_node, int new_render_fds, bool amdgpu = true);
// The DRM heuristic applies: A is an AMD device (vendor 0x1002), driven through libdrm_amdgpu.
bool drm_dedup_driver(const DeviceIdentity* a);

// Ruling 32 (addendum 3): the layer never asks a driver to place memory at an address it knows to be occupied. On NVIDIA's
// proprietary driver two devices of one process on one physical device share one GPU VA space (2026-11-18 experiment on the
// RTX 5080, driver 615.78.08: B's allocation at A's live capture address answers OUT_OF_DEVICE_MEMORY natively, with a kernel
// "VA Space alloc failed" line, and SEGFAULTS inside libnvidia-glcore under Wine/Proton, 12 of 12 runs). There the replay probe
// is not run: the verdict is "shared" by driver rule (vm_basis=driver_rule). Every other same-physical pair is probed as before
// (RADV answers INVALID_OPAQUE_CAPTURE_ADDRESS cleanly). WDB_TEST_REPLAY_PROBE=force|skip overrides the rule for experiments.
enum class ReplayProbeKnob { Auto, Force, Skip };
std::optional<ReplayProbeKnob> parse_replay_probe(const std::string& s);  // "" / auto / force / skip
enum class ReplayProbePlan { Run, DriverRuleShared, Skip };
ReplayProbePlan plan_replay_probe(bool same_physical, bool a_nvidia_proprietary, ReplayProbeKnob knob);
// alloc_paired: did B refuse a replayed address (fall back to an unpaired allocation, b_exec=record_only)? INVALID_OPAQUE_CAPTURE_ADDRESS
// everywhere; OUT_OF_DEVICE_MEMORY too on NVIDIA's proprietary driver, where that is how a taken range is answered (never handed to
// the application as an out-of-memory error).
bool replay_refused(VkResult b_result, bool nvidia_proprietary);
// Ruling 42's cross-driver probe: B was given A's device address. Yes only when B's allocation succeeded and both of B's addresses
// (a capture-replay buffer and a plain buffer, each bound at offset 0) equal A's exactly; No on a refusal or any other address;
// Unknown on another error or when A gave no address.
Tri xreplay_verdict(VkResult vk, uint64_t a_addr, uint64_t b_addr, uint64_t b_plain_addr);
// The primary probe wins when it knows; otherwise a VA overlap (proof of separate VMs), then the DRM heuristic.
// `conflict` is set when a known primary result disagrees with a known heuristic.
Tri decide_vm_isolated(Tri replay, Tri drm, Tri va, bool* conflict, std::string* basis);
Topology decide_topology(bool same_physical, Tri vm_isolated);
// SameShared with the app's bufferDeviceAddress => RecordOnly (approved D2), unless forced.
BExec decide_b_exec(Topology t, bool app_bda, ExecForce force);

struct HostRungProbe {
    Tri dmabuf = Tri::Unknown;
    Tri hostptr = Tri::Unknown;
    bool lavapipe = false;  // driverID == VK_DRIVER_ID_MESA_LLVMPIPE: always shadow
    bool b_record_only = false;  // caps.b_exec == RecordOnly: B never executes
    bool force_shadow = false;   // WDB_TEST_MEM=shadow: no direct_a (the shared rungs are capped later, memory.h mem_test_flags)
    bool two_devices = false;    // A and B are two physical devices (TwoCard, chaos exec): the dmabuf rung is never chosen
};
// record_only B => direct_a (unless force_shadow); else dmabuf, then hostptr, then shadow; a rung only when its probe says
// Yes. Lavapipe => shadow. Two physical devices (ruling 48, measured on the tester's RX 9070 XT + integrated RADV pair, 2026-11-18):
// hostptr, never dmabuf. While a dma-buf A exported is imported on B, EVERY submit of B waits for A's in-flight work, whether
// or not it touches the buffer when the device has bufferDeviceAddress (amdgpu implicit synchronisation through the import,
// inferred; hostshare --cross-sync, B's 64 KiB copy
// 48.6 ms behind A's 50.7 ms job; the reverse direction and the host-pointer imports 0.1 ms): sharing upload memory that
// way would stop the two GPUs running in parallel. The dmabuf probe still runs there (it is the rung WDB_TEST_MEM=dmabuf forces).
HostRung decide_host_rung(const HostRungProbe& p);
// Why decide_host_rung chose what it chose: b_record_only | lavapipe | dmabuf_probe | hostptr_probe | baseline, or
// dmabuf_serialises (two devices: the dmabuf probe passed, the hostptr one did not: shadow).
const char* host_rung_basis(const HostRungProbe& p);
// Per allocation: an allocation with DEVICE_ADDRESS can only be shadowed (RADV import ignores the replay address);
// direct_a stays direct_a (nothing is imported).
HostRung host_rung_for_alloc(HostRung device_rung, bool alloc_has_device_address);

// ---- the run-time probe --------------------------------------------------------------------------

struct ProbeSide {
    VkDevice device = VK_NULL_HANDLE;
    const VkuDeviceDispatchTable* dt = nullptr;
    VkPhysicalDeviceMemoryProperties mem{};
    // What the device was created with (the probes cannot enable anything later).
    bool bda = false;         // bufferDeviceAddress
    bool bda_replay = false;  // bufferDeviceAddressCaptureReplay
    bool ext_host = false;    // VK_EXT_external_memory_host
    bool ext_dmabuf = false;  // VK_KHR_external_memory_fd + VK_EXT_external_memory_dma_buf
    // Ruling 48 (a), B only: a queue of a family B created that can copy (null: the GPU-side dmabuf probe cannot run) and its family.
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t family = UINT32_MAX;
};

struct ProbeResult {
    bool ran = false;
    Tri outcome = Tri::Unknown;
    VkResult vk = VK_SUCCESS;
    std::string note;
    bool by_rule = false;  // not probed: the outcome is the driver rule's (plan_replay_probe); logged "<outcome>/not_probed"
};

struct ProbeInput {
    ProbeSide a, b;
    const DeviceIdentity* a_id = nullptr;
    const DeviceIdentity* b_id = nullptr;
    int new_render_fds = 0;  // IcdBringup::new_render_fds
    bool app_bda = false;    // the application enables bufferDeviceAddress
    ExecForce force = ExecForce::Auto;
    bool force_shadow = false;  // WDB_TEST_MEM=shadow (see HostRungProbe)
    bool no_probe = false;      // WDB_TEST_MEM=no_probe: the hostptr and dmabuf probes are skipped (host_probe_skip)
    bool hetero = false;        // IcdBringup::hetero (chaos exec): va skipped, replay only when replay_allowed, H11 decides b_exec
    bool replay_allowed = false;  // hetero: same driver and both report bufferDeviceAddressCaptureReplay (H11)
    const uint32_t* mem_map = nullptr;  // hetero: A memory type -> B memory type (UINT32_MAX: none), VK_MAX_MEMORY_TYPES entries
    bool b_icd_other = false;   // hetero: B's ICD is not A's (MIRROR_TOPOLOGY b_icd=)
    bool same_driver = false;   // hetero: MIRROR_TOPOLOGY pair_driver=; a cross-driver pair never runs the dmabuf probe (3.7 item 6)
    bool xreplay = false;       // hetero: ruling 42's cross-driver probe runs (WDB_TEST_XREPLAY=probe, every condition met, both created with capture/replay)
    const char* xreplay_skip = nullptr;  // hetero, knob set, probe not run: why (hetero::xreplay_refusal, or "app_no_bda" / "not_created")
    uint64_t b_cap = 0;         // hetero: B's budget in bytes (WDB_TEST_CHAOS_B_MAX_MB); a probe's B allocation must fit (0: no cap)
    IsoEvidence iso;            // WP12: what icd_create_device's GOT-patch window produced (state Off when not requested)
    ReplayProbeKnob replay_knob = ReplayProbeKnob::Auto;  // WDB_TEST_REPLAY_PROBE (plan_replay_probe)
};

struct TopologyReport {
    Topology topology = Topology::SameShared;
    Capabilities caps;
    bool same_physical = false;
    bool same_render_node = false;
    bool lavapipe = false;
    bool nvidia = false;  // A's driverID == VK_DRIVER_ID_NVIDIA_PROPRIETARY (ruling 32's driver rule)
    bool nvidia_b = false;  // B's driverID == VK_DRIVER_ID_NVIDIA_PROPRIETARY: how B's own answers are read (replay_refused,
                            // judge_replay); differs from `nvidia` on a mismatched pair (NVIDIA A, RADV B: B's OUT_OF_DEVICE_MEMORY is real)
    Tri drm_heur = Tri::Unknown, va_heur = Tri::Unknown;
    bool conflict = false;
    std::string basis;
    const char* b_exec_reason = nullptr;  // why decide_report overrode b_exec ("chaos_bda_unreplayed"); null when it did not
    bool force_ignored = false;           // WDB_TEST_B_EXEC=full did not override chaos_bda_unreplayed (b_exec_forced=ignored)
    const char* rung_basis = "baseline";  // host_rung_basis
    ProbeResult replay, va, hostptr, dmabuf;
    IsoEvidence iso;  // WP12: the final isolation verdict (window + client-id, plus replay added in decide_report)
    const char* xfer_basis = "not_requested";  // xfer_rung_basis (afr mode: xfer_select.cpp)
    ProbeResult xfer_dmabuf, xfer_hostptr;     // the transport self-tests (ran = tested; outcome Yes / No)
    bool xfer_two_phys = false;                // ruling 50: A and B are two physical devices (the blocking test ran)
    Tri xfer_blocks = Tri::Unknown;            // ruling 50: the CHOSEN rung's blocking test (Unknown: memcpy or not measured)
};

// ---- AFR transport capability (ARCH D3, docs/stage2b/P2-transport.md 4.2) ----------------------------------------
struct XferInput {
    bool afr = false;                 // afr mode and AFR initially on for this device
    bool fns = false;                 // GetPhysicalDeviceExternalBufferProperties on both instances' tables
    bool foreign = false;             // VK_EXT_queue_family_foreign enabled on A and B
    bool ext_dmabuf = false;          // md.ext_dmabuf, GetMemoryFdKHR and GetMemoryFdPropertiesKHR on both
    bool ext_host = false;            // md.ext_host, GetMemoryHostPointerPropertiesEXT on both
    bool dmabuf_props = false;        // the handle (DMA_BUF, or OPAQUE_FD under the test override) EXPORTABLE|IMPORTABLE for
                                      // TRANSFER_SRC|TRANSFER_DST buffers on A and on B, and compatible with itself
    bool host_props = false;          // HOST_ALLOCATION IMPORTABLE on A and on B
    uint64_t host_align = 0;          // xfer::host_align(...), 0 = unusable
    bool opaque_requested = false;    // WDB_TEST_XFER_HANDLE=opaque_fd
    bool same_uuid = false;           // deviceUUID and driverUUID equal on A and B
    xfer::Cap cap = xfer::Cap::Auto;  // WDB_AFR_TRANSPORT
    Tri dmabuf_test = Tri::Unknown;   // self-test outcome; Unknown = not run
    Tri hostptr_test = Tri::Unknown;
    // Ruling 50 (a): A and B are two physical devices (not same_uuid), and each shared rung's blocking test (block_verdict;
    // Unknown = not run or inconclusive). Under cap auto on two physical devices a rung that blocks is never chosen: memcpy
    // (no shared memory, never blocks) is always available below it. An explicit WDB_AFR_TRANSPORT ignores the test.
    bool two_phys = false;
    Tri dmabuf_blocks = Tri::Unknown;
    Tri hostptr_blocks = Tri::Unknown;
};
// Ruling 50 (a): does the blocking test run? Between two physical devices (`same_device`: equal deviceUUID) that are GPUs:
// two CPU (software) devices share the CPU's threads, so a job on one delays the other's copy whatever the memory; the test
// would measure that, not a GPU's synchronisation (the twin software ICD showed it: hostptr "blocked" in 48 runs). Device
// types are VkPhysicalDeviceType values.
inline bool xfer_block_test_applies(bool same_device, uint32_t type_a, uint32_t type_b) {
    constexpr uint32_t kCpu = static_cast<uint32_t>(VK_PHYSICAL_DEVICE_TYPE_CPU);
    return !same_device && type_a != kCpu && type_b != kCpu;
}
// Ruling 50 (a), the blocking test of one step: device V's transfer step (submit to fence, `v_ns`) was submitted right after
// an unrelated job on the other device, which completed `job_ns` after V's submit. Yes: V finished in the second half of
// the job's remaining time (it waited for it); No: in the first half; Unknown: the job ran less than `min_job_ns` (too
// short to tell).
inline Tri block_verdict(uint64_t v_ns, uint64_t job_ns, uint64_t min_job_ns) {
    if (job_ns < min_job_ns) return Tri::Unknown;
    return 2 * v_ns >= job_ns ? Tri::Yes : Tri::No;
}
// Both steps of a channel (the consumer's copy against a producer job, the producer's write against a consumer job): Yes when
// either waited, No when both were measured and neither did, else Unknown.
inline Tri block_combine(Tri consumer, Tri producer) {
    if (consumer == Tri::Yes || producer == Tri::Yes) return Tri::Yes;
    if (consumer == Tri::No && producer == Tri::No) return Tri::No;
    return Tri::Unknown;
}
// May rung `r` be self-tested at all? false: *why is the reason, in this order: not_requested, cap, no_extensions,
// no_foreign, opaque_needs_same_device, dmabuf_not_exportable, hostptr_not_importable, hostptr_align. Memcpy: always true
// (it is never self-tested and always available).
bool xfer_prereq(const XferInput& in, XferRung r, const char** why);
// The highest rung <= cap whose prerequisites hold and whose self-test said Yes; else memcpy. !afr: memcpy. There is no
// lavapipe clause (hostptr is precisely the rung the bench image can run). Ruling 50 (a): under cap auto on two physical
// devices a rung whose blocking test said Yes is passed over (xfer_rung_blocked).
XferRung decide_xfer_rung(const XferInput& in);
// Ruling 50 (a): is shared rung `r` passed over because it blocks (cap auto, two physical devices, blocking test Yes)?
bool xfer_rung_blocked(const XferInput& in, XferRung r);
// The blocking test of rung `r` (Unknown for memcpy, which shares nothing).
Tri xfer_blocks(const XferInput& in, XferRung r);
// One word: not_requested | cap_memcpy | dmabuf_selftest | hostptr_selftest, or when it falls to memcpy: selftest_blocks
// (some rung <= cap passed its self-test but blocks, ruling 50), selftest_failed (some rung <= cap was tested and none
// passed), selftest_not_run (a rung's prerequisites held but no test ran), else the prerequisite reason of the highest rung
// <= cap.
const char* xfer_rung_basis(const XferInput& in);

// WP12: given the window + client-id evidence in `in.iso` and the replay probe, decide whether GOT isolation succeeded
// (the VA-overlap probe is recorded in iso.va, never decisive). On success r->iso.fail stays None; otherwise it is the first
// failing check (the window's, client_id_shared, then replay). decide_report calls this: on success topology=SameIso,
// vm_isolated=Yes and b_exec=full (record_only when WDB_TEST_B_EXEC=record_only); on failure b_exec=record_only.
void finalise_iso(const ProbeInput& in, TopologyReport* r);
void log_isolate(const IsoEvidence& ev);  // one MIRROR_ISOLATE line (nothing when state==Off)

// Why the host-memory probes (hostptr, dmabuf) are not run, or null when they run. WDB_TEST_MEM=no_probe (testing, 2026-11-17,
// DESIGN.md) skips them: they import one host allocation and one dma-buf on both devices, and on the first RADV run every process
// that ran them on two devices of one GPU and then left through exit() aborted in glibc's free(). Skipped probes report
// `skipped`, so the host rung follows the rule for a probe that did not say yes (shadow, or direct_a under record_only).
const char* host_probe_skip(const ProbeInput& in);
// Chaos exec (docs/CHAOS_EXEC.md 3.7 item 6): why the dmabuf probe is not run on a hetero pair, or null. A cross-driver pair never
// CPU-maps B's import of an A-exported dma-buf: on the owner's pair (NVIDIA exports, RADV imports) that read raises SIGBUS at every
// size measured (4 KiB, 64 KiB, 16 MiB), and nothing in the layer could catch it inside the application's vkCreateDevice.
const char* hetero_dmabuf_skip(const ProbeInput& in);

// How the dmabuf probe checks that B sees what A's CPU wrote into the dma-buf A exported. Two physical devices (TwoCard, chaos
// exec; also when either identity is missing): through B's GPU only (ruling 48 a): B copies its import into a buffer B owns and
// the layer compares that. On the tester's pair (RX 9070 XT exports, the integrated GPU imports, one RADV driver, 2026-11-18) the
// first CPU read of B's mapping of the import raises SIGBUS (BUS_ADRERR, offset 0, every size, type and direction): amdgpu
// cannot CPU-fault a dma-buf imported from another device through the importer, while every GPU path through the same import
// works. The host rung never needs that CPU touch: the application maps A's memory only, B's GPU reads the import, and B's
// writes into shared memory are dropped (kFlagSharedHost), so nothing ever has B's GPU write it for A's CPU to read. One
// physical device (SameShared, SameIso): the import is A's own buffer, read by the CPU in process as before.
enum class DmabufRead { InProcess, GpuCopyOnB };
DmabufRead dmabuf_read_mode(const ProbeInput& in);

// A's memory types the two-device dmabuf probe exports, as a bit mask: the lowest type of each distinct set of flags of A's
// upload class (HOST_VISIBLE, not HOST_CACHED, none of memory.h's refusing bits): the types the dmabuf rung shares. On the
// RX 9070 XT (RADV): types 2 (HV|HC, GTT) and 3 (DL|HV|HC, ReBAR) = 0xc.
uint32_t dmabuf_probe_types(const VkPhysicalDeviceMemoryProperties& a);

// The forked-child read (diagnostic only since ruling 48: logged at debug level on two devices, it decides nothing): a child (raw clone, exit signal 0 so the application's SIGCHLD handler and wait(-1) never see it; no
// core file; SIGBUS/SIGSEGV at their defaults) compares n bytes at p with the probe pattern (byte i == i*7+1) and exits. A
// fault kills the child only. timeout_ms bounds the wait (the child is then killed).
struct ChildRead {
    enum class Kind { Ok, Mismatch, Signal, Timeout, NoChild } kind = Kind::NoChild;
    int sig = 0;  // Signal: the signal that ended the child
    int err = 0;  // NoChild: errno of clone / waitpid
};
ChildRead child_read_pattern(const volatile uint8_t* p, size_t n, unsigned timeout_ms);
std::string describe(const ChildRead& c);  // "ok", "mismatch", "SIGBUS", "timeout", "no_child(errno)"

// Runs the probes (each on throwaway memory, all waits are host-side API calls that return), decides, and logs one
// MIRROR_TOPOLOGY line plus the MIRROR_ICD_DIAG probe lines.
TopologyReport probe_topology(const ProbeInput& in);
// Decision half only: given probe results already filled in `r`, computes topology and caps (and `basis`/`conflict`).
void decide_report(const ProbeInput& in, TopologyReport* r);
void log_topology(const ProbeInput& in, const TopologyReport& r);

}  // namespace wdb::mirror
