// WDB_VSYNC (ruling 55), the runtime half (vsync.h). The decision itself is vsync_logic.h.
//
// Supported modes come from the real surface on device A (vkGetPhysicalDeviceSurfacePresentModesKHR through the next
// layer's instance table, never the application's own queries, which are answered unchanged), queried at each swapchain
// creation. With the knob at app nothing is queried and nothing is changed.
#include "layer/mirror/vsync.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>

#include "common/config.h"
#include "common/log.h"
#include "layer/dispatch.h"
#include "layer/mirror/chain.h"
#include "layer/mirror/state.h"

namespace wdb::mirror::vsync {
namespace {

std::atomic<uint64_t> g_present_rewrites{0};
std::atomic<uint8_t> g_knob{0};  // the knob of the first mirror instance (MIRROR_STATS vsync=)
std::atomic<bool> g_knob_seen{false};

// The surface's modes on A (empty: the query failed or the entry point is missing). Queried at every swapchain creation, not
// cached: a surface the application destroys and creates again can come back with the same handle value (Mesa surfaces are heap
// pointers) on another output or window system, and an old list could force a mode the new surface does not offer.
std::vector<VkPresentModeKHR> surface_modes(MDev& md, VkSurfaceKHR surface) {
    std::vector<VkPresentModeKHR> modes;
    const InstanceData* id = md.inst ? md.inst->inst : nullptr;
    auto fn = id ? id->table.GetPhysicalDeviceSurfacePresentModesKHR : nullptr;
    if (fn && surface) {
        uint32_t n = 0;
        if (fn(md.phys_a, surface, &n, nullptr) == VK_SUCCESS && n) {
            modes.resize(n);
            const VkResult r = fn(md.phys_a, surface, &n, modes.data());
            if (r == VK_SUCCESS || r == VK_INCOMPLETE) modes.resize(n);
            else modes.clear();
        }
    }
    return modes;
}

// The application's (or the copied) chain carries a maintenance1 mode list / scaling info / per-present mode info.
const VkBaseInStructure* find(const void* head, VkStructureType s) { return find_chain_node(head, s); }

// Shallow copy of the whole chain into the arena (every node walk_pnext let through has a known size), so that nodes can be
// edited without writing into the application's structures. nullptr with c.err set on out of memory; head unchanged when a
// node has an unknown size (nothing is edited then).
VkBaseOutStructure* copy_all(const void* head, UnwrapCtx& c, bool* ok) {
    *ok = true;
    VkBaseOutStructure* first = nullptr;
    VkBaseOutStructure* last = nullptr;
    for (auto* n = static_cast<const VkBaseInStructure*>(head); n; n = n->pNext) {
        VkBaseOutStructure* cp = copy_chain_node(n, c);
        if (!cp) {
            *ok = false;
            return nullptr;
        }
        cp->pNext = nullptr;
        if (last) last->pNext = cp;
        else first = cp;
        last = cp;
    }
    return first;
}

VkBaseOutStructure* find_out(VkBaseOutStructure* head, VkStructureType s) {
    for (; head; head = head->pNext)
        if (head->sType == s) return head;
    return nullptr;
}

// VkSwapchainPresentScalingCreateInfo: is the application's scaling valid for `mode` on this surface? (true when no
// scaling is asked for, false when the capabilities cannot be queried)
bool scaling_ok(MDev& md, VkSurfaceKHR surface, VkPresentModeKHR mode, const VkSwapchainPresentScalingCreateInfoKHR& s) {
    if (!s.scalingBehavior && !s.presentGravityX && !s.presentGravityY) return true;
    const InstanceData* id = md.inst ? md.inst->inst : nullptr;
    auto fn = id ? id->table.GetPhysicalDeviceSurfaceCapabilities2KHR : nullptr;
    if (!fn) return false;
    VkSurfacePresentModeKHR pm{VK_STRUCTURE_TYPE_SURFACE_PRESENT_MODE_KHR, nullptr, mode};
    const VkPhysicalDeviceSurfaceInfo2KHR info{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SURFACE_INFO_2_KHR, &pm, surface};
    VkSurfacePresentScalingCapabilitiesKHR sc{};
    sc.sType = VK_STRUCTURE_TYPE_SURFACE_PRESENT_SCALING_CAPABILITIES_KHR;
    VkSurfaceCapabilities2KHR caps{};
    caps.sType = VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_2_KHR;
    caps.pNext = &sc;
    if (fn(md.phys_a, &info, &caps) != VK_SUCCESS) return false;
    return scaling_valid(sc.supportedPresentScaling, sc.supportedPresentGravityX, sc.supportedPresentGravityY, s.scalingBehavior,
                         s.presentGravityX, s.presentGravityY);
}

void format_modes(const std::vector<VkPresentModeKHR>& m, char* out, size_t cap) {
    if (m.empty()) {
        std::snprintf(out, cap, "?");
        return;
    }
    size_t at = 0;
    out[0] = 0;
    for (size_t i = 0; i < m.size() && at + 1 < cap; ++i) {
        const int w = std::snprintf(out + at, cap - at, "%s%s", i ? "," : "", mode_name(m[i]));
        if (w < 0) break;
        at += static_cast<size_t>(w);
    }
}

}  // namespace

Knob knob_from(const Config& cfg) {
    const std::string v = cfg.get_string("WDB_VSYNC");
    bool ok = true;
    const Knob k = parse_knob(v, &ok);
    if (!ok) WDB_LOG_WARN("mirror: WDB_VSYNC='%s' is not app|off|on; using app", v.c_str());
    bool expected = false;
    if (g_knob_seen.compare_exchange_strong(expected, true)) g_knob.store(static_cast<uint8_t>(k), std::memory_order_relaxed);
    return k;
}

Plan edit_create(MDev& md, VkSwapchainCreateInfoKHR* a, const VkSwapchainCreateInfoKHR* app, UnwrapCtx& c) {
    Plan p;
    p.knob = md.inst ? static_cast<Knob>(md.inst->vsync) : Knob::App;
    p.requested = app->presentMode;
    p.d.used = app->presentMode;
    const bool app_list = find(app->pNext, VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_MODES_CREATE_INFO_KHR) != nullptr;
    const bool copy_list = a && find(a->pNext, VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_MODES_CREATE_INFO_KHR) != nullptr;
    p.list = !app_list ? "none" : copy_list ? "kept" : "stripped";
    if (p.knob == Knob::App || !a) return p;
    // The surface's modes (cached per surface): off decides by them; on forces FIFO, which every surface offers, and the
    // list is logged for the record (supported=).
    const std::vector<VkPresentModeKHR> modes = surface_modes(md, a->surface);
    format_modes(modes, p.supported, sizeof p.supported);
    p.d = decide(p.knob, app->presentMode, modes.data(), static_cast<uint32_t>(modes.size()));
    if (p.d.reason != Reason::Forced && p.d.reason != Reason::FallbackMailbox) return p;
    // maintenance1 (only reachable if the extension policy ever lets the structures through: walk_pnext strips them today)
    if (copy_list) {
        bool ok = true;
        VkBaseOutStructure* head = copy_all(a->pNext, c, &ok);
        if (!ok || !c.ok()) {
            if (!c.ok()) return p;  // out of memory: the create fails with c.err
            p.d = Decision{app->presentMode, Reason::KeptApp, true};
            return p;
        }
        if (auto* s = reinterpret_cast<VkSwapchainPresentScalingCreateInfoKHR*>(find_out(head, VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_SCALING_CREATE_INFO_KHR))) {
            if (!scaling_ok(md, a->surface, p.d.used, *s)) {
                p.d = Decision{app->presentMode, Reason::KeptApp, true};
                return p;
            }
        }
        auto* l = reinterpret_cast<VkSwapchainPresentModesCreateInfoKHR*>(find_out(head, VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_MODES_CREATE_INFO_KHR));
        VkPresentModeKHR* one = c.alloc<VkPresentModeKHR>(1);
        if (!one) return p;
        l->presentModeCount = rewrite_mode_list(p.d.used, one);
        l->pPresentModes = one;
        a->pNext = head;
        p.list = "rewritten";
    }
    a->presentMode = p.d.used;
    return p;
}

void log_create(const Plan& p, VkResult r, uint64_t app_sc) {
    char sc[32];
    if (r == VK_SUCCESS) std::snprintf(sc, sizeof sc, "0x%llx", static_cast<unsigned long long>(app_sc));
    else std::snprintf(sc, sizeof sc, "-");
    const char* fmt = "MIRROR_VSYNC sc=%s res=%d knob=%s requested=%s used=%s why=%s supported=%s list=%s";
    if (p.d.warn)
        WDB_LOG_WARN(fmt, sc, static_cast<int>(r), to_string(p.knob), mode_name(p.requested), mode_name(p.d.used), to_string(p.d.reason),
                     p.supported, p.list);
    else
        WDB_LOG_INFO(fmt, sc, static_cast<int>(r), to_string(p.knob), mode_name(p.requested), mode_name(p.d.used), to_string(p.d.reason),
                     p.supported, p.list);
}

void edit_present(MDev& md, VkPresentInfoKHR* a, const VkPresentInfoKHR* app, UnwrapCtx& c) {
    if (!md.inst || static_cast<Knob>(md.inst->vsync) == Knob::App || !app || !a) return;
    const auto* in = reinterpret_cast<const VkSwapchainPresentModeInfoKHR*>(find(app->pNext, VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_MODE_INFO_KHR));
    if (!in || !in->pPresentModes) return;
    // The modes each swapchain must keep: its forced mode (SwapchainExt::vsync_forced), else the application's entry.
    const uint32_t n = std::min(in->swapchainCount, app->swapchainCount);
    VkPresentModeKHR* out = c.alloc<VkPresentModeKHR>(n ? n : 1);
    if (!out) return;
    uint32_t changed = 0;
    for (uint32_t i = 0; i < n; ++i) {
        out[i] = in->pPresentModes[i];
        Wrapped* w = app->pSwapchains ? checked(app->pSwapchains[i]) : nullptr;
        auto* e = w ? static_cast<SwapchainExt*>(w->ext) : nullptr;
        if (e && e->vsync_forced && e->used_mode >= 0) changed += rewrite_present_modes(&in->pPresentModes[i], 1, static_cast<VkPresentModeKHR>(e->used_mode), &out[i]);
    }
    if (changed) g_present_rewrites.fetch_add(1, std::memory_order_relaxed);
    // The node reaches the driver only if walk_pnext let it through (the extension policy strips it today): rewrite that copy.
    if (!find(a->pNext, VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_MODE_INFO_KHR)) return;
    bool ok = true;
    VkBaseOutStructure* head = copy_all(a->pNext, c, &ok);
    if (!ok) return;
    auto* m = reinterpret_cast<VkSwapchainPresentModeInfoKHR*>(find_out(head, VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_MODE_INFO_KHR));
    m->swapchainCount = n;
    m->pPresentModes = out;
    a->pNext = head;
}

uint64_t present_rewrites() { return g_present_rewrites.load(std::memory_order_relaxed); }

const char* knob_name() { return to_string(static_cast<Knob>(g_knob.load(std::memory_order_relaxed))); }

int32_t used_mode(VkSwapchainKHR app_sc) {
    Wrapped* w = checked(app_sc);
    auto* e = w ? static_cast<SwapchainExt*>(w->ext) : nullptr;
    return e ? e->used_mode : -1;
}

void recon_mode_note(const Config& cfg) {
    static std::atomic<bool> once{false};
    if (!cfg.is_set("WDB_VSYNC") || cfg.get_string("WDB_VSYNC").empty()) return;
    if (once.exchange(true)) return;
    WDB_LOG_INFO("MIRROR_VSYNC sc=- res=0 knob=%s requested=- used=- why=not_applied_recon supported=- list=none (WDB_VSYNC acts in mirror and afr "
                 "mode only: in recon mode the swapchain is the next layer's)",
                 cfg.get_string("WDB_VSYNC").c_str());
}

}  // namespace wdb::mirror::vsync
