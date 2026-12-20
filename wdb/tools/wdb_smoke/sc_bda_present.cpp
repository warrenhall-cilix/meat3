// Scenarios: bda (headless and windowed), present.
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <thread>

#include "scenarios.h"
#include "window.h"

namespace smoke {

namespace {

// A swapchain on Ctx's surface (or `surf`) plus a one-frame-in-flight render/present loop.
class Swap {
public:
    explicit Swap(Ctx& c, VkSurfaceKHR surf = VK_NULL_HANDLE) : c_(c) {
        if (!c.caps.swapchain) throw Skip("VK_KHR_swapchain not available on this device");
        const bool default_surface = !surf;
        if (!surf) surf = c.make_surface();
        VkSurfaceCapabilitiesKHR caps{};
        VKCHK(vk.GetPhysicalDeviceSurfaceCapabilitiesKHR(c.pd, surf, &caps));
        uint32_t nf = 0;
        VKCHK(vk.GetPhysicalDeviceSurfaceFormatsKHR(c.pd, surf, &nf, nullptr));
        std::vector<VkSurfaceFormatKHR> fmts(nf);
        VKCHK(vk.GetPhysicalDeviceSurfaceFormatsKHR(c.pd, surf, &nf, fmts.data()));
        if (fmts.empty()) throw Skip("surface reports no formats");
        VkSurfaceFormatKHR sf = fmts[0];
        if (c.opt.surface_format == "srgb") {
            bool found = false;
            for (const auto& f : fmts)
                if ((f.format == VK_FORMAT_B8G8R8A8_SRGB || f.format == VK_FORMAT_R8G8B8A8_SRGB) && f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
                    sf = f;
                    found = true;
                    break;
                }
            if (!found) throw Skip("--surface-format srgb: the surface offers no B8G8R8A8_SRGB / R8G8B8A8_SRGB format");
        } else {
            for (const auto& f : fmts)
                if (f.format == VK_FORMAT_B8G8R8A8_UNORM || f.format == VK_FORMAT_R8G8B8A8_UNORM) { sf = f; break; }
        }
        if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) throw Skip("swapchain images cannot be TRANSFER_DST");
        ext_ = caps.currentExtent;
        if (ext_.width == 0xFFFFFFFFu) {
            ext_.width = std::min(std::max(c.opt.width, caps.minImageExtent.width), caps.maxImageExtent.width);
            ext_.height = std::min(std::max(c.opt.height, caps.minImageExtent.height), caps.maxImageExtent.height);
        }
        if (default_surface) c.report_extent("swapchain", ext_);  // the default surface only: other windows are not sized by --width
        uint32_t count = caps.minImageCount + 1;
        if (caps.maxImageCount && count > caps.maxImageCount) count = caps.maxImageCount;
        VkCompositeAlphaFlagBitsKHR alpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
        for (VkCompositeAlphaFlagBitsKHR a : {VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR,
                                              VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR, VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR})
            if (caps.supportedCompositeAlpha & a) { alpha = a; break; }
        ci_ = sinit<VkSwapchainCreateInfoKHR>(VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR);
        ci_.surface = surf;
        ci_.minImageCount = count;
        ci_.imageFormat = sf.format;
        ci_.imageColorSpace = sf.colorSpace;
        ci_.imageExtent = ext_;
        ci_.imageArrayLayers = 1;
        ci_.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        ci_.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ci_.preTransform = caps.currentTransform;
        ci_.compositeAlpha = alpha;
        ci_.presentMode = VK_PRESENT_MODE_FIFO_KHR;  // always available
        ci_.clipped = VK_TRUE;
        create(VK_NULL_HANDLE);
        acquire_ = c.semaphore(false);
        fence_ = c.fence(false);
        Reporter::get().line("swapchain: %ux%u format=%d images=%zu surface=%s", ext_.width, ext_.height, static_cast<int>(sf.format),
                             images_.size(), c.surface_kind.c_str());
    }

    // The last present still waits on a done_ semaphore (no fence covers a present), so the queue must drain before
    // the semaphores are destroyed (VUID-vkDestroySemaphore-semaphore-05149). Not bounded by op_timeout: the global
    // watchdog covers a hung present. Skipped after a poisoned wait, when nothing is destroyed anyway.
    ~Swap() {
        if (c_.poisoned) return;
        vk.QueueWaitIdle(c_.Q().q);
        if (sc_) vk.DestroySwapchainKHR(c_.dev, sc_, nullptr);
    }
    Swap(const Swap&) = delete;
    Swap& operator=(const Swap&) = delete;

