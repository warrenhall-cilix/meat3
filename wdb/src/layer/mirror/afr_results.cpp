// AFR Stage 2b P4: results come from the device that did the work (ARCH D5). Interface: afr_results.h; pure core:
// afr_results_logic.h, afr_results_ring.h; design: docs/stage2b/P4-results.md, its critique and integration note, DECISIONS.md
// "The query conflict between P3 and P4"; as built: docs/AFR.md "Stage 2b: results".
//
// Record time (A's pass, no lock): covered query uses and the exact bytes written into paired readback memory go into the
// command buffer's AfrCbRec instead of making it run on both devices. Submit time (results_plan, under ResDev::mu, after B's
// queue mutex): submit-time reasons, routing, the per-query owners and the record of the B-only writes. Completion: every
// point where the application can learn that the work finished copies B's bytes into A's mapping before it returns; query
// reads go to the device that ran the query, bounded.
#include "layer/mirror/btrace.h"
#include "layer/mirror/afr_results.h"

#include <sched.h>

#include <algorithm>
#include <chrono>
#include <thread>

#include "common/log.h"
#include "generated/mirror_cmds.h"
#include "generated/mirror_unwrap.h"
#include "layer/mirror/afr.h"
#include "layer/mirror/chain.h"
#include "layer/mirror/dep.h"
#include "layer/mirror/memory.h"
#include "layer/mirror/state.h"

