// hostshare: can host-visible system memory allocated on A be imported on B and shared?
//
// A allocates host-visible, non-device-local (GTT) memory exported as a dma-buf; B imports it. We check
// data both ways (A CPU -> B GPU, B GPU -> A CPU), whether the imported type is host-visible/coherent on B,
// whether a BDA-flagged export can be imported/replayed on B at the same address, and B's GPU read bandwidth.
// Verdict line: HOSTSHARE_VERDICT=pass|fail|skip.
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <csignal>
#include <thread>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "logic.h"
#include "report.h"
#include "shaders.h"
#include "vkh.h"

using namespace wdbt;

namespace {

constexpr const char* kVerdictKey = "HOSTSHARE_VERDICT";
constexpr VkExternalMemoryHandleTypeFlagBits kDmaBuf = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
constexpr VkBufferUsageFlags kUsage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;

struct Ctx {
    Device* a;
    Device* b;
    ComputePipe read_b, bw_b;
    bool smoke = false;
    Buffer res_b;   // host-visible BDA result buffer on B
    Buffer sink_b;  // device-local BDA sink for the bandwidth shader
};

std::string size_tag(uint64_t s) {
    if (s >= MiB && s % MiB == 0) return std::to_string(s / MiB) + "M";
    if (s >= KiB && s % KiB == 0) return std::to_string(s / KiB) + "K";
    return std::to_string(s);
}

const std::vector<ImportAttempt>& host_attempts() {
    static const std::vector<ImportAttempt> a = {
        {VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
         "host-visible+coherent, non-device-local"},
        {VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, 0, "host-visible"},
        {0, 0, "any type in fd mask"},
    };
    return a;
}

double bw_copy_gbps(Ctx& cx, Buffer& src, Buffer& dst, uint64_t size) {
    Device& b = *cx.b;
    const uint32_t reps = static_cast<uint32_t>(std::clamp<uint64_t>(2 * GiB / size, 4, 256));
    GpuTimer t(b, 2);
    VkCommandBuffer cb = b.alloc_cb();
    b.begin(cb);
    t.reset(cb);
    t.stamp(cb, 0);
    const VkBufferCopy rg{0, 0, size};
    for (uint32_t i = 0; i < reps; ++i) {
        vkf.vkCmdCopyBuffer(cb, src.buf, dst.buf, 1, &rg);
        cmd_barrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                    VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT);
    }
    t.stamp(cb, 1, true);
    b.end(cb);
    b.submit_wait(cb, "bw_copy");
    b.free_cb(cb);
    const auto ticks = t.read();
    const double ms = t.ms(ticks, 0, 1);
    return ms > 0 ? static_cast<double>(size) * reps / (ms * 1e6) : 0.0;
}

double bw_shader_gbps(Ctx& cx, uint64_t src_addr, uint64_t size) {
    Device& b = *cx.b;
    const uint32_t reps = static_cast<uint32_t>(std::clamp<uint64_t>(2 * GiB / size, 4, 256));
    GpuTimer t(b, 2);
    VkCommandBuffer cb = b.alloc_cb();
    b.begin(cb);
    t.reset(cb);
    vkf.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, cx.bw_b.pipe);
    const ShaderPc pc{src_addr, cx.sink_b.addr, static_cast<uint32_t>(size / 16), 0};
    vkf.vkCmdPushConstants(cb, cx.bw_b.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, kShaderPcBytes, &pc);
    t.stamp(cb, 0);
    for (uint32_t i = 0; i < reps; ++i) {
        vkf.vkCmdDispatch(cb, 1024, 1, 1);
        cmd_barrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT);
    }
    t.stamp(cb, 1, true);
    b.end(cb);
    b.submit_wait(cb, "bw_shader");
    b.free_cb(cb);
    const auto ticks = t.read();
    const double ms = t.ms(ticks, 0, 1);
    return ms > 0 ? static_cast<double>(size) * reps / (ms * 1e6) : 0.0;
}

// Words the shader will sample.
void sample_idx(uint64_t words, uint64_t out[3]) {
    out[0] = 0;
    out[1] = words / 2;
    out[2] = words - 1;
}

bool shader_read_b(Ctx& cx, uint64_t src_addr, uint64_t words, const uint32_t expect[3]) {
    Device& b = *cx.b;
    auto* r = static_cast<volatile uint32_t*>(cx.res_b.map());
    for (int i = 0; i < 3; ++i) r[i] = 0xDEADBEEFu;
    VkCommandBuffer cb = b.alloc_cb();
    b.begin(cb);
    vkf.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, cx.read_b.pipe);
    const ShaderPc pc{src_addr, cx.res_b.addr, static_cast<uint32_t>(words), 0};
    vkf.vkCmdPushConstants(cb, cx.read_b.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, kShaderPcBytes, &pc);
    vkf.vkCmdDispatch(cb, 1, 1, 1);
    cmd_barrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                VK_ACCESS_HOST_READ_BIT);
    b.end(cb);
    b.submit_wait(cb, "shader_read_b");
    b.free_cb(cb);
    cx.res_b.invalidate();
    return r[0] == expect[0] && r[1] == expect[1] && r[2] == expect[2];
}

