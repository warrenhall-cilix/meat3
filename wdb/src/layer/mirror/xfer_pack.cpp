// Ruling 58, packed transfers: the run-time half (interface and design: xfer_pack.h; layout and reference: xfer_pack_logic.h;
// shaders: shaders/xfer_pack.comp, shaders/xfer_unpack.comp; docs/AFR.md section 21).
#include "layer/mirror/xfer_pack.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <new>

#include "common/log.h"
#include "generated/enum_strings.h"
#include "layer/mirror/afr_handover_split.h"
#include "layer/mirror/hetero_pair.h"
#include "layer/mirror/state.h"
#include "layer/mirror/xfer_internal.h"

namespace {
#include "layer/mirror/shaders/xfer_pack.comp.spv.h"
#include "layer/mirror/shaders/xfer_unpack.comp.spv.h"
}  // namespace

namespace wdb::mirror::xfer::pack {

namespace {

unsigned long long u(uint64_t v) { return static_cast<unsigned long long>(v); }

// ---- statistics ---------------------------------------------------------------------------------------------------------
struct ClientStats {
    std::atomic<uint64_t> n{0}, packed{0}, raw_bytes{0}, sent_bytes{0};
    std::atomic<uint64_t> out_ns{0}, out_n{0}, in_ns{0}, in_n{0};
    std::atomic<uint64_t> why[kWhy] = {};
};
ClientStats g_stats[2];  // handover, dep

const VkAccessFlags kWriteAll = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;

VkBufferMemoryBarrier bbar(VkBuffer b, VkAccessFlags src, VkAccessFlags dst, uint32_t from = VK_QUEUE_FAMILY_IGNORED, uint32_t to = VK_QUEUE_FAMILY_IGNORED) {
    return VkBufferMemoryBarrier{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, nullptr, src, dst, from, to, b, 0, VK_WHOLE_SIZE};
}

DevState& dstate(Channel& ch) { return dev_of(*ch.md)->pk; }

bool fam_ok(const DevState& ds, uint32_t d, uint32_t family, VkQueueFlags need) {
    return family < 16 && (ds.qflags[d][family] & need) != 0;
}
bool ts_ok(const DevState& ds, uint32_t d, uint32_t family) {
    return family < 16 && ds.ts_bits[d][family] != 0 && fam_ok(ds, d, family, VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT);
}

void stamp_begin(const VkuDeviceDispatchTable& t, VkCommandBuffer cb, VkQueryPool qp, uint32_t slot) {
    t.CmdResetQueryPool(cb, qp, 2 * slot, 2);
    t.CmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qp, 2 * slot);
}
// The leg's end stamp, then both stamps copied into the channel's stamp buffer (outside the timed part) for the host.
void stamp_end(const VkuDeviceDispatchTable& t, VkCommandBuffer cb, VkQueryPool qp, VkBuffer sbuf, uint32_t slot) {
    t.CmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qp, 2 * slot + 1);
    t.CmdCopyQueryPoolResults(cb, qp, 2 * slot, 2, sbuf, VkDeviceSize{slot} * 16, 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
    const VkBufferMemoryBarrier hb{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, nullptr, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT,
                                   VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, sbuf, 0, VK_WHOLE_SIZE};
    t.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, nullptr, 1, &hb, 0, nullptr);
}
// Reads a leg from the stamp buffer's mapping (the caller saw the leg's fence). 0 when unusable. No driver call.
uint64_t read_leg(const DevState& ds, uint32_t d, const volatile uint64_t* smap, uint32_t slot, uint32_t family) {
    if (!smap || family >= 16) return 0;
    const uint64_t t0 = smap[2 * slot], t1 = smap[2 * slot + 1];
    uint64_t ns = 0;
    return afr::split::ticks_to_ns(t0, t1, ds.ts_bits[d][family], ds.ts_period[d], &ns) ? std::max<uint64_t>(ns, 1) : 0;
}

