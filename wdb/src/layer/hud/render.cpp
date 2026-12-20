// WDB HUD-2: the drawn overlay (docs/HUD.md "Drawing").
//
// Where: below recon and below the mirror, at the real present of device A. A non-mirror device gets a HUD front table
// (DeviceData::fwd, a copy of the next layer's table with vkCreateSwapchainKHR / vkDestroySwapchainKHR /
// vkQueuePresentKHR replaced), so recon forwards into the HUD; with recon off the layer's GDPA returns the HUD's entry
// points. A mirror device keeps its fwd: the mirror's swapchain and present commands (sync.cpp) call out to the HUD on
// A's real handles. Everything the HUD makes lives on A only, through the next layer's table: never a wrapped handle,
// never a B call.
//
// Per swapchain image, made at swapchain creation on the application's thread: a view, a framebuffer, a command buffer
// (render pass with loadOp LOAD in PRESENT_SRC, render area = the panel, push constants, vkCmdDrawIndirect from the
// image's slice; re-recorded on the present path only when the panel's rectangle changes), a fence (created signalled),
// a binary semaphore, and a 16 KiB slice of one persistently mapped HOST_VISIBLE | HOST_COHERENT buffer. Per swapchain
// also a barrier command buffer for presents without wait semaphores. The render pass and pipeline are cached per
// device and format.
//
// The present path (invariant H4: no blocking, allocation, formatting or I/O once warm, and no lock shared with the
// sampler; one-time lines aside): the swapchain is looked up in an immutable table behind an atomic pointer; the
// image's fence is polled (not signalled: no overlay this frame); the slice gets the published batch when it is newer
// (seqlock; a torn copy draws nothing); a hidden or empty panel submits nothing; otherwise one vkQueueSubmit on the
// application's present queue waits for the application's semaphores and signals the image's semaphore, which the
// present then waits for instead. The VkResult the application sees is the present's own (invariant H5); a failed
// submit presents the original and disables the HUD.
#include <time.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <deque>
#include <mutex>
#include <vector>

#include "common/log.h"
#include "common/sigdefer.h"
#include "generated/enum_strings.h"
#include "layer/guard.h"
#include "layer/umutex.h"
#include "layer/hud/color.h"
#include "layer/hud/hud.h"
#include "layer/hud/internal.h"
#include "layer/hud/layout.h"
#include "layer/hud/seqlock.h"
#include "layer/hud/shaders/hud.frag.spv.h"
#include "layer/hud/shaders/hud.vert.spv.h"

namespace wdb::hud {
namespace {

using detail::kRing;

constexpr uint32_t kMaxPresentSwapchains = 8;  // more in one present: no overlay
constexpr uint32_t kMaxWaits = 32;             // application wait semaphores the HUD's submit can take over
constexpr size_t kGraveyardMax = 64;
constexpr size_t kMaxDead = 8;  // semaphores one swapchain may replace after failed presents before its overlay is turned off
constexpr uint64_t kDestroyWaitNs = 2000ull * 1000 * 1000;

uint64_t now_ns() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}
unsigned long long h64(uint64_t v) { return static_cast<unsigned long long>(v); }
template <class H>
unsigned long long hbits(H h) {
    return h64(reinterpret_cast<uint64_t>(h));
}
const char* res_name(VkResult r) {
    const char* n = gen::enum_name_VkResult(static_cast<int64_t>(r));
    return n ? n : "?";
}

struct Pipe {
    VkFormat format;
    VkRenderPass rp;
    VkPipeline pipe;
    VkExtent2D gran;  // render-area granularity
};

struct PushConstants {
    Rgba pal[kPaletteSize];
    float inv2[2];
};
static_assert(sizeof(PushConstants) == 120, "push constants: palette + 2 / extent");

struct Img {
    VkImageView view = VK_NULL_HANDLE;
    VkFramebuffer fb = VK_NULL_HANDLE;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkSemaphore sem = VK_NULL_HANDLE;
    uint8_t* slice = nullptr;
    VkDeviceSize off = 0;      // the slice's offset in the buffer
    VkRect2D area{};           // the render area cb is recorded with
    VkRect2D want{};           // the panel's render area for the batch in the slice
    uint64_t gen = 0;          // the batch generation in the slice (0 = none)
    uint32_t count = 0;        // its glyphs
    bool fence_orphan = false; // reset but never submitted (the submit failed): never waited for
};

struct HudSc {
    VkSwapchainKHR sc = VK_NULL_HANDLE;
    bool hud = false;               // has an overlay (set at creation)
    std::atomic<bool> off{false};   // overlay turned off since (present path: semaphore replacement or re-record failed)
    const char* skip = "off";       // why not
    bool warned = false;            // the HUD-less WARN was written (present thread)
    uint32_t family = 0;
    VkExtent2D ext{};
    VkRenderPass rp = VK_NULL_HANDLE;  // h.pipes' (the device's cache owns them)
    VkPipeline pipe = VK_NULL_HANDLE;
    VkExtent2D gran{1, 1};
    PushConstants pc{};
    VkCommandPool pool = VK_NULL_HANDLE;
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkCommandBuffer barrier_cb = VK_NULL_HANDLE;  // before the overlay when the present has no wait semaphores
    std::vector<Img> img;
    std::vector<VkSemaphore> dead;  // replaced after failed presents (capacity kMaxDead, reserved): to the graveyard at destroy
};

// The present path's view of the device's swapchains: immutable once published (h.table). Lookups compare handles
// only; the HudSc of a swapchain being presented cannot be destroyed meanwhile (the application synchronises a
// swapchain's present and destroy).
struct ScEntry {
    VkSwapchainKHR sc;
    HudSc* s;
};
struct ScTable {
    std::vector<ScEntry> e;
};

// Thread-local storage for the present info handed down (H4: no allocation on the present path), and what it drew
// into, for after_present.
struct TlsPresent {
    VkPresentInfoKHR pi;
    VkSemaphore sem;
    VkPipelineStageFlags stages[kMaxWaits];
    HudSc* s;
    uint32_t idx;
};
thread_local TlsPresent t_present;

// The AFR frame-owner ring (note_frame_owner; the sampler reads it through owner_snapshot): layout::owner_entry values.
// Process-wide, like afr::stats(). Zero-initialised: lap 0 owner A, which strip_from_ring only trusts for an index the
// counter has passed.
std::atomic<uint16_t> g_owner[layout::kOwnerRing];
std::atomic<uint64_t> g_owner_i{0};
static_assert(kFrameOwnerA == layout::kOwnerA && kFrameOwnerB == layout::kOwnerB && kFrameOwnerForcedA == layout::kOwnerForcedA,
              "hud.h frame owners are layout.h's");

std::atomic<bool> g_told_unknown_cs{false};

}  // namespace

