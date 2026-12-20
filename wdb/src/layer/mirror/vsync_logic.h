// WDB_VSYNC (ruling 55): the pure decision behind the layer's present-mode override. No Vulkan calls, no layer state;
// unit-tested in tests/unit/test_vsync_logic.cpp. The runtime half is vsync.cpp (swapchain creation and present).
//
//   app  (default) the application's present mode, untouched; nothing is queried.
//   off  IMMEDIATE when the surface offers it, else MAILBOX, else the application's mode (one WARN).
//   on   FIFO (every surface offers it: the Vulkan specification requires it).
//
// A shared presentable image mode (SHARED_DEMAND_REFRESH / SHARED_CONTINUOUS_REFRESH) is never replaced: the application
// drives such a swapchain differently (vkGetSwapchainStatusKHR, one image), so it is kept with reason shared_kept_app.
#pragma once

#include <vulkan/vulkan.h>

#include <cstdint>
#include <string>

namespace wdb::mirror::vsync {

enum class Knob : uint8_t { App, Off, On };

// "" and "app" -> App, "off", "on" (case-insensitive). *ok = false for anything else (the caller warns and uses App).
inline Knob parse_knob(const std::string& s, bool* ok) {
    std::string t;
    for (char c : s) t += static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
    if (ok) *ok = true;
    if (t.empty() || t == "app") return Knob::App;
    if (t == "off") return Knob::Off;
    if (t == "on") return Knob::On;
    if (ok) *ok = false;
    return Knob::App;
}

inline const char* to_string(Knob k) {
    switch (k) {
        case Knob::App: return "app";
        case Knob::Off: return "off";
        case Knob::On: return "on";
    }
    return "?";
}

// Why the mode used is what it is (the MIRROR_VSYNC line's why=).
enum class Reason : uint8_t { App, Forced, FallbackMailbox, KeptApp, SharedKeptApp };

inline const char* to_string(Reason r) {
    switch (r) {
        case Reason::App: return "app";
        case Reason::Forced: return "forced";
        case Reason::FallbackMailbox: return "unsupported_fallback_mailbox";
        case Reason::KeptApp: return "unsupported_kept_app";
        case Reason::SharedKeptApp: return "shared_kept_app";
    }
    return "?";
}

// Short lower-case names, as AFR_SCREEN present_mode= writes them.
inline const char* mode_name(VkPresentModeKHR m) {
    switch (m) {
        case VK_PRESENT_MODE_IMMEDIATE_KHR: return "immediate";
        case VK_PRESENT_MODE_MAILBOX_KHR: return "mailbox";
        case VK_PRESENT_MODE_FIFO_KHR: return "fifo";
        case VK_PRESENT_MODE_FIFO_RELAXED_KHR: return "fifo_relaxed";
        case VK_PRESENT_MODE_SHARED_DEMAND_REFRESH_KHR: return "shared_demand_refresh";
        case VK_PRESENT_MODE_SHARED_CONTINUOUS_REFRESH_KHR: return "shared_continuous_refresh";
        case VK_PRESENT_MODE_FIFO_LATEST_READY_KHR: return "fifo_latest_ready";
        default: return "other";
    }
}

inline bool is_shared(VkPresentModeKHR m) {
    return m == VK_PRESENT_MODE_SHARED_DEMAND_REFRESH_KHR || m == VK_PRESENT_MODE_SHARED_CONTINUOUS_REFRESH_KHR;
}

inline bool offers(const VkPresentModeKHR* modes, uint32_t n, VkPresentModeKHR m) {
    for (uint32_t i = 0; modes && i < n; ++i)
        if (modes[i] == m) return true;
    return false;
}

struct Decision {
    VkPresentModeKHR used = VK_PRESENT_MODE_FIFO_KHR;
    Reason reason = Reason::App;
    bool warn = false;  // the knob could not be honoured: one WARN
};

// requested: the application's presentMode. supported: what vkGetPhysicalDeviceSurfacePresentModesKHR returned for the
// surface on device A (n = 0 when the query failed: off then keeps the application's mode; on still forces FIFO, which
// every surface must offer).
inline Decision decide(Knob k, VkPresentModeKHR requested, const VkPresentModeKHR* supported, uint32_t n) {
    Decision d;
    d.used = requested;
    if (k == Knob::App) return d;
    if (is_shared(requested)) {
        d.reason = Reason::SharedKeptApp;
        d.warn = true;
        return d;
    }
    if (k == Knob::On) {
        d.used = VK_PRESENT_MODE_FIFO_KHR;
        d.reason = Reason::Forced;
        return d;
    }
    if (offers(supported, n, VK_PRESENT_MODE_IMMEDIATE_KHR)) {
        d.used = VK_PRESENT_MODE_IMMEDIATE_KHR;
        d.reason = Reason::Forced;
    } else if (offers(supported, n, VK_PRESENT_MODE_MAILBOX_KHR)) {
        d.used = VK_PRESENT_MODE_MAILBOX_KHR;
        d.reason = Reason::FallbackMailbox;
    } else {
        d.reason = Reason::KeptApp;
        d.warn = true;
    }
    return d;
}

// VK_KHR/EXT_swapchain_maintenance1, VkSwapchainPresentModesCreateInfo: the list the swapchain may switch between. When the
// knob changed the mode, the list becomes exactly {used}: presentMode must be in the list (VUID-...-presentMode-07764) and
// every mode in it compatible with the others (VkSurfacePresentModeCompatibility; a mode is compatible with itself). The
// application's list is never written: the caller stores the one entry in its own memory. Returns the new count (1).
inline uint32_t rewrite_mode_list(VkPresentModeKHR used, VkPresentModeKHR* out) {
    out[0] = used;
    return 1;
}

// VkSwapchainPresentModeInfo in a present chain (the per-present switch DXVK and vkd3d-proton use with maintenance1): every
// swapchain of that present gets `used`. Returns how many entries differed from the application's (the rewrite counter).
inline uint32_t rewrite_present_modes(const VkPresentModeKHR* in, uint32_t n, VkPresentModeKHR used, VkPresentModeKHR* out) {
    uint32_t changed = 0;
    for (uint32_t i = 0; i < n; ++i) {
        if (in[i] != used) ++changed;
        out[i] = used;
    }
    return changed;
}

// VkSwapchainPresentScalingCreateInfo is tied to the mode's capabilities (VkSurfacePresentScalingCapabilities queried with
// VkSurfacePresentModeEXT): the application's scaling and gravity must be supported for the mode used, else the knob keeps
// the application's mode. Zero members ask for nothing and are always valid.
inline bool scaling_valid(VkPresentScalingFlagsKHR supported_scaling, VkPresentGravityFlagsKHR supported_x, VkPresentGravityFlagsKHR supported_y,
                          VkPresentScalingFlagsKHR scaling, VkPresentGravityFlagsKHR gravity_x, VkPresentGravityFlagsKHR gravity_y) {
    if (scaling && (scaling & supported_scaling) != scaling) return false;
    if (gravity_x && (gravity_x & supported_x) != gravity_x) return false;
    if (gravity_y && (gravity_y & supported_y) != gravity_y) return false;
    return true;
}

}  // namespace wdb::mirror::vsync