// Data round trip and mapping/bandwidth checks for one size. Returns true if both directions verified.
bool test_size(Ctx& cx, uint64_t size) {
    Reporter& rep = Reporter::get();
    Device& A = *cx.a;
    Device& B = *cx.b;
    const std::string p = "hs_" + size_tag(size);
    const uint64_t words = size / 4;

    BufferSpec ea;
    ea.size = size;
    ea.usage = kUsage;
    ea.req = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    ea.forbid = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    ea.prefer = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    ea.export_types = kDmaBuf;
    Buffer exp = make_buffer(A, ea);
    rep.line("  A export: %s", A.describe_type(exp.type).c_str());
    ScopedFd fd(export_fd(exp, kDmaBuf));  // closed on every path, including exceptions
    rep.kv_b(p + "_export_ok", true);

    uint32_t bits = 0;
    try {
        bits = dmabuf_type_bits(B, fd.get());
    } catch (const VkFail& e) {
        rep.line("FAIL vkGetMemoryFdPropertiesKHR on B: %s", e.what());
        rep.kv_s(p + "_ok", "0");
        return false;
    }
    std::string list;
    for (uint32_t i = 0; i < B.mem.memoryTypeCount; ++i)
        if (bits & (1u << i)) list += B.describe_type(i) + "; ";
    rep.line("  B fd memoryTypeBits=0x%x: %s", bits, list.c_str());

    Buffer imp;
    std::string how;
    const VkResult ir = import_dmabuf(B, fd.get(), size, exp.alloc_size, host_attempts(), BufferSpec{}, &imp, &how);
    fd.reset();
    if (ir != VK_SUCCESS) {
        rep.line("FAIL import on B: %s (%s)", vk_result_name(ir), how.c_str());
        rep.kv_b(p + "_import_ok", false);
        rep.kv_s(p + "_ok", "0");
        return false;
    }
    rep.kv_b(p + "_import_ok", true);
    rep.line("  B import: %s via '%s'", B.describe_type(imp.type).c_str(), how.c_str());
    const bool imp_vis = (imp.props & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0;
    rep.kv_b(p + "_import_type_host_visible", imp_vis);
    rep.kv_b(p + "_import_type_host_coherent", (imp.props & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0);
    rep.kv_b(p + "_import_type_device_local", (imp.props & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0);

    BufferSpec ls;
    ls.size = size;
    ls.req = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    ls.forbid = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    Buffer blocal = make_buffer(B, ls);
    BufferSpec ss;
    ss.size = size;
    ss.req = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    ss.forbid = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    ss.prefer = VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    Buffer bstage = make_buffer(B, ss);

    // 1. A CPU writes a pattern; B copies it into B-local; read back through B staging and verify.
    auto* wa = static_cast<uint32_t*>(exp.map());
    for (uint64_t i = 0; i < words; ++i) wa[i] = pat_word(size, i);
    exp.flush();
    {
        VkCommandBuffer cb = B.alloc_cb();
        B.begin(cb);
        const VkBufferCopy rg{0, 0, size};
        vkf.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                                 nullptr, 0, nullptr);
        vkf.vkCmdCopyBuffer(cb, imp.buf, blocal.buf, 1, &rg);
        cmd_barrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                    VK_ACCESS_TRANSFER_READ_BIT);
        vkf.vkCmdCopyBuffer(cb, blocal.buf, bstage.buf, 1, &rg);
        cmd_barrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                    VK_ACCESS_HOST_READ_BIT);
        B.end(cb);
        B.submit_wait(cb, "a_to_b");
        B.free_cb(cb);
    }
    bstage.invalidate();
    auto* rb = static_cast<const uint32_t*>(bstage.map());
    uint64_t bad_ab = 0;
    for (uint64_t i = 0; i < words; ++i) bad_ab += rb[i] != pat_word(size, i);
    rep.kv_u(p + "_a_to_b_bad_words", bad_ab);
    const bool ab_ok = bad_ab == 0;
    rep.line("  A(CPU) -> B(GPU copy): %s (%llu bad words)", ab_ok ? "OK" : "MISMATCH", static_cast<unsigned long long>(bad_ab));

    // 2. B writes into the imported memory (fill + copy from B-local); A reads through its mapping.
    const uint32_t fillv = 0xA5000000u ^ static_cast<uint32_t>(size);
    const uint64_t half = (size / 2) / 4 * 4;
    {
        VkCommandBuffer cb = B.alloc_cb();
        B.begin(cb);
        vkf.vkCmdFillBuffer(cb, imp.buf, 0, half, fillv);
        cmd_barrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                    VK_ACCESS_TRANSFER_WRITE_BIT);
        const VkBufferCopy rg{0, half, size - half};  // blocal holds pat(size, i) from step 1
        vkf.vkCmdCopyBuffer(cb, blocal.buf, imp.buf, 1, &rg);
        cmd_barrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                    VK_ACCESS_HOST_READ_BIT);
        B.end(cb);
        B.submit_wait(cb, "b_to_a");
        B.free_cb(cb);
    }
    exp.invalidate();
    uint64_t bad_ba = 0;
    const uint64_t half_w = half / 4;
    for (uint64_t i = 0; i < half_w; ++i) bad_ba += wa[i] != fillv;
    for (uint64_t i = half_w; i < words; ++i) bad_ba += wa[i] != pat_word(size, i - half_w);
    rep.kv_u(p + "_b_to_a_bad_words", bad_ba);
    const bool ba_ok = bad_ba == 0;
    rep.line("  B(GPU write) -> A(CPU read): %s (%llu bad words)", ba_ok ? "OK" : "MISMATCH", static_cast<unsigned long long>(bad_ba));

    // 3. Coherence through a CPU mapping on B (if the imported type is host-visible). The CPU accesses run in a forked child:
    // on two amdgpu devices (the tester's RX 9070 XT + iGPU, 2026-11-18) the first read of B's mapping of A's dma-buf raises SIGBUS
    // at every size and offset, which used to end the whole probe at the first size.
    if (imp_vis) {
        try {
            auto* pb = static_cast<volatile uint32_t*>(imp.map());
            imp.invalidate();
            std::fflush(nullptr);
            const pid_t pid = fork();
            if (pid == 0) {
                signal(SIGBUS, SIG_DFL);
                signal(SIGSEGV, SIG_DFL);
                alarm(10);
                uint64_t bad = 0;
                const uint64_t step = std::max<uint64_t>(1, words / 4096);
                for (uint64_t i = 0; i < words; i += step) {
                    const uint32_t want = i < half_w ? fillv : pat_word(size, i - half_w);
                    bad += pb[i] != want;
                }
                pb[words - 1] = 0x0B0B0B0Bu;  // write via B mapping, read via A mapping (by the parent)
                const bool ab = (wa[0] = 0x0A0A0A0Au, pb[0] == 0x0A0A0A0Au);  // write via A mapping, read via B mapping
                _exit((bad ? 1 : 0) | (ab ? 0 : 2));
            }
            int st = 0;
            if (pid > 0) waitpid(pid, &st, 0);
            if (pid > 0 && WIFEXITED(st)) {
                exp.invalidate();
                const bool view_ok = (WEXITSTATUS(st) & 1) == 0;
                const bool ba = wa[words - 1] == 0x0B0B0B0Bu;
                const bool ab = (WEXITSTATUS(st) & 2) == 0;
                rep.kv_u(p + "_b_map_view_bad_samples", view_ok ? 0 : 1);
                rep.kv_b(p + "_map_coherent_b_to_a", ba);
                rep.kv_b(p + "_map_coherent_a_to_b", ab);
                rep.line("  CPU map coherence (forked child): B-view matches A data: %s; B write seen by A: %d; A write seen by B: %d",
                         view_ok ? "yes" : "NO", ba, ab);
            } else {
                const int sig = pid > 0 && WIFSIGNALED(st) ? WTERMSIG(st) : 0;
                const char* what = sig == SIGBUS ? "sigbus" : sig == SIGSEGV ? "sigsegv" : sig == SIGALRM ? "timeout" : "fail";
                rep.kv_s(p + "_map_on_b", what);
                rep.line("  CPU read of B's mapping of A's dma-buf: %s in a forked child (signal %d): B cannot CPU-access this import", what, sig);
            }
            imp.unmap();
        } catch (const VkFail& e) {
            rep.line("  mapping imported memory on B failed: %s", e.what());
            rep.kv_s(p + "_map_on_b", "fail");
        }
    } else {
        rep.line("  imported type is not host-visible on B: no CPU mapping check");
    }

    // 4. B's GPU read bandwidth from the imported memory.
    const double bw = bw_copy_gbps(cx, imp, blocal, size);
    rep.kv_d(p + "_bw_copy_imported_to_blocal_gbps", bw, 2);
    rep.line("  B copy-read bandwidth from imported memory: %.2f GB/s", bw);
    const bool ok = ab_ok && ba_ok;
    rep.kv_b(p + "_ok", ok);
    return ok;
}

