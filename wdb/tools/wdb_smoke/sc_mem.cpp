// Scenarios: churn, hostmem, upload_readback.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>

#include "logic.h"
#include "scenarios.h"

namespace smoke {

// ---- churn ------------------------------------------------------------------------------------

namespace {

struct RawBuffer {
    Ctx* c;
    VkBuffer b = VK_NULL_HANDLE;
    ~RawBuffer() {
        if (b && !c->poisoned) vk.DestroyBuffer(c->dev, b, nullptr);
    }
};

struct BufView {
    Buf b;
    Res<VkBufferView> v;
};

struct PoolSet {
    Res<VkDescriptorPool> p;
};

}  // namespace

void sc_churn(Ctx& c) {
    constexpr uint32_t kTotal = 10000, kMaxLive = 192;
    wdbt::Rng rng(c.opt.seed);
    XformPipe xp = make_xform(c);
    const Spv xs = spv_xform();
    auto sm = c.shader(xs.data, xs.bytes);
    VkPipelineCache cache = VK_NULL_HANDLE;
    {
        auto ci = sinit<VkPipelineCacheCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO);
        VKCHK(vk.CreatePipelineCache(c.dev, &ci, nullptr, &cache));
    }
    auto cache_r = c.own(cache, [&c](VkPipelineCache h) { vk.DestroyPipelineCache(c.dev, h, nullptr); });
    Buf shared = c.buffer(4096, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, Mem::Device);

    struct Item {
        int kind;
        std::shared_ptr<void> obj;
    };
    std::vector<Item> live;
    uint32_t made[7] = {};
    const char* kind_name[7] = {"buffer(unbound)", "buffer+memory", "image+view", "sampler", "descriptor pool+set", "compute pipeline(cache)", "buffer view"};
    auto destroy_random = [&] {
        const size_t i = static_cast<size_t>(rng.below(live.size()));
        live[i] = std::move(live.back());  // non-LIFO destruction order
        live.pop_back();
    };
    for (uint32_t it = 0; it < kTotal; ++it) {
        if ((it & 1023) == 0) set_stage("churn: %u / %u objects", it, kTotal);
        const uint32_t r = static_cast<uint32_t>(rng.below(100));
        int kind;
        std::shared_ptr<void> obj;
        if (r < 25) {
            kind = 0;
            auto rb = std::make_shared<RawBuffer>();
            rb->c = &c;
            auto bi = sinit<VkBufferCreateInfo>(VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO);
            bi.size = 256 * (1 + rng.below(64));
            bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
            VKCHK(vk.CreateBuffer(c.dev, &bi, nullptr, &rb->b));
            obj = rb;
        } else if (r < 45) {
            kind = 1;
            obj = std::make_shared<Buf>(c.buffer(1024 * (1 + rng.below(8)), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                                 rng.chance(0.3) ? Mem::Upload : Mem::Device));
        } else if (r < 62) {
            kind = 2;
            const uint32_t d = 8u << rng.below(3);
            obj = std::make_shared<Img>(c.image2d(d, d, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT));
        } else if (r < 74) {
            kind = 3;
            obj = std::make_shared<Res<VkSampler>>(c.sampler(rng.chance(0.5) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST));
        } else if (r < 86) {
            kind = 4;
            auto ps = std::make_shared<PoolSet>();
            ps->p = c.desc_pool(4, {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 8}});
            VkDescriptorSet s = c.alloc_set(ps->p, xp.dsl);
            write_xform_set(c, s, shared.b, 0, 4096, shared.b, 0, 4096);
            obj = ps;
        } else if (r < 90) {
            kind = 5;
            const uint32_t bias = static_cast<uint32_t>(rng.below(8));  // 8 distinct specialisations -> cache hits
            const VkSpecializationMapEntry me{0, 0, 4};
            VkSpecializationInfo si{1, &me, 4, &bias};
            obj = std::make_shared<Res<VkPipeline>>(c.compute_pipe(sm, xp.pl, &si, cache));
        } else {
            kind = 6;
            auto bv = std::make_shared<BufView>();
            bv->b = c.buffer(1024, VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT, Mem::Device);
            auto vi = sinit<VkBufferViewCreateInfo>(VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO);
            vi.buffer = bv->b.b;
            vi.format = VK_FORMAT_R32_UINT;
            vi.range = VK_WHOLE_SIZE;
            VkBufferView v = VK_NULL_HANDLE;
            VKCHK(vk.CreateBufferView(c.dev, &vi, nullptr, &v));
            bv->v = c.own(v, [&c](VkBufferView h) { vk.DestroyBufferView(c.dev, h, nullptr); });
            obj = bv;
        }
        ++made[kind];
        live.push_back({kind, std::move(obj)});
        while (live.size() > kMaxLive || (!live.empty() && rng.chance(0.15))) destroy_random();
    }
    set_stage("churn: tearing down %zu live objects", live.size());
    while (!live.empty()) destroy_random();
    std::string summary;
    for (int k = 0; k < 7; ++k) summary += std::string(k ? ", " : "") + kind_name[k] + "=" + std::to_string(made[k]);
    Reporter::get().line("churn: created %u objects (%s)", kTotal, summary.c_str());

    // The device must still be healthy: one real compute round trip.
    set_stage("churn: health check");
    const uint32_t n = 4096;
    const std::vector<uint32_t> in = make_input(c.opt.seed, 4, n);
    Buf st = c.buffer(n * 4ull, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, Mem::Upload);
    std::memcpy(st.p, in.data(), n * 4ull);
    st.flush();
    const VkBufferUsageFlags du = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    Buf a = c.buffer(n * 4ull, du, Mem::Device), b = c.buffer(n * 4ull, du, Mem::Device);
    Buf rb = c.buffer(n * 4ull, VK_BUFFER_USAGE_TRANSFER_DST_BIT, Mem::Readback);
    auto pool = c.desc_pool(1, {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2}});
    VkDescriptorSet s = c.alloc_set(pool, xp.dsl);
    write_xform_set(c, s, a.b, 0, n * 4ull, b.b, 0, n * 4ull);
    VkCommandBuffer cb = c.alloc_cb(c.Q());
    c.begin(cb);
    VkBufferCopy cp{0, 0, n * 4ull};
    vk.CmdCopyBuffer(cb, st.b, a.b, 1, &cp);
    c.mem_barrier(cb);
    rec_xform(c, cb, xp, s, 3, n);
    c.mem_barrier(cb);
    vk.CmdCopyBuffer(cb, b.b, rb.b, 1, &cp);
    c.mem_barrier(cb);
    c.end(cb);
    c.submit_wait(cb, "churn health check");
    rb.invalidate();
    std::vector<uint32_t> exp(n);
    for (uint32_t i = 0; i < n; ++i) exp[i] = xform(in[i], i, 3);
    MismatchLog m;
    compare_words(m, "out", exp.data(), rb.u32(), n);
    expect_ok(m, "device health after churn");
}