namespace wdb::mirror {

static_assert(static_cast<uint8_t>(afr::QueryOp::Write) == 4, "QueryOp order is part of the codegen contract");

namespace afr {
namespace {

unsigned long long u(uint64_t v) { return static_cast<unsigned long long>(v); }
uint32_t dev_index(const MDev& md) { return md.data ? md.data->index : 0; }
MDev* mdev(const CbState* st) { return st ? static_cast<MDev*>(const_cast<MirrorDevice*>(st->dev)) : nullptr; }

// The first command (process-wide) that set each why bit: AFR_BOTH_REASON cmd=.
std::atomic<uint32_t> g_why_cmd[kWhyBits];

// What a VkQueryPool wrapper's `reserved` holds with results tracking (afr_on_create_query_pool): its type is TIMESTAMP.
constexpr uint16_t kPoolTimestamp = 1;

QueryPoolCore* query_ext(const Wrapped* w) { return w && w->magic_type == wrap_magic<VkQueryPool>() ? static_cast<QueryPoolCore*>(w->ext) : nullptr; }

AfrCbRec* rec_of(CbState* st) {
    if (!st->afr_rec) st->afr_rec = new (std::nothrow) AfrCbRec;  // first use of this entry; kept across resets (no heap once warm)
    return st->afr_rec;
}
bool is_primary(const CbState* st) { return static_cast<const CbEntry*>(st)->level == VK_COMMAND_BUFFER_LEVEL_PRIMARY; }

// ---- callbacks of the core (under ResDev::mu) ----
int probe_status(void* ctx, Handle f) {
    MDev& md = *static_cast<MDev*>(ctx);
    if (!md.b_usable() || !f) return 0;
    const BSanctioned bs;  // gated: in flight
    const VkResult r = dtab(&md, 1)->GetFenceStatus(md.dev[1], handle_from<VkFence>(f));
    return r == VK_SUCCESS ? 1 : r == VK_NOT_READY ? 0 : -1;
}
int64_t sink_copy(void* ctx, const void* alloc, uint64_t, const Span* spans, size_t n) {
    MDev& md = *static_cast<MDev*>(ctx);
    const uint64_t t0 = mono_ns();
    const int64_t r = mem_rb_copy(md, alloc, spans, n);
    res_stats().max(RS::rb_copy_us_max, (mono_ns() - t0) / 1000);
    return r;
}
FenceProbe probe_of(MDev& md) { return FenceProbe{&md, &probe_status}; }
CopySink sink_of(MDev& md) { return CopySink{&md, &sink_copy}; }

void log_lost(ResDev& rd, uint32_t n, uint64_t seq, const char* reason) {
    if (!n) return;
    if (!rd.lost_logged.exchange(true, std::memory_order_relaxed))
        WDB_LOG_WARN("AFR_RB_LOST dev=D%u seq=%llu records=%u reason=%s", rd.dev, u(seq), n, reason);
    else
        WDB_LOG_DEBUG("AFR_RB_LOST dev=D%u seq=%llu records=%u reason=%s", rd.dev, u(seq), n, reason);
}

// B is out of use: what was not copied never will be (one bad frame, never an error). Caller holds rd.mu.
void unusable_locked(MDev& md, ResDev& rd, Actions& act) {
    if (rd.core.b_gone() || md.b_usable()) return;
    log_lost(rd, rd.core.b_unusable(act), rd.core.seq_now(), "b_unusable");
}

// Fences and failures handed back by the core, after rd.mu is released (critique 11b, 11c).
// B is declared failed first, so that a fence that may never signal is parked (destroyed once B is idle), never destroyed now.
void process(MDev& md, ResDev& rd, Actions& act, int depth = 0) {
    const bool fail = act.fence_timeout || act.b_error;
    if (fail && md.b_usable()) {
        char obj[48];
        std::snprintf(obj, sizeof obj, "seq:%llu", u(act.timeout_seq));
        (void)fail_b(md, "afr results", obj, act.fence_timeout ? "rb_fence_timeout" : "b_error", act.fence_timeout ? VK_TIMEOUT : VK_ERROR_DEVICE_LOST,
                     VK_SUCCESS);
    }
    for (uint32_t i = 0; i < act.ngive; ++i) afr_give_internal_fence(md, handle_from<VkFence>(act.give[i]));  // parks when B went
    for (uint32_t i = 0; i < act.npark; ++i) afr_park_internal_fence(md, handle_from<VkFence>(act.park[i]));
    if ((fail || act.b_gone) && depth == 0) {
        Actions more;
        {
            std::lock_guard<std::mutex> lk(rd.mu);
            unusable_locked(md, rd, more);
        }
        process(md, rd, more, 1);
    }
}

// The fast-path test of every delivery point: nothing undelivered, nothing to do.
ResDev* busy(MDev& md) {
    ResDev* rd = results_of(md);
    if (!rd || rd->core.undelivered_atomic().load(std::memory_order_acquire) == 0) return nullptr;
    return rd;
}

// A mandatory point's proof, then the opportunistic poll after it (integration note 2.3).
template <class F>
void deliver(MDev& md, ResDev& rd, F&& prove) {
    Actions act;
    {
        std::lock_guard<std::mutex> lk(rd.mu);
        unusable_locked(md, rd, act);
        if (!rd.core.b_gone()) {
            prove(act);
            rd.core.poll(kSlotNone, probe_of(md), mono_ns(), rd.wait_limit_ns, rd.late, Trigger::Poll, sink_of(md), act);
        }
    }
    process(md, rd, act);
}

void log_cross(const ResDev& rd, const QueryPoolCore* p, const char* why) {
    WDB_LOG_INFO("AFR_QUERY_CROSS dev=D%u pool=0x%llx type=%d why=%s", rd.dev, u(p->handle), static_cast<int>(p->type), why);
}

// ---- record time ----
ResDev* rd_of(CbState* st) {
    MDev* md = mdev(st);
    return md ? results_of(*md) : nullptr;
}

// One placed footprint of a readback write (spec 3.4).
void rb_note(CbState* st, VkBuffer dst, Footprint f, uint32_t cid, bool fill = false, uint64_t fill_off = 0, uint64_t fill_size = 0) {
    if (const uint8_t fl = wflags(as_wrapped(dst)); fl & kFlagUploadClass) {  // review F3: a transfer into upload-class memory, its bytes
        shw_xfer(st, dst, f, fill, fill_off, fill_size);
        if ((fl & kFlagHostRead) == 0) return;  // not memory the CPU reads from A (only shadow_cached's reclassified types are both)
    }
    if (g_cached_src.load(std::memory_order_relaxed)) csrc_write(st, dst, f, fill, fill_off, fill_size);  // P10: GPU-written, not the CPU's
    if (!rd_of(st)) return afr_note_both(st, kWhyRbUnpaired, cid);
    RbTarget t;
    if (!mem_rb_target(as_wrapped(dst), &t) || t.state == RbTarget::Unpaired) return afr_note_both(st, kWhyRbUnpaired, cid);
    if (t.state == RbTarget::Shadow) return afr_note_both(st, kWhyRbShadow, cid);
    if (fill) f = fp_fill(fill_off, fill_size, t.req_size);
    if (!fp_place(f, t.bind_off, t.req_size)) return afr_note_both(st, kWhyRbUnsized, cid);
    AfrCbRec* r = rec_of(st);
    if (!r) return afr_note_both(st, kWhyRecFull, cid);
    const uint32_t w = rec_note_rb(*r, t.alloc, f);
    if (w & kWhyRecFull) return afr_note_both(st, kWhyRecFull, cid);
    st->afr_why |= w;
}

VkFormat image_format(VkImage img) {
    const Wrapped* w = checked(img);
    return wr_image_format(w);  // hw_vkCreateImage / vkGetSwapchainImagesKHR stored it (0: unknown)
}

uint32_t count_cbs(int kind, uint32_t n, const void* subs) {
    uint32_t t = 0;
    for (uint32_t i = 0; i < n; ++i)
        t += kind == 0 ? static_cast<const VkSubmitInfo*>(subs)[i].commandBufferCount : static_cast<const VkSubmitInfo2*>(subs)[i].commandBufferInfoCount;
    return t;
}
VkCommandBuffer cb_at(int kind, uint32_t n, const void* subs, uint32_t i, uint32_t k) {
    (void)n;
    return kind == 0 ? static_cast<const VkSubmitInfo*>(subs)[i].pCommandBuffers[k] : static_cast<const VkSubmitInfo2*>(subs)[i].pCommandBufferInfos[k].commandBuffer;
}

// Marks of a submit: the application's fence and every timeline value it signals (spec 7.2 step 4).
void add_marks(ResCore& core, const SubmitRes& sr, int kind, uint32_t n, const void* subs, const Wrapped* fence) {
    if (fence) core.mark_fence(handle_bits(fence), sr);
    for (uint32_t i = 0; i < n; ++i) {
        if (kind == 0) {
            const VkSubmitInfo& s = static_cast<const VkSubmitInfo*>(subs)[i];
            const auto* tl = reinterpret_cast<const VkTimelineSemaphoreSubmitInfo*>(find_chain_node(s.pNext, VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO));
            for (uint32_t k = 0; k < s.signalSemaphoreCount; ++k) {
                const Wrapped* w = checked(s.pSignalSemaphores[k]);
                if (!w || !(wflags(w) & kFlagTimeline) || !tl || !tl->pSignalSemaphoreValues || k >= tl->signalSemaphoreValueCount) continue;
                core.mark_timeline(handle_bits(w), tl->pSignalSemaphoreValues[k], sr);
            }
        } else {
            const VkSubmitInfo2& s = static_cast<const VkSubmitInfo2*>(subs)[i];
            for (uint32_t k = 0; k < s.signalSemaphoreInfoCount; ++k) {
                const Wrapped* w = checked(s.pSignalSemaphoreInfos[k].semaphore);
                if (w && (wflags(w) & kFlagTimeline)) core.mark_timeline(handle_bits(w), s.pSignalSemaphoreInfos[k].value, sr);
            }
        }
    }
}

// A run of B-answered queries: zeros and availability 0 when asked, VK_NOT_READY (B has not been proven to have run them; a
// read without WAIT must not see the skipping device's meaningless value as available).
VkResult not_ready_fill(void* data, size_t size, uint64_t stride, uint32_t n, uint32_t values, VkQueryResultFlags f) {
    if (!(f & (VK_QUERY_RESULT_WITH_AVAILABILITY_BIT | VK_QUERY_RESULT_WITH_STATUS_BIT_KHR)) || values == 0) return VK_NOT_READY;
    const size_t word = (f & VK_QUERY_RESULT_64_BIT) ? 8 : 4;
    auto* base = static_cast<unsigned char*>(data);
    for (uint32_t i = 0; i < n; ++i) {
        const uint64_t off = uint64_t{i} * stride + values * word;
        if (off + word > size) break;
        std::memset(base + off, 0, word);
    }
    return VK_NOT_READY;
}

}  // namespace

ResStats& res_stats() {
    static ResStats* s = new ResStats();  // leaked: reachable from application threads during exit
    return *s;
}
bool results_on(const MDev& md) { return md.afr && md.afr->res; }
ResDev* results_of(const MDev& md) { return md.afr ? md.afr->res : nullptr; }

void results_device_created(MDev& md, bool afr_on) {
    AfrDev* a = md.afr;
    if (!a) return;
    const Options& o = a->opt;
    const ResOff why = results_decision(true, afr_on, o.exec == Exec::Owner, o.results, o.xfer);
    const uint32_t recs = o.test_ring ? o.test_ring : kDefaultRingRecs;
    // Chaos exec (X1, docs/CHAOS_EXEC.md 3.9.3): B's timestamps are another clock and period (RADV 10 ns, NVIDIA 1 ns): under a chaos
    // pair TIMESTAMP pools are never answered from B (ts=both: their command buffers run on both devices, A answers).
    const bool ts_raw = o.ts_raw && !md.report.caps.hetero;
    char line[256];
    format_results_init(line, sizeof line, dev_index(md), why, ts_raw, o.test_rb_late, recs, kDefaultRingRanges, kDefaultMarks);
    WDB_LOG_INFO("%s", line);
    if (why != ResOff::On) return;
    auto* rd = new ResDev(recs, &res_stats());
    rd->late = o.test_rb_late;
    rd->ts_raw = ts_raw;
    rd->wait_limit_ns = md.wait_limit_ns;
    rd->dev = dev_index(md);
    a->res = rd;  // published with the MDev, like md.afr
    g_afr_results.store(true, std::memory_order_release);
}

void results_device_destroying(MDev& md) {
    ResDev* rd = results_of(md);
    if (!rd) return;
    Actions act;
    {
        std::lock_guard<std::mutex> lk(rd->mu);
        if (md.b_usable() && !rd->core.b_gone()) rd->core.prove_all(Proof{true, true}, Trigger::Idle, sink_of(md), act);  // B was drained
        const uint32_t live = static_cast<uint32_t>(rd->core.live_records());
        rd->core.drain(act);
        if (live) WDB_LOG_DEBUG("AFR_RESULTS_DRAIN dev=D%u records=%u", rd->dev, live);
    }
    // B is drained (or out of use): every fence goes, none is recycled.
    for (uint32_t i = 0; i < act.ngive; ++i) afr_park_internal_fence(md, handle_from<VkFence>(act.give[i]));
    for (uint32_t i = 0; i < act.npark; ++i) afr_park_internal_fence(md, handle_from<VkFence>(act.park[i]));
}

void results_device_free(MDev& md) {
    if (!md.afr) return;
    delete md.afr->res;
    md.afr->res = nullptr;
}

void results_log_stats(const MDev& md, const char* why) {
    if (!results_of(md)) return;
    uint64_t v[kResStatCount];
    res_stats().snapshot(v);
    char line[3072];
    format_results_line(line, sizeof line, why, true, v);
    WDB_LOG_INFO("%s", line);
}

void results_alloc_freed(MDev& md, const void* alloc) {
    ResDev* rd = results_of(md);
    if (!rd) return;
    std::lock_guard<std::mutex> lk(rd->mu);
    rd->core.alloc_freed(alloc);
}

uint8_t query_owner(const Wrapped* pool, uint32_t q) {
    const QueryPoolCore* p = query_ext(pool);
    return p && q < p->count ? qown_owner(p->own(q)) : kOwnNone;
}

// ---- the submit plan ----------------------------------------------------------------------------------------------------
void results_plan(MDev& md, Route route, bool b_half, const QueueEntry& qe, VkQueue queue, int kind, uint32_t n, const void* subs, Wrapped* fence,
                  ResPlan* p) {
    ResDev* rd = results_of(md);
    if (!rd || !md.afr) return;
    const uint32_t ncb = count_cbs(kind, n, subs);
    Arena& ar = thread_arena();
    CbState** sts = ar.alloc_array<CbState*>(ncb ? ncb : 1);
    const AfrCbRec** recs = ar.alloc_array<const AfrCbRec*>(ncb ? ncb : 1);
    uint8_t* force = ar.alloc_array<uint8_t>(ncb ? ncb : 1);
    uint32_t* both = ar.alloc_array<uint32_t>(ncb ? ncb : 1);
    if (!sts || !recs || !force || !both) {
        // Out of arena memory. Record time no longer forced covered results onto both devices, so Stage 2a routing would run
        // them on B alone with no record: the submit fails instead (submit_impl, before either half).
        p->oom = true;
        return;
    }
    uint32_t idx = 0;
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t c = kind == 0 ? static_cast<const VkSubmitInfo*>(subs)[i].commandBufferCount : static_cast<const VkSubmitInfo2*>(subs)[i].commandBufferInfoCount;
        for (uint32_t k = 0; k < c; ++k, ++idx) {
            sts[idx] = cb_state(cb_at(kind, n, subs, i, k));
            recs[idx] = sts[idx] ? sts[idx]->afr_rec : nullptr;
            force[idx] = 0;
            both[idx] = 0;
        }
    }
    p->active = true;
    p->ncb = ncb;
    const bool b_exec = b_half && md.b_executes();
    const uint64_t frame = md.afr->frame.load(std::memory_order_acquire);
    ResStats& rs = res_stats();
    Actions act;
    bool any_force = false;
    struct Cross {
        QueryPoolCore* p;
        const char* why;
    } crossed[16];
    uint32_t ncross = 0;
    uint32_t new_reasons = 0;  // AFR_BOTH_REASON lines to write after the lock
    VkCommandBuffer reason_cb[kWhyBits] = {};
    bool plan_error = false;
    {
        std::lock_guard<std::mutex> lk(rd->mu);
        ResCore& core = rd->core;
        unusable_locked(md, *rd, act);
        core.poll(kSlotNone, probe_of(md), mono_ns(), rd->wait_limit_ns, rd->late, Trigger::Poll, sink_of(md), act);  // spec 7.2 step 1
        const uint8_t slot = b_half && qe.b ? core.slot_for(handle_bits(qe.b), handle_bits(queue)) : kSlotNone;
        p->sr = SubmitRes{core.next_seq(), slot, -1, handle_bits(queue)};
        for (uint32_t i = 0; i < ncb; ++i) {
            CbState* st = sts[i];
            if (!st) continue;
            const AfrCbRec* rec = st->afr_rec;
            const uint8_t f = st->afr;
            const bool b_ok = b_exec && st->b_active && st->cb[1];
            QueryApplyOut qo;
            if (route == Route::Mirror) {  // critique 4: owners follow every route; nothing runs on B alone, so no record
                plan_cb(core, p->sr, i, rec, static_cast<uint8_t>(kDevA | (b_ok ? kDevB : 0)), 0, &qo);
                continue;
            }
            uint32_t dyn = query_dyn_reasons(rec, frame);
            if (p->sr.slot == kSlotNone && rec && rec->has_results()) dyn |= kWhyQueueOverflow;
            if (rb_read_later(recs, ncb, i)) dyn |= kWhyRbGpuRead;
            if (rec && !(st->afr_why & kWhyRbStorage)) {  // critique 7: a set written after it was bound
                bool hit = rec->sets_all;
                for (size_t k = 0; !hit && k < rec->sets.size(); ++k) hit = (wflags(static_cast<const Wrapped*>(rec->sets[k])) & kFlagHostRead) != 0;
                if (hit) dyn |= kWhyRbStorage;
            }
            Variant va, vb;
            auto route_it = [&] {
                const uint8_t fe = static_cast<uint8_t>(f | ((dyn & kWhyForcingMask) ? kCbBoth : 0));
                va = cb_variant(route, 0, fe, b_ok, true, st->xs[0]);
                vb = cb_variant(route, 1, fe, b_ok, b_exec, st->xs[1]);
            };
            route_it();
            if (vb == Variant::Full && va != Variant::Full && needs_record(rec) && !core.room_for(p->sr, rec->rb.size())) {
                dyn |= kWhyRingFull;
                route_it();
            }
            if (dyn & kWhyForcingMask) {
                force[i] = kCbBoth;
                any_force = true;
            }
            const uint8_t full = static_cast<uint8_t>((va == Variant::Full ? kDevA : 0) | (vb == Variant::Full ? kDevB : 0));
            const uint8_t none = static_cast<uint8_t>((va == Variant::None ? kDevA : 0) | (b_exec && vb == Variant::None ? kDevB : 0));
            if (!plan_cb(core, p->sr, i, rec, full, none, &qo)) plan_error = true;
            // Any variant A runs reads: the xfer variant keeps the copies out of readback sources (P3 drops only readback
            // destinations), so their earlier B-only bytes must reach A first too. A draw's read noted in `reads` then waits
            // although A's xfer variant leaves it out: a wait too many, never a stale byte.
            if (va != Variant::None && rec && (rec->reads_all || !rec->reads.empty()) && !p->deps_all) {
                bool same = false;
                const size_t room = sizeof p->deps / sizeof p->deps[0] - p->ndeps;
                const size_t k = core.gpu_read_deps(rec->reads.data(), rec->reads.size(), rec->reads_all, p->sr.seq, p->deps + p->ndeps, room, &same);
                if (k > room) {
                    p->ndeps += static_cast<uint32_t>(room);
                    p->deps_all = true;
                } else {
                    p->ndeps += static_cast<uint32_t>(k);
                }
                if (same) plan_error = true;
            }
            // statistics (spec 9.1)
            const uint32_t all = st->afr_why | dyn;
            if ((f & kCbRender) && full == (kDevA | kDevB)) {
                both[i] = dep::kP4Both | (all & kWhyForcingMask);
                for (uint32_t b = 0; b < kWhyBits; ++b) {
                    const uint32_t bit = 1u << b;
                    if (!(all & kWhyForcingMask & bit)) continue;
                    rs.add(rs_both(bit));
                    if (!(rd->both_logged.fetch_or(bit, std::memory_order_relaxed) & bit)) {
                        new_reasons |= bit;
                        reason_cb[b] = st->cb[0];
                    }
                }
            }
            if ((f & kCbRender) && full == kDevB && (all & (kWhyQuery | kWhyRb))) rs.add(RS::res_cbs_b);
            if (qo.ends_b) rs.add(RS::q_ends_b, qo.ends_b);
            if (qo.glitch) rs.add(RS::q_cross_glitch, qo.glitch);
            if (qo.desync) rs.add(RS::q_desync, qo.desync);
            if (qo.cross_new) rs.add(RS::q_cross_pools, qo.cross_new);
            for (uint32_t c = 0; c < qo.ncrossed && ncross < 16; ++c) crossed[ncross++] = Cross{qo.crossed[c], "submit"};
        }
        if (core.needs_marks(p->sr.slot, p->sr.seq)) add_marks(core, p->sr, kind, n, subs, fence);
    }
    p->force = any_force ? force : nullptr;
    if (route != Route::Mirror) p->both = both;
    process(md, *rd, act);
    for (uint32_t c = 0; c < ncross; ++c) log_cross(*rd, crossed[c].p, crossed[c].why);
    for (uint32_t b = 0; b < kWhyBits; ++b) {
        if (!(new_reasons & (1u << b))) continue;
        const uint32_t cid = g_why_cmd[b].load(std::memory_order_relaxed);
        WDB_LOG_INFO("AFR_BOTH_REASON dev=D%u reason=%s cmd=%s object=0x%llx name=-", rd->dev, why_name(1u << b),
                     cid && cid < kMirrorCmdCount ? kMirrorCmdNames[cid] : "-", u(handle_bits(reason_cb[b])));
    }
    if (plan_error) WDB_LOG_ERROR("AFR_RESULTS_PLAN_ERROR dev=D%u seq=%llu (a command buffer with results ran on B alone without a record slot, or a "
                                  "readback write and its GPU reader were split in one submit)", rd->dev, u(p->sr.seq));
}

void results_note_oom(MDev& md) {
    ResDev* rd = results_of(md);
    if (!rd) return;
    res_stats().add(RS::res_oom);
    static std::atomic<bool> once{false};
    if (!once.exchange(true))
        WDB_LOG_ERROR("AFR_RESULTS_OOM dev=D%u (no arena memory for a submit's results plan: the submit fails with VK_ERROR_OUT_OF_HOST_MEMORY)", rd->dev);
}

// results_gpu_read_sync's deps_all rounds of 16: enough for the default ring, bounded for any.
constexpr uint32_t kDepsAllRounds = 64;

void results_gpu_read_sync(MDev& md, ResPlan* p) {
    ResDev* rd = results_of(md);
    if (!rd || !p->active || (p->ndeps == 0 && !p->deps_all)) return;
    const uint64_t t0 = mono_ns();
    // More than 16 earlier records hit what A reads (deps_all): after the first 16, every earlier record not yet copied is waited
    // for and copied, 16 at a time, as if A read every paired allocation. Bounded: each round copies, drops or unpins what it
    // took; a round that took nothing, or B going, ends it.
    uint32_t rounds = 0;
again:
    for (uint32_t i = 0; i < p->ndeps; ++i) {
        const uint64_t dep = p->deps[i];
        bool done = false, fail = false;
        uint32_t spins = 0;
        while (!done && !fail) {
            Handle f = 0;
            RecState s;
            {
                std::lock_guard<std::mutex> lk(rd->mu);
                f = rd->core.rec_fence(dep);
                s = rd->core.rec_state(dep);
            }
            if (s == RecState::Dropped || !md.b_usable()) break;
            if (s == RecState::Submitted && f) {
                const int st = probe_status(&md, f);
                if (st > 0) done = true;
                else if (st < 0) fail = true;
            } else if (s == RecState::Submitted) {
                done = true;  // committed without a fence: B was degraded by its committer
            }
            if (done || fail) break;
            if (mono_ns() - t0 > md.wait_limit_ns) {
                fail = true;
                break;
            }
            if (spins++ < 20) sched_yield();
            else std::this_thread::sleep_for(std::chrono::microseconds(200));
            watchdog_tick(md);
        }
        if (fail && md.b_usable()) (void)fail_b(md, "afr results", "gpu read", "rb_gpu_read_timeout", VK_TIMEOUT, VK_SUCCESS);
        Actions act;
        {
            std::lock_guard<std::mutex> lk(rd->mu);
            if (done) rd->core.sync_deliver(dep, sink_of(md), act);  // unpins
            else rd->core.unpin(dep);
            unusable_locked(md, *rd, act);
        }
        process(md, *rd, act);
    }
    p->ndeps = 0;
    if (p->deps_all && md.b_usable() && rounds++ < kDepsAllRounds) {
        size_t k;
        {
            std::lock_guard<std::mutex> lk(rd->mu);
            k = rd->core.gpu_read_deps(nullptr, 0, true, p->sr.seq, p->deps, sizeof p->deps / sizeof p->deps[0]);
        }
        if (rounds == 1) {
            res_stats().add(RS::rb_deps_all);
            WDB_LOG_DEBUG("AFR_RB_DEPS_ALL dev=D%u seq=%llu (more than %zu earlier records under A's reads: every earlier record is copied first)", rd->dev,
                          u(p->sr.seq), sizeof p->deps / sizeof p->deps[0]);
        }
        p->ndeps = static_cast<uint32_t>(std::min<size_t>(k, sizeof p->deps / sizeof p->deps[0]));
        if (p->ndeps) goto again;
    }
    p->deps_all = false;
}

void results_b_submitted(MDev& md, ResPlan* p, VkQueue qb, VkResult r) {
    ResDev* rd = results_of(md);
    if (!rd || !p->active || p->closed) return;
    p->closed = true;
    if (p->sr.rec < 0) return;
    const uint64_t rec = static_cast<uint64_t>(p->sr.rec);
    if (r < 0) {
        {
            std::lock_guard<std::mutex> lk(rd->mu);
            rd->core.drop(rec, true);
        }
        log_lost(*rd, 1, p->sr.seq, "b_submit");
        return;
    }
    // The layer fence: an empty batch behind the application's on the same B queue (R7), under the same B queue mutex.
    VkFence f = VK_NULL_HANDLE;
    VkResult rf = afr_take_internal_fence(md, &f);
    if (rf == VK_SUCCESS) {
        const BSanctioned bs;  // B's half is in flight
        const BWatch watch(md);
        rf = dtab(&md, 1)->QueueSubmit(qb, 0, nullptr, f);
        if (btrace::on()) btrace::layer_submit(md, 1, qb, "results_fence", 0, nullptr, rf);
        if (rf != VK_SUCCESS) {
            dtab(&md, 1)->DestroyFence(md.dev[1], f, nullptr);  // never submitted
            f = VK_NULL_HANDLE;
        }
    } else {
        f = VK_NULL_HANDLE;
    }
    bool ok;
    {
        std::lock_guard<std::mutex> lk(rd->mu);
        ok = rd->core.commit(rec, handle_bits(f), mono_ns());
    }
    WDB_LOG_DEBUG("AFR_RB_REC dev=D%u seq=%llu q=%u kind=b fence=%d", rd->dev, u(p->sr.seq), p->sr.slot, f ? 1 : 0);
    if (!ok) {
        // Nothing could prove this B execution to a reader (integration note 2.2): B is degraded now rather than later.
        (void)fail_b(md, "afr results", "layer fence", "rb_no_fence", rf == VK_SUCCESS ? VK_ERROR_UNKNOWN : rf, VK_SUCCESS);
        Actions act;
        {
            std::lock_guard<std::mutex> lk(rd->mu);
            unusable_locked(md, *rd, act);
        }
        process(md, *rd, act);
    }
}

void results_finish(MDev& md, ResPlan* p, bool a_failed) {
    ResDev* rd = results_of(md);
    if (!rd || !p->active || p->closed) return;
    p->closed = true;
    for (uint32_t i = 0; i < p->ndeps; ++i) {  // pins of a submit that never got to its GPU-read sync
        std::lock_guard<std::mutex> lk(rd->mu);
        rd->core.unpin(p->deps[i]);
    }
    p->ndeps = 0;
    if (p->sr.rec < 0) return;
    {
        std::lock_guard<std::mutex> lk(rd->mu);
        rd->core.drop(static_cast<uint64_t>(p->sr.rec), !a_failed);
    }
    if (!a_failed) log_lost(*rd, 1, p->sr.seq, "b_unusable");
}

// ---- delivery points ----------------------------------------------------------------------------------------------------
void results_fence_done(MDev& md, const Wrapped* w, bool b, Trigger t) {
    ResDev* rd = busy(md);
    if (!rd || !w) return;
    deliver(md, *rd, [&](Actions& act) { rd->core.prove_fence(handle_bits(w), Proof{true, b}, t, sink_of(md), act); });
}

void results_timeline_done(MDev& md, const Wrapped* w, uint64_t value, bool b) {
    ResDev* rd = busy(md);
    if (!rd || !w) return;
    deliver(md, *rd, [&](Actions& act) { rd->core.prove_timeline(handle_bits(w), value, Proof{true, b}, Trigger::Sem, sink_of(md), act); });
}

void results_queue_idle(MDev& md, VkQueue a_queue, VkQueue b_queue) {
    ResDev* rd = busy(md);
    if (!rd || !b_queue) return;
    deliver(md, *rd, [&](Actions& act) {
        const uint8_t slot = rd->core.slot_for(handle_bits(b_queue), handle_bits(a_queue));
        if (slot != kSlotNone) rd->core.prove_slot(slot, handle_bits(a_queue), Proof{true, true}, Trigger::Idle, sink_of(md), act);
    });
}

void results_device_idle(MDev& md) {
    ResDev* rd = busy(md);
    if (!rd) return;
    deliver(md, *rd, [&](Actions& act) { rd->core.prove_all(Proof{true, true}, Trigger::Idle, sink_of(md), act); });
}

void results_poll(MDev& md, Trigger t) {
    ResDev* rd = busy(md);
    if (!rd) return;
    Actions act;
    {
        std::lock_guard<std::mutex> lk(rd->mu);
        unusable_locked(md, *rd, act);
        if (!rd->core.b_gone()) rd->core.poll(kSlotNone, probe_of(md), mono_ns(), rd->wait_limit_ns, rd->late, t, sink_of(md), act);
    }
    process(md, *rd, act);
}

}  // namespace afr

