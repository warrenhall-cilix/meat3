// xreplay_probe: standalone experiment for ruling 42 (cross-driver address replay, B = RADV).
// The parent only forks and waits; every Vulkan call runs in a forked child so a driver crash cannot take anything else down.
// Usage: xreplay_probe <A BDF> <B BDF> (default 0000:01:00.0 0000:79:00.0). Built in the kit (bin/xreplay_probe), or by hand (g++ -std=c++20 ... -lvulkan).
// Child: A and B in one process, as in the layer. For each A memory class (device-local, host-visible,
// host-cached, combined) and a few sizes: A allocates with DEVICE_ADDRESS|CAPTURE_REPLAY, binds a buffer at offset 0 and reports
// its device address, opaque memory value and opaque buffer value. B (must be RADV) then tries to place a block of the matching
// class at (1) A's device address, (2) A's opaque memory value, (3) A's device address with the upper 17 bits set (the
// sign-extended upper half RADV allocates from: a control that tells "range" from "anything else"). B's native addresses
// (with and without capture/replay) are listed for the range comparison.
// In the kit (tools/probes/xreplay_probe/CMakeLists.txt, built like the other probes) the loader is dlopen'd, as check-abi.sh
// requires of every tool; built by hand without VK_NO_PROTOTYPES it links libvulkan as before.
#include <vulkan/vulkan.h>
#include <dlfcn.h>
#include <sys/wait.h>
#include <unistd.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#ifdef VK_NO_PROTOTYPES
static PFN_vkGetInstanceProcAddr gipa;
static PFN_vkCreateInstance vkCreateInstance;
static PFN_vkAllocateMemory vkAllocateMemory;
static PFN_vkBindBufferMemory vkBindBufferMemory;
static PFN_vkCreateBuffer vkCreateBuffer;
static PFN_vkCreateDevice vkCreateDevice;
static PFN_vkDestroyBuffer vkDestroyBuffer;
static PFN_vkDestroyDevice vkDestroyDevice;
static PFN_vkDestroyInstance vkDestroyInstance;
static PFN_vkEnumeratePhysicalDevices vkEnumeratePhysicalDevices;
static PFN_vkFreeMemory vkFreeMemory;
static PFN_vkGetBufferDeviceAddress vkGetBufferDeviceAddress;
static PFN_vkGetBufferMemoryRequirements vkGetBufferMemoryRequirements;
static PFN_vkGetBufferOpaqueCaptureAddress vkGetBufferOpaqueCaptureAddress;
static PFN_vkGetDeviceMemoryOpaqueCaptureAddress vkGetDeviceMemoryOpaqueCaptureAddress;
static PFN_vkGetPhysicalDeviceFeatures2 vkGetPhysicalDeviceFeatures2;
static PFN_vkGetPhysicalDeviceMemoryProperties vkGetPhysicalDeviceMemoryProperties;
static PFN_vkGetPhysicalDeviceProperties2 vkGetPhysicalDeviceProperties2;
static bool load_global() {
    void* lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!lib) return false;
    gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(lib, "vkGetInstanceProcAddr"));
    if (!gipa) return false;
    vkCreateInstance = reinterpret_cast<PFN_vkCreateInstance>(gipa(nullptr, "vkCreateInstance"));
    return vkCreateInstance != nullptr;
}
static void load_instance(VkInstance inst) {
    vkAllocateMemory = reinterpret_cast<PFN_vkAllocateMemory>(gipa(inst, "vkAllocateMemory"));
    vkBindBufferMemory = reinterpret_cast<PFN_vkBindBufferMemory>(gipa(inst, "vkBindBufferMemory"));
    vkCreateBuffer = reinterpret_cast<PFN_vkCreateBuffer>(gipa(inst, "vkCreateBuffer"));
    vkCreateDevice = reinterpret_cast<PFN_vkCreateDevice>(gipa(inst, "vkCreateDevice"));
    vkDestroyBuffer = reinterpret_cast<PFN_vkDestroyBuffer>(gipa(inst, "vkDestroyBuffer"));
    vkDestroyDevice = reinterpret_cast<PFN_vkDestroyDevice>(gipa(inst, "vkDestroyDevice"));
    vkDestroyInstance = reinterpret_cast<PFN_vkDestroyInstance>(gipa(inst, "vkDestroyInstance"));
    vkEnumeratePhysicalDevices = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(gipa(inst, "vkEnumeratePhysicalDevices"));
    vkFreeMemory = reinterpret_cast<PFN_vkFreeMemory>(gipa(inst, "vkFreeMemory"));
    vkGetBufferDeviceAddress = reinterpret_cast<PFN_vkGetBufferDeviceAddress>(gipa(inst, "vkGetBufferDeviceAddress"));
    vkGetBufferMemoryRequirements = reinterpret_cast<PFN_vkGetBufferMemoryRequirements>(gipa(inst, "vkGetBufferMemoryRequirements"));
    vkGetBufferOpaqueCaptureAddress = reinterpret_cast<PFN_vkGetBufferOpaqueCaptureAddress>(gipa(inst, "vkGetBufferOpaqueCaptureAddress"));
    vkGetDeviceMemoryOpaqueCaptureAddress = reinterpret_cast<PFN_vkGetDeviceMemoryOpaqueCaptureAddress>(gipa(inst, "vkGetDeviceMemoryOpaqueCaptureAddress"));
    vkGetPhysicalDeviceFeatures2 = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(gipa(inst, "vkGetPhysicalDeviceFeatures2"));
    vkGetPhysicalDeviceMemoryProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(gipa(inst, "vkGetPhysicalDeviceMemoryProperties"));
    vkGetPhysicalDeviceProperties2 = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(gipa(inst, "vkGetPhysicalDeviceProperties2"));
}
#else
static bool load_global() { return true; }
static void load_instance(VkInstance) {}
#endif

