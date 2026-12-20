// Async timewarp prototype, layer side: see pair_tw_export.h. One exporter per process (the newest swapchain's buffers are the ones
// the viewer gets). Errors never reach the application: a failed allocation or submit logs one TW_ERROR line and stops exporting
// that swapchain.
#include "layer/pair/pair_tw_export.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <algorithm>
#include <condition_variable>
#include <iterator>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "common/log.h"
#include "layer/pair/pair_tw_mv.h"
#include "layer/pair/pair_tw_proto.h"

namespace wdb::pair::tw {
namespace {

using ::wdb::tw::kMagic;
using ::wdb::tw::kMaxBufs;
using ::wdb::tw::kMaxFds;
using ::wdb::tw::kNoSlot;
using ::wdb::tw::kShmPath;
using ::wdb::tw::kSockName;
using ::wdb::tw::TwConfig;
using ::wdb::tw::TwMv;
using ::wdb::tw::TwShm;

constexpr uint32_t kBufs = 3;

struct Slot {
    VkImage img = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    int fd = -1;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkSemaphore sem = VK_NULL_HANDLE;
    std::atomic<bool> busy{false};
};

struct Chain {
    DeviceData* dd = nullptr;
    VkSwapchainKHR sc = VK_NULL_HANDLE;
    uint32_t w = 0, h = 0;
    VkFormat fmt = VK_FORMAT_UNDEFINED;
    std::vector<VkImage> imgs;
    bool allocated = false, failed = false;
    uint32_t gen = 0, next = 0, family = 0;
    VkCommandPool pool = VK_NULL_HANDLE;
    uint32_t stride = 0;
    uint64_t size = 0;
    Slot slot[kBufs];
};

struct Job {
    Chain* c;
    uint32_t idx;
    uint64_t frame, ns;
    TwMv mv;              // the tap taken at this present (slot kNoSlot: none)
    uint32_t mv_set = 0;  // the buffer set that slot belongs to
};

struct Global {
    Global() { std::fill(std::begin(fds), std::end(fds), -1); }
    std::mutex mu;
    std::map<uint64_t, std::unique_ptr<Chain>> chains;  // by swapchain handle
    std::map<VkQueue, uint32_t> qfam;
    // the worker: waits each copy's fence, then publishes
    std::condition_variable cv;
    std::deque<Job> jobs;
    bool worker_up = false;
    // the server
    bool server_up = false;
    int listen_fd = -1;
    std::vector<int> clients;
    TwConfig cfg{};
    int fds[kMaxFds];  // colour fds, then motion, then depth (the config's counts); all owned by their exporters
    uint32_t mv_set = 0;       // the motion buffer set the current config announces (0: none)
    Chain* cur = nullptr;      // the chain the current config describes
    TwShm* shm = nullptr;
    uint32_t gen = 0;
    uint64_t frame = 0;
};

Global& G() {
    static Global* g = new Global;  // leaked: threads outlive static destruction
    return *g;
}

uint64_t mono_ns() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}

// ---- socket and shm ----

bool send_cfg(int sock, const TwConfig& cfg, const int* fds) {
    uint32_t nfd = 0;
    if (!::wdb::tw::cfg_fd_count(cfg, nfd) || nfd == 0 || nfd > kMaxFds) return false;
    iovec iov{const_cast<TwConfig*>(&cfg), sizeof cfg};
    char ctl[CMSG_SPACE(sizeof(int) * kMaxFds)] = {};
    msghdr m{};
    m.msg_iov = &iov;
    m.msg_iovlen = 1;
    m.msg_control = ctl;
    m.msg_controllen = CMSG_SPACE(sizeof(int) * nfd);
    cmsghdr* c = CMSG_FIRSTHDR(&m);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof(int) * nfd);
    std::memcpy(CMSG_DATA(c), fds, sizeof(int) * nfd);
    return sendmsg(sock, &m, MSG_NOSIGNAL) == static_cast<ssize_t>(sizeof cfg);
}

void accept_loop() {
    Global& g = G();
    for (;;) {
        int c = accept(g.listen_fd, nullptr, nullptr);
        if (c < 0) {
            if (errno == EINTR) continue;
            return;
        }
        std::lock_guard<std::mutex> lk(g.mu);
        if (g.cfg.magic == kMagic && !send_cfg(c, g.cfg, g.fds)) {
            close(c);
            continue;
        }
        g.clients.push_back(c);
        WDB_LOG_INFO("TW_CLIENT connected clients=%zu config_sent=%d", g.clients.size(), g.cfg.magic == kMagic ? 1 : 0);
    }
}

