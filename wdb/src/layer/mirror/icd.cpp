// Mirror mode, device B bring-up. See icd.h.

#include "layer/mirror/icd.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <vector>

#include "common/log.h"
#include "layer/mirror/chaos.h"
#include "layer/mirror/hetero.h"
#include "layer/mirror/icd_manifest.h"

#if defined(__linux__)
#include <dirent.h>
#include <dlfcn.h>
#include <elf.h>
#include <link.h>
#include <unistd.h>
#endif

namespace wdb::mirror {

namespace {

std::string lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string hex_bytes(const uint8_t* p, size_t n) {
    static const char* d = "0123456789abcdef";
    std::string s;
    for (size_t i = 0; i < n; ++i) {
        s += d[p[i] >> 4];
        s += d[p[i] & 15];
    }
    return s;
}

std::string hex_uuid(const std::array<uint8_t, 16>& u) { return hex_bytes(u.data(), u.size()); }

std::string hexs(uint64_t v) {
    char b[32];
    snprintf(b, sizeof b, "0x%llx", static_cast<unsigned long long>(v));
    return b;
}

// ---- stub loader dispatch ------------------------------------------------------------------------

constexpr size_t kStubSlots = 2048;  // more than any dispatch table the loader keeps per object

[[noreturn]] void trap_loader_call() {
    // Reached only if something calls through the loader dispatch table of a B object: there is no loader.
    fprintf(stderr, "wdb: call through the stub loader dispatch of an ICD object (bug)\n");
    abort();
}

using StubFn = void (*)();
StubFn g_stub_table[kStubSlots];
void* stub_dispatch() {
    static const bool init = [] {
        for (StubFn& f : g_stub_table) f = reinterpret_cast<StubFn>(&trap_loader_call);
        return true;
    }();
    (void)init;
    return static_cast<void*>(g_stub_table);
}

}  // namespace

void prepare_icd_dispatchable(void* obj) {
    if (obj) *static_cast<void**>(obj) = stub_dispatch();  // == loader_set_dispatch(obj, stub), see icd.h
}

bool is_icd_dispatchable_prepared(const void* obj) {
    return obj && *static_cast<void* const*>(obj) == static_cast<void*>(g_stub_table);
}

// ---- small pure helpers --------------------------------------------------------------------------

std::optional<IsolationMode> parse_isolation(const std::string& s) {
    std::string t = lower(trim(s));
    if (t.empty() || t == "none") return IsolationMode::None;
    if (t == "got") return IsolationMode::Got;
    if (t == "dlmopen") return IsolationMode::Dlmopen;
    return std::nullopt;
}

const char* to_string(IsolationMode m) {
    switch (m) {
        case IsolationMode::None: return "none";
        case IsolationMode::Got: return "got";
        case IsolationMode::Dlmopen: return "dlmopen";
    }
    return "?";
}

const char* to_string(IcdError e) {
    switch (e) {
        case IcdError::None: return "none";
        case IcdError::NotImplemented: return "not_implemented";
        case IcdError::NoIcd: return "no_icd";
        case IcdError::NoMatchingIcd: return "no_matching_icd";
        case IcdError::BadGpuBSpec: return "bad_gpu_b_spec";
        case IcdError::GpuBNotFound: return "gpu_b_not_found";
        case IcdError::NoSecondDevice: return "no_second_device";
        case IcdError::IdentityMismatch: return "identity_mismatch";
        case IcdError::InstanceFailed: return "instance_failed";
        case IcdError::DeviceFailed: return "device_failed";
        case IcdError::BadInput: return "bad_input";
        case IcdError::ChaosNoB: return "chaos_no_b";
        case IcdError::ChaosAmbiguousB: return "chaos_ambiguous_b";
        case IcdError::ChaosAIntegrated: return "chaos_a_integrated";
        case IcdError::ChaosConflict: return "chaos_conflict";
    }
    return "?";
}

IcdConfig IcdConfig::from_config(const Config& cfg) {
    IcdConfig c;
    c.gpu_b_spec = trim(cfg.get_string("WDB_GPU_B"));
    c.same_device = cfg.get_bool("WDB_TEST_SAME_DEVICE", false);
    std::optional<IsolationMode> m = parse_isolation(cfg.get_string("WDB_TEST_ISOLATE"));
    if (m) c.isolation = *m;
    else c.bad_isolation = cfg.get_string("WDB_TEST_ISOLATE");
    c.chaos = cfg.get_bool("WDB_TEST_CHAOS", false);
    c.gpu_a_spec = trim(cfg.get_string("WDB_GPU_A"));
    return c;
}

bool same_physical_device(const DeviceIdentity& a, const DeviceIdentity& b) {
    if (a.has_pci && b.has_pci) return a.bdf == b.bdf;
    if (a.has_id && b.has_id) return a.device_uuid == b.device_uuid;
    return a.vendor_id == b.vendor_id && a.device_id == b.device_id && a.driver_version == b.driver_version &&
           a.name == b.name;
}

namespace {

// Does `d` enumerate the same physical device as A? PCI address, else deviceUUID, else ids.
bool is_a_device(const DeviceIdentity& d, const DeviceIdentity& a) { return same_physical_device(a, d); }

bool driver_matches(const DeviceIdentity& d, const DeviceIdentity& a) {
    if (d.vendor_id != a.vendor_id) return false;
    if (a.has_driver && d.has_driver && a.driver_id != d.driver_id) return false;
    if (a.has_id && d.has_id && a.driver_uuid != d.driver_uuid) return false;
    return true;
}

IcdStatus err(IcdError code, std::string detail, VkResult vk = VK_SUCCESS) {
    IcdStatus s;
    s.code = code;
    s.vk = vk;
    s.detail = std::move(detail);
    return s;
}

}  // namespace

IcdSelection select_icd(const std::vector<IcdRecord>& icds, const DeviceIdentity& a) {
    IcdSelection best;
    int best_rank = 0;
    for (size_t i = 0; i < icds.size(); ++i) {
        int rank = 0;
        size_t dev = 0;
        std::string how;
        for (size_t j = 0; j < icds[i].devices.size(); ++j) {
            const DeviceIdentity& d = icds[i].devices[j];
            if (!driver_matches(d, a)) continue;
            if (is_a_device(d, a)) {
                rank = 2;
                dev = j;
                how = (a.has_pci && d.has_pci) ? "bdf" : (a.has_id && d.has_id) ? "deviceUUID" : "ids";
                break;
            }
            if (rank == 0) {
                rank = 1;
                dev = j;
                how = "driver";
            }
        }
        if (rank > best_rank) {
            best_rank = rank;
            best.icd = i;
            best.device = dev;
            best.how = how;
        }
    }
    if (best_rank == 0) {
        std::string d = "no ICD matches A (driverID=" + std::to_string(a.driver_id) + " vendor=" + hexs(a.vendor_id) +
                        "); candidates:";
        for (const IcdRecord& r : icds) d += " " + r.path;
        best.status = err(IcdError::NoMatchingIcd, d);
    }
    return best;
}

BSelection select_b(const std::vector<DeviceIdentity>& devices, const DeviceIdentity& a, const std::string& gpu_b_spec,
                    bool same_device) {
    BSelection r;
    if (!trim(gpu_b_spec).empty()) {
        std::optional<Bdf> want = parse_bdf(gpu_b_spec);
        if (!want) {
            r.status = err(IcdError::BadGpuBSpec, "WDB_GPU_B='" + gpu_b_spec + "' is not a PCI address (DDDD:BB:DD.F)");
            return r;
        }
        for (size_t i = 0; i < devices.size(); ++i) {
            const DeviceIdentity& d = devices[i];
            if (d.has_pci && bdf_matches(*want, d.bdf.domain, d.bdf.bus, d.bdf.device, d.bdf.function)) {
                // Two cards: never the same card twice. Only WDB_TEST_SAME_DEVICE=1 asks for one card as both A and B; without it a
                // WDB_GPU_B left over from another launch line (WDB_GPU_A changed, B not) would silently run one card as both.
                if (!same_device && is_a_device(d, a)) {
                    r.status = err(IcdError::NoSecondDevice, "WDB_GPU_B=" + format_bdf(*want) +
                                                                 " names device A itself (A and B must be two cards; WDB_TEST_SAME_DEVICE=1 runs one card as both)");
                    return r;
                }
                r.device = i;
                r.how = "bdf";
                return r;
            }
        }
        bool any_pci = std::any_of(devices.begin(), devices.end(), [](const DeviceIdentity& d) { return d.has_pci; });
        r.status = err(IcdError::GpuBNotFound, "WDB_GPU_B=" + format_bdf(*want) + " matches no physical device of the ICD (" +
                                                   std::to_string(devices.size()) + " device(s)" +
                                                   (any_pci ? "" : ", none reports PCI bus info") + ")");
        return r;
    }
    if (same_device) {
        if (a.has_pci) {
            for (size_t i = 0; i < devices.size(); ++i)
                if (devices[i].has_pci && devices[i].bdf == a.bdf) {
                    r.device = i;
                    r.how = "same-device-bdf";
                    return r;
                }
        }
        for (size_t i = 0; i < devices.size(); ++i)
            if (is_a_device(devices[i], a)) {
                r.device = i;
                r.how = "same-device-uuid";
                return r;
            }
        r.status = err(IcdError::NoSecondDevice, "WDB_TEST_SAME_DEVICE=1 but the ICD does not enumerate A");
        return r;
    }
    for (size_t i = 0; i < devices.size(); ++i) {
        const DeviceIdentity& d = devices[i];
        if (is_a_device(d, a)) continue;
        if (d.device_id == a.device_id && d.driver_version == a.driver_version) {
            r.device = i;
            r.how = "rule";
            return r;
        }
    }
    r.status = err(IcdError::NoSecondDevice, "no physical device other than A with the same deviceID and driverVersion (" +
                                                 std::to_string(devices.size()) + " device(s) enumerated)");
    return r;
}

bool heap_size_tolerated(uint64_t a, uint64_t b) {
    if (a == b) return true;
    const uint64_t hi = a > b ? a : b, lo = a > b ? b : a;
    return (hi - lo) * 1000 <= hi * kHeapSizeTolerancePm;
}

std::string compare_identity(const DeviceIdentity& a, const DeviceIdentity& b, std::string* tolerated) {
    std::vector<std::string> d, tol;
    auto num = [&](const char* n, uint64_t x, uint64_t y) {
        if (x != y) d.push_back(std::string(n) + "(" + hexs(x) + "!=" + hexs(y) + ")");
    };
    num("deviceID", a.device_id, b.device_id);
    num("vendorID", a.vendor_id, b.vendor_id);
    num("driverVersion", a.driver_version, b.driver_version);
    if (a.has_id && b.has_id && a.driver_uuid != b.driver_uuid) d.push_back("driverUUID");
    if (a.mem_types.size() != b.mem_types.size() || a.heaps.size() != b.heaps.size()) {
        d.push_back("memory(types=" + std::to_string(a.mem_types.size()) + "/" + std::to_string(b.mem_types.size()) +
                    ",heaps=" + std::to_string(a.heaps.size()) + "/" + std::to_string(b.heaps.size()) + ")");
    } else {
        for (size_t i = 0; i < a.mem_types.size(); ++i)
            if (a.mem_types[i].flags != b.mem_types[i].flags || a.mem_types[i].heap != b.mem_types[i].heap)
                d.push_back("memtype" + std::to_string(i));
        for (size_t i = 0; i < a.heaps.size(); ++i)
            if (a.heaps[i].flags != b.heaps[i].flags || !heap_size_tolerated(a.heaps[i].size, b.heaps[i].size))
                d.push_back("memheap" + std::to_string(i));
            else if (a.heaps[i].size != b.heaps[i].size)
                tol.push_back("memheap" + std::to_string(i) + "_size(" + std::to_string(a.heaps[i].size) + "!=" +
                              std::to_string(b.heaps[i].size) + ")");
    }
    if (a.limits.size() != b.limits.size()) {
        d.push_back("limits(count)");
    } else {
        for (size_t i = 0; i < a.limits.size(); ++i) {
            if (std::strcmp(a.limits[i].name, b.limits[i].name) != 0) d.push_back("limits(order)");
            else if (a.limits[i].value != b.limits[i].value)
                d.push_back(std::string("limit:") + a.limits[i].name + "(" + std::to_string(a.limits[i].value) + "!=" +
                            std::to_string(b.limits[i].value) + ")");
        }
    }
    auto join = [](const std::vector<std::string>& v) {
        std::string s;
        for (const std::string& x : v) s += (s.empty() ? "" : ",") + x;
        return s;
    };
    if (tolerated) *tolerated = join(tol);
    if (d.empty()) return "ok";
    return join(d);
}

bool identity_diff_is_memory_only(const std::string& match) {
    if (match.empty() || match == "ok") return false;
    size_t i = 0;
    while (i < match.size()) {
        // Tokens are comma separated; "memory(types=a/b,heaps=c/d)" carries a comma inside its parentheses.
        size_t end = i;
        int depth = 0;
        while (end < match.size() && (depth > 0 || match[end] != ',')) {
            if (match[end] == '(') ++depth;
            else if (match[end] == ')') --depth;
            ++end;
        }
        const std::string tok = match.substr(i, end - i);
        if (tok.rfind("memory(", 0) != 0 && tok.rfind("memtype", 0) != 0 && tok.rfind("memheap", 0) != 0) return false;
        i = end + 1;
    }
    return true;
}

ChaosPlan resolve_chaos(bool chaos, bool same_device, IsolationMode isolation) {
    ChaosPlan p;
    if (!chaos) return p;
    p.conflict = same_device;
    p.active = !p.conflict;
    p.isolation_ignored = p.active && isolation == IsolationMode::Got;
    return p;
}

const char* device_type_name(uint32_t t) {
    switch (t) {
        case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU: return "discrete";
        case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: return "integrated";
        case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU: return "virtual";
        case VK_PHYSICAL_DEVICE_TYPE_CPU: return "cpu";
        default: return "other";
    }
}

std::string chaos_device_str(const DeviceIdentity& d) {
    std::string n = d.name.empty() ? "-" : d.name;
    for (char& c : n)
        if (std::isspace(static_cast<unsigned char>(c)) || c == ',' || c == '"') c = '_';
    return n + "," + (d.has_pci ? format_bdf(d.bdf) : std::string("-")) + "," + hexs(d.device_id) + "," + device_type_name(d.device_type);
}

BSelection select_b_chaos(const std::vector<DeviceIdentity>& devices, const DeviceIdentity& a, const std::string& gpu_b_spec) {
    if (!trim(gpu_b_spec).empty()) {
        // same_device=true only so select_b hands back A itself: the chaos error below names that case (ChaosNoB)
        BSelection r = select_b(devices, a, gpu_b_spec, true);
        if (!r.status.ok()) return r;
        if (is_a_device(devices[r.device], a)) {
            r.status = err(IcdError::ChaosNoB, "WDB_GPU_B=" + trim(gpu_b_spec) + " names device A itself");
            return r;
        }
        return r;
    }
    BSelection r;
    std::vector<size_t> cand;
    for (size_t i = 0; i < devices.size(); ++i)
        if (!is_a_device(devices[i], a)) cand.push_back(i);
    if (cand.empty()) {
        r.status = err(IcdError::ChaosNoB, "WDB_TEST_CHAOS=1 but the ICD enumerates no physical device other than A (" + std::to_string(devices.size()) +
                                               " device(s) enumerated)");
        return r;
    }
    if (cand.size() > 1) {
        std::string list;
        for (size_t i : cand) {
            const DeviceIdentity& d = devices[i];
            list += (list.empty() ? "" : ",") + (d.has_pci ? format_bdf(d.bdf) : "#" + std::to_string(i));
        }
        r.status = err(IcdError::ChaosAmbiguousB, "WDB_TEST_CHAOS=1: " + std::to_string(cand.size()) + " candidates for B, set WDB_GPU_B to one of: " + list);
        return r;
    }
    r.device = cand[0];
    r.how = "chaos-only";
    return r;
}

bool chaos_a_allowed(const DeviceIdentity& a, bool gpu_a_explicit, std::string* why) {
    if (gpu_a_explicit || a.device_type == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) return true;
    if (why) *why = "A is " + std::string(device_type_name(a.device_type)) + " (" + a.name + "); chaos mode needs a discrete A or an explicit WDB_GPU_A";
    return false;
}

bool is_wsi_instance_extension(const std::string& n) {
    static const char* const kPrefixes[] = {"VK_KHR_surface",           "VK_KHR_xcb_surface",         "VK_KHR_xlib_surface",
                                            "VK_KHR_wayland_surface",   "VK_KHR_win32_surface",       "VK_KHR_android_surface",
                                            "VK_KHR_display",           "VK_KHR_get_display_properties2",
                                            "VK_KHR_get_surface_capabilities2", "VK_KHR_surface_protected_capabilities",
                                            "VK_KHR_portability_enumeration", "VK_EXT_swapchain_colorspace",
                                            "VK_EXT_headless_surface",  "VK_EXT_directfb_surface",    "VK_EXT_acquire_xlib_display",
                                            "VK_EXT_acquire_drm_display", "VK_EXT_direct_mode_display", "VK_EXT_display_surface_counter",
                                            "VK_EXT_surface_maintenance1", "VK_EXT_metal_surface",    "VK_GOOGLE_surfaceless_query",
                                            "VK_MVK_", "VK_NN_", "VK_FUCHSIA_", "VK_GGP_", "VK_QNX_", "VK_OHOS_"};
    for (const char* p : kPrefixes)
        if (n.compare(0, std::strlen(p), p) == 0) return true;
    return false;
}

std::vector<std::string> filter_instance_extensions(const std::vector<std::string>& app,
                                                    const std::vector<std::string>& icd_supported) {
    std::vector<std::string> out;
    for (const std::string& e : app) {
        if (is_wsi_instance_extension(e)) continue;
        if (std::find(icd_supported.begin(), icd_supported.end(), e) == icd_supported.end()) continue;
        if (std::find(out.begin(), out.end(), e) != out.end()) continue;
        out.push_back(e);
    }
    return out;
}

std::string parse_build_id(const uint8_t* p, size_t len) {
    constexpr uint32_t kNtGnuBuildId = 3;
    size_t off = 0;
    auto rd = [&](size_t at) {
        uint32_t v;
        std::memcpy(&v, p + at, 4);
        return v;
    };
    while (off + 12 <= len) {
        uint32_t namesz = rd(off), descsz = rd(off + 4), type = rd(off + 8);
        size_t name_off = off + 12;
        size_t desc_off = name_off + ((static_cast<size_t>(namesz) + 3) & ~size_t{3});
        size_t next = desc_off + ((static_cast<size_t>(descsz) + 3) & ~size_t{3});
        if (desc_off > len || descsz > len - desc_off) return "";
        if (type == kNtGnuBuildId && namesz == 4 && std::memcmp(p + name_off, "GNU", 4) == 0)
            return hex_bytes(p + desc_off, descsz);
        if (next <= off) return "";
        off = next;
    }
    return "";
}

std::string format_mem_flags(uint32_t f) {
    static const struct {
        uint32_t bit;
        const char* n;
    } kBits[] = {{VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, "DL"},        {VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, "HV"},
                 {VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, "HC"},       {VK_MEMORY_PROPERTY_HOST_CACHED_BIT, "HCH"},
                 {VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT, "LAZY"},  {VK_MEMORY_PROPERTY_PROTECTED_BIT, "PROT"}};
    std::string s;
    for (const auto& b : kBits)
        if (f & b.bit) s += (s.empty() ? "" : "|") + std::string(b.n);
    return s.empty() ? "-" : s;
}

std::string driver_version_string(uint32_t vendor_id, bool has_driver, uint32_t driver_id, uint32_t v) {
    constexpr uint32_t kVendorNvidia = 0x10de;
    const bool nv = has_driver ? driver_id == static_cast<uint32_t>(VK_DRIVER_ID_NVIDIA_PROPRIETARY) : vendor_id == kVendorNvidia;
    char b[48];
    if (nv)
        snprintf(b, sizeof b, "%u.%u.%u.%u", v >> 22, (v >> 14) & 0xffu, (v >> 6) & 0xffu, v & 0x3fu);
    else
        snprintf(b, sizeof b, "%u.%u.%u", v >> 22, (v >> 12) & 0x3ffu, v & 0xfffu);
    return b;
}

std::vector<RenderFd> snapshot_render_fds() {
    std::vector<RenderFd> out;
#if defined(__linux__)
    DIR* d = opendir("/proc/self/fd");
    if (!d) return out;
    while (dirent* e = readdir(d)) {
        if (e->d_name[0] == '.') continue;
        char path[300], target[256];
        snprintf(path, sizeof path, "/proc/self/fd/%s", e->d_name);
        ssize_t n = readlink(path, target, sizeof target - 1);
        if (n <= 0) continue;
        target[n] = 0;
        if (std::strncmp(target, "/dev/dri/", 9) != 0) continue;
        out.push_back({std::atoi(e->d_name), target});
    }
    closedir(d);
#endif
    return out;
}

int count_new_fds(const std::vector<RenderFd>& before, const std::vector<RenderFd>& after) {
    int n = 0;
    for (const RenderFd& a : after) {
        bool found = std::any_of(before.begin(), before.end(), [&](const RenderFd& b) { return b.fd == a.fd && b.target == a.target; });
        if (!found) ++n;
    }
    return n;
}

// ---- Vulkan queries ------------------------------------------------------------------------------

namespace {

template <class F>
F get_fn(PFN_vkGetInstanceProcAddr gipa, VkInstance i, const char* name) {
    return reinterpret_cast<F>(gipa(i, name));
}

std::string cstr(const char* s, size_t cap) { return std::string(s, strnlen(s, cap)); }

}  // namespace

bool query_identity(PFN_vkGetInstanceProcAddr gipa, VkInstance inst, VkPhysicalDevice pd, DeviceIdentity* out,
                    VkPhysicalDeviceMemoryProperties* mem_out, Props2 props2) {
    auto gpdp = get_fn<PFN_vkGetPhysicalDeviceProperties>(gipa, inst, "vkGetPhysicalDeviceProperties");
    PFN_vkGetPhysicalDeviceProperties2 gpdp2 = nullptr;
    if (props2 == Props2::Auto || props2 == Props2::Core) gpdp2 = get_fn<PFN_vkGetPhysicalDeviceProperties2>(gipa, inst, "vkGetPhysicalDeviceProperties2");
    if (!gpdp2 && (props2 == Props2::Auto || props2 == Props2::Khr)) gpdp2 = get_fn<PFN_vkGetPhysicalDeviceProperties2>(gipa, inst, "vkGetPhysicalDeviceProperties2KHR");
    auto enum_ext = get_fn<PFN_vkEnumerateDeviceExtensionProperties>(gipa, inst, "vkEnumerateDeviceExtensionProperties");
    auto gmp = get_fn<PFN_vkGetPhysicalDeviceMemoryProperties>(gipa, inst, "vkGetPhysicalDeviceMemoryProperties");
    if (!gpdp || !gmp) return false;

    DeviceIdentity id;
    VkPhysicalDeviceProperties p{};
    gpdp(pd, &p);
    std::vector<std::string> exts;
    if (enum_ext) {
        uint32_t n = 0;
        if (enum_ext(pd, nullptr, &n, nullptr) == VK_SUCCESS && n) {
            std::vector<VkExtensionProperties> v(n);
            if (enum_ext(pd, nullptr, &n, v.data()) == VK_SUCCESS)
                for (uint32_t i = 0; i < n; ++i) exts.push_back(cstr(v[i].extensionName, sizeof v[i].extensionName));
        }
    }
    auto has = [&](const char* e) { return std::find(exts.begin(), exts.end(), e) != exts.end(); };

    VkPhysicalDeviceDriverProperties drv{};
    drv.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES;
    VkPhysicalDeviceIDProperties idp{};
    idp.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
    VkPhysicalDevicePCIBusInfoPropertiesEXT pci{};
    pci.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PCI_BUS_INFO_PROPERTIES_EXT;
    VkPhysicalDeviceDrmPropertiesEXT drm{};
    drm.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT;
    bool w_drv = false, w_id = false, w_pci = false, w_drm = false;
    if (gpdp2) {
        void* chain = nullptr;
        auto link = [&](auto* s) {
            s->pNext = chain;
            chain = s;
        };
        w_drv = p.apiVersion >= VK_API_VERSION_1_2 || has("VK_KHR_driver_properties");
        w_id = p.apiVersion >= VK_API_VERSION_1_1 || has("VK_KHR_external_memory_capabilities");
        w_pci = has("VK_EXT_pci_bus_info");
        w_drm = has("VK_EXT_physical_device_drm");
        if (w_drv) link(&drv);
        if (w_id) link(&idp);
        if (w_pci) link(&pci);
        if (w_drm) link(&drm);
        VkPhysicalDeviceProperties2 p2{};
        p2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        p2.pNext = chain;
        gpdp2(pd, &p2);
        p = p2.properties;
    }

    id.name = cstr(p.deviceName, sizeof p.deviceName);
    id.vendor_id = p.vendorID;
    id.device_id = p.deviceID;
    id.driver_version = p.driverVersion;
    id.api_version = p.apiVersion;
    id.device_type = static_cast<uint32_t>(p.deviceType);
    if (w_drv) {
        id.has_driver = true;
        id.driver_id = static_cast<uint32_t>(drv.driverID);
        id.driver_name = cstr(drv.driverName, sizeof drv.driverName);
        id.driver_info = cstr(drv.driverInfo, sizeof drv.driverInfo);
    }
    if (w_id) {
        id.has_id = true;
        std::memcpy(id.driver_uuid.data(), idp.driverUUID, 16);
        std::memcpy(id.device_uuid.data(), idp.deviceUUID, 16);
    }
    if (w_pci) {
        id.has_pci = true;
        id.bdf = {static_cast<int>(pci.pciDomain), static_cast<int>(pci.pciBus), static_cast<int>(pci.pciDevice),
                  static_cast<int>(pci.pciFunction)};
    }
    if (w_drm) {
        id.has_drm = true;
        id.drm_has_primary = drm.hasPrimary == VK_TRUE;
        id.drm_has_render = drm.hasRender == VK_TRUE;
        id.drm_primary_major = drm.primaryMajor;
        id.drm_primary_minor = drm.primaryMinor;
        id.drm_render_major = drm.renderMajor;
        id.drm_render_minor = drm.renderMinor;
    }
    VkPhysicalDeviceMemoryProperties mp{};
    gmp(pd, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) id.mem_types.push_back({mp.memoryTypes[i].propertyFlags, mp.memoryTypes[i].heapIndex});
    for (uint32_t i = 0; i < mp.memoryHeapCount; ++i) id.heaps.push_back({mp.memoryHeaps[i].size, mp.memoryHeaps[i].flags});
    const VkPhysicalDeviceLimits& l = p.limits;
#define WDB_LIM(f) id.limits.push_back({#f, static_cast<uint64_t>(l.f)})
    WDB_LIM(maxImageDimension2D);
    WDB_LIM(maxImageDimension3D);
    WDB_LIM(maxImageArrayLayers);
    WDB_LIM(maxUniformBufferRange);
    WDB_LIM(maxStorageBufferRange);
    WDB_LIM(maxPushConstantsSize);
    WDB_LIM(maxMemoryAllocationCount);
    WDB_LIM(bufferImageGranularity);
    WDB_LIM(maxBoundDescriptorSets);
    WDB_LIM(maxPerStageResources);
    WDB_LIM(maxFramebufferWidth);
    WDB_LIM(maxComputeSharedMemorySize);
    WDB_LIM(maxComputeWorkGroupInvocations);
    WDB_LIM(minUniformBufferOffsetAlignment);
    WDB_LIM(minStorageBufferOffsetAlignment);
    WDB_LIM(nonCoherentAtomSize);
    WDB_LIM(maxColorAttachments);
#undef WDB_LIM
    if (mem_out) *mem_out = mp;
    *out = std::move(id);
    return true;
}

// ---- discovery -----------------------------------------------------------------------------------

namespace {

struct LoadedObject {
    std::string path;
    std::string build_id;
};

#if defined(__linux__)
int phdr_cb(dl_phdr_info* info, size_t, void* data) {
    auto* out = static_cast<std::vector<LoadedObject>*>(data);
    if (!info->dlpi_name || !info->dlpi_name[0]) return 0;  // the main executable
    LoadedObject o;
    o.path = info->dlpi_name;
    for (ElfW(Half) i = 0; i < info->dlpi_phnum && o.build_id.empty(); ++i) {
        const ElfW(Phdr)& ph = info->dlpi_phdr[i];
        if (ph.p_type != PT_NOTE) continue;
        const auto* p = reinterpret_cast<const uint8_t*>(info->dlpi_addr + ph.p_vaddr);
        o.build_id = parse_build_id(p, static_cast<size_t>(ph.p_memsz));
    }
    out->push_back(std::move(o));
    return 0;
}
#endif

[[maybe_unused]] std::vector<LoadedObject> loaded_objects() {
    std::vector<LoadedObject> v;
#if defined(__linux__)
    dl_iterate_phdr(phdr_cb, &v);
#endif
    return v;
}

struct Cand {
    std::string path, build_id;
    void* handle = nullptr;
    PFN_vkGetInstanceProcAddr gipa = nullptr;
    PFN_vk_icdGetPhysicalDeviceProcAddr gpdpa = nullptr;
    uint32_t iface = 0;
    uint32_t api = VK_API_VERSION_1_0;
    VkInstance inst = VK_NULL_HANDLE;
    VkuInstanceDispatchTable itab{};
    std::vector<std::string> exts;
    std::vector<VkPhysicalDevice> phys;
    std::vector<DeviceIdentity> ids;
    std::vector<VkPhysicalDeviceMemoryProperties> mems;
    std::string skip;  // why this object is not usable
};

[[maybe_unused]] void destroy_cand(Cand* c, bool close_handle = true) {
    if (c->inst && c->itab.DestroyInstance) c->itab.DestroyInstance(c->inst, nullptr);
    c->inst = VK_NULL_HANDLE;
    if (close_handle && c->handle) {
#if defined(__linux__)
        dlclose(c->handle);
#endif
    }
    c->handle = nullptr;
}

// Negotiates, creates the private instance and enumerates its physical devices. Sets c->skip on failure.
[[maybe_unused]] void bring_up_cand(Cand* c, const AppView& app) {
#if defined(__linux__)
    auto neg = reinterpret_cast<PFN_vk_icdNegotiateLoaderICDInterfaceVersion>(dlsym(c->handle, "vk_icdNegotiateLoaderICDInterfaceVersion"));
    c->gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(c->handle, "vk_icdGetInstanceProcAddr"));
    if (!neg || !c->gipa) {
        c->skip = "missing ICD entry points";
        return;
    }
    // Interface version >= 5 (the loader pays attention to the application's apiVersion); we speak 7.
    uint32_t v = CURRENT_LOADER_ICD_INTERFACE_VERSION;
    if (neg(&v) != VK_SUCCESS) {
        c->skip = "interface negotiation failed";
        return;
    }
    if (v < 5) {
        c->skip = "ICD interface version " + std::to_string(v) + " < 5";
        return;
    }
    c->iface = v;
    c->gpdpa = reinterpret_cast<PFN_vk_icdGetPhysicalDeviceProcAddr>(dlsym(c->handle, "vk_icdGetPhysicalDeviceProcAddr"));
    if (!c->gpdpa) c->gpdpa = reinterpret_cast<PFN_vk_icdGetPhysicalDeviceProcAddr>(c->gipa(VK_NULL_HANDLE, "vk_icdGetPhysicalDeviceProcAddr"));

