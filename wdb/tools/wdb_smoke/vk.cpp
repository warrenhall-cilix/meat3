#include "vk.h"

#include <dlfcn.h>
#include <sys/mman.h>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>

#include "window.h"

extern char** environ;

namespace smoke {

Api vk;
DebugState g_debug;

const char* vk_result_name(VkResult r) {
    switch (r) {
#define R(x) case x: return #x;
        R(VK_SUCCESS) R(VK_NOT_READY) R(VK_TIMEOUT) R(VK_EVENT_SET) R(VK_EVENT_RESET) R(VK_INCOMPLETE)
        R(VK_ERROR_OUT_OF_HOST_MEMORY) R(VK_ERROR_OUT_OF_DEVICE_MEMORY) R(VK_ERROR_INITIALIZATION_FAILED)
        R(VK_ERROR_DEVICE_LOST) R(VK_ERROR_MEMORY_MAP_FAILED) R(VK_ERROR_LAYER_NOT_PRESENT)
        R(VK_ERROR_EXTENSION_NOT_PRESENT) R(VK_ERROR_FEATURE_NOT_PRESENT) R(VK_ERROR_INCOMPATIBLE_DRIVER)
        R(VK_ERROR_TOO_MANY_OBJECTS) R(VK_ERROR_FORMAT_NOT_SUPPORTED) R(VK_ERROR_FRAGMENTED_POOL)
        R(VK_ERROR_UNKNOWN) R(VK_ERROR_OUT_OF_POOL_MEMORY) R(VK_ERROR_INVALID_EXTERNAL_HANDLE)
        R(VK_ERROR_FRAGMENTATION) R(VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS) R(VK_ERROR_SURFACE_LOST_KHR)
        R(VK_ERROR_NATIVE_WINDOW_IN_USE_KHR) R(VK_SUBOPTIMAL_KHR) R(VK_ERROR_OUT_OF_DATE_KHR)
#undef R
        default: return "VK_RESULT_?";
    }
}

// ---- Stage marker in shared memory ------------------------------------------------------------

namespace {
char* g_stage = nullptr;
constexpr size_t kStageBytes = 256;
}  // namespace

void init_stage_shm() {
    void* p = mmap(nullptr, kStageBytes, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    g_stage = p == MAP_FAILED ? nullptr : static_cast<char*>(p);
    if (g_stage) std::snprintf(g_stage, kStageBytes, "start");
}

void set_stage(const char* fmt, ...) {
    if (!g_stage) return;
    char b[kStageBytes];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    std::memcpy(g_stage, b, kStageBytes);
}

std::string read_stage() {
    if (!g_stage) return "?";
    char b[kStageBytes];
    std::memcpy(b, g_stage, kStageBytes);
    b[kStageBytes - 1] = 0;
    return b;
}

// ---- Debug messenger --------------------------------------------------------------------------

void DebugState::add(bool error, const std::string& msg) {
    (error ? errors : warnings).fetch_add(1);
    std::lock_guard<std::mutex> lk(mu);
    if (first.size() < 24) first.push_back(std::string(error ? "ERROR " : "WARN  ") + msg);
}

namespace {

VKAPI_ATTR VkBool32 VKAPI_CALL debug_cb(VkDebugUtilsMessageSeverityFlagBitsEXT sev, VkDebugUtilsMessageTypeFlagsEXT,
                                        const VkDebugUtilsMessengerCallbackDataEXT* d, void*) {
    const bool err = (sev & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) != 0;
    const bool warn = (sev & VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT) != 0;
    if (d && d->pMessageIdName && std::strcmp(d->pMessageIdName, "Loader Message") == 0) return VK_FALSE;  // loader chatter
    if (err || warn) {
        std::string m = d && d->pMessageIdName ? d->pMessageIdName : "-";
        m += ": ";
        m += d && d->pMessage ? d->pMessage : "";
        if (m.size() > 700) m.resize(700);
        g_debug.add(err, m);
    }
    return VK_FALSE;
}

VkDebugUtilsMessengerCreateInfoEXT messenger_info() {
    auto mi = sinit<VkDebugUtilsMessengerCreateInfoEXT>(VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT);
    mi.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT;
    mi.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                     VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
    mi.pfnUserCallback = debug_cb;
    return mi;
}

}  // namespace

// ---- Loader -----------------------------------------------------------------------------------

void load_loader() {
    if (vk.gipa) return;
    void* lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!lib) throw std::runtime_error(std::string("cannot load libvulkan.so.1: ") + dlerror());
    vk.gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(lib, "vkGetInstanceProcAddr"));
    if (!vk.gipa) throw std::runtime_error("libvulkan.so.1 has no vkGetInstanceProcAddr");
    auto g = [&](const char* n) { return vk.gipa(nullptr, n); };
    vk.CreateInstance = reinterpret_cast<PFN_vkCreateInstance>(g("vkCreateInstance"));
    vk.EnumerateInstanceVersion = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(g("vkEnumerateInstanceVersion"));
    vk.EnumerateInstanceExtensionProperties =
        reinterpret_cast<PFN_vkEnumerateInstanceExtensionProperties>(g("vkEnumerateInstanceExtensionProperties"));
    vk.EnumerateInstanceLayerProperties =
        reinterpret_cast<PFN_vkEnumerateInstanceLayerProperties>(g("vkEnumerateInstanceLayerProperties"));
    if (!vk.CreateInstance || !vk.EnumerateInstanceExtensionProperties) throw std::runtime_error("loader lacks global entry points");
}

// ---- Ctx: instance, device --------------------------------------------------------------------

Ctx::~Ctx() { shutdown(); }

void Ctx::init(const Opts& o, bool want_window) {
    opt = o;
    op_timeout_ns = static_cast<uint64_t>(o.op_timeout_s * 1e9);
    set_stage("load loader");
    load_loader();
    set_stage("create instance");
    create_instance(want_window);
    set_stage("pick device");
    pick_device();
    set_stage("create device");
    create_device(want_window);
}

void Ctx::create_instance(bool want_window) {
    uint32_t n = 0;
    VKCHK(vk.EnumerateInstanceExtensionProperties(nullptr, &n, nullptr));
    inst_ext_props_.resize(n);
    VKCHK(vk.EnumerateInstanceExtensionProperties(nullptr, &n, inst_ext_props_.data()));
    inst_ext_props_.resize(n);
    std::set<std::string> avail;
    for (const auto& e : inst_ext_props_) avail.insert(e.extensionName);
    if (vk.EnumerateInstanceLayerProperties) {
        uint32_t nl = 0;
        vk.EnumerateInstanceLayerProperties(&nl, nullptr);
        std::vector<VkLayerProperties> lp(nl);
        if (nl) vk.EnumerateInstanceLayerProperties(&nl, lp.data());
        for (const auto& l : lp) inst_layers_.push_back(l.layerName);
    }

    uint32_t loader_api = VK_API_VERSION_1_0;
    if (vk.EnumerateInstanceVersion) vk.EnumerateInstanceVersion(&loader_api);
    caps.api = std::min<uint32_t>(loader_api, VK_API_VERSION_1_3);
    if (caps.api < VK_API_VERSION_1_2) throw Skip("Vulkan instance version < 1.2");

    std::vector<const char*> exts;
    auto want = [&](const char* e) {
        if (avail.count(e)) {
            exts.push_back(e);
            inst_exts.insert(e);
            return true;
        }
        return false;
    };
    const bool have_dbg = want("VK_EXT_debug_utils");
    if (want_window) {
        if (!want("VK_KHR_surface")) throw Skip("windowed: VK_KHR_surface not available");
        std::string werr;
        if (avail.count("VK_KHR_xcb_surface")) {
            window = new NativeWindow;
            if (window->open(opt.width, opt.height, &werr)) {
                want("VK_KHR_xcb_surface");
                surface_kind = "xcb";
            } else {
                delete window;
                window = nullptr;
            }
        } else {
            werr = "VK_KHR_xcb_surface not available";
        }
        if (surface_kind.empty()) {
            if (want("VK_EXT_headless_surface")) {
                surface_kind = "headless";
                Reporter::get().line("note: no window (%s); using VK_EXT_headless_surface", werr.c_str());
            } else {
                throw Skip("windowed: no window system (" + werr + ") and no VK_EXT_headless_surface");
            }
        }
    }

    auto app = sinit<VkApplicationInfo>(VK_STRUCTURE_TYPE_APPLICATION_INFO);
    app.pApplicationName = "wdb_smoke";
    app.applicationVersion = 1;
    app.pEngineName = "wdb_smoke_engine";
    app.engineVersion = 1;
    app.apiVersion = caps.api;
    auto mi = messenger_info();
    auto ici = sinit<VkInstanceCreateInfo>(VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO);
    if (have_dbg) ici.pNext = &mi;  // also covers vkCreateInstance / vkDestroyInstance themselves
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = static_cast<uint32_t>(exts.size());
    ici.ppEnabledExtensionNames = exts.data();
    VKCHK(vk.CreateInstance(&ici, nullptr, &inst));

#define X(n) vk.n = reinterpret_cast<PFN_vk##n>(vk.gipa(inst, "vk" #n));
    SMOKE_INSTANCE_FNS(X)
#undef X
    vk.GetPhysicalDeviceToolPropertiesEXT =
        reinterpret_cast<PFN_vkGetPhysicalDeviceToolPropertiesEXT>(vk.gipa(inst, "vkGetPhysicalDeviceToolPropertiesEXT"));
    vk.CreateXcbSurfaceKHR = vk.gipa(inst, "vkCreateXcbSurfaceKHR");
    instance_loaded_ = true;
    if (have_dbg && vk.CreateDebugUtilsMessengerEXT) {
        auto m2 = messenger_info();
        VKCHK(vk.CreateDebugUtilsMessengerEXT(inst, &m2, nullptr, &messenger_));
    }
}

