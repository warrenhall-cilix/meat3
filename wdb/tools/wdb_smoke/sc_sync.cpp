// Scenarios: timeline, binary_chain, fences.
#include <cstring>

#include "scenarios.h"

namespace smoke {

namespace {

constexpr uint64_t kMs = 1000ull * 1000;

uint64_t counter(Ctx& c, VkSemaphore s) {
    uint64_t v = ~0ull;
    VKCHK(vk.GetSemaphoreCounterValue(c.dev, s, &v));
    return v;
}

VkResult wait_raw(Ctx& c, std::vector<VkSemaphore> s, std::vector<uint64_t> v, bool any, uint64_t timeout_ns) {
    auto wi = sinit<VkSemaphoreWaitInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO);
    wi.flags = any ? VK_SEMAPHORE_WAIT_ANY_BIT : 0;
    wi.semaphoreCount = static_cast<uint32_t>(s.size());
    wi.pSemaphores = s.data();
    wi.pValues = v.data();
    return vk.WaitSemaphores(c.dev, &wi, timeout_ns);
}

void signal(Ctx& c, VkSemaphore s, uint64_t v) {
    auto si = sinit<VkSemaphoreSignalInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO);
    si.semaphore = s;
    si.value = v;
    VKCHK(vk.SignalSemaphore(c.dev, &si));
}

// One batch with optional timeline wait/signal on `s` (0 = none) and an optional command buffer.
void submit_tl(Ctx& c, const QueueRef& q, VkCommandBuffer cb, VkSemaphore s, uint64_t wait_v, uint64_t sig_v, VkFence f = VK_NULL_HANDLE) {
    auto ti = sinit<VkTimelineSemaphoreSubmitInfo>(VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO);
    const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    auto si = sinit<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
    si.pNext = &ti;
    if (wait_v) {
        ti.waitSemaphoreValueCount = 1;
        ti.pWaitSemaphoreValues = &wait_v;
        si.waitSemaphoreCount = 1;
        si.pWaitSemaphores = &s;
        si.pWaitDstStageMask = &stage;
    }
    if (sig_v) {
        ti.signalSemaphoreValueCount = 1;
        ti.pSignalSemaphoreValues = &sig_v;
        si.signalSemaphoreCount = 1;
        si.pSignalSemaphores = &s;
    }
    if (cb) {
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cb;
    }
    c.submit(q, si, f);
}

VkCommandBuffer fill_cb(Ctx& c, const QueueRef& q, VkBuffer b, VkDeviceSize bytes, uint32_t value) {
    VkCommandBuffer cb = c.alloc_cb(q);
    c.begin(cb);
    vk.CmdFillBuffer(cb, b, 0, bytes, value);
    c.mem_barrier(cb);
    c.end(cb);
    return cb;
}

void check_eq(MismatchLog& m, const char* what, uint64_t exp, uint64_t got) { m.check(what, exp, got); }

}  // namespace

// ---- timeline ---------------------------------------------------------------------------------

