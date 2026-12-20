// Mirror mode, hand-written layer state shared by the .cpp files of src/layer/mirror/ (instance, device, objects,
// cmdbuf, memory, sync, stats). The loader-facing glue is in src/layer/entry.cpp; its interface is mirror.h.
#pragma once

#include <vulkan/vulkan.h>
#include <vulkan/utility/vk_dispatch_table.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

#include "common/config.h"
#include "layer/dispatch.h"
#include "layer/guard.h"
#include "layer/umutex.h"
#include "layer/mirror/afr.h"
#include "layer/mirror/cbmap.h"
#include "layer/mirror/dep_logic.h"
#include "layer/mirror/hetero_pair.h"
#include "layer/mirror/icd.h"
#include "layer/mirror/runtime.h"
#include "layer/mirror/slab.h"
#include "layer/mirror/syncstate.h"
#include "layer/mirror/topology.h"

namespace wdb::mirror {

namespace dep {
class Tracker;  // dep_track.h
}
namespace csrc {
struct List;
}
namespace gwr {
struct CbList;  // gpu_written_logic.h
}
namespace afr::dsync {
struct Dev;  // afr_depsync.cpp (MDev::dsync_measure)
}

// ---- per instance --------------------------------------------------------------------------------
// One of VK_KHR_get_physical_device_properties2's commands (vkGetPhysicalDeviceProperties2, Features2, ...) as an instance
// allows it (Props2, icd.h): the core spelling at api 1.1+, the KHR one where only the extension is enabled (the layer adds it
// for a 1.0 application), none otherwise. Auto (device B's own instance): core, else KHR. A core command called on a 1.0
// instance is invalid usage, which a validation layer below this one reports (docs/REALAPPS.md D2).
template <class F>
F props2_pick(F core, F khr, Props2 p) {
    switch (p) {
        case Props2::Core: return core;
        case Props2::Khr: return khr;
        case Props2::None: return nullptr;
        case Props2::Auto: break;
    }
    return core ? core : khr;
}

struct InstanceState {
    InstanceData* inst = nullptr;
    IcdConfig icd_cfg;
    IcdBringup bring;               // device B's private instance (valid while this state exists)
    VkPhysicalDevice phys_a = VK_NULL_HANDLE;  // GPU A: the only physical device the application sees (D4)
    bool strict = false;            // WDB_MIRROR_STRICT
    sync::FailPolicy fail_policy = sync::FailPolicy::Degrade;  // WDB_B_FAIL
    uint64_t wait_limit_ms = 20000, b_lag_ms = 3000;           // WDB_WAIT_LIMIT_MS, WDB_B_LAG_MS
    bool lag_per_object = false;  // WDB_TEST_B_LAG_PER_OBJECT (the stall lane's negative control: 9dde745's counter-value lag timer)
    ExecForce exec_force = ExecForce::Auto;                    // WDB_TEST_B_EXEC
    ReplayProbeKnob replay_knob = ReplayProbeKnob::Auto;       // WDB_TEST_REPLAY_PROBE (ruling 32)
    VkuInstanceDispatchTable front{};  // "mirror front": what recon forwards through when WDB_RECON=1
    std::string dirty_knob;            // WDB_DIRTY (memory.cpp / dirty.cpp)
    uint32_t budget_pct = 100;         // WDB_BUDGET_PCT: heap sizes and memory budget shown to the application (D7)
    uint32_t budget_pct_host = 100;    // the same for heaps that are not DEVICE_LOCAL (pre-mortem 3; WDB_BUDGET_PCT_HOST)
    bool hide_rebar = false;           // WDB_HIDE_REBAR
    uint8_t vsync = 0;                 // WDB_VSYNC as vsync::Knob (vsync_logic.h): 0 app (default), 1 off, 2 on
    std::string test_mem;              // WDB_TEST_MEM
    bool same_device = false;          // A and B are one physical device
    Props2 a_props2 = Props2::Auto;    // which spelling of the *2 query commands A's instance allows (on_instance_created)
    bool verify = false;               // WDB_VERIFY
    uint32_t verify_sample = 64;       // WDB_VERIFY_SAMPLE: pages compared per check
    bool test_b_corrupt = false;       // WDB_TEST_B_CORRUPT
    bool cached_src = true;            // WDB_CACHED_SRC (Stage 2b P10, memory.cpp): CPU-written cached memory is copied to B at submit
    afr::Options afr;                  // WDB_MODE=afr and the WDB_AFR_* knobs (afr.cpp parse_options)
    dep::Options dep;                  // WDB_AFR_REPORT* (dep.cpp dep_options): the dependency recon, mirror and afr mode
    // Ruling 54: the recon is on only because the DEFAULT WDB_AFR_DEPSYNC=auto needs it (no WDB_AFR_REPORT, the knob not given):
    // dep.cpp device_created then makes no tracker on a device where depsync has no state (nothing can be copied there).
    bool dep_for_default_depsync = false;
    std::unique_ptr<hetero::HeteroPair> pair;  // chaos exec (docs/CHAOS_EXEC.md): the mismatched pair; null unless bring.hetero
    uint64_t chaos_b_max_mb = 256;     // WDB_TEST_CHAOS_B_MAX_MB (chaos exec only, 3.8.3)
    bool xreplay_probe = false;        // WDB_TEST_XREPLAY=probe (chaos exec only, ruling 42)
    // Ruling 61 (sparse.h): sparse resources are shown to the application and mirrored when WDB_SPARSE=mirror (the default) and A and
    // B report the same sparse capabilities; decided once after B's bring-up (MIRROR_SPARSE), read-only afterwards.
    bool sparse_shown = false;
    uint8_t sparse_knob = 0;              // sparse::Knob
    const char* sparse_reason = "knob_hide";
    std::string sparse_detail;            // mismatch: the first difference
    bool sparse_test_skip_b = false;      // WDB_TEST_SPARSE_B_SKIP=1: B gets no binds (the benches' negative control)
};

// ---- per object extension data (Wrapped::ext) ------------------------------------------------------
// Command buffer: CbState (runtime.h) plus the pool link. Allocated from a slab; keyed by A's handle in cb_map().
struct CbEntry : CbState {
    CbEntry* prev;
    CbEntry* next;
    Wrapped* pool;  // the VkCommandPool wrapper (never null while linked)
    VkCommandBufferLevel level;
    // Stage 2b P3: the xfer variant per device (cmdbuf.cpp). xcb[d] is allocated lazily from the application's pool (so the
    // pool's resets and destroy reach it) and freed with the application's command buffer; never wrapped, never in cb_map().
    VkCommandBuffer xcb[2];            // null until the first xfer-class command of a recording that wants the variant
    uint32_t xcmds[2];                 // commands recorded into xcb[d] in this recording
    uint8_t xopen;                     // bit d: xcb[d] is begun and not ended
    bool continue_;                    // begun with RENDER_PASS_CONTINUE (a secondary inside a render pass: no variant)
    VkCommandBufferUsageFlags xflags;  // the application's begin flags without RENDER_PASS_CONTINUE
    VkBool32 x_occl;                   // secondaries: the application's inheritance query state, copied into the variant's
    VkQueryControlFlags x_qflags;
    VkQueryPipelineStatisticFlags x_pstats;
    // Stage 2b P10 (cached_src_logic.h, memory.cpp): source ranges in readback-class memory A's transfers read, copied to B at
    // submit. Owned, kept across resets (no heap once warm), deleted with the entry; null until first needed.
    csrc::List* csrc;
    // Review F3 (gpu_written_logic.h, memory.cpp shw_*): what this recording may write in shadowed upload memory. Owned, kept across
    // resets, deleted with the entry; null until first needed.
    gwr::CbList* shw;
};
struct CmdPoolExt {
    SpinLock mu;
    CbEntry* head;
    uint32_t family_a = UINT32_MAX;  // chaos exec: the pool's A queue family (on_create_command_pool, only under a mismatched pair)
};
class DslInfo;     // storage_rw.h
struct SetRecord;  // storage_rw.h
struct DescSetExt {
    Wrapped* prev;
    Wrapped* next;
    Wrapped* pool;     // null once the pool was reset / destroyed
    DslInfo* layout;   // the set layout's storage-binding writability (a reference; null when unknown), WP11b
    SetRecord* rec;    // its upload-class storage descriptors (owned; made at the first one, __atomic access), WP11b
};
struct DescPoolExt {
    SpinLock mu;
    Wrapped* head;  // intrusive list of the set wrappers allocated from the pool
};
struct SwapchainExt {
    SpinLock mu;
    std::vector<VkImage> images;  // wrapped images, created on the first vkGetSwapchainImagesKHR: mask = A, or A|B when
                                  // AFR gave them a proxy on B (afr_present.cpp make_proxies)
    afr::AfrSwap* afr = nullptr;  // AFR: B's proxies and the staging buffers (owned; afr_present.cpp)
    int32_t used_mode = -1;       // WDB_VSYNC (vsync.cpp): the present mode A's swapchain was created with
    VkFormat format = VK_FORMAT_UNDEFINED;  // the images' format (A's create info), stored on each image wrapper (wr_set_image_format)
    // Ruling 59 (WDB_AFR_SCREEN, afr_screen_rt.cpp), per swapchain since review F12 (b): the return of the application's last present
    // of this swapchain (the next frame's start) and the frame's first acquire return (0: none yet).
    std::atomic<uint64_t> scr_ret_ns{0}, scr_acq_ns{0};
    bool vsync_forced = false;    // the knob replaced the application's mode (per-present switches are rewritten to used_mode)
};

CbMap<CbEntry>& cb_map();
SlabPool<CbEntry, 512>& cb_slab();
SlabPool<DescSetExt, 1024>& descset_slab();

// ---- per device ----------------------------------------------------------------------------------
struct QueueEntry {
    VkQueue a, b;
    uint32_t family, index;
    wdb::UTimedMutex* aq = nullptr;  // AFR: the layer's mutex of A's queue (MDev::aq_store; P1 F10); null in mirror mode
    // chaos exec (H6): B's slot for this A queue; another A queue may share it (b_shared). b_family UINT32_MAX outside hetero.
    uint32_t b_family = UINT32_MAX, b_index = 0;
    bool b_shared = false;
};

// AFR P9 (DECISIONS 22): the layer's own queue on A for the deferred present (afr_own_queue.h; device.cpp takes it at creation).
// family UINT32_MAX: none. A shared queue is also one of the application's: register_queue gives its entry this `aq`.
struct OwnQueue {
    VkQueue q = VK_NULL_HANDLE;
    uint32_t family = UINT32_MAX, index = 0;
    uint8_t how = 0;                 // afr::ownq::How
    wdb::UTimedMutex* aq = nullptr;  // in MDev::aq_store
    const char* why = "knob";        // AFR_INIT present_queue_why (a string literal)
};

struct MemDev;  // memory.cpp: shadow allocations, dirty tracking, statistics

// After a degrade / loss: has B finished everything it was given? (sync.cpp b_settled). Non-blocking: an empty batch with a
// fence goes to each B queue once, and later calls read the fences.
struct BIdleProbe {
    enum State : uint8_t { NotStarted, Submitted, Idle, Unknown };  // Unknown: a fence could not be made / read; teardown decides
    std::mutex mu;
    State state = NotStarted;
    std::vector<VkFence> fences;  // on B, one per queue (internal pool, sync.cpp take_fence)
};

struct MDev : MirrorDevice {
    DeviceData* data = nullptr;     // device A as the next layer sees it (tab[0] == &data->table)
    InstanceState* inst = nullptr;
    VkPhysicalDevice phys_a = VK_NULL_HANDLE;
    IcdDevice icd_b;                // device B (tab[1] == &icd_b.table)
    IsoEvidence iso;                // WP12: what the GOT-patch window produced for B (state Off unless WDB_TEST_ISOLATE=got)
    TopologyReport report;
    uint32_t api_version = VK_API_VERSION_1_0;  // what the application requested
    std::vector<std::string> app_exts;          // extensions the application enabled (after filtering)
    bool app_bda = false;           // the application enabled bufferDeviceAddress itself
    bool bda_replay = false;        // A and B were both created with bufferDeviceAddressCaptureReplay
    bool b_capture_off = false;     // ruling 32 driver rule: B has no capture/replay feature; app capture addresses never reach B
    bool xreplay = false;           // ruling 42: cross-driver replay; B is given A's device address of a block, not its opaque value
    bool ext_host = false, ext_dmabuf = false;
    bool ext_foreign = false;              // VK_EXT_queue_family_foreign enabled on A and B (afr mode only; xfer.h)
    // Ruling 57 (WDB_AFR_DEPSYNC_WAIT=gpu only): timelineSemaphore enabled on A and B (by the application or the layer); else
    // why not (afr_depsync_overlap.h overlap::Fallback; 0 with timeline set).
    bool timeline = false;
    uint8_t timeline_why = 0;
    bool pair_two = false;  // ruling 67: A and B are two physical devices (WDB_AFR_DEPSYNC_WAIT=auto means gpu then, on RADV: 67a)
    bool pair_radv = false;  // ruling 67a: A and B are both driven by RADV
    bool dsync_lines = false;  // ruling 68 package L: the game-session lines are on (WDB_AFR_REPORT asked, dependency sync has state)
    // B's GPU clock (AFR_STATS handover split, AFR.md 12.9): ns per tick and timestampValidBits per queue family (0: no timestamps).
    float b_ts_period = 0.0f;
    uint32_t b_ts_bits[16] = {};
    uint32_t b_qflags[16] = {};  // ruling 61: B's queue family flags (a sparse bind needs VK_QUEUE_SPARSE_BINDING_BIT on B's family)
    std::vector<uint32_t> families;        // queue families of the create info, in order (no protected ones): the transport self-test's queue
    sync::FailPolicy fail_policy = sync::FailPolicy::Degrade;
    uint64_t wait_limit_ns = 0, b_lag_ns = 0;
    bool lag_per_object = false;  // WDB_TEST_B_LAG_PER_OBJECT (InstanceState::lag_per_object)
    std::atomic<uint8_t> bstate{static_cast<uint8_t>(sync::BState::Healthy)};
    // b_exec as now (BExec). report.caps.b_exec is the decision at creation and is not written afterwards; a BDA replay
    // that B refuses later switches this one to record_only (memory.cpp) while other threads read it (submits,
    // MIRROR_STATS, the HUD sampler). Relaxed: nothing else is published with it.
    std::atomic<uint8_t> bexec{static_cast<uint8_t>(BExec::Full)};
    wdb::UMutex qmu;
    std::vector<QueueEntry> queues;
    std::deque<wdb::UTimedMutex> aq_store;  // AFR: one per registered queue (QueueEntry::aq), guarded by qmu, lives with the MDev
    OwnQueue own;                           // AFR P9: written at creation (device.cpp), read-only after
    VkuDeviceDispatchTable front{};  // "mirror front" (WDB_RECON=1)
    uint64_t created_ns = 0;
    MemDev* mem = nullptr;           // memory.cpp (mem_device_created / mem_device_destroying)
    DeferredList deferred;           // destroys held back on B while it may still be running (invariant 22, sync.cpp b_defer)
    BIdleProbe b_probe;
    afr::AfrDev* afr = nullptr;      // AFR state (afr.cpp device_created / device_destroying); null unless WDB_MODE=afr
    // Ruling 41 measure-only selection under WDB_MODE=mirror (WDB_AFR_DEPSYNC=auto with the recon on; afr_depsync.cpp
    // mirror_device_created): the "would select" log without AFR. Null otherwise; under WDB_MODE=afr it lives in AfrDev::dsync.
    afr::dsync::Dev* dsync_measure = nullptr;
    // (Ruling 59's start and first-acquire times are per swapchain since review F12 b: SwapchainExt::scr_ret_ns / scr_acq_ns.)
    dep::Tracker* dep = nullptr;     // dependency recon (dep.cpp device_created / device_destroying); null unless WDB_AFR_REPORT
    dep::Tracker* fend = nullptr;    // P8 token site: frame-end detection only, whenever afr::gate_wants_token (dep.cpp; beside dep too)
    // chaos exec (docs/CHAOS_EXEC.md 3.1): owned; MirrorDevice::hetero is the same pointer. Null unless report.caps.hetero. Freed only
    // where the MDev itself is freed (never on the present-thread leak path).
    hetero::HeteroDev* hetero = nullptr;

