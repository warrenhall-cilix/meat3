// mem_shadow: wdb_smoke-independent check of the shadow rung (src/layer/mirror/memory.cpp). Runs against the loaded layer in
// mirror mode: persistent and per-frame maps, partial pages, flush, unmap/remap and a GPU round trip, with the layer's own
// WDB_TEST_MEM=verify comparison (after every submit, every shadow page that holds data must equal A's and B's real memory).
// The verdict comes from the MIRROR_MEM_TOTAL line of the layer log (verify_pages > 0, no mismatches) and from the data the GPU
// read back through A. Usage: mem_shadow [log file] [extra WDB_TEST_MEM items, e.g. noncoherent] [gpu_half|dirty_init|gpu_first|never_mapped]
// Every mode ends with one line for scripts (run_stage1.sh shadow_uffd, test-mirror-lavapipe.sh):
//   MEM_SHADOW_RESULT mode=<default|gpu_half|dirty_init|gpu_first|never_mapped> backend=<dirty backend> result=<PASS|FAIL> gpu_lost=<n|-> cpu_lost=<n|->
//   garbage=<n|-> diff_bytes=<n> scan_us=<n> diff_us=<n> init_zero_us_max=<n> shadow_allocs=<n>     (-1: not in the layer log)
//
// The shadow rung must really be taken: WDB_TEST_MEM always carries no_shared (unless the extra items ask for the hostptr /
// dmabuf rung and neither no_shared nor shadow), because on a real driver whose dma-buf or host-pointer probe passes (RADV) the
// device ceiling is dmabuf / hostptr and the upload allocations would otherwise be shared, not shadowed (lavapipe is always
// shadow, which hid this until the first RADV run). Since 2026-11-17 the layer's `shadow` token caps the shared rungs too; the
// explicit no_shared stays so the test does not depend on that. Every mode fails when the layer shadowed nothing
// (shadow_allocs=0), so a run in which the shadow path was never taken cannot pass on data that simply went straight to A.
// When the extra items do ask for a shared rung, the default mode checks that the allocations were shared, and the modes that
// only mean something with a shadow (gpu_half, dirty_init, gpu_first, never_mapped) skip: MEM_SHADOW_RESULT ... result=SKIP
// reason=shared_rung_requested, exit 0.
//
// gpu_half (WP11a, run under each WDB_DIRTY backend): the GPU fills half a page of a persistently mapped upload allocation
// and the CPU then writes the other half without invalidating (the D3D12 UPLOAD contract allows the GPU write to land, the
// CPU never reads it). The twin-diff write-back must send only the CPU's bytes: A keeps the GPU's half. A whole-page copy
// (the old write-back) puts the shadow's stale bytes over it. Also checks that an invalidate refreshes the shadow from A
// and that those bytes are not written back, while CPU writes made before the invalidate and not yet written back survive it
// (the three-way merge: the shadow keeps them and they still reach A). Runs without the layer's verify mode (written before WP11b, when its
// comparison of shadow and A flagged the GPU-written half; the GPU-write detector now skips such pages).
//
// dirty_init (WDB_TEST_MEM=dirty_init): the layer fills A's and B's real memory with 0xA5 (a driver that hands out non-zero
// memory) before it sets up a shadow; the shadow and twin start at zero, so the layer must zero A and B too (all four copies start
// identical). The application writes zeros (plus one marker byte per page): A and B must end up exactly as written, with no 0xA5
// left, checked by the layer's verify comparison (A and B) and by a GPU readback of A. Also maps one large allocation
// (MEM_SHADOW_BIG_MIB, default 256; 0 = none) so the log shows the cost of the zeroing (init_zero_us_max).
//
// gpu_first (WDB_TEST_MEM=dirty_init, which takes the zeroing initialisation): the GPU fills one page and half of another of an
// upload allocation BEFORE the application first maps it, then the CPU maps it and writes the other half and a third page. A
// must keep every GPU-written byte the CPU did not touch: the layer establishes A == B == shadow == twin at allocation, not at
// the first map (zeroing at the first map would wipe the GPU's bytes). The shadow shows zeros there (no invalidate).
//
// never_mapped: allocates and frees upload allocations without mapping them (their shadows are made at allocation), then
// allocates one more, maps, writes, submits and reads it back through the GPU. A freed shadow must leave the dirty tracker:
// a stale range at a reused address would take the new shadow's faults (uffd_sync), so its writes would never reach A. Fails
// on any "shadow could not be tracked" warning too (the tracker refuses a range that overlaps a registered one).
#include <dlfcn.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace {

int g_fail = 0;
#define CHECK(c, ...)                                  \
    do {                                               \
        if (!(c)) {                                    \
            std::fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
            std::fprintf(stderr, __VA_ARGS__);         \
            std::fprintf(stderr, "\n");                \
            ++g_fail;                                  \
        }                                              \
    } while (0)