uint32_t pick_local(const VkPhysicalDeviceMemoryProperties& mp, uint32_t bits) {
    for (int strict = 1; strict >= 0; --strict)
        for (uint32_t i = 0; i < mp.memoryTypeCount && i < 32; ++i) {
            if (!type_ok(mp, bits, i)) continue;
            if (strict && !(mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) continue;
            if (strict && (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) &&
                mp.memoryTypeCount > 1 && !(mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_CACHED_BIT))
                continue;  // prefer plain VRAM over the host-visible window
            return i;
        }
    return UINT32_MAX;
}

// A B destroy through b_release (invariant 22); an A destroy directly.
template <class H, class PFN>
void release_obj(MDev& md, uint32_t d, PFN fn, H h, bool teardown) {
    if (!h) return;
    if (d == 0) fn(md.dev[0], h, nullptr);
    else b_release_entry(md, deferred_destroy(fn, h, nullptr), teardown);
}

// The device objects of device d (caller holds ds.mu; B gated, inside BSanctioned). false: failed (nothing left made).
bool make_objs(MDev& md, DevObjs& o, uint32_t d) {
    const VkuDeviceDispatchTable& t = *dtab(&md, d);
    const VkDevice dev = md.dev[d];
    const VkDescriptorSetLayoutBinding b[2] = {{0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
                                               {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}};
    const VkDescriptorSetLayoutCreateInfo dci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 2, b};
    if (t.CreateDescriptorSetLayout(dev, &dci, nullptr, &o.dsl) != VK_SUCCESS) return o.dsl = VK_NULL_HANDLE, false;
    const VkPushConstantRange pr{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Push)};
    const VkPipelineLayoutCreateInfo pci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &o.dsl, 1, &pr};
    bool ok = t.CreatePipelineLayout(dev, &pci, nullptr, &o.pl) == VK_SUCCESS;
    if (!ok) o.pl = VK_NULL_HANDLE;
    const uint32_t* code[2] = {xfer_pack_comp_spv, xfer_unpack_comp_spv};
    const size_t size[2] = {sizeof xfer_pack_comp_spv, sizeof xfer_unpack_comp_spv};
    VkPipeline* out[2] = {&o.enc, &o.dec};
    for (int i = 0; i < 2 && ok; ++i) {
        VkShaderModule sm = VK_NULL_HANDLE;
        const VkShaderModuleCreateInfo sci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, size[i], code[i]};
        if (t.CreateShaderModule(dev, &sci, nullptr, &sm) != VK_SUCCESS) {
            ok = false;
            break;
        }
        const VkComputePipelineCreateInfo cpi{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, nullptr, 0,
                                              {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, sm, "main", nullptr},
                                              o.pl, VK_NULL_HANDLE, -1};
        if (t.CreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpi, nullptr, out[i]) != VK_SUCCESS) {
            *out[i] = VK_NULL_HANDLE;
            ok = false;
        }
        t.DestroyShaderModule(dev, sm, nullptr);
    }
    if (ok) return true;
    if (o.enc) t.DestroyPipeline(dev, o.enc, nullptr);
    if (o.dec) t.DestroyPipeline(dev, o.dec, nullptr);
    if (o.pl) t.DestroyPipelineLayout(dev, o.pl, nullptr);
    if (o.dsl) t.DestroyDescriptorSetLayout(dev, o.dsl, nullptr);
    o = DevObjs{};
    return false;
}
void free_objs(MDev& md, DevObjs& o, uint32_t d, bool teardown) {
    const VkuDeviceDispatchTable* t = dtab(&md, d);
    if (!t) return;
    release_obj(md, d, t->DestroyPipeline, o.enc, teardown);
    release_obj(md, d, t->DestroyPipeline, o.dec, teardown);
    release_obj(md, d, t->DestroyPipelineLayout, o.pl, teardown);
    release_obj(md, d, t->DestroyDescriptorSetLayout, o.dsl, teardown);
    o = DevObjs{};
}

// The channel's own objects on device d, made so far, freed (A directly, B through b_release). Rollback and destroy.
void free_side(MDev& md, Ch& c, uint32_t nslots, uint32_t d, bool teardown) {
    const VkuDeviceDispatchTable* t = dtab(&md, d);
    if (!t) return;
    for (uint32_t i = 0; i < nslots; ++i) {
        SlotPk& sp = c.slot[i];
        release_obj(md, d, t->DestroyBuffer, sp.scratch[d], teardown);
        if (sp.scratch_mem[d] && d == 1) hetero::b_alloc_free(md, sp.scratch_mem[d]);
        release_obj(md, d, t->FreeMemory, sp.scratch_mem[d], teardown);
        sp.scratch[d] = VK_NULL_HANDLE;
        sp.scratch_mem[d] = VK_NULL_HANDLE;
        sp.set[d] = VK_NULL_HANDLE;  // freed with the pool
    }
    release_obj(md, d, t->DestroyDescriptorPool, c.pool[d], teardown);
    c.pool[d] = VK_NULL_HANDLE;
}

