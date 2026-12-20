// AFR Stage 2b transport: the recorded command streams (src/layer/mirror/xfer_record.h; docs/stage2b/P2-transport.md 10.1).
// A dispatch table whose CmdPipelineBarrier / CmdCopyImageToBuffer / CmdCopyBufferToImage append a normalised record.
// The memcpy rung must equal Stage 2a's cmd_copy_out / cmd_copy_in (copied below as the reference, from afr_present.cpp at
// a0de37f) for the handover's ImageUse values; the shared rungs carry the barriers of the 5.3 table (with the critique's
// device -> host barrier) on first and second use.
#include "doctest/doctest.h"

#include <cstring>
#include <string>
#include <vector>

#include "layer/mirror/xfer_record.h"

using namespace wdb::mirror;
using namespace wdb::mirror::xfer;

namespace {

struct Rec {
    std::string kind;  // barrier | i2b | b2i
    VkPipelineStageFlags src_stage = 0, dst_stage = 0;
    std::vector<VkBufferMemoryBarrier> bufs;
    std::vector<VkImageMemoryBarrier> imgs;
    uint64_t image = 0, buffer = 0;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    std::vector<VkBufferImageCopy> regions;
};
std::vector<Rec> g_recs;

VKAPI_ATTR void VKAPI_CALL fake_barrier(VkCommandBuffer, VkPipelineStageFlags s, VkPipelineStageFlags d, VkDependencyFlags, uint32_t, const VkMemoryBarrier*,
                                        uint32_t nb, const VkBufferMemoryBarrier* b, uint32_t ni, const VkImageMemoryBarrier* i) {
    Rec r;
    r.kind = "barrier";
    r.src_stage = s;
    r.dst_stage = d;
    r.bufs.assign(b, b + nb);
    r.imgs.assign(i, i + ni);
    g_recs.push_back(r);
}
VKAPI_ATTR void VKAPI_CALL fake_i2b(VkCommandBuffer, VkImage img, VkImageLayout l, VkBuffer buf, uint32_t n, const VkBufferImageCopy* reg) {
    Rec r;
    r.kind = "i2b";
    r.image = reinterpret_cast<uint64_t>(img);
    r.buffer = reinterpret_cast<uint64_t>(buf);
    r.layout = l;
    r.regions.assign(reg, reg + n);
    g_recs.push_back(r);
}
VKAPI_ATTR void VKAPI_CALL fake_b2i(VkCommandBuffer, VkBuffer buf, VkImage img, VkImageLayout l, uint32_t n, const VkBufferImageCopy* reg) {
    Rec r;
    r.kind = "b2i";
    r.image = reinterpret_cast<uint64_t>(img);
    r.buffer = reinterpret_cast<uint64_t>(buf);
    r.layout = l;
    r.regions.assign(reg, reg + n);
    g_recs.push_back(r);
}
VkuDeviceDispatchTable fake_table() {
    VkuDeviceDispatchTable t;
    std::memset(&t, 0, sizeof t);
    t.CmdPipelineBarrier = fake_barrier;
    t.CmdCopyImageToBuffer = fake_i2b;
    t.CmdCopyBufferToImage = fake_b2i;
    return t;
}

bool same_ib(const VkImageMemoryBarrier& a, const VkImageMemoryBarrier& b) {
    return a.srcAccessMask == b.srcAccessMask && a.dstAccessMask == b.dstAccessMask && a.oldLayout == b.oldLayout && a.newLayout == b.newLayout &&
           a.srcQueueFamilyIndex == b.srcQueueFamilyIndex && a.dstQueueFamilyIndex == b.dstQueueFamilyIndex && a.image == b.image &&
           a.subresourceRange.aspectMask == b.subresourceRange.aspectMask && a.subresourceRange.baseMipLevel == b.subresourceRange.baseMipLevel &&
           a.subresourceRange.levelCount == b.subresourceRange.levelCount && a.subresourceRange.baseArrayLayer == b.subresourceRange.baseArrayLayer &&
           a.subresourceRange.layerCount == b.subresourceRange.layerCount;
}
bool same_bb(const VkBufferMemoryBarrier& a, const VkBufferMemoryBarrier& b) {
    return a.srcAccessMask == b.srcAccessMask && a.dstAccessMask == b.dstAccessMask && a.srcQueueFamilyIndex == b.srcQueueFamilyIndex &&
           a.dstQueueFamilyIndex == b.dstQueueFamilyIndex && a.buffer == b.buffer && a.offset == b.offset && a.size == b.size;
}
bool same_reg(const VkBufferImageCopy& a, const VkBufferImageCopy& b) { return std::memcmp(&a, &b, sizeof a) == 0; }
void check_same(const std::vector<Rec>& got, const std::vector<Rec>& want) {
    REQUIRE(got.size() == want.size());
    for (size_t i = 0; i < got.size(); ++i) {
        CAPTURE(i);
        CHECK(got[i].kind == want[i].kind);
        CHECK(got[i].src_stage == want[i].src_stage);
        CHECK(got[i].dst_stage == want[i].dst_stage);
        CHECK(got[i].image == want[i].image);
        CHECK(got[i].buffer == want[i].buffer);
        CHECK(got[i].layout == want[i].layout);
        REQUIRE(got[i].bufs.size() == want[i].bufs.size());
        for (size_t k = 0; k < got[i].bufs.size(); ++k) CHECK(same_bb(got[i].bufs[k], want[i].bufs[k]));
        REQUIRE(got[i].imgs.size() == want[i].imgs.size());
        for (size_t k = 0; k < got[i].imgs.size(); ++k) CHECK(same_ib(got[i].imgs[k], want[i].imgs[k]));
        REQUIRE(got[i].regions.size() == want[i].regions.size());
        for (size_t k = 0; k < got[i].regions.size(); ++k) CHECK(same_reg(got[i].regions[k], want[i].regions[k]));
    }
}

// ---- Stage 2a reference (afr_present.cpp at a0de37f, unchanged but for the AfrSwap fields passed in) -----------------
namespace ref {
struct AfrSwap {
    VkExtent2D extent;
    uint32_t layers;
};
VkImageSubresourceRange full_range(uint32_t layers) { return VkImageSubresourceRange{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers}; }
VkBufferImageCopy full_copy(const AfrSwap& s) {
    return VkBufferImageCopy{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, s.layers}, {0, 0, 0}, {s.extent.width, s.extent.height, 1}};
}
VkImageMemoryBarrier image_barrier(VkImage img, uint32_t layers, VkAccessFlags src, VkAccessFlags dst, VkImageLayout from, VkImageLayout to) {
    return VkImageMemoryBarrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, src, dst, from, to, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
                                img, full_range(layers)};
}
VkBufferMemoryBarrier to_host(VkBuffer b) {
    return VkBufferMemoryBarrier{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, nullptr, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT,
                                 VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, b, 0, VK_WHOLE_SIZE};
}
constexpr VkAccessFlags kAnyAccess = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
void cmd_copy_out(const VkuDeviceDispatchTable& t, VkCommandBuffer cb, VkImage img, const AfrSwap& s, VkBuffer dst) {
    const VkImageMemoryBarrier in = image_barrier(img, s.layers, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                                                  VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    t.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &in);
    const VkBufferImageCopy reg = full_copy(s);
    t.CmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst, 1, &reg);
    const VkImageMemoryBarrier back = image_barrier(img, s.layers, 0, kAnyAccess, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    const VkBufferMemoryBarrier host = to_host(dst);
    t.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &back);
    t.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, nullptr, 1, &host, 0, nullptr);
}
void cmd_copy_in(const VkuDeviceDispatchTable& t, VkCommandBuffer cb, VkImage img, const AfrSwap& s, VkBuffer sa) {
    const VkImageMemoryBarrier in = image_barrier(img, s.layers, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                                                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    t.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &in);
    const VkBufferImageCopy reg = full_copy(s);
    t.CmdCopyBufferToImage(cb, sa, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &reg);
    const VkImageMemoryBarrier out = image_barrier(img, s.layers, VK_ACCESS_TRANSFER_WRITE_BIT, kAnyAccess, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                                   VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    t.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &out);
}
}  // namespace ref

