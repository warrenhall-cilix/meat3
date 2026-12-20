// xfer_probe: the AFR Stage 2b transport protocol outside the layer (docs/stage2b/P2-transport.md 10.2). Two VkDevices
// (on one physical device: --device <i>, default the first discrete GPU; on two: --a <i> --b <j>) move an OPTIMAL image between them through a linear
// buffer with GPU copies only, in both directions, over the rungs
//   dmabuf     memory exported by the producer as a DMA_BUF fd, imported by the consumer
//   opaque_fd  the same with OPAQUE_FD handles (only between two devices of one physical device)
//   hostptr    one anonymous mapping imported on both devices
// with FOREIGN queue-family release / acquire (VK_EXT_queue_family_foreign) on both sides of every use. Each rung and
// direction runs --frames frames (default 3) of a different clear colour; every byte read back on the consumer is compared.
// --validation enables VK_LAYER_KHRONOS_validation with a debug messenger that counts warnings and errors.
//   XFER_PROBE rung=<r> dir=<b2a|a2b> result=<ok|setup_failed|mismatch> step=<s> vk=<r> bad_bytes=<n> p_type=<i|-> c_type=<i|->
//   (the memory types of the producer's and the consumer's shared buffer, as the layer's AFR_XFER_CHANNEL)
//   XFER_PROBE_SUMMARY validation=<0|1> vuids=<n> setup_msgs=<n>   (vuids: messages while a rung that set up ran;
//                                                                   setup_msgs: those of rungs whose setup failed)
// Exit 0 when every rung that could be set up carried its bytes, 1 on a mismatch, 2 on a usage or bring-up error.
// No layer code: it checks the protocol the layer's xfer module uses, on lavapipe (bench 7.0) and on RADV (kit).
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

#define XP_INSTANCE_FNS(X)                         \
    X(vkDestroyInstance)                           \
    X(vkEnumeratePhysicalDevices)                  \
    X(vkGetPhysicalDeviceProperties)               \
    X(vkGetPhysicalDeviceMemoryProperties)         \
    X(vkGetPhysicalDeviceQueueFamilyProperties)    \
    X(vkEnumerateDeviceExtensionProperties)        \
    X(vkGetPhysicalDeviceExternalBufferProperties) \
    X(vkCreateDevice)                              \
    X(vkGetDeviceProcAddr)
#define XP_DEVICE_FNS(X)                    \
    X(vkDestroyDevice)                      \
    X(vkGetDeviceQueue)                     \
    X(vkQueueSubmit)                        \
    X(vkDeviceWaitIdle)                     \
    X(vkCreateCommandPool)                  \
    X(vkDestroyCommandPool)                 \
    X(vkAllocateCommandBuffers)             \
    X(vkFreeCommandBuffers)                 \
    X(vkBeginCommandBuffer)                 \
    X(vkEndCommandBuffer)                   \
    X(vkCmdPipelineBarrier)                 \
    X(vkCmdClearColorImage)                 \
    X(vkCmdCopyImageToBuffer)               \
    X(vkCmdCopyBufferToImage)               \
    X(vkCreateFence)                        \
    X(vkDestroyFence)                       \
    X(vkWaitForFences)                      \
    X(vkCreateImage)                        \
    X(vkDestroyImage)                       \
    X(vkGetImageMemoryRequirements)         \
    X(vkBindImageMemory)                    \
    X(vkCreateBuffer)                       \
    X(vkDestroyBuffer)                      \
    X(vkGetBufferMemoryRequirements)        \
    X(vkBindBufferMemory)                   \
    X(vkAllocateMemory)                     \
    X(vkFreeMemory)                         \
    X(vkMapMemory)                          \
    X(vkInvalidateMappedMemoryRanges)       \
    X(vkGetMemoryFdKHR)                     \
    X(vkGetMemoryFdPropertiesKHR)           \
    X(vkGetMemoryHostPointerPropertiesEXT)

