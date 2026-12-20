// Dependency recon (Stage 2b P5, WDB_AFR_REPORT): the record hooks (generated/dep_hooks.h). The generated mirror_vkCmd* call
// them in A's pass, after the unwrap validated the handles, only when the command buffer has an access log (CbState::dep), with
// the application's (wrapped) parameters. They run on the recording thread (Vulkan's external synchronisation of the command
// buffer), take no lock, read nothing of the tracker's registry (critique item 12a: what needs an object's description is
// decided at submit) and allocate only when a log first grows. Each samples its own time 1 in 64 calls (dep_rec_us).
//
// Positions: an event takes the recording's work counter before the command's increment; scope-end writes take it at the end
// command. What each command logs: docs/stage2b/P5-recon.wave1.md section 3.2, with the deviations in docs/AFR.md
// "Dependency recon".
#include <vulkan/vulkan.h>

#include <algorithm>

#include "generated/dep_hooks.h"
#include "layer/mirror/chain.h"
#include "layer/mirror/dep_track.h"
#include "layer/mirror/state.h"
#include "layer/mirror/storage_rw.h"

namespace wdb::mirror::dep {
namespace {

inline DepLog* lg(CbState* st) { return static_cast<DepLog*>(st->dep); }
template <class H>
inline const void* key(H h) {
    return h ? static_cast<const void*>(as_wrapped(h)) : nullptr;
}
inline void ev(DepLog* l, const void* res, uint64_t a, uint64_t b, Ev k, uint8_t f, uint16_t aux = 0) {
    if (res) l->push(DepEv{res, a, b, l->work, k, f, aux});
}
inline uint64_t layers(const VkImageSubresourceLayers& s) { return pack_range(s.mipLevel, 1, s.baseArrayLayer, s.layerCount, s.aspectMask); }
inline uint64_t range(const VkImageSubresourceRange& r) { return pack_range(r.baseMipLevel, r.levelCount, r.baseArrayLayer, r.layerCount, r.aspectMask); }
// The destination region of a copy as an area (full coverage of the mip is decided at submit); z / depth are not checked.
inline uint64_t region(const VkOffset3D& o, const VkExtent3D& e) { return pack_area(o.x, o.y, e.width, e.height); }
inline bool host_read(VkBuffer b) { return b && (wflags(as_wrapped(b)) & kFlagHostRead) != 0; }
inline void note_readback(DepLog* l, VkBuffer dst) {
    if (host_read(dst)) l->why = static_cast<uint8_t>(l->why | kWhyReadback);  // where Stage 2a's afr_note_dst forces kCbBoth
}
inline void xfer_done(DepLog* l) {
    ++l->work;
    ++l->xfer_cmds;
}
constexpr uint32_t kMaxRegions = 64;  // above: one bounding event, never full

// A render-type command: counts, and what the bound pipeline may do through descriptors / addresses.
inline void work_cmd(DepLog* l, bool compute) {
    ++l->work;
    if (compute) ++l->dispatches;
    else ++l->draws;
    l->has_render = true;
    const uint8_t pf = l->pipe_flags[compute ? 1 : 0];
    if (pf & kFlagPipeUav) ++l->uav_cmds;
    if (pf & kFlagPipeBda) ++l->bda_cmds;
}

// ---- transfers -----------------------------------------------------------------------------------------------------------
template <class R>
void copy_buffer(DepLog* l, VkBuffer src, VkBuffer dst, uint32_t n, const R* rg) {
    note_readback(l, dst);
    if (n > kMaxRegions) {
        uint64_t s0 = UINT64_MAX, s1 = 0, d0 = UINT64_MAX, d1 = 0;
        for (uint32_t i = 0; i < n; ++i) {
            s0 = std::min<uint64_t>(s0, rg[i].srcOffset), s1 = std::max<uint64_t>(s1, rg[i].srcOffset + rg[i].size);
            d0 = std::min<uint64_t>(d0, rg[i].dstOffset), d1 = std::max<uint64_t>(d1, rg[i].dstOffset + rg[i].size);
        }
        ev(l, key(src), s0, s1 - s0, Ev::Read, kEvBuffer | kEvXferSrc);
        ev(l, key(dst), d0, d1 - d0, Ev::Write, kEvBuffer | kEvDerived);
    } else {
        for (uint32_t i = 0; rg && i < n; ++i) {
            ev(l, key(src), rg[i].srcOffset, rg[i].size, Ev::Read, kEvBuffer | kEvXferSrc);
            ev(l, key(dst), rg[i].dstOffset, rg[i].size, Ev::Write, kEvBuffer | kEvFull | kEvDerived);
        }
    }
    xfer_done(l);
}

// Image to image (copy, resolve): per region the source read, then the destination write (derived; full when the region
// covers the mip, decided at submit).
template <class R>
void copy_image(DepLog* l, VkImage src, VkImage dst, uint32_t n, const R* rg) {
    if (n > kMaxRegions || !rg) {
        ev(l, key(src), pack_range(0, kRemainingMips, 0, kRemainingLayers, 0), 0, Ev::Read, kEvXferSrc);
        ev(l, key(dst), pack_range(0, kRemainingMips, 0, kRemainingLayers, 0), 0, Ev::Write, kEvDerived);
    } else {
        for (uint32_t i = 0; i < n; ++i) {
            ev(l, key(src), layers(rg[i].srcSubresource), 0, Ev::Read, kEvXferSrc);
            ev(l, key(dst), layers(rg[i].dstSubresource), region(rg[i].dstOffset, rg[i].extent), Ev::Write, kEvDerived);
        }
    }
    xfer_done(l);
}

template <class R>
void blit_image(DepLog* l, VkImage src, VkImage dst, uint32_t n, const R* rg) {
    if (n > kMaxRegions || !rg) {
        ev(l, key(src), pack_range(0, kRemainingMips, 0, kRemainingLayers, 0), 0, Ev::Read, kEvXferSrc);
        ev(l, key(dst), pack_range(0, kRemainingMips, 0, kRemainingLayers, 0), 0, Ev::Write, kEvDerived);
    } else {
        for (uint32_t i = 0; i < n; ++i) {
            const VkOffset3D a = rg[i].dstOffsets[0], b = rg[i].dstOffsets[1];
            const VkOffset3D lo{std::min(a.x, b.x), std::min(a.y, b.y), std::min(a.z, b.z)};
            const VkExtent3D ex{static_cast<uint32_t>(std::abs(b.x - a.x)), static_cast<uint32_t>(std::abs(b.y - a.y)), static_cast<uint32_t>(std::abs(b.z - a.z))};
            ev(l, key(src), layers(rg[i].srcSubresource), 0, Ev::Read, kEvXferSrc);
            ev(l, key(dst), layers(rg[i].dstSubresource), region(lo, ex), Ev::Write, kEvDerived);
        }
    }
    xfer_done(l);
}

// Buffer to image: the buffer read is open-ended (its byte length needs the format; it touches the segment that contains the
// offset, docs/AFR.md), the image write derived.
template <class R>
void buffer_to_image(DepLog* l, VkBuffer src, VkImage dst, uint32_t n, const R* rg) {
    if (n > kMaxRegions || !rg) {
        ev(l, key(src), rg && n ? rg[0].bufferOffset : 0, kWholeSize, Ev::Read, kEvBuffer | kEvXferSrc | kEvOpenEnded);
        ev(l, key(dst), pack_range(0, kRemainingMips, 0, kRemainingLayers, 0), 0, Ev::Write, kEvDerived);
    } else {
        for (uint32_t i = 0; i < n; ++i) {
            ev(l, key(src), rg[i].bufferOffset, kWholeSize, Ev::Read, kEvBuffer | kEvXferSrc | kEvOpenEnded);
            ev(l, key(dst), layers(rg[i].imageSubresource), region(rg[i].imageOffset, rg[i].imageExtent), Ev::Write, kEvDerived);
        }
    }
    xfer_done(l);
}

// Image to buffer: the bytes written are the region's texels (tightly packed) at the source image's texel block, which the
// tracker knows (kAuxTexels).
template <class R>
void image_to_buffer(DepLog* l, VkImage src, VkBuffer dst, uint32_t n, const R* rg) {
    note_readback(l, dst);
    for (uint32_t i = 0; rg && i < std::min(n, kMaxRegions); ++i) {
        ev(l, key(src), layers(rg[i].imageSubresource), 0, Ev::Read, kEvXferSrc);
        const VkExtent3D& e = rg[i].imageExtent;
        ev(l, key(dst), rg[i].bufferOffset, pack_extent(e.width, e.height, e.depth, rg[i].imageSubresource.layerCount), Ev::Write,
           kEvBuffer | kEvFull | kEvDerived, kAuxTexels);
    }
    if (n > kMaxRegions) {  // the rest: the whole buffer from the first offset, not derived from a known source
        ev(l, key(src), pack_range(0, kRemainingMips, 0, kRemainingLayers, 0), 0, Ev::Read, kEvXferSrc);
        ev(l, key(dst), rg[kMaxRegions].bufferOffset, kWholeSize, Ev::Write, kEvBuffer | kEvDerived);
    }
    xfer_done(l);
}

// ---- barriers ------------------------------------------------------------------------------------------------------------
// Image barriers carry their range and what their masks and old layout say (dep_logic.h barrier_bits); buffer barriers their
// range. Global memory barriers name no resource and are not logged (vkd3d-proton's buffer transitions: buffer UAV writes are a
// blind spot, docs/AFR.md).
template <class IB, class BB>
void barriers(DepLog* l, uint32_t nb, const BB* bb, uint32_t ni, const IB* ib) {
    for (uint32_t i = 0; ib && i < ni; ++i)
        ev(l, key(ib[i].image), range(ib[i].subresourceRange), pack_layouts(static_cast<uint32_t>(ib[i].oldLayout), static_cast<uint32_t>(ib[i].newLayout)),
           Ev::Barrier, 0,
           barrier_bits(ib[i].srcAccessMask, ib[i].dstAccessMask, ib[i].oldLayout == VK_IMAGE_LAYOUT_UNDEFINED,
                        ib[i].srcQueueFamilyIndex != ib[i].dstQueueFamilyIndex && ib[i].srcQueueFamilyIndex != VK_QUEUE_FAMILY_IGNORED &&
                            ib[i].dstQueueFamilyIndex != VK_QUEUE_FAMILY_IGNORED));
    for (uint32_t i = 0; bb && i < nb; ++i)
        ev(l, key(bb[i].buffer), bb[i].offset, bb[i].size == VK_WHOLE_SIZE ? kWholeSize : bb[i].size, Ev::Barrier, kEvBuffer,
           barrier_bits(bb[i].srcAccessMask, bb[i].dstAccessMask, false));
}
void dep_info(DepLog* l, const VkDependencyInfo* d) {
    if (!d) return;
    barriers(l, d->bufferMemoryBarrierCount, d->pBufferMemoryBarriers, d->imageMemoryBarrierCount, d->pImageMemoryBarriers);
}

// ---- render scopes ---------------------------------------------------------------------------------------------------------
bool read_only_layout(VkImageLayout x) {
    switch (x) {
        case VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL:
        case VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL:
        case VK_IMAGE_LAYOUT_STENCIL_READ_ONLY_OPTIMAL:
        case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
        case VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL: return true;
        default: return false;
    }
}

// One dynamic-rendering attachment at scope begin: the load, and what the end will do. info: pack_att() of the aspects this
// attachment covers and the layers the instance renders (layerCount / viewMask), so that a load of one aspect of a combined
// depth / stencil view, or of some layers of a layered view, is not taken for a discard of all of it.
void begin_att(DepLog* l, const VkRenderingAttachmentInfo* a, uint64_t area, bool resuming, bool depth_slot, uint64_t info) {
    if (!a || !a->imageView) return;
    Scope& sc = l->scope;
    const void* v = key(a->imageView);
    const bool ro = read_only_layout(a->imageLayout);
    // LOAD reads the old contents; NONE keeps them (no access, and with storeOp NONE they survive): both may-read.
    const bool keeps = ro || load_keeps(static_cast<uint32_t>(a->loadOp));
    // Depth and stencil on one view: one attachment (a load of either aspect is a load).
    if (depth_slot)
        for (uint32_t i = 0; i < sc.n; ++i)
            if (sc.att[i].view == v) {
                if (!resuming && keeps) ev(l, v, area, info, Ev::Read, kEvView);
                const AttEnd e = att_end(static_cast<uint32_t>(a->storeOp), ro);
                sc.att[i].store = sc.att[i].store || e == AttEnd::Write;
                sc.att[i].keep = sc.att[i].keep && e == AttEnd::Keep;  // both aspects must keep it
                return;
            }
    if (!resuming) ev(l, v, area, info, keeps ? Ev::Read : Ev::Discard, kEvView);  // CLEAR / DONT_CARE: undefined where the area covers it
    if (sc.n < Scope::kMax) {
        Scope::Att& t = sc.att[sc.n++];
        t.view = v;
        t.resolve = (a->resolveMode != VK_RESOLVE_MODE_NONE && a->resolveImageView) ? key(a->resolveImageView) : nullptr;
        const AttEnd e = att_end(static_cast<uint32_t>(a->storeOp), ro);
        t.store = e == AttEnd::Write;
        t.keep = e == AttEnd::Keep;
        t.info = info;
    }
}

void begin_rendering(DepLog* l, const VkRenderingInfo* ri) {
    if (!ri) return;
    Scope& sc = l->scope;
    sc = Scope{};
    sc.area = pack_area(ri->renderArea.offset.x, ri->renderArea.offset.y, ri->renderArea.extent.width, ri->renderArea.extent.height);
    sc.suspending = (ri->flags & VK_RENDERING_SUSPENDING_BIT) != 0;
    const bool resuming = (ri->flags & VK_RENDERING_RESUMING_BIT) != 0;
    const uint32_t layers = rendered_layers(ri->layerCount, ri->viewMask);
    for (uint32_t i = 0; ri->pColorAttachments && i < ri->colorAttachmentCount; ++i)
        begin_att(l, &ri->pColorAttachments[i], sc.area, resuming, false, pack_att(0, 0, layers));
    l->scope_colors = sc.n;
    // The aspects of a combined depth / stencil view: depth from pDepthAttachment, stencil from pStencilAttachment (same view).
    const VkRenderingAttachmentInfo* da = ri->pDepthAttachment && ri->pDepthAttachment->imageView ? ri->pDepthAttachment : nullptr;
    const VkRenderingAttachmentInfo* sa = ri->pStencilAttachment && ri->pStencilAttachment->imageView ? ri->pStencilAttachment : nullptr;
    const bool same = da && sa && da->imageView == sa->imageView;
    constexpr uint32_t kD = VK_IMAGE_ASPECT_DEPTH_BIT, kS = VK_IMAGE_ASPECT_STENCIL_BIT;
    begin_att(l, da, sc.area, resuming, true, pack_att(same ? kD | kS : kD, 0, layers));
    begin_att(l, sa, sc.area, resuming, true, pack_att(same ? kD | kS : kS, 0, layers));
    l->in_render = true;
    l->has_render = true;
    ++l->work;
}

void end_rendering(DepLog* l) {
    Scope& sc = l->scope;
    for (uint32_t i = 0; i < sc.n; ++i) {
        const Scope::Att& t = sc.att[i];
        if (t.store) ev(l, t.view, sc.area, t.info, Ev::Write, kEvView | kEvRender);
        else if (!t.keep) ev(l, t.view, sc.area, t.info, Ev::Discard, kEvView);  // DONT_CARE, or NONE in a writable layout (att_end)
        if (t.resolve) ev(l, t.resolve, sc.area, pack_att(0, att_base_layer(t.info), att_layers(t.info)), Ev::Write, kEvView | kEvRender | kEvFull);
    }
    sc = Scope{};
    l->scope_colors = 0;
    l->in_render = false;
}

void begin_render_pass(DepLog* l, const VkRenderPassBeginInfo* bi) {
    if (!bi) return;
    Scope& sc = l->scope;
    sc = Scope{};
    sc.area = pack_area(bi->renderArea.offset.x, bi->renderArea.offset.y, bi->renderArea.extent.width, bi->renderArea.extent.height);
    sc.fb = key(bi->framebuffer);
    sc.rp = key(bi->renderPass);
    const auto rpk = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(sc.rp));
    // Imageless framebuffer: the views come with the begin; otherwise the tracker expands the framebuffer's attachments.
    if (const auto* ab = reinterpret_cast<const VkRenderPassAttachmentBeginInfo*>(find_chain_node(bi->pNext, VK_STRUCTURE_TYPE_RENDER_PASS_ATTACHMENT_BEGIN_INFO))) {
        for (uint32_t i = 0; ab->pAttachments && i < ab->attachmentCount; ++i) {
            ev(l, key(ab->pAttachments[i]), sc.area, rpk, Ev::RpLoad, kEvView, static_cast<uint16_t>(i));
            if (sc.n < Scope::kMax) sc.att[sc.n++] = Scope::Att{key(ab->pAttachments[i]), nullptr, false};
        }
    } else {
        ev(l, sc.fb, sc.area, rpk, Ev::RpLoad, kEvFb, kAuxAllAttachments);
    }
    l->in_render = true;
    l->has_render = true;
    ++l->work;
}

void end_render_pass(DepLog* l) {
    Scope& sc = l->scope;
    const auto rpk = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(sc.rp));
    if (sc.n > 0) {
        for (uint32_t i = 0; i < sc.n; ++i) ev(l, sc.att[i].view, sc.area, rpk, Ev::RpStore, kEvView, static_cast<uint16_t>(i));
    } else if (sc.fb) {
        ev(l, sc.fb, sc.area, rpk, Ev::RpStore, kEvFb, kAuxAllAttachments);
    }
    sc = Scope{};
    l->in_render = false;
}

