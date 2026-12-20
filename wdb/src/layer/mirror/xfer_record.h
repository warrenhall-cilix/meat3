// AFR Stage 2b transport: the commands a transfer records on each side (docs/stage2b/P2-transport.md 5.3, with the
// critique's corrections 3 and 6). Only Cmd* calls through the table it is given: no layer state, so the golden test
// (tests/unit/test_xfer_record.cpp) records them into a fake table and compares them with Stage 2a's cmd_copy_out /
// cmd_copy_in. xfer.cpp calls these after the slot's state step.
#pragma once

#include <vulkan/vulkan.h>
#include <vulkan/utility/vk_dispatch_table.h>

#include "layer/mirror/xfer_logic.h"

namespace wdb::mirror::xfer {

// One side's view of a slot for recording.
struct RecordSide {
    Rung rung = Rung::Memcpy;
    VkBuffer buf = VK_NULL_HANDLE;   // this device's buffer of the slot
    const Layout* layout = nullptr;
    uint32_t mips = 1, layers = 1;
};

inline VkImageMemoryBarrier xfer_image_barrier(const RecordSide& s, VkImage img, VkAccessFlags src, VkAccessFlags dst, VkImageLayout from,
                                               VkImageLayout to) {
    return VkImageMemoryBarrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, src, dst, from, to, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
                                img, VkImageSubresourceRange{s.layout->aspects, 0, s.mips, 0, s.layers}};
}
inline VkBufferMemoryBarrier xfer_buffer_barrier(VkBuffer b, VkAccessFlags src, VkAccessFlags dst, uint32_t from, uint32_t to) {
    return VkBufferMemoryBarrier{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, nullptr, src, dst, from, to, b, 0, VK_WHOLE_SIZE};
}

// Producer: [acquire from FOREIGN] + image in + CopyImageToBuffer + image out + device -> host + [release to FOREIGN].
// Memcpy is Stage 2a's cmd_copy_out exactly (image in, copy, image back, to_host). On the shared rungs the device -> host
// barrier (TRANSFER_WRITE -> HOST_READ | HOST_WRITE, family IGNORED) comes before the release: the host step's reader
// (AFR_FRAME pixels, verify, the test mark, peek) reads these bytes after the client's fence (critique 3).
inline void emit_produce(const VkuDeviceDispatchTable& t, VkCommandBuffer cb, uint32_t family, const RecordSide& s, OwnPlan own, const ImageUse& u) {
    if (own.acquire) {
        const VkBufferMemoryBarrier acq = xfer_buffer_barrier(s.buf, 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_QUEUE_FAMILY_FOREIGN_EXT, family);
        t.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 1, &acq, 0, nullptr);
    }
    const VkImageMemoryBarrier in = xfer_image_barrier(s, u.image, u.src_access, VK_ACCESS_TRANSFER_READ_BIT, u.before, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    t.CmdPipelineBarrier(cb, u.src_stage, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &in);
    t.CmdCopyImageToBuffer(cb, u.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s.buf, s.layout->nregions, s.layout->regions);
    const VkImageMemoryBarrier out = xfer_image_barrier(s, u.image, 0, u.dst_access, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, u.after);
    t.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, u.dst_stage, 0, 0, nullptr, 0, nullptr, 1, &out);
    const VkAccessFlags host = s.rung == Rung::Memcpy ? VK_ACCESS_HOST_READ_BIT : (VK_ACCESS_HOST_READ_BIT | VK_ACCESS_HOST_WRITE_BIT);
    const VkBufferMemoryBarrier to_host = xfer_buffer_barrier(s.buf, VK_ACCESS_TRANSFER_WRITE_BIT, host, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED);
    t.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, nullptr, 1, &to_host, 0, nullptr);
    if (own.release) {
        const VkBufferMemoryBarrier rel = xfer_buffer_barrier(s.buf, VK_ACCESS_TRANSFER_WRITE_BIT, 0, family, VK_QUEUE_FAMILY_FOREIGN_EXT);
        t.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 1, &rel, 0, nullptr);
    }
}

// Consumer: [acquire from FOREIGN] + image in + CopyBufferToImage + image out + [release to FOREIGN]. Memcpy is Stage 2a's
// cmd_copy_in exactly.
inline void emit_consume(const VkuDeviceDispatchTable& t, VkCommandBuffer cb, uint32_t family, const RecordSide& s, OwnPlan own, const ImageUse& u) {
    if (own.acquire) {
        const VkBufferMemoryBarrier acq = xfer_buffer_barrier(s.buf, 0, VK_ACCESS_TRANSFER_READ_BIT, VK_QUEUE_FAMILY_FOREIGN_EXT, family);
        t.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 1, &acq, 0, nullptr);
    }
    const VkImageMemoryBarrier in = xfer_image_barrier(s, u.image, u.src_access, VK_ACCESS_TRANSFER_WRITE_BIT, u.before, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    t.CmdPipelineBarrier(cb, u.src_stage, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &in);
    t.CmdCopyBufferToImage(cb, s.buf, u.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, s.layout->nregions, s.layout->regions);
    const VkImageMemoryBarrier out = xfer_image_barrier(s, u.image, VK_ACCESS_TRANSFER_WRITE_BIT, u.dst_access, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, u.after);
    t.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, u.dst_stage, 0, 0, nullptr, 0, nullptr, 1, &out);
    if (own.release) {
        const VkBufferMemoryBarrier rel = xfer_buffer_barrier(s.buf, 0, 0, family, VK_QUEUE_FAMILY_FOREIGN_EXT);
        t.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 1, &rel, 0, nullptr);
    }
}

}  // namespace wdb::mirror::xfer
