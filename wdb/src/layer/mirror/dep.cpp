// Dependency recon (Stage 2b P5, WDB_AFR_REPORT): knobs, device lifetime, the process-wide registry of trackers, the object
// registry hooks, submit / present / wait hooks and the AFR_DEP* logging (dep.h). The record hooks are dep_record.cpp.
#include "layer/mirror/dep.h"

#include <unistd.h>
#include <vulkan/utility/vk_format_utils.h>
#if defined(__linux__)
#include <sys/syscall.h>
#elif defined(__APPLE__)
#include <pthread.h>
#endif

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <type_traits>
#include <string>
#include <vector>

#include "common/log.h"
#include "generated/enum_strings.h"
#include "generated/mirror_cmds.h"
#include "layer/mirror/afr.h"
#include "layer/mirror/afr_bufreg.h"
#include "layer/mirror/afr_depsync.h"
#include "layer/mirror/chain.h"
#include "layer/mirror/dep_report.h"
#include "layer/mirror/afr.h"
#include "layer/mirror/dep_track.h"
#include "layer/mirror/state.h"

namespace wdb::mirror {
namespace dep {
namespace {

// The thread id the log prefix prints (T<tid>), cached per thread: AFR_DEP_FEND names threads with it.
uint64_t this_tid() {
    static thread_local uint64_t t = [] {
#if defined(__linux__)
        return static_cast<uint64_t>(syscall(SYS_gettid));
#elif defined(__APPLE__)
        uint64_t x = 0;
        pthread_threadid_np(nullptr, &x);
        return x;
#else
        return uint64_t{1};
#endif
    }();
    return t;
}

// Process-wide registry of live trackers (critique item 5). release_wrapped reaches no device, so wrapped_dep_free asks every
// live tracker to forget the wrapper (one or two devices: a short list). device_destroying removes its tracker under the same
// mutex before freeing it. Lock order: g_reg_mu -> Tracker::mu (and fif_mu), never the reverse.
std::mutex g_reg_mu;
std::vector<Tracker*>& trackers() {
    static auto* v = new std::vector<Tracker*>();  // leaked: a wrapper may be released during process exit
    return *v;
}
std::atomic<uint64_t> g_next_id{0};
std::atomic<uint32_t> g_live{0};  // trackers alive: the hand-written hooks that would need a lookup return at once while 0

uint32_t dev_of(const MDev& md) { return md.data ? md.data->index : 0; }
Tracker* tracker_of(const MDev& md) { return md.dep; }
DepLog* log_of(CbState* st) { return st ? static_cast<DepLog*>(st->dep) : nullptr; }

void log_line(const char* s) { WDB_LOG_INFO("%s", s); }

void log_totals(uint32_t dev, Tracker& t, const char* why) {
    TotalReport tr;
    std::vector<TopRow> top;
    t.totals(why, &tr, &top);
    char buf[kLineCap];
    format_total(buf, sizeof buf, dev, tr);
    log_line(buf);
    for (const TopRow& r : top) {
        const char* fmt = r.img ? gen::enum_name_VkFormat(static_cast<int64_t>(r.format)) : nullptr;
        if (fmt && std::strncmp(fmt, "VK_FORMAT_", 10) == 0) fmt += 10;
        format_top(buf, sizeof buf, dev, why, r, fmt);
        log_line(buf);
    }
}

void mark(Wrapped* w) { wflags_or(w, kFlagDep); }

uint64_t pack_sub(const VkImageSubresourceRange& r) { return pack_range(r.baseMipLevel, r.levelCount, r.baseArrayLayer, r.layerCount, r.aspectMask); }

}  // namespace

// ---- knobs and lifetime --------------------------------------------------------------------------------------------------
Options options_from(const Config& cfg) {
    auto v = [&](const char* k) -> std::string { return cfg.is_set(k) ? cfg.get_string(k) : std::string(); };
    const std::string a = v("WDB_AFR_REPORT"), b = v("WDB_AFR_REPORT_TOP"), c = v("WDB_AFR_REPORT_PERIOD_S"), d = v("WDB_AFR_REPORT_BUFFERS");
    auto p = [](const std::string& s) { return s.empty() ? nullptr : s.c_str(); };
    std::vector<std::string> warn;
    Options o = parse_options(p(a), p(b), p(c), p(d), &warn);
    for (const std::string& w : warn) WDB_LOG_WARN("%s", w.c_str());
    return o;
}

void recon_mode_device(uint32_t dev_index, const Config& cfg) {
    guard_void("dep::recon_mode_device", [&] {
        if (!cfg.is_set("WDB_AFR_REPORT")) return;
        const std::string v = cfg.get_string("WDB_AFR_REPORT");
        if (v.empty() || v == "0") return;
        InitInfo i;
        i.dev = dev_index;
        i.on = false;
        i.reason = "mode";
        i.mode = "recon";
        char buf[kLineCap];
        format_init(buf, sizeof buf, i);
        log_line(buf);
    });
}

void device_created(MDev& md) {
    guard_void("dep::device_created", [&] {
        // P8 token site without the recon: the frame-end detection alone (no line, no registry, no command buffer logs).
        // Ruling 54: a recon turned on only by the default WDB_AFR_DEPSYNC=auto runs only where depsync has state (AFR on,
        // exec=owner, a transport: afr::dsync::device_created ran just before); elsewhere (exec=both, AFR off at creation, no
        // transport) the default costs nothing: no tracker, as with WDB_AFR_DEPSYNC=off.
        const bool recon = md.inst && md.inst->dep.on() && !(md.inst->dep_for_default_depsync && !afr::dsync::has_state(md));
        // P8 token site: the frame-end detection runs on its own tracker whenever the gate wants the token, with or without the
        // recon (ruling 54 turns the recon on by default; measured: the recon's own detection found no frame end on afr_deep
        // --token, fend=none, while the detection alone finds it: the gate reads this one, frame_end_of).
        if (afr::gate_wants_token(md)) md.fend = new (std::nothrow) Tracker(Options{}, &now_ns);
        if (!recon) return;
        InitInfo i;
        i.dev = dev_of(md);
        i.mode = md.afr ? "afr" : "mirror";
        i.b_exec = to_string(md.b_exec());
        i.opt = md.inst->dep;
        auto* t = new (std::nothrow) Tracker(md.inst->dep, &now_ns);
        if (t) {
            std::lock_guard<std::mutex> lk(g_reg_mu);
            trackers().push_back(t);
            g_live.fetch_add(1, std::memory_order_relaxed);
        }
        i.on = t != nullptr;
        i.reason = t ? "none" : "internal";
        md.dep = t;
        if (t && !md.inst->dep_for_default_depsync) afr::dsync::report_on(md);  // ruling 68 package L: WDB_AFR_REPORT was asked
        // Ruling 60: the report names the buffers written through storage descriptors (AFR_BUFW_BUF) when it was asked for; the
        // recon that only the default WDB_AFR_DEPSYNC=auto turned on does not pay for the registry.
        if (t && !md.inst->dep_for_default_depsync) afr::bufreg::enable();
        char buf[kLineCap];
        format_init(buf, sizeof buf, i);
        log_line(buf);
    });
}

void device_destroying(MDev& md) {
    guard_void("dep::device_destroying", [&] {
        Tracker* t = md.dep;
        if (!t) return;
        log_totals(dev_of(md), *t, "destroy");
        if (!md.inst->dep_for_default_depsync && g_bufreg.load(std::memory_order_relaxed)) afr::bufreg::log_report(md, md.inst->dep.top);  // ruling 60
        FrameEnd fe;
        t->frame_end(&fe);
        char buf[kLineCap];
        format_fend(buf, sizeof buf, dev_of(md), "destroy", fe);
        log_line(buf);
        {
            std::lock_guard<std::mutex> lk(g_reg_mu);
            auto& v = trackers();
            v.erase(std::remove(v.begin(), v.end(), t), v.end());
            g_live.fetch_sub(1, std::memory_order_relaxed);
        }
        md.dep = nullptr;
        delete t;  // logs outlive it with their command buffers and never reach it (they hold no tracker)
    });
}

// ---- command buffer logs -------------------------------------------------------------------------------------------------
void log_begin(MDev& md, CbState* st, bool secondary, bool render_pass_continue) {
    if (!md.dep || !st) return;
    guard_void("dep::log_begin", [&] {
        const uint64_t t0 = now_ns();
        DepLog* l = log_of(st);
        if (!l) {
            l = new (std::nothrow) DepLog;  // first recording of this command buffer; kept until it is freed
            if (!l) return;                 // unobserved: cb_unknown at submit
            st->dep = l;
        }
        l->begin(secondary, render_pass_continue);
        l->own_ns += now_ns() - t0;
    });
}

void log_end(CbState* st) {
    DepLog* l = log_of(st);
    if (!l) return;
    guard_void("dep::log_end", [&] {
        const uint64_t t0 = now_ns();
        if (l->cap != l->noted_cap) {
            l->noted_cap = l->cap;
            const auto* md = static_cast<const MDev*>(st->dev);
            if (md && md->dep) md->dep->note_log_bytes(l->bytes());
        }
        l->own_ns += now_ns() - t0;
    });
}

void note_push_template(VkCommandBuffer cb) {
    if (g_live.load(std::memory_order_relaxed) == 0) return;  // the recon is off: no command buffer lookup
    if (DepLog* l = log_of(cb_state(cb))) ++l->push_tmpl;     // the recording thread, like the generated hooks
}

void log_free(CbState* st) {
    if (!st || !st->dep) return;
    delete static_cast<DepLog*>(st->dep);
    st->dep = nullptr;
}

// ---- registry --------------------------------------------------------------------------------------------------------------
void on_memory(MDev& md, Wrapped* w, uint64_t id, uint64_t size, uint32_t type_index, bool host_read) {
    if (!md.dep || !w) return;
    guard_void("dep::on_memory", [&] {
        (void)id;  // the memory id of MIRROR_MEM lines exists for host-visible allocations only; the recon numbers every allocation
        md.dep->add_memory(w, g_next_id.fetch_add(1, std::memory_order_relaxed) + 1, MemDesc{size, type_index, host_read});
        mark(w);
    });
}

void on_image(MDev& md, Wrapped* w, const VkImageCreateInfo* ci) {
    if (!md.dep || !w || !ci) return;
    guard_void("dep::on_image", [&] {
        ImageDesc d;
        d.w = ci->extent.width, d.h = ci->extent.height, d.d = ci->extent.depth;
        d.mips = ci->mipLevels, d.layers = ci->arrayLayers, d.samples = static_cast<uint32_t>(ci->samples);
        d.format = static_cast<uint32_t>(ci->format), d.usage = ci->usage, d.flags = ci->flags;
        d.initial_layout = static_cast<uint32_t>(ci->initialLayout);
        if (const uint32_t bb = vkuFormatTexelBlockSize(ci->format)) {
            const VkExtent3D be = vkuFormatTexelBlockExtent(ci->format);
            d.block_bytes = bb, d.block_w = std::max<uint32_t>(be.width, 1), d.block_h = std::max<uint32_t>(be.height, 1);
        }
        // A's requirement size, here and never at bind (critique item 2). A disjoint (multi-planar) image cannot be asked this
        // way (VUID-vkGetImageMemoryRequirements-image-01588): its bytes stay 0 (documented; no game renders into one).
        if (!(ci->flags & VK_IMAGE_CREATE_DISJOINT_BIT) && (w->mask & kMaskA)) {
            VkMemoryRequirements q{};
            md.tab[0]->GetImageMemoryRequirements(md.dev[0], handle_from<VkImage>(w->real[0]), &q);
            d.bytes = q.size;
        }
        md.dep->add_image(w, g_next_id.fetch_add(1, std::memory_order_relaxed) + 1, d);
        mark(w);
    });
}

void on_buffer(MDev& md, Wrapped* w, VkDeviceSize size) {
    if (!md.dep || !w) return;
    guard_void("dep::on_buffer", [&] {
        md.dep->add_buffer(w, size);
        mark(w);
    });
}

void on_bind_buffer(MDev& md, const Wrapped* buf, const Wrapped* mem, VkDeviceSize off) {
    if (!md.dep || !buf || !mem) return;  // a bind without memory (swapchain bind info) is not a buffer bind
    guard_void("dep::on_bind_buffer", [&] { md.dep->bind_buffer(buf, mem, off); });
}

void on_swapchain_images(MDev& md, const VkImage* images, uint32_t n) {
    if (!md.dep || !images) return;
    guard_void("dep::on_swapchain_images", [&] {
        ImageDesc d;
        d.swapchain = true;  // excluded from every count: the handover, not a dependency
        for (uint32_t i = 0; i < n; ++i) {
            Wrapped* w = checked(images[i]);
            if (!w) continue;
            md.dep->add_image(w, g_next_id.fetch_add(1, std::memory_order_relaxed) + 1, d);
            mark(w);
        }
    });
}

void on_name(MDev& md, VkObjectType type, uint64_t handle, const char* name) {
    if (!md.dep || !handle || !name) return;
    if (type != VK_OBJECT_TYPE_IMAGE && type != VK_OBJECT_TYPE_BUFFER && type != VK_OBJECT_TYPE_DEVICE_MEMORY) return;
    guard_void("dep::on_name", [&] { md.dep->set_name(reinterpret_cast<const void*>(static_cast<uintptr_t>(handle)), name); });
}

// ---- submit, present, waits --------------------------------------------------------------------------------------------------
namespace {
// P4's forcing reasons (afr_results_logic.h kWhy*) as the recon's breakdown bits (dep_logic.h kWhy*).
Forced forced_of(uint32_t v) {
    Forced f;
    f.both = (v & kP4Both) != 0;
    const uint32_t w = v & ~kP4Both;
    if (w & (afr::kWhyQueryOther | afr::kWhyQueryProbation | afr::kWhyQueryCross)) f.why |= kWhyQuery;
    if (w & afr::kWhyTimestamp) f.why |= kWhyTimestamp;
    if (w & afr::kWhyEvent) f.why |= kWhyEvent;
    if (w & (afr::kWhyRbUnpaired | afr::kWhyRbShadow | afr::kWhyRbUnsized | afr::kWhyRbStorage | afr::kWhyRbGpuRead)) f.why |= kWhyReadback;
    if (w & (afr::kWhyRecFull | afr::kWhyRingFull | afr::kWhyOther | afr::kWhyQueueOverflow)) f.why |= kWhyOtherForce;
    if (w & afr::kWhyBufMask) f.why |= kWhyBufWrite;  // ruling 60
    return f;
}
}  // namespace

namespace {
// The submit's timeline signals to the frame-end detection (and frames in flight). nsig: the signal count, UINT32_MAX when the
// caller has not counted them.
void note_signals(Tracker& t, uint64_t tid, int kind, uint32_t n, const void* subs, uint32_t nsig) {
    if (nsig == UINT32_MAX) {
        nsig = 0;
        for (uint32_t b = 0; b < n; ++b)
            nsig += kind == 0 ? static_cast<const VkSubmitInfo*>(subs)[b].signalSemaphoreCount : static_cast<const VkSubmitInfo2*>(subs)[b].signalSemaphoreInfoCount;
    }
    // Every submit reaches the frame-end detection, one without timeline signals too: it is the present thread's latest
    // submit (or its first after a present) all the same.
    // Not from the submit's arena: the report must not change MIRROR_STATS arena_hwm (F15). A stack array, else a per-thread
    // vector (heap only while it grows).
    SigNote local[16];
    SigNote* sig = local;
    if (nsig > 16) {
        thread_local std::vector<SigNote> big;
        if (big.size() < nsig) big.resize(nsig);
        sig = big.data();
    }
    uint32_t k = 0;
    for (uint32_t b = 0; nsig && b < n; ++b) {
        if (kind == 0) {
            const VkSubmitInfo& si = static_cast<const VkSubmitInfo*>(subs)[b];
            const auto* tl = reinterpret_cast<const VkTimelineSemaphoreSubmitInfo*>(find_chain_node(si.pNext, VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO));
            for (uint32_t i = 0; si.pSignalSemaphores && i < si.signalSemaphoreCount; ++i) {
                Wrapped* w = checked(si.pSignalSemaphores[i]);
                if (!w || !(wflags(w) & kFlagTimeline) || !tl || !tl->pSignalSemaphoreValues || i >= tl->signalSemaphoreValueCount) continue;
                sig[k++] = SigNote{w, tl->pSignalSemaphoreValues[i], si.commandBufferCount == 0};
            }
        } else {
            const VkSubmitInfo2& si = static_cast<const VkSubmitInfo2*>(subs)[b];
            for (uint32_t i = 0; si.pSignalSemaphoreInfos && i < si.signalSemaphoreInfoCount; ++i) {
                Wrapped* w = checked(si.pSignalSemaphoreInfos[i].semaphore);
                if (!w || !(wflags(w) & kFlagTimeline)) continue;
                sig[k++] = SigNote{w, si.pSignalSemaphoreInfos[i].value, si.commandBufferInfoCount == 0};
            }
        }
    }
    t.note_submit_signals(tid, sig, k);
}
}  // namespace

void on_submit(MDev& md, int kind, uint32_t n, const void* subs, VkFence fence, const uint32_t* p4_both, const void* queue) {
    Tracker* t = tracker_of(md);
    if (md.fend)  // P8: the frame-end detection (alone, or beside the recon)
        guard_void("dep::on_submit", [&] { note_signals(*md.fend, this_tid(), kind, n, subs, UINT32_MAX); });
    if (!t) return;
    guard_void("dep::on_submit", [&] {
        const uint64_t tid = this_tid();
        uint32_t nsig = 0;
        uint32_t idx = 0;  // the command buffer's index in submit order (p4_both)
        {
            Tracker::Submit s = t->submit(tid, queue);
            for (uint32_t b = 0; b < n; ++b) {
                if (kind == 0) {
                    const VkSubmitInfo& si = static_cast<const VkSubmitInfo*>(subs)[b];
                    nsig += si.signalSemaphoreCount;
                    for (uint32_t i = 0; si.pCommandBuffers && i < si.commandBufferCount; ++i) {
                        CbState* st = cb_state(si.pCommandBuffers[i]);
                        const Forced fo = p4_both ? forced_of(p4_both[idx]) : Forced{};
                        ++idx;
                        s.cb(log_of(st), st ? st->afr : 0, p4_both ? &fo : nullptr);
                    }
                } else {
                    const VkSubmitInfo2& si = static_cast<const VkSubmitInfo2*>(subs)[b];
                    nsig += si.signalSemaphoreInfoCount;
                    for (uint32_t i = 0; si.pCommandBufferInfos && i < si.commandBufferInfoCount; ++i) {
                        CbState* st = cb_state(si.pCommandBufferInfos[i].commandBuffer);
                        const Forced fo = p4_both ? forced_of(p4_both[idx]) : Forced{};
                        ++idx;
                        s.cb(log_of(st), st ? st->afr : 0, p4_both ? &fo : nullptr);
                    }
                }
            }
        }  // Tracker::mu released: the signals below take fif_mu only
        if (fence) t->note_fence_signal(checked(fence));
        note_signals(*t, tid, kind, n, subs, nsig);
    });
}

void on_present(MDev& md) {
    Tracker* t = tracker_of(md);
    if (md.fend) guard_void("dep::on_present", [&] { md.fend->present_fend(this_tid()); });  // P8: the detection (alone or beside the recon)
    if (!t) return;
    guard_void("dep::on_present", [&] {
        const uint32_t dev = dev_of(md);
        FrameReport f;
        const bool periodic = t->present(this_tid(), &f);
        // Logged after the tracker's locks are released (critique item 12d).
        char buf[kLineCap];
        if (!md.inst->dep.quiet) {  // ruling 54: the default's recon writes no per-frame line
            format_frame(buf, sizeof buf, dev, f);
            log_line(buf);
            for (uint32_t i = 0; i < f.n_res; ++i) {
                format_res(buf, sizeof buf, dev, f.frame, f.res[i]);
                log_line(buf);
            }
        }
        if (periodic) log_totals(dev, *t, "periodic");
        FrameEnd fe;
        if (t->frame_end_changed(&fe)) {
            format_fend(buf, sizeof buf, dev, "change", fe);
            log_line(buf);
        }
    });
}

void on_fences_done(MDev& md, const VkFence* fences, uint32_t n, bool wait_all, bool blocked) {
    Tracker* t = tracker_of(md);
    if (!t || !fences || !(wait_all || n == 1)) return;
    guard_void("dep::on_fences_done", [&] {
        for (uint32_t i = 0; i < n; ++i)
            if (const Wrapped* w = checked(fences[i])) t->on_fence_done(w, blocked);
    });
}

void on_semaphores_reached(MDev& md, const VkSemaphoreWaitInfo* info, bool blocked) {
    if ((!md.dep && !md.fend) || !info || !info->pSemaphores || !info->pValues) return;
    if ((info->flags & VK_SEMAPHORE_WAIT_ANY_BIT) && info->semaphoreCount > 1) return;  // which one was reached is unknown
    guard_void("dep::on_semaphores_reached", [&] {
        const uint64_t tid = this_tid();
        for (Tracker* t : {md.dep, md.fend}) {  // P8: the detection learns its waiter here too
            if (!t) continue;
            for (uint32_t i = 0; i < info->semaphoreCount; ++i)
                if (const Wrapped* w = checked(info->pSemaphores[i])) t->on_timeline_reached(w, info->pValues[i], blocked, tid);
        }
    });
}

void on_counter_value(MDev& md, VkSemaphore sem, uint64_t value) {
    Tracker* t = tracker_of(md);
    if (!t) return;
    guard_void("dep::on_counter_value", [&] {
        if (const Wrapped* w = checked(sem)) t->on_timeline_reached(w, value, false, 0);
    });
}

void device_free(MDev& md) {
    delete md.fend;  // after the final AFR_GATE line, which reports the detection
    md.fend = nullptr;
}

bool frame_end_of(const MDev& md, FrameEnd* out) {
    const Tracker* t = md.fend ? md.fend : md.dep;  // the gate's detection first (device_created)
    if (!t) {
        *out = FrameEnd{};
        return false;
    }
    return t->frame_end(out);
}

uint64_t thread_id() { return this_tid(); }

CallClock::CallClock(const MDev& md, bool present) : t_(md.dep), present_(present) {
    if (t_) t0_ = now_ns();
}
CallClock::~CallClock() {
    if (!t_) return;
    const uint64_t total = now_ns() - t0_;
    const uint64_t drv = drv_[0] + drv_[1];
    const uint64_t own = total > drv ? total - drv : 0;
    if (present_) static_cast<Tracker*>(t_)->add_costs(0, 0, own);
    else static_cast<Tracker*>(t_)->add_costs(own, drv_[1], 0);
}

}  // namespace dep

// ---- release_wrapped hook and the post_create hooks (generated declarations, mirror_cmds.h) ------------------------------------
void wrapped_dep_free(Wrapped* w) {
    guard_void("wrapped_dep_free", [&] {
        {
            std::lock_guard<std::mutex> lk(dep::g_reg_mu);
            for (dep::Tracker* t : dep::trackers()) t->forget(w);
        }
        afr::dsync::forget(w);  // Stage 2b P6: a tracked image, its views and framebuffers, render passes
        afr::bufreg::forget(w);  // ruling 60: a registered storage buffer
        (void)__atomic_fetch_and(&w->flags, static_cast<uint8_t>(~kFlagDep), __ATOMIC_RELAXED);  // a reused slab slot starts clean
    });
}

void dep_on_create_image_view(VkDevice device, const VkImageViewCreateInfo* ci, const VkAllocationCallbacks*, VkImageView* out) {
    MDev* md = md_of_device(device);
    if (md && md->afr && md->afr->dsync && ci && out && *out)  // Stage 2b P6: views of tracked images
        guard_void("dsync::on_view", [&] { afr::dsync::on_view(*md, as_wrapped(*out), ci); });
    if (!md || !md->dep || !ci || !out || !*out) return;
    guard_void("dep_on_create_image_view", [&] {
        Wrapped* w = as_wrapped(*out);
        md->dep->add_view(w, checked(ci->image), dep::pack_sub(ci->subresourceRange));
        dep::mark(w);
    });
}

void dep_on_create_framebuffer(VkDevice device, const VkFramebufferCreateInfo* ci, const VkAllocationCallbacks*, VkFramebuffer* out) {
    MDev* md = md_of_device(device);
    if (md && md->afr && md->afr->dsync && ci && out && *out)  // Stage 2b P6: framebuffers holding a tracked image
        guard_void("dsync::on_framebuffer", [&] { afr::dsync::on_framebuffer(*md, as_wrapped(*out), ci); });
    if (!md || !md->dep || !ci || !out || !*out) return;
    guard_void("dep_on_create_framebuffer", [&] {
        Wrapped* w = as_wrapped(*out);
        const bool imageless = (ci->flags & VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT) != 0;
        const uint32_t n = imageless || !ci->pAttachments ? 0 : ci->attachmentCount;
        std::vector<const void*> views(n);
        for (uint32_t i = 0; i < n; ++i) views[i] = checked(ci->pAttachments[i]);
        md->dep->add_framebuffer(w, views.data(), n, ci->layers);
        dep::mark(w);
    });
}

namespace {
// kRp* per attachment of a render pass (v1 and v2 structures share the fields used here; dep_track.h rp_att_flags), the
// attachment's multiview mask (the union of the view masks of the subpasses that use it; 0 without multiview) and its final layout.
template <class Att, class Sub>
void rp_flags(MDev& md, Wrapped* w, const Att* att, uint32_t n, const Sub* subs, uint32_t nsub, std::vector<uint8_t>& f, bool v2, const void* ci_next) {
    f.assign(n, 0);
    std::vector<uint32_t> fl(n, 0), vm(n, 0);
    std::vector<bool> used(n, false);
    const VkRenderPassMultiviewCreateInfo* mv = nullptr;
    if constexpr (std::is_same_v<Sub, VkSubpassDescription>)
        mv = reinterpret_cast<const VkRenderPassMultiviewCreateInfo*>(find_chain_node(ci_next, VK_STRUCTURE_TYPE_RENDER_PASS_MULTIVIEW_CREATE_INFO));
    for (uint32_t s = 0; subs && s < nsub; ++s) {
        uint32_t mask = 0;
        if constexpr (std::is_same_v<Sub, VkSubpassDescription2>) mask = subs[s].viewMask;
        else if (mv && mv->pViewMasks && s < mv->subpassCount) mask = mv->pViewMasks[s];
        auto use = [&](const auto* refs, uint32_t k) {
            for (uint32_t c = 0; refs && c < k; ++c)
                if (refs[c].attachment < n) used[refs[c].attachment] = true, vm[refs[c].attachment] |= mask;
        };
        use(subs[s].pColorAttachments, subs[s].colorAttachmentCount);
        use(subs[s].pResolveAttachments, subs[s].colorAttachmentCount);
        use(subs[s].pInputAttachments, subs[s].inputAttachmentCount);
        use(subs[s].pDepthStencilAttachment, 1u);
        for (uint32_t c = 0; subs[s].pResolveAttachments && c < subs[s].colorAttachmentCount; ++c) {
            const uint32_t a = subs[s].pResolveAttachments[c].attachment;
            if (a < n) f[a] |= dep::kRpResolve;
        }
        if constexpr (std::is_same_v<Sub, VkSubpassDescription2>) {
            if (v2)
                if (const auto* dr = reinterpret_cast<const VkSubpassDescriptionDepthStencilResolve*>(
                        find_chain_node(subs[s].pNext, VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_DEPTH_STENCIL_RESOLVE));
                    dr && dr->pDepthStencilResolveAttachment && dr->pDepthStencilResolveAttachment->attachment < n) {
                    f[dr->pDepthStencilResolveAttachment->attachment] |= dep::kRpResolve;
                    use(dr->pDepthStencilResolveAttachment, 1u);
                }
        }
    }
    for (uint32_t i = 0; att && i < n; ++i) {
        dep::RpAttDesc d;
        d.format = static_cast<uint32_t>(att[i].format);
        d.load_op = static_cast<uint32_t>(att[i].loadOp);
        d.stencil_load_op = static_cast<uint32_t>(att[i].stencilLoadOp);
        d.store_op = static_cast<uint32_t>(att[i].storeOp);
        d.stencil_store_op = static_cast<uint32_t>(att[i].stencilStoreOp);
        d.initial_layout = static_cast<uint32_t>(att[i].initialLayout);
        if constexpr (std::is_same_v<Att, VkAttachmentDescription2>)
            if (const auto* sl = reinterpret_cast<const VkAttachmentDescriptionStencilLayout*>(
                    find_chain_node(att[i].pNext, VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_STENCIL_LAYOUT)))
                d.stencil_layout_given = true, d.stencil_initial_layout = static_cast<uint32_t>(sl->stencilInitialLayout);
        d.used = used[i] || !subs;
        f[i] = d.used ? static_cast<uint8_t>(dep::rp_att_flags(d) | (f[i] & dep::kRpResolve)) : dep::rp_att_flags(d);
        fl[i] = static_cast<uint32_t>(att[i].finalLayout);
    }
    md.dep->add_render_pass(w, f.data(), n, att ? fl.data() : nullptr, vm.data());
    dep::mark(w);
}
}  // namespace

// Stage 2b P6: every render pass's final layouts while the device has dependency transfers.
template <class Att>
void dsync_rp(MDev* md, VkRenderPass* out, const Att* att, uint32_t n) {
    if (!md || !md->afr || !md->afr->dsync || !out || !*out) return;
    guard_void("dsync::on_render_pass", [&] {
        std::vector<uint32_t> fl(n);
        for (uint32_t i = 0; att && i < n; ++i) fl[i] = static_cast<uint32_t>(att[i].finalLayout);
        afr::dsync::on_render_pass(*md, as_wrapped(*out), fl.data(), n);
    });
}

void dep_on_create_render_pass(VkDevice device, const VkRenderPassCreateInfo* ci, const VkAllocationCallbacks*, VkRenderPass* out) {
    MDev* md = md_of_device(device);
    if (ci) dsync_rp(md, out, ci->pAttachments, ci->attachmentCount);
    if (!md || !md->dep || !ci || !out || !*out) return;
    guard_void("dep_on_create_render_pass", [&] {
        std::vector<uint8_t> f;
        rp_flags(*md, as_wrapped(*out), ci->pAttachments, ci->attachmentCount, ci->pSubpasses, ci->subpassCount, f, false, ci->pNext);
    });
}

void dep_on_create_render_pass2(VkDevice device, const VkRenderPassCreateInfo2* ci, const VkAllocationCallbacks*, VkRenderPass* out) {
    MDev* md = md_of_device(device);
    if (ci) dsync_rp(md, out, ci->pAttachments, ci->attachmentCount);
    if (!md || !md->dep || !ci || !out || !*out) return;
    guard_void("dep_on_create_render_pass2", [&] {
        std::vector<uint8_t> f;
        rp_flags(*md, as_wrapped(*out), ci->pAttachments, ci->attachmentCount, ci->pSubpasses, ci->subpassCount, f, true, ci->pNext);
    });
}

void dep_on_create_render_pass2_khr(VkDevice device, const VkRenderPassCreateInfo2* ci, const VkAllocationCallbacks* a, VkRenderPass* out) {
    dep_on_create_render_pass2(device, ci, a, out);
}

}  // namespace wdb::mirror