// Scratch buffers, descriptor pool and sets of device d. nullptr: done; else the reason.
Why make_side(MDev& md, Dev& xd, Channel& ch, uint32_t d) {
    Ch& c = *ch.pk;
    const VkuDeviceDispatchTable& t = *dtab(&md, d);
    const VkDevice dev = md.dev[d];
    const VkDeviceSize sbytes = VkDeviceSize{c.counter_word} * 4 + 16;
    if (!xd.pk.max_sb_range[d] || sbytes > xd.pk.max_sb_range[d] || ch.slot_size > xd.pk.max_sb_range[d]) return Why::Range;
    for (uint32_t i = 0; i < ch.nslots; ++i) {
        SlotPk& sp = c.slot[i];
        const VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, sbytes,
                                     VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                     VK_SHARING_MODE_EXCLUSIVE, 0, nullptr};
        if (t.CreateBuffer(dev, &bci, nullptr, &sp.scratch[d]) != VK_SUCCESS) return sp.scratch[d] = VK_NULL_HANDLE, Why::Memory;
        VkMemoryRequirements mr{};
        t.GetBufferMemoryRequirements(dev, sp.scratch[d], &mr);
        const uint32_t type = pick_local(xd.mem[d], mr.memoryTypeBits);
        if (type == UINT32_MAX) return Why::Memory;
        // Chaos exec: B's budget is checked first so that a refusal leaves the channel raw instead of degrading B.
        if (d == 1 && md.hetero && !hetero::budget_admit(md.hetero->b_bytes.load(std::memory_order_relaxed), mr.size, md.hetero->cap_bytes))
            return Why::Memory;
        if (d == 1 && !hetero::b_alloc_admit(md, mr.size, "afr_xfer_pack")) return Why::Memory;
        const VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, type};
        if (t.AllocateMemory(dev, &mai, nullptr, &sp.scratch_mem[d]) != VK_SUCCESS) return sp.scratch_mem[d] = VK_NULL_HANDLE, Why::Memory;
        if (d == 1) hetero::b_alloc_done(md, sp.scratch_mem[d], mr.size);
        if (t.BindBufferMemory(dev, sp.scratch[d], sp.scratch_mem[d], 0) != VK_SUCCESS) return Why::Memory;
    }
    const VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2 * ch.nslots};
    const VkDescriptorPoolCreateInfo pci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, ch.nslots, 1, &ps};
    if (t.CreateDescriptorPool(dev, &pci, nullptr, &c.pool[d]) != VK_SUCCESS) return c.pool[d] = VK_NULL_HANDLE, Why::Memory;
    const VkDescriptorSetLayout dsl = xd.pk.objs[d].dsl;
    for (uint32_t i = 0; i < ch.nslots; ++i) {
        SlotPk& sp = c.slot[i];
        const VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, c.pool[d], 1, &dsl};
        if (t.AllocateDescriptorSets(dev, &ai, &sp.set[d]) != VK_SUCCESS) return sp.set[d] = VK_NULL_HANDLE, Why::Memory;
        const VkDescriptorBufferInfo bi[2] = {{sp.scratch[d], 0, VK_WHOLE_SIZE}, {ch.slot[i].side[d].buf, 0, ch.slot_size}};
        const VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sp.set[d], 0, 0, 2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, bi, nullptr};
        t.UpdateDescriptorSets(dev, 1, &w, 0, nullptr);
    }
    return Why::None;
}

// The plan of one transfer: the channel's, or its step-1 form (same data_off, no block headers) when sent fixed.
Plan xplan(const Ch& c, const SlotPk& sp) {
    Plan p = c.plan;
    if (sp.fixed) p.fixed = true, p.hdr_words = 0;
    return p;
}

void dispatch(const VkuDeviceDispatchTable& t, VkCommandBuffer cb, const DevObjs& o, bool enc, VkDescriptorSet set, const Ch& c, const SlotPk& sp) {
    const Push pc = push_for(xplan(c, sp), c.counter_word);
    t.CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, enc ? o.enc : o.dec);
    t.CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, o.pl, 0, 1, &set, 0, nullptr);
    t.CmdPushConstants(cb, o.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
    const uint32_t gx = static_cast<uint32_t>(std::min<uint64_t>(c.plan.nblocks, kGx));
    t.CmdDispatch(cb, gx, groups_y(c.plan), 1);
}

