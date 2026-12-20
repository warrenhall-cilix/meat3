// Pair mode diagnostics (pair_diag.h): GPU time per placement class and per list, what the buffer-writing lists are, time inside
// the driver's submit per thread, and buffer divergence between the cards. Measurement only, every knob off by default.
#include "layer/pair/pair_diag.h"

#include <algorithm>
#include <atomic>
#include <cinttypes>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <pthread.h>
#include <unistd.h>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "common/log.h"
#include "common/sigdefer.h"
#include "layer/guard.h"
#include "layer/mirror/spirv_reflect.h"
#include "layer/pair/pair_internal.h"

namespace wdb::pair {

const char* to_string(GCls c) {
    static const char* const k[] = {"owner_only", "owner_twin", "conflict", "both_bufw", "both_other", "twin", "loading", "conflict_owner", "accel"};
    return static_cast<size_t>(c) < sizeof(k) / sizeof(k[0]) ? k[static_cast<size_t>(c)] : "?";
}

GCls gcls_of(const Place& p, bool has_twin, Phase ph, uint32_t flags) {
    if (ph == Phase::Loading) return GCls::Loading;
    if (flags & kPcAccel) return GCls::Accel;  // round 5: builds / updates / copies an acceleration structure (both cards by rule)
    const uint32_t f = hv_store(flags);
    const bool conflict = (f & kPcBufw) && (f & kPcSide);
    // the buffer-writing lists with a host-visible side effect: on both cards (cf_both) or on the owner only (round 3: apart)
    if (conflict) return p.run == Run::Both ? GCls::Conflict : GCls::ConflictOwner;
    if (p.run == Run::Both) return (f & kPcBufw) ? GCls::BothBufw : GCls::BothOther;
    return has_twin ? GCls::OwnerTwin : GCls::OwnerOnly;
}

namespace {

constexpr uint32_t kClasses = static_cast<uint32_t>(GCls::kCount);
// stamps (each: a top-of-pipe and a bottom-of-pipe timestamp), a ring: each stamp command buffer is recorded at its slot's first use
// (on the pair driver about 130 us each: a small ring warms up within ~25 game frames) and reused once its results were read
constexpr uint32_t kSlots = 2048;
constexpr uint32_t kAsMax = 64;  // round 6 (ASCMP): structures per comparison
// stage 0 (SEGTIME): the stamp pool is cut into chunks of kSegChunk stamps; a recording takes chunks as it needs them (at most kSegMaxChunks)
constexpr uint32_t kSegChunk = 32, kSegChunks = 1024, kSegMaxChunks = 64;

uint64_t fnv(uint64_t h, uint64_t v) {
    for (int i = 0; i < 8; ++i) {
        h ^= (v >> (i * 8)) & 0xffu;
        h *= 1099511628211ull;
    }
    return h;
}

const char* usage_str(VkBufferUsageFlags u, char* buf, size_t n) {
    std::snprintf(buf, n, "%s%s%s%s%s%s%s", (u & VK_BUFFER_USAGE_STORAGE_BUFFER_BIT) ? "S" : "", (u & VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT) ? "T" : "",
                  (u & VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT) ? "I" : "", (u & VK_BUFFER_USAGE_VERTEX_BUFFER_BIT) ? "V" : "",
                  (u & VK_BUFFER_USAGE_INDEX_BUFFER_BIT) ? "X" : "", (u & VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT) ? "U" : "",
                  (u & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT) ? "A" : "");
    return buf;
}

std::string flag_names(uint32_t f) {
    static const struct {
        uint32_t bit;
        const char* n;
    } k[] = {{kPcRender, "render"}, {kPcQuery, "query"},   {kPcTs, "ts"},         {kPcBufwBind, "bufw_bind"}, {kPcXfer, "xfer"},
             {kPcUnknown, "unknown"}, {kPcEvent, "event"}, {kPcMarker, "marker"}, {kPcHvDst, "hvdst"},       {kPcBufwDst, "bufw_dst"},
             {kPcBufwXfb, "xfb"},     {kPcHvSet, "hvset"}, {kPcDescBuf, "descbuf"}, {kPcGpuWait, "gpuwait"}, {kPcQRead, "qread"},
             {kPcImgW, "imgw"}};  // round 14; SN2-IMAGE-STATE-PLAN.md P2
    std::string s;
    for (auto& e : k)
        if (f & e.bit) {
            if (!s.empty()) s += '+';
            s += e.n;
        }
    return s.empty() ? "-" : s;
}

}  // namespace

// ---- the state ------------------------------------------------------------------------------------------------------------------
struct Diag {
    PDev* pd = nullptr;
    bool gputime = false, lists = false, submit = false;
    bool pipe = false, appwait = false;  // round 4: raw records (pair_diag.h)
    bool probes = false;                 // round 4: WDB_PAIR_DIAG_PIPE=2
    uint32_t bufcmp = 0, bufcmp_mb = 64;
    std::mutex mu;  // everything below unless noted

    // object tables (LISTS, BUFCMP)
    struct Buf {
        VkDeviceSize size = 0;
        VkBufferUsageFlags usage = 0;
        uint32_t mem = 0;  // VkMemoryPropertyFlags once bound
        bool bound = false;
        uint64_t memh = 0;  // the memory it is bound to
        uint64_t seq = 0;  // creation ordinal (matches buffers across runs of a deterministic benchmark, roughly)
        // BUFCMP per-buffer results
        uint64_t scans = 0, diff_scans = 0, diff_bytes_sum = 0, diff_bytes_max = 0;
        uint64_t first_diff_off = UINT64_MAX;
    };
    std::unordered_map<uint64_t, Buf> bufs;
    uint64_t buf_seq = 0;
    std::unordered_map<uint64_t, uint64_t> bview_buf;  // texel buffer view -> buffer
    std::unordered_map<uint64_t, std::string> names;   // debug-utils object names (any object type)
    struct Mod {
        std::vector<mirror::spirv::StorageBinding> wb;  // writable storage buffers / texel buffers
        bool bda = false, unparsed = false;
    };
    std::unordered_map<uint64_t, Mod> mods;
    struct Pipe {
        std::vector<mirror::spirv::StorageBinding> wb;
        bool bda = false, unparsed = false, unknown_stage = false;
    };
    std::unordered_map<uint64_t, Pipe> pipes;
    // descriptor set contents: set -> binding -> element -> buffer (storage buffers and storage texel buffers only)
    std::unordered_map<uint64_t, std::unordered_map<uint32_t, std::vector<uint64_t>>> dsets;
    std::map<uint64_t, std::pair<uint64_t, uint64_t>> bda;  // device address -> (buffer, size)
    std::unordered_set<uint64_t> list_logged;              // LISTS: signatures already logged
    std::unordered_map<uint64_t, uint64_t> list_count;     // LISTS: occurrences per signature
    uint64_t list_lines = 0;

    // GPUTIME
    VkQueryPool qp = VK_NULL_HANDLE;
    bool host_reset = false;
    double period_ns = 1.0;
    uint64_t ts_mask = ~0ull;
    struct FamPool {
        VkCommandPool pool = VK_NULL_HANDLE;
        std::vector<VkCommandBuffer> stamps;  // per slot (recorded at first use)
        bool bad = false;
    };
    std::unordered_map<uint32_t, FamPool> fams;
    std::vector<uint8_t> slot_busy;  // 1: in flight
    uint32_t next_slot = 0;
    struct Rec {
        uint32_t slot0 = 0, n = 0;  // n application command buffers, n + 1 stamps
        uint32_t q = 0;
        uint8_t card = kCardA;
        uint64_t frame = 0;
        std::vector<CbMeta> meta;
        // round 4 (PIPE): the driver call and batch it went in (linked after the call), when it was made, the calibration's pin
        uint64_t call = 0, t_push = 0;
        uint32_t bidx = 0;
        bool linked = false, pinned = false;
    };
    std::deque<Rec> pending;
    uint64_t stamped_cbs = 0, stamped_batches = 0, skipped_full = 0, skipped_both = 0, lost = 0, read_batches = 0;
    // sums (ns) of the current interval and of the run, per card (A, B) and class
    double cls_ns[2][kClasses] = {}, cls_ns_run[2][kClasses] = {};
    uint64_t cls_n[2][kClasses] = {}, cls_n_run[2][kClasses] = {};
    double idle_ns[2] = {}, idle_ns_run[2] = {};  // gaps before a batch on its queue and card (waiting, or not yet submitted)
    // the same per queue (index < 8) and card: busy (the stamped command buffers) and idle (the gaps before stamped batches)
    double q_busy[2][8] = {}, q_idle[2][8] = {};
    uint64_t q_batches[2][8] = {};
    std::unordered_map<uint64_t, double> prev_end;  // (q, card) -> the last bottom-of-pipe stamp read (ticks)
    std::unordered_map<VkCommandBuffer, uint32_t> stamp_slot;  // round 4: a stamp command buffer -> its slot
    // round 13 (PAIR_SPLITTIME, WDB_PAIR_SPLIT=1): the run's stamped GPU time by the split decision of each list (index: SplitWhy; the
    // last: no decision), the lists, and the time weighted by the driver's owner-work share of the list (an estimate of what the card
    // that is not the owner skips); the lists the pool rule held only through timestamp-only pools (would split with WDB_PAIR_QP_TS=1)
    // and the split lists whose timestamp pools were BOTH-class
    static constexpr size_t kSw = static_cast<size_t>(SplitWhy::kCount) + 1;
    double sw_ns[kSw] = {}, sw_est[kSw] = {};
    uint64_t sw_n[kSw] = {};
    double tsw_ns = 0, tsw_est = 0, tss_ns = 0;
    uint64_t tsw_n = 0, tss_n = 0;

    // round 4: the raw record file (PIPE / APPWAIT) and the clock calibration thread
    std::mutex fmu;  // the file and everything under "under fmu"
    FILE* raw = nullptr;
    std::string raw_path;
    uint64_t raw_lines = 0, raw_bytes = 0;  // under fmu
    std::unordered_set<uint64_t> named;     // threads whose T record was written (under fmu)
    std::unordered_set<uint32_t> q_logged;  // queues whose Q record was written (under fmu)
    std::atomic<uint64_t> calls{0};
    std::thread calib;
    std::condition_variable calib_cv;
    bool calib_stop = false;       // under mu
    uint64_t calib_ok[2] = {}, calib_one_sided[2] = {}, calib_timeout[2] = {};  // under mu
    // APPWAIT: polls aggregated per (thread, object) (under amu)
    std::mutex amu;
    struct Poll {
        uint64_t last = 0, polls = 0, t_first = 0;
        bool seen = false;
    };
    std::unordered_map<uint64_t, Poll> polls;
    std::atomic<uint64_t> w_calls{0}, k_reads{0}, f_reads{0};
    struct Sig {
        double ns = 0, ns_iv = 0;
        uint64_t n = 0, n_iv = 0;
        GCls cls = GCls::OwnerOnly;
        uint32_t flags = 0, ndraw = 0, ndisp = 0, q = 0;
        uint8_t bpm = 0, cards = 0;
        std::shared_ptr<const std::vector<uint64_t>> pipes;  // P4-DIAG H
    };
    std::unordered_map<uint64_t, Sig> sigs;
    double ghost_stub_ns = 0;  // P4-DIAG G: the stamped time of the replay stubs (run so far, under mu)
    double ghost_side_ns = 0;  // P4-DIAG G: the stamped time of the lists ghost mode kept for a side effect (run so far, under mu)
    std::unordered_map<uint64_t, std::shared_ptr<const std::vector<uint64_t>>> pipes_of;  // P4-DIAG H: PCb::dsig -> the hashes (under mu)
    uint64_t frames_iv0 = 0, frames_run0 = 0, intervals = 0, frames_top0 = 0;  // frames_top0: the start of the PAIR_GPUTOP window