#define XP_DECL(n) PFN_##n n = nullptr;
struct Inst {
    VkInstance inst = VK_NULL_HANDLE;
    XP_INSTANCE_FNS(XP_DECL)
} g;
struct Dev {
    const char* name = "";
    VkPhysicalDevice pd = VK_NULL_HANDLE;
    VkDevice dev = VK_NULL_HANDLE;
    VkQueue q = VK_NULL_HANDLE;
    uint32_t family = 0;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties mp{};
    bool foreign = false, host = false, fd = false, dmabuf = false;
    XP_DEVICE_FNS(XP_DECL)
};
#undef XP_DECL

uint32_t g_vuids = 0;        // messages while a rung that could be set up ran
uint32_t g_setup_msgs = 0;   // messages of rungs whose setup failed (the expected failures, e.g. lavapipe's dma-buf export)
const uint64_t kWaitNs = 10ull * 1000 * 1000 * 1000;

VKAPI_ATTR VkBool32 VKAPI_CALL on_message(VkDebugUtilsMessageSeverityFlagBitsEXT sev, VkDebugUtilsMessageTypeFlagsEXT,
                                          const VkDebugUtilsMessengerCallbackDataEXT* d, void*) {
    if (sev & (VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT)) {
        ++g_vuids;
        if (g_vuids <= 5) std::printf("VALIDATION %s\n", d && d->pMessage ? d->pMessage : "?");
    }
    return VK_FALSE;
}

bool has_ext(const Dev& d, const char* n) {
    uint32_t c = 0;
    g.vkEnumerateDeviceExtensionProperties(d.pd, nullptr, &c, nullptr);
    std::vector<VkExtensionProperties> v(c);
    g.vkEnumerateDeviceExtensionProperties(d.pd, nullptr, &c, v.data());
    for (const auto& e : v)
        if (std::strcmp(e.extensionName, n) == 0) return true;
    return false;
}

bool make_dev(Dev& d) {
    uint32_t nq = 0;
    g.vkGetPhysicalDeviceQueueFamilyProperties(d.pd, &nq, nullptr);
    std::vector<VkQueueFamilyProperties> qp(nq);
    g.vkGetPhysicalDeviceQueueFamilyProperties(d.pd, &nq, qp.data());
    d.family = UINT32_MAX;
    for (uint32_t i = 0; i < nq; ++i)
        if (qp[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) {
            d.family = i;
            break;
        }
    if (d.family == UINT32_MAX) return false;
    const char* want[] = {"VK_KHR_external_memory_fd", "VK_EXT_external_memory_dma_buf", "VK_EXT_external_memory_host", "VK_EXT_queue_family_foreign"};
    std::vector<const char*> exts;
    for (const char* n : want)
        if (has_ext(d, n)) exts.push_back(n);
    d.fd = has_ext(d, want[0]);
    d.dmabuf = d.fd && has_ext(d, want[1]);
    d.host = has_ext(d, want[2]);
    d.foreign = has_ext(d, want[3]);
    const float prio = 1.0f;
    const VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, d.family, 1, &prio};
    VkDeviceCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    ci.queueCreateInfoCount = 1;
    ci.pQueueCreateInfos = &qi;
    ci.enabledExtensionCount = static_cast<uint32_t>(exts.size());
    ci.ppEnabledExtensionNames = exts.data();
    if (g.vkCreateDevice(d.pd, &ci, nullptr, &d.dev) != VK_SUCCESS) return false;
#define XP_LOAD(n) d.n = reinterpret_cast<PFN_##n>(g.vkGetDeviceProcAddr(d.dev, #n));
    XP_DEVICE_FNS(XP_LOAD)
#undef XP_LOAD
    d.vkGetDeviceQueue(d.dev, d.family, 0, &d.q);
    const VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, d.family};
    if (d.vkCreateCommandPool(d.dev, &pci, nullptr, &d.pool) != VK_SUCCESS) return false;
    g.vkGetPhysicalDeviceMemoryProperties(d.pd, &d.mp);
    return true;
}