    auto create = get_fn<PFN_vkCreateInstance>(c->gipa, VK_NULL_HANDLE, "vkCreateInstance");
    auto enum_ext = get_fn<PFN_vkEnumerateInstanceExtensionProperties>(c->gipa, VK_NULL_HANDLE, "vkEnumerateInstanceExtensionProperties");
    if (!create || !enum_ext) {
        c->skip = "ICD lacks vkCreateInstance / vkEnumerateInstanceExtensionProperties";
        return;
    }
    std::vector<std::string> supported;
    uint32_t n = 0;
    if (enum_ext(nullptr, &n, nullptr) == VK_SUCCESS && n) {
        std::vector<VkExtensionProperties> e(n);
        if (enum_ext(nullptr, &n, e.data()) == VK_SUCCESS)
            for (uint32_t i = 0; i < n; ++i) supported.push_back(cstr(e[i].extensionName, sizeof e[i].extensionName));
    }
    VkApplicationInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    ai.apiVersion = VK_API_VERSION_1_0;
    if (app.app_info) ai = *app.app_info;  // engine name etc.: RADV keys driconf / app workarounds on it
    ai.pNext = nullptr;
    if (ai.apiVersion == 0) ai.apiVersion = VK_API_VERSION_1_0;
    c->api = ai.apiVersion;
    std::vector<std::string> want = app.instance_exts;
    if (ai.apiVersion < VK_API_VERSION_1_1) want.push_back("VK_KHR_get_physical_device_properties2");  // for identity queries
    c->exts = filter_instance_extensions(want, supported);
    std::vector<const char*> names;
    for (const std::string& s : c->exts) names.push_back(s.c_str());
    VkInstanceCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ci.pApplicationInfo = &ai;
    ci.enabledExtensionCount = static_cast<uint32_t>(names.size());
    ci.ppEnabledExtensionNames = names.data();
    VkResult r = create(&ci, nullptr, &c->inst);
    if (r != VK_SUCCESS) {
        c->inst = VK_NULL_HANDLE;
        c->skip = "vkCreateInstance failed: VkResult " + std::to_string(r);
        return;
    }
    prepare_icd_dispatchable(c->inst);
    vkuInitInstanceDispatchTable(c->inst, &c->itab, c->gipa);
    c->itab.CreateDevice = get_fn<PFN_vkCreateDevice>(c->gipa, c->inst, "vkCreateDevice");  // not filled by the utility table
    uint32_t pc = 0;
    if (!c->itab.EnumeratePhysicalDevices || c->itab.EnumeratePhysicalDevices(c->inst, &pc, nullptr) != VK_SUCCESS) {
        c->skip = "vkEnumeratePhysicalDevices failed";
        return;
    }
    c->phys.resize(pc);
    if (pc && c->itab.EnumeratePhysicalDevices(c->inst, &pc, c->phys.data()) < 0) {
        c->skip = "vkEnumeratePhysicalDevices failed";
        return;
    }
    c->phys.resize(pc);
    for (VkPhysicalDevice pd : c->phys) {
        prepare_icd_dispatchable(pd);
        DeviceIdentity id;
        VkPhysicalDeviceMemoryProperties mp{};
        if (!query_identity(c->gipa, c->inst, pd, &id, &mp)) {
            c->skip = "cannot query a physical device";
            return;
        }
        c->ids.push_back(std::move(id));
        c->mems.push_back(mp);
    }
#else
    (void)app;
    c->skip = "not Linux";
#endif
}

std::string q(const std::string& s) { return "\"" + s + "\""; }
std::string drm_str(const DeviceIdentity& d, bool render) {
    if (!d.has_drm || (render ? !d.drm_has_render : !d.drm_has_primary)) return "-";
    char b[48];
    snprintf(b, sizeof b, "%lld:%lld", static_cast<long long>(render ? d.drm_render_major : d.drm_primary_major),
             static_cast<long long>(render ? d.drm_render_minor : d.drm_primary_minor));
    return b;
}
std::string ver_str(uint32_t v) {
    return std::to_string(VK_API_VERSION_MAJOR(v)) + "." + std::to_string(VK_API_VERSION_MINOR(v)) + "." +
           std::to_string(VK_API_VERSION_PATCH(v));
}

void log_failure(const IcdStatus& s) {
    WDB_LOG_WARN("MIRROR_ICD path=- iface=- selected=- b_bdf=- match=error:%s detail=%s", to_string(s.code), q(s.detail).c_str());
}

// The driver identity of one side: the stable line the kit reads for driver name, driverID, version and vendor / device IDs.
void log_device_lines(const char* side, const DeviceIdentity& d) {
    std::string mesa = d.driver_info.find("Mesa") != std::string::npos ? d.driver_info : "-";
    WDB_LOG_INFO("MIRROR_ICD_DIAG device side=%s name=%s vendor=0x%04x device=0x%04x type=%u api=%s driverVersion=0x%x driverID=%s driverName=%s driverInfo=%s mesa=%s driver_ver=%s",
                 side, q(d.name).c_str(), d.vendor_id, d.device_id, d.device_type, ver_str(d.api_version).c_str(), d.driver_version,
                 d.has_driver ? std::to_string(d.driver_id).c_str() : "-", d.has_driver ? q(d.driver_name).c_str() : "-",
                 d.has_driver ? q(d.driver_info).c_str() : "-", q(mesa).c_str(),
                 driver_version_string(d.vendor_id, d.has_driver, d.driver_id, d.driver_version).c_str());
    WDB_LOG_INFO("MIRROR_ICD_DIAG ids side=%s driverUUID=%s deviceUUID=%s bdf=%s drm_primary=%s drm_render=%s", side,
                 d.has_id ? hex_uuid(d.driver_uuid).c_str() : "-", d.has_id ? hex_uuid(d.device_uuid).c_str() : "-",
                 d.has_pci ? format_bdf(d.bdf).c_str() : "-", drm_str(d, false).c_str(), drm_str(d, true).c_str());
}

[[maybe_unused]] void log_diag(const IcdBringup& b) {
    WDB_LOG_INFO("MIRROR_ICD_DIAG icd path=%s build_id=%s iface=%u icds_loaded=%zu icd_index=%zu b_phys_index=%zu select_how=%s b_how=%s gpdpa=%s enabled_exts=%zu",
                 b.path.c_str(), b.build_id.empty() ? "-" : b.build_id.c_str(), b.iface, b.icd_count, b.icd_index, b.phys_index,
                 b.select_how.c_str(), b.b_how.c_str(), b.gpdpa ? "yes" : "no", b.enabled_exts.size());
    log_device_lines("A", b.a);
    log_device_lines("B", b.b);
    size_t nt = std::max(b.a.mem_types.size(), b.b.mem_types.size());
    for (size_t i = 0; i < nt; ++i) {
        auto f = [&](const DeviceIdentity& d) {
            if (i >= d.mem_types.size()) return std::string("-");
            return format_mem_flags(d.mem_types[i].flags) + "/h" + std::to_string(d.mem_types[i].heap) + "/" + hexs(d.mem_types[i].flags);
        };
        WDB_LOG_INFO("MIRROR_ICD_DIAG memtype idx=%zu A=%s B=%s", i, f(b.a).c_str(), f(b.b).c_str());
    }
    size_t nh = std::max(b.a.heaps.size(), b.b.heaps.size());
    for (size_t i = 0; i < nh; ++i) {
        auto f = [&](const DeviceIdentity& d) {
            if (i >= d.heaps.size()) return std::string("-");
            return std::to_string(d.heaps[i].size) + "/" + hexs(d.heaps[i].flags);
        };
        WDB_LOG_INFO("MIRROR_ICD_DIAG memheap idx=%zu A=%s B=%s", i, f(b.a).c_str(), f(b.b).c_str());
    }
}

}  // namespace

