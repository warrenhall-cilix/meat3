// present_probe: can the WDB layer present from a queue of its own on device A (ruling 22)?
//
// Runs WITHOUT the WDB layer (implicit layers are disabled) on one physical device chosen as the other probes choose A.
//   1. Inventory: every queue family, and for a window surface the probe creates itself (xcb; XWayland on a Wayland
//      session) present support per family, formats, present modes, image counts and supportedUsageFlags.
//   2. Present from another family X, on a swapchain made as the layer would leave a game's (COLOR_ATTACHMENT |
//      TRANSFER_DST, plus TRANSFER_SRC for the readbacks). G renders a frame and copies it to a host-visible buffer (the
//      frame "from the other GPU"); X copies the buffer into the acquired swapchain image and presents. Swapchain
//      CONCURRENT over {G, X}, then EXCLUSIVE with explicit buffer ownership transfers; each also with G and X presenting
//      alternate frames, and with G rendering into the swapchain image itself and X presenting it (the layer's path for
//      A's own frames; EXCLUSIVE with an image release / acquire). Readbacks before the present prove the frame arrived.
//   3. Timing: a calibrated graphics backlog (fragment-heavy draws, about 20 ms per batch, 3 batches) is queued on G; the
//      copy of test 2 on X is submitted behind it. CPU submit-to-fence times: X alone, X behind the backlog, the same
//      copy on G behind the backlog, and the backlog with and without X's work; with VK_KHR_present_wait also submit to
//      vkWaitForPresentKHR.
//   4. Latency through the compositor is not measurable here and is reported as such.
// Verdict line: PRESENT_PROBE_VERDICT=own_queue_ok|own_queue_concurrent_but_slowed|own_queue_presents_but_serialised|
//               no_second_family|present_refused|fail|skip.
// Reading guide: docs/stage2b/background/present-probe.md.
#include <sched.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "logic.h"
#include "present_logic.h"
#include "report.h"
#include "shaders/backlog.frag.spv.h"
#include "shaders/backlog.vert.spv.h"
#include "vkh.h"
#include "xwindow.h"

using namespace wdbt;
namespace pl = wdbt::pp;

namespace {

constexpr const char* kVerdictKey = "PRESENT_PROBE_VERDICT";

// ---- Entry points beyond tools/common ---------------------------------------------------------------------------------

#define PP_INSTANCE_FNS(X)                      \
    X(vkGetPhysicalDeviceSurfaceSupportKHR)     \
    X(vkGetPhysicalDeviceSurfaceCapabilitiesKHR) \
    X(vkGetPhysicalDeviceSurfaceFormatsKHR)     \
    X(vkGetPhysicalDeviceSurfacePresentModesKHR) \
    X(vkDestroySurfaceKHR)                      \
    X(vkCreateHeadlessSurfaceEXT)               \
    X(vkCreateDebugUtilsMessengerEXT)           \
    X(vkDestroyDebugUtilsMessengerEXT)          \
    X(vkGetPhysicalDeviceFormatProperties)

#define PP_DEVICE_FNS(X)           \
    X(vkCreateSwapchainKHR)        \
    X(vkDestroySwapchainKHR)       \
    X(vkGetSwapchainImagesKHR)     \
    X(vkAcquireNextImageKHR)       \
    X(vkQueuePresentKHR)           \
    X(vkCmdCopyBufferToImage)      \
    X(vkCmdCopyImageToBuffer)      \
    X(vkCmdClearColorImage)        \
    X(vkCreateRenderPass)          \
    X(vkDestroyRenderPass)         \
    X(vkCreateFramebuffer)         \
    X(vkDestroyFramebuffer)        \
    X(vkCreateImageView)           \
    X(vkDestroyImageView)          \
    X(vkCreateGraphicsPipelines)   \
    X(vkCmdBeginRenderPass)        \
    X(vkCmdEndRenderPass)          \
    X(vkCmdDraw)                   \
    X(vkCmdClearAttachments)       \
    X(vkGetFenceStatus)            \
    X(vkQueueWaitIdle)             \
    X(vkWaitForPresentKHR)

struct PpFns {
#define X(n) PFN_##n n = nullptr;
    PP_INSTANCE_FNS(X)
    PP_DEVICE_FNS(X)
#undef X
    PFN_vkVoidFunction vkCreateXcbSurfaceKHR = nullptr;
};
PpFns pf;

// Hand-declared VkXcbSurfaceCreateInfoKHR (vulkan_xcb.h needs the xcb headers).
struct XcbSurfaceCreateInfo {
    VkStructureType sType;
    const void* pNext;
    VkFlags flags;
    void* connection;
    uint32_t window;
};
constexpr VkStructureType kXcbSurfaceCreateInfoType = static_cast<VkStructureType>(1000005000);

// Comma-separated list builder ("" + "," + item concatenations trip GCC 12's bogus -Wrestrict, GCC bug 105329).
void append_item(std::string& list, const std::string& item) {
    if (!list.empty()) list += ',';
    list += item;
}

// ---- Names ------------------------------------------------------------------------------------------------------------

std::string flag_names(uint32_t f, const std::vector<std::pair<uint32_t, const char*>>& names) {
    std::string s;
    for (const auto& [bit, n] : names)
        if (f & bit) { s += s.empty() ? "" : "|"; s += n; f &= ~bit; }
    if (f) {
        char b[24];
        std::snprintf(b, sizeof b, "%s0x%x", s.empty() ? "" : "|", f);
        s += b;
    }
    return s.empty() ? "none" : s;
}

std::string queue_flags(uint32_t f) {
    return flag_names(f, {{VK_QUEUE_GRAPHICS_BIT, "GRAPHICS"}, {VK_QUEUE_COMPUTE_BIT, "COMPUTE"}, {VK_QUEUE_TRANSFER_BIT, "TRANSFER"},
                          {VK_QUEUE_SPARSE_BINDING_BIT, "SPARSE_BINDING"}, {VK_QUEUE_PROTECTED_BIT, "PROTECTED"},
                          {0x20, "VIDEO_DECODE"}, {0x40, "VIDEO_ENCODE"}, {0x100, "OPTICAL_FLOW"}});
}

std::string usage_flags(uint32_t f) {
    return flag_names(f, {{VK_IMAGE_USAGE_TRANSFER_SRC_BIT, "TRANSFER_SRC"}, {VK_IMAGE_USAGE_TRANSFER_DST_BIT, "TRANSFER_DST"},
                          {VK_IMAGE_USAGE_SAMPLED_BIT, "SAMPLED"}, {VK_IMAGE_USAGE_STORAGE_BIT, "STORAGE"},
                          {VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, "COLOR_ATTACHMENT"},
                          {VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, "DEPTH_STENCIL_ATTACHMENT"},
                          {VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT, "TRANSIENT_ATTACHMENT"},
                          {VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT, "INPUT_ATTACHMENT"}});
}

const char* present_mode_name(VkPresentModeKHR m) {
    switch (m) {
        case VK_PRESENT_MODE_IMMEDIATE_KHR: return "IMMEDIATE";
        case VK_PRESENT_MODE_MAILBOX_KHR: return "MAILBOX";
        case VK_PRESENT_MODE_FIFO_KHR: return "FIFO";
        case VK_PRESENT_MODE_FIFO_RELAXED_KHR: return "FIFO_RELAXED";
        default: return "OTHER";
    }
}

std::string format_name(VkFormat f) {
    switch (f) {
        case VK_FORMAT_B8G8R8A8_UNORM: return "B8G8R8A8_UNORM";
        case VK_FORMAT_B8G8R8A8_SRGB: return "B8G8R8A8_SRGB";
        case VK_FORMAT_R8G8B8A8_UNORM: return "R8G8B8A8_UNORM";
        case VK_FORMAT_R8G8B8A8_SRGB: return "R8G8B8A8_SRGB";
        case VK_FORMAT_A2R10G10B10_UNORM_PACK32: return "A2R10G10B10_UNORM_PACK32";
        case VK_FORMAT_A2B10G10R10_UNORM_PACK32: return "A2B10G10R10_UNORM_PACK32";
        case VK_FORMAT_R16G16B16A16_SFLOAT: return "R16G16B16A16_SFLOAT";
        case VK_FORMAT_R5G6B5_UNORM_PACK16: return "R5G6B5_UNORM_PACK16";
        default: return "format" + std::to_string(static_cast<int>(f));
    }
}

// Bytes per texel of the swapchain formats the probe can copy; 0 for anything else.
uint32_t texel_bytes(VkFormat f) {
    switch (f) {
        case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_B8G8R8A8_SRGB: case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SRGB:
        case VK_FORMAT_A2R10G10B10_UNORM_PACK32: case VK_FORMAT_A2B10G10R10_UNORM_PACK32: return 4;
        case VK_FORMAT_R16G16B16A16_SFLOAT: return 8;
        default: return 0;
    }
}

// ---- Validation messages (only with --validation) ---------------------------------------------------------------------

std::atomic<uint32_t> g_val_errors{0}, g_val_warnings{0};

VKAPI_ATTR VkBool32 VKAPI_CALL on_validation(VkDebugUtilsMessageSeverityFlagBitsEXT sev, VkDebugUtilsMessageTypeFlagsEXT,
                                             const VkDebugUtilsMessengerCallbackDataEXT* d, void*) {
    const bool err = sev >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
    const uint32_t n = err ? ++g_val_errors : ++g_val_warnings;
    if (n <= 8)
        Reporter::get().line("VALIDATION %s: %.600s", err ? "ERROR" : "WARNING", d && d->pMessage ? d->pMessage : "?");
    return VK_FALSE;
}

// ---- Small RAII wrappers ----------------------------------------------------------------------------------------------

struct Buf {
    Device* d = nullptr;
    VkBuffer b = VK_NULL_HANDLE;
    VkDeviceMemory m = VK_NULL_HANDLE;
    void* p = nullptr;
    VkDeviceSize size = 0;
    VkMemoryPropertyFlags props = 0;
    Buf() = default;
    Buf(const Buf&) = delete;
    Buf& operator=(const Buf&) = delete;
    ~Buf() {
        if (!d || d->poisoned) return;
        if (b) vkf.vkDestroyBuffer(d->dev, b, nullptr);
        if (m) vkf.vkFreeMemory(d->dev, m, nullptr);
    }
    void invalidate() const {
        if (props & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) return;
        VkMappedMemoryRange r = sinit<VkMappedMemoryRange>(VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE);
        r.memory = m;
        r.size = VK_WHOLE_SIZE;
        vkf.vkInvalidateMappedMemoryRanges(d->dev, 1, &r);
    }
    void flush() const {
        if (props & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) return;
        VkMappedMemoryRange r = sinit<VkMappedMemoryRange>(VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE);
        r.memory = m;
        r.size = VK_WHOLE_SIZE;
        vkf.vkFlushMappedMemoryRanges(d->dev, 1, &r);
    }
};

// Host-visible, persistently mapped buffer: the stand-in for a frame that arrived from the other GPU through host memory
// (cached memory preferred, as for readbacks). More than one distinct family makes it CONCURRENT.
void make_buf(Device& d, VkDeviceSize size, VkBufferUsageFlags usage, std::vector<uint32_t> fams, Buf* out) {
    std::sort(fams.begin(), fams.end());
    fams.erase(std::unique(fams.begin(), fams.end()), fams.end());
    out->d = &d;
    out->size = size;
    VkBufferCreateInfo bi = sinit<VkBufferCreateInfo>(VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO);
    bi.size = size;
    bi.usage = usage;
    bi.sharingMode = fams.size() > 1 ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE;
    if (fams.size() > 1) {
        bi.queueFamilyIndexCount = static_cast<uint32_t>(fams.size());
        bi.pQueueFamilyIndices = fams.data();
    }
    WDBT_VK(vkf.vkCreateBuffer(d.dev, &bi, nullptr, &out->b));
    VkMemoryRequirements mr{};
    vkf.vkGetBufferMemoryRequirements(d.dev, out->b, &mr);
    const int t = d.find_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0,
                              VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    if (t < 0) throw std::runtime_error("no host-visible coherent memory type for a buffer");
    out->props = d.mem.memoryTypes[t].propertyFlags;
    VkMemoryAllocateInfo ai = sinit<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = static_cast<uint32_t>(t);
    WDBT_VK(vkf.vkAllocateMemory(d.dev, &ai, nullptr, &out->m));
    WDBT_VK(vkf.vkBindBufferMemory(d.dev, out->b, out->m, 0));
    WDBT_VK(vkf.vkMapMemory(d.dev, out->m, 0, VK_WHOLE_SIZE, 0, &out->p));
}

struct Img {
    Device* d = nullptr;
    VkImage im = VK_NULL_HANDLE;
    VkDeviceMemory m = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    Img() = default;
    Img(const Img&) = delete;
    Img& operator=(const Img&) = delete;
    ~Img() {
        if (!d || d->poisoned) return;
        if (view) pf.vkDestroyImageView(d->dev, view, nullptr);
        if (im) vkf.vkDestroyImage(d->dev, im, nullptr);
        if (m) vkf.vkFreeMemory(d->dev, m, nullptr);
    }
};

// Device-local 2D image used by G only (exclusive).
void make_img(Device& d, uint32_t w, uint32_t h, VkFormat fmt, VkImageUsageFlags usage, bool with_view, Img* out) {
    out->d = &d;
    VkImageCreateInfo ii = sinit<VkImageCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO);
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = fmt;
    ii.extent = {w, h, 1};
    ii.mipLevels = 1;
    ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = usage;
    ii.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    WDBT_VK(vkf.vkCreateImage(d.dev, &ii, nullptr, &out->im));
    VkMemoryRequirements mr{};
    vkf.vkGetImageMemoryRequirements(d.dev, out->im, &mr);
    int t = d.find_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
    if (t < 0) t = d.find_type(mr.memoryTypeBits, 0, 0);
    if (t < 0) throw std::runtime_error("no memory type for an image");
    VkMemoryAllocateInfo ai = sinit<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = static_cast<uint32_t>(t);
    WDBT_VK(vkf.vkAllocateMemory(d.dev, &ai, nullptr, &out->m));
    WDBT_VK(vkf.vkBindImageMemory(d.dev, out->im, out->m, 0));
    if (with_view) {
        VkImageViewCreateInfo vi = sinit<VkImageViewCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO);
        vi.image = out->im;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = fmt;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        WDBT_VK(pf.vkCreateImageView(d.dev, &vi, nullptr, &out->view));
    }
}