// The layer's dmabuf importer (xfer_logic.h pick_import_type): the type whose flags equal the exporter's, else the one sharing
// the most of them, then with the fewest extra flags. NVIDIA offers a system-memory dma-buf as types 0 (no flags) and 3
// (HV|HC|HCACHED) and fails the import into type 0 with VK_ERROR_OUT_OF_DEVICE_MEMORY: "the first allowed type" is wrong there.
uint32_t pick_import(const Dev& d, uint32_t bits, VkMemoryPropertyFlags want) {
    auto ones = [](uint32_t v) {
        int c = 0;
        for (; v; v &= v - 1) ++c;
        return c;
    };
    uint32_t best = UINT32_MAX;
    int best_shared = -1, best_extra = 0;
    for (uint32_t i = 0; i < d.mp.memoryTypeCount && i < 32; ++i) {
        const VkMemoryPropertyFlags f = d.mp.memoryTypes[i].propertyFlags;
        if (!(bits >> i & 1u) || (f & VK_MEMORY_PROPERTY_PROTECTED_BIT)) continue;
        if ((want & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) && !(f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) continue;  // as the layer
        const int shared = ones(f & want), extra = ones(f & ~want);
        if (shared > best_shared || (shared == best_shared && extra < best_extra)) {
            best = i;
            best_shared = shared;
            best_extra = extra;
        }
    }
    return best;
}

uint32_t pick(const Dev& d, uint32_t bits, VkMemoryPropertyFlags want, VkMemoryPropertyFlags avoid) {
    for (int strict = 1; strict >= 0; --strict)
        for (uint32_t i = 0; i < d.mp.memoryTypeCount; ++i) {
            const VkMemoryPropertyFlags f = d.mp.memoryTypes[i].propertyFlags;
            if (!(bits >> i & 1u) || (f & want) != want || (f & VK_MEMORY_PROPERTY_PROTECTED_BIT)) continue;
            if (strict && (f & avoid)) continue;
            return i;
        }
    return UINT32_MAX;
}

// What one rung and direction needs; everything is freed by the destructor (after the devices are idle).
struct Run {
    Dev* P;
    Dev* C;
    VkBuffer pb = VK_NULL_HANDLE, cb = VK_NULL_HANDLE, rb = VK_NULL_HANDLE;
    VkDeviceMemory pm = VK_NULL_HANDLE, cm = VK_NULL_HANDLE, rm = VK_NULL_HANDLE, im[2] = {};
    VkImage img[2] = {};
    void* host = nullptr;
    size_t host_len = 0;
    int fd = -1;
    uint32_t p_type = UINT32_MAX, c_type = UINT32_MAX;
    ~Run() {
        P->vkDeviceWaitIdle(P->dev);
        C->vkDeviceWaitIdle(C->dev);
        if (pb) P->vkDestroyBuffer(P->dev, pb, nullptr);
        if (pm) P->vkFreeMemory(P->dev, pm, nullptr);
        if (cb) C->vkDestroyBuffer(C->dev, cb, nullptr);
        if (cm) C->vkFreeMemory(C->dev, cm, nullptr);
        if (rb) C->vkDestroyBuffer(C->dev, rb, nullptr);
        if (rm) C->vkFreeMemory(C->dev, rm, nullptr);
        Dev* ds[2] = {P, C};
        for (int i = 0; i < 2; ++i) {
            if (img[i]) ds[i]->vkDestroyImage(ds[i]->dev, img[i], nullptr);
            if (im[i]) ds[i]->vkFreeMemory(ds[i]->dev, im[i], nullptr);
        }
        if (fd >= 0) close(fd);
        if (host) munmap(host, host_len);
    }
};

const char* g_step = "-";
#define CK(step, x)                         \
    do {                                    \
        const VkResult r_ = (x);            \
        if (r_ != VK_SUCCESS) {             \
            g_step = step;                  \
            return r_;                      \
        }                                   \
    } while (0)

VkResult ext_buffer(Dev& d, VkExternalMemoryHandleTypeFlagBits ht, VkDeviceSize bytes, VkBuffer* b, VkMemoryRequirements* mr) {
    const VkExternalMemoryBufferCreateInfo eb{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO, nullptr, static_cast<VkExternalMemoryHandleTypeFlags>(ht)};
    const VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, &eb, 0, bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                 VK_SHARING_MODE_EXCLUSIVE, 0, nullptr};
    const VkResult r = d.vkCreateBuffer(d.dev, &bci, nullptr, b);
    if (r == VK_SUCCESS) d.vkGetBufferMemoryRequirements(d.dev, *b, mr);
    return r;
}

