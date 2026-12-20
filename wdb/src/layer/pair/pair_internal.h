// Pair mode, what its translation units share (not for entry.cpp: that is pair.h).
#pragma once

#include <vulkan/vulkan.h>

#include <cstdint>
#include <type_traits>

#include "layer/dispatch.h"
#include "layer/pair/pair_clock.h"
#include "layer/pair/pair_pipeown.h"
#include "layer/pair/pair_state.h"

namespace wdb::pair {

// The device data and pair state behind any dispatchable device-level handle (device, queue, command buffer). pd is null when the
// device is not a pair device (then forward through dd->table).
struct Hit {
    DeviceData* dd = nullptr;
    PDev* pd = nullptr;
};
inline Hit hit(const void* dispatchable) {
    Hit h;
    h.dd = find_device(dispatch_key(dispatchable));
    if (h.dd) h.pd = h.dd->pair;
    return h;
}

// A raw handle as an LfMap key (non-dispatchable handles are pointers on 64-bit hosts, uint64_t elsewhere).
template <class H>
inline uint64_t handle_key(H h) {
    if constexpr (std::is_pointer_v<H>) return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(h));
    else return static_cast<uint64_t>(h);
}

// The calling thread's record-path timing slot for this device (allocated at the thread's first hook on it; pair_device.cpp).
TStat& tstat(PDev& pd);
// A clock read for the timing columns, or 0 when WDB_PAIR_TIMING=0.
inline uint64_t stamp(const PDev& pd) { return pd.timing ? clk::ticks() : 0; }

// The per-file name tables (each returns its WDB_ENTRY or null).
PFN_vkVoidFunction obj_proc(const char* name);
PFN_vkVoidFunction cmd_proc(const char* name);
// ruling 89d: the dispatch (and draw) counters, installed only under WDB_PAIR_CONFLICT=owner_big / owner_small and without
// WDB_PAIR_DIAG_LISTS (whose own draw / dispatch intercepts count into the same fields)
PFN_vkVoidFunction count_proc(const PDev& pd, const char* name);
// stage 0 (SUBLIST-DESIGN.md 4.1): the class model's draw / dispatch / conditional-rendering intercepts, installed only under
// WDB_PAIR_SEGMODEL=1 or WDB_PAIR_DIAG_SEGTIME=1 (they also count for the size rule: they come before count_proc)
PFN_vkVoidFunction seg_proc(const PDev& pd, const char* name);
PFN_vkVoidFunction submit_proc(const char* name);
PFN_vkVoidFunction present_proc(const char* name);
PFN_vkVoidFunction sync_proc(const char* name);

// Round 6 (pair_obj.cpp, F4 / F9): a buffer device address's memory class (0 unknown, 1 per card, 2 host-visible / unknown buffer) and
// whether an acceleration structure lives in host-visible memory (or was never seen created).
int addr_class(const PDev& pd, uint64_t addr);
bool accel_hv(const PDev& pd, uint64_t as);
// M1R-11 (pair_obj.cpp): a descriptor write / template data with a storage (texel) buffer in host-visible memory.
bool write_hv(const PDev& pd, const VkWriteDescriptorSet& w);
bool template_hv(PDev& pd, uint64_t tpl, const void* data);
// round 11 (R10B-L3): host-visible image views; storage-image descriptors of them (writes, template data)
bool iview_hv(const PDev& pd, VkImageView v);
bool write_hv_img(const PDev& pd, const VkWriteDescriptorSet& w);
bool template_hv_img(PDev& pd, uint64_t tpl, const void* data);
// WDB_PAIR_DIAG_WSET: template data into a descriptor set (set != 0) or into a recording's push descriptors (cb)
void wset_template(PDev& pd, uint64_t tpl, const void* data, uint64_t set, WsetCb* cb);