// ---- record-time hooks (runtime.h; called only while afr_results_on()) --------------------------------------------------
using namespace afr;

void afr_why_first(uint32_t why, uint32_t cmd_id) {
    for (uint32_t b = 0; b < kWhyBits; ++b) {
        if (!(why & (1u << b))) continue;
        uint32_t zero = 0;
        g_why_cmd[b].compare_exchange_strong(zero, cmd_id, std::memory_order_relaxed);
    }
}

// Ruling 60 (docs/AFR.md 5.4): the record-time reasons of a GPU buffer write (runtime.h afr_bufw_*; only while g_afr_bufw).
void afr_bufw_work_slow(CbState* st, uint8_t pf, uint32_t cmd_id) {
    uint32_t why = 0;
    if (pf & kFlagPipeBufW) why |= kWhyBufStorage;
    if (pf & kFlagPipeNoReflect) why |= kWhyBufUnreflected;
    if (pf & kFlagPipeBdaW) why |= kWhyBufBda;
    if ((st->afr_why & why) == why && (st->afr & kCbBoth)) return;  // already noted in this recording
    afr_note_both(st, why, cmd_id);
    if (st->dep) dep::note_bufw(st);
}
void afr_bufw_xfer_slow(CbState* st, VkBuffer, uint32_t cmd_id) {
    afr_note_both(st, kWhyBufXfer, cmd_id);
    if (st->dep) dep::note_bufw(st);
}

