// Unit-test stand-ins for everything the hand-written layer provides to the generated mirror code:
//   * a hw_<vkName> stub for every hand-written command (generated list: WDB_MIRROR_HW_COMMANDS),
//   * the runtime hooks (mirror_device, mirror_queue, cb_state, wrapped_ext_free) backed by test globals.
// Used only by tests/unit/test_mirror_unwrap.cpp; the real layer links the real definitions.
#pragma GCC diagnostic ignored "-Wunused-parameter"

#include <array>
#include <type_traits>
#include <utility>
#include <vector>

#include "generated/dep_hooks.h"
#include "generated/mirror_cmds.h"

namespace wdb::mirror {

namespace test {
MirrorDevice g_md{};
VkuDeviceDispatchTable g_tab[2]{};
CbState g_cb{};
std::vector<CbState*> g_cb_more;  // further command buffers cb_state knows (secondaries for vkCmdExecuteCommands)
int g_ext_freed = 0;
std::vector<uint32_t> g_shadow_writes;  // cmd ids passed to note_gpu_write
std::vector<std::pair<const Wrapped*, GpuWriteKind>> g_gpu_writes;  // objects / kinds passed to note_gpu_write
std::vector<const Wrapped*> g_fb_noted;                              // framebuffers passed to note_upload_framebuffer
struct StorageBind {
    const Wrapped* set;
    const Wrapped* push_layout;
    uint32_t push_set, binding, elem;
    VkDescriptorType type;
    const Wrapped* res;
    VkDeviceSize off, range;
};
std::vector<StorageBind> g_storage_binds;  // note_storage_bind calls
const DslInfo* g_dsl = nullptr;            // what storage_layout_of returns
std::vector<std::array<uint32_t, 3>> g_slots_cleared;      // storage_slots_clear: binding, element, count
std::vector<VkCopyDescriptorSet> g_copies;                 // note_storage_copy calls
std::vector<std::pair<const Wrapped*, uint32_t>> g_bound;  // note_bound_set calls
uint64_t g_redirect_real = 0;            // non-zero: b_verify_redirect redirects the buffer to this real handle on B
int g_redirect_calls = 0;
bool g_defer_b = false;            // b_defer_destroy queues (B out of use) instead of letting the caller destroy on B
std::vector<Deferred> g_deferred;  // what b_defer_destroy queued
bool g_b_out_of_use = false;       // b_in_use answers false (with g_b_degraded set: B degraded on this device)
int g_b_calls_noted = 0;           // note_b_call: B calls that slipped past the gate
// chaos exec: hetero_b_failed calls (cmd id, B's result, create)
struct HeteroFail {
    uint32_t cmd;
    VkResult rb;
    bool create;
};
std::vector<HeteroFail> g_hetero_failed;
// Stage 2b P3: xfer_cb hands out g_xfer_cb[d] while g_xfer_ok[d] (counted per device); xfer_exec_secondaries records its calls.
VkCommandBuffer g_xfer_cb[2] = {};
bool g_xfer_ok[2] = {true, true};
int g_xfer_calls[2] = {};
struct XferExec {
    uint32_t d;
    std::vector<VkCommandBuffer> cbs;
};
std::vector<XferExec> g_xfer_exec;
// The record-cost benchmark (tests/bench) records on several threads at once: when set, cb_state / xfer_cb ask these instead.
CbState* (*g_cb_hook)(VkCommandBuffer) = nullptr;
VkCommandBuffer (*g_xfer_hook)(CbState*, uint32_t) = nullptr;
}  // namespace test

namespace {
template <class R>
R stub_ret() {
    if constexpr (std::is_void_v<R>) return;
    else return R{};
}
}  // namespace

#define WDB_MIRROR_STUB(R, N, P) \
    VKAPI_ATTR R VKAPI_CALL hw_##N P { return stub_ret<R>(); }
WDB_MIRROR_HW_COMMANDS(WDB_MIRROR_STUB)
#undef WDB_MIRROR_STUB
// chaos exec (state.cpp in the layer): a B failure under a mismatched pair degrades B; recorded here
bool hetero_b_failed(const MirrorDevice* md, uint32_t cmd_id, VkResult rb, bool create) {
    if (!md || !md->hetero) return false;
    test::g_hetero_failed.push_back({cmd_id, rb, create});
    return true;
}

#define WDB_MIRROR_HOOK_STUB(N, P) \
    void N P {}
WDB_MIRROR_POST_CREATE_HOOKS(WDB_MIRROR_HOOK_STUB)
#undef WDB_MIRROR_HOOK_STUB

// Stage 2b P5: the dependency recon's record hooks (the generated code calls them only when CbState::dep is set). The
// record-cost benchmark's recon mode links the real ones (dep_record.cpp) and defines WDB_STUBS_REAL_DEP.
#ifndef WDB_STUBS_REAL_DEP
namespace dep {
#define WDB_DEP_HOOK_STUB(N, P) \
    void N P {}
WDB_DEP_HOOKS(WDB_DEP_HOOK_STUB)
#undef WDB_DEP_HOOK_STUB
}  // namespace dep
#endif
void wrapped_dep_free(Wrapped* w) { (void)__atomic_fetch_and(&w->flags, static_cast<uint8_t>(~kFlagDep), __ATOMIC_RELAXED); }
void wrapped_dep_destroy_pre(Wrapped*) {}

const MirrorDevice* mirror_device(VkDevice a) { return a && a == test::g_md.dev[0] ? &test::g_md : nullptr; }
bool mirror_queue(VkQueue, QueueRef*) { return false; }
CbState* cb_state(VkCommandBuffer a) {
    if (test::g_cb_hook) return test::g_cb_hook(a);
    if (a && a == test::g_cb.cb[0]) return &test::g_cb;
    for (CbState* s : test::g_cb_more)
        if (a && a == s->cb[0]) return s;
    return nullptr;
}
void wrapped_ext_free(Wrapped*) { ++test::g_ext_freed; }
const void* shw_pipe_all() {
    static int all;
    return &all;
}
void shw_work_slow(CbState* st, uint32_t i) { st->shw_dirty[i] = 0; }
void shw_merge_secondary(CbState*, const CbState*) {}
void note_gpu_write(CbState*, const Wrapped* obj, uint32_t cmd_id, GpuWriteKind kind) {
    test::g_shadow_writes.push_back(cmd_id);
    test::g_gpu_writes.emplace_back(obj, kind);
}
void note_upload_framebuffer(Wrapped* fb, const VkFramebufferCreateInfo*) { test::g_fb_noted.push_back(fb); }
void note_storage_bind(const UnwrapCtx& c, const Wrapped* set, const DslInfo*, uint32_t binding, uint32_t elem, VkDescriptorType type, const Wrapped* res,
                       VkDeviceSize off, VkDeviceSize range) {
    test::g_storage_binds.push_back({set, c.push_layout, c.push_set, binding, elem, type, res, off, range});
}
const DslInfo* storage_layout_of(const UnwrapCtx&, const Wrapped*) { return test::g_dsl; }
void storage_slots_clear(const UnwrapCtx&, const Wrapped*, uint32_t binding, uint32_t elem, uint32_t n) { test::g_slots_cleared.push_back({binding, elem, n}); }
void note_storage_copy(const UnwrapCtx&, const VkCopyDescriptorSet& cp) { test::g_copies.push_back(cp); }
void note_bound_set(const Wrapped* set, uint32_t cmd_id) { test::g_bound.emplace_back(set, cmd_id); }
bool b_verify_redirect(VkBuffer wrapped, UnwrapCtx& c) {
    ++test::g_redirect_calls;
    if (!test::g_redirect_real) return false;
    c.redirect_from = as_wrapped(wrapped);
    c.redirect_real = test::g_redirect_real;
    return true;
}
void wrapped_priv_free(Wrapped*) {}
bool b_defer_destroy(const MirrorDevice*, const Deferred& e) {
    if (!test::g_defer_b) return false;
    test::g_deferred.push_back(e);
    return true;
}
VkCommandBuffer xfer_cb(CbState* st, uint32_t d) {
    if (test::g_xfer_hook) return test::g_xfer_hook(st, d);
    ++test::g_xfer_calls[d];
    return test::g_xfer_ok[d] ? test::g_xfer_cb[d] : VK_NULL_HANDLE;
}
void xfer_exec_secondaries(CbState*, uint32_t d, const VkCommandBuffer* app_cbs, uint32_t n) {
    test::g_xfer_exec.push_back({d, std::vector<VkCommandBuffer>(app_cbs, app_cbs + n)});
}
// Stage 2b P4: the results hooks are only called while g_afr_results is set, which no test of the generated code does.
void afr_why_first(uint32_t, uint32_t) {}
void afr_bufw_work_slow(CbState*, uint8_t, uint32_t) {}
void afr_bufw_xfer_slow(CbState*, VkBuffer, uint32_t) {}
void bufreg_storage_slow(const UnwrapCtx&, const Wrapped*, uint32_t, uint32_t, uint32_t, const void*, size_t) {}
void afr_query_slow(CbState*, VkQueryPool, uint32_t, uint32_t, afr::QueryOp, VkQueryResultFlags, uint32_t) {}
void afr_rb_copy(CbState*, VkBuffer, uint32_t, const VkBufferCopy*, uint32_t) {}
void afr_rb_copy2(CbState*, const VkCopyBufferInfo2*, uint32_t) {}
void afr_rb_image(CbState*, VkImage, VkBuffer, uint32_t, const VkBufferImageCopy*, uint32_t) {}
void afr_rb_image2(CbState*, const VkCopyImageToBufferInfo2*, uint32_t) {}
void afr_rb_query(CbState*, VkQueryPool, uint32_t, uint32_t, VkBuffer, VkDeviceSize, VkDeviceSize, VkQueryResultFlags, uint32_t) {}
void afr_rb_fill(CbState*, VkBuffer, VkDeviceSize, VkDeviceSize, uint32_t) {}
void afr_rb_update(CbState*, VkBuffer, VkDeviceSize, VkDeviceSize, uint32_t) {}
void afr_rb_marker(CbState*, VkBuffer, VkDeviceSize, uint32_t) {}
void afr_read_slow(CbState*, VkBuffer) {}
void afr_sets_slow(CbState*, const VkDescriptorSet*, uint32_t, uint32_t) {}
void afr_merge_secondary(CbState*, const CbState*) {}
// Stage 2b P10 (memory.cpp): g_cached_src stays false here, so the generated code never calls these.
void csrc_copy(CbState*, VkBuffer, uint32_t, const VkBufferCopy*) {}
void csrc_copy2(CbState*, const VkCopyBufferInfo2*) {}
void csrc_image(CbState*, VkBuffer, VkImage, uint32_t, const VkBufferImageCopy*) {}
void csrc_image2(CbState*, const VkCopyBufferToImageInfo2*) {}
void csrc_merge_secondary(CbState*, const CbState*) {}
// Stage 2b P6 (afr_depsync.cpp): CbState::dsync stays 0 here, so the generated code never calls these.
void dsync_rec_barriers(CbState*, uint32_t, const VkImageMemoryBarrier*) {}
void dsync_rec_dep_info(CbState*, uint32_t, const VkDependencyInfo*) {}
void dsync_rec_render_pass(CbState*, const VkRenderPassBeginInfo*) {}
void dsync_rec_execute(CbState*, uint32_t, const VkCommandBuffer*) {}
bool b_in_use(const MirrorDevice*) { return !test::g_b_out_of_use; }
void note_b_call(const MirrorDevice*) {
    if (test::g_b_out_of_use) ++test::g_b_calls_noted;
}

}  // namespace wdb::mirror