void Ctx::pick_device() {
    uint32_t n = 0;
    VKCHK(vk.EnumeratePhysicalDevices(inst, &n, nullptr));
    std::vector<VkPhysicalDevice> pds(n);
    VKCHK(vk.EnumeratePhysicalDevices(inst, &n, pds.data()));
    pds.resize(n);
    if (pds.empty()) throw Skip("no Vulkan physical devices");
    int pick = -1;
    if (opt.device >= 0) {
        if (static_cast<size_t>(opt.device) >= pds.size()) throw Skip("--device index out of range (" + std::to_string(pds.size()) + " devices)");
        pick = opt.device;
    } else {
        int best_rank = -1;
        for (size_t i = 0; i < pds.size(); ++i) {
            VkPhysicalDeviceProperties2 p2 = sinit<VkPhysicalDeviceProperties2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2);
            vk.GetPhysicalDeviceProperties2(pds[i], &p2);
            const int rank = p2.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU     ? 3
                             : p2.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 2
                             : p2.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU            ? 1
                                                                                                  : 0;
            if (rank > best_rank) {
                best_rank = rank;
                pick = static_cast<int>(i);
            }
        }
    }
    pd = pds[static_cast<size_t>(pick)];

    uint32_t ne = 0;
    vk.EnumerateDeviceExtensionProperties(pd, nullptr, &ne, nullptr);
    std::vector<VkExtensionProperties> eps(ne);
    vk.EnumerateDeviceExtensionProperties(pd, nullptr, &ne, eps.data());
    eps.resize(ne);
    for (const auto& e : eps) dev_exts.insert(e.extensionName);

    p11 = sinit<VkPhysicalDeviceVulkan11Properties>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES);
    p12 = sinit<VkPhysicalDeviceVulkan12Properties>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES);
    auto pci_p = sinit<VkPhysicalDevicePCIBusInfoPropertiesEXT>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PCI_BUS_INFO_PROPERTIES_EXT);
    VkPhysicalDeviceProperties2 p2 = sinit<VkPhysicalDeviceProperties2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2);
    p2.pNext = &p11;
    p11.pNext = &p12;
    if (dev_exts.count("VK_EXT_pci_bus_info")) p12.pNext = &pci_p;
    vk.GetPhysicalDeviceProperties2(pd, &p2);
    props = p2.properties;
    if (dev_exts.count("VK_EXT_pci_bus_info")) {
        has_pci = true;
        pci[0] = pci_p.pciDomain;
        pci[1] = pci_p.pciBus;
        pci[2] = pci_p.pciDevice;
        pci[3] = pci_p.pciFunction;
    }
    p11.pNext = nullptr;
    p12.pNext = nullptr;
    VkPhysicalDeviceMemoryProperties2 m2 = sinit<VkPhysicalDeviceMemoryProperties2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2);
    vk.GetPhysicalDeviceMemoryProperties2(pd, &m2);
    mem = m2.memoryProperties;
    if (props.apiVersion < VK_API_VERSION_1_2) throw Skip("device apiVersion < 1.2");

    // Tools (VVL reports itself here).
    auto get_tools = vk.GetPhysicalDeviceToolProperties ? vk.GetPhysicalDeviceToolProperties : vk.GetPhysicalDeviceToolPropertiesEXT;
    if (get_tools) {
        uint32_t nt = 0;
        get_tools(pd, &nt, nullptr);
        std::vector<VkPhysicalDeviceToolProperties> tp(nt, sinit<VkPhysicalDeviceToolProperties>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TOOL_PROPERTIES));
        if (nt) get_tools(pd, &nt, tp.data());
        for (const auto& t : tp) {
            tools.push_back(t.name);
            if (std::string(t.name).find("Validation") != std::string::npos) vvl_loaded = true;
        }
    }
    // Fallback: the layer list requested through the environment.
    if (!vvl_loaded && tools.empty())
        for (const char* ev : {"VK_INSTANCE_LAYERS", "VK_LOADER_LAYERS_ENABLE"}) {
            const char* v = std::getenv(ev);
            if (v && std::strstr(v, "validation")) vvl_loaded = true;
        }
}

namespace {

void link(VkBaseOutStructure*** tail, void* s) {
    auto* b = static_cast<VkBaseOutStructure*>(s);
    **tail = b;
    *tail = &b->pNext;
}

}  // namespace

