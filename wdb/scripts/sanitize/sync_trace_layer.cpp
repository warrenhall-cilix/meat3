// VK_LAYER_WDB_sync_trace: a pass-through Vulkan layer for the validation benches (docs/SANITIZE.md section 4.1). Listed in
// VK_INSTANCE_LAYERS before VK_LAYER_KHRONOS_validation, the loader puts it below the implicit WDB and above the validation
// layer, so it writes down exactly the call sequence the validation layer validates and the driver receives, with the
// validation layer's handle values: the application's calls as WDB forwards them and WDB's own calls (the forward submit,
// the present thread's copy-ins and real presents, the HUD). scripts/sanitize/vvl_check.py reads the trace to decide
// whether a synchronisation message is one of the documented exceptions (scripts/sanitize/vvl-exceptions.tsv).
//
// Built by the benches with the system compiler (one file, no project dependency):
//   g++ -O1 -shared -fPIC -fvisibility=hidden -I third_party/Vulkan-Headers/include scripts/sanitize/sync_trace_layer.cpp -o ...
// Output: $WDB_SYNC_TRACE (a file; nothing is written when it is unset).
//
// Line format: "<n> <ns> T<tid>/<thread name> <KIND> <fields>", one line per call, in one global order (one mutex):
//   SUBMIT q=<h> fence=<h> batch=<i> wait=<sem>@<stage hex>,... cbs=<cb>,... signal=<sem>,...   before the call
//   PRESENT q=<h> wait=<sem>,... sc=<h> idx=<i> [sc=<h> idx=<i> ...]                                before the call
//   ACQUIRE sc=<h> timeout=<ns> sem=<h> fence=<h> r=<VkResult> idx=<i>                               after the call (successful only)
//   BEGIN cb=<h> / BARRIER cb=<h> src=<hex> dst=<hex> img=<h> <old>-><new> sa=<hex> da=<hex>          at record time
//     (vkCmdPipelineBarrier and vkCmdPipelineBarrier2 / 2KHR alike; the stage and access masks of the latter are 64-bit)
//   ATTACH cb=<h> img=<h> via=<renderpass|renderpass2|rendering>                                      at record time: an image
//     used as an attachment of a render pass (its load, store and layout transitions write it) or of dynamic rendering
//   VIEW view=<h> img=<h> / FRAMEBUFFER fb=<h> views=<view>,...                                       when created (no output;
//     kept in memory to name ATTACH's images)
//   IMAGES sc=<h> images=<img>,...                                                                    after vkGetSwapchainImagesKHR
//   WAITFENCES ok <f>,... all=<0|1> / FENCESTATUS ok <f> / RESETFENCES <f>,... / QUEUEWAITIDLE <q> / DEVICEWAITIDLE
// Submits and presents are written before they are passed down and acquires after they return, so an acquire of image i
// (which the driver can only return after the real present of i) is always written after that present, and a submit is
// written before anything that waits for its signal. Calls on one queue are ordered by WDB's queue mutex.
#include <vulkan/vk_layer.h>
#include <vulkan/vulkan.h>

#include <pthread.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

// Never destroyed: calls can still arrive from other threads while the process runs its static destructors.
std::mutex& g_mu = *new std::mutex;
FILE* g_log = nullptr;
bool g_log_tried = false;
unsigned long g_seq = 0;  // under g_mu