void img_barrier(VkCommandBuffer cb, VkImage im, VkImageLayout from, VkImageLayout to, VkPipelineStageFlags ss, VkAccessFlags sa,
                 VkPipelineStageFlags ds, VkAccessFlags da, uint32_t sq = VK_QUEUE_FAMILY_IGNORED,
                 uint32_t dq = VK_QUEUE_FAMILY_IGNORED) {
    VkImageMemoryBarrier b = sinit<VkImageMemoryBarrier>(VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER);
    b.srcAccessMask = sa;
    b.dstAccessMask = da;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = sq;
    b.dstQueueFamilyIndex = dq;
    b.image = im;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkf.vkCmdPipelineBarrier(cb, ss, ds, 0, 0, nullptr, 0, nullptr, 1, &b);
}

void buf_barrier(VkCommandBuffer cb, VkBuffer buf, VkPipelineStageFlags ss, VkAccessFlags sa, VkPipelineStageFlags ds,
                 VkAccessFlags da, uint32_t sq = VK_QUEUE_FAMILY_IGNORED, uint32_t dq = VK_QUEUE_FAMILY_IGNORED) {
    VkBufferMemoryBarrier b = sinit<VkBufferMemoryBarrier>(VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER);
    b.srcAccessMask = sa;
    b.dstAccessMask = da;
    b.srcQueueFamilyIndex = sq;
    b.dstQueueFamilyIndex = dq;
    b.buffer = buf;
    b.size = VK_WHOLE_SIZE;
    vkf.vkCmdPipelineBarrier(cb, ss, ds, 0, 0, nullptr, 1, &b, 0, nullptr);
}

struct Wait {
    VkSemaphore s;
    VkPipelineStageFlags stage;
};

VkResult submit_on(VkQueue q, VkCommandBuffer cb, const std::vector<Wait>& waits, VkSemaphore signal, VkFence fence) {
    std::vector<VkSemaphore> ws;
    std::vector<VkPipelineStageFlags> st;
    for (const Wait& w : waits) { ws.push_back(w.s); st.push_back(w.stage); }
    VkSubmitInfo si = sinit<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
    si.waitSemaphoreCount = static_cast<uint32_t>(ws.size());
    si.pWaitSemaphores = ws.data();
    si.pWaitDstStageMask = st.data();
    si.commandBufferCount = cb ? 1 : 0;
    si.pCommandBuffers = &cb;
    si.signalSemaphoreCount = signal ? 1 : 0;
    si.pSignalSemaphores = &signal;
    return vkf.vkQueueSubmit(q, 1, &si, fence);
}

// ---- Probe context ----------------------------------------------------------------------------------------------------

struct Queue {
    uint32_t fam = 0;
    VkQueue q = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    uint32_t flags = 0, ts_bits = 0;
    bool self_test = false;  // X is G's own queue (--self-test-same-queue): code-path check only
};

struct Opts {
    uint32_t win_w = 2560, win_h = 1440;
    uint32_t frames = 60, verify_every = 4;
    uint32_t samples = 200, batches = 3;
    uint32_t bl_w = 2560, bl_h = 1440;
    double batch_ms = 20.0;
    double t2_deadline_s = 20, t3_deadline_s = 120;
    std::string present_mode = "auto";
    bool self_test = false, no_timing = false;
};

// The run's time budget: what is left of the watchdog (less a margin for teardown and the verdict), shared between the
// sub-tests still to come by weight (a test 2 run 1, a test 3 run 4), each capped by its own --t2/--t3-deadline.
struct Budget {
    uint64_t end_ns = 0;
    double weight_left = 0;
    double take(double weight, double cap_s) {
        const double left = end_ns > now_ns() ? static_cast<double>(end_ns - now_ns()) / 1e9 : 0.0;
        const double d = pl::share_deadline(left, weight, weight_left, cap_s, 5.0);
        weight_left = std::max(0.0, weight_left - weight);
        return d;
    }
};
constexpr double kT2Weight = 1, kT3Weight = 4;

struct Ctx {
    Opts o;
    Budget budget;
    Device dev;  // adopted: created here with G plus the candidate queues, so tools/common's helpers apply
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    std::string surface_kind = "none";
    ppwin::XWindow* win = nullptr;
    std::vector<VkQueueFamilyProperties> qf;
    std::vector<pl::QFam> fams;
    pl::QueuePlan plan;
    Queue g;
    std::vector<Queue> xs;  // candidate X queues (or G's queue under --self-test-same-queue)
    VkSurfaceCapabilitiesKHR caps{};
    VkSurfaceFormatKHR sfmt{};
    VkPresentModeKHR pmode = VK_PRESENT_MODE_FIFO_KHR;
    bool usage_dst = false;     // TRANSFER_DST allowed on swapchain images: the copy-in is possible at all
    bool usage_src = false;     // TRANSFER_SRC allowed on swapchain images: readback verification possible
    bool offscreen_rt = false;  // the swapchain format is a colour attachment format (test 2 draws; else clears)
    bool present_wait = false;  // VK_KHR_present_id + VK_KHR_present_wait enabled
    std::string swap_extent;    // of the last swapchain made, for the summary
    std::string swap_mismatch;  // the first swapchain extent that differed from the requested window ("" = none)
};

void destroy_queue_pools(Ctx& cx) {
    if (!cx.dev.dev || cx.dev.poisoned) return;
    for (Queue& x : cx.xs)
        if (x.pool) vkf.vkDestroyCommandPool(cx.dev.dev, x.pool, nullptr);
    cx.xs.clear();
}

VkCommandPool make_pool(Device& d, uint32_t fam) {
    VkCommandPoolCreateInfo pi = sinit<VkCommandPoolCreateInfo>(VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO);
    pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pi.queueFamilyIndex = fam;
    VkCommandPool p = VK_NULL_HANDLE;
    WDBT_VK(vkf.vkCreateCommandPool(d.dev, &pi, nullptr, &p));
    return p;
}

VkCommandBuffer alloc_cb(Device& d, VkCommandPool pool) {
    VkCommandBufferAllocateInfo ai = sinit<VkCommandBufferAllocateInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO);
    ai.commandPool = pool;
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 1;
    VkCommandBuffer cb = nullptr;
    WDBT_VK(vkf.vkAllocateCommandBuffers(d.dev, &ai, &cb));
    return cb;
}

// Creates the device: one queue of G and one of each candidate family X, VK_KHR_swapchain. The result is adopted into a
// tools/common Device (G is its queue and pool) so buffers, fences and timers work as in the other probes. The features
// DXVK and vkd3d-proton enable (buffer device address, descriptor indexing, timeline semaphores) are enabled when offered,
// so RADV's buffer-list and synchronisation paths resemble a game's; VK_KHR_present_id / _present_wait when offered, for
// test 3's present-wait series.
void create_device(Ctx& cx, const PhysDev& pd, double op_timeout_s) {
    Reporter& rep = Reporter::get();
    Device& d = cx.dev;
    d.label = "A";
    d.name = pd.name;
    d.bdf = pd.bdf();
    d.phys = pd.h;
    d.op_timeout_ns = static_cast<uint64_t>(op_timeout_s * 1e9);
    if (!pd.exts.count("VK_KHR_swapchain")) throw std::runtime_error("VK_KHR_swapchain not supported");
    VkPhysicalDeviceProperties2 p2 = sinit<VkPhysicalDeviceProperties2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2);
    vkf.vkGetPhysicalDeviceProperties2(d.phys, &p2);
    d.props = p2.properties;
    d.ts_period_ns = d.props.limits.timestampPeriod;
    VkPhysicalDeviceMemoryProperties2 m2 = sinit<VkPhysicalDeviceMemoryProperties2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2);
    vkf.vkGetPhysicalDeviceMemoryProperties2(d.phys, &m2);
    d.mem = m2.memoryProperties;

    // Feature query: Vulkan 1.2 core block, present id, present wait.
    auto v12 = sinit<VkPhysicalDeviceVulkan12Features>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES);
    auto pid = sinit<VkPhysicalDevicePresentIdFeaturesKHR>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR);
    auto pwt = sinit<VkPhysicalDevicePresentWaitFeaturesKHR>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR);
    const bool has_pw_exts = pd.exts.count("VK_KHR_present_id") && pd.exts.count("VK_KHR_present_wait");
    const bool v12_ok = pd.api >= VK_API_VERSION_1_2;
    auto f2 = sinit<VkPhysicalDeviceFeatures2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2);
    void** tail = &f2.pNext;
    if (v12_ok) { *tail = &v12; tail = &v12.pNext; }
    if (has_pw_exts) { *tail = &pid; tail = &pid.pNext; *tail = &pwt; tail = &pwt.pNext; }
    vkf.vkGetPhysicalDeviceFeatures2(d.phys, &f2);

    auto en12 = sinit<VkPhysicalDeviceVulkan12Features>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES);
    auto enid = sinit<VkPhysicalDevicePresentIdFeaturesKHR>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR);
    auto enwt = sinit<VkPhysicalDevicePresentWaitFeaturesKHR>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR);
    const void* chain = nullptr;
    std::string feats;
    if (v12_ok) {
        en12.bufferDeviceAddress = v12.bufferDeviceAddress;
        en12.descriptorIndexing = v12.descriptorIndexing;
        en12.timelineSemaphore = v12.timelineSemaphore;
        if (en12.bufferDeviceAddress) append_item(feats, "bufferDeviceAddress");
        if (en12.descriptorIndexing) append_item(feats, "descriptorIndexing");
        if (en12.timelineSemaphore) append_item(feats, "timelineSemaphore");
        en12.pNext = const_cast<void*>(chain);
        chain = &en12;
    }
    std::vector<const char*> exts{"VK_KHR_swapchain"};
    cx.present_wait = has_pw_exts && pid.presentId && pwt.presentWait;
    if (cx.present_wait) {
        exts.push_back("VK_KHR_present_id");
        exts.push_back("VK_KHR_present_wait");
        enid.presentId = VK_TRUE;
        enwt.presentWait = VK_TRUE;
        enid.pNext = const_cast<void*>(chain);
        enwt.pNext = &enid;
        chain = &enwt;
        append_item(feats, "presentId");
        append_item(feats, "presentWait");
    }
    rep.kv_s("pp_device_features_enabled", feats.empty() ? "none" : feats);
    rep.kv_b("pp_present_wait", cx.present_wait);

    std::vector<uint32_t> fam_list{static_cast<uint32_t>(cx.plan.g)};
    for (uint32_t f : cx.plan.x_present) fam_list.push_back(f);
    const float prio = 1.0f;
    std::vector<VkDeviceQueueCreateInfo> qis;
    for (uint32_t f : fam_list) {
        VkDeviceQueueCreateInfo qi = sinit<VkDeviceQueueCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO);
        qi.queueFamilyIndex = f;
        qi.queueCount = 1;
        qi.pQueuePriorities = &prio;
        qis.push_back(qi);
    }
    VkDeviceCreateInfo di = sinit<VkDeviceCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO);
    di.pNext = chain;
    di.queueCreateInfoCount = static_cast<uint32_t>(qis.size());
    di.pQueueCreateInfos = qis.data();
    di.enabledExtensionCount = static_cast<uint32_t>(exts.size());
    di.ppEnabledExtensionNames = exts.data();
    WDBT_VK(vkf.vkCreateDevice(d.phys, &di, nullptr, &d.dev));
    for (const char* e : exts) d.enabled.insert(e);

    cx.g.fam = static_cast<uint32_t>(cx.plan.g);
    vkf.vkGetDeviceQueue(d.dev, cx.g.fam, 0, &cx.g.q);
    cx.g.flags = cx.qf[cx.g.fam].queueFlags;
    cx.g.ts_bits = cx.qf[cx.g.fam].timestampValidBits;
    d.qfam = cx.g.fam;
    d.queue = cx.g.q;
    d.ts_valid_bits = cx.g.ts_bits;
    d.pool = make_pool(d, cx.g.fam);
    cx.g.pool = d.pool;
    d.fence = d.make_fence();
    for (uint32_t f : cx.plan.x_present) {
        Queue x;
        x.fam = f;
        vkf.vkGetDeviceQueue(d.dev, f, 0, &x.q);
        x.pool = make_pool(d, f);
        x.flags = cx.qf[f].queueFlags;
        x.ts_bits = cx.qf[f].timestampValidBits;
        cx.xs.push_back(x);
    }
    if (cx.o.self_test && cx.xs.empty()) {
        Queue x = cx.g;
        x.pool = make_pool(d, cx.g.fam);
        x.self_test = true;
        cx.xs.push_back(x);
    }
}

// ---- Swapchain --------------------------------------------------------------------------------------------------------

// Usage the layer leaves on a game's swapchain: the game's COLOR_ATTACHMENT plus the TRANSFER_DST the layer adds, and
// TRANSFER_SRC here for the readbacks. On RADV usage and sharing affect compression (DCC) and the modifier, so a probe
// swapchain without COLOR_ATTACHMENT could take a path the real one never does.
VkImageUsageFlags swap_usage(const Ctx& cx) {
    return VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | (cx.usage_src ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0);
}

struct Swap {
    Device* d = nullptr;
    VkSwapchainKHR sc = VK_NULL_HANDLE;
    std::vector<VkImage> imgs;
    std::vector<VkSemaphore> ready;   // per image: X's work done, present may go (reused once the image is acquired again)
    std::vector<VkSemaphore> gready;  // per image: G's render into the image done (g_render runs)
    std::vector<VkImageView> views;   // g_render runs
    std::vector<VkFramebuffer> fbs;
    VkExtent2D ext{};
    bool concurrent = false;
    std::string unusable;  // set instead of creating: the window cannot take a swapchain now (0x0), not a driver refusal
    Swap() = default;
    Swap(const Swap&) = delete;
    Swap& operator=(const Swap&) = delete;
    ~Swap() {
        if (!d || d->poisoned) return;
        vkf.vkDeviceWaitIdle(d->dev);
        for (VkFramebuffer f : fbs) pf.vkDestroyFramebuffer(d->dev, f, nullptr);
        for (VkImageView v : views) pf.vkDestroyImageView(d->dev, v, nullptr);
        for (VkSemaphore s : ready) vkf.vkDestroySemaphore(d->dev, s, nullptr);
        for (VkSemaphore s : gready) vkf.vkDestroySemaphore(d->dev, s, nullptr);
        if (sc) pf.vkDestroySwapchainKHR(d->dev, sc, nullptr);
    }
    // Views and framebuffers so G can render into the swapchain images with `rp`.
    void make_targets(VkRenderPass rp, VkFormat fmt) {
        for (VkImage im : imgs) {
            VkImageViewCreateInfo vi = sinit<VkImageViewCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO);
            vi.image = im;
            vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
            vi.format = fmt;
            vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            VkImageView v = VK_NULL_HANDLE;
            WDBT_VK(pf.vkCreateImageView(d->dev, &vi, nullptr, &v));
            views.push_back(v);
            VkFramebufferCreateInfo fi = sinit<VkFramebufferCreateInfo>(VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO);
            fi.renderPass = rp;
            fi.attachmentCount = 1;
            fi.pAttachments = &v;
            fi.width = ext.width;
            fi.height = ext.height;
            fi.layers = 1;
            VkFramebuffer f = VK_NULL_HANDLE;
            WDBT_VK(pf.vkCreateFramebuffer(d->dev, &fi, nullptr, &f));
            fbs.push_back(f);
            gready.push_back(d->make_semaphore(false));
        }
    }
};

