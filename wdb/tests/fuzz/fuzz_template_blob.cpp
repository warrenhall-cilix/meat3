// libFuzzer harness: descriptor update template entries and blob rewriting (src/layer/mirror/template_blob.h). The input
// is a list of 32-byte entries (dstBinding, dstArrayElement, descriptorCount, descriptor type index, offset, stride);
// make_template_info computes the blob extent, which must cover every byte any entry reads, and rewrite_template_blob
// then copies and rewrites a blob of exactly that size (null handles: the arithmetic is what is fuzzed here; handle
// rewriting is covered by tests/unit/test_template_blob.cpp). Linked with the unit tests' runtime stand-ins.
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "layer/mirror/template_blob.h"

using namespace wdb::mirror;

namespace {

constexpr VkDescriptorType kTypes[] = {
    VK_DESCRIPTOR_TYPE_SAMPLER,           VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
    VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,     VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER,   VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER,
    VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,    VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,         VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC,
    VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT,  VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK,
    VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, VK_DESCRIPTOR_TYPE_MUTABLE_EXT,
};
constexpr size_t kMaxBlob = size_t{1} << 20;
constexpr uint64_t kMaxElements = uint64_t{1} << 20;

template <class T>
T take(const uint8_t*& p) {
    T v;
    std::memcpy(&v, p, sizeof v);
    p += sizeof v;
    return v;
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    std::vector<VkDescriptorUpdateTemplateEntry> es;
    const uint8_t* p = data;
    for (size_t k = 0; k + 32 <= size && es.size() < 64; k += 32) {
        VkDescriptorUpdateTemplateEntry e{};
        e.dstBinding = take<uint32_t>(p);
        e.dstArrayElement = take<uint32_t>(p);
        e.descriptorCount = take<uint32_t>(p);
        e.descriptorType = kTypes[take<uint32_t>(p) % (sizeof kTypes / sizeof kTypes[0])];
        e.offset = static_cast<size_t>(take<uint64_t>(p));
        e.stride = static_cast<size_t>(take<uint64_t>(p));
        es.push_back(e);
    }
    VkDescriptorUpdateTemplateCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_UPDATE_TEMPLATE_CREATE_INFO;
    ci.descriptorUpdateEntryCount = static_cast<uint32_t>(es.size());
    ci.pDescriptorUpdateEntries = es.empty() ? nullptr : es.data();
    TemplateInfo t;
    VkDescriptorType bad{};
    if (!make_template_info(ci, &t, &bad)) return 0;
    // The extent must cover the last byte of every element any entry reads (exact arithmetic, no wrap-around).
    for (const VkDescriptorUpdateTemplateEntry& e : t.entries) {
        if (e.descriptorCount == 0) continue;
        unsigned __int128 end;
        if (e.descriptorType == VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK) {
            end = static_cast<unsigned __int128>(e.offset) + e.descriptorCount;
        } else {
            end = static_cast<unsigned __int128>(e.offset) +
                  static_cast<unsigned __int128>(e.descriptorCount - 1) * e.stride + template_elem_size(e.descriptorType);
        }
        if (end > t.extent) std::abort();
        if (e.descriptorType != VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK && e.descriptorCount > kTemplateMaxDescriptors) std::abort();
    }
    // The rewrite visits every element. make_template_info refuses an entry above kTemplateMaxDescriptors (a count of 4
    // billion with stride 0 has a tiny extent but looped for minutes: regress/fuzz_template_blob/count-4g-stride-0); 64
    // entries at that cap would still be a billion elements, so the rewrite is fuzzed only up to kMaxElements in total.
    uint64_t elements = 0;
    for (const VkDescriptorUpdateTemplateEntry& e : t.entries) elements += e.descriptorCount;
    if (t.extent == 0 || t.extent > kMaxBlob || elements > kMaxElements) return 0;
    std::vector<unsigned char> blob(t.extent, 0);
    for (uint32_t d = 0; d < 2; ++d) {
        ArenaScope arena;
        UnwrapCtx c("fuzz", 0);
        const void* out = rewrite_template_blob(t, blob.data(), d, c);
        if (out && std::memcmp(out, blob.data(), blob.size()) != 0) std::abort();  // null handles stay null
    }
    return 0;
}