// ---- hostmem ----------------------------------------------------------------------------------

namespace {

uint32_t pat_word_for(uint32_t frame, uint32_t idx) { return input_word(0x5eed, frame, idx); }

enum class HostMode { Coherent, NonCoherent, RemapPerFrame };

void hostmem_variant(Ctx& c, HostMode mode, MismatchLog& m) {
    const char* name = mode == HostMode::Coherent ? "coherent" : mode == HostMode::NonCoherent ? "non-coherent" : "map-per-frame";
    const uint32_t words = 262144;  // 1 MiB
    const VkDeviceSize bytes = words * 4ull;
    const uint32_t frames = std::max<uint32_t>(c.opt.frames, 4);
    wdbt::Rng rng(c.opt.seed * 31 + static_cast<uint64_t>(mode));
    Buf host = c.buffer(bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, mode == HostMode::NonCoherent ? Mem::HostNonCoh : Mem::HostCoherent);
    const VkBufferUsageFlags du = VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    Buf dev = c.buffer(bytes, du, Mem::Device);
    Buf back = c.buffer(bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, Mem::Readback);
    Reporter::get().line("hostmem[%s]: host buffer in %s, readback in %s, %u frames", name, c.describe_type(host.type).c_str(),
                         c.describe_type(back.type).c_str(), frames);
    std::vector<uint32_t> ref(words);
    for (uint32_t f = 0; f < frames; ++f) {
        if ((f & 7) == 0) set_stage("hostmem[%s]: frame %u / %u", name, f, frames);
        // CPU writes: frame 0 fills everything; some frames write nothing; others rewrite a few random ranges.
        // Idempotent: values depend only on (frame, index) so a repeated write stores the same bytes.
        struct Range {
            uint32_t first, count;
        };
        std::vector<Range> ranges;
        if (f == 0) ranges.push_back({0, words});
        else if (f % 7 != 3) {
            const uint32_t nr = 1 + static_cast<uint32_t>(rng.below(4));
            for (uint32_t i = 0; i < nr; ++i) {
                const uint32_t first = static_cast<uint32_t>(rng.below(words - 1));
                const uint32_t count = 1 + static_cast<uint32_t>(rng.below(std::min<uint64_t>(16384, words - first)));
                ranges.push_back({first, count});
            }
            if (f % 5 == 0 && !ranges.empty()) ranges.push_back(ranges.front());  // the very same range written twice
        }
        for (const Range& r : ranges) {
            uint32_t* dst = nullptr;
            VkDeviceSize map_off = 0;
            if (mode == HostMode::RemapPerFrame) {
                // Map exactly the dirty bytes (offset rounded down to the atom size), write, flush, unmap.
                const VkDeviceSize atom = c.props.limits.nonCoherentAtomSize;
                map_off = static_cast<VkDeviceSize>(r.first) * 4 / atom * atom;
                const VkDeviceSize end = std::min<VkDeviceSize>(align_up((static_cast<VkDeviceSize>(r.first) + r.count) * 4, atom), bytes);
                void* p = nullptr;
                if (host.p) {  // first use: drop the persistent mapping
                    vk.UnmapMemory(c.dev, host.m);
                    host.p = nullptr;
                }
                VKCHK(vk.MapMemory(c.dev, host.m, map_off, end - map_off, 0, &p));
                dst = static_cast<uint32_t*>(p) + (static_cast<VkDeviceSize>(r.first) - map_off / 4);
                for (uint32_t i = 0; i < r.count; ++i) dst[i] = ref[r.first + i] = pat_word_for(f, r.first + i);
                auto mr = sinit<VkMappedMemoryRange>(VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE);
                mr.memory = host.m;
                mr.offset = map_off;
                mr.size = end - map_off;
                if (!host.coherent()) VKCHK(vk.FlushMappedMemoryRanges(c.dev, 1, &mr));
                vk.UnmapMemory(c.dev, host.m);
            } else {
                dst = host.u32() + r.first;
                for (uint32_t i = 0; i < r.count; ++i) dst[i] = ref[r.first + i] = pat_word_for(f, r.first + i);
                host.flush(static_cast<VkDeviceSize>(r.first) * 4, static_cast<VkDeviceSize>(r.count) * 4);
            }
        }
        VkCommandBuffer cb = c.alloc_cb(c.Q());
        c.begin(cb);
        VkBufferCopy cp{0, 0, bytes};
        vk.CmdCopyBuffer(cb, host.b, dev.b, 1, &cp);
        c.mem_barrier(cb);
        vk.CmdCopyBuffer(cb, dev.b, back.b, 1, &cp);
        c.mem_barrier(cb);
        c.end(cb);
        c.submit_wait(cb, "hostmem copy");
        vk.FreeCommandBuffers(c.dev, c.Q().pool, 1, &cb);
        back.invalidate();
        compare_words(m, std::string("hostmem[") + name + "] frame " + std::to_string(f) + " word", ref.data(), back.u32(), words);
        if (!m.ok()) break;
    }
    // Leave host.p null for remap mode: the Buf destructor frees the memory (which unmaps it).
}

}  // namespace