// The shared buffer of `rung` on P and C.
VkResult share(const std::string& rung, Run& run, VkDeviceSize bytes) {
    Dev& P = *run.P;
    Dev& C = *run.C;
    if (!P.foreign || !C.foreign) CK("no_foreign", VK_ERROR_EXTENSION_NOT_PRESENT);
    VkMemoryRequirements mr{};
    if (rung == "hostptr") {
        if (!P.host || !C.host || !P.vkGetMemoryHostPointerPropertiesEXT) CK("no_extension", VK_ERROR_EXTENSION_NOT_PRESENT);
        const auto ht = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
        const long ps = sysconf(_SC_PAGESIZE);
        run.host_len = static_cast<size_t>((bytes + ps - 1) / ps * ps);
        run.host = mmap(nullptr, run.host_len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (run.host == MAP_FAILED) {
            run.host = nullptr;
            CK("mmap", VK_ERROR_OUT_OF_HOST_MEMORY);
        }
        std::memset(run.host, 0, run.host_len);
        Dev* ds[2] = {&P, &C};
        VkBuffer* bs[2] = {&run.pb, &run.cb};
        VkDeviceMemory* ms[2] = {&run.pm, &run.cm};
        for (int i = 0; i < 2; ++i) {
            VkMemoryHostPointerPropertiesEXT hp{VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT, nullptr, 0};
            CK("host_props", ds[i]->vkGetMemoryHostPointerPropertiesEXT(ds[i]->dev, ht, run.host, &hp));
            CK(i ? "c_buffer" : "p_buffer", ext_buffer(*ds[i], ht, bytes, bs[i], &mr));
            const uint32_t t = pick(*ds[i], mr.memoryTypeBits & hp.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, 0);
            if (t == UINT32_MAX) CK("host_props", VK_ERROR_FEATURE_NOT_PRESENT);
            (i ? run.c_type : run.p_type) = t;
            const VkImportMemoryHostPointerInfoEXT imp{VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT, nullptr, ht, run.host};
            const VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &imp, run.host_len, t};
            CK(i ? "c_import" : "p_import", ds[i]->vkAllocateMemory(ds[i]->dev, &ai, nullptr, ms[i]));
            CK(i ? "c_bind" : "p_bind", ds[i]->vkBindBufferMemory(ds[i]->dev, *bs[i], *ms[i], 0));
        }
        return VK_SUCCESS;
    }
    const bool dma = rung == "dmabuf";
    if (dma ? (!P.dmabuf || !C.dmabuf) : (!P.fd || !C.fd)) CK("no_extension", VK_ERROR_EXTENSION_NOT_PRESENT);
    const auto ht = dma ? VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT : VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
    CK("p_buffer", ext_buffer(P, ht, bytes, &run.pb, &mr));
    // The layer's exporter type: host-visible, not device-local, cached first.
    uint32_t pt = pick(P, mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (pt == UINT32_MAX) pt = pick(P, mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (pt == UINT32_MAX) CK("p_memory_type", VK_ERROR_FEATURE_NOT_PRESENT);
    run.p_type = pt;
    const VkExportMemoryAllocateInfo ex{VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, nullptr, static_cast<VkExternalMemoryHandleTypeFlags>(ht)};
    const VkMemoryAllocateInfo pai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &ex, mr.size, pt};
    CK("p_memory", P.vkAllocateMemory(P.dev, &pai, nullptr, &run.pm));
    CK("p_bind", P.vkBindBufferMemory(P.dev, run.pb, run.pm, 0));
    const VkMemoryGetFdInfoKHR gi{VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR, nullptr, run.pm, ht};
    CK("export_fd", P.vkGetMemoryFdKHR(P.dev, &gi, &run.fd));
    uint32_t bits = ~0u;
    if (dma) {
        VkMemoryFdPropertiesKHR fp{VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR, nullptr, 0};
        CK("fd_props", C.vkGetMemoryFdPropertiesKHR(C.dev, ht, run.fd, &fp));
        bits = fp.memoryTypeBits;
    }
    VkMemoryRequirements cr{};
    CK("c_buffer", ext_buffer(C, ht, bytes, &run.cb, &cr));
    const uint32_t ct = dma ? pick_import(C, cr.memoryTypeBits & bits, P.mp.memoryTypes[pt].propertyFlags) : pt;
    if (ct == UINT32_MAX) CK("c_memory_type", VK_ERROR_FEATURE_NOT_PRESENT);
    run.c_type = ct;
    const VkImportMemoryFdInfoKHR imp{VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR, nullptr, ht, run.fd};
    const VkMemoryAllocateInfo cai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &imp, mr.size, ct};
    CK("c_import", C.vkAllocateMemory(C.dev, &cai, nullptr, &run.cm));
    run.fd = -1;  // the driver's now
    CK("c_bind", C.vkBindBufferMemory(C.dev, run.cb, run.cm, 0));
    return VK_SUCCESS;
}