void afr_query_slow(CbState* st, VkQueryPool pool, uint32_t first, uint32_t count, QueryOp op, VkQueryResultFlags flags, uint32_t cmd_id) {
    ResDev* rd = rd_of(st);
    const Wrapped* w = checked(pool);
    QueryPoolCore* qx = rd ? query_ext(w) : nullptr;
    if (!qx) {  // not covered (spec 3.3 step 2): Stage 2a's kCbBoth with its reason
        const bool ts = op == QueryOp::Write || (w && wr_bits(w) == kPoolTimestamp);
        return afr_note_both(st, ts ? kWhyTimestamp : kWhyQueryOther, cmd_id);
    }
    AfrCbRec* r = rec_of(st);
    if (!r) return afr_note_both(st, kWhyRecFull, cmd_id);
    const NoteOut o = rec_note_query(*r, qx, first, count, op, flags, is_primary(st));
    st->afr_why |= o.why;
    if (o.why & kWhyRecFull) afr_note_both(st, kWhyRecFull, cmd_id);
    if (o.cross_first) {
        res_stats().add(RS::q_cross_pools);
        log_cross(*rd, qx, "record");
    }
}

void afr_rb_copy(CbState* st, VkBuffer dst, uint32_t n, const VkBufferCopy* r, uint32_t cid) {
    for (uint32_t i = 0; r && i < n; ++i) rb_note(st, dst, fp_buffer_copy(r[i]), cid);
}
void afr_rb_copy2(CbState* st, const VkCopyBufferInfo2* info, uint32_t cid) {
    for (uint32_t i = 0; info && info->pRegions && i < info->regionCount; ++i) rb_note(st, info->dstBuffer, fp_buffer_copy2(info->pRegions[i]), cid);
}
void afr_rb_image(CbState* st, VkImage src, VkBuffer dst, uint32_t n, const VkBufferImageCopy* r, uint32_t cid) {
    const VkFormat fmt = image_format(src);
    for (uint32_t i = 0; r && i < n; ++i) rb_note(st, dst, fp_buffer_image_copy(r[i], fmt), cid);
}
void afr_rb_image2(CbState* st, const VkCopyImageToBufferInfo2* info, uint32_t cid) {
    if (!info) return;
    const VkFormat fmt = image_format(info->srcImage);
    for (uint32_t i = 0; info->pRegions && i < info->regionCount; ++i) rb_note(st, info->dstBuffer, fp_buffer_image_copy2(info->pRegions[i], fmt), cid);
}
void afr_rb_query(CbState* st, VkQueryPool pool, uint32_t first, uint32_t count, VkBuffer dst, VkDeviceSize off, VkDeviceSize stride,
                  VkQueryResultFlags flags, uint32_t cid) {
    (void)first;
    const QueryPoolCore* qx = query_ext(checked(pool));
    rb_note(st, dst, fp_query_copy(off, stride, count, qx ? qx->values : 0, flags), cid);
}
void afr_rb_fill(CbState* st, VkBuffer dst, VkDeviceSize off, VkDeviceSize size, uint32_t cid) { rb_note(st, dst, Footprint{}, cid, true, off, size); }
void afr_rb_update(CbState* st, VkBuffer dst, VkDeviceSize off, VkDeviceSize size, uint32_t cid) { rb_note(st, dst, fp_update(off, size), cid); }
void afr_rb_marker(CbState* st, VkBuffer dst, VkDeviceSize off, uint32_t cid) { rb_note(st, dst, fp_marker(off), cid); }

