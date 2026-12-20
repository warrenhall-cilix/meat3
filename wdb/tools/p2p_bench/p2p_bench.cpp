// p2p_bench: dma-buf cross-GPU frame copy (B -> A) benchmark.
//
//  mode a: A's VRAM exported as dma-buf, imported on B; B copies its frame into it (P2P write path)
//  mode b: B's VRAM exported, imported on A; A copies out of it (P2P read path)
//  mode c: system-memory (GTT) buffer exported from A, imported on B; B writes it, A reads it (bounce)
//
// Per mode: throughput, per-copy latency (GPU timestamps and CPU wall), end-to-end "B finished -> A has the
// frame" latency over a sync_fd handoff vs a host relay, and whether the "VRAM" buffer really stayed in VRAM
// (memory-budget and sysfs deltas around export/import/first use). Verdict line: P2P_VERDICT=p2p|sysmem_bounce|fail.
//
// Frames: 2560x1440 RGBA8 and RGBA16F (the target display; --width/--height change it), plus the same formats at
// 5120x1440 measured in the same run and tagged as reference ("ref_rgba8", "ref_rgba16f"). The verdict is taken from
// the primary frames only; the reference rows are reported, never judged.
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <functional>
#include <string>
#include <vector>

#include "logic.h"
#include "report.h"
#include "vkh.h"

using namespace wdbt;

namespace {

constexpr const char* kVerdictKey = "P2P_VERDICT";
constexpr VkExternalMemoryHandleTypeFlagBits kDmaBuf = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
constexpr VkBufferUsageFlags kUsage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
constexpr VkExternalSemaphoreHandleTypeFlagBits kSyncFd = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;

struct Ctx {
    Device* a;
    Device* b;
    bool sync_fd_ok = false;
    uint32_t frames = 500;
    double link_gbps = 0;      // slower endpoint's PCIe ceiling, 0 = unknown
    bool same_device = false;  // A and B are one physical device: no link is crossed
};

using Frame = FrameSpec;

// ---- Memory placement snapshots ---------------------------------------------------------------

struct Snap {
    MemUsage mu;
    SysfsMem sf;
};

Snap take(Device& d) { return {d.mem_usage(), read_sysfs_mem(d.bdf)}; }

struct Delta {
    bool sysfs = false, budget = false;
    int64_t sys_vram = 0, sys_gtt = 0, bud_local = 0, bud_nonlocal = 0;
};

Delta diff(const Snap& from, const Snap& to) {
    Delta d;
    auto s = [](uint64_t x, uint64_t y) { return static_cast<int64_t>(y) - static_cast<int64_t>(x); };
    if (from.sf.ok && to.sf.ok) {
        d.sysfs = true;
        d.sys_vram = s(from.sf.vram_used, to.sf.vram_used);
        d.sys_gtt = s(from.sf.gtt_used, to.sf.gtt_used);
    }
    if (from.mu.valid && to.mu.valid) {
        d.budget = true;
        d.bud_local = s(from.mu.local_used, to.mu.local_used);
        d.bud_nonlocal = s(from.mu.nonlocal_used, to.mu.nonlocal_used);
    }
    return d;
}

double mib(int64_t b) { return static_cast<double>(b) / static_cast<double>(MiB); }

Placement classify(uint64_t size, const Delta& d) {
    if (d.sysfs) return classify_placement(size, d.sys_vram, d.sys_gtt);
    if (d.budget) return classify_placement(size, d.bud_local, d.bud_nonlocal);
    return Placement::Unknown;
}

void print_delta(const char* when, const char* dev, const Delta& d) {
    Reporter& r = Reporter::get();
    char buf[256];
    int n = std::snprintf(buf, sizeof buf, "    %-18s %s:", when, dev);
    if (d.budget) n += std::snprintf(buf + n, sizeof buf - static_cast<size_t>(n), " budget local %+.1f MiB nonlocal %+.1f MiB;", mib(d.bud_local), mib(d.bud_nonlocal));
    if (d.sysfs) n += std::snprintf(buf + n, sizeof buf - static_cast<size_t>(n), " sysfs vram %+.1f MiB gtt %+.1f MiB", mib(d.sys_vram), mib(d.sys_gtt));
    if (!d.budget && !d.sysfs) std::snprintf(buf + n, sizeof buf - static_cast<size_t>(n), " (no usage data)");
    r.line("%s", buf);
}

// ---- Copy helpers -----------------------------------------------------------------------------

VkCommandBuffer rec_copy(Device& d, Buffer& src, Buffer& dst, uint64_t bytes, GpuTimer* t, uint32_t reps = 1) {
    VkCommandBuffer cb = d.alloc_cb();
    d.begin(cb);
    if (t) {
        t->reset(cb);
        t->stamp(cb, 0);
    }
    const VkBufferCopy rg{0, 0, bytes};
    for (uint32_t i = 0; i < reps; ++i) {
        vkf.vkCmdCopyBuffer(cb, src.buf, dst.buf, 1, &rg);
        if (i + 1 < reps)
            cmd_barrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT);
    }
    if (t) t->stamp(cb, 1, true);
    d.end(cb);
    return cb;
}