struct HudDev {
    DeviceData* d = nullptr;
    const VkuInstanceDispatchTable* itab = nullptr;  // the next layer's instance table: A's real properties
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    bool front_installed = false;
    VkuDeviceDispatchTable front{};                   // non-mirror: what DeviceData::fwd points at
    std::vector<std::pair<VkQueue, uint32_t>> queues;  // non-mirror: queue -> family (built at creation, read-only after)
    std::vector<uint32_t> families;                   // the families the device was created with
    std::vector<VkQueueFamilyProperties> fam_props;

    wdb::UMutex mu;  // swapchain create / destroy (never the present path or the sampler): everything below to `retired`
    std::vector<HudSc*> scs;  // owned
    VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;
    VkPipelineLayout pl = VK_NULL_HANDLE;
    std::vector<Pipe> pipes;
    std::deque<VkSemaphore> graveyard;  // semaphores of destroyed swapchains: a present may still wait for them
    std::vector<const ScTable*> retired;  // replaced tables, freed once no present is looking (readers == 0)

    std::atomic<const ScTable*> table{nullptr};  // rebuilt under mu at each swapchain create / destroy
    std::atomic<uint32_t> readers{0};            // present paths looking at a table right now
    std::atomic<uint32_t> drawing{0};            // swapchains with an overlay (for the sampler)

    BatchPub pub;  // the sampler's overlay batch (seqlock)

    std::atomic<uint32_t> frame_i{0};
    std::atomic<uint64_t> frame_ts[kRing] = {};
    std::atomic<uint32_t> cost_i{0};
    std::atomic<uint32_t> cost_ns[kRing] = {};
    std::atomic<uint32_t> submit_ns[kRing] = {};  // of which the driver's vkQueueSubmit (same index)

    std::atomic<bool> disabled{false};
    std::atomic<bool> told_no_graphics{false}, told_family{false}, told_queue{false}, told_many{false}, told_waits{false},
        told_sem{false};
};

namespace {

Ctx ctx_of(DeviceData* d) { return Ctx{d, &d->table, d->device, d->phys}; }

uint32_t family_of(const HudDev& h, VkQueue q) {
    for (const auto& [qq, f] : h.queues)
        if (qq == q) return f;
    return UINT32_MAX;
}

bool once(std::atomic<bool>& flag) { return !flag.exchange(true, std::memory_order_relaxed); }

// ---- the swapchain table (caller holds h.mu) ----------------------------------------------------------------------
// Frees the retired tables when no present path is looking. A present path increments `readers` before it loads
// `table` (both seq_cst): one that started after the exchange below sees the new table; one that started before keeps
// `readers` above 0 until it is done.
void reclaim_tables(HudDev& h) {
    if (h.retired.empty() || h.readers.load(std::memory_order_seq_cst) != 0) return;
    for (const ScTable* t : h.retired) delete t;
    h.retired.clear();
}

void publish_table(HudDev& h) {
    auto* t = new ScTable;
    t->e.reserve(h.scs.size());
    for (HudSc* s : h.scs) t->e.push_back(ScEntry{s->sc, s});
    if (const ScTable* old = h.table.exchange(t, std::memory_order_seq_cst)) h.retired.push_back(old);
    reclaim_tables(h);
}

// ---- pipelines ------------------------------------------------------------------------------------------------------

bool ensure_shaders(HudDev& h, const Ctx& c) {
    const VkuDeviceDispatchTable& t = *c.tab;
    if (!h.vs) {
        VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, sizeof hud_vert_spv, hud_vert_spv};
        if (t.CreateShaderModule(c.dev, &ci, nullptr, &h.vs) != VK_SUCCESS) return false;
    }
    if (!h.fs) {
        VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, sizeof hud_frag_spv, hud_frag_spv};
        if (t.CreateShaderModule(c.dev, &ci, nullptr, &h.fs) != VK_SUCCESS) return false;
    }
    if (!h.pl) {
        VkPushConstantRange pr{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(PushConstants)};
        VkPipelineLayoutCreateInfo ci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 0, nullptr, 1, &pr};
        if (t.CreatePipelineLayout(c.dev, &ci, nullptr, &h.pl) != VK_SUCCESS) return false;
    }
    return true;
}

// The render pass and pipeline for `format` (cached per device). Caller holds h.mu.
const Pipe* get_pipe(HudDev& h, const Ctx& c, VkFormat format) {
    for (const Pipe& p : h.pipes)
        if (p.format == format) return &p;
    if (!ensure_shaders(h, c)) return nullptr;
    const VkuDeviceDispatchTable& t = *c.tab;
    VkAttachmentDescription att{0, format, VK_SAMPLE_COUNT_1_BIT, VK_ATTACHMENT_LOAD_OP_LOAD, VK_ATTACHMENT_STORE_OP_STORE,
                                VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                                VK_IMAGE_LAYOUT_PRESENT_SRC_KHR};
    VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub{};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = 1;
    sub.pColorAttachments = &ref;
    // In: the application's semaphores are waited for at COLOR_ATTACHMENT_OUTPUT; the load and the layout transition
    // follow them (a present without wait semaphores gets the barrier command buffer first: setup_sc). Out: the store
    // before the semaphore the present waits for.
    const VkSubpassDependency deps[2] = {
        {VK_SUBPASS_EXTERNAL, 0, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0,
         VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, 0},
        {0, VK_SUBPASS_EXTERNAL, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
         VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, 0, 0},
    };
    VkRenderPassCreateInfo rci{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, nullptr, 0, 1, &att, 1, &sub, 2, deps};
    Pipe p{format, VK_NULL_HANDLE, VK_NULL_HANDLE, {1, 1}};
    if (t.CreateRenderPass(c.dev, &rci, nullptr, &p.rp) != VK_SUCCESS) return nullptr;
    if (t.GetRenderAreaGranularity) t.GetRenderAreaGranularity(c.dev, p.rp, &p.gran);
    p.gran.width = std::max(1u, p.gran.width);
    p.gran.height = std::max(1u, p.gran.height);

    // Blending only where the format supports it; otherwise the background is opaque.
    VkFormatProperties fp{};
    if (h.itab->GetPhysicalDeviceFormatProperties) h.itab->GetPhysicalDeviceFormatProperties(h.phys, format, &fp);
    const bool blend = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT) != 0;

    const VkPipelineShaderStageCreateInfo stages[2] = {
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, h.vs, "main", nullptr},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, h.fs, "main", nullptr},
    };
    // Binding 0: one glyph per instance. Binding 1: the panel header, stride 0 (the same for every instance).
    const VkVertexInputBindingDescription binds[2] = {{0, 4, VK_VERTEX_INPUT_RATE_INSTANCE}, {1, 0, VK_VERTEX_INPUT_RATE_INSTANCE}};
    const VkVertexInputAttributeDescription attrs[2] = {{0, 0, VK_FORMAT_R32_UINT, 0}, {1, 1, VK_FORMAT_R32G32B32A32_UINT, 0}};
    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, nullptr, 0, 2, binds, 2, attrs};
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, nullptr, 0,
                                              VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_FALSE};
    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, nullptr, 0, 1, nullptr, 1, nullptr};
    VkPipelineRasterizationStateCreateInfo rs{};
    rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms{};
    ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState ba{};
    ba.blendEnable = blend ? VK_TRUE : VK_FALSE;
    ba.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
    ba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    ba.colorBlendOp = VK_BLEND_OP_ADD;
    ba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
    ba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    ba.alphaBlendOp = VK_BLEND_OP_ADD;
    ba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT;  // alpha untouched
    VkPipelineColorBlendStateCreateInfo cb{};
    cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    cb.attachmentCount = 1;
    cb.pAttachments = &ba;
    const VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, nullptr, 0, 2, dyn};
    VkGraphicsPipelineCreateInfo gci{};
    gci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    gci.stageCount = 2;
    gci.pStages = stages;
    gci.pVertexInputState = &vi;
    gci.pInputAssemblyState = &ia;
    gci.pViewportState = &vp;
    gci.pRasterizationState = &rs;
    gci.pMultisampleState = &ms;
    gci.pColorBlendState = &cb;
    gci.pDynamicState = &ds;
    gci.layout = h.pl;
    gci.renderPass = p.rp;
    gci.subpass = 0;
    if (t.CreateGraphicsPipelines(c.dev, VK_NULL_HANDLE, 1, &gci, nullptr, &p.pipe) != VK_SUCCESS) {
        t.DestroyRenderPass(c.dev, p.rp, nullptr);
        return nullptr;
    }
    h.pipes.push_back(p);
    return &h.pipes.back();
}

