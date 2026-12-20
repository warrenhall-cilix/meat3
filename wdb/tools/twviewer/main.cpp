// twviewer: async timewarp prototype viewer (see src/layer/pair/pair_tw_export.h for the other half).
// Runs on the card that is to do the warp (default 0000:07:00.0), imports the layer's dma-bufs (or copies them through a host-visible
// buffer when the import fails), and on every vblank (FIFO) draws the newest frame through the homography H = K R(dyaw,dpitch) K^-1,
// with dyaw / dpitch from the mouse (evdev, read only, never grabbed) since the frame's present time minus a tunable offset.
// --mv (WDB_TW_MV=1 on the layer): with the game's own motion vectors the frame generation skips its motion estimation, see fg_mv.comp.
// Keys: W warp on/off, [ and ] offset -/+ 1 ms, Esc quit.
#include <SDL.h>
#include <SDL_syswm.h>
#include <SDL_vulkan.h>
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/shape.h>
#include <dirent.h>
#include <fcntl.h>
#include <glob.h>
#include <linux/dma-buf.h>
#include <linux/input.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "layer/pair/pair_tw_proto.h"
#include "twmath.h"

namespace {
const uint32_t kVertSpv[] =
#include "tw.vert.inc"
    ;
const uint32_t kFragSpv[] =
#include "tw.frag.inc"
    ;
const uint32_t kLumaSpv[] =
#include "fg_luma.comp.inc"
    ;
const uint32_t kMeSpv[] =
#include "fg_me.comp.inc"
    ;
const uint32_t kMedianSpv[] =
#include "fg_median.comp.inc"
    ;
const uint32_t kWarpSpv[] =
#include "fg_warp.comp.inc"
    ;
const uint32_t kRefineSpv[] =
#include "fg_refine.comp.inc"
    ;
const uint32_t kMvSpv[] =
#include "fg_mv.comp.inc"
    ;

using namespace wdb::tw;

#define VK(x)                                                                                     \
    do {                                                                                          \
        VkResult r_ = (x);                                                                        \
        if (r_ != VK_SUCCESS) {                                                                   \
            std::fprintf(stderr, "twviewer: %s failed: %d (%s:%d)\n", #x, static_cast<int>(r_), __FILE__, __LINE__); \
            std::exit(1);                                                                         \
        }                                                                                         \
    } while (0)

uint64_t mono_ns() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}

struct Args {
    std::string pci = "0000:07:00.0";
    double fov = 90, rad_per_count = 0.0005, offset_ms = 0;
    bool rad_given = false;  // --rad-per-count on the command line: no calibration from the game's motion (--fg-warp)
    std::string mouse_dev;
    std::string fg = "off";  // off | blend | me
    std::string present_mode = "fifo";
    bool unlocked = false;  // --unlocked: make every frame of the multiplier, also past the display's refresh rate (which still shows only its own rate)
    int fg_mult = 2, fg_quality = 2;
    bool fg_warp = false;  // --fg-warp: the mouse warp on top of frame generation (F8 toggles it)
    std::string osd_file;      // --osd-file PATH: "Generated fps" / "Shown fps" lines for meat3's MangoHud rows, once a second
    std::string follow_title;  // --follow-title P: the overlay is shown only while the focused window's title starts with P
    bool override_redirect = false;  // --override-redirect: unmanaged overlay (above a fullscreen game, but breaks its mouse lock)
    int passthrough = -1;  // -1: on whenever --fg is not off
    bool windowed = false, no_mouse = false, list = false, force_copy = false;
    int display = 0;
    std::string mv = "auto";  // off | on | auto: the game's motion vectors for --fg me (see mv_decide in twmath.h)
    double mv_sign = 1;       // --mv-sign: +1 = the contract (previous = current + motion), -1 flips it
    bool mv_debug = false;    // --mv-debug: draw the vector field as colours instead of the frame
};

// ---------------------------------------------------------------- mouse
struct MouseEv {
    uint64_t ns;
    int dx, dy;
};
std::mutex g_mouse_mu;
std::deque<MouseEv> g_mouse;

void mouse_thread(std::vector<int> fds) {
    input_event ev[64];
    std::vector<int> dx(fds.size(), 0), dy(fds.size(), 0);
    std::vector<pollfd> pf;
    for (int fd : fds) pf.push_back({fd, POLLIN, 0});
    for (;;) {
        if (poll(pf.data(), pf.size(), -1) < 0 && errno != EINTR) return;
        for (size_t d = 0; d < pf.size(); ++d) {
            if (!(pf[d].revents & POLLIN)) continue;
            const ssize_t n = read(pf[d].fd, ev, sizeof ev);
            if (n <= 0) {
                if (n < 0 && errno == EINTR) continue;
                std::fprintf(stderr, "twviewer: mouse fd %d ended (%s)\n", pf[d].fd, std::strerror(errno));
                pf[d].fd = -1;  // poll ignores negative fds
                continue;
            }
            for (size_t i = 0; i < static_cast<size_t>(n) / sizeof(input_event); ++i) {
                if (ev[i].type == EV_REL && ev[i].code == REL_X) dx[d] += ev[i].value;
                else if (ev[i].type == EV_REL && ev[i].code == REL_Y) dy[d] += ev[i].value;
                else if (ev[i].type == EV_SYN && ev[i].code == SYN_REPORT && (dx[d] || dy[d])) {
                    // the device clock is CLOCK_MONOTONIC (EVIOCSCLOCKID below)
                    const uint64_t ns = static_cast<uint64_t>(ev[i].time.tv_sec) * 1000000000ull + static_cast<uint64_t>(ev[i].time.tv_usec) * 1000ull;
                    std::lock_guard<std::mutex> lk(g_mouse_mu);
                    g_mouse.push_back({ns, dx[d], dy[d]});
                    while (!g_mouse.empty() && g_mouse.front().ns + 3000000000ull < ns) g_mouse.pop_front();
                    dx[d] = dy[d] = 0;
                }
            }
        }
    }
}

// Opens --mouse-dev PATH, or every /dev/input/by-id/*-event-mouse; the counts of all of them are summed.
bool start_mouse(const std::string& only) {
    std::vector<std::string> paths;
    if (!only.empty()) paths.push_back(only);
    else {
        glob_t g{};
        if (glob("/dev/input/by-id/*-event-mouse", 0, nullptr, &g) == 0)
            for (size_t i = 0; i < g.gl_pathc; ++i) paths.push_back(g.gl_pathv[i]);
        globfree(&g);
    }
    if (paths.empty()) {
        std::fprintf(stderr, "twviewer: no /dev/input/by-id/*-event-mouse device (use --mouse-dev PATH, or --no-mouse)\n");
        return false;
    }
    std::vector<int> fds;
    bool denied = false;
    for (const std::string& path : paths) {
        const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            denied = denied || errno == EACCES;
            std::fprintf(stderr, "twviewer: cannot open %s: %s\n", path.c_str(), std::strerror(errno));
            continue;
        }
        int clk = CLOCK_MONOTONIC;
        if (ioctl(fd, EVIOCSCLOCKID, &clk) != 0) std::fprintf(stderr, "twviewer: warning: EVIOCSCLOCKID failed on %s, times may not match the layer's clock\n", path.c_str());
        std::fprintf(stderr, "twviewer: mouse open: %s (not grabbed)\n", path.c_str());
        fds.push_back(fd);
    }
    if (fds.empty()) {
        if (denied) std::fprintf(stderr, "twviewer: permission denied: this user is not in the 'input' group. Ask the machine's owner to add them (or run with --no-mouse).\n");
        return false;
    }
    std::thread(mouse_thread, fds).detach();
    return true;
}

// F9 / F10 / F11 (fg on/off, multiplier, quality) from the keyboards' evdev nodes: read only, never grabbed, so the game keeps the keys too.
std::atomic<int> g_key_warp{0};  // F8: the warp on top of frame generation
std::atomic<int> g_key_fg{0}, g_key_mult{0}, g_key_q{0};  // press counters

void kbd_thread(std::vector<int> fds) {
    input_event ev[64];
    std::vector<pollfd> pf;
    for (int fd : fds) pf.push_back({fd, POLLIN, 0});
    for (;;) {
        if (poll(pf.data(), pf.size(), -1) < 0 && errno != EINTR) return;
        for (pollfd& p : pf) {
            if (!(p.revents & POLLIN)) continue;
            const ssize_t n = read(p.fd, ev, sizeof ev);
            if (n <= 0) {
                if (n < 0 && errno == EINTR) continue;
                p.fd = -1;
                continue;
            }
            for (size_t i = 0; i < static_cast<size_t>(n) / sizeof(input_event); ++i) {
                if (ev[i].type != EV_KEY || ev[i].value != 1) continue;  // presses only (no autorepeat)
                if (ev[i].code == KEY_F8) ++g_key_warp;
                else if (ev[i].code == KEY_F9) ++g_key_fg;
                else if (ev[i].code == KEY_F10) ++g_key_mult;
                else if (ev[i].code == KEY_F11) ++g_key_q;
            }
        }
    }
}

bool start_keys() {
    glob_t g{};
    std::vector<int> fds;
    if (glob("/dev/input/by-id/*-event-kbd", 0, nullptr, &g) == 0)
        for (size_t i = 0; i < g.gl_pathc; ++i) {
            const int fd = open(g.gl_pathv[i], O_RDONLY | O_CLOEXEC);
            if (fd < 0) {
                std::fprintf(stderr, "twviewer: cannot open %s: %s%s\n", g.gl_pathv[i], std::strerror(errno),
                             errno == EACCES ? " (not in the 'input' group?)" : "");
                continue;
            }
            int clk = CLOCK_MONOTONIC;
            ioctl(fd, EVIOCSCLOCKID, &clk);
            std::fprintf(stderr, "twviewer: keyboard open: %s (not grabbed; F9 fg on/off, F10 multiplier, F11 quality)\n", g.gl_pathv[i]);
            fds.push_back(fd);
        }
    globfree(&g);
    if (fds.empty()) {
        std::fprintf(stderr, "twviewer: no keyboard node opened: the F9/F10/F11 keys will not work\n");
        return false;
    }
    std::thread(kbd_thread, fds).detach();
    return true;
}

// Counts since `since_ns`.
void mouse_since(uint64_t since_ns, double& sx, double& sy) {
    sx = sy = 0;
    std::lock_guard<std::mutex> lk(g_mouse_mu);
    for (auto it = g_mouse.rbegin(); it != g_mouse.rend() && it->ns >= since_ns; ++it) {
        sx += it->dx;
        sy += it->dy;
    }
}

// ---------------------------------------------------------------- the layer's socket
std::mutex g_cfg_mu;
bool g_cfg_new = false;
TwConfig g_cfg{};
int g_fds[kMaxFds];

std::atomic<uint64_t> g_lost_ns{0};  // when the layer connection was lost after having been up (0: up, or never up)
uint64_t mono_ns_early() {
    timespec t{};
    clock_gettime(CLOCK_MONOTONIC, &t);
    return static_cast<uint64_t>(t.tv_sec) * 1000000000ull + static_cast<uint64_t>(t.tv_nsec);
}
int x_ignore_error(Display*, XErrorEvent*) { return 0; }
// Is the focused window one whose title starts with `prefix`? (Xwayland: _NET_ACTIVE_WINDOW is None while a Wayland-native
// window has the focus, which counts as "no".) The window may vanish between the two requests, hence the error handler.
bool x_active_title_is(Display* d, const std::string& prefix) {
    bool yes = false;
    XSync(d, False);
    const XErrorHandler old = XSetErrorHandler(x_ignore_error);
    Atom type = 0;
    int fmt = 0;
    unsigned long n = 0, left = 0;
    unsigned char* data = nullptr;
    Window w = 0;
    if (XGetWindowProperty(d, DefaultRootWindow(d), XInternAtom(d, "_NET_ACTIVE_WINDOW", False), 0, 1, False, XA_WINDOW, &type, &fmt, &n, &left,
                           &data) == Success && data) {
        if (n == 1 && fmt == 32) w = static_cast<Window>(*reinterpret_cast<unsigned long*>(data));
        XFree(data);
    }
    if (w) {
        data = nullptr;
        if (XGetWindowProperty(d, w, XInternAtom(d, "_NET_WM_NAME", False), 0, 256, False, XInternAtom(d, "UTF8_STRING", False), &type, &fmt, &n,
                               &left, &data) == Success && data) {
            yes = fmt == 8 && std::string(reinterpret_cast<char*>(data), n).rfind(prefix, 0) == 0;
            XFree(data);
        } else {
            char* name = nullptr;
            if (XFetchName(d, w, &name) && name) {
                yes = std::string(name).rfind(prefix, 0) == 0;
                XFree(name);
            }
        }
    }
    XSync(d, False);
    XSetErrorHandler(old);
    return yes;
}

// To the top of its layer (keep-above: over the panel). Both ways of asking: the plain raise, and the EWMH restack with the "pager"
// source indication, which a window manager honours even from a window that is not the active one.
void x_raise(Display* d, Window w) {
    XRaiseWindow(d, w);
    XEvent ev{};
    ev.xclient.type = ClientMessage;
    ev.xclient.window = w;
    ev.xclient.message_type = XInternAtom(d, "_NET_RESTACK_WINDOW", False);
    ev.xclient.format = 32;
    ev.xclient.data.l[0] = 2;      // source: pager
    ev.xclient.data.l[1] = None;   // no sibling
    ev.xclient.data.l[2] = Above;
    XSendEvent(d, DefaultRootWindow(d), False, SubstructureRedirectMask | SubstructureNotifyMask, &ev);
    XFlush(d);
}