// BDA behaviour of an exported/imported buffer (informational; does not affect the verdict).
void test_bda(Ctx& cx, uint64_t size) {
    Reporter& rep = Reporter::get();
    Device& A = *cx.a;
    Device& B = *cx.b;
    const std::string p = "hs_" + size_tag(size) + "_bda";
    const bool replay = A.bda_replay && B.bda_replay && !cx.smoke;
    const uint64_t words = size / 4;

    BufferSpec ea;
    ea.size = size;
    ea.usage = kUsage;
    ea.req = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    ea.forbid = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    ea.prefer = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    ea.export_types = kDmaBuf;
    ea.bda = true;
    ea.replay = replay;
    Buffer exp;
    const char* stage = "";
    VkResult r = create_buffer(A, ea, &exp, &stage);
    if (r != VK_SUCCESS) {
        rep.line("  BDA export on A failed at %s: %s", stage, vk_result_name(r));
        rep.kv_s(p + "_export", std::string("fail:") + stage + ":" + vk_result_name(r));
        return;
    }
    rep.kv_s(p + "_export", "ok");
    ScopedFd fd(export_fd(exp, kDmaBuf));

    uint64_t idx[3];
    sample_idx(words, idx);
    uint32_t expect[3];
    auto* wa = static_cast<uint32_t*>(exp.map());
    for (int i = 0; i < 3; ++i) { expect[i] = pat_word(size ^ 0xBDA, idx[i]); wa[idx[i]] = expect[i]; }
    exp.flush();

    Buffer imp;
    std::string how;
    bool replayed = false;
    if (replay) {
        BufferSpec ib;
        ib.bda = true;
        ib.replay = true;
        ib.use_opaque = true;
        ib.opaque_mem = exp.opaque_mem;
        ib.opaque_buf = exp.opaque_buf;
        r = import_dmabuf(B, fd.get(), size, exp.alloc_size, host_attempts(), ib, &imp, &how);
        replayed = r == VK_SUCCESS;
        rep.kv_s(p + "_import_replay", replayed ? "ok" : std::string("fail:") + vk_result_name(r));
        rep.line("  BDA import with opaque replay: %s (%s)", replayed ? "ok" : vk_result_name(r), how.c_str());
    }
    if (!replayed) {
        BufferSpec ib;
        ib.bda = true;
        r = import_dmabuf(B, fd.get(), size, exp.alloc_size, host_attempts(), ib, &imp, &how);
        rep.kv_s(p + "_import_plain", r == VK_SUCCESS ? "ok" : std::string("fail:") + vk_result_name(r));
        rep.line("  BDA import without replay: %s (%s)", vk_result_name(r), how.c_str());
        if (r != VK_SUCCESS) return;
    }
    fd.reset();
    const bool same = imp.addr == exp.addr;
    rep.kv_b(p + "_same_address", same);
    char ab[96];
    std::snprintf(ab, sizeof ab, "A=0x%llx B=0x%llx", static_cast<unsigned long long>(exp.addr),
                  static_cast<unsigned long long>(imp.addr));
    rep.line("  BDA addresses: %s (%s)", ab, same ? "identical" : "different");
    const bool read_ok = shader_read_b(cx, imp.addr, words, expect);
    rep.kv_b(p + "_b_shader_read_ok", read_ok);
    rep.line("  B shader read through imported address: %s", read_ok ? "OK" : "WRONG DATA");
    if (read_ok && size >= 64 * KiB) {
        const double bw = bw_shader_gbps(cx, imp.addr, size);
        rep.kv_d(p + "_bw_shader_gbps", bw, 2);
        rep.line("  B shader read bandwidth from imported memory: %.2f GB/s", bw);
    }
}


