#include "vkh.h"

#include <dlfcn.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "common/pci.h"

namespace wdbt {

Fns vkf;

const char* vk_result_name(VkResult r) {
    switch (r) {
#define R(x) case x: return #x;
        R(VK_SUCCESS) R(VK_NOT_READY) R(VK_TIMEOUT) R(VK_INCOMPLETE)
        R(VK_ERROR_OUT_OF_HOST_MEMORY) R(VK_ERROR_OUT_OF_DEVICE_MEMORY) R(VK_ERROR_INITIALIZATION_FAILED)
        R(VK_ERROR_DEVICE_LOST) R(VK_ERROR_MEMORY_MAP_FAILED) R(VK_ERROR_LAYER_NOT_PRESENT)
        R(VK_ERROR_EXTENSION_NOT_PRESENT) R(VK_ERROR_FEATURE_NOT_PRESENT) R(VK_ERROR_INCOMPATIBLE_DRIVER)
        R(VK_ERROR_TOO_MANY_OBJECTS) R(VK_ERROR_FORMAT_NOT_SUPPORTED) R(VK_ERROR_FRAGMENTED_POOL)
        R(VK_ERROR_UNKNOWN) R(VK_ERROR_INVALID_EXTERNAL_HANDLE) R(VK_ERROR_FRAGMENTATION)
        R(VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS)
#undef R
        default: return "VK_RESULT_?";
    }
}

std::string PhysDev::bdf() const {
    if (!has_pci) return "";
    return wdb::format_bdf(wdb::Bdf{pci_domain, pci_bus, pci_device, pci_function});
}

Instance::~Instance() {
    if (h && vkf.vkDestroyInstance) vkf.vkDestroyInstance(h, nullptr);
}

void create_instance(Instance& inst, bool allow_layers, const InstanceOpts& o) {
    if (!allow_layers) setenv("VK_LOADER_LAYERS_DISABLE", "~implicit~", 0);
    void* lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
#ifdef __APPLE__
    if (!lib) lib = dlopen("libvulkan.1.dylib", RTLD_NOW | RTLD_LOCAL);  // dev convenience on macOS only
    if (!lib) throw std::runtime_error(std::string("cannot load libvulkan.so.1 or libvulkan.1.dylib: ") + dlerror());
#else
    if (!lib) throw std::runtime_error(std::string("cannot load libvulkan.so.1: ") + dlerror());
#endif
    vkf.vkGetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(lib, "vkGetInstanceProcAddr"));
    if (!vkf.vkGetInstanceProcAddr) throw std::runtime_error("libvulkan has no vkGetInstanceProcAddr");
#define X(n) vkf.n = reinterpret_cast<PFN_##n>(vkf.vkGetInstanceProcAddr(nullptr, #n));
    WDBT_VK_GLOBAL_FNS(X)
#undef X
    if (!vkf.vkCreateInstance) throw std::runtime_error("loader lacks vkCreateInstance");

    uint32_t ver = VK_API_VERSION_1_1;
    if (vkf.vkEnumerateInstanceVersion) vkf.vkEnumerateInstanceVersion(&ver);
    inst.api = std::min(ver, static_cast<uint32_t>(VK_API_VERSION_1_3));
    if (inst.api < VK_API_VERSION_1_2) throw std::runtime_error("Vulkan instance < 1.2 is not supported");

    VkApplicationInfo ai = sinit<VkApplicationInfo>(VK_STRUCTURE_TYPE_APPLICATION_INFO);
    ai.pApplicationName = "wdb-probe";
    ai.apiVersion = inst.api;
    std::vector<const char*> exts, layers;
    if (!o.extensions.empty() && vkf.vkEnumerateInstanceExtensionProperties) {
        uint32_t n = 0;
        vkf.vkEnumerateInstanceExtensionProperties(nullptr, &n, nullptr);
        std::vector<VkExtensionProperties> avail(n);
        vkf.vkEnumerateInstanceExtensionProperties(nullptr, &n, avail.data());
        avail.resize(n);
        for (const std::string& e : o.extensions)
            for (const auto& a : avail)
                if (e == a.extensionName) { exts.push_back(e.c_str()); inst.exts.insert(e); break; }
    }
    if (!o.layers.empty() && vkf.vkEnumerateInstanceLayerProperties) {
        uint32_t n = 0;
        vkf.vkEnumerateInstanceLayerProperties(&n, nullptr);
        std::vector<VkLayerProperties> avail(n);
        vkf.vkEnumerateInstanceLayerProperties(&n, avail.data());
        avail.resize(n);
        for (const std::string& l : o.layers)
            for (const auto& a : avail)
                if (l == a.layerName) { layers.push_back(l.c_str()); inst.layers.insert(l); break; }
    }
    VkInstanceCreateInfo ci = sinit<VkInstanceCreateInfo>(VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO);
    ci.pApplicationInfo = &ai;
    ci.enabledExtensionCount = static_cast<uint32_t>(exts.size());
    ci.ppEnabledExtensionNames = exts.data();
    ci.enabledLayerCount = static_cast<uint32_t>(layers.size());
    ci.ppEnabledLayerNames = layers.data();
    WDBT_VK(vkf.vkCreateInstance(&ci, nullptr, &inst.h));

#define X(n) vkf.n = reinterpret_cast<PFN_##n>(vkf.vkGetInstanceProcAddr(inst.h, #n));
    WDBT_VK_INSTANCE_FNS(X)
    WDBT_VK_DEVICE_FNS(X)
#undef X