// The raw layout's regions moved to where a decoded-in-place slot holds them (data_off).
void shifted_layout(const Layout& l, uint64_t off, Layout* out) {
    *out = l;
    for (uint32_t i = 0; i < out->nregions; ++i) out->regions[i].bufferOffset += off;
}

}  // namespace

// ---- creation ------------------------------------------------------------------------------------------------------------

Ch* plan_channel(Knob knob, const Layout& l, VkFormat format, bool opaque, bool shared_rung, bool test_mark, bool selftest_failed,
                 bool b_budget, const char* client, uint64_t* slot_bytes, VkBufferUsageFlags* extra_usage) {
    *slot_bytes = l.bytes;
    *extra_usage = 0;
    if (knob == Knob::Off) return nullptr;
    auto* c = new (std::nothrow) Ch;
    if (!c) return nullptr;
    c->knob = knob;
    c->client = client && std::strcmp(client, "handover") == 0 ? 0 : client && std::strcmp(client, "dep") == 0 ? 1 : 2;
    const Fmt f = classify(format, opaque);
    const bool fixed = knob == Knob::Drop;
    Why why = Why::None;
    if (knob == Knob::Raw) why = Why::KnobRaw;
    else if (!shared_rung) why = Why::Rung;
    else if (selftest_failed) why = Why::Selftest;
    // Every packed channel needs scratch memory on B (the producer's or the consumer's side). Under a budget on B's memory that
    // could push B over it later and degrade B, which packing must never do (measured: afr_gamelike t-c at 3840x2160 on the pair
    // uses 1014 of the 1024 MB test budget without packing; with the handover's scratch B was degraded, chaos_b_budget).
    else if (b_budget) why = Why::Budget;
    else if (test_mark) why = Why::TestMark;
    else if (!f.texel || l.aspects != VK_IMAGE_ASPECT_COLOR_BIT || (fixed && f.nch == 4)) why = Why::Format;
    else if (std::optional<Plan> p = plan(f, l.bytes, fixed)) c->plan = *p;
    else why = Why::Format;
    c->why = why;
    if (why == Why::None) {
        c->counter_word = static_cast<uint32_t>((l.bytes + 15) / 16 * 4);
        *slot_bytes = std::max<uint64_t>(l.bytes, c->plan.slot_bytes);
        *extra_usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    }
    return c;
}

