// wdb_smoke Vulkan plumbing: loader bootstrap via dlopen("libvulkan.so.1"), one instance + device per scenario
// (Ctx), debug-utils validation counting, buffer/image/pipeline helpers with RAII cleanup, bounded waits.
// Implicit layers are NOT disabled, so the WDB layer applies when WDB_ENABLE=1.
#pragma once

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan_core.h>

#include <atomic>
#include <cstdint>
#include <exception>
#include <functional>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#include "layer/pair/pair_test_frame.h"

#include "report.h"
#include "smoke_logic.h"

namespace smoke {

using wdbt::Reporter;

const char* vk_result_name(VkResult r);

// ---- Outcomes ---------------------------------------------------------------------------------

struct Skip : std::runtime_error {  // the scenario cannot run on this device
    explicit Skip(const std::string& why) : std::runtime_error(why) {}
};
struct Fail : std::runtime_error {  // verification failed; `detail` lines (expected vs actual) are printed under it
    std::vector<std::string> detail;
    explicit Fail(const std::string& why, std::vector<std::string> d = {}) : std::runtime_error(why), detail(std::move(d)) {}
};
struct VkError : std::runtime_error {  // an entry point returned an unexpected VkResult
    VkResult result;
    VkError(VkResult r, const std::string& what) : std::runtime_error(what + " -> " + vk_result_name(r)), result(r) {}
};
struct TimeoutError : std::runtime_error {  // a bounded wait expired: the device is considered wedged
    explicit TimeoutError(const std::string& what) : std::runtime_error(what) {}
};

#define VKCHK(expr)                                                              \
    do {                                                                         \
        const VkResult smoke_r_ = (expr);                                        \
        if (smoke_r_ != VK_SUCCESS) throw ::smoke::VkError(smoke_r_, #expr);     \
    } while (0)

// Records a mismatch when `actual` is not the expected VkResult (both printed by name).
inline bool check_vk(MismatchLog& m, const std::string& what, VkResult expected, VkResult actual) {
    if (expected == actual) return m.check(what, 0, 0);
    m.fail(what + ": expected " + vk_result_name(expected) + " got " + vk_result_name(actual));
    return false;
}

// Progress marker shown by the parent when a scenario hangs (shared memory, set by the child).
void set_stage(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void init_stage_shm();      // parent, before forking
std::string read_stage();   // parent

// ---- Function table ---------------------------------------------------------------------------

#define SMOKE_INSTANCE_FNS(X)               \
    X(DestroyInstance)                      \
    X(EnumeratePhysicalDevices)             \
    X(GetPhysicalDeviceProperties2)         \
    X(GetPhysicalDeviceFeatures2)           \
    X(GetPhysicalDeviceMemoryProperties2)   \
    X(GetPhysicalDeviceQueueFamilyProperties) \
    X(GetPhysicalDeviceFormatProperties)    \
    X(EnumerateDeviceExtensionProperties)   \
    X(CreateDevice)                         \
    X(GetDeviceProcAddr)                    \
    X(GetPhysicalDeviceToolProperties)      \
    X(GetPhysicalDeviceSurfaceSupportKHR)   \
    X(GetPhysicalDeviceSurfaceCapabilitiesKHR) \
    X(GetPhysicalDeviceSurfaceFormatsKHR)   \
    X(GetPhysicalDeviceSurfacePresentModesKHR) \
    X(DestroySurfaceKHR)                    \
    X(CreateHeadlessSurfaceEXT)             \
    X(CreateDebugUtilsMessengerEXT)         \
    X(DestroyDebugUtilsMessengerEXT)

#define SMOKE_DEVICE_FNS(X)               \
    X(DestroyDevice)                      \
    X(GetDeviceQueue)                     \
    X(DeviceWaitIdle)                     \
    X(QueueWaitIdle)                      \
    X(QueueSubmit)                        \
    X(QueueSubmit2)                       \
    X(QueuePresentKHR)                    \
    X(CreateCommandPool)                  \
    X(DestroyCommandPool)                 \
    X(ResetCommandPool)                   \
    X(AllocateCommandBuffers)             \
    X(FreeCommandBuffers)                 \
    X(BeginCommandBuffer)                 \
    X(EndCommandBuffer)                   \
    X(ResetCommandBuffer)                 \
    X(TrimCommandPool)                    \
    X(CmdCopyBuffer)                      \
    X(CmdCopyBufferToImage)               \
    X(CmdCopyImageToBuffer)               \
    X(CmdFillBuffer)                      \
    X(CmdUpdateBuffer)                    \
    X(CmdPipelineBarrier)                 \
    X(CmdSetEvent)                        \
    X(CmdResetEvent)                      \
    X(CmdWaitEvents)                      \
    X(CmdPushConstants)                   \
    X(CmdBindPipeline)                    \
    X(CmdBindDescriptorSets)              \
    X(CmdDispatch)                        \
    X(CmdDrawIndirect)                    \
    X(CmdDraw)                            \
    X(CmdSetViewport)                     \
    X(CmdSetScissor)                      \
    X(CmdResetQueryPool)                  \
    X(CmdWriteTimestamp)                  \
    X(CmdBeginQuery)                      \
    X(CmdEndQuery)                        \
    X(CmdCopyQueryPoolResults)            \
    X(CmdBeginRenderPass)                 \
    X(CmdEndRenderPass)                   \
    X(CmdExecuteCommands)                 \
    X(CmdClearColorImage)                 \
    X(CmdBlitImage)                       \
    X(CmdCopyImage)                       \
    X(CreateQueryPool)                    \
    X(DestroyQueryPool)                   \
    X(GetQueryPoolResults)                \
    X(ResetQueryPool)                     \
    X(CreateFence)                        \
    X(DestroyFence)                       \
    X(ResetFences)                        \
    X(WaitForFences)                      \
    X(GetFenceStatus)                     \
    X(CreateSemaphore)                    \
    X(DestroySemaphore)                   \
    X(WaitSemaphores)                     \
    X(SignalSemaphore)                    \
    X(GetSemaphoreCounterValue)           \
    X(CreateEvent)                        \
    X(DestroyEvent)                       \
    X(SetEvent)                           \
    X(ResetEvent)                         \
    X(AllocateMemory)                     \
    X(FreeMemory)                         \
    X(MapMemory)                          \
    X(UnmapMemory)                        \
    X(FlushMappedMemoryRanges)            \
    X(InvalidateMappedMemoryRanges)       \
    X(CreateBuffer)                       \
    X(DestroyBuffer)                      \
    X(GetBufferMemoryRequirements)        \
    X(BindBufferMemory)                   \
    X(GetBufferDeviceAddress)             \
    X(GetBufferOpaqueCaptureAddress)      \
    X(GetDeviceMemoryOpaqueCaptureAddress) \
    X(CreateBufferView)                   \
    X(DestroyBufferView)                  \
    X(CreateImage)                        \
    X(DestroyImage)                       \
    X(GetImageMemoryRequirements)         \
    X(BindImageMemory)                    \
    X(QueueBindSparse)                    \
    X(GetImageSparseMemoryRequirements)   \
    X(CreateImageView)                    \
    X(DestroyImageView)                   \
    X(CreateSampler)                      \
    X(DestroySampler)                     \
    X(CreateShaderModule)                 \
    X(DestroyShaderModule)                \
    X(CreateDescriptorSetLayout)          \
    X(DestroyDescriptorSetLayout)         \
    X(CreateDescriptorPool)               \
    X(DestroyDescriptorPool)              \
    X(ResetDescriptorPool)                \
    X(AllocateDescriptorSets)             \
    X(FreeDescriptorSets)                 \
    X(UpdateDescriptorSets)               \
    X(CreateDescriptorUpdateTemplate)     \
    X(DestroyDescriptorUpdateTemplate)    \
    X(UpdateDescriptorSetWithTemplate)    \
    X(CreatePipelineLayout)               \
    X(DestroyPipelineLayout)              \
    X(CreatePipelineCache)                \
    X(DestroyPipelineCache)               \
    X(CreateComputePipelines)             \
    X(CreateGraphicsPipelines)            \
    X(DestroyPipeline)                    \
    X(CreateRenderPass)                   \
    X(DestroyRenderPass)                  \
    X(CreateFramebuffer)                  \
    X(DestroyFramebuffer)                 \
    X(CreateSwapchainKHR)                 \
    X(DestroySwapchainKHR)                \
    X(GetSwapchainImagesKHR)              \
    X(AcquireNextImageKHR)                \
    X(SetDebugUtilsObjectNameEXT)         \
    X(CreateAccelerationStructureKHR)     \
    X(DestroyAccelerationStructureKHR)    \
    X(GetAccelerationStructureBuildSizesKHR) \
    X(GetAccelerationStructureDeviceAddressKHR) \
    X(CmdBuildAccelerationStructuresKHR)  \
    X(CmdCopyAccelerationStructureKHR)    \
    X(CmdWriteAccelerationStructuresPropertiesKHR) \
    X(CmdCopyAccelerationStructureToMemoryKHR) \
    X(CreateRayTracingPipelinesKHR)       \
    X(GetRayTracingShaderGroupHandlesKHR) \
    X(CmdTraceRaysKHR)

// Names with an extension alias: resolved to the core entry point, else the KHR one.
#define SMOKE_DEVICE_ALIAS_FNS(X)                                        \
    X(CmdBeginRendering, CmdBeginRenderingKHR)                           \
    X(CmdEndRendering, CmdEndRenderingKHR)                               \
    X(CmdPushDescriptorSetKHR, CmdPushDescriptorSet)                     \
    X(CmdPushDescriptorSetWithTemplateKHR, CmdPushDescriptorSetWithTemplate)

struct Api {
    PFN_vkGetInstanceProcAddr gipa = nullptr;
    PFN_vkCreateInstance CreateInstance = nullptr;
    PFN_vkEnumerateInstanceVersion EnumerateInstanceVersion = nullptr;
    PFN_vkEnumerateInstanceExtensionProperties EnumerateInstanceExtensionProperties = nullptr;
    PFN_vkEnumerateInstanceLayerProperties EnumerateInstanceLayerProperties = nullptr;
#define X(n) PFN_vk##n n = nullptr;
    SMOKE_INSTANCE_FNS(X)
    SMOKE_DEVICE_FNS(X)
#undef X
#define X(n, alias) PFN_vk##n n = nullptr;
    SMOKE_DEVICE_ALIAS_FNS(X)
#undef X
    PFN_vkGetPhysicalDeviceToolPropertiesEXT GetPhysicalDeviceToolPropertiesEXT = nullptr;
    // Hand-declared: the platform headers are not part of the build.
    PFN_vkVoidFunction CreateXcbSurfaceKHR = nullptr;
};
extern Api vk;

template <class T>
inline T sinit(VkStructureType t) {
    T s{};
    s.sType = t;
    return s;
}

// Hand-declared VkXcbSurfaceCreateInfoKHR (vulkan_xcb.h needs the xcb headers).
struct XcbSurfaceCreateInfo {
    VkStructureType sType;
    const void* pNext;
    VkFlags flags;
    void* connection;
    uint32_t window;
};

// ---- Validation counting ----------------------------------------------------------------------

struct DebugState {
    std::atomic<uint32_t> errors{0}, warnings{0};
    std::mutex mu;
    std::vector<std::string> first;  // first few error/warning messages
    void add(bool error, const std::string& msg);
};
extern DebugState g_debug;

// ---- RAII for arbitrary handles ---------------------------------------------------------------

class Ctx;

template <class H>
class Res {
public:
    Res() = default;
    Res(Ctx* c, H h, std::function<void(H)> d) : c_(c), h_(h), d_(std::move(d)) {}
    ~Res() { reset(); }
    Res(Res&& o) noexcept { *this = std::move(o); }
    Res& operator=(Res&& o) noexcept {
        if (this != &o) {
            reset();
            c_ = o.c_;
            h_ = o.h_;
            d_ = std::move(o.d_);
            o.h_ = H{};
            o.d_ = nullptr;
        }
        return *this;
    }
    Res(const Res&) = delete;
    Res& operator=(const Res&) = delete;
    void reset();
    H get() const { return h_; }
    operator H() const { return h_; }  // NOLINT: deliberate, so a Res can be passed to Vulkan calls
    H* ptr() { return &h_; }
    explicit operator bool() const { return d_ != nullptr; }

private:
    Ctx* c_ = nullptr;
    H h_{};
    std::function<void(H)> d_;
};

// ---- Buffers and images -----------------------------------------------------------------------

enum class Mem {
    Device,        // device local, preferably not host visible
    Upload,        // host visible, coherent preferred, uncached preferred (write-combined style)
    Readback,      // host visible, cached preferred
    HostCoherent,  // host visible + coherent
    HostNonCoh,    // host visible, not coherent (Skip when the device has no such type)
};

class Buf {
public:
    Buf() = default;
    ~Buf() { release(); }
    Buf(Buf&& o) noexcept { *this = std::move(o); }
    Buf& operator=(Buf&& o) noexcept;
    Buf(const Buf&) = delete;
    Buf& operator=(const Buf&) = delete;
    void release();
    uint32_t* u32() const { return static_cast<uint32_t*>(p); }
    bool coherent() const { return (flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0; }
    void flush(VkDeviceSize off = 0, VkDeviceSize len = VK_WHOLE_SIZE) const;       // no-op when coherent
    void invalidate(VkDeviceSize off = 0, VkDeviceSize len = VK_WHOLE_SIZE) const;  // no-op when coherent
    Ctx* c = nullptr;
    VkBuffer b = VK_NULL_HANDLE;
    VkDeviceMemory m = VK_NULL_HANDLE;
    VkDeviceSize size = 0, alloc = 0;
    uint32_t type = ~0u;
    VkMemoryPropertyFlags flags = 0;
    void* p = nullptr;  // persistently mapped (host visible kinds only)
    uint64_t addr = 0;  // buffer device address (bda buffers only)
};

class Img {
public:
    Img() = default;
    ~Img() { release(); }
    Img(Img&& o) noexcept { *this = std::move(o); }
    Img& operator=(Img&& o) noexcept;
    Img(const Img&) = delete;
    Img& operator=(const Img&) = delete;
    void release();
    Ctx* c = nullptr;
    VkImage i = VK_NULL_HANDLE;
    VkDeviceMemory m = VK_NULL_HANDLE;
    VkImageView v = VK_NULL_HANDLE;
    VkFormat fmt = VK_FORMAT_UNDEFINED;
    uint32_t w = 0, h = 0;
};

// ---- Context ----------------------------------------------------------------------------------

struct Opts {
    std::string out = "./";
    double op_timeout_s = 15.0;  // every fence/semaphore/acquire wait is bounded by this
    uint64_t seed = 1;
    bool windowed = false;
    uint32_t frames = 60;
    uint32_t width = 1280, height = 720;  // --width / --height: the window (xcb) and the headless-surface swapchain size
    bool frames_given = false;            // --frames was on the command line (afr_fullsize defaults to 300 frames otherwise)
    bool size_given = false;              // --width or --height was on the command line (else a scenario may ask for its own size)
    std::string surface_format = "unorm";  // --surface-format: unorm (B8G8R8A8 / R8G8B8A8_UNORM) or srgb (*_SRGB)
    std::string present_case = "plain";    // --present-case for present_static (scenarios.h)
    int device = -1;  // physical device index, -1 = auto (discrete, then integrated, then first)
    // --token: the afr_* frame loops learn that a frame finished from a timeline semaphore instead of their fence (P8 token
    // site): an empty batch right before each present signals frame k + 1, the top of frame k waits for k + 1 - depth.
    bool token = false;
    // --poll-counter (the stall lane, STALL.md): with --token, one vkGetSemaphoreCounterValue of the frame-end timeline right after the
    // frame-end signal of every frame device B owns (WDB_AFR_PATTERN, as --gpu-load-a/b): the poll then finds B behind A each time
    // (A has nothing to run in B's frames), as Cyberpunk 2077's polls did. A layer lag watch that ends only at a level poll degrades B.
    bool poll_counter = false;
    uint32_t poll_delay_us = 0;  // --poll-delay-us: wait this long after the frame-end signal before the poll (lavapipe: A's empty batch done)
    // --load: the afr_* frames repeat their clear (or quad) this many more times, same pixels, so that a frame is GPU-bound.
    uint32_t load = 0;
    uint32_t gpu_load = 2000;               // --gpu-load: afr_gpuload's loop iterations per pixel
    uint32_t content = 0;                   // --content (ruling 58): 0 none, 1 noise, 2 gradient, 3 scene (smoke_content.frag)
    uint32_t gpu_load_a = 2000;             // --gpu-load-a: afr_gpuload's iterations in frames A owns (default --gpu-load)
    uint32_t gpu_load_b = 2000;             // --gpu-load-b: the same in frames B owns under the layer's frame pattern (default --gpu-load)
    double calibrate_ms = 0;                // --calibrate: afr_gpuload picks both loads for about this GPU time per frame (0 = off)
    std::string present_mode;               // --present-mode: fifo | mailbox | immediate (afr_* swapchains; empty = fifo, afr_gpuload immediate)
    // afr_gamelike (sc_afr_gamelike.cpp): each cost scales on its own.
    uint32_t gl_draws = 3000;       // --gl-draws: small G-buffer draws per frame
    uint32_t gl_passes = 1;         // --gl-passes: full-screen lighting passes (1..16)
    double gl_gpu_ms = 0.0;         // --gl-gpu-ms: target GPU time per frame (fragment-loop iterations adapt to it; 0 = no extra cost)
    double gl_cpu_ms = 0.0;         // --gl-cpu-ms: busy CPU time per frame before recording
    uint32_t gl_threads = 1;        // --gl-threads: G-buffer recording threads (1 = inline; 2..8 = secondary command buffers)
    uint32_t gl_upload_mb = 4;      // --gl-upload-mb: streaming texture upload size (0 = none)
    uint32_t gl_upload_every = 4;   // --gl-upload-every: frames between uploads
    bool gl_history = true;         // --gl-history on|off: the temporal pass (an inter-frame dependency)
    bool gl_history_single = false;  // --gl-history single: one history image updated in place (ruling 66's own history)
    bool gl_history_pairs = false;   // --gl-history pairs: the ping-pong history restarted over two frames (ruling 68.10's own pairs)
    bool gl_expect_own = false;      // --gl-expect own: the self-check judges against the own-history picture (gamelike_logic.h GlOwnJudge)
    bool gl_static = false;          // --gl-static on: an image rendered once (frame 0) and read by every frame
    bool gl_mips = false;            // --gl-mips on: two mip-chain histories, read at the base level / the last level (ruling 65)
    uint32_t gl_drop_extra = 0;     // --gl-drop-extra <frame>: the depth history freed and destroyed then (fence waits only; review R1)
    uint32_t gl_hist_extra = 0;     // --gl-hist-extra 0..3: more cross-frame images (depth history, motion vectors, exposure)
    bool gl_rt_attachment = false;  // --gl-rt-layout attachment: G-buffer and lighting target rest in COLOR_ATTACHMENT between frames
    bool gl_batch_one = false;       // --gl-batch one: with --gl-split, the parts go into one batch of one submit (pair mode's split path)
    uint32_t gl_split = 0;           // --gl-split off|late|early (ruling 67): 0 one submit per frame, 1 late temporal pass, 2 early history read
    bool gl_hist_attachment = false; // --gl-hist-rest attachment: the ping-pong history targets rest in COLOR_ATTACHMENT between frames
    bool gl_load = false;  // --gl-load load: the lighting target and the history write keep their contents (LOAD) and draw over them (D3D12 / GL)
    uint32_t gl_iters = 0;          // --gl-iters: fixed lighting-loop iterations per pixel (the start value under --gl-gpu-ms)
    uint32_t gl_iters_b = 0;        // --gl-iters-b: the same for the frames B owns under WDB_AFR_PATTERN (0: gl_iters)
    bool gl_ring = true;            // --gl-ring on|off: draw data from a GPU buffer (on) or push constants (off: no buffer the GPU writes)
    bool gl_queries = true;         // --gl-queries on|off: the timestamp pair and the occlusion query
    bool gl_occl = true;            // --gl-queries ts (round 18c, bench 40.19): false = the timestamp pair WITHOUT the occlusion query
    bool gl_upload_second = false;  // --gl-upload-queue second: the streaming upload on a second queue of the same family
    bool gl_tex = false;            // --gl-tex on: the lighting samples the streamed texture into the checked texels (pair mode, PMR-9)
    bool gl_events = false;         // --gl-events on: the G-buffer's entry transition through vkCmdSetEvent / vkCmdWaitEvents (PMR-15)
    bool xq_odd = false;            // --xq-parity odd: afr_xqread's uploads in odd frames (card B's under ab: card A reads them)
    uint32_t xq_big_mb = 128;       // --xq-big-mb: afr_xqread's upload first copies this many MiB device-local to device-local (it delays
                                    // the other card's twin, so a read not ordered after the upload sees stale arguments; 0 = none)
    uint32_t gl_bufw = 0;           // --gl-bufw off|own|ts|conflict: 1 a buffer-writing dispatch in its own command buffer, 2 the same
                                    // with a timestamp pair, 3 the dispatch inside the frame's command buffer (ruling 60, PMR-1),
                                    // 4 readback: own cb + a copy of the buffer into host-visible memory (ruling 81c), 5 hvstore: own
                                    // cb, the storage buffer in host-visible memory (M1R-11)
    uint32_t gl_bufw_n = 1;         // --gl-bufw-n (round 18c, bench 40.19): buffer-writing dispatches per --gl-bufw recording (1..256)
    uint32_t gl_bufw_pipes = 1;     // --gl-bufw-pipes (round 18c): compute pipelines they cycle through (1..8; distinct VkPipeline objects)
    bool gl_bufw_variants = false;  // --gl-bufw-variants on (round 19, bench 40.20): pipeline i carries a specialization entry (an id the
                                    // shader does not use, value i): the same SPIR-V, a distinct pipeline hash for WDB_PAIR_PIPE_OWNER
    uint32_t gl_bufw_split = 0;     // --gl-bufw-split on (round 18d, bench 40.19): with --gl-bufw conflict, a second list (one dispatch into
                                    // a second buffer + its readback) first in the frame's batch: a small conflict the split splits.
                                    // 2 = --gl-bufw-split dispatch (round 19b, L19-1): the same list without the readback copy: no OWNER
                                    // work, so the driver leaves it whole (reason 6) unless WDB_PAIR_PIPE_OWNER names its pipeline
    bool no_bda = false;  // --no-bda: bufferDeviceAddress is not enabled (chaos exec: B executes on a cross-driver pair, H11)
};

struct QueueRef {
    uint32_t family = 0, index = 0, ts_bits = 0;
    VkQueueFlags flags = 0;
    VkQueue q = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
};

struct Caps {
    bool bda = false, timeline = false, dynrender = false, sync2 = false, host_query_reset = false;
    bool push_desc = false, mutable_desc = false, pipe_stats = false, occl_precise = false, int64 = false;
    bool swapchain = false;
    bool draw_indirect_first_instance = false;  // afr_xqread: the indirect argument selects the drawn entry by firstInstance
    bool bda_replay = false;  // bufferDeviceAddressCaptureReplay enabled (WDB_SMOKE_CAPTURE_REPLAY=1, scenario bda_capture)
    // WDB_SMOKE_BINDLESS=1 (scenario afr_dep_bindless): bufferDeviceAddress NOT enabled, and partially bound, update-after-bind
    // sampled-image descriptor arrays with dynamic indexing enabled when the device has them.
    bool bindless = false;
    // Ruling 61 (scenario sparse): sparseBinding + sparseResidencyImage2D enabled when the device offers them (under the WDB layer
    // only when it shows sparse: WDB_SPARSE=mirror and A and B agree); sparse_buffer: sparseResidencyBuffer as well.
    bool sparse_image = false, sparse_buffer = false;
    // WDB_SMOKE_ACCEL=1 (scenario afr_accel, pair mode round 5): VK_KHR_acceleration_structure (+ deferred_host_operations) with
    // accelerationStructure and bufferDeviceAddress enabled when the device shows them
    bool accel = false;
    // pair mode stage 0 (scenario afr_split, WDB_SMOKE_ACCEL=1): VK_KHR_ray_query (rayQuery) and VK_KHR_ray_tracing_pipeline
    // (rayTracingPipeline) enabled with the structures when the device shows them
    bool ray_query = false, rt_pipe = false;
    // pair mode round 12 (scenario afr_descbuf, WDB_SMOKE_DESCBUF=hv|dev): VK_EXT_descriptor_buffer with descriptorBuffer and
    // bufferDeviceAddress enabled when the device shows it (under the WDB pair layer only with WDB_PAIR_SHOW=descriptor_buffer)
    bool descbuf = false;
    uint32_t api = 0;
};

class NativeWindow;

class Ctx {
public:
    Ctx() = default;
    ~Ctx();
    Ctx(const Ctx&) = delete;
    Ctx& operator=(const Ctx&) = delete;

    // Creates the instance (+ debug messenger), picks the device, creates the device and queues. Throws Skip when
    // no usable device exists. `want_window` adds the surface extensions and opens the native window.
    void init(const Opts& o, bool want_window);
    // Destroys everything (device first). Safe after a poisoned wait: driver teardown is then skipped.
    void shutdown();
    // Called by RAII releases while an exception unwinds (std::uncaught_exceptions() > 0): a scenario that throws mid-frame
    // (expect_ok) would otherwise free buffers and images that frames still in flight use. One vkDeviceWaitIdle; skipped
    // when the device is poisoned (a wait timed out: it may never return). Known gap, left as is: vkDeviceWaitIdle needs every
    // queue of the device externally synchronised, but a multi-threaded scenario (mt_submit) may still be submitting from
    // another thread while this one unwinds; the scenarios join their threads before throwing, so it has not been seen.
    void idle_for_unwind();
    void print_diag(const char* prefix);  // the one-off diagnostics header
    std::string device_line() const;     // one line for failure output

    bool has_dev_ext(const char* e) const { return enabled.count(e) != 0; }
    int find_type(uint32_t bits, VkMemoryPropertyFlags req, VkMemoryPropertyFlags forbid, VkMemoryPropertyFlags prefer = 0) const;
    std::string describe_type(uint32_t idx) const;

    // Objects (all RAII).
    Buf buffer(VkDeviceSize size, VkBufferUsageFlags usage, Mem kind, bool bda = false);
    // round 12b: kind Upload / Readback / Host*: a host-visible memory type (L3's host-visible images); Device (default) as before
    Img image2d(uint32_t w, uint32_t h, VkFormat fmt, VkImageUsageFlags usage, Mem kind = Mem::Device);
    Res<VkShaderModule> shader(const uint32_t* spv, size_t bytes);
    Res<VkDescriptorSetLayout> set_layout(const std::vector<VkDescriptorSetLayoutBinding>& b, VkDescriptorSetLayoutCreateFlags f = 0,
                                          const void* pnext = nullptr);
    Res<VkPipelineLayout> pipe_layout(const std::vector<VkDescriptorSetLayout>& sets, const std::vector<VkPushConstantRange>& pc);
    Res<VkPipeline> compute_pipe(VkShaderModule sm, VkPipelineLayout layout, const VkSpecializationInfo* spec = nullptr,
                                 VkPipelineCache cache = VK_NULL_HANDLE);
    Res<VkDescriptorPool> desc_pool(uint32_t max_sets, const std::vector<VkDescriptorPoolSize>& sizes,
                                    VkDescriptorPoolCreateFlags f = 0, const void* pnext = nullptr);
    VkDescriptorSet alloc_set(VkDescriptorPool p, VkDescriptorSetLayout l);
    Res<VkFence> fence(bool signalled = false);
    Res<VkSemaphore> semaphore(bool timeline = false, uint64_t initial = 0);
    Res<VkSampler> sampler(VkFilter f = VK_FILTER_NEAREST);
    Res<VkQueryPool> query_pool(VkQueryType t, uint32_t count, VkQueryPipelineStatisticFlags stats = 0);
    Res<VkCommandPool> cmd_pool(uint32_t family, VkCommandPoolCreateFlags f = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT);
    template <class H, class D>
    Res<H> own(H h, D del) {
        return Res<H>(this, h, std::function<void(H)>(del));
    }
    void name(VkObjectType t, uint64_t h, const char* n);

    // Commands.
    VkCommandBuffer alloc_cb(VkCommandPool pool, VkCommandBufferLevel lvl = VK_COMMAND_BUFFER_LEVEL_PRIMARY);
    VkCommandBuffer alloc_cb(const QueueRef& q, VkCommandBufferLevel lvl = VK_COMMAND_BUFFER_LEVEL_PRIMARY) { return alloc_cb(q.pool, lvl); }
    void begin(VkCommandBuffer cb, VkCommandBufferUsageFlags f = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
               const VkCommandBufferInheritanceInfo* inh = nullptr);
    void end(VkCommandBuffer cb);
    void mem_barrier(VkCommandBuffer cb);  // everything -> everything
    void transition(VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to);
    void submit(const QueueRef& q, const VkSubmitInfo& si, VkFence f = VK_NULL_HANDLE);
    void submit_cb(const QueueRef& q, VkCommandBuffer cb, VkFence f = VK_NULL_HANDLE);
    void submit_wait(const QueueRef& q, VkCommandBuffer cb, const char* what);  // own fence, bounded wait
    void submit_wait(VkCommandBuffer cb, const char* what) { submit_wait(Q(), cb, what); }
    void wait_fence(VkFence f, const char* what);  // TimeoutError (poisons) on expiry
    void wait_timeline(VkSemaphore s, uint64_t v, const char* what);

    const QueueRef& Q(size_t i = 0) const { return queues.at(i); }

    // State (public for the scenarios).
    Opts opt;
    Caps caps;
    VkInstance inst = VK_NULL_HANDLE;
    VkPhysicalDevice pd = VK_NULL_HANDLE;
    VkDevice dev = VK_NULL_HANDLE;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    std::set<std::string> inst_exts, enabled, dev_exts;
    std::vector<QueueRef> queues;  // [0] graphics+compute; then a 2nd queue of that family; then another family
    bool second_queue_same_family = false;  // queues[1] is on queues[0].family
    std::vector<uint32_t> concurrent_families;  // when non-empty buffers are created VK_SHARING_MODE_CONCURRENT
    VkPhysicalDeviceProperties props{};
    VkPhysicalDeviceMemoryProperties mem{};
    VkPhysicalDeviceVulkan11Properties p11{};
    VkPhysicalDeviceVulkan12Properties p12{};
    uint32_t pci[4] = {0, 0, 0, 0};
    bool has_pci = false;
    std::vector<std::string> tools;
    bool vvl_loaded = false;
    bool poisoned = false;
    // WDB_SMOKE_PAIR_FRAMES=1 (the lavapipe bench's pair-mode steps only, with the pair mock as the driver): every submit made through
    // submit() and every present of the afr scenarios carries a VkPairTestFrameWDB with this frame number (layer/pair/pair_test_frame.h),
    // so the mock checks the layer's tags against the program's own frames. A scenario sets it to k at the start of its frame k.
    uint64_t pair_frame = 0;
    // Set by a scenario that keeps pair_frame up to date (run_afr: afr_clear / afr_draw / afr_gpuload ...; afr_gamelike). Other
    // scenarios count their frames their own way: their submits and presents carry no frame id (the mock counts them noframe=).
    bool pair_frames = false;
    // `next` with a VkPairTestFrameWDB in front (stored in *slot) when WDB_SMOKE_PAIR_FRAMES=1, else `next`.
    const void* pair_chain(const void* next, VkPairTestFrameWDB* slot) const;
    // Stage 3 of the protocol: the same for one submit batch, stating its waits and signals (values from its
    // VkTimelineSemaphoreSubmitInfo) and a batch number unique in the process; `frame` instead of pair_frame (threads of their own).
    const void* pair_chain_batch(const VkSubmitInfo& si, VkPairTestFrameWDB* slot) const;
    const void* pair_chain_batch2(const VkSubmitInfo2& si, VkPairTestFrameWDB* slot, uint64_t frame, std::vector<VkSemaphore>& sems,
                                  std::vector<uint64_t>& vals) const;
    bool pair_frames_on() const;  // WDB_SMOKE_PAIR_FRAMES=1
    // WDB_SMOKE_EXIT_NO_IDLE=1 (set by a scenario at its end, ruling 57's teardown case): from then on no object is destroyed and
    // nothing is idled; shutdown calls vkDestroyDevice at once (the layer's work may still be in flight) and reports how long it took.
    bool exit_no_idle = false;
    uint64_t op_timeout_ns = 15ull * 1000 * 1000 * 1000;
    NativeWindow* window = nullptr;
    std::string surface_kind;  // "xcb", "headless" or ""
    // One line "SMOKE_EXTENT scenario=.. requested=WxH window=WxH surface=WxH match=0|1" (+ MISMATCH note): what a swapchain got.
    void report_extent(const char* scenario, VkExtent2D surface_extent);
    VkSurfaceKHR make_surface();  // Skip when no surface platform is available
    // A second surface: on a new w x h window at (x, y) with xcb, else another headless surface. Destroyed at shutdown.
    VkSurfaceKHR make_extra_surface(int16_t x, int16_t y, uint32_t w, uint32_t h);
    std::vector<NativeWindow*> extra_windows;
    std::vector<VkSurfaceKHR> extra_surfaces;

private:
    void create_instance(bool want_window);
    void pick_device();
    void create_device(bool want_window);
    VkDebugUtilsMessengerEXT messenger_ = VK_NULL_HANDLE;
    bool instance_loaded_ = false;
    std::vector<VkExtensionProperties> inst_ext_props_;
    std::vector<std::string> inst_layers_;
};

template <class H>
void Res<H>::reset() {
    if (d_) {
        if (c_ && std::uncaught_exceptions() > 0) c_->idle_for_unwind();
        if (!(c_ && (c_->poisoned || c_->exit_no_idle))) d_(h_);
        d_ = nullptr;
    }
    h_ = H{};
}

// Loads libvulkan.so.1 and the global entry points (once per process). Throws std::runtime_error.
void load_loader();

// Pixel / word readback helper: records a copy of an RGBA8 image to a host buffer, submits and waits.
void read_back_image(Ctx& c, const Img& img, VkImageLayout layout, Buf& dst);

}  // namespace smoke