// ---- reads at bind time ------------------------------------------------------------------------------------------------------
void vertex_buffers(DepLog* l, uint32_t n, const VkBuffer* b, const VkDeviceSize* off, const VkDeviceSize* sizes) {
    for (uint32_t i = 0; b && off && i < n; ++i) {
        if (!b[i]) continue;
        const bool sized = sizes && sizes[i] != VK_WHOLE_SIZE;
        ev(l, key(b[i]), off[i], sized ? sizes[i] : kWholeSize, Ev::Read, sized ? kEvBuffer : kEvBuffer | kEvOpenEnded);
    }
}

void push_writes(DepLog* l, uint32_t n, const VkWriteDescriptorSet* w) {
    for (uint32_t i = 0; w && i < n; ++i) {
        const VkWriteDescriptorSet& x = w[i];
        switch (x.descriptorType) {
            case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
            case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
            case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
            case VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT:
                for (uint32_t k = 0; x.pImageInfo && k < x.descriptorCount; ++k)
                    if (x.pImageInfo[k].imageView) {
                        ev(l, key(x.pImageInfo[k].imageView), 0, 0, Ev::Read, kEvView);
                        ++l->push_reads;
                    }
                break;
            case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
            case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
            case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC:
            case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC:
                for (uint32_t k = 0; x.pBufferInfo && k < x.descriptorCount; ++k)
                    if (x.pBufferInfo[k].buffer) {
                        const VkDescriptorBufferInfo& bi = x.pBufferInfo[k];
                        ev(l, key(bi.buffer), bi.offset, bi.range == VK_WHOLE_SIZE ? kWholeSize : bi.range, Ev::Read, kEvBuffer);
                        ++l->push_reads;
                    }
                break;
            default: break;  // texel buffer views, inline uniform blocks, samplers: not tracked
        }
    }
}