    uint32_t n = 0;
    WDBT_VK(vkf.vkEnumeratePhysicalDevices(inst.h, &n, nullptr));
    std::vector<VkPhysicalDevice> pds(n);
    WDBT_VK(vkf.vkEnumeratePhysicalDevices(inst.h, &n, pds.data()));
    pds.resize(n);
    for (VkPhysicalDevice h : pds) {
        PhysDev pd;
        pd.h = h;
        uint32_t ne = 0;
        vkf.vkEnumerateDeviceExtensionProperties(h, nullptr, &ne, nullptr);
        std::vector<VkExtensionProperties> eps(ne);
        vkf.vkEnumerateDeviceExtensionProperties(h, nullptr, &ne, eps.data());
        eps.resize(ne);
        for (const auto& e : eps) pd.exts.insert(e.extensionName);

        VkPhysicalDevicePCIBusInfoPropertiesEXT pci = sinit<VkPhysicalDevicePCIBusInfoPropertiesEXT>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PCI_BUS_INFO_PROPERTIES_EXT);
        VkPhysicalDeviceProperties2 p2 = sinit<VkPhysicalDeviceProperties2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2);
        const bool want_pci = pd.exts.count("VK_EXT_pci_bus_info") != 0;
        if (want_pci) p2.pNext = &pci;
        vkf.vkGetPhysicalDeviceProperties2(h, &p2);
        pd.name = p2.properties.deviceName;
        pd.vendor = p2.properties.vendorID;
        pd.device_id = p2.properties.deviceID;
        pd.api = p2.properties.apiVersion;
        pd.type = p2.properties.deviceType;
        if (want_pci) {
            pd.has_pci = true;
            pd.pci_domain = static_cast<int>(pci.pciDomain);
            pd.pci_bus = static_cast<int>(pci.pciBus);
            pd.pci_device = static_cast<int>(pci.pciDevice);
            pd.pci_function = static_cast<int>(pci.pciFunction);
        }

        VkPhysicalDeviceVulkan12Features f12 = sinit<VkPhysicalDeviceVulkan12Features>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES);
        VkPhysicalDeviceFeatures2 f2 = sinit<VkPhysicalDeviceFeatures2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2);
        f2.pNext = &f12;
        vkf.vkGetPhysicalDeviceFeatures2(h, &f2);
        pd.bda = f12.bufferDeviceAddress != VK_FALSE;
        pd.bda_replay = f12.bufferDeviceAddressCaptureReplay != VK_FALSE;
        pd.timeline = f12.timelineSemaphore != VK_FALSE;
        pd.shader_int64 = f2.features.shaderInt64 != VK_FALSE;
        inst.phys.push_back(std::move(pd));
    }
    std::stable_sort(inst.phys.begin(), inst.phys.end(), [](const PhysDev& a, const PhysDev& b) {
        return a.bdf() < b.bdf();
    });
}

namespace {

const PhysDev* find_by_bdf(const Instance& inst, const wdb::Bdf& b) {
    for (const PhysDev& p : inst.phys)
        if (p.has_pci && wdb::bdf_matches(b, p.pci_domain, p.pci_bus, p.pci_device, p.pci_function)) return &p;
    return nullptr;
}

const PhysDev* resolve_spec(const Instance& inst, const std::string& spec, const char* which, std::string* err) {
    auto b = wdb::parse_bdf(spec);
    if (!b) {
        *err = std::string("GPU ") + which + ": malformed BDF '" + spec + "'";
        return nullptr;
    }
    const PhysDev* p = find_by_bdf(inst, *b);
    if (!p) *err = std::string("GPU ") + which + ": no Vulkan device at " + wdb::format_bdf(*b);
    return p;
}

}  // namespace

bool select_devices(const Instance& inst, const std::string& arg_a, const std::string& arg_b, bool same_device,
                    int device_index, Selection* sel, std::string* err) {
    if (inst.phys.empty()) {
        *err = "no Vulkan physical devices";
        return false;
    }
    auto env = [](const char* n) { const char* v = std::getenv(n); return std::string(v ? v : ""); };
    std::string spec_a = !arg_a.empty() ? arg_a : env("WDB_GPU_A");
    std::string spec_b = !arg_b.empty() ? arg_b : env("WDB_GPU_B");
    const std::vector<wdb::PciGpu> gpus = wdb::enumerate_gpus();

    const PhysDev* a = nullptr;
    if (!spec_a.empty()) {
        a = resolve_spec(inst, spec_a, "A", err);
        if (!a) return false;
        sel->note = "A from " + std::string(!arg_a.empty() ? "--gpu-a" : "WDB_GPU_A");
    } else {
        std::vector<wdbt::GpuACand> cands;
        for (const wdb::PciGpu& g : gpus) {
            const PhysDev* p = find_by_bdf(inst, g.addr);
            if (p)
                cands.push_back({static_cast<int>(p - inst.phys.data()), g.vendor, g.boot_vga,
                                 p->type == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU});
        }
        wdbt::GpuAWhy why = wdbt::GpuAWhy::None;
        const int ia = wdbt::default_gpu_a(cands, device_index, static_cast<int>(inst.phys.size()), &why);
        if (ia < 0) {
            *err = "device index out of range";
            return false;
        }
        a = &inst.phys[static_cast<size_t>(ia)];
        if (why == wdbt::GpuAWhy::BootVgaAmd) {
            sel->note = "A = boot_vga AMD GPU";
        } else if (why == wdbt::GpuAWhy::BootVgaDiscrete) {
            char v[8];
            std::snprintf(v, sizeof v, "%04x", a->vendor);
            sel->note = std::string("A = boot_vga discrete GPU (vendor 0x") + v + ")";
        } else {
            sel->note = "A = physical device index " + std::to_string(device_index);
        }
    }
    sel->a = a;
    sel->same_device = same_device;
    if (same_device) {
        sel->b = a;
        sel->note += "; B = A (--same-device)";
        return true;
    }
    const PhysDev* b = nullptr;
    if (!spec_b.empty()) {
        b = resolve_spec(inst, spec_b, "B", err);
        if (!b) return false;
        sel->note += "; B from " + std::string(!arg_b.empty() ? "--gpu-b" : "WDB_GPU_B");
    } else {
        for (const PhysDev& p : inst.phys)
            if (&p != a && p.has_pci && p.vendor == 0x1002) { b = &p; break; }
        if (!b)
            for (const PhysDev& p : inst.phys)
                if (&p != a && p.vendor == a->vendor) { b = &p; break; }
        if (b) sel->note += "; B = the other GPU";
    }
    if (!b || b == a) {
        *err = "need two distinct GPUs (use --gpu-a/--gpu-b, or --same-device for a smoke test)";
        return false;
    }
    sel->b = b;
    return true;
}