// A minimised or unmapped window reports a 0x0 current extent, and a swapchain of that size is invalid usage: wait up to
// two seconds for a usable size, then report the window as unusable rather than calling the driver.
VkResult make_swap(Ctx& cx, bool concurrent, std::vector<uint32_t> fams, Swap* s) {
    Device& d = cx.dev;
    s->d = &d;
    const uint64_t give_up = now_ns() + 2000000000ull;
    for (;;) {
        WDBT_VK(pf.vkGetPhysicalDeviceSurfaceCapabilitiesKHR(d.phys, cx.surface, &cx.caps));
        if (cx.caps.currentExtent.width != 0 && cx.caps.currentExtent.height != 0) break;
        if (now_ns() > give_up) {
            s->unusable = "window not visible: the surface reports a 0x0 extent";
            return VK_SUCCESS;
        }
        if (cx.win) cx.win->pump();
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    const VkSurfaceCapabilitiesKHR& c = cx.caps;
    VkExtent2D ext = c.currentExtent;
    if (ext.width == 0xFFFFFFFFu) {
        ext.width = std::clamp(cx.o.win_w, c.minImageExtent.width, c.maxImageExtent.width);
        ext.height = std::clamp(cx.o.win_h, c.minImageExtent.height, c.maxImageExtent.height);
    }
    s->ext = ext;
    cx.swap_extent = std::to_string(ext.width) + "x" + std::to_string(ext.height);
    if (cx.surface_kind.rfind("xcb", 0) == 0 && (ext.width != cx.o.win_w || ext.height != cx.o.win_h) && cx.swap_mismatch.empty()) {
        cx.swap_mismatch = cx.swap_extent;
        Reporter::get().line("NOTE swapchain %s, not the requested %ux%u window: the verdict will be inconclusive", cx.swap_extent.c_str(),
                 cx.o.win_w, cx.o.win_h);
    }
    std::sort(fams.begin(), fams.end());
    fams.erase(std::unique(fams.begin(), fams.end()), fams.end());
    s->concurrent = concurrent && fams.size() > 1;
    VkSwapchainCreateInfoKHR ci = sinit<VkSwapchainCreateInfoKHR>(VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR);
    ci.surface = cx.surface;
    ci.minImageCount = std::max(c.minImageCount, 3u);
    if (c.maxImageCount) ci.minImageCount = std::min(ci.minImageCount, c.maxImageCount);
    ci.imageFormat = cx.sfmt.format;
    ci.imageColorSpace = cx.sfmt.colorSpace;
    ci.imageExtent = ext;
    ci.imageArrayLayers = 1;
    ci.imageUsage = swap_usage(cx);
    ci.imageSharingMode = s->concurrent ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE;
    if (s->concurrent) {
        ci.queueFamilyIndexCount = static_cast<uint32_t>(fams.size());
        ci.pQueueFamilyIndices = fams.data();
    }
    ci.preTransform = c.currentTransform;
    ci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    for (VkCompositeAlphaFlagBitsKHR a : {VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR,
                                          VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR, VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR})
        if (c.supportedCompositeAlpha & a) { ci.compositeAlpha = a; break; }
    ci.presentMode = cx.pmode;
    ci.clipped = VK_TRUE;
    const VkResult r = pf.vkCreateSwapchainKHR(d.dev, &ci, nullptr, &s->sc);
    if (r != VK_SUCCESS) return r;
    uint32_t n = 0;
    WDBT_VK(pf.vkGetSwapchainImagesKHR(d.dev, s->sc, &n, nullptr));
    s->imgs.resize(n);
    WDBT_VK(pf.vkGetSwapchainImagesKHR(d.dev, s->sc, &n, s->imgs.data()));
    for (uint32_t i = 0; i < n; ++i) s->ready.push_back(d.make_semaphore(false));
    return VK_SUCCESS;
}

// The copy-in as the layer would record it on a queue that may lack graphics: TRANSFER stages and accesses only (legal on
// any transfer-capable family), the acquire semaphore waited at TRANSFER so the layout transition waits for it, the old
// contents discarded (UNDEFINED, so an EXCLUSIVE swapchain image needs no ownership transfer), and the whole image copied
// (always within minImageTransferGranularity). With `rb` the image is read back before the present.
void record_copy_in(VkCommandBuffer cb, VkImage im, VkExtent2D ext, VkBuffer src, VkBuffer rb) {
    img_barrier(cb, im, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    VkBufferImageCopy rg{};
    rg.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    rg.imageExtent = {ext.width, ext.height, 1};
    pf.vkCmdCopyBufferToImage(cb, src, im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rg);
    if (rb) {
        img_barrier(cb, im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT,
                    VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        pf.vkCmdCopyImageToBuffer(cb, im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb, 1, &rg);
        buf_barrier(cb, rb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                    VK_ACCESS_HOST_READ_BIT);
        img_barrier(cb, im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                    VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0);
    } else {
        img_barrier(cb, im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_PIPELINE_STAGE_TRANSFER_BIT,
                    VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0);
    }
}

// Presents image idx after `wait`; with present_id != 0 the present carries that VK_KHR_present_id value.
VkResult present_on(VkQueue q, Swap& s, uint32_t idx, VkSemaphore wait, uint64_t present_id = 0) {
    VkResult per = VK_SUCCESS;
    VkPresentInfoKHR pi = sinit<VkPresentInfoKHR>(VK_STRUCTURE_TYPE_PRESENT_INFO_KHR);
    auto pid = sinit<VkPresentIdKHR>(VK_STRUCTURE_TYPE_PRESENT_ID_KHR);
    if (present_id) {
        pid.swapchainCount = 1;
        pid.pPresentIds = &present_id;
        pi.pNext = &pid;
    }
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &wait;
    pi.swapchainCount = 1;
    pi.pSwapchains = &s.sc;
    pi.pImageIndices = &idx;
    pi.pResults = &per;
    const VkResult r = pf.vkQueuePresentKHR(q, &pi);
    return r != VK_SUCCESS ? r : per;
}

std::string res_name(VkResult r) {
    switch (r) {
        case VK_SUBOPTIMAL_KHR: return "VK_SUBOPTIMAL_KHR";
        case VK_ERROR_OUT_OF_DATE_KHR: return "VK_ERROR_OUT_OF_DATE_KHR";
        case VK_ERROR_SURFACE_LOST_KHR: return "VK_ERROR_SURFACE_LOST_KHR";
        case VK_ERROR_NATIVE_WINDOW_IN_USE_KHR: return "VK_ERROR_NATIVE_WINDOW_IN_USE_KHR";
        case VK_ERROR_FULL_SCREEN_EXCLUSIVE_MODE_LOST_EXT: return "VK_ERROR_FULL_SCREEN_EXCLUSIVE_MODE_LOST_EXT";
        default: break;
    }
    const char* n = vk_result_name(r);
    return std::strcmp(n, "VK_RESULT_?") ? n : "VkResult(" + std::to_string(static_cast<int>(r)) + ")";
}

// ---- Test 1: inventory ------------------------------------------------------------------------------------------------

void inventory(Ctx& cx, const PhysDev& pd) {
    Reporter& rep = Reporter::get();
    rep.line("== test 1: inventory ==");
    VkPhysicalDeviceDriverProperties dp = sinit<VkPhysicalDeviceDriverProperties>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES);
    VkPhysicalDeviceProperties2 p2 = sinit<VkPhysicalDeviceProperties2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2);
    p2.pNext = &dp;
    vkf.vkGetPhysicalDeviceProperties2(pd.h, &p2);
    rep.kv_s("pp_device", pd.name);
    rep.kv_s("pp_device_bdf", pd.has_pci ? pd.bdf() : "n/a");
    rep.kv_s("pp_driver", std::string(dp.driverName) + " " + dp.driverInfo);
    rep.kv_s("pp_api", std::to_string(VK_API_VERSION_MAJOR(pd.api)) + "." + std::to_string(VK_API_VERSION_MINOR(pd.api)) + "." +
                           std::to_string(VK_API_VERSION_PATCH(pd.api)));
    uint32_t n = 0;
    vkf.vkGetPhysicalDeviceQueueFamilyProperties(pd.h, &n, nullptr);
    cx.qf.resize(n);
    vkf.vkGetPhysicalDeviceQueueFamilyProperties(pd.h, &n, cx.qf.data());
    cx.qf.resize(n);
    rep.kv_u("pp_queue_families", n);
    for (uint32_t i = 0; i < n; ++i) {
        const VkQueueFamilyProperties& q = cx.qf[i];
        VkBool32 sup = VK_FALSE;
        VkResult sr = VK_SUCCESS;
        if (cx.surface) sr = pf.vkGetPhysicalDeviceSurfaceSupportKHR(pd.h, i, cx.surface, &sup);
        const std::string p = "pp_qf" + std::to_string(i);
        const VkExtent3D& g = q.minImageTransferGranularity;
        rep.kv_s(p + "_flags", queue_flags(q.queueFlags));
        rep.kv_u(p + "_count", q.queueCount);
        rep.kv_u(p + "_timestamp_valid_bits", q.timestampValidBits);
        rep.kv_s(p + "_min_image_transfer_granularity", std::to_string(g.width) + "x" + std::to_string(g.height) + "x" +
                                                            std::to_string(g.depth));
        if (!cx.surface) rep.kv_s(p + "_present", "unknown_no_surface");
        else if (sr != VK_SUCCESS) rep.kv_s(p + "_present", "error:" + res_name(sr));
        else rep.kv_b(p + "_present", sup == VK_TRUE);
        cx.fams.push_back({i, q.queueFlags, q.queueCount, sr == VK_SUCCESS && sup == VK_TRUE});
    }
    cx.plan = pl::plan_queues(cx.fams);
    std::string xs, xn;
    for (uint32_t f : cx.plan.x_present) append_item(xs, std::to_string(f));
    for (uint32_t f : cx.plan.x_nopresent) append_item(xn, std::to_string(f));
    rep.kv_s("pp_graphics_family", cx.plan.g < 0 ? "none" : std::to_string(cx.plan.g));
    rep.kv_s("pp_candidate_families_presenting", xs.empty() ? "none" : xs);
    rep.kv_s("pp_other_transfer_families_not_presenting", xn.empty() ? "none" : xn);
    rep.line("  G = family %d (the family a game presents on); candidates for the layer's own queue: %s; transfer-capable "
             "but no present support: %s", cx.plan.g, xs.empty() ? "none" : xs.c_str(), xn.empty() ? "none" : xn.c_str());

    if (!cx.surface) return;
    VkSurfaceCapabilitiesKHR& c = cx.caps;
    WDBT_VK(pf.vkGetPhysicalDeviceSurfaceCapabilitiesKHR(pd.h, cx.surface, &c));
    rep.kv_s("pp_surface_current_extent", std::to_string(c.currentExtent.width) + "x" + std::to_string(c.currentExtent.height));
    rep.kv_s("pp_surface_min_extent", std::to_string(c.minImageExtent.width) + "x" + std::to_string(c.minImageExtent.height));
    rep.kv_s("pp_surface_max_extent", std::to_string(c.maxImageExtent.width) + "x" + std::to_string(c.maxImageExtent.height));
    rep.kv_u("pp_surface_min_images", c.minImageCount);
    rep.kv_u("pp_surface_max_images", c.maxImageCount);  // 0 = no limit
    rep.kv_s("pp_surface_usage", usage_flags(c.supportedUsageFlags));
    rep.kv_b("pp_surface_usage_transfer_dst", (c.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT) != 0);
    rep.kv_b("pp_surface_usage_transfer_src", (c.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0);
    cx.usage_src = (c.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0;
    cx.usage_dst = (c.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT) != 0;
    rep.kv_s("pp_swapchain_usage", usage_flags(swap_usage(cx)));  // what tests 2 and 3 create: the layer's usage

    WDBT_VK(pf.vkGetPhysicalDeviceSurfaceFormatsKHR(pd.h, cx.surface, &n, nullptr));
    std::vector<VkSurfaceFormatKHR> fmts(n);
    WDBT_VK(pf.vkGetPhysicalDeviceSurfaceFormatsKHR(pd.h, cx.surface, &n, fmts.data()));
    fmts.resize(n);
    std::string fl;
    for (const VkSurfaceFormatKHR& f : fmts) {
        std::string e = format_name(f.format);
        if (f.colorSpace) {
            e += ":cs";
            e += std::to_string(f.colorSpace);
        }
        append_item(fl, e);
    }
    rep.kv_s("pp_surface_formats", fl);
    // A 4-byte UNORM format if offered (what the games on the target used), else the first copyable one.
    bool found = false;
    for (VkFormat want : {VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_A2R10G10B10_UNORM_PACK32,
                          VK_FORMAT_A2B10G10R10_UNORM_PACK32}) {
        for (const VkSurfaceFormatKHR& f : fmts)
            if (f.format == want && f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) { cx.sfmt = f; found = true; break; }
        if (found) break;
    }
    for (const VkSurfaceFormatKHR& f : fmts)
        if (!found && texel_bytes(f.format)) { cx.sfmt = f; found = true; }
    if (!found) throw std::runtime_error("the surface offers no format the probe can copy");
    VkFormatProperties fp{};
    pf.vkGetPhysicalDeviceFormatProperties(pd.h, cx.sfmt.format, &fp);
    cx.offscreen_rt = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) != 0;

    WDBT_VK(pf.vkGetPhysicalDeviceSurfacePresentModesKHR(pd.h, cx.surface, &n, nullptr));
    std::vector<VkPresentModeKHR> modes(n);
    WDBT_VK(pf.vkGetPhysicalDeviceSurfacePresentModesKHR(pd.h, cx.surface, &n, modes.data()));
    modes.resize(n);
    std::string ml;
    for (VkPresentModeKHR m : modes) append_item(ml, std::string(present_mode_name(m)));
    rep.kv_s("pp_surface_present_modes", ml);
    // auto: IMMEDIATE, else MAILBOX, else FIFO. Neither test needs vblank pacing, and FIFO behind a hidden or covered
    // Xwayland window runs at about one frame a second (no frame callbacks), which would turn deadlines into results.
    std::vector<VkPresentModeKHR> order;
    if (cx.o.present_mode == "auto") order = {VK_PRESENT_MODE_IMMEDIATE_KHR, VK_PRESENT_MODE_MAILBOX_KHR};
    else if (cx.o.present_mode == "mailbox") order = {VK_PRESENT_MODE_MAILBOX_KHR};
    else if (cx.o.present_mode == "immediate") order = {VK_PRESENT_MODE_IMMEDIATE_KHR};
    cx.pmode = VK_PRESENT_MODE_FIFO_KHR;
    for (VkPresentModeKHR m : order)
        if (std::find(modes.begin(), modes.end(), m) != modes.end()) { cx.pmode = m; break; }
    rep.kv_s("pp_tested_format", format_name(cx.sfmt.format));
    rep.kv_s("pp_tested_present_mode", present_mode_name(cx.pmode));
}

// ---- Test 2: present from another family ------------------------------------------------------------------------------

// x_only: X copies and presents every frame. alternate: G copies and presents the even frames (AFR). g_render: G renders
// every frame into the swapchain image itself and X presents it, which is the layer's path for the frames A renders.
enum class T2Mode { XOnly, Alternate, GRender };

const char* t2_mode_name(T2Mode m) {
    switch (m) {
        case T2Mode::XOnly: return "x_only";
        case T2Mode::Alternate: return "alternate";
        case T2Mode::GRender: break;
    }
    return "g_render_x_present";
}

struct T2 {
    pl::T2Counts c;
    bool out_of_date = false;  // acquire or present said OUT_OF_DATE: the caller recreates the swapchain once
    bool recreated = false;
    uint32_t suboptimal = 0;
    double seconds = 0;
    std::string first_error, note;
    pl::T2Outcome outcome = pl::T2Outcome::Broken;
};

// Renders the frame on G: a clear plus a rectangle that moves with the frame number (vkCmdClearAttachments in a render
// pass), or a plain clear when the format is not a colour-attachment format. The same pattern goes into the offscreen
// image (the reference, and the frame "from B") or, with rp_present, straight into a swapchain image.
struct FrameSource {
    Device* d = nullptr;
    Img img;
    VkRenderPass rp = VK_NULL_HANDLE;          // into img, ends TRANSFER_SRC_OPTIMAL
    VkRenderPass rp_present = VK_NULL_HANDLE;  // into a swapchain image, ends PRESENT_SRC_KHR
    VkFramebuffer fb = VK_NULL_HANDLE;
    VkExtent2D ext{};
    bool rt = false;
    FrameSource() = default;
    FrameSource(const FrameSource&) = delete;
    FrameSource& operator=(const FrameSource&) = delete;
    ~FrameSource() {
        if (!d || d->poisoned) return;
        if (fb) pf.vkDestroyFramebuffer(d->dev, fb, nullptr);
        if (rp) pf.vkDestroyRenderPass(d->dev, rp, nullptr);
        if (rp_present) pf.vkDestroyRenderPass(d->dev, rp_present, nullptr);
    }
    static VkRenderPass make_rp(Device& dev, VkFormat fmt, VkImageLayout final_layout, VkPipelineStageFlags after,
                                VkAccessFlags after_access) {
        VkAttachmentDescription at{};
        at.format = fmt;
        at.samples = VK_SAMPLE_COUNT_1_BIT;
        at.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        at.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        at.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        at.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        at.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        at.finalLayout = final_layout;
        VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        VkSubpassDescription sp{};
        sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        sp.colorAttachmentCount = 1;
        sp.pColorAttachments = &ref;
        // The incoming dependency starts at COLOR_ATTACHMENT_OUTPUT, where a swapchain image's acquire semaphore is waited,
        // so the UNDEFINED -> attachment transition happens after the acquire.
        VkSubpassDependency deps[2] = {
            {VK_SUBPASS_EXTERNAL, 0, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
             VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, 0},
            {0, VK_SUBPASS_EXTERNAL, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, after, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
             after_access, 0}};
        VkRenderPassCreateInfo ri = sinit<VkRenderPassCreateInfo>(VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO);
        ri.attachmentCount = 1;
        ri.pAttachments = &at;
        ri.subpassCount = 1;
        ri.pSubpasses = &sp;
        ri.dependencyCount = 2;
        ri.pDependencies = deps;
        VkRenderPass r = VK_NULL_HANDLE;
        WDBT_VK(pf.vkCreateRenderPass(dev.dev, &ri, nullptr, &r));
        return r;
    }
    void create(Device& dev, VkFormat fmt, VkExtent2D e, bool render_target) {
        d = &dev;
        ext = e;
        rt = render_target;
        make_img(dev, e.width, e.height, fmt,
                 VK_IMAGE_USAGE_TRANSFER_SRC_BIT | (rt ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : VK_IMAGE_USAGE_TRANSFER_DST_BIT), rt,
                 &img);
        if (!rt) return;
        rp = make_rp(dev, fmt, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        rp_present = make_rp(dev, fmt, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0);
        VkFramebufferCreateInfo fi = sinit<VkFramebufferCreateInfo>(VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO);
        fi.renderPass = rp;
        fi.attachmentCount = 1;
        fi.pAttachments = &img.view;
        fi.width = e.width;
        fi.height = e.height;
        fi.layers = 1;
        WDBT_VK(pf.vkCreateFramebuffer(dev.dev, &fi, nullptr, &fb));
    }
    static float chan(uint32_t v) { return static_cast<float>(v % 256u) / 255.0f; }
    void draw(VkCommandBuffer cb, VkRenderPass pass, VkFramebuffer target, uint32_t frame) const {
        VkClearValue bg{};
        bg.color = {{chan(frame * 37u), chan(frame * 11u + 64u), chan(200u), 1.0f}};
        VkRenderPassBeginInfo bi = sinit<VkRenderPassBeginInfo>(VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO);
        bi.renderPass = pass;
        bi.framebuffer = target;
        bi.renderArea = {{0, 0}, ext};
        bi.clearValueCount = 1;
        bi.pClearValues = &bg;
        pf.vkCmdBeginRenderPass(cb, &bi, VK_SUBPASS_CONTENTS_INLINE);
        VkClearAttachment ca{};
        ca.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        ca.colorAttachment = 0;
        ca.clearValue.color = {{1.0f, chan(frame * 53u), 0.0f, 1.0f}};
        const uint32_t w = std::max(1u, ext.width / 4), h = std::max(1u, ext.height / 4);
        const uint32_t x = (frame * 97u) % std::max(1u, ext.width - w + 1), y = (frame * 61u) % std::max(1u, ext.height - h + 1);
        VkClearRect rect{{{static_cast<int32_t>(x), static_cast<int32_t>(y)}, {w, h}}, 0, 1};
        pf.vkCmdClearAttachments(cb, 1, &ca, 1, &rect);
        pf.vkCmdEndRenderPass(cb);
    }
    // Leaves the offscreen image in TRANSFER_SRC_OPTIMAL with the frame's pattern.
    void record(VkCommandBuffer cb, uint32_t frame) {
        if (rt) {
            draw(cb, rp, fb, frame);
            return;
        }
        VkClearColorValue bg{{chan(frame * 37u), chan(frame * 11u + 64u), chan(200u), 1.0f}};
        img_barrier(cb, img.im, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                    VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
        const VkImageSubresourceRange r{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        pf.vkCmdClearColorImage(cb, img.im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &bg, 1, &r);
        img_barrier(cb, img.im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                    VK_ACCESS_TRANSFER_READ_BIT);
    }
};

// One attempt of a test 2 run: N frames on one swapchain until done, the deadline, an error, or OUT_OF_DATE.
// `x == nullptr`: G does everything (the G-only control).
void run_t2_once(Ctx& cx, Queue* x, bool concurrent, T2Mode mode, const std::string& tag, uint64_t deadline, T2& r) {
    Reporter& rep = Reporter::get();
    Device& d = cx.dev;
    r.c.want = cx.o.frames;
    r.c.verify_possible = cx.usage_src;
    std::vector<uint32_t> fams{cx.g.fam};
    if (x) fams.push_back(x->fam);
    const bool two = x && x->fam != cx.g.fam;
    const bool excl_xfer = two && !concurrent;  // EXCLUSIVE with distinct families: explicit ownership transfers
    const bool g_render = x && mode == T2Mode::GRender;

    Swap sw;
    const VkResult sr = make_swap(cx, concurrent, fams, &sw);
    if (!sw.unusable.empty()) {
        r.c.window_unusable = true;
        r.first_error = sw.unusable;
        rep.line("  %s: %s", tag.c_str(), sw.unusable.c_str());
        return;
    }
    if (sr != VK_SUCCESS) {
        r.c.swap_refused = true;
        r.first_error = "vkCreateSwapchainKHR: " + res_name(sr);
        rep.line("  %s: swapchain creation refused: %s", tag.c_str(), res_name(sr).c_str());
        rep.kv_s(tag + "_swapchain", "refused:" + res_name(sr));
        return;
    }
    r.c.swap_created = true;
    const uint32_t bpp = texel_bytes(cx.sfmt.format);
    const VkDeviceSize bytes = static_cast<VkDeviceSize>(sw.ext.width) * sw.ext.height * bpp;
    rep.line("  %s: swapchain %ux%u %s %s images=%zu sharing=%s", tag.c_str(), sw.ext.width, sw.ext.height,
             format_name(cx.sfmt.format).c_str(), present_mode_name(cx.pmode), sw.imgs.size(),
             sw.concurrent ? "CONCURRENT" : "EXCLUSIVE");
    for (const Queue* q : {&cx.g, x}) {
        if (!q) continue;
        const VkExtent3D g = cx.qf[q->fam].minImageTransferGranularity;
        if (!pl::copy_region_ok({g.width, g.height, g.depth}, {0, 0, 0}, {sw.ext.width, sw.ext.height, 1},
                                {sw.ext.width, sw.ext.height, 1})) {
            r.c.exception = true;
            r.first_error = "full-image copy violates family " + std::to_string(q->fam) + "'s minImageTransferGranularity";
            rep.line("  %s: %s", tag.c_str(), r.first_error.c_str());
            return;
        }
    }

    Buf frame, rb;
    make_buf(d, bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, concurrent ? fams : std::vector<uint32_t>{},
             &frame);
    make_buf(d, bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, fams, &rb);
    FrameSource src;
    src.create(d, cx.sfmt.format, sw.ext, cx.offscreen_rt);
    if (g_render) {
        if (!src.rt) {
            r.c.exception = true;
            r.first_error = "the swapchain format is not a colour attachment format: G cannot render into it";
            rep.line("  %s: %s", tag.c_str(), r.first_error.c_str());
            return;
        }
        sw.make_targets(src.rp_present, cx.sfmt.format);
    }
    VkCommandBuffer gcb = alloc_cb(d, cx.g.pool);
    VkCommandBuffer xcb = x ? alloc_cb(d, x->pool) : VK_NULL_HANDLE;
    VkFence gf = d.make_fence(), xf = d.make_fence();
    VkSemaphore acq = d.make_semaphore(false), gdone = d.make_semaphore(false);
    bool buf_at_x = false;  // EXCLUSIVE: X released the buffer back to G at the end of its last frame; G must acquire
    const uint64_t t_start = now_ns();
    const VkBufferImageCopy full = [&] {
        VkBufferImageCopy rg{};
        rg.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        rg.imageExtent = {sw.ext.width, sw.ext.height, 1};
        return rg;
    }();

    for (uint32_t f = 0; f < cx.o.frames; ++f) {
        if (now_ns() > deadline) {
            r.c.deadline_hit = true;
            r.note = "deadline reached after " + std::to_string(f) + " frames";
            break;
        }
        const bool on_x = x && (mode != T2Mode::Alternate || (f & 1u));
        uint32_t idx = 0;
        const VkResult ar = pf.vkAcquireNextImageKHR(d.dev, sw.sc, d.op_timeout_ns, acq, VK_NULL_HANDLE, &idx);
        if (ar == VK_ERROR_OUT_OF_DATE_KHR) {
            r.out_of_date = true;
            r.note = "vkAcquireNextImageKHR: VK_ERROR_OUT_OF_DATE_KHR after " + std::to_string(f) + " frames";
            break;
        }
        if (ar == VK_SUBOPTIMAL_KHR) ++r.suboptimal;
        else if (ar != VK_SUCCESS) {
            ++r.c.acquire_fail;
            r.first_error = "vkAcquireNextImageKHR: " + res_name(ar);
            break;
        }
        const bool verify = cx.usage_src && (f % std::max(1u, cx.o.verify_every) == 0 || f + 1 == cx.o.frames);
        VkSemaphore present_wait_sem = sw.ready[idx];
        VkQueue present_q = on_x ? x->q : cx.g.q;

        if (g_render) {
            // G: (on verify frames) the reference frame into the host buffer, then the same pattern straight into the
            // swapchain image, which ends in PRESENT_SRC_KHR; EXCLUSIVE releases it to X keeping that layout.
            d.begin(gcb);
            if (verify) {
                src.record(gcb, f);
                pf.vkCmdCopyImageToBuffer(gcb, src.img.im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, frame.b, 1, &full);
                buf_barrier(gcb, frame.b, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                            VK_ACCESS_HOST_READ_BIT);
            }
            src.draw(gcb, src.rp_present, sw.fbs[idx], f);
            if (excl_xfer)
                img_barrier(gcb, sw.imgs[idx], VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                            VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, cx.g.fam, x->fam);
            d.end(gcb);
            WDBT_VK(submit_on(cx.g.q, gcb, {{acq, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT}}, sw.gready[idx], gf));
            if (excl_xfer || verify) {
                // X: the acquire half of the release, then (verify) a readback that returns the image to PRESENT_SRC_KHR.
                d.begin(xcb);
                if (excl_xfer)
                    img_barrier(xcb, sw.imgs[idx], VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                                VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                verify ? VK_ACCESS_TRANSFER_READ_BIT : 0, cx.g.fam, x->fam);
                if (verify) {
                    img_barrier(xcb, sw.imgs[idx], VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
                    pf.vkCmdCopyImageToBuffer(xcb, sw.imgs[idx], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb.b, 1, &full);
                    buf_barrier(xcb, rb.b, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                                VK_ACCESS_HOST_READ_BIT);
                    img_barrier(xcb, sw.imgs[idx], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                                VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0);
                }
                d.end(xcb);
                WDBT_VK(submit_on(x->q, xcb, {{sw.gready[idx], VK_PIPELINE_STAGE_TRANSFER_BIT}}, sw.ready[idx], xf));
            } else {
                present_wait_sem = sw.gready[idx];  // CONCURRENT: X presents straight after G's semaphore, no X work
            }
        } else {
            d.begin(gcb);
            if (excl_xfer && buf_at_x)  // acquire half of X's release (the release is ordered before us by X's fence)
                buf_barrier(gcb, frame.b, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT,
                            VK_ACCESS_TRANSFER_WRITE_BIT, x->fam, cx.g.fam);
            buf_at_x = false;
            src.record(gcb, f);
            pf.vkCmdCopyImageToBuffer(gcb, src.img.im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, frame.b, 1, &full);
            if (on_x) {
                // Host barrier first (the CPU compares this buffer), then the release while G still owns it.
                buf_barrier(gcb, frame.b, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                            VK_ACCESS_HOST_READ_BIT);
                if (excl_xfer)  // release to X
                    buf_barrier(gcb, frame.b, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                                VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, cx.g.fam, x->fam);
                d.end(gcb);
                WDBT_VK(submit_on(cx.g.q, gcb, {}, gdone, gf));
                d.begin(xcb);
                if (excl_xfer)
                    buf_barrier(xcb, frame.b, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                VK_ACCESS_TRANSFER_READ_BIT, cx.g.fam, x->fam);
                record_copy_in(xcb, sw.imgs[idx], sw.ext, frame.b, verify ? rb.b : VK_NULL_HANDLE);
                if (excl_xfer) {  // hand the buffer back for G's next frame
                    buf_barrier(xcb, frame.b, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, x->fam,
                                cx.g.fam);
                    buf_at_x = true;
                }
                d.end(xcb);
                WDBT_VK(submit_on(x->q, xcb, {{gdone, VK_PIPELINE_STAGE_TRANSFER_BIT}, {acq, VK_PIPELINE_STAGE_TRANSFER_BIT}},
                                  sw.ready[idx], xf));
            } else {
                buf_barrier(gcb, frame.b, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                            VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_HOST_BIT,
                            VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_HOST_READ_BIT);
                record_copy_in(gcb, sw.imgs[idx], sw.ext, frame.b, verify ? rb.b : VK_NULL_HANDLE);
                d.end(gcb);
                WDBT_VK(submit_on(cx.g.q, gcb, {{acq, VK_PIPELINE_STAGE_TRANSFER_BIT}}, sw.ready[idx], gf));
            }
        }
        const bool x_submitted = on_x && (!g_render || excl_xfer || verify);
        const VkResult pr = present_on(present_q, sw, idx, present_wait_sem);
        ++r.c.frames;
        if (pr == VK_SUCCESS || pr == VK_SUBOPTIMAL_KHR) {
            ++r.c.presents_ok;
            if (pr == VK_SUBOPTIMAL_KHR) ++r.suboptimal;
        } else if (pr == VK_ERROR_OUT_OF_DATE_KHR) {
            r.out_of_date = true;
            r.note = "vkQueuePresentKHR: VK_ERROR_OUT_OF_DATE_KHR after " + std::to_string(f) + " frames";
        } else {
            ++r.c.present_errors;
            if (r.first_error.empty())
                r.first_error = std::string("vkQueuePresentKHR on family ") + std::to_string(on_x ? x->fam : cx.g.fam) + ": " +
                                res_name(pr);
        }
        d.wait_fence(gf, "t2 G");
        d.reset_fence(gf);
        if (x_submitted) {
            d.wait_fence(xf, "t2 X");
            d.reset_fence(xf);
        }
        if (verify && !r.out_of_date) {
            rb.invalidate();
            frame.invalidate();
            const auto* a = static_cast<const uint8_t*>(frame.p);
            const auto* b = static_cast<const uint8_t*>(rb.p);
            // The frame must carry its pattern (a drawn frame has two colours) and arrive byte for byte.
            bool two_colours = !src.rt;
            for (VkDeviceSize i = bpp; i < bytes && !two_colours; i += bpp) two_colours = std::memcmp(a, a + i, bpp) != 0;
            if (two_colours && std::memcmp(a, b, bytes) == 0) ++r.c.verify_ok;
            else {
                ++r.c.verify_bad;
                if (r.first_error.empty()) r.first_error = "swapchain readback differs from the frame (frame " + std::to_string(f) + ")";
            }
        }
        if (r.out_of_date) break;
        if (r.c.present_errors >= 3) break;  // a refusing present does not get better by repetition
    }
    r.seconds += static_cast<double>(now_ns() - t_start) / 1e9;
    if (!d.poisoned) {
        vkf.vkDeviceWaitIdle(d.dev);
        vkf.vkFreeCommandBuffers(d.dev, cx.g.pool, 1, &gcb);
        if (xcb) vkf.vkFreeCommandBuffers(d.dev, x->pool, 1, &xcb);
        d.destroy_fence(gf);
        d.destroy_fence(xf);
        d.destroy_semaphore(acq);
        d.destroy_semaphore(gdone);
    }
}

// A test 2 run: one attempt, and on OUT_OF_DATE (a KWin resize, a window that went away and came back) one more on a new
// swapchain within the same deadline. A driver error inside the run is that run's result; a timeout wedges the device and
// ends the probe.
T2 run_t2(Ctx& cx, Queue* x, bool concurrent, T2Mode mode, const std::string& tag, double deadline_s) {
    Reporter& rep = Reporter::get();
    const uint64_t deadline = now_ns() + static_cast<uint64_t>(deadline_s * 1e9);
    T2 r;
    for (int attempt = 0; attempt < 2; ++attempt) {
        T2 a;
        a.recreated = attempt > 0;
        a.seconds = r.seconds;
        try {
            run_t2_once(cx, x, concurrent, mode, tag, deadline, a);
        } catch (const TimeoutFail&) {
            throw;
        } catch (const std::exception& e) {
            if (cx.dev.poisoned) throw;
            a.c.exception = true;
            if (a.first_error.empty()) a.first_error = e.what();
            rep.line("  %s: FAILED: %s", tag.c_str(), e.what());
            vkf.vkDeviceWaitIdle(cx.dev.dev);
        }
        r = a;
        if (!r.out_of_date) break;
        rep.line("  %s: %s; recreating the swapchain%s", tag.c_str(), r.note.c_str(), attempt ? " (again: giving up)" : "");
    }
    if (r.out_of_date) {  // twice: the window keeps changing under the probe
        r.c.window_unusable = true;
        if (r.first_error.empty()) r.first_error = "swapchain out of date again after one recreation";
    }
    r.outcome = pl::t2_outcome(r.c);
    const double fps = r.seconds > 0 ? r.c.presents_ok / r.seconds : 0;
    rep.kv_s(tag + "_present_mode", present_mode_name(cx.pmode));
    rep.kv_u(tag + "_frames", r.c.frames);
    rep.kv_u(tag + "_present_success", r.c.presents_ok - std::min(r.c.presents_ok, r.suboptimal));
    rep.kv_u(tag + "_present_suboptimal", r.suboptimal);
    rep.kv_u(tag + "_present_errors", r.c.present_errors);
    rep.kv_u(tag + "_acquire_failures", r.c.acquire_fail);
    rep.kv_u(tag + "_readback_ok", r.c.verify_ok);
    rep.kv_u(tag + "_readback_mismatch", r.c.verify_bad);
    rep.kv_b(tag + "_recreated_after_out_of_date", r.recreated);
    rep.kv_d(tag + "_fps", fps, 1);
    rep.kv_b(tag + "_throttled", r.outcome == pl::T2Outcome::Throttled);
    if (!cx.usage_src) rep.kv_s(tag + "_readback", "unavailable_no_transfer_src");
    if (!r.first_error.empty()) rep.kv_s(tag + "_first_error", r.first_error);
    if (!r.note.empty()) rep.kv_s(tag + "_note", r.note);
    rep.kv_s(tag + "_result", pl::t2_outcome_name(r.outcome));
    rep.line("  %s: %s: %u frames, %u presents ok (%u suboptimal, %.1f fps), %u present errors, readback %u ok / %u "
             "mismatched%s%s%s%s",
             tag.c_str(), pl::t2_outcome_name(r.outcome), r.c.frames, r.c.presents_ok, r.suboptimal, fps, r.c.present_errors,
             r.c.verify_ok, r.c.verify_bad, r.first_error.empty() ? "" : "; ", r.first_error.c_str(),
             r.note.empty() ? "" : "; ", r.note.c_str());
    return r;
}

// ---- Test 3: does X run while G is busy -------------------------------------------------------------------------------

// Polls fences from its own thread so the completion times are not delayed by a present that blocks the main thread.
class FenceWatch {
public:
    FenceWatch(VkDevice dev, std::vector<VkFence> f, uint64_t timeout_ns) : f_(std::move(f)), t_(f_.size(), 0) {
        th_ = std::thread([this, dev, timeout_ns] {
            const uint64_t end = now_ns() + timeout_ns;
            size_t left = f_.size();
            while (left) {
                for (size_t i = 0; i < f_.size(); ++i)
                    if (!t_[i] && pf.vkGetFenceStatus(dev, f_[i]) == VK_SUCCESS) { t_[i] = now_ns(); --left; }
                if (left && now_ns() > end) { timed_out_ = true; break; }
                sched_yield();
            }
        });
    }
    ~FenceWatch() { join(); }
    FenceWatch(const FenceWatch&) = delete;
    FenceWatch& operator=(const FenceWatch&) = delete;
    void join() { if (th_.joinable()) th_.join(); }
    uint64_t at(size_t i) const { return t_[i]; }
    bool timed_out() const { return timed_out_; }

private:
    std::vector<VkFence> f_;
    std::vector<uint64_t> t_;
    bool timed_out_ = false;
    std::thread th_;
};

struct Backlog {
    Device* d = nullptr;
    Img img;
    VkRenderPass rp = VK_NULL_HANDLE;
    VkFramebuffer fb = VK_NULL_HANDLE;
    VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipe = VK_NULL_HANDLE;
    VkExtent2D ext{};
    std::vector<VkCommandBuffer> cbs;
    Backlog() = default;
    Backlog(const Backlog&) = delete;
    Backlog& operator=(const Backlog&) = delete;
    ~Backlog() {
        if (!d || d->poisoned) return;
        vkf.vkDeviceWaitIdle(d->dev);
        for (VkCommandBuffer cb : cbs) vkf.vkFreeCommandBuffers(d->dev, d->pool, 1, &cb);
        if (pipe) vkf.vkDestroyPipeline(d->dev, pipe, nullptr);
        if (layout) vkf.vkDestroyPipelineLayout(d->dev, layout, nullptr);
        if (vs) vkf.vkDestroyShaderModule(d->dev, vs, nullptr);
        if (fs) vkf.vkDestroyShaderModule(d->dev, fs, nullptr);
        if (fb) pf.vkDestroyFramebuffer(d->dev, fb, nullptr);
        if (rp) pf.vkDestroyRenderPass(d->dev, rp, nullptr);
    }

    void create(Device& dev, uint32_t w, uint32_t h, uint32_t batches) {
        d = &dev;
        ext = {w, h};
        const VkFormat fmt = VK_FORMAT_R8G8B8A8_UNORM;
        make_img(dev, w, h, fmt, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, true, &img);
        VkAttachmentDescription at{};
        at.format = fmt;
        at.samples = VK_SAMPLE_COUNT_1_BIT;
        at.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        at.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        at.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        at.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        at.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        at.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        VkSubpassDescription sp{};
        sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        sp.colorAttachmentCount = 1;
        sp.pColorAttachments = &ref;
        // Back-to-back batches write the same target: order them (write after write).
        VkSubpassDependency dep{VK_SUBPASS_EXTERNAL, 0, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                                VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, 0};
        VkRenderPassCreateInfo ri = sinit<VkRenderPassCreateInfo>(VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO);
        ri.attachmentCount = 1;
        ri.pAttachments = &at;
        ri.subpassCount = 1;
        ri.pSubpasses = &sp;
        ri.dependencyCount = 1;
        ri.pDependencies = &dep;
        WDBT_VK(pf.vkCreateRenderPass(dev.dev, &ri, nullptr, &rp));
        VkFramebufferCreateInfo fi = sinit<VkFramebufferCreateInfo>(VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO);
        fi.renderPass = rp;
        fi.attachmentCount = 1;
        fi.pAttachments = &img.view;
        fi.width = w;
        fi.height = h;
        fi.layers = 1;
        WDBT_VK(pf.vkCreateFramebuffer(dev.dev, &fi, nullptr, &fb));

        VkShaderModuleCreateInfo si = sinit<VkShaderModuleCreateInfo>(VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
        si.codeSize = sizeof backlog_vert_spv;
        si.pCode = backlog_vert_spv;
        WDBT_VK(vkf.vkCreateShaderModule(dev.dev, &si, nullptr, &vs));
        si.codeSize = sizeof backlog_frag_spv;
        si.pCode = backlog_frag_spv;
        WDBT_VK(vkf.vkCreateShaderModule(dev.dev, &si, nullptr, &fs));
        VkPushConstantRange pc{VK_SHADER_STAGE_FRAGMENT_BIT, 0, 8};
        VkPipelineLayoutCreateInfo li = sinit<VkPipelineLayoutCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
        li.pushConstantRangeCount = 1;
        li.pPushConstantRanges = &pc;
        WDBT_VK(vkf.vkCreatePipelineLayout(dev.dev, &li, nullptr, &layout));

        VkPipelineShaderStageCreateInfo st[2];
        for (int i = 0; i < 2; ++i) {
            st[i] = sinit<VkPipelineShaderStageCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO);
            st[i].stage = i ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT;
            st[i].module = i ? fs : vs;
            st[i].pName = "main";
        }
        auto vi = sinit<VkPipelineVertexInputStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO);
        auto ia = sinit<VkPipelineInputAssemblyStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO);
        ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        VkViewport vp{0, 0, static_cast<float>(w), static_cast<float>(h), 0, 1};
        VkRect2D sc{{0, 0}, ext};
        auto vps = sinit<VkPipelineViewportStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO);
        vps.viewportCount = 1;
        vps.pViewports = &vp;
        vps.scissorCount = 1;
        vps.pScissors = &sc;
        auto rs = sinit<VkPipelineRasterizationStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO);
        rs.polygonMode = VK_POLYGON_MODE_FILL;
        rs.cullMode = VK_CULL_MODE_NONE;
        rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
        rs.lineWidth = 1.0f;
        auto ms = sinit<VkPipelineMultisampleStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO);
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineColorBlendAttachmentState ba{};
        ba.colorWriteMask = 0xF;
        auto cb = sinit<VkPipelineColorBlendStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO);
        cb.attachmentCount = 1;
        cb.pAttachments = &ba;
        auto pi = sinit<VkGraphicsPipelineCreateInfo>(VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO);
        pi.stageCount = 2;
        pi.pStages = st;
        pi.pVertexInputState = &vi;
        pi.pInputAssemblyState = &ia;
        pi.pViewportState = &vps;
        pi.pRasterizationState = &rs;
        pi.pMultisampleState = &ms;
        pi.pColorBlendState = &cb;
        pi.layout = layout;
        pi.renderPass = rp;
        WDBT_VK(pf.vkCreateGraphicsPipelines(dev.dev, VK_NULL_HANDLE, 1, &pi, nullptr, &pipe));
        for (uint32_t i = 0; i < batches; ++i) cbs.push_back(alloc_cb(dev, dev.pool));
    }

    // Records batch i: `passes` full-screen draws at `iters` shader rounds, optionally between two timestamps.
    void record(uint32_t i, uint32_t passes, uint32_t iters, GpuTimer* t) {
        VkCommandBuffer cb = cbs[i];
        VkCommandBufferBeginInfo bi = sinit<VkCommandBufferBeginInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO);
        WDBT_VK(vkf.vkBeginCommandBuffer(cb, &bi));  // re-submittable: no ONE_TIME_SUBMIT
        if (t) {
            t->reset(cb);
            t->stamp(cb, 0);
        }
        VkRenderPassBeginInfo rb = sinit<VkRenderPassBeginInfo>(VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO);
        rb.renderPass = rp;
        rb.framebuffer = fb;
        rb.renderArea = {{0, 0}, ext};
        pf.vkCmdBeginRenderPass(cb, &rb, VK_SUBPASS_CONTENTS_INLINE);
        vkf.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        for (uint32_t k = 0; k < passes; ++k) {
            const uint32_t pc[2] = {iters, k + i * 7919u};
            vkf.vkCmdPushConstants(cb, layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof pc, pc);
            pf.vkCmdDraw(cb, 3, 1, 0, 0);
        }
        pf.vkCmdEndRenderPass(cb);
        if (t) t->stamp(cb, 1, true);
        WDBT_VK(vkf.vkEndCommandBuffer(cb));
    }
};

