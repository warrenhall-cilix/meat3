// hud_probe: integration helper for scripts/test-hud-lavapipe.sh (WDB HUD-1, docs/HUD.md). Creates an instance and a device
// through the loader (with whatever layer and WDB_* environment the caller set), then prints:
//   GDPA <name> <library>+0x<offset>   what vkGetDeviceProcAddr returns for a fixed list of device commands, as an offset
//                                       into the library that holds it (stable across runs of the same build)
//   THREADS <comm>,<comm>,...          the names of the process's threads (/proc/self/task/*/comm) while the device lives
// Options: --hold-ms N (keep the device alive N ms, default 0), --remove-dir PATH --remove-after-ms M (delete PATH, e.g. a
// fake sysfs tree, M ms into the hold; the HUD must then report '-' without crashing). Exit 0 on success, 2 on a Vulkan error.
#include <dirent.h>
#include <dlfcn.h>
#include <ftw.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

namespace {

#define VK(call)                                                                                   \
    do {                                                                                           \
        VkResult r_ = (call);                                                                      \
        if (r_ < 0) {                                                                              \
            std::fprintf(stderr, "FAIL %s:%d: %s = %d\n", __FILE__, __LINE__, #call, static_cast<int>(r_)); \
            std::exit(2);                                                                          \
        }                                                                                          \
    } while (0)

const char* const kNames[] = {
    "vkDestroyDevice", "vkGetDeviceQueue", "vkQueueSubmit", "vkQueueWaitIdle", "vkDeviceWaitIdle", "vkAllocateMemory", "vkFreeMemory",
    "vkMapMemory", "vkCreateBuffer", "vkCreateImage", "vkCreateCommandPool", "vkAllocateCommandBuffers", "vkBeginCommandBuffer",
    "vkCmdDraw", "vkCmdDispatch", "vkCmdPipelineBarrier", "vkCreateFence", "vkWaitForFences", "vkCreateSemaphore",
    "vkCreateSwapchainKHR", "vkDestroySwapchainKHR", "vkGetSwapchainImagesKHR", "vkAcquireNextImageKHR", "vkQueuePresentKHR",
};

void sleep_ms(long ms) {
    if (ms <= 0) return;
    timespec ts{ms / 1000, (ms % 1000) * 1000000L};
    while (nanosleep(&ts, &ts) != 0) {
    }
}

int rm_entry(const char* path, const struct stat*, int, struct FTW*) { return ::remove(path); }

std::string where(void* p) {
    if (!p) return "null";
    Dl_info info{};
    if (dladdr(p, &info) == 0 || !info.dli_fname) return "unknown";
    const char* base = std::strrchr(info.dli_fname, '/');
    char buf[512];
    std::snprintf(buf, sizeof buf, "%s+0x%lx", base ? base + 1 : info.dli_fname,
                  static_cast<unsigned long>(reinterpret_cast<uintptr_t>(p) - reinterpret_cast<uintptr_t>(info.dli_fbase)));
    return buf;
}

std::string threads() {
    std::vector<std::string> names;
    if (DIR* d = opendir("/proc/self/task")) {
        while (dirent* e = readdir(d)) {
            if (e->d_name[0] == '.') continue;
            std::string p = std::string("/proc/self/task/") + e->d_name + "/comm";
            if (FILE* f = std::fopen(p.c_str(), "r")) {
                char buf[64] = {};
                if (std::fgets(buf, sizeof buf, f)) {
                    std::string s(buf);
                    while (!s.empty() && (s.back() == '\n' || s.back() == ' ')) s.pop_back();
                    names.push_back(s);
                }
                std::fclose(f);
            }
        }
        closedir(d);
    }
    std::sort(names.begin(), names.end());
    std::string out;
    for (const std::string& n : names) out += (out.empty() ? "" : ",") + n;
    return out;
}

}  // namespace

int main(int argc, char** argv) {
    long hold_ms = 0, remove_after_ms = -1;
    std::string remove_dir;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--hold-ms" && i + 1 < argc) hold_ms = std::atol(argv[++i]);
        else if (a == "--remove-after-ms" && i + 1 < argc) remove_after_ms = std::atol(argv[++i]);
        else if (a == "--remove-dir" && i + 1 < argc) remove_dir = argv[++i];
        else {
            std::fprintf(stderr, "usage: hud_probe [--hold-ms N] [--remove-dir PATH --remove-after-ms M]\n");
            return 2;
        }
    }
    void* lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        std::fprintf(stderr, "no libvulkan.so.1\n");
        return 2;
    }
    auto gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(lib, "vkGetInstanceProcAddr"));
    auto createInstance = reinterpret_cast<PFN_vkCreateInstance>(gipa(nullptr, "vkCreateInstance"));
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, "hud_probe", 1, "none", 1, VK_API_VERSION_1_1};
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, nullptr, 0, &app, 0, nullptr, 0, nullptr};
    VkInstance inst = VK_NULL_HANDLE;
    VK(createInstance(&ici, nullptr, &inst));
