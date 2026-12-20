// wdb_smoke scenario registry and the helpers the scenarios share.
#pragma once

#include <vector>

#include "vk.h"

namespace smoke {

struct Scenario {
    const char* name;
    void (*fn)(Ctx&);
    bool windowed;  // needs a window (Ctx::init(want_window) is set by --windowed, or always for these)
    const char* what;
    bool explicit_only = false;  // not part of "all": run only when named (needs a knob, e.g. WDB_TEST_B_STALL)
    uint32_t want_w = 0, want_h = 0;  // window size this scenario asks for unless --width / --height is given (0 = the default 1280x720)
};
const std::vector<Scenario>& all_scenarios();

// The BDA scenario also runs with a window and swapchain when --windowed is given (D6 gate).
void run_bda(Ctx& c, bool with_window);

// ---- Shared helpers ---------------------------------------------------------------------------

struct Spv {
    const uint32_t* data;
    size_t bytes;
};
Spv spv_xform();
Spv spv_desc();
Spv spv_bda();
Spv spv_rect_vert();
Spv spv_rect_frag();
Spv spv_upro_comp();      // smoke_upro.comp (review F3): binding 0 read-only upload constants, binding 1 a small result buffer
Spv spv_bufstate_comp();  // smoke_bufstate.comp (ruling 60): set 0 binding 0 = a 16-byte state buffer, v[0] += 1, v[1] = v[1] * 5 + 3

// Throws Fail (with the first mismatches as detail lines) when the log holds any mismatch.
void expect_ok(const MismatchLog& m, const std::string& what);

// Word-wise comparison that only formats strings for the mismatching words.
void compare_words(MismatchLog& m, const std::string& label, const uint32_t* exp, const uint32_t* got, size_t n);

std::vector<uint32_t> make_input(uint64_t seed, uint32_t stream, size_t n);

// smoke_xform.comp: set 0 = {0: in SSBO, 1: out SSBO}, push constants {k, n}.
struct XformPipe {
    Res<VkDescriptorSetLayout> dsl;
    Res<VkPipelineLayout> pl;
    Res<VkShaderModule> sm;
    Res<VkPipeline> pipe;
};
XformPipe make_xform(Ctx& c, const VkSpecializationInfo* spec = nullptr, VkPipelineCache cache = VK_NULL_HANDLE);
void write_xform_set(Ctx& c, VkDescriptorSet set, VkBuffer in, VkDeviceSize in_off, VkDeviceSize in_range, VkBuffer out,
                     VkDeviceSize out_off, VkDeviceSize out_range);
void rec_xform(Ctx& c, VkCommandBuffer cb, const XformPipe& xp, VkDescriptorSet set, uint32_t k, uint32_t n);

// smoke_rect.{vert,frag}: draws one coloured rectangle; pipeline for dynamic rendering (rp == null) or a render pass.
struct RectPipe {
    Res<VkShaderModule> vs, fs;
    Res<VkPipelineLayout> pl;
    Res<VkPipeline> pipe;
};
RectPipe make_rect_pipe(Ctx& c, VkFormat fmt, VkRenderPass rp, const Spv* frag = nullptr);  // frag: another fragment shader with the same push constants
Spv spv_content_frag();  // --content (ruling 58): smoke_rect's push constants, colour = (mode, frame, width, height)
Spv spv_load_frag();  // afr_gpuload: smoke_rect's push constants, colour.a = loop iterations per pixel
void rec_rect(Ctx& c, VkCommandBuffer cb, const RectPipe& rp, uint32_t w, uint32_t h, const Rect& px, const float rgba[4]);
Res<VkRenderPass> make_color_rp(Ctx& c, VkFormat fmt, VkImageLayout final_layout);
Res<VkFramebuffer> make_fb(Ctx& c, VkRenderPass rp, VkImageView v, uint32_t w, uint32_t h);

// Scenario groups (defined in sc_*.cpp).
void sc_compute(Ctx&);
void sc_api10_instance(Ctx&);  // sc_basic.cpp, explicit only (docs/REALAPPS.md D1)
void sc_after_degrade(Ctx&);
void sc_after_degrade_mt(Ctx&);
void sc_render_dynamic(Ctx&);
void sc_render_renderpass(Ctx&);
void sc_secondary(Ctx&);
void sc_mt_record(Ctx&);
void sc_mt_submit(Ctx&);
void sc_timeline(Ctx&);
void sc_binary_chain(Ctx&);
void sc_fences(Ctx&);
void sc_queries(Ctx&);
void sc_descriptors(Ctx&);
void sc_churn(Ctx&);
void sc_thread_exit(Ctx&);
void install_wine_style_quit_handler();  // sc_thread_exit.cpp
void* thread_exit_swap_new(Ctx& c);      // sc_bda_present.cpp
void thread_exit_swap_frame(void* swap, uint32_t frame);
// The forked child's result pipe (main.cpp run_forked); -1 with --no-fork.
inline int g_child_result_fd = -1;
void sc_bda_capture(Ctx&);
void sc_hostmem(Ctx&);
void sc_gpu_upload_state(Ctx&);
void sc_upload_storage_ro(Ctx&);  // sc_mem.cpp, review F3 (the Cyberpunk shape), explicit only
void sc_upload_partial(Ctx&);     // sc_mem.cpp, review F3, explicit only  // sc_mem.cpp, ruling 60 (REALAPPS U3), explicit only
void sc_upload_readback(Ctx&);
void sc_bda(Ctx&);
void sc_present(Ctx&);
void sc_present_static(Ctx&);
void sc_afr_clear(Ctx&);
void sc_afr_draw(Ctx&);
void sc_afr_inflight(Ctx&);
void sc_afr_fullsize(Ctx&);
void sc_afr_mixed(Ctx&);
void sc_afr_layout(Ctx&);
void sc_afr_layout_rp(Ctx&);
void sc_afr_secondary(Ctx&);
void sc_afr_cached_upload(Ctx&);
void sc_afr_deep(Ctx&);
void sc_afr_recreate(Ctx&);
void sc_afr_idle(Ctx&);
void sc_afr_acquire(Ctx&);
void sc_afr_late(Ctx&);
void sc_afr_gpuload(Ctx&);
void sc_afr_vkd3d(Ctx&);
void sc_afr_gamelike(Ctx&);  // sc_afr_gamelike.cpp
void sc_afr_xqread(Ctx&);    // sc_afr_gamelike.cpp (pair mode round 1c, G3)
void sc_afr_accel(Ctx&);     // sc_afr_gamelike.cpp (pair mode round 5: acceleration structures)
void sc_afr_split(Ctx&);     // sc_afr_gamelike.cpp (pair mode stage 0: BOTH and OWNER commands inside one list)
void sc_afr_xwait(Ctx&);     // sc_afr_gamelike.cpp (pair mode round 8: the cross-card orders, WDB_SMOKE_XWAIT=<case>)
void sc_afr_descbuf(Ctx&);   // sc_afr_gamelike.cpp (pair mode round 12: a dispatch through a descriptor buffer, WDB_SMOKE_DESCBUF=hv|dev)
// sc_afr_dep.cpp
void sc_afr_dep_accum(Ctx&);
void sc_afr_dep_pingpong(Ctx&);
void sc_afr_dep_bindless(Ctx&);
void sc_afr_dep_sampled(Ctx&);
void sc_afr_dep_accum_rp(Ctx&);
void sc_afr_dep_mixed(Ctx&);
void sc_afr_dep_static(Ctx&);
void sc_afr_dep_rtkeep(Ctx&);
void sc_afr_dep_occlusion(Ctx&);
void sc_afr_dep_occlusion_copy(Ctx&);
void sc_afr_dep_readback(Ctx&);
void sc_afr_dep_timestamps(Ctx&);
void sc_afr_bufstate(Ctx&);  // sc_afr_dep.cpp, ruling 60 (REALAPPS R1)
void sc_dep_history(Ctx&);  // Stage 2b P5: the dependency recon's fixture
void sc_sparse(Ctx&);       // ruling 61: sparse residency image + buffer, binds, rebinds, unbinds (sc_afr_dep.cpp)

// Renders the two-rectangle test image (see sc_render.cpp); used by render_* and secondary.
void render_and_check(Ctx& c, bool dynamic, bool secondary);

}  // namespace smoke