void Ctx::create_device(bool want_window) {
    // Features: query everything we care about, then enable exactly the supported subset.
    const bool api13 = props.apiVersion >= VK_API_VERSION_1_3;
    auto f12q = sinit<VkPhysicalDeviceVulkan12Features>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES);
    auto f13q = sinit<VkPhysicalDeviceVulkan13Features>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES);
    auto dynq = sinit<VkPhysicalDeviceDynamicRenderingFeatures>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES);
    auto syq = sinit<VkPhysicalDeviceSynchronization2Features>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES);
    auto mutq = sinit<VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MUTABLE_DESCRIPTOR_TYPE_FEATURES_EXT);
    auto asq = sinit<VkPhysicalDeviceAccelerationStructureFeaturesKHR>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR);
    auto rqq = sinit<VkPhysicalDeviceRayQueryFeaturesKHR>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR);
    auto rtq = sinit<VkPhysicalDeviceRayTracingPipelineFeaturesKHR>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR);
    // pair mode round 12 (afr_descbuf, WDB_SMOKE_DESCBUF=hv|dev): VK_EXT_descriptor_buffer with descriptorBuffer (and bufferDeviceAddress) when shown
    const bool want_db = [] {
        const char* v = std::getenv("WDB_SMOKE_DESCBUF");
        return v && *v && std::strcmp(v, "0") != 0;
    }();
    auto dbq = sinit<VkPhysicalDeviceDescriptorBufferFeaturesEXT>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_FEATURES_EXT);
    const bool want_accel = [] {
        const char* v = std::getenv("WDB_SMOKE_ACCEL");
        return v && *v == '1';
    }() && dev_exts.count("VK_KHR_acceleration_structure") && dev_exts.count("VK_KHR_deferred_host_operations");
    const bool has_dyn_ext = dev_exts.count("VK_KHR_dynamic_rendering") != 0;
    const bool has_sync2_ext = dev_exts.count("VK_KHR_synchronization2") != 0;
    const char* mutable_ext = dev_exts.count("VK_EXT_mutable_descriptor_type")     ? "VK_EXT_mutable_descriptor_type"
                              : dev_exts.count("VK_VALVE_mutable_descriptor_type") ? "VK_VALVE_mutable_descriptor_type"
                                                                                   : nullptr;
    auto f2q = sinit<VkPhysicalDeviceFeatures2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2);
    {
        VkBaseOutStructure** tail = reinterpret_cast<VkBaseOutStructure**>(&f2q.pNext);
        link(&tail, &f12q);
        if (api13) link(&tail, &f13q);
        else {
            if (has_dyn_ext) link(&tail, &dynq);
            if (has_sync2_ext) link(&tail, &syq);
        }
        if (mutable_ext) link(&tail, &mutq);
        if (want_accel) link(&tail, &asq);
        if (want_accel && dev_exts.count("VK_KHR_ray_query")) link(&tail, &rqq);              // pair mode stage 0 (afr_split)
        if (want_accel && dev_exts.count("VK_KHR_ray_tracing_pipeline")) link(&tail, &rtq);
        if (want_db && dev_exts.count("VK_EXT_descriptor_buffer")) link(&tail, &dbq);
    }
    vk.GetPhysicalDeviceFeatures2(pd, &f2q);

    auto f12 = sinit<VkPhysicalDeviceVulkan12Features>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES);
    auto f13 = sinit<VkPhysicalDeviceVulkan13Features>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES);
    auto dyn = sinit<VkPhysicalDeviceDynamicRenderingFeatures>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES);
    auto sy = sinit<VkPhysicalDeviceSynchronization2Features>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES);
    auto mut = sinit<VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MUTABLE_DESCRIPTOR_TYPE_FEATURES_EXT);
    auto asf = sinit<VkPhysicalDeviceAccelerationStructureFeaturesKHR>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR);
    auto rqf = sinit<VkPhysicalDeviceRayQueryFeaturesKHR>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR);
    auto rtf = sinit<VkPhysicalDeviceRayTracingPipelineFeaturesKHR>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR);
    auto f2 = sinit<VkPhysicalDeviceFeatures2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2);
    f2.features.pipelineStatisticsQuery = f2q.features.pipelineStatisticsQuery;
    f2.features.occlusionQueryPrecise = f2q.features.occlusionQueryPrecise;
    f2.features.shaderInt64 = f2q.features.shaderInt64;
    f2.features.drawIndirectFirstInstance = f2q.features.drawIndirectFirstInstance;  // afr_xqread
    caps.draw_indirect_first_instance = f2q.features.drawIndirectFirstInstance;
    // Ruling 61 (scenario sparse): the sparse features the scenario needs, when offered.
    if (f2q.features.sparseBinding && f2q.features.sparseResidencyImage2D) {
        f2.features.sparseBinding = VK_TRUE;
        f2.features.sparseResidencyImage2D = VK_TRUE;
        caps.sparse_image = true;
        if (f2q.features.sparseResidencyBuffer) {
            f2.features.sparseResidencyBuffer = VK_TRUE;
            caps.sparse_buffer = true;
        }
    }
    f12.timelineSemaphore = f12q.timelineSemaphore;
    f12.bufferDeviceAddress = f12q.bufferDeviceAddress && f2q.features.shaderInt64 && !opt.no_bda;
    // afr_dep_bindless (DECISIONS ruling 41): descriptor arrays the way vkd3d-proton binds them, and no buffer device addresses (so
    // that device B can execute on one card).
    if (const char* bl = std::getenv("WDB_SMOKE_BINDLESS"); bl && *bl == '1') {
        f12.bufferDeviceAddress = VK_FALSE;
        if (f12q.descriptorIndexing && f12q.descriptorBindingPartiallyBound && f12q.descriptorBindingSampledImageUpdateAfterBind &&
            f2q.features.shaderSampledImageArrayDynamicIndexing) {
            f12.descriptorIndexing = VK_TRUE;
            f12.descriptorBindingPartiallyBound = VK_TRUE;
            f12.descriptorBindingSampledImageUpdateAfterBind = VK_TRUE;
            f2.features.shaderSampledImageArrayDynamicIndexing = VK_TRUE;
            caps.bindless = true;
        }
    }
    f12.hostQueryReset = f12q.hostQueryReset;
    // bda_capture (ruling 32): the application enables capture/replay itself, as a capture/replay tool does.
    if (const char* cr = std::getenv("WDB_SMOKE_CAPTURE_REPLAY"); cr && *cr == '1')
        f12.bufferDeviceAddressCaptureReplay = f12.bufferDeviceAddress && f12q.bufferDeviceAddressCaptureReplay;
    caps.bda_replay = f12.bufferDeviceAddressCaptureReplay;
    std::vector<const char*> exts;
    auto add_ext = [&](const char* e) {
        exts.push_back(e);
        enabled.insert(e);
    };
    caps.timeline = f12.timelineSemaphore;
    caps.bda = f12.bufferDeviceAddress;
    caps.host_query_reset = f12.hostQueryReset;
    caps.pipe_stats = f2.features.pipelineStatisticsQuery;
    caps.occl_precise = f2.features.occlusionQueryPrecise;
    caps.int64 = f2.features.shaderInt64;
    {
        VkBaseOutStructure** tail = reinterpret_cast<VkBaseOutStructure**>(&f2.pNext);
        link(&tail, &f12);
        if (api13) {
            f13.dynamicRendering = f13q.dynamicRendering;
            f13.synchronization2 = f13q.synchronization2;
            caps.dynrender = f13.dynamicRendering;
            caps.sync2 = f13.synchronization2;
            link(&tail, &f13);
        } else {
            if (has_dyn_ext && dynq.dynamicRendering) {
                dyn.dynamicRendering = VK_TRUE;
                caps.dynrender = true;
                add_ext("VK_KHR_dynamic_rendering");
                link(&tail, &dyn);
            }
            if (has_sync2_ext && syq.synchronization2) {
                sy.synchronization2 = VK_TRUE;
                caps.sync2 = true;
                add_ext("VK_KHR_synchronization2");
                link(&tail, &sy);
            }
        }
        if (mutable_ext && mutq.mutableDescriptorType) {
            mut.mutableDescriptorType = VK_TRUE;
            caps.mutable_desc = true;
            add_ext(mutable_ext);
            link(&tail, &mut);
        }
        // afr_accel (pair mode round 5): acceleration structures need bufferDeviceAddress
        if (want_accel && asq.accelerationStructure && f12q.bufferDeviceAddress) {
            asf.accelerationStructure = VK_TRUE;
            f12.bufferDeviceAddress = VK_TRUE;
            caps.bda = true;
            caps.accel = true;
            add_ext("VK_KHR_acceleration_structure");
            add_ext("VK_KHR_deferred_host_operations");
            link(&tail, &asf);
            // pair mode stage 0 (afr_split): ray queries and ray-tracing pipelines when shown (the device is Vulkan 1.2 or later: SPIR-V 1.5)
            if (dev_exts.count("VK_KHR_ray_query") && rqq.rayQuery) {
                rqf.rayQuery = VK_TRUE;
                caps.ray_query = true;
                add_ext("VK_KHR_ray_query");
                link(&tail, &rqf);
            }
            if (dev_exts.count("VK_KHR_ray_tracing_pipeline") && rtq.rayTracingPipeline) {
                rtf.rayTracingPipeline = VK_TRUE;
                caps.rt_pipe = true;
                add_ext("VK_KHR_ray_tracing_pipeline");
                link(&tail, &rtf);
            }
        }
    }
    auto dbf = sinit<VkPhysicalDeviceDescriptorBufferFeaturesEXT>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_FEATURES_EXT);
    if (want_db && dev_exts.count("VK_EXT_descriptor_buffer") && dbq.descriptorBuffer && f12q.bufferDeviceAddress) {
        dbf.descriptorBuffer = VK_TRUE;
        f12.bufferDeviceAddress = VK_TRUE;
        caps.bda = true;
        caps.descbuf = true;
        add_ext("VK_EXT_descriptor_buffer");
        dbf.pNext = f2.pNext;  // at the head of the features chain
        f2.pNext = &dbf;
    }
    if (dev_exts.count("VK_KHR_push_descriptor")) {
        add_ext("VK_KHR_push_descriptor");
        caps.push_desc = true;
    }
    if (want_window && dev_exts.count("VK_KHR_swapchain")) {
        add_ext("VK_KHR_swapchain");
        caps.swapchain = true;
    }
    if (!caps.timeline) throw Skip("timelineSemaphore not supported");

    // Queues: [0] graphics+compute (+ a 2nd queue of it), plus a queue of another compute-capable family.
    uint32_t nq = 0;
    vk.GetPhysicalDeviceQueueFamilyProperties(pd, &nq, nullptr);
    std::vector<VkQueueFamilyProperties> qf(nq);
    vk.GetPhysicalDeviceQueueFamilyProperties(pd, &nq, qf.data());
    int uni = -1, other = -1;
    for (uint32_t i = 0; i < nq; ++i) {
        const VkQueueFlags f = qf[i].queueFlags;
        if (uni < 0 && (f & VK_QUEUE_GRAPHICS_BIT) && (f & VK_QUEUE_COMPUTE_BIT) && qf[i].timestampValidBits) uni = static_cast<int>(i);
    }
    if (uni < 0) throw Skip("no graphics+compute queue family with timestamps");
    for (uint32_t i = 0; i < nq; ++i)
        if (static_cast<int>(i) != uni && (qf[i].queueFlags & VK_QUEUE_COMPUTE_BIT) && qf[i].timestampValidBits) {
            other = static_cast<int>(i);
            break;
        }
    const float prio[2] = {1.0f, 1.0f};
    std::vector<VkDeviceQueueCreateInfo> qis;
    auto qi = sinit<VkDeviceQueueCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO);
    qi.queueFamilyIndex = static_cast<uint32_t>(uni);
    qi.queueCount = std::min<uint32_t>(2, qf[static_cast<size_t>(uni)].queueCount);
    qi.pQueuePriorities = prio;
    qis.push_back(qi);
    if (other >= 0) {
        qi.queueFamilyIndex = static_cast<uint32_t>(other);
        qi.queueCount = 1;
        qis.push_back(qi);
    }
    auto di = sinit<VkDeviceCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO);
    di.pNext = &f2;
    di.queueCreateInfoCount = static_cast<uint32_t>(qis.size());
    di.pQueueCreateInfos = qis.data();
    di.enabledExtensionCount = static_cast<uint32_t>(exts.size());
    di.ppEnabledExtensionNames = exts.data();
    VKCHK(vk.CreateDevice(pd, &di, nullptr, &dev));

