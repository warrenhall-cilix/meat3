// Pair mode round 16 (M16-PACE.md): the layer side of pair_pace.h. WDB_PAIR_PACE=<pct> (0 / unset = off), WDB_PAIR_PACE_AT=present|
// release, WDB_PAIR_PACE_MAX_US, WDB_PAIR_PACE_GOV; the PAIR_PACE line (with every PAIR_STATS while pair mode alternates, knob on or off).
//
// Two hook points, one Pacer each (both always keep the statistics; only the one WDB_PAIR_PACE_AT names may hold):
//   present  pace_present(), from pair_QueuePresentKHR before the driver's call. The presenting thread is the application's queue
//            thread (vkd3d-proton: the direct queue's submission thread, which also submits the NEXT frame's work and the swapchain
//            signal: M16-PACE.md 1a): a hold there delays both.
//   release  pace_release(), from vkWaitSemaphores(KHR) after the driver's wait returned: the one-semaphore wait whose signal the
//            presenting queue submitted right after a present (RelLearn: learned, locked to one semaphore and one thread that waits on
//            nothing else; vkd3d-proton's swapchain wait thread). A hold there delays the application's next frame (M16-PACE.md 1b).
//
// Locks: none is held while sleeping. Each Pacer and the learner are guarded by a NON-BLOCKING flag (try once; on failure the event is
// counted `busy` and not paced); the hold happens after the flag is released. The PAIR_PACE printer (log_stats, under PDev::stat_mu,
// on the presenting thread or at vkDestroyDevice) only tries the flags too. The present glue takes SyncState::mu once when the
// presenting queue changes (to learn its index), never while holding anything of its own and never around the hold.
// Cost per present: two clock reads, two flag exchanges, no allocation (the PaceDev is made once at vkCreateDevice). Cost per
// successful vkWaitSemaphores while the release is not locked: one flag exchange and the learner's few comparisons (SigRec comes from
// cpu_edges, which takes SyncState::mu anyway); once locked, two relaxed loads on every other thread's wait.
#include "layer/pair/pair_pace.h"

#include <pthread.h>
#include <time.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <thread>

#include "common/log.h"
#include "layer/pair/pair_internal.h"

namespace wdb::pair {

struct PaceDev {
    pace::Config cfg;
    bool at_release = false;  // WDB_PAIR_PACE_AT=release
    pace::Pacer pres, rel;
    std::atomic<bool> pres_flag{false}, rel_flag{false}, learn_flag{false};
    pace::RelLearn learn;
    // the locked release (copies of the learner's, read without its flag by the waiters' fast path)
    std::atomic<uint64_t> rel_sem{0}, rel_tid{0};
    char rel_name[16] = {};
    // the presenting queue and its dense index (SyncState queues; UINT32_MAX unknown)
    std::atomic<uint64_t> pres_queue{0};
    std::atomic<uint32_t> pres_qi{UINT32_MAX};
    std::atomic<uint64_t> busy_pres{0}, busy_rel{0}, busy_print{0}, learn_calls{0};
    pace::Stats snap;  // the printer's copy (no allocation at print time)
};

namespace {

uint64_t mono_ns() {
#if defined(__linux__)
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
#else
    return clk::steady_ns();
#endif
}

void sleep_until_ns(uint64_t t) {
#if defined(__linux__)
    timespec ts;
    ts.tv_sec = static_cast<time_t>(t / 1000000000ull);
    ts.tv_nsec = static_cast<long>(t % 1000000000ull);
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr) == EINTR) {
    }
#else
    std::this_thread::sleep_until(std::chrono::steady_clock::time_point(std::chrono::nanoseconds(t)));
#endif
}

bool try_flag(std::atomic<bool>& f) {
    bool exp = false;
    return f.compare_exchange_strong(exp, true, std::memory_order_acquire);
}
void drop_flag(std::atomic<bool>& f) { f.store(false, std::memory_order_release); }

