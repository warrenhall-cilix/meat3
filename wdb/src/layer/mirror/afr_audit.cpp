// AFR Stage 2b P6, the dependency audit (afr_audit.h; docs/AFR.md section 18).
#include "layer/mirror/afr_audit.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <atomic>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "common/config.h"
#include "common/log.h"
#include "layer/mirror/afr.h"
#include "layer/mirror/afr_audit_logic.h"
#include "layer/mirror/afr_bufreg.h"
#include "layer/mirror/afr_dep_audit.h"
#include "layer/mirror/afr_dep_profile.h"
#include "layer/mirror/afr_depsync.h"
#include "layer/mirror/state.h"
#include "layer/mirror/syncstate.h"
#include "layer/mirror/xfer.h"

namespace wdb::mirror::afr::audit {

namespace {

unsigned long long u(uint64_t v) { return static_cast<unsigned long long>(v); }
uint32_t dev_no(const MDev& md) { return md.data ? md.data->index : 0; }

// One audited image.
struct Rec {
    MDev* md = nullptr;
    std::string sig, name;
    uint32_t ord = 0, line = 0;
    dep::Policy policy = dep::Policy::None;
    dep::When when = dep::When::Written;
    bool transfer = false;
    dep::ImageDesc desc;
    dep::CopyPlan plan;           // the channel's layout (the readback's regions)
    uint64_t pre_frame = UINT64_MAX;  // the audit frame the pre phase was read for
    dep::Eq pre = dep::Eq::Skip;
    dep::CmpResult pre_res;
    dep::AuditAgg agg;
    uint64_t handle = 0;
};

// Process-wide, keyed by the application's image wrapper. A leaf lock: no Vulkan call under it.
std::mutex g_mu;
std::unordered_map<const void*, Rec*> g_rec;

}  // namespace

struct Dev {
    uint32_t every = 0, delta = 0, ppm = 0, max_mb = 0, buf_mb = 0;
    // Ruling 60: written storage buffers compared at the post phase (AFR_AUDIT_STATS buffers_compared= buf_mismatch= buf_bytes=).
    std::atomic<uint64_t> bufs_compared{0}, buf_mismatch{0}, buf_bytes{0}, buf_fail{0};
    std::atomic<uint32_t> buf_no_src{0};  // written storage buffers left out for lacking TRANSFER_SRC (the most seen in one audit; review F7)
    bool scope_profile = false;
    std::atomic<uint64_t> admitted_bytes{0}, admitted{0}, refused_cap{0};
    // AFR_AUDIT_STATS.
    std::atomic<uint64_t> audits{0}, ok{0}, mismatch{0}, tolerated{0}, incomplete{0}, claim_broken{0}, images_compared{0}, readback_bytes{0};
    std::atomic<uint64_t> own_history{0};  // ruling 66: image results classed own_history
    std::atomic<uint64_t> audit_ns{0}, compare_ns{0}, max_delta_seen{0}, pre_runs{0};
    std::atomic<uint32_t> summaries{0};
    std::atomic<uint64_t> pre_ns_last{0};  // the pre phase's time, added to the audit frame's
};

namespace {

Dev* dev_of(const MDev& md) { return md.afr ? md.afr->audit : nullptr; }

void knob(const Config& cfg, const char* name, uint32_t* v) {
    const std::string s = cfg.get_string(name);
    if (s.empty()) return;
    if (!parse_u32(s, v)) WDB_LOG_WARN("afr: %s='%s' is not an unsigned number; using %u", name, s.c_str(), *v);
}

// Per present: the readback's sink and its accumulators (on the present thread's stack).
struct Pass {
    Dev* d = nullptr;
    Phase phase = Phase::None;
    uint64_t frame = 0;
    uint64_t compare_ns = 0, bytes = 0;
    uint32_t images = 0, compared = 0, mismatched = 0, claim_broken = 0, tolerated = 0, own_history = 0;
    bool any_mismatch = false, any_tolerated = false;
    std::vector<std::pair<const void*, const char*>> hits;  // ruling 63: images found different (post phase), for dsync::audit_differs
};

void sink(void* ctx, const dsync::AuditRead* items, uint32_t n) {
    Pass& ps = *static_cast<Pass*>(ctx);
    Dev& d = *ps.d;
    for (uint32_t i = 0; i < n; ++i) {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_rec.find(items[i].w);
        if (it == g_rec.end()) continue;
        Rec& r = *it->second;
        ++ps.images;
        const uint64_t t0 = mono_ns();
        const dep::CmpResult res = dep::compare_plan(items[i].bytes[0], items[i].bytes[1], r.plan, r.desc, d.delta);
        ps.compare_ns += mono_ns() - t0;
        ps.bytes += 2 * r.plan.bytes;
        ++ps.compared;
        const dep::Eq e = dep::eq_of(res, d.ppm);
        if (ps.phase == Phase::Pre) {
            r.pre_frame = ps.frame + 1;
            r.pre = e;
            r.pre_res = res;
            continue;
        }
        const dep::Eq pre = r.pre_frame == ps.frame ? r.pre : dep::Eq::Skip;
        const bool claimed_both = r.transfer && pre != dep::Eq::Skip;  // the transfer at the previous present made both current
        dep::AuditClass cls = dep::classify(r.policy, pre, e, claimed_both);
        if (items[i].own) {  // ruling 66: kept own on purpose: reported, never a mismatch, never promoted
            cls = dep::own_history(cls);
            if (cls == dep::AuditClass::OwnHistory) ++ps.own_history;
        }
        r.agg.add(cls);
        uint64_t mx = d.max_delta_seen.load(std::memory_order_relaxed);
        while (res.max_delta > mx && !d.max_delta_seen.compare_exchange_weak(mx, res.max_delta, std::memory_order_relaxed)) {
        }
        if (dep::is_mismatch(cls)) {
            ps.any_mismatch = true;
            ++ps.mismatched;
            ps.hits.emplace_back(items[i].w, dep::to_string(cls));
        }
        if (cls == dep::AuditClass::ClaimBroken) ++ps.claim_broken;
        if (cls == dep::AuditClass::Tolerated) ps.any_tolerated = true;
        dep::ResLine l;
        l.frame = ps.frame;
        l.img = r.handle;
        l.ord = r.ord;
        l.name = r.name;
        l.sig = r.sig;
        l.policy = r.policy;
        l.claim = claimed_both ? dep::kDevBoth : 0;
        l.pre = pre;
        l.post = e;
        l.cls = cls;
        l.res = (e == dep::Eq::Equal && pre != dep::Eq::Skip) ? r.pre_res : res;  // the phase that decided
        const std::string txt = dep::format_res(l);
        switch (res_level(cls)) {
            case Level::Error: WDB_LOG_ERROR("AFR_AUDIT_RES %s", txt.c_str()); break;
            case Level::Warn: WDB_LOG_WARN("AFR_AUDIT_RES %s", txt.c_str()); break;
            case Level::Info: WDB_LOG_INFO("AFR_AUDIT_RES %s", txt.c_str()); break;
            case Level::Debug: WDB_LOG_DEBUG("AFR_AUDIT_RES %s", txt.c_str()); break;
        }
    }
}

// Ruling 60: the post phase's buffers (afr_depsync.cpp audit_buffers -> here). Exact comparison, byte by byte.
struct BufPass {
    const bufreg::Pick* picks = nullptr;
    uint64_t frame = 0;
    uint32_t dev = 0, compared = 0, mismatched = 0;
    uint64_t bytes = 0;
};
void buf_sink(void* ctx, const dsync::BufRead* items, uint32_t n) {
    BufPass& bp = *static_cast<BufPass*>(ctx);
    for (uint32_t i = 0; i < n; ++i) {
        const bufreg::Pick& p = bp.picks[i];
        const uint8_t* a = items[i].bytes[0];
        const uint8_t* b = items[i].bytes[1];
        uint64_t diff = 0, first = UINT64_MAX;
        if (std::memcmp(a, b, items[i].size) != 0)
            for (uint64_t k = 0; k < items[i].size; ++k)
                if (a[k] != b[k]) {
                    ++diff;
                    if (first == UINT64_MAX) first = k;
                }
        ++bp.compared;
        bp.bytes += 2 * items[i].size;
        if (diff) {
            ++bp.mismatched;
            // The 16 bytes from the 4-byte word of the first difference on each device, and the 4-byte words that differ (out of the
            // buffer's words): enough to tell which field of a record differs.
            char ha[33] = {}, hb[33] = {};
            const uint64_t w0 = first & ~uint64_t{3};
            for (uint64_t k = 0; k < 16 && w0 + k < items[i].size; ++k) {
                std::snprintf(ha + 2 * k, 3, "%02x", a[w0 + k]);
                std::snprintf(hb + 2 * k, 3, "%02x", b[w0 + k]);
            }
            uint64_t words = 0;
            for (uint64_t k = 0; k + 4 <= items[i].size; k += 4) words += std::memcmp(a + k, b + k, 4) != 0;
            WDB_LOG_WARN("AFR_AUDIT_BUF dev=D%u frame=%llu id=%u buf=0x%llx size=%llu how=%s result=differ diff_bytes=%llu first_diff=%llu diff_words=%llu "
                         "a=%s b=%s", bp.dev, u(bp.frame), p.id, u(reinterpret_cast<uintptr_t>(p.w)), u(p.size), bufreg::to_string(p.how), u(diff), u(first),
                         u(words), ha, hb);
        } else {
            WDB_LOG_DEBUG("AFR_AUDIT_BUF dev=D%u frame=%llu id=%u buf=0x%llx size=%llu how=%s result=equal", bp.dev, u(bp.frame), p.id,
                          u(reinterpret_cast<uintptr_t>(p.w)), u(p.size), bufreg::to_string(p.how));
        }
    }
}

// AFR_AUDIT_SUMMARY and its AFR_PROFILE_SUGGEST, once per audited image: when it is released, or at device destroy (at most 256).
void summarise(Dev& d, const Rec& r) {
    if (!r.agg.audits || d.summaries.fetch_add(1, std::memory_order_relaxed) >= 256) return;
    WDB_LOG_INFO("AFR_AUDIT_SUMMARY %s", dep::format_summary(r.handle, r.name, r.sig, r.ord, r.policy, r.when, r.agg, r.plan.bytes).c_str());
    const std::string sg = dep::format_suggest(r.sig, r.ord, r.name, dep::suggest(r.policy, r.when, r.agg), r.agg);
    if (!sg.empty()) WDB_LOG_WARN("AFR_PROFILE_SUGGEST %s", sg.c_str());
}

}  // namespace

void parse_options(const Config& cfg, Options* o) {
    knob(cfg, "WDB_AFR_AUDIT", &o->audit_every);
    knob(cfg, "WDB_AFR_AUDIT_MAX_MB", &o->audit_max_mb);
    knob(cfg, "WDB_AFR_AUDIT_DELTA", &o->audit_delta);
    knob(cfg, "WDB_AFR_AUDIT_PPM", &o->audit_ppm);
    knob(cfg, "WDB_AFR_AUDIT_BUF_MB", &o->audit_buf_mb);  // ruling 60
    const std::string sc = cfg.get_string("WDB_AFR_AUDIT_SCOPE");
    if (sc == "profile") o->audit_scope_profile = true;
    else if (!sc.empty() && sc != "written") WDB_LOG_WARN("afr: WDB_AFR_AUDIT_SCOPE='%s' is not written|profile; using written", sc.c_str());
    if (o->audit_every == 1) WDB_LOG_WARN("afr: WDB_AFR_AUDIT=1 audits every frame: both devices render every frame (exec=both plus readback)");
}

void device_created(MDev& md) {
    AfrDev* a = md.afr;
    if (!a || !a->opt.audit_every) return;
    const bool on = a->dsync != nullptr;
    WDB_LOG_INFO("AFR_AUDIT_INIT dev=D%u state=%s every=%u scope=%s max_mb=%u delta=%u ppm=%u buf_mb=%u", dev_no(md), on ? "on" : "off", a->opt.audit_every,
                 a->opt.audit_scope_profile ? "profile" : "written", a->opt.audit_max_mb, a->opt.audit_delta, a->opt.audit_ppm, a->opt.audit_buf_mb);
    if (!on) return;  // AFR_DEP_INIT gave the reason (afr off, exec=both, no transport)
    auto* d = new Dev;
    d->every = a->opt.audit_every;
    d->delta = a->opt.audit_delta;
    d->ppm = a->opt.audit_ppm;
    d->max_mb = a->opt.audit_max_mb;
    d->scope_profile = a->opt.audit_scope_profile;
    d->buf_mb = a->opt.audit_buf_mb;
    if (d->buf_mb) bufreg::enable();  // ruling 60: the registry of buffers written through storage descriptors
    a->audit = d;
}

void device_destroying(MDev& md) {
    Dev* d = dev_of(md);
    if (!d) return;
    md.afr->audit_now.store(false, std::memory_order_release);
    std::vector<Rec*> mine;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        for (auto it = g_rec.begin(); it != g_rec.end();) {
            if (it->second->md == &md) {
                mine.push_back(it->second);
                it = g_rec.erase(it);
            } else {
                ++it;
            }
        }
    }
    std::stable_sort(mine.begin(), mine.end(), [](const Rec* x, const Rec* y) { return x->agg.rank() < y->agg.rank(); });
    for (Rec* r : mine) {
        summarise(*d, *r);
        delete r;
    }
    const uint64_t n = d->audits.load();
    WDB_LOG_INFO("AFR_AUDIT_STATS why=destroy every=%u audits=%llu ok=%llu mismatch=%llu tolerated=%llu incomplete=%llu skipped_busy=0 claim_broken=%llu "
                 "images_compared=%llu readback_bytes=%llu audit_us_avg=%llu compare_us_avg=%llu max_delta_seen=%llu bb_mismatch=0 images=%llu "
                 "images_bytes=%llu refused_cap=%llu buffers_compared=%llu buf_mismatch=%llu buf_bytes=%llu buf_fail=%llu buf_no_src=%u own_history=%llu",
                 d->every, u(n), u(d->ok.load()), u(d->mismatch.load()), u(d->tolerated.load()), u(d->incomplete.load()), u(d->claim_broken.load()),
                 u(d->images_compared.load()), u(d->readback_bytes.load()), u(n ? d->audit_ns.load() / n / 1000 : 0),
                 u(n ? d->compare_ns.load() / n / 1000 : 0), u(d->max_delta_seen.load()), u(d->admitted.load()), u(d->admitted_bytes.load()),
                 u(d->refused_cap.load()), u(d->bufs_compared.load()), u(d->buf_mismatch.load()), u(d->buf_bytes.load()), u(d->buf_fail.load()), d->buf_no_src.load(),
                 u(d->own_history.load()));
    md.afr->audit = nullptr;
    delete d;
}

