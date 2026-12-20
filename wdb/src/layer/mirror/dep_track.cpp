// Dependency recon tracker core (dep_track.h). Pure C++: no Vulkan, no logging; the layer logs what it returns.
#include "layer/mirror/dep_track.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <new>

#include "layer/mirror/afr_logic.h"

namespace wdb::mirror::dep {

// ---- DepLog --------------------------------------------------------------------------------------------------------------
DepLog::~DepLog() { std::free(ev); }

void DepLog::begin(bool is_secondary, bool render_pass_continue) {
    static_cast<LogHead&>(*this) = LogHead{};
    n = 0;
    work = draws = dispatches = xfer_cmds = uav_cmds = bda_cmds = bindless_binds = 0;
    push_reads = push_tmpl = queries = timestamps = query_copies = dropped = 0;
    why = 0;
    has_render = false;
    in_render = render_pass_continue;
    secondary = is_secondary;
    pipe_flags[0] = pipe_flags[1] = 0;
    scope_colors = 0;
    applied = 0;
    scope = Scope{};
    dedup.clear();
}

bool DepLog::push(const DepEv& e) {
    if (e.kind == Ev::Read && !(e.flags & kEvXferSrc) && dedup.seen_or_add(e.res, e.a, e.b)) return true;
    if (n == cap) {
        if (cap >= kMaxEvents) return ++dropped, false;
        const uint32_t nc = cap ? std::min(cap * 2, kMaxEvents) : 64;
        // Recording thread, first growth of this command buffer's log only: capacity is kept across recordings.
        void* p = std::realloc(ev, static_cast<size_t>(nc) * sizeof(DepEv));
        if (!p) return ++dropped, false;
        ev = static_cast<DepEv*>(p);
        cap = nc;
    }
    ev[n++] = e;
    return true;
}

void DepLog::append_secondary(const DepLog& s) {
    for (uint32_t i = 0; i < s.n; ++i) {
        DepEv e = s.ev[i];
        e.pos += work;
        push(e);
    }
    work += s.work, draws += s.draws, dispatches += s.dispatches, xfer_cmds += s.xfer_cmds, uav_cmds += s.uav_cmds;
    bda_cmds += s.bda_cmds, bindless_binds += s.bindless_binds, push_reads += s.push_reads, push_tmpl += s.push_tmpl;
    queries += s.queries, timestamps += s.timestamps, query_copies += s.query_copies, dropped += s.dropped;
    why = static_cast<uint8_t>(why | s.why);
    has_render = has_render || s.has_render;
    // The secondary's record-time cost is charged to every primary that executes it (documented).
    cmds += s.cmds, samples += s.samples, sampled_ns += s.sampled_ns;
    hooks += s.hooks, hook_samples += s.hook_samples, hook_sampled_ns += s.hook_sampled_ns, own_ns += s.own_ns;
}

// ---- Tracker internals -----------------------------------------------------------------------------------------------------
struct Tracker::Res {
    enum class K : uint8_t { Image, Memory, Buffer, View, Fb, Rp } k;
    bool dead = false;
    uint32_t listed = 0;    // the frame (stored form) whose work list holds it
    uint32_t ev_frame = 0;  // the frame (stored form) of its last event
    uint64_t id = 0;
    char name[64] = {};
    // Image
    ImageDesc img;
    ImageLayout lay;
    std::vector<UnitState> units;
    std::vector<uint64_t> ub;
    // Memory
    MemDesc mem;
    SegList segs{0};
    bool buf_named = false;  // name came from a bound buffer (a memory name replaces it)
    // Image and Memory: run statistics
    ResCounts c;
    uint64_t edge_bytes = 0, wq[4] = {}, rq[5] = {};
    int64_t first_w = kNone, last_w = kNone;
    uint64_t wseq = 0;  // write / discard events applied (write_seqs)
    uint32_t pres_copy = 0;  // ruling 43: the frame (stored form) in which a copy / blit / resolve read it into a presentation image
    uint32_t pres_last = 0;  // ... in which it was the last image render wrote before a draw into a presentation image
    ::wdb::mirror::afr::dsync::proof::State proof;  // ruling 56 (images)
    // Buffer
    uint64_t size = 0, bind_off = 0;
    const void* mem_key = nullptr;
    // View
    const void* image = nullptr;
    uint64_t range = 0;
    // Framebuffer / render pass
    std::vector<const void*> views;
    std::vector<uint8_t> att;
    std::vector<uint32_t> final_layouts;  // legacy render pass: finalLayout per attachment (empty: not given)
    std::vector<uint32_t> view_masks;     // legacy render pass: multiview mask per attachment (empty or 0: no multiview)
    uint32_t fb_layers = 0;               // framebuffer: its layers (0: not known)