void recv_thread() {
    std::string path;
    if (const char* d = std::getenv("XDG_RUNTIME_DIR"); d && *d) path = std::string(d) + "/" + kSockName;
    else path = "/run/user/" + std::to_string(getuid()) + "/" + kSockName;
    bool said = false;
    for (;;) {
        const int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        sockaddr_un a{};
        a.sun_family = AF_UNIX;
        std::snprintf(a.sun_path, sizeof a.sun_path, "%s", path.c_str());
        if (connect(s, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) {
            if (!said) std::fprintf(stderr, "twviewer: waiting for the layer at %s (WDB_TW_EXPORT=1 on the game)\n", path.c_str());
            said = true;
            close(s);
            usleep(500000);
            continue;
        }
        said = false;
        std::fprintf(stderr, "twviewer: connected to %s\n", path.c_str());
        g_lost_ns.store(0);
        for (;;) {
            TwConfig c{};
            iovec iov{&c, sizeof c};
            char ctl[CMSG_SPACE(sizeof(int) * kMaxFds)] = {};
            msghdr m{};
            m.msg_iov = &iov;
            m.msg_iovlen = 1;
            m.msg_control = ctl;
            m.msg_controllen = sizeof ctl;
            const ssize_t n = recvmsg(s, &m, MSG_CMSG_CLOEXEC);
            if (n != static_cast<ssize_t>(sizeof c) || c.magic != kMagic) break;
            int fds[kMaxFds];
            for (int& f : fds) f = -1;
            uint32_t nf = 0, need = 0;
            for (cmsghdr* h = CMSG_FIRSTHDR(&m); h; h = CMSG_NXTHDR(&m, h))
                if (h->cmsg_level == SOL_SOCKET && h->cmsg_type == SCM_RIGHTS) {
                    nf = static_cast<uint32_t>((h->cmsg_len - CMSG_LEN(0)) / sizeof(int));
                    std::memcpy(fds, CMSG_DATA(h), sizeof(int) * std::min<uint32_t>(nf, kMaxFds));
                }
            if (!cfg_fd_count(c, need) || nf < need || need == 0) {  // the colour fds, then the motion and depth fds (TwConfig)
                for (int f : fds) if (f >= 0) close(f);
                break;
            }
            std::lock_guard<std::mutex> lk(g_cfg_mu);
            if (g_cfg_new)
                for (int fd : g_fds) if (fd >= 0) close(fd);
            g_cfg = c;
            std::memcpy(g_fds, fds, sizeof g_fds);
            g_cfg_new = true;
        }
        std::fprintf(stderr, "twviewer: layer connection lost\n");
        g_lost_ns.store(mono_ns_early());
        close(s);
    }
}

// ---------------------------------------------------------------- Vulkan
struct Src {  // what the shader samples
    VkImage img[kMaxBufs] = {};
    VkDeviceMemory mem[kMaxBufs] = {};
    VkImageView view[kMaxBufs] = {};
    VkDescriptorSet set[kMaxBufs] = {};
    uint32_t n = 0, w = 0, h = 0, gen = 0, format = 0;
    bool copy = false;  // fallback: one device image fed from the dma-bufs through `stage`
    VkBuffer stage = VK_NULL_HANDLE;
    VkDeviceMemory stage_mem = VK_NULL_HANDLE;
    void* stage_ptr = nullptr;
    void* map[kMaxBufs] = {};
    uint64_t map_size = 0;
    uint32_t stride = 0;
};

struct Vk {
    VkInstance inst{};
    VkPhysicalDevice pd{};
    VkDevice dev{};
    VkQueue q{};
    uint32_t qf = 0;
    VkSurfaceKHR surf{};
    VkSwapchainKHR sc{};
    VkPresentModeKHR present_mode = VK_PRESENT_MODE_FIFO_KHR;
    int short_rows = 0;  // rows of the monitor the overlay leaves free at the bottom
    VkFormat sc_fmt{};
    VkExtent2D ext{};
    std::vector<VkImage> sc_img;
    std::vector<VkImageView> sc_view;
    VkDescriptorSetLayout dsl{};
    VkPipelineLayout pl{};
    VkPipeline pipe{};
    VkSampler samp{};
    VkDescriptorPool dpool{};
    VkCommandPool cpool{};
    static constexpr int kFif = 2;
    VkCommandBuffer cb[kFif]{};
    VkFence fence[kFif]{};
    VkSemaphore acq[kFif]{};
    std::vector<VkSemaphore> rel;  // per swapchain image
    VkPhysicalDeviceMemoryProperties mp{};
    PFN_vkGetMemoryFdPropertiesKHR get_fd_props = nullptr;
} V;

uint32_t mem_type(uint32_t bits, VkMemoryPropertyFlags want) {
    for (uint32_t i = 0; i < V.mp.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (V.mp.memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}

VkFormat twin(VkFormat f) {  // the UNORM twin of an sRGB format: the bytes pass through untouched
    switch (f) {
        case VK_FORMAT_B8G8R8A8_SRGB: return VK_FORMAT_B8G8R8A8_UNORM;
        case VK_FORMAT_R8G8B8A8_SRGB: return VK_FORMAT_R8G8B8A8_UNORM;
        default: return f;
    }
}

void free_src(Src& s) {
    if (V.dev) vkDeviceWaitIdle(V.dev);
    for (uint32_t i = 0; i < kMaxBufs; ++i) {
        if (s.view[i]) vkDestroyImageView(V.dev, s.view[i], nullptr);
        if (s.img[i]) vkDestroyImage(V.dev, s.img[i], nullptr);
        if (s.mem[i]) vkFreeMemory(V.dev, s.mem[i], nullptr);
        if (s.map[i]) munmap(s.map[i], s.map_size);
    }
    if (s.stage) vkDestroyBuffer(V.dev, s.stage, nullptr);
    if (s.stage_mem) vkFreeMemory(V.dev, s.stage_mem, nullptr);
    if (V.dpool) vkResetDescriptorPool(V.dev, V.dpool, 0);
    s = Src{};
}

VkImageView make_view(VkImage img, VkFormat f) {
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = img;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = f;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageView v;
    VK(vkCreateImageView(V.dev, &vi, nullptr, &v));
    return v;
}

void make_set(Src& s, uint32_t i) {
    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = V.dpool;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &V.dsl;
    VK(vkAllocateDescriptorSets(V.dev, &ai, &s.set[i]));
    VkDescriptorImageInfo di{V.samp, s.view[i], VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.dstSet = s.set[i];
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    w.pImageInfo = &di;
    vkUpdateDescriptorSets(V.dev, 1, &w, 0, nullptr);
}

// One-off command buffer: images to GENERAL.
void to_general(VkImage* imgs, uint32_t n) {
    VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ai.commandPool = V.cpool;
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 1;
    VkCommandBuffer cb;
    VK(vkAllocateCommandBuffers(V.dev, &ai, &cb));
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cb, &bi);
    for (uint32_t i = 0; i < n; ++i) {
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = imgs[i];
        b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    }
    vkEndCommandBuffer(cb);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cb;
    VK(vkQueueSubmit(V.q, 1, &si, VK_NULL_HANDLE));
    vkQueueWaitIdle(V.q);
    vkFreeCommandBuffers(V.dev, V.cpool, 1, &cb);
}

bool import_bufs(Src& s, const TwConfig& c, const int* fds) {
    VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    VkExternalMemoryImageCreateInfo ext{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
    ext.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    const VkFormat f = static_cast<VkFormat>(c.format);
    ici.pNext = &ext;
    ici.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = f;
    ici.extent = {c.width, c.height, 1};
    ici.mipLevels = ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_LINEAR;
    ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    for (uint32_t i = 0; i < c.nbuf; ++i) {
        if (vkCreateImage(V.dev, &ici, nullptr, &s.img[i]) != VK_SUCCESS) return false;
        VkMemoryRequirements mr;
        vkGetImageMemoryRequirements(V.dev, s.img[i], &mr);
        VkMemoryFdPropertiesKHR fp{VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR};
        if (!V.get_fd_props || V.get_fd_props(V.dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, fds[i], &fp) != VK_SUCCESS) return false;
        const uint32_t ty = mem_type(mr.memoryTypeBits & fp.memoryTypeBits, 0);
        if (ty == UINT32_MAX) return false;
        const int dupfd = dup(fds[i]);
        VkImportMemoryFdInfoKHR imp{VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR};
        imp.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        imp.fd = dupfd;
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.pNext = &imp;
        mai.allocationSize = mr.size;
        mai.memoryTypeIndex = ty;
        if (vkAllocateMemory(V.dev, &mai, nullptr, &s.mem[i]) != VK_SUCCESS) {
            close(dupfd);
            return false;
        }
        if (vkBindImageMemory(V.dev, s.img[i], s.mem[i], 0) != VK_SUCCESS) return false;
        s.view[i] = make_view(s.img[i], twin(f));
        make_set(s, i);
    }
    to_general(s.img, c.nbuf);
    return true;
}

void copy_setup(Src& s, const TwConfig& c, const int* fds) {
    s.copy = true;
    s.map_size = c.size;
    s.stride = c.stride;
    for (uint32_t i = 0; i < c.nbuf; ++i) {
        s.map[i] = mmap(nullptr, c.size, PROT_READ, MAP_SHARED, fds[i], 0);
        if (s.map[i] == MAP_FAILED) {
            s.map[i] = nullptr;
            std::fprintf(stderr, "twviewer: cannot mmap the dma-buf either (%s): nothing to show\n", std::strerror(errno));
            std::exit(1);
        }
    }
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = static_cast<uint64_t>(c.stride) * c.height;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    VK(vkCreateBuffer(V.dev, &bi, nullptr, &s.stage));
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(V.dev, s.stage, &mr);
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VK(vkAllocateMemory(V.dev, &mai, nullptr, &s.stage_mem));
    VK(vkBindBufferMemory(V.dev, s.stage, s.stage_mem, 0));
    VK(vkMapMemory(V.dev, s.stage_mem, 0, VK_WHOLE_SIZE, 0, &s.stage_ptr));
    VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = twin(static_cast<VkFormat>(c.format));
    ici.extent = {c.width, c.height, 1};
    ici.mipLevels = ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VK(vkCreateImage(V.dev, &ici, nullptr, &s.img[0]));
    vkGetImageMemoryRequirements(V.dev, s.img[0], &mr);
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VK(vkAllocateMemory(V.dev, &mai, nullptr, &s.mem[0]));
    VK(vkBindImageMemory(V.dev, s.img[0], s.mem[0], 0));
    s.view[0] = make_view(s.img[0], ici.format);
    make_set(s, 0);
    to_general(s.img, 1);
}

VkShaderModule shader(const uint32_t* code, size_t bytes);

// ---------------------------------------------------------------- frame generation (--fg blend|me)
// The display runs one source frame behind: on a new source frame (cur) the real previous frame (prev) is shown for half a source
// interval, then the generated midpoint of prev and cur until the next arrival. Four compute passes (luma, block matching, vector
// median, warp) write the midpoint into one RGBA8 storage image that the ordinary draw then shows with an identity homography.
constexpr int kMaxGen = 3;  // generated frames per source interval at most (--fg-mult 4)
// One more image per interval (slot kMaxGen): with the warp on frame generation, the real previous frame as fg_warp.comp writes it at
// t = 0, i.e. unchanged but with the HUD mask in its alpha, so that the late warp can leave the HUD alone on real frames too.
constexpr int kGenSlots = kMaxGen + 1;
constexpr int kGenImgs = 2 * kGenSlots;  // two intervals' worth: a generated frame not yet shown survives the next arrival

struct Fg {
    int mode = 0;  // 0 off, 1 blend, 2 me (the --fg argument; the quality below is what runs)
    bool ok = false;  // buffers made for the current source (needs dma-buf import: not in copy mode)
    VkDescriptorSetLayout dsl{};
    VkPipelineLayout pl{};
    VkPipeline pipe[6]{};  // luma, me, median, warp, refine, mv
    VkDescriptorPool dpool{};
    VkDescriptorSet set[Vk::kFif][kGenSlots]{};
    VkQueryPool qp{};
    bool ts_pending[Vk::kFif]{};
    float period = 1;  // ns per timestamp tick
    VkImage gen_img[kGenImgs]{};
    VkDeviceMemory gen_mem[kGenImgs]{};
    VkImageView gen_view[kGenImgs]{};
    VkDescriptorSet gen_set[kGenImgs]{};
    // viewer-owned copies of the newest two source frames: every per-vblank submit samples these, never the imported dma-bufs, so the
    // present loop never waits on the other card's implicit-sync fences (the exporter's copy of the next frame)
    VkImage pimg[2]{};
    VkDeviceMemory pmem[2]{};
    VkImageView pview[2]{};
    VkDescriptorSet pset[2]{};
    VkBuffer buf[5]{};  // luma A, luma B, raw vectors, median vectors, per-pixel vectors (quality 3)
    VkDeviceMemory mem[5]{};
    int w = 0, h = 0, hw = 0, hh = 0;
    double me_ms_sum = 0;
    uint32_t me_n = 0;
} F;

struct FgPC {
    int32_t mode, w, h, hw, hh, bw, bh, cur_b, blk, rad;
    float t;
    int32_t rw, rh;  // fg_mv.comp only: the motion image's size
    float ax, ay;    // fg_mv.comp only: output pixels of displacement per motion texel (sign and scale folded in), twmath.h mv_axis_factors
};

// ---------------------------------------------------------------- the game's motion vectors (--mv)
// The layer's motion and depth dma-bufs are imported as VkBuffers (one ring of kMaxMv each). For a source frame that comes with motion,
// the slot's buffer is copied into a private image of the motion's format and render size, and fg_mv.comp turns it into the per-pixel
// displacement field that fg_warp.comp mode 3 reads (fg_me / fg_median / fg_refine are skipped). Depth is imported to prove the path and
// kept for later; nothing reads it yet.
struct Mv {
    MvMode mode = MvMode::Auto;
    double sign = 1;
    bool debug = false;
    bool ok = false;  // imported and set up for the current source
    uint32_t n = 0, w = 0, h = 0, bpp = 0, fmt = 0;
    VkBuffer buf[kMaxMv]{}, dbuf[kMaxMv]{};
    VkDeviceMemory mem[kMaxMv]{}, dmem[kMaxMv]{};
    VkImage img{};
    VkDeviceMemory imem{};
    VkImageView view{};
    VkDescriptorSet set[Vk::kFif]{};
    VkBuffer hud{};  // fg_warp.comp mode 5's counters: one int per output pixel (the HUD mask of the warp on frame generation)
    VkDeviceMemory hud_mem{};
    bool hud_fresh = false;  // not zeroed yet
    VkBuffer stat{}, stat_host{};  // 16 bytes: the shader's sum of |v|*16 and block count of one frame; a host copy per frame in flight
    VkDeviceMemory stat_mem{}, stat_host_mem{};
    uint32_t* stat_ptr = nullptr;
    bool stat_pending[Vk::kFif]{};
    bool prev_had = false;  // the previous source frame came with a tap
    uint32_t prev_frame = 0;
    int dbg_gen = -1;  // --mv-debug: the generated image that holds the picture of the field (-1: none, show the frame)
    // per-second counters
    uint32_t n_with = 0, n_without = 0, n_use = 0, n_me = 0, n_hold = 0;
    uint64_t sum_q = 0, blocks = 0;
    // the warp's calibration (--fg-warp): the source interval of each frame slot's motion pass, and the pairs' statistics
    bool cal_on = false;
    uint64_t cal_t0[Vk::kFif]{}, cal_t1[Vk::kFif]{};
    int cal_blocks = 0;
    WarpCal cal;
} M;

void fg_init() {
    VkDescriptorSetLayoutBinding b[8];
    for (uint32_t i = 0; i < 8; ++i) b[i] = {i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    b[0].descriptorType = b[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    b[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    VkDescriptorSetLayoutCreateInfo dli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dli.bindingCount = 8;
    dli.pBindings = b;
    VK(vkCreateDescriptorSetLayout(V.dev, &dli, nullptr, &F.dsl));
    VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(FgPC)};
    VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pli.setLayoutCount = 1;
    pli.pSetLayouts = &F.dsl;
    pli.pushConstantRangeCount = 1;
    pli.pPushConstantRanges = &pcr;
    VK(vkCreatePipelineLayout(V.dev, &pli, nullptr, &F.pl));
    const uint32_t* code[6] = {kLumaSpv, kMeSpv, kMedianSpv, kWarpSpv, kRefineSpv, kMvSpv};
    const size_t bytes[6] = {sizeof kLumaSpv, sizeof kMeSpv, sizeof kMedianSpv, sizeof kWarpSpv, sizeof kRefineSpv, sizeof kMvSpv};
    for (int i = 0; i < 6; ++i) {
        VkShaderModule m = shader(code[i], bytes[i]);
        VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, m, "main", nullptr};
        ci.layout = F.pl;
        VK(vkCreateComputePipelines(V.dev, VK_NULL_HANDLE, 1, &ci, nullptr, &F.pipe[i]));
        vkDestroyShaderModule(V.dev, m, nullptr);
    }
    constexpr uint32_t kSets = Vk::kFif * kGenSlots;
    // + one set per frame in flight for the motion-vector pass (Mv::set)
    // The motion-vector sets use the same layout (F.dsl) as the others, so the pool must hold a whole set's worth for each
    // (the first sizing counted only the bindings fg_mv writes: VK_ERROR_OUT_OF_POOL_MEMORY on RADV, first real run 2026-12-13).
    constexpr uint32_t kAll = kSets + Vk::kFif;
    const VkDescriptorPoolSize ps[3] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2 * kAll},
                                        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, kAll},
                                        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 5 * kAll}};
    VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpi.maxSets = kSets + Vk::kFif;
    dpi.poolSizeCount = 3;
    dpi.pPoolSizes = ps;
    VK(vkCreateDescriptorPool(V.dev, &dpi, nullptr, &F.dpool));
    VkDescriptorSetLayout ls[kSets];
    for (auto& l : ls) l = F.dsl;
    VkDescriptorSet all[kSets];
    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = F.dpool;
    ai.descriptorSetCount = kSets;
    ai.pSetLayouts = ls;
    VK(vkAllocateDescriptorSets(V.dev, &ai, all));
    for (int f = 0; f < Vk::kFif; ++f)
        for (int k = 0; k < kGenSlots; ++k) F.set[f][k] = all[f * kGenSlots + k];
    {
        VkDescriptorSetLayout ml[Vk::kFif];
        for (auto& l : ml) l = F.dsl;
        ai.descriptorSetCount = Vk::kFif;
        ai.pSetLayouts = ml;
        VK(vkAllocateDescriptorSets(V.dev, &ai, M.set));
    }
    VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
    qi.queryCount = 2 * Vk::kFif;
    VK(vkCreateQueryPool(V.dev, &qi, nullptr, &F.qp));
    VkPhysicalDeviceProperties pr;
    vkGetPhysicalDeviceProperties(V.pd, &pr);
    F.period = pr.limits.timestampPeriod;
}

void mv_free() {
    M.ok = false;
    M.dbg_gen = -1;
    for (uint32_t i = 0; i < kMaxMv; ++i) {
        if (M.buf[i]) vkDestroyBuffer(V.dev, M.buf[i], nullptr);
        if (M.dbuf[i]) vkDestroyBuffer(V.dev, M.dbuf[i], nullptr);
        if (M.mem[i]) vkFreeMemory(V.dev, M.mem[i], nullptr);
        if (M.dmem[i]) vkFreeMemory(V.dev, M.dmem[i], nullptr);
        M.buf[i] = M.dbuf[i] = VK_NULL_HANDLE;
        M.mem[i] = M.dmem[i] = VK_NULL_HANDLE;
    }
    if (M.view) vkDestroyImageView(V.dev, M.view, nullptr);
    if (M.img) vkDestroyImage(V.dev, M.img, nullptr);
    if (M.imem) vkFreeMemory(V.dev, M.imem, nullptr);
    if (M.hud) vkDestroyBuffer(V.dev, M.hud, nullptr);
    if (M.hud_mem) vkFreeMemory(V.dev, M.hud_mem, nullptr);
    M.hud = VK_NULL_HANDLE;
    M.hud_mem = VK_NULL_HANDLE;
    if (M.stat) vkDestroyBuffer(V.dev, M.stat, nullptr);
    if (M.stat_host) vkDestroyBuffer(V.dev, M.stat_host, nullptr);
    if (M.stat_mem) vkFreeMemory(V.dev, M.stat_mem, nullptr);  // (also unmaps)
    if (M.stat_host_mem) vkFreeMemory(V.dev, M.stat_host_mem, nullptr);
    M.view = VK_NULL_HANDLE;
    M.img = VK_NULL_HANDLE;
    M.imem = VK_NULL_HANDLE;
    M.stat = M.stat_host = VK_NULL_HANDLE;
    M.stat_mem = M.stat_host_mem = VK_NULL_HANDLE;
    M.stat_ptr = nullptr;
    for (bool& p : M.stat_pending) p = false;
    M.prev_had = false;
}

void fg_free() {
    F.ok = false;
    if (!V.dev) return;
    vkDeviceWaitIdle(V.dev);
    mv_free();
    for (int i = 0; i < 5; ++i) {
        if (F.buf[i]) vkDestroyBuffer(V.dev, F.buf[i], nullptr);
        if (F.mem[i]) vkFreeMemory(V.dev, F.mem[i], nullptr);
        F.buf[i] = VK_NULL_HANDLE;
        F.mem[i] = VK_NULL_HANDLE;
    }
    for (int i = 0; i < 2; ++i) {
        if (F.pview[i]) vkDestroyImageView(V.dev, F.pview[i], nullptr);
        if (F.pimg[i]) vkDestroyImage(V.dev, F.pimg[i], nullptr);
        if (F.pmem[i]) vkFreeMemory(V.dev, F.pmem[i], nullptr);
        F.pview[i] = VK_NULL_HANDLE;
        F.pimg[i] = VK_NULL_HANDLE;
        F.pmem[i] = VK_NULL_HANDLE;
    }
    for (int i = 0; i < kGenImgs; ++i) {
        if (F.gen_view[i]) vkDestroyImageView(V.dev, F.gen_view[i], nullptr);
        if (F.gen_img[i]) vkDestroyImage(V.dev, F.gen_img[i], nullptr);
        if (F.gen_mem[i]) vkFreeMemory(V.dev, F.gen_mem[i], nullptr);
        F.gen_view[i] = VK_NULL_HANDLE;
        F.gen_img[i] = VK_NULL_HANDLE;
        F.gen_mem[i] = VK_NULL_HANDLE;
    }
    for (bool& p : F.ts_pending) p = false;
}

// After the source's images exist (and V.dpool was reset by free_src): the generated frames' images, the private copies and the buffers.
void fg_setup(const Src& s) {
    F.w = static_cast<int>(s.w);
    F.h = static_cast<int>(s.h);
    F.hw = F.w / 2;
    F.hh = F.h / 2;
    VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = VK_FORMAT_R8G8B8A8_UNORM;
    ici.extent = {s.w, s.h, 1};
    ici.mipLevels = ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    VkMemoryRequirements mr;
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = V.dpool;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &V.dsl;
    VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    for (int i = 0; i < kGenImgs; ++i) {
        VK(vkCreateImage(V.dev, &ici, nullptr, &F.gen_img[i]));
        vkGetImageMemoryRequirements(V.dev, F.gen_img[i], &mr);
        mai.allocationSize = mr.size;
        mai.memoryTypeIndex = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        VK(vkAllocateMemory(V.dev, &mai, nullptr, &F.gen_mem[i]));
        VK(vkBindImageMemory(V.dev, F.gen_img[i], F.gen_mem[i], 0));
        F.gen_view[i] = make_view(F.gen_img[i], ici.format);
        VK(vkAllocateDescriptorSets(V.dev, &ai, &F.gen_set[i]));
        VkDescriptorImageInfo di{V.samp, F.gen_view[i], VK_IMAGE_LAYOUT_GENERAL};
        w.dstSet = F.gen_set[i];
        w.pImageInfo = &di;
        vkUpdateDescriptorSets(V.dev, 1, &w, 0, nullptr);
    }
    to_general(F.gen_img, kGenImgs);
    ici.format = twin(static_cast<VkFormat>(s.format));
    ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    for (int i = 0; i < 2; ++i) {
        VK(vkCreateImage(V.dev, &ici, nullptr, &F.pimg[i]));
        vkGetImageMemoryRequirements(V.dev, F.pimg[i], &mr);
        mai.allocationSize = mr.size;
        mai.memoryTypeIndex = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        VK(vkAllocateMemory(V.dev, &mai, nullptr, &F.pmem[i]));
        VK(vkBindImageMemory(V.dev, F.pimg[i], F.pmem[i], 0));
        F.pview[i] = make_view(F.pimg[i], ici.format);
        VK(vkAllocateDescriptorSets(V.dev, &ai, &F.pset[i]));
        VkDescriptorImageInfo pi{V.samp, F.pview[i], VK_IMAGE_LAYOUT_GENERAL};
        w.dstSet = F.pset[i];
        w.pImageInfo = &pi;
        vkUpdateDescriptorSets(V.dev, 1, &w, 0, nullptr);
    }
    to_general(F.pimg, 2);
    const uint64_t blocks8 = static_cast<uint64_t>((F.hw + 7) / 8) * static_cast<uint64_t>((F.hh + 7) / 8);  // the largest field (8 px blocks)
    const uint64_t sz[5] = {static_cast<uint64_t>(F.hw) * F.hh * 4, static_cast<uint64_t>(F.hw) * F.hh * 4, blocks8 * 8, blocks8 * 8,
                            static_cast<uint64_t>(F.w) * F.h * 8};
    for (int i = 0; i < 5; ++i) {
        VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bi.size = sz[i];
        bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        VK(vkCreateBuffer(V.dev, &bi, nullptr, &F.buf[i]));
        vkGetBufferMemoryRequirements(V.dev, F.buf[i], &mr);
        mai.allocationSize = mr.size;
        mai.memoryTypeIndex = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        VK(vkAllocateMemory(V.dev, &mai, nullptr, &F.mem[i]));
        VK(vkBindBufferMemory(V.dev, F.buf[i], F.mem[i], 0));
    }
    F.ok = true;
}

// One of the layer's VkBuffers (dma-buf fd `fd`, `alloc` bytes of memory, `bytes` of data) imported for reading. false: not importable.
bool why(const char* what, uint64_t a, uint64_t b) {  // one line naming the import step that failed
    std::fprintf(stderr, "twviewer: --mv import: %s (%lld / 0x%llx, %lld / 0x%llx)\n", what, static_cast<long long>(a),
                 static_cast<unsigned long long>(a), static_cast<long long>(b), static_cast<unsigned long long>(b));
    return false;
}
bool import_vkbuf(int fd, uint64_t bytes, uint64_t alloc, VkBuffer& buf, VkDeviceMemory& mem) {
    VkExternalMemoryBufferCreateInfo ext{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO};
    ext.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.pNext = &ext;
    bi.size = bytes;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    if (vkCreateBuffer(V.dev, &bi, nullptr, &buf) != VK_SUCCESS) return why("vkCreateBuffer", 0, 0);
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(V.dev, buf, &mr);
    if (mr.size > alloc) return why("buffer needs more than the dma-buf holds", mr.size, alloc);  // the dma-buf is smaller than this device wants for the buffer
    VkMemoryFdPropertiesKHR fp{VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR};
    if (!V.get_fd_props) return why("vkGetMemoryFdPropertiesKHR not loaded", 0, 0);
    if (const VkResult r = V.get_fd_props(V.dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, fd, &fp); r != VK_SUCCESS)
        return why("vkGetMemoryFdPropertiesKHR failed", static_cast<uint64_t>(static_cast<int64_t>(r)), static_cast<uint64_t>(fd));
    const uint32_t ty = mem_type(mr.memoryTypeBits & fp.memoryTypeBits, 0);
    if (ty == UINT32_MAX) return why("no common memory type (buffer bits, fd bits)", mr.memoryTypeBits, fp.memoryTypeBits);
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
    if (const VkResult r = vkAllocateMemory(V.dev, &mai, nullptr, &mem); r != VK_SUCCESS) {
        close(dupfd);
        return why("vkAllocateMemory (import) failed", static_cast<uint64_t>(static_cast<int64_t>(r)), mr.size);
    }
    return vkBindBufferMemory(V.dev, buf, mem, 0) == VK_SUCCESS || why("vkBindBufferMemory", 0, 0);
}

// After fg_setup, in adopt_cfg: the motion and depth buffers of config `c` (their fds are `fds`, after the colour ones). On any failure one
// line is printed and M.ok stays false: frame generation then runs as before (image-based ME).
void mv_setup(const TwConfig& c, const int* fds) {
    M.ok = false;
    if (M.mode == MvMode::Off || F.mode != 2 || !F.ok) return;
    if (c.mv_count == 0) {
        std::fprintf(stderr, "twviewer: --mv %s: the layer sent no motion buffers yet (WDB_TW_MV=1 and the patched game needed): image-based ME until it does\n",
                     M.mode == MvMode::On ? "on" : "auto");
        return;
    }
    VkPhysicalDeviceExternalBufferInfo ei{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO};
    ei.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    ei.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    VkExternalBufferProperties ep{VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES};
    vkGetPhysicalDeviceExternalBufferProperties(V.pd, &ei, &ep);
    if (!(ep.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT)) {
        std::fprintf(stderr, "twviewer: --mv: this device cannot import a buffer from a dma-buf: image-based ME\n");
        return;
    }
    const VkFormat f = static_cast<VkFormat>(c.mv_format);
    VkFormatProperties fpr;
    vkGetPhysicalDeviceFormatProperties(V.pd, f, &fpr);
    const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    if ((fpr.optimalTilingFeatures & need) != need) {
        std::fprintf(stderr, "twviewer: --mv: VkFormat %u cannot be sampled on this device: image-based ME\n", c.mv_format);
        return;
    }
    const uint64_t mv_bytes = static_cast<uint64_t>(c.mv_w) * c.mv_h * c.mv_bpp, depth_bytes = static_cast<uint64_t>(c.mv_w) * c.mv_h * c.depth_bpp;
    bool ok = c.mv_size >= mv_bytes && (c.depth_count == 0 || c.depth_size >= depth_bytes);
    std::fprintf(stderr, "twviewer: --mv config: %u motion bufs %ux%u bpp %u size %llu, %u depth bufs bpp %u size %llu\n", c.mv_count, c.mv_w, c.mv_h,
                 c.mv_bpp, static_cast<unsigned long long>(c.mv_size), c.depth_count, c.depth_bpp, static_cast<unsigned long long>(c.depth_size));
    for (uint32_t i = 0; i < c.mv_count && ok; ++i) ok = import_vkbuf(fds[i], mv_bytes, c.mv_size, M.buf[i], M.mem[i]);
    for (uint32_t i = 0; i < c.depth_count && ok; ++i) ok = import_vkbuf(fds[c.mv_count + i], depth_bytes, c.depth_size, M.dbuf[i], M.dmem[i]);
    if (!ok) {
        std::fprintf(stderr, "twviewer: --mv: the motion dma-bufs could not be imported as buffers: image-based ME\n");
        mv_free();
        return;
    }
    VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = f;
    ici.extent = {c.mv_w, c.mv_h, 1};
    ici.mipLevels = ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VkMemoryRequirements mr;
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    VK(vkCreateImage(V.dev, &ici, nullptr, &M.img));
    vkGetImageMemoryRequirements(V.dev, M.img, &mr);
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VK(vkAllocateMemory(V.dev, &mai, nullptr, &M.imem));
    VK(vkBindImageMemory(V.dev, M.img, M.imem, 0));
    M.view = make_view(M.img, f);
    to_general(&M.img, 1);
    // the shader's counters: one device buffer (zeroed and read back per frame), a host copy per frame in flight
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = 16;
    bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    VK(vkCreateBuffer(V.dev, &bi, nullptr, &M.stat));
    {
        VkBufferCreateInfo hb{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        hb.size = 4ull * static_cast<uint64_t>(F.w) * static_cast<uint64_t>(F.h);
        hb.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        VK(vkCreateBuffer(V.dev, &hb, nullptr, &M.hud));
        vkGetBufferMemoryRequirements(V.dev, M.hud, &mr);
        mai.allocationSize = mr.size;
        mai.memoryTypeIndex = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        VK(vkAllocateMemory(V.dev, &mai, nullptr, &M.hud_mem));
        VK(vkBindBufferMemory(V.dev, M.hud, M.hud_mem, 0));
        M.hud_fresh = true;
    }
    vkGetBufferMemoryRequirements(V.dev, M.stat, &mr);
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VK(vkAllocateMemory(V.dev, &mai, nullptr, &M.stat_mem));
    VK(vkBindBufferMemory(V.dev, M.stat, M.stat_mem, 0));
    bi.size = 16 * Vk::kFif;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VK(vkCreateBuffer(V.dev, &bi, nullptr, &M.stat_host));
    vkGetBufferMemoryRequirements(V.dev, M.stat_host, &mr);
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VK(vkAllocateMemory(V.dev, &mai, nullptr, &M.stat_host_mem));
    VK(vkBindBufferMemory(V.dev, M.stat_host, M.stat_host_mem, 0));
    void* p = nullptr;
    VK(vkMapMemory(V.dev, M.stat_host_mem, 0, VK_WHOLE_SIZE, 0, &p));
    M.stat_ptr = static_cast<uint32_t*>(p);
    std::memset(p, 0, 16 * Vk::kFif);
    // the passes' descriptor sets: binding 0 the motion image, 3 the counters, 7 the per-pixel field (F.buf[4])
    const VkDescriptorImageInfo di{V.samp, M.view, VK_IMAGE_LAYOUT_GENERAL};
    const VkDescriptorBufferInfo sb{M.stat, 0, VK_WHOLE_SIZE}, vb{F.buf[4], 0, VK_WHOLE_SIZE};
    for (int fi = 0; fi < Vk::kFif; ++fi) {
        VkWriteDescriptorSet w[3]{};
        for (auto& x : w) {
            x.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            x.dstSet = M.set[fi];
            x.descriptorCount = 1;
        }
        w[0].dstBinding = 0;
        w[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        w[0].pImageInfo = &di;
        w[1].dstBinding = 3;
        w[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        w[1].pBufferInfo = &sb;
        w[2].dstBinding = 7;
        w[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        w[2].pBufferInfo = &vb;
        vkUpdateDescriptorSets(V.dev, 3, w, 0, nullptr);
    }
    M.n = c.mv_count;
    M.w = c.mv_w;
    M.h = c.mv_h;
    M.bpp = c.mv_bpp;
    M.fmt = c.mv_format;
    M.ok = true;
    std::fprintf(stderr, "twviewer: --mv: imported %u motion + %u depth buffers, %ux%u, motion VkFormat %u (%u bytes/pixel); sign %+.0f%s\n", c.mv_count, c.depth_count,
                 c.mv_w, c.mv_h, c.mv_format, c.mv_bpp, M.sign, M.debug ? ", debug view" : "");
}

void mem_barrier(VkCommandBuffer c, VkPipelineStageFlags src, VkPipelineStageFlags dst, VkAccessFlags sa, VkAccessFlags da) {
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = sa;
    mb.dstAccessMask = da;
    vkCmdPipelineBarrier(c, src, dst, 0, 1, &mb, 0, nullptr, 0, nullptr);
}

// A new source frame: the imported buffer `buf` into the viewer's private image `dst` (the only submit that touches the dma-buf).
void fg_copy_in(VkCommandBuffer c, const Src& s, uint32_t buf, uint32_t dst) {
    mem_barrier(c, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    VkImageCopy r{};
    r.srcSubresource = r.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.extent = {s.w, s.h, 1};
    vkCmdCopyImage(c, s.img[buf], VK_IMAGE_LAYOUT_GENERAL, F.pimg[dst], VK_IMAGE_LAYOUT_GENERAL, 1, &r);
    mem_barrier(c, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
}

// What a source frame's motion asks of fg_record: the slot of the layer's ring and the displacement factors (twmath.h mv_axis_factors).
struct MvRec {
    uint32_t slot;
    float ax, ay;
};

// Records the n-1 generated frames (t = k/n, k = 1..n-1, into gen images gen_base..) between the private images pb (previous) and cb_ (newest). cur_b: which luma buffer
// holds cb_'s. quality 0 blend; 1 ME 16x16 +-8, no median; 2 ME 8x8 +-16 + median; 3 ME 8x8 +-32 + median + per-pixel +-2 refinement.
// mv != nullptr (quality >= 1): the game's motion instead of luma / ME / median / refinement: the slot's buffer is copied into the private
// motion image, fg_mv.comp writes the per-pixel field, and the warp (mode 3) reads it. With --mv-debug one picture of the field is painted
// into generated image gen_base instead of the warps.
void fg_record(VkCommandBuffer c, uint32_t fi, uint32_t pb, uint32_t cb_, int cur_b, bool prev_luma, int quality, int n, int gen_base,
               const MvRec* mv = nullptr, bool t0 = false) {
    const int blk = quality == 1 ? 16 : 8;
    const int rad = quality == 1 ? 8 : quality == 2 ? 16 : 32;
    const int bw = (F.hw + blk - 1) / blk, bh = (F.hh + blk - 1) / blk;
    const bool me = quality > 0 && !mv;
    t0 = t0 && mv && !M.debug && M.hud;  // the masked copy of the real frame needs the fixed field of the motion path
    // (n = 1, the field only for fg_one: set 0 is still written, the luma and ME passes sample the two frames through it)
    const int n_sets = n < 2 ? 2 : n;
    for (int k = 1; k < n_sets + (t0 ? 1 : 0); ++k) {
        const int slot = k < n_sets ? k - 1 : kMaxGen;
        const VkDescriptorImageInfo ii[3] = {{V.samp, F.pview[pb], VK_IMAGE_LAYOUT_GENERAL},
                                             {V.samp, F.pview[cb_], VK_IMAGE_LAYOUT_GENERAL},
                                             {VK_NULL_HANDLE, F.gen_view[gen_base + slot], VK_IMAGE_LAYOUT_GENERAL}};
        VkDescriptorBufferInfo bi[5];
        for (int i = 0; i < 5; ++i) bi[i] = {F.buf[i], 0, VK_WHOLE_SIZE};
        if (quality == 1) bi[3].buffer = F.buf[2];  // no median: the warp reads the raw field
        if (t0 && M.hud) bi[3].buffer = M.hud;  // binding 6 in mode 5: the HUD counters (the motion path has no block vectors)
        VkWriteDescriptorSet w[8];
        for (uint32_t i = 0; i < 8; ++i) {
            w[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            w[i].dstSet = F.set[fi][slot];
            w[i].dstBinding = i;
            w[i].descriptorCount = 1;
            if (i < 3) w[i].pImageInfo = &ii[i];
            else w[i].pBufferInfo = &bi[i - 3];
            w[i].descriptorType = i < 2 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : i == 2 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        }
        vkUpdateDescriptorSets(V.dev, 8, w, 0, nullptr);
    }
    const VkPipelineStageFlags cs = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    const VkAccessFlags rw = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
    // earlier frames' compute and the draws that sampled the last midpoints finish before this one starts
    mem_barrier(c, cs | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, cs, rw, rw);
    const auto push = [&](int32_t mode, int32_t luma_b, float t) {
        const FgPC pc{mode, F.w, F.h, F.hw, F.hh, bw, bh, luma_b, blk, rad, t, 0, 0, 0.0f, 0.0f};
        vkCmdPushConstants(c, F.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
    };
    const auto sync = [&] { mem_barrier(c, cs, cs, rw, rw); };
    const auto bind = [&](int k) { vkCmdBindDescriptorSets(c, VK_PIPELINE_BIND_POINT_COMPUTE, F.pl, 0, 1, &F.set[fi][k], 0, nullptr); };
    const uint32_t hx = static_cast<uint32_t>((F.hw + 7) / 8), hy = static_cast<uint32_t>((F.hh + 7) / 8);
    if (mv) {
        constexpr int kMvBlk = 8;  // output pixels per block of fg_mv.comp's footprint
        const VkAccessFlags srw = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        // the buffer slot (the only submit that touches the layer's dma-buf) into the private image; the counters to zero
        mem_barrier(c, cs, VK_PIPELINE_STAGE_TRANSFER_BIT, srw, VK_ACCESS_TRANSFER_WRITE_BIT);
        VkBufferImageCopy bc{};
        bc.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        bc.imageExtent = {M.w, M.h, 1};
        vkCmdCopyBufferToImage(c, M.buf[mv->slot], M.img, VK_IMAGE_LAYOUT_GENERAL, 1, &bc);
        vkCmdFillBuffer(c, M.stat, 0, 16, 0);
        if (t0 && M.hud_fresh) {
            vkCmdFillBuffer(c, M.hud, 0, VK_WHOLE_SIZE, 0);
            M.hud_fresh = false;
        }
        mem_barrier(c, VK_PIPELINE_STAGE_TRANSFER_BIT, cs, VK_ACCESS_TRANSFER_WRITE_BIT, srw);
        vkCmdBindDescriptorSets(c, VK_PIPELINE_BIND_POINT_COMPUTE, F.pl, 0, 1, &M.set[fi], 0, nullptr);
        vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_COMPUTE, F.pipe[5]);
        FgPC pc{0, F.w, F.h, F.hw, F.hh, bw, bh, 0, kMvBlk, 0, 0.0f, static_cast<int32_t>(M.w), static_cast<int32_t>(M.h), mv->ax, mv->ay};
        vkCmdPushConstants(c, F.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
        vkCmdDispatch(c, static_cast<uint32_t>((F.w + kMvBlk - 1) / kMvBlk), static_cast<uint32_t>((F.h + kMvBlk - 1) / kMvBlk), 1);
        // the counters to the host copy of this frame slot
        mem_barrier(c, cs, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        const VkBufferCopy cp{0, 16ull * fi, 16};
        vkCmdCopyBuffer(c, M.stat, M.stat_host, 1, &cp);
        mem_barrier(c, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT);
        mem_barrier(c, cs, cs, srw, srw);  // the field is complete before the warps read it
        M.stat_pending[fi] = true;
        M.cal_blocks = mv_central_blocks(F.w, F.h, kMvBlk);
    }
    if (me) {
        bind(0);  // luma, ME and median use only the buffers, shared by every k's set
        vkCmdResetQueryPool(c, F.qp, 2 * fi, 2);
        vkCmdWriteTimestamp(c, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, F.qp, 2 * fi);
        vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_COMPUTE, F.pipe[0]);
        if (prev_luma) {  // the first pair: the previous frame's luma was never made (mode 2 samples prevTex into the other buffer)
            push(2, cur_b ^ 1, 0);
            vkCmdDispatch(c, hx, hy, 1);
        }
        push(1, cur_b, 0);
        vkCmdDispatch(c, hx, hy, 1);
        sync();
        vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_COMPUTE, F.pipe[1]);
        vkCmdDispatch(c, static_cast<uint32_t>(bw), static_cast<uint32_t>(bh), 1);
        sync();
        if (quality >= 2) {
            vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_COMPUTE, F.pipe[2]);
            vkCmdDispatch(c, static_cast<uint32_t>((bw + 7) / 8), static_cast<uint32_t>((bh + 7) / 8), 1);
            sync();
        }
        vkCmdWriteTimestamp(c, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, F.qp, 2 * fi + 1);
        F.ts_pending[fi] = true;
    }
    const uint32_t fx = static_cast<uint32_t>((F.w + 7) / 8), fy = static_cast<uint32_t>((F.h + 7) / 8);
    for (int k = 1; k < n; ++k) {
        const float t = static_cast<float>(fg_t(k, n));
        bind(k - 1);
        if (quality == 3 && !mv) {
            vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_COMPUTE, F.pipe[4]);
            push(3, cur_b, t);
            vkCmdDispatch(c, fx, fy, 1);
            sync();
        }
        vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_COMPUTE, F.pipe[3]);
        if (mv && M.debug) {  // --mv-debug: one picture of the field, into the interval's first generated image
            push(4, cur_b, t);
            vkCmdDispatch(c, fx, fy, 1);
            break;
        }
        push(mv ? (t0 ? 5 : 3) : quality == 0 ? 0 : quality == 3 ? 3 : 1, cur_b, t);
        vkCmdDispatch(c, fx, fy, 1);
        if (k + 1 < n && !mv) sync();  // the next k's refinement overwrites the per-pixel vectors (the motion field is not rewritten)
    }
    if (t0) {  // t = 0: the previous frame itself, with the HUD mask in its alpha
        sync();
        bind(kMaxGen);
        vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_COMPUTE, F.pipe[3]);
        push(5, cur_b, 0.0f);
        vkCmdDispatch(c, fx, fy, 1);
    }
    mem_barrier(c, cs, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
}

// Multipliers above kFgPregenMax: one generated frame per PRESENTED frame, at the time t the vblank falls on (twmath.h fg_slot), from
// the field fg_record made when the source frame arrived (called with n = 1: the field, no frames). Into generated image `slot`.
void fg_one(VkCommandBuffer c, uint32_t fi, uint32_t pb, uint32_t cb_, int cur_b, int quality, float t, int slot, bool mv, bool bind) {
    const int blk = quality == 1 ? 16 : 8;
    const int rad = quality == 1 ? 8 : quality == 2 ? 16 : 32;
    const int bw = (F.hw + blk - 1) / blk, bh = (F.hh + blk - 1) / blk;
    const VkDescriptorImageInfo ii[3] = {{V.samp, F.pview[pb], VK_IMAGE_LAYOUT_GENERAL},
                                         {V.samp, F.pview[cb_], VK_IMAGE_LAYOUT_GENERAL},
                                         {VK_NULL_HANDLE, F.gen_view[slot], VK_IMAGE_LAYOUT_GENERAL}};
    VkDescriptorBufferInfo bi[5];
    for (int i = 0; i < 5; ++i) bi[i] = {F.buf[i], 0, VK_WHOLE_SIZE};
    if (quality == 1) bi[3].buffer = F.buf[2];
    VkWriteDescriptorSet w[8];
    for (uint32_t i = 0; i < 8; ++i) {
        w[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w[i].dstSet = F.set[fi][0];
        w[i].dstBinding = i;
        w[i].descriptorCount = 1;
        if (i < 3) w[i].pImageInfo = &ii[i];
        else w[i].pBufferInfo = &bi[i - 3];
        w[i].descriptorType = i < 2 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : i == 2 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    }
    if (bind) vkUpdateDescriptorSets(V.dev, 8, w, 0, nullptr);  // never after the first bind of this command buffer (same contents)
    const VkPipelineStageFlags cs = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    const VkAccessFlags rw = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
    mem_barrier(c, cs | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, cs, rw, rw);
    vkCmdBindDescriptorSets(c, VK_PIPELINE_BIND_POINT_COMPUTE, F.pl, 0, 1, &F.set[fi][0], 0, nullptr);
    vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_COMPUTE, F.pipe[3]);
    // (quality 3's per-frame refinement is not run here: the block vectors, as quality 2)
    const FgPC pc{mv ? 3 : quality == 0 ? 0 : 1, F.w, F.h, F.hw, F.hh, bw, bh, cur_b, blk, rad, t, 0, 0, 0.0f, 0.0f};
    vkCmdPushConstants(c, F.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
    vkCmdDispatch(c, static_cast<uint32_t>((F.w + 7) / 8), static_cast<uint32_t>((F.h + 7) / 8), 1);
    mem_barrier(c, cs, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
}

// The ME passes' GPU time of frame slot fi, once its fence has been waited.
void fg_collect(uint32_t fi) {
    if (!F.ts_pending[fi]) return;
    F.ts_pending[fi] = false;
    uint64_t t[2];
    if (vkGetQueryPoolResults(V.dev, F.qp, 2 * fi, 2, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS && t[1] >= t[0]) {
        F.me_ms_sum += static_cast<double>(t[1] - t[0]) * static_cast<double>(F.period) / 1e6;
        ++F.me_n;
    }
}

// The motion pass's counters of frame slot fi (host copy written by fg_record), once its fence has been waited.
void mv_collect(uint32_t fi) {
    if (!M.stat_pending[fi] || !M.stat_ptr) return;
    M.stat_pending[fi] = false;
    M.sum_q += M.stat_ptr[4 * fi];
    M.blocks += M.stat_ptr[4 * fi + 1];
    if (M.cal_on && M.cal_blocks > 0 && M.cal_t1[fi] > M.cal_t0[fi] && M.cal_t0[fi] != 0) {
        // The game read the mouse about one frame before it presented: the counts of the interval one frame earlier.
        const uint64_t d = M.cal_t1[fi] - M.cal_t0[fi];
        double ax, ay, bx, by;
        mouse_since(M.cal_t0[fi] - d, ax, ay);
        mouse_since(M.cal_t1[fi] - d, bx, by);
        const double vx = static_cast<int32_t>(M.stat_ptr[4 * fi + 2]) / 16.0 / M.cal_blocks;
        const double vy = static_cast<int32_t>(M.stat_ptr[4 * fi + 3]) / 16.0 / M.cal_blocks;
        if (d < 100000000ull) M.cal.add(ax - bx, ay - by, vx, vy);
    }
    M.cal_t0[fi] = M.cal_t1[fi] = 0;
}

void adopt_cfg(Src& s, bool force_copy) {
    TwConfig c;
    int fds[kMaxFds];
    {
        std::lock_guard<std::mutex> lk(g_cfg_mu);
        c = g_cfg;
        std::memcpy(fds, g_fds, sizeof fds);
        g_cfg_new = false;
        for (int& fd : g_fds) fd = -1;  // ours now
    }
    fg_free();
    free_src(s);
    s.n = c.nbuf;
    s.w = c.width;
    s.h = c.height;
    s.gen = c.gen;
    s.format = c.format;
    if (force_copy || !import_bufs(s, c, fds)) {
        if (!force_copy) std::fprintf(stderr, "twviewer: dma-buf import failed: falling back to copying through a host-visible buffer\n");
        free_src(s);
        s.n = c.nbuf;
        s.w = c.width;
        s.h = c.height;
        s.gen = c.gen;
        s.format = c.format;
        copy_setup(s, c, fds);
    } else {
        std::fprintf(stderr, "twviewer: imported %u dma-bufs %ux%u format %u\n", c.nbuf, c.width, c.height, c.format);
    }
    if (F.mode) {
        if (s.copy) std::fprintf(stderr, "twviewer: --fg needs the dma-buf import (copy mode is on): frame generation is off for this source\n");
        else {
            fg_setup(s);
            mv_setup(c, fds + c.nbuf);
        }
    }
    for (int fd : fds) if (fd >= 0) close(fd);  // after mv_setup: it imports the motion fds (closing first gave INVALID_EXTERNAL_HANDLE, 2026-12-13)
}

void make_swapchain(SDL_Window* win) {
    if (V.dev) vkDeviceWaitIdle(V.dev);
    VkSurfaceCapabilitiesKHR caps;
    VK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(V.pd, V.surf, &caps));
    int w, h;
    SDL_Vulkan_GetDrawableSize(win, &w, &h);
    V.ext = caps.currentExtent.width != UINT32_MAX ? caps.currentExtent
                                                   : VkExtent2D{static_cast<uint32_t>(w), static_cast<uint32_t>(h)};
    VkSwapchainCreateInfoKHR sci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    sci.surface = V.surf;
    sci.minImageCount = std::max(caps.minImageCount, 3u);
    if (caps.maxImageCount) sci.minImageCount = std::min(sci.minImageCount, caps.maxImageCount);
    sci.imageFormat = V.sc_fmt;
    sci.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    sci.imageExtent = V.ext;
    sci.imageArrayLayers = 1;
    sci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    sci.preTransform = caps.currentTransform;
    sci.compositeAlpha = (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR) ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR
                                                                                           : VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
    sci.presentMode = V.present_mode;
    sci.clipped = VK_TRUE;
    sci.oldSwapchain = V.sc;
    VkSwapchainKHR n;
    VK(vkCreateSwapchainKHR(V.dev, &sci, nullptr, &n));
    for (VkImageView v : V.sc_view) vkDestroyImageView(V.dev, v, nullptr);
    for (VkSemaphore s : V.rel) vkDestroySemaphore(V.dev, s, nullptr);
    if (V.sc) vkDestroySwapchainKHR(V.dev, V.sc, nullptr);
    V.sc = n;
    uint32_t cnt = 0;
    vkGetSwapchainImagesKHR(V.dev, V.sc, &cnt, nullptr);
    V.sc_img.resize(cnt);
    vkGetSwapchainImagesKHR(V.dev, V.sc, &cnt, V.sc_img.data());
    V.sc_view.clear();
    V.rel.clear();
    for (VkImage i : V.sc_img) {
        V.sc_view.push_back(make_view(i, V.sc_fmt));
        VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        VkSemaphore s;
        VK(vkCreateSemaphore(V.dev, &si, nullptr, &s));
        V.rel.push_back(s);
    }
}

VkShaderModule shader(const uint32_t* code, size_t bytes) {
    VkShaderModuleCreateInfo si{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    si.codeSize = bytes;
    si.pCode = code;
    VkShaderModule m;
    VK(vkCreateShaderModule(V.dev, &si, nullptr, &m));
    return m;
}

std::string pci_of(VkPhysicalDevice pd, bool& have) {
    VkPhysicalDevicePCIBusInfoPropertiesEXT pci{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PCI_BUS_INFO_PROPERTIES_EXT};
    VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
    p2.pNext = &pci;
    vkGetPhysicalDeviceProperties2(pd, &p2);
    have = true;
    char b[32];
    std::snprintf(b, sizeof b, "%04x:%02x:%02x.%x", pci.pciDomain, pci.pciBus, pci.pciDevice, pci.pciFunction);
    return b;
}

struct PC {
    float r0[4], r1[4], r2[4], size[2];
    float mark[2];  // mark[0]: the corner marker (0 none, 1 red = frame generation off, 2 green = on); mark[1] unused
};

}  // namespace

int main(int argc, char** argv) {
    Args a;
    for (int i = 1; i < argc; ++i) {
        const std::string s = argv[i];
        auto val = [&]() -> const char* {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "twviewer: %s needs a value\n", s.c_str());
                std::exit(2);
            }
            return argv[++i];
        };
        if (s == "--pci") a.pci = val();
        else if (s == "--fov") a.fov = std::atof(val());
        else if (s == "--rad-per-count") {
            a.rad_per_count = std::atof(val());
            a.rad_given = true;
        }
        else if (s == "--offset-ms") a.offset_ms = std::atof(val());
        else if (s == "--mouse-dev") a.mouse_dev = val();
        else if (s == "--present-mode") {
            a.present_mode = val();
            if (a.present_mode != "fifo" && a.present_mode != "mailbox" && a.present_mode != "immediate") {
                std::fprintf(stderr, "twviewer: --present-mode takes fifo|mailbox|immediate\n");
                return 2;
            }
        } else if (s == "--unlocked") {
            a.unlocked = true;
        } else if (s == "--osd-file") {
            a.osd_file = val();
        } else if (s == "--fg-mult") {
            a.fg_mult = std::atoi(val());
            if (a.fg_mult < 2 || a.fg_mult > 32) {
                std::fprintf(stderr, "twviewer: --fg-mult takes 2 to 32\n");
                return 2;
            }
        } else if (s == "--fg-quality") {
            a.fg_quality = std::atoi(val());
            if (a.fg_quality < 0 || a.fg_quality > 3) {
                std::fprintf(stderr, "twviewer: --fg-quality takes 0 to 3\n");
                return 2;
            }
        } else if (s == "--fg") {
            a.fg = val();
            if (a.fg != "off" && a.fg != "blend" && a.fg != "me") {
                std::fprintf(stderr, "twviewer: --fg takes off|blend|me\n");
                return 2;
            }
        }
        else if (s == "--mv") {
            a.mv = val();
            if (a.mv != "off" && a.mv != "on" && a.mv != "auto") {
                std::fprintf(stderr, "twviewer: --mv takes off|on|auto\n");
                return 2;
            }
        } else if (s == "--mv-sign") {
            a.mv_sign = std::atof(val());
            if (a.mv_sign != 1 && a.mv_sign != -1) {
                std::fprintf(stderr, "twviewer: --mv-sign takes +1 or -1\n");
                return 2;
            }
        } else if (s == "--mv-debug") a.mv_debug = true;
        else if (s == "--display") a.display = std::atoi(val());
        else if (s == "--windowed") a.windowed = true;
        else if (s == "--passthrough") a.passthrough = 1;
        else if (s == "--no-passthrough") a.passthrough = 0;
        else if (s == "--override-redirect") a.override_redirect = true;
        else if (s == "--fg-warp") a.fg_warp = true;
        else if (s == "--follow-title" && i + 1 < argc) a.follow_title = argv[++i];
        else if (s == "--no-mouse") a.no_mouse = true;
        else if (s == "--copy") a.force_copy = true;
        else if (s == "--list") a.list = true;
        else {
            std::fprintf(stderr,
                         "usage: twviewer [--pci 0000:07:00.0] [--fov 90] [--rad-per-count 0.0005] [--offset-ms 0] [--display N] [--windowed] [--passthrough|--no-passthrough]\n"
                         "                [--no-mouse] [--mouse-dev PATH] [--fg off|blend|me] [--present-mode fifo|mailbox|immediate] [--unlocked] [--fg-mult 2|3|4] [--fg-quality 0-3] [--copy] [--list]\n                [--mv off|on|auto] [--mv-sign +1|-1] [--mv-debug]   (the game's motion vectors for --fg me; layer: WDB_TW_MV=1)\n  keys: W warp on/off, [ ] offset -/+ 1 ms, F fg on/off, M fg multiplier, Q fg quality, Esc quit\n");
            return s == "-h" || s == "--help" ? 0 : 2;
        }
    }
    if (a.passthrough < 0) a.passthrough = a.fg != "off" ? 1 : 0;
    // Frame generation alone does not use the mouse, so it opens the mouse nodes only with --fg-warp.
    if (!a.no_mouse && !a.list && (a.fg == "off" || a.fg_warp) && !start_mouse(a.mouse_dev)) return 2;
    if (a.fg != "off" && !a.list) start_keys();
    if (a.passthrough) {  // a pure display overlay: X11 (Xwayland on the rig's Plasma Wayland), click-through, never focused
        SDL_SetHint(SDL_HINT_VIDEODRIVER, "x11");
        SDL_SetHint(SDL_HINT_VIDEO_X11_NET_WM_BYPASS_COMPOSITOR, "0");  // an unredirected window would not honour its input shape
        SDL_SetHint(SDL_HINT_WINDOW_NO_ACTIVATION_WHEN_SHOWN, "1");
        // KWin stacks the active fullscreen window above keep-above windows: a managed overlay sat BEHIND the game for every
        // run of 2026-12-13 (_NET_CLIENT_LIST_STACKING: Steam, twviewer, game). An override-redirect window is unmanaged and
        // goes above the active layer; the OSD type is the fallback if the hint is not honoured.
        // But it broke the game's mouse lock (the pointer left for other screens), so it is opt-in (--override-redirect); the default
        // is the managed keep-above window, with the launcher taking the game out of fullscreen instead (play-fg.sh GAME_WINDOWED).
        if (a.override_redirect) {
            SDL_SetHint("SDL_X11_FORCE_OVERRIDE_REDIRECT", "1");
            SDL_SetHint("SDL_X11_WINDOW_TYPE", "_NET_WM_WINDOW_TYPE_ON_SCREEN_DISPLAY");
        }
    }

    if (SDL_Init(SDL_INIT_VIDEO) != 0 || SDL_Vulkan_LoadLibrary(nullptr) != 0) {
        std::fprintf(stderr, "twviewer: SDL: %s\n", SDL_GetError());
        return 1;
    }
    SDL_Window* win = nullptr;
    Display* xdpy = nullptr;  // set for the passthrough overlay on X11
    Window xwin = 0;
    if (a.passthrough) {  // borderless, the output's size and position, always on top
        SDL_Rect r{0, 0, 1280, 720};
        if (!a.windowed && SDL_GetDisplayBounds(a.display, &r) != 0) std::fprintf(stderr, "twviewer: display bounds: %s\n", SDL_GetError());
        // Two rows short of the monitor: Xwayland gives a game's mouse lock to the newest window that covers the game's whole
        // rectangle, and that was the overlay. The picture keeps its full size and loses its last two rows.
        if (!a.windowed && r.h > 2) V.short_rows = 2;
        win = SDL_CreateWindow("twviewer", r.x, r.y, r.w, r.h - V.short_rows,
                               SDL_WINDOW_VULKAN | SDL_WINDOW_BORDERLESS | SDL_WINDOW_ALWAYS_ON_TOP | SDL_WINDOW_SKIP_TASKBAR);
    } else {
        win = SDL_CreateWindow("twviewer", SDL_WINDOWPOS_CENTERED_DISPLAY(a.display), SDL_WINDOWPOS_CENTERED_DISPLAY(a.display), 1280, 720,
                               SDL_WINDOW_VULKAN | (a.windowed ? SDL_WINDOW_RESIZABLE : SDL_WINDOW_FULLSCREEN_DESKTOP));
    }
    if (!win) {
        std::fprintf(stderr, "twviewer: window: %s\n", SDL_GetError());
        return 1;
    }
    if (a.passthrough) {
        SDL_SysWMinfo wm;
        SDL_VERSION(&wm.version);
        if (SDL_GetWindowWMInfo(win, &wm) && wm.subsystem == SDL_SYSWM_X11) {
            Display* dpy = wm.info.x11.display;
            const Window xw = wm.info.x11.window;
            xdpy = dpy;
            xwin = xw;
            XShapeCombineRectangles(dpy, xw, ShapeInput, 0, 0, nullptr, 0, ShapeSet, Unsorted);  // an empty input region: clicks fall through
            XWMHints hints{};
            hints.flags = InputHint;
            hints.input = False;  // never takes the keyboard focus
            XSetWMHints(dpy, xw, &hints);
            x_raise(dpy, xw);
            XWindowAttributes wa{};
            XGetWindowAttributes(dpy, xw, &wa);
            std::fprintf(stderr, "twviewer: override_redirect=%d (1 = unmanaged, above a fullscreen game)\n", wa.override_redirect ? 1 : 0);
            std::fprintf(stderr, "twviewer: passthrough: empty input shape, no focus, borderless, on top (%s video driver)\n", SDL_GetCurrentVideoDriver());
        } else {
            std::fprintf(stderr, "twviewer: passthrough needs the x11 video driver (got %s): the window will take input\n", SDL_GetCurrentVideoDriver());
        }
    }
    unsigned nx = 0;
    SDL_Vulkan_GetInstanceExtensions(win, &nx, nullptr);
    std::vector<const char*> iexts(nx);
    SDL_Vulkan_GetInstanceExtensions(win, &nx, iexts.data());
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "twviewer";
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = nx;
    ici.ppEnabledExtensionNames = iexts.data();
    VK(vkCreateInstance(&ici, nullptr, &V.inst));
    uint32_t np = 0;
    vkEnumeratePhysicalDevices(V.inst, &np, nullptr);
    std::vector<VkPhysicalDevice> pds(np);
    vkEnumeratePhysicalDevices(V.inst, &np, pds.data());
    for (VkPhysicalDevice p : pds) {
        bool have = false;
        const std::string id = pci_of(p, have);
        VkPhysicalDeviceProperties pr;
        vkGetPhysicalDeviceProperties(p, &pr);
        if (a.list) std::printf("%s  %s\n", id.c_str(), pr.deviceName);
        if (id == a.pci) V.pd = p;
    }
    if (a.list) return 0;
    if (!V.pd) {
        std::fprintf(stderr, "twviewer: no Vulkan device at PCI %s (try --list)\n", a.pci.c_str());
        return 1;
    }
    VkPhysicalDeviceProperties pr;
    vkGetPhysicalDeviceProperties(V.pd, &pr);
    std::fprintf(stderr, "twviewer: device %s at %s\n", pr.deviceName, a.pci.c_str());
    vkGetPhysicalDeviceMemoryProperties(V.pd, &V.mp);

    if (!SDL_Vulkan_CreateSurface(win, V.inst, &V.surf)) {
        std::fprintf(stderr, "twviewer: surface: %s\n", SDL_GetError());
        return 1;
    }
    uint32_t nq = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(V.pd, &nq, nullptr);
    std::vector<VkQueueFamilyProperties> qp(nq);
    vkGetPhysicalDeviceQueueFamilyProperties(V.pd, &nq, qp.data());
    bool found = false;
    for (uint32_t i = 0; i < nq && !found; ++i) {
        VkBool32 sup = VK_FALSE;
        vkGetPhysicalDeviceSurfaceSupportKHR(V.pd, i, V.surf, &sup);
        if ((qp[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && sup) {
            V.qf = i;
            found = true;
        }
    }
    if (!found) {
        std::fprintf(stderr,
                     "twviewer: device %s cannot present to this window (no display on that card). Under X11/Wayland PRIME it should; if this is a bare "
                     "console or the compositor will not offload, move a cable to that card or pick another --pci.\n", a.pci.c_str());
        return 1;
    }
    float prio = 1;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = V.qf;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    f13.dynamicRendering = VK_TRUE;
    const char* dexts[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME};
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.pNext = &f13;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = 3;
    dci.ppEnabledExtensionNames = dexts;
    VK(vkCreateDevice(V.pd, &dci, nullptr, &V.dev));
    vkGetDeviceQueue(V.dev, V.qf, 0, &V.q);
    V.get_fd_props = reinterpret_cast<PFN_vkGetMemoryFdPropertiesKHR>(vkGetDeviceProcAddr(V.dev, "vkGetMemoryFdPropertiesKHR"));

    if (a.present_mode != "fifo") {
        uint32_t npm = 0;
        vkGetPhysicalDeviceSurfacePresentModesKHR(V.pd, V.surf, &npm, nullptr);
        std::vector<VkPresentModeKHR> pms(npm);
        vkGetPhysicalDeviceSurfacePresentModesKHR(V.pd, V.surf, &npm, pms.data());
        const VkPresentModeKHR want = a.present_mode == "mailbox" ? VK_PRESENT_MODE_MAILBOX_KHR : VK_PRESENT_MODE_IMMEDIATE_KHR;
        if (std::find(pms.begin(), pms.end(), want) != pms.end()) V.present_mode = want;
        else std::fprintf(stderr, "twviewer: present mode %s not offered by this surface: FIFO\n", a.present_mode.c_str());
    }
    uint32_t nf = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(V.pd, V.surf, &nf, nullptr);
    std::vector<VkSurfaceFormatKHR> sf(nf);
    vkGetPhysicalDeviceSurfaceFormatsKHR(V.pd, V.surf, &nf, sf.data());
    V.sc_fmt = sf[0].format;
    for (auto& f : sf)
        if (f.format == VK_FORMAT_B8G8R8A8_UNORM || f.format == VK_FORMAT_R8G8B8A8_UNORM) {
            V.sc_fmt = f.format;
            break;
        }

    VkSamplerCreateInfo smi{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    smi.magFilter = smi.minFilter = VK_FILTER_LINEAR;
    smi.addressModeU = smi.addressModeV = smi.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    VK(vkCreateSampler(V.dev, &smi, nullptr, &V.samp));
    VkDescriptorSetLayoutBinding bnd{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo dli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dli.bindingCount = 1;
    dli.pBindings = &bnd;
    VK(vkCreateDescriptorSetLayout(V.dev, &dli, nullptr, &V.dsl));
    VkPushConstantRange pcr{VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(PC)};
    VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pli.setLayoutCount = 1;
    pli.pSetLayouts = &V.dsl;
    pli.pushConstantRangeCount = 1;
    pli.pPushConstantRanges = &pcr;
    VK(vkCreatePipelineLayout(V.dev, &pli, nullptr, &V.pl));
    VkDescriptorPoolSize dps{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 32};  // source buffers + 2 private + kGenImgs
    VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpi.maxSets = 32;
    dpi.poolSizeCount = 1;
    dpi.pPoolSizes = &dps;
    VK(vkCreateDescriptorPool(V.dev, &dpi, nullptr, &V.dpool));
    VkCommandPoolCreateInfo cpi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cpi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpi.queueFamilyIndex = V.qf;
    VK(vkCreateCommandPool(V.dev, &cpi, nullptr, &V.cpool));
    VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cai.commandPool = V.cpool;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = Vk::kFif;
    VK(vkAllocateCommandBuffers(V.dev, &cai, V.cb));
    for (int i = 0; i < Vk::kFif; ++i) {
        VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        VK(vkCreateFence(V.dev, &fi, nullptr, &V.fence[i]));
        VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        VK(vkCreateSemaphore(V.dev, &si, nullptr, &V.acq[i]));
    }

    VkShaderModule vs = shader(kVertSpv, sizeof kVertSpv), fs = shader(kFragSpv, sizeof kFragSpv);
    VkPipelineShaderStageCreateInfo st[2]{{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO},
                                          {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    st[0].module = vs;
    st[0].pName = "main";
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    st[1].module = fs;
    st[1].pName = "main";
    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.lineWidth = 1;
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState cba{};
    cba.colorWriteMask = 0xf;
    VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = 1;
    cb.pAttachments = &cba;
    const VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    ds.dynamicStateCount = 2;
    ds.pDynamicStates = dyn;
    VkPipelineRenderingCreateInfo ri{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    ri.colorAttachmentCount = 1;
    ri.pColorAttachmentFormats = &V.sc_fmt;
    VkGraphicsPipelineCreateInfo gp{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    gp.pNext = &ri;
    gp.stageCount = 2;
    gp.pStages = st;
    gp.pVertexInputState = &vi;
    gp.pInputAssemblyState = &ia;
    gp.pViewportState = &vp;
    gp.pRasterizationState = &rs;
    gp.pMultisampleState = &ms;
    gp.pColorBlendState = &cb;
    gp.pDynamicState = &ds;
    gp.layout = V.pl;
    VK(vkCreateGraphicsPipelines(V.dev, VK_NULL_HANDLE, 1, &gp, nullptr, &V.pipe));

    F.mode = a.fg == "me" ? 2 : a.fg == "blend" ? 1 : 0;
    M.mode = a.mv == "off" ? MvMode::Off : a.mv == "on" ? MvMode::On : MvMode::Auto;
    M.sign = a.mv_sign;
    M.debug = a.mv_debug;
    if (M.mode != MvMode::Off && F.mode != 2) {
        if (a.mv != "auto") std::fprintf(stderr, "twviewer: --mv needs --fg me: ignored\n");
        M.mode = MvMode::Off;
    }
    if (F.mode) {
        fg_init();
        std::fprintf(stderr, "twviewer: frame generation %s (warp %s): the display runs one source frame behind\n", a.fg.c_str(),
                     a.fg_warp && !a.no_mouse ? "ON, F8 toggles: each shown frame is turned by the mouse movement since its game time" : "off");
    }
    make_swapchain(win);
    std::thread(recv_thread).detach();

    TwShm* shm = nullptr;
    Src src;
    bool warp = true;
    double offset_ms = a.offset_ms;
    uint32_t fi = 0;
    uint64_t last_frame_id = 0, frames = 0, src_frames = 0, last_src_id = 0;
    TwFrame cur;
    bool have_frame = false;
    uint64_t t_title = mono_ns();
    // frame generation state
    uint32_t fg_cur_buf = 0, fg_pcur = 0, fg_gen_frames = 0;
    bool fg_enabled = true, fg_cap_warned = false;
    int seen_fg = 0, seen_mult = 0, seen_q = 0;  // evdev press counters already applied
    std::signal(SIGUSR1, [](int) { ++g_key_q; });  // the same as F11, for test scripts
    int hi_made = 0;  // --unlocked: the last slot of this interval already made
    int fg_mult_sel = a.fg_mult, fg_q_sel = a.fg == "blend" ? 0 : a.fg_quality;
    FgQueue fg_queue;
    uint32_t fg_seq = 0;
    int fg_show_kind = -1, fg_show_id = 0;  // what the last popped entry says to draw (-1: the newest source frame)
    int fg_hi_n = 0;  // the multiplier while it is above kFgPregenMax (0: the queued path)
    bool fg_hi_mv = false;  // that interval's field is the game's motion
    uint32_t fg_t0_seq[2] = {0, 0};  // the interval whose masked copy of the real frame each parity's slot kMaxGen holds (0: none)
    uint64_t fg_show_content = 0;  // the game time of what is shown (FgEntry::content_ns), for the warp
    uint64_t fg_prev_present = 0;  // the present time of the interval's older source frame
    bool fg_warp_on = a.fg_warp && !a.no_mouse;
    M.cal_on = fg_warp_on;
    int seen_warp = 0;
    int fg_n = 0, fg_q = 0;  // the multiplier and quality the current interval's frames were generated with (fg_n 0: none yet)
     // fg_pcur: which private image holds the newest frame
    bool fg_have_prev = false, fg_luma_ok = false;
    int fg_cur_luma = 0;  // which luma buffer (0 = A, 1 = B) holds the newest frame's
    uint64_t fg_arrival = 0;
    double fg_ema = 0;
    bool fg_mv_now = false;  // this interval's frames use the game's motion
    MvRec mv_rec{};
    bool need_rebuild = false;
    uint64_t ns_fence = 0, ns_acquire = 0, ns_present = 0, ns_sleep = 0, iters = 0;  // where the loop waits (per second)
    double period_ns = 1e9 / 60;
    {
        SDL_DisplayMode dm;
        if (SDL_GetWindowDisplayMode(win, &dm) == 0 && dm.refresh_rate > 0) period_ns = 1e9 / dm.refresh_rate;
        std::fprintf(stderr, "twviewer: display refresh %.0f Hz\n", 1e9 / period_ns);
    }
    bool run = true;
    bool follow_hidden = false;
    int follow_miss = 0;
    uint64_t follow_checked = 0;
    while (run) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_QUIT) run = false;
            else if (e.type == SDL_KEYDOWN && !e.key.repeat) {
                const SDL_Keycode k = e.key.keysym.sym;
                if (k == SDLK_ESCAPE) run = false;
                else if (k == SDLK_w) warp = !warp;
                else if (k == SDLK_LEFTBRACKET) offset_ms -= 1;
                else if (k == SDLK_RIGHTBRACKET) offset_ms += 1;
                else if (k == SDLK_f && F.mode) {
                    fg_enabled = !fg_enabled;
                    std::printf("twviewer: fg %s\n", fg_enabled ? "on" : "off (source frames only)");
                    std::fflush(stdout);
                } else if (k == SDLK_m && F.mode) {
                    fg_mult_sel = fg_next_mult(fg_mult_sel);
                    std::printf("twviewer: fg multiplier x%d (from the next source frame)\n", fg_mult_sel);
                    std::fflush(stdout);
                } else if (k == SDLK_q && F.mode) {
                    fg_q_sel = (fg_q_sel + 1) % 4;
                    std::printf("twviewer: fg quality %d (from the next source frame)\n", fg_q_sel);
                    std::fflush(stdout);
                }
            }
        }
        if (!run) break;
        // The game has gone (its end of the socket closed and nothing came back for 3 s): an overlay left up would show its last
        // frame for ever (the tester, 2026-12-13, after Alt+F4).
        if (a.passthrough) {
            const uint64_t lost = g_lost_ns.load();
            if (lost && mono_ns_early() - lost > 3000000000ull) {
                std::fprintf(stderr, "twviewer: the game is gone, leaving\n");
                break;
            }
        }
        // --follow-title: on screen only while the game has the focus, so that another application can be brought to the front
        // (the overlay is keep-above and covers the whole output). Hidden: nothing is drawn, the game's own window shows.
        if (xdpy && !a.follow_title.empty()) {
            const uint64_t now = mono_ns_early();
            if (now - follow_checked > 100000000ull) {
                follow_checked = now;
                const bool is = x_active_title_is(xdpy, a.follow_title);
                follow_miss = is ? 0 : follow_miss + 1;
                const bool want_hidden = follow_miss >= 2;  // two polls in a row: no flicker on a focus hand-over
                if (want_hidden != follow_hidden) {
                    follow_hidden = want_hidden;
                    if (follow_hidden) SDL_HideWindow(win);
                    else {
                        SDL_ShowWindow(win);
                        // a re-mapped window came back UNDER the panel (the tester, 2026-12-13): the keep-above state is asked for again
                        SDL_SetWindowAlwaysOnTop(win, SDL_FALSE);
                        SDL_SetWindowAlwaysOnTop(win, SDL_TRUE);
                        x_raise(xdpy, xwin);
                        have_frame = false;  // start again from a fresh source frame
                        fg_have_prev = false;
                        fg_luma_ok = false;
                        fg_ema = 0;
                        fg_queue.clear();
                        fg_show_kind = -1;
                    }
                    std::fprintf(stderr, "twviewer: overlay %s (focus %s the game)\n", follow_hidden ? "hidden" : "shown", follow_hidden ? "left" : "on");
                }
            }
            if (follow_hidden) {
                bool fresh;
                {
                    std::lock_guard<std::mutex> lk(g_cfg_mu);
                    fresh = g_cfg_new;
                }
                if (!fresh) {  // a new configuration is still adopted below (its fds must not pile up)
                    SDL_Delay(20);
                    continue;
                }
            }
        }
        if (F.mode) {  // F9 / F10 / F11 from evdev (works while the game has the focus)
            const int kf = g_key_fg.load(), km = g_key_mult.load(), kq = g_key_q.load();
            for (const int kw = g_key_warp.load(); seen_warp < kw; ++seen_warp) {
                if (!a.fg_warp || a.no_mouse) continue;  // the mouse nodes are not open
                fg_warp_on = !fg_warp_on;
                std::printf("twviewer: warp on frame generation %s\n", fg_warp_on ? "on" : "off");
            }
            for (; seen_fg < kf; ++seen_fg) {
                fg_enabled = !fg_enabled;
                std::printf("twviewer: fg %s\n", fg_enabled ? "on" : "off (source frames only)");
            }
            for (; seen_mult < km; ++seen_mult) {
                fg_mult_sel = fg_next_mult(fg_mult_sel);
                std::printf("twviewer: fg multiplier x%d (from the next source frame)\n", fg_mult_sel);
            }
            for (; seen_q < kq; ++seen_q) {
                fg_q_sel = (fg_q_sel + 1) % 4;
                std::printf("twviewer: fg quality %d (from the next source frame)\n", fg_q_sel);
            }
            std::fflush(stdout);
        }
        {
            bool fresh;
            {
                std::lock_guard<std::mutex> lk(g_cfg_mu);
                fresh = g_cfg_new;
            }
            if (fresh) {
                adopt_cfg(src, a.force_copy);
                have_frame = false;
                fg_have_prev = false;
                fg_luma_ok = false;
                fg_ema = 0;
                fg_queue.clear();
                fg_show_kind = -1;
                if (!shm) {
                    const int fd = open(kShmPath, O_RDONLY | O_CLOEXEC);
                    if (fd >= 0) {
                        struct stat st {};
                        void* p = fstat(fd, &st) == 0 && static_cast<size_t>(st.st_size) >= sizeof(TwShm) ? mmap(nullptr, sizeof(TwShm), PROT_READ, MAP_SHARED, fd, 0) : MAP_FAILED;
                        close(fd);
                        if (p != MAP_FAILED) shm = static_cast<TwShm*>(p);
                    }
                    if (shm && shm->magic != kMagic) {  // a segment of another protocol version (an older layer): its records mean something else
                        std::fprintf(stderr, "twviewer: %s has magic 0x%x, not 0x%x: protocol mismatch\n", kShmPath, shm->magic, kMagic);
                        munmap(shm, sizeof(TwShm));
                        shm = nullptr;
                    }
                    if (!shm) std::fprintf(stderr, "twviewer: cannot map %s\n", kShmPath);
                }
            }
        }
        const uint64_t tw0 = mono_ns();
        VK(vkWaitForFences(V.dev, 1, &V.fence[fi], VK_TRUE, UINT64_MAX));
        const uint64_t tw1 = mono_ns();
        uint32_t ix;
        VkResult r = vkAcquireNextImageKHR(V.dev, V.sc, UINT64_MAX, V.acq[fi], VK_NULL_HANDLE, &ix);
        const uint64_t tw2 = mono_ns();
        ns_fence += tw1 - tw0;
        ns_acquire += tw2 - tw1;
        if (r == VK_ERROR_OUT_OF_DATE_KHR) {
            make_swapchain(win);
            continue;
        } else if (r == VK_SUBOPTIMAL_KHR) {  // still usable: rebuild only if the size really changed (a persistent SUBOPTIMAL must not rebuild every frame)
            VkSurfaceCapabilitiesKHR caps;
            if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(V.pd, V.surf, &caps) == VK_SUCCESS && caps.currentExtent.width != UINT32_MAX &&
                (caps.currentExtent.width != V.ext.width || caps.currentExtent.height != V.ext.height))
                need_rebuild = true;
        } else if (r != VK_SUCCESS) {
            std::fprintf(stderr, "twviewer: acquire failed %d\n", static_cast<int>(r));
            return 1;
        }
        VK(vkResetFences(V.dev, 1, &V.fence[fi]));
        fg_collect(static_cast<uint32_t>(fi));
        mv_collect(static_cast<uint32_t>(fi));
        const bool fg_cp = F.mode != 0 && F.ok;  // private copies are kept (and the warp is off) whenever --fg was given
        const bool fg_on = fg_cp && fg_enabled;  // generation and the paced schedule
        bool fg_new = false, fg_copy = false;

        // the newest frame, and the turn since its present time
        if (shm && src.n) {
            TwFrame f;
            if (read(*shm, f) && f.gen == src.gen && f.frame_id != 0) {
                const bool had = have_frame;
                const uint64_t prev_present = cur.present_ns;
                cur = f;
                have_frame = true;
                if (f.frame_id != last_src_id) {
                    ++src_frames;
                    last_src_id = f.frame_id;
                    if (fg_cp) {
                        fg_copy = true;
                        fg_pcur ^= 1;  // the newest frame goes into the older private image; the other one becomes prev
                        fg_n = 0;
                        // The game's motion for this frame: used, or ME, or hold (twmath.h mv_decide has the rules and the reasons)
                        fg_mv_now = false;
                        bool gen_ok = fg_on;
                        if (M.mode != MvMode::Off) {
                            const bool has = f.mv.slot != kNoSlot;
                            ++(has ? M.n_with : M.n_without);
                            if (had && fg_on && M.ok && fg_q_sel > 0) {
                                const bool good = has && f.mv.slot < M.n && f.mv.render_w == M.w && f.mv.render_h == M.h;
                                const MvDecision d = mv_decide(M.mode, true, good, f.mv.flags, M.prev_had, M.prev_frame, f.mv.frame);
                                if (d.use == MvUse::Hold) {
                                    gen_ok = false;
                                    ++M.n_hold;
                                } else if (d.use == MvUse::Use) {
                                    fg_mv_now = true;
                                    ++M.n_use;
                                    mv_rec.slot = f.mv.slot;
                                    double ax, ay;
                                    mv_axis_factors(f.mv.scale_x, f.mv.scale_y, M.sign, f.mv.render_w, f.mv.render_h, src.w, src.h, ax, ay);
                                    mv_rec.ax = static_cast<float>(ax);
                                    mv_rec.ay = static_cast<float>(ay);
                                } else {
                                    ++M.n_me;
                                }
                            }
                            M.prev_had = has;
                            M.prev_frame = f.mv.frame;
                        }
                        if (had) {
                            fg_have_prev = true;
                            fg_new = gen_ok;
                            fg_cur_luma ^= 1;
                            if (gen_ok) {
                                // both latched here: a change applies from the next source frame. Above kFgPregenMax the frames are
                                // made one per presented frame (fg_one): fg_record makes the field only (n = 1).
                                fg_hi_n = a.unlocked || fg_mult_sel > kFgPregenMax ? fg_mult_sel : 0;
                                fg_n = fg_hi_n ? 1 : fg_mult_sel;
                                fg_q = fg_q_sel;
                                ++fg_seq;
                            } else {
                                fg_queue.clear();
                                fg_show_kind = -1;
                                fg_luma_ok = false;  // no luma made for this frame
                                M.dbg_gen = -1;
                            }
                            fg_prev_present = prev_present;
                            if (f.present_ns > prev_present) fg_ema = ema_update(fg_ema, static_cast<double>(f.present_ns - prev_present));
                        }
                        fg_cur_buf = f.buf;
                        fg_arrival = mono_ns();
                    }
                }
            }
        }
        PC pc{};
        const double w = src.w ? src.w : 1, h = src.h ? src.h : 1;
        double dyaw = 0, dpitch = 0;
        pc.size[0] = static_cast<float>(w);
        pc.size[1] = static_cast<float>(h);
        pc.mark[0] = F.mode == 0 ? 0.0f : fg_enabled ? 2.0f : 1.0f;

        VkCommandBuffer c = V.cb[fi];
        vkResetCommandBuffer(c, 0);
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(c, &bi);
        if (src.copy && have_frame && cur.buf < src.n) {  // fallback: the dma-buf's bytes through the staging buffer
            std::memcpy(src.stage_ptr, src.map[cur.buf], static_cast<size_t>(src.stride) * src.h);
            VkBufferImageCopy bc{};
            bc.bufferRowLength = src.stride / 4;
            bc.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            bc.imageExtent = {src.w, src.h, 1};
            vkCmdCopyBufferToImage(c, src.stage, src.img[0], VK_IMAGE_LAYOUT_GENERAL, 1, &bc);
            VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
            mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
        }
        if (fg_copy && fg_cur_buf < src.n) fg_copy_in(c, src, fg_cur_buf, fg_pcur);
        if (fg_new && fg_have_prev && fg_cur_buf < src.n) {
            const bool t0 = fg_mv_now && fg_warp_on && !M.debug && !fg_hi_n;
            fg_hi_mv = fg_mv_now;
            fg_record(c, fi, fg_pcur ^ 1, fg_pcur, fg_cur_luma, !fg_luma_ok, fg_q, fg_n, static_cast<int>(fg_seq & 1) * kGenSlots, fg_mv_now ? &mv_rec : nullptr, t0);
            fg_t0_seq[fg_seq & 1] = t0 ? fg_seq : 0;
            if (fg_mv_now) {
                M.cal_t0[fi] = fg_prev_present;
                M.cal_t1[fi] = cur.present_ns;
            }
            M.dbg_gen = fg_mv_now && M.debug ? static_cast<int>(fg_seq & 1) * kGenSlots : -1;
            int gids[kMaxGen];
            for (int k = 0; k < kMaxGen; ++k) gids[k] = static_cast<int>(fg_seq & 1) * kGenSlots + k;
            fg_queue.push_interval(fg_arrival, fg_ema, fg_n, fg_seq, static_cast<int>(fg_pcur ^ 1), gids, fg_prev_present, cur.present_ns);
            fg_luma_ok = fg_q > 0 && !fg_mv_now;  // the motion path makes no luma
            fg_gen_frames += static_cast<uint32_t>(fg_n - 1);
        }
        // one queue entry per vblank at most: the real previous frame at arrival, then the generated ones, none skipped (see FgQueue)
        if (fg_on) {
            FgEntry en;
            if (fg_queue.pop_due(mono_ns(), en)) {
                fg_show_kind = en.kind;
                fg_show_id = en.id;
                fg_show_content = en.content_ns;
                if (en.kind == 0 && en.seq != 0 && fg_t0_seq[en.seq & 1] == en.seq) {  // the real frame's masked copy (fg_record t0)
                    fg_show_kind = 1;
                    fg_show_id = static_cast<int>(en.seq & 1) * kGenSlots + kMaxGen;
                }
            }
        }
        // The warp: the turn of the mouse since the game time of what is about to be shown. Without frame generation that is the
        // newest frame's present time; with it (--fg-warp), the queue entry's (the real previous frame, or a time between the two).
        {
            const bool fgw = fg_cp && fg_warp_on;
            pc.mark[1] = fgw && fg_on && fg_show_kind == 1 ? 1.0f : 0.0f;  // generated images carry the HUD mask in their alpha
            if (have_frame && (fg_cp ? fgw : warp)) {
                const uint64_t content = fg_cp && fg_on && fg_show_kind >= 0 && fg_show_content ? fg_show_content : cur.present_ns;
                const uint64_t off = static_cast<uint64_t>(std::max(0.0, offset_ms) * 1e6);
                const uint64_t since = content > off ? content - off : 0;
                double sx, sy;
                mouse_since(since, sx, sy);
                double rx = a.rad_per_count, ry = a.rad_per_count;
                // with frame generation and no --rad-per-count: from the game's motion (WarpCal); no warp until that is known, and
                // none while the mouse is not turning the camera (a menu)
                if (fgw && !a.rad_given && (!M.cal.rad_per_count(w, a.fov * M_PI / 180.0, rx, ry) || M.cal.gated)) rx = ry = 0;
                dyaw = sx * rx;
                dpitch = sy * ry;
            }
            const M3 H = homography(w, h, a.fov * M_PI / 180.0, dyaw, dpitch);
            for (int k = 0; k < 3; ++k) {
                pc.r0[k] = static_cast<float>(H.m[k]);
                pc.r1[k] = static_cast<float>(H.m[3 + k]);
                pc.r2[k] = static_cast<float>(H.m[6 + k]);
            }
        }
        // High multipliers: this vblank's own frame, at the time it falls on within the source interval (slot 0 is the real frame).
        int hi_slot = -1;
        if (fg_new) hi_made = 0;
        if (fg_on && fg_hi_n && fg_show_kind == 0 && fg_have_prev && fg_cur_buf < src.n && !(M.debug && fg_hi_mv)) {
            const uint64_t tn = mono_ns();
            const int k = fg_slot(tn, fg_arrival, fg_ema, fg_hi_n);
            hi_slot = static_cast<int>(fi);  // one image per frame in flight
            bool bound = false;
            auto make = [&](int j) {
                fg_one(c, static_cast<uint32_t>(fi), fg_pcur ^ 1, fg_pcur, fg_cur_luma, fg_q, static_cast<float>(fg_t(j, fg_hi_n)), hi_slot, fg_hi_mv, !bound);
                bound = true;
            };
            if (a.unlocked) {  // every slot up to the next vblank is made; only slot k, made last, is shown
                const int ahead = fg_slot(tn + static_cast<uint64_t>(period_ns), fg_arrival, fg_ema, fg_hi_n);
                for (int j = hi_made + 1; j <= ahead; ++j)
                    if (j != k) {
                        make(j);
                        ++fg_gen_frames;
                    }
                if (k > 0 && k > hi_made) ++fg_gen_frames;
                hi_made = std::max({hi_made, ahead, k});
            } else if (k > 0) {
                ++fg_gen_frames;
            }
            if (k > 0) make(k);
            else hi_slot = -1;
        }
        VkImageMemoryBarrier tb{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        tb.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        tb.srcQueueFamilyIndex = tb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        tb.image = V.sc_img[ix];
        tb.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        tb.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, nullptr, 0, nullptr, 1, &tb);
        VkRenderingAttachmentInfo ca{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        ca.imageView = V.sc_view[ix];
        ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ca.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        VkRenderingInfo rn{VK_STRUCTURE_TYPE_RENDERING_INFO};
        rn.renderArea = {{0, 0}, V.ext};
        rn.layerCount = 1;
        rn.colorAttachmentCount = 1;
        rn.pColorAttachments = &ca;
        vkCmdBeginRendering(c, &rn);
        if (have_frame && src.n) {
            const VkViewport vpt{0, 0, static_cast<float>(V.ext.width), static_cast<float>(V.ext.height + static_cast<uint32_t>(V.short_rows)), 0, 1};
            const VkRect2D sc{{0, 0}, V.ext};
            vkCmdSetViewport(c, 0, 1, &vpt);
            vkCmdSetScissor(c, 0, 1, &sc);
            vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_GRAPHICS, V.pipe);
            VkDescriptorSet dset = src.set[src.copy ? 0 : std::min(cur.buf, src.n - 1)];
            if (fg_cp) dset = (!fg_on || fg_show_kind < 0) ? F.pset[fg_pcur] : fg_show_kind == 1 ? F.gen_set[fg_show_id] : F.pset[fg_show_id];
            if (hi_slot >= 0) dset = F.gen_set[hi_slot];
            if (fg_cp && fg_on && M.dbg_gen >= 0) dset = F.gen_set[M.dbg_gen];  // --mv-debug: the field, not the frame
            vkCmdBindDescriptorSets(c, VK_PIPELINE_BIND_POINT_GRAPHICS, V.pl, 0, 1, &dset, 0, nullptr);
            vkCmdPushConstants(c, V.pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof pc, &pc);
            vkCmdDraw(c, 3, 1, 0, 0);
        }
        vkCmdEndRendering(c);
        VkImageMemoryBarrier pb = tb;
        pb.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        pb.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        pb.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        pb.dstAccessMask = 0;
        vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 1, &pb);
        vkEndCommandBuffer(c);
        const VkPipelineStageFlags wait = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.waitSemaphoreCount = 1;
        si.pWaitSemaphores = &V.acq[fi];
        si.pWaitDstStageMask = &wait;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &c;
        si.signalSemaphoreCount = 1;
        si.pSignalSemaphores = &V.rel[ix];
        VK(vkQueueSubmit(V.q, 1, &si, V.fence[fi]));
        VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
        pi.waitSemaphoreCount = 1;
        pi.pWaitSemaphores = &V.rel[ix];
        pi.swapchainCount = 1;
        pi.pSwapchains = &V.sc;
        pi.pImageIndices = &ix;
        const uint64_t t_pre = mono_ns();
        r = vkQueuePresentKHR(V.q, &pi);
        if (r == VK_ERROR_OUT_OF_DATE_KHR || need_rebuild) {
            make_swapchain(win);
            need_rebuild = false;
        }
        fi = (fi + 1) % Vk::kFif;
        if (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR) ++frames;  // counts presents that were made
        // Safety net: FIFO should block here for a vblank. A compositor that lets presents return at once (hidden window, no frame
        // callbacks) would make this loop spin at thousands of fps; hold it to the display's refresh instead.
        const uint64_t t_post = mono_ns();
        ns_present += t_post - t_pre;
        ++iters;
        // The hold is measured from the top of the iteration (tw0), not from the present: time already spent waiting on the fence
        // (the generation's GPU work) or in acquire counts against it. A fixed sleep after the present made a 4.5 ms fence wait
        // into a 10 ms iteration, and x2 of 56 fps showed as 92.
        if (static_cast<double>(t_post - t_pre) < 0.5 * period_ns) {
            const double left = 0.9 * period_ns - static_cast<double>(t_post - tw0);
            if (left > 0) {
                std::this_thread::sleep_for(std::chrono::nanoseconds(static_cast<int64_t>(left)));
                ns_sleep += mono_ns() - t_post;
            }
        }
        (void)last_frame_id;

        const uint64_t now = mono_ns();
        if (now - t_title >= 1000000000ull) {
            const double secs = static_cast<double>(now - t_title) / 1e9;
            if (!a.osd_file.empty()) {  // replaced whole (rename), so a reader never sees half a file
                const std::string tmp = a.osd_file + ".tmp";
                if (FILE* f = std::fopen(tmp.c_str(), "w")) {
                    std::fprintf(f, "Generated fps: %.0f\nShown fps: %.0f\n", fg_cp && fg_enabled ? static_cast<double>(fg_gen_frames) / secs : 0.0,
                                 static_cast<double>(frames) / secs);
                    std::fclose(f);
                    std::rename(tmp.c_str(), a.osd_file.c_str());
                }
            }
            char t[320];
            if (fg_cp && !fg_enabled) {
                std::snprintf(t, sizeof t, "twviewer %.0f fps displayed | source %.0f fps | fg OFF (source frames only)", static_cast<double>(frames) / secs,
                              static_cast<double>(src_frames) / secs);
            } else if (fg_cp) {
                std::snprintf(t, sizeof t, "twviewer %.0f fps displayed | source %.0f fps | fg x%d q%d | generated %.0f/s | ME %.2f ms | added latency %.1f ms | warp %s yaw %.2f pitch %.2f deg",
                              static_cast<double>(frames) / secs, static_cast<double>(src_frames) / secs, fg_mult_sel, fg_q_sel,
                              static_cast<double>(fg_gen_frames) / secs, F.me_n ? F.me_ms_sum / F.me_n : 0.0, fg_ema / 1e6,
                              fg_warp_on ? "ON" : "off", dyaw * 180 / M_PI, dpitch * 180 / M_PI);
                const double src_fps = static_cast<double>(src_frames) / secs;
                const bool over = src_fps * fg_mult_sel > 1e9 / period_ns + 0.5;
                if (over && !fg_cap_warned)
                    std::fprintf(stderr, "twviewer: fg x%d of %.0f source fps is %.0f fps, over the display's %.0f Hz: running anyway\n", fg_mult_sel, src_fps,
                                 src_fps * fg_mult_sel, 1e9 / period_ns);
                fg_cap_warned = over;
                F.me_ms_sum = 0;
                F.me_n = 0;
                fg_gen_frames = 0;
            } else {
                std::snprintf(t, sizeof t, "twviewer %.0f fps | source %.0f fps | warp %s | offset %.0f ms | yaw %.2f deg pitch %.2f deg%s", static_cast<double>(frames) / secs,
                              static_cast<double>(src_frames) / secs, warp ? "ON" : "off", offset_ms, dyaw * 180 / M_PI, dpitch * 180 / M_PI,
                              F.mode ? " | fg REQUESTED BUT OFF (copy mode or setup failed)" : "");
            }
            {
                const double it = iters ? static_cast<double>(iters) : 1.0;
                char bd[160];
                std::snprintf(bd, sizeof bd, " | loop ms/iter: fence %.2f acquire %.2f present %.2f sleep %.2f (%s)", static_cast<double>(ns_fence) / it / 1e6,
                              static_cast<double>(ns_acquire) / it / 1e6, static_cast<double>(ns_present) / it / 1e6, static_cast<double>(ns_sleep) / it / 1e6,
                              a.present_mode.c_str());
                const size_t len = std::strlen(t);
                if (len + 1 < sizeof t) std::snprintf(t + len, sizeof t - len, "%s", bd);
                ns_fence = ns_acquire = ns_present = ns_sleep = iters = 0;
            }
            if (M.mode != MvMode::Off && F.mode == 2) {
                std::fprintf(stderr, "twviewer: mv: %u frames with motion / %u without | generated with motion %u, with ME %u, held %u | mean |mv| %.2f output px%s\n",
                             M.n_with, M.n_without, M.n_use, M.n_me, M.n_hold, mv_mean_px(M.sum_q, M.blocks), M.ok ? "" : " (motion buffers not imported)");
                M.n_with = M.n_without = M.n_use = M.n_me = M.n_hold = 0;
                M.sum_q = M.blocks = 0;
                if (M.cal_on) {
                    double kx = 0, ky = 0;
                    const bool hx = M.cal.kx(kx), hy = M.cal.ky(ky);
                    std::fprintf(stderr, "twviewer: warp calibration: x %s %.4f px/count (%d sweeps), y %s %.4f (%d)%s%s\n", hx ? "known" : "learning", kx,
                                 M.cal.x.n, hy ? "known" : "learning", ky, M.cal.y.n, M.cal.gated ? " | mouse is not turning the camera: warp paused" : "",
                                 a.rad_given ? " | not used: --rad-per-count given" : "");
                }
            }
            SDL_SetWindowTitle(win, t);
            std::printf("%s\n", t);
            std::fflush(stdout);
            frames = src_frames = 0;
            t_title = now;
        }
    }
    vkDeviceWaitIdle(V.dev);
    return 0;
}