#define VK(call)                                                                                   \
    do {                                                                                           \
        VkResult r_ = (call);                                                                      \
        if (r_ < 0) {                                                                              \
            std::fprintf(stderr, "FAIL %s:%d: %s = %d\n", __FILE__, __LINE__, #call, static_cast<int>(r_)); \
            std::exit(2);                                                                          \
        }                                                                                          \
    } while (0)

PFN_vkGetInstanceProcAddr gipa;
VkInstance inst;
VkDevice dev;
#define FN(name) auto name = reinterpret_cast<PFN_##name>(gipa(inst, #name))

// What the layer logged: the last MIRROR_MEM_TOTAL / MIRROR_MEM why=destroy / MIRROR_DIRTY lines and the MIRROR_ASSERT verdict.
// Pages the GPU wrote are skipped by the layer's verify comparison (GPU-write detector, verify_skipped_gpu_pages), so every
// MIRROR_ASSERT shadow page line fails, under record_only too.
struct LayerLog {
    std::string total, dirty, mem;
    long long untracked = 0;
};
LayerLog read_log(const std::string& path) {
    usleep(300000);
    LayerLog l;
    std::ifstream f(path);
    std::string line;
    while (std::getline(f, line)) {
        if (line.find("MIRROR_MEM_TOTAL") != std::string::npos) l.total = line;
        if (line.find("MIRROR_DIRTY backend=") != std::string::npos) l.dirty = line;
        if (line.find("MIRROR_MEM why=destroy") != std::string::npos) l.mem = line;
        if (line.find("MIRROR_DIRTY a shadow could not be tracked") != std::string::npos) {
            std::fprintf(stderr, "%s\n", line.c_str());
            ++l.untracked;
        }
        if (line.find("MIRROR_ASSERT shadow page") != std::string::npos) {
            std::fprintf(stderr, "%s\n", line.c_str());
            ++g_fail;
        }
    }
    return l;
}
// key=<integer> of a record line; -1 when absent.
long long numf(const std::string& line, const char* key) {
    const size_t at = line.find(std::string(" ") + key + "=");
    return at == std::string::npos ? -1 : std::atoll(line.c_str() + at + std::strlen(key) + 2);
}
std::string backend_of(const LayerLog& l) {
    const size_t at = l.dirty.find("backend=");
    if (at == std::string::npos) return "-";
    const size_t end = l.dirty.find(' ', at);
    return l.dirty.substr(at + 8, end == std::string::npos ? std::string::npos : end - at - 8);
}
std::string count_or_dash(long long v) { return v < 0 ? "-" : std::to_string(v); }
// The extra items ask for a shared rung (hostptr / dmabuf without no_shared): the allocations are shared, not shadowed.
bool g_shared_rung = false;
// Every mode except the shared-rung one: the layer must have shadowed the allocations (MIRROR_MEM shadow_allocs > 0).
void check_shadowed(const LayerLog& l) {
    if (g_shared_rung) return;
    CHECK(numf(l.mem, "shadow_allocs") > 0, "nothing was shadowed (shadow_allocs=%lld shared_allocs=%lld direct_allocs=%lld): the shadow path was not taken",
          numf(l.mem, "shadow_allocs"), numf(l.mem, "shared_allocs"), numf(l.mem, "direct_allocs"));
}
void print_result(const char* mode, const LayerLog& l, long long gpu_lost, long long cpu_lost, long long garbage) {
    std::printf("MEM_SHADOW_RESULT mode=%s backend=%s result=%s gpu_lost=%s cpu_lost=%s garbage=%s diff_bytes=%lld scan_us=%lld diff_us=%lld init_zero_us_max=%lld shadow_allocs=%lld\n",
                mode, backend_of(l).c_str(), g_fail ? "FAIL" : "PASS", count_or_dash(gpu_lost).c_str(), count_or_dash(cpu_lost).c_str(), count_or_dash(garbage).c_str(),
                numf(l.total, "diff_bytes"), numf(l.total, "scan_us"), numf(l.total, "diff_us"), numf(l.mem, "init_zero_us_max"), numf(l.mem, "shadow_allocs"));
}
// Whole-token match in a comma list (as the layer's test_mem_has: "shadow" is not "shadow_cached").
bool has_token(const std::string& list, const char* tok) {
    std::stringstream ss(list);
    std::string t;
    while (std::getline(ss, t, ','))
        if (t == tok) return true;
    return false;
}

struct Rng {
    uint64_t s = 0x9E3779B97F4A7C15ull;
    uint64_t next() { s ^= s >> 12; s ^= s << 25; s ^= s >> 27; return s * 0x2545F4914F6CDD1Dull; }
};

}  // namespace