struct CopyStats {
    Stats gpu_ms, cpu_ms;
    double gbps_pipelined = 0;
};

CopyStats measure_copy(Device& d, Buffer& src, Buffer& dst, uint64_t bytes, uint32_t frames) {
    CopyStats cs;
    GpuTimer timer(d, 2);
    for (int i = 0; i < 3; ++i) {  // warm-up
        VkCommandBuffer cb = rec_copy(d, src, dst, bytes, nullptr);
        d.submit_wait(cb, "warmup");
        d.free_cb(cb);
    }
    for (uint32_t i = 0; i < frames; ++i) {
        VkCommandBuffer cb = rec_copy(d, src, dst, bytes, &timer);
        const uint64_t t0 = now_ns();
        d.submit_wait(cb, "copy");
        const uint64_t t1 = now_ns();
        const auto ticks = timer.read();
        cs.gpu_ms.add(timer.ms(ticks, 0, 1));
        cs.cpu_ms.add(ns_to_ms(t1 - t0));
        d.free_cb(cb);
    }
    // Pipelined throughput: batches of K back-to-back copies, one fence on the last submit.
    constexpr uint32_t K = 8;
    const uint32_t batches = std::max<uint32_t>(1, frames / K);
    std::vector<VkCommandBuffer> cbs;
    for (uint32_t i = 0; i < batches; ++i) cbs.push_back(rec_copy(d, src, dst, bytes, nullptr, K));
    d.reset_fence(d.fence);
    const uint64_t t0 = now_ns();
    for (uint32_t i = 0; i < batches; ++i) {
        Device::Submit s;
        s.cb = cbs[i];
        if (i + 1 == batches) s.fence = d.fence;
        WDBT_VK(d.submit(s));
    }
    d.wait_fence(d.fence, "pipelined");
    const uint64_t t1 = now_ns();
    for (VkCommandBuffer cb : cbs) d.free_cb(cb);
    const double secs = static_cast<double>(t1 - t0) / 1e9;
    cs.gbps_pipelined = secs > 0 ? static_cast<double>(bytes) * K * batches / secs / 1e9 : 0;
    return cs;
}

void emit_stats(const std::string& p, const char* what, const Stats& s) {
    Reporter& r = Reporter::get();
    r.kv_d(p + "_" + what + "_p50_ms", s.percentile(50), 4);
    r.kv_d(p + "_" + what + "_p99_ms", s.percentile(99), 4);
    r.kv_d(p + "_" + what + "_max_ms", s.max(), 4);
}

void emit_copy(const std::string& p, const char* stage, const CopyStats& c, uint64_t bytes) {
    Reporter& r = Reporter::get();
    const std::string q = p + "_" + stage;
    emit_stats(q, "gpu", c.gpu_ms);
    emit_stats(q, "cpu", c.cpu_ms);
    r.kv_d(q + "_gbps_pipelined", c.gbps_pipelined, 2);
    const double gp50 = c.gpu_ms.percentile(50);
    r.kv_d(q + "_gbps_gpu_p50", gp50 > 0 ? static_cast<double>(bytes) / (gp50 * 1e6) : 0, 2);
    r.line("    %-8s GPU p50/p99/max %.3f/%.3f/%.3f ms  CPU %.3f/%.3f/%.3f ms  pipelined %.2f GB/s", stage,
           gp50, c.gpu_ms.percentile(99), c.gpu_ms.max(), c.cpu_ms.percentile(50), c.cpu_ms.percentile(99),
           c.cpu_ms.max(), c.gbps_pipelined);
}

// ---- One mode ---------------------------------------------------------------------------------

struct StageOut {
    std::string stage;  // "b_write" (B pushes the frame), "a_read" (A pulls it), "bounce_serial" (mode c, both)
    double gpu_p50_ms = 0;  // per-frame copy, GPU timestamps (0 for bounce_serial)
    double gbps = 0;        // pipelined throughput
};

struct ModeOut {
    ModeResult res;
    double fps_tp = 0, fps_e2e = 0;
    std::string unknown_reason;  // why placement could not be determined
    std::vector<StageOut> stages;
};

// Drops the "forbid" constraint when the device has no such type (e.g. lavapipe's single memory type).
void relax(Device& d, BufferSpec& s) {
    if (d.find_type(~0u, s.req, s.forbid) < 0) s.forbid = 0;
}

BufferSpec vram_spec(Device& d, uint64_t size) {
    BufferSpec s;
    s.size = size;
    s.usage = kUsage;
    s.req = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    s.forbid = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    relax(d, s);
    return s;
}

void fill_buffer(Device& d, Buffer& b, uint32_t word) {
    VkCommandBuffer cb = d.alloc_cb();
    d.begin(cb);
    vkf.vkCmdFillBuffer(cb, b.buf, 0, b.size, word);
    d.end(cb);
    d.submit_wait(cb, "fill");
    d.free_cb(cb);
}