// ---- Device -----------------------------------------------------------------------------------

Device::~Device() { destroy(); }

void Device::create(const PhysDev& pd, const std::string& lbl, const DeviceOpts& o, double op_timeout_s) {
    label = lbl;
    name = pd.name;
    bdf = pd.bdf();
    phys = pd.h;
    op_timeout_ns = static_cast<uint64_t>(op_timeout_s * 1e9);
    if (pd.api < VK_API_VERSION_1_2) throw std::runtime_error(label + ": device API < 1.2");
    if (!pd.timeline) throw std::runtime_error(label + ": timelineSemaphore not supported");
    if (!pd.shader_int64) throw std::runtime_error(label + ": shaderInt64 not supported");

    VkPhysicalDeviceProperties2 p2 = sinit<VkPhysicalDeviceProperties2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2);
    vkf.vkGetPhysicalDeviceProperties2(phys, &p2);
    props = p2.properties;
    ts_period_ns = props.limits.timestampPeriod;
    VkPhysicalDeviceMemoryProperties2 m2 = sinit<VkPhysicalDeviceMemoryProperties2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2);
    vkf.vkGetPhysicalDeviceMemoryProperties2(phys, &m2);
    mem = m2.memoryProperties;

    uint32_t nq = 0;
    vkf.vkGetPhysicalDeviceQueueFamilyProperties(phys, &nq, nullptr);
    std::vector<VkQueueFamilyProperties> qf(nq);
    vkf.vkGetPhysicalDeviceQueueFamilyProperties(phys, &nq, qf.data());
    int best = -1;
    for (uint32_t i = 0; i < nq; ++i) {  // prefer the universal queue (what games use), else any compute queue
        const VkQueueFlags f = qf[i].queueFlags;
        if (!(f & VK_QUEUE_COMPUTE_BIT) || qf[i].timestampValidBits == 0) continue;
        if (best < 0 || ((f & VK_QUEUE_GRAPHICS_BIT) && !(qf[static_cast<size_t>(best)].queueFlags & VK_QUEUE_GRAPHICS_BIT)))
            best = static_cast<int>(i);
    }
    if (best < 0) throw std::runtime_error(label + ": no compute queue family with timestamps");
    qfam = static_cast<uint32_t>(best);
    ts_valid_bits = qf[qfam].timestampValidBits;

    std::vector<const char*> exts;
    auto want = [&](const char* e) {
        if (pd.exts.count(e)) { exts.push_back(e); enabled.insert(e); }
    };
    if (o.external) {
        want("VK_KHR_external_memory_fd");
        want("VK_EXT_external_memory_dma_buf");
        want("VK_KHR_external_semaphore_fd");
        want("VK_EXT_external_memory_host");  // hostshare --cross-sync: one host pointer imported on both devices
    }
    if (o.budget) want("VK_EXT_memory_budget");
    if (o.host_import) want("VK_EXT_external_memory_host");

    bda = pd.bda;
    bda_replay = pd.bda && pd.bda_replay && o.bda_replay;
    timeline = true;
    VkPhysicalDeviceVulkan12Features f12 = sinit<VkPhysicalDeviceVulkan12Features>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES);
    f12.bufferDeviceAddress = bda ? VK_TRUE : VK_FALSE;
    f12.bufferDeviceAddressCaptureReplay = bda_replay ? VK_TRUE : VK_FALSE;
    f12.timelineSemaphore = VK_TRUE;
    VkPhysicalDeviceFeatures2 f2 = sinit<VkPhysicalDeviceFeatures2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2);
    f2.pNext = &f12;
    f2.features.shaderInt64 = VK_TRUE;

    const float prio = 1.0f;
    VkDeviceQueueCreateInfo qi = sinit<VkDeviceQueueCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO);
    qi.queueFamilyIndex = qfam;
    qi.queueCount = 1;
    qi.pQueuePriorities = &prio;
    VkDeviceCreateInfo di = sinit<VkDeviceCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO);
    di.pNext = &f2;
    di.queueCreateInfoCount = 1;
    di.pQueueCreateInfos = &qi;
    di.enabledExtensionCount = static_cast<uint32_t>(exts.size());
    di.ppEnabledExtensionNames = exts.data();
    WDBT_VK(vkf.vkCreateDevice(phys, &di, nullptr, &dev));
    vkf.vkGetDeviceQueue(dev, qfam, 0, &queue);

    VkCommandPoolCreateInfo pi = sinit<VkCommandPoolCreateInfo>(VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO);
    pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pi.queueFamilyIndex = qfam;
    WDBT_VK(vkf.vkCreateCommandPool(dev, &pi, nullptr, &pool));
    fence = make_fence();
}

void Device::destroy() {
    if (!dev) return;
    if (!poisoned) {
        vkf.vkDeviceWaitIdle(dev);
        if (fence) vkf.vkDestroyFence(dev, fence, nullptr);
        if (pool) vkf.vkDestroyCommandPool(dev, pool, nullptr);
        vkf.vkDestroyDevice(dev, nullptr);
    }
    dev = nullptr;
    fence = VK_NULL_HANDLE;
    pool = VK_NULL_HANDLE;
}

bool Device::can_export_dmabuf() const {
    return has_ext("VK_KHR_external_memory_fd") && has_ext("VK_EXT_external_memory_dma_buf") &&
           vkf.vkGetMemoryFdKHR && vkf.vkGetMemoryFdPropertiesKHR;
}

int Device::find_type(uint32_t bits, VkMemoryPropertyFlags req, VkMemoryPropertyFlags forbid,
                      VkMemoryPropertyFlags prefer) const {
    int best = -1, best_score = -1;
    for (uint32_t i = 0; i < mem.memoryTypeCount; ++i) {
        if (!(bits & (1u << i))) continue;
        const VkMemoryPropertyFlags f = mem.memoryTypes[i].propertyFlags;
        if ((f & req) != req || (f & forbid)) continue;
        const int score = __builtin_popcount(f & prefer);
        if (score > best_score) { best = static_cast<int>(i); best_score = score; }
    }
    return best;
}

