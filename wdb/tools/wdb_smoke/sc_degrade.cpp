// Scenarios: after_degrade, after_degrade_mt. Explicit only (not part of "all"): they are the application side of the mirror
// stall test (WDB_TEST_B_STALL, scripts/test-mirror-lavapipe.sh 5.14). The first submit stalls on B and the wait degrades it;
// the application then keeps going with everything that must no longer reach B (invariant 22) and checks its GPU work on
// readback. Without the layer they are plain compute loops.
#include <algorithm>
#include <cstddef>
#include <cstring>
#include <exception>
#include <memory>
#include <mutex>
#include <thread>

#include "scenarios.h"

namespace smoke {

namespace {

constexpr VkDeviceSize kNoTimeout = 2000000000ull;  // WaitSemaphores on a value already signalled: returns at once

// Created after the degrade: on A only under the layer. A compute pipeline (shader module, set layout, pipeline layout), a
// descriptor pool, buffers and an image, a set-update template and, where push descriptors exist, a push-template pipeline.
struct Post {
    XformPipe xp;
    Res<VkDescriptorPool> pool;  // FREE_DESCRIPTOR_SET: sets are freed one by one, and the pool is reset
    Buf a, b;
    Img img;
    Res<VkDescriptorUpdateTemplate> tpl;
    Res<VkDescriptorSetLayout> push_dsl;
    Res<VkPipelineLayout> push_pl;
    Res<VkPipeline> push_pipe;
    Res<VkDescriptorUpdateTemplate> push_tpl;
};

std::vector<VkDescriptorUpdateTemplateEntry> xform_entries() {
    std::vector<VkDescriptorUpdateTemplateEntry> e(2);
    for (uint32_t i = 0; i < 2; ++i) {
        e[i].dstBinding = i;
        e[i].descriptorCount = 1;
        e[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        e[i].offset = sizeof(VkDescriptorBufferInfo) * i;
        e[i].stride = sizeof(VkDescriptorBufferInfo);
    }
    return e;
}

Res<VkDescriptorUpdateTemplate> make_template(Ctx& c, VkDescriptorUpdateTemplateType type, VkDescriptorSetLayout dsl, VkPipelineLayout pl) {
    const auto entries = xform_entries();
    auto ti = sinit<VkDescriptorUpdateTemplateCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_UPDATE_TEMPLATE_CREATE_INFO);
    ti.descriptorUpdateEntryCount = static_cast<uint32_t>(entries.size());
    ti.pDescriptorUpdateEntries = entries.data();
    ti.templateType = type;
    ti.descriptorSetLayout = dsl;
    ti.pipelineBindPoint = VK_PIPELINE_BIND_POINT_COMPUTE;
    ti.pipelineLayout = pl;
    VkDescriptorUpdateTemplate t = VK_NULL_HANDLE;
    VKCHK(vk.CreateDescriptorUpdateTemplate(c.dev, &ti, nullptr, &t));
    return c.own(t, [&c](VkDescriptorUpdateTemplate h) { vk.DestroyDescriptorUpdateTemplate(c.dev, h, nullptr); });
}

std::unique_ptr<Post> make_post(Ctx& c, VkDeviceSize bytes) {
    auto p = std::make_unique<Post>();
    p->xp = make_xform(c);
    p->pool = c.desc_pool(4, {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 8}}, VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT);
    const VkBufferUsageFlags du = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    p->a = c.buffer(bytes, du, Mem::Device);
    p->b = c.buffer(bytes, du, Mem::Device);
    p->img = c.image2d(16, 16, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    p->tpl = make_template(c, VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_DESCRIPTOR_SET, p->xp.dsl, VK_NULL_HANDLE);
    if (c.caps.push_desc && vk.CmdPushDescriptorSetWithTemplateKHR) {
        VkDescriptorSetLayoutBinding b[2]{};
        for (uint32_t i = 0; i < 2; ++i) {
            b[i].binding = i;
            b[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            b[i].descriptorCount = 1;
            b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        }
        p->push_dsl = c.set_layout({b[0], b[1]}, VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR);
        p->push_pl = c.pipe_layout({p->push_dsl}, {{VK_SHADER_STAGE_COMPUTE_BIT, 0, 8}});
        p->push_pipe = c.compute_pipe(p->xp.sm, p->push_pl);
        p->push_tpl = make_template(c, VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_PUSH_DESCRIPTORS, p->push_dsl, p->push_pl);
    }
    return p;
}

void host_side(Ctx& c, VkQueryPool qp, VkEvent ev, VkSemaphore tl, uint64_t v, MismatchLog& m, const std::string& what) {
    if (c.caps.host_query_reset) vk.ResetQueryPool(c.dev, qp, 0, 2);
    VKCHK(vk.SetEvent(c.dev, ev));
    VKCHK(vk.ResetEvent(c.dev, ev));
    if (!tl) return;
    auto si = sinit<VkSemaphoreSignalInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO);
    si.semaphore = tl;
    si.value = v;
    VKCHK(vk.SignalSemaphore(c.dev, &si));
    auto wi = sinit<VkSemaphoreWaitInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO);
    wi.semaphoreCount = 1;
    wi.pSemaphores = &tl;
    wi.pValues = &v;
    m.check(what + " vkWaitSemaphores returned VK_SUCCESS", 1, vk.WaitSemaphores(c.dev, &wi, kNoTimeout) == VK_SUCCESS ? 1 : 0);
    uint64_t cur = 0;
    VKCHK(vk.GetSemaphoreCounterValue(c.dev, tl, &cur));
    m.check(what + " counter value", v, cur);
}

}  // namespace