void sc_timeline(Ctx& c) {
    const uint32_t n = 4096;
    const VkDeviceSize bytes = n * 4ull;
    if (c.queues.size() >= 2 && c.Q(1).family != c.Q(0).family) c.concurrent_families = {c.Q(0).family, c.Q(1).family};
    XformPipe xp = make_xform(c);
    const VkBufferUsageFlags du = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    Buf A = c.buffer(bytes, du, Mem::Device), B = c.buffer(bytes, du, Mem::Device);
    Buf rb = c.buffer(bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, Mem::Readback);
    auto pool = c.desc_pool(1, {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2}});
    VkDescriptorSet ab = c.alloc_set(pool, xp.dsl);
    write_xform_set(c, ab, A.b, 0, bytes, B.b, 0, bytes);
    auto tl = c.semaphore(true, 0);
    MismatchLog m;
    auto read_b = [&]() -> const uint32_t* {
        VkCommandBuffer cb = c.alloc_cb(c.Q());
        c.begin(cb);
        VkBufferCopy cp{0, 0, bytes};
        vk.CmdCopyBuffer(cb, B.b, rb.b, 1, &cp);
        c.mem_barrier(cb);
        c.end(cb);
        c.submit_wait(cb, "timeline readback");
        vk.FreeCommandBuffers(c.dev, c.Q().pool, 1, &cb);
        rb.invalidate();
        return rb.u32();
    };
    auto expect_b_filled = [&](const char* what, uint32_t v) {
        const uint32_t* p = read_b();
        for (uint32_t i = 0; i < n; ++i) m.check(std::string(what) + "[" + std::to_string(i) + "]", v, p[i]);
    };

    set_stage("timeline: host signal / host wait");
    signal(c, tl, 5);
    check_eq(m, "counter after host signal 5", 5, counter(c, tl));
    check_vk(m, "wait(5, 0 ns) VkResult", VK_SUCCESS, wait_raw(c, {tl}, {5}, false, 0));
    check_vk(m, "wait(6, 0 ns) VkResult (VK_TIMEOUT)", VK_TIMEOUT, wait_raw(c, {tl}, {6}, false, 0));
    c.wait_timeline(tl, 5, "host-signalled value");

    set_stage("timeline: submit signals 10, host waits");
    const uint32_t pat = 0x01020304u;
    VkCommandBuffer cbA = fill_cb(c, c.Q(), A.b, bytes, pat);
    submit_tl(c, c.Q(), cbA, tl, 0, 10);
    c.wait_timeline(tl, 10, "submit signal 10");
    check_eq(m, "counter after submit signal 10", 10, counter(c, tl));

    set_stage("timeline: two submits that wait before anything signals");
    // Both submits are queued while the semaphore is still at 10; only the host signal of 20 releases the chain
    // B (waits 20, signals 21) -> C (waits 21, signals 22).
    VkCommandBuffer cbB = c.alloc_cb(c.Q());
    c.begin(cbB);
    rec_xform(c, cbB, xp, ab, 3, n);
    c.mem_barrier(cbB);
    c.end(cbB);
    VkCommandBuffer cbC = fill_cb(c, c.Q(), A.b, bytes, 0x0badf00du);  // runs after B: must not disturb B's input read
    auto fB = c.fence();
    submit_tl(c, c.Q(), cbB, tl, 20, 21, fB);
    submit_tl(c, c.Q(), cbC, tl, 21, 22);
    check_eq(m, "wait(21, 50 ms) before anything signals 20 (VK_TIMEOUT)", VK_TIMEOUT, wait_raw(c, {tl}, {21}, false, 50 * kMs));
    check_eq(m, "counter while the waiters are blocked", 10, counter(c, tl));
    check_eq(m, "fence of the blocked submit (VK_NOT_READY)", VK_NOT_READY, vk.GetFenceStatus(c.dev, fB));
    signal(c, tl, 20);
    c.wait_timeline(tl, 22, "chained submits signal 22");
    c.wait_fence(fB, "chained submit fence");
    check_eq(m, "counter after the chain", 22, counter(c, tl));
    {
        const uint32_t* p = read_b();
        for (uint32_t i = 0; i < n; ++i) m.check("B[" + std::to_string(i) + "] = xform(pattern)", xform(pat, i, 3), p[i]);
    }

    if (c.queues.size() >= 2) {
        set_stage("timeline: wait-before-signal across two queues");
        // The waiter is submitted to queue 1 first; the signaller goes to queue 0 afterwards.
        // Values 24/25 sit between the chain above (22) and the next stage (30): a timeline only moves forward, so
        // every stage must use values above the counter it starts from. (This stage used 60/61 until a two-queue
        // RADV run showed it: the counter was then 61 when the next stage waited for 31, which returned VK_SUCCESS,
        // and that stage's signals of 30 and 31 below the current value are invalid usage.)
        const QueueRef& q1 = c.Q(1);
        VkCommandBuffer cbW = fill_cb(c, q1, B.b, bytes, 0x3c3c3c3cu);
        submit_tl(c, q1, cbW, tl, 24, 25);
        check_eq(m, "wait(25, 50 ms) before the other queue signals 24 (VK_TIMEOUT)", VK_TIMEOUT, wait_raw(c, {tl}, {25}, false, 50 * kMs));
        VkCommandBuffer cbS = fill_cb(c, c.Q(), A.b, bytes, 1);
        submit_tl(c, c.Q(), cbS, tl, 0, 24);
        c.wait_timeline(tl, 25, "cross-queue wait-before-signal");
        check_eq(m, "counter after the cross-queue release", 25, counter(c, tl));
        expect_b_filled("B after the cross-queue release", 0x3c3c3c3cu);
    }

    set_stage("timeline: host signal releases a blocked submit");
    // Precondition of the VK_TIMEOUT check below: nothing has reached 30 yet (the stages above stop at 22 or 25).
    {
        const uint64_t v = counter(c, tl);
        m.check(v < 30 ? std::string("counter before the submit blocked on 30 is below 30")
                       : "counter before the submit blocked on 30 is below 30 (it is " + std::to_string(v) + ")",
                1, v < 30 ? 1 : 0);
    }
    VkCommandBuffer cbD = fill_cb(c, c.Q(), B.b, bytes, 0x5a5a5a5au);
    submit_tl(c, c.Q(), cbD, tl, 30, 31);
    check_eq(m, "wait(31, 50 ms) while blocked on 30 (VK_TIMEOUT)", VK_TIMEOUT, wait_raw(c, {tl}, {31}, false, 50 * kMs));
    signal(c, tl, 30);
    c.wait_timeline(tl, 31, "released submit");
    expect_b_filled("B after release", 0x5a5a5a5au);

    if (c.caps.sync2) {
        set_stage("timeline: vkQueueSubmit2");
        VkCommandBuffer cbE = fill_cb(c, c.Q(), B.b, bytes, 0x77777777u);
        auto wi = sinit<VkSemaphoreSubmitInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO);
        wi.semaphore = tl;
        wi.value = 40;
        wi.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        auto si2 = wi;
        si2.value = 41;
        auto ci = sinit<VkCommandBufferSubmitInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO);
        ci.commandBuffer = cbE;
        auto sb = sinit<VkSubmitInfo2>(VK_STRUCTURE_TYPE_SUBMIT_INFO_2);
        sb.waitSemaphoreInfoCount = 1;
        sb.pWaitSemaphoreInfos = &wi;
        sb.commandBufferInfoCount = 1;
        sb.pCommandBufferInfos = &ci;
        sb.signalSemaphoreInfoCount = 1;
        sb.pSignalSemaphoreInfos = &si2;
        VKCHK(vk.QueueSubmit2(c.Q().q, 1, &sb, VK_NULL_HANDLE));
        signal(c, tl, 40);
        c.wait_timeline(tl, 41, "vkQueueSubmit2 signal 41");
        expect_b_filled("B after QueueSubmit2", 0x77777777u);
    }

    set_stage("timeline: wait-any / wait-all");
    auto t2 = c.semaphore(true, 0), t3 = c.semaphore(true, 0);
    signal(c, t3, 1);
    check_vk(m, "wait-any {t2>=1, t3>=1}", VK_SUCCESS, wait_raw(c, {t2, t3}, {1, 1}, true, 1000 * kMs));
    check_vk(m, "wait-any {t2>=2, t3>=2} (VK_TIMEOUT)", VK_TIMEOUT, wait_raw(c, {t2, t3}, {2, 2}, true, 10 * kMs));
    check_vk(m, "wait-all {t2>=1, t3>=1} (VK_TIMEOUT)", VK_TIMEOUT, wait_raw(c, {t2, t3}, {1, 1}, false, 10 * kMs));
    signal(c, t2, 1);
    check_vk(m, "wait-all {t2>=1, t3>=1}", VK_SUCCESS, wait_raw(c, {t2, t3}, {1, 1}, false, 1000 * kMs));

    set_stage("timeline: chain of 16 blocked submits");
    for (uint64_t v = 100; v < 116; ++v) submit_tl(c, c.Q(), nullptr, tl, v, v + 1);
    check_vk(m, "wait(116, 20 ms) before the host releases the chain (VK_TIMEOUT)", VK_TIMEOUT, wait_raw(c, {tl}, {116}, false, 20 * kMs));
    signal(c, tl, 100);
    c.wait_timeline(tl, 116, "blocked chain");
    check_eq(m, "counter after the chain", 116, counter(c, tl));
    expect_ok(m, "timeline semaphores");
}

