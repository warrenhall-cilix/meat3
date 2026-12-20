// WDB_PAIR_DIAG_WSET (pair_wset.h): the write-set bytes of a frame: dedupe by resource and range, the sums by kind, the top list.
#include <doctest/doctest.h>

#include <string>

#include "layer/pair/pair_wset.h"

using namespace wdb::pair;

namespace {
template <class H>
H hnd(uintptr_t v) {
    return reinterpret_cast<H>(v);
}
VkWriteDescriptorSet wr(VkDescriptorSet s, uint32_t binding, VkDescriptorType t, const VkDescriptorBufferInfo* b, const VkDescriptorImageInfo* i = nullptr,
                        const VkBufferView* tv = nullptr, uint32_t n = 1) {
    VkWriteDescriptorSet w{};
    w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    w.dstSet = s;
    w.dstBinding = binding;
    w.descriptorCount = n;
    w.descriptorType = t;
    w.pBufferInfo = b;
    w.pImageInfo = i;
    w.pTexelBufferView = tv;
    return w;
}
}  // namespace

TEST_CASE("pair wset: a frame's bytes are deduplicated by resource and range, summed by kind, and ranked") {
    WsetDev d;
    const VkBuffer b1 = hnd<VkBuffer>(0x10), b2 = hnd<VkBuffer>(0x20), b3 = hnd<VkBuffer>(0x30);
    d.buffer_made(0x10, 1000);
    d.buffer_made(0x20, 4096);
    d.buffer_made(0x30, 512);
    VkImageCreateInfo ici{};
    ici.extent = {16, 8, 1};
    ici.arrayLayers = 2;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.format = VK_FORMAT_R16G16B16A16_SFLOAT;  // 8 bytes a texel: 16 * 8 * 2 * 8 = 2048
    d.image_made(0x40, ici);
    d.iview_made(0x41, 0x40);
    d.bview_made(0x50, 0x20, 1024, 256);

    const VkDescriptorSet s1 = hnd<VkDescriptorSet>(0x100), s2 = hnd<VkDescriptorSet>(0x200);
    VkDescriptorBufferInfo bi[3] = {{b1, 100, VK_WHOLE_SIZE}, {b2, 0, 2000}, {b3, 0, 64}};  // 900, 2000, 64
    VkDescriptorImageInfo ii{};
    ii.imageView = hnd<VkImageView>(0x41);
    VkBufferView tv = hnd<VkBufferView>(0x50);  // 256 of b2 at 1024
    VkDescriptorBufferInfo ubo{b3, 0, 512};     // a uniform buffer: not writable, not counted
    VkWriteDescriptorSet w[] = {
        wr(s1, 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &bi[0]),
        wr(s1, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &bi[1]),
        wr(s1, 2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, nullptr, &ii),
        wr(s1, 3, VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, nullptr, nullptr, &tv),
        wr(s1, 4, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, &ubo),
        wr(s2, 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &bi[0]),  // the same range as s1 binding 0: counted once
        wr(s2, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &bi[2]),
    };
    d.desc_update(7, w, 0, nullptr);

    // two lists in the frame: one binds both sets, the other s2 and a copy into b3[0, 64) (seen as storage already: stays storage) and into b1[0, 50)
    WsetCb a, c;
    a.add_set(0x100);
    a.add_set(0x100);  // twice: once
    a.add_set(0x200);
    c.add_set(0x200);
    d.xfer_buf(c, 0x30, 0, 64);
    d.xfer_buf(c, 0x10, 0, 50);
    d.xfer_img(c, 0x40);  // the whole image: the same bytes as the storage view's, as a transfer (key, 0, 2048): one resource
    d.submit(a, 0xAAAA, 5);
    d.submit(c, 0xCCCC, 5);

    // frame 6 begins: frame 5 is the last complete one
    WsetCb none;
    d.submit(none, 0, 6);
    REQUIRE(d.have_last);
    const WsetFrame& f = d.last;
    CHECK(f.frame == 5);
    // buf: b1[100,+900) 900 + b2[0,+2000) 2000 + b3[0,+64) 64 + b2[1024,+256) 256 = 3220; img: 2048; xfer: b1[0,+50) 50
    CHECK(f.buf == 3220);
    CHECK(f.img == 2048);
    CHECK(f.xfer == 50);
    CHECK(f.bytes == 3220 + 2048 + 50);
    CHECK(f.nres == 6);
    REQUIRE(f.top.size() == 6);
    CHECK(f.top[0].r.len == 2048);
    CHECK(f.top[0].r.kind == kWsImg);  // seen first as a storage image (list a)
    CHECK(f.top[0].sig == 0xAAAA);
    CHECK(f.top[1].r.len == 2000);
    CHECK(f.top[5].r.len == 50);
    CHECK(f.top[5].sig == 0xCCCC);

    const auto lines = d.report(0, "periodic");
    REQUIRE(lines.size() == 7);
    CHECK(lines[0].find("PAIR_WSET dev=D0 why=periodic frame=5 frame_bytes=5318 buf_bytes=3220 img_bytes=2048 xfer_bytes=50 nres=6") != std::string::npos);
    CHECK(lines[1].find("rank=1 kind=img") != std::string::npos);
    CHECK(d.report(0, "periodic").size() == 7);  // the last frame stays reportable
}

TEST_CASE("pair wset: push descriptors, a template entry, a destroyed buffer and a set copy") {
    WsetDev d;
    d.buffer_made(1, 300);
    d.buffer_made(2, 700);
    WsetCb cb;
    VkDescriptorBufferInfo bi{hnd<VkBuffer>(1), 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet w = wr(hnd<VkDescriptorSet>(0), 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, &bi);
    d.push_writes(cb, 1, &w);
    d.push_writes(cb, 1, &w);  // pushed again: once
    VkDescriptorBufferInfo tb{hnd<VkBuffer>(2), 100, 200};
    d.desc_template_entry(0, 0, 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, reinterpret_cast<const unsigned char*>(&tb), sizeof tb, &cb);
    CHECK(cb.direct.size() == 2);
    // a template into a set, copied to another set
    d.desc_template_entry(0x10, 3, 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, reinterpret_cast<const unsigned char*>(&tb), sizeof tb, nullptr);
    VkCopyDescriptorSet cp{};
    cp.srcSet = hnd<VkDescriptorSet>(0x10);
    cp.srcBinding = 3;
    cp.dstSet = hnd<VkDescriptorSet>(0x20);
    cp.dstBinding = 1;
    cp.descriptorCount = 1;
    d.desc_update(0, nullptr, 1, &cp);
    cb.add_set(0x20);
    d.submit(cb, 9, 1);
    d.buffer_gone(2);
    d.submit(WsetCb{}, 0, 2);
    REQUIRE(d.have_last);
    CHECK(d.last.nres == 2);  // (2, 100, 200) once although it came by a push-less template and a copy
    CHECK(d.last.bytes == 300 + 200);
}
