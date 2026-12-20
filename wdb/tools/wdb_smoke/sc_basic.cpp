// Scenarios: compute, render_dynamic, render_renderpass, secondary, mt_record.
#include <cstring>
#include <mutex>
#include <thread>

#include "scenarios.h"

namespace smoke {

// ---- compute ----------------------------------------------------------------------------------

void sc_compute(Ctx& c) {
    set_stage("compute: setup");
    const uint32_t n = 100003;  // not a multiple of the workgroup size
    const VkDeviceSize bytes = n * 4ull;
    const uint32_t ks[3] = {3, 5, 7};
    XformPipe xp = make_xform(c);
    const std::vector<uint32_t> in = make_input(c.opt.seed, 1, n);
    Buf stage = c.buffer(bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, Mem::Upload);
    std::memcpy(stage.p, in.data(), bytes);
    stage.flush();
    const VkBufferUsageFlags du = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    Buf a = c.buffer(bytes, du, Mem::Device), b = c.buffer(bytes, du, Mem::Device);
    Buf rb = c.buffer(bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, Mem::Readback);
    c.name(VK_OBJECT_TYPE_BUFFER, reinterpret_cast<uint64_t>(a.b), "smoke compute A");
    auto pool = c.desc_pool(3, {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 6}});
    VkDescriptorSet s0 = c.alloc_set(pool, xp.dsl), s1 = c.alloc_set(pool, xp.dsl), s2 = c.alloc_set(pool, xp.dsl);
    write_xform_set(c, s0, a.b, 0, bytes, b.b, 0, bytes);
    write_xform_set(c, s1, b.b, 0, bytes, a.b, 0, bytes);
    write_xform_set(c, s2, a.b, 0, bytes, b.b, 0, bytes);

    set_stage("compute: record+submit");
    VkCommandBuffer cb = c.alloc_cb(c.Q());
    c.begin(cb);
    VkBufferCopy cp{0, 0, bytes};
    vk.CmdCopyBuffer(cb, stage.b, a.b, 1, &cp);
    c.mem_barrier(cb);
    rec_xform(c, cb, xp, s0, ks[0], n);
    c.mem_barrier(cb);
    rec_xform(c, cb, xp, s1, ks[1], n);
    c.mem_barrier(cb);
    rec_xform(c, cb, xp, s2, ks[2], n);
    c.mem_barrier(cb);
    vk.CmdCopyBuffer(cb, b.b, rb.b, 1, &cp);
    c.mem_barrier(cb);
    c.end(cb);
    c.submit_wait(cb, "compute");
    rb.invalidate();

    set_stage("compute: verify");
    std::vector<uint32_t> cur = in;
    for (uint32_t k : ks)
        for (uint32_t i = 0; i < n; ++i) cur[i] = xform(cur[i], i, k);
    MismatchLog m;
    for (uint32_t i = 0; i < n; ++i) m.check("out[" + std::to_string(i) + "]", cur[i], rb.u32()[i]);
    expect_ok(m, "compute transform chain");
}

// ---- render -----------------------------------------------------------------------------------