// ---- --cross-sync: does one device's submit that uses shared memory wait for the other device's unrelated work? ----------
// Ruling 48 (a)'s check before the mirror shares game upload memory by dma-buf between two physical devices. The "busy" device
// X runs a long job (repeated copies between two of its own device-local buffers; with touch=1 it first also copies 4 KiB out of
// its view of the shared memory), then, 2 ms later, the other device Y submits a 64 KiB copy out of ITS view of the shared memory
// into a private host buffer and the CPU waits for it. other_ms ~ busy_ms: Y's submit waited for X's job (implicit
// synchronisation on the shared buffer): sharing serialises the two GPUs. other_ms small: no wait. Modes: dmabuf (A exports
// host-visible GTT memory, B imports the fd), hostptr (one anonymous mapping imported on both, VK_EXT_external_memory_host),
// private (Y copies out of its own buffer: the control). Y's copy is compared with the pattern the CPU wrote. With
// --cross-sync-only dmabuf|hostptr|private only that mode's shared objects exist in the process (a dma-buf that merely exists
// can be enough: RADV puts every external buffer into every submission, so run each mode in its own process).
struct HostImport {
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    Device* d = nullptr;
    ~HostImport() {
        if (d && !d->poisoned) {
            if (buf) vkf.vkDestroyBuffer(d->dev, buf, nullptr);
            if (mem) vkf.vkFreeMemory(d->dev, mem, nullptr);
        }
    }
};

