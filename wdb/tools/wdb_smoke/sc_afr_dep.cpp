// NOT the package scenarios. docs/stage2b/ P6 (afr_accum, afr_accum_rp), P3 (afr_mixed) and P4 (afr_readback) specify scenarios under
// those names with other contents and other expected results (P3's afr_mixed must FAIL under Stage 2a: it is the reproducer of the
// mixed command buffer problem). The scenarios here carry the prefix afr_dep_ so that both sets can coexist, and are an additional
// baseline: in particular afr_dep_mixed re-uploads its texture in every frame, has no inter-frame dependency and PASSES under
// exec=owner, so it says nothing about P3's problem. Tolerance: the accumulation scenarios' own self-check allows one count per
// channel (8-bit UNORM blending may round differently on other hardware); AFR_EXPECT is the exact value lavapipe produces, and
// scripts/afr-dep-baseline.sh compares the layer's pixels with the same one-count tolerance for them.
//
// Scenarios for the AFR dependency work (windowed only, explicit only): programs that are correct plain Vulkan and pass with no
// layer and under mirror mode, and that need more of alternate-frame rendering than afr_clear / afr_draw do. Every frame k is one
// present; a machine-readable line per frame as in sc_afr.cpp:
//   AFR_FORMAT scenario=<n> format=<name> order=<bgra|rgba> srgb=0 extent=<w>x<h> inflight=<n>
//   AFR_EXPECT scenario=<n> frame=<k> px0=<8 hex> pxc=<8 hex> [samples=<n>]
// px0 / pxc are the first texel and the texel at (w/2, h/2) of the image the application presents, four bytes in memory order.
// Scenario lines "<n>: self-check=on" and, at the end, "AFR_SELFCHECK scenario=<n> frames=<n> bad=<n> first_bad=<k>" report what
// the application itself read back. Every host-read buffer is made visible to the host by a TRANSFER -> HOST barrier in the frame's
// command buffer. The self-check runs in every mode, the layer's AFR mode included: a bad frame there is the
// finding (the frame's work did not give the application the result its own dependencies promise), and the run does not stop at
// the first one.
//
//   afr_dep_accum      an image accumulated across frames (loadOp LOAD, additive blend), copied to the swapchain image each frame
//   afr_dep_accum_rp   the same with a legacy render pass + framebuffer (implicit layout transitions)
//   afr_dep_pingpong   two history images, frame k samples history[(k%2)^1] and renders into history[k%2], then blits it (TAA pattern)
//   afr_dep_bindless   afr_dep_pingpong with the history sampled through an update-after-bind descriptor array indexed in the shader
//                      (vkd3d-proton's form; the recon cannot see the read), plus a G-buffer cleared every frame and a static image;
//                      WDB_SMOKE_INPLACE=1: one history rewritten in place (sampled, then fully overwritten in the same frame)
//   afr_dep_sampled    DXVK-style (ruling 44): a ping-pong history sampled through an ordinary one-descriptor set, every image in
//                      GENERAL, global barriers only, no blit of the history: nothing but the invisible sampled read connects the
//                      frames; presented through three rotating "back buffers" (vkd3d-proton's DXGI back buffers) drawn from the
//                      history and copied to the swapchain image (ruling 43: presented images, not selected)
//   afr_dep_static     an image rendered once, in frame 0, and copied to the swapchain image in every frame (P6 when=written: one
//                      transfer, then nothing)
//   afr_dep_rtkeep     a render target kept in COLOR_ATTACHMENT_OPTIMAL between frames and cleared at its first use in each frame
//                      (vkd3d-proton's shape, ruling 56); WDB_SMOKE_RT_ACCESS=memory uses generic access masks; WDB_SMOKE_PRESERVE_AT=k
//                      loads it once at frame k (the negative control)
//   afr_dep_mixed      one command buffer per frame uploads a texture from CPU-written staging memory and draws with it
//   afr_dep_occlusion  an occlusion query around a draw, read with vkGetQueryPoolResults the frame after
//   afr_dep_occlusion_copy  the same, resolved with vkCmdCopyQueryPoolResults into a host-readable buffer
//   afr_dep_readback   each frame renders to an image, copies all of it to a host buffer in the same command buffer; the host checks
//                  every byte after that frame's fence
//   afr_dep_timestamps timestamps at the start and the end of each frame's command buffer, checked for the specification's ordering only
//
// WDB_SMOKE_SELFCHECK=0 drops the self-check's host readback (see selfcheck_enabled), so under exec=owner the frame is routed as render
// work and only the layer's AFR_FRAME line against AFR_EXPECT shows what the handed-over image holds.
// UNORM swapchains only (B8G8R8A8 / R8G8B8A8): the accumulation arithmetic is on stored bytes. --surface-format srgb skips them.
// No buffer device addresses anywhere (afr_dep_bindless needs WDB_SMOKE_BINDLESS=1, which also keeps them off the device).
//
// Why afr_dep_accum diverges under alternate-frame rendering without dependency synchronisation: frame k reads what frame k-1 left in
// the accumulation image. With exec=owner the frames alternate between devices (pattern ab: odd frames on B), each device records
// only its own frames, and its copy of the image never receives the other device's writes. B's copy then advances one step per
// B-owned frame: at frame k = 2j + 1 it holds (j + 1) steps instead of the expected (k % 32) + 1, and it never sees the clear at
// the even frames k % 32 == 0 (A's), so its alpha stays 0. Measured on lavapipe (scripts/afr-dep-baseline.sh): frame 1 shows one
// step (05 02 03) where two are expected (0a 04 06), frame 3 two where four. afr_dep_pingpong diverges through its history images: B's
// history[0] is only ever written by A, so every B-owned frame samples black and shows one step. afr_dep_accum_rp is afr_dep_accum with the
// layout transitions left to the render pass.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>

#include "afr_dep_logic.h"
#include "scenarios.h"
#include "shaders/smoke_bufstate.comp.spv.h"
#include "shaders/smoke_bufstate.frag.spv.h"
#include "shaders/smoke_tex.frag.spv.h"
#include "shaders/smoke_texarr.frag.spv.h"

namespace smoke {

namespace {

// WDB_SMOKE_SELFCHECK=0 turns the application-side readback off in the scenarios that have a separate one (afr_dep_accum, afr_dep_accum_rp,
// afr_dep_pingpong, afr_dep_mixed). The readback is a copy into host-visible memory, which the layer routes as "both devices" (docs/AFR.md
// A6): with it, exec=owner runs every frame's command buffers on both devices and nothing is left to check. Without it the
// frame is render work for its owner only, and the layer's own AFR_FRAME px0 / pxc against AFR_EXPECT is the check.
bool selfcheck_enabled() {
    const char* v = std::getenv("WDB_SMOKE_SELFCHECK");
    return !(v && std::strcmp(v, "0") == 0);
}

// Entry points the shared function table does not carry; resolved per device.
struct Extra {
    PFN_vkCmdCopyImage copy_image = nullptr;
    PFN_vkCmdBlitImage blit_image = nullptr;
};

Extra load_extra(Ctx& c) {
    Extra e;
    e.copy_image = reinterpret_cast<PFN_vkCmdCopyImage>(vk.GetDeviceProcAddr(c.dev, "vkCmdCopyImage"));
    e.blit_image = reinterpret_cast<PFN_vkCmdBlitImage>(vk.GetDeviceProcAddr(c.dev, "vkCmdBlitImage"));
    if (!e.copy_image || !e.blit_image) throw Fail("vkGetDeviceProcAddr returned no vkCmdCopyImage / vkCmdBlitImage");
    return e;
}

const char* fmt_name(VkFormat f) { return f == VK_FORMAT_B8G8R8A8_UNORM ? "B8G8R8A8_UNORM" : f == VK_FORMAT_R8G8B8A8_UNORM ? "R8G8B8A8_UNORM" : "other"; }

// A swapchain of a UNORM format (as AfrSwap in sc_afr.cpp, which is private to that file) with image views when it can be a colour
// attachment.
class DepSwap {
public:
    DepSwap(Ctx& c, VkImageUsageFlags want_usage, VkImageUsageFlags optional_usage) : c_(c) {
        if (!c.opt.windowed) throw Skip("windowed only (run with --windowed)");
        if (c.opt.surface_format == "srgb") throw Skip("UNORM swapchains only: the accumulation arithmetic is on stored bytes");
        if (!c.caps.swapchain) throw Skip("VK_KHR_swapchain not available on this device");
        VkSurfaceKHR surf = c.make_surface();
        VkSurfaceCapabilitiesKHR caps{};
        VKCHK(vk.GetPhysicalDeviceSurfaceCapabilitiesKHR(c.pd, surf, &caps));
        uint32_t nf = 0;
        VKCHK(vk.GetPhysicalDeviceSurfaceFormatsKHR(c.pd, surf, &nf, nullptr));
        std::vector<VkSurfaceFormatKHR> fmts(nf);
        VKCHK(vk.GetPhysicalDeviceSurfaceFormatsKHR(c.pd, surf, &nf, fmts.data()));
        VkSurfaceFormatKHR sf{};
        bool found = false;
        for (const auto& f : fmts)
            if ((f.format == VK_FORMAT_B8G8R8A8_UNORM || f.format == VK_FORMAT_R8G8B8A8_UNORM) && f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
                sf = f;
                found = true;
                break;
            }
        if (!found) throw Skip("the surface offers no B8G8R8A8_UNORM / R8G8B8A8_UNORM format with SRGB_NONLINEAR");
        fmt_ = sf.format;
        bgra_ = fmt_ == VK_FORMAT_B8G8R8A8_UNORM;
        if ((caps.supportedUsageFlags & want_usage) != want_usage) throw Skip("the swapchain cannot be created with the usage this scenario needs");
        usage_ = want_usage | (optional_usage & caps.supportedUsageFlags);
        ext_ = caps.currentExtent;
        if (ext_.width == 0xFFFFFFFFu) {
            ext_.width = std::min(std::max(640u, caps.minImageExtent.width), caps.maxImageExtent.width);
            ext_.height = std::min(std::max(360u, caps.minImageExtent.height), caps.maxImageExtent.height);
        }
        uint32_t count = caps.minImageCount + 1;
        if (caps.maxImageCount && count > caps.maxImageCount) count = caps.maxImageCount;
        VkCompositeAlphaFlagBitsKHR alpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
        for (VkCompositeAlphaFlagBitsKHR a : {VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR,
                                              VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR, VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR})
            if (caps.supportedCompositeAlpha & a) { alpha = a; break; }
        auto ci = sinit<VkSwapchainCreateInfoKHR>(VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR);
        ci.surface = surf;
        ci.minImageCount = count;
        ci.imageFormat = sf.format;
        ci.imageColorSpace = sf.colorSpace;
        ci.imageExtent = ext_;
        ci.imageArrayLayers = 1;
        ci.imageUsage = usage_;
        ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ci.preTransform = caps.currentTransform;
        ci.compositeAlpha = alpha;
        ci.presentMode = VK_PRESENT_MODE_FIFO_KHR;
        ci.clipped = VK_TRUE;
        VKCHK(vk.CreateSwapchainKHR(c.dev, &ci, nullptr, &sc_));
        uint32_t ni = 0;
        VKCHK(vk.GetSwapchainImagesKHR(c.dev, sc_, &ni, nullptr));
        images_.assign(ni, VK_NULL_HANDLE);
        VKCHK(vk.GetSwapchainImagesKHR(c.dev, sc_, &ni, images_.data()));
        for (uint32_t i = 0; i < ni; ++i) done_.push_back(c.semaphore(false));
        if (usage_ & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) {
            for (VkImage img : images_) {
                auto vi = sinit<VkImageViewCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO);
                vi.image = img;
                vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
                vi.format = fmt_;
                vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                VkImageView v = VK_NULL_HANDLE;
                VKCHK(vk.CreateImageView(c.dev, &vi, nullptr, &v));
                Ctx* cp = &c;
                views_.push_back(c.own(v, [cp](VkImageView h) { vk.DestroyImageView(cp->dev, h, nullptr); }));
            }
        }
    }
    // The last present still waits on a done_ semaphore, so the queue drains before anything is destroyed.
    ~DepSwap() {
        if (c_.poisoned || c_.exit_no_idle) return;  // WDB_SMOKE_EXIT_NO_IDLE: left to vkDestroyDevice, as everything else
        views_.clear();
        if (sc_) vk.DestroySwapchainKHR(c_.dev, sc_, nullptr);
    }
    DepSwap(const DepSwap&) = delete;
    DepSwap& operator=(const DepSwap&) = delete;

    uint32_t acquire(VkSemaphore sem) {
        uint32_t idx = 0;
        const VkResult r = vk.AcquireNextImageKHR(c_.dev, sc_, c_.op_timeout_ns, sem, VK_NULL_HANDLE, &idx);
        if (r == VK_TIMEOUT || r == VK_NOT_READY) {
            c_.poisoned = true;
            throw TimeoutError("vkAcquireNextImageKHR timed out");
        }
        if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) throw VkError(r, "vkAcquireNextImageKHR");
        return idx;
    }
    void present(uint32_t idx) {
        VkSemaphore ws = done_[idx];
        VkSwapchainKHR sc = sc_;
        auto pi = sinit<VkPresentInfoKHR>(VK_STRUCTURE_TYPE_PRESENT_INFO_KHR);
        pi.waitSemaphoreCount = 1;
        pi.pWaitSemaphores = &ws;
        pi.swapchainCount = 1;
        pi.pSwapchains = &sc;
        pi.pImageIndices = &idx;
        const VkResult r = vk.QueuePresentKHR(c_.Q().q, &pi);
        if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) throw VkError(r, "vkQueuePresentKHR");
        // WDB_SMOKE_IDLE_EVERY=<n> (ruling 57's bench): vkQueueWaitIdle, then vkDeviceWaitIdle the next time, right after every
        // n-th present (the layer's overlapped copy is in flight there).
        static const uint32_t idle_every = [] {
            const char* v = std::getenv("WDB_SMOKE_IDLE_EVERY");
            return v ? static_cast<uint32_t>(std::strtoul(v, nullptr, 10)) : 0u;
        }();
        if (idle_every && ++presents_ % idle_every == 0) VKCHK((presents_ / idle_every) & 1 ? vk.QueueWaitIdle(c_.Q().q) : vk.DeviceWaitIdle(c_.dev));
    }
    VkImage image(uint32_t i) const { return images_[i]; }
    VkImageView view(uint32_t i) const { return views_.at(i); }
    VkSemaphore done(uint32_t i) const { return done_[i]; }
    VkFormat format() const { return fmt_; }
    VkExtent2D extent() const { return ext_; }
    VkImageUsageFlags usage() const { return usage_; }
    bool bgra() const { return bgra_; }

private:
    Ctx& c_;
    VkSwapchainKHR sc_ = VK_NULL_HANDLE;
    VkFormat fmt_ = VK_FORMAT_UNDEFINED;
    bool bgra_ = false;
    VkImageUsageFlags usage_ = 0;
    VkExtent2D ext_{};
    std::vector<VkImage> images_;
    std::vector<Res<VkSemaphore>> done_;
    uint32_t presents_ = 0;
    std::vector<Res<VkImageView>> views_;
};

// One frame in flight.
struct Slot {
    Res<VkSemaphore> acquire;
    Res<VkFence> fence;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    bool pending = false;
    uint32_t frame = 0;
};

// The frame loop shared by every scenario here: acquire, record (the scenario's lambda), submit, present; the host waits for
// the fence of frame k - depth before it reuses that frame's slot and then calls `done` (readback checks, query reads).
class Loop {
public:
    using Record = std::function<void(uint32_t k, uint32_t slot, uint32_t image, VkCommandBuffer cb)>;
    using Done = std::function<void(uint32_t frame, uint32_t slot)>;
    Loop(Ctx& c, DepSwap& sw, uint32_t depth) : c_(c), sw_(sw), slots_(depth) {
        for (Slot& s : slots_) {
            s.acquire = c.semaphore(false);
            s.fence = c.fence(false);
        }
    }
    uint32_t depth() const { return static_cast<uint32_t>(slots_.size()); }
    void run(const char* name, const Record& rec, const Done& done) {
        const uint32_t depth = this->depth();
        for (uint32_t k = 0; k < c_.opt.frames; ++k) {
            if ((k & 15) == 0) set_stage("%s: frame %u / %u", name, k, c_.opt.frames);
            const uint32_t si = k % depth;
            retire(si, done);
            Slot& s = slots_[si];
            const uint32_t idx = sw_.acquire(s.acquire);
            VkCommandBuffer cb = c_.alloc_cb(c_.Q());
            c_.begin(cb);
            rec(k, si, idx, cb);
            c_.end(cb);
            VkSemaphore as = s.acquire, ds = sw_.done(idx);
            const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
            auto si_ = sinit<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
            si_.waitSemaphoreCount = 1;
            si_.pWaitSemaphores = &as;
            si_.pWaitDstStageMask = &stage;
            si_.commandBufferCount = 1;
            si_.pCommandBuffers = &cb;
            si_.signalSemaphoreCount = 1;
            si_.pSignalSemaphores = &ds;
            c_.submit(c_.Q(), si_, s.fence);
            s.cb = cb;
            s.pending = true;
            s.frame = k;
            sw_.present(idx);
        }
        // Drain in frame order.
        const uint32_t n = c_.opt.frames;
        for (uint32_t i = 0; i < depth; ++i) retire((n + i) % depth, done);
    }

private:
    void retire(uint32_t si, const Done& done) {
        Slot& s = slots_[si];
        if (!s.pending) return;
        c_.wait_fence(s.fence, "afr frame");
        VKCHK(vk.ResetFences(c_.dev, 1, s.fence.ptr()));
        vk.FreeCommandBuffers(c_.dev, c_.Q().pool, 1, &s.cb);
        s.cb = VK_NULL_HANDLE;
        s.pending = false;
        done(s.frame, si);
    }
    Ctx& c_;
    DepSwap& sw_;
    std::vector<Slot> slots_;
};

