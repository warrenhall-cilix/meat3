// The synthetic frame of the record-cost benchmark, as a table: what one frame of a D3D12 game translated by
// vkd3d-proton records, per draw, per render scope and per frame. This is the ONE place to change the mix; once a recon
// log of the real game exists, replace the numbers with the counts it shows (docs/stage2b/background/record-cost.md,
// "Re-running").
//
// Provenance of every number: an assumption from docs/stage2b/background/vkd3d-frame-structure.md and from the general
// shape of vkd3d-proton output (all rendering through dynamic rendering, descriptor sets plus push constants for root
// signature data, a barrier per resource state change). None is measured on the target game.
#pragma once

#include <cstdint>

namespace wdb::bench {

// The commands the benchmark can issue. Each one is a generated mirror_vkCmd* entry point.
enum class Cmd : uint8_t {
    Draw,
    DrawIndexed,
    BindDescriptorSets,
    PushConstants,
    BindPipeline,
    BindVertexBuffers,
    BindIndexBuffer,
    SetViewport,
    SetScissor,
    BeginRendering,
    EndRendering,
    PipelineBarrier2,
    CopyBuffer,
    CopyImage,
    ClearColorImage,
    Dispatch,
    kCount
};
inline constexpr unsigned kCmdCount = static_cast<unsigned>(Cmd::kCount);

inline constexpr const char* kCmdNames[kCmdCount] = {
    "vkCmdDraw",           "vkCmdDrawIndexed",    "vkCmdBindDescriptorSets", "vkCmdPushConstants",
    "vkCmdBindPipeline",   "vkCmdBindVertexBuffers", "vkCmdBindIndexBuffer", "vkCmdSetViewport",
    "vkCmdSetScissor",     "vkCmdBeginRendering", "vkCmdEndRendering",       "vkCmdPipelineBarrier2",
    "vkCmdCopyBuffer",     "vkCmdCopyImage",      "vkCmdClearColorImage",    "vkCmdDispatch"};

// How many of each command a frame holds: count = per_draw * draws + per_scope * scopes + per_frame (rounded).
struct MixRow {
    Cmd cmd;
    double per_draw;
    double per_scope;
    double per_frame;
};

// "Draws" are Draw plus DrawIndexed; the split below is the share of each. The other rows are rates per draw (state that
// changes between draws), per render scope (dynamic rendering, viewport and scissor) and per frame (everything else).
inline constexpr double kShareDrawIndexed = 0.75;  // vkd3d: DrawIndexedInstanced dominates; the rest are non-indexed
inline constexpr MixRow kMix[] = {
    {Cmd::Draw, 0.0, 0.0, 0.0},  // filled from kShareDrawIndexed, see frame_counts()
    {Cmd::DrawIndexed, 0.0, 0.0, 0.0},
    {Cmd::BindDescriptorSets, 0.60, 0.0, 0.0},  // a bind per pipeline-layout change or root-table change, 3 sets each
    {Cmd::PushConstants, 1.00, 0.0, 0.0},       // root constants, one per draw
    {Cmd::BindPipeline, 0.25, 0.0, 0.0},
    {Cmd::BindVertexBuffers, 0.25, 0.0, 0.0},
    {Cmd::BindIndexBuffer, 0.30, 0.0, 0.0},
    {Cmd::SetViewport, 0.0, 1.0, 0.0},
    {Cmd::SetScissor, 0.0, 1.0, 0.0},
    {Cmd::BeginRendering, 0.0, 1.0, 0.0},  // 4 colour attachments and a depth attachment
    {Cmd::EndRendering, 0.0, 1.0, 0.0},
    {Cmd::PipelineBarrier2, 0.03, 0.0, 0.0},  // 300 at 10,000 draws: 2 image barriers and one memory barrier each
    {Cmd::CopyBuffer, 0.01, 0.0, 0.0},
    {Cmd::CopyImage, 0.002, 0.0, 0.0},
    {Cmd::ClearColorImage, 0.003, 0.0, 0.0},
    {Cmd::Dispatch, 0.02, 0.0, 0.0},
};

// Commands Vulkan does not allow inside a dynamic rendering scope (copies, clears, dispatches; barriers, except a
// self-dependency, which vkd3d-proton does not use): the frame issues the ones its schedule gives a scope's draws just
// before that scope opens, so that the xfer variant (exec=owner) records them as a real frame would.
inline constexpr bool outside_scope(Cmd c) {
    return c == Cmd::PipelineBarrier2 || c == Cmd::CopyBuffer || c == Cmd::CopyImage || c == Cmd::ClearColorImage || c == Cmd::Dispatch;
}

// Render scopes per frame: "tens" at 10,000 draws.
inline constexpr unsigned kDrawsPerScope = 250;
inline constexpr unsigned kMinScopes = 12;
inline constexpr unsigned kMaxScopes = 80;

// Shapes of the arguments (what the layer has to unwrap and rebuild per command).
inline constexpr unsigned kColorAttachments = 4;
inline constexpr unsigned kBarrierImages = 2;
inline constexpr unsigned kBarrierMemory = 1;
inline constexpr unsigned kDescriptorSetsPerBind = 3;
inline constexpr unsigned kPushConstantBytes = 32;

inline unsigned scopes_for(unsigned draws) {
    unsigned s = draws / kDrawsPerScope;
    if (s < kMinScopes) s = kMinScopes;
    if (s > kMaxScopes) s = kMaxScopes;
    return s;
}

// Number of each command in a frame of `draws` draws.
inline void frame_counts(unsigned draws, unsigned out[kCmdCount]) {
    const unsigned scopes = scopes_for(draws);
    for (unsigned i = 0; i < kCmdCount; ++i) out[i] = 0;
    for (const MixRow& r : kMix) {
        double n = r.per_draw * draws + r.per_scope * scopes + r.per_frame;
        out[static_cast<unsigned>(r.cmd)] = static_cast<unsigned>(n + 0.5);
    }
    const unsigned idx = static_cast<unsigned>(draws * kShareDrawIndexed + 0.5);
    out[static_cast<unsigned>(Cmd::DrawIndexed)] = idx;
    out[static_cast<unsigned>(Cmd::Draw)] = draws - idx;
}

}  // namespace wdb::bench