ModeOut run_mode(Ctx& cx, const Frame& fr, char mode) {
    Reporter& rep = Reporter::get();
    Device& A = *cx.a;
    Device& B = *cx.b;
    const uint64_t size = fr.bytes;
    const std::string p = "p2p_" + fr.tag + "_" + std::string(1, mode);
    ModeOut out;
    const char* names[] = {"a: B writes into A's VRAM (dma-buf import on B)", "b: A reads B's VRAM (dma-buf import on A)",
                           "c: system-memory bounce (GTT exported from A, B writes, A reads)"};
    rep.line("== %s %s ==", fr.tag.c_str(), names[mode - 'a']);

    // Auxiliary buffers first, so they do not pollute the usage deltas.
    Buffer a_local = make_buffer(A, vram_spec(A, size));
    Buffer b_local = make_buffer(B, vram_spec(B, size));
    Buffer a_small = make_buffer(A, vram_spec(A, 4096));
    fill_buffer(B, b_local, 0xC0FFEE00u + static_cast<uint32_t>(mode));

    Device& exp_dev = mode == 'b' ? B : A;
    Device& imp_dev = mode == 'b' ? A : B;
    const Snap s0a = take(A), s0b = take(B);

    BufferSpec es = mode == 'c' ? BufferSpec{} : vram_spec(exp_dev, size);
    if (mode == 'c') {
        es.size = size;
        es.usage = kUsage;
        es.req = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
        es.forbid = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
        es.prefer = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    }
    relax(exp_dev, es);
    es.export_types = kDmaBuf;
    Buffer exp = make_buffer(exp_dev, es);
    ScopedFd fdh(export_fd(exp, kDmaBuf));  // closed on every path, including exceptions
    const int fd = fdh.get();
    rep.line("  exporter %s: %s", exp_dev.label.c_str(), exp_dev.describe_type(exp.type).c_str());
    const Snap s1a = take(A), s1b = take(B);

    std::vector<ImportAttempt> attempts;
    if (mode == 'c')
        attempts = {{VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                     VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, "host-visible+coherent, non-device-local"},
                    {VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, 0, "host-visible"},
                    {0, 0, "any type in fd mask"}};
    else
        attempts = {{VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, "device-local, not host-visible"},
                    {VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0, "device-local"},
                    {0, 0, "any type in fd mask"}};
    Buffer imp;
    std::string how;
    BufferSpec ibase;
    ibase.usage = kUsage;
    VkResult r = import_dmabuf(imp_dev, fd, size, exp.alloc_size, attempts, ibase, &imp, &how);
    fdh.reset();
    if (r != VK_SUCCESS) {
        rep.line("FAIL import on %s: %s (%s)", imp_dev.label.c_str(), vk_result_name(r), how.c_str());
        rep.kv_s(p + "_ok", "0");
        rep.kv_s(p + "_fail", std::string("import:") + vk_result_name(r));
        return out;
    }
    rep.line("  importer %s: %s via '%s'", imp_dev.label.c_str(), imp_dev.describe_type(imp.type).c_str(), how.c_str());
    rep.kv_s(p + "_import_type", imp_dev.describe_type(imp.type));
    const Snap s2a = take(A), s2b = take(B);

    Buffer& b_dst = mode == 'b' ? exp : imp;   // what B's producer copy writes
    Buffer& a_src = mode == 'b' ? imp : exp;   // what A's consumer reads

    // First use + integrity: B produces the frame, A copies it to A-local, CPU verifies.
    {
        VkCommandBuffer cb = rec_copy(B, b_local, b_dst, size, nullptr);
        B.submit_wait(cb, "first_use_b");
        B.free_cb(cb);
        cb = rec_copy(A, a_src, a_local, size, nullptr);
        A.submit_wait(cb, "first_use_a");
        A.free_cb(cb);
    }
    const Snap s3a = take(A), s3b = take(B);
    {
        BufferSpec ss;
        ss.size = size;
        ss.req = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        ss.forbid = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
        ss.prefer = VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
        relax(A, ss);
        Buffer stage = make_buffer(A, ss);
        VkCommandBuffer cb = rec_copy(A, a_local, stage, size, nullptr);
        A.submit_wait(cb, "verify_copy");
        A.free_cb(cb);
        stage.invalidate();
        const auto* w = static_cast<const uint32_t*>(stage.map());
        const uint32_t want = 0xC0FFEE00u + static_cast<uint32_t>(mode);
        uint64_t bad = 0;
        for (uint64_t i = 0; i < size / 4; ++i) bad += w[i] != want;
        rep.kv_u(p + "_integrity_bad_words", bad);
        rep.line("  integrity (B frame -> A): %s", bad ? "MISMATCH" : "OK");
        if (bad) {
            rep.kv_s(p + "_ok", "0");
            rep.kv_s(p + "_fail", "data mismatch");
            return out;
        }
    }

    // Placement: judged on the exporter's usage change over the whole run so far.
    const Snap& s0e = mode == 'b' ? s0b : s0a;
    const Snap& s3e = mode == 'b' ? s3b : s3a;
    const Delta de = diff(s0e, s3e);
    out.res.placement = classify(size, de);
    if (out.res.placement == Placement::Unknown) {
        char rb[256];
        if (!de.sysfs && !de.budget)
            std::snprintf(rb, sizeof rb, "mode %c: no usage counters (sysfs mem_info_* unreadable, VK_EXT_memory_budget absent)", mode);
        else
            std::snprintf(rb, sizeof rb, "mode %c: ambiguous %s deltas vram %+.1f MiB gtt %+.1f MiB for a %.1f MiB buffer",
                          mode, de.sysfs ? "sysfs" : "budget", mib(de.sysfs ? de.sys_vram : de.bud_local),
                          mib(de.sysfs ? de.sys_gtt : de.bud_nonlocal), mib(static_cast<int64_t>(size)));
        out.unknown_reason = rb;
    }
    print_delta("after export", "A", diff(s0a, s1a));
    print_delta("after export", "B", diff(s0b, s1b));
    print_delta("after import", "A", diff(s0a, s2a));
    print_delta("after import", "B", diff(s0b, s2b));
    print_delta("after first use", "A", diff(s0a, s3a));
    print_delta("after first use", "B", diff(s0b, s3b));
    rep.line("  placement of the exported buffer (judged on exporter %s): %s", exp_dev.label.c_str(),
             placement_name(out.res.placement));
    rep.kv_s(p + "_placement", placement_name(out.res.placement));
    if (de.sysfs) {
        rep.kv_d(p + "_exporter_vram_delta_mib", mib(de.sys_vram), 1);
        rep.kv_d(p + "_exporter_gtt_delta_mib", mib(de.sys_gtt), 1);
    }
    if (de.budget) {
        rep.kv_d(p + "_exporter_budget_local_delta_mib", mib(de.bud_local), 1);
        rep.kv_d(p + "_exporter_budget_nonlocal_delta_mib", mib(de.bud_nonlocal), 1);
    }

    // Copy latency and throughput.
    CopyStats cs_b, cs_a;
    double gbps = 0;
    if (mode == 'a' || mode == 'c') {
        cs_b = measure_copy(B, b_local, b_dst, size, cx.frames);
        emit_copy(p, "b_write", cs_b, size);
        gbps = cs_b.gbps_pipelined;
        out.stages.push_back({"b_write", cs_b.gpu_ms.percentile(50), cs_b.gbps_pipelined});
    }
    if (mode == 'b' || mode == 'c') {
        cs_a = measure_copy(A, a_src, a_local, size, cx.frames);
        emit_copy(p, "a_read", cs_a, size);
        gbps = mode == 'b' ? cs_a.gbps_pipelined : 0;
        out.stages.push_back({"a_read", cs_a.gpu_ms.percentile(50), cs_a.gbps_pipelined});
    }
    if (mode == 'c' && cs_b.gbps_pipelined > 0 && cs_a.gbps_pipelined > 0) {
        gbps = 1.0 / (1.0 / cs_b.gbps_pipelined + 1.0 / cs_a.gbps_pipelined);  // serial B then A
        rep.kv_d(p + "_bounce_serial_gbps", gbps, 2);
        rep.kv_d(p + "_bounce_overlapped_gbps", std::min(cs_b.gbps_pipelined, cs_a.gbps_pipelined), 2);
        out.stages.push_back({"bounce_serial", 0, gbps});
    }
    out.res.gbps = gbps;
    if (mode != 'c' && out.res.placement != Placement::Unknown) {
        std::string why;
        const Placement before = out.res.placement;
        out.res.placement = crosscheck_placement(before, gbps, cx.link_gbps, cx.same_device, &why);
        if (out.res.placement != before) {
            out.unknown_reason = "mode " + std::string(1, mode) + ": " + why;
            rep.line("  placement DOWNGRADED to unknown_placement: %s", why.c_str());
            rep.kv_s(p + "_placement_crosscheck", "downgraded");
            rep.kv_s(p + "_placement_crosscheck_reason", why);
            rep.kv_s(p + "_placement", placement_name(out.res.placement));
        }
    }
    out.fps_tp = fps_from_gbps(gbps, size);
    rep.kv_d(p + "_gbps", gbps, 2);
    rep.kv_d(p + "_fps_throughput", out.fps_tp, 1);

    // End-to-end: B finished -> A has the frame (consumer: full copy to A-local; mode a: 4 KiB probe, the
    // frame is already in A's memory and only needs to be made visible).
    Buffer& a_dst = mode == 'a' ? a_small : a_local;
    const uint64_t cons_bytes = mode == 'a' ? 4096 : size;
    Stats e2e_fd, e2e_relay, relay_after_b;
    GpuTimer t_dummy(A, 2);
    if (cx.sync_fd_ok) {
        VkSemaphore sem_b = B.make_semaphore(false, kSyncFd);
        VkSemaphore sem_a = A.make_semaphore(false, 0);
        VkFence fa = A.make_fence();
        try {
            for (uint32_t i = 0; i < cx.frames; ++i) {
                VkCommandBuffer cbb = rec_copy(B, b_local, b_dst, size, nullptr);
                VkCommandBuffer cba = rec_copy(A, a_src, a_dst, cons_bytes, nullptr);
                const uint64_t t0 = now_ns();
                Device::Submit sb;
                sb.cb = cbb;
                sb.signal = {sem_b};
                WDBT_VK(B.submit(sb));
                auto gi = sinit<VkSemaphoreGetFdInfoKHR>(VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR);
                gi.semaphore = sem_b;
                gi.handleType = kSyncFd;
                int sfd = -1;
                WDBT_VK(vkf.vkGetSemaphoreFdKHR(B.dev, &gi, &sfd));
                ScopedFd sfdh(sfd);  // closed unless the import below succeeds and the driver takes it
                auto ii = sinit<VkImportSemaphoreFdInfoKHR>(VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR);
                ii.semaphore = sem_a;
                ii.flags = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT;
                ii.handleType = kSyncFd;
                ii.fd = sfd;
                WDBT_VK(vkf.vkImportSemaphoreFdKHR(A.dev, &ii));
                sfdh.release();  // imported: the driver owns the fd now
                Device::Submit sa;
                sa.cb = cba;
                sa.wait = {sem_a};
                sa.wait_stage = {VK_PIPELINE_STAGE_TRANSFER_BIT};
                sa.fence = fa;
                WDBT_VK(A.submit(sa));
                A.wait_fence(fa, "e2e_syncfd");
                const uint64_t t1 = now_ns();
                A.reset_fence(fa);
                e2e_fd.add(ns_to_ms(t1 - t0));
                B.free_cb(cbb);
                A.free_cb(cba);
            }
        } catch (const TimeoutFail&) {
            throw;
        } catch (const std::exception& e) {
            rep.line("  sync_fd end-to-end failed: %s", e.what());
            rep.kv_s(p + "_e2e_syncfd", std::string("fail:") + e.what());
        }
        A.destroy_fence(fa);
        A.destroy_semaphore(sem_a);
        B.destroy_semaphore(sem_b);
    } else {
        rep.line("  SKIP sync_fd end-to-end (VK_KHR_external_semaphore_fd SYNC_FD export/import unsupported)");
        rep.kv_s(p + "_e2e_syncfd", "skip");
    }
    {
        VkSemaphore tl_b = B.make_semaphore(true);
        VkSemaphore tl_a = A.make_semaphore(true);
        VkFence fa = A.make_fence();
        for (uint32_t i = 0; i < cx.frames; ++i) {
            const uint64_t n = i + 1;
            VkCommandBuffer cbb = rec_copy(B, b_local, b_dst, size, nullptr);
            VkCommandBuffer cba = rec_copy(A, a_src, a_dst, cons_bytes, nullptr);
            const uint64_t t0 = now_ns();
            Device::Submit sb;
            sb.cb = cbb;
            sb.timeline = true;
            sb.signal = {tl_b};
            sb.signal_val = {n};
            WDBT_VK(B.submit(sb));
            Device::Submit sa;  // pre-submitted: waits for the host-signalled timeline
            sa.cb = cba;
            sa.timeline = true;
            sa.wait = {tl_a};
            sa.wait_stage = {VK_PIPELINE_STAGE_TRANSFER_BIT};
            sa.wait_val = {n};
            sa.fence = fa;
            WDBT_VK(A.submit(sa));
            B.wait_timeline(tl_b, n, "e2e_relay_b");
            const uint64_t tb = now_ns();
            A.signal_timeline(tl_a, n);
            A.wait_fence(fa, "e2e_relay_a");
            const uint64_t t1 = now_ns();
            A.reset_fence(fa);
            e2e_relay.add(ns_to_ms(t1 - t0));
            relay_after_b.add(ns_to_ms(t1 - tb));
            B.free_cb(cbb);
            A.free_cb(cba);
        }
        A.destroy_fence(fa);
        A.destroy_semaphore(tl_a);
        B.destroy_semaphore(tl_b);
    }
    const double gp = (mode == 'a' || mode == 'c' ? cs_b.gpu_ms.percentile(50) : 0) +
                      (mode == 'b' || mode == 'c' ? cs_a.gpu_ms.percentile(50) : 0);
    if (!e2e_fd.empty()) {
        emit_stats(p, "e2e_syncfd", e2e_fd);
        rep.line("    e2e sync_fd   p50/p99/max %.3f/%.3f/%.3f ms (copy GPU time %.3f ms; handoff overhead ~%.3f ms)",
                 e2e_fd.percentile(50), e2e_fd.percentile(99), e2e_fd.max(), gp, e2e_fd.percentile(50) - gp);
    }
    emit_stats(p, "e2e_relay", e2e_relay);
    emit_stats(p, "relay_after_b_done", relay_after_b);
    rep.line("    e2e host relay p50/p99/max %.3f/%.3f/%.3f ms (after B observed done: p50 %.3f ms)",
             e2e_relay.percentile(50), e2e_relay.percentile(99), e2e_relay.max(), relay_after_b.percentile(50));
    double best = e2e_relay.percentile(50);
    if (!e2e_fd.empty()) best = std::min(best, e2e_fd.percentile(50));
    out.fps_e2e = best > 0 ? 1000.0 / best : 0;
    rep.kv_d(p + "_fps_e2e_serial", out.fps_e2e, 1);
    out.res.ok = true;
    rep.kv_b(p + "_ok", true);
    return out;
}

}  // namespace

