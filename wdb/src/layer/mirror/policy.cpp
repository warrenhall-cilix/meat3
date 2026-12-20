#include "layer/mirror/policy.h"

#include <algorithm>
#include <array>
#include <cstring>

#include "generated/mirror_cmds.h"
#include "generated/mirror_policy.h"

namespace wdb::mirror {
namespace {

bool csv_has(const char* csv, const std::vector<std::string>& set) {
    if (!csv || !*csv) return false;
    const char* p = csv;
    while (*p) {
        const char* e = std::strchr(p, ',');
        const size_t n = e ? static_cast<size_t>(e - p) : std::strlen(p);
        for (const std::string& s : set)
            if (s.size() == n && std::memcmp(s.data(), p, n) == 0) return true;
        if (!e) break;
        p = e + 1;
    }
    return false;
}

}  // namespace

Route route_instance_proc(const char* name) {
    if (!name) return {};
    if (PFN_vkVoidFunction fn = find_mirror_cmd(name, nullptr, nullptr)) return {RouteKind::Mirror, fn};
    if (is_instance_level_cmd(name)) return {RouteKind::Passthrough, nullptr};
    return {};
}

Route route_device_proc(const char* name, uint32_t api_version, const std::vector<std::string>& app_enabled_exts) {
    if (!name || is_instance_level_cmd(name)) return {};  // GetDeviceProcAddr never returns instance-level commands
    uint32_t core = 0;
    const char* exts = nullptr;
    PFN_vkVoidFunction fn = find_mirror_cmd(name, &core, &exts);
    if (!fn) return {};
    const bool by_core = core != 0 && api_version >= core;
    if (!by_core && !csv_has(exts, app_enabled_exts)) return {};
    return {RouteKind::Mirror, fn};
}

bool ext_visible_to_app(const char* name) { return mirror_ext_visibility(name) == ExtVisibility::App; }

const HideSet& mirror_hide_set() {
    static const HideSet* h = [] {
        std::vector<std::string> tokens{"sparse"};
        for (size_t i = 0; i < kMirrorExtCount; ++i)
            if (kMirrorExts[i].vis != ExtVisibility::App) tokens.emplace_back(kMirrorExts[i].name);
        return new HideSet(make_hide_set(tokens));  // leaked: queried from application threads at any time
    }();
    return *h;
}

const HideSet& mirror_hide_set_sparse_shown() {
    static const HideSet* h = [] {
        auto* c = new HideSet(mirror_hide_set());  // leaked, as mirror_hide_set
        c->sparse = false;
        return c;
    }();
    return *h;
}

void clear_core_hidden_features(VkPhysicalDeviceFeatures2* f2) {
    if (!f2) return;
    auto* s = static_cast<VkBaseOutStructure*>(f2->pNext);
    for (int i = 0; s && i < 64; ++i, s = s->pNext) {
        switch (s->sType) {
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROTECTED_MEMORY_FEATURES:
                reinterpret_cast<VkPhysicalDeviceProtectedMemoryFeatures*>(s)->protectedMemory = VK_FALSE;
                break;
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES:
                reinterpret_cast<VkPhysicalDeviceVulkan11Features*>(s)->protectedMemory = VK_FALSE;
                break;
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_FEATURES:
                reinterpret_cast<VkPhysicalDeviceVulkan14Features*>(s)->hostImageCopy = VK_FALSE;
                break;
            default: break;
        }
    }
}

namespace {
// One card seen through two ICDs: same PCI address, else same deviceUUID. Kept here rather than icd.cpp's
// same_physical_device so policy.cpp links without the bring-up library (the record-cost bench).
bool same_card(const DeviceIdentity& a, const DeviceIdentity& b) {
    if (a.has_pci && b.has_pci) return a.bdf == b.bdf;
    if (a.has_id && b.has_id) return a.device_uuid == b.device_uuid;
    return false;
}
}  // namespace

GpuAChoice choose_gpu_a(const std::vector<DeviceIdentity>& devices, const std::vector<PciGpu>& gpus, const std::string& spec_in) {
    GpuAChoice r;
    // Whitespace only counts as unset; parse_bdf ignores surrounding whitespace.
    const bool unset = spec_in.find_first_not_of(" \t\r\n") == std::string::npos;
    const std::string& spec = spec_in;
    if (devices.empty()) {
        r.error = "no physical device";
        return r;
    }
    if (!unset) {
        std::optional<Bdf> want = parse_bdf(spec);
        if (!want) {
            r.error = "WDB_GPU_A='" + spec + "' is not a PCI address";
            return r;
        }
        r.how = "knob";
        // Matched against the Vulkan PCI bus info, which needs no sysfs (containers).
        for (size_t i = 0; i < devices.size(); ++i)
            if (devices[i].has_pci && devices[i].bdf == *want) {
                r.index = i;
                return r;
            }
        r.error = "WDB_GPU_A=" + spec + " matches no physical device";
        return r;
    }
    // The boot_vga device's index among `devices`, if sysfs names one and Vulkan reports its address.
    std::optional<size_t> boot;
    for (const PciGpu& g : gpus) {
        if (!g.boot_vga) continue;
        for (size_t i = 0; i < devices.size() && !boot; ++i)
            if (devices[i].has_pci && devices[i].bdf == g.addr) boot = i;
        break;
    }
    // Distinct discrete devices, first enumeration of each (the loader's ICD order).
    std::vector<size_t> disc;
    for (size_t i = 0; i < devices.size(); ++i) {
        if (devices[i].device_type != VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) continue;
        bool dup = false;
        for (size_t k : disc) dup = dup || same_card(devices[k], devices[i]);
        if (!dup) disc.push_back(i);
    }
    for (size_t k : disc) {
        const DeviceIdentity& d = devices[k];
        r.candidates += (r.candidates.empty() ? "" : ",") + (d.has_pci ? format_bdf(d.bdf) : "#" + std::to_string(k));
    }
    if (disc.size() == 1) {
        r.index = disc[0];
        r.how = "only_discrete";
        return r;
    }
    if (disc.size() > 1) {
        r.ambiguous = true;
        // Ruling 53, the one order every tool uses: the discrete card with the most connected display connectors;
        // then the boot display device; then the lowest PCI address. Devices without PCI information have no
        // connectors, are never boot_vga and sort last, in enumeration order.
        auto conns = [&](size_t k) {
            const DeviceIdentity& d = devices[k];
            if (!d.has_pci) return 0;
            for (const PciGpu& g : gpus)
                if (g.addr == d.bdf) return g.connectors;
            return 0;
        };
        auto is_boot = [&](size_t k) { return boot && same_card(devices[k], devices[*boot]); };
        for (size_t k : disc) {
            r.connectors += (r.connectors.empty() ? "" : ",") +
                            (devices[k].has_pci ? format_bdf(devices[k].bdf) : "#" + std::to_string(k)) + ":" + std::to_string(conns(k));
        }
        int most = 0;
        for (size_t k : disc) most = std::max(most, conns(k));
        std::vector<size_t> pool;
        for (size_t k : disc)
            if (conns(k) == most) pool.push_back(k);
        if (most > 0 && pool.size() == 1) {
            r.index = pool[0];
            r.how = "connected_display";
            r.ambiguous = false;
            return r;
        }
        if (most == 0) pool = disc;  // nobody drives a display: the boot rule sees every candidate
        for (size_t k : pool)
            if (is_boot(k)) {
                r.index = k;
                r.how = "boot_vga_discrete";
                return r;
            }
        // Lowest PCI address; devices without PCI information sort last, in enumeration order.
        auto key = [&](size_t k) {
            const DeviceIdentity& d = devices[k];
            return d.has_pci ? std::array<int, 5>{0, d.bdf.domain, d.bdf.bus, d.bdf.device, d.bdf.function}
                             : std::array<int, 5>{1, static_cast<int>(k), 0, 0, 0};
        };
        size_t best = pool[0];
        for (size_t k : pool)
            if (key(k) < key(best)) best = k;
        r.index = best;
        r.how = "first_discrete";
        return r;
    }
    if (boot) {
        r.index = *boot;
        r.how = "boot_vga";
        return r;
    }
    r.index = size_t{0};
    r.how = "first";
    return r;
}

std::optional<size_t> select_gpu_a(const std::vector<DeviceIdentity>& devices, const std::vector<PciGpu>& gpus,
                                   const std::string& spec, std::string* error) {
    GpuAChoice c = choose_gpu_a(devices, gpus, spec);
    if (!c.index && error) *error = c.error;
    return c.index;
}

}  // namespace wdb::mirror