    explicit Res(K kind) : k(kind) {}
    bool tracked() const { return k == K::Image || k == K::Memory; }
};

struct Tracker::FrameAcc {
    FrameReport r;
    uint32_t min_tail = UINT32_MAX;
    uint64_t mirror_rec_ns = 0, dep_rec_ns = 0, dep_ns = 0;
};

struct Tracker::Run {
    uint64_t frames = 0, empty = 0;
    uint64_t e[static_cast<size_t>(Bucket::kCount)] = {};
    uint64_t win_prev = 0, mem_repl = 0;
    Log2Hist obs, pos, obs_img, pos_img, dt, fif, layer, dep_cost, dep;
    uint64_t cb_render = 0, cb_mixed = 0, cb_xfer = 0, cb_both = 0, both_query = 0, both_ts = 0, both_event = 0, both_readback = 0;
    uint64_t both_other = 0;
    uint64_t both_bufw = 0;
    uint64_t dropped = 0, unresolved = 0;
};

struct Tracker::Fif {
    struct Ring {
        uint64_t v[16] = {}, f[16] = {};
        uint32_t n = 0, head = 0;
    };
    std::unordered_map<const void*, uint64_t> fence;
    std::unordered_map<const void*, Ring> tl;
    int64_t completed = kNone;
    int64_t frame_block = kNone;  // largest blocking sample of the frame being built
    Log2Hist block;
    // Frame-end detection (dep_track.h FrameEnd).
    struct Cand {
        bool pre = true;
        uint64_t last_v = 0, last_frame = 0, run = 0;
        int64_t off = 0;
        uint64_t waits = 0;
        uint64_t wtid[4] = {}, wseq[4] = {}, wlast[4] = {};
        uint32_t nw = 0;
    };
    std::unordered_map<const void*, Cand> cand;
    uint64_t present_tid = 0;
    bool presented = false, after_present = false;
    std::vector<SigNote> last_sigs;  // empty-batch timeline signals of the present thread's latest submit since the present
    // The first submit after a present: its signals are "post" only once a later submit shows it was not also the last before
    // the next present (then they are noted once, as "pre").
    std::vector<SigNote> post_sigs;
    uint64_t post_frame = 0;
    bool post_pending = false;
    FrameEnd reported;                // what frame_end_changed last returned
};

Tracker::Tracker(const Options& o, Clock now) : opt_(o), now_(now), acc_(new FrameAcc), run_(new Run), fif_(new Fif) {
    work_.reserve(1024);
    next_work_.reserve(1024);
    last_present_ns_ = period_start_ns_ = now_();
}

Tracker::~Tracker() {
    for (Res* r : work_)  // destroyed while on the work list: no longer in the map
        if (r->dead) delete r;
    for (auto& kv : map_) delete kv.second;
    delete acc_;
    delete run_;
    delete fif_;
}

Tracker::Res* Tracker::find(const void* key) const {
    if (!key) return nullptr;
    if (key == last_key_) return last_res_;
    auto it = map_.find(key);
    Res* r = it == map_.end() ? nullptr : it->second;
    last_key_ = key, last_res_ = r;
    return r;
}

void Tracker::list(Res* r) {
    const uint32_t cur = static_cast<uint32_t>(frame_ + 1);
    r->ev_frame = cur;
    if (r->listed == cur) return;
    r->listed = cur;
    work_.push_back(r);
}

namespace {
void copy_name(char (&dst)[64], const char* s) {
    size_t i = 0;
    for (; s && s[i] && i < 63; ++i) dst[i] = s[i] == '"' ? '\'' : s[i];
    dst[i] = 0;
}
}  // namespace

// ---- registry ----------------------------------------------------------------------------------------------------------------
void Tracker::add_memory(const void* key, uint64_t id, const MemDesc& d) {
    std::lock_guard<std::mutex> lk(mu_);
    if (!key || map_.count(key)) return;
    Res* r = new (std::nothrow) Res(Res::K::Memory);
    if (!r) return;
    r->id = id;
    r->mem = d;
    r->segs.segs().reserve(8);
    map_[key] = r;
    last_key_ = nullptr;
    ++res_mem_;
}

void Tracker::add_image(const void* key, uint64_t id, const ImageDesc& d) {
    std::lock_guard<std::mutex> lk(mu_);
    if (!key || map_.count(key)) return;
    Res* r = new (std::nothrow) Res(Res::K::Image);
    if (!r) return;
    r->id = id;
    r->img = d;
    r->lay = image_layout(d.mips, d.layers);
    if (!d.swapchain) {
        r->units.assign(r->lay.units(), UnitState{});
        r->ub = unit_bytes(d.bytes, d.w, d.h, d.d, r->lay);
        ::wdb::mirror::afr::dsync::proof::init(r->proof, d.initial_layout, useq_);
    }
    map_[key] = r;
    last_key_ = nullptr;
    ++res_img_;
}

void Tracker::add_buffer(const void* key, uint64_t size) {
    std::lock_guard<std::mutex> lk(mu_);
    if (!key || map_.count(key)) return;
    Res* r = new (std::nothrow) Res(Res::K::Buffer);
    if (!r) return;
    r->size = size;
    map_[key] = r;
    last_key_ = nullptr;
}

void Tracker::bind_buffer(const void* buf, const void* mem, uint64_t off) {
    std::lock_guard<std::mutex> lk(mu_);
    Res* b = find(buf);
    if (!b || b->k != Res::K::Buffer || !mem) return;
    b->mem_key = mem;
    b->bind_off = off;
    Res* m = find(mem);
    if (m && m->k == Res::K::Memory && !m->name[0] && b->name[0]) std::memcpy(m->name, b->name, sizeof m->name), m->buf_named = true;
}

void Tracker::add_view(const void* key, const void* image, uint64_t packed_range) {
    std::lock_guard<std::mutex> lk(mu_);
    if (!key || map_.count(key)) return;
    Res* r = new (std::nothrow) Res(Res::K::View);
    if (!r) return;
    r->image = image;
    r->range = packed_range;
    map_[key] = r;
    last_key_ = nullptr;
}

void Tracker::add_framebuffer(const void* key, const void* const* views, uint32_t n, uint32_t layers) {
    std::lock_guard<std::mutex> lk(mu_);
    if (!key || map_.count(key)) return;
    Res* r = new (std::nothrow) Res(Res::K::Fb);
    if (!r) return;
    r->views.assign(views, views + n);
    r->fb_layers = layers;
    map_[key] = r;
    last_key_ = nullptr;
}

void Tracker::add_render_pass(const void* key, const uint8_t* att_flags, uint32_t n, const uint32_t* final_layouts, const uint32_t* view_masks) {
    std::lock_guard<std::mutex> lk(mu_);
    if (!key || map_.count(key)) return;
    Res* r = new (std::nothrow) Res(Res::K::Rp);
    if (!r) return;
    r->att.assign(att_flags, att_flags + n);
    if (final_layouts) r->final_layouts.assign(final_layouts, final_layouts + n);
    if (view_masks) r->view_masks.assign(view_masks, view_masks + n);
    map_[key] = r;
    last_key_ = nullptr;
}

void Tracker::set_name(const void* key, const char* name) {
    std::lock_guard<std::mutex> lk(mu_);
    Res* r = find(key);
    if (!r) return;
    copy_name(r->name, name);
    if (r->k == Res::K::Memory) r->buf_named = false;
    if (r->k == Res::K::Buffer && r->mem_key) {
        Res* m = find(r->mem_key);
        if (m && m->k == Res::K::Memory && (!m->name[0] || m->buf_named)) std::memcpy(m->name, r->name, sizeof m->name), m->buf_named = true;
    }
}

void Tracker::note_log_bytes(size_t bytes) {
    std::lock_guard<std::mutex> lk(mu_);
    log_bytes_hwm_ = std::max<uint64_t>(log_bytes_hwm_, bytes);
}

void Tracker::retire(Res* r) {
    if (!r->tracked() || r->edge_bytes == 0) return;
    TopRow row = top_row(r);
    row.live = false;
    retired_.push_back(row);
    const size_t keep = 4 * static_cast<size_t>(std::max<uint32_t>(opt_.top, 1));
    if (retired_.size() > keep) {
        auto smallest = std::min_element(retired_.begin(), retired_.end(), [](const TopRow& a, const TopRow& b) {
            return a.edge_bytes != b.edge_bytes ? a.edge_bytes < b.edge_bytes : a.bytes < b.bytes;
        });
        retired_.erase(smallest);
    }
}

void Tracker::free_res(Res* r) { delete r; }

void Tracker::written_images(const DepLog& log, std::vector<std::pair<const void*, uint32_t>>* out) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto view_img = [&](const void* v) -> const void* {
        const Res* r = find(v);
        return r && r->k == Res::K::View ? r->image : nullptr;
    };
    for (uint32_t i = 0; i < log.n; ++i) {
        const DepEv& e = log.ev[i];
        if (e.flags & kEvBuffer) continue;
        if (e.kind != Ev::Write && e.kind != Ev::RpStore && e.kind != Ev::Discard) continue;
        if (e.flags & kEvFb) {
            const Res* fb = find(e.res);
            if (!fb || fb->k != Res::K::Fb) continue;
            for (size_t a = 0; a < fb->views.size(); ++a) {
                if (e.aux != kAuxAllAttachments && a != e.aux) continue;
                if (const void* im = view_img(fb->views[a])) out->emplace_back(im, e.pos);
            }
        } else if (e.flags & kEvView) {
            if (const void* im = view_img(e.res)) out->emplace_back(im, e.pos);
        } else {
            const Res* r = find(e.res);
            if (r && r->k == Res::K::Image) out->emplace_back(e.res, e.pos);
        }
    }
}

void Tracker::forget(const void* key) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = map_.find(key);
        if (it != map_.end()) {
            Res* r = it->second;
            map_.erase(it);
            last_key_ = nullptr;
            if (r->k == Res::K::Image) --res_img_;
            if (r->k == Res::K::Memory) --res_mem_;
            if (r->tracked() && r->listed == frame_ + 1) {
                r->dead = true;  // on the work list: evaluated and freed at the close
            } else {
                retire(r);
                free_res(r);
            }
        }
    }
    std::lock_guard<std::mutex> lk(fif_mu_);
    fif_->fence.erase(key);
    fif_->tl.erase(key);
    fif_->cand.erase(key);
}

// ---- apply -------------------------------------------------------------------------------------------------------------------
Tracker::Submit::Submit(Tracker* t, uint64_t tid) : t_(t), lk_(t->mu_, std::defer_lock) {
    const uint64_t t0 = t_->now_();
    lk_.lock();
    t1_ = t_->now_();
    t_->lock_wait_max_ns_ = std::max(t_->lock_wait_max_ns_, t1_ - t0);
    FrameReport& f = t_->acc_->r;
    ++f.submits;
    if (tid != t_->present_tid_) ++f.submits_off;
}

