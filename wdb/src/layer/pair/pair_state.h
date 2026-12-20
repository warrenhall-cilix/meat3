// Pair mode, per-instance and per-device state (design 9.1 pair_state.h). Handles are the application's own (no wrapping): every
// table is keyed by a raw handle, has a create hook that overwrites the whole entry and a destroy hook that erases it before the
// driver call (PMR-16), so a handle the driver reuses never inherits an old entry.
//
// The record path (every intercepted vkCmd*) takes no lock: the command buffer's state is found through mirror::CbMap (a thread-local
// cache, a shard lock only on a miss), buffers / images / pipelines / query pools through LfMap (pair_lfmap.h, lock-free reads), and
// the timing sums go into the recording thread's own slot (TStat).
#pragma once

#include <vulkan/vulkan.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "layer/dispatch.h"
#include "layer/mirror/cbmap.h"
#include "layer/pair/pair_cfother.h"
#include "layer/pair/pair_lfmap.h"
#include "layer/pair/pair_logic.h"
#include "layer/pair/pair_pscope.h"
#include "layer/pair/pair_cscope.h"
#include "layer/pair/pair_sync.h"
#include "layer/pair/pair_test_frame.h"
#include "layer/pair/pair_wset.h"
#include "layer/pair/vk_wdb_pair.h"