struct T3Series {
    Stats x_alone, x_behind, backlog, backlog_with_x, g_alone, g_behind, backlog_with_g, x_gpu_alone, x_gpu_behind;
    Stats x_pw_alone, x_pw_behind, g_pw_behind;  // submit -> vkWaitForPresentKHR returned (VK_KHR_present_wait)
    std::vector<double> x_behind_raw;            // for the tail count of the verdict
};

void report_series(const std::string& key, const Stats& s, const char* what) {
    Reporter& rep = Reporter::get();
    const pl::Summary m = pl::summarise(s);
    rep.kv_u(key + "_n", m.n);
    if (!m.n) return;
    rep.kv_d(key + "_p50_ms", m.p50);
    rep.kv_d(key + "_p95_ms", m.p95);
    rep.kv_d(key + "_p99_ms", m.p99);
    rep.kv_d(key + "_max_ms", m.max);
    rep.line("  %-52s n=%-4zu p50 %8.3f  p95 %8.3f  p99 %8.3f  max %8.3f ms", what, m.n, m.p50, m.p95, m.p99, m.max);
}

// Test 3 for one X (or G alone when x == nullptr). Returns the timing summary used by the verdict. Every time here is the
// copy's submission (CPU vkQueueSubmit to its fence); the present is not in it. The present-wait series, when offered,
// run from the same submit to vkWaitForPresentKHR returning, which is as far as this probe can see the present.
pl::Timing run_t3(Ctx& cx, Queue* x, bool x_concurrent_ok, double deadline_s, std::string* summary_out) {
    Reporter& rep = Reporter::get();
    Device& d = cx.dev;
    const std::string tag = x ? "pp_t3_f" + std::to_string(x->fam) + (x->self_test ? "_selftest" : "") : "pp_t3_g_only";
    pl::Timing out;
    const uint64_t t_start = now_ns();
    const uint64_t deadline = t_start + static_cast<uint64_t>(deadline_s * 1e9);
    rep.kv_d(tag + "_deadline_s", deadline_s, 0);

    std::vector<uint32_t> fams{cx.g.fam};
    if (x) fams.push_back(x->fam);
    auto sw = std::make_unique<Swap>();
    VkResult sr = make_swap(cx, x_concurrent_ok, fams, sw.get());
    if (!sw->unusable.empty() || sr != VK_SUCCESS) {
        const std::string why = sw->unusable.empty() ? "swapchain " + res_name(sr) : sw->unusable;
        rep.line("  %s: %s", tag.c_str(), why.c_str());
        rep.kv_s(tag + "_result", "fail:" + why);
        *summary_out = (x ? "family " + std::to_string(x->fam) : std::string("G only")) + ": test 3 not run: " + why;
        return out;
    }
    const VkExtent2D ext0 = sw->ext;
    const uint32_t bpp = texel_bytes(cx.sfmt.format);
    const VkDeviceSize bytes = static_cast<VkDeviceSize>(ext0.width) * ext0.height * bpp;
    rep.kv_s(tag + "_copy_extent", std::to_string(ext0.width) + "x" + std::to_string(ext0.height));
    rep.kv_u(tag + "_copy_bytes", bytes);
    rep.kv_s(tag + "_swapchain_sharing", sw->concurrent ? "CONCURRENT" : "EXCLUSIVE");
    rep.kv_s(tag + "_present_mode", present_mode_name(cx.pmode));
    Buf frame;
    make_buf(d, bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, fams, &frame);
    auto* w = static_cast<uint32_t*>(frame.p);
    for (VkDeviceSize i = 0; i < bytes / 4; ++i) w[i] = pat_word(7, i) | 0xFF000000u;
    frame.flush();

    Backlog bl;
    bl.create(d, cx.o.bl_w, cx.o.bl_h, std::max(1u, cx.o.batches));
    const bool gts = cx.g.ts_bits > 0;
    std::unique_ptr<GpuTimer> cal_t;
    if (gts) cal_t = std::make_unique<GpuTimer>(d, 2, cx.g.ts_bits);

    // Calibration: one batch towards --batch-ms.
    pl::CalibLimits lim;
    lim.target_ms = cx.o.batch_ms;
    pl::Calib cal;
    VkFence bf = d.make_fence();
    while (!cal.done && now_ns() < deadline) {
        bl.record(0, cal.passes, cal.iters, cal_t.get());
        const uint64_t t0 = now_ns();
        WDBT_VK(submit_on(cx.g.q, bl.cbs[0], {}, VK_NULL_HANDLE, bf));
        d.wait_fence(bf, "t3 calibration");
        d.reset_fence(bf);
        double ms = ns_to_ms(now_ns() - t0);
        if (gts) {
            const auto t = cal_t->read();
            ms = cal_t->ms(t, 0, 1);
        }
        const uint32_t p = cal.passes, it = cal.iters;
        pl::calib_next(cal, ms, lim);
        rep.line("  calibration round %d: %u passes x %u iters = %.2f ms (%s)", cal.rounds, p, it, ms, gts ? "GPU timestamps" : "CPU");
        if (cal.done) { cal.passes = p; cal.iters = it; }
    }
    rep.kv_u(tag + "_batch_passes", cal.passes);
    rep.kv_u(tag + "_batch_iters", cal.iters);
    rep.kv_d(tag + "_batch_ms", cal.last_ms);
    rep.kv_b(tag + "_batch_calibrated", cal.converged);
    if (!cal.note.empty()) rep.kv_s(tag + "_batch_note", cal.note);
    for (uint32_t i = 0; i < bl.cbs.size(); ++i) bl.record(i, cal.passes, cal.iters, nullptr);

    VkCommandBuffer xcb = x ? alloc_cb(d, x->pool) : VK_NULL_HANDLE;
    VkCommandBuffer gcb = alloc_cb(d, cx.g.pool);
    VkFence xf = d.make_fence(), gcf = d.make_fence(), af = d.make_fence();
    VkSemaphore acq = d.make_semaphore(false);
    const bool xts = x && x->ts_bits > 0 && (x->flags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT));
    std::unique_ptr<GpuTimer> xt;
    if (xts) xt = std::make_unique<GpuTimer>(d, 2, x->ts_bits);  // X's own timestampValidBits
    uint32_t present_errors = 0, out_of_date = 0;
    std::string present_first, stop_note;
    bool need_recreate = false, recreated = false;
    bool pw_on = cx.present_wait;
    std::string pw_note = cx.present_wait ? "" : "not offered (VK_KHR_present_id / VK_KHR_present_wait)";
    uint64_t next_present_id = 1;

    auto submit_backlog = [&] {
        for (size_t i = 0; i < bl.cbs.size(); ++i)
            WDBT_VK(submit_on(cx.g.q, bl.cbs[i], {}, VK_NULL_HANDLE, i + 1 == bl.cbs.size() ? bf : VK_NULL_HANDLE));
    };
    // One recreation after OUT_OF_DATE. A changed size ends the rounds (the frame buffer has the old size); the samples
    // taken so far stand.
    auto recreate = [&]() -> bool {
        need_recreate = false;
        if (recreated) { stop_note = "swapchain out of date again after one recreation"; return false; }
        recreated = true;
        sw.reset();
        sw = std::make_unique<Swap>();
        const VkResult r = make_swap(cx, x_concurrent_ok, fams, sw.get());
        if (!sw->unusable.empty() || r != VK_SUCCESS) {
            stop_note = "recreation after OUT_OF_DATE failed: " + (sw->unusable.empty() ? res_name(r) : sw->unusable);
            return false;
        }
        next_present_id = 1;
        if (sw->ext.width != ext0.width || sw->ext.height != ext0.height) {
            stop_note = "the window changed size during test 3";
            return false;
        }
        return true;
    };
    // The acquire's fence is waited before anything is timed: an image the compositor still holds would otherwise add its
    // release time to the copy (the semaphore signals no earlier than the fence). False: stop the rounds.
    auto acquire = [&](uint32_t* idx) -> bool {
        for (;;) {
            if (need_recreate && !recreate()) return false;
            const VkResult r = pf.vkAcquireNextImageKHR(d.dev, sw->sc, d.op_timeout_ns, acq, af, idx);
            if (r == VK_ERROR_OUT_OF_DATE_KHR) {
                ++out_of_date;
                need_recreate = true;
                continue;
            }
            if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) throw VkFail(r, "vkAcquireNextImageKHR (test 3)");
            d.wait_fence(af, "t3 acquire");
            d.reset_fence(af);
            return true;
        }
    };
    // Records and submits the copy-in on `q` (X or G) for image idx; returns the CPU submit time.
    auto submit_copy = [&](const Queue& q, VkCommandBuffer cb, VkFence f, uint32_t idx, bool stamp) {
        d.begin(cb);
        if (stamp) { xt->reset(cb); xt->stamp(cb, 0); }
        record_copy_in(cb, sw->imgs[idx], sw->ext, frame.b, VK_NULL_HANDLE);
        if (stamp) xt->stamp(cb, 1, true);
        d.end(cb);
        const uint64_t t = now_ns();
        WDBT_VK(submit_on(q.q, cb, {{acq, VK_PIPELINE_STAGE_TRANSFER_BIT}}, sw->ready[idx], f));
        return t;
    };
    // Presents; returns the present id when the present-wait series is on and the present went through, else 0.
    auto present = [&](const Queue& q, uint32_t idx) -> uint64_t {
        const uint64_t id = pw_on ? next_present_id++ : 0;
        const VkResult r = present_on(q.q, *sw, idx, sw->ready[idx], id);
        if (r == VK_ERROR_OUT_OF_DATE_KHR) {
            ++out_of_date;
            need_recreate = true;
            return 0;
        }
        if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
            if (present_errors++ == 0) present_first = res_name(r);
            return 0;
        }
        return id;
    };
    auto wait_present = [&](uint64_t id, uint64_t t_submit, Stats& into) {
        if (!id || !pw_on) return;
        const uint64_t to = std::min<uint64_t>(d.op_timeout_ns, 3000000000ull);
        const VkResult r = pf.vkWaitForPresentKHR(d.dev, sw->sc, id, to);
        if (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR) {
            into.add(ns_to_ms(now_ns() - t_submit));
            return;
        }
        pw_on = false;  // one failure ends the series rather than stalling every round on it
        pw_note = "stopped: vkWaitForPresentKHR returned " + res_name(r);
        if (r == VK_ERROR_OUT_OF_DATE_KHR) need_recreate = true;
    };
    auto done = [&](FenceWatch& watch, std::initializer_list<VkFence> fs) {
        watch.join();
        if (watch.timed_out()) {
            d.poisoned = true;
            throw TimeoutFail("test 3: fence not signalled within the op timeout");
        }
        for (VkFence f : fs) d.reset_fence(f);
    };

    T3Series s;
    auto one_round = [&]() -> bool {
        uint32_t idx = 0;
        if (x) {
            {  // a) X alone
                if (!acquire(&idx)) return false;
                const uint64_t tx = submit_copy(*x, xcb, xf, idx, xts);
                FenceWatch fw(d.dev, {xf}, d.op_timeout_ns);
                wait_present(present(*x, idx), tx, s.x_pw_alone);
                done(fw, {xf});
                s.x_alone.add(ns_to_ms(fw.at(0) - tx));
                if (xts) { const auto t = xt->read(); s.x_gpu_alone.add(xt->ms(t, 0, 1)); }
            }
            {  // b) X behind the backlog
                if (!acquire(&idx)) return false;
                const uint64_t t0 = now_ns();
                submit_backlog();
                const uint64_t tx = submit_copy(*x, xcb, xf, idx, xts);
                FenceWatch fw(d.dev, {bf, xf}, d.op_timeout_ns);
                wait_present(present(*x, idx), tx, s.x_pw_behind);
                done(fw, {bf, xf});
                s.backlog_with_x.add(ns_to_ms(fw.at(0) - t0));
                const double ms = ns_to_ms(fw.at(1) - tx);
                s.x_behind.add(ms);
                s.x_behind_raw.push_back(ms);
                if (xts) { const auto t = xt->read(); s.x_gpu_behind.add(xt->ms(t, 0, 1)); }
            }
        }
        {  // c) the backlog alone
            const uint64_t t0 = now_ns();
            submit_backlog();
            FenceWatch fw(d.dev, {bf}, d.op_timeout_ns);
            done(fw, {bf});
            s.backlog.add(ns_to_ms(fw.at(0) - t0));
        }
        {  // d) the same copy on G behind the backlog: what the study says happens today
            if (!acquire(&idx)) return false;
            const uint64_t t0 = now_ns();
            submit_backlog();
            const uint64_t tg = submit_copy(cx.g, gcb, gcf, idx, false);
            FenceWatch fw(d.dev, {bf, gcf}, d.op_timeout_ns);
            wait_present(present(cx.g, idx), tg, s.g_pw_behind);
            done(fw, {bf, gcf});
            s.backlog_with_g.add(ns_to_ms(fw.at(0) - t0));
            s.g_behind.add(ns_to_ms(fw.at(1) - tg));
        }
        {  // e) the copy on G alone
            if (!acquire(&idx)) return false;
            const uint64_t tg = submit_copy(cx.g, gcb, gcf, idx, false);
            FenceWatch fw(d.dev, {gcf}, d.op_timeout_ns);
            present(cx.g, idx);
            done(fw, {gcf});
            s.g_alone.add(ns_to_ms(fw.at(0) - tg));
        }
        return true;
    };
    uint32_t rounds = 0;
    while (rounds < cx.o.samples && now_ns() < deadline) {
        if (!one_round()) break;
        ++rounds;
    }
    if (!d.poisoned) {
        vkf.vkDeviceWaitIdle(d.dev);
        if (xcb) vkf.vkFreeCommandBuffers(d.dev, x->pool, 1, &xcb);
        vkf.vkFreeCommandBuffers(d.dev, cx.g.pool, 1, &gcb);
        d.destroy_fence(xf);
        d.destroy_fence(gcf);
        d.destroy_fence(bf);
        d.destroy_fence(af);
        d.destroy_semaphore(acq);
    }
    rep.kv_u(tag + "_rounds", rounds);
    if (!stop_note.empty()) rep.kv_s(tag + "_note", stop_note + " after " + std::to_string(rounds) + " rounds");
    else if (rounds < cx.o.samples) rep.kv_s(tag + "_note", "deadline reached after " + std::to_string(rounds) + " rounds");
    rep.kv_u(tag + "_present_errors", present_errors);
    rep.kv_u(tag + "_out_of_date", out_of_date);
    if (!present_first.empty()) rep.kv_s(tag + "_present_first_error", present_first);
    rep.line("  %s: copy times, CPU vkQueueSubmit to fence (the present is NOT in them), over %u rounds "
             "(backlog = %zu batches of %.1f ms on G):",
             tag.c_str(), rounds, bl.cbs.size(), cal.last_ms);
    report_series(tag + "_backlog", s.backlog, "backlog alone (submit -> last batch done)");
    report_series(tag + "_g_copy_alone", s.g_alone, "copy on G alone (submit to fence)");
    report_series(tag + "_g_copy_behind_backlog", s.g_behind, "copy on G behind the backlog (submit to fence)");
    report_series(tag + "_backlog_with_g_copy", s.backlog_with_g, "backlog with the G copy queued behind it");
    const pl::Summary bls = pl::summarise(s.backlog), ga = pl::summarise(s.g_alone), gb = pl::summarise(s.g_behind);
    const double g_over = pl::safe_ratio(gb.p50, bls.p50);
    rep.kv_d(tag + "_g_behind_over_backlog", g_over);
    if (cx.present_wait) {
        report_series(tag + "_g_present_wait_behind_backlog", s.g_pw_behind, "G: submit -> vkWaitForPresentKHR, behind backlog");
        if (!pw_note.empty()) rep.kv_s(tag + "_present_wait_note", pw_note);
    } else {
        rep.kv_s(tag + "_present_wait", "not_offered");
    }
    char calib[32];
    std::snprintf(calib, sizeof calib, "%s", cal.converged ? "calibrated" : "NOT calibrated");
    if (x) {
        report_series(tag + "_x_copy_alone", s.x_alone, "copy on X alone (submit to fence)");
        report_series(tag + "_x_copy_behind_backlog", s.x_behind, "copy on X behind the G backlog (submit to fence)");
        report_series(tag + "_backlog_with_x_copy", s.backlog_with_x, "backlog while X copies");
        if (xts) {
            report_series(tag + "_x_copy_gpu_alone", s.x_gpu_alone, "X copy, GPU time (timestamps) alone");
            report_series(tag + "_x_copy_gpu_behind", s.x_gpu_behind, "X copy, GPU time (timestamps) during backlog");
        }
        if (cx.present_wait) {
            report_series(tag + "_x_present_wait_alone", s.x_pw_alone, "X: submit -> vkWaitForPresentKHR, alone");
            report_series(tag + "_x_present_wait_behind_backlog", s.x_pw_behind, "X: submit -> vkWaitForPresentKHR, behind");
        }
        const pl::Summary xa = pl::summarise(s.x_alone), xb = pl::summarise(s.x_behind), bx = pl::summarise(s.backlog_with_x);
        const pl::Summary xga = pl::summarise(s.x_gpu_alone), xgb = pl::summarise(s.x_gpu_behind);
        const pl::Summary pwa = pl::summarise(s.x_pw_alone), pwb = pl::summarise(s.x_pw_behind);
        const double ratio = pl::safe_ratio(xb.p50, xa.p50);
        const double slow = (pl::safe_ratio(bx.p50, bls.p50) - 1.0) * 100.0;
        out.x_alone = xa;
        out.x_behind = xb;
        out.backlog = bls;
        out.x_behind_late = pl::count_at_least(s.x_behind_raw, pl::kSerialP50 * bls.p50);
        rep.kv_d(tag + "_ratio_x_behind_over_x_alone", ratio);
        rep.kv_d(tag + "_x_behind_over_backlog", pl::safe_ratio(xb.p50, bls.p50));
        rep.kv_u(tag + "_x_behind_late", out.x_behind_late);
        rep.kv_d(tag + "_backlog_slowdown_by_x_pct", slow, 1);
        rep.line("  ratio copy-on-X behind the G backlog / copy-on-X alone = %.2f (p50); about 1 means X runs while G is busy, "
                 "about %.0f (backlog / copy) means it waits for G; %zu of %zu copies waited >= half the backlog",
                 ratio, pl::safe_ratio(bls.p50, xa.p50), out.x_behind_late, xb.n);
        const size_t min_n = std::max<size_t>(15, cx.o.samples / 4);
        out.ok = xa.n >= min_n && xb.n >= min_n && bls.n >= min_n;
        char gpu[160] = "no GPU timestamps on X";
        if (xts && xga.n)
            std::snprintf(gpu, sizeof gpu, "GPU time of the X copy alone p50 %.2f ms, during the backlog p50 %.2f / p95 %.2f ms",
                          xga.p50, xgb.p50, xgb.p95);
        char pw[160] = "present-wait not offered";
        if (cx.present_wait)
            std::snprintf(pw, sizeof pw, "submit->vkWaitForPresentKHR on X alone p50 %.2f ms, behind p50 %.2f ms (n=%zu)%s", pwa.p50,
                          pwb.p50, pwb.n, pw_on ? "" : " [series stopped]");
        char b[1024];
        std::snprintf(b, sizeof b,
                      "family %u: copy (submit to fence, present not included) of %ux%u alone p50 %.2f ms; behind a %.1f ms "
                      "G backlog (%s) p50 %.2f / p95 %.2f / p99 %.2f ms, n=%zu, %zu waited >= half the backlog "
                      "(x_behind/backlog %.3f, ratio to alone %.2f); %s; same copy on G behind it p50 %.2f ms "
                      "(g_behind/backlog %.3f); backlog slowed %.1f%% by X; %s",
                      x->fam, ext0.width, ext0.height, xa.p50, bls.p50, calib, xb.p50, xb.p95, xb.p99, xb.n,
                      out.x_behind_late, pl::safe_ratio(xb.p50, bls.p50), ratio, gpu, gb.p50, g_over, slow, pw);
        *summary_out = b;
    } else {
        char b[400];
        std::snprintf(b, sizeof b,
                      "G only: copy (submit to fence) of %ux%u alone p50 %.2f ms; behind a %.1f ms G backlog (%s) p50 %.2f ms "
                      "(g_behind/backlog %.3f, n=%zu)",
                      ext0.width, ext0.height, ga.p50, bls.p50, calib, gb.p50, g_over, gb.n);
        *summary_out = b;
    }
    rep.kv_d(tag + "_seconds", ns_to_ms(now_ns() - t_start) / 1000.0, 1);
    return out;
}