// ---- per swapchain --------------------------------------------------------------------------------------------------
// Frees what `s` holds. `wait`: the HUD's work on it may be in flight (bounded wait first; on timeout everything is
// leaked rather than freed under the GPU). Caller holds h.mu.
void free_sc(HudDev& h, const Ctx& c, HudSc& s, bool wait) {
    const VkuDeviceDispatchTable& t = *c.tab;
    if (wait) {
        std::vector<VkFence> f;
        for (const Img& im : s.img)
            if (im.fence && !im.fence_orphan) f.push_back(im.fence);
        if (!f.empty()) {
            const VkResult r = t.WaitForFences(c.dev, static_cast<uint32_t>(f.size()), f.data(), VK_TRUE, kDestroyWaitNs);
            if (r == VK_TIMEOUT) {
                WDB_LOG_WARN("HUD_SWAPCHAIN sc=0x%llx destroy: the overlay's GPU work did not finish within 2 s; its objects are leaked",
                             hbits(s.sc));
                s.img.clear();
                return;
            }
        }
    }
    for (VkSemaphore d : s.dead) h.graveyard.push_back(d);  // replaced after a failed present: may still be waited for
    s.dead.clear();
    for (Img& im : s.img) {
        if (im.fb) t.DestroyFramebuffer(c.dev, im.fb, nullptr);
        if (im.view) t.DestroyImageView(c.dev, im.view, nullptr);
        if (im.fence) t.DestroyFence(c.dev, im.fence, nullptr);
        if (im.sem) {
            if (wait) {
                h.graveyard.push_back(im.sem);  // a present may still wait for it
            } else {
                t.DestroySemaphore(c.dev, im.sem, nullptr);  // never submitted
            }
        }
    }
    while (h.graveyard.size() > kGraveyardMax) {
        t.DestroySemaphore(c.dev, h.graveyard.front(), nullptr);
        h.graveyard.pop_front();
    }
    s.img.clear();
    if (s.pool) t.DestroyCommandPool(c.dev, s.pool, nullptr);  // frees the command buffers
    if (s.buf) t.DestroyBuffer(c.dev, s.buf, nullptr);
    if (s.mem) t.FreeMemory(c.dev, s.mem, nullptr);  // unmaps
    s.pool = VK_NULL_HANDLE;
    s.buf = VK_NULL_HANDLE;
    s.mem = VK_NULL_HANDLE;
}

// Records im.cb with render area (and scissor) `area`: the panel, so the rest of the image is not touched (no load /
// store, no compression round trip there). The pool has RESET_COMMAND_BUFFER: vkBeginCommandBuffer resets.
VkResult record(const HudDev& h, const Ctx& c, const HudSc& s, Img& im, const VkRect2D& area) {
    const VkuDeviceDispatchTable& t = *c.tab;
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, 0, nullptr};
    VkResult r = t.BeginCommandBuffer(im.cb, &bi);
    if (r != VK_SUCCESS) return r;
    VkRenderPassBeginInfo rb{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, nullptr, s.rp, im.fb, area, 0, nullptr};
    t.CmdBeginRenderPass(im.cb, &rb, VK_SUBPASS_CONTENTS_INLINE);
    t.CmdBindPipeline(im.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, s.pipe);
    const VkViewport vp{0.0f, 0.0f, static_cast<float>(s.ext.width), static_cast<float>(s.ext.height), 0.0f, 1.0f};
    t.CmdSetViewport(im.cb, 0, 1, &vp);
    t.CmdSetScissor(im.cb, 0, 1, &area);
    t.CmdPushConstants(im.cb, h.pl, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof s.pc, &s.pc);
    const VkBuffer bufs[2] = {s.buf, s.buf};
    const VkDeviceSize offs[2] = {im.off + layout::kSliceGlyphOffset, im.off + layout::kSliceHeaderOffset};
    t.CmdBindVertexBuffers(im.cb, 0, 2, bufs, offs);
    t.CmdDrawIndirect(im.cb, s.buf, im.off, 1, sizeof(VkDrawIndirectCommand));
    t.CmdEndRenderPass(im.cb);
    r = t.EndCommandBuffer(im.cb);
    if (r == VK_SUCCESS) im.area = area;
    return r;
}

