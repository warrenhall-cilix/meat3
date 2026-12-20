// WDB_VSYNC (ruling 55), the runtime half: the present-mode override at swapchain creation and at present, in mirror and
// afr mode (the modes in which the layer wraps the swapchain). The pure decision is vsync_logic.h. Recon mode leaves the
// swapchain to the next layer and is not touched (recon_mode_note writes one line when the knob is given there).
#pragma once

#include <vulkan/vulkan.h>

#include <cstdint>

#include "layer/mirror/vsync_logic.h"

namespace wdb {
class Config;
}

namespace wdb::mirror {
struct MDev;
struct UnwrapCtx;
}

namespace wdb::mirror::vsync {

// instance.cpp: WDB_VSYNC; a malformed value warns once and is app.
Knob knob_from(const Config& cfg);

// What vkCreateSwapchainKHR decided (logged after the driver's create by log_create).
struct Plan {
    Knob knob = Knob::App;
    VkPresentModeKHR requested = VK_PRESENT_MODE_FIFO_KHR;
    Decision d;
    const char* list = "none";    // a maintenance1 mode list in the application's chain: none | rewritten | stripped (the layer's
                                  // extension policy hides swapchain_maintenance1 in mirror and afr mode, so walk_pnext drops it)
    char supported[96] = "-";     // the surface's modes on A, as queried ("-": not queried, knob app; "?": the query failed)
};

// Before A's create: `a` is the arena copy of the application's create info (never the application's own); its presentMode
// and, when present, its maintenance1 list are replaced. `app` is the application's create info (read only).
Plan edit_create(MDev& md, VkSwapchainCreateInfoKHR* a, const VkSwapchainCreateInfoKHR* app, UnwrapCtx& c);
// After A's create: one MIRROR_VSYNC line (INFO; WARN when the knob could not be honoured).
void log_create(const Plan& p, VkResult r, uint64_t app_sc);

// vkQueuePresentKHR: `a` is the arena copy the layer presents with (Stage 2a and, through the record, the deferred present);
// `app` the application's present info. A VkSwapchainPresentModeInfo (the per-present switch) is rewritten for every
// swapchain whose mode the knob forced; counted in MIRROR_STATS vsync_present_rewrites.
void edit_present(MDev& md, VkPresentInfoKHR* a, const VkPresentInfoKHR* app, UnwrapCtx& c);

uint64_t present_rewrites();    // MIRROR_STATS vsync_present_rewrites (process total)
const char* knob_name();        // MIRROR_STATS vsync= (the knob of the first mirror instance; app before one)

// The present mode used for an application (wrapped) swapchain handle; -1 when not known. recon.cpp PRESENT_TIMING.
int32_t used_mode(VkSwapchainKHR app_sc);

// Recon mode (entry.cpp, per device): one INFO line per process when WDB_VSYNC is given, saying it is not applied there.
void recon_mode_note(const Config& cfg);

}  // namespace wdb::mirror::vsync