void bind_sets(DepLog* l, uint32_t n, const VkDescriptorSet* sets) {
    for (uint32_t i = 0; sets && i < n; ++i) {
        const Wrapped* s = sets[i] ? as_wrapped(sets[i]) : nullptr;
        const auto* e = s ? static_cast<const DescSetExt*>(s->ext) : nullptr;
        if (e && e->layout && e->layout->bindless()) ++l->bindless_binds;
    }
}

void indirect(DepLog* l, bool compute, VkBuffer buf, VkDeviceSize off, uint32_t n, uint32_t stride, uint32_t size, VkBuffer cnt, VkDeviceSize cnt_off) {
    const uint64_t len = n ? static_cast<uint64_t>(n - 1) * stride + size : 0;
    if (len) ev(l, key(buf), off, len, Ev::Read, kEvBuffer);
    if (cnt) ev(l, key(cnt), cnt_off, 4, Ev::Read, kEvBuffer);
    work_cmd(l, compute);
}

}  // namespace

// ---- the hooks -------------------------------------------------------------------------------------------------------------------
#define HOOK DepLog* l = lg(st); const HookClock wd_hc(l)

void rec_draw(CbState* st) { HOOK; work_cmd(l, false); }
void note_bufw(CbState* st) {
    if (DepLog* l = lg(st)) l->why = static_cast<uint8_t>(l->why | kWhyBufWrite);
}
void rec_dispatch(CbState* st) { HOOK; work_cmd(l, true); }