// The panel's render area: `r` widened to the render-area granularity and kept inside the image (an edge that is not
// on the granularity is the image's edge). Empty when the panel is.
VkRect2D panel_area(const layout::Rect& r, VkExtent2D ext, VkExtent2D gran) {
    const auto up = [](uint64_t v, uint32_t g) { return (v + g - 1) / g * g; };
    const uint64_t x = std::min<uint64_t>(static_cast<uint64_t>(std::max(r.x, 0)), ext.width);
    const uint64_t y = std::min<uint64_t>(static_cast<uint64_t>(std::max(r.y, 0)), ext.height);
    const uint64_t x0 = x / gran.width * gran.width, y0 = y / gran.height * gran.height;
    const uint64_t x1 = std::min<uint64_t>(up(x + r.w, gran.width), ext.width);
    const uint64_t y1 = std::min<uint64_t>(up(y + r.h, gran.height), ext.height);
    if (x1 <= x0 || y1 <= y0) return VkRect2D{};
    return VkRect2D{{static_cast<int32_t>(x0), static_cast<int32_t>(y0)}, {static_cast<uint32_t>(x1 - x0), static_cast<uint32_t>(y1 - y0)}};
}

bool same(const VkRect2D& a, const VkRect2D& b) {
    return a.offset.x == b.offset.x && a.offset.y == b.offset.y && a.extent.width == b.extent.width && a.extent.height == b.extent.height;
}

// The family the command buffers are recorded for: the first of the device's families with GRAPHICS that can present
// to the surface. UINT32_MAX when none. A present on another family draws nothing (HUD_SKIP).
uint32_t pick_family(const HudDev& h, VkSurfaceKHR surface) {
    for (uint32_t f : h.families) {
        if (f >= h.fam_props.size() || !(h.fam_props[f].queueFlags & VK_QUEUE_GRAPHICS_BIT)) continue;
        VkBool32 ok = VK_TRUE;
        if (h.itab->GetPhysicalDeviceSurfaceSupportKHR && h.itab->GetPhysicalDeviceSurfaceSupportKHR(h.phys, f, surface, &ok) != VK_SUCCESS)
            ok = VK_FALSE;
        if (ok) return f;
    }
    return UINT32_MAX;
}

// Makes the overlay's objects for `s`; nullptr on success, else what failed. Caller holds h.mu.
const char* setup_sc(HudDev& h, const Ctx& c, HudSc& s, const VkSwapchainCreateInfoKHR* ci, ColorMode mode, uint32_t family) {
    const VkuDeviceDispatchTable& t = *c.tab;
    if (!c.d->set_loader_data) return "no_loader_data_callback";
    if (family == UINT32_MAX) return "no_graphics_queue";
    s.family = family;
    s.ext = ci->imageExtent;
    uint32_t n = 0;
    if (t.GetSwapchainImagesKHR(c.dev, s.sc, &n, nullptr) != VK_SUCCESS || n == 0) return "images";
    std::vector<VkImage> images(n);
    if (t.GetSwapchainImagesKHR(c.dev, s.sc, &n, images.data()) < 0) return "images";
    images.resize(n);
    const Pipe* p = get_pipe(h, c, ci->imageFormat);
    if (!p) return "pipeline";
    s.rp = p->rp;
    s.pipe = p->pipe;
    s.gran = p->gran;
    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, s.family};
    if (t.CreateCommandPool(c.dev, &pci, nullptr, &s.pool) != VK_SUCCESS) return "command_pool";
    // One buffer, a 16 KiB slice per image; memory from A's real properties (the instance table, not the view the
    // application gets, which the budget may scale).
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, VkDeviceSize{layout::kSliceBytes} * n,
                           VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, nullptr};
    if (t.CreateBuffer(c.dev, &bci, nullptr, &s.buf) != VK_SUCCESS) return "buffer";
    VkMemoryRequirements mr{};
    t.GetBufferMemoryRequirements(c.dev, s.buf, &mr);
    VkPhysicalDeviceMemoryProperties mp{};
    h.itab->GetPhysicalDeviceMemoryProperties(h.phys, &mp);
    const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    uint32_t type = UINT32_MAX;
    for (uint32_t i = 0; i < mp.memoryTypeCount && type == UINT32_MAX; ++i)
        if ((mr.memoryTypeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) type = i;
    if (type == UINT32_MAX) return "memory_type";
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, type};
    if (t.AllocateMemory(c.dev, &mai, nullptr, &s.mem) != VK_SUCCESS) return "memory";
    if (t.BindBufferMemory(c.dev, s.buf, s.mem, 0) != VK_SUCCESS) return "bind";
    void* map = nullptr;
    if (t.MapMemory(c.dev, s.mem, 0, VK_WHOLE_SIZE, 0, &map) != VK_SUCCESS || !map) return "map";

    encode_palette(mode, s.pc.pal);
    s.pc.inv2[0] = 2.0f / static_cast<float>(std::max(1u, s.ext.width));
    s.pc.inv2[1] = 2.0f / static_cast<float>(std::max(1u, s.ext.height));
    s.dead.reserve(kMaxDead);
    // The barrier for a present without wait semaphores: nothing orders the overlay after the application's earlier
    // work on the queue then (transfer or compute writes to the image included), so all earlier commands and their
    // writes come first. Submitted while still pending from an earlier present: SIMULTANEOUS_USE.
    {
        VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, s.pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
        if (t.AllocateCommandBuffers(c.dev, &cai, &s.barrier_cb) != VK_SUCCESS) return "command_buffer";
        if (c.d->set_loader_data(c.dev, s.barrier_cb) != VK_SUCCESS) return "loader_data";
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT, nullptr};
        if (t.BeginCommandBuffer(s.barrier_cb, &bi) != VK_SUCCESS) return "record";
        const VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_MEMORY_WRITE_BIT,
                                 VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT};
        t.CmdPipelineBarrier(s.barrier_cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 1, &mb, 0,
                             nullptr, 0, nullptr);
        if (t.EndCommandBuffer(s.barrier_cb) != VK_SUCCESS) return "record";
    }
    s.img.resize(n);
    for (uint32_t i = 0; i < n; ++i) {
        Img& im = s.img[i];
        im.off = VkDeviceSize{layout::kSliceBytes} * i;
        im.slice = static_cast<uint8_t*>(map) + size_t{layout::kSliceBytes} * i;
        const VkDrawIndirectCommand cmd{6, 0, 0, 0};
        std::memcpy(im.slice, &cmd, sizeof cmd);
        std::memset(im.slice + layout::kSliceHeaderOffset, 0, 16);
        VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, nullptr, 0, images[i], VK_IMAGE_VIEW_TYPE_2D, ci->imageFormat,
                                  {}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        if (t.CreateImageView(c.dev, &vci, nullptr, &im.view) != VK_SUCCESS) return "view";
        VkFramebufferCreateInfo fci{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, nullptr, 0, p->rp, 1, &im.view, s.ext.width, s.ext.height, 1};
        if (t.CreateFramebuffer(c.dev, &fci, nullptr, &im.fb) != VK_SUCCESS) return "framebuffer";
        VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, s.pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
        if (t.AllocateCommandBuffers(c.dev, &cai, &im.cb) != VK_SUCCESS) return "command_buffer";
        // A dispatchable object made below the loader: it needs the loader's dispatch pointer before any call on it.
        if (c.d->set_loader_data(c.dev, im.cb) != VK_SUCCESS) return "loader_data";
        VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, VK_FENCE_CREATE_SIGNALED_BIT};
        if (t.CreateFence(c.dev, &fi, nullptr, &im.fence) != VK_SUCCESS) return "fence";
        VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, nullptr, 0};
        if (t.CreateSemaphore(c.dev, &si, nullptr, &im.sem) != VK_SUCCESS) return "semaphore";
        // Recorded once here for the whole image (proves recording works); the present path re-records it for the
        // panel's rectangle before the first draw and whenever the rectangle changes.
        if (record(h, c, s, im, VkRect2D{{0, 0}, s.ext}) != VK_SUCCESS) return "record";
    }
    return nullptr;
}

