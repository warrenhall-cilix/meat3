// Record-cost benchmark: what the layer itself costs the CPU per recorded command and per synthetic frame.
//
// It calls the generated mirror_vkCmd* entry points against the unit tests' fake devices (tests/unit/mirror_stubs.cpp:
// null dispatch tables, no driver) and compares five modes:
//   pass      the fake A table called directly (what the application would pay without the layer's recording work)
//   mirror    mirror_vkCmd*, B live: unwrap, rebuild arguments in the arena, gate, record on A and on B
//   absent    mirror_vkCmd*, the command buffer has no B (CbState::b_active false): the B-side gate drops each command
//   degraded  mirror_vkCmd*, B degraded after the command buffer began (g_b_degraded set, b_in_use false)
//   xfer      mirror, and the xfer variant is recorded too (AFR exec=owner, Stage 2b P3): an xfer-class command outside a
//             render scope is recorded a second time on each device, into that device's variant (four command buffers)
//   recon     mirror with the dependency recon on (WDB_AFR_REPORT, Stage 2b P5): the command buffer has an access log, so A's
//             pass also runs the generated dep::rec_* hooks (the real dep_record.cpp) and the 1-in-64 command clock; recon minus
//             mirror is the recon's own record cost per command
// plus micro-measurements of the building blocks the generated code is made of (cost of each piece, so the per-command
// figures can be explained), the arena bytes each command rebuilds for B, and the synthetic frame recorded on several
// threads at once, each into its own command buffer found through the real command-buffer map (cbmap.h).
//
// Depends only on the generated entry points, runtime.h's inline helpers and the stubs' test globals. What it leaves out
// (hand-written recording code in cmdbuf.cpp, vkBegin/EndCommandBuffer, submit) is not measured;
// docs/stage2b/background/record-cost.md says what that means for the figures.
//
// Built by CMake only with -DWDB_BUILD_BENCH=ON; not part of the default build or ctest. Run: wdb_record_bench --help.
#pragma GCC diagnostic ignored "-Wunused-parameter"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "frame_mix.h"
#include "generated/mirror_cmds.h"
#include "generated/mirror_unwrap.h"
#include "layer/mirror/cbmap.h"
#include "layer/mirror/dep_track.h"

namespace wdb::mirror::test {
extern MirrorDevice g_md;
extern VkuDeviceDispatchTable g_tab[2];
extern CbState g_cb;
extern bool g_b_out_of_use;
extern VkCommandBuffer g_xfer_cb[2];
extern CbState* (*g_cb_hook)(VkCommandBuffer);
extern VkCommandBuffer (*g_xfer_hook)(CbState*, uint32_t);
}  // namespace wdb::mirror::test

using namespace wdb::mirror;
using namespace wdb::bench;

namespace {

using Clock = std::chrono::steady_clock;

VkDevice const kDevA = reinterpret_cast<VkDevice>(static_cast<uintptr_t>(0x1000));
VkDevice const kDevB = reinterpret_cast<VkDevice>(static_cast<uintptr_t>(0x2000));

// ---- fake driver: one noinline function per command, one counter write each ----------------------------------------
// A fake VkCommandBuffer points at its own cache line, which the fake driver writes: threads recording at once share
// nothing through the fakes. A recorder is one application command buffer: A's and B's, and their xfer variants.
struct alignas(64) Sink {
    uint64_t n;
    uint32_t dev;
};
struct Recorder {
    Sink sink[4];  // A, B, A's xfer variant, B's xfer variant
    CbState st;
    VkCommandBuffer cb(unsigned i) { return reinterpret_cast<VkCommandBuffer>(&sink[i]); }
    Recorder() {
        for (unsigned i = 0; i < 4; ++i) sink[i] = Sink{0, i & 1u};
        st = CbState{};
    }
};
Recorder g_rec;  // the single-thread sections' command buffer (test::g_cb is its state)
size_t g_probe_live[2] = {0, 0};  // arena bytes live at the moment each device's function ran (probe mode)
bool g_probe = false;

inline void touch(VkCommandBuffer cb, uint64_t v) {
    Sink* s = reinterpret_cast<Sink*>(cb);
    s->n = s->n + v;
    if (g_probe) g_probe_live[s->dev] = thread_arena().live();
}
#define FAKE(name, params, body) \
    __attribute__((noinline)) VKAPI_ATTR void VKAPI_CALL fake_##name params { touch(cb, 1); body }
FAKE(draw, (VkCommandBuffer cb, uint32_t, uint32_t, uint32_t, uint32_t), )
FAKE(draw_indexed, (VkCommandBuffer cb, uint32_t, uint32_t, uint32_t, int32_t, uint32_t), )
FAKE(bind_sets, (VkCommandBuffer cb, VkPipelineBindPoint, VkPipelineLayout, uint32_t, uint32_t, const VkDescriptorSet*, uint32_t, const uint32_t*), )
FAKE(push_constants, (VkCommandBuffer cb, VkPipelineLayout, VkShaderStageFlags, uint32_t, uint32_t, const void*), )
FAKE(bind_pipeline, (VkCommandBuffer cb, VkPipelineBindPoint, VkPipeline), )
FAKE(bind_vb, (VkCommandBuffer cb, uint32_t, uint32_t, const VkBuffer*, const VkDeviceSize*), )
FAKE(bind_ib, (VkCommandBuffer cb, VkBuffer, VkDeviceSize, VkIndexType), )
FAKE(set_viewport, (VkCommandBuffer cb, uint32_t, uint32_t, const VkViewport*), )
FAKE(set_scissor, (VkCommandBuffer cb, uint32_t, uint32_t, const VkRect2D*), )
FAKE(begin_rendering, (VkCommandBuffer cb, const VkRenderingInfo*), )
FAKE(end_rendering, (VkCommandBuffer cb), )
FAKE(barrier2, (VkCommandBuffer cb, const VkDependencyInfo*), )
FAKE(copy_buffer, (VkCommandBuffer cb, VkBuffer, VkBuffer, uint32_t, const VkBufferCopy*), )
FAKE(copy_image, (VkCommandBuffer cb, VkImage, VkImageLayout, VkImage, VkImageLayout, uint32_t, const VkImageCopy*), )
FAKE(clear_color, (VkCommandBuffer cb, VkImage, VkImageLayout, const VkClearColorValue*, uint32_t, const VkImageSubresourceRange*), )
FAKE(dispatch, (VkCommandBuffer cb, uint32_t, uint32_t, uint32_t), )
#undef FAKE

// ---- the objects the commands name ------------------------------------------------------------------------------------
template <class H>
uint64_t bits(H h) {
    return handle_bits(h);
}

struct World {
    static constexpr unsigned kPipes = 64, kLayouts = 16, kSets = 256, kBufs = 128, kImgs = 128, kViews = 64, kBarrierVariants = 16;
    std::vector<Wrapped*> all;
    std::array<VkPipeline, kPipes> pipe;
    std::array<VkPipelineLayout, kLayouts> layout;
    std::array<VkDescriptorSet, kSets> set;
    std::array<VkBuffer, kBufs> buf;
    std::array<VkImage, kImgs> img;
    std::array<VkImageView, kViews> view;
    std::array<VkRenderingAttachmentInfo, kColorAttachments> color;
    VkRenderingAttachmentInfo depth;
    VkRenderingInfo rendering;
    std::array<std::array<VkImageMemoryBarrier2, kBarrierImages>, kBarrierVariants> img_barrier;
    VkMemoryBarrier2 mem_barrier;
    std::array<VkDependencyInfo, kBarrierVariants> dep;
    VkViewport viewport;
    VkRect2D scissor;
    VkBufferCopy buf_copy;
    VkImageCopy img_copy;
    VkClearColorValue clear_value;
    VkImageSubresourceRange range;
    std::array<VkBuffer, 2> vbs;
    std::array<VkDeviceSize, 2> vb_offsets;
    alignas(16) unsigned char push[256];
    uint64_t next = 0x10000;

