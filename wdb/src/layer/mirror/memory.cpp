// Mirror mode, memory and resources (docs/DESIGN.md D7, owner note 1). Every allocation is made on both devices; buffers
// and images are created on both and their memory requirements compared; binds go to both.
//
// Host-visible memory has a per-allocation rung, decided at vkAllocateMemory (memory.h decide_alloc):
//   shadow    (baseline, upload memory only) the application gets an anonymous page-aligned mapping from vkMapMemory; the pages
//             it dirties (dirty.h) are diffed byte by byte against a private twin and only the changed bytes are written to the
//             real mappings on A and on B (writeback.h) by mem_pre_submit(), and on flush / unmap. GPU writes into the same
//             pages survive. vkInvalidateMappedMemoryRanges refreshes twin and shadow from A.
//   readback  HOST_CACHED types: the application maps A's real memory directly; B's copy is stale (accepted by the spec), except
//             for the bytes A's transfer commands read from it (Stage 2b P10: copied from A's mapping to B's at every submit
//             while B executes work, mem_cached_src_submit; the allocation is then mapped whole on A and B, as for P4).
//   refused   types a shadow would get wrong (memory.h classify_mem: device-coherent / uncached AMD, protected, RDMA): mapped
//             like readback, counted and logged (MIRROR_MEM_REFUSE).
//   direct_a  B only records (b_exec=record_only, topology.h): every host-visible type is mapped from A's real memory, with
//             no shadow, no dirty tracking and no copies; B's copy is never written (B executes nothing that reads it).
//   dmabuf / hostptr (optimisation, only where the topology probe proved it and the allocation has no DEVICE_ADDRESS): the
//             memory is exported from A and imported on B (or one host pointer is imported on both); the application maps
//             A's mapping; buffers bound to it are marked kFlagSharedHost so B never writes it.
// GPU-write detector (WP11b): buffers and images bound to upload-class memory (any rung) carry kFlagUploadClass; A's GPU writes
// into them (note_gpu_write: transfer / image / attachment / transform feedback destinations, at record time) and storage
// descriptors naming them (note_storage_bind) are counted, logged once per allocation and mark the pages (MemExt::gpu_pages)
// that the WDB_TEST_MEM=verify comparison then skips.
// GPU writes into shadowed upload memory (DESIGN.md invariant 20a, review F3): only on evidence, per submit. A's recording lists
// the bytes its transfers write (shw_xfer, exact), its image / attachment destinations, and the (descriptor set, pipeline) pairs of
// draws and dispatches whose pipeline may write a storage binding of a bound set holding upload-class descriptors (shw_work_slow);
// mem_gw_submit resolves them into ranges before A's half and hands them to MemDev::gwq (gpu_written_logic.h), with the submit's
// queue serial, fence and semaphore operations; the completion points (mem_gw_fences_done, mem_gw_timeline, mem_gw_queue_idle,
// mem_gw_device_idle) merge the ranges of every submit they prove done, once (shadow_invalidate). A descriptor write alone
// reclassifies nothing. Under vkd3d-proton an upload buffer without TRANSFER_DST is a D3D12 UPLOAD-heap buffer, never GPU-written
// (d3d_upload_buffer). A GPU write into a shadowed allocation whose merge is impossible: MIRROR_ASSERT (invariant 19).
// Concurrency: g_pass_mu serialises the dirty passes, the per-device region lists and unmap/free of shadows. Nothing writes
// a shadow page while holding it (a write to a protected page can fault into the uffd_sync handler thread); the completion-point
// merge takes its ranges from MemDev::gwq under gwq_mu (a leaf), marks the regions busy (MemExt::gr_merging; shadow_teardown
// removes the region from gwq under the same lock, then waits) and merges with no lock but wb_mu. MemExt::wb_mu
// serialises a region's write-back with its invalidate (twin and shadow refreshed from one read of A); lock order
// g_pass_mu -> wb_mu. The invalidate writes the shadow under wb_mu only: the uffd_sync handler takes neither lock (only
// the tracker's own mutex, which no holder of wb_mu waits for), so the fault always resolves.
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include <vulkan/utility/vk_format_utils.h>

#include "generated/mirror_cmds.h"
#include "generated/mirror_unwrap.h"
#include "layer/mirror/afr_results.h"
#include "layer/mirror/afr_depsync.h"
#include "layer/mirror/cached_src_logic.h"
#include "layer/mirror/capture_replay.h"
#include "layer/mirror/chain.h"
#include "layer/mirror/dep.h"
#include "layer/mirror/afr_bufreg.h"
#include "layer/mirror/dirty.h"
#include "layer/mirror/gpu_written_logic.h"
#include "layer/mirror/host_import_logic.h"
#include "layer/mirror/memory.h"
#include "layer/mirror/sparse.h"
#include "layer/mirror/state.h"
#include "layer/mirror/storage_rw.h"
#include "layer/mirror/writeback.h"
#include "layer/mirror/xfer_logic.h"

namespace wdb::mirror {

// ---- per device / per allocation state -----------------------------------------------------------------------------------

// Wrapped::ext of a VkDeviceMemory with a host-visible type.
struct MemExt {
    MDev* md = nullptr;
    uint64_t mem[2] = {0, 0};  // the real handles on A and B (the dirty copies flush the real ranges)
    VkDeviceSize size = 0;
    uint32_t type_index = 0;
    HostRung rung = HostRung::Shadow;
    MemClass cls = MemClass::Device;  // classify_mem of A's type (upload: buffers / images bound here get kFlagUploadClass)
    bool reclassified = false;        // WDB_TEST_MEM=shadow_cached made a HOST_CACHED type upload
    bool readback = false, refused = false, shared = false, shadowed = false;
    bool coherent[2] = {false, false};  // per side, from A's type and B's matched type (a non-coherent side is flushed / invalidated)
    uint8_t* shadow = nullptr;  // shadow rung: what the application maps (page-aligned, shadow_len bytes)
    size_t shadow_len = 0;
    uint8_t* twin = nullptr;    // shadow rung: what A and B were last given (shadow_len bytes, private, never tracked)
    std::mutex wb_mu;           // write-back vs invalidate of this region (lock order: g_pass_mu -> wb_mu)
    uint8_t* real[2] = {nullptr, nullptr};  // persistent internal mappings of the real memory (shadow rung)
    dirty::Range* range = nullptr;          // null: not tracked (every page is copied on every pass)
    std::atomic<bool> app_mapped{false};
    bool listed = false;                    // on MemDev::head from shadow_create to shadow_teardown, like the tracker range (g_pass_mu)
    bool mapped_once = false;               // the application mapped it at least once (g_pass_mu; WDB_VERIFY compares only those)
    MemExt* prev = nullptr;
    MemExt* next = nullptr;
    uint8_t* host_ptr = nullptr;  // hostptr rung: the imported allocation, unmapped when the wrapper is released
    size_t host_len = 0;
    // diagnosis and WDB_VERIFY
    uint32_t id = 0;                              // allocation id in the logs (alloc=<id>)
    std::atomic<uint8_t*> a_map{nullptr};         // shared rungs: A's mapping of byte 0 while the application has the memory mapped
    std::atomic<bool> gpu_write_logged{false};    // MIRROR_ASSERT shadow_gpu_write / MIRROR_UPLOAD_GPU_WRITE was logged for this allocation
    std::atomic<bool> storage_logged{false};      // MIRROR_SHADOW_STORAGE_BIND was logged
    std::atomic<bool> uav_logged{false};          // MIRROR_SHADOW_UAV_BIND was logged
    // Ruling 60, U3 and review F3 (gpu_written_logic.h): a submit had evidence that the GPU writes this shadowed upload allocation
    // (set once, for MIRROR_SHADOW_GPU_READBACK). What is merged, and when, is per submit: MemDev::gwq.
    std::atomic<bool> gpu_readback{false};
    std::atomic<uint32_t> gr_merging{0};  // completion-point merges that took ranges of this region from MemDev::gwq (shadow_teardown waits)
    std::atomic<bool> gw_gone{false};      // shadow_teardown took it out of MemDev::gwq (under gwq_mu): a submit's resolve skips it
    // The application mapped it at least once (set by shadow_map; seq_cst with gpu_readback). Until then a completion point merges
    // nothing of it (nobody can read the shadow; images in host-visible memory on lavapipe were merged whole every frame); the first
    // map of an allocation with evidence of GPU writes merges all of it once instead.
    std::atomic<bool> gw_mapped{false};
    std::atomic<uint64_t> gpu_writes{0};          // commands on A that wrote a buffer / image bound here (upload class)
    dirty::PageBits gpu_pages;                    // upload class under WDB_TEST_MEM=verify: pages a detected (or possible) GPU write covered; verify skips them
    char name[64] = {};                           // debug name (mem_note_name; g_name_mu), "" = none
    std::atomic<bool> verify_volatile{false};     // holds data that legitimately differs between A and B (query results): never compared
    uint64_t last_copy_after_submit = 0;          // a_submits when the last dirty pass copied pages here (g_pass_mu)
    size_t run_first = 0, run_count = 0;          // the most recent copied run of pages (g_pass_mu)
    bool run_recent = false;                      // run_* was set since the last verify check
    // Stage 2b P4 (results tracking): readback / refused memory mapped whole on A and B by the layer for the allocation's life;
    // the application's map returns rb_map[0] + offset, and B's bytes of B-only work are copied from rb_map[1] (mem_rb_copy).
    bool rb_paired = false;
    uint8_t* rb_map[2] = {nullptr, nullptr};
    std::atomic<bool> rb_app_mapped{false};  // bookkeeping only
    // Stage 2b P10: GPU-written ranges of submits not yet known done on A (MemDev::csrc_mu); gw_newest: their newest sequence,
    // read without the lock (nothing live while it is <= MemDev::gw_done).
    csrc::Marks gw;
    std::atomic<uint64_t> gw_newest{0};
};

struct Twin;
// Wrapped::ext of a VkBuffer: what a buffer bound to shadowed / shared host memory needs (shadow-GPU-write accounting, the WDB_VERIFY twin).
struct BufExt {
    MDev* md = nullptr;
    VkDeviceSize size = 0;          // WDB_VERIFY only (0 otherwise)
    Wrapped* mem = nullptr;         // the VkDeviceMemory wrapper it is bound to (checked by magic before use)
    VkDeviceSize bind_off = 0;
    VkDeviceSize req_size = 0;      // upload class: A's memory requirements size, the bytes a GPU write may cover
    VkBufferUsageFlags2 usage = 0;  // review F3: the creation usage, kept when it has SHADER_DEVICE_ADDRESS or lacks TRANSFER_DST
    bool usage_known = false;
    std::atomic<uint8_t> bufreg_how{0};  // review F13: afr::bufreg::How already noted for this buffer (its lock-free fast path)
    Twin* twin = nullptr;           // WDB_VERIFY: B-private stand-in for a write into shared host memory (MemDev::twin_mu)
    char name[64] = {};             // debug name (mem_note_name; g_name_mu)
};

// WDB_VERIFY: a buffer on B that receives B's transfer writes meant for a shared-host buffer. Starts filled with kTwinSentinel, so
// that the bytes B wrote can be told from those it did not.
struct Twin {
    Wrapped* dst = nullptr;         // the application's buffer wrapper
    VkBuffer buf = VK_NULL_HANDLE;  // on B
    VkDeviceMemory mem = VK_NULL_HANDLE;
    uint8_t* map = nullptr;
    VkDeviceSize size = 0;
    VkDeviceSize cursor = 0;        // next byte to compare
    std::atomic<bool> dirty{false}; // a redirected command wrote into it since the last full comparison
};

// Wrapped::ext of a VkImage on a device whose host rung may be shared: OPTIMAL images bound to shared memory get private
// memory on B.
struct ImageExt {
    MDev* md = nullptr;
    bool optimal = false;
    uint64_t priv_b = 0;  // VkDeviceMemory on B, 0 = none
    Wrapped* mem = nullptr;     // upload class: the VkDeviceMemory wrapper it is bound to (checked by magic before use)
    VkDeviceSize bind_off = 0;
    VkDeviceSize req_size = 0;  // upload class: A's memory requirements size, the bytes a GPU write may cover
    bool linear_differ = false; // chaos exec (3.5.1): a LINEAR image whose A and B layouts differ (degrades B when bound to host-visible memory)
};

// Wrapped::ext of a VkFramebuffer with at least one upload-class attachment (note_upload_framebuffer): those views.
struct FbExt {
    std::vector<Wrapped*> views;  // VkImageView wrappers (checked by magic before use)
};

struct MemDev {
    VkPhysicalDeviceMemoryProperties mem_a{};  // A's real properties (what the app sees may be scaled: instance.cpp)
    VkPhysicalDeviceMemoryProperties mem_b{};
    VkDeviceSize atom = 1;                     // nonCoherentAtomSize
    uint64_t host_align = 0;                   // minImportedHostPointerAlignment, 0 = hostptr unusable
    uint32_t hostptr_types = 0xffffffffu;      // hostptr ceiling: A's types a host-pointer import can hold (host_import_logic.h)
    bool hostptr_probed = false;               // ... from a probe (MIRROR_MEM_INIT hostptr_types=)
    HostRung ceiling = HostRung::Shadow;       // what the capability probe allows (device level)
    MemTestFlags test;                                                              // WDB_TEST_MEM: shadow_cached, refuse, no_shared
    bool test_shadow_cached = false, test_noncoherent = false, test_verify = false;  // WDB_TEST_MEM
    bool test_no_gpu_readback = false;  // WDB_TEST_MEM=no_gpu_readback: ruling 60's U3 reclassification off (the bench's negative control)
    bool test_dirty_init = false;  // WDB_TEST_MEM=dirty_init: real memory starts as 0xA5 garbage, upload (zeroing) init even with shadow_cached
    uint64_t v_pages = 0, v_mismatch_a = 0, v_mismatch_b = 0;                       // verify mode (g_pass_mu)
    uint64_t v_skipped_gpu_pages = 0;  // verify mode: pages not compared because the GPU-write detector marked them (gpu_pages)
    dirty::Tracker* tracker = nullptr;
    MemExt* head = nullptr;                    // regions with a shadow (g_pass_mu)
    std::atomic<uint32_t> mapped_regions{0};
    std::atomic<uint64_t> allocs_shadow{0}, allocs_readback{0}, allocs_shared{0}, allocs_direct{0}, allocs_plain{0}, rung_fallbacks{0}, allocs_refused{0};
    std::atomic<uint64_t> allocs_dmabuf{0}, allocs_hostptr{0};  // the shared allocations by rung (host_rung_used)
    std::atomic<uint64_t> allocs_no_tracker{0};  // upload allocations mapped from A directly because no dirty tracker exists
    std::atomic<uint32_t> refuse_logged{0};    // memory types MIRROR_MEM_REFUSE was logged for (one bit per type)
    std::atomic<uint64_t> shadow_bytes{0};     // live shadow bytes (virtual)
    std::atomic<uint64_t> init_zero_ns{0}, init_zero_ns_max{0};  // zeroing A's and B's real memory when a shadow is set up
    // Pre-mortem 1 and 2 (MIRROR_MEM, appended): B's share of the zeroing, the shadows made over the device's life, and what
    // each host-visible allocation got by memory class ([HostClass][AllocOutcome]).
    std::atomic<uint64_t> init_zero_b_ns{0}, init_zero_b_ns_max{0};
    std::atomic<uint64_t> shadows_created{0}, shadow_created_bytes{0}, shadow_bytes_hwm{0};
    std::atomic<uint64_t> by_class[2][4] = {};
    std::mutex fallback_log_mu;
    std::vector<std::string> fallback_logged;  // "<type>:<reason>" already WARNed (fallback_log_mu)
    std::atomic<uint64_t> flush_calls{0}, flush_pages{0}, inv_calls{0}, inv_bytes{0}, b_map_failures{0};
    // Ruling 60, U3 and review F3: shadowed allocations a submit had evidence of GPU writes for (MemExt::gpu_readback), and the
    // completion-point merges: ranges merged and their bytes.
    std::atomic<uint32_t> gpu_readback_allocs{0};
    std::atomic<uint64_t> gpu_readback_merges{0}, gpu_readback_bytes{0};
    // Review F3 (gpu_written_logic.h): the submits whose command buffers may write shadowed upload memory, and what the host can
    // learn about their completion. gwq_mu is a leaf: no Vulkan call and no other lock under it. gwq_pending mirrors
    // gwq.pending() for the completion points' fast path (0: a completion point does nothing at all).
    std::mutex gwq_mu;
    gwr::Tracker gwq;
    std::atomic<uint32_t> gwq_pending{0};
    // Bumped under gwq_mu by every shadow_teardown (after gw_gone is set): a submit that resolved its ranges without the lock checks it
    // under the lock, so an allocation torn down meanwhile never enters gwq (mem_gw_submit).
    std::atomic<uint64_t> gw_gen{0};
    std::atomic<bool> gw_a_lost{false};  // device A was lost: nothing is listed or merged any more (mem_gw_a_lost)
    std::vector<gwr::Range> bda_reach;  // gwq_mu: shadowed upload buffers a device-address store may reach (MemExt*, id, bound range)
    std::atomic<uint32_t> bda_reach_n{0};
    bool d3d_upload_rule = false;  // vkd3d-proton (engine "vkd3d"): an upload buffer without TRANSFER_DST is a D3D12 UPLOAD-heap buffer, never GPU-written
    std::atomic<uint64_t> gw_submits{0}, gw_ranges{0}, gw_listed_bytes{0}, gw_d3d_skips{0}, gw_hulls{0}, gw_cancels{0}, gw_resolve_locked{0},
        gw_unmapped_skips{0}, gw_first_map_merges{0};
    std::atomic<uint64_t> gw_presents{0};  // the application's vkQueuePresentKHR calls (mem_note_present): MIRROR_GPU_WRITTEN's per-frame figures
    uint64_t p_gr_merges = 0, p_gr_bytes = 0, p_gw_submits = 0, p_gw_presents = 0;  // MIRROR_MEM interval bases (g_pass_mu)
    // pass statistics (g_pass_mu)
    uint64_t passes = 0, pages_total = 0, bytes_total = 0, pages_max = 0, scan_ns_total = 0, scan_ns_max = 0, copy_ns_total = 0, scan_failures = 0;
    uint64_t last_log_ns = 0, p_passes = 0, p_pages = 0, p_bytes = 0, p_scan_ns = 0, p_copy_ns = 0, p_pages_max = 0, p_scan_ns_max = 0;
    uint64_t p_inv_calls = 0, p_inv_bytes = 0, p_flush_calls = 0;
    bool scan_fail_logged = false;
    // twin-diff write-back (g_pass_mu): candidate bytes (the dirty pages handed over), changed bytes written, runs, diff time
    uint64_t cand_bytes_total = 0, diff_bytes_total = 0, runs_total = 0, diff_ns_total = 0, wb_full_passes = 0;
    uint64_t diff_ns_max = 0, diff_bytes_max = 0, p_diff_bytes = 0, p_runs = 0, p_diff_ns = 0;
    bool wb_fallback_logged = false;
    std::atomic<uint64_t> host_signal_passes{0};  // dirty passes run for vkSetEvent / vkSignalSemaphore
    // Stage 2b P10 (ruling 27): CPU-written readback-class memory copied to B at submit (mem_cached_src_submit). csrc is decided
    // at device creation (WDB_CACHED_SRC=auto and B executes work); the counters are totals, p_csrc_* the MIRROR_MEM bases (g_pass_mu).
    bool csrc = false;
    std::atomic<uint64_t> csrc_cbs{0}, csrc_ranges{0}, csrc_bytes{0}, csrc_overflows{0}, csrc_lost{0}, csrc_ns{0};
    uint64_t p_csrc_cbs = 0, p_csrc_ranges = 0, p_csrc_bytes = 0, p_csrc_overflows = 0, p_csrc_lost = 0;
    // GPU-written bytes kept out of the copy (cached_gpu_skipped: listed ranges cut or dropped by a live mark), and paired
    // readback-class allocations the pairing failed for while csrc is on (cached_unpaired_allocs: B's copy of their sources is stale).
    std::atomic<uint64_t> csrc_gpu_skips{0}, csrc_unpaired{0};
    uint64_t p_csrc_gpu_skips = 0;
    std::mutex csrc_mu;                                 // MemExt::gw of every allocation (leaf)
    std::atomic<uint64_t> gw_seq{0}, gw_done{0};        // mark sequence; newest sequence a finished host wait began after
    uint64_t s_passes = 0, s_pages = 0, s_bytes = 0, s_submits = 0;  // MIRROR_STATS interval bases (g_pass_mu; s_bytes: diff bytes)
    // WDB_VERIFY
    bool verify_on = false, corrupt_test = false;
    uint32_t verify_sample = 64;
    std::atomic<bool> corrupt_fired{false};
    std::atomic<uint64_t> vf_last_ns{0};
    uint64_t vf_rng = 0x9E3779B97F4A7C15ull;            // g_pass_mu
    uint64_t vf_log_ns = 0, vf_p_ok = 0, vf_p_twin = 0;  // g_pass_mu
    std::atomic<uint64_t> vf_pages_ok{0}, vf_twin_bytes_ok{0}, vf_mismatch{0}, vf_skipped{0}, vf_redirects{0};
    std::mutex twin_mu;
    std::atomic<bool> bda_alloc{false};                        // the application allocated device-address memory (verify: see verify_bda_unreplayed)
    std::atomic<uint64_t> replay_paired{0}, replay_refused{0}, replay_oom{0};  // alloc_paired outcomes (tally_replay; MIRROR_STATS bda_replay_*)
    std::atomic<uint64_t> sub_seq{0};                          // submits (and host signals) started; a verify needs the waited fences to be the newest
    std::mutex fseq_mu;
    std::unordered_map<const Wrapped*, uint64_t> fseq;         // fence -> sub_seq at its last submit (verify only)
    std::vector<Twin*> twins;
};

namespace {

std::mutex& pass_mu() {
    static std::mutex* m = new std::mutex;
    return *m;
}

// ---- BDA capture / replay pairing -------------------------------------------------------------------------------
// Allocations with DEVICE_ADDRESS are made A first, then B at A's address, under one process-wide mutex so that two
// threads cannot interleave and steal each other's address range. Only when the two devices have separate address
// spaces (topology.vm_isolated): in a shared address space B could not be given A's range.
wdb::UMutex& replay_mutex() {
    static wdb::UMutex* m = new wdb::UMutex;
    return *m;
}

bool replay_applies(const MDev& md, const VkMemoryAllocateInfo& ai) {
    // Chaos exec (H11, ruling 42): on a hetero pair only after the replay probe said yes. A pair created with capture/replay whose
    // probe said no (ruling 42's cross-driver probe on the owner's pair) keeps B record-only from creation; replaying anyway would
    // only collect B's refusal on the first address-using allocation.
    if (md.report.caps.hetero && md.report.caps.bda_replay_b != Tri::Yes) return false;
    const auto* f = reinterpret_cast<const VkMemoryAllocateFlagsInfo*>(find_chain_node(ai.pNext, VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO));
    return replay_wanted(md.bda_replay, md.b_usable(), md.report.caps.vm_isolated, f && (f->flags & VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT),
                         find_chain_node(ai.pNext, VK_STRUCTURE_TYPE_MEMORY_OPAQUE_CAPTURE_ADDRESS_ALLOCATE_INFO) != nullptr);
}

// A copy of `head` (already unwrapped for one device) whose VkMemoryAllocateFlagsInfo has CAPTURE_REPLAY set, and
// which carries `addr` as the opaque capture address when addr != 0. nullptr: a node of unknown size is in the chain.
const void* replay_chain(const void* head, uint64_t addr, UnwrapCtx& c) {
    VkMemoryAllocateFlagsInfo flags{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, nullptr, 0, 0};
    if (auto* f = find_chain_node(head, VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO)) flags = *reinterpret_cast<const VkMemoryAllocateFlagsInfo*>(f);
    flags.pNext = nullptr;
    flags.flags |= VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_CAPTURE_REPLAY_BIT;
    auto* fn = c.alloc<VkMemoryAllocateFlagsInfo>(1);
    if (!fn) return nullptr;
    *fn = flags;
    VkBaseOutStructure* tail = reinterpret_cast<VkBaseOutStructure*>(fn);
    if (addr) {
        auto* an = c.alloc<VkMemoryOpaqueCaptureAddressAllocateInfo>(1);
        if (!an) return nullptr;
        *an = VkMemoryOpaqueCaptureAddressAllocateInfo{VK_STRUCTURE_TYPE_MEMORY_OPAQUE_CAPTURE_ADDRESS_ALLOCATE_INFO, nullptr, addr};
        tail->pNext = reinterpret_cast<VkBaseOutStructure*>(an);
        tail = reinterpret_cast<VkBaseOutStructure*>(an);
    }
    for (auto* n = static_cast<const VkBaseInStructure*>(head); n; n = n->pNext) {
        if (n->sType == VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO) continue;
        VkBaseOutStructure* cp = copy_chain_node(n, c);
        if (!cp) return nullptr;
        cp->pNext = nullptr;
        tail->pNext = cp;
        tail = cp;
    }
    return fn;
}

// Ruling 32 b: true when a create chain asks the driver for an application capture address or a capture-replay placement.
bool has_app_capture(const void* head, bool create_flag) {
    if (create_flag) return true;
    for (auto* n = static_cast<const VkBaseInStructure*>(head); n; n = n->pNext) {
        if (n->sType == VK_STRUCTURE_TYPE_MEMORY_OPAQUE_CAPTURE_ADDRESS_ALLOCATE_INFO ||
            n->sType == VK_STRUCTURE_TYPE_BUFFER_OPAQUE_CAPTURE_ADDRESS_CREATE_INFO ||
            n->sType == VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_CREATE_INFO_EXT)
            return true;
        if (n->sType == VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO &&
            (reinterpret_cast<const VkMemoryAllocateFlagsInfo*>(n)->flags & VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_CAPTURE_REPLAY_BIT))
            return true;
    }
    return false;
}

// A copy of `head` for B without any application capture address (VkMemoryOpaqueCaptureAddressAllocateInfo,
// VkBufferOpaqueCaptureAddressCreateInfo, VkBufferDeviceAddressCreateInfoEXT) and without
// VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_CAPTURE_REPLAY_BIT (ruling 32: B never asks for an address A holds in a shared VA
// space). *ok is false when a node of unknown size is in the chain (the copy cannot be made: B is then not asked).
const void* strip_capture_chain(const void* head, UnwrapCtx& c, bool* ok) {
    *ok = false;
    const void* out = nullptr;
    VkBaseOutStructure* tail = nullptr;
    for (auto* n = static_cast<const VkBaseInStructure*>(head); n; n = n->pNext) {
        if (n->sType == VK_STRUCTURE_TYPE_MEMORY_OPAQUE_CAPTURE_ADDRESS_ALLOCATE_INFO ||
            n->sType == VK_STRUCTURE_TYPE_BUFFER_OPAQUE_CAPTURE_ADDRESS_CREATE_INFO ||
            n->sType == VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_CREATE_INFO_EXT)
            continue;
        VkBaseOutStructure* cp = copy_chain_node(n, c);
        if (!cp) return nullptr;
        if (cp->sType == VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO)
            reinterpret_cast<VkMemoryAllocateFlagsInfo*>(cp)->flags &= ~VkMemoryAllocateFlags{VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_CAPTURE_REPLAY_BIT};
        cp->pNext = nullptr;
        if (tail) tail->pNext = cp;
        else out = cp;
        tail = cp;
    }
    *ok = true;
    return out;
}

// Ruling 32 c: the application asked for a capture placement B cannot be given and the request could not be stripped.
// B is not asked: the object is A-only and B degrades to record-only (commands naming the object are dropped on B).
void b_capture_unpaired(MDev& md, const char* what) {
    static std::atomic<uint32_t> n{0};
    if (n.fetch_add(1, std::memory_order_relaxed) < 8)
        WDB_LOG_WARN("MIRROR_MEM %s carries an application capture address and a chain node of unknown size; not created on B (A-only), b_exec=record_only (ruling 32)", what);
    md.bexec.store(static_cast<uint8_t>(BExec::RecordOnly), std::memory_order_relaxed);
}

// ---- requirement equality (MIRROR_ASSERT) --------------------------------------------------------------------------
void assert_reqs(const char* what, const VkMemoryRequirements& a, const VkMemoryRequirements& b) {
    if (a.size == b.size && a.alignment == b.alignment && a.memoryTypeBits == b.memoryTypeBits) return;
    static std::atomic<uint32_t> n{0};
    if (n.fetch_add(1, std::memory_order_relaxed) < 8)
        WDB_LOG_ERROR("MIRROR_ASSERT %s memory requirements differ: A size=%llu align=%llu types=0x%x, B size=%llu align=%llu types=0x%x", what,
                      static_cast<unsigned long long>(a.size), static_cast<unsigned long long>(a.alignment), a.memoryTypeBits,
                      static_cast<unsigned long long>(b.size), static_cast<unsigned long long>(b.alignment), b.memoryTypeBits);
}

// Both create infos of a buffer / image: a copy per device with the pNext chain rebuilt for it.
template <class CI>
const CI* per_device_ci(const CI* ci, uint32_t d, UnwrapCtx& c) {
    CI* out = c.alloc<CI>(1);
    if (!out) return nullptr;
    *out = *ci;
    out->pNext = walk_pnext(ci->pNext, d, c);
    return out;
}

MemExt* ext_of(const Wrapped* w) { return w ? static_cast<MemExt*>(w->ext) : nullptr; }

// ---- chaos exec (docs/CHAOS_EXEC.md 3.4, 3.4.1, IV18): requirements, B's create infos, dedicated sizes ----------------------
// Only reached with md.hetero set (a mismatched pair); nothing here runs otherwise.

// A copy of the chain without the nodes `drop` names (arena copies of the kept nodes; their pNext relinked).
template <class Drop>
const void* chain_without(const void* head, UnwrapCtx& c, Drop&& drop) {
    VkBaseOutStructure* first = nullptr;
    VkBaseOutStructure* last = nullptr;
    for (auto* n = static_cast<const VkBaseInStructure*>(head); n; n = n->pNext) {
        if (drop(n->sType)) continue;
        VkBaseOutStructure* cp = copy_chain_node(n, c);
        if (!cp) return head;  // a node of unknown size: leave the chain as it was
        cp->pNext = nullptr;
        if (last) last->pNext = cp;
        else first = cp;
        last = cp;
    }
    return first;
}
bool app_export(VkStructureType t) {
    return t == VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO || t == VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
}

// B's create info of a buffer / image: the same helper for vkCreateBuffer / vkCreateImage and the device-level requirement queries
// (III7, III7b): CONCURRENT families mapped (3.6.5), the application's export info removed (IV18).
template <class CI>
const CI* b_create_info(const MDev& md, const CI* b, UnwrapCtx& c) {
    if (!md.hetero || !b) return b;
    CI* e = c.alloc<CI>(1);
    if (!e) return b;
    *e = *b;
    e->pNext = chain_without(b->pNext, c, app_export);
    if (b->sharingMode == VK_SHARING_MODE_CONCURRENT && b->pQueueFamilyIndices) {
        uint32_t* fam = c.alloc<uint32_t>(b->queueFamilyIndexCount ? b->queueFamilyIndexCount : 1);
        if (fam) {
            const hetero::Sharing sh = hetero::map_sharing(b->sharingMode, b->pQueueFamilyIndices, b->queueFamilyIndexCount, md.hetero->pair->queues, fam,
                                                           b->queueFamilyIndexCount);
            e->sharingMode = sh.mode;
            e->queueFamilyIndexCount = sh.n;
            e->pQueueFamilyIndices = sh.n ? fam : nullptr;
        }
    }
    return e;
}

hetero::Reqs to_reqs(const VkMemoryRequirements& r, const VkMemoryDedicatedRequirements* d) {
    return hetero::Reqs{r.size, r.alignment, r.memoryTypeBits, d && d->prefersDedicatedAllocation, d && d->requiresDedicatedAllocation};
}

// Merges B's answer into A's (H4). `obj`: the wrapper (null for device-level queries). b_unmapped degrades B (chaos_reqs_unmapped)
// and leaves A's answer.
void merge_into(MDev& md, const char* kind, const void* obj, VkMemoryRequirements* a, VkMemoryDedicatedRequirements* ad, const VkMemoryRequirements& b,
                const VkMemoryDedicatedRequirements* bd) {
    hetero::HeteroDev& h = *md.hetero;
    const hetero::Reqs ra = to_reqs(*a, ad), rb = to_reqs(b, bd);
    const hetero::MergedReqs m = hetero::merge_reqs(ra, rb, h.pair->mem);
    h.reqs_merged.fetch_add(1, std::memory_order_relaxed);
    if (m.b_unmapped) {
        char o[64];
        snprintf(o, sizeof o, "%s:0x%llx", std::strstr(kind, "image") ? "image" : "buffer", static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(obj)));
        (void)b_failed(md, "vkGetMemoryRequirements", VK_ERROR_FEATURE_NOT_PRESENT, VK_SUCCESS, "chaos_reqs_unmapped", o);
        return;
    }
    if (m.differ) {
        h.reqs_differ.fetch_add(1, std::memory_order_relaxed);
        const bool info = h.reqs_logged.fetch_add(1, std::memory_order_relaxed) < 8;
        const char* fmt = "MIRROR_CHAOS_REQS kind=%s a_size=%llu b_size=%llu size=%llu a_align=%llu b_align=%llu align=%llu a_bits=0x%x b_bits=0x%x bits=0x%x dedicated=%d";
        auto u = [](uint64_t v) { return static_cast<unsigned long long>(v); };
        if (info)
            WDB_LOG_INFO(fmt, kind, u(ra.size), u(rb.size), u(m.out.size), u(ra.alignment), u(rb.alignment), u(m.out.alignment), ra.bits, rb.bits, m.out.bits,
                         m.out.requires_dedicated || m.out.prefers_dedicated ? 1 : 0);
        else
            WDB_LOG_DEBUG(fmt, kind, u(ra.size), u(rb.size), u(m.out.size), u(ra.alignment), u(rb.alignment), u(m.out.alignment), ra.bits, rb.bits, m.out.bits,
                          m.out.requires_dedicated || m.out.prefers_dedicated ? 1 : 0);
        if (obj && ra.size != rb.size && (m.out.prefers_dedicated || m.out.requires_dedicated)) {
            std::lock_guard<std::mutex> lk(h.res_mu);
            hetero::HeteroDev::ResSizes& rs = h.res[obj];
            rs.size[0] = ra.size;
            rs.size[1] = rb.size;
            rs.requires_[0] = ra.requires_dedicated;
            rs.requires_[1] = rb.requires_dedicated;
        }
    }
    a->size = m.out.size;
    a->alignment = m.out.alignment;
    a->memoryTypeBits = m.out.bits;
    if (ad) {
        ad->prefersDedicatedAllocation = m.out.prefers_dedicated ? VK_TRUE : VK_FALSE;
        ad->requiresDedicatedAllocation = m.out.requires_dedicated ? VK_TRUE : VK_FALSE;
    }
}

// The size a GPU write into a bound resource may cover (IV16): A's requirement size, or the larger of A's and B's under a pair.
VkDeviceSize req_size_of(const MDev& md, const Wrapped* obj, bool image) {
    VkMemoryRequirements rq{};
    if (image) md.tab[0]->GetImageMemoryRequirements(md.dev[0], handle_from<VkImage>(obj->real[0]), &rq);
    else md.tab[0]->GetBufferMemoryRequirements(md.dev[0], handle_from<VkBuffer>(obj->real[0]), &rq);
    if (md.hetero && (obj->mask & kMaskB) && b_live(&md)) {
        VkMemoryRequirements rb{};
        const BSanctioned bs;  // gated: in flight
        if (image) dtab(&md, 1)->GetImageMemoryRequirements(md.dev[1], handle_from<VkImage>(obj->real[1]), &rb);
        else dtab(&md, 1)->GetBufferMemoryRequirements(md.dev[1], handle_from<VkBuffer>(obj->real[1]), &rb);
        return std::max(rq.size, rb.size);
    }
    return rq.size;
}

VkMemoryPropertyFlags type_flags(const VkPhysicalDeviceMemoryProperties& mp, uint32_t idx) {
    return idx < mp.memoryTypeCount && idx < VK_MAX_MEMORY_TYPES ? mp.memoryTypes[idx].propertyFlags : 0;
}

// ---- external create info (dmabuf rung) ----------------------------------------------------------------------------------------
// Memory that is exported from A and imported on B needs every buffer (and LINEAR image) that may be bound to it to have been
// created with the handle type on both devices; only added when the device's capability allows the dmabuf rung, never otherwise.
// The hostptr rung likewise needs the host-allocation handle type on buffers (VUID-vkBindBufferMemory-memory-02985; ruling 48 b
// made the rung reachable on RADV).
template <class CI, class Ext>
void add_dmabuf_info(CI* ci, VkStructureType st, UnwrapCtx& c, VkExternalMemoryHandleTypeFlags ht = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT) {
    if (find_chain_node(ci->pNext, st)) return;  // the application's own external info stands
    Ext* n = c.alloc<Ext>(1);
    if (!n) return;
    *n = Ext{st, ci->pNext, ht};
    ci->pNext = n;
}

// ---- host-shared memory and binds -----------------------------------------------------------------------------------------------
// A buffer or image bound to upload-class memory (any rung: shadow, shared, direct_a, no tracker) gets kFlagUploadClass: the GPU-write
// detector (note_gpu_write, note_storage_bind) watches it. A buffer bound to shared (dmabuf / hostptr) memory: B-side writes into it
// are dropped as well (kFlagSharedHost -> SharedHostDst). Both keep a BufExt / ImageExt that names the memory; a buffer's records
// A's requirement size (the bytes a GPU write into it may cover). A buffer bound to any other host-visible memory (readback /
// refused), or to upload memory the CPU reads from A all the same (shadow_cached's reclassified HOST_CACHED types, no tracker), gets
// kFlagHostRead: AFR keeps the command buffers that write it on A (runtime.h afr_rb_wanted; memory.h afr_host_read), or, with
// results tracking (Stage 2b P4), a BufExt that names its paired allocation so its written bytes can be recorded.
bool d3d_upload_buffer(const MemExt& x, const Wrapped* buf);  // review F3, below
void note_bind(Wrapped* obj, const Wrapped* mem, bool image, VkDeviceSize off) {
    const MemExt* x = ext_of(mem);
    if (!obj || !x) return;
    if (!image && afr_host_read(x->cls, x->reclassified, x->readback)) wflags_or(obj, kFlagHostRead);
    if (x->cls != MemClass::Upload) {
        // Stage 2b P4: a readback buffer of a paired allocation names its bytes (mem_rb_target); only with results tracking
        // (critique 11e) or P10 (its source ranges, csrc_note), so mirror mode and exec=both without P10 keep Stage 2a's binds.
        if (image || !x->rb_paired || !x->md || !(afr::results_on(*x->md) || (x->md->mem && x->md->mem->csrc))) return;
        auto* be = static_cast<BufExt*>(obj->ext);
        if (!be) {
            be = new (std::nothrow) BufExt;
            if (!be) return;
            be->md = x->md;
            obj->ext = be;
        }
        be->mem = const_cast<Wrapped*>(mem);
        be->bind_off = off;
        be->req_size = req_size_of(*x->md, obj, false);
        return;
    }
    if (image) {
        auto* ie = static_cast<ImageExt*>(obj->ext);
        if (!ie) {
            ie = new (std::nothrow) ImageExt;
            if (!ie) return;
            ie->md = x->md;
            obj->ext = ie;
        }
        ie->mem = const_cast<Wrapped*>(mem);
        ie->bind_off = off;
        if (x->md) ie->req_size = req_size_of(*x->md, obj, true);
        wflags_or(obj, kFlagUploadClass);
        return;
    }
    if (x->shared) wflags_or(obj, kFlagSharedHost);
    auto* be = static_cast<BufExt*>(obj->ext);
    if (!be) {
        be = new (std::nothrow) BufExt;
        if (!be) return;
        be->md = x->md;
        obj->ext = be;
    }
    be->mem = const_cast<Wrapped*>(mem);
    be->bind_off = off;
    if (x->md) be->req_size = req_size_of(*x->md, obj, false);
    wflags_or(obj, kFlagUploadClass);
    // Review F3: a shadowed upload buffer with a device address can be reached by a shader's device-address store (unless D3D12's
    // upload rule says it is never GPU-written).
    if (x->shadowed && x->md && x->md->mem && be->usage_known && (be->usage & VK_BUFFER_USAGE_2_SHADER_DEVICE_ADDRESS_BIT) && !d3d_upload_buffer(*x, obj)) {
        MemDev& m = *x->md->mem;
        std::lock_guard<std::mutex> lk(m.gwq_mu);
        gwr::add_range(m.bda_reach, x, x->id, off, be->req_size ? be->req_size : x->size - std::min<uint64_t>(off, x->size));
        m.bda_reach_n.store(static_cast<uint32_t>(m.bda_reach.size()), std::memory_order_release);
    }
}

// Chaos exec (3.5.1, IV15): do A's and B's layouts of this LINEAR image differ (any aspect, mip level or layer)? Gated by the caller
// (B live, inside BSanctioned).
bool linear_layouts_differ(MDev& md, const Wrapped* w, const VkImageCreateInfo* ci) {
    const PFN_vkGetImageSubresourceLayout fa = md.tab[0]->GetImageSubresourceLayout, fb = dtab(&md, 1)->GetImageSubresourceLayout;
    if (!fa || !fb) return false;
    VkImageAspectFlags aspects[3];
    uint32_t na = 0;
    if (vkuFormatIsMultiplane(ci->format)) {
        for (uint32_t p = 0; p < vkuFormatPlaneCount(ci->format) && p < 3; ++p) aspects[na++] = VK_IMAGE_ASPECT_PLANE_0_BIT << p;
    } else if (vkuFormatIsDepthOrStencil(ci->format)) {
        if (vkuFormatHasDepth(ci->format)) aspects[na++] = VK_IMAGE_ASPECT_DEPTH_BIT;
        if (vkuFormatHasStencil(ci->format)) aspects[na++] = VK_IMAGE_ASPECT_STENCIL_BIT;
    } else {
        aspects[na++] = VK_IMAGE_ASPECT_COLOR_BIT;
    }
    const VkImage ia = handle_from<VkImage>(w->real[0]), ib = handle_from<VkImage>(w->real[1]);
    for (uint32_t k = 0; k < na; ++k)
        for (uint32_t mip = 0; mip < ci->mipLevels; ++mip)
            for (uint32_t layer = 0; layer < ci->arrayLayers; ++layer) {
                const VkImageSubresource sr{aspects[k], mip, layer};
                VkSubresourceLayout la{}, lb{};
                fa(md.dev[0], ia, &sr, &la);
                fb(md.dev[1], ib, &sr, &lb);
                hetero::normalise_linear_layout(&la, ci->arrayLayers, ci->imageType);
                hetero::normalise_linear_layout(&lb, ci->arrayLayers, ci->imageType);
                if (!hetero::linear_layouts_equal(&la, &lb, 1)) {
                    static std::atomic<uint32_t> logged{0};  // INFO for the first 8 per process, DEBUG after (as MIRROR_CHAOS_REQS)
                    const bool info = logged.fetch_add(1, std::memory_order_relaxed) < 8;
                    wdb::log::write(info ? wdb::log::Level::Info : wdb::log::Level::Debug,
                                 "MIRROR_CHAOS_LINEAR image=0x%llx format=%d aspect=0x%x mip=%u layer=%u a_offset=%llu b_offset=%llu a_row=%llu b_row=%llu a_array=%llu "
                                 "b_array=%llu a_depth=%llu b_depth=%llu",
                                 static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(w)), static_cast<int>(ci->format), aspects[k], mip, layer,
                                 static_cast<unsigned long long>(la.offset), static_cast<unsigned long long>(lb.offset), static_cast<unsigned long long>(la.rowPitch),
                                 static_cast<unsigned long long>(lb.rowPitch), static_cast<unsigned long long>(la.arrayPitch), static_cast<unsigned long long>(lb.arrayPitch),
                                 static_cast<unsigned long long>(la.depthPitch), static_cast<unsigned long long>(lb.depthPitch));
                    return true;
                }
            }
    return false;
}

