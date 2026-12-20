// Pair mode: the command intercepts and the transfer twin (design 3.1, 4.1, 9.2; rulings 60, 73.4, 75 PMR-1, PMR-2, PMR-12, PMR-15;
// ruling 76c item 2). Each intercept notes what the command buffer holds in its PCb, calls the driver once for the application and,
// for a twin-class command outside a render scope, once more into the command buffer's twin.
// Draws, dispatches, binds other than pipelines, dynamic state and push constants are not intercepted: the application gets the
// driver's own pointers for them.
//
// Flags (pair_logic.h):
//   kPcRender    vkCmdBindPipeline, vkCmdBeginRendering*, vkCmdBeginRenderPass*, vkCmdClearAttachments
//   kPcBufwBind  vkCmdBindPipeline of a pipeline that may write a buffer (unknown pipelines count)      ruling 60 bufw_bind/draw/dispatch
//   kPcBufwDst   image-to-buffer copies, query-result copies and buffer markers into a buffer that is not host-visible   bufw_dst
//   kPcBufwXfb   vkCmdBeginTransformFeedbackEXT                                                                            bufw_xfb
//   kPcTs        vkCmdWriteTimestamp*, vkCmdResetQueryPool of a timestamp pool
//   kPcQuery     begin / end of queries, reset of a non-timestamp pool
//   kPcEvent     set / reset / wait events
//   kPcMarker    a buffer marker into host-visible memory
//   kPcHvDst     a transfer (or query-result copy) into host-visible memory, or into a buffer the layer does not know / not bound
//   kPcHvSet     vkCmdBindDescriptorSets(2) of a set with a storage (texel) buffer descriptor in host-visible memory, or push
//                descriptors with one (M1R-11; with a writing pipeline the command buffer may store into host-visible memory: hv_store)
//   kPcXfer      the twin holds commands
//   kPcDescBuf   round 12: descriptor buffers bound (vkCmdBindDescriptorBuffersEXT, vkCmdSetDescriptorBufferOffsets(2)EXT); also kPcHvSet
//                (the safe side: the layer cannot see what the application wrote into them)
//   secondaries' flags are ORed in at vkCmdExecuteCommands; a secondary without state makes the primary unknown (PMR-12)
//
// The twin (one per application command buffer, of its pool and level): every barrier, copy, blit, resolve, clear, fill and update
// recorded outside a render scope, with the application's arguments, except
//   - transfers into host-visible memory (one card writes shared memory: they are side effects) and into swapchain images (the
//     other card's copy of a swapchain image is never presented);
//   - query, timestamp, event and marker commands (73.6);
//   - vkCmdWaitEvents*: replaced by a pipeline barrier with the same barriers (PMR-15), so layouts move on both cards;
//   - legacy render passes are replayed EMPTY (their attachment layout transitions), as the two-device mode's xfer variant does;
//   - a secondary's twin is executed from the primary's twin (vkCmdExecuteCommands outside a render scope).
// The record path takes no lock: CbMap (thread-local cache) for the PCb, LfMap for buffers / images / pipelines / query pools, and the
// timing sums in the thread's own TStat. Nothing is allocated once a command buffer's twin exists.
#include <cstring>

#include "common/log.h"
#include "common/sigdefer.h"
#include "layer/pair/pair_diag.h"
#include "layer/pair/pair_internal.h"