void disable(HudDev& h, const char* reason, VkResult r) {
    if (h.disabled.exchange(true, std::memory_order_relaxed)) return;
    WDB_LOG_WARN("HUD_DISABLED dev=D%u reason=%s res=%s (the overlay stays off for this device; presents are unchanged)", h.d->index, reason,
                 res_name(r));
}

// One swapchain's overlay off for good (present path; one WARN per swapchain). Its objects are freed at its destroy.
void turn_off(HudDev& h, HudSc& s, const char* reason, VkResult r) {
    if (s.off.exchange(true, std::memory_order_relaxed)) return;
    h.drawing.fetch_sub(1, std::memory_order_relaxed);
    WDB_LOG_WARN("HUD_SWAPCHAIN dev=D%u sc=0x%llx hud=off reason=%s res=%s (no overlay on this swapchain from now on; presents are unchanged)",
                 h.d->index, hbits(s.sc), reason, res_name(r));
}

// ---- the HUD's own entry points (non-mirror) ------------------------------------------------------------------------
VKAPI_ATTR VkResult VKAPI_CALL hud_CreateSwapchainKHR(VkDevice device, const VkSwapchainCreateInfoKHR* ci, const VkAllocationCallbacks* alloc,
                                                      VkSwapchainKHR* out) {
    DeviceData* d = find_device(dispatch_key(device));
    if (!d || !d->table.CreateSwapchainKHR) return VK_ERROR_EXTENSION_NOT_PRESENT;
    VkSwapchainCreateInfoKHR e{};
    const VkSwapchainCreateInfoKHR* use = ci;
    ScPlan plan;
    if (ci && d->hud) {
        e = *ci;
        plan = edit_swapchain_ci(ctx_of(d), &e);
        use = &e;
    }
    const VkResult r = d->table.CreateSwapchainKHR(device, use, alloc, out);
    if (d->hud && use) {
        if (r == VK_SUCCESS && out) {
            on_swapchain_created(ctx_of(d), *out, use, plan);
        } else if (r != VK_SUCCESS) {
            on_swapchain_create_failed(ctx_of(d), use, plan, r);
        }
    }
    return r;
}

VKAPI_ATTR void VKAPI_CALL hud_DestroySwapchainKHR(VkDevice device, VkSwapchainKHR sc, const VkAllocationCallbacks* alloc) {
    DeviceData* d = find_device(dispatch_key(device));
    if (!d || !d->table.DestroySwapchainKHR) return;
    if (sc && d->hud) on_swapchain_destroying(ctx_of(d), sc);
    d->table.DestroySwapchainKHR(device, sc, alloc);
}

VKAPI_ATTR VkResult VKAPI_CALL hud_QueuePresentKHR(VkQueue queue, const VkPresentInfoKHR* pi) {
    DeviceData* d = find_device(dispatch_key(queue));
    if (!d || !d->table.QueuePresentKHR) return VK_ERROR_EXTENSION_NOT_PRESENT;
    if (!d->hud) return sig::blocking(d->table.QueuePresentKHR, queue, pi);  // ruling 47: interruptible
    const VkPresentInfoKHR* use = filter_present(ctx_of(d), queue, family_of(*d->hud, queue), pi);
    const VkResult r = sig::blocking(d->table.QueuePresentKHR, queue, use);
    after_present(ctx_of(d), use, r);
    return r;
}

}  // namespace

// ---- interface ------------------------------------------------------------------------------------------------------

bool draw_configured() { return enabled(); }

PFN_vkVoidFunction find_device_intercept(const char* name) {
    if (!name || !draw_configured()) return nullptr;
    if (!std::strcmp(name, "vkCreateSwapchainKHR")) return WDB_ENTRY(hud_CreateSwapchainKHR);
    if (!std::strcmp(name, "vkDestroySwapchainKHR")) return WDB_ENTRY(hud_DestroySwapchainKHR);
    if (!std::strcmp(name, "vkQueuePresentKHR")) return WDB_ENTRY(hud_QueuePresentKHR);
    return nullptr;
}