// ---- bring-up ------------------------------------------------------------------------------------

IcdStatus bring_up_icd(const IcdConfig& cfg, const ADevice& a, const AppView& app, IcdBringup* out) {
    *out = IcdBringup{};
    DeviceIdentity ida;
    bool a_known = false;
    auto fail = [&](IcdStatus s) {
        log_failure(s);
        // A's driver identity is otherwise only logged once B is found; a failed bring-up on a new driver is when it matters most.
        if (a_known) log_device_lines("A", ida);
        return s;
    };
    if (cfg.isolation == IsolationMode::Dlmopen) return fail(err(IcdError::NotImplemented, "WDB_TEST_ISOLATE=dlmopen: dlmopen isolation is not implemented"));
    if (!cfg.bad_isolation.empty()) return fail(err(IcdError::BadInput, "WDB_TEST_ISOLATE='" + cfg.bad_isolation + "' is not none|got|dlmopen"));
    (void)app;
    if (!a.gipa || !a.instance || !a.phys) return fail(err(IcdError::BadInput, "device A not supplied"));
    const ChaosPlan chaos = resolve_chaos(cfg.chaos, cfg.same_device, cfg.isolation);
    if (chaos.conflict) return fail(err(IcdError::ChaosConflict, "WDB_TEST_CHAOS=1 and WDB_TEST_SAME_DEVICE=1 are mutually exclusive"));
    if (chaos.isolation_ignored) {
        static std::atomic<bool> warned{false};  // once per process: an application may create several instances
        if (!warned.exchange(true))
            WDB_LOG_WARN("MIRROR_CHAOS_ISOLATE_IGNORED WDB_TEST_ISOLATE=got is ignored under WDB_TEST_CHAOS=1 (A and B are different physical devices: TwoCardNoop)");
    }

    if (!query_identity(a.gipa, a.instance, a.phys, &ida, nullptr, a.props2)) return fail(err(IcdError::BadInput, "cannot query device A"));
    a_known = true;

#if !defined(__linux__)
    return fail(err(IcdError::NoIcd, "ICD discovery is Linux only"));
#else
    std::vector<RenderFd> fds_before = snapshot_render_fds();

    // Every loaded object exporting both ICD entry points; one reference each, taken with RTLD_NOLOAD so
    // nothing is ever loaded a second time. Several objects can reach the same ICD (dependencies): dedupe by GIPA.
    std::vector<Cand> cands;
    for (const LoadedObject& o : loaded_objects()) {
        void* h = dlopen(o.path.c_str(), RTLD_NOLOAD | RTLD_NOW);
        if (!h) continue;
        void* g = dlsym(h, "vk_icdGetInstanceProcAddr");
        void* n = dlsym(h, "vk_icdNegotiateLoaderICDInterfaceVersion");
        bool dup = std::any_of(cands.begin(), cands.end(), [&](const Cand& c) { return reinterpret_cast<void*>(c.gipa) == g; });
        if (!g || !n || dup) {
            dlclose(h);
            continue;
        }
        Cand c;
        c.path = o.path;
        c.build_id = o.build_id;
        c.handle = h;
        c.gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(g);
        cands.push_back(std::move(c));
    }
    auto destroy_all = [&] {
        for (Cand& c : cands) destroy_cand(&c);
    };
    if (cands.empty()) return fail(err(IcdError::NoIcd, "no loaded object exports vk_icdNegotiateLoaderICDInterfaceVersion and vk_icdGetInstanceProcAddr"));

    std::vector<IcdRecord> recs;
    std::string skipped;
    for (Cand& c : cands) {
        bring_up_cand(&c, app);
        if (!c.skip.empty()) {
            skipped += " [" + c.path + ": " + c.skip + "]";
            WDB_LOG_INFO("MIRROR_ICD_DIAG candidate path=%s build_id=%s skipped=%s", c.path.c_str(), c.build_id.empty() ? "-" : c.build_id.c_str(), q(c.skip).c_str());
        }
        IcdRecord r;
        r.path = c.path;
        r.build_id = c.build_id;
        r.iface = c.iface;
        r.devices = c.ids;  // empty for a skipped object
        recs.push_back(std::move(r));
    }
    IcdSelection sel = select_icd(recs, ida);
    if (!sel.status.ok()) {
        bool any = std::any_of(cands.begin(), cands.end(), [](const Cand& c) { return c.skip.empty(); });
        destroy_all();
        if (!any) return fail(err(IcdError::NoIcd, "no ICD could be brought up:" + skipped));
        return fail(sel.status);
    }
    // Chaos exec (H2, docs/CHAOS_EXEC.md 3.2): with WDB_GPU_B, B may be on another ICD. When no loaded ICD enumerates it, the
    // manifests the loader reads are opened in its order, stopping at the first whose devices include the BDF.
    if (chaos.active && !trim(cfg.gpu_b_spec).empty()) {
        const std::optional<Bdf> want = parse_bdf(trim(cfg.gpu_b_spec));
        auto enumerates = [&](const std::vector<DeviceIdentity>& ids) {
            return want && std::any_of(ids.begin(), ids.end(), [&](const DeviceIdentity& d) {
                       return d.has_pci && bdf_matches(*want, d.bdf.domain, d.bdf.bus, d.bdf.device, d.bdf.function);
                   });
        };
        bool found = std::any_of(recs.begin(), recs.end(), [&](const IcdRecord& r) { return enumerates(r.devices); });
        if (want && !found) {
            const uint32_t vendor = read_pci_vendor(format_bdf(*want));
            std::vector<std::string> real_loaded;
            for (const Cand& c : cands) {
                char* rp = realpath(c.path.c_str(), nullptr);
                real_loaded.emplace_back(rp ? rp : c.path);
                free(rp);
            }
            const std::vector<std::string> manifests = icd_manifest_paths([](const char* n) { return getenv(n); }, list_json_dir);
            for (const std::string& mf : manifests) {
                const std::string dir = mf.substr(0, mf.rfind('/'));
                const std::string lib = parse_icd_library_path(read_text_file(mf), dir);
                if (lib.empty()) continue;
                std::string why = manifest_skip_reason(lib, vendor);
                void* probe = why.empty() ? dlopen(lib.c_str(), RTLD_NOW | RTLD_LOCAL | RTLD_NOLOAD) : nullptr;
                if (why.empty()) {
                    // already loaded under another name: compared by realpath of the object dlopen resolves to
                    Dl_info di{};
                    void* sym = probe ? dlsym(probe, "vk_icdGetInstanceProcAddr") : nullptr;
                    if (sym && dladdr(sym, &di) && di.dli_fname) {
                        char* rp = realpath(di.dli_fname, nullptr);
                        const std::string r = rp ? rp : di.dli_fname;
                        free(rp);
                        if (std::find(real_loaded.begin(), real_loaded.end(), r) != real_loaded.end()) why = "already_candidate";
                    }
                }
                if (probe) dlclose(probe);
                if (!why.empty()) {
                    WDB_LOG_INFO("MIRROR_ICD_DIAG manifest path=%s library=%s loaded=0 devices=0 skipped=%s", mf.c_str(), lib.c_str(), why.c_str());
                    continue;
                }
                Cand c;
                c.path = lib;
                c.handle = dlopen(lib.c_str(), RTLD_NOW | RTLD_LOCAL);
                if (!c.handle) {
                    WDB_LOG_INFO("MIRROR_ICD_DIAG manifest path=%s library=%s loaded=0 devices=0 skipped=dlopen_failed", mf.c_str(), lib.c_str());
                    continue;
                }
                bring_up_cand(&c, app);
                const bool hit = c.skip.empty() && enumerates(c.ids);
                WDB_LOG_INFO("MIRROR_ICD_DIAG manifest path=%s library=%s loaded=1 devices=%zu%s%s", mf.c_str(), lib.c_str(), c.ids.size(),
                             c.skip.empty() ? "" : " skipped=", c.skip.empty() ? "" : q(c.skip).c_str());
                if (!hit) {
                    destroy_cand(&c);
                    continue;
                }
                IcdRecord r;
                r.path = c.path;
                r.iface = c.iface;
                r.devices = c.ids;
                recs.push_back(std::move(r));
                cands.push_back(std::move(c));
                break;
            }
        }
    }
    size_t b_icd = sel.icd;
    BSelection bs;
    if (chaos.active) {
        const hetero::CrossSel cs = hetero::select_b_cross(recs, sel.icd, ida, cfg.gpu_b_spec);
        bs.status = cs.status;
        bs.device = cs.device;
        bs.how = cs.how;
        b_icd = cs.icd;
    } else {
        bs = select_b(recs[sel.icd].devices, ida, cfg.gpu_b_spec, cfg.same_device);
    }
    if (!bs.status.ok()) {
        destroy_all();
        return fail(bs.status);
    }
    if (chaos.active) {
        std::string why;
        if (!chaos_a_allowed(ida, !cfg.gpu_a_spec.empty(), &why)) {
            destroy_all();
            return fail(err(IcdError::ChaosAIntegrated, why));
        }
    }

    Cand& ch = cands[b_icd];  // B's ICD: A's unless chaos chose another (H2)
    out->b_icd_other = b_icd != sel.icd;
    out->b_icd_path = ch.path;
    out->path = ch.path;
    out->build_id = ch.build_id;
    out->iface = ch.iface;
    out->icd_index = b_icd;
    out->icd_count = cands.size();
    out->handle = ch.handle;
    out->gipa = ch.gipa;
    out->gpdpa = ch.gpdpa;
    out->instance = ch.inst;
    out->itab = ch.itab;
    out->phys = ch.phys[bs.device];
    out->phys_index = bs.device;
    out->api_version = ch.api;
    out->enabled_exts = ch.exts;
    out->a = ida;
    out->b = ch.ids[bs.device];
    out->b_mem = ch.mems[bs.device];
    out->same_physical = same_physical_device(out->a, out->b);
    out->select_how = sel.how;
    out->b_how = bs.how;
    out->match = compare_identity(out->a, out->b, &out->match_tolerated);
    ch.handle = nullptr;  // owned by `out` now
    ch.inst = VK_NULL_HANDLE;
    for (Cand& c : cands) destroy_cand(&c);  // the ICDs we did not pick: instance and dlopen reference
    out->new_render_fds = count_new_fds(fds_before, snapshot_render_fds());
    out->valid = true;

    WDB_LOG_INFO("MIRROR_ICD path=%s iface=%u selected=%zu:%zu b_bdf=%s match=%s", out->path.c_str(), out->iface, out->icd_index,
                 out->phys_index, out->b.has_pci ? format_bdf(out->b.bdf).c_str() : "-", out->match.c_str());
    log_diag(*out);
    if (!out->match_tolerated.empty())
        WDB_LOG_INFO("MIRROR_ICD_TOLERATED diff=%s rule=heap_size_within_%u_permille", out->match_tolerated.c_str(),
                     kHeapSizeTolerancePm);

    if (chaos.active) {
        // The identity gate is evidence here, not refusal: the pair is kept and the diff is recorded (C0).
        out->hetero = out->match != "ok" || out->b_icd_other;  // a B on another ICD is always hetero (H2)
        out->chaos_report_due = claim_chaos_report();  // CHAOS_DIFF block once per process; later instances only say so
        WDB_LOG_INFO("MIRROR_CHAOS a=%s b=%s diff=%s policy=%s%s b_icd=%s", chaos_device_str(out->a).c_str(), chaos_device_str(out->b).c_str(), out->match.c_str(),
                     out->hetero ? "exec" : "mirror", out->chaos_report_due ? "" : " report=already_logged", out->b_icd_other ? "other" : "same");
        return IcdStatus{};
    }
    if (out->match != "ok") {
        std::string why = "B differs from A: " + out->match;
        if (identity_diff_is_memory_only(out->match))
            why += " (memory layout differs only: check Resizable BAR / Above 4G decoding on both slots)";
        IcdStatus s = err(IcdError::IdentityMismatch, why);
        tear_down_icd(out);
        return s;
    }
    return IcdStatus{};
#endif
}

