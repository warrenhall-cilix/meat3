// Hand-written struct fixers the generated mirror code calls (see mirror_overrides.txt hw_struct):
//   * VkWriteDescriptorSet: which handles it carries depends on descriptorType, so it cannot be generated.
//     This is the template-free path (vkUpdateDescriptorSets, vkCmdPushDescriptorSet*); descriptor update
//     templates are hand-written commands that call it per entry.
//   * VkDescriptorSetLayoutBinding: pImmutableSamplers is only meaningful for sampler descriptor types.
//   * VkCopyDescriptorSet: plain handles, hand-written only for the GPU-write detector.
// For device A, a VkWriteDescriptorSet's storage descriptors and a VkCopyDescriptorSet's upload-class entries also go to the
// GPU-write detector (runtime.h storage_write_check / storage_copy_check).
// Both rewrite an arena copy `o` in place for device d, like the generated fix_ functions.
#include "generated/mirror_unwrap.h"

namespace wdb::mirror {
namespace {

// Copies in[0..n) to the arena; `edit` rewrites each element for device d.
template <class T, class F>
const T* copy_edit(const T* in, uint32_t n, UnwrapCtx& c, F&& edit) {
    if (!in || n == 0) return in;
    T* out = c.alloc<T>(n);
    if (!out) return nullptr;
    for (uint32_t i = 0; i < n; ++i) {
        out[i] = in[i];
        edit(out[i]);
    }
    return out;
}

}  // namespace

void fixo_VkDescriptorSetLayoutBinding(VkDescriptorSetLayoutBinding* o, uint32_t d, UnwrapCtx& c) {
    // Immutable samplers exist only for these two types; for the rest the pointer is ignored (and may be junk).
    if (o->descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER || o->descriptorType == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER)
        o->pImmutableSamplers = unwrap_harr(o->pImmutableSamplers, o->descriptorCount, d, c);
}

void fixo_VkWriteDescriptorSet(VkWriteDescriptorSet* o, uint32_t d, UnwrapCtx& c) {
    const VkWriteDescriptorSet app = *o;  // the application's handles, for the GPU-write detector once they are validated
    // Push descriptors ignore dstSet (it may be junk): do not touch it.
    o->dstSet = c.ignore_dst_set ? VK_NULL_HANDLE : unwrap_h(o->dstSet, d, c);
    const uint32_t n = o->descriptorCount;
    switch (o->descriptorType) {
        case VK_DESCRIPTOR_TYPE_SAMPLER:
            o->pImageInfo = copy_edit(o->pImageInfo, n, c, [&](VkDescriptorImageInfo& i) {
                i.sampler = unwrap_h(i.sampler, d, c);
                i.imageView = VK_NULL_HANDLE;  // ignored for this type
            });
            break;
        case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
            o->pImageInfo = copy_edit(o->pImageInfo, n, c, [&](VkDescriptorImageInfo& i) {
                i.sampler = unwrap_h(i.sampler, d, c);  // null when the layout has an immutable sampler
                i.imageView = unwrap_h(i.imageView, d, c);
            });
            break;
        case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
        case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
        case VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT:
            o->pImageInfo = copy_edit(o->pImageInfo, n, c, [&](VkDescriptorImageInfo& i) {
                i.sampler = VK_NULL_HANDLE;  // ignored for these types
                i.imageView = unwrap_h(i.imageView, d, c);
            });
            break;
        case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
        case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
            o->pTexelBufferView = unwrap_harr(o->pTexelBufferView, n, d, c);
            break;
        case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
        case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
        case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC:
        case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC:
            o->pBufferInfo = copy_edit(o->pBufferInfo, n, c, [&](VkDescriptorBufferInfo& b) { b.buffer = unwrap_h(b.buffer, d, c); });
            break;
        case VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK:
            break;  // the bytes travel in a pNext VkWriteDescriptorSetInlineUniformBlock: no handles
        default:
            // VK_DESCRIPTOR_TYPE_MUTABLE_EXT is only valid in layouts: a write names the concrete type, which is
            // handled above. Anything else (acceleration structures, QCOM image processing, ...) is hidden in mirror mode.
            c.fail(VK_ERROR_FEATURE_NOT_PRESENT, DropReason::Unsupported);
            return;
    }
    o->pNext = walk_pnext(o->pNext, d, c);
    if (d == 0 && c.ok()) storage_write_check(app, c);
}

void fixo_VkCopyDescriptorSet(VkCopyDescriptorSet* o, uint32_t d, UnwrapCtx& c) {
    const VkCopyDescriptorSet app = *o;
    o->srcSet = unwrap_h(o->srcSet, d, c);
    o->dstSet = unwrap_h(o->dstSet, d, c);
    if (d == 0 && c.ok() && !c.missing) storage_copy_check(app, c);
}

}  // namespace wdb::mirror