Tracker::Submit::~Submit() {
    if (t_) t_->acc_->dep_ns += t_->now_() - t1_;
}

Tracker::Submit Tracker::submit(uint64_t tid, const void* queue) {
    Submit s(this, tid);
    cur_queue_ = queue;  // under mu (the Submit holds it)
    return s;
}

void Tracker::Submit::cb(DepLog* log, uint8_t afr, const Forced* forced) {
    FrameReport& f = t_->acc_->r;
    ++f.cbs;
    if (!log) {
        ++f.cb_unknown;
        ++t_->useq_;
        return;
    }
    t_->apply(*log, afr, forced);
}

void Tracker::apply(DepLog& log, uint8_t afr, const Forced* forced) {
    FrameAcc& A = *acc_;
    FrameReport& f = A.r;
    const uint32_t base = static_cast<uint32_t>(f.work);
    bool xsrc_render = false;
    last_src_img_ = nullptr;
    const uint64_t unresolved0 = f.unresolved;
    for (uint32_t i = 0; i < log.n; ++i) apply_event(log.ev[i], base, xsrc_render);
    if (f.unresolved != unresolved0 || log.dropped) ++useq_;
    if (log.bindless_binds) ++bseq_;
    f.work += log.work;
    f.draws += log.draws, f.dispatches += log.dispatches, f.uav_cmds += log.uav_cmds, f.bda_cmds += log.bda_cmds;
    f.bindless_binds += log.bindless_binds, f.push_reads += log.push_reads, f.push_tmpl += log.push_tmpl;
    f.queries += log.queries, f.timestamps += log.timestamps, f.query_copies += log.query_copies;
    switch (cb_class(log.has_render, log.xfer_cmds, log.work, log.n)) {
        case CbClass::Empty: ++f.cb_empty; break;
        case CbClass::Xfer: ++f.cb_xfer; break;
        case CbClass::Render: ++f.cb_render; break;
        case CbClass::Mixed: ++f.cb_mixed; break;
    }
    // Render work Stage 2a forces onto both devices (critique item 4): the definition of AFR_STATS cbs_both (afr_logic.h route_cb
    // `both`), so the two agree under exec=owner; a transfer-only command buffer with kCbBoth is not render work. Why bits: the breakdown.
    // Under results tracking P4 decides at submit (submit-time reasons included); its decision is what AFR_STATS cbs_both and
    // AFR_RESULTS both_* count, so the recon takes it as given.
    const bool both = forced ? forced->both : (afr & afr::kCbBoth) && (afr & afr::kCbRender);
    if (both) {
        const uint8_t why = forced ? forced->why : log.why;
        ++f.cb_both;
        if (why & kWhyQuery) ++f.both_query;
        if (why & kWhyTimestamp) ++f.both_ts;
        if (why & kWhyEvent) ++f.both_event;
        if (why & kWhyReadback) ++f.both_readback;
        if (why & kWhyOtherForce) ++f.both_other;
        if (why & kWhyBufWrite) ++f.both_bufw;
    }
    if (afr & afr::kCbBIncomplete) ++f.cb_incomplete;
    if (log.applied > 0) {
        ++f.cb_resubmit;
    } else {
        // Record-time cost, charged once per recording. A recording without a sample takes the running mean.
        if (log.samples) sum_cmd_ns_ += log.sampled_ns, sum_cmd_samples_ += log.samples;
        if (log.hook_samples) sum_hook_ns_ += log.hook_sampled_ns, sum_hook_samples_ += log.hook_samples;
        auto est = [](uint64_t count, uint64_t ns, uint64_t samples, uint64_t sum_ns, uint64_t sum_samples) -> uint64_t {
            if (samples) return count * ns / samples;
            return sum_samples ? count * sum_ns / sum_samples : 0;
        };
        A.mirror_rec_ns += est(log.cmds, log.sampled_ns, log.samples, sum_cmd_ns_, sum_cmd_samples_);
        A.dep_rec_ns += log.own_ns + est(log.hooks, log.hook_sampled_ns, log.hook_samples, sum_hook_ns_, sum_hook_samples_);
        f.rec_cmds += log.cmds;
        f.dropped_ev += log.dropped;
    }
    ++log.applied;
}

void Tracker::apply_event(const DepEv& e, uint32_t base, bool& xsrc_render) {
    // A legacy render pass instance names its framebuffer, not its attachments: one event per attachment.
    if ((e.flags & kEvFb) && e.aux == kAuxAllAttachments && (e.kind == Ev::RpLoad || e.kind == Ev::RpStore)) {
        Res* fb = find(e.res);
        if (!fb || fb->k != Res::K::Fb) {
            ++acc_->r.unresolved;
            return;
        }
        const size_t n = fb->views.size();
        for (size_t i = 0; i < n; ++i) {
            DepEv x = e;
            x.aux = static_cast<uint16_t>(i);
            apply_one(x, base, xsrc_render);
        }
        return;
    }
    apply_one(e, base, xsrc_render);
}

// Ruling 56 (afr_depsync_proof.h): one image event as the proof sees it. `whole`: every mip, layer and aspect of the image, and
// for an area or a region the full extent of every mip in the range (a 3D image's copy region is never whole: z is not recorded).
void Tracker::feed_proof(Res* img, const DepEv& e, Ev kind, Acc a, const Range& rr, bool area_ev, bool region_ev, bool full, bool init_undef,
                         uint32_t cur, uint32_t pos) {
    namespace pf = ::wdb::mirror::afr::dsync::proof;
    const ImageLayout& L = img->lay;
    const ImageDesc& d = img->img;
    pf::on_queue(img->proof, cur, cur_queue_);
    const bool ds_both = d.format >= 128 && d.format <= 130;  // D16_UNORM_S8_UINT, D24_UNORM_S8_UINT, D32_SFLOAT_S8_UINT
    const uint32_t aspect = rr.aspect;
    const bool aspects = !ds_both || (aspect & 6u) == 6u;
    bool whole = aspects && rr.base_mip == 0 && rr.mips == L.mips && rr.base_layer == 0 && rr.layers == L.layers && rr.mips > 0 && rr.layers > 0;
    if (kind == Ev::Barrier) {
        if (e.b & kBarLayouts) pf::on_barrier(img->proof, cur, old_layout_of(e.b), new_layout_of(e.b), whole, (e.aux & kBarQfot) != 0);
        else pf::on_final_layout(img->proof, cur, 0, false);  // a barrier whose layouts the recording did not give
        return;
    }
    if (area_ev && d.d > 1) whole = false;  // a 2D view of a 3D image: which depth slices it covers is not known
    if (area_ev && !init_undef)
        for (uint32_t m = rr.base_mip; whole && m < rr.base_mip + rr.mips; ++m) whole = area_full(e.a, d.w, d.h, m);
    switch (a) {
        case Acc::Read: pf::on_read(img->proof, cur, pos); break;
        case Acc::Discard: pf::on_discard(img->proof, cur, whole, init_undef, pos); break;
        case Acc::Write: {
            bool all = whole;
            if (all && !full) {
                if (region_ev) {
                    if (d.d > 1) all = false;
                    for (uint32_t m = rr.base_mip; all && m < rr.base_mip + rr.mips; ++m) all = area_full(e.b, d.w, d.h, m);
                } else if (!area_ev) {
                    all = false;  // a write that says neither full nor its region
                }
            }
            pf::on_write(img->proof, cur, all, pos);
            break;
        }
        default: break;
    }
}