    // A new swapchain with oldSwapchain = the current one, which is destroyed right after (no wait for the queue: a
    // layer's own work on the old images may still be in flight). Its present semaphores are kept until the end.
    void recreate() {
        const VkSwapchainKHR old = sc_;
        create(old);
        vk.DestroySwapchainKHR(c_.dev, old, nullptr);
        Reporter::get().line("swapchain: recreated with oldSwapchain, images=%zu", images_.size());
    }

    uint32_t acquire() {
        uint32_t idx = 0;
        VkResult r = vk.AcquireNextImageKHR(c_.dev, sc_, c_.op_timeout_ns, acquire_, VK_NULL_HANDLE, &idx);
        if (r == VK_TIMEOUT || r == VK_NOT_READY) {
            c_.poisoned = true;
            throw TimeoutError("vkAcquireNextImageKHR timed out");
        }
        if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) throw VkError(r, "vkAcquireNextImageKHR");
        return idx;
    }

    // Clears image `idx` to `colour` and leaves it in PRESENT_SRC.
    void record_clear(VkCommandBuffer cb, uint32_t idx, const float colour[4]) {
        c_.transition(cb, images_[idx], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkClearColorValue cv;
        std::memcpy(cv.float32, colour, sizeof cv.float32);
        const VkImageSubresourceRange rg{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vk.CmdClearColorImage(cb, images_[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cv, 1, &rg);
        c_.transition(cb, images_[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    }

    // Acquire, run pre(cb) then clear the image to `colour` and present; waits for the frame's fence.
    // `waits`: the present waits for that many semaphores, all signalled by the frame's submit (0: none; the frame's
    // fence is waited for on the host before the present instead, which is what makes such a present valid).
    void frame(const float colour[4], const std::function<void(VkCommandBuffer)>& pre, uint32_t waits = 1) {
        const uint32_t idx = acquire();
        VkCommandBuffer cb = c_.alloc_cb(c_.Q());
        c_.begin(cb);
        if (pre) pre(cb);
        record_clear(cb, idx, colour);
        c_.end(cb);
        const std::vector<VkSemaphore>& ds = done(idx, waits);
        submit_one(cb, ds);
        if (waits == 0) finish(cb);
        auto pi = sinit<VkPresentInfoKHR>(VK_STRUCTURE_TYPE_PRESENT_INFO_KHR);
        pi.waitSemaphoreCount = waits;
        pi.pWaitSemaphores = waits ? ds.data() : nullptr;
        VkSwapchainKHR sc = sc_;
        uint32_t ii = idx;
        pi.swapchainCount = 1;
        pi.pSwapchains = &sc;
        pi.pImageIndices = &ii;
        const VkResult r = vk.QueuePresentKHR(c_.Q().q, &pi);
        if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) throw VkError(r, "vkQueuePresentKHR");
        if (waits != 0) finish(cb);
    }

    // The frame's submit: waits for the acquire semaphore(s) `acq` (default: this swapchain's), signals `signal`.
    void submit_one(VkCommandBuffer cb, const std::vector<VkSemaphore>& signal, const std::vector<VkSemaphore>& acq = {}) {
        std::vector<VkSemaphore> as = acq;
        if (as.empty()) as.push_back(acquire_);
        const std::vector<VkPipelineStageFlags> stages(as.size(), VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
        auto si = sinit<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
        si.waitSemaphoreCount = static_cast<uint32_t>(as.size());
        si.pWaitSemaphores = as.data();
        si.pWaitDstStageMask = stages.data();
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cb;
        si.signalSemaphoreCount = static_cast<uint32_t>(signal.size());
        si.pSignalSemaphores = signal.data();
        c_.submit(c_.Q(), si, fence_);
    }

    void finish(VkCommandBuffer cb) {
        c_.wait_fence(fence_, "present frame");
        VKCHK(vk.ResetFences(c_.dev, 1, fence_.ptr()));
        vk.FreeCommandBuffers(c_.dev, c_.Q().pool, 1, &cb);
    }

    // The present semaphores of image `idx` (`n` of them; reused only when the image comes round again).
    const std::vector<VkSemaphore>& done(uint32_t idx, uint32_t n) {
        static const std::vector<VkSemaphore> none;
        if (n == 0) return none;
        std::vector<VkSemaphore>& v = done_raw_[idx];
        while (v.size() < n) {
            owned_.push_back(c_.semaphore(false));
            v.push_back(owned_.back());
        }
        if (v.size() > n) return trim_ = std::vector<VkSemaphore>(v.begin(), v.begin() + n);
        return v;
    }

    VkSwapchainKHR handle() const { return sc_; }
    VkSemaphore acquire_sem() const { return acquire_; }

private:
    void create(VkSwapchainKHR old) {
        VkSwapchainCreateInfoKHR ci = ci_;
        ci.oldSwapchain = old;
        VkSwapchainKHR sc = VK_NULL_HANDLE;
        VKCHK(vk.CreateSwapchainKHR(c_.dev, &ci, nullptr, &sc));
        sc_ = sc;
        uint32_t ni = 0;
        VKCHK(vk.GetSwapchainImagesKHR(c_.dev, sc, &ni, nullptr));
        images_.assign(ni, VK_NULL_HANDLE);
        VKCHK(vk.GetSwapchainImagesKHR(c_.dev, sc, &ni, images_.data()));
        // Fresh present semaphores: the old swapchain's presents may still wait for the previous ones.
        done_raw_.assign(ni, {});
    }

    Ctx& c_;
    VkSwapchainCreateInfoKHR ci_{};
    VkSwapchainKHR sc_ = VK_NULL_HANDLE;
    std::vector<VkImage> images_;
    std::vector<std::vector<VkSemaphore>> done_raw_;  // per image, views of owned_
    std::vector<Res<VkSemaphore>> owned_;
    std::vector<VkSemaphore> trim_;
    Res<VkSemaphore> acquire_;
    Res<VkFence> fence_;
    VkExtent2D ext_{};
};

}  // namespace

// ---- present ----------------------------------------------------------------------------------

void sc_present(Ctx& c) {
    if (!c.opt.windowed) throw Skip("windowed only (run with --windowed)");
    set_stage("present: swapchain");
    Swap sw(c);
    for (uint32_t f = 0; f < c.opt.frames; ++f) {
        if ((f & 15) == 0) set_stage("present: frame %u / %u", f, c.opt.frames);
        const float t = static_cast<float>(f % 60) / 60.0f;
        const float col[4] = {t, 1.0f - t, 0.5f, 1.0f};
        sw.frame(col, nullptr);
    }
    Reporter::get().line("present: %u frames presented", c.opt.frames);
}

// ---- present_static ------------------------------------------------------------------------------
// One known colour, frame after frame, so a screenshot can tell what an overlay drew from what the application did
// (scripts/test-hud-lavapipe.sh step 6). The swapchain is TRANSFER_DST only (the WDB HUD must add COLOR_ATTACHMENT).
// Paced at ~60 Hz so --frames sets the duration; "present_static: steady" is printed once 30 frames are out.

void sc_present_static(Ctx& c) {
    if (!c.opt.windowed) throw Skip("windowed only (run with --windowed)");
    set_stage("present_static: swapchain");
    const std::string& pc = c.opt.present_case;
    Swap sw(c);
    const float col[4] = {0.25f, 0.5f, 0.75f, 1.0f};
    // two_swapchains: a second, smaller window at (0, 200), cleared to the same colour and presented in the same
    // vkQueuePresentKHR after the first (a HUD draws on the first only).
    std::unique_ptr<Swap> sw2;
    if (pc == "two_swapchains") sw2 = std::make_unique<Swap>(c, c.make_extra_surface(0, 200, 320, 160));
    Reporter::get().line("present_static: clear=0.25,0.5,0.75 format=%s case=%s", c.opt.surface_format.c_str(), pc.c_str());
    const uint32_t waits = pc == "no_wait" ? 0u : pc == "waits33" ? 33u : 1u;
    for (uint32_t f = 0; f < c.opt.frames; ++f) {
        if ((f & 15) == 0) set_stage("present_static: frame %u / %u", f, c.opt.frames);
        if (pc == "recreate" && (f == 40 || f == 80)) sw.recreate();
        if (sw2) {
            const uint32_t i1 = sw.acquire();
            Res<VkSemaphore> acq2 = c.semaphore(false);
            uint32_t i2 = 0;
            {
                VkResult r = vk.AcquireNextImageKHR(c.dev, sw2->handle(), c.op_timeout_ns, acq2, VK_NULL_HANDLE, &i2);
                if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) throw VkError(r, "vkAcquireNextImageKHR (second swapchain)");
            }
            VkCommandBuffer cb = c.alloc_cb(c.Q());
            c.begin(cb);
            sw.record_clear(cb, i1, col);
            sw2->record_clear(cb, i2, col);
            c.end(cb);
            const std::vector<VkSemaphore>& ds = sw.done(i1, 1);
            sw.submit_one(cb, ds, {sw.acquire_sem(), acq2});
            auto pi = sinit<VkPresentInfoKHR>(VK_STRUCTURE_TYPE_PRESENT_INFO_KHR);
            pi.waitSemaphoreCount = 1;
            pi.pWaitSemaphores = ds.data();
            const VkSwapchainKHR scs[2] = {sw.handle(), sw2->handle()};
            const uint32_t idx[2] = {i1, i2};
            pi.swapchainCount = 2;
            pi.pSwapchains = scs;
            pi.pImageIndices = idx;
            const VkResult r = vk.QueuePresentKHR(c.Q().q, &pi);
            if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) throw VkError(r, "vkQueuePresentKHR (two swapchains)");
            sw.finish(cb);
            vk.QueueWaitIdle(c.Q().q);  // the present's wait on acq2's partner is done before acq2 goes
        } else {
            sw.frame(col, nullptr, waits);
        }
        if (f == 30) Reporter::get().line("present_static: steady");
        std::this_thread::sleep_for(std::chrono::milliseconds(16));
    }
    Reporter::get().line("present_static: %u frames presented", c.opt.frames);
}

// ---- bda --------------------------------------------------------------------------------------

// WDB_SMOKE_BDA_PUSH_ONLY=1: only the push-constant dispatch (mode 0) runs and is checked; dst1 stays zero. For a driver whose
// shaders can only be handed addresses through push constants: the twin ICD's address mode (tests/twin_icd) translates its
// own device addresses there and nowhere else, so the in-memory pointer table (mode 1) would be dereferenced untranslated.
bool bda_push_only() {
    const char* v = std::getenv("WDB_SMOKE_BDA_PUSH_ONLY");
    return v && *v && *v != '0';
}

void run_bda(Ctx& c, bool with_window) {
    if (!c.caps.bda) throw Skip("bufferDeviceAddress not supported by the device");
    if (!c.caps.int64) throw Skip("shaderInt64 not supported (needed for 64-bit addresses in the shader)");
    set_stage("bda: setup");
    const bool push_only = bda_push_only();
    if (push_only) Reporter::get().line("bda: push-constant addresses only (WDB_SMOKE_BDA_PUSH_ONLY)");
    const uint32_t n = 4096;
    const VkDeviceSize bytes = n * 4ull;
    const std::vector<uint32_t> in = make_input(c.opt.seed, 5, n);
    Buf stage = c.buffer(bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, Mem::Upload);
    std::memcpy(stage.p, in.data(), bytes);
    stage.flush();
    const VkBufferUsageFlags du = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    Buf src = c.buffer(bytes, du, Mem::Device, true);
    Buf dst0 = c.buffer(bytes, du, Mem::Device, true);
    Buf dst1 = c.buffer(bytes, du, Mem::Device, true);
    Buf table = c.buffer(64, du, Mem::Upload, true);  // pointer table written by the host: {src, dst1}
    Buf rb = c.buffer(bytes * 2, VK_BUFFER_USAGE_TRANSFER_DST_BIT, Mem::Readback);
    MismatchLog m;
    m.check("src address non-zero", 1, src.addr != 0);
    m.check("src/dst0/dst1 addresses distinct", 1, src.addr != dst0.addr && src.addr != dst1.addr && dst0.addr != dst1.addr);
    m.check("src address 4-aligned", 0, src.addr & 3);
    {
        auto di = sinit<VkBufferDeviceAddressInfo>(VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO);
        di.buffer = src.b;
        m.check("vkGetBufferDeviceAddress is stable", src.addr, vk.GetBufferDeviceAddress(c.dev, &di));
    }
    const uint64_t ptrs[2] = {src.addr, dst1.addr};
    std::memcpy(table.p, ptrs, sizeof ptrs);
    table.flush();

    auto pl = c.pipe_layout({}, {{VK_SHADER_STAGE_COMPUTE_BIT, 0, 32}});
    const Spv bs = spv_bda();
    auto sm = c.shader(bs.data, bs.bytes);
    auto pipe = c.compute_pipe(sm, pl);
    struct PC {
        uint64_t src, dst, table;
        uint32_t n, mode;
    };
    static_assert(sizeof(PC) == 32, "push constant layout");
    // dst0 is written through addresses in the push constants (mode 0), dst1 through the in-memory table (mode 1).
    auto record = [&](VkCommandBuffer cb) {
        VkBufferCopy cp{0, 0, bytes};
        vk.CmdCopyBuffer(cb, stage.b, src.b, 1, &cp);
        c.mem_barrier(cb);
        vk.CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
        const PC p0{src.addr, dst0.addr, table.addr, n, 0};
        vk.CmdPushConstants(cb, pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof p0, &p0);
        vk.CmdDispatch(cb, (n + 63) / 64, 1, 1);
        if (!push_only) {
            const PC p1{0, 0, table.addr, n, 1};
            vk.CmdPushConstants(cb, pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof p1, &p1);
            vk.CmdDispatch(cb, (n + 63) / 64, 1, 1);
        }
        c.mem_barrier(cb);
        VkBufferCopy c0{0, 0, bytes}, c1{0, bytes, bytes};
        vk.CmdCopyBuffer(cb, dst0.b, rb.b, 1, &c0);
        vk.CmdCopyBuffer(cb, dst1.b, rb.b, 1, &c1);
        c.mem_barrier(cb);
    };
    std::vector<uint32_t> exp(n);
    for (uint32_t i = 0; i < n; ++i) exp[i] = xform(in[i], i, 3);
    auto verify = [&](const char* label) {
        rb.invalidate();
        compare_words(m, std::string(label) + " push-constant addresses", exp.data(), rb.u32(), n);
        if (!push_only) compare_words(m, std::string(label) + " table addresses", exp.data(), rb.u32() + n, n);
    };

    set_stage("bda: headless dispatch");
    {
        VkCommandBuffer cb = c.alloc_cb(c.Q());
        c.begin(cb);
        record(cb);
        c.end(cb);
        c.submit_wait(cb, "bda");
        verify("headless");
    }
    expect_ok(m, "buffer device address");

    if (with_window) {
        set_stage("bda: windowed");
        if (!c.opt.windowed) return;
        Swap sw(c);
        for (uint32_t f = 0; f < c.opt.frames; ++f) {
            if ((f & 15) == 0) set_stage("bda: windowed frame %u / %u", f, c.opt.frames);
            std::memset(rb.p, 0, bytes * 2);
            rb.flush();
            const float t = static_cast<float>(f % 60) / 60.0f;
            const float col[4] = {1.0f - t, t, 0.25f, 1.0f};
            sw.frame(col, record);
            verify(("windowed frame " + std::to_string(f)).c_str());
            if (!m.ok()) break;
        }
        expect_ok(m, "buffer device address while presenting");
        Reporter::get().line("bda: %u windowed frames verified", c.opt.frames);
    }
}

void sc_bda(Ctx& c) { run_bda(c, c.opt.windowed); }

// Scenario thread_exit's present path (sc_thread_exit.cpp): one swapchain on Ctx's surface, made on the main thread and
// never destroyed (the process ends with exit()); frames presented from a thread that the scenario ends with the signal.
void* thread_exit_swap_new(Ctx& c) { return new Swap(c); }
void thread_exit_swap_frame(void* s, uint32_t f) {
    const float t = static_cast<float>(f % 60) / 60.0f;
    const float col[4] = {t, 1.0f - t, 0.5f, 1.0f};
    static_cast<Swap*>(s)->frame(col, nullptr);
}

}  // namespace smoke