void render_and_check(Ctx& c, bool dynamic, bool secondary) {
    if (dynamic && !c.caps.dynrender) throw Skip("dynamic rendering not supported (needs Vulkan 1.3 or VK_KHR_dynamic_rendering)");
    set_stage("render: setup");
    const uint32_t W = 256, H = 256;
    const VkFormat fmt = VK_FORMAT_R8G8B8A8_UNORM;
    Img img = c.image2d(W, H, fmt, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    Buf rb = c.buffer(W * H * 4ull, VK_BUFFER_USAGE_TRANSFER_DST_BIT, Mem::Readback);
    Res<VkRenderPass> rp;
    Res<VkFramebuffer> fb;
    if (!dynamic) {
        rp = make_color_rp(c, fmt, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        fb = make_fb(c, rp, img.v, W, H);
    }
    RectPipe pipe = make_rect_pipe(c, fmt, dynamic ? VK_NULL_HANDLE : rp.get());
    const Rect r1{64, 32, 192, 96}, r2{100, 150, 150, 200};
    const float c1[4] = {1.0f, 0.0f, 0.2f, 1.0f}, c2[4] = {0.0f, 1.0f, 0.0f, 1.0f};
    const uint32_t bg = pack_rgba8(51, 102, 204, 255), f1 = pack_rgba8(255, 0, 51, 255), f2 = pack_rgba8(0, 255, 0, 255);

    set_stage("render: record");
    VkCommandBuffer cb = c.alloc_cb(c.Q());
    c.begin(cb);
    VkCommandBuffer sec[2] = {nullptr, nullptr};
    if (secondary) {
        auto inh = sinit<VkCommandBufferInheritanceInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO);
        auto ir = sinit<VkCommandBufferInheritanceRenderingInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_RENDERING_INFO);
        ir.colorAttachmentCount = 1;
        ir.pColorAttachmentFormats = &fmt;
        ir.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        if (dynamic) inh.pNext = &ir;
        else {
            inh.renderPass = rp;
            inh.subpass = 0;
            inh.framebuffer = fb;
        }
        const Rect rs[2] = {r1, r2};
        const float* cs[2] = {c1, c2};
        for (int i = 0; i < 2; ++i) {
            sec[i] = c.alloc_cb(c.Q(), VK_COMMAND_BUFFER_LEVEL_SECONDARY);
            c.begin(sec[i], VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT | VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, &inh);
            rec_rect(c, sec[i], pipe, W, H, rs[i], cs[i]);
            c.end(sec[i]);
        }
    }
    VkClearValue clear{};
    clear.color = {{0.2f, 0.4f, 0.8f, 1.0f}};
    if (dynamic) {
        c.transition(cb, img.i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        auto ca = sinit<VkRenderingAttachmentInfo>(VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO);
        ca.imageView = img.v;
        ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ca.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        ca.clearValue = clear;
        auto ri = sinit<VkRenderingInfo>(VK_STRUCTURE_TYPE_RENDERING_INFO);
        ri.flags = secondary ? VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT : 0;
        ri.renderArea = {{0, 0}, {W, H}};
        ri.layerCount = 1;
        ri.colorAttachmentCount = 1;
        ri.pColorAttachments = &ca;
        vk.CmdBeginRendering(cb, &ri);
    } else {
        auto bi = sinit<VkRenderPassBeginInfo>(VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO);
        bi.renderPass = rp;
        bi.framebuffer = fb;
        bi.renderArea = {{0, 0}, {W, H}};
        bi.clearValueCount = 1;
        bi.pClearValues = &clear;
        vk.CmdBeginRenderPass(cb, &bi, secondary ? VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS : VK_SUBPASS_CONTENTS_INLINE);
    }
    if (secondary) {
        vk.CmdExecuteCommands(cb, 2, sec);
    } else {
        rec_rect(c, cb, pipe, W, H, r1, c1);
        rec_rect(c, cb, pipe, W, H, r2, c2);
    }
    if (dynamic) {
        vk.CmdEndRendering(cb);
        c.transition(cb, img.i, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    } else {
        vk.CmdEndRenderPass(cb);
    }
    c.end(cb);
    set_stage("render: submit");
    c.submit_wait(cb, "render");
    read_back_image(c, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb);

    set_stage("render: verify");
    std::vector<uint32_t> exp = ref_rect_image(static_cast<int>(W), static_cast<int>(H), r1, bg, f1);
    paint_rect(exp, static_cast<int>(W), static_cast<int>(H), r2, f2);
    MismatchLog m;
    for (uint32_t y = 0; y < H; ++y)
        for (uint32_t x = 0; x < W; ++x) {
            const uint32_t e = exp[y * W + x], g = rb.u32()[y * W + x];
            if (!rgba8_close(e, g, 1)) m.check("pixel(" + std::to_string(x) + "," + std::to_string(y) + ") rgba8", e, g);
        }
    expect_ok(m, "rendered image");
}

void sc_render_dynamic(Ctx& c) { render_and_check(c, true, false); }
void sc_render_renderpass(Ctx& c) { render_and_check(c, false, false); }

// ---- secondary --------------------------------------------------------------------------------

void sc_secondary(Ctx& c) {
    set_stage("secondary: compute secondaries");
    const uint32_t quarter = 8192, parts = 4, n = quarter * parts;
    const VkDeviceSize qbytes = quarter * 4ull;  // 32 KiB: a multiple of every storage-buffer offset alignment
    XformPipe xp = make_xform(c);
    const std::vector<uint32_t> in = make_input(c.opt.seed, 2, n);
    Buf stage = c.buffer(n * 4ull, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, Mem::Upload);
    std::memcpy(stage.p, in.data(), n * 4ull);
    stage.flush();
    const VkBufferUsageFlags du = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    Buf a = c.buffer(n * 4ull, du, Mem::Device), b = c.buffer(n * 4ull, du, Mem::Device);
    Buf rb = c.buffer(n * 4ull, VK_BUFFER_USAGE_TRANSFER_DST_BIT, Mem::Readback);
    auto pool = c.desc_pool(parts, {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2 * parts}});
    VkCommandBuffer cb = c.alloc_cb(c.Q());
    VkCommandBuffer sec[parts];
    for (uint32_t p = 0; p < parts; ++p) {
        VkDescriptorSet s = c.alloc_set(pool, xp.dsl);
        write_xform_set(c, s, a.b, p * qbytes, qbytes, b.b, p * qbytes, qbytes);
        sec[p] = c.alloc_cb(c.Q(), VK_COMMAND_BUFFER_LEVEL_SECONDARY);
        const auto inh = sinit<VkCommandBufferInheritanceInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO);
        c.begin(sec[p], VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, &inh);
        rec_xform(c, sec[p], xp, s, 11 + p, quarter);
        c.end(sec[p]);
    }
    c.begin(cb);
    VkBufferCopy cp{0, 0, n * 4ull};
    vk.CmdCopyBuffer(cb, stage.b, a.b, 1, &cp);
    c.mem_barrier(cb);
    vk.CmdExecuteCommands(cb, parts, sec);
    c.mem_barrier(cb);
    vk.CmdCopyBuffer(cb, b.b, rb.b, 1, &cp);
    c.mem_barrier(cb);
    c.end(cb);
    c.submit_wait(cb, "secondary compute");
    rb.invalidate();
    MismatchLog m;
    for (uint32_t p = 0; p < parts; ++p)
        for (uint32_t i = 0; i < quarter; ++i)
            m.check("part" + std::to_string(p) + "[" + std::to_string(i) + "]", xform(in[p * quarter + i], i, 11 + p),
                    rb.u32()[p * quarter + i]);
    expect_ok(m, "compute via secondary command buffers");

    set_stage("secondary: render secondaries (render pass)");
    render_and_check(c, false, true);
    if (c.caps.dynrender) {
        set_stage("secondary: render secondaries (dynamic rendering)");
        render_and_check(c, true, true);
    }
}