bool wants(const MDev& md, const VkImageCreateInfo* ci, uint32_t matched_line) {
    const Dev* d = dev_of(md);
    if (!d || !ci) return false;
    if (!wants_image(ci->usage, static_cast<uint32_t>(ci->samples), d->scope_profile, matched_line)) return false;
    return d->admitted_bytes.load(std::memory_order_relaxed) < (uint64_t{d->max_mb} << 20);  // the exact check: image_registered
}

bool image_registered(MDev& md, Wrapped* w, const VkImageCreateInfo* ci, const ImageInfo& info, const xfer::Channel& ch) {
    Dev* d = dev_of(md);
    if (!d || !w || !ci) return false;
    if (!info.transfer && !wants_image(ci->usage, static_cast<uint32_t>(ci->samples), d->scope_profile, info.line)) return false;
    const uint64_t bytes = ch.layout.bytes;
    if (!info.transfer) {
        uint64_t used = d->admitted_bytes.load(std::memory_order_relaxed);
        do {
            if (!admit(used, bytes, d->max_mb)) {
                d->refused_cap.fetch_add(1, std::memory_order_relaxed);
                WDB_LOG_INFO("AFR_AUDIT_IMAGE dev=D%u state=cap sig=%s ord=%u bytes=%llu", dev_no(md), info.sig.c_str(), info.ord, u(bytes));
                return false;
            }
        } while (!d->admitted_bytes.compare_exchange_weak(used, used + bytes, std::memory_order_relaxed));
    }
    auto* r = new Rec;
    r->md = &md;
    r->sig = info.sig;
    r->ord = info.ord;
    r->line = info.line;
    r->policy = static_cast<dep::Policy>(info.policy);
    r->when = static_cast<dep::When>(info.when);
    r->transfer = info.transfer;
    r->handle = reinterpret_cast<uintptr_t>(w);
    r->desc.type = static_cast<uint32_t>(ci->imageType);
    r->desc.format = static_cast<uint32_t>(ci->format);
    r->desc.w = ci->extent.width;
    r->desc.h = ci->extent.height;
    r->desc.d = ci->extent.depth;
    r->desc.mips = ci->mipLevels;
    r->desc.layers = ci->arrayLayers;
    r->desc.samples = static_cast<uint32_t>(ci->samples);
    r->desc.usage = ci->usage;
    r->plan.regions.assign(ch.layout.regions, ch.layout.regions + ch.layout.nregions);
    r->plan.bytes = bytes;
    d->admitted.fetch_add(1, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_rec[w] = r;
    }
    WDB_LOG_INFO("AFR_AUDIT_IMAGE dev=D%u state=audited sig=%s ord=%u line=%u policy=%s bytes=%llu", dev_no(md), info.sig.c_str(), info.ord, info.line,
                 dep::to_string(r->policy), u(bytes));
    return true;
}