// ---- after_degrade ----------------------------------------------------------------------------
// --frames frames after the stalled one. Every frame: host-side calls (descriptor updates, by write and by template, query pool
// reset, event set / reset, timeline signal, wait and counter value, a debug name), command-buffer and command-pool resets and
// trims, descriptor set frees and pool resets, and GPU work checked on readback. It mixes objects made before the degrade
// (on both devices) with ones made after it (on A only), and destroys everything at the end.
void sc_after_degrade(Ctx& c) {
    set_stage("after_degrade: setup");
    const uint32_t n = 4099;
    const VkDeviceSize bytes = n * 4ull;
    XformPipe xp = make_xform(c);
    const VkBufferUsageFlags du = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    Buf stage = c.buffer(bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, Mem::Upload);
    Buf a = c.buffer(bytes, du, Mem::Device), b = c.buffer(bytes, du, Mem::Device);
    Buf rb = c.buffer(bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, Mem::Readback);
    auto pool = c.desc_pool(3, {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 6}}, VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT);
    VkDescriptorSet sets[2] = {c.alloc_set(pool, xp.dsl), c.alloc_set(pool, xp.dsl)};
    Res<VkDescriptorUpdateTemplate> tpl_pre = make_template(c, VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_DESCRIPTOR_SET, xp.dsl, VK_NULL_HANDLE);
    Res<VkQueryPool> qp = c.query_pool(VK_QUERY_TYPE_TIMESTAMP, 2);
    auto ei = sinit<VkEventCreateInfo>(VK_STRUCTURE_TYPE_EVENT_CREATE_INFO);
    VkEvent ev_h = VK_NULL_HANDLE;
    VKCHK(vk.CreateEvent(c.dev, &ei, nullptr, &ev_h));
    Res<VkEvent> ev = c.own(ev_h, [&c](VkEvent h) { vk.DestroyEvent(c.dev, h, nullptr); });
    Res<VkSemaphore> tl;
    if (c.caps.timeline) tl = c.semaphore(true, 0);
    Res<VkCommandPool> cpool = c.cmd_pool(c.Q().family);
    VkCommandBuffer cb = c.alloc_cb(cpool);
    std::unique_ptr<Post> post;

    const bool ts = c.Q().ts_bits != 0;  // the resets still run without timestamps
    MismatchLog m;
    const uint32_t frames = std::max<uint32_t>(c.opt.frames, 1);
    for (uint32_t f = 0; f <= frames; ++f) {  // frame 0 is the submit that stalls on B
        set_stage("after_degrade: frame %u", f);
        const std::string what = "frame " + std::to_string(f);
        if (f == 1) post = make_post(c, bytes);  // after the degrade
        const bool use_post = post && (f % 2 == 1);
        const uint32_t k = 3 + 2 * (f % 5);
        const std::vector<uint32_t> in = make_input(c.opt.seed, 100 + f, n);
        std::memcpy(stage.p, in.data(), bytes);
        stage.flush();
        VkBuffer bin = use_post ? post->a.b : a.b, bout = use_post ? post->b.b : b.b;
        const VkDescriptorBufferInfo bi[2] = {{bin, 0, bytes}, {bout, 0, bytes}};

        // the set this frame binds: a pre-degrade one, or one allocated now from the post-degrade pool (freed below)
        VkDescriptorSet s = use_post ? c.alloc_set(post->pool, post->xp.dsl) : sets[f & 1];
        const bool push = use_post && post->push_pipe && f % 4 == 3;
        if (f % 3 == 1) vk.UpdateDescriptorSetWithTemplate(c.dev, s, use_post ? post->tpl.get() : tpl_pre.get(), bi);
        else write_xform_set(c, s, bin, 0, bytes, bout, 0, bytes);
        host_side(c, qp, ev, tl, f + 1, m, what);
        c.name(VK_OBJECT_TYPE_BUFFER, reinterpret_cast<uint64_t>(a.b), f & 1 ? "after_degrade A odd" : "after_degrade A even");

        // command buffer: reset on its own, or with its pool; the pool is trimmed every frame
        if (f > 0) {
            if (f % 2 == 0) VKCHK(vk.ResetCommandPool(c.dev, cpool, 0));
            else VKCHK(vk.ResetCommandBuffer(cb, 0));
        }
        vk.TrimCommandPool(c.dev, cpool, 0);
        c.begin(cb);
        if (!c.caps.host_query_reset) vk.CmdResetQueryPool(cb, qp, 0, 2);
        if (ts) vk.CmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, qp, 0);
        VkBufferCopy cp{0, 0, bytes};
        vk.CmdCopyBuffer(cb, stage.b, bin, 1, &cp);
        c.mem_barrier(cb);
        if (push) {
            vk.CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, post->push_pipe);
            vk.CmdPushDescriptorSetWithTemplateKHR(cb, post->push_tpl, post->push_pl, 0, bi);
            const uint32_t pc[2] = {k, n};
            vk.CmdPushConstants(cb, post->push_pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, pc);
            vk.CmdDispatch(cb, (n + 63) / 64, 1, 1);
        } else {
            rec_xform(c, cb, use_post ? post->xp : xp, s, k, n);
        }
        c.mem_barrier(cb);
        vk.CmdCopyBuffer(cb, bout, rb.b, 1, &cp);
        if (post) {
            c.transition(cb, post->img.i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
            const VkClearColorValue cc{{0.25f, 0.5f, 0.75f, 1.0f}};
            const VkImageSubresourceRange rr{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vk.CmdClearColorImage(cb, post->img.i, VK_IMAGE_LAYOUT_GENERAL, &cc, 1, &rr);
        }
        c.mem_barrier(cb);
        if (ts) vk.CmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qp, 1);
        c.end(cb);
        c.submit_wait(cb, "after_degrade");
        rb.invalidate();
        for (uint32_t i = 0; i < n; ++i) m.check(what + " out[" + std::to_string(i) + "]", xform(in[i], i, k), rb.u32()[i]);
        expect_ok(m, "after_degrade " + what);

        if (use_post) {  // descriptor churn on the post-degrade pool: free the set now, reset the whole pool now and then
            VKCHK(vk.FreeDescriptorSets(c.dev, post->pool, 1, &s));
            if (f % 4 == 1) VKCHK(vk.ResetDescriptorPool(c.dev, post->pool, 0));
        }
    }
    set_stage("after_degrade: frees and destroy");
    // the pre-degrade pool (on both devices): free one set, then reset the pool
    VKCHK(vk.FreeDescriptorSets(c.dev, pool, 1, &sets[0]));
    VKCHK(vk.ResetDescriptorPool(c.dev, pool, 0));
    VKCHK(vk.ResetCommandPool(c.dev, cpool, 0));
    vk.FreeCommandBuffers(c.dev, cpool, 1, &cb);
}