void print_header(const char* name, const DepSwap& sw, uint32_t depth, const char* self_check) {
    Reporter::get().line("AFR_FORMAT scenario=%s format=%s order=%s srgb=0 extent=%ux%u inflight=%u", name, fmt_name(sw.format()),
                         sw.bgra() ? "bgra" : "rgba", sw.extent().width, sw.extent().height, depth);
    Reporter::get().line("%s: self-check=%s", name, self_check);
}

void print_expect(const char* name, uint32_t k, const AfrRgb& px0, const AfrRgb& pxc, bool bgra, uint64_t samples = ~0ull) {
    if (samples == ~0ull)
        Reporter::get().line("AFR_EXPECT scenario=%s frame=%u px0=%s pxc=%s", name, k, afr_texel_hex(px0, bgra).c_str(), afr_texel_hex(pxc, bgra).c_str());
    else
        Reporter::get().line("AFR_EXPECT scenario=%s frame=%u px0=%s pxc=%s samples=%llu", name, k, afr_texel_hex(px0, bgra).c_str(),
                             afr_texel_hex(pxc, bgra).c_str(), static_cast<unsigned long long>(samples));
}

// An image layout transition with the access masks given (Ctx::transition uses MEMORY_WRITE -> MEMORY_READ | MEMORY_WRITE, which
// the dependency recon reads as a declared read: afr_dep_pingpong uses the real masks).
void dep_transition(VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to, VkAccessFlags src, VkAccessFlags dst) {
    auto ib = sinit<VkImageMemoryBarrier>(VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER);
    ib.srcAccessMask = src;
    ib.dstAccessMask = dst;
    ib.oldLayout = from;
    ib.newLayout = to;
    ib.srcQueueFamilyIndex = ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    ib.image = img;
    ib.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vk.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &ib);
}

// Records a mismatch (and returns false) when the bytes of two RGBA8 texels differ by more than `tol` in a channel.
bool check_texel(MismatchLog& m, const std::string& what, uint32_t expected, uint32_t got, int tol) {
    if (rgba8_close(expected, got, tol)) return m.check(what, 0, 0);
    return m.check(what, expected, got);
}

// Makes the transfer writes recorded so far visible to the host. A fence wait alone does not (the specification asks for a
// TRANSFER -> HOST dependency in the command buffer). Barriers do not change how the layer routes the buffer: that follows
// the memory binding of the readback target.
void rec_host_barrier(VkCommandBuffer cb) {
    auto mb = sinit<VkMemoryBarrier>(VK_STRUCTURE_TYPE_MEMORY_BARRIER);
    mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vk.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
}

// The two self-check texels: (0,0) at word 0 and (w/2, h/2) at word 1 of a 16-byte buffer.
void rec_px_copy(VkCommandBuffer cb, VkImage img, VkImageLayout layout, VkBuffer dst, uint32_t W, uint32_t H) {
    VkBufferImageCopy rg[2]{};
    for (int i = 0; i < 2; ++i) {
        rg[i].bufferOffset = 4u * static_cast<uint32_t>(i);
        rg[i].imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        rg[i].imageOffset = {i ? static_cast<int32_t>(W / 2) : 0, i ? static_cast<int32_t>(H / 2) : 0, 0};
        rg[i].imageExtent = {1, 1, 1};
    }
    vk.CmdCopyImageToBuffer(cb, img, layout, dst, 2, rg);
    rec_host_barrier(cb);
}

// Prints the tally line and fails when a frame was bad.
void finish(Ctx& c, const char* name, const FrameTally& t, const MismatchLog& m, bool self_check) {
    Reporter::get().line("%s", t.line(name).c_str());
    expect_ok(m, std::string(name) + " frame contents");
    Reporter::get().line("%s: %u frames presented (%s)", name, c.opt.frames, self_check ? "self-check ok" : "no self-check");
    // WDB_SMOKE_EXIT_NO_IDLE=1 (ruling 57's teardown case): every frame's fence has signalled (the loop waited for them), but from
    // here on nothing is idled or destroyed: the swapchain, the images, buffers and pools are left to the device, and vkDestroyDevice
    // comes at once, with the layer's own copy and its deferred presents possibly still in flight (SMOKE_EXIT_NO_IDLE).
    const char* ni = std::getenv("WDB_SMOKE_EXIT_NO_IDLE");
    if (ni && *ni == '1') {
        c.exit_no_idle = true;
        Reporter::get().line("%s: exit_no_idle=1 (no idle call, no object destroyed before vkDestroyDevice)", name);
    }
}

void begin_dyn(VkCommandBuffer cb, VkImageView view, uint32_t W, uint32_t H, VkAttachmentLoadOp load, const float clear[4]) {
    auto ca = sinit<VkRenderingAttachmentInfo>(VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO);
    ca.imageView = view;
    ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    ca.loadOp = load;
    ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    std::memcpy(ca.clearValue.color.float32, clear, 4 * sizeof(float));
    auto ri = sinit<VkRenderingInfo>(VK_STRUCTURE_TYPE_RENDERING_INFO);
    ri.renderArea = {{0, 0}, {W, H}};
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &ca;
    vk.CmdBeginRendering(cb, &ri);
}

// ---- Pipelines: smoke_rect.vert + smoke_rect.frag or smoke_tex.frag, optional additive blend --------------------------------

struct Pipe {
    Res<VkShaderModule> vs, fs;
    Res<VkDescriptorSetLayout> dsl;
    Res<VkPipelineLayout> pl;
    Res<VkPipeline> pipe;
};

// `rp` null: dynamic rendering. `textured`: smoke_tex.frag with set 0 = one combined image sampler. `blend`: dst + src on RGB, alpha kept.
// `arr_dsl` (afr_dep_bindless): smoke_texarr.frag with that set layout (a descriptor array) and 48 bytes of push constants.
// `frag` (afr_bufstate): that fragment shader with set 0 = `arr_dsl` and smoke_rect's 32 bytes of push constants.
Pipe make_pipe(Ctx& c, VkFormat fmt, VkRenderPass rp, bool textured, bool blend, VkDescriptorSetLayout arr_dsl = VK_NULL_HANDLE,
               const Spv* frag = nullptr) {
    Pipe r;
    const Spv v = spv_rect_vert();
    const Spv f = frag ? *frag
                  : arr_dsl ? Spv{smoke_texarr_frag_spv, sizeof smoke_texarr_frag_spv}
                  : textured ? Spv{smoke_tex_frag_spv, sizeof smoke_tex_frag_spv} : spv_rect_frag();
    r.vs = c.shader(v.data, v.bytes);
    r.fs = c.shader(f.data, f.bytes);
    std::vector<VkDescriptorSetLayout> sets;
    if (arr_dsl) {
        sets.push_back(arr_dsl);
    } else if (textured) {
        VkDescriptorSetLayoutBinding b{};
        b.binding = 0;
        b.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        b.descriptorCount = 1;
        b.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        r.dsl = c.set_layout({b});
        sets.push_back(r.dsl);
    }
    r.pl = c.pipe_layout(sets, {{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, arr_dsl && !frag ? 48u : 32u}});

    VkPipelineShaderStageCreateInfo st[2]{};
    st[0] = sinit<VkPipelineShaderStageCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO);
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    st[0].module = r.vs;
    st[0].pName = "main";
    st[1] = sinit<VkPipelineShaderStageCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO);
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    st[1].module = r.fs;
    st[1].pName = "main";
    auto vi = sinit<VkPipelineVertexInputStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO);
    auto ia = sinit<VkPipelineInputAssemblyStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO);
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    auto vp = sinit<VkPipelineViewportStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO);
    vp.viewportCount = 1;
    vp.scissorCount = 1;
    auto rs = sinit<VkPipelineRasterizationStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO);
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rs.lineWidth = 1.0f;
    auto ms = sinit<VkPipelineMultisampleStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO);
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState cba{};
    cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    if (blend) {
        cba.blendEnable = VK_TRUE;
        cba.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
        cba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE;
        cba.colorBlendOp = VK_BLEND_OP_ADD;
        cba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;  // alpha stays what the clear wrote
        cba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        cba.alphaBlendOp = VK_BLEND_OP_ADD;
    }
    auto cb = sinit<VkPipelineColorBlendStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO);
    cb.attachmentCount = 1;
    cb.pAttachments = &cba;
    const VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    auto ds = sinit<VkPipelineDynamicStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO);
    ds.dynamicStateCount = 2;
    ds.pDynamicStates = dyn;
    auto ri = sinit<VkPipelineRenderingCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO);
    ri.colorAttachmentCount = 1;
    ri.pColorAttachmentFormats = &fmt;
    auto gi = sinit<VkGraphicsPipelineCreateInfo>(VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO);
    if (!rp) gi.pNext = &ri;
    gi.stageCount = 2;
    gi.pStages = st;
    gi.pVertexInputState = &vi;
    gi.pInputAssemblyState = &ia;
    gi.pViewportState = &vp;
    gi.pRasterizationState = &rs;
    gi.pMultisampleState = &ms;
    gi.pColorBlendState = &cb;
    gi.pDynamicState = &ds;
    gi.layout = r.pl;
    gi.renderPass = rp;
    gi.subpass = 0;
    VkPipeline p = VK_NULL_HANDLE;
    VKCHK(vk.CreateGraphicsPipelines(c.dev, VK_NULL_HANDLE, 1, &gi, nullptr, &p));
    Ctx* cp = &c;
    r.pipe = c.own(p, [cp](VkPipeline h) { vk.DestroyPipeline(cp->dev, h, nullptr); });
    return r;
}

// One rectangle (pixels) with push-constant colour; `set` is bound when non-null.
void rec_draw(VkCommandBuffer cb, const Pipe& p, uint32_t W, uint32_t H, const Rect& px, const float colour[4], VkDescriptorSet set = VK_NULL_HANDLE) {
    vk.CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p.pipe);
    if (set) vk.CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p.pl, 0, 1, &set, 0, nullptr);
    const VkViewport vp{0, 0, static_cast<float>(W), static_cast<float>(H), 0.0f, 1.0f};
    const VkRect2D sc{{0, 0}, {W, H}};
    vk.CmdSetViewport(cb, 0, 1, &vp);
    vk.CmdSetScissor(cb, 0, 1, &sc);
    float pc[8];
    rect_to_ndc(px, static_cast<int>(W), static_cast<int>(H), pc);
    for (int i = 0; i < 4; ++i) pc[4 + i] = colour[i];
    vk.CmdPushConstants(cb, p.pl, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof pc, pc);
    vk.CmdDraw(cb, 6, 1, 0, 0);
}

void step_colour(const AfrRgb& s, float out[4]) {
    out[0] = static_cast<float>(s.r) / 255.0f;
    out[1] = static_cast<float>(s.g) / 255.0f;
    out[2] = static_cast<float>(s.b) / 255.0f;
    out[3] = 0.0f;
}

AfrRgb sum_rgb(const AfrRgb& a, const AfrRgb& b) {
    return {static_cast<uint8_t>(a.r + b.r), static_cast<uint8_t>(a.g + b.g), static_cast<uint8_t>(a.b + b.b)};
}

void to_float(const AfrRgb& c, float out[4]) {
    out[0] = afr_linear_value(c.r, false);
    out[1] = afr_linear_value(c.g, false);
    out[2] = afr_linear_value(c.b, false);
    out[3] = 1.0f;
}