// ---- binary_chain -----------------------------------------------------------------------------

void sc_binary_chain(Ctx& c) {
    const QueueRef& q0 = c.Q(0);
    const QueueRef& q1 = c.queues.size() >= 2 ? c.Q(1) : c.Q(0);
    const std::string qdesc = c.queues.size() < 2 ? "one queue"
                              : q1.family == q0.family ? "two queues of family " + std::to_string(q0.family)
                                                       : "queues of families " + std::to_string(q0.family) + " and " + std::to_string(q1.family);
    Reporter::get().line("binary_chain: using %s", qdesc.c_str());
    if (q1.family != q0.family) c.concurrent_families = {q0.family, q1.family};
    const uint32_t n = 16384;
    const VkDeviceSize bytes = n * 4ull;
    XformPipe xp = make_xform(c);
    Buf stage = c.buffer(bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, Mem::Upload);
    const VkBufferUsageFlags du = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    Buf A = c.buffer(bytes, du, Mem::Device), B = c.buffer(bytes, du, Mem::Device);
    Buf rb = c.buffer(bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, Mem::Readback);
    auto pool = c.desc_pool(2, {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 4}});
    VkDescriptorSet ab = c.alloc_set(pool, xp.dsl), ba = c.alloc_set(pool, xp.dsl);
    write_xform_set(c, ab, A.b, 0, bytes, B.b, 0, bytes);
    write_xform_set(c, ba, B.b, 0, bytes, A.b, 0, bytes);
    auto s1 = c.semaphore(false), s2 = c.semaphore(false);
    auto f = c.fence();
    const VkPipelineStageFlags all = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkBufferCopy cp{0, 0, bytes};
    MismatchLog m;
    for (uint32_t it = 0; it < 8; ++it) {
        set_stage("binary_chain: iteration %u", it);
        const std::vector<uint32_t> in = make_input(c.opt.seed, 10 + it, n);
        std::memcpy(stage.p, in.data(), bytes);
        stage.flush();
        VkCommandBuffer cb0 = c.alloc_cb(q0), cb1 = c.alloc_cb(q1), cb2 = c.alloc_cb(q0);
        c.begin(cb0);
        vk.CmdCopyBuffer(cb0, stage.b, A.b, 1, &cp);
        c.mem_barrier(cb0);
        rec_xform(c, cb0, xp, ab, 3, n);
        c.mem_barrier(cb0);
        c.end(cb0);
        c.begin(cb1);
        rec_xform(c, cb1, xp, ba, 5, n);
        c.mem_barrier(cb1);
        c.end(cb1);
        c.begin(cb2);
        rec_xform(c, cb2, xp, ab, 7, n);
        c.mem_barrier(cb2);
        vk.CmdCopyBuffer(cb2, B.b, rb.b, 1, &cp);
        c.mem_barrier(cb2);
        c.end(cb2);

        auto si = sinit<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cb0;
        si.signalSemaphoreCount = 1;
        VkSemaphore h1 = s1, h2 = s2;
        si.pSignalSemaphores = &h1;
        c.submit(q0, si);
        si.pCommandBuffers = &cb1;
        si.waitSemaphoreCount = 1;
        si.pWaitSemaphores = &h1;
        si.pWaitDstStageMask = &all;
        si.pSignalSemaphores = &h2;
        c.submit(q1, si);
        si.pCommandBuffers = &cb2;
        si.pWaitSemaphores = &h2;
        si.signalSemaphoreCount = 0;
        si.pSignalSemaphores = nullptr;
        c.submit(q0, si, f);
        c.wait_fence(f, "binary chain");
        VKCHK(vk.ResetFences(c.dev, 1, f.ptr()));
        rb.invalidate();
        for (uint32_t i = 0; i < n; ++i)
            m.check("iter" + std::to_string(it) + " out[" + std::to_string(i) + "]", xform(xform(xform(in[i], i, 3), i, 5), i, 7), rb.u32()[i]);
        vk.FreeCommandBuffers(c.dev, q0.pool, 1, &cb0);
        vk.FreeCommandBuffers(c.dev, q1.pool, 1, &cb1);
        vk.FreeCommandBuffers(c.dev, q0.pool, 1, &cb2);
        expect_ok(m, "binary semaphore chain");
    }

    set_stage("binary_chain: fan-in of two semaphores");
    const VkDeviceSize half = 4096;
    Buf X = c.buffer(half, du, Mem::Device), Y = c.buffer(half, du, Mem::Device);
    Buf rb2 = c.buffer(2 * half, VK_BUFFER_USAGE_TRANSFER_DST_BIT, Mem::Readback);
    VkCommandBuffer cx = c.alloc_cb(q0), cy = c.alloc_cb(q1), cj = c.alloc_cb(q0);
    for (auto [cb, buf, val] : {std::tuple{cx, X.b, 0x11111111u}, std::tuple{cy, Y.b, 0x22222222u}}) {
        c.begin(cb);
        vk.CmdFillBuffer(cb, buf, 0, half, val);
        c.mem_barrier(cb);
        c.end(cb);
    }
    c.begin(cj);
    VkBufferCopy cx_{0, 0, half}, cy_{0, half, half};
    vk.CmdCopyBuffer(cj, X.b, rb2.b, 1, &cx_);
    vk.CmdCopyBuffer(cj, Y.b, rb2.b, 1, &cy_);
    c.mem_barrier(cj);
    c.end(cj);
    auto sa = c.semaphore(false), sb = c.semaphore(false);
    VkSemaphore ha = sa, hb = sb;
    auto si = sinit<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
    si.commandBufferCount = 1;
    si.signalSemaphoreCount = 1;
    si.pCommandBuffers = &cx;
    si.pSignalSemaphores = &ha;
    c.submit(q0, si);
    si.pCommandBuffers = &cy;
    si.pSignalSemaphores = &hb;
    c.submit(q1, si);
    const VkSemaphore both[2] = {ha, hb};
    const VkPipelineStageFlags stages[2] = {all, all};
    auto sj = sinit<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
    sj.waitSemaphoreCount = 2;
    sj.pWaitSemaphores = both;
    sj.pWaitDstStageMask = stages;
    sj.commandBufferCount = 1;
    sj.pCommandBuffers = &cj;
    c.submit(q0, sj, f);
    c.wait_fence(f, "binary fan-in");
    rb2.invalidate();
    for (uint32_t i = 0; i < half / 4; ++i) {
        m.check("fan-in X[" + std::to_string(i) + "]", 0x11111111u, rb2.u32()[i]);
        m.check("fan-in Y[" + std::to_string(i) + "]", 0x22222222u, rb2.u32()[half / 4 + i]);
    }
    expect_ok(m, "binary semaphore fan-in");
}