void Tracker::apply_one(const DepEv& e, uint32_t base, bool& xsrc_render) {
    FrameReport& f = acc_->r;
    const uint32_t pos = base + e.pos;
    const bool xsrc = e.kind == Ev::Read && (e.flags & kEvXferSrc);
    if (xsrc) xsrc_render = false;
    Res* r = find(e.res);
    if (!r || r->dead) {
        ++f.unresolved;
        return;
    }

    // ---- buffers ----
    if (e.flags & kEvBuffer) {
        if (!opt_.buffers) return;
        Res* m = r->k == Res::K::Buffer && r->mem_key ? find(r->mem_key) : nullptr;
        if (!m || m->k != Res::K::Memory || m->dead) {
            ++f.unresolved;
            return;
        }
        const uint64_t off = e.a;
        uint64_t len = e.b == kWholeSize ? (r->size > off ? r->size - off : 0) : e.b;
        if (e.kind == Ev::Write && e.aux == kAuxTexels) {  // texels of the source image (vkCmdCopyImageToBuffer)
            const ImageDesc* sd = last_src_img_ ? &last_src_img_->img : nullptr;
            const uint64_t w = e.b & 0xffff, h = (e.b >> 16) & 0xffff, d = (e.b >> 32) & 0xffff, l = (e.b >> 48) & 0xffff;
            const uint64_t bw = sd ? std::max<uint32_t>(sd->block_w, 1) : 1, bh = sd ? std::max<uint32_t>(sd->block_h, 1) : 1;
            len = ((w + bw - 1) / bw) * ((h + bh - 1) / bh) * std::max<uint64_t>(d, 1) * std::max<uint64_t>(l, 1) * (sd ? sd->block_bytes : 4);
        }
        const uint64_t moff = r->bind_off + off;
        if (moff >= m->mem.size) return;
        len = std::min(len, m->mem.size - moff);
        const uint32_t cur = static_cast<uint32_t>(frame_ + 1);
        bool render = false, full = false, barrier = false;
        Acc a = Acc::Touch;
        switch (e.kind) {
            case Ev::Read: a = Acc::Read; break;
            case Ev::Write:
                a = Acc::Write;
                full = true;  // a buffer write covers its range; segments are split at its ends
                render = (e.flags & kEvRender) || ((e.flags & kEvDerived) && xsrc_render) || m->mem.host_read;
                if (m->mem.host_read) f.readback_bytes += len, ++f.readback_cmds;
                if (!render) f.w_repl += len;
                break;
            case Ev::Discard: a = Acc::Discard; break;
            case Ev::Barrier: barrier = true; break;
            default: return;
        }
        bool any = false;
        auto fn = [&](Seg& s) {
            if (xsrc && s.s.rw_frame != 0) xsrc_render = true;
            const uint8_t res = barrier ? apply_barrier(s.s, cur, e.aux, pos) : apply_access(s.s, cur, a, full, render, pos);
            if (res & kResWinPrev) ++f.win_prev;
            if (res & kResMemRepl) ++f.mem_repl;
            any = true;
        };
        if (e.flags & kEvOpenEnded) {
            ++f.open_reads;
            m->segs.touch_containing(moff, fn);
        } else {
            m->segs.touch(moff, len, fn);
        }
        if (any) list(m);
        return;
    }

    // ---- images ----
    Res* img = r;
    Range range;
    const bool area_ev = (e.flags & (kEvView | kEvFb)) != 0;
    if (e.flags & kEvFb) {
        Res* view = r->k == Res::K::Fb && e.aux < r->views.size() ? find(r->views[e.aux]) : nullptr;
        img = view && view->k == Res::K::View ? find(view->image) : nullptr;
        if (img) range = unpack_range(view->range);
    } else if (e.flags & kEvView) {
        img = r->k == Res::K::View ? find(r->image) : nullptr;
        if (img) range = unpack_range(r->range);
    } else {
        range = unpack_range(e.a);
    }
    if (!img || img->k != Res::K::Image || img->dead) {
        ++f.unresolved;
        return;
    }
    if (xsrc) last_src_img_ = img;
    if (img->img.swapchain) {
        // Ruling 43: a presentation image written. By a transfer (copy / blit / resolve: a Write right after its source's read):
        // the source is presented in this frame. By anything else (a render pass store, a draw): the read is not seen (a
        // full-screen draw sampling through a descriptor, vkd3d-proton 2.x / Proton 9.0): the image the frame's render writes
        // went to just before is the presented one, if nothing else is render-written after this up to the frame's close.
        const bool w = e.kind == Ev::Write || e.kind == Ev::RpStore;
        if (w && e.kind == Ev::Write && (e.flags & kEvDerived)) {
            if (last_src_img_ && !last_src_img_->img.swapchain && !last_src_img_->dead) last_src_img_->pres_copy = static_cast<uint32_t>(frame_ + 1);
            pres_tent_ = nullptr;  // a copy: the structural signal does not apply to this write
        } else if (w) {
            pres_tent_ = last_rw_;
        }
        return;
    }
    // A transfer's destination region (b = pack_area) covers the mip: decided here against the image (critique item 12a).
    const bool region_ev = !area_ev && e.kind == Ev::Write && e.b != 0;

    Ev kind = e.kind;
    bool render = false, full = (e.flags & kEvFull) != 0, discard_needs_area = area_ev;
    bool rp_final = false, rp_final_known = false;  // ruling 56: a legacy render pass leaves the attachment in its finalLayout
    uint32_t rp_final_layout = 0;
    uint32_t att_layers_n = UINT32_MAX, att_base = 0, att_aspect = 0;  // the layers / aspects an attachment event covers (of the view)
    if ((kind == Ev::Read || kind == Ev::Discard || kind == Ev::Write) && (e.flags & kEvView) && (e.b & kAttInfo))
        att_base = att_base_layer(e.b), att_layers_n = att_layers(e.b), att_aspect = att_aspects(e.b);
    if (kind == Ev::RpLoad || kind == Ev::RpStore) {
        Res* rp = find(reinterpret_cast<const void*>(static_cast<uintptr_t>(e.b)));
        if (!rp || rp->k != Res::K::Rp || e.aux >= rp->att.size()) {
            ++f.unresolved;
            return;
        }
        const uint8_t af = rp->att[e.aux];
        // The layers the instance renders: the multiview views from view 0, else the framebuffer's layers (imageless: not known).
        const uint32_t vmask = e.aux < rp->view_masks.size() ? rp->view_masks[e.aux] : 0;
        if (vmask) att_layers_n = mask_low_run(vmask);
        else if ((e.flags & kEvFb) && r->fb_layers) att_layers_n = r->fb_layers;
        if (kind == Ev::RpStore) {
            rp_final = true;
            rp_final_known = e.aux < rp->final_layouts.size();
            rp_final_layout = rp_final_known ? rp->final_layouts[e.aux] : 0;
            if (af & kRpUnused) {  // no subpass used it: no store, only the layout transition
                ::wdb::mirror::afr::dsync::proof::on_final_layout(img->proof, static_cast<uint32_t>(frame_ + 1), rp_final_layout, rp_final_known);
                return;
            }
        }
        if (kind == Ev::RpLoad) {
            if (af & kRpInitUndef) kind = Ev::Discard, discard_needs_area = false;  // the whole subresource becomes undefined
            else kind = (af & kRpLoad) ? Ev::Read : Ev::Discard;
        } else if (af & kRpResolve) {
            kind = Ev::Write, full = true, render = true;
        } else if (af & kRpStore) {
            kind = Ev::Write, render = true;
        } else {
            kind = Ev::Discard;  // storeOp DONT_CARE / NONE over the full area: nothing of it survives the scope
        }
    }
    Acc a = Acc::Touch;
    bool barrier = false;
    switch (kind) {
        case Ev::Read: a = Acc::Read; break;
        case Ev::Write:
            a = Acc::Write;
            render = render || (e.flags & kEvRender) || ((e.flags & kEvDerived) && xsrc_render);
            break;
        case Ev::Discard: a = Acc::Discard; break;
        case Ev::Barrier: barrier = true; break;
        default: return;
    }

    const uint32_t cur = static_cast<uint32_t>(frame_ + 1);
    const ImageLayout& L = img->lay;
    Range rr = resolve_range(range, L.mips, L.layers);
    // A discard or write of some layers of the view only (layerCount, viewMask, framebuffer layers, a clear rectangle's layers):
    // narrowed to them. A read keeps the whole view (more layers read is the conservative side).
    if (a != Acc::Read && att_layers_n != UINT32_MAX) rr = narrow_layers(rr, att_base, att_layers_n);
    if (att_aspect) rr.aspect &= att_aspect;  // one aspect of a combined depth / stencil view attached or cleared
    // A render area over a 3D image (a 2D view of some of its depth slices): the depth it covers is not known.
    const bool vol_area = area_ev && img->img.d > 1;
    feed_proof(img, e, kind, a, rr, area_ev, region_ev, full, !discard_needs_area && area_ev, cur, pos);
    if (rp_final) ::wdb::mirror::afr::dsync::proof::on_final_layout(img->proof, cur, rp_final_layout, rp_final_known);
    bool any = false;
    for (uint32_t m = rr.base_mip; m < rr.base_mip + rr.mips; ++m) {
        const bool all_layers = rr.base_layer == 0 && rr.layers == L.layers;
        const bool area_ok = !area_ev || area_full(e.a, img->img.w, img->img.h, m);
        const uint32_t l0 = L.per_mip ? 0 : rr.base_layer, l1 = L.per_mip ? 1 : rr.base_layer + rr.layers;
        for (uint32_t l = l0; l < l1; ++l) {
            if (L.per_mip && rr.layers == 0) break;
            const uint32_t idx = L.unit(m, l);
            UnitState& u = img->units[idx];
            const bool unit_whole = !L.per_mip || all_layers;
            if (a == Acc::Discard && (!unit_whole || vol_area || (discard_needs_area && !area_ok))) continue;  // a partial discard changes nothing
            const bool unit_full = (full && !vol_area) || (area_ev && a == Acc::Write && area_ok && !vol_area) ||
                                   (region_ev && area_full(e.b, img->img.w, img->img.h, m));
            if (xsrc && u.rw_frame != 0) xsrc_render = true;
            const uint8_t res = barrier ? apply_barrier(u, cur, e.aux, pos)
                                        : apply_access(u, cur, a, unit_full && unit_whole, render, pos);
            if (res & kResWinPrev) ++f.win_prev;
            if (res & kResMemRepl) ++f.mem_repl;
            if (a == Acc::Write && !render) f.w_repl += img->ub[idx];
            any = true;
        }
    }
    if (any && (a == Acc::Write || a == Acc::Discard)) ++img->wseq;
    if (any && a == Acc::Write && render) last_rw_ = img, pres_tent_ = nullptr;  // ruling 43: anything render-written after the
                                                                                  // presentation image cancels the structural signal
    if (any) list(img);
}

