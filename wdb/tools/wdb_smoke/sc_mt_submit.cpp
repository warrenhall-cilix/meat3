// Scenario: mt_submit. Several threads submit concurrently, first all to queue 0 and then spread over every queue the
// device exposes, each queue guarded by its own mutex (vkQueueSubmit* needs external synchronisation per queue). Every
// submission is verified on readback, so a lost, reordered or cross-wired submit in a layer's queue path shows up as a
// mismatch naming the phase, thread, queue and iteration.
#include <algorithm>
#include <cstring>
#include <mutex>
#include <thread>

#include "scenarios.h"

namespace smoke {

namespace {

const char* path_name(SubmitPath p) {
    switch (p) {
        case SubmitPath::Timeline: return "timeline";
        case SubmitPath::Submit2: return "submit2";
        default: return "fence";
    }
}

}  // namespace

void sc_mt_submit(Ctx& c) {
    constexpr uint32_t T = 6, iters = 24;
    const uint32_t n = 4096;
    const VkDeviceSize bytes = n * 4ull;
    set_stage("mt_submit: setup");
    if (c.queues.size() >= 2) {
        // Buffers are touched from every queue family in phase 1; concurrent sharing avoids ownership transfers.
        std::vector<uint32_t> fams;
        for (const auto& q : c.queues)
            if (std::find(fams.begin(), fams.end(), q.family) == fams.end()) fams.push_back(q.family);
        if (fams.size() > 1) c.concurrent_families = fams;
    }
    XformPipe xp = make_xform(c);
    const VkBufferUsageFlags du = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;

    struct PerThread {
        std::vector<uint32_t> in;
        Buf stage, a, b, rb;
        Res<VkDescriptorPool> dpool;
        VkDescriptorSet set = VK_NULL_HANDLE;
        Res<VkFence> fence;
        Res<VkSemaphore> tl;
        uint64_t tl_value = 0;
        MismatchLog m{4};
        std::exception_ptr err;
    };
    std::vector<PerThread> pt(T);
    for (uint32_t t = 0; t < T; ++t) {
        PerThread& p = pt[t];
        p.in = make_input(c.opt.seed, 20 + t, n);
        p.stage = c.buffer(bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, Mem::Upload);
        std::memcpy(p.stage.p, p.in.data(), bytes);
        p.stage.flush();
        p.a = c.buffer(bytes, du, Mem::Device);
        p.b = c.buffer(bytes, du, Mem::Device);
        p.rb = c.buffer(bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, Mem::Readback);
        p.dpool = c.desc_pool(1, {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2}});
        p.set = c.alloc_set(p.dpool, xp.dsl);
        write_xform_set(c, p.set, p.a.b, 0, bytes, p.b.b, 0, bytes);
        p.fence = c.fence();
        if (c.caps.timeline) p.tl = c.semaphore(true, 0);
    }
    std::vector<std::mutex> qmu(c.queues.size());
    const uint32_t nq = static_cast<uint32_t>(c.queues.size());
    std::string qdesc;
    for (uint32_t i = 0; i < nq; ++i)
        qdesc += (i ? " " : "") + std::to_string(i) + ":f" + std::to_string(c.Q(i).family) + "/i" + std::to_string(c.Q(i).index);
    Reporter::get().line("mt_submit: %u threads x %u submits per phase, queues [%s], timeline=%d sync2=%d", T, iters, qdesc.c_str(),
                         c.caps.timeline ? 1 : 0, c.caps.sync2 ? 1 : 0);

    const uint32_t phases = nq > 1 ? 2 : 1;
    if (phases == 1) Reporter::get().line("mt_submit: one queue only, the multi-queue phase is skipped");
    for (uint32_t phase = 0; phase < phases; ++phase) {
        set_stage("mt_submit: phase %u (%s)", phase, phase == 0 ? "all threads on queue 0" : "threads spread over queues");
        std::vector<std::thread> th;
        for (uint32_t t = 0; t < T; ++t)
            th.emplace_back([&, t, phase] {
                PerThread& p = pt[t];
                try {
                    const uint32_t qi = mt_submit_queue(phase, t, nq);
                    const QueueRef& q = c.Q(qi);
                    auto pool = c.cmd_pool(q.family);
                    VkCommandBuffer cb = c.alloc_cb(pool);
                    for (uint32_t it = 0; it < iters; ++it) {
                        const uint32_t k = mt_submit_k(t, phase * iters + it);  // never repeats across phases
                        c.begin(cb);
                        VkBufferCopy cp{0, 0, bytes};
                        vk.CmdCopyBuffer(cb, p.stage.b, p.a.b, 1, &cp);
                        c.mem_barrier(cb);
                        rec_xform(c, cb, xp, p.set, k, n);
                        c.mem_barrier(cb);
                        vk.CmdCopyBuffer(cb, p.b.b, p.rb.b, 1, &cp);
                        c.mem_barrier(cb);
                        c.end(cb);
                        const SubmitPath path = mt_submit_path(it, c.caps.timeline, c.caps.sync2);
                        const std::string what = "mt_submit phase " + std::to_string(phase) + " thread " + std::to_string(t) + " queue " +
                                                 std::to_string(qi) + " iter " + std::to_string(it) + " (" + path_name(path) + ")";
                        if (path == SubmitPath::Timeline) {
                            const uint64_t v = ++p.tl_value;
                            VkSemaphore s = p.tl;
                            auto ts = sinit<VkTimelineSemaphoreSubmitInfo>(VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO);
                            ts.signalSemaphoreValueCount = 1;
                            ts.pSignalSemaphoreValues = &v;
                            auto si = sinit<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
                            si.pNext = &ts;
                            si.commandBufferCount = 1;
                            si.pCommandBuffers = &cb;
                            si.signalSemaphoreCount = 1;
                            si.pSignalSemaphores = &s;
                            {
                                std::lock_guard<std::mutex> lk(qmu[qi]);
                                c.submit(q, si);
                            }
                            c.wait_timeline(p.tl, v, what.c_str());
                        } else {
                            if (path == SubmitPath::Submit2) {
                                auto ci = sinit<VkCommandBufferSubmitInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO);
                                ci.commandBuffer = cb;
                                auto sb = sinit<VkSubmitInfo2>(VK_STRUCTURE_TYPE_SUBMIT_INFO_2);
                                sb.commandBufferInfoCount = 1;
                                sb.pCommandBufferInfos = &ci;
                                std::lock_guard<std::mutex> lk(qmu[qi]);
                                VKCHK(vk.QueueSubmit2(q.q, 1, &sb, p.fence));
                            } else {
                                std::lock_guard<std::mutex> lk(qmu[qi]);
                                c.submit_cb(q, cb, p.fence);
                            }
                            c.wait_fence(p.fence, what.c_str());
                            VKCHK(vk.ResetFences(c.dev, 1, p.fence.ptr()));
                        }
                        p.rb.invalidate();
                        const uint32_t* got = p.rb.u32();
                        size_t bad = 0;
                        for (uint32_t i = 0; i < n; ++i)
                            if (got[i] != xform(p.in[i], i, k) && bad++ < 2) p.m.check(what + " [" + std::to_string(i) + "]", xform(p.in[i], i, k), got[i]);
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
    }
    MismatchLog all;
    for (auto& p : pt)
        for (const auto& l : p.m.lines()) all.fail(l);
    expect_ok(all, "multi-threaded submission");
    Reporter::get().line("mt_submit: %u submissions verified", T * iters * phases);
}

}  // namespace smoke