    template <class H>
    H make(uint8_t mask = kMaskBoth) {
        const uint64_t a = next += 16;
        H h = new_wrapped<H>(a, a + 0x1000000, mask);
        all.push_back(as_wrapped(h));
        return h;
    }
    explicit World(uint8_t mask = kMaskBoth) {
        for (auto& x : pipe) x = make<VkPipeline>(mask);
        for (auto& x : layout) x = make<VkPipelineLayout>(mask);
        for (auto& x : set) x = make<VkDescriptorSet>(mask);
        for (auto& x : buf) x = make<VkBuffer>(mask);
        for (auto& x : img) x = make<VkImage>(mask);
        for (auto& x : view) x = make<VkImageView>(mask);
        for (unsigned i = 0; i < kColorAttachments; ++i) {
            color[i] = VkRenderingAttachmentInfo{};
            color[i].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
            color[i].imageView = view[i];
            color[i].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            color[i].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            color[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        }
        depth = color[0];
        depth.imageView = view[kColorAttachments];
        depth.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        rendering = VkRenderingInfo{};
        rendering.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
        rendering.renderArea = {{0, 0}, {2560, 1440}};
        rendering.layerCount = 1;
        rendering.colorAttachmentCount = kColorAttachments;
        rendering.pColorAttachments = color.data();
        rendering.pDepthAttachment = &depth;
        mem_barrier = VkMemoryBarrier2{};
        mem_barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2;
        mem_barrier.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        mem_barrier.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        for (unsigned v = 0; v < kBarrierVariants; ++v) {
            for (unsigned i = 0; i < kBarrierImages; ++i) {
                VkImageMemoryBarrier2& b = img_barrier[v][i];
                b = VkImageMemoryBarrier2{};
                b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
                b.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
                b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
                b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
                b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
                b.image = img[(v * kBarrierImages + i) % kImgs];
                b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            }
            dep[v] = VkDependencyInfo{};
            dep[v].sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
            dep[v].memoryBarrierCount = kBarrierMemory;
            dep[v].pMemoryBarriers = &mem_barrier;
            dep[v].imageMemoryBarrierCount = kBarrierImages;
            dep[v].pImageMemoryBarriers = img_barrier[v].data();
        }
        viewport = {0, 0, 2560, 1440, 0, 1};
        scissor = {{0, 0}, {2560, 1440}};
        buf_copy = {0, 0, 4096};
        img_copy = VkImageCopy{};
        img_copy.srcSubresource = img_copy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        img_copy.extent = {256, 256, 1};
        clear_value = VkClearColorValue{};
        range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vbs = {buf[0], buf[1]};
        vb_offsets = {0, 0};
        std::memset(push, 0x5a, sizeof push);
    }
    ~World() {
        for (Wrapped* w : all) release_wrapped(w);
    }
    World(const World&) = delete;
    World& operator=(const World&) = delete;
};

// ---- modes --------------------------------------------------------------------------------------------------------
enum class Mode : uint8_t { Pass, Mirror, Absent, Degraded, Xfer, Recon, kCount };
constexpr unsigned kModeCount = static_cast<unsigned>(Mode::kCount);
constexpr const char* kModeNames[kModeCount] = {"pass", "mirror", "absent", "degraded", "xfer", "recon"};
// The recon mode's access log (one recording per batch / frame; capacity kept across them, as the layer keeps it per command buffer).
dep::DepLog g_dep_log;

void install_fakes() {
    for (uint32_t i = 0; i < 2; ++i) {
        VkuDeviceDispatchTable& t = test::g_tab[i];
        t = VkuDeviceDispatchTable{};
        t.CmdDraw = fake_draw;
        t.CmdDrawIndexed = fake_draw_indexed;
        t.CmdBindDescriptorSets = fake_bind_sets;
        t.CmdPushConstants = fake_push_constants;
        t.CmdBindPipeline = fake_bind_pipeline;
        t.CmdBindVertexBuffers = fake_bind_vb;
        t.CmdBindIndexBuffer = fake_bind_ib;
        t.CmdSetViewport = fake_set_viewport;
        t.CmdSetScissor = fake_set_scissor;
        t.CmdBeginRendering = fake_begin_rendering;
        t.CmdEndRendering = fake_end_rendering;
        t.CmdPipelineBarrier2 = fake_barrier2;
        t.CmdCopyBuffer = fake_copy_buffer;
        t.CmdCopyImage = fake_copy_image;
        t.CmdClearColorImage = fake_clear_color;
        t.CmdDispatch = fake_dispatch;
        test::g_md.tab[i] = &t;
    }
    test::g_md.dev[0] = kDevA;
    test::g_md.dev[1] = kDevB;
}

// Per-batch reset of a command buffer's state to what a freshly begun command buffer looks like in `m`.
void arm_state(CbState& st, Recorder& r, Mode m) {
    st = CbState{};
    st.dev = &test::g_md;
    st.cb[0] = r.cb(0);
    st.cb[1] = r.cb(1);
    st.b_active = (m != Mode::Absent);
    if (m == Mode::Xfer) {  // as hw_vkBeginCommandBuffer under exec=owner: both variants wanted
        st.xrec = 1;
        st.xs[0] = st.xs[1] = afr::kXRec;
    }
}
void arm(Mode m) {
    arm_state(test::g_cb, g_rec, m);
    test::g_xfer_cb[0] = g_rec.cb(2);
    test::g_xfer_cb[1] = g_rec.cb(3);
    test::g_b_out_of_use = (m == Mode::Degraded);
    g_b_degraded.store(m == Mode::Degraded);
    if (m == Mode::Recon) {  // what dep::log_begin does at vkBeginCommandBuffer
        g_dep_log.begin(false, false);
        test::g_cb.dep = &g_dep_log;
    }
}
void disarm() {
    g_b_degraded.store(false);
    test::g_b_out_of_use = false;
}

// One recorded command. `i` rotates the handles / argument variants so consecutive commands do not hit one cache line.
struct Op {
    Cmd cmd;
    uint32_t i;
};

// Issues one command either through the generated entry point (Layer) or straight into the fake A table (pass).
template <bool Layer>
inline void issue(const World& w, const VkuDeviceDispatchTable& a, VkCommandBuffer cb, Op op) {
    const uint32_t i = op.i;
#define ISSUE(vkname, member, ...) \
    do {                           \
        if constexpr (Layer) mirror_##vkname(cb, __VA_ARGS__); \
        else a.member(cb, __VA_ARGS__); \
    } while (0)
    switch (op.cmd) {
        case Cmd::Draw:
            ISSUE(vkCmdDraw, CmdDraw, 3, 1, 0, i & 7);
            break;
        case Cmd::DrawIndexed:
            ISSUE(vkCmdDrawIndexed, CmdDrawIndexed, 36, 1, i & 63, 0, i & 7);
            break;
        case Cmd::BindDescriptorSets: {
            VkDescriptorSet s[kDescriptorSetsPerBind];
            for (unsigned k = 0; k < kDescriptorSetsPerBind; ++k) s[k] = w.set[(i * 3 + k) % World::kSets];
            ISSUE(vkCmdBindDescriptorSets, CmdBindDescriptorSets, VK_PIPELINE_BIND_POINT_GRAPHICS, w.layout[i % World::kLayouts], 0,
                  kDescriptorSetsPerBind, s, 0, nullptr);
            break;
        }
        case Cmd::PushConstants:
            ISSUE(vkCmdPushConstants, CmdPushConstants, w.layout[i % World::kLayouts], VK_SHADER_STAGE_ALL, 0, kPushConstantBytes, w.push);
            break;
        case Cmd::BindPipeline:
            ISSUE(vkCmdBindPipeline, CmdBindPipeline, VK_PIPELINE_BIND_POINT_GRAPHICS, w.pipe[i % World::kPipes]);
            break;
        case Cmd::BindVertexBuffers:
            ISSUE(vkCmdBindVertexBuffers, CmdBindVertexBuffers, 0, 2, w.vbs.data(), w.vb_offsets.data());
            break;
        case Cmd::BindIndexBuffer:
            ISSUE(vkCmdBindIndexBuffer, CmdBindIndexBuffer, w.buf[i % World::kBufs], 0, VK_INDEX_TYPE_UINT16);
            break;
        case Cmd::SetViewport:
            ISSUE(vkCmdSetViewport, CmdSetViewport, 0, 1, &w.viewport);
            break;
        case Cmd::SetScissor:
            ISSUE(vkCmdSetScissor, CmdSetScissor, 0, 1, &w.scissor);
            break;
        case Cmd::BeginRendering:
            if constexpr (Layer) mirror_vkCmdBeginRendering(cb, &w.rendering);
            else a.CmdBeginRendering(cb, &w.rendering);
            break;
        case Cmd::EndRendering:
            if constexpr (Layer) mirror_vkCmdEndRendering(cb);
            else a.CmdEndRendering(cb);
            break;
        case Cmd::PipelineBarrier2:
            if constexpr (Layer) mirror_vkCmdPipelineBarrier2(cb, &w.dep[i % World::kBarrierVariants]);
            else a.CmdPipelineBarrier2(cb, &w.dep[i % World::kBarrierVariants]);
            break;
        case Cmd::CopyBuffer:
            ISSUE(vkCmdCopyBuffer, CmdCopyBuffer, w.buf[i % World::kBufs], w.buf[(i + 1) % World::kBufs], 1, &w.buf_copy);
            break;
        case Cmd::CopyImage:
            ISSUE(vkCmdCopyImage, CmdCopyImage, w.img[i % World::kImgs], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, w.img[(i + 1) % World::kImgs],
                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &w.img_copy);
            break;
        case Cmd::ClearColorImage:
            ISSUE(vkCmdClearColorImage, CmdClearColorImage, w.img[i % World::kImgs], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &w.clear_value, 1, &w.range);
            break;
        case Cmd::Dispatch:
            ISSUE(vkCmdDispatch, CmdDispatch, 64, 1, 1);
            break;
        case Cmd::kCount:
            break;
    }
#undef ISSUE
}

void run_ops(const World& w, const std::vector<Op>& ops, Mode m, VkCommandBuffer cb) {
    const VkuDeviceDispatchTable& a = test::g_tab[0];
    if (m == Mode::Pass) {
        for (const Op& op : ops) issue<false>(w, a, cb, op);
    } else {
        for (const Op& op : ops) issue<true>(w, a, cb, op);
    }
}
void run_ops(const World& w, const std::vector<Op>& ops, Mode m) { run_ops(w, ops, m, g_rec.cb(0)); }

// ---- statistics ---------------------------------------------------------------------------------------------------
struct Pct {
    double min = 0, p50 = 0, p90 = 0, p99 = 0, max = 0;
};
Pct percentiles(std::vector<double> v) {
    Pct p;
    if (v.empty()) return p;
    std::sort(v.begin(), v.end());
    auto at = [&](double q) { return v[std::min(v.size() - 1, static_cast<size_t>(q * static_cast<double>(v.size())))]; };
    p.min = v.front();
    p.p50 = at(0.50);
    p.p90 = at(0.90);
    p.p99 = at(0.99);
    p.max = v.back();
    return p;
}
double ns_between(Clock::time_point a, Clock::time_point b) { return std::chrono::duration<double, std::nano>(b - a).count(); }

// ---- options ------------------------------------------------------------------------------------------------------
struct Options {
    unsigned batch = 1000;     // commands per timed batch (per-command section)
    unsigned reps = 300;       // timed batches per command and mode
    std::vector<unsigned> draws = {2000, 10000, 30000};
    unsigned frame_reps_2k = 300;  // frames timed at 2,000 draws; fewer for larger frames (see frame_reps)
    unsigned micro_iters = 4000000;
    bool do_cmd = true, do_frame = true, do_micro = true, do_arena = true, do_threads = true;
    std::vector<unsigned> threads = {1, 2, 4, 8};  // threaded frame section: recording threads at once
    unsigned thread_draws = 10000;
    std::string csv;
    std::string cmd_filter;  // --cmd: only commands whose name contains this (for profiling one command)
    unsigned modes = (1u << kModeCount) - 1;  // bit per Mode: --modes pass,mirror,absent,degraded,xfer,recon
};
unsigned frame_reps(const Options& o, unsigned draws) {
    unsigned r = static_cast<unsigned>(static_cast<double>(o.frame_reps_2k) * 2000.0 / static_cast<double>(draws) + 0.5);
    return std::max(r, 40u);
}

FILE* g_csv = nullptr;

// --cmd NAME: an exact command name selects that command alone; any other text selects every name containing it.
bool cmd_selected(const Options& o, unsigned c) {
    if (o.cmd_filter.empty()) return true;
    for (unsigned i = 0; i < kCmdCount; ++i)
        if (o.cmd_filter == kCmdNames[i]) return i == c;
    return std::string(kCmdNames[c]).find(o.cmd_filter) != std::string::npos;
}

// ---- section 1: per command ---------------------------------------------------------------------------------------
void section_cmd(const Options& o) {
    World w;
    std::vector<Op> ops(o.batch);
    std::printf("\n## Per command (ns per command; p50 / p99 of %u batches of %u)\n\n", o.reps, o.batch);
    std::printf("| command | pass p50 | mirror p50 | mirror p99 | layer added (mirror-pass) | mirror/pass | absent p50 | degraded p50 | xfer p50 | recon p50 | recon added (recon-mirror) | events/cmd |\n");
    std::printf("|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|\n");
    for (unsigned c = 0; c < kCmdCount; ++c) {
        if (!cmd_selected(o, c)) continue;
        for (unsigned k = 0; k < o.batch; ++k) ops[k] = Op{static_cast<Cmd>(c), k};
        Pct res[kModeCount];
        double ev_per_cmd = 0;
        for (unsigned mi = 0; mi < kModeCount; ++mi) {
            if (!(o.modes >> mi & 1u)) continue;
            const Mode m = static_cast<Mode>(mi);
            std::vector<double> samples;
            samples.reserve(o.reps);
            for (unsigned r = 0; r < o.reps + 20; ++r) {  // the first 20 are warm-up
                arm(m);
                const auto t0 = Clock::now();
                run_ops(w, ops, m);
                const auto t1 = Clock::now();
                if (r >= 20) samples.push_back(ns_between(t0, t1) / static_cast<double>(o.batch));
            }
            if (m == Mode::Recon) ev_per_cmd = static_cast<double>(g_dep_log.n + g_dep_log.dropped) / static_cast<double>(o.batch);
            disarm();
            res[mi] = percentiles(samples);
            if (g_csv)
                std::fprintf(g_csv, "cmd,%s,%s,%.2f,%.2f,%.2f,%.2f\n", kCmdNames[c], kModeNames[mi], res[mi].min, res[mi].p50, res[mi].p90, res[mi].p99);
        }
        const bool hp = o.modes & 1u, hm = o.modes >> 1 & 1u, ha = o.modes >> 2 & 1u, hd = o.modes >> 3 & 1u, hx = o.modes >> 4 & 1u;
        char b_pass[24] = "-", b_mir[24] = "-", b_p99[24] = "-", b_add[24] = "-", b_ratio[24] = "-", b_abs[24] = "-", b_deg[24] = "-", b_xf[24] = "-";
        if (hp) std::snprintf(b_pass, sizeof b_pass, "%.1f", res[0].p50);
        if (hm) {
            std::snprintf(b_mir, sizeof b_mir, "%.1f", res[1].p50);
            std::snprintf(b_p99, sizeof b_p99, "%.1f", res[1].p99);
        }
        if (hp && hm) {
            std::snprintf(b_add, sizeof b_add, "%.1f", res[1].p50 - res[0].p50);
            if (res[0].p50 > 0) std::snprintf(b_ratio, sizeof b_ratio, "%.1fx", res[1].p50 / res[0].p50);
        }
        if (ha) std::snprintf(b_abs, sizeof b_abs, "%.1f", res[2].p50);
        if (hd) std::snprintf(b_deg, sizeof b_deg, "%.1f", res[3].p50);
        if (hx) std::snprintf(b_xf, sizeof b_xf, "%.1f", res[4].p50);
        const bool hr = o.modes >> 5 & 1u;
        char b_rec[24] = "-", b_radd[24] = "-", b_ev[24] = "-";
        if (hr) {
            std::snprintf(b_rec, sizeof b_rec, "%.1f", res[5].p50);
            std::snprintf(b_ev, sizeof b_ev, "%.2f", ev_per_cmd);
        }
        if (hr && hm) std::snprintf(b_radd, sizeof b_radd, "%.1f", res[5].p50 - res[1].p50);
        std::printf("| %s | %s | %s | %s | %s | %s | %s | %s | %s | %s | %s | %s |\n", kCmdNames[c], b_pass, b_mir, b_p99, b_add, b_ratio, b_abs, b_deg, b_xf,
                    b_rec, b_radd, b_ev);
        std::fflush(stdout);
    }
}

// ---- section 2: synthetic frames ----------------------------------------------------------------------------------
// Every row of kMix is honoured. Scope rows (per_scope) go at scope open, EndRendering at scope close; the rest of each
// row (per_draw and per_frame) is spread evenly across the draws with an integer schedule, so the totals equal
// frame_counts() exactly (checked below). Commands not allowed inside a render scope (frame_mix.h outside_scope) are
// issued before the scope whose draws the schedule gives them to.
std::vector<Op> build_frame(unsigned draws, unsigned counts_out[kCmdCount]) {
    std::vector<Op> ops;
    const unsigned scopes = scopes_for(draws);
    unsigned want[kCmdCount];
    frame_counts(draws, want);
    unsigned scope_n[kCmdCount] = {};  // per scope
    unsigned spread[kCmdCount] = {};   // spread over the draws
    for (const MixRow& r : kMix) {
        const unsigned c = static_cast<unsigned>(r.cmd);
        if (r.cmd == Cmd::Draw || r.cmd == Cmd::DrawIndexed) continue;
        scope_n[c] = static_cast<unsigned>(r.per_scope + 0.5);
        if (scope_n[c] * scopes > want[c]) scope_n[c] = scopes ? want[c] / scopes : 0;
        spread[c] = want[c] - scope_n[c] * scopes;
    }
    uint32_t seq = 0;
    auto emit = [&](Cmd c) { ops.push_back(Op{c, seq++}); };
    double idx_acc = 0.0;
    for (unsigned s = 0; s < scopes; ++s) {
        const unsigned lo = static_cast<unsigned>(static_cast<uint64_t>(draws) * s / scopes);
        const unsigned hi = static_cast<unsigned>(static_cast<uint64_t>(draws) * (s + 1) / scopes);
        for (unsigned c = 0; c < kCmdCount; ++c) {  // this scope's share of the commands not allowed inside it, before it opens
            if (!spread[c] || !outside_scope(static_cast<Cmd>(c))) continue;
            const unsigned k = static_cast<unsigned>(static_cast<uint64_t>(hi) * spread[c] / draws) -
                               static_cast<unsigned>(static_cast<uint64_t>(lo) * spread[c] / draws);
            for (unsigned n = 0; n < k; ++n) emit(static_cast<Cmd>(c));
        }
        for (unsigned c = 0; c < kCmdCount; ++c)
            if (static_cast<Cmd>(c) != Cmd::EndRendering)
                for (unsigned n = 0; n < scope_n[c]; ++n) emit(static_cast<Cmd>(c));
        for (unsigned d = lo; d < hi; ++d) {
            for (unsigned c = 0; c < kCmdCount; ++c) {
                if (!spread[c] || outside_scope(static_cast<Cmd>(c))) continue;
                const unsigned k = static_cast<unsigned>((static_cast<uint64_t>(d) + 1) * spread[c] / draws) -
                                   static_cast<unsigned>(static_cast<uint64_t>(d) * spread[c] / draws);
                for (unsigned n = 0; n < k; ++n) emit(static_cast<Cmd>(c));
            }
            idx_acc += kShareDrawIndexed;  // indexed and non-indexed draws interleaved at the table's share
            if (idx_acc >= 1.0) {
                idx_acc -= 1.0;
                emit(Cmd::DrawIndexed);
            } else {
                emit(Cmd::Draw);
            }
        }
        for (unsigned n = 0; n < scope_n[static_cast<unsigned>(Cmd::EndRendering)]; ++n) emit(Cmd::EndRendering);
    }
    for (const Op& op : ops) ++counts_out[static_cast<unsigned>(op.cmd)];
    // The emitted frame must be the table's frame; the Draw / DrawIndexed split may differ by one from rounding.
    for (unsigned c = 0; c < kCmdCount; ++c) {
        const unsigned diff = counts_out[c] > want[c] ? counts_out[c] - want[c] : want[c] - counts_out[c];
        if (diff > 1) {
            std::fprintf(stderr, "frame mix: %s emitted %u, table says %u\n", kCmdNames[c], counts_out[c], want[c]);
            std::abort();
        }
    }
    return ops;
}

// The recon's other half: the tracker applying one recorded frame's log at submit and closing the frame at present (dep_us in
// AFR_DEP). The World's objects are registered the way the layer registers them (images with their views, buffers bound into
// one allocation); the same log is applied every frame.
void recon_tracker_row(const World& w, const std::vector<Op>& ops, unsigned reps) {
    dep::Options opt;
    opt.level = 1, opt.period_s = 0;
    dep::Tracker t(opt, &dep::now_ns);
    dep::ImageDesc id;
    id.w = 2560, id.h = 1440, id.bytes = 2560ull * 1440 * 4;
    for (unsigned i = 0; i < World::kImgs; ++i) t.add_image(as_wrapped(w.img[i]), i + 1, id);
    for (unsigned i = 0; i < World::kViews; ++i) t.add_view(as_wrapped(w.view[i]), as_wrapped(w.img[i % World::kImgs]), dep::pack_range(0, 1, 0, 1, 1));
    t.add_memory(&t, 1000, dep::MemDesc{World::kBufs * 65536ull, 0, false});  // any unique key
    for (unsigned i = 0; i < World::kBufs; ++i) {
        t.add_buffer(as_wrapped(w.buf[i]), 65536);
        t.bind_buffer(as_wrapped(w.buf[i]), &t, i * 65536ull);
    }
    arm(Mode::Recon);
    run_ops(w, ops, Mode::Recon);
    disarm();
    const uint64_t events = g_dep_log.n;
    std::vector<double> ms;
    for (unsigned r = 0; r < reps + 10; ++r) {
        const auto t0 = Clock::now();
        {
            dep::Tracker::Submit sub = t.submit(1);
            sub.cb(&g_dep_log, afr::kCbRender);
        }
        dep::FrameReport f;
        t.present(1, &f);
        const auto t1 = Clock::now();
        if (r >= 10) ms.push_back(ns_between(t0, t1) / 1e6);
    }
    const Pct p = percentiles(ms);
    std::printf("recon tracker (apply at submit + close at present, the same %llu-event log every frame): p50 %.3f ms, p99 %.3f ms, "
                "%.1f ns per event (p50)\n\n", static_cast<unsigned long long>(events), p.p50, p.p99,
                events ? p.p50 * 1e6 / static_cast<double>(events) : 0.0);
    if (g_csv) std::fprintf(g_csv, "tracker,%zu,%llu,%.4f,%.4f\n", ops.size(), static_cast<unsigned long long>(events), p.p50, p.p99);
}

void section_frame(const Options& o) {
    std::printf("\n## Per synthetic frame (milliseconds per frame, recording only; p50 / p90 / p99)\n\n");
    for (unsigned draws : o.draws) {
        World w;
        unsigned counts[kCmdCount] = {};
        std::vector<Op> ops = build_frame(draws, counts);
        const unsigned reps = frame_reps(o, draws);
        std::printf("### %u draws: %zu commands, %u render scopes, %u frames timed per mode\n\n", draws, ops.size(), scopes_for(draws), reps);
        std::printf("commands:");
        for (unsigned c = 0; c < kCmdCount; ++c)
            if (counts[c]) std::printf(" %s=%u", kCmdNames[c] + 5, counts[c]);
        std::printf("\n\n| mode | p50 ms | p90 ms | p99 ms | min ms | avg ns/cmd (p50) | added vs pass p50 ms |\n|---|---:|---:|---:|---:|---:|---:|\n");
        double pass_p50 = 0;
        for (unsigned mi = 0; mi < kModeCount; ++mi) {
            if (!(o.modes >> mi & 1u)) continue;
            const Mode m = static_cast<Mode>(mi);
            std::vector<double> ms;
            ms.reserve(reps);
            for (unsigned r = 0; r < reps + 10; ++r) {
                arm(m);
                const auto t0 = Clock::now();
                run_ops(w, ops, m);
                const auto t1 = Clock::now();
                if (r >= 10) ms.push_back(ns_between(t0, t1) / 1e6);
            }
            disarm();
            const Pct p = percentiles(ms);
            if (m == Mode::Pass) pass_p50 = p.p50;
            std::printf("| %s | %.3f | %.3f | %.3f | %.3f | %.1f | %.3f |\n", kModeNames[mi], p.p50, p.p90, p.p99, p.min,
                        p.p50 * 1e6 / static_cast<double>(ops.size()), p.p50 - pass_p50);
            if (g_csv) std::fprintf(g_csv, "frame,%u,%s,%.4f,%.4f,%.4f,%.4f\n", draws, kModeNames[mi], p.min, p.p50, p.p90, p.p99);
            std::fflush(stdout);
        }
        std::printf("\n");
        if (o.modes >> static_cast<unsigned>(Mode::Recon) & 1u) recon_tracker_row(w, ops, reps);
    }
}

// ---- section 3: building blocks -----------------------------------------------------------------------------------
template <class F>
double time_loop(unsigned iters, F&& f) {
    for (unsigned i = 0; i < iters / 8; ++i) f(i);  // warm-up
    const auto t0 = Clock::now();
    for (unsigned i = 0; i < iters; ++i) f(i);
    const auto t1 = Clock::now();
    return ns_between(t0, t1) / static_cast<double>(iters);
}
inline void keep(const void* p) { asm volatile("" : : "r"(p) : "memory"); }

void micro_row(const char* name, double ns, const char* note) {
    std::printf("| %s | %.2f | %s |\n", name, ns, note);
    if (g_csv) std::fprintf(g_csv, "micro,\"%s\",%.3f\n", name, ns);
    std::fflush(stdout);
}

void section_micro(const Options& o) {
    World w;
    arm(Mode::Mirror);
    const unsigned n = o.micro_iters;
    std::printf("\n## Building blocks (ns per use, single thread, warm; loop overhead not subtracted, ~0.3 ns)\n\n| piece | ns | what it is |\n|---|---:|---|\n");

    micro_row("empty loop body", time_loop(n, [&](unsigned i) { keep(&i); }), "the harness");
    micro_row("fake driver call (noinline, one store)", time_loop(n, [&](unsigned) { test::g_tab[0].CmdDraw(g_rec.cb(0), 3, 1, 0, 0); }), "what each device call costs");
    micro_row("ArenaScope ctor+dtor", time_loop(n, [&](unsigned) { ArenaScope s; keep(&s); }),
              "thread_arena() (thread_local + init guard), mark, rewind: once per command");
    micro_row("ArenaScope + one 64-byte arena alloc", time_loop(n, [&](unsigned) { ArenaScope s; keep(thread_arena().alloc(64)); }),
              "an argument array rebuilt for one device (the alloc is partly optimised away here: read it as a floor)");
    micro_row("UnwrapCtx construct", time_loop(n, [&](unsigned) { UnwrapCtx c("x", 1); keep(&c); }), "a ~56-byte struct and a g_b_degraded load: once per device per command");
    {
        UnwrapCtx c("x", 1);
        micro_row("unwrap_h, one handle", time_loop(n, [&](unsigned i) { keep(reinterpret_cast<const void*>(bits(unwrap_h(w.pipe[i & 63], i & 1, c)))); }),
                  "magic test, mask update, mask test, load of real[d]");
    }
    micro_row("b_gate (B live)", time_loop(n, [&](unsigned) {
                  static constexpr CmdScope sc{ScopeRole::None, ScopeKind::Render, false};
                  keep(reinterpret_cast<const void*>(static_cast<uintptr_t>(b_gate(&test::g_cb, kCmd_vkCmdDraw, sc))));
              }), "b_active, b_live (one relaxed load), scope tests");
    micro_row("BSanctioned ctor+dtor", time_loop(n, [&](unsigned) { BSanctioned s(true); keep(&s); }), "thread_local ++ / --: once per command for B");
    micro_row("dtab(md, 1)", time_loop(n, [&](unsigned) { keep(dtab(&test::g_md, 1)); }), "b_call: relaxed load and a thread_local read when degraded");
    micro_row("count_drop (atomic add)", time_loop(n, [&](unsigned) { count_drop(kCmd_vkCmdDraw, DropReason::NoState); }),
              "split_counters.h add: the thread's own table (a shared relaxed fetch_add before ruling 30); paid per dropped command (absent / degraded)");
    {
        // The real cb_state map (cbmap.h): hit in the thread-local cache.
        static CbMap<CbState> map;
        const uintptr_t key = reinterpret_cast<uintptr_t>(g_rec.cb(0));
        map.insert(key, &test::g_cb);
        micro_row("CbMap::find, cache hit (1 thread)", time_loop(n, [&](unsigned) { keep(map.find(key)); }),
                  "the real cb_state(): thread_local cache, an acquire load of the epoch, a hit count (shared before ruling 30, per thread since); the benchmark's stub cb_state does none of it");
        for (unsigned threads : {2u, 4u, 8u}) {
            std::atomic<unsigned> ready{0};
            std::atomic<bool> go{false};
            std::vector<double> per(threads, 0.0);
            std::vector<std::thread> ts;
            for (unsigned t = 0; t < threads; ++t)
                ts.emplace_back([&, t] {
                    ready.fetch_add(1);
                    while (!go.load()) {
                    }
                    per[t] = time_loop(n / 4, [&](unsigned) { keep(map.find(key)); });
                });
            while (ready.load() != threads) {
            }
            go.store(true);
            for (auto& t : ts) t.join();
            double avg = 0;
            for (double d : per) avg += d / threads;
            char nm[64];
            std::snprintf(nm, sizeof nm, "CbMap::find, cache hit (%u threads at once)", threads);
            micro_row(nm, avg, "before ruling 30 every recording thread wrote the same hits_ cache line");
        }
    }
    for (unsigned threads : {2u, 4u, 8u}) {  // count_drop on one command id from every thread: the B-absent / degraded path
        std::atomic<unsigned> ready{0};
        std::atomic<bool> go{false};
        std::vector<double> per(threads, 0.0);
        std::vector<std::thread> ts;
        for (unsigned t = 0; t < threads; ++t)
            ts.emplace_back([&, t] {
                ready.fetch_add(1);
                while (!go.load()) {
                }
                per[t] = time_loop(n / 4, [&](unsigned) { count_drop(kCmd_vkCmdDraw, DropReason::BOutOfUse); });
            });
        while (ready.load() != threads) {
        }
        go.store(true);
        for (auto& t : ts) t.join();
        double avg = 0;
        for (double d : per) avg += d / threads;
        char nm[64];
        std::snprintf(nm, sizeof nm, "count_drop, same id (%u threads at once)", threads);
        micro_row(nm, avg, "before ruling 30 g_drops[cmd][reason] was one shared cache line per command type");
    }
    disarm();
}

// ---- section 4: arena bytes per command ---------------------------------------------------------------------------
void section_arena(const Options&) {
    World w;
    std::printf("\n## Arena bytes rebuilt per command (bytes live in the arena when each device's driver function runs; A's call comes first)\n\n| command | for A | for B |\n|---|---:|---:|\n");
    std::vector<Op> one(1);
    for (unsigned c = 0; c < kCmdCount; ++c) {
        one[0] = Op{static_cast<Cmd>(c), 3};
        arm(Mode::Mirror);
        g_probe = true;
        g_probe_live[0] = g_probe_live[1] = 0;
        run_ops(w, one, Mode::Mirror);
        g_probe = false;
        const size_t for_a = g_probe_live[0], for_b = g_probe_live[1] >= g_probe_live[0] ? g_probe_live[1] - g_probe_live[0] : 0;
        std::printf("| %s | %zu | %zu |\n", kCmdNames[c], for_a, for_b);
        if (g_csv) std::fprintf(g_csv, "arena,%s,%zu,%zu\n", kCmdNames[c], for_a, for_b);
        disarm();
    }
}

// ---- section 5: the synthetic frame on several recording threads at once -------------------------------------------
// Each thread records its own command buffer (its own Recorder), found through the real CbMap as the layer's cb_state()
// does, so what threads share (the map's counters, the drop counters) shows up. Every thread records the same frame; the
// figure is the median frame time of each thread, averaged over the threads.
CbMap<CbState>& bench_map() {
    static CbMap<CbState> m;
    return m;
}
CbState* map_lookup(VkCommandBuffer a) { return bench_map().find(reinterpret_cast<uintptr_t>(a)); }
VkCommandBuffer xfer_lookup(CbState* st, uint32_t d) {
    // st->cb[d] is the recorder's sink[d]; its xfer variant is sink[2 + d], two cache lines on
    return reinterpret_cast<VkCommandBuffer>(reinterpret_cast<Sink*>(st->cb[d]) + 2);
}

void section_threads(const Options& o) {
    World w;
    unsigned counts[kCmdCount] = {};
    const std::vector<Op> ops = build_frame(o.thread_draws, counts);
    const unsigned reps = std::max(frame_reps(o, o.thread_draws), 40u);
    std::printf("\n## Per synthetic frame, several threads recording at once (%u draws, %zu commands per frame per thread; real cbmap; "
                "ms per frame, p50 per thread averaged over threads, and the worst thread's p50)\n\n",
                o.thread_draws, ops.size());
    std::printf("| threads | mode | p50 ms (mean of threads) | worst thread p50 ms | ns/cmd |\n|---:|---|---:|---:|---:|\n");
    test::g_cb_hook = map_lookup;
    test::g_xfer_hook = xfer_lookup;
    for (unsigned nt : o.threads) {
        std::vector<Recorder> recs(nt);
        std::vector<std::unique_ptr<dep::DepLog>> logs;  // one access log per thread, as one per command buffer in the layer
        for (unsigned t = 0; t < nt; ++t) logs.push_back(std::make_unique<dep::DepLog>());
        for (unsigned t = 0; t < nt; ++t) bench_map().insert(reinterpret_cast<uintptr_t>(recs[t].cb(0)), &recs[t].st);
        for (unsigned mi = 0; mi < kModeCount; ++mi) {
            if (!(o.modes >> mi & 1u)) continue;
            const Mode m = static_cast<Mode>(mi);
            test::g_b_out_of_use = (m == Mode::Degraded);
            g_b_degraded.store(m == Mode::Degraded);
            std::vector<double> p50(nt, 0.0);
            std::atomic<unsigned> ready{0};
            std::atomic<bool> go{false};
            std::vector<std::thread> ts;
            for (unsigned t = 0; t < nt; ++t)
                ts.emplace_back([&, t] {
                    Recorder& r = recs[t];
                    std::vector<double> ms;
                    ms.reserve(reps);
                    ready.fetch_add(1);
                    while (!go.load()) {
                    }
                    for (unsigned k = 0; k < reps + 5; ++k) {
                        arm_state(r.st, r, m);
                        if (m == Mode::Recon) {  // arm_state alone leaves the recon rows equal to mirror
                            logs[t]->begin(false, false);
                            r.st.dep = logs[t].get();
                        }
                        const auto t0 = Clock::now();
                        run_ops(w, ops, m, r.cb(0));
                        const auto t1 = Clock::now();
                        if (k >= 5) ms.push_back(ns_between(t0, t1) / 1e6);
                    }
                    p50[t] = percentiles(ms).p50;
                });
            while (ready.load() != nt) {
            }
            go.store(true);
            for (auto& t : ts) t.join();
            double avg = 0, worst = 0;
            for (double d : p50) {
                avg += d / nt;
                worst = std::max(worst, d);
            }
            std::printf("| %u | %s | %.3f | %.3f | %.1f |\n", nt, kModeNames[mi], avg, worst, avg * 1e6 / static_cast<double>(ops.size()));
            if (g_csv) std::fprintf(g_csv, "threads,%u,%s,%.4f,%.4f\n", nt, kModeNames[mi], avg, worst);
            std::fflush(stdout);
        }
        for (unsigned t = 0; t < nt; ++t) bench_map().erase(reinterpret_cast<uintptr_t>(recs[t].cb(0)));
    }
    disarm();
    test::g_cb_hook = nullptr;
    test::g_xfer_hook = nullptr;
}

void usage() {
    std::printf(
        "usage: wdb_record_bench [--quick] [--draws 2000,10000,30000] [--reps N] [--batch N] [--frames N] [--micro-iters N]\n"
        "                        [--only cmd,frame,micro,arena,threads] [--modes pass,mirror,absent,degraded,xfer,recon] [--cmd NAME]\n"
        "                        [--threads 1,2,4,8] [--thread-draws N] [--csv FILE]\n"
        "  --quick  small run for a smoke test (not for figures)\n");
}

}  // namespace

extern "C" __attribute__((visibility("default"))) int wdb_record_bench_main(int argc, char** argv) {
    Options o;
    bool only = false;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto val = [&]() -> const char* { return i + 1 < argc ? argv[++i] : ""; };
        if (a == "--help" || a == "-h") {
            usage();
            return 0;
        } else if (a == "--quick") {
            o.reps = 20;
            o.batch = 200;
            o.draws = {2000, 10000};
            o.frame_reps_2k = 20;
            o.micro_iters = 200000;
            o.threads = {1, 2};
            o.thread_draws = 2000;
        } else if (a == "--reps") o.reps = static_cast<unsigned>(std::atoi(val()));
        else if (a == "--batch") o.batch = static_cast<unsigned>(std::atoi(val()));
        else if (a == "--frames") o.frame_reps_2k = static_cast<unsigned>(std::atoi(val()));
        else if (a == "--micro-iters") o.micro_iters = static_cast<unsigned>(std::atoi(val()));
        else if (a == "--csv") o.csv = val();
        else if (a == "--cmd") o.cmd_filter = val();
        else if (a == "--modes") {
            const std::string s = val();
            o.modes = 0;
            for (unsigned m = 0; m < kModeCount; ++m)
                if (s.find(kModeNames[m]) != std::string::npos) o.modes |= 1u << m;
        }
        else if (a == "--thread-draws") o.thread_draws = static_cast<unsigned>(std::atoi(val()));
        else if (a == "--draws" || a == "--threads") {
            std::vector<unsigned>& out = a == "--draws" ? o.draws : o.threads;
            out.clear();
            std::string s = val();
            size_t p = 0;
            while (p < s.size()) {
                size_t q = s.find(',', p);
                if (q == std::string::npos) q = s.size();
                out.push_back(static_cast<unsigned>(std::atoi(s.substr(p, q - p).c_str())));
                p = q + 1;
            }
        } else if (a == "--only") {
            only = true;
            const std::string s = val();
            o.do_cmd = s.find("cmd") != std::string::npos;
            o.do_frame = s.find("frame") != std::string::npos;
            o.do_micro = s.find("micro") != std::string::npos;
            o.do_arena = s.find("arena") != std::string::npos;
            o.do_threads = s.find("threads") != std::string::npos;
        } else {
            std::fprintf(stderr, "wdb_record_bench: unknown argument '%s'\n", a.c_str());
            usage();
            return 2;
        }
    }
    (void)only;
    if (!o.csv.empty()) g_csv = std::fopen(o.csv.c_str(), "w");
    install_fakes();
    std::printf("# wdb_record_bench\n\nbuild: %s, %u hardware threads\n", 
#ifdef NDEBUG
                "NDEBUG (optimised)",
#else
                "NOT optimised: figures are not meaningful",
#endif
                std::thread::hardware_concurrency());
    if (o.do_cmd) section_cmd(o);
    if (o.do_frame) section_frame(o);
    if (o.do_micro) section_micro(o);
    if (o.do_arena) section_arena(o);
    if (o.do_threads) section_threads(o);
    if (g_csv) std::fclose(g_csv);
    return 0;
}
