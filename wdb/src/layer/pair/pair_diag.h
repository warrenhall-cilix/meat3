// Pair mode diagnostics (round 2, M2-DIAG): measurement only, every knob OFF by default. With every WDB_PAIR_DIAG_* knob unset
// nothing here runs: PDev::diag stays null, no intercept is added and no command or batch changes.
//
//   WDB_PAIR_DIAG_GPUTIME=1  a timestamp pair (top of pipe, bottom of pipe) before and after every application command buffer of a
//                            batch that runs on ONE card, written by small layer command buffers put between the application's in the
//                            same batch, into the layer's own timestamp query pool; read back a few frames later and summed per frame
//                            by placement class (owner only, owner with twin, conflict, both for buffer writes, both otherwise, twin,
//                            loading), per card, and per list signature (the pipelines it binds). Both-card batches are not stamped
//                            (INTERFACE.md 6: one writer per query slot). Lines PAIR_GPUTIME, PAIR_GPUTOP, PAIR_GPUIDLE.
//                            Round 13 (M9-SPLIT.md 13): with WDB_PAIR_SPLIT=1 also PAIR_SPLITTIME: the same stamps summed by the split
//                            decision of each list (one card, Loading, both cards split / whole by reason): in DRY every batch is card A's,
//                            so every list is stamped and the line says how many ms a frame sit in both-card lists that split and in those
//                            that stay whole, and why.
//   WDB_PAIR_DIAG_LISTS=1    draws, dispatches, push constants and debug-utils names are intercepted; for every buffer-writing command
//                            buffer with a host-visible side effect (a conflict) a PAIR_LIST line per new signature: bind points, draw /
//                            dispatch counts, the writing pipelines and why reflection flags them, the debug names that reached the
//                            layer, readback destinations, and the storage buffers the writing pipelines can reach through the sets
//                            bound with them, push descriptors and device addresses found in push constants.
//   WDB_PAIR_DIAG_SUBMIT=1   time inside the driver's vkQueueSubmit* per thread (PAIR_DIAG_SUBMIT lines).
//   WDB_PAIR_DIAG_BUFCMP=N   every N frames, at the present, device-local buffers with storage / indirect / vertex / index usage are
//                            copied to host-visible staging ON EACH CARD (two batches tagged A and B, at most WDB_PAIR_DIAG_BUFCMP_MB
//                            MiB each, default 64) and compared on a worker thread: which buffers differ between the cards and by how
//                            many bytes (PAIR_BUFCMP, PAIR_BUFDIFF). Refused under DRY (card B executes nothing there).
//   WDB_PAIR_DIAG_SEGTIME=1  (stage 0, SUBLIST-DESIGN.md 4.4; DRY only, with the class model) timestamps written into the application's
//                            primary command buffers at its start, at every change of the class model's span key and at its end, read back a
//                            few frames later: GPU time per span (OWNER / BOTH work, structure work, traces), per list signature and per
//                            GPU-time class (PAIR_SEGTIME, PAIR_SEG): the share f of a both-card list's time that must run on both cards.
//   WDB_PAIR_DIAG_ASCMP=N    (round 6, M5-REVIEW F3) every N frames, at the present, each card writes the compacted size of up to 64
//                            structures whose compacted size the application queried in the last 2N frames into query slots only that
//                            card writes (two batches tagged A and B after the frame's work); a later present compares them (PAIR_ASCMP
//                            with every PAIR_STATS, PAIR_ASDIFF per difference, an ERROR line). Not under DRY nor solo.
#pragma once

#include <vulkan/vulkan.h>

#include <cstdint>
#include <memory>
#include <vector>

#include "layer/dispatch.h"
#include "layer/pair/pair_state.h"

