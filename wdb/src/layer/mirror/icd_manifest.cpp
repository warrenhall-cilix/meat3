// Chaos exec, H2: ICD manifests (icd_manifest.h).
#include "layer/mirror/icd_manifest.h"

#include "common/config.h"
#include "common/pci.h"
#include "layer/mirror/hetero.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#if defined(__linux__) || defined(__APPLE__)
#include <dirent.h>
#endif

namespace wdb::mirror {
namespace {

std::vector<std::string> split_colon(const char* s) {
    std::vector<std::string> out;
    if (!s) return out;
    std::string cur;
    for (const char* p = s;; ++p) {
        if (*p == ':' || *p == '\0') {
            if (!cur.empty()) out.push_back(cur);
            cur.clear();
            if (!*p) break;
        } else {
            cur += *p;
        }
    }
    return out;
}

bool ends_with(const std::string& s, const char* suf) {
    const size_t n = std::strlen(suf);
    return s.size() >= n && s.compare(s.size() - n, n, suf) == 0;
}

std::string lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

}  // namespace

std::vector<std::string> icd_manifest_paths(const std::function<const char*(const char*)>& getenv_fn,
                                            const std::function<std::vector<std::string>(const std::string&)>& list_dir) {
    std::vector<std::string> out;
    auto add_entry = [&](const std::string& e) {
        if (ends_with(e, ".json")) {
            out.push_back(e);
            return;
        }
        for (const std::string& f : list_dir(e)) out.push_back(f);
    };
    auto env = [&](const char* n) -> const char* {
        const char* v = getenv_fn(n);
        return v && *v ? v : nullptr;
    };
    if (const char* v = env("VK_DRIVER_FILES")) {
        for (const std::string& e : split_colon(v)) add_entry(e);
        return out;
    }
    if (const char* v = env("VK_ICD_FILENAMES")) {
        for (const std::string& e : split_colon(v)) add_entry(e);
        return out;
    }
    if (const char* v = env("VK_ADD_DRIVER_FILES"))
        for (const std::string& e : split_colon(v)) add_entry(e);
    const char* home = env("HOME");
    const std::string h = home ? home : "";
    std::vector<std::string> dirs;
    if (const char* x = env("XDG_CONFIG_HOME")) dirs.push_back(std::string(x) + "/vulkan/icd.d");
    else if (!h.empty()) dirs.push_back(h + "/.config/vulkan/icd.d");
    const char* cd = env("XDG_CONFIG_DIRS");
    for (const std::string& d : split_colon(cd ? cd : "/etc/xdg")) dirs.push_back(d + "/vulkan/icd.d");
    dirs.push_back("/etc/vulkan/icd.d");
    if (const char* x = env("XDG_DATA_HOME")) dirs.push_back(std::string(x) + "/vulkan/icd.d");
    else if (!h.empty()) dirs.push_back(h + "/.local/share/vulkan/icd.d");
    const char* dd = env("XDG_DATA_DIRS");
    for (const std::string& d : split_colon(dd ? dd : "/usr/local/share:/usr/share")) dirs.push_back(d + "/vulkan/icd.d");
    for (const std::string& d : dirs) add_entry(d);
    return out;
}

std::string parse_icd_library_path(const std::string& json, const std::string& manifest_dir) {
    const size_t icd = json.find("\"ICD\"");
    if (icd == std::string::npos) return "";
    size_t k = json.find("\"library_path\"", icd);
    if (k == std::string::npos) return "";
    k = json.find(':', k + 14);
    if (k == std::string::npos) return "";
    const size_t q1 = json.find('"', k + 1);
    if (q1 == std::string::npos) return "";
    std::string v;
    for (size_t i = q1 + 1; i < json.size(); ++i) {
        const char c = json[i];
        if (c == '\\' && i + 1 < json.size()) {
            v += json[++i];
            continue;
        }
        if (c == '"') return v.find('/') != std::string::npos && v[0] != '/' ? manifest_dir + "/" + v : v;
        v += c;
    }
    return "";
}

std::string manifest_skip_reason(const std::string& library, uint32_t bdf_vendor) {
    std::string base = library;
    const size_t slash = base.rfind('/');
    if (slash != std::string::npos) base = base.substr(slash + 1);
    base = lower(base);
    if (base.find("lvp") != std::string::npos || base.find("swiftshader") != std::string::npos) return "cpu_icd";
    if (!bdf_vendor) return "";
    struct V {
        const char* key;
        uint32_t vendor;
    };
    static const V kv[] = {{"nvidia", 0x10de}, {"nouveau", 0x10de}, {"nvk", 0x10de}, {"radeon", 0x1002},
                           {"amdvlk", 0x1002}, {"amdgpu", 0x1002},  {"intel", 0x8086}};
    for (const V& x : kv)
        if (base.find(x.key) != std::string::npos && x.vendor != bdf_vendor) return "other_vendor";
    return "";
}

std::string read_text_file(const std::string& path, size_t max_bytes) {
    std::string s;
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return s;
    char buf[4096];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0 && s.size() < max_bytes) s.append(buf, n);
    std::fclose(f);
    return s;
}