namespace {
// B instances with an abandoned device, and the devices (kept referenced: a deliberate leak). Leaked: an abandoned B lives as
// long as the process.
struct AbandonedB {
    std::mutex mu;
    std::vector<VkInstance> inst;
    std::vector<VkDevice> dev;
};
AbandonedB& abandoned_b() {
    static AbandonedB* a = new AbandonedB;
    return *a;
}

#if defined(__linux__)
// Pins the shared object that holds `p` (once per object: `seen` holds their base addresses). False: not found or not pinned.
bool pin_object_of(const void* p, std::vector<const void*>* seen, bool* already) {
    *already = false;
    Dl_info di{};
    if (!p || dladdr(p, &di) == 0 || !di.dli_fname || !di.dli_fbase) return false;
    if (std::find(seen->begin(), seen->end(), di.dli_fbase) != seen->end()) {
        *already = true;
        return true;
    }
    seen->push_back(di.dli_fbase);
    // RTLD_NOLOAD: only an object already loaded; RTLD_NODELETE: never unmapped, whoever calls dlclose. The reference is
    // deliberately never dropped.
    if (!dlopen(di.dli_fname, RTLD_NOW | RTLD_NOLOAD | RTLD_NODELETE)) {
        WDB_LOG_WARN("MIRROR_B_PIN_FAILED object=%s error=%s", di.dli_fname, dlerror());
        return false;
    }
    return true;
}
#endif
}  // namespace

