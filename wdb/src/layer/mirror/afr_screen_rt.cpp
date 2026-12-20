// AFR screen timing, the runtime half (afr_screen_rt.h; docs/AFR.md section 19).
//
// Objects: a fixed table of measured swapchains (kSlots). A slot is created at A's swapchain creation and freed at its
// destroy (after its helper is joined), never on the present path. The present path finds its slot by A's real handle
// with relaxed scans of the table, assigns the next id and pushes one record into the slot's SPSC ring: no lock, no
// allocation, never blocks. The helper thread pops in release order and waits for each id, bounded (kWaitStepNs per call,
// kWaitMaxNs per frame), so a stop request is seen within one step; it is created with every process-directed signal
// blocked (common/sigblock.h), takes no lock across the driver's wait, and has no catch-all (a forced unwind passes
// through: DECISIONS addendum 3, ruling 33).
#include "layer/mirror/afr_screen_rt.h"

#include <pthread.h>
#include <time.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <new>

#include "common/config.h"
#include "common/log.h"
#include "common/sigblock.h"
#include "layer/mirror/afr_screen.h"
#include "layer/mirror/chain.h"
#include "layer/mirror/state.h"

namespace wdb::mirror::screen_rt {
namespace {

namespace sc = wdb::mirror::afr::screen;

constexpr uint32_t kSlots = 16;
constexpr uint64_t kWaitStepNs = 20'000'000;   // one vkWaitForPresentKHR call
constexpr uint64_t kWaitMaxNs = 1'000'000'000;  // one frame, in all

struct Slot {
    std::atomic<uint64_t> key{0};  // A's real swapchain handle
    MDev* md = nullptr;
    VkDevice dev = VK_NULL_HANDLE;
    VkSwapchainKHR swap = VK_NULL_HANDLE;
    PFN_vkWaitForPresentKHR wait = nullptr;
    sc::SpscRing<256> ring;
    sc::Tracker tr;
    uint64_t next_id = 0;  // producer only (the present path)
    std::atomic<bool> stop{false}, dead{false};
    pthread_t th{};
    bool th_ok = false;
    const char* mode = "?";
    bool fallback = false;  // ruling 59: no present_wait on the device; screen time = release, no helper thread, no id chained
    std::mutex fb_mu;       // fallback: the tracker's writers (the present thread, and the application's thread once AFR is off; review F11)
};

std::atomic<Slot*> g_slot[kSlots];
std::mutex g_mu;  // creation / destruction of slots and the device list; never taken on the present path

struct DevOn {
    MDev* md = nullptr;
    bool on = false;
    bool fallback = false;  // ruling 59: measured with the release time (AFR_SCREEN_OFF ... fallback=release)
};
DevOn g_dev[8];

uint64_t h64(VkSwapchainKHR h) { return reinterpret_cast<uint64_t>(h); }

const char* mode_name(VkPresentModeKHR m) {
    switch (m) {
    case VK_PRESENT_MODE_IMMEDIATE_KHR: return "immediate";
    case VK_PRESENT_MODE_MAILBOX_KHR: return "mailbox";
    case VK_PRESENT_MODE_FIFO_KHR: return "fifo";
    case VK_PRESENT_MODE_FIFO_RELAXED_KHR: return "fifo_relaxed";
    default: return "other";
    }
}

// WDB_TEST_SCREEN_WAIT_US (TEST ONLY): one vkWaitForPresentKHR call's bound, default kWaitStepNs. A short step makes Mesa's
// misreported deadline (afr_screen.h lost_is_timeout) frequent under FIFO; the experiment of docs/AFR.md 19.
uint64_t wait_step_ns() {
    static const uint64_t ns = [] {
        const Config cfg = Config::from_process();
        if (!cfg.is_set("WDB_TEST_SCREEN_WAIT_US")) return kWaitStepNs;
        const unsigned long long us = std::strtoull(cfg.get_string("WDB_TEST_SCREEN_WAIT_US").c_str(), nullptr, 10);
        return us >= 100 && us <= 1'000'000 ? static_cast<uint64_t>(us) * 1000 : kWaitStepNs;
    }();
    return ns;
}

void nap_ns(uint64_t ns) {
    timespec ts{static_cast<time_t>(ns / 1'000'000'000), static_cast<long>(ns % 1'000'000'000)};
    nanosleep(&ts, nullptr);
}

void* helper_main(void* p) {
    Slot* s = static_cast<Slot*>(p);
    sc::Released r;
    uint32_t errors_in_a_row = 0;  // pacing study 14: wait errors since the last success or timeout
    for (;;) {
        if (!s->ring.pop(r)) {
            if (s->stop.load(std::memory_order_acquire)) break;
            nap_ns(500'000);
            continue;
        }
        if (r.failed || s->dead.load(std::memory_order_relaxed) || s->stop.load(std::memory_order_acquire)) {
            s->tr.on_missed(r);
            continue;
        }
        VkResult res = VK_TIMEOUT;
        const uint64_t step = wait_step_ns();
        for (uint64_t waited = 0; waited < kWaitMaxNs && !s->stop.load(std::memory_order_acquire); waited += step) {
            const uint64_t t0 = mono_ns();
            res = s->wait(s->dev, s->swap, r.id, step);
            // Mesa's X11 WSI before 26.2.6 reports a deadline passed after the GPU work as VK_ERROR_DEVICE_LOST (afr_screen.h)
            if (sc::lost_is_timeout(static_cast<int32_t>(res), mono_ns() - t0, step)) {
                s->tr.stats().wait_lost_timeouts.fetch_add(1, std::memory_order_relaxed);
                res = VK_TIMEOUT;
            }
            if (res != VK_TIMEOUT) break;
        }
        if (res == VK_SUCCESS || res == VK_SUBOPTIMAL_KHR) {
            errors_in_a_row = 0;
            const uint64_t t_scr = mono_ns();
            s->tr.on_screen(r, t_scr);
            if (log::enabled(log::Level::Debug)) {  // ruling 59: the candidate start times per frame
                char fl[384];
                if (sc::format_frame_line(fl, sizeof fl, s->md && s->md->data ? s->md->data->index : 0u, r, t_scr) > 0) WDB_LOG_DEBUG("%s", fl);
            }
        } else {
            s->tr.on_missed(r);
            sc::ScreenStats& st = s->tr.stats();
            if (res == VK_TIMEOUT) {
                st.wait_timeouts.fetch_add(1, std::memory_order_relaxed);
                errors_in_a_row = 0;
            } else {
                st.wait_errors.fetch_add(1, std::memory_order_relaxed);
                int32_t none = 0;
                st.wait_err.compare_exchange_strong(none, static_cast<int32_t>(res), std::memory_order_relaxed);
                if (sc::wait_error_retires(++errors_in_a_row)) {
                    st.wait_retired.fetch_add(1, std::memory_order_relaxed);
                    s->dead.store(true, std::memory_order_relaxed);
                }
            }
        }
    }
    while (s->ring.pop(r)) s->tr.on_missed(r);
    return nullptr;
}

DevOn* dev_entry(MDev* md) {
    for (DevOn& d : g_dev)
        if (d.md == md) return &d;
    return nullptr;
}

void write_line(Slot& s, const char* why) {
    char buf[1536];
    const int n = sc::format_line(buf, sizeof buf, why, s.md && s.md->data ? s.md->data->index : 0u,
                                  static_cast<unsigned long long>(s.key.load(std::memory_order_relaxed)),
                                  s.fallback ? sc::Source::Release : sc::Source::PresentWait, s.mode,
                                  s.tr.stats());
    if (n > 0) WDB_LOG_INFO("%s", buf);
}

// Under g_mu. `free_mem` false at device destroy: an abandoned afr present thread may still be inside A's present with
// this slot in its Edit, so the memory is left (once per swapchain alive at device destroy); at a swapchain's destroy the
// afr drain has run and no present of it can be in flight.
void stop_and_free(uint32_t i, const char* why, bool free_mem) {
    Slot* s = g_slot[i].load(std::memory_order_acquire);
    if (!s) return;
    s->stop.store(true, std::memory_order_release);
    s->dead.store(true, std::memory_order_relaxed);
    if (s->th_ok) pthread_join(s->th, nullptr);  // bounded: one wait step
    s->th_ok = false;
    write_line(*s, why);
    g_slot[i].store(nullptr, std::memory_order_release);
    if (free_mem) delete s;
}

Slot* find(uint64_t key) {
    for (auto& a : g_slot) {
        Slot* s = a.load(std::memory_order_acquire);
        if (s && s->key.load(std::memory_order_relaxed) == key) return s;
    }
    return nullptr;
}

}  // namespace

bool knob() {
    static const bool on = [] {
        const Config cfg = Config::from_process();
        const std::string v = cfg.is_set("WDB_AFR_SCREEN") ? cfg.get_string("WDB_AFR_SCREEN") : std::string();
        if (v.empty()) return false;
        if (std::optional<bool> b = sc::parse_knob(v)) return *b;
        WDB_LOG_WARN("afr: WDB_AFR_SCREEN='%s' is not 0|1; using 0", v.c_str());
        return false;
    }();
    return on;
}

void device_created(MDev& md, bool enabled, uint8_t off_reason) {
    if (!knob()) return;
    std::lock_guard<std::mutex> lk(g_mu);
    if (enabled) {
        for (DevOn& d : g_dev) {
            if (!d.md) {
                d.md = &md;
                d.on = true;
                break;
            }
        }
        WDB_LOG_INFO("AFR_SCREEN_INIT dev=D%u src=%s wait=%d", md.data ? md.data->index : 0u, sc::to_string(sc::Source::PresentWait),
                     md.tab[0] && md.tab[0]->WaitForPresentKHR ? 1 : 0);
    } else {
        // Ruling 59: a device without present_wait is still measured, with the layer's release as the screen time (src=release):
        // the judder figures then show what the layer itself does to the starts and the releases.
        const bool fb = static_cast<sc::Off>(off_reason) == sc::Off::NoExtension || static_cast<sc::Off>(off_reason) == sc::Off::NoFeature;
        if (fb) {
            for (DevOn& d : g_dev) {
                if (!d.md) {
                    d.md = &md;
                    d.fallback = true;
                    break;
                }
            }
        }
        WDB_LOG_INFO("AFR_SCREEN_OFF dev=D%u reason=%s fallback=%s", md.data ? md.data->index : 0u, sc::to_string(static_cast<sc::Off>(off_reason)),
                     fb ? "release" : "none");
    }
}

void device_destroying(MDev& md) {
    if (!knob()) return;
    std::lock_guard<std::mutex> lk(g_mu);
    for (uint32_t i = 0; i < kSlots; ++i) {
        Slot* s = g_slot[i].load(std::memory_order_acquire);
        if (s && s->md == &md) stop_and_free(i, "destroy", false);
    }
    if (DevOn* d = dev_entry(&md)) *d = DevOn{};
}

void swapchain_created(MDev& md, VkSwapchainKHR real_a, VkPresentModeKHR mode) {
    if (!knob() || !real_a) return;
    std::lock_guard<std::mutex> lk(g_mu);
    DevOn* d = dev_entry(&md);
    if (!d || (!d->fallback && (!d->on || !md.tab[0] || !md.tab[0]->WaitForPresentKHR))) return;
    uint32_t free_i = kSlots;
    for (uint32_t i = 0; i < kSlots; ++i)
        if (!g_slot[i].load(std::memory_order_relaxed)) {
            free_i = i;
            break;
        }
    if (free_i == kSlots) {
        WDB_LOG_WARN("AFR_SCREEN_OFF dev=D%u sc=0x%llx reason=slots_full", md.data ? md.data->index : 0u, static_cast<unsigned long long>(h64(real_a)));
        return;
    }
    Slot* s = new (std::nothrow) Slot();
    if (!s) return;
    s->md = &md;
    s->dev = md.dev[0];
    s->swap = real_a;
    s->wait = d->fallback ? nullptr : md.tab[0]->WaitForPresentKHR;
    s->mode = mode_name(mode);
    s->fallback = d->fallback;
    s->key.store(h64(real_a), std::memory_order_relaxed);
    if (s->fallback) {  // no helper: the present path records the release as the screen time (after_present)
        g_slot[free_i].store(s, std::memory_order_release);
        return;
    }
    {
        BlockAllSignals block;
        s->th_ok = pthread_create(&s->th, nullptr, &helper_main, s) == 0;
    }
    if (!s->th_ok) {
        WDB_LOG_WARN("AFR_SCREEN_OFF dev=D%u sc=0x%llx reason=thread", md.data ? md.data->index : 0u, static_cast<unsigned long long>(h64(real_a)));
        delete s;
        return;
    }
    g_slot[free_i].store(s, std::memory_order_release);
}

void swapchain_destroying(MDev& md, VkSwapchainKHR real_a) {
    if (!knob() || !real_a) return;
    std::lock_guard<std::mutex> lk(g_mu);
    for (uint32_t i = 0; i < kSlots; ++i) {
        Slot* s = g_slot[i].load(std::memory_order_acquire);
        if (s && s->md == &md && s->key.load(std::memory_order_relaxed) == h64(real_a)) stop_and_free(i, "destroy", true);
    }
}

const VkPresentInfoKHR* before_present(MDev&, const VkPresentInfoKHR* pi, Edit& e) {
    e.used = false;
    if (!knob() || !pi || !pi->pSwapchains || pi->swapchainCount == 0 || pi->swapchainCount > Edit::kMax) return pi;
    const bool app_ids = find_chain_node(pi->pNext, VK_STRUCTURE_TYPE_PRESENT_ID_KHR) || find_chain_node(pi->pNext, VK_STRUCTURE_TYPE_PRESENT_ID_2_KHR);
    bool any = false, chain = false;
    for (uint32_t k = 0; k < pi->swapchainCount; ++k) {
        Slot* s = find(h64(pi->pSwapchains[k]));
        e.slot[k] = nullptr;
        e.ids[k] = 0;
        if (!s || s->dead.load(std::memory_order_relaxed)) continue;
        if (s->fallback) {  // ruling 59: no id is chained (the driver has no present_id); the id only orders the records
            e.ids[k] = ++s->next_id;
            e.slot[k] = s;
            any = true;
            continue;
        }
        if (!sc::layer_owns_ids(true, app_ids)) {
            s->dead.store(true, std::memory_order_relaxed);  // the application's ids: this swapchain is never measured again
            continue;
        }
        e.ids[k] = ++s->next_id;
        e.slot[k] = s;
        any = chain = true;
    }
    e.n = pi->swapchainCount;
    if (!any) return pi;
    e.used = true;
    e.t_release = mono_ns();
    if (!chain) return pi;
    uint64_t* ids = e.ids;
    // A fallback swapchain beside a measured one gets id 0 in the chain (0 = no id for that swapchain, VK_KHR_present_id).
    for (uint32_t k = 0; k < pi->swapchainCount; ++k) e.chain_ids[k] = e.slot[k] && !static_cast<Slot*>(e.slot[k])->fallback ? ids[k] : 0;
    e.pid = VkPresentIdKHR{VK_STRUCTURE_TYPE_PRESENT_ID_KHR, pi->pNext, pi->swapchainCount, e.chain_ids};
    e.info = *pi;
    e.info.pNext = &e.pid;
    e.used = true;
    e.t_release = mono_ns();
    return &e.info;
}

// Review F12 (b): the start and first acquire are kept per swapchain (SwapchainExt), so two swapchains of one device do not mix.
namespace {
SwapchainExt* sc_times(const Wrapped* w) { return w && w->magic_type == wrap_magic<VkSwapchainKHR>() ? static_cast<SwapchainExt*>(w->ext) : nullptr; }
}  // namespace

void note_acquire(MDev&, const Wrapped* sc) {
    if (!knob()) return;
    if (SwapchainExt* e = sc_times(sc)) {
        uint64_t none = 0;
        e->scr_acq_ns.compare_exchange_strong(none, mono_ns(), std::memory_order_relaxed);
    }
}

void note_present_return(MDev&, const VkPresentInfoKHR* pi) {
    if (!knob() || !pi || !pi->pSwapchains) return;
    const uint64_t t = mono_ns();
    for (uint32_t k = 0; k < pi->swapchainCount; ++k)
        if (SwapchainExt* e = sc_times(checked(pi->pSwapchains[k]))) {
            e->scr_ret_ns.store(t, std::memory_order_relaxed);
            e->scr_acq_ns.store(0, std::memory_order_relaxed);
        }
}

void app_times(const MDev&, const VkPresentInfoKHR* pi, uint64_t* t_start, uint64_t* t_acq) {
    *t_start = *t_acq = 0;
    if (!knob() || !pi || !pi->pSwapchains || pi->swapchainCount == 0) return;
    if (const SwapchainExt* e = sc_times(checked(pi->pSwapchains[0]))) {  // the first swapchain of the call (the measured one)
        *t_start = e->scr_ret_ns.load(std::memory_order_relaxed);
        *t_acq = e->scr_acq_ns.load(std::memory_order_relaxed);
    }
}

void after_present(Edit& e, const VkPresentInfoKHR* used, VkResult res, uint64_t frame, uint8_t owner, uint64_t t_kick, uint64_t t_start,
                   uint64_t t_acq) {
    if (!e.used) return;
    for (uint32_t k = 0; k < e.n; ++k) {
        auto* s = static_cast<Slot*>(e.slot[k]);
        if (!s) continue;
        const VkResult rk = used && used->pResults ? used->pResults[k] : res;
        sc::Released r;
        r.id = e.ids[k];
        r.frame = frame;
        r.t_release = e.t_release;
        r.t_kick = t_kick;
        r.t_start = t_start;
        r.t_acq = t_acq;
        r.owner = owner;
        r.failed = static_cast<uint8_t>(rk < 0 ? 1 : 0);
        if (s->fallback) {  // ruling 59: the release is the screen time. Two present paths may call here at once while AFR turns off
            const std::lock_guard<std::mutex> lk(s->fb_mu);  // (the present thread drains queued records, new frames come from the app)
            s->tr.count_release(true);
            if (r.failed) s->tr.on_missed(r);
            else s->tr.on_screen(r, r.t_release);
            continue;
        }
        s->tr.count_release(s->ring.push(r));
    }
}

void log_stats(const MDev* md, const char* why) {
    if (!md || !knob()) return;
    std::unique_lock<std::mutex> lk(g_mu, std::try_to_lock);  // a destroy in progress: this period's line is skipped
    if (!lk.owns_lock()) return;
    for (auto& a : g_slot) {
        Slot* s = a.load(std::memory_order_acquire);
        if (s && s->md == md) write_line(*s, why);
    }
}

}  // namespace wdb::mirror::screen_rt
