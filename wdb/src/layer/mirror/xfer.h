// AFR Stage 2b transport (ARCH D3; docs/stage2b/P2-transport.md with its critique): moves a whole image's bytes from one
// device to the other through a linear buffer slot, either direction, over one of three rungs:
//   dmabuf   the producer exports host-visible, non-device-local memory (RADV: the cached GTT type), the consumer imports
//            the fd; GPU copies on both sides, FOREIGN queue-family ownership (VK_EXT_queue_family_foreign)
//   hostptr  one anonymous mapping imported on both devices (VK_EXT_external_memory_host); GPU copies, FOREIGN ownership
//   memcpy   a staging buffer per device and a CPU copy: Stage 2a's handover, kept for ever as the fallback
// The device's rung is chosen once, at device creation in afr mode, from prerequisites and a functional self-test
// (xfer_select.cpp): a pattern written through one device must be read back through the other, both directions. A channel
// that cannot be made on the device's rung demotes the device to the next self-tested rung below (permanent, logged).
//
// Who calls what: the present handover (P1) and dependency transfers (D8) are the clients. A client owns its channels,
// its command buffers, its submits and the fences that order the steps of one slot:
//   record_produce (P's command buffer) -> submit on P, wait P's fence -> host_step -> record_consume (C's command
//   buffer) -> submit on C, wait C's fence -> release_slot.
// The module holds no lock across a driver call; it never submits and never waits (the self-test and the bench, which
// run inside vkCreateDevice before any application thread can reach the queues, are the only exceptions). Every B call
// is gated on md.b_usable() and made through dtab(&md, 1) inside BSanctioned (invariant 22). record_*, host_step and
// release_slot allocate nothing (invariant 10, F9).
#pragma once

#include <vulkan/vulkan.h>
#include <vulkan/utility/vk_dispatch_table.h>

#include <atomic>
#include <cstdint>
#include <optional>

#include "layer/mirror/xfer_logic.h"
#include "layer/mirror/xfer_pack.h"

