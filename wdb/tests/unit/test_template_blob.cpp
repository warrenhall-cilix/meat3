// Unit tests for descriptor update template blob rewriting (src/layer/mirror/template_blob.h): per-device handle
// substitution in the application's pData blob.
#include "doctest/doctest.h"

#include <array>
#include <cstring>
#include <vector>

#include "layer/mirror/template_blob.h"

using namespace wdb::mirror;

namespace {

template <class H>
H mk(uint64_t a, uint64_t b, uint8_t mask = kMaskBoth) {
    return new_wrapped<H>(a, b, mask);
}

VkDescriptorUpdateTemplateEntry entry(uint32_t binding, uint32_t count, VkDescriptorType t, size_t off, size_t stride) {
    VkDescriptorUpdateTemplateEntry e{};
    e.dstBinding = binding;
    e.descriptorCount = count;
    e.descriptorType = t;
    e.offset = off;
    e.stride = stride;
    return e;
}

TemplateInfo info_of(std::vector<VkDescriptorUpdateTemplateEntry>& es) {
    VkDescriptorUpdateTemplateCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_UPDATE_TEMPLATE_CREATE_INFO;
    ci.descriptorUpdateEntryCount = static_cast<uint32_t>(es.size());
    ci.pDescriptorUpdateEntries = es.data();
    TemplateInfo t;
    VkDescriptorType bad{};
    REQUIRE(make_template_info(ci, &t, &bad));
    return t;
}

}  // namespace

TEST_CASE("template blob: extent covers the last byte any entry reads") {
    std::vector<VkDescriptorUpdateTemplateEntry> es = {
        entry(0, 2, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 0, 64),                      // 64 + sizeof(buffer info)
        entry(1, 1, VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK, 200, 0),               // descriptorCount is bytes: 200 + 1
    };
    es[1].descriptorCount = 16;
    TemplateInfo t = info_of(es);
    CHECK(t.extent == 216);
    std::vector<VkDescriptorUpdateTemplateEntry> only = {entry(0, 2, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 0, 64)};
    CHECK(info_of(only).extent == 64 + sizeof(VkDescriptorBufferInfo));
}

TEST_CASE("template blob: a type the layer does not mirror is refused at creation") {
    std::vector<VkDescriptorUpdateTemplateEntry> es = {entry(0, 1, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 0, 8)};
    VkDescriptorUpdateTemplateCreateInfo ci{};
    ci.descriptorUpdateEntryCount = 1;
    ci.pDescriptorUpdateEntries = es.data();
    TemplateInfo t;
    VkDescriptorType bad{};
    CHECK_FALSE(make_template_info(ci, &t, &bad));
    CHECK(bad == VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR);
}

TEST_CASE("template blob: an extent that does not fit in size_t is refused at creation (tests/fuzz/fuzz_template_blob.cpp)") {
    // offset + (count - 1) * stride + element size used to wrap round: {count 2, stride SIZE_MAX} gave an extent of 31
    // (sizeof(VkDescriptorBufferInfo) - 1), and the rewrite then wrote element 1 at out + SIZE_MAX.
    const size_t kMax = SIZE_MAX;
    const VkDescriptorUpdateTemplateEntry cases[] = {
        entry(0, 2, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 0, kMax),                     // the multiplication wraps
        entry(0, 3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 0, kMax / 2 + 1),              // (count - 1) * stride == 0 mod 2^64
        entry(0, 1, VK_DESCRIPTOR_TYPE_SAMPLER, kMax - 4, 0),                         // offset + element size wraps
        entry(0, 2, VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, kMax - 8, 8),            // offset + span + element size wraps
        entry(0, 8, VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK, kMax - 3, 0),            // offset + byte count wraps
    };
    for (const VkDescriptorUpdateTemplateEntry& e : cases) {
        VkDescriptorUpdateTemplateCreateInfo ci{};
        ci.descriptorUpdateEntryCount = 1;
        ci.pDescriptorUpdateEntries = &e;
        TemplateInfo t;
        VkDescriptorType bad = VK_DESCRIPTOR_TYPE_MAX_ENUM;
        CHECK_FALSE(make_template_info(ci, &t, &bad));
        CHECK(bad == VK_DESCRIPTOR_TYPE_MAX_ENUM);
    }
    // The largest extent that does fit is still accepted.
    std::vector<VkDescriptorUpdateTemplateEntry> edge = {entry(0, 1, VK_DESCRIPTOR_TYPE_SAMPLER, kMax - sizeof(VkDescriptorImageInfo), 0)};
    CHECK(info_of(edge).extent == kMax);
}