// g.mu held
void start_server(Global& g) {
    if (g.server_up) return;
    g.server_up = true;  // one try per process
    int fd = open(kShmPath, O_CREAT | O_RDWR | O_CLOEXEC, 0666);
    if (fd >= 0) {
        fchmod(fd, 0666);
        if (ftruncate(fd, sizeof(TwShm)) == 0) {
            void* p = mmap(nullptr, sizeof(TwShm), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            if (p != MAP_FAILED) {
                g.shm = static_cast<TwShm*>(p);
                std::memset(static_cast<void*>(g.shm), 0, sizeof(TwShm));
                g.shm->magic = kMagic;
            }
        }
        close(fd);
    }
    if (!g.shm) WDB_LOG_ERROR("TW_ERROR shm %s unavailable", kShmPath);
    std::string path;
    if (const char* d = std::getenv("XDG_RUNTIME_DIR"); d && *d) path = std::string(d) + "/" + kSockName;
    else path = "/run/user/" + std::to_string(getuid()) + "/" + kSockName;
    sockaddr_un a{};
    a.sun_family = AF_UNIX;
    if (path.size() >= sizeof a.sun_path) {
        WDB_LOG_ERROR("TW_ERROR socket path too long");
        return;
    }
    std::memcpy(a.sun_path, path.c_str(), path.size() + 1);
    unlink(path.c_str());
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s < 0 || bind(s, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 || listen(s, 4) != 0) {
        WDB_LOG_ERROR("TW_ERROR socket %s: %s", path.c_str(), std::strerror(errno));
        if (s >= 0) close(s);
        return;
    }
    g.listen_fd = s;
    std::thread(accept_loop).detach();
    WDB_LOG_INFO("TW_EXPORT socket=%s shm=%s", path.c_str(), kShmPath);
}

// ---- worker ----

void worker_loop() {
    Global& g = G();
    for (;;) {
        Job j;
        {
            std::unique_lock<std::mutex> lk(g.mu);
            g.cv.wait(lk, [&] { return !g.jobs.empty(); });
            j = g.jobs.front();
            g.jobs.pop_front();
        }
        Chain& c = *j.c;
        Slot& s = c.slot[j.idx];
        const VkuDeviceDispatchTable& t = c.dd->table;
        const VkResult r = t.WaitForFences(c.dd->device, 1, &s.fence, VK_TRUE, 1000000000ull);
        if (r == VK_SUCCESS) {
            t.ResetFences(c.dd->device, 1, &s.fence);
            std::lock_guard<std::mutex> lk(g.mu);
            if (g.shm && c.gen == g.gen) {
                // the tap's slot means something only for the set the current config announced; else this frame has no motion
                const bool mv_ok = j.mv.slot != kNoSlot && j.mv_set == g.mv_set;
                ::wdb::tw::publish(*g.shm, c.gen, j.idx, j.frame, j.ns, mv_ok ? j.mv : TwMv{});
            }
        }
        s.busy.store(false, std::memory_order_release);
    }
}

// ---- allocation ----

uint32_t find_type(const DeviceData& dd, uint32_t bits, VkMemoryPropertyFlags want) {
    InstanceData* id = find_instance(dispatch_key(dd.phys));
    if (!id) return UINT32_MAX;
    VkPhysicalDeviceMemoryProperties mp{};
    id->table.GetPhysicalDeviceMemoryProperties(dd.phys, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}

void destroy_slots(Chain& c) {
    const VkuDeviceDispatchTable& t = c.dd->table;
    VkDevice dev = c.dd->device;
    for (Slot& s : c.slot) {
        if (s.fence) t.DestroyFence(dev, s.fence, nullptr);
        if (s.sem) t.DestroySemaphore(dev, s.sem, nullptr);
        if (s.img) t.DestroyImage(dev, s.img, nullptr);
        if (s.mem) t.FreeMemory(dev, s.mem, nullptr);
        if (s.fd >= 0) close(s.fd);
        s.fence = VK_NULL_HANDLE;
        s.sem = VK_NULL_HANDLE;
        s.img = VK_NULL_HANDLE;
        s.mem = VK_NULL_HANDLE;
        s.fd = -1;
    }
    if (c.pool) t.DestroyCommandPool(dev, c.pool, nullptr);
    c.pool = VK_NULL_HANDLE;
}

bool allocate(Chain& c, uint32_t family) {
    DeviceData& dd = *c.dd;
    const VkuDeviceDispatchTable& t = dd.table;
    VkDevice dev = dd.device;
    if (!t.GetMemoryFdKHR) return false;
    uint32_t n = 0;
    t.GetSwapchainImagesKHR(dev, c.sc, &n, nullptr);
    c.imgs.resize(n);
    t.GetSwapchainImagesKHR(dev, c.sc, &n, c.imgs.data());
    c.imgs.resize(n);
    c.family = family;
    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = family;
    if (t.CreateCommandPool(dev, &pci, nullptr, &c.pool) != VK_SUCCESS) return false;
    for (Slot& s : c.slot) {
        VkExternalMemoryImageCreateInfo ext{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
        ext.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ici.pNext = &ext;
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = c.fmt;
        ici.extent = {c.w, c.h, 1};
        ici.mipLevels = 1;
        ici.arrayLayers = 1;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_LINEAR;
        ici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (t.CreateImage(dev, &ici, nullptr, &s.img) != VK_SUCCESS) return false;
        VkMemoryRequirements mr{};
        t.GetImageMemoryRequirements(dev, s.img, &mr);
        // System memory (GTT) first: the viewer's card reaches it as a peer; VRAM only if the device has no such type
        uint32_t ty = find_type(dd, mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (ty == UINT32_MAX) ty = find_type(dd, mr.memoryTypeBits, 0);
        if (ty == UINT32_MAX) return false;
        VkExportMemoryAllocateInfo ex{VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO};
        ex.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.pNext = &ex;
        mai.allocationSize = mr.size;
        mai.memoryTypeIndex = ty;
        if (t.AllocateMemory(dev, &mai, nullptr, &s.mem) != VK_SUCCESS) return false;
        if (t.BindImageMemory(dev, s.img, s.mem, 0) != VK_SUCCESS) return false;
        VkMemoryGetFdInfoKHR gi{VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR};
        gi.memory = s.mem;
        gi.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        if (t.GetMemoryFdKHR(dev, &gi, &s.fd) != VK_SUCCESS) return false;
        VkImageSubresource sub{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};
        VkSubresourceLayout sl{};
        t.GetImageSubresourceLayout(dev, s.img, &sub, &sl);
        c.stride = static_cast<uint32_t>(sl.rowPitch);
        c.size = mr.size;
        VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        cai.commandPool = c.pool;
        cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cai.commandBufferCount = 1;
        if (t.AllocateCommandBuffers(dev, &cai, &s.cb) != VK_SUCCESS) return false;
        if (dd.set_loader_data) dd.set_loader_data(dev, s.cb);
        VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        if (t.CreateFence(dev, &fci, nullptr, &s.fence) != VK_SUCCESS) return false;
        if (t.CreateSemaphore(dev, &sci, nullptr, &s.sem) != VK_SUCCESS) return false;
    }
    return true;
}

// Publishes the new buffers to the connected viewers. g.mu held.
void announce(Global& g, Chain& c) {
    c.gen = ++g.gen;
    g.cur = &c;
    g.cfg = TwConfig{};
    g.cfg.magic = kMagic;
    g.cfg.gen = c.gen;
    g.cfg.nbuf = kBufs;
    g.cfg.width = c.w;
    g.cfg.height = c.h;
    g.cfg.format = static_cast<uint32_t>(c.fmt);
    g.cfg.stride = c.stride;
    g.cfg.modifier = 0;
    g.cfg.size = c.size;
    for (uint32_t i = 0; i < kBufs; ++i) g.fds[i] = c.slot[i].fd;
    // WDB_TW_MV=1: the motion and depth rings, if the game has produced a tap yet (pair_tw_mv.cpp); their fds follow the colour fds
    g.mv_set = 0;
    MvDesc md;
    if (mv_enabled() && mv_describe(*c.dd, md)) {
        g.mv_set = md.set_id;
        g.cfg.mv_count = g.cfg.depth_count = md.count;
        g.cfg.mv_w = md.w;
        g.cfg.mv_h = md.h;
        g.cfg.mv_bpp = md.mv_bpp;
        g.cfg.mv_format = md.mv_format;
        g.cfg.depth_bpp = md.depth_bpp;
        g.cfg.depth_format = md.depth_format;
        g.cfg.mv_size = md.mv_size;
        g.cfg.depth_size = md.depth_size;
        for (uint32_t i = 0; i < md.count; ++i) {
            g.fds[kBufs + i] = md.mv_fd[i];
            g.fds[kBufs + md.count + i] = md.depth_fd[i];
        }
    }
    if (g.shm) ::wdb::tw::publish(*g.shm, c.gen, 0, 0, 0);  // frame_id 0: nothing yet
    for (size_t i = 0; i < g.clients.size();) {
        if (send_cfg(g.clients[i], g.cfg, g.fds)) ++i;
        else {
            close(g.clients[i]);
            g.clients.erase(g.clients.begin() + static_cast<long>(i));
        }
    }
    WDB_LOG_INFO("TW_BUFFERS gen=%u %ux%u format=%u stride=%u size=%llu bufs=%u mv=%u x %ux%u bpp=%u clients=%zu", c.gen, c.w, c.h, g.cfg.format, c.stride,
                 static_cast<unsigned long long>(c.size), kBufs, g.cfg.mv_count, g.cfg.mv_w, g.cfg.mv_h, g.cfg.mv_bpp, g.clients.size());
}

void barrier(const VkuDeviceDispatchTable& t, VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to, VkAccessFlags sa,
             VkAccessFlags da) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = sa;
    b.dstAccessMask = da;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    t.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
}

thread_local std::vector<VkPipelineStageFlags> t_stages;

}  // namespace

bool enabled() {
    static const bool on = [] {
        const char* e = std::getenv("WDB_TW_EXPORT");
        const bool v = e && e[0] == '1';
        if (v) WDB_LOG_INFO("TW_EXPORT on (WDB_TW_EXPORT=1)");
        return v;
    }();
    return on;
}

const VkDeviceCreateInfo* prepare_device_create(const VkDeviceCreateInfo* ci, VkDeviceCreateInfo& info, std::vector<const char*>& exts) {
    if (!ci) return ci;
    exts.assign(ci->ppEnabledExtensionNames, ci->ppEnabledExtensionNames + ci->enabledExtensionCount);
    for (const char* want : {VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME, VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
                             VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME}) {
        bool have = false;
        for (const char* e : exts) have = have || !std::strcmp(e, want);
        if (!have) exts.push_back(want);
    }
    info = *ci;
    info.enabledExtensionCount = static_cast<uint32_t>(exts.size());
    info.ppEnabledExtensionNames = exts.data();
    return &info;
}

void note_queue(DeviceData&, VkQueue q, uint32_t family) {
    Global& g = G();
    std::lock_guard<std::mutex> lk(g.mu);
    g.qfam[q] = family;
}

void patch_swapchain(VkSwapchainCreateInfoKHR& ci) { ci.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT; }

void note_swapchain(DeviceData& dd, VkSwapchainKHR sc, const VkSwapchainCreateInfoKHR& ci) {
    Global& g = G();
    auto c = std::make_unique<Chain>();
    c->dd = &dd;
    c->sc = sc;
    c->w = ci.imageExtent.width;
    c->h = ci.imageExtent.height;
    c->fmt = ci.imageFormat;
    std::lock_guard<std::mutex> lk(g.mu);
    g.chains[reinterpret_cast<uint64_t>(sc)] = std::move(c);
}

void on_swapchain_destroy(DeviceData& dd, VkSwapchainKHR sc) {
    Global& g = G();
    std::unique_ptr<Chain> c;
    {
        std::lock_guard<std::mutex> lk(g.mu);
        auto it = g.chains.find(reinterpret_cast<uint64_t>(sc));
        if (it == g.chains.end()) return;
        c = std::move(it->second);
        g.chains.erase(it);
        if (g.cur == c.get()) g.cur = nullptr;
        // a viewer must not be left holding the destroyed chain's frames
        if (g.cfg.gen == c->gen && c->allocated) {
            g.cfg = TwConfig{};
            g.mv_set = 0;
            if (g.shm) ::wdb::tw::publish(*g.shm, 0, 0, 0, 0);
        }
    }
    for (int i = 0; i < 1000; ++i) {  // the worker finishes its jobs (each waits its fence at most a second)
        bool busy = false;
        for (Slot& s : c->slot) busy = busy || s.busy.load(std::memory_order_acquire);
        if (!busy) break;
        usleep(1000);
    }
    dd.table.DeviceWaitIdle(dd.device);
    if (c->allocated || c->pool) destroy_slots(*c);
}

void on_device_destroying(DeviceData& dd) {
    Global& g = G();
    std::vector<VkSwapchainKHR> mine;
    {
        std::lock_guard<std::mutex> lk(g.mu);
        for (auto& kv : g.chains)
            if (kv.second->dd == &dd) mine.push_back(kv.second->sc);
    }
    for (VkSwapchainKHR sc : mine) on_swapchain_destroy(dd, sc);
    if (mv_enabled()) {
        {
            std::lock_guard<std::mutex> lk(g.mu);
            if (g.cfg.mv_count && !g.cur) g.cfg = TwConfig{};  // its fds are about to be closed
        }
        mv_on_device_destroying(dd);
    }
}

void reannounce(DeviceData& dd) {
    Global& g = G();
    std::lock_guard<std::mutex> lk(g.mu);
    // Only once the colour side has been announced (the first present): until then announce() reads the set itself.
    if (!g.cur || g.cur->dd != &dd || !g.cur->allocated || g.cfg.magic != kMagic) return;
    announce(g, *g.cur);
}

bool before_present(DeviceData& dd, VkQueue q, VkPresentInfoKHR& x) {
    if (!x.swapchainCount || !x.pSwapchains || !x.pImageIndices || !x.waitSemaphoreCount) return false;
    Global& g = G();
    Chain* c = nullptr;
    uint32_t family = 0;
    uint64_t frame = 0;
    {
        std::lock_guard<std::mutex> lk(g.mu);
        auto it = g.chains.find(reinterpret_cast<uint64_t>(x.pSwapchains[0]));
        if (it == g.chains.end() || it->second->failed) return false;
        c = it->second.get();
        auto qf = g.qfam.find(q);
        if (qf == g.qfam.end()) return false;
        family = qf->second;
        start_server(g);
        if (!g.worker_up) {
            g.worker_up = true;
            std::thread(worker_loop).detach();
        }
        frame = ++g.frame;
    }
    const uint64_t ns = mono_ns();
    const VkuDeviceDispatchTable& t = dd.table;
    if (!c->allocated) {
        const bool ok = allocate(*c, family);
        std::lock_guard<std::mutex> lk(g.mu);
        if (!ok) {
            c->failed = true;
            WDB_LOG_ERROR("TW_ERROR buffer allocation failed (swapchain %ux%u format %d): export off for it", c->w, c->h,
                          static_cast<int>(c->fmt));
            return false;
        }
        c->allocated = true;
        announce(g, *c);
    }
    const uint32_t idx = x.pImageIndices[0];
    if (idx >= c->imgs.size()) return false;
    Slot& s = c->slot[c->next];
    if (s.busy.load(std::memory_order_acquire)) return false;  // the viewer side is behind: drop this frame's export
    const uint32_t slot_i = c->next;
    // The motion tap for this frame: the newest one recorded since the last exported present (none: this frame publishes "none")
    TwMv tw_mv;
    uint32_t tw_mv_set = 0;
    if (mv_enabled()) {
        MvTap tap;
        if (mv_take_tap(dd, tap)) {
            const WdbMvTapMarker& k = tap.marker;
            tw_mv.slot = tap.slot;
            tw_mv.frame = k.frame;
            tw_mv.flags = k.flags;
            tw_mv.render_w = k.render_w;
            tw_mv.render_h = k.render_h;
            tw_mv.out_w = k.out_w;
            tw_mv.out_h = k.out_h;
            tw_mv.jitter_x = k.jitter_x;
            tw_mv.jitter_y = k.jitter_y;
            tw_mv.scale_x = k.mv_scale_x;
            tw_mv.scale_y = k.mv_scale_y;
            tw_mv_set = tap.set_id;
        }
    }
    VkCommandBuffer cb = s.cb;
    t.ResetCommandBuffer(cb, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    t.BeginCommandBuffer(cb, &bi);
    VkImage src = c->imgs[idx];
    barrier(t, cb, src, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_MEMORY_WRITE_BIT,
            VK_ACCESS_TRANSFER_READ_BIT);
    barrier(t, cb, s.img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
    VkImageCopy r{};
    r.srcSubresource = r.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.extent = {c->w, c->h, 1};
    t.CmdCopyImage(cb, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
    barrier(t, cb, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_ACCESS_TRANSFER_READ_BIT, 0);
    barrier(t, cb, s.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_TRANSFER_WRITE_BIT, 0);
    t.EndCommandBuffer(cb);
    t_stages.assign(x.waitSemaphoreCount, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.waitSemaphoreCount = x.waitSemaphoreCount;
    si.pWaitSemaphores = x.pWaitSemaphores;
    si.pWaitDstStageMask = t_stages.data();
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cb;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &s.sem;
    if (t.QueueSubmit(q, 1, &si, s.fence) != VK_SUCCESS) {
        c->failed = true;
        WDB_LOG_ERROR("TW_ERROR copy submit failed: export off for this swapchain");
        return false;
    }
    s.busy.store(true, std::memory_order_release);
    c->next = (c->next + 1) % kBufs;
    {
        std::lock_guard<std::mutex> lk(g.mu);
        g.jobs.push_back(Job{c, slot_i, frame, ns, tw_mv, tw_mv_set});
    }
    g.cv.notify_one();
    x.waitSemaphoreCount = 1;
    x.pWaitSemaphores = &s.sem;
    return true;
}

}  // namespace wdb::pair::tw
