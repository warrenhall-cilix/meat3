// AFR Stage 2b, package P9 (DECISIONS 22 and 23): the layer's own queue on A for the deferred present's copy-in and real
// present. The pure decisions, no layer state: which queue family and index the layer takes at device creation, how the
// application's queue create infos are edited for it, how a swapchain's sharing is edited so that the queue may use its
// images, and whether a record is presented there. Includes Vulkan for the types only; unit-tested in
// tests/unit/test_afr_own_queue.cpp with fake device descriptions. Design and the as-built notes: docs/AFR.md 12.8.
#pragma once

#include <vulkan/vulkan_core.h>

#include <cstdint>
#include <optional>
#include <string_view>

namespace wdb::mirror::afr::ownq {

// WDB_AFR_PRESENT_QUEUE.
enum class Knob : uint8_t { Auto, App, Own };
inline const char* to_string(Knob k) {
    switch (k) {
        case Knob::Auto: return "auto";
        case Knob::App: return "app";
        case Knob::Own: return "own";
    }
    return "?";
}
inline std::optional<Knob> parse_knob(std::string_view v) {
    if (v == "auto") return Knob::Auto;
    if (v == "app") return Knob::App;
    if (v == "own") return Knob::Own;
    return std::nullopt;
}

// Ruling 46 (amending 22 and 34): `auto` resolves by device A's driver. RADV was measured to run a second queue family's copy
// and present beside the graphics backlog (present probe, 0.34 ms behind 28.6 ms; the GPU-bound sweep's on-screen alternation
// 454-2009 -> 27-119 per mille): `auto` asks for the own queue there. NVIDIA's proprietary driver was measured to serialise its
// queues (the RTX 5080 pair, ruling 45), and no other driver has been measured: `auto` stays `app` on them.
enum class Driver : uint8_t { Unknown, Radv, NvidiaProprietary, Other };
inline Driver classify_driver(bool has_driver, uint32_t driver_id) {
    if (!has_driver) return Driver::Unknown;
    if (driver_id == static_cast<uint32_t>(VK_DRIVER_ID_MESA_RADV)) return Driver::Radv;
    if (driver_id == static_cast<uint32_t>(VK_DRIVER_ID_NVIDIA_PROPRIETARY)) return Driver::NvidiaProprietary;
    return Driver::Other;
}
// What `auto` gives on `d` before the families are looked at: nullptr (go on and look for a family; a success then reports
// "auto_radv"), or the AFR_INIT present_queue_why of the driver rule that keeps it `app`.
inline const char* auto_driver_rule(Driver d) {
    switch (d) {
        case Driver::Radv: return nullptr;
        case Driver::NvidiaProprietary: return "auto_nvidia_serialised";
        case Driver::Other: return "auto_driver_unmeasured";
        case Driver::Unknown: return "auto_driver_unknown";
    }
    return "auto_driver_unknown";
}

// Ruling 50 (b), after the transport's rung is chosen (device creation took the queue already: the queue infos are edited
// before vkCreateDevice, the transport's self-test runs after it). `auto` keeps a queue it took on RADV only when A and B are
// one physical device or the chosen route does not block (`shared_rung`: dmabuf or hostptr, whose blocking test said
// `route_blocks` = 1 yes, 0 no, -1 not measured; memcpy shares no memory and never blocks). Returns the AFR_INIT
// present_queue_why: "auto_radv" (one physical device: unchanged), "auto_radv_nonblocking" (two physical devices, a route
// that does not block) or, when the deferred present stays on the application's queue, "auto_route_blocks" /
// "auto_route_unmeasured". `keep` says which. Knob own / app: not consulted (the caller passes only auto).
inline const char* auto_route_rule(bool two_phys, bool shared_rung, int route_blocks, bool* keep) {
    *keep = true;
    if (!two_phys) return "auto_radv";
    if (!shared_rung || route_blocks == 0) return "auto_radv_nonblocking";
    *keep = false;
    return route_blocks > 0 ? "auto_route_blocks" : "auto_route_unmeasured";
}

// How the layer gets its queue: a queue create info of its own (the application asked for none of that family), one more
// queue in the application's info of that family, or the application's last queue of that family shared under its A-queue
// mutex (the application asked for every queue of the family).
enum class How : uint8_t { None, NewInfo, ExtraIndex, Shared };
inline const char* to_string(How h) {
    switch (h) {
        case How::None: return "-";
        case How::NewInfo: return "new";
        case How::ExtraIndex: return "extra_index";
        case How::Shared: return "shared";
    }
    return "?";
}

// One queue family of A as vkGetPhysicalDeviceQueueFamilyProperties reports it.
struct Family {
    VkQueueFlags flags = 0;
    uint32_t count = 0;
};

struct Choice {
    bool own = false;                     // the layer takes a queue (family, index) at device creation
    How how = How::None;
    uint32_t family = UINT32_MAX, index = 0;
    uint32_t present_family = UINT32_MAX; // the family the application is taken to present on (its first graphics family)
    const char* why = "knob";             // own: "ok" (knob own) or "auto_radv" (ruling 46); else why not (AFR_INIT present_queue_why)
};

// The family the application presents on, as far as device creation can tell: its first family with GRAPHICS, else its
// first family. Protected queue infos are left out (the layer never presents on a protected queue).
inline uint32_t app_present_family(const Family* fam, uint32_t nfam, const VkDeviceQueueCreateInfo* app, uint32_t napp) {
    uint32_t first = UINT32_MAX;
    for (uint32_t i = 0; i < napp; ++i) {
        const VkDeviceQueueCreateInfo& q = app[i];
        if (q.flags != 0 || q.queueCount == 0 || q.queueFamilyIndex >= nfam) continue;
        if (first == UINT32_MAX) first = q.queueFamilyIndex;
        if (fam[q.queueFamilyIndex].flags & VK_QUEUE_GRAPHICS_BIT) return q.queueFamilyIndex;
    }
    return first;
}

// Queues of `f` the application asked for (its unprotected info; there is at most one per family and flags), and whether
// it has a protected info for `f` as well.
inline uint32_t app_count(const VkDeviceQueueCreateInfo* app, uint32_t napp, uint32_t f, bool* protected_info) {
    uint32_t c = 0;
    *protected_info = false;
    for (uint32_t i = 0; i < napp; ++i) {
        if (app[i].queueFamilyIndex != f) continue;
        if (app[i].flags != 0) *protected_info = true;
        else c += app[i].queueCount;
    }
    return c;
}

// The decision at device creation. `deferred`: a deferred present can exist on this device (afr mode, exec=owner, depth > 0):
// without one there is nothing to present on the queue. `same_family_test` (WDB_TEST_AFR_OWN_SAME_FAMILY): the bench's
// stand-in, only the application's present family is a candidate (a second queue of it when the driver has one, else the
// application's own queue shared), and the knob's `auto` is not consulted (the test sets `own`).
// `driver`: device A's driver (classify_driver), consulted by `auto` only (ruling 46).
// Candidates: any family other than the present family that can copy (GRAPHICS or COMPUTE imply transfer), with at least
// one queue, without a protected info of the application's. Preferred: compute without graphics (async compute: RADV's
// family 1), then transfer only, then another graphics family; within that a free index before a shared one; then the
// lower family index.
inline Choice choose(Knob knob, Driver driver, bool deferred, bool same_family_test, const Family* fam, uint32_t nfam,
                     const VkDeviceQueueCreateInfo* app, uint32_t napp) {
    Choice c;
    c.present_family = app_present_family(fam, nfam, app, napp);
    if (knob == Knob::App) return c.why = "knob", c;
    if (knob == Knob::Auto)
        if (const char* rule = auto_driver_rule(driver)) return c.why = rule, c;
    if (!deferred) return c.why = "no_deferred_present", c;
    if (c.present_family == UINT32_MAX) return c.why = "no_app_queue", c;
    constexpr VkQueueFlags kCopy = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT;
    uint32_t best = UINT32_MAX, best_key = UINT32_MAX;
    bool saw_protected = false;
    for (uint32_t f = 0; f < nfam; ++f) {
        if (same_family_test ? f != c.present_family : f == c.present_family) continue;
        if (!(fam[f].flags & kCopy) || fam[f].count == 0) continue;
        bool prot = false;
        const uint32_t used = app_count(app, napp, f, &prot);
        if (prot) {
            saw_protected = true;
            continue;
        }
        const VkQueueFlags fl = fam[f].flags;
        const uint32_t rank = !(fl & VK_QUEUE_GRAPHICS_BIT) && (fl & VK_QUEUE_COMPUTE_BIT) ? 0u : !(fl & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) ? 1u : 2u;
        const uint32_t key = rank * 2 + (used >= fam[f].count ? 1u : 0u);
        if (key < best_key) best_key = key, best = f;
    }
    if (best == UINT32_MAX) return c.why = saw_protected ? "family_protected" : same_family_test ? "no_queue" : "no_second_family", c;
    bool prot = false;
    const uint32_t used = app_count(app, napp, best, &prot);
    c.own = true;
    c.family = best;
    if (used == 0) c.how = How::NewInfo, c.index = 0;
    else if (used < fam[best].count) c.how = How::ExtraIndex, c.index = used;
    else c.how = How::Shared, c.index = used - 1;
    c.why = knob == Knob::Auto ? "auto_radv" : "ok";
    return c;
}

// The queue create infos A gets: the application's, with the layer's queue added as `c` says. `out` holds napp + 1 infos,
// `prio` at least the family's queue count (the priorities of an extended info: the application's, then 1.0 for the layer's
// queue). Returns the number of infos written; 0 when `prio` is too small (the caller then keeps the application's infos
// and takes no queue). A Shared or None choice copies the application's infos unchanged.
inline uint32_t edit_queue_infos(const VkDeviceQueueCreateInfo* app, uint32_t napp, const Choice& c, VkDeviceQueueCreateInfo* out, float* prio,
                                 uint32_t prio_cap) {
    for (uint32_t i = 0; i < napp; ++i) out[i] = app[i];
    if (!c.own) return napp;
    if (c.how == How::NewInfo) {
        if (prio_cap < 1) return 0;
        prio[0] = 1.0f;
        out[napp] = VkDeviceQueueCreateInfo{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, c.family, 1, prio};
        return napp + 1;
    }
    if (c.how == How::ExtraIndex) {
        for (uint32_t i = 0; i < napp; ++i) {
            if (out[i].queueFamilyIndex != c.family || out[i].flags != 0) continue;
            const uint32_t n = out[i].queueCount;
            if (n + 1 > prio_cap || !out[i].pQueuePriorities) return 0;
            for (uint32_t k = 0; k < n; ++k) prio[k] = out[i].pQueuePriorities[k];
            prio[n] = 1.0f;
            out[i].queueCount = n + 1;
            out[i].pQueuePriorities = prio;
            return napp;
        }
        return 0;
    }
    return napp;
}

// ---- the swapchain ------------------------------------------------------------------------------------------------------

inline constexpr uint32_t kMaxShareFamilies = 16;

// What A's swapchain is created with so that the layer's queue may copy into and present its images. EXCLUSIVE becomes
// CONCURRENT over every family the device was created with (the application's) plus the layer's: the application may use
// the images from any of its families, and an EXCLUSIVE swapchain with the image changing family on every deferred frame
// would need an ownership transfer per frame (and per A frame presented from the layer's queue). A CONCURRENT one gets the
// layer's family added when it lacks it. `ok` false: the swapchain's records stay on the application's queue.
struct Sharing {
    VkSharingMode mode = VK_SHARING_MODE_EXCLUSIVE;
    uint32_t n = 0;
    uint32_t fam[kMaxShareFamilies] = {};
    bool changed = false;
    bool ok = false;
    const char* edit = "none";  // none | exclusive_to_concurrent | added_family
    const char* why = "ok";     // ok | surface_unsupported | too_many_families
};
inline Sharing plan_sharing(VkSharingMode app_mode, const uint32_t* app_fams, uint32_t napp_f, const uint32_t* dev_fams, uint32_t ndev, uint32_t own_family,
                            bool surface_ok) {
    Sharing s;
    s.mode = app_mode;
    auto add = [&](uint32_t f) {
        for (uint32_t i = 0; i < s.n; ++i)
            if (s.fam[i] == f) return true;
        if (s.n == kMaxShareFamilies) return false;
        s.fam[s.n++] = f;
        return true;
    };
    const bool concurrent = app_mode == VK_SHARING_MODE_CONCURRENT && app_fams && napp_f;
    if (concurrent)
        for (uint32_t i = 0; i < napp_f; ++i)
            if (!add(app_fams[i])) return s.why = "too_many_families", s;
    if (!surface_ok) return s.why = "surface_unsupported", s;
    if (concurrent) {
        const uint32_t before = s.n;
        if (!add(own_family)) return s.why = "too_many_families", s;
        s.changed = s.n != before;
        s.edit = s.changed ? "added_family" : "none";
        s.ok = true;
        return s;
    }
    for (uint32_t i = 0; i < ndev; ++i)
        if (!add(dev_fams[i])) return s.n = 0, s.why = "too_many_families", s;
    if (!add(own_family)) return s.n = 0, s.why = "too_many_families", s;
    if (s.n < 2) {  // the layer's queue is of the application's only family (the bench's same-family stand-in): nothing to share
        s.n = 0;
        s.ok = true;
        return s;
    }
    s.mode = VK_SHARING_MODE_CONCURRENT;
    s.changed = true;
    s.edit = "exclusive_to_concurrent";
    s.ok = true;
    return s;
}

// A record goes to the layer's queue when the device has one, every swapchain of the present was made usable from it, and the
// application did not present on that very queue (production: then the order of ruling 23 would run on the application's
// queue, the worst variant of the pacing study; the same-family test runs it there on purpose).
inline bool use_own(bool dev_own, bool all_swapchains_ok, bool app_queue_is_own, bool same_family_test) {
    return dev_own && all_swapchains_ok && (!app_queue_is_own || same_family_test);
}

}  // namespace wdb::mirror::afr::ownq