void forget(Wrapped* w) {
    Rec* r = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_rec.find(w);
        if (it == g_rec.end()) return;
        r = it->second;
        g_rec.erase(it);
    }
    if (Dev* d = dev_of(*r->md)) {
        summarise(*d, *r);  // the application released it before the device: its findings now
        if (!r->transfer) d->admitted_bytes.fetch_sub(std::min<uint64_t>(r->plan.bytes, d->admitted_bytes.load()), std::memory_order_relaxed);
    }
    delete r;
}

void note_name(MDev& md, VkObjectType type, uint64_t handle, const char* name) {
    if (!dev_of(md) || type != VK_OBJECT_TYPE_IMAGE || !handle || !name) return;
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = g_rec.find(reinterpret_cast<const void*>(static_cast<uintptr_t>(handle)));
    if (it != g_rec.end()) it->second->name = name;
}

void on_present(MDev& md, const QueueEntry& qe, uint64_t frame) {
    Dev* d = dev_of(md);
    if (!d) return;
    guard_void("audit::on_present", [&] {
        AfrDev& a = *md.afr;
        const Phase ph = phase_for(a.on(), a.audit_now.load(std::memory_order_acquire), frame, d->every);
        if (ph == Phase::None) return;
        const uint64_t t0 = mono_ns();
        Pass ps;
        ps.d = d;
        ps.phase = ph;
        ps.frame = frame;
        uint32_t skip_layout = 0, skip_cap = 0;
        VkResult r = VK_SUCCESS;
        const char* step = dsync::audit_readback(md, qe, &sink, &ps, &skip_layout, &skip_cap, &r);
        const uint64_t ns = mono_ns() - t0;
        if (ph == Phase::Pre) {
            d->pre_ns_last.store(step ? 0 : ns, std::memory_order_relaxed);
            d->pre_runs.fetch_add(1, std::memory_order_relaxed);
            if (step) WDB_LOG_WARN("AFR_AUDIT_FAIL dev=D%u frame=%llu phase=pre step=%s vk=%d", dev_no(md), u(frame + 1), step, static_cast<int>(r));
            else WDB_LOG_DEBUG("AFR_AUDIT_PRE dev=D%u frame=%llu images=%u bytes=%llu us=%llu", dev_no(md), u(frame + 1), ps.compared, u(ps.bytes), u(ns / 1000));
            d->compare_ns.fetch_add(ps.compare_ns, std::memory_order_relaxed);
            d->readback_bytes.fetch_add(ps.bytes, std::memory_order_relaxed);
            return;
        }
        // Ruling 63: an image a profile left out (policy=discard) that the audit found different is synchronised from now on.
        for (const auto& h : ps.hits) dsync::audit_differs(md, h.first, frame, h.second);
        // Ruling 60: the written storage buffers, after the audit frame ran on both devices (no pre phase: a buffer that differs
        // before the frame still differs after it, since both devices advance their own copy).
        BufPass bp;
        bp.frame = frame;
        bp.dev = dev_no(md);
        if (!step && d->buf_mb) {
            constexpr uint32_t kMaxBufs = 16;
            bufreg::Pick picks[kMaxBufs];
            uint32_t no_src = 0;
            const size_t nb = bufreg::pick(md, uint64_t{d->buf_mb} << 20, kMaxBufs, picks, &no_src);
            uint32_t prev = d->buf_no_src.load(std::memory_order_relaxed);
            while (no_src > prev && !d->buf_no_src.compare_exchange_weak(prev, no_src, std::memory_order_relaxed)) {
            }
            struct Unpick {  // the picked buffers' vkDestroyBuffer waits for this (review F7), on every way out
                const bufreg::Pick* p;
                size_t n;
                ~Unpick() { bufreg::unpick(p, n); }
            } unpick{picks, nb};
            if (nb) {
                const Wrapped* bw[kMaxBufs];
                uint64_t bs[kMaxBufs];
                for (size_t i = 0; i < nb; ++i) bw[i] = picks[i].w, bs[i] = picks[i].size;
                bp.picks = picks;
                VkResult br = VK_SUCCESS;
                if (const char* bstep = dsync::audit_buffers(md, qe, bw, bs, static_cast<uint32_t>(nb), &buf_sink, &bp, &br)) {
                    d->buf_fail.fetch_add(1, std::memory_order_relaxed);
                    WDB_LOG_WARN("AFR_AUDIT_FAIL dev=D%u frame=%llu phase=buffers step=%s vk=%d", dev_no(md), u(frame), bstep, static_cast<int>(br));
                }
                d->bufs_compared.fetch_add(bp.compared, std::memory_order_relaxed);
                d->buf_mismatch.fetch_add(bp.mismatched, std::memory_order_relaxed);
                d->buf_bytes.fetch_add(bp.bytes, std::memory_order_relaxed);
                if (bp.mismatched) {
                    ps.any_mismatch = true;
                    ps.mismatched += bp.mismatched;
                }
            }
        }
        const bool incomplete = step != nullptr;
        if (step) WDB_LOG_WARN("AFR_AUDIT_FAIL dev=D%u frame=%llu phase=post step=%s vk=%d", dev_no(md), u(frame), step, static_cast<int>(r));
        const dep::FrameResult fr = incomplete ? dep::FrameResult::Incomplete
                                    : ps.any_mismatch ? dep::FrameResult::Mismatch
                                    : ps.any_tolerated ? dep::FrameResult::Tolerated
                                                       : dep::FrameResult::Ok;
        d->audits.fetch_add(1, std::memory_order_relaxed);
        switch (fr) {
            case dep::FrameResult::Ok: d->ok.fetch_add(1, std::memory_order_relaxed); break;
            case dep::FrameResult::Mismatch: d->mismatch.fetch_add(1, std::memory_order_relaxed); break;
            case dep::FrameResult::Tolerated: d->tolerated.fetch_add(1, std::memory_order_relaxed); break;
            case dep::FrameResult::Incomplete: d->incomplete.fetch_add(1, std::memory_order_relaxed); break;
        }
        d->claim_broken.fetch_add(ps.claim_broken, std::memory_order_relaxed);
        d->own_history.fetch_add(ps.own_history, std::memory_order_relaxed);
        d->images_compared.fetch_add(ps.compared, std::memory_order_relaxed);
        d->readback_bytes.fetch_add(ps.bytes, std::memory_order_relaxed);
        d->compare_ns.fetch_add(ps.compare_ns, std::memory_order_relaxed);
        const uint64_t pre_ns = d->pre_ns_last.exchange(0, std::memory_order_relaxed);
        d->audit_ns.fetch_add(ns + pre_ns, std::memory_order_relaxed);
        const uint64_t pre_us = pre_ns / 1000;
        char line[512];
        std::snprintf(line, sizeof line,
                      "AFR_AUDIT frame=%llu result=%s images=%u compared=%u skipped=%u mismatched=%u claim_broken=%u backbuffer=skipped bb_diff_texels=0 "
                      "bb_texels=0 bb_max_delta=0 readback_bytes=%llu pre_us=%llu post_us=%llu compare_us=%llu dev=D%u buffers=%u buf_mismatched=%u buf_bytes=%llu "
                      "own_history=%u",
                      u(frame), dep::to_string(fr), ps.images + skip_layout + skip_cap, ps.compared, skip_layout + skip_cap, ps.mismatched, ps.claim_broken,
                      u(ps.bytes), u(pre_us), u(ns / 1000), u(ps.compare_ns / 1000), dev_no(md), bp.compared, bp.mismatched, u(bp.bytes), ps.own_history);
        if (ps.claim_broken) WDB_LOG_ERROR("%s", line);
        else if (fr == dep::FrameResult::Mismatch || fr == dep::FrameResult::Incomplete) WDB_LOG_WARN("%s", line);
        else WDB_LOG_INFO("%s", line);
    });
}

}  // namespace wdb::mirror::afr::audit