// A driver error inside test 3 is that run's result; a timeout wedges the device and is handled by the caller.
pl::Timing guarded_t3(Ctx& cx, Queue* x, bool concurrent, double deadline_s, std::string* summary, std::string* error) {
    try {
        return run_t3(cx, x, concurrent, deadline_s, summary);
    } catch (const TimeoutFail&) {
        throw;
    } catch (const std::exception& e) {
        if (cx.dev.poisoned) throw;
        Reporter::get().line("  test 3 FAILED: %s", e.what());
        *summary = std::string("test 3 failed: ") + e.what();
        *error = std::string("failed: ") + e.what();
        if (!cx.dev.poisoned) vkf.vkDeviceWaitIdle(cx.dev.dev);
        return {};
    }
}

// ---- Surface ----------------------------------------------------------------------------------------------------------

void make_surface(Ctx& cx, Instance& inst, ppwin::XWindow& win) {
    Reporter& rep = Reporter::get();
    std::string why;
    const char* session = std::getenv("XDG_SESSION_TYPE");
    const bool wayland = std::getenv("WAYLAND_DISPLAY") != nullptr;
    rep.kv_s("pp_session", std::string(session ? session : "unknown") + (wayland ? " (WAYLAND_DISPLAY set)" : ""));
    rep.kv_s("pp_surface_wayland", "not_implemented");  // no tool here has a Wayland path; XWayland is used instead
    if (inst.exts.count("VK_KHR_xcb_surface") && pf.vkCreateXcbSurfaceKHR) {
        if (win.open(cx.o.win_w, cx.o.win_h, "wdb present_probe", &why)) {
            XcbSurfaceCreateInfo ci{kXcbSurfaceCreateInfoType, nullptr, 0, win.connection(), win.window()};
            auto fn = reinterpret_cast<VkResult (*)(VkInstance, const XcbSurfaceCreateInfo*, const VkAllocationCallbacks*,
                                                    VkSurfaceKHR*)>(pf.vkCreateXcbSurfaceKHR);
            const VkResult r = fn(inst.h, &ci, nullptr, &cx.surface);
            if (r == VK_SUCCESS) {
                cx.surface_kind = wayland ? "xcb_xwayland" : "xcb";
                cx.win = &win;
                rep.kv_s("pp_surface", cx.surface_kind);
                rep.kv_s("pp_window_requested", std::to_string(cx.o.win_w) + "x" + std::to_string(cx.o.win_h));
                rep.kv_b("pp_window_mapped", win.mapped());
                rep.kv_s("pp_window_configured", std::to_string(win.width) + "x" + std::to_string(win.height));
                return;
            }
            why = "vkCreateXcbSurfaceKHR: " + res_name(r);
            win.close();
        }
    } else {
        why = "VK_KHR_xcb_surface not available";
    }
    if (inst.exts.count("VK_EXT_headless_surface") && pf.vkCreateHeadlessSurfaceEXT) {
        auto ci = sinit<VkHeadlessSurfaceCreateInfoEXT>(VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT);
        if (pf.vkCreateHeadlessSurfaceEXT(inst.h, &ci, nullptr, &cx.surface) == VK_SUCCESS) {
            cx.surface_kind = "headless";
            rep.line("NOTE no window (%s): VK_EXT_headless_surface; present support of a real surface stays unknown", why.c_str());
            rep.kv_s("pp_surface", "headless");
            rep.kv_s("pp_surface_why", why);
            return;
        }
    }
    rep.line("NOTE no surface at all (%s): inventory only", why.c_str());
    rep.kv_s("pp_surface", "none");
    rep.kv_s("pp_surface_why", why);
}