void rec_CmdDrawIndirect(CbState* st, VkBuffer b, VkDeviceSize off, uint32_t n, uint32_t stride) { HOOK; indirect(l, false, b, off, n, stride, 16, VK_NULL_HANDLE, 0); }
void rec_CmdDrawIndexedIndirect(CbState* st, VkBuffer b, VkDeviceSize off, uint32_t n, uint32_t stride) { HOOK; indirect(l, false, b, off, n, stride, 20, VK_NULL_HANDLE, 0); }
void rec_CmdDrawIndirectCount(CbState* st, VkBuffer b, VkDeviceSize off, VkBuffer c, VkDeviceSize co, uint32_t n, uint32_t stride) { HOOK; indirect(l, false, b, off, n, stride, 16, c, co); }
void rec_CmdDrawIndirectCountKHR(CbState* st, VkBuffer b, VkDeviceSize off, VkBuffer c, VkDeviceSize co, uint32_t n, uint32_t stride) { HOOK; indirect(l, false, b, off, n, stride, 16, c, co); }
void rec_CmdDrawIndexedIndirectCount(CbState* st, VkBuffer b, VkDeviceSize off, VkBuffer c, VkDeviceSize co, uint32_t n, uint32_t stride) { HOOK; indirect(l, false, b, off, n, stride, 20, c, co); }
void rec_CmdDrawIndexedIndirectCountKHR(CbState* st, VkBuffer b, VkDeviceSize off, VkBuffer c, VkDeviceSize co, uint32_t n, uint32_t stride) { HOOK; indirect(l, false, b, off, n, stride, 20, c, co); }
void rec_CmdDrawMeshTasksIndirectEXT(CbState* st, VkBuffer b, VkDeviceSize off, uint32_t n, uint32_t stride) { HOOK; indirect(l, false, b, off, n, stride, 12, VK_NULL_HANDLE, 0); }
void rec_CmdDrawMeshTasksIndirectCountEXT(CbState* st, VkBuffer b, VkDeviceSize off, VkBuffer c, VkDeviceSize co, uint32_t n, uint32_t stride) { HOOK; indirect(l, false, b, off, n, stride, 12, c, co); }
void rec_CmdDispatchIndirect(CbState* st, VkBuffer b, VkDeviceSize off) { HOOK; indirect(l, true, b, off, 1, 0, 12, VK_NULL_HANDLE, 0); }
void rec_CmdDrawIndirectByteCountEXT(CbState* st, uint32_t, uint32_t, VkBuffer counter, VkDeviceSize counter_off, uint32_t, uint32_t) {
    HOOK;
    ev(l, key(counter), counter_off, 4, Ev::Read, kEvBuffer);
    work_cmd(l, false);
}