namespace wdb::mirror {

struct MDev;

namespace xfer {

// ---- per device (AfrDev::xd; made by select, freed by afr::device_free) ----------------------------------------------
struct Dev {
    std::atomic<uint8_t> live{static_cast<uint8_t>(Rung::Memcpy)};  // what the next create starts from; only ever demotes
    Rung cap = Rung::Memcpy;                  // md.report.caps.xfer at selection
    uint8_t ok_mask = 0;                      // bit idx(r): rung r's self-test passed (demotions land only on these)
    Handle handle = Handle::None;             // the dmabuf rung's handle: DmaBuf, or OpaqueFd under the test override
    ExportMem export_mem = ExportMem::Cached;
    bool dedicated[2] = {};                   // DEDICATED_ONLY for the handle on device d
    uint64_t host_align = 0;
    VkDeviceSize max_alloc = 1ull << 30;      // min of both devices' maxMemoryAllocationSize, else 1 GiB
    VkPhysicalDeviceMemoryProperties mem[2]{};  // real tables (A: the instance's, not the budget-scaled view; B: bring.b_mem)
    std::optional<FailKnob> fail;             // WDB_TEST_XFER_FAIL
    std::atomic<uint32_t> creates[kRungs] = {};  // channel creations attempted per rung (self-test excluded)
    pack::DevState pk;                        // ruling 58, WDB_AFR_XFER_PACK (xfer_pack.h): off unless the knob is set
};

// ---- one transfer buffer of a channel ---------------------------------------------------------------------------------
struct Side {  // one device's view of a slot
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    uint8_t* map = nullptr;  // memcpy: both sides; dmabuf: the exporter only; hostptr: none (Slot::host)
    uint32_t type = UINT32_MAX;
    bool coherent = true;
};
struct Slot {
    Side side[2];                        // indexed by device (0 = A, 1 = B)
    uint8_t* host = nullptr;             // hostptr: the mapping (aligned start)
    void* host_base = nullptr;           // what munmap gets
    size_t host_base_len = 0;
    SlotState state = SlotState::Free;
    uint8_t lost_busy = kBusyNone;       // abort_slot's mask: the sides that may still touch a Lost slot
    SlotOwn own;
    uint64_t uses = 0;
    bool ahead = false;  // ruling 57: the consume was recorded ahead of the host step (record_consume_ahead)
};
struct Channel {
    MDev* md = nullptr;
    Rung rung = Rung::Memcpy;
    Handle handle = Handle::None;
    Dir dir = Dir::BtoA;
    Shape shape;
    Layout layout;
    uint32_t nslots = 0;
    Slot slot[kMaxSlots];
    const char* client = "";  // "handover" | "dep" | "selftest" | "bench" (static strings)
    uint64_t tag = 0;         // the client's object, for logs
    bool counted = true;      // AFR_STATS xfer_* counters (false for the self-test and the bench)
    // Ruling 58 (xfer_pack.h): the packing state, null when WDB_AFR_XFER_PACK is off. With it the slot buffers may be larger
    // than layout.bytes (the packed layout's headers) and storage buffers too.
    pack::Ch* pk = nullptr;
    VkDeviceSize slot_size = 0;               // the slot buffers' size (layout.bytes when not packing)
    VkBufferUsageFlags extra_usage = 0;
};

// ---- device level -----------------------------------------------------------------------------------------------------
// afr::device_created, before AFR_INIT, when md.afr exists. Runs the prerequisite queries and the self-test of every
// shared rung at or below the cap (AFR initially on only), fills md.report.caps.xfer / xfer_basis / xfer_dmabuf /
// xfer_hostptr, creates md.afr->xd, logs AFR_XFER_SELFTEST lines and one AFR_XFER line, then (WDB_TEST_XFER_BENCH only)
// the benchmark. Never fails the device: on any trouble the rung is memcpy. A self-test timeout on B degrades B (always
// degrade, whatever WDB_B_FAIL says: the application has not seen the device yet).
void select(MDev& md);
// The device's live rung (what the next create starts from). Memcpy without state.
Rung live(const MDev& md);
// afr::device_free: frees md.afr->xd (no Vulkan calls).
void dev_free(MDev& md);

// ---- channels ---------------------------------------------------------------------------------------------------------
struct ChannelDesc {
    Shape shape;
    Dir dir = Dir::BtoA;
    uint32_t slots = 1;
    const char* client = "";
    uint64_t tag = 0;
    bool opaque = false;  // ruling 58: a presented image whose alpha the presentation engine ignores (packing may leave it out)
};
// Makes the buffers of every slot on both devices, starting at the device's live rung and falling back. The shape is
// planned once first: a shape refusal (step "shape:<why>") fails on every rung and never demotes; nor do host_memory and
// b_out_of_use. Any other failure demotes the device (AFR_XFER_FALLBACK) to the next rung below whose self-test passed,
// else memcpy, and retries. Caller: any thread, no lock; md.afr->xd non-null. Returns null with *step / *r on failure.
// Logs AFR_XFER_CHANNEL.
Channel* create(MDev& md, const ChannelDesc& d, const char** step, VkResult* r);

// Destroys the channel. Side d of a slot is busy when (busy | slot.lost_busy) has its bit: a busy A side is leaked (WARN
// AFR_XFER_LEAK side=A); a busy B side requires that B is already out of use (else misuse: leaked, AFR_XFER_LEAK side=B)
// and goes through b_release (deferred until B is idle, invariant 22). `teardown`: device destroy after the B drain (a busy B
// side with B still in use is then known idle, and freed). Never
// waits. Frees the Channel struct.
void destroy(MDev& md, Channel* ch, uint8_t busy, bool teardown);

// P side: records into `cb` (from a pool of `family` on the producer device; `t` = that device's table, for B dtab(&md, 1)
// inside the caller's BSanctioned scope): [acquire from FOREIGN] + image -> TRANSFER_SRC + CopyImageToBuffer (every region)
// + image -> img.after + device -> host + [release to FOREIGN]. Slot Free -> Producing. false: misuse (the slot was not
// Free; nothing recorded, AFR_XFER_MISUSE); the client must fail the transfer.
bool record_produce(Channel& ch, uint32_t slot, const VkuDeviceDispatchTable& t, VkCommandBuffer cb, uint32_t family, const ImageUse& img);

// Host step, after the client saw the producer's submit complete. Producing -> Ready.
//   1. producer view not coherent: invalidate on the producer (B: gated; skipped when B is out of use)
//   2. memcpy rung: hook(ctx, producer map, n) first (flushed on the producer when not coherent), then memcpy(consumer
//      map, producer map, bytes): the copy carries the hook's writes, and the hook never reads the consumer's
//      write-combined staging (uncached CPU reads)
//   3. shared rungs: hook(ctx, bytes, n): `bytes` = what the consumer will read (hostptr: the range; dmabuf: the
//      exporter's map). On every rung the hook may read and write the bytes (AFR_FRAME pixels, verify, the test mark)
//   4. the written view not coherent: flush on the device that maps it
// *copy_ns: step 2's time. VK_SUCCESS; VK_ERROR_UNKNOWN on misuse (not Producing); else the failing call's result (the
// slot stays Producing).
struct HostHook {
    void (*fn)(void* ctx, uint8_t* bytes, VkDeviceSize n) = nullptr;
    void* ctx = nullptr;
    // Ruling 58: the hook reads or writes the bytes this time. A packed slot is then decoded in place first (the hook sees the
    // raw layout); false lets a packed slot pass the hook untouched (the hook must not look at the bytes then).
    bool reads = true;
};
VkResult host_step(Channel& ch, uint32_t slot, const HostHook* hook, uint64_t* copy_ns);

// C side: [acquire from FOREIGN] + image -> TRANSFER_DST + CopyBufferToImage + image -> img.after + [release to FOREIGN].
// Ready -> Consuming. false: misuse (nothing recorded).
bool record_consume(Channel& ch, uint32_t slot, const VkuDeviceDispatchTable& t, VkCommandBuffer cb, uint32_t family, const ImageUse& img);

// Ruling 57 (the overlapped dependency copy, afr_depsync_overlap.h): the consume recorded while the slot is still Producing,
// for a submit that waits for the host step on the GPU (a timeline value the client signals after host_step). The recording
// starts with a HOST_WRITE -> TRANSFER_READ memory barrier (the host step's writes come after the submit). The state stays
// Producing; host_step then makes it Ready, and mark_consuming (Ready, recorded ahead) makes it Consuming. false: misuse.
bool record_consume_ahead(Channel& ch, uint32_t slot, const VkuDeviceDispatchTable& t, VkCommandBuffer cb, uint32_t family, const ImageUse& img);
bool mark_consuming(Channel& ch, uint32_t slot);

// After the client saw the consumer's submit complete: Consuming -> Free. false: misuse.
bool release_slot(Channel& ch, uint32_t slot);
// A transfer that will not complete normally. busy: who may still touch the slot (kBusyNone: back to Free; else Lost, never
// used again, and destroy treats exactly those sides as busy).
void abort_slot(Channel& ch, uint32_t slot, uint8_t busy);

Rung rung(const Channel& ch);
VkDeviceSize slot_bytes(const Channel& ch);
uint32_t slots(const Channel& ch);
Dir dir(const Channel& ch);
// The producer-side bytes as the host sees them, for debug readers outside a host step (nullptr when not host-visible).
// Reading it while the slot is Producing is the caller's error.
// Ruling 58: a packed slot shows the packed stream (xfer_pack_logic.h), or the raw texels at data_off once the host step
// decoded it in place.
const uint8_t* peek(const Channel& ch, uint32_t slot);
// false: host_step must invalidate the producer's mapping first (a B producer needs B usable for that; the handover treats a
// B that went out of use as a stale frame then, P1-present-thread.md 1.4 step 1).
bool producer_coherent(const Channel& ch);

}  // namespace xfer
}  // namespace wdb::mirror