VkResult make_image(Dev& d, uint32_t w, uint32_t h, VkImage* img, VkDeviceMemory* mem) {
    VkImageCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = VK_FORMAT_B8G8R8A8_UNORM;
    ici.extent = {w, h, 1};
    ici.mipLevels = ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    CK("image", d.vkCreateImage(d.dev, &ici, nullptr, img));
    VkMemoryRequirements mr{};
    d.vkGetImageMemoryRequirements(d.dev, *img, &mr);
    const VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, pick(d, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0)};
    CK("image_memory", d.vkAllocateMemory(d.dev, &ai, nullptr, mem));
    CK("image_bind", d.vkBindImageMemory(d.dev, *img, *mem, 0));
    return VK_SUCCESS;
}

void ibar(Dev& d, VkCommandBuffer cb, VkImage img, VkAccessFlags src, VkAccessFlags dst, VkImageLayout from, VkImageLayout to) {
    const VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, src, dst, from, to, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, img,
                                 {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    d.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
}
// The layer's FOREIGN protocol (xfer_record.h): release after the producer's write, acquire before the consumer's read,
// the consumer releases again at the end, the producer re-acquires from its second use on.
void own(Dev& d, VkCommandBuffer cb, VkBuffer b, bool acquire, VkAccessFlags access) {
    VkBufferMemoryBarrier m{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, nullptr, 0, 0, 0, 0, b, 0, VK_WHOLE_SIZE};
    if (acquire) {
        m.dstAccessMask = access;
        m.srcQueueFamilyIndex = VK_QUEUE_FAMILY_FOREIGN_EXT;
        m.dstQueueFamilyIndex = d.family;
        d.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 1, &m, 0, nullptr);
    } else {
        m.srcAccessMask = access;
        m.srcQueueFamilyIndex = d.family;
        m.dstQueueFamilyIndex = VK_QUEUE_FAMILY_FOREIGN_EXT;
        d.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 1, &m, 0, nullptr);
    }
}

VkResult begin(Dev& d, VkCommandBuffer* cb) {
    const VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, d.pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    CK("command_buffer", d.vkAllocateCommandBuffers(d.dev, &ai, cb));
    const VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
    CK("command_buffer", d.vkBeginCommandBuffer(*cb, &bi));
    return VK_SUCCESS;
}
VkResult run_cb(Dev& d, VkCommandBuffer cb, const char* step) {
    VkFence f = VK_NULL_HANDLE;
    VkResult r = d.vkEndCommandBuffer(cb);
    const VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, 0};
    if (r == VK_SUCCESS) r = d.vkCreateFence(d.dev, &fi, nullptr, &f);
    const VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &cb, 0, nullptr};
    if (r == VK_SUCCESS) r = d.vkQueueSubmit(d.q, 1, &si, f);
    if (r == VK_SUCCESS) r = d.vkWaitForFences(d.dev, 1, &f, VK_TRUE, kWaitNs);
    if (f) d.vkDestroyFence(d.dev, f, nullptr);
    d.vkFreeCommandBuffers(d.dev, d.pool, 1, &cb);
    if (r != VK_SUCCESS) g_step = step;
    return r;
}