void rec_CmdCopyBuffer(CbState* st, VkBuffer src, VkBuffer dst, uint32_t n, const VkBufferCopy* rg) { HOOK; copy_buffer(l, src, dst, n, rg); }
void rec_CmdCopyBuffer2(CbState* st, const VkCopyBufferInfo2* i) { HOOK; if (i) copy_buffer(l, i->srcBuffer, i->dstBuffer, i->regionCount, i->pRegions); }
void rec_CmdCopyBuffer2KHR(CbState* st, const VkCopyBufferInfo2* i) { rec_CmdCopyBuffer2(st, i); }
void rec_CmdCopyImage(CbState* st, VkImage src, VkImageLayout, VkImage dst, VkImageLayout, uint32_t n, const VkImageCopy* rg) { HOOK; copy_image(l, src, dst, n, rg); }
void rec_CmdCopyImage2(CbState* st, const VkCopyImageInfo2* i) { HOOK; if (i) copy_image(l, i->srcImage, i->dstImage, i->regionCount, i->pRegions); }
void rec_CmdCopyImage2KHR(CbState* st, const VkCopyImageInfo2* i) { rec_CmdCopyImage2(st, i); }
void rec_CmdResolveImage(CbState* st, VkImage src, VkImageLayout, VkImage dst, VkImageLayout, uint32_t n, const VkImageResolve* rg) { HOOK; copy_image(l, src, dst, n, rg); }
void rec_CmdResolveImage2(CbState* st, const VkResolveImageInfo2* i) { HOOK; if (i) copy_image(l, i->srcImage, i->dstImage, i->regionCount, i->pRegions); }
void rec_CmdResolveImage2KHR(CbState* st, const VkResolveImageInfo2* i) { rec_CmdResolveImage2(st, i); }
void rec_CmdBlitImage(CbState* st, VkImage src, VkImageLayout, VkImage dst, VkImageLayout, uint32_t n, const VkImageBlit* rg, VkFilter) { HOOK; blit_image(l, src, dst, n, rg); }
void rec_CmdBlitImage2(CbState* st, const VkBlitImageInfo2* i) { HOOK; if (i) blit_image(l, i->srcImage, i->dstImage, i->regionCount, i->pRegions); }
void rec_CmdBlitImage2KHR(CbState* st, const VkBlitImageInfo2* i) { rec_CmdBlitImage2(st, i); }
void rec_CmdCopyBufferToImage(CbState* st, VkBuffer src, VkImage dst, VkImageLayout, uint32_t n, const VkBufferImageCopy* rg) { HOOK; buffer_to_image(l, src, dst, n, rg); }
void rec_CmdCopyBufferToImage2(CbState* st, const VkCopyBufferToImageInfo2* i) { HOOK; if (i) buffer_to_image(l, i->srcBuffer, i->dstImage, i->regionCount, i->pRegions); }
void rec_CmdCopyBufferToImage2KHR(CbState* st, const VkCopyBufferToImageInfo2* i) { rec_CmdCopyBufferToImage2(st, i); }
void rec_CmdCopyImageToBuffer(CbState* st, VkImage src, VkImageLayout, VkBuffer dst, uint32_t n, const VkBufferImageCopy* rg) { HOOK; image_to_buffer(l, src, dst, n, rg); }
void rec_CmdCopyImageToBuffer2(CbState* st, const VkCopyImageToBufferInfo2* i) { HOOK; if (i) image_to_buffer(l, i->srcImage, i->dstBuffer, i->regionCount, i->pRegions); }
void rec_CmdCopyImageToBuffer2KHR(CbState* st, const VkCopyImageToBufferInfo2* i) { rec_CmdCopyImageToBuffer2(st, i); }

