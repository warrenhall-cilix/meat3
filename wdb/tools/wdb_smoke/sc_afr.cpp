// Scenarios: afr_clear, afr_draw, afr_inflight, afr_fullsize, the Stage 2b xfer-variant ones afr_mixed, afr_layout,
// afr_layout_rp, afr_secondary, and the Stage 2b deferred-present ones afr_deep, afr_recreate, afr_idle, afr_acquire, afr_late
// (docs/stage2b/P1-present-thread.md section 14.2) (windowed only, explicit only). afr_fullsize is afr_draw at 2560x1440 (or
// --width / --height; the surface decides in the end) for 300 frames, and prints "AFR_FULLSIZE extent=<w>x<h>
// bytes_per_frame=<n> frames=<n>". Each frame k is one present with a colour that is
// a pure function of k (smoke_logic.h afr_clear_rgb), and a machine-readable line per frame for scripts/test-afr-lavapipe.sh:
//   AFR_FORMAT scenario=<n> format=<name> order=<bgra|rgba> srgb=<0|1> extent=<w>x<h> inflight=<n>
//   AFR_EXPECT scenario=<n> frame=<k> px0=<8 hex> pxc=<8 hex>
// px0 / pxc are the first texel and the texel at (w/2, h/2) as four bytes in memory order. The frame number k counts this
// application's presents from 0, one present per frame, which is the layer's present counter for such an application.
// Supported surface formats: B8G8R8A8_UNORM / _SRGB and R8G8B8A8_UNORM / _SRGB (clear values are linear: an SRGB target
// stores the encoded byte); any other surface format skips the scenario.
//
// Self-check: unless the layer is in AFR mode (where the image on A is not the frame's image until the handover), the
// frame's own command buffer copies texel (0,0) and the centre texel to a host buffer and the scenario compares them with
// the expected bytes, so the colour arithmetic is proven independently of the layer.
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <memory>

#include "common/config.h"
#include "common/process_filter.h"
#include "layer/mode.h"
#include "scenarios.h"

namespace smoke {

namespace {

uint64_t now_ns() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

// The layer's own decision, re-derived: the loader loads it (WDB_ENABLE=1, no WDB_DISABLE=1, both environment only), its
// process filter keeps it active, and WDB_MODE is afr as the layer reads it (the environment, else the WDB_CONFIG file: a
// game started the way meat3 starts it has WDB_MODE and WDB_PROCESS only in the file). Wrongly true would switch the
// self-check off while nothing is under test, so every way the layer stays out counts.
bool afr_layer_active() {
    const char* en = std::getenv("WDB_ENABLE");
    const char* dis = std::getenv("WDB_DISABLE");
    if (!en || std::strcmp(en, "1") != 0 || (dis && std::strcmp(dis, "1") == 0)) return false;
    const wdb::Config cfg = wdb::Config::from_process();
    // Pair mode (WDB_AFR_BACKEND=pair, pairmode/PAIR-MODE-DESIGN.md 8.3): the readback is a single-card host-visible write there and
    // the presented image is the drawing card's own, so the scenario's self-check stays on.
    std::string backend = cfg.get_string("WDB_AFR_BACKEND");
    for (char& ch : backend) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    if (backend == "pair") return false;
    return wdb::evaluate_filter_self(cfg.get_list("WDB_PROCESS")).active &&
           wdb::parse_mode(cfg.get_string("WDB_MODE")) == wdb::Mode::Afr;
}

const char* fmt_name(VkFormat f) {
    switch (f) {
        case VK_FORMAT_B8G8R8A8_UNORM: return "B8G8R8A8_UNORM";
        case VK_FORMAT_B8G8R8A8_SRGB: return "B8G8R8A8_SRGB";
        case VK_FORMAT_R8G8B8A8_UNORM: return "R8G8B8A8_UNORM";
        case VK_FORMAT_R8G8B8A8_SRGB: return "R8G8B8A8_SRGB";
        default: return "other";
    }
}

class AfrSwap {
public:
    // `min_caps`: minImageCount = the surface's minimum (else minimum + 1). `old`: the swapchain this one replaces.
    // `pm_default`: the present mode when --present-mode is not given (afr_gpuload: immediate); FIFO when the surface lacks it.
    AfrSwap(Ctx& c, VkImageUsageFlags want_usage, VkImageUsageFlags optional_usage, bool min_caps = false, VkSwapchainKHR old = VK_NULL_HANDLE,
            const char* pm_default = "fifo")
        : c_(c) {
        if (!c.caps.swapchain) throw Skip("VK_KHR_swapchain not available on this device");
        VkSurfaceKHR surf = c.make_surface();
        VkSurfaceCapabilitiesKHR caps{};
        VKCHK(vk.GetPhysicalDeviceSurfaceCapabilitiesKHR(c.pd, surf, &caps));
        uint32_t nf = 0;
        VKCHK(vk.GetPhysicalDeviceSurfaceFormatsKHR(c.pd, surf, &nf, nullptr));
        std::vector<VkSurfaceFormatKHR> fmts(nf);
        VKCHK(vk.GetPhysicalDeviceSurfaceFormatsKHR(c.pd, surf, &nf, fmts.data()));
        const bool srgb = c.opt.surface_format == "srgb";
        bool found = false;
        VkSurfaceFormatKHR sf{};
        for (const auto& f : fmts) {
            const bool ok = srgb ? (f.format == VK_FORMAT_B8G8R8A8_SRGB || f.format == VK_FORMAT_R8G8B8A8_SRGB)
                                 : (f.format == VK_FORMAT_B8G8R8A8_UNORM || f.format == VK_FORMAT_R8G8B8A8_UNORM);
            if (ok && f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
                sf = f;
                found = true;
                break;
            }
        }
        if (!found) {
            throw Skip(std::string("the surface offers no ") + (srgb ? "B8G8R8A8_SRGB / R8G8B8A8_SRGB" : "B8G8R8A8_UNORM / R8G8B8A8_UNORM") +
                       " format with SRGB_NONLINEAR (the afr scenarios support those four formats only)");
        }
        fmt_ = sf.format;
        srgb_ = srgb;
        bgra_ = fmt_ == VK_FORMAT_B8G8R8A8_UNORM || fmt_ == VK_FORMAT_B8G8R8A8_SRGB;
        if ((caps.supportedUsageFlags & want_usage) != want_usage) throw Skip("the swapchain cannot be created with the usage this scenario needs");
        usage_ = want_usage | (optional_usage & caps.supportedUsageFlags);
        ext_ = caps.currentExtent;
        if (ext_.width == 0xFFFFFFFFu) {
            ext_.width = std::min(std::max(c.opt.width, caps.minImageExtent.width), caps.maxImageExtent.width);
            ext_.height = std::min(std::max(c.opt.height, caps.minImageExtent.height), caps.maxImageExtent.height);
        }
        uint32_t count = caps.minImageCount + (min_caps ? 0 : 1);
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
        const std::string want_pm = c.opt.present_mode.empty() ? pm_default : c.opt.present_mode;
        const VkPresentModeKHR want_mode = want_pm == "immediate" ? VK_PRESENT_MODE_IMMEDIATE_KHR
                                           : want_pm == "mailbox" ? VK_PRESENT_MODE_MAILBOX_KHR
                                                                  : VK_PRESENT_MODE_FIFO_KHR;
        uint32_t npm = 0;
        VKCHK(vk.GetPhysicalDeviceSurfacePresentModesKHR(c.pd, surf, &npm, nullptr));
        std::vector<VkPresentModeKHR> pms(npm);
        VKCHK(vk.GetPhysicalDeviceSurfacePresentModesKHR(c.pd, surf, &npm, pms.data()));
        pm_ = VK_PRESENT_MODE_FIFO_KHR;
        for (VkPresentModeKHR m : pms)
            if (m == want_mode) pm_ = m;
        ci.presentMode = pm_;
        ci.clipped = VK_TRUE;
        ci.oldSwapchain = old;
        surf_ = surf;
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
    // The last present still waits on a done_ semaphore, so the queue drains before anything is destroyed (as Swap in sc_bda_present.cpp).
    ~AfrSwap() {
        if (c_.poisoned) return;
        if (wait_idle_) vk.QueueWaitIdle(c_.Q().q);
        views_.clear();
        if (sc_) vk.DestroySwapchainKHR(c_.dev, sc_, nullptr);
    }
    // Destroys the swapchain now, without vkQueueWaitIdle first (afr_recreate: the layer must drain its own deferred
    // presents). The caller waited for its frames' fences; the present semaphores live until the object goes.
    void destroy_now() {
        views_.clear();
        if (sc_) vk.DestroySwapchainKHR(c_.dev, sc_, nullptr);
        sc_ = VK_NULL_HANDLE;
        wait_idle_ = false;
    }
    AfrSwap(const AfrSwap&) = delete;
    AfrSwap& operator=(const AfrSwap&) = delete;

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
    // One acquire with `timeout`, its result returned (afr_acquire / afr_late).
    VkResult try_acquire(VkSemaphore sem, uint64_t timeout, uint32_t* idx) { return vk.AcquireNextImageKHR(c_.dev, sc_, timeout, sem, VK_NULL_HANDLE, idx); }
    VkResult try_present(uint32_t idx) {
        VkSemaphore ws = done_[idx];
        VkSwapchainKHR sc = sc_;
        auto pi = sinit<VkPresentInfoKHR>(VK_STRUCTURE_TYPE_PRESENT_INFO_KHR);
        pi.waitSemaphoreCount = 1;
        pi.pWaitSemaphores = &ws;
        pi.swapchainCount = 1;
        pi.pSwapchains = &sc;
        pi.pImageIndices = &idx;
        VkPairTestFrameWDB fr{};
        pi.pNext = c_.pair_chain(pi.pNext, &fr);
        return vk.QueuePresentKHR(c_.Q().q, &pi);
    }
    VkSwapchainKHR handle() const { return sc_; }
    void present(uint32_t idx) {
        VkSemaphore ws = done_[idx];
        VkSwapchainKHR sc = sc_;
        auto pi = sinit<VkPresentInfoKHR>(VK_STRUCTURE_TYPE_PRESENT_INFO_KHR);
        pi.waitSemaphoreCount = 1;
        pi.pWaitSemaphores = &ws;
        pi.swapchainCount = 1;
        pi.pSwapchains = &sc;
        pi.pImageIndices = &idx;
        VkPairTestFrameWDB fr{};
        pi.pNext = c_.pair_chain(pi.pNext, &fr);
        const VkResult r = vk.QueuePresentKHR(c_.Q().q, &pi);
        if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) throw VkError(r, "vkQueuePresentKHR");
    }