// ---- close -------------------------------------------------------------------------------------------------------------------
namespace {
void offer_res(FrameReport& f, const ResLine& l) {
    if (l.bytes == 0) return;
    uint32_t i = f.n_res;
    if (i == FrameReport::kMaxRes) {
        if (f.res[i - 1].bytes >= l.bytes) return;
        --i;
    } else {
        ++f.n_res;
    }
    while (i > 0 && f.res[i - 1].bytes < l.bytes) f.res[i] = f.res[i - 1], --i;
    f.res[i] = l;
}
}  // namespace

void Tracker::close_frame(FrameReport* out) {
    FrameAcc& A = *acc_;
    FrameReport& f = A.r;
    const uint32_t cur = static_cast<uint32_t>(frame_ + 1);
    const uint32_t W = static_cast<uint32_t>(f.work);
    if (pres_tent_ && !pres_tent_->dead) pres_tent_->pres_last = cur;  // ruling 43, structural signal
    pres_tent_ = nullptr;
    last_rw_ = nullptr;
    for (Res* r : work_) {
        // Destroyed and only carried (no event this frame): it cannot have been read in this frame, so it is not evaluated.
        if (r->dead && r->ev_frame != cur) continue;
        const bool is_img = r->k == Res::K::Image;
        const size_t kind = is_img ? 0 : 1;
        uint64_t bb[static_cast<size_t>(Bucket::kCount)] = {};
        uint8_t res_wq[static_cast<size_t>(Bucket::kCount)] = {}, res_rq[static_cast<size_t>(Bucket::kCount)], res_age[static_cast<size_t>(Bucket::kCount)];
        std::memset(res_rq, 0xff, sizeof res_rq);
        std::memset(res_age, 0xff, sizeof res_age);
        bool wrote = false;
        auto unit = [&](UnitState& u, uint64_t bytes) {
            const Bucket b = bucket_of(u, cur);
            const size_t bi = static_cast<size_t>(b);
            if (b != Bucket::None) {
                f.e[bi][kind] += bytes;
                bb[bi] += bytes;
            }
            if (observed(b)) {
                const uint8_t rb = read_bin(u, W);
                ++f.e_units;
                f.e_wq[u.t_rwq] += bytes;
                f.e_rq[rb] += bytes;
                if (u.t_rwq == 3 && (rb == 0 || rb == kQUnknown)) f.e_late_early += bytes;
                if (u.t_rwq == 3) A.min_tail = std::min(A.min_tail, rb == kQUnknown ? 0u : u.t_ord);
                res_wq[bi] = std::max(res_wq[bi], u.t_rwq);
                res_rq[bi] = std::min(res_rq[bi], rb);
                res_age[bi] = 1;
            } else if (b == Bucket::Uav) {
                f.p_wq[u.t_rwq] += bytes;
                res_wq[bi] = std::max(res_wq[bi], u.t_rwq);
            } else if (b == Bucket::Unk) {
                f.p_wq[u.rw_q] += bytes;
                res_wq[bi] = std::max(res_wq[bi], u.rw_q);
            } else if (b == Bucket::OldOdd || b == Bucket::OldEven) {
                res_wq[bi] = std::max(res_wq[bi], u.t_rwq);
                res_rq[bi] = std::min(res_rq[bi], read_bin(u, W));
                res_age[bi] = static_cast<uint8_t>(std::min<uint16_t>(std::min<uint16_t>(res_age[bi], u.t_age), 255));
            }
            if (u.rw_frame == cur) {
                if (u.rw_ord != kOrdLate) u.rw_q = quarter(u.rw_ord, W);
                f.w_render += bytes;
                wrote = true;
            }
        };
        if (is_img) {
            for (size_t i = 0; i < r->units.size(); ++i) unit(r->units[i], r->ub[i]);
        } else {
            for (Seg& s : r->segs.segs()) unit(s.s, s.len);
            r->segs.close(cur);
        }
        // Run statistics of the resource (frames per bucket).
        ResCounts& c = r->c;
        auto has = [&](Bucket b) { return bb[static_cast<size_t>(b)] > 0; };
        if (has(Bucket::Read)) ++c.e_read;
        if (has(Bucket::Rmw)) ++c.e_rmw;
        if (has(Bucket::Uav)) ++c.e_uav;
        if (has(Bucket::Over)) ++c.e_over;
        if (has(Bucket::Unk)) ++c.e_unk;
        if (has(Bucket::OldOdd)) ++c.old_odd;
        if (has(Bucket::OldEven)) ++c.old_even;
        const uint64_t obs = bb[static_cast<size_t>(Bucket::Read)] + bb[static_cast<size_t>(Bucket::Rmw)];
        // Edge bytes rank the table: observed + possible, and reads of render data the other device wrote under pattern ab
        // (old_odd: long-lived caches, DECISIONS item 16).
        r->edge_bytes += obs + bb[static_cast<size_t>(Bucket::Uav)] + bb[static_cast<size_t>(Bucket::Unk)] + bb[static_cast<size_t>(Bucket::OldOdd)];
        if (obs > 0) {
            const size_t ob = has(Bucket::Read) ? static_cast<size_t>(Bucket::Read) : static_cast<size_t>(Bucket::Rmw);
            uint8_t wq = res_wq[ob], rq = res_rq[ob];
            if (has(Bucket::Read) && has(Bucket::Rmw)) {
                wq = std::max(wq, res_wq[static_cast<size_t>(Bucket::Rmw)]);
                rq = std::min(rq, res_rq[static_cast<size_t>(Bucket::Rmw)]);
            }
            ++r->wq[wq];
            ++r->rq[rq <= kQUnknown ? rq : 0];
        }
        if (wrote) {
            ++c.frames_w;
            if (r->pres_copy == cur || r->pres_last == cur) ++c.frames_pres;
            if (r->first_w == kNone) r->first_w = static_cast<int64_t>(frame_);
            r->last_w = static_cast<int64_t>(frame_);
        }
        if (opt_.level >= 2) {
            for (Bucket b : {Bucket::Read, Bucket::Rmw, Bucket::Uav, Bucket::Unk, Bucket::OldOdd}) {
                const size_t bi = static_cast<size_t>(b);
                if (!bb[bi]) continue;
                ResLine l;
                l.id = r->id, l.bytes = bb[bi], l.img = is_img, l.bucket = b;
                l.wq = res_wq[bi];
                l.rq = res_rq[bi] == 0xff ? 0xff : res_rq[bi];
                l.age = b == Bucket::OldOdd ? res_age[bi] : 1;
                std::memcpy(l.name, r->name, sizeof l.name);
                offer_res(f, l);
            }
        }
        if (wrote && !r->dead) {
            r->listed = cur + 1;
            next_work_.push_back(r);
        }
    }
    for (Res* r : work_) {
        if (r->dead) {
            retire(r);
            free_res(r);
        }
    }
    work_.swap(next_work_);
    next_work_.clear();
    f.tail_pm = A.min_tail != UINT32_MAX && W > 0 ? static_cast<int64_t>((static_cast<uint64_t>(W) - std::min(A.min_tail, W)) * 1000 / W) : kNone;
    f.old_odd = f.e[static_cast<size_t>(Bucket::OldOdd)][0] + f.e[static_cast<size_t>(Bucket::OldOdd)][1];
    f.old_even = f.e[static_cast<size_t>(Bucket::OldEven)][0] + f.e[static_cast<size_t>(Bucket::OldEven)][1];
    *out = f;
}