// Clears, fills and updates: replicated full writes (no source). A depth / stencil clear of one aspect counts as full (the
// record side does not know the format's aspects).
void rec_CmdClearColorImage(CbState* st, VkImage img, VkImageLayout, const VkClearColorValue*, uint32_t n, const VkImageSubresourceRange* r) {
    HOOK;
    for (uint32_t i = 0; r && i < n; ++i) ev(l, key(img), range(r[i]), 0, Ev::Write, kEvFull);
    xfer_done(l);
}
void rec_CmdClearDepthStencilImage(CbState* st, VkImage img, VkImageLayout, const VkClearDepthStencilValue*, uint32_t n, const VkImageSubresourceRange* r) {
    HOOK;
    for (uint32_t i = 0; r && i < n; ++i) ev(l, key(img), range(r[i]), 0, Ev::Write, kEvFull);
    xfer_done(l);
}
void rec_CmdFillBuffer(CbState* st, VkBuffer dst, VkDeviceSize off, VkDeviceSize size, uint32_t) {
    HOOK;
    note_readback(l, dst);
    ev(l, key(dst), off, size == VK_WHOLE_SIZE ? kWholeSize : size, Ev::Write, kEvBuffer | kEvFull);
    xfer_done(l);
}
void rec_CmdUpdateBuffer(CbState* st, VkBuffer dst, VkDeviceSize off, VkDeviceSize size, const void*) {
    HOOK;
    note_readback(l, dst);
    ev(l, key(dst), off, size, Ev::Write, kEvBuffer | kEvFull);
    xfer_done(l);
}

// Render-origin buffer writes (critique item 3): they depend on queries / work only the frame's owner executes.
void rec_CmdCopyQueryPoolResults(CbState* st, VkQueryPool, uint32_t, uint32_t n, VkBuffer dst, VkDeviceSize off, VkDeviceSize stride, VkQueryResultFlags flags) {
    HOOK;
    note_readback(l, dst);
    const uint64_t elem = (flags & VK_QUERY_RESULT_64_BIT) ? 8 : 4;
    const uint64_t per = elem * ((flags & VK_QUERY_RESULT_WITH_AVAILABILITY_BIT) ? 2 : 1);
    const uint64_t len = n ? static_cast<uint64_t>(n - 1) * stride + per : 0;
    if (len) ev(l, key(dst), off, len, Ev::Write, kEvBuffer | kEvFull | kEvRender);
    ++l->query_copies;
    l->why = static_cast<uint8_t>(l->why | kWhyQuery);
    ++l->work;
}
void rec_CmdWriteBufferMarkerAMD(CbState* st, VkPipelineStageFlagBits, VkBuffer dst, VkDeviceSize off, uint32_t) {
    HOOK;
    note_readback(l, dst);
    ev(l, key(dst), off, 4, Ev::Write, kEvBuffer | kEvFull | kEvRender);
    ++l->work;
}
void rec_CmdWriteBufferMarker2AMD(CbState* st, VkPipelineStageFlags2, VkBuffer dst, VkDeviceSize off, uint32_t m) {
    rec_CmdWriteBufferMarkerAMD(st, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, dst, off, m);
}

void rec_CmdBeginRendering(CbState* st, const VkRenderingInfo* ri) { HOOK; begin_rendering(l, ri); }
void rec_CmdBeginRenderingKHR(CbState* st, const VkRenderingInfo* ri) { rec_CmdBeginRendering(st, ri); }
void rec_CmdEndRendering(CbState* st) { HOOK; end_rendering(l); }
void rec_CmdEndRenderingKHR(CbState* st) { rec_CmdEndRendering(st); }
void rec_CmdBeginRenderPass(CbState* st, const VkRenderPassBeginInfo* bi, VkSubpassContents) { HOOK; begin_render_pass(l, bi); }
void rec_CmdBeginRenderPass2(CbState* st, const VkRenderPassBeginInfo* bi, const VkSubpassBeginInfo*) { HOOK; begin_render_pass(l, bi); }
void rec_CmdBeginRenderPass2KHR(CbState* st, const VkRenderPassBeginInfo* bi, const VkSubpassBeginInfo* si) { rec_CmdBeginRenderPass2(st, bi, si); }
void rec_CmdEndRenderPass(CbState* st) { HOOK; end_render_pass(l); }
void rec_CmdEndRenderPass2(CbState* st, const VkSubpassEndInfo*) { HOOK; end_render_pass(l); }
void rec_CmdEndRenderPass2KHR(CbState* st, const VkSubpassEndInfo* e) { rec_CmdEndRenderPass2(st, e); }

