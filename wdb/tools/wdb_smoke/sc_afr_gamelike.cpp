// afr_gamelike (windowed only, explicit only): a game-like workload for tuning and checking alternate-frame rendering without a
// real game. Each frame, in one primary command buffer:
//   0. every --gl-upload-every frames: the CPU fills a staging buffer (--gl-upload-mb) and copies it to a streaming texture
//   1. depth pre-pass        (D32: the centred quad inside an occlusion query, then the tiles)
//   2. G-buffer pass         (RGBA8: clear + the centred quad + --gl-draws small tiles, one vkCmdDraw each; rectangle and colour
//                             of every draw come from this frame's slot of a host-written storage-buffer ring; with
//                             --gl-threads > 1 recorded into secondary command buffers on that many threads)
//   3. lighting              (--gl-passes full-screen passes, lit = G-buffer; the fragment loop is the GPU cost)
//   4. temporal accumulation (--gl-history on: hist[k%2] = hist[(k+1)%2] + step, i.e. it reads LAST frame's history target)
//   5. post                  (swapchain = lit + hist[k%2])
// --gl-hist-extra n (0..3), before step 1: n more cross-frame images, each read (one texel copied to a buffer: what the frame takes
// from last frame's contents, a read the layer's recon sees) and then fully rewritten by a render-pass clear: a depth history
// (D32, WxH), motion vectors (R16G16_SFLOAT, WxH), an exposure value (R32_SFLOAT, 1x1). Not part of the expected pixels: they
// exist to measure what WDB_AFR_DEPSYNC=auto copies per owner change (docs/AFR.md 17.8).
// --gl-split late|early (ruling 67): the frame in several submits on the same queue. late: steps 0-3 (the heavy work into the
// offscreen targets), then step 4 (the temporal pass: reads last frame's history, writes the new one), then step 5 and the
// readback (the present pass; it waits for the acquire and signals the present's semaphore and the slot's fence). early: steps
// 0-4 in the first submit (the history is read there), step 5 in the second. --gl-hist-rest attachment: the ping-pong history
// targets rest in COLOR_ATTACHMENT_OPTIMAL between frames (the temporal pass moves the one it reads to SHADER_READ_ONLY, the post
// the one it reads, and both go back after the post), so a submit before the temporal pass cannot read them through a descriptor.
// The pixels are those of the unsplit frame.
// --gl-tex on (pair mode, PMR-9): the lighting adds the streamed texture (its second input), so the checked texels show the last upload
// (gamelike_logic.h gl_tex_read); with --gl-upload-every 2 under ab the uploads are in card A's frames only.
// --gl-bufw own|ts|conflict (ruling 60, PMR-1): a compute dispatch advances a 16-byte device-local storage buffer every frame (nothing
// reads it: lavapipe has one memory, the point is where pair mode places the work): own = its own command buffer, first in the frame's
// batch; ts = the same between two timestamps; conflict = at the start of the frame's own command buffer (which has the readback);
// readback = own, plus a copy of the buffer into a host-visible buffer (ruling 81c: its only side effect is that readback);
// hvstore = own, with the storage buffer itself in host-visible memory (M1R-11: a shader store into shared memory).
// (--gl-upload-queue second: step 0's copy is its own command buffer on a second queue of the same family, signalling a semaphore
// the frame's submit waits for) plus a timestamp pair around the whole command buffer, read when the slot is reused, and the occlusion query read then too
// (at least one frame later). Expected pixels: gamelike_logic.h. Machine-readable lines as in sc_afr_dep.cpp:
//   AFR_FORMAT scenario=afr_gamelike format=<name> order=<bgra|rgba> srgb=0 extent=<w>x<h> inflight=<n>
//   AFR_EXPECT scenario=afr_gamelike frame=<k> px0=<8 hex> pxc=<8 hex>
//   AFR_SELFCHECK scenario=afr_gamelike frames=<n> bad=<n> first_bad=<k>          (the application's own readback; see below)
//   AFR_GAMELIKE frames=<n> extent=<w>x<h> present_mode=<m> draws=<n> passes=<n> threads=<n> history=<0|1> upload_mb=<n>
//     upload_every=<n> cpu_ms=<f> gpu_ms_target=<f> queries=<0|1> iters=<n> fps=<f> ft_us_avg=<n> ft_us_p50=<n> ft_us_p90=<n> ft_us_p99=<n>
//     ft_us_max=<n> rec_us_avg=<n> busy_us_avg=<n> gpu_us_avg=<n> gpu_us_p50=<n> occl_bad=<n>
// ft_*: present-to-present intervals of the application; rec_us: CPU time to record a frame; busy_us: the --gl-cpu-ms spin;
// gpu_us: timestamp delta of the frame's command buffer (0 when the queue has no timestamps). fps counts presents over the run.
// Self-check: as the dep scenarios, the frame copies texel (0,0) and the centre texel to a host buffer and compares them
// (WDB_SMOKE_SELFCHECK=0 drops that copy so exec=owner routes the frame as render work and AFR_FRAME is the only check).
// Under exec=owner without dependency synchronisation the history is wrong on every frame whose owner did not render the
// previous one: a deterministic wrong pixel (afr_dep_pingpong's mechanism inside a full frame). UNORM swapchains only.
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

#include "afr_dep_logic.h"
#include "gamelike_logic.h"
#include "scenarios.h"
#include "shaders/smoke_bufstate.comp.spv.h"
#include "shaders/smoke_gl.frag.spv.h"
#include "shaders/smoke_gl.vert.spv.h"
#include "shaders/smoke_gl_pass.frag.spv.h"
#include "shaders/smoke_xq.comp.spv.h"
#include "shaders/smoke_rect.frag.spv.h"
#include "shaders/smoke_rect.vert.spv.h"
#include "shaders/smoke_split.rchit.spv.h"
#include "shaders/smoke_split.rgen.spv.h"
#include "shaders/smoke_split.rmiss.spv.h"
#include "shaders/smoke_split_rq.comp.spv.h"
#include "shaders/smoke_split_w.comp.spv.h"
#include "shaders/smoke_split_w.frag.spv.h"

namespace smoke {

namespace {

constexpr VkFormat kOff = VK_FORMAT_R8G8B8A8_UNORM;
constexpr VkFormat kDepth = VK_FORMAT_D32_SFLOAT;

uint64_t gl_now_ns() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

bool gl_selfcheck() {
    const char* v = std::getenv("WDB_SMOKE_SELFCHECK");
    return !(v && std::strcmp(v, "0") == 0);
}

struct GlSwap {
    VkSwapchainKHR sc = VK_NULL_HANDLE;
    VkFormat fmt = VK_FORMAT_UNDEFINED;
    bool bgra = false;
    VkImageUsageFlags usage = 0;
    VkExtent2D ext{};
    VkPresentModeKHR pm = VK_PRESENT_MODE_FIFO_KHR;
    std::vector<VkImage> images;
    std::vector<Res<VkImageView>> views;
    std::vector<Res<VkSemaphore>> done;
};

void make_swap(Ctx& c, GlSwap& s) {
    if (!c.caps.swapchain) throw Skip("VK_KHR_swapchain not available on this device");
    VkSurfaceKHR surf = c.make_surface();
    VkSurfaceCapabilitiesKHR caps{};
    VKCHK(vk.GetPhysicalDeviceSurfaceCapabilitiesKHR(c.pd, surf, &caps));
    uint32_t nf = 0;
    VKCHK(vk.GetPhysicalDeviceSurfaceFormatsKHR(c.pd, surf, &nf, nullptr));
    std::vector<VkSurfaceFormatKHR> fmts(nf);
    VKCHK(vk.GetPhysicalDeviceSurfaceFormatsKHR(c.pd, surf, &nf, fmts.data()));
    bool found = false;
    VkSurfaceFormatKHR sf{};
    for (const auto& f : fmts)
        if ((f.format == VK_FORMAT_B8G8R8A8_UNORM || f.format == VK_FORMAT_R8G8B8A8_UNORM) && f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
            sf = f;
            found = true;
            break;
        }
    if (!found) throw Skip("the surface offers no B8G8R8A8_UNORM / R8G8B8A8_UNORM format with SRGB_NONLINEAR");
    s.fmt = sf.format;
    s.bgra = s.fmt == VK_FORMAT_B8G8R8A8_UNORM;
    if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) throw Skip("the swapchain cannot be a colour attachment");
    s.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | (caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    s.ext = caps.currentExtent;
    if (s.ext.width == 0xFFFFFFFFu) {
        s.ext.width = std::min(std::max(c.opt.width, caps.minImageExtent.width), caps.maxImageExtent.width);
        s.ext.height = std::min(std::max(c.opt.height, caps.minImageExtent.height), caps.maxImageExtent.height);
    }
    uint32_t count = caps.minImageCount + 1;
    if (caps.maxImageCount && count > caps.maxImageCount) count = caps.maxImageCount;
    VkCompositeAlphaFlagBitsKHR alpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    for (VkCompositeAlphaFlagBitsKHR a : {VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR, VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR,
                                          VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR})
        if (caps.supportedCompositeAlpha & a) { alpha = a; break; }
    const std::string want = c.opt.present_mode.empty() ? "immediate" : c.opt.present_mode;
    const VkPresentModeKHR wm = want == "immediate" ? VK_PRESENT_MODE_IMMEDIATE_KHR : want == "mailbox" ? VK_PRESENT_MODE_MAILBOX_KHR : VK_PRESENT_MODE_FIFO_KHR;
    uint32_t npm = 0;
    VKCHK(vk.GetPhysicalDeviceSurfacePresentModesKHR(c.pd, surf, &npm, nullptr));
    std::vector<VkPresentModeKHR> pms(npm);
    VKCHK(vk.GetPhysicalDeviceSurfacePresentModesKHR(c.pd, surf, &npm, pms.data()));
    for (VkPresentModeKHR m : pms)
        if (m == wm) s.pm = m;
    auto ci = sinit<VkSwapchainCreateInfoKHR>(VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR);
    ci.surface = surf;
    ci.minImageCount = count;
    ci.imageFormat = sf.format;
    ci.imageColorSpace = sf.colorSpace;
    ci.imageExtent = s.ext;
    ci.imageArrayLayers = 1;
    ci.imageUsage = s.usage;
    ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.preTransform = caps.currentTransform;
    ci.compositeAlpha = alpha;
    ci.presentMode = s.pm;
    ci.clipped = VK_TRUE;
    VKCHK(vk.CreateSwapchainKHR(c.dev, &ci, nullptr, &s.sc));
    uint32_t ni = 0;
    VKCHK(vk.GetSwapchainImagesKHR(c.dev, s.sc, &ni, nullptr));
    s.images.assign(ni, VK_NULL_HANDLE);
    VKCHK(vk.GetSwapchainImagesKHR(c.dev, s.sc, &ni, s.images.data()));
    Ctx* cp = &c;
    for (VkImage img : s.images) {
        s.done.push_back(c.semaphore(false));
        auto vi = sinit<VkImageViewCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO);
        vi.image = img;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = s.fmt;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkImageView v = VK_NULL_HANDLE;
        VKCHK(vk.CreateImageView(c.dev, &vi, nullptr, &v));
        s.views.push_back(c.own(v, [cp](VkImageView h) { vk.DestroyImageView(cp->dev, h, nullptr); }));
    }
}

// A graphics pipeline for dynamic rendering: `fs` may be null (depth only), `color` / `depth` UNDEFINED when absent.
Res<VkPipeline> make_pipe(Ctx& c, VkShaderModule vs, VkShaderModule fs, VkPipelineLayout pl, VkFormat color, VkFormat depth, bool dwrite,
                          VkCompareOp cmp, VkPipelineCreateFlags flags = 0) {
    VkPipelineShaderStageCreateInfo st[2]{};
    st[0] = sinit<VkPipelineShaderStageCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO);
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    st[0].module = vs;
    st[0].pName = "main";
    st[1] = sinit<VkPipelineShaderStageCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO);
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    st[1].module = fs;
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
    auto dss = sinit<VkPipelineDepthStencilStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO);
    dss.depthTestEnable = depth != VK_FORMAT_UNDEFINED ? VK_TRUE : VK_FALSE;
    dss.depthWriteEnable = dwrite ? VK_TRUE : VK_FALSE;
    dss.depthCompareOp = cmp;
    VkPipelineColorBlendAttachmentState cba{};
    cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    auto cb = sinit<VkPipelineColorBlendStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO);
    cb.attachmentCount = color != VK_FORMAT_UNDEFINED ? 1 : 0;
    cb.pAttachments = &cba;
    const VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    auto ds = sinit<VkPipelineDynamicStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO);
    ds.dynamicStateCount = 2;
    ds.pDynamicStates = dyn;
    auto ri = sinit<VkPipelineRenderingCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO);
    ri.colorAttachmentCount = color != VK_FORMAT_UNDEFINED ? 1 : 0;
    ri.pColorAttachmentFormats = &color;
    ri.depthAttachmentFormat = depth;
    auto gi = sinit<VkGraphicsPipelineCreateInfo>(VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO);
    gi.pNext = &ri;
    gi.stageCount = fs ? 2 : 1;
    gi.pStages = st;
    gi.pVertexInputState = &vi;
    gi.pInputAssemblyState = &ia;
    gi.pViewportState = &vp;
    gi.pRasterizationState = &rs;
    gi.pMultisampleState = &ms;
    gi.pDepthStencilState = depth != VK_FORMAT_UNDEFINED ? &dss : nullptr;
    gi.pColorBlendState = &cb;
    gi.pDynamicState = &ds;
    gi.layout = pl;
    gi.flags = flags;  // round 12b: VK_PIPELINE_CREATE_DESCRIPTOR_BUFFER_BIT_EXT (afr_descbuf split)
    VkPipeline p = VK_NULL_HANDLE;
    VKCHK(vk.CreateGraphicsPipelines(c.dev, VK_NULL_HANDLE, 1, &gi, nullptr, &p));
    Ctx* cp = &c;
    return c.own(p, [cp](VkPipeline h) { vk.DestroyPipeline(cp->dev, h, nullptr); });
}

// The D32 depth target (Ctx::image2d makes colour views only).
struct DepthImg {
    Ctx* c = nullptr;
    VkImage i = VK_NULL_HANDLE;
    VkDeviceMemory m = VK_NULL_HANDLE;
    VkImageView v = VK_NULL_HANDLE;
    ~DepthImg() {
        if (!c || c->poisoned) return;
        if (v) vk.DestroyImageView(c->dev, v, nullptr);
        if (i) vk.DestroyImage(c->dev, i, nullptr);
        if (m) vk.FreeMemory(c->dev, m, nullptr);
    }
};

void make_depth(Ctx& c, DepthImg& d, uint32_t w, uint32_t h, VkImageUsageFlags extra_usage = 0) {
    d.c = &c;
    auto ii = sinit<VkImageCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO);
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = kDepth;
    ii.extent = {w, h, 1};
    ii.mipLevels = 1;
    ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | extra_usage;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VKCHK(vk.CreateImage(c.dev, &ii, nullptr, &d.i));
    VkMemoryRequirements req{};
    vk.GetImageMemoryRequirements(c.dev, d.i, &req);
    int t = c.find_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
    if (t < 0) t = c.find_type(req.memoryTypeBits, 0, 0);
    if (t < 0) throw Fail("no memory type for the depth image");
    auto ai = sinit<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = static_cast<uint32_t>(t);
    VKCHK(vk.AllocateMemory(c.dev, &ai, nullptr, &d.m));
    VKCHK(vk.BindImageMemory(c.dev, d.i, d.m, 0));
    auto vi = sinit<VkImageViewCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO);
    vi.image = d.i;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = kDepth;
    vi.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
    VKCHK(vk.CreateImageView(c.dev, &vi, nullptr, &d.v));
}

void depth_barrier(VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to) {
    auto ib = sinit<VkImageMemoryBarrier>(VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER);
    ib.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    ib.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    ib.oldLayout = from;
    ib.newLayout = to;
    ib.srcQueueFamilyIndex = ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    ib.image = img;
    ib.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
    vk.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &ib);
}

// --gl-mips (ruling 65): a colour image with mip levels and one view per level (each level is written by a render pass: transfer
// commands would be replayed on the device that does not own the frame, and the image would never need a copy).
struct MipImg {
    Ctx* c = nullptr;
    VkImage i = VK_NULL_HANDLE;
    VkDeviceMemory m = VK_NULL_HANDLE;
    VkImageView v[kGlMips] = {};
    ~MipImg() {
        if (!c || c->poisoned) return;
        for (VkImageView x : v)
            if (x) vk.DestroyImageView(c->dev, x, nullptr);
        if (i) vk.DestroyImage(c->dev, i, nullptr);
        if (m) vk.FreeMemory(c->dev, m, nullptr);
    }
};
void make_mip(Ctx& c, MipImg& d, uint32_t w, uint32_t h, uint32_t mips) {
    d.c = &c;
    auto ii = sinit<VkImageCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO);
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = kOff;
    ii.extent = {w, h, 1};
    ii.mipLevels = mips;
    ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VKCHK(vk.CreateImage(c.dev, &ii, nullptr, &d.i));
    VkMemoryRequirements req{};
    vk.GetImageMemoryRequirements(c.dev, d.i, &req);
    int t = c.find_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
    if (t < 0) t = c.find_type(req.memoryTypeBits, 0, 0);
    if (t < 0) throw Fail("no memory type for the mip image");
    auto ai = sinit<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = static_cast<uint32_t>(t);
    VKCHK(vk.AllocateMemory(c.dev, &ai, nullptr, &d.m));
    VKCHK(vk.BindImageMemory(c.dev, d.i, d.m, 0));
    for (uint32_t l = 0; l < mips && l < kGlMips; ++l) {
        auto vi = sinit<VkImageViewCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO);
        vi.image = d.i;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = kOff;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, l, 1, 0, 1};
        VKCHK(vk.CreateImageView(c.dev, &vi, nullptr, &d.v[l]));
    }
}
void mip_barrier(VkCommandBuffer cb, VkImage img, uint32_t mips, VkImageLayout from, VkImageLayout to) {
    auto ib = sinit<VkImageMemoryBarrier>(VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER);
    ib.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    ib.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    ib.oldLayout = from;
    ib.newLayout = to;
    ib.srcQueueFamilyIndex = ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    ib.image = img;
    ib.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, mips, 0, 1};
    vk.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &ib);
}

struct GlSlot {
    Res<VkSemaphore> acquire;
    Res<VkFence> fence;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    VkCommandBuffer up_cb = VK_NULL_HANDLE;  // --gl-upload-queue second: this frame's upload, on the second queue
    VkCommandBuffer bw_cb = VK_NULL_HANDLE;  // --gl-bufw own|ts: the frame's buffer-writing dispatch, first in the frame's batch
    VkCommandBuffer bw2_cb = VK_NULL_HANDLE;  // --gl-bufw-split on: the second list (dispatch + readback), first in the frame's batch
    Res<VkSemaphore> up_sem;
    Buf ring;     // this slot's per-draw data: (draws + 1) x {vec4 rect; vec4 colour}, written by the CPU
    Buf draws;    // device-local copy the vertex shader reads (copied from `ring` at the start of the frame)
    Buf staging;  // the streaming upload's source
    Buf rb;       // texel (0,0) at word 0, centre texel at word 1
    VkDescriptorSet draw_set = VK_NULL_HANDLE;
    std::vector<Res<VkCommandPool>> pools;  // one per recording thread (secondaries)
    std::vector<VkCommandBuffer> sec;
    std::vector<VkCommandBuffer> early;  // --gl-split: the frame's earlier submits (the last one carries the fence and covers them)
    bool pending = false;
    uint32_t frame = 0;
    uint32_t exp0 = 0, expc = 0;
    uint32_t own0 = 0, ownc = 0;  // --gl-expect own: the own-history picture (AFR_EXPECT_OWN)
};

void viewport(VkCommandBuffer cb, uint32_t w, uint32_t h) {
    const VkViewport vp{0, 0, static_cast<float>(w), static_cast<float>(h), 0.0f, 1.0f};
    const VkRect2D sc{{0, 0}, {w, h}};
    vk.CmdSetViewport(cb, 0, 1, &vp);
    vk.CmdSetScissor(cb, 0, 1, &sc);
}

void begin_color(VkCommandBuffer cb, VkImageView v, uint32_t w, uint32_t h, VkAttachmentLoadOp load, const float* clear, VkImageView depth,
                 VkRenderingFlags flags = 0) {
    auto ca = sinit<VkRenderingAttachmentInfo>(VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO);
    ca.imageView = v;
    ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    ca.loadOp = load;
    ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    if (clear) std::memcpy(ca.clearValue.color.float32, clear, 4 * sizeof(float));
    auto da = sinit<VkRenderingAttachmentInfo>(VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO);
    da.imageView = depth;
    da.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    da.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    da.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    auto ri = sinit<VkRenderingInfo>(VK_STRUCTURE_TYPE_RENDERING_INFO);
    ri.flags = flags;
    ri.renderArea = {{0, 0}, {w, h}};
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &ca;
    if (depth) ri.pDepthAttachment = &da;
    vk.CmdBeginRendering(cb, &ri);
}

}  // namespace

