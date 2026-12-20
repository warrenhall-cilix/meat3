// Ruling 58, packed transfers (WDB_AFR_XFER_PACK=off|raw|drop|auto, default off; docs/AFR.md section 21): the run-time half.
// Inside the transport only: xfer.cpp calls these at channel creation, in record_produce / record_consume(_ahead), in the host
// step, in release_slot and in destroy. With the knob off none of them is reached and nothing changes.
//
// On the shared rungs (hostptr, dmabuf) a packed transfer is: on the producer, the image copied into a device-local scratch
// buffer (the raw layout), the encoder (shaders/xfer_pack.comp) writing the packed stream into the slot's shared memory (so
// only packed bytes cross the bus); on the consumer, the decoder (shaders/xfer_unpack.comp) reading the slot into its own
// scratch buffer, then the copy into the image. Every step that cannot be made (format, rung, pipeline, memory, storage
// usage, the self-test) leaves the channel raw with one counted reason; packing never fails a channel or turns AFR off.
#pragma once

#include <vulkan/vulkan.h>
#include <vulkan/utility/vk_dispatch_table.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>

#include "layer/mirror/xfer_pack_logic.h"

#include "layer/mirror/xfer_record.h"

namespace wdb::mirror {
struct MDev;
namespace xfer {
struct Channel;
struct Dev;
}  // namespace xfer
}  // namespace wdb::mirror

namespace wdb::mirror::xfer::pack {

// One device's shared compute objects (made with the first packing channel, destroyed with the last).
struct DevObjs {
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    VkPipelineLayout pl = VK_NULL_HANDLE;
    VkPipeline enc = VK_NULL_HANDLE, dec = VK_NULL_HANDLE;
};
// Per device (in xfer::Dev): the knob, the objects, the self-test's verdict, the timestamp facts.
struct DevState {
    Knob knob = Knob::Off;
    std::mutex mu;            // objs / refs
    DevObjs objs[2];
    uint32_t refs = 0;
    bool objs_failed = false;
    bool selftest_failed = false;
    uint32_t ts_bits[2][16] = {};      // per device and queue family (0: no timestamps there)
    VkQueueFlags qflags[2][16] = {};   // per device and queue family
    float ts_period[2] = {};
    uint64_t max_sb_range[2] = {};     // maxStorageBufferRange (0: unknown, then nothing packs)
};

// Per channel (Channel::pk), present only when the knob is not off and the client is counted or the self-test / bench asked.
struct SlotPk {
    VkBuffer scratch[2] = {};
    VkDeviceMemory scratch_mem[2] = {};
    VkDescriptorSet set[2] = {};
    bool packed = false;   // this transfer
    bool fixed = false;    // ... sent as step 1 only (drop, or auto backing off on an opaque image: no block headers)
    Why why = Why::None;   // this transfer's raw reason
    bool ts_p = false, ts_c = false;  // stamps written on the producer / consumer
    uint32_t fam_p = 0, fam_c = 0;    // the families they were written on
    bool host_decode = false;         // the consumer recorded a plain copy of a packed slot: the host step decodes in place
    uint64_t sent = 0;     // the last transfer's bytes sent
    uint64_t out_ns = 0, in_ns = 0;  // the last transfer's legs on the GPU (0: no stamps)
};
struct Ch {
    Knob knob = Knob::Off;
    Why why = Why::None;  // the channel's reason to stay raw (None: it may pack)
    Plan plan;            // valid when why == None
    uint32_t counter_word = 0;
    VkDescriptorPool pool[2] = {};
    VkQueryPool qp[2] = {};
    // The legs' timestamps are copied on the GPU (vkCmdCopyQueryPoolResults) into this host-visible buffer per device and read
    // from its mapping after the fence: no driver call on the host step (lavapipe's vkGetQueryPoolResults takes the queue's lock,
    // which a queue thread blocked in a timeline wait of the overlapped copy holds: a deadlock).
    VkBuffer sbuf[2] = {};
    VkDeviceMemory smem[2] = {};
    const volatile uint64_t* smap[2] = {};
    bool objs_ref = false;
    uint8_t client = 2;   // 0 handover, 1 dep, 2 other (not counted)
    Backoff bo;
    SlotPk slot[8];
};

// ---- channel creation (xfer.cpp create_on) ------------------------------------------------------------------------------
// Before the slots are made: may the channel pack, and if so the slot size and the extra buffer usage it needs.
// `knob` the device's; `opaque` the client's (a presented image whose alpha is ignored). Returns a new Ch (nullptr when the
// knob is off or no host memory): ch->why says whether the channel will try to pack.
// `b_budget`: chaos exec with a budget on B's memory (WDB_TEST_CHAOS_B_MAX_MB): the channel stays raw (why=budget), slots unchanged.
Ch* plan_channel(Knob knob, const Layout& l, VkFormat format, bool opaque, bool shared_rung, bool test_mark, bool selftest_failed,
                 bool b_budget, const char* client, uint64_t* slot_bytes, VkBufferUsageFlags* extra_usage);
// After the slots are made: the scratch buffers, descriptor sets, query pools and the device objects. On failure the channel
// stays raw (ch.pk->why) and what was made is freed. B: the caller holds BSanctioned (gated).
void build(MDev& md, Dev& xd, Channel& ch);
// Destroy (xfer.cpp destroy): frees the channel's pack objects (B through b_release) and drops the device objects' reference.
void destroy(MDev& md, Dev* xd, Channel& ch, bool teardown);

// ---- recording -----------------------------------------------------------------------------------------------------------
// Producer: decides this transfer (packed or raw, counted), records it with the leg's timestamps.
void record_produce(Channel& ch, uint32_t slot, const VkuDeviceDispatchTable& t, VkCommandBuffer cb, uint32_t family, const RecordSide& s,
                    OwnPlan own, const ImageUse& img);
// Consumer: the decoder and the copy (packed) or the plain copy, with the leg's timestamps. `ahead`: the host step comes later.
void record_consume(Channel& ch, uint32_t slot, const VkuDeviceDispatchTable& t, VkCommandBuffer cb, uint32_t family, const RecordSide& s,
                    OwnPlan own, const ImageUse& img, bool ahead);

// ---- host side -----------------------------------------------------------------------------------------------------------
// In the host step after the producer finished: the stream's size and the producer's leg; `bytes` the slot as the host sees
// it. When a hook will read the bytes (`hook_reads`), a packed slot is decoded in place and the raw view is returned
// (else `bytes`). Counts the transfer.
uint8_t* host_after_produce(Channel& ch, uint32_t slot, uint8_t* bytes, bool hook_reads);
// In release_slot: the consumer's leg.
void after_consume(Channel& ch, uint32_t slot);

// The last transfer of `slot`: bytes sent and the legs on the GPU (0 = no stamps). For the bench and the self-test.
void last(const Channel& ch, uint32_t slot, uint64_t* sent, uint64_t* out_ns, uint64_t* in_ns);
bool packed(const Channel& ch, uint32_t slot);

// ---- statistics (process-wide; AFR_STATS appends them when the knob is not off) -----------------------------------------
// " pack=<knob> pack_handover_n=... pack_dep_..." into `out` (empty when off). Returns the length.
int stats_text(Knob knob, char* out, size_t cap);

}  // namespace wdb::mirror::xfer::pack