std::string Device::describe_type(uint32_t i) const {
    if (i >= mem.memoryTypeCount) return "type ?";
    const VkMemoryPropertyFlags f = mem.memoryTypes[i].propertyFlags;
    std::string s = "type " + std::to_string(i) + " [";
    auto add = [&](VkMemoryPropertyFlags bit, const char* n) {
        if (f & bit) { if (s.back() != '[') s += '|'; s += n; }
    };
    add(VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, "DEVICE_LOCAL");
    add(VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, "HOST_VISIBLE");
    add(VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, "HOST_COHERENT");
    add(VK_MEMORY_PROPERTY_HOST_CACHED_BIT, "HOST_CACHED");
    add(VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT, "LAZY");
    s += "] heap " + std::to_string(mem.memoryTypes[i].heapIndex) + " (" +
         std::to_string(heap_size(i) / MiB) + " MiB)";
    return s;
}

MemUsage Device::mem_usage() const {
    MemUsage u;
    if (!has_ext("VK_EXT_memory_budget")) return u;
    VkPhysicalDeviceMemoryBudgetPropertiesEXT bp = sinit<VkPhysicalDeviceMemoryBudgetPropertiesEXT>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT);
    VkPhysicalDeviceMemoryProperties2 m2 = sinit<VkPhysicalDeviceMemoryProperties2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2);
    m2.pNext = &bp;
    vkf.vkGetPhysicalDeviceMemoryProperties2(phys, &m2);
    for (uint32_t i = 0; i < m2.memoryProperties.memoryHeapCount; ++i) {
        const bool local = (m2.memoryProperties.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0;
        (local ? u.local_used : u.nonlocal_used) += bp.heapUsage[i];
        (local ? u.local_budget : u.nonlocal_budget) += bp.heapBudget[i];
    }
    u.valid = true;
    return u;
}

VkCommandBuffer Device::alloc_cb() {
    VkCommandBufferAllocateInfo ai = sinit<VkCommandBufferAllocateInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO);
    ai.commandPool = pool;
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 1;
    VkCommandBuffer cb = nullptr;
    WDBT_VK(vkf.vkAllocateCommandBuffers(dev, &ai, &cb));
    return cb;
}

void Device::free_cb(VkCommandBuffer cb) {
    if (cb && !poisoned) vkf.vkFreeCommandBuffers(dev, pool, 1, &cb);
}

void Device::begin(VkCommandBuffer cb) {
    VkCommandBufferBeginInfo bi = sinit<VkCommandBufferBeginInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO);
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    WDBT_VK(vkf.vkBeginCommandBuffer(cb, &bi));
}

void Device::end(VkCommandBuffer cb) { WDBT_VK(vkf.vkEndCommandBuffer(cb)); }

VkFence Device::make_fence(bool signalled) {
    VkFenceCreateInfo fi = sinit<VkFenceCreateInfo>(VK_STRUCTURE_TYPE_FENCE_CREATE_INFO);
    if (signalled) fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    VkFence f = VK_NULL_HANDLE;
    WDBT_VK(vkf.vkCreateFence(dev, &fi, nullptr, &f));
    return f;
}

void Device::destroy_fence(VkFence f) {
    if (f && !poisoned) vkf.vkDestroyFence(dev, f, nullptr);
}

VkSemaphore Device::make_semaphore(bool tl, VkExternalSemaphoreHandleTypeFlags export_types) {
    VkSemaphoreTypeCreateInfo ti = sinit<VkSemaphoreTypeCreateInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO);
    ti.semaphoreType = tl ? VK_SEMAPHORE_TYPE_TIMELINE : VK_SEMAPHORE_TYPE_BINARY;
    VkExportSemaphoreCreateInfo ei = sinit<VkExportSemaphoreCreateInfo>(VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO);
    ei.handleTypes = export_types;
    VkSemaphoreCreateInfo si = sinit<VkSemaphoreCreateInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO);
    const void* chain = nullptr;
    if (export_types) { ei.pNext = chain; chain = &ei; }
    if (tl) { ti.pNext = chain; chain = &ti; }
    si.pNext = chain;
    VkSemaphore s = VK_NULL_HANDLE;
    WDBT_VK(vkf.vkCreateSemaphore(dev, &si, nullptr, &s));
    return s;
}

void Device::destroy_semaphore(VkSemaphore s) {
    if (s && !poisoned) vkf.vkDestroySemaphore(dev, s, nullptr);
}

VkResult Device::submit(const Submit& s) {
    std::vector<uint64_t> wv = s.wait_val, sv = s.signal_val;
    wv.resize(s.wait.size(), 0);
    sv.resize(s.signal.size(), 0);
    std::vector<VkPipelineStageFlags> ws = s.wait_stage;
    ws.resize(s.wait.size(), VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    VkTimelineSemaphoreSubmitInfo ti = sinit<VkTimelineSemaphoreSubmitInfo>(VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO);
    ti.waitSemaphoreValueCount = static_cast<uint32_t>(wv.size());
    ti.pWaitSemaphoreValues = wv.data();
    ti.signalSemaphoreValueCount = static_cast<uint32_t>(sv.size());
    ti.pSignalSemaphoreValues = sv.data();
    VkSubmitInfo si = sinit<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
    if (s.timeline) si.pNext = &ti;
    si.waitSemaphoreCount = static_cast<uint32_t>(s.wait.size());
    si.pWaitSemaphores = s.wait.data();
    si.pWaitDstStageMask = ws.data();
    if (s.cb) { si.commandBufferCount = 1; si.pCommandBuffers = &s.cb; }
    si.signalSemaphoreCount = static_cast<uint32_t>(s.signal.size());
    si.pSignalSemaphores = s.signal.data();
    return vkf.vkQueueSubmit(queue, 1, &si, s.fence);
}

void Device::wait_fence(VkFence f, const char* what) {
    const VkResult r = vkf.vkWaitForFences(dev, 1, &f, VK_TRUE, op_timeout_ns);
    if (r == VK_TIMEOUT) {
        poisoned = true;
        throw TimeoutFail(label + ": timeout waiting for fence (" + what + ")");
    }
    if (r != VK_SUCCESS) throw VkFail(r, std::string("vkWaitForFences ") + what);
}

void Device::reset_fence(VkFence f) { WDBT_VK(vkf.vkResetFences(dev, 1, &f)); }

void Device::wait_timeline(VkSemaphore s, uint64_t value, const char* what) {
    VkSemaphoreWaitInfo wi = sinit<VkSemaphoreWaitInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO);
    wi.semaphoreCount = 1;
    wi.pSemaphores = &s;
    wi.pValues = &value;
    const VkResult r = vkf.vkWaitSemaphores(dev, &wi, op_timeout_ns);
    if (r == VK_TIMEOUT) {
        poisoned = true;
        throw TimeoutFail(label + ": timeout waiting for timeline semaphore (" + what + ")");
    }
    if (r != VK_SUCCESS) throw VkFail(r, std::string("vkWaitSemaphores ") + what);
}