// Inside a dynamic rendering scope: the cleared attachments (colour by index, depth / stencil by aspect). Legacy render passes
// are not resolved here (the subpass's attachment numbering is in the render pass): documented.
void rec_CmdClearAttachments(CbState* st, uint32_t n, const VkClearAttachment* a, uint32_t nrect, const VkClearRect* r) {
    HOOK;
    const Scope& sc = l->scope;
    const uint64_t area = (nrect == 1 && r) ? pack_area(r[0].rect.offset.x, r[0].rect.offset.y, r[0].rect.extent.width, r[0].rect.extent.height) : 0;
    for (uint32_t i = 0; a && i < n && !sc.fb; ++i) {
        const void* v = nullptr;
        if (a[i].aspectMask & VK_IMAGE_ASPECT_COLOR_BIT) {
            if (a[i].colorAttachment < l->scope_colors) v = sc.att[a[i].colorAttachment].view;
        } else if (sc.n > l->scope_colors) {
            v = sc.att[l->scope_colors].view;
        }
        // The rectangle's layers (relative to the attachment's view) and the aspects cleared.
        if (v) ev(l, v, area, nrect == 1 && r ? pack_att(a[i].aspectMask, r[0].baseArrayLayer, r[0].layerCount) : 0, Ev::Write, kEvView | kEvRender);
    }
    ++l->work;
}

void rec_CmdPipelineBarrier(CbState* st, VkPipelineStageFlags, VkPipelineStageFlags, VkDependencyFlags, uint32_t, const VkMemoryBarrier*, uint32_t nb,
                            const VkBufferMemoryBarrier* bb, uint32_t ni, const VkImageMemoryBarrier* ib) {
    HOOK;
    barriers(l, nb, bb, ni, ib);
}
void rec_CmdPipelineBarrier2(CbState* st, const VkDependencyInfo* d) { HOOK; dep_info(l, d); }
void rec_CmdPipelineBarrier2KHR(CbState* st, const VkDependencyInfo* d) { rec_CmdPipelineBarrier2(st, d); }
void rec_CmdWaitEvents(CbState* st, uint32_t, const VkEvent*, VkPipelineStageFlags, VkPipelineStageFlags, uint32_t, const VkMemoryBarrier*, uint32_t nb,
                       const VkBufferMemoryBarrier* bb, uint32_t ni, const VkImageMemoryBarrier* ib) {
    HOOK;
    l->why = static_cast<uint8_t>(l->why | kWhyEvent);
    barriers(l, nb, bb, ni, ib);
}
void rec_CmdWaitEvents2(CbState* st, uint32_t n, const VkEvent*, const VkDependencyInfo* d) {
    HOOK;
    l->why = static_cast<uint8_t>(l->why | kWhyEvent);
    for (uint32_t i = 0; d && i < n; ++i) dep_info(l, &d[i]);
}
void rec_CmdWaitEvents2KHR(CbState* st, uint32_t n, const VkEvent* e, const VkDependencyInfo* d) { rec_CmdWaitEvents2(st, n, e, d); }

void rec_CmdBindPipeline(CbState* st, VkPipelineBindPoint bp, VkPipeline p) {
    HOOK;
    const uint8_t f = p ? static_cast<uint8_t>(wflags(as_wrapped(p)) & (kFlagPipeUav | kFlagPipeBda)) : 0;
    if (bp == VK_PIPELINE_BIND_POINT_COMPUTE) l->pipe_flags[1] = f;
    else if (bp == VK_PIPELINE_BIND_POINT_GRAPHICS) l->pipe_flags[0] = f;
}
void rec_CmdBindVertexBuffers(CbState* st, uint32_t, uint32_t n, const VkBuffer* b, const VkDeviceSize* off) { HOOK; vertex_buffers(l, n, b, off, nullptr); }
void rec_CmdBindVertexBuffers2(CbState* st, uint32_t, uint32_t n, const VkBuffer* b, const VkDeviceSize* off, const VkDeviceSize* sz, const VkDeviceSize*) {
    HOOK;
    vertex_buffers(l, n, b, off, sz);
}
void rec_CmdBindVertexBuffers2EXT(CbState* st, uint32_t f, uint32_t n, const VkBuffer* b, const VkDeviceSize* off, const VkDeviceSize* sz, const VkDeviceSize* s) {
    rec_CmdBindVertexBuffers2(st, f, n, b, off, sz, s);
}
void rec_CmdBindIndexBuffer(CbState* st, VkBuffer b, VkDeviceSize off, VkIndexType) { HOOK; ev(l, key(b), off, kWholeSize, Ev::Read, kEvBuffer | kEvOpenEnded); }
void rec_CmdBindIndexBuffer2(CbState* st, VkBuffer b, VkDeviceSize off, VkDeviceSize size, VkIndexType) {
    HOOK;
    const bool sized = size != VK_WHOLE_SIZE;
    ev(l, key(b), off, sized ? size : kWholeSize, Ev::Read, sized ? kEvBuffer : kEvBuffer | kEvOpenEnded);
}
void rec_CmdBindIndexBuffer2KHR(CbState* st, VkBuffer b, VkDeviceSize off, VkDeviceSize size, VkIndexType t) { rec_CmdBindIndexBuffer2(st, b, off, size, t); }

void rec_CmdBindDescriptorSets(CbState* st, VkPipelineBindPoint, VkPipelineLayout, uint32_t, uint32_t n, const VkDescriptorSet* s, uint32_t, const uint32_t*) {
    HOOK;
    bind_sets(l, n, s);
}
void rec_CmdBindDescriptorSets2(CbState* st, const VkBindDescriptorSetsInfo* i) {
    HOOK;
    if (i) bind_sets(l, i->descriptorSetCount, i->pDescriptorSets);
}
void rec_CmdBindDescriptorSets2KHR(CbState* st, const VkBindDescriptorSetsInfo* i) { rec_CmdBindDescriptorSets2(st, i); }
void rec_CmdPushDescriptorSet(CbState* st, VkPipelineBindPoint, VkPipelineLayout, uint32_t, uint32_t n, const VkWriteDescriptorSet* w) { HOOK; push_writes(l, n, w); }
void rec_CmdPushDescriptorSetKHR(CbState* st, VkPipelineBindPoint bp, VkPipelineLayout pl, uint32_t s, uint32_t n, const VkWriteDescriptorSet* w) {
    rec_CmdPushDescriptorSet(st, bp, pl, s, n, w);
}
void rec_CmdPushDescriptorSet2(CbState* st, const VkPushDescriptorSetInfo* i) {
    HOOK;
    if (i) push_writes(l, i->descriptorWriteCount, i->pDescriptorWrites);
}
void rec_CmdPushDescriptorSet2KHR(CbState* st, const VkPushDescriptorSetInfo* i) { rec_CmdPushDescriptorSet2(st, i); }