int main(int argc, char** argv) {
    // Line-buffered: an abort at exit (RADV Stage 1: glibc free() during exit(), after the Vulkan teardown) must not swallow
    // MEM_SHADOW_RESULT.
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    const std::string log = argc > 1 ? argv[1] : "/tmp/mem_shadow.log";
    const std::string extra = (argc > 2 && argv[2][0]) ? std::string(",") + argv[2] : "";
    const bool gpu_half = argc > 3 && std::strcmp(argv[3], "gpu_half") == 0;
    const bool dirty_init = argc > 3 && std::strcmp(argv[3], "dirty_init") == 0;
    const bool gpu_first = argc > 3 && std::strcmp(argv[3], "gpu_first") == 0;
    const bool never_mapped = argc > 3 && std::strcmp(argv[3], "never_mapped") == 0;
    ::setenv("WDB_ENABLE", "1", 0);
    ::setenv("WDB_MODE", "mirror", 0);
    ::setenv("WDB_TEST_SAME_DEVICE", "1", 0);
    ::setenv("WDB_LOG", log.c_str(), 1);
    g_shared_rung = (has_token(extra, "hostptr") || has_token(extra, "dmabuf")) && !has_token(extra, "no_shared") && !has_token(extra, "shadow");
    if (g_shared_rung && (gpu_half || dirty_init || gpu_first || never_mapped)) {
        // Twin-diff write-back, shadow initialisation and tracker removal exist only for shadows: on a shared rung these
        // modes would fail on counters that stay 0 (diff_bytes, verify_pages) or pass without testing anything.
        std::fprintf(stderr, "SKIP mem_shadow %s: the extra items (%s) ask for a shared rung, and this mode needs a shadow\n", argv[3], extra.c_str() + 1);
        std::printf("MEM_SHADOW_RESULT mode=%s backend=- result=SKIP reason=shared_rung_requested gpu_lost=- cpu_lost=- garbage=- diff_bytes=-1 scan_us=-1 "
                    "diff_us=-1 init_zero_us_max=-1 shadow_allocs=-1\n",
                    argv[3]);
        return 0;
    }
    ::setenv("WDB_TEST_MEM",
             (std::string(gpu_half || never_mapped ? "shadow_cached" : gpu_first ? "shadow_cached,dirty_init" : dirty_init ? "shadow_cached,verify,dirty_init" : "shadow_cached,verify") +
              (g_shared_rung ? "" : ",no_shared") + extra)
                 .c_str(),
             1);
    ::unlink(log.c_str());

    void* lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!lib) { std::fprintf(stderr, "no libvulkan.so.1\n"); return 2; }
    gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(lib, "vkGetInstanceProcAddr"));
    auto createInstance = reinterpret_cast<PFN_vkCreateInstance>(gipa(nullptr, "vkCreateInstance"));
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, "mem_shadow", 1, "none", 1, VK_API_VERSION_1_1};
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, nullptr, 0, &app, 0, nullptr, 0, nullptr};
    VK(createInstance(&ici, nullptr, &inst));
    FN(vkEnumeratePhysicalDevices);
    FN(vkGetPhysicalDeviceMemoryProperties);
    FN(vkGetPhysicalDeviceQueueFamilyProperties);
    FN(vkCreateDevice);
    FN(vkGetDeviceProcAddr);
    FN(vkDestroyInstance);
    uint32_t n = 1;
    VkPhysicalDevice pd = nullptr;
    VK(vkEnumeratePhysicalDevices(inst, &n, &pd));
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    uint32_t qf = 0, nq = 8;
    VkQueueFamilyProperties qp[8];
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qp);
    for (uint32_t i = 0; i < nq; ++i)
        if (qp[i].queueFlags & VK_QUEUE_TRANSFER_BIT) { qf = i; break; }
    float prio = 1;
    VkDeviceQueueCreateInfo dq{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, qf, 1, &prio};
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, nullptr, 0, 1, &dq, 0, nullptr, 0, nullptr, nullptr};
    VK(vkCreateDevice(pd, &dci, nullptr, &dev));