namespace wdb::pair {

// Diagnostics (pair_diag.cpp, WDB_PAIR_DIAG_*; all off by default). What one command buffer's recording showed, kept only when
// WDB_PAIR_DIAG_LISTS=1: the pipelines bound, the descriptor sets bound with each writing pipeline, readback destinations, buffers
// seen through push descriptors / push constants (device addresses), debug labels.
struct CbDiag {
    std::vector<uint64_t> pipes;                       // distinct pipelines bound (first 32)
    struct WSet {
        uint64_t pipe = 0, set = 0;  // a buffer-writing pipeline and a descriptor set bound with it at a draw / dispatch
        uint32_t idx = 0;            // the set index it was bound at
    };
    std::vector<WSet> wsets;                           // distinct (first 64)
    std::vector<std::pair<uint64_t, uint64_t>> readbacks;  // (buffer, bytes) of transfers into host-visible memory
    std::vector<uint64_t> push_bufs, bda_bufs;         // storage buffers in push descriptors; buffers whose address was in push constants
    std::string label;                                 // the first debug-utils label begun in it
    uint64_t sets[2][8] = {};                          // the sets bound now, per bind point (graphics, compute), indexes 0-7
    uint64_t cur_pipe[2] = {};                         // the pipeline bound now, per bind point
    bool cur_w[2] = {};                                // ... and whether it may write a buffer
    void clear() {
        pipes.clear();
        wsets.clear();
        readbacks.clear();
        push_bufs.clear();
        bda_bufs.clear();
        label.clear();
        for (auto& b : sets)
            for (uint64_t& v : b) v = 0;
        cur_pipe[0] = cur_pipe[1] = 0;
        cur_w[0] = cur_w[1] = false;
    }
};

// Round 19 (M19-PIPE-OWNER.md, pair_pipeown.h; only allocated while PDev::po exists: WDB_PAIR_PIPE_OWNER used, WDB_PAIR_DIAG_PIPES or
// WDB_PAIR_DIAG_SPV): the buffer-writing pipelines bound in this recording, each with the draws / dispatches recorded while it was bound,
// and whether the knob forced it OWNER (pipes bit kPipeOwnF at bind time). The entry bound now per bind point (graphics, compute).
struct PoCb {
    struct E {
        uint64_t pipe = 0;
        uint32_t draws = 0, disp = 0, ind = 0;  // ind: of them indirect (arguments read from a buffer on the GPU)
        bool forced = false;
    };
    std::vector<E> e;       // first 64 distinct (later ones counted in `over`)
    int cur[2] = {-1, -1};  // index into e, -1: none / not a writer
    uint32_t over = 0;
    std::vector<uint64_t> img;  // WDB_PAIR_DIAG_PIPES under WDB_PAIR_IMG_BOTH=all: every graphics / compute pipeline bound (first 1024 distinct)
    uint32_t img_over = 0;      // ... distinct ones beyond that (counted per bind: a pipeline bound again counts again)
    void clear() {
        e.clear();
        img.clear();
        img_over = 0;
        cur[0] = cur[1] = -1;
        over = 0;
    }
};

// A draw (dispatch false) or dispatch recorded: counted for the buffer-writing pipeline bound at its bind point (round 19; no lock)
inline void po_work(PoCb* q, bool dispatch, bool indirect) {
    if (!q) return;
    const int i = q->cur[dispatch ? 1 : 0];
    if (i < 0) return;
    PoCb::E& e = q->e[static_cast<size_t>(i)];
    if (dispatch) ++e.disp;
    else ++e.draws;
    if (indirect) ++e.ind;
}
// round 19: whether an intercepted vkCmd* name reads its arguments from a buffer (DrawIndirect*, DispatchIndirect, ...IndirectCount*)
constexpr bool po_indirect(std::string_view name) { return name.find("Indirect") != std::string_view::npos; }

// Round 10 (WDB_PAIR_SPLIT=1): what the driver said about one recording (vkGetCommandBufferPairInfoWDB after vkEndCommandBuffer).
struct SplitRb {
    bool valid = false;  // read after this recording's vkEndCommandBuffer (false: not read, or the call failed)
    bool split = false;
    uint32_t reason = 0, owner_work = 0, both_work = 0, owner_writes = 0, forced_both = 0;
};

// One application command buffer. Written only by the thread recording it (the application synchronises a command buffer and its
// pool); read at submit, after vkEndCommandBuffer.
struct PCb {
    VkCommandPool pool = VK_NULL_HANDLE;
    bool secondary = false;
    uint32_t flags = 0;      // kPc* (pair_logic.h), reset at begin / reset
    uint32_t rdepth = 0;     // render scopes open (BeginRendering / BeginRenderPass)
    VkCommandBufferUsageFlags begin_flags = 0;
    // The transfer twin (design 4.1, ruling 73.4): a command buffer of the application's pool and level, allocated at the first
    // twin-class command of the first recording that has one and kept until the application frees its command buffer (or the pool
    // goes), so a warm game allocates nothing. Begun lazily in each recording, ended at the application's vkEndCommandBuffer.
    VkCommandBuffer twin = VK_NULL_HANDLE;
    bool twin_live = false;   // begun in the current recording
    bool twin_bad = false;    // allocation / begin / end failed in the current recording
    bool twin_rp = false;     // a legacy render pass replayed empty is open in the twin
    uint32_t twin_cmds = 0;   // commands recorded into the twin in the current recording
    // diagnostics (only written when a WDB_PAIR_DIAG_* knob is on): a signature of the pipelines bound (GPU time per list), draws,
    // dispatches, the bind points used (1 graphics, 2 compute), and the LISTS record. ndisp / ndraw are also counted under
    // WDB_PAIR_CONFLICT=owner_big / owner_small (ruling 89d: dispatches always, draws with WDB_PAIR_BIG_DRAWS > 0; BigRule)
    uint64_t dsig = 0;
    uint32_t ndraw = 0, ndisp = 0, npipe = 0;
    uint8_t bpm = 0;
    // round 5 (ruling 93b): acceleration-structure work recorded (always counted, secondaries' added at vkCmdExecuteCommands): geometry
    // infos built (mode BUILD) and updated (mode UPDATE), build commands (direct / indirect), copies (structure to structure, to memory,
    // from memory), property writes (vkCmdWriteAccelerationStructuresPropertiesKHR), trace-rays commands
    uint32_t as_build = 0, as_update = 0, as_cmds = 0, as_indirect = 0, as_copy = 0, as_copy_mem = 0, as_props = 0, ntrace = 0;
    // round 6 (M5-REVIEW F3, F4, F9): copies in mode COMPACT, compacted-size property writes, structure / scratch / serialization writes
    // into host-visible memory (they set kPcAccelHv), serializations into host-visible memory, addresses the layer could not map
    uint32_t as_compact = 0, as_props_compact = 0, as_hv = 0, as_ser_hv = 0, as_addr_unknown = 0;
    // P4-DIAG G (ghost mode only, WDB_PAIR_DRY=3): this recording's timestamp writes and resets of timestamp pools, in order, so that card
    // A can replay them when the list is otherwise dropped (pair_submit.cpp ghost_route). tsn_bad: something the note cannot represent
    // (more than kTsNoteCap entries, a timestamp inside a render scope, a stage above 32 bits, a secondary with timestamps, a secondary
    // command buffer). tsstub: the layer-owned replay command buffer, allocated from the application's pool at the end of the first such
    // recording and freed with the application's command buffer (as the twin); tsstub_ok: it holds this recording's notes.
    struct TsNote {
        VkQueryPool pool = VK_NULL_HANDLE;
        uint32_t first = 0, n = 0;  // a reset of [first, first + n); a write: n == 0, first the slot
        uint32_t stage = 0;         // a write: VkPipelineStageFlagBits
    };
    static constexpr uint32_t kTsNoteCap = 64;
    std::vector<TsNote> tsn;
    bool tsn_bad = false;
    VkCommandBuffer tsstub = VK_NULL_HANDLE;
    bool tsstub_ok = false;
    bool tsstub_skipped = false;  // the stub was not built: the recording can never be stubbed (pair_logic.h ghost_stub_possible)
    std::unique_ptr<CbDiag> dg;
    std::unique_ptr<std::array<uint64_t, 16>> dpipes;  // P4-DIAG H: the first 16 pipeline handles bound (only with GPUTIME diagnostics and pipeline hashing on)
    std::unique_ptr<PoCb> po;  // round 19 (WDB_PAIR_PIPE_OWNER / WDB_PAIR_DIAG_PIPES / _SPV only)
    std::unique_ptr<WsetCb> ws;  // WDB_PAIR_DIAG_WSET only (pair_wset.h)
    // Stage 0 (SUBLIST-DESIGN.md 4.1; only written under WDB_PAIR_SEGMODEL / WDB_PAIR_DIAG_SEGTIME): the class model of this recording, the
    // pipeline bound per bind point (graphics, compute, ray tracing: its pipes bits, 0 = none or unknown), transform feedback begun, the
    // application's conditional rendering and active queries (depth), whether the open render scope may take a timestamp (dynamic
    // rendering without multiview), and SEGTIME's stamps (pair_diag.cpp: chunks of the layer's stamp pool, the span key each stamp ends)
    SegState seg;
    uint32_t seg_pipe[3] = {0, 0, 0};
    bool seg_xfb = false, seg_rp_nostamp = false;
    uint32_t seg_cond = 0, seg_qdepth = 0;
    bool seg_stamping = false;     // SEGTIME stamps this recording (a primary, DRY, the pool had room)
    bool seg_closed = false;       // the end stamp was written (vkEndCommandBuffer)
    uint32_t seg_unstamped = 0;    // span changes where no stamp could be written (a legacy render pass, multiview, no room)
    std::vector<uint32_t> seg_chunks;  // chunk indices (pair_diag.cpp kSegChunk stamps each)
    std::vector<uint8_t> seg_keys;     // per stamp after the first: the span key it ends
    uint32_t seg_n = 0;                // stamps written
    // Round 10 (sub-list stage 1, WDB_PAIR_SPLIT=1): the non-pipeline class set in the driver now (VK_PAIR_CLASS_*: BOTH at begin, as the
    // driver's), class calls made in this recording, and the driver's answer after vkEndCommandBuffer
    uint32_t split_cls = 0, split_calls = 0;
    SplitRb split_rb;
    // Round 11 (only while PDev::track_q: WDB_PAIR_SPLIT active or WDB_PAIR_XWAIT): the query pools and events this recording names, each
    // once with its uses ORed (kUse*; secondaries' merged at vkCmdExecuteCommands). R11-F1 (pools, pair_logic.h qp_blocks_split) and
    // REVIEW10B R10B-L4 (GPU waits whose writer can be card B). Its own host-visible image writes and transform feedback (R10B-L3: hv_img,
    // xfb_hv, counted under WDB_PAIR_XWAIT).
    std::vector<std::pair<uint64_t, uint8_t>> qps, evs;
    uint32_t hv_img = 0, xfb_hv = 0;
    // Round 14 (M14-GPUWAIT.md; always counted, secondaries' added at vkCmdExecuteCommands): commands that wrote host-visible memory
    // (every kPcHvDst: transfers, image-to-buffer and query-result copies into host-visible buffers or images, unknown destinations) and,
    // of them, query-result copies with VK_QUERY_RESULT_WAIT_BIT into a READBACK-class buffer (kBufHvRb). A list whose every host-visible
    // write is such a copy is what WDB_PAIR_GPUWAIT_B may move to card B (pair_logic.h gw_to_b).
    uint32_t hv_side = 0, gw_rb = 0;
    // Round 16 (WDB_PAIR_CF_OTHER=twinhv only): copies into host-visible buffers put into the twin / not (pair_cfother.h cf_hv_to_twin)
    uint32_t cfo_hv_in = 0, cfo_hv_out = 0;
    // WDB_PAIR_IMG_BOTH (SN2-IMAGE-STATE-PLAN.md P2; only written with the knob): this recording wrote a swapchain image (a render scope with a
    // swapchain view, a transfer into one; secondaries' ORed in at vkCmdExecuteCommands); pair_EndCommandBuffer then drops kPcImgW (img_flag)
    bool swap_w = false;
    // WDB_PAIR_IMG_OWNER (P3; only written while PDev::img_demote): which kinds of pipelines this recording bound, pipeline-less image writes
    ImgDem img;
    void reset_recording() {
        dsig = 0;
        ndraw = ndisp = npipe = 0;
        as_build = as_update = as_cmds = as_indirect = as_copy = as_copy_mem = as_props = ntrace = 0;
        as_compact = as_props_compact = as_hv = as_ser_hv = as_addr_unknown = 0;
        bpm = 0;
        if (dg) dg->clear();
        if (po) po->clear();
        if (ws) ws->clear();
        seg.reset();
        seg_pipe[0] = seg_pipe[1] = seg_pipe[2] = 0;
        seg_xfb = seg_rp_nostamp = false;
        seg_cond = seg_qdepth = 0;
        seg_stamping = seg_closed = false;
        seg_unstamped = 0;
        seg_keys.clear();
        seg_n = 0;  // (seg_chunks are released by pair_diag.cpp diag_seg_release before a new recording)
        split_cls = split_calls = 0;
        split_rb = SplitRb{};
        qps.clear();
        evs.clear();
        hv_img = xfb_hv = 0;
        hv_side = gw_rb = 0;
        cfo_hv_in = cfo_hv_out = 0;
        swap_w = false;
        img = ImgDem{};
        flags = 0;
        rdepth = 0;
        begin_flags = 0;
        twin_live = false;
        twin_bad = false;
        twin_rp = false;
        twin_cmds = 0;
        tsn.clear();
        tsn_bad = false;
        tsstub_ok = false;
        tsstub_skipped = false;
    }
};

// LfMap value bits (bit 0 always set: "known").
inline constexpr uint32_t kBufKnown = 1, kBufBound = 2, kBufHv = 4, kBufStorage = 8, kBufHvStorage = 16;
// Round 14: bound to HOST_VISIBLE | HOST_CACHED memory that is not DEVICE_LOCAL: the pair driver's shared system memory of the readback
// kind (vkd3d-proton's READBACK heap; INTERFACE.md 3: one object both cards and the processor see); no GPU reads it in Direct3D 12
inline constexpr uint32_t kBufHvRb = 32;
inline constexpr uint32_t kImgKnown = 1, kImgBound = 2, kImgHv = 4, kImgSwap = 8;
inline constexpr uint32_t kImgHvLive = 16;  // round 12: counted in PDev::hv_img_live (bound to host-visible memory)
// kPipeWrites: what the PLACEMENT reads (a list binding it is a buffer writer); kPipeClassW (stage 0): what the per-command class model
// reads (pair_logic.h cmd_class). They differ only for ray-tracing pipelines (kPipeRt): reflected since stage 0 for the class model, but
// placed as buffer writers (as every ray-tracing pipeline was before, unreflected) unless WDB_PAIR_RT_REFLECT=1.
inline constexpr uint32_t kPipeKnown = 1, kPipeWrites = 2, kPipeRt = 4, kPipeClassW = 8;
inline constexpr uint32_t kPipeAddr = 16;  // round 8 (row 12): a stage may store through a buffer device address (or cannot be reflected)
inline constexpr uint32_t kPipeOwnF = 32;  // round 19: WDB_PAIR_PIPE_OWNER handed this pipeline OWNER (it would have been BOTH)
inline constexpr uint32_t kPipeImgOwn = 64;  // WDB_PAIR_IMG_OWNER (P3): this pipeline's hash is in the demotion list (its bind does not set kPcImgW)
// round 8 (row 12): Tables::mem's flags also carry this bit for host-visible memory allocated with VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT
inline constexpr uint32_t kMemHvBda = 1u << 31;
inline constexpr uint32_t kQpKnown = 1, kQpTs = 2;  // (round 11: kQpWhole, kQpSplit and the seen frame: pair_logic.h; kQpWb below)
// Round 11 (R10B-L4, WDB_PAIR_XWAIT): a list placed on card B or on both cards in a frame wrote this pool / set or reset this event
inline constexpr uint32_t kQpWb = 16;
inline constexpr uint32_t kEvKnown = 1, kEvWb = 2;
// Round 11: what a recording does with a query pool / an event (PCb::qps / evs)
inline constexpr uint8_t kUseW = 1;      // pool: reset, begin, end, timestamp; event: set / reset
inline constexpr uint8_t kUseR = 2;      // pool: a query-result copy
inline constexpr uint8_t kUseWait = 4;   // pool: a query-result copy with WAIT; event: vkCmdWaitEvents*
inline constexpr uint8_t kUseBoth = 8;   // pool: a BOTH-class write in any list (vkCmdWriteAccelerationStructuresPropertiesKHR)
// Round 11 (R10B-L3, WDB_PAIR_XWAIT): image views of an image in host-visible memory; framebuffers with such an attachment
inline constexpr uint32_t kIvKnown = 1, kIvHv = 2;
inline constexpr uint32_t kFbKnown = 1, kFbHv = 2;
// WDB_PAIR_IMG_BOTH: a view of a swapchain image (kImgSwap); a framebuffer with such an attachment
inline constexpr uint32_t kIvSwap = 4, kFbSwap = 4;
inline constexpr uint32_t kDsHvImg = 4;  // a descriptor set holds a storage-image descriptor of a host-visible image
inline constexpr uint32_t kDsKnown = 1, kDsHv = 2;  // descriptor sets: a storage (texel) buffer descriptor in host-visible memory (M1R-11)
inline constexpr uint32_t kBvKnown = 1, kBvHv = 2;  // buffer views: of a buffer in host-visible memory (or an unknown / unbound one)
inline constexpr uint32_t kAsKnown = 1, kAsHv = 2;  // round 6 (F4): acceleration structures: its buffer is in host-visible memory (or unknown / unbound)
// One entry of a descriptor update template (vkUpdateDescriptorSetWithTemplate reads its data through them).
struct TplEntry {
    VkDescriptorType type = VK_DESCRIPTOR_TYPE_SAMPLER;
    uint32_t count = 0;
    size_t offset = 0, stride = 0;
    uint32_t binding = 0, arr = 0;  // WDB_PAIR_DIAG_WSET: dstBinding, dstArrayElement
};

struct Tables {
    // writers (create / destroy / allocate / free hooks); never taken on the record path. Round 15: counted (PAIR_STATS tmu / tmu_cont)
    mutable CountedMutex mu;
    mirror::CbMap<PCb> cbs;                                                          // lookups (record path, submit)
    std::unordered_map<VkCommandBuffer, std::unique_ptr<PCb>> cb_own;                 // ownership, under mu
    std::unordered_map<VkCommandPool, std::unordered_set<VkCommandBuffer>> pools;     // vkDestroyCommandPool frees its cbs; under mu
    std::unordered_map<VkDeviceMemory, uint32_t> mem;                                 // VkMemoryPropertyFlags; under mu
    std::unordered_map<VkShaderModule, bool> modules;                                 // may write a buffer; under mu
    std::unordered_set<VkShaderModule> modules_addr;                                  // round 8: may store through an address; under mu
    std::unordered_map<VkSwapchainKHR, std::vector<VkImage>> swapchains;              // under mu
    SnapMap<std::vector<TplEntry>> templates;  // descriptor update templates (round 15: immutable snapshots, read without a lock)
    LfMap bufs, images, pipes, qpools, dsets, bviews;
    LfMap events, iviews, fbs;  // round 11 (R10B-L3 / L4, WDB_PAIR_XWAIT only)
    // round 6 (F4 / F9): acceleration structures (kAs*), and buffer device addresses (vkGetBufferDeviceAddress*: start -> (end, buffer))
    // with each buffer's size (vkCreateBuffer) and its address (for the destroy); only while ray tracing is shown; under amu (round 15:
    // counted, PAIR_STATS amu / amu_cont: addr_class takes it on the record path of acceleration-structure commands)
    LfMap accels;
    mutable CountedMutex amu;
    std::map<uint64_t, std::pair<uint64_t, uint64_t>> addrs;
    std::unordered_map<uint64_t, uint64_t> buf_size, buf_addr;
};

// Per-thread record-path sums (one slot per recording thread and device; written only by that thread, read by the stats line).
struct TStat {
    std::atomic<uint64_t> hook_ticks{0}, twin_ticks{0}, hooks{0}, twin_calls{0};
    // WDB_PAIR_DIAG_SUBMIT: time inside the driver's vkQueueSubmit* on this thread (ticks), calls, the longest call, calls over 1 / 5 ms
    std::atomic<uint64_t> drv_ticks{0}, drv_calls{0}, drv_max{0}, drv_1ms{0}, drv_5ms{0};
    uint64_t tid = 0;   // the layer's thread id (pair_sync.cpp thread_id)
    char name[16] = {};  // the thread's name at its first hook
    uint64_t last_ticks = 0, last_calls = 0, last_1ms = 0, last_5ms = 0;  // the previous PAIR_DIAG_SUBMIT line's values (under ts_mu)
    // Round 15 (M15-LOCKS.md; always counted, PAIR_STATS): descriptor-update calls (vkUpdateDescriptorSets, vkUpdateDescriptorSetWithTemplate
    // (KHR)), how many of them took a lock / found one held by another thread; template reads (update and push-descriptor template hooks);
    // descriptor-set allocations (vkAllocateDescriptorSets calls) and how many of them took / found contended a lock
    std::atomic<uint64_t> dsu{0}, dsu_lock{0}, dsu_cont{0}, tpl{0}, dsa{0}, dsa_lock{0}, dsa_cont{0};
};
// One owner-thread increment of a TStat counter (no read-modify-write: only the owning thread writes it).
inline void tbump(std::atomic<uint64_t>& a, uint64_t n = 1) { a.store(a.load(std::memory_order_relaxed) + n, std::memory_order_relaxed); }
struct Diag;     // pair_diag.cpp
struct PaceDev;  // pair_pace.cpp (round 16)
struct PipeOwn;  // pair_pipeown.cpp (round 19)
// Round 16 (M16-PACE.md): WDB_PAIR_PACE (0 = off), WDB_PAIR_PACE_MAX_US, WDB_PAIR_PACE_AT=present|release, WDB_PAIR_PACE_GOV
struct PaceKnobs {
    uint32_t pct = 0, max_us = 6000;
    bool at_release = false, gov = true;
};

struct Counters {
    std::atomic<uint64_t> submits{0}, app_batches{0}, a_path_submits{0}, splits{0}, split_lines{0}, submit_errors{0};
    // round 15 (M15-LOCKS.md): SyncState::mu taken by the submit path and the semaphore hooks (counter reads, host waits, present), and how
    // often another thread held it (PAIR_STATS syn / syn_cont)
    std::atomic<uint64_t> syn{0}, syn_cont{0};
    // driver batches as planned (what a real run sends) and as sent (DRY: every one A, no twin batch)
    std::atomic<uint64_t> batches_a{0}, batches_b{0}, batches_both{0}, batches_empty{0}, batches_wait{0}, batches_twin{0};
    std::atomic<uint64_t> sent_a{0}, sent_b{0}, sent_both{0}, dry_twin_batches{0};
    // command buffers: placements, both-card reasons, conflicts, side effects
    std::atomic<uint64_t> cbs{0}, cat[static_cast<size_t>(Cat::kCount)]{};
    std::atomic<uint64_t> why_loading{0}, why_exec{0}, why_bufw_bind{0}, why_bufw_dst{0}, why_bufw_xfb{0}, why_twin_bad{0}, why_ts_both{0};
    std::atomic<uint64_t> why_cf_hvdst{0}, why_loading_side{0};  // ruling 81c: readback-only conflicts on both; 81b: side effects in Loading
    std::atomic<uint64_t> cf_query{0}, cf_event{0}, cf_marker{0}, cf_hvdst{0}, cf_hvstore{0};  // conflicts run on the owner only, by reason
    // conflicts run on BOTH cards, by reason (G1: WDB_PAIR_CONFLICT=all; 81c's readback-only ones under both/all included); why_cf_all:
    // both-card command buffers that are there only because of `all`; cf_event_kept: conflicts kept on the owner under `all` (events)
    std::atomic<uint64_t> cfb_query{0}, cfb_marker{0}, cfb_hvdst{0}, cfb_hvstore{0}, why_cf_all{0}, cf_event_kept{0};
    std::atomic<uint64_t> why_loading_event{0};  // ruling 81b: command buffers with events run on both cards in Loading (counted)
    // ruling 89d (owner_big / owner_small): event-free conflicts by size and by where they ran (Frame only)
    std::atomic<uint64_t> cf_big_owner{0}, cf_big_both{0}, cf_small_owner{0}, cf_small_both{0};
    // spec-4 forms (WDB_PAIR_FORMS, pair_sync.h forms4): batches sent with VkPairBatchInfoWDB: tagged empty (D7), with per-signal scopes;
    // sinks and empty batches the forms removed (planned in the old form, merged away)
    std::atomic<uint64_t> drv_d7{0}, drv_scoped{0}, f4_sinks_gone{0}, f4_empties_gone{0}, f4_sinks_d7{0};
    // driver batches SENT, by kind (ruling 81f): application command buffers, twins, sinks, the application's own empty batches,
    // layer-made wait / signal / fence carriers
    std::atomic<uint64_t> drv_app{0}, drv_twin{0}, drv_sink{0}, drv_appempty{0}, drv_wait{0}, drv_sig{0}, drv_fence{0};
    std::atomic<uint64_t> cbs_side{0}, cbs_ts{0}, bufw_hvs{0};  // bufw_hvs: buffer-writing cbs submitted while a PMR-8 buffer lives
    // twins
    std::atomic<uint64_t> twins_sub{0}, twin_cmds_sub{0}, twins_dropped{0}, twins_alloc{0}, twin_fail{0};
    std::atomic<uint64_t> twin_cmds_rec{0}, twin_rp{0}, twin_waitev{0}, twin_left_hv{0}, twin_left_swap{0}, twin_sec_exec{0};
    // presents
    std::atomic<uint64_t> presents{0}, frames_a{0}, frames_b{0}, present_sent_b{0};
    std::atomic<uint64_t> app_tags{0}, pnext_dropped{0};
    std::atomic<uint64_t> exceptions{0};  // layer exceptions in the submit path (ruling 81d)
    // round 5: acceleration structures and ray tracing (PAIR_ACCEL), per command buffer submitted in a frame (Loading apart):
    //   cb_accel        lists that build / update / copy a structure; accel_both: run on both cards; accel_moved: the round-5 rule moved it
    //                   (without it: owner, twin, conflict or the size rule); accel_side: with a host-visible side effect (written by both);
    //   accel_off       with an event (pair mode stopped: AccelEvent); accel_loading: such lists in Loading (both cards anyway)
    //   as_build / as_update / as_cmds / as_indirect / as_copy / as_copy_mem / as_props: the work in them; cb_trace / trace_cmds: lists
    //   with vkCmdTraceRays*; cb_solo: command buffers placed by WDB_PAIR_ONECARD=solo
    std::atomic<uint64_t> cb_accel{0}, accel_both{0}, accel_moved{0}, accel_side{0}, accel_off{0}, accel_loading{0};
    std::atomic<uint64_t> as_build{0}, as_update{0}, as_cmds{0}, as_indirect{0}, as_copy{0}, as_copy_mem{0}, as_props{0}, cb_trace{0}, trace_cmds{0};
    std::atomic<uint64_t> cb_solo{0};
    // WDB_PAIR_IMG_BOTH (SN2-IMAGE-STATE-PLAN.md): why_imgw: lists Both only because of kPcImgW; img_swap_kept: recordings that wrote a swapchain image
    // (kPcImgW dropped); img_event_kept: lists with kPcImgW and an event (kept on the owner)
    std::atomic<uint64_t> why_imgw{0}, img_swap_kept{0}, img_event_kept{0};
    // WDB_PAIR_IMG_OWNER (P3): img_demoted_binds: binds of demoted pipelines; img_demoted_lists: primary recordings P2 would have flagged that the
    // demotion left unflagged; img_mixed_lists: primary recordings binding demoted and other pipelines (they stay flagged)
    std::atomic<uint64_t> img_demoted_binds{0}, img_demoted_lists{0}, img_mixed_lists{0};
    // img_bare_lists: primary recordings with demoted pipelines only, kept flagged only by a pipeline-less scope or vkCmdClearAttachments; img_own_pipes:
    // pipelines whose hash is in the list; img_over: distinct pipelines a recording bound beyond the diagnostics' per-recording cap (WDB_PAIR_DIAG_PIPES)
    std::atomic<uint64_t> img_bare_lists{0}, img_own_pipes{0}, img_over{0};
    // P4-DIAG G (WDB_PAIR_DRY=3, ghost mode): command buffers dropped (card B's, nothing in them a one-card run needs), kept on A for a side
    // effect or a GPU-side wait, and twin batches meant for card A kept as batches of command buffers on A
    std::atomic<uint64_t> ghost_dropped_cbs{0}, ghost_kept_side{0}, ghost_twin_a{0};
    std::atomic<uint64_t> ghost_ts_stub{0}, ghost_ts_writes{0}, ghost_ts_overflow{0}, ghost_fallback{0}, ghost_ts_nostub{0};  // the replay stubs, their timestamps, the unusable notes; DRY=1-routed batches while ghost was asked
    // round 6 (PAIR_ACCEL): rt_moved: buffer writers the ray-tracing rule moved to both cards (F2); rt_off: ... that stopped pair mode (an
    // event); as_hv: lists with kPcAccelHv (F4 / F9) and as_hv_off: ... that stopped pair mode; as_compact: COMPACT copies; as_props_compact:
    // compacted-size property writes, and as_props_compact_both: ... in lists run on both cards in a frame (F3: one shared slot written by
    // both cards); as_ser_hv: serializations into host-visible memory; as_addr_unknown: scratch / destination addresses the layer could not
    // map to a buffer (not flagged); off_b / off_dropped: application batches sent after a fatal stop to card B / without command buffers (F1)
    std::atomic<uint64_t> rt_moved{0}, rt_off{0}, as_hv{0}, as_hv_off{0}, as_compact{0}, as_props_compact{0}, as_props_compact_both{0}, as_ser_hv{0},
        as_addr_unknown{0}, off_b{0}, off_dropped{0};
    // stage 0 (SUBLIST-DESIGN.md; PAIR_SEGMODEL): the class model summed over the command buffers submitted in a frame (Loading apart), per
    // command kind and class (0 none, 1 owner, 2 both); class changes at work commands (all lists; the conflict lists, the structure lists
    // and the lists run on both cards apart), span-key changes, changes inside a render scope / an active query / conditional rendering;
    // forced (conditional rendering) and undecided (unknown pipeline, secondary) BOTH commands; lists by what they hold; ray-tracing pipelines
    // reflected (and those that may write a buffer; created with a deferred operation: not reflected)
    std::atomic<uint64_t> seg_cbs{0}, seg_cmds[static_cast<size_t>(CKind::kCount)][3]{}, seg_changes{0}, seg_changes_any{0}, seg_key_changes{0},
        seg_in_render{0}, seg_in_query{0}, seg_in_cond{0}, seg_forced{0}, seg_undecided{0}, seg_runs_owner{0}, seg_runs_both{0},
        seg_lists_owner{0}, seg_lists_both{0}, seg_lists_mixed{0}, seg_lists_none{0}, seg_cf_cbs{0}, seg_cf_changes{0}, seg_cf_mixed{0},
        seg_accel_cbs{0}, seg_accel_changes{0}, seg_both_cbs{0}, seg_both_changes{0}, seg_both_mixed{0}, seg_side_both{0}, seg_bufw_owner{0},
        seg_secondary{0}, seg_unstamped{0};
    std::atomic<uint64_t> rt_pipes{0}, rt_pipes_write{0}, rt_deferred{0}, rt_libs{0};
    // PM-2 (WDB_PAIR_XWAIT=1, pair_sync.h xwait_apply)
    std::atomic<uint64_t> xw_marks{0}, xw_flags{0}, xw_sinks{0}, xw_had{0};
    // round 8 (M8-XWAIT.md): row 2's card-B waits on card A's share of another queue's producer (added / already waited), inherited marks,
    // marks from row 12 (a device-address store while host-visible device-address memory lives), records whose signals carry xa; R10-F6:
    // command buffers with a GPU-side wait (vkCmdWaitEvents*, a query-result copy with VK_QUERY_RESULT_WAIT_BIT) by where they ran (both
    // cards in Loading / in a frame, one card); row 12: device-local memory allocated for export (per card on the pair driver: counted)
    std::atomic<uint64_t> xw_xq{0}, xw_xq_dedup{0}, xw_inherit{0}, xw_addr{0}, xw_rec_xa{0};
    std::atomic<uint64_t> gw_both_loading{0}, gw_both_frame{0}, gw_one{0}, mem_export_dl{0};
    // round 10 (PAIR_SUBLIST, WDB_PAIR_SPLIT=1): the Both placements in frames by split_decide's answer; the driver's answers over the
    // command buffers submitted in frames (split or not, by notSplitReason 0-9, the work counts summed); driver batches / command buffers
    // sent with an owner; pipelines handed OWNER / BOTH at creation; class calls (non-pipeline); readbacks made / failed
    std::atomic<uint64_t> sl_why[static_cast<size_t>(SplitWhy::kCount)]{}, sl_drv_split{0}, sl_drv_unsplit{0}, sl_reason[10]{}, sl_owner_work{0},
        sl_both_work{0}, sl_owner_writes{0}, sl_forced_both{0}, sl_owner_batches{0}, sl_owner_cbs{0}, sl_pipe_owner{0}, sl_pipe_both{0}, sl_pipe_imgown{0}, sl_swap_whole{0}, ghost_split_owner{0},
        sl_cls_calls{0}, sl_rb{0}, sl_rb_fail{0}, sl_cbs_frame{0};
    // round 10: lists run WHOLE on both cards in a frame with a GPU-side wait (INTERFACE.md 2.9 rule (1): a WAIT query-result copy there
    // waits on the other card for slots an OWNER-class query wrote on the owner only; not checked per pool: counted, 0 in the game)
    std::atomic<uint64_t> sl_gw_whole{0};
    // round 11 (R11-F1, PAIR_SUBLIST): pools given kQpWhole at a vkEndCommandBuffer / at a submit; pools first used by a split list;
    // whole both-card lists in frames touching a kQpSplit pool (qp_mix) and of them stopped (qp_stop: not under DRY); query-pool touches
    // in whole both-card lists in frames (qp_whole_lists); lists with a query command run split (qp_split_lists)
    std::atomic<uint64_t> sl_qp_taint_end{0}, sl_qp_taint_sub{0}, sl_qp_split_pools{0}, sl_qp_mix{0}, sl_qp_stop{0}, sl_qp_whole_lists{0},
        sl_qp_split_lists{0};
    // round 12b (REVIEW-L11 L11-1, L11-2; pair_logic.h qp_whole_touch): pools marked by a list kept whole by the pool rule (L11-1's fix);
    // pending whole touches recorded (Loading, or the young pools of a list held back solely by youth); waits put in front of a split
    // list's call for pending touches not yet complete (DRY: planned, nothing sent); pending touches found complete (dropped); splits
    // refused because a pending touch has no completion signal (no timeline semaphore); completion signals sent (one per call)
    std::atomic<uint64_t> sl_qp_taint_qp{0}, sl_qp_pend{0}, sl_qp_wait{0}, sl_qp_done{0}, sl_qp_nosem{0}, sl_qp_sigs{0};
    // round 13 (M9-SPLIT.md 13): split lists whose timestamp-only pools were BOTH-class (WDB_PAIR_QP_TS=1); lists the pool rule held whole
    // only through timestamp-only pools (the knob off: they would split with it); planned waits of a split use on ANOTHER queue's
    // completion timeline (L12-2, DRY too); split lists kept whole once because another queue had not yet sent the completion value
    // they would wait on (L12-2); split uses of a pool whose last one-card touch was on the other card in an earlier frame (L12-3)
    std::atomic<uint64_t> sl_qp_ts_split{0}, sl_qp_ts_would{0}, sl_qp_xq{0}, sl_qp_unsent{0}, sl_qp_xcard{0};
    // round 11 (R10B-L3 / L4, PAIR_XWAIT): lists in frames placed on card A or on both cards (as planned) that write a host-visible image
    // (an attachment or a storage-image descriptor of one) / write transform feedback into a host-visible buffer; GPU-wait lists placed on
    // card A alone / on both cards whose waited object (an event set or reset, a pool written, by a list placed on card B or on both cards
    // in a frame earlier) can have been written by card B; the same on card B (for completeness)
    std::atomic<uint64_t> l3_hv_img{0}, l3_xfb_hv{0}, l4_gw_a_wb{0}, l4_gw_both_wb{0}, l4_gw_b{0};
    // round 14 (PAIR_GWB; M14-GPUWAIT.md; counted while PDev::rec_gw): lists in frames with a query-result copy with WAIT (a GPU-side wait on
    // query availability), by where they run: in a card-A frame on card A (kept: why), moved to card B by WDB_PAIR_GPUWAIT_B (or would be,
    // with the knob off), on card B in a card-B frame, on both cards
    std::atomic<uint64_t> gwb_lists{0}, gwb_moved{0}, gwb_would{0}, gwb_a_side{0}, gwb_a_dst{0}, gwb_a_other{0}, gwb_b_own{0}, gwb_both{0};
    // round 12 (PAIR_EXT; M11-EXTENSIONS.md): descriptor-buffer binds and offset sets recorded (and embedded-sampler binds); lists in frames that
    // bound descriptor buffers, by placement (both cards / one card), and of them those the descriptor-buffer rule made side-effect lists
    // (kPcHvSet with a buffer-writing pipeline); L3 (WDB_PAIR_XWAIT): such lists counted as host-visible-image writers because a host-visible
    // image lived; vkCmdEndRendering2KHR / EXT calls (maintenance10); twin barriers with VK_DEPENDENCY_ASYMMETRIC_EVENT_BIT_KHR cleared
    // (maintenance9); pipelines created with a stage the layer cannot reflect (no module and no SPIR-V: a module identifier)
    std::atomic<uint64_t> db_binds{0}, db_offsets{0}, db_samplers{0}, db_lists{0}, db_lists_both{0}, db_lists_one{0}, db_hvstore{0}, db_l3{0},
        er2{0}, asym_strip{0}, pipes_unrefl{0};
    // processor time outside the record path, in clock ticks (pair_clock.h), and the clock reads made for it
    std::atomic<uint64_t> t_classify{0}, t_split{0}, t_driver_submit{0}, t_present{0}, t_driver_present{0}, stamps{0};
};

// The values of one PAIR_STATS interval's start (the line reports per-frame rates over the interval and totals).
struct StatSnap {
    uint64_t ns = 0, ticks = 0, frames = 0, hook_ticks = 0, twin_ticks = 0, hooks = 0, twin_calls = 0;
    uint64_t t_classify = 0, t_split = 0, t_driver_submit = 0, t_present = 0, t_driver_present = 0, stamps = 0, twin_cmds_rec = 0, submits = 0;
    uint64_t drv = 0, app_batches = 0;  // driver batches sent and application batches (drv_f / app_batches_f)
    // round 15 (M15-LOCKS.md): the per-call locks (TStat's dsu..dsa_cont; CbMap shard locks; Tables::mu / amu; every LfMap's writers' lock;
    // SyncState::mu from the hooks that count it)
    uint64_t dsu = 0, dsu_lock = 0, dsu_cont = 0, tpl = 0, dsa = 0, dsa_lock = 0, dsa_cont = 0, cbm = 0, cbm_cont = 0, tmu = 0, tmu_cont = 0;
    uint64_t amu = 0, amu_cont = 0, lfw = 0, lfw_cont = 0, syn = 0, syn_cont = 0;
};

// ---- stage 3: queues, shadow timelines, attribution (pair_sync.cpp) ---------------------------------------------------------
// PAIR_XQ: one line per queue.
struct XqCount {
    std::atomic<uint64_t> submits{0}, rule[static_cast<size_t>(Rule::kCount)]{}, cbs{0}, both_unanchored{0}, ahead{0}, same_q{0}, batches{0},
        sinks{0}, sh_waits{0}, kept{0}, empty_app{0};
};
// One application queue. `st` and the shadows are used only inside a submit on this queue (the application synchronises a queue)
// and under Sync::mu; the counters are read by the statistics line.
struct PQueue {
    VkQueue q = VK_NULL_HANDLE;
    uint32_t family = 0, index = 0;
    bool known = false;               // obtained through vkGetDeviceQueue(2) (family / index known)
    QState st;
    VkSemaphore L[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};  // the shadow timelines of cards A and B
    std::atomic<uint64_t> last_frame{0};                  // the frame of its last submit (vkQueueWaitIdle's edge)
    // round 12b (REVIEW-L11 L11-2, pair_logic.h qp_whole_touch): the queue's query-pool completion timeline (created on first need; bad:
    // could not be made), its last value; for the call in progress: the value its trailing empty merged batch signals (0: none) and the
    // waits its leading empty batch carries. Used only inside a submit on this queue (the application synchronises a queue).
    VkSemaphore qdone = VK_NULL_HANDLE;
    bool qdone_bad = false;
    uint64_t qdone_n = 0, qp_sig = 0;
    std::vector<std::pair<VkSemaphore, uint64_t>> qp_waits;
    // round 13 (REVIEW-L12 L12-2): the largest completion value whose driver call has returned (read by split decisions on other queues)
    std::atomic<uint64_t> qdone_sent{0};
    XqCount x;
};
// PAIR_SYNC: the device's totals.
struct SyncCounters {
    std::atomic<uint64_t> both_percard{0};  // round 4 experiment WDB_PAIR_EXP_BOTHWAIT_PERCARD
    std::atomic<uint64_t> sh_waits{0}, sh_free{0}, kept{0}, kept_known{0}, kept_unreached{0}, in_both{0}, bin_both{0}, bin_b{0}, bin_sink{0}, bin_kept{0}, sinks{0},
        sinks_pre{0}, empty_sig{0}, empty_app{0}, empty_waits{0}, empty_signals{0}, owed{0}, owed_used{0}, owed_app{0}, shadow_sigs{0}, fence_batches{0},
        lean_w{0}, wait_dup{0}, wait_other{0}, host_signals{0},
        lean_owed{0}, lean_owed_used{0}, owe_other{0}, owe_other_used{0}, owe_other_sink{0}, lean_w_one{0}, wait_other_unseen{0},
        waits_tl{0}, waits_bin{0}, waits_unseen{0}, waits_tl_rec{0}, waits_bin_rec{0}, sems_tl{0}, sems_bin{0},
        records{0}, present_waits{0}, cpu_waits{0}, cpu_wait_edges{0}, counter_reads{0}, counter_edges{0}, idles{0}, acquire_forgets{0},
        wait_idle_q{0}, wait_idle_dev{0}, unknown_queue{0};
};
struct SyncState {
    bool tl_feature = false;           // round 12b: the application enabled timeline semaphores (the layer may make its own)
    bool shadow = false;               // the shadow timelines (WDB_PAIR_SHADOW, default 0 by ruling 81e; DRY=2 turns them on; and the
                                       // application enabled timeline semaphores)
    const char* shadow_why = "off_knob";  // PAIR_INIT shadow=
    SyncOpts opts;                     // the test knobs
    std::mutex mu;                     // everything below except the counters and `presenter`
    SemBook book;
    std::unordered_map<uint64_t, bool> timeline;  // semaphore -> timeline (true) or binary (false), created through the hook; absent: a
                                                  // handle the layer never saw created (G4: classified binary, the safe side; counted)
    std::vector<uint64_t> unseen_logged;          // G4: the first few unseen semaphores waited on (one PAIR_SEM_UNSEEN line each)
    std::unordered_map<VkQueue, std::pair<uint32_t, uint32_t>> qinfo;  // vkGetDeviceQueue(2): family, index
    std::vector<std::unique_ptr<PQueue>> queues;  // dense index = PQueue::st.idx
    std::unordered_map<VkQueue, PQueue*> qmap;
    struct Sink {
        VkCommandPool pool = VK_NULL_HANDLE;
        VkCommandBuffer cb = VK_NULL_HANDLE;
        bool bad = false;
    };
    std::unordered_map<uint32_t, Sink> sinks;  // per queue family: one empty, simultaneous-use command buffer
    std::atomic<uint64_t> presenter{0};      // the layer's id of the thread that presented last (rule 1)
    SyncCounters c;
    PresentSems psems;                       // round 18 (WDB_PAIR_PRESENT_SCOPE=owner): the present semaphores (under mu)
    ChainSems csems;                         // round 22 (WDB_PAIR_CHAIN_SCOPE=card): the queues' chain semaphores (under mu)
};
// Round 22 (WDB_PAIR_CHAIN_SCOPE=card, pair_cscope.h; M22-CHAIN-SCOPE.md): PAIR_CSCOPE. The chain-semaphore signals decided at the submit
// (card-scoped / merged, why), their GPU consumers (on the own queue, elsewhere), learning and demotion, the compensating lane waits, card-scoped
// signals that found no carrier (MUST BE 0) and presents that waited on a card-scoped chain signal of another card (MUST BE 0).
struct CsCounters {
    std::atomic<uint64_t> sigs{0}, card{0}, merged{0}, why[kCsWhyCount]{};
    std::atomic<uint64_t> consumed{0}, consumed_other{0}, learned{0}, demoted{0}, comp{0}, nocarrier{0};
    std::atomic<uint64_t> present_hit{0}, present_bad{0};
    // the previous PAIR_CSCOPE line's values (under PDev::stat_mu)
    uint64_t l_sigs = 0, l_card = 0, l_merged = 0, l_consumed = 0;
};
// Round 18 (WDB_PAIR_PRESENT_SCOPE=owner, pair_pscope.h): PAIR_PSCOPE. Presents by what their wait semaphores' signals had (owner: every one
// owner-scoped; merged: why, the first reason), retags; the signals decided at the submit; GPU waits on present semaphores (demotions) and
// the compensating lane waits; owner-scoped signals that found no batch carrying the application's signals (MUST BE 0).
struct PsCounters {
    std::atomic<uint64_t> presents{0}, owner{0}, merged{0}, why[kPsWhyCount]{}, retag{0}, uncovered{0}, own_off{0};
    std::atomic<uint64_t> sig_owner{0}, sig_merged{0}, gpu_waits{0}, demoted{0}, comp{0}, nocarrier{0};
    // the previous PAIR_PSCOPE line's values (under PDev::stat_mu)
    uint64_t l_presents = 0, l_owner = 0, l_merged = 0, l_why[kPsWhyCount] = {}, l_retag = 0;
};

struct PDev {
    DeviceData* dd = nullptr;
    uint32_t index = 0;
    uint64_t serial = 0;              // process-unique (thread-local timing slots key on it, never on the pointer)
    Reason entry = Reason::NoExt;     // PAIR_INIT reason=
    bool paired = false;              // entry == Ok: pair mode ran from creation
    std::atomic<bool> on{false};      // pair mode running now (false: every submit and present tagged card A)
    std::atomic<bool> fatal{false};   // PMR-4: a fallback / refusal / loss was seen; the application gets VK_ERROR_DEVICE_LOST
    std::atomic<uint64_t> frame{0};   // presents made so far on the device (the frame clock)
    Pattern pattern;
    bool exec_both = false;
    bool img_both = false;            // WDB_PAIR_IMG_BOTH=all (SN2-IMAGE-STATE-PLAN.md): an image write makes a list Both (pair_logic.h kPcImgW)
    bool img_promote = false;         // WDB_PAIR_IMG_PROMOTE non-empty (img_both is on too): only a bind of a kPipeImgOwn (promoted) pipeline sets kPcImgW
    bool img_demote = false;          // WDB_PAIR_IMG_OWNER non-empty with img_both: a bind of a pipeline marked kPipeImgOwn does not set kPcImgW (P3)
    std::vector<uint64_t> img_owner_v;  // ... the hashes (read by po_init, which marks the pipelines at creation)
    bool dry = false;                 // WDB_PAIR_DRY=1 or 2: card B executes nothing
    Dry dry_level = Dry::Off;         // WDB_PAIR_DRY: 1 (the application's batches, tagged A) or 2 (the plan, rewrite active, tagged A)
    bool ghost_warned = false;        // the first fallback to the DRY=1 route while ghost was asked was logged (under sync.mu)
    bool ghost = false;               // WDB_PAIR_DRY=3 accepted (P4-DIAG G): DRY=2's plan, card B's command buffers dropped (pair_submit.cpp ghost_route)
    bool ghost_test_drop = false;     // WDB_TEST_PAIR_GHOST_DROP_SIDE=1 (negative control): a card-B list with a query is dropped too
    ConflictMode conflict = ConflictMode::Both;  // WDB_PAIR_CONFLICT (rulings 81c, G1: default all when the pattern uses both cards)
    BigRule big;                      // ruling 89d: what a big conflict is (owner_big / owner_small)
    bool count_work = false;          // dispatches (and with big.draws draws) are counted while recording (owner_big / owner_small)
    bool forms4 = false;              // WDB_PAIR_FORMS: the driver's spec-4 forms are used (auto and spec >= 4)
    const char* forms_why = "old";    // PAIR_INIT forms=: new | old (the knob) | old_spec (auto, the driver reports spec < 4)
    bool split_wait_batch = false;    // WDB_PAIR_SPLIT_WAIT=batch: the lean plan's binary waits on a leading empty batch (else waitOtherCard)
    uint64_t test_throw_at = 0;       // WDB_TEST_PAIR_THROW_AT: the submit (1-based) at which prep throws (ruling 81d test)
    bool no_twin = false;             // WDB_TEST_PAIR_NO_TWIN=1 (negative control: twins recorded, never submitted)
    bool no_owed = false;             // WDB_TEST_PAIR_NO_OWED=1 (negative control of G2: round 1b's lean plan)
    bool timing = true;               // WDB_PAIR_TIMING (default on)
    uint64_t test_off_at = 0;         // WDB_TEST_PAIR_OFF_AT
    // round 5: WDB_PAIR_ONECARD=solo (the default in a one-card pattern): after Loading everything on the owner, no twin recorded or sent
    bool solo = false;
    bool no_accel_rule = false;       // WDB_TEST_PAIR_NO_ACCEL_RULE=1 (negative control of the round-5 rule)
    bool rt = false;                  // round 5: WDB_PAIR_RT=1: ray tracing shown to the application (PAIR_INIT rt=shown)
    // round 6: the negative controls WDB_TEST_PAIR_NO_RT_RULE (F2), _NO_ACCEL_HV_RULE (F4 / F9), _OFF_TO_A (F1)
    bool no_rt_rule = false, no_hv_rule = false, off_to_a = false;
    std::atomic<bool> driver_bad{false};  // round 6 (F1): the fatal state came from the driver's health (poll_info): card B is not usable
    // stage 0 (SUBLIST-DESIGN.md 8): the per-command class model (WDB_PAIR_SEGMODEL=1, or implied by WDB_PAIR_DIAG_SEGTIME=1): draw / dispatch
    // intercepts installed, a class per command; SEGTIME's timestamps at span changes (DRY only); the negative control (every class
    // inverted: WDB_TEST_PAIR_SEG_WRONGCLASS=1); the pair mock's test entry (null on a real driver)
    bool segmodel = false, segtime = false, seg_wrong = false;
    PFN_vkCmdPairTestClassWDB test_class = nullptr;
    bool rt_reflect = false;  // WDB_PAIR_RT_REFLECT=1: ray-tracing pipelines PLACED by their reflection (default: as buffer writers)
    bool xwait = false;       // PM-2: WDB_PAIR_XWAIT=1 (pair_sync.h xwait_apply; off by default); round 9: forced on by the driver's switch
    // round 9 (REVIEW10B R10B-L1): the driver's RADV_PAIR_XSYNC switch (spec-5 report, else the environment) and why xwait is what it is
    bool xsync = false;
    XsyncSrc xsync_src = XsyncSrc::Env;
    const char* xwait_why = "default";  // PAIR_INIT xwait_why= (pair_logic.h xwait_decision)
    PFN_vkGetPairInfoWDB get_info = nullptr;
    uint32_t spec = 0;  // the driver's VK_WDB_pair spec version (read at vkCreateDevice)
    // round 10 (sub-list stage 1): WDB_PAIR_SPLIT's state (pair_logic.h split_state: On / Dry hand classes), the driver's
    // VkPairSplitPropertiesWDB (spec 6), the spec-6 entry points, WDB_PAIR_SPLIT_RT=1 (structure / trace lists split too: tests only) and
    // the negative control WDB_TEST_PAIR_SPLIT_WRONGCLASS=1 (every class handed over inverted)
    SplitState split = SplitState::Off;
    bool split_props = false, split_sup = false, split_gfx = false, split_cmp = false;
    bool split_rt = false, split_wrong = false;
    bool no_qpool_rule = false;  // round 11: WDB_TEST_PAIR_NO_QPOOL_RULE=1 (negative control of R11-F1: the pool rule off)
    // round 12b (REVIEW-L11 L11-1..3): WDB_TEST_PAIR_QP_ROUND11=1 (negative control: round 11's pool rule exactly: a list kept whole by the
    // rule marks nothing, no pending touch, no order, no lock); the pool decisions' mutex and the pools' pending whole touches (under it)
    bool qp_r11 = false;
    bool qp_noprune = false;  // WDB_TEST_PAIR_QP_NOPRUNE=1: a reached completion value is never dropped (every split use waits: the wait path)
    std::mutex qp_mu;
    std::unordered_map<uint64_t, QpPend> qp_pend;
    // round 13 (M9-SPLIT.md 13): WDB_PAIR_QP_TS=1 (timestamp-only pools BOTH-class in split lists, left out of the pool rule) and its test
    // knob WDB_TEST_PAIR_QP_TS=any|half|occ (negative controls); L12-3: per pool the card and frame of its last ONE-card touch in a frame
    // (under qp_mu; kept only with WDB_PAIR_SPLIT active)
    bool qp_ts = false;
    QpTsTest qp_ts_test = QpTsTest::None;
    std::unordered_map<uint64_t, std::pair<uint8_t, uint64_t>> qp_last1;
    // round 14 (M14-GPUWAIT.md): WDB_PAIR_GPUWAIT_B=1 (a list in a card-A frame whose only host-visible writes are query-result copies with
    // WAIT into readback buffers runs in full on card B, its twin on card A: pair_logic.h gw_to_b); rec_gw: query-result copies and event
    // waits set kPcQRead / kPcGpuWait (WDB_PAIR_XWAIT, the split, this knob, or WDB_PAIR_DIAG_PIPE: the G records' flags)
    bool gw_b = false, rec_gw = false;
    PFN_vkSetPipelinePairClassWDB set_pipe_class = nullptr;
    PFN_vkCmdSetPairClassWDB set_cls = nullptr;
    PFN_vkGetCommandBufferPairInfoWDB get_cb_info = nullptr;
    bool split_on() const { return split_active(split); }
    // round 11: the recordings note their query pools and events (PCb::qps / evs): WDB_PAIR_SPLIT active (R11-F1) or WDB_PAIR_XWAIT
    // (R10B-L3 / L4); set once at vkCreateDevice
    bool track_q = false;
    // round 16 (M16-PICTURE.md, pair_cfother.h): WDB_PAIR_CF_OTHER as used (full unless pair mode places both cards and every condition holds),
    // cfo_hv: twinhv records copies into host-visible buffers into twins; cfo_nohv: every pipeline / ClearAttachments handed BOTH
    CfOtherCfg cfo;
    bool cfo_hv = false, cfo_nohv = false;
    CfoCounters cfoc;
    std::string pci[2];
    uint32_t mem_flags[VK_MAX_MEMORY_TYPES] = {};
    uint32_t mem_count = 0;
    std::atomic<uint64_t> hv_storage_live{0};  // PMR-8: storage buffers bound to host-visible, host-cached (non-upload) memory
    // round 8 (row 12): host-visible memory allocated with VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT alive (a store through a device address
    // may land in it: shared memory on the pair driver)
    std::atomic<uint64_t> hv_bda_live{0};
    // round 12 (M11-EXTENSIONS.md): the WDB_PAIR_SHOW tokens shown on this device (pair_logic.h kShow*; the same for every device of the
    // instance); WDB_TEST_PAIR_NO_DB_RULE=1 (negative control: a descriptor-buffer bind does not set kPcHvSet); images bound to host-visible
    // memory alive (with descriptor buffers the layer cannot see which image a storage-image descriptor names: R10B-L3's count then asks
    // only whether any such image lives)
    uint32_t show = 0;
    bool no_db_rule = false;
    std::atomic<uint64_t> hv_img_live{0};
    std::mutex line_mu;  // PAIR_OFF / PAIR_FATAL are written once
    bool off_logged = false, fatal_logged = false;
    std::atomic<uint64_t> app_tag_lines{0}, pnext_lines{0}, twin_fail_lines{0};
    Tables t;
    Counters c;
    SyncState sync;
    // timing
    uint64_t clk_t0 = 0, clk_ns0 = 0, clk_cost_mt = 0;  // creation point and the cost of one read (milliticks)
    std::mutex ts_mu;
    std::vector<std::unique_ptr<TStat>> tstats;  // one per recording thread (allocated once per thread)
    std::mutex stat_mu;                          // PAIR_STATS lines
    StatSnap last;                               // the previous line's values
    std::atomic<uint64_t> next_stats_ns{0};
    // diagnostics (pair_diag.cpp): null unless a WDB_PAIR_DIAG_* knob is on
    Diag* diag = nullptr;
    bool diag_lists = false, diag_submit = false;
    bool diag_pipe = false, diag_appwait = false;  // round 4: WDB_PAIR_DIAG_PIPE / APPWAIT (raw records, pair_diag.cpp)
    std::unique_ptr<WsetDev> wset;  // WDB_PAIR_DIAG_WSET=1 (pair_wset.h; null: off)
    PipeOwn* po = nullptr;  // round 19 (M19-PIPE-OWNER.md): null unless WDB_PAIR_PIPE_OWNER is used or WDB_PAIR_DIAG_PIPES / _SPV is on
    bool po_rec = false;    // WDB_PAIR_PIPE_OWNER used or WDB_PAIR_DIAG_PIPES / _SPV on: the record path and the dispatch counters (po alone may be only P3's list)
    bool po_draws = false;  // round 19b (L19-5): draw intercepts wanted (WDB_PAIR_DIAG_PIPES / _SPV); the knob alone counts dispatches only
    PaceDev* pace = nullptr;  // round 16: the pacer and PAIR_PACE (pair_pace.cpp); made only while pair mode alternates the cards
    // round 18 (M18-PRESENT-SCOPE.md, pair_pscope.h): WDB_PAIR_PRESENT_SCOPE as asked (ps_knob: owner), whether it acts on this device and,
    // when not, why (ps_inactive_why); the negative control WDB_TEST_PAIR_PS_WRONG=1 (the OTHER card's scope is sent); counters
    bool ps_knob = false, ps_active = false, ps_test_wrong = false;
    const char* ps_off = "knob";
    PsCounters ps;
    // round 22 (M22-CHAIN-SCOPE.md, pair_cscope.h): WDB_PAIR_CHAIN_SCOPE as asked (cs_knob: card), whether it acts on this device and, when
    // not, why (cs_inactive_why); the negative controls WDB_TEST_PAIR_CS_WRONG=1 (card A's scope is sent) and WDB_TEST_PAIR_CS_NOLEARN=1
    // (every recorded binary signal is card-scoped, learned or not); counters
    bool cs_knob = false, cs_active = false, cs_test_wrong = false, cs_test_nolearn = false;
    const char* cs_off = "knob";
    CsCounters cs;
};

struct PInst {
    Backend backend = Backend::Devices;
    std::mutex mu;
    std::unordered_map<VkPhysicalDevice, bool> is_pair;  // lists VK_WDB_pair (asked once per physical device)
    // AFR knobs read for pair mode (afr.cpp parse_options, once per instance)
    Pattern pattern;
    bool exec_both = false;
    bool img_both = false;       // WDB_PAIR_IMG_BOTH=all
    std::string img_both_bad;    // ... an unknown value as given (one PAIR_KNOB line; off)
    std::string img_promote;     // WDB_PAIR_IMG_PROMOTE as given (hashes of the only pipelines whose binds make a list an image writer; IMG_BOTH off)
    std::string img_owner;       // WDB_PAIR_IMG_OWNER as given (P3: pipeline hashes whose binds do not set kPcImgW)
    bool no_twin = false, timing = true, no_owed = false;
    Dry dry = Dry::Off;
    bool ghost = false;           // WDB_PAIR_DRY=3 asked (dry is Rewrite then); refused at device creation (PAIR_KNOB), see pair_device.cpp
    bool ghost_test_drop = false;  // WDB_TEST_PAIR_GHOST_DROP_SIDE=1
    ConflictMode conflict = ConflictMode::Both;
    BigRule big;
    bool forms_old = false;  // WDB_PAIR_FORMS=old (default auto)
    bool split_wait_batch = false;
    uint64_t test_throw_at = 0;
    bool shadow = false, keep_waits = false, drop_waits = false;  // WDB_PAIR_SHADOW (default 0), WDB_TEST_PAIR_KEEP_WAITS / DROP_WAITS
    // round 5 (task 1): WDB_PAIR_BOTHWAIT=percard (the default of the shadow plan; round 4's experiment WDB_PAIR_EXP_BOTHWAIT_PERCARD) |
    // merged (the control: round 3's form, the application's merged waits on both-card and empty batches)
    bool bothwait_merged = false;
    bool onecard_twins = false;  // round 5 (task 2): WDB_PAIR_ONECARD=twins (the control: twins and both-card work in a one-card pattern)
    bool rt = false;             // round 5 (task 4): WDB_PAIR_RT=1 shows ray tracing (acceleration structures, ray query, pipelines)
    bool no_accel_rule = false;  // WDB_TEST_PAIR_NO_ACCEL_RULE=1
    bool no_rt_rule = false, no_hv_rule = false, off_to_a = false;  // round 6: WDB_TEST_PAIR_NO_RT_RULE / _NO_ACCEL_HV_RULE / _OFF_TO_A
    uint32_t diag_ascmp = 0;     // round 6: WDB_PAIR_DIAG_ASCMP (F3)
    bool segmodel = false, segtime = false, seg_wrong = false, rt_reflect = false, xwait = false;  // stage 0 / PM-2
    bool xwait_set = false;  // round 9 (R10B-L1): WDB_PAIR_XWAIT was set explicitly (environment or file): the switch then cannot force it
    bool split = false, split_rt = false, split_wrong = false;  // round 10: WDB_PAIR_SPLIT, WDB_PAIR_SPLIT_RT, WDB_TEST_PAIR_SPLIT_WRONGCLASS
    bool no_qpool_rule = false;                                 // round 11: WDB_TEST_PAIR_NO_QPOOL_RULE
    bool qp_r11 = false, qp_noprune = false;                    // round 12b: WDB_TEST_PAIR_QP_ROUND11, WDB_TEST_PAIR_QP_NOPRUNE
    bool qp_ts = false;                                         // round 13: WDB_PAIR_QP_TS
    QpTsTest qp_ts_test = QpTsTest::None;                       // round 13: WDB_TEST_PAIR_QP_TS
    bool gw_b = false;                                          // round 14: WDB_PAIR_GPUWAIT_B
    PaceKnobs pace;                                             // round 16: WDB_PAIR_PACE*
    PScope present_scope = PScope::Merged;                      // round 18: WDB_PAIR_PRESENT_SCOPE
    std::string present_scope_bad;                              // ... an unknown value as given (one PAIR_KNOB line; merged)
    bool ps_test_wrong = false, ps_nocomp = false;              // round 18: WDB_TEST_PAIR_PS_WRONG / WDB_TEST_PAIR_PS_NOCOMP (negative controls)
    CScope chain_scope = CScope::Merged;                        // round 22: WDB_PAIR_CHAIN_SCOPE
    std::string chain_scope_bad;                                // ... an unknown value as given (one PAIR_KNOB line; merged)
    bool cs_test_wrong = false, cs_test_nolearn = false;        // round 22: WDB_TEST_PAIR_CS_WRONG / WDB_TEST_PAIR_CS_NOLEARN (negative controls)
    // round 12 (M11-EXTENSIONS.md): WDB_PAIR_SHOW as parsed (tokens asked, unknown ones), what is shown and refused (show_decide; decided
    // here: what vkEnumerateDeviceExtensionProperties lists cannot wait for vkCreateDevice), WDB_TEST_PAIR_SHOW_TWOCARD / _NO_DB_RULE
    uint32_t show_asked = 0;
    std::string show_unknown;
    ShowDecision show;
    bool show_twocard = false, no_db_rule = false;
    bool show_defaults = true;  // round 12b (REVIEW-L11 L11-5): WDB_PAIR_SHOW_DEFAULTS (0: the default-shown extensions hidden too)
    uint64_t test_off_at = 0;
    // WDB_PAIR_DIAG_* (pair_diag.cpp; all off by default)
    bool diag_gputime = false, diag_lists = false, diag_submit = false, diag_wset = false;
    uint32_t diag_pipe = 0;  // round 4 (M4-PIPELINE): 1 records, 2 records + probes around both-card batches
    bool diag_appwait = false;
    uint32_t diag_bufcmp = 0, diag_bufcmp_mb = 64;
    // round 16 (M16-PICTURE.md): WDB_PAIR_CF_OTHER / _MAX / _MIN / _TS as given (bad values: one PAIR_KNOB line, full)
    CfOtherCfg cfo;
    std::string cfo_bad;
    // round 19 (M19-PIPE-OWNER.md, pair_pipeown.h): WDB_PAIR_PIPE_OWNER / _KEEP as given, WDB_PAIR_DIAG_PIPES, WDB_PAIR_DIAG_SPV,
    // WDB_PAIR_PIPE_BIG_MIN / _BIG_TS (counters only)
    std::string po_owner, po_keep, po_big_ts;
    bool po_diag = false, po_spv = false;
    uint32_t po_big_min = 30;
};

}  // namespace wdb::pair