ScPlan edit_swapchain_ci(const Ctx& c, VkSwapchainCreateInfoKHR* ci) {
    ScPlan p;
    HudDev* h = c.d ? c.d->hud : nullptr;
    if (!ci || !h || !draw_configured()) return p;
    const auto concurrent_without = [&](uint32_t f) {
        if (ci->imageSharingMode != VK_SHARING_MODE_CONCURRENT) return false;
        for (uint32_t i = 0; ci->pQueueFamilyIndices && i < ci->queueFamilyIndexCount; ++i)
            if (ci->pQueueFamilyIndices[i] == f) return false;
        return true;
    };
    if (!draws(mode_now())) {
        p.skip = "not_drawing";
    } else if (h->disabled.load(std::memory_order_relaxed)) {
        p.skip = "disabled";
    } else if (ci->flags & VK_SWAPCHAIN_CREATE_PROTECTED_BIT_KHR) {
        p.skip = "protected";
    } else if (ci->flags & VK_SWAPCHAIN_CREATE_DEFERRED_MEMORY_ALLOCATION_BIT_EXT) {
        p.skip = "deferred_memory_allocation";  // images not bound until first acquired: no views at creation
    } else if (ci->presentMode == VK_PRESENT_MODE_SHARED_DEMAND_REFRESH_KHR || ci->presentMode == VK_PRESENT_MODE_SHARED_CONTINUOUS_REFRESH_KHR) {
        p.skip = "shared_present_mode";
    } else if (ci->imageArrayLayers > 1) {
        p.skip = "array_layers";
    } else if ((p.family = pick_family(*h, ci->surface)) == UINT32_MAX) {
        p.skip = "no_graphics_queue";
    } else if (concurrent_without(p.family)) {
        p.skip = "concurrent_family";  // the overlay's queue family may not use the images
    } else {
        p.draw = true;
        p.skip = "";
        if (!(ci->imageUsage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) {
            ci->imageUsage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;  // supportedUsageFlags always includes it
            p.usage_added = true;
        }
    }
    return p;
}

void on_swapchain_created(const Ctx& c, VkSwapchainKHR sc, const VkSwapchainCreateInfoKHR* ci, const ScPlan& plan) {
    guarded("hud::on_swapchain_created", [&] {
        HudDev* h = c.d ? c.d->hud : nullptr;
        if (!h || !sc || !ci) return;
        auto* s = new HudSc;
        s->sc = sc;
        s->skip = plan.skip;
        const ColorDecision cd = decide_color(ci->imageFormat, ci->imageColorSpace);
        std::lock_guard<wdb::UMutex> lk(h->mu);
        if (plan.draw && h->disabled.load(std::memory_order_relaxed)) s->skip = "disabled";
        if (plan.draw && !h->disabled.load(std::memory_order_relaxed)) {
            const char* why = nullptr;
            if (!guarded("hud::setup_sc", [&] { why = setup_sc(*h, c, *s, ci, cd.mode, plan.family); })) why = "exception";
            if (why) {
                free_sc(*h, c, *s, false);
                s->skip = why;
            } else {
                s->hud = true;
            }
        }
        const char* fmt = gen::enum_name_VkFormat(static_cast<int64_t>(ci->imageFormat));
        const char* cs = gen::enum_name_VkColorSpaceKHR(static_cast<int64_t>(ci->imageColorSpace));
        if (s->hud) {
            WDB_LOG_INFO("HUD_SWAPCHAIN dev=D%u sc=0x%llx format=%s cs=%s extent=%ux%u images=%zu usage_added=%d mode=%s family=%u", c.d->index,
                         hbits(sc), fmt ? fmt : "?", cs ? cs : "?", ci->imageExtent.width, ci->imageExtent.height, s->img.size(),
                         plan.usage_added ? 1 : 0, to_string(cd.mode), s->family);
            if (cd.unknown_cs && once(g_told_unknown_cs))
                WDB_LOG_INFO("HUD_COLOR format=%s cs=%s mode=unorm reason=unknown_colour_space (drawn with sRGB-encoded values; logged once)",
                             fmt ? fmt : "?", cs ? cs : "?");
        } else {
            WDB_LOG_INFO("HUD_SWAPCHAIN dev=D%u sc=0x%llx format=%s cs=%s extent=%ux%u images=- usage_added=%d mode=skip reason=%s", c.d->index,
                         hbits(sc), fmt ? fmt : "?", cs ? cs : "?", ci->imageExtent.width, ci->imageExtent.height, plan.usage_added ? 1 : 0,
                         s->skip);
        }
        h->scs.push_back(s);
        publish_table(*h);
        if (s->hud) h->drawing.fetch_add(1, std::memory_order_relaxed);
    });
}

void on_swapchain_create_failed(const Ctx& c, const VkSwapchainCreateInfoKHR* ci, const ScPlan& plan, VkResult r) {
    guarded("hud::on_swapchain_create_failed", [&] {
        if (!c.d || !c.d->hud || !ci || !plan.usage_added) return;
        // COLOR_ATTACHMENT was added and the create failed: logged, so that every added usage is (invariant H3).
        const char* fmt = gen::enum_name_VkFormat(static_cast<int64_t>(ci->imageFormat));
        WDB_LOG_INFO("HUD_SWAPCHAIN dev=D%u sc=- format=%s extent=%ux%u images=- usage_added=1 mode=skip reason=create_failed result=%s",
                     c.d->index, fmt ? fmt : "?", ci->imageExtent.width, ci->imageExtent.height, res_name(r));
    });
}

void on_swapchain_destroying(const Ctx& c, VkSwapchainKHR sc) {
    guarded("hud::on_swapchain_destroying", [&] {
        HudDev* h = c.d ? c.d->hud : nullptr;
        if (!h || !sc) return;
        std::lock_guard<wdb::UMutex> lk(h->mu);
        auto it = std::find_if(h->scs.begin(), h->scs.end(), [&](const HudSc* x) { return x->sc == sc; });
        if (it == h->scs.end()) return;
        HudSc* s = *it;
        h->scs.erase(it);
        publish_table(*h);  // presents from here on do not find it (none may be presenting it: the application's rule)
        if (s->hud) {
            if (!s->off.load(std::memory_order_relaxed)) h->drawing.fetch_sub(1, std::memory_order_relaxed);
            free_sc(*h, c, *s, true);
        }
        delete s;
    });
}

const VkPresentInfoKHR* filter_present(const Ctx& c, VkQueue queue, uint32_t family, const VkPresentInfoKHR* pi) {
    try {
        TlsPresent& tp = t_present;
        tp.s = nullptr;
        HudDev* h = c.d ? c.d->hud : nullptr;
        if (!h || !pi || h->disabled.load(std::memory_order_relaxed)) return pi;
        const uint64_t t0 = now_ns();
        h->frame_ts[h->frame_i.fetch_add(1, std::memory_order_relaxed) % kRing].store(t0, std::memory_order_relaxed);
        if (pi->swapchainCount > kMaxPresentSwapchains) {
            if (once(h->told_many)) WDB_LOG_INFO("HUD_SKIP dev=D%u reason=swapchains_per_present count=%u", c.d->index, pi->swapchainCount);
            return pi;
        }
        const bool show = draws(mode_now());
        // The swapchains of this present, from the published table (no lock: see reclaim_tables).
        HudSc* found[kMaxPresentSwapchains] = {};
        h->readers.fetch_add(1, std::memory_order_seq_cst);
        if (const ScTable* t = h->table.load(std::memory_order_seq_cst)) {
            for (uint32_t i = 0; i < pi->swapchainCount; ++i)
                for (const ScEntry& e : t->e)
                    if (e.sc == pi->pSwapchains[i]) found[i] = e.s;
        }
        h->readers.fetch_sub(1, std::memory_order_seq_cst);
        HudSc* pick = nullptr;
        uint32_t idx = 0;
        for (uint32_t i = 0; i < pi->swapchainCount; ++i) {
            HudSc* s = found[i];
            if (!s) continue;
            if (!s->hud) {
                if (show && !s->warned && std::strcmp(s->skip, "not_drawing") == 0) {
                    s->warned = true;  // one-time line: the only formatting on this path
                    WDB_LOG_WARN("HUD_SWAPCHAIN dev=D%u sc=0x%llx hud=none reason=created_without_drawing: WDB_HUD now draws, but this swapchain "
                                 "was created while it did not and is never recreated by the layer; it gets no overlay until the application "
                                 "creates a new swapchain",
                                 c.d->index, hbits(s->sc));
                }
                continue;
            }
            if (s->off.load(std::memory_order_relaxed)) continue;
            if (!pick) {  // the overlay goes on the first HUD swapchain of a present (one fence per submit)
                pick = s;
                idx = pi->pImageIndices ? pi->pImageIndices[i] : 0;
            }
        }
        // Hidden (WDB_HUD switched to log / 0): nothing is submitted, the image is not touched.
        if (!pick || !show || idx >= pick->img.size()) return pi;
        if (family != pick->family) {
            const bool graphics = family < h->fam_props.size() && (h->fam_props[family].queueFlags & VK_QUEUE_GRAPHICS_BIT);
            if (family == UINT32_MAX) {
                if (once(h->told_queue)) WDB_LOG_INFO("HUD_SKIP dev=D%u reason=queue_unknown", c.d->index);
            } else if (!graphics) {
                if (once(h->told_no_graphics)) WDB_LOG_INFO("HUD_SKIP dev=D%u reason=queue_no_graphics family=%u", c.d->index, family);
            } else if (once(h->told_family)) {
                WDB_LOG_INFO("HUD_SKIP dev=D%u reason=queue_family family=%u recorded_for=%u", c.d->index, family, pick->family);
            }
            return pi;
        }
        if (pi->waitSemaphoreCount > kMaxWaits) {
            if (once(h->told_waits)) WDB_LOG_INFO("HUD_SKIP dev=D%u reason=wait_semaphores count=%u", c.d->index, pi->waitSemaphoreCount);
            return pi;
        }
        const uint64_t g = h->pub.latest();
        if (!g) return pi;  // nothing published yet
        Img& im = pick->img[idx];
        // Still drawing an earlier frame into this image: no overlay this time (never wait). DEVICE_LOST: the present
        // reports it. From here the image's command buffer and slice are not in use by the GPU.
        if (c.tab->GetFenceStatus(c.dev, im.fence) != VK_SUCCESS) return pi;
        if (im.gen != g) {
            // Seqlock read of the published batch straight into the slice; a copy the sampler overwrote meanwhile draws
            // nothing (and is read again next time).
            layout::BatchHeader hdr{};
            if (!h->pub.read(g, &hdr, reinterpret_cast<uint32_t*>(im.slice + layout::kSliceGlyphOffset))) {
                im.gen = 0;
                return pi;
            }
            Pos pos;
            pos.anchor = static_cast<Anchor>(hdr.anchor);
            pos.x = hdr.x;
            pos.y = hdr.y;
            const layout::Rect r = layout::place(pick->ext.width, pick->ext.height, hdr.cols, hdr.rows, pos, hdr.scale);
            const uint32_t ph[4] = {static_cast<uint32_t>(r.x), static_cast<uint32_t>(r.y), r.scale, 0};
            std::memcpy(im.slice + layout::kSliceHeaderOffset, ph, sizeof ph);
            im.want = panel_area(r, pick->ext, pick->gran);
            im.gen = g;
            im.count = im.want.extent.width ? hdr.count : 0;
        }
        if (im.count == 0) return pi;  // an empty panel: nothing to draw, nothing submitted
        if (!same(im.area, im.want)) {
            // The panel moved or changed size (WDB_HUD / WDB_HUD_POS / WDB_HUD_SCALE, or the first draw): re-record for
            // the new render area. Rare; the only command recording on this path.
            const VkResult rr = record(*h, c, *pick, im, im.want);
            if (rr != VK_SUCCESS) {
                im.area = VkRect2D{};
                turn_off(*h, *pick, "record", rr);
                return pi;
            }
        }
        std::memcpy(im.slice + offsetof(VkDrawIndirectCommand, instanceCount), &im.count, sizeof im.count);
        const VkResult rr = c.tab->ResetFences(c.dev, 1, &im.fence);
        if (rr != VK_SUCCESS) {
            im.fence_orphan = true;
            disable(*h, "reset_fence", rr);
            return pi;
        }

        for (uint32_t i = 0; i < pi->waitSemaphoreCount; ++i) tp.stages[i] = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        // Without wait semaphores, the barrier command buffer first (setup_sc).
        const VkCommandBuffer cbs[2] = {pick->barrier_cb, im.cb};
        const bool barrier = pi->waitSemaphoreCount == 0;
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, pi->waitSemaphoreCount, pi->pWaitSemaphores, tp.stages, barrier ? 2u : 1u,
                        barrier ? cbs : cbs + 1, 1, &im.sem};
        const uint64_t ts0 = now_ns();
        const VkResult sr = c.tab->QueueSubmit(queue, 1, &si, im.fence);
        const uint64_t ts1 = now_ns();
        if (sr != VK_SUCCESS) {
            // A failed submit leaves the semaphores as they were: the original present still waits for them.
            im.fence_orphan = true;
            disable(*h, "submit", sr);
            return pi;
        }
        tp.pi = *pi;
        tp.sem = im.sem;
        tp.pi.waitSemaphoreCount = 1;
        tp.pi.pWaitSemaphores = &tp.sem;
        tp.s = pick;
        tp.idx = idx;
        const uint64_t cost = now_ns() - t0;
        // The slot is claimed first; the sampler may read it a moment before these stores land (one stale sample).
        const uint32_t slot = h->cost_i.fetch_add(1, std::memory_order_acq_rel) % kRing;
        h->submit_ns[slot].store(static_cast<uint32_t>(std::min<uint64_t>(ts1 - ts0, UINT32_MAX)), std::memory_order_relaxed);
        h->cost_ns[slot].store(static_cast<uint32_t>(std::min<uint64_t>(cost, UINT32_MAX)), std::memory_order_relaxed);
        return &tp.pi;
    }
    WDB_RETHROW_FORCED_UNWIND
    catch (...) {
        log_caught("hud::filter_present", "exception on the present path");
        return pi;
    }
}