#define FN(name) auto name = reinterpret_cast<PFN_##name>(gipa(inst, #name))
    FN(vkEnumeratePhysicalDevices);
    FN(vkEnumerateDeviceExtensionProperties);
    FN(vkCreateDevice);
    FN(vkGetDeviceProcAddr);
    FN(vkDestroyInstance);
    uint32_t n = 1;
    VkPhysicalDevice pd = VK_NULL_HANDLE;
    VkResult er = vkEnumeratePhysicalDevices(inst, &n, &pd);
    if (er < 0 || n == 0) {
        std::fprintf(stderr, "FAIL: no physical device (%d)\n", static_cast<int>(er));
        return 2;
    }
    // VK_KHR_swapchain when offered, so its entry points are part of the comparison.
    std::vector<const char*> exts;
    uint32_t ne = 0;
    vkEnumerateDeviceExtensionProperties(pd, nullptr, &ne, nullptr);
    std::vector<VkExtensionProperties> props(ne);
    if (ne) vkEnumerateDeviceExtensionProperties(pd, nullptr, &ne, props.data());
    for (const VkExtensionProperties& e : props) {
        if (!std::strcmp(e.extensionName, VK_KHR_SWAPCHAIN_EXTENSION_NAME)) exts.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
    }
    float prio = 1.0f;
    VkDeviceQueueCreateInfo dq{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, 0, 1, &prio};
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, nullptr, 0, 1, &dq, 0, nullptr, static_cast<uint32_t>(exts.size()), exts.data(), nullptr};
    VkDevice dev = VK_NULL_HANDLE;
    VK(vkCreateDevice(pd, &dci, nullptr, &dev));
    for (const char* name : kNames) std::printf("GDPA %s %s\n", name, where(reinterpret_cast<void*>(vkGetDeviceProcAddr(dev, name))).c_str());
    std::fflush(stdout);

    if (remove_after_ms >= 0 && !remove_dir.empty()) {
        sleep_ms(std::min(remove_after_ms, hold_ms));
        const int rc = nftw(remove_dir.c_str(), rm_entry, 16, FTW_DEPTH | FTW_PHYS);
        std::printf("REMOVED %s rc=%d\n", remove_dir.c_str(), rc);
        std::fflush(stdout);
        sleep_ms(hold_ms - std::min(remove_after_ms, hold_ms));
    } else {
        sleep_ms(hold_ms);
    }
    std::printf("THREADS %s\n", threads().c_str());
    auto destroyDevice = reinterpret_cast<PFN_vkDestroyDevice>(vkGetDeviceProcAddr(dev, "vkDestroyDevice"));
    destroyDevice(dev, nullptr);
    vkDestroyInstance(inst, nullptr);
    std::printf("HUD_PROBE done\n");
    return 0;
}
