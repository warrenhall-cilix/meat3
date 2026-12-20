// fgbridge: runs on the frame-generation card (GPU A). Receives the layer's exported frames (pair_tw_proto.h: socket + dma-bufs +
// /dev/shm/wdb-tw) and copies every new one into the plain shared-memory file /dev/shm/wdb-fgb (fgb_proto.h) for a Windows program
// under Wine. Headless: no surface, no swapchain. The Vulkan import code mirrors tools/twviewer/main.cpp.
#include <fcntl.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

#include "fgb_proto.h"
#include "layer/pair/pair_tw_proto.h"

using namespace wdb::tw;

namespace {

#define VK(x)                                                                                                     \
    do {                                                                                                          \
        VkResult r_ = (x);                                                                                        \
        if (r_ != VK_SUCCESS) {                                                                                   \
            std::fprintf(stderr, "fgbridge: %s failed: %d (%s:%d)\n", #x, static_cast<int>(r_), __FILE__, __LINE__); \
            std::exit(1);                                                                                         \
        }                                                                                                         \
    } while (0)

volatile sig_atomic_t g_stop = 0;
void on_sig(int) { g_stop = 1; }

uint64_t mono_ns() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}

struct Args {
    std::string pci;
    int poll_us = 200;
    double stats_s = 1;
    long once = 0;
    bool exit_on_close = false;
};

struct Vk {
    VkInstance inst{};
    VkPhysicalDevice pd{};
    VkDevice dev{};
    VkQueue q{};
    uint32_t qf = 0;
    VkCommandPool cpool{};
    VkCommandBuffer cb{};
    VkFence fence{};
    VkPhysicalDeviceMemoryProperties mp{};
    PFN_vkGetMemoryFdPropertiesKHR get_fd_props = nullptr;
} V;

uint32_t mem_type(uint32_t bits, VkMemoryPropertyFlags want) {
    for (uint32_t i = 0; i < V.mp.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (V.mp.memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}

std::string flags_str(VkMemoryPropertyFlags f) {
    std::string s;
    if (f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) s += "DEVICE_LOCAL ";
    if (f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) s += "HOST_VISIBLE ";
    if (f & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) s += "HOST_COHERENT ";
    if (f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) s += "HOST_CACHED ";
    if (!s.empty()) s.pop_back();
    return s;
}

// A host-visible staging buffer (TRANSFER_DST), persistently mapped; prefers HOST_CACHED (fast memcpy reads).
struct Stage {
    VkBuffer buf{};
    VkDeviceMemory mem{};
    void* ptr = nullptr;
    uint64_t bytes = 0;
    bool coherent = true;
};

Stage make_stage(const char* what, uint64_t bytes) {
    Stage s;
    s.bytes = bytes;
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = bytes;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VK(vkCreateBuffer(V.dev, &bi, nullptr, &s.buf));
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(V.dev, s.buf, &mr);
    constexpr VkMemoryPropertyFlags vis = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, coh = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, cac = VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    const VkMemoryPropertyFlags tries[] = {vis | cac | coh, vis | cac, vis | coh, vis};
    uint32_t ty = UINT32_MAX;
    for (VkMemoryPropertyFlags w : tries) {
        ty = mem_type(mr.memoryTypeBits, w);
        if (ty != UINT32_MAX) break;
    }
    if (ty == UINT32_MAX) {
        std::fprintf(stderr, "fgbridge: no host-visible memory type for the %s staging buffer\n", what);
        std::exit(1);
    }
    const VkMemoryPropertyFlags got = V.mp.memoryTypes[ty].propertyFlags;
    s.coherent = (got & coh) != 0;
    std::fprintf(stderr, "fgbridge: %s staging %llu bytes in memory type %u: %s\n", what, static_cast<unsigned long long>(bytes), ty, flags_str(got).c_str());
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = ty;
    VK(vkAllocateMemory(V.dev, &mai, nullptr, &s.mem));
    VK(vkBindBufferMemory(V.dev, s.buf, s.mem, 0));
    VK(vkMapMemory(V.dev, s.mem, 0, VK_WHOLE_SIZE, 0, &s.ptr));
    return s;
}

void free_stage(Stage& s) {
    if (s.buf) vkDestroyBuffer(V.dev, s.buf, nullptr);
    if (s.mem) vkFreeMemory(V.dev, s.mem, nullptr);  // unmaps
    s = Stage{};
}

// What one config imported.
struct Src {
    TwConfig cfg{};
    VkImage img[kMaxBufs] = {};
    VkDeviceMemory imem[kMaxBufs] = {};
    VkBuffer mv[kMaxMv] = {}, dp[kMaxMv] = {};
    VkDeviceMemory mvmem[kMaxMv] = {}, dpmem[kMaxMv] = {};
    Stage sc, sm, sd;  // colour, motion, depth staging
    uint64_t color_bytes = 0, mv_bytes = 0, depth_bytes = 0;
    bool valid = false;
};

void free_src(Src& s) {
    if (V.dev) vkDeviceWaitIdle(V.dev);
    for (uint32_t i = 0; i < kMaxBufs; ++i) {
        if (s.img[i]) vkDestroyImage(V.dev, s.img[i], nullptr);
        if (s.imem[i]) vkFreeMemory(V.dev, s.imem[i], nullptr);
    }
    for (uint32_t i = 0; i < kMaxMv; ++i) {
        if (s.mv[i]) vkDestroyBuffer(V.dev, s.mv[i], nullptr);
        if (s.mvmem[i]) vkFreeMemory(V.dev, s.mvmem[i], nullptr);
        if (s.dp[i]) vkDestroyBuffer(V.dev, s.dp[i], nullptr);
        if (s.dpmem[i]) vkFreeMemory(V.dev, s.dpmem[i], nullptr);
    }
    free_stage(s.sc);
    free_stage(s.sm);
    free_stage(s.sd);
    s = Src{};
}

void die_import(const char* what, uint64_t a, uint64_t b) {  // as twviewer's why(): one line naming the failed step
    std::fprintf(stderr, "fgbridge: import: %s (%lld / 0x%llx, %lld / 0x%llx)\n", what, static_cast<long long>(a), static_cast<unsigned long long>(a),
                 static_cast<long long>(b), static_cast<unsigned long long>(b));
    std::exit(1);
}

// Mirrors twviewer import_bufs (linear tiling, dma-buf external memory); usage is TRANSFER_SRC (we copy, not sample).
void import_colour(Src& s, const TwConfig& c, const int* fds) {
    VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    VkExternalMemoryImageCreateInfo ext{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
    ext.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    ici.pNext = &ext;
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = static_cast<VkFormat>(c.format);
    ici.extent = {c.width, c.height, 1};
    ici.mipLevels = ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_LINEAR;
    ici.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    for (uint32_t i = 0; i < c.nbuf; ++i) {
        VK(vkCreateImage(V.dev, &ici, nullptr, &s.img[i]));
        VkMemoryRequirements mr;
        vkGetImageMemoryRequirements(V.dev, s.img[i], &mr);
        VkMemoryFdPropertiesKHR fp{VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR};
        if (!V.get_fd_props) die_import("vkGetMemoryFdPropertiesKHR not loaded", 0, 0);
        VK(V.get_fd_props(V.dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, fds[i], &fp));
        const uint32_t ty = mem_type(mr.memoryTypeBits & fp.memoryTypeBits, 0);
        if (ty == UINT32_MAX) die_import("no common memory type for colour (image bits, fd bits)", mr.memoryTypeBits, fp.memoryTypeBits);
        const int dupfd = dup(fds[i]);
        VkImportMemoryFdInfoKHR imp{VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR};
        imp.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        imp.fd = dupfd;
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.pNext = &imp;
        mai.allocationSize = mr.size;
        mai.memoryTypeIndex = ty;
        const VkResult r = vkAllocateMemory(V.dev, &mai, nullptr, &s.imem[i]);
        if (r != VK_SUCCESS) {
            close(dupfd);
            std::fprintf(stderr, "fgbridge: vkAllocateMemory (colour import) failed: %d\n", static_cast<int>(r));
            std::exit(1);
        }
        VK(vkBindImageMemory(V.dev, s.img[i], s.imem[i], 0));
    }
    // UNDEFINED -> GENERAL once, as twviewer's to_general (the layer's images are shared; GENERAL is what the viewer uses).
    VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ai.commandPool = V.cpool;
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 1;
    VkCommandBuffer cb;
    VK(vkAllocateCommandBuffers(V.dev, &ai, &cb));
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VK(vkBeginCommandBuffer(cb, &bi));
    for (uint32_t i = 0; i < c.nbuf; ++i) {
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = s.img[i];
        b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    }
    VK(vkEndCommandBuffer(cb));
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cb;
    VK(vkQueueSubmit(V.q, 1, &si, VK_NULL_HANDLE));
    VK(vkQueueWaitIdle(V.q));
    vkFreeCommandBuffers(V.dev, V.cpool, 1, &cb);
}

// Mirrors twviewer import_vkbuf: one of the layer's VkBuffers (dma-buf fd, `alloc` bytes of memory, `bytes` of data) imported for reading.
void import_vkbuf(int fd, uint64_t bytes, uint64_t alloc, VkBuffer& buf, VkDeviceMemory& mem) {
    VkExternalMemoryBufferCreateInfo ext{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO};
    ext.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.pNext = &ext;
    bi.size = bytes;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    VK(vkCreateBuffer(V.dev, &bi, nullptr, &buf));
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(V.dev, buf, &mr);
    if (mr.size > alloc) die_import("buffer needs more than the dma-buf holds", mr.size, alloc);
    VkMemoryFdPropertiesKHR fp{VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR};
    if (!V.get_fd_props) die_import("vkGetMemoryFdPropertiesKHR not loaded", 0, 0);
    VK(V.get_fd_props(V.dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, fd, &fp));
    const uint32_t ty = mem_type(mr.memoryTypeBits & fp.memoryTypeBits, 0);
    if (ty == UINT32_MAX) die_import("no common memory type (buffer bits, fd bits)", mr.memoryTypeBits, fp.memoryTypeBits);
    const int dupfd = dup(fd);
    VkMemoryDedicatedAllocateInfo ded{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
    ded.buffer = buf;
    VkImportMemoryFdInfoKHR imp{VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR};
    imp.pNext = &ded;
    imp.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    imp.fd = dupfd;
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.pNext = &imp;
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = ty;
    const VkResult r = vkAllocateMemory(V.dev, &mai, nullptr, &mem);
    if (r != VK_SUCCESS) {
        close(dupfd);
        die_import("vkAllocateMemory (import) failed", static_cast<uint64_t>(static_cast<int64_t>(r)), mr.size);
    }
    VK(vkBindBufferMemory(V.dev, buf, mem, 0));
}

void setup_src(Src& s, const TwConfig& c, const int* fds) {
    s.cfg = c;
    s.color_bytes = static_cast<uint64_t>(c.width) * c.height * 4;
    s.mv_bytes = c.mv_count ? static_cast<uint64_t>(c.mv_w) * c.mv_h * c.mv_bpp : 0;
    s.depth_bytes = c.depth_count ? static_cast<uint64_t>(c.mv_w) * c.mv_h * c.depth_bpp : 0;
    import_colour(s, c, fds);
    if (c.mv_count && c.mv_size < s.mv_bytes) die_import("motion dma-buf smaller than mv_w*mv_h*bpp", c.mv_size, s.mv_bytes);
    if (c.depth_count && c.depth_size < s.depth_bytes) die_import("depth dma-buf smaller than mv_w*mv_h*bpp", c.depth_size, s.depth_bytes);
    for (uint32_t i = 0; i < c.mv_count; ++i) import_vkbuf(fds[c.nbuf + i], s.mv_bytes, c.mv_size, s.mv[i], s.mvmem[i]);
    for (uint32_t i = 0; i < c.depth_count; ++i) import_vkbuf(fds[c.nbuf + c.mv_count + i], s.depth_bytes, c.depth_size, s.dp[i], s.dpmem[i]);
    s.sc = make_stage("colour", s.color_bytes);
    if (s.mv_bytes) s.sm = make_stage("motion", s.mv_bytes);
    if (s.depth_bytes) s.sd = make_stage("depth", s.depth_bytes);
    s.valid = true;
}

// ---------------------------------------------------------------- the output file
struct Out {
    FgbHeader* h = nullptr;
    uint8_t* base = nullptr;
    size_t bytes = 0;
};

void out_close(Out& o, bool unlink_it) {
    if (o.base) munmap(o.base, o.bytes);
    if (unlink_it) unlink(FGB_SHM_PATH);
    o = Out{};
}

void out_create(Out& o, const Src& s) {
    const TwConfig& c = s.cfg;
    const uint64_t slot_bytes = s.color_bytes + s.mv_bytes + s.depth_bytes;
    const uint64_t total = sizeof(FgbHeader) + 2 * slot_bytes;
    const std::string tmp = std::string(FGB_SHM_PATH) + ".tmp";
    const int fd = open(tmp.c_str(), O_CREAT | O_RDWR | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0 || ftruncate(fd, static_cast<off_t>(total)) != 0) {
        std::fprintf(stderr, "fgbridge: cannot create %s (%llu bytes): %s\n", tmp.c_str(), static_cast<unsigned long long>(total), std::strerror(errno));
        std::exit(1);
    }
    void* p = mmap(nullptr, total, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED) {
        std::fprintf(stderr, "fgbridge: mmap %s: %s\n", tmp.c_str(), std::strerror(errno));
        std::exit(1);
    }
    Out n;
    n.base = static_cast<uint8_t*>(p);
    n.bytes = total;
    n.h = static_cast<FgbHeader*>(p);
    FgbHeader* h = n.h;
    std::memset(h, 0, sizeof *h);
    h->magic = FGB_MAGIC;
    h->gen = c.gen;
    h->seq = 0;
    h->slot = 1;  // so the first frame goes to slot 0
    h->frame_id = 0;
    h->color_w = c.width;
    h->color_h = c.height;
    h->color_vkformat = c.format;
    if (c.mv_count) {
        h->mv_w = c.mv_w;
        h->mv_h = c.mv_h;
        h->mv_bpp = c.mv_bpp;
        h->mv_vkformat = c.mv_format;
        h->depth_bpp = c.depth_count ? c.depth_bpp : 0;
        h->render_w = c.mv_w;
        h->render_h = c.mv_h;
    }
    for (int i = 0; i < 2; ++i) {
        h->color_off[i] = sizeof(FgbHeader) + i * slot_bytes;
        h->mv_off[i] = h->color_off[i] + s.color_bytes;
        h->depth_off[i] = h->mv_off[i] + s.mv_bytes;
    }
    h->color_bytes = s.color_bytes;
    h->mv_bytes = s.mv_bytes;
    h->depth_bytes = s.depth_bytes;
    h->file_bytes = total;
    h->bridge_pid = static_cast<uint32_t>(getpid());
    if (rename(tmp.c_str(), FGB_SHM_PATH) != 0) {
        std::fprintf(stderr, "fgbridge: rename to %s: %s\n", FGB_SHM_PATH, std::strerror(errno));
        std::exit(1);
    }
    out_close(o, false);  // the previous mapping (its file was replaced by the rename)
    o = n;
    std::fprintf(stderr, "fgbridge: %s: %llu bytes, gen %u, %ux%u fmt %u, mv %ux%u bpp %u, depth %u\n", FGB_SHM_PATH, static_cast<unsigned long long>(total),
                 c.gen, c.width, c.height, c.format, h->mv_w, h->mv_h, h->mv_bpp, h->depth_bpp ? 1u : 0u);
}

// ---------------------------------------------------------------- socket
std::string sock_path() {
    const char* d = std::getenv("XDG_RUNTIME_DIR");
    if (d && *d) return std::string(d) + "/" + kSockName;
    return "/run/user/" + std::to_string(getuid()) + "/" + kSockName;
}

int wait_connect() {
    const std::string path = sock_path();
    bool said = false;
    while (!g_stop) {
        const int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        sockaddr_un a{};
        a.sun_family = AF_UNIX;
        std::snprintf(a.sun_path, sizeof a.sun_path, "%s", path.c_str());
        if (connect(s, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0) {
            std::fprintf(stderr, "fgbridge: connected to %s\n", path.c_str());
            return s;
        }
        if (!said) std::fprintf(stderr, "fgbridge: waiting for the layer at %s (WDB_TW_EXPORT=1 on the game)\n", path.c_str());
        said = true;
        close(s);
        usleep(200000);
    }
    return -1;
}

enum class Rx { Config, Closed, None };

// One TwConfig + its fds (colour, motion, depth) as twviewer's recv_thread. The caller owns the returned fds.
Rx recv_config(int s, TwConfig& c, int* fds) {
    iovec iov{&c, sizeof c};
    char ctl[CMSG_SPACE(sizeof(int) * kMaxFds)] = {};
    msghdr m{};
    m.msg_iov = &iov;
    m.msg_iovlen = 1;
    m.msg_control = ctl;
    m.msg_controllen = sizeof ctl;
    const ssize_t n = recvmsg(s, &m, MSG_CMSG_CLOEXEC | MSG_DONTWAIT);
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) return Rx::None;
    if (n != static_cast<ssize_t>(sizeof c) || c.magic != kMagic) return Rx::Closed;
    for (uint32_t i = 0; i < kMaxFds; ++i) fds[i] = -1;
    uint32_t nf = 0, need = 0;
    for (cmsghdr* h = CMSG_FIRSTHDR(&m); h; h = CMSG_NXTHDR(&m, h))
        if (h->cmsg_level == SOL_SOCKET && h->cmsg_type == SCM_RIGHTS) {
            nf = static_cast<uint32_t>((h->cmsg_len - CMSG_LEN(0)) / sizeof(int));
            std::memcpy(fds, CMSG_DATA(h), sizeof(int) * std::min<uint32_t>(nf, kMaxFds));
        }
    if (!cfg_fd_count(c, need) || nf < need || need == 0 || c.nbuf == 0) {
        for (uint32_t i = 0; i < kMaxFds; ++i)
            if (fds[i] >= 0) close(fds[i]);
        return Rx::Closed;
    }
    return Rx::Config;
}

// ---------------------------------------------------------------- stats
double median(std::vector<double>& v) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

float half_to_float(uint16_t h) {
    const uint32_t sign = (h >> 15) & 1, exp = (h >> 10) & 31, man = h & 1023;
    float f;
    if (exp == 0) f = std::ldexp(static_cast<float>(man), -24);
    else if (exp == 31) f = man ? NAN : INFINITY;
    else f = std::ldexp(static_cast<float>(man | 1024), static_cast<int>(exp) - 25);
    return sign ? -f : f;
}

}  // namespace

int main(int argc, char** argv) {
    Args a;
    for (int i = 1; i < argc; ++i) {
        const std::string s = argv[i];
        auto val = [&]() -> const char* {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "fgbridge: %s needs a value\n", s.c_str());
                std::exit(2);
            }
            return argv[++i];
        };
        if (s == "--pci") a.pci = val();
        else if (s == "--poll-us") a.poll_us = std::max(1, std::atoi(val()));
        else if (s == "--stats-s") a.stats_s = std::max(0.1, std::atof(val()));
        else if (s == "--once") a.once = std::atol(val());
        else if (s == "--exit-on-close") a.exit_on_close = true;
        else {
            std::fprintf(stderr, "usage: fgbridge --pci 0000:03:00.0 [--poll-us 200] [--stats-s 1] [--once N] [--exit-on-close]\n");
            return s == "-h" || s == "--help" ? 0 : 2;
        }
    }
    if (a.pci.empty()) {
        std::fprintf(stderr, "fgbridge: --pci 0000:BB:DD.F is required\n");
        return 2;
    }
    struct sigaction sa{};
    sa.sa_handler = on_sig;  // no SA_RESTART: a signal interrupts ppoll/usleep
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
    signal(SIGPIPE, SIG_IGN);

    // ---- device (twviewer main, without the surface)
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "fgbridge";
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    VK(vkCreateInstance(&ici, nullptr, &V.inst));
    uint32_t np = 0;
    VK(vkEnumeratePhysicalDevices(V.inst, &np, nullptr));
    std::vector<VkPhysicalDevice> pds(np);
    VK(vkEnumeratePhysicalDevices(V.inst, &np, pds.data()));
    for (VkPhysicalDevice p : pds) {
        VkPhysicalDevicePCIBusInfoPropertiesEXT pci{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PCI_BUS_INFO_PROPERTIES_EXT};
        VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        p2.pNext = &pci;
        vkGetPhysicalDeviceProperties2(p, &p2);
        char b[32];
        std::snprintf(b, sizeof b, "%04x:%02x:%02x.%x", pci.pciDomain, pci.pciBus, pci.pciDevice, pci.pciFunction);
        std::fprintf(stderr, "fgbridge: found %s  %s\n", b, p2.properties.deviceName);
        if (a.pci == b) V.pd = p;
    }
    if (!V.pd) {
        std::fprintf(stderr, "fgbridge: no Vulkan device at PCI %s\n", a.pci.c_str());
        return 1;
    }
    vkGetPhysicalDeviceMemoryProperties(V.pd, &V.mp);
    uint32_t nq = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(V.pd, &nq, nullptr);
    std::vector<VkQueueFamilyProperties> qp(nq);
    vkGetPhysicalDeviceQueueFamilyProperties(V.pd, &nq, qp.data());
    uint32_t best = UINT32_MAX;
    for (uint32_t i = 0; i < nq; ++i)  // graphics (as the viewer), else compute, else transfer: all can copy
        if (qp[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) { best = i; break; }
    for (uint32_t i = 0; i < nq && best == UINT32_MAX; ++i)
        if (qp[i].queueFlags & VK_QUEUE_COMPUTE_BIT) best = i;
    for (uint32_t i = 0; i < nq && best == UINT32_MAX; ++i)
        if (qp[i].queueFlags & VK_QUEUE_TRANSFER_BIT) best = i;
    if (best == UINT32_MAX) {
        std::fprintf(stderr, "fgbridge: no queue family with transfer capability\n");
        return 1;
    }
    V.qf = best;
    float prio = 1;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = V.qf;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    const char* dexts[] = {VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME};
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = 2;
    dci.ppEnabledExtensionNames = dexts;
    VK(vkCreateDevice(V.pd, &dci, nullptr, &V.dev));
    vkGetDeviceQueue(V.dev, V.qf, 0, &V.q);
    V.get_fd_props = reinterpret_cast<PFN_vkGetMemoryFdPropertiesKHR>(vkGetDeviceProcAddr(V.dev, "vkGetMemoryFdPropertiesKHR"));
    VkCommandPoolCreateInfo cpi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cpi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpi.queueFamilyIndex = V.qf;
    VK(vkCreateCommandPool(V.dev, &cpi, nullptr, &V.cpool));
    VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cai.commandPool = V.cpool;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = 1;
    VK(vkAllocateCommandBuffers(V.dev, &cai, &V.cb));
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VK(vkCreateFence(V.dev, &fci, nullptr, &V.fence));

    Src src;
    Out out;
    int rc = 0;
    long total_frames = 0;
    bool done = false;

    while (!g_stop && !done) {
        const int sock = wait_connect();
        if (sock < 0) break;
        const TwShm* shm = nullptr;
        bool have = false;
        uint32_t cur_gen = 0;
        uint64_t last_id = 0;
        uint64_t missed = 0;
        std::vector<double> t_gpu, t_cpy, t_tot;
        long win_frames = 0;
        uint64_t win_start = mono_ns();
        auto close_shm = [&] {
            if (shm) munmap(const_cast<TwShm*>(shm), sizeof(TwShm));
            shm = nullptr;
        };
        std::vector<double> all_gpu, all_cpy, all_tot;  // --once: medians over the whole run
        for (;;) {
            if (g_stop) break;
            pollfd pf{sock, POLLIN, 0};
            timespec to{0, static_cast<long>(a.poll_us) * 1000L};
            const int pr = ppoll(&pf, 1, &to, nullptr);
            if (pr > 0 && (pf.revents & (POLLIN | POLLHUP | POLLERR))) {
                TwConfig c{};
                int fds[kMaxFds];
                for (int& f : fds) f = -1;
                const Rx r = recv_config(sock, c, fds);
                if (r == Rx::Closed) break;
                if (r == Rx::Config) {
                    free_src(src);
                    setup_src(src, c, fds);
                    for (int f : fds)
                        if (f >= 0) close(f);
                    out_create(out, src);
                    cur_gen = c.gen;
                    have = true;
                    last_id = 0;
                    close_shm();
                }
            }
            if (!have) continue;
            if (!shm) {
                const int fd = open(kShmPath, O_RDONLY | O_CLOEXEC);
                if (fd < 0) continue;
                struct stat st {};
                void* p = fstat(fd, &st) == 0 && static_cast<size_t>(st.st_size) >= sizeof(TwShm) ? mmap(nullptr, sizeof(TwShm), PROT_READ, MAP_SHARED, fd, 0) : MAP_FAILED;
                close(fd);
                if (p == MAP_FAILED) continue;
                shm = static_cast<const TwShm*>(p);
                if (shm->magic != kMagic) {
                    std::fprintf(stderr, "fgbridge: %s has magic 0x%x, not 0x%x: protocol mismatch\n", kShmPath, shm->magic, kMagic);
                    close_shm();
                    continue;
                }
            }
            TwFrame f;
            if (wdb::tw::read(*shm, f) && f.gen == cur_gen && f.frame_id != last_id && f.frame_id != 0 && f.buf < src.cfg.nbuf) {
                const uint64_t t0 = mono_ns();
                if (last_id != 0 && f.frame_id > last_id + 1) missed += f.frame_id - last_id - 1;
                last_id = f.frame_id;
                const TwConfig& c = src.cfg;
                const bool has_mv = f.mv.slot != kNoSlot && f.mv.slot < c.mv_count;
                const bool has_dp = has_mv && c.depth_count != 0 && f.mv.slot < c.depth_count;
                const uint32_t slot = 1u - out.h->slot;

                VK(vkResetCommandBuffer(V.cb, 0));
                VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
                bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
                VK(vkBeginCommandBuffer(V.cb, &bi));
                VkImageMemoryBarrier ib{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};  // GENERAL -> GENERAL: make the layer's writes visible
                ib.oldLayout = ib.newLayout = VK_IMAGE_LAYOUT_GENERAL;
                ib.srcQueueFamilyIndex = ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                ib.image = src.img[f.buf];
                ib.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
                ib.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
                ib.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                vkCmdPipelineBarrier(V.cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &ib);
                VkBufferImageCopy reg{};
                reg.bufferRowLength = 0;  // tightly packed: row length = width
                reg.bufferImageHeight = 0;
                reg.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                reg.imageExtent = {c.width, c.height, 1};
                vkCmdCopyImageToBuffer(V.cb, src.img[f.buf], VK_IMAGE_LAYOUT_GENERAL, src.sc.buf, 1, &reg);
                if (has_mv) {
                    const VkBufferCopy bc{0, 0, src.mv_bytes};
                    vkCmdCopyBuffer(V.cb, src.mv[f.mv.slot], src.sm.buf, 1, &bc);
                }
                if (has_dp) {
                    const VkBufferCopy bc{0, 0, src.depth_bytes};
                    vkCmdCopyBuffer(V.cb, src.dp[f.mv.slot], src.sd.buf, 1, &bc);
                }
                VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
                mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
                vkCmdPipelineBarrier(V.cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
                VK(vkEndCommandBuffer(V.cb));
                VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
                si.commandBufferCount = 1;
                si.pCommandBuffers = &V.cb;
                VK(vkQueueSubmit(V.q, 1, &si, V.fence));
                VK(vkWaitForFences(V.dev, 1, &V.fence, VK_TRUE, UINT64_MAX));
                VK(vkResetFences(V.dev, 1, &V.fence));
                const uint64_t t1 = mono_ns();

                VkMappedMemoryRange rg[3];
                uint32_t nr = 0;
                auto inval = [&](Stage& s, bool used) {
                    if (!used || s.coherent) return;
                    rg[nr] = {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
                    rg[nr].memory = s.mem;
                    rg[nr].offset = 0;
                    rg[nr].size = VK_WHOLE_SIZE;
                    ++nr;
                };
                inval(src.sc, true);
                inval(src.sm, has_mv);
                inval(src.sd, has_dp);
                if (nr) VK(vkInvalidateMappedMemoryRanges(V.dev, nr, rg));
                FgbHeader* h = out.h;
                std::memcpy(out.base + h->color_off[slot], src.sc.ptr, src.color_bytes);
                if (has_mv) std::memcpy(out.base + h->mv_off[slot], src.sm.ptr, src.mv_bytes);
                if (has_dp) std::memcpy(out.base + h->depth_off[slot], src.sd.ptr, src.depth_bytes);
                const uint64_t t2 = mono_ns();

                // publish: seqlock as pair_tw_proto.h publish()
                const uint32_t q = __atomic_load_n(&h->seq, __ATOMIC_RELAXED);
                __atomic_store_n(&h->seq, q + 1, __ATOMIC_RELAXED);
                std::atomic_thread_fence(std::memory_order_release);
                h->slot = slot;
                h->frame_id = f.frame_id;
                h->present_ns = f.present_ns;
                h->bridge_ns = mono_ns();
                h->flags = (has_mv ? FGB_FLAG_MV : 0u) | (has_dp ? FGB_FLAG_DEPTH : 0u);
                h->jitter_x = f.mv.jitter_x;
                h->jitter_y = f.mv.jitter_y;
                h->mv_scale_x = f.mv.scale_x;
                h->mv_scale_y = f.mv.scale_y;
                h->render_w = f.mv.render_w ? f.mv.render_w : h->mv_w;
                h->render_h = f.mv.render_h ? f.mv.render_h : h->mv_h;
                std::atomic_thread_fence(std::memory_order_release);
                __atomic_store_n(&h->seq, q + 2, __ATOMIC_RELEASE);
                const uint64_t t3 = mono_ns();

                const double g = (t1 - t0) / 1e6, m = (t2 - t1) / 1e6, tt = (t3 - t0) / 1e6;
                t_gpu.push_back(g);
                t_cpy.push_back(m);
                t_tot.push_back(tt);
                ++win_frames;
                ++total_frames;
                if (a.once) {
                    all_gpu.push_back(g);
                    all_cpy.push_back(m);
                    all_tot.push_back(tt);
                    if (total_frames >= a.once) {
                        std::printf("fgbridge RESULT frames %ld | gpu copy+wait %.3f ms | memcpy %.3f ms | total %.3f ms | missed %llu | colour[0..8] ", total_frames,
                                    median(all_gpu), median(all_cpy), median(all_tot), static_cast<unsigned long long>(missed));
                        for (int i = 0; i < 8 && static_cast<uint64_t>(i) < src.color_bytes; ++i) std::printf("%02x", out.base[h->color_off[slot] + i]);
                        if (has_mv) {
                            float lo = INFINITY, hi = -INFINITY;
                            const uint16_t* hv = reinterpret_cast<const uint16_t*>(out.base + h->mv_off[slot]);
                            const uint32_t per = c.mv_bpp / 2;  // halves per pixel; x and y are the first two
                            int taken = 0;
                            for (uint64_t px = 0; taken < 4096 && px * c.mv_bpp < src.mv_bytes; ++px)
                                for (uint32_t k = 0; k < 2 && taken < 4096; ++k, ++taken) {
                                    const float v = half_to_float(hv[px * per + k]);
                                    if (v < lo) lo = v;
                                    if (v > hi) hi = v;
                                }
                            std::printf(" | mv[first %d] min %g max %g", taken, lo, hi);
                        } else {
                            std::printf(" | mv none");
                        }
                        std::printf(" | %ux%u fmt %u\n", c.width, c.height, c.format);
                        std::fflush(stdout);
                        done = true;
                        break;
                    }
                }
            }
            const uint64_t now = mono_ns();
            if (now - win_start >= static_cast<uint64_t>(a.stats_s * 1e9)) {
                const double secs = (now - win_start) / 1e9;
                const TwConfig& c = src.cfg;
                std::printf("fgbridge %.1f/s copied | gpu copy+wait %.3f ms | memcpy %.3f ms | total %.3f ms | missed %llu (source frames skipped because a copy was still running) | %ux%u fmt %u mv %ux%u bpp %u depth %d\n",
                            win_frames / secs, median(t_gpu), median(t_cpy), median(t_tot), static_cast<unsigned long long>(missed), c.width, c.height, c.format,
                            c.mv_count ? c.mv_w : 0, c.mv_count ? c.mv_h : 0, c.mv_count ? c.mv_bpp : 0, c.depth_count ? 1 : 0);
                std::fflush(stdout);
                t_gpu.clear();
                t_cpy.clear();
                t_tot.clear();
                win_frames = 0;
                win_start = now;
            }
        }
        close(sock);
        close_shm();
        if (!g_stop && !done) {
            std::fprintf(stderr, "fgbridge: the game is gone\n");
            out_close(out, true);
            free_src(src);
            if (a.exit_on_close) done = true;
        }
    }
    out_close(out, true);
    free_src(src);
    if (V.dev) {
        vkDestroyFence(V.dev, V.fence, nullptr);
        vkDestroyCommandPool(V.dev, V.cpool, nullptr);
        vkDestroyDevice(V.dev, nullptr);
    }
    if (V.inst) vkDestroyInstance(V.inst, nullptr);
    return rc;
}