// ---- mt_record --------------------------------------------------------------------------------

void sc_mt_record(Ctx& c) {
    constexpr uint32_t T = 8, rounds = 3;
    const uint32_t n = 4096;
    const VkDeviceSize slice = n * 4ull;  // 16 KiB: a multiple of every storage-buffer offset alignment
    const VkDeviceSize total = slice * T;
    XformPipe xp = make_xform(c);
    const std::vector<uint32_t> in = make_input(c.opt.seed, 3, static_cast<size_t>(n) * T);
    Buf stage = c.buffer(total, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, Mem::Upload);
    std::memcpy(stage.p, in.data(), total);
    stage.flush();
    const VkBufferUsageFlags du = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    Buf a = c.buffer(total, du, Mem::Device), b = c.buffer(total, du, Mem::Device);
    Buf rb = c.buffer(total, VK_BUFFER_USAGE_TRANSFER_DST_BIT, Mem::Readback);
    {
        VkCommandBuffer cb = c.alloc_cb(c.Q());
        c.begin(cb);
        VkBufferCopy cp{0, 0, total};
        vk.CmdCopyBuffer(cb, stage.b, a.b, 1, &cp);
        c.mem_barrier(cb);
        c.end(cb);
        c.submit_wait(cb, "mt_record upload");
    }

    struct PerThread {
        Res<VkCommandPool> pool;
        Res<VkDescriptorPool> dpool;
        VkDescriptorSet set = VK_NULL_HANDLE;
        VkCommandBuffer cb = nullptr;
        std::exception_ptr err;
    };
    std::vector<PerThread> pt(T);
    for (uint32_t t = 0; t < T; ++t) {
        pt[t].pool = c.cmd_pool(c.Q().family);
        pt[t].dpool = c.desc_pool(1, {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2}});
    }
    std::mutex qmu;  // vkQueueSubmit needs external synchronisation per queue
    for (uint32_t round = 0; round < rounds; ++round) {
        set_stage("mt_record: round %u record", round);
        std::vector<std::thread> th;
        for (uint32_t t = 0; t < T; ++t)
            th.emplace_back([&, t] {
                try {
                    PerThread& p = pt[t];
                    if (round == 0) {
                        p.set = c.alloc_set(p.dpool, xp.dsl);
                        p.cb = c.alloc_cb(p.pool);
                    } else {
                        VKCHK(vk.ResetCommandPool(c.dev, p.pool, 0));
                    }
                    write_xform_set(c, p.set, a.b, t * slice, slice, b.b, t * slice, slice);
                    c.begin(p.cb);
                    rec_xform(c, p.cb, xp, p.set, 3 + t + round, n);
                    c.mem_barrier(p.cb);
                    c.end(p.cb);
                    if (round == 2) {  // threads submit for themselves
                        auto f = c.fence();
                        {
                            std::lock_guard<std::mutex> lk(qmu);
                            c.submit_cb(c.Q(), p.cb, f);
                        }
                        c.wait_fence(f, "mt_record thread submit");
                    }
                } catch (...) {
                    pt[t].err = std::current_exception();
                }
            });
        for (auto& x : th) x.join();
        for (auto& p : pt)
            if (p.err) std::rethrow_exception(p.err);
        set_stage("mt_record: round %u submit", round);
        if (round == 0) {
            VkCommandBuffer cbs[T];
            for (uint32_t t = 0; t < T; ++t) cbs[t] = pt[t].cb;
            auto si = sinit<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
            si.commandBufferCount = T;
            si.pCommandBuffers = cbs;
            auto f = c.fence();
            c.submit(c.Q(), si, f);
            c.wait_fence(f, "mt_record batch");
        } else if (round == 1) {
            for (uint32_t t = 0; t < T; ++t) c.submit_wait(pt[t].cb, "mt_record single");
        }
        VkCommandBuffer cb = c.alloc_cb(c.Q());
        c.begin(cb);
        VkBufferCopy cp{0, 0, total};
        vk.CmdCopyBuffer(cb, b.b, rb.b, 1, &cp);
        c.mem_barrier(cb);
        c.end(cb);
        c.submit_wait(cb, "mt_record readback");
        vk.FreeCommandBuffers(c.dev, c.Q().pool, 1, &cb);
        rb.invalidate();
        MismatchLog m;
        for (uint32_t t = 0; t < T; ++t)
            for (uint32_t i = 0; i < n; ++i)
                m.check("round" + std::to_string(round) + " thread" + std::to_string(t) + "[" + std::to_string(i) + "]",
                        xform(in[static_cast<size_t>(t) * n + i], i, 3 + t + round), rb.u32()[static_cast<size_t>(t) * n + i]);
        expect_ok(m, "multi-threaded recording");
    }
}