// KWin may size the window after it is mapped: give the surface up to a second to report the requested extent. A 0x0
// extent (minimised, unmapped) is reported here; the swapchain code waits for it again and gives up with a clear reason.
void settle_extent(Ctx& cx, const PhysDev& pd, ppwin::XWindow& win) {
    if (cx.surface_kind.rfind("xcb", 0) != 0) return;
    VkSurfaceCapabilitiesKHR c{};
    const uint64_t end = now_ns() + 1000000000ull;
    do {
        win.pump();
        pf.vkGetPhysicalDeviceSurfaceCapabilitiesKHR(pd.h, cx.surface, &c);
        if (c.currentExtent.width == cx.o.win_w && c.currentExtent.height == cx.o.win_h) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    } while (now_ns() < end);
    const bool match = c.currentExtent.width == cx.o.win_w && c.currentExtent.height == cx.o.win_h;
    Reporter::get().kv_b("pp_window_extent_matches_request", match);
    Reporter::get().kv_b("pp_window_visible", c.currentExtent.width != 0 && c.currentExtent.height != 0);
    if (!match)
        Reporter::get().line("NOTE the window manager gave the surface %ux%u instead of %ux%u; the copies use the surface's size",
                             c.currentExtent.width, c.currentExtent.height, cx.o.win_w, cx.o.win_h);
}

}  // namespace