void sc_hostmem(Ctx& c) {
    MismatchLog m;
    hostmem_variant(c, HostMode::Coherent, m);
    expect_ok(m, "hostmem coherent");
    try {
        hostmem_variant(c, HostMode::NonCoherent, m);
    } catch (const Skip& s) {
        Reporter::get().line("hostmem: non-coherent variant skipped: %s", s.what());
    }
    expect_ok(m, "hostmem non-coherent");
    hostmem_variant(c, HostMode::RemapPerFrame, m);
    expect_ok(m, "hostmem map-per-frame");
}

// ---- upload_readback --------------------------------------------------------------------------

// gpu_upload_state (ruling 60, REALAPPS U3): a compute dispatch writes a 16-byte buffer in upload-class memory (host visible and
// coherent, not cached: what the layer shadows) and the CPU reads it through its mapping after each fence wait, as
// computecullandlod reads its draw statistics. The shader (smoke_bufstate.comp) advances v[0] and v[1]; the CPU writes v[2] in
// between, which must survive. Explicit only.
void sc_gpu_upload_state(Ctx& c) {
    const uint32_t frames = std::max<uint32_t>(c.opt.frames, 4);
    VkDescriptorSetLayoutBinding b{};
    b.binding = 0;
    b.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    b.descriptorCount = 1;
    b.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    auto dsl = c.set_layout({b});
    auto pl = c.pipe_layout({dsl}, {});
    const Spv s = spv_bufstate_comp();
    auto sm = c.shader(s.data, s.bytes);
    auto pipe = c.compute_pipe(sm, pl);
    Buf st = c.buffer(16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, Mem::Upload);
    Reporter::get().line("gpu_upload_state: state buffer in %s (flags=0x%x)", c.describe_type(st.type).c_str(), static_cast<unsigned>(st.flags));
    auto pool = c.desc_pool(1, {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}});
    VkDescriptorSet set = c.alloc_set(pool, dsl);
    {
        const VkDescriptorBufferInfo bi{st.b, 0, 16};
        auto w = sinit<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
        w.dstSet = set;
        w.dstBinding = 0;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        w.pBufferInfo = &bi;
        vk.UpdateDescriptorSets(c.dev, 1, &w, 0, nullptr);
    }
    uint32_t* p = st.u32();
    p[0] = 0, p[1] = 0, p[2] = 7, p[3] = 0;
    st.flush();
    MismatchLog m;
    uint32_t h = 0;
    for (uint32_t k = 0; k < frames; ++k) {
        set_stage("gpu_upload_state: step %u / %u", k, frames);
        VkCommandBuffer cb = c.alloc_cb(c.Q());
        c.begin(cb);
        vk.CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
        vk.CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &set, 0, nullptr);
        vk.CmdDispatch(cb, 1, 1, 1);
        auto mb = sinit<VkMemoryBarrier>(VK_STRUCTURE_TYPE_MEMORY_BARRIER);
        mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        vk.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
        c.end(cb);
        c.submit_wait(cb, "gpu_upload_state step");
        vk.FreeCommandBuffers(c.dev, c.Q().pool, 1, &cb);
        st.invalidate();
        h = h * 5u + 3u;
        const std::string f = "step " + std::to_string(k);
        m.check(f + " v[0] (GPU)", k + 1, p[0]);
        m.check(f + " v[1] (GPU)", h, p[1]);
        m.check(f + " v[2] (CPU)", 7 + k, p[2]);
        p[2] = 7 + k + 1;  // the CPU's own word, between two GPU steps
        st.flush();
    }
    Reporter::get().line("gpu_upload_state: %u steps, v[0]=%u v[1]=0x%08x v[2]=%u", frames, p[0], p[1], p[2]);
    expect_ok(m, "gpu_upload_state");
}