TEST_CASE("template blob: more descriptors in one entry than any set layout holds are refused at creation") {
    // {count 4294967295, stride 0}: an extent of one element, but the rewrite looped 4 billion times per device in the
    // application's thread (tests/fuzz/regress/fuzz_template_blob/count-4g-stride-0).
    for (uint32_t n : {kTemplateMaxDescriptors + 1, 0xffffffffu}) {
        const VkDescriptorUpdateTemplateEntry e = entry(0, n, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 0, 0);
        VkDescriptorUpdateTemplateCreateInfo ci{};
        ci.descriptorUpdateEntryCount = 1;
        ci.pDescriptorUpdateEntries = &e;
        TemplateInfo t;
        VkDescriptorType bad = VK_DESCRIPTOR_TYPE_MAX_ENUM;
        CHECK_FALSE(make_template_info(ci, &t, &bad));
        CHECK(bad == VK_DESCRIPTOR_TYPE_MAX_ENUM);
    }
    // At the cap: accepted. An inline uniform block's count is a byte count and is bounded by the extent check alone.
    std::vector<VkDescriptorUpdateTemplateEntry> at = {entry(0, kTemplateMaxDescriptors, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 0, 0)};
    CHECK(info_of(at).extent == sizeof(VkDescriptorImageInfo));
    std::vector<VkDescriptorUpdateTemplateEntry> iub = {entry(0, kTemplateMaxDescriptors + 1, VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK, 0, 0)};
    CHECK(info_of(iub).extent == size_t{kTemplateMaxDescriptors} + 1);
}

TEST_CASE("template blob: an empty entry's offset is never used (tests/fuzz/fuzz_template_blob.cpp)") {
    // A descriptorCount 0 entry adds nothing to the extent, so its offset can be anything; the GPU-write detector pass for
    // device A used to compute pData + offset for it anyway (pointer overflow, UBSan: "addition of unsigned offset").
    // Without the pointer arithmetic there is nothing to observe: this case catches a regression only in a UBSan build
    // (scripts/fuzz-lavapipe.sh --regress-only builds these unit tests with ASan + UBSan and runs them, and replays
    // tests/fuzz/regress/fuzz_template_blob/empty-entry-huge-offset).
    std::vector<VkDescriptorUpdateTemplateEntry> es = {entry(0, 2, VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, 0, 0),
                                                       entry(1, 0, VK_DESCRIPTOR_TYPE_SAMPLER, SIZE_MAX - 0xffffffffu, 0x4163ffffffu)};
    TemplateInfo t = info_of(es);
    CHECK(t.extent == sizeof(VkBufferView));
    std::vector<unsigned char> blob(t.extent, 0);
    for (uint32_t d = 0; d < 2; ++d) {
        ArenaScope arena;
        UnwrapCtx c("test", 0);
        CHECK(rewrite_template_blob(t, blob.data(), d, c) != nullptr);
    }
}