bool import_host_ptr(Instance& inst, Device& d, void* p, uint64_t size, HostImport* out, std::string* why) {
    auto gp = reinterpret_cast<PFN_vkGetMemoryHostPointerPropertiesEXT>(vkf.vkGetInstanceProcAddr(inst.h, "vkGetMemoryHostPointerPropertiesEXT"));
    if (!d.has_ext("VK_EXT_external_memory_host") || !gp) {
        *why = "VK_EXT_external_memory_host unavailable";
        return false;
    }
    VkMemoryHostPointerPropertiesEXT hp = sinit<VkMemoryHostPointerPropertiesEXT>(VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT);
    VkResult r = gp(d.dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, p, &hp);
    if (r != VK_SUCCESS) {
        *why = std::string("host pointer properties: ") + vk_result_name(r);
        return false;
    }
    VkExternalMemoryBufferCreateInfo eb = sinit<VkExternalMemoryBufferCreateInfo>(VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO);
    eb.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    VkBufferCreateInfo bi = sinit<VkBufferCreateInfo>(VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO);
    bi.pNext = &eb;
    bi.size = size;
    bi.usage = kUsage;
    out->d = &d;
    if ((r = vkf.vkCreateBuffer(d.dev, &bi, nullptr, &out->buf)) != VK_SUCCESS) {
        *why = std::string("create buffer: ") + vk_result_name(r);
        return false;
    }
    VkMemoryRequirements mr{};
    vkf.vkGetBufferMemoryRequirements(d.dev, out->buf, &mr);
    const int t = d.find_type(mr.memoryTypeBits & hp.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, 0);
    if (t < 0) {
        *why = "no host-pointer memory type";
        return false;
    }
    VkImportMemoryHostPointerInfoEXT ii = sinit<VkImportMemoryHostPointerInfoEXT>(VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT);
    ii.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    ii.pHostPointer = p;
    VkMemoryAllocateInfo ai = sinit<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
    ai.pNext = &ii;
    ai.allocationSize = size;
    ai.memoryTypeIndex = static_cast<uint32_t>(t);
    if ((r = vkf.vkAllocateMemory(d.dev, &ai, nullptr, &out->mem)) != VK_SUCCESS) {
        out->mem = VK_NULL_HANDLE;
        *why = std::string("import: ") + vk_result_name(r);
        return false;
    }
    if ((r = vkf.vkBindBufferMemory(d.dev, out->buf, out->mem, 0)) != VK_SUCCESS) {
        *why = std::string("bind: ") + vk_result_name(r);
        return false;
    }
    *why = "type " + std::to_string(t) + " (" + d.describe_type(static_cast<uint32_t>(t)) + ")";
    return true;
}