// Chaos exec (3.5.1, IV15): a LINEAR image whose layouts differ, bound to host-visible memory: the CPU writes it at A's offsets and B
// would read other bytes, so B degrades (chaos_linear_layout) before its bind. Device-local memory is filled by the GPU on each side:
// no check.
void linear_bind_check(MDev& md, const Wrapped* img, const Wrapped* mem, const char* name) {
    if (!md.hetero || !img || !mem || !md.b_usable()) return;
    const auto* ie = static_cast<const ImageExt*>(img->ext);
    if (!ie || !ie->linear_differ || !ext_of(mem)) return;
    char o[48];
    snprintf(o, sizeof o, "image:0x%llx", static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(img)));
    (void)b_failed(md, name, VK_ERROR_FEATURE_NOT_PRESENT, VK_SUCCESS, "chaos_linear_layout", o);
}

bool image_wants_private(const Wrapped* img, const Wrapped* mem) {
    const auto* ie = img ? static_cast<const ImageExt*>(img->ext) : nullptr;
    const MemExt* x = ext_of(mem);
    return ie && ie->optimal && x && x->shared;
}

// An OPTIMAL image bound to shared memory gets private memory on B: the layouts of two devices' OPTIMAL images do not match,
// so B cannot read the shared pages as the image.
VkResult bind_image_private_b(MDev& md, Wrapped* img) {
    auto* ie = static_cast<ImageExt*>(img->ext);
    const VkImage bimg = handle_from<VkImage>(img->real[1]);
    VkMemoryRequirements rq{};
    dtab(&md, 1)->GetImageMemoryRequirements(md.dev[1], bimg, &rq);
    const VkPhysicalDeviceMemoryProperties& mb = md.mem->mem_b;
    int pick = -1;
    for (uint32_t i = 0; i < mb.memoryTypeCount; ++i) {
        if (!((rq.memoryTypeBits >> i) & 1u)) continue;
        if (pick < 0) pick = static_cast<int>(i);
        if (mb.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) {
            pick = static_cast<int>(i);
            break;
        }
    }
    if (pick < 0) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, rq.size, static_cast<uint32_t>(pick)};
    VkDeviceMemory mem = VK_NULL_HANDLE;
    if (!hetero::b_alloc_admit(md, rq.size, "bind_image_private_b")) return VK_ERROR_OUT_OF_DEVICE_MEMORY;  // chaos exec: B's budget (3.8.3)
    VkResult r = dtab(&md, 1)->AllocateMemory(md.dev[1], &ai, nullptr, &mem);
    if (r < 0) return r;
    hetero::b_alloc_done(md, mem, rq.size);
    r = dtab(&md, 1)->BindImageMemory(md.dev[1], bimg, mem, 0);
    if (r < 0) {
        hetero::b_alloc_free(md, mem);
        dtab(&md, 1)->FreeMemory(md.dev[1], mem, nullptr);
        return r;
    }
    ie->priv_b = handle_bits(mem);
    return r;
}

// Per-device views of an array of bind infos (positional: a missing object marks the array missing).
template <class S>
VkResult bind_all_plain(MDev& md, uint32_t n, const S* infos, void (*fix)(S*, uint32_t, UnwrapCtx&), uint32_t id, const char* name, bool image, bool khr) {
    if (!infos || n == 0) return VK_SUCCESS;
    VkResult r[2] = {VK_SUCCESS, VK_SUCCESS};
    for (uint32_t d = 0; d < 2; ++d) {
        if (d == 1 && !md.b_usable()) break;
        const BSanctioned bs(d == 1);  // gated: in flight (runtime.h)
        ArenaScope arena;
        UnwrapCtx c(name, id);
        uint32_t cnt = n;
        const S* a = fix_arr(infos, &cnt, d, c, fix, FilterMode::Never, nullptr);
        if (!c.ok()) {
            count_drop(id, c.err_reason);
            return c.err;
        }
        if (a && c.missing) {
            count_drop(id, d ? DropReason::MissingOnB : DropReason::MissingOnA);
            if (d == 0) return VK_ERROR_UNKNOWN;
            continue;
        }
        if (image) {
            auto fn = khr ? dtab(&md, d)->BindImageMemory2KHR : dtab(&md, d)->BindImageMemory2;
            if (!fn) { count_drop(id, DropReason::NoEntryPoint); continue; }
            r[d] = fn(md.dev[d], cnt, reinterpret_cast<const VkBindImageMemoryInfo*>(a));
        } else {
            auto fn = khr ? dtab(&md, d)->BindBufferMemory2KHR : dtab(&md, d)->BindBufferMemory2;
            if (!fn) { count_drop(id, DropReason::NoEntryPoint); continue; }
            r[d] = fn(md.dev[d], cnt, reinterpret_cast<const VkBindBufferMemoryInfo*>(a));
        }
        if (d == 1 && r[1] < 0 && r[0] >= 0) return b_failed(md, name, r[1], r[0]);
    }
    return r[0];
}

// Ruling 67 review R5: every binding of a device with dependency-sync state, with the object's requirement size (afr_depsync.cpp
// on_bind; a swapchain bind has no memory and is not one).
void dsync_bind(MDev& md, const Wrapped* obj, const Wrapped* mem, VkDeviceSize off, bool image) {
    if (!obj || !mem || !afr::dsync::has_state(md)) return;
    guard_void("dsync::on_bind", [&] { afr::dsync::on_bind(md, obj, mem, off, req_size_of(md, obj, image), image); });
}

VkResult bind1(MDev& md, bool image, uint64_t obj, VkDeviceMemory mem, VkDeviceSize off, const char* name, uint32_t id) {
    Wrapped* ow = image ? checked(handle_from<VkImage>(obj)) : checked(handle_from<VkBuffer>(obj));
    Wrapped* mw = checked(mem);
    if (!ow || !mw) {
        log_bad_magic(name);
        count_drop(id, DropReason::BadMagic);
        return VK_ERROR_UNKNOWN;
    }
    if (image) linear_bind_check(md, ow, mw, name);  // chaos exec (IV15)
    const bool priv_b = image && image_wants_private(ow, mw);
    VkResult r[2] = {VK_SUCCESS, VK_SUCCESS};
    for (uint32_t d = 0; d < 2; ++d) {
        if (d == 1 && !md.b_usable()) break;
        const BSanctioned bs(d == 1);  // gated: in flight (runtime.h)
        if (!(((ow->mask & mw->mask) >> d) & 1)) {
            count_drop(id, d ? DropReason::MissingOnB : DropReason::MissingOnA);
            if (d == 0) return VK_ERROR_UNKNOWN;
            continue;
        }
        if (d == 1 && priv_b) {
            r[1] = bind_image_private_b(md, ow);
        } else {
            r[d] = image ? dtab(&md, d)->BindImageMemory(md.dev[d], handle_from<VkImage>(ow->real[d]), handle_from<VkDeviceMemory>(mw->real[d]), off)
                         : dtab(&md, d)->BindBufferMemory(md.dev[d], handle_from<VkBuffer>(ow->real[d]), handle_from<VkDeviceMemory>(mw->real[d]), off);
        }
        if (d == 1 && r[1] < 0 && r[0] >= 0) return b_failed(md, name, r[1], r[0]);
    }
    if (r[0] >= 0) note_bind(ow, mw, image, off);
    if (r[0] >= 0 && !image) dep::on_bind_buffer(md, ow, mw, off);
    if (r[0] >= 0) dsync_bind(md, ow, mw, off, image);  // ruling 67 review R5
    return r[0];
}

// bind_all_plain plus what the shared rungs need: OPTIMAL images bound to shared memory go one by one (private memory on B),
// buffers bound to shared memory are marked.
template <class S>
VkResult bind_all(MDev& md, uint32_t n, const S* infos, void (*fix)(S*, uint32_t, UnwrapCtx&), uint32_t id, const char* name, bool image, bool khr) {
    if (!infos || n == 0) return VK_SUCCESS;
    if constexpr (std::is_same_v<S, VkBindImageMemoryInfo>) {
        if (md.hetero)  // chaos exec (IV15)
            for (uint32_t i = 0; i < n; ++i) linear_bind_check(md, checked(infos[i].image), checked(infos[i].memory), name);
        bool any = false;
        for (uint32_t i = 0; i < n && !any; ++i) any = !infos[i].pNext && image_wants_private(checked(infos[i].image), checked(infos[i].memory));
        if (any) {
            VkResult first = VK_SUCCESS;
            for (uint32_t i = 0; i < n; ++i) {
                VkResult r = !infos[i].pNext ? bind1(md, true, handle_bits(infos[i].image), infos[i].memory, infos[i].memoryOffset, name, id)
                                             : bind_all_plain(md, 1, &infos[i], fix, id, name, image, khr);
                if (r >= 0 && infos[i].pNext) note_bind(checked(infos[i].image), checked(infos[i].memory), true, infos[i].memoryOffset);
                if (r >= 0 && infos[i].pNext) dsync_bind(md, checked(infos[i].image), checked(infos[i].memory), infos[i].memoryOffset, true);
                if (r < 0 && first >= 0) first = r;
            }
            return first;
        }
    }
    const VkResult res = bind_all_plain(md, n, infos, fix, id, name, image, khr);
    if (res >= 0) {
        if constexpr (std::is_same_v<S, VkBindBufferMemoryInfo>) {
            for (uint32_t i = 0; i < n; ++i) note_bind(checked(infos[i].buffer), checked(infos[i].memory), false, infos[i].memoryOffset);
            for (uint32_t i = 0; i < n; ++i) dep::on_bind_buffer(md, checked(infos[i].buffer), checked(infos[i].memory), infos[i].memoryOffset);
            for (uint32_t i = 0; i < n; ++i) dsync_bind(md, checked(infos[i].buffer), checked(infos[i].memory), infos[i].memoryOffset, false);
        } else {
            for (uint32_t i = 0; i < n; ++i) note_bind(checked(infos[i].image), checked(infos[i].memory), true, infos[i].memoryOffset);
            for (uint32_t i = 0; i < n; ++i) dsync_bind(md, checked(infos[i].image), checked(infos[i].memory), infos[i].memoryOffset, true);
        }
    }
    return res;
}


// ---- shadow copies and dirty passes -----------------------------------------------------------------------------------------

// Flushes [off, off+len) of the real memory on device d (non-coherent types only).
void flush_real(MDev& md, const MemExt& x, uint32_t d, uint64_t off, uint64_t len) {
    const AtomRange ar = atom_align(off, len, md.mem->atom, x.size);
    if (ar.size == 0) return;
    VkMappedMemoryRange r{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr, handle_from<VkDeviceMemory>(x.mem[d]), ar.off, ar.size};
    if (dtab(&md, d)->FlushMappedMemoryRanges) dtab(&md, d)->FlushMappedMemoryRanges(md.dev[d], 1, &r);
}

// One write-back (a dirty pass, a flush): what MIRROR_WB reports.
struct WbPass {
    uint64_t cand_pages = 0, cand_bytes = 0, diff_bytes = 0, runs = 0, regions = 0, diff_ns = 0, copy_ns = 0;
    bool full = false;  // every page was a candidate (fullcopy backend, scan failure, untracked range): the fall-back
};

// Writes back pages [first, first+count) of the shadow: only the bytes that differ from the twin (writeback.h diff_runs), each
// run copied shadow -> twin (the snapshot), then twin -> A and twin -> B (while B takes part), so A, B and the twin get the
// same bytes even while the application keeps writing; then one atom-aligned flush per batch for non-coherent types. Bytes
// the CPU did not change are never written, so GPU writes into the same pages survive (invariant 19). g_pass_mu and x.wb_mu
// held. No heap: runs are batched on the stack.
void writeback_pages(MDev& md, MemExt& x, size_t first, size_t count, WbPass* p) {
    const dirty::ByteRun br = dirty::bytes_for_pages(first, count, x.size, dirty::page_size());
    if (br.len == 0 || !x.shadow || !x.twin) return;
    const bool to_b = x.real[1] && md.b_usable();
    p->cand_pages += count;
    p->cand_bytes += br.len;
    constexpr size_t kBatch = 256;
    struct Run {
        uint64_t off, len;
    } batch[kBatch];
    size_t nb = 0;
    uint64_t copy_ns = 0;
    auto copy_batch = [&] {
        if (nb == 0) return;
        const uint64_t t = mono_ns();
        for (size_t i = 0; i < nb; ++i) {
            const size_t o = static_cast<size_t>(batch[i].off), n = static_cast<size_t>(batch[i].len);
            std::memcpy(x.twin + o, x.shadow + o, n);
            if (x.real[0]) std::memcpy(x.real[0] + o, x.twin + o, n);
            if (to_b) std::memcpy(x.real[1] + o, x.twin + o, n);
        }
        if (!x.coherent[0] || (to_b && !x.coherent[1])) {
            const uint64_t lo = batch[0].off, hi = batch[nb - 1].off + batch[nb - 1].len;
            if (x.real[0] && !x.coherent[0]) flush_real(md, x, 0, lo, hi - lo);
            if (to_b && !x.coherent[1]) {
                const BSanctioned bs;  // to_b is gated: in flight
                flush_real(md, x, 1, lo, hi - lo);
            }
        }
        copy_ns += mono_ns() - t;
        nb = 0;
    };
    const uint64_t t0 = mono_ns();
    p->runs += diff_runs(x.shadow + br.off, x.twin + br.off, static_cast<size_t>(br.len), [&](size_t off, size_t n) {
        batch[nb++] = Run{br.off + off, n};
        p->diff_bytes += n;
        if (nb == kBatch) copy_batch();
    });
    copy_batch();
    const uint64_t total = mono_ns() - t0;
    p->copy_ns += copy_ns;
    p->diff_ns += total > copy_ns ? total - copy_ns : 0;
}

// Takes the pending dirty pages of one region and writes them back. g_pass_mu and x.wb_mu held.
void drain_region(MDev& md, MemExt& x, WbPass* p) {
    const size_t ps = dirty::page_size();
    const size_t npages = x.shadow_len / ps;
    const uint64_t before = p->cand_pages;
    auto cp = [&](size_t first, size_t count) {
        writeback_pages(md, x, first, count, p);
        if (md.mem->verify_on) {
            x.run_first = first;
            x.run_count = count;
            x.run_recent = true;
            x.last_copy_after_submit = stats().a_submits.load(std::memory_order_relaxed);
        }
    };
    if (x.range) {
        x.range->pending.take_runs(cp);
    } else {
        p->full = true;  // untracked: every page, every pass
        cp(0, npages);
    }
    if (p->cand_pages != before) ++p->regions;
}

// Adds one write-back to the device totals; a fall-back pass (every page a candidate) is counted and reported once. g_pass_mu held.
void account_wb(MemDev& m, const WbPass& p, bool pass) {
    m.cand_bytes_total += p.cand_bytes;
    m.diff_bytes_total += p.diff_bytes;
    m.runs_total += p.runs;
    m.diff_ns_total += p.diff_ns;
    if (!pass) return;
    m.diff_ns_max = std::max(m.diff_ns_max, p.diff_ns);
    m.diff_bytes_max = std::max(m.diff_bytes_max, p.diff_bytes);
    if (!p.full || p.cand_pages == 0) return;
    ++m.wb_full_passes;
    if (!m.wb_fallback_logged) {
        m.wb_fallback_logged = true;
        WDB_LOG_ERROR("MIRROR_WB fallback=all_pages cand_mib=%llu", static_cast<unsigned long long>(p.cand_bytes >> 20));
    }
}

// MIRROR_WB: one line per write-back that had candidates, DEBUG; INFO when the diff took longer than 2 ms.
void log_wb(const char* why, const WbPass& p, uint64_t scan_ns) {
    if (p.cand_pages == 0) return;
    const uint64_t diff_us = p.diff_ns / 1000;
    const auto u = [](uint64_t v) { return static_cast<unsigned long long>(v); };
    if (diff_us > 2000)
        WDB_LOG_INFO("MIRROR_WB why=%s cand_pages=%llu diff_bytes=%llu runs=%llu regions=%llu scan_us=%llu diff_us=%llu copy_us=%llu", why, u(p.cand_pages),
                     u(p.diff_bytes), u(p.runs), u(p.regions), u(scan_ns / 1000), u(diff_us), u(p.copy_ns / 1000));
    else
        WDB_LOG_DEBUG("MIRROR_WB why=%s cand_pages=%llu diff_bytes=%llu runs=%llu regions=%llu scan_us=%llu diff_us=%llu copy_us=%llu", why, u(p.cand_pages),
                      u(p.diff_bytes), u(p.runs), u(p.regions), u(scan_ns / 1000), u(diff_us), u(p.copy_ns / 1000));
}

// The rung this process's upload allocations actually got (MIRROR_MEM host_rung_used; MIRROR_TOPOLOGY host_rung is the
// ceiling): the shared rung(s) that held allocations, "+shadow" when some fell back; "shadow" when none was shared.
static const char* host_rung_used(uint64_t dmabuf, uint64_t hostptr, uint64_t fallbacks, uint64_t shadow) {
    if (dmabuf && hostptr) return fallbacks ? "dmabuf+hostptr+shadow" : "dmabuf+hostptr";
    if (dmabuf) return fallbacks ? "dmabuf+shadow" : "dmabuf";
    if (hostptr) return fallbacks ? "hostptr+shadow" : "hostptr";
    return fallbacks || shadow ? "shadow" : "none";
}

