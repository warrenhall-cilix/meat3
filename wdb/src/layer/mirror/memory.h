// Mirror mode memory (docs/DESIGN.md D7, owner note 1): host-memory rung decision, shadow + dirty tracking, BDA pairing,
// and the memory properties / budget the application sees. Line formats: docs/MIRROR_LOG_FORMAT.md.
//
// The pure decision and arithmetic helpers are inline here so they can be unit-tested without a device.
#pragma once

#include <vulkan/vulkan.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>

#include "layer/mirror/topology.h"

namespace wdb::mirror {

struct MirrorDevice;
struct MDev;
struct Wrapped;

// Called at the start of every vkQueueSubmit / vkQueueSubmit2 (and any host-side signal that publishes CPU writes to
// the device), before any real submission: copies the dirty pages of every mapped shadow allocation of the device to
// its real mappings on A and on B. `appQueue` may be VK_NULL_HANDLE. Cheap when nothing is shadowed.
void mem_pre_submit(MirrorDevice* md, VkQueue appQueue);

// Called before vkSetEvent / vkSignalSemaphore(KHR) is forwarded: a host-side signal can release GPU work that reads upload memory the
// application wrote after the last submit (vkd3d-proton signals ID3D12Fence from the CPU this way). Same flush as mem_pre_submit for every
// queue of the device (the dirty pass is per device), counted as host_signal_passes.
void mem_pre_host_signal(MirrorDevice* md);

// WDB_VERIFY: called when work is observed complete on both devices (fence wait / status poll that covered B and the newest submit, or
// an idle wait). Compares a bounded sample of A's and B's results; never blocks (try-locks, at most WDB_VERIFY_SAMPLE pages). No-op
// without WDB_VERIFY=1 or while B does not execute. `force`: skip the minimum interval between checks (idle waits).
void mem_verify_complete(MDev* md, bool force, const Wrapped* const* fences = nullptr, uint32_t nfences = 0);

// Records that `fence` was submitted with the latest submit counter (WDB_VERIFY only). A non-forced check runs only when the fences it
// is handed are the newest submit: frames still in flight on the GPU write memory the check would compare.
void mem_note_fence_submit(MDev* md, const Wrapped* fence);

// MIRROR_STATS: dirty-pass figures since the previous snapshot (this call starts the next interval).
struct MemStatsView {
    const char* backend = "-";
    uint64_t passes = 0, pages = 0, bytes = 0, submits = 0;  // since the previous snapshot; submits = vkQueueSubmit* calls on A
    uint64_t pages_total = 0, bytes_total = 0;
    // BDA address pairing (alloc_paired): allocations B placed at A's address / refused there (b_exec=record_only) / out of memory
    uint64_t replay_paired = 0, replay_refused = 0, replay_oom = 0;
};
void mem_stats_snapshot(MDev& md, MemStatsView* v);

// Device lifetime (device.cpp): after B and the topology exist / before they are destroyed.
void mem_device_created(MDev& md);
void mem_device_destroying(MDev& md);
// Whether B is given the application's CPU writes into upload memory (afr.cpp: AFR needs them). False when no dirty tracker
// exists below a shadow / shared ceiling (MIRROR_DIRTY backend=none reason=acquire_failed: upload memory is A's only) and when
// the memory state is missing; true under direct_a, where B executes nothing anyway.
bool mem_b_gets_host_writes(const MDev& md);

// Ruling 61 (sparse.cpp): the allocation behind a VkDeviceMemory wrapper is one set of pages both devices map (the dmabuf / hostptr
// rungs), so a sparse bind there cannot be mirrored with B's own memory. False for device memory and every other rung.
bool mem_shared_pages(const Wrapped* mem);

// Per-wrapper teardown of Wrapped::ext for VkDeviceMemory, VkBuffer, VkImage and VkFramebuffer (objects.cpp wrapped_ext_free).
void wrapped_memory_free(Wrapped* w);

// vkSetDebugUtilsObjectNameEXT / vkDebugMarkerSetObjectNameEXT (objects.cpp): the name of a VkDeviceMemory or VkBuffer, kept for the
// GPU-write detector's log lines (name=). Other types are ignored.
void mem_note_name(MDev& md, VkObjectType type, uint64_t handle, const char* name);

// ---- Stage 2b P4: readback pairing (docs/stage2b/P4-results.md 6; afr_results.cpp) -------------------------------------------
// With results tracking a readback- or refused-class allocation is mapped whole on A and on B at vkAllocateMemory; the
// application's vkMapMemory returns the layer's A mapping. A buffer bound there resolves to its allocation and bytes.
namespace afr {
struct Span;
struct Footprint;
}
struct CbState;
struct RbTarget {
    enum State : uint8_t { Unpaired, Shadow, Paired };
    const void* alloc = nullptr;  // the allocation (MemExt*, an opaque key for afr_results.cpp)
    uint64_t bind_off = 0;        // where the buffer is bound in it
    uint64_t req_size = 0;        // A's memory requirements size of the buffer
    State state = Unpaired;
};
// `buf` is a VkBuffer wrapper with kFlagHostRead. False when the layer knows nothing of its memory (Unpaired then).
bool mem_rb_target(const Wrapped* buf, RbTarget* out);
// Copies n spans (allocation offsets) of `alloc` from B's mapping to A's: invalidate on B / flush on A for a side that is not
// coherent, memcpy in between. Returns the bytes copied, -1 when B is not usable (nothing copied). Called under ResDev::mu.
int64_t mem_rb_copy(MDev& md, const void* alloc, const afr::Span* spans, size_t n);

// ---- Stage 2b P10 (DECISIONS addendum 2, ruling 27): CPU-written cached memory reaches B ------------------------------------
// sync.cpp submit_impl, after mem_pre_submit and P4's plan, before B's half (any variant): copies the source ranges listed by
// the submitted command buffers (runtime.h csrc_*) from A's mapping to B's mapping of the same paired allocation, flushing B
// when its type is not coherent. Nothing unless the device copies cached sources (WDB_CACHED_SRC=auto, B executing work).
void mem_cached_src_submit(MDev& md, int kind, uint32_t n, const void* subs);
// A readback write in A's pass (afr_results.cpp rb_note, every mode while g_cached_src): the bytes are listed as GPU-written in
// the command buffer (cached_src_logic.h List::w). `fill`: vkCmdFillBuffer's (off, size), placed here against the buffer's size.
void csrc_write(CbState* st, VkBuffer dst, const afr::Footprint& fp, bool fill, uint64_t fill_off, uint64_t fill_size);
// Around a host wait that can prove GPU work done on A (fences, timeline waits, idle): begin returns the mark sequence before it,
// done records that every mark up to it is finished. Marks keep GPU-written bytes out of mem_cached_src_submit's copy.
uint64_t mem_host_sync_begin(MDev* md);
void mem_host_sync_done(MDev* md, uint64_t begun);

// ---- Review F3: GPU writes into shadowed upload memory, on evidence (gpu_written_logic.h, DESIGN.md invariant 20a) -----------------
// sync.cpp submit_impl, before A's half: the byte ranges of shadowed upload memory the submitted command buffers may write (resolved
// now from their lists) become a pending entry of the device's tracker, with the submit's fence and semaphore operations. Returns a
// token for mem_gw_submit_failed (0: the submit was not recorded). Costs one atomic load per submit while no recording ever listed anything.
uint64_t mem_gw_submit(MDev& md, VkQueue queue, int kind, uint32_t n, const void* subs, VkFence fence);
void mem_gw_submit_failed(MDev& md, VkQueue queue, uint64_t token);
// sync.cpp bind_sparse_impl, before A's half (ruling 61): the call's fence and semaphore operations, recorded while a submit's ranges
// are pending (gwr::Tracker::bind: a queue of its own, never ordered against the queue's command buffers). Returns a token for
// mem_gw_bind_failed (0: nothing recorded).
uint64_t mem_gw_bind_sparse(MDev& md, VkQueue queue, uint32_t n, const VkBindSparseInfo* infos, VkFence fence);
void mem_gw_bind_failed(MDev& md, uint64_t token);
// A binary semaphore that a present waited for (consumed) or an acquire signalled: the tracker forgets the signal it remembers for it.
void mem_gw_binary_elsewhere(MDev* md, const VkSemaphore* sems, uint32_t n);
// sync.cpp note_lost (side A): device A was lost; nothing pending is merged and nothing more is listed (A's memory holds no defined
// results any more).
void mem_gw_a_lost(MDev* md);
// sync.cpp vkQueuePresentKHR: one application present (MIRROR_GPU_WRITTEN's per-frame figures; one relaxed add).
void mem_note_present(MDev* md);
// Completion points the application can observe (after A's wait succeeded): fences seen signalled (`all`: every fence of the call;
// else the ones A reports signalled), timeline values reached, a queue or the device idle. The ranges of every submit now known done
// are merged from A into the shadow once. Nothing pending: one atomic load.
void mem_gw_fences_done(MDev* md, const VkFence* fences, uint32_t n, bool all);
void mem_gw_timeline(MDev* md, const VkSemaphore* sems, const uint64_t* values, uint32_t n);
void mem_gw_queue_idle(MDev* md, VkQueue queue);
void mem_gw_device_idle(MDev* md);
// Review F13 (afr_bufreg.cpp note_storage): the buffer's "already noted" mark, read and raised without the registry's lock (null:
// the buffer has no BufExt; the registry gives every storage buffer one while it is on).
std::atomic<uint8_t>* mem_bufreg_mark(const Wrapped* buf);
// afr_results.cpp rb_note: a transfer into a buffer bound to upload-class memory; its bytes are listed when the memory is shadowed.
void shw_xfer(CbState* st, VkBuffer dst, const afr::Footprint& fp, bool fill, uint64_t fill_off, uint64_t fill_size);

// ---- decision tables (unit-tested) -------------------------------------------------------------------------------------

// WDB_TEST_MEM tokens that change the classification (testing only; topology.h test_mem_has).
struct MemTestFlags {
    bool shadow_cached = false;  // HOST_CACHED types are classified as upload (lavapipe has no other kind); implies non-coherent
    bool refuse = false;         // every upload type is refused (A direct, B stale)
    bool no_shared = false;      // the shared rungs (dmabuf / hostptr) are never used: the ceiling is capped at shadow
};

// The WDB_TEST_MEM tokens above, matched as whole tokens. `shadow` means "the shadow rung" (decided 2026-11-17, DESIGN.md): besides
// keeping record_only off direct_a (ProbeInput::force_shadow) it caps the shared rungs exactly as no_shared does. Without the cap a
// driver whose dma-buf or host-pointer probe passes (RADV) took the dmabuf rung and a "shadow" test silently tested shared memory.
inline MemTestFlags mem_test_flags(const std::string& test_mem) {
    MemTestFlags t;
    t.shadow_cached = test_mem_has(test_mem, "shadow_cached");
    t.refuse = test_mem_has(test_mem, "refuse");
    t.no_shared = test_mem_has(test_mem, "no_shared") || test_mem_has(test_mem, "shadow");
    return t;
}

// What a memory type is to the mirror, from A's property flags (decided before the rung):
//   device    not host visible: nothing to copy
//   upload    host visible, not cached: the CPU writes, the GPU reads (the D3D12 UPLOAD contract). The only class that is
//             shadowed or shared (invariant 18)
//   readback  host visible and HOST_CACHED: the GPU writes, the CPU reads. A is mapped directly; B's copy is private and stale
//   refused   host visible plus a flag under which a shadow would be wrong (device-coherent / uncached AMD, protected, RDMA):
//             mapped like readback (A direct, B private and stale), counted and logged (MIRROR_MEM_REFUSE)
enum class MemClass : uint8_t { Device, Upload, Readback, Refused };
inline const char* to_string(MemClass c) {
    switch (c) {
        case MemClass::Device: return "device";
        case MemClass::Upload: return "upload";
        case MemClass::Readback: return "readback";
        case MemClass::Refused: return "refused";
    }
    return "?";
}

constexpr VkMemoryPropertyFlags kRefuseFlags = VK_MEMORY_PROPERTY_DEVICE_COHERENT_BIT_AMD | VK_MEMORY_PROPERTY_DEVICE_UNCACHED_BIT_AMD |
                                               VK_MEMORY_PROPERTY_PROTECTED_BIT | VK_MEMORY_PROPERTY_RDMA_CAPABLE_BIT_NV;

struct MemClassification {
    MemClass cls = MemClass::Device;
    VkMemoryPropertyFlags refuse_bit = 0;  // refused: the (lowest) flag that refused it; 0 = the `refuse` test token
    bool reclassified = false;             // shadow_cached made a HOST_CACHED type upload (the layer treats it as non-coherent)
};

// Refusal is checked first: a refusing flag wins over HOST_CACHED and over every test token.
inline MemClassification classify_mem(VkMemoryPropertyFlags flags, MemTestFlags test) {
    MemClassification c;
    if (!(flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) return c;
    if (const VkMemoryPropertyFlags r = flags & kRefuseFlags) {
        c.cls = MemClass::Refused;
        c.refuse_bit = r & (~r + 1);
        return c;
    }
    if (flags & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) {
        if (!test.shadow_cached) {
            c.cls = MemClass::Readback;
            return c;
        }
        c.reclassified = true;
    }
    c.cls = test.refuse ? MemClass::Refused : MemClass::Upload;
    return c;
}

// The `reason=` of MIRROR_MEM_REFUSE.
inline const char* refuse_reason(VkMemoryPropertyFlags bit) {
    switch (bit) {
        case VK_MEMORY_PROPERTY_DEVICE_COHERENT_BIT_AMD: return "device_coherent_amd";
        case VK_MEMORY_PROPERTY_DEVICE_UNCACHED_BIT_AMD: return "device_uncached_amd";
        case VK_MEMORY_PROPERTY_PROTECTED_BIT: return "protected";
        case VK_MEMORY_PROPERTY_RDMA_CAPABLE_BIT_NV: return "rdma_capable_nv";
        case 0: return "test_refuse";
    }
    return "?";
}

struct AllocDecision {
    bool host_visible = false;
    bool readback = false;                // readback class: the application maps A's real memory; B's copy is stale
    bool refused = false;                 // refused class: mapped like readback, counted as refused
    bool refused_direct = false;          // a refusing type under direct_a: mapped from A like every type there, not counted as refused
    bool reclassified = false;            // shadow_cached made a HOST_CACHED type upload (copied as non-coherent)
    HostRung rung = HostRung::Shadow;     // only meaningful for upload memory
    bool upload() const { return host_visible && !readback && !refused; }
    bool shadowed() const { return upload() && rung == HostRung::Shadow; }
    bool shared() const { return upload() && (rung == HostRung::Dmabuf || rung == HostRung::Hostptr); }
    bool direct() const { return upload() && rung == HostRung::DirectA; }  // record_only B: A's real memory
};

// Per allocation, from A's property flags of the chosen memory type: classify_mem first, then, for upload memory only, the
// rung. The device-level rung is a ceiling: direct_a (record_only B) maps A's real memory; shadow shadows (with twin-diff
// write-back); dmabuf / hostptr share the memory only without DEVICE_ADDRESS (host_rung_for_alloc: RADV ignores
// opaqueCaptureAddress on import), otherwise shadow. `no_shared` caps the ceiling at shadow. Refusal only matters where the
// rung would shadow or share: under direct_a a refusing type is mapped from A like every other type (refused_direct).
inline AllocDecision decide_alloc(VkMemoryPropertyFlags flags, bool has_device_address, HostRung device_rung, MemTestFlags test = {}) {
    AllocDecision d;
    const MemClassification c = classify_mem(flags, test);
    d.host_visible = c.cls != MemClass::Device;
    d.readback = c.cls == MemClass::Readback;
    d.refused = c.cls == MemClass::Refused;
    d.reclassified = c.reclassified;
    if (d.refused && device_rung == HostRung::DirectA) {
        d.refused = false;
        d.refused_direct = true;
        d.rung = HostRung::DirectA;
        return d;
    }
    if (c.cls != MemClass::Upload) return d;
    HostRung ceiling = device_rung;
    if (test.no_shared && (ceiling == HostRung::Dmabuf || ceiling == HostRung::Hostptr)) ceiling = HostRung::Shadow;
    d.rung = host_rung_for_alloc(ceiling, has_device_address);
    return d;
}

// AFR (docs/AFR.md addendum 2): is a buffer bound to this allocation a readback destination (kFlagHostRead)? Yes when A's
// type is HOST_CACHED (readback class, or upload only because WDB_TEST_MEM=shadow_cached reclassified it), when it is refused,
// and when upload memory got the readback mechanics because no dirty tracker exists: the CPU reads A's real memory in all of
// these. Not plain upload memory and not ReBAR types (flagging those would put most command buffers on both devices).
inline bool afr_host_read(MemClass cls, bool reclassified, bool readback) {
    return cls == MemClass::Readback || cls == MemClass::Refused || reclassified || readback;
}

// A direct_a ceiling never shadows anything and is never left at run time (a later switch to record_only keeps the ceiling
// it started from), so no dirty tracker, hence no userfaultfd and no uffd handler thread, is created for it.
inline bool dirty_tracker_needed(HostRung ceiling) { return ceiling != HostRung::DirectA; }

// vkMapMemory(offset, size) against an allocation of `alloc_size`: the window inside the allocation.
struct MapWindow {
    bool ok = false;
    uint64_t off = 0, size = 0;
};
inline MapWindow map_window(uint64_t alloc_size, uint64_t offset, uint64_t size) {
    MapWindow w;
    if (offset >= alloc_size) return w;
    if (size == VK_WHOLE_SIZE) size = alloc_size - offset;
    if (size == 0 || size > alloc_size - offset) return w;
    w.ok = true;
    w.off = offset;
    w.size = size;
    return w;
}

// A byte range widened for vkFlush / vkInvalidateMappedMemoryRanges: offset down and size up to the atom, the end clipped
// to the allocation (the spec accepts a size that is not a multiple of the atom when the range ends at the allocation's end).
struct AtomRange {
    uint64_t off = 0, size = 0;
};
inline AtomRange atom_align(uint64_t off, uint64_t len, uint64_t atom, uint64_t alloc_size) {
    AtomRange r;
    if (atom == 0) atom = 1;
    if (off >= alloc_size || len == 0) return r;
    r.off = off / atom * atom;
    uint64_t end = (off + len + atom - 1) / atom * atom;
    if (end > alloc_size) end = alloc_size;
    r.size = end - r.off;
    return r;
}

// ---- per memory class outcome counters (pre-mortem 2; MIRROR_MEM, appended) ------------------------------------------------
// What happened to each host-visible allocation, by memory class: "rebar" = DEVICE_LOCAL|HOST_VISIBLE (resizable BAR),
// "host" = HOST_VISIBLE without DEVICE_LOCAL (GTT / system memory). Outcomes: shared (dmabuf / hostptr rung, one memory
// seen by both), shadowed (the shadow rung chosen up front), fallback (a shared rung was tried and failed, so shadowed:
// e.g. a cross-device dma-buf import of a VRAM BO, which the importer sees as GTT only), other (readback, refused,
// direct_a, no tracker: B's copy is private or unused). host_rung in MIRROR_TOPOLOGY / MIRROR_MEM_INIT is the CEILING;
// these counters say what each class really got.
enum class HostClass : uint8_t { Rebar = 0, Host = 1 };
enum class AllocOutcome : uint8_t { Shared = 0, Shadowed = 1, Fallback = 2, Other = 3 };
inline HostClass host_class(VkMemoryPropertyFlags pf) {
    return (pf & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) ? HostClass::Rebar : HostClass::Host;
}
inline AllocOutcome alloc_outcome(bool shared_done, bool fell_back, bool shadowed) {
    if (shared_done) return AllocOutcome::Shared;
    if (shadowed) return fell_back ? AllocOutcome::Fallback : AllocOutcome::Shadowed;
    return AllocOutcome::Other;
}

// ---- memory properties and budget (instance.cpp) -----------------------------------------------------------------------

inline uint32_t clamp_budget_pct(int64_t v) { return v < 1 ? 1u : v > 100 ? 100u : static_cast<uint32_t>(v); }
// D7: halve in same-device mode (A and B share one GPU's memory), nothing otherwise. The owner's fallback is 75.
inline uint32_t default_budget_pct(bool same_device) { return same_device ? 50u : 100u; }
inline uint64_t scale_bytes(uint64_t v, uint32_t pct) { return v / 100 * pct + v % 100 * pct / 100; }

inline void scale_heaps(VkPhysicalDeviceMemoryProperties* mp, uint32_t pct) {
    if (pct >= 100) return;
    for (uint32_t i = 0; i < mp->memoryHeapCount && i < VK_MAX_MEMORY_HEAPS; ++i) mp->memoryHeaps[i].size = scale_bytes(mp->memoryHeaps[i].size, pct);
}
// An explicitly set WDB_BUDGET_PCT (the integer Config::get_int parsed): the percentage when it is in 1..100, else none.
// Recon scales only with an explicit value (owner note 5: the budget check before any mirror run); unset changes nothing.
inline std::optional<uint32_t> explicit_budget_pct(std::optional<int64_t> v) {
    if (!v || *v < 1 || *v > 100) return std::nullopt;
    return static_cast<uint32_t>(*v);
}
// Pre-mortem 3: two cards share one system RAM. Every heap that is not DEVICE_LOCAL (RADV's GTT heap) is A's view of host
// memory that B's mirrors of readback / GTT allocations, B's AFR proxies and transport slots, and the shadows and twins also
// draw on, none of which A's driver counts. The conservative rule: on two physical devices the application sees those heaps
// (size and VK_EXT_memory_budget heapBudget) at kHostBudgetPctTwoCard percent, or at the WDB_BUDGET_PCT value when that is
// lower; WDB_BUDGET_PCT_HOST (1..100) overrides. DEVICE_LOCAL heaps keep budget_pct. One card (same_device): every heap at
// budget_pct, as before (the host heap was already halved there by D7).
inline constexpr uint32_t kHostBudgetPctTwoCard = 50;
inline uint32_t default_budget_pct_host(bool same_device, uint32_t budget_pct) {
    if (same_device) return budget_pct;
    return budget_pct < kHostBudgetPctTwoCard ? budget_pct : kHostBudgetPctTwoCard;
}
inline uint32_t heap_pct(const VkMemoryHeap& h, uint32_t pct, uint32_t pct_host) {
    return (h.flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) ? pct : pct_host;
}
// scale_heaps / scale_budget per heap class. `mp` must still carry the heap flags (it is the shown properties).
inline void scale_heaps_split(VkPhysicalDeviceMemoryProperties* mp, uint32_t pct, uint32_t pct_host) {
    for (uint32_t i = 0; i < mp->memoryHeapCount && i < VK_MAX_MEMORY_HEAPS; ++i) {
        const uint32_t p = heap_pct(mp->memoryHeaps[i], pct, pct_host);
        if (p < 100) mp->memoryHeaps[i].size = scale_bytes(mp->memoryHeaps[i].size, p);
    }
}
inline void scale_budget_split(VkPhysicalDeviceMemoryBudgetPropertiesEXT* b, const VkPhysicalDeviceMemoryProperties& mp, uint32_t pct,
                               uint32_t pct_host) {
    for (uint32_t i = 0; i < mp.memoryHeapCount && i < VK_MAX_MEMORY_HEAPS; ++i) {
        const uint32_t p = heap_pct(mp.memoryHeaps[i], pct, pct_host);
        if (p < 100) b->heapBudget[i] = scale_bytes(b->heapBudget[i], p);
    }
}
// VK_EXT_memory_budget: the budget scales like the heap; the usage stays what the driver reports.
inline void scale_budget(VkPhysicalDeviceMemoryBudgetPropertiesEXT* b, uint32_t heap_count, uint32_t pct) {
    if (pct >= 100) return;
    for (uint32_t i = 0; i < heap_count && i < VK_MAX_MEMORY_HEAPS; ++i) b->heapBudget[i] = scale_bytes(b->heapBudget[i], pct);
}
// The per-heap fields of MIRROR_BUDGET (mirror) and BUDGET (recon): " h<i>_real_size=.. h<i>_size=.." and, with VK_EXT_memory_budget,
// " h<i>_real_budget=.. h<i>_budget=.. h<i>_usage=..". `real*` is what the driver reported, `shown*` what the application gets.
inline std::string budget_fields(const VkPhysicalDeviceMemoryProperties& real, const VkPhysicalDeviceMemoryProperties& shown,
                                 const VkPhysicalDeviceMemoryBudgetPropertiesEXT* real_b, const VkPhysicalDeviceMemoryBudgetPropertiesEXT* shown_b) {
    std::string out;
    char buf[160];
    for (uint32_t i = 0; i < real.memoryHeapCount && i < VK_MAX_MEMORY_HEAPS; ++i) {
        std::snprintf(buf, sizeof buf, " h%u_real_size=%llu h%u_size=%llu", i, static_cast<unsigned long long>(real.memoryHeaps[i].size), i,
                      static_cast<unsigned long long>(shown.memoryHeaps[i].size));
        out += buf;
        if (real_b && shown_b) {
            std::snprintf(buf, sizeof buf, " h%u_real_budget=%llu h%u_budget=%llu h%u_usage=%llu", i, static_cast<unsigned long long>(real_b->heapBudget[i]), i,
                          static_cast<unsigned long long>(shown_b->heapBudget[i]), i, static_cast<unsigned long long>(shown_b->heapUsage[i]));
            out += buf;
        }
    }
    return out;
}

// WDB_HIDE_REBAR=1: a device-local memory type loses its host-visible / coherent / cached bits (the type stays, so type
// indices do not move). Returns the number of types changed.
inline uint32_t hide_rebar(VkPhysicalDeviceMemoryProperties* mp) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < mp->memoryTypeCount && i < VK_MAX_MEMORY_TYPES; ++i) {
        VkMemoryPropertyFlags& f = mp->memoryTypes[i].propertyFlags;
        if ((f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) && (f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) {
            f &= ~static_cast<VkMemoryPropertyFlags>(VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
            ++n;
        }
    }
    return n;
}

// WDB_TEST_MEM=noncoherent: the types that would be shadowed (host-visible and not HOST_CACHED, or any host-visible one with
// shadow_cached) are shown to the application without HOST_COHERENT, so that a spec-conforming application flushes and invalidates
// (the layer's own copies already treat them as non-coherent). Returns the number of types changed.
inline uint32_t test_hide_coherent(VkPhysicalDeviceMemoryProperties* mp, bool shadow_cached) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < mp->memoryTypeCount && i < VK_MAX_MEMORY_TYPES; ++i) {
        VkMemoryPropertyFlags& f = mp->memoryTypes[i].propertyFlags;
        if (!(f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) || !(f & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) continue;
        if ((f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) && !shadow_cached) continue;
        f &= ~static_cast<VkMemoryPropertyFlags>(VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        ++n;
    }
    return n;
}

}  // namespace wdb::mirror
