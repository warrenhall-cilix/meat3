// WDB HUD (docs/HUD.md). HUD-1: statistics and logging; HUD-2: the drawn overlay.
//
// With WDB_HUD off (the default) nothing here does anything: no thread, no dispatch-table or GDPA change, no extra
// entry points (invariant H1). Otherwise one sampler thread ("wdb-hud", SCHED_BATCH at nice 19, all but the fault
// signals blocked) started at the first device reads
// the amdgpu sysfs files, the process's own DRM fdinfo and the layer's state, logs HUD_STATS / HUD_LAYER at most
// once a second, and lays out and publishes the overlay's glyph batch. On the application's threads: the device create /
// destroy hooks, the swapchain create / destroy hooks (the overlay's resources) and the present hook (one submit that
// draws the published batch into the presented image; no blocking, allocation, formatting or I/O: invariant H4).
#pragma once

#include <cstdint>

#include "common/config.h"
#include "common/pci.h"
#include "layer/dispatch.h"
#include "layer/hud/parse.h"

namespace wdb::hud {

// Reads the HUD knobs; logs HUD_INIT unless WDB_HUD is off. Call once from the layer's init (process filter active).
void init(const Config& cfg);
// WDB_HUD was not off at init: the hooks below do something.
bool enabled();
// The HUD mode as of now (live-reloaded from the WDB_CONFIG file). HUD-2 reads it once at swapchain creation to decide
// whether that swapchain gets the usage it needs for drawing; a later change never recreates a swapchain.
Mode mode_now();

// After a device is created and registered (mirror and recon have run): adds it to the HUD registry, starts the
// sampler on the first one, and sets up drawing (below). The PCI address comes from the mirror identity, else
// VK_EXT_pci_bus_info through the instance table (only when the extension is supported), else WDB_TEST_HUD_BDF.
// For drawing: the queue families of `ci` (the create info the next layer received); for a non-mirror device also the
// queue -> family map and the HUD front table (DeviceData::fwd).
void on_device_created(InstanceData& inst, DeviceData& dev, const VkDeviceCreateInfo* ci);
// FIRST thing in vkDestroyDevice, before recon or mirror teardown: removes the device from the registry under the
// registry mutex, which the sampler holds while it snapshots layer state, so no snapshot outlives the device's state.
void on_device_destroying(DeviceData& dev);

// ---- HUD-2: drawing (render.cpp) ----------------------------------------------------------------------------------
// The swapchain / present hooks are installed (WDB_HUD was not off at init): a process started with WDB_HUD=log can
// switch to compact / full at run time, and swapchains created after that get the overlay.
bool draw_configured();
// Non-mirror devices with recon off: the HUD's vkCreateSwapchainKHR / vkDestroySwapchainKHR / vkQueuePresentKHR (they
// call the next layer). With recon on, recon forwards into them through DeviceData::fwd (the HUD front table).
PFN_vkVoidFunction find_device_intercept(const char* name);

// The device as the HUD calls it: the next layer's table of device A (mirror: md->tab[0], md->dev[0], phys_a).
struct Ctx {
    DeviceData* d = nullptr;
    const VkuDeviceDispatchTable* tab = nullptr;
    VkDevice dev = VK_NULL_HANDLE;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
};
// What the swapchain edit decided (edit_swapchain_ci -> on_swapchain_created).
struct ScPlan {
    bool draw = false;          // resources are made for this swapchain
    bool usage_added = false;   // COLOR_ATTACHMENT was ORed into imageUsage
    const char* skip = "off";   // why not, when !draw: off, not_drawing, disabled, protected, deferred_memory_allocation,
                                // shared_present_mode, array_layers, no_graphics_queue, concurrent_family
    uint32_t family = UINT32_MAX;  // the queue family the overlay is recorded for (when draw)
};
// On the application's thread, before the swapchain is created: when the HUD draws now (mode_now()), the device's HUD
// is not disabled and the swapchain can carry it, adds COLOR_ATTACHMENT to imageUsage (`ci` is the layer's own copy).
// Never fails.
ScPlan edit_swapchain_ci(const Ctx& c, VkSwapchainCreateInfoKHR* ci);
// After a successful create: logs HUD_SWAPCHAIN and makes the per-image resources (on failure the swapchain stays
// without a HUD). `sc` is the real (unwrapped) handle on A.
void on_swapchain_created(const Ctx& c, VkSwapchainKHR sc, const VkSwapchainCreateInfoKHR* ci, const ScPlan& plan);
// The create failed: logs it when COLOR_ATTACHMENT had been added (HUD_SWAPCHAIN ... result=<VkResult>).
void on_swapchain_create_failed(const Ctx& c, const VkSwapchainCreateInfoKHR* ci, const ScPlan& plan, VkResult r);
// Before the real destroy: waits for the HUD's own work on the swapchain (at most 2 s) and frees its resources.
void on_swapchain_destroying(const Ctx& c, VkSwapchainKHR sc);
// The present path. Draws the published batch into the presented image of the first HUD swapchain (one vkQueueSubmit
// on `queue` that waits for the application's semaphores and signals the HUD's) and returns the present info to pass
// down: a copy in thread-local storage that waits for the HUD's semaphore, or `pi` itself when nothing was drawn.
// Never changes what the application sees (invariant H5). `pi` holds real (unwrapped) handles.
// A hidden or empty panel submits nothing (`pi` itself).
const VkPresentInfoKHR* filter_present(const Ctx& c, VkQueue queue, uint32_t family, const VkPresentInfoKHR* pi);
// After the present `used` (what filter_present returned) went down with result `r`. On an error after which the
// present's semaphore waits may not have happened (anything but SUCCESS, SUBOPTIMAL, OUT_OF_DATE, SURFACE_LOST,
// FULL_SCREEN_EXCLUSIVE_MODE_LOST, and DEVICE_LOST, after which nothing runs again), the image's HUD semaphore is
// retired and replaced; if that fails, the overlay is
// turned off for that swapchain (one WARN).
void after_present(const Ctx& c, const VkPresentInfoKHR* used, VkResult r);
// The AFR frame-owner strip: who rendered the frame being presented. Called once per present (AFR's end_present), from
// whichever thread runs the real present; any number of threads may call it (one fetch_add and one relaxed store into a
// process-wide 128-entry ring, no lock, no allocation, no thread-local state). The sampler draws the strip from it.
constexpr uint8_t kFrameOwnerA = 0;        // device A rendered it (its pattern slot was A's)
constexpr uint8_t kFrameOwnerB = 1;        // device B rendered it (handed over to A's image)
constexpr uint8_t kFrameOwnerForcedA = 2;  // the pattern gave it to B, but A had to take it (AFR off, no proxy)
void note_frame_owner(uint8_t owner) noexcept;

// What HUD_LAYER reports about one device. Strings are static literals ("-" = not applicable / unknown).
struct LayerSnap {
    const char* topo = "-";
    const char* b_exec = "-";
    const char* host_rung = "-";
    const char* b_state = "-";
    bool mirror = false;          // a mirror pair is behind the device
    bool dirty_direct_a = false;  // host_rung=direct_a: no dirty tracker (dirty=none)
    uint64_t degrade_events = 0;
    uint64_t b_lag_samples = 0, b_lag_p50_us = 0, b_lag_p99_us = 0;
    uint32_t budget_pct = 0;  // 0 = unknown
    // Identities for the device -> sysfs mapping (mirror only).
    bool a_pci = false, b_pci = false, same_physical = false;
    Bdf a_bdf, b_bdf;
    // AFR (WDB_MODE=afr, the device has AFR state: mirror::hud_snapshot's AFR block). The counters are afr::stats():
    // process-wide and cumulative (the sampler turns them into rates); the handover percentiles are since start.
    bool afr = false;
    bool afr_on = false;
    const char* afr_off_reason = "-";  // afr_logic.h to_string(OffReason); "none" while on
    const char* afr_exec = "-";        // owner | both
    char afr_pattern[33] = "-";        // WDB_AFR_PATTERN as a / b letters (at most 32)
    uint64_t afr_frames_a = 0, afr_frames_b = 0, afr_forced_a = 0;
    uint64_t afr_handovers = 0, afr_handover_fail = 0;
    uint64_t afr_handover_samples = 0, afr_handover_p50_us = 0, afr_handover_p99_us = 0;
    uint64_t afr_a_cbs_exec = 0, afr_a_cbs_skipped = 0, afr_b_cbs_exec = 0, afr_b_cbs_skipped = 0;
};

}  // namespace wdb::hud

namespace wdb::mirror {
// Read-only snapshot of a mirror device for the HUD (src/layer/mirror/stats.cpp): fields written at device creation
// only (topology, host rung, the bring-up identities), and atomics for what changes later (b_exec, which a refused BDA
// replay switches to record_only; b_state; the sync counters, which are process-wide). No locks, no counters reset.
// The caller keeps the device alive (the HUD registry mutex). `dev.mirror` null: only `mirror=false` is set.
void hud_snapshot(const DeviceData& dev, hud::LayerSnap* out);
// The process's dirty-tracking backend (a static literal), or nullptr before one was selected. Lock-free and safe to
// call during static destruction.
const char* hud_dirty_backend();
}  // namespace wdb::mirror
