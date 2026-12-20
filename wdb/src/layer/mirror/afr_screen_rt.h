// AFR screen timing, the runtime half (WDB_AFR_SCREEN; docs/AFR.md section 19). Pure statistics: afr_screen.h.
// Mirror and afr modes: device A gets VK_KHR_present_id / present_wait when the knob asks and the driver has them (the
// layer hides both from the application in these modes, so every id on A's presents is the layer's own); one helper
// thread per measured swapchain waits for each id. Every function is a no-op unless the knob is on and the device was
// set up for it.
#pragma once

#include <vulkan/vulkan.h>

#include <cstdint>

namespace wdb::mirror {
struct MDev;
struct Wrapped;
}

namespace wdb::mirror::screen_rt {

bool knob();  // WDB_AFR_SCREEN, read once

// vkCreateDevice: the result of the device-create edit (device.cpp), recorded for the device; logs AFR_SCREEN_INIT or
// one AFR_SCREEN_OFF line.
void device_created(MDev& md, bool enabled, uint8_t off_reason);
// Before A's device is destroyed: every helper of this device is stopped and joined, its final line written.
void device_destroying(MDev& md);

// A's real swapchain was created / is about to be destroyed (before the driver's destroy).
void swapchain_created(MDev& md, VkSwapchainKHR real_a, VkPresentModeKHR mode);
void swapchain_destroying(MDev& md, VkSwapchainKHR real_a);

// Around one real present on A. `Edit` lives on the caller's stack (no heap on the submit path).
struct Edit {
    static constexpr uint32_t kMax = 4;
    VkPresentInfoKHR info{};
    VkPresentIdKHR pid{};
    uint64_t ids[kMax] = {};
    uint64_t chain_ids[kMax] = {};  // what VkPresentIdKHR carries (0 for a swapchain measured with the release, ruling 59)
    void* slot[kMax] = {};
    uint32_t n = 0;
    uint64_t t_release = 0;
    bool used = false;
};
// Returns the info to present with: `pi` itself, or e.info with the layer's VkPresentIdKHR chained.
const VkPresentInfoKHR* before_present(MDev& md, const VkPresentInfoKHR* pi, Edit& e);
// After the real present: one record per measured swapchain (frame, owner, the application's first submit, and the
// application's start and first acquire of the frame from app_times: ruling 59).
void after_present(Edit& e, const VkPresentInfoKHR* used, VkResult res, uint64_t frame, uint8_t owner, uint64_t t_kick, uint64_t t_start = 0,
                   uint64_t t_acq = 0);

// Ruling 59 (judder), on the application's thread; each is one test of the knob when it is off.
// The return of the application's successful acquire (after the phase hold): the frame's first one is kept.
void note_acquire(MDev& md, const Wrapped* swapchain);
// The return of the application's vkQueuePresentKHR (after every layer hold in it): the next frame's start.
void note_present_return(MDev& md, const VkPresentInfoKHR* app_pi);
// Inside the application's vkQueuePresentKHR: this frame's start (the previous present's return) and first acquire.
// Per swapchain (review F12 b): the times of pSwapchains[0] of the application's present info.
void app_times(const MDev& md, const VkPresentInfoKHR* app_pi, uint64_t* t_start, uint64_t* t_acq);

// AFR_SCREEN, next to MIRROR_STATS / AFR_STATS.
void log_stats(const MDev* md, const char* why);

}  // namespace wdb::mirror::screen_rt