double ms_since(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

struct Busy {
    Buffer s, d;
    uint32_t reps = 1;
};

// X's long job: `reps` copies between two device-local buffers of 64 MiB; touch: first 4 KiB out of X's view of the shared memory.
VkCommandBuffer record_busy(Device& X, Busy& b, VkBuffer shared_x, Buffer& sink_x, bool touch) {
    VkCommandBuffer cb = X.alloc_cb();
    X.begin(cb);
    if (touch) {
        const VkBufferCopy t{0, 0, 4096};
        vkf.vkCmdCopyBuffer(cb, shared_x, sink_x.buf, 1, &t);
    }
    const VkBufferCopy c{0, 0, b.s.size};
    for (uint32_t i = 0; i < b.reps; ++i) {
        vkf.vkCmdCopyBuffer(cb, (i & 1) ? b.d.buf : b.s.buf, (i & 1) ? b.s.buf : b.d.buf, 1, &c);
        cmd_barrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                    VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
    }
    X.end(cb);
    return cb;
}

void prepare_busy(Device& X, Busy& b, double target_ms) {
    BufferSpec ls;
    ls.size = 64 * MiB;
    ls.req = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    b.s = make_buffer(X, ls);
    b.d = make_buffer(X, ls);
    b.reps = 4;
    Buffer none;
    VkCommandBuffer cb = record_busy(X, b, VK_NULL_HANDLE, none, false);
    const auto t0 = std::chrono::steady_clock::now();
    X.submit_wait(cb, "cross-sync calibrate");
    const double ms = ms_since(t0);
    X.free_cb(cb);
    b.reps = static_cast<uint32_t>(std::clamp(4.0 * target_ms / std::max(ms, 0.05), 4.0, 4096.0));
}

void test_cross_sync(Instance& inst, Device& A, Device& B, uint32_t runs, const std::string& only) {
    Reporter& rep = Reporter::get();
    constexpr uint64_t kSz = 64 * KiB;
    rep.line("== cross-sync: does a submit using shared memory wait for the other device's unrelated work? ==");
    Busy busy[2];
    prepare_busy(A, busy[0], 60.0);
    prepare_busy(B, busy[1], 60.0);
    rep.line("  busy jobs: A %u x 64 MiB copies, B %u x 64 MiB copies (about 60 ms each)", busy[0].reps, busy[1].reps);
    Device* dev[2] = {&A, &B};
    BufferSpec hs;
    hs.size = kSz;
    hs.req = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    hs.prefer = VK_MEMORY_PROPERTY_HOST_CACHED_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    Buffer sink[2] = {make_buffer(A, hs), make_buffer(B, hs)};
    Buffer priv[2] = {make_buffer(A, hs), make_buffer(B, hs)};
    for (int d = 0; d < 2; ++d) {
        auto* w = static_cast<uint8_t*>(priv[d].map());
        for (uint64_t i = 0; i < kSz; ++i) w[i] = static_cast<uint8_t>(i * 13 + 5);
        priv[d].flush();
    }
    // dmabuf: A's host-visible GTT export, B's import
    BufferSpec es;
    es.size = kSz;
    es.req = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    es.forbid = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    es.export_types = kDmaBuf;
    const bool want_dmabuf = only.empty() || only == "dmabuf", want_host = only.empty() || only == "hostptr";
    Buffer exp;
    if (want_dmabuf) exp = make_buffer(A, es);
    if (want_dmabuf) {
        auto* w = static_cast<uint8_t*>(exp.map());
        for (uint64_t i = 0; i < kSz; ++i) w[i] = static_cast<uint8_t>(i * 13 + 5);
        exp.flush();
    }
    Buffer imp;
    std::string how;
    if (want_dmabuf) {
        ScopedFd fd(export_fd(exp, kDmaBuf));
        BufferSpec ib;
        const VkResult r = import_dmabuf(B, fd.get(), kSz, exp.alloc_size, host_attempts(), ib, &imp, &how);
        rep.line("  dmabuf: A type %u, B import %s (%s)", exp.type, vk_result_name(r), how.c_str());
    }
    // hostptr: one anonymous mapping, imported on both
    struct HostMap {
        void* p;
        size_t n;
        ~HostMap() {
            if (p != MAP_FAILED) munmap(p, n);
        }
    } hm{mmap(nullptr, kSz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0), kSz};  // outlives the imports below
    void* hp = hm.p;
    HostImport hi[2];
    bool host_ok = want_host && hp != MAP_FAILED;
    if (host_ok) {
        for (uint64_t i = 0; i < kSz; ++i) static_cast<uint8_t*>(hp)[i] = static_cast<uint8_t>(i * 13 + 5);
        for (int d = 0; d < 2 && host_ok; ++d) {
            std::string w;
            host_ok = import_host_ptr(inst, *dev[d], hp, kSz, &hi[d], &w);
            rep.line("  hostptr: import on %c: %s", d ? 'B' : 'A', w.c_str());
        }
    }
    struct Mode {
        const char* name;
        VkBuffer view[2];
        bool ok;
    } modes[3] = {{"dmabuf", {exp.buf, imp.buf}, imp.valid()},
                  {"hostptr", {hi[0].buf, hi[1].buf}, host_ok},
                  {"private", {priv[0].buf, priv[1].buf}, true}};
    for (const Mode& m : modes) {
        if (!m.ok) {
            rep.line("  SKIP mode %s", m.name);
            continue;
        }
        for (int x = 0; x < 2; ++x) {
            Device& X = *dev[x];
            Device& Y = *dev[1 - x];
            for (int touch = 0; touch < 2; ++touch) {
                std::vector<double> other, busy_ms;
                bool data_ok = true;
                for (uint32_t run = 0; run < runs; ++run) {
                    VkCommandBuffer bc = record_busy(X, busy[x], m.view[x], sink[x], touch != 0);
                    VkCommandBuffer yc = Y.alloc_cb();
                    Y.begin(yc);
                    const VkBufferCopy c{0, 0, kSz};
                    vkf.vkCmdCopyBuffer(yc, m.view[1 - x], sink[1 - x].buf, 1, &c);
                    cmd_barrier(yc, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_HOST_READ_BIT);
                    Y.end(yc);
                    std::memset(sink[1 - x].map(), 0, kSz);
                    sink[1 - x].flush();
                    VkFence fx = X.make_fence(), fy = Y.make_fence();
                    Device::Submit sx;
                    sx.cb = bc;
                    sx.fence = fx;
                    const auto tx = std::chrono::steady_clock::now();
                    if (X.submit(sx) != VK_SUCCESS) throw std::runtime_error("cross-sync: busy submit");
                    std::this_thread::sleep_for(std::chrono::milliseconds(2));
                    Device::Submit sy;
                    sy.cb = yc;
                    sy.fence = fy;
                    const auto ty = std::chrono::steady_clock::now();
                    if (Y.submit(sy) != VK_SUCCESS) throw std::runtime_error("cross-sync: copy submit");
                    Y.wait_fence(fy, "cross-sync copy");
                    other.push_back(ms_since(ty));
                    X.wait_fence(fx, "cross-sync busy");
                    busy_ms.push_back(ms_since(tx));
                    sink[1 - x].invalidate();
                    const auto* got = static_cast<const uint8_t*>(sink[1 - x].map());
                    for (uint64_t i = 0; i < kSz && data_ok; i += 997) data_ok = got[i] == static_cast<uint8_t>(i * 13 + 5);
                    X.destroy_fence(fx);
                    Y.destroy_fence(fy);
                    X.free_cb(bc);
                    Y.free_cb(yc);
                }
                std::sort(other.begin(), other.end());
                std::sort(busy_ms.begin(), busy_ms.end());
                const double om = other[other.size() / 2], bm = busy_ms[busy_ms.size() / 2];
                const bool waited = om > 0.5 * (bm - 2.0);
                std::string all;
                for (double v : other) {
                    char b[24];
                    std::snprintf(b, sizeof b, "%s%.2f", all.empty() ? "" : "/", v);
                    all += b;
                }
                rep.line("CROSS_SYNC mode=%s busy=%c touch=%d runs=%u busy_ms_p50=%.2f other_ms_p50=%.2f other_ms=%s waited=%d data_ok=%d", m.name,
                         x ? 'B' : 'A', touch, runs, bm, om, all.c_str(), waited ? 1 : 0, data_ok ? 1 : 0);
                rep.kv_d(std::string("hs_xsync_") + m.name + "_busy" + (x ? "B" : "A") + "_touch" + std::to_string(touch) + "_other_ms", om, 2);
            }
        }
    }
}

}  // namespace