Res<VkRenderPass> make_accum_rp(Ctx& c, VkFormat fmt, bool load) {
    VkAttachmentDescription ad{};
    ad.format = fmt;
    ad.samples = VK_SAMPLE_COUNT_1_BIT;
    ad.loadOp = load ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR;
    ad.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    ad.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    ad.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    // The image rests in TRANSFER_SRC between frames (the copy to the swapchain image reads it); the render pass moves it to
    // COLOR_ATTACHMENT_OPTIMAL for the subpass and back, so the application records no layout barrier for it.
    ad.initialLayout = load ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
    ad.finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    const VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sp{};
    sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sp.colorAttachmentCount = 1;
    sp.pColorAttachments = &ref;
    VkSubpassDependency dep[2]{};
    dep[0].srcSubpass = VK_SUBPASS_EXTERNAL;  // the previous frame's copy out of the image (and its writes) before this frame's blends
    dep[0].dstSubpass = 0;
    dep[0].srcStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep[0].srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    dep[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    dep[1].srcSubpass = 0;
    dep[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    dep[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep[1].dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
    dep[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    dep[1].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    auto ci = sinit<VkRenderPassCreateInfo>(VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO);
    ci.attachmentCount = 1;
    ci.pAttachments = &ad;
    ci.subpassCount = 1;
    ci.pSubpasses = &sp;
    ci.dependencyCount = 2;
    ci.pDependencies = dep;
    VkRenderPass rp = VK_NULL_HANDLE;
    VKCHK(vk.CreateRenderPass(c.dev, &ci, nullptr, &rp));
    Ctx* cp = &c;
    return c.own(rp, [cp](VkRenderPass h) { vk.DestroyRenderPass(cp->dev, h, nullptr); });
}

// ---- afr_dep_accum / afr_dep_accum_rp -----------------------------------------------------------------------------------------------

void run_accum(Ctx& c, const char* name, bool use_rp) {
    if (!use_rp && !c.caps.dynrender) throw Skip("dynamic rendering not supported (needs Vulkan 1.3 or VK_KHR_dynamic_rendering)");
    set_stage("%s: swapchain", name);
    DepSwap sw(c, VK_IMAGE_USAGE_TRANSFER_DST_BIT, 0);
    const Extra ex = load_extra(c);
    const VkFormat fmt = sw.format();
    const uint32_t W = sw.extent().width, H = sw.extent().height;
    const bool bgra = sw.bgra();
    const uint32_t depth = 2;
    const bool chk = selfcheck_enabled();
    print_header(name, sw, depth, chk ? "on" : "off (WDB_SMOKE_SELFCHECK=0)");

    // The accumulation image: same format as the swapchain so the copy to it is a plain byte copy.
    Img accum = c.image2d(W, H, fmt, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    Res<VkRenderPass> rp_load, rp_clear;
    Res<VkFramebuffer> fb;
    Pipe pipe;
    if (use_rp) {
        rp_load = make_accum_rp(c, fmt, true);
        rp_clear = make_accum_rp(c, fmt, false);
        fb = make_fb(c, rp_load, accum.v, W, H);  // compatible with rp_clear: same attachment format and sample count
        pipe = make_pipe(c, fmt, rp_load, false, true);
    } else {
        pipe = make_pipe(c, fmt, VK_NULL_HANDLE, false, true);
    }
    std::vector<Buf> rb(depth);
    for (Buf& b : rb) b = c.buffer(16, VK_BUFFER_USAGE_TRANSFER_DST_BIT, Mem::Readback);

    const Rect full{0, 0, static_cast<int>(W), static_cast<int>(H)};
    const Rect quad = afr_centre_quad(W, H);
    float cfull[4], ccentre[4];
    step_colour(kAccumStepFull, cfull);
    step_colour(kAccumStepCentre, ccentre);
    const float black[4] = {0, 0, 0, 1};

    MismatchLog m(32);
    FrameTally tally;
    std::vector<uint32_t> e0(c.opt.frames), ec(c.opt.frames);
    Loop loop(c, sw, depth);
    loop.run(
        name,
        [&](uint32_t k, uint32_t si, uint32_t idx, VkCommandBuffer cb) {
            const AfrRgb p0 = afr_dep_accum_px0(k), pc = afr_dep_accum_pxc(k);
            e0[k] = afr_texel_word(p0, bgra);
            ec[k] = afr_texel_word(pc, bgra);
            print_expect(name, k, p0, pc, bgra);
            const bool reset = afr_dep_accum_reset(k);
            if (!use_rp) {
                c.transition(cb, accum.i, reset ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
                begin_dyn(cb, accum.v, W, H, reset ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD, black);
                rec_draw(cb, pipe, W, H, full, cfull);
                rec_draw(cb, pipe, W, H, quad, ccentre);
                vk.CmdEndRendering(cb);
                c.transition(cb, accum.i, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            } else {
                VkClearValue clear{};
                clear.color = {{0.0f, 0.0f, 0.0f, 1.0f}};
                auto bi = sinit<VkRenderPassBeginInfo>(VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO);
                bi.renderPass = reset ? rp_clear.get() : rp_load.get();
                bi.framebuffer = fb;
                bi.renderArea = {{0, 0}, {W, H}};
                bi.clearValueCount = 1;
                bi.pClearValues = &clear;
                vk.CmdBeginRenderPass(cb, &bi, VK_SUBPASS_CONTENTS_INLINE);
                rec_draw(cb, pipe, W, H, full, cfull);
                rec_draw(cb, pipe, W, H, quad, ccentre);
                vk.CmdEndRenderPass(cb);
            }
            if (chk) rec_px_copy(cb, accum.i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb[si].b, W, H);
            const VkImage sci = sw.image(idx);
            c.transition(cb, sci, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            const VkImageCopy rg{{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {W, H, 1}};
            ex.copy_image(cb, accum.i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, sci, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rg);
            c.transition(cb, sci, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
        },
        [&](uint32_t frame, uint32_t si) {
            if (!chk) return;
            rb[si].invalidate();
            // Blending in an 8-bit UNORM target may round one count either way on some hardware; a stale predecessor is >= 2 counts off.
            const std::string f = "frame " + std::to_string(frame);
            const bool a = check_texel(m, f + " px0", e0[frame], rb[si].u32()[0], 1);
            const bool b = check_texel(m, f + " pxc", ec[frame], rb[si].u32()[1], 1);
            tally.record(frame, a && b);
        });
    finish(c, name, tally, m, chk);
}

// ---- afr_dep_static -------------------------------------------------------------------------------------------------------------
// Frame 0 renders the image (clear, the full-screen step, the centre step: afr_dep_accum's frame 0); every frame copies it to the
// swapchain image. Every frame expects frame 0's pixels; a device that never received the image shows black.
void run_static(Ctx& c) {
    const char* name = "afr_dep_static";
    if (!c.caps.dynrender) throw Skip("dynamic rendering not supported (needs Vulkan 1.3 or VK_KHR_dynamic_rendering)");
    set_stage("%s: swapchain", name);
    DepSwap sw(c, VK_IMAGE_USAGE_TRANSFER_DST_BIT, 0);
    const Extra ex = load_extra(c);
    const VkFormat fmt = sw.format();
    const uint32_t W = sw.extent().width, H = sw.extent().height;
    const bool bgra = sw.bgra();
    const uint32_t depth = 2;
    print_header(name, sw, depth, "off (the layer's AFR_FRAME is the check)");
    Img img = c.image2d(W, H, fmt, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    Pipe pipe = make_pipe(c, fmt, VK_NULL_HANDLE, false, true);
    const Rect full{0, 0, static_cast<int>(W), static_cast<int>(H)};
    const Rect quad = afr_centre_quad(W, H);
    float cfull[4], ccentre[4];
    step_colour(kAccumStepFull, cfull);
    step_colour(kAccumStepCentre, ccentre);
    const float black[4] = {0, 0, 0, 1};
    MismatchLog m(32);
    FrameTally tally;
    Loop loop(c, sw, depth);
    loop.run(
        name,
        [&](uint32_t k, uint32_t, uint32_t idx, VkCommandBuffer cb) {
            print_expect(name, k, afr_dep_accum_px0(0), afr_dep_accum_pxc(0), bgra);
            if (k == 0) {
                c.transition(cb, img.i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
                begin_dyn(cb, img.v, W, H, VK_ATTACHMENT_LOAD_OP_CLEAR, black);
                rec_draw(cb, pipe, W, H, full, cfull);
                rec_draw(cb, pipe, W, H, quad, ccentre);
                vk.CmdEndRendering(cb);
                c.transition(cb, img.i, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            }
            const VkImage sci = sw.image(idx);
            c.transition(cb, sci, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            const VkImageCopy rg{{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {W, H, 1}};
            ex.copy_image(cb, img.i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, sci, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rg);
            c.transition(cb, sci, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
        },
        [&](uint32_t, uint32_t) {});
    finish(c, name, tally, m, false);
}

// ---- afr_dep_rtkeep (DECISIONS ruling 56) ----------------------------------------------------------------------------------------
// A render target shaped like vkd3d-proton's: it rests in COLOR_ATTACHMENT_OPTIMAL between frames, each frame's first use is a
// barrier COLOR_ATTACHMENT -> COLOR_ATTACHMENT (access COLOR_ATTACHMENT_READ | WRITE, or with WDB_SMOKE_RT_ACCESS=memory
// MEMORY_READ | MEMORY_WRITE, which the recon takes as a declared read) and a render pass that CLEARs it over the full area (a
// frame-dependent colour) and draws the centre quad; it is copied to the swapchain image (TRANSFER_SRC) and goes back to
// COLOR_ATTACHMENT at the end of the frame. Nothing reads last frame's contents, so dependency synchronisation needs nothing.
// WDB_SMOKE_PRESERVE_AT=<k> (k > 0): frame k loads the target instead (load operation LOAD) and draws nothing, so it presents
// frame k-1's pixels: the negative control of ruling 56's proof (the proof breaks at frame k; when frame k-1 belonged to the other
// device, frame k shows a stale image once).
// WDB_SMOKE_FREEZE_AT=<k> (k > 0; review F6): from frame k on the target is never written again: frame k moves it to TRANSFER_SRC
// and copies it to the swapchain image (a read: the proof breaks), every later frame only copies it (it stays in TRANSFER_SRC; each
// frame also opens and closes an empty render scope, so the recording is still the frame's render work), so
// every frame from k on presents frame k-1's pixels. Frame k shows a stale image once when frame k-1 belonged to the other device;
// every later frame on either device must be right (the layer has to bring the contents and the layout to both devices).
AfrRgb rtkeep_clear(uint32_t k) {
    const uint32_t i = k % 32 + 1;
    return {static_cast<uint8_t>(i * 3), static_cast<uint8_t>(i * 2), static_cast<uint8_t>(i * 5)};
}
AfrRgb rtkeep_quad(uint32_t k) {
    const uint32_t i = k % 32;
    return {static_cast<uint8_t>(200 - i * 2), static_cast<uint8_t>(10 + i * 4), 100};
}
void run_rtkeep(Ctx& c) {
    const char* name = "afr_dep_rtkeep";
    if (!c.caps.dynrender) throw Skip("dynamic rendering not supported (needs Vulkan 1.3 or VK_KHR_dynamic_rendering)");
    const char* acc_env = std::getenv("WDB_SMOKE_RT_ACCESS");
    const bool mem_masks = acc_env && !std::strcmp(acc_env, "memory");
    const char* pres_env = std::getenv("WDB_SMOKE_PRESERVE_AT");
    const uint32_t preserve_at = pres_env ? static_cast<uint32_t>(std::strtoul(pres_env, nullptr, 10)) : 0;
    const char* freeze_env = std::getenv("WDB_SMOKE_FREEZE_AT");
    const uint32_t freeze_at = freeze_env ? static_cast<uint32_t>(std::strtoul(freeze_env, nullptr, 10)) : 0;
    set_stage("%s: swapchain", name);
    DepSwap sw(c, VK_IMAGE_USAGE_TRANSFER_DST_BIT, 0);
    const Extra ex = load_extra(c);
    const VkFormat fmt = sw.format();
    const uint32_t W = sw.extent().width, H = sw.extent().height;
    const bool bgra = sw.bgra();
    const uint32_t depth = 2;
    print_header(name, sw, depth, "off (the layer's AFR_FRAME is the check)");
    Reporter::get().line("%s: access=%s preserve_at=%u freeze_at=%u", name, mem_masks ? "memory" : "attachment", preserve_at, freeze_at);
    Img rt = c.image2d(W, H, fmt, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    Pipe pipe = make_pipe(c, fmt, VK_NULL_HANDLE, false, false);
    const Rect quad = afr_centre_quad(W, H);
    const VkAccessFlags rw = mem_masks ? (VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT)
                                       : (VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
    const VkAccessFlags w_only = mem_masks ? VK_ACCESS_MEMORY_WRITE_BIT : VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    MismatchLog m(32);
    FrameTally tally;
    Loop loop(c, sw, depth);
    loop.run(
        name,
        [&](uint32_t k, uint32_t, uint32_t idx, VkCommandBuffer cb) {
            const bool keep = preserve_at > 0 && k == preserve_at;
            const bool frozen = freeze_at > 0 && k >= freeze_at;
            const uint32_t src = frozen ? freeze_at - 1 : keep ? k - 1 : k;
            print_expect(name, k, rtkeep_clear(src), rtkeep_quad(src), bgra);
            if (frozen) {  // never written again: copied to the swapchain image from TRANSFER_SRC, where it stays
                if (k == freeze_at)
                    dep_transition(cb, rt.i, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rw,
                                   mem_masks ? VK_ACCESS_MEMORY_READ_BIT : VK_ACCESS_TRANSFER_READ_BIT);
                const VkImage sci = sw.image(idx);
                c.transition(cb, sci, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                const VkImageCopy rg{{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {W, H, 1}};
                ex.copy_image(cb, rt.i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, sci, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rg);
                // An empty render scope (no attachment): the recording stays render work, so under an owner route it is the frame's
                // (the other device runs its xfer variant, or nothing with WDB_AFR_XFER=off) and not work both devices run.
                auto ri = sinit<VkRenderingInfo>(VK_STRUCTURE_TYPE_RENDERING_INFO);
                ri.renderArea = {{0, 0}, {W, H}};
                ri.layerCount = 1;
                vk.CmdBeginRendering(cb, &ri);
                vk.CmdEndRendering(cb);
                c.transition(cb, sci, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
                return;
            }
            if (k == 0) dep_transition(cb, rt.i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, 0, rw);
            else dep_transition(cb, rt.i, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, rw, rw);
            float cc[4], qc[4];
            to_float(rtkeep_clear(k), cc);
            to_float(rtkeep_quad(k), qc);
            begin_dyn(cb, rt.v, W, H, keep ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR, cc);
            if (!keep) rec_draw(cb, pipe, W, H, quad, qc);
            vk.CmdEndRendering(cb);
            dep_transition(cb, rt.i, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, w_only,
                           mem_masks ? VK_ACCESS_MEMORY_READ_BIT : VK_ACCESS_TRANSFER_READ_BIT);
            const VkImage sci = sw.image(idx);
            c.transition(cb, sci, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            const VkImageCopy rg{{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {W, H, 1}};
            ex.copy_image(cb, rt.i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, sci, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rg);
            c.transition(cb, sci, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
            dep_transition(cb, rt.i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                           mem_masks ? VK_ACCESS_MEMORY_READ_BIT : VK_ACCESS_TRANSFER_READ_BIT, rw);
        },
        [&](uint32_t, uint32_t) {});
    finish(c, name, tally, m, false);
}

// ---- afr_dep_pingpong ---------------------------------------------------------------------------------------------------------

void run_pingpong(Ctx& c) {
    const char* name = "afr_dep_pingpong";
    if (!c.caps.dynrender) throw Skip("dynamic rendering not supported (needs Vulkan 1.3 or VK_KHR_dynamic_rendering)");
    set_stage("%s: swapchain", name);
    DepSwap sw(c, VK_IMAGE_USAGE_TRANSFER_DST_BIT, 0);
    const Extra ex = load_extra(c);
    const VkFormat fmt = sw.format();
    const uint32_t W = sw.extent().width, H = sw.extent().height;
    const bool bgra = sw.bgra();
    const uint32_t depth = 2;
    const bool chk = selfcheck_enabled();
    print_header(name, sw, depth, chk ? "on" : "off (WDB_SMOKE_SELFCHECK=0)");

    Img hist[2];
    for (Img& h : hist)
        h = c.image2d(W, H, fmt,
                      VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    Pipe pipe = make_pipe(c, fmt, VK_NULL_HANDLE, true, false);
    auto smp = c.sampler(VK_FILTER_NEAREST);
    auto dpool = c.desc_pool(2, {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2}});
    VkDescriptorSet sets[2];
    for (int i = 0; i < 2; ++i) {
        sets[i] = c.alloc_set(dpool, pipe.dsl);
        const VkDescriptorImageInfo ii{smp, hist[i].v, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        auto w = sinit<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
        w.dstSet = sets[i];
        w.dstBinding = 0;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        w.pImageInfo = &ii;
        vk.UpdateDescriptorSets(c.dev, 1, &w, 0, nullptr);
    }
    {  // both history images start black and readable
        VkCommandBuffer cb = c.alloc_cb(c.Q());
        c.begin(cb);
        const VkClearColorValue cv = {{0.0f, 0.0f, 0.0f, 1.0f}};
        const VkImageSubresourceRange rg{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        for (Img& h : hist) {
            c.transition(cb, h.i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            vk.CmdClearColorImage(cb, h.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cv, 1, &rg);
            c.transition(cb, h.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        }
        c.end(cb);
        c.submit_wait(cb, "afr_dep_pingpong init");
        vk.FreeCommandBuffers(c.dev, c.Q().pool, 1, &cb);
    }
    std::vector<Buf> rb(depth);
    for (Buf& b : rb) b = c.buffer(16, VK_BUFFER_USAGE_TRANSFER_DST_BIT, Mem::Readback);

    const Rect full{0, 0, static_cast<int>(W), static_cast<int>(H)};
    const Rect quad = afr_centre_quad(W, H);
    const AfrRgb both = sum_rgb(kAccumStepFull, kAccumStepCentre);
    const float black[4] = {0, 0, 0, 1};

    MismatchLog m(32);
    FrameTally tally;
    std::vector<uint32_t> e0(c.opt.frames), ec(c.opt.frames);
    Loop loop(c, sw, depth);
    loop.run(
        name,
        [&](uint32_t k, uint32_t si, uint32_t idx, VkCommandBuffer cb) {
            const AfrRgb p0 = afr_dep_accum_px0(k), pc = afr_dep_accum_pxc(k);
            e0[k] = afr_texel_word(p0, bgra);
            ec[k] = afr_texel_word(pc, bgra);
            print_expect(name, k, p0, pc, bgra);
            const uint32_t cur = k % 2, prev = cur ^ 1;
            // colour.rgb = the step, colour.w = how much of the history is kept (0 restarts the sum)
            float cf[4], cc[4];
            step_colour(kAccumStepFull, cf);
            step_colour(both, cc);
            cf[3] = cc[3] = afr_dep_accum_reset(k) ? 0.0f : 1.0f;
            // The history this frame samples becomes readable here, in the frame that reads it, with the masks of its real
            // accesses (the way vkd3d-proton places a D3D12 COPY_SOURCE -> PIXEL_SHADER_RESOURCE transition: right before the
            // use). Frame 0's is still SHADER_READ_ONLY from the initial clear. The dependency recon (WDB_AFR_REPORT) sees the
            // read through this barrier; through the descriptor alone it could not (Stage 2b P5).
            if (k > 0) dep_transition(cb, hist[prev].i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                      VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT);
            dep_transition(cb, hist[cur].i, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_ACCESS_SHADER_READ_BIT,
                           VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
            begin_dyn(cb, hist[cur].v, W, H, VK_ATTACHMENT_LOAD_OP_CLEAR, black);
            rec_draw(cb, pipe, W, H, full, cf, sets[prev]);
            rec_draw(cb, pipe, W, H, quad, cc, sets[prev]);
            vk.CmdEndRendering(cb);
            c.transition(cb, hist[cur].i, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            if (chk) rec_px_copy(cb, hist[cur].i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb[si].b, W, H);
            const VkImage sci = sw.image(idx);
            c.transition(cb, sci, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkImageBlit bl{};
            bl.srcSubresource = bl.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            bl.srcOffsets[1] = bl.dstOffsets[1] = {static_cast<int32_t>(W), static_cast<int32_t>(H), 1};
            ex.blit_image(cb, hist[cur].i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, sci, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, VK_FILTER_NEAREST);
            c.transition(cb, sci, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
            // hist[cur] stays TRANSFER_SRC: the next frame makes it readable before it samples it (above).
        },
        [&](uint32_t frame, uint32_t si) {
            if (!chk) return;
            rb[si].invalidate();
            const std::string f = "frame " + std::to_string(frame);
            const bool a = check_texel(m, f + " px0", e0[frame], rb[si].u32()[0], 0);
            const bool b = check_texel(m, f + " pxc", ec[frame], rb[si].u32()[1], 0);
            tally.record(frame, a && b);
        });
    finish(c, name, tally, m, chk);
}

// ---- afr_dep_bindless -------------------------------------------------------------------------------------------------------------

// DECISIONS ruling 41. afr_dep_pingpong the way vkd3d-proton (every Direct3D 12 game) and "bindless" engines do it: the history of
// the previous frame is sampled through a descriptor ARRAY indexed in the shader (one set, binding 0: 1024 combined image samplers,
// partially bound, update-after-bind, written once), every image stays in GENERAL, and the frame's ordering is global memory
// barriers only, so no command names the history the frame reads: the layer's dependency recon cannot see the read (its
// blind=descriptor_reads; binding the set makes it count bindless_binds). Besides the two histories:
//   gbuf    a G-buffer-like image (half size) cleared over its whole area by its render pass at the start of every frame, then
//           sampled through the array and added (black: + 0) into the history: always overwritten first, must not be selected;
//   static  an image (quarter size) rendered once, in frame 0 (cleared to black), sampled and added in every frame: selected
//           once, transferred once.
// The expected pixels are afr_dep_pingpong's (afr_dep_accum_px0 / pxc). Needs WDB_SMOKE_BINDLESS=1 (no buffer device addresses on
// the device, descriptor indexing on): a clear SKIP otherwise.
void run_bindless(Ctx& c) {
    const char* name = "afr_dep_bindless";
    if (!c.caps.dynrender) throw Skip("dynamic rendering not supported (needs Vulkan 1.3 or VK_KHR_dynamic_rendering)");
    if (!c.caps.bindless)
        throw Skip("descriptor indexing not enabled: needs WDB_SMOKE_BINDLESS=1 and a device with descriptorBindingPartiallyBound, "
                   "descriptorBindingSampledImageUpdateAfterBind and shaderSampledImageArrayDynamicIndexing");
    constexpr uint32_t kArr = 1024;
    {
        auto p12 = sinit<VkPhysicalDeviceVulkan12Properties>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES);
        auto p2 = sinit<VkPhysicalDeviceProperties2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2);
        p2.pNext = &p12;
        vk.GetPhysicalDeviceProperties2(c.pd, &p2);
        if (p12.maxPerStageDescriptorUpdateAfterBindSamplers < kArr || p12.maxPerStageDescriptorUpdateAfterBindSampledImages < kArr ||
            p12.maxDescriptorSetUpdateAfterBindSamplers < kArr || p12.maxDescriptorSetUpdateAfterBindSampledImages < kArr)
            throw Skip("the device's update-after-bind sampler limits are below 1024");
    }
    set_stage("%s: swapchain", name);
    DepSwap sw(c, VK_IMAGE_USAGE_TRANSFER_DST_BIT, 0);
    const Extra ex = load_extra(c);
    const VkFormat fmt = sw.format();
    const uint32_t W = sw.extent().width, H = sw.extent().height;
    const uint32_t GW = std::max(1u, W / 2), GH = std::max(1u, H / 2), SW = std::max(1u, W / 4), SH = std::max(1u, H / 4);
    const bool bgra = sw.bgra();
    const uint32_t depth = 2;
    const bool chk = selfcheck_enabled();
    print_header(name, sw, depth, chk ? "on" : "off (WDB_SMOKE_SELFCHECK=0)");

    const VkImageUsageFlags hu = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    Img hist[2];
    for (Img& h : hist) h = c.image2d(W, H, fmt, hu);
    Img gbuf = c.image2d(GW, GH, fmt, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
    Img stat = c.image2d(SW, SH, fmt, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
    // out: the image presented (the history is blitted into it, it is copied to the swapchain image): ruling 43 makes an image
    // copied into the swapchain image a presented image, and this scenario's history must not be one (a TAA history is not what a
    // game presents). tmp (WDB_SMOKE_INPLACE=1): the in-place rewrite's scratch.
    // Usages differ from the histories' so that each has its own signature: out is a candidate (colour usage) that ruling 43 must
    // skip; tmp's contents are derived from the history in every frame.
    Img out = c.image2d(W, H, fmt, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    Img tmp = c.image2d(W, H, fmt, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
    const char* ip = std::getenv("WDB_SMOKE_INPLACE");
    const bool inplace = ip && *ip == '1';
    if (inplace) std::printf("%s: in-place history (WDB_SMOKE_INPLACE=1): sampled through the array, then fully overwritten in the same frame\n", name);
    enum : uint32_t { kH0 = 0, kH1 = 1, kGbuf = 2, kStatic = 3, kTmp = 4 };  // array elements

    // The array: partially bound, update-after-bind (vkd3d-proton's descriptor heap as Vulkan sets).
    VkDescriptorSetLayoutBinding b{};
    b.binding = 0;
    b.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    b.descriptorCount = kArr;
    b.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    const VkDescriptorBindingFlags bf = VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT;
    auto bfi = sinit<VkDescriptorSetLayoutBindingFlagsCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO);
    bfi.bindingCount = 1;
    bfi.pBindingFlags = &bf;
    auto dsl = c.set_layout({b}, VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT, &bfi);
    Pipe pipe = make_pipe(c, fmt, VK_NULL_HANDLE, true, false, dsl);
    Pipe add = make_pipe(c, fmt, VK_NULL_HANDLE, true, true, dsl);
    auto smp = c.sampler(VK_FILTER_NEAREST);
    auto dpool = c.desc_pool(1, {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kArr}}, VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT);
    VkDescriptorSet set = c.alloc_set(dpool, dsl);
    {
        const VkImageView views[5] = {hist[0].v, hist[1].v, gbuf.v, stat.v, tmp.v};
        VkDescriptorImageInfo ii[5];
        for (int i = 0; i < 5; ++i) ii[i] = {smp, views[i], VK_IMAGE_LAYOUT_GENERAL};
        auto w = sinit<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
        w.dstSet = set;
        w.dstBinding = 0;
        w.dstArrayElement = 0;
        w.descriptorCount = 5;
        w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        w.pImageInfo = ii;
        vk.UpdateDescriptorSets(c.dev, 1, &w, 0, nullptr);
    }
    {  // every image to GENERAL for good; the histories start black
        VkCommandBuffer cb = c.alloc_cb(c.Q());
        c.begin(cb);
        const VkClearColorValue cv = {{0.0f, 0.0f, 0.0f, 1.0f}};
        const VkImageSubresourceRange rg{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        for (Img* h : {&hist[0], &hist[1], &gbuf, &stat, &out, &tmp}) c.transition(cb, h->i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
        for (Img& h : hist) vk.CmdClearColorImage(cb, h.i, VK_IMAGE_LAYOUT_GENERAL, &cv, 1, &rg);
        c.mem_barrier(cb);
        c.end(cb);
        c.submit_wait(cb, "afr_dep_bindless init");
        vk.FreeCommandBuffers(c.dev, c.Q().pool, 1, &cb);
    }
    std::vector<Buf> rb(depth);
    for (Buf& bb : rb) bb = c.buffer(16, VK_BUFFER_USAGE_TRANSFER_DST_BIT, Mem::Readback);

    const Rect full{0, 0, static_cast<int>(W), static_cast<int>(H)};
    const Rect quad = afr_centre_quad(W, H);
    const AfrRgb both = sum_rgb(kAccumStepFull, kAccumStepCentre);
    const float black[4] = {0, 0, 0, 1}, clear0[4] = {0, 0, 0, 0}, copy[4] = {0, 0, 0, 1};
    // One rectangle sampling array element `elem` (48 bytes of push constants: rect, colour, sel).
    auto draw = [&](VkCommandBuffer cb, const Pipe& p, const Rect& px, const float colour[4], uint32_t elem) {
        vk.CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p.pipe);
        vk.CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p.pl, 0, 1, &set, 0, nullptr);
        const VkViewport vp{0, 0, static_cast<float>(W), static_cast<float>(H), 0.0f, 1.0f};
        const VkRect2D sc{{0, 0}, {W, H}};
        vk.CmdSetViewport(cb, 0, 1, &vp);
        vk.CmdSetScissor(cb, 0, 1, &sc);
        uint32_t pc[12] = {};
        float* pf = reinterpret_cast<float*>(pc);
        rect_to_ndc(px, static_cast<int>(W), static_cast<int>(H), pf);
        for (int i = 0; i < 4; ++i) pf[4 + i] = colour[i];
        pc[8] = elem;
        vk.CmdPushConstants(cb, p.pl, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof pc, pc);
        vk.CmdDraw(cb, 6, 1, 0, 0);
    };
    auto begin_general = [&](VkCommandBuffer cb, VkImageView v, uint32_t w, uint32_t h, const float clear[4]) {
        auto ca = sinit<VkRenderingAttachmentInfo>(VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO);
        ca.imageView = v;
        ca.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        ca.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;  // over the whole image: a full overwrite
        ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        std::memcpy(ca.clearValue.color.float32, clear, 4 * sizeof(float));
        auto ri = sinit<VkRenderingInfo>(VK_STRUCTURE_TYPE_RENDERING_INFO);
        ri.renderArea = {{0, 0}, {w, h}};
        ri.layerCount = 1;
        ri.colorAttachmentCount = 1;
        ri.pColorAttachments = &ca;
        vk.CmdBeginRendering(cb, &ri);
    };

    MismatchLog m(32);
    FrameTally tally;
    std::vector<uint32_t> e0(c.opt.frames), ec(c.opt.frames);
    Loop loop(c, sw, depth);
    loop.run(
        name,
        [&](uint32_t k, uint32_t si, uint32_t idx, VkCommandBuffer cb) {
            const AfrRgb p0 = afr_dep_accum_px0(k), pc = afr_dep_accum_pxc(k);
            e0[k] = afr_texel_word(p0, bgra);
            ec[k] = afr_texel_word(pc, bgra);
            print_expect(name, k, p0, pc, bgra);
            // In place: hist[0] every frame (prev = cur = 0).
            const uint32_t cur = inplace ? 0 : k % 2, prev = inplace ? 0 : cur ^ 1;
            float cf[4], cc[4];
            step_colour(kAccumStepFull, cf);
            step_colour(both, cc);
            cf[3] = cc[3] = afr_dep_accum_reset(k) ? 0.0f : 1.0f;
            c.mem_barrier(cb);  // the previous frame's reads and writes before this frame's (global: names no image)
            if (k == 0) {  // static: rendered once
                begin_general(cb, stat.v, SW, SH, clear0);
                vk.CmdEndRendering(cb);
            }
            begin_general(cb, gbuf.v, GW, GH, clear0);  // the G-buffer: overwritten at the start of every frame
            vk.CmdEndRendering(cb);
            c.mem_barrier(cb);
            // In place: the new sum goes to tmp first, then tmp is drawn over the whole history (CLEAR): the history's only
            // visible access in each frame is a full overwrite, after the read through the array the recon cannot see.
            begin_general(cb, inplace ? tmp.v : hist[cur].v, W, H, black);
            draw(cb, pipe, full, cf, prev ? kH1 : kH0);  // last frame's history, through the array only
            draw(cb, pipe, quad, cc, prev ? kH1 : kH0);
            draw(cb, add, full, copy, kGbuf);   // + the G-buffer (black)
            draw(cb, add, full, copy, kStatic);  // + the static image (black)
            vk.CmdEndRendering(cb);
            c.mem_barrier(cb);
            if (inplace) {
                begin_general(cb, hist[0].v, W, H, black);
                draw(cb, pipe, full, copy, kTmp);  // colour.w = 1: tmp's texels as they are
                vk.CmdEndRendering(cb);
                c.mem_barrier(cb);
            }
            if (chk) rec_px_copy(cb, hist[cur].i, VK_IMAGE_LAYOUT_GENERAL, rb[si].b, W, H);
            VkImageBlit bl{};
            bl.srcSubresource = bl.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            bl.srcOffsets[1] = bl.dstOffsets[1] = {static_cast<int32_t>(W), static_cast<int32_t>(H), 1};
            ex.blit_image(cb, hist[cur].i, VK_IMAGE_LAYOUT_GENERAL, out.i, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, VK_FILTER_NEAREST);
            c.mem_barrier(cb);
            const VkImage sci = sw.image(idx);
            c.transition(cb, sci, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            const VkImageCopy rg{{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {W, H, 1}};
            ex.copy_image(cb, out.i, VK_IMAGE_LAYOUT_GENERAL, sci, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rg);
            c.transition(cb, sci, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
        },
        [&](uint32_t frame, uint32_t si) {
            if (!chk) return;
            rb[si].invalidate();
            const std::string f = "frame " + std::to_string(frame);
            const bool a = check_texel(m, f + " px0", e0[frame], rb[si].u32()[0], 0);
            const bool b2 = check_texel(m, f + " pxc", ec[frame], rb[si].u32()[1], 0);
            tally.record(frame, a && b2);
        });
    finish(c, name, tally, m, chk);
}

// ---- afr_dep_sampled ----------------------------------------------------------------------------------------------------------

// DECISIONS rulings 43 and 44. afr_dep_pingpong the way DXVK (and native engines) bind a texture: the previous frame's history is
// sampled through an ordinary set with ONE combined image sampler (no array, nothing bindless: the device is never "blind" in ruling
// 41's sense), every image stays in GENERAL, the frame's ordering is global memory barriers only, and the history is never blitted
// or loaded: nothing but the sampled read, which the recon cannot see, connects one frame to the next. The frame is presented the
// way vkd3d-proton presents a DXGI swapchain: a full-screen draw samples the history into one of three rotating "back buffers"
// (bb[k % 3]), which is copied to the swapchain image. A back buffer is written every third frame and left untouched by the next:
// without ruling 43 the conservative rule would select it. The expected pixels are afr_dep_pingpong's.
void run_sampled(Ctx& c) {
    const char* name = "afr_dep_sampled";
    if (!c.caps.dynrender) throw Skip("dynamic rendering not supported (needs Vulkan 1.3 or VK_KHR_dynamic_rendering)");
    set_stage("%s: swapchain", name);
    DepSwap sw(c, VK_IMAGE_USAGE_TRANSFER_DST_BIT, 0);
    const Extra ex = load_extra(c);
    const VkFormat fmt = sw.format();
    const uint32_t W = sw.extent().width, H = sw.extent().height;
    const bool bgra = sw.bgra();
    const uint32_t depth = 2;
    print_header(name, sw, depth, "off (the history is read only through its descriptor)");

    Img hist[2], bb[3];
    for (Img& h : hist) h = c.image2d(W, H, fmt, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
    for (Img& b : bb) b = c.image2d(W, H, fmt, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    Pipe pipe = make_pipe(c, fmt, VK_NULL_HANDLE, true, false);
    auto smp = c.sampler(VK_FILTER_NEAREST);
    auto dpool = c.desc_pool(2, {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2}});
    VkDescriptorSet sets[2];
    for (int i = 0; i < 2; ++i) {
        sets[i] = c.alloc_set(dpool, pipe.dsl);
        const VkDescriptorImageInfo ii{smp, hist[i].v, VK_IMAGE_LAYOUT_GENERAL};
        auto w = sinit<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
        w.dstSet = sets[i];
        w.dstBinding = 0;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        w.pImageInfo = &ii;
        vk.UpdateDescriptorSets(c.dev, 1, &w, 0, nullptr);
    }
    {  // every image to GENERAL for good; the histories start black
        VkCommandBuffer cb = c.alloc_cb(c.Q());
        c.begin(cb);
        const VkClearColorValue cv = {{0.0f, 0.0f, 0.0f, 1.0f}};
        const VkImageSubresourceRange rg{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        for (Img* h : {&hist[0], &hist[1], &bb[0], &bb[1], &bb[2]}) c.transition(cb, h->i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
        for (Img& h : hist) vk.CmdClearColorImage(cb, h.i, VK_IMAGE_LAYOUT_GENERAL, &cv, 1, &rg);
        c.mem_barrier(cb);
        c.end(cb);
        c.submit_wait(cb, "afr_dep_sampled init");
        vk.FreeCommandBuffers(c.dev, c.Q().pool, 1, &cb);
    }
    const Rect full{0, 0, static_cast<int>(W), static_cast<int>(H)};
    const Rect quad = afr_centre_quad(W, H);
    const AfrRgb both = sum_rgb(kAccumStepFull, kAccumStepCentre);
    const float black[4] = {0, 0, 0, 1}, keep[4] = {0, 0, 0, 1};
    auto begin_general = [&](VkCommandBuffer cb, VkImageView v) {
        auto ca = sinit<VkRenderingAttachmentInfo>(VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO);
        ca.imageView = v;
        ca.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        ca.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        std::memcpy(ca.clearValue.color.float32, black, 4 * sizeof(float));
        auto ri = sinit<VkRenderingInfo>(VK_STRUCTURE_TYPE_RENDERING_INFO);
        ri.renderArea = {{0, 0}, {W, H}};
        ri.layerCount = 1;
        ri.colorAttachmentCount = 1;
        ri.pColorAttachments = &ca;
        vk.CmdBeginRendering(cb, &ri);
    };
    MismatchLog m(32);
    FrameTally tally;
    Loop loop(c, sw, depth);
    loop.run(
        name,
        [&](uint32_t k, uint32_t, uint32_t idx, VkCommandBuffer cb) {
            const AfrRgb p0 = afr_dep_accum_px0(k), pc = afr_dep_accum_pxc(k);
            print_expect(name, k, p0, pc, bgra);
            const uint32_t cur = k % 2, prev = cur ^ 1;
            float cf[4], cc[4];
            step_colour(kAccumStepFull, cf);
            step_colour(both, cc);
            cf[3] = cc[3] = afr_dep_accum_reset(k) ? 0.0f : 1.0f;
            c.mem_barrier(cb);  // global: names no image
            begin_general(cb, hist[cur].v);
            rec_draw(cb, pipe, W, H, full, cf, sets[prev]);  // last frame's history, through its one descriptor only
            rec_draw(cb, pipe, W, H, quad, cc, sets[prev]);
            vk.CmdEndRendering(cb);
            c.mem_barrier(cb);
            Img& b = bb[k % 3];  // the back buffer: a full-screen draw of the history (sampled), then copied to the swapchain
            begin_general(cb, b.v);
            rec_draw(cb, pipe, W, H, full, keep, sets[cur]);
            vk.CmdEndRendering(cb);
            c.mem_barrier(cb);
            const VkImage sci = sw.image(idx);
            c.transition(cb, sci, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            const VkImageCopy rg{{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {W, H, 1}};
            ex.copy_image(cb, b.i, VK_IMAGE_LAYOUT_GENERAL, sci, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rg);
            c.transition(cb, sci, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
        },
        [&](uint32_t, uint32_t) {});
    finish(c, name, tally, m, false);
}

// ---- afr_dep_mixed --------------------------------------------------------------------------------------------------------------

void run_mixed(Ctx& c) {
    const char* name = "afr_dep_mixed";
    if (!c.caps.dynrender) throw Skip("dynamic rendering not supported (needs Vulkan 1.3 or VK_KHR_dynamic_rendering)");
    set_stage("%s: swapchain", name);
    DepSwap sw(c, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    const VkFormat fmt = sw.format();
    const uint32_t W = sw.extent().width, H = sw.extent().height;
    const bool bgra = sw.bgra();
    const bool readback = selfcheck_enabled() && (sw.usage() & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0;
    const uint32_t depth = 2;
    print_header(name, sw, depth, readback ? "on" : (selfcheck_enabled() ? "off (no TRANSFER_SRC)" : "off (WDB_SMOKE_SELFCHECK=0)"));

    Pipe pipe = make_pipe(c, fmt, VK_NULL_HANDLE, true, false);
    Img tex = c.image2d(kMixedTex, kMixedTex, fmt, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
    auto smp = c.sampler(VK_FILTER_NEAREST);
    auto dpool = c.desc_pool(1, {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1}});
    VkDescriptorSet set = c.alloc_set(dpool, pipe.dsl);
    {
        const VkDescriptorImageInfo ii{smp, tex.v, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        auto w = sinit<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
        w.dstSet = set;
        w.dstBinding = 0;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        w.pImageInfo = &ii;
        vk.UpdateDescriptorSets(c.dev, 1, &w, 0, nullptr);
    }
    const VkDeviceSize tex_bytes = 4ull * kMixedTex * kMixedTex;
    std::vector<Buf> staging(depth), rb(depth);
    for (Buf& b : staging) b = c.buffer(tex_bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, Mem::Upload);
    if (readback)
        for (Buf& b : rb) b = c.buffer(16, VK_BUFFER_USAGE_TRANSFER_DST_BIT, Mem::Readback);

    const Rect full{0, 0, static_cast<int>(W), static_cast<int>(H)};
    const float keep[4] = {0, 0, 0, 1};  // colour.w = 1: the texel as it is
    const float black[4] = {0, 0, 0, 1};

    MismatchLog m(32);
    FrameTally tally;
    std::vector<uint32_t> e0(c.opt.frames), ec(c.opt.frames);
    Loop loop(c, sw, depth);
    loop.run(
        name,
        [&](uint32_t k, uint32_t si, uint32_t idx, VkCommandBuffer cb) {
            const AfrRgb p0 = afr_dep_mixed_px(k, 0, 0), pc = afr_dep_mixed_px(k, W / 2, H / 2);
            e0[k] = afr_texel_word(p0, bgra);
            ec[k] = afr_texel_word(pc, bgra);
            print_expect(name, k, p0, pc, bgra);
            // CPU-written staging memory with this frame's texture.
            uint32_t* t = staging[si].u32();
            for (uint32_t j = 0; j < kMixedTex; ++j)
                for (uint32_t i = 0; i < kMixedTex; ++i) t[j * kMixedTex + i] = afr_texel_word(afr_dep_mixed_texel(k, i, j), bgra);
            staging[si].flush();
            // One command buffer: upload, then draw with the texture it just uploaded.
            c.transition(cb, tex.i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            const VkBufferImageCopy up{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {kMixedTex, kMixedTex, 1}};
            vk.CmdCopyBufferToImage(cb, staging[si].b, tex.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &up);
            c.transition(cb, tex.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            const VkImage sci = sw.image(idx);
            c.transition(cb, sci, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
            begin_dyn(cb, sw.view(idx), W, H, VK_ATTACHMENT_LOAD_OP_CLEAR, black);
            rec_draw(cb, pipe, W, H, full, keep, set);
            vk.CmdEndRendering(cb);
            VkImageLayout last = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            if (readback) {
                c.transition(cb, sci, last, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                rec_px_copy(cb, sci, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb[si].b, W, H);
                last = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            }
            c.transition(cb, sci, last, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
        },
        [&](uint32_t frame, uint32_t si) {
            if (!readback) return;
            rb[si].invalidate();
            const std::string f = "frame " + std::to_string(frame);
            const bool a = check_texel(m, f + " px0", e0[frame], rb[si].u32()[0], 0);
            const bool b = check_texel(m, f + " pxc", ec[frame], rb[si].u32()[1], 0);
            tally.record(frame, a && b);
        });
    finish(c, name, tally, m, readback);
}

// ---- afr_bufstate (ruling 60, docs/AFR.md 5.4; REALAPPS.md R1) ---------------------------------------------------------------------
// The pattern of a GPU simulation: a 16-byte state buffer in device-local memory that a compute dispatch advances by one step in
// every frame, and a draw that shows it (smoke_bufstate.comp / .frag). Frame k shows the state after k + 1 steps, which the host
// computes. Under exec=owner with WDB_AFR_BUFWRITE=owner each device advances its own copy only in its own frames, so from frame 1
// on the frames show the state of about half as many steps (REALAPPS R1's half-speed simulation); with the default
// (WDB_AFR_BUFWRITE=both) the command buffer that dispatches runs on both devices and every frame is right.
// WDB_SMOKE_BUFSTATE_SPLIT=1: the dispatch and the draw go into two command buffers of one submit (the draw's command buffer has
// no buffer write, so it stays on the frame's owner). The state buffer has TRANSFER_SRC (the dependency audit copies it);
// WDB_SMOKE_BUFSTATE_NOSRC=1 leaves it out (the audit must then leave the buffer alone: review F7).

AfrRgb bufstate_px(uint32_t k) {
    uint32_t h = 0;
    for (uint32_t i = 0; i <= k; ++i) h = h * 5u + 3u;
    const uint32_t n = k + 1;
    return {static_cast<uint8_t>(n & 255u), static_cast<uint8_t>(h & 255u), static_cast<uint8_t>((h >> 8) & 255u)};
}

void run_bufstate(Ctx& c) {
    const char* name = "afr_bufstate";
    if (!c.caps.dynrender) throw Skip("dynamic rendering not supported (needs Vulkan 1.3 or VK_KHR_dynamic_rendering)");
    set_stage("%s: swapchain", name);
    DepSwap sw(c, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    const VkFormat fmt = sw.format();
    const uint32_t W = sw.extent().width, H = sw.extent().height;
    const bool bgra = sw.bgra();
    const bool readback = selfcheck_enabled() && (sw.usage() & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0;
    const char* sp = std::getenv("WDB_SMOKE_BUFSTATE_SPLIT");
    const bool split = sp && *sp == '1';
    const uint32_t depth = 2;
    print_header(name, sw, depth, readback ? "on" : (selfcheck_enabled() ? "off (no TRANSFER_SRC)" : "off (WDB_SMOKE_SELFCHECK=0)"));

    VkDescriptorSetLayoutBinding b{};
    b.binding = 0;
    b.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    b.descriptorCount = 1;
    b.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    auto dsl = c.set_layout({b});
    const Spv fs{smoke_bufstate_frag_spv, sizeof smoke_bufstate_frag_spv};
    Pipe pipe = make_pipe(c, fmt, VK_NULL_HANDLE, false, false, dsl, &fs);
    auto cpl = c.pipe_layout({dsl}, {});
    auto csm = c.shader(smoke_bufstate_comp_spv, sizeof smoke_bufstate_comp_spv);
    auto cpipe = c.compute_pipe(csm, cpl);
    const char* nosrc = std::getenv("WDB_SMOKE_BUFSTATE_NOSRC");
    const VkBufferUsageFlags src_bit = nosrc && *nosrc == '1' ? 0 : VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    Buf state = c.buffer(16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | src_bit, Mem::Device);
    Reporter::get().line("%s: state buffer memory type=%u flags=0x%x split=%d", name, state.type, static_cast<unsigned>(state.flags), split ? 1 : 0);
    auto dpool = c.desc_pool(1, {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}});
    VkDescriptorSet set = c.alloc_set(dpool, dsl);
    {
        const VkDescriptorBufferInfo bi{state.b, 0, VK_WHOLE_SIZE};
        auto w = sinit<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
        w.dstSet = set;
        w.dstBinding = 0;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        w.pBufferInfo = &bi;
        vk.UpdateDescriptorSets(c.dev, 1, &w, 0, nullptr);
    }
    {  // the initial state (zeros), before any frame: a transfer-only command buffer, which runs on both devices
        VkCommandBuffer cb = c.alloc_cb(c.Q());
        c.begin(cb);
        vk.CmdFillBuffer(cb, state.b, 0, VK_WHOLE_SIZE, 0);
        c.end(cb);
        c.submit_wait(cb, "afr_bufstate init");
        vk.FreeCommandBuffers(c.dev, c.Q().pool, 1, &cb);
    }
    std::vector<Buf> rb(depth);
    if (readback)
        for (Buf& x : rb) x = c.buffer(16, VK_BUFFER_USAGE_TRANSFER_DST_BIT, Mem::Readback);

    const Rect full{0, 0, static_cast<int>(W), static_cast<int>(H)};
    const float unused[4] = {0, 0, 0, 1};
    const float black[4] = {0, 0, 0, 1};
    // The step reads and writes the state after the previous frame's draw read it; the draw reads it after the step.
    auto buf_barrier = [&](VkCommandBuffer cb, VkPipelineStageFlags src, VkAccessFlags sa, VkPipelineStageFlags dst, VkAccessFlags da) {
        auto bb = sinit<VkBufferMemoryBarrier>(VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER);
        bb.srcAccessMask = sa;
        bb.dstAccessMask = da;
        bb.srcQueueFamilyIndex = bb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bb.buffer = state.b;
        bb.size = VK_WHOLE_SIZE;
        vk.CmdPipelineBarrier(cb, src, dst, 0, 0, nullptr, 1, &bb, 0, nullptr);
    };
    auto rec_step = [&](VkCommandBuffer cb) {
        buf_barrier(cb, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                    VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                    VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
        vk.CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, cpipe);
        vk.CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, cpl, 0, 1, &set, 0, nullptr);
        vk.CmdDispatch(cb, 1, 1, 1);
        buf_barrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
    };
    MismatchLog m(32);
    FrameTally tally;
    std::vector<uint32_t> e0(c.opt.frames);
    Loop loop(c, sw, depth);
    loop.run(
        name,
        [&](uint32_t k, uint32_t si, uint32_t idx, VkCommandBuffer cb) {
            const AfrRgb px = bufstate_px(k);
            e0[k] = afr_texel_word(px, bgra);
            print_expect(name, k, px, px, bgra);
            if (split) {
                // The step in a command buffer of its own, submitted and finished before the frame's (same queue, in order).
                VkCommandBuffer scb = c.alloc_cb(c.Q());
                c.begin(scb);
                rec_step(scb);
                c.end(scb);
                c.submit_wait(scb, "afr_bufstate step");
                vk.FreeCommandBuffers(c.dev, c.Q().pool, 1, &scb);
            } else {
                rec_step(cb);
            }
            const VkImage sci = sw.image(idx);
            c.transition(cb, sci, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
            begin_dyn(cb, sw.view(idx), W, H, VK_ATTACHMENT_LOAD_OP_CLEAR, black);
            rec_draw(cb, pipe, W, H, full, unused, set);
            vk.CmdEndRendering(cb);
            VkImageLayout last = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            if (readback) {
                c.transition(cb, sci, last, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                rec_px_copy(cb, sci, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb[si].b, W, H);
                last = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            }
            c.transition(cb, sci, last, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
        },
        [&](uint32_t frame, uint32_t si) {
            if (!readback) return;
            rb[si].invalidate();
            const std::string f = "frame " + std::to_string(frame);
            const bool a = check_texel(m, f + " px0", e0[frame], rb[si].u32()[0], 0);
            const bool b2 = check_texel(m, f + " pxc", e0[frame], rb[si].u32()[1], 0);
            tally.record(frame, a && b2);
        });
    finish(c, name, tally, m, readback);
}

// ---- afr_dep_occlusion / afr_dep_occlusion_copy ---------------------------------------------------------------------------------------

void run_occlusion(Ctx& c, const char* name, bool copy) {
    if (!c.caps.dynrender) throw Skip("dynamic rendering not supported (needs Vulkan 1.3 or VK_KHR_dynamic_rendering)");
    set_stage("%s: swapchain", name);
    DepSwap sw(c, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, 0);
    const VkFormat fmt = sw.format();
    const uint32_t W = sw.extent().width, H = sw.extent().height;
    const bool bgra = sw.bgra();
    const bool precise = c.caps.occl_precise;
    const uint32_t depth = 1;  // the host reads the result of frame k when it comes round to frame k + 1
    print_header(name, sw, depth, "on");
    Reporter::get().line("%s: occlusion precise=%d expected samples=%llu", name, precise ? 1 : 0, static_cast<unsigned long long>(afr_dep_occlusion_samples(W, H)));

    RectPipe pipe = make_rect_pipe(c, fmt, VK_NULL_HANDLE);
    auto pool = c.query_pool(VK_QUERY_TYPE_OCCLUSION, depth);
    Buf resolve;
    if (copy) resolve = c.buffer(8ull * depth, VK_BUFFER_USAGE_TRANSFER_DST_BIT, Mem::Readback);
    const Rect quad = afr_centre_quad(W, H);
    const uint64_t want = afr_dep_occlusion_samples(W, H);

    MismatchLog m(32);
    FrameTally tally;
    Loop loop(c, sw, depth);
    loop.run(
        name,
        [&](uint32_t k, uint32_t si, uint32_t idx, VkCommandBuffer cb) {
            const AfrRgb col = afr_clear_rgb(k), qc = afr_quad_rgb(k);
            print_expect(name, k, col, qc, bgra, want);
            vk.CmdResetQueryPool(cb, pool, si, 1);  // outside any render pass
            const VkImage sci = sw.image(idx);
            c.transition(cb, sci, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
            float bg[4], fg[4];
            to_float(col, bg);
            to_float(qc, fg);
            begin_dyn(cb, sw.view(idx), W, H, VK_ATTACHMENT_LOAD_OP_CLEAR, bg);
            vk.CmdBeginQuery(cb, pool, si, precise ? VK_QUERY_CONTROL_PRECISE_BIT : 0);
            rec_rect(c, cb, pipe, W, H, quad, fg);
            vk.CmdEndQuery(cb, pool, si);
            vk.CmdEndRendering(cb);
            if (copy) {
                c.mem_barrier(cb);
                vk.CmdCopyQueryPoolResults(cb, pool, si, 1, resolve.b, 8ull * si, 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
                rec_host_barrier(cb);
            }
            c.transition(cb, sci, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
        },
        [&](uint32_t frame, uint32_t si) {
            const std::string f = "frame " + std::to_string(frame);
            uint64_t got = ~0ull;
            // Without WAIT the call must succeed: the frame's fence has signalled, so the query is available.
            const VkResult r = vk.GetQueryPoolResults(c.dev, pool, si, 1, sizeof got, &got, 8, VK_QUERY_RESULT_64_BIT);
            bool ok = check_vk(m, f + " vkGetQueryPoolResults", VK_SUCCESS, r);
            if (r == VK_SUCCESS && !afr_dep_occlusion_ok(got, want, precise)) ok = m.check(f + " samples via vkGetQueryPoolResults", want, got);
            if (copy) {
                resolve.invalidate();
                const uint64_t cp = static_cast<const uint64_t*>(resolve.p)[si];
                if (!afr_dep_occlusion_ok(cp, want, precise)) ok = m.check(f + " samples via vkCmdCopyQueryPoolResults", want, cp) && ok;
                if (r == VK_SUCCESS && precise && cp != got) ok = m.check(f + " copy == get", got, cp) && ok;
            }
            tally.record(frame, ok);
        });
    finish(c, name, tally, m, true);
}

// ---- afr_dep_readback -------------------------------------------------------------------------------------------------------------

void run_readback(Ctx& c) {
    const char* name = "afr_dep_readback";
    if (!c.caps.dynrender) throw Skip("dynamic rendering not supported (needs Vulkan 1.3 or VK_KHR_dynamic_rendering)");
    set_stage("%s: swapchain", name);
    DepSwap sw(c, VK_IMAGE_USAGE_TRANSFER_DST_BIT, 0);
    const Extra ex = load_extra(c);
    const VkFormat fmt = sw.format();
    const uint32_t W = sw.extent().width, H = sw.extent().height;
    const bool bgra = sw.bgra();
    const uint32_t depth = 2;
    print_header(name, sw, depth, "on");

    RectPipe pipe = make_rect_pipe(c, fmt, VK_NULL_HANDLE);
    const size_t words = static_cast<size_t>(W) * H;
    std::vector<Img> rt(depth);
    std::vector<Buf> rb(depth);
    for (uint32_t i = 0; i < depth; ++i) {
        rt[i] = c.image2d(W, H, fmt, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
        rb[i] = c.buffer(words * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, Mem::Readback);
    }
    const Rect quad = afr_centre_quad(W, H);

    MismatchLog m(32);
    FrameTally tally;
    Loop loop(c, sw, depth);
    loop.run(
        name,
        [&](uint32_t k, uint32_t si, uint32_t idx, VkCommandBuffer cb) {
            const AfrRgb col = afr_clear_rgb(k), qc = afr_quad_rgb(k);
            print_expect(name, k, col, qc, bgra);
            float bg[4], fg[4];
            to_float(col, bg);
            to_float(qc, fg);
            c.transition(cb, rt[si].i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
            begin_dyn(cb, rt[si].v, W, H, VK_ATTACHMENT_LOAD_OP_CLEAR, bg);
            rec_rect(c, cb, pipe, W, H, quad, fg);
            vk.CmdEndRendering(cb);
            c.transition(cb, rt[si].i, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            const VkBufferImageCopy all{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {W, H, 1}};
            vk.CmdCopyImageToBuffer(cb, rt[si].i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb[si].b, 1, &all);
            rec_host_barrier(cb);
            const VkImage sci = sw.image(idx);
            c.transition(cb, sci, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            const VkImageCopy rg{{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {W, H, 1}};
            ex.copy_image(cb, rt[si].i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, sci, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rg);
            c.transition(cb, sci, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
        },
        [&](uint32_t frame, uint32_t si) {
            rb[si].invalidate();
            const std::vector<uint32_t> exp =
                ref_rect_image(static_cast<int>(W), static_cast<int>(H), quad, afr_texel_word(afr_clear_rgb(frame), bgra), afr_texel_word(afr_quad_rgb(frame), bgra));
            const size_t before = m.total();
            compare_words(m, "frame " + std::to_string(frame) + " word", exp.data(), rb[si].u32(), words);
            tally.record(frame, m.total() == before);
        });
    finish(c, name, tally, m, true);
}

// ---- afr_dep_timestamps -----------------------------------------------------------------------------------------------------------

void run_timestamps(Ctx& c) {
    const char* name = "afr_dep_timestamps";
    set_stage("%s: swapchain", name);
    const uint32_t bits = c.Q().ts_bits;
    if (bits == 0) throw Skip("the queue family has timestampValidBits == 0");
    DepSwap sw(c, VK_IMAGE_USAGE_TRANSFER_DST_BIT, 0);
    const bool bgra = sw.bgra();
    const uint32_t depth = 2;
    print_header(name, sw, depth, "on");
    Reporter::get().line("%s: timestampValidBits=%u timestampPeriod=%g ns", name, bits, static_cast<double>(c.props.limits.timestampPeriod));

    auto pool = c.query_pool(VK_QUERY_TYPE_TIMESTAMP, 2 * depth);
    MismatchLog m(32);
    FrameTally tally;
    if (!(c.props.limits.timestampPeriod > 0.0f)) m.fail("limits.timestampPeriod is not positive");
    std::vector<uint64_t> flat;  // start, end of frame 0, start, end of frame 1, ... in frame order (frames retire in order)
    Loop loop(c, sw, depth);
    loop.run(
        name,
        [&](uint32_t k, uint32_t si, uint32_t idx, VkCommandBuffer cb) {
            const AfrRgb col = afr_clear_rgb(k);
            print_expect(name, k, col, col, bgra);
            vk.CmdResetQueryPool(cb, pool, 2 * si, 2);
            vk.CmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, pool, 2 * si);
            const VkImage sci = sw.image(idx);
            c.transition(cb, sci, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkClearColorValue cv;
            float lin[4];
            to_float(col, lin);
            std::memcpy(cv.float32, lin, sizeof cv.float32);
            const VkImageSubresourceRange rg{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vk.CmdClearColorImage(cb, sci, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cv, 1, &rg);
            c.transition(cb, sci, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
            vk.CmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, pool, 2 * si + 1);
        },
        [&](uint32_t frame, uint32_t si) {
            const std::string f = "frame " + std::to_string(frame);
            uint64_t d[4] = {};  // value, availability for each of the two queries
            // The fence has signalled: both results must be available without WAIT.
            const VkResult r = vk.GetQueryPoolResults(c.dev, pool, 2 * si, 2, sizeof d, d, 16, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
            bool ok = check_vk(m, f + " vkGetQueryPoolResults", VK_SUCCESS, r);
            ok = m.check(f + " start available", 1, d[1]) && ok;
            ok = m.check(f + " end available", 1, d[3]) && ok;
            flat.push_back(d[0]);
            flat.push_back(d[2]);
            if (ok) {
                // The end stamp is not below this frame's start stamp or any earlier frame's stamps; nothing is promised about a start stamp.
                const std::vector<uint64_t> pair(flat.end() - std::min<size_t>(flat.size(), 4), flat.end());
                const int v = afr_dep_timestamps_violation(pair, bits);
                if (v >= 0) ok = false, m.fail(f + ": end timestamp below an earlier one (" + std::to_string(pair[static_cast<size_t>(v)]) + ")");
            }
            Reporter::get().line("AFR_TS scenario=%s frame=%u start=%llu end=%llu", name, frame, static_cast<unsigned long long>(d[0]),
                                 static_cast<unsigned long long>(d[2]));
            tally.record(frame, ok);
        });
    finish(c, name, tally, m, true);
}

// ---- dep_history: the dependency recon's fixture (docs/stage2b/P5-recon.wave1.md section 4) ----------------------------------
// Inter-frame dependencies of every kind, with every barrier as the recon's unit test replays it (tests/unit/test_dep_tracker.cpp,
// namespace hist: real old layouts and real source access masks, the way vkd3d-proton writes them). The layer's AFR_DEP line of
// frame k must equal this scenario's DEP_EXPECT line of frame k, from frame 4 on. The scenario checks no pixel and passes unless a
// Vulkan call fails (under AFR exec=owner its dependencies are stale by design). What it leaves out against the spec, because the
// recon cannot see it by construction and the expected numbers do not change: the second draw of dep_transient samples nothing
// (the spec samples dep_unknown / dep_static / dep_rerender through a descriptor set) and the dispatch writes dep_bufu only (its
// barriers declare the write of dep_uav). No buffer device addresses.
void run_dep_history(Ctx& c) {
    const char* name = "dep_history";
    DepSwap sw(c, VK_IMAGE_USAGE_TRANSFER_DST_BIT, 0);
    const Extra ex = load_extra(c);
    const VkFormat F = VK_FORMAT_R8G8B8A8_UNORM;
    constexpr uint32_t N = 64;
    enum { Hist0, Hist1, Acc, Transient, Scratch, Scratch2, Partial, Uav, Unknown, Baked, Static, Rerender, kImgs };
    static const char* const kNames[kImgs] = {"dep_hist0", "dep_hist1", "dep_acc", "dep_transient", "dep_scratch", "dep_scratch2",
                                              "dep_partial", "dep_uav", "dep_unknown", "dep_baked", "dep_static", "dep_rerender"};
    const VkImageUsageFlags use = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                  VK_IMAGE_USAGE_SAMPLED_BIT;
    std::vector<Img> im;
    uint64_t R[kImgs];
    VkImageLayout lay[kImgs];
    for (int i = 0; i < kImgs; ++i) {
        im.push_back(c.image2d(N, N, F, use | (i == Uav ? VK_IMAGE_USAGE_STORAGE_BIT : 0)));
        c.name(VK_OBJECT_TYPE_IMAGE, reinterpret_cast<uint64_t>(im.back().i), kNames[i]);
        VkMemoryRequirements q{};
        vk.GetImageMemoryRequirements(c.dev, im.back().i, &q);
        R[i] = q.size;
        lay[i] = VK_IMAGE_LAYOUT_UNDEFINED;
    }
    Buf bufu = c.buffer(4096, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, Mem::Device);
    Buf bufscratch = c.buffer(4096, VK_BUFFER_USAGE_TRANSFER_DST_BIT, Mem::Device);
    Buf cbuf = c.buffer(256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, Mem::Device);
    Buf readback = c.buffer(16384, VK_BUFFER_USAGE_TRANSFER_DST_BIT, Mem::Readback);
    Buf upload = c.buffer(N * N * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, Mem::Upload);
    for (auto [b, n] : {std::pair<const Buf*, const char*>{&bufu, "dep_bufu"}, {&bufscratch, "dep_bufscratch"}, {&cbuf, "dep_const"},
                        {&readback, "dep_readback"}, {&upload, "dep_upload"}})
        c.name(VK_OBJECT_TYPE_BUFFER, reinterpret_cast<uint64_t>(b->b), n);
    std::memset(upload.p, 0x40, N * N * 4);
    upload.flush();
    // What the recon counts as readback memory (host_read: A's type is HOST_VISIBLE | HOST_CACHED): the transfer writes into it,
    // which are also render origin (DECISIONS item 15). On lavapipe every type is; on RADV dep_readback only.
    auto cached = [](const Buf& b) { return (b.flags & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) && (b.flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT); };
    const bool ts = c.Q().ts_bits != 0;
    Res<VkQueryPool> qp;
    if (ts) qp = c.query_pool(VK_QUERY_TYPE_TIMESTAMP, 1);
    Reporter::get().line("%s: R=%llu bufscratch_cached=%d const_cached=%d readback_cached=%d timestamps=%d", name,
                         static_cast<unsigned long long>(R[Hist0]), cached(bufscratch), cached(cbuf), cached(readback), ts ? 1 : 0);

    RectPipe rp = make_rect_pipe(c, F, VK_NULL_HANDLE);
    XformPipe xp = make_xform(c);
    auto dpool = c.desc_pool(1, {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2}});
    VkDescriptorSet set = c.alloc_set(dpool, xp.dsl);
    write_xform_set(c, set, cbuf.b, 0, 256, bufu.b, 0, 4096);

    constexpr VkAccessFlags TW = VK_ACCESS_TRANSFER_WRITE_BIT, TR = VK_ACCESS_TRANSFER_READ_BIT, CAW = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    constexpr VkAccessFlags CARW = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, SR = VK_ACCESS_SHADER_READ_BIT;
    constexpr VkAccessFlags SW = VK_ACCESS_SHADER_WRITE_BIT;
    constexpr VkImageLayout U = VK_IMAGE_LAYOUT_UNDEFINED, TS = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, TD = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    constexpr VkImageLayout CA = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, SRO = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, G = VK_IMAGE_LAYOUT_GENERAL;
    auto ibar = [&](VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to, VkAccessFlags sa, VkAccessFlags da) {
        auto b = sinit<VkImageMemoryBarrier>(VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER);
        b.srcAccessMask = sa, b.dstAccessMask = da, b.oldLayout = from, b.newLayout = to;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = img;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vk.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    };
    // One of the scenario's images: the old layout is the one it is really in (frame 2's dep_scratch is still TRANSFER_DST from
    // frame 0, which the unit test's frame shape does not model; the masks are the unit test's).
    auto bar = [&](VkCommandBuffer cb, int i, VkImageLayout to, VkAccessFlags sa, VkAccessFlags da) {
        ibar(cb, im[i].i, lay[i], to, sa, da);
        lay[i] = to;
    };
    auto bbar = [&](VkCommandBuffer cb, VkBuffer b, VkAccessFlags sa, VkAccessFlags da) {
        auto x = sinit<VkBufferMemoryBarrier>(VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER);
        x.srcAccessMask = sa, x.dstAccessMask = da;
        x.srcQueueFamilyIndex = x.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        x.buffer = b, x.offset = 0, x.size = 4096;
        vk.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 1, &x, 0, nullptr);
    };
    auto copy = [&](VkCommandBuffer cb, int src, int dst, uint32_t w) {
        VkImageCopy r{};
        r.srcSubresource = r.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        r.extent = {w, w, 1};
        ex.copy_image(cb, im[src].i, lay[src], im[dst].i, lay[dst], 1, &r);
    };
    const float col[2][4] = {{0.2f, 0.4f, 0.6f, 1.0f}, {0.8f, 0.1f, 0.3f, 1.0f}};
    const float zero[4] = {0, 0, 0, 0};
    auto render = [&](VkCommandBuffer cb, int i, VkAttachmentLoadOp load, uint32_t draws) {
        begin_dyn(cb, im[i].v, N, N, load, zero);
        for (uint32_t d = 0; d < draws; ++d) rec_rect(c, cb, rp, N, N, Rect{0, 0, static_cast<int>(N), static_cast<int>(N)}, col[d & 1]);
        vk.CmdEndRendering(cb);
    };

    Res<VkSemaphore> acq = c.semaphore(false);
    Res<VkFence> fence = c.fence(false);
    for (uint32_t k = 0; k < c.opt.frames; ++k) {
        if ((k & 15) == 0) set_stage("%s: frame %u / %u", name, k, c.opt.frames);
        const uint32_t idx = sw.acquire(acq);
        VkCommandBuffer xcb = VK_NULL_HANDLE, cb = c.alloc_cb(c.Q());
        c.begin(cb);
        const int hw = (k % 2) ? Hist1 : Hist0, hr = (k % 2) ? Hist0 : Hist1;
        if (k == 0) {
            bar(cb, Hist0, TS, 0, TR);
            bar(cb, Hist1, TS, 0, TR);
            for (int o : {Scratch, Scratch2, Partial, Static}) bar(cb, o, TD, 0, TW);
            for (int o : {Acc, Transient}) bar(cb, o, CA, 0, CARW);
            bar(cb, Uav, G, 0, SR);
            for (int o : {Unknown, Rerender}) bar(cb, o, SRO, 0, SR);
            VkBufferImageCopy r{};
            r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            r.imageExtent = {N, N, 1};
            vk.CmdCopyBufferToImage(cb, upload.b, im[Static].i, TD, 1, &r);
            bar(cb, Static, SRO, TW, SR);
        } else if (k == 1) {
            bar(cb, Baked, CA, 0, CARW);
            render(cb, Baked, VK_ATTACHMENT_LOAD_OP_CLEAR, 1);
            bar(cb, Baked, TS, CAW, TR);
        } else {
            xcb = c.alloc_cb(c.Q());  // the xfer-only command buffer, submitted first
            c.begin(xcb);
            uint32_t words[64];  // the whole of dep_const
            for (uint32_t w = 0; w < 64; ++w) words[w] = k + w;
            vk.CmdUpdateBuffer(xcb, cbuf.b, 0, sizeof words, words);
            c.end(xcb);
            // 1. copies
            bar(cb, Scratch, TD, TR, TW);
            bar(cb, Scratch2, TD, TW, TW);
            copy(cb, hr, Scratch, N);
            copy(cb, Baked, Scratch2, N);
            bbar(cb, bufscratch.b, TR, TW);
            const VkBufferCopy bc{0, 0, 4096};
            vk.CmdCopyBuffer(cb, bufu.b, bufscratch.b, 1, &bc);
            // 2a. dep_rerender: rendered and sampled every frame, behind real barriers (critique item 7)
            bar(cb, Rerender, CA, SR, CARW);
            render(cb, Rerender, VK_ATTACHMENT_LOAD_OP_CLEAR, 1);
            bar(cb, Rerender, SRO, CAW, SR);
            // 2. dep_transient: CLEAR, two draws
            bar(cb, Transient, CA, CAW, CARW);
            render(cb, Transient, VK_ATTACHMENT_LOAD_OP_CLEAR, 2);
            // 3. dep_acc: LOAD, one draw
            bar(cb, Acc, CA, CAW, CARW);
            render(cb, Acc, VK_ATTACHMENT_LOAD_OP_LOAD, 1);
            // 4. partial copy dep_scratch -> dep_partial, 32x32 at (0, 0)
            bar(cb, Scratch, TS, TW, TR);
            bar(cb, Partial, TD, TW, TW);
            copy(cb, Scratch, Partial, N / 2);
            // 5. the dispatch writing dep_bufu (and, by its barriers, dep_uav)
            bar(cb, Uav, G, SR, SW);
            bbar(cb, bufu.b, TR, SW);
            rec_xform(c, cb, xp, set, k, 64);
            bar(cb, Uav, G, SW, SR);
            bbar(cb, bufu.b, SW, TR);
            // 6. even k: dep_unknown re-rendered
            if (k % 2 == 0) {
                bar(cb, Unknown, CA, SR, CARW);
                render(cb, Unknown, VK_ATTACHMENT_LOAD_OP_CLEAR, 1);
                bar(cb, Unknown, SRO, CAW, SR);
            }
            // 7. hist[k%2]: DONT_CARE, the frame's last render
            bar(cb, hw, CA, TR, CARW);
            render(cb, hw, VK_ATTACHMENT_LOAD_OP_DONT_CARE, 1);
            // 8. readback and timestamp
            bar(cb, hw, TS, CAW, TR);
            VkBufferImageCopy r{};
            r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            r.imageExtent = {N, N, 1};
            vk.CmdCopyImageToBuffer(cb, im[hw].i, TS, readback.b, 1, &r);
            if (ts) {
                vk.CmdResetQueryPool(cb, qp, 0, 1);
                vk.CmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qp, 0);
            }
        }
        // 9. the swapchain image (excluded from every count): frames 0 and 1 clear it, later frames blit hist[k%2] into it.
        ibar(cb, sw.image(idx), U, TD, 0, TW);
        if (k < 2) {
            const VkClearColorValue cc{{0.0f, 0.0f, 0.0f, 1.0f}};
            const VkImageSubresourceRange all{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vk.CmdClearColorImage(cb, sw.image(idx), TD, &cc, 1, &all);
        } else {
            VkImageBlit b{};
            b.srcSubresource = b.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            b.srcOffsets[1] = {static_cast<int32_t>(N), static_cast<int32_t>(N), 1};
            b.dstOffsets[1] = {static_cast<int32_t>(sw.extent().width), static_cast<int32_t>(sw.extent().height), 1};
            ex.blit_image(cb, im[hw].i, TS, sw.image(idx), TD, 1, &b, VK_FILTER_NEAREST);
        }
        ibar(cb, sw.image(idx), TD, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, TW, 0);
        c.end(cb);
        VkCommandBuffer cbs[2] = {xcb, cb};
        VkSemaphore as = acq, ds = sw.done(idx);
        const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        auto si = sinit<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
        si.waitSemaphoreCount = 1;
        si.pWaitSemaphores = &as;
        si.pWaitDstStageMask = &stage;
        si.commandBufferCount = xcb ? 2 : 1;
        si.pCommandBuffers = xcb ? cbs : &cbs[1];
        si.signalSemaphoreCount = 1;
        si.pSignalSemaphores = &ds;
        c.submit(c.Q(), si, fence);
        sw.present(idx);
        c.wait_fence(fence, "dep_history frame");
        VKCHK(vk.ResetFences(c.dev, 1, fence.ptr()));
        vk.FreeCommandBuffers(c.dev, c.Q().pool, 1, &cb);
        if (xcb) vk.FreeCommandBuffers(c.dev, c.Q().pool, 1, &xcb);
        if (k < 4) continue;
        const bool odd = k % 2;
        const uint64_t over_buf = 4096 + 16384 + (cached(cbuf) ? 256 : 0);  // bufscratch, readback (render data), dep_const if readback memory
        const uint64_t readback_bytes = (cached(readback) ? 16384 : 0) + (cached(bufscratch) ? 4096 : 0) + (cached(cbuf) ? 256 : 0);
        Reporter::get().line(
            "DEP_EXPECT scenario=%s frame=%u e_read_img=%llu e_rmw_img=%llu e_uav_img=%llu e_over_img=%llu e_unk_img=%llu e_read_buf=4096 "
            "e_rmw_buf=0 e_over_buf=%llu e_uav_buf=0 e_unk_buf=0 old_odd=%llu old_even=%llu e_late_early=%llu work=%u cb_mixed=1 cb_xfer=1 "
            "timestamps=%u readback_bytes=%llu dropped_ev=0 unresolved=0",
            name, k, static_cast<unsigned long long>(R[hr] + R[Acc]), static_cast<unsigned long long>(R[Partial]),
            static_cast<unsigned long long>(R[Uav]), static_cast<unsigned long long>(R[Transient] + R[Scratch] + R[Scratch2] + R[Rerender]),
            static_cast<unsigned long long>(odd ? R[Unknown] : 0), static_cast<unsigned long long>(over_buf),
            static_cast<unsigned long long>(odd ? 0 : R[Baked]), static_cast<unsigned long long>(odd ? R[Baked] : 0),
            static_cast<unsigned long long>(R[hr] + (odd ? 0 : 4096)), odd ? 17u : 19u, ts ? 1u : 0u, static_cast<unsigned long long>(readback_bytes));
    }
    vk.QueueWaitIdle(c.Q().q);
    Reporter::get().line("%s: %u frames presented", name, c.opt.frames);
}

// ---- sparse (ruling 61: sparse resources mirrored on both devices) ------------------------------------------------------------------
// A sparse residency 2D texture (R8G8B8A8_UNORM, 2 x 2 blocks of the driver's granularity, full mip chain so that a mip tail exists)
// with only the blocks the frame samples bound, plus the mip tail (an opaque bind, as vkd3d-proton binds it). Every bind goes through
// vkQueueBindSparse with semaphores the upload submits wait on (no host wait between a bind and its upload). Frame k draws two
// one-pixel rectangles that texelFetch the texture at the frame's own pixel (smoke_tex.frag: texel = pixel % size), at (0,0) and at
// (w/2, h/2), and nothing else, so no unbound texel is ever read. One block's texels are uploaded with vkCmdCopyBufferToImage, the
// other's come through the memory: a plain buffer bound to the same page is filled with the colour, so only a device that bound
// the block to that page of its own memory shows it (lavapipe keeps unbound pages resident, so an upload alone would not tell). At
// frame R = frames / 2 the second sampled block is unbound in one call and bound to page 2 in a second call that waits for the
// first; page 2 is filled through its buffer and block (0,0) uploaded again, with new colours: the frames from R on must show them. Before the frames: the mip tail's first level is uploaded and read back (it must hold what was
// written), and with sparseResidencyBuffer a sparse buffer of four pages has pages 0 and 2 bound, filled, read back and checked,
// then page 2 unbound. SPARSE_INFO / SPARSE_CHECK lines report the layout and the checks; AFR_EXPECT / AFR_SELFCHECK as the other
// afr_dep_ scenarios (exec=owner: B's frames' readbacks come from B).
std::string hex32(uint32_t v) {
    char b[12];
    std::snprintf(b, sizeof b, "%08x", v);
    return b;
}

AfrRgb sparse_block_rgb(uint32_t gen, uint32_t bx, uint32_t by) {
    return {static_cast<uint8_t>(0x21 + 0x40 * bx + 0x13 * gen), static_cast<uint8_t>(0x35 + 0x50 * by + 0x07 * gen), static_cast<uint8_t>(0x90 + 0x31 * gen)};
}

struct SparseBindReq {
    VkSemaphore wait = VK_NULL_HANDLE, signal = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
};
void sparse_bind(Ctx& c, const SparseBindReq& r, const VkSparseImageMemoryBindInfo* img, const VkSparseImageOpaqueMemoryBindInfo* opq,
                 const VkSparseBufferMemoryBindInfo* buf) {
    auto bi = sinit<VkBindSparseInfo>(VK_STRUCTURE_TYPE_BIND_SPARSE_INFO);
    bi.waitSemaphoreCount = r.wait ? 1 : 0;
    bi.pWaitSemaphores = r.wait ? &r.wait : nullptr;
    bi.signalSemaphoreCount = r.signal ? 1 : 0;
    bi.pSignalSemaphores = r.signal ? &r.signal : nullptr;
    bi.imageBindCount = img ? 1 : 0;
    bi.pImageBinds = img;
    bi.imageOpaqueBindCount = opq ? 1 : 0;
    bi.pImageOpaqueBinds = opq;
    bi.bufferBindCount = buf ? 1 : 0;
    bi.pBufferBinds = buf;
    VKCHK(vk.QueueBindSparse(c.Q().q, 1, &bi, r.fence));
}

// Submits `cb` waiting for `wait` (a binary semaphore a bind signals), with its own fence, and waits for that fence.
void submit_after_bind(Ctx& c, VkCommandBuffer cb, VkSemaphore wait, const char* what) {
    const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    auto si = sinit<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
    si.waitSemaphoreCount = wait ? 1 : 0;
    si.pWaitSemaphores = wait ? &wait : nullptr;
    si.pWaitDstStageMask = wait ? &stage : nullptr;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cb;
    auto f = c.fence(false);
    c.submit(c.Q(), si, f);
    c.wait_fence(f, what);
    vk.FreeCommandBuffers(c.dev, c.Q().pool, 1, &cb);
}

void run_sparse(Ctx& c) {
    const char* name = "sparse";
    if (!c.caps.dynrender) throw Skip("dynamic rendering not supported (needs Vulkan 1.3 or VK_KHR_dynamic_rendering)");
    if (!c.caps.sparse_image) throw Skip("sparseBinding / sparseResidencyImage2D not offered (under the WDB layer: WDB_SPARSE=hide, or A and B differ)");
    if (!(c.Q().flags & VK_QUEUE_SPARSE_BINDING_BIT)) throw Skip("queue 0 has no SPARSE_BINDING");
    set_stage("%s: swapchain", name);
    DepSwap sw(c, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    const VkFormat fmt = sw.format();
    const uint32_t W = sw.extent().width, H = sw.extent().height;
    const bool bgra = sw.bgra();
    const bool readback = selfcheck_enabled() && (sw.usage() & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0;
    const uint32_t depth = 2;
    print_header(name, sw, depth, readback ? "on" : (selfcheck_enabled() ? "off (no TRANSFER_SRC)" : "off (WDB_SMOKE_SELFCHECK=0)"));
    const VkFormat tfmt = VK_FORMAT_R8G8B8A8_UNORM;

    // ---- the sparse texture: its granularity from a first image, then 2 x 2 blocks ----
    set_stage("%s: sparse image", name);
    auto ii = sinit<VkImageCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO);
    ii.flags = VK_IMAGE_CREATE_SPARSE_BINDING_BIT | VK_IMAGE_CREATE_SPARSE_RESIDENCY_BIT;
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = tfmt;
    ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    ii.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    auto sparse_reqs = [&](VkImage img) {
        uint32_t n = 0;
        vk.GetImageSparseMemoryRequirements(c.dev, img, &n, nullptr);
        std::vector<VkSparseImageMemoryRequirements> v(n);
        if (n) vk.GetImageSparseMemoryRequirements(c.dev, img, &n, v.data());
        v.resize(n);
        for (const auto& q : v)
            if (q.formatProperties.aspectMask & VK_IMAGE_ASPECT_COLOR_BIT) return q;
        throw Fail("vkGetImageSparseMemoryRequirements reported no colour aspect (" + std::to_string(n) + " entries)");
    };
    uint32_t gw = 0, gh = 0;
    {
        ii.extent = {256, 256, 1};
        ii.mipLevels = 1;
        VkImage probe = VK_NULL_HANDLE;
        if (vk.CreateImage(c.dev, &ii, nullptr, &probe) != VK_SUCCESS) throw Skip("a sparse residency R8G8B8A8_UNORM image cannot be created");
        const VkSparseImageMemoryRequirements q = sparse_reqs(probe);
        vk.DestroyImage(c.dev, probe, nullptr);
        gw = q.formatProperties.imageGranularity.width;
        gh = q.formatProperties.imageGranularity.height;
    }
    if (!gw || !gh || gw > 1024 || gh > 1024) throw Fail("sparse granularity " + std::to_string(gw) + "x" + std::to_string(gh));
    const uint32_t TW = 2 * gw, TH = 2 * gh;
    uint32_t mips = 1;
    while ((std::max(TW, TH) >> mips) > 0) ++mips;
    ii.extent = {TW, TH, 1};
    ii.mipLevels = mips;
    VkImage timg = VK_NULL_HANDLE;
    VKCHK(vk.CreateImage(c.dev, &ii, nullptr, &timg));
    Ctx* cp = &c;
    auto tex = c.own(timg, [cp](VkImage h) { vk.DestroyImage(cp->dev, h, nullptr); });
    VkMemoryRequirements mr{};
    vk.GetImageMemoryRequirements(c.dev, tex, &mr);
    const VkSparseImageMemoryRequirements sq = sparse_reqs(tex);
    const VkDeviceSize page = mr.alignment;
    const VkDeviceSize block_bytes = 4ull * gw * gh;
    if (page < block_bytes || page % block_bytes) throw Fail("sparse block size " + std::to_string(block_bytes) + " vs alignment " + std::to_string(page));
    const bool has_tail = sq.imageMipTailFirstLod < mips && sq.imageMipTailSize > 0;
    const VkDeviceSize tail_pages = has_tail ? (sq.imageMipTailSize + page - 1) / page : 0;
    // pages 0..3: blocks (0 first sampled, 1 second, 2 the rebind target), then the tail (or the one page of the opaque bind below)
    const VkDeviceSize mem_pages = 4 + (tail_pages ? tail_pages : 1);
    int t = c.find_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    if (t < 0) t = c.find_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
    if (t < 0) t = c.find_type(mr.memoryTypeBits, 0, 0);
    if (t < 0) throw Fail("no memory type for the sparse image");
    auto ai = sinit<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
    ai.allocationSize = mem_pages * page;
    ai.memoryTypeIndex = static_cast<uint32_t>(t);
    VkDeviceMemory tm = VK_NULL_HANDLE;
    VKCHK(vk.AllocateMemory(c.dev, &ai, nullptr, &tm));
    auto tmem = c.own(tm, [cp](VkDeviceMemory h) { vk.FreeMemory(cp->dev, h, nullptr); });

    // The two sampled texels and their blocks.
    const uint32_t cx = (W / 2) % TW, cy = (H / 2) % TH;
    const uint32_t b1x = cx / gw, b1y = cy / gh;
    if (b1x == 0 && b1y == 0) throw Skip("both sampled texels fall in block (0,0) at this window size: use another --width / --height");
    Reporter::get().line("SPARSE_INFO scenario=%s granularity=%ux%u tex=%ux%u mips=%u page=%llu tail_first_lod=%u tail_size=%llu tail_offset=%llu "
                         "single_miptail=%d memory_type=%d sampled_blocks=0,0:%u,%u strict=%d buffer=%d",
                         name, gw, gh, TW, TH, mips, static_cast<unsigned long long>(page), sq.imageMipTailFirstLod,
                         static_cast<unsigned long long>(sq.imageMipTailSize), static_cast<unsigned long long>(sq.imageMipTailOffset),
                         (sq.formatProperties.flags & VK_SPARSE_IMAGE_FORMAT_SINGLE_MIPTAIL_BIT) ? 1 : 0, t, b1x, b1y,
                         c.props.sparseProperties.residencyNonResidentStrict ? 1 : 0, c.caps.sparse_buffer ? 1 : 0);

    auto block_bind = [&](uint32_t bx, uint32_t by, VkDeviceMemory m, VkDeviceSize off) {
        VkSparseImageMemoryBind b{};
        b.subresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};
        b.offset = {static_cast<int32_t>(bx * gw), static_cast<int32_t>(by * gh), 0};
        b.extent = {gw, gh, 1};
        b.memory = m;
        b.memoryOffset = off;
        return b;
    };
    auto sem = [&] { return c.semaphore(false); };
    // Staging: one block of each colour per upload (two blocks), plus the tail texel.
    Buf staging = c.buffer(2 * block_bytes + 256, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, Mem::Upload);  // slot 0: a block, 2 * block_bytes: the tail texel
    Buf tail_rb = c.buffer(256, VK_BUFFER_USAGE_TRANSFER_DST_BIT, Mem::Readback);
    auto fill_block = [&](uint32_t slot, const AfrRgb& rgb) {
        uint32_t* p = staging.u32() + slot * (block_bytes / 4);
        const uint32_t w = afr_texel_word(rgb, false);
        for (VkDeviceSize i = 0; i < block_bytes / 4; ++i) p[i] = w;
    };
    // Records the upload of one sampled block (generation gen; block 0 = (0,0), 1 = the second sampled one) through
    // vkCmdCopyBufferToImage, from UNDEFINED / SHADER_READ_ONLY to SHADER_READ_ONLY (mip 0).
    auto rec_upload = [&](VkCommandBuffer cb, uint32_t gen, VkImageLayout from, uint32_t which) {
        const uint32_t bx = which ? b1x : 0, by = which ? b1y : 0;
        fill_block(0, sparse_block_rgb(gen, bx, by));
        staging.flush();
        auto ib = sinit<VkImageMemoryBarrier>(VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER);
        ib.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
        ib.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        ib.oldLayout = from;
        ib.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        ib.srcQueueFamilyIndex = ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        ib.image = tex;
        ib.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vk.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &ib);
        VkBufferImageCopy rg{};
        rg.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        rg.imageOffset = {static_cast<int32_t>(bx * gw), static_cast<int32_t>(by * gh), 0};
        rg.imageExtent = {gw, gh, 1};
        vk.CmdCopyBufferToImage(cb, staging.b, tex, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rg);
        ib.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        ib.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        ib.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        ib.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        vk.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &ib);
    };
    // The other block's texels come through the MEMORY: a plain buffer bound to the page the block is bound to, filled with the
    // block's colour (a uniform 32-bit pattern, so the image's texel order in the page does not matter). Only a device that bound
    // the block to that page of its own memory shows the colour: the check of every device's binds, whatever the driver does with
    // unbound pages (lavapipe keeps them resident).
    auto alias_buf = [&](VkDeviceSize off) {
        auto bci = sinit<VkBufferCreateInfo>(VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO);
        bci.size = page;
        bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        VkBuffer b = VK_NULL_HANDLE;
        VKCHK(vk.CreateBuffer(c.dev, &bci, nullptr, &b));
        auto r = c.own(b, [cp](VkBuffer h) { vk.DestroyBuffer(cp->dev, h, nullptr); });
        VkMemoryRequirements br{};
        vk.GetBufferMemoryRequirements(c.dev, r, &br);
        if (!((br.memoryTypeBits >> t) & 1u) || off % br.alignment) throw Skip("a buffer cannot alias the sparse image's memory type here");
        VKCHK(vk.BindBufferMemory(c.dev, r, tmem, off));
        return r;
    };
    auto alias0 = alias_buf(0), alias2 = alias_buf(2 * page);
    auto rec_alias_fill = [&](VkCommandBuffer cb, VkBuffer b, const AfrRgb& rgb) {
        c.mem_barrier(cb);
        vk.CmdFillBuffer(cb, b, 0, page, afr_texel_word(rgb, false));
        c.mem_barrier(cb);
    };

    // ---- initial binds: block (0,0) -> page 0, the second sampled block -> page 1, the mip tail -> pages 4.. ----
    set_stage("%s: initial binds", name);
    std::vector<VkSparseImageMemoryBind> ib0;
    ib0.push_back(block_bind(0, 0, tmem, 0));
    ib0.push_back(block_bind(b1x, b1y, tmem, page));
    VkSparseImageMemoryBindInfo ibi{tex, static_cast<uint32_t>(ib0.size()), ib0.data()};
    VkSparseMemoryBind tail{};
    tail.resourceOffset = sq.imageMipTailOffset;
    tail.size = sq.imageMipTailSize;
    tail.memory = tmem;
    tail.memoryOffset = 4 * page;
    if (!has_tail && mr.size >= 4 * page && mr.size % page == 0) {
        // No mip tail (lavapipe): the opaque path is still exercised, on the image's last page of its opaque address range (a level
        // the frames never read). vkd3d-proton binds the mip tail this way.
        tail.resourceOffset = mr.size - page;
        tail.size = page;
    }
    const bool opaque = has_tail || tail.size != 0;
    VkSparseImageOpaqueMemoryBindInfo obi{tex, 1, &tail};
    auto s_init = sem();
    sparse_bind(c, {VK_NULL_HANDLE, s_init, VK_NULL_HANDLE}, &ibi, opaque ? &obi : nullptr, nullptr);
    Reporter::get().line("SPARSE_BIND scenario=%s image_binds=%zu opaque=%s", name, ib0.size(), has_tail ? "mip_tail" : opaque ? "last_page" : "none");
    {  // the upload waits for the bind on the GPU (no host wait between them); the tail's first level gets a texel and is read back
        VkCommandBuffer cb = c.alloc_cb(c.Q());
        c.begin(cb);
        rec_upload(cb, 0, VK_IMAGE_LAYOUT_UNDEFINED, 1);           // the second block: uploaded into its bound page
        rec_alias_fill(cb, alias0, sparse_block_rgb(0, 0, 0));    // block (0,0): its page 0 filled through the aliasing buffer
        c.end(cb);
        submit_after_bind(c, cb, s_init, "sparse upload");
    }
    uint32_t tail_word = 0;
    if (has_tail) {
        const uint32_t lod = sq.imageMipTailFirstLod;
        const uint32_t tw = std::max(1u, TW >> lod), th = std::max(1u, TH >> lod);
        const uint32_t want = afr_texel_word(sparse_block_rgb(7, 3, 3), false);
        uint32_t* p = staging.u32() + (2 * block_bytes) / 4;
        p[0] = want;
        staging.flush();
        VkCommandBuffer cb = c.alloc_cb(c.Q());
        c.begin(cb);
        auto b = sinit<VkImageMemoryBarrier>(VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER);
        b.srcAccessMask = 0;
        b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = tex;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, lod, 1, 0, 1};
        vk.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
        VkBufferImageCopy up{};
        up.bufferOffset = 2 * block_bytes;
        up.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, lod, 0, 1};
        up.imageOffset = {static_cast<int32_t>(tw - 1), static_cast<int32_t>(th - 1), 0};
        up.imageExtent = {1, 1, 1};
        vk.CmdCopyBufferToImage(cb, staging.b, tex, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &up);
        b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        vk.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
        up.bufferOffset = 0;
        vk.CmdCopyImageToBuffer(cb, tex, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, tail_rb.b, 1, &up);
        rec_host_barrier(cb);
        c.end(cb);
        submit_after_bind(c, cb, VK_NULL_HANDLE, "sparse mip tail");
        tail_rb.invalidate();
        tail_word = tail_rb.u32()[0];
        Reporter::get().line("SPARSE_CHECK scenario=%s what=mip_tail lod=%u expected=%08x got=%08x result=%s", name, lod, want, tail_word,
                             tail_word == want ? "ok" : "MISMATCH");
        if (tail_word != want) throw Fail("sparse mip tail: expected " + hex32(want) + " got " + hex32(tail_word));
    }

    // ---- the sparse buffer: pages 0 and 2 of four bound, filled, read back; then page 2 unbound ----
    if (c.caps.sparse_buffer) {
        set_stage("%s: sparse buffer", name);
        auto bci = sinit<VkBufferCreateInfo>(VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO);
        bci.flags = VK_BUFFER_CREATE_SPARSE_BINDING_BIT | VK_BUFFER_CREATE_SPARSE_RESIDENCY_BIT;
        bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        bci.size = 65536;  // grown below to four pages of the buffer's alignment
        VkBuffer probe = VK_NULL_HANDLE;
        VKCHK(vk.CreateBuffer(c.dev, &bci, nullptr, &probe));
        VkMemoryRequirements br{};
        vk.GetBufferMemoryRequirements(c.dev, probe, &br);
        vk.DestroyBuffer(c.dev, probe, nullptr);
        const VkDeviceSize bp = br.alignment;
        bci.size = 4 * bp;
        VkBuffer sb = VK_NULL_HANDLE;
        VKCHK(vk.CreateBuffer(c.dev, &bci, nullptr, &sb));
        auto sbuf = c.own(sb, [cp](VkBuffer h) { vk.DestroyBuffer(cp->dev, h, nullptr); });
        vk.GetBufferMemoryRequirements(c.dev, sbuf, &br);
        int bt = c.find_type(br.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
        if (bt < 0) bt = c.find_type(br.memoryTypeBits, 0, 0);
        if (bt < 0) throw Fail("no memory type for the sparse buffer");
        auto bai = sinit<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
        bai.allocationSize = 2 * bp;
        bai.memoryTypeIndex = static_cast<uint32_t>(bt);
        VkDeviceMemory bm = VK_NULL_HANDLE;
        VKCHK(vk.AllocateMemory(c.dev, &bai, nullptr, &bm));
        auto bmem = c.own(bm, [cp](VkDeviceMemory h) { vk.FreeMemory(cp->dev, h, nullptr); });
        VkSparseMemoryBind mb[2]{};
        mb[0] = {0, bp, bmem, 0, 0};
        mb[1] = {2 * bp, bp, bmem, bp, 0};
        VkSparseBufferMemoryBindInfo bbi{sbuf, 2, mb};
        auto s_buf = sem();
        sparse_bind(c, {VK_NULL_HANDLE, s_buf, VK_NULL_HANDLE}, nullptr, nullptr, &bbi);
        Buf brb = c.buffer(16, VK_BUFFER_USAGE_TRANSFER_DST_BIT, Mem::Readback);
        VkCommandBuffer cb = c.alloc_cb(c.Q());
        c.begin(cb);
        vk.CmdFillBuffer(cb, sbuf, 0, bp, 0x11223344u);
        vk.CmdFillBuffer(cb, sbuf, 2 * bp, bp, 0x55667788u);
        c.mem_barrier(cb);
        const VkBufferCopy cp2[2] = {{bp - 4, 0, 4}, {2 * bp + 8, 4, 4}};
        vk.CmdCopyBuffer(cb, sbuf, brb.b, 2, cp2);
        rec_host_barrier(cb);
        c.end(cb);
        submit_after_bind(c, cb, s_buf, "sparse buffer");
        brb.invalidate();
        const uint32_t g0 = brb.u32()[0], g2 = brb.u32()[1];
        const bool ok = g0 == 0x11223344u && g2 == 0x55667788u;
        Reporter::get().line("SPARSE_CHECK scenario=%s what=buffer page=%llu got=%08x,%08x expected=11223344,55667788 result=%s", name,
                             static_cast<unsigned long long>(bp), g0, g2, ok ? "ok" : "MISMATCH");
        if (!ok) throw Fail("sparse buffer: got " + hex32(g0) + "," + hex32(g2));
        VkSparseMemoryBind ub{2 * bp, bp, VK_NULL_HANDLE, 0, 0};  // unbind page 2 (the buffer stays usable through page 0)
        VkSparseBufferMemoryBindInfo ubi{sbuf, 1, &ub};
        auto uf = c.fence(false);
        sparse_bind(c, {VK_NULL_HANDLE, VK_NULL_HANDLE, uf}, nullptr, nullptr, &ubi);
        c.wait_fence(uf, "sparse buffer unbind");
    }

    // ---- frames ----
    VkImageView view = VK_NULL_HANDLE;
    {
        auto vi = sinit<VkImageViewCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO);
        vi.image = tex;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = tfmt;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VKCHK(vk.CreateImageView(c.dev, &vi, nullptr, &view));
    }
    auto tview = c.own(view, [cp](VkImageView h) { vk.DestroyImageView(cp->dev, h, nullptr); });
    Pipe pipe = make_pipe(c, fmt, VK_NULL_HANDLE, true, false);
    auto smp = c.sampler(VK_FILTER_NEAREST);
    auto dpool = c.desc_pool(1, {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1}});
    VkDescriptorSet set = c.alloc_set(dpool, pipe.dsl);
    {
        const VkDescriptorImageInfo di{smp, tview, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        auto w = sinit<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
        w.dstSet = set;
        w.dstBinding = 0;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        w.pImageInfo = &di;
        vk.UpdateDescriptorSets(c.dev, 1, &w, 0, nullptr);
    }
    std::vector<Buf> rb(depth);
    if (readback)
        for (Buf& b : rb) b = c.buffer(16, VK_BUFFER_USAGE_TRANSFER_DST_BIT, Mem::Readback);
    const float keep[4] = {0, 0, 0, 1};
    const float black[4] = {0, 0, 0, 1};
    const uint32_t R = c.opt.frames / 2;
    Res<VkSemaphore> s_unbind, s_rebind;
    MismatchLog m(32);
    FrameTally tally;
    std::vector<uint32_t> e0(c.opt.frames), ec(c.opt.frames);
    Loop loop(c, sw, depth);
    loop.run(
        name,
        [&](uint32_t k, uint32_t si, uint32_t idx, VkCommandBuffer cb) {
            if (k == R && R > 0) {
                // Rebinding: every earlier frame must be done with the pages before they move (the application's own rule).
                VKCHK(vk.QueueWaitIdle(c.Q().q));
                s_unbind = sem();
                s_rebind = sem();
                VkSparseImageMemoryBind un = block_bind(b1x, b1y, VK_NULL_HANDLE, 0);  // unbind (memory VK_NULL_HANDLE)
                VkSparseImageMemoryBindInfo u{tex, 1, &un};
                sparse_bind(c, {VK_NULL_HANDLE, s_unbind, VK_NULL_HANDLE}, &u, nullptr, nullptr);
                VkSparseImageMemoryBind re = block_bind(b1x, b1y, tmem, 2 * page);  // rebind to page 2, after the unbind
                VkSparseImageMemoryBindInfo r{tex, 1, &re};
                sparse_bind(c, {s_unbind, s_rebind, VK_NULL_HANDLE}, &r, nullptr, nullptr);
                VkCommandBuffer ucb = c.alloc_cb(c.Q());
                c.begin(ucb);
                rec_upload(ucb, 1, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0);  // block (0,0): uploaded into its bound page 0
                rec_alias_fill(ucb, alias2, sparse_block_rgb(1, b1x, b1y));     // the rebound block: page 2 filled through memory
                c.end(ucb);
                submit_after_bind(c, ucb, s_rebind, "sparse rebind upload");
                Reporter::get().line("SPARSE_REBIND scenario=%s frame=%u block=%u,%u page=2", name, k, b1x, b1y);
            }
            const uint32_t gen = (k >= R && R > 0) ? 1u : 0u;
            const AfrRgb p0 = sparse_block_rgb(gen, 0, 0), pc = sparse_block_rgb(gen, b1x, b1y);
            e0[k] = afr_texel_word(p0, bgra);
            ec[k] = afr_texel_word(pc, bgra);
            print_expect(name, k, p0, pc, bgra);
            const VkImage sci = sw.image(idx);
            c.transition(cb, sci, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
            begin_dyn(cb, sw.view(idx), W, H, VK_ATTACHMENT_LOAD_OP_CLEAR, black);
            rec_draw(cb, pipe, W, H, Rect{0, 0, 1, 1}, keep, set);
            rec_draw(cb, pipe, W, H, Rect{static_cast<int>(W / 2), static_cast<int>(H / 2), static_cast<int>(W / 2) + 1, static_cast<int>(H / 2) + 1}, keep, set);
            vk.CmdEndRendering(cb);
            VkImageLayout last = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            if (readback) {
                c.transition(cb, sci, last, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                rec_px_copy(cb, sci, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb[si].b, W, H);
                last = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            }
            c.transition(cb, sci, last, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
        },
        [&](uint32_t frame, uint32_t si) {
            if (!readback) return;
            rb[si].invalidate();
            const std::string f = "frame " + std::to_string(frame);
            const bool a = check_texel(m, f + " px0", e0[frame], rb[si].u32()[0], 0);
            const bool b = check_texel(m, f + " pxc", ec[frame], rb[si].u32()[1], 0);
            tally.record(frame, a && b);
        });
    VKCHK(vk.QueueWaitIdle(c.Q().q));
    finish(c, name, tally, m, readback);
}

}  // namespace

void sc_afr_dep_accum(Ctx& c) { run_accum(c, "afr_dep_accum", false); }
void sc_afr_dep_pingpong(Ctx& c) { run_pingpong(c); }
void sc_afr_dep_bindless(Ctx& c) { run_bindless(c); }
void sc_afr_dep_sampled(Ctx& c) { run_sampled(c); }
void sc_afr_dep_accum_rp(Ctx& c) { run_accum(c, "afr_dep_accum_rp", true); }
void sc_afr_dep_mixed(Ctx& c) { run_mixed(c); }
void sc_afr_dep_static(Ctx& c) { run_static(c); }
void sc_afr_dep_rtkeep(Ctx& c) { run_rtkeep(c); }
void sc_afr_dep_occlusion(Ctx& c) { run_occlusion(c, "afr_dep_occlusion", false); }
void sc_afr_dep_occlusion_copy(Ctx& c) { run_occlusion(c, "afr_dep_occlusion_copy", true); }
void sc_afr_dep_readback(Ctx& c) { run_readback(c); }
void sc_afr_dep_timestamps(Ctx& c) { run_timestamps(c); }
void sc_afr_bufstate(Ctx& c) { run_bufstate(c); }
void sc_dep_history(Ctx& c) { run_dep_history(c); }
void sc_sparse(Ctx& c) { run_sparse(c); }

}  // namespace smoke