// Stage 3 (pair_sync.cpp). The *_locked functions need pd.sync.mu held.
uint64_t thread_id();                       // the layer's own, process-unique id of the calling thread
ThreadEdges& thread_edges(PDev& pd);        // the calling thread's processor edges since its last submit on this device
PQueue& queue_locked(PDev& pd, VkQueue q);  // the queue's state, made at its first submit (with its shadow timelines)
VkCommandBuffer sink_locked(PDev& pd, uint32_t family);  // the family's empty sink command buffer (null: failed, shadows off)
bool is_timeline_locked(const PDev& pd, VkSemaphore s);
bool seen_locked(const PDev& pd, VkSemaphore s);  // G4: created through the hook (either type)
void sync_init(PDev& pd, const VkDeviceCreateInfo* ci, bool shadow_knob, bool keep_waits, bool drop_waits);
VkSemaphore make_timeline(PDev& pd);         // a layer timeline semaphore at 0 (null on failure; needs the application's timeline feature)
void sync_destroy(PDev& pd);                // the shadows and sink pools, before the driver's vkDestroyDevice
void sync_on_present(PDev& pd, const VkPresentInfoKHR* pi);
void sync_log(PDev& pd, const char* why);   // PAIR_SYNC and one PAIR_XQ per queue
// Round 18 (M18-PRESENT-SCOPE.md, WDB_PAIR_PRESENT_SCOPE=owner): pscope_present peeks the records of the present's wait semaphores before
// the driver's call, counts the present and returns the tag to send (`card` unless retagged); pscope_log writes PAIR_PSCOPE (with every
// PAIR_STATS line, only with the knob owner).
uint8_t pscope_present(PDev& pd, const VkPresentInfoKHR* pi, uint8_t card, bool on);
void pscope_log(PDev& pd, const char* why);
// Round 22 (M22-CHAIN-SCOPE.md, WDB_PAIR_CHAIN_SCOPE=card): cscope_present peeks the records of the present's wait semaphores before the
// driver's call (a card-scoped chain signal on a present of another card: counted, WARN, MUST stay 0) and demotes them; cscope_log writes
// PAIR_CSCOPE (with every PAIR_STATS line).
void cscope_present(PDev& pd, const VkPresentInfoKHR* pi, uint8_t card);
void cscope_log(PDev& pd, const char* why);

// Health (pair_device.cpp). poll_info reads vkGetPairInfoWDB and, on a running pair device, turns any fallback / refusal / loss
// into the fatal state (PMR-4): one PAIR_FATAL line, every later submit and present goes to card A and returns
// VK_ERROR_DEVICE_LOST. Returns the snapshot's reason.
Reason poll_info(PDev& pd, const char* where);
// Pair mode stops (unknown command buffer, twin lost, a layer exception in the submit path, the test knob): ruling 81d. While card B
// may execute (not DRY) it is FATAL: one PAIR_FATAL line (dry=0), every later submit and present tagged card A and answered
// VK_ERROR_DEVICE_LOST. Under DRY: the same line with dry=1|2, pair mode stops (every later batch tagged A), the application is not told.
void stop_pair(PDev& pd, const char* why, const char* where);
// PAIR_STATS
void log_stats(PDev& pd, const char* why);

// Round 16 (pair_pace.cpp, M16-PACE.md): pacing and PAIR_PACE. pace_present: in vkQueuePresentKHR before the driver's call (may sleep
// there; no lock held); pace_release: after a successful vkWaitSemaphores(KHR), `one` = the recorded signal of a one-semaphore wait (or
// null; may sleep there, no lock held); pace_log: with every PAIR_STATS line.
void pace_init(PDev& pd, const PaceKnobs& k);
void pace_destroy(PDev& pd);
void pace_present(PDev& pd, VkQueue q, uint64_t frame, uint8_t owner);
void pace_release(PDev& pd, const VkSemaphoreWaitInfo* wi, const SigRec* one);
void pace_log(PDev& pd, const char* why);

// Round 19 (pair_pipeown.cpp, M19-PIPE-OWNER.md): WDB_PAIR_PIPE_OWNER / _KEEP, WDB_PAIR_DIAG_PIPES, WDB_PAIR_DIAG_SPV. po_init makes PDev::po
// only when one of them is set and pair mode is on (`refused`: po_refusal's answer, the knob then off); every other entry needs pd.po.
void po_init(PDev& pd, const PInst& pi, const PoDevIn& din, const PoList& owner, const PoList& keep, const char* refused);
void po_destroy(PDev& pd);
void po_module(PDev& pd, VkShaderModule m, const uint32_t* code, size_t bytes, bool writes);
void po_module_gone(PDev& pd, VkShaderModule m);
void po_pipes(PDev& pd, uint32_t n, const VkGraphicsPipelineCreateInfo* ci, const VkPipeline* out);  // after note_pipes, before split_pipes
void po_pipes(PDev& pd, uint32_t n, const VkComputePipelineCreateInfo* ci, const VkPipeline* out);
void po_pipe_gone(PDev& pd, VkPipeline p);
uint64_t po_hash_of(const PDev& pd, uint64_t pipe_key);  // P4-DIAG H: a pipeline's round-19 hash (0: not hashable / unknown)
uint32_t po_class(PDev& pd, VkPipeline p, uint32_t bits, uint32_t cls);  // split_pipes: the class handed over (cls: today's)
void po_bind(PDev& pd, PCb& cb, VkPipelineBindPoint bp, VkPipeline p, uint32_t bits);  // record path, no lock
void po_submit(PDev& pd, const PQueue& pq, Phase ph, const PCb& cb, const Place& pl);  // place_batch, after the split decision
void po_log(PDev& pd, const char* why);  // with every PAIR_STATS line: PAIR_PIPEOWN, PAIR_PIPEHASH / PIPESET / PIPEUSE, PAIR_SPV

}  // namespace wdb::pair