#define X(n) vk.n = reinterpret_cast<PFN_vk##n>(vk.GetDeviceProcAddr(dev, "vk" #n));
    SMOKE_DEVICE_FNS(X)
#undef X
#define X(n, alias) \
    vk.n = reinterpret_cast<PFN_vk##n>(vk.GetDeviceProcAddr(dev, "vk" #n)); \
    if (!vk.n) vk.n = reinterpret_cast<PFN_vk##n>(vk.GetDeviceProcAddr(dev, "vk" #alias));
    SMOKE_DEVICE_ALIAS_FNS(X)
#undef X
    if (!vk.QueueSubmit2) vk.QueueSubmit2 = reinterpret_cast<PFN_vkQueueSubmit2>(vk.GetDeviceProcAddr(dev, "vkQueueSubmit2KHR"));
    if (!vk.CmdBeginRendering) caps.dynrender = false;
    if (!vk.QueueSubmit2) caps.sync2 = false;
    // Pipeline cache: nothing to resolve; layout for host-reset aliases:
    if (!vk.ResetQueryPool) vk.ResetQueryPool = reinterpret_cast<PFN_vkResetQueryPool>(vk.GetDeviceProcAddr(dev, "vkResetQueryPoolEXT"));
    if (!vk.ResetQueryPool) caps.host_query_reset = false;

    auto add_queue = [&](uint32_t fam, uint32_t idx) {
        QueueRef q;
        q.family = fam;
        q.index = idx;
        q.flags = qf[fam].queueFlags;
        q.ts_bits = qf[fam].timestampValidBits;
        vk.GetDeviceQueue(dev, fam, idx, &q.q);
        auto pi = sinit<VkCommandPoolCreateInfo>(VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO);
        pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        pi.queueFamilyIndex = fam;
        VKCHK(vk.CreateCommandPool(dev, &pi, nullptr, &q.pool));
        queues.push_back(q);
    };
    add_queue(static_cast<uint32_t>(uni), 0);
    if (qis[0].queueCount > 1) {
        add_queue(static_cast<uint32_t>(uni), 1);
        second_queue_same_family = true;
    }
    if (other >= 0) add_queue(static_cast<uint32_t>(other), 0);
}

void Ctx::report_extent(const char* scenario, VkExtent2D e) {
    const uint32_t rw = opt.width, rh = opt.height;
    uint32_t ww = 0, wh = 0;
    if (window) {
        ww = window->width;
        wh = window->height;
    }
    // A mismatch with the request is flagged: the first real run got 2560x2 swapchains and nobody noticed (handover timings of a
    // two-pixel-high frame mean nothing).
    const bool match = e.width == rw && e.height == rh;
    Reporter::get().line("SMOKE_EXTENT scenario=%s surface_kind=%s requested=%ux%u window=%ux%u surface=%ux%u match=%d%s", scenario,
                         surface_kind.empty() ? "none" : surface_kind.c_str(), rw, rh, ww, wh, e.width, e.height, match ? 1 : 0,
                         match ? "" : " MISMATCH (the swapchain is not the size that was asked for)");
}

VkSurfaceKHR Ctx::make_surface() {
    if (surface) return surface;
    if (surface_kind == "xcb") {
        if (!vk.CreateXcbSurfaceKHR) throw Skip("vkCreateXcbSurfaceKHR not exported");
        XcbSurfaceCreateInfo ci{static_cast<VkStructureType>(1000005000), nullptr, 0, window->connection(), window->window()};
        auto fn = reinterpret_cast<VkResult (*)(VkInstance, const XcbSurfaceCreateInfo*, const VkAllocationCallbacks*, VkSurfaceKHR*)>(vk.CreateXcbSurfaceKHR);
        VKCHK(fn(inst, &ci, nullptr, &surface));
    } else if (surface_kind == "headless") {
        if (!vk.CreateHeadlessSurfaceEXT) throw Skip("vkCreateHeadlessSurfaceEXT not exported");
        auto ci = sinit<VkHeadlessSurfaceCreateInfoEXT>(VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT);
        VKCHK(vk.CreateHeadlessSurfaceEXT(inst, &ci, nullptr, &surface));
    } else {
        throw Skip("no surface platform (run with --windowed)");
    }
    VkBool32 sup = VK_FALSE;
    VKCHK(vk.GetPhysicalDeviceSurfaceSupportKHR(pd, Q().family, surface, &sup));
    if (!sup) throw Skip("graphics queue family cannot present to this surface");
    return surface;
}