    VkImage image(uint32_t i) const { return images_[i]; }
    uint32_t image_count() const { return static_cast<uint32_t>(images_.size()); }
    VkImageView view(uint32_t i) const { return views_.at(i); }
    VkSemaphore done(uint32_t i) const { return done_[i]; }
    VkFormat format() const { return fmt_; }
    VkExtent2D extent() const { return ext_; }
    VkImageUsageFlags usage() const { return usage_; }
    bool srgb() const { return srgb_; }
    bool bgra() const { return bgra_; }
    const char* present_mode_name() const {
        return pm_ == VK_PRESENT_MODE_IMMEDIATE_KHR ? "immediate" : pm_ == VK_PRESENT_MODE_MAILBOX_KHR ? "mailbox" : "fifo";
    }

private:
    Ctx& c_;
    VkSwapchainKHR sc_ = VK_NULL_HANDLE;
    VkSurfaceKHR surf_ = VK_NULL_HANDLE;
    bool wait_idle_ = true;
    VkFormat fmt_ = VK_FORMAT_UNDEFINED;
    bool srgb_ = false, bgra_ = false;
    VkImageUsageFlags usage_ = 0;
    VkExtent2D ext_{};
    VkPresentModeKHR pm_ = VK_PRESENT_MODE_FIFO_KHR;
    std::vector<VkImage> images_;
    std::vector<Res<VkSemaphore>> done_;
    std::vector<Res<VkImageView>> views_;
};

struct Slot {
    Res<VkSemaphore> acquire;
    Res<VkFence> fence;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    Buf rb;  // texel (0,0) at word 0, centre texel at word 1 (self-check only)
    bool pending = false;
    uint32_t frame = 0;
    uint32_t exp0 = 0, expc = 0;
};

// What a scenario does besides one acquire / record / submit / present per frame.
// GpuLoad (afr_gpuload): a full-screen pass of smoke_load.frag (--gpu-load iterations per pixel) under the quad, the swapchain in
// --present-mode (default immediate), and the application's present-to-present intervals reported (AFR_GPULOAD).
enum class AfrMode { Plain, Recreate, Idle, Acquire, Late, GpuLoad };

// `draw`: dynamic rendering into the swapchain image view (clear + a centred quad) instead of vkCmdClearColorImage.
// `depth`: frames in flight; the host waits for the fence of frame k - depth before it reuses that frame's resources.
// `min_caps`: the swapchain asks for the surface's minimum image count (afr_deep).
// `fullsize`: afr_fullsize (300 frames unless --frames is given).
void run_afr(Ctx& c, const char* name, bool draw, uint32_t depth, AfrMode mode = AfrMode::Plain, bool min_caps = false, bool fullsize = false) {
    const uint32_t nframes = fullsize && !c.opt.frames_given ? 300u : c.opt.frames;
    if (!c.opt.windowed) throw Skip("windowed only (run with --windowed)");
    c.pair_frame = 0;  // WDB_SMOKE_PAIR_FRAMES: this loop states its frame ids
    c.pair_frames = true;
    if (draw && !c.caps.dynrender) throw Skip("dynamic rendering not supported (needs Vulkan 1.3 or VK_KHR_dynamic_rendering)");
    set_stage("%s: swapchain", name);
    const bool check = !afr_layer_active();
    const VkImageUsageFlags want = draw ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    const VkImageUsageFlags optional = check ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0;
    const char* pm_default = mode == AfrMode::GpuLoad ? "immediate" : "fifo";
    std::unique_ptr<AfrSwap> swp = std::make_unique<AfrSwap>(c, want, optional, min_caps, VK_NULL_HANDLE, pm_default);
    std::unique_ptr<AfrSwap> old;  // afr_recreate: the replaced swapchain, destroyed after the first present on the new one
    std::vector<std::unique_ptr<AfrSwap>> retired;  // destroyed early, freed at the end (their semaphores)
    const AfrSwap& sw = *swp;
    const bool readback = check && (sw.usage() & VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    const VkFormat fmt = sw.format();
    const uint32_t W = sw.extent().width, H = sw.extent().height;
    const bool bgra = sw.bgra(), srgb = sw.srgb();
    Reporter::get().line("AFR_FORMAT scenario=%s format=%s order=%s srgb=%d extent=%ux%u inflight=%u", name, fmt_name(fmt), bgra ? "bgra" : "rgba",
                         srgb ? 1 : 0, W, H, depth);
    c.report_extent(name, sw.extent());
    if (fullsize) {
        // For the kit: megabytes per handover = bytes per frame / 2^20 (the layer's AFR_STATS handover_us percentiles give the time).
        Reporter::get().line("AFR_FULLSIZE extent=%ux%u bytes_per_frame=%llu frames=%u", W, H,
                             static_cast<unsigned long long>(W) * H * 4ull, nframes);
    }
    Reporter::get().line("%s: self-check=%s", name, readback ? "on" : (check ? "off (no TRANSFER_SRC)" : "off (WDB_MODE=afr)"));

    RectPipe pipe, load, cpipe;
    if (draw) pipe = make_rect_pipe(c, fmt, VK_NULL_HANDLE);
    // --content (ruling 58): the frame is test content (smoke_content.frag), UNORM only (each byte written exactly).
    const uint32_t content = draw ? c.opt.content : 0u;
    if (content) {
        if (srgb) throw Skip("--content needs a UNORM swapchain");
        const Spv cf = spv_content_frag();
        cpipe = make_rect_pipe(c, fmt, VK_NULL_HANDLE, &cf);
        Reporter::get().line("%s: content=%s", name, content == 1 ? "noise" : content == 2 ? "gradient" : "scene");
    }
    const bool gpuload = mode == AfrMode::GpuLoad;
    if (gpuload) {
        const Spv lf = spv_load_frag();
        load = make_rect_pipe(c, fmt, VK_NULL_HANDLE, &lf);
        Reporter::get().line("%s: present_mode=%s gpu_load_a=%u gpu_load_b=%u calibrate_ms=%.1f in_flight=%u", name, sw.present_mode_name(),
                             c.opt.gpu_load_a, c.opt.gpu_load_b, c.opt.calibrate_ms, depth);
    }
    // afr_gpuload: the shader cost of frame k depends on the device that owns it under the layer's frame pattern (B's frames stay
    // full size). With --calibrate the first kCalFrames frames are fenced one at a time in four phases of kPhase frames and pick
    // the loads (phase 0: 64 iterations; 1: scaled to the target; 2: the linear fit of 0 and 1; 3: verification); the measured
    // run follows. The expected pixels do not depend on the load (the load pass writes the clear colour again).
    const char* pat_env = std::getenv("WDB_AFR_PATTERN");
    const std::string pattern = pat_env ? pat_env : "ab";
    auto owner_b = [&](uint32_t k) { return !check && afr_owner_is_b(pattern, k); };
    uint32_t gl[2] = {c.opt.gpu_load_a, c.opt.gpu_load_b};
    const bool calib = gpuload && c.opt.calibrate_ms > 0;
    constexpr uint32_t kPhase = 16, kWarm = 3;
    const uint32_t ncal = calib ? 4 * kPhase : 0;
    const uint32_t total = nframes + ncal;
    std::vector<double> cal_t[2][4];  // [owner][phase] fenced frame times (ms)
    uint32_t cal_l[2][4] = {};        // [owner][phase] the load used
    double svc_ms[2] = {0, 0};        // the verification phase's medians
    if (calib) gl[0] = gl[1] = 64;
    std::vector<uint64_t> submit_ns(depth, 0);
    uint64_t polls = 0, polls_below = 0;  // --poll-counter
    std::vector<uint64_t> app_ft;  // afr_gpuload: present-to-present intervals of the application (ns)
    app_ft.reserve(nframes);
    uint64_t prev_present = 0;
    const Rect quad{static_cast<int>(W / 4), static_cast<int>(H / 4), static_cast<int>(3 * W / 4), static_cast<int>(3 * H / 4)};

    std::vector<Slot> slots(depth);
    for (Slot& s : slots) {
        s.acquire = c.semaphore(false);
        s.fence = c.fence(false);
        if (readback) s.rb = c.buffer(16, VK_BUFFER_USAGE_TRANSFER_DST_BIT, Mem::Readback);
    }

    // --token (P8 token site): the frame-end timeline, value k + 1 after frame k's work, in an empty batch before the present.
    const bool token = c.opt.token && c.caps.timeline;
    Res<VkSemaphore> tl;
    if (token) {
        tl = c.semaphore(true, 0);
        Reporter::get().line("AFR_TOKEN scenario=%s depth=%u", name, depth);
    } else if (c.opt.token) {
        Reporter::get().line("AFR_TOKEN scenario=%s off (no timeline semaphores)", name);
    }

    MismatchLog m;
    auto retire = [&](Slot& s) {
        if (!s.pending) return;
        c.wait_fence(s.fence, "afr frame");
        VKCHK(vk.ResetFences(c.dev, 1, s.fence.ptr()));
        vk.FreeCommandBuffers(c.dev, c.Q().pool, 1, &s.cb);
        s.cb = VK_NULL_HANDLE;
        s.pending = false;
        if (readback) {
            s.rb.invalidate();
            m.check("frame " + std::to_string(s.frame) + " px0 (memory-order bytes as a little-endian word)", s.exp0, s.rb.u32()[0]);
            m.check("frame " + std::to_string(s.frame) + " pxc", s.expc, s.rb.u32()[1]);
        }
    };

    auto recreate = [&](bool with_old) {
        std::unique_ptr<AfrSwap> next = std::make_unique<AfrSwap>(c, want, optional, min_caps, with_old ? swp->handle() : VK_NULL_HANDLE);
        if (next->format() != fmt || next->extent().width != W || next->extent().height != H)
            throw std::runtime_error("the recreated swapchain differs in format or extent");
        old = std::move(swp);
        swp = std::move(next);
    };
    const uint64_t kMs = 1000ull * 1000;
    for (uint32_t k = 0; k < total; ++k) {
        c.pair_frame = k;  // WDB_SMOKE_PAIR_FRAMES
        if ((k & 15) == 0) set_stage("%s: frame %u / %u", name, k, total);
        if (calib && k < ncal && k % kPhase == 0) {
            const uint32_t ph = k / kPhase;
            for (int o = 0; o < 2; ++o) {
                const double prev = ph ? median_ms(cal_t[o][ph - 1]) : 0.0;
                if (ph == 1) gl[o] = calib_load(prev, cal_l[o][0], prev, cal_l[o][0], c.opt.calibrate_ms);
                if (ph == 2) gl[o] = calib_load(median_ms(cal_t[o][0]), cal_l[o][0], prev, cal_l[o][1], c.opt.calibrate_ms);
                cal_l[o][ph] = gl[o];
            }
        }
        if (calib && k == ncal) {
            for (int o = 0; o < 2; ++o) {
                const double t3 = median_ms(cal_t[o][3]);
                svc_ms[o] = t3;
                if (t3 > 0 && std::fabs(t3 / c.opt.calibrate_ms - 1.0) > 0.1) gl[o] = calib_load(t3, cal_l[o][3], t3, cal_l[o][3], c.opt.calibrate_ms);
            }
            if (cal_t[1][3].empty()) {  // no B frames (no layer, or pattern a): B's load follows A's
                gl[1] = gl[0];
                svc_ms[1] = svc_ms[0];
            }
            Reporter::get().line("AFR_GPULOAD_CAL target_ms=%.2f load_a=%u,%u,%u,%u load_b=%u,%u,%u,%u t_a_ms=%.3f,%.3f,%.3f,%.3f "
                                 "t_b_ms=%.3f,%.3f,%.3f,%.3f chosen_a=%u chosen_b=%u",
                                 c.opt.calibrate_ms, cal_l[0][0], cal_l[0][1], cal_l[0][2], cal_l[0][3], cal_l[1][0], cal_l[1][1], cal_l[1][2],
                                 cal_l[1][3], median_ms(cal_t[0][0]), median_ms(cal_t[0][1]), median_ms(cal_t[0][2]), median_ms(cal_t[0][3]),
                                 median_ms(cal_t[1][0]), median_ms(cal_t[1][1]), median_ms(cal_t[1][2]), median_ms(cal_t[1][3]), gl[0], gl[1]);
        }
        Slot& s = slots[k % depth];
        // --token: the top of the frame waits for frame k - depth to finish on the timeline (its fence is then signalled too).
        if (token && k >= depth) c.wait_timeline(tl, k + 1 - depth, "afr token");
        retire(s);  // frame k - depth
        if (!m.ok()) break;
        if (mode == AfrMode::Recreate && k == 15) recreate(true);  // the old one goes after the first present on the new one
        if (mode == AfrMode::Recreate && k == 30) {
            // Destroyed right after a present, every frame retired but no wait-idle: records may still be queued (P1 critique 12).
            for (Slot& x : slots) retire(x);
            swp->destroy_now();
            retired.push_back(std::move(swp));
            swp = std::make_unique<AfrSwap>(c, want, optional, min_caps);
        }

        const AfrRgb col = afr_clear_rgb(k), qc = afr_quad_rgb(k);
        const AfrRgb centre = draw ? qc : col;
        s.frame = k;
        s.exp0 = afr_texel_word(col, bgra);
        s.expc = afr_texel_word(centre, bgra);
        if (content) {
            const AfrRgb c0 = content_rgb(content, 0, 0, k, W, H), cc = content_rgb(content, W / 2, H / 2, k, W, H);
            s.exp0 = afr_texel_word(c0, bgra);
            s.expc = afr_texel_word(cc, bgra);
            Reporter::get().line("AFR_EXPECT scenario=%s frame=%u px0=%s pxc=%s", name, k, afr_texel_hex(c0, bgra).c_str(), afr_texel_hex(cc, bgra).c_str());
        } else {
        Reporter::get().line("AFR_EXPECT scenario=%s frame=%u px0=%s pxc=%s", name, k, afr_texel_hex(col, bgra).c_str(),
                             afr_texel_hex(centre, bgra).c_str());
        }

        uint32_t idx = 0;
        VkResult acq = VK_SUCCESS;
        if (mode == AfrMode::Acquire) {
            // Odd frames spin on timeout 0, even frames wait 100 ms at a time; never longer than 2 s in all.
            const uint64_t t0 = now_ns();
            for (;;) {
                acq = swp->try_acquire(s.acquire, (k & 1) ? 0 : 100 * kMs, &idx);
                if (acq == VK_SUCCESS || acq == VK_SUBOPTIMAL_KHR) break;
                if (acq != VK_NOT_READY && acq != VK_TIMEOUT) throw VkError(acq, "vkAcquireNextImageKHR");
                if (now_ns() - t0 > 2000 * kMs) {
                    c.poisoned = true;
                    throw TimeoutError("vkAcquireNextImageKHR: no image within 2 s");
                }
            }
        } else if (mode == AfrMode::Late) {
            for (int tries = 0;; ++tries) {
                acq = swp->try_acquire(s.acquire, c.op_timeout_ns, &idx);
                if (acq == VK_SUCCESS || acq == VK_SUBOPTIMAL_KHR) break;
                if (acq == VK_ERROR_OUT_OF_DATE_KHR && tries < 3) {
                    Reporter::get().line("AFR_RESULT frame=%u present=- acquire=%s", k, vk_result_name(acq));
                    recreate(true);
                    old.reset();
                    continue;
                }
                if (acq == VK_TIMEOUT || acq == VK_NOT_READY) c.poisoned = true;
                throw VkError(acq, "vkAcquireNextImageKHR");
            }
        } else {
            idx = swp->acquire(s.acquire);
        }
        const VkImage img = swp->image(idx);
        VkCommandBuffer cb = c.alloc_cb(c.Q());
        c.begin(cb);
        float lin[4] = {afr_linear_value(col.r, srgb), afr_linear_value(col.g, srgb), afr_linear_value(col.b, srgb), 1.0f};
        VkImageLayout last;
        if (!draw) {
            c.transition(cb, img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkClearColorValue cv;
            std::memcpy(cv.float32, lin, sizeof cv.float32);
            const VkImageSubresourceRange rg{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vk.CmdClearColorImage(cb, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cv, 1, &rg);
            for (uint32_t i = 0; i < c.opt.load; ++i) {  // --load: the same clear again (GPU time, same pixels)
                c.transition(cb, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                vk.CmdClearColorImage(cb, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cv, 1, &rg);
            }
            last = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        } else {
            c.transition(cb, img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
            auto ca = sinit<VkRenderingAttachmentInfo>(VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO);
            ca.imageView = swp->view(idx);
            ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            ca.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            std::memcpy(ca.clearValue.color.float32, lin, sizeof lin);
            auto ri = sinit<VkRenderingInfo>(VK_STRUCTURE_TYPE_RENDERING_INFO);
            ri.renderArea = {{0, 0}, {W, H}};
            ri.layerCount = 1;
            ri.colorAttachmentCount = 1;
            ri.pColorAttachments = &ca;
            vk.CmdBeginRendering(cb, &ri);
            if (gpuload) {  // the clear colour again, at a controllable cost per pixel
                const float ll[4] = {lin[0], lin[1], lin[2], static_cast<float>(gl[owner_b(k) ? 1 : 0])};
                rec_rect(c, cb, load, W, H, Rect{0, 0, static_cast<int>(W), static_cast<int>(H)}, ll);
            }
            const float ql[4] = {afr_linear_value(qc.r, srgb), afr_linear_value(qc.g, srgb), afr_linear_value(qc.b, srgb), 1.0f};
            if (content) {  // the whole frame is the content (the quad is left out)
                const float cl[4] = {static_cast<float>(content), static_cast<float>(k), static_cast<float>(W), static_cast<float>(H)};
                rec_rect(c, cb, cpipe, W, H, Rect{0, 0, static_cast<int>(W), static_cast<int>(H)}, cl);
                for (uint32_t i = 0; i < c.opt.load; ++i) rec_rect(c, cb, cpipe, W, H, Rect{0, 0, static_cast<int>(W), static_cast<int>(H)}, cl);
            } else {
            rec_rect(c, cb, pipe, W, H, quad, ql);
            for (uint32_t i = 0; i < c.opt.load; ++i) rec_rect(c, cb, pipe, W, H, quad, ql);  // --load: the same quad again
            }
            vk.CmdEndRendering(cb);
            last = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        }
        if (readback) {
            c.transition(cb, img, last, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            VkBufferImageCopy rg[2]{};
            for (int i = 0; i < 2; ++i) {
                rg[i].bufferOffset = 4u * static_cast<uint32_t>(i);
                rg[i].imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                rg[i].imageOffset = {i ? static_cast<int32_t>(W / 2) : 0, i ? static_cast<int32_t>(H / 2) : 0, 0};
                rg[i].imageExtent = {1, 1, 1};
            }
            vk.CmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s.rb.b, 2, rg);
            last = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        }
        c.transition(cb, img, last, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
        c.end(cb);

        VkSemaphore as = s.acquire, ds = swp->done(idx);
        const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        auto si = sinit<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
        si.waitSemaphoreCount = 1;
        si.pWaitSemaphores = &as;
        si.pWaitDstStageMask = &stage;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cb;
        si.signalSemaphoreCount = 1;
        si.pSignalSemaphores = &ds;
        submit_ns[k % depth] = now_ns();
        c.submit(c.Q(), si, s.fence);
        s.cb = cb;
        s.pending = true;
        if (token) {
            // The frame-end signal: an empty batch, the last submit before the present (the recon's shape=pre).
            const uint64_t v = k + 1;
            VkSemaphore ts = tl;
            auto tsi = sinit<VkTimelineSemaphoreSubmitInfo>(VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO);
            tsi.signalSemaphoreValueCount = 1;
            tsi.pSignalSemaphoreValues = &v;
            auto ei = sinit<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
            ei.pNext = &tsi;
            ei.signalSemaphoreCount = 1;
            ei.pSignalSemaphores = &ts;
            c.submit(c.Q(), ei);
            if (c.opt.poll_counter && afr_owner_is_b(pattern, k)) {  // --poll-counter: the stall lane's poll (B's frames)
                uint64_t cur = 0;
                if (c.opt.poll_delay_us) std::this_thread::sleep_for(std::chrono::microseconds(c.opt.poll_delay_us));
                VKCHK(vk.GetSemaphoreCounterValue(c.dev, tl, &cur));
                ++polls;
                if (cur < v) ++polls_below;
            }
        }
        if (mode == AfrMode::Late) {
            const VkResult pr = swp->try_present(idx);
            Reporter::get().line("AFR_RESULT frame=%u present=%s acquire=%s", k, vk_result_name(pr), vk_result_name(acq));
            if (pr == VK_ERROR_OUT_OF_DATE_KHR) {
                recreate(true);
                old.reset();
            } else if (pr != VK_SUCCESS && pr != VK_SUBOPTIMAL_KHR) {
                throw VkError(pr, "vkQueuePresentKHR");
            }
        } else {
            swp->present(idx);
        }
        if (calib && k < ncal) {  // fenced: this frame alone on its device
            retire(s);
            if (k % kPhase >= kWarm) {
                const int o = owner_b(k) ? 1 : 0;
                cal_t[o][k / kPhase].push_back(static_cast<double>(now_ns() - submit_ns[k % depth]) / 1e6);
            }
        } else if (gpuload) {
            const uint64_t t = now_ns();
            if (prev_present) app_ft.push_back(t - prev_present);
            prev_present = t;
        }
        if (old && mode == AfrMode::Recreate) old.reset();  // after the first present on the new swapchain
        if (mode == AfrMode::Idle) {
            // Right after the present: the layer drains its deferred presents first (P1 section 1.5).
            if (k & 1) VKCHK(vk.DeviceWaitIdle(c.dev));
            else VKCHK(vk.QueueWaitIdle(c.Q().q));
        }
    }
    // Drain in frame order so the self-check reports the first bad frame.
    c.pair_frame = total;
    for (uint32_t i = 0; i < depth && m.ok(); ++i) retire(slots[(total + i) % depth]);
    if (!retired.empty() && !c.poisoned) {
        vk.QueueWaitIdle(c.Q().q);
        retired.clear();
    }
    expect_ok(m, std::string(name) + " frame colours");
    if (token && c.opt.poll_counter)
        Reporter::get().line("AFR_POLL scenario=%s polls=%llu below=%llu", name, static_cast<unsigned long long>(polls), static_cast<unsigned long long>(polls_below));
    if (gpuload && !app_ft.empty()) {
        // Even and odd intervals apart: under AFR pattern ab the interval that ends at an even frame ends at one of A's.
        std::vector<uint64_t> all = app_ft, ev, od;
        for (size_t i = 0; i < app_ft.size(); ++i) ((i + 1) % 2 == 0 ? ev : od).push_back(app_ft[i]);  // app_ft[i] ends at frame i + 1
        auto pct = [](std::vector<uint64_t> v, uint32_t p) -> unsigned long long {
            if (v.empty()) return 0;
            std::sort(v.begin(), v.end());
            size_t r = (v.size() * p + 99) / 100;
            return static_cast<unsigned long long>(v[r ? r - 1 : 0] / 1000);
        };
        uint64_t sum = 0, alt = 0;
        for (size_t i = 0; i < app_ft.size(); ++i) {
            sum += app_ft[i];
            if (i) alt += app_ft[i] > app_ft[i - 1] ? app_ft[i] - app_ft[i - 1] : app_ft[i - 1] - app_ft[i];
        }
        Reporter::get().line("AFR_GPULOAD frames=%u present_mode=%s gpu_load=%u in_flight=%u extent=%ux%u app_ft_us_avg=%llu app_ft_us_p50=%llu "
                             "app_ft_us_p99=%llu app_ft_us_max=%llu even_us_p50=%llu odd_us_p50=%llu app_alt_pm=%llu load_a=%u load_b=%u svc_a_ms=%.2f "
                             "svc_b_ms=%.2f calibrated=%u cal_frames=%u pattern=%s",
                             nframes, swp->present_mode_name(), gl[0], depth, W, H, static_cast<unsigned long long>(sum / app_ft.size() / 1000),
                             pct(all, 50), pct(all, 99), pct(all, 100), pct(ev, 50), pct(od, 50),
                             static_cast<unsigned long long>(sum ? alt * 1000 / sum : 0), gl[0], gl[1], svc_ms[0], svc_ms[1], calib ? 1u : 0u, ncal,
                             check ? "none" : pattern.c_str());
    }
    Reporter::get().line("%s: %u frames presented (format=%s, %s)", name, total, fmt_name(fmt), readback ? "self-check ok" : "no self-check");
}

// ---- Stage 2b P3: the xfer variant ------------------------------------------------------------------------------
// One command buffer per frame that mixes transfer work with render work: under exec=owner the device that does not render the
// frame must still execute the transfers and barriers (its xfer variant), or the next frame it owns starts from stale contents
// and wrong layouts. Every frame shows the colour of a small image T, blitted to the whole swapchain image, so B's frames prove
// that uploads recorded in A's frames reached B. After each frame a separate command buffer (no render work: both devices run it,
// and the readback is answered from A) copies T to a host buffer: A's copy must hold the colour too, which proves B's frames'
// uploads reached A. Expected colour of frame k: K(k / 3) (afr_clear_rgb), changed every third frame.
// Cached (afr_cached_upload, Stage 2b P10): a new colour every frame, written by the CPU into a HOST_CACHED staging buffer (a
// ring of three slots, so each frame's range differs) and copied to T: even frames straight to the image, odd frames through
// a device-local buffer (vkCmdCopyBuffer, then the image). The layer treats HOST_CACHED memory as readback class: B sees the
// CPU's writes only through P10's copy at submit. Expected colour of frame k: K(k).
enum class XKind { Mixed, Layout, LayoutRp, Secondary, Cached };

// The layout afr_layout / afr_layout_rp leave T in after frame k (every barrier names the true old layout, so a device that
// missed a frame's barriers is in the wrong one).
VkImageLayout xfer_layout(uint32_t k) {
    static const VkImageLayout L[4] = {VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL};
    return L[k % 4];
}

void barrier_img(VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to) {
    auto ib = sinit<VkImageMemoryBarrier>(VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER);
    ib.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    ib.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    ib.oldLayout = from;
    ib.newLayout = to;
    ib.srcQueueFamilyIndex = ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    ib.image = img;
    ib.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vk.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &ib);
}

void run_xfer(Ctx& c, const char* name, XKind kind) {
    if (!c.opt.windowed) throw Skip("windowed only (run with --windowed)");
    if (c.opt.surface_format == "srgb") throw Skip("UNORM only (the blit of T must keep its bytes)");
    const bool dyn = kind != XKind::LayoutRp;
    if (dyn && !c.caps.dynrender) throw Skip("dynamic rendering not supported (needs Vulkan 1.3 or VK_KHR_dynamic_rendering)");
    set_stage("%s: swapchain", name);
    AfrSwap sw(c, VK_IMAGE_USAGE_TRANSFER_DST_BIT, 0);
    const VkFormat fmt = sw.format();
    const uint32_t W = sw.extent().width, H = sw.extent().height;
    const bool bgra = sw.bgra();
    Reporter::get().line("AFR_FORMAT scenario=%s format=%s order=%s srgb=0 extent=%ux%u inflight=1", name, fmt_name(fmt), bgra ? "bgra" : "rgba", W, H);
    Reporter::get().line("%s: self-check=on (readback of T after every frame)", name);

    const bool cached = kind == XKind::Cached;
    const bool upload = kind == XKind::Mixed || kind == XKind::Secondary || cached;
    const uint32_t TW = upload ? 1 : 16;
    // SAMPLED always: image2d makes a view, which needs a view-capable usage (VUID-VkImageViewCreateInfo-image-04441)
    VkImageUsageFlags tu = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    if (!upload) tu |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    Img T = c.image2d(TW, TW, fmt, tu);
    // Names for the validation layer's messages (bench 5.8: a layout error must name T, never a swapchain image).
    c.name(VK_OBJECT_TYPE_IMAGE, reinterpret_cast<uint64_t>(T.i), "xfer_T");
    for (uint32_t i = 0; i < sw.image_count(); ++i) c.name(VK_OBJECT_TYPE_IMAGE, reinterpret_cast<uint64_t>(sw.image(i)), "xfer_swapchain");
    Img scratch;
    if (dyn) scratch = c.image2d(4, 4, fmt, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
    Buf staging;
    constexpr VkDeviceSize kSlot = 256;  // afr_cached_upload: the ring's slot pitch
    Buf mid;                             // afr_cached_upload, odd frames: the device-local hop
    if (cached) {
        staging = c.buffer(3 * kSlot, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, Mem::Readback);
        if (!(staging.flags & VK_MEMORY_PROPERTY_HOST_CACHED_BIT)) throw Skip("no HOST_CACHED memory type for a transfer source");
        mid = c.buffer(16, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, Mem::Device);
        Reporter::get().line("%s: staging type=%u flags=0x%x (HOST_CACHED), slots of %llu bytes", name, staging.type, staging.flags,
                             static_cast<unsigned long long>(kSlot));
    } else if (upload) {
        staging = c.buffer(16, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, Mem::Upload);
    }
    Buf rb = c.buffer(16, VK_BUFFER_USAGE_TRANSFER_DST_BIT, Mem::Readback);

    // afr_layout_rp: render passes per (initial layout, load op), all compatible with one framebuffer on T.
    std::vector<std::pair<uint64_t, Res<VkRenderPass>>> rps;
    auto rp_for = [&](VkImageLayout initial, bool clear) -> VkRenderPass {
        const uint64_t key = (static_cast<uint64_t>(initial) << 1) | (clear ? 1u : 0u);
        for (auto& p : rps)
            if (p.first == key) return p.second;
        VkAttachmentDescription a{};
        a.format = fmt;
        a.samples = VK_SAMPLE_COUNT_1_BIT;
        a.loadOp = clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        a.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        a.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        a.initialLayout = initial;
        a.finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        VkSubpassDescription sp{};
        sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        sp.colorAttachmentCount = 1;
        sp.pColorAttachments = &ref;
        VkSubpassDependency dep[2]{};
        dep[0] = {VK_SUBPASS_EXTERNAL, 0, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                  VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, 0};
        dep[1] = {0, VK_SUBPASS_EXTERNAL, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                  VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, 0};
        auto ci = sinit<VkRenderPassCreateInfo>(VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO);
        ci.attachmentCount = 1;
        ci.pAttachments = &a;
        ci.subpassCount = 1;
        ci.pSubpasses = &sp;
        ci.dependencyCount = 2;
        ci.pDependencies = dep;
        VkRenderPass h = VK_NULL_HANDLE;
        VKCHK(vk.CreateRenderPass(c.dev, &ci, nullptr, &h));
        Ctx* cp = &c;
        rps.emplace_back(key, c.own(h, [cp](VkRenderPass x) { vk.DestroyRenderPass(cp->dev, x, nullptr); }));
        return h;
    };
    Res<VkFramebuffer> fb;
    if (kind == XKind::LayoutRp) {
        auto fi = sinit<VkFramebufferCreateInfo>(VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO);
        fi.renderPass = rp_for(VK_IMAGE_LAYOUT_UNDEFINED, true);
        fi.attachmentCount = 1;
        fi.pAttachments = &T.v;
        fi.width = fi.height = TW;
        fi.layers = 1;
        VkFramebuffer h = VK_NULL_HANDLE;
        VKCHK(vk.CreateFramebuffer(c.dev, &fi, nullptr, &h));
        Ctx* cp = &c;
        fb = c.own(h, [cp](VkFramebuffer x) { vk.DestroyFramebuffer(cp->dev, x, nullptr); });
    }

    auto clear_value = [&](const AfrRgb& col) {
        VkClearColorValue cv{};
        cv.float32[0] = afr_linear_value(col.r, false);
        cv.float32[1] = afr_linear_value(col.g, false);
        cv.float32[2] = afr_linear_value(col.b, false);
        cv.float32[3] = 1.0f;
        return cv;
    };
    // the dummy render work that makes a command buffer frame work without a pipeline: a cleared 4x4 scratch image
    auto dummy_render = [&](VkCommandBuffer cb, VkCommandBuffer cont) {
        barrier_img(cb, scratch.i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        auto ca = sinit<VkRenderingAttachmentInfo>(VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO);
        ca.imageView = scratch.v;
        ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ca.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        auto ri = sinit<VkRenderingInfo>(VK_STRUCTURE_TYPE_RENDERING_INFO);
        ri.renderArea = {{0, 0}, {4, 4}};
        ri.layerCount = 1;
        ri.colorAttachmentCount = 1;
        ri.pColorAttachments = &ca;
        if (cont) ri.flags = VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT;
        vk.CmdBeginRendering(cb, &ri);
        if (cont) vk.CmdExecuteCommands(cb, 1, &cont);
        vk.CmdEndRendering(cb);
    };
    auto upload_cmds = [&](VkCommandBuffer cb, uint32_t k) {
        barrier_img(cb, T.i, k == 0 ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkBufferImageCopy rg{};
        rg.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        rg.imageExtent = {1, 1, 1};
        VkBuffer src = staging.b;
        if (cached) {
            rg.bufferOffset = (k % 3) * kSlot;
            if (k & 1) {  // through the device-local buffer: the cached source is read by vkCmdCopyBuffer
                const VkBufferCopy bc{rg.bufferOffset, 0, 4};
                vk.CmdCopyBuffer(cb, staging.b, mid.b, 1, &bc);
                auto mb = sinit<VkBufferMemoryBarrier>(VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER);
                mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                mb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
                mb.srcQueueFamilyIndex = mb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                mb.buffer = mid.b;
                mb.size = VK_WHOLE_SIZE;
                vk.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 1, &mb, 0, nullptr);
                src = mid.b;
                rg.bufferOffset = 0;
            }
        }
        vk.CmdCopyBufferToImage(cb, src, T.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rg);
        barrier_img(cb, T.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    };
    auto inherit = [&](const void* pnext) {
        auto ih = sinit<VkCommandBufferInheritanceInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO);
        ih.pNext = pnext;
        return ih;
    };

    Res<VkSemaphore> acq = c.semaphore(false);
    Res<VkFence> fence = c.fence(false);
    MismatchLog m;
    for (uint32_t k = 0; k < c.opt.frames && m.ok(); ++k) {
        if ((k & 15) == 0) set_stage("%s: frame %u / %u", name, k, c.opt.frames);
        const uint32_t j = cached ? k : k / 3;
        const AfrRgb col = afr_clear_rgb(j);
        const std::string hex = afr_texel_hex(col, bgra);
        Reporter::get().line("AFR_EXPECT scenario=%s frame=%u px0=%s pxc=%s", name, k, hex.c_str(), hex.c_str());
        if (cached) {  // every frame, into this frame's slot (the previous frame's fence was waited for)
            staging.u32()[(k % 3) * kSlot / 4] = afr_texel_word(col, bgra);
            staging.flush((k % 3) * kSlot, kSlot);
        } else if (upload && k % 3 == 0) {  // the CPU writes K(j) before recording (the previous frame's fence was waited for)
            staging.u32()[0] = afr_texel_word(col, bgra);
            staging.flush();
        }
        const uint32_t idx = sw.acquire(acq);
        const VkImage img = sw.image(idx);
        VkCommandBuffer cb = c.alloc_cb(c.Q());
        VkCommandBuffer sec_up = VK_NULL_HANDLE, sec_cont = VK_NULL_HANDLE;
        if (kind == XKind::Secondary) {
            if (k % 3 == 0) {  // the upload in a secondary begun outside any render pass
                sec_up = c.alloc_cb(c.Q(), VK_COMMAND_BUFFER_LEVEL_SECONDARY);
                const auto ih = inherit(nullptr);
                c.begin(sec_up, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, &ih);
                upload_cmds(sec_up, k);
                c.end(sec_up);
            }
            auto ir = sinit<VkCommandBufferInheritanceRenderingInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_RENDERING_INFO);
            ir.colorAttachmentCount = 1;
            ir.pColorAttachmentFormats = &fmt;
            ir.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
            const auto ih = inherit(&ir);
            sec_cont = c.alloc_cb(c.Q(), VK_COMMAND_BUFFER_LEVEL_SECONDARY);
            c.begin(sec_cont, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT | VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT, &ih);
            const VkViewport vp{0, 0, 4, 4, 0, 1};
            vk.CmdSetViewport(sec_cont, 0, 1, &vp);
            c.end(sec_cont);
        }
        c.begin(cb);
        const VkImageSubresourceRange whole{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        switch (kind) {
            case XKind::Cached:
                upload_cmds(cb, k);
                dummy_render(cb, VK_NULL_HANDLE);
                break;
            case XKind::Mixed:
                if (k % 3 == 0) upload_cmds(cb, k);
                dummy_render(cb, VK_NULL_HANDLE);
                break;
            case XKind::Secondary:
                if (sec_up) vk.CmdExecuteCommands(cb, 1, &sec_up);
                dummy_render(cb, sec_cont);
                break;
            case XKind::Layout: {
                barrier_img(cb, T.i, k == 0 ? VK_IMAGE_LAYOUT_UNDEFINED : xfer_layout(k - 1), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                if (k % 3 == 0) {
                    const VkClearColorValue cv = clear_value(col);
                    vk.CmdClearColorImage(cb, T.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cv, 1, &whole);
                }
                barrier_img(cb, T.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                dummy_render(cb, VK_NULL_HANDLE);
                break;
            }
            case XKind::LayoutRp: {
                const bool clear = k % 3 == 0;
                auto bi = sinit<VkRenderPassBeginInfo>(VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO);
                bi.renderPass = rp_for(k == 0 ? VK_IMAGE_LAYOUT_UNDEFINED : xfer_layout(k - 1), clear);
                bi.framebuffer = fb;
                bi.renderArea = {{0, 0}, {TW, TW}};
                VkClearValue cv{};
                cv.color = clear_value(col);
                bi.clearValueCount = 1;
                bi.pClearValues = &cv;
                vk.CmdBeginRenderPass(cb, &bi, VK_SUBPASS_CONTENTS_INLINE);  // no draws: the clear / load + store and the layouts
                vk.CmdEndRenderPass(cb);                                      // (finalLayout TRANSFER_SRC)
                break;
            }
        }
        // T (TRANSFER_SRC) -> the whole swapchain image
        barrier_img(cb, img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkImageBlit bl{};
        bl.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        bl.srcOffsets[1] = {static_cast<int32_t>(TW), static_cast<int32_t>(TW), 1};
        bl.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        bl.dstOffsets[1] = {static_cast<int32_t>(W), static_cast<int32_t>(H), 1};
        vk.CmdBlitImage(cb, T.i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, VK_FILTER_NEAREST);
        barrier_img(cb, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
        if (!upload) barrier_img(cb, T.i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, xfer_layout(k));
        c.end(cb);

        VkSemaphore as = acq, ds = sw.done(idx);
        const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        auto si = sinit<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
        si.waitSemaphoreCount = 1;
        si.pWaitSemaphores = &as;
        si.pWaitDstStageMask = &stage;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cb;
        si.signalSemaphoreCount = 1;
        si.pSignalSemaphores = &ds;
        c.submit(c.Q(), si, fence);
        sw.present(idx);
        c.wait_fence(fence, "afr xfer frame");
        VKCHK(vk.ResetFences(c.dev, 1, fence.ptr()));
        vk.FreeCommandBuffers(c.dev, c.Q().pool, 1, &cb);
        if (sec_up) vk.FreeCommandBuffers(c.dev, c.Q().pool, 1, &sec_up);
        if (sec_cont) vk.FreeCommandBuffers(c.dev, c.Q().pool, 1, &sec_cont);

        // A-side self-check in a separate command buffer without render work (it runs in full on both devices; A answers).
        VkCommandBuffer rc = c.alloc_cb(c.Q());
        c.begin(rc);
        if (!upload) barrier_img(rc, T.i, xfer_layout(k), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkBufferImageCopy rg{};
        rg.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        rg.imageExtent = {1, 1, 1};
        vk.CmdCopyImageToBuffer(rc, T.i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb.b, 1, &rg);
        if (!upload) barrier_img(rc, T.i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, xfer_layout(k));
        c.end(rc);
        c.submit_wait(rc, "afr xfer readback");
        vk.FreeCommandBuffers(c.dev, c.Q().pool, 1, &rc);
        rb.invalidate();
        const uint32_t want = afr_texel_word(col, bgra), got = rb.u32()[0];
        if (!m.check("frame " + std::to_string(k) + " T readback", want, got))
            Reporter::get().line("%s: frame %u readback of T is 0x%08x, expected 0x%08x (K(%u))", name, k, got, want, j);
    }
    expect_ok(m, std::string(name) + " T contents");
    Reporter::get().line("%s: %u frames presented (format=%s, self-check ok)", name, c.opt.frames, fmt_name(fmt));
}

// ---- afr_vkd3d (pair mode stage 3) ----------------------------------------------------------------------------------------------
// A stand-in of vkd3d-proton's submit structure as Cyberpunk 2077 shows it (docs/stage2b/background/vkd3d-frame-structure.md 2-4;
// dist/reports-2616904/twocard/games/cp77/CP77.md "Frame shape" and package L), small enough for lavapipe:
//   - the presenting thread (vkd3d's queue thread of the DIRECT queue) makes 6 vkQueueSubmit2 per frame on queue 0; every third one
//     has vkd3d's batch 0 (a transition command buffer signalling a private timeline that batch 1 waits for); every batch 1 waits for
//     the serialising binary semaphore the previous submit signalled and signals it again, plus the queue's submission timeline;
//   - an async compute thread submits on queue 1 after main submit 1 of each frame and main submit 3 waits for it on the GPU (the
//     compute queue's own timeline), as Cyberpunk's async queue does after main submits 5, 8 and 11; the compute submit is anchored by
//     a GPU wait on queue 0's timeline (frames k % 4 = 0, 3), by a counter read that found the value reached (k % 4 = 1: polled for up
//     to 200 ms; a GPU wait if still not reached, as vkd3d drops reached waits) or by a processor wait (k % 4 = 2); on k % 4 = 2 it first makes one
//     submit with no wait at all (unanchored: both cards);
//   - the present: acquire (binary, from the presentation engine), a 2-batch submit (acquire wait + blit + release signal; an empty
//     batch signalling the blit timeline and the submission timeline), vkQueuePresentKHR, then an empty submit signalling the
//     frame-complete timeline; the next frames wait for frame k - 2 to complete on the processor (latency 3);
//   - the content: render scopes (dynamic rendering clears), a streamed upload every other frame (buffer -> image: twin), a
//     buffer-writing dispatch (both cards), timestamps (one card), image copies and barriers (twins).
// Every batch states its frame, waits and signals to the pair mock (pair_test_frame.h) under WDB_SMOKE_PAIR_FRAMES=1. Pixels are not
// checked (lavapipe has one memory: the mock checks the layer's decisions). Prints
//   AFR_VKD3D frames= main_submits= compute_submits= compute_gpu= compute_counter= compute_counter_reached= compute_cpu= unanchored=
//   blits= presents=
void run_vkd3d(Ctx& c) {
    const char* name = "afr_vkd3d";
    if (!c.opt.windowed) throw Skip("windowed only (run with --windowed)");
    if (!c.caps.timeline) throw Skip("needs timeline semaphores");
    if (!c.caps.sync2) throw Skip("needs vkQueueSubmit2 (synchronization2)");
    if (!c.caps.dynrender) throw Skip("needs dynamic rendering");
    // The async compute queue: a second queue of the graphics family (the pair mock), else a queue of another compute-capable family,
    // which is where vkd3d-proton puts it on RADV (graphics family queueCount 1; stage 4 found the scene skipped on the two cards).
    // Only the async thread touches `scratch`, so its exclusive sharing mode is right on either family.
    if (c.queues.size() < 2 || !(c.Q(1).flags & VK_QUEUE_COMPUTE_BIT)) throw Skip("needs a second compute-capable queue (the async compute queue)");
    c.pair_frame = 0;
    c.pair_frames = true;
    const uint32_t nframes = c.opt.frames;
    constexpr uint32_t kDepth = 3, kMain = 6;
    AfrSwap sw(c, VK_IMAGE_USAGE_TRANSFER_DST_BIT, 0, false, VK_NULL_HANDLE, "immediate");
    const uint32_t W = sw.extent().width, H = sw.extent().height;
    const VkFormat fmt = VK_FORMAT_R8G8B8A8_UNORM;
    const VkImageUsageFlags iu = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    Img bb = c.image2d(W, H, fmt, iu);   // the game's backbuffer (an ordinary image)
    Img gb = c.image2d(W, H, fmt, iu);   // a G-buffer target
    Img tex = c.image2d(16, 16, fmt, iu);  // the streamed texture
    Buf staging = c.buffer(16 * 16 * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, Mem::Upload);
    Buf scratch = c.buffer(4096, VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, Mem::Device);  // async queue's
    // the buffer-writing dispatch (smoke_bufstate.comp on a device-local storage buffer: ruling 60, both cards)
    VkDescriptorSetLayoutBinding bnd{};
    bnd.binding = 0;
    bnd.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    bnd.descriptorCount = 1;
    bnd.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    auto dsl = c.set_layout({bnd});
    auto pl = c.pipe_layout({dsl}, {});
    auto sm = c.shader(spv_bufstate_comp().data, spv_bufstate_comp().bytes);
    auto pipe = c.compute_pipe(sm, pl);
    Buf state = c.buffer(16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, Mem::Device);
    auto dpool = c.desc_pool(1, {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}});
    VkDescriptorSet set = c.alloc_set(dpool, dsl);
    {
        const VkDescriptorBufferInfo bi{state.b, 0, VK_WHOLE_SIZE};
        auto w = sinit<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
        w.dstSet = set;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        w.pBufferInfo = &bi;
        vk.UpdateDescriptorSets(c.dev, 1, &w, 0, nullptr);
    }
    const bool ts = c.Q().ts_bits != 0;
    Res<VkQueryPool> tsq;
    if (ts) tsq = c.query_pool(VK_QUERY_TYPE_TIMESTAMP, 2 * kDepth);
    // Round 6 (M5-REVIEW F8): WDB_SMOKE_ACCEL=1 (and acceleration structures shown): the main thread's command buffer 5 and the async
    // compute thread's command buffer each rebuild a bottom-level structure over one triangle (no pipeline: the round-5 rule puts each list
    // on both cards), so that the shadow plan's per-card waits are planned around structure lists on both queues, as in a game.
    const char* accv = std::getenv("WDB_SMOKE_ACCEL");
    const bool accel = accv && *accv == '1' && c.caps.accel;
    if (accv && *accv == '1' && !c.caps.accel) throw Skip("WDB_SMOKE_ACCEL=1: acceleration structures not shown (WDB_PAIR_RT=1 under the WDB layer)");
    struct Blas {
        Buf mem, scr;
        VkAccelerationStructureKHR as = VK_NULL_HANDLE;
        VkDeviceAddress scr_a = 0;
    };
    Buf verts;
    VkAccelerationStructureGeometryKHR tri{};
    VkAccelerationStructureBuildSizesInfoKHR bsz{};
    Blas blas[2];  // [0] the main queue's, [1] the async compute queue's
    uint64_t n_accel = 0;
    auto blas_info = [&](Blas& b) {
        auto gi = sinit<VkAccelerationStructureBuildGeometryInfoKHR>(VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR);
        gi.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
        gi.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
        gi.geometryCount = 1;
        gi.pGeometries = &tri;
        gi.dstAccelerationStructure = b.as;
        gi.scratchData.deviceAddress = b.scr_a;
        return gi;
    };
    if (accel) {
        verts = c.buffer(3 * 12, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR, Mem::Upload, true);
        const float v[9] = {-0.5f, -0.5f, 0.0f, 0.5f, -0.5f, 0.0f, 0.0f, 0.5f, 0.0f};
        std::memcpy(verts.p, v, sizeof v);
        verts.flush();
        auto baddr = [&](const Buf& b) {
            auto ai = sinit<VkBufferDeviceAddressInfo>(VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO);
            ai.buffer = b.b;
            return vk.GetBufferDeviceAddress(c.dev, &ai);
        };
        tri = sinit<VkAccelerationStructureGeometryKHR>(VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR);
        tri.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
        tri.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
        tri.geometry.triangles = sinit<VkAccelerationStructureGeometryTrianglesDataKHR>(VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR);
        tri.geometry.triangles.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
        tri.geometry.triangles.vertexData.deviceAddress = baddr(verts);
        tri.geometry.triangles.vertexStride = 12;
        tri.geometry.triangles.maxVertex = 2;
        tri.geometry.triangles.indexType = VK_INDEX_TYPE_NONE_KHR;
        Blas tmp;
        auto gi = blas_info(tmp);
        const uint32_t one = 1;
        bsz = sinit<VkAccelerationStructureBuildSizesInfoKHR>(VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR);
        vk.GetAccelerationStructureBuildSizesKHR(c.dev, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &gi, &one, &bsz);
        for (Blas& b : blas) {
            b.mem = c.buffer(bsz.accelerationStructureSize, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR, Mem::Device, true);
            b.scr = c.buffer(bsz.buildScratchSize + 256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, Mem::Device, true);
            b.scr_a = (baddr(b.scr) + 255) & ~VkDeviceAddress(255);
            auto ci = sinit<VkAccelerationStructureCreateInfoKHR>(VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR);
            ci.buffer = b.mem.b;
            ci.size = bsz.accelerationStructureSize;
            ci.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
            VKCHK(vk.CreateAccelerationStructureKHR(c.dev, &ci, nullptr, &b.as));
        }
    }
    std::atomic<uint64_t> n_accel_comp{0};
    auto build = [&](VkCommandBuffer cb, Blas& b) {
        auto gi = blas_info(b);
        VkAccelerationStructureBuildRangeInfoKHR r1{1, 0, 0, 0};
        const VkAccelerationStructureBuildRangeInfoKHR* pr = &r1;
        c.mem_barrier(cb);
        vk.CmdBuildAccelerationStructuresKHR(cb, 1, &gi, &pr);
        c.mem_barrier(cb);
    };
    // semaphores: queue 0's submission timeline, queue 1's, vkd3d's private transition timeline, the blit and frame-complete
    // timelines, the serialising binary, the acquire and release binaries
    auto tsub0 = c.semaphore(true, 0), tsub1 = c.semaphore(true, 0), ttrans = c.semaphore(true, 0), tblit = c.semaphore(true, 0),
         tdone = c.semaphore(true, 0);
    auto sser = c.semaphore(false);
    std::vector<Res<VkSemaphore>> acq;
    for (uint32_t i = 0; i < kDepth; ++i) acq.push_back(c.semaphore(false));
    std::vector<Res<VkCommandPool>> mpool, cpool;
    for (uint32_t i = 0; i < kDepth; ++i) {
        mpool.push_back(c.cmd_pool(c.Q(0).family, 0));
        cpool.push_back(c.cmd_pool(c.Q(1).family, 0));
    }
    // setup (the loading frame): everything to GENERAL
    {
        VkCommandBuffer cb = c.alloc_cb(c.Q());
        c.begin(cb);
        for (VkImage i : {bb.i, gb.i, tex.i}) c.transition(cb, i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
        c.end(cb);
        c.submit_wait(cb, "afr_vkd3d setup");
        vk.FreeCommandBuffers(c.dev, c.Q().pool, 1, &cb);
    }
    auto render = [&](VkCommandBuffer cb, const Img& im, float v) {
        auto ca = sinit<VkRenderingAttachmentInfo>(VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO);
        ca.imageView = im.v;
        ca.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        ca.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        ca.clearValue.color.float32[0] = v;
        ca.clearValue.color.float32[3] = 1.0f;
        auto ri = sinit<VkRenderingInfo>(VK_STRUCTURE_TYPE_RENDERING_INFO);
        ri.renderArea = {{0, 0}, {im.w, im.h}};
        ri.layerCount = 1;
        ri.colorAttachmentCount = 1;
        ri.pColorAttachments = &ca;
        vk.CmdBeginRendering(cb, &ri);
        vk.CmdEndRendering(cb);
        c.mem_barrier(cb);
    };
    auto alloc = [&](VkCommandPool p) {
        VkCommandBuffer cb = c.alloc_cb(p);
        c.begin(cb);
        return cb;
    };
    auto sinfo = [](VkSemaphore s, uint64_t v, VkPipelineStageFlags2 st = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT) {
        auto i = sinit<VkSemaphoreSubmitInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO);
        i.semaphore = s;
        i.value = v;
        i.stageMask = st;
        return i;
    };
    auto cinfo = [](VkCommandBuffer cb) {
        auto i = sinit<VkCommandBufferSubmitInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO);
        i.commandBuffer = cb;
        return i;
    };
    // One vkQueueSubmit2 of up to 2 batches, each with the program's statement (frame, waits, signals) for the mock.
    struct B2 {
        std::vector<VkSemaphoreSubmitInfo> w, s;
        std::vector<VkCommandBufferSubmitInfo> cb;
    };
    auto submit2 = [&](VkQueue q, std::vector<B2>& bs, uint64_t frame) {
        std::vector<VkSubmitInfo2> si(bs.size());
        std::vector<VkPairTestFrameWDB> fr(bs.size());
        std::vector<std::vector<VkSemaphore>> sems(bs.size());
        std::vector<std::vector<uint64_t>> vals(bs.size());
        for (size_t i = 0; i < bs.size(); ++i) {
            si[i] = sinit<VkSubmitInfo2>(VK_STRUCTURE_TYPE_SUBMIT_INFO_2);
            si[i].waitSemaphoreInfoCount = static_cast<uint32_t>(bs[i].w.size());
            si[i].pWaitSemaphoreInfos = bs[i].w.data();
            si[i].signalSemaphoreInfoCount = static_cast<uint32_t>(bs[i].s.size());
            si[i].pSignalSemaphoreInfos = bs[i].s.data();
            si[i].commandBufferInfoCount = static_cast<uint32_t>(bs[i].cb.size());
            si[i].pCommandBufferInfos = bs[i].cb.data();
            si[i].pNext = c.pair_chain_batch2(si[i], &fr[i], frame, sems[i], vals[i]);
        }
        VKCHK(vk.QueueSubmit2(q, static_cast<uint32_t>(si.size()), si.data(), VK_NULL_HANDLE));
    };

    // ---- the async compute thread (its own queue, its own pools)
    std::mutex mu;
    std::condition_variable cv;
    std::vector<uint64_t> main_v(nframes, 0), comp_v(nframes, 0);
    std::vector<bool> main_ok(nframes, false), comp_ok(nframes, false);
    bool abort = false;
    std::string comp_err;
    uint64_t n_gpu = 0, n_counter = 0, n_counter_reached = 0, n_cpu = 0, n_unanch = 0, n_comp = 0;
    std::thread comp([&] {
        try {
            uint64_t c1 = 0;
            for (uint32_t k = 0; k < nframes; ++k) {
                uint64_t v = 0;
                {
                    std::unique_lock<std::mutex> lk(mu);
                    cv.wait(lk, [&] { return abort || main_ok[k]; });
                    if (abort) return;
                    v = main_v[k];
                }
                VkCommandPool p = cpool[k % kDepth];
                if (k >= kDepth) c.wait_timeline(tsub1, comp_v[k - kDepth], "afr_vkd3d compute slot");  // its own queue: no edge
                VKCHK(vk.ResetCommandPool(c.dev, p, 0));
                const uint32_t mode = k % 4;
                if (mode == 2) {  // a submit with no wait at all: unanchored (both cards)
                    VkCommandBuffer cb = alloc(p);
                    vk.CmdFillBuffer(cb, scratch.b, 2048, 2048, k);
                    c.end(cb);
                    std::vector<B2> bs(1);
                    bs[0].cb.push_back(cinfo(cb));
                    bs[0].s.push_back(sinfo(tsub1, ++c1));
                    submit2(c.Q(1).q, bs, k);
                    ++n_unanch;
                    ++n_comp;
                }
                bool gpu_wait = true;
                if (mode == 1) {  // vkd3d drops a wait whose value a counter read found reached (polled here for up to 200 ms)
                    uint64_t cur = 0;
                    for (int t = 0; t < 200; ++t) {
                        VKCHK(vk.GetSemaphoreCounterValue(c.dev, tsub0, &cur));
                        ++n_counter;
                        if (cur >= v) break;
                        std::this_thread::sleep_for(std::chrono::milliseconds(1));
                    }
                    if (cur >= v) {
                        gpu_wait = false;
                        ++n_counter_reached;
                    }
                } else if (mode == 2) {  // resolved on the processor
                    c.wait_timeline(tsub0, v, "afr_vkd3d compute cpu wait");
                    gpu_wait = false;
                    ++n_cpu;
                }
                if (gpu_wait) ++n_gpu;
                VkCommandBuffer cb = alloc(p);
                c.mem_barrier(cb);
                vk.CmdFillBuffer(cb, scratch.b, 0, 1024, k * 7 + 1);
                c.mem_barrier(cb);
                if (accel) {  // round 6 (F8): the async queue's structure build, in the batch that waits for the main queue
                    build(cb, blas[1]);
                    ++n_accel_comp;
                }
                c.end(cb);
                std::vector<B2> bs(1);
                if (gpu_wait) bs[0].w.push_back(sinfo(tsub0, v));
                bs[0].cb.push_back(cinfo(cb));
                bs[0].s.push_back(sinfo(tsub1, ++c1));
                submit2(c.Q(1).q, bs, k);
                ++n_comp;
                {
                    std::lock_guard<std::mutex> lk(mu);
                    comp_v[k] = c1;
                    comp_ok[k] = true;
                }
                cv.notify_all();
            }
        } catch (const std::exception& e) {
            std::lock_guard<std::mutex> lk(mu);
            comp_err = e.what();
            abort = true;
            cv.notify_all();
        }
    });
    struct Joiner {
        std::thread& t;
        std::mutex& mu;
        std::condition_variable& cv;
        bool& abort;
        ~Joiner() {
            {
                std::lock_guard<std::mutex> lk(mu);
                abort = true;
            }
            cv.notify_all();
            if (t.joinable()) t.join();
        }
    } joiner{comp, mu, cv, abort};

    // ---- the presenting thread
    uint64_t s0 = 0, tv = 0, n_main = 0, n_blit = 0, n_present = 0;
    bool ser = false;  // the serialising binary is signalled
    for (uint32_t k = 0; k < nframes; ++k) {
        c.pair_frame = k;
        if ((k & 15) == 0) set_stage("%s: frame %u / %u", name, k, nframes);
        if (k >= kDepth) c.wait_timeline(tdone, k - kDepth + 1, "afr_vkd3d frame complete");  // frame k - 3 done: its slot is free
        VkCommandPool p = mpool[k % kDepth];
        VKCHK(vk.ResetCommandPool(c.dev, p, 0));
        for (uint32_t i = 0; i < kMain; ++i) {
            std::vector<B2> bs;
            if (i % 3 == 0) {  // vkd3d's batch 0: the transition command buffer, signalling its private timeline
                VkCommandBuffer t = alloc(p);
                c.transition(t, gb.i, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
                c.end(t);
                bs.emplace_back();
                bs.back().cb.push_back(cinfo(t));
                bs.back().s.push_back(sinfo(ttrans, ++tv));
            }
            bs.emplace_back();
            B2& m = bs.back();
            if (i % 3 == 0) m.w.push_back(sinfo(ttrans, tv));
            if (ser) m.w.push_back(sinfo(sser, 0));
            if (i == 3) {  // waits for this frame's async compute work (wait-before-signal resolved on the processor, as vkd3d)
                uint64_t cv1 = 0;
                {
                    std::unique_lock<std::mutex> lk(mu);
                    cv.wait(lk, [&] { return abort || comp_ok[k]; });
                    if (abort) throw std::runtime_error("afr_vkd3d: the compute thread failed: " + comp_err);
                    cv1 = comp_v[k];
                }
                m.w.push_back(sinfo(tsub1, cv1, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT));
            }
            VkCommandBuffer cb = alloc(p);
            switch (i) {
                case 0:
                    render(cb, gb, static_cast<float>(k % 7) / 7.0f);
                    if (k % 2 == 0) {  // the streamed upload (a twin on the other card)
                        VkBufferImageCopy r{};
                        r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                        r.imageExtent = {16, 16, 1};
                        vk.CmdCopyBufferToImage(cb, staging.b, tex.i, VK_IMAGE_LAYOUT_GENERAL, 1, &r);
                        c.mem_barrier(cb);
                    }
                    break;
                case 1:  // a buffer-writing dispatch (both cards)
                    vk.CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
                    vk.CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &set, 0, nullptr);
                    vk.CmdDispatch(cb, 1, 1, 1);
                    c.mem_barrier(cb);
                    break;
                case 2:  // the engine's GPU profiling: timestamps (one card)
                    if (ts) {
                        const uint32_t q0 = 2 * (k % kDepth);
                        vk.CmdResetQueryPool(cb, tsq, q0, 2);
                        vk.CmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, tsq, q0);
                        vk.CmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, tsq, q0 + 1);
                    } else {
                        c.mem_barrier(cb);
                    }
                    break;
                case 3: render(cb, bb, 0.5f); break;
                case 4: {  // G-buffer into the backbuffer (twin-class)
                    VkImageCopy r{};
                    r.srcSubresource = r.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                    r.extent = {W / 2, H / 2, 1};
                    vk.CmdCopyImage(cb, gb.i, VK_IMAGE_LAYOUT_GENERAL, bb.i, VK_IMAGE_LAYOUT_GENERAL, 1, &r);
                    c.mem_barrier(cb);
                    break;
                }
                default:
                    c.transition(cb, bb.i, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
                    if (accel) {  // round 6 (F8): the main queue's structure build
                        build(cb, blas[0]);
                        ++n_accel;
                    }
                    break;
            }
            c.end(cb);
            m.cb.push_back(cinfo(cb));
            m.s.push_back(sinfo(tsub0, ++s0));
            m.s.push_back(sinfo(sser, 0));
            submit2(c.Q(0).q, bs, k);
            ser = true;
            ++n_main;
            if (i == 1) {
                {
                    std::lock_guard<std::mutex> lk(mu);
                    main_v[k] = s0;
                    main_ok[k] = true;
                }
                cv.notify_all();
            }
        }
        // the present: acquire, the blit submit (2 batches), the present, the frame-complete empty submit
        VkSemaphore as = acq[k % kDepth];
        const uint32_t idx = sw.acquire(as);
        const VkImage img = sw.image(idx);
        VkCommandBuffer blit = alloc(p);
        c.transition(blit, img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkImageBlit r{};
        r.srcSubresource = r.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        r.srcOffsets[1] = {static_cast<int32_t>(W), static_cast<int32_t>(H), 1};
        r.dstOffsets[1] = {static_cast<int32_t>(W), static_cast<int32_t>(H), 1};
        vk.CmdBlitImage(blit, bb.i, VK_IMAGE_LAYOUT_GENERAL, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r, VK_FILTER_NEAREST);
        c.transition(blit, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
        c.end(blit);
        {
            std::vector<B2> bs(2);
            bs[0].w.push_back(sinfo(as, 0, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT));
            bs[0].cb.push_back(cinfo(blit));
            bs[0].s.push_back(sinfo(sw.done(idx), 0));
            bs[1].s.push_back(sinfo(tblit, k + 1));
            bs[1].s.push_back(sinfo(tsub0, ++s0));
            submit2(c.Q(0).q, bs, k);
            ++n_blit;
        }
        sw.present(idx);
        ++n_present;
        c.pair_frame = k + 1;
        {
            std::vector<B2> bs(1);
            bs[0].s.push_back(sinfo(tdone, k + 1));
            submit2(c.Q(0).q, bs, k + 1);  // after the present: the next frame's, per the protocol
        }
    }
    {
        std::lock_guard<std::mutex> lk(mu);
        abort = true;  // the thread has finished its frames (or is told to stop)
    }
    cv.notify_all();
    if (comp.joinable()) comp.join();
    if (!comp_err.empty()) throw std::runtime_error("afr_vkd3d: the compute thread failed: " + comp_err);
    c.pair_frame = nframes;
    VKCHK(vk.QueueWaitIdle(c.Q(1).q));
    VKCHK(vk.QueueWaitIdle(c.Q(0).q));
    VKCHK(vk.DeviceWaitIdle(c.dev));
    for (Blas& b : blas)
        if (b.as) vk.DestroyAccelerationStructureKHR(c.dev, b.as, nullptr);
    if (accel)
        Reporter::get().line("AFR_VKD3D_ACCEL frames=%u main_builds=%llu compute_builds=%llu", nframes, static_cast<unsigned long long>(n_accel),
                             static_cast<unsigned long long>(n_accel_comp.load()));
    Reporter::get().line("AFR_VKD3D frames=%u main_submits=%llu compute_submits=%llu compute_gpu=%llu compute_counter=%llu compute_counter_reached=%llu "
                         "compute_cpu=%llu unanchored=%llu blits=%llu presents=%llu ts=%d",
                         nframes, static_cast<unsigned long long>(n_main), static_cast<unsigned long long>(n_comp), static_cast<unsigned long long>(n_gpu),
                         static_cast<unsigned long long>(n_counter), static_cast<unsigned long long>(n_counter_reached),
                         static_cast<unsigned long long>(n_cpu), static_cast<unsigned long long>(n_unanch), static_cast<unsigned long long>(n_blit),
                         static_cast<unsigned long long>(n_present), ts ? 1 : 0);
}

}  // namespace

void sc_afr_clear(Ctx& c) { run_afr(c, "afr_clear", false, 1); }
void sc_afr_draw(Ctx& c) { run_afr(c, "afr_draw", true, 1); }
void sc_afr_inflight(Ctx& c) { run_afr(c, "afr_inflight", false, 2); }
void sc_afr_fullsize(Ctx& c) { run_afr(c, "afr_fullsize", true, 1, AfrMode::Plain, false, true); }
void sc_afr_mixed(Ctx& c) { run_xfer(c, "afr_mixed", XKind::Mixed); }
void sc_afr_layout(Ctx& c) { run_xfer(c, "afr_layout", XKind::Layout); }
void sc_afr_layout_rp(Ctx& c) { run_xfer(c, "afr_layout_rp", XKind::LayoutRp); }
void sc_afr_secondary(Ctx& c) { run_xfer(c, "afr_secondary", XKind::Secondary); }
void sc_afr_cached_upload(Ctx& c) { run_xfer(c, "afr_cached_upload", XKind::Cached); }
void sc_afr_deep(Ctx& c) { run_afr(c, "afr_deep", false, 3, AfrMode::Plain, true); }
void sc_afr_recreate(Ctx& c) {
    if (c.opt.frames < 40) throw Skip("needs --frames 40 or more (recreates at frames 15 and 30)");
    run_afr(c, "afr_recreate", false, 2, AfrMode::Recreate);
}
void sc_afr_idle(Ctx& c) { run_afr(c, "afr_idle", false, 1, AfrMode::Idle); }
void sc_afr_acquire(Ctx& c) { run_afr(c, "afr_acquire", false, 2, AfrMode::Acquire); }
void sc_afr_late(Ctx& c) { run_afr(c, "afr_late", false, 2, AfrMode::Late); }
void sc_afr_gpuload(Ctx& c) { run_afr(c, "afr_gpuload", true, 2, AfrMode::GpuLoad, false, true); }
void sc_afr_vkd3d(Ctx& c) { run_vkd3d(c); }

}  // namespace smoke