IcdAbandon icd_abandon_device(const IcdDevice& d) {
    IcdAbandon out;
    {
        AbandonedB& a = abandoned_b();
        std::lock_guard<std::mutex> lk(a.mu);
        if (d.instance && std::find(a.inst.begin(), a.inst.end(), d.instance) == a.inst.end()) a.inst.push_back(d.instance);
        if (d.device && std::find(a.dev.begin(), a.dev.end(), d.device) == a.dev.end()) a.dev.push_back(d.device);
    }
#if defined(__linux__)
    // B's driver code runs on its own threads (a queue thread, a rasteriser's workers) and the bounded idle wait's helper may
    // return into the layer: the ICD (and whatever its dispatch reaches, such as a wrapper ICD's driver copy) and the layer
    // must stay mapped. The loader dlcloses both at the application's vkDestroyInstance.
    std::vector<const void*> seen;
    const void* where[] = {reinterpret_cast<const void*>(d.gdpa),
                           reinterpret_cast<const void*>(d.table.DeviceWaitIdle),
                           reinterpret_cast<const void*>(d.table.QueueSubmit),
                           reinterpret_cast<const void*>(d.table.QueueSubmit2),
                           reinterpret_cast<const void*>(d.table.CmdWaitEvents),
                           reinterpret_cast<const void*>(d.table.CmdDispatch),
                           reinterpret_cast<const void*>(&icd_abandon_device)};
    for (const void* p : where) {
        if (!p) continue;
        bool already = false;
        if (!pin_object_of(p, &seen, &already)) ++out.pin_failed;
        else if (!already) ++out.pinned;
    }
#endif
    return out;
}