// ---- api10_instance ---------------------------------------------------------------------------
// docs/REALAPPS.md D1: a second instance with apiVersion 1.0 and no extensions (what Sascha Willems' examples and other older
// programs create), then a device on it. In mirror / afr mode the layer adds VK_KHR_get_physical_device_properties2 for A's
// identity; it used to ask the next layer for vkEnumerateInstanceExtensionProperties before the instance existed, which Mesa's
// device_select layer answers by dereferencing a missing instance record: a crash inside vkCreateInstance.
void sc_api10_instance(Ctx&) {
    set_stage("api10_instance: vkCreateInstance (apiVersion 1.0, no extensions)");
    auto app = sinit<VkApplicationInfo>(VK_STRUCTURE_TYPE_APPLICATION_INFO);
    app.pApplicationName = "wdb_smoke_api10";
    app.apiVersion = VK_API_VERSION_1_0;
    auto ici = sinit<VkInstanceCreateInfo>(VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO);
    ici.pApplicationInfo = &app;
    VkInstance inst = VK_NULL_HANDLE;
    VKCHK(vk.CreateInstance(&ici, nullptr, &inst));
    auto ipa = [&](const char* n) { return vk.gipa(inst, n); };
    auto destroy_inst = reinterpret_cast<PFN_vkDestroyInstance>(ipa("vkDestroyInstance"));
    auto enum_pd = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(ipa("vkEnumeratePhysicalDevices"));
    auto get_props = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(ipa("vkGetPhysicalDeviceProperties"));
    auto get_qf = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(ipa("vkGetPhysicalDeviceQueueFamilyProperties"));
    auto create_dev = reinterpret_cast<PFN_vkCreateDevice>(ipa("vkCreateDevice"));
    auto get_dpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(ipa("vkGetDeviceProcAddr"));
    if (!destroy_inst || !enum_pd || !get_props || !get_qf || !create_dev || !get_dpa) {
        if (destroy_inst) destroy_inst(inst, nullptr);
        throw Fail("api10_instance: an instance entry point is missing");
    }
    set_stage("api10_instance: physical devices and a device");
    uint32_t n = 0;
    VKCHK(enum_pd(inst, &n, nullptr));
    std::vector<VkPhysicalDevice> pds(n);
    if (n) VKCHK(enum_pd(inst, &n, pds.data()));
    if (!n) {
        destroy_inst(inst, nullptr);
        throw Fail("api10_instance: no physical device");
    }
    VkPhysicalDeviceProperties props{};
    get_props(pds[0], &props);
    uint32_t nq = 0;
    get_qf(pds[0], &nq, nullptr);
    const float prio = 1.0f;
    auto qci = sinit<VkDeviceQueueCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO);
    qci.queueFamilyIndex = 0;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    auto dci = sinit<VkDeviceCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO);
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    VkDevice dev = VK_NULL_HANDLE;
    const VkResult r = nq ? create_dev(pds[0], &dci, nullptr, &dev) : VK_ERROR_INITIALIZATION_FAILED;
    if (r == VK_SUCCESS) {
        auto wait_idle = reinterpret_cast<PFN_vkDeviceWaitIdle>(get_dpa(dev, "vkDeviceWaitIdle"));
        auto destroy_dev = reinterpret_cast<PFN_vkDestroyDevice>(get_dpa(dev, "vkDestroyDevice"));
        if (wait_idle) wait_idle(dev);
        if (destroy_dev) destroy_dev(dev, nullptr);
    }
    destroy_inst(inst, nullptr);
    Reporter::get().line("api10_instance: devices=%u device0=\"%s\" create_device=%s", n, props.deviceName, vk_result_name(r));
    if (r != VK_SUCCESS) throw VkError(r, "api10_instance: vkCreateDevice");
}

}  // namespace smoke