// ---- review F3: upload_storage_ro / upload_partial ----------------------------------------------------------------------------

namespace {

VkDevice c_dev_for_write = VK_NULL_HANDLE;  // write_storage's device (set by the scenario before use)

// WDB_SMOKE_UPLOAD_MB: the size of the scenarios' upload allocation in MiB (default 24, 1..1024).
VkDeviceSize upload_mb() {
    const char* e = std::getenv("WDB_SMOKE_UPLOAD_MB");
    long v = e && *e ? std::strtol(e, nullptr, 10) : 24;
    if (v < 1) v = 1;
    if (v > 1024) v = 1024;
    return static_cast<VkDeviceSize>(v);
}

// A second thread that writes the CPU's constants of frame k into the shadow when asked (the way a game's worker threads fill
// upload memory while the render thread waits and submits). run(k) returns once the words are written.
class ConstWriter {
public:
    ConstWriter(uint32_t* base, uint32_t slot_words, uint32_t n) : base_(base), slot_(slot_words), n_(n), t_([this] { loop(); }) {}
    ~ConstWriter() {
        stop_.store(true, std::memory_order_release);
        t_.join();
    }
    void run(uint32_t k) {
        want_.store(k + 1, std::memory_order_release);
        while (done_.load(std::memory_order_acquire) != k + 1) std::this_thread::yield();
    }
    static uint32_t value(uint32_t k, uint32_t i) { return k * 1000u + i + 1u; }
    uint32_t slot_of(uint32_t k) const { return (k % 3u) * slot_; }

private:
    void loop() {
        uint32_t seen = 0;
        while (!stop_.load(std::memory_order_acquire)) {
            const uint32_t w = want_.load(std::memory_order_acquire);
            if (w == seen) {
                std::this_thread::yield();
                continue;
            }
            const uint32_t k = w - 1;
            uint32_t* d = base_ + slot_of(k);
            for (uint32_t i = 0; i < n_; ++i) d[i] = value(k, i);
            seen = w;
            done_.store(w, std::memory_order_release);
        }
    }
    uint32_t* base_;
    uint32_t slot_, n_;
    std::atomic<uint32_t> want_{0}, done_{0};
    std::atomic<bool> stop_{false};
    std::thread t_;
};

struct FrameTimes {
    std::vector<uint64_t> us;
    void line(const char* scen, VkDeviceSize mb) const {
        if (us.empty()) return;
        std::vector<uint64_t> v = us;
        std::sort(v.begin(), v.end());
        uint64_t sum = 0;
        for (uint64_t x : v) sum += x;
        Reporter::get().line("%s: mb=%llu frames=%zu frame_us_avg=%llu frame_us_p50=%llu frame_us_max=%llu", scen, static_cast<unsigned long long>(mb), v.size(),
                             static_cast<unsigned long long>(sum / v.size()), static_cast<unsigned long long>(v[v.size() / 2]),
                             static_cast<unsigned long long>(v.back()));
    }
};

uint64_t now_us() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

void write_storage(VkDescriptorSet set, uint32_t binding, VkBuffer b, VkDeviceSize off, VkDeviceSize range) {
    const VkDescriptorBufferInfo bi{b, off, range};
    auto w = sinit<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
    w.dstSet = set;
    w.dstBinding = binding;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    w.pBufferInfo = &bi;
    vk.UpdateDescriptorSets(c_dev_for_write, 1, &w, 0, nullptr);
}

}  // namespace