void build(MDev& md, Dev& xd, Channel& ch) {
    Ch& c = *ch.pk;
    DevState& ds = xd.pk;
    const uint32_t P = producer(ch.dir), C = consumer(ch.dir);
    // Timestamps: one pool per device, two queries per slot (also for knob=raw: the baseline's legs).
    for (uint32_t d : {P, C}) {
        const VkuDeviceDispatchTable& t = *dtab(&md, d);
        const VkQueryPoolCreateInfo qci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, nullptr, 0, VK_QUERY_TYPE_TIMESTAMP, 2 * ch.nslots, 0};
        if (t.CreateQueryPool(md.dev[d], &qci, nullptr, &c.qp[d]) != VK_SUCCESS) c.qp[d] = VK_NULL_HANDLE;
        if (!c.qp[d]) continue;
        // The stamp buffer: host-visible and coherent (16 bytes per slot); without it the side has no timestamps.
        bool ok = false;
        const VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, VkDeviceSize{ch.nslots} * 16, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                     VK_SHARING_MODE_EXCLUSIVE, 0, nullptr};
        if (t.CreateBuffer(md.dev[d], &bci, nullptr, &c.sbuf[d]) == VK_SUCCESS) {
            VkMemoryRequirements mr{};
            t.GetBufferMemoryRequirements(md.dev[d], c.sbuf[d], &mr);
            uint32_t type = UINT32_MAX;
            for (uint32_t i = 0; i < xd.mem[d].memoryTypeCount && i < 32 && type == UINT32_MAX; ++i) {
                const VkMemoryPropertyFlags f = xd.mem[d].memoryTypes[i].propertyFlags;
                const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
                if (type_ok(xd.mem[d], mr.memoryTypeBits, i) && (f & want) == want) type = i;
            }
            const bool budget = d != 1 || !md.hetero ||
                                hetero::budget_admit(md.hetero->b_bytes.load(std::memory_order_relaxed), mr.size, md.hetero->cap_bytes);
            const VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, type};
            void* p = nullptr;
            if (type != UINT32_MAX && budget && (d != 1 || hetero::b_alloc_admit(md, mr.size, "afr_xfer_pack")) &&
                t.AllocateMemory(md.dev[d], &mai, nullptr, &c.smem[d]) == VK_SUCCESS) {
                if (d == 1) hetero::b_alloc_done(md, c.smem[d], mr.size);
                if (t.BindBufferMemory(md.dev[d], c.sbuf[d], c.smem[d], 0) == VK_SUCCESS &&
                    t.MapMemory(md.dev[d], c.smem[d], 0, VK_WHOLE_SIZE, 0, &p) == VK_SUCCESS && p) {
                    c.smap[d] = static_cast<const volatile uint64_t*>(p);
                    ok = true;
                }
            }
        }
        if (!ok) {
            if (c.sbuf[d]) t.DestroyBuffer(md.dev[d], c.sbuf[d], nullptr);
            if (c.smem[d] && d == 1) hetero::b_alloc_free(md, c.smem[d]);
            if (c.smem[d]) t.FreeMemory(md.dev[d], c.smem[d], nullptr);
            t.DestroyQueryPool(md.dev[d], c.qp[d], nullptr);
            c.sbuf[d] = VK_NULL_HANDLE, c.smem[d] = VK_NULL_HANDLE, c.qp[d] = VK_NULL_HANDLE, c.smap[d] = nullptr;
        }
    }
    if (c.why != Why::None) return;
    {
        std::lock_guard<std::mutex> lk(ds.mu);
        if (!ds.objs_failed && !ds.objs[0].enc) {
            const bool ok0 = make_objs(md, ds.objs[0], 0);
            const bool ok1 = ok0 && make_objs(md, ds.objs[1], 1);
            if (!ok1) {
                if (ok0) free_objs(md, ds.objs[0], 0, false);
                ds.objs_failed = true;
                WDB_LOG_WARN("AFR_XFER_PACK dev=D%u pipelines=fail (packing stays off on this device: every transfer raw, why=pipeline)", dev_index(md));
            }
        }
        if (ds.objs_failed) {
            c.why = Why::Pipeline;
            return;
        }
        ++ds.refs;
        c.objs_ref = true;
    }
    for (uint32_t d : {P, C}) {
        const Why w = make_side(md, xd, ch, d);
        if (w != Why::None) {
            free_side(md, c, ch.nslots, P, false);
            free_side(md, c, ch.nslots, C, false);
            c.why = w;
            return;
        }
    }
}

void destroy(MDev& md, Dev* xd, Channel& ch, bool teardown) {
    Ch* c = ch.pk;
    if (!c) return;
    // A side still busy on a lost slot: its objects are leaked with the slot (as the slot's buffers are); so is the reference.
    uint8_t lost = 0;
    for (uint32_t i = 0; i < ch.nslots; ++i) lost = static_cast<uint8_t>(lost | ch.slot[i].lost_busy);
    bool leaked = false;
    for (uint32_t d = 0; d < 2; ++d) {
        if ((lost >> d & 1u) && !(d == 1 && teardown)) {
            leaked = true;
            continue;
        }
        if (d == 1 && !md.tab[1]) continue;
        free_side(md, *c, ch.nslots, d, teardown);
        const VkuDeviceDispatchTable* t = dtab(&md, d);
        release_obj(md, d, t->DestroyQueryPool, c->qp[d], teardown);
        release_obj(md, d, t->DestroyBuffer, c->sbuf[d], teardown);
        if (c->smem[d] && d == 1) hetero::b_alloc_free(md, c->smem[d]);
        release_obj(md, d, t->FreeMemory, c->smem[d], teardown);  // unmaps
    }
    if (c->objs_ref && xd && !leaked) {
        std::lock_guard<std::mutex> lk(xd->pk.mu);
        if (xd->pk.refs && --xd->pk.refs == 0) {
            free_objs(md, xd->pk.objs[0], 0, teardown);
            if (md.tab[1]) free_objs(md, xd->pk.objs[1], 1, teardown);
        }
    }
    delete c;
    ch.pk = nullptr;
}

// ---- recording -----------------------------------------------------------------------------------------------------------