VkSurfaceKHR Ctx::make_extra_surface(int16_t x, int16_t y, uint32_t w, uint32_t h) {
    VkSurfaceKHR s = VK_NULL_HANDLE;
    if (surface_kind == "xcb") {
        if (!vk.CreateXcbSurfaceKHR) throw Skip("vkCreateXcbSurfaceKHR not exported");
        auto* win = new NativeWindow;
        std::string err;
        if (!win->open(w, h, &err, x, y)) {
            delete win;
            throw Skip("second window: " + err);
        }
        extra_windows.push_back(win);
        XcbSurfaceCreateInfo ci{static_cast<VkStructureType>(1000005000), nullptr, 0, win->connection(), win->window()};
        auto fn = reinterpret_cast<VkResult (*)(VkInstance, const XcbSurfaceCreateInfo*, const VkAllocationCallbacks*, VkSurfaceKHR*)>(vk.CreateXcbSurfaceKHR);
        VKCHK(fn(inst, &ci, nullptr, &s));
    } else if (surface_kind == "headless") {
        if (!vk.CreateHeadlessSurfaceEXT) throw Skip("vkCreateHeadlessSurfaceEXT not exported");
        auto ci = sinit<VkHeadlessSurfaceCreateInfoEXT>(VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT);
        VKCHK(vk.CreateHeadlessSurfaceEXT(inst, &ci, nullptr, &s));
    } else {
        throw Skip("no surface platform (run with --windowed)");
    }
    extra_surfaces.push_back(s);
    VkBool32 sup = VK_FALSE;
    VKCHK(vk.GetPhysicalDeviceSurfaceSupportKHR(pd, Q().family, s, &sup));
    if (!sup) throw Skip("graphics queue family cannot present to the second surface");
    return s;
}

void Ctx::idle_for_unwind() {
    if (dev && !poisoned && vk.DeviceWaitIdle) vk.DeviceWaitIdle(dev);
}

void Ctx::shutdown() {
    if (poisoned) {
        // A wait timed out: the driver may never return from teardown calls. Leave everything to process exit.
        queues.clear();
        dev = VK_NULL_HANDLE;
        inst = VK_NULL_HANDLE;
        return;
    }
    if (dev && exit_no_idle) {  // no idle, no pool or object destroyed: the device goes with whatever is still in flight
        const auto t0 = std::chrono::steady_clock::now();
        vk.DestroyDevice(dev, nullptr);
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        std::printf("SMOKE_EXIT_NO_IDLE destroy_device_ms=%lld\n", static_cast<long long>(ms));
        std::fflush(stdout);
        queues.clear();
        dev = VK_NULL_HANDLE;
    }
    if (dev) {
        if (vk.DeviceWaitIdle) vk.DeviceWaitIdle(dev);
        for (auto& q : queues)
            if (q.pool) vk.DestroyCommandPool(dev, q.pool, nullptr);
        queues.clear();
    }
    if (surface && inst) vk.DestroySurfaceKHR(inst, surface, nullptr);
    surface = VK_NULL_HANDLE;
    for (VkSurfaceKHR s : extra_surfaces)
        if (inst) vk.DestroySurfaceKHR(inst, s, nullptr);
    extra_surfaces.clear();
    if (dev) vk.DestroyDevice(dev, nullptr);
    dev = VK_NULL_HANDLE;
    if (messenger_ && inst) vk.DestroyDebugUtilsMessengerEXT(inst, messenger_, nullptr);
    messenger_ = VK_NULL_HANDLE;
    if (inst && instance_loaded_) vk.DestroyInstance(inst, nullptr);
    inst = VK_NULL_HANDLE;
    delete window;
    window = nullptr;
    for (NativeWindow* w : extra_windows) delete w;
    extra_windows.clear();
}

// ---- Diagnostics ------------------------------------------------------------------------------

std::string Ctx::device_line() const {
    char b[1024];
    std::snprintf(b, sizeof b, "device: \"%s\" vendor=0x%04x id=0x%04x api=%u.%u.%u driver=\"%s\" info=\"%s\"", props.deviceName,
                  props.vendorID, props.deviceID, VK_API_VERSION_MAJOR(props.apiVersion), VK_API_VERSION_MINOR(props.apiVersion),
                  VK_API_VERSION_PATCH(props.apiVersion), p12.driverName, p12.driverInfo);
    return b;
}

static std::string mem_flags(VkMemoryPropertyFlags f) {
    std::string s;
    auto add = [&](VkMemoryPropertyFlags bit, const char* n) {
        if (f & bit) s += (s.empty() ? "" : "|") + std::string(n);
    };
    add(VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, "DEVICE_LOCAL");
    add(VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, "HOST_VISIBLE");
    add(VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, "HOST_COHERENT");
    add(VK_MEMORY_PROPERTY_HOST_CACHED_BIT, "HOST_CACHED");
    add(VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT, "LAZY");
    add(VK_MEMORY_PROPERTY_PROTECTED_BIT, "PROTECTED");
    return s.empty() ? "-" : s;
}

std::string Ctx::describe_type(uint32_t i) const {
    if (i >= mem.memoryTypeCount) return "type ?";
    return "type " + std::to_string(i) + " [" + mem_flags(mem.memoryTypes[i].propertyFlags) + "] heap " +
           std::to_string(mem.memoryTypes[i].heapIndex);
}

void Ctx::print_diag(const char* prefix) {
    Reporter& r = Reporter::get();
    auto ver = [](uint32_t v) {
        return std::to_string(VK_API_VERSION_MAJOR(v)) + "." + std::to_string(VK_API_VERSION_MINOR(v)) + "." + std::to_string(VK_API_VERSION_PATCH(v));
    };
    r.line("%s device name=\"%s\" type=%d vendor=0x%04x device_id=0x%04x", prefix, props.deviceName, static_cast<int>(props.deviceType),
           props.vendorID, props.deviceID);
    r.line("%s driver name=\"%s\" info=\"%s\" id=%d conformance=%u.%u.%u.%u", prefix, p12.driverName, p12.driverInfo,
           static_cast<int>(p12.driverID), p12.conformanceVersion.major, p12.conformanceVersion.minor, p12.conformanceVersion.subminor,
           p12.conformanceVersion.patch);
    const std::string mesa = mesa_version(p12.driverName, p12.driverInfo);
    r.line("%s mesa=%s", prefix, mesa.empty() ? "n/a" : mesa.c_str());
    r.line("%s api instance=%s device=%s driver_version=0x%x", prefix, ver(caps.api).c_str(), ver(props.apiVersion).c_str(), props.driverVersion);
    char uuid[64];
    uuid[0] = 0;
    for (uint32_t i = 0; i < VK_UUID_SIZE; ++i) std::snprintf(uuid + std::strlen(uuid), sizeof uuid - std::strlen(uuid), "%02x", p11.deviceUUID[i]);
    r.line("%s device_uuid=%s", prefix, uuid);
    if (has_pci)
        r.line("%s pci=%04x:%02x:%02x.%x", prefix, pci[0], pci[1], pci[2], pci[3]);
    else
        r.line("%s pci=unavailable (no VK_EXT_pci_bus_info)", prefix);
    for (uint32_t i = 0; i < mem.memoryHeapCount; ++i)
        r.line("%s heap %u size_mib=%llu flags=%s", prefix, i, static_cast<unsigned long long>(mem.memoryHeaps[i].size >> 20),
               (mem.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) ? "DEVICE_LOCAL" : "-");
    for (uint32_t i = 0; i < mem.memoryTypeCount; ++i) r.line("%s memtype %s", prefix, describe_type(i).c_str());
    for (size_t i = 0; i < queues.size(); ++i)
        r.line("%s queue %zu family=%u index=%u flags=0x%x ts_bits=%u", prefix, i, queues[i].family, queues[i].index, queues[i].flags,
               queues[i].ts_bits);
    std::string e;
    for (const auto& x : enabled) e += (e.empty() ? "" : ",") + x;
    r.line("%s device_extensions_enabled=%s", prefix, e.empty() ? "-" : e.c_str());
    e.clear();
    for (const auto& x : inst_exts) e += (e.empty() ? "" : ",") + x;
    r.line("%s instance_extensions_enabled=%s", prefix, e.empty() ? "-" : e.c_str());
    e.clear();
    for (const auto& x : inst_layers_) e += (e.empty() ? "" : ",") + x;
    r.line("%s instance_layers_visible=%s", prefix, e.empty() ? "-" : e.c_str());
    e.clear();
    for (const auto& x : tools) e += (e.empty() ? "" : ",") + x;
    r.line("%s tools=\"%s\"", prefix, e.c_str());
    r.line("%s vvl_loaded=%d", prefix, vvl_loaded ? 1 : 0);
    r.line("%s caps timeline=%d bda=%d dynamic_rendering=%d sync2=%d host_query_reset=%d push_descriptor=%d mutable_descriptor=%d "
           "pipeline_stats=%d occlusion_precise=%d swapchain=%d surface=%s",
           prefix, caps.timeline, caps.bda, caps.dynrender, caps.sync2, caps.host_query_reset, caps.push_desc, caps.mutable_desc,
           caps.pipe_stats, caps.occl_precise, caps.swapchain, surface_kind.empty() ? "-" : surface_kind.c_str());
    for (char** ep = environ; ep && *ep; ++ep)
        if (!std::strncmp(*ep, "WDB_", 4) || !std::strncmp(*ep, "VK_", 3)) r.line("%s env %s", prefix, *ep);
}