const char* type_str(uint32_t t, char* buf) {
    if (t == UINT32_MAX) return "-";
    std::snprintf(buf, 12, "%u", t);
    return buf;
}

// One rung, one direction. Returns 0 ok, 1 mismatch, 2 setup failed (the line is printed here).
int test(const std::string& rung, Dev& P, Dev& C, const char* dir, uint32_t frames) {
    const uint32_t W = 200, H = 150;
    const VkDeviceSize bytes = VkDeviceSize{W} * H * 4;
    Run run{&P, &C};
    char tp[12], tc[12];
    g_step = "-";
    const uint32_t vuids_before = g_vuids;
    auto setup_failed = [&](VkResult res) {
        g_setup_msgs += g_vuids - vuids_before;
        g_vuids = vuids_before;
        std::printf("XFER_PROBE rung=%s dir=%s result=setup_failed step=%s vk=%d bad_bytes=0 p_type=%s c_type=%s\n", rung.c_str(), dir, g_step,
                    static_cast<int>(res), type_str(run.p_type, tp), type_str(run.c_type, tc));
        return 2;
    };
    VkResult r = share(rung, run, bytes);
    if (r == VK_SUCCESS) r = make_image(P, W, H, &run.img[0], &run.im[0]);
    if (r == VK_SUCCESS) r = make_image(C, W, H, &run.img[1], &run.im[1]);
    void* rmap = nullptr;
    if (r == VK_SUCCESS) {
        const VkBufferCreateInfo rci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, nullptr};
        VkMemoryRequirements mr{};
        r = C.vkCreateBuffer(C.dev, &rci, nullptr, &run.rb);
        if (r == VK_SUCCESS) {
            C.vkGetBufferMemoryRequirements(C.dev, run.rb, &mr);
            const VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size,
                                          pick(C, mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0)};
            r = C.vkAllocateMemory(C.dev, &ai, nullptr, &run.rm);
        }
        if (r == VK_SUCCESS) r = C.vkBindBufferMemory(C.dev, run.rb, run.rm, 0);
        if (r == VK_SUCCESS) r = C.vkMapMemory(C.dev, run.rm, 0, VK_WHOLE_SIZE, 0, &rmap);
        if (r != VK_SUCCESS) g_step = "readback";
    }
    if (r != VK_SUCCESS) return setup_failed(r);
    const VkBufferImageCopy reg{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {W, H, 1}};
    const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    uint64_t bad = 0;
    for (uint32_t f = 0; f < frames && r == VK_SUCCESS; ++f) {
        const float v = static_cast<float>(f + 1) / static_cast<float>(frames + 1);
        const VkClearColorValue col{{v, 0.5f, 1.0f - v, 1.0f}};
        VkCommandBuffer c = VK_NULL_HANDLE;
        if ((r = begin(P, &c)) != VK_SUCCESS) break;
        if (f) own(P, c, run.pb, true, VK_ACCESS_TRANSFER_WRITE_BIT);
        ibar(P, c, run.img[0], 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        P.vkCmdClearColorImage(c, run.img[0], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &col, 1, &range);
        ibar(P, c, run.img[0], VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        P.vkCmdCopyImageToBuffer(c, run.img[0], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, run.pb, 1, &reg);
        own(P, c, run.pb, false, VK_ACCESS_TRANSFER_WRITE_BIT);
        if ((r = run_cb(P, c, "p_submit")) != VK_SUCCESS) break;
        std::memset(rmap, 0, static_cast<size_t>(bytes));
        if ((r = begin(C, &c)) != VK_SUCCESS) break;
        own(C, c, run.cb, true, VK_ACCESS_TRANSFER_READ_BIT);
        ibar(C, c, run.img[1], 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        C.vkCmdCopyBufferToImage(c, run.cb, run.img[1], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &reg);
        own(C, c, run.cb, false, 0);
        ibar(C, c, run.img[1], VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        C.vkCmdCopyImageToBuffer(c, run.img[1], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, run.rb, 1, &reg);
        const VkBufferMemoryBarrier host{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, nullptr, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT,
                                         VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, run.rb, 0, VK_WHOLE_SIZE};
        C.vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, nullptr, 1, &host, 0, nullptr);
        if ((r = run_cb(C, c, "c_submit")) != VK_SUCCESS) break;
        const VkMappedMemoryRange mr{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr, run.rm, 0, VK_WHOLE_SIZE};
        C.vkInvalidateMappedMemoryRanges(C.dev, 1, &mr);
        const auto* px = static_cast<const uint8_t*>(rmap);
        const int e[4] = {static_cast<int>((1.0f - v) * 255.0f + 0.5f), 128, static_cast<int>(v * 255.0f + 0.5f), 255};  // BGRA
        for (VkDeviceSize i = 0; i < bytes; i += 4)
            for (int k = 0; k < 4; ++k) {
                const int d = static_cast<int>(px[i + k]) - e[k];
                if (d < -1 || d > 1) ++bad;
            }
    }
    if (r != VK_SUCCESS) return setup_failed(r);
    std::printf("XFER_PROBE rung=%s dir=%s result=%s step=- vk=0 bad_bytes=%llu p_type=%s c_type=%s\n", rung.c_str(), dir, bad ? "mismatch" : "ok",
                static_cast<unsigned long long>(bad), type_str(run.p_type, tp), type_str(run.c_type, tc));
    return bad ? 1 : 0;
}

void usage() {
    std::fprintf(stderr, "usage: xfer_probe [--device <i> | --a <i> --b <j>] [--rungs dmabuf,opaque_fd,hostptr] [--frames <n>] [--validation]\n");
}

}  // namespace

int main(int argc, char** argv) {
    int dev_a = -1, dev_b = -1;  // default: the first discrete GPU (else device 0), as both A and B
    uint32_t frames = 3;
    bool validation = false;
    std::string rungs = "dmabuf,opaque_fd,hostptr";
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&]() -> const char* { return i + 1 < argc ? argv[++i] : nullptr; };
        const char* v = nullptr;
        if (a == "--validation") validation = true;
        else if ((a == "--device" || a == "--a") && (v = next())) dev_a = std::atoi(v);
        else if (a == "--b" && (v = next())) dev_b = std::atoi(v);
        else if (a == "--frames" && (v = next())) frames = static_cast<uint32_t>(std::max(1, std::atoi(v)));
        else if (a == "--rungs" && (v = next())) rungs = v;
        else {
            usage();
            return 2;
        }
    }
    void* lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        std::printf("XFER_PROBE_SUMMARY validation=0 vuids=0 error=no_loader\n");
        return 2;
    }
    auto gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(lib, "vkGetInstanceProcAddr"));
    auto create_instance = reinterpret_cast<PFN_vkCreateInstance>(gipa(VK_NULL_HANDLE, "vkCreateInstance"));
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, "xfer_probe", 1, "wdb", 1, VK_API_VERSION_1_2};
    const char* layers[] = {"VK_LAYER_KHRONOS_validation"};
    const char* iexts[] = {"VK_EXT_debug_utils"};
    VkDebugUtilsMessengerCreateInfoEXT mci{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT, nullptr, 0,
                                           VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT,
                                           VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT, on_message, nullptr};
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, validation ? &mci : nullptr, 0, &app, validation ? 1u : 0u, layers,
                             validation ? 1u : 0u, iexts};
    VkResult r = create_instance(&ici, nullptr, &g.inst);
    if (r != VK_SUCCESS && validation) {
        std::printf("XFER_PROBE note=validation_unavailable vk=%d\n", static_cast<int>(r));
        validation = false;
        ici = VkInstanceCreateInfo{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, nullptr, 0, &app, 0, nullptr, 0, nullptr};
        r = create_instance(&ici, nullptr, &g.inst);
    }
    if (r != VK_SUCCESS) {
        std::printf("XFER_PROBE_SUMMARY validation=0 vuids=0 error=instance vk=%d\n", static_cast<int>(r));
        return 2;
    }