// ---- fences -----------------------------------------------------------------------------------

void sc_fences(Ctx& c) {
    constexpr uint32_t N = 16;
    MismatchLog m;
    std::vector<Res<VkFence>> fs;
    std::vector<VkFence> all;
    for (uint32_t i = 0; i < N; ++i) {
        fs.push_back(c.fence(false));
        all.push_back(fs.back());
    }
    auto status = [&](uint32_t i) { return vk.GetFenceStatus(c.dev, all[i]); };
    auto wait = [&](std::vector<VkFence> v, bool wait_all, uint64_t ns) {
        return vk.WaitForFences(c.dev, static_cast<uint32_t>(v.size()), v.data(), wait_all ? VK_TRUE : VK_FALSE, ns);
    };
    auto signal_fence = [&](uint32_t i) { VKCHK(vk.QueueSubmit(c.Q().q, 0, nullptr, all[i])); };
    auto bounded = [&](std::vector<VkFence> v, bool wait_all, const char* what) {
        const VkResult r = wait(v, wait_all, c.op_timeout_ns);
        if (r == VK_TIMEOUT) {
            c.poisoned = true;
            throw TimeoutError(std::string("fence wait '") + what + "' timed out");
        }
        if (r != VK_SUCCESS) throw VkError(r, what);
    };

    set_stage("fences: unsignalled state");
    for (uint32_t i = 0; i < N; ++i) check_vk(m, "status of new fence " + std::to_string(i) + " (VK_NOT_READY)", VK_NOT_READY, status(i));
    check_vk(m, "wait-all 0 ns on unsignalled fences (VK_TIMEOUT)", VK_TIMEOUT, wait(all, true, 0));
    check_vk(m, "wait-any 0 ns on unsignalled fences (VK_TIMEOUT)", VK_TIMEOUT, wait(all, false, 0));
    check_vk(m, "wait-any 5 ms on unsignalled fences (VK_TIMEOUT)", VK_TIMEOUT, wait(all, false, 5 * kMs));

    set_stage("fences: wait-any");
    signal_fence(5);
    bounded(all, false, "wait-any with one fence signalled");
    check_vk(m, "status fence 5 after wait-any", VK_SUCCESS, status(5));
    check_vk(m, "status fence 4 (never submitted)", VK_NOT_READY, status(4));

    set_stage("fences: wait-all subset, reset");
    signal_fence(2);
    signal_fence(9);
    signal_fence(11);
    bounded({all[2], all[5], all[9], all[11]}, true, "wait-all on 4 fences");
    check_vk(m, "wait-all over a set containing an unsignalled fence (VK_TIMEOUT)", VK_TIMEOUT, wait({all[2], all[3]}, true, 5 * kMs));
    VKCHK(vk.ResetFences(c.dev, 2, std::vector<VkFence>{all[2], all[5]}.data()));
    check_vk(m, "status fence 2 after reset", VK_NOT_READY, status(2));
    check_vk(m, "status fence 5 after reset", VK_NOT_READY, status(5));
    check_vk(m, "status fence 9 (not reset)", VK_SUCCESS, status(9));
    check_vk(m, "status fence 11 (not reset)", VK_SUCCESS, status(11));

    set_stage("fences: wait-all over all");
    for (uint32_t i = 0; i < N; ++i)
        if (status(i) != VK_SUCCESS) signal_fence(i);
    bounded(all, true, "wait-all over 16 fences");
    for (uint32_t i = 0; i < N; ++i) check_vk(m, "status fence " + std::to_string(i) + " (VK_SUCCESS)", VK_SUCCESS, status(i));
    VKCHK(vk.ResetFences(c.dev, N, all.data()));
    for (uint32_t i = 0; i < N; ++i) check_vk(m, "status fence " + std::to_string(i) + " after reset-all", VK_NOT_READY, status(i));

    set_stage("fences: created signalled");
    auto sig = c.fence(true);
    check_vk(m, "status of a fence created signalled", VK_SUCCESS, vk.GetFenceStatus(c.dev, sig));
    bounded({sig.get()}, true, "wait on a signalled fence");
    VKCHK(vk.ResetFences(c.dev, 1, sig.ptr()));
    check_vk(m, "status after resetting a signalled fence", VK_NOT_READY, vk.GetFenceStatus(c.dev, sig));

    set_stage("fences: reuse around real work");
    XformPipe xp = make_xform(c);
    const uint32_t n = 1024;
    Buf a = c.buffer(n * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, Mem::Device);
    Buf b = c.buffer(n * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, Mem::Device);
    Buf rb = c.buffer(n * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, Mem::Readback);
    auto pool = c.desc_pool(1, {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2}});
    VkDescriptorSet s = c.alloc_set(pool, xp.dsl);
    write_xform_set(c, s, a.b, 0, n * 4, b.b, 0, n * 4);
    for (uint32_t round = 0; round < 50; ++round) {
        VkCommandBuffer cb = c.alloc_cb(c.Q());
        c.begin(cb);
        vk.CmdFillBuffer(cb, a.b, 0, n * 4, round * 0x01010101u);
        c.mem_barrier(cb);
        rec_xform(c, cb, xp, s, 3, n);
        c.mem_barrier(cb);
        VkBufferCopy cp{0, 0, n * 4};
        vk.CmdCopyBuffer(cb, b.b, rb.b, 1, &cp);
        c.mem_barrier(cb);
        c.end(cb);
        c.submit_cb(c.Q(), cb, all[0]);
        bounded({all[0]}, true, "reused fence");
        VKCHK(vk.ResetFences(c.dev, 1, &all[0]));
        rb.invalidate();
        for (uint32_t i = 0; i < n; i += 97) m.check("round " + std::to_string(round) + " out[" + std::to_string(i) + "]", xform(round * 0x01010101u, i, 3), rb.u32()[i]);
        vk.FreeCommandBuffers(c.dev, c.Q().pool, 1, &cb);
    }
    expect_ok(m, "fences");
}

}  // namespace smoke