    sync::BState b_state() const { return static_cast<sync::BState>(bstate.load(std::memory_order_acquire)); }
    // B takes part in new work: not degraded, not lost, and the topology allows it.
    bool b_usable() const { return sync::b_in_use(b_state()) && icd_b.device != VK_NULL_HANDLE; }
    BExec b_exec() const { return static_cast<BExec>(bexec.load(std::memory_order_relaxed)); }
    // B receives submits with command buffers (b_exec=full); record_only sends it the sync only.
    bool b_executes() const { return b_exec() == BExec::Full; }
    bool lost() const { return b_state() == sync::BState::Lost; }
};

// ---- process-wide statistics (MIRROR_STATS, docs/MIRROR_LOG_FORMAT.md) ---------------------------------
struct Stats {
    std::atomic<uint64_t> a_submits{0};
    std::atomic<uint64_t> b_submits{0};              // submits that reached B (with or without command buffers)
    std::atomic<uint64_t> b_submits_sync_only{0};    // of those: no command buffers (record_only, or nothing recorded)
    std::atomic<uint64_t> b_cmdbufs_dropped{0};      // command buffers left out of a B submit (record_only, not active)
    std::atomic<uint64_t> b_waits_elided{0};         // binary semaphore waits not submitted to B (not pending there)
    std::atomic<uint64_t> b_consumes{0};             // present B consume submits
    std::atomic<uint64_t> wait_slices{0};            // blocking calls of the internal bounded waits
    std::atomic<uint64_t> wait_timeouts{0};          // bounded waits that ran out of time
    std::atomic<uint64_t> b_failures{0};             // times B was declared failed
    std::atomic<uint64_t> b_calls_after_degrade{0};  // B calls made while B was out of use, other than the sanctioned ones (invariant 22; expected 0)
    // GPU-write detector (WP11b, memory.cpp note_gpu_write / note_storage_bind): A's writes into upload-class memory, any rung
    std::atomic<uint64_t> shadow_gpu_writes{0};        // definite writes, total of the three below
    std::atomic<uint64_t> shadow_gpu_writes_xfer{0};   // transfer destinations (copies, fill, update, query results, buffer markers)
    std::atomic<uint64_t> shadow_gpu_writes_image{0};  // image destinations and rendering attachments
    std::atomic<uint64_t> shadow_gpu_writes_xfb{0};    // transform feedback (and counter) buffers
    std::atomic<uint64_t> shadow_storage_binds_ro{0};       // storage descriptors every reflected shader reads only (NonWritable)
    std::atomic<uint64_t> shadow_storage_binds_rw{0};       // storage descriptors a reflected shader writes (a UAV slot)
    std::atomic<uint64_t> shadow_storage_binds_unknown{0};  // storage descriptors no reflected pipeline uses yet (counted as written)
    std::atomic<uint64_t> shadow_uav_binds{0};              // possible writes: rw + unknown, and entries a bind found turned writable
    std::atomic<uint64_t> shadow_storage_rw_transitions{0}; // a bound set's entry whose binding changed class since it was written
    std::atomic<uint64_t> verify_ok{0};              // WDB_VERIFY: shadow pages found equal on A and B
    std::atomic<uint64_t> verify_twin_bytes{0};      // WDB_VERIFY: twin bytes found equal to A's destination
    std::atomic<uint64_t> verify_mismatch{0};        // WDB_VERIFY: VERIFY_MISMATCH events
    std::atomic<uint64_t> verify_skipped{0};         // WDB_VERIFY: twins / samples that could not be checked
    std::atomic<uint64_t> arena_hwm{0};              // max live bytes of a thread arena, sampled at begin/end/submit/present
    // Ruling 48 (c): upload-class allocations of this process by what they got (every allocation made; not decremented at free),
    // count and bytes. hostptr_relaxed: hostptr imports whose type differs from the requested one by HOST_CACHED (ruling 48 b).
    std::atomic<uint64_t> upload_dmabuf{0}, upload_dmabuf_bytes{0};
    std::atomic<uint64_t> upload_hostptr{0}, upload_hostptr_bytes{0}, upload_hostptr_relaxed{0};
    std::atomic<uint64_t> upload_shadow{0}, upload_shadow_bytes{0};
    std::atomic<uint64_t> last_emit_ns{0};
    std::atomic<uint64_t> first_ns{0};
};
Stats& stats();

// ---- helpers shared by the .cpp files -----------------------------------------------------------------
uint64_t mono_ns();
void note_arena();                         // folds the calling thread's arena high-water mark into Stats::arena_hwm
void stats_tick(MDev* md, bool force);     // emits MIRROR_STATS at most once a second (or when forced)
void log_stats(const MDev* md, const char* why);

// Device B failed doing `what` (VkResult r): applies WDB_B_FAIL. Degrade: B is not used for new work any more (one
// MIRROR_B_DEGRADED line with `reason` and `object`, g_b_degraded); lost: sticky VK_ERROR_DEVICE_LOST (one MIRROR_B_LOST
// line). Returns the result the app call should return given `a_result` (the result A produced).
VkResult b_failed(MDev& md, const char* what, VkResult r, VkResult a_result, const char* reason = "b_error", const char* object = "-");

// Per-type teardown of Wrapped::ext, called from wrapped_ext_free (objects.cpp).
void wrapped_pool_free(Wrapped* w);       // VkCommandPool (cmdbuf.cpp)
void wrapped_swapchain_free(Wrapped* w);  // VkSwapchainKHR (sync.cpp)
void wrapped_storage_free(Wrapped* w);    // VkShaderModule, VkDescriptorSetLayout, VkPipelineLayout, VkDescriptorSet's layout (storage_rw.cpp)
// Shader reflection cost (storage_rw.cpp): one MIRROR_REFLECT line, at device destroy. Silent when nothing was reflected.
void log_reflect_totals();
// The writability table of a VkDescriptorSetLayout wrapper (not retained), null when `layout` is not one or has none (storage_rw.cpp).
DslInfo* set_layout_info(const Wrapped* layout);

// Bounded drain of device B (queue by queue): an empty submit with a fence, waited in 50 ms slices up to
// WDB_WAIT_LIMIT_MS. A timeout declares B failed through b_failed() and returns VK_TIMEOUT.
VkResult b_queue_idle(MDev& md, VkQueue b_queue);
VkResult b_device_idle(MDev& md);
// Teardown of a B that is not in use (degraded / lost, or whose drain failed): bounded best-effort vkDeviceWaitIdle, then B's
// internal fences and stall objects are destroyed. false: B did not go idle in time; its objects were dropped without being
// destroyed and the caller must not destroy device B either. Never hangs.
bool b_teardown_unusable(MDev& md);
// Destroys queued for an abandoned B after b_teardown_unusable (the AFR teardown's): dropped, their handles kept referenced.
size_t b_abandon_deferred(MDev& md);
// WDB_TEST_B_ABANDON=hold: vkDestroyDevice with B in use stalls every B queue for good first (device.cpp before_device_destroy).
void test_abandon_hold(MDev& md);

// Invariant 22: after a degrade / loss nothing is destroyed, freed or reset on B until B is proven idle.
// b_settled: B may be given destroys, frees and resets now (in use, or out of use and proven idle; the first time it is found
// idle the deferred destroys run). Never blocks. b_defer: queues `e` when B is not settled (true); false: perform it on B now.
bool b_settled(MDev& md);
bool b_defer(MDev& md, const Deferred& e);
// B's per-queue mutex (every layer submit to a B queue takes it and re-checks b_usable() under it, invariant 9), taken
// bounded: mirror mode locks; afr mode waits in 50 ms slices while B is usable, at most WDB_WAIT_LIMIT_MS (then D1,
// reason b_queue_lock_timeout). false: not locked, B is out of use (handled like "B declared failed meanwhile").
bool b_queue_lock(MDev& md, VkQueue qb, std::unique_lock<wdb::UTimedMutex>* lk);
// A's result of a layer call on A: counts and logs a device loss (sync.cpp a_res). Returns r.
VkResult note_a_result(MDev& md, const char* what, VkResult r);
// D1 for a B failure the layer saw (sync.cpp b_fail).
VkResult fail_b(MDev& md, const char* what, const char* object, const char* reason, VkResult r, VkResult a_result);
// WDB_TEST_B_STALL=handover: a command buffer to put in front of the first AFR handover copy-out on B, or null.
VkCommandBuffer test_stall_handover(MDev& md, const QueueEntry& qe);

// AFR (P1 F10, L1): every A queue call in afr mode holds that queue's layer mutex. No-op without one (mirror mode). The
// wait is recorded per taker for AFR_STATS (aq_wait_us_*): the application's own calls and the layer's present thread.
enum class AqTaker : uint8_t { App, Pt };
class AqGuard {
public:
    explicit AqGuard(const QueueEntry& qe, AqTaker who = AqTaker::App) : m_(qe.aq) {
        if (!m_) return;
        afr::Stats& s = afr::stats();
        sync::LagHistogram& h = who == AqTaker::App ? s.aq_wait_app : s.aq_wait_pt;
        if (m_->try_lock()) {
            h.record(0);
            return;
        }
        const uint64_t t0 = mono_ns();
        m_->lock();
        h.record(mono_ns() - t0);
    }
    ~AqGuard() { release(); }
    // Unlocks early (idempotent).
    void release() {
        if (m_) m_->unlock();
        m_ = nullptr;
    }
    AqGuard(const AqGuard&) = delete;
    AqGuard& operator=(const AqGuard&) = delete;

private:
    wdb::UTimedMutex* m_;
};
// Every A queue's mutex of the device, in registration order (vkDeviceWaitIdle externally synchronises every queue, P1 O7).
class AqGuardAll {
public:
    explicit AqGuardAll(MDev& md) {
        {
            std::lock_guard<wdb::UMutex> lk(md.qmu);
            for (const QueueEntry& e : md.queues)
                if (e.aq) held_.push_back(e.aq);
        }
        // P9: the layer's own queue, unless it is an application queue already in the list (shared)
        if (md.own.aq && std::find(held_.begin(), held_.end(), md.own.aq) == held_.end()) held_.push_back(md.own.aq);
        for (wdb::UTimedMutex* m : held_) m->lock();
    }
    ~AqGuardAll() {
        for (auto it = held_.rbegin(); it != held_.rend(); ++it) (*it)->unlock();
    }
    AqGuardAll(const AqGuardAll&) = delete;
    AqGuardAll& operator=(const AqGuardAll&) = delete;

private:
    std::vector<wdb::UTimedMutex*> held_;
};

// Lookup hooks (the generated ones are declared in runtime.h): MDev* of a VkDevice / VkQueue / VkCommandBuffer.
MDev* md_of_device(VkDevice device);
MDev* md_of_queue(VkQueue q);
bool find_queue(MDev& md, VkQueue a, QueueEntry* out);
// Chaos exec (docs/CHAOS_EXEC.md 3.6.6): the B queue family of the layer's own B work for A family `a_family` (pools, ownership
// barriers, the transport's self-test); A's own family outside hetero. hetero::kNone when the pair maps no B family.
inline uint32_t b_family_of(const MDev& md, uint32_t a_family) {
    return hetero::b_family_or_same(md.hetero && md.hetero->pair ? &md.hetero->pair->queues : nullptr, a_family);
}

// Creates an object on A, then on B (when `in_mask` and the health of B allow it) with create(d, &handle), and wraps
// the pair. Partial failure is undone through destroy(d, handle) and the worse result is returned (invariant 7).
// The caller has already built whatever per-device create infos create() needs (it is called once per device).
// Chaos exec (H8, docs/CHAOS_EXEC.md 3.8.1 item 6): under hetero a B failure degrades B (chaos_create, what=`what`) and the object
// is wrapped on A alone with A's result; invariant 7 is unchanged everywhere else. `chaos_degrade` false (the host-memory rungs'
// imports, 3.7): a B failure is undone like anywhere else, because the caller falls back to the shadow rung with B still in use.
template <class H, class Create, class Destroy>
inline VkResult create_wrapped(const MDev& md, uint8_t in_mask, H* out, Create&& create, Destroy&& destroy, Wrapped** w_out = nullptr,
                               const char* what = "create", bool chaos_degrade = true) {
    uint8_t mask = in_mask;
    if (!md.b_usable()) mask = static_cast<uint8_t>(mask & kMaskA);
    H h[2] = {};
    VkResult r[2] = {VK_SUCCESS, VK_SUCCESS};
    for (uint32_t d = 0; d < 2; ++d) {
        if (((static_cast<uint32_t>(mask) >> d) & 1u) == 0) continue;
        const BSanctioned bs(d == 1);  // B was in use when `mask` was taken: in flight (runtime.h)
        r[d] = create(d, &h[d]);
        if (r[d] < 0) break;
    }
    if (chaos_degrade && md.report.caps.hetero && (mask & kMaskB) && r[0] >= 0 && h[0] && (r[1] < 0 || !h[1])) {
        if (h[1]) {
            const BSanctioned rb;
            destroy(1u, h[1]);
        }
        (void)b_failed(const_cast<MDev&>(md), what, r[1] < 0 ? r[1] : VK_ERROR_UNKNOWN, r[0], "chaos_create");
        mask = kMaskA;
        r[1] = VK_SUCCESS;
        h[1] = H{};
    }
    uint8_t ok = 0;
    for (uint32_t i = 0; i < 2; ++i)
        if (h[i] && r[i] >= 0) ok = static_cast<uint8_t>(ok | (1u << i));
    VkResult res = worse(r[0], r[1]);
    if (mask != 0 && ok == mask) {
        H w = new_wrapped<H>(handle_bits(h[0]), handle_bits(h[1]), mask);
        if (w) {
            *out = w;
            if (w_out) *w_out = as_wrapped(w);
            return res;
        }
        res = VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    const BSanctioned rollback;
    for (int i = 1; i >= 0; --i)
        if ((ok >> i) & 1u) destroy(static_cast<uint32_t>(i), h[i]);
    *out = H{};
    return res >= 0 ? VK_ERROR_UNKNOWN : res;
}

// Exception firewall for the hand-written commands (invariant 16): nothing the layer's own bookkeeping throws may
// unwind into the application. `fallback` is returned if f() throws.
template <class R, class F>
// Not noexcept: a forced unwind (pthread_exit / pthread_cancel of a thread blocked in the driver) passes through (guard.h).
inline R guard_ret(const char* where, R fallback, F&& f) {
    try {
        return f();
    }
    WDB_RETHROW_FORCED_UNWIND
    catch (const std::exception& e) {
        log_caught(where, e.what());
    } catch (...) {
        log_caught(where, "unknown exception");
    }
    return fallback;
}
template <class F>
inline void guard_void(const char* where, F&& f) {
    (void)guarded(where, static_cast<F&&>(f));
}

// Wrapped helpers -------------------------------------------------------------------------------------
template <class H>
inline Wrapped* checked(H h) {
    if (!h) return nullptr;
    Wrapped* w = as_wrapped(h);
    return w->magic_type == wrap_magic<H>() ? w : nullptr;
}
inline uint16_t wr_bits(const Wrapped* w) { return __atomic_load_n(&w->reserved, __ATOMIC_ACQUIRE); }
inline void wr_or(Wrapped* w, uint16_t m) { __atomic_fetch_or(&w->reserved, m, __ATOMIC_ACQ_REL); }
inline void wr_and_not(Wrapped* w, uint16_t m) { __atomic_fetch_and(&w->reserved, static_cast<uint16_t>(~m), __ATOMIC_ACQ_REL); }
inline void wr_store(Wrapped* w, uint16_t v) { __atomic_store_n(&w->reserved, v, __ATOMIC_RELEASE); }

}  // namespace wdb::mirror