void afr_read_slow(CbState* st, VkBuffer buf) {
    if (!rd_of(st)) return;
    RbTarget t;
    if (!mem_rb_target(as_wrapped(buf), &t) || t.state != RbTarget::Paired) return;
    if (AfrCbRec* r = rec_of(st)) rec_note_read(*r, t.alloc);
}

void afr_sets_slow(CbState* st, const VkDescriptorSet* sets, uint32_t n, uint32_t cid) {
    if (!rd_of(st)) return;
    AfrCbRec* r = rec_of(st);
    for (uint32_t i = 0; i < n; ++i) {
        const Wrapped* w = checked(sets[i]);
        if (!w) continue;
        if (r) rec_note_set(*r, w);
        if (wflags(w) & kFlagHostRead) afr_note_both(st, kWhyRbStorage, cid);
    }
}

void afr_merge_secondary(CbState* st, const CbState* sec) {
    ResDev* rd = rd_of(st);
    if (!rd || !sec->afr_rec) return;
    AfrCbRec* r = rec_of(st);
    if (!r) return afr_note_both(st, kWhyRecFull);
    QueryPoolCore* crossed[8];
    size_t nc = 0;
    const NoteOut o = rec_merge_secondary(*r, *sec->afr_rec, crossed, 8, &nc);
    st->afr_why |= o.why;
    if (o.why & kWhyRecFull) afr_note_both(st, kWhyRecFull);
    for (size_t i = 0; i < nc; ++i) {
        res_stats().add(RS::q_cross_pools);
        log_cross(*rd, crossed[i], "record");
    }
}

