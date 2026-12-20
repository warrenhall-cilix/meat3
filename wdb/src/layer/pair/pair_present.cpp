// Pair mode: the present (design 2.5, 3.3, 4.5, 9.1 pair_present.cpp). The present that ends frame f is tagged with the card that
// drew frame f, so the driver's PRIME blit copies that card's copy of the swapchain image (INTERFACE.md 2.1). After the driver's
// present the frame clock moves on and vkGetPairInfoWDB is read: any fallback, refusal or loss is fatal (ruling 75 PMR-4), as is a
// card-A-only object once the driver reports their count.
// DRY (WDB_PAIR_DRY=1): every present tagged card A (card A drew every frame); frames_a / frames_b still count the planned owners.
// PAIR_STATS: once a second (checked here) and at vkDestroyDevice. Timing: us_present = the layer's part, us_drv_present = the driver's
// call (it may block on the presentation engine).
// The dependency selection and the copy-out would come here (deferred by ruling 76b). Pacing: round 16 (pair_pace.cpp, WDB_PAIR_PACE).
#include <cinttypes>
#include <cstring>

#include "common/log.h"
#include "common/sigdefer.h"
#include "layer/guard.h"
#include "layer/pair/pair_diag.h"
#include "layer/pair/pair_internal.h"
#include "layer/pair/pair_tw_export.h"