namespace wdb::pair {

// The class of one stamped command buffer.
// Conflict: a buffer-writing list with a host-visible side effect placed on BOTH cards (conflict=all, and the lists owner_big /
// owner_small keep on both); ConflictOwner (round 3, ruling 89d): one placed on its frame's owner only (conflict=owner, the big list
// under owner_big, the small ones under owner_small). Before round 3 both were "conflict".
enum class GCls : uint8_t { OwnerOnly, OwnerTwin, Conflict, BothBufw, BothOther, Twin, Loading, ConflictOwner, Accel, kCount };  // Accel: round 5
const char* to_string(GCls c);
// What the submit path knows of one command buffer it hands to diag_stamp / diag_conflicts.
struct CbMeta {
    GCls cls = GCls::OwnerOnly;
    uint64_t sig = 0;          // pipelines bound (PCb::dsig), with the class
    uint32_t flags = 0;        // kPc*
    uint32_t ndraw = 0, ndisp = 0;
    uint8_t bpm = 0;
    bool ghost_stub = false;   // P4-DIAG G: a card-B list replaced on card A by its timestamp replay stub (GPU time of the stub)
    bool ghost_side = false;   // P4-DIAG G: a card-B list kept on card A for a side effect or a GPU-side wait (WDB_PAIR_DRY=3)
    std::shared_ptr<const std::vector<uint64_t>> pipes;  // P4-DIAG H: round-19 hashes of the first 16 pipelines bound (null: not recorded)
    VkCommandBuffer cb = VK_NULL_HANDLE;
    // round 13 (PAIR_SPLITTIME, WDB_PAIR_SPLIT=1): the split decision (Place::sw, kSwNone: none), the timestamp-pool marks of it, and the
    // driver's work counts of the recording (draws / dispatches / traces predicated or not: an estimate of the skippable share)
    uint8_t sw = 0xff;
    bool qp_ts_would = false, qp_ts_split = false;
    uint32_t own_w = 0, both_w = 0;
};
GCls gcls_of(const Place& p, bool has_twin, Phase ph, uint32_t flags);

void diag_init(InstanceData& inst, PDev& pd, const PInst& pi, const VkDeviceCreateInfo* ci);
void diag_destroy(PDev& pd);                 // before the driver's vkDestroyDevice
void diag_log(PDev& pd, const char* why);    // with every PAIR_STATS
PFN_vkVoidFunction diag_proc(const PDev& pd, const char* name);  // the LISTS / APPWAIT intercepts (null when the knob is off)

// record path (callers check pd.diag first)
void diag_bind_pipeline(PDev& pd, PCb& cb, VkPipelineBindPoint bp, VkPipeline p);
void diag_bind_sets(PDev& pd, PCb& cb, VkPipelineBindPoint bp, uint32_t first, uint32_t n, const VkDescriptorSet* sets);
void diag_push_writes(PDev& pd, PCb& cb, uint32_t n, const VkWriteDescriptorSet* w);
void diag_readback(PDev& pd, PCb& cb, VkBuffer b, VkDeviceSize bytes);

// objects
void diag_module(PDev& pd, VkShaderModule m, const uint32_t* code, size_t bytes);
void diag_pipeline(PDev& pd, VkPipeline p, const VkPipelineShaderStageCreateInfo* stages, uint32_t n);
void diag_buffer(PDev& pd, VkBuffer b, const VkBufferCreateInfo* ci);
void diag_buffer_bind(PDev& pd, VkBuffer b, VkDeviceMemory m, uint32_t memflags);
// before the driver destroys a buffer / frees memory: a BUFCMP copy in flight that reads it is waited for first
void diag_buffer_gone(PDev& pd, VkBuffer b);
void diag_memory_gone(PDev& pd, VkDeviceMemory m);
void diag_bview(PDev& pd, VkBufferView v, VkBuffer b);
void diag_desc_update(PDev& pd, uint32_t nw, const VkWriteDescriptorSet* w, uint32_t nc, const VkCopyDescriptorSet* c);

// submit
bool diag_stamping(const PDev& pd);
// Fills `out` with the command buffers of one single-card batch with the stamps between them (true), or leaves it (false: not
// stamped, the batch goes as it is).
bool diag_stamp(PDev& pd, uint32_t family, uint32_t q, uint8_t card, uint64_t frame, const VkCommandBuffer* cbs, uint32_t n, const CbMeta* meta,
                std::vector<VkCommandBuffer>& out);
void diag_conflicts(PDev& pd, uint32_t q, const CbMeta* meta, uint32_t n, uint64_t frame);
// P4-DIAG H (PAIR_GPUTOP pipes=): the round-19 hashes of the first 16 pipelines the recording bound; null when not recorded (GPUTIME diagnostics
// or pipeline hashing off, or no pipeline bound)
std::shared_ptr<const std::vector<uint64_t>> diag_pipe_hashes(const PDev& pd, const PCb& cb);
// P4-DIAG G (PAIR_STATS ghost_kept_side_ms_f): GPU ms per frame of the side-effect lists ghost mode kept on card A (stamped lists, run so far); 0 without GPUTIME
double diag_ghost_side_ms(PDev& pd, uint64_t frames);
double diag_ghost_stub_ms(PDev& pd, uint64_t frames);
void diag_submit_time(PDev& pd, uint64_t ticks);

// round 6 (WDB_PAIR_DIAG_ASCMP, M5-REVIEW F3): the application wrote the compacted size of these structures into a query (record path);
// a structure is about to be destroyed (a comparison in flight that names it is waited for first)
void diag_as_props(PDev& pd, uint32_t n, const VkAccelerationStructureKHR* as);
void diag_as_gone(PDev& pd, VkAccelerationStructureKHR as);

// stage 0 (WDB_PAIR_DIAG_SEGTIME=1, DRY only; SUBLIST-DESIGN.md 4.4): timestamps INTO the application's primary command buffers, one at its
// start, one at every change of the class model's span key (pair_logic.h SegState::step), one at its end; read a few frames later; GPU time
// per span key (owner / both, plain / structure work / trace), per list signature and per GPU-time class. PAIR_SEGTIME, PAIR_SEG lines.
void diag_seg_release(PDev& pd, PCb& q);                              // before a new recording, a reset, a free: its stamp chunks
void diag_seg_begin(PDev& pd, PCb& q, VkCommandBuffer cb);            // after the driver's vkBeginCommandBuffer
void diag_seg_stamp(PDev& pd, PCb& q, VkCommandBuffer cb, uint8_t ended);  // a span with key `ended` ends before the next command
void diag_seg_end(PDev& pd, PCb& q, VkCommandBuffer cb);              // before the driver's vkEndCommandBuffer
void diag_seg_submit(PDev& pd, const CbMeta* meta, uint32_t n, uint32_t qidx, uint64_t frame);  // a submitted batch's command buffers

// present (before the driver's present: BUFCMP's copies go on the present queue after the frame's work)
void diag_present(PDev& pd, VkQueue q, uint64_t frame);

// ---- round 4 (M4-PIPELINE): WDB_PAIR_DIAG_PIPE / WDB_PAIR_DIAG_APPWAIT, raw records into <layer log>.pipe.txt ------------------
//   PIPE    one S record per driver call (thread, queue, frame, processor times: the layer's entry, the driver call's start and end,
//           the fence), one D record per driver batch of it (tag, waitOtherCard, command buffers, waits and signals with values, the
//           stamp slot when stamped), one G record per stamped batch when its stamps are read (the GPU ticks of its start and end on
//           its card, busy time, the largest command buffer and its class), C records (a card's clock against the processor's: a
//           thread polls a fresh stamp until it lands, so the GPU tick lies between two processor times a few us apart), P records
//           (presents). Turns GPUTIME's stamping on.
//   APPWAIT W records (each blocking call: kind, thread, start, end, result, the semaphores / values or fences), K records (polls
//           of a semaphore's counter, one per value change: polls, first poll at the old value, the poll that saw the new one), F
//           records (fence status polls until success), T records (thread names), S / P records as above.
// Every time is CLOCK_MONOTONIC in ns (steady_clock); GPU times are raw ticks of the card's own clock.
struct PipeBatch {
    uint8_t tag = 0;            // the driver tag (0 untagged)
    bool wait_other = false;
    uint32_t scope = 0;         // VkPairSubmitInfoWDB::signalScope
    bool scoped = false;        // per-signal scopes (spec 4)
    bool d7 = false;
    uint32_t ncb = 0;
    VkCommandBuffer first_cb = VK_NULL_HANDLE;
    uint32_t nw = 0, ns = 0;    // all waits / signals; the first kMax listed
    static constexpr uint32_t kMax = 8;
    uint64_t w[kMax][2] = {}, s[kMax][2] = {};  // semaphore handle, value (0 for a binary)
    // round 18: VkPairBatchInfoWDB::pSignalScopes of the first kMax signals (nsc of them; 0 merged, 1 this card, 2 card A, 3 card B)
    uint8_t sc[kMax] = {};
    uint32_t nsc = 0;
};
bool diag_pipe_on(const PDev& pd);       // PIPE or APPWAIT: S / P records
// WDB_PAIR_DIAG_PIPE=2: a probe, a one-stamp command buffer for one card registered as a stamped batch of no application command
// buffers (null: none free); the caller sends it as a batch of its own tagged with that card
bool diag_probing(const PDev& pd);
VkCommandBuffer diag_probe(PDev& pd, uint32_t family, uint32_t q, uint8_t card, uint64_t frame);
uint64_t diag_ns();                      // the records' clock
void diag_call_end(PDev& pd, VkQueue q, uint32_t qidx, uint64_t frame, uint64_t t_entry, uint64_t t_drv0, uint64_t t_drv1, VkFence fence,
                   const PipeBatch* b, uint32_t n, int result);
void diag_present_rec(PDev& pd, VkQueue q, uint64_t frame, uint8_t card, uint64_t t0, uint64_t t1, int result, const VkPresentInfoKHR* pi);

}  // namespace wdb::pair