// post_create vkCreateQueryPool (codegen): a covered pool gets its per-query owners (spec 4.1).
void afr_on_create_query_pool(VkDevice device, const VkQueryPoolCreateInfo* ci, const VkAllocationCallbacks*, VkQueryPool* out) {
    if (!afr_results_on() || !ci || !out) return;
    MDev* md = md_of_device(device);
    ResDev* rd = md ? results_of(*md) : nullptr;
    Wrapped* w = checked(*out);
    if (!rd || !w) return;
    if (ci->queryType == VK_QUERY_TYPE_TIMESTAMP) wr_store(w, kPoolTimestamp);
    if (!query_type_covered(ci->queryType, rd->ts_raw)) return;
    auto* q = new (std::nothrow) QueryPoolCore(ci->queryType, ci->pipelineStatistics, ci->queryCount);
    if (!q) return;
    q->handle = handle_bits(*out);
    w->ext = q;
    res_stats().add(RS::q_pools);
}

// Hook (objects.cpp wrapped_ext_free).
void afr_query_pool_free(Wrapped* w) { delete static_cast<QueryPoolCore*>(w->ext); }

// ---- hand-written commands (mirror_overrides.txt) ----------------------------------------------------------------------
namespace {

// One run of queries B ran (integration note 2.4). Never WAIT on B, never B's availability as evidence (critique 1 and its
// review): the record of the submit that ran each query proves B finished, then one non-blocking B call reads it.
VkResult read_b_run(MDev& md, ResDev& rd, const Wrapped* w, const QueryPoolCore& qx, uint32_t q0, uint32_t n, size_t ds, void* data, VkDeviceSize stride,
                    VkQueryResultFlags flags, uint64_t t0, bool* waited) {
    const bool wait = (flags & VK_QUERY_RESULT_WAIT_BIT) != 0;
    ResStats& rs = res_stats();
    for (uint32_t q = q0; q < q0 + n; ++q) {
        const uint64_t own = qx.own(q);
        uint32_t spins = 0;
        for (;;) {
            Handle f = 0;
            uint64_t rec = 0;
            QWait s;
            {
                std::lock_guard<std::mutex> lk(rd.mu);
                s = rd.core.query_wait(qown_slot(own), qown_seq(own), &f, &rec);
            }
            if (s == QWait::Ready) break;
            if (s == QWait::Lost) {
                rs.add(RS::q_lost, n);
                return lost_fill(data, ds, stride, n, qx.values, flags);
            }
            if (s == QWait::Fence) {
                const int st = probe_status(&md, f);
                {
                    std::lock_guard<std::mutex> lk(rd.mu);
                    if (st > 0) rd.core.note_fence_done(rec);
                    rd.core.unpin(rec);
                }
                if (st > 0) continue;  // ask again: the fence may be an older record that held b_done back
                if (st < 0) return fail_b(md, "vkGetQueryPoolResults", "query pool", "b_error", VK_ERROR_DEVICE_LOST, VK_SUCCESS) < 0 ? VK_ERROR_DEVICE_LOST
                                                                                                                                   : lost_fill(data, ds, stride, n, qx.values, flags);
            }
            if (!wait) {  // not proven finished on B: as a native query not yet available
                rs.add(RS::q_poll_b);
                return not_ready_fill(data, ds, stride, n, qx.values, flags);
            }
            *waited = true;
            rs.add(RS::q_poll_b);
            if (mono_ns() - t0 > md.wait_limit_ns || !md.b_usable()) {
                const VkResult r = md.b_usable() ? fail_b(md, "vkGetQueryPoolResults", "query pool", "query_wait_timeout", VK_TIMEOUT, VK_SUCCESS) : VK_SUCCESS;
                if (r < 0) return VK_ERROR_DEVICE_LOST;
                rs.add(RS::q_lost, n);
                return lost_fill(data, ds, stride, n, qx.values, flags);
            }
            if (spins++ < 20) sched_yield();
            else std::this_thread::sleep_for(std::chrono::microseconds(200));
            watchdog_tick(md);
        }
    }
    if (!md.b_usable()) {
        rs.add(RS::q_lost, n);
        return lost_fill(data, ds, stride, n, qx.values, flags);
    }
    const BSanctioned bs;  // gated: in flight
    const auto fn = dtab(&md, 1)->GetQueryPoolResults;
    if (!fn) return VK_ERROR_EXTENSION_NOT_PRESENT;
    const VkResult r = fn(md.dev[1], handle_from<VkQueryPool>(w->real[1]), q0, n, ds, data, stride, b_read_flags(flags));
    if (r < 0) {
        const VkResult rr = fail_b(md, "vkGetQueryPoolResults", "query pool", "b_error", r, VK_SUCCESS);
        if (rr < 0) return rr;
        rs.add(RS::q_lost, n);
        return lost_fill(data, ds, stride, n, qx.values, flags);
    }
    return r;
}

}  // namespace