void rec_CmdBindTransformFeedbackBuffersEXT(CbState* st, uint32_t, uint32_t n, const VkBuffer* b, const VkDeviceSize* off, const VkDeviceSize* sz) {
    HOOK;
    for (uint32_t i = 0; b && off && i < n; ++i)
        if (b[i]) ev(l, key(b[i]), off[i], (sz && sz[i] != VK_WHOLE_SIZE) ? sz[i] : kWholeSize, Ev::Write, kEvBuffer | kEvFull | kEvRender);
}
void rec_CmdBeginTransformFeedbackEXT(CbState* st, uint32_t, uint32_t n, const VkBuffer* b, const VkDeviceSize* off) {
    HOOK;
    for (uint32_t i = 0; b && i < n; ++i)
        if (b[i]) ev(l, key(b[i]), off ? off[i] : 0, 4, Ev::Read, kEvBuffer);
}
void rec_CmdEndTransformFeedbackEXT(CbState* st, uint32_t, uint32_t n, const VkBuffer* b, const VkDeviceSize* off) {
    HOOK;
    for (uint32_t i = 0; b && i < n; ++i)
        if (b[i]) ev(l, key(b[i]), off ? off[i] : 0, 4, Ev::Write, kEvBuffer | kEvFull | kEvRender);
}
void rec_CmdBeginConditionalRenderingEXT(CbState* st, const VkConditionalRenderingBeginInfoEXT* i) {
    HOOK;
    if (i) ev(l, key(i->buffer), i->offset, 4, Ev::Read, kEvBuffer);
}

// The why bits of cb_both follow Stage 2a's `afr both` globs (critique item 4); cb_both itself is CbState::afr & kCbBoth.
void rec_CmdBeginQuery(CbState* st, VkQueryPool, uint32_t, VkQueryControlFlags) {
    HOOK;
    ++l->queries;
    l->why = static_cast<uint8_t>(l->why | kWhyQuery);
}
void rec_CmdBeginQueryIndexedEXT(CbState* st, VkQueryPool p, uint32_t q, VkQueryControlFlags f, uint32_t) { rec_CmdBeginQuery(st, p, q, f); }
void rec_CmdEndQuery(CbState* st, VkQueryPool, uint32_t) {
    HOOK;
    l->why = static_cast<uint8_t>(l->why | kWhyQuery);
}
void rec_CmdEndQueryIndexedEXT(CbState* st, VkQueryPool p, uint32_t q, uint32_t) { rec_CmdEndQuery(st, p, q); }
void rec_CmdResetQueryPool(CbState* st, VkQueryPool p, uint32_t q, uint32_t) { rec_CmdEndQuery(st, p, q); }
void rec_CmdWriteTimestamp(CbState* st, VkPipelineStageFlagBits, VkQueryPool, uint32_t) {
    HOOK;
    ++l->timestamps;
    l->why = static_cast<uint8_t>(l->why | kWhyTimestamp);
}
void rec_CmdWriteTimestamp2(CbState* st, VkPipelineStageFlags2, VkQueryPool p, uint32_t q) { rec_CmdWriteTimestamp(st, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, p, q); }
void rec_CmdWriteTimestamp2KHR(CbState* st, VkPipelineStageFlags2 s, VkQueryPool p, uint32_t q) { rec_CmdWriteTimestamp2(st, s, p, q); }
void rec_CmdSetEvent(CbState* st, VkEvent, VkPipelineStageFlags) {
    HOOK;
    l->why = static_cast<uint8_t>(l->why | kWhyEvent);
}
void rec_CmdSetEvent2(CbState* st, VkEvent e, const VkDependencyInfo*) { rec_CmdSetEvent(st, e, 0); }
void rec_CmdSetEvent2KHR(CbState* st, VkEvent e, const VkDependencyInfo* d) { rec_CmdSetEvent2(st, e, d); }
void rec_CmdResetEvent(CbState* st, VkEvent e, VkPipelineStageFlags m) { rec_CmdSetEvent(st, e, m); }
void rec_CmdResetEvent2(CbState* st, VkEvent e, VkPipelineStageFlags2) { rec_CmdSetEvent(st, e, 0); }
void rec_CmdResetEvent2KHR(CbState* st, VkEvent e, VkPipelineStageFlags2 m) { rec_CmdResetEvent2(st, e, m); }

void rec_CmdExecuteCommands(CbState* st, uint32_t n, const VkCommandBuffer* cbs) {
    HOOK;
    for (uint32_t i = 0; cbs && i < n; ++i) {
        if (!cbs[i]) continue;
        CbState* s = cb_state(cbs[i]);
        l->execute(s && s->dep ? static_cast<const DepLog*>(s->dep) : nullptr);  // without a log: unseen (docs/AFR.md 17.9)
    }
}

#undef HOOK

}  // namespace wdb::mirror::dep