// The handover's ImageUse values (the port guide, docs/stage2b/P2-transport.port.md).
constexpr VkAccessFlags kAny = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
ImageUse produce_use(VkImage img) {
    return ImageUse{img, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT,
                    VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, kAny};
}
ImageUse consume_use(VkImage img) {
    return ImageUse{img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT,
                    VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, kAny};
}

template <class H>
H fake_handle(uintptr_t v) {
    return reinterpret_cast<H>(v);
}

}  // namespace

TEST_CASE("xfer record: memcpy equals Stage 2a's handover commands") {
    const VkuDeviceDispatchTable t = fake_table();
    const VkCommandBuffer cb = fake_handle<VkCommandBuffer>(0x10);
    const VkImage img = fake_handle<VkImage>(0x20);
    const VkBuffer buf = fake_handle<VkBuffer>(0x30);
    for (uint32_t layers : {1u, 2u}) {
        for (VkExtent2D e : {VkExtent2D{2560, 1440}, VkExtent2D{67, 33}}) {
            CAPTURE(layers);
            CAPTURE(e.width);
            Shape s;
            s.format = VK_FORMAT_B8G8R8A8_UNORM;
            s.extent = {e.width, e.height, 1};
            s.layers = layers;
            Layout l;
            REQUIRE(plan_layout(s, ~0ull, &l) == nullptr);
            const RecordSide side{Rung::Memcpy, buf, &l, 1, layers};
            const ref::AfrSwap rs{e, layers};

            g_recs.clear();
            ref::cmd_copy_out(t, cb, img, rs, buf);
            const std::vector<Rec> want_out = g_recs;
            g_recs.clear();
            emit_produce(t, cb, 0, side, own_plan(Rung::Memcpy, SlotOwn{}, true), produce_use(img));
            check_same(g_recs, want_out);

            g_recs.clear();
            ref::cmd_copy_in(t, cb, img, rs, buf);
            const std::vector<Rec> want_in = g_recs;
            g_recs.clear();
            emit_consume(t, cb, 0, side, own_plan(Rung::Memcpy, SlotOwn{}, false), consume_use(img));
            check_same(g_recs, want_in);
        }
    }
}