#define XP_LOADI(n) g.n = reinterpret_cast<PFN_##n>(gipa(g.inst, #n));
    XP_INSTANCE_FNS(XP_LOADI)
#undef XP_LOADI
    VkDebugUtilsMessengerEXT messenger = VK_NULL_HANDLE;
    auto destroy_messenger = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(gipa(g.inst, "vkDestroyDebugUtilsMessengerEXT"));
    if (validation) {
        auto create_messenger = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(gipa(g.inst, "vkCreateDebugUtilsMessengerEXT"));
        if (!create_messenger || create_messenger(g.inst, &mci, nullptr, &messenger) != VK_SUCCESS) std::printf("XFER_PROBE note=no_messenger\n");
    }
    uint32_t n = 0;
    g.vkEnumeratePhysicalDevices(g.inst, &n, nullptr);
    std::vector<VkPhysicalDevice> pds(n);
    g.vkEnumeratePhysicalDevices(g.inst, &n, pds.data());
    if (dev_a < 0) {  // an iGPU may enumerate first: the kit wants the discrete card
        dev_a = 0;
        for (uint32_t i = 0; i < n; ++i) {
            VkPhysicalDeviceProperties p{};
            g.vkGetPhysicalDeviceProperties(pds[i], &p);
            if (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) {
                dev_a = static_cast<int>(i);
                break;
            }
        }
    }
    if (dev_b < 0) dev_b = dev_a;
    if (dev_a < 0 || dev_b < 0 || static_cast<uint32_t>(dev_a) >= n || static_cast<uint32_t>(dev_b) >= n) {
        std::printf("XFER_PROBE_SUMMARY validation=%d vuids=0 error=no_device devices=%u\n", validation ? 1 : 0, n);
        return 2;
    }
    Dev A, B;
    A.name = "A";
    B.name = "B";
    A.pd = pds[static_cast<size_t>(dev_a)];
    B.pd = pds[static_cast<size_t>(dev_b)];
    for (Dev* d : {&A, &B}) {
        VkPhysicalDeviceProperties p{};
        g.vkGetPhysicalDeviceProperties(d->pd, &p);
        std::printf("XFER_PROBE_DEVICE %s name=\"%s\" vendor=0x%04x device=0x%04x\n", d->name, p.deviceName, p.vendorID, p.deviceID);
        if (!make_dev(*d)) {
            std::printf("XFER_PROBE_SUMMARY validation=%d vuids=%u error=device_%s\n", validation ? 1 : 0, g_vuids, d->name);
            return 2;
        }
        std::printf("XFER_PROBE_DEVICE %s foreign=%d host=%d opaque_fd=%d dma_buf=%d\n", d->name, d->foreign, d->host, d->fd, d->dmabuf);
    }
    int worst = 0;
    size_t i = 0;
    while (i <= rungs.size()) {
        size_t j = rungs.find(',', i);
        if (j == std::string::npos) j = rungs.size();
        const std::string rung = rungs.substr(i, j - i);
        i = j + 1;
        if (rung.empty()) continue;
        if (rung == "opaque_fd" && dev_a != dev_b) {
            std::printf("XFER_PROBE rung=opaque_fd dir=- result=setup_failed step=needs_same_device vk=0 bad_bytes=0\n");
            continue;
        }
        const int x = test(rung, B, A, "b2a", frames);
        const int y = test(rung, A, B, "a2b", frames);
        if (x == 1 || y == 1) worst = 1;
    }
    for (Dev* d : {&B, &A}) {
        if (d->pool) d->vkDestroyCommandPool(d->dev, d->pool, nullptr);
        d->vkDestroyDevice(d->dev, nullptr);
    }
    if (messenger && destroy_messenger) destroy_messenger(g.inst, messenger, nullptr);
    g.vkDestroyInstance(g.inst, nullptr);
    std::printf("XFER_PROBE_SUMMARY validation=%d vuids=%u setup_msgs=%u\n", validation ? 1 : 0, g_vuids, g_setup_msgs);
    return worst;
}