// forwarded() must follow every arrive(); its flag may meet the printer for a few microseconds: a few tries, then counted and dropped
// (the pacer then forwards the next event against the previous forwarded time: one interval misread, no hold made longer than its cap)
bool retake_flag(std::atomic<bool>& f) {
    for (int i = 0; i < 64; ++i) {
        if (try_flag(f)) return true;
        std::this_thread::yield();
    }
    return false;
}

// One event through a Pacer: arrive, hold outside the flag, forwarded.
void run_event(std::atomic<bool>& flag, pace::Pacer& p, uint8_t card, bool stats_ok, bool pace_ok, std::atomic<uint64_t>& busy) {
    if (!try_flag(flag)) {
        busy.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const uint64_t now = mono_ns();
    const pace::Decision d = p.arrive(now, card, stats_ok, pace_ok);
    drop_flag(flag);
    uint64_t t = now;
    if (d.hold) {
        sleep_until_ns(d.until);  // no layer lock held here
        t = mono_ns();
    }
    if (!retake_flag(flag)) {
        busy.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    p.forwarded(t);
    drop_flag(flag);
}

bool alternates(const PDev& pd) { return pd.paired && pattern_uses_both(pd.pattern); }

}  // namespace

void pace_init(PDev& pd, const PaceKnobs& k) {
    if (!alternates(pd)) {
        if (k.pct) WDB_LOG_WARN("PAIR_KNOB dev=D%u WDB_PAIR_PACE=%u is not used: pair mode does not alternate the cards here (pattern / state)", pd.index, k.pct);
        return;
    }
    auto* p = new PaceDev;
    p->cfg.pct = k.pct > 100 ? 100 : k.pct;
    p->cfg.max_ns = static_cast<uint64_t>(k.max_us) * 1000ull;
    p->cfg.gov = k.gov;
    p->at_release = k.at_release;
    p->pres.configure(p->cfg);
    p->rel.configure(p->cfg);
    pd.pace = p;
    WDB_LOG_INFO("PAIR_PACE dev=D%u why=init pct=%u at=%s max_us=%u gov=%d dry=%d: %s", pd.index, p->cfg.pct, p->at_release ? "release" : "present",
                 k.max_us, k.gov ? 1 : 0, pd.dry ? 1 : 0,
                 !p->cfg.pct ? "statistics only (the knob is off)"
                 : pd.dry   ? "statistics only (DRY: no hold)"
                 : p->at_release
                     ? "holds the return of the presenting queue's per-present signal wait (the application's next frame) to even spacing"
                     : "holds presents before the driver's call to even spacing (this thread also submits the next frame's work on its queue)");
    if (!k.gov && p->cfg.pct)
        WDB_LOG_WARN("PAIR_PACE dev=D%u WDB_PAIR_PACE_GOV=0: the governor is OFF: holds are made whatever they cost in frame rate (measurement only)", pd.index);
}

void pace_destroy(PDev& pd) {
    delete pd.pace;
    pd.pace = nullptr;
}

void pace_present(PDev& pd, VkQueue q, uint64_t frame, uint8_t owner) {
    PaceDev* p = pd.pace;
    if (!p) return;
    // the presenting queue's dense index, for the release learner (looked up when the queue changes; SyncState::mu briefly, no hold)
    const uint64_t qk = handle_key(q);
    if (p->pres_queue.load(std::memory_order_relaxed) != qk) {
        uint32_t qi = UINT32_MAX;
        {
            const auto lk = lock_counted(pd.sync.mu, pd.c.syn, pd.c.syn_cont);
            auto it = pd.sync.qmap.find(q);
            if (it != pd.sync.qmap.end()) qi = it->second->st.idx;
        }
        if (qi != UINT32_MAX) {
            p->pres_qi.store(qi, std::memory_order_relaxed);
            p->pres_queue.store(qk, std::memory_order_relaxed);
        }
    }
    // a lock on a release not seen for a while is dropped (a new swapchain)
    if (p->rel_sem.load(std::memory_order_relaxed) && try_flag(p->learn_flag)) {
        p->learn.on_present(frame);
        if (!p->learn.locked()) {
            p->rel_sem.store(0, std::memory_order_relaxed);
            p->rel_tid.store(0, std::memory_order_relaxed);
        }
        drop_flag(p->learn_flag);
    }
    const bool stats_ok = pd.on.load() && !pd.fatal.load();
    const bool pace_ok = stats_ok && !pd.dry && !p->at_release && p->cfg.pct > 0;
    run_event(p->pres_flag, p->pres, owner, stats_ok, pace_ok, p->busy_pres);
}

void pace_release(PDev& pd, const VkSemaphoreWaitInfo* wi, const SigRec* one) {
    PaceDev* p = pd.pace;
    if (!p || !wi) return;
    const uint64_t tid = thread_id();
    const bool single = wi->semaphoreCount == 1 && !(wi->flags & VK_SEMAPHORE_WAIT_ANY_BIT);
    const uint64_t sem = single ? handle_key(wi->pSemaphores[0]) : 0;
    const uint64_t lsem = p->rel_sem.load(std::memory_order_relaxed);
    if (lsem && tid != p->rel_tid.load(std::memory_order_relaxed)) return;  // the fast path of every other waiting thread
    pace::RelLearn::Seen s;
    s.tid = tid;
    s.sem = sem;
    s.value = single ? wi->pValues[0] : 0;
    s.rec = one != nullptr;
    s.on_present_q = one && one->q == p->pres_qi.load(std::memory_order_relaxed);
    s.sig_frame = one ? one->frame : 0;
    s.frame_now = pd.frame.load(std::memory_order_relaxed);
    s.presenter = pd.sync.presenter.load(std::memory_order_relaxed);
    if (!try_flag(p->learn_flag)) return;
    const bool was = p->learn.locked();
    const bool is_rel = p->learn.see(s);
    p->learn_calls.fetch_add(1, std::memory_order_relaxed);
    if (p->learn.locked() != was) {
        p->rel_sem.store(p->learn.sem(), std::memory_order_relaxed);
        p->rel_tid.store(p->learn.tid(), std::memory_order_relaxed);
        if (p->learn.locked()) pthread_getname_np(pthread_self(), p->rel_name, sizeof p->rel_name);
    }
    drop_flag(p->learn_flag);
    if (!is_rel || s.sig_frame == 0) return;
    // value v signalled right after present sig_frame - 1: its completion shows that frame's card (the owner)
    const uint8_t card = present_card(pd.pattern, s.sig_frame - 1, true);
    const bool stats_ok = pd.on.load() && !pd.fatal.load();
    const bool pace_ok = stats_ok && !pd.dry && p->at_release && p->cfg.pct > 0;
    run_event(p->rel_flag, p->rel, card, stats_ok, pace_ok, p->busy_rel);
}

namespace {

// One hook point's block of the PAIR_PACE line into buf (no allocation). Interval histograms: this line's interval; counters: totals.
int block(char* buf, size_t n, const char* pre, uint64_t period_ns, uint32_t pct_now, const pace::Stats& s) {
    auto us = [](uint64_t ns) { return static_cast<double>(ns) / 1000.0; };
    const auto& v = s.iv;
    return std::snprintf(
        buf, n,
        " %sp_us=%.0f %spct_now=%u %sn_a=%" PRIu64 " %sn_b=%" PRIu64 " %sarr_a_mean_us=%.0f %sarr_a_p95_us=%.0f %sarr_b_mean_us=%.0f %sarr_b_p95_us=%.0f"
        " %sfwd_a_mean_us=%.0f %sfwd_a_p95_us=%.0f %sfwd_b_mean_us=%.0f %sfwd_b_p95_us=%.0f %sevents=%" PRIu64 " %ssleeps=%" PRIu64 " %ssleep_us=%.0f"
        " %scapped=%" PRIu64 " %slate=%" PRIu64 " %ssmall=%" PRIu64 " %swarm=%" PRIu64 " %sunstable=%" PRIu64 " %sslow=%" PRIu64 " %sprobe=%" PRIu64
        " %snoalt=%" PRIu64 " %sresets=%" PRIu64 " %sgov_checks=%" PRIu64 " %sgov_down=%" PRIu64 " %sgov_up=%" PRIu64 " %sgov_thin=%" PRIu64
        " %sgov_probe_us=%.0f %sgov_paced_us=%.0f",
        pre, us(period_ns), pre, pct_now, pre, v.arr[0].n, pre, v.arr[1].n, pre, us(v.arr[0].mean_ns()), pre, us(v.arr[0].pct_ns(950)), pre,
        us(v.arr[1].mean_ns()), pre, us(v.arr[1].pct_ns(950)), pre, us(v.fwd[0].mean_ns()), pre, us(v.fwd[0].pct_ns(950)), pre, us(v.fwd[1].mean_ns()),
        pre, us(v.fwd[1].pct_ns(950)), pre, s.events, pre, s.sleeps, pre, us(s.sleep_ns), pre, s.capped, pre, s.late, pre, s.small, pre, s.warm, pre,
        s.unstable, pre, s.slow, pre, s.probe, pre, s.noalt, pre, s.resets, pre, s.gov_checks, pre, s.gov_down, pre, s.gov_up, pre, s.gov_thin, pre,
        us(s.gov_probe_ns), pre, us(s.gov_paced_ns));
}

}  // namespace

void pace_log(PDev& pd, const char* why) {
    PaceDev* p = pd.pace;
    if (!p) return;
    char line[4096];
    int k = std::snprintf(line, sizeof line, "PAIR_PACE dev=D%u why=%s pct=%u at=%s max_us=%" PRIu64 " gov=%d dry=%d frames=%" PRIu64, pd.index, why,
                          p->cfg.pct, p->at_release ? "release" : "present", p->cfg.max_ns / 1000, p->cfg.gov ? 1 : 0, pd.dry ? 1 : 0,
                          pd.frame.load(std::memory_order_relaxed));
    auto add = [&](const char* pre, std::atomic<bool>& flag, pace::Pacer& pc) {
        if (k < 0 || static_cast<size_t>(k) >= sizeof line) return;
        if (!try_flag(flag)) {
            p->busy_print.fetch_add(1, std::memory_order_relaxed);
            k += std::snprintf(line + k, sizeof line - static_cast<size_t>(k), " %sbusy=1", pre);
            return;
        }
        p->snap = pc.stats();
        const uint64_t period = pc.period_ns();
        const uint32_t pct_now = pc.pct_now();
        pc.clear_interval();
        drop_flag(flag);
        k += block(line + k, sizeof line - static_cast<size_t>(k), pre, period, pct_now, p->snap);
    };
    add("", p->pres_flag, p->pres);
    uint64_t locks = 0, unlocks = 0;
    const bool lf = try_flag(p->learn_flag);
    if (lf) {
        locks = p->learn.locks();
        unlocks = p->learn.unlocks();
        drop_flag(p->learn_flag);
    }
    if (k >= 0 && static_cast<size_t>(k) < sizeof line)
        k += std::snprintf(line + k, sizeof line - static_cast<size_t>(k), " rel=%s rel_thread=%s rel_locks=%s%" PRIu64 " rel_unlocks=%" PRIu64 " learn_calls=%" PRIu64,
                           p->rel_sem.load() ? "locked" : "learning", p->rel_sem.load() ? p->rel_name : "-",
                           lf ? "" : "~", locks, unlocks, p->learn_calls.load());
    add("r_", p->rel_flag, p->rel);
    if (k >= 0 && static_cast<size_t>(k) < sizeof line)
        std::snprintf(line + k, sizeof line - static_cast<size_t>(k), " busy_pres=%" PRIu64 " busy_rel=%" PRIu64 " busy_print=%" PRIu64, p->busy_pres.load(),
                      p->busy_rel.load(), p->busy_print.load());
    WDB_LOG_INFO("%s", line);
}

}  // namespace wdb::pair