// upload_storage_ro (review F3, the Cyberpunk 2077 shape): a large upload-class allocation (WDB_SMOKE_UPLOAD_MB, default 24 MiB) bound
// whole as a storage buffer through a pipeline that only reads it (and writes a small device-local buffer through another binding).
// The descriptor is written before the pipeline exists, so the binding's writability is unknown when the descriptor is written (as
// for vkd3d-proton's heaps). A second thread writes the frame's constants into the allocation every frame; each frame has two
// submits, a timeline semaphore between them, and five host completion points (a semaphore wait, a counter poll, two fence waits and
// a fence status). Prints the frame times; the layer must merge nothing (MIRROR_GPU_WRITTEN merges=0). Explicit only.
void sc_upload_storage_ro(Ctx& c) {
    const uint32_t frames = std::max<uint32_t>(c.opt.frames, 4);
    const VkDeviceSize mb = upload_mb(), size = mb << 20;
    constexpr uint32_t kSlotWords = 1024, kN = 16;
    VkDescriptorSetLayoutBinding b[2]{};
    for (uint32_t i = 0; i < 2; ++i) {
        b[i].binding = i;
        b[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        b[i].descriptorCount = 1;
        b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    auto dsl = c.set_layout({b[0], b[1]});
    auto pl = c.pipe_layout({dsl}, {VkPushConstantRange{VK_SHADER_STAGE_COMPUTE_BIT, 0, 8}});
    Buf up = c.buffer(size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, Mem::Upload);
    Buf out = c.buffer(256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, Mem::Device);
    Reporter::get().line("upload_storage_ro: %llu MiB upload buffer in %s (flags=0x%x); result buffer in %s (flags=0x%x)", static_cast<unsigned long long>(mb),
                         c.describe_type(up.type).c_str(), static_cast<unsigned>(up.flags), c.describe_type(out.type).c_str(), static_cast<unsigned>(out.flags));
    auto pool = c.desc_pool(1, {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2}});
    VkDescriptorSet set = c.alloc_set(pool, dsl);
    c_dev_for_write = c.dev;
    write_storage(set, 0, up.b, 0, VK_WHOLE_SIZE);  // before the pipeline: the binding's writability is not known yet
    write_storage(set, 1, out.b, 0, 256);
    const Spv sv = spv_upro_comp();
    auto sm = c.shader(sv.data, sv.bytes);
    auto pipe = c.compute_pipe(sm, pl);
    uint32_t* p = up.u32();
    std::memset(p, 0, 3 * kSlotWords * 4);
    up.flush();
    const bool tl = c.caps.timeline;
    auto tsem = c.semaphore(tl, 0);
    auto fa = c.fence(), fb = c.fence();
    VkCommandBuffer cba = c.alloc_cb(c.Q()), cbb = c.alloc_cb(c.Q());
    ConstWriter cw(p, kSlotWords, kN);
    FrameTimes ft;
    for (uint32_t k = 0; k < frames; ++k) {
        set_stage("upload_storage_ro: frame %u / %u", k, frames);
        const uint64_t t0 = now_us();
        cw.run(k);  // the frame's constants, from the other thread
        up.flush();
        const uint32_t pc[2] = {cw.slot_of(k), kN};
        c.begin(cba);
        vk.CmdBindPipeline(cba, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
        vk.CmdBindDescriptorSets(cba, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &set, 0, nullptr);
        vk.CmdPushConstants(cba, pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 8, pc);
        vk.CmdDispatch(cba, 1, 1, 1);
        c.end(cba);
        c.begin(cbb);
        c.mem_barrier(cbb);
        c.end(cbb);
        const uint64_t v1 = 2ull * k + 1, v2 = 2ull * k + 2;
        auto tsi = sinit<VkTimelineSemaphoreSubmitInfo>(VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO);
        auto si = sinit<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cba;
        VkSemaphore sem = tsem;
        si.signalSemaphoreCount = 1;
        si.pSignalSemaphores = &sem;
        if (tl) {
            tsi.signalSemaphoreValueCount = 1;
            tsi.pSignalSemaphoreValues = &v1;
            si.pNext = &tsi;
        }
        c.submit(c.Q(), si, fa);
        auto tsi2 = sinit<VkTimelineSemaphoreSubmitInfo>(VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO);
        auto si2 = sinit<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
        const VkPipelineStageFlags ws = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        si2.commandBufferCount = 1;
        si2.pCommandBuffers = &cbb;
        si2.waitSemaphoreCount = 1;
        si2.pWaitSemaphores = &sem;
        si2.pWaitDstStageMask = &ws;
        if (tl) {
            si2.signalSemaphoreCount = 1;
            si2.pSignalSemaphores = &sem;
            tsi2.waitSemaphoreValueCount = 1;
            tsi2.pWaitSemaphoreValues = &v1;
            tsi2.signalSemaphoreValueCount = 1;
            tsi2.pSignalSemaphoreValues = &v2;
            si2.pNext = &tsi2;
        }
        c.submit(c.Q(), si2, fb);
        if (tl) {
            c.wait_timeline(sem, v1, "upload_storage_ro first submit");
            uint64_t cv = 0;
            VKCHK(vk.GetSemaphoreCounterValue(c.dev, sem, &cv));
        }
        VkFence f1 = fa, f2 = fb;
        c.wait_fence(f1, "upload_storage_ro fence a");
        (void)vk.GetFenceStatus(c.dev, f1);
        c.wait_fence(f2, "upload_storage_ro fence b");
        VkFence both[2] = {f1, f2};
        VKCHK(vk.ResetFences(c.dev, 2, both));
        ft.us.push_back(now_us() - t0);
    }
    ft.line("upload_storage_ro", mb);
}

// upload_partial (review F3): a dispatch really writes a small range of a large upload-class allocation (smoke_bufstate.comp
// through a 16-byte descriptor in the middle of it) and the CPU reads it back after every frame's fence wait, while a second thread
// writes the frame's constants into other ranges of the same allocation, which a transfer then copies to a readback buffer: the
// GPU's words and the CPU's words must both be right in every frame. The CPU also writes a word of its own inside the
// descriptor's range (v[2]), which must survive the merge. Explicit only.
void sc_upload_partial(Ctx& c) {
    const uint32_t frames = std::max<uint32_t>(c.opt.frames, 4);
    const VkDeviceSize mb = upload_mb(), size = mb << 20;
    constexpr uint32_t kSlotWords = 1024, kN = 16;
    const VkDeviceSize soff = (size / 2) & ~VkDeviceSize{255};  // minStorageBufferOffsetAlignment is at most 256
    VkDescriptorSetLayoutBinding b{};
    b.binding = 0;
    b.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    b.descriptorCount = 1;
    b.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    auto dsl = c.set_layout({b});
    auto pl = c.pipe_layout({dsl}, {});
    Buf up = c.buffer(size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, Mem::Upload);
    Buf rb = c.buffer(4096, VK_BUFFER_USAGE_TRANSFER_DST_BIT, Mem::Readback);
    Reporter::get().line("upload_partial: %llu MiB upload buffer in %s (flags=0x%x), state at byte %llu; readback buffer in %s (flags=0x%x)",
                         static_cast<unsigned long long>(mb), c.describe_type(up.type).c_str(), static_cast<unsigned>(up.flags),
                         static_cast<unsigned long long>(soff), c.describe_type(rb.type).c_str(), static_cast<unsigned>(rb.flags));
    auto pool = c.desc_pool(1, {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}});
    VkDescriptorSet set = c.alloc_set(pool, dsl);
    c_dev_for_write = c.dev;
    write_storage(set, 0, up.b, soff, 16);  // before the pipeline, as upload_storage_ro
    const Spv sv = spv_bufstate_comp();
    auto sm = c.shader(sv.data, sv.bytes);
    auto pipe = c.compute_pipe(sm, pl);
    uint32_t* p = up.u32();
    uint32_t* st = p + soff / 4;
    std::memset(p, 0, 3 * kSlotWords * 4);
    st[0] = 0, st[1] = 0, st[2] = 7, st[3] = 0;
    up.flush();
    const bool tl = c.caps.timeline;
    auto tsem = c.semaphore(tl, 0);
    auto fa = c.fence();
    VkCommandBuffer cb = c.alloc_cb(c.Q());
    ConstWriter cw(p, kSlotWords, kN);
    MismatchLog m;
    FrameTimes ft;
    uint32_t h = 0;
    for (uint32_t k = 0; k < frames; ++k) {
        set_stage("upload_partial: frame %u / %u", k, frames);
        const uint64_t t0 = now_us();
        cw.run(k);
        up.flush();
        c.begin(cb);
        vk.CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
        vk.CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &set, 0, nullptr);
        vk.CmdDispatch(cb, 1, 1, 1);
        const VkBufferCopy rg{VkDeviceSize{cw.slot_of(k)} * 4, 0, kN * 4};
        vk.CmdCopyBuffer(cb, up.b, rb.b, 1, &rg);
        auto mb2 = sinit<VkMemoryBarrier>(VK_STRUCTURE_TYPE_MEMORY_BARRIER);
        mb2.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
        mb2.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        vk.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb2, 0, nullptr, 0,
                              nullptr);
        c.end(cb);
        const uint64_t v1 = k + 1ull;
        auto tsi = sinit<VkTimelineSemaphoreSubmitInfo>(VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO);
        auto si = sinit<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
        VkSemaphore sem = tsem;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cb;
        if (tl) {
            si.signalSemaphoreCount = 1;
            si.pSignalSemaphores = &sem;
            tsi.signalSemaphoreValueCount = 1;
            tsi.pSignalSemaphoreValues = &v1;
            si.pNext = &tsi;
        }
        c.submit(c.Q(), si, fa);
        // even frames learn completion from the timeline, odd ones from the fence
        if (tl && (k & 1u) == 0) c.wait_timeline(sem, v1, "upload_partial timeline");
        else c.wait_fence(fa, "upload_partial fence");
        if (tl && (k & 1u) == 0) c.wait_fence(fa, "upload_partial fence");
        VkFence f = fa;
        VKCHK(vk.ResetFences(c.dev, 1, &f));
        up.invalidate();
        rb.invalidate();
        h = h * 5u + 3u;
        const std::string fr = "frame " + std::to_string(k);
        m.check(fr + " v[0] (GPU)", k + 1, st[0]);
        m.check(fr + " v[1] (GPU)", h, st[1]);
        m.check(fr + " v[2] (CPU)", 7 + k, st[2]);
        for (uint32_t i = 0; i < kN; ++i) m.check(fr + " constant " + std::to_string(i) + " (CPU, copied by the GPU)", ConstWriter::value(k, i), rb.u32()[i]);
        st[2] = 7 + k + 1;  // the CPU's own word inside the descriptor's range
        up.flush();
        ft.us.push_back(now_us() - t0);
    }
    Reporter::get().line("upload_partial: %u frames, v[0]=%u v[1]=0x%08x v[2]=%u", frames, st[0], st[1], st[2]);
    ft.line("upload_partial", mb);
    expect_ok(m, "upload_partial");
}

