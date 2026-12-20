// Descriptor update templates in mirror mode.
//
// vkUpdateDescriptorSetWithTemplate / vkCmdPushDescriptorSetWithTemplate* read the descriptors from an
// application blob (pData) laid out by the template entries (offset, stride, count per binding). The blob holds
// the application's handles (our Wrapped objects). The wrapper of a template keeps a copy of the entries and the
// blob extent (the bytes the template can read); per device the blob is copied into the call's arena and every
// handle in it replaced by that device's real handle, then handed to the device's real update call.
//
// Descriptor types: image-like (VkDescriptorImageInfo; which handles are meaningful depends on the type, exactly
// as in descriptors_unwrap.cpp), texel buffers (VkBufferView), buffers (VkDescriptorBufferInfo), inline uniform
// blocks (raw bytes, descriptorCount = size). Anything else is hidden in mirror mode.
#pragma once

#include <vulkan/vulkan.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#include "layer/mirror/runtime.h"

namespace wdb::mirror {

struct TemplateInfo {
    VkDescriptorUpdateTemplateType type = VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_DESCRIPTOR_SET;
    std::vector<VkDescriptorUpdateTemplateEntry> entries;
    size_t extent = 0;  // bytes of pData the template may read (0 for an empty template)
};

// Bytes of one descriptor in the blob, 0 for a type the layer does not mirror. Inline uniform blocks have no
// element size (descriptorCount is a byte count): handled separately.
inline size_t template_elem_size(VkDescriptorType t) {
    switch (t) {
        case VK_DESCRIPTOR_TYPE_SAMPLER:
        case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
        case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
        case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
        case VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT: return sizeof(VkDescriptorImageInfo);
        case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
        case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER: return sizeof(VkBufferView);
        case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
        case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
        case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC:
        case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC: return sizeof(VkDescriptorBufferInfo);
        default: return 0;
    }
}

// The most descriptors one entry may update. The rewrite visits every element in the application's thread, and with
// stride 0 a count of 4 billion has a tiny extent yet loops for minutes: that freezes the game. No descriptor set layout
// holds that many (RADV's largest set is about 9.6 million descriptors, NVIDIA's and vkd3d-proton's heaps 1 million), so a
// larger count is invalid usage and the template is refused; 2^24 still takes well under a second to rewrite.
inline constexpr uint32_t kTemplateMaxDescriptors = 1u << 24;

// Fills `out` from the application's entries. false (with *bad_type set) when an entry has a descriptor type the
// layer does not mirror; false (*bad_type untouched) when an entry's last byte, offset + (count - 1) * stride + element
// size, does not fit in size_t: wrapped round, the extent would be smaller than what the rewrite then writes; and
// false (*bad_type untouched) when an entry other than an inline uniform block names more than kTemplateMaxDescriptors.
inline bool make_template_info(const VkDescriptorUpdateTemplateCreateInfo& ci, TemplateInfo* out, VkDescriptorType* bad_type) {
    out->type = ci.templateType;
    out->entries.assign(ci.pDescriptorUpdateEntries, ci.pDescriptorUpdateEntries + (ci.pDescriptorUpdateEntries ? ci.descriptorUpdateEntryCount : 0));
    out->extent = 0;
    for (const VkDescriptorUpdateTemplateEntry& e : out->entries) {
        if (e.descriptorCount == 0) continue;
        size_t end;
        if (e.descriptorType == VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK) {
            if (__builtin_add_overflow(e.offset, static_cast<size_t>(e.descriptorCount), &end)) return false;
        } else {
            const size_t es = template_elem_size(e.descriptorType);
            if (es == 0) {
                if (bad_type) *bad_type = e.descriptorType;
                return false;
            }
            if (e.descriptorCount > kTemplateMaxDescriptors) return false;
            size_t span;
            if (__builtin_mul_overflow(static_cast<size_t>(e.descriptorCount - 1), e.stride, &span) ||
                __builtin_add_overflow(e.offset, span, &end) || __builtin_add_overflow(end, es, &end))
                return false;
        }
        if (end > out->extent) out->extent = end;
    }
    return true;
}

namespace detail {
template <class S>
inline S load(const unsigned char* p) {
    S s;
    std::memcpy(&s, p, sizeof s);
    return s;
}
template <class S>
inline void store(unsigned char* p, const S& s) {
    std::memcpy(p, &s, sizeof s);
}
}  // namespace detail

// Copies [data, data + t.extent) into the arena and replaces every handle with its real handle on device d.
// nullptr with c.err set (unsupported type, out of memory) or c.missing set (a handle does not exist on d).
// An empty template returns `data` itself. For device A, the storage descriptors also go to the GPU-write detector
// (runtime.h storage_elems_check; the destination is c.tmpl_set, or c.push_layout / c.push_set for push templates).
inline const void* rewrite_template_blob(const TemplateInfo& t, const void* data, uint32_t d, UnwrapCtx& c) {
    if (t.extent == 0 || !data) return data;
    auto* out = static_cast<unsigned char*>(c.alloc_bytes(t.extent));
    if (!out) return nullptr;
    std::memcpy(out, data, t.extent);
    for (const VkDescriptorUpdateTemplateEntry& e : t.entries) {
        if (e.descriptorCount == 0 || e.descriptorType == VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK) continue;
        for (uint32_t i = 0; i < e.descriptorCount; ++i) {
            unsigned char* p = out + e.offset + static_cast<size_t>(i) * e.stride;
            switch (e.descriptorType) {
                case VK_DESCRIPTOR_TYPE_SAMPLER: {
                    auto ii = detail::load<VkDescriptorImageInfo>(p);
                    ii.sampler = unwrap_h(ii.sampler, d, c);
                    ii.imageView = VK_NULL_HANDLE;  // ignored for this type
                    detail::store(p, ii);
                    break;
                }
                case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER: {
                    auto ii = detail::load<VkDescriptorImageInfo>(p);
                    ii.sampler = unwrap_h(ii.sampler, d, c);  // null when the layout has an immutable sampler
                    ii.imageView = unwrap_h(ii.imageView, d, c);
                    detail::store(p, ii);
                    break;
                }
                case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
                case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
                case VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT: {
                    auto ii = detail::load<VkDescriptorImageInfo>(p);
                    ii.sampler = VK_NULL_HANDLE;  // ignored for these types
                    ii.imageView = unwrap_h(ii.imageView, d, c);
                    detail::store(p, ii);
                    break;
                }
                case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
                case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER: {
                    auto bv = detail::load<VkBufferView>(p);
                    bv = unwrap_h(bv, d, c);
                    detail::store(p, bv);
                    break;
                }
                case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
                case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
                case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC:
                case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC: {
                    auto bi = detail::load<VkDescriptorBufferInfo>(p);
                    bi.buffer = unwrap_h(bi.buffer, d, c);
                    detail::store(p, bi);
                    break;
                }
                default:
                    c.fail(VK_ERROR_FEATURE_NOT_PRESENT, DropReason::Unsupported);
                    return nullptr;
            }
        }
    }
    if (!c.ok()) return nullptr;
    if (d == 0) {
        const auto* app = static_cast<const unsigned char*>(data);
        for (const VkDescriptorUpdateTemplateEntry& e : t.entries) {
            if (e.descriptorCount == 0) continue;  // its offset is outside the extent: app + offset would not be a pointer into pData
            storage_elems_check(c, c.tmpl_set, e.dstBinding, e.dstArrayElement, e.descriptorType, e.descriptorCount, app + e.offset, e.stride);
        }
    }
    return out;
}

}  // namespace wdb::mirror