void Device::signal_timeline(VkSemaphore s, uint64_t value) {
    VkSemaphoreSignalInfo si = sinit<VkSemaphoreSignalInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO);
    si.semaphore = s;
    si.value = value;
    WDBT_VK(vkf.vkSignalSemaphore(dev, &si));
}

void Device::submit_wait(VkCommandBuffer cb, const char* what) {
    reset_fence(fence);
    Submit s;
    s.cb = cb;
    s.fence = fence;
    WDBT_VK(submit(s));
    wait_fence(fence, what);
}

// ---- Buffers ----------------------------------------------------------------------------------

Buffer& Buffer::operator=(Buffer&& o) noexcept {
    if (this != &o) {
        destroy();
        d = o.d; buf = o.buf; mem = o.mem; size = o.size; alloc_size = o.alloc_size; type = o.type;
        props = o.props; addr = o.addr; opaque_mem = o.opaque_mem; opaque_buf = o.opaque_buf; ptr = o.ptr;
        o.d = nullptr; o.buf = VK_NULL_HANDLE; o.mem = VK_NULL_HANDLE; o.ptr = nullptr;
    }
    return *this;
}

void Buffer::destroy() {
    if (d && !d->poisoned) {
        if (ptr) vkf.vkUnmapMemory(d->dev, mem);
        if (buf) vkf.vkDestroyBuffer(d->dev, buf, nullptr);
        if (mem) vkf.vkFreeMemory(d->dev, mem, nullptr);
    }
    buf = VK_NULL_HANDLE;
    mem = VK_NULL_HANDLE;
    ptr = nullptr;
}

void* Buffer::map() {
    if (!ptr) WDBT_VK(vkf.vkMapMemory(d->dev, mem, 0, VK_WHOLE_SIZE, 0, &ptr));
    return ptr;
}

void Buffer::unmap() {
    if (ptr) vkf.vkUnmapMemory(d->dev, mem);
    ptr = nullptr;
}

void Buffer::flush() const {
    if (coherent()) return;
    VkMappedMemoryRange r = sinit<VkMappedMemoryRange>(VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE);
    r.memory = mem;
    r.size = VK_WHOLE_SIZE;
    vkf.vkFlushMappedMemoryRanges(d->dev, 1, &r);
}

void Buffer::invalidate() const {
    if (coherent()) return;
    VkMappedMemoryRange r = sinit<VkMappedMemoryRange>(VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE);
    r.memory = mem;
    r.size = VK_WHOLE_SIZE;
    vkf.vkInvalidateMappedMemoryRanges(d->dev, 1, &r);
}