// ---- Memory types, buffers, images ------------------------------------------------------------

int Ctx::find_type(uint32_t bits, VkMemoryPropertyFlags req, VkMemoryPropertyFlags forbid, VkMemoryPropertyFlags prefer) const {
    int best = -1, best_score = -1;
    for (uint32_t i = 0; i < mem.memoryTypeCount; ++i) {
        if (!(bits & (1u << i))) continue;
        const VkMemoryPropertyFlags f = mem.memoryTypes[i].propertyFlags;
        if ((f & req) != req || (f & forbid)) continue;
        const int score = __builtin_popcount(f & prefer);
        if (score > best_score) {
            best = static_cast<int>(i);
            best_score = score;
        }
    }
    return best;
}

Buf& Buf::operator=(Buf&& o) noexcept {
    if (this != &o) {
        release();
        c = o.c; b = o.b; m = o.m; size = o.size; alloc = o.alloc; type = o.type; flags = o.flags; p = o.p; addr = o.addr;
        o.b = VK_NULL_HANDLE; o.m = VK_NULL_HANDLE; o.p = nullptr;
    }
    return *this;
}

void Buf::release() {
    if (c && (b || m) && std::uncaught_exceptions() > 0) c->idle_for_unwind();
    if (c && !c->poisoned && !c->exit_no_idle) {
        if (b) vk.DestroyBuffer(c->dev, b, nullptr);
        if (m) vk.FreeMemory(c->dev, m, nullptr);  // freeing implicitly unmaps
    }
    b = VK_NULL_HANDLE;
    m = VK_NULL_HANDLE;
    p = nullptr;
}

static void sync_range(const Buf& b, VkDeviceSize off, VkDeviceSize len, bool flush) {
    if (b.coherent() || !b.p) return;
    auto r = sinit<VkMappedMemoryRange>(VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE);
    r.memory = b.m;
    if (len == VK_WHOLE_SIZE && off == 0) {
        r.offset = 0;
        r.size = VK_WHOLE_SIZE;
    } else {
        const VkDeviceSize atom = b.c->props.limits.nonCoherentAtomSize;
        if (len == VK_WHOLE_SIZE) len = b.size - off;
        r.offset = off / atom * atom;
        const VkDeviceSize end = std::min<VkDeviceSize>(align_up(off + len, atom), b.alloc);
        r.size = end - r.offset;
    }
    if (flush) VKCHK(vk.FlushMappedMemoryRanges(b.c->dev, 1, &r));
    else VKCHK(vk.InvalidateMappedMemoryRanges(b.c->dev, 1, &r));
}

void Buf::flush(VkDeviceSize off, VkDeviceSize len) const { sync_range(*this, off, len, true); }
void Buf::invalidate(VkDeviceSize off, VkDeviceSize len) const { sync_range(*this, off, len, false); }

Buf Ctx::buffer(VkDeviceSize size, VkBufferUsageFlags usage, Mem kind, bool bda) {
    Buf b;
    b.c = this;
    b.size = size;
    if (bda) usage |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    auto bi = sinit<VkBufferCreateInfo>(VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO);
    bi.size = size;
    bi.usage = usage;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (concurrent_families.size() > 1) {
        bi.sharingMode = VK_SHARING_MODE_CONCURRENT;
        bi.queueFamilyIndexCount = static_cast<uint32_t>(concurrent_families.size());
        bi.pQueueFamilyIndices = concurrent_families.data();
    }
    VKCHK(vk.CreateBuffer(dev, &bi, nullptr, &b.b));
    VkMemoryRequirements req{};
    vk.GetBufferMemoryRequirements(dev, b.b, &req);
    constexpr VkMemoryPropertyFlags HV = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, HC = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                    HCA = VK_MEMORY_PROPERTY_HOST_CACHED_BIT, DL = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    int t = -1;
    switch (kind) {
        case Mem::Device:
            if ((t = find_type(req.memoryTypeBits, DL, HV)) < 0) t = find_type(req.memoryTypeBits, DL, 0);
            if (t < 0) t = find_type(req.memoryTypeBits, 0, 0);
            break;
        case Mem::Upload:
            if ((t = find_type(req.memoryTypeBits, HV | HC, HCA)) < 0) t = find_type(req.memoryTypeBits, HV | HC, 0);
            if (t < 0) t = find_type(req.memoryTypeBits, HV, 0);
            break;
        case Mem::Readback:
            if ((t = find_type(req.memoryTypeBits, HV | HCA, 0, HC)) < 0) t = find_type(req.memoryTypeBits, HV, 0);
            break;
        case Mem::HostCoherent:
            t = find_type(req.memoryTypeBits, HV | HC, 0);
            if (t < 0) throw Skip("no host-visible coherent memory type");
            break;
        case Mem::HostNonCoh:
            t = find_type(req.memoryTypeBits, HV, HC);
            if (t < 0) throw Skip("no host-visible non-coherent memory type");
            break;
    }
    if (t < 0) throw Fail("no suitable memory type for buffer usage flags " + std::to_string(usage));
    b.type = static_cast<uint32_t>(t);
    b.flags = mem.memoryTypes[t].propertyFlags;
    b.alloc = req.size;
    auto fi = sinit<VkMemoryAllocateFlagsInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO);
    fi.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
    auto ai = sinit<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = b.type;
    if (bda) ai.pNext = &fi;
    VKCHK(vk.AllocateMemory(dev, &ai, nullptr, &b.m));
    VKCHK(vk.BindBufferMemory(dev, b.b, b.m, 0));
    if (b.flags & HV) VKCHK(vk.MapMemory(dev, b.m, 0, VK_WHOLE_SIZE, 0, &b.p));
    if (bda) {
        auto di = sinit<VkBufferDeviceAddressInfo>(VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO);
        di.buffer = b.b;
        b.addr = vk.GetBufferDeviceAddress(dev, &di);
        if (!b.addr) throw Fail("vkGetBufferDeviceAddress returned 0");
    }
    return b;
}

Img& Img::operator=(Img&& o) noexcept {
    if (this != &o) {
        release();
        c = o.c; i = o.i; m = o.m; v = o.v; fmt = o.fmt; w = o.w; h = o.h;
        o.i = VK_NULL_HANDLE; o.m = VK_NULL_HANDLE; o.v = VK_NULL_HANDLE;
    }
    return *this;
}

void Img::release() {
    if (c && (i || m || v) && std::uncaught_exceptions() > 0) c->idle_for_unwind();
    if (c && !c->poisoned && !c->exit_no_idle) {
        if (v) vk.DestroyImageView(c->dev, v, nullptr);
        if (i) vk.DestroyImage(c->dev, i, nullptr);
        if (m) vk.FreeMemory(c->dev, m, nullptr);
    }
    i = VK_NULL_HANDLE;
    m = VK_NULL_HANDLE;
    v = VK_NULL_HANDLE;
}