TEST_CASE("template blob: handles are rewritten per device, everything else is preserved") {
    VkBuffer buf = mk<VkBuffer>(0xA1, 0xB1);
    VkImageView view = mk<VkImageView>(0xA2, 0xB2);
    VkSampler smp = mk<VkSampler>(0xA3, 0xB3);
    VkBufferView bv = mk<VkBufferView>(0xA4, 0xB4);

    std::vector<VkDescriptorUpdateTemplateEntry> es = {
        entry(0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 0, 0),
        entry(1, 2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 64, sizeof(VkDescriptorImageInfo)),
        entry(2, 1, VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 200, 0),
        entry(3, 8, VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK, 256, 0),
    };
    TemplateInfo t = info_of(es);
    REQUIRE(t.extent == 264);
    std::array<unsigned char, 264> blob{};
    VkDescriptorBufferInfo bi{buf, 16, 128};
    std::memcpy(blob.data() + 0, &bi, sizeof bi);
    for (size_t i = 0; i < 2; ++i) {
        VkDescriptorImageInfo ii{smp, view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        std::memcpy(blob.data() + 64 + i * sizeof ii, &ii, sizeof ii);
    }
    std::memcpy(blob.data() + 200, &bv, sizeof bv);
    const unsigned char inl[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    std::memcpy(blob.data() + 256, inl, 8);
    const std::array<unsigned char, 264> original = blob;

    for (uint32_t d = 0; d < 2; ++d) {
        ArenaScope arena;
        UnwrapCtx c("test", 0);
        const auto* out = static_cast<const unsigned char*>(rewrite_template_blob(t, blob.data(), d, c));
        REQUIRE(out != nullptr);
        CHECK(c.ok());
        CHECK_FALSE(c.missing);
        CHECK(out != blob.data());
        VkDescriptorBufferInfo bo;
        std::memcpy(&bo, out, sizeof bo);
        CHECK(handle_bits(bo.buffer) == (d ? 0xB1u : 0xA1u));
        CHECK(bo.offset == 16);
        CHECK(bo.range == 128);
        for (size_t i = 0; i < 2; ++i) {
            VkDescriptorImageInfo io;
            std::memcpy(&io, out + 64 + i * sizeof io, sizeof io);
            CHECK(handle_bits(io.sampler) == (d ? 0xB3u : 0xA3u));
            CHECK(handle_bits(io.imageView) == (d ? 0xB2u : 0xA2u));
            CHECK(io.imageLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        }
        VkBufferView bvo;
        std::memcpy(&bvo, out + 200, sizeof bvo);
        CHECK(handle_bits(bvo) == (d ? 0xB4u : 0xA4u));
        CHECK(std::memcmp(out + 256, inl, 8) == 0);
    }
    CHECK(blob == original);  // the application's blob is never modified

    release_wrapped(as_wrapped(buf));
    release_wrapped(as_wrapped(view));
    release_wrapped(as_wrapped(smp));
    release_wrapped(as_wrapped(bv));
}

TEST_CASE("template blob: an object missing on B marks the update missing there, and A is unaffected") {
    VkBuffer only_a = mk<VkBuffer>(0xA1, 0, kMaskA);
    std::vector<VkDescriptorUpdateTemplateEntry> es = {entry(0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 0, 0)};
    TemplateInfo t = info_of(es);
    std::vector<unsigned char> blob(t.extent, 0);
    VkDescriptorBufferInfo bi{only_a, 0, VK_WHOLE_SIZE};
    std::memcpy(blob.data(), &bi, sizeof bi);
    {
        ArenaScope arena;
        UnwrapCtx c("test", 0);
        CHECK(rewrite_template_blob(t, blob.data(), 0, c) != nullptr);
        CHECK_FALSE(c.missing);
    }
    {
        ArenaScope arena;
        UnwrapCtx c("test", 0);
        (void)rewrite_template_blob(t, blob.data(), 1, c);
        CHECK(c.ok());
        CHECK(c.missing);
    }
    release_wrapped(as_wrapped(only_a));
}

TEST_CASE("template blob: null handles stay null, an empty template hands the blob back") {
    std::vector<VkDescriptorUpdateTemplateEntry> es = {entry(0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 0, 0)};
    TemplateInfo t = info_of(es);
    std::vector<unsigned char> blob(t.extent, 0);  // sampler and view both null (immutable sampler / null descriptor)
    ArenaScope arena;
    UnwrapCtx c("test", 0);
    const auto* out = static_cast<const unsigned char*>(rewrite_template_blob(t, blob.data(), 1, c));
    REQUIRE(out != nullptr);
    CHECK_FALSE(c.missing);
    CHECK(std::memcmp(out, blob.data(), blob.size()) == 0);

    TemplateInfo empty;
    int dummy = 0;
    UnwrapCtx c2("test", 0);
    CHECK(rewrite_template_blob(empty, &dummy, 0, c2) == &dummy);
}

namespace wdb::mirror::test {
struct StorageBind {
    const Wrapped* set;
    const Wrapped* push_layout;
    uint32_t push_set, binding, elem;
    VkDescriptorType type;
    const Wrapped* res;
    VkDeviceSize off, range;
};
extern std::vector<StorageBind> g_storage_binds;
extern const DslInfo* g_dsl;
}  // namespace wdb::mirror::test

TEST_CASE("template blob: storage descriptors naming upload-class resources go to the detector, for device A only") {
    VkBuffer up = mk<VkBuffer>(0xA1, 0xB1);
    as_wrapped(up)->flags = kFlagUploadClass;
    VkBuffer plain = mk<VkBuffer>(0xA2, 0xB2);
    VkImageView up_iv = mk<VkImageView>(0xA3, 0xB3);
    as_wrapped(up_iv)->flags = kFlagUploadClass;
    VkDescriptorSet set = mk<VkDescriptorSet>(0xA4, 0xB4);
    std::vector<VkDescriptorUpdateTemplateEntry> es = {
        entry(2, 2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 4, sizeof(VkDescriptorBufferInfo)),  // unaligned on purpose
        entry(3, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 4 + 2 * sizeof(VkDescriptorBufferInfo), 0),
        entry(7, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 4 + 3 * sizeof(VkDescriptorBufferInfo), 0),
    };
    TemplateInfo t = info_of(es);
    std::vector<unsigned char> blob(t.extent);
    const VkDescriptorBufferInfo b[3] = {{plain, 0, 16}, {up, 64, 128}, {up, 0, 8}};
    std::memcpy(blob.data() + 4, b, sizeof b);
    const VkDescriptorImageInfo ii{VK_NULL_HANDLE, up_iv, VK_IMAGE_LAYOUT_GENERAL};
    std::memcpy(blob.data() + 4 + 3 * sizeof(VkDescriptorBufferInfo), &ii, sizeof ii);
    test::g_storage_binds.clear();
    for (uint32_t d = 0; d < 2; ++d) {
        UnwrapCtx c("vkUpdateDescriptorSetWithTemplate", 0);
        c.tmpl_set = as_wrapped(set);
        CHECK(rewrite_template_blob(t, blob.data(), d, c) != nullptr);
    }
    REQUIRE(test::g_storage_binds.size() == 2);  // the upload buffer in a storage slot, the storage image; once (device A)
    CHECK(test::g_storage_binds[0].set == as_wrapped(set));
    CHECK(test::g_storage_binds[0].binding == 2);
    CHECK(test::g_storage_binds[0].res == as_wrapped(up));
    CHECK(test::g_storage_binds[0].off == 64);
    CHECK(test::g_storage_binds[1].binding == 7);
    CHECK(test::g_storage_binds[1].res == as_wrapped(up_iv));
    for (Wrapped* w : {as_wrapped(up), as_wrapped(plain), as_wrapped(up_iv), as_wrapped(set)}) release_wrapped(w);
}

TEST_CASE("template blob: a storage entry that rolls over is attributed to the bindings that receive it") {
    const VkDescriptorSetLayoutBinding lb[] = {
        {4, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2, VK_SHADER_STAGE_ALL, nullptr},
        {5, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_ALL, nullptr},
    };
    DslInfo* dsl = DslInfo::make(lb, 2);
    REQUIRE(dsl);
    test::g_dsl = dsl;
    VkBuffer up = mk<VkBuffer>(0xA1, 0xB1);
    as_wrapped(up)->flags = kFlagUploadClass;
    VkDescriptorSet set = mk<VkDescriptorSet>(0xA4, 0xB4);
    std::vector<VkDescriptorUpdateTemplateEntry> es = {entry(4, 2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 0, sizeof(VkDescriptorBufferInfo))};
    es[0].dstArrayElement = 1;  // element 1 of binding 4, then element 0 of binding 5
    TemplateInfo t = info_of(es);
    std::vector<unsigned char> blob(t.extent);
    const VkDescriptorBufferInfo b[2] = {{up, 0, 16}, {up, 64, 16}};
    std::memcpy(blob.data(), b, sizeof b);
    test::g_storage_binds.clear();
    UnwrapCtx c("vkUpdateDescriptorSetWithTemplate", 0);
    c.tmpl_set = as_wrapped(set);
    CHECK(rewrite_template_blob(t, blob.data(), 0, c) != nullptr);
    REQUIRE(test::g_storage_binds.size() == 2);
    CHECK(test::g_storage_binds[0].binding == 4);
    CHECK(test::g_storage_binds[0].elem == 1);
    CHECK(test::g_storage_binds[1].binding == 5);
    CHECK(test::g_storage_binds[1].elem == 0);
    CHECK(test::g_storage_binds[1].off == 64);
    test::g_dsl = nullptr;
    dsl->release();
    for (Wrapped* w : {as_wrapped(up), as_wrapped(set)}) release_wrapped(w);
}