void Tracker::present_fend(uint64_t tid) {
    std::lock_guard<std::mutex> lk(fif_mu_);
    const uint64_t fr = frame_pub_.load(std::memory_order_relaxed);
    // As present() below: the present thread's last submit before this present ("pre").
    fif_->post_pending = false;
    fif_->post_sigs.clear();
    if (fif_->presented && tid == fif_->present_tid)
        for (const SigNote& g : fif_->last_sigs) fe_note(g, true, fr);
    fif_->last_sigs.clear();
    fif_->present_tid = tid;
    fif_->presented = true;
    fif_->after_present = true;
    // frame_ is not used on this path (no reports); frame_pub_ is the frame-end detection's clock
    frame_pub_.store(fr + 1, std::memory_order_relaxed);
}

bool Tracker::present(uint64_t tid, FrameReport* out) {
    int64_t fif = kNone, fif_block = kNone;
    {
        std::lock_guard<std::mutex> lk(fif_mu_);
        const uint64_t fr = frame_pub_.load(std::memory_order_relaxed);
        if (fif_->completed != kNone) fif = static_cast<int64_t>(fr) - fif_->completed;
        fif_block = fif_->frame_block;
        fif_->frame_block = kNone;
        // Frame-end detection: the present thread's last submit before this present ("pre"). When that submit was also the
        // first after the previous present, its signals are not "post" as well.
        fif_->post_pending = false;
        fif_->post_sigs.clear();
        if (fif_->presented && tid == fif_->present_tid)
            for (const SigNote& g : fif_->last_sigs) fe_note(g, true, fr);
        fif_->last_sigs.clear();
        fif_->present_tid = tid;
        fif_->presented = true;
        fif_->after_present = true;
    }
    const uint64_t t0 = now_();
    std::lock_guard<std::mutex> lk(mu_);
    const uint64_t t1 = now_();
    lock_wait_max_ns_ = std::max(lock_wait_max_ns_, t1 - t0);
    present_tid_ = tid;
    FrameAcc& A = *acc_;
    FrameReport& f = A.r;
    f.frame = frame_;
    f.dt_us = (t1 - last_present_ns_) / 1000;
    last_present_ns_ = t1;
    f.fif = fif < 0 ? kNone : fif;
    f.fif_block = fif_block;
    f.mirror_rec_us = A.mirror_rec_ns / 1000;
    f.dep_rec_us = A.dep_rec_ns / 1000;
    f.submit_us = c_submit_ns_.exchange(0, std::memory_order_relaxed) / 1000;
    f.submit_b_us = c_submit_b_ns_.exchange(0, std::memory_order_relaxed) / 1000;
    f.present_us = c_present_ns_.exchange(0, std::memory_order_relaxed) / 1000;
    f.dep_us = A.dep_ns / 1000;
    close_frame(out);

    Run& R = *run_;
    ++R.frames;
    for (size_t b = 0; b < static_cast<size_t>(Bucket::kCount); ++b) R.e[b] += out->e[b][0] + out->e[b][1];
    R.win_prev += out->win_prev, R.mem_repl += out->mem_repl;
    R.cb_render += out->cb_render, R.cb_mixed += out->cb_mixed, R.cb_xfer += out->cb_xfer, R.cb_both += out->cb_both;
    R.both_query += out->both_query, R.both_ts += out->both_ts, R.both_event += out->both_event, R.both_readback += out->both_readback;
    R.both_other += out->both_other;
    R.both_bufw += out->both_bufw;
    R.dropped += out->dropped_ev, R.unresolved += out->unresolved;
    if (out->work == 0) {
        ++R.empty;
    } else {
        const uint64_t ri = static_cast<size_t>(Bucket::Read), rm = static_cast<size_t>(Bucket::Rmw);
        const uint64_t ua = static_cast<size_t>(Bucket::Uav), un = static_cast<size_t>(Bucket::Unk);
        R.obs.add(out->observed_bytes());
        R.pos.add(out->possible_bytes());
        R.obs_img.add(out->e[ri][0] + out->e[rm][0]);
        R.pos_img.add(out->e[ua][0] + out->e[un][0]);
        R.dt.add(out->dt_us);
        if (out->fif != kNone) R.fif.add(static_cast<uint64_t>(out->fif));
        R.layer.add(out->mirror_rec_us + out->submit_us + out->submit_b_us + out->present_us + out->dep_us);
        R.dep_cost.add(out->dep_rec_us + out->dep_us);
        R.dep.add(out->dep_us);
    }

    A = FrameAcc{};
    A.dep_ns = now_() - t1;  // this close is charged to the next frame's line (dep_us = its applies + this close)
    ++frame_;
    frame_pub_.store(frame_, std::memory_order_relaxed);
    if (opt_.period_s && t1 - period_start_ns_ >= static_cast<uint64_t>(opt_.period_s) * 1000000000ull) {
        period_start_ns_ = t1;
        return true;
    }
    return false;
}