// ---- after_degrade_mt -------------------------------------------------------------------------
// Two threads record, submit, wait and destroy for --frames iterations each while the degrade happens under them: each
// iteration updates its descriptor set, makes a transient buffer with its own memory, fills it on the GPU, checks the transform
// on readback and destroys the transient objects. One queue, guarded by a mutex (external synchronisation).
void sc_after_degrade_mt(Ctx& c) {
    set_stage("after_degrade_mt: setup");
    constexpr uint32_t T = 2;
    const uint32_t n = 4099;
    const VkDeviceSize bytes = n * 4ull;
    XformPipe xp = make_xform(c);
    const VkBufferUsageFlags du = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    struct PerThread {
        Buf stage, a, b, rb;
        VkDescriptorSet set = VK_NULL_HANDLE;
        Res<VkFence> fence;
        MismatchLog m;
        std::exception_ptr err;
    };
    auto pool = c.desc_pool(T, {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2 * T}});
    std::vector<PerThread> pt(T);
    for (PerThread& p : pt) {
        p.stage = c.buffer(bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, Mem::Upload);
        p.a = c.buffer(bytes, du, Mem::Device);
        p.b = c.buffer(bytes, du, Mem::Device);
        p.rb = c.buffer(bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, Mem::Readback);
        p.set = c.alloc_set(pool, xp.dsl);
        p.fence = c.fence();
    }
    const uint32_t frames = std::max<uint32_t>(c.opt.frames, 1);
    std::mutex qmu;
    set_stage("after_degrade_mt: %u threads x %u iterations", T, frames + 1);
    std::vector<std::thread> th;
    for (uint32_t t = 0; t < T; ++t)
        th.emplace_back([&, t] {
            PerThread& p = pt[t];
            try {
                const QueueRef& q = c.Q();
                auto cpool = c.cmd_pool(q.family);
                VkCommandBuffer cb = c.alloc_cb(cpool);
                for (uint32_t it = 0; it <= frames; ++it) {
                    const std::string what = "thread " + std::to_string(t) + " iter " + std::to_string(it);
                    const uint32_t k = 3 + 2 * ((it + t) % 5);
                    const std::vector<uint32_t> in = make_input(c.opt.seed, 1000 * (t + 1) + it, n);
                    std::memcpy(p.stage.p, in.data(), bytes);
                    p.stage.flush();
                    write_xform_set(c, p.set, p.a.b, 0, bytes, p.b.b, 0, bytes);

                    // transient buffer + memory, filled on the GPU, destroyed once the fence has signalled
                    auto bci = sinit<VkBufferCreateInfo>(VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO);
                    bci.size = 4096;
                    bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
                    VkBuffer tb = VK_NULL_HANDLE;
                    VKCHK(vk.CreateBuffer(c.dev, &bci, nullptr, &tb));
                    VkMemoryRequirements rq{};
                    vk.GetBufferMemoryRequirements(c.dev, tb, &rq);
                    const int type = c.find_type(rq.memoryTypeBits, 0, 0);
                    if (type < 0) {
                        vk.DestroyBuffer(c.dev, tb, nullptr);
                        throw Fail("no memory type for a transfer buffer");
                    }
                    auto mai = sinit<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
                    mai.allocationSize = rq.size;
                    mai.memoryTypeIndex = static_cast<uint32_t>(type);
                    VkDeviceMemory tm = VK_NULL_HANDLE;
                    VKCHK(vk.AllocateMemory(c.dev, &mai, nullptr, &tm));
                    VKCHK(vk.BindBufferMemory(c.dev, tb, tm, 0));

                    c.begin(cb);
                    VkBufferCopy cp{0, 0, bytes};
                    vk.CmdCopyBuffer(cb, p.stage.b, p.a.b, 1, &cp);
                    c.mem_barrier(cb);
                    rec_xform(c, cb, xp, p.set, k, n);
                    c.mem_barrier(cb);
                    vk.CmdCopyBuffer(cb, p.b.b, p.rb.b, 1, &cp);
                    vk.CmdFillBuffer(cb, tb, 0, VK_WHOLE_SIZE, it);
                    c.mem_barrier(cb);
                    c.end(cb);
                    {
                        std::lock_guard<std::mutex> lk(qmu);
                        c.submit_cb(q, cb, p.fence);
                    }
                    c.wait_fence(p.fence, what.c_str());
                    VKCHK(vk.ResetFences(c.dev, 1, p.fence.ptr()));
                    vk.DestroyBuffer(c.dev, tb, nullptr);
                    vk.FreeMemory(c.dev, tm, nullptr);

                    p.rb.invalidate();
                    const uint32_t* got = p.rb.u32();
                    size_t bad = 0;
                    for (uint32_t i = 0; i < n; ++i)
                        if (got[i] != xform(in[i], i, k) && bad++ < 2) p.m.check(what + " [" + std::to_string(i) + "]", xform(in[i], i, k), got[i]);
                    if (bad) {
                        p.m.fail(what + ": " + std::to_string(bad) + " of " + std::to_string(n) + " words wrong");
                        break;  // one bad iteration per thread is enough to diagnose
                    }
                }
            } catch (...) {
                p.err = std::current_exception();
            }
        });
    for (auto& x : th) x.join();
    for (auto& p : pt)
        if (p.err) std::rethrow_exception(p.err);
    MismatchLog all;
    for (auto& p : pt)
        for (const auto& l : p.m.lines()) all.fail(l);
    expect_ok(all, "after_degrade_mt");
}

}  // namespace smoke