VkResult create_buffer(Device& d, const BufferSpec& s, Buffer* out, const char** stage, bool* fd_consumed) {
    if (fd_consumed) *fd_consumed = false;
    Buffer b;
    b.d = &d;
    b.size = s.size;
    const bool bda = s.bda || s.replay;
    const bool importing = s.import_fd >= 0;

    const VkExternalMemoryHandleTypeFlags ext = s.export_types | (importing ? static_cast<uint32_t>(s.import_type) : 0u);
    VkExternalMemoryBufferCreateInfo ebi = sinit<VkExternalMemoryBufferCreateInfo>(VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO);
    ebi.handleTypes = ext;
    VkBufferOpaqueCaptureAddressCreateInfo oci = sinit<VkBufferOpaqueCaptureAddressCreateInfo>(VK_STRUCTURE_TYPE_BUFFER_OPAQUE_CAPTURE_ADDRESS_CREATE_INFO);
    oci.opaqueCaptureAddress = s.opaque_buf;
    const void* chain = nullptr;
    if (ext) { ebi.pNext = chain; chain = &ebi; }
    if (s.replay && s.use_opaque) { oci.pNext = chain; chain = &oci; }
    VkBufferCreateInfo bi = sinit<VkBufferCreateInfo>(VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO);
    bi.pNext = chain;
    if (s.replay) bi.flags = VK_BUFFER_CREATE_DEVICE_ADDRESS_CAPTURE_REPLAY_BIT;
    bi.size = s.size;
    bi.usage = s.usage | (bda ? static_cast<VkBufferUsageFlags>(VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT) : 0u);
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

    *stage = "create_buffer";
    VkResult r = vkf.vkCreateBuffer(d.dev, &bi, nullptr, &b.buf);
    if (r != VK_SUCCESS) return r;
    VkMemoryRequirements mr{};
    vkf.vkGetBufferMemoryRequirements(d.dev, b.buf, &mr);

    uint32_t bits = mr.memoryTypeBits;
    if (importing) bits &= s.import_type_bits;
    int type = -1;
    if (s.force_type >= 0) type = ((bits >> s.force_type) & 1u) ? s.force_type : -1;
    else type = d.find_type(bits, s.req, s.forbid, s.prefer);
    if (type < 0) {
        *stage = "no_memory_type";
        return VK_ERROR_FEATURE_NOT_PRESENT;
    }
    b.type = static_cast<uint32_t>(type);
    b.props = d.mem.memoryTypes[type].propertyFlags;

    VkMemoryAllocateFlagsInfo fi = sinit<VkMemoryAllocateFlagsInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO);
    fi.flags = (bda ? static_cast<VkMemoryAllocateFlags>(VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT) : 0u) |
               (s.replay ? static_cast<VkMemoryAllocateFlags>(VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_CAPTURE_REPLAY_BIT) : 0u);
    VkMemoryOpaqueCaptureAddressAllocateInfo mi = sinit<VkMemoryOpaqueCaptureAddressAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_OPAQUE_CAPTURE_ADDRESS_ALLOCATE_INFO);
    mi.opaqueCaptureAddress = s.opaque_mem;
    VkExportMemoryAllocateInfo ei = sinit<VkExportMemoryAllocateInfo>(VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO);
    ei.handleTypes = s.export_types;
    VkImportMemoryFdInfoKHR ii = sinit<VkImportMemoryFdInfoKHR>(VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR);
    ii.handleType = s.import_type;
    ii.fd = s.import_fd;
    const void* achain = nullptr;
    if (s.export_types) { ei.pNext = achain; achain = &ei; }
    if (importing) { ii.pNext = achain; achain = &ii; }
    if (s.replay && s.use_opaque) { mi.pNext = achain; achain = &mi; }
    if (fi.flags) { fi.pNext = achain; achain = &fi; }
    VkMemoryAllocateInfo ai = sinit<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
    ai.pNext = achain;
    ai.allocationSize = importing ? std::max<VkDeviceSize>(s.alloc_size_override, mr.size) : mr.size;
    ai.memoryTypeIndex = b.type;
    b.alloc_size = ai.allocationSize;

    *stage = "allocate";
    r = vkf.vkAllocateMemory(d.dev, &ai, nullptr, &b.mem);
    if (r != VK_SUCCESS) { b.mem = VK_NULL_HANDLE; return r; }
    if (importing && fd_consumed) *fd_consumed = true;  // the driver owns the fd from here on, whatever happens next
    *stage = "bind";
    r = vkf.vkBindBufferMemory(d.dev, b.buf, b.mem, 0);
    if (r != VK_SUCCESS) return r;

    if (bda) {
        *stage = "get_address";
        VkBufferDeviceAddressInfo ba = sinit<VkBufferDeviceAddressInfo>(VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO);
        ba.buffer = b.buf;
        b.addr = vkf.vkGetBufferDeviceAddress(d.dev, &ba);
        if (s.replay) {
            if (s.use_opaque) {
                b.opaque_mem = s.opaque_mem;
                b.opaque_buf = s.opaque_buf;
            } else {
                *stage = "get_opaque";
                VkDeviceMemoryOpaqueCaptureAddressInfo mo = sinit<VkDeviceMemoryOpaqueCaptureAddressInfo>(VK_STRUCTURE_TYPE_DEVICE_MEMORY_OPAQUE_CAPTURE_ADDRESS_INFO);
                mo.memory = b.mem;
                b.opaque_mem = vkf.vkGetDeviceMemoryOpaqueCaptureAddress(d.dev, &mo);
                VkBufferDeviceAddressInfo bo = sinit<VkBufferDeviceAddressInfo>(VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO);
                bo.buffer = b.buf;
                b.opaque_buf = vkf.vkGetBufferOpaqueCaptureAddress(d.dev, &bo);
            }
        }
    }
    *stage = "ok";
    *out = std::move(b);
    return VK_SUCCESS;
}

Buffer make_buffer(Device& d, const BufferSpec& s) {
    Buffer b;
    const char* stage = "";
    const VkResult r = create_buffer(d, s, &b, &stage);
    if (r != VK_SUCCESS) throw VkFail(r, d.label + ": buffer " + stage + " (" + std::to_string(s.size) + " bytes)");
    return b;
}

int export_fd(Buffer& b, VkExternalMemoryHandleTypeFlagBits type) {
    VkMemoryGetFdInfoKHR gi = sinit<VkMemoryGetFdInfoKHR>(VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR);
    gi.memory = b.mem;
    gi.handleType = type;
    int fd = -1;
    WDBT_VK(vkf.vkGetMemoryFdKHR(b.d->dev, &gi, &fd));
    return fd;
}

uint32_t dmabuf_type_bits(Device& d, int fd) {
    auto fp = sinit<VkMemoryFdPropertiesKHR>(VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR);
    WDBT_VK(vkf.vkGetMemoryFdPropertiesKHR(d.dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, fd, &fp));
    return fp.memoryTypeBits;
}

VkResult import_dmabuf(Device& d, int fd, uint64_t size, uint64_t alloc_size, const std::vector<ImportAttempt>& attempts,
                       const BufferSpec& base, Buffer* out, std::string* how) {
    const uint32_t bits = dmabuf_type_bits(d, fd);
    VkResult last = VK_ERROR_FEATURE_NOT_PRESENT;
    for (const ImportAttempt& at : attempts) {
        BufferSpec s = base;
        s.size = size;
        s.req = at.req;
        s.forbid = at.forbid;
        s.import_type = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        s.import_type_bits = bits;
        s.alloc_size_override = alloc_size;
        s.import_fd = dup(fd);
        if (s.import_fd < 0) return VK_ERROR_INVALID_EXTERNAL_HANDLE;
        const char* stage = "";
        bool consumed = false;
        last = create_buffer(d, s, out, &stage, &consumed);
        if (last == VK_SUCCESS) {
            *how = at.label;
            return VK_SUCCESS;
        }
        if (!consumed) close(s.import_fd);  // the driver only takes the fd once the import allocation succeeded
        *how = std::string(at.label) + " failed at " + stage + " " + vk_result_name(last);
    }
    return last;
}