struct Inst {
    PFN_vkGetInstanceProcAddr gipa = nullptr;
};
struct Dev {
    PFN_vkGetDeviceProcAddr gdpa = nullptr;
    PFN_vkQueueSubmit QueueSubmit = nullptr;
    PFN_vkQueueSubmit2 QueueSubmit2 = nullptr;
    PFN_vkQueuePresentKHR QueuePresentKHR = nullptr;
    PFN_vkAcquireNextImageKHR AcquireNextImageKHR = nullptr;
    PFN_vkAcquireNextImage2KHR AcquireNextImage2KHR = nullptr;
    PFN_vkWaitForFences WaitForFences = nullptr;
    PFN_vkGetFenceStatus GetFenceStatus = nullptr;
    PFN_vkResetFences ResetFences = nullptr;
    PFN_vkQueueWaitIdle QueueWaitIdle = nullptr;
    PFN_vkDeviceWaitIdle DeviceWaitIdle = nullptr;
    PFN_vkDestroyDevice DestroyDevice = nullptr;
    PFN_vkBeginCommandBuffer BeginCommandBuffer = nullptr;
    PFN_vkCmdPipelineBarrier CmdPipelineBarrier = nullptr;
    PFN_vkCmdPipelineBarrier2 CmdPipelineBarrier2 = nullptr;
    PFN_vkCreateImageView CreateImageView = nullptr;
    PFN_vkCreateFramebuffer CreateFramebuffer = nullptr;
    PFN_vkCmdBeginRenderPass CmdBeginRenderPass = nullptr;
    PFN_vkCmdBeginRenderPass2 CmdBeginRenderPass2 = nullptr;
    PFN_vkCmdBeginRendering CmdBeginRendering = nullptr;
    PFN_vkGetSwapchainImagesKHR GetSwapchainImagesKHR = nullptr;
};
// Keyed by the loader's dispatch pointer (the first word of every dispatchable handle). Entries are never freed, so a
// reference stays valid while another thread inserts.
std::unordered_map<void*, Inst>& g_inst = *new std::unordered_map<void*, Inst>;
std::unordered_map<void*, Dev*>& g_dev = *new std::unordered_map<void*, Dev*>;
Dev g_none;
// Image views and framebuffers, by handle, to name the images of ATTACH lines (under g_mu; never freed: a handle value the
// driver reuses simply overwrites its entry).
std::unordered_map<uint64_t, uint64_t>& g_view_img = *new std::unordered_map<uint64_t, uint64_t>;
std::unordered_map<uint64_t, std::vector<uint64_t>>& g_fb_views = *new std::unordered_map<uint64_t, std::vector<uint64_t>>;

void* key(const void* h) { return *static_cast<void* const*>(h); }
const Dev& dev_of(const void* h) {
    std::lock_guard<std::mutex> l(g_mu);
    auto it = g_dev.find(key(h));
    return it == g_dev.end() ? g_none : *it->second;
}
template <typename T>
unsigned long long hx(T h) {
    return static_cast<unsigned long long>((uint64_t)(h));
}

// A bounded line buffer: appends silently stop at the end.
struct Line {
    char b[16384];
    size_t n = 0;
    void add(const char* fmt, ...) __attribute__((format(printf, 2, 3))) {
        if (n >= sizeof b - 1) return;
        va_list ap;
        va_start(ap, fmt);
        const int w = vsnprintf(b + n, sizeof b - n, fmt, ap);
        va_end(ap);
        if (w > 0) n = std::min(sizeof b - 1, n + static_cast<size_t>(w));
    }
};

void emit(const Line& line) {
    char name[32] = "?";
    pthread_getname_np(pthread_self(), name, sizeof name);
    for (char* c = name; *c; ++c)
        if (*c == ' ') *c = '_';
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    std::lock_guard<std::mutex> l(g_mu);
    if (!g_log_tried) {
        g_log_tried = true;
        const char* p = getenv("WDB_SYNC_TRACE");
        if (p && *p) g_log = fopen(p, "w");
    }
    if (!g_log) return;
    fprintf(g_log, "%lu %llu T%ld/%s %.*s\n", g_seq++, t.tv_sec * 1000000000ull + t.tv_nsec, static_cast<long>(syscall(SYS_gettid)), name,
            static_cast<int>(line.n), line.b);
    fflush(g_log);
}