static const char* rs(VkResult r) {
    switch (r) {
    case VK_SUCCESS: return "VK_SUCCESS";
    case VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS: return "VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS";
    case VK_ERROR_OUT_OF_DEVICE_MEMORY: return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
    case VK_ERROR_OUT_OF_HOST_MEMORY: return "VK_ERROR_OUT_OF_HOST_MEMORY";
    default: { static char b[32]; snprintf(b, sizeof b, "VkResult(%d)", r); return b; }
    }
}

struct Dev {
    VkPhysicalDevice pd = VK_NULL_HANDLE;
    VkDevice d = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties mp{};
    VkPhysicalDeviceDriverProperties drv{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
    VkPhysicalDeviceProperties props{};
    bool cr = false;
};

struct Blk {
    VkResult r = VK_ERROR_UNKNOWN;
    const char* step = "";
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkBuffer buf = VK_NULL_HANDLE;
    uint64_t addr = 0, op_mem = 0, op_buf = 0;
    uint32_t type = UINT32_MAX;
};

static void free_blk(Dev& d, Blk& b) {
    if (b.buf) vkDestroyBuffer(d.d, b.buf, nullptr);
    if (b.mem) vkFreeMemory(d.d, b.mem, nullptr);
    b.buf = VK_NULL_HANDLE; b.mem = VK_NULL_HANDLE;
}

static const VkMemoryPropertyFlags kCls = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                          VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;

static uint32_t find_type(Dev& d, uint32_t bits, VkMemoryPropertyFlags want) {
    for (uint32_t i = 0; i < d.mp.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (d.mp.memoryTypes[i].propertyFlags & kCls) == want) return i;
    return UINT32_MAX;
}

// opaque == 0: driver's choice. capture: request CAPTURE_REPLAY flags.
static Blk make(Dev& d, uint64_t size, VkMemoryPropertyFlags want, bool capture, uint64_t opaque) {
    Blk b;
    VkBufferOpaqueCaptureAddressCreateInfo boc{VK_STRUCTURE_TYPE_BUFFER_OPAQUE_CAPTURE_ADDRESS_CREATE_INFO};
    boc.opaqueCaptureAddress = opaque;
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.pNext = opaque ? &boc : nullptr;
    bi.flags = capture ? VK_BUFFER_CREATE_DEVICE_ADDRESS_CAPTURE_REPLAY_BIT : 0;
    bi.size = size;
    bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
               VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    b.step = "buffer";
    b.r = vkCreateBuffer(d.d, &bi, nullptr, &b.buf);
    if (b.r) return b;
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(d.d, b.buf, &mr);
    b.type = find_type(d, mr.memoryTypeBits, want);
    if (b.type == UINT32_MAX) { b.step = "no_type"; b.r = VK_ERROR_FEATURE_NOT_PRESENT; return b; }
    VkMemoryOpaqueCaptureAddressAllocateInfo moc{VK_STRUCTURE_TYPE_MEMORY_OPAQUE_CAPTURE_ADDRESS_ALLOCATE_INFO};
    moc.opaqueCaptureAddress = opaque;
    VkMemoryAllocateFlagsInfo fi{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO};
    fi.pNext = opaque ? &moc : nullptr;
    fi.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT | (capture ? VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_CAPTURE_REPLAY_BIT : 0);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.pNext = &fi;
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = b.type;
    b.step = "allocate";
    b.r = vkAllocateMemory(d.d, &ai, nullptr, &b.mem);
    if (b.r) { vkDestroyBuffer(d.d, b.buf, nullptr); b.buf = VK_NULL_HANDLE; return b; }
    b.step = "bind";
    b.r = vkBindBufferMemory(d.d, b.buf, b.mem, 0);
    if (b.r) { free_blk(d, b); return b; }
    VkBufferDeviceAddressInfo dai{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
    dai.buffer = b.buf;
    b.addr = vkGetBufferDeviceAddress(d.d, &dai);
    if (capture) {
        b.op_buf = vkGetBufferOpaqueCaptureAddress(d.d, &dai);
        VkDeviceMemoryOpaqueCaptureAddressInfo mi{VK_STRUCTURE_TYPE_DEVICE_MEMORY_OPAQUE_CAPTURE_ADDRESS_INFO};
        mi.memory = b.mem;
        b.op_mem = vkGetDeviceMemoryOpaqueCaptureAddress(d.d, &mi);
    }
    b.step = "ok";
    return b;
}

static bool bdf_of(VkPhysicalDevice pd, char* out) {
    VkPhysicalDevicePCIBusInfoPropertiesEXT pci{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PCI_BUS_INFO_PROPERTIES_EXT};
    VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &pci};
    vkGetPhysicalDeviceProperties2(pd, &p2);
    snprintf(out, 16, "%04x:%02x:%02x.%x", pci.pciDomain, pci.pciBus, pci.pciDevice, pci.pciFunction);
    return true;
}

static bool open_dev(VkInstance inst, const char* bdf, Dev& d) {
    uint32_t n = 0;
    vkEnumeratePhysicalDevices(inst, &n, nullptr);
    std::vector<VkPhysicalDevice> pds(n);
    vkEnumeratePhysicalDevices(inst, &n, pds.data());
    for (auto pd : pds) {
        char b[16];
        bdf_of(pd, b);
        if (strcmp(b, bdf)) continue;
        d.pd = pd;
        VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &d.drv};
        vkGetPhysicalDeviceProperties2(pd, &p2);
        d.props = p2.properties;
        vkGetPhysicalDeviceMemoryProperties(pd, &d.mp);
        VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
        VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f12};
        vkGetPhysicalDeviceFeatures2(pd, &f2);
        d.cr = f12.bufferDeviceAddressCaptureReplay;
        VkPhysicalDeviceVulkan12Features e12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
        e12.bufferDeviceAddress = VK_TRUE;
        e12.bufferDeviceAddressCaptureReplay = d.cr;
        float pr = 1.f;
        VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        qi.queueFamilyIndex = 0; qi.queueCount = 1; qi.pQueuePriorities = &pr;
        VkDeviceCreateInfo di{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &e12};
        di.queueCreateInfoCount = 1; di.pQueueCreateInfos = &qi;
        VkResult r = vkCreateDevice(pd, &di, nullptr, &d.d);
        printf("dev bdf=%s name=\"%s\" driver_id=%d driver=\"%s\" info=\"%s\" capture_replay=%d create=%s\n", bdf,
               d.props.deviceName, d.drv.driverID, d.drv.driverName, d.drv.driverInfo, d.cr, rs(r));
        for (uint32_t i = 0; i < d.mp.memoryTypeCount; ++i)
            printf("  type %u flags=0x%x heap %u\n", i, d.mp.memoryTypes[i].propertyFlags, d.mp.memoryTypes[i].heapIndex);
        return r == VK_SUCCESS;
    }
    printf("dev bdf=%s not found\n", bdf);
    return false;
}

