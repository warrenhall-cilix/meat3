// Scenarios: queries, descriptors.
#include <cstddef>
#include <cstring>

#include "scenarios.h"

namespace smoke {

// ---- queries ----------------------------------------------------------------------------------

void sc_queries(Ctx& c) {
    const uint32_t W = 64, H = 64;
    const VkFormat fmt = VK_FORMAT_R8G8B8A8_UNORM;
    Img img = c.image2d(W, H, fmt, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
    auto rp = make_color_rp(c, fmt, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    auto fb = make_fb(c, rp, img.v, W, H);
    RectPipe pipe = make_rect_pipe(c, fmt, rp);
    XformPipe xp = make_xform(c);
    const uint32_t n = 1024;  // 16 workgroups of 64: exactly 1024 compute invocations
    Buf in = c.buffer(n * 4ull, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, Mem::Device);
    Buf out = c.buffer(n * 4ull, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, Mem::Device);
    auto dpool = c.desc_pool(1, {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2}});
    VkDescriptorSet ds = c.alloc_set(dpool, xp.dsl);
    write_xform_set(c, ds, in.b, 0, n * 4ull, out.b, 0, n * 4ull);
    Buf res = c.buffer(4096, VK_BUFFER_USAGE_TRANSFER_DST_BIT, Mem::Readback);

    const bool stats = c.caps.pipe_stats;
    auto occ = c.query_pool(VK_QUERY_TYPE_OCCLUSION, 3);
    auto ts = c.query_pool(VK_QUERY_TYPE_TIMESTAMP, 4);
    Res<VkQueryPool> st;
    if (stats) st = c.query_pool(VK_QUERY_TYPE_PIPELINE_STATISTICS, 1, VK_QUERY_PIPELINE_STATISTIC_COMPUTE_SHADER_INVOCATIONS_BIT);

    // Offsets inside `res` for the copied results.
    const VkDeviceSize off_occ = 0, off_ts = 256, off_avail = 512, off_stats = 1024;
    MismatchLog m;
    const uint32_t tsbits = c.Q().ts_bits;

    for (int round = 0; round < (c.caps.host_query_reset ? 2 : 1); ++round) {
        const bool host_reset = round == 1;
        set_stage("queries: round %d record", round);
        std::memset(res.p, 0xEE, 4096);
        res.flush();
        if (host_reset) {
            vk.ResetQueryPool(c.dev, occ, 0, 3);
            vk.ResetQueryPool(c.dev, ts, 0, 4);
            if (stats) vk.ResetQueryPool(c.dev, st, 0, 1);
            uint64_t tmp = 0;
            check_vk(m, "unavailable occlusion query without WAIT (host-reset)", VK_NOT_READY,
                     vk.GetQueryPoolResults(c.dev, occ, 0, 1, 8, &tmp, 8, VK_QUERY_RESULT_64_BIT));
        }
        VkCommandBuffer cb = c.alloc_cb(c.Q());
        c.begin(cb);
        if (!host_reset) {
            vk.CmdResetQueryPool(cb, occ, 0, 3);
            vk.CmdResetQueryPool(cb, ts, 0, 4);
            if (stats) vk.CmdResetQueryPool(cb, st, 0, 1);
        }
        vk.CmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, ts, 0);
        if (stats) {
            vk.CmdBeginQuery(cb, st, 0, 0);
            rec_xform(c, cb, xp, ds, 3, n);
            vk.CmdEndQuery(cb, st, 0);
        }
        const VkQueryControlFlags qf = c.caps.occl_precise ? VK_QUERY_CONTROL_PRECISE_BIT : 0;
        VkClearValue clear{};
        clear.color = {{0.0f, 0.0f, 0.0f, 1.0f}};
        auto bi = sinit<VkRenderPassBeginInfo>(VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO);
        bi.renderPass = rp;
        bi.framebuffer = fb;
        bi.renderArea = {{0, 0}, {W, H}};
        bi.clearValueCount = 1;
        bi.pClearValues = &clear;
        vk.CmdBeginRenderPass(cb, &bi, VK_SUBPASS_CONTENTS_INLINE);
        const float col[4] = {1, 1, 1, 1};
        const Rect rects[3] = {{0, 0, static_cast<int>(W), static_cast<int>(H)},                              // everything
                               {static_cast<int>(W) + 10, 0, static_cast<int>(W) + 50, static_cast<int>(H)},  // outside the target
                               {0, 0, static_cast<int>(W) / 2, static_cast<int>(H)}};                         // left half
        for (uint32_t q = 0; q < 3; ++q) {
            vk.CmdBeginQuery(cb, occ, q, qf);
            rec_rect(c, cb, pipe, W, H, rects[q], col);
            vk.CmdEndQuery(cb, occ, q);
        }
        vk.CmdEndRenderPass(cb);
        vk.CmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, ts, 1);
        vk.CmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, ts, 2);
        vk.CmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, ts, 3);
        c.mem_barrier(cb);
        vk.CmdCopyQueryPoolResults(cb, occ, 0, 3, res.b, off_occ, 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
        vk.CmdCopyQueryPoolResults(cb, ts, 0, 4, res.b, off_ts, 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
        vk.CmdCopyQueryPoolResults(cb, occ, 0, 3, res.b, off_avail, 16,
                                   VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
        if (stats) vk.CmdCopyQueryPoolResults(cb, st, 0, 1, res.b, off_stats, 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
        c.mem_barrier(cb);
        c.end(cb);
        set_stage("queries: round %d submit", round);
        c.submit_wait(cb, "queries");
        res.invalidate();
        vk.FreeCommandBuffers(c.dev, c.Q().pool, 1, &cb);

        set_stage("queries: round %d verify", round);
        const std::string rn = "round" + std::to_string(round) + " ";
        const uint64_t* cp = static_cast<const uint64_t*>(res.p);
        uint64_t go[3] = {}, gt[4] = {}, ga[6] = {}, gs[1] = {};
        VKCHK(vk.GetQueryPoolResults(c.dev, occ, 0, 3, sizeof go, go, 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));
        VKCHK(vk.GetQueryPoolResults(c.dev, ts, 0, 4, sizeof gt, gt, 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));
        VKCHK(vk.GetQueryPoolResults(c.dev, occ, 0, 3, sizeof ga, ga, 16,
                                     VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT));
        if (stats) VKCHK(vk.GetQueryPoolResults(c.dev, st, 0, 1, sizeof gs, gs, 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));
        const uint64_t* cpo = cp + off_occ / 8;
        const uint64_t* cpt = cp + off_ts / 8;
        const uint64_t* cpa = cp + off_avail / 8;
        const uint64_t* cps = cp + off_stats / 8;
        const uint64_t expect_occ[3] = {static_cast<uint64_t>(W) * H, 0, static_cast<uint64_t>(W) * H / 2};
        for (int q = 0; q < 3; ++q) {
            const std::string qn = rn + "occlusion[" + std::to_string(q) + "]";
            if (c.caps.occl_precise) {
                m.check(qn + " vkGetQueryPoolResults", expect_occ[q], go[q]);
                m.check(qn + " vkCmdCopyQueryPoolResults", expect_occ[q], cpo[q]);
            } else {  // imprecise queries: only zero / non-zero and the ordering are defined
                if ((expect_occ[q] == 0) != (go[q] == 0)) m.check(qn + " zero-ness (imprecise)", expect_occ[q], go[q]);
                m.check(qn + " copy == get", go[q], cpo[q]);
            }
            m.check(qn + " availability via get", 1, ga[q * 2 + 1]);
            m.check(qn + " availability via copy", 1, cpa[q * 2 + 1]);
            m.check(qn + " value with availability", go[q], ga[q * 2]);
        }
        // Recorded as TOP, BOTTOM, TOP, BOTTOM. Only a BOTTOM_OF_PIPE stamp (first scope ALL_COMMANDS) is ordered after
        // every earlier one; a TOP_OF_PIPE stamp waits for nothing (RADV writes [2] before the render pass drains, below [1]).
        const std::vector<bool> waits = {false, true, false, true};
        std::vector<uint64_t> tg(gt, gt + 4), tc(cpt, cpt + 4);
        const auto ts_list = [](const uint64_t* t) {
            return std::to_string(t[0]) + "," + std::to_string(t[1]) + "," + std::to_string(t[2]) + "," + std::to_string(t[3]);
        };
        if (const int i = timestamps_order_violation(tg, waits, tsbits); i >= 0)
            m.fail(rn + "timestamps via vkGetQueryPoolResults: BOTTOM_OF_PIPE [" + std::to_string(i) + "] below an earlier timestamp: " + ts_list(gt));
        if (const int i = timestamps_order_violation(tc, waits, tsbits); i >= 0)
            m.fail(rn + "timestamps via vkCmdCopyQueryPoolResults: BOTTOM_OF_PIPE [" + std::to_string(i) + "] below an earlier timestamp: " + ts_list(cpt));
        for (int i = 0; i < 4; ++i) m.check(rn + "timestamp[" + std::to_string(i) + "] copy == get", gt[i], cpt[i]);
        if (stats) {
            m.check(rn + "compute shader invocations via get", n, gs[0]);
            m.check(rn + "compute shader invocations via copy", n, cps[0]);
        }
    }
    expect_ok(m, "queries");
}

// ---- descriptors ------------------------------------------------------------------------------

namespace {

struct DescData {
    VkDescriptorBufferInfo buf[5];  // 0: b0, 1: b1, 2: b2, 3: b7, 4: b8
    VkDescriptorImageInfo img[5];   // 0: b3, 1: b4, 2: b9, 3: b10, 4: b11
    VkBufferView tbv[2];            // 0: b5, 1: b6
};

struct BindInfo {
    uint32_t binding;
    VkDescriptorType type;
    int data_kind;  // 0 buffer, 1 image, 2 texel buffer view
    int index;      // into DescData
};

std::vector<BindInfo> bind_infos(bool dynamic) {
    return {
        {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 0, 0},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 0, 1},
        {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 0, 2},
        {3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, 0},
        {4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, 1},
        {5, VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 2, 0},
        {6, VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, 2, 1},
        {7, dynamic ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 0, 3},
        {8, dynamic ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 0, 4},
        {9, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, 2},
        {10, VK_DESCRIPTOR_TYPE_SAMPLER, 1, 3},
        {11, VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, 1, 4},
    };
}

std::vector<VkDescriptorSetLayoutBinding> layout_bindings(bool dynamic) {
    std::vector<VkDescriptorSetLayoutBinding> v;
    for (const BindInfo& b : bind_infos(dynamic)) {
        VkDescriptorSetLayoutBinding l{};
        l.binding = b.binding;
        l.descriptorType = b.type;
        l.descriptorCount = 1;
        l.stageFlags = b.type == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_COMPUTE_BIT;
        v.push_back(l);
    }
    return v;
}

std::vector<VkWriteDescriptorSet> make_writes(VkDescriptorSet set, DescData& d, bool dynamic) {
    std::vector<VkWriteDescriptorSet> w;
    for (const BindInfo& b : bind_infos(dynamic)) {
        auto x = sinit<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
        x.dstSet = set;
        x.dstBinding = b.binding;
        x.descriptorCount = 1;
        x.descriptorType = b.type;
        if (b.data_kind == 0) x.pBufferInfo = &d.buf[b.index];
        else if (b.data_kind == 1) x.pImageInfo = &d.img[b.index];
        else x.pTexelBufferView = &d.tbv[b.index];
        w.push_back(x);
    }
    return w;
}

std::vector<VkDescriptorUpdateTemplateEntry> template_entries(bool dynamic) {
    std::vector<VkDescriptorUpdateTemplateEntry> e;
    for (const BindInfo& b : bind_infos(dynamic)) {
        VkDescriptorUpdateTemplateEntry x{};
        x.dstBinding = b.binding;
        x.descriptorCount = 1;
        x.descriptorType = b.type;
        if (b.data_kind == 0) x.offset = offsetof(DescData, buf) + sizeof(VkDescriptorBufferInfo) * static_cast<size_t>(b.index);
        else if (b.data_kind == 1) x.offset = offsetof(DescData, img) + sizeof(VkDescriptorImageInfo) * static_cast<size_t>(b.index);
        else x.offset = offsetof(DescData, tbv) + sizeof(VkBufferView) * static_cast<size_t>(b.index);
        x.stride = 0;
        e.push_back(x);
    }
    return e;
}

}  // namespace

void sc_descriptors(Ctx& c) {
    set_stage("descriptors: resources");
    MismatchLog m;
    const uint64_t seed = c.opt.seed;
    const VkDeviceSize dyn_off = 256;
    // Expected words.
    uint32_t ubo_v[4], ssbo_in0, tA[4], tB[4], tb[8], sb[8];
    for (uint32_t i = 0; i < 4; ++i) ubo_v[i] = input_word(seed, 100, i);
    ssbo_in0 = input_word(seed, 101, 0);
    for (uint32_t i = 0; i < 4; ++i) tA[i] = input_word(seed, 102, i), tB[i] = input_word(seed, 103, i);
    for (uint32_t i = 0; i < 8; ++i) tb[i] = input_word(seed, 104, i), sb[i] = input_word(seed, 105, i);
    const uint32_t dubo_y = input_word(seed, 106, 1), dsb0 = input_word(seed, 107, 0);
    uint32_t exp[12] = {ubo_v[0], ubo_v[1], ubo_v[2], ubo_v[3], ssbo_in0, tA[1], tB[2], tb[2], sb[3], dubo_y, dsb0, tA[3]};

    auto host = [&](VkDeviceSize sz, VkBufferUsageFlags u) { return c.buffer(sz, u, Mem::Upload); };
    Buf ubo = host(64, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT), sin = host(64, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    Buf sout = c.buffer(64, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, Mem::Readback);
    Buf utb = host(64, VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT), stb = host(64, VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT);
    Buf dubo = host(512, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT), dsb = host(512, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    std::memset(dubo.p, 0xCD, 512);
    std::memset(dsb.p, 0xCD, 512);
    std::memcpy(ubo.p, ubo_v, 16);
    std::memcpy(sin.p, &ssbo_in0, 4);
    std::memcpy(utb.p, tb, 32);
    std::memcpy(stb.p, sb, 32);
    const uint32_t dubo_v[4] = {0x1111u, dubo_y, 0x3333u, 0x4444u};
    std::memcpy(static_cast<char*>(dubo.p) + dyn_off, dubo_v, 16);
    std::memcpy(static_cast<char*>(dsb.p) + dyn_off, &dsb0, 4);
    for (Buf* b : {&ubo, &sin, &utb, &stb, &dubo, &dsb}) b->flush();

    auto mkview = [&](Buf& b) {
        auto vi = sinit<VkBufferViewCreateInfo>(VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO);
        vi.buffer = b.b;
        vi.format = VK_FORMAT_R32_UINT;
        vi.range = VK_WHOLE_SIZE;
        VkBufferView v = VK_NULL_HANDLE;
        VKCHK(vk.CreateBufferView(c.dev, &vi, nullptr, &v));
        return c.own(v, [&c](VkBufferView h) { vk.DestroyBufferView(c.dev, h, nullptr); });
    };
    auto utv = mkview(utb), stv = mkview(stb);

    Img imA = c.image2d(2, 2, VK_FORMAT_R32_UINT, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    Img imB = c.image2d(2, 2, VK_FORMAT_R32_UINT, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    Img imC = c.image2d(2, 2, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
    {
        Buf st = host(64, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
        std::memcpy(st.p, tA, 16);
        std::memcpy(static_cast<char*>(st.p) + 16, tB, 16);
        st.flush();
        VkCommandBuffer cb = c.alloc_cb(c.Q());
        c.begin(cb);
        c.transition(cb, imA.i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        c.transition(cb, imB.i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        c.transition(cb, imC.i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
        VkBufferImageCopy rg{};
        rg.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        rg.imageExtent = {2, 2, 1};
        vk.CmdCopyBufferToImage(cb, st.b, imA.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rg);
        rg.bufferOffset = 16;
        vk.CmdCopyBufferToImage(cb, st.b, imB.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rg);
        c.transition(cb, imA.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
        c.transition(cb, imB.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
        c.end(cb);
        c.submit_wait(cb, "descriptor image upload");
    }
    auto smp = c.sampler();

    auto make_data = [&](bool dynamic) {
        DescData d{};
        d.buf[0] = {ubo.b, 0, 16};
        d.buf[1] = {sin.b, 0, 16};
        d.buf[2] = {sout.b, 0, 64};
        d.buf[3] = dynamic ? VkDescriptorBufferInfo{dubo.b, 0, 16} : VkDescriptorBufferInfo{dubo.b, dyn_off, 16};
        d.buf[4] = dynamic ? VkDescriptorBufferInfo{dsb.b, 0, 16} : VkDescriptorBufferInfo{dsb.b, dyn_off, 16};
        d.img[0] = {smp, imA.v, VK_IMAGE_LAYOUT_GENERAL};
        d.img[1] = {VK_NULL_HANDLE, imB.v, VK_IMAGE_LAYOUT_GENERAL};
        d.img[2] = {VK_NULL_HANDLE, imA.v, VK_IMAGE_LAYOUT_GENERAL};
        d.img[3] = {smp, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED};
        d.img[4] = {VK_NULL_HANDLE, imC.v, VK_IMAGE_LAYOUT_GENERAL};
        d.tbv[0] = utv;
        d.tbv[1] = stv;
        return d;
    };

    const Spv ds = spv_desc();
    auto sm = c.shader(ds.data, ds.bytes);
    auto run = [&](const std::string& name, VkPipelineLayout pl, VkPipeline pipe, const std::function<void(VkCommandBuffer)>& bind) {
        set_stage("descriptors: run %s", name.c_str());
        std::memset(sout.p, 0xEE, 64);
        sout.flush();
        VkCommandBuffer cb = c.alloc_cb(c.Q());
        c.begin(cb);
        vk.CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
        bind(cb);
        vk.CmdDispatch(cb, 1, 1, 1);
        c.mem_barrier(cb);
        c.end(cb);
        c.submit_wait(cb, "descriptor dispatch");
        vk.FreeCommandBuffers(c.dev, c.Q().pool, 1, &cb);
        sout.invalidate();
        (void)pl;
        for (int i = 0; i < 12; ++i) m.check(name + " out[" + std::to_string(i) + "]", exp[i], sout.u32()[i]);
    };

    // Layout A: all types, dynamic UBO/SSBO. Variants: plain update, copy, update template.
    std::vector<VkDescriptorPoolSize> sizes = {
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 3},         {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 6},
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 3}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 3},
        {VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 3},   {VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, 3},
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 3}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 3},
        {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 3},          {VK_DESCRIPTOR_TYPE_SAMPLER, 3},
        {VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, 3}};
    {
        auto dsl = c.set_layout(layout_bindings(true));
        auto pl = c.pipe_layout({dsl}, {});
        auto pipe = c.compute_pipe(sm, pl);
        auto pool = c.desc_pool(3, sizes, VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT);
        DescData d = make_data(true);
        const uint32_t offs[2] = {static_cast<uint32_t>(dyn_off), static_cast<uint32_t>(dyn_off)};
        auto bind_set = [&](VkDescriptorSet s) {
            return [&, s](VkCommandBuffer cb) {
                vk.CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &s, 2, offs);
            };
        };
        // 1. vkUpdateDescriptorSets
        VkDescriptorSet s1 = c.alloc_set(pool, dsl);
        auto w = make_writes(s1, d, true);
        vk.UpdateDescriptorSets(c.dev, static_cast<uint32_t>(w.size()), w.data(), 0, nullptr);
        run("update", pl, pipe, bind_set(s1));
        // 2. vkUpdateDescriptorSets with copies
        VkDescriptorSet s2 = c.alloc_set(pool, dsl);
        std::vector<VkCopyDescriptorSet> cps;
        for (const BindInfo& b : bind_infos(true)) {
            auto cp = sinit<VkCopyDescriptorSet>(VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET);
            cp.srcSet = s1;
            cp.srcBinding = b.binding;
            cp.dstSet = s2;
            cp.dstBinding = b.binding;
            cp.descriptorCount = 1;
            cps.push_back(cp);
        }
        vk.UpdateDescriptorSets(c.dev, 0, nullptr, static_cast<uint32_t>(cps.size()), cps.data());
        run("copy", pl, pipe, bind_set(s2));
        // 3. descriptor update template
        auto entries = template_entries(true);
        auto ti = sinit<VkDescriptorUpdateTemplateCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_UPDATE_TEMPLATE_CREATE_INFO);
        ti.descriptorUpdateEntryCount = static_cast<uint32_t>(entries.size());
        ti.pDescriptorUpdateEntries = entries.data();
        ti.templateType = VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_DESCRIPTOR_SET;
        ti.descriptorSetLayout = dsl;
        ti.pipelineBindPoint = VK_PIPELINE_BIND_POINT_COMPUTE;
        ti.pipelineLayout = pl;
        VkDescriptorUpdateTemplate tpl = VK_NULL_HANDLE;
        VKCHK(vk.CreateDescriptorUpdateTemplate(c.dev, &ti, nullptr, &tpl));
        auto tplr = c.own(tpl, [&c](VkDescriptorUpdateTemplate h) { vk.DestroyDescriptorUpdateTemplate(c.dev, h, nullptr); });
        VkDescriptorSet s3 = c.alloc_set(pool, dsl);
        vk.UpdateDescriptorSetWithTemplate(c.dev, s3, tpl, &d);
        run("template", pl, pipe, bind_set(s3));
        // free one set, reset the pool, allocate again and re-run (pool reuse)
        VKCHK(vk.FreeDescriptorSets(c.dev, pool, 1, &s1));
        VKCHK(vk.ResetDescriptorPool(c.dev, pool, 0));
        VkDescriptorSet s4 = c.alloc_set(pool, dsl);
        auto w4 = make_writes(s4, d, true);
        vk.UpdateDescriptorSets(c.dev, static_cast<uint32_t>(w4.size()), w4.data(), 0, nullptr);
        run("update-after-pool-reset", pl, pipe, bind_set(s4));
    }

    // Layout B: push descriptors (no dynamic types allowed): push writes, push template.
    if (c.caps.push_desc && vk.CmdPushDescriptorSetKHR) {
        auto dsl = c.set_layout(layout_bindings(false), VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR);
        auto pl = c.pipe_layout({dsl}, {});
        auto pipe = c.compute_pipe(sm, pl);
        DescData d = make_data(false);
        run("push", pl, pipe, [&](VkCommandBuffer cb) {
            auto w = make_writes(VK_NULL_HANDLE, d, false);
            vk.CmdPushDescriptorSetKHR(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, static_cast<uint32_t>(w.size()), w.data());
        });
        if (vk.CmdPushDescriptorSetWithTemplateKHR) {
            auto entries = template_entries(false);
            auto ti = sinit<VkDescriptorUpdateTemplateCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_UPDATE_TEMPLATE_CREATE_INFO);
            ti.descriptorUpdateEntryCount = static_cast<uint32_t>(entries.size());
            ti.pDescriptorUpdateEntries = entries.data();
            ti.templateType = VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_PUSH_DESCRIPTORS;
            ti.descriptorSetLayout = dsl;
            ti.pipelineBindPoint = VK_PIPELINE_BIND_POINT_COMPUTE;
            ti.pipelineLayout = pl;
            ti.set = 0;
            VkDescriptorUpdateTemplate tpl = VK_NULL_HANDLE;
            VKCHK(vk.CreateDescriptorUpdateTemplate(c.dev, &ti, nullptr, &tpl));
            auto tplr = c.own(tpl, [&c](VkDescriptorUpdateTemplate h) { vk.DestroyDescriptorUpdateTemplate(c.dev, h, nullptr); });
            run("push-template", pl, pipe, [&](VkCommandBuffer cb) {
                vk.CmdPushDescriptorSetWithTemplateKHR(cb, tpl, pl, 0, &d);
            });
        }
    } else {
        Reporter::get().line("descriptors: push descriptors not supported, push variants skipped");
    }

    // Layout C: bindings 1 and 2 (the SSBOs) are VK_DESCRIPTOR_TYPE_MUTABLE_EXT.
    if (c.caps.mutable_desc) {
        const VkDescriptorType types[2] = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER};
        std::vector<VkMutableDescriptorTypeListEXT> lists(12, VkMutableDescriptorTypeListEXT{0, nullptr});
        lists[1] = {2, types};
        lists[2] = {2, types};
        auto mi = sinit<VkMutableDescriptorTypeCreateInfoEXT>(VK_STRUCTURE_TYPE_MUTABLE_DESCRIPTOR_TYPE_CREATE_INFO_EXT);
        mi.mutableDescriptorTypeListCount = static_cast<uint32_t>(lists.size());
        mi.pMutableDescriptorTypeLists = lists.data();
        auto b = layout_bindings(true);
        b[1].descriptorType = VK_DESCRIPTOR_TYPE_MUTABLE_EXT;
        b[2].descriptorType = VK_DESCRIPTOR_TYPE_MUTABLE_EXT;
        auto dsl = c.set_layout(b, 0, &mi);
        auto pl = c.pipe_layout({dsl}, {});
        auto pipe = c.compute_pipe(sm, pl);
        std::vector<VkDescriptorPoolSize> msizes;
        std::vector<VkMutableDescriptorTypeListEXT> plists;
        msizes.push_back({VK_DESCRIPTOR_TYPE_MUTABLE_EXT, 2});
        plists.push_back({2, types});
        for (const auto& s : sizes) {
            if (s.type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) continue;
            msizes.push_back({s.type, 1});
            plists.push_back({0, nullptr});
        }
        auto pmi = sinit<VkMutableDescriptorTypeCreateInfoEXT>(VK_STRUCTURE_TYPE_MUTABLE_DESCRIPTOR_TYPE_CREATE_INFO_EXT);
        pmi.mutableDescriptorTypeListCount = static_cast<uint32_t>(plists.size());
        pmi.pMutableDescriptorTypeLists = plists.data();
        auto pool = c.desc_pool(1, msizes, 0, &pmi);
        DescData d = make_data(true);
        VkDescriptorSet s = c.alloc_set(pool, dsl);
        auto w = make_writes(s, d, true);  // the writes name the concrete type STORAGE_BUFFER
        vk.UpdateDescriptorSets(c.dev, static_cast<uint32_t>(w.size()), w.data(), 0, nullptr);
        const uint32_t offs[2] = {static_cast<uint32_t>(dyn_off), static_cast<uint32_t>(dyn_off)};
        run("mutable", pl, pipe, [&](VkCommandBuffer cb) {
            vk.CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &s, 2, offs);
        });
    } else {
        Reporter::get().line("descriptors: mutable descriptor type not supported, variant skipped");
    }
    expect_ok(m, "descriptor delivery");
}

}  // namespace smoke