#define DF(name) auto name = reinterpret_cast<PFN_##name>(vkGetDeviceProcAddr(dev, #name))
    DF(vkGetDeviceQueue); DF(vkCreateBuffer); DF(vkGetBufferMemoryRequirements); DF(vkAllocateMemory); DF(vkBindBufferMemory);
    DF(vkMapMemory); DF(vkUnmapMemory); DF(vkFlushMappedMemoryRanges); DF(vkInvalidateMappedMemoryRanges); DF(vkCreateCommandPool);
    DF(vkAllocateCommandBuffers); DF(vkBeginCommandBuffer); DF(vkEndCommandBuffer); DF(vkCmdCopyBuffer); DF(vkQueueSubmit);
    DF(vkCreateFence); DF(vkWaitForFences); DF(vkResetFences); DF(vkFreeMemory); DF(vkDestroyBuffer); DF(vkDestroyFence);
    DF(vkDestroyCommandPool); DF(vkDestroyDevice); DF(vkDeviceWaitIdle); DF(vkCreateEvent); DF(vkSetEvent); DF(vkDestroyEvent);
    DF(vkCmdFillBuffer); DF(vkCmdPipelineBarrier);
    VkQueue q;
    vkGetDeviceQueue(dev, qf, 0, &q);

    uint32_t type = ~0u;
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i)
        if (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) { type = i; break; }
    if (type == ~0u) { std::fprintf(stderr, "no host-visible type\n"); return 2; }
    const bool coherent = (mp.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;

    constexpr VkDeviceSize kSize = (1u << 20) + 4096 * 3 + 123;  // not a page multiple
    auto make = [&](VkBufferUsageFlags usage, VkBuffer* b, VkDeviceMemory* m) {
        VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, kSize, usage, VK_SHARING_MODE_EXCLUSIVE, 0, nullptr};
        VK(vkCreateBuffer(dev, &bi, nullptr, b));
        VkMemoryRequirements rq;
        vkGetBufferMemoryRequirements(dev, *b, &rq);
        uint32_t t = type;
        if (!((rq.memoryTypeBits >> t) & 1u))
            for (t = 0; t < mp.memoryTypeCount; ++t)
                if (((rq.memoryTypeBits >> t) & 1u) && (mp.memoryTypes[t].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) break;
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, rq.size, t};
        VK(vkAllocateMemory(dev, &ai, nullptr, m));
        VK(vkBindBufferMemory(dev, *b, *m, 0));
    };
    VkBuffer up, mid, rb;
    VkDeviceMemory upm, midm, rbm;
    make(VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, &up, &upm);
    make(VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, &mid, &midm);
    make(VK_BUFFER_USAGE_TRANSFER_DST_BIT, &rb, &rbm);

    VkCommandPool pool;
    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, qf};
    VK(vkCreateCommandPool(dev, &pci, nullptr, &pool));
    VkCommandBuffer cb;
    VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VK(vkAllocateCommandBuffers(dev, &cai, &cb));
    VkFence fence;
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, 0};
    VK(vkCreateFence(dev, &fci, nullptr, &fence));

    // Everything before -> everything after, including host reads (real drivers need it between the copies and before the readback).
    auto full_barrier = [&] {
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_MEMORY_WRITE_BIT,
                           VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_HOST_READ_BIT};
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, nullptr, 0,
                             nullptr);
    };
    auto submit_empty_or_copy = [&](bool copy) {
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
        VK(vkBeginCommandBuffer(cb, &bi));
        if (copy) {
            VkBufferCopy c{0, 0, kSize};
            vkCmdCopyBuffer(cb, up, mid, 1, &c);
            full_barrier();
            vkCmdCopyBuffer(cb, mid, rb, 1, &c);
            full_barrier();
        }
        VK(vkEndCommandBuffer(cb));
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &cb, 0, nullptr};
        VK(vkQueueSubmit(q, 1, &si, fence));
        VK(vkWaitForFences(dev, 1, &fence, VK_TRUE, 10ull * 1000000000ull));
        VK(vkResetFences(dev, 1, &fence));
    };

    std::vector<uint8_t> expect(kSize, 0);
    Rng rng;
    uint8_t* p = nullptr;
    if (gpu_half) {
        const size_t ps = static_cast<size_t>(sysconf(_SC_PAGESIZE));
        auto record = [&](auto&& body) {
            VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
            VK(vkBeginCommandBuffer(cb, &bi));
            body();
            VK(vkEndCommandBuffer(cb));
            VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &cb, 0, nullptr};
            VK(vkQueueSubmit(q, 1, &si, fence));
            VK(vkWaitForFences(dev, 1, &fence, VK_TRUE, 10ull * 1000000000ull));
            VK(vkResetFences(dev, 1, &fence));
        };
        VK(vkMapMemory(dev, upm, 0, VK_WHOLE_SIZE, 0, reinterpret_cast<void**>(&p)));  // persistent map before the GPU writes, like an upload heap
        const size_t pg = ps, half = ps / 2, pg2 = 3 * ps;
        // (a) the GPU fills the first half of page 1 (and all of page 3) on A (and B)
        record([&] {
            vkCmdFillBuffer(cb, up, pg, half, 0xC3C3C3C3u);
            vkCmdFillBuffer(cb, up, pg2, ps, 0x77777777u);
        });
        for (size_t i = 0; i < half; ++i) expect[pg + i] = 0xC3;
        for (size_t i = 0; i < ps; ++i) expect[pg2 + i] = 0x77;
        // (b) the CPU writes the other half of page 1 without invalidating; a submit writes it back
        for (size_t i = half; i < ps; ++i) {
            p[pg + i] = static_cast<uint8_t>(0x5A ^ (i & 7));
            expect[pg + i] = p[pg + i];
        }
        record([] {});
        // (c) the same once more through an explicit flush of the whole page (the dirty hint path)
        for (size_t i = half; i < half + 64; ++i) {
            p[pg + i] = 0x11;
            expect[pg + i] = 0x11;
        }
        VkMappedMemoryRange fr{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr, upm, pg, ps};
        VK(vkFlushMappedMemoryRanges(dev, 1, &fr));
        // (d) the CPU writes 16 bytes of page 3 (not written back yet), then an invalidate makes page 3's GPU bytes visible in the
        // shadow: the CPU's 16 bytes survive it (three-way merge) and still reach A; the CPU then changes 16 GPU bytes; only
        // the CPU's bytes go back
        for (size_t i = 200; i < 216; ++i) {
            p[pg2 + i] = 0x99;
            expect[pg2 + i] = 0x99;
        }
        VkMappedMemoryRange ir{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr, upm, pg2, ps};
        VK(vkInvalidateMappedMemoryRanges(dev, 1, &ir));
        size_t inv_bad = 0, inv_cpu_lost = 0;
        for (size_t i = 0; i < ps; ++i) {
            if (i >= 200 && i < 216) inv_cpu_lost += p[pg2 + i] != 0x99;
            else inv_bad += p[pg2 + i] != 0x77;
        }
        CHECK(inv_bad == 0, "after the invalidate, %zu bytes of the shadow differ from what the GPU wrote on A", inv_bad);
        CHECK(inv_cpu_lost == 0, "the invalidate discarded %zu CPU-written bytes that were not written back yet", inv_cpu_lost);
        for (size_t i = 100; i < 116; ++i) {
            p[pg2 + i] = 0xE1;
            expect[pg2 + i] = 0xE1;
        }
        record([] {});
        // (e) A's bytes, through the GPU: up -> rb, read back with an invalidate
        record([&] {
            full_barrier();
            VkBufferCopy c{0, 0, kSize};
            vkCmdCopyBuffer(cb, up, rb, 1, &c);
            full_barrier();
        });
        uint8_t* r = nullptr;
        VK(vkMapMemory(dev, rbm, 0, VK_WHOLE_SIZE, 0, reinterpret_cast<void**>(&r)));
        VkMappedMemoryRange rr{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr, rbm, 0, VK_WHOLE_SIZE};
        VK(vkInvalidateMappedMemoryRanges(dev, 1, &rr));
        size_t gpu_lost = 0, cpu_lost = 0, other = 0;
        for (size_t i = 0; i < kSize; ++i) {
            if (r[i] == expect[i]) continue;
            if (i >= pg && i < pg + half) ++gpu_lost;
            else if ((i >= pg + half && i < pg + ps) || (i >= pg2 + 100 && i < pg2 + 116) || (i >= pg2 + 200 && i < pg2 + 216)) ++cpu_lost;
            else if (i >= pg2 && i < pg2 + ps) ++gpu_lost;
            else ++other;
        }
        CHECK(gpu_lost == 0, "A lost %zu GPU-written bytes (the write-back put stale shadow bytes over them)", gpu_lost);
        CHECK(cpu_lost == 0, "%zu CPU-written bytes did not reach A", cpu_lost);
        CHECK(other == 0, "%zu other bytes differ", other);
        vkUnmapMemory(dev, rbm);
        vkUnmapMemory(dev, upm);
        VK(vkDeviceWaitIdle(dev));
        vkDestroyFence(dev, fence, nullptr);
        vkDestroyCommandPool(dev, pool, nullptr);
        vkDestroyBuffer(dev, up, nullptr);
        vkDestroyBuffer(dev, mid, nullptr);
        vkDestroyBuffer(dev, rb, nullptr);
        vkFreeMemory(dev, upm, nullptr);
        vkFreeMemory(dev, midm, nullptr);
        vkFreeMemory(dev, rbm, nullptr);
        vkDestroyDevice(dev, nullptr);
        vkDestroyInstance(inst, nullptr);
        const LayerLog l = read_log(log);
        std::printf("%s\n%s\n", l.dirty.c_str(), l.total.c_str());
        CHECK(!l.total.empty(), "no MIRROR_MEM_TOTAL in %s (was the layer loaded in mirror mode?)", log.c_str());
        check_shadowed(l);
        CHECK(numf(l.total, "diff_bytes") > 0, "nothing was written back (diff_bytes=%lld)", numf(l.total, "diff_bytes"));
        std::printf("mem_shadow gpu_half: gpu_lost=%zu cpu_lost=%zu other=%zu diff_bytes=%lld %s\n", gpu_lost, cpu_lost, other, numf(l.total, "diff_bytes"),
                    g_fail ? "FAIL" : "PASS");
        print_result("gpu_half", l, static_cast<long long>(gpu_lost), static_cast<long long>(cpu_lost + other), -1);
        return g_fail ? 1 : 0;
    }
    if (never_mapped) {
        // (a) allocate and free upload allocations of the same size without mapping them (the addresses of their shadows are reused)
        VkMemoryRequirements rq;
        vkGetBufferMemoryRequirements(dev, up, &rq);
        uint32_t t = type;
        if (!((rq.memoryTypeBits >> t) & 1u))
            for (t = 0; t < mp.memoryTypeCount; ++t)
                if (((rq.memoryTypeBits >> t) & 1u) && (mp.memoryTypes[t].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) break;
        for (int k = 0; k < 64; ++k) {
            VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, rq.size, t};
            VkDeviceMemory m = VK_NULL_HANDLE;
            VK(vkAllocateMemory(dev, &ai, nullptr, &m));
            vkFreeMemory(dev, m, nullptr);
        }
        // (b) one more: map, write, submit, read A back through the GPU
        VkBuffer nb;
        VkDeviceMemory nm;
        make(VK_BUFFER_USAGE_TRANSFER_SRC_BIT, &nb, &nm);
        VK(vkMapMemory(dev, nm, 0, VK_WHOLE_SIZE, 0, reinterpret_cast<void**>(&p)));
        for (VkDeviceSize i = 0; i < kSize; i += 61) {
            p[i] = static_cast<uint8_t>(1 + (i % 251));
            expect[i] = p[i];
        }
        uint8_t* r = nullptr;
        VK(vkMapMemory(dev, rbm, 0, VK_WHOLE_SIZE, 0, reinterpret_cast<void**>(&r)));
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
        VK(vkBeginCommandBuffer(cb, &bi));
        full_barrier();
        VkBufferCopy c{0, 0, kSize};
        vkCmdCopyBuffer(cb, nb, rb, 1, &c);
        full_barrier();
        VK(vkEndCommandBuffer(cb));
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &cb, 0, nullptr};
        VK(vkQueueSubmit(q, 1, &si, fence));
        VK(vkWaitForFences(dev, 1, &fence, VK_TRUE, 10ull * 1000000000ull));
        VkMappedMemoryRange rr{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr, rbm, 0, VK_WHOLE_SIZE};
        VK(vkInvalidateMappedMemoryRanges(dev, 1, &rr));
        size_t cpu_lost = 0;
        for (VkDeviceSize i = 0; i < kSize; ++i) cpu_lost += r[i] != expect[i];
        CHECK(cpu_lost == 0, "%zu CPU-written bytes of the new allocation did not reach A", cpu_lost);
        vkUnmapMemory(dev, rbm);
        vkUnmapMemory(dev, nm);
        VK(vkDeviceWaitIdle(dev));
        vkDestroyFence(dev, fence, nullptr);
        vkDestroyCommandPool(dev, pool, nullptr);
        vkDestroyBuffer(dev, nb, nullptr);
        vkDestroyBuffer(dev, up, nullptr);
        vkDestroyBuffer(dev, mid, nullptr);
        vkDestroyBuffer(dev, rb, nullptr);
        vkFreeMemory(dev, nm, nullptr);
        vkFreeMemory(dev, upm, nullptr);
        vkFreeMemory(dev, midm, nullptr);
        vkFreeMemory(dev, rbm, nullptr);
        vkDestroyDevice(dev, nullptr);
        vkDestroyInstance(inst, nullptr);
        const LayerLog l = read_log(log);
        std::printf("%s\n%s\n", l.dirty.c_str(), l.total.c_str());
        CHECK(!l.total.empty(), "no MIRROR_MEM_TOTAL in %s (was the layer loaded in mirror mode?)", log.c_str());
        check_shadowed(l);
        CHECK(l.untracked == 0, "%lld shadows could not be tracked (a stale range of a freed allocation?)", l.untracked);
        std::printf("mem_shadow never_mapped: cpu_lost=%zu untracked=%lld %s\n", cpu_lost, l.untracked, g_fail ? "FAIL" : "PASS");
        print_result("never_mapped", l, -1, static_cast<long long>(cpu_lost), -1);
        return g_fail ? 1 : 0;
    }
    if (gpu_first) {
        const size_t ps = static_cast<size_t>(sysconf(_SC_PAGESIZE));
        const size_t pg1 = ps, pg2 = 2 * ps, half = ps / 2, pg5 = 5 * ps;
        auto record = [&](auto&& body) {
            VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
            VK(vkBeginCommandBuffer(cb, &bi));
            body();
            VK(vkEndCommandBuffer(cb));
            VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &cb, 0, nullptr};
            VK(vkQueueSubmit(q, 1, &si, fence));
            VK(vkWaitForFences(dev, 1, &fence, VK_TRUE, 10ull * 1000000000ull));
            VK(vkResetFences(dev, 1, &fence));
        };
        uint8_t* r = nullptr;
        VK(vkMapMemory(dev, rbm, 0, VK_WHOLE_SIZE, 0, reinterpret_cast<void**>(&r)));
        // (a) the GPU writes the upload allocation before anyone mapped it: all of page 1, the first half of page 2
        record([&] {
            vkCmdFillBuffer(cb, up, pg1, ps, 0xC3C3C3C3u);
            vkCmdFillBuffer(cb, up, pg2, half, 0x3C3C3C3Cu);
            full_barrier();
        });
        for (size_t i = 0; i < ps; ++i) expect[pg1 + i] = 0xC3;
        for (size_t i = 0; i < half; ++i) expect[pg2 + i] = 0x3C;
        // (b) the first map; the CPU writes the other half of page 2 and some of page 5, never the GPU's bytes
        VK(vkMapMemory(dev, upm, 0, VK_WHOLE_SIZE, 0, reinterpret_cast<void**>(&p)));
        for (size_t i = half; i < ps; ++i) {
            p[pg2 + i] = static_cast<uint8_t>(0x5A ^ (i & 7));
            expect[pg2 + i] = p[pg2 + i];
        }
        for (size_t i = 0; i < 64; ++i) {
            p[pg5 + i] = 0xE1;
            expect[pg5 + i] = 0xE1;
        }
        record([] {});  // write-back
        // (c) A's bytes, through the GPU: up -> rb
        record([&] {
            full_barrier();
            VkBufferCopy c{0, 0, kSize};
            vkCmdCopyBuffer(cb, up, rb, 1, &c);
            full_barrier();
        });
        VkMappedMemoryRange rr{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr, rbm, 0, VK_WHOLE_SIZE};
        VK(vkInvalidateMappedMemoryRanges(dev, 1, &rr));
        size_t gpu_lost = 0, cpu_lost = 0, garbage = 0, other = 0;
        for (size_t i = 0; i < kSize; ++i) {
            if (r[i] == expect[i]) continue;
            if ((i >= pg1 && i < pg1 + ps) || (i >= pg2 && i < pg2 + half)) ++gpu_lost;
            else if ((i >= pg2 + half && i < pg2 + ps) || (i >= pg5 && i < pg5 + 64)) ++cpu_lost;
            else if (r[i] == 0xA5) ++garbage;
            else ++other;
        }
        CHECK(gpu_lost == 0, "A lost %zu bytes the GPU wrote before the first map", gpu_lost);
        CHECK(cpu_lost == 0, "%zu CPU-written bytes did not reach A", cpu_lost);
        CHECK(garbage == 0, "A holds %zu bytes of the 0xA5 initial garbage", garbage);
        CHECK(other == 0, "%zu other bytes differ", other);
        vkUnmapMemory(dev, rbm);
        vkUnmapMemory(dev, upm);
        VK(vkDeviceWaitIdle(dev));
        vkDestroyFence(dev, fence, nullptr);
        vkDestroyCommandPool(dev, pool, nullptr);
        vkDestroyBuffer(dev, up, nullptr);
        vkDestroyBuffer(dev, mid, nullptr);
        vkDestroyBuffer(dev, rb, nullptr);
        vkFreeMemory(dev, upm, nullptr);
        vkFreeMemory(dev, midm, nullptr);
        vkFreeMemory(dev, rbm, nullptr);
        vkDestroyDevice(dev, nullptr);
        vkDestroyInstance(inst, nullptr);
        const LayerLog l = read_log(log);
        std::printf("%s\n%s\n", l.dirty.c_str(), l.total.c_str());
        CHECK(!l.total.empty(), "no MIRROR_MEM_TOTAL in %s (was the layer loaded in mirror mode?)", log.c_str());
        check_shadowed(l);
        std::printf("mem_shadow gpu_first: gpu_lost=%zu cpu_lost=%zu garbage=%zu other=%zu %s\n", gpu_lost, cpu_lost, garbage, other, g_fail ? "FAIL" : "PASS");
        print_result("gpu_first", l, static_cast<long long>(gpu_lost), static_cast<long long>(cpu_lost + other), static_cast<long long>(garbage));
        return g_fail ? 1 : 0;
    }
    if (dirty_init) {
        const size_t ps = static_cast<size_t>(sysconf(_SC_PAGESIZE));
        uint8_t* r = nullptr;
        VK(vkMapMemory(dev, rbm, 0, VK_WHOLE_SIZE, 0, reinterpret_cast<void**>(&r)));  // before the GPU writes it
        VK(vkMapMemory(dev, upm, 0, VK_WHOLE_SIZE, 0, reinterpret_cast<void**>(&p)));
        size_t visible = 0;
        for (VkDeviceSize i = 0; i < kSize; ++i) visible += p[i] != 0;
        CHECK(visible == 0, "a fresh mapping shows %zu non-zero bytes (the driver's garbage reached the shadow)", visible);
        // zeros over 16 whole pages, one marker byte per page so the layer's verify compares the page (it skips all-zero pages)
        for (size_t k = 0; k < 16; ++k) {
            std::memset(p + k * ps, 0, ps);
            p[k * ps + 7] = static_cast<uint8_t>(k + 1);
            expect[k * ps + 7] = static_cast<uint8_t>(k + 1);
        }
        submit_empty_or_copy(false);  // write-back + verify of A and B
        submit_empty_or_copy(true);   // A's bytes through the GPU: up -> mid -> rb
        VkMappedMemoryRange rr{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr, rbm, 0, VK_WHOLE_SIZE};
        VK(vkInvalidateMappedMemoryRanges(dev, 1, &rr));
        size_t garbage = 0, wrong = 0;
        for (VkDeviceSize i = 0; i < kSize; ++i) {
            if (r[i] == expect[i]) continue;
            if (r[i] == 0xA5) ++garbage;
            else ++wrong;
        }
        CHECK(garbage == 0, "A holds %zu bytes of the 0xA5 initial garbage where the application wrote zeros or nothing", garbage);
        CHECK(wrong == 0, "A differs from what the application wrote in %zu other bytes", wrong);
        vkUnmapMemory(dev, rbm);
        vkUnmapMemory(dev, upm);
        // one large allocation: the cost of zeroing A and B at allocation (MIRROR_MEM init_zero_us_max)
        const char* big_env = std::getenv("MEM_SHADOW_BIG_MIB");
        const VkDeviceSize big = static_cast<VkDeviceSize>(big_env ? std::atoll(big_env) : 256) << 20;
        if (big) {
            VkMemoryAllocateInfo bai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, big, type};
            VkDeviceMemory bm = VK_NULL_HANDLE;
            if (vkAllocateMemory(dev, &bai, nullptr, &bm) == VK_SUCCESS) {
                uint8_t* bp = nullptr;
                VK(vkMapMemory(dev, bm, 0, VK_WHOLE_SIZE, 0, reinterpret_cast<void**>(&bp)));
                CHECK(bp[0] == 0 && bp[big - 1] == 0, "the large allocation's shadow is not zero");
                bp[big / 2] = 1;
                vkUnmapMemory(dev, bm);
                vkFreeMemory(dev, bm, nullptr);
            } else {
                std::printf("mem_shadow dirty_init: a %llu MiB allocation failed; no zeroing cost measured\n", static_cast<unsigned long long>(big >> 20));
            }
        }
        VK(vkDeviceWaitIdle(dev));
        vkDestroyFence(dev, fence, nullptr);
        vkDestroyCommandPool(dev, pool, nullptr);
        vkDestroyBuffer(dev, up, nullptr);
        vkDestroyBuffer(dev, mid, nullptr);
        vkDestroyBuffer(dev, rb, nullptr);
        vkFreeMemory(dev, upm, nullptr);
        vkFreeMemory(dev, midm, nullptr);
        vkFreeMemory(dev, rbm, nullptr);
        vkDestroyDevice(dev, nullptr);
        vkDestroyInstance(inst, nullptr);
        const LayerLog l = read_log(log);
        std::printf("%s\n%s\n%s\n", l.dirty.c_str(), l.mem.c_str(), l.total.c_str());
        CHECK(!l.total.empty(), "no MIRROR_MEM_TOTAL in %s (was the layer loaded in mirror mode?)", log.c_str());
        check_shadowed(l);
        CHECK(numf(l.total, "verify_pages") > 0, "the verify mode checked no pages");
        CHECK(numf(l.total, "verify_mismatch_a") == 0, "%lld shadow pages differ from A", numf(l.total, "verify_mismatch_a"));
        CHECK(numf(l.total, "verify_mismatch_b") == 0, "%lld shadow pages differ from B", numf(l.total, "verify_mismatch_b"));
        std::printf("mem_shadow dirty_init: garbage=%zu wrong=%zu init_zero_us=%lld init_zero_us_max=%lld %s\n", garbage, wrong, numf(l.mem, "init_zero_us"),
                    numf(l.mem, "init_zero_us_max"), g_fail ? "FAIL" : "PASS");
        print_result("dirty_init", l, -1, static_cast<long long>(wrong), static_cast<long long>(garbage));
        return g_fail ? 1 : 0;
    }
    VK(vkMapMemory(dev, upm, 0, VK_WHOLE_SIZE, 0, reinterpret_cast<void**>(&p)));  // persistent map, like vkd3d
    CHECK(p != nullptr, "map returned null");
    // 1. persistent map: random sub-range writes (odd offsets and lengths, straddling pages), a submit after each.
    for (int round = 0; round < 40; ++round) {
        const VkDeviceSize off = rng.next() % (kSize - 1), len = 1 + rng.next() % std::min<VkDeviceSize>(kSize - off, 20000);
        for (VkDeviceSize i = 0; i < len; ++i) {
            const uint8_t v = static_cast<uint8_t>(1 + (rng.next() % 255));
            p[off + i] = v;
            expect[off + i] = v;
        }
        if (round % 7 == 3) {  // an explicit flush (the dirty hint)
            VkMappedMemoryRange r{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr, upm, off / 64 * 64, len + (off % 64) + 64 > kSize - off / 64 * 64 ? VK_WHOLE_SIZE : len + (off % 64) + 64};
            VK(vkFlushMappedMemoryRanges(dev, 1, &r));
        }
        submit_empty_or_copy(false);
    }
    // 2. GPU round trip through A: upload -> mid -> readback; the readback shadow gets A's data through an invalidate.
    submit_empty_or_copy(true);
    {
        uint8_t* r = nullptr;
        VK(vkMapMemory(dev, rbm, 0, VK_WHOLE_SIZE, 0, reinterpret_cast<void**>(&r)));
        VkMappedMemoryRange rr{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr, rbm, 0, VK_WHOLE_SIZE};
        VK(vkInvalidateMappedMemoryRanges(dev, 1, &rr));
        size_t bad = 0;
        for (VkDeviceSize i = 0; i < kSize; ++i) bad += r[i] != expect[i];
        CHECK(bad == 0, "GPU readback differs from the CPU-written data in %zu bytes", bad);
        vkUnmapMemory(dev, rbm);
    }
    // 3. unmap without a submit (the final copy happens at unmap), remap a window, write, unmap again.
    vkUnmapMemory(dev, upm);
    VK(vkMapMemory(dev, upm, 4096 + 100, 5000, 0, reinterpret_cast<void**>(&p)));
    for (int i = 0; i < 5000; ++i) {
        p[i] = static_cast<uint8_t>(0xA0 + (i & 15));
        expect[4096 + 100 + static_cast<size_t>(i)] = static_cast<uint8_t>(0xA0 + (i & 15));
    }
    vkUnmapMemory(dev, upm);
    submit_empty_or_copy(true);  // a pass with nothing mapped is a no-op; the data must already be on A and B
    {
        uint8_t* r = nullptr;
        VK(vkMapMemory(dev, rbm, 0, VK_WHOLE_SIZE, 0, reinterpret_cast<void**>(&r)));
        VkMappedMemoryRange rr{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr, rbm, 0, VK_WHOLE_SIZE};
        VK(vkInvalidateMappedMemoryRanges(dev, 1, &rr));
        size_t bad = 0;
        for (VkDeviceSize i = 0; i < kSize; ++i) bad += r[i] != expect[i];
        CHECK(bad == 0, "after unmap/remap: GPU readback differs in %zu bytes", bad);
        vkUnmapMemory(dev, rbm);
    }
    // 4. remap with the whole size and keep writing: the shadow kept its contents across the unmap.
    VK(vkMapMemory(dev, upm, 0, VK_WHOLE_SIZE, 0, reinterpret_cast<void**>(&p)));
    CHECK(p[4096 + 100 + 7] == expect[4096 + 100 + 7], "shadow lost its contents across unmap/map");
    p[kSize - 1] = 0x5A;
    expect[kSize - 1] = 0x5A;
    // 5. a host-side signal can release GPU work that reads this memory (vkd3d-proton signals fences from the CPU): vkSetEvent flushes the shadows.
    VkEvent ev;
    VkEventCreateInfo evi{VK_STRUCTURE_TYPE_EVENT_CREATE_INFO, nullptr, 0};
    VK(vkCreateEvent(dev, &evi, nullptr, &ev));
    p[kSize - 2] = 0x3C;
    expect[kSize - 2] = 0x3C;
    VK(vkSetEvent(dev, ev));
    vkDestroyEvent(dev, ev, nullptr);
    submit_empty_or_copy(false);
    VK(vkDeviceWaitIdle(dev));
    vkUnmapMemory(dev, upm);

    vkDestroyFence(dev, fence, nullptr);
    vkDestroyCommandPool(dev, pool, nullptr);
    vkDestroyBuffer(dev, up, nullptr);
    vkDestroyBuffer(dev, mid, nullptr);
    vkDestroyBuffer(dev, rb, nullptr);
    vkFreeMemory(dev, upm, nullptr);
    vkFreeMemory(dev, midm, nullptr);
    vkFreeMemory(dev, rbm, nullptr);
    vkDestroyDevice(dev, nullptr);
    vkDestroyInstance(inst, nullptr);

    // The layer's verdict (read_log).
    const LayerLog l = read_log(log);
    const std::string& total = l.total;
    const std::string& mem = l.mem;
    auto num = [&](const char* key) { return numf(total, key); };
    std::printf("%s\n%s\n%s\n", l.dirty.c_str(), mem.c_str(), total.c_str());
    CHECK(!total.empty(), "no MIRROR_MEM_TOTAL in %s (was the layer loaded in mirror mode?)", log.c_str());
    CHECK(num("verify_mismatch_a") == 0, "%lld shadow pages differ from A", num("verify_mismatch_a"));
    CHECK(num("verify_mismatch_b") == 0, "%lld shadow pages differ from B", num("verify_mismatch_b"));
    check_shadowed(l);
    if (g_shared_rung) {
        // shared rung: nothing is shadowed, nothing is copied; the three allocations are shared
        const size_t at = mem.find("shared_allocs=");
        CHECK(at != std::string::npos && std::atoi(mem.c_str() + at + 14) == 3, "the allocations were not shared: %s", mem.c_str());
        CHECK(num("dirty_pages") == 0, "a shared allocation was copied");
    } else {
        CHECK(num("verify_pages") > 0, "the verify mode checked no pages");
        CHECK(num("dirty_pages") > 0, "no dirty pages were copied");
        CHECK(num("inv_calls") >= 2, "the invalidates were not seen");
        CHECK(num("host_signal_passes") >= 1, "vkSetEvent did not flush the shadows (host_signal_passes=%lld)", num("host_signal_passes"));
    }
    std::printf("mem_shadow: coherent_type=%d %s\n", coherent ? 1 : 0, g_fail ? "FAIL" : "PASS");
    print_result("default", l, -1, -1, -1);
    return g_fail ? 1 : 0;
}