namespace wdb::pair {
namespace {

constexpr uint64_t kStatsNs = 1000000000ull;  // PAIR_STATS why=periodic, once a second

VKAPI_ATTR VkResult VKAPI_CALL pair_QueuePresentKHR(VkQueue q, const VkPresentInfoKHR* pi) {
    Hit h = hit(q);
    if (!h.pd || !pi) return h.dd->table.QueuePresentKHR(q, pi);
    PDev& pd = *h.pd;
    const uint64_t frame = pd.frame.load();
    // round 6 (F1): once pair mode is off, the card the batches go to (off_route: card B under b after a layer-made stop; else A)
    const bool on = pd.on.load();
    const uint8_t owner = on ? present_card(pd.pattern, frame, true)
                             : off_route(pd.pattern, pd.fatal.load(), pd.dry, !pd.driver_bad.load(), pd.off_to_a).card;
    // round 16 (M16-PACE.md): the per-card intervals, and with WDB_PAIR_PACE (at=present) the hold; nothing of the layer's is locked here
    if (pd.pace) guarded("pair::pace_present", [&] { pace_present(pd, q, frame, owner); });
    const uint64_t t0 = stamp(pd);  // (after the hold: us_present stays the layer's own work; PAIR_PACE sleep_us has the hold)
    uint8_t card = pd.dry ? kCardA : owner;
    // round 18 (WDB_PAIR_PRESENT_SCOPE=owner, M18-PRESENT-SCOPE.md): counted by what its wait semaphores' signals covered; retagged only when no
    // record covers `card` and owner-scoped ones name the other card (pair_pscope.h ps_present). Off (merged): nothing runs here.
    if (pd.ps_knob) guarded("pair::pscope_present", [&] { card = pscope_present(pd, pi, card, on); });
    // round 22 (WDB_PAIR_CHAIN_SCOPE=card, M22-CHAIN-SCOPE.md): a present never waits on a card-scoped chain signal of another card (counted)
    if (pd.cs_active) guarded("pair::cscope_present", [&] { cscope_present(pd, pi, card); });
    VkPairSubmitInfoWDB tag{};
    tag.sType = VK_STRUCTURE_TYPE_PAIR_SUBMIT_INFO_WDB;
    tag.pNext = pi->pNext;
    tag.targetMask = card;
    tag.signalScope = VK_PAIR_SIGNAL_SCOPE_MERGED_WDB;
    VkPresentInfoKHR x = *pi;
    x.pNext = &tag;
    // WDB_TW_EXPORT=1 (async timewarp prototype, pair_tw_export.cpp): the copy-out, which the present then waits on
    if (tw::enabled()) guarded("pair::tw_before_present", [&] { VkPresentInfoKHR y = x; if (tw::before_present(*h.dd, q, y)) x = y; });
    // WDB_PAIR_DIAG_GPUTIME / BUFCMP: read the stamps back; a buffer scan's copies go on this queue after the frame's work
    if (pd.diag) guarded("pair::diag_present", [&] { diag_present(pd, q, frame); });
    const uint64_t t1 = t0 ? clk::ticks() : 0;
    const bool rec = diag_pipe_on(pd);  // round 4: a P record (PIPE / APPWAIT)
    const uint64_t n0 = rec ? diag_ns() : 0;
    const VkResult r = h.dd->table.QueuePresentKHR(q, &x);
    if (rec) guarded("pair::diag_present_rec", [&] { diag_present_rec(pd, q, frame, card, n0, diag_ns(), static_cast<int>(r), pi); });
    const uint64_t t2 = t0 ? clk::ticks() : 0;
    bool fatal = false;
    guarded("pair_QueuePresentKHR", [&] {
        // polled before the clock moves, so PAIR_FATAL frame= names the frame whose present saw the counter move
        if (pd.paired && !pd.fatal.load()) poll_info(pd, r < 0 ? "present_error" : "present");
        // stage 3: this thread is the presenting thread (frame attribution rule 1); the present consumed its binary waits (kept as the
        // application made them: design 3.6 "present waits")
        if (pd.paired) sync_on_present(pd, pi);
        pd.frame.fetch_add(1);
        pd.c.presents.fetch_add(1);
        (owner == kCardB ? pd.c.frames_b : pd.c.frames_a).fetch_add(1, std::memory_order_relaxed);
        if (card == kCardB) pd.c.present_sent_b.fetch_add(1, std::memory_order_relaxed);
        if (pd.test_off_at && frame == pd.test_off_at && pd.on.load()) stop_pair(pd, "test", "present");
        if (t0) {
            const uint64_t t3 = clk::ticks();
            pd.c.t_present.fetch_add((t1 - t0) + (t3 - t2), std::memory_order_relaxed);
            pd.c.t_driver_present.fetch_add(t2 - t1, std::memory_order_relaxed);
            pd.c.stamps.fetch_add(4, std::memory_order_relaxed);
        }
        const uint64_t now = clk::steady_ns();
        uint64_t due = pd.next_stats_ns.load(std::memory_order_relaxed);
        if (now >= due && pd.next_stats_ns.compare_exchange_strong(due, now + kStatsNs)) log_stats(pd, "periodic");
        WDB_LOG_TRACE("PAIR_PRESENT dev=D%u frame=%" PRIu64 " card=%s result=%d", pd.index, frame, card_name(card), static_cast<int>(r));
        fatal = pd.fatal.load();
    });
    if (fatal) return r < 0 ? r : VK_ERROR_DEVICE_LOST;
    return r;
}

// WDB_TW_EXPORT=1: the swapchain is made with TRANSFER_SRC usage and noted for the exporter
VKAPI_ATTR VkResult VKAPI_CALL pair_CreateSwapchainKHR(VkDevice d, const VkSwapchainCreateInfoKHR* ci, const VkAllocationCallbacks* a,
                                                       VkSwapchainKHR* sc) {
    Hit h = hit(d);
    VkSwapchainCreateInfoKHR x;
    if (ci) {
        x = *ci;
        tw::patch_swapchain(x);
        ci = &x;
    }
    const VkResult r = h.dd->table.CreateSwapchainKHR(d, ci, a, sc);
    if (r == VK_SUCCESS && ci && sc) guarded("pair::tw_note_swapchain", [&] { tw::note_swapchain(*h.dd, *sc, *ci); });
    return r;
}
VKAPI_ATTR void VKAPI_CALL pair_DestroySwapchainKHR(VkDevice d, VkSwapchainKHR sc, const VkAllocationCallbacks* a) {
    Hit h = hit(d);
    if (sc) guarded("pair::tw_swapchain_destroy", [&] { tw::on_swapchain_destroy(*h.dd, sc); });
    h.dd->table.DestroySwapchainKHR(d, sc, a);
}

struct NamedFn {
    const char* name;
    PFN_vkVoidFunction fn;
};
const NamedFn kPresentFns[] = {
    {"vkQueuePresentKHR", WDB_ENTRY(pair_QueuePresentKHR)},
};

}  // namespace

PFN_vkVoidFunction present_proc(const char* name) {
    for (const NamedFn& f : kPresentFns)
        if (!std::strcmp(f.name, name)) return f.fn;
    if (tw::enabled()) {
        if (!std::strcmp(name, "vkCreateSwapchainKHR")) return WDB_ENTRY(pair_CreateSwapchainKHR);
        if (!std::strcmp(name, "vkDestroySwapchainKHR")) return WDB_ENTRY(pair_DestroySwapchainKHR);
    }
    return nullptr;
}

}  // namespace wdb::pair