Img Ctx::image2d(uint32_t w, uint32_t h, VkFormat fmt, VkImageUsageFlags usage, Mem kind) {
    Img im;
    im.c = this;
    im.fmt = fmt;
    im.w = w;
    im.h = h;
    auto ii = sinit<VkImageCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO);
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
    VKCHK(vk.CreateImage(dev, &ii, nullptr, &im.i));
    VkMemoryRequirements req{};
    vk.GetImageMemoryRequirements(dev, im.i, &req);
    int t = -1;
    if (kind != Mem::Device) {  // round 12b: a host-visible image (Skip when no memory type allows it)
        t = find_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, 0);
        if (t < 0) throw Skip("no host-visible memory type for an image");
    }
    if (t < 0) t = find_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    if (t < 0) t = find_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
    if (t < 0) t = find_type(req.memoryTypeBits, 0, 0);
    if (t < 0) throw Fail("no memory type for image");
    auto ai = sinit<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = static_cast<uint32_t>(t);
    VKCHK(vk.AllocateMemory(dev, &ai, nullptr, &im.m));
    VKCHK(vk.BindImageMemory(dev, im.i, im.m, 0));
    // A view only for a usage that allows one (VUID-VkImageViewCreateInfo-image-04441): a transfer-only image (after_degrade's)
    // has none (sanitizer-findings.md item 2).
    const VkImageUsageFlags view_usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                         VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT |
                                         VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT;
    if (!(usage & view_usage)) return im;
    auto vi = sinit<VkImageViewCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO);
    vi.image = im.i;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = fmt;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VKCHK(vk.CreateImageView(dev, &vi, nullptr, &im.v));
    return im;
}

// ---- Small object factories -------------------------------------------------------------------

Res<VkShaderModule> Ctx::shader(const uint32_t* spv, size_t bytes) {
    auto ci = sinit<VkShaderModuleCreateInfo>(VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
    ci.codeSize = bytes;
    ci.pCode = spv;
    VkShaderModule m = VK_NULL_HANDLE;
    VKCHK(vk.CreateShaderModule(dev, &ci, nullptr, &m));
    return own(m, [this](VkShaderModule h) { vk.DestroyShaderModule(dev, h, nullptr); });
}

Res<VkDescriptorSetLayout> Ctx::set_layout(const std::vector<VkDescriptorSetLayoutBinding>& b, VkDescriptorSetLayoutCreateFlags f,
                                           const void* pnext) {
    auto ci = sinit<VkDescriptorSetLayoutCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO);
    ci.pNext = pnext;
    ci.flags = f;
    ci.bindingCount = static_cast<uint32_t>(b.size());
    ci.pBindings = b.data();
    VkDescriptorSetLayout l = VK_NULL_HANDLE;
    VKCHK(vk.CreateDescriptorSetLayout(dev, &ci, nullptr, &l));
    return own(l, [this](VkDescriptorSetLayout h) { vk.DestroyDescriptorSetLayout(dev, h, nullptr); });
}

Res<VkPipelineLayout> Ctx::pipe_layout(const std::vector<VkDescriptorSetLayout>& sets, const std::vector<VkPushConstantRange>& pc) {
    auto ci = sinit<VkPipelineLayoutCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
    ci.setLayoutCount = static_cast<uint32_t>(sets.size());
    ci.pSetLayouts = sets.data();
    ci.pushConstantRangeCount = static_cast<uint32_t>(pc.size());
    ci.pPushConstantRanges = pc.data();
    VkPipelineLayout l = VK_NULL_HANDLE;
    VKCHK(vk.CreatePipelineLayout(dev, &ci, nullptr, &l));
    return own(l, [this](VkPipelineLayout h) { vk.DestroyPipelineLayout(dev, h, nullptr); });
}

Res<VkPipeline> Ctx::compute_pipe(VkShaderModule sm, VkPipelineLayout layout, const VkSpecializationInfo* spec, VkPipelineCache cache) {
    auto ci = sinit<VkComputePipelineCreateInfo>(VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO);
    ci.stage = sinit<VkPipelineShaderStageCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO);
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.module = sm;
    ci.stage.pName = "main";
    ci.stage.pSpecializationInfo = spec;
    ci.layout = layout;
    VkPipeline p = VK_NULL_HANDLE;
    VKCHK(vk.CreateComputePipelines(dev, cache, 1, &ci, nullptr, &p));
    return own(p, [this](VkPipeline h) { vk.DestroyPipeline(dev, h, nullptr); });
}

Res<VkDescriptorPool> Ctx::desc_pool(uint32_t max_sets, const std::vector<VkDescriptorPoolSize>& sizes, VkDescriptorPoolCreateFlags f,
                                     const void* pnext) {
    auto ci = sinit<VkDescriptorPoolCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO);
    ci.pNext = pnext;
    ci.flags = f;
    ci.maxSets = max_sets;
    ci.poolSizeCount = static_cast<uint32_t>(sizes.size());
    ci.pPoolSizes = sizes.data();
    VkDescriptorPool p = VK_NULL_HANDLE;
    VKCHK(vk.CreateDescriptorPool(dev, &ci, nullptr, &p));
    return own(p, [this](VkDescriptorPool h) { vk.DestroyDescriptorPool(dev, h, nullptr); });
}

VkDescriptorSet Ctx::alloc_set(VkDescriptorPool p, VkDescriptorSetLayout l) {
    auto ai = sinit<VkDescriptorSetAllocateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO);
    ai.descriptorPool = p;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &l;
    VkDescriptorSet s = VK_NULL_HANDLE;
    VKCHK(vk.AllocateDescriptorSets(dev, &ai, &s));
    return s;
}

Res<VkFence> Ctx::fence(bool signalled) {
    auto fi = sinit<VkFenceCreateInfo>(VK_STRUCTURE_TYPE_FENCE_CREATE_INFO);
    if (signalled) fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    VkFence f = VK_NULL_HANDLE;
    VKCHK(vk.CreateFence(dev, &fi, nullptr, &f));
    return own(f, [this](VkFence h) { vk.DestroyFence(dev, h, nullptr); });
}

Res<VkSemaphore> Ctx::semaphore(bool timeline, uint64_t initial) {
    auto ti = sinit<VkSemaphoreTypeCreateInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO);
    ti.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    ti.initialValue = initial;
    auto si = sinit<VkSemaphoreCreateInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO);
    if (timeline) si.pNext = &ti;
    VkSemaphore s = VK_NULL_HANDLE;
    VKCHK(vk.CreateSemaphore(dev, &si, nullptr, &s));
    return own(s, [this](VkSemaphore h) { vk.DestroySemaphore(dev, h, nullptr); });
}

Res<VkSampler> Ctx::sampler(VkFilter f) {
    auto si = sinit<VkSamplerCreateInfo>(VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO);
    si.magFilter = f;
    si.minFilter = f;
    si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.maxLod = 0.0f;
    VkSampler s = VK_NULL_HANDLE;
    VKCHK(vk.CreateSampler(dev, &si, nullptr, &s));
    return own(s, [this](VkSampler h) { vk.DestroySampler(dev, h, nullptr); });
}

Res<VkQueryPool> Ctx::query_pool(VkQueryType t, uint32_t count, VkQueryPipelineStatisticFlags stats) {
    auto qi = sinit<VkQueryPoolCreateInfo>(VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO);
    qi.queryType = t;
    qi.queryCount = count;
    qi.pipelineStatistics = stats;
    VkQueryPool q = VK_NULL_HANDLE;
    VKCHK(vk.CreateQueryPool(dev, &qi, nullptr, &q));
    return own(q, [this](VkQueryPool h) { vk.DestroyQueryPool(dev, h, nullptr); });
}