bool icd_pin_layer() {
#if defined(__linux__)
    std::vector<const void*> seen;
    bool already = false;
    return pin_object_of(reinterpret_cast<const void*>(&icd_pin_layer), &seen, &already);
#else
    return false;
#endif
}

bool icd_instance_abandoned(VkInstance b_instance) {
    if (!b_instance) return false;
    AbandonedB& a = abandoned_b();
    std::lock_guard<std::mutex> lk(a.mu);
    return std::find(a.inst.begin(), a.inst.end(), b_instance) != a.inst.end();
}

void tear_down_icd(IcdBringup* b) {
    if (icd_instance_abandoned(b->instance)) {
        // A device of this instance was abandoned and may still run: destroying the instance would free the physical device
        // and driver state its threads use, and dropping the reference could unmap its code. Both are kept (invariant 22).
        WDB_LOG_INFO("MIRROR_B_INSTANCE_KEPT reason=abandoned_device (B's private instance and its ICD reference are leaked)");
        log::flush();  // rare, bounded: the application usually exits right after vkDestroyInstance
    } else {
        if (b->instance && b->itab.DestroyInstance) b->itab.DestroyInstance(b->instance, nullptr);
#if defined(__linux__)
        if (b->handle) dlclose(b->handle);
#endif
    }
    b->instance = VK_NULL_HANDLE;
    b->handle = nullptr;
    b->phys = VK_NULL_HANDLE;
    b->valid = false;
}