DmabufSupport query_dmabuf_support(Device& d, VkBufferUsageFlags usage) {
    auto info = sinit<VkPhysicalDeviceExternalBufferInfo>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO);
    info.usage = usage;
    info.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    auto props = sinit<VkExternalBufferProperties>(VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES);
    vkf.vkGetPhysicalDeviceExternalBufferProperties(d.phys, &info, &props);
    DmabufSupport s;
    const VkExternalMemoryFeatureFlags f = props.externalMemoryProperties.externalMemoryFeatures;
    s.exportable = (f & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT) != 0;
    s.importable = (f & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT) != 0;
    return s;
}

// ---- Timestamps, barriers, pipelines ---------------------------------------------------------

GpuTimer::GpuTimer(Device& d, uint32_t count, uint32_t valid_bits)
    : d_(d), count_(count), bits_(valid_bits ? valid_bits : d.ts_valid_bits) {
    VkQueryPoolCreateInfo qi = sinit<VkQueryPoolCreateInfo>(VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO);
    qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
    qi.queryCount = count;
    WDBT_VK(vkf.vkCreateQueryPool(d.dev, &qi, nullptr, &pool_));
}

GpuTimer::~GpuTimer() {
    if (pool_ && !d_.poisoned) vkf.vkDestroyQueryPool(d_.dev, pool_, nullptr);
}

void GpuTimer::reset(VkCommandBuffer cb) { vkf.vkCmdResetQueryPool(cb, pool_, 0, count_); }

void GpuTimer::stamp(VkCommandBuffer cb, uint32_t idx, bool bottom) {
    vkf.vkCmdWriteTimestamp(cb, bottom ? VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                            pool_, idx);
}

std::vector<uint64_t> GpuTimer::read() {
    std::vector<uint64_t> t(count_);
    WDBT_VK(vkf.vkGetQueryPoolResults(d_.dev, pool_, 0, count_, t.size() * sizeof(uint64_t), t.data(),
                                      sizeof(uint64_t), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));
    if (bits_ < 64) {
        const uint64_t mask = (1ull << bits_) - 1;
        for (uint64_t& v : t) v &= mask;
    }
    return t;
}

double GpuTimer::ms(const std::vector<uint64_t>& t, uint32_t i, uint32_t j) const {
    return static_cast<double>(t[j] - t[i]) * static_cast<double>(d_.ts_period_ns) / 1e6;
}

void cmd_barrier(VkCommandBuffer cb, VkPipelineStageFlags src, VkAccessFlags src_acc, VkPipelineStageFlags dst,
                 VkAccessFlags dst_acc) {
    VkMemoryBarrier mb = sinit<VkMemoryBarrier>(VK_STRUCTURE_TYPE_MEMORY_BARRIER);
    mb.srcAccessMask = src_acc;
    mb.dstAccessMask = dst_acc;
    vkf.vkCmdPipelineBarrier(cb, src, dst, 0, 1, &mb, 0, nullptr, 0, nullptr);
}

void ComputePipe::destroy() {
    if (d && !d->poisoned) {
        if (pipe) vkf.vkDestroyPipeline(d->dev, pipe, nullptr);
        if (layout) vkf.vkDestroyPipelineLayout(d->dev, layout, nullptr);
        if (sm) vkf.vkDestroyShaderModule(d->dev, sm, nullptr);
    }
    pipe = VK_NULL_HANDLE;
    layout = VK_NULL_HANDLE;
    sm = VK_NULL_HANDLE;
}

void make_compute_pipe(Device& d, const uint32_t* spv, size_t spv_bytes, uint32_t pc_bytes, ComputePipe* out) {
    out->d = &d;
    VkShaderModuleCreateInfo si = sinit<VkShaderModuleCreateInfo>(VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
    si.codeSize = spv_bytes;
    si.pCode = spv;
    WDBT_VK(vkf.vkCreateShaderModule(d.dev, &si, nullptr, &out->sm));
    VkPushConstantRange pr{VK_SHADER_STAGE_COMPUTE_BIT, 0, pc_bytes};
    VkPipelineLayoutCreateInfo li = sinit<VkPipelineLayoutCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
    li.pushConstantRangeCount = 1;
    li.pPushConstantRanges = &pr;
    WDBT_VK(vkf.vkCreatePipelineLayout(d.dev, &li, nullptr, &out->layout));
    VkComputePipelineCreateInfo pi = sinit<VkComputePipelineCreateInfo>(VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO);
    pi.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    pi.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    pi.stage.module = out->sm;
    pi.stage.pName = "main";
    pi.layout = out->layout;
    WDBT_VK(vkf.vkCreateComputePipelines(d.dev, VK_NULL_HANDLE, 1, &pi, nullptr, &out->pipe));
}

// ---- Misc -------------------------------------------------------------------------------------

void ScopedFd::reset() {
    if (fd_ >= 0) close(fd_);
    fd_ = -1;
}

uint64_t read_mem_available() {
    FILE* f = std::fopen("/proc/meminfo", "r");
    if (!f) return 0;
    std::string text;
    char buf[4096];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0 && text.size() < (1u << 20)) text.append(buf, n);
    std::fclose(f);
    return parse_meminfo_available(text);
}

HeapBudgetIn Device::heap_budget_in(uint32_t type) const {
    HeapBudgetIn h;
    const uint32_t heap = mem.memoryTypes[type].heapIndex;
    h.heap_size = mem.memoryHeaps[heap].size;
    h.host_backed = props.deviceType != VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ||
                    !(mem.memoryHeaps[heap].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT);
    if (h.host_backed) h.mem_available = read_mem_available();
    if (has_ext("VK_EXT_memory_budget")) {
        VkPhysicalDeviceMemoryBudgetPropertiesEXT bp = sinit<VkPhysicalDeviceMemoryBudgetPropertiesEXT>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT);
        VkPhysicalDeviceMemoryProperties2 m2 = sinit<VkPhysicalDeviceMemoryProperties2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2);
        m2.pNext = &bp;
        vkf.vkGetPhysicalDeviceMemoryProperties2(this->phys, &m2);
        h.have_budget = true;
        h.budget = bp.heapBudget[heap];
        h.usage = bp.heapUsage[heap];
    }
    return h;
}