VKAPI_ATTR VkResult VKAPI_CALL hw_vkGetQueryPoolResults(VkDevice device, VkQueryPool pool, uint32_t first, uint32_t count, size_t dataSize, void* pData,
                                                        VkDeviceSize stride, VkQueryResultFlags flags) {
    return guard_ret<VkResult>("vkGetQueryPoolResults", VK_ERROR_OUT_OF_HOST_MEMORY, [&]() -> VkResult {
        MDev* md = md_of_device(device);
        if (!md) {
            count_drop(kCmd_vkGetQueryPoolResults, DropReason::NoState);
            return VK_ERROR_UNKNOWN;
        }
        const Wrapped* w = checked(pool);
        if (pool && !w) {
            log_bad_magic("vkGetQueryPoolResults");
            count_drop(kCmd_vkGetQueryPoolResults, DropReason::BadMagic);
            return VK_ERROR_UNKNOWN;
        }
        if (w && !(w->mask & kMaskA)) {
            count_drop(kCmd_vkGetQueryPoolResults, DropReason::MissingOnA);
            return VK_ERROR_UNKNOWN;
        }
        const auto fa = md->tab[0]->GetQueryPoolResults;
        if (!fa) {
            count_drop(kCmd_vkGetQueryPoolResults, DropReason::NoEntryPoint);
            return VK_ERROR_EXTENSION_NOT_PRESENT;
        }
        const VkQueryPool real_a = w ? handle_from<VkQueryPool>(w->real[0]) : VK_NULL_HANDLE;
        ResDev* rd = results_of(*md);
        const QueryPoolCore* qx = rd ? query_ext(w) : nullptr;
        if (!qx || count == 0) return fa(md->dev[0], real_a, first, count, dataSize, pData, stride, flags);  // Stage 2a's call
        ResStats& rs = res_stats();
        rs.add(RS::q_get);
        ArenaScope arena;
        QueryRun* runs = thread_arena().alloc_array<QueryRun>(count);
        if (!runs) return VK_ERROR_OUT_OF_HOST_MEMORY;
        const size_t nr = split_query_runs(*qx, first, count, md->b_usable(), runs, count);
        bool any_b = false;
        for (size_t i = 0; i < nr; ++i) any_b = any_b || runs[i].dev == RunDev::B;
        if (any_b) rs.add(RS::q_get_b);
        if (nr > 1) rs.add(RS::q_get_split);
        const uint64_t t0 = mono_ns();
        bool waited = false;
        VkResult acc = VK_SUCCESS;
        for (size_t i = 0; i < nr; ++i) {
            const QueryRun& run = runs[i];
            const uint64_t off = uint64_t{run.first - first} * stride;
            if (off > dataSize) break;
            const size_t ds = i + 1 == nr ? dataSize - off : static_cast<size_t>(query_run_bytes(run.count, stride, qx->values, flags));
            void* p = static_cast<unsigned char*>(pData) + off;
            VkResult r;
            if (run.dev == RunDev::A) {
                r = fa(md->dev[0], real_a, run.first, run.count, ds, p, stride, flags);
            } else if (run.dev == RunDev::Lost) {
                rs.add(RS::q_lost, run.count);
                if (!rd->qlost_logged.exchange(true, std::memory_order_relaxed))
                    WDB_LOG_WARN("AFR_QUERY_LOST dev=D%u pool=0x%llx first=%u count=%u wait=%d", rd->dev, u(handle_bits(pool)), run.first, run.count,
                                 (flags & VK_QUERY_RESULT_WAIT_BIT) ? 1 : 0);
                else
                    WDB_LOG_DEBUG("AFR_QUERY_LOST dev=D%u pool=0x%llx first=%u count=%u wait=%d", rd->dev, u(handle_bits(pool)), run.first, run.count,
                                  (flags & VK_QUERY_RESULT_WAIT_BIT) ? 1 : 0);
                r = lost_fill(p, ds, stride, run.count, qx->values, flags);
            } else {
                r = read_b_run(*md, *rd, w, *qx, run.first, run.count, ds, p, stride, flags, t0, &waited);
            }
            acc = combine_query_result(acc, r);
        }
        if (waited) {
            rs.add(RS::q_wait_b);
            rs.max(RS::q_wait_b_us_max, (mono_ns() - t0) / 1000);
        }
        return acc;
    });
}