int main(int argc, char** argv) {
    std::vector<OptSpec> specs = common_opts();
    specs.push_back({"size", true, "frame size: bytes (K/M suffix), rgba8, rgba16f or both (default both)"});
    specs.push_back({"width", true, "primary frame width for rgba8/rgba16f (default 2560; 5120x1440 always runs as reference)"});
    specs.push_back({"height", true, "primary frame height (default 1440)"});
    specs.push_back({"frames", true, "frames per measurement (default 500)"});
    specs.push_back({"modes", true, "subset of a,b,c (default abc)"});
    Args args;
    std::string err;
    if (!args.parse(argc, argv, specs, &err) || args.has("help")) {
        std::fprintf(args.has("help") ? stdout : stderr, "%s%s", err.empty() ? "" : (err + "\n").c_str(),
                     Args::help_text("p2p_bench", "dma-buf cross-GPU frame copy benchmark (B -> A).", specs).c_str());
        return args.has("help") ? 0 : 2;
    }
    const uint64_t w = args.u64("width", 2560), h = args.u64("height", 1440);
    const std::vector<Frame> frames = p2p_frames(args.str("size", "both"), w, h);
    if (frames.empty()) { std::fprintf(stderr, "bad --size / --width / --height\n"); return 2; }
    const std::string modes = args.str("modes", "abc");
    Ctx cx;
    cx.frames = static_cast<uint32_t>(std::max<uint64_t>(1, args.u64("frames", 500)));
    const unsigned timeout = static_cast<unsigned>(args.u64("timeout", 900));
    const double op_timeout = args.f64("op-timeout", 20);
    if (!args.error().empty()) { std::fprintf(stderr, "%s\n", args.error().c_str()); return 2; }

    const char* env_out = std::getenv("WDB_LOG_DIR");
    Reporter& rep = Reporter::get();
    rep.open("p2p_bench", args.str("out", env_out ? env_out : "./"));
    Watchdog wd(timeout, kVerdictKey);
    rep.line("p2p_bench: frames=%u log=%s", cx.frames, rep.path().empty() ? "(stdout only)" : rep.path().c_str());

    std::vector<std::string> per_size;
    std::string reason, unknown_reasons, gbps_list;
    bool ran_any = false;
    struct Row {
        const Frame* fr;
        char mode;
        StageOut st;
    };
    std::vector<Row> rows;  // summary table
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
        rep.kv_s("p2p_link_A", pci_link_summary(sel.a->bdf()));
        rep.kv_s("p2p_link_B", pci_link_summary(sel.b->bdf()));
        DeviceOpts dopts;
        dopts.external = true;
        dopts.budget = true;
        dopts.bda_replay = false;
        Device A, B;
        A.create(*sel.a, "A", dopts, op_timeout);
        B.create(*sel.b, "B", dopts, op_timeout);
        cx.a = &A;
        cx.b = &B;
        cx.same_device = A.phys == B.phys;
        {
            const double la = pci_link_ceiling_gbps(A.bdf), lb = pci_link_ceiling_gbps(B.bdf);
            cx.link_gbps = la > 0 && lb > 0 ? std::min(la, lb) : std::max(la, lb);
            rep.kv_d("p2p_link_ceiling_gbps", cx.link_gbps, 1);
        }
        rep.kv_b("p2p_budget_ext_A", A.has_ext("VK_EXT_memory_budget"));
        rep.kv_b("p2p_budget_ext_B", B.has_ext("VK_EXT_memory_budget"));
        rep.kv_b("p2p_sysfs_usage_A", read_sysfs_mem(A.bdf).ok);
        rep.kv_b("p2p_sysfs_usage_B", read_sysfs_mem(B.bdf).ok);

        // Per-mode dma-buf support: exporter must export and importer import DMA_BUF buffers, and the needed
        // memory types must exist. Unsupported modes are skipped, not failed.
        std::string skip_why[3];
        {
            const bool ext = A.can_export_dmabuf() && B.can_export_dmabuf();
            const DmabufSupport sa = ext ? query_dmabuf_support(A, kUsage) : DmabufSupport{};
            const DmabufSupport sb = ext ? query_dmabuf_support(B, kUsage) : DmabufSupport{};
            rep.kv_b("p2p_dmabuf_ext", ext);
            if (ext) {
                rep.kv_b("p2p_A_dmabuf_exportable", sa.exportable);
                rep.kv_b("p2p_A_dmabuf_importable", sa.importable);
                rep.kv_b("p2p_B_dmabuf_exportable", sb.exportable);
                rep.kv_b("p2p_B_dmabuf_importable", sb.importable);
            }
            const VkMemoryPropertyFlags dl = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, hv = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
            for (int i = 0; i < 3; ++i) {
                const bool bexp = i == 1;  // mode b exports from B
                const DmabufSupport& e = bexp ? sb : sa;
                const DmabufSupport& im = bexp ? sa : sb;
                Device& ed = bexp ? B : A;
                Device& id = bexp ? A : B;
                if (!ext) skip_why[i] = "VK_KHR_external_memory_fd / VK_EXT_external_memory_dma_buf unavailable";
                else if (!e.exportable) skip_why[i] = "dma-buf buffers not exportable on " + ed.label;
                else if (!im.importable) skip_why[i] = "dma-buf buffers not importable on " + id.label;
                else if (ed.find_type(~0u, i == 2 ? hv : dl, 0) < 0 || id.find_type(~0u, i == 2 ? hv : dl, 0) < 0)
                    skip_why[i] = "no matching memory type for the buffer";
            }
        }
        {
            // sync_fd: export on B, import on A.
            auto bi = sinit<VkPhysicalDeviceExternalSemaphoreInfo>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO);
            bi.handleType = kSyncFd;
            auto pb = sinit<VkExternalSemaphoreProperties>(VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES);
            auto pa = sinit<VkExternalSemaphoreProperties>(VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES);
            vkf.vkGetPhysicalDeviceExternalSemaphoreProperties(B.phys, &bi, &pb);
            vkf.vkGetPhysicalDeviceExternalSemaphoreProperties(A.phys, &bi, &pa);
            cx.sync_fd_ok = B.can_sync_fd() && A.can_sync_fd() &&
                            (pb.externalSemaphoreFeatures & VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT) &&
                            (pa.externalSemaphoreFeatures & VK_EXTERNAL_SEMAPHORE_FEATURE_IMPORTABLE_BIT);
            rep.kv_b("p2p_sync_fd_supported", cx.sync_fd_ok);

            for (const Frame& fr : frames) {
                if (fr.w)
                    rep.line("######## frame %s %llux%llu: %llu bytes (%s)%s ########", fr.tag.c_str(),
                             static_cast<unsigned long long>(fr.w), static_cast<unsigned long long>(fr.h),
                             static_cast<unsigned long long>(fr.bytes), frame_mb(fr.bytes).c_str(),
                             fr.reference ? " REFERENCE, not judged" : "");
                else
                    rep.line("######## frame %s: %llu bytes (%s) ########", fr.tag.c_str(),
                             static_cast<unsigned long long>(fr.bytes), frame_mb(fr.bytes).c_str());
                rep.kv_u("p2p_" + fr.tag + "_bytes", fr.bytes);
                rep.kv_d("p2p_" + fr.tag + "_mb", static_cast<double>(fr.bytes) / 1e6, 1);
                if (fr.w) rep.kv_s("p2p_" + fr.tag + "_extent", std::to_string(fr.w) + "x" + std::to_string(fr.h));
                rep.kv_b("p2p_" + fr.tag + "_reference", fr.reference);
                ModeResult mr[3];
                ModeOut mo[3];
                bool skipped[3] = {false, false, false};
                // Memory guard: every mode holds ~2x frame of VRAM per device (local copy + export/import); mode c
                // also ~2x frame of host memory on A (exported GTT buffer + verify staging).
                std::string mem_skip[3];
                {
                    const int la = A.find_type(~0u, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
                    const int lb = B.find_type(~0u, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
                    const int ha = A.find_type(~0u, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
                    char b[160];
                    if (la >= 0 && lb >= 0) {
                        const uint64_t cap = choose_budget(A, static_cast<uint32_t>(la), &B, static_cast<uint32_t>(lb), UINT64_MAX, "vram");
                        if (2 * fr.bytes > cap) {
                            std::snprintf(b, sizeof b, "frame needs ~2x %llu MiB of VRAM, safe budget is %llu MiB",
                                          static_cast<unsigned long long>(fr.bytes / MiB), static_cast<unsigned long long>(cap / MiB));
                            for (auto& m : mem_skip) m = b;
                        }
                    }
                    if (ha >= 0 && mem_skip[2].empty()) {
                        const uint64_t cap = choose_budget(A, static_cast<uint32_t>(ha), nullptr, 0, UINT64_MAX, "host");
                        if (2 * fr.bytes > cap) {
                            std::snprintf(b, sizeof b, "frame needs ~2x %llu MiB of host memory, safe budget is %llu MiB",
                                          static_cast<unsigned long long>(fr.bytes / MiB), static_cast<unsigned long long>(cap / MiB));
                            mem_skip[2] = b;
                        }
                    }
                }
                for (char m = 'a'; m <= 'c'; ++m) {
                    if (modes.find(m) == std::string::npos) continue;
                    const std::string& why = skip_why[m - 'a'].empty() ? mem_skip[m - 'a'] : skip_why[m - 'a'];
                    if (!why.empty()) {
                        rep.line("SKIP %s mode %c: %s", fr.tag.c_str(), m, why.c_str());
                        rep.kv_s("p2p_" + fr.tag + "_" + std::string(1, m) + "_ok", "skip");
                        skipped[m - 'a'] = true;
                        continue;
                    }
                    if (!fr.reference) ran_any = true;
                    wd.stage(fr.tag + "/" + std::string(1, m));
                    try {
                        mo[m - 'a'] = run_mode(cx, fr, m);
                        for (const StageOut& so : mo[m - 'a'].stages) rows.push_back({&fr, m, so});
                    } catch (const TimeoutFail&) {
                        throw;
                    } catch (const std::exception& e) {
                        rep.line("FAIL %s mode %c: %s", fr.tag.c_str(), m, e.what());
                        rep.kv_s("p2p_" + fr.tag + "_" + std::string(1, m) + "_ok", "0");
                        rep.kv_s("p2p_" + fr.tag + "_" + std::string(1, m) + "_fail", e.what());
                    }
                    mr[m - 'a'] = mo[m - 'a'].res;
                }
                if (skipped[0] && skipped[1] && skipped[2]) continue;  // nothing ran for this size
                if (fr.reference) continue;  // reported above and in the summary, not judged
                const std::string v = p2p_verdict(mr[0], mr[1], mr[2]);
                per_size.push_back(v);
                // Achievable fps for B -> A frames on the path the verdict identifies.
                double fps = 0;
                const char* path = "none";
                if (v == "p2p") {
                    for (int i = 0; i < 2; ++i)
                        if (mr[i].ok && mr[i].placement == Placement::Vram && mo[i].fps_tp > fps) {
                            fps = mo[i].fps_tp;
                            path = i == 0 ? "a" : "b";
                        }
                } else if (v == "unknown_placement") {
                    // Throughput decides: best of everything that worked, with the reason recorded.
                    for (int i = 0; i < 3; ++i)
                        if (mr[i].ok && mo[i].fps_tp > fps) { fps = mo[i].fps_tp; path = i == 0 ? "a" : i == 1 ? "b" : "c"; }
                    double best_gbps = 0;
                    for (int i = 0; i < 2; ++i)
                        if (mr[i].ok && mr[i].placement == Placement::Unknown) {
                            best_gbps = std::max(best_gbps, mr[i].gbps);
                            unknown_reasons += (unknown_reasons.empty() ? "" : "; ") + fr.tag + " " + mo[i].unknown_reason;
                        }
                    rep.kv_d("p2p_" + fr.tag + "_unknown_placement_gbps", best_gbps, 2);
                    gbps_list += (gbps_list.empty() ? "" : ",") + fr.tag + "=" + std::to_string(best_gbps).substr(0, 5);
                } else if (v == "sysmem_bounce") {
                    if (mr[2].ok) { fps = mo[2].fps_tp; path = "c"; }
                    else
                        for (int i = 0; i < 2; ++i)
                            if (mr[i].ok && mo[i].fps_tp > fps) { fps = mo[i].fps_tp; path = i == 0 ? "a" : "b"; }
                }
                rep.kv_s("p2p_" + fr.tag + "_verdict", v);
                rep.kv_s("p2p_" + fr.tag + "_best_path", path);
                rep.kv_d("p2p_" + fr.tag + "_fps_ceiling", fps, 1);
                rep.line("%s: verdict=%s via mode %s, achievable B->A ceiling %.1f fps (throughput-bound)", fr.tag.c_str(),
                         v.c_str(), path, fps);
            }
        }
    } catch (const TimeoutFail& e) {
        rep.line("FAIL timeout: %s", e.what());
        reason = std::string("timeout: ") + e.what();
        per_size.clear();
    } catch (const std::exception& e) {
        rep.line("FAIL %s", e.what());
        reason = e.what();
        per_size.clear();
    }
    std::string verdict = reason.empty() ? p2p_overall(per_size) : "fail";
    if (reason.empty() && !ran_any) {
        verdict = "skip";
        reason = "dma-buf export/import unsupported for every requested mode";
    } else if (reason.empty() && verdict == "unknown_placement") {
        reason = "placement undetermined: " + unknown_reasons;
        rep.kv_s("P2P_VERDICT_GBPS", gbps_list);
    }
    rep.line("---- summary ----");
    rep.line("Per-frame copy B -> A (GPU p50 = one copy, GPU timestamps; ms/frame and GB/s = pipelined throughput):");
    rep.line("  %-12s %-10s %-8s %-4s %-14s %10s %12s %8s", "frame", "extent", "size", "mode", "direction",
             "GPU p50 ms", "ms/frame", "GB/s");
    for (const Row& r : rows) {
        const std::string ext = r.fr->w ? std::to_string(r.fr->w) + "x" + std::to_string(r.fr->h) : "-";
        const double ms = r.st.gbps > 0 ? static_cast<double>(r.fr->bytes) / (r.st.gbps * 1e6) : 0;
        char gp[16];
        if (r.st.gpu_p50_ms > 0) std::snprintf(gp, sizeof gp, "%.3f", r.st.gpu_p50_ms);
        else std::snprintf(gp, sizeof gp, "-");
        rep.line("  %-12s %-10s %-8s %-4c %-14s %10s %12.3f %8.2f%s", r.fr->tag.c_str(), ext.c_str(),
                 frame_mb(r.fr->bytes).c_str(), r.mode, r.st.stage.c_str(), gp, ms, r.st.gbps,
                 r.fr->reference ? "  (reference)" : "");
    }
    if (rows.empty()) rep.line("  (no copy measured)");
    rep.line("Caveat: placement is inferred from device-wide usage counters; other GPU users (compositor on A) add noise.");
    rep.kv_s(kVerdictKey, verdict);
    if (!reason.empty()) rep.kv_s(std::string(kVerdictKey) + "_REASON", reason);
    rep.close();
    return verdict == "fail" ? 1 : verdict == "skip" ? 3 : 0;
}