void record_produce(Channel& ch, uint32_t slot, const VkuDeviceDispatchTable& t, VkCommandBuffer cb, uint32_t family, const RecordSide& s,
                    OwnPlan own, const ImageUse& u) {
    Ch& c = *ch.pk;
    SlotPk& sp = c.slot[slot];
    DevState& ds = dstate(ch);
    const uint32_t P = producer(ch.dir), C = consumer(ch.dir);
    sp.packed = false;
    sp.why = c.why;
    sp.sent = 0;
    sp.out_ns = sp.in_ns = 0;
    sp.host_decode = false;
    if (sp.why == Why::None && !fam_ok(ds, P, family, VK_QUEUE_COMPUTE_BIT)) sp.why = Why::Queue;
    sp.fixed = c.plan.fixed;
    // Auto backing off: an opaque image keeps step 1 (it always pays: no search, a quarter fewer bytes), else raw.
    if (sp.why == Why::None && c.knob == Knob::Auto && !backoff_pack(&c.bo)) {
        if (c.plan.fmt.nch == 3) sp.fixed = true;
        else sp.why = Why::Backoff;
    }
    sp.packed = sp.why == Why::None;
    sp.ts_p = c.qp[P] && ts_ok(ds, P, family);
    sp.fam_p = family;
    if (sp.ts_p) stamp_begin(t, cb, c.qp[P], slot);
    if (!sp.packed) {
        emit_produce(t, cb, family, s, own, u);
        if (sp.ts_p) stamp_end(t, cb, c.qp[P], c.sbuf[P], slot);
        return;
    }
    const VkBuffer scratch = sp.scratch[P];
    const DevObjs& o = ds.objs[P];
    if (own.acquire) {
        const VkBufferMemoryBarrier acq = bbar(s.buf, 0, kWriteAll, VK_QUEUE_FAMILY_FOREIGN_EXT, family);
        t.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0,
                             nullptr, 1, &acq, 0, nullptr);
    }
    const VkImageMemoryBarrier in = xfer_image_barrier(s, u.image, u.src_access, VK_ACCESS_TRANSFER_READ_BIT, u.before, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    t.CmdPipelineBarrier(cb, u.src_stage, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &in);
    t.CmdCopyImageToBuffer(cb, u.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, scratch, s.layout->nregions, s.layout->regions);
    const VkImageMemoryBarrier out = xfer_image_barrier(s, u.image, 0, u.dst_access, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, u.after);
    t.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, u.dst_stage, 0, 0, nullptr, 0, nullptr, 1, &out);
    t.CmdFillBuffer(cb, scratch, VkDeviceSize{c.counter_word} * 4, 16, 0);
    const VkBufferMemoryBarrier to_cs = bbar(scratch, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    t.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 1, &to_cs, 0, nullptr);
    dispatch(t, cb, o, true, sp.set[P], c, sp);
    const VkBufferMemoryBarrier cnt = bbar(scratch, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    t.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 1, &cnt, 0, nullptr);
    const VkBufferCopy bc{VkDeviceSize{c.counter_word} * 4, 8, 4};
    t.CmdCopyBuffer(cb, scratch, s.buf, 1, &bc);
    const VkBufferMemoryBarrier to_host = bbar(s.buf, kWriteAll, VK_ACCESS_HOST_READ_BIT | VK_ACCESS_HOST_WRITE_BIT);
    t.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, nullptr, 1,
                         &to_host, 0, nullptr);
    if (own.release) {
        const VkBufferMemoryBarrier rel = bbar(s.buf, kWriteAll, 0, family, VK_QUEUE_FAMILY_FOREIGN_EXT);
        t.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0,
                             nullptr, 1, &rel, 0, nullptr);
    }
    if (sp.ts_p) stamp_end(t, cb, c.qp[P], c.sbuf[P], slot);
    (void)C;
}