TopRow Tracker::top_row(const Res* r) const {
    TopRow t;
    t.id = r->id;
    t.img = r->k == Res::K::Image;
    std::memcpy(t.name, r->name, sizeof t.name);
    if (t.img) {
        t.format = r->img.format, t.w = r->img.w, t.h = r->img.h, t.d = r->img.d, t.mips = r->img.mips, t.layers = r->img.layers;
        t.samples = r->img.samples, t.usage = r->img.usage, t.bytes = r->img.bytes;
    } else {
        t.bytes = r->mem.size;
    }
    t.cls = res_class(r->c);
    t.c = r->c;
    t.edge_bytes = r->edge_bytes;
    std::copy(std::begin(r->wq), std::end(r->wq), t.wq);
    std::copy(std::begin(r->rq), std::end(r->rq), t.rq);
    t.first_w = r->first_w, t.last_w = r->last_w;
    return t;
}

void Tracker::totals(const char* why, TotalReport* out, std::vector<TopRow>* top) {
    TotalReport& t = *out;
    t = TotalReport{};
    {
        std::lock_guard<std::mutex> fl(fif_mu_);  // both locks are leaves: fif_mu is never held with mu
        t.fif_block_n = fif_->block.count();
        if (t.fif_block_n) t.fif_block_p50 = static_cast<int64_t>(fif_->block.pct(50)), t.fif_block_max = static_cast<int64_t>(fif_->block.max());
    }
    std::lock_guard<std::mutex> lk(mu_);
    const Run& R = *run_;
    t.why = why;
    t.frames = R.frames, t.empty_frames = R.empty, t.res_img = res_img_, t.res_mem = res_mem_, t.log_bytes_hwm = log_bytes_hwm_;
    uint64_t mem = sizeof(Tracker) + sizeof(FrameAcc) + sizeof(Run) + sizeof(Fif);
    std::vector<TopRow> rows;
    for (const auto& kv : map_) {
        const Res* r = kv.second;
        mem += sizeof(Res) + r->units.capacity() * sizeof(UnitState) + r->ub.capacity() * 8 + r->segs.segs().capacity() * sizeof(Seg) +
               r->views.capacity() * sizeof(void*) + r->att.capacity();
        if (r->k == Res::K::Memory) t.segs += r->segs.segs().size(), t.seg_coarsened += r->segs.coarsened();
        if (top && r->tracked() && (r->edge_bytes > 0 || r->c.frames_w > 0)) rows.push_back(top_row(r));
    }
    t.mem_bytes = mem;
    for (size_t b = 0; b < static_cast<size_t>(Bucket::kCount); ++b) t.e[b] = R.e[b];
    t.win_prev = R.win_prev, t.mem_repl = R.mem_repl;
    t.obs_p50 = R.obs.pct(50), t.obs_p95 = R.obs.pct(95), t.obs_max = R.obs.max();
    t.pos_p50 = R.pos.pct(50), t.pos_p95 = R.pos.pct(95), t.pos_max = R.pos.max();
    t.obs_img_p95 = R.obs_img.pct(95), t.pos_img_p95 = R.pos_img.pct(95);
    t.dt_p50_us = R.dt.pct(50), t.dt_p95_us = R.dt.pct(95);
    if (R.fif.count()) t.fif_p50 = static_cast<int64_t>(R.fif.pct(50)), t.fif_max = static_cast<int64_t>(R.fif.max());
    t.layer_us_p50 = R.layer.pct(50), t.layer_us_p95 = R.layer.pct(95);
    t.dep_cost_us_p50 = R.dep_cost.pct(50), t.dep_cost_us_p95 = R.dep_cost.pct(95);
    t.dep_us_p50 = R.dep.pct(50), t.dep_us_p95 = R.dep.pct(95);
    t.lock_wait_us_max = lock_wait_max_ns_ / 1000;
    t.cb_render = R.cb_render, t.cb_mixed = R.cb_mixed, t.cb_xfer = R.cb_xfer, t.cb_both = R.cb_both;
    t.both_query = R.both_query, t.both_ts = R.both_ts, t.both_event = R.both_event, t.both_readback = R.both_readback;
    t.both_other = R.both_other;
    t.both_bufw = R.both_bufw;
    t.dropped_ev = R.dropped, t.unresolved = R.unresolved;
    if (top) {
        // Destroyed while on the frame's work list: not yet retired (that happens at the next close, which a device destroy never
        // reaches), still ranked.
        for (const Res* r : work_)
            if (r->dead && r->tracked() && r->edge_bytes > 0) {
                TopRow row = top_row(r);
                row.live = false;
                rows.push_back(row);
            }
        rows.insert(rows.end(), retired_.begin(), retired_.end());
        std::sort(rows.begin(), rows.end(), [](const TopRow& a, const TopRow& b) {
            if (a.edge_bytes != b.edge_bytes) return a.edge_bytes > b.edge_bytes;
            if (a.bytes != b.bytes) return a.bytes > b.bytes;
            return a.id < b.id;
        });
        if (rows.size() > opt_.top) rows.resize(opt_.top);
        for (size_t i = 0; i < rows.size(); ++i) rows[i].rank = i + 1;
        t.top_rows = rows.size();
        *top = std::move(rows);
    }
}

// ---- frames in flight --------------------------------------------------------------------------------------------------------
void Tracker::note_fence_signal(const void* fence) {
    if (!fence) return;
    std::lock_guard<std::mutex> lk(fif_mu_);
    fif_->fence[fence] = frame_pub_.load(std::memory_order_relaxed);
}

void Tracker::note_timeline_signal(const void* sem, uint64_t value) {
    if (!sem) return;
    std::lock_guard<std::mutex> lk(fif_mu_);
    Fif::Ring& r = fif_->tl[sem];
    r.v[r.head] = value;
    r.f[r.head] = frame_pub_.load(std::memory_order_relaxed);
    r.head = (r.head + 1) & 15;
    r.n = std::min<uint32_t>(r.n + 1, 16);
}

namespace {
void fif_sample(int64_t& completed, int64_t& frame_block, Log2Hist& block, uint64_t now_frame, uint64_t done_frame, bool blocked) {
    completed = std::max<int64_t>(completed, static_cast<int64_t>(done_frame));
    if (!blocked) return;
    const uint64_t s = now_frame >= done_frame ? now_frame - done_frame : 0;
    block.add(s);
    frame_block = std::max<int64_t>(frame_block, static_cast<int64_t>(s));
}
}  // namespace

void Tracker::on_fence_done(const void* fence, bool blocked) {
    std::lock_guard<std::mutex> lk(fif_mu_);
    auto it = fif_->fence.find(fence);
    if (it == fif_->fence.end()) return;
    fif_sample(fif_->completed, fif_->frame_block, fif_->block, frame_pub_.load(std::memory_order_relaxed), it->second, blocked);
}

void Tracker::on_timeline_reached(const void* sem, uint64_t value, bool blocked, uint64_t tid) {
    std::lock_guard<std::mutex> lk(fif_mu_);
    // Frame-end detection: who waits for it, with which values (tid 0: a counter read, not a wait).
    if (auto c = tid ? fif_->cand.find(sem) : fif_->cand.end(); c != fif_->cand.end()) {
        Fif::Cand& k = c->second;
        ++k.waits;
        uint32_t i = 0;
        while (i < k.nw && k.wtid[i] != tid) ++i;
        if (i == k.nw && k.nw < 4) k.wtid[k.nw++] = tid;
        if (i < k.nw) {
            if (value > k.wlast[i]) ++k.wseq[i];
            k.wlast[i] = value;
        }
    }
    auto it = fif_->tl.find(sem);
    if (it == fif_->tl.end()) return;
    const Fif::Ring& r = it->second;
    // Completed: the newest signal at or below the value. Waited for: the oldest signal at or above it (the submit the wait
    // depends on), else that newest one.
    bool have_done = false, have_wait = false;
    uint64_t done_v = 0, done_f = 0, wait_v = UINT64_MAX, wait_f = 0;
    for (uint32_t i = 0; i < r.n; ++i) {
        if (r.v[i] <= value && (!have_done || r.v[i] >= done_v)) done_v = r.v[i], done_f = r.f[i], have_done = true;
        if (r.v[i] >= value && (!have_wait || r.v[i] < wait_v)) wait_v = r.v[i], wait_f = r.f[i], have_wait = true;
    }
    if (!have_done) return;
    const uint64_t now = frame_pub_.load(std::memory_order_relaxed);
    fif_->completed = std::max<int64_t>(fif_->completed, static_cast<int64_t>(done_f));
    if (blocked) fif_sample(fif_->completed, fif_->frame_block, fif_->block, now, have_wait ? wait_f : done_f, true);
}