void after_present(const Ctx& c, const VkPresentInfoKHR* used, VkResult r) {
    TlsPresent& tp = t_present;
    if (used != &tp.pi || !tp.s) return;
    HudSc& s = *tp.s;
    const uint32_t idx = tp.idx;
    tp.s = nullptr;
    // These leave the present's semaphore waits enqueued (the spec); so do SUCCESS and SUBOPTIMAL.
    // DEVICE_LOST: nothing will run again; a new semaphore would buy nothing (teardown frees the old one).
    if (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR || r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_ERROR_SURFACE_LOST_KHR ||
        r == VK_ERROR_FULL_SCREEN_EXCLUSIVE_MODE_LOST_EXT || r == VK_ERROR_DEVICE_LOST)
        return;
    guarded("hud::after_present", [&] {
        HudDev* h = c.d ? c.d->hud : nullptr;
        if (!h || idx >= s.img.size()) return;
        // Any other error: the present may not have waited for the HUD's semaphore, which may stay signalled; signalling
        // it again would be invalid. It is retired (destroyed with the swapchain: a later wait may still use it) and
        // the image gets a new one.
        Img& im = s.img[idx];
        VkSemaphore fresh = VK_NULL_HANDLE;
        const VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, nullptr, 0};
        const VkResult cr = s.dead.size() < kMaxDead ? c.tab->CreateSemaphore(c.dev, &si, nullptr, &fresh) : VK_ERROR_TOO_MANY_OBJECTS;
        if (cr != VK_SUCCESS) {
            turn_off(*h, s, "semaphore", cr);
            return;
        }
        s.dead.push_back(im.sem);  // capacity reserved: no allocation
        im.sem = fresh;
        if (once(h->told_sem))
            WDB_LOG_INFO("HUD_SWAPCHAIN dev=D%u sc=0x%llx semaphore_replaced present_result=%s (logged once per device)", c.d->index, hbits(s.sc),
                         res_name(r));
    });
}