TEST_CASE("xfer record: shared rungs carry the FOREIGN protocol") {
    const VkuDeviceDispatchTable t = fake_table();
    const VkCommandBuffer cb = fake_handle<VkCommandBuffer>(0x10);
    const VkImage img = fake_handle<VkImage>(0x20);
    const VkBuffer buf = fake_handle<VkBuffer>(0x30);
    const uint32_t fam = 2;
    Shape s;
    s.format = VK_FORMAT_R8G8B8A8_UNORM;
    s.extent = {67, 33, 1};
    s.mips = 3;
    Layout l;
    REQUIRE(plan_layout(s, ~0ull, &l) == nullptr);
    const RecordSide side{Rung::Hostptr, buf, &l, 3, 1};

    // First produce: no acquire; image in, copy (every region), image out, device -> host, release to FOREIGN.
    SlotOwn own;
    g_recs.clear();
    emit_produce(t, cb, fam, side, own_plan(Rung::Hostptr, own, true), produce_use(img));
    REQUIRE(g_recs.size() == 5);
    CHECK(g_recs[0].imgs.size() == 1);
    CHECK(g_recs[0].imgs[0].subresourceRange.levelCount == 3);
    CHECK(g_recs[1].kind == "i2b");
    REQUIRE(g_recs[1].regions.size() == l.nregions);
    for (uint32_t i = 0; i < l.nregions; ++i) CHECK(same_reg(g_recs[1].regions[i], l.regions[i]));
    CHECK(g_recs[2].imgs.size() == 1);
    CHECK(g_recs[2].imgs[0].srcAccessMask == 0);  // producer out: TRANSFER / 0 (critique 6)
    CHECK(g_recs[2].imgs[0].dstAccessMask == kAny);
    REQUIRE(g_recs[3].bufs.size() == 1);  // device -> host before the release (critique 3)
    CHECK(g_recs[3].src_stage == VK_PIPELINE_STAGE_TRANSFER_BIT);
    CHECK(g_recs[3].dst_stage == VK_PIPELINE_STAGE_HOST_BIT);
    CHECK(g_recs[3].bufs[0].srcAccessMask == VK_ACCESS_TRANSFER_WRITE_BIT);
    CHECK(g_recs[3].bufs[0].dstAccessMask == (VK_ACCESS_HOST_READ_BIT | VK_ACCESS_HOST_WRITE_BIT));
    CHECK(g_recs[3].bufs[0].srcQueueFamilyIndex == VK_QUEUE_FAMILY_IGNORED);
    REQUIRE(g_recs[4].bufs.size() == 1);  // release: TRANSFER -> BOTTOM, TRANSFER_WRITE -> 0, family -> FOREIGN
    CHECK(g_recs[4].src_stage == VK_PIPELINE_STAGE_TRANSFER_BIT);
    CHECK(g_recs[4].dst_stage == VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
    CHECK(g_recs[4].bufs[0].srcAccessMask == VK_ACCESS_TRANSFER_WRITE_BIT);
    CHECK(g_recs[4].bufs[0].dstAccessMask == 0);
    CHECK(g_recs[4].bufs[0].srcQueueFamilyIndex == fam);
    CHECK(g_recs[4].bufs[0].dstQueueFamilyIndex == VK_QUEUE_FAMILY_FOREIGN_EXT);
    CHECK(g_recs[4].bufs[0].size == VK_WHOLE_SIZE);

    // Consume: acquire FOREIGN -> family (TOP -> TRANSFER, 0 -> TRANSFER_READ), image in, copy, image out, release 0 -> 0.
    g_recs.clear();
    emit_consume(t, cb, fam, side, own_plan(Rung::Hostptr, own, false), consume_use(img));
    REQUIRE(g_recs.size() == 5);
    REQUIRE(g_recs[0].bufs.size() == 1);
    CHECK(g_recs[0].src_stage == VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT);
    CHECK(g_recs[0].dst_stage == VK_PIPELINE_STAGE_TRANSFER_BIT);
    CHECK(g_recs[0].bufs[0].srcAccessMask == 0);
    CHECK(g_recs[0].bufs[0].dstAccessMask == VK_ACCESS_TRANSFER_READ_BIT);
    CHECK(g_recs[0].bufs[0].srcQueueFamilyIndex == VK_QUEUE_FAMILY_FOREIGN_EXT);
    CHECK(g_recs[0].bufs[0].dstQueueFamilyIndex == fam);
    CHECK(g_recs[1].imgs[0].dstAccessMask == VK_ACCESS_TRANSFER_WRITE_BIT);
    CHECK(g_recs[1].imgs[0].newLayout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    CHECK(g_recs[2].kind == "b2i");
    CHECK(g_recs[3].imgs[0].srcAccessMask == VK_ACCESS_TRANSFER_WRITE_BIT);
    CHECK(g_recs[3].imgs[0].newLayout == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    REQUIRE(g_recs[4].bufs.size() == 1);
    CHECK(g_recs[4].bufs[0].srcAccessMask == 0);
    CHECK(g_recs[4].bufs[0].dstAccessMask == 0);
    CHECK(g_recs[4].bufs[0].srcQueueFamilyIndex == fam);
    CHECK(g_recs[4].bufs[0].dstQueueFamilyIndex == VK_QUEUE_FAMILY_FOREIGN_EXT);

    // Second produce: acquire FOREIGN -> family first (TOP -> TRANSFER, 0 -> TRANSFER_WRITE).
    own.p_released = true;
    g_recs.clear();
    emit_produce(t, cb, fam, side, own_plan(Rung::Dmabuf, own, true), produce_use(img));
    REQUIRE(g_recs.size() == 6);
    REQUIRE(g_recs[0].bufs.size() == 1);
    CHECK(g_recs[0].src_stage == VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT);
    CHECK(g_recs[0].bufs[0].dstAccessMask == VK_ACCESS_TRANSFER_WRITE_BIT);
    CHECK(g_recs[0].bufs[0].srcQueueFamilyIndex == VK_QUEUE_FAMILY_FOREIGN_EXT);
    CHECK(g_recs[0].bufs[0].dstQueueFamilyIndex == fam);
}