    // BUFCMP
    struct Region {
        uint64_t buf = 0, off = 0, size = 0, staging_off = 0;
    };
    VkBuffer stg[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    VkDeviceMemory stg_mem[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    unsigned char* stg_map[2] = {nullptr, nullptr};
    VkDeviceSize stg_size = 0;
    bool stg_bad = false;
    VkCommandPool cmp_pool = VK_NULL_HANDLE;
    uint32_t cmp_family = UINT32_MAX;
    VkCommandBuffer cmp_cb[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    VkFence cmp_fence = VK_NULL_HANDLE;
    bool scan_in_flight = false, cmp_busy = false;  // submitted / handed to the worker
    std::vector<Region> scan;
    uint64_t scan_frame = 0, scans = 0, scan_cursor_seq = 0, cand_n = 0, cand_bytes = 0, excluded_nosrc = 0;
    std::thread worker;
    std::condition_variable cv;
    bool stop = false;
    uint64_t bufdiff_lines = 0;

    // ASCMP (round 6, M5-REVIEW F3): each card's compacted size of the same structures, in slots of a layer query pool that only that card
    // writes (card A: [0, kAsMax), card B: [kAsMax, 2 kAsMax)), compared at a later present
    uint32_t ascmp = 0;
    std::unordered_map<uint64_t, uint64_t> as_q;  // structure -> the frame of the application's last compacted-size query of it
    VkQueryPool asq = VK_NULL_HANDLE;
    VkCommandPool as_pool = VK_NULL_HANDLE;
    uint32_t as_family = UINT32_MAX;
    VkCommandBuffer as_cb[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    VkFence as_fence = VK_NULL_HANDLE;
    bool as_bad = false, as_in_flight = false;
    std::vector<uint64_t> as_list;  // the structures of the comparison in flight
    uint64_t as_runs = 0, as_n = 0, as_equal = 0, as_differ = 0, as_unavail = 0, as_waits = 0, as_max_a_gt_b = 0, as_max_b_gt_a = 0, asdiff_lines = 0;

    // SEGTIME (stage 0, SUBLIST-DESIGN.md 4.4): timestamps written INTO the application's primary command buffers (DRY only) at every change
    // of the class model's span key, plus one at the start and one at the end; per span the GPU time between its two stamps
    bool segtime = false;
    VkQueryPool sqp = VK_NULL_HANDLE;
    std::vector<uint32_t> seg_free;   // free chunks
    std::vector<uint16_t> seg_ref;    // per chunk: its owners (the recording that writes it, the reads pending on it)
    struct SegRec {
        std::vector<uint32_t> chunks;
        std::vector<uint8_t> keys;  // the span key each stamp after the first ends
        uint32_t n = 0;             // stamps
        uint64_t frame = 0, sig = 0;
        GCls cls = GCls::OwnerOnly;
        uint32_t q = 0, unstamped = 0;
        SegState st;
    };
    std::deque<SegRec> seg_pending;
    static constexpr uint32_t kKeys = 16;
    // sums (ns) per span key: the whole interval, and per GPU-time class of the list (as GPUTIME classes it)
    double seg_ns[kKeys] = {}, seg_cls_ns[kClasses][kKeys] = {}, seg_ns_run[kKeys] = {}, seg_cls_ns_run[kClasses][kKeys] = {};
    uint64_t seg_lists = 0, seg_stamps = 0, seg_changes = 0, seg_key_changes = 0, seg_cls_lists[kClasses] = {}, seg_cls_changes[kClasses] = {};
    uint64_t seg_lists_run = 0, seg_changes_run = 0, seg_lost = 0, seg_read = 0, seg_unstamped = 0;
    std::atomic<uint64_t> seg_nochunk{0}, seg_secondary{0}, seg_incomplete{0}, seg_notdry{0};
    struct SegSig {
        double ns[kKeys] = {};
        uint64_t n = 0;
        GCls cls = GCls::OwnerOnly;
        uint32_t q = 0;
        uint64_t changes = 0, key_changes = 0, draws_o = 0, draws_b = 0, disp_o = 0, disp_b = 0, builds = 0, traces = 0, in_render = 0, in_query = 0,
                 in_cond = 0, forced = 0, undecided = 0, unstamped = 0;
    };
    std::unordered_map<uint64_t, SegSig> seg_sigs, seg_sigs_run;
};

namespace {

Diag* D(const PDev& pd) { return pd.diag; }

// ---- SEGTIME (stage 0): chunks of the stamp pool --------------------------------------------------------------------------------
void seg_unref_locked(Diag& g, uint32_t c) {
    if (c >= g.seg_ref.size() || !g.seg_ref[c]) return;
    if (--g.seg_ref[c]) return;
    DeviceData& dd = *g.pd->dd;
    if (g.host_reset) dd.table.ResetQueryPool(dd.device, g.sqp, c * kSegChunk, kSegChunk);  // (without host resets each use resets it in the list)
    g.seg_free.push_back(c);
}
// The pool index of the recording's next stamp (a new chunk when the last is full), or -1: no room, or a command reset would be needed
// inside a render scope (not allowed there).
int64_t seg_slot(Diag& g, PCb& q, VkCommandBuffer cb) {
    const uint32_t i = q.seg_n;
    if (i / kSegChunk >= q.seg_chunks.size()) {
        if (q.seg_chunks.size() >= kSegMaxChunks || (!g.host_reset && q.rdepth > 0)) return -1;
        uint32_t c = 0;
        {
            std::lock_guard<std::mutex> lk(g.mu);
            if (g.seg_free.empty()) {
                g.seg_nochunk.fetch_add(1, std::memory_order_relaxed);
                return -1;
            }
            c = g.seg_free.back();
            g.seg_free.pop_back();
            g.seg_ref[c] = 1;
        }
        q.seg_chunks.push_back(c);
        if (!g.host_reset) {
            if (g.pd->test_class) g.pd->test_class(cb, VK_PAIR_TEST_CLASS_LAYER_WDB, static_cast<uint32_t>(CKind::Query));  // the layer's own (pair mock)
            g.pd->dd->table.CmdResetQueryPool(cb, g.sqp, c * kSegChunk, kSegChunk);
        }
    }
    return static_cast<int64_t>(q.seg_chunks[i / kSegChunk]) * kSegChunk + i % kSegChunk;
}
bool seg_write(Diag& g, PCb& q, VkCommandBuffer cb) {
    const int64_t slot = seg_slot(g, q, cb);
    if (slot < 0) {
        q.seg_stamping = false;  // this recording is not timed (counted at its submit: seg_incomplete)
        return false;
    }
    // the pair mock (WDBPAIR_SEG=1) is told that this timestamp is the layer's own, not an application command left unclassed
    if (g.pd->test_class) g.pd->test_class(cb, VK_PAIR_TEST_CLASS_LAYER_WDB, static_cast<uint32_t>(CKind::Ts));
    g.pd->dd->table.CmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g.sqp, static_cast<uint32_t>(slot));
    ++q.seg_n;
    return true;
}
// Reads every pending recording whose stamps are there (FIFO), as read_stamps_locked does.
void read_seg_locked(Diag& g, uint64_t frame_now) {
    DeviceData& dd = *g.pd->dd;
    std::vector<uint64_t> v;
    std::vector<uint64_t> t;
    while (!g.seg_pending.empty()) {
        Diag::SegRec& r = g.seg_pending.front();
        if (r.frame + 2 > frame_now) break;
        bool all = true;
        t.assign(r.n, 0);
        for (size_t k = 0; all && k < r.chunks.size(); ++k) {
            const uint32_t first = static_cast<uint32_t>(k) * kSegChunk;
            if (first >= r.n) break;
            const uint32_t cnt = std::min(kSegChunk, r.n - first);
            v.assign(2 * cnt, 0);
            const VkResult res = dd.table.GetQueryPoolResults(dd.device, g.sqp, r.chunks[k] * kSegChunk, cnt, v.size() * sizeof(uint64_t), v.data(),
                                                              2 * sizeof(uint64_t), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
            all = res == VK_SUCCESS;
            for (uint32_t i = 0; all && i < cnt; ++i) {
                all = v[2 * i + 1] != 0;
                t[first + i] = v[2 * i] & g.ts_mask;
            }
        }
        if (!all && r.frame + 64 > frame_now) break;  // not there yet: keep the order
        if (!all) {
            ++g.seg_lost;
        } else {
            ++g.seg_read;
            const uint32_t ci = static_cast<uint32_t>(r.cls) < kClasses ? static_cast<uint32_t>(r.cls) : 0;
            Diag::SegSig& sg = g.seg_sigs[r.sig];
            Diag::SegSig& sr = g.seg_sigs_run[r.sig];
            for (uint32_t i = 1; i < r.n && i - 1 < r.keys.size(); ++i) {
                const double ns = t[i] > t[i - 1] ? static_cast<double>(t[i] - t[i - 1]) * g.period_ns : 0.0;
                const uint32_t key = r.keys[i - 1] & (Diag::kKeys - 1);
                g.seg_ns[key] += ns;
                g.seg_ns_run[key] += ns;
                g.seg_cls_ns[ci][key] += ns;
                g.seg_cls_ns_run[ci][key] += ns;
                sg.ns[key] += ns;
                sr.ns[key] += ns;
            }
            const SegState& st = r.st;
            for (Diag::SegSig* x : {&sg, &sr}) {
                ++x->n;
                x->cls = r.cls;
                x->q = r.q;
                x->changes += st.changes;
                x->key_changes += st.key_changes;
                x->draws_o += st.n[static_cast<size_t>(CKind::Draw)][1];
                x->draws_b += st.n[static_cast<size_t>(CKind::Draw)][2];
                x->disp_o += st.n[static_cast<size_t>(CKind::Dispatch)][1];
                x->disp_b += st.n[static_cast<size_t>(CKind::Dispatch)][2];
                x->builds += st.n[static_cast<size_t>(CKind::AccelBuild)][1] + st.n[static_cast<size_t>(CKind::AccelBuild)][2] +
                             st.n[static_cast<size_t>(CKind::AccelCopy)][1] + st.n[static_cast<size_t>(CKind::AccelCopy)][2];
                x->traces += st.n[static_cast<size_t>(CKind::Trace)][1] + st.n[static_cast<size_t>(CKind::Trace)][2];
                x->in_render += st.in_render_changes;
                x->in_query += st.in_query_changes;
                x->in_cond += st.in_cond_changes;
                x->forced += st.forced;
                x->undecided += st.undecided;
                x->unstamped += r.unstamped;
            }
            ++g.seg_lists;
            ++g.seg_lists_run;
            g.seg_stamps += r.n;
            g.seg_changes += st.changes;
            g.seg_changes_run += st.changes;
            g.seg_key_changes += st.key_changes;
            g.seg_unstamped += r.unstamped;
            ++g.seg_cls_lists[ci];
            g.seg_cls_changes[ci] += st.changes;
        }
        for (uint32_t c : r.chunks) seg_unref_locked(g, c);
        g.seg_pending.pop_front();
    }
}
// ms per frame of the span keys: owner (plain, structure work, trace), both (the same), none (no work: barriers, empty lists)
struct SegSum {
    double owner = 0, both = 0, none = 0, accel = 0, trace_o = 0, trace_b = 0, total = 0;
};
SegSum seg_sum(const double* ns) {
    SegSum s;
    for (uint32_t k = 0; k < Diag::kKeys; ++k) {
        const uint32_t c = k & 3u;
        s.total += ns[k];
        if (c == 1) s.owner += ns[k];
        else if (c == 2) s.both += ns[k];
        else s.none += ns[k];
        if (k & kSpanAccel) s.accel += ns[k];
        if ((k & kSpanTrace) && c == 1) s.trace_o += ns[k];
        if ((k & kSpanTrace) && c == 2) s.trace_b += ns[k];
    }
    return s;
}
double share(double both, double owner) { return both + owner > 0 ? both / (both + owner) : 0.0; }
void seg_log_locked(Diag& g, const char* why, double fr, bool run) {
    const double* ns = run ? g.seg_ns_run : g.seg_ns;
    const auto& cls = run ? g.seg_cls_ns_run : g.seg_cls_ns;
    const SegSum a = seg_sum(ns);
    // the lists a real run puts on both cards (the conflicts on both, the other buffer writers, the structure lists), the conflict lists
    // (wherever they run), the structure lists
    double both_ns[Diag::kKeys] = {}, cf_ns[Diag::kKeys] = {};
    for (uint32_t k = 0; k < Diag::kKeys; ++k) {
        for (GCls c : {GCls::Conflict, GCls::BothBufw, GCls::BothOther, GCls::Accel}) both_ns[k] += cls[static_cast<uint32_t>(c)][k];
        for (GCls c : {GCls::Conflict, GCls::ConflictOwner}) cf_ns[k] += cls[static_cast<uint32_t>(c)][k];
    }
    const SegSum b = seg_sum(both_ns), cf = seg_sum(cf_ns), ac = seg_sum(cls[static_cast<uint32_t>(GCls::Accel)]);
    const double m = 1e6 * fr;
    const uint64_t lists = run ? g.seg_lists_run : g.seg_lists, changes = run ? g.seg_changes_run : g.seg_changes;
    WDB_LOG_INFO("PAIR_SEGTIME dev=D%u why=%s frames=%.0f lists_f=%.2f stamps_f=%.1f ms_f=%.3f ms_f_owner=%.3f ms_f_both=%.3f ms_f_none=%.3f ms_f_accel=%.3f "
                 "ms_f_trace_owner=%.3f ms_f_trace_both=%.3f f_all=%.3f bothlists_ms_f=%.3f bothlists_f=%.3f bothlists_accel_ms_f=%.3f cf_ms_f=%.3f cf_f=%.3f "
                 "accel_lists_ms_f=%.3f accel_lists_f=%.3f accel_share_rt=%.3f changes_f=%.2f key_changes_f=%.2f bothlists_changes_f=%.2f unstamped=%" PRIu64
                 " lost=%" PRIu64 " incomplete=%" PRIu64 " nochunk=%" PRIu64 " secondary=%" PRIu64 " pending=%zu chunks_free=%zu",
                 g.pd->index, why, fr, static_cast<double>(lists) / fr, run ? 0.0 : static_cast<double>(g.seg_stamps) / fr, a.total / m, a.owner / m,
                 a.both / m, a.none / m, a.accel / m, a.trace_o / m, a.trace_b / m, share(a.both, a.owner), b.total / m, share(b.both, b.owner), b.accel / m,
                 cf.total / m, share(cf.both, cf.owner), ac.total / m, share(ac.both, ac.owner), a.total > 0 ? a.accel / a.total : 0.0,
                 static_cast<double>(changes) / fr, run ? 0.0 : static_cast<double>(g.seg_key_changes) / fr,
                 run ? 0.0
                     : static_cast<double>(g.seg_cls_changes[static_cast<uint32_t>(GCls::Conflict)] + g.seg_cls_changes[static_cast<uint32_t>(GCls::BothBufw)] +
                                           g.seg_cls_changes[static_cast<uint32_t>(GCls::BothOther)] + g.seg_cls_changes[static_cast<uint32_t>(GCls::Accel)]) / fr,
                 g.seg_unstamped, g.seg_lost, g.seg_incomplete.load(), g.seg_nochunk.load(), g.seg_secondary.load(), g.seg_pending.size(), g.seg_free.size());
    // the lists by GPU time (12 per interval, 40 for the run)
    auto& sigs = run ? g.seg_sigs_run : g.seg_sigs;
    std::vector<std::pair<double, uint64_t>> v;
    for (auto& [k, sg] : sigs) {
        double t = 0;
        for (double x : sg.ns) t += x;
        v.push_back({t, k});
    }
    std::sort(v.begin(), v.end(), [](auto& x, auto& y) { return x.first > y.first; });
    for (size_t i = 0; i < v.size() && i < (run ? 40u : 12u); ++i) {
        const Diag::SegSig& sg = sigs[v[i].second];
        if (!sg.n) continue;
        const SegSum x = seg_sum(sg.ns);
        const double n = static_cast<double>(sg.n);
        WDB_LOG_INFO("PAIR_SEG dev=D%u why=%s rank=%zu sig=%016" PRIx64 " class=%s q=%u per_frame=%.2f ms_f=%.3f ms_owner=%.3f ms_both=%.3f f_both=%.3f "
                     "ms_accel=%.3f ms_trace=%.3f ms_none=%.3f changes=%.1f key_changes=%.1f draws_owner=%.1f draws_both=%.1f disp_owner=%.1f disp_both=%.1f "
                     "builds=%.1f traces=%.1f in_render_changes=%.1f in_query_changes=%.1f condrender_changes=%.1f forced=%.1f undecided=%.1f unstamped=%.1f "
                     "(ms_* and counts per list occurrence)",
                     g.pd->index, why, i + 1, v[i].second, to_string(sg.cls), sg.q, n / fr, v[i].first / 1e6 / fr, x.owner / 1e6 / n, x.both / 1e6 / n,
                     share(x.both, x.owner), x.accel / 1e6 / n, (x.trace_o + x.trace_b) / 1e6 / n, x.none / 1e6 / n, sg.changes / n,
                     sg.key_changes / n, sg.draws_o / n, sg.draws_b / n, sg.disp_o / n, sg.disp_b / n, sg.builds / n, sg.traces / n, sg.in_render / n,
                     sg.in_query / n, sg.in_cond / n, sg.forced / n, sg.undecided / n, sg.unstamped / n);
    }
    if (!run) {
        for (uint32_t k = 0; k < Diag::kKeys; ++k) {
            g.seg_ns[k] = 0;
            for (uint32_t c = 0; c < kClasses; ++c) g.seg_cls_ns[c][k] = 0;
        }
        for (uint32_t c = 0; c < kClasses; ++c) g.seg_cls_lists[c] = g.seg_cls_changes[c] = 0;
        g.seg_lists = g.seg_stamps = g.seg_changes = g.seg_key_changes = 0;
        g.seg_sigs.clear();
    }
}

// ---- round 4: the raw record file --------------------------------------------------------------------------------------------------
// One line per record, fields separated by spaces; written under fmu, flushed at every present and at destroy (never fsync'd).
void raw_line(Diag& g, const char* fmt, ...) WDB_PRINTF(2, 3);
void raw_line(Diag& g, const char* fmt, ...) {
    if (!g.raw) return;
    va_list ap;
    va_start(ap, fmt);
    const int n = std::vfprintf(g.raw, fmt, ap);
    va_end(ap);
    std::fputc('\n', g.raw);
    ++g.raw_lines;
    if (n > 0) g.raw_bytes += static_cast<uint64_t>(n) + 1;
}
// the calling thread's T record (once per thread), under fmu
void name_thread_fmu(Diag& g, uint64_t tid) {
    if (!g.raw || !g.named.insert(tid).second) return;
    char nm[32] = {};
#if defined(__linux__) || defined(__APPLE__)
    pthread_getname_np(pthread_self(), nm, sizeof nm);
#endif
    for (char* c = nm; *c; ++c)
        if (*c == ' ' || *c < 0x21 || *c > 0x7e) *c = '_';
    raw_line(g, "T %" PRIu64 " %s", tid, nm[0] ? nm : "?");
}

// ---- GPUTIME: the stamp command buffers --------------------------------------------------------------------------------------------
VkCommandBuffer stamp_cb_locked(Diag& g, uint32_t family, uint32_t slot) {
    Diag::FamPool& f = g.fams[family];
    if (f.bad) return VK_NULL_HANDLE;
    DeviceData& dd = *g.pd->dd;
    if (!f.pool) {
        VkCommandPoolCreateInfo pci{};
        pci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        pci.queueFamilyIndex = family;
        if (dd.table.CreateCommandPool(dd.device, &pci, nullptr, &f.pool) != VK_SUCCESS) {
            f.bad = true;
            return VK_NULL_HANDLE;
        }
        f.stamps.assign(kSlots, VK_NULL_HANDLE);
    }
    VkCommandBuffer& cb = f.stamps[slot];
    if (cb) return cb;
    VkCommandBufferAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    ai.commandPool = f.pool;
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 1;
    VkCommandBuffer c = VK_NULL_HANDLE;
    if (dd.table.AllocateCommandBuffers(dd.device, &ai, &c) != VK_SUCCESS || !c) return VK_NULL_HANDLE;
    if (dd.set_loader_data) dd.set_loader_data(dd.device, c);
    else *reinterpret_cast<void**>(c) = *reinterpret_cast<void* const*>(dd.device);
    VkCommandBufferBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT;
    if (dd.table.BeginCommandBuffer(c, &bi) != VK_SUCCESS) return VK_NULL_HANDLE;
    if (!g.host_reset) dd.table.CmdResetQueryPool(c, g.qp, 2 * slot, 2);
    dd.table.CmdWriteTimestamp(c, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, g.qp, 2 * slot);
    dd.table.CmdWriteTimestamp(c, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g.qp, 2 * slot + 1);
    if (dd.table.EndCommandBuffer(c) != VK_SUCCESS) return VK_NULL_HANDLE;
    cb = c;
    g.stamp_slot[c] = slot;
    return cb;
}

// Reads back every pending record whose results are there (FIFO; stops at the first that is not, unless it is old).
void read_stamps_locked(Diag& g, uint64_t frame_now) {
    DeviceData& dd = *g.pd->dd;
    std::vector<uint64_t> v;
    while (!g.pending.empty()) {
        Diag::Rec& r = g.pending.front();
        if (r.frame + 2 > frame_now) break;
        if (r.pinned) break;  // round 4: the calibration thread polls its first stamp (at most ~40 ms)
        const uint32_t nq = 2 * (r.n + 1);
        v.assign(2 * nq, 0);
        const VkResult res = dd.table.GetQueryPoolResults(dd.device, g.qp, 2 * r.slot0, nq, v.size() * sizeof(uint64_t), v.data(), 2 * sizeof(uint64_t),
                                                          VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
        bool all = res == VK_SUCCESS;
        for (uint32_t i = 0; all && i < nq; ++i) all = v[2 * i + 1] != 0;
        if (!all) {
            if (r.frame + 64 > frame_now) break;  // not there yet: keep the order, try at the next present
            ++g.lost;
        } else {
            const int ci = r.card == kCardB ? 1 : 0;
            auto T = [&](uint32_t j) { return static_cast<double>(v[2 * (2 * j)] & g.ts_mask); };
            auto B = [&](uint32_t j) { return static_cast<double>(v[2 * (2 * j + 1)] & g.ts_mask); };
            const uint64_t key = (static_cast<uint64_t>(r.q) << 8) | r.card;
            auto pe = g.prev_end.find(key);
            if (pe != g.prev_end.end() && T(0) > pe->second && T(0) - pe->second < 1e9 / g.period_ns) {
                const double gap = (T(0) - pe->second) * g.period_ns;
                g.idle_ns[ci] += gap;
                g.idle_ns_run[ci] += gap;
                if (r.q < 8) g.q_idle[ci][r.q] += gap;
            }
            if (r.q < 8) ++g.q_batches[ci][r.q];
            g.prev_end[key] = B(r.n);
            if (g.pipe) {  // round 4: the batch's GPU start / end on its card (raw ticks), its busy time and its largest command buffer
                double busy = 0, mx = 0;
                uint32_t mcls = 0;
                uint64_t msig = 0;
                for (uint32_t j = 0; j < r.n; ++j) {
                    const double st = std::max(T(j), B(j)), en = B(j + 1);
                    const double ns = en > st ? (en - st) * g.period_ns : 0.0;
                    busy += ns;
                    if (ns >= mx) {
                        mx = ns;
                        mcls = static_cast<uint32_t>(r.meta[j].cls);
                        msig = r.meta[j].sig;
                    }
                }
                uint32_t clsmask = 0, fmask = 0;
                for (uint32_t j = 0; j < r.n; ++j) {
                    clsmask |= 1u << static_cast<uint32_t>(r.meta[j].cls);
                    fmask |= r.meta[j].flags;  // round 14: the command buffers' kPc* flags ORed (kPcGpuWait / kPcQRead recorded under PIPE)
                }
                std::lock_guard<std::mutex> fl(g.fmu);
                raw_line(g, "G %" PRIu64 " %u %c %u %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64 " %.0f %.0f %s %x %016" PRIx64 " %u %x", r.linked ? r.call : 0,
                         r.bidx, ci ? 'B' : 'A', r.q, r.frame, v[0] & g.ts_mask, v[2] & g.ts_mask, v[2 * (2 * r.n + 1)] & g.ts_mask, busy, mx,
                         to_string(static_cast<GCls>(mcls)), clsmask, msig, r.n, fmask);
            }
            for (uint32_t j = 0; j < r.n; ++j) {
                const double start = std::max(T(j), B(j)), end = B(j + 1);
                const double ns = end > start ? (end - start) * g.period_ns : 0.0;
                const CbMeta& m = r.meta[j];
                const uint32_t c = static_cast<uint32_t>(m.cls);
                g.cls_ns[ci][c] += ns;
                g.cls_ns_run[ci][c] += ns;
                if (r.q < 8) g.q_busy[ci][r.q] += ns;
                ++g.cls_n[ci][c];
                ++g.cls_n_run[ci][c];
                if (g.pd->split_on()) {  // round 13: PAIR_SPLITTIME
                    const size_t k = m.sw < static_cast<uint8_t>(SplitWhy::kCount) ? m.sw : Diag::kSw - 1;
                    const double own = (m.own_w + m.both_w) ? static_cast<double>(m.own_w) / static_cast<double>(m.own_w + m.both_w) : 0.0;
                    g.sw_ns[k] += ns;
                    g.sw_est[k] += ns * own;
                    ++g.sw_n[k];
                    if (m.qp_ts_would) {
                        g.tsw_ns += ns;
                        g.tsw_est += ns * own;
                        ++g.tsw_n;
                    }
                    if (m.qp_ts_split) {
                        g.tss_ns += ns;
                        ++g.tss_n;
                    }
                }
                Diag::Sig& s = g.sigs[m.sig];
                s.ns += ns;
                s.ns_iv += ns;
                ++s.n;
                ++s.n_iv;
                s.cls = m.cls;
                s.flags |= m.flags;
                s.ndraw = std::max(s.ndraw, m.ndraw);
                s.ndisp = std::max(s.ndisp, m.ndisp);
                s.bpm |= m.bpm;
                s.q = r.q;
                s.cards |= r.card;
                if (!s.pipes) s.pipes = m.pipes;
                if (m.ghost_side) g.ghost_side_ns += ns;
                if (m.ghost_stub) g.ghost_stub_ns += ns;
            }
            ++g.read_batches;
        }
        if (g.host_reset) dd.table.ResetQueryPool(dd.device, g.qp, 2 * r.slot0, nq);
        for (uint32_t i = 0; i <= r.n; ++i) g.slot_busy[r.slot0 + i] = 0;
        g.pending.pop_front();
    }
}

// Round 13 (M9-SPLIT.md 13): PAIR_SPLITTIME, the run so far (every stamp read), per frame over the frames presented.
void log_splittime_locked(Diag& g, const char* why, double fr) {
    const PDev& pd = *g.pd;
    auto ms = [&](double ns) { return ns / 1e6 / fr; };
    auto nf = [&](uint64_t n) { return static_cast<double>(n) / fr; };
    double tot = 0, both = 0, whole = 0, whole_est = 0;
    uint64_t lists = 0, nboth = 0, nwhole = 0;
    for (size_t k = 0; k < Diag::kSw; ++k) {
        tot += g.sw_ns[k];
        lists += g.sw_n[k];
        if (k >= static_cast<size_t>(SplitWhy::Unknown) && k < static_cast<size_t>(SplitWhy::kCount)) {
            whole += g.sw_ns[k];
            whole_est += g.sw_est[k];
            nwhole += g.sw_n[k];
        }
    }
    const size_t ks = static_cast<size_t>(SplitWhy::Split);
    both = whole + g.sw_ns[ks];
    nboth = nwhole + g.sw_n[ks];
    std::string r;
    char b[96];
    for (size_t k = static_cast<size_t>(SplitWhy::Unknown); k < static_cast<size_t>(SplitWhy::kCount); ++k) {
        std::snprintf(b, sizeof b, " %s=%.3f/%.2f/%.3f", to_string(static_cast<SplitWhy>(k)), ms(g.sw_ns[k]), nf(g.sw_n[k]), ms(g.sw_est[k]));
        r += b;
    }
    WDB_LOG_INFO("PAIR_SPLITTIME dev=D%u why=%s split=%s qp_ts=%d frames=%.0f lists=%" PRIu64 " ms_f=%.3f one_ms_f=%.3f loading_ms_f=%.3f none_ms_f=%.3f "
                 "both_ms_f=%.3f split_ms_f=%.3f whole_ms_f=%.3f both_n_f=%.2f split_n_f=%.2f whole_n_f=%.2f split_skip_est_ms_f=%.3f "
                 "whole_skip_est_ms_f=%.3f ts_would_ms_f=%.3f ts_would_n_f=%.2f ts_would_skip_est_ms_f=%.3f ts_split_ms_f=%.3f ts_split_n_f=%.2f "
                 "(stamped GPU time of the lists by the split decision, per frame: one card, Loading, no decision; both cards split / whole; "
                 "skip_est = time x the driver's owner-work share of the list (draws / dispatches predicated), an estimate of what the card that is "
                 "not the owner skips; ts_would = whole only through timestamp-only pools (split with WDB_PAIR_QP_TS=1); ts_split = split with "
                 "timestamp pools BOTH-class. Whole by reason, ms_f/lists_f/skip_est_ms_f):%s",
                 pd.index, why, to_string(pd.split), pd.qp_ts ? 1 : 0, fr, lists, ms(tot), ms(g.sw_ns[static_cast<size_t>(SplitWhy::NotBoth)]),
                 ms(g.sw_ns[static_cast<size_t>(SplitWhy::Loading)]), ms(g.sw_ns[Diag::kSw - 1]), ms(both), ms(g.sw_ns[ks]), ms(whole), nf(nboth),
                 nf(g.sw_n[ks]), nf(nwhole), ms(g.sw_est[ks]), ms(whole_est), ms(g.tsw_ns), nf(g.tsw_n), ms(g.tsw_est), ms(g.tss_ns), nf(g.tss_n),
                 r.c_str());
}

void log_top_locked(Diag& g, const char* why, double frames, bool run) {
    std::vector<std::pair<double, uint64_t>> v;
    for (auto& [k, s] : g.sigs) v.push_back({run ? s.ns : s.ns_iv, k});
    std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.first > b.first; });
    const size_t top = run ? 40 : 12;
    for (size_t i = 0; i < v.size() && i < top; ++i) {
        const Diag::Sig& s = g.sigs[v[i].second];
        const double n = static_cast<double>(run ? s.n : s.n_iv);
        if (n == 0) continue;
        const std::string pipes = g.pd->po && g.gputime ? " pipes=" + pipes_str(s.pipes ? *s.pipes : std::vector<uint64_t>{}) : std::string();  // P4-DIAG H
        WDB_LOG_INFO("PAIR_GPUTOP dev=D%u why=%s rank=%zu sig=%016" PRIx64 " class=%s q=%u cards=%s ms_f=%.3f per_frame=%.2f us_each=%.1f draws=%u "
                     "dispatches=%u bp=%s flags=%s%s",
                     g.pd->index, why, i + 1, v[i].second, to_string(s.cls), s.q, card_name(s.cards), v[i].first / 1e6 / frames, n / frames,
                     v[i].first / 1e3 / n, s.ndraw, s.ndisp, s.bpm == 3 ? "gfx+cs" : s.bpm == 2 ? "cs" : s.bpm == 1 ? "gfx" : "-",
                     flag_names(s.flags).c_str(), pipes.c_str());
    }
}

// ---- LISTS ------------------------------------------------------------------------------------------------------------------------
std::string name_of_locked(const Diag& g, uint64_t h) {
    auto it = g.names.find(h);
    return it == g.names.end() ? std::string("-") : it->second;
}

std::string pipe_reasons_locked(const Diag& g, uint64_t p) {
    auto it = g.pipes.find(p);
    if (it == g.pipes.end()) return "unknown_pipeline(counted_writing)";
    const Diag::Pipe& x = it->second;
    std::string s;
    char b[96];
    for (const auto& w : x.wb) {
        std::snprintf(b, sizeof b, "%s%s(set%u.b%u%s)", s.empty() ? "" : ",", w.texel ? "texel_buffer" : "ssbo", w.set, w.binding, w.array ? ",array" : "");
        s += b;
    }
    if (x.bda) s += s.empty() ? "bda_store" : ",bda_store";
    if (x.unparsed) s += s.empty() ? "unreflected" : ",unreflected";
    if (x.unknown_stage) s += s.empty() ? "unknown_module" : ",unknown_module";
    return s.empty() ? "none" : s;
}

struct BufSum {
    uint64_t n = 0, bytes = 0, hv_n = 0, hv_bytes = 0, dl_n = 0, dl_bytes = 0, unknown = 0;
    std::vector<std::pair<uint64_t, uint64_t>> dl;  // (size, buffer)
    void add(const Diag& g, uint64_t b) {
        auto it = g.bufs.find(b);
        ++n;
        if (it == g.bufs.end() || !it->second.bound) {
            ++unknown;
            return;
        }
        bytes += it->second.size;
        if (it->second.mem & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) {
            ++hv_n;
            hv_bytes += it->second.size;
        } else {
            ++dl_n;
            dl_bytes += it->second.size;
            dl.push_back({it->second.size, b});
        }
    }
    std::string str(const Diag& g) {
        char b[256];
        std::snprintf(b, sizeof b, "n=%" PRIu64 " MiB=%.1f hv=%" PRIu64 "/%.1fMiB dl=%" PRIu64 "/%.1fMiB unknown=%" PRIu64, n, bytes / 1048576.0, hv_n,
                      hv_bytes / 1048576.0, dl_n, dl_bytes / 1048576.0, unknown);
        std::string s = b;
        std::sort(dl.begin(), dl.end(), [](auto& x, auto& y) { return x.first > y.first; });
        for (size_t i = 0; i < dl.size() && i < 4; ++i) {
            auto it = g.bufs.find(dl[i].second);
            char u[16];
            std::snprintf(b, sizeof b, " dl%zu=0x%" PRIx64 ":%.2fMiB:%s:seq%" PRIu64 ":%s", i, dl[i].second, dl[i].first / 1048576.0,
                          usage_str(it->second.usage, u, sizeof u), it->second.seq, name_of_locked(g, dl[i].second).c_str());
            s += b;
        }
        return s;
    }
};

void log_list_locked(Diag& g, uint32_t q, const CbMeta& m, uint64_t frame) {
    PCb* p = g.pd->t.cbs.find(reinterpret_cast<uintptr_t>(m.cb));
    const CbDiag* d = p ? p->dg.get() : nullptr;
    std::string wp;
    BufSum via_sets, push, bda, rb;
    if (d) {
        std::unordered_set<uint64_t> wpipes;
        for (const CbDiag::WSet& w : d->wsets) wpipes.insert(w.pipe);
        for (uint64_t pp : d->pipes) {
            auto it = g.pipes.find(pp);
            const bool writes = it == g.pipes.end() || !it->second.wb.empty() || it->second.bda || it->second.unparsed || it->second.unknown_stage;
            if (!writes) continue;
            char b[64];
            std::snprintf(b, sizeof b, "%s0x%" PRIx64 "[", wp.empty() ? "" : " ", pp);
            wp += b;
            wp += pipe_reasons_locked(g, pp);
            wp += "|" + name_of_locked(g, pp) + "]";
        }
        // the storage buffers reachable through the sets bound with a writing pipeline, at its writable bindings
        std::unordered_set<uint64_t> seen;
        for (const CbDiag::WSet& w : d->wsets) {
            auto pit = g.pipes.find(w.pipe);
            auto sit = g.dsets.find(w.set);
            if (pit == g.pipes.end() || sit == g.dsets.end()) continue;
            for (const auto& sb : pit->second.wb) {
                if (sb.set != w.idx) continue;
                auto bit = sit->second.find(sb.binding);
                if (bit == sit->second.end()) continue;
                for (uint64_t buf : bit->second)
                    if (buf && seen.insert(buf).second) via_sets.add(g, buf);
            }
        }
        std::unordered_set<uint64_t> s2;
        for (uint64_t b : d->push_bufs)
            if (s2.insert(b).second) push.add(g, b);
        s2.clear();
        for (uint64_t b : d->bda_bufs)
            if (s2.insert(b).second) bda.add(g, b);
        for (const auto& r : d->readbacks) rb.add(g, r.first);
    }
    WDB_LOG_INFO("PAIR_LIST dev=D%u sig=%016" PRIx64 " frame=%" PRIu64 " q=%u class=%s bp=%s draws=%u dispatches=%u flags=%s pipelines=%zu label=%s "
                 "writing=[%s] wsets=%zu via_sets{%s} push_desc{%s} bda_in_push_constants{%s} readbacks{%s}%s",
                 g.pd->index, m.sig, frame, q, to_string(m.cls), m.bpm == 3 ? "gfx+cs" : m.bpm == 2 ? "cs" : m.bpm == 1 ? "gfx" : "-", m.ndraw, m.ndisp,
                 flag_names(m.flags).c_str(), d ? d->pipes.size() : 0, d && !d->label.empty() ? d->label.c_str() : "-", wp.c_str(), d ? d->wsets.size() : 0,
                 via_sets.str(g).c_str(), push.str(g).c_str(), bda.str(g).c_str(), rb.str(g).c_str(), d ? "" : " (no record: the command buffer was not seen)");
}

// ---- BUFCMP ---------------------------------------------------------------------------------------------------------------------
uint32_t find_mem(const PDev& pd, uint32_t bits, VkMemoryPropertyFlags want) {
    for (uint32_t i = 0; i < pd.mem_count; ++i)
        if ((bits & (1u << i)) && (pd.mem_flags[i] & want) == want) return i;
    return UINT32_MAX;
}

bool staging_locked(Diag& g) {
    if (g.stg[0] || g.stg_bad) return !g.stg_bad;
    DeviceData& dd = *g.pd->dd;
    g.stg_size = static_cast<VkDeviceSize>(g.bufcmp_mb) << 20;
    for (int c = 0; c < 2; ++c) {
        VkBufferCreateInfo bci{};
        bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bci.size = g.stg_size;
        bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        if (dd.table.CreateBuffer(dd.device, &bci, nullptr, &g.stg[c]) != VK_SUCCESS) {
            g.stg_bad = true;
            return false;
        }
        VkMemoryRequirements mr{};
        dd.table.GetBufferMemoryRequirements(dd.device, g.stg[c], &mr);
        uint32_t t = find_mem(*g.pd, mr.memoryTypeBits,
                              VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
        if (t == UINT32_MAX) t = find_mem(*g.pd, mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        VkMemoryAllocateInfo mai{};
        mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        mai.allocationSize = mr.size;
        mai.memoryTypeIndex = t;
        void* map = nullptr;
        if (t == UINT32_MAX || dd.table.AllocateMemory(dd.device, &mai, nullptr, &g.stg_mem[c]) != VK_SUCCESS ||
            dd.table.BindBufferMemory(dd.device, g.stg[c], g.stg_mem[c], 0) != VK_SUCCESS ||
            dd.table.MapMemory(dd.device, g.stg_mem[c], 0, VK_WHOLE_SIZE, 0, &map) != VK_SUCCESS) {
            g.stg_bad = true;
            return false;
        }
        g.stg_map[c] = static_cast<unsigned char*>(map);
    }
    VkFenceCreateInfo fci{};
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    if (dd.table.CreateFence(dd.device, &fci, nullptr, &g.cmp_fence) != VK_SUCCESS) g.stg_bad = true;
    return !g.stg_bad;
}

bool candidate(const Diag::Buf& b) {
    return b.bound && !(b.mem & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) &&
           (b.usage & (VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
                       VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT));
}

// The next regions in creation order from the cursor, up to the staging size (a buffer larger than the rest is cut).
void pick_regions_locked(Diag& g) {
    g.scan.clear();
    std::vector<std::pair<uint64_t, uint64_t>> c;  // (seq, buffer)
    g.cand_n = g.cand_bytes = g.excluded_nosrc = 0;
    for (auto& [h, b] : g.bufs) {
        if (!candidate(b)) continue;
        if (!(b.usage & VK_BUFFER_USAGE_TRANSFER_SRC_BIT)) {
            ++g.excluded_nosrc;
            continue;
        }
        ++g.cand_n;
        g.cand_bytes += b.size;
        c.push_back({b.seq, h});
    }
    std::sort(c.begin(), c.end());
    if (c.empty()) return;
    size_t i = std::lower_bound(c.begin(), c.end(), std::make_pair(g.scan_cursor_seq, uint64_t{0})) - c.begin();
    if (i >= c.size()) i = 0;
    uint64_t used = 0;
    for (size_t k = 0; k < c.size() && used < g.stg_size; ++k) {
        const auto& e = c[(i + k) % c.size()];
        const Diag::Buf& b = g.bufs[e.second];
        const uint64_t sz = std::min<uint64_t>(b.size, g.stg_size - used) & ~uint64_t{3};
        if (!sz) break;
        g.scan.push_back({e.second, 0, sz, used});
        used += (sz + 255) & ~uint64_t{255};
        g.scan_cursor_seq = b.seq + 1;
    }
}

void record_copy(Diag& g, VkCommandBuffer cb, int c) {
    DeviceData& dd = *g.pd->dd;
    VkCommandBufferBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    dd.table.BeginCommandBuffer(cb, &bi);
    VkMemoryBarrier mb{};
    mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    dd.table.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
    for (const Diag::Region& r : g.scan) {
        VkBufferCopy bc{};
        bc.srcOffset = r.off;
        bc.dstOffset = r.staging_off;
        bc.size = r.size;
        dd.table.CmdCopyBuffer(cb, reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(r.buf)), g.stg[c], 1, &bc);
    }
    mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    dd.table.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
    dd.table.EndCommandBuffer(cb);
}

// The worker: compares the two staging copies of a finished scan.
void compare_scan(Diag& g) {
    std::vector<Diag::Region> scan;
    uint64_t frame = 0, k = 0;
    {
        std::lock_guard<std::mutex> lk(g.mu);
        scan = g.scan;
        frame = g.scan_frame;
        k = g.scans;
    }
    uint64_t diff_bufs = 0, diff_bytes = 0, bytes = 0;
    struct Res {
        uint64_t buf, bytes, first;
    };
    std::vector<Res> res;
    for (const Diag::Region& r : scan) {
        const unsigned char* a = g.stg_map[0] + r.staging_off;
        const unsigned char* b = g.stg_map[1] + r.staging_off;
        uint64_t d = 0, first = UINT64_MAX;
        const uint64_t words = r.size / 8;
        for (uint64_t blk = 0; blk < words; blk += 512) {  // 4 KiB blocks: memcmp first, words only where a block differs
            const uint64_t e = std::min<uint64_t>(words, blk + 512);
            if (!std::memcmp(a + blk * 8, b + blk * 8, (e - blk) * 8)) continue;
            for (uint64_t w = blk; w < e; ++w) {
                uint64_t x, y;
                std::memcpy(&x, a + w * 8, 8);
                std::memcpy(&y, b + w * 8, 8);
                if (x != y) {
                    d += 8;
                    if (first == UINT64_MAX) first = w * 8;
                }
            }
        }
        bytes += r.size;
        res.push_back({r.buf, d, first});
        if (d) {
            ++diff_bufs;
            diff_bytes += d;
        }
    }
    std::lock_guard<std::mutex> lk(g.mu);
    for (const Res& x : res) {
        auto it = g.bufs.find(x.buf);
        if (it == g.bufs.end()) continue;
        Diag::Buf& b = it->second;
        ++b.scans;
        if (x.bytes) {
            ++b.diff_scans;
            b.diff_bytes_sum += x.bytes;
            b.diff_bytes_max = std::max(b.diff_bytes_max, x.bytes);
            b.first_diff_off = std::min(b.first_diff_off, x.first);
            if (g.bufdiff_lines < 400) {
                ++g.bufdiff_lines;
                char u[16];
                WDB_LOG_INFO("PAIR_BUFDIFF dev=D%u scan=%" PRIu64 " frame=%" PRIu64 " buf=0x%" PRIx64 " seq=%" PRIu64 " size=%" PRIu64 " usage=%s name=%s "
                             "diff_bytes=%" PRIu64 " first_diff=%" PRIu64 " scans=%" PRIu64 " diff_scans=%" PRIu64,
                             g.pd->index, k, frame, x.buf, b.seq, static_cast<uint64_t>(b.size), usage_str(b.usage, u, sizeof u),
                             name_of_locked(g, x.buf).c_str(), x.bytes, x.first, b.scans, b.diff_scans);
            }
        }
    }
    WDB_LOG_INFO("PAIR_BUFCMP dev=D%u scan=%" PRIu64 " frame=%" PRIu64 " regions=%zu MiB=%.1f differ_buffers=%" PRIu64 " differ_MiB=%.3f candidates=%" PRIu64
                 " candidate_MiB=%.1f excluded_no_transfer_src=%" PRIu64,
                 g.pd->index, k, frame, scan.size(), bytes / 1048576.0, diff_bufs, diff_bytes / 1048576.0, g.cand_n, g.cand_bytes / 1048576.0,
                 g.excluded_nosrc);
    g.cmp_busy = false;
    g.scan_in_flight = false;
}

// round 4 (PIPE): the clock calibration. Every ~120 ms, alternately per card, the newest stamped batch made in the last 2 ms is pinned
// (its slot is not read back or reset meanwhile) and its first timestamp polled without waiting until it lands. The GPU tick then
// lies between the start of the last poll that did not see it and the end of the poll that did (a few us apart), so each sample
// brackets that card's clock against the processor's. A sample whose first poll already saw it only bounds it from above
// (lo=0). C records; the analyser fits offset and drift per card. Card B is sampled only when card B runs stamped batches.
void calib_main(Diag* g) {
    DeviceData& dd = *g->pd->dd;
    int c = 0;
    std::unique_lock<std::mutex> lk(g->mu);
    while (!g->calib_stop) {
        g->calib_cv.wait_for(lk, std::chrono::milliseconds(120));
        if (g->calib_stop) break;
        c ^= 1;
        const uint8_t card = c ? kCardB : kCardA;
        const uint64_t now = diag_ns();
        Diag::Rec* pick = nullptr;
        for (auto it = g->pending.rbegin(); it != g->pending.rend(); ++it) {
            if (!it->t_push || now > it->t_push + 2000000) break;
            if (it->card == card && !it->pinned) {
                pick = &*it;
                break;
            }
        }
        if (!pick) continue;
        pick->pinned = true;
        const uint32_t slot = pick->slot0;
        const uint64_t frame = pick->frame;
        lk.unlock();
        uint64_t v[2] = {0, 0}, t_prev = 0, lo = 0, hi = 0, polls = 0;
        bool miss = false, ok = false;
        const uint64_t t_begin = diag_ns();
        for (;;) {
            const uint64_t ts = diag_ns();
            const VkResult r = dd.table.GetQueryPoolResults(dd.device, g->qp, 2 * slot, 1, sizeof v, v, sizeof v,
                                                            VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
            const uint64_t te = diag_ns();
            ++polls;
            if (r == VK_SUCCESS && v[1]) {
                lo = miss ? t_prev : 0;
                hi = te;
                ok = true;
                break;
            }
            if (r < 0) break;
            miss = true;
            t_prev = ts;
            if (te > t_begin + 40000000) break;  // 40 ms: give up (the record is read back normally later)
        }
        {
            std::lock_guard<std::mutex> fl(g->fmu);
            if (ok) raw_line(*g, "C %c %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64, c ? 'B' : 'A', lo, hi, v[0] & g->ts_mask, polls, frame);
        }
        lk.lock();
        pick->pinned = false;  // (a deque keeps references to its other elements valid; a pinned record is never popped)
        if (!ok) ++g->calib_timeout[c];
        else if (lo) ++g->calib_ok[c];
        else ++g->calib_one_sided[c];
    }
}

void worker_main(Diag* g) {
    std::unique_lock<std::mutex> lk(g->mu);
    for (;;) {
        g->cv.wait(lk, [&] { return g->stop || g->cmp_busy; });
        if (g->stop) return;
        lk.unlock();
        guarded("pair::diag_compare", [&] { compare_scan(*g); });
        lk.lock();
        g->cmp_busy = false;
        g->scan_in_flight = false;
    }
}

void bufcmp_present_locked(Diag& g, VkQueue q, uint64_t frame) {
    DeviceData& dd = *g.pd->dd;
    if (g.scan_in_flight) {
        if (!g.cmp_busy && dd.table.GetFenceStatus(dd.device, g.cmp_fence) == VK_SUCCESS) {
            g.cmp_busy = true;  // the worker compares; nothing touches the staging until it is done
            g.cv.notify_one();
        }
        return;
    }
    if (frame == 0 || frame % g.bufcmp) return;
    if (g.pd->dry) return;  // card B executes nothing under DRY: no card-B copy (the candidates are still counted at the stats line)
    auto qi = g.pd->sync.qinfo.find(q);
    if (qi == g.pd->sync.qinfo.end()) return;
    const uint32_t family = qi->second.first;
    if (!staging_locked(g)) return;
    if (g.cmp_family != family) {
        if (g.cmp_pool) return;  // one family only (the present queue's)
        VkCommandPoolCreateInfo pci{};
        pci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        pci.queueFamilyIndex = family;
        if (dd.table.CreateCommandPool(dd.device, &pci, nullptr, &g.cmp_pool) != VK_SUCCESS) return;
        VkCommandBufferAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        ai.commandPool = g.cmp_pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 2;
        if (dd.table.AllocateCommandBuffers(dd.device, &ai, g.cmp_cb) != VK_SUCCESS) return;
        for (VkCommandBuffer c : g.cmp_cb) {
            if (dd.set_loader_data) dd.set_loader_data(dd.device, c);
            else *reinterpret_cast<void**>(c) = *reinterpret_cast<void* const*>(dd.device);
        }
        g.cmp_family = family;
    }
    pick_regions_locked(g);
    if (g.scan.empty()) return;
    for (int c = 0; c < 2; ++c) record_copy(g, g.cmp_cb[c], c);
    VkPairSubmitInfoWDB tag[2]{};
    VkSubmitInfo si[2]{};
    for (int c = 0; c < 2; ++c) {
        tag[c].sType = VK_STRUCTURE_TYPE_PAIR_SUBMIT_INFO_WDB;
        tag[c].targetMask = c == 0 ? kCardA : kCardB;
        tag[c].signalScope = VK_PAIR_SIGNAL_SCOPE_MERGED_WDB;
        si[c].sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si[c].pNext = &tag[c];
        si[c].commandBufferCount = 1;
        si[c].pCommandBuffers = &g.cmp_cb[c];
    }
    dd.table.ResetFences(dd.device, 1, &g.cmp_fence);
    if (dd.table.QueueSubmit(q, 2, si, g.cmp_fence) != VK_SUCCESS) return;
    g.scan_in_flight = true;
    g.scan_frame = frame;
    ++g.scans;
}

// ---- ASCMP (round 6, M5-REVIEW F3) --------------------------------------------------------------------------------------------------
// Both cards run a structure list that writes a compacted-size query into ONE shared slot (last writer wins), and the size read back
// sizes the destination of a COMPACT copy that both cards run. That is safe only if both cards compute the same size. The gate's
// suggestion (copy the query result into a buffer on each card, BUFCMP) cannot tell: both copies read the one shared slot. Here each
// card writes the compacted size of the same structures into slots only it writes, after the frame's work on the present queue; the next
// presents read both ranges once the fence has signalled and compare them.
void ascmp_read_locked(Diag& g) {
    DeviceData& dd = *g.pd->dd;
    const uint32_t n = static_cast<uint32_t>(g.as_list.size());
    uint64_t va[kAsMax] = {}, vb[kAsMax] = {};
    const VkResult ra = dd.table.GetQueryPoolResults(dd.device, g.asq, 0, n, sizeof va, va, 8, VK_QUERY_RESULT_64_BIT);
    const VkResult rb = dd.table.GetQueryPoolResults(dd.device, g.asq, kAsMax, n, sizeof vb, vb, 8, VK_QUERY_RESULT_64_BIT);
    ++g.as_runs;
    if (ra != VK_SUCCESS || rb != VK_SUCCESS) {
        g.as_unavail += n;
        return;
    }
    for (uint32_t i = 0; i < n; ++i) {
        ++g.as_n;
        if (va[i] == vb[i]) {
            ++g.as_equal;
            continue;
        }
        ++g.as_differ;
        if (va[i] > vb[i]) g.as_max_a_gt_b = std::max(g.as_max_a_gt_b, va[i] - vb[i]);
        else g.as_max_b_gt_a = std::max(g.as_max_b_gt_a, vb[i] - va[i]);
        if (g.asdiff_lines++ < 20)
            WDB_LOG_ERROR("PAIR_ASDIFF dev=D%u as=0x%" PRIx64 " compacted_a=%" PRIu64 " compacted_b=%" PRIu64 " frame=%" PRIu64
                          ": the two cards computed different compacted sizes; a COMPACT copy both cards run is sized by one of them (M5-REVIEW F3)",
                          g.pd->index, g.as_list[i], va[i], vb[i], g.pd->frame.load());
    }
}
void ascmp_present_locked(Diag& g, VkQueue q, uint64_t frame) {
    DeviceData& dd = *g.pd->dd;
    if (g.as_in_flight) {
        if (dd.table.GetFenceStatus(dd.device, g.as_fence) != VK_SUCCESS) return;
        ascmp_read_locked(g);
        g.as_in_flight = false;
        g.as_list.clear();
        return;
    }
    if (g.as_bad || frame == 0 || frame % g.ascmp) return;
    PDev& pd = *g.pd;
    if (pd.dry || pd.solo || !pd.on.load()) return;  // card B executes nothing / card A builds nothing / pair mode off
    if (!dd.table.CmdWriteAccelerationStructuresPropertiesKHR) return;
    // the structures the application asked the compacted size of lately, still alive
    const uint64_t since = frame > 2ull * g.ascmp ? frame - 2ull * g.ascmp : 0;
    for (auto it = g.as_q.begin(); it != g.as_q.end();) {
        if (it->second < since || !pd.t.accels.get(it->first)) {
            it = g.as_q.erase(it);
            continue;
        }
        if (g.as_list.size() < kAsMax) g.as_list.push_back(it->first);
        ++it;
    }
    if (g.as_list.empty()) return;
    auto qi = pd.sync.qinfo.find(q);
    if (qi == pd.sync.qinfo.end()) {
        g.as_list.clear();
        return;
    }
    const uint32_t family = qi->second.first;
    if (g.as_family != family) {
        if (g.as_pool) {  // one family only (the present queue's)
            g.as_list.clear();
            return;
        }
        VkCommandPoolCreateInfo pci{};
        pci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        pci.queueFamilyIndex = family;
        VkQueryPoolCreateInfo qci{};
        qci.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
        qci.queryType = VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR;
        qci.queryCount = 2 * kAsMax;
        VkFenceCreateInfo fci{};
        fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        VkCommandBufferAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 2;
        bool ok = dd.table.CreateCommandPool(dd.device, &pci, nullptr, &g.as_pool) == VK_SUCCESS;
        ai.commandPool = g.as_pool;
        ok = ok && dd.table.AllocateCommandBuffers(dd.device, &ai, g.as_cb) == VK_SUCCESS;
        ok = ok && dd.table.CreateQueryPool(dd.device, &qci, nullptr, &g.asq) == VK_SUCCESS;
        ok = ok && dd.table.CreateFence(dd.device, &fci, nullptr, &g.as_fence) == VK_SUCCESS;
        if (!ok) {
            g.as_bad = true;
            g.as_list.clear();
            WDB_LOG_WARN("PAIR_DIAG dev=D%u ascmp: could not make its command buffers, query pool or fence: off", pd.index);
            return;
        }
        for (VkCommandBuffer c : g.as_cb) {
            if (dd.set_loader_data) dd.set_loader_data(dd.device, c);
            else *reinterpret_cast<void**>(c) = *reinterpret_cast<void* const*>(dd.device);
        }
        g.as_family = family;
    }
    const uint32_t n = static_cast<uint32_t>(g.as_list.size());
    std::vector<VkAccelerationStructureKHR> as(n);
    for (uint32_t i = 0; i < n; ++i) as[i] = reinterpret_cast<VkAccelerationStructureKHR>(static_cast<uintptr_t>(g.as_list[i]));
    for (int c = 0; c < 2; ++c) {
        VkCommandBufferBeginInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (dd.table.BeginCommandBuffer(g.as_cb[c], &bi) != VK_SUCCESS) {
            g.as_list.clear();
            return;
        }
        dd.table.CmdResetQueryPool(g.as_cb[c], g.asq, c * kAsMax, n);
        VkMemoryBarrier mb{};  // the structures as the frame's work left them on this card
        mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT;
        dd.table.CmdPipelineBarrier(g.as_cb[c], VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
        dd.table.CmdWriteAccelerationStructuresPropertiesKHR(g.as_cb[c], n, as.data(), VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR, g.asq,
                                                             c * kAsMax);
        if (dd.table.EndCommandBuffer(g.as_cb[c]) != VK_SUCCESS) {
            g.as_list.clear();
            return;
        }
    }
    VkPairSubmitInfoWDB tag[2]{};
    VkSubmitInfo si[2]{};
    for (int c = 0; c < 2; ++c) {
        tag[c].sType = VK_STRUCTURE_TYPE_PAIR_SUBMIT_INFO_WDB;
        tag[c].targetMask = c == 0 ? kCardA : kCardB;
        tag[c].signalScope = VK_PAIR_SIGNAL_SCOPE_MERGED_WDB;
        si[c].sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si[c].pNext = &tag[c];
        si[c].commandBufferCount = 1;
        si[c].pCommandBuffers = &g.as_cb[c];
    }
    dd.table.ResetFences(dd.device, 1, &g.as_fence);
    if (dd.table.QueueSubmit(q, 2, si, g.as_fence) != VK_SUCCESS) {
        g.as_list.clear();
        return;
    }
    g.as_in_flight = true;
}

}  // namespace

// ---- entry points -------------------------------------------------------------------------------------------------------------------
void diag_init(InstanceData& inst, PDev& pd, const PInst& pi, const VkDeviceCreateInfo* ci) {
    if (!pd.paired || !(pi.diag_gputime || pi.diag_lists || pi.diag_submit || pi.diag_bufcmp || pi.diag_pipe || pi.diag_appwait || pi.diag_ascmp || pi.diag_wset || pd.segtime))
        return;
    if (pi.diag_wset) pd.wset = std::make_unique<WsetDev>();  // WDB_PAIR_DIAG_WSET (pair_wset.h); the list signature below needs pd.diag
    auto* g = new Diag;
    g->pd = &pd;
    g->pipe = pi.diag_pipe > 0;
    g->probes = pi.diag_pipe >= 2 && !pd.dry;  // (DRY sends no both-card batch)
    g->appwait = pi.diag_appwait;
    g->gputime = pi.diag_gputime || pi.diag_pipe;  // PIPE is built on GPUTIME's stamps
    g->lists = pi.diag_lists;
    g->submit = pi.diag_submit;
    g->bufcmp = pi.diag_bufcmp;
    g->bufcmp_mb = std::clamp<uint32_t>(pi.diag_bufcmp_mb, 1, 1024);
    g->ascmp = pi.diag_ascmp;
    g->segtime = pd.segtime;  // stage 0 (pair_device.cpp decided: DRY only, the class model on)
    DeviceData& dd = *pd.dd;
    const char* gt = "off";
    if (g->gputime || g->segtime) {
        // hostQueryReset enabled by the application? (Vulkan 1.2 features or the EXT struct)
        for (auto* s = ci ? static_cast<const VkBaseInStructure*>(ci->pNext) : nullptr; s; s = s->pNext) {
            if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES &&
                reinterpret_cast<const VkPhysicalDeviceVulkan12Features*>(s)->hostQueryReset)
                g->host_reset = true;
            if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_QUERY_RESET_FEATURES &&
                reinterpret_cast<const VkPhysicalDeviceHostQueryResetFeatures*>(s)->hostQueryReset)
                g->host_reset = true;
        }
        if (!dd.table.ResetQueryPool) g->host_reset = false;
        VkPhysicalDeviceProperties pp{};
        if (inst.table.GetPhysicalDeviceProperties) inst.table.GetPhysicalDeviceProperties(dd.phys, &pp);
        g->period_ns = pp.limits.timestampPeriod > 0 ? pp.limits.timestampPeriod : 1.0;
        uint32_t nf = 0;
        if (inst.table.GetPhysicalDeviceQueueFamilyProperties) inst.table.GetPhysicalDeviceQueueFamilyProperties(dd.phys, &nf, nullptr);
        std::vector<VkQueueFamilyProperties> fp(nf);
        if (nf) inst.table.GetPhysicalDeviceQueueFamilyProperties(dd.phys, &nf, fp.data());
        uint32_t bits = 64;
        for (auto& f : fp)
            if (f.timestampValidBits) bits = std::min(bits, f.timestampValidBits);
        g->ts_mask = bits >= 64 ? ~0ull : ((1ull << bits) - 1);
        VkQueryPoolCreateInfo qci{};
        qci.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
        qci.queryType = VK_QUERY_TYPE_TIMESTAMP;
        qci.queryCount = 2 * kSlots;
        if (g->segtime) {  // stage 0: SEGTIME's own pool
            VkQueryPoolCreateInfo sci = qci;
            sci.queryCount = kSegChunk * kSegChunks;
            if (dd.table.CreateQueryPool(dd.device, &sci, nullptr, &g->sqp) != VK_SUCCESS) {
                g->segtime = false;
                pd.segtime = false;
            } else {
                if (g->host_reset) dd.table.ResetQueryPool(dd.device, g->sqp, 0, kSegChunk * kSegChunks);
                g->seg_ref.assign(kSegChunks, 0);
                for (uint32_t c = kSegChunks; c > 0; --c) g->seg_free.push_back(c - 1);
            }
        }
        if (!g->gputime) {
        } else if (dd.table.CreateQueryPool(dd.device, &qci, nullptr, &g->qp) != VK_SUCCESS) {
            g->gputime = false;
            gt = "query_pool_failed";
        } else {
            if (g->host_reset) dd.table.ResetQueryPool(dd.device, g->qp, 0, 2 * kSlots);
            g->slot_busy.assign(kSlots, 0);
            gt = g->host_reset ? "on(host_reset)" : "on(cmd_reset)";
        }
    }
    if (g->bufcmp) g->worker = std::thread(worker_main, g);
    if (g->pipe || g->appwait) {  // round 4: the raw record file next to the layer log
        const std::string& lp = log::file_path();
        if (!lp.empty()) {
            char sfx[48];
            std::snprintf(sfx, sizeof sfx, ".D%u.pipe.txt", pd.index);
            g->raw_path = lp + sfx;
            g->raw = std::fopen(g->raw_path.c_str(), "w");
            if (g->raw) std::setvbuf(g->raw, nullptr, _IOFBF, 1u << 20);
        }
        if (g->raw) {
            raw_line(*g, "H wdb-pair-pipe 1 dev=D%u pid=%d period_ns=%.6f ts_mask=%" PRIx64 " dry=%d pattern=%s pci_a=%s pci_b=%s pipe=%d appwait=%d host_reset=%d t0=%" PRIu64,
                     pd.index, static_cast<int>(getpid()), g->period_ns, g->ts_mask, static_cast<int>(pd.dry_level), mirror::afr::to_string(pd.pattern).c_str(),
                     pd.pci[0].c_str(), pd.pci[1].c_str(), g->pipe ? 1 : 0, g->appwait ? 1 : 0, g->host_reset ? 1 : 0, diag_ns());
            std::fflush(g->raw);
        }
        // the clock calibration needs a fresh stamp's slot to start unavailable: only with host resets (vkd3d enables them)
        if (g->pipe && g->gputime && g->host_reset && g->raw) g->calib = std::thread(calib_main, g);
    }
    pd.diag = g;
    pd.diag_lists = g->lists;
    pd.diag_submit = g->submit;
    pd.diag_pipe = g->pipe && g->raw;
    pd.diag_appwait = g->appwait && g->raw;
    if (g->pipe || g->appwait)
        WDB_LOG_INFO("PAIR_DIAG dev=D%u pipe=%d probes=%d appwait=%d raw=%s calibration=%s: raw records (measurement only; pipe adds GPUTIME's stamps; "
                     "probes=1 adds one-card stamp batches before and after every both-card batch: B, A, the batch, B, A)", pd.index,
                     g->pipe ? 1 : 0, g->probes ? 1 : 0, g->appwait ? 1 : 0, g->raw ? g->raw_path.c_str() : "NONE(no log file)",
                     g->calib.joinable() ? "on" : (g->host_reset ? "off" : "off(no_host_reset)"));
    WDB_LOG_INFO("PAIR_DIAG dev=D%u gputime=%s period_ns=%.3f lists=%d submit=%d bufcmp=%u bufcmp_mb=%u dry=%d: diagnostics on (measurement only; they add "
                 "timestamp command buffers between the application's (gputime), intercept draws / dispatches / push constants (lists), copy buffers "
                 "on both cards (bufcmp))",
                 pd.index, gt, g->period_ns, g->lists ? 1 : 0, g->submit ? 1 : 0, g->bufcmp, g->bufcmp_mb, static_cast<int>(pd.dry_level));
    if (g->bufcmp && pd.dry)
        WDB_LOG_INFO("PAIR_DIAG dev=D%u bufcmp: DRY: no copies are made (card B executes nothing); the candidate buffers are counted only", pd.index);
    if (pd.segmodel)
        WDB_LOG_INFO("PAIR_DIAG dev=D%u segtime=%s host_reset=%d pool=%u stamps (stage 0, SUBLIST-DESIGN.md 4.4: timestamps written into the application's "
                     "primary command buffers at every change of the class model's span, DRY only; PAIR_SEGTIME / PAIR_SEG with every PAIR_STATS)",
                     pd.index, g->segtime ? "on" : (g->sqp == VK_NULL_HANDLE && pi.segtime && pd.dry ? "query_pool_failed" : "off"), g->host_reset ? 1 : 0,
                     g->segtime ? kSegChunk * kSegChunks : 0u);
    if (g->ascmp)
        WDB_LOG_INFO("PAIR_DIAG dev=D%u ascmp=%u: every %u frames each card writes the compacted size of up to %u structures the application asked "
                     "it of into its own query slots, compared at a later present (PAIR_ASCMP, PAIR_ASDIFF); %s",
                     pd.index, g->ascmp, g->ascmp, kAsMax,
                     pd.dry ? "DRY: nothing is run (card B executes nothing)" : pd.solo ? "solo: nothing is run (card A builds nothing)" : "on");
}

void diag_destroy(PDev& pd) {
    Diag* g = pd.diag;
    if (!g) return;
    DeviceData& dd = *pd.dd;
    if (g->worker.joinable()) {
        {
            std::lock_guard<std::mutex> lk(g->mu);
            g->stop = true;
        }
        g->cv.notify_all();
        g->worker.join();
    }
    if (g->calib.joinable()) {
        {
            std::lock_guard<std::mutex> lk(g->mu);
            g->calib_stop = true;
        }
        g->calib_cv.notify_all();
        g->calib.join();
    }
    dd.table.DeviceWaitIdle(dd.device);
    {
        std::lock_guard<std::mutex> lk(g->mu);
        // BUFCMP: every buffer that differed, the most often first
        std::vector<std::pair<uint64_t, uint64_t>> v;
        for (auto& [h, b] : g->bufs)
            if (b.diff_scans) v.push_back({b.diff_scans * 1000000ull / std::max<uint64_t>(b.scans, 1), h});
        std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.first > b.first; });
        for (size_t i = 0; i < v.size() && i < 200; ++i) {
            const Diag::Buf& b = g->bufs[v[i].second];
            char u[16];
            WDB_LOG_INFO("PAIR_BUFDIFF_SUM dev=D%u rank=%zu buf=0x%" PRIx64 " seq=%" PRIu64 " size=%" PRIu64 " usage=%s name=%s scans=%" PRIu64 " diff_scans=%" PRIu64
                         " diff_bytes_avg=%.0f diff_bytes_max=%" PRIu64 " first_diff=%" PRIu64,
                         pd.index, i + 1, v[i].second, b.seq, static_cast<uint64_t>(b.size), usage_str(b.usage, u, sizeof u), name_of_locked(*g, v[i].second).c_str(),
                         b.scans, b.diff_scans, static_cast<double>(b.diff_bytes_sum) / static_cast<double>(b.diff_scans), b.diff_bytes_max, b.first_diff_off);
        }
        if (g->gputime) {
            read_stamps_locked(*g, UINT64_MAX / 2);
            const double fr = static_cast<double>(std::max<uint64_t>(pd.frame.load() - g->frames_run0, 1));
            log_top_locked(*g, "destroy", fr, true);
            if (pd.split_on()) log_splittime_locked(*g, "total", fr);  // round 13: every stamp read (the device is idle)
        }
        if (g->segtime) {
            read_seg_locked(*g, UINT64_MAX / 2);
            // why=total (round 7): the whole run, every stamp read (the device is idle); the interval lines say why=periodic / why=destroy
            seg_log_locked(*g, "total", static_cast<double>(std::max<uint64_t>(pd.frame.load() - g->frames_run0, 1)), true);
        }
    }
    for (int c = 0; c < 2; ++c) {
        if (g->stg_map[c]) dd.table.UnmapMemory(dd.device, g->stg_mem[c]);
        if (g->stg[c]) dd.table.DestroyBuffer(dd.device, g->stg[c], nullptr);
        if (g->stg_mem[c]) dd.table.FreeMemory(dd.device, g->stg_mem[c], nullptr);
    }
    if (g->as_fence) dd.table.DestroyFence(dd.device, g->as_fence, nullptr);
    if (g->as_pool) dd.table.DestroyCommandPool(dd.device, g->as_pool, nullptr);
    if (g->asq) dd.table.DestroyQueryPool(dd.device, g->asq, nullptr);
    if (g->cmp_fence) dd.table.DestroyFence(dd.device, g->cmp_fence, nullptr);
    if (g->cmp_pool) dd.table.DestroyCommandPool(dd.device, g->cmp_pool, nullptr);
    for (auto& [f, p] : g->fams)
        if (p.pool) dd.table.DestroyCommandPool(dd.device, p.pool, nullptr);
    if (g->qp) dd.table.DestroyQueryPool(dd.device, g->qp, nullptr);
    if (g->sqp) dd.table.DestroyQueryPool(dd.device, g->sqp, nullptr);
    if (g->raw) {
        std::lock_guard<std::mutex> fl(g->fmu);
        raw_line(*g, "E destroy t=%" PRIu64 " lines=%" PRIu64, diag_ns(), g->raw_lines);
        std::fclose(g->raw);
        g->raw = nullptr;
    }
    pd.diag_pipe = pd.diag_appwait = false;
    pd.diag = nullptr;
    delete g;
}

void diag_log(PDev& pd, const char* why) {
    Diag* g = pd.diag;
    if (!g) return;
    const uint64_t frames_now = pd.frame.load();
    if (pd.wset)  // WDB_PAIR_DIAG_WSET: the last complete frame's write set, with every PAIR_GPUTIME's cadence
        for (const std::string& l : pd.wset->report(pd.index, why)) WDB_LOG_INFO("%s", l.c_str());
    if (g->submit) {
        std::lock_guard<std::mutex> lk(pd.ts_mu);
        const double fr = static_cast<double>(std::max<uint64_t>(frames_now - g->frames_iv0, 1));
        const double tpn = clk::ticks_per_ns(pd.clk_t0, pd.clk_ns0, clk::ticks(), clk::steady_ns());
        for (const auto& t : pd.tstats) {
            const uint64_t calls = t->drv_calls.load(std::memory_order_relaxed), ticks = t->drv_ticks.load(std::memory_order_relaxed);
            if (calls == t->last_calls) continue;
            WDB_LOG_INFO("PAIR_DIAG_SUBMIT dev=D%u why=%s thread=%" PRIu64 "/%s calls_f=%.2f us_f=%.1f us_call=%.1f max_us_run=%.0f over_1ms=%" PRIu64
                         " over_5ms=%" PRIu64,
                         pd.index, why, t->tid, t->name[0] ? t->name : "?", static_cast<double>(calls - t->last_calls) / fr,
                         static_cast<double>(ticks - t->last_ticks) / tpn / 1000.0 / fr,
                         static_cast<double>(ticks - t->last_ticks) / tpn / 1000.0 / static_cast<double>(calls - t->last_calls),
                         static_cast<double>(t->drv_max.load()) / tpn / 1000.0, t->drv_1ms.load() - t->last_1ms, t->drv_5ms.load() - t->last_5ms);
            t->last_calls = calls;
            t->last_ticks = ticks;
            t->last_1ms = t->drv_1ms.load();
            t->last_5ms = t->drv_5ms.load();
        }
    }
    std::lock_guard<std::mutex> lk(g->mu);
    const double fr = static_cast<double>(std::max<uint64_t>(frames_now - g->frames_iv0, 1));
    if (g->ascmp)  // round 6 (F3)
        WDB_LOG_INFO("PAIR_ASCMP dev=D%u why=%s runs=%" PRIu64 " compared=%" PRIu64 " equal=%" PRIu64 " differ=%" PRIu64 " unavailable=%" PRIu64
                     " max_a_gt_b=%" PRIu64 " max_b_gt_a=%" PRIu64 " tracked=%zu destroy_waits=%" PRIu64,
                     pd.index, why, g->as_runs, g->as_n, g->as_equal, g->as_differ, g->as_unavail, g->as_max_a_gt_b, g->as_max_b_gt_a, g->as_q.size(),
                     g->as_waits);
    if (g->gputime) {
        read_stamps_locked(*g, frames_now);
        std::string s;
        char b[96];
        double tot[2] = {0, 0};
        for (int c = 0; c < 2; ++c)
            for (uint32_t k = 0; k < kClasses; ++k) {
                tot[c] += g->cls_ns[c][k];
                if (!g->cls_n[c][k]) continue;
                std::snprintf(b, sizeof b, " %s_%s=%.3f/%.1f", c ? "b" : "a", to_string(static_cast<GCls>(k)), g->cls_ns[c][k] / 1e6 / fr,
                              static_cast<double>(g->cls_n[c][k]) / fr);
                s += b;
            }
        WDB_LOG_INFO("PAIR_GPUTIME dev=D%u why=%s frames=%.0f ms_f_a=%.3f ms_f_b=%.3f idle_ms_f_a=%.3f idle_ms_f_b=%.3f stamped_batches=%" PRIu64
                     " stamped_cbs=%" PRIu64 " read_batches=%" PRIu64 " skipped_full=%" PRIu64 " skipped_both=%" PRIu64 " lost=%" PRIu64 " pending=%zu (ms per frame / cbs per frame by card and class):%s",
                     pd.index, why, fr, tot[0] / 1e6 / fr, tot[1] / 1e6 / fr, g->idle_ns[0] / 1e6 / fr, g->idle_ns[1] / 1e6 / fr, g->stamped_batches,
                     g->stamped_cbs, g->read_batches, g->skipped_full, g->skipped_both, g->lost, g->pending.size(), s.c_str());
        // per queue and card: busy and idle ms per frame (idle: the gaps before stamped batches: waiting, or nothing submitted)
        std::string qs;
        for (int c = 0; c < 2; ++c)
            for (int qi = 0; qi < 8; ++qi) {
                if (!g->q_batches[c][qi]) continue;
                std::snprintf(b, sizeof b, " %s_q%d=%.3f/%.3f/%.1f", c ? "b" : "a", qi, g->q_busy[c][qi] / 1e6 / fr, g->q_idle[c][qi] / 1e6 / fr,
                              static_cast<double>(g->q_batches[c][qi]) / fr);
                qs += b;
                g->q_busy[c][qi] = g->q_idle[c][qi] = 0;
                g->q_batches[c][qi] = 0;
            }
        WDB_LOG_INFO("PAIR_GPUQ dev=D%u why=%s frames=%.0f (per card and queue: busy ms / idle ms / stamped batches, per frame):%s", pd.index, why, fr, qs.c_str());
        if (pd.split_on()) log_splittime_locked(*g, why, static_cast<double>(std::max<uint64_t>(frames_now - g->frames_run0, 1)));  // round 13
        if (++g->intervals % 5 == 0) {  // the top lists over the last five intervals
            log_top_locked(*g, why, static_cast<double>(std::max<uint64_t>(frames_now - g->frames_top0, 1)), false);
            g->frames_top0 = frames_now;
            // every 30 intervals the whole run so far too (a game that exits without vkDestroyDevice never logs the destroy list)
            if (g->intervals % 30 == 0) log_top_locked(*g, "run", static_cast<double>(std::max<uint64_t>(frames_now - g->frames_run0, 1)), true);
            for (auto& [k, sg] : g->sigs) {
                sg.ns_iv = 0;
                sg.n_iv = 0;
            }
        }
        for (int c = 0; c < 2; ++c) {
            for (uint32_t k = 0; k < kClasses; ++k) {
                g->cls_ns[c][k] = 0;
                g->cls_n[c][k] = 0;
            }
            g->idle_ns[c] = 0;
        }
    }
    if (g->segtime) {  // stage 0
        read_seg_locked(*g, frames_now);
        seg_log_locked(*g, why, fr, false);
    }
    if (g->bufcmp && !g->scans) {  // DRY or not yet: say what a scan would cover
        uint64_t n = 0, bytes = 0, nosrc = 0;
        for (auto& [h, b] : g->bufs) {
            if (!candidate(b)) continue;
            if (!(b.usage & VK_BUFFER_USAGE_TRANSFER_SRC_BIT)) {
                ++nosrc;
                continue;
            }
            ++n;
            bytes += b.size;
        }
        WDB_LOG_INFO("PAIR_BUFCMP dev=D%u why=%s candidates=%" PRIu64 " candidate_MiB=%.1f excluded_no_transfer_src=%" PRIu64 " buffers_known=%zu", pd.index,
                     why, n, bytes / 1048576.0, nosrc, g->bufs.size());
    }
    if (g->lists && !g->list_count.empty()) {
        std::string s;
        char b[64];
        std::vector<std::pair<uint64_t, uint64_t>> v(g->list_count.begin(), g->list_count.end());
        std::sort(v.begin(), v.end(), [](auto& x, auto& y) { return x.second > y.second; });
        for (size_t i = 0; i < v.size() && i < 16; ++i) {
            std::snprintf(b, sizeof b, " %016" PRIx64 ":%.2f", v[i].first, static_cast<double>(v[i].second) / fr);
            s += b;
        }
        WDB_LOG_INFO("PAIR_LISTS dev=D%u why=%s signatures=%zu lines=%" PRIu64 " conflicts_per_frame_by_sig:%s", pd.index, why, g->list_count.size(), g->list_lines,
                     s.c_str());
        g->list_count.clear();
    }
    g->frames_iv0 = frames_now;
}

// ---- record path -----------------------------------------------------------------------------------------------------------------
void diag_bind_pipeline(PDev& pd, PCb& cb, VkPipelineBindPoint bp, VkPipeline p) {
    const uint64_t h = handle_key(p);
    if (cb.npipe < 16) {
        cb.dsig = fnv(cb.dsig ? cb.dsig : 1469598103934665603ull, h);
        if (pd.po && pd.diag->gputime) {  // P4-DIAG H: the handles, resolved to round-19 hashes at submit
            if (!cb.dpipes) cb.dpipes = std::make_unique<std::array<uint64_t, 16>>();
            (*cb.dpipes)[cb.npipe] = h;
        }
    }
    ++cb.npipe;
    cb.bpm |= bp == VK_PIPELINE_BIND_POINT_COMPUTE ? 2 : 1;
    if (!pd.diag_lists) return;
    if (!cb.dg) cb.dg = std::make_unique<CbDiag>();
    CbDiag& d = *cb.dg;
    const int i = bp == VK_PIPELINE_BIND_POINT_COMPUTE ? 1 : 0;
    d.cur_pipe[i] = h;
    const uint32_t v = pd.t.pipes.get(h);
    d.cur_w[i] = !v || (v & kPipeWrites);
    if (d.pipes.size() < 32 && std::find(d.pipes.begin(), d.pipes.end(), h) == d.pipes.end()) d.pipes.push_back(h);
}

double diag_ghost_side_ms(PDev& pd, uint64_t frames) {
    if (!pd.diag || !pd.ghost || !frames) return 0;
    std::lock_guard<std::mutex> lk(pd.diag->mu);
    return pd.diag->ghost_side_ns / 1e6 / static_cast<double>(frames);
}

double diag_ghost_stub_ms(PDev& pd, uint64_t frames) {
    if (!pd.diag || !pd.ghost || !frames) return 0;
    std::lock_guard<std::mutex> lk(pd.diag->mu);
    return pd.diag->ghost_stub_ns / 1e6 / static_cast<double>(frames);
}

// P4-DIAG H: the round-19 hashes of the pipelines `cb` bound (its first 16), cached per signature (PCb::dsig: the same handles in the same order).
// Null when the recording bound none.
std::shared_ptr<const std::vector<uint64_t>> diag_pipe_hashes(const PDev& pd, const PCb& cb) {
    if (!pd.diag || !cb.dpipes || !cb.npipe || !cb.dsig) return nullptr;
    Diag& g = *pd.diag;
    {
        std::lock_guard<std::mutex> lk(g.mu);
        auto it = g.pipes_of.find(cb.dsig);
        if (it != g.pipes_of.end()) return it->second;
    }
    auto v = std::make_shared<std::vector<uint64_t>>();
    for (uint32_t i = 0; i < cb.npipe && i < 16; ++i) v->push_back(po_hash_of(pd, (*cb.dpipes)[i]));
    std::lock_guard<std::mutex> lk(g.mu);
    return g.pipes_of.emplace(cb.dsig, std::move(v)).first->second;
}

void diag_bind_sets(PDev&, PCb& cb, VkPipelineBindPoint bp, uint32_t first, uint32_t n, const VkDescriptorSet* sets) {
    if (!cb.dg) cb.dg = std::make_unique<CbDiag>();
    const int i = bp == VK_PIPELINE_BIND_POINT_COMPUTE ? 1 : 0;
    for (uint32_t k = 0; k < n && first + k < 8; ++k) cb.dg->sets[i][first + k] = handle_key(sets[k]);
}

void diag_push_writes(PDev&, PCb& cb, uint32_t n, const VkWriteDescriptorSet* w) {
    if (!cb.dg) cb.dg = std::make_unique<CbDiag>();
    for (uint32_t i = 0; i < n; ++i)
        if ((w[i].descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER || w[i].descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC) && w[i].pBufferInfo)
            for (uint32_t k = 0; k < w[i].descriptorCount && cb.dg->push_bufs.size() < 256; ++k)
                cb.dg->push_bufs.push_back(handle_key(w[i].pBufferInfo[k].buffer));
}

void diag_readback(PDev&, PCb& cb, VkBuffer b, VkDeviceSize bytes) {
    if (!cb.dg) cb.dg = std::make_unique<CbDiag>();
    if (cb.dg->readbacks.size() < 64) cb.dg->readbacks.push_back({handle_key(b), bytes});
}

// ---- objects --------------------------------------------------------------------------------------------------------------------
void diag_module(PDev& pd, VkShaderModule m, const uint32_t* code, size_t bytes) {
    Diag* g = D(pd);
    if (!g || !g->lists) return;
    Diag::Mod x;
    std::vector<mirror::spirv::StorageBinding> sb;
    if (!mirror::spirv::reflect_storage(code, bytes / 4, &sb)) x.unparsed = true;
    for (auto& b : sb)
        if (b.writable && (!b.image || b.texel)) x.wb.push_back(b);
    x.bda = mirror::spirv::stores_physical(code, bytes / 4);
    std::lock_guard<std::mutex> lk(g->mu);
    g->mods[handle_key(m)] = std::move(x);
}

void diag_pipeline(PDev& pd, VkPipeline p, const VkPipelineShaderStageCreateInfo* stages, uint32_t n) {
    Diag* g = D(pd);
    if (!g || !g->lists || !p) return;
    Diag::Pipe x;
    std::lock_guard<std::mutex> lk(g->mu);
    for (uint32_t i = 0; i < n; ++i) {
        const VkPipelineShaderStageCreateInfo& st = stages[i];
        if (st.module) {
            auto it = g->mods.find(handle_key(st.module));
            if (it == g->mods.end()) {
                x.unknown_stage = true;
                continue;
            }
            x.wb.insert(x.wb.end(), it->second.wb.begin(), it->second.wb.end());
            x.bda = x.bda || it->second.bda;
            x.unparsed = x.unparsed || it->second.unparsed;
        } else {
            const VkShaderModuleCreateInfo* mci = nullptr;
            for (auto* s = static_cast<const VkBaseInStructure*>(st.pNext); s; s = s->pNext)
                if (s->sType == VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) mci = reinterpret_cast<const VkShaderModuleCreateInfo*>(s);
            if (!mci) {
                x.unknown_stage = true;
                continue;
            }
            std::vector<mirror::spirv::StorageBinding> sb;
            if (!mirror::spirv::reflect_storage(mci->pCode, mci->codeSize / 4, &sb)) x.unparsed = true;
            for (auto& b : sb)
                if (b.writable && (!b.image || b.texel)) x.wb.push_back(b);
            x.bda = x.bda || mirror::spirv::stores_physical(mci->pCode, mci->codeSize / 4);
        }
    }
    g->pipes[handle_key(p)] = std::move(x);
}

void diag_buffer(PDev& pd, VkBuffer b, const VkBufferCreateInfo* ci) {
    Diag* g = D(pd);
    if (!g || !(g->lists || g->bufcmp) || !ci) return;
    std::lock_guard<std::mutex> lk(g->mu);
    Diag::Buf x;
    x.size = ci->size;
    x.usage = ci->usage;
    x.seq = ++g->buf_seq;
    g->bufs[handle_key(b)] = x;
}
void diag_buffer_bind(PDev& pd, VkBuffer b, VkDeviceMemory m, uint32_t memflags) {
    Diag* g = D(pd);
    if (!g || !(g->lists || g->bufcmp)) return;
    std::lock_guard<std::mutex> lk(g->mu);
    auto it = g->bufs.find(handle_key(b));
    if (it == g->bufs.end()) return;
    it->second.mem = memflags;
    it->second.memh = handle_key(m);
    it->second.bound = true;
}
namespace {
// Round 6 (ASCMP): the comparison in flight reads structures (and so their buffers and memory): before the application destroys one,
// wait for it (bounded, 2 s). Called with g.mu held.
void ascmp_wait_locked(Diag& g) {
    if (!g.as_in_flight) return;
    DeviceData& dd = *g.pd->dd;
    if (dd.table.GetFenceStatus(dd.device, g.as_fence) == VK_SUCCESS) return;
    ++g.as_waits;
    dd.table.WaitForFences(dd.device, 1, &g.as_fence, VK_TRUE, 2000000000ull);
}
// A BUFCMP copy submitted and not yet known done that reads `pred`'s buffers: wait for it (the application is about to destroy one: the
// copy must not read freed memory). Called with g.mu held.
template <class P>
void wait_scan_locked(Diag& g, P&& pred) {
    if (!g.scan_in_flight || g.cmp_busy) return;  // cmp_busy: the fence was already seen signalled
    bool hit_ = false;
    for (const Diag::Region& r : g.scan) hit_ = hit_ || pred(r);
    if (!hit_) return;
    DeviceData& dd = *g.pd->dd;
    dd.table.WaitForFences(dd.device, 1, &g.cmp_fence, VK_TRUE, 2000000000ull);
}
}  // namespace
void diag_memory_gone(PDev& pd, VkDeviceMemory m) {
    Diag* g = D(pd);
    if (!g || !(g->bufcmp || g->ascmp)) return;
    std::lock_guard<std::mutex> lk(g->mu);
    ascmp_wait_locked(*g);  // round 6: a structure of the comparison in flight may live in it
    if (!g->bufcmp) return;
    const uint64_t mh = handle_key(m);
    wait_scan_locked(*g, [&](const Diag::Region& r) {
        auto it = g->bufs.find(r.buf);
        return it != g->bufs.end() && it->second.memh == mh;
    });
}
void diag_buffer_gone(PDev& pd, VkBuffer b) {
    Diag* g = D(pd);
    if (!g || !(g->lists || g->bufcmp || g->ascmp)) return;
    std::lock_guard<std::mutex> lk(g->mu);
    ascmp_wait_locked(*g);  // round 6: a structure of the comparison in flight may live in it
    wait_scan_locked(*g, [&](const Diag::Region& r) { return r.buf == handle_key(b); });
    g->bufs.erase(handle_key(b));
    g->names.erase(handle_key(b));
    for (auto it = g->bda.begin(); it != g->bda.end();)
        it = it->second.first == handle_key(b) ? g->bda.erase(it) : std::next(it);
}
void diag_bview(PDev& pd, VkBufferView v, VkBuffer b) {
    Diag* g = D(pd);
    if (!g || !g->lists) return;
    std::lock_guard<std::mutex> lk(g->mu);
    g->bview_buf[handle_key(v)] = handle_key(b);
}
void diag_desc_update(PDev& pd, uint32_t nw, const VkWriteDescriptorSet* w, uint32_t nc, const VkCopyDescriptorSet* c) {
    Diag* g = D(pd);
    if (!g || !g->lists) return;
    std::lock_guard<std::mutex> lk(g->mu);
    for (uint32_t i = 0; i < nw; ++i) {
        const VkWriteDescriptorSet& x = w[i];
        const bool sbuf = x.descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER || x.descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
        const bool tbuf = x.descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
        auto sit = g->dsets.find(handle_key(x.dstSet));
        if (!sbuf && !tbuf && sit == g->dsets.end()) continue;
        auto& vec = g->dsets[handle_key(x.dstSet)][x.dstBinding];
        if (x.dstArrayElement + x.descriptorCount > (1u << 21)) continue;  // larger than any heap: not tracked
        if (vec.size() < x.dstArrayElement + x.descriptorCount) vec.resize(x.dstArrayElement + x.descriptorCount, 0);
        for (uint32_t k = 0; k < x.descriptorCount; ++k) {
            uint64_t buf = 0;
            if (sbuf && x.pBufferInfo) buf = handle_key(x.pBufferInfo[k].buffer);
            else if (tbuf && x.pTexelBufferView) {
                auto vit = g->bview_buf.find(handle_key(x.pTexelBufferView[k]));
                buf = vit == g->bview_buf.end() ? 0 : vit->second;
            }
            vec[x.dstArrayElement + k] = buf;  // another descriptor type overwrites with nothing
        }
    }
    for (uint32_t i = 0; i < nc; ++i) {
        const VkCopyDescriptorSet& x = c[i];
        auto sit = g->dsets.find(handle_key(x.srcSet));
        if (sit == g->dsets.end()) continue;
        auto bit = sit->second.find(x.srcBinding);
        if (bit == sit->second.end()) continue;
        if (x.dstArrayElement + x.descriptorCount > (1u << 21)) continue;
        std::vector<uint64_t> tmp(x.descriptorCount, 0);
        for (uint32_t k = 0; k < x.descriptorCount; ++k)
            if (x.srcArrayElement + k < bit->second.size()) tmp[k] = bit->second[x.srcArrayElement + k];
        auto& vec = g->dsets[handle_key(x.dstSet)][x.dstBinding];
        if (vec.size() < x.dstArrayElement + x.descriptorCount) vec.resize(x.dstArrayElement + x.descriptorCount, 0);
        for (uint32_t k = 0; k < x.descriptorCount; ++k) vec[x.dstArrayElement + k] = tmp[k];
    }
}

// ---- submit ---------------------------------------------------------------------------------------------------------------------
bool diag_stamping(const PDev& pd) { return pd.diag && pd.diag->gputime; }

bool diag_stamp(PDev& pd, uint32_t family, uint32_t q, uint8_t card, uint64_t frame, const VkCommandBuffer* cbs, uint32_t n, const CbMeta* meta,
                std::vector<VkCommandBuffer>& out) {
    Diag* g = D(pd);
    if (!g || !g->gputime || !n) return false;
    std::lock_guard<std::mutex> lk(g->mu);
    if (card != kCardA && card != kCardB) {
        g->skipped_both += n;
        return false;
    }
    // n + 1 consecutive free slots
    uint32_t s0 = g->next_slot;
    if (s0 + n + 1 > kSlots) s0 = 0;
    for (uint32_t i = 0; i <= n; ++i)
        if (g->slot_busy[s0 + i]) {
            g->skipped_full += n;
            return false;
        }
    std::vector<VkCommandBuffer> st(n + 1);
    for (uint32_t i = 0; i <= n; ++i)
        if (!(st[i] = stamp_cb_locked(*g, family, s0 + i))) return false;
    out.clear();
    out.reserve(2 * n + 1);
    for (uint32_t i = 0; i < n; ++i) {
        out.push_back(st[i]);
        out.push_back(cbs[i]);
    }
    out.push_back(st[n]);
    for (uint32_t i = 0; i <= n; ++i) g->slot_busy[s0 + i] = 1;
    g->next_slot = s0 + n + 1;
    Diag::Rec r;
    r.slot0 = s0;
    r.n = n;
    r.q = q;
    r.card = card;
    r.frame = frame;
    r.meta.assign(meta, meta + n);
    if (g->pipe) r.t_push = diag_ns();
    g->pending.push_back(std::move(r));
    g->stamped_cbs += n;
    ++g->stamped_batches;
    return true;
}

void diag_conflicts(PDev& pd, uint32_t q, const CbMeta* meta, uint32_t n, uint64_t frame) {
    Diag* g = D(pd);
    if (!g || !g->lists) return;
    std::lock_guard<std::mutex> lk(g->mu);
    for (uint32_t i = 0; i < n; ++i) {
        if (meta[i].cls != GCls::Conflict && meta[i].cls != GCls::ConflictOwner) continue;
        ++g->list_count[meta[i].sig];
        if (g->list_logged.size() < 64 && g->list_logged.insert(meta[i].sig).second) {
            ++g->list_lines;
            log_list_locked(*g, q, meta[i], frame);
        }
    }
}

void diag_submit_time(PDev& pd, uint64_t ticks) {
    TStat& t = tstat(pd);
    if (!t.tid) {
        t.tid = thread_id();
#if defined(__linux__) || defined(__APPLE__)
        pthread_getname_np(pthread_self(), t.name, sizeof t.name);
#endif
    }
    t.drv_ticks.store(t.drv_ticks.load(std::memory_order_relaxed) + ticks, std::memory_order_relaxed);
    t.drv_calls.store(t.drv_calls.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    if (ticks > t.drv_max.load(std::memory_order_relaxed)) t.drv_max.store(ticks, std::memory_order_relaxed);
    const double tpn = clk::ticks_per_ns(pd.clk_t0, pd.clk_ns0, clk::ticks(), clk::steady_ns());
    const double us = static_cast<double>(ticks) / tpn / 1000.0;
    if (us > 1000.0) t.drv_1ms.store(t.drv_1ms.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    if (us > 5000.0) t.drv_5ms.store(t.drv_5ms.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
}

// ---- round 4: PIPE / APPWAIT records -------------------------------------------------------------------------------------------
bool diag_pipe_on(const PDev& pd) { return pd.diag_pipe || pd.diag_appwait; }
bool diag_probing(const PDev& pd) { return pd.diag && pd.diag->probes && pd.diag_pipe; }
VkCommandBuffer diag_probe(PDev& pd, uint32_t family, uint32_t q, uint8_t card, uint64_t frame) {
    Diag* g = D(pd);
    if (!g || !g->probes || (card != kCardA && card != kCardB)) return VK_NULL_HANDLE;
    std::lock_guard<std::mutex> lk(g->mu);
    uint32_t s0 = g->next_slot;
    if (s0 + 1 > kSlots) s0 = 0;
    if (g->slot_busy[s0]) {
        ++g->skipped_full;
        return VK_NULL_HANDLE;
    }
    VkCommandBuffer cb = stamp_cb_locked(*g, family, s0);
    if (!cb) return VK_NULL_HANDLE;
    g->slot_busy[s0] = 1;
    g->next_slot = s0 + 1;
    Diag::Rec r;
    r.slot0 = s0;
    r.n = 0;
    r.q = q;
    r.card = card;
    r.frame = frame;
    r.t_push = diag_ns();
    g->pending.push_back(std::move(r));
    ++g->stamped_batches;
    return cb;
}
uint64_t diag_ns() { return clk::steady_ns(); }

void diag_call_end(PDev& pd, VkQueue q, uint32_t qidx, uint64_t frame, uint64_t t_entry, uint64_t t_drv0, uint64_t t_drv1, VkFence fence,
                   const PipeBatch* b, uint32_t n, int result) {
    Diag* g = D(pd);
    if (!g || !g->raw) return;
    const uint64_t call = ++g->calls;
    std::vector<int> slot(n, -1);
    if (g->pipe) {  // link the stamped batches' records to this call (their G records name it)
        std::lock_guard<std::mutex> lk(g->mu);
        for (uint32_t i = 0; i < n; ++i) {
            if (!b[i].first_cb) continue;
            auto it = g->stamp_slot.find(b[i].first_cb);
            if (it == g->stamp_slot.end()) continue;
            for (auto r = g->pending.rbegin(); r != g->pending.rend(); ++r)
                if (r->slot0 == it->second && !r->linked) {
                    r->linked = true;
                    r->call = call;
                    r->bidx = i;
                    slot[i] = static_cast<int>(it->second);
                    break;
                }
        }
    }
    uint64_t L[2] = {0, 0};
    bool need_q = false;
    {
        std::lock_guard<std::mutex> fl(g->fmu);
        need_q = !g->q_logged.count(qidx);
    }
    uint32_t fam = 0, qi = 0;
    if (need_q) {  // the queue's shadow lanes (the layer's own timelines), so the analyser can name them
        std::lock_guard<std::mutex> lk(pd.sync.mu);
        if (qidx < pd.sync.queues.size()) {
            const PQueue& pq = *pd.sync.queues[qidx];
            L[0] = handle_key(pq.L[0]);
            L[1] = handle_key(pq.L[1]);
            fam = pq.family;
            qi = pq.index;
        }
    }
    const uint64_t tid = thread_id();
    std::lock_guard<std::mutex> fl(g->fmu);
    name_thread_fmu(*g, tid);
    if (need_q && g->q_logged.insert(qidx).second)
        raw_line(*g, "Q %u %" PRIx64 " %u %u %" PRIx64 " %" PRIx64, qidx, handle_key(q), fam, qi, L[0], L[1]);
    raw_line(*g, "S %" PRIu64 " %" PRIu64 " %u %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIx64 " %d %u", call, tid, qidx, frame, t_entry, t_drv0, t_drv1,
             handle_key(fence), result, n);
    if (!g->pipe) return;
    std::string ws;
    char buf[64];
    for (uint32_t i = 0; i < n; ++i) {
        const PipeBatch& x = b[i];
        ws.clear();
        for (uint32_t k = 0; k < std::min(x.nw, PipeBatch::kMax); ++k) {
            std::snprintf(buf, sizeof buf, "%s%" PRIx64 ":%" PRIu64, k ? "," : "", x.w[k][0], x.w[k][1]);
            ws += buf;
        }
        if (ws.empty()) ws = "-";
        std::string ss;
        for (uint32_t k = 0; k < std::min(x.ns, PipeBatch::kMax); ++k) {
            std::snprintf(buf, sizeof buf, "%s%" PRIx64 ":%" PRIu64, k ? "," : "", x.s[k][0], x.s[k][1]);
            ss += buf;
        }
        if (ss.empty()) ss = "-";
        raw_line(*g, "D %" PRIu64 " %u %u %d %u %d %d %u %d %u %u %s %s", call, i, x.tag, x.wait_other ? 1 : 0, x.scope, x.scoped ? 1 : 0, x.d7 ? 1 : 0, x.ncb,
                 slot[i], x.nw, x.ns, ws.c_str(), ss.c_str());
        // round 18 (WDB_PAIR_PRESENT_SCOPE=owner only) and round 22 (WDB_PAIR_CHAIN_SCOPE=card only): the per-signal scopes of a scoped batch, in
        // the order of the D record's signals
        if ((pd.ps_knob || pd.cs_knob) && x.nsc) {
            std::string sl;
            for (uint32_t k = 0; k < x.nsc; ++k) sl += (k ? "," : "") + std::to_string(x.sc[k]);
            raw_line(*g, "O %" PRIu64 " %u %s", call, i, sl.c_str());
        }
    }
}

void diag_present_rec(PDev& pd, VkQueue q, uint64_t frame, uint8_t card, uint64_t t0, uint64_t t1, int result, const VkPresentInfoKHR* pi) {
    Diag* g = D(pd);
    if (!g || !g->raw) return;
    std::string ws;
    char buf[48];
    for (uint32_t k = 0; pi && k < pi->waitSemaphoreCount && k < 4; ++k) {
        std::snprintf(buf, sizeof buf, "%s%" PRIx64, k ? "," : "", handle_key(pi->pWaitSemaphores[k]));
        ws += buf;
    }
    const uint64_t tid = thread_id();
    std::lock_guard<std::mutex> fl(g->fmu);
    name_thread_fmu(*g, tid);
    raw_line(*g, "P %" PRIu64 " %" PRIu64 " %" PRIx64 " %c %" PRIu64 " %" PRIu64 " %d %s", frame, tid, handle_key(q), card == kCardB ? 'B' : 'A', t0, t1, result,
             ws.empty() ? "-" : ws.c_str());
    std::fflush(g->raw);
}

// ---- present ----------------------------------------------------------------------------------------------------------------------
void diag_present(PDev& pd, VkQueue q, uint64_t frame) {
    Diag* g = D(pd);
    if (!g) return;
    std::lock_guard<std::mutex> lk(g->mu);
    if (g->gputime) read_stamps_locked(*g, frame);
    if (g->segtime) read_seg_locked(*g, frame);
    if (g->bufcmp) bufcmp_present_locked(*g, q, frame);
    if (g->ascmp) ascmp_present_locked(*g, q, frame);
}

// ---- SEGTIME (stage 0): the record path and the submit ---------------------------------------------------------------------------------
void diag_seg_release(PDev& pd, PCb& q) {
    Diag* g = D(pd);
    if (!g || !g->segtime || q.seg_chunks.empty()) {
        q.seg_chunks.clear();
        return;
    }
    std::lock_guard<std::mutex> lk(g->mu);
    for (uint32_t c : q.seg_chunks) seg_unref_locked(*g, c);
    q.seg_chunks.clear();
}
void diag_seg_begin(PDev& pd, PCb& q, VkCommandBuffer cb) {
    Diag* g = D(pd);
    if (!g || !g->segtime) return;
    if (q.secondary) {  // a secondary is executed inside a primary's spans (its class counts are merged there)
        g->seg_secondary.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    q.seg_stamping = true;
    seg_write(*g, q, cb);
}
void diag_seg_stamp(PDev& pd, PCb& q, VkCommandBuffer cb, uint8_t ended) {
    Diag* g = D(pd);
    if (!g || !q.seg_stamping) return;
    if (q.seg_rp_nostamp) {  // a legacy render pass or multiview: the span merges with the next
        ++q.seg_unstamped;
        return;
    }
    if (seg_write(*g, q, cb)) q.seg_keys.push_back(ended);
}
void diag_seg_end(PDev& pd, PCb& q, VkCommandBuffer cb) {
    Diag* g = D(pd);
    if (!g || !q.seg_stamping) return;
    if (seg_write(*g, q, cb)) {
        q.seg_keys.push_back(q.seg.cur);
        q.seg_closed = true;
    }
}
void diag_seg_submit(PDev& pd, const CbMeta* meta, uint32_t n, uint32_t qidx, uint64_t frame) {
    Diag* g = D(pd);
    if (!g || !g->segtime || !meta) return;
    for (uint32_t i = 0; i < n; ++i) {
        const PCb* q = pd.t.cbs.find(reinterpret_cast<uintptr_t>(meta[i].cb));
        if (!q || q->secondary) continue;
        if (!q->seg_closed || q->seg_n < 2) {
            g->seg_incomplete.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        Diag::SegRec r;
        r.chunks = q->seg_chunks;
        r.keys = q->seg_keys;
        r.n = q->seg_n;
        r.frame = frame;
        r.sig = meta[i].sig;
        r.cls = meta[i].cls;
        r.q = qidx;
        r.unstamped = q->seg_unstamped;
        r.st = q->seg;
        std::lock_guard<std::mutex> lk(g->mu);
        for (uint32_t c : r.chunks) ++g->seg_ref[c];
        g->seg_pending.push_back(std::move(r));
    }
}

// ---- ASCMP: the record path and the destroy hook (round 6) --------------------------------------------------------------------------
void diag_as_props(PDev& pd, uint32_t n, const VkAccelerationStructureKHR* as) {
    Diag* g = D(pd);
    if (!g || !g->ascmp || !as) return;
    const uint64_t f = pd.frame.load();
    std::lock_guard<std::mutex> lk(g->mu);
    for (uint32_t i = 0; i < n; ++i)
        if (as[i]) g->as_q[handle_key(as[i])] = f;
}
void diag_as_gone(PDev& pd, VkAccelerationStructureKHR as) {
    Diag* g = D(pd);
    if (!g || !g->ascmp) return;
    std::lock_guard<std::mutex> lk(g->mu);
    g->as_q.erase(handle_key(as));
    if (g->as_in_flight && std::find(g->as_list.begin(), g->as_list.end(), handle_key(as)) != g->as_list.end()) ascmp_wait_locked(*g);
}

// ---- the LISTS intercepts (installed only with WDB_PAIR_DIAG_LISTS=1) --------------------------------------------------------------
namespace {

struct DCb {
    Hit h;
    PCb* p = nullptr;
    explicit DCb(VkCommandBuffer c) : h(hit(c)) {
        if (h.pd) p = h.pd->t.cbs.find(reinterpret_cast<uintptr_t>(c));
    }
    const VkuDeviceDispatchTable& t() const { return h.dd->table; }
    // a draw / dispatch: count it, and note the sets bound with a writing pipeline
    void work(int bp, bool dispatch, bool indirect) {
        if (!p) return;
        if (dispatch) ++p->ndisp;
        else ++p->ndraw;
        po_work(p->po.get(), dispatch, indirect);  // round 19
        CbDiag* d = p->dg.get();
        if (!d || !d->cur_w[bp]) return;
        for (uint32_t i = 0; i < 8; ++i) {
            const uint64_t s = d->sets[bp][i];
            if (!s || d->wsets.size() >= 64) continue;
            bool dup = false;
            for (const CbDiag::WSet& w : d->wsets) dup = dup || (w.pipe == d->cur_pipe[bp] && w.set == s && w.idx == i);
            if (!dup) d->wsets.push_back({d->cur_pipe[bp], s, i});
        }
    }
};

#define PAIR_DRAW(name, bp, disp, params, args) \
    VKAPI_ATTR void VKAPI_CALL dg_##name params { \
        DCb c(cb);                                \
        c.work(bp, disp, po_indirect(#name));     \
        c.t().name args;                          \
    }
PAIR_DRAW(CmdDraw, 0, false, (VkCommandBuffer cb, uint32_t a, uint32_t b, uint32_t d, uint32_t e), (cb, a, b, d, e))
PAIR_DRAW(CmdDrawIndexed, 0, false, (VkCommandBuffer cb, uint32_t a, uint32_t b, uint32_t d, int32_t e, uint32_t f), (cb, a, b, d, e, f))
PAIR_DRAW(CmdDrawIndirect, 0, false, (VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t s), (cb, b, o, n, s))
PAIR_DRAW(CmdDrawIndexedIndirect, 0, false, (VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t s), (cb, b, o, n, s))
PAIR_DRAW(CmdDrawIndirectCount, 0, false, (VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkBuffer cbuf, VkDeviceSize co, uint32_t n, uint32_t s),
          (cb, b, o, cbuf, co, n, s))
PAIR_DRAW(CmdDrawIndexedIndirectCount, 0, false,
          (VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkBuffer cbuf, VkDeviceSize co, uint32_t n, uint32_t s), (cb, b, o, cbuf, co, n, s))
PAIR_DRAW(CmdDrawMeshTasksEXT, 0, false, (VkCommandBuffer cb, uint32_t x, uint32_t y, uint32_t z), (cb, x, y, z))
PAIR_DRAW(CmdDrawMeshTasksIndirectEXT, 0, false, (VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t s), (cb, b, o, n, s))
PAIR_DRAW(CmdDrawMeshTasksIndirectCountEXT, 0, false,
          (VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkBuffer cbuf, VkDeviceSize co, uint32_t n, uint32_t s), (cb, b, o, cbuf, co, n, s))
PAIR_DRAW(CmdDispatch, 1, true, (VkCommandBuffer cb, uint32_t x, uint32_t y, uint32_t z), (cb, x, y, z))
PAIR_DRAW(CmdDispatchBase, 1, true, (VkCommandBuffer cb, uint32_t a, uint32_t b, uint32_t d, uint32_t x, uint32_t y, uint32_t z), (cb, a, b, d, x, y, z))
PAIR_DRAW(CmdDispatchIndirect, 1, true, (VkCommandBuffer cb, VkBuffer b, VkDeviceSize o), (cb, b, o))
#undef PAIR_DRAW

VKAPI_ATTR void VKAPI_CALL dg_CmdPushConstants(VkCommandBuffer cb, VkPipelineLayout l, VkShaderStageFlags st, uint32_t off, uint32_t size, const void* v) {
    DCb c(cb);
    if (c.p && v && size >= 8 && c.h.pd->diag) {
        Diag& g = *c.h.pd->diag;
        if (!c.p->dg) c.p->dg = std::make_unique<CbDiag>();
        std::lock_guard<std::mutex> lk(g.mu);
        if (!g.bda.empty())
            for (uint32_t o = (8 - (off & 7)) & 7; o + 8 <= size; o += 8) {
                uint64_t a;
                std::memcpy(&a, static_cast<const unsigned char*>(v) + o, 8);
                if (!a) continue;
                auto it = g.bda.upper_bound(a);
                if (it == g.bda.begin()) continue;
                --it;
                if (a < it->first + it->second.second && c.p->dg->bda_bufs.size() < 256) c.p->dg->bda_bufs.push_back(it->second.first);
            }
    }
    c.t().CmdPushConstants(cb, l, st, off, size, v);
}

VkDeviceAddress bda_note(VkDevice d, const VkBufferDeviceAddressInfo* bi, VkDeviceAddress a) {
    Hit h = hit(d);
    if (h.pd && h.pd->diag && bi && a) {
        Diag& g = *h.pd->diag;
        std::lock_guard<std::mutex> lk(g.mu);
        auto it = g.bufs.find(handle_key(bi->buffer));
        g.bda[a] = {handle_key(bi->buffer), it == g.bufs.end() ? 1 : it->second.size};
    }
    return a;
}
VKAPI_ATTR VkDeviceAddress VKAPI_CALL dg_GetBufferDeviceAddress(VkDevice d, const VkBufferDeviceAddressInfo* bi) {
    return bda_note(d, bi, hit(d).dd->table.GetBufferDeviceAddress(d, bi));
}
VKAPI_ATTR VkDeviceAddress VKAPI_CALL dg_GetBufferDeviceAddressKHR(VkDevice d, const VkBufferDeviceAddressInfo* bi) {
    return bda_note(d, bi, hit(d).dd->table.GetBufferDeviceAddressKHR(d, bi));
}
VKAPI_ATTR VkDeviceAddress VKAPI_CALL dg_GetBufferDeviceAddressEXT(VkDevice d, const VkBufferDeviceAddressInfo* bi) {
    return bda_note(d, bi, hit(d).dd->table.GetBufferDeviceAddressEXT(d, bi));
}
VKAPI_ATTR VkResult VKAPI_CALL dg_SetDebugUtilsObjectNameEXT(VkDevice d, const VkDebugUtilsObjectNameInfoEXT* ni) {
    Hit h = hit(d);
    if (h.pd && h.pd->diag && ni && ni->pObjectName) {
        Diag& g = *h.pd->diag;
        std::lock_guard<std::mutex> lk(g.mu);
        if (g.names.size() < (1u << 20)) {
            std::string s(ni->pObjectName);
            for (char& ch : s)
                if (ch == ' ' || ch == '\n' || ch == '\t') ch = '_';
            g.names[ni->objectHandle] = s.substr(0, 80);
        }
    }
    return h.dd->table.SetDebugUtilsObjectNameEXT ? h.dd->table.SetDebugUtilsObjectNameEXT(d, ni) : VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL dg_CmdBeginDebugUtilsLabelEXT(VkCommandBuffer cb, const VkDebugUtilsLabelEXT* l) {
    DCb c(cb);
    if (c.p && l && l->pLabelName) {
        if (!c.p->dg) c.p->dg = std::make_unique<CbDiag>();
        if (c.p->dg->label.empty()) {
            c.p->dg->label = std::string(l->pLabelName).substr(0, 60);
            for (char& ch : c.p->dg->label)
                if (ch == ' ') ch = '_';
        }
    }
    c.t().CmdBeginDebugUtilsLabelEXT(cb, l);
}

// ---- APPWAIT (installed only with WDB_PAIR_DIAG_APPWAIT=1): every call that can block or poll for the GPU, timed ----------------
// The inner function is the layer's own intercept where pair mode has one (its edges and records stay as they were), else the driver's.
template <class F>
F inner(const char* name) {
    return reinterpret_cast<F>(sync_proc(name));
}
Diag* aw(const Hit& h) { return h.pd && h.pd->diag_appwait ? h.pd->diag : nullptr; }
// a W record: kind, thread, start, end, result, timeout, then the objects (semaphore:value or fence)
void w_rec(Diag& g, const char* kind, uint64_t t0, uint64_t t1, int r, uint64_t timeout, uint32_t flags, const std::string& objs) {
    g.w_calls.fetch_add(1, std::memory_order_relaxed);
    const uint64_t tid = thread_id();
    std::lock_guard<std::mutex> fl(g.fmu);
    name_thread_fmu(g, tid);
    raw_line(g, "W %s %" PRIu64 " %" PRIu64 " %" PRIu64 " %d %" PRIu64 " %u %s", kind, tid, t0, t1, r, timeout, flags, objs.empty() ? "-" : objs.c_str());
}
// a poll of one object: one K / F record when the polled state changes (value moved on / fence signalled), with the polls before it
void poll_rec(Diag& g, char kind, uint64_t obj, uint64_t value, bool done_or_changed_only_by_value, uint64_t t) {
    const uint64_t tid = thread_id();
    const uint64_t key = (obj * 0x9e3779b97f4a7c15ull) ^ (tid << 1) ^ static_cast<uint64_t>(kind);
    std::lock_guard<std::mutex> al(g.amu);
    Diag::Poll& p = g.polls[key];
    if (kind == 'K') {  // a counter read: value
        if (!p.seen) {
            p = {value, 1, t, true};
            return;
        }
        if (value == p.last) {
            ++p.polls;
            return;
        }
        const Diag::Poll old = p;
        p = {value, 1, t, true};
        std::lock_guard<std::mutex> fl(g.fmu);
        name_thread_fmu(g, tid);
        raw_line(g, "K %" PRIu64 " %" PRIx64 " %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64, tid, obj, old.last, value, old.polls, old.t_first, t);
        return;
    }
    // 'F': a fence status / zero-timeout wait; value 1 = signalled, 0 = not yet
    (void)done_or_changed_only_by_value;
    if (!value) {
        if (!p.polls) p.t_first = t;
        ++p.polls;
        return;
    }
    if (p.polls) {
        std::lock_guard<std::mutex> fl(g.fmu);
        name_thread_fmu(g, tid);
        raw_line(g, "F %" PRIu64 " %" PRIx64 " %" PRIu64 " %" PRIu64 " %" PRIu64, tid, obj, p.polls, p.t_first, t);
    }
    p.polls = 0;
}
std::string sems_str(const VkSemaphoreWaitInfo* wi) {
    std::string s;
    char b[48];
    for (uint32_t i = 0; wi && i < wi->semaphoreCount && i < 8; ++i) {
        std::snprintf(b, sizeof b, "%s%" PRIx64 ":%" PRIu64, i ? "," : "", handle_key(wi->pSemaphores[i]), wi->pValues ? wi->pValues[i] : 0);
        s += b;
    }
    return s;
}
std::string fences_str(uint32_t n, const VkFence* f) {
    std::string s;
    char b[32];
    for (uint32_t i = 0; f && i < n && i < 8; ++i) {
        std::snprintf(b, sizeof b, "%s%" PRIx64, i ? "," : "", handle_key(f[i]));
        s += b;
    }
    return s;
}
template <PFN_vkWaitSemaphores (*Inner)()>
VkResult aw_wait_sems(VkDevice d, const VkSemaphoreWaitInfo* wi, uint64_t t, const char* kind) {
    Hit h = hit(d);
    Diag* g = aw(h);
    const uint64_t t0 = g ? diag_ns() : 0;
    const VkResult r = Inner()(d, wi, t);
    if (g) w_rec(*g, kind, t0, diag_ns(), r, t, wi ? wi->flags : 0, sems_str(wi));
    return r;
}
PFN_vkWaitSemaphores in_ws() {
    static const auto f = inner<PFN_vkWaitSemaphores>("vkWaitSemaphores");
    return f;
}
PFN_vkWaitSemaphores in_wsk() {
    static const auto f = inner<PFN_vkWaitSemaphores>("vkWaitSemaphoresKHR");
    return f;
}
VKAPI_ATTR VkResult VKAPI_CALL aw_WaitSemaphores(VkDevice d, const VkSemaphoreWaitInfo* wi, uint64_t t) { return aw_wait_sems<in_ws>(d, wi, t, "wait_sems"); }
VKAPI_ATTR VkResult VKAPI_CALL aw_WaitSemaphoresKHR(VkDevice d, const VkSemaphoreWaitInfo* wi, uint64_t t) { return aw_wait_sems<in_wsk>(d, wi, t, "wait_sems"); }
template <const char* Name>
VkResult aw_counter(VkDevice d, VkSemaphore s, uint64_t* v) {
    static const auto f = inner<PFN_vkGetSemaphoreCounterValue>(Name);
    Hit h = hit(d);
    const VkResult r = f(d, s, v);
    if (Diag* g = aw(h); g && r == VK_SUCCESS && v) {
        g->k_reads.fetch_add(1, std::memory_order_relaxed);
        poll_rec(*g, 'K', handle_key(s), *v, false, diag_ns());
    }
    return r;
}
constexpr char kGscv[] = "vkGetSemaphoreCounterValue";
constexpr char kGscvK[] = "vkGetSemaphoreCounterValueKHR";
VKAPI_ATTR VkResult VKAPI_CALL aw_GetSemaphoreCounterValue(VkDevice d, VkSemaphore s, uint64_t* v) { return aw_counter<kGscv>(d, s, v); }
VKAPI_ATTR VkResult VKAPI_CALL aw_GetSemaphoreCounterValueKHR(VkDevice d, VkSemaphore s, uint64_t* v) { return aw_counter<kGscvK>(d, s, v); }
VKAPI_ATTR VkResult VKAPI_CALL aw_WaitForFences(VkDevice d, uint32_t n, const VkFence* f, VkBool32 all, uint64_t t) {
    Hit h = hit(d);
    Diag* g = aw(h);
    const uint64_t t0 = g ? diag_ns() : 0;
    const VkResult r = h.dd->table.WaitForFences(d, n, f, all, t);
    if (g) {
        if (t == 0 && n == 1) {  // a zero-timeout wait on one fence is a poll
            g->f_reads.fetch_add(1, std::memory_order_relaxed);
            poll_rec(*g, 'F', handle_key(f[0]), r == VK_SUCCESS ? 1 : 0, false, diag_ns());
        } else {
            w_rec(*g, "wait_fences", t0, diag_ns(), r, t, all ? 1u : 0u, fences_str(n, f));
        }
    }
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL aw_GetFenceStatus(VkDevice d, VkFence f) {
    Hit h = hit(d);
    const VkResult r = h.dd->table.GetFenceStatus(d, f);
    if (Diag* g = aw(h)) {
        g->f_reads.fetch_add(1, std::memory_order_relaxed);
        poll_rec(*g, 'F', handle_key(f), r == VK_SUCCESS ? 1 : 0, false, diag_ns());
    }
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL aw_QueueWaitIdle(VkQueue q) {
    static const auto f = inner<PFN_vkQueueWaitIdle>("vkQueueWaitIdle");
    Hit h = hit(q);
    Diag* g = aw(h);
    const uint64_t t0 = g ? diag_ns() : 0;
    const VkResult r = f(q);
    if (g) {
        char b[32];
        std::snprintf(b, sizeof b, "%" PRIx64, handle_key(q));
        w_rec(*g, "queue_idle", t0, diag_ns(), r, 0, 0, b);
    }
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL aw_DeviceWaitIdle(VkDevice d) {
    static const auto f = inner<PFN_vkDeviceWaitIdle>("vkDeviceWaitIdle");
    Hit h = hit(d);
    Diag* g = aw(h);
    const uint64_t t0 = g ? diag_ns() : 0;
    const VkResult r = f(d);
    if (g) w_rec(*g, "device_idle", t0, diag_ns(), r, 0, 0, "");
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL aw_AcquireNextImageKHR(VkDevice d, VkSwapchainKHR sc, uint64_t t, VkSemaphore s, VkFence fe, uint32_t* i) {
    static const auto f = inner<PFN_vkAcquireNextImageKHR>("vkAcquireNextImageKHR");
    Hit h = hit(d);
    Diag* g = aw(h);
    const uint64_t t0 = g ? diag_ns() : 0;
    const VkResult r = f(d, sc, t, s, fe, i);
    if (g) {
        char b[64];
        std::snprintf(b, sizeof b, "%" PRIx64 ":%" PRIx64 ":%u", handle_key(s), handle_key(fe), i ? *i : 0u);
        w_rec(*g, "acquire", t0, diag_ns(), r, t, 0, b);
    }
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL aw_AcquireNextImage2KHR(VkDevice d, const VkAcquireNextImageInfoKHR* ai, uint32_t* i) {
    static const auto f = inner<PFN_vkAcquireNextImage2KHR>("vkAcquireNextImage2KHR");
    Hit h = hit(d);
    Diag* g = aw(h);
    const uint64_t t0 = g ? diag_ns() : 0;
    const VkResult r = f(d, ai, i);
    if (g) {
        char b[64];
        std::snprintf(b, sizeof b, "%" PRIx64 ":%" PRIx64 ":%u", ai ? handle_key(ai->semaphore) : 0, ai ? handle_key(ai->fence) : 0, i ? *i : 0u);
        w_rec(*g, "acquire", t0, diag_ns(), r, ai ? ai->timeout : 0, 0, b);
    }
    return r;
}

struct NamedFn {
    const char* name;
    PFN_vkVoidFunction fn;
};
const NamedFn kAwFns[] = {
    {"vkWaitSemaphores", WDB_ENTRY(aw_WaitSemaphores)},
    {"vkWaitSemaphoresKHR", WDB_ENTRY(aw_WaitSemaphoresKHR)},
    {"vkGetSemaphoreCounterValue", WDB_ENTRY(aw_GetSemaphoreCounterValue)},
    {"vkGetSemaphoreCounterValueKHR", WDB_ENTRY(aw_GetSemaphoreCounterValueKHR)},
    {"vkWaitForFences", WDB_ENTRY(aw_WaitForFences)},
    {"vkGetFenceStatus", WDB_ENTRY(aw_GetFenceStatus)},
    {"vkQueueWaitIdle", WDB_ENTRY(aw_QueueWaitIdle)},
    {"vkDeviceWaitIdle", WDB_ENTRY(aw_DeviceWaitIdle)},
    {"vkAcquireNextImageKHR", WDB_ENTRY(aw_AcquireNextImageKHR)},
    {"vkAcquireNextImage2KHR", WDB_ENTRY(aw_AcquireNextImage2KHR)},
};
const NamedFn kDiagFns[] = {
    {"vkCmdDraw", WDB_ENTRY(dg_CmdDraw)},
    {"vkCmdDrawIndexed", WDB_ENTRY(dg_CmdDrawIndexed)},
    {"vkCmdDrawIndirect", WDB_ENTRY(dg_CmdDrawIndirect)},
    {"vkCmdDrawIndexedIndirect", WDB_ENTRY(dg_CmdDrawIndexedIndirect)},
    {"vkCmdDrawIndirectCount", WDB_ENTRY(dg_CmdDrawIndirectCount)},
    {"vkCmdDrawIndexedIndirectCount", WDB_ENTRY(dg_CmdDrawIndexedIndirectCount)},
    {"vkCmdDrawMeshTasksEXT", WDB_ENTRY(dg_CmdDrawMeshTasksEXT)},
    {"vkCmdDrawMeshTasksIndirectEXT", WDB_ENTRY(dg_CmdDrawMeshTasksIndirectEXT)},
    {"vkCmdDrawMeshTasksIndirectCountEXT", WDB_ENTRY(dg_CmdDrawMeshTasksIndirectCountEXT)},
    {"vkCmdDispatch", WDB_ENTRY(dg_CmdDispatch)},
    {"vkCmdDispatchBase", WDB_ENTRY(dg_CmdDispatchBase)},
    {"vkCmdDispatchIndirect", WDB_ENTRY(dg_CmdDispatchIndirect)},
    {"vkCmdPushConstants", WDB_ENTRY(dg_CmdPushConstants)},
    {"vkGetBufferDeviceAddress", WDB_ENTRY(dg_GetBufferDeviceAddress)},
    {"vkGetBufferDeviceAddressKHR", WDB_ENTRY(dg_GetBufferDeviceAddressKHR)},
    {"vkGetBufferDeviceAddressEXT", WDB_ENTRY(dg_GetBufferDeviceAddressEXT)},
    {"vkSetDebugUtilsObjectNameEXT", WDB_ENTRY(dg_SetDebugUtilsObjectNameEXT)},
    {"vkCmdBeginDebugUtilsLabelEXT", WDB_ENTRY(dg_CmdBeginDebugUtilsLabelEXT)},
};

}  // namespace

PFN_vkVoidFunction diag_proc(const PDev& pd, const char* name) {
    if (!name) return nullptr;
    if (pd.diag_appwait)
        for (const NamedFn& f : kAwFns)
            if (!std::strcmp(f.name, name)) return f.fn;
    if (!pd.diag_lists) return nullptr;
    for (const NamedFn& f : kDiagFns)
        if (!std::strcmp(f.name, name)) return f.fn;
    return nullptr;
}

}  // namespace wdb::pair