static int child(const char* bdf_a, const char* bdf_b) {
    setvbuf(stdout, nullptr, _IOLBF, 0);
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.apiVersion = VK_API_VERSION_1_3;
    app.pApplicationName = "xreplay_probe";
    VkInstanceCreateInfo ii{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ii.pApplicationInfo = &app;
    if (!load_global()) { printf("libvulkan.so.1 not loadable\n"); return 2; }
    VkInstance inst;
    if (vkCreateInstance(&ii, nullptr, &inst)) { printf("instance failed\n"); return 2; }
    load_instance(inst);
    Dev A, B;
    if (!open_dev(inst, bdf_a, A) || !open_dev(inst, bdf_b, B)) return 2;
    if (B.drv.driverID != VK_DRIVER_ID_MESA_RADV) { printf("REFUSE: B is not RADV (ruling 42)\n"); return 3; }
    if (!A.cr || !B.cr) { printf("REFUSE: capture/replay missing\n"); return 3; }

    struct Cls { const char* name; VkMemoryPropertyFlags f; };
    const VkMemoryPropertyFlags DL = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, HV = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
                                HC = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, CA = VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    const Cls classes[] = {{"devlocal", DL}, {"host", HV | HC}, {"cached", HV | HC | CA}, {"combined", DL | HV | HC}};
    const uint64_t sizes[] = {64ull << 10, 1ull << 20, 16ull << 20, 64ull << 20};

    // B native ranges first.
    for (const Cls& c : classes)
        for (int cap = 0; cap < 2; ++cap) {
            Blk n = make(B, 1 << 20, c.f, cap, 0);
            printf("b_native class=%s capture=%d r=%s step=%s type=%u addr=0x%llx opaque_mem=0x%llx\n", c.name, cap, rs(n.r),
                   n.step, n.type, (unsigned long long)n.addr, (unsigned long long)n.op_mem);
            free_blk(B, n);
        }
    int placed = 0, tried = 0;
    for (const Cls& c : classes)
        for (uint64_t sz : sizes) {
            Blk a = make(A, sz, c.f, true, 0);
            printf("a class=%s size=%llu r=%s step=%s type=%u addr=0x%llx opaque_mem=0x%llx opaque_buf=0x%llx addr_eq_opaque=%d\n",
                   c.name, (unsigned long long)sz, rs(a.r), a.step, a.type, (unsigned long long)a.addr,
                   (unsigned long long)a.op_mem, (unsigned long long)a.op_buf, a.addr == a.op_mem);
            if (a.r) continue;
            const struct { const char* how; uint64_t v; } tries[] = {
                {"a_device_address", a.addr}, {"a_opaque_mem", a.op_mem}, {"high_half_control", a.addr | 0xffff800000000000ull}};
            for (auto& t : tries) {
                if (!t.v) continue;
                ++tried;
                Blk b = make(B, sz, c.f, true, t.v);
                const bool exact = b.r == VK_SUCCESS && b.addr == a.addr;
                placed += exact;
                printf("  b try=%s value=0x%llx r=%s step=%s type=%u b_addr=0x%llx equal_a=%d\n", t.how,
                       (unsigned long long)t.v, rs(b.r), b.step, b.type, (unsigned long long)b.addr, exact);
                free_blk(B, b);
            }
            // keep A's block live for the next size, as an application would
        }
    printf("SUMMARY tried=%d placed_at_a_address=%d\n", tried, placed);
    vkDestroyDevice(B.d, nullptr);
    vkDestroyDevice(A.d, nullptr);
    vkDestroyInstance(inst, nullptr);
    return 0;
}

int main(int argc, char** argv) {
    const char* a = argc > 1 ? argv[1] : "0000:01:00.0";
    const char* b = argc > 2 ? argv[2] : "0000:79:00.0";
    fflush(stdout);
    pid_t p = fork();
    if (p == 0) _exit(child(a, b));
    int st = 0;
    waitpid(p, &st, 0);
    if (WIFSIGNALED(st)) printf("CHILD killed by signal %d\n", WTERMSIG(st));
    else printf("CHILD exit %d\n", WEXITSTATUS(st));
    return WIFEXITED(st) ? WEXITSTATUS(st) : 1;
}