void note_frame_owner(uint8_t owner) noexcept {
    // Present path (H4): one fetch_add and one relaxed store, safe from any thread. The slot is claimed before it is
    // written; a sampler reading in between sees the previous lap's entry there and shows no frame for it.
    const uint64_t i = g_owner_i.fetch_add(1, std::memory_order_relaxed);
    g_owner[i % layout::kOwnerRing].store(layout::owner_entry(i, owner), std::memory_order_relaxed);
}

// ---- device lifetime and the sampler's side -------------------------------------------------------------------------
namespace detail {

void render_device_created(InstanceData& inst, DeviceData& dev, const VkDeviceCreateInfo* ci) {
    if (!draw_configured() || dev.hud) return;
    auto* h = new HudDev;
    h->d = &dev;
    h->itab = &inst.table;
    h->phys = dev.phys;
    if (ci) {
        for (uint32_t i = 0; i < ci->queueCreateInfoCount; ++i) {
            const VkDeviceQueueCreateInfo& q = ci->pQueueCreateInfos[i];
            if (std::find(h->families.begin(), h->families.end(), q.queueFamilyIndex) == h->families.end()) h->families.push_back(q.queueFamilyIndex);
            // Non-mirror: queue -> family (a mirror device passes the family from its own queue table). Queues created
            // with flags (protected) are not reachable with vkGetDeviceQueue.
            if (dev.mirror || q.flags != 0 || !dev.table.GetDeviceQueue) continue;
            for (uint32_t k = 0; k < q.queueCount; ++k) {
                VkQueue qq = VK_NULL_HANDLE;
                dev.table.GetDeviceQueue(dev.device, q.queueFamilyIndex, k, &qq);
                if (qq) h->queues.emplace_back(qq, q.queueFamilyIndex);
            }
        }
    }
    if (inst.table.GetPhysicalDeviceQueueFamilyProperties) {
        uint32_t n = 0;
        inst.table.GetPhysicalDeviceQueueFamilyProperties(dev.phys, &n, nullptr);
        h->fam_props.resize(n);
        inst.table.GetPhysicalDeviceQueueFamilyProperties(dev.phys, &n, h->fam_props.data());
        h->fam_props.resize(n);
    }
    if (!dev.mirror) {
        // The HUD front table: recon forwards through it into the HUD's swapchain and present entry points.
        h->front = dev.table;
        if (h->front.CreateSwapchainKHR) h->front.CreateSwapchainKHR = hud_CreateSwapchainKHR;
        if (h->front.DestroySwapchainKHR) h->front.DestroySwapchainKHR = hud_DestroySwapchainKHR;
        if (h->front.QueuePresentKHR) h->front.QueuePresentKHR = hud_QueuePresentKHR;
        if (dev.fwd == &dev.table) {
            dev.fwd = &h->front;
            h->front_installed = true;
        }
    }
    dev.hud = h;
}

void render_device_destroying(DeviceData& dev) {
    HudDev* h = dev.hud;
    if (!h) return;
    const Ctx c = ctx_of(&dev);
    {
        std::lock_guard<wdb::UMutex> lk(h->mu);
        std::vector<HudSc*> left;
        left.swap(h->scs);
        // No present runs any more (the device is being destroyed): every table can go.
        if (const ScTable* t = h->table.exchange(nullptr, std::memory_order_seq_cst)) h->retired.push_back(t);
        for (const ScTable* t : h->retired) delete t;
        h->retired.clear();
        for (HudSc* s : left) {
            if (s->hud) free_sc(*h, c, *s, true);
            delete s;
        }
        const VkuDeviceDispatchTable& t = dev.table;
        for (VkSemaphore s : h->graveyard) t.DestroySemaphore(dev.device, s, nullptr);
        h->graveyard.clear();
        for (const Pipe& p : h->pipes) {
            t.DestroyPipeline(dev.device, p.pipe, nullptr);
            t.DestroyRenderPass(dev.device, p.rp, nullptr);
        }
        h->pipes.clear();
        if (h->pl) t.DestroyPipelineLayout(dev.device, h->pl, nullptr);
        if (h->vs) t.DestroyShaderModule(dev.device, h->vs, nullptr);
        if (h->fs) t.DestroyShaderModule(dev.device, h->fs, nullptr);
    }
    if (h->front_installed && dev.fwd == &h->front) dev.fwd = &dev.table;
    dev.hud = nullptr;
    delete h;
}

void render_snapshot(const HudDev* h, uint32_t* cursor, RenderSnap* out) {
    out->has = true;
    for (uint32_t i = 0; i < kRing; ++i) out->frames[i] = h->frame_ts[i].load(std::memory_order_relaxed);
    const uint32_t end = h->cost_i.load(std::memory_order_acquire);
    uint32_t start = *cursor;
    if (end - start > kRing) start = end - kRing;
    out->cost.clear();
    out->submit.clear();
    for (uint32_t i = start; i != end; ++i) {
        out->cost.push_back(h->cost_ns[i % kRing].load(std::memory_order_relaxed));
        out->submit.push_back(h->submit_ns[i % kRing].load(std::memory_order_relaxed));
    }
    *cursor = end;
    out->drawing = h->drawing.load(std::memory_order_relaxed);  // no lock shared with the present path
}

void render_publish(HudDev* h, const layout::Batch& b) { h->pub.publish(b); }

void owner_snapshot(OwnerSnap* out) {
    out->total = g_owner_i.load(std::memory_order_relaxed);
    for (uint32_t i = 0; i < layout::kOwnerRing; ++i) out->ring[i] = g_owner[i].load(std::memory_order_relaxed);
}

}  // namespace detail
}  // namespace wdb::hud