void record_consume(Channel& ch, uint32_t slot, const VkuDeviceDispatchTable& t, VkCommandBuffer cb, uint32_t family, const RecordSide& s,
                    OwnPlan own, const ImageUse& u, bool ahead) {
    Ch& c = *ch.pk;
    SlotPk& sp = c.slot[slot];
    DevState& ds = dstate(ch);
    const uint32_t C = consumer(ch.dir);
    sp.ts_c = c.qp[C] && ts_ok(ds, C, family);
    sp.fam_c = family;
    if (sp.ts_c) stamp_begin(t, cb, c.qp[C], slot);
    if (!sp.packed) {
        emit_consume(t, cb, family, s, own, u);
        if (sp.ts_c) stamp_end(t, cb, c.qp[C], c.sbuf[C], slot);
        return;
    }
    if (!fam_ok(ds, C, family, VK_QUEUE_COMPUTE_BIT)) {
        // No compute on the consumer's family: the host decodes the slot in place (now, or in the host step when this is
        // recorded ahead of it) and the consumer copies the raw texels from where they then are.
        sp.why = Why::Queue;
        if (!ahead) {
            uint8_t* bytes = ch.rung == Rung::Hostptr ? ch.slot[slot].host : ch.slot[slot].side[producer(ch.dir)].map;
            if (bytes) (void)decode_in_place(bytes, xplan(c, sp));
        } else {
            sp.host_decode = true;
        }
        Layout l;
        shifted_layout(*s.layout, c.plan.data_off, &l);
        RecordSide rs = s;
        rs.layout = &l;
        emit_consume(t, cb, family, rs, own, u);
        if (sp.ts_c) stamp_end(t, cb, c.qp[C], c.sbuf[C], slot);
        return;
    }
    const VkBuffer scratch = sp.scratch[C];
    if (ahead) {  // the host step's writes, after this submit: made visible to the decoder too
        const VkMemoryBarrier hb{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_HOST_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT};
        t.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &hb, 0, nullptr, 0, nullptr);
    }
    if (own.acquire) {
        const VkBufferMemoryBarrier acq = bbar(s.buf, 0, VK_ACCESS_SHADER_READ_BIT, VK_QUEUE_FAMILY_FOREIGN_EXT, family);
        t.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 1, &acq, 0, nullptr);
    }
    dispatch(t, cb, ds.objs[C], false, sp.set[C], c, sp);
    const VkBufferMemoryBarrier to_tr = bbar(scratch, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    t.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 1, &to_tr, 0, nullptr);
    const VkImageMemoryBarrier in = xfer_image_barrier(s, u.image, u.src_access, VK_ACCESS_TRANSFER_WRITE_BIT, u.before, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    t.CmdPipelineBarrier(cb, u.src_stage, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &in);
    t.CmdCopyBufferToImage(cb, scratch, u.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, s.layout->nregions, s.layout->regions);
    const VkImageMemoryBarrier out = xfer_image_barrier(s, u.image, VK_ACCESS_TRANSFER_WRITE_BIT, u.dst_access, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, u.after);
    t.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, u.dst_stage, 0, 0, nullptr, 0, nullptr, 1, &out);
    if (own.release) {
        const VkBufferMemoryBarrier rel = bbar(s.buf, 0, 0, family, VK_QUEUE_FAMILY_FOREIGN_EXT);
        t.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 1, &rel, 0, nullptr);
    }
    if (sp.ts_c) stamp_end(t, cb, c.qp[C], c.sbuf[C], slot);
}

// ---- host side -----------------------------------------------------------------------------------------------------------

uint8_t* host_after_produce(Channel& ch, uint32_t slot, uint8_t* bytes, bool hook_reads) {
    Ch& c = *ch.pk;
    SlotPk& sp = c.slot[slot];
    DevState& ds = dstate(ch);
    const uint32_t P = producer(ch.dir);
    uint8_t* view = bytes;
    if (sp.packed && bytes) {
        const Plan p = xplan(c, sp);
        sp.sent = sent_bytes(p, rd32(bytes + 8));
        // Auto: the coder must beat step 1 (all channels sent, the unsent alpha left out) by 15 per cent.
        if (c.knob == Knob::Auto && !sp.fixed) backoff_observe(&c.bo, sp.sent, c.plan.raw_bytes / 4 * c.plan.fmt.nch);
        if (hook_reads || sp.host_decode) view = decode_in_place(bytes, p);
    } else {
        sp.sent = ch.layout.bytes;
    }
    sp.out_ns = sp.ts_p ? read_leg(ds, P, c.smap[P], slot, sp.fam_p) : 0;
    if (ch.counted && c.client < 2) {
        ClientStats& st = g_stats[c.client];
        st.n.fetch_add(1, std::memory_order_relaxed);
        if (sp.packed) st.packed.fetch_add(1, std::memory_order_relaxed);
        else st.why[static_cast<uint32_t>(sp.why)].fetch_add(1, std::memory_order_relaxed);
        st.raw_bytes.fetch_add(ch.layout.bytes, std::memory_order_relaxed);
        st.sent_bytes.fetch_add(sp.sent, std::memory_order_relaxed);
        if (sp.out_ns) st.out_ns.fetch_add(sp.out_ns, std::memory_order_relaxed), st.out_n.fetch_add(1, std::memory_order_relaxed);
    }
    return view;
}

