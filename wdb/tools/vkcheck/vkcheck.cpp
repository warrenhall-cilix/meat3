// vkcheck: minimal Vulkan smoke test. dlopen("libvulkan.so.1"), create an instance (implicit layers are
// NOT disabled, so VK_LAYER_WDB_afr loads when WDB_ENABLE=1), then for each physical device create a device,
// submit an empty batch with a fence, wait for it and exit. Prints name, driver, apiVersion and PCI bus info.
// Exit status: 0 all devices OK, 1 a device failed, 2 loader/instance failure.
#include <dlfcn.h>
#include <vulkan/vulkan_core.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

PFN_vkGetInstanceProcAddr gipa = nullptr;

template <class F>
F load(VkInstance inst, const char* name) {
    return reinterpret_cast<F>(gipa(inst, name));
}

bool has_ext(const std::vector<VkExtensionProperties>& v, const char* n) {
    for (const auto& e : v)
        if (std::strcmp(e.extensionName, n) == 0) return true;
    return false;
}

std::string ver(uint32_t v) {
    return std::to_string(VK_API_VERSION_MAJOR(v)) + "." + std::to_string(VK_API_VERSION_MINOR(v)) + "." +
           std::to_string(VK_API_VERSION_PATCH(v));
}

}  // namespace

int main(int argc, char** argv) {
    // Line-buffered even into a file: an abort at exit (first RADV run: glibc free() during exit(), after the loader had printed
    // "Unloading layer library" for every layer; the WDB library may still have been mapped, see run_stage1.sh abort_controls)
    // must not swallow the lines already printed, the PASS/FAIL verdict among them.
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    if (argc > 1) {
        std::printf("usage: vkcheck\nCreates an instance and a device on every physical device, does one fenced\n"
                    "queue submit and exits. Implicit layers stay enabled (set WDB_ENABLE=1 to load the WDB layer).\n");
        return std::strcmp(argv[1], "--help") == 0 || std::strcmp(argv[1], "-h") == 0 ? 0 : 2;
    }
    void* lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        std::printf("vkcheck: FAIL dlopen libvulkan.so.1: %s\n", dlerror());
        return 2;
    }
    gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(lib, "vkGetInstanceProcAddr"));
    if (!gipa) {
        std::printf("vkcheck: FAIL dlsym vkGetInstanceProcAddr\n");
        return 2;
    }
    auto createInstance = load<PFN_vkCreateInstance>(nullptr, "vkCreateInstance");
    auto enumVersion = load<PFN_vkEnumerateInstanceVersion>(nullptr, "vkEnumerateInstanceVersion");
    auto enumLayers = load<PFN_vkEnumerateInstanceLayerProperties>(nullptr, "vkEnumerateInstanceLayerProperties");

    uint32_t loader_api = VK_API_VERSION_1_0;
    if (enumVersion) enumVersion(&loader_api);
    std::printf("vkcheck: loader instance version %s\n", ver(loader_api).c_str());

    if (enumLayers) {
        uint32_t n = 0;
        enumLayers(&n, nullptr);
        std::vector<VkLayerProperties> layers(n);
        if (n) enumLayers(&n, layers.data());
        std::printf("vkcheck: %u instance layers visible:", n);
        for (const auto& l : layers) std::printf(" %s", l.layerName);
        std::printf("\n");
    }

    VkApplicationInfo app{};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "vkcheck";
    app.apiVersion = loader_api >= VK_API_VERSION_1_1 ? VK_API_VERSION_1_1 : VK_API_VERSION_1_0;
    VkInstanceCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &app;
    VkInstance inst = nullptr;
    VkResult r = createInstance(&ici, nullptr, &inst);
    if (r != VK_SUCCESS) {
        std::printf("vkcheck: FAIL vkCreateInstance -> %d\n", static_cast<int>(r));
        return 2;
    }
    auto destroyInstance = load<PFN_vkDestroyInstance>(inst, "vkDestroyInstance");
    auto enumPd = load<PFN_vkEnumeratePhysicalDevices>(inst, "vkEnumeratePhysicalDevices");
    auto getProps2 = load<PFN_vkGetPhysicalDeviceProperties2>(inst, "vkGetPhysicalDeviceProperties2");
    auto enumDevExt = load<PFN_vkEnumerateDeviceExtensionProperties>(inst, "vkEnumerateDeviceExtensionProperties");
    auto getQfam = load<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(inst, "vkGetPhysicalDeviceQueueFamilyProperties");
    auto createDevice = load<PFN_vkCreateDevice>(inst, "vkCreateDevice");
    auto getDevProcAddr = load<PFN_vkGetDeviceProcAddr>(inst, "vkGetDeviceProcAddr");

    uint32_t npd = 0;
    enumPd(inst, &npd, nullptr);
    std::vector<VkPhysicalDevice> pds(npd);
    if (npd) enumPd(inst, &npd, pds.data());
    std::printf("vkcheck: %u physical devices\n", npd);

    int failures = 0;
    for (uint32_t i = 0; i < npd; ++i) {
        uint32_t next = 0;
        enumDevExt(pds[i], nullptr, &next, nullptr);
        std::vector<VkExtensionProperties> exts(next);
        if (next) enumDevExt(pds[i], nullptr, &next, exts.data());

        VkPhysicalDeviceDriverProperties drv{};
        drv.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES;
        VkPhysicalDevicePCIBusInfoPropertiesEXT pci{};
        pci.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PCI_BUS_INFO_PROPERTIES_EXT;
        const bool have_drv = has_ext(exts, "VK_KHR_driver_properties");
        const bool have_pci = has_ext(exts, "VK_EXT_pci_bus_info");
        VkPhysicalDeviceProperties2 p2{};
        p2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        void** tail = &p2.pNext;
        if (have_drv) { *tail = &drv; tail = &drv.pNext; }
        if (have_pci) { *tail = &pci; tail = &pci.pNext; }
        getProps2(pds[i], &p2);
        const auto& p = p2.properties;
        std::printf("device %u: name=\"%s\" vendor=0x%04x device=0x%04x type=%d apiVersion=%s\n", i, p.deviceName,
                    p.vendorID, p.deviceID, static_cast<int>(p.deviceType), ver(p.apiVersion).c_str());
        if (have_drv)
            std::printf("device %u: driver id=%d name=\"%s\" info=\"%s\"\n", i, static_cast<int>(drv.driverID),
                        drv.driverName, drv.driverInfo);
        else
            std::printf("device %u: driver properties unavailable\n", i);
        if (have_pci)
            std::printf("device %u: pci=%04x:%02x:%02x.%x\n", i, pci.pciDomain, pci.pciBus, pci.pciDevice,
                        pci.pciFunction);
        else
            std::printf("device %u: pci bus info unavailable (no VK_EXT_pci_bus_info)\n", i);

        // One queue from the first family that exists, one empty fenced submit.
        uint32_t nq = 0;
        getQfam(pds[i], &nq, nullptr);
        if (nq == 0) { std::printf("device %u: FAIL no queue families\n", i); ++failures; continue; }
        float prio = 1.0f;
        VkDeviceQueueCreateInfo qci{};
        qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        qci.queueFamilyIndex = 0;
        qci.queueCount = 1;
        qci.pQueuePriorities = &prio;
        VkDeviceCreateInfo dci{};
        dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
        dci.queueCreateInfoCount = 1;
        dci.pQueueCreateInfos = &qci;
        VkDevice dev = nullptr;
        r = createDevice(pds[i], &dci, nullptr, &dev);
        if (r != VK_SUCCESS) {
            std::printf("device %u: FAIL vkCreateDevice -> %d\n", i, static_cast<int>(r));
            ++failures;
            continue;
        }
        auto dp = [&](const char* n) { return getDevProcAddr(dev, n); };
        auto destroyDevice = reinterpret_cast<PFN_vkDestroyDevice>(dp("vkDestroyDevice"));
        auto getQueue = reinterpret_cast<PFN_vkGetDeviceQueue>(dp("vkGetDeviceQueue"));
        auto createFence = reinterpret_cast<PFN_vkCreateFence>(dp("vkCreateFence"));
        auto destroyFence = reinterpret_cast<PFN_vkDestroyFence>(dp("vkDestroyFence"));
        auto submit = reinterpret_cast<PFN_vkQueueSubmit>(dp("vkQueueSubmit"));
        auto waitFences = reinterpret_cast<PFN_vkWaitForFences>(dp("vkWaitForFences"));
        VkQueue q = nullptr;
        getQueue(dev, 0, 0, &q);
        VkFenceCreateInfo fci{};
        fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        VkFence fence = nullptr;
        r = createFence(dev, &fci, nullptr, &fence);
        if (r == VK_SUCCESS) {
            VkSubmitInfo si{};
            si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
            r = submit(q, 1, &si, fence);
            if (r == VK_SUCCESS) r = waitFences(dev, 1, &fence, VK_TRUE, 10ull * 1000 * 1000 * 1000);
            destroyFence(dev, fence, nullptr);
        }
        if (r == VK_SUCCESS)
            std::printf("device %u: OK (device created, fenced submit completed)\n", i);
        else {
            std::printf("device %u: FAIL submit/fence -> %d\n", i, static_cast<int>(r));
            ++failures;
        }
        destroyDevice(dev, nullptr);
    }
    destroyInstance(inst, nullptr);
    std::printf("vkcheck: %s (%d failures, %u devices)\n", failures == 0 && npd > 0 ? "PASS" : "FAIL", failures, npd);
    return failures == 0 && npd > 0 ? 0 : 1;
}
