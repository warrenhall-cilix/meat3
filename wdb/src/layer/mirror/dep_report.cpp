// AFR_DEP* line formats (dep_report.h).
#include "layer/mirror/dep_report.h"

#include <algorithm>
#include <cstdarg>
#include <cstdio>

namespace wdb::mirror::dep {
namespace {

struct Out {
    char* b;
    size_t cap, n = 0;
    Out(char* buf, size_t c) : b(buf), cap(c) {
        if (cap) b[0] = 0;
    }
    __attribute__((format(printf, 2, 3))) void f(const char* fmt, ...) {
        if (n + 1 >= cap) return;
        va_list ap;
        va_start(ap, fmt);
        const int k = std::vsnprintf(b + n, cap - n, fmt, ap);
        va_end(ap);
        if (k > 0) n = std::min(cap - 1, n + static_cast<size_t>(k));
    }
    void u(const char* key, uint64_t v) { f(" %s=%llu", key, static_cast<unsigned long long>(v)); }
    void i(const char* key, int64_t v) {  // kNone -> '-'
        if (v < 0) f(" %s=-", key);
        else u(key, static_cast<uint64_t>(v));
    }
    void list(const char* key, const uint64_t* v, size_t n_) {
        f(" %s=", key);
        for (size_t k = 0; k < n_; ++k) f(k ? ",%llu" : "%llu", static_cast<unsigned long long>(v[k]));
    }
    void name(const char* s) {
        if (s && s[0]) f(" name=\"%s\"", s);
        else f(" name=-");
    }
};

const char* q_or_dash(uint8_t q, char* tmp) {
    if (q == kQUnknown) return "?";
    if (q > kQUnknown) return "-";
    tmp[0] = static_cast<char>('0' + q);
    tmp[1] = 0;
    return tmp;
}

}  // namespace

size_t format_init(char* buf, size_t cap, const InitInfo& i) {
    Out o(buf, cap);
    o.f("AFR_DEP_INIT dev=D%u state=%s reason=%s mode=%s", i.dev, i.on ? "on" : "off", i.on ? "none" : i.reason, i.mode);
    if (!i.on) return o.n;
    o.f(" b_exec=%s level=%u buffers=%u top=%u period_s=%u", i.b_exec, i.opt.level, i.opt.buffers ? 1u : 0u, i.opt.top, i.opt.period_s);
    // How to read the numbers (DECISIONS item 16): positions are command ordinals, frames in flight come from the application's
    // own waits (an upper bound), buffer figures are a lower bound.
    o.f(" pos=cmd_ordinal fif=app_waits buf_bytes=lower_bound blind=%s", kBlind);
    return o.n;
}

size_t format_frame(char* buf, size_t cap, uint32_t dev, const FrameReport& f) {
    Out o(buf, cap);
    auto e = [&](Bucket b, size_t k) { return f.e[static_cast<size_t>(b)][k]; };
    o.f("AFR_DEP dev=D%u", dev);
    o.u("frame", f.frame), o.u("dt_us", f.dt_us), o.u("work", f.work), o.u("submits", f.submits), o.u("submits_off", f.submits_off);
    o.u("cbs", f.cbs), o.u("cb_render", f.cb_render), o.u("cb_mixed", f.cb_mixed), o.u("cb_xfer", f.cb_xfer), o.u("cb_empty", f.cb_empty);
    o.u("cb_unknown", f.cb_unknown), o.u("cb_both", f.cb_both), o.u("both_query", f.both_query), o.u("both_ts", f.both_ts);
    o.u("both_event", f.both_event), o.u("both_readback", f.both_readback), o.u("cb_incomplete", f.cb_incomplete);
    o.u("cb_resubmit", f.cb_resubmit), o.u("w_render", f.w_render), o.u("w_repl", f.w_repl);
    o.u("e_read_img", e(Bucket::Read, 0)), o.u("e_read_buf", e(Bucket::Read, 1));
    o.u("e_rmw_img", e(Bucket::Rmw, 0)), o.u("e_rmw_buf", e(Bucket::Rmw, 1));
    o.u("e_uav_img", e(Bucket::Uav, 0)), o.u("e_uav_buf", e(Bucket::Uav, 1));
    o.u("e_over_img", e(Bucket::Over, 0)), o.u("e_over_buf", e(Bucket::Over, 1));
    o.u("e_unk_img", e(Bucket::Unk, 0)), o.u("e_unk_buf", e(Bucket::Unk, 1));
    o.u("e_units", f.e_units);
    o.list("e_wq", f.e_wq, 4), o.list("e_rq", f.e_rq, 5), o.list("p_wq", f.p_wq, 4);
    o.u("e_late_early", f.e_late_early), o.i("tail_pm", f.tail_pm);
    o.u("old_odd", f.old_odd), o.u("old_even", f.old_even);
    o.u("old_odd_img", e(Bucket::OldOdd, 0)), o.u("old_even_img", e(Bucket::OldEven, 0));
    o.u("win_prev", f.win_prev), o.u("mem_repl", f.mem_repl);
    o.u("draws", f.draws), o.u("dispatches", f.dispatches), o.u("uav_cmds", f.uav_cmds), o.u("bda_cmds", f.bda_cmds);
    o.u("bindless_binds", f.bindless_binds), o.u("push_reads", f.push_reads), o.u("push_tmpl", f.push_tmpl), o.u("open_reads", f.open_reads);
    o.u("queries", f.queries), o.u("timestamps", f.timestamps), o.u("query_copies", f.query_copies);
    o.u("readback_bytes", f.readback_bytes), o.u("readback_cmds", f.readback_cmds);
    o.i("fif", f.fif), o.i("fif_block", f.fif_block);
    o.u("mirror_rec_us", f.mirror_rec_us), o.u("dep_rec_us", f.dep_rec_us), o.u("rec_cmds", f.rec_cmds);
    o.u("submit_us", f.submit_us), o.u("submit_b_us", f.submit_b_us), o.u("present_us", f.present_us), o.u("dep_us", f.dep_us);
    o.u("dropped_ev", f.dropped_ev), o.u("unresolved", f.unresolved);
    o.u("both_other", f.both_other);  // appended (Stage 2b P4 integration)
    o.u("both_bufw", f.both_bufw);    // appended (ruling 60)
    return o.n;
}

size_t format_res(char* buf, size_t cap, uint32_t dev, uint64_t frame, const ResLine& l) {
    Out o(buf, cap);
    char t1[2], t2[2];
    o.f("AFR_DEP_RES dev=D%u frame=%llu kind=%s id=%llu", dev, static_cast<unsigned long long>(frame), l.img ? "img" : "buf",
        static_cast<unsigned long long>(l.id));
    o.name(l.name);
    o.f(" bucket=%s bytes=%llu wq=%s rq=%s age=%u", to_string(l.bucket), static_cast<unsigned long long>(l.bytes), q_or_dash(l.wq, t1),
        q_or_dash(l.rq, t2), l.age);
    return o.n;
}

size_t format_total(char* buf, size_t cap, uint32_t dev, const TotalReport& t) {
    Out o(buf, cap);
    auto e = [&](Bucket b) { return t.e[static_cast<size_t>(b)]; };
    o.f("AFR_DEP_TOTAL dev=D%u why=%s", dev, t.why);
    o.u("frames", t.frames), o.u("empty_frames", t.empty_frames), o.u("res_img", t.res_img), o.u("res_mem", t.res_mem);
    o.u("segs", t.segs), o.u("seg_coarsened", t.seg_coarsened), o.u("mem_bytes", t.mem_bytes), o.u("log_bytes_hwm", t.log_bytes_hwm);
    o.u("e_read", e(Bucket::Read)), o.u("e_rmw", e(Bucket::Rmw)), o.u("e_uav", e(Bucket::Uav)), o.u("e_over", e(Bucket::Over));
    o.u("e_unk", e(Bucket::Unk)), o.u("old_odd", e(Bucket::OldOdd)), o.u("old_even", e(Bucket::OldEven));
    o.u("win_prev", t.win_prev), o.u("mem_repl", t.mem_repl);
    o.u("obs_p50", t.obs_p50), o.u("obs_p95", t.obs_p95), o.u("obs_max", t.obs_max);
    o.u("pos_p50", t.pos_p50), o.u("pos_p95", t.pos_p95), o.u("pos_max", t.pos_max);
    o.u("obs_img_p95", t.obs_img_p95), o.u("pos_img_p95", t.pos_img_p95);
    o.u("dt_p50_us", t.dt_p50_us), o.u("dt_p95_us", t.dt_p95_us);
    o.i("fif_p50", t.fif_p50), o.i("fif_max", t.fif_max);
    o.u("fif_block_n", t.fif_block_n), o.i("fif_block_p50", t.fif_block_p50), o.i("fif_block_max", t.fif_block_max);
    o.u("layer_us_p50", t.layer_us_p50), o.u("layer_us_p95", t.layer_us_p95);
    o.u("dep_cost_us_p50", t.dep_cost_us_p50), o.u("dep_cost_us_p95", t.dep_cost_us_p95);
    o.u("dep_us_p50", t.dep_us_p50), o.u("dep_us_p95", t.dep_us_p95), o.u("lock_wait_us_max", t.lock_wait_us_max);
    o.u("cb_render", t.cb_render), o.u("cb_mixed", t.cb_mixed), o.u("cb_xfer", t.cb_xfer), o.u("cb_both", t.cb_both);
    o.u("both_query", t.both_query), o.u("both_ts", t.both_ts), o.u("both_event", t.both_event), o.u("both_readback", t.both_readback);
    o.u("dropped_ev", t.dropped_ev), o.u("unresolved", t.unresolved), o.u("top_rows", t.top_rows);
    o.u("both_other", t.both_other);  // appended (Stage 2b P4 integration)
    o.u("both_bufw", t.both_bufw);    // appended (ruling 60)
    return o.n;
}

size_t format_top(char* buf, size_t cap, uint32_t dev, const char* why, const TopRow& r, const char* fmt) {
    Out o(buf, cap);
    o.f("AFR_DEP_TOP dev=D%u why=%s rank=%llu kind=%s id=%llu", dev, why, static_cast<unsigned long long>(r.rank), r.img ? "img" : "buf",
        static_cast<unsigned long long>(r.id));
    o.name(r.name);
    if (r.img) {
        o.f(" fmt=%s extent=%ux%ux%u mips=%u layers=%u samples=%u usage=0x%x", fmt && fmt[0] ? fmt : "-", r.w, r.h, r.d, r.mips, r.layers,
            r.samples, r.usage);
    } else {
        o.f(" fmt=- extent=- mips=0 layers=0 samples=0 usage=0x0");
    }
    o.u("bytes", r.bytes);
    o.f(" live=%u class=%s", r.live ? 1u : 0u, to_string(r.cls));
    o.u("frames_w", r.c.frames_w), o.u("e_read", r.c.e_read), o.u("e_rmw", r.c.e_rmw), o.u("e_uav", r.c.e_uav), o.u("e_over", r.c.e_over);
    o.u("e_unk", r.c.e_unk), o.u("old_odd", r.c.old_odd), o.u("old_even", r.c.old_even), o.u("edge_bytes", r.edge_bytes);
    o.list("wq", r.wq, 4), o.list("rq", r.rq, 5);
    o.i("first_w", r.first_w), o.i("last_w", r.last_w);
    return o.n;
}

size_t format_fend(char* buf, size_t cap, uint32_t dev, const char* why, const FrameEnd& f) {
    Out o(buf, cap);
    o.f("AFR_DEP_FEND dev=D%u why=%s state=%s", dev, why, f.found ? "found" : "none");
    if (!f.found) {
        o.u("candidates", f.candidates);
        return o.n;
    }
    o.f(" sem=0x%llx shape=%s value_minus_frame=%lld", static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(f.sem)), f.pre ? "pre" : "post",
        static_cast<long long>(f.value_minus_frame));
    o.u("run", f.run);
    o.u("sig_tid", f.sig_tid);
    if (f.waiter_tid) o.u("waiter_tid", f.waiter_tid);
    else o.f(" waiter_tid=-");
    o.u("waits", f.waits);
    o.u("waits_seq", f.waits_seq);
    o.u("waiters", f.waiters);
    o.u("candidates", f.candidates);
    return o.n;
}

}  // namespace wdb::mirror::dep
