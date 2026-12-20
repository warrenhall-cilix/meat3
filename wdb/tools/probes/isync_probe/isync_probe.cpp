// isync_probe: does a copy through memory shared between two devices wait for the OTHER device's unrelated work?
// (ruling 50; docs/stage2b/background/pacing-study.md section 14.)
//
// Per setup (who exports, what memory, which handle) a forked child makes both devices, shares one buffer and, for each
// "victim" device V and "other" device O: O runs a long job (copies between O-local buffers: "none", or into a sibling
// buffer bound to the shared VkDeviceMemory: "sib"); 3 ms later V submits a small copy that touches the shared buffer
// ("shared") or only V-local buffers ("unrel"); V's submit-to-fence time is compared with O's remaining job time.
// Also, for a dma-buf, what the dma-buf itself says while O's job runs: poll() on the fd and DMA_BUF_IOCTL_EXPORT_SYNC_FILE.
// One line per measurement: ISYNC setup=... victim=A|B job=none|sib touch=shared|unrel v_ms=.. o_rem_ms=.. blocks=0|1.
// Children isolate faults (a SIGBUS or a hang in one setup ends that child only).
#include <poll.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "report.h"
#include "vkh.h"

#if __has_include(<linux/dma-buf.h>)
#include <linux/dma-buf.h>
#endif
#ifndef DMA_BUF_IOCTL_EXPORT_SYNC_FILE
struct dma_buf_export_sync_file {
    uint32_t flags;
    int32_t fd;
};
#define DMA_BUF_SYNC_READ (1 << 0)
#define DMA_BUF_SYNC_WRITE (2 << 0)
#define DMA_BUF_IOCTL_EXPORT_SYNC_FILE _IOWR('b', 2, struct dma_buf_export_sync_file)
#endif

using namespace wdbt;