namespace wdb::pair {
namespace {

enum class Dst : uint8_t { Twin, Side, Swap };

// WDB_PAIR_DIAG_WSET: the destination range a buffer copy's regions cover (the smallest offset to the largest end; none: the whole buffer)
struct Span {
    VkDeviceSize off = 0, size = VK_WHOLE_SIZE;
};
template <class R>
Span span_of(uint32_t n, const R* r) {
    Span s;
    if (!r || !n) return s;
    VkDeviceSize lo = ~VkDeviceSize(0), hi = 0;
    for (uint32_t i = 0; i < n; ++i) {
        lo = std::min<VkDeviceSize>(lo, r[i].dstOffset);
        hi = std::max<VkDeviceSize>(hi, r[i].dstOffset + r[i].size);
    }
    s.off = lo;
    s.size = hi - lo;
    return s;
}

struct Cb {
    Hit h;
    VkCommandBuffer cb;
    PCb* p = nullptr;
    TStat* ts = nullptr;
    uint64_t t0 = 0;
    explicit Cb(VkCommandBuffer c) : h(hit(c)), cb(c) {
        if (!h.pd) return;
        t0 = stamp(*h.pd);
        p = h.pd->t.cbs.find(reinterpret_cast<uintptr_t>(c));
    }
    void add(uint32_t f) {
        if (p) p->flags |= f;
    }
    // The layer's own part of the hook ends here (before the application's driver call).
    void done() {
        if (!t0) return;
        const uint64_t t1 = clk::ticks();
        ts = &tstat(*h.pd);
        ts->hook_ticks.store(ts->hook_ticks.load(std::memory_order_relaxed) + (t1 - t0), std::memory_order_relaxed);
        ts->hooks.store(ts->hooks.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    }
    const VkuDeviceDispatchTable& t() const { return h.dd->table; }
    // WDB_PAIR_DIAG_WSET: the recording's write-set notes (null: knob off, or no recording known)
    WsetCb* ws() const {
        if (!p || !h.pd->wset) return nullptr;
        if (!p->ws) p->ws = std::make_unique<WsetCb>();
        return p->ws.get();
    }
    bool outside() const { return p && p->rdepth == 0; }
    // P4-DIAG G (ghost mode only): notes a timestamp write / a reset of a timestamp pool for the replay stub (PCb::tsn); anything the stub
    // cannot represent makes the note unusable (the list is then kept whole)
    void ts_note(VkQueryPool q, uint32_t first, uint32_t n, uint64_t stage) {
        if (!p || !h.pd->ghost) return;
        if (p->secondary || p->rdepth || (stage >> 32) || p->tsn.size() >= PCb::kTsNoteCap) {
            p->tsn_bad = true;
            return;
        }
        PCb::TsNote e;
        e.pool = q;
        e.first = first;
        e.n = n;
        e.stage = static_cast<uint32_t>(stage);
        p->tsn.push_back(e);
    }
    // Stage 0 (SUBLIST-DESIGN.md 4.1): the class of the command about to be passed down (only with the class model on). Round 10
    // (WDB_PAIR_SPLIT=1): also hands the driver the class of a non-pipeline command where it changes (`twin`: the command goes into the
    // transfer twin, pair_logic.h split_npc)
    void cls(CKind k, bool dst_hv = false, bool twin = false);

    // Round 11 (R11-F2): the destination of this command is a buffer the layer does not know or sees unbound, or the info structure
    // is missing (split_npc then hands BOTH, not OWNER)
    bool unk = false;
    Dst buf_dst(VkBuffer b, Span s) { return buf_dst(b, s.off, s.size); }
    Dst buf_dst(VkBuffer b, VkDeviceSize off = 0, VkDeviceSize size = VK_WHOLE_SIZE) {
        const uint32_t v = h.pd->t.bufs.get(handle_key(b));
        unk = !v || !(v & kBufBound);
        const Dst d = (!v || !(v & kBufBound) || (v & kBufHv)) ? Dst::Side : Dst::Twin;
        if (d == Dst::Twin)
            if (WsetCb* w = ws()) h.pd->wset->xfer_buf(*w, handle_key(b), off, size);  // WDB_PAIR_DIAG_WSET
        if (d == Dst::Side && p && h.pd->diag_lists) diag_readback(*h.pd, *p, b, 0);  // WDB_PAIR_DIAG_LISTS: readback destinations
        return d;
    }
    Dst unknown_dst() {  // a transfer whose info structure is missing (the safe side: a side effect for the placement, BOTH for split)
        unk = true;
        return Dst::Side;
    }
    // Round 11 (PDev::track_q): note a query pool / an event this recording names (each once, uses ORed)
    static void note(std::vector<std::pair<uint64_t, uint8_t>>& v, uint64_t k, uint8_t use) {
        if (!k) return;
        for (auto& e : v)
            if (e.first == k) {
                e.second |= use;
                return;
            }
        v.emplace_back(k, use);
    }
    void qp(VkQueryPool q, uint8_t use) {
        if (p && h.pd->track_q) note(p->qps, handle_key(q), use);
    }
    // Round 13 (WDB_PAIR_QP_TS=1, pair_logic.h qp_cmd_both): the query command about to be classed is BOTH (a TIMESTAMP pool's)
    bool qts = false;
    void tsb(VkQueryPool q, bool ts_cmd) {
        const PDev& pd = *h.pd;
        qts = p && pd.qp_ts && qp_cmd_both(pd.t.qpools.get(handle_key(q)), true, pd.qp_ts_test, ts_cmd);
    }
    void ev(VkEvent e, uint8_t use) {
        if (p && h.pd->track_q) note(p->evs, handle_key(e), use);
    }
    Dst img_dst(VkImage i) const {
        const uint32_t v = h.pd->t.images.get(handle_key(i));
        if (v & kImgHv) return Dst::Side;
        if (v & kImgSwap) return Dst::Swap;
        if (WsetCb* w = ws()) h.pd->wset->xfer_img(*w, handle_key(i));  // WDB_PAIR_DIAG_WSET
        return Dst::Twin;  // device-local (images are created through the hook; an unknown one is taken as device-local)
    }
    // A transfer into `d`: a side effect (host-visible), left out (swapchain), or twin-class.
    bool xfer_to(Dst d) {
        if (!p) return false;
        if (d == Dst::Side) {
            p->flags |= kPcHvDst;
            ++p->hv_side;  // round 14
            return false;
        }
        if (d == Dst::Swap) {
            if (outside()) h.pd->c.twin_left_swap.fetch_add(1, std::memory_order_relaxed);
            if (h.pd->img_both) p->swap_w = true;  // WDB_PAIR_IMG_BOTH: this list writes a swapchain image (pair_EndCommandBuffer: img_flag)
            return false;
        }
        return outside();
    }

    // The twin exists and is begun in this recording (allocated at its first need, kept with the application's command buffer).
    bool ready() {
        PCb& q = *p;
        if (q.twin_bad) return false;
        if (q.twin_live) return true;
        DeviceData& dd = *h.dd;
        PDev& pd = *h.pd;
        const char* what = nullptr;
        if (!q.twin) {
            VkCommandBufferAllocateInfo ai{};
            ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
            ai.commandPool = q.pool;
            ai.level = q.secondary ? VK_COMMAND_BUFFER_LEVEL_SECONDARY : VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            ai.commandBufferCount = 1;
            VkCommandBuffer tw = VK_NULL_HANDLE;
            if (dd.table.AllocateCommandBuffers(dd.device, &ai, &tw) != VK_SUCCESS || !tw) {
                what = "allocate";
            } else {
                // a layer below this one finds its state through the dispatch key: the twin needs the loader's
                if (dd.set_loader_data) {
                    if (dd.set_loader_data(dd.device, tw) != VK_SUCCESS) what = "set_loader_data";
                } else {
                    *reinterpret_cast<void**>(tw) = *reinterpret_cast<void* const*>(dd.device);
                }
                if (what) dd.table.FreeCommandBuffers(dd.device, q.pool, 1, &tw);
                else {
                    q.twin = tw;
                    pd.c.twins_alloc.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
        if (!what) {
            VkCommandBufferInheritanceInfo inh{};
            inh.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO;
            VkCommandBufferBeginInfo bi{};
            bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
            bi.flags = q.begin_flags & ~static_cast<VkCommandBufferUsageFlags>(VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT);
            if (q.secondary) bi.pInheritanceInfo = &inh;
            if (dd.table.BeginCommandBuffer(q.twin, &bi) != VK_SUCCESS) what = "begin";
        }
        if (what) {
            q.twin_bad = true;
            pd.c.twin_fail.fetch_add(1, std::memory_order_relaxed);
            if (pd.twin_fail_lines.fetch_add(1) == 0)
                WDB_LOG_WARN("PAIR_TWIN_FAIL dev=D%u step=%s cb=%p: the command buffer has no twin; it runs on both cards (or pair mode turns off "
                             "if it has a side effect) (first time only)",
                             pd.index, what, static_cast<void*>(cb));
            return false;
        }
        q.twin_live = true;
        return true;
    }
    // Round 16 (WDB_PAIR_CF_OTHER=twinhv only: callers test pd->cfo_hv first): a copy into host-visible memory also goes into the twin when
    // pair_cfother.h cf_hv_to_twin says so (a known buffer destination, outside a render scope, after a buffer-writing pipeline was bound)
    template <class F>
    void hv_twin(bool buffer_dst, F&& f) {
        if (!p) return;
        if (cf_hv_to_twin(true, buffer_dst, unk, outside(), p->flags)) {
            twin(f);
            ++p->cfo_hv_in;
            h.pd->cfoc.hv_in.fetch_add(1, std::memory_order_relaxed);
        } else {
            ++p->cfo_hv_out;
        }
    }
    // Records one command into the twin (outside a render scope only: callers check).
    template <class F>
    void twin(F&& f) {
        if (!p || h.pd->solo || !ready()) return;  // round 5: WDB_PAIR_ONECARD=solo never needs a twin (nothing runs on the other card)
        const uint64_t a = t0 ? clk::ticks() : 0;
        f(p->twin);
        p->flags |= kPcXfer;
        ++p->twin_cmds;
        if (a) {
            const uint64_t b = clk::ticks();
            if (!ts) ts = &tstat(*h.pd);
            ts->twin_ticks.store(ts->twin_ticks.load(std::memory_order_relaxed) + (b - a), std::memory_order_relaxed);
            ts->twin_calls.store(ts->twin_calls.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
        } else {
            if (!ts) ts = &tstat(*h.pd);
            ts->twin_calls.store(ts->twin_calls.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
        }
    }
};

// ---- stage 0: the per-command class model (WDB_PAIR_SEGMODEL=1, WDB_PAIR_DIAG_SEGTIME=1; pair_logic.h cmd_class / SegState) -------------
// Called before the command goes down: SEGTIME's timestamp (a span ends here) must precede it in the command buffer. The pair mock's test
// entry (WDBPAIR_SEG=1 only) gets the class right before the command, so it pairs them in order.
void Cb::cls(CKind k, bool dst_hv, bool twin) {
    if (!p) return;
    PDev& pd = *h.pd;
    PCb& q = *p;
    // round 10 (sub-list stage 1): one compare; a driver call only where the class changes (BOTH at vkBeginCommandBuffer, as the driver's)
    if (pd.split_on()) {
        const CCls sc = cf_npc(pd.cfo_nohv, k, split_npc(k, dst_hv, twin, unk, qts, pd.img_both && !pd.img_promote));  // round 16: nohv hands ClearAttachments BOTH
        if (sc != CCls::None) {
            const uint32_t w = split_wire(sc, pd.split_wrong);
            if (w != q.split_cls) {
                q.split_cls = w;
                ++q.split_calls;
                pd.set_cls(cb, w);
            }
        }
    }
    if (!pd.segmodel) return;
    CmdIn in;
    in.kind = k;
    in.dst_hv = dst_hv;
    if (k == CKind::Draw || k == CKind::Dispatch || k == CKind::Trace) {
        const uint32_t v = q.seg_pipe[k == CKind::Draw ? 0 : k == CKind::Dispatch ? 1 : 2];
        in.pipe_known = v != 0;
        in.pipe_writes = (v & kPipeClassW) != 0;
        in.xfb = q.seg_xfb;
        in.cond = q.seg_cond > 0;
    }
    CmdOut o = cmd_class(in);
    if (pd.seg_wrong) {  // WDB_TEST_PAIR_SEG_WRONGCLASS=1: the negative control, every class inverted
        o.cls = invert(o.cls);
        if (o.work) o.span = seg_key(o.cls, k);
    }
    const uint8_t ended = q.seg.step(o, k, q.rdepth > 0, q.seg_qdepth > 0, q.seg_cond > 0);
    if (ended && q.seg_stamping) diag_seg_stamp(pd, q, cb, ended);
    if (pd.test_class) pd.test_class(cb, static_cast<uint32_t>(o.cls), static_cast<uint32_t>(k));
}
int seg_bp(VkPipelineBindPoint bp) {
    return bp == VK_PIPELINE_BIND_POINT_GRAPHICS ? 0 : bp == VK_PIPELINE_BIND_POINT_COMPUTE ? 1 : bp == VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR ? 2 : -1;
}

// ---- round 11 (REVIEW11 R11-F1): the pools of a recording at its vkEndCommandBuffer (pair_logic.h qp_blocks_split) ------------------
// The first frame a recording touching each pool ENDED (the age rule), and kQpWhole when its contents alone keep it whole on both cards.
// One lock-free read per pool; the writers' lock only when a bit is missing (a pool's first recordings, or a new taint).
void qp_end(PDev& pd, const PCb& q) {
    const SplitRb& rb = q.split_rb;
    const bool whole = qp_may_run_whole(q.flags, q.ntrace != 0, pd.split_rt, q.secondary, rb.valid, rb.split);
    const uint32_t seen = qp_seen_field(pd.frame.load(std::memory_order_relaxed));
    for (const auto& e : q.qps) {
        const bool w = whole || (e.second & kUseBoth);
        const uint32_t v = pd.t.qpools.get(e.first);
        if (!v) continue;  // not created through the hook (blocks a split: never seen)
        if (qp_exempt(v, pd.qp_ts, pd.qp_ts_test)) continue;  // round 13: a timestamp-only pool under WDB_PAIR_QP_TS=1 is not under the rule
        const bool need_seen = !(v & kQpSeenMask), need_whole = w && !(v & kQpWhole);
        if (!need_seen && !need_whole) continue;
        const uint32_t nv = pd.t.qpools.update(e.first, need_whole ? kQpWhole : 0u, kQpSeenMask, seen);
        if (need_whole && !(v & kQpWhole) && (nv & kQpWhole)) pd.c.sl_qp_taint_end.fetch_add(1, std::memory_order_relaxed);
    }
}

// ---- recording state ----------------------------------------------------------------------------------------------------------
VKAPI_ATTR VkResult VKAPI_CALL pair_BeginCommandBuffer(VkCommandBuffer cb, const VkCommandBufferBeginInfo* bi) {
    Cb c(cb);
    if (c.p) {
        if (c.h.pd->segtime) diag_seg_release(*c.h.pd, *c.p);  // stage 0: the previous recording's stamp chunks
        c.p->reset_recording();  // the twin is reset when it is begun (or with the pool)
        c.p->begin_flags = bi ? bi->flags : 0;
        // a secondary that continues a render pass is recorded inside a render scope
        if (c.p->secondary && bi && (bi->flags & VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT)) {
            c.p->rdepth = 1;
            c.p->flags |= kPcRender;
        }
    }
    c.done();
    const VkResult r = c.t().BeginCommandBuffer(cb, bi);
    if (r == VK_SUCCESS && c.p && c.h.pd->segtime) diag_seg_begin(*c.h.pd, *c.p, cb);  // stage 0 (SEGTIME): the first stamp
    return r;
}
// P4-DIAG G: the replay stub of a recording that wrote timestamps (ghost mode only): a command buffer of the application's pool (allocated at
// the first such recording, freed with the application's command buffer: pair_FreeCommandBuffers; the pool's own destruction frees it too)
// holding exactly the noted resets and timestamp writes, in order. Left unready (tsstub_ok false: the list is kept whole) on any failure.
void ts_stub_build(Cb& c) {
    PCb& q = *c.p;
    DeviceData& dd = *c.h.dd;
    const VkuDeviceDispatchTable& t = dd.table;
    if (!q.tsstub) {
        VkCommandBufferAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        ai.commandPool = q.pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        VkCommandBuffer st = VK_NULL_HANDLE;
        if (t.AllocateCommandBuffers(dd.device, &ai, &st) != VK_SUCCESS || !st) return;
        bool ok = true;
        if (dd.set_loader_data) ok = dd.set_loader_data(dd.device, st) == VK_SUCCESS;
        else *reinterpret_cast<void**>(st) = *reinterpret_cast<void* const*>(dd.device);
        if (!ok) {
            t.FreeCommandBuffers(dd.device, q.pool, 1, &st);
            return;
        }
        q.tsstub = st;
    }
    VkCommandBufferBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = q.begin_flags & ~static_cast<VkCommandBufferUsageFlags>(VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT);
    if (t.BeginCommandBuffer(q.tsstub, &bi) != VK_SUCCESS) return;
    for (const PCb::TsNote& e : q.tsn) {
        if (e.n) t.CmdResetQueryPool(q.tsstub, e.pool, e.first, e.n);
        else t.CmdWriteTimestamp(q.tsstub, static_cast<VkPipelineStageFlagBits>(e.stage), e.pool, e.first);
    }
    q.tsstub_ok = t.EndCommandBuffer(q.tsstub) == VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL pair_EndCommandBuffer(VkCommandBuffer cb) {
    Cb c(cb);
    if (c.p && c.p->seg_stamping) diag_seg_end(*c.h.pd, *c.p, cb);  // stage 0 (SEGTIME): the last stamp ends the open span
    if (c.p && c.p->twin_live && !c.p->twin_bad) {
        if (c.p->twin_rp) {  // the application ended its command buffer inside a render pass (invalid); close ours anyway
            c.t().CmdEndRenderPass(c.p->twin);
            c.p->twin_rp = false;
        }
        if (c.t().EndCommandBuffer(c.p->twin) != VK_SUCCESS) {
            c.p->twin_bad = true;
            c.h.pd->c.twin_fail.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (c.p && c.h.pd->ghost && !c.p->tsn.empty() && !c.p->tsn_bad) {
        if (ghost_stub_possible(c.p->flags)) ts_stub_build(c);
        else c.p->tsstub_skipped = true;  // (the common case: a list kept whole or run on both cards anyway)
    }  // P4-DIAG G
    if (c.p && c.h.pd->img_demote) {  // WDB_PAIR_IMG_OWNER (P3): the recording's own facts (secondaries' merged at ExecuteCommands)
        PDev& pd = *c.h.pd;
        c.p->flags = img_end(c.p->swap_w, c.p->flags, c.p->img);
        if (c.p->img.dem_binds) pd.c.img_demoted_binds.fetch_add(c.p->img.dem_binds, std::memory_order_relaxed);
        if (!c.p->secondary && !c.p->swap_w) {
            if (c.p->img.mixed()) pd.c.img_mixed_lists.fetch_add(1, std::memory_order_relaxed);
            else if (c.p->img.demoted && !(c.p->flags & kPcImgW)) pd.c.img_demoted_lists.fetch_add(1, std::memory_order_relaxed);
            else if (c.p->img.demoted && c.p->img.bare) pd.c.img_bare_lists.fetch_add(1, std::memory_order_relaxed);  // kept flagged only by a bare scope / clear
        }
        if (c.p->swap_w) pd.c.img_swap_kept.fetch_add(1, std::memory_order_relaxed);
    } else if (c.p && c.h.pd->img_both && c.p->swap_w) {  // WDB_PAIR_IMG_BOTH: a list that wrote a swapchain image keeps today's placement
        c.p->flags = img_flag(true, true, c.p->flags);
        c.h.pd->c.img_swap_kept.fetch_add(1, std::memory_order_relaxed);
    }
    c.done();
    const VkResult r = c.t().EndCommandBuffer(cb);
    // round 10 (WDB_PAIR_SPLIT=1): what the driver did with this recording's classes (primaries: a secondary is never split, reason 3)
    if (r == VK_SUCCESS && c.p && !c.p->secondary && c.h.pd->split_on()) {
        PDev& pd = *c.h.pd;
        union {
            VkPairCommandBufferInfoWDB i;
            unsigned char pad[256];  // a later driver's larger structure cannot write past it
        } u;
        std::memset(&u, 0, sizeof u);
        u.i.sType = VK_STRUCTURE_TYPE_PAIR_CMDBUF_INFO_WDB;
        SplitRb& rb = c.p->split_rb;
        rb = SplitRb{};
        if (pd.get_cb_info(cb, &u.i) == VK_SUCCESS) {
            rb.valid = true;
            rb.split = u.i.split != VK_FALSE;
            rb.reason = u.i.notSplitReason;
            rb.owner_work = u.i.ownerWork;
            rb.both_work = u.i.bothWork;
            rb.owner_writes = u.i.ownerWrites;
            rb.forced_both = u.i.forcedBoth;
            pd.c.sl_rb.fetch_add(1, std::memory_order_relaxed);
        } else {
            pd.c.sl_rb_fail.fetch_add(1, std::memory_order_relaxed);
        }
        if (c.p->split_calls) pd.c.sl_cls_calls.fetch_add(c.p->split_calls, std::memory_order_relaxed);
    }
    if (r == VK_SUCCESS && c.p && !c.p->qps.empty() && c.h.pd->split_on() && !c.h.pd->no_qpool_rule) qp_end(*c.h.pd, *c.p);  // round 11 (R11-F1)
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL pair_ResetCommandBuffer(VkCommandBuffer cb, VkCommandBufferResetFlags f) {
    Cb c(cb);
    if (c.p && c.h.pd->segtime) diag_seg_release(*c.h.pd, *c.p);
    if (c.p) c.p->reset_recording();
    c.done();
    return c.t().ResetCommandBuffer(cb, f);
}
VKAPI_ATTR void VKAPI_CALL pair_CmdExecuteCommands(VkCommandBuffer cb, uint32_t n, const VkCommandBuffer* secs) {
    Cb c(cb);
    constexpr uint32_t kMax = 64;
    VkCommandBuffer tw[kMax];
    uint32_t nt = 0;
    bool lost = false;
    if (c.p) {
        const bool out = c.outside();
        for (uint32_t i = 0; i < n; ++i) {
            PCb* s = c.h.pd->t.cbs.find(reinterpret_cast<uintptr_t>(secs[i]));
            c.p->flags = merge_secondary(c.p->flags, s != nullptr, s ? s->flags : 0);
            if (c.h.pd->ghost && s && (s->flags & kPcTs)) c.p->tsn_bad = true;  // P4-DIAG G: its timestamps are not in this recording's note
            if (s) {  // ruling 89d (and the diagnostics): the secondary's work counts for the primary
                c.p->ndisp += s->ndisp;
                c.p->ndraw += s->ndraw;
                c.p->as_build += s->as_build;  // round 5: the acceleration-structure work too (the flag came with merge_secondary)
                c.p->as_update += s->as_update;
                c.p->as_cmds += s->as_cmds;
                c.p->as_indirect += s->as_indirect;
                c.p->as_copy += s->as_copy;
                c.p->as_copy_mem += s->as_copy_mem;
                c.p->as_props += s->as_props;
                c.p->ntrace += s->ntrace;
                c.p->as_compact += s->as_compact;  // round 6
                c.p->as_props_compact += s->as_props_compact;
                c.p->as_hv += s->as_hv;
                c.p->as_ser_hv += s->as_ser_hv;
                c.p->as_addr_unknown += s->as_addr_unknown;
                c.p->hv_side += s->hv_side;  // round 14
                if (s->swap_w) c.p->swap_w = true;  // WDB_PAIR_IMG_BOTH (only ever set with the knob)
                if (c.h.pd->img_demote) c.p->img.merge(s->img);  // WDB_PAIR_IMG_OWNER (P3)
                c.p->gw_rb += s->gw_rb;
                if (s->ws)  // WDB_PAIR_DIAG_WSET
                    if (WsetCb* w = c.ws()) w->merge(*s->ws);
                if (c.h.pd->track_q) {  // round 11: the secondary's pools and events, its host-visible image / transform-feedback writes
                    for (const auto& e : s->qps) Cb::note(c.p->qps, e.first, e.second);
                    for (const auto& e : s->evs) Cb::note(c.p->evs, e.first, e.second);
                    c.p->hv_img += s->hv_img;
                    c.p->xfb_hv += s->xfb_hv;
                }
                if (c.h.pd->segmodel) {  // stage 0: the secondary's class counts belong to the list
                    SegState& a = c.p->seg;
                    const SegState& b = s->seg;
                    for (size_t k = 0; k < static_cast<size_t>(CKind::kCount); ++k)
                        for (size_t j = 0; j < 3; ++j) a.n[k][j] += b.n[k][j];
                    a.changes += b.changes;
                    a.changes_any += b.changes_any;
                    a.in_render_changes += b.in_render_changes;
                    a.in_query_changes += b.in_query_changes;
                    a.in_cond_changes += b.in_cond_changes;
                    for (size_t j = 0; j < 3; ++j) a.runs[j] += b.runs[j];
                    a.forced += b.forced;
                    a.undecided += b.undecided;
                    a.side_both += b.side_both;
                    a.bufw_owner += b.bufw_owner;
                }
            }
            if (!s || !out || !s->twin_live || s->twin_cmds == 0) continue;
            if (s->twin_bad || nt == kMax) lost = true;
            else tw[nt++] = s->twin;
        }
        if (lost) c.p->twin_bad = true;  // a secondary's twin could not be carried: the primary is treated as having no twin
        c.cls(CKind::ExecSec);
    }
    c.done();
    c.t().CmdExecuteCommands(cb, n, secs);
    if (nt && !lost) {
        c.twin([&](VkCommandBuffer t) { c.t().CmdExecuteCommands(t, nt, tw); });
        c.h.pd->c.twin_sec_exec.fetch_add(nt, std::memory_order_relaxed);
    }
}

// ---- descriptor binds (M1R-11) --------------------------------------------------------------------------------------------------
void bind_sets(Cb& c, VkPipelineBindPoint bp, uint32_t first, uint32_t n, const VkDescriptorSet* sets) {
    if (sets)
        if (WsetCb* w = c.ws())  // WDB_PAIR_DIAG_WSET: resolved at submit
            for (uint32_t i = 0; i < n; ++i) w->add_set(handle_key(sets[i]));
    if (c.p && c.h.pd->diag_lists && sets) diag_bind_sets(*c.h.pd, *c.p, bp, first, n, sets);
    if (c.p && c.h.pd->xwait && sets && !c.p->hv_img)  // round 11 (R10B-L3): a storage image in host-visible memory may be written
        for (uint32_t i = 0; i < n; ++i)
            if (c.h.pd->t.dsets.get(handle_key(sets[i])) & kDsHvImg) {
                ++c.p->hv_img;
                break;
            }
    if (!c.p || (c.p->flags & kPcHvSet)) return;
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t v = c.h.pd->t.dsets.get(handle_key(sets[i]));
        if (sets[i] && (!v || (v & kDsHv))) {  // a set the layer never saw allocated counts (the safe side)
            c.add(kPcHvSet);
            return;
        }
    }
}
VKAPI_ATTR void VKAPI_CALL pair_CmdBindDescriptorSets(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout l, uint32_t first, uint32_t n,
                                                      const VkDescriptorSet* sets, uint32_t nd, const uint32_t* dyn) {
    Cb c(cb);
    bind_sets(c, bp, first, n, sets);
    c.done();
    c.t().CmdBindDescriptorSets(cb, bp, l, first, n, sets, nd, dyn);
}
VKAPI_ATTR void VKAPI_CALL pair_CmdBindDescriptorSets2(VkCommandBuffer cb, const VkBindDescriptorSetsInfo* bi) {
    Cb c(cb);
    if (bi)
        bind_sets(c, (bi->stageFlags & VK_SHADER_STAGE_COMPUTE_BIT) ? VK_PIPELINE_BIND_POINT_COMPUTE : VK_PIPELINE_BIND_POINT_GRAPHICS, bi->firstSet,
                  bi->descriptorSetCount, bi->pDescriptorSets);
    c.done();
    c.t().CmdBindDescriptorSets2(cb, bi);
}
VKAPI_ATTR void VKAPI_CALL pair_CmdBindDescriptorSets2KHR(VkCommandBuffer cb, const VkBindDescriptorSetsInfo* bi) {
    Cb c(cb);
    if (bi)
        bind_sets(c, (bi->stageFlags & VK_SHADER_STAGE_COMPUTE_BIT) ? VK_PIPELINE_BIND_POINT_COMPUTE : VK_PIPELINE_BIND_POINT_GRAPHICS, bi->firstSet,
                  bi->descriptorSetCount, bi->pDescriptorSets);
    c.done();
    c.t().CmdBindDescriptorSets2KHR(cb, bi);
}
void push_writes(Cb& c, uint32_t n, const VkWriteDescriptorSet* w) {
    if (w)
        if (WsetCb* ws = c.ws()) c.h.pd->wset->push_writes(*ws, n, w);  // WDB_PAIR_DIAG_WSET
    if (c.p && c.h.pd->diag_lists && w) diag_push_writes(*c.h.pd, *c.p, n, w);
    if (c.p && c.h.pd->xwait && w && !c.p->hv_img)  // round 11 (R10B-L3)
        for (uint32_t i = 0; i < n; ++i)
            if (write_hv_img(*c.h.pd, w[i])) {
                ++c.p->hv_img;
                break;
            }
    if (!c.p || (c.p->flags & kPcHvSet)) return;
    for (uint32_t i = 0; i < n; ++i)
        if (write_hv(*c.h.pd, w[i])) {
            c.add(kPcHvSet);
            return;
        }
}
VKAPI_ATTR void VKAPI_CALL pair_CmdPushDescriptorSetKHR(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout l, uint32_t set, uint32_t n,
                                                        const VkWriteDescriptorSet* w) {
    Cb c(cb);
    push_writes(c, n, w);
    c.done();
    c.t().CmdPushDescriptorSetKHR(cb, bp, l, set, n, w);
}
VKAPI_ATTR void VKAPI_CALL pair_CmdPushDescriptorSet(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout l, uint32_t set, uint32_t n,
                                                     const VkWriteDescriptorSet* w) {
    Cb c(cb);
    push_writes(c, n, w);
    c.done();
    c.t().CmdPushDescriptorSet(cb, bp, l, set, n, w);
}
VKAPI_ATTR void VKAPI_CALL pair_CmdPushDescriptorSetWithTemplateKHR(VkCommandBuffer cb, VkDescriptorUpdateTemplate t, VkPipelineLayout l, uint32_t set,
                                                                    const void* data) {
    Cb c(cb);
    if (WsetCb* w = c.ws()) wset_template(*c.h.pd, handle_key(t), data, 0, w);  // WDB_PAIR_DIAG_WSET
    if (c.p && !(c.p->flags & kPcHvSet) && template_hv(*c.h.pd, handle_key(t), data)) c.add(kPcHvSet);
    if (c.p && c.h.pd->xwait && !c.p->hv_img && template_hv_img(*c.h.pd, handle_key(t), data)) ++c.p->hv_img;  // round 11 (R10B-L3)
    c.done();
    c.t().CmdPushDescriptorSetWithTemplateKHR(cb, t, l, set, data);
}
VKAPI_ATTR void VKAPI_CALL pair_CmdPushDescriptorSetWithTemplate(VkCommandBuffer cb, VkDescriptorUpdateTemplate t, VkPipelineLayout l, uint32_t set,
                                                                 const void* data) {
    Cb c(cb);
    if (WsetCb* w = c.ws()) wset_template(*c.h.pd, handle_key(t), data, 0, w);  // WDB_PAIR_DIAG_WSET
    if (c.p && !(c.p->flags & kPcHvSet) && template_hv(*c.h.pd, handle_key(t), data)) c.add(kPcHvSet);
    if (c.p && c.h.pd->xwait && !c.p->hv_img && template_hv_img(*c.h.pd, handle_key(t), data)) ++c.p->hv_img;  // round 11 (R10B-L3)
    c.done();
    c.t().CmdPushDescriptorSetWithTemplate(cb, t, l, set, data);
}
// the maintenance6 forms
VKAPI_ATTR void VKAPI_CALL pair_CmdPushDescriptorSet2KHR(VkCommandBuffer cb, const VkPushDescriptorSetInfo* pi) {
    Cb c(cb);
    if (pi) push_writes(c, pi->descriptorWriteCount, pi->pDescriptorWrites);
    c.done();
    c.t().CmdPushDescriptorSet2KHR(cb, pi);
}
VKAPI_ATTR void VKAPI_CALL pair_CmdPushDescriptorSet2(VkCommandBuffer cb, const VkPushDescriptorSetInfo* pi) {
    Cb c(cb);
    if (pi) push_writes(c, pi->descriptorWriteCount, pi->pDescriptorWrites);
    c.done();
    c.t().CmdPushDescriptorSet2(cb, pi);
}
VKAPI_ATTR void VKAPI_CALL pair_CmdPushDescriptorSetWithTemplate2KHR(VkCommandBuffer cb, const VkPushDescriptorSetWithTemplateInfo* pi) {
    Cb c(cb);
    if (pi)
        if (WsetCb* w = c.ws()) wset_template(*c.h.pd, handle_key(pi->descriptorUpdateTemplate), pi->pData, 0, w);  // WDB_PAIR_DIAG_WSET
    if (pi && c.p && !(c.p->flags & kPcHvSet) && template_hv(*c.h.pd, handle_key(pi->descriptorUpdateTemplate), pi->pData)) c.add(kPcHvSet);
    if (pi && c.p && c.h.pd->xwait && !c.p->hv_img && template_hv_img(*c.h.pd, handle_key(pi->descriptorUpdateTemplate), pi->pData)) ++c.p->hv_img;
    c.done();
    c.t().CmdPushDescriptorSetWithTemplate2KHR(cb, pi);
}
VKAPI_ATTR void VKAPI_CALL pair_CmdPushDescriptorSetWithTemplate2(VkCommandBuffer cb, const VkPushDescriptorSetWithTemplateInfo* pi) {
    Cb c(cb);
    if (pi)
        if (WsetCb* w = c.ws()) wset_template(*c.h.pd, handle_key(pi->descriptorUpdateTemplate), pi->pData, 0, w);  // WDB_PAIR_DIAG_WSET
    if (pi && c.p && !(c.p->flags & kPcHvSet) && template_hv(*c.h.pd, handle_key(pi->descriptorUpdateTemplate), pi->pData)) c.add(kPcHvSet);
    if (pi && c.p && c.h.pd->xwait && !c.p->hv_img && template_hv_img(*c.h.pd, handle_key(pi->descriptorUpdateTemplate), pi->pData)) ++c.p->hv_img;
    c.done();
    c.t().CmdPushDescriptorSetWithTemplate2(cb, pi);
}

// ---- round 12 (M11-EXTENSIONS.md): descriptor buffers (VK_EXT_descriptor_buffer, shown only with WDB_PAIR_SHOW=descriptor_buffer) --------
// The application writes descriptors into its own buffers (vkGetDescriptorEXT + a memcpy, or GPU copies), so vkUpdateDescriptorSets no
// longer tells the layer which buffers or images a bound pipeline reaches. What still holds rests on the pipeline's SPIR-V alone: whether it
// may write a buffer (kPcBufwBind, the split classes, kPcAddrStore). What falls back to the safe side: a recording that binds descriptor
// buffers is taken to hold a storage-buffer descriptor in host-visible memory (kPcHvSet, as a set the layer never saw allocated), so with a
// buffer-writing pipeline it is a side-effect list (hv_store: one writer, or written by both cards under WDB_PAIR_CONFLICT=all, ruling G1);
// under WDB_PAIR_XWAIT its storage-image writes count as host-visible-image writes while any host-visible image lives (pair_submit.cpp
// l34_count). Offsets and binds set the same marks (a secondary binds its own: descriptor-buffer state is not inherited). Embedded samplers
// are samplers only: counted.
void desc_buf(Cb& c) {
    if (!c.p) return;
    c.p->flags |= kPcDescBuf | (c.h.pd->no_db_rule ? 0u : kPcHvSet);  // WDB_TEST_PAIR_NO_DB_RULE=1: the negative control (kPcDescBuf only)
}
VKAPI_ATTR void VKAPI_CALL pair_CmdBindDescriptorBuffersEXT(VkCommandBuffer cb, uint32_t n, const VkDescriptorBufferBindingInfoEXT* bi) {
    Cb c(cb);
    desc_buf(c);
    if (c.p) c.h.pd->c.db_binds.fetch_add(1, std::memory_order_relaxed);
    c.done();
    c.t().CmdBindDescriptorBuffersEXT(cb, n, bi);
}
VKAPI_ATTR void VKAPI_CALL pair_CmdSetDescriptorBufferOffsetsEXT(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout l, uint32_t first, uint32_t n,
                                                                const uint32_t* idx, const VkDeviceSize* off) {
    Cb c(cb);
    desc_buf(c);
    if (c.p) c.h.pd->c.db_offsets.fetch_add(1, std::memory_order_relaxed);
    c.done();
    c.t().CmdSetDescriptorBufferOffsetsEXT(cb, bp, l, first, n, idx, off);
}
VKAPI_ATTR void VKAPI_CALL pair_CmdSetDescriptorBufferOffsets2EXT(VkCommandBuffer cb, const VkSetDescriptorBufferOffsetsInfoEXT* i) {
    Cb c(cb);
    desc_buf(c);
    if (c.p) c.h.pd->c.db_offsets.fetch_add(1, std::memory_order_relaxed);
    c.done();
    c.t().CmdSetDescriptorBufferOffsets2EXT(cb, i);
}
VKAPI_ATTR void VKAPI_CALL pair_CmdBindDescriptorBufferEmbeddedSamplersEXT(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout l, uint32_t set) {
    Cb c(cb);
    if (c.p) c.h.pd->c.db_samplers.fetch_add(1, std::memory_order_relaxed);
    c.done();
    c.t().CmdBindDescriptorBufferEmbeddedSamplersEXT(cb, bp, l, set);
}
VKAPI_ATTR void VKAPI_CALL pair_CmdBindDescriptorBufferEmbeddedSamplers2EXT(VkCommandBuffer cb, const VkBindDescriptorBufferEmbeddedSamplersInfoEXT* i) {
    Cb c(cb);
    if (c.p) c.h.pd->c.db_samplers.fetch_add(1, std::memory_order_relaxed);
    c.done();
    c.t().CmdBindDescriptorBufferEmbeddedSamplers2EXT(cb, i);
}

// ---- render work, legacy render passes (replayed empty in the twin) --------------------------------------------------------------
VKAPI_ATTR void VKAPI_CALL pair_CmdBindPipeline(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipeline pipe) {
    Cb c(cb);
    if (c.p) {
        const uint32_t v = c.h.pd->t.pipes.get(handle_key(pipe));
        c.add(kPcRender | ((!v || (v & kPipeWrites)) ? kPcBufwBind : 0u));
        if (c.h.pd->img_both && (bp == VK_PIPELINE_BIND_POINT_GRAPHICS || bp == VK_PIPELINE_BIND_POINT_COMPUTE)) {  // WDB_PAIR_IMG_BOTH
            // WDB_PAIR_IMG_OWNER (P3): a demoted pipeline's bind sets nothing (the recording's facts decide at its end); no list: P2's rule
            // WDB_PAIR_IMG_PROMOTE: only a promoted pipeline's bind sets it
            if (c.h.pd->img_promote) {
                if (v & kPipeImgOwn) c.add(kPcImgW);
            } else if (!c.h.pd->img_demote || c.p->img.bind((v & kPipeImgOwn) != 0, bp == VK_PIPELINE_BIND_POINT_GRAPHICS)) c.add(kPcImgW);
        }
        if (c.h.pd->xwait && (!v || (v & kPipeAddr))) c.add(kPcAddrStore);  // round 8 (row 12): only WDB_PAIR_XWAIT reads it
        if (c.h.pd->segmodel)  // stage 0: the bound pipeline per bind point (its bits: kPipeClassW for the class model)
            if (const int i = seg_bp(bp); i >= 0) c.p->seg_pipe[i] = v;
        if (c.h.pd->diag) diag_bind_pipeline(*c.h.pd, *c.p, bp, pipe);  // WDB_PAIR_DIAG_*: the list's signature
        if (WsetCb* w = c.ws()) w->writer = w->writer || !v || (v & (kPipeWrites | kPipeClassW));  // WDB_PAIR_DIAG_WSET
        if (c.h.pd->po_rec) po_bind(*c.h.pd, *c.p, bp, pipe, v);  // round 19: the buffer-writing pipelines of the recording
    }
    c.done();
    c.t().CmdBindPipeline(cb, bp, pipe);
}
void open_scope(Cb& c) {
    if (c.p) {
        c.p->flags |= kPcRender;
        ++c.p->rdepth;
    }
}
// Round 11 (REVIEW10B R10B-L3, WDB_PAIR_XWAIT only): a render target (or resolve target) in host-visible memory (counted, never marked)
void rt_hv(Cb& c, const VkRenderingInfo* ri) {
    if (!c.p || !c.h.pd->xwait || !ri) return;
    const PDev& pd = *c.h.pd;
    bool hv = false;
    for (uint32_t i = 0; i < ri->colorAttachmentCount && ri->pColorAttachments && !hv; ++i)
        hv = iview_hv(pd, ri->pColorAttachments[i].imageView) || iview_hv(pd, ri->pColorAttachments[i].resolveImageView);
    for (const VkRenderingAttachmentInfo* a : {ri->pDepthAttachment, ri->pStencilAttachment})
        if (a && !hv) hv = iview_hv(pd, a->imageView) || iview_hv(pd, a->resolveImageView);
    if (hv) ++c.p->hv_img;
}
void rp_hv(Cb& c, const VkRenderPassBeginInfo* bi) {
    if (!c.p || !c.h.pd->xwait || !bi) return;
    const PDev& pd = *c.h.pd;
    bool hv = (pd.t.fbs.get(handle_key(bi->framebuffer)) & kFbHv) != 0;
    for (const auto* x = static_cast<const VkBaseInStructure*>(bi->pNext); x && !hv; x = x->pNext)
        if (x->sType == VK_STRUCTURE_TYPE_RENDER_PASS_ATTACHMENT_BEGIN_INFO) {  // an imageless framebuffer
            const auto* ab = reinterpret_cast<const VkRenderPassAttachmentBeginInfo*>(x);
            for (uint32_t i = 0; i < ab->attachmentCount && ab->pAttachments && !hv; ++i) hv = iview_hv(pd, ab->pAttachments[i]);
        }
    if (hv) ++c.p->hv_img;
}
// WDB_PAIR_IMG_BOTH (SN2-IMAGE-STATE-PLAN.md P2; only called with the knob): a render scope writes images, so the list gets kPcImgW, unless a
// view is a swapchain image's: the recording then keeps today's placement (swap_w; pair_EndCommandBuffer drops kPcImgW from the whole list).
bool iview_swap(const PDev& pd, VkImageView v) { return v && (pd.t.iviews.get(handle_key(v)) & kIvSwap) != 0; }
void img_rendering(Cb& c, const VkRenderingInfo* ri) {
    if (!c.p) return;
    const PDev& pd = *c.h.pd;
    bool swap = false, clears = false;  // clears (P3): a CLEAR load op or a resolve: the scope writes images without a draw
    if (ri) {
        for (uint32_t i = 0; i < ri->colorAttachmentCount && ri->pColorAttachments && !swap; ++i) {
            swap = iview_swap(pd, ri->pColorAttachments[i].imageView) || iview_swap(pd, ri->pColorAttachments[i].resolveImageView);
            clears = clears || ri->pColorAttachments[i].loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR || ri->pColorAttachments[i].resolveMode != VK_RESOLVE_MODE_NONE;
        }
        for (const VkRenderingAttachmentInfo* a : {ri->pDepthAttachment, ri->pStencilAttachment})
            if (a) {
                if (!swap) swap = iview_swap(pd, a->imageView) || iview_swap(pd, a->resolveImageView);
                clears = clears || a->loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR || a->resolveMode != VK_RESOLVE_MODE_NONE;
            }
    }
    if (swap) c.p->swap_w = true;
    else if (pd.img_promote) return;  // WDB_PAIR_IMG_PROMOTE: a pipeline-less image write is ignored
    else if (pd.img_demote) c.p->img.open_scope(clears);  // P3: kPcImgW only if the scope turns out to have no pipeline (ImgDem::close_scope)
    else c.p->flags |= kPcImgW;
}
void img_renderpass(Cb& c, const VkRenderPassBeginInfo* bi) {
    if (!c.p) return;
    const PDev& pd = *c.h.pd;
    bool swap = false;
    if (bi) {
        swap = (pd.t.fbs.get(handle_key(bi->framebuffer)) & kFbSwap) != 0;
        for (const auto* x = static_cast<const VkBaseInStructure*>(bi->pNext); x && !swap; x = x->pNext)
            if (x->sType == VK_STRUCTURE_TYPE_RENDER_PASS_ATTACHMENT_BEGIN_INFO) {  // an imageless framebuffer
                const auto* ab = reinterpret_cast<const VkRenderPassAttachmentBeginInfo*>(x);
                for (uint32_t i = 0; i < ab->attachmentCount && ab->pAttachments && !swap; ++i) swap = iview_swap(pd, ab->pAttachments[i]);
            }
    }
    if (swap) c.p->swap_w = true;
    else if (pd.img_promote) return;  // WDB_PAIR_IMG_PROMOTE: a pipeline-less image write is ignored
    else if (pd.img_demote) c.p->img.open_scope(true);  // P3: a legacy pass counts as clearing (strict: it needs a bind of its own, ImgDem::close_scope)
    else c.p->flags |= kPcImgW;
}
void close_scope(Cb& c) {
    if (c.p && c.h.pd->img_demote) c.p->img.close_scope();  // WDB_PAIR_IMG_OWNER (P3)
    if (c.p && c.p->rdepth) --c.p->rdepth;
    if (c.p && c.p->rdepth == 0) c.p->seg_rp_nostamp = false;
}
// SEGTIME: a timestamp inside a render pass instance with multiview takes one query per view; inside a legacy render pass the layer does
// not know the views: no stamp there (the change is counted, its span merges with the next)
void seg_scope(Cb& c, bool nostamp) {
    if (c.p && c.h.pd->segtime && nostamp) c.p->seg_rp_nostamp = true;
}
VKAPI_ATTR void VKAPI_CALL pair_CmdBeginRendering(VkCommandBuffer cb, const VkRenderingInfo* ri) {
    Cb c(cb);
    open_scope(c);
    rt_hv(c, ri);
    if (c.h.pd && c.h.pd->img_both) img_rendering(c, ri);
    seg_scope(c, !ri || ri->viewMask != 0);
    c.done();
    c.t().CmdBeginRendering(cb, ri);
}
VKAPI_ATTR void VKAPI_CALL pair_CmdBeginRenderingKHR(VkCommandBuffer cb, const VkRenderingInfo* ri) {
    Cb c(cb);
    open_scope(c);
    rt_hv(c, ri);
    if (c.h.pd && c.h.pd->img_both) img_rendering(c, ri);
    seg_scope(c, !ri || ri->viewMask != 0);
    c.done();
    c.t().CmdBeginRenderingKHR(cb, ri);
}
VKAPI_ATTR void VKAPI_CALL pair_CmdEndRendering(VkCommandBuffer cb) {
    Cb c(cb);
    close_scope(c);
    c.done();
    c.t().CmdEndRendering(cb);
}
VKAPI_ATTR void VKAPI_CALL pair_CmdEndRenderingKHR(VkCommandBuffer cb) {
    Cb c(cb);
    close_scope(c);
    c.done();
    c.t().CmdEndRenderingKHR(cb);
}
// Round 12 (VK_KHR_maintenance10, shown only with WDB_PAIR_SHOW=maintenance10; VK_EXT_fragment_density_map_offset's EXT form): a render
// scope ended by vkCmdEndRendering2 must close the layer's scope too, or every later transfer of the recording would be taken as inside a
// render scope (never twinned: an upload lost on the other card) and SEGTIME would stop stamping.
VKAPI_ATTR void VKAPI_CALL pair_CmdEndRendering2KHR(VkCommandBuffer cb, const VkRenderingEndInfoKHR* ei) {
    Cb c(cb);
    close_scope(c);
    if (c.p) c.h.pd->c.er2.fetch_add(1, std::memory_order_relaxed);
    c.done();
    c.t().CmdEndRendering2KHR(cb, ei);
}
VKAPI_ATTR void VKAPI_CALL pair_CmdEndRendering2EXT(VkCommandBuffer cb, const VkRenderingEndInfoKHR* ei) {
    Cb c(cb);
    close_scope(c);
    if (c.p) c.h.pd->c.er2.fetch_add(1, std::memory_order_relaxed);
    c.done();
    c.t().CmdEndRendering2EXT(cb, ei);
}
// Legacy render passes: the twin replays begin / next subpass / end with nothing inside, so the other card's copies of the
// attachments take the render pass's layout transitions too (loadOp CLEAR clears that card's copy: harmless, it is not current there).
VKAPI_ATTR void VKAPI_CALL pair_CmdBeginRenderPass(VkCommandBuffer cb, const VkRenderPassBeginInfo* bi, VkSubpassContents s) {
    Cb c(cb);
    const bool out = c.outside();
    open_scope(c);
    rp_hv(c, bi);
    if (c.h.pd && c.h.pd->img_both) img_renderpass(c, bi);
    seg_scope(c, true);
    c.done();
    c.t().CmdBeginRenderPass(cb, bi, s);
    if (out)
        c.twin([&](VkCommandBuffer t) {
            c.t().CmdBeginRenderPass(t, bi, VK_SUBPASS_CONTENTS_INLINE);
            c.p->twin_rp = true;
            c.h.pd->c.twin_rp.fetch_add(1, std::memory_order_relaxed);
        });
}
void begin_rp2(Cb& c, VkCommandBuffer cb, const VkRenderPassBeginInfo* bi, const VkSubpassBeginInfo* si,
               PFN_vkCmdBeginRenderPass2 VkuDeviceDispatchTable::*fn) {
    const bool out = c.outside();
    open_scope(c);
    rp_hv(c, bi);
    if (c.h.pd && c.h.pd->img_both) img_renderpass(c, bi);
    seg_scope(c, true);
    c.done();
    (c.t().*fn)(cb, bi, si);
    if (out)
        c.twin([&](VkCommandBuffer t) {
            VkSubpassBeginInfo s2{};
            s2.sType = VK_STRUCTURE_TYPE_SUBPASS_BEGIN_INFO;
            s2.contents = VK_SUBPASS_CONTENTS_INLINE;
            (c.t().*fn)(t, bi, &s2);
            c.p->twin_rp = true;
            c.h.pd->c.twin_rp.fetch_add(1, std::memory_order_relaxed);
        });
}
VKAPI_ATTR void VKAPI_CALL pair_CmdBeginRenderPass2(VkCommandBuffer cb, const VkRenderPassBeginInfo* bi, const VkSubpassBeginInfo* si) {
    Cb c(cb);
    begin_rp2(c, cb, bi, si, &VkuDeviceDispatchTable::CmdBeginRenderPass2);
}
VKAPI_ATTR void VKAPI_CALL pair_CmdBeginRenderPass2KHR(VkCommandBuffer cb, const VkRenderPassBeginInfo* bi, const VkSubpassBeginInfo* si) {
    Cb c(cb);
    begin_rp2(c, cb, bi, si, &VkuDeviceDispatchTable::CmdBeginRenderPass2KHR);
}
VKAPI_ATTR void VKAPI_CALL pair_CmdNextSubpass(VkCommandBuffer cb, VkSubpassContents s) {
    Cb c(cb);
    c.done();
    c.t().CmdNextSubpass(cb, s);
    if (c.p && c.p->twin_rp && c.p->twin_live) {
        c.t().CmdNextSubpass(c.p->twin, VK_SUBPASS_CONTENTS_INLINE);
        ++c.p->twin_cmds;
    }
}
void next_sp2(Cb& c, VkCommandBuffer cb, const VkSubpassBeginInfo* si, const VkSubpassEndInfo* ei, PFN_vkCmdNextSubpass2 VkuDeviceDispatchTable::*fn) {
    c.done();
    (c.t().*fn)(cb, si, ei);
    if (c.p && c.p->twin_rp && c.p->twin_live) {
        VkSubpassBeginInfo s2{};
        s2.sType = VK_STRUCTURE_TYPE_SUBPASS_BEGIN_INFO;
        s2.contents = VK_SUBPASS_CONTENTS_INLINE;
        VkSubpassEndInfo e2{};
        e2.sType = VK_STRUCTURE_TYPE_SUBPASS_END_INFO;
        (c.t().*fn)(c.p->twin, &s2, &e2);
        ++c.p->twin_cmds;
    }
}
VKAPI_ATTR void VKAPI_CALL pair_CmdNextSubpass2(VkCommandBuffer cb, const VkSubpassBeginInfo* si, const VkSubpassEndInfo* ei) {
    Cb c(cb);
    next_sp2(c, cb, si, ei, &VkuDeviceDispatchTable::CmdNextSubpass2);
}
VKAPI_ATTR void VKAPI_CALL pair_CmdNextSubpass2KHR(VkCommandBuffer cb, const VkSubpassBeginInfo* si, const VkSubpassEndInfo* ei) {
    Cb c(cb);
    next_sp2(c, cb, si, ei, &VkuDeviceDispatchTable::CmdNextSubpass2KHR);
}
// Closes the twin's replayed render pass when the application's closes (rdepth back to 0).
bool rp_end_twin(Cb& c) {
    close_scope(c);
    if (!c.p || !c.p->twin_rp || c.p->rdepth != 0) return false;
    c.p->twin_rp = false;
    return c.p->twin_live && !c.p->twin_bad;
}
VKAPI_ATTR void VKAPI_CALL pair_CmdEndRenderPass(VkCommandBuffer cb) {
    Cb c(cb);
    const bool tw = rp_end_twin(c);
    c.done();
    c.t().CmdEndRenderPass(cb);
    if (tw) {
        c.t().CmdEndRenderPass(c.p->twin);
        ++c.p->twin_cmds;
    }
}
void end_rp2(Cb& c, VkCommandBuffer cb, const VkSubpassEndInfo* ei, PFN_vkCmdEndRenderPass2 VkuDeviceDispatchTable::*fn) {
    const bool tw = rp_end_twin(c);
    c.done();
    (c.t().*fn)(cb, ei);
    if (tw) {
        VkSubpassEndInfo e2{};
        e2.sType = VK_STRUCTURE_TYPE_SUBPASS_END_INFO;
        (c.t().*fn)(c.p->twin, &e2);
        ++c.p->twin_cmds;
    }
}
VKAPI_ATTR void VKAPI_CALL pair_CmdEndRenderPass2(VkCommandBuffer cb, const VkSubpassEndInfo* ei) {
    Cb c(cb);
    end_rp2(c, cb, ei, &VkuDeviceDispatchTable::CmdEndRenderPass2);
}
VKAPI_ATTR void VKAPI_CALL pair_CmdEndRenderPass2KHR(VkCommandBuffer cb, const VkSubpassEndInfo* ei) {
    Cb c(cb);
    end_rp2(c, cb, ei, &VkuDeviceDispatchTable::CmdEndRenderPass2KHR);
}
VKAPI_ATTR void VKAPI_CALL pair_CmdClearAttachments(VkCommandBuffer cb, uint32_t na, const VkClearAttachment* a, uint32_t nr, const VkClearRect* r) {
    Cb c(cb);
    c.add(kPcRender);
    if (c.h.pd && c.h.pd->img_both && !c.h.pd->img_promote) {  // WDB_PAIR_IMG_BOTH=all (IMG_PROMOTE ignores a pipeline-less image write)
        if (c.h.pd->img_demote && c.p) c.p->img.clear_att();  // P3: a pipeline-less image write: kPcImgW at the end of the recording
        else c.add(kPcImgW);
    }
    c.cls(CKind::ClearAtt);
    c.done();
    c.t().CmdClearAttachments(cb, na, a, nr, r);
}
// ruling 60 bufw_xfb (PMR-2): stream-output writes are not storage stores, reflection cannot see them
// Round 11 (REVIEW10B R10B-L3, WDB_PAIR_XWAIT only): transform-feedback buffers in host-visible memory (counted, never marked)
VKAPI_ATTR void VKAPI_CALL pair_CmdBindTransformFeedbackBuffersEXT(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkBuffer* b, const VkDeviceSize* o,
                                                                   const VkDeviceSize* sz) {
    Cb c(cb);
    if (c.p && c.h.pd->xwait && b)
        for (uint32_t i = 0; i < n; ++i) {
            const uint32_t v = c.h.pd->t.bufs.get(handle_key(b[i]));
            if (b[i] && (v & kBufHv)) {
                ++c.p->xfb_hv;
                break;
            }
        }
    c.done();
    c.t().CmdBindTransformFeedbackBuffersEXT(cb, first, n, b, o, sz);
}
VKAPI_ATTR void VKAPI_CALL pair_CmdBeginTransformFeedbackEXT(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkBuffer* b, const VkDeviceSize* o) {
    Cb c(cb);
    c.add(kPcRender | kPcBufwXfb);
    if (c.p) c.p->seg_xfb = true;  // stage 0: every later draw of this command buffer writes a buffer (End is not intercepted: the safe side)
    c.done();
    c.t().CmdBeginTransformFeedbackEXT(cb, first, n, b, o);
}

// ---- side effects: queries, timestamps, events, markers -----------------------------------------------------------------------
#define PAIR_FLAG_ONLY(name, flag, kind, qd, params, args, note_expr) \
    VKAPI_ATTR void VKAPI_CALL pair_##name params {         \
        Cb c(cb);                                            \
        c.add(flag);                                         \
        note_expr;                                           \
        if ((qd) < 0 && c.p && c.p->seg_qdepth) --c.p->seg_qdepth; \
        if ((kind) != CKind::None) c.cls(kind);              \
        if ((qd) > 0 && c.p) ++c.p->seg_qdepth;              \
        c.done();                                            \
        c.t().name args;                                     \
    }
// (kind: the stage-0 class kind, None for events (a list with events is placed whole); qd: +1 a query begins, -1 one ends)
PAIR_FLAG_ONLY(CmdWriteTimestamp, kPcTs, CKind::Ts, 0, (VkCommandBuffer cb, VkPipelineStageFlagBits st, VkQueryPool q, uint32_t i), (cb, st, q, i), { c.qp(q, kUseW); c.tsb(q, true); c.ts_note(q, i, 0, st); })
PAIR_FLAG_ONLY(CmdWriteTimestamp2, kPcTs, CKind::Ts, 0, (VkCommandBuffer cb, VkPipelineStageFlags2 st, VkQueryPool q, uint32_t i), (cb, st, q, i), { c.qp(q, kUseW); c.tsb(q, true); c.ts_note(q, i, 0, st); })
PAIR_FLAG_ONLY(CmdWriteTimestamp2KHR, kPcTs, CKind::Ts, 0, (VkCommandBuffer cb, VkPipelineStageFlags2 st, VkQueryPool q, uint32_t i), (cb, st, q, i), { c.qp(q, kUseW); c.tsb(q, true); c.ts_note(q, i, 0, st); })
PAIR_FLAG_ONLY(CmdBeginQuery, kPcQuery, CKind::Query, 1, (VkCommandBuffer cb, VkQueryPool q, uint32_t i, VkQueryControlFlags f), (cb, q, i, f), { c.qp(q, kUseW); c.tsb(q, false); })
PAIR_FLAG_ONLY(CmdEndQuery, kPcQuery, CKind::Query, -1, (VkCommandBuffer cb, VkQueryPool q, uint32_t i), (cb, q, i), { c.qp(q, kUseW); c.tsb(q, false); })
PAIR_FLAG_ONLY(CmdBeginQueryIndexedEXT, kPcQuery, CKind::Query, 1, (VkCommandBuffer cb, VkQueryPool q, uint32_t i, VkQueryControlFlags f, uint32_t idx), (cb, q, i, f, idx), { c.qp(q, kUseW); c.tsb(q, false); })
PAIR_FLAG_ONLY(CmdEndQueryIndexedEXT, kPcQuery, CKind::Query, -1, (VkCommandBuffer cb, VkQueryPool q, uint32_t i, uint32_t idx), (cb, q, i, idx), { c.qp(q, kUseW); c.tsb(q, false); })
PAIR_FLAG_ONLY(CmdSetEvent, kPcEvent, CKind::None, 0, (VkCommandBuffer cb, VkEvent e, VkPipelineStageFlags s), (cb, e, s), c.ev(e, kUseW))
PAIR_FLAG_ONLY(CmdSetEvent2, kPcEvent, CKind::None, 0, (VkCommandBuffer cb, VkEvent e, const VkDependencyInfo* d), (cb, e, d), c.ev(e, kUseW))
PAIR_FLAG_ONLY(CmdSetEvent2KHR, kPcEvent, CKind::None, 0, (VkCommandBuffer cb, VkEvent e, const VkDependencyInfo* d), (cb, e, d), c.ev(e, kUseW))
PAIR_FLAG_ONLY(CmdResetEvent, kPcEvent, CKind::None, 0, (VkCommandBuffer cb, VkEvent e, VkPipelineStageFlags s), (cb, e, s), c.ev(e, kUseW))
PAIR_FLAG_ONLY(CmdResetEvent2, kPcEvent, CKind::None, 0, (VkCommandBuffer cb, VkEvent e, VkPipelineStageFlags2 s), (cb, e, s), c.ev(e, kUseW))
PAIR_FLAG_ONLY(CmdResetEvent2KHR, kPcEvent, CKind::None, 0, (VkCommandBuffer cb, VkEvent e, VkPipelineStageFlags2 s), (cb, e, s), c.ev(e, kUseW))
#undef PAIR_FLAG_ONLY

VKAPI_ATTR void VKAPI_CALL pair_CmdResetQueryPool(VkCommandBuffer cb, VkQueryPool q, uint32_t first, uint32_t n) {
    Cb c(cb);
    const bool tsq = c.p && (c.h.pd->t.qpools.get(handle_key(q)) & kQpTs);
    if (c.p) c.add(tsq ? kPcTs : kPcQuery);
    if (tsq) c.ts_note(q, first, n, 0);  // (a reset is the note with n > 0)
    c.qp(q, kUseW);  // round 11
    c.tsb(q, false);  // round 13
    c.cls(CKind::Query);
    c.done();
    c.t().CmdResetQueryPool(cb, q, first, n);
}
// Query results into a buffer: into host-visible memory a side effect; into a device-local buffer ruling 60's bufw_dst (vkd3d's
// ResolveQueryData before SetPredication reads it next frame on whichever card: PMR-2 (c)). Never in the twin.
VKAPI_ATTR void VKAPI_CALL pair_CmdCopyQueryPoolResults(VkCommandBuffer cb, VkQueryPool q, uint32_t first, uint32_t n, VkBuffer dst, VkDeviceSize off,
                                                        VkDeviceSize stride, VkQueryResultFlags f) {
    Cb c(cb);
    if (c.p) {
        const bool side = c.buf_dst(dst) == Dst::Side;
        c.add(side ? kPcHvDst : kPcBufwDst);
        if (side) {  // round 14 (M14-GPUWAIT.md): host-visible writes, and of them WAIT copies into a readback buffer (pair_logic.h gw_to_b)
            ++c.p->hv_side;
            if ((f & VK_QUERY_RESULT_WAIT_BIT) && (c.h.pd->t.bufs.get(handle_key(dst)) & kBufHvRb)) ++c.p->gw_rb;
        }
    }
    // round 8 (R10-F6, WAR); round 10: split_decide reads kPcGpuWait; round 14: also WDB_PAIR_GPUWAIT_B and WDB_PAIR_DIAG_PIPE (rec_gw)
    if (c.p && (c.h.pd->xwait || c.h.pd->split_on() || c.h.pd->rec_gw)) c.add(kPcQRead | ((f & VK_QUERY_RESULT_WAIT_BIT) ? kPcGpuWait : 0u));  // never placed by
    c.qp(q, kUseR | ((f & VK_QUERY_RESULT_WAIT_BIT) ? kUseWait : 0));  // round 11
    c.tsb(q, false);  // round 13: BOTH for a TIMESTAMP pool under WDB_PAIR_QP_TS=1 (both cards wrote its slots)
    c.cls(CKind::QueryCopy);  // stage 0: OWNER wherever it goes (the other card never wrote the slots it would copy)
    c.done();
    c.t().CmdCopyQueryPoolResults(cb, q, first, n, dst, off, stride, f);
}
// Wait events: a side effect, and their barriers go into the twin as a pipeline barrier (PMR-15).
VKAPI_ATTR void VKAPI_CALL pair_CmdWaitEvents(VkCommandBuffer cb, uint32_t ne, const VkEvent* e, VkPipelineStageFlags s, VkPipelineStageFlags d, uint32_t nm,
                                              const VkMemoryBarrier* m, uint32_t nb, const VkBufferMemoryBarrier* b, uint32_t ni,
                                              const VkImageMemoryBarrier* im) {
    Cb c(cb);
    c.add(kPcEvent);
    if (c.p && (c.h.pd->xwait || c.h.pd->split_on() || c.h.pd->rec_gw)) c.add(kPcGpuWait);  // round 8 (R10-F6); round 10: split_decide
    if (e)
        for (uint32_t i = 0; i < ne; ++i) c.ev(e[i], kUseWait);  // round 11 (R10B-L4)
    const bool out = c.outside();
    c.done();
    c.t().CmdWaitEvents(cb, ne, e, s, d, nm, m, nb, b, ni, im);
    if (out && (nm || nb || ni)) {
        c.twin([&](VkCommandBuffer t) { c.t().CmdPipelineBarrier(t, s, d, 0, nm, m, nb, b, ni, im); });
        c.h.pd->c.twin_waitev.fetch_add(1, std::memory_order_relaxed);
    }
}
void wait_events2(Cb& c, VkCommandBuffer cb, uint32_t ne, const VkEvent* e, const VkDependencyInfo* d, PFN_vkCmdWaitEvents2 VkuDeviceDispatchTable::*fn,
                  PFN_vkCmdPipelineBarrier2 VkuDeviceDispatchTable::*bar) {
    c.add(kPcEvent);
    if (c.p && (c.h.pd->xwait || c.h.pd->split_on() || c.h.pd->rec_gw)) c.add(kPcGpuWait);  // round 8 (R10-F6); round 10: split_decide
    if (e)
        for (uint32_t i = 0; i < ne; ++i) c.ev(e[i], kUseWait);  // round 11 (R10B-L4)
    const bool out = c.outside();
    c.done();
    (c.t().*fn)(cb, ne, e, d);
    if (!out || !d) return;
    for (uint32_t i = 0; i < ne; ++i) {
        if (!d[i].memoryBarrierCount && !d[i].bufferMemoryBarrierCount && !d[i].imageMemoryBarrierCount) continue;
        // round 12 (VK_KHR_maintenance9, WDB_PAIR_SHOW=maintenance9): VK_DEPENDENCY_ASYMMETRIC_EVENT_BIT_KHR belongs to an event's set / wait
        // pair; the twin replays the wait as a pipeline barrier, where the bit is not allowed: cleared there (the application's call keeps it)
        if (d[i].dependencyFlags & VK_DEPENDENCY_ASYMMETRIC_EVENT_BIT_KHR) {
            VkDependencyInfo x = d[i];
            x.dependencyFlags &= ~static_cast<VkDependencyFlags>(VK_DEPENDENCY_ASYMMETRIC_EVENT_BIT_KHR);
            c.twin([&](VkCommandBuffer t) { (c.t().*bar)(t, &x); });
            c.h.pd->c.asym_strip.fetch_add(1, std::memory_order_relaxed);
        } else {
            c.twin([&](VkCommandBuffer t) { (c.t().*bar)(t, &d[i]); });
        }
        c.h.pd->c.twin_waitev.fetch_add(1, std::memory_order_relaxed);
    }
}
VKAPI_ATTR void VKAPI_CALL pair_CmdWaitEvents2(VkCommandBuffer cb, uint32_t ne, const VkEvent* e, const VkDependencyInfo* d) {
    Cb c(cb);
    wait_events2(c, cb, ne, e, d, &VkuDeviceDispatchTable::CmdWaitEvents2, &VkuDeviceDispatchTable::CmdPipelineBarrier2);
}
VKAPI_ATTR void VKAPI_CALL pair_CmdWaitEvents2KHR(VkCommandBuffer cb, uint32_t ne, const VkEvent* e, const VkDependencyInfo* d) {
    Cb c(cb);
    wait_events2(c, cb, ne, e, d, &VkuDeviceDispatchTable::CmdWaitEvents2KHR, &VkuDeviceDispatchTable::CmdPipelineBarrier2KHR);
}
// VK_AMD_buffer_marker is hidden in pair mode; intercepted anyway (an application that enabled it was refused at entry).
VKAPI_ATTR void VKAPI_CALL pair_CmdWriteBufferMarkerAMD(VkCommandBuffer cb, VkPipelineStageFlagBits st, VkBuffer b, VkDeviceSize off, uint32_t v) {
    Cb c(cb);
    const bool hv = c.p && c.buf_dst(b) == Dst::Side;
    if (c.p) c.add(hv ? kPcMarker : kPcBufwDst);
    c.cls(CKind::Marker, hv);
    c.done();
    c.t().CmdWriteBufferMarkerAMD(cb, st, b, off, v);
}
VKAPI_ATTR void VKAPI_CALL pair_CmdWriteBufferMarker2AMD(VkCommandBuffer cb, VkPipelineStageFlags2 st, VkBuffer b, VkDeviceSize off, uint32_t v) {
    Cb c(cb);
    const bool hv = c.p && c.buf_dst(b) == Dst::Side;
    if (c.p) c.add(hv ? kPcMarker : kPcBufwDst);
    c.cls(CKind::Marker, hv);
    c.done();
    c.t().CmdWriteBufferMarker2AMD(cb, st, b, off, v);
}

// ---- acceleration structures and ray tracing (round 5, ruling 93b; shown only with WDB_PAIR_RT=1) -------------------------------
// A list that builds, updates or copies an acceleration structure gets kPcAccel: place_cb runs it on both cards in every conflict setting
// (the structure and its scratch buffer are written: a card that traces against a structure it never built can hang). Never in the
// twin (the twin is transfer-class work; the list runs in full on both cards instead). vkd3d-proton (DXR) records
// vkCmdBuildAccelerationStructuresKHR (BuildRaytracingAccelerationStructure: BLAS / TLAS, build or update), vkCmdCopyAccelerationStructureKHR
// (CopyRaytracingAccelerationStructure: clone / compact), vkCmdWriteAccelerationStructuresPropertiesKHR (EmitRaytracingAccelerationStructure
// PostbuildInfo: compacted size into a query pool, then vkCmdCopyQueryPoolResults), the serialize / deserialize copies to and from
// memory, and vkCmdTraceRaysKHR / ...Indirect(2)KHR (DispatchRays, ExecuteIndirect). Ray queries (DXR 1.1 inline tracing) are inside
// ordinary graphics / compute shaders: they READ a structure (no flag); their pipelines are classified as before.
// Round 6 (M5-REVIEW F4 / F9): what such a list writes into host-visible memory (one object both cards see): the destination structure
// (its buffer's class, pair_obj.cpp), the build's scratch address and a serialization's destination address (mapped back to a buffer;
// an address the layer cannot map is counted, not flagged). Any of them sets kPcAccelHv: place_cb never runs that list on both cards.
void accel_dst(Cb& c, VkAccelerationStructureKHR as) {
    if (as && accel_hv(*c.h.pd, handle_key(as))) {
        c.add(kPcAccelHv);
        ++c.p->as_hv;
    }
}
void accel_addr(Cb& c, VkDeviceAddress a, bool serial) {
    if (!a) return;
    const int k = addr_class(*c.h.pd, a);
    if (k == 0) ++c.p->as_addr_unknown;
    if (k == 2) {
        c.add(kPcAccelHv);
        ++c.p->as_hv;
        if (serial) ++c.p->as_ser_hv;
    }
}
void accel_builds(Cb& c, uint32_t n, const VkAccelerationStructureBuildGeometryInfoKHR* gi) {
    for (uint32_t i = 0; gi && i < n; ++i) {
        ++(gi[i].mode == VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR ? c.p->as_update : c.p->as_build);
        accel_dst(c, gi[i].dstAccelerationStructure);
        accel_addr(c, gi[i].scratchData.deviceAddress, false);
    }
}
VKAPI_ATTR void VKAPI_CALL pair_CmdBuildAccelerationStructuresKHR(VkCommandBuffer cb, uint32_t n, const VkAccelerationStructureBuildGeometryInfoKHR* gi,
                                                                  const VkAccelerationStructureBuildRangeInfoKHR* const* r) {
    Cb c(cb);
    if (c.p) {
        c.add(kPcAccel);
        ++c.p->as_cmds;
        accel_builds(c, n, gi);
        c.cls(CKind::AccelBuild);
    }
    c.done();
    c.t().CmdBuildAccelerationStructuresKHR(cb, n, gi, r);
}
VKAPI_ATTR void VKAPI_CALL pair_CmdBuildAccelerationStructuresIndirectKHR(VkCommandBuffer cb, uint32_t n, const VkAccelerationStructureBuildGeometryInfoKHR* gi,
                                                                          const VkDeviceAddress* a, const uint32_t* st, const uint32_t* const* mx) {
    Cb c(cb);
    if (c.p) {
        c.add(kPcAccel);
        ++c.p->as_cmds;
        ++c.p->as_indirect;
        accel_builds(c, n, gi);
        c.cls(CKind::AccelBuild);
    }
    c.done();
    c.t().CmdBuildAccelerationStructuresIndirectKHR(cb, n, gi, a, st, mx);
}
VKAPI_ATTR void VKAPI_CALL pair_CmdCopyAccelerationStructureKHR(VkCommandBuffer cb, const VkCopyAccelerationStructureInfoKHR* i) {
    Cb c(cb);
    if (c.p) {
        c.add(kPcAccel);
        ++c.p->as_copy;
        if (i) {
            if (i->mode == VK_COPY_ACCELERATION_STRUCTURE_MODE_COMPACT_KHR) ++c.p->as_compact;  // round 6 (F3)
            accel_dst(c, i->dst);
        }
        c.cls(CKind::AccelCopy);
    }
    c.done();
    c.t().CmdCopyAccelerationStructureKHR(cb, i);
}
VKAPI_ATTR void VKAPI_CALL pair_CmdCopyAccelerationStructureToMemoryKHR(VkCommandBuffer cb, const VkCopyAccelerationStructureToMemoryInfoKHR* i) {
    Cb c(cb);
    if (c.p) {
        c.add(kPcAccel);  // (round 5: the list runs on both cards; round 6, F9: not when its destination address is host-visible)
        ++c.p->as_copy_mem;
        if (i) accel_addr(c, i->dst.deviceAddress, true);
        c.cls(CKind::AccelCopy);
    }
    c.done();
    c.t().CmdCopyAccelerationStructureToMemoryKHR(cb, i);
}
VKAPI_ATTR void VKAPI_CALL pair_CmdCopyMemoryToAccelerationStructureKHR(VkCommandBuffer cb, const VkCopyMemoryToAccelerationStructureInfoKHR* i) {
    Cb c(cb);
    if (c.p) {
        c.add(kPcAccel);
        ++c.p->as_copy_mem;
        if (i) accel_dst(c, i->dst);
        c.cls(CKind::AccelCopy);
    }
    c.done();
    c.t().CmdCopyMemoryToAccelerationStructureKHR(cb, i);
}
// a query write (compacted / serialization size): a side effect as any query. Round 6 (F3): compacted-size writes counted apart (the
// slot is shared and, in a list run on both cards, written by both; WDB_PAIR_DIAG_ASCMP compares the two cards' values)
VKAPI_ATTR void VKAPI_CALL pair_CmdWriteAccelerationStructuresPropertiesKHR(VkCommandBuffer cb, uint32_t n, const VkAccelerationStructureKHR* as, VkQueryType t,
                                                                            VkQueryPool q, uint32_t first) {
    Cb c(cb);
    if (c.p) {
        c.add(kPcQuery);
        ++c.p->as_props;
        if (t == VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR) {
            ++c.p->as_props_compact;
            if (c.h.pd->diag) diag_as_props(*c.h.pd, n, as);
        }
        c.qp(q, kUseW | kUseBoth);  // round 11: BOTH-class by the driver's floor (both cards write the slots in any list)
        c.cls(CKind::AccelProps);
    }
    c.done();
    c.t().CmdWriteAccelerationStructuresPropertiesKHR(cb, n, as, t, q, first);
}
// trace rays: counted (the ray-tracing pipeline's bind classified the list: placed as a buffer writer unless WDB_PAIR_RT_REFLECT=1); stage 0:
// classed by the bound ray-tracing pipeline's reflection
VKAPI_ATTR void VKAPI_CALL pair_CmdTraceRaysKHR(VkCommandBuffer cb, const VkStridedDeviceAddressRegionKHR* rg, const VkStridedDeviceAddressRegionKHR* ms,
                                                const VkStridedDeviceAddressRegionKHR* ht, const VkStridedDeviceAddressRegionKHR* cl, uint32_t w, uint32_t h,
                                                uint32_t d) {
    Cb c(cb);
    if (c.p) ++c.p->ntrace;
    c.cls(CKind::Trace);
    c.done();
    c.t().CmdTraceRaysKHR(cb, rg, ms, ht, cl, w, h, d);
}
VKAPI_ATTR void VKAPI_CALL pair_CmdTraceRaysIndirectKHR(VkCommandBuffer cb, const VkStridedDeviceAddressRegionKHR* rg, const VkStridedDeviceAddressRegionKHR* ms,
                                                        const VkStridedDeviceAddressRegionKHR* ht, const VkStridedDeviceAddressRegionKHR* cl, VkDeviceAddress a) {
    Cb c(cb);
    if (c.p) ++c.p->ntrace;
    c.cls(CKind::Trace);
    c.done();
    c.t().CmdTraceRaysIndirectKHR(cb, rg, ms, ht, cl, a);
}
VKAPI_ATTR void VKAPI_CALL pair_CmdTraceRaysIndirect2KHR(VkCommandBuffer cb, VkDeviceAddress a) {
    Cb c(cb);
    if (c.p) ++c.p->ntrace;
    c.cls(CKind::Trace);
    c.done();
    c.t().CmdTraceRaysIndirect2KHR(cb, a);
}

// ---- transfers (twin-class) -----------------------------------------------------------------------------------------------------
// One intercept: classify the destination, call the driver for the application, then (twin-class and outside a render scope) once
// more into the twin with the same arguments.
#define PAIR_XFER(name, kind, params, args, dst_expr)   \
    VKAPI_ATTR void VKAPI_CALL pair_##name params {     \
        Cb c(cb);                                       \
        const Dst d_ = c.p ? (dst_expr) : Dst::Side;    \
        const bool tw = c.p && c.xfer_to(d_);           \
        c.cls(kind, d_ == Dst::Side, tw);               \
        c.done();                                       \
        c.t().name args;                                \
        if (tw) c.twin([&](VkCommandBuffer cb) { c.t().name args; }); \
        else if (d_ == Dst::Side && c.p && c.h.pd->cfo_hv)            \
            c.hv_twin((kind) == CKind::XferBuf, [&](VkCommandBuffer cb) { c.t().name args; }); \
    }
PAIR_XFER(CmdCopyBuffer, CKind::XferBuf, (VkCommandBuffer cb, VkBuffer s, VkBuffer d, uint32_t n, const VkBufferCopy* r), (cb, s, d, n, r), c.buf_dst(d, span_of(n, r)))
PAIR_XFER(CmdCopyBuffer2, CKind::XferBuf, (VkCommandBuffer cb, const VkCopyBufferInfo2* i), (cb, i),
          i ? c.buf_dst(i->dstBuffer, span_of(i->regionCount, i->pRegions)) : c.unknown_dst())
PAIR_XFER(CmdCopyBuffer2KHR, CKind::XferBuf, (VkCommandBuffer cb, const VkCopyBufferInfo2* i), (cb, i),
          i ? c.buf_dst(i->dstBuffer, span_of(i->regionCount, i->pRegions)) : c.unknown_dst())
PAIR_XFER(CmdFillBuffer, CKind::XferBuf, (VkCommandBuffer cb, VkBuffer d, VkDeviceSize off, VkDeviceSize size, uint32_t v), (cb, d, off, size, v), c.buf_dst(d, off, size))
PAIR_XFER(CmdUpdateBuffer, CKind::XferBuf, (VkCommandBuffer cb, VkBuffer d, VkDeviceSize off, VkDeviceSize size, const void* data), (cb, d, off, size, data), c.buf_dst(d, off, size))
PAIR_XFER(CmdCopyImage, CKind::XferImg, (VkCommandBuffer cb, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl, uint32_t n, const VkImageCopy* r),
          (cb, s, sl, d, dl, n, r), c.img_dst(d))
PAIR_XFER(CmdCopyImage2, CKind::XferImg, (VkCommandBuffer cb, const VkCopyImageInfo2* i), (cb, i), i ? c.img_dst(i->dstImage) : c.unknown_dst())
PAIR_XFER(CmdCopyImage2KHR, CKind::XferImg, (VkCommandBuffer cb, const VkCopyImageInfo2* i), (cb, i), i ? c.img_dst(i->dstImage) : c.unknown_dst())
PAIR_XFER(CmdCopyBufferToImage, CKind::XferImg, (VkCommandBuffer cb, VkBuffer s, VkImage d, VkImageLayout l, uint32_t n, const VkBufferImageCopy* r), (cb, s, d, l, n, r),
          c.img_dst(d))
PAIR_XFER(CmdCopyBufferToImage2, CKind::XferImg, (VkCommandBuffer cb, const VkCopyBufferToImageInfo2* i), (cb, i), i ? c.img_dst(i->dstImage) : c.unknown_dst())
PAIR_XFER(CmdCopyBufferToImage2KHR, CKind::XferImg, (VkCommandBuffer cb, const VkCopyBufferToImageInfo2* i), (cb, i), i ? c.img_dst(i->dstImage) : c.unknown_dst())
PAIR_XFER(CmdBlitImage, CKind::XferImg,
          (VkCommandBuffer cb, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl, uint32_t n, const VkImageBlit* r, VkFilter f),
          (cb, s, sl, d, dl, n, r, f), c.img_dst(d))
PAIR_XFER(CmdBlitImage2, CKind::XferImg, (VkCommandBuffer cb, const VkBlitImageInfo2* i), (cb, i), i ? c.img_dst(i->dstImage) : c.unknown_dst())
PAIR_XFER(CmdBlitImage2KHR, CKind::XferImg, (VkCommandBuffer cb, const VkBlitImageInfo2* i), (cb, i), i ? c.img_dst(i->dstImage) : c.unknown_dst())
PAIR_XFER(CmdResolveImage, CKind::XferImg,
          (VkCommandBuffer cb, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl, uint32_t n, const VkImageResolve* r),
          (cb, s, sl, d, dl, n, r), c.img_dst(d))
PAIR_XFER(CmdResolveImage2, CKind::XferImg, (VkCommandBuffer cb, const VkResolveImageInfo2* i), (cb, i), i ? c.img_dst(i->dstImage) : c.unknown_dst())
PAIR_XFER(CmdResolveImage2KHR, CKind::XferImg, (VkCommandBuffer cb, const VkResolveImageInfo2* i), (cb, i), i ? c.img_dst(i->dstImage) : c.unknown_dst())
PAIR_XFER(CmdClearColorImage, CKind::XferImg,
          (VkCommandBuffer cb, VkImage i, VkImageLayout l, const VkClearColorValue* v, uint32_t n, const VkImageSubresourceRange* r),
          (cb, i, l, v, n, r), c.img_dst(i))
PAIR_XFER(CmdClearDepthStencilImage, CKind::XferImg,
          (VkCommandBuffer cb, VkImage i, VkImageLayout l, const VkClearDepthStencilValue* v, uint32_t n, const VkImageSubresourceRange* r),
          (cb, i, l, v, n, r), c.img_dst(i))
#undef PAIR_XFER

// Image-to-buffer copies: into host-visible memory a side effect (a readback, left out of the twin); into a device-local buffer
// ruling 60's bufw_dst (the command buffer runs on both cards) and twin-class (if it is a conflict and runs on its owner, the other
// card's copy of the buffer is at least written from that card's image).
#define PAIR_I2B(name, params, args, dst_expr)                         \
    VKAPI_ATTR void VKAPI_CALL pair_##name params {                     \
        Cb c(cb);                                                       \
        bool tw = false, hv_ = false;                                   \
        if (c.p) {                                                      \
            hv_ = (dst_expr) == Dst::Side;                              \
            if (hv_) {                                                  \
                c.add(kPcHvDst);                                        \
                ++c.p->hv_side; /* round 14 */                          \
            } else {                                                    \
                c.add(kPcBufwDst);                                      \
                tw = c.outside();                                       \
            }                                                           \
            c.cls(CKind::I2B, hv_);                                     \
        }                                                               \
        c.done();                                                       \
        c.t().name args;                                                \
        if (tw) c.twin([&](VkCommandBuffer cb) { c.t().name args; });   \
        else if (hv_ && c.h.pd->cfo_hv)                                 \
            c.hv_twin(true, [&](VkCommandBuffer cb) { c.t().name args; }); \
    }
PAIR_I2B(CmdCopyImageToBuffer, (VkCommandBuffer cb, VkImage s, VkImageLayout l, VkBuffer d, uint32_t n, const VkBufferImageCopy* r), (cb, s, l, d, n, r),
         c.buf_dst(d))
PAIR_I2B(CmdCopyImageToBuffer2, (VkCommandBuffer cb, const VkCopyImageToBufferInfo2* i), (cb, i), i ? c.buf_dst(i->dstBuffer) : c.unknown_dst())
PAIR_I2B(CmdCopyImageToBuffer2KHR, (VkCommandBuffer cb, const VkCopyImageToBufferInfo2* i), (cb, i), i ? c.buf_dst(i->dstBuffer) : c.unknown_dst())
#undef PAIR_I2B

// Barriers: always twin-class outside a render scope (layouts and ordering on both cards).
#define PAIR_BARRIER(name, params, args)                               \
    VKAPI_ATTR void VKAPI_CALL pair_##name params {                     \
        Cb c(cb);                                                       \
        const bool tw = c.outside();                                    \
        c.done();                                                       \
        c.t().name args;                                                \
        if (tw) c.twin([&](VkCommandBuffer cb) { c.t().name args; });   \
    }
PAIR_BARRIER(CmdPipelineBarrier,
             (VkCommandBuffer cb, VkPipelineStageFlags s, VkPipelineStageFlags d, VkDependencyFlags f, uint32_t nm, const VkMemoryBarrier* m, uint32_t nb,
              const VkBufferMemoryBarrier* b, uint32_t ni, const VkImageMemoryBarrier* im),
             (cb, s, d, f, nm, m, nb, b, ni, im))
PAIR_BARRIER(CmdPipelineBarrier2, (VkCommandBuffer cb, const VkDependencyInfo* d), (cb, d))
PAIR_BARRIER(CmdPipelineBarrier2KHR, (VkCommandBuffer cb, const VkDependencyInfo* d), (cb, d))
#undef PAIR_BARRIER

struct NamedFn {
    const char* name;
    PFN_vkVoidFunction fn;
};
const NamedFn kCmdFns[] = {
    {"vkBeginCommandBuffer", WDB_ENTRY(pair_BeginCommandBuffer)},
    {"vkEndCommandBuffer", WDB_ENTRY(pair_EndCommandBuffer)},
    {"vkResetCommandBuffer", WDB_ENTRY(pair_ResetCommandBuffer)},
    {"vkCmdExecuteCommands", WDB_ENTRY(pair_CmdExecuteCommands)},
    {"vkCmdBindPipeline", WDB_ENTRY(pair_CmdBindPipeline)},
    {"vkCmdBindDescriptorSets", WDB_ENTRY(pair_CmdBindDescriptorSets)},
    {"vkCmdBindDescriptorSets2", WDB_ENTRY(pair_CmdBindDescriptorSets2)},
    {"vkCmdBindDescriptorSets2KHR", WDB_ENTRY(pair_CmdBindDescriptorSets2KHR)},
    {"vkCmdPushDescriptorSet", WDB_ENTRY(pair_CmdPushDescriptorSet)},
    {"vkCmdPushDescriptorSetKHR", WDB_ENTRY(pair_CmdPushDescriptorSetKHR)},
    {"vkCmdPushDescriptorSetWithTemplate", WDB_ENTRY(pair_CmdPushDescriptorSetWithTemplate)},
    {"vkCmdPushDescriptorSetWithTemplateKHR", WDB_ENTRY(pair_CmdPushDescriptorSetWithTemplateKHR)},
    {"vkCmdPushDescriptorSet2", WDB_ENTRY(pair_CmdPushDescriptorSet2)},
    {"vkCmdPushDescriptorSet2KHR", WDB_ENTRY(pair_CmdPushDescriptorSet2KHR)},
    {"vkCmdPushDescriptorSetWithTemplate2", WDB_ENTRY(pair_CmdPushDescriptorSetWithTemplate2)},
    {"vkCmdPushDescriptorSetWithTemplate2KHR", WDB_ENTRY(pair_CmdPushDescriptorSetWithTemplate2KHR)},
    // round 12: descriptor buffers (WDB_PAIR_SHOW=descriptor_buffer), vkCmdEndRendering2 (maintenance10)
    {"vkCmdBindDescriptorBuffersEXT", WDB_ENTRY(pair_CmdBindDescriptorBuffersEXT)},
    {"vkCmdSetDescriptorBufferOffsetsEXT", WDB_ENTRY(pair_CmdSetDescriptorBufferOffsetsEXT)},
    {"vkCmdSetDescriptorBufferOffsets2EXT", WDB_ENTRY(pair_CmdSetDescriptorBufferOffsets2EXT)},
    {"vkCmdBindDescriptorBufferEmbeddedSamplersEXT", WDB_ENTRY(pair_CmdBindDescriptorBufferEmbeddedSamplersEXT)},
    {"vkCmdBindDescriptorBufferEmbeddedSamplers2EXT", WDB_ENTRY(pair_CmdBindDescriptorBufferEmbeddedSamplers2EXT)},
    {"vkCmdEndRendering2KHR", WDB_ENTRY(pair_CmdEndRendering2KHR)},
    {"vkCmdEndRendering2EXT", WDB_ENTRY(pair_CmdEndRendering2EXT)},
    {"vkCmdBeginRendering", WDB_ENTRY(pair_CmdBeginRendering)},
    {"vkCmdBeginRenderingKHR", WDB_ENTRY(pair_CmdBeginRenderingKHR)},
    {"vkCmdEndRendering", WDB_ENTRY(pair_CmdEndRendering)},
    {"vkCmdEndRenderingKHR", WDB_ENTRY(pair_CmdEndRenderingKHR)},
    {"vkCmdBeginRenderPass", WDB_ENTRY(pair_CmdBeginRenderPass)},
    {"vkCmdBeginRenderPass2", WDB_ENTRY(pair_CmdBeginRenderPass2)},
    {"vkCmdBeginRenderPass2KHR", WDB_ENTRY(pair_CmdBeginRenderPass2KHR)},
    {"vkCmdNextSubpass", WDB_ENTRY(pair_CmdNextSubpass)},
    {"vkCmdNextSubpass2", WDB_ENTRY(pair_CmdNextSubpass2)},
    {"vkCmdNextSubpass2KHR", WDB_ENTRY(pair_CmdNextSubpass2KHR)},
    {"vkCmdEndRenderPass", WDB_ENTRY(pair_CmdEndRenderPass)},
    {"vkCmdEndRenderPass2", WDB_ENTRY(pair_CmdEndRenderPass2)},
    {"vkCmdEndRenderPass2KHR", WDB_ENTRY(pair_CmdEndRenderPass2KHR)},
    {"vkCmdClearAttachments", WDB_ENTRY(pair_CmdClearAttachments)},
    {"vkCmdBeginTransformFeedbackEXT", WDB_ENTRY(pair_CmdBeginTransformFeedbackEXT)},
    {"vkCmdBindTransformFeedbackBuffersEXT", WDB_ENTRY(pair_CmdBindTransformFeedbackBuffersEXT)},  // round 11 (R10B-L3)
    {"vkCmdWriteTimestamp", WDB_ENTRY(pair_CmdWriteTimestamp)},
    {"vkCmdWriteTimestamp2", WDB_ENTRY(pair_CmdWriteTimestamp2)},
    {"vkCmdWriteTimestamp2KHR", WDB_ENTRY(pair_CmdWriteTimestamp2KHR)},
    {"vkCmdResetQueryPool", WDB_ENTRY(pair_CmdResetQueryPool)},
    {"vkCmdBeginQuery", WDB_ENTRY(pair_CmdBeginQuery)},
    {"vkCmdEndQuery", WDB_ENTRY(pair_CmdEndQuery)},
    {"vkCmdBeginQueryIndexedEXT", WDB_ENTRY(pair_CmdBeginQueryIndexedEXT)},
    {"vkCmdEndQueryIndexedEXT", WDB_ENTRY(pair_CmdEndQueryIndexedEXT)},
    {"vkCmdCopyQueryPoolResults", WDB_ENTRY(pair_CmdCopyQueryPoolResults)},
    {"vkCmdSetEvent", WDB_ENTRY(pair_CmdSetEvent)},
    {"vkCmdSetEvent2", WDB_ENTRY(pair_CmdSetEvent2)},
    {"vkCmdSetEvent2KHR", WDB_ENTRY(pair_CmdSetEvent2KHR)},
    {"vkCmdResetEvent", WDB_ENTRY(pair_CmdResetEvent)},
    {"vkCmdResetEvent2", WDB_ENTRY(pair_CmdResetEvent2)},
    {"vkCmdResetEvent2KHR", WDB_ENTRY(pair_CmdResetEvent2KHR)},
    {"vkCmdWaitEvents", WDB_ENTRY(pair_CmdWaitEvents)},
    {"vkCmdWaitEvents2", WDB_ENTRY(pair_CmdWaitEvents2)},
    {"vkCmdWaitEvents2KHR", WDB_ENTRY(pair_CmdWaitEvents2KHR)},
    {"vkCmdWriteBufferMarkerAMD", WDB_ENTRY(pair_CmdWriteBufferMarkerAMD)},
    {"vkCmdWriteBufferMarker2AMD", WDB_ENTRY(pair_CmdWriteBufferMarker2AMD)},
    {"vkCmdCopyBuffer", WDB_ENTRY(pair_CmdCopyBuffer)},
    {"vkCmdCopyBuffer2", WDB_ENTRY(pair_CmdCopyBuffer2)},
    {"vkCmdCopyBuffer2KHR", WDB_ENTRY(pair_CmdCopyBuffer2KHR)},
    {"vkCmdCopyImageToBuffer", WDB_ENTRY(pair_CmdCopyImageToBuffer)},
    {"vkCmdCopyImageToBuffer2", WDB_ENTRY(pair_CmdCopyImageToBuffer2)},
    {"vkCmdCopyImageToBuffer2KHR", WDB_ENTRY(pair_CmdCopyImageToBuffer2KHR)},
    {"vkCmdFillBuffer", WDB_ENTRY(pair_CmdFillBuffer)},
    {"vkCmdUpdateBuffer", WDB_ENTRY(pair_CmdUpdateBuffer)},
    {"vkCmdCopyImage", WDB_ENTRY(pair_CmdCopyImage)},
    {"vkCmdCopyImage2", WDB_ENTRY(pair_CmdCopyImage2)},
    {"vkCmdCopyImage2KHR", WDB_ENTRY(pair_CmdCopyImage2KHR)},
    {"vkCmdCopyBufferToImage", WDB_ENTRY(pair_CmdCopyBufferToImage)},
    {"vkCmdCopyBufferToImage2", WDB_ENTRY(pair_CmdCopyBufferToImage2)},
    {"vkCmdCopyBufferToImage2KHR", WDB_ENTRY(pair_CmdCopyBufferToImage2KHR)},
    {"vkCmdBlitImage", WDB_ENTRY(pair_CmdBlitImage)},
    {"vkCmdBlitImage2", WDB_ENTRY(pair_CmdBlitImage2)},
    {"vkCmdBlitImage2KHR", WDB_ENTRY(pair_CmdBlitImage2KHR)},
    {"vkCmdResolveImage", WDB_ENTRY(pair_CmdResolveImage)},
    {"vkCmdResolveImage2", WDB_ENTRY(pair_CmdResolveImage2)},
    {"vkCmdResolveImage2KHR", WDB_ENTRY(pair_CmdResolveImage2KHR)},
    {"vkCmdClearColorImage", WDB_ENTRY(pair_CmdClearColorImage)},
    {"vkCmdClearDepthStencilImage", WDB_ENTRY(pair_CmdClearDepthStencilImage)},
    {"vkCmdPipelineBarrier", WDB_ENTRY(pair_CmdPipelineBarrier)},
    {"vkCmdPipelineBarrier2", WDB_ENTRY(pair_CmdPipelineBarrier2)},
    {"vkCmdPipelineBarrier2KHR", WDB_ENTRY(pair_CmdPipelineBarrier2KHR)},
    // round 5: acceleration structures and ray tracing
    {"vkCmdBuildAccelerationStructuresKHR", WDB_ENTRY(pair_CmdBuildAccelerationStructuresKHR)},
    {"vkCmdBuildAccelerationStructuresIndirectKHR", WDB_ENTRY(pair_CmdBuildAccelerationStructuresIndirectKHR)},
    {"vkCmdCopyAccelerationStructureKHR", WDB_ENTRY(pair_CmdCopyAccelerationStructureKHR)},
    {"vkCmdCopyAccelerationStructureToMemoryKHR", WDB_ENTRY(pair_CmdCopyAccelerationStructureToMemoryKHR)},
    {"vkCmdCopyMemoryToAccelerationStructureKHR", WDB_ENTRY(pair_CmdCopyMemoryToAccelerationStructureKHR)},
    {"vkCmdWriteAccelerationStructuresPropertiesKHR", WDB_ENTRY(pair_CmdWriteAccelerationStructuresPropertiesKHR)},
    {"vkCmdTraceRaysKHR", WDB_ENTRY(pair_CmdTraceRaysKHR)},
    {"vkCmdTraceRaysIndirectKHR", WDB_ENTRY(pair_CmdTraceRaysIndirectKHR)},
    {"vkCmdTraceRaysIndirect2KHR", WDB_ENTRY(pair_CmdTraceRaysIndirect2KHR)},
};

// ---- ruling 89d: dispatches (and draws) counted for the size rule (BigRule), nothing else ---------------------------------------
// No clock read and no lock: the command buffer's PCb through CbMap's thread-local cache, one increment.
inline const VkuDeviceDispatchTable& count_work(VkCommandBuffer cb, bool dispatch, bool indirect) {
    const Hit h = hit(cb);
    if (h.pd)
        if (PCb* p = h.pd->t.cbs.find(reinterpret_cast<uintptr_t>(cb))) {
            if (dispatch) ++p->ndisp;
            else ++p->ndraw;
            po_work(p->po.get(), dispatch, indirect);  // round 19 (null unless PDev::po)
        }
    return h.dd->table;
}
#define PAIR_COUNT(name, disp, params, args)                     \
    VKAPI_ATTR void VKAPI_CALL cnt_##name params { count_work(cb, disp, po_indirect(#name)).name args; }
PAIR_COUNT(CmdDispatch, true, (VkCommandBuffer cb, uint32_t x, uint32_t y, uint32_t z), (cb, x, y, z))
PAIR_COUNT(CmdDispatchBase, true, (VkCommandBuffer cb, uint32_t a, uint32_t b, uint32_t d, uint32_t x, uint32_t y, uint32_t z), (cb, a, b, d, x, y, z))
PAIR_COUNT(CmdDispatchBaseKHR, true, (VkCommandBuffer cb, uint32_t a, uint32_t b, uint32_t d, uint32_t x, uint32_t y, uint32_t z), (cb, a, b, d, x, y, z))
PAIR_COUNT(CmdDispatchIndirect, true, (VkCommandBuffer cb, VkBuffer b, VkDeviceSize o), (cb, b, o))
PAIR_COUNT(CmdDraw, false, (VkCommandBuffer cb, uint32_t a, uint32_t b, uint32_t d, uint32_t e), (cb, a, b, d, e))
PAIR_COUNT(CmdDrawIndexed, false, (VkCommandBuffer cb, uint32_t a, uint32_t b, uint32_t d, int32_t e, uint32_t f), (cb, a, b, d, e, f))
PAIR_COUNT(CmdDrawIndirect, false, (VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t s), (cb, b, o, n, s))
PAIR_COUNT(CmdDrawIndexedIndirect, false, (VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t s), (cb, b, o, n, s))
PAIR_COUNT(CmdDrawIndirectCount, false, (VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkBuffer cbuf, VkDeviceSize co, uint32_t n, uint32_t s),
           (cb, b, o, cbuf, co, n, s))
PAIR_COUNT(CmdDrawIndexedIndirectCount, false,
           (VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkBuffer cbuf, VkDeviceSize co, uint32_t n, uint32_t s), (cb, b, o, cbuf, co, n, s))
#undef PAIR_COUNT
const NamedFn kCountDispatch[] = {
    {"vkCmdDispatch", WDB_ENTRY(cnt_CmdDispatch)},
    {"vkCmdDispatchBase", WDB_ENTRY(cnt_CmdDispatchBase)},
    {"vkCmdDispatchBaseKHR", WDB_ENTRY(cnt_CmdDispatchBaseKHR)},
    {"vkCmdDispatchIndirect", WDB_ENTRY(cnt_CmdDispatchIndirect)},
};
const NamedFn kCountDraw[] = {
    {"vkCmdDraw", WDB_ENTRY(cnt_CmdDraw)},
    {"vkCmdDrawIndexed", WDB_ENTRY(cnt_CmdDrawIndexed)},
    {"vkCmdDrawIndirect", WDB_ENTRY(cnt_CmdDrawIndirect)},
    {"vkCmdDrawIndexedIndirect", WDB_ENTRY(cnt_CmdDrawIndexedIndirect)},
    {"vkCmdDrawIndirectCount", WDB_ENTRY(cnt_CmdDrawIndirectCount)},
    {"vkCmdDrawIndexedIndirectCount", WDB_ENTRY(cnt_CmdDrawIndexedIndirectCount)},
};

// ---- stage 0: the class model's work intercepts (installed only under WDB_PAIR_SEGMODEL=1 / WDB_PAIR_DIAG_SEGTIME=1) -----------------
// Every draw and dispatch gets its class from the pipeline bound at its bind point (and counts for ruling 89d's size rule, as count_proc's
// intercepts do: these replace them). Timed with the other hooks (us_hooks): the cost of the model is the PAIR_STATS us_hooks difference.
inline const VkuDeviceDispatchTable& seg_work(VkCommandBuffer cb, CKind k, bool indirect) {
    Cb c(cb);
    if (c.p) {
        if (k == CKind::Dispatch) ++c.p->ndisp;
        else ++c.p->ndraw;
        po_work(c.p->po.get(), k == CKind::Dispatch, indirect);  // round 19
        c.cls(k);
    }
    c.done();
    return c.h.dd->table;
}
#define PAIR_SEGW(name, kind, params, args) \
    VKAPI_ATTR void VKAPI_CALL segw_##name params { seg_work(cb, kind, po_indirect(#name)).name args; }
PAIR_SEGW(CmdDispatch, CKind::Dispatch, (VkCommandBuffer cb, uint32_t x, uint32_t y, uint32_t z), (cb, x, y, z))
PAIR_SEGW(CmdDispatchBase, CKind::Dispatch, (VkCommandBuffer cb, uint32_t a, uint32_t b, uint32_t d, uint32_t x, uint32_t y, uint32_t z), (cb, a, b, d, x, y, z))
PAIR_SEGW(CmdDispatchBaseKHR, CKind::Dispatch, (VkCommandBuffer cb, uint32_t a, uint32_t b, uint32_t d, uint32_t x, uint32_t y, uint32_t z), (cb, a, b, d, x, y, z))
PAIR_SEGW(CmdDispatchIndirect, CKind::Dispatch, (VkCommandBuffer cb, VkBuffer b, VkDeviceSize o), (cb, b, o))
PAIR_SEGW(CmdDraw, CKind::Draw, (VkCommandBuffer cb, uint32_t a, uint32_t b, uint32_t d, uint32_t e), (cb, a, b, d, e))
PAIR_SEGW(CmdDrawIndexed, CKind::Draw, (VkCommandBuffer cb, uint32_t a, uint32_t b, uint32_t d, int32_t e, uint32_t f), (cb, a, b, d, e, f))
PAIR_SEGW(CmdDrawIndirect, CKind::Draw, (VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t s), (cb, b, o, n, s))
PAIR_SEGW(CmdDrawIndexedIndirect, CKind::Draw, (VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t s), (cb, b, o, n, s))
PAIR_SEGW(CmdDrawIndirectCount, CKind::Draw, (VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkBuffer cbuf, VkDeviceSize co, uint32_t n, uint32_t s),
          (cb, b, o, cbuf, co, n, s))
PAIR_SEGW(CmdDrawIndexedIndirectCount, CKind::Draw, (VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkBuffer cbuf, VkDeviceSize co, uint32_t n, uint32_t s),
          (cb, b, o, cbuf, co, n, s))
PAIR_SEGW(CmdDrawIndirectCountKHR, CKind::Draw, (VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkBuffer cbuf, VkDeviceSize co, uint32_t n, uint32_t s),
          (cb, b, o, cbuf, co, n, s))
PAIR_SEGW(CmdDrawIndexedIndirectCountKHR, CKind::Draw,
          (VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkBuffer cbuf, VkDeviceSize co, uint32_t n, uint32_t s), (cb, b, o, cbuf, co, n, s))
PAIR_SEGW(CmdDrawMeshTasksEXT, CKind::Draw, (VkCommandBuffer cb, uint32_t x, uint32_t y, uint32_t z), (cb, x, y, z))
PAIR_SEGW(CmdDrawMeshTasksIndirectEXT, CKind::Draw, (VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t s), (cb, b, o, n, s))
PAIR_SEGW(CmdDrawMeshTasksIndirectCountEXT, CKind::Draw,
          (VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkBuffer cbuf, VkDeviceSize co, uint32_t n, uint32_t s), (cb, b, o, cbuf, co, n, s))
#undef PAIR_SEGW
// the application's conditional rendering (vkd3d-proton's SetPredication): work inside it is forced BOTH (one predicate per stream, P)
VKAPI_ATTR void VKAPI_CALL segw_CmdBeginConditionalRenderingEXT(VkCommandBuffer cb, const VkConditionalRenderingBeginInfoEXT* bi) {
    Cb c(cb);
    if (c.p) ++c.p->seg_cond;
    c.done();
    c.t().CmdBeginConditionalRenderingEXT(cb, bi);
}
VKAPI_ATTR void VKAPI_CALL segw_CmdEndConditionalRenderingEXT(VkCommandBuffer cb) {
    Cb c(cb);
    if (c.p && c.p->seg_cond) --c.p->seg_cond;
    c.done();
    c.t().CmdEndConditionalRenderingEXT(cb);
}
const NamedFn kSegWork[] = {
    {"vkCmdDispatch", WDB_ENTRY(segw_CmdDispatch)},
    {"vkCmdDispatchBase", WDB_ENTRY(segw_CmdDispatchBase)},
    {"vkCmdDispatchBaseKHR", WDB_ENTRY(segw_CmdDispatchBaseKHR)},
    {"vkCmdDispatchIndirect", WDB_ENTRY(segw_CmdDispatchIndirect)},
    {"vkCmdDraw", WDB_ENTRY(segw_CmdDraw)},
    {"vkCmdDrawIndexed", WDB_ENTRY(segw_CmdDrawIndexed)},
    {"vkCmdDrawIndirect", WDB_ENTRY(segw_CmdDrawIndirect)},
    {"vkCmdDrawIndexedIndirect", WDB_ENTRY(segw_CmdDrawIndexedIndirect)},
    {"vkCmdDrawIndirectCount", WDB_ENTRY(segw_CmdDrawIndirectCount)},
    {"vkCmdDrawIndexedIndirectCount", WDB_ENTRY(segw_CmdDrawIndexedIndirectCount)},
    {"vkCmdDrawIndirectCountKHR", WDB_ENTRY(segw_CmdDrawIndirectCountKHR)},
    {"vkCmdDrawIndexedIndirectCountKHR", WDB_ENTRY(segw_CmdDrawIndexedIndirectCountKHR)},
    {"vkCmdDrawMeshTasksEXT", WDB_ENTRY(segw_CmdDrawMeshTasksEXT)},
    {"vkCmdDrawMeshTasksIndirectEXT", WDB_ENTRY(segw_CmdDrawMeshTasksIndirectEXT)},
    {"vkCmdDrawMeshTasksIndirectCountEXT", WDB_ENTRY(segw_CmdDrawMeshTasksIndirectCountEXT)},
    {"vkCmdBeginConditionalRenderingEXT", WDB_ENTRY(segw_CmdBeginConditionalRenderingEXT)},
    {"vkCmdEndConditionalRenderingEXT", WDB_ENTRY(segw_CmdEndConditionalRenderingEXT)},
};

}  // namespace

PFN_vkVoidFunction seg_proc(const PDev& pd, const char* name) {
    if (!pd.segmodel || !name || std::strncmp(name, "vkCmd", 5) != 0) return nullptr;
    for (const NamedFn& f : kSegWork)
        if (!std::strcmp(f.name, name)) return f.fn;
    return nullptr;
}

PFN_vkVoidFunction count_proc(const PDev& pd, const char* name) {
    // round 19: also while PDev::po_rec (the record path of PDev::po; P3's list alone does not count) (the dispatches of each buffer-writing pipeline, and its draws under WDB_PAIR_DIAG_PIPES / _SPV
    // only, 19b L19-5; pd.count_work, which the size rule reads, is not changed by it)
    if ((!pd.count_work && !pd.po_rec) || pd.diag_lists || !name || std::strncmp(name, "vkCmd", 5) != 0) return nullptr;
    for (const NamedFn& f : kCountDispatch)
        if (!std::strcmp(f.name, name)) return f.fn;
    if (pd.big.draws || pd.po_draws)  // round 19b (L19-5): the knob alone installs no draw intercept (its forced work is dispatches)
        for (const NamedFn& f : kCountDraw)
            if (!std::strcmp(f.name, name)) return f.fn;
    return nullptr;
}

PFN_vkVoidFunction cmd_proc(const char* name) {
    if (std::strncmp(name, "vkCmd", 5) != 0 && std::strcmp(name, "vkBeginCommandBuffer") != 0 && std::strcmp(name, "vkEndCommandBuffer") != 0 &&
        std::strcmp(name, "vkResetCommandBuffer") != 0)
        return nullptr;
    for (const NamedFn& f : kCmdFns)
        if (!std::strcmp(f.name, name)) return f.fn;
    return nullptr;
}

}  // namespace wdb::pair