void sc_upload_readback(Ctx& c) {
    constexpr uint32_t K = 3;  // frames in flight
    const uint32_t words = 16384;
    const VkDeviceSize sb = words * 4ull;
    const uint32_t frames = std::max<uint32_t>(c.opt.frames, 2 * K);
    XformPipe xp = make_xform(c);
    Buf upload = c.buffer(sb * K, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, Mem::Upload);  // the "upload heap", persistently mapped
    Buf readback = c.buffer(sb * K, VK_BUFFER_USAGE_TRANSFER_DST_BIT, Mem::Readback);
    Reporter::get().line("upload_readback: upload heap in %s, readback heap in %s", c.describe_type(upload.type).c_str(),
                         c.describe_type(readback.type).c_str());
    const VkBufferUsageFlags du = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    std::vector<Buf> in_dev, out_dev;
    for (uint32_t k = 0; k < K; ++k) {
        in_dev.push_back(c.buffer(sb, du, Mem::Device));
        out_dev.push_back(c.buffer(sb, du, Mem::Device));
    }
    auto pool = c.desc_pool(K, {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2 * K}});
    VkDescriptorSet sets[K];
    std::vector<Res<VkFence>> fences;
    for (uint32_t k = 0; k < K; ++k) {
        sets[k] = c.alloc_set(pool, xp.dsl);
        write_xform_set(c, sets[k], in_dev[k].b, 0, sb, out_dev[k].b, 0, sb);
        fences.push_back(c.fence(false));
    }
    bool inflight[K] = {};
    MismatchLog m;
    auto kf = [](uint32_t f) { return 3 + f % 5; };
    auto verify = [&](uint32_t slot, uint32_t f) {
        readback.invalidate(sb * slot, sb);
        std::vector<uint32_t> exp(words);
        for (uint32_t i = 0; i < words; ++i) exp[i] = xform(input_word(c.opt.seed, 200 + f % 7, i + f), i, kf(f));
        compare_words(m, "frame " + std::to_string(f) + " readback", exp.data(), readback.u32() + slot * words, words);
    };
    uint32_t frame_in_slot[K] = {};
    for (uint32_t f = 0; f < frames + K; ++f) {
        const uint32_t slot = f % K;
        if (f % 4 == 0) set_stage("upload_readback: frame %u / %u", f, frames);
        if (inflight[slot]) {  // the slot's previous frame: wait for its fence, then the host reads the readback heap
            c.wait_fence(fences[slot], "upload_readback frame");
            VKCHK(vk.ResetFences(c.dev, 1, fences[slot].ptr()));
            inflight[slot] = false;
            verify(slot, frame_in_slot[slot]);
            expect_ok(m, "upload/readback");
        }
        if (f >= frames) continue;  // draining
        uint32_t* dst = upload.u32() + slot * words;
        for (uint32_t i = 0; i < words; ++i) dst[i] = input_word(c.opt.seed, 200 + f % 7, i + f);
        upload.flush(sb * slot, sb);
        VkCommandBuffer cb = c.alloc_cb(c.Q());
        c.begin(cb);
        VkBufferCopy up{sb * slot, 0, sb}, down{0, sb * slot, sb};
        vk.CmdCopyBuffer(cb, upload.b, in_dev[slot].b, 1, &up);
        c.mem_barrier(cb);
        rec_xform(c, cb, xp, sets[slot], kf(f), words);
        c.mem_barrier(cb);
        vk.CmdCopyBuffer(cb, out_dev[slot].b, readback.b, 1, &down);
        c.mem_barrier(cb);
        c.end(cb);
        c.submit_cb(c.Q(), cb, fences[slot]);
        inflight[slot] = true;
        frame_in_slot[slot] = f;
    }
    expect_ok(m, "upload/readback");
}

}  // namespace smoke