uint64_t choose_budget(const Device& a, uint32_t ta, const Device* b, uint32_t tb, uint64_t requested,
                       const std::string& label) {
    Reporter& r = Reporter::get();
    const uint32_t sharers = b && a.phys == b->phys ? 2 : 1;
    HeapBudgetIn ia = a.heap_budget_in(ta), ib = b ? b->heap_budget_in(tb) : HeapBudgetIn{};
    ia.sharers = ib.sharers = sharers;
    const HeapBudgetOut oa = safe_heap_bytes(ia), ob = b ? safe_heap_bytes(ib) : HeapBudgetOut{UINT64_MAX, ""};
    auto line = [&](const char* who, const HeapBudgetIn& i, const HeapBudgetOut& o) {
        r.line("  budget[%s] %s: heap %llu MiB, budget %s%llu MiB used %llu MiB%s -> safe %llu MiB (%s)", label.c_str(), who,
               static_cast<unsigned long long>(i.heap_size / MiB), i.have_budget ? "" : "n/a ",
               static_cast<unsigned long long>(i.budget / MiB), static_cast<unsigned long long>(i.usage / MiB),
               i.host_backed ? (i.mem_available ? "" : ", MemAvailable unknown") : "",
               static_cast<unsigned long long>(o.bytes / MiB), o.why.c_str());
    };
    line("A", ia, oa);
    if (b) line("B", ib, ob);
    if (ia.host_backed && ia.mem_available)
        r.line("  budget[%s] host MemAvailable %llu MiB", label.c_str(), static_cast<unsigned long long>(ia.mem_available / MiB));
    const uint64_t chosen = std::min({requested, oa.bytes, ob.bytes});
    r.line("  budget[%s] chosen %llu MiB per device (requested %llu MiB)", label.c_str(),
           static_cast<unsigned long long>(chosen / MiB), static_cast<unsigned long long>(requested / MiB));
    return chosen;
}

SysfsMem read_sysfs_mem(const std::string& bdf) {
    SysfsMem m;
    if (bdf.empty()) return m;
    auto rd = [&](const char* leaf, uint64_t* v) {
        FILE* f = std::fopen(("/sys/bus/pci/devices/" + bdf + "/" + leaf).c_str(), "r");
        if (!f) return false;
        unsigned long long x = 0;
        const bool ok = std::fscanf(f, "%llu", &x) == 1;
        std::fclose(f);
        *v = x;
        return ok;
    };
    m.ok = rd("mem_info_vram_used", &m.vram_used) && rd("mem_info_gtt_used", &m.gtt_used);
    return m;
}

double pci_link_ceiling_gbps(const std::string& bdf) {
    auto want = wdb::parse_bdf(bdf);
    if (!want) return 0;
    for (const wdb::PciGpu& g : wdb::enumerate_gpus())
        if (g.addr == *want) return pcie_ceiling_gbps(g.path_link_speed_cur, g.path_link_width_cur);
    return 0;
}

std::string pci_link_summary_of(const wdb::PciGpu& g) {
    char buf[384];
    std::snprintf(buf, sizeof buf, "link: %s x%d (max %s x%d)%s",
                  g.path_link_speed_cur.empty() ? "?" : g.path_link_speed_cur.c_str(), g.path_link_width_cur,
                  g.link_speed_max.empty() ? "?" : g.link_speed_max.c_str(), g.link_width_max, g.boot_vga ? " boot_vga" : "");
    std::string s = buf;
    std::snprintf(buf, sizeof buf, "; path: narrowest x%d at %s, slowest %s at %s, %d hop(s) above the card; endpoint: %s x%d",
                  g.path_link_width_cur, g.path_narrowest_bdf.empty() ? "?" : g.path_narrowest_bdf.c_str(),
                  g.path_link_speed_cur.empty() ? "?" : g.path_link_speed_cur.c_str(),
                  g.path_slowest_bdf.empty() ? "?" : g.path_slowest_bdf.c_str(), g.path_hops,
                  g.link_speed_cur.empty() ? "?" : g.link_speed_cur.c_str(), g.link_width_cur);
    return s + buf;
}

std::string pci_link_summary(const std::string& bdf) {
    auto want = wdb::parse_bdf(bdf);
    if (!want) return "link: unknown (no PCI info)";
    for (const wdb::PciGpu& g : wdb::enumerate_gpus()) {
        if (!(g.addr == *want)) continue;
        return pci_link_summary_of(g);
    }
    return "link: unknown (not in sysfs)";
}

void report_device(const char* prefix, const PhysDev& pd, const Device* d) {
    Reporter& r = Reporter::get();
    r.line("%s: %s vendor=0x%04x device=0x%04x api=%u.%u.%u bdf=%s", prefix, pd.name.c_str(), pd.vendor,
           pd.device_id, VK_API_VERSION_MAJOR(pd.api), VK_API_VERSION_MINOR(pd.api), VK_API_VERSION_PATCH(pd.api),
           pd.has_pci ? pd.bdf().c_str() : "n/a");
    r.line("%s: %s", prefix, pci_link_summary(pd.bdf()).c_str());
    r.line("%s: bufferDeviceAddress=%d captureReplay=%d dma_buf_ext=%d sync_fd_ext=%d budget_ext=%d", prefix, pd.bda,
           pd.bda_replay, pd.exts.count("VK_EXT_external_memory_dma_buf") != 0 &&
                              pd.exts.count("VK_KHR_external_memory_fd") != 0,
           pd.exts.count("VK_KHR_external_semaphore_fd") != 0, pd.exts.count("VK_EXT_memory_budget") != 0);
    if (d) {
        for (uint32_t i = 0; i < d->mem.memoryTypeCount; ++i) r.line("%s: %s", prefix, d->describe_type(i).c_str());
    }
}

}  // namespace wdbt