int main(int argc, char** argv) {
    std::vector<OptSpec> specs;
    for (const OptSpec& s : common_opts())
        if (std::strcmp(s.name, "gpu-b") && std::strcmp(s.name, "same-device")) specs.push_back(s);
    specs.push_back({"window", true, "window size WxH (default 2560x1440)"});
    specs.push_back({"frames", true, "frames per test 2 run (default 60)"});
    specs.push_back({"verify-every", true, "read the swapchain image back every Nth frame of test 2 (default 4)"});
    specs.push_back({"samples", true, "test 3 rounds (default 200; each runs every series once)"});
    specs.push_back({"batch-ms", true, "test 3 target duration of one backlog batch in ms (default 20)"});
    specs.push_back({"batches", true, "test 3 backlog batches queued back to back (default 3)"});
    specs.push_back({"backlog-size", true, "test 3 backlog render target WxH (default 2560x1440)"});
    specs.push_back({"present-mode", true,
                     "auto|fifo|mailbox|immediate (default auto: IMMEDIATE, else MAILBOX, else FIFO; FIFO when the mode "
                     "asked for is not offered)"});
    specs.push_back({"t2-deadline", true, "cap in seconds per test 2 run (default 20; shrunk to fit --timeout)"});
    specs.push_back({"t3-deadline", true, "cap in seconds per test 3 run (default 120; shrunk to fit --timeout)"});
    specs.push_back({"no-timing", false, "skip test 3"});
    specs.push_back({"validation", false, "enable VK_LAYER_KHRONOS_validation when installed and count its messages"});
    specs.push_back({"self-test-same-queue", false,
                     "code-path check for one-family drivers (lavapipe): run tests 2 and 3 with X = G's own queue; never "
                     "changes the verdict"});
    Args args;
    std::string err;
    if (!args.parse(argc, argv, specs, &err) || args.has("help")) {
        std::fprintf(args.has("help") ? stdout : stderr, "%s%s", err.empty() ? "" : (err + "\n").c_str(),
                     Args::help_text("present_probe", "Can the layer present from a queue family of its own (ruling 22)?", specs).c_str());
        return args.has("help") ? 0 : 2;
    }
    Ctx cx;
    Opts& o = cx.o;
    if ((args.has("window") && !pl::parse_wxh(args.str("window"), &o.win_w, &o.win_h)) ||
        (args.has("backlog-size") && !pl::parse_wxh(args.str("backlog-size"), &o.bl_w, &o.bl_h))) {
        std::fprintf(stderr, "bad WxH size\n");
        return 2;
    }
    o.frames = static_cast<uint32_t>(std::clamp<uint64_t>(args.u64("frames", 60), 2, 100000));
    o.verify_every = static_cast<uint32_t>(std::clamp<uint64_t>(args.u64("verify-every", 4), 1, 100000));
    o.samples = static_cast<uint32_t>(std::clamp<uint64_t>(args.u64("samples", 200), 1, 100000));
    o.batches = static_cast<uint32_t>(std::clamp<uint64_t>(args.u64("batches", 3), 1, 16));
    o.batch_ms = std::clamp(args.f64("batch-ms", 20.0), 1.0, 1000.0);
    o.t2_deadline_s = std::max(5.0, args.f64("t2-deadline", 20));
    o.t3_deadline_s = std::max(5.0, args.f64("t3-deadline", 120));
    o.present_mode = args.str("present-mode", "auto");
    o.self_test = args.has("self-test-same-queue");
    o.no_timing = args.has("no-timing");
    const unsigned timeout = static_cast<unsigned>(args.u64("timeout", 600));
    const double op_timeout = args.f64("op-timeout", 10);
    if (!args.error().empty()) { std::fprintf(stderr, "%s\n", args.error().c_str()); return 2; }
    if (o.present_mode != "auto" && o.present_mode != "fifo" && o.present_mode != "mailbox" && o.present_mode != "immediate") {
        std::fprintf(stderr, "bad --present-mode\n");
        return 2;
    }
    // Leave 30 s of the watchdog for teardown and the verdict (or a tenth of a short one).
    const uint64_t t_begin = now_ns();
    const double margin_s = std::min(30.0, timeout / 10.0);
    cx.budget.end_ns = t_begin + static_cast<uint64_t>(std::max(0.0, timeout - margin_s) * 1e9);

    const char* env_out = std::getenv("WDB_LOG_DIR");
    Reporter& rep = Reporter::get();
    rep.open("present_probe", args.str("out", env_out ? env_out : "./"));
    Watchdog wd(timeout, kVerdictKey);
    rep.line("present_probe: log=%s", rep.path().empty() ? "(stdout only)" : rep.path().c_str());
    if (o.self_test) rep.line("NOTE --self-test-same-queue: X is G's own queue; those results are code-path checks only");

    pl::VerdictIn vin;
    std::vector<std::string> summary;
    std::string g_control = "not run";
    ppwin::XWindow win;
    VkDebugUtilsMessengerEXT messenger = VK_NULL_HANDLE;
    Instance inst;
    try {
        wd.stage("instance");
        InstanceOpts io;
        io.extensions = {"VK_KHR_surface", "VK_KHR_xcb_surface", "VK_EXT_headless_surface"};
        if (args.has("validation")) {
            io.layers = {"VK_LAYER_KHRONOS_validation"};
            io.extensions.push_back("VK_EXT_debug_utils");
        }
        create_instance(inst, args.has("allow-layers"), io);
#define X(n) pf.n = reinterpret_cast<PFN_##n>(vkf.vkGetInstanceProcAddr(inst.h, #n));
        PP_INSTANCE_FNS(X)
        PP_DEVICE_FNS(X)
#undef X
        pf.vkCreateXcbSurfaceKHR = vkf.vkGetInstanceProcAddr(inst.h, "vkCreateXcbSurfaceKHR");
        if (!inst.exts.count("VK_KHR_surface")) throw std::runtime_error("VK_KHR_surface not available");
        rep.kv_s("pp_validation", !args.has("validation") ? "off" : inst.layers.count("VK_LAYER_KHRONOS_validation") ? "on" : "not_installed");
        if (inst.exts.count("VK_EXT_debug_utils") && pf.vkCreateDebugUtilsMessengerEXT) {
            auto mi = sinit<VkDebugUtilsMessengerCreateInfoEXT>(VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT);
            mi.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
            mi.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                             VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
            mi.pfnUserCallback = on_validation;
            pf.vkCreateDebugUtilsMessengerEXT(inst.h, &mi, nullptr, &messenger);
        }

        Selection sel;
        if (!select_devices(inst, args.str("gpu-a"), "", true, static_cast<int>(args.u64("device-index", 0)), &sel, &err))
            throw std::runtime_error("device selection: " + err);
        const PhysDev& pd = *sel.a;
        rep.line("selection: %s", sel.note.substr(0, sel.note.find(';')).c_str());

        wd.stage("surface");
        make_surface(cx, inst, win);
        settle_extent(cx, pd, win);
        vin.surface_real = cx.surface_kind.rfind("xcb", 0) == 0;

        wd.stage("test 1 inventory");
        inventory(cx, pd);
        vin.fams = cx.fams;
        if (cx.plan.g < 0) throw std::runtime_error("no graphics queue family");
        if (cx.surface && !cx.usage_dst)
            throw std::runtime_error("the surface does not allow TRANSFER_DST on swapchain images: no copy-in is possible on "
                                     "any queue");
        create_device(cx, pd, op_timeout);
        rep.kv_b("pp_surface_present_from_g", cx.fams[cx.g.fam].present);

        if (cx.surface) {
            // Budget: the G control and six runs per X in test 2 (weight 1 each), one test 3 per X or one G-only (4 each).
            const size_t nx = cx.xs.size();
            cx.budget.weight_left = kT2Weight * static_cast<double>(1 + 6 * nx) +
                                    (o.no_timing ? 0.0 : kT3Weight * static_cast<double>(std::max<size_t>(1, nx)));
            wd.stage("test 2 present");
            rep.line("== test 2: present from another queue family (%u frames per run, %s) ==", o.frames, present_mode_name(cx.pmode));
            if (cx.xs.empty()) rep.line("  no candidate X: nothing to present from; G-only control run follows");
            const T2 gc = run_t2(cx, nullptr, false, T2Mode::XOnly, "pp_t2_g_only", cx.budget.take(kT2Weight, o.t2_deadline_s));
            if (cx.dev.poisoned) throw TimeoutFail("device wedged in pp_t2_g_only");
            vin.g_control_ok = pl::t2_ok(gc.outcome);
            g_control = pl::t2_outcome_name(gc.outcome);
            std::vector<bool> conc_ok(cx.xs.size(), false);
            for (size_t i = 0; i < cx.xs.size(); ++i) {
                Queue& x = cx.xs[i];
                const std::string base = "pp_t2_f" + std::to_string(x.fam) + (x.self_test ? "_selftest" : "");
                pl::CandidateResult cr;
                cr.family = x.fam;
                // A sharing mode counts when both of the layer's paths work in it: B's frames (x_only: X writes the image)
                // and A's own frames (g_render_x_present: G writes it, X presents). alternate is reported, not required.
                bool only_throttled = true;
                std::string x_only_ok;
                for (const bool conc : {true, false}) {
                    bool x_ok = false, gr_ok = false, throttled = false;
                    for (const T2Mode mode : {T2Mode::XOnly, T2Mode::Alternate, T2Mode::GRender}) {
                        const std::string tag = base + (conc ? "_concurrent_" : "_exclusive_") + t2_mode_name(mode);
                        wd.stage(tag);
                        const T2 r = run_t2(cx, &x, conc, mode, tag, cx.budget.take(kT2Weight, o.t2_deadline_s));
                        if (cx.dev.poisoned) throw TimeoutFail("device wedged in " + tag);
                        cr.verify_bad |= r.outcome == pl::T2Outcome::Mismatch;
                        cr.refused |= mode != T2Mode::Alternate && r.outcome == pl::T2Outcome::Refused;
                        const bool ok = pl::t2_ok(r.outcome);
                        if (ok && mode != T2Mode::Alternate) throttled |= r.outcome == pl::T2Outcome::Throttled;
                        if (mode == T2Mode::XOnly) x_ok = ok;
                        if (mode == T2Mode::GRender) gr_ok = ok;
                        if (!ok && mode != T2Mode::Alternate && cr.present_error.empty())
                            cr.present_error = std::string(conc ? "CONCURRENT " : "EXCLUSIVE ") + t2_mode_name(mode) + ": " +
                                               (r.first_error.empty() ? r.note : r.first_error);
                    }
                    const std::string m = conc ? "concurrent" : "exclusive";
                    if (x_ok) append_item(x_only_ok, m);
                    if (gr_ok) append_item(cr.g_render_ok, m);
                    if (x_ok && gr_ok) {
                        cr.present_ok = true;
                        only_throttled &= throttled;
                        append_item(cr.modes_ok, m);
                        if (conc) conc_ok[i] = true;
                    }
                }
                cr.throttled = cr.present_ok && only_throttled;
                rep.kv_s(base + "_sharing_modes_ok", cr.modes_ok.empty() ? "none" : cr.modes_ok);
                rep.kv_s(base + "_x_only_ok", x_only_ok.empty() ? "none" : x_only_ok);
                rep.kv_s(base + "_g_render_x_present_ok", cr.g_render_ok.empty() ? "none" : cr.g_render_ok);
                if (!x.self_test) vin.cands.push_back(cr);
            }

            wd.stage("test 3 timing");
            if (o.no_timing) {
                rep.line("== test 3: skipped (--no-timing) ==");
                rep.kv_s("pp_t3", "skipped");
            } else {
                rep.line("== test 3: does X run while G is busy? ==");
                std::string s, e;
                // A wedge here ends the timing tests, not the evidence of test 2 (kept in the verdict's reason).
                try {
                    if (cx.xs.empty()) {
                        guarded_t3(cx, nullptr, false, cx.budget.take(kT3Weight, o.t3_deadline_s), &s, &e);
                        summary.push_back(s);
                    }
                    for (size_t i = 0; i < cx.xs.size(); ++i) {
                        Queue& x = cx.xs[i];
                        pl::CandidateResult* cr = nullptr;
                        for (pl::CandidateResult& c : vin.cands)
                            if (c.family == x.fam) cr = &c;
                        const double dl = cx.budget.take(kT3Weight, o.t3_deadline_s);
                        if (!x.self_test && (!cr || !cr->present_ok)) {
                            rep.line("  family %u: skipped (its present did not work in test 2)", x.fam);
                            continue;
                        }
                        wd.stage("test 3 family " + std::to_string(x.fam));
                        s.clear();
                        e.clear();
                        try {
                            const pl::Timing t = guarded_t3(cx, &x, conc_ok[i], dl, &s, &e);
                            if (cr) {
                                cr->timing = t;
                                cr->timing_error = e;
                            }
                        } catch (const TimeoutFail& te) {
                            if (cr) cr->timing_error = std::string("wedged: ") + te.what();
                            s = "family " + std::to_string(x.fam) + ": test 3 wedged: " + te.what();
                            summary.push_back((x.self_test ? "SELF-TEST (X = G's queue, not a finding): " : "") + s);
                            throw;
                        }
                        summary.push_back((x.self_test ? "SELF-TEST (X = G's queue, not a finding): " : "") + s);
                    }
                } catch (const TimeoutFail& te) {
                    rep.line("FAIL timeout in test 3: %s (test 2 results stand)", te.what());
                    if (cx.xs.empty()) summary.push_back(std::string("G only: test 3 wedged: ") + te.what());
                }
            }
        }
    } catch (const TimeoutFail& e) {
        rep.line("FAIL timeout: %s", e.what());
        vin.setup_ok = false;
        vin.setup_error = std::string("timeout: ") + e.what();
    } catch (const std::exception& e) {
        rep.line("FAIL %s", e.what());
        vin.setup_ok = false;
        vin.setup_error = e.what();
    }

    rep.line("== test 4: presentation latency through the compositor ==");
    rep.line("  NOT MEASURED: the probe sees when its copy finished, when vkQueuePresentKHR returned and (with "
             "VK_KHR_present_wait) when the driver reported the present done, not when the compositor showed the image");
    rep.kv_s("pp_compositor_latency", "not_measured");

    // Teardown: queue pools and device, then surface, messenger, window; the instance last (its destructor).
    destroy_queue_pools(cx);
    cx.dev.destroy();
    if (!cx.dev.poisoned && cx.surface && pf.vkDestroySurfaceKHR) pf.vkDestroySurfaceKHR(inst.h, cx.surface, nullptr);
    if (messenger && pf.vkDestroyDebugUtilsMessengerEXT) pf.vkDestroyDebugUtilsMessengerEXT(inst.h, messenger, nullptr);
    win.close();

    vin.req_w = cx.o.win_w;
    vin.req_h = cx.o.win_h;
    vin.surface_mismatch = cx.swap_mismatch;
    rep.kv_s("pp_swapchain_extent_mismatch", cx.swap_mismatch.empty() ? "none" : cx.swap_mismatch);
    const pl::Verdict v = pl::decide(vin);
    rep.line("---- summary ----");
    if (args.has("validation")) {
        rep.kv_u("pp_validation_errors", g_val_errors.load());
        rep.kv_u("pp_validation_warnings", g_val_warnings.load());
    }
    std::string sum = std::string("surface=") + cx.surface_kind + " " + (cx.swap_extent.empty() ? "no swapchain" : cx.swap_extent) +
                      " " + format_name(cx.sfmt.format) + " " + present_mode_name(cx.pmode) +
                      "; usage TRANSFER_DST=" + (cx.usage_dst ? "yes" : "NO") + " TRANSFER_SRC=" + (cx.usage_src ? "yes" : "no") +
                      "; G=family " + std::to_string(cx.plan.g) + " (G-only control " + g_control + ")";
    for (const pl::CandidateResult& c : vin.cands) {
        sum += "; family " + std::to_string(c.family) + " present " +
               (c.present_ok ? "ok (" + c.modes_ok + (c.throttled ? ", throttled" : "") + ")" : "FAILED") +
               ", G-render/X-present ok: " + (c.g_render_ok.empty() ? "none" : c.g_render_ok);
    }
    for (const std::string& s : summary) sum += "; " + s;
    sum += "; compositor latency not measured";
    rep.kv_s("PRESENT_PROBE_SUMMARY", sum);
    rep.kv_s(kVerdictKey, pl::verdict_name(v.rank));
    if (!v.reason.empty()) rep.kv_s(std::string(kVerdictKey) + "_REASON", v.reason);
    rep.close();
    return pl::exit_code(v.rank);
}