// Under fif_mu. `frame`: the 0-based frame the signal belongs to (the present it precedes or follows).
void Tracker::fe_note(const SigNote& g, bool pre, uint64_t frame) {
    Fif::Cand& k = fif_->cand[g.sem];
    if (k.run > 0 && k.pre == pre && g.value == k.last_v + 1 && frame == k.last_frame + 1) {
        ++k.run;
    } else if (!(k.run > 0 && k.pre == pre && frame == k.last_frame)) {
        k.run = 1;
    } else {
        k.run = 0;  // signalled twice in one frame: not a per-frame token
    }
    k.pre = pre;
    k.last_v = g.value;
    k.last_frame = frame;
    k.off = static_cast<int64_t>(g.value) - static_cast<int64_t>(frame);
}

void Tracker::note_submit_signals(uint64_t tid, const SigNote* sigs, uint32_t n) {
    std::lock_guard<std::mutex> lk(fif_mu_);
    const uint64_t fr = frame_pub_.load(std::memory_order_relaxed);
    for (uint32_t i = 0; i < n; ++i) {
        if (!sigs[i].sem) continue;
        Fif::Ring& r = fif_->tl[sigs[i].sem];
        r.v[r.head] = sigs[i].value;
        r.f[r.head] = fr;
        r.head = (r.head + 1) & 15;
        r.n = std::min<uint32_t>(r.n + 1, 16);
    }
    if (!fif_->presented || tid != fif_->present_tid) return;
    // The present thread: its first submit after a present carries the "post" signals of the frame that present ended.
    const bool first_after = fif_->after_present;
    fif_->after_present = false;
    if (fif_->post_pending) {  // a later submit: the first one after the present was not also the last before the next
        for (const SigNote& g : fif_->post_sigs) fe_note(g, false, fif_->post_frame);
        fif_->post_sigs.clear();
        fif_->post_pending = false;
    }
    fif_->last_sigs.clear();
    for (uint32_t i = 0; i < n; ++i) {
        if (!sigs[i].sem || !sigs[i].empty_batch) continue;
        if (first_after && fr > 0) fif_->post_sigs.push_back(sigs[i]);
        fif_->last_sigs.push_back(sigs[i]);
    }
    if (first_after && fr > 0) {
        fif_->post_frame = fr - 1;
        fif_->post_pending = !fif_->post_sigs.empty();
    }
}

bool Tracker::frame_end(FrameEnd* out) const {
    std::lock_guard<std::mutex> lk(fif_mu_);
    *out = FrameEnd{};
    const uint64_t fr = frame_pub_.load(std::memory_order_relaxed);
    const void* best = nullptr;
    const Fif::Cand* bk = nullptr;
    for (const auto& kv : fif_->cand) {
        const Fif::Cand& k = kv.second;
        // Still alive: its last signal belongs to the frame just closed (pre) or the one before it (post: not yet signalled).
        if (k.run < kFrameEndRun || k.last_frame + 2 < fr) continue;
        ++out->candidates;
        if (!bk || (k.pre && !bk->pre) || (k.pre == bk->pre && (k.run > bk->run || (k.run == bk->run && kv.first < best)))) best = kv.first, bk = &k;
    }
    if (!bk) return false;
    out->found = true;
    out->sem = best;
    out->pre = bk->pre;
    out->value_minus_frame = bk->off;
    out->run = bk->run;
    out->sig_tid = fif_->present_tid;
    out->waits = bk->waits;
    out->waiters = bk->nw;
    for (uint32_t i = 0; i < bk->nw; ++i)
        if (bk->wseq[i] > out->waits_seq) out->waits_seq = bk->wseq[i], out->waiter_tid = bk->wtid[i];
    return true;
}

bool Tracker::frame_end_changed(FrameEnd* out) {
    frame_end(out);
    std::lock_guard<std::mutex> lk(fif_mu_);
    FrameEnd& r = fif_->reported;
    if (out->found == r.found && out->sem == r.sem && out->pre == r.pre && out->value_minus_frame == r.value_minus_frame) return false;
    r = *out;
    return true;
}

void Tracker::add_costs(uint64_t submit_ns, uint64_t submit_b_ns, uint64_t present_ns) {
    if (submit_ns) c_submit_ns_.fetch_add(submit_ns, std::memory_order_relaxed);
    if (submit_b_ns) c_submit_b_ns_.fetch_add(submit_b_ns, std::memory_order_relaxed);
    if (present_ns) c_present_ns_.fetch_add(present_ns, std::memory_order_relaxed);
}

// ---- queries (tests, offered interfaces) -------------------------------------------------------------------------------------
uint64_t Tracker::frame() const {
    std::lock_guard<std::mutex> lk(mu_);
    return frame_;
}

bool Tracker::unit_state(const void* image, uint32_t unit, UnitState* out) const {
    std::lock_guard<std::mutex> lk(mu_);
    const Res* r = find(image);
    if (!r || r->k != Res::K::Image || unit >= r->units.size()) return false;
    *out = r->units[unit];
    return true;
}

bool Tracker::resource_class(const void* key, ResClass* out) const {
    std::lock_guard<std::mutex> lk(mu_);
    const Res* r = find(key);
    if (!r || !r->tracked()) return false;
    *out = res_class(r->c);
    return true;
}

bool Tracker::write_seqs(const void* image, uint64_t* wseq, uint64_t* useq, uint64_t* bseq) const {
    std::lock_guard<std::mutex> lk(mu_);
    const Res* r = find(image);
    if (!r || r->k != Res::K::Image || r->dead) return false;
    *wseq = r->wseq, *useq = useq_, *bseq = bseq_;
    return true;
}

bool Tracker::image_counts(const void* image, ResCounts* c, uint64_t* bytes) const {
    std::lock_guard<std::mutex> lk(mu_);
    const Res* r = find(image);
    if (!r || r->k != Res::K::Image) return false;
    *c = r->c;
    *bytes = r->img.bytes;
    return true;
}

bool Tracker::image_proof(const void* image, ::wdb::mirror::afr::dsync::proof::Out* out) const {
    std::lock_guard<std::mutex> lk(mu_);
    const Res* r = find(image);
    if (!r || r->k != Res::K::Image || r->img.swapchain) return false;
    *out = ::wdb::mirror::afr::dsync::proof::view(r->proof, static_cast<uint32_t>(frame_ + 1), useq_);
    return true;
}

uint64_t Tracker::bindless_submits() const {
    std::lock_guard<std::mutex> lk(mu_);
    return bseq_;
}

int64_t Tracker::frame_of_last_render_write(const void* image, uint32_t unit) const {
    std::lock_guard<std::mutex> lk(mu_);
    const Res* r = find(image);
    if (!r || r->k != Res::K::Image || unit >= r->units.size() || r->units[unit].rw_frame == 0) return kNone;
    return static_cast<int64_t>(r->units[unit].rw_frame) - 1;
}

}  // namespace wdb::mirror::dep