void log_mem_stats(MDev& md, const char* why, bool total) {
    MemDev& m = *md.mem;
    const uint64_t now = mono_ns();
    const uint64_t dt = now - (m.last_log_ns ? m.last_log_ns : md.created_ns);
    const uint64_t passes = m.passes - m.p_passes, pages = m.pages_total - m.p_pages, bytes = m.bytes_total - m.p_bytes;
    const uint64_t scan = m.scan_ns_total - m.p_scan_ns, copy = m.copy_ns_total - m.p_copy_ns;
    const uint64_t inv_calls = m.inv_calls.load() - m.p_inv_calls, inv_bytes = m.inv_bytes.load() - m.p_inv_bytes, fl = m.flush_calls.load() - m.p_flush_calls;
    const double secs = dt ? static_cast<double>(dt) / 1e9 : 1.0;
    const uint64_t dbytes = m.diff_bytes_total - m.p_diff_bytes, druns = m.runs_total - m.p_runs, dns = m.diff_ns_total - m.p_diff_ns;
    // Stage 2b P10: since the previous line
    const uint64_t c_cbs = m.csrc_cbs.load() - m.p_csrc_cbs, c_ranges = m.csrc_ranges.load() - m.p_csrc_ranges, c_bytes = m.csrc_bytes.load() - m.p_csrc_bytes;
    const uint64_t c_over = m.csrc_overflows.load() - m.p_csrc_overflows, c_lost = m.csrc_lost.load() - m.p_csrc_lost;
    const uint64_t c_gpu = m.csrc_gpu_skips.load() - m.p_csrc_gpu_skips;
    WDB_LOG_INFO(
        "MIRROR_MEM why=%s backend=%s dt_ms=%llu passes=%llu dirty_pages=%llu dirty_bytes=%llu pages_per_pass_avg=%llu pages_per_pass_max=%llu "
        "scan_us_avg=%llu scan_us_max=%llu copy_us_avg=%llu mapped_regions=%u shadow_allocs=%llu shadow_mib=%llu readback_allocs=%llu shared_allocs=%llu "
        "direct_allocs=%llu other_allocs=%llu rung_fallbacks=%llu flush_calls=%llu inv_calls=%llu inv_bytes=%llu inv_per_s=%.1f b_map_failures=%llu scan_failures=%llu "
        "wb=twin_diff cand_pages=%llu diff_bytes=%llu runs=%llu diff_us_avg=%llu diff_us_max=%llu diff_bytes_max=%llu wb_full_passes=%llu refused_allocs=%llu "
        "init_zero_us=%llu init_zero_us_max=%llu no_tracker_allocs=%llu cached_src=%s cached_cbs=%llu cached_ranges=%llu cached_bytes=%llu cached_bytes_per_s=%.1f "
        "cached_overflows=%llu cached_lost=%llu cached_gpu_skipped=%llu cached_unpaired_allocs=%llu "
        "rebar_shared=%llu rebar_shadowed=%llu rebar_fallbacks=%llu rebar_other=%llu host_shared=%llu host_shadowed=%llu host_fallbacks=%llu "
        "host_other=%llu shadows_created=%llu shadow_created_mib=%llu shadow_mib_hwm=%llu init_zero_b_us=%llu init_zero_b_us_max=%llu "
        "dmabuf_allocs=%llu hostptr_allocs=%llu host_rung_used=%s",
        why, m.tracker ? dirty::to_string(m.tracker->backend()) : "-", static_cast<unsigned long long>(dt / 1000000), static_cast<unsigned long long>(passes),
        static_cast<unsigned long long>(pages), static_cast<unsigned long long>(bytes), static_cast<unsigned long long>(passes ? pages / passes : 0),
        static_cast<unsigned long long>(m.pages_max), static_cast<unsigned long long>(passes ? scan / passes / 1000 : 0), static_cast<unsigned long long>(m.scan_ns_max / 1000),
        static_cast<unsigned long long>(passes ? copy / passes / 1000 : 0), m.mapped_regions.load(), static_cast<unsigned long long>(m.allocs_shadow.load()),
        static_cast<unsigned long long>(m.shadow_bytes.load() >> 20), static_cast<unsigned long long>(m.allocs_readback.load()),
        static_cast<unsigned long long>(m.allocs_shared.load()), static_cast<unsigned long long>(m.allocs_direct.load()),
        static_cast<unsigned long long>(m.allocs_plain.load()),
        static_cast<unsigned long long>(m.rung_fallbacks.load()), static_cast<unsigned long long>(fl), static_cast<unsigned long long>(inv_calls),
        static_cast<unsigned long long>(inv_bytes), static_cast<double>(inv_calls) / secs, static_cast<unsigned long long>(m.b_map_failures.load()),
        static_cast<unsigned long long>(m.scan_failures), static_cast<unsigned long long>(pages), static_cast<unsigned long long>(dbytes),
        static_cast<unsigned long long>(druns), static_cast<unsigned long long>(passes ? dns / passes / 1000 : 0), static_cast<unsigned long long>(m.diff_ns_max / 1000),
        static_cast<unsigned long long>(m.diff_bytes_max), static_cast<unsigned long long>(m.wb_full_passes), static_cast<unsigned long long>(m.allocs_refused.load()),
        static_cast<unsigned long long>(m.init_zero_ns.load() / 1000), static_cast<unsigned long long>(m.init_zero_ns_max.load() / 1000),
        static_cast<unsigned long long>(m.allocs_no_tracker.load()), m.csrc ? "on" : "off", static_cast<unsigned long long>(c_cbs),
        static_cast<unsigned long long>(c_ranges), static_cast<unsigned long long>(c_bytes), static_cast<double>(c_bytes) / secs,
        static_cast<unsigned long long>(c_over), static_cast<unsigned long long>(c_lost), static_cast<unsigned long long>(c_gpu),
        static_cast<unsigned long long>(m.csrc_unpaired.load()), static_cast<unsigned long long>(m.by_class[0][0].load()),
        static_cast<unsigned long long>(m.by_class[0][1].load()), static_cast<unsigned long long>(m.by_class[0][2].load()),
        static_cast<unsigned long long>(m.by_class[0][3].load()), static_cast<unsigned long long>(m.by_class[1][0].load()),
        static_cast<unsigned long long>(m.by_class[1][1].load()), static_cast<unsigned long long>(m.by_class[1][2].load()),
        static_cast<unsigned long long>(m.by_class[1][3].load()), static_cast<unsigned long long>(m.shadows_created.load()),
        static_cast<unsigned long long>(m.shadow_created_bytes.load() >> 20), static_cast<unsigned long long>(m.shadow_bytes_hwm.load() >> 20),
        static_cast<unsigned long long>(m.init_zero_b_ns.load() / 1000), static_cast<unsigned long long>(m.init_zero_b_ns_max.load() / 1000),
        static_cast<unsigned long long>(m.allocs_dmabuf.load()), static_cast<unsigned long long>(m.allocs_hostptr.load()),
        host_rung_used(m.allocs_dmabuf.load(), m.allocs_hostptr.load(), m.rung_fallbacks.load(), m.allocs_shadow.load()));
    {  // review F3: GPU writes into shadowed upload memory, since the previous line (a new line: MIRROR_MEM's field list is kept)
        const uint64_t gm = m.gpu_readback_merges.load() - m.p_gr_merges, gb = m.gpu_readback_bytes.load() - m.p_gr_bytes, gs = m.gw_submits.load() - m.p_gw_submits;
        const uint64_t gp = m.gw_presents.load(std::memory_order_relaxed) - m.p_gw_presents;
        char mpf[32] = "-", bpf[32] = "-";  // per frame: "-" when the period had no present (headless programs)
        if (gp) {
            std::snprintf(mpf, sizeof mpf, "%.2f", static_cast<double>(gm) / static_cast<double>(gp));
            std::snprintf(bpf, sizeof bpf, "%.1f", static_cast<double>(gb) / static_cast<double>(gp));
        }
        if (m.allocs_shadow.load())
            WDB_LOG_INFO("MIRROR_GPU_WRITTEN why=%s dt_ms=%llu submits=%llu merges=%llu merged_bytes=%llu merged_bytes_per_s=%.1f pending=%u allocs=%u "
                         "d3d_upload_skips=%llu bda_reach=%u hulls=%llu presents=%llu merges_per_frame=%s merged_bytes_per_frame=%s resolve_locked=%llu",
                         why, static_cast<unsigned long long>(dt / 1000000), static_cast<unsigned long long>(gs), static_cast<unsigned long long>(gm),
                         static_cast<unsigned long long>(gb), static_cast<double>(gb) / secs, m.gwq_pending.load(), m.gpu_readback_allocs.load(),
                         static_cast<unsigned long long>(m.gw_d3d_skips.load()), m.bda_reach_n.load(), static_cast<unsigned long long>(m.gw_hulls.load()),
                         static_cast<unsigned long long>(gp), mpf, bpf,
                         static_cast<unsigned long long>(m.gw_resolve_locked.load(std::memory_order_relaxed)));
        m.p_gr_merges += gm;
        m.p_gr_bytes += gb;
        m.p_gw_submits += gs;
        m.p_gw_presents += gp;
    }
    if (total)
        WDB_LOG_INFO("MIRROR_MEM_TOTAL passes=%llu dirty_pages=%llu dirty_bytes=%llu scan_ms=%llu copy_ms=%llu flush_calls=%llu flush_pages=%llu inv_calls=%llu inv_bytes=%llu verify_pages=%llu verify_mismatch_a=%llu verify_mismatch_b=%llu host_signal_passes=%llu "
                     "cand_bytes=%llu diff_bytes=%llu runs=%llu diff_ms=%llu wb_full_passes=%llu refused_allocs=%llu scan_us=%llu diff_us=%llu verify_skipped_gpu_pages=%llu "
                     "cached_cbs=%llu cached_ranges=%llu cached_bytes=%llu cached_overflows=%llu cached_lost=%llu cached_copy_us=%llu cached_gpu_skipped=%llu "
                     "cached_unpaired_allocs=%llu",
                     static_cast<unsigned long long>(m.passes), static_cast<unsigned long long>(m.pages_total), static_cast<unsigned long long>(m.bytes_total),
                     static_cast<unsigned long long>(m.scan_ns_total / 1000000), static_cast<unsigned long long>(m.copy_ns_total / 1000000),
                     static_cast<unsigned long long>(m.flush_calls.load()), static_cast<unsigned long long>(m.flush_pages.load()),
                     static_cast<unsigned long long>(m.inv_calls.load()), static_cast<unsigned long long>(m.inv_bytes.load()), static_cast<unsigned long long>(m.v_pages),
                     static_cast<unsigned long long>(m.v_mismatch_a), static_cast<unsigned long long>(m.v_mismatch_b),
                     static_cast<unsigned long long>(m.host_signal_passes.load()), static_cast<unsigned long long>(m.cand_bytes_total),
                     static_cast<unsigned long long>(m.diff_bytes_total), static_cast<unsigned long long>(m.runs_total),
                     static_cast<unsigned long long>(m.diff_ns_total / 1000000), static_cast<unsigned long long>(m.wb_full_passes),
                     static_cast<unsigned long long>(m.allocs_refused.load()), static_cast<unsigned long long>(m.scan_ns_total / 1000),
                     static_cast<unsigned long long>(m.diff_ns_total / 1000), static_cast<unsigned long long>(m.v_skipped_gpu_pages),
                     static_cast<unsigned long long>(m.csrc_cbs.load()), static_cast<unsigned long long>(m.csrc_ranges.load()),
                     static_cast<unsigned long long>(m.csrc_bytes.load()), static_cast<unsigned long long>(m.csrc_overflows.load()),
                     static_cast<unsigned long long>(m.csrc_lost.load()), static_cast<unsigned long long>(m.csrc_ns.load() / 1000),
                     static_cast<unsigned long long>(m.csrc_gpu_skips.load()), static_cast<unsigned long long>(m.csrc_unpaired.load()));
    m.last_log_ns = now;
    m.p_csrc_cbs += c_cbs;
    m.p_csrc_ranges += c_ranges;
    m.p_csrc_bytes += c_bytes;
    m.p_csrc_overflows += c_over;
    m.p_csrc_lost += c_lost;
    m.p_csrc_gpu_skips += c_gpu;
    m.p_passes = m.passes;
    m.p_pages = m.pages_total;
    m.p_bytes = m.bytes_total;
    m.p_scan_ns = m.scan_ns_total;
    m.p_copy_ns = m.copy_ns_total;
    m.p_inv_calls = m.inv_calls.load();
    m.p_inv_bytes = m.inv_bytes.load();
    m.p_flush_calls = m.flush_calls.load();
    m.p_diff_bytes = m.diff_bytes_total;
    m.p_runs = m.runs_total;
    m.p_diff_ns = m.diff_ns_total;
    m.pages_max = 0;
    m.scan_ns_max = 0;
    m.diff_ns_max = 0;
    m.diff_bytes_max = 0;
}

// WDB_TEST_MEM=verify: after a pass, every page of the shadow that holds data (not all zero) must equal the real memory on A and
// on B. Catches a dirty page the tracker missed. Pages the GPU-write detector marked (gpu_pages) are skipped and counted
// (verify_skipped_gpu_pages): the GPU's bytes reach the shadow only through an invalidate, and B does not run A's writes under
// record_only. g_pass_mu held; single-threaded application writes only.
void verify_region(MDev& md, MemExt& x) {
    MemDev& m = *md.mem;
    const size_t ps = dirty::page_size();
    const bool to_b = x.real[1] && md.b_usable();
    for (size_t first = 0; first * ps < x.size; ++first) {
        const dirty::ByteRun br = dirty::bytes_for_pages(first, 1, x.size, ps);
        if (x.gpu_pages.npages() && x.gpu_pages.test(first)) {  // the GPU wrote (or may have written) it: A's copy is the GPU's
            ++m.v_skipped_gpu_pages;
            continue;
        }
        const uint8_t* sh = x.shadow + br.off;
        bool nonzero = false;
        for (uint64_t i = 0; i < br.len && !nonzero; ++i) nonzero = sh[i] != 0;
        if (!nonzero) continue;
        ++m.v_pages;
        const bool bad_a = x.real[0] && std::memcmp(sh, x.real[0] + br.off, br.len) != 0;
        const bool bad_b = to_b && std::memcmp(sh, x.real[1] + br.off, br.len) != 0;
        m.v_mismatch_a += bad_a;
        m.v_mismatch_b += bad_b;
        if ((bad_a || bad_b) && m.v_mismatch_a + m.v_mismatch_b <= 8)
            WDB_LOG_ERROR("MIRROR_ASSERT shadow page differs from the real memory (type=%u offset=%llu a=%s b=%s)", x.type_index, static_cast<unsigned long long>(br.off),
                          bad_a ? "differs" : "equal", to_b ? (bad_b ? "differs" : "equal") : "-");
    }
}

// One dirty pass: scans every tracked range of the process (the backend is process-wide), then writes back this device's
// pending pages (all mapped regions, or only `only`), each region under its wb_mu. `why`: submit | host_signal | unmap (MIRROR_WB).
void run_pass(MDev& md, MemExt* only, const char* why) {
    MemDev& m = *md.mem;
    std::lock_guard<std::mutex> lk(pass_mu());
    const uint64_t t0 = mono_ns();
    std::string err;
    const bool scanned = m.tracker->scan(&err);
    const uint64_t t1 = mono_ns();
    if (!scanned) {
        ++m.scan_failures;
        if (!m.scan_fail_logged) {
            m.scan_fail_logged = true;
            WDB_LOG_ERROR("MIRROR_DIRTY scan_failed backend=%s reason=%s (every page of every mapped shadow is a write-back candidate from now on, this pass included)", dirty::to_string(m.tracker->backend()), err.c_str());
        }
    }
    WbPass wb;
    wb.full = !scanned || m.tracker->backend() == dirty::Backend::FullCopy;  // every page of every active range is a candidate
    for (MemExt* x = m.head; x; x = x->next) {
        if (!x->app_mapped.load(std::memory_order_acquire) || (only && x != only)) continue;
        if (!scanned && x->range) x->range->pending.set_all();
        std::lock_guard<std::mutex> wl(x->wb_mu);
        drain_region(md, *x, &wb);
    }
    const uint64_t pages = wb.cand_pages, bytes = wb.cand_bytes;
    if (m.test_verify)
        for (MemExt* x = m.head; x; x = x->next)
            if (x->app_mapped.load(std::memory_order_acquire) && (!only || x == only)) verify_region(md, *x);
    const uint64_t t2 = mono_ns();
    ++m.passes;
    m.pages_total += pages;
    m.bytes_total += bytes;
    m.pages_max = std::max(m.pages_max, pages);
    m.scan_ns_total += t1 - t0;
    m.scan_ns_max = std::max(m.scan_ns_max, t1 - t0);
    m.copy_ns_total += t2 - t1;
    account_wb(m, wb, true);
    log_wb(why, wb, t1 - t0);
    if (t2 - (m.last_log_ns ? m.last_log_ns : md.created_ns) >= 1000000000ull) log_mem_stats(md, "periodic", false);
}