uint32_t read_pci_vendor(const std::string& bdf) {
    const std::string t = read_text_file("/sys/bus/pci/devices/" + bdf + "/vendor", 64);
    if (t.empty()) return 0;
    return static_cast<uint32_t>(std::strtoul(t.c_str(), nullptr, 16));
}

std::vector<std::string> list_json_dir(const std::string& dir) {
    std::vector<std::string> out;
#if defined(__linux__) || defined(__APPLE__)
    DIR* d = opendir(dir.c_str());
    if (!d) return out;
    while (dirent* e = readdir(d)) {
        const std::string n = e->d_name;
        if (ends_with(n, ".json")) out.push_back(dir + "/" + n);
    }
    closedir(d);
    std::sort(out.begin(), out.end());
#else
    (void)dir;
#endif
    return out;
}

// ---- H2: B across drivers (hetero.h; here so that bring-up links without the rest of the pair logic) ----
namespace hetero {
namespace {
IcdStatus fail(IcdError code, std::string detail) {
    IcdStatus s;
    s.code = code;
    s.detail = std::move(detail);
    return s;
}
}  // namespace

CrossSel select_b_cross(const std::vector<IcdRecord>& icds, size_t a_icd, const DeviceIdentity& a, const std::string& gpu_b_spec) {
    CrossSel r;
    r.icd = a_icd;
    const std::string spec = trim(gpu_b_spec);
    if (spec.empty()) {
        BSelection b = a_icd < icds.size() ? select_b_chaos(icds[a_icd].devices, a, spec) : BSelection{};
        if (a_icd >= icds.size()) b.status = fail(IcdError::ChaosNoB, "A's ICD is unknown");
        r.status = b.status;
        r.device = b.device;
        r.how = b.how;
        return r;
    }
    const std::optional<Bdf> want = parse_bdf(spec);
    if (!want) {
        r.status = fail(IcdError::BadGpuBSpec, "WDB_GPU_B='" + gpu_b_spec + "' is not a PCI address (DDDD:BB:DD.F)");
        return r;
    }
    std::vector<size_t> order;
    if (a_icd < icds.size()) order.push_back(a_icd);
    for (size_t i = 0; i < icds.size(); ++i)
        if (i != a_icd) order.push_back(i);
    for (size_t i : order) {
        const std::vector<DeviceIdentity>& devs = icds[i].devices;
        for (size_t j = 0; j < devs.size(); ++j) {
            const DeviceIdentity& d = devs[j];
            if (!d.has_pci || !bdf_matches(*want, d.bdf.domain, d.bdf.bus, d.bdf.device, d.bdf.function)) continue;
            if (same_physical_device(a, d)) {
                r.status = fail(IcdError::ChaosNoB, "WDB_GPU_B=" + spec + " names device A itself");
                return r;
            }
            r.icd = i;
            r.device = j;
            r.how = i == a_icd ? "bdf" : "bdf-other-icd";
            return r;
        }
    }
    std::string list;
    for (const IcdRecord& rec : icds) {
        std::string base = rec.path;
        const size_t slash = base.rfind('/');
        if (slash != std::string::npos) base = base.substr(slash + 1);
        std::string bdfs;
        for (const DeviceIdentity& d : rec.devices) bdfs += (bdfs.empty() ? "" : ",") + (d.has_pci ? format_bdf(d.bdf) : std::string("-"));
        list += (list.empty() ? "" : "; ") + base + ": " + (bdfs.empty() ? std::string("none") : bdfs);
    }
    r.status = fail(IcdError::GpuBNotFound, "WDB_GPU_B=" + format_bdf(*want) + " matches no physical device of any ICD (" + list + ")");
    return r;
}

}  // namespace hetero

}  // namespace wdb::mirror