void sc_afr_gamelike(Ctx& c) {
    const char* name = "afr_gamelike";
    if (!c.opt.windowed) throw Skip("windowed only (run with --windowed)");
    c.pair_frame = 0;  // WDB_SMOKE_PAIR_FRAMES: this loop states its frame ids
    c.pair_frames = true;
    if (c.opt.surface_format == "srgb") throw Skip("UNORM swapchains only: the expected pixels are sums of stored bytes");
    if (!c.caps.dynrender) throw Skip("dynamic rendering not supported (needs Vulkan 1.3 or VK_KHR_dynamic_rendering)");
    const Opts& o = c.opt;
    const uint32_t nframes = o.frames;
    const uint32_t depth = 2;
    const uint32_t nthreads = std::max(1u, std::min(8u, o.gl_threads));
    const uint32_t passes = std::max(1u, std::min(16u, o.gl_passes));
    const bool history = o.gl_history;
    const bool single = history && o.gl_history_single;  // ruling 66: one history image updated in place (hist[1]; hist[0] the scratch)
    const bool stat = o.gl_static;                         // ruling 66: an image rendered once (frame 0), read by every frame
    const bool pairs = history && o.gl_history_pairs;    // ruling 68.10: the ping-pong history restarted over two frames
    const GlHist hmode = !history ? GlHist::Off : single ? GlHist::Single : pairs ? GlHist::Pairs : GlHist::On;
    if (o.gl_expect_own && !single && !pairs) throw Skip("--gl-expect own needs --gl-history single or pairs");
    const uint32_t split = o.gl_split;  // 0 off, 1 late, 2 early (ruling 67)
    if (o.gl_hist_attachment && (!history || single)) throw Skip("--gl-hist-rest attachment needs --gl-history on (the ping-pong history)");
    const VkImageLayout hist_rest = o.gl_hist_attachment ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    const bool check = gl_selfcheck();
    set_stage("%s: setup", name);

    GlSwap sw;
    make_swap(c, sw);
    // Round 18 (pair mode WDB_PAIR_PRESENT_SCOPE=owner, M18-PRESENT-SCOPE.md): WDB_SMOKE_PSEM_RELAY=<frame>: from that frame on, the main
    // submit's present semaphore (sw.done[idx], waited by presents before) is waited by an EMPTY submit on the second queue of the family
    // (the main queue when there is none), which signals a relay semaphore per image; the present waits on the relay instead. A GPU
    // consumer of a present semaphore: the layer must demote it and give that wait both cards' shares (the pair mock's ps_consumer).
    uint32_t relay_from = 0;
    if (const char* rv = std::getenv("WDB_SMOKE_PSEM_RELAY")) relay_from = static_cast<uint32_t>(std::strtoul(rv, nullptr, 10));
    std::vector<Res<VkSemaphore>> relay;
    for (size_t i = 0; relay_from && i < sw.images.size(); ++i) relay.push_back(c.semaphore(false));
    const bool relay_second = relay_from && c.queues.size() > 1 && c.second_queue_same_family;
    if (relay_from)
        Reporter::get().line("%s: WDB_SMOKE_PSEM_RELAY=%u: from frame %u the present semaphore is waited by an empty submit on the %s queue, the present "
                             "waits on its relay semaphore", name, relay_from, relay_from, relay_second ? "second" : "main");
    const uint32_t W = sw.ext.width, H = sw.ext.height;
    const bool readback = check && (sw.usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    const GlGrid grid = gl_grid(o.gl_draws, W, H);
    const uint32_t ndraw = grid.draws + 1;  // + the centred quad (instance 0)
    Reporter::get().line("AFR_FORMAT scenario=%s format=%s order=%s srgb=0 extent=%ux%u inflight=%u", name,
                         sw.fmt == VK_FORMAT_B8G8R8A8_UNORM ? "B8G8R8A8_UNORM" : "R8G8B8A8_UNORM", sw.bgra ? "bgra" : "rgba", W, H, depth);
    c.report_extent(name, sw.ext);
    Reporter::get().line("%s: self-check=%s draws=%u passes=%u threads=%u history=%d upload_mb=%u every=%u cpu_ms=%.2f gpu_ms=%.2f", name,
                         readback ? "on" : (check ? "off (no TRANSFER_SRC)" : "off (WDB_SMOKE_SELFCHECK=0)"), grid.draws, passes, nthreads,
                         history ? 1 : 0, o.gl_upload_mb, o.gl_upload_every, o.gl_cpu_ms, o.gl_gpu_ms);

    // ---- Resources ---------------------------------------------------------------------------------------------------
    const VkImageUsageFlags offu = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    Img gbuf = c.image2d(W, H, kOff, offu), lit = c.image2d(W, H, kOff, offu);
    // --gl-history single: hist[0] is the scratch the pass draws (copied out), hist[1] the history (copied in)
    Img hist[2] = {c.image2d(W, H, kOff, offu | (single ? static_cast<VkImageUsageFlags>(VK_IMAGE_USAGE_TRANSFER_SRC_BIT) : 0u)),
                   c.image2d(W, H, kOff, offu | (single ? static_cast<VkImageUsageFlags>(VK_IMAGE_USAGE_TRANSFER_DST_BIT) : 0u))};
    Img simg;
    if (stat) simg = c.image2d(W, H, kOff, offu);
    // --gl-mips (ruling 65): mips[0] read at its base level, mips[1] at its last level, blitted into mixi (the lighting's second input)
    const bool mipson = o.gl_mips;
    MipImg mips[2];
    Img mixi;
    if (mipson) {
        if (W >> (kGlMips - 1) == 0 || H >> (kGlMips - 1) == 0) throw Skip("--gl-mips needs at least 8x8");
        make_mip(c, mips[0], W, H, kGlMips);
        make_mip(c, mips[1], W, H, kGlMips);
        mixi = c.image2d(W, H, kOff, offu | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    }
    DepthImg dimg;
    make_depth(c, dimg, W, H);
    const uint32_t up_bytes = o.gl_upload_mb * 1024u * 1024u;
    Img tex;
    if (up_bytes) tex = c.image2d(1024, o.gl_upload_mb * 256u, kOff, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
    Res<VkSampler> smp = c.sampler(VK_FILTER_NEAREST);
    const bool texon = o.gl_tex;
    if (texon && (!up_bytes || !o.gl_upload_every)) throw Skip("--gl-tex on needs --gl-upload-mb > 0 and --gl-upload-every > 0");
    if (texon && (tex.w < W || tex.h < H)) throw Skip("--gl-tex on: the streamed texture (1024 x 256 * --gl-upload-mb) is smaller than the window");
    // --gl-hist-extra: [0] depth history, [1] motion vectors, [2] exposure (1x1); xbuf takes the one texel each frame reads.
    const uint32_t nextra = std::min(3u, o.gl_hist_extra);
    // --gl-rt-layout: where the G-buffer and the lighting target rest between frames (ruling 56, AFR.md 17.9).
    const VkImageLayout rt_rest = o.gl_rt_attachment ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    // --gl-load load (ruling 63): the lighting target and the history being written keep their contents and are drawn over in
    // full, without a clear (Direct3D 12 and OpenGL bind a target so): the layer sees a read of last frame's contents, the
    // picture does not depend on it.
    const VkAttachmentLoadOp rt_load = o.gl_load ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    DepthImg xdepth;
    Img xcol[2];
    Buf xbuf;
    if (nextra >= 1) make_depth(c, xdepth, W, H, VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    if (nextra >= 2) xcol[0] = c.image2d(W, H, VK_FORMAT_R16G16_SFLOAT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    if (nextra >= 3) xcol[1] = c.image2d(1, 1, VK_FORMAT_R32_SFLOAT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    if (nextra) xbuf = c.buffer(64, VK_BUFFER_USAGE_TRANSFER_DST_BIT, Mem::Device);

    Res<VkDescriptorSetLayout> dsl_draw = c.set_layout({{0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, nullptr}});
    Res<VkDescriptorSetLayout> dsl_pass = c.set_layout({{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
                                                         {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr}});
    Res<VkPipelineLayout> pl_draw = c.pipe_layout({dsl_draw}, {});
    Res<VkPipelineLayout> pl_pass = c.pipe_layout({dsl_pass}, {{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 48}});
    Res<VkShaderModule> vs_draw = c.shader(smoke_gl_vert_spv, sizeof smoke_gl_vert_spv);
    Res<VkShaderModule> fs_draw = c.shader(smoke_gl_frag_spv, sizeof smoke_gl_frag_spv);
    const Spv rv = spv_rect_vert();
    Res<VkShaderModule> vs_pass = c.shader(rv.data, rv.bytes);
    Res<VkShaderModule> fs_pass = c.shader(smoke_gl_pass_frag_spv, sizeof smoke_gl_pass_frag_spv);
    Res<VkPipeline> p_pre = make_pipe(c, vs_draw, VK_NULL_HANDLE, pl_draw, VK_FORMAT_UNDEFINED, kDepth, true, VK_COMPARE_OP_LESS);
    Res<VkPipeline> p_gbuf = make_pipe(c, vs_draw, fs_draw, pl_draw, kOff, kDepth, false, VK_COMPARE_OP_LESS_OR_EQUAL);
    // --gl-ring off: smoke_rect's shaders, rectangle and colour as push constants read from the ring on the CPU.
    const bool ring = o.gl_ring;
    const Spv rf = spv_rect_frag();
    Res<VkShaderModule> fs_rect = c.shader(rf.data, rf.bytes);
    Res<VkPipelineLayout> pl_rect = c.pipe_layout({}, {{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32}});
    Res<VkPipeline> p_pre_pc = make_pipe(c, vs_pass, VK_NULL_HANDLE, pl_rect, VK_FORMAT_UNDEFINED, kDepth, true, VK_COMPARE_OP_LESS);
    Res<VkPipeline> p_gbuf_pc = make_pipe(c, vs_pass, fs_rect, pl_rect, kOff, kDepth, false, VK_COMPARE_OP_LESS_OR_EQUAL);
    Res<VkPipeline> p_off = make_pipe(c, vs_pass, fs_pass, pl_pass, kOff, VK_FORMAT_UNDEFINED, false, VK_COMPARE_OP_ALWAYS);
    Res<VkPipeline> p_swap = make_pipe(c, vs_pass, fs_pass, pl_pass, sw.fmt, VK_FORMAT_UNDEFINED, false, VK_COMPARE_OP_ALWAYS);

    Res<VkDescriptorPool> dpool = c.desc_pool(depth + 8, {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, depth}, {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 16}});
    auto write_pass_set = [&](VkDescriptorSet s, VkImageView a, VkImageView b) {
        VkDescriptorImageInfo ii[2] = {{smp, a, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}, {smp, b, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}};
        auto w = sinit<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
        w.dstSet = s;
        w.dstBinding = 0;
        w.descriptorCount = 2;
        w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        w.pImageInfo = ii;
        vk.UpdateDescriptorSets(c.dev, 1, &w, 0, nullptr);
    };
    const VkDescriptorSet set_light = c.alloc_set(dpool, dsl_pass);
    write_pass_set(set_light, gbuf.v, stat ? simg.v : mipson ? mixi.v : texon ? tex.v : gbuf.v);
    VkDescriptorSet set_taa[2], set_post[2];
    for (uint32_t p = 0; p < 2; ++p) {
        set_taa[p] = c.alloc_set(dpool, dsl_pass);  // writes hist[p], reads hist[p ^ 1]
        write_pass_set(set_taa[p], hist[p ^ 1].v, lit.v);
        set_post[p] = c.alloc_set(dpool, dsl_pass);
        write_pass_set(set_post[p], lit.v, hist[p].v);
    }

    const bool queries = o.gl_queries && o.gl_occl;  // the occlusion query (--gl-queries on)
    const bool have_ts = o.gl_queries && c.Q().ts_bits != 0;  // the timestamp pair (--gl-queries on | ts)
    const uint32_t ts_extra = std::getenv("WDB_SMOKE_GL_TS_EXTRA") ? static_cast<uint32_t>(std::strtoul(std::getenv("WDB_SMOKE_GL_TS_EXTRA"), nullptr, 10)) : 0u;
    Res<VkQueryPool> qts, qoc;
    if (have_ts) qts = c.query_pool(VK_QUERY_TYPE_TIMESTAMP, 2 * depth);
    if (queries) qoc = c.query_pool(VK_QUERY_TYPE_OCCLUSION, depth);
    const double ts_ns = c.props.limits.timestampPeriod;
    // --gl-bufw: the state buffer, the dispatch and (ts) its timestamp pool
    const uint32_t bufw = o.gl_bufw;
    Buf bw_state, bw_rb;
    Res<VkDescriptorSetLayout> bw_dsl;
    Res<VkPipelineLayout> bw_pl;
    Res<VkShaderModule> bw_sm;
    std::vector<Res<VkPipeline>> bw_pipes;  // --gl-bufw-pipes: distinct pipelines of the same shader
    Res<VkDescriptorPool> bw_pool;
    Res<VkQueryPool> bw_ts;
    VkDescriptorSet bw_set = VK_NULL_HANDLE;
    Buf bw2_state, bw2_rb;  // --gl-bufw-split on (round 18d): the second list's buffer and its readback
    VkDescriptorSet bw2_set = VK_NULL_HANDLE;
    if (bufw) {
        VkDescriptorSetLayoutBinding bb{};
        bb.binding = 0;
        bb.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        bb.descriptorCount = 1;
        bb.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        bw_dsl = c.set_layout({bb});
        bw_pl = c.pipe_layout({bw_dsl}, {});
        bw_sm = c.shader(smoke_bufstate_comp_spv, sizeof smoke_bufstate_comp_spv);
        for (uint32_t i = 0; i < o.gl_bufw_pipes; ++i) {
            // --gl-bufw-variants on (round 19): a map entry for an id the shader does not declare (allowed by the specification; it changes
            // nothing in the pipeline) so that each pipeline has its own WDB_PAIR_PIPE_OWNER hash
            const uint32_t val = i;
            const VkSpecializationMapEntry me{4000u, 0u, sizeof val};
            const VkSpecializationInfo si{1u, &me, sizeof val, &val};
            bw_pipes.push_back(c.compute_pipe(bw_sm, bw_pl, o.gl_bufw_variants ? &si : nullptr));
        }
        bw_state = c.buffer(16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                            bufw == 5 ? Mem::Readback : Mem::Device);
        if (bufw == 4) bw_rb = c.buffer(16, VK_BUFFER_USAGE_TRANSFER_DST_BIT, Mem::Readback);
        bw_pool = c.desc_pool(2, {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2}});
        bw_set = c.alloc_set(bw_pool, bw_dsl);
        const VkDescriptorBufferInfo bi{bw_state.b, 0, VK_WHOLE_SIZE};
        auto w = sinit<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
        w.dstSet = bw_set;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        w.pBufferInfo = &bi;
        vk.UpdateDescriptorSets(c.dev, 1, &w, 0, nullptr);
        if (o.gl_bufw_split) {
            bw2_state = c.buffer(16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, Mem::Device);
            bw2_rb = c.buffer(16, VK_BUFFER_USAGE_TRANSFER_DST_BIT, Mem::Readback);
            bw2_set = c.alloc_set(bw_pool, bw_dsl);
            const VkDescriptorBufferInfo bi2{bw2_state.b, 0, VK_WHOLE_SIZE};
            auto w2 = w;
            w2.dstSet = bw2_set;
            w2.pBufferInfo = &bi2;
            vk.UpdateDescriptorSets(c.dev, 1, &w2, 0, nullptr);
        }
        if (bufw == 2) {
            if (c.Q().ts_bits == 0) throw Skip("--gl-bufw ts: the queue has no timestamps");
            bw_ts = c.query_pool(VK_QUERY_TYPE_TIMESTAMP, 2 * depth);
        }
        Reporter::get().line("%s: bufw=%s state memory type=%u flags=0x%x dispatches=%u pipes=%u", name,
                             bufw == 1 ? "own" : bufw == 2 ? "ts" : bufw == 3 ? "conflict" : bufw == 4 ? "readback" : "hvstore", bw_state.type,
                             static_cast<unsigned>(bw_state.flags), o.gl_bufw_n, o.gl_bufw_pipes);
        if (o.gl_bufw_variants) Reporter::get().line("%s: bufw_variants=on (pipeline i specialised with constantID 4000 = i)", name);
        if (o.gl_bufw_split == 1) Reporter::get().line("%s: bufw_split=on (a second list: one dispatch + its readback, first in the frame's batch)", name);
        if (o.gl_bufw_split == 2) Reporter::get().line("%s: bufw_split=dispatch (a second list: one dispatch, no readback, first in the frame's batch)", name);
    }
    // --gl-events on: one event (set, waited and reset inside each frame's command buffer; frames in flight are on one queue, in order)
    VkEvent gl_event = VK_NULL_HANDLE;
    Res<VkEvent> gl_event_res;
    if (o.gl_events) {
        auto ei = sinit<VkEventCreateInfo>(VK_STRUCTURE_TYPE_EVENT_CREATE_INFO);
        VKCHK(vk.CreateEvent(c.dev, &ei, nullptr, &gl_event));
        Ctx* cp = &c;
        gl_event_res = c.own(gl_event, [cp](VkEvent h) { vk.DestroyEvent(cp->dev, h, nullptr); });
    }
    // the dispatch (and its barrier) into `cb`
    // (--gl-bufw-n / --gl-bufw-pipes, round 18c: n dispatches cycling through the pipelines, a barrier after each; defaults 1 / 1)
    auto rec_bufw = [&](VkCommandBuffer cb) {
        for (uint32_t i = 0; i < o.gl_bufw_n; ++i) {
            if (i < bw_pipes.size()) {
                vk.CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, bw_pipes[i]);
                if (i == 0) vk.CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, bw_pl, 0, 1, &bw_set, 0, nullptr);
            } else if (bw_pipes.size() > 1) {
                vk.CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, bw_pipes[i % bw_pipes.size()]);
            }
            vk.CmdDispatch(cb, 1, 1, 1);
            c.mem_barrier(cb);
        }
    };

    // --gl-upload-queue second: a second queue of the main queue's family (no ownership transfer needed).
    const bool up_second = o.gl_upload_second && up_bytes && c.queues.size() > 1 && c.second_queue_same_family;
    if (o.gl_upload_second && !up_second) Reporter::get().line("%s: --gl-upload-queue second: no second queue of the graphics family (or no upload): uploads stay on the main queue", name);
    std::vector<GlSlot> slots(depth);
    for (GlSlot& s : slots) {
        if (up_second) s.up_sem = c.semaphore(false);
        s.acquire = c.semaphore(false);
        s.fence = c.fence(false);
        s.ring = c.buffer(static_cast<VkDeviceSize>(ndraw) * 32, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, Mem::Upload);
        s.draws = c.buffer(static_cast<VkDeviceSize>(ndraw) * 32, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, Mem::Device);
        if (up_bytes) s.staging = c.buffer(up_bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, Mem::Upload);
        if (readback) s.rb = c.buffer(16, VK_BUFFER_USAGE_TRANSFER_DST_BIT, Mem::Readback);
        s.draw_set = c.alloc_set(dpool, dsl_draw);
        VkDescriptorBufferInfo bi{s.draws.b, 0, VK_WHOLE_SIZE};
        auto w = sinit<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
        w.dstSet = s.draw_set;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        w.pBufferInfo = &bi;
        vk.UpdateDescriptorSets(c.dev, 1, &w, 0, nullptr);
        if (nthreads > 1) {
            for (uint32_t t = 0; t < nthreads; ++t) {
                s.pools.push_back(c.cmd_pool(c.Q().family, 0));
                s.sec.push_back(c.alloc_cb(s.pools.back(), VK_COMMAND_BUFFER_LEVEL_SECONDARY));
            }
        }
    }

    // Every offscreen target starts in SHADER_READ_ONLY (the layout each frame leaves it in), the depth target in ATTACHMENT.
    {
        VkCommandBuffer cb = c.alloc_cb(c.Q());
        c.begin(cb);
        for (VkImage i : {hist[0].i, hist[1].i}) c.transition(cb, i, VK_IMAGE_LAYOUT_UNDEFINED, hist_rest);
        if (stat) c.transition(cb, simg.i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        if (mipson) {  // every level (1, 1, 1): what frame 0 reads
            c.transition(cb, mixi.i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            for (const MipImg& m : mips) {
                mip_barrier(cb, m.i, kGlMips, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                VkClearColorValue cv{};
                cv.float32[0] = cv.float32[1] = cv.float32[2] = 1.0f / 255.0f;
                cv.float32[3] = 1.0f;
                const VkImageSubresourceRange rg{VK_IMAGE_ASPECT_COLOR_BIT, 0, kGlMips, 0, 1};
                vk.CmdClearColorImage(cb, m.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cv, 1, &rg);
                mip_barrier(cb, m.i, kGlMips, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            }
        }
        for (VkImage i : {gbuf.i, lit.i}) c.transition(cb, i, VK_IMAGE_LAYOUT_UNDEFINED, rt_rest);
        if (up_bytes) c.transition(cb, tex.i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        depth_barrier(cb, dimg.i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
        if (nextra >= 1) depth_barrier(cb, xdepth.i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
        for (uint32_t e = 1; e < nextra; ++e) c.transition(cb, xcol[e - 1].i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        c.end(cb);
        c.submit_wait(cb, "afr_gamelike setup");
        vk.FreeCommandBuffers(c.dev, c.Q().pool, 1, &cb);
    }

    // ---- Measurements --------------------------------------------------------------------------------------------------
    std::vector<uint64_t> ft, gpu;
    ft.reserve(nframes);
    gpu.reserve(nframes);
    uint64_t prev_present = 0, first_present = 0, last_present = 0, rec_sum = 0, busy_sum = 0;
    uint32_t iters = o.gl_iters ? o.gl_iters : (o.gl_gpu_ms > 0 ? 64u : 0u);
    // --gl-iters-b: B's frames under the layer's frame pattern (WDB_AFR_PATTERN, as afr_gpuload) get their own fixed cost, so a
    // mismatched pair can run balanced; mirror mode records the same command buffer for both devices (A's frames' value).
    const char* gl_pat_env = std::getenv("WDB_AFR_PATTERN");
    const std::string gl_pattern = gl_pat_env ? gl_pat_env : "ab";
    auto frame_iters = [&](uint64_t k) { return (o.gl_iters_b && afr_owner_is_b(gl_pattern, k)) ? o.gl_iters_b : iters; };
    uint32_t occl_bad = 0;
    const uint64_t quad_samples = afr_dep_occlusion_samples(W, H);
    FrameTally tally;
    GlOwnJudge ojudge;  // --gl-expect own (ruling 68.10)
    std::string first_bad_detail;

    auto retire = [&](GlSlot& s, uint32_t slot) {
        if (!s.pending) return;
        c.wait_fence(s.fence, "afr_gamelike frame");
        VKCHK(vk.ResetFences(c.dev, 1, s.fence.ptr()));
        vk.FreeCommandBuffers(c.dev, c.Q().pool, 1, &s.cb);
        s.cb = VK_NULL_HANDLE;
        for (VkCommandBuffer e : s.early) vk.FreeCommandBuffers(c.dev, c.Q().pool, 1, &e);  // --gl-split: covered by the frame's fence
        s.early.clear();
        if (s.bw_cb) {  // --gl-bufw own|ts: in the frame's batch, covered by its fence
            vk.FreeCommandBuffers(c.dev, c.Q().pool, 1, &s.bw_cb);
            s.bw_cb = VK_NULL_HANDLE;
        }
        if (s.bw2_cb) {  // --gl-bufw-split on: the same
            vk.FreeCommandBuffers(c.dev, c.Q().pool, 1, &s.bw2_cb);
            s.bw2_cb = VK_NULL_HANDLE;
        }
        if (s.up_cb) {  // the frame waited for the upload's semaphore, so its fence covers the upload too
            vk.FreeCommandBuffers(c.dev, c.queues[1].pool, 1, &s.up_cb);
            s.up_cb = VK_NULL_HANDLE;
        }
        s.pending = false;
        if (have_ts) {
            uint64_t t[2] = {0, 0};
            if (vk.GetQueryPoolResults(c.dev, qts, 2 * slot, 2, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS && t[1] >= t[0]) {
                const uint64_t ns = static_cast<uint64_t>(static_cast<double>(t[1] - t[0]) * ts_ns);
                gpu.push_back(ns);
                if (o.gl_gpu_ms > 0) iters = gl_next_iters(iters, ns / 1e6, o.gl_gpu_ms);
            }
        }
        uint64_t samples = 0;
        if (queries && vk.GetQueryPoolResults(c.dev, qoc, slot, 1, sizeof samples, &samples, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS &&
            !afr_dep_occlusion_ok(samples, quad_samples, c.caps.occl_precise))
            ++occl_bad;
        if (readback) {
            s.rb.invalidate();
            const bool ok = o.gl_expect_own ? ojudge.judge(s.frame, s.rb.u32()[0], s.rb.u32()[1], s.exp0, s.expc, s.own0, s.ownc)
                                            : s.rb.u32()[0] == s.exp0 && s.rb.u32()[1] == s.expc;
            if (!ok && tally.bad() == 0) {
                char buf[160];
                std::snprintf(buf, sizeof buf, "frame %u: px0 %08x (expected %08x) pxc %08x (expected %08x), little-endian words", s.frame, s.rb.u32()[0],
                              s.exp0, s.rb.u32()[1], s.expc);
                first_bad_detail = buf;
            }
            tally.record(s.frame, ok);
        }
    };

    // Records draws [first, last) of the depth pre-pass or the G-buffer pass (draw 0 is the centred quad).
    auto rec_draws = [&](VkCommandBuffer cb, VkPipeline p, const GlSlot& s, uint32_t first, uint32_t last) {
        if (!ring) {  // smoke_rect.vert at z = 0: the depth tests (LESS against 1.0, then LESS_OR_EQUAL) pass as before
            vk.CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p == p_pre.get() ? p_pre_pc.get() : p_gbuf_pc.get());
            viewport(cb, W, H);
            const float* d = static_cast<const float*>(s.ring.p);
            for (uint32_t i = first; i < last; ++i) {
                vk.CmdPushConstants(cb, pl_rect, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32, d + 8 * i);
                vk.CmdDraw(cb, 6, 1, 0, 0);
            }
            return;
        }
        vk.CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
        viewport(cb, W, H);
        vk.CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pl_draw, 0, 1, &s.draw_set, 0, nullptr);
        for (uint32_t i = first; i < last; ++i) vk.CmdDraw(cb, 6, 1, 0, i);
    };
    auto rec_pass = [&](VkCommandBuffer cb, VkPipeline p, VkDescriptorSet set, const float add[4], float w0, float w1, uint32_t it) {
        vk.CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
        viewport(cb, W, H);
        vk.CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pl_pass, 0, 1, &set, 0, nullptr);
        const float pc[12] = {-1, -1, 1, 1, add[0], add[1], add[2], add[3], w0, w1, static_cast<float>(it), 0};
        vk.CmdPushConstants(cb, pl_pass, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof pc, pc);
        vk.CmdDraw(cb, 6, 1, 0, 0);
    };

    const Rect quad = afr_centre_quad(W, H);
    const VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    for (uint32_t k = 0; k < nframes; ++k) {
        c.pair_frame = k;  // WDB_SMOKE_PAIR_FRAMES
        if ((k & 15) == 0) set_stage("%s: frame %u / %u", name, k, nframes);
        const uint32_t si = k % depth;
        GlSlot& s = slots[si];
        retire(s, si);
        // --gl-drop-extra (ruling 67 review R1): every frame in flight waited for by its fence, then the depth history's memory freed
        // and the image destroyed (no idle call: the layer must resolve a held copy-in that names it before the driver's calls).
        if (o.gl_drop_extra && k == o.gl_drop_extra && nextra >= 1 && xdepth.i) {
            for (uint32_t j = 0; j < depth; ++j) retire(slots[j], j);
            vk.DestroyImageView(c.dev, xdepth.v, nullptr);
            xdepth.v = VK_NULL_HANDLE;
            vk.FreeMemory(c.dev, xdepth.m, nullptr);
            xdepth.m = VK_NULL_HANDLE;
            vk.DestroyImage(c.dev, xdepth.i, nullptr);
            xdepth.i = VK_NULL_HANDLE;
            Reporter::get().line("AFR_GAMELIKE_DROP frame=%u image=depth_history", k);
        }

        // The game's CPU side: simulation (--gl-cpu-ms spin), then this frame's draw data into the ring.
        const uint64_t t_busy = gl_now_ns();
        if (o.gl_cpu_ms > 0) {
            volatile uint64_t x = k;
            const uint64_t until = t_busy + static_cast<uint64_t>(o.gl_cpu_ms * 1e6);
            while (gl_now_ns() < until) x = x * 6364136223846793005ull + 1442695040888963407ull;
        }
        const uint64_t t_rec = gl_now_ns();
        busy_sum += t_rec - t_busy;
        const AfrRgb l0 = gl_lit_px0(k), lc = gl_lit_pxc(k);
        float* d = static_cast<float*>(s.ring.p);
        rect_to_ndc(quad, static_cast<int>(W), static_cast<int>(H), d);
        d[4] = lc.r / 255.0f;
        d[5] = lc.g / 255.0f;
        d[6] = lc.b / 255.0f;
        d[7] = 1.0f;
        for (uint32_t i = 0; i < grid.draws; ++i) {
            float* e = d + 8 * (i + 1);
            rect_to_ndc(gl_tile(grid, i, W, H), static_cast<int>(W), static_cast<int>(H), e);
            const uint32_t h = gl_tile_seed(k, i);
            e[4] = (h & 255) / 255.0f;
            e[5] = ((h >> 8) & 255) / 255.0f;
            e[6] = ((h >> 16) & 255) / 255.0f;
            e[7] = 1.0f;
        }
        s.ring.flush();
        const bool upload = up_bytes && o.gl_upload_every && k % o.gl_upload_every == 0;
        if (upload) {
            std::memset(s.staging.p, texon ? gl_tex_value(k, o.gl_upload_every) : static_cast<int>(k & 255), up_bytes);
            s.staging.flush();
        }

        const uint32_t tex_every = texon ? o.gl_upload_every : 0;
        const AfrRgb e0 = gl_expect(k, false, hmode, stat, false, mipson, tex_every), ec = gl_expect(k, true, hmode, stat, false, mipson, tex_every);
        s.frame = k;
        s.exp0 = afr_texel_word(e0, sw.bgra);
        s.expc = afr_texel_word(ec, sw.bgra);
        Reporter::get().line("AFR_EXPECT scenario=%s frame=%u px0=%s pxc=%s", name, k, afr_texel_hex(e0, sw.bgra).c_str(), afr_texel_hex(ec, sw.bgra).c_str());
        if (single || pairs) {  // ruling 66 / 68.10: the pixels when each of two alternating devices reads the history it wrote itself
            const AfrRgb o0 = gl_expect(k, false, hmode, stat, true, mipson, tex_every), oc = gl_expect(k, true, hmode, stat, true, mipson, tex_every);
            s.own0 = afr_texel_word(o0, sw.bgra);
            s.ownc = afr_texel_word(oc, sw.bgra);
            Reporter::get().line("AFR_EXPECT_OWN scenario=%s frame=%u px0=%s pxc=%s", name, k, afr_texel_hex(o0, sw.bgra).c_str(), afr_texel_hex(oc, sw.bgra).c_str());
        }

        uint32_t idx = 0;
        const VkResult ar = vk.AcquireNextImageKHR(c.dev, sw.sc, c.op_timeout_ns, s.acquire, VK_NULL_HANDLE, &idx);
        if (ar == VK_TIMEOUT || ar == VK_NOT_READY) {
            c.poisoned = true;
            throw TimeoutError("vkAcquireNextImageKHR timed out");
        }
        if (ar != VK_SUCCESS && ar != VK_SUBOPTIMAL_KHR) throw VkError(ar, "vkAcquireNextImageKHR");

        // G-buffer secondaries first (on --gl-threads threads), so the primary can execute them.
        if (nthreads > 1) {
            auto inh_r = sinit<VkCommandBufferInheritanceRenderingInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_RENDERING_INFO);
            const VkFormat cf = kOff;
            inh_r.colorAttachmentCount = 1;
            inh_r.pColorAttachmentFormats = &cf;
            inh_r.depthAttachmentFormat = kDepth;
            inh_r.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
            auto inh = sinit<VkCommandBufferInheritanceInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO);
            inh.pNext = &inh_r;
            std::vector<std::thread> th;
            std::atomic<bool> failed{false};
            auto work = [&](uint32_t t) {
                try {
                    VKCHK(vk.ResetCommandPool(c.dev, s.pools[t], 0));
                    c.begin(s.sec[t], VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT | VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT, &inh);
                    const uint32_t a = ndraw * t / nthreads, b = ndraw * (t + 1) / nthreads;
                    rec_draws(s.sec[t], p_gbuf, s, a, b);
                    c.end(s.sec[t]);
                } catch (...) {
                    failed = true;
                }
            };
            for (uint32_t t = 1; t < nthreads; ++t) th.emplace_back(work, t);
            work(0);
            for (auto& x : th) x.join();
            if (failed) throw Fail("afr_gamelike: recording a secondary command buffer failed");
        }

        if (bufw == 1 || bufw == 2 || bufw == 4 || bufw == 5) {  // --gl-bufw own|ts|readback|hvstore: its own cb, first in the frame's batch
            s.bw_cb = c.alloc_cb(c.Q());
            c.begin(s.bw_cb);
            if (bufw == 2) {
                vk.CmdResetQueryPool(s.bw_cb, bw_ts, 2 * si, 2);
                vk.CmdWriteTimestamp(s.bw_cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, bw_ts, 2 * si);
            }
            rec_bufw(s.bw_cb);
            if (bufw == 2) vk.CmdWriteTimestamp(s.bw_cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, bw_ts, 2 * si + 1);
            if (bufw == 4) {  // the readback (ruling 81c): the dispatch's result copied into host-visible memory
                const VkBufferCopy r{0, 0, 16};
                vk.CmdCopyBuffer(s.bw_cb, bw_state.b, bw_rb.b, 1, &r);
            }
            c.end(s.bw_cb);
        }
        if (bufw == 3 && o.gl_bufw_split) {  // --gl-bufw-split on (round 18d): the second list, one dispatch and its readback
            s.bw2_cb = c.alloc_cb(c.Q());
            c.begin(s.bw2_cb);
            vk.CmdBindPipeline(s.bw2_cb, VK_PIPELINE_BIND_POINT_COMPUTE, bw_pipes[0]);
            vk.CmdBindDescriptorSets(s.bw2_cb, VK_PIPELINE_BIND_POINT_COMPUTE, bw_pl, 0, 1, &bw2_set, 0, nullptr);
            vk.CmdDispatch(s.bw2_cb, 1, 1, 1);
            c.mem_barrier(s.bw2_cb);
            if (o.gl_bufw_split == 1) {  // (dispatch, round 19b: no copy)
                const VkBufferCopy r{0, 0, 16};
                vk.CmdCopyBuffer(s.bw2_cb, bw2_state.b, bw2_rb.b, 1, &r);
            }
            c.end(s.bw2_cb);
        }
        VkCommandBuffer cb = c.alloc_cb(c.Q());
        c.begin(cb);
        if (bufw == 3) rec_bufw(cb);  // --gl-bufw conflict: inside the frame's own command buffer
        // --gl-split: ends the command buffer so far, submits it (the first one waits for the second queue's upload), starts the next.
        bool first_sub = true;
        auto cut = [&]() {
            c.end(cb);
            if (o.gl_batch_one) {  // --gl-batch one: the part waits in s.early and goes into the frame's one batch below
                s.early.push_back(cb);
                cb = c.alloc_cb(c.Q());
                c.begin(cb);
                return;
            }
            VkSemaphore us = s.up_sem;
            auto es = sinit<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
            if (first_sub && upload && up_second) {
                es.waitSemaphoreCount = 1;
                es.pWaitSemaphores = &us;
                es.pWaitDstStageMask = &wait_stage;
            }
            es.commandBufferCount = 1;
            es.pCommandBuffers = &cb;
            c.submit(c.Q(), es);
            first_sub = false;
            s.early.push_back(cb);
            cb = c.alloc_cb(c.Q());
            c.begin(cb);
        };
        if (have_ts) {
            vk.CmdResetQueryPool(cb, qts, 2 * si, 2);
            vk.CmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, qts, 2 * si);
        }
        if (queries) vk.CmdResetQueryPool(cb, qoc, si, 1);
        if (ring) {
            // The frame's draw data: mapped ring -> device-local storage buffer (a storage buffer in host-visible memory could be
            // written by the GPU, which the layer must then run on both devices).
            const VkBufferCopy bc{0, 0, static_cast<VkDeviceSize>(ndraw) * 32};
            vk.CmdCopyBuffer(cb, s.ring.b, s.draws.b, 1, &bc);
            auto mb = sinit<VkMemoryBarrier>(VK_STRUCTURE_TYPE_MEMORY_BARRIER);
            mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            vk.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_VERTEX_SHADER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
        }
        if (upload && up_second) {
            const QueueRef& uq = c.queues[1];
            s.up_cb = c.alloc_cb(uq);
            c.begin(s.up_cb);
            c.transition(s.up_cb, tex.i, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkBufferImageCopy r{};
            r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            r.imageExtent = {tex.w, tex.h, 1};
            vk.CmdCopyBufferToImage(s.up_cb, s.staging.b, tex.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
            c.transition(s.up_cb, tex.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            c.end(s.up_cb);
            VkSemaphore us = s.up_sem;
            auto usub = sinit<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
            usub.commandBufferCount = 1;
            usub.pCommandBuffers = &s.up_cb;
            usub.signalSemaphoreCount = 1;
            usub.pSignalSemaphores = &us;
            c.submit(uq, usub);
        } else if (upload) {
            c.transition(cb, tex.i, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkBufferImageCopy r{};
            r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            r.imageExtent = {tex.w, tex.h, 1};
            vk.CmdCopyBufferToImage(cb, s.staging.b, tex.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
            c.transition(cb, tex.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        }
        // 0b. --gl-hist-extra: read one texel of last frame's contents, then clear the whole image by a render pass
        for (uint32_t e = xdepth.i ? 0u : 1u; e < nextra; ++e) {  // --gl-drop-extra: the depth history is gone
            const bool dep = e == 0;
            const VkImage xi = dep ? xdepth.i : xcol[e - 1].i;
            const VkImageLayout att = dep ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            if (dep) depth_barrier(cb, xi, att, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            else c.transition(cb, xi, att, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            VkBufferImageCopy r{};
            r.bufferOffset = 16u * e;
            r.imageSubresource = {static_cast<VkImageAspectFlags>(dep ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT), 0, 0, 1};
            r.imageExtent = {1, 1, 1};
            vk.CmdCopyImageToBuffer(cb, xi, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, xbuf.b, 1, &r);
            if (dep) depth_barrier(cb, xi, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, att);
            else c.transition(cb, xi, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, att);
            if (dep) {
                auto da = sinit<VkRenderingAttachmentInfo>(VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO);
                da.imageView = xdepth.v;
                da.imageLayout = att;
                da.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
                da.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
                da.clearValue.depthStencil = {static_cast<float>(k % 7) / 8.0f, 0};
                auto ri = sinit<VkRenderingInfo>(VK_STRUCTURE_TYPE_RENDERING_INFO);
                ri.renderArea = {{0, 0}, {W, H}};
                ri.layerCount = 1;
                ri.pDepthAttachment = &da;
                vk.CmdBeginRendering(cb, &ri);
                vk.CmdEndRendering(cb);
            } else {
                const float xc[4] = {static_cast<float>(k % 5), 0.5f, 0.0f, 1.0f};
                const uint32_t xw = e == 2 ? 1u : W, xh = e == 2 ? 1u : H;
                begin_color(cb, xcol[e - 1].v, xw, xh, VK_ATTACHMENT_LOAD_OP_CLEAR, xc, VK_NULL_HANDLE);
                vk.CmdEndRendering(cb);
            }
        }
        // 0c. --gl-static on: the image is rendered once, in frame 0's command buffer (the layer sees one write by that frame's owner)
        if (stat && k == 0) {
            c.transition(cb, simg.i, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
            const float sc[4] = {kGlStatic.r / 255.0f, kGlStatic.g / 255.0f, kGlStatic.b / 255.0f, 0.0f};
            begin_color(cb, simg.v, W, H, VK_ATTACHMENT_LOAD_OP_CLEAR, sc, VK_NULL_HANDLE);
            vk.CmdEndRendering(cb);
            c.transition(cb, simg.i, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        }
        // 0d. --gl-mips: last frame's base level of mips[0] (whole target) and last level of mips[1] (right half) into mixi, then
        // every level of both written anew
        if (mipson) {
            for (const MipImg& m : mips) mip_barrier(cb, m.i, kGlMips, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            c.transition(cb, mixi.i, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            const uint32_t L = kGlMips - 1;
            VkImageBlit b0{};
            b0.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            b0.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            b0.srcOffsets[1] = {static_cast<int32_t>(W), static_cast<int32_t>(H), 1};
            b0.dstOffsets[1] = b0.srcOffsets[1];
            vk.CmdBlitImage(cb, mips[0].i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, mixi.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b0, VK_FILTER_NEAREST);
            c.mem_barrier(cb);
            VkImageBlit b1{};
            b1.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, L, 0, 1};
            b1.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            b1.srcOffsets[1] = {static_cast<int32_t>(W >> L), static_cast<int32_t>(H >> L), 1};
            b1.dstOffsets[0] = {static_cast<int32_t>(W / 2), 0, 0};
            b1.dstOffsets[1] = {static_cast<int32_t>(W), static_cast<int32_t>(H), 1};
            vk.CmdBlitImage(cb, mips[1].i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, mixi.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b1, VK_FILTER_NEAREST);
            c.transition(cb, mixi.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            for (uint32_t x = 0; x < 2; ++x) {  // every level by a render-pass clear: the base / last level to the value read next frame
                mip_barrier(cb, mips[x].i, kGlMips, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
                for (uint32_t l = 0; l < kGlMips; ++l) {
                    const bool key = x == 1 ? l == kGlMips - 1 : l == 0;
                    const AfrRgb v = key ? (x == 1 ? gl_mip_b(k) : gl_mip_a(k)) : gl_mip_other(k, l, x == 1);
                    const float cv[4] = {v.r / 255.0f, v.g / 255.0f, v.b / 255.0f, 1.0f};
                    begin_color(cb, mips[x].v[l], std::max(1u, W >> l), std::max(1u, H >> l), VK_ATTACHMENT_LOAD_OP_CLEAR, cv, VK_NULL_HANDLE);
                    vk.CmdEndRendering(cb);
                }
                mip_barrier(cb, mips[x].i, kGlMips, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            }
        }
        // 1. depth pre-pass
        {
            auto da = sinit<VkRenderingAttachmentInfo>(VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO);
            da.imageView = dimg.v;
            da.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            da.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            da.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            da.clearValue.depthStencil = {1.0f, 0};
            auto ri = sinit<VkRenderingInfo>(VK_STRUCTURE_TYPE_RENDERING_INFO);
            ri.renderArea = {{0, 0}, {W, H}};
            ri.layerCount = 1;
            ri.pDepthAttachment = &da;
            vk.CmdBeginRendering(cb, &ri);
            if (queries) vk.CmdBeginQuery(cb, qoc, si, c.caps.occl_precise ? VK_QUERY_CONTROL_PRECISE_BIT : 0);
            rec_draws(cb, p_pre, s, 0, 1);
            if (queries) vk.CmdEndQuery(cb, qoc, si);
            rec_draws(cb, p_pre, s, 1, ndraw);
            vk.CmdEndRendering(cb);
            depth_barrier(cb, dimg.i, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
        }
        // 2. G-buffer
        {
            if (o.gl_events) {  // --gl-events on (PMR-15): the same transition, carried by an event wait
                auto ib = sinit<VkImageMemoryBarrier>(VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER);
                ib.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
                ib.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
                ib.oldLayout = rt_rest;
                ib.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
                ib.srcQueueFamilyIndex = ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                ib.image = gbuf.i;
                ib.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                VkEvent ev = gl_event;
                vk.CmdSetEvent(cb, ev, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
                vk.CmdWaitEvents(cb, 1, &ev, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, nullptr, 0, nullptr, 1, &ib);
                vk.CmdResetEvent(cb, ev, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
            } else {
                c.transition(cb, gbuf.i, rt_rest, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
            }
            const float clr[4] = {l0.r / 255.0f, l0.g / 255.0f, l0.b / 255.0f, 1.0f};
            begin_color(cb, gbuf.v, W, H, VK_ATTACHMENT_LOAD_OP_CLEAR, clr, dimg.v,
                        nthreads > 1 ? VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT : 0);
            if (nthreads > 1) vk.CmdExecuteCommands(cb, nthreads, s.sec.data());
            else rec_draws(cb, p_gbuf, s, 0, ndraw);
            vk.CmdEndRendering(cb);
            c.transition(cb, gbuf.i, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        }
        // 3. lighting (the GPU cost: iterations split over the passes)
        const float zero[4] = {0, 0, 0, 0};
        c.transition(cb, lit.i, rt_rest, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        for (uint32_t p = 0; p < passes; ++p) {
            if (p) c.mem_barrier(cb);
            begin_color(cb, lit.v, W, H, rt_load, nullptr, VK_NULL_HANDLE);
            rec_pass(cb, p_off, set_light, zero, 1.0f, stat || mipson || texon ? 1.0f : 0.0f, frame_iters(k) / passes);  // every pass draws the whole target
            vk.CmdEndRendering(cb);
        }
        c.transition(cb, lit.i, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        // --gl-rt-layout attachment: the lighting pass was the G-buffer's last read; it rests in COLOR_ATTACHMENT until next frame.
        if (rt_rest != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) c.transition(cb, gbuf.i, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, rt_rest);
        if (split == 1) cut();  // --gl-split late: the heavy work is its own submit
        // 4. temporal accumulation: hist[k%2] from hist[(k+1)%2] (last frame's)
        const uint32_t hp = single ? 1u : k % 2;  // single: the post reads hist[1], the history
        if (single) {
            // hist[0] = (reset ? 0 : hist[1]) + step (set_taa[0] reads hist[1]), then hist[0] -> hist[1] by a copy
            c.transition(cb, hist[0].i, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
            begin_color(cb, hist[0].v, W, H, rt_load, nullptr, VK_NULL_HANDLE);
            const float step[4] = {kGlStep.r / 255.0f, kGlStep.g / 255.0f, kGlStep.b / 255.0f, 0.0f};
            rec_pass(cb, p_off, set_taa[0], step, gl_hist_reset_single(k) ? 0.0f : 1.0f, 0.0f, 0);
            vk.CmdEndRendering(cb);
            c.transition(cb, hist[0].i, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            c.transition(cb, hist[1].i, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkImageBlit ib{};  // same size, so a copy (wdb_smoke's dispatch has the blit)
            ib.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            ib.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            ib.srcOffsets[1] = {static_cast<int32_t>(W), static_cast<int32_t>(H), 1};
            ib.dstOffsets[1] = ib.srcOffsets[1];
            vk.CmdBlitImage(cb, hist[0].i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, hist[1].i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ib, VK_FILTER_NEAREST);
            c.transition(cb, hist[1].i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            c.transition(cb, hist[0].i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        } else if (history) {
            if (o.gl_hist_attachment) {  // last frame's history: from its resting attachment layout to be sampled; this frame's stays
                c.transition(cb, hist[hp ^ 1].i, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            } else {
                c.transition(cb, hist[hp].i, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
            }
            begin_color(cb, hist[hp].v, W, H, rt_load, nullptr, VK_NULL_HANDLE);
            const float step[4] = {kGlStep.r / 255.0f, kGlStep.g / 255.0f, kGlStep.b / 255.0f, 0.0f};
            rec_pass(cb, p_off, set_taa[hp], step, gl_hist_reset_mode(hmode, k) ? 0.0f : 1.0f, 0.0f, 0);
            vk.CmdEndRendering(cb);
            c.transition(cb, hist[hp].i, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        }
        if (split) cut();  // --gl-split: the temporal pass ends a submit (late: its own; early: the first)
        // 5. post to the swapchain image
        const VkImage img = sw.images[idx];
        c.transition(cb, img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        begin_color(cb, sw.views[idx], W, H, VK_ATTACHMENT_LOAD_OP_DONT_CARE, nullptr, VK_NULL_HANDLE);
        rec_pass(cb, p_swap, set_post[hp], zero, 1.0f, history ? 1.0f : 0.0f, 0);
        vk.CmdEndRendering(cb);
        if (rt_rest != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) c.transition(cb, lit.i, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, rt_rest);  // post read it last
        if (o.gl_hist_attachment)  // both history targets back to their resting layout
            for (VkImage hi : {hist[0].i, hist[1].i}) c.transition(cb, hi, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        VkImageLayout last = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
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
            auto mb = sinit<VkMemoryBarrier>(VK_STRUCTURE_TYPE_MEMORY_BARRIER);
            mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
            vk.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
            last = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        }
        c.transition(cb, img, last, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
        // WDB_SMOKE_GL_TS_EXTRA=n (P4-DIAG G, bench 40.23): n more writes of the closing timestamp's slot, so a list holds more timestamps than the
        // layer's ghost-mode replay note takes (64): the overflow path
        for (uint32_t e = 0; have_ts && e < ts_extra; ++e) vk.CmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qts, 2 * si + 1);
        if (have_ts) vk.CmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qts, 2 * si + 1);
        c.end(cb);
        rec_sum += gl_now_ns() - t_rec;

        VkSemaphore ds = sw.done[idx];
        const VkSemaphore waits[2] = {s.acquire, s.up_sem};
        const VkPipelineStageFlags wstages[2] = {wait_stage, wait_stage};
        auto sub = sinit<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
        sub.waitSemaphoreCount = (upload && up_second && first_sub) ? 2 : 1;  // --gl-split: the first submit waited for the upload
        sub.pWaitSemaphores = waits;
        sub.pWaitDstStageMask = wstages;
        std::vector<VkCommandBuffer> batch;  // --gl-bufw own|ts: its command buffer; --gl-batch one: the earlier parts; then this one
        if (s.bw_cb) batch.push_back(s.bw_cb);
        if (s.bw2_cb) batch.push_back(s.bw2_cb);
        if (o.gl_batch_one) batch.insert(batch.end(), s.early.begin(), s.early.end());
        batch.push_back(cb);
        sub.commandBufferCount = static_cast<uint32_t>(batch.size());
        sub.pCommandBuffers = batch.data();
        sub.signalSemaphoreCount = 1;
        sub.pSignalSemaphores = &ds;
        c.submit(c.Q(), sub, s.fence);
        s.cb = cb;
        s.pending = true;
        VkSwapchainKHR scs = sw.sc;
        VkSemaphore pw = ds;  // round 18: WDB_SMOKE_PSEM_RELAY
        if (relay_from && k >= relay_from) {
            auto rs = sinit<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
            rs.waitSemaphoreCount = 1;
            rs.pWaitSemaphores = &ds;
            rs.pWaitDstStageMask = &wait_stage;
            rs.signalSemaphoreCount = 1;
            const VkSemaphore rsem = relay[idx];
            rs.pSignalSemaphores = &rsem;
            c.submit(relay_second ? c.queues[1] : c.Q(), rs);
            pw = rsem;
        }
        auto pi = sinit<VkPresentInfoKHR>(VK_STRUCTURE_TYPE_PRESENT_INFO_KHR);
        pi.waitSemaphoreCount = 1;
        pi.pWaitSemaphores = &pw;
        pi.swapchainCount = 1;
        pi.pSwapchains = &scs;
        pi.pImageIndices = &idx;
        VkPairTestFrameWDB fr{};
        pi.pNext = c.pair_chain(pi.pNext, &fr);
        const VkResult pr = vk.QueuePresentKHR(c.Q().q, &pi);
        if (pr != VK_SUCCESS && pr != VK_SUBOPTIMAL_KHR) throw VkError(pr, "vkQueuePresentKHR");
        const uint64_t t = gl_now_ns();
        if (prev_present) ft.push_back(t - prev_present);
        else first_present = t;
        prev_present = last_present = t;
    }
    c.pair_frame = nframes;
    for (uint32_t i = 0; i < depth; ++i) retire(slots[(nframes + i) % depth], (nframes + i) % depth);
    if (!c.poisoned) vk.QueueWaitIdle(c.Q().q);
    for (GlSlot& s : slots) s.sec.clear();

    uint64_t ft_sum = 0, gpu_sum = 0;
    for (uint64_t v : ft) ft_sum += v;
    for (uint64_t v : gpu) gpu_sum += v;
    const double span_s = (last_present - first_present) / 1e9;
    const double fps = span_s > 0 && nframes > 1 ? (nframes - 1) / span_s : 0.0;
    auto us = [](uint64_t ns) { return static_cast<unsigned long long>(ns / 1000); };
    Reporter::get().line(
        "AFR_GAMELIKE frames=%u extent=%ux%u present_mode=%s draws=%u passes=%u threads=%u history=%d upload_mb=%u upload_every=%u cpu_ms=%.2f "
        "gpu_ms_target=%.2f queries=%d iters=%u fps=%.1f ft_us_avg=%llu ft_us_p50=%llu ft_us_p90=%llu ft_us_p99=%llu ft_us_max=%llu rec_us_avg=%llu "
        "busy_us_avg=%llu gpu_us_avg=%llu gpu_us_p50=%llu occl_bad=%u hist_extra=%u rt_layout=%s load=%s history_mode=%s static=%d mips=%d split=%s hist_rest=%s tex=%d bufw=%s events=%d",
        nframes, W, H, sw.pm == VK_PRESENT_MODE_IMMEDIATE_KHR ? "immediate" : sw.pm == VK_PRESENT_MODE_MAILBOX_KHR ? "mailbox" : "fifo", grid.draws, passes,
        nthreads, history ? 1 : 0, o.gl_upload_mb, o.gl_upload_every, o.gl_cpu_ms, o.gl_gpu_ms, queries ? 1 : 0, iters, fps, us(ft.empty() ? 0 : ft_sum / ft.size()),
        us(gl_pct(ft, 50)), us(gl_pct(ft, 90)), us(gl_pct(ft, 99)), us(gl_pct(ft, 100)), us(rec_sum / nframes), us(busy_sum / nframes),
        us(gpu.empty() ? 0 : gpu_sum / gpu.size()), us(gl_pct(gpu, 50)), occl_bad, nextra,
        o.gl_rt_attachment ? "attachment" : "sampled", o.gl_load ? "load" : "dontcare", !history ? "off" : single ? "single" : pairs ? "pairs" : "pingpong", stat ? 1 : 0, mipson ? 1 : 0,
        split == 1 ? "late" : split == 2 ? "early" : "off", o.gl_hist_attachment ? "attachment" : "sampled", texon ? 1 : 0,
        bufw == 1 ? "own" : bufw == 2 ? "ts" : bufw == 3 ? "conflict" : bufw == 4 ? "readback" : bufw == 5 ? "hvstore" : "off", o.gl_events ? 1 : 0);
    if (readback) Reporter::get().line("%s", tally.line(name).c_str());
    if (readback && o.gl_expect_own) {
        std::string bl;
        for (uint32_t i = 0; i < std::min<uint32_t>(ojudge.bad, 8); ++i) bl += (i ? "," : "") + std::to_string(ojudge.bad_list[i]);
        Reporter::get().line("AFR_SELFCHECK_OWN scenario=%s frames=%u sync_frames=%u between_frames=%u own_frames=%u first_own_frame=%lld own_from=%lld bad=%u first_bad=%lld bad_frames=%s",
                             name, tally.frames(), ojudge.sync_n, ojudge.between_n, ojudge.own_n, static_cast<long long>(ojudge.first_dev),
                             static_cast<long long>(ojudge.own_from), ojudge.bad, static_cast<long long>(ojudge.first_bad), bl.empty() ? "-" : bl.c_str());
    }
    vk.DestroySwapchainKHR(c.dev, sw.sc, nullptr);
    if (readback && tally.bad()) {
        Fail f("afr_gamelike: " + std::to_string(tally.bad()) + " of " + std::to_string(tally.frames()) + " frames read back wrong pixels");
        f.detail.push_back(first_bad_detail);
        throw f;
    }
    if (occl_bad) throw Fail("afr_gamelike: " + std::to_string(occl_bad) + " occlusion query results disagree with the quad's pixel count");
}


// ---- afr_xqread (pair mode round 1c, G3 of M1B-REVIEW; G1 and G2 on the cards) ------------------------------------------------------
// Each frame k draws two full-height halves with vkCmdDrawIndirect; the indirect argument's firstInstance picks the entry (rectangle and
// colour) of a static device-local table, so the checked texels name the argument the card READ:
//   left half  (texel (0,0)):   the arguments uploaded on the COPY queue (queues[1]) in the newest upload frame before k (even frames;
//              odd with --xq-parity odd, so that under ab card B uploads and card A reads: the direction no implicit wait covers): an
//              upload in frame e copies (after --xq-big-mb MiB of device-local to device-local copy, which delays the other card's twin) 16
//              bytes from a host-visible staging buffer into a device-local buffer and signals the timeline T = e + 1; on the graphics
//              queue a render-only command buffer of frame e waits T >= e + 1 (one card's batch with a timeline wait: G2's shape); frame
//              e + 1 (the OTHER card under ab) draws with those arguments in a batch WITHOUT a wait of its own: it is right only if the
//              upload's twin reached that card (the transfer twin) and that card's batch is ordered after T (the owed wait, G2).
//   right half (centre texel):  the arguments the frame BEFORE wrote with a compute dispatch inside a "conflict" command buffer (it also
//              stores into a host-visible storage buffer and copies the arguments into host-visible memory, as Cyberpunk's conflicts do):
//              right only if that command buffer also ran on this frame's card (WDB_PAIR_CONFLICT=all, G1).
// Every argument is a valid draw: a card that reads stale arguments (written in Loading on both cards) draws the wrong entry, never a
// bad one. Controls on the two cards: WDB_TEST_PAIR_NO_TWIN=1 (the left half wrong on card B's frames), WDB_PAIR_CONFLICT=owner or
// both (the right half wrong on every frame from 2), WDB_TEST_PAIR_NO_OWED=1 (the left half may be wrong on card B's frames: a race
// with the delayed twin; on the mock it is lost_inherited every time). Lines: AFR_EXPECT / AFR_SELFCHECK as afr_gamelike, plus
//   AFR_XQREAD frames= extent= big_mb= fps= bad_up= bad_cf= first_bad_up= first_bad_cf= queue1_family= same_family=
namespace {
constexpr uint32_t kXqN = 64;  // entries per half
AfrRgb xq_colour(uint32_t e) {  // unique red byte for e < 128
    return AfrRgb{static_cast<uint8_t>(2 * e), static_cast<uint8_t>((e * 37 + 11) & 255), static_cast<uint8_t>((e * 101 + 7) & 255)};
}
uint32_t xq_sel_up(uint32_t e) { return 1 + (e / 2) % (kXqN - 1); }   // the upload of frame e
// the newest upload frame before frame k (uploads in frames of parity `par`); -1: none yet (Loading's initial arguments)
int64_t xq_up_frame(uint32_t k, uint32_t par) {
    if (k == 0) return -1;
    const uint32_t e = ((k - 1) % 2 == par) ? k - 1 : (k >= 2 ? k - 2 : UINT32_MAX);
    return e == UINT32_MAX ? -1 : static_cast<int64_t>(e);
}
uint32_t xq_sel_cf(uint32_t k) { return kXqN + 1 + (k * 7) % (kXqN - 1); }  // the conflict dispatch of frame k
}  // namespace

void sc_afr_xqread(Ctx& c) {
    const char* name = "afr_xqread";
    if (!c.opt.windowed) throw Skip("windowed only (run with --windowed)");
    if (!c.caps.dynrender) throw Skip("dynamic rendering not supported");
    if (!c.caps.timeline) throw Skip("timeline semaphores not supported");
    if (!c.caps.draw_indirect_first_instance) throw Skip("drawIndirectFirstInstance not supported");
    if (c.queues.size() < 2) throw Skip("needs a second queue (the copy queue)");
    if (c.opt.surface_format == "srgb") throw Skip("UNORM swapchains only");
    c.pair_frame = 0;
    c.pair_frames = true;
    const QueueRef& gq = c.Q(0);
    const QueueRef& uq = c.Q(1);
    if (uq.family != gq.family) c.concurrent_families = {gq.family, uq.family};  // buffers shared by the two families
    const uint32_t nframes = c.opt.frames, depth = 2;
    const uint32_t par = c.opt.xq_odd ? 1u : 0u;  // the frames that upload
    const bool check = gl_selfcheck();
    set_stage("%s: setup", name);
    GlSwap sw;
    make_swap(c, sw);
    const uint32_t W = sw.ext.width, H = sw.ext.height;
    const bool readback = check && (sw.usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    Reporter::get().line("AFR_FORMAT scenario=%s format=%s order=%s srgb=0 extent=%ux%u inflight=%u", name,
                         sw.fmt == VK_FORMAT_B8G8R8A8_UNORM ? "B8G8R8A8_UNORM" : "R8G8B8A8_UNORM", sw.bgra ? "bgra" : "rgba", W, H, depth);
    c.report_extent(name, sw.ext);

    // the entry table: [0, N) left half, [N, 2N) right half
    const VkDeviceSize table_bytes = 2 * kXqN * 32;
    Buf table = c.buffer(table_bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, Mem::Device);
    Buf table_src = c.buffer(table_bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, Mem::Upload);
    {
        float* d = static_cast<float*>(table_src.p);
        for (uint32_t e = 0; e < 2 * kXqN; ++e) {
            float* x = d + 8 * e;
            const bool right = e >= kXqN;
            x[0] = right ? 0.0f : -1.0f;
            x[1] = -1.0f;
            x[2] = right ? 1.0f : 0.0f;
            x[3] = 1.0f;
            const AfrRgb col = xq_colour(e);
            x[4] = col.r / 255.0f;
            x[5] = col.g / 255.0f;
            x[6] = col.b / 255.0f;
            x[7] = 1.0f;
        }
        table_src.flush();
    }
    const VkBufferUsageFlags argu = VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                    VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    Buf up_args[2] = {c.buffer(16, argu, Mem::Device), c.buffer(16, argu, Mem::Device)};
    Buf cf_args[2] = {c.buffer(16, argu, Mem::Device), c.buffer(16, argu, Mem::Device)};
    const VkDeviceSize big = static_cast<VkDeviceSize>(c.opt.xq_big_mb) * 1024 * 1024;
    Buf big_src, big_dst;
    if (big) {
        big_src = c.buffer(big, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, Mem::Device);
        big_dst = c.buffer(big, VK_BUFFER_USAGE_TRANSFER_DST_BIT, Mem::Device);
    }
    Buf cf_hv = c.buffer(16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, Mem::Readback);   // the conflict's shader store (host-visible)
    Buf cf_rb = c.buffer(32, VK_BUFFER_USAGE_TRANSFER_DST_BIT, Mem::Readback);     // the conflict's readback of its arguments
    Img mark = c.image2d(16, 16, kOff, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);      // the render-only command buffer that waits T

    // pipelines: the draw (smoke_gl.vert / .frag reading the table by gl_InstanceIndex) and the conflict dispatch
    Res<VkDescriptorSetLayout> dsl_draw = c.set_layout({{0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, nullptr}});
    Res<VkPipelineLayout> pl_draw = c.pipe_layout({dsl_draw}, {});
    Res<VkShaderModule> vs = c.shader(smoke_gl_vert_spv, sizeof smoke_gl_vert_spv);
    Res<VkShaderModule> fs = c.shader(smoke_gl_frag_spv, sizeof smoke_gl_frag_spv);
    Res<VkPipeline> p_draw = make_pipe(c, vs, fs, pl_draw, sw.fmt, VK_FORMAT_UNDEFINED, false, VK_COMPARE_OP_ALWAYS);
    Res<VkDescriptorSetLayout> dsl_cf = c.set_layout({{0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
                                                       {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}});
    Res<VkPipelineLayout> pl_cf = c.pipe_layout({dsl_cf}, {{VK_SHADER_STAGE_COMPUTE_BIT, 0, 8}});
    Res<VkShaderModule> cs = c.shader(smoke_xq_comp_spv, sizeof smoke_xq_comp_spv);
    Res<VkPipeline> p_cf = c.compute_pipe(cs, pl_cf);
    Res<VkDescriptorPool> dpool = c.desc_pool(4, {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 8}});
    const VkDescriptorSet set_draw = c.alloc_set(dpool, dsl_draw);
    VkDescriptorSet set_cf[2];
    {
        VkDescriptorBufferInfo bi{table.b, 0, VK_WHOLE_SIZE};
        auto w = sinit<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
        w.dstSet = set_draw;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        w.pBufferInfo = &bi;
        vk.UpdateDescriptorSets(c.dev, 1, &w, 0, nullptr);
        for (uint32_t i = 0; i < 2; ++i) {
            set_cf[i] = c.alloc_set(dpool, dsl_cf);
            VkDescriptorBufferInfo b2[2] = {{cf_args[i].b, 0, VK_WHOLE_SIZE}, {cf_hv.b, 0, VK_WHOLE_SIZE}};
            w.dstSet = set_cf[i];
            w.descriptorCount = 2;
            w.pBufferInfo = b2;
            vk.UpdateDescriptorSets(c.dev, 1, &w, 0, nullptr);
        }
    }
    Res<VkSemaphore> T = c.semaphore(true);
    struct Slot {
        Res<VkSemaphore> acquire;
        Res<VkFence> fence;
        VkCommandBuffer cb = VK_NULL_HANDLE, cf = VK_NULL_HANDLE, mk = VK_NULL_HANDLE, up = VK_NULL_HANDLE;
        Buf staging, rb;
        bool pending = false;
        uint32_t frame = 0, exp0 = 0, expc = 0;
    };
    std::vector<Slot> slots(depth);
    for (Slot& s : slots) {
        s.acquire = c.semaphore(false);
        s.fence = c.fence(false);
        s.staging = c.buffer(16, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, Mem::Upload);
        if (readback) s.rb = c.buffer(16, VK_BUFFER_USAGE_TRANSFER_DST_BIT, Mem::Readback);
    }

    // setup (before the first present: Loading, every command buffer on both cards): the table, the initial (stale) arguments
    // {6, 1, 0, 0} / {6, 1, 0, N}, the marker image's layout
    {
        VkCommandBuffer cb = c.alloc_cb(gq);
        c.begin(cb);
        const VkBufferCopy tc{0, 0, table_bytes};
        vk.CmdCopyBuffer(cb, table_src.b, table.b, 1, &tc);
        const uint32_t a0[4] = {6, 1, 0, 0}, a1[4] = {6, 1, 0, kXqN};
        for (uint32_t i = 0; i < 2; ++i) {
            vk.CmdUpdateBuffer(cb, up_args[i].b, 0, 16, a0);
            vk.CmdUpdateBuffer(cb, cf_args[i].b, 0, 16, a1);
        }
        if (big) vk.CmdFillBuffer(cb, big_src.b, 0, VK_WHOLE_SIZE, 0x5a5a5a5au);
        c.transition(cb, mark.i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        c.mem_barrier(cb);
        c.end(cb);
        c.submit_wait(gq, cb, "afr_xqread setup");
        vk.FreeCommandBuffers(c.dev, gq.pool, 1, &cb);
    }

    FrameTally tally;
    uint32_t bad_up = 0, bad_cf = 0;
    int64_t first_bad_up = -1, first_bad_cf = -1;
    std::string first_bad_detail;
    auto retire = [&](Slot& s) {
        if (!s.pending) return;
        c.wait_fence(s.fence, "afr_xqread frame");
        VKCHK(vk.ResetFences(c.dev, 1, s.fence.ptr()));
        for (VkCommandBuffer* x : {&s.cb, &s.cf, &s.mk}) {
            if (*x) vk.FreeCommandBuffers(c.dev, gq.pool, 1, x);
            *x = VK_NULL_HANDLE;
        }
        if (s.up) {  // the frame's fence covers the upload: its render-only batch waited for T, which the upload signalled
            vk.FreeCommandBuffers(c.dev, uq.pool, 1, &s.up);
            s.up = VK_NULL_HANDLE;
        }
        s.pending = false;
        if (readback) {
            s.rb.invalidate();
            const bool up_ok = s.rb.u32()[0] == s.exp0, cf_ok = s.rb.u32()[1] == s.expc;
            if (!up_ok && !bad_up++) first_bad_up = s.frame;
            if (!cf_ok && !bad_cf++) first_bad_cf = s.frame;
            if ((!up_ok || !cf_ok) && tally.bad() == 0) {
                char buf[200];
                std::snprintf(buf, sizeof buf, "frame %u: px0 (upload) %08x (expected %08x) pxc (conflict) %08x (expected %08x)", s.frame, s.rb.u32()[0],
                              s.exp0, s.rb.u32()[1], s.expc);
                first_bad_detail = buf;
            }
            tally.record(s.frame, up_ok && cf_ok);
        }
    };

    uint64_t first_present = 0, last_present = 0;
    const VkPipelineStageFlags all = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    for (uint32_t k = 0; k < nframes; ++k) {
        c.pair_frame = k;
        if ((k & 15) == 0) set_stage("%s: frame %u / %u", name, k, nframes);
        Slot& s = slots[k % depth];
        retire(s);
        // what this frame reads: the newest even frame's upload before k, and frame k - 1's conflict dispatch (Loading's values first)
        const int64_t ue = xq_up_frame(k, par);
        const uint32_t up_sel = ue < 0 ? 0 : xq_sel_up(static_cast<uint32_t>(ue));
        const uint32_t cf_sel = k == 0 ? kXqN : xq_sel_cf(k - 1);
        const AfrRgb e0 = xq_colour(up_sel), ec = xq_colour(cf_sel);
        s.frame = k;
        s.exp0 = afr_texel_word(e0, sw.bgra);
        s.expc = afr_texel_word(ec, sw.bgra);
        Reporter::get().line("AFR_EXPECT scenario=%s frame=%u px0=%s pxc=%s", name, k, afr_texel_hex(e0, sw.bgra).c_str(), afr_texel_hex(ec, sw.bgra).c_str());

        // 1. upload frames: the upload on the copy queue, then a render-only batch on the graphics queue that waits for it
        if (k % 2 == par) {
            const uint32_t a[4] = {6, 1, 0, xq_sel_up(k)};
            std::memcpy(s.staging.p, a, 16);
            s.staging.flush();
            s.up = c.alloc_cb(uq);
            c.begin(s.up);
            c.mem_barrier(s.up);
            if (big) {
                const VkBufferCopy bc{0, 0, big};
                vk.CmdCopyBuffer(s.up, big_src.b, big_dst.b, 1, &bc);
                c.mem_barrier(s.up);
            }
            const VkBufferCopy ac{0, 0, 16};
            vk.CmdCopyBuffer(s.up, s.staging.b, up_args[(k / 2) % 2].b, 1, &ac);
            c.mem_barrier(s.up);
            c.end(s.up);
            const uint64_t tv = k + 1;
            auto tsi = sinit<VkTimelineSemaphoreSubmitInfo>(VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO);
            tsi.signalSemaphoreValueCount = 1;
            tsi.pSignalSemaphoreValues = &tv;
            VkSemaphore ts = T;
            auto us = sinit<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
            us.pNext = &tsi;
            us.commandBufferCount = 1;
            us.pCommandBuffers = &s.up;
            us.signalSemaphoreCount = 1;
            us.pSignalSemaphores = &ts;
            c.submit(uq, us);
            // the render-only batch (one card's command buffer, no twin content): it alone waits T >= k + 1
            s.mk = c.alloc_cb(gq);
            c.begin(s.mk);
            const float mc[4] = {0.1f, 0.2f, 0.3f, 1.0f};
            begin_color(s.mk, mark.v, 16, 16, VK_ATTACHMENT_LOAD_OP_CLEAR, mc, VK_NULL_HANDLE);
            vk.CmdEndRendering(s.mk);
            c.end(s.mk);
            auto wsi = sinit<VkTimelineSemaphoreSubmitInfo>(VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO);
            wsi.waitSemaphoreValueCount = 1;
            wsi.pWaitSemaphoreValues = &tv;
            auto ms = sinit<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
            ms.pNext = &wsi;
            ms.waitSemaphoreCount = 1;
            ms.pWaitSemaphores = &ts;
            ms.pWaitDstStageMask = &all;
            ms.commandBufferCount = 1;
            ms.pCommandBuffers = &s.mk;
            c.submit(gq, ms);
        }

        uint32_t idx = 0;
        const VkResult ar = vk.AcquireNextImageKHR(c.dev, sw.sc, c.op_timeout_ns, s.acquire, VK_NULL_HANDLE, &idx);
        if (ar == VK_TIMEOUT || ar == VK_NOT_READY) {
            c.poisoned = true;
            throw TimeoutError("vkAcquireNextImageKHR timed out");
        }
        if (ar != VK_SUCCESS && ar != VK_SUBOPTIMAL_KHR) throw VkError(ar, "vkAcquireNextImageKHR");

        // 2. the conflict command buffer: next frame's right-half arguments (device-local), a store into host-visible memory, a readback
        s.cf = c.alloc_cb(gq);
        c.begin(s.cf);
        c.mem_barrier(s.cf);
        vk.CmdBindPipeline(s.cf, VK_PIPELINE_BIND_POINT_COMPUTE, p_cf);
        vk.CmdBindDescriptorSets(s.cf, VK_PIPELINE_BIND_POINT_COMPUTE, pl_cf, 0, 1, &set_cf[k % 2], 0, nullptr);
        const uint32_t pc[2] = {xq_sel_cf(k), k};
        vk.CmdPushConstants(s.cf, pl_cf, VK_SHADER_STAGE_COMPUTE_BIT, 0, 8, pc);
        vk.CmdDispatch(s.cf, 1, 1, 1);
        c.mem_barrier(s.cf);
        const VkBufferCopy rc{0, 16u * (k % 2), 16};
        vk.CmdCopyBuffer(s.cf, cf_args[k % 2].b, cf_rb.b, 1, &rc);
        c.mem_barrier(s.cf);
        c.end(s.cf);

        // 3. the frame: two indirect draws (no wait on T of its own), the readback of the two texels
        s.cb = c.alloc_cb(gq);
        VkCommandBuffer cb = s.cb;
        c.begin(cb);
        c.mem_barrier(cb);
        const VkImage img = sw.images[idx];
        c.transition(cb, img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        const float clr[4] = {1 / 255.0f, 2 / 255.0f, 3 / 255.0f, 1.0f};
        begin_color(cb, sw.views[idx], W, H, VK_ATTACHMENT_LOAD_OP_CLEAR, clr, VK_NULL_HANDLE);
        vk.CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p_draw);
        viewport(cb, W, H);
        vk.CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pl_draw, 0, 1, &set_draw, 0, nullptr);
        // the upload's buffer ((e / 2) % 2); before the first upload is readable, buffer 1, which holds Loading's initial arguments until
        // frame 2 or 3 (an upload in this frame, into buffer 0, comes before this draw on the graphics queue)
        vk.CmdDrawIndirect(cb, up_args[ue < 0 ? 1 : (static_cast<uint32_t>(ue) / 2) % 2].b, 0, 1, 16);
        vk.CmdDrawIndirect(cb, cf_args[(k + 1) % 2].b, 0, 1, 16);
        vk.CmdEndRendering(cb);
        VkImageLayout last = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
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
            c.mem_barrier(cb);
            last = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        }
        c.transition(cb, img, last, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
        c.end(cb);
        VkSemaphore ds = sw.done[idx];
        VkSemaphore aq = s.acquire;
        const VkCommandBuffer batch[2] = {s.cf, cb};
        auto sub = sinit<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
        sub.waitSemaphoreCount = 1;
        sub.pWaitSemaphores = &aq;
        sub.pWaitDstStageMask = &all;
        sub.commandBufferCount = 2;
        sub.pCommandBuffers = batch;
        sub.signalSemaphoreCount = 1;
        sub.pSignalSemaphores = &ds;
        c.submit(gq, sub, s.fence);
        s.pending = true;
        VkSwapchainKHR scs = sw.sc;
        auto pi = sinit<VkPresentInfoKHR>(VK_STRUCTURE_TYPE_PRESENT_INFO_KHR);
        pi.waitSemaphoreCount = 1;
        pi.pWaitSemaphores = &ds;
        pi.swapchainCount = 1;
        pi.pSwapchains = &scs;
        pi.pImageIndices = &idx;
        VkPairTestFrameWDB fr{};
        pi.pNext = c.pair_chain(pi.pNext, &fr);
        const VkResult pr = vk.QueuePresentKHR(gq.q, &pi);
        if (pr != VK_SUCCESS && pr != VK_SUBOPTIMAL_KHR) throw VkError(pr, "vkQueuePresentKHR");
        last_present = gl_now_ns();
        if (!first_present) first_present = last_present;
    }
    c.pair_frame = nframes;
    for (uint32_t i = 0; i < depth; ++i) retire(slots[(nframes + i) % depth]);
    if (!c.poisoned) {
        vk.QueueWaitIdle(gq.q);
        vk.QueueWaitIdle(uq.q);
    }
    const double span_s = (last_present - first_present) / 1e9;
    Reporter::get().line("AFR_XQREAD parity=%s frames=%u extent=%ux%u big_mb=%u fps=%.1f bad_up=%u bad_cf=%u first_bad_up=%lld first_bad_cf=%lld queue1_family=%u same_family=%d",
                         par ? "odd" : "even", nframes, W, H, c.opt.xq_big_mb, span_s > 0 && nframes > 1 ? (nframes - 1) / span_s : 0.0, bad_up, bad_cf,
                         static_cast<long long>(first_bad_up), static_cast<long long>(first_bad_cf), uq.family, uq.family == gq.family ? 1 : 0);
    if (readback) Reporter::get().line("%s", tally.line(name).c_str());
    vk.DestroySwapchainKHR(c.dev, sw.sc, nullptr);
    if (readback && tally.bad()) {
        Fail f(std::string(name) + ": " + std::to_string(tally.bad()) + " of " + std::to_string(tally.frames()) + " frames read back wrong pixels (upload half " +
               std::to_string(bad_up) + ", conflict half " + std::to_string(bad_cf) + ")");
        f.detail.push_back(first_bad_detail);
        throw f;
    }
}


// ---- afr_accel (pair mode round 5, ruling 93b: acceleration structures) -----------------------------------------------------------
// Needs WDB_SMOKE_ACCEL=1 (the device then enables VK_KHR_acceleration_structure + deferred_host_operations, accelerationStructure and
// bufferDeviceAddress when offered; under the WDB layer only when it shows ray tracing: WDB_PAIR_RT=1). Setup (Loading): a bottom-level
// structure over one triangle (ALLOW_COMPACTION) and a top-level one over one instance of it (ALLOW_UPDATE). Each frame, in its own
// command buffer with NO pipeline and no other side effect (before round 5 the layer placed such a list on the frame's owner with a twin
// that cannot carry it: the other card would never have built the structure): the instance's transform is written by the host, the
// top-level structure UPDATED in place, then CLONED into a second one (vkCmdCopyAccelerationStructureKHR); with WDB_SMOKE_ACCEL_QUERY=1
// also the bottom-level structure's compacted size written into a query pool (a side effect in the same list). Then the frame's own
// command buffer clears the swapchain image and presents. Nothing reads the structures (lavapipe runs every batch whatever the tag: the
// pair mock checks WHERE each list runs: accel_single). Prints AFR_ACCEL frames= builds= updates= copies= props= compacted=.
// Round 6 (M5-REVIEW F4 / F9): WDB_SMOKE_ACCEL_HV=clone | scratch | serial puts, from frame WDB_SMOKE_ACCEL_HV_FROM (default 2) on, the
// clone's destination structure, the update's scratch, or a serialization of the top-level structure (vkCmdCopyAccelerationStructure
// ToMemoryKHR, added to the list) in HOST-VISIBLE memory (the pair driver's shared class: one object both cards see); the layer must not
// run that list on both cards (pair mode stops: PAIR_FATAL reason=accel_shared). Skips "serial" when the device has no serialization.
void sc_afr_accel(Ctx& c) {
    const char* name = "afr_accel";
    if (!c.opt.windowed) throw Skip("windowed only (run with --windowed)");
    if (!c.caps.accel) throw Skip("acceleration structures not enabled (WDB_SMOKE_ACCEL=1, and the device / layer must show VK_KHR_acceleration_structure)");
    if (!c.caps.dynrender) throw Skip("dynamic rendering not supported");
    c.pair_frame = 0;
    c.pair_frames = true;
    const QueueRef& gq = c.Q(0);
    const uint32_t nframes = c.opt.frames, depth = 2;
    const char* qv = std::getenv("WDB_SMOKE_ACCEL_QUERY");
    const bool props = qv && *qv == '1';
    const char* hvv = std::getenv("WDB_SMOKE_ACCEL_HV");
    const std::string hv_mode = hvv ? hvv : "";
    if (!hv_mode.empty() && hv_mode != "clone" && hv_mode != "scratch" && hv_mode != "serial")
        throw Fail(std::string(name) + ": WDB_SMOKE_ACCEL_HV must be clone, scratch or serial");
    const char* hvf = std::getenv("WDB_SMOKE_ACCEL_HV_FROM");
    const uint32_t hv_from = hvf && *hvf ? static_cast<uint32_t>(std::strtoul(hvf, nullptr, 10)) : 2u;
    if (hv_mode == "serial" && !vk.CmdCopyAccelerationStructureToMemoryKHR) throw Skip("WDB_SMOKE_ACCEL_HV=serial: no vkCmdCopyAccelerationStructureToMemoryKHR");
    set_stage("%s: setup", name);
    GlSwap sw;
    make_swap(c, sw);
    const uint32_t W = sw.ext.width, H = sw.ext.height;
    c.report_extent(name, sw.ext);
    auto addr = [&](const Buf& b) {
        auto ai = sinit<VkBufferDeviceAddressInfo>(VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO);
        ai.buffer = b.b;
        return vk.GetBufferDeviceAddress(c.dev, &ai);
    };
    constexpr VkBufferUsageFlags kIn = VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;
    constexpr VkBufferUsageFlags kStore = VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR;
    constexpr VkBufferUsageFlags kScratch = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    // the triangle (host-visible: written once)
    Buf verts = c.buffer(3 * 12, kIn, Mem::Upload, true);
    {
        const float v[9] = {-0.5f, -0.5f, 0.0f, 0.5f, -0.5f, 0.0f, 0.0f, 0.5f, 0.0f};
        std::memcpy(verts.p, v, sizeof v);
        verts.flush();
    }
    auto tri = sinit<VkAccelerationStructureGeometryKHR>(VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR);
    tri.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
    tri.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
    tri.geometry.triangles = sinit<VkAccelerationStructureGeometryTrianglesDataKHR>(VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR);
    tri.geometry.triangles.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
    tri.geometry.triangles.vertexData.deviceAddress = addr(verts);
    tri.geometry.triangles.vertexStride = 12;
    tri.geometry.triangles.maxVertex = 2;
    tri.geometry.triangles.indexType = VK_INDEX_TYPE_NONE_KHR;
    auto blas_gi = sinit<VkAccelerationStructureBuildGeometryInfoKHR>(VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR);
    blas_gi.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    blas_gi.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR | VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_COMPACTION_BIT_KHR;
    blas_gi.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    blas_gi.geometryCount = 1;
    blas_gi.pGeometries = &tri;
    const uint32_t one = 1;
    auto bsz = sinit<VkAccelerationStructureBuildSizesInfoKHR>(VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR);
    vk.GetAccelerationStructureBuildSizesKHR(c.dev, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &blas_gi, &one, &bsz);
    // the instances (host-visible, one per slot: the host rewrites the transform each frame)
    Buf inst[2] = {c.buffer(sizeof(VkAccelerationStructureInstanceKHR), kIn, Mem::Upload, true),
                   c.buffer(sizeof(VkAccelerationStructureInstanceKHR), kIn, Mem::Upload, true)};
    auto ins = sinit<VkAccelerationStructureGeometryKHR>(VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR);
    ins.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
    ins.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
    ins.geometry.instances = sinit<VkAccelerationStructureGeometryInstancesDataKHR>(VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR);
    ins.geometry.instances.arrayOfPointers = VK_FALSE;
    ins.geometry.instances.data.deviceAddress = addr(inst[0]);
    auto tlas_gi = sinit<VkAccelerationStructureBuildGeometryInfoKHR>(VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR);
    tlas_gi.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
    tlas_gi.flags = VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR;
    tlas_gi.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    tlas_gi.geometryCount = 1;
    tlas_gi.pGeometries = &ins;
    auto tsz = sinit<VkAccelerationStructureBuildSizesInfoKHR>(VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR);
    vk.GetAccelerationStructureBuildSizesKHR(c.dev, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &tlas_gi, &one, &tsz);
    // storage, the structures, the scratch (one, aligned up by hand: 256 bytes of slack)
    Buf blas_mem = c.buffer(bsz.accelerationStructureSize, kStore, Mem::Device, true);
    Buf tlas_mem = c.buffer(tsz.accelerationStructureSize, kStore, Mem::Device, true);
    Buf tlas2_mem = c.buffer(tsz.accelerationStructureSize, kStore, Mem::Device, true);
    const VkDeviceSize scr = std::max({bsz.buildScratchSize, tsz.buildScratchSize, tsz.updateScratchSize}) + 256;
    Buf scratch = c.buffer(scr, kScratch, Mem::Device, true);
    const VkDeviceAddress scratch_a = (addr(scratch) + 255) & ~VkDeviceAddress(255);
    // round 6: the host-visible variants (WDB_SMOKE_ACCEL_HV)
    Buf tlas3_mem, scratch_hv, ser_hv;
    VkDeviceAddress scratch_hv_a = 0, ser_hv_a = 0;
    if (hv_mode == "clone") tlas3_mem = c.buffer(tsz.accelerationStructureSize, kStore, Mem::Upload, true);
    if (hv_mode == "scratch") {
        scratch_hv = c.buffer(scr, kScratch, Mem::Upload, true);
        scratch_hv_a = (addr(scratch_hv) + 255) & ~VkDeviceAddress(255);
    }
    if (hv_mode == "serial") {
        ser_hv = c.buffer(2 * tsz.accelerationStructureSize + 65536 + 256, kScratch, Mem::Upload, true);
        ser_hv_a = (addr(ser_hv) + 255) & ~VkDeviceAddress(255);
    }
    auto make_as = [&](const Buf& m, VkDeviceSize size, VkAccelerationStructureTypeKHR t) {
        auto ci = sinit<VkAccelerationStructureCreateInfoKHR>(VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR);
        ci.buffer = m.b;
        ci.size = size;
        ci.type = t;
        VkAccelerationStructureKHR as = VK_NULL_HANDLE;
        VKCHK(vk.CreateAccelerationStructureKHR(c.dev, &ci, nullptr, &as));
        return as;
    };
    VkAccelerationStructureKHR blas = make_as(blas_mem, bsz.accelerationStructureSize, VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR);
    VkAccelerationStructureKHR tlas = make_as(tlas_mem, tsz.accelerationStructureSize, VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR);
    VkAccelerationStructureKHR tlas2 = make_as(tlas2_mem, tsz.accelerationStructureSize, VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR);
    VkAccelerationStructureKHR tlas3 =
        hv_mode == "clone" ? make_as(tlas3_mem, tsz.accelerationStructureSize, VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR) : VK_NULL_HANDLE;
    auto as_addr = [&](VkAccelerationStructureKHR a) {
        auto ai = sinit<VkAccelerationStructureDeviceAddressInfoKHR>(VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR);
        ai.accelerationStructure = a;
        return vk.GetAccelerationStructureDeviceAddressKHR(c.dev, &ai);
    };
    const VkDeviceAddress blas_a = as_addr(blas);
    auto write_inst = [&](Buf& b, uint32_t k) {
        VkAccelerationStructureInstanceKHR x{};
        const float dx = 0.01f * static_cast<float>(k % 50);
        x.transform = {{{1.0f, 0.0f, 0.0f, dx}, {0.0f, 1.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 1.0f, 0.0f}}};
        x.mask = 0xff;
        x.accelerationStructureReference = blas_a;
        std::memcpy(b.p, &x, sizeof x);
        b.flush();
    };
    auto as_barrier = [&](VkCommandBuffer cb) {
        auto mb = sinit<VkMemoryBarrier>(VK_STRUCTURE_TYPE_MEMORY_BARRIER);
        mb.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR | VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR;
        mb.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR | VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR;
        vk.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, 0, 1, &mb, 0,
                              nullptr, 0, nullptr);
    };
    VkQueryPool qp = VK_NULL_HANDLE;
    if (props) {
        auto qi = sinit<VkQueryPoolCreateInfo>(VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO);
        qi.queryType = VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR;
        qi.queryCount = 2;
        VKCHK(vk.CreateQueryPool(c.dev, &qi, nullptr, &qp));
    }
    uint32_t builds = 0, updates = 0, copies = 0, nprops = 0;
    // setup (Loading: every command buffer on both cards): build the bottom- and top-level structures
    {
        write_inst(inst[0], 0);
        write_inst(inst[1], 0);
        VkCommandBuffer cb = c.alloc_cb(gq);
        c.begin(cb);
        VkAccelerationStructureBuildRangeInfoKHR r1{1, 0, 0, 0};
        const VkAccelerationStructureBuildRangeInfoKHR* pr = &r1;
        blas_gi.dstAccelerationStructure = blas;
        blas_gi.scratchData.deviceAddress = scratch_a;
        vk.CmdBuildAccelerationStructuresKHR(cb, 1, &blas_gi, &pr);
        as_barrier(cb);
        tlas_gi.dstAccelerationStructure = tlas;
        tlas_gi.scratchData.deviceAddress = scratch_a;
        vk.CmdBuildAccelerationStructuresKHR(cb, 1, &tlas_gi, &pr);
        as_barrier(cb);
        builds += 2;
        c.end(cb);
        c.submit_wait(gq, cb, "afr_accel setup");
        vk.FreeCommandBuffers(c.dev, gq.pool, 1, &cb);
    }
    struct Slot {
        Res<VkSemaphore> acquire;
        Res<VkFence> fence;
        VkCommandBuffer as = VK_NULL_HANDLE, cb = VK_NULL_HANDLE;
        bool pending = false;
    };
    std::vector<Slot> slots(depth);
    for (Slot& s : slots) {
        s.acquire = c.semaphore(false);
        s.fence = c.fence(false);
    }
    auto retire = [&](Slot& s) {
        if (!s.pending) return;
        c.wait_fence(s.fence, "afr_accel frame");
        VKCHK(vk.ResetFences(c.dev, 1, s.fence.ptr()));
        for (VkCommandBuffer* x : {&s.as, &s.cb}) {
            if (*x) vk.FreeCommandBuffers(c.dev, gq.pool, 1, x);
            *x = VK_NULL_HANDLE;
        }
        s.pending = false;
    };
    const VkPipelineStageFlags all = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    uint64_t first_present = 0, last_present = 0;
    for (uint32_t k = 0; k < nframes; ++k) {
        c.pair_frame = k;
        if ((k & 15) == 0) set_stage("%s: frame %u / %u", name, k, nframes);
        Slot& s = slots[k % depth];
        retire(s);
        // 1. the acceleration-structure list: update the top-level structure in place, clone it; optionally the compacted-size query
        write_inst(inst[k % depth], k);
        s.as = c.alloc_cb(gq);
        c.begin(s.as);
        as_barrier(s.as);
        ins.geometry.instances.data.deviceAddress = addr(inst[k % depth]);
        tlas_gi.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR;
        tlas_gi.srcAccelerationStructure = tlas;
        tlas_gi.dstAccelerationStructure = tlas;
        const bool hv_now = !hv_mode.empty() && k >= hv_from;  // round 6
        tlas_gi.scratchData.deviceAddress = hv_now && hv_mode == "scratch" ? scratch_hv_a : scratch_a;
        VkAccelerationStructureBuildRangeInfoKHR r1{1, 0, 0, 0};
        const VkAccelerationStructureBuildRangeInfoKHR* pr = &r1;
        vk.CmdBuildAccelerationStructuresKHR(s.as, 1, &tlas_gi, &pr);
        ++updates;
        as_barrier(s.as);
        auto cp = sinit<VkCopyAccelerationStructureInfoKHR>(VK_STRUCTURE_TYPE_COPY_ACCELERATION_STRUCTURE_INFO_KHR);
        cp.src = tlas;
        cp.dst = hv_now && hv_mode == "clone" ? tlas3 : tlas2;
        cp.mode = VK_COPY_ACCELERATION_STRUCTURE_MODE_CLONE_KHR;
        vk.CmdCopyAccelerationStructureKHR(s.as, &cp);
        ++copies;
        if (hv_now && hv_mode == "serial") {
            auto sm = sinit<VkCopyAccelerationStructureToMemoryInfoKHR>(VK_STRUCTURE_TYPE_COPY_ACCELERATION_STRUCTURE_TO_MEMORY_INFO_KHR);
            sm.src = tlas;
            sm.dst.deviceAddress = ser_hv_a;
            sm.mode = VK_COPY_ACCELERATION_STRUCTURE_MODE_SERIALIZE_KHR;
            vk.CmdCopyAccelerationStructureToMemoryKHR(s.as, &sm);
            ++copies;
        }
        if (props) {
            vk.CmdResetQueryPool(s.as, qp, k % 2, 1);
            vk.CmdWriteAccelerationStructuresPropertiesKHR(s.as, 1, &blas, VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR, qp, k % 2);
            ++nprops;
        }
        as_barrier(s.as);
        c.end(s.as);

        uint32_t idx = 0;
        const VkResult ar = vk.AcquireNextImageKHR(c.dev, sw.sc, c.op_timeout_ns, s.acquire, VK_NULL_HANDLE, &idx);
        if (ar == VK_TIMEOUT || ar == VK_NOT_READY) {
            c.poisoned = true;
            throw TimeoutError("vkAcquireNextImageKHR timed out");
        }
        if (ar != VK_SUCCESS && ar != VK_SUBOPTIMAL_KHR) throw VkError(ar, "vkAcquireNextImageKHR");
        // 2. the frame: clear and present
        s.cb = c.alloc_cb(gq);
        c.begin(s.cb);
        const VkImage img = sw.images[idx];
        c.transition(s.cb, img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        const float clr[4] = {0.0f, 0.1f * static_cast<float>(k % 10), 0.2f, 1.0f};
        begin_color(s.cb, sw.views[idx], W, H, VK_ATTACHMENT_LOAD_OP_CLEAR, clr, VK_NULL_HANDLE);
        vk.CmdEndRendering(s.cb);
        c.transition(s.cb, img, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
        c.end(s.cb);
        VkSemaphore ds = sw.done[idx];
        VkSemaphore aq = s.acquire;
        const VkCommandBuffer batch[2] = {s.as, s.cb};
        auto sub = sinit<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
        sub.waitSemaphoreCount = 1;
        sub.pWaitSemaphores = &aq;
        sub.pWaitDstStageMask = &all;
        sub.commandBufferCount = 2;
        sub.pCommandBuffers = batch;
        sub.signalSemaphoreCount = 1;
        sub.pSignalSemaphores = &ds;
        c.submit(gq, sub, s.fence);
        s.pending = true;
        VkSwapchainKHR scs = sw.sc;
        auto pi = sinit<VkPresentInfoKHR>(VK_STRUCTURE_TYPE_PRESENT_INFO_KHR);
        pi.waitSemaphoreCount = 1;
        pi.pWaitSemaphores = &ds;
        pi.swapchainCount = 1;
        pi.pSwapchains = &scs;
        pi.pImageIndices = &idx;
        VkPairTestFrameWDB fr{};
        pi.pNext = c.pair_chain(pi.pNext, &fr);
        const VkResult prs = vk.QueuePresentKHR(gq.q, &pi);
        if (prs != VK_SUCCESS && prs != VK_SUBOPTIMAL_KHR) throw VkError(prs, "vkQueuePresentKHR");
        last_present = gl_now_ns();
        if (!first_present) first_present = last_present;
    }
    c.pair_frame = nframes;
    for (uint32_t i = 0; i < depth; ++i) retire(slots[(nframes + i) % depth]);
    if (!c.poisoned) vk.QueueWaitIdle(gq.q);
    uint64_t compacted = 0;
    if (props && !c.poisoned) {
        uint64_t v[2] = {0, 0};
        const VkResult qr = vk.GetQueryPoolResults(c.dev, qp, 0, nframes > 1 ? 2 : 1, sizeof v, v, 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
        if (qr == VK_SUCCESS) compacted = v[0];
    }
    const double span_s = (last_present - first_present) / 1e9;
    Reporter::get().line("AFR_ACCEL frames=%u extent=%ux%u fps=%.1f builds=%u updates=%u copies=%u props=%u compacted=%llu blas_bytes=%llu tlas_bytes=%llu",
                         nframes, W, H, span_s > 0 && nframes > 1 ? (nframes - 1) / span_s : 0.0, builds, updates, copies, nprops,
                         static_cast<unsigned long long>(compacted), static_cast<unsigned long long>(bsz.accelerationStructureSize),
                         static_cast<unsigned long long>(tsz.accelerationStructureSize));
    if (qp) vk.DestroyQueryPool(c.dev, qp, nullptr);
    if (tlas3) vk.DestroyAccelerationStructureKHR(c.dev, tlas3, nullptr);
    vk.DestroyAccelerationStructureKHR(c.dev, tlas2, nullptr);
    vk.DestroyAccelerationStructureKHR(c.dev, tlas, nullptr);
    vk.DestroyAccelerationStructureKHR(c.dev, blas, nullptr);
    vk.DestroySwapchainKHR(c.dev, sw.sc, nullptr);
    if (props && !c.poisoned && compacted == 0) throw Fail(std::string(name) + ": the compacted-size query returned 0");
}


// ---- afr_split (pair mode stage 0, SUBLIST-DESIGN.md 8 item 5: commands of BOTH and OWNER class inside ONE list) ---------------------
// One command buffer per frame, in this order: a buffer-writing compute pass (BOTH), a query-pool reset and a timestamp (OWNER points),
// image-only draws into an offscreen image (OWNER), with WDB_SMOKE_SPLIT_QUERY=1 an occlusion query around a draw whose fragment shader
// writes a storage buffer (BOTH inside a render pass and an active query), a readback of the computed buffer into host-visible memory
// (OWNER), with WDB_SMOKE_ACCEL=1 (structures shown) an in-place update of a top-level structure (BOTH) followed by a ray-query dispatch that
// reads it and writes only a storage image (OWNER) and, when ray-tracing pipelines are shown, a trace through an image-only ray-tracing
// pipeline (OWNER: reflected since stage 0); then the swapchain image is cleared and presented. Class changes between work commands a
// frame (points such as timestamps and queries never change the span): 1 (BOTH dispatch -> OWNER draws); +2 with the query (the BOTH draw
// inside it and back); +2 with the structures (the BOTH update, the OWNER ray-query dispatch; the trace stays OWNER but opens a span of
// its own for SEGTIME). Self-check: every readback equals the host's own replay of the compute pass (x = 3x + seed per frame). Prints
// AFR_SPLIT.
// Round 11 (REVIEW11 R11-F1: "a reset-in-whole, begin-in-split case"): WDB_SMOKE_SPLIT_QMIX=1 puts a second command buffer in front of
// the frame's list in the same batch, from frame 1 on: a buffer-writing compute pass on its own buffer (so it is placed on both cards),
// a query-result copy WITH WAIT of the previous frame's first timestamp into a device-local buffer (a GPU-side wait: never split, so
// it runs WHOLE on both cards) and a reset of this frame's two timestamp slots, which the split list then resets and writes again
// (OWNER-class). WDB_SMOKE_SPLIT_QMIX=late: the same only from frame frames/2 on (the pool was already used split: the layer must
// stop there, or count it under DRY). The readback self-check is unchanged (the second pass writes another buffer).
// Round 12b (REVIEW-L11 L11-1, the reviewer's case): WDB_SMOKE_SPLIT_QMIX=taint: a second timestamp pool X is reset, written and copied
// WITH WAIT in the setup list (a GPU-side wait: the layer marks X whole at that list's vkEndCommandBuffer); from frame 2 (the frame
// pool is old) the second command buffer in front of the split list runs the buffer-writing pass, a timestamp into X and a reset of
// this frame's two slots of the frame pool Y, which the split list then resets and writes (OWNER). It has no GPU-side wait, so the driver
// splits it; the layer keeps it whole only because X is marked (SplitWhy::QueryPool). Round 11 then left Y unmarked and split the list
// behind it on Y (the mock's split_qmix fails); round 12b marks Y, so the list behind it stays whole.
// Round 13 (M9-SPLIT.md 13, WDB_PAIR_QP_TS): WDB_SMOKE_SPLIT_QMIX=occ: the occlusion query of WDB_SMOKE_SPLIT_QUERY=1 in the split list,
// and from frame 1 the whole list in front of it copies WITH WAIT the previous frame's OCCLUSION slot and resets this frame's (instead of
// the timestamp pool's): the split list then touches a timestamp pool (which WDB_PAIR_QP_TS=1 leaves out of the pool rule) AND an
// occlusion pool that a whole list touches (which stays under it): it must stay whole with the knob too.
void sc_afr_split(Ctx& c) {
    const char* name = "afr_split";
    if (!c.opt.windowed) throw Skip("windowed only (run with --windowed)");
    if (!c.caps.dynrender) throw Skip("dynamic rendering not supported");
    c.pair_frame = 0;
    c.pair_frames = true;
    const QueueRef& gq = c.Q(0);
    const uint32_t nframes = c.opt.frames, depth = 2;
    const char* qv = std::getenv("WDB_SMOKE_SPLIT_QUERY");
    const char* mv0 = std::getenv("WDB_SMOKE_SPLIT_QMIX");
    const bool occmix = mv0 && std::string(mv0) == "occ";  // round 13
    const bool occl = (qv && *qv == '1') || occmix;
    const bool accel = c.caps.accel && c.caps.ray_query;
    const char* av = std::getenv("WDB_SMOKE_ACCEL");
    if (av && *av == '1' && !accel) throw Skip("WDB_SMOKE_ACCEL=1: acceleration structures / ray query not shown (WDB_PAIR_RT=1 under the WDB layer)");
    const char* mv = std::getenv("WDB_SMOKE_SPLIT_QMIX");
    const std::string qmix_s = mv ? mv : "0";
    if (qmix_s != "0" && qmix_s != "1" && qmix_s != "late" && qmix_s != "taint" && qmix_s != "occ")
        throw Fail(std::string(name) + ": WDB_SMOKE_SPLIT_QMIX must be 0, 1, late, taint or occ");
    const bool qmix = qmix_s != "0";
    const bool taint = qmix_s == "taint";  // round 12b (L11-1)
    const uint32_t qmix_from = qmix_s == "late" ? std::max(2u, c.opt.frames / 2) : taint ? 2u : 1u;
    const char* hvv = std::getenv("WDB_SMOKE_SPLIT_HVIMG");  // round 12b (L11-9)
    const bool hvimg = hvv && *hvv == '1';
    const char* tv = std::getenv("WDB_SMOKE_SPLIT_TRACE");
    const bool trace = accel && c.caps.rt_pipe && !(tv && *tv == '0');
    set_stage("%s: setup", name);
    GlSwap sw;
    make_swap(c, sw);
    const uint32_t W = sw.ext.width, H = sw.ext.height;
    c.report_extent(name, sw.ext);
    constexpr uint32_t kN = 4096, kOW = 128, kOH = 128;
    // the computed buffer (device-local, BOTH-class writes), its readback, the fragment counter, the offscreen and storage images
    Buf data = c.buffer(kN * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, Mem::Device);
    Buf counter = c.buffer(16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, Mem::Device);
    // round 11 (WDB_SMOKE_SPLIT_QMIX): the second list's own computed buffer and its query-result destination (both device-local)
    Buf data2 = c.buffer(kN * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, Mem::Device);
    Buf qres = c.buffer(64, VK_BUFFER_USAGE_TRANSFER_DST_BIT, Mem::Device);
    Img off = c.image2d(kOW, kOH, kOff, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, hvimg ? Mem::Upload : Mem::Device);
    // round 12b (WDB_SMOKE_SPLIT_HVIMG=1): a storage image in host-visible memory in a descriptor set bound by the frame's list
    Img himg = hvimg ? c.image2d(16, 16, kOff, VK_IMAGE_USAGE_STORAGE_BIT, Mem::Upload) : Img{};
    Img simg = c.image2d(kOW, kOH, kOff, VK_IMAGE_USAGE_STORAGE_BIT);
    Res<VkQueryPool> tsq = c.query_pool(VK_QUERY_TYPE_TIMESTAMP, 2 * depth);
    Res<VkQueryPool> occq = c.query_pool(VK_QUERY_TYPE_OCCLUSION, depth);
    Res<VkQueryPool> xq = c.query_pool(VK_QUERY_TYPE_TIMESTAMP, 2);  // round 12b (taint): pool X, marked whole by the setup list
    // pipelines
    Res<VkDescriptorSetLayout> dsl_w = c.set_layout({{0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, nullptr}});
    Res<VkPipelineLayout> pl_w = c.pipe_layout({dsl_w}, {{VK_SHADER_STAGE_COMPUTE_BIT, 0, 8}});
    Res<VkShaderModule> cs_w = c.shader(smoke_split_w_comp_spv, sizeof smoke_split_w_comp_spv);
    Res<VkPipeline> p_w = c.compute_pipe(cs_w, pl_w);
    Res<VkPipelineLayout> pl_rect = c.pipe_layout({}, {{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32}});
    Res<VkShaderModule> vs = c.shader(smoke_rect_vert_spv, sizeof smoke_rect_vert_spv);
    Res<VkShaderModule> fs = c.shader(smoke_rect_frag_spv, sizeof smoke_rect_frag_spv);
    Res<VkPipeline> p_rect = make_pipe(c, vs, fs, pl_rect, kOff, VK_FORMAT_UNDEFINED, false, VK_COMPARE_OP_ALWAYS);
    Res<VkPipelineLayout> pl_wf = c.pipe_layout({dsl_w}, {{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32}});
    Res<VkShaderModule> fs_w = c.shader(smoke_split_w_frag_spv, sizeof smoke_split_w_frag_spv);
    Res<VkPipeline> p_wf = make_pipe(c, vs, fs_w, pl_wf, kOff, VK_FORMAT_UNDEFINED, false, VK_COMPARE_OP_ALWAYS);
    Res<VkDescriptorPool> dpool = c.desc_pool(4, {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 4}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2},
                                                   {VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 2}});
    const VkDescriptorSet set_w = c.alloc_set(dpool, dsl_w), set_c = c.alloc_set(dpool, dsl_w);
    const VkDescriptorSet set_x = qmix ? c.alloc_set(dpool, dsl_w) : VK_NULL_HANDLE;
    Res<VkDescriptorSetLayout> dsl_hv;
    Res<VkPipelineLayout> pl_hv;
    VkDescriptorSet set_hv = VK_NULL_HANDLE;
    if (hvimg) {  // round 12b: the set is bound (never used by a shader): the layer counts a bound host-visible storage image (L3)
        dsl_hv = c.set_layout({{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}});
        pl_hv = c.pipe_layout({dsl_hv}, {});
        set_hv = c.alloc_set(dpool, dsl_hv);
        VkDescriptorImageInfo ii{VK_NULL_HANDLE, himg.v, VK_IMAGE_LAYOUT_GENERAL};
        auto w = sinit<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
        w.dstSet = set_hv;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        w.pImageInfo = &ii;
        vk.UpdateDescriptorSets(c.dev, 1, &w, 0, nullptr);
    }
    {
        VkDescriptorBufferInfo bi{data.b, 0, VK_WHOLE_SIZE}, bc{counter.b, 0, VK_WHOLE_SIZE}, bx{data2.b, 0, VK_WHOLE_SIZE};
        auto w = sinit<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
        w.dstSet = set_w;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        w.pBufferInfo = &bi;
        vk.UpdateDescriptorSets(c.dev, 1, &w, 0, nullptr);
        w.dstSet = set_c;
        w.pBufferInfo = &bc;
        vk.UpdateDescriptorSets(c.dev, 1, &w, 0, nullptr);
        if (qmix) {
            w.dstSet = set_x;
            w.pBufferInfo = &bx;
            vk.UpdateDescriptorSets(c.dev, 1, &w, 0, nullptr);
        }
    }
    // the structures (WDB_SMOKE_ACCEL=1): one triangle, a top-level structure over it (ALLOW_UPDATE), built in Loading
    auto addr = [&](const Buf& b) {
        auto ai = sinit<VkBufferDeviceAddressInfo>(VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO);
        ai.buffer = b.b;
        return vk.GetBufferDeviceAddress(c.dev, &ai);
    };
    Buf verts, inst, blas_mem, tlas_mem, scratch, sbt;
    VkAccelerationStructureKHR blas = VK_NULL_HANDLE, tlas = VK_NULL_HANDLE;
    VkDeviceAddress scratch_a = 0;
    auto tri = sinit<VkAccelerationStructureGeometryKHR>(VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR);
    auto ins = sinit<VkAccelerationStructureGeometryKHR>(VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR);
    auto blas_gi = sinit<VkAccelerationStructureBuildGeometryInfoKHR>(VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR);
    auto tlas_gi = sinit<VkAccelerationStructureBuildGeometryInfoKHR>(VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR);
    Res<VkDescriptorSetLayout> dsl_rq;
    Res<VkPipelineLayout> pl_rq;
    Res<VkShaderModule> cs_rq, rgen, rmiss, rchit;
    Res<VkPipeline> p_rq, p_rt;
    VkDescriptorSet set_rq = VK_NULL_HANDLE;
    VkStridedDeviceAddressRegionKHR rg_r{}, ms_r{}, ht_r{}, cl_r{};
    auto write_inst = [&](uint32_t k) {
        VkAccelerationStructureInstanceKHR x{};
        const float dx = 0.02f * static_cast<float>(k % 20);
        x.transform = {{{1.0f, 0.0f, 0.0f, dx}, {0.0f, 1.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 1.0f, 0.0f}}};
        x.mask = 0xff;
        auto ai = sinit<VkAccelerationStructureDeviceAddressInfoKHR>(VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR);
        ai.accelerationStructure = blas;
        x.accelerationStructureReference = vk.GetAccelerationStructureDeviceAddressKHR(c.dev, &ai);
        std::memcpy(static_cast<char*>(inst.p) + (k % depth) * sizeof x, &x, sizeof x);
        inst.flush();
    };
    if (accel) {
        constexpr VkBufferUsageFlags kIn = VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;
        verts = c.buffer(3 * 12, kIn, Mem::Upload, true);
        const float v[9] = {-0.5f, -0.5f, 0.0f, 0.5f, -0.5f, 0.0f, 0.0f, 0.5f, 0.0f};
        std::memcpy(verts.p, v, sizeof v);
        verts.flush();
        tri.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
        tri.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
        tri.geometry.triangles = sinit<VkAccelerationStructureGeometryTrianglesDataKHR>(VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR);
        tri.geometry.triangles.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
        tri.geometry.triangles.vertexData.deviceAddress = addr(verts);
        tri.geometry.triangles.vertexStride = 12;
        tri.geometry.triangles.maxVertex = 2;
        tri.geometry.triangles.indexType = VK_INDEX_TYPE_NONE_KHR;
        blas_gi.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
        blas_gi.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
        blas_gi.geometryCount = 1;
        blas_gi.pGeometries = &tri;
        const uint32_t one = 1;
        auto bsz = sinit<VkAccelerationStructureBuildSizesInfoKHR>(VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR);
        vk.GetAccelerationStructureBuildSizesKHR(c.dev, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &blas_gi, &one, &bsz);
        inst = c.buffer(depth * sizeof(VkAccelerationStructureInstanceKHR), kIn, Mem::Upload, true);
        ins.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
        ins.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
        ins.geometry.instances = sinit<VkAccelerationStructureGeometryInstancesDataKHR>(VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR);
        ins.geometry.instances.data.deviceAddress = addr(inst);
        tlas_gi.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
        tlas_gi.flags = VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR;
        tlas_gi.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
        tlas_gi.geometryCount = 1;
        tlas_gi.pGeometries = &ins;
        auto tsz = sinit<VkAccelerationStructureBuildSizesInfoKHR>(VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR);
        vk.GetAccelerationStructureBuildSizesKHR(c.dev, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &tlas_gi, &one, &tsz);
        constexpr VkBufferUsageFlags kStore = VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR;
        blas_mem = c.buffer(bsz.accelerationStructureSize, kStore, Mem::Device, true);
        tlas_mem = c.buffer(tsz.accelerationStructureSize, kStore, Mem::Device, true);
        scratch = c.buffer(std::max({bsz.buildScratchSize, tsz.buildScratchSize, tsz.updateScratchSize}) + 256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                           Mem::Device, true);
        scratch_a = (addr(scratch) + 255) & ~VkDeviceAddress(255);
        auto make_as = [&](const Buf& m, VkDeviceSize size, VkAccelerationStructureTypeKHR t) {
            auto ci = sinit<VkAccelerationStructureCreateInfoKHR>(VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR);
            ci.buffer = m.b;
            ci.size = size;
            ci.type = t;
            VkAccelerationStructureKHR as = VK_NULL_HANDLE;
            VKCHK(vk.CreateAccelerationStructureKHR(c.dev, &ci, nullptr, &as));
            return as;
        };
        blas = make_as(blas_mem, bsz.accelerationStructureSize, VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR);
        tlas = make_as(tlas_mem, tsz.accelerationStructureSize, VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR);
        for (uint32_t k = 0; k < depth; ++k) write_inst(k);
        // the ray-query pipeline and (with ray-tracing pipelines shown) the ray-tracing pipeline: TLAS + storage image
        const VkShaderStageFlags st = VK_SHADER_STAGE_COMPUTE_BIT | (trace ? VK_SHADER_STAGE_RAYGEN_BIT_KHR : 0);
        dsl_rq = c.set_layout({{0, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1, st, nullptr}, {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, st, nullptr}});
        pl_rq = c.pipe_layout({dsl_rq}, {});
        cs_rq = c.shader(smoke_split_rq_comp_spv, sizeof smoke_split_rq_comp_spv);
        p_rq = c.compute_pipe(cs_rq, pl_rq);
        set_rq = c.alloc_set(dpool, dsl_rq);
        auto wa = sinit<VkWriteDescriptorSetAccelerationStructureKHR>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR);
        wa.accelerationStructureCount = 1;
        wa.pAccelerationStructures = &tlas;
        auto w = sinit<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
        w.pNext = &wa;
        w.dstSet = set_rq;
        w.dstBinding = 0;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
        VkDescriptorImageInfo ii{VK_NULL_HANDLE, simg.v, VK_IMAGE_LAYOUT_GENERAL};
        auto w2 = sinit<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
        w2.dstSet = set_rq;
        w2.dstBinding = 1;
        w2.descriptorCount = 1;
        w2.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        w2.pImageInfo = &ii;
        const VkWriteDescriptorSet ws[2] = {w, w2};
        vk.UpdateDescriptorSets(c.dev, 2, ws, 0, nullptr);
        if (trace) {
            rgen = c.shader(smoke_split_rgen_spv, sizeof smoke_split_rgen_spv);
            rmiss = c.shader(smoke_split_rmiss_spv, sizeof smoke_split_rmiss_spv);
            rchit = c.shader(smoke_split_rchit_spv, sizeof smoke_split_rchit_spv);
            VkPipelineShaderStageCreateInfo stg[3]{};
            const VkShaderStageFlagBits sb[3] = {VK_SHADER_STAGE_RAYGEN_BIT_KHR, VK_SHADER_STAGE_MISS_BIT_KHR, VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR};
            const VkShaderModule sm[3] = {rgen, rmiss, rchit};
            VkRayTracingShaderGroupCreateInfoKHR grp[3]{};
            for (uint32_t i = 0; i < 3; ++i) {
                stg[i] = sinit<VkPipelineShaderStageCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO);
                stg[i].stage = sb[i];
                stg[i].module = sm[i];
                stg[i].pName = "main";
                grp[i] = sinit<VkRayTracingShaderGroupCreateInfoKHR>(VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR);
                grp[i].type = i == 2 ? VK_RAY_TRACING_SHADER_GROUP_TYPE_TRIANGLES_HIT_GROUP_KHR : VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR;
                grp[i].generalShader = i == 2 ? VK_SHADER_UNUSED_KHR : i;
                grp[i].closestHitShader = i == 2 ? 2u : VK_SHADER_UNUSED_KHR;
                grp[i].anyHitShader = VK_SHADER_UNUSED_KHR;
                grp[i].intersectionShader = VK_SHADER_UNUSED_KHR;
            }
            auto rci = sinit<VkRayTracingPipelineCreateInfoKHR>(VK_STRUCTURE_TYPE_RAY_TRACING_PIPELINE_CREATE_INFO_KHR);
            rci.stageCount = 3;
            rci.pStages = stg;
            rci.groupCount = 3;
            rci.pGroups = grp;
            rci.maxPipelineRayRecursionDepth = 1;
            rci.layout = pl_rq;
            VkPipeline rp = VK_NULL_HANDLE;
            VKCHK(vk.CreateRayTracingPipelinesKHR(c.dev, VK_NULL_HANDLE, VK_NULL_HANDLE, 1, &rci, nullptr, &rp));
            Ctx* cp = &c;
            p_rt = c.own(rp, [cp](VkPipeline h) { vk.DestroyPipeline(cp->dev, h, nullptr); });
            auto rtp = sinit<VkPhysicalDeviceRayTracingPipelinePropertiesKHR>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_PROPERTIES_KHR);
            auto pp2 = sinit<VkPhysicalDeviceProperties2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2);
            pp2.pNext = &rtp;
            vk.GetPhysicalDeviceProperties2(c.pd, &pp2);
            const uint32_t hs = rtp.shaderGroupHandleSize;
            auto up = [](VkDeviceSize x, VkDeviceSize a) { return a ? (x + a - 1) / a * a : x; };
            const VkDeviceSize stride = up(hs, rtp.shaderGroupHandleAlignment), region = up(stride, rtp.shaderGroupBaseAlignment);
            std::vector<uint8_t> handles(3 * hs);
            VKCHK(vk.GetRayTracingShaderGroupHandlesKHR(c.dev, p_rt, 0, 3, handles.size(), handles.data()));
            sbt = c.buffer(3 * region + rtp.shaderGroupBaseAlignment, VK_BUFFER_USAGE_SHADER_BINDING_TABLE_BIT_KHR, Mem::Upload, true);
            const VkDeviceAddress base = up(addr(sbt), rtp.shaderGroupBaseAlignment), off0 = base - addr(sbt);
            for (uint32_t i = 0; i < 3; ++i) std::memcpy(static_cast<char*>(sbt.p) + off0 + i * region, handles.data() + i * hs, hs);
            sbt.flush();
            rg_r = {base, region, region};
            ms_r = {base + region, stride, stride};
            ht_r = {base + 2 * region, stride, stride};
        }
    }
    // setup (Loading: every command buffer on both cards): the buffers' first contents, the images' layouts, the structures
    std::vector<uint32_t> host(kN);
    for (uint32_t i = 0; i < kN; ++i) host[i] = i;
    {
        VkCommandBuffer cb = c.alloc_cb(gq);
        c.begin(cb);
        vk.CmdUpdateBuffer(cb, data.b, 0, 4096, host.data());
        for (uint32_t o = 4096; o < kN * 4; o += 4096) vk.CmdUpdateBuffer(cb, data.b, o, 4096, reinterpret_cast<const uint8_t*>(host.data()) + o);
        vk.CmdFillBuffer(cb, counter.b, 0, 16, 0);
        c.transition(cb, off.i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        c.transition(cb, simg.i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
        if (hvimg) c.transition(cb, himg.i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
        if (taint) {  // round 12b: X reset, written, copied WITH WAIT (a GPU-side wait: X is marked whole at this list's End)
            vk.CmdResetQueryPool(cb, xq, 0, 2);
            vk.CmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, xq, 0);
            c.mem_barrier(cb);
            vk.CmdCopyQueryPoolResults(cb, xq, 0, 1, qres.b, 8, 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
        }
        if (accel) {
            VkAccelerationStructureBuildRangeInfoKHR r1{1, 0, 0, 0};
            const VkAccelerationStructureBuildRangeInfoKHR* pr = &r1;
            blas_gi.dstAccelerationStructure = blas;
            blas_gi.scratchData.deviceAddress = scratch_a;
            vk.CmdBuildAccelerationStructuresKHR(cb, 1, &blas_gi, &pr);
            c.mem_barrier(cb);
            tlas_gi.dstAccelerationStructure = tlas;
            tlas_gi.scratchData.deviceAddress = scratch_a;
            vk.CmdBuildAccelerationStructuresKHR(cb, 1, &tlas_gi, &pr);
        }
        c.mem_barrier(cb);
        c.end(cb);
        c.submit_wait(gq, cb, "afr_split setup");
        vk.FreeCommandBuffers(c.dev, gq.pool, 1, &cb);
    }
    struct Slot {
        Res<VkSemaphore> acquire;
        Res<VkFence> fence;
        VkCommandBuffer cb = VK_NULL_HANDLE;
        VkCommandBuffer wcb = VK_NULL_HANDLE;  // round 11 (WDB_SMOKE_SPLIT_QMIX): the whole list in front of it
        Buf rb;
        bool pending = false;
        uint32_t frame = 0;
    };
    std::vector<Slot> slots(depth);
    for (Slot& s : slots) {
        s.acquire = c.semaphore(false);
        s.fence = c.fence(false);
        s.rb = c.buffer(kN * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, Mem::Readback);
    }
    uint32_t checked = 0, bad = 0, last_checked = 0;
    auto retire = [&](Slot& s) {
        if (!s.pending) return;
        c.wait_fence(s.fence, "afr_split frame");
        VKCHK(vk.ResetFences(c.dev, 1, s.fence.ptr()));
        if (s.cb) vk.FreeCommandBuffers(c.dev, gq.pool, 1, &s.cb);
        if (s.wcb) vk.FreeCommandBuffers(c.dev, gq.pool, 1, &s.wcb);
        s.cb = s.wcb = VK_NULL_HANDLE;
        s.pending = false;
        // the readback holds the buffer after frame s.frame's pass: the host replays the passes up to it
        s.rb.invalidate();
        std::vector<uint32_t> want(kN);
        for (uint32_t i = 0; i < kN; ++i) want[i] = i;
        for (uint32_t f = 0; f <= s.frame; ++f)
            for (uint32_t i = 0; i < kN; ++i) want[i] = want[i] * 3u + (f + 1u);
        ++checked;
        last_checked = s.frame;
        if (std::memcmp(want.data(), s.rb.p, kN * 4) != 0) ++bad;
    };
    const VkPipelineStageFlags all = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    uint32_t draws = 0, dispatches = 0, traces = 0, updates = 0, queries = 0, qmix_lists = 0;
    for (uint32_t k = 0; k < nframes; ++k) {
        c.pair_frame = k;
        if ((k & 15) == 0) set_stage("%s: frame %u / %u", name, k, nframes);
        Slot& s = slots[k % depth];
        retire(s);
        s.frame = k;
        if (accel) write_inst(k);
        uint32_t idx = 0;
        const VkResult ar = vk.AcquireNextImageKHR(c.dev, sw.sc, c.op_timeout_ns, s.acquire, VK_NULL_HANDLE, &idx);
        if (ar == VK_TIMEOUT || ar == VK_NOT_READY) {
            c.poisoned = true;
            throw TimeoutError("vkAcquireNextImageKHR timed out");
        }
        if (ar != VK_SUCCESS && ar != VK_SUBOPTIMAL_KHR) throw VkError(ar, "vkAcquireNextImageKHR");
        if (qmix && k >= qmix_from) {  // round 11: the whole list (a buffer write, a WAIT copy, a reset of this frame's timestamp slots)
            s.wcb = c.alloc_cb(gq);
            VkCommandBuffer wc = s.wcb;
            c.begin(wc);
            vk.CmdBindPipeline(wc, VK_PIPELINE_BIND_POINT_COMPUTE, p_w);
            vk.CmdBindDescriptorSets(wc, VK_PIPELINE_BIND_POINT_COMPUTE, pl_w, 0, 1, &set_x, 0, nullptr);
            const uint32_t pcx[2] = {k + 7u, kN};
            vk.CmdPushConstants(wc, pl_w, VK_SHADER_STAGE_COMPUTE_BIT, 0, 8, pcx);
            vk.CmdDispatch(wc, kN / 64, 1, 1);
            c.mem_barrier(wc);
            if (taint) {  // round 12b: no GPU-side wait (the driver splits it); a timestamp into X, a reset of this frame's slots of Y
                vk.CmdResetQueryPool(wc, xq, 1, 1);
                vk.CmdWriteTimestamp(wc, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, xq, 1);
            } else if (occmix) {  // round 13: the occlusion pool's previous slot copied WITH WAIT, this frame's reset
                vk.CmdCopyQueryPoolResults(wc, occq, (k + 1) % depth, 1, qres.b, 16, 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
            } else {
                vk.CmdCopyQueryPoolResults(wc, tsq, 2 * ((k + 1) % depth), 1, qres.b, 0, 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
            }
            if (occmix) vk.CmdResetQueryPool(wc, occq, k % depth, 1);
            else vk.CmdResetQueryPool(wc, tsq, 2 * (k % depth), 2);
            c.end(wc);
            ++qmix_lists;
        }
        s.cb = c.alloc_cb(gq);
        VkCommandBuffer cb = s.cb;
        c.begin(cb);
        // 1. BOTH: the buffer-writing compute pass (round 12b, WDB_SMOKE_SPLIT_HVIMG=1: the host-visible storage image's set bound first)
        if (hvimg) vk.CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl_hv, 0, 1, &set_hv, 0, nullptr);
        vk.CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, p_w);
        vk.CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl_w, 0, 1, &set_w, 0, nullptr);
        const uint32_t pc[2] = {k + 1u, kN};
        vk.CmdPushConstants(cb, pl_w, VK_SHADER_STAGE_COMPUTE_BIT, 0, 8, pc);
        vk.CmdDispatch(cb, kN / 64, 1, 1);
        ++dispatches;
        c.mem_barrier(cb);
        // 2. OWNER points: a query-pool reset and a timestamp
        vk.CmdResetQueryPool(cb, tsq, 2 * (k % depth), 2);
        vk.CmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, tsq, 2 * (k % depth));
        if (occl) vk.CmdResetQueryPool(cb, occq, k % depth, 1);
        // 3. OWNER: image-only draws; with the query: a BOTH draw (its fragment shader counts into a storage buffer) inside it
        begin_color(cb, off.v, kOW, kOH, VK_ATTACHMENT_LOAD_OP_CLEAR, std::array<float, 4>{0, 0, 0, 1}.data(), VK_NULL_HANDLE);
        viewport(cb, kOW, kOH);
        vk.CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p_rect);
        for (uint32_t d = 0; d < 6; ++d) {
            const float rc[8] = {-1.0f + 0.3f * d, -1.0f, -0.8f + 0.3f * d, 1.0f, 0.2f * d, 0.5f, 1.0f - 0.1f * d, 1.0f};
            vk.CmdPushConstants(cb, pl_rect, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32, rc);
            vk.CmdDraw(cb, 6, 1, 0, 0);
            ++draws;
        }
        if (occl) {
            vk.CmdBeginQuery(cb, occq, k % depth, 0);
            vk.CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p_wf);
            vk.CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pl_wf, 0, 1, &set_c, 0, nullptr);
            const float rc[8] = {-0.5f, -0.5f, 0.5f, 0.5f, 1, 1, 1, 1};
            vk.CmdPushConstants(cb, pl_wf, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32, rc);
            vk.CmdDraw(cb, 6, 1, 0, 0);
            vk.CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p_rect);
            vk.CmdPushConstants(cb, pl_rect, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32, rc);
            vk.CmdDraw(cb, 6, 1, 0, 0);
            vk.CmdEndQuery(cb, occq, k % depth);
            draws += 2;
            ++queries;
        }
        vk.CmdEndRendering(cb);
        c.mem_barrier(cb);
        // 4. OWNER: the readback (host-visible destination)
        const VkBufferCopy bc{0, 0, kN * 4};
        vk.CmdCopyBuffer(cb, data.b, s.rb.b, 1, &bc);
        // 5. BOTH: the structure update; OWNER: the ray-query dispatch and the trace (image-only pipelines that read the structure)
        if (accel) {
            ins.geometry.instances.data.deviceAddress = addr(inst) + (k % depth) * sizeof(VkAccelerationStructureInstanceKHR);
            tlas_gi.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR;
            tlas_gi.srcAccelerationStructure = tlas;
            tlas_gi.dstAccelerationStructure = tlas;
            tlas_gi.scratchData.deviceAddress = scratch_a;
            VkAccelerationStructureBuildRangeInfoKHR r1{1, 0, 0, 0};
            const VkAccelerationStructureBuildRangeInfoKHR* pr = &r1;
            vk.CmdBuildAccelerationStructuresKHR(cb, 1, &tlas_gi, &pr);
            ++updates;
            c.mem_barrier(cb);
            vk.CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, p_rq);
            vk.CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl_rq, 0, 1, &set_rq, 0, nullptr);
            vk.CmdDispatch(cb, kOW / 8, kOH / 8, 1);
            ++dispatches;
            if (trace) {
                c.mem_barrier(cb);
                vk.CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, p_rt);
                vk.CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, pl_rq, 0, 1, &set_rq, 0, nullptr);
                vk.CmdTraceRaysKHR(cb, &rg_r, &ms_r, &ht_r, &cl_r, kOW, kOH, 1);
                ++traces;
            }
            c.mem_barrier(cb);
        }
        vk.CmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, tsq, 2 * (k % depth) + 1);
        // 6. the frame: clear the swapchain image and present
        const VkImage img = sw.images[idx];
        c.transition(cb, img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        const float clr[4] = {0.1f * static_cast<float>(k % 10), 0.2f, 0.3f, 1.0f};
        begin_color(cb, sw.views[idx], W, H, VK_ATTACHMENT_LOAD_OP_CLEAR, clr, VK_NULL_HANDLE);
        vk.CmdEndRendering(cb);
        c.transition(cb, img, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
        c.end(cb);
        VkSemaphore ds = sw.done[idx];
        VkSemaphore aq = s.acquire;
        auto sub = sinit<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
        sub.waitSemaphoreCount = 1;
        sub.pWaitSemaphores = &aq;
        sub.pWaitDstStageMask = &all;
        const VkCommandBuffer both[2] = {s.wcb, cb};
        sub.commandBufferCount = s.wcb ? 2u : 1u;
        sub.pCommandBuffers = s.wcb ? both : &cb;
        sub.signalSemaphoreCount = 1;
        sub.pSignalSemaphores = &ds;
        c.submit(gq, sub, s.fence);
        s.pending = true;
        VkSwapchainKHR scs = sw.sc;
        auto pi = sinit<VkPresentInfoKHR>(VK_STRUCTURE_TYPE_PRESENT_INFO_KHR);
        pi.waitSemaphoreCount = 1;
        pi.pWaitSemaphores = &ds;
        pi.swapchainCount = 1;
        pi.pSwapchains = &scs;
        pi.pImageIndices = &idx;
        VkPairTestFrameWDB fr{};
        pi.pNext = c.pair_chain(pi.pNext, &fr);
        const VkResult prs = vk.QueuePresentKHR(gq.q, &pi);
        if (prs != VK_SUCCESS && prs != VK_SUBOPTIMAL_KHR) throw VkError(prs, "vkQueuePresentKHR");
    }
    c.pair_frame = nframes;
    for (uint32_t i = 0; i < depth; ++i) retire(slots[(nframes + i) % depth]);
    if (!c.poisoned) vk.QueueWaitIdle(gq.q);
    Reporter::get().line("AFR_SPLIT frames=%u extent=%ux%u query=%d accel=%d trace=%d draws=%u dispatches=%u traces=%u updates=%u queries=%u "
                         "checked=%u bad=%u last_checked=%u qmix=%s qmix_lists=%u hvimg=%d",
                         nframes, W, H, occl ? 1 : 0, accel ? 1 : 0, trace ? 1 : 0, draws, dispatches, traces, updates, queries, checked, bad, last_checked,
                         qmix_s.c_str(), qmix_lists, hvimg ? 1 : 0);
    if (tlas) vk.DestroyAccelerationStructureKHR(c.dev, tlas, nullptr);
    if (blas) vk.DestroyAccelerationStructureKHR(c.dev, blas, nullptr);
    vk.DestroySwapchainKHR(c.dev, sw.sc, nullptr);
    if (bad) throw Fail(std::string(name) + ": " + std::to_string(bad) + " of " + std::to_string(checked) + " readbacks differ from the host's computation");
}


// ---- afr_xwait (pair mode round 8, M8-XWAIT.md: the cross-card orders the layer must keep itself under RADV_PAIR_XSYNC) --------------
// One small pattern per row of M7-STAGE0.md section 5, chosen with WDB_SMOKE_XWAIT=<case>; in each, frame k writes SHARED memory (host-visible
// buffers, a query pool, an event) and frame k + 1 (the other card under ab) reads it, ordered as one GPU needs it (same queue: submission
// order and barriers; another queue: a timeline semaphore); no binary wait on any batch (the acquire waits on a fence), so nothing but the
// layer's WDB_PAIR_XWAIT orders card B after card A once the driver's implicit wait is gone. The pair mock's WDBPAIR_XSYNC=1 checks it.
//   same     row 1 (one queue): a fill into a readback buffer H; the next frame copies H into a device-local buffer (its twin reads H too)
//   xq       rows 2 / 5 (shadow plan, WDB_PAIR_SHADOW=1): queue 1 fills H and signals T1; the next frame's queue-0 list waits T1 and copies H
//   query    row 8 + R10-F6: queue 1 resets a timestamp slot and writes it; the next frame's queue 0 copies it with VK_QUERY_RESULT_WAIT_BIT
//   loading  row 6 (pattern b, solo): queue 1 fills H once, in Loading (both cards); every frame's queue-0 list waits T1 = 1 and copies H
//   bda      row 12: a dispatch stores through a buffer device address into host-visible memory Hb (both cards: ruling 60); the next frame
//            copies Hb (no descriptor tells the layer that Hb is written)
//   event    R10-F6 (one queue): frame k sets an event E; frame k + 1 waits on it (vkCmdWaitEvents, a GPU-side wait), resets and sets it
// Every frame also clears the swapchain image and presents. Pixels and data are not checked (lavapipe runs everything in order: the mock
// checks the layer's orders). Prints AFR_XWAIT case= frames= submits= reads= writes=.
void sc_afr_xwait(Ctx& c) {
    const char* name = "afr_xwait";
    if (!c.opt.windowed) throw Skip("windowed only (run with --windowed)");
    if (!c.caps.timeline || !c.caps.sync2 || !c.caps.dynrender) throw Skip("needs timeline semaphores, vkQueueSubmit2 and dynamic rendering");
    const char* cv = std::getenv("WDB_SMOKE_XWAIT");
    const std::string cs = cv && *cv ? cv : "same";
    if (cs != "same" && cs != "xq" && cs != "query" && cs != "loading" && cs != "bda" && cs != "event")
        throw Fail(std::string(name) + ": WDB_SMOKE_XWAIT must be same, xq, query, loading, bda or event");
    const bool q1 = cs == "xq" || cs == "query" || cs == "loading";
    if (q1 && (c.queues.size() < 2 || !(c.Q(1).flags & VK_QUEUE_COMPUTE_BIT))) throw Skip("needs a second queue");
    if (cs == "bda" && !c.caps.bda) throw Skip("needs bufferDeviceAddress");
    if (cs == "query" && !c.Q(1).ts_bits) throw Skip("the second queue has no timestamps");
    c.pair_frame = 0;
    c.pair_frames = true;
    const QueueRef& gq = c.Q(0);
    const uint32_t nframes = c.opt.frames, depth = 2;
    set_stage("%s: setup (%s)", name, cs.c_str());
    GlSwap sw;
    make_swap(c, sw);
    const uint32_t W = sw.ext.width, H = sw.ext.height;
    c.report_extent(name, sw.ext);
    // H: two readback buffers (xq: frame k writes H[k % 2]: a card never overwrites what the other card's previous frame read, M8-XWAIT.md 4)
    Buf hb[2] = {c.buffer(4096, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, Mem::Readback),
                 c.buffer(4096, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, Mem::Readback)};
    Buf dbuf = c.buffer(4096, VK_BUFFER_USAGE_TRANSFER_DST_BIT, Mem::Device);
    Buf hres = c.buffer(64, VK_BUFFER_USAGE_TRANSFER_DST_BIT, Mem::Readback);
    Buf bsrc, bdst;
    Res<VkDescriptorSetLayout> dsl;
    Res<VkPipelineLayout> pl;
    Res<VkShaderModule> sm;
    Res<VkPipeline> pipe;
    if (cs == "bda") {
        bsrc = c.buffer(256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, Mem::Device, true);
        bdst = c.buffer(256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, Mem::Upload, true);
        VkPushConstantRange pr{VK_SHADER_STAGE_COMPUTE_BIT, 0, 32};
        pl = c.pipe_layout({}, {pr});
        sm = c.shader(spv_bda().data, spv_bda().bytes);
        pipe = c.compute_pipe(sm, pl);
    }
    Res<VkQueryPool> qp;
    if (cs == "query") qp = c.query_pool(VK_QUERY_TYPE_TIMESTAMP, 2);
    VkEvent ev = VK_NULL_HANDLE;
    if (cs == "event") {
        auto ei = sinit<VkEventCreateInfo>(VK_STRUCTURE_TYPE_EVENT_CREATE_INFO);
        VKCHK(vk.CreateEvent(c.dev, &ei, nullptr, &ev));
    }
    auto t1 = c.semaphore(true, 0), t0 = c.semaphore(true, 0);
    Res<VkCommandPool> p1;
    if (q1) p1 = c.cmd_pool(c.Q(1).family);
    auto sinfo = [](VkSemaphore s, uint64_t v) {
        auto i = sinit<VkSemaphoreSubmitInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO);
        i.semaphore = s;
        i.value = v;
        i.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        return i;
    };
    uint64_t submits = 0, reads = 0, writes = 0;
    // one vkQueueSubmit2 of one batch with the program's statement for the mock
    auto submit1 = [&](VkQueue q, VkCommandBuffer cb, std::vector<VkSemaphoreSubmitInfo> w, std::vector<VkSemaphoreSubmitInfo> sg, VkFence f) {
        auto si = sinit<VkSubmitInfo2>(VK_STRUCTURE_TYPE_SUBMIT_INFO_2);
        VkCommandBufferSubmitInfo ci = sinit<VkCommandBufferSubmitInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO);
        ci.commandBuffer = cb;
        si.commandBufferInfoCount = cb ? 1u : 0u;
        si.pCommandBufferInfos = &ci;
        si.waitSemaphoreInfoCount = static_cast<uint32_t>(w.size());
        si.pWaitSemaphoreInfos = w.data();
        si.signalSemaphoreInfoCount = static_cast<uint32_t>(sg.size());
        si.pSignalSemaphoreInfos = sg.data();
        VkPairTestFrameWDB fr{};
        std::vector<VkSemaphore> sems;
        std::vector<uint64_t> vals;
        si.pNext = c.pair_chain_batch2(si, &fr, c.pair_frame, sems, vals);
        VKCHK(vk.QueueSubmit2(q, 1, &si, f));
        ++submits;
    };
    struct Slot {
        Res<VkFence> fence;
        std::vector<std::pair<VkCommandPool, VkCommandBuffer>> cbs;
        bool pending = false;
    };
    std::vector<Slot> slots(depth);
    for (Slot& s : slots) s.fence = c.fence(false);
    auto retire = [&](Slot& s) {
        if (!s.pending) return;
        c.wait_fence(s.fence, "afr_xwait frame");
        VKCHK(vk.ResetFences(c.dev, 1, s.fence.ptr()));
        for (auto& [pool, cb] : s.cbs) vk.FreeCommandBuffers(c.dev, pool, 1, &cb);
        s.cbs.clear();
        s.pending = false;
    };
    auto acq_fence = c.fence(false);
    auto copy_h = [&](VkCommandBuffer cb, uint32_t j) {  // a read of H[j] (into device-local memory: twin-class work)
        c.mem_barrier(cb);
        VkBufferCopy r{0, 0, 256};
        vk.CmdCopyBuffer(cb, hb[j].b, dbuf.b, 1, &r);
        c.mem_barrier(cb);
        ++reads;
    };
    auto fill_h = [&](VkCommandBuffer cb, uint32_t j, uint32_t v) {
        c.mem_barrier(cb);
        vk.CmdFillBuffer(cb, hb[j].b, 0, 256, v);
        c.mem_barrier(cb);
        ++writes;
    };
    uint64_t tv = 0;  // T1's last signalled value
    // Loading (row 6): queue 1 writes H once on both cards
    VkCommandBuffer load_cb = VK_NULL_HANDLE;
    if (cs == "loading") {  // (no processor wait for it: that would order everything after it)
        load_cb = c.alloc_cb(p1);
        c.begin(load_cb);
        fill_h(load_cb, 0, 0x10ad);
        c.end(load_cb);
        submit1(c.Q(1).q, load_cb, {}, {sinfo(t1, ++tv)}, VK_NULL_HANDLE);
    }
    for (uint32_t k = 0; k < nframes; ++k) {
        c.pair_frame = k;
        if ((k & 15) == 0) set_stage("%s: frame %u / %u", name, k, nframes);
        Slot& s = slots[k % depth];
        retire(s);
        auto cb_on = [&](VkCommandPool pool) {
            VkCommandBuffer cb = c.alloc_cb(pool);
            c.begin(cb);
            s.cbs.push_back({pool, cb});
            return cb;
        };
        // 1. the case's work
        if (cs == "same" || cs == "bda" || cs == "event") {
            VkCommandBuffer cb = cb_on(gq.pool);
            if (cs == "same") {
                if (k) copy_h(cb, 0);
                fill_h(cb, 0, k + 1);
            } else if (cs == "bda") {
                if (k) {
                    c.mem_barrier(cb);
                    VkBufferCopy r{0, 0, 256};
                    vk.CmdCopyBuffer(cb, bdst.b, dbuf.b, 1, &r);
                    ++reads;
                }
                c.mem_barrier(cb);
                vk.CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
                struct {
                    uint64_t src, dst, table;
                    uint32_t n, mode;
                } pc{bsrc.addr, bdst.addr, 0, 64, 0};
                vk.CmdPushConstants(cb, pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
                vk.CmdDispatch(cb, 1, 1, 1);
                c.mem_barrier(cb);
                ++writes;
            } else {
                if (k >= 2) {
                    vk.CmdWaitEvents(cb, 1, &ev, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, nullptr, 0, nullptr, 0, nullptr);
                    vk.CmdResetEvent(cb, ev, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
                    ++reads;
                }
                if (k >= 1) {
                    vk.CmdSetEvent(cb, ev, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
                    ++writes;
                }
                c.mem_barrier(cb);
            }
            c.end(cb);
            submit1(gq.q, cb, {}, {}, VK_NULL_HANDLE);
        } else {
            // queue 0 reads what queue 1 wrote in the previous frame (or in Loading), after a GPU wait on T1
            VkCommandBuffer cb = cb_on(gq.pool);
            const bool rd = tv > 0;
            if (rd) {
                if (cs == "query") {
                    c.mem_barrier(cb);
                    vk.CmdCopyQueryPoolResults(cb, qp, (k + 1) % 2, 1, hres.b, 0, 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
                    c.mem_barrier(cb);
                    ++reads;
                } else {
                    copy_h(cb, cs == "loading" ? 0u : (k + 1) % 2);
                }
            } else {
                c.mem_barrier(cb);
            }
            c.end(cb);
            std::vector<VkSemaphoreSubmitInfo> w;
            if (rd) w.push_back(sinfo(t1, tv));
            submit1(gq.q, cb, w, {sinfo(t0, k + 1)}, VK_NULL_HANDLE);
            if (cs != "loading") {  // queue 1 writes for the next frame (this frame's card), after this frame's read (T0)
                VkCommandBuffer cq = cb_on(p1);
                if (cs == "query") {
                    vk.CmdResetQueryPool(cq, qp, k % 2, 1);
                    vk.CmdWriteTimestamp(cq, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qp, k % 2);
                    ++writes;
                } else {
                    fill_h(cq, k % 2, k + 1);
                }
                c.end(cq);
                submit1(c.Q(1).q, cq, {sinfo(t0, k + 1)}, {sinfo(t1, ++tv)}, VK_NULL_HANDLE);
            }
        }
        // 2. the frame: acquire (a fence: no binary wait on any batch), clear, present
        uint32_t idx = 0;
        const VkResult ar = vk.AcquireNextImageKHR(c.dev, sw.sc, c.op_timeout_ns, VK_NULL_HANDLE, acq_fence, &idx);
        if (ar == VK_TIMEOUT || ar == VK_NOT_READY) {
            c.poisoned = true;
            throw TimeoutError("vkAcquireNextImageKHR timed out");
        }
        if (ar != VK_SUCCESS && ar != VK_SUBOPTIMAL_KHR) throw VkError(ar, "vkAcquireNextImageKHR");
        c.wait_fence(acq_fence, "afr_xwait acquire");
        VKCHK(vk.ResetFences(c.dev, 1, acq_fence.ptr()));
        VkCommandBuffer pcb = cb_on(gq.pool);
        const VkImage img = sw.images[idx];
        c.transition(pcb, img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        const float clr[4] = {0.1f * static_cast<float>(k % 10), 0.2f, 0.3f, 1.0f};
        begin_color(pcb, sw.views[idx], W, H, VK_ATTACHMENT_LOAD_OP_CLEAR, clr, VK_NULL_HANDLE);
        vk.CmdEndRendering(pcb);
        c.transition(pcb, img, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
        c.end(pcb);
        auto ds = sinit<VkSemaphoreSubmitInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO);
        ds.semaphore = sw.done[idx];
        ds.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        submit1(gq.q, pcb, {}, {ds}, s.fence);
        s.pending = true;
        VkSwapchainKHR scs = sw.sc;
        VkSemaphore dsem = sw.done[idx];
        auto pi = sinit<VkPresentInfoKHR>(VK_STRUCTURE_TYPE_PRESENT_INFO_KHR);
        pi.waitSemaphoreCount = 1;
        pi.pWaitSemaphores = &dsem;
        pi.swapchainCount = 1;
        pi.pSwapchains = &scs;
        pi.pImageIndices = &idx;
        VkPairTestFrameWDB fr{};
        pi.pNext = c.pair_chain(pi.pNext, &fr);
        const VkResult prs = vk.QueuePresentKHR(gq.q, &pi);
        if (prs != VK_SUCCESS && prs != VK_SUBOPTIMAL_KHR) throw VkError(prs, "vkQueuePresentKHR");
    }
    c.pair_frame = nframes;
    for (uint32_t i = 0; i < depth; ++i) retire(slots[(nframes + i) % depth]);
    if (!c.poisoned) {
        if (q1) vk.QueueWaitIdle(c.Q(1).q);
        vk.QueueWaitIdle(gq.q);
    }
    if (ev) vk.DestroyEvent(c.dev, ev, nullptr);
    if (load_cb) vk.FreeCommandBuffers(c.dev, p1, 1, &load_cb);
    vk.DestroySwapchainKHR(c.dev, sw.sc, nullptr);
    Reporter::get().line("AFR_XWAIT case=%s frames=%u submits=%llu reads=%llu writes=%llu", cs.c_str(), nframes,
                         static_cast<unsigned long long>(submits), static_cast<unsigned long long>(reads), static_cast<unsigned long long>(writes));
}

// ---- afr_descbuf (pair mode round 12, M11-EXTENSIONS.md: VK_EXT_descriptor_buffer) ------------------------------------------------
// One list per frame binds a descriptor buffer (host-visible, written by the processor through vkGetDescriptorEXT) holding ONE storage-buffer
// descriptor of a buffer S, and dispatches smoke_split_w.comp (x[i] = x[i] * 3 + seed, a buffer-writing pipeline) through it; no descriptor
// set exists, so vkUpdateDescriptorSets never tells the layer which buffer the dispatch writes. WDB_SMOKE_DESCBUF=hv: S is host-visible (a
// shader store into shared memory: the layer must treat the list as a side effect, M1R-11); dev: S is device-local (a buffer the GPU keeps:
// ruling 60, both cards). Frame 0 (Loading) also zeroes S. Every frame then clears the swapchain image and presents. Self-checking: S[0]
// after the run equals the fold of every frame's dispatch (lavapipe runs each dispatch once, whatever the tags). Needs WDB_SMOKE_DESCBUF
// (the device then enables VK_EXT_descriptor_buffer when it lists it; under the pair layer only with WDB_PAIR_SHOW=descriptor_buffer: Skip
// otherwise). Prints AFR_DESCBUF case= frames= dispatches= value= expected= ok=.
// Round 12b (REVIEW-L11 L11-7): WDB_SMOKE_DESCBUF=split: as dev, and the same list then draws six rectangles into an offscreen image
// with an IMAGE-ONLY graphics pipeline created for descriptor buffers (smoke_rect: OWNER class) while the descriptor buffer stays bound:
// a list with BOTH-class work (the dispatch) and OWNER-class work under descriptor buffers, which the driver splits (WDB_PAIR_SPLIT=1).
void sc_afr_descbuf(Ctx& c) {
    const char* name = "afr_descbuf";
    if (!c.opt.windowed) throw Skip("windowed only (run with --windowed)");
    const char* cv = std::getenv("WDB_SMOKE_DESCBUF");
    const std::string cs = cv && *cv ? cv : "";
    if (cs != "hv" && cs != "dev" && cs != "split") throw Fail(std::string(name) + ": WDB_SMOKE_DESCBUF must be hv, dev or split");
    const bool dsplit = cs == "split";  // round 12b (L11-7): device-local S plus OWNER-class draws in the same list
    if (!c.caps.descbuf) throw Skip("VK_EXT_descriptor_buffer not offered (under the pair layer: WDB_PAIR_SHOW=descriptor_buffer)");
    if (!c.caps.timeline || !c.caps.sync2 || !c.caps.dynrender) throw Skip("needs timeline semaphores, vkQueueSubmit2 and dynamic rendering");
    auto gdpa = [&](const char* n) {
        PFN_vkVoidFunction f = vk.GetDeviceProcAddr(c.dev, n);
        if (!f) throw Fail(std::string(name) + ": no " + n);
        return f;
    };
    auto pLayoutSize = reinterpret_cast<PFN_vkGetDescriptorSetLayoutSizeEXT>(gdpa("vkGetDescriptorSetLayoutSizeEXT"));
    auto pBindingOffset = reinterpret_cast<PFN_vkGetDescriptorSetLayoutBindingOffsetEXT>(gdpa("vkGetDescriptorSetLayoutBindingOffsetEXT"));
    auto pGetDescriptor = reinterpret_cast<PFN_vkGetDescriptorEXT>(gdpa("vkGetDescriptorEXT"));
    auto pBindBuffers = reinterpret_cast<PFN_vkCmdBindDescriptorBuffersEXT>(gdpa("vkCmdBindDescriptorBuffersEXT"));
    auto pSetOffsets = reinterpret_cast<PFN_vkCmdSetDescriptorBufferOffsetsEXT>(gdpa("vkCmdSetDescriptorBufferOffsetsEXT"));
    auto dbp = sinit<VkPhysicalDeviceDescriptorBufferPropertiesEXT>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_PROPERTIES_EXT);
    auto p2 = sinit<VkPhysicalDeviceProperties2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2);
    p2.pNext = &dbp;
    vk.GetPhysicalDeviceProperties2(c.pd, &p2);
    c.pair_frame = 0;
    c.pair_frames = true;
    const QueueRef& gq = c.Q(0);
    const uint32_t nframes = c.opt.frames, depth = 2, n = 64;
    set_stage("%s: setup (%s)", name, cs.c_str());
    GlSwap sw;
    make_swap(c, sw);
    const uint32_t W = sw.ext.width, H = sw.ext.height;
    c.report_extent(name, sw.ext);
    // the set layout and pipeline for descriptor buffers; the descriptor written once by the processor
    Res<VkDescriptorSetLayout> dsl = c.set_layout({{0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}},
                                                  VK_DESCRIPTOR_SET_LAYOUT_CREATE_DESCRIPTOR_BUFFER_BIT_EXT);
    VkPushConstantRange pr{VK_SHADER_STAGE_COMPUTE_BIT, 0, 8};
    Res<VkPipelineLayout> pl = c.pipe_layout({dsl}, {pr});
    Res<VkShaderModule> sm = c.shader(smoke_split_w_comp_spv, sizeof smoke_split_w_comp_spv);
    VkPipeline pipe_h = VK_NULL_HANDLE;
    {
        auto ci = sinit<VkComputePipelineCreateInfo>(VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO);
        ci.flags = VK_PIPELINE_CREATE_DESCRIPTOR_BUFFER_BIT_EXT;
        ci.stage = sinit<VkPipelineShaderStageCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO);
        ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        ci.stage.module = sm;
        ci.stage.pName = "main";
        ci.layout = pl;
        VKCHK(vk.CreateComputePipelines(c.dev, VK_NULL_HANDLE, 1, &ci, nullptr, &pipe_h));
    }
    Res<VkPipeline> pipe = c.own(pipe_h, [&c](VkPipeline h) { vk.DestroyPipeline(c.dev, h, nullptr); });
    // round 12b (split): the image-only pipeline, created for descriptor buffers (it uses none), and its offscreen target
    constexpr uint32_t kOW = 64, kOH = 64;
    Img off;
    Res<VkPipelineLayout> pl_rect;
    Res<VkShaderModule> vs_r, fs_r;
    Res<VkPipeline> p_rect;
    if (dsplit) {
        off = c.image2d(kOW, kOH, kOff, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
        pl_rect = c.pipe_layout({}, {{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32}});
        vs_r = c.shader(smoke_rect_vert_spv, sizeof smoke_rect_vert_spv);
        fs_r = c.shader(smoke_rect_frag_spv, sizeof smoke_rect_frag_spv);
        p_rect = make_pipe(c, vs_r, fs_r, pl_rect, kOff, VK_FORMAT_UNDEFINED, false, VK_COMPARE_OP_ALWAYS, VK_PIPELINE_CREATE_DESCRIPTOR_BUFFER_BIT_EXT);
    }
    uint64_t draws = 0;
    VkDeviceSize lsize = 0, boff = 0;
    pLayoutSize(c.dev, dsl, &lsize);
    pBindingOffset(c.dev, dsl, 0, &boff);
    const VkDeviceSize dbsize = std::max<VkDeviceSize>(256, (lsize + 255) & ~VkDeviceSize(255));
    Buf db = c.buffer(dbsize, VK_BUFFER_USAGE_RESOURCE_DESCRIPTOR_BUFFER_BIT_EXT, Mem::Upload, true);
    Buf sbuf = c.buffer(4 * n, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                        cs == "hv" ? Mem::Upload : Mem::Device, true);
    Buf rb = c.buffer(4 * n, VK_BUFFER_USAGE_TRANSFER_DST_BIT, Mem::Readback);  // (split: as dev)
    if (!db.p) throw Fail(std::string(name) + ": the descriptor buffer is not mapped");
    {
        VkDescriptorAddressInfoEXT ai = sinit<VkDescriptorAddressInfoEXT>(VK_STRUCTURE_TYPE_DESCRIPTOR_ADDRESS_INFO_EXT);
        ai.address = sbuf.addr;
        ai.range = 4 * n;
        auto gi = sinit<VkDescriptorGetInfoEXT>(VK_STRUCTURE_TYPE_DESCRIPTOR_GET_INFO_EXT);
        gi.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        gi.data.pStorageBuffer = &ai;
        std::memset(db.p, 0, static_cast<size_t>(dbsize));
        pGetDescriptor(c.dev, &gi, dbp.storageBufferDescriptorSize, static_cast<char*>(db.p) + boff);
        db.flush();
    }
    if (cs == "hv") {
        std::memset(sbuf.p, 0, 4 * n);
        sbuf.flush();
    }
    auto submit1 = [&](VkCommandBuffer cb, std::vector<VkSemaphoreSubmitInfo> sg, VkFence f) {
        auto si = sinit<VkSubmitInfo2>(VK_STRUCTURE_TYPE_SUBMIT_INFO_2);
        VkCommandBufferSubmitInfo ci = sinit<VkCommandBufferSubmitInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO);
        ci.commandBuffer = cb;
        si.commandBufferInfoCount = 1;
        si.pCommandBufferInfos = &ci;
        si.signalSemaphoreInfoCount = static_cast<uint32_t>(sg.size());
        si.pSignalSemaphoreInfos = sg.data();
        VkPairTestFrameWDB fr{};
        std::vector<VkSemaphore> sems;
        std::vector<uint64_t> vals;
        si.pNext = c.pair_chain_batch2(si, &fr, c.pair_frame, sems, vals);
        VKCHK(vk.QueueSubmit2(gq.q, 1, &si, f));
    };
    struct Slot {
        Res<VkFence> fence;
        std::vector<VkCommandBuffer> cbs;
        bool pending = false;
    };
    std::vector<Slot> slots(depth);
    for (Slot& s : slots) s.fence = c.fence(false);
    auto retire = [&](Slot& s) {
        if (!s.pending) return;
        c.wait_fence(s.fence, "afr_descbuf frame");
        VKCHK(vk.ResetFences(c.dev, 1, s.fence.ptr()));
        for (VkCommandBuffer cb : s.cbs) vk.FreeCommandBuffers(c.dev, gq.pool, 1, &cb);
        s.cbs.clear();
        s.pending = false;
    };
    auto acq_fence = c.fence(false);
    uint32_t expected = 0;
    uint64_t dispatches = 0;
    for (uint32_t k = 0; k < nframes; ++k) {
        c.pair_frame = k;
        if ((k & 15) == 0) set_stage("%s: frame %u / %u", name, k, nframes);
        Slot& s = slots[k % depth];
        retire(s);
        auto cb_new = [&]() {
            VkCommandBuffer cb = c.alloc_cb(gq.pool);
            c.begin(cb);
            s.cbs.push_back(cb);
            return cb;
        };
        // 1. the dispatch through the descriptor buffer
        VkCommandBuffer cb = cb_new();
        if (k == 0 && cs != "hv") vk.CmdFillBuffer(cb, sbuf.b, 0, 4 * n, 0);
        if (k == 0 && dsplit) c.transition(cb, off.i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        c.mem_barrier(cb);
        auto bi = sinit<VkDescriptorBufferBindingInfoEXT>(VK_STRUCTURE_TYPE_DESCRIPTOR_BUFFER_BINDING_INFO_EXT);
        bi.address = db.addr;
        bi.usage = VK_BUFFER_USAGE_RESOURCE_DESCRIPTOR_BUFFER_BIT_EXT;
        pBindBuffers(cb, 1, &bi);
        const uint32_t idx0 = 0;
        const VkDeviceSize off0 = 0;
        pSetOffsets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &idx0, &off0);
        vk.CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
        const uint32_t pc[2] = {k + 1, n};
        vk.CmdPushConstants(cb, pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, pc);
        vk.CmdDispatch(cb, 1, 1, 1);
        c.mem_barrier(cb);
        if (dsplit) {  // round 12b (L11-7): OWNER-class draws under the bound descriptor buffer
            begin_color(cb, off.v, kOW, kOH, VK_ATTACHMENT_LOAD_OP_CLEAR, std::array<float, 4>{0, 0, 0, 1}.data(), VK_NULL_HANDLE);
            viewport(cb, kOW, kOH);
            vk.CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p_rect);
            for (uint32_t d = 0; d < 6; ++d) {
                const float rc[8] = {-1.0f + 0.3f * d, -1.0f, -0.8f + 0.3f * d, 1.0f, 0.2f * d, 0.5f, 1.0f - 0.1f * d, 1.0f};
                vk.CmdPushConstants(cb, pl_rect, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32, rc);
                vk.CmdDraw(cb, 6, 1, 0, 0);
                ++draws;
            }
            vk.CmdEndRendering(cb);
            c.mem_barrier(cb);
        }
        c.end(cb);
        submit1(cb, {}, VK_NULL_HANDLE);
        expected = expected * 3u + (k + 1);
        ++dispatches;
        // 2. the frame: acquire (a fence), clear, present
        uint32_t idx = 0;
        const VkResult ar = vk.AcquireNextImageKHR(c.dev, sw.sc, c.op_timeout_ns, VK_NULL_HANDLE, acq_fence, &idx);
        if (ar == VK_TIMEOUT || ar == VK_NOT_READY) {
            c.poisoned = true;
            throw TimeoutError("vkAcquireNextImageKHR timed out");
        }
        if (ar != VK_SUCCESS && ar != VK_SUBOPTIMAL_KHR) throw VkError(ar, "vkAcquireNextImageKHR");
        c.wait_fence(acq_fence, "afr_descbuf acquire");
        VKCHK(vk.ResetFences(c.dev, 1, acq_fence.ptr()));
        VkCommandBuffer pcb = cb_new();
        const VkImage img = sw.images[idx];
        c.transition(pcb, img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        const float clr[4] = {0.3f, 0.1f * static_cast<float>(k % 10), 0.2f, 1.0f};
        begin_color(pcb, sw.views[idx], W, H, VK_ATTACHMENT_LOAD_OP_CLEAR, clr, VK_NULL_HANDLE);
        vk.CmdEndRendering(pcb);
        c.transition(pcb, img, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
        c.end(pcb);
        auto ds = sinit<VkSemaphoreSubmitInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO);
        ds.semaphore = sw.done[idx];
        ds.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        submit1(pcb, {ds}, s.fence);
        s.pending = true;
        VkSwapchainKHR scs = sw.sc;
        VkSemaphore dsem = sw.done[idx];
        auto pi = sinit<VkPresentInfoKHR>(VK_STRUCTURE_TYPE_PRESENT_INFO_KHR);
        pi.waitSemaphoreCount = 1;
        pi.pWaitSemaphores = &dsem;
        pi.swapchainCount = 1;
        pi.pSwapchains = &scs;
        pi.pImageIndices = &idx;
        VkPairTestFrameWDB fr{};
        pi.pNext = c.pair_chain(pi.pNext, &fr);
        const VkResult prs = vk.QueuePresentKHR(gq.q, &pi);
        if (prs != VK_SUCCESS && prs != VK_SUBOPTIMAL_KHR) throw VkError(prs, "vkQueuePresentKHR");
    }
    c.pair_frame = nframes;
    for (uint32_t i = 0; i < depth; ++i) retire(slots[(nframes + i) % depth]);
    uint32_t value = 0;
    if (!c.poisoned) {
        vk.QueueWaitIdle(gq.q);
        if (cs == "hv") {
            sbuf.invalidate();
            value = sbuf.u32()[0];
        } else {  // a readback after the run (one more list, after the frames)
            VkCommandBuffer cb = c.alloc_cb(gq.pool);
            c.begin(cb);
            c.mem_barrier(cb);
            VkBufferCopy r{0, 0, 4 * n};
            vk.CmdCopyBuffer(cb, sbuf.b, rb.b, 1, &r);
            c.mem_barrier(cb);
            c.end(cb);
            auto f = c.fence(false);
            submit1(cb, {}, f);
            c.wait_fence(f, "afr_descbuf readback");
            vk.FreeCommandBuffers(c.dev, gq.pool, 1, &cb);
            rb.invalidate();
            value = rb.u32()[0];
        }
    }
    vk.DestroySwapchainKHR(c.dev, sw.sc, nullptr);
    Reporter::get().line("AFR_DESCBUF case=%s frames=%u dispatches=%llu value=%u expected=%u ok=%d draws=%llu", cs.c_str(), nframes,
                         static_cast<unsigned long long>(dispatches), value, expected, value == expected ? 1 : 0, static_cast<unsigned long long>(draws));
    if (value != expected) throw Fail(std::string(name) + ": S[0] after the run is not the fold of the frames' dispatches");
}

}  // namespace smoke