Res<VkCommandPool> Ctx::cmd_pool(uint32_t family, VkCommandPoolCreateFlags f) {
    auto pi = sinit<VkCommandPoolCreateInfo>(VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO);
    pi.flags = f;
    pi.queueFamilyIndex = family;
    VkCommandPool p = VK_NULL_HANDLE;
    VKCHK(vk.CreateCommandPool(dev, &pi, nullptr, &p));
    return own(p, [this](VkCommandPool h) { vk.DestroyCommandPool(dev, h, nullptr); });
}

void Ctx::name(VkObjectType t, uint64_t h, const char* n) {
    if (!vk.SetDebugUtilsObjectNameEXT || !inst_exts.count("VK_EXT_debug_utils")) return;
    auto ni = sinit<VkDebugUtilsObjectNameInfoEXT>(VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT);
    ni.objectType = t;
    ni.objectHandle = h;
    ni.pObjectName = n;
    vk.SetDebugUtilsObjectNameEXT(dev, &ni);
}

// ---- Commands and waits -----------------------------------------------------------------------

VkCommandBuffer Ctx::alloc_cb(VkCommandPool pool, VkCommandBufferLevel lvl) {
    auto ai = sinit<VkCommandBufferAllocateInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO);
    ai.commandPool = pool;
    ai.level = lvl;
    ai.commandBufferCount = 1;
    VkCommandBuffer cb = nullptr;
    VKCHK(vk.AllocateCommandBuffers(dev, &ai, &cb));
    return cb;
}

void Ctx::begin(VkCommandBuffer cb, VkCommandBufferUsageFlags f, const VkCommandBufferInheritanceInfo* inh) {
    auto bi = sinit<VkCommandBufferBeginInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO);
    bi.flags = f;
    bi.pInheritanceInfo = inh;
    VKCHK(vk.BeginCommandBuffer(cb, &bi));
}

void Ctx::end(VkCommandBuffer cb) { VKCHK(vk.EndCommandBuffer(cb)); }

void Ctx::mem_barrier(VkCommandBuffer cb) {
    auto mb = sinit<VkMemoryBarrier>(VK_STRUCTURE_TYPE_MEMORY_BARRIER);
    mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    vk.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
}

void Ctx::transition(VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to) {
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

bool Ctx::pair_frames_on() const {
    static const bool on = [] {
        const char* e = std::getenv("WDB_SMOKE_PAIR_FRAMES");
        return e && std::strcmp(e, "1") == 0;
    }();
    return on;
}

const void* Ctx::pair_chain(const void* next, VkPairTestFrameWDB* slot) const {
    if (!pair_frames_on() || !pair_frames) return next;
    *slot = VkPairTestFrameWDB{};
    slot->sType = VK_STRUCTURE_TYPE_PAIR_TEST_FRAME_WDB;
    slot->pNext = next;
    slot->frame = pair_frame;
    return slot;
}

namespace {
std::atomic<uint64_t> g_pair_batches{0};
}

const void* Ctx::pair_chain_batch(const VkSubmitInfo& si, VkPairTestFrameWDB* slot) const {
    const void* r = pair_chain(si.pNext, slot);
    if (r != slot) return r;
    const VkTimelineSemaphoreSubmitInfo* tl = nullptr;
    for (auto* p = static_cast<const VkBaseInStructure*>(si.pNext); p; p = p->pNext)
        if (p->sType == VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO) tl = reinterpret_cast<const VkTimelineSemaphoreSubmitInfo*>(p);
    slot->batch = ++g_pair_batches;
    slot->waitCount = si.waitSemaphoreCount;
    slot->pWaits = si.pWaitSemaphores;
    slot->pWaitValues = tl && tl->waitSemaphoreValueCount == si.waitSemaphoreCount ? tl->pWaitSemaphoreValues : nullptr;
    slot->signalCount = si.signalSemaphoreCount;
    slot->pSignals = si.pSignalSemaphores;
    slot->pSignalValues = tl && tl->signalSemaphoreValueCount == si.signalSemaphoreCount ? tl->pSignalSemaphoreValues : nullptr;
    return slot;
}

const void* Ctx::pair_chain_batch2(const VkSubmitInfo2& si, VkPairTestFrameWDB* slot, uint64_t frame, std::vector<VkSemaphore>& sems,
                                   std::vector<uint64_t>& vals) const {
    if (!pair_frames_on()) return si.pNext;
    *slot = VkPairTestFrameWDB{};
    slot->sType = VK_STRUCTURE_TYPE_PAIR_TEST_FRAME_WDB;
    slot->pNext = si.pNext;
    slot->frame = frame;
    slot->batch = ++g_pair_batches;
    sems.clear();
    vals.clear();
    for (uint32_t i = 0; i < si.waitSemaphoreInfoCount; ++i) {
        sems.push_back(si.pWaitSemaphoreInfos[i].semaphore);
        vals.push_back(si.pWaitSemaphoreInfos[i].value);
    }
    for (uint32_t i = 0; i < si.signalSemaphoreInfoCount; ++i) {
        sems.push_back(si.pSignalSemaphoreInfos[i].semaphore);
        vals.push_back(si.pSignalSemaphoreInfos[i].value);
    }
    slot->waitCount = si.waitSemaphoreInfoCount;
    slot->pWaits = sems.data();
    slot->pWaitValues = vals.data();
    slot->signalCount = si.signalSemaphoreInfoCount;
    slot->pSignals = sems.data() + si.waitSemaphoreInfoCount;
    slot->pSignalValues = vals.data() + si.waitSemaphoreInfoCount;
    return slot;
}

void Ctx::submit(const QueueRef& q, const VkSubmitInfo& si, VkFence f) {
    VkPairTestFrameWDB fr{};
    VkSubmitInfo c = si;
    c.pNext = pair_chain_batch(si, &fr);
    VKCHK(vk.QueueSubmit(q.q, 1, &c, f));
}

void Ctx::submit_cb(const QueueRef& q, VkCommandBuffer cb, VkFence f) {
    auto si = sinit<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cb;
    submit(q, si, f);
}

void Ctx::wait_fence(VkFence f, const char* what) {
    const VkResult r = vk.WaitForFences(dev, 1, &f, VK_TRUE, op_timeout_ns);
    if (r == VK_TIMEOUT) {
        poisoned = true;
        throw TimeoutError(std::string("fence wait '") + what + "' timed out after " + std::to_string(opt.op_timeout_s) + " s");
    }
    if (r != VK_SUCCESS) throw VkError(r, std::string("vkWaitForFences(") + what + ")");
}

void Ctx::wait_timeline(VkSemaphore s, uint64_t v, const char* what) {
    auto wi = sinit<VkSemaphoreWaitInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO);
    wi.semaphoreCount = 1;
    wi.pSemaphores = &s;
    wi.pValues = &v;
    const VkResult r = vk.WaitSemaphores(dev, &wi, op_timeout_ns);
    if (r == VK_TIMEOUT) {
        poisoned = true;
        throw TimeoutError(std::string("timeline wait '") + what + "' for value " + std::to_string(v) + " timed out after " +
                           std::to_string(opt.op_timeout_s) + " s");
    }
    if (r != VK_SUCCESS) throw VkError(r, std::string("vkWaitSemaphores(") + what + ")");
}

void Ctx::submit_wait(const QueueRef& q, VkCommandBuffer cb, const char* what) {
    auto f = fence();
    submit_cb(q, cb, f);
    wait_fence(f, what);
}

void read_back_image(Ctx& c, const Img& img, VkImageLayout layout, Buf& dst) {
    VkCommandBuffer cb = c.alloc_cb(c.Q());
    c.begin(cb);
    if (layout != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) c.transition(cb, img.i, layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy rg{};
    rg.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    rg.imageExtent = {img.w, img.h, 1};
    vk.CmdCopyImageToBuffer(cb, img.i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst.b, 1, &rg);
    c.mem_barrier(cb);
    c.end(cb);
    c.submit_wait(cb, "image readback");
    vk.FreeCommandBuffers(c.dev, c.Q().pool, 1, &cb);
    dst.invalidate();
}

}  // namespace smoke