IcdStatus icd_create_device(IcdBringup& b, const VkDeviceCreateInfo* ci, IcdDevice* out, IsolationMode iso_mode, IsoEvidence* iso) {
    *out = IcdDevice{};
    IsoEvidence local;
    if (!iso) iso = &local;
    *iso = IsoEvidence{};
    if (!b.valid || !b.itab.CreateDevice || !b.gipa) return err(IcdError::BadInput, "B is not brought up");

    // WP12: patch the driver's amdgpu_device_initialize GOT slot around B's vkCreateDevice so B gets its own kernel VM.
    // Only on one card (two distinct cards already have distinct VMs: a no-op). On any failure B is still created on the
    // shared VM and the evidence (iso->fail) drives the caller's fallback to record_only. Invariant 21: the slot is
    // patched only for this call, routing happens only on this thread, and the slot is restored before we return.
    IsoWindow win(iso);
    if (iso_mode == IsolationMode::Got) {
        if (!b.same_physical) iso->state = IsoState::TwoCardNoop;
        else win.open(b.handle);
    }
    VkDevice dev = VK_NULL_HANDLE;
    VkResult r = b.itab.CreateDevice(b.phys, ci, nullptr, &dev);
    // Restores the slot (invariant 21), fills iso->calls / restored / the window verdict and, B existing, takes B's fd from
    // the routed handle under the window lock.
    win.close(r == VK_SUCCESS);
    if (r != VK_SUCCESS) return err(IcdError::DeviceFailed, "vkCreateDevice on B failed", r);
    // Verify isolation while B exists, from the fd close() copied: distinct DRM file (drm-client-id, else kcmp). The replay
    // proof is added in decide_report.
    if (iso->state == IsoState::Ran && iso->fail == IsoFail::None) verify_isolation(iso);
    prepare_icd_dispatchable(dev);
    out->device = dev;
    out->instance = b.instance;
    out->gdpa = get_fn<PFN_vkGetDeviceProcAddr>(b.gipa, b.instance, "vkGetDeviceProcAddr");
    if (!out->gdpa) {
        if (auto destroy = get_fn<PFN_vkDestroyDevice>(b.gipa, b.instance, "vkDestroyDevice")) destroy(dev, nullptr);
        *out = IcdDevice{};
        return err(IcdError::DeviceFailed, "ICD does not expose vkGetDeviceProcAddr");
    }
    vkuInitDeviceDispatchTable(dev, &out->table, out->gdpa);
    return IcdStatus{};
}

void icd_destroy_device(IcdDevice* d) {
    if (d->device && d->table.DestroyDevice) d->table.DestroyDevice(d->device, nullptr);
    *d = IcdDevice{};
}

VkQueue icd_get_queue(const IcdDevice& d, uint32_t family, uint32_t index) {
    VkQueue q = VK_NULL_HANDLE;
    if (d.table.GetDeviceQueue) d.table.GetDeviceQueue(d.device, family, index, &q);
    prepare_icd_dispatchable(q);
    return q;
}

PFN_vkVoidFunction icd_get_physdev_proc(const IcdBringup& b, const char* name) {
    if (b.gpdpa) {
        if (PFN_vkVoidFunction f = b.gpdpa(b.instance, name)) return f;
    }
    return b.gipa ? b.gipa(b.instance, name) : nullptr;
}

}  // namespace wdb::mirror
