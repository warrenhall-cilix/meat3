// Mirror mode statistics: the periodic MIRROR_STATS line (docs/MIRROR_LOG_FORMAT.md).
#include <string>

#include "layer/hud/hud.h"
#include "layer/live.h"
#include "layer/mirror/afr_screen_rt.h"
#include "layer/mirror/dirty.h"
#include "layer/mirror/memory.h"
#include "layer/mirror/sparse.h"
#include "layer/mirror/state.h"
#include "layer/mirror/vsync.h"

namespace wdb::mirror {
namespace {

constexpr uint64_t kStatsPeriodNs = 1000ull * 1000 * 1000;

unsigned long long u(uint64_t v) { return static_cast<unsigned long long>(v); }
double mib(uint64_t bytes) { return static_cast<double>(bytes) / (1024.0 * 1024.0); }

}  // namespace

void log_stats(const MDev* md, const char* why) {
    Stats& s = stats();
    note_arena();
    const uint64_t now = mono_ns();
    const uint64_t prev = s.last_emit_ns.exchange(now, std::memory_order_relaxed);
    const uint64_t first = s.first_ns.load(std::memory_order_relaxed);

    // Drops per reason, summed over every command; SharedHostDst is listed on its own so the dropped-B-write counter
    // stays visible (owner note 6) even when it is zero.
    std::string drops;
    uint64_t total = 0;
    for (size_t r = 0; r < kDropReasonCount; ++r) {
        const uint64_t n = drop_total(static_cast<DropReason>(r));
        total += n;
        drops += " drop_";
        drops += kDropReasonNames[r];
        drops += "=" + std::to_string(n);
    }
    uint64_t strip_total = 0, strip_types = 0;
    {
        auto& t = detail::strip_table();
        while (t.lock.test_and_set(std::memory_order_acquire)) {
        }
        for (size_t i = 0; i < t.used; ++i) strip_total += t.slot[i].count;
        strip_total += t.overflow;
        strip_types = t.used;
        t.lock.clear(std::memory_order_release);
    }
    // The presentation subset (mirror_drop_logic.h): dropped on B by design in mirror mode, B having no swapchain.
    const uint64_t p_image = present_drop_total(PresentDrop::Image), p_scope = present_drop_total(PresentDrop::Scope);
    const uint64_t after_degrade = g_drops_after_degrade.load(std::memory_order_relaxed);
    MemStatsView mv;
    if (md) mem_stats_snapshot(*const_cast<MDev*>(md), &mv);
    // Rolling: the dirty pass figures of the interval since the previous MIRROR_STATS line, per vkQueueSubmit on A.
    const double div = mv.submits ? static_cast<double>(mv.submits) : 1.0;
    const double pages_ps = static_cast<double>(mv.pages) / div;
    const double bytes_ps = static_cast<double>(mv.bytes) / div;
    const bool record_only = md && md->b_exec() == BExec::RecordOnly;
    sync::SyncCounters& sc = sync::counters();
    const sync::LagHistogram& lag = sc.b_lag;
    WDB_LOG_INFO("MIRROR_STATS why=%s dt_ms=%llu up_ms=%llu b_state=%s b_exec=%s record_only=%d a_submits=%llu b_submits=%llu b_submits_sync_only=%llu "
                 "b_cmdbufs_dropped=%llu b_waits_elided=%llu b_consumes=%llu drops_total=%llu%s pnext_stripped=%llu pnext_stripped_types=%llu "
                 "arena_hwm=%llu wait_slices=%llu wait_timeouts=%llu b_failures=%llu degrade_events=%llu deferred_destroys=%llu deferred_released=%llu b_calls_after_degrade=%llu "
                 "b_lag_samples=%llu b_lag_p50_us=%llu b_lag_p99_us=%llu b_lag_max_us=%llu device_lost_a=%llu device_lost_b=%llu "
                 "dirty_backend=%s dirty_pages_per_submit=%.1f dirty_bytes_per_submit=%.0f dirty_pages_total=%llu dirty_bytes_total=%llu budget_pct=%u "
                 "shadow_gpu_writes=%llu shadow_gpu_writes_xfer=%llu shadow_gpu_writes_image=%llu shadow_gpu_writes_xfb=%llu shadow_storage_binds_ro=%llu "
                 "shadow_storage_binds_rw=%llu shadow_storage_binds_unknown=%llu shadow_uav_binds=%llu shadow_storage_rw_transitions=%llu bda_writes=unobservable verify=%d verify_ok=%llu verify_twin_bytes=%llu verify_mismatch=%llu verify_skipped=%llu live=%s%s "
                 "drop_present_image=%llu drop_present_scope=%llu drops_unexpected=%llu bda_replay_paired=%llu bda_replay_refused=%llu bda_replay_oom=%llu"
                 " upload_dmabuf_allocs=%llu upload_dmabuf_mib=%.1f upload_hostptr_allocs=%llu upload_hostptr_mib=%.1f upload_hostptr_relaxed=%llu"
                 " upload_shadow_allocs=%llu upload_shadow_mib=%.1f drops_after_degrade=%llu vsync=%s vsync_present_rewrites=%llu%s",
                 why, u(prev ? (now - prev) / 1000000 : 0), u(first ? (now - first) / 1000000 : 0), md ? sync::to_string(md->b_state()) : "-",
                 md ? to_string(md->b_exec()) : "-", record_only ? 1 : 0, u(s.a_submits.load()), u(s.b_submits.load()),
                 u(s.b_submits_sync_only.load()), u(s.b_cmdbufs_dropped.load()), u(s.b_waits_elided.load()), u(s.b_consumes.load()), u(total),
                 drops.c_str(), u(strip_total), u(strip_types), u(s.arena_hwm.load()), u(s.wait_slices.load()), u(s.wait_timeouts.load()),
                 u(s.b_failures.load()), u(sc.degrade_events.load()), u(md ? md->deferred.pushed() : 0), u(md ? md->deferred.released() : 0), u(s.b_calls_after_degrade.load()), u(lag.count()),
                 u(lag.percentile_ns(50) / 1000), u(lag.percentile_ns(99) / 1000), u(lag.max_ns() / 1000), u(sc.device_lost_a.load()), u(sc.device_lost_b.load()),
                 mv.backend, pages_ps, bytes_ps, u(mv.pages_total), u(mv.bytes_total), md && md->inst ? md->inst->budget_pct : 0u, u(s.shadow_gpu_writes.load()),
                 u(s.shadow_gpu_writes_xfer.load()), u(s.shadow_gpu_writes_image.load()), u(s.shadow_gpu_writes_xfb.load()), u(s.shadow_storage_binds_ro.load()),
                 u(s.shadow_storage_binds_rw.load()), u(s.shadow_storage_binds_unknown.load()), u(s.shadow_uav_binds.load()), u(s.shadow_storage_rw_transitions.load()), md && md->inst && md->inst->verify ? 1 : 0, u(s.verify_ok.load()), u(s.verify_twin_bytes.load()), u(s.verify_mismatch.load()), u(s.verify_skipped.load()), live::to_string(live::state()),
                 md ? hetero::stats_fields(*md).c_str() : "",  // chaos exec: appended under hetero only
                 u(p_image), u(p_scope), u(drops_unexpected(total, p_image, p_scope, after_degrade)),
                 u(mv.replay_paired), u(mv.replay_refused), u(mv.replay_oom),
                 u(s.upload_dmabuf.load()), mib(s.upload_dmabuf_bytes.load()), u(s.upload_hostptr.load()), mib(s.upload_hostptr_bytes.load()),
                 u(s.upload_hostptr_relaxed.load()), u(s.upload_shadow.load()), mib(s.upload_shadow_bytes.load()),  // ruling 48 (c), appended
                 u(after_degrade),  // kit-f: b_not_active / b_out_of_use after the degrade, out of drops_unexpected (appended)
                 vsync::knob_name(), u(vsync::present_rewrites()),  // ruling 55 (appended)
                 sparse::stats_fields(md).c_str());                 // ruling 61 (appended)
    // Which commands the drops came from (process totals, every non-zero command / reason pair, at most 48), only with a
    // final or forced MIRROR_STATS line: the per-reason totals above cannot tell a harmless drop (a swapchain semaphore that
    // exists on A only) from one that leaves B's recording incomplete.
    if (total && std::string(why) != "periodic") {
        std::string by_cmd, present;
        unsigned listed = 0, more = 0;
        for (size_t c = 0; c < kMirrorCmdCount; ++c) {
            for (size_t r = 0; r < kDropReasonCount; ++r) {
                const uint64_t n = drop_count(static_cast<uint32_t>(c), static_cast<DropReason>(r));
                if (!n) continue;
                if (listed >= 48) {
                    ++more;
                    continue;
                }
                by_cmd += ' ';
                by_cmd += kMirrorCmdNames[c];
                by_cmd += ':';
                by_cmd += kDropReasonNames[r];
                by_cmd += '=' + std::to_string(n);
                ++listed;
                // The pair's presentation drops (MissingOnB: PresentDrop::Image, ScopeSuppressed: PresentDrop::Scope).
                const auto dr = static_cast<DropReason>(r);
                const uint64_t p = dr == DropReason::MissingOnB      ? present_drop_count(static_cast<uint32_t>(c), PresentDrop::Image)
                                   : dr == DropReason::ScopeSuppressed ? present_drop_count(static_cast<uint32_t>(c), PresentDrop::Scope)
                                                                       : 0;
                if (p) {
                    present += present.empty() ? "" : ",";
                    present += std::string(kMirrorCmdNames[c]) + ':' + kDropReasonNames[r] + ':' + std::to_string(p);
                }
            }
        }
        WDB_LOG_INFO("MIRROR_DROPS why=%s total=%llu pairs=%u more=%u%s present_pairs=%s", why, u(total), listed, more, by_cmd.c_str(),
                     present.empty() ? "-" : present.c_str());
    }
    afr::log_stats(md, why);  // AFR_STATS next to every MIRROR_STATS line (silent outside WDB_MODE=afr)
    screen_rt::log_stats(md, why);  // AFR_SCREEN (AFR.md 19; silent without WDB_AFR_SCREEN)
}

void stats_tick(MDev* md, bool force) {
    Stats& s = stats();
    const uint64_t now = mono_ns();
    uint64_t last = s.last_emit_ns.load(std::memory_order_relaxed);
    if (!force) {
        if (last == 0) {  // first call: start the clock
            s.last_emit_ns.compare_exchange_strong(last, now, std::memory_order_relaxed);
            return;
        }
        if (now - last < kStatsPeriodNs) return;
        if (!s.last_emit_ns.compare_exchange_strong(last, now, std::memory_order_relaxed)) return;  // another thread emits
        s.last_emit_ns.store(last, std::memory_order_relaxed);  // log_stats() takes the timestamp itself
    }
    log_stats(md, force ? "forced" : "periodic");
}

void hud_snapshot(const DeviceData& dev, hud::LayerSnap* out) {
    *out = hud::LayerSnap{};
    const auto* md = static_cast<const MDev*>(dev.mirror);
    if (!md) return;
    out->mirror = true;
    out->topo = to_string(md->report.topology);
    out->b_exec = to_string(md->b_exec());
    out->host_rung = to_string(md->report.caps.host_rung);
    out->dirty_direct_a = md->report.caps.host_rung == HostRung::DirectA;
    out->b_state = sync::to_string(md->b_state());
    sync::SyncCounters& sc = sync::counters();
    out->degrade_events = sc.degrade_events.load(std::memory_order_relaxed);
    out->b_lag_samples = sc.b_lag.count();
    out->b_lag_p50_us = sc.b_lag.percentile_ns(50) / 1000;
    out->b_lag_p99_us = sc.b_lag.percentile_ns(99) / 1000;
    if (const InstanceState* st = md->inst) {
        out->budget_pct = st->budget_pct;
        out->a_pci = st->bring.a.has_pci;
        out->a_bdf = st->bring.a.bdf;
        out->b_pci = st->bring.b.has_pci;
        out->b_bdf = st->bring.b.bdf;
        out->same_physical = st->bring.same_physical || st->same_device;
    }

    // ---- AFR (the HUD's AFR lines and HUD_LAYER afr_* fields; docs/HUD.md). Reads only: the device's AFR state (atomics,
    // options fixed at creation) and the process-wide afr::stats() counters.
    if (const afr::AfrDev* a = md->afr) {
        const afr::Stats& as = afr::stats();
        const auto off = static_cast<afr::OffReason>(a->off.load(std::memory_order_acquire));
        out->afr = true;
        out->afr_on = off == afr::OffReason::None;
        out->afr_off_reason = afr::to_string(off);
        out->afr_exec = afr::to_string(a->opt.exec);
        const afr::Pattern& p = a->opt.pattern;
        const uint8_t len = p.len <= 32 ? p.len : 32;  // afr_logic.h to_string(Pattern), without the allocation
        if (len) {
            for (uint8_t i = 0; i < len; ++i) out->afr_pattern[i] = ((p.bits >> i) & 1u) ? 'b' : 'a';
            out->afr_pattern[len] = 0;
        }
        out->afr_frames_a = as.frames_a.load(std::memory_order_relaxed);
        out->afr_frames_b = as.frames_b.load(std::memory_order_relaxed);
        out->afr_forced_a = as.owner_forced_a.load(std::memory_order_relaxed);
        out->afr_handovers = as.handovers.load(std::memory_order_relaxed);
        out->afr_handover_fail = as.handover_fail.load(std::memory_order_relaxed);
        out->afr_handover_samples = as.handover_us.count();
        out->afr_handover_p50_us = as.handover_us.percentile_ns(50) / 1000;
        out->afr_handover_p99_us = as.handover_us.percentile_ns(99) / 1000;
        out->afr_a_cbs_exec = as.a_cbs_exec.load(std::memory_order_relaxed);
        out->afr_a_cbs_skipped = as.a_cbs_skipped.load(std::memory_order_relaxed);
        out->afr_b_cbs_exec = as.b_cbs_exec.load(std::memory_order_relaxed);
        out->afr_b_cbs_skipped = as.b_cbs_skipped.load(std::memory_order_relaxed);
    }
}

const char* hud_dirty_backend() { return dirty::selected_backend_name(); }

}  // namespace wdb::mirror