namespace {

constexpr VkBufferUsageFlags kUsage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
constexpr VkDeviceSize kJobBytes = 32ull << 20;    // one job copy
constexpr VkDeviceSize kSmall = 1ull << 20;        // the victim's copy
constexpr VkDeviceSize kShared = 8ull << 20;       // the shared buffer
constexpr VkDeviceSize kSib = kJobBytes;           // the sibling in the same memory

struct Opt {
    std::string gpu_a, gpu_b;
    double job_ms = 60;
};

// ---- raw buffers (the helpers allocate one buffer per memory; here a memory may hold two) ------------------------
struct Raw {
    Device* d = nullptr;
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    bool own_mem = true;
    VkDeviceSize alloc = 0;
    uint32_t type = 0;
    ~Raw() {
        if (!d || !d->dev || d->poisoned) return;
        if (buf) vkf.vkDestroyBuffer(d->dev, buf, nullptr);
        if (mem && own_mem) vkf.vkFreeMemory(d->dev, mem, nullptr);
    }
};

VkBuffer mk_buffer(Device& d, VkDeviceSize size, VkExternalMemoryHandleTypeFlags ext) {
    auto eb = sinit<VkExternalMemoryBufferCreateInfo>(VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO);
    eb.handleTypes = ext;
    auto bi = sinit<VkBufferCreateInfo>(VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO);
    bi.pNext = ext ? &eb : nullptr;
    bi.size = size;
    bi.usage = kUsage;
    VkBuffer b = VK_NULL_HANDLE;
    WDBT_VK(vkf.vkCreateBuffer(d.dev, &bi, nullptr, &b));
    return b;
}

// Exported memory of `kind` ("gtt": host-visible, not device-local; "vram": device-local, not host-visible) holding the
// shared buffer at offset 0 and (with_sib) a sibling buffer after it.
void make_export(Device& d, const char* kind, VkExternalMemoryHandleTypeFlagBits ht, bool with_sib, Raw* shared, Raw* sib) {
    shared->d = &d;
    shared->buf = mk_buffer(d, kShared, ht);
    VkMemoryRequirements r{};
    vkf.vkGetBufferMemoryRequirements(d.dev, shared->buf, &r);
    VkDeviceSize total = r.size;
    VkDeviceSize sib_off = 0;
    VkBuffer sb = VK_NULL_HANDLE;
    if (with_sib) {
        sb = mk_buffer(d, kSib, ht);
        VkMemoryRequirements rs{};
        vkf.vkGetBufferMemoryRequirements(d.dev, sb, &rs);
        sib_off = (total + rs.alignment - 1) / rs.alignment * rs.alignment;
        total = sib_off + rs.size;
        r.memoryTypeBits &= rs.memoryTypeBits;
    }
    const bool gtt = std::strcmp(kind, "gtt") == 0;
    int t = gtt ? d.find_type(r.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, VK_MEMORY_PROPERTY_HOST_CACHED_BIT)
                : d.find_type(r.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    if (t < 0) t = d.find_type(r.memoryTypeBits, gtt ? VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
    if (t < 0) throw std::runtime_error("no export memory type");
    auto ea = sinit<VkExportMemoryAllocateInfo>(VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO);
    ea.handleTypes = ht;
    auto ai = sinit<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
    ai.pNext = &ea;
    ai.allocationSize = total;
    ai.memoryTypeIndex = static_cast<uint32_t>(t);
    WDBT_VK(vkf.vkAllocateMemory(d.dev, &ai, nullptr, &shared->mem));
    shared->alloc = total;
    shared->type = static_cast<uint32_t>(t);
    WDBT_VK(vkf.vkBindBufferMemory(d.dev, shared->buf, shared->mem, 0));
    if (with_sib) {
        sib->d = &d;
        sib->buf = sb;
        sib->mem = shared->mem;
        sib->own_mem = false;
        WDBT_VK(vkf.vkBindBufferMemory(d.dev, sb, shared->mem, sib_off));
    }
}

int export_mem_fd(Device& d, VkDeviceMemory m, VkExternalMemoryHandleTypeFlagBits ht) {
    auto gi = sinit<VkMemoryGetFdInfoKHR>(VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR);
    gi.memory = m;
    gi.handleType = ht;
    int fd = -1;
    WDBT_VK(vkf.vkGetMemoryFdKHR(d.dev, &gi, &fd));
    return fd;
}

void import_fd(Device& d, int fd, VkExternalMemoryHandleTypeFlagBits ht, VkDeviceSize alloc, Raw* out) {
    out->d = &d;
    out->buf = mk_buffer(d, kShared, ht);
    VkMemoryRequirements r{};
    vkf.vkGetBufferMemoryRequirements(d.dev, out->buf, &r);
    uint32_t bits = r.memoryTypeBits;
    if (ht == VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT) {
        auto fp = sinit<VkMemoryFdPropertiesKHR>(VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR);
        WDBT_VK(vkf.vkGetMemoryFdPropertiesKHR(d.dev, ht, fd, &fp));
        bits &= fp.memoryTypeBits;
    }
    int t = -1;
    for (uint32_t i = 0; i < d.mem.memoryTypeCount; ++i)
        if (bits >> i & 1u) { t = static_cast<int>(i); break; }
    if (t < 0) throw std::runtime_error("no import memory type");
    const int dfd = dup(fd);
    auto ii = sinit<VkImportMemoryFdInfoKHR>(VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR);
    ii.handleType = ht;
    ii.fd = dfd;
    auto ai = sinit<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
    ai.pNext = &ii;
    ai.allocationSize = alloc;
    ai.memoryTypeIndex = static_cast<uint32_t>(t);
    const VkResult vr = vkf.vkAllocateMemory(d.dev, &ai, nullptr, &out->mem);
    if (vr != VK_SUCCESS) {
        close(dfd);
        throw VkFail(vr, "import vkAllocateMemory");
    }
    out->type = static_cast<uint32_t>(t);
    WDBT_VK(vkf.vkBindBufferMemory(d.dev, out->buf, out->mem, 0));
}

void import_host(Instance& inst, Device& d, void* p, VkDeviceSize len, Raw* out) {
    constexpr auto ht = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    auto fn = reinterpret_cast<PFN_vkGetMemoryHostPointerPropertiesEXT>(vkf.vkGetInstanceProcAddr(inst.h, "vkGetMemoryHostPointerPropertiesEXT"));
    if (!fn || !d.has_ext("VK_EXT_external_memory_host")) throw std::runtime_error("no VK_EXT_external_memory_host");
    out->d = &d;
    out->buf = mk_buffer(d, kShared, ht);
    VkMemoryRequirements r{};
    vkf.vkGetBufferMemoryRequirements(d.dev, out->buf, &r);
    auto hp = sinit<VkMemoryHostPointerPropertiesEXT>(VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT);
    WDBT_VK(fn(d.dev, ht, p, &hp));
    const int t = d.find_type(r.memoryTypeBits & hp.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, 0, VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    if (t < 0) throw std::runtime_error("no host-pointer memory type");
    auto ii = sinit<VkImportMemoryHostPointerInfoEXT>(VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT);
    ii.handleType = ht;
    ii.pHostPointer = p;
    auto ai = sinit<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
    ai.pNext = &ii;
    ai.allocationSize = len;
    ai.memoryTypeIndex = static_cast<uint32_t>(t);
    WDBT_VK(vkf.vkAllocateMemory(d.dev, &ai, nullptr, &out->mem));
    out->type = static_cast<uint32_t>(t);
    WDBT_VK(vkf.vkBindBufferMemory(d.dev, out->buf, out->mem, 0));
}

void local(Device& d, VkDeviceSize size, Raw* out) {
    out->d = &d;
    out->buf = mk_buffer(d, size, 0);
    VkMemoryRequirements r{};
    vkf.vkGetBufferMemoryRequirements(d.dev, out->buf, &r);
    int t = d.find_type(r.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    if (t < 0) t = d.find_type(r.memoryTypeBits, 0, 0);
    auto ai = sinit<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
    ai.allocationSize = r.size;
    ai.memoryTypeIndex = static_cast<uint32_t>(t);
    WDBT_VK(vkf.vkAllocateMemory(d.dev, &ai, nullptr, &out->mem));
    WDBT_VK(vkf.vkBindBufferMemory(d.dev, out->buf, out->mem, 0));
}

VkCommandBuffer rec(Device& d, VkBuffer src, VkBuffer dst, VkDeviceSize n, uint32_t reps) {
    VkCommandBuffer cb = d.alloc_cb();
    d.begin(cb);
    const VkBufferCopy rg{0, 0, n};
    for (uint32_t i = 0; i < reps; ++i) {
        vkf.vkCmdCopyBuffer(cb, src, dst, 1, &rg);
        if (i + 1 < reps)
            cmd_barrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                        VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT);
    }
    d.end(cb);
    return cb;
}

double ms_since(uint64_t t0) { return ns_to_ms(now_ns() - t0); }

double run_once(Device& d, VkCommandBuffer cb, VkFence f) {
    Device::Submit s;
    s.cb = cb;
    s.fence = f;
    const uint64_t t0 = now_ns();
    WDBT_VK(d.submit(s));
    d.wait_fence(f, "once");
    const double ms = ms_since(t0);
    d.reset_fence(f);
    return ms;
}

// What the dma-buf says now: poll POLLIN (no pending writer) / POLLOUT (no pending fence at all), and whether an
// exported sync file (read+write fences) is still pending.
std::string dmabuf_state(int fd) {
    if (fd < 0) return "-";
    pollfd p{fd, POLLIN | POLLOUT, 0};
    const int pr = poll(&p, 1, 0);
    char b[128];
    dma_buf_export_sync_file es{DMA_BUF_SYNC_READ | DMA_BUF_SYNC_WRITE, -1};
    int sf_pending = -1;
    if (ioctl(fd, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &es) == 0) {
        pollfd q{es.fd, POLLIN, 0};
        sf_pending = poll(&q, 1, 0) == 1 ? 0 : 1;
        close(es.fd);
    }
    std::snprintf(b, sizeof b, "poll_in=%d poll_out=%d syncfile_pending=%d", pr > 0 && (p.revents & POLLIN) ? 1 : 0,
                  pr > 0 && (p.revents & POLLOUT) ? 1 : 0, sf_pending);
    return b;
}

struct Pair {
    Device* dev[2];  // 0 = A, 1 = B
    Raw* shared[2];  // each device's view of the shared buffer
    Raw* sib = nullptr;     // sibling in the exporter's memory
    int sib_dev = -1;
    int dmabuf_fd = -1;
};

// One measurement: O runs its job; 3 ms later V copies; returns v_ms and O's remaining time.
void measure(const char* setup, Pair& p, int v, const char* job, const char* touch, const Opt& o, uint32_t reps_o) {
    const int ov = 1 - v;
    Device& V = *p.dev[v];
    Device& O = *p.dev[ov];
    Raw ol1, ol2, vl1, vl2;
    local(O, kJobBytes, &ol1);
    local(O, kJobBytes, &ol2);
    local(V, kSmall, &vl1);
    local(V, kSmall, &vl2);
    const bool sib_job = std::strcmp(job, "sib") == 0;
    VkBuffer jdst = sib_job ? p.sib->buf : ol2.buf;
    VkCommandBuffer jcb = rec(O, ol1.buf, jdst, kJobBytes, reps_o);
    const bool sh = std::strcmp(touch, "shared") == 0;
    // victim copy: shared -> local when V is the consumer (A reads), local -> shared when V writes; both touch it.
    VkCommandBuffer vcb = sh ? (v == 0 ? rec(V, p.shared[v]->buf, vl2.buf, kSmall, 1) : rec(V, vl1.buf, p.shared[v]->buf, kSmall, 1))
                             : rec(V, vl1.buf, vl2.buf, kSmall, 1);
    VkFence fo = O.make_fence(), fv = V.make_fence();
    const double idle = run_once(V, vcb, fv);
    const double job_alone = run_once(O, jcb, fo);
    for (int rep = 0; rep < 3; ++rep) {
        Device::Submit so;
        so.cb = jcb;
        so.fence = fo;
        const uint64_t tj = now_ns();
        WDBT_VK(O.submit(so));
        std::this_thread::sleep_for(std::chrono::milliseconds(3));
        const std::string st = dmabuf_state(p.dmabuf_fd);
        Device::Submit sv;
        sv.cb = vcb;
        sv.fence = fv;
        const uint64_t t0 = now_ns();
        WDBT_VK(V.submit(sv));
        V.wait_fence(fv, "victim");
        const double v_ms = ms_since(t0);
        O.wait_fence(fo, "job");
        const double o_rem = ms_since(t0);
        const double o_tot = ms_since(tj);
        const std::string st_after = dmabuf_state(p.dmabuf_fd);
        V.reset_fence(fv);
        O.reset_fence(fo);
        const bool blocks = v_ms > 0.5 * o_rem && v_ms > idle + 2.0;
        std::printf("ISYNC setup=%s victim=%s job=%s touch=%s rep=%d v_ms=%.3f v_idle_ms=%.3f o_rem_ms=%.3f o_job_ms=%.3f o_job_alone_ms=%.3f blocks=%d during:[%s] after:[%s]\n",
                    setup, v == 0 ? "A" : "B", job, touch, rep + 1, v_ms, idle, o_rem, o_tot, job_alone, blocks ? 1 : 0, st.c_str(),
                    st_after.c_str());
        std::fflush(stdout);
    }
    O.destroy_fence(fo);
    V.destroy_fence(fv);
    O.free_cb(jcb);
    V.free_cb(vcb);
}

uint32_t calibrate(Device& d, double target_ms) {
    Raw l1, l2;
    local(d, kJobBytes, &l1);
    local(d, kJobBytes, &l2);
    VkFence f = d.make_fence();
    VkCommandBuffer cb = rec(d, l1.buf, l2.buf, kJobBytes, 4);
    run_once(d, cb, f);
    const double ms = run_once(d, cb, f) / 4.0;
    d.free_cb(cb);
    d.destroy_fence(f);
    uint32_t reps = static_cast<uint32_t>(target_ms / std::max(ms, 0.01));
    reps = std::max(4u, std::min(reps, 4000u));
    std::printf("ISYNC_CAL dev=%s copy32m_ms=%.3f reps=%u\n", d.label.c_str(), ms, reps);
    return reps;
}

// One setup in this process.
int run_setup(const std::string& setup, const Opt& o) {
    Instance inst;
    create_instance(inst, false);
    Selection sel;
    std::string err;
    if (!select_devices(inst, o.gpu_a, o.gpu_b, false, 0, &sel, &err)) {
        std::printf("ISYNC setup=%s fail=selection:%s\n", setup.c_str(), err.c_str());
        return 1;
    }
    DeviceOpts dopts;
    dopts.external = true;
    dopts.host_import = true;
    Device A, B;
    A.create(*sel.a, "A", dopts, 20);
    B.create(*sel.b, "B", dopts, 20);
    Device* dv[2] = {&A, &B};
    std::printf("ISYNC_DEV setup=%s A=%s(%s) B=%s(%s) bda=%d/%d\n", setup.c_str(), A.name.c_str(), A.bdf.c_str(), B.name.c_str(),
                B.bdf.c_str(), A.bda ? 1 : 0, B.bda ? 1 : 0);
    const uint32_t reps[2] = {calibrate(A, o.job_ms), calibrate(B, o.job_ms)};
    // setup = <exporter a|b|host>_<gtt|vram>[_opaque]
    Raw sh_exp, sib, sh_imp;
    Pair p;
    p.dev[0] = &A;
    p.dev[1] = &B;
    void* host = MAP_FAILED;
    const VkDeviceSize hlen = 8ull << 20;
    if (setup == "host") {
        host = mmap(nullptr, hlen, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (host == MAP_FAILED) throw std::runtime_error("mmap");
        std::memset(host, 0x5a, hlen);
        import_host(inst, A, host, hlen, &sh_exp);
        import_host(inst, B, host, hlen, &sh_imp);
        p.shared[0] = &sh_exp;
        p.shared[1] = &sh_imp;
    } else {
        const int e = setup[0] == 'b' ? 1 : 0;
        const bool vram = setup.find("vram") != std::string::npos;
        const bool opaque = setup.find("opaque") != std::string::npos;
        const auto ht = opaque ? VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT : VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        make_export(*dv[e], vram ? "vram" : "gtt", ht, true, &sh_exp, &sib);
        const int fd = export_mem_fd(*dv[e], sh_exp.mem, ht);
        try {
            import_fd(*dv[1 - e], fd, ht, sh_exp.alloc, &sh_imp);
        } catch (const std::exception& ex) {
            std::printf("ISYNC setup=%s fail=import:%s\n", setup.c_str(), ex.what());
            close(fd);
            return 1;
        }
        p.shared[e] = &sh_exp;
        p.shared[1 - e] = &sh_imp;
        p.sib = &sib;
        p.sib_dev = e;
        p.dmabuf_fd = opaque ? -1 : fd;
        std::printf("ISYNC_SHARE setup=%s exporter=%s type_exp=%s type_imp=%s alloc=%llu\n", setup.c_str(), e ? "B" : "A",
                    dv[e]->describe_type(sh_exp.type).c_str(), dv[1 - e]->describe_type(sh_imp.type).c_str(),
                    static_cast<unsigned long long>(sh_exp.alloc));
    }
    // First use on both devices (shared -> local), so the import is resident.
    for (int v = 0; v < 2; ++v) {
        Raw l;
        local(*dv[v], kSmall, &l);
        VkFence f = dv[v]->make_fence();
        VkCommandBuffer cb = rec(*dv[v], p.shared[v]->buf, l.buf, kSmall, 1);
        run_once(*dv[v], cb, f);
        dv[v]->free_cb(cb);
        dv[v]->destroy_fence(f);
    }
    for (int v = 0; v < 2; ++v) {
        const int ov = 1 - v;
        measure(setup.c_str(), p, v, "none", "shared", o, reps[ov]);
        measure(setup.c_str(), p, v, "none", "unrel", o, reps[ov]);
        if (p.sib_dev == ov) measure(setup.c_str(), p, v, "sib", "shared", o, reps[ov]);
    }
    A.destroy();
    B.destroy();
    if (host != MAP_FAILED) munmap(host, hlen);
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    std::vector<OptSpec> specs = common_opts();
    specs.push_back({"setups", true, "comma list of b_gtt,b_vram,a_gtt,a_vram,host,b_gtt_opaque (default all)"});
    specs.push_back({"job-ms", true, "the other device's job length (default 60)"});
    Args args;
    std::string err;
    if (!args.parse(argc, argv, specs, &err) || args.has("help")) {
        std::fprintf(args.has("help") ? stdout : stderr, "%s%s", err.empty() ? "" : (err + "\n").c_str(),
                     Args::help_text("isync_probe", "Cross-device implicit-synchronisation probe.", specs).c_str());
        return args.has("help") ? 0 : 2;
    }
    Opt o;
    o.gpu_a = args.str("gpu-a");
    o.gpu_b = args.str("gpu-b");
    o.job_ms = args.f64("job-ms", 60);
    std::string list = args.str("setups", "b_gtt,b_vram,a_gtt,a_vram,host,b_gtt_opaque");
    std::vector<std::string> setups;
    for (size_t i = 0; i <= list.size();) {
        size_t j = list.find(',', i);
        if (j == std::string::npos) j = list.size();
        if (j > i) setups.push_back(list.substr(i, j - i));
        i = j + 1;
    }
    int bad = 0;
    for (const std::string& s : setups) {
        std::fflush(stdout);
        const pid_t pid = fork();
        if (pid == 0) {
            alarm(60);
            int rc = 1;
            try {
                rc = run_setup(s, o);
            } catch (const std::exception& e) {
                std::printf("ISYNC setup=%s fail=%s\n", s.c_str(), e.what());
            }
            std::fflush(stdout);
            _exit(rc);
        }
        int st = 0;
        waitpid(pid, &st, 0);
        if (WIFSIGNALED(st)) std::printf("ISYNC setup=%s child_signal=%d\n", s.c_str(), WTERMSIG(st));
        const int rc = WIFEXITED(st) ? WEXITSTATUS(st) : 128;
        std::printf("ISYNC_END setup=%s rc=%d\n", s.c_str(), rc);
        bad += rc != 0;
    }
    return bad ? 1 : 0;
}