// The shadow of an allocation: mapping, twin, real mappings on A and B (kept until the allocation is freed), tracked range (inactive
// until the application maps it). Called at vkAllocateMemory, before the application can map the memory or submit work that uses it,
// so the initial contents below are established before the GPU can write them. A GPU write between allocation and the first map
// breaks the upload contract anyway (the shadow shows zeros there); WP11b's GPU-write detector reports it.
// `snapshot_fallback`: the retry at the first map when the set-up at allocation failed. The GPU may have written the memory
// since, so A is not zeroed: A's current contents become the snapshot of shadow, twin and B (invariant 19 still holds).
// Links the region into MemDev::head (listed = registered with the tracker, until shadow_teardown).
VkResult shadow_create(MDev& md, Wrapped& w, MemExt& x, bool snapshot_fallback = false) {
    MemDev& m = *md.mem;
    const size_t ps = dirty::page_size();
    const size_t len = (static_cast<size_t>(x.size) + ps - 1) / ps * ps;
    void* p = mmap(nullptr, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) return VK_ERROR_MEMORY_MAP_FAILED;
    // The twin: what A and B were last given. Private and never registered with the dirty tracker (the write-back writes it).
    void* tw = mmap(nullptr, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (tw == MAP_FAILED) {
        munmap(p, len);
        return VK_ERROR_MEMORY_MAP_FAILED;
    }
#ifdef MADV_NOHUGEPAGE  // Linux only
    madvise(p, len, MADV_NOHUGEPAGE);  // keep the tracking granularity at one page
    madvise(tw, len, MADV_NOHUGEPAGE);
#endif
    void* ra = nullptr;
    VkResult r = VK_SUCCESS;
    if (!x.real[0]) {
        r = md.tab[0]->MapMemory(md.dev[0], handle_from<VkDeviceMemory>(w.real[0]), 0, VK_WHOLE_SIZE, 0, &ra);
        if (r < 0 || !ra) {
            munmap(p, len);
            munmap(tw, len);
            return r < 0 ? r : VK_ERROR_MEMORY_MAP_FAILED;
        }
        x.real[0] = static_cast<uint8_t*>(ra);
    }
    // B's half below was decided while B was in use (this mapping, or the allocation that is creating the shadow): in flight.
    const BSanctioned b_inflight(x.real[1] != nullptr || ((w.mask & kMaskB) && md.b_usable()));
    if (!x.real[1] && (w.mask & kMaskB) && md.b_usable()) {
        void* rb = nullptr;
        VkResult rr = dtab(&md, 1)->MapMemory(md.dev[1], handle_from<VkDeviceMemory>(w.real[1]), 0, VK_WHOLE_SIZE, 0, &rb);
        if (rr >= 0 && rb) {
            x.real[1] = static_cast<uint8_t*>(rb);
        } else if (m.b_map_failures.fetch_add(1) == 0) {
            WDB_LOG_WARN("MIRROR_MEM B could not map its copy of a shadowed allocation (vk=%d): B's host-visible contents are stale for it", static_cast<int>(rr));
        }
    }
    x.shadow = static_cast<uint8_t*>(p);
    x.twin = static_cast<uint8_t*>(tw);
    x.shadow_len = len;
    // All four copies start identical (invariant 19): the twin-diff write-back only sends bytes that differ from the twin, so
    // A and B must hold what the twin says before the application can write the shadow. WDB_TEST_MEM=shadow_cached: nothing has
    // written the memory yet, so A's current contents are the snapshot (the test hack only; copying a large device-local heap over
    // PCIe would be slow). WDB_TEST_MEM=dirty_init first fills A and B with 0xA5, a stand-in for a driver that hands out non-zero
    // memory, and always zeroes.
    if (m.test_dirty_init && !snapshot_fallback) {
        for (uint32_t d = 0; d < 2; ++d) {
            if (!x.real[d]) continue;
            std::memset(x.real[d], 0xA5, static_cast<size_t>(x.size));
            if (!x.coherent[d]) flush_real(md, x, d, 0, x.size);
        }
    }
    if ((snapshot_fallback || (m.test_shadow_cached && !m.test_dirty_init)) && x.real[0]) {
        // A's current contents are the snapshot; shadow, twin and B get it.
        if (snapshot_fallback) {
            WDB_LOG_WARN("MIRROR_MEM alloc=%u size=%llu init=snapshot_fallback (shadow set up at the first map: A's contents copied to the shadow, twin and B)",
                         x.id, static_cast<unsigned long long>(x.size));
            if (!x.coherent[0] && md.tab[0]->InvalidateMappedMemoryRanges) {
                VkMappedMemoryRange ir{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr, handle_from<VkDeviceMemory>(x.mem[0]), 0, VK_WHOLE_SIZE};
                md.tab[0]->InvalidateMappedMemoryRanges(md.dev[0], 1, &ir);
            }
        }
        std::memcpy(x.shadow, x.real[0], static_cast<size_t>(x.size));
        std::memcpy(x.twin, x.real[0], static_cast<size_t>(x.size));
        if (x.real[1]) {
            std::memcpy(x.real[1], x.twin, static_cast<size_t>(x.size));
            if (!x.coherent[1]) flush_real(md, x, 1, 0, x.size);
        }
    } else {
        // Upload memory: shadow and twin are fresh zero pages; zero A and B to match (Vulkan leaves the initial contents
        // undefined). Write-only memset through the mappings (fast on write-combined memory), flushed when non-coherent.
        const uint64_t t0 = mono_ns();
        uint64_t tb = 0;
        for (uint32_t d = 0; d < 2; ++d) {
            if (!x.real[d]) continue;
            const uint64_t td = mono_ns();
            std::memset(x.real[d], 0, static_cast<size_t>(x.size));
            if (!x.coherent[d]) flush_real(md, x, d, 0, x.size);
            if (d == 1) tb = mono_ns() - td;
        }
        const uint64_t dt = mono_ns() - t0;
        m.init_zero_b_ns.fetch_add(tb, std::memory_order_relaxed);
        for (uint64_t pb = m.init_zero_b_ns_max.load(std::memory_order_relaxed);
             tb > pb && !m.init_zero_b_ns_max.compare_exchange_weak(pb, tb, std::memory_order_relaxed);) {
        }
        m.init_zero_ns.fetch_add(dt, std::memory_order_relaxed);
        uint64_t prev = m.init_zero_ns_max.load(std::memory_order_relaxed);
        while (dt > prev && !m.init_zero_ns_max.compare_exchange_weak(prev, dt, std::memory_order_relaxed)) {
        }
    }
    std::string err;
    x.range = m.tracker->add(x.shadow, len, &err);
    if (!x.range) {
        static std::atomic<bool> once{false};
        if (!once.exchange(true)) WDB_LOG_WARN("MIRROR_DIRTY a shadow could not be tracked (%s); it is copied in full on every pass", err.c_str());
    }
    const uint64_t live = m.shadow_bytes.fetch_add(2 * len) + 2 * len;  // shadow + twin
    m.shadows_created.fetch_add(1, std::memory_order_relaxed);
    if (!g_shw_on.load(std::memory_order_relaxed)) g_shw_on.store(true, std::memory_order_relaxed);  // review F3: transfers list their bytes
    m.shadow_created_bytes.fetch_add(2 * len, std::memory_order_relaxed);
    for (uint64_t h = m.shadow_bytes_hwm.load(std::memory_order_relaxed);
         live > h && !m.shadow_bytes_hwm.compare_exchange_weak(h, live, std::memory_order_relaxed);) {
    }
    std::lock_guard<std::mutex> lk(pass_mu());
    x.prev = nullptr;
    x.next = m.head;
    if (m.head) m.head->prev = &x;
    m.head = &x;
    x.listed = true;
    return VK_SUCCESS;
}

// Takes the region off the device list and the tracker, unmaps the shadow and its twin. The real memory is freed by the caller.
void shadow_teardown(MDev* md, MemExt& x) {
    const bool registered = (x.listed || x.range) && md && md->mem;
    if (registered) {
        MemDev& m = *md->mem;
        std::lock_guard<std::mutex> lk(pass_mu());
        if (x.listed) {
            if (x.prev) x.prev->next = x.next;
            else m.head = x.next;
            if (x.next) x.next->prev = x.prev;
            x.prev = x.next = nullptr;
            x.listed = false;
        }
    }
    // Review F3: the region leaves the pending submits and the device-address list; a completion-point merge that took ranges of it
    // before (gw_merge_done) runs without any lock: it ends before the shadow goes. Waited for without g_pass_mu (the merge may fault
    // into the uffd_sync handler).
    if (md && md->mem) {
        MemDev& m = *md->mem;
        std::lock_guard<std::mutex> lk(m.gwq_mu);
        x.gw_gone.store(true, std::memory_order_relaxed);
        m.gw_gen.fetch_add(1, std::memory_order_release);  // a submit resolving without the lock resolves again (mem_gw_submit)
        m.gwq.forget_alloc(&x);
        m.gwq_pending.store(static_cast<uint32_t>(m.gwq.pending()), std::memory_order_release);
        auto& v = m.bda_reach;
        v.erase(std::remove_if(v.begin(), v.end(), [&](const gwr::Range& r) { return r.alloc == &x; }), v.end());
        m.bda_reach_n.store(static_cast<uint32_t>(v.size()), std::memory_order_release);
    }
    while (x.gr_merging.load(std::memory_order_acquire)) std::this_thread::yield();
    if (registered) {
        MemDev& m = *md->mem;
        std::lock_guard<std::mutex> lk(pass_mu());
        if (x.app_mapped.exchange(false)) m.mapped_regions.fetch_sub(1);
        // Whether or not the application ever mapped it: a range left in the tracker would take the faults of a later shadow
        // at the same address (uffd_sync), losing its writes.
        if (x.range) {
            m.tracker->remove(x.range);
            x.range = nullptr;
        }
    }
    if (x.shadow) {
        munmap(x.shadow, x.shadow_len);
        if (x.twin) munmap(x.twin, x.shadow_len);
        if (md && md->mem) md->mem->shadow_bytes.fetch_sub(2 * x.shadow_len);
        x.shadow = nullptr;
        x.twin = nullptr;
    }
    x.real[0] = x.real[1] = nullptr;
}

void shadow_invalidate(MDev& md, MemExt& x, VkDeviceSize off, VkDeviceSize size);  // below

VkResult shadow_map(MDev& md, Wrapped& w, MemExt& x, VkDeviceSize offset, VkDeviceSize size, void** pp) {
    const MapWindow mw = map_window(x.size, offset, size);
    if (!mw.ok || x.app_mapped.load(std::memory_order_acquire)) return VK_ERROR_MEMORY_MAP_FAILED;  // already mapped / outside the allocation
    if (!x.shadow) {  // only when it could not be created at allocation (MIRROR_MEM WARN there)
        VkResult r = shadow_create(md, w, x, true);
        if (r < 0) return r;
    }
    {
        MemDev& m = *md.mem;
        std::lock_guard<std::mutex> lk(pass_mu());
        x.mapped_once = true;
        if (x.range) x.range->active.store(true, std::memory_order_release);
        x.app_mapped.store(true, std::memory_order_release);
        m.mapped_regions.fetch_add(1);
    }
    // Review F3: the first map of an allocation the GPU wrote while nobody could read it (gw_complete skips unmapped ones) brings the
    // GPU's bytes in, once: the whole allocation, three-way (no lock but wb_mu). seq_cst: either a completion point that skipped this
    // allocation sees gw_mapped, or this map sees the gpu_readback its submit set before going out.
    if (!x.gw_mapped.exchange(true) && x.gpu_readback.load() && md.mem && !md.mem->gw_a_lost.load(std::memory_order_acquire)) {
        shadow_invalidate(md, x, 0, x.size);
        md.mem->gw_first_map_merges.fetch_add(1, std::memory_order_relaxed);
    }
    *pp = x.shadow + mw.off;
    return VK_SUCCESS;
}

void shadow_unmap(MDev& md, MemExt& x) {
    if (!x.app_mapped.load(std::memory_order_acquire)) return;
    run_pass(md, &x, "unmap");  // the final write-back of everything the application wrote while it was mapped
    std::lock_guard<std::mutex> lk(pass_mu());
    if (x.range) x.range->active.store(false, std::memory_order_release);
    if (x.app_mapped.exchange(false)) md.mem->mapped_regions.fetch_sub(1);
}

// vkFlushMappedMemoryRanges on a shadow: an explicit dirty hint, the changed bytes of the pages are written back now.
void shadow_flush(MDev& md, MemExt& x, VkDeviceSize off, VkDeviceSize size) {
    if (!x.app_mapped.load(std::memory_order_acquire)) return;
    const dirty::PageSpan sp = dirty::pages_for_range(off, size, x.size, dirty::page_size());
    if (sp.count == 0) return;
    std::lock_guard<std::mutex> lk(pass_mu());
    if (!x.listed) return;
    WbPass wb;
    {
        std::lock_guard<std::mutex> wl(x.wb_mu);
        writeback_pages(md, x, sp.first, sp.count, &wb);
    }
    account_wb(*md.mem, wb, false);
    log_wb("flush", wb, 0);
    md.mem->flush_calls.fetch_add(1);
    md.mem->flush_pages.fetch_add(sp.count);
}

// vkInvalidateMappedMemoryRanges on a shadow: GPU-written data of A becomes visible in the shadow. Under the region's wb_mu
// (invariant 20): A's range is invalidated (non-coherent types), then a three-way merge (writeback.h merge_invalidate): where
// the shadow still differs from the twin (CPU writes not written back yet, possibly on the same page) the shadow byte is
// kept and the twin left as it is, so it is still written back; everywhere else A is read once into the twin and copied to
// the shadow, so the next write-back sees shadow == twin there and never writes those bytes back. Not under g_pass_mu: the
// write into the shadow may fault into the uffd_sync handler, which takes neither lock.
void shadow_invalidate(MDev& md, MemExt& x, VkDeviceSize off, VkDeviceSize size) {
    MemDev& m = *md.mem;
    if (!x.shadow || !x.twin || !x.real[0] || off >= x.size) return;
    const uint64_t len = (size == VK_WHOLE_SIZE || size > x.size - off) ? x.size - off : size;
    if (len == 0) return;
    std::lock_guard<std::mutex> wl(x.wb_mu);
    if (!x.coherent[0]) {
        const AtomRange ar = atom_align(off, len, m.atom, x.size);
        VkMappedMemoryRange r{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr, handle_from<VkDeviceMemory>(x.mem[0]), ar.off, ar.size};
        if (md.tab[0]->InvalidateMappedMemoryRanges) md.tab[0]->InvalidateMappedMemoryRanges(md.dev[0], 1, &r);
    }
    merge_invalidate(x.shadow + off, x.twin + off, x.real[0] + off, static_cast<size_t>(len));
    m.inv_calls.fetch_add(1);
    m.inv_bytes.fetch_add(len);
}


// ---- WDB_VERIFY ---------------------------------------------------------------------------------------------------------------
// When work is observed complete on both devices (a fence wait that covered B and the newest submit, a status poll that saw B caught
// up, an idle wait), a bounded sample is compared:
//   shadow memory  A's and B's real mappings of sampled pages: the most recent copied (dirty) run of a region, then random pages.
//                  Both mappings are cleared at allocation, so pages nobody wrote are equal. Allocations that a query-result copy
//                  wrote into (timestamps differ between devices) are never compared.
//   twin redirect  B's transfer writes meant for shared-host memory went to a B-private twin (b_verify_redirect); the bytes B
//                  wrote (not the sentinel) are compared with A's destination. Query-result copies are never redirected (timestamps).
// Never blocks: the pass and twin mutexes are only try-locked and at most `verify_sample` pages / kTwinWindow bytes of twin are
// touched per check.
constexpr uint64_t kVerifyMinIntervalNs = 5ull * 1000 * 1000;  // at most one unforced check per 5 ms
constexpr uint8_t kTwinSentinel = 0xA5;
constexpr uint64_t kTwinMaxBytes = 64ull << 20;                // larger buffers get no twin (counted as skipped)
constexpr uint64_t kTwinWindow = 256ull << 10;                 // twin bytes compared per check (over all twins)
constexpr uint32_t kVerifyMismatchLogMax = 16;

unsigned long long ull(uint64_t v) { return static_cast<unsigned long long>(v); }

std::atomic<uint32_t> g_alloc_id{0};
std::atomic<uint64_t> g_shadow_cmd[kMirrorCmdCount];  // GPU transfer writes on A into shadow-backed memory, per command (zero-initialised)

std::mutex g_name_mu;  // MemExt::name / BufExt::name

// MIRROR_SHADOW_GPU_WRITE_TOTAL: per-command breakdown of the shadow_gpu_writes counter, with the per-kind split and the storage
// descriptor counters (device destroy). Silent when all are zero.
void log_shadow_gpu_write_totals() {
    const Stats& st = stats();
    const uint64_t total = st.shadow_gpu_writes.load(std::memory_order_relaxed);
    const uint64_t ro = st.shadow_storage_binds_ro.load(std::memory_order_relaxed), rw = st.shadow_storage_binds_rw.load(std::memory_order_relaxed),
                   unk = st.shadow_storage_binds_unknown.load(std::memory_order_relaxed), uav = st.shadow_uav_binds.load(std::memory_order_relaxed),
                   trans = st.shadow_storage_rw_transitions.load(std::memory_order_relaxed);
    if (total == 0 && ro == 0 && rw == 0 && unk == 0 && uav == 0) return;
    std::string cmds;
    for (size_t i = 0; i < kMirrorCmdCount; ++i) {
        const uint64_t n = g_shadow_cmd[i].load(std::memory_order_relaxed);
        if (!n) continue;
        cmds += (cmds.empty() ? "" : ",");
        cmds += std::string(kMirrorCmdNames[i]) + ":" + std::to_string(n);
    }
    WDB_LOG_INFO("MIRROR_SHADOW_GPU_WRITE_TOTAL total=%llu xfer=%llu image=%llu xfb=%llu storage_binds_ro=%llu storage_binds_rw=%llu storage_binds_unknown=%llu uav_binds=%llu rw_transitions=%llu cmds=%s", ull(total),
                 ull(st.shadow_gpu_writes_xfer.load(std::memory_order_relaxed)), ull(st.shadow_gpu_writes_image.load(std::memory_order_relaxed)),
                 ull(st.shadow_gpu_writes_xfb.load(std::memory_order_relaxed)), ull(ro), ull(rw), ull(unk), ull(uav), ull(trans), cmds.empty() ? "-" : cmds.c_str());
}

uint64_t vf_rand(MemDev& m) {  // xorshift64*, g_pass_mu held
    m.vf_rng ^= m.vf_rng >> 12;
    m.vf_rng ^= m.vf_rng << 25;
    m.vf_rng ^= m.vf_rng >> 27;
    return m.vf_rng * 0x2545F4914F6CDD1Dull;
}

std::string hex8(const uint8_t* p, uint64_t avail) {
    char buf[24] = {};
    const uint64_t n = avail < 8 ? avail : 8;
    for (uint64_t i = 0; i < n; ++i) std::snprintf(buf + i * 2, 3, "%02x", p[i]);
    return std::string(buf);
}

// One VERIFY_MISMATCH line (the first kVerifyMismatchLogMax; all are counted). `off` is the byte offset in the allocation of the first
// differing byte, a / b point at the compared bytes (len of them) from there.
void log_mismatch(MDev& md, const char* kind, const MemExt* x, uint64_t off, const uint8_t* a, const uint8_t* b, uint64_t avail, const void* buf) {
    MemDev& m = *md.mem;
    const uint64_t n = m.vf_mismatch.fetch_add(1, std::memory_order_relaxed);
    stats().verify_mismatch.fetch_add(1, std::memory_order_relaxed);
    if (n >= kVerifyMismatchLogMax) return;
    WDB_LOG_ERROR("VERIFY_MISMATCH kind=%s alloc=%u type=%u offset=%llu a=%s b=%s last_copy_after_submit=%llu last_submit=%llu gpu_writes=%llu buf=0x%llx", kind,
                  x ? x->id : 0, x ? x->type_index : 0, ull(off), hex8(a, avail).c_str(), hex8(b, avail).c_str(), ull(x ? x->last_copy_after_submit : 0),
                  ull(stats().a_submits.load(std::memory_order_relaxed)), ull(x ? x->gpu_writes.load(std::memory_order_relaxed) : 0), ull(reinterpret_cast<uintptr_t>(buf)));
    log::flush();
}

void invalidate_real(MDev& md, const MemExt& x, uint32_t d, uint64_t off, uint64_t len) {
    if (x.coherent[d]) return;
    const AtomRange ar = atom_align(off, len, md.mem->atom, x.size);
    if (ar.size == 0 || !dtab(&md, d)->InvalidateMappedMemoryRanges) return;
    VkMappedMemoryRange r{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr, handle_from<VkDeviceMemory>(x.mem[d]), ar.off, ar.size};
    dtab(&md, d)->InvalidateMappedMemoryRanges(md.dev[d], 1, &r);
}

bool verify_eligible(const MemExt& x) {
    return x.shadow && x.real[0] && x.real[1] && x.listed && x.mapped_once && !x.verify_volatile.load(std::memory_order_relaxed);
}

// Compares one page of the real mappings. g_pass_mu held.
void verify_page(MDev& md, MemExt& x, size_t page) {
    MemDev& m = *md.mem;
    const size_t ps = dirty::page_size();
    const dirty::ByteRun br = dirty::bytes_for_pages(page, 1, x.size, ps);
    if (br.len == 0) return;
    if (m.corrupt_test && !m.corrupt_fired.exchange(true)) {  // WDB_TEST_B_CORRUPT: a deliberate difference on B, to prove the check fires
        x.real[1][br.off] = static_cast<uint8_t>(x.real[1][br.off] ^ 0xFF);
        WDB_LOG_WARN("VERIFY_TEST_B_CORRUPT injected alloc=%u offset=%llu (WDB_TEST_B_CORRUPT=1: one byte of B's copy was flipped)", x.id, ull(br.off));
    }
    invalidate_real(md, x, 0, br.off, br.len);
    invalidate_real(md, x, 1, br.off, br.len);
    const uint8_t* a = x.real[0] + br.off;
    const uint8_t* b = x.real[1] + br.off;
    if (std::memcmp(a, b, br.len) == 0) {
        m.vf_pages_ok.fetch_add(1, std::memory_order_relaxed);
        stats().verify_ok.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    uint64_t i = 0;
    while (a[i] == b[i]) ++i;
    log_mismatch(md, "shadow", &x, br.off + i, a + i, b + i, br.len - i, nullptr);
}

void verify_shadow_samples(MDev& md, uint32_t budget) {
    if (!md.b_usable()) return;  // invariant 22: B's side is no longer kept, so there is nothing to compare
    const BSanctioned bs;        // gated: in flight
    MemDev& m = *md.mem;
    const size_t ps = dirty::page_size();
    uint32_t left = budget;
    for (MemExt* x = m.head; x && left; x = x->next) {  // 1. the most recent copied run of each region
        if (!x->run_recent) continue;
        x->run_recent = false;
        if (!verify_eligible(*x) || x->run_count == 0) continue;
        const size_t page = x->run_first + static_cast<size_t>(vf_rand(m) % x->run_count);
        if (page * ps < x->size) verify_page(md, *x, page);
        --left;
    }
    if (!left) return;
    uint64_t total = 0;
    for (MemExt* x = m.head; x; x = x->next)
        if (verify_eligible(*x)) total += (x->size + ps - 1) / ps;
    if (!total) return;
    uint64_t pick[256];
    const uint32_t n = std::min<uint32_t>(left, 256);
    for (uint32_t i = 0; i < n; ++i) pick[i] = vf_rand(m) % total;
    std::sort(pick, pick + n);
    uint64_t base = 0;
    uint32_t k = 0;
    for (MemExt* x = m.head; x && k < n; x = x->next) {  // 2. random pages, one walk over the regions
        if (!verify_eligible(*x)) continue;
        const uint64_t np = (x->size + ps - 1) / ps;
        while (k < n && pick[k] < base + np) verify_page(md, *x, static_cast<size_t>(pick[k++] - base));
        base += np;
    }
}

// A's bytes behind a shared-host buffer, or null (not mapped by the application, or no way to reach them).
const uint8_t* shared_a_bytes(const BufExt& be, uint64_t* avail) {
    MemExt* x = (be.mem && be.mem->magic_type == wrap_magic<VkDeviceMemory>()) ? ext_of(be.mem) : nullptr;
    if (!x || !x->shared) return nullptr;
    const uint8_t* base = x->host_ptr ? x->host_ptr : x->a_map.load(std::memory_order_acquire);
    if (!base || be.bind_off >= x->size) return nullptr;
    *avail = x->size - be.bind_off;
    return base + be.bind_off;
}

// At most kTwinWindow bytes over all twins per check. Each compared window is refilled with the sentinel at once (never the whole
// twin in one go); `dirty` is cleared when a pass over a twin starts, so a redirect recorded during the pass sets it again.
void verify_twin_samples(MDev& md) {
    if (!md.b_usable()) return;  // invariant 22
    const BSanctioned bs;        // gated: in flight
    MemDev& m = *md.mem;
    std::unique_lock<std::mutex> lk(m.twin_mu, std::try_to_lock);
    if (!lk.owns_lock()) return;  // a recording thread is making a twin: never wait for it
    uint64_t budget = kTwinWindow;
    for (Twin* t : m.twins) {
        if (!budget) break;
        if (!t->dirty.load(std::memory_order_acquire)) continue;
        auto* be = static_cast<BufExt*>(t->dst->ext);
        uint64_t avail = 0;
        const uint8_t* a = be ? shared_a_bytes(*be, &avail) : nullptr;
        if (!a) {
            m.vf_skipped.fetch_add(1, std::memory_order_relaxed);
            stats().verify_skipped.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        if (t->cursor == 0) t->dirty.store(false, std::memory_order_release);
        const uint64_t end = std::min<uint64_t>({t->size, t->cursor + budget, avail});
        if (end > t->cursor) budget -= end - t->cursor;
        uint64_t compared = 0;
        bool bad = false;
        for (uint64_t i = t->cursor; i < end; ++i) {
            if (t->map[i] == kTwinSentinel) continue;  // B did not write this byte
            ++compared;
            if (t->map[i] != a[i] && !bad) {
                bad = true;
                MemExt* x = ext_of(be->mem);
                log_mismatch(md, "twin", x, be->bind_off + i, a + i, t->map + i, end - i, reinterpret_cast<const void*>(handle_bits(t->buf)));
            }
        }
        m.vf_twin_bytes_ok.fetch_add(bad ? 0 : compared, std::memory_order_relaxed);
        stats().verify_twin_bytes.fetch_add(bad ? 0 : compared, std::memory_order_relaxed);
        if (end > t->cursor) std::memset(t->map + t->cursor, kTwinSentinel, static_cast<size_t>(end - t->cursor));  // ready for the next writes
        t->cursor = end;
        if (end >= t->size || end >= avail) t->cursor = 0;  // fully compared (bytes past A's reach are never compared)
    }
}

// VERIFY_OK n=<ranges compared since the previous line> (pages + twin windows) plus totals. g_pass_mu held.
void log_verify_ok(MDev& md, const char* why) {
    MemDev& m = *md.mem;
    const uint64_t ok = m.vf_pages_ok.load(), twin = m.vf_twin_bytes_ok.load();
    const uint64_t n = (ok - m.vf_p_ok) + (twin - m.vf_p_twin);
    if (n == 0 && std::strcmp(why, "destroy") != 0) return;
    WDB_LOG_INFO("VERIFY_OK n=%llu why=%s total_pages=%llu twin_bytes=%llu mismatches=%llu skipped=%llu redirects=%llu sample=%u", ull(n), why, ull(ok), ull(twin),
                 ull(m.vf_mismatch.load()), ull(m.vf_skipped.load()), ull(m.vf_redirects.load()), m.verify_sample);
    m.vf_p_ok = ok;
    m.vf_p_twin = twin;
    m.vf_log_ns = mono_ns();
}

// B-private twin of a shared-host buffer (b_verify_redirect). nullptr: none could be made.
Twin* ensure_twin(MDev& md, Wrapped* w, BufExt& be) {
    MemDev& m = *md.mem;
    std::lock_guard<std::mutex> lk(m.twin_mu);
    if (be.twin) return be.twin;
    if (be.size == 0 || be.size > kTwinMaxBytes) {
        m.vf_skipped.fetch_add(1, std::memory_order_relaxed);
        stats().verify_skipped.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    const VkuDeviceDispatchTable* t = dtab(&md, 1);
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, be.size, VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                          VK_SHARING_MODE_EXCLUSIVE, 0, nullptr};
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    void* map = nullptr;
    auto fail = [&]() -> Twin* {
        if (mem) hetero::b_alloc_free(md, mem);
        if (mem) t->FreeMemory(md.dev[1], mem, nullptr);
        if (buf) t->DestroyBuffer(md.dev[1], buf, nullptr);
        m.vf_skipped.fetch_add(1, std::memory_order_relaxed);
        stats().verify_skipped.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    };
    if (t->CreateBuffer(md.dev[1], &bi, nullptr, &buf) < 0) return fail();
    VkMemoryRequirements rq{};
    t->GetBufferMemoryRequirements(md.dev[1], buf, &rq);
    int pick = -1;
    const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (uint32_t i = 0; i < m.mem_b.memoryTypeCount && pick < 0; ++i)
        if (((rq.memoryTypeBits >> i) & 1u) && (m.mem_b.memoryTypes[i].propertyFlags & want) == want) pick = static_cast<int>(i);
    if (pick < 0) return fail();
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, rq.size, static_cast<uint32_t>(pick)};
    if (!hetero::b_alloc_admit(md, rq.size, "verify_twin")) return fail();  // chaos exec: B's budget (3.8.3)
    if (t->AllocateMemory(md.dev[1], &ai, nullptr, &mem) < 0) return fail();
    hetero::b_alloc_done(md, mem, rq.size);
    if (t->BindBufferMemory(md.dev[1], buf, mem, 0) < 0) return fail();
    if (t->MapMemory(md.dev[1], mem, 0, VK_WHOLE_SIZE, 0, &map) < 0 || !map) return fail();
    std::memset(map, kTwinSentinel, static_cast<size_t>(be.size));
    auto* tw = new (std::nothrow) Twin;
    if (!tw) return fail();
    tw->dst = w;
    tw->buf = buf;
    tw->mem = mem;
    tw->map = static_cast<uint8_t*>(map);
    tw->size = be.size;
    be.twin = tw;
    m.twins.push_back(tw);
    return tw;
}

// Takes the twin of a buffer off the device list and destroys it on B (when B is still in use). twin_mu is taken here.
void release_twin(MDev& md, BufExt& be) {
    MemDev* m = md.mem;
    Twin* tw = be.twin;
    if (!tw) return;
    if (m) {
        std::lock_guard<std::mutex> lk(m->twin_mu);
        m->twins.erase(std::remove(m->twins.begin(), m->twins.end(), tw), m->twins.end());
    }
    // Invariant 22: B may still be running a copy into the twin. The buffer goes before its memory (the deferred list runs in
    // this order too, oldest first).
    if (!b_defer(md, deferred_destroy(md.tab[1]->DestroyBuffer, tw->buf, nullptr))) md.tab[1]->DestroyBuffer(md.dev[1], tw->buf, nullptr);
    hetero::b_alloc_free(md, tw->mem);
    if (!b_defer(md, deferred_destroy(md.tab[1]->FreeMemory, tw->mem, nullptr))) md.tab[1]->FreeMemory(md.dev[1], tw->mem, nullptr);
    be.twin = nullptr;
    delete tw;
}

}  // namespace

// ---- device lifetime ---------------------------------------------------------------------------------------------------

bool mem_shared_pages(const Wrapped* mem) {
    const MemExt* x = ext_of(mem);
    return x && x->shared;
}

bool mem_b_gets_host_writes(const MDev& md) {
    const MemDev* m = md.mem;
    return m && (m->tracker || !dirty_tracker_needed(m->ceiling));
}

// MIRROR_MEM_INIT hostptr_types=: "-" off the hostptr ceiling or unprobed, else A's importable types as a hex mask.
static std::string hostptr_types_text(const MemDev& m) {
    if (m.ceiling != HostRung::Hostptr || !m.hostptr_probed) return "-";
    char b[16];
    std::snprintf(b, sizeof b, "0x%x", m.hostptr_types);
    return b;
}

void mem_device_created(MDev& md) {
    auto m = std::make_unique<MemDev>();
    InstanceState* st = md.inst;
    const VkuInstanceDispatchTable& at = st->inst->table;
    if (at.GetPhysicalDeviceMemoryProperties) at.GetPhysicalDeviceMemoryProperties(md.phys_a, &m->mem_a);
    m->mem_b = st->bring.b_mem;
    if (at.GetPhysicalDeviceProperties) {
        VkPhysicalDeviceProperties p{};
        at.GetPhysicalDeviceProperties(md.phys_a, &p);
        m->atom = std::max<VkDeviceSize>(1, p.limits.nonCoherentAtomSize);
    }
    if (md.hetero) m->atom = std::max(m->atom, md.hetero->atom);  // chaos exec (IV5): flush / invalidate granularity of both sides
    // minImportedHostPointerAlignment of A and B (hostptr rung).
    auto host_align = [](const VkuInstanceDispatchTable& t, VkPhysicalDevice pd, Props2 allowed) -> uint64_t {
        auto fn = props2_pick(t.GetPhysicalDeviceProperties2, t.GetPhysicalDeviceProperties2KHR, allowed);
        if (!fn) return 0;
        VkPhysicalDeviceExternalMemoryHostPropertiesEXT h{};
        h.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT;
        VkPhysicalDeviceProperties2 p2{};
        p2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        p2.pNext = &h;
        fn(pd, &p2);
        return h.minImportedHostPointerAlignment;
    };
    HostRung ceiling = md.report.caps.host_rung;
    const char* basis = md.report.rung_basis;  // topology.h host_rung_basis, or what changed it below
    // WDB_TEST_MEM=hostptr|dmabuf (whole tokens): use that rung wherever its capability probe passed (lavapipe is otherwise always
    // shadow). With `shadow` or `no_shared` as well, the per-allocation cap below still makes every upload allocation a shadow.
    if (test_mem_has(st->test_mem, "hostptr") && md.report.hostptr.outcome == Tri::Yes) {
        ceiling = HostRung::Hostptr;
        basis = "test_mem_hostptr";
    } else if (test_mem_has(st->test_mem, "dmabuf") && md.report.dmabuf.outcome == Tri::Yes) {
        ceiling = HostRung::Dmabuf;
        basis = "test_mem_dmabuf";
    }
    if (ceiling == HostRung::Hostptr) {
        const uint64_t a = md.ext_host ? host_align(at, md.phys_a, st->a_props2) : 0, b = md.ext_host ? host_align(st->bring.itab, st->bring.phys, Props2::Auto) : 0;
        m->host_align = (a && b) ? std::max(a, b) : 0;
        if (m->host_align == 0 || m->host_align > dirty::page_size() || !md.tab[0]->GetMemoryHostPointerPropertiesEXT || !md.tab[1]->GetMemoryHostPointerPropertiesEXT) {
            ceiling = HostRung::Shadow;
            basis = "hostptr_unusable";
        } else {
            // Which of A's types can take a host-pointer import (one page, once): the ReBAR class then goes straight to shadow
            // per allocation (hostptr_rung_for_type) instead of an mmap and a failed import each time.
            const size_t len = std::max<size_t>(dirty::page_size(), static_cast<size_t>(m->host_align));
            void* p = mmap(nullptr, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
            if (p != MAP_FAILED) {
                VkMemoryHostPointerPropertiesEXT props{VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT, nullptr, 0};
                if (md.tab[0]->GetMemoryHostPointerPropertiesEXT(md.dev[0], VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, p, &props) == VK_SUCCESS) {
                    VkMemoryPropertyFlags f[VK_MAX_MEMORY_TYPES];
                    const uint32_t n = std::min<uint32_t>(m->mem_a.memoryTypeCount, VK_MAX_MEMORY_TYPES);
                    for (uint32_t i = 0; i < n; ++i) f[i] = m->mem_a.memoryTypes[i].propertyFlags;
                    m->hostptr_types = hostptr_importable_types(f, n, props.memoryTypeBits, true);
                    m->hostptr_probed = true;
                }
                munmap(p, len);
            }
        }
    } else if (ceiling == HostRung::Dmabuf) {
        if (!md.ext_dmabuf || !md.tab[0]->GetMemoryFdKHR || !md.tab[1]->GetMemoryFdPropertiesKHR) {
            ceiling = HostRung::Shadow;
            basis = "dmabuf_unusable";
        }
    }
    m->ceiling = ceiling;
    m->test = mem_test_flags(st->test_mem);  // `shadow` implies no_shared (decide_alloc caps the shared rungs per allocation)
    m->test_shadow_cached = m->test.shadow_cached;
    m->test_noncoherent = st->test_mem.find("noncoherent") != std::string::npos;
    m->test_verify = st->test_mem.find("verify") != std::string::npos;
    m->test_dirty_init = test_mem_has(st->test_mem, "dirty_init");
    m->test_no_gpu_readback = test_mem_has(st->test_mem, "no_gpu_readback");
    // Review F3: D3D12's upload rule applies to vkd3d-proton (engine "vkd3d"); WDB_TEST_MEM=no_d3d_upload_rule turns it off,
    // d3d_upload_rule turns it on for any engine (tests).
    m->d3d_upload_rule = (st->afr.engine == afr::gate::Engine::Vkd3d || test_mem_has(st->test_mem, "d3d_upload_rule")) &&
                         !test_mem_has(st->test_mem, "no_d3d_upload_rule");
    // Stage 2b P10 (ruling 27): whenever B executes work (mirror b_exec=full, afr); a record-only B reads nothing.
    m->csrc = st->cached_src && md.b_executes() && md.b_usable();
    if (m->csrc) g_cached_src.store(true, std::memory_order_relaxed);
    m->verify_on = st->verify;
    m->verify_sample = st->verify_sample;
    m->corrupt_test = st->verify && st->test_b_corrupt;
    if (dirty_tracker_needed(ceiling)) {
        m->tracker = dirty::acquire(st->dirty_knob);
        if (!m->tracker)
            WDB_LOG_ERROR("MIRROR_DIRTY backend=none reason=acquire_failed (no dirty tracker, not even fullcopy: upload memory is mapped from A directly and B's copy "
                          "is stale; counted as no_tracker_allocs)");
    } else {
        // direct_a: no tracker, so no userfaultfd and no uffd handler thread in the process. Selecting a backend would create
        // them (its self-test arms a range), so the backend this environment offers is not probed here.
        WDB_LOG_INFO("MIRROR_DIRTY backend=none reason=direct_a");
    }
    WDB_LOG_INFO("MIRROR_MEM_INIT host_rung_ceiling=%s host_rung_basis=%s b_exec=%s test_mem_shadow=%d no_shared=%d dirty_tracking=%s backend=%s atom=%llu host_align=%llu "
                 "budget_pct=%u hide_rebar=%d verify=%d verify_sample=%u test_b_corrupt=%d cached_src=%d hostptr_types=%s",
                 to_string(ceiling), basis, to_string(md.b_exec()), test_mem_has(st->test_mem, "shadow") ? 1 : 0, m->test.no_shared ? 1 : 0,
                 ceiling == HostRung::DirectA ? "off" : "on", m->tracker ? dirty::to_string(m->tracker->backend()) : "-", static_cast<unsigned long long>(m->atom),
                 static_cast<unsigned long long>(m->host_align), st->budget_pct, st->hide_rebar ? 1 : 0, m->verify_on ? 1 : 0, m->verify_sample, m->corrupt_test ? 1 : 0,
                 m->csrc ? 1 : 0, hostptr_types_text(*m).c_str());
    if (st->test_b_corrupt && !st->verify) WDB_LOG_WARN("mirror: WDB_TEST_B_CORRUPT=1 has no effect without WDB_VERIFY=1");
    static std::atomic<bool> bda_once{false};
    if (!bda_once.exchange(true))
        WDB_LOG_INFO("MIRROR_GPU_WRITE_DETECTOR Shader writes through buffer device addresses (vkd3d-proton root descriptors and raw-VA views) are invisible to the "
                     "layer; shadow_gpu_writes=0 does not prove the GPU never wrote upload-class memory.");
    md.mem = m.release();
}

void mem_device_destroying(MDev& md) {
    MemDev* m = md.mem;
    if (!m) return;
    log_mem_stats(md, "destroy", true);  // direct_a has no tracker but its direct_allocs count
    if (m->verify_on) {
        {
            std::lock_guard<std::mutex> lk(pass_mu());
            log_verify_ok(md, "destroy");
        }
        std::vector<Twin*> twins;
        {
            std::lock_guard<std::mutex> lk(m->twin_mu);
            twins.swap(m->twins);
        }
        for (Twin* tw : twins) {  // twins of buffers the application leaked; B is idle (device.cpp drained it)
            if (md.b_usable()) {
                md.tab[1]->DestroyBuffer(md.dev[1], tw->buf, nullptr);
                hetero::b_alloc_free(md, tw->mem);
                md.tab[1]->FreeMemory(md.dev[1], tw->mem, nullptr);
            }
            if (auto* be = static_cast<BufExt*>(tw->dst->ext)) be->twin = nullptr;
            delete tw;
        }
    }
    log_shadow_gpu_write_totals();
    if (m->gpu_readback_allocs.load() || m->gw_submits.load() || m->gw_d3d_skips.load())  // ruling 60, U3; review F3
        WDB_LOG_INFO("MIRROR_SHADOW_GPU_READBACK_TOTAL allocs=%u merges=%llu bytes=%llu submits=%llu ranges=%llu listed_bytes=%llu pending=%u cancels=%llu "
                     "d3d_upload_skips=%llu d3d_upload_rule=%d hulls=%llu unmapped_skips=%llu first_maps=%llu",
                     m->gpu_readback_allocs.load(), ull(m->gpu_readback_merges.load()), ull(m->gpu_readback_bytes.load()), ull(m->gw_submits.load()),
                     ull(m->gw_ranges.load()), ull(m->gw_listed_bytes.load()), m->gwq_pending.load(), ull(m->gw_cancels.load()), ull(m->gw_d3d_skips.load()),
                     m->d3d_upload_rule ? 1 : 0, ull(m->gw_hulls.load()), ull(m->gw_unmapped_skips.load()), ull(m->gw_first_map_merges.load()));
    log_reflect_totals();
    // Allocations the application leaked: drop their shadows now (the wrappers outlive the device).
    for (;;) {
        MemExt* x = nullptr;
        {
            std::lock_guard<std::mutex> lk(pass_mu());
            x = m->head;
        }
        if (!x) break;
        shadow_teardown(&md, *x);
        x->md = nullptr;
    }
    md.mem = nullptr;
    if (m->tracker) dirty::release();  // stops and joins the uffd handler thread when this was the last device
    delete m;
}

void mem_pre_submit(MirrorDevice* mdp, VkQueue /*appQueue*/) {
    MDev* md = static_cast<MDev*>(mdp);
    if (md && md->mem && md->mem->verify_on) md->mem->sub_seq.fetch_add(1, std::memory_order_acq_rel);
    if (!md || !md->mem || !md->mem->tracker) return;
    if (md->mem->mapped_regions.load(std::memory_order_acquire) == 0) return;
    guard_void("mem_pre_submit", [&] { run_pass(*md, nullptr, "submit"); });
}

void mem_pre_host_signal(MirrorDevice* mdp) {
    MDev* md = static_cast<MDev*>(mdp);
    if (md && md->mem && md->mem->verify_on) md->mem->sub_seq.fetch_add(1, std::memory_order_acq_rel);
    if (!md || !md->mem || !md->mem->tracker) return;
    if (md->mem->mapped_regions.load(std::memory_order_acquire) == 0) return;
    guard_void("mem_pre_host_signal", [&] {
        run_pass(*md, nullptr, "host_signal");
        md->mem->host_signal_passes.fetch_add(1, std::memory_order_relaxed);
    });
}

// B forced to execute on a shared VM while the application uses BDA: B's shaders chase A's addresses, so its results differ by design (DESIGN.md D2).
bool verify_bda_unreplayed(MDev& md) {
    if (!md.mem->bda_alloc.load(std::memory_order_relaxed) || md.report.topology != Topology::SameShared) return false;
    static std::atomic<bool> noted{false};
    if (!noted.exchange(true)) WDB_LOG_INFO("VERIFY_SKIP reason=bda_shared_vm (B executes with A's buffer addresses on a shared VM; its results are not comparable)");
    return true;
}

void mem_note_fence_submit(MDev* md, const Wrapped* fence) {
    if (!md || !md->mem || !md->mem->verify_on || !fence) return;
    MemDev& m = *md->mem;
    std::lock_guard<std::mutex> lk(m.fseq_mu);
    if (m.fseq.size() > 4096) m.fseq.clear();  // stale entries only ever make a check skip
    m.fseq[fence] = m.sub_seq.load(std::memory_order_acquire);
}

void mem_verify_complete(MDev* md, bool force, const Wrapped* const* fences, uint32_t nfences) {
    if (!md || !md->mem || !md->mem->verify_on || !md->b_usable() || !md->b_executes()) return;  // record_only: B ran nothing to compare
    MemDev& m = *md->mem;
    if (verify_bda_unreplayed(*md)) return;
    const uint64_t now = mono_ns();
    if (!force && now - m.vf_last_ns.load(std::memory_order_relaxed) < kVerifyMinIntervalNs) return;
    std::unique_lock<std::mutex> lk(pass_mu(), std::try_to_lock);
    if (!lk.owns_lock()) return;  // a frame is never blocked for a check
    if (!force) {  // frames in flight write memory too: compare only when the waited fences cover the newest submit
        uint64_t newest = 0;
        {
            std::lock_guard<std::mutex> fl(m.fseq_mu);
            for (uint32_t i = 0; i < nfences; ++i) {
                auto it = m.fseq.find(fences[i]);
                if (it != m.fseq.end()) newest = std::max(newest, it->second);
            }
        }
        if (newest == 0 || newest != m.sub_seq.load(std::memory_order_acquire)) return;
    }
    m.vf_last_ns.store(now, std::memory_order_relaxed);
    guard_void("mem_verify_complete", [&] {
        verify_shadow_samples(*md, m.verify_sample);
        verify_twin_samples(*md);
        if (now - m.vf_log_ns >= 1000000000ull) log_verify_ok(*md, "periodic");
    });
}

void mem_stats_snapshot(MDev& md, MemStatsView* v) {
    *v = MemStatsView{};
    MemDev* m = md.mem;
    if (!m) return;
    std::lock_guard<std::mutex> lk(pass_mu());
    v->backend = m->tracker ? dirty::to_string(m->tracker->backend()) : "-";
    v->passes = m->passes - m->s_passes;
    v->pages = m->pages_total - m->s_pages;
    v->bytes = m->diff_bytes_total - m->s_bytes;  // the bytes written back (twin-diff), not the candidate pages' bytes
    v->pages_total = m->pages_total;
    v->bytes_total = m->diff_bytes_total;
    v->replay_paired = m->replay_paired.load(std::memory_order_relaxed);
    v->replay_refused = m->replay_refused.load(std::memory_order_relaxed);
    v->replay_oom = m->replay_oom.load(std::memory_order_relaxed);
    const uint64_t submits = stats().a_submits.load(std::memory_order_relaxed);
    v->submits = submits - m->s_submits;
    m->s_passes = m->passes;
    m->s_pages = m->pages_total;
    m->s_bytes = m->diff_bytes_total;
    m->s_submits = submits;
}

bool b_verify_redirect(VkBuffer wrapped, UnwrapCtx& c) {
    Wrapped* w = checked(wrapped);
    auto* be = w ? static_cast<BufExt*>(w->ext) : nullptr;
    if (!be || !be->md || !be->md->mem || !be->md->mem->verify_on || !be->md->b_usable() || !be->md->b_executes()) return false;
    if (verify_bda_unreplayed(*be->md)) return false;
    // Query results (timestamps above all) legitimately differ between A and B: such a write is dropped on B as without WDB_VERIFY.
    if (c.cmd_id == kCmd_vkCmdCopyQueryPoolResults) return false;
    bool ok = false;
    guard_void("b_verify_redirect", [&] {
        const BSanctioned bs;  // gated above (b_usable): in flight
        Twin* t = ensure_twin(*be->md, w, *be);
        if (!t) return;
        t->dirty.store(true, std::memory_order_release);
        be->md->mem->vf_redirects.fetch_add(1, std::memory_order_relaxed);
        c.redirect_from = w;
        c.redirect_real = handle_bits(t->buf);
        ok = true;
    });
    return ok;
}

// ---- GPU-write detector (WP11b) -------------------------------------------------------------------------------------------

namespace {

// What a GPU write through `obj` may cover: the allocation and a byte range in it: from the bind offset, A's requirement size of
// the buffer / image (a view: its whole buffer / image).
struct WriteTarget {
    MemExt* x = nullptr;
    const Wrapped* mem = nullptr;  // the VkDeviceMemory wrapper
    uint64_t off = 0, len = 0;
};
WriteTarget target_of(const Wrapped* obj) {
    WriteTarget t;
    if (!obj) return t;
    if (obj->magic_type == wrap_magic<VkBufferView>() || obj->magic_type == wrap_magic<VkImageView>()) obj = static_cast<const Wrapped*>(obj->ext);
    if (!obj) return t;
    if (obj->magic_type == wrap_magic<VkBuffer>()) {
        const auto* be = static_cast<const BufExt*>(obj->ext);
        if (!be || !be->mem || be->mem->magic_type != wrap_magic<VkDeviceMemory>()) return t;
        t.x = ext_of(be->mem);
        t.mem = be->mem;
        t.off = be->bind_off;
        t.len = be->req_size;
    } else if (obj->magic_type == wrap_magic<VkImage>()) {
        const auto* ie = static_cast<const ImageExt*>(obj->ext);
        if (!ie || !ie->mem || ie->mem->magic_type != wrap_magic<VkDeviceMemory>()) return t;
        t.x = ext_of(ie->mem);
        t.mem = ie->mem;
        t.off = ie->bind_off;
        t.len = ie->req_size;
    }
    return t;
}

const char* rung_name(const MemExt& x) { return x.readback ? "no_tracker" : to_string(x.rung); }

// Once-per-allocation log flags: a relaxed load first, so the common (already logged) case writes nothing.
bool first_time(std::atomic<bool>& f) { return !f.load(std::memory_order_relaxed) && !f.exchange(true, std::memory_order_relaxed); }

// The debug name for a log line: the buffer's, else the allocation's, else "-". Spaces and '=' become '_' (one token).
std::string name_of(const MemExt& x, const Wrapped* obj) {
    std::string n;
    {
        std::lock_guard<std::mutex> lk(g_name_mu);
        if (obj && obj->magic_type == wrap_magic<VkBuffer>() && obj->ext && static_cast<const BufExt*>(obj->ext)->name[0]) n = static_cast<const BufExt*>(obj->ext)->name;
        else n = x.name;
    }
    if (n.empty()) return "-";
    for (char& ch : n)
        if (ch == ' ' || ch == '=' || ch == '\t' || ch == '\n') ch = '_';
    return n;
}

void mark_gpu_pages(MemExt& x, uint64_t off, uint64_t len) {
    if (!x.gpu_pages.npages()) return;
    const dirty::PageSpan sp = dirty::pages_for_range(off, len == 0 ? ~0ull : len, x.size, dirty::page_size());
    x.gpu_pages.set_range(sp.first, sp.count);
}

// Ruling 60, U3 and review F3: can GPU writes into this shadowed upload allocation be merged into what the application maps (a
// shadow, a twin and an internal mapping of A)? False: the caller reports the old invariant-19 assertion. The first evidence
// (a recorded write, or a submit whose draws or dispatches may write it) is logged once per allocation.
bool mark_gpu_readback(MemExt& x, const Wrapped* obj, const char* cmd) {
    if (!x.shadowed || !x.shadow || !x.twin || !x.real[0] || !x.md || !x.md->mem || x.md->mem->test_no_gpu_readback) return false;
    if (x.gpu_readback.load() || x.gpu_readback.exchange(true)) return true;  // seq_cst: shadow_map's first-map merge reads it
    x.md->mem->gpu_readback_allocs.fetch_add(1, std::memory_order_relaxed);
    const std::string name = name_of(x, obj);
    WDB_LOG_WARN("MIRROR_SHADOW_GPU_READBACK alloc=%u type=%u size=%llu name=%s cmd=%s rung=%s reclassified=%d (the GPU may write this upload "
                 "allocation: A's bytes of the ranges a submit may write are merged into what the application maps once that submit is known "
                 "done, as vkInvalidateMappedMemoryRanges does)",
                 x.id, x.type_index, ull(x.size), name.c_str(), cmd ? cmd : "?", rung_name(x), x.reclassified ? 1 : 0);
    return true;
}

// Review F3: the command buffer's list of possible GPU writes into shadowed upload memory (made at first use, kept across resets).
std::atomic<bool> g_shw_seen{false};  // some recording listed something: until then a submit looks at no command buffer
gwr::CbList* shw_list(CbState* st) {
    auto* e = static_cast<CbEntry*>(st);
    if (!e->shw) e->shw = new (std::nothrow) gwr::CbList;  // first use of this entry; kept across resets (no heap once warm)
    if (e->shw && !g_shw_seen.load(std::memory_order_relaxed)) g_shw_seen.store(true, std::memory_order_relaxed);
    return e->shw;
}
// A buffer / image / view wrapper bound to shadowed upload memory whose GPU writes can be merged: its target.
bool shw_target(const Wrapped* obj, WriteTarget* t) {
    *t = target_of(obj);
    return t->x && t->x->shadowed && t->x->md && t->x->md->mem && !t->x->md->mem->test_no_gpu_readback;
}
// Review F3, D3D12's rule (docs/DESIGN.md invariant 20a): under vkd3d-proton a buffer created without TRANSFER_DST is an UPLOAD-heap
// buffer (vkd3d_create_buffer strips the bit for that heap type only): D3D12 allows it no unordered access and no copy destination,
// so the GPU never writes it.
bool d3d_upload_buffer(const MemExt& x, const Wrapped* buf) {
    if (!x.md || !x.md->mem || !x.md->mem->d3d_upload_rule || !buf || buf->magic_type != wrap_magic<VkBuffer>()) return false;
    const auto* be = static_cast<const BufExt*>(buf->ext);
    return be && be->usage_known && !(be->usage & VK_BUFFER_USAGE_2_TRANSFER_DST_BIT);
}

void note_gpu_write_one(CbState* st, const Wrapped* obj, uint32_t cmd_id, GpuWriteKind kind) {
    const WriteTarget t = target_of(obj);
    if (!t.x) return;
    MemExt& x = *t.x;
    x.gpu_writes.fetch_add(1, std::memory_order_relaxed);
    mark_gpu_pages(x, t.off, t.len);
    if (cmd_id == kCmd_vkCmdCopyQueryPoolResults) x.verify_volatile.store(true, std::memory_order_relaxed);  // timestamps differ between A and B
    const char* cmd = cmd_id < kMirrorCmdCount ? kMirrorCmdNames[cmd_id] : "?";
    const bool merged = x.shadowed && mark_gpu_readback(x, obj, cmd);  // ruling 60, U3
    // Review F3: an image, attachment or transform feedback destination writes the resource's bound range in this recording (a
    // buffer transfer lists its exact bytes through the readback hooks instead: shw_xfer).
    WriteTarget tw;
    if (merged && st && kind != GpuWriteKind::Xfer && shw_target(obj, &tw))
        if (gwr::CbList* l = shw_list(st)) l->add(tw.mem, tw.x->id, tw.off, tw.len ? tw.len : tw.x->size - std::min<uint64_t>(tw.off, tw.x->size));
    if (!first_time(x.gpu_write_logged)) return;
    const std::string name = name_of(x, obj);
    if (x.shadowed && !merged)  // invariant 19: the twin-diff write-back assumes only the CPU writes upload memory
        WDB_LOG_ERROR("MIRROR_ASSERT shadow_gpu_write alloc=%u type=%u size=%llu name=%s cmd=%s rung=%s reclassified=%d", x.id, x.type_index, ull(x.size),
                      name.c_str(), cmd, rung_name(x), x.reclassified ? 1 : 0);
    else
        WDB_LOG_WARN("MIRROR_UPLOAD_GPU_WRITE alloc=%u type=%u size=%llu name=%s cmd=%s rung=%s reclassified=%d", x.id, x.type_index, ull(x.size), name.c_str(), cmd,
                     rung_name(x), x.reclassified ? 1 : 0);
}

}  // namespace

void note_gpu_write(CbState* cbs, const Wrapped* obj, uint32_t cmd_id, GpuWriteKind kind) {
    guard_void("note_gpu_write", [&] {
        Stats& st = stats();
        st.shadow_gpu_writes.fetch_add(1, std::memory_order_relaxed);
        (kind == GpuWriteKind::Xfer ? st.shadow_gpu_writes_xfer : kind == GpuWriteKind::Image ? st.shadow_gpu_writes_image : st.shadow_gpu_writes_xfb)
            .fetch_add(1, std::memory_order_relaxed);
        if (cmd_id < kMirrorCmdCount) g_shadow_cmd[cmd_id].fetch_add(1, std::memory_order_relaxed);
        if (obj && obj->magic_type == wrap_magic<VkFramebuffer>()) {
            if (const auto* fe = static_cast<const FbExt*>(obj->ext))
                for (const Wrapped* v : fe->views)
                    if (v && (wflags(v) & kFlagUploadClass)) note_gpu_write_one(cbs, v, cmd_id, kind);
            return;
        }
        note_gpu_write_one(cbs, obj, cmd_id, kind);
    });
}

void note_upload_framebuffer(Wrapped* fb, const VkFramebufferCreateInfo* ci) {
    guard_void("note_upload_framebuffer", [&] {
        auto* fe = new (std::nothrow) FbExt;
        if (!fe) return;
        for (uint32_t i = 0; i < ci->attachmentCount; ++i)
            if (upload_flag(ci->pAttachments[i])) fe->views.push_back(as_wrapped(ci->pAttachments[i]));
        delete static_cast<FbExt*>(fb->ext);
        fb->ext = fe;
    });
}

namespace {

const char* desc_name(VkDescriptorType t) {
    return t == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER           ? "storage_buffer"
           : t == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC ? "storage_buffer_dynamic"
           : t == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER   ? "storage_texel_buffer"
                                                            : "storage_image";
}

// The allocation an entry names, if it still exists (the wrapper may have been freed and reused).
MemExt* entry_mem(const UploadEntry& e) {
    if (!e.mem || e.mem->magic_type != wrap_magic<VkDeviceMemory>()) return nullptr;
    MemExt* x = ext_of(e.mem);
    return x && x->id == e.alloc_id ? x : nullptr;
}

// The SetRecord of a descriptor set wrapper; made on demand when `create`.
SetRecord* record_of(const Wrapped* set, bool create) {
    if (!set || set->magic_type != wrap_magic<VkDescriptorSet>() || !set->ext) return nullptr;
    auto* se = static_cast<DescSetExt*>(set->ext);
    SetRecord* r = __atomic_load_n(&se->rec, __ATOMIC_ACQUIRE);
    if (r || !create) return r;
    auto* fresh = new (std::nothrow) SetRecord;
    if (!fresh) return nullptr;
    SetRecord* expected = nullptr;
    if (__atomic_compare_exchange_n(&se->rec, &expected, fresh, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return fresh;
    delete fresh;  // another thread made it first
    return expected;
}

// A storage descriptor that a shader may write (rw: writable, or unknown) names [off, off + len) of x: counted, the pages are
// marked for the verify comparison, and the first one per allocation is logged.
void note_possible_write(MemExt& x, const Wrapped* res, uint64_t off, uint64_t len, BindRw rw, VkDescriptorType type, uint32_t binding, const char* cmd) {
    stats().shadow_uav_binds.fetch_add(1, std::memory_order_relaxed);
    if (len) mark_gpu_pages(x, off, len);
    // Review F3: no reclassification here. A descriptor says only that a shader could reach the bytes; whether one writes them is
    // decided at draw / dispatch time against the bound pipeline (shw_work_slow), per submit (mem_gw_submit).
    if (!first_time(x.uav_logged)) return;
    const std::string name = name_of(x, res);
    WDB_LOG_WARN("MIRROR_SHADOW_UAV_BIND alloc=%u type=%u size=%llu name=%s desc=%s binding=%u rw=%s cmd=%s rung=%s reclassified=%d (a shader may write upload-class memory)",
                 x.id, x.type_index, ull(x.size), name.c_str(), desc_name(type), binding, to_string(rw), cmd ? cmd : "?", rung_name(x), x.reclassified ? 1 : 0);
}

// One upload-class storage descriptor written (or copied) to (binding, elem) of `set` (null: push descriptors).
void record_storage(const UnwrapCtx& c, const Wrapped* set, const DslInfo* dsl, uint32_t binding, uint32_t elem, VkDescriptorType type, MemExt& x,
                    const Wrapped* mem, const Wrapped* res, uint64_t off, uint64_t len, bool d3d_upload) {
    if (d3d_upload) {  // review F3, D3D12's rule: never GPU-written; not recorded, so neither a bind nor a copy nor a draw looks at it again
        if (x.md && x.md->mem) x.md->mem->gw_d3d_skips.fetch_add(1, std::memory_order_relaxed);
        if (set && (wflags(set) & kFlagUploadClass))
            if (SetRecord* r = record_of(set, false)) {
                std::lock_guard<std::mutex> lk(r->mu);
                r->erase(dsl, binding, elem, 1);  // the slot no longer holds what it held
            }
        return;
    }
    const BindRw rw = dsl ? dsl->lookup(binding) : BindRw::Unknown;
    Stats& st = stats();
    (rw == BindRw::ReadOnly ? st.shadow_storage_binds_ro : rw == BindRw::Writable ? st.shadow_storage_binds_rw : st.shadow_storage_binds_unknown)
        .fetch_add(1, std::memory_order_relaxed);
    if (first_time(x.storage_logged)) {
        const std::string name = name_of(x, res);
        WDB_LOG_WARN("MIRROR_SHADOW_STORAGE_BIND alloc=%u type=%u size=%llu name=%s desc=%s rw=%s", x.id, x.type_index, ull(x.size), name.c_str(), desc_name(type),
                     to_string(rw));
    }
    if (rw != BindRw::ReadOnly) note_possible_write(x, res, off, len, rw, type, binding, c.cmd);
    // Review F3: a push descriptor is bound when it is pushed; it counts as a write of that recording when the binding is not proven
    // read-only by the pipelines reflected so far (the set layout's union: the pipeline the draws will use is not known yet).
    if (!set && c.push_st && rw != BindRw::ReadOnly && x.shadowed && x.md && x.md->mem && !x.md->mem->test_no_gpu_readback)
        if (gwr::CbList* l = shw_list(c.push_st))
            l->add(mem, x.id, off, (len && type != VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC) ? len : x.size - std::min<uint64_t>(off, x.size));
    SetRecord* r = record_of(set, true);
    if (!r) return;
    UploadEntry e;
    e.binding = binding;
    e.elem = elem;
    e.type = type;
    e.rw = rw;
    e.noted = rw != BindRw::ReadOnly;
    e.mem = mem;
    e.alloc_id = x.id;
    e.off = off;
    e.len = len;
    e.dyn = type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
    {
        std::lock_guard<std::mutex> lk(r->mu);
        r->put(e);
    }
    wflags_or(const_cast<Wrapped*>(set), kFlagUploadClass);  // bound_sets_check / storage_slots_clear look at this set from now on
}

}  // namespace

void note_storage_bind(const UnwrapCtx& c, const Wrapped* set, const DslInfo* dsl, uint32_t binding, uint32_t elem, VkDescriptorType type, const Wrapped* res,
                       VkDeviceSize off, VkDeviceSize range) {
    guard_void("note_storage_bind", [&] {
        WriteTarget t = target_of(res);
        if (!t.x) return;
        if (res->magic_type == wrap_magic<VkBuffer>()) {  // the descriptor's own range inside the buffer
            const uint64_t blen = t.len > off ? t.len - off : 0;
            t.off += off;
            t.len = range == VK_WHOLE_SIZE ? blen : std::min<uint64_t>(range, blen);
        }
        const Wrapped* buf = res && res->magic_type == wrap_magic<VkBufferView>() ? static_cast<const Wrapped*>(res->ext) : res;
        record_storage(c, set, dsl, binding, elem, type, *t.x, t.mem, res, t.off, t.len, d3d_upload_buffer(*t.x, buf));
    });
}

void storage_slots_clear(const UnwrapCtx& c, const Wrapped* set, uint32_t binding, uint32_t elem, uint32_t n) {
    guard_void("storage_slots_clear", [&] {
        SetRecord* r = record_of(set, false);
        if (!r) return;
        const DslInfo* dsl = storage_layout_of(c, set);
        std::lock_guard<std::mutex> lk(r->mu);
        r->erase(dsl, binding, elem, n);
    });
}

void note_storage_copy(const UnwrapCtx& c, const VkCopyDescriptorSet& cp) {
    guard_void("note_storage_copy", [&] {
        const Wrapped* src = as_wrapped(cp.srcSet);
        const Wrapped* dst = as_wrapped(cp.dstSet);
        std::vector<std::pair<UploadEntry, uint32_t>> moved;  // source entries and their index in the copy
        if (SetRecord* sr = record_of(src, false)) {
            const DslInfo* sdsl = storage_layout_of(c, src);
            std::lock_guard<std::mutex> lk(sr->mu);
            sr->in_range(sdsl, cp.srcBinding, cp.srcArrayElement, cp.descriptorCount, [&](const UploadEntry& e, uint32_t i) { moved.push_back({e, i}); });
        }
        if (wflags(dst) & kFlagUploadClass) storage_slots_clear(c, dst, cp.dstBinding, cp.dstArrayElement, cp.descriptorCount);
        if (moved.empty()) return;
        const DslInfo* ddsl = storage_layout_of(c, dst);
        for (const auto& [e, i] : moved) {
            MemExt* x = entry_mem(e);
            if (!x) continue;
            uint32_t b, el;
            DslInfo::locate(ddsl, cp.dstBinding, cp.dstArrayElement, i, &b, &el);
            record_storage(c, dst, ddsl, b, el, e.type, *x, e.mem, nullptr, e.off, e.len, false);  // D3D12 upload entries were never recorded
        }
    });
}

void note_bound_set(const Wrapped* set, uint32_t cmd_id) {
    if (!set->ext || set->magic_type != wrap_magic<VkDescriptorSet>()) return;
    auto* se = static_cast<DescSetExt*>(set->ext);
    SetRecord* r = __atomic_load_n(&se->rec, __ATOMIC_ACQUIRE);
    if (!r) return;
    const uint32_t gen = storage_rw_gen().load(std::memory_order_relaxed);
    if (r->gen.load(std::memory_order_relaxed) == gen) return;  // no pipeline changed a binding since the last evaluation
    guard_void("note_bound_set", [&] {
        const DslInfo* dsl = se->layout;
        const char* cmd = cmd_id < kMirrorCmdCount ? kMirrorCmdNames[cmd_id] : "?";
        std::lock_guard<std::mutex> lk(r->mu);
        r->gen.store(gen, std::memory_order_relaxed);
        for (UploadEntry& e : r->entries) {
            const BindRw rw = dsl ? dsl->lookup(e.binding) : BindRw::Unknown;
            if (rw == e.rw) continue;
            stats().shadow_storage_rw_transitions.fetch_add(1, std::memory_order_relaxed);
            e.rw = rw;
            if (rw == BindRw::ReadOnly || e.noted) continue;
            if (MemExt* x = entry_mem(e)) {
                e.noted = true;
                note_possible_write(*x, nullptr, e.off, e.len, rw, e.type, e.binding, cmd);
            }
        }
    });
}

// ---- review F3: GPU writes into shadowed upload memory, on evidence (gpu_written_logic.h, docs/DESIGN.md invariant 20a) ----------

const void* shw_pipe_all() {
    static const PipeRw all = [] {
        PipeRw p;
        p.all = true;
        return p;
    }();
    return &all;
}

// A draw or dispatch at bind point i with a pipeline that may write (runtime.h afr_bufw_work, only after a bind changed something):
// the sets bound at the indices the pipeline writes through, and device-address stores, go to the recording's list. The bytes are
// resolved at submit (the descriptors then in the sets are the ones the GPU uses, update-after-bind included).
void shw_work_slow(CbState* st, uint32_t i) {
    guard_void("shw_work", [&] {
        st->shw_dirty[i] = 0;
        const auto* pr = static_cast<const PipeRw*>(st->shw_pipe[i]);
        if (!pr) return;
        uint32_t m = st->shw_setmask[i];
        if (!pr->all) {
            uint32_t w = pr->setmask;
            if (w & (1u << 31)) w |= ~0u << 31;  // set 31 stands for 31 and above
            m &= w;
        }
        const bool bda = pr->bdaw || pr->all;
        if (!m && !bda) return;
        gwr::CbList* l = shw_list(st);
        if (!l) return;
        if (bda) l->bda = true;
        for (; m; m &= m - 1) {
            const uint32_t sidx = static_cast<uint32_t>(__builtin_ctz(m));
            if (const Wrapped* set = st->shw_set[i][sidx]) l->use(set, sidx, pr);
        }
    });
}

// A transfer into a buffer bound to shadowed upload memory (afr_results.cpp rb_note, every transfer command with a buffer destination):
// its exact bytes, one hull per command (rows of one region belong to one resource); a footprint that cannot be computed: the buffer.
void shw_xfer(CbState* st, VkBuffer dst, const afr::Footprint& fp, bool fill, uint64_t fill_off, uint64_t fill_size) {
    const Wrapped* w = dst ? as_wrapped(dst) : nullptr;
    WriteTarget t;
    if (!w || !shw_target(w, &t) || !w->ext) return;
    const auto* be = static_cast<const BufExt*>(w->ext);
    gwr::CbList* l = shw_list(st);
    if (!l) return;
    afr::Footprint f = fill ? afr::fp_fill(fill_off, fill_size, be->req_size) : fp;
    if (!afr::fp_place(f, be->bind_off, be->req_size)) {
        l->add(t.mem, t.x->id, be->bind_off, be->req_size);
        return;
    }
    if (f.n == 0) return;
    const uint64_t lo = afr::sr_begin(f.r[0]), hi = afr::sr_end(f.r[f.n - 1]);
    l->add(t.mem, t.x->id, lo, hi - lo);
}

void shw_merge_secondary(CbState* st, const CbState* sec) {
    const auto* s = static_cast<const CbEntry*>(sec);
    if (!s->shw || s->shw->empty()) return;
    if (gwr::CbList* l = shw_list(st)) l->merge(*s->shw);
}

namespace {

// The live shadowed allocation a CbList range names (the wrapper may have been freed and reused: magic and id checked).
MemExt* shw_live(const void* wrapper, uint32_t id) {
    const auto* w = static_cast<const Wrapped*>(wrapper);
    if (!w || w->magic_type != wrap_magic<VkDeviceMemory>()) return nullptr;
    MemExt* x = ext_of(w);
    return x && x->id == id && x->shadowed && x->shadow && !x->gw_gone.load(std::memory_order_relaxed) ? x : nullptr;
}
void shw_put(std::vector<gwr::Range>& out, MemExt* x, uint64_t off, uint64_t len) {
    if (off >= x->size) return;
    if (len == 0 || len > x->size - off) len = x->size - off;
    out.push_back(gwr::Range{x, x->id, off, len});  // normalised once per submit (mem_gw_submit)
}

// What the submit's command buffers may write, resolved now: their ranges, and the descriptors of the sets their writing draws used.
// The uses are grouped by set, so a set's descriptors are walked once per submit however many pipelines wrote through it: for each
// set, the (set index, binding) keys its pipelines write (or every binding, for an unreflected stage).
void shw_resolve(const std::vector<const gwr::CbList*>& lists, std::vector<gwr::Range>& out) {
    struct SetUse {
        const Wrapped* set;
        bool all;
        std::vector<uint32_t> keys;  // PipeRw::key(sidx, binding)
    };
    std::vector<SetUse> sets;
    for (const gwr::CbList* l : lists) {
        for (const gwr::Range& r : l->r)
            if (MemExt* x = shw_live(r.alloc, r.id)) shw_put(out, x, r.off, r.len);
        for (const gwr::CbList::Use& u : l->uses) {
            const auto* w = static_cast<const Wrapped*>(u.set);
            SetUse* su = nullptr;
            for (SetUse& x : sets)
                if (x.set == w) su = &x;
            if (!su) {
                sets.push_back(SetUse{w, false, {}});
                su = &sets.back();
            }
            const auto* pr = static_cast<const PipeRw*>(u.pipe);
            if (pr->all) su->all = true;
            if (su->all) continue;
            for (uint32_t k : pr->keys)
                if ((k >> 16) == u.sidx || (u.sidx >= 31 && (k >> 16) >= 31)) su->keys.push_back(PipeRw::key(u.sidx, k & 0xffffu));
        }
    }
    for (SetUse& su : sets) {
        SetRecord* rec = record_of(su.set, false);
        if (!rec) continue;
        std::sort(su.keys.begin(), su.keys.end());
        su.keys.erase(std::unique(su.keys.begin(), su.keys.end()), su.keys.end());
        if (!su.all && su.keys.empty()) continue;
        std::lock_guard<std::mutex> lk(rec->mu);
        for (const UploadEntry& e : rec->entries) {
            if (!su.all) {
                bool hit = false;  // any set index the set was used at (the low 16 bits are the binding)
                for (auto it = su.keys.begin(); it != su.keys.end() && !hit; ++it) hit = (*it & 0xffffu) == (e.binding & 0xffffu);
                if (!hit) continue;
            }
            MemExt* x = entry_mem(e);
            if (!x || !x->shadowed || !x->shadow || x->gw_gone.load(std::memory_order_relaxed)) continue;
            shw_put(out, x, e.off, e.dyn ? 0 : e.len);
        }
    }
}

// The submit's semaphore operations, as tracker keys (the application's wrapped handles).
void shw_sem_ops(int kind, uint32_t n, const void* subs, std::vector<gwr::SemOp>* sig, std::vector<gwr::SemOp>* wait) {
    auto op = [](VkSemaphore h, uint64_t v) {
        const Wrapped* w = h ? as_wrapped(h) : nullptr;
        gwr::SemOp o;
        o.sem = handle_bits(h);
        o.timeline = w && (wflags(w) & kFlagTimeline) != 0;
        o.value = o.timeline ? v : 0;
        return o;
    };
    for (uint32_t i = 0; subs && i < n; ++i) {
        if (kind == 0) {
            const VkSubmitInfo& s = static_cast<const VkSubmitInfo*>(subs)[i];
            const auto* tl = reinterpret_cast<const VkTimelineSemaphoreSubmitInfo*>(find_chain_node(s.pNext, VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO));
            for (uint32_t k = 0; s.pSignalSemaphores && k < s.signalSemaphoreCount; ++k)
                sig->push_back(op(s.pSignalSemaphores[k], tl && tl->pSignalSemaphoreValues && k < tl->signalSemaphoreValueCount ? tl->pSignalSemaphoreValues[k] : 0));
            for (uint32_t k = 0; s.pWaitSemaphores && k < s.waitSemaphoreCount; ++k)
                wait->push_back(op(s.pWaitSemaphores[k], tl && tl->pWaitSemaphoreValues && k < tl->waitSemaphoreValueCount ? tl->pWaitSemaphoreValues[k] : 0));
        } else {
            const VkSubmitInfo2& s = static_cast<const VkSubmitInfo2*>(subs)[i];
            for (uint32_t k = 0; s.pSignalSemaphoreInfos && k < s.signalSemaphoreInfoCount; ++k)
                sig->push_back(op(s.pSignalSemaphoreInfos[k].semaphore, s.pSignalSemaphoreInfos[k].value));
            for (uint32_t k = 0; s.pWaitSemaphoreInfos && k < s.waitSemaphoreInfoCount; ++k)
                wait->push_back(op(s.pWaitSemaphoreInfos[k].semaphore, s.pWaitSemaphoreInfos[k].value));
        }
    }
}

// The ranges of every submit now known done are merged from A into the shadow (shadow_invalidate: three-way, compare-and-swap,
// under the region's wb_mu only). Taken under gwq_mu (the regions are marked busy there: shadow_teardown purges under the same lock
// and then waits), merged with no lock held but wb_mu.
template <class F>
void gw_complete(MDev* md, const char* why, F&& learn) {
    MemDev* m = md ? md->mem : nullptr;
    if (!m || m->gwq_pending.load(std::memory_order_acquire) == 0) return;  // nothing written: a completion point costs this load
    guard_void(why, [&] {
        std::vector<gwr::Range> done;
        {
            std::lock_guard<std::mutex> lk(m->gwq_mu);
            learn(m->gwq);
            if (m->gwq.take_done(&done) == 0) return;
            m->gwq_pending.store(static_cast<uint32_t>(m->gwq.pending()), std::memory_order_release);
            for (const gwr::Range& r : done) static_cast<MemExt*>(const_cast<void*>(r.alloc))->gr_merging.fetch_add(1, std::memory_order_acq_rel);
        }
        for (const gwr::Range& r : done) {
            auto* x = static_cast<MemExt*>(const_cast<void*>(r.alloc));
            if (!x->gw_mapped.load()) {  // never mapped: nobody reads the shadow; its first map merges the whole allocation (shadow_map)
                m->gw_unmapped_skips.fetch_add(1, std::memory_order_relaxed);
                x->gr_merging.fetch_sub(1, std::memory_order_acq_rel);
                continue;
            }
            shadow_invalidate(*md, *x, r.off, r.len);
            m->gpu_readback_merges.fetch_add(1, std::memory_order_relaxed);
            m->gpu_readback_bytes.fetch_add(r.len, std::memory_order_relaxed);
            x->gr_merging.fetch_sub(1, std::memory_order_acq_rel);
        }
    });
}

}  // namespace

uint64_t mem_gw_submit(MDev& md, VkQueue queue, int kind, uint32_t n, const void* subs, VkFence fence) {
    MemDev* m = md.mem;
    if (!m || m->test_no_gpu_readback || m->gw_a_lost.load(std::memory_order_acquire)) return 0;
    const bool pend = m->gwq_pending.load(std::memory_order_acquire) != 0;
    if (!pend && !g_shw_seen.load(std::memory_order_relaxed)) return 0;  // nothing was ever listed: no command buffer is looked at
    uint64_t token = 0;
    guard_void("mem_gw_submit", [&] {
        std::vector<gwr::Range> rs;
        std::vector<const gwr::CbList*> lists;
        bool bda = false;
        uint32_t hulls = 0;
        auto one = [&](VkCommandBuffer cb) {
            const auto* e = static_cast<const CbEntry*>(cb_state(cb));
            if (!e || !e->shw || e->shw->empty()) return;
            lists.push_back(e->shw);
            bda = bda || e->shw->bda;
            hulls += e->shw->hulls;
        };
        for (uint32_t i = 0; subs && i < n; ++i) {
            if (kind == 0) {
                const VkSubmitInfo& s = static_cast<const VkSubmitInfo*>(subs)[i];
                for (uint32_t j = 0; s.pCommandBuffers && j < s.commandBufferCount; ++j) one(s.pCommandBuffers[j]);
            } else {
                const VkSubmitInfo2& s = static_cast<const VkSubmitInfo2*>(subs)[i];
                for (uint32_t j = 0; s.pCommandBufferInfos && j < s.commandBufferInfoCount; ++j) one(s.pCommandBufferInfos[j].commandBuffer);
            }
        }
        // The ranges name allocation states (MemExt*) found without gwq_mu. One torn down meanwhile (another thread frees memory a
        // set's unused descriptor still names) must not enter gwq: shadow_teardown sets gw_gone and bumps gw_gen under gwq_mu, so
        // when gw_gen moved between the resolve and the lock, the resolve is made again (it then skips the gone allocation). After
        // a few rounds (frees on other threads all the while) it is made under gwq_mu itself (rec->mu is a leaf below it).
        uint64_t gen = m->gw_gen.load(std::memory_order_acquire);
        if (!lists.empty()) shw_resolve(lists, rs);
        gwr::normalise(rs);
        if (rs.empty() && !pend && !(bda && m->bda_reach_n.load(std::memory_order_acquire))) return;
        std::vector<gwr::SemOp> sig, wait;
        shw_sem_ops(kind, n, subs, &sig, &wait);
        std::vector<MemExt*> first;  // allocations that get their first evidence here (logged after the lock)
        {
            std::unique_lock<std::mutex> lk(m->gwq_mu);
            for (int round = 0; m->gw_gen.load(std::memory_order_acquire) != gen; ++round) {
                rs.clear();
                if (round >= 4) {  // under the lock: no teardown can run meanwhile
                    if (!lists.empty()) shw_resolve(lists, rs);
                    gwr::normalise(rs);
                    m->gw_resolve_locked.fetch_add(1, std::memory_order_relaxed);
                    break;
                }
                lk.unlock();
                gen = m->gw_gen.load(std::memory_order_acquire);
                if (!lists.empty()) shw_resolve(lists, rs);
                gwr::normalise(rs);
                lk.lock();
            }
            if (m->gw_a_lost.load(std::memory_order_acquire)) return;
            if (bda) {
                rs.insert(rs.end(), m->bda_reach.begin(), m->bda_reach.end());
                gwr::normalise(rs);
            }
            if (rs.empty() && !m->gwq.active()) return;
            uint64_t bytes = 0;
            for (const gwr::Range& r : rs) {
                bytes += r.len;
                auto* x = static_cast<MemExt*>(const_cast<void*>(r.alloc));
                if (!x->gpu_readback.load(std::memory_order_relaxed) && std::find(first.begin(), first.end(), x) == first.end()) first.push_back(x);
            }
            const bool listed = !rs.empty();
            const size_t nr = rs.size();
            const gwr::Tracker::Ref ref = m->gwq.submit(handle_bits(queue), handle_bits(fence), sig.data(), static_cast<uint32_t>(sig.size()), wait.data(),
                                                        static_cast<uint32_t>(wait.size()), std::move(rs));
            m->gwq_pending.store(static_cast<uint32_t>(m->gwq.pending()), std::memory_order_release);
            token = ref.s;  // recorded (with or without ranges): a failed submit unrecords its fence and semaphore operations too
            if (listed) {
                m->gw_submits.fetch_add(1, std::memory_order_relaxed);
                m->gw_ranges.fetch_add(nr, std::memory_order_relaxed);
                m->gw_listed_bytes.fetch_add(bytes, std::memory_order_relaxed);
                // the regions stay valid while listed: shadow_teardown purges them under gwq_mu before they go
                for (MemExt* x : first) x->gr_merging.fetch_add(1, std::memory_order_acq_rel);
            } else {
                first.clear();
            }
        }
        if (hulls) m->gw_hulls.fetch_add(hulls, std::memory_order_relaxed);
        for (MemExt* x : first) {
            (void)mark_gpu_readback(*x, nullptr, "submit");
            x->gr_merging.fetch_sub(1, std::memory_order_acq_rel);
        }
    });
    return token;
}

void mem_gw_submit_failed(MDev& md, VkQueue queue, uint64_t token) {
    MemDev* m = md.mem;
    if (!m || token == 0) return;
    std::lock_guard<std::mutex> lk(m->gwq_mu);
    if (m->gwq.cancel(gwr::Tracker::Ref{handle_bits(queue), token})) m->gw_cancels.fetch_add(1, std::memory_order_relaxed);
    m->gwq_pending.store(static_cast<uint32_t>(m->gwq.pending()), std::memory_order_release);
}

uint64_t mem_gw_bind_sparse(MDev& md, VkQueue queue, uint32_t n, const VkBindSparseInfo* infos, VkFence fence) {
    MemDev* m = md.mem;
    if (!m || !infos || m->gwq_pending.load(std::memory_order_acquire) == 0) return 0;  // nothing pending: nothing to carry on
    uint64_t token = 0;
    guard_void("mem_gw_bind_sparse", [&] {
        std::vector<gwr::SemOp> sig, wait;
        auto op = [](VkSemaphore h, uint64_t v) {
            const Wrapped* w = h ? as_wrapped(h) : nullptr;
            gwr::SemOp o;
            o.sem = handle_bits(h);
            o.timeline = w && (wflags(w) & kFlagTimeline) != 0;
            o.value = o.timeline ? v : 0;
            return o;
        };
        for (uint32_t i = 0; i < n; ++i) {
            const VkBindSparseInfo& s = infos[i];
            const auto* tl = reinterpret_cast<const VkTimelineSemaphoreSubmitInfo*>(find_chain_node(s.pNext, VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO));
            for (uint32_t k = 0; s.pSignalSemaphores && k < s.signalSemaphoreCount; ++k)
                sig.push_back(op(s.pSignalSemaphores[k], tl && tl->pSignalSemaphoreValues && k < tl->signalSemaphoreValueCount ? tl->pSignalSemaphoreValues[k] : 0));
            for (uint32_t k = 0; s.pWaitSemaphores && k < s.waitSemaphoreCount; ++k)
                wait.push_back(op(s.pWaitSemaphores[k], tl && tl->pWaitSemaphoreValues && k < tl->waitSemaphoreValueCount ? tl->pWaitSemaphoreValues[k] : 0));
        }
        std::lock_guard<std::mutex> lk(m->gwq_mu);
        if (m->gw_a_lost.load(std::memory_order_acquire)) return;
        const gwr::Tracker::Ref ref = m->gwq.bind(handle_bits(queue), handle_bits(fence), sig.data(), static_cast<uint32_t>(sig.size()), wait.data(),
                                                  static_cast<uint32_t>(wait.size()));
        token = ref.q;  // a bind's own queue, serial 1 (0: not recorded)
    });
    return token;
}

void mem_gw_bind_failed(MDev& md, uint64_t token) {
    MemDev* m = md.mem;
    if (!m || token == 0) return;
    std::lock_guard<std::mutex> lk(m->gwq_mu);
    m->gwq.cancel(gwr::Tracker::Ref{token, 1});
    m->gwq_pending.store(static_cast<uint32_t>(m->gwq.pending()), std::memory_order_release);
}

void mem_gw_binary_elsewhere(MDev* md, const VkSemaphore* sems, uint32_t n) {
    MemDev* m = md ? md->mem : nullptr;
    if (!m || !sems || m->gwq_pending.load(std::memory_order_acquire) == 0) return;  // nothing pending: no signal is remembered
    std::lock_guard<std::mutex> lk(m->gwq_mu);
    for (uint32_t i = 0; i < n; ++i) {
        const Wrapped* w = sems[i] ? checked(sems[i]) : nullptr;
        if (w && !(wflags(w) & kFlagTimeline)) m->gwq.binary_elsewhere(handle_bits(sems[i]));
    }
}

void mem_note_present(MDev* md) {
    if (md && md->mem) md->mem->gw_presents.fetch_add(1, std::memory_order_relaxed);
}

void mem_gw_a_lost(MDev* md) {
    MemDev* m = md ? md->mem : nullptr;
    if (!m || m->gw_a_lost.exchange(true, std::memory_order_acq_rel)) return;
    std::lock_guard<std::mutex> lk(m->gwq_mu);
    m->gwq.clear();
    m->gwq_pending.store(0, std::memory_order_release);
}

void mem_gw_fences_done(MDev* md, const VkFence* fences, uint32_t n, bool all) {
    if (!md || !md->mem || md->mem->gwq_pending.load(std::memory_order_acquire) == 0 || !fences) return;
    // wait-any: only the fences A reports signalled (asked before the lock: no Vulkan call under gwq_mu)
    std::vector<VkFence> sig;
    for (uint32_t i = 0; i < n; ++i) {
        if (!all && n > 1) {
            const Wrapped* w = checked(fences[i]);
            if (!w || md->tab[0]->GetFenceStatus(md->dev[0], handle_from<VkFence>(w->real[0])) != VK_SUCCESS) continue;
        }
        sig.push_back(fences[i]);
    }
    gw_complete(md, "mem_gw_fences", [&](gwr::Tracker& t) {
        for (VkFence f : sig) t.fence_done(handle_bits(f));
    });
}

void mem_gw_timeline(MDev* md, const VkSemaphore* sems, const uint64_t* values, uint32_t n) {
    if (!md || !md->mem || md->mem->gwq_pending.load(std::memory_order_acquire) == 0 || !sems || !values) return;
    gw_complete(md, "mem_gw_timeline", [&](gwr::Tracker& t) {
        for (uint32_t i = 0; i < n; ++i) t.timeline_reached(handle_bits(sems[i]), values[i]);
    });
}

void mem_gw_queue_idle(MDev* md, VkQueue queue) {
    gw_complete(md, "mem_gw_queue_idle", [&](gwr::Tracker& t) { t.queue_idle(handle_bits(queue)); });
}

void mem_gw_device_idle(MDev* md) {
    gw_complete(md, "mem_gw_device_idle", [&](gwr::Tracker& t) { t.device_idle(); });
}

std::atomic<uint8_t>* mem_bufreg_mark(const Wrapped* buf) {
    if (!buf || buf->magic_type != wrap_magic<VkBuffer>() || !buf->ext) return nullptr;
    return &static_cast<BufExt*>(buf->ext)->bufreg_how;
}

void mem_note_name(MDev& md, VkObjectType type, uint64_t handle, const char* name) {
    if (!handle || (type != VK_OBJECT_TYPE_DEVICE_MEMORY && type != VK_OBJECT_TYPE_BUFFER)) return;
    Wrapped* w = reinterpret_cast<Wrapped*>(static_cast<uintptr_t>(handle));
    char* dst = nullptr;
    if (type == VK_OBJECT_TYPE_DEVICE_MEMORY && w->magic_type == wrap_magic<VkDeviceMemory>() && w->ext) {
        dst = static_cast<MemExt*>(w->ext)->name;
    } else if (type == VK_OBJECT_TYPE_BUFFER && w->magic_type == wrap_magic<VkBuffer>()) {
        // Named before it is bound: the BufExt is made here (note_bind fills in the memory). Unnamed buffers never get one.
        if (!w->ext) {
            auto* be = new (std::nothrow) BufExt;
            if (!be) return;
            be->md = &md;
            w->ext = be;
        }
        dst = static_cast<BufExt*>(w->ext)->name;
    }
    if (!dst) return;
    std::lock_guard<std::mutex> lk(g_name_mu);
    std::snprintf(dst, 64, "%s", name ? name : "");
}

void wrapped_memory_free(Wrapped* w) {
    if (!w || !w->ext) return;
    if ((w->magic_type & 0xffffu) == static_cast<uint32_t>(WrapType::VkBuffer)) {
        auto* be = static_cast<BufExt*>(w->ext);
        if (be->md) release_twin(*be->md, *be);
        delete be;
        return;
    }
    if ((w->magic_type & 0xffffu) == static_cast<uint32_t>(WrapType::VkFramebuffer)) {
        delete static_cast<FbExt*>(w->ext);
        return;
    }
    if ((w->magic_type & 0xffffu) == static_cast<uint32_t>(WrapType::VkImage)) {
        auto* ie = static_cast<ImageExt*>(w->ext);
        if (ie->priv_b && ie->md) {  // invariant 22: B may still be running work on the image
            MDev& md = *ie->md;
            const VkDeviceMemory pm = handle_from<VkDeviceMemory>(ie->priv_b);
            hetero::b_alloc_free(*ie->md, pm);
            if (!b_defer(md, deferred_destroy(md.tab[1]->FreeMemory, pm, nullptr))) md.tab[1]->FreeMemory(md.dev[1], pm, nullptr);
        }
        delete ie;
        return;
    }
    auto* x = static_cast<MemExt*>(w->ext);
    shadow_teardown(x->md, *x);
    if (x->host_ptr) munmap(x->host_ptr, x->host_len);  // the real allocations were freed by vkFreeMemory
    delete x;
}

// ---- allocation ---------------------------------------------------------------------------------------------------

namespace {

struct SharedOut {
    uint8_t* host_ptr = nullptr;
    size_t host_len = 0;
    const char* why = nullptr;  // set when the shared rung gave up (the caller falls back to the shadow rung)
    bool relaxed = false;       // hostptr: a device imported into a type that differs from the requested one by HOST_CACHED (ruling 48 b)
};

// Chaos exec (3.7 item 4): B's import type under a pair (hetero::pick_import_type_b on B's table).
bool pick_import_type_hetero(const VkPhysicalDeviceMemoryProperties& mp, uint32_t bits, uint32_t idx, VkMemoryPropertyFlags want_flags, uint32_t* out) {
    VkMemoryPropertyFlags f[VK_MAX_MEMORY_TYPES];
    const uint32_t n = std::min<uint32_t>(mp.memoryTypeCount, VK_MAX_MEMORY_TYPES);
    for (uint32_t i = 0; i < n; ++i) f[i] = mp.memoryTypes[i].propertyFlags;
    const uint32_t t = hetero::pick_import_type_b(f, n, bits, idx, want_flags);
    if (t == hetero::kNone) return false;
    *out = t;
    return true;
}

// hostptr rung: the type of `mp` that can hold an import with the property flags `want_flags`, or flags that differ only by
// HOST_CACHED when no exact type exists (ruling 48 b: RADV imports host pointers only into its HV|HC|HCACHED type); `idx` first
// when it fits. (The dmabuf rung uses xfer::pick_import_type, the AFR transport's rule.)
bool pick_hostptr_import_type(const VkPhysicalDeviceMemoryProperties& mp, uint32_t bits, uint32_t idx, VkMemoryPropertyFlags want_flags, uint32_t* out) {
    const uint32_t t = pick_host_import_type(mp, bits, idx, want_flags, HostImportRelax::CachedOnly);
    if (t == kNoImportType) return false;
    *out = t;
    return true;
}

// dmabuf rung: exported from A (VkExportMemoryAllocateInfo), imported on B through the fd.
VkResult alloc_dmabuf(MDev& md, const VkMemoryAllocateInfo* a0, const VkMemoryAllocateInfo* a1, const VkAllocationCallbacks* alloc, VkDeviceMemory* out,
                      Wrapped** w, SharedOut* so) {
    MemDev& m = *md.mem;
    if (find_chain_node(a0->pNext, VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO) || find_chain_node(a0->pNext, VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR)) {
        so->why = "app_external_memory";
        return VK_SUCCESS;
    }
    int fd = -1;
    enum class Stage { Ok, A, Export, B } stage = Stage::Ok;
    const VkMemoryPropertyFlags want = type_flags(m.mem_a, a0->memoryTypeIndex);
    VkResult r = create_wrapped<VkDeviceMemory>(
        md, kMaskBoth, out,
        [&](uint32_t d, VkDeviceMemory* h) -> VkResult {
            if (d == 0) {
                VkExportMemoryAllocateInfo exp{VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, a0->pNext, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
                VkMemoryAllocateInfo ai = *a0;
                ai.pNext = &exp;
                VkResult ra = md.tab[0]->AllocateMemory(md.dev[0], &ai, alloc, h);
                if (ra < 0) {
                    stage = Stage::A;
                    return ra;
                }
                VkMemoryGetFdInfoKHR gi{VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR, nullptr, *h, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
                VkResult rf = md.tab[0]->GetMemoryFdKHR(md.dev[0], &gi, &fd);
                if (rf < 0 || fd < 0) {
                    md.tab[0]->FreeMemory(md.dev[0], *h, alloc);
                    *h = VK_NULL_HANDLE;
                    stage = Stage::Export;
                    return rf < 0 ? rf : VK_ERROR_INVALID_EXTERNAL_HANDLE;
                }
                return ra;
            }
            VkMemoryFdPropertiesKHR props{VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR, nullptr, 0};
            VkResult rp = dtab(&md, 1)->GetMemoryFdPropertiesKHR(md.dev[1], VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, fd, &props);
            // One rule with the AFR transport (xfer_logic.h): never a type without HOST_VISIBLE for this host-visible export,
            // so NVIDIA's type 0 is never tried (a failed type-0 import can poison the process's later allocations).
            // chaos exec (IV3): a1 carries the mapped B type; B's own flags of it are what the import must match (B's rule).
            uint32_t idx = UINT32_MAX;
            if (rp >= 0) {
                if (md.hetero) {
                    uint32_t t = 0;
                    if (pick_import_type_hetero(m.mem_b, props.memoryTypeBits, a1->memoryTypeIndex, type_flags(m.mem_b, a1->memoryTypeIndex), &t)) idx = t;
                } else {
                    idx = xfer::pick_import_type(m.mem_b, props.memoryTypeBits, want, a1->memoryTypeIndex);
                }
            }
            if (idx == UINT32_MAX ||
                !hetero::b_alloc_admit(md, a1->allocationSize, "vkAllocateMemory")) {  // chaos exec: B's budget (3.8.3), the import's size
                close(fd);
                fd = -1;
                stage = Stage::B;
                return rp < 0 ? rp : VK_ERROR_INVALID_EXTERNAL_HANDLE;
            }
            VkImportMemoryFdInfoKHR imp{VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR, a1->pNext, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, fd};
            VkMemoryAllocateInfo ai = *a1;
            ai.memoryTypeIndex = idx;
            ai.pNext = &imp;
            VkResult rb = dtab(&md, 1)->AllocateMemory(md.dev[1], &ai, alloc, h);
            if (rb < 0) {
                close(fd);  // a failed import leaves the fd with us
                stage = Stage::B;
            } else {
                hetero::b_alloc_done(md, *h, a1->allocationSize);
            }
            fd = -1;  // consumed by the import on success
            return rb;
        },
        [&](uint32_t d, VkDeviceMemory h) {
            if (d == 1) hetero::b_alloc_free(md, h);
            dtab(&md, d)->FreeMemory(md.dev[d], h, alloc);
        },
        w, "vkAllocateMemory", false);  // chaos exec: a failed import falls back to the shadow rung (3.7), it does not degrade B
    if (r >= 0) return r;
    if (stage == Stage::Export || stage == Stage::B) {
        so->why = stage == Stage::Export ? "dmabuf_export_failed" : "dmabuf_import_failed";
        return VK_SUCCESS;
    }
    return r;
}

// hostptr rung: one anonymous mapping imported on both devices.
VkResult alloc_hostptr(MDev& md, const VkMemoryAllocateInfo* a0, const VkMemoryAllocateInfo* a1, const VkAllocationCallbacks* alloc, VkDeviceMemory* out,
                       Wrapped** w, SharedOut* so) {
    MemDev& m = *md.mem;
    if (find_chain_node(a0->pNext, VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT) || find_chain_node(a0->pNext, VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO)) {
        so->why = "app_external_memory";
        return VK_SUCCESS;
    }
    const size_t ps = dirty::page_size();
    const size_t len = (static_cast<size_t>(a0->allocationSize) + ps - 1) / ps * ps;
    void* p = mmap(nullptr, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) {
        so->why = "hostptr_mmap_failed";
        return VK_SUCCESS;
    }
#ifdef MADV_NOHUGEPAGE  // Linux only
    madvise(p, len, MADV_NOHUGEPAGE);
#endif
    bool failed = false;
    const VkMemoryPropertyFlags want = type_flags(m.mem_a, a0->memoryTypeIndex);
    VkResult r = create_wrapped<VkDeviceMemory>(
        md, kMaskBoth, out,
        [&](uint32_t d, VkDeviceMemory* h) -> VkResult {
            const VkMemoryAllocateInfo* ai0 = d ? a1 : a0;
            VkMemoryHostPointerPropertiesEXT props{VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT, nullptr, 0};
            VkResult rp = dtab(&md, d)->GetMemoryHostPointerPropertiesEXT(md.dev[d], VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, p, &props);
            uint32_t idx = 0;
            // chaos exec (IV4): a1 carries the mapped B type; B's own flags of it are what the import must match
            const VkMemoryPropertyFlags want_d = (d == 1 && md.hetero) ? type_flags(m.mem_b, a1->memoryTypeIndex) : want;
            const bool picked = (d == 1 && md.hetero) ? pick_import_type_hetero(m.mem_b, props.memoryTypeBits, ai0->memoryTypeIndex, want_d, &idx)
                                                      : pick_hostptr_import_type(d ? m.mem_b : m.mem_a, props.memoryTypeBits, ai0->memoryTypeIndex, want_d, &idx);
            if (rp < 0 || !picked) {
                failed = true;  // on A nothing was allocated yet; on B A's import is undone: either way the fall back is free
                return rp < 0 ? rp : VK_ERROR_INVALID_EXTERNAL_HANDLE;
            }
            if (type_flags(d ? m.mem_b : m.mem_a, idx) != want_d) so->relaxed = true;
            if (d == 1 && !hetero::b_alloc_admit(md, len, "vkAllocateMemory")) {  // chaos exec: B's budget (3.8.3), the import's size
                failed = true;
                return VK_ERROR_OUT_OF_DEVICE_MEMORY;
            }
            VkImportMemoryHostPointerInfoEXT imp{VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT, ai0->pNext, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, p};
            VkMemoryAllocateInfo ai = *ai0;
            ai.allocationSize = len;
            ai.memoryTypeIndex = idx;
            ai.pNext = &imp;
            VkResult ra = dtab(&md, d)->AllocateMemory(md.dev[d], &ai, alloc, h);
            if (ra < 0) failed = true;
            else if (d == 1) hetero::b_alloc_done(md, *h, len);
            return ra;
        },
        [&](uint32_t d, VkDeviceMemory h) {
            if (d == 1) hetero::b_alloc_free(md, h);
            dtab(&md, d)->FreeMemory(md.dev[d], h, alloc);
        },
        w, "vkAllocateMemory", false);  // chaos exec: a failed import falls back to the shadow rung (3.7), it does not degrade B
    if (r >= 0) {
        so->host_ptr = static_cast<uint8_t*>(p);
        so->host_len = len;
        return r;
    }
    munmap(p, len);
    if (failed) {
        so->why = "hostptr_import_failed";
        return VK_SUCCESS;
    }
    return r;
}

// Ruling 42 (cross-driver replay): A's DEVICE address of offset 0 of `m` (a temporary buffer bound there), the value B is given in
// place of A's opaque one. 0 when no such buffer can be made (the allocation then goes unpaired: B record-only).
uint64_t a_block_address(MDev& md, VkDeviceMemory m, VkDeviceSize size, uint32_t type) {
    auto addr_fn = md.tab[0]->GetBufferDeviceAddress ? md.tab[0]->GetBufferDeviceAddress : md.tab[0]->GetBufferDeviceAddressKHR;
    if (!addr_fn) return 0;
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = std::min<VkDeviceSize>(size, 65536);
    bi.usage = VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkBuffer b = VK_NULL_HANDLE;
    if (md.tab[0]->CreateBuffer(md.dev[0], &bi, nullptr, &b) != VK_SUCCESS) return 0;
    VkMemoryRequirements rq{};
    md.tab[0]->GetBufferMemoryRequirements(md.dev[0], b, &rq);
    uint64_t addr = 0;
    if ((rq.memoryTypeBits & (1u << type)) && rq.size <= size && md.tab[0]->BindBufferMemory(md.dev[0], b, m, 0) == VK_SUCCESS) {
        VkBufferDeviceAddressInfo ai{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, nullptr, b};
        addr = addr_fn(md.dev[0], &ai);
    }
    md.tab[0]->DestroyBuffer(md.dev[0], b, nullptr);
    return addr;
}

// The paired allocation (A then B, BDA capture/replay under the process-wide mutex). See the BDA section above.
VkResult alloc_paired(MDev& md, const VkMemoryAllocateInfo* ai, const VkMemoryAllocateInfo* a[2], UnwrapCtx c[2], const VkAllocationCallbacks* alloc, VkDeviceMemory* out,
                      Wrapped** w) {
    const bool replay = replay_applies(md, *ai);
    uint64_t addr = 0;
    std::unique_lock<wdb::UMutex> lk(replay_mutex(), std::defer_lock);
    if (replay) {
        lk.lock();
        VkMemoryAllocateInfo* ea = const_cast<VkMemoryAllocateInfo*>(a[0]);
        const void* h = replay_chain(a[0]->pNext, 0, c[0]);
        if (!h) {
            lk.unlock();
            return c[0].ok() ? VK_ERROR_FEATURE_NOT_PRESENT : c[0].err;  // a node the layer cannot copy
        }
        ea->pNext = h;
    }
    // Ruling 32 b, c: an application capture address (or the capture-replay flag) reaches B only where the pair has separate
    // address spaces; otherwise B gets a stripped copy (B is not address-paired: record_only under app BDA, decide_b_exec),
    // or, when no copy can be made, nothing.
    const VkMemoryAllocateInfo* b_ai = nullptr;
    VkMemoryAllocateInfo stripped{};
    uint8_t mask = c[0].in_mask;
    if (!replay) {
        bool ok = false;
        const bool cap = has_app_capture(a[1]->pNext, false);
        const void* sh = cap ? strip_capture_chain(a[1]->pNext, c[1], &ok) : nullptr;
        switch (b_capture_action(cap, strip_app_capture_for_b(md.b_capture_off, md.report.caps.vm_isolated), ok)) {
            case BCaptureAction::Forward:
                break;
            case BCaptureAction::Strip:
                stripped = *a[1];
                stripped.pNext = sh;
                b_ai = &stripped;
                break;
            case BCaptureAction::SkipB:
                if (!c[1].ok()) return c[1].err;
                if (mask & kMaskB) b_capture_unpaired(md, "an allocation");
                mask = static_cast<uint8_t>(mask & kMaskA);
                break;
        }
    }
    return create_wrapped<VkDeviceMemory>(
        md, mask, out,
        [&](uint32_t d, VkDeviceMemory* h) -> VkResult {
            if (d == 0) {
                VkResult ra = md.tab[0]->AllocateMemory(md.dev[0], a[0], alloc, h);
                if (ra == VK_SUCCESS && replay && md.xreplay) {
                    addr = a_block_address(md, *h, a[0]->allocationSize, a[0]->memoryTypeIndex);  // ruling 42: A's device address
                } else if (ra == VK_SUCCESS && replay) {
                    VkDeviceMemoryOpaqueCaptureAddressInfo qi{VK_STRUCTURE_TYPE_DEVICE_MEMORY_OPAQUE_CAPTURE_ADDRESS_INFO, nullptr, *h};
                    auto fn = md.tab[0]->GetDeviceMemoryOpaqueCaptureAddress ? md.tab[0]->GetDeviceMemoryOpaqueCaptureAddress
                                                                             : md.tab[0]->GetDeviceMemoryOpaqueCaptureAddressKHR;
                    addr = fn ? fn(md.dev[0], &qi) : 0;
                }
                return ra;
            }
            const VkMemoryAllocateInfo* bi = b_ai ? b_ai : a[1];
            if (replay && !addr && md.xreplay && md.bexec.load(std::memory_order_relaxed) != static_cast<uint8_t>(BExec::RecordOnly)) {
                // ruling 42: no device address of A's block to give B: this allocation cannot be paired, B record-only from here on
                WDB_LOG_ERROR("MIRROR_ASSERT BDA replay refused on B (no device address of A's block, cross-driver); allocation is not address-paired, device B is BDA-unsafe (b_exec=record_only)");
                md.bexec.store(static_cast<uint8_t>(BExec::RecordOnly), std::memory_order_relaxed);
            }
            const void* b_head = a[1]->pNext;  // B's chain before the address is added (the retry must not carry it)
            if (replay && addr) {
                if (const void* hb = replay_chain(a[1]->pNext, addr, c[1])) {
                    VkMemoryAllocateInfo* eb = const_cast<VkMemoryAllocateInfo*>(a[1]);
                    eb->pNext = hb;
                }
            }
            if (!hetero::b_alloc_admit(md, bi->allocationSize, "vkAllocateMemory")) return VK_ERROR_OUT_OF_DEVICE_MEMORY;  // chaos exec (3.8.3)
            VkResult rb = dtab(&md, 1)->AllocateMemory(md.dev[1], bi, alloc, h);
            const VkResult with_addr = rb;
            bool retried = false;
            ReplayVerdict verdict = ReplayVerdict::Paired;
            if (replay && addr && replay_refused(rb, md.report.nvidia_b)) {
                retried = true;
                // INVALID_OPAQUE_CAPTURE_ADDRESS, or OUT_OF_DEVICE_MEMORY on NVIDIA (its answer for a taken range, ruling 32).
                // Retried without the address (the capture-replay flag stays): success means the address was the problem,
                // failure means B is out of memory (ruling 32 e: reported as memory, B's b_exec unchanged).
                const VkResult first = rb;
                VkMemoryAllocateInfo plain = *a[1];
                plain.pNext = replay_chain(b_head, 0, c[1]);
                rb = plain.pNext ? dtab(&md, 1)->AllocateMemory(md.dev[1], &plain, alloc, h) : VK_ERROR_OUT_OF_HOST_MEMORY;
                verdict = judge_replay(first, rb, md.report.nvidia_b);
                switch (verdict) {
                    case ReplayVerdict::AddressRefused:
                        // B could not take A's address: no pairing for this allocation (BDA values differ between the
                        // devices), so B cannot execute work that dereferences device addresses: record_only from here on.
                        WDB_LOG_ERROR("MIRROR_ASSERT BDA replay refused on B (address 0x%llx); allocation is not address-paired, device B is BDA-unsafe (b_exec=record_only) vk=%d",
                                      static_cast<unsigned long long>(addr), static_cast<int>(first));
                        md.bexec.store(static_cast<uint8_t>(BExec::RecordOnly), std::memory_order_relaxed);
                        break;
                    case ReplayVerdict::OutOfMemory:
                        WDB_LOG_WARN("MIRROR_MEM B out of memory for a replayed allocation (with address vk=%d, without vk=%d): not a replay refusal",
                                     static_cast<int>(first), static_cast<int>(rb));
                        break;
                    case ReplayVerdict::Paired:
                    case ReplayVerdict::Failed:
                        break;
                }
            }
            if (rb >= 0) hetero::b_alloc_done(md, *h, bi->allocationSize);
            if (md.mem) {
                switch (tally_replay(replay, addr, with_addr, retried, verdict)) {
                    case ReplayTally::Paired: md.mem->replay_paired.fetch_add(1, std::memory_order_relaxed); break;
                    case ReplayTally::Refused: md.mem->replay_refused.fetch_add(1, std::memory_order_relaxed); break;
                    case ReplayTally::OutOfMemory: md.mem->replay_oom.fetch_add(1, std::memory_order_relaxed); break;
                    case ReplayTally::None: break;
                }
            }
            return rb;
        },
        [&](uint32_t d, VkDeviceMemory h) { dtab(&md, d)->FreeMemory(md.dev[d], h, alloc); }, w, "vkAllocateMemory");
}

// Stage 2b P4 (spec 6.1): maps a readback / refused allocation whole on A and on B for its life. Either map failing leaves it
// unpaired (results stay on A: its readback writes run on both devices, both_rb_unpaired).
void rb_pair(MDev& md, MemExt& x) {
    if (!md.b_usable()) return;
    void* pa = nullptr;
    void* pb = nullptr;
    VkResult r = md.tab[0]->MapMemory(md.dev[0], handle_from<VkDeviceMemory>(x.mem[0]), 0, VK_WHOLE_SIZE, 0, &pa);
    char side = 'a';
    if (r == VK_SUCCESS && pa) {
        const BSanctioned bs;  // gated: in flight
        r = dtab(&md, 1)->MapMemory(md.dev[1], handle_from<VkDeviceMemory>(x.mem[1]), 0, VK_WHOLE_SIZE, 0, &pb);
        side = 'b';
        if (r != VK_SUCCESS || !pb) md.tab[0]->UnmapMemory(md.dev[0], handle_from<VkDeviceMemory>(x.mem[0]));
    }
    afr::ResStats& st = afr::res_stats();
    if (r == VK_SUCCESS && pa && pb) {
        x.rb_map[0] = static_cast<uint8_t*>(pa);
        x.rb_map[1] = static_cast<uint8_t*>(pb);
        x.rb_paired = true;
        st.add(afr::RS::pairs);
        return;
    }
    const bool first = st.get(afr::RS::pair_fail) == 0;
    st.add(afr::RS::pair_fail);
    if (first)
        WDB_LOG_WARN("AFR_RB_PAIR_FAIL alloc=%u type=%u size=%llu side=%c vk=%d", x.id, x.type_index, static_cast<unsigned long long>(x.size), side, static_cast<int>(r));
    else
        WDB_LOG_DEBUG("AFR_RB_PAIR_FAIL alloc=%u type=%u size=%llu side=%c vk=%d", x.id, x.type_index, static_cast<unsigned long long>(x.size), side, static_cast<int>(r));
}

}  // namespace

bool mem_rb_target(const Wrapped* buf, RbTarget* out) {
    *out = RbTarget{};
    if (!buf || buf->magic_type != wrap_magic<VkBuffer>()) return false;
    const auto* be = static_cast<const BufExt*>(buf->ext);
    if (!be || !be->mem || be->mem->magic_type != wrap_magic<VkDeviceMemory>()) return false;
    const MemExt* x = ext_of(be->mem);
    if (!x) return false;
    out->alloc = x;
    out->bind_off = be->bind_off;
    out->req_size = be->req_size;
    out->state = x->shadowed ? RbTarget::Shadow : x->rb_paired ? RbTarget::Paired : RbTarget::Unpaired;
    return true;
}

int64_t mem_rb_copy(MDev& md, const void* alloc, const afr::Span* spans, size_t n) {
    if (!md.b_usable()) return -1;
    auto* x = static_cast<MemExt*>(const_cast<void*>(alloc));
    if (!x || !x->rb_paired) return 0;
    const VkDeviceSize atom = md.mem ? md.mem->atom : 1;
    int64_t bytes = 0;
    ArenaScope arena;
    VkMappedMemoryRange* rg = thread_arena().alloc_array<VkMappedMemoryRange>(n ? n : 1);
    if (!rg) return 0;
    uint32_t nr = 0;
    for (size_t i = 0; i < n; ++i) {
        if (spans[i].off >= x->size || spans[i].len == 0) continue;
        const AtomRange a = atom_align(spans[i].off, std::min<uint64_t>(spans[i].len, x->size - spans[i].off), atom, x->size);
        rg[nr++] = VkMappedMemoryRange{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr, VK_NULL_HANDLE, a.off, a.size};
    }
    if (!x->coherent[1] && nr) {
        for (uint32_t i = 0; i < nr; ++i) rg[i].memory = handle_from<VkDeviceMemory>(x->mem[1]);
        const BSanctioned bs;  // gated: in flight
        if (dtab(&md, 1)->InvalidateMappedMemoryRanges(md.dev[1], nr, rg) != VK_SUCCESS) return -1;
    }
    for (size_t i = 0; i < n; ++i) {
        if (spans[i].off >= x->size) continue;
        const uint64_t len = std::min<uint64_t>(spans[i].len, x->size - spans[i].off);
        std::memcpy(x->rb_map[0] + spans[i].off, x->rb_map[1] + spans[i].off, len);
        bytes += static_cast<int64_t>(len);
    }
    if (!x->coherent[0] && nr) {
        for (uint32_t i = 0; i < nr; ++i) rg[i].memory = handle_from<VkDeviceMemory>(x->mem[0]);
        md.tab[0]->FlushMappedMemoryRanges(md.dev[0], nr, rg);
    }
    return bytes;
}

// ---- Stage 2b P10 (DECISIONS addendum 2, ruling 27): CPU-written cached memory reaches B ----------------------------------------
// A transfer whose source buffer is bound to a paired readback-class allocation lists the source bytes in its command buffer
// (cached_src_logic.h); every submit copies them from A's mapping (what the application wrote) to B's before B's half goes out.
namespace {

std::atomic<bool> g_csrc_lost_logged{false};

// The paired allocation behind a kFlagHostRead source buffer when its device copies cached sources, or null.
const MemExt* csrc_target(VkBuffer src, const BufExt** be_out) {
    const Wrapped* w = as_wrapped(src);
    if (!w || w->magic_type != wrap_magic<VkBuffer>()) return nullptr;
    const auto* be = static_cast<const BufExt*>(w->ext);
    if (!be || !be->mem || be->mem->magic_type != wrap_magic<VkDeviceMemory>()) return nullptr;
    const MemExt* x = ext_of(be->mem);
    if (!x || !x->rb_paired || !x->md || !x->md->mem || !x->md->mem->csrc) return nullptr;
    *be_out = be;
    return x;
}

csrc::List* csrc_list(CbState* st) {
    auto* e = static_cast<CbEntry*>(st);
    if (!e->csrc) e->csrc = new (std::nothrow) csrc::List;  // first use of this entry; kept across resets (no heap once warm)
    return e->csrc;
}

void csrc_lost_once() {
    if (!g_csrc_lost_logged.exchange(true))
        WDB_LOG_WARN("MIRROR_CACHED_SRC lost: a command buffer read CPU-written cached memory from more than %u allocations; B's copy of the rest "
                     "stays stale (cached_lost)", csrc::kCap);
}

// One buffer-relative source range; `whole`: the buffer's whole bound range (too many regions, or bytes that cannot be computed).
void csrc_add(csrc::List* l, const MemExt* x, const BufExt* be, uint64_t off, uint64_t len, bool whole) {
    if (whole) {
        off = 0;
        len = be->req_size;
        l->widened = true;
    }
    uint64_t ao = 0, al = 0;
    if (!csrc::place(be->bind_off, be->req_size, off, len, &ao, &al)) return;
    if (l->add_read(x, ao, al) == csrc::Added::Lost) csrc_lost_once();
}

VkFormat csrc_image_format(VkImage img) {
    const Wrapped* w = checked(img);
    return wr_image_format(w);  // hw_vkCreateImage / vkGetSwapchainImagesKHR stored it (0: unknown)
}

// The bytes of a buffer-image region in the buffer, as one hull (rows of one region belong to one resource), or whole.
template <class R>
void csrc_region(csrc::List* l, const MemExt* x, const BufExt* be, const R& r, VkFormat fmt) {
    const afr::Footprint f = afr::fp_buffer_image_copy2(r, fmt);
    if (!f.ok) return csrc_add(l, x, be, 0, 0, true);
    if (f.n == 0) return;
    const uint64_t lo = afr::sr_begin(f.r[0]), hi = afr::sr_end(f.r[f.n - 1]);
    csrc_add(l, x, be, lo, hi - lo, false);
}
VkBufferImageCopy2 as_copy2(const VkBufferImageCopy& c) {
    return VkBufferImageCopy2{VK_STRUCTURE_TYPE_BUFFER_IMAGE_COPY_2, nullptr, c.bufferOffset, c.bufferRowLength, c.bufferImageHeight, c.imageSubresource, c.imageOffset, c.imageExtent};
}

}  // namespace

void csrc_copy(CbState* st, VkBuffer src, uint32_t n, const VkBufferCopy* r) {
    const BufExt* be = nullptr;
    const MemExt* x = csrc_target(src, &be);
    csrc::List* l = x ? csrc_list(st) : nullptr;
    if (!l || !r) return;
    if (n > csrc::kMaxRegions) return csrc_add(l, x, be, 0, 0, true);
    for (uint32_t i = 0; i < n; ++i) csrc_add(l, x, be, r[i].srcOffset, r[i].size, false);
}
void csrc_copy2(CbState* st, const VkCopyBufferInfo2* info) {
    if (!info) return;
    const BufExt* be = nullptr;
    const MemExt* x = csrc_target(info->srcBuffer, &be);
    csrc::List* l = x ? csrc_list(st) : nullptr;
    if (!l || !info->pRegions) return;
    if (info->regionCount > csrc::kMaxRegions) return csrc_add(l, x, be, 0, 0, true);
    for (uint32_t i = 0; i < info->regionCount; ++i) csrc_add(l, x, be, info->pRegions[i].srcOffset, info->pRegions[i].size, false);
}
void csrc_image(CbState* st, VkBuffer src, VkImage dst, uint32_t n, const VkBufferImageCopy* r) {
    const BufExt* be = nullptr;
    const MemExt* x = csrc_target(src, &be);
    csrc::List* l = x ? csrc_list(st) : nullptr;
    if (!l || !r) return;
    if (n > csrc::kMaxRegions) return csrc_add(l, x, be, 0, 0, true);
    const VkFormat fmt = csrc_image_format(dst);
    for (uint32_t i = 0; i < n; ++i) csrc_region(l, x, be, as_copy2(r[i]), fmt);
}
void csrc_image2(CbState* st, const VkCopyBufferToImageInfo2* info) {
    if (!info) return;
    const BufExt* be = nullptr;
    const MemExt* x = csrc_target(info->srcBuffer, &be);
    csrc::List* l = x ? csrc_list(st) : nullptr;
    if (!l || !info->pRegions) return;
    if (info->regionCount > csrc::kMaxRegions) return csrc_add(l, x, be, 0, 0, true);
    const VkFormat fmt = csrc_image_format(info->dstImage);
    for (uint32_t i = 0; i < info->regionCount; ++i) csrc_region(l, x, be, info->pRegions[i], fmt);
}
void csrc_merge_secondary(CbState* st, const CbState* sec) {
    const auto* s = static_cast<const CbEntry*>(sec);
    if (!s->csrc || (s->csrc->n == 0 && s->csrc->lost == 0 && !s->csrc->widened)) return;
    if (csrc::List* l = csrc_list(st)) {
        const uint32_t lost = l->lost;
        l->merge(*s->csrc);
        if (l->lost > lost + s->csrc->lost) csrc_lost_once();
    }
}

void csrc_write(CbState* st, VkBuffer dst, const afr::Footprint& fp, bool fill, uint64_t fill_off, uint64_t fill_size) {
    const BufExt* be = nullptr;
    const MemExt* x = csrc_target(dst, &be);
    csrc::List* l = x ? csrc_list(st) : nullptr;
    if (!l) return;
    afr::Footprint f = fill ? afr::fp_fill(fill_off, fill_size, be->req_size) : fp;
    if (!afr::fp_place(f, be->bind_off, be->req_size)) {  // bytes unknown: the buffer's whole bound range
        l->add_write(x, be->bind_off, be->req_size);
        return;
    }
    if (f.n == 0) return;
    // one hull per command: the rows of one region belong to one resource
    const uint64_t lo = afr::sr_begin(f.r[0]), hi = afr::sr_end(f.r[f.n - 1]);
    l->add_write(x, lo, hi - lo);
}

uint64_t mem_host_sync_begin(MDev* md) {
    MemDev* m = md ? md->mem : nullptr;
    return m && m->csrc ? m->gw_seq.load(std::memory_order_acquire) : 0;
}
void mem_host_sync_done(MDev* md, uint64_t begun) {
    MemDev* m = md ? md->mem : nullptr;
    // (Review F3: the merge of GPU-written shadowed upload memory is no longer here: mem_gw_* below, per submit, on evidence.)
    if (!m || !m->csrc || begun == 0) return;
    uint64_t cur = m->gw_done.load(std::memory_order_relaxed);
    while (cur < begun && !m->gw_done.compare_exchange_weak(cur, begun, std::memory_order_acq_rel, std::memory_order_relaxed)) {
    }
}

void mem_cached_src_submit(MDev& md, int kind, uint32_t n, const void* subs) {
    MemDev* m = md.mem;
    if (!m || !m->csrc || !subs || !md.b_usable() || !md.b_executes()) return;
    const uint64_t t0 = mono_ns();
    uint64_t cbs = 0, ranges = 0, bytes = 0, over = 0, lost = 0, gpu = 0;
    const VkDeviceSize atom = m->atom;
    const uint64_t done = m->gw_done.load(std::memory_order_acquire);
    uint64_t seq = 0;  // this submit's mark sequence, taken at its first write
    const BSanctioned bs;  // the gate above passed: in flight
    auto copy = [&](const MemExt* x, uint64_t off, uint64_t len) {
        std::memcpy(x->rb_map[1] + off, x->rb_map[0] + off, len);
        if (!x->coherent[1]) {
            const AtomRange a = atom_align(off, len, atom, x->size);
            const VkMappedMemoryRange rg{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr, handle_from<VkDeviceMemory>(x->mem[1]), a.off, a.size};
            dtab(&md, 1)->FlushMappedMemoryRanges(md.dev[1], 1, &rg);
        }
        ++ranges;
        bytes += len;
    };
    auto one = [&](VkCommandBuffer cb) {
        const auto* e = static_cast<const CbEntry*>(cb_state(cb));
        if (!e || !e->csrc) return;
        const csrc::List& l = *e->csrc;
        if (l.n || l.lost) {
            ++cbs;
            over += l.widened ? 1 : 0;
            lost += l.lost;
        }
        for (uint32_t i = 0; i < l.n; ++i) {
            const auto* x = static_cast<const MemExt*>(l.r[i].alloc);
            if (!x->rb_paired || l.r[i].off >= x->size) continue;
            const uint64_t off = l.r[i].off, len = std::min<uint64_t>(l.r[i].len, x->size - off);
            if (x->gw_newest.load(std::memory_order_acquire) <= done) {
                copy(x, off, len);
                continue;
            }
            // GPU writes of earlier command buffers or submits may be in flight here: their bytes are not the CPU's.
            csrc::Range pc[csrc::kPieces];
            uint32_t np;
            {
                std::lock_guard<std::mutex> lk(m->csrc_mu);
                np = x->gw.pieces(x, off, len, done, pc);
            }
            uint64_t kept = 0;
            for (uint32_t k = 0; k < np; ++k) {
                copy(x, pc[k].off, pc[k].len);
                kept += pc[k].len;
            }
            if (kept < len) ++gpu;
        }
        if (l.w_lost) ++lost;
        if (l.nw == 0) return;
        if (seq == 0) seq = m->gw_seq.fetch_add(1, std::memory_order_acq_rel) + 1;
        std::lock_guard<std::mutex> lk(m->csrc_mu);
        for (uint32_t i = 0; i < l.nw; ++i) {
            auto* x = static_cast<MemExt*>(const_cast<void*>(l.w[i].alloc));
            x->gw.add(l.w[i].off, l.w[i].len, seq, done);
            x->gw_newest.store(x->gw.newest(), std::memory_order_release);
        }
    };
    for (uint32_t i = 0; i < n; ++i) {
        if (kind == 0) {
            const VkSubmitInfo& s = static_cast<const VkSubmitInfo*>(subs)[i];
            for (uint32_t j = 0; s.pCommandBuffers && j < s.commandBufferCount; ++j) one(s.pCommandBuffers[j]);
        } else {
            const VkSubmitInfo2& s = static_cast<const VkSubmitInfo2*>(subs)[i];
            for (uint32_t j = 0; s.pCommandBufferInfos && j < s.commandBufferInfoCount; ++j) one(s.pCommandBufferInfos[j].commandBuffer);
        }
    }
    if (gpu) m->csrc_gpu_skips.fetch_add(gpu, std::memory_order_relaxed);
    if (cbs == 0) return;
    m->csrc_cbs.fetch_add(cbs, std::memory_order_relaxed);
    m->csrc_ranges.fetch_add(ranges, std::memory_order_relaxed);
    m->csrc_bytes.fetch_add(bytes, std::memory_order_relaxed);
    if (over) m->csrc_overflows.fetch_add(over, std::memory_order_relaxed);
    if (lost) m->csrc_lost.fetch_add(lost, std::memory_order_relaxed);
    const uint64_t t1 = mono_ns();
    m->csrc_ns.fetch_add(t1 - t0, std::memory_order_relaxed);
    // MIRROR_MEM periodic lines come from the dirty passes; without a mapped shadow (lavapipe without WDB_TEST_MEM) from here.
    // Never waits for a pass: a busy g_pass_mu means a pass is logging anyway.
    if (m->mapped_regions.load(std::memory_order_acquire) == 0) {
        std::unique_lock<std::mutex> lk(pass_mu(), std::try_to_lock);
        if (lk.owns_lock() && t1 - (m->last_log_ns ? m->last_log_ns : md.created_ns) >= 1000000000ull) log_mem_stats(md, "periodic", false);
    }
}

VKAPI_ATTR VkResult VKAPI_CALL hw_vkAllocateMemory(VkDevice device, const VkMemoryAllocateInfo* ai, const VkAllocationCallbacks* alloc, VkDeviceMemory* out) {
    return guard_ret<VkResult>("vkAllocateMemory", VK_ERROR_OUT_OF_HOST_MEMORY, [&]() -> VkResult {
        MDev* md = md_of_device(device);
        if (!md || !ai || !out) return VK_ERROR_UNKNOWN;
        ArenaScope arena;
        UnwrapCtx c[2] = {UnwrapCtx("vkAllocateMemory", kCmd_vkAllocateMemory), UnwrapCtx("vkAllocateMemory", kCmd_vkAllocateMemory)};
        const VkMemoryAllocateInfo* a[2];
        for (uint32_t d = 0; d < 2; ++d) {
            a[d] = fix_ptr(ai, d, c[d], fixo_VkMemoryAllocateInfo);
            if (!c[d].ok()) {
                count_drop(kCmd_vkAllocateMemory, c[d].err_reason);
                return c[d].err;
            }
        }
        // chaos exec (H5, IV1, IV17-IV19): B allocates the mapped type; the application's own external memory stays on A; a
        // dedicated allocation of a resource whose sizes differ gets each device's own size or a plain allocation.
        if (md->hetero && md->b_usable() && (c[0].in_mask & kMaskB)) {
            char o[48];
            snprintf(o, sizeof o, "memtype:%u", ai->memoryTypeIndex);
            if (find_chain_node(ai->pNext, VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR) || find_chain_node(ai->pNext, VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT) ||
                find_chain_node(ai->pNext, VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO)) {
                (void)b_failed(*md, "vkAllocateMemory", VK_ERROR_FEATURE_NOT_PRESENT, VK_SUCCESS, "chaos_app_external", o);
            } else if (md->hetero->pair->mem.at(ai->memoryTypeIndex) == hetero::kNone) {
                (void)b_failed(*md, "vkAllocateMemory", VK_ERROR_FEATURE_NOT_PRESENT, VK_SUCCESS, "chaos_memtype_unmapped", o);
            } else {
                VkMemoryAllocateInfo* e[2] = {c[0].alloc<VkMemoryAllocateInfo>(1), c[1].alloc<VkMemoryAllocateInfo>(1)};
                if (!e[0] || !e[1]) return VK_ERROR_OUT_OF_HOST_MEMORY;
                for (uint32_t d = 0; d < 2; ++d) *e[d] = *a[d];
                e[1]->memoryTypeIndex = md->hetero->pair->mem.at(ai->memoryTypeIndex);
                if (const auto* ded = reinterpret_cast<const VkMemoryDedicatedAllocateInfo*>(find_chain_node(ai->pNext, VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO))) {
                    const void* key = ded->image ? static_cast<const void*>(as_wrapped(ded->image)) : ded->buffer ? static_cast<const void*>(as_wrapped(ded->buffer)) : nullptr;
                    hetero::HeteroDev::ResSizes rs;
                    bool known = false;
                    if (key) {
                        std::lock_guard<std::mutex> lk(md->hetero->res_mu);
                        auto it = md->hetero->res.find(key);
                        if (it != md->hetero->res.end()) {
                            rs = it->second;
                            known = true;
                            md->hetero->res.erase(it);
                        }
                    }
                    if (known) {
                        const hetero::DedicatedPlan pl = hetero::merge_dedicated(ai->allocationSize, rs.size[0], rs.size[1], rs.requires_[0], rs.requires_[1]);
                        for (uint32_t d = 0; d < 2; ++d) {
                            e[d]->allocationSize = pl.size[d];
                            if (!pl.keep[d]) e[d]->pNext = chain_without(e[d]->pNext, c[d], [](VkStructureType t) { return t == VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO; });
                        }
                        // B's mapping of fewer bytes than the application's allocation would be overrun by the shadow / copies: not mirrored
                        if (pl.size[1] < ai->allocationSize) (void)b_failed(*md, "vkAllocateMemory", VK_ERROR_FEATURE_NOT_PRESENT, VK_SUCCESS, "chaos_dedicated_size", o);
                    }
                }
                a[0] = e[0];
                a[1] = e[1];
            }
        }
        MemDev* m = md->mem;
        const auto* fl = reinterpret_cast<const VkMemoryAllocateFlagsInfo*>(find_chain_node(ai->pNext, VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO));
        const bool has_da = fl && (fl->flags & VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT);
        if (has_da && m) m->bda_alloc.store(true, std::memory_order_relaxed);
        const VkMemoryPropertyFlags pf = m ? type_flags(m->mem_a, ai->memoryTypeIndex) : 0;
        // WDB_TEST_MEM=shadow_cached: lavapipe has only a HOST_CACHED type, which would otherwise never be shadowed (classify_mem).
        AllocDecision dec = decide_alloc(pf, has_da, m ? m->ceiling : HostRung::Shadow, m ? m->test : MemTestFlags{});
        if (!m) dec = AllocDecision{};
        const bool have_b = md->b_usable() && (c[0].in_mask & kMaskB);
        if (dec.shared() && !have_b) dec.rung = HostRung::Shadow;
        // A type no host pointer can be imported into (the ReBAR class on RADV): straight to shadow, no attempt, no WARN.
        if (dec.shared() && m) dec.rung = hostptr_rung_for_type(dec.rung, HostRung::Hostptr, HostRung::Shadow, m->hostptr_types, ai->memoryTypeIndex);
        // chaos exec (3.4.1): a dedicated allocation whose sizes differ per device (merge_dedicated) cannot share one host range
        // of one size on both: the shadow rung, which copies only the application's bytes into each device's own allocation.
        if (dec.shared() && a[0]->allocationSize != a[1]->allocationSize) dec.rung = HostRung::Shadow;
        Wrapped* w = nullptr;
        SharedOut so;
        VkResult r = VK_SUCCESS;
        bool done = false, fell_back = false;
        if (dec.shared()) {
            r = dec.rung == HostRung::Dmabuf ? alloc_dmabuf(*md, a[0], a[1], alloc, out, &w, &so) : alloc_hostptr(*md, a[0], a[1], alloc, out, &w, &so);
            done = so.why == nullptr;
            if (!done) {
                fell_back = true;
                m->rung_fallbacks.fetch_add(1);
                // Once per (memory type, reason) at WARN (pre-mortem 2: one per allocation flooded the log); the rest DEBUG, all
                // counted (rung_fallbacks, <class>_fallbacks).
                const std::string key = std::to_string(ai->memoryTypeIndex) + ":" + so.why;
                bool first = false;
                {
                    std::lock_guard<std::mutex> lk(m->fallback_log_mu);
                    if (std::find(m->fallback_logged.begin(), m->fallback_logged.end(), key) == m->fallback_logged.end()) {
                        m->fallback_logged.push_back(key);
                        first = true;
                    }
                }
                if (first)
                    WDB_LOG_WARN("MIRROR_MEM host rung %s fell back to shadow for an allocation (%s) type=%u flags=0x%x class=%s (logged once per type and reason)",
                                 to_string(dec.rung), so.why, ai->memoryTypeIndex, pf, host_class(pf) == HostClass::Rebar ? "rebar" : "host");
                else
                    WDB_LOG_DEBUG("MIRROR_MEM host rung %s fell back to shadow for an allocation (%s) type=%u", to_string(dec.rung), so.why, ai->memoryTypeIndex);
                dec.rung = HostRung::Shadow;
                w = nullptr;
            }
        }
        if (!done) r = alloc_paired(*md, ai, a, c, alloc, out, &w);
        // No dirty tracker (dirty::acquire failed: MIRROR_DIRTY backend=none reason=acquire_failed at device creation): nothing
        // is shadowed. Upload memory gets the readback mechanics: A mapped directly, B's copy private and stale.
        const bool no_tracker = m && dec.shadowed() && !m->tracker;
        if (no_tracker) dec.readback = true;
        if (r >= 0 && w && m && dec.host_visible) {
            auto* x = new (std::nothrow) MemExt;
            if (!x) {
                WDB_LOG_ERROR("MIRROR_MEM out of memory for allocation bookkeeping; the allocation is not shadowed");
            } else {
                x->md = md;
                x->id = g_alloc_id.fetch_add(1, std::memory_order_relaxed) + 1;
                x->mem[0] = w->real[0];
                x->mem[1] = w->real[1];
                x->size = ai->allocationSize;
                x->type_index = ai->memoryTypeIndex;
                x->rung = dec.rung;
                x->readback = dec.readback;
                x->refused = dec.refused;
                x->shared = dec.shared();
                x->shadowed = dec.shadowed();
                if (x->shadowed && !g_shw_on.load(std::memory_order_relaxed)) g_shw_on.store(true, std::memory_order_relaxed);  // review F3: before its first recording
                x->cls = classify_mem(pf, m->test).cls;
                x->reclassified = dec.reclassified;
                if (x->cls == MemClass::Upload && m->test_verify && !x->gpu_pages.init(static_cast<size_t>((x->size + dirty::page_size() - 1) / dirty::page_size())))
                    WDB_LOG_WARN("MIRROR_MEM out of memory for the GPU-write page map of an allocation (verify compares all its pages)");
                // Per side: A's type, and B's type of the same index (B allocates with a[1]); shadow_cached implies non-coherent
                // copies for the types it reclassifies.
                const VkMemoryPropertyFlags pf_b = (have_b && a[1]->memoryTypeIndex < m->mem_b.memoryTypeCount) ? type_flags(m->mem_b, a[1]->memoryTypeIndex) : 0;
                x->coherent[0] = (pf & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0 && !m->test_noncoherent && !dec.reclassified;
                x->coherent[1] = (pf_b & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0 && !m->test_noncoherent && !dec.reclassified;
                x->host_ptr = so.host_ptr;
                x->host_len = so.host_len;
                w->ext = x;
                if (x->shadowed) {
                    // The shadow, its twin and the persistent real mappings are made here, not at the first map: A and B are zeroed
                    // (invariant 19) before the application can submit GPU work that writes this memory.
                    const VkResult sr = shadow_create(*md, *w, *x);
                    if (sr < 0) {
                        if (m->verify_on) x->verify_volatile.store(true, std::memory_order_relaxed);
                        static std::atomic<bool> once{false};
                        if (!once.exchange(true))
                            WDB_LOG_WARN("MIRROR_MEM a shadow could not be set up at allocation (vk=%d); it is set up at the first map instead", static_cast<int>(sr));
                    }
                }
                if ((x->readback || x->refused) && (x->shared || x->shadowed))  // invariant 18
                    WDB_LOG_ERROR("MIRROR_ASSERT readback/refused memory classified as %s (type=%u flags=0x%x)", x->shared ? "shared" : "shadowed", ai->memoryTypeIndex, pf);
                if (dec.refused_direct) {
                    // direct_a: every type is mapped from A anyway; nothing is refused, the reason is only noted
                    WDB_LOG_DEBUG("MIRROR_MEM_REFUSE type=%u flags=0x%x reason=%s (direct_a: mapped from A directly like every type; not counted)", ai->memoryTypeIndex, pf,
                                  refuse_reason(classify_mem(pf, m->test).refuse_bit));
                }
                if (dec.refused) {
                    // A maps its real memory directly (a shadow would be wrong); B's copy is private and stale.
                    if (m->verify_on) x->verify_volatile.store(true, std::memory_order_relaxed);
                    const uint32_t bit = ai->memoryTypeIndex < 32 ? (1u << ai->memoryTypeIndex) : 0u;
                    if (bit && !(m->refuse_logged.fetch_or(bit) & bit))
                        WDB_LOG_WARN("MIRROR_MEM_REFUSE type=%u flags=0x%x reason=%s (mapped from A directly; B's copy is stale)", ai->memoryTypeIndex, pf,
                                     refuse_reason(classify_mem(pf, m->test).refuse_bit));
                }
                m->by_class[static_cast<uint32_t>(host_class(pf))][static_cast<uint32_t>(alloc_outcome(done, fell_back, x->shadowed && !no_tracker))]
                    .fetch_add(1, std::memory_order_relaxed);
                if (!dec.refused && !no_tracker && !dec.readback && dec.shared()) (dec.rung == HostRung::Dmabuf ? m->allocs_dmabuf : m->allocs_hostptr).fetch_add(1);
                if (!dec.refused && !no_tracker && !dec.readback && x->cls == MemClass::Upload) {  // ruling 48 (c): per process
                    Stats& ps = stats();
                    if (dec.shared() && dec.rung == HostRung::Dmabuf) {
                        ps.upload_dmabuf.fetch_add(1, std::memory_order_relaxed);
                        ps.upload_dmabuf_bytes.fetch_add(ai->allocationSize, std::memory_order_relaxed);
                    } else if (dec.shared()) {
                        ps.upload_hostptr.fetch_add(1, std::memory_order_relaxed);
                        ps.upload_hostptr_bytes.fetch_add(ai->allocationSize, std::memory_order_relaxed);
                        if (so.relaxed) ps.upload_hostptr_relaxed.fetch_add(1, std::memory_order_relaxed);
                    } else if (dec.shadowed()) {
                        ps.upload_shadow.fetch_add(1, std::memory_order_relaxed);
                        ps.upload_shadow_bytes.fetch_add(ai->allocationSize, std::memory_order_relaxed);
                    }
                }
                (dec.refused ? m->allocs_refused : no_tracker ? m->allocs_no_tracker : dec.readback ? m->allocs_readback : dec.shared() ? m->allocs_shared : dec.direct() ? m->allocs_direct : m->allocs_shadow).fetch_add(1);
                // Stage 2b P4 (results tracking) and P10 (cached sources copied to B) both need the allocation mapped whole on A and B.
                if ((x->readback || x->refused) && !no_tracker && (w->mask & kMaskB) && (afr::results_on(*md) || m->csrc)) {
                    rb_pair(*md, *x);
                    if (!x->rb_paired && m->csrc && md->b_usable()) m->csrc_unpaired.fetch_add(1, std::memory_order_relaxed);  // its sources stay stale on B
                }
                WDB_LOG_DEBUG("MIRROR_MEM_ALLOC type=%u size=%llu flags=0x%x rung=%s readback=%d device_address=%d rb_paired=%d", ai->memoryTypeIndex,
                              static_cast<unsigned long long>(ai->allocationSize), pf, dec.refused ? "refused" : no_tracker ? "no_tracker" : dec.readback ? "readback" : to_string(dec.rung),
                              dec.readback ? 1 : 0, has_da ? 1 : 0, x->rb_paired ? 1 : 0);
            }
        } else if (r >= 0 && m) {
            m->allocs_plain.fetch_add(1);
        }
        // Stage 2b P5: every allocation, whatever its class (critique item 2); host_read = the CPU reads it back (AFR.md addendum 2).
        if (r >= 0 && w && md->dep)
            dep::on_memory(*md, w, 0, ai->allocationSize, ai->memoryTypeIndex,
                           (pf & (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT)) ==
                                   (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT) ||
                               (pf & kRefuseFlags) != 0);
        return r;
    });
}

namespace {
// Deferred vkFreeMemory on B of a hostptr allocation: B's import goes first, then the host range it was imported from.
void free_memory_then_unmap(const Deferred& e, VkDevice dev) {
    reinterpret_cast<PFN_vkFreeMemory>(e.fn)(dev, handle_from<VkDeviceMemory>(e.h), e.has_alloc ? &e.alloc : nullptr);
    munmap(reinterpret_cast<void*>(static_cast<uintptr_t>(e.aux[0])), static_cast<size_t>(e.aux[1]));
}
}  // namespace

VKAPI_ATTR void VKAPI_CALL hw_vkFreeMemory(VkDevice device, VkDeviceMemory memory, const VkAllocationCallbacks* alloc) {
    guard_void("vkFreeMemory", [&] {
        if (!memory) return;
        MDev* md = md_of_device(device);
        Wrapped* w = checked(memory);
        if (!w) {
            log_bad_magic("vkFreeMemory");
            return;
        }
        if (!md) return;
        MemExt* x = ext_of(w);
        if (x && x->rb_paired) afr::results_alloc_freed(*md, x);  // Stage 2b P4: its ranges are never copied (rb_dropped_freed)
        if (x) shadow_teardown(md, *x);  // no more copies into memory that is about to go (B's internal mapping goes with B's free)
        if (afr::dsync::has_state(*md)) guard_void("dsync::before_free_memory", [&] { afr::dsync::before_free_memory(*md, w); });  // review R1
        for (int d = 1; d >= 0; --d) {
            if (!((w->mask >> d) & 1)) continue;
            const VkDeviceMemory h = handle_from<VkDeviceMemory>(w->real[d]);
            if (d == 1) hetero::b_alloc_free(*md, h);  // chaos exec: B's budget (3.8.3)
            if (d == 1) {
                // Invariant 22: B may still be running work that reads it. An imported host range (hostptr rung) must outlive B's
                // import, so it is unmapped by the same deferred entry, after B's free.
                Deferred e = deferred_destroy(md->tab[1]->FreeMemory, h, alloc);
                if (x && x->host_ptr) {
                    e.run = &free_memory_then_unmap;
                    e.aux[0] = reinterpret_cast<uintptr_t>(x->host_ptr);
                    e.aux[1] = x->host_len;
                }
                if (b_defer(*md, e)) {
                    if (x) x->host_ptr = nullptr;  // the entry owns the range now
                    continue;
                }
            }
            md->tab[d]->FreeMemory(md->dev[d], h, alloc);
        }
        release_wrapped(w);  // wrapped_memory_free: unmaps an imported host allocation, drops the bookkeeping
    });
}

// ---- map / unmap -----------------------------------------------------------------------------------------------------------
// Shadow rung: the application maps the shadow. Everything else (readback, shared rungs, device-local memory): A's mapping.

VKAPI_ATTR VkResult VKAPI_CALL hw_vkMapMemory(VkDevice device, VkDeviceMemory memory, VkDeviceSize offset, VkDeviceSize size, VkMemoryMapFlags flags, void** pp) {
    return guard_ret<VkResult>("vkMapMemory", VK_ERROR_MEMORY_MAP_FAILED, [&]() -> VkResult {
        MDev* md = md_of_device(device);
        Wrapped* w = checked(memory);
        if (!md || !w || !pp) return VK_ERROR_UNKNOWN;
        MemExt* x = ext_of(w);
        if (x && x->shadowed && md->mem) return shadow_map(*md, *w, *x, offset, size, pp);
        if (x && x->rb_paired) {  // Stage 2b P4: the layer's whole mapping of A (spec 6.3)
            *pp = x->rb_map[0] + offset;
            x->rb_app_mapped.store(true, std::memory_order_relaxed);
            return VK_SUCCESS;
        }
        const VkResult r = md->tab[0]->MapMemory(md->dev[0], handle_from<VkDeviceMemory>(w->real[0]), offset, size, flags, pp);
        if (r >= 0 && x && x->shared && *pp) x->a_map.store(static_cast<uint8_t*>(*pp) - offset, std::memory_order_release);  // WDB_VERIFY reads A's bytes through it
        return r;
    });
}
VKAPI_ATTR void VKAPI_CALL hw_vkUnmapMemory(VkDevice device, VkDeviceMemory memory) {
    guard_void("vkUnmapMemory", [&] {
        MDev* md = md_of_device(device);
        Wrapped* w = checked(memory);
        if (!md || !w) return;
        MemExt* x = ext_of(w);
        if (x && x->shadowed && md->mem) {
            shadow_unmap(*md, *x);
        } else if (x && x->rb_paired) {
            x->rb_app_mapped.store(false, std::memory_order_relaxed);  // the layer keeps A mapped (Stage 2b P4)
        } else {
            if (x && x->shared) x->a_map.store(nullptr, std::memory_order_release);
            md->tab[0]->UnmapMemory(md->dev[0], handle_from<VkDeviceMemory>(w->real[0]));
        }
    });
}

namespace {
VkResult map2(VkDevice device, const VkMemoryMapInfo* info, void** pp, bool khr) {
    MDev* md = md_of_device(device);
    if (!md || !info || !pp) return VK_ERROR_UNKNOWN;
    if (Wrapped* w = checked(info->memory)) {
        MemExt* x = ext_of(w);
        if (x && x->shadowed && md->mem) return shadow_map(*md, *w, *x, info->offset, info->size, pp);
        if (x && x->rb_paired) {  // Stage 2b P4
            *pp = x->rb_map[0] + info->offset;
            x->rb_app_mapped.store(true, std::memory_order_relaxed);
            return VK_SUCCESS;
        }
    }
    ArenaScope arena;
    UnwrapCtx c(khr ? "vkMapMemory2KHR" : "vkMapMemory2", khr ? kCmd_vkMapMemory2KHR : kCmd_vkMapMemory2);
    const VkMemoryMapInfo* a = fix_ptr(info, 0, c, fix_VkMemoryMapInfo);
    if (!c.ok()) return c.err;
    auto fn = khr ? md->tab[0]->MapMemory2KHR : md->tab[0]->MapMemory2;
    if (!fn) return VK_ERROR_EXTENSION_NOT_PRESENT;
    const VkResult r = fn(md->dev[0], a, pp);
    if (r >= 0 && *pp)
        if (Wrapped* w = checked(info->memory); w && ext_of(w) && ext_of(w)->shared) ext_of(w)->a_map.store(static_cast<uint8_t*>(*pp) - info->offset, std::memory_order_release);
    return r;
}
VkResult unmap2(VkDevice device, const VkMemoryUnmapInfo* info, bool khr) {
    MDev* md = md_of_device(device);
    if (!md || !info) return VK_ERROR_UNKNOWN;
    if (Wrapped* w = checked(info->memory)) {
        MemExt* x = ext_of(w);
        if (x && x->shadowed && md->mem) {
            shadow_unmap(*md, *x);
            return VK_SUCCESS;
        }
        if (x && x->rb_paired) {  // Stage 2b P4
            x->rb_app_mapped.store(false, std::memory_order_relaxed);
            return VK_SUCCESS;
        }
    }
    ArenaScope arena;
    UnwrapCtx c(khr ? "vkUnmapMemory2KHR" : "vkUnmapMemory2", khr ? kCmd_vkUnmapMemory2KHR : kCmd_vkUnmapMemory2);
    const VkMemoryUnmapInfo* a = fix_ptr(info, 0, c, fix_VkMemoryUnmapInfo);
    if (!c.ok()) return c.err;
    auto fn = khr ? md->tab[0]->UnmapMemory2KHR : md->tab[0]->UnmapMemory2;
    if (Wrapped* w = checked(info->memory); w && ext_of(w) && ext_of(w)->shared) ext_of(w)->a_map.store(nullptr, std::memory_order_release);
    return fn ? fn(md->dev[0], a) : VK_ERROR_EXTENSION_NOT_PRESENT;
}
// Flush / invalidate: shadowed memory is handled here (flush = explicit dirty hint, invalidate = A -> shadow); the other
// ranges go to A as before.
VkResult ranges(VkDevice device, uint32_t n, const VkMappedMemoryRange* r, bool flush) {
    MDev* md = md_of_device(device);
    if (!md) return VK_ERROR_UNKNOWN;
    ArenaScope arena;
    const uint32_t id = flush ? kCmd_vkFlushMappedMemoryRanges : kCmd_vkInvalidateMappedMemoryRanges;
    UnwrapCtx c(flush ? "vkFlushMappedMemoryRanges" : "vkInvalidateMappedMemoryRanges", id);
    uint32_t cnt = 0;
    VkMappedMemoryRange* rest = (r && n) ? c.alloc<VkMappedMemoryRange>(n) : nullptr;
    if (r && n && !rest) return VK_ERROR_OUT_OF_HOST_MEMORY;
    for (uint32_t i = 0; i < n && r; ++i) {
        MemExt* x = (md->mem && r[i].memory) ? ext_of(checked(r[i].memory)) : nullptr;
        if (x && x->shadowed) {
            if (flush) shadow_flush(*md, *x, r[i].offset, r[i].size);
            else shadow_invalidate(*md, *x, r[i].offset, r[i].size);
        } else {
            rest[cnt++] = r[i];
        }
    }
    if (cnt == 0) return VK_SUCCESS;
    const VkMappedMemoryRange* a = fix_arr(rest, &cnt, 0, c, fix_VkMappedMemoryRange, FilterMode::Never, nullptr);
    if (!c.ok()) {
        count_drop(id, c.err_reason);
        return c.err;
    }
    return flush ? md->tab[0]->FlushMappedMemoryRanges(md->dev[0], cnt, a) : md->tab[0]->InvalidateMappedMemoryRanges(md->dev[0], cnt, a);
}
}  // namespace

VKAPI_ATTR VkResult VKAPI_CALL hw_vkMapMemory2(VkDevice d, const VkMemoryMapInfo* i, void** pp) {
    return guard_ret<VkResult>("vkMapMemory2", VK_ERROR_MEMORY_MAP_FAILED, [&] { return map2(d, i, pp, false); });
}
VKAPI_ATTR VkResult VKAPI_CALL hw_vkMapMemory2KHR(VkDevice d, const VkMemoryMapInfo* i, void** pp) {
    return guard_ret<VkResult>("vkMapMemory2KHR", VK_ERROR_MEMORY_MAP_FAILED, [&] { return map2(d, i, pp, true); });
}
VKAPI_ATTR VkResult VKAPI_CALL hw_vkUnmapMemory2(VkDevice d, const VkMemoryUnmapInfo* i) {
    return guard_ret<VkResult>("vkUnmapMemory2", VK_ERROR_UNKNOWN, [&] { return unmap2(d, i, false); });
}
VKAPI_ATTR VkResult VKAPI_CALL hw_vkUnmapMemory2KHR(VkDevice d, const VkMemoryUnmapInfo* i) {
    return guard_ret<VkResult>("vkUnmapMemory2KHR", VK_ERROR_UNKNOWN, [&] { return unmap2(d, i, true); });
}
VKAPI_ATTR VkResult VKAPI_CALL hw_vkFlushMappedMemoryRanges(VkDevice d, uint32_t n, const VkMappedMemoryRange* r) {
    return guard_ret<VkResult>("vkFlushMappedMemoryRanges", VK_ERROR_OUT_OF_HOST_MEMORY, [&] { return ranges(d, n, r, true); });
}
VKAPI_ATTR VkResult VKAPI_CALL hw_vkInvalidateMappedMemoryRanges(VkDevice d, uint32_t n, const VkMappedMemoryRange* r) {
    return guard_ret<VkResult>("vkInvalidateMappedMemoryRanges", VK_ERROR_OUT_OF_HOST_MEMORY, [&] { return ranges(d, n, r, false); });
}

// ---- buffers and images ---------------------------------------------------------------------------------------------

VKAPI_ATTR VkResult VKAPI_CALL hw_vkCreateBuffer(VkDevice device, const VkBufferCreateInfo* ci, const VkAllocationCallbacks* alloc, VkBuffer* out) {
    return guard_ret<VkResult>("vkCreateBuffer", VK_ERROR_OUT_OF_HOST_MEMORY, [&]() -> VkResult {
        MDev* md = md_of_device(device);
        if (!md || !ci || !out) return VK_ERROR_UNKNOWN;
        ArenaScope arena;
        UnwrapCtx c[2] = {UnwrapCtx("vkCreateBuffer", kCmd_vkCreateBuffer), UnwrapCtx("vkCreateBuffer", kCmd_vkCreateBuffer)};
        const VkBufferCreateInfo* a[2];
        for (uint32_t d = 0; d < 2; ++d) {
            a[d] = per_device_ci(ci, d, c[d]);
            if (!c[d].ok()) {
                count_drop(kCmd_vkCreateBuffer, c[d].err_reason);
                return c[d].err;
            }
        }
        // Ruling 32 b, c: an application capture address (VkBufferOpaqueCaptureAddressCreateInfo,
        // VkBufferDeviceAddressCreateInfoEXT) or the capture-replay create flag reaches B only where the pair has separate
        // address spaces; otherwise B gets a stripped copy, or, when none can be made, nothing (A-only, record_only).
        uint8_t mask = c[0].in_mask;
        {
            bool ok = false;
            const bool cap = has_app_capture(a[1]->pNext, (a[1]->flags & VK_BUFFER_CREATE_DEVICE_ADDRESS_CAPTURE_REPLAY_BIT) != 0);
            const void* sh = cap ? strip_capture_chain(a[1]->pNext, c[1], &ok) : nullptr;
            switch (b_capture_action(cap, strip_app_capture_for_b(md->b_capture_off, md->report.caps.vm_isolated), ok)) {
                case BCaptureAction::Forward:
                    break;
                case BCaptureAction::Strip:
                    if (auto* e = c[1].alloc<VkBufferCreateInfo>(1)) {
                        *e = *a[1];
                        e->pNext = sh;
                        e->flags &= ~VkBufferCreateFlags{VK_BUFFER_CREATE_DEVICE_ADDRESS_CAPTURE_REPLAY_BIT};
                        a[1] = e;
                        break;
                    }
                    return c[1].err;
                case BCaptureAction::SkipB:
                    if (!c[1].ok()) return c[1].err;
                    if (mask & kMaskB) b_capture_unpaired(*md, "a buffer");
                    mask = static_cast<uint8_t>(mask & kMaskA);
                    break;
            }
        }
        a[1] = b_create_info(*md, a[1], c[1]);  // chaos exec: families mapped, the application's export info A's alone
        // dmabuf rung: the handle type goes on every buffer, on both devices (a create that the driver refuses is retried without).
        const VkBufferCreateInfo* ax[2] = {a[0], a[1]};
        // Ruling 61: a sparse buffer is never given the handle type (its pages are bound by vkQueueBindSparse, never to shared memory).
        const bool sparse_buf = (ci->flags & VK_BUFFER_CREATE_SPARSE_BINDING_BIT) != 0;
        if (!sparse_buf && md->mem && (md->mem->ceiling == HostRung::Dmabuf || md->mem->ceiling == HostRung::Hostptr)) {
            const VkExternalMemoryHandleTypeFlags ht = md->mem->ceiling == HostRung::Dmabuf ? VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT
                                                                                          : VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
            for (uint32_t d = 0; d < 2; ++d) {
                auto* e = c[d].alloc<VkBufferCreateInfo>(1);
                if (!e) continue;
                *e = *a[d];
                add_dmabuf_info<VkBufferCreateInfo, VkExternalMemoryBufferCreateInfo>(e, VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO, c[d], ht);
                ax[d] = e;
            }
        }
        Wrapped* w = nullptr;
        VkResult r = create_wrapped<VkBuffer>(
            *md, mask, out,
            [&](uint32_t d, VkBuffer* h) {
                VkResult rc = dtab(md, d)->CreateBuffer(md->dev[d], ax[d], alloc, h);
                if (rc < 0 && ax[d] != a[d]) {
                    WDB_LOG_WARN("MIRROR_MEM a buffer could not be created with the %s handle type on device %c (vk=%d); retried without",
                                 md->mem->ceiling == HostRung::Dmabuf ? "dma-buf" : "host-allocation", d ? 'B' : 'A', static_cast<int>(rc));
                    rc = dtab(md, d)->CreateBuffer(md->dev[d], a[d], alloc, h);
                }
                return rc;
            },
            [&](uint32_t d, VkBuffer h) { dtab(md, d)->DestroyBuffer(md->dev[d], h, alloc); }, &w, "vkCreateBuffer");
        if (r >= 0 && w && md->mem && md->mem->verify_on) {  // the twin of a shared-host buffer needs its size
            if (auto* be = new (std::nothrow) BufExt) {
                be->md = md;
                be->size = ci->size;
                w->ext = be;
            }
        }
        if (r >= 0 && w) {  // review F3: the usage, when it can matter (a device address; no TRANSFER_DST: D3D12's upload rule)
            VkBufferUsageFlags2 usage = ci->usage;
            if (const auto* u2 = reinterpret_cast<const VkBufferUsageFlags2CreateInfo*>(find_chain_node(ci->pNext, VK_STRUCTURE_TYPE_BUFFER_USAGE_FLAGS_2_CREATE_INFO)))
                usage = u2->usage;
            // review F13: a storage buffer the registry tracks gets one too (its lock-free mark, mem_bufreg_mark)
            const bool reg = g_bufreg.load(std::memory_order_relaxed) && (usage & VK_BUFFER_USAGE_2_STORAGE_BUFFER_BIT);
            if (reg || (usage & VK_BUFFER_USAGE_2_SHADER_DEVICE_ADDRESS_BIT) || !(usage & VK_BUFFER_USAGE_2_TRANSFER_DST_BIT)) {
                auto* be = static_cast<BufExt*>(w->ext);
                if (!be && (be = new (std::nothrow) BufExt)) {
                    be->md = md;
                    w->ext = be;
                }
                if (be) {
                    be->usage = usage;
                    be->usage_known = true;
                }
            }
        }
        if (r >= 0 && w && w->mask == kMaskBoth && !md->hetero && b_live(md)) {  // chaos exec: requirements are merged, not asserted (3.4)
            VkMemoryRequirements q[2];
            const BSanctioned bs;  // gated: in flight
            for (uint32_t d = 0; d < 2; ++d) dtab(md, d)->GetBufferMemoryRequirements(md->dev[d], handle_from<VkBuffer>(w->real[d]), &q[d]);
            assert_reqs("buffer", q[0], q[1]);
        }
        if (r >= 0 && w && sparse_buf) sparse::counters().buffers.fetch_add(1, std::memory_order_relaxed);  // ruling 61
        if (r >= 0 && w) dep::on_buffer(*md, w, ci->size);
        if (r >= 0 && w && g_bufreg.load(std::memory_order_relaxed)) afr::bufreg::on_buffer(*md, w, ci->size, ci->usage);  // ruling 60
        return r;
    });
}

VKAPI_ATTR VkResult VKAPI_CALL hw_vkCreateImage(VkDevice device, const VkImageCreateInfo* ci, const VkAllocationCallbacks* alloc, VkImage* out) {
    return guard_ret<VkResult>("vkCreateImage", VK_ERROR_OUT_OF_HOST_MEMORY, [&]() -> VkResult {
        MDev* md = md_of_device(device);
        if (!md || !ci || !out) return VK_ERROR_UNKNOWN;
        ArenaScope arena;
        UnwrapCtx c[2] = {UnwrapCtx("vkCreateImage", kCmd_vkCreateImage), UnwrapCtx("vkCreateImage", kCmd_vkCreateImage)};
        const VkImageCreateInfo* a[2];
        for (uint32_t d = 0; d < 2; ++d) {
            a[d] = per_device_ci(ci, d, c[d]);
            if (!c[d].ok()) {
                count_drop(kCmd_vkCreateImage, c[d].err_reason);
                return c[d].err;
            }
        }
        a[1] = b_create_info(*md, a[1], c[1]);  // chaos exec: families mapped, the application's export info A's alone
        // dmabuf / hostptr rung: LINEAR images get the handle type (OPTIMAL ones get private memory on B when bound to shared memory).
        const VkImageCreateInfo* ax[2] = {a[0], a[1]};
        if (md->mem && (md->mem->ceiling == HostRung::Dmabuf || md->mem->ceiling == HostRung::Hostptr) && ci->tiling == VK_IMAGE_TILING_LINEAR) {
            const VkExternalMemoryHandleTypeFlags ht = md->mem->ceiling == HostRung::Dmabuf ? VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT
                                                                                          : VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
            for (uint32_t d = 0; d < 2; ++d) {
                auto* e = c[d].alloc<VkImageCreateInfo>(1);
                if (!e) continue;
                *e = *a[d];
                add_dmabuf_info<VkImageCreateInfo, VkExternalMemoryImageCreateInfo>(e, VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO, c[d], ht);
                ax[d] = e;
            }
        }
        // Stage 2b P6: an image the profile gives policy=transfer gets the transport's usage on both devices.
        // Ruling 61: a sparse image (partially resident: its unbound pages read as undefined unless residencyNonResidentStrict) is never
        // a transfer candidate, never audited and never registered with the dependency recon; counted (sparse_excluded_transfer).
        const bool sparse_img = (ci->flags & VK_IMAGE_CREATE_SPARSE_BINDING_BIT) != 0;
        afr::dsync::ImageDecision dsd;
        VkImageUsageFlags dsu = 0;
        if (sparse_img && (afr::dsync::has_state(*md) || md->dep)) sparse::counters().excluded_transfer.fetch_add(1, std::memory_order_relaxed);
        if (!sparse_img && afr::dsync::has_state(*md) && afr::dsync::image_precreate(*md, ci, &dsd, &dsu)) {
            for (uint32_t d = 0; d < 2; ++d) {
                auto* e = c[d].alloc<VkImageCreateInfo>(2);
                if (!e) continue;
                e[0] = *a[d];  // a[d]: the retry without the dma-buf handle keeps the usage too
                e[0].usage = dsu;
                e[1] = *ax[d];
                e[1].usage = dsu;
                ax[d] = ax[d] == a[d] ? &e[0] : &e[1];
                a[d] = &e[0];
            }
        }
        Wrapped* w = nullptr;
        VkResult r = create_wrapped<VkImage>(
            *md, c[0].in_mask, out,
            [&](uint32_t d, VkImage* h) {
                VkResult rc = dtab(md, d)->CreateImage(md->dev[d], ax[d], alloc, h);
                if (rc < 0 && ax[d] != a[d]) {
                    WDB_LOG_WARN("MIRROR_MEM an image could not be created with the %s handle type on device %c (vk=%d); retried without",
                                 md->mem->ceiling == HostRung::Dmabuf ? "dma-buf" : "host-allocation", d ? 'B' : 'A', static_cast<int>(rc));
                    rc = dtab(md, d)->CreateImage(md->dev[d], a[d], alloc, h);
                }
                return rc;
            },
            [&](uint32_t d, VkImage h) { dtab(md, d)->DestroyImage(md->dev[d], h, alloc); }, &w, "vkCreateImage");
        // Stage 2b P4 (spec 3.7): the format, for the footprint of vkCmdCopyImageToBuffer into readback memory; 0 = unknown.
        if (r >= 0 && w) wr_set_image_format(w, ci->format);  // its own bits: kResPresent stays (runtime.h Wrapped::reserved)
        if (r >= 0 && w && md->mem && (md->mem->ceiling == HostRung::Dmabuf || md->mem->ceiling == HostRung::Hostptr) && ci->tiling != VK_IMAGE_TILING_LINEAR) {
            if (auto* ie = new (std::nothrow) ImageExt) {
                ie->md = md;
                ie->optimal = true;
                w->ext = ie;
            }
        }
        // chaos exec (3.5.1, IV15): A's and B's layouts of a LINEAR image, compared once here; acted on at bind (linear_bind_check)
        if (r >= 0 && w && md->hetero && ci->tiling == VK_IMAGE_TILING_LINEAR && w->mask == kMaskBoth && b_live(md)) {
            bool differ;
            {
                const BSanctioned bs;  // gated: in flight
                differ = linear_layouts_differ(*md, w, ci);
            }
            if (differ) {
                auto* ie = static_cast<ImageExt*>(w->ext);
                if (!ie && (ie = new (std::nothrow) ImageExt)) {
                    ie->md = md;
                    w->ext = ie;
                }
                if (ie) ie->linear_differ = true;
            }
        }
        if (r >= 0 && w && w->mask == kMaskBoth && !(ci->flags & VK_IMAGE_CREATE_DISJOINT_BIT) && !md->hetero && b_live(md)) {
            VkMemoryRequirements q[2];
            const BSanctioned bs;  // gated: in flight
            for (uint32_t d = 0; d < 2; ++d) dtab(md, d)->GetImageMemoryRequirements(md->dev[d], handle_from<VkImage>(w->real[d]), &q[d]);
            assert_reqs("image", q[0], q[1]);
        }
        if (r >= 0 && w && sparse_img) {  // ruling 61: counted; B's sparse layout checked against A's
            sparse::counters().images.fetch_add(1, std::memory_order_relaxed);
            if (!md->hetero || w->mask == kMaskBoth) sparse::check_image_reqs(*md, w);
        }
        if (r >= 0 && w && !sparse_img) dep::on_image(*md, w, ci);  // A's requirement size, here and never at bind (critique item 2)
        if (r >= 0 && w && (dsd.transfer || dsd.candidate || dsd.audit)) afr::dsync::image_created(*md, w, ci, dsd);  // Stage 2b P6: its transport channels (and the audit's)
        if (r >= 0 && w && md->dsync_lines && !sparse_img) afr::dsync::image_sig_note(*md, w, dsd);  // ruling 68 package L
        return r;
    });
}

// Ruling 67 review R1: as the generated destroy (B then A, B's deferred while B is out of use), with the dependency
// synchronisation's held or in-flight copy-in that may name the image resolved before either driver call (afr_depsync.cpp
// before_destroy_image). The generated form called the driver first and drained only in release_wrapped's forget.
VKAPI_ATTR void VKAPI_CALL hw_vkDestroyImage(VkDevice device, VkImage image, const VkAllocationCallbacks* pAllocator) {
    if (!image) return;
    Wrapped* w = as_wrapped(image);
    if (w->magic_type != wrap_magic<VkImage>()) {
        log_bad_magic("vkDestroyImage");
        count_drop(kCmd_vkDestroyImage, DropReason::BadMagic);
        return;
    }
    MDev* md = md_of_device(device);
    if (!md) count_drop(kCmd_vkDestroyImage, DropReason::NoState);
    if (md && (wflags(w) & kFlagDep) && afr::dsync::has_state(*md))
        guard_void("dsync::before_destroy_image", [&] { afr::dsync::before_destroy_image(*md, w); });
    if (md && md->dsync_lines) guard_void("dsync::image_sig_forget", [&] { afr::dsync::image_sig_forget(*md, w); });
    for (int i = 1; md && i >= 0; --i) {  // B then A
        if (((static_cast<uint32_t>(w->mask) >> i) & 1u) == 0) continue;
        const auto fn = md->tab[i]->DestroyImage;
        if (!fn) {
            count_drop(kCmd_vkDestroyImage, DropReason::NoEntryPoint);
            continue;
        }
        // B out of use may still be running work that names it: queued until B is idle (invariant 22)
        if (i == 1 && b_defer_destroy(md, deferred_destroy(fn, handle_from<VkImage>(w->real[1]), pAllocator))) continue;
        fn(md->dev[i], handle_from<VkImage>(w->real[i]), pAllocator);
    }
    release_wrapped(w);
}

// ---- bind ------------------------------------------------------------------------------------------------------------

VKAPI_ATTR VkResult VKAPI_CALL hw_vkBindBufferMemory(VkDevice device, VkBuffer b, VkDeviceMemory m, VkDeviceSize off) {
    return guard_ret<VkResult>("vkBindBufferMemory", VK_ERROR_OUT_OF_HOST_MEMORY, [&]() -> VkResult {
        MDev* md = md_of_device(device);
        return md ? bind1(*md, false, handle_bits(b), m, off, "vkBindBufferMemory", kCmd_vkBindBufferMemory) : VK_ERROR_UNKNOWN;
    });
}
VKAPI_ATTR VkResult VKAPI_CALL hw_vkBindImageMemory(VkDevice device, VkImage i, VkDeviceMemory m, VkDeviceSize off) {
    return guard_ret<VkResult>("vkBindImageMemory", VK_ERROR_OUT_OF_HOST_MEMORY, [&]() -> VkResult {
        MDev* md = md_of_device(device);
        return md ? bind1(*md, true, handle_bits(i), m, off, "vkBindImageMemory", kCmd_vkBindImageMemory) : VK_ERROR_UNKNOWN;
    });
}
VKAPI_ATTR VkResult VKAPI_CALL hw_vkBindBufferMemory2(VkDevice device, uint32_t n, const VkBindBufferMemoryInfo* i) {
    return guard_ret<VkResult>("vkBindBufferMemory2", VK_ERROR_OUT_OF_HOST_MEMORY, [&]() -> VkResult {
        MDev* md = md_of_device(device);
        return md ? bind_all(*md, n, i, fix_VkBindBufferMemoryInfo, kCmd_vkBindBufferMemory2, "vkBindBufferMemory2", false, false) : VK_ERROR_UNKNOWN;
    });
}
VKAPI_ATTR VkResult VKAPI_CALL hw_vkBindBufferMemory2KHR(VkDevice device, uint32_t n, const VkBindBufferMemoryInfo* i) {
    return guard_ret<VkResult>("vkBindBufferMemory2KHR", VK_ERROR_OUT_OF_HOST_MEMORY, [&]() -> VkResult {
        MDev* md = md_of_device(device);
        return md ? bind_all(*md, n, i, fix_VkBindBufferMemoryInfo, kCmd_vkBindBufferMemory2KHR, "vkBindBufferMemory2KHR", false, true) : VK_ERROR_UNKNOWN;
    });
}
VKAPI_ATTR VkResult VKAPI_CALL hw_vkBindImageMemory2(VkDevice device, uint32_t n, const VkBindImageMemoryInfo* i) {
    return guard_ret<VkResult>("vkBindImageMemory2", VK_ERROR_OUT_OF_HOST_MEMORY, [&]() -> VkResult {
        MDev* md = md_of_device(device);
        return md ? bind_all(*md, n, i, fix_VkBindImageMemoryInfo, kCmd_vkBindImageMemory2, "vkBindImageMemory2", true, false) : VK_ERROR_UNKNOWN;
    });
}
VKAPI_ATTR VkResult VKAPI_CALL hw_vkBindImageMemory2KHR(VkDevice device, uint32_t n, const VkBindImageMemoryInfo* i) {
    return guard_ret<VkResult>("vkBindImageMemory2KHR", VK_ERROR_OUT_OF_HOST_MEMORY, [&]() -> VkResult {
        MDev* md = md_of_device(device);
        return md ? bind_all(*md, n, i, fix_VkBindImageMemoryInfo, kCmd_vkBindImageMemory2KHR, "vkBindImageMemory2KHR", true, true) : VK_ERROR_UNKNOWN;
    });
}

// ---- addresses (A's) ---------------------------------------------------------------------------------------------------

namespace {
template <class Info, class Fix>
bool unwrap_info_a(const Info* in, Fix fix, const char* name, uint32_t id, Info* out) {
    UnwrapCtx c(name, id);
    ArenaScope arena;
    const Info* a = fix_ptr(in, 0, c, fix);
    if (!c.ok() || !a) {
        count_drop(id, c.ok() ? DropReason::NoState : c.err_reason);
        return false;
    }
    *out = *a;
    return true;
}
}  // namespace

#define WDB_HW_ADDR(NAME, KHR, TABFN, TABFN_KHR, RET, INFO, FIX)                                                                     \
    VKAPI_ATTR RET VKAPI_CALL hw_##NAME(VkDevice device, const INFO* pInfo) {                                                          \
        return guard_ret<RET>(#NAME, RET{0}, [&]() -> RET {                                                                             \
            MDev* md = md_of_device(device);                                                                                          \
            INFO a;                                                                                                                   \
            if (!md || !pInfo || !unwrap_info_a(pInfo, FIX, #NAME, kCmd_##NAME, &a)) return RET{0};                                  \
            auto fn = KHR ? (md->tab[0]->TABFN_KHR ? md->tab[0]->TABFN_KHR : md->tab[0]->TABFN)                                      \
                          : (md->tab[0]->TABFN ? md->tab[0]->TABFN : md->tab[0]->TABFN_KHR);                                         \
            return fn ? fn(md->dev[0], &a) : RET{0};                                                                                  \
        });                                                                                                                           \
    }
WDB_HW_ADDR(vkGetBufferDeviceAddress, false, GetBufferDeviceAddress, GetBufferDeviceAddressKHR, VkDeviceAddress, VkBufferDeviceAddressInfo, fix_VkBufferDeviceAddressInfo)
WDB_HW_ADDR(vkGetBufferDeviceAddressKHR, true, GetBufferDeviceAddress, GetBufferDeviceAddressKHR, VkDeviceAddress, VkBufferDeviceAddressInfo, fix_VkBufferDeviceAddressInfo)
WDB_HW_ADDR(vkGetBufferOpaqueCaptureAddress, false, GetBufferOpaqueCaptureAddress, GetBufferOpaqueCaptureAddressKHR, uint64_t, VkBufferDeviceAddressInfo, fix_VkBufferDeviceAddressInfo)
WDB_HW_ADDR(vkGetBufferOpaqueCaptureAddressKHR, true, GetBufferOpaqueCaptureAddress, GetBufferOpaqueCaptureAddressKHR, uint64_t, VkBufferDeviceAddressInfo, fix_VkBufferDeviceAddressInfo)
WDB_HW_ADDR(vkGetDeviceMemoryOpaqueCaptureAddress, false, GetDeviceMemoryOpaqueCaptureAddress, GetDeviceMemoryOpaqueCaptureAddressKHR, uint64_t, VkDeviceMemoryOpaqueCaptureAddressInfo, fix_VkDeviceMemoryOpaqueCaptureAddressInfo)
WDB_HW_ADDR(vkGetDeviceMemoryOpaqueCaptureAddressKHR, true, GetDeviceMemoryOpaqueCaptureAddress, GetDeviceMemoryOpaqueCaptureAddressKHR, uint64_t, VkDeviceMemoryOpaqueCaptureAddressInfo, fix_VkDeviceMemoryOpaqueCaptureAddressInfo)
#undef WDB_HW_ADDR

// ---- memory requirements (A's) ----------------------------------------------------------------------------------------------
// Both devices were asserted equal at creation (MIRROR_ASSERT); the application gets A's answer.

// Chaos exec (H4, 3.4): under a pair B is asked too and the answer is merged (size and alignment the maximum, dedicated OR, type bits
// restricted to A types whose mapped B type B allows), so the application's layout is valid on both devices.
VKAPI_ATTR void VKAPI_CALL hw_vkGetBufferMemoryRequirements(VkDevice device, VkBuffer buffer, VkMemoryRequirements* out) {
    guard_void("vkGetBufferMemoryRequirements", [&] {
        MDev* md = md_of_device(device);
        Wrapped* w = checked(buffer);
        if (!md || !w || !out) return;
        md->tab[0]->GetBufferMemoryRequirements(md->dev[0], handle_from<VkBuffer>(w->real[0]), out);
        if (md->hetero && (w->mask & kMaskB) && b_live(md)) {
            VkMemoryRequirements b{};
            {
                const BSanctioned bs;  // gated: in flight
                dtab(md, 1)->GetBufferMemoryRequirements(md->dev[1], handle_from<VkBuffer>(w->real[1]), &b);
            }
            merge_into(*md, "buffer", w, out, nullptr, b, nullptr);
        }
    });
}
VKAPI_ATTR void VKAPI_CALL hw_vkGetImageMemoryRequirements(VkDevice device, VkImage image, VkMemoryRequirements* out) {
    guard_void("vkGetImageMemoryRequirements", [&] {
        MDev* md = md_of_device(device);
        Wrapped* w = checked(image);
        if (!md || !w || !out) return;
        md->tab[0]->GetImageMemoryRequirements(md->dev[0], handle_from<VkImage>(w->real[0]), out);
        if (md->hetero && (w->mask & kMaskB) && b_live(md)) {
            VkMemoryRequirements b{};
            {
                const BSanctioned bs;  // gated: in flight
                dtab(md, 1)->GetImageMemoryRequirements(md->dev[1], handle_from<VkImage>(w->real[1]), &b);
            }
            merge_into(*md, "image", w, out, nullptr, b, nullptr);
        }
    });
}

namespace {
VkMemoryDedicatedRequirements* dedicated_of(VkMemoryRequirements2* out) {
    return const_cast<VkMemoryDedicatedRequirements*>(
        reinterpret_cast<const VkMemoryDedicatedRequirements*>(find_chain_node(out->pNext, VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS)));
}
template <class Info, class Fix, class Fn>
void reqs2(VkDevice device, const Info* info, VkMemoryRequirements2* out, Fix fix, const char* name, uint32_t id, Fn pick) {
    MDev* md = md_of_device(device);
    if (!md || !info || !out) return;
    ArenaScope arena;
    UnwrapCtx c(name, id);
    const Info* a = fix_ptr(info, 0, c, fix);
    if (!c.ok() || !a) {
        count_drop(id, c.ok() ? DropReason::NoState : c.err_reason);
        return;
    }
    if (auto fn = pick(md->tab[0])) fn(md->dev[0], a, out);
    if (!md->hetero || !b_live(md)) return;
    UnwrapCtx cb(name, id);
    const Info* b = fix_ptr(info, 1, cb, fix);
    auto fnb = pick(dtab(md, 1));
    if (!cb.ok() || !b || cb.missing || !fnb) return;  // the resource is not on B
    VkMemoryDedicatedRequirements bd{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS, nullptr, VK_FALSE, VK_FALSE};
    VkMemoryDedicatedRequirements* ad = dedicated_of(out);
    VkMemoryRequirements2 bo{VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2, ad ? &bd : nullptr, {}};
    {
        const BSanctioned bs;  // gated: in flight
        fnb(md->dev[1], b, &bo);
    }
    const bool image = std::is_same<Info, VkImageMemoryRequirementsInfo2>::value;
    const void* key = nullptr;
    if constexpr (std::is_same<Info, VkImageMemoryRequirementsInfo2>::value) key = info->image ? as_wrapped(info->image) : nullptr;
    else key = info->buffer ? as_wrapped(info->buffer) : nullptr;
    merge_into(*md, image ? "image" : "buffer", key, &out->memoryRequirements, ad, bo.memoryRequirements, ad ? &bd : nullptr);
}
}  // namespace

#define WDB_HW_REQ2(NAME, INFO, FIX, TABFN)                                                                                         \
    VKAPI_ATTR void VKAPI_CALL hw_##NAME(VkDevice device, const INFO* pInfo, VkMemoryRequirements2* pOut) {                           \
        guard_void(#NAME, [&] {                                                                                                         \
            reqs2(device, pInfo, pOut, FIX, #NAME, kCmd_##NAME, [](const VkuDeviceDispatchTable* t) { return t->TABFN; });             \
        });                                                                                                                           \
    }
WDB_HW_REQ2(vkGetBufferMemoryRequirements2, VkBufferMemoryRequirementsInfo2, fix_VkBufferMemoryRequirementsInfo2, GetBufferMemoryRequirements2)
WDB_HW_REQ2(vkGetBufferMemoryRequirements2KHR, VkBufferMemoryRequirementsInfo2, fix_VkBufferMemoryRequirementsInfo2, GetBufferMemoryRequirements2KHR)
WDB_HW_REQ2(vkGetImageMemoryRequirements2, VkImageMemoryRequirementsInfo2, fix_VkImageMemoryRequirementsInfo2, GetImageMemoryRequirements2)
WDB_HW_REQ2(vkGetImageMemoryRequirements2KHR, VkImageMemoryRequirementsInfo2, fix_VkImageMemoryRequirementsInfo2, GetImageMemoryRequirements2KHR)
#undef WDB_HW_REQ2

namespace {
// vkGetDevice{Buffer,Image}MemoryRequirements: the info holds a create info whose chain is rebuilt for A.
template <class Info, class CI, class Pick>
void dev_reqs(VkDevice device, const Info* info, VkMemoryRequirements2* out, const char* name, uint32_t id, Pick pick) {
    MDev* md = md_of_device(device);
    if (!md || !info || !info->pCreateInfo || !out) return;
    ArenaScope arena;
    UnwrapCtx c(name, id);
    Info a = *info;
    a.pCreateInfo = per_device_ci(reinterpret_cast<const CI*>(info->pCreateInfo), 0, c);
    if (!c.ok() || !a.pCreateInfo) {
        count_drop(id, c.ok() ? DropReason::OutOfMemory : c.err_reason);
        return;
    }
    if (auto fn = pick(md->tab[0])) fn(md->dev[0], &a, out);
    if (!md->hetero || !b_live(md)) return;
    // chaos exec (3.4, III7b): B's answer for the create info B's real create would get (b_create_info); without B's entry point, a
    // temporary B object from it, queried and destroyed at once (no memory)
    UnwrapCtx cb(name, id);
    Info b = *info;
    b.pCreateInfo = b_create_info(*md, per_device_ci(reinterpret_cast<const CI*>(info->pCreateInfo), 1, cb), cb);
    if (!cb.ok() || !b.pCreateInfo) return;
    VkMemoryDedicatedRequirements bd{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS, nullptr, VK_FALSE, VK_FALSE};
    VkMemoryDedicatedRequirements* ad = dedicated_of(out);
    VkMemoryRequirements2 bo{VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2, ad ? &bd : nullptr, {}};
    const BSanctioned bs;  // gated: in flight
    if (auto fnb = pick(dtab(md, 1))) {
        fnb(md->dev[1], &b, &bo);
    } else {
        const auto* t = dtab(md, 1);
        if constexpr (std::is_same<CI, VkBufferCreateInfo>::value) {
            VkBuffer h = VK_NULL_HANDLE;
            if (t->CreateBuffer(md->dev[1], b.pCreateInfo, nullptr, &h) < 0 || !h) return;
            t->GetBufferMemoryRequirements(md->dev[1], h, &bo.memoryRequirements);
            t->DestroyBuffer(md->dev[1], h, nullptr);
        } else {
            VkImage h = VK_NULL_HANDLE;
            if (t->CreateImage(md->dev[1], b.pCreateInfo, nullptr, &h) < 0 || !h) return;
            t->GetImageMemoryRequirements(md->dev[1], h, &bo.memoryRequirements);
            t->DestroyImage(md->dev[1], h, nullptr);
        }
        ad = nullptr;  // the 1.0 query has no dedicated answer: A's stands
    }
    merge_into(*md, std::is_same<CI, VkBufferCreateInfo>::value ? "device_buffer" : "device_image", nullptr, &out->memoryRequirements, ad, bo.memoryRequirements,
               ad ? &bd : nullptr);
}
}  // namespace

#define WDB_HW_DEVREQ(NAME, INFO, CI, TABFN)                                                                                        \
    VKAPI_ATTR void VKAPI_CALL hw_##NAME(VkDevice device, const INFO* pInfo, VkMemoryRequirements2* pOut) {                           \
        guard_void(#NAME, [&] {                                                                                                         \
            dev_reqs<INFO, CI>(device, pInfo, pOut, #NAME, kCmd_##NAME, [](const VkuDeviceDispatchTable* t) { return t->TABFN; });      \
        });                                                                                                                           \
    }
WDB_HW_DEVREQ(vkGetDeviceBufferMemoryRequirements, VkDeviceBufferMemoryRequirements, VkBufferCreateInfo, GetDeviceBufferMemoryRequirements)
WDB_HW_DEVREQ(vkGetDeviceBufferMemoryRequirementsKHR, VkDeviceBufferMemoryRequirements, VkBufferCreateInfo, GetDeviceBufferMemoryRequirementsKHR)
WDB_HW_DEVREQ(vkGetDeviceImageMemoryRequirements, VkDeviceImageMemoryRequirements, VkImageCreateInfo, GetDeviceImageMemoryRequirements)
WDB_HW_DEVREQ(vkGetDeviceImageMemoryRequirementsKHR, VkDeviceImageMemoryRequirements, VkImageCreateInfo, GetDeviceImageMemoryRequirementsKHR)
#undef WDB_HW_DEVREQ

// ---- external memory fds, fault info (A only) ------------------------------------------------------------------------------

VKAPI_ATTR VkResult VKAPI_CALL hw_vkGetMemoryFdKHR(VkDevice device, const VkMemoryGetFdInfoKHR* info, int* fd) {
    return guard_ret<VkResult>("vkGetMemoryFdKHR", VK_ERROR_OUT_OF_HOST_MEMORY, [&]() -> VkResult {
        MDev* md = md_of_device(device);
        if (!md || !info) return VK_ERROR_UNKNOWN;
        ArenaScope arena;
        UnwrapCtx c("vkGetMemoryFdKHR", kCmd_vkGetMemoryFdKHR);
        const VkMemoryGetFdInfoKHR* a = fix_ptr(info, 0, c, fix_VkMemoryGetFdInfoKHR);
        if (!c.ok()) return c.err;
        return md->tab[0]->GetMemoryFdKHR ? md->tab[0]->GetMemoryFdKHR(md->dev[0], a, fd) : VK_ERROR_EXTENSION_NOT_PRESENT;
    });
}
VKAPI_ATTR VkResult VKAPI_CALL hw_vkGetMemoryFdPropertiesKHR(VkDevice device, VkExternalMemoryHandleTypeFlagBits type, int fd, VkMemoryFdPropertiesKHR* p) {
    return guard_ret<VkResult>("vkGetMemoryFdPropertiesKHR", VK_ERROR_OUT_OF_HOST_MEMORY, [&]() -> VkResult {
        MDev* md = md_of_device(device);
        if (!md) return VK_ERROR_UNKNOWN;
        return md->tab[0]->GetMemoryFdPropertiesKHR ? md->tab[0]->GetMemoryFdPropertiesKHR(md->dev[0], type, fd, p) : VK_ERROR_EXTENSION_NOT_PRESENT;
    });
}
VKAPI_ATTR VkResult VKAPI_CALL hw_vkGetDeviceFaultInfoEXT(VkDevice device, VkDeviceFaultCountsEXT* counts, VkDeviceFaultInfoEXT* info) {
    return guard_ret<VkResult>("vkGetDeviceFaultInfoEXT", VK_ERROR_OUT_OF_HOST_MEMORY, [&]() -> VkResult {
        MDev* md = md_of_device(device);
        if (!md) return VK_ERROR_UNKNOWN;
        return md->tab[0]->GetDeviceFaultInfoEXT ? md->tab[0]->GetDeviceFaultInfoEXT(md->dev[0], counts, info) : VK_ERROR_EXTENSION_NOT_PRESENT;
    });
}

}  // namespace wdb::mirror