int main(int argc, char** argv) {
    std::vector<OptSpec> specs = common_opts();
    specs.push_back({"sizes", true, "comma list of sizes (default 4K,64K,1M,16M,64M,256M)"});
    specs.push_back({"smoke-no-replay", false, "code-path smoke test: never attempt BDA replay"});
    specs.push_back({"no-bda", false, "skip the BDA export/import test"});
    specs.push_back({"cross-sync-only", true, "dmabuf|hostptr|private: create only that mode's shared memory (default: all three modes)"});
    specs.push_back({"cross-sync", true, "N: only the cross-device synchronisation test (dmabuf / hostptr / private), N runs per case"});
    Args args;
    std::string err;
    if (!args.parse(argc, argv, specs, &err) || args.has("help")) {
        std::fprintf(args.has("help") ? stdout : stderr, "%s%s", err.empty() ? "" : (err + "\n").c_str(),
                     Args::help_text("hostshare", "Cross-device host-memory (dma-buf) sharing probe.", specs).c_str());
        return args.has("help") ? 0 : 2;
    }
    std::vector<uint64_t> sizes;
    {
        std::string s = args.str("sizes", "4K,64K,1M,16M,64M,256M");
        size_t pos = 0;
        while (pos <= s.size()) {
            size_t c = s.find(',', pos);
            if (c == std::string::npos) c = s.size();
            auto v = parse_u64(s.substr(pos, c - pos));
            if (!v || *v < 4096 || *v % 4) { std::fprintf(stderr, "bad size in --sizes\n"); return 2; }
            sizes.push_back(*v);
            pos = c + 1;
        }
    }
    const unsigned timeout = static_cast<unsigned>(args.u64("timeout", 600));
    const double op_timeout = args.f64("op-timeout", 20);
    if (!args.error().empty()) { std::fprintf(stderr, "%s\n", args.error().c_str()); return 2; }

    const char* env_out = std::getenv("WDB_LOG_DIR");
    Reporter& rep = Reporter::get();
    rep.open("hostshare", args.str("out", env_out ? env_out : "./"));
    Watchdog wd(timeout, kVerdictKey);
    if (args.has("smoke-no-replay")) rep.line("NOTE smoke mode: verdict meaningless on real hardware");
    rep.line("hostshare: log=%s", rep.path().empty() ? "(stdout only)" : rep.path().c_str());

    bool supported = true;
    uint32_t tested = 0, okc = 0;
    std::string reason;
    try {
        wd.stage("instance");
        Instance inst;
        create_instance(inst, args.has("allow-layers"));
        Selection sel;
        if (!select_devices(inst, args.str("gpu-a"), args.str("gpu-b"), args.has("same-device"),
                            static_cast<int>(args.u64("device-index", 0)), &sel, &err)) {
            rep.line("FAIL device selection: %s", err.c_str());
            rep.kv_s(kVerdictKey, "fail");
            rep.kv_s(std::string(kVerdictKey) + "_REASON", "device selection: " + err);
            return 1;
        }
        rep.line("selection: %s", sel.note.c_str());
        report_device("A", *sel.a, nullptr);
        report_device("B", *sel.b, nullptr);
        DeviceOpts dopts;
        dopts.external = true;
        dopts.budget = true;
        Device A, B;
        A.create(*sel.a, "A", dopts, op_timeout);
        B.create(*sel.b, "B", dopts, op_timeout);
        if (!A.can_export_dmabuf() || !B.can_export_dmabuf()) {
            supported = false;
            reason = "VK_KHR_external_memory_fd / VK_EXT_external_memory_dma_buf unavailable";
            rep.line("SKIP %s", reason.c_str());
        } else {
            const DmabufSupport ea = query_dmabuf_support(A, kUsage), eb = query_dmabuf_support(B, kUsage);
            rep.kv_b("hs_A_dmabuf_exportable", ea.exportable);
            rep.kv_b("hs_A_dmabuf_importable", ea.importable);
            rep.kv_b("hs_B_dmabuf_exportable", eb.exportable);
            rep.kv_b("hs_B_dmabuf_importable", eb.importable);
            if (!ea.exportable || !eb.importable) {
                supported = false;
                reason = "dma-buf buffers not exportable on A / importable on B (vkGetPhysicalDeviceExternalBufferProperties)";
                rep.line("SKIP %s", reason.c_str());
            }
        }
        if (supported) {
            Ctx cx;
            cx.smoke = args.has("smoke-no-replay");
            cx.a = &A;
            cx.b = &B;
            const Spirv rd = spv_bda_read(), bw = spv_bw_read();
            make_compute_pipe(B, rd.data, rd.bytes, kShaderPcBytes, &cx.read_b);
            make_compute_pipe(B, bw.data, bw.bytes, kShaderPcBytes, &cx.bw_b);
            BufferSpec rs;
            rs.size = 4096;
            rs.bda = true;
            rs.req = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
            rs.prefer = VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
            cx.res_b = make_buffer(B, rs);
            BufferSpec ks;
            ks.size = 1024 * 256 * 4;
            ks.bda = true;
            ks.req = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
            cx.sink_b = make_buffer(B, ks);

            // Memory guard: each size holds `sz` of host memory on A (export) and on B (staging) plus `sz` of VRAM
            // on B. Cap by VK_EXT_memory_budget headroom and, for host memory, 25% of MemAvailable.
            const int ha = A.find_type(~0u, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            const int hb = B.find_type(~0u, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            const int lb = B.find_type(~0u, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
            uint64_t cap = UINT64_MAX;
            if (ha >= 0 && hb >= 0) cap = choose_budget(A, static_cast<uint32_t>(ha), &B, static_cast<uint32_t>(hb), UINT64_MAX, "host");
            if (lb >= 0) cap = std::min(cap, choose_budget(B, static_cast<uint32_t>(lb), nullptr, 0, UINT64_MAX, "vram"));
            uint32_t skipped_sizes = 0;
            if (args.has("cross-sync")) {
                wd.stage("cross-sync");
                test_cross_sync(inst, A, B, static_cast<uint32_t>(std::max<uint64_t>(1, args.u64("cross-sync", 3))), args.str("cross-sync-only", ""));
                sizes.clear();
                ++tested;
                ++okc;
            }
            for (uint64_t sz : sizes) {
                if (sz > cap) {
                    rep.line("SKIP size %s: exceeds the safe memory budget of %llu MiB", size_tag(sz).c_str(),
                             static_cast<unsigned long long>(cap / MiB));
                    rep.kv_s("hs_" + size_tag(sz) + "_ok", "skip");
                    ++skipped_sizes;
                    continue;
                }
                rep.line("== size %s ==", size_tag(sz).c_str());
                wd.stage("size " + size_tag(sz));
                ++tested;
                try {
                    if (test_size(cx, sz)) ++okc;
                } catch (const TimeoutFail&) {
                    throw;
                } catch (const std::exception& e) {
                    rep.line("FAIL size %s: %s", size_tag(sz).c_str(), e.what());
                    rep.kv_b("hs_" + size_tag(sz) + "_ok", false);
                }
                if (!args.has("no-bda") && A.bda && B.bda) {
                    wd.stage("bda " + size_tag(sz));
                    try {
                        test_bda(cx, sz);
                    } catch (const TimeoutFail&) {
                        throw;
                    } catch (const std::exception& e) {
                        rep.line("  BDA test failed: %s", e.what());
                        rep.kv_s("hs_" + size_tag(sz) + "_bda_error", e.what());
                    }
                }
            }
            if (skipped_sizes && !tested) reason = "every requested size exceeded the safe memory budget";
        }
    } catch (const TimeoutFail& e) {
        rep.line("FAIL timeout: %s", e.what());
        reason = std::string("timeout: ") + e.what();
        okc = 0;
    } catch (const std::exception& e) {
        rep.line("FAIL %s", e.what());
        reason = e.what();
        okc = 0;
    }
    const std::string verdict = hostshare_verdict(supported, tested, okc);
    rep.line("---- summary ----");
    rep.kv_u("hs_sizes_tested", tested);
    rep.kv_u("hs_sizes_ok", okc);
    rep.kv_s(kVerdictKey, verdict);
    if (!reason.empty()) rep.kv_s(std::string(kVerdictKey) + "_REASON", reason);
    rep.close();
    return verdict == "pass" ? 0 : verdict == "skip" ? 3 : 1;
}