void after_consume(Channel& ch, uint32_t slot) {
    Ch& c = *ch.pk;
    SlotPk& sp = c.slot[slot];
    const uint32_t C = consumer(ch.dir);
    sp.in_ns = sp.ts_c ? read_leg(dstate(ch), C, c.smap[C], slot, sp.fam_c) : 0;
    if (ch.counted && c.client < 2 && sp.in_ns) {
        ClientStats& st = g_stats[c.client];
        st.in_ns.fetch_add(sp.in_ns, std::memory_order_relaxed);
        st.in_n.fetch_add(1, std::memory_order_relaxed);
    }
}

void last(const Channel& ch, uint32_t slot, uint64_t* sent, uint64_t* out_ns, uint64_t* in_ns) {
    *sent = *out_ns = *in_ns = 0;
    if (!ch.pk || slot >= ch.nslots) return;
    const SlotPk& sp = ch.pk->slot[slot];
    *sent = sp.sent, *out_ns = sp.out_ns, *in_ns = sp.in_ns;
}
bool packed(const Channel& ch, uint32_t slot) { return ch.pk && slot < ch.nslots && ch.pk->slot[slot].packed; }

namespace {
// One client's fields (`why` the raw reasons). The field names are written out (not built) so that they can be grepped for.
struct ClientText {
    unsigned long long n, packed, raw, sent, out_us, in_us, out_n, in_n;
    double ratio;
    char why[256];
};
ClientText client_text(const ClientStats& s) {
    ClientText t{};
    t.n = u(s.n.load()), t.packed = u(s.packed.load()), t.raw = u(s.raw_bytes.load()), t.sent = u(s.sent_bytes.load());
    t.out_n = u(s.out_n.load()), t.in_n = u(s.in_n.load());
    t.out_us = t.out_n ? u(s.out_ns.load() / t.out_n / 1000) : 0;
    t.in_us = t.in_n ? u(s.in_ns.load() / t.in_n / 1000) : 0;
    t.ratio = t.raw ? static_cast<double>(t.sent) / static_cast<double>(t.raw) : 0.0;
    std::snprintf(t.why, sizeof t.why, "-");
    int w = 0;
    for (uint32_t k = 1; k < kWhy; ++k) {
        const uint64_t v = s.why[k].load();
        if (!v || w < 0 || static_cast<size_t>(w) >= sizeof t.why) continue;
        w += std::snprintf(t.why + w, sizeof t.why - static_cast<size_t>(w), "%s%s:%llu", w ? "," : "", to_string(static_cast<Why>(k)), u(v));
    }
    return t;
}
}  // namespace

int stats_text(Knob knob, char* out, size_t cap) {
    if (!cap) return 0;
    out[0] = 0;
    if (knob == Knob::Off) return 0;
    const ClientText h = client_text(g_stats[0]), d = client_text(g_stats[1]);
    return std::snprintf(out, cap,
                         " pack=%s pack_handover_n=%llu pack_handover_packed=%llu pack_handover_raw_bytes=%llu pack_handover_sent_bytes=%llu "
                         "pack_handover_ratio=%.3f pack_handover_out_us_avg=%llu pack_handover_in_us_avg=%llu pack_handover_ts=%llu/%llu "
                         "pack_handover_raw_why=%s pack_dep_n=%llu pack_dep_packed=%llu pack_dep_raw_bytes=%llu pack_dep_sent_bytes=%llu "
                         "pack_dep_ratio=%.3f pack_dep_out_us_avg=%llu pack_dep_in_us_avg=%llu pack_dep_ts=%llu/%llu pack_dep_raw_why=%s",
                         to_string(knob), h.n, h.packed, h.raw, h.sent, h.ratio, h.out_us, h.in_us, h.out_n, h.in_n, h.why, d.n, d.packed, d.raw, d.sent,
                         d.ratio, d.out_us, d.in_us, d.out_n, d.in_n, d.why);
}

}  // namespace wdb::mirror::xfer::pack