VKAPI_ATTR VkResult VKAPI_CALL QueueSubmit(VkQueue q, uint32_t n, const VkSubmitInfo* s, VkFence f) {
    const Dev& d = dev_of(q);
    for (uint32_t i = 0; i < n; ++i) {
        Line l;
        l.add("SUBMIT q=0x%llx fence=0x%llx batch=%u wait=", hx(q), hx(f), i);
        for (uint32_t k = 0; k < s[i].waitSemaphoreCount; ++k) l.add("0x%llx@%x,", hx(s[i].pWaitSemaphores[k]), s[i].pWaitDstStageMask[k]);
        l.add(" cbs=");
        for (uint32_t k = 0; k < s[i].commandBufferCount; ++k) l.add("0x%llx,", hx(s[i].pCommandBuffers[k]));
        l.add(" signal=");
        for (uint32_t k = 0; k < s[i].signalSemaphoreCount; ++k) l.add("0x%llx,", hx(s[i].pSignalSemaphores[k]));
        emit(l);
    }
    return d.QueueSubmit(q, n, s, f);
}
VKAPI_ATTR VkResult VKAPI_CALL QueueSubmit2(VkQueue q, uint32_t n, const VkSubmitInfo2* s, VkFence f) {
    const Dev& d = dev_of(q);
    for (uint32_t i = 0; i < n; ++i) {
        Line l;
        l.add("SUBMIT q=0x%llx fence=0x%llx batch=%u wait=", hx(q), hx(f), i);
        for (uint32_t k = 0; k < s[i].waitSemaphoreInfoCount; ++k)
            l.add("0x%llx@%llx,", hx(s[i].pWaitSemaphoreInfos[k].semaphore), static_cast<unsigned long long>(s[i].pWaitSemaphoreInfos[k].stageMask));
        l.add(" cbs=");
        for (uint32_t k = 0; k < s[i].commandBufferInfoCount; ++k) l.add("0x%llx,", hx(s[i].pCommandBufferInfos[k].commandBuffer));
        l.add(" signal=");
        for (uint32_t k = 0; k < s[i].signalSemaphoreInfoCount; ++k) l.add("0x%llx,", hx(s[i].pSignalSemaphoreInfos[k].semaphore));
        emit(l);
    }
    return d.QueueSubmit2(q, n, s, f);
}
VKAPI_ATTR VkResult VKAPI_CALL QueuePresentKHR(VkQueue q, const VkPresentInfoKHR* p) {
    const Dev& d = dev_of(q);
    Line l;
    l.add("PRESENT q=0x%llx wait=", hx(q));
    for (uint32_t k = 0; k < p->waitSemaphoreCount; ++k) l.add("0x%llx,", hx(p->pWaitSemaphores[k]));
    for (uint32_t k = 0; k < p->swapchainCount; ++k) l.add(" sc=0x%llx idx=%u", hx(p->pSwapchains[k]), p->pImageIndices[k]);
    emit(l);
    return d.QueuePresentKHR(q, p);
}
void log_acquire(VkSwapchainKHR sc, uint64_t t, VkSemaphore s, VkFence f, VkResult r, uint32_t idx) {
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) return;
    Line l;
    l.add("ACQUIRE sc=0x%llx timeout=%llu sem=0x%llx fence=0x%llx r=%d idx=%u", hx(sc), static_cast<unsigned long long>(t), hx(s), hx(f), r, idx);
    emit(l);
}
VKAPI_ATTR VkResult VKAPI_CALL AcquireNextImageKHR(VkDevice dv, VkSwapchainKHR sc, uint64_t t, VkSemaphore s, VkFence f, uint32_t* idx) {
    const VkResult r = dev_of(dv).AcquireNextImageKHR(dv, sc, t, s, f, idx);
    log_acquire(sc, t, s, f, r, *idx);
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL AcquireNextImage2KHR(VkDevice dv, const VkAcquireNextImageInfoKHR* ai, uint32_t* idx) {
    const VkResult r = dev_of(dv).AcquireNextImage2KHR(dv, ai, idx);
    log_acquire(ai->swapchain, ai->timeout, ai->semaphore, ai->fence, r, *idx);
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL WaitForFences(VkDevice dv, uint32_t n, const VkFence* f, VkBool32 all, uint64_t t) {
    const VkResult r = dev_of(dv).WaitForFences(dv, n, f, all, t);
    if (r == VK_SUCCESS) {
        Line l;
        l.add("WAITFENCES ok ");
        for (uint32_t k = 0; k < n; ++k) l.add("0x%llx,", hx(f[k]));
        l.add(" all=%u", all ? 1u : 0u);
        emit(l);
    }
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL GetFenceStatus(VkDevice dv, VkFence f) {
    const VkResult r = dev_of(dv).GetFenceStatus(dv, f);
    if (r == VK_SUCCESS) {
        Line l;
        l.add("FENCESTATUS ok 0x%llx", hx(f));
        emit(l);
    }
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL ResetFences(VkDevice dv, uint32_t n, const VkFence* f) {
    Line l;
    l.add("RESETFENCES ");
    for (uint32_t k = 0; k < n; ++k) l.add("0x%llx,", hx(f[k]));
    emit(l);
    return dev_of(dv).ResetFences(dv, n, f);
}
VKAPI_ATTR VkResult VKAPI_CALL QueueWaitIdle(VkQueue q) {
    const VkResult r = dev_of(q).QueueWaitIdle(q);
    Line l;
    l.add("QUEUEWAITIDLE 0x%llx", hx(q));
    emit(l);
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL DeviceWaitIdle(VkDevice dv) {
    const VkResult r = dev_of(dv).DeviceWaitIdle(dv);
    Line l;
    l.add("DEVICEWAITIDLE");
    emit(l);
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL BeginCommandBuffer(VkCommandBuffer cb, const VkCommandBufferBeginInfo* bi) {
    Line l;
    l.add("BEGIN cb=0x%llx", hx(cb));
    emit(l);
    return dev_of(cb).BeginCommandBuffer(cb, bi);
}
VKAPI_ATTR void VKAPI_CALL CmdPipelineBarrier(VkCommandBuffer cb, VkPipelineStageFlags src, VkPipelineStageFlags dst, VkDependencyFlags df, uint32_t nm,
                                              const VkMemoryBarrier* m, uint32_t nb, const VkBufferMemoryBarrier* bb, uint32_t ni,
                                              const VkImageMemoryBarrier* ib) {
    for (uint32_t k = 0; k < ni; ++k) {
        Line l;
        l.add("BARRIER cb=0x%llx src=0x%x dst=0x%x img=0x%llx %d->%d sa=0x%x da=0x%x", hx(cb), src, dst, hx(ib[k].image), ib[k].oldLayout,
              ib[k].newLayout, ib[k].srcAccessMask, ib[k].dstAccessMask);
        emit(l);
    }
    dev_of(cb).CmdPipelineBarrier(cb, src, dst, df, nm, m, nb, bb, ni, ib);
}
VKAPI_ATTR void VKAPI_CALL CmdPipelineBarrier2(VkCommandBuffer cb, const VkDependencyInfo* di) {
    for (uint32_t k = 0; di && k < di->imageMemoryBarrierCount; ++k) {
        const VkImageMemoryBarrier2& b = di->pImageMemoryBarriers[k];
        Line l;
        l.add("BARRIER cb=0x%llx src=0x%llx dst=0x%llx img=0x%llx %d->%d sa=0x%llx da=0x%llx", hx(cb), hx(b.srcStageMask), hx(b.dstStageMask),
              hx(b.image), b.oldLayout, b.newLayout, hx(b.srcAccessMask), hx(b.dstAccessMask));
        emit(l);
    }
    dev_of(cb).CmdPipelineBarrier2(cb, di);
}
VKAPI_ATTR VkResult VKAPI_CALL CreateImageView(VkDevice dv, const VkImageViewCreateInfo* ci, const VkAllocationCallbacks* a, VkImageView* v) {
    const VkResult r = dev_of(dv).CreateImageView(dv, ci, a, v);
    if (r == VK_SUCCESS) {
        std::lock_guard<std::mutex> l(g_mu);
        g_view_img[hx(*v)] = hx(ci->image);
    }
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL CreateFramebuffer(VkDevice dv, const VkFramebufferCreateInfo* ci, const VkAllocationCallbacks* a, VkFramebuffer* fb) {
    const VkResult r = dev_of(dv).CreateFramebuffer(dv, ci, a, fb);
    if (r == VK_SUCCESS) {
        std::vector<uint64_t> views;
        if (!(ci->flags & VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT))
            for (uint32_t k = 0; k < ci->attachmentCount; ++k) views.push_back(hx(ci->pAttachments[k]));
        std::lock_guard<std::mutex> l(g_mu);
        g_fb_views[hx(*fb)] = std::move(views);
    }
    return r;
}
// One ATTACH line per attachment image: the framebuffer's views, or an imageless framebuffer's VkRenderPassAttachmentBeginInfo.
void attach_lines(VkCommandBuffer cb, const VkRenderPassBeginInfo* bi, const char* via) {
    std::vector<uint64_t> views;
    for (auto* p = static_cast<const VkBaseInStructure*>(bi->pNext); p; p = p->pNext)
        if (p->sType == VK_STRUCTURE_TYPE_RENDER_PASS_ATTACHMENT_BEGIN_INFO) {
            auto* ab = reinterpret_cast<const VkRenderPassAttachmentBeginInfo*>(p);
            for (uint32_t k = 0; k < ab->attachmentCount; ++k) views.push_back(hx(ab->pAttachments[k]));
        }
    std::vector<uint64_t> imgs;
    {
        std::lock_guard<std::mutex> l(g_mu);
        if (views.empty()) {
            auto it = g_fb_views.find(hx(bi->framebuffer));
            if (it != g_fb_views.end()) views = it->second;
        }
        for (uint64_t v : views) {
            auto it = g_view_img.find(v);
            if (it != g_view_img.end()) imgs.push_back(it->second);
        }
    }
    for (uint64_t img : imgs) {
        Line l;
        l.add("ATTACH cb=0x%llx img=0x%llx via=%s", hx(cb), static_cast<unsigned long long>(img), via);
        emit(l);
    }
}
VKAPI_ATTR void VKAPI_CALL CmdBeginRenderPass(VkCommandBuffer cb, const VkRenderPassBeginInfo* bi, VkSubpassContents c) {
    if (bi) attach_lines(cb, bi, "renderpass");
    dev_of(cb).CmdBeginRenderPass(cb, bi, c);
}
VKAPI_ATTR void VKAPI_CALL CmdBeginRenderPass2(VkCommandBuffer cb, const VkRenderPassBeginInfo* bi, const VkSubpassBeginInfo* si) {
    if (bi) attach_lines(cb, bi, "renderpass2");
    dev_of(cb).CmdBeginRenderPass2(cb, bi, si);
}
VKAPI_ATTR void VKAPI_CALL CmdBeginRendering(VkCommandBuffer cb, const VkRenderingInfo* ri) {
    std::vector<uint64_t> imgs;
    {
        std::lock_guard<std::mutex> l(g_mu);
        auto add = [&](const VkRenderingAttachmentInfo* a) {
            if (!a || !a->imageView) return;
            auto it = g_view_img.find(hx(a->imageView));
            if (it != g_view_img.end()) imgs.push_back(it->second);
        };
        for (uint32_t k = 0; ri && k < ri->colorAttachmentCount; ++k) add(&ri->pColorAttachments[k]);
        if (ri) {
            add(ri->pDepthAttachment);
            add(ri->pStencilAttachment);
        }
    }
    for (uint64_t img : imgs) {
        Line l;
        l.add("ATTACH cb=0x%llx img=0x%llx via=rendering", hx(cb), static_cast<unsigned long long>(img));
        emit(l);
    }
    dev_of(cb).CmdBeginRendering(cb, ri);
}
VKAPI_ATTR VkResult VKAPI_CALL GetSwapchainImagesKHR(VkDevice dv, VkSwapchainKHR sc, uint32_t* n, VkImage* img) {
    const VkResult r = dev_of(dv).GetSwapchainImagesKHR(dv, sc, n, img);
    if (img && (r == VK_SUCCESS || r == VK_INCOMPLETE)) {
        Line l;
        l.add("IMAGES sc=0x%llx images=", hx(sc));
        for (uint32_t k = 0; k < *n; ++k) l.add("0x%llx,", hx(img[k]));
        emit(l);
    }
    return r;
}
VKAPI_ATTR void VKAPI_CALL DestroyDevice(VkDevice dv, const VkAllocationCallbacks* a) {
    const PFN_vkDestroyDevice destroy = dev_of(dv).DestroyDevice;
    if (destroy) destroy(dv, a);
}

PFN_vkVoidFunction own_device_fn(const char* n) {
#define F(x) \
    if (!strcmp(n, "vk" #x)) return reinterpret_cast<PFN_vkVoidFunction>(x);
    F(QueueSubmit) F(QueueSubmit2) F(QueuePresentKHR) F(AcquireNextImageKHR) F(AcquireNextImage2KHR) F(WaitForFences) F(GetFenceStatus)
    F(ResetFences) F(QueueWaitIdle) F(DeviceWaitIdle) F(DestroyDevice) F(BeginCommandBuffer) F(CmdPipelineBarrier) F(GetSwapchainImagesKHR)
    F(CmdPipelineBarrier2) F(CreateImageView) F(CreateFramebuffer) F(CmdBeginRenderPass) F(CmdBeginRenderPass2) F(CmdBeginRendering)
#undef F
    if (!strcmp(n, "vkQueueSubmit2KHR")) return reinterpret_cast<PFN_vkVoidFunction>(QueueSubmit2);
    if (!strcmp(n, "vkCmdPipelineBarrier2KHR")) return reinterpret_cast<PFN_vkVoidFunction>(CmdPipelineBarrier2);
    if (!strcmp(n, "vkCmdBeginRenderPass2KHR")) return reinterpret_cast<PFN_vkVoidFunction>(CmdBeginRenderPass2);
    if (!strcmp(n, "vkCmdBeginRenderingKHR")) return reinterpret_cast<PFN_vkVoidFunction>(CmdBeginRendering);
    return nullptr;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL GetDeviceProcAddr(VkDevice dv, const char* n);

VKAPI_ATTR VkResult VKAPI_CALL CreateDevice(VkPhysicalDevice pd, const VkDeviceCreateInfo* ci, const VkAllocationCallbacks* a, VkDevice* out) {
    auto* li = const_cast<VkLayerDeviceCreateInfo*>(static_cast<const VkLayerDeviceCreateInfo*>(ci->pNext));
    while (li && !(li->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO && li->function == VK_LAYER_LINK_INFO))
        li = const_cast<VkLayerDeviceCreateInfo*>(static_cast<const VkLayerDeviceCreateInfo*>(li->pNext));
    if (!li) return VK_ERROR_INITIALIZATION_FAILED;
    const PFN_vkGetInstanceProcAddr gipa = li->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    const PFN_vkGetDeviceProcAddr gdpa = li->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    li->u.pLayerInfo = li->u.pLayerInfo->pNext;
    auto create = reinterpret_cast<PFN_vkCreateDevice>(gipa(VK_NULL_HANDLE, "vkCreateDevice"));
    const VkResult r = create(pd, ci, a, out);
    if (r != VK_SUCCESS) return r;
    Dev* d = new Dev;
    d->gdpa = gdpa;
#define G(x) d->x = reinterpret_cast<PFN_vk##x>(gdpa(*out, "vk" #x));
    G(QueueSubmit) G(QueueSubmit2) G(QueuePresentKHR) G(AcquireNextImageKHR) G(AcquireNextImage2KHR) G(WaitForFences) G(GetFenceStatus)
    G(ResetFences) G(QueueWaitIdle) G(DeviceWaitIdle) G(DestroyDevice) G(BeginCommandBuffer) G(CmdPipelineBarrier) G(GetSwapchainImagesKHR)
    G(CmdPipelineBarrier2) G(CreateImageView) G(CreateFramebuffer) G(CmdBeginRenderPass) G(CmdBeginRenderPass2) G(CmdBeginRendering)
#undef G
    if (!d->QueueSubmit2) d->QueueSubmit2 = reinterpret_cast<PFN_vkQueueSubmit2>(gdpa(*out, "vkQueueSubmit2KHR"));
    if (!d->CmdPipelineBarrier2) d->CmdPipelineBarrier2 = reinterpret_cast<PFN_vkCmdPipelineBarrier2>(gdpa(*out, "vkCmdPipelineBarrier2KHR"));
    if (!d->CmdBeginRenderPass2) d->CmdBeginRenderPass2 = reinterpret_cast<PFN_vkCmdBeginRenderPass2>(gdpa(*out, "vkCmdBeginRenderPass2KHR"));
    if (!d->CmdBeginRendering) d->CmdBeginRendering = reinterpret_cast<PFN_vkCmdBeginRendering>(gdpa(*out, "vkCmdBeginRenderingKHR"));
    {
        std::lock_guard<std::mutex> l(g_mu);
        g_dev[key(*out)] = d;
    }
    Line l;
    l.add("CREATEDEVICE 0x%llx", hx(*out));
    emit(l);
    return r;
}
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL GetDeviceProcAddr(VkDevice dv, const char* n) {
    if (!strcmp(n, "vkGetDeviceProcAddr")) return reinterpret_cast<PFN_vkVoidFunction>(GetDeviceProcAddr);
    const Dev& d = dev_of(dv);
    if (!d.gdpa) return nullptr;
    PFN_vkVoidFunction next = d.gdpa(dv, n);
    if (!next) return nullptr;  // not enabled below us: neither are we
    if (PFN_vkVoidFunction f = own_device_fn(n)) return f;
    return next;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL GetInstanceProcAddr(VkInstance in, const char* n);

VKAPI_ATTR VkResult VKAPI_CALL CreateInstance(const VkInstanceCreateInfo* ci, const VkAllocationCallbacks* a, VkInstance* out) {
    auto* li = const_cast<VkLayerInstanceCreateInfo*>(static_cast<const VkLayerInstanceCreateInfo*>(ci->pNext));
    while (li && !(li->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO && li->function == VK_LAYER_LINK_INFO))
        li = const_cast<VkLayerInstanceCreateInfo*>(static_cast<const VkLayerInstanceCreateInfo*>(li->pNext));
    if (!li) return VK_ERROR_INITIALIZATION_FAILED;
    const PFN_vkGetInstanceProcAddr gipa = li->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    li->u.pLayerInfo = li->u.pLayerInfo->pNext;
    auto create = reinterpret_cast<PFN_vkCreateInstance>(gipa(VK_NULL_HANDLE, "vkCreateInstance"));
    const VkResult r = create(ci, a, out);
    if (r == VK_SUCCESS) {
        std::lock_guard<std::mutex> l(g_mu);
        g_inst[key(*out)].gipa = gipa;
    }
    return r;
}
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL GetInstanceProcAddr(VkInstance in, const char* n) {
    if (!strcmp(n, "vkGetInstanceProcAddr")) return reinterpret_cast<PFN_vkVoidFunction>(GetInstanceProcAddr);
    if (!strcmp(n, "vkCreateInstance")) return reinterpret_cast<PFN_vkVoidFunction>(CreateInstance);
    if (!strcmp(n, "vkCreateDevice")) return reinterpret_cast<PFN_vkVoidFunction>(CreateDevice);
    if (!strcmp(n, "vkGetDeviceProcAddr")) return reinterpret_cast<PFN_vkVoidFunction>(GetDeviceProcAddr);
    if (!in) return nullptr;
    PFN_vkGetInstanceProcAddr gipa = nullptr;
    {
        std::lock_guard<std::mutex> l(g_mu);
        auto it = g_inst.find(key(in));
        if (it != g_inst.end()) gipa = it->second.gipa;
    }
    return gipa ? gipa(in, n) : nullptr;
}

}  // namespace

extern "C" {
__attribute__((visibility("default"))) VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance in, const char* n) {
    return GetInstanceProcAddr(in, n);
}
__attribute__((visibility("default"))) VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(VkDevice d, const char* n) {
    return GetDeviceProcAddr(d, n);
}
}