namespace {
// The generated action (A, then B while it is in use), then the owners of a covered pool go back to "none" (spec 4.5).
void reset_query_pool(VkDevice device, VkQueryPool pool, uint32_t first, uint32_t count, bool ext) {
    const uint32_t id = ext ? kCmd_vkResetQueryPoolEXT : kCmd_vkResetQueryPool;
    MDev* md = md_of_device(device);
    if (!md) {
        count_drop(id, DropReason::NoState);
        return;
    }
    Wrapped* w = checked(pool);
    if (!w) {
        log_bad_magic(ext ? "vkResetQueryPoolEXT" : "vkResetQueryPool");
        count_drop(id, DropReason::BadMagic);
        return;
    }
    for (uint32_t d = 0; d < 2; ++d) {
        if (d == 1 && !b_live(md)) {
            count_drop(id, DropReason::BOutOfUse);
            break;
        }
        const BSanctioned bs(d == 1);  // the gate passed: in flight
        if (!((w->mask >> d) & 1u)) {
            count_drop(id, d == 0 ? DropReason::MissingOnA : DropReason::MissingOnB);
            continue;
        }
        const auto fn = ext ? dtab(md, d)->ResetQueryPoolEXT : dtab(md, d)->ResetQueryPool;
        if (!fn) {
            count_drop(id, DropReason::NoEntryPoint);
            continue;
        }
        fn(md->dev[d], handle_from<VkQueryPool>(w->real[d]), first, count);
    }
    ResDev* rd = results_of(*md);
    if (QueryPoolCore* qx = rd ? query_ext(w) : nullptr) {
        std::lock_guard<std::mutex> lk(rd->mu);
        qx->host_reset(first, count);
    }
}
}  // namespace

VKAPI_ATTR void VKAPI_CALL hw_vkResetQueryPool(VkDevice device, VkQueryPool pool, uint32_t first, uint32_t count) {
    guard_void("vkResetQueryPool", [&] { reset_query_pool(device, pool, first, count, false); });
}
VKAPI_ATTR void VKAPI_CALL hw_vkResetQueryPoolEXT(VkDevice device, VkQueryPool pool, uint32_t first, uint32_t count) {
    guard_void("vkResetQueryPoolEXT", [&] { reset_query_pool(device, pool, first, count, true); });
}

// The generated behaviour (both devices, A's status wins), plus an opportunistic delivery when A reports the event set (spec 7.5:
// the status itself is never delayed, objection 3).
VKAPI_ATTR VkResult VKAPI_CALL hw_vkGetEventStatus(VkDevice device, VkEvent event) {
    return guard_ret<VkResult>("vkGetEventStatus", VK_ERROR_OUT_OF_HOST_MEMORY, [&]() -> VkResult {
        MDev* md = md_of_device(device);
        if (!md) {
            count_drop(kCmd_vkGetEventStatus, DropReason::NoState);
            return VK_ERROR_UNKNOWN;
        }
        const Wrapped* w = checked(event);
        if (!w) {
            if (event) log_bad_magic("vkGetEventStatus");
            count_drop(kCmd_vkGetEventStatus, DropReason::BadMagic);
            return VK_ERROR_UNKNOWN;
        }
        VkResult res = VK_SUCCESS;
        VkResult ra = VK_SUCCESS;
        for (uint32_t d = 0; d < 2; ++d) {
            if (d == 1 && !b_live(md)) {
                count_drop(kCmd_vkGetEventStatus, DropReason::BOutOfUse);
                break;
            }
            const BSanctioned bs(d == 1);  // the gate passed: in flight
            if (!((w->mask >> d) & 1u)) {
                count_drop(kCmd_vkGetEventStatus, d == 0 ? DropReason::MissingOnA : DropReason::MissingOnB);
                continue;
            }
            const auto fn = dtab(md, d)->GetEventStatus;
            if (!fn) {
                count_drop(kCmd_vkGetEventStatus, DropReason::NoEntryPoint);
                continue;
            }
            const VkResult r = fn(md->dev[d], handle_from<VkEvent>(w->real[d]));
            if (d == 0) ra = r;
            if (d == 1 && md->report.caps.hetero) {  // chaos exec (VII10, 3.8.1 item 7): B's failure degrades B, A answers
                if (r < 0) (void)b_failed(*md, "vkGetEventStatus", r, ra, "chaos_b_error");
                continue;
            }
            res = ::wdb::mirror::worse(res, r);
        }
        if (ra == VK_EVENT_SET) results_poll(*md, Trigger::Event);
        return res;
    });
}

}  // namespace wdb::mirror
