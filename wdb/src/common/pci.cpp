#include "common/pci.h"

#include <dirent.h>
#include <sys/stat.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "common/log.h"

namespace wdb {
namespace {

bool read_file(const std::string& path, std::string* out) {
    FILE* f = std::fopen(path.c_str(), "r");
    if (!f) return false;
    char buf[256];
    size_t n = std::fread(buf, 1, sizeof buf - 1, f);
    std::fclose(f);
    buf[n] = 0;
    while (n && std::isspace(static_cast<unsigned char>(buf[n - 1]))) buf[--n] = 0;
    *out = buf;
    return true;
}

bool read_hex(const std::string& path, uint32_t* out) {
    std::string s;
    if (!read_file(path, &s) || s.empty()) return false;
    char* end = nullptr;
    unsigned long v = std::strtoul(s.c_str(), &end, 16);
    if (end == s.c_str()) return false;
    *out = static_cast<uint32_t>(v);
    return true;
}

// A non-negative decimal int at the start of the text ("16"); 0 (= unreadable) when there is none or it does not fit.
// Not atoi: its behaviour on out-of-range text is undefined.
int read_dec(const std::string& s) {
    errno = 0;
    char* end = nullptr;
    const long v = std::strtol(s.c_str(), &end, 10);
    if (end == s.c_str() || errno != 0 || v < 0 || v > INT_MAX) return 0;
    return static_cast<int>(v);
}

std::vector<std::string> list_dir(const std::string& path) {
    std::vector<std::string> out;
    if (DIR* d = opendir(path.c_str())) {
        while (dirent* e = readdir(d)) {
            if (e->d_name[0] != '.') out.emplace_back(e->d_name);
        }
        closedir(d);
    }
    std::sort(out.begin(), out.end());
    return out;
}

bool parse_hex_field(std::string_view s, int max, int* out) {
    if (s.empty() || s.size() > 8) return false;
    long v = 0;
    for (char c : s) {
        int d;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
        else return false;
        v = v * 16 + d;
    }
    if (v > max) return false;
    *out = static_cast<int>(v);
    return true;
}

}  // namespace

std::optional<Bdf> parse_bdf(std::string_view s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
    Bdf b;
    size_t dot = s.rfind('.');
    if (dot == std::string_view::npos) return std::nullopt;
    if (!parse_hex_field(s.substr(dot + 1), 7, &b.function)) return std::nullopt;
    std::string_view rest = s.substr(0, dot);
    size_t c2 = rest.rfind(':');
    if (c2 == std::string_view::npos) return std::nullopt;
    if (!parse_hex_field(rest.substr(c2 + 1), 0x1f, &b.device)) return std::nullopt;
    rest = rest.substr(0, c2);
    size_t c1 = rest.rfind(':');
    if (c1 == std::string_view::npos) {
        if (!parse_hex_field(rest, 0xff, &b.bus)) return std::nullopt;
    } else {
        if (!parse_hex_field(rest.substr(c1 + 1), 0xff, &b.bus)) return std::nullopt;
        if (!parse_hex_field(rest.substr(0, c1), 0xffff, &b.domain)) return std::nullopt;
    }
    return b;
}

std::string format_bdf(const Bdf& b) {
    char buf[32];
    std::snprintf(buf, sizeof buf, "%04x:%02x:%02x.%x", static_cast<unsigned>(b.domain),
                  static_cast<unsigned>(b.bus), static_cast<unsigned>(b.device), static_cast<unsigned>(b.function));
    return buf;
}

bool bdf_matches(const Bdf& b, int domain, int bus, int device, int function) {
    return b.domain == domain && b.bus == bus && b.device == device && b.function == function;
}

double link_speed_gts(const std::string& s) {
    if (s.empty()) return 0;
    char* end = nullptr;
    const double v = std::strtod(s.c_str(), &end);
    if (end == s.c_str() || !(v > 0) || v > 1000) return 0;
    return v;
}

void scan_link_path(const std::string& device_dir, PciGpu* g) {
    g->path_link_speed_cur = g->link_speed_cur;
    g->path_link_width_cur = g->link_width_cur;
    g->path_narrowest_bdf = g->link_width_cur > 0 ? g->bdf : "";
    g->path_slowest_bdf = link_speed_gts(g->link_speed_cur) > 0 ? g->bdf : "";
    g->path_hops = 0;
    char real[PATH_MAX];
    if (!realpath(device_dir.c_str(), real)) return;
    std::string dir = real;
    for (int guard = 0; guard < 16; ++guard) {
        const size_t slash = dir.rfind('/');
        if (slash == std::string::npos || slash == 0) break;
        dir.resize(slash);
        const std::string name = dir.substr(dir.rfind('/') + 1);
        if (!parse_bdf(name)) break;  // "pci0000:00" (the host bridge directory) ends the walk
        std::string sp, sw;
        const bool have_speed = read_file(dir + "/current_link_speed", &sp) && link_speed_gts(sp) > 0;
        const int w = read_file(dir + "/current_link_width", &sw) ? read_dec(sw) : 0;
        if (!have_speed && w <= 0) continue;
        ++g->path_hops;
        if (w > 0 && (g->path_link_width_cur <= 0 || w <= g->path_link_width_cur)) {  // ties: the topmost (the slot)
            g->path_link_width_cur = w;
            g->path_narrowest_bdf = name;
        }
        const double cur = link_speed_gts(g->path_link_speed_cur);
        if (have_speed && (cur <= 0 || link_speed_gts(sp) <= cur)) {
            g->path_link_speed_cur = sp;
            g->path_slowest_bdf = name;
        }
    }
}

std::vector<PciGpu> enumerate_gpus(const std::string& sysfs_root) {
    std::vector<PciGpu> out;
    const std::string base = sysfs_root + "/bus/pci/devices";
    for (const std::string& name : list_dir(base)) {
        const std::string dir = base + "/" + name;
        uint32_t cls = 0;
        if (!read_hex(dir + "/class", &cls) || (cls >> 16) != 0x03) continue;
        PciGpu g;
        g.bdf = name;
        if (auto b = parse_bdf(name)) g.addr = *b;
        g.class_code = cls;
        read_hex(dir + "/vendor", &g.vendor);
        read_hex(dir + "/device", &g.device);
        std::string s;
        g.boot_vga = read_file(dir + "/boot_vga", &s) && s == "1";
        for (const std::string& card : list_dir(dir + "/drm")) {
            if (card.compare(0, 4, "card") != 0 || card.find('-') != std::string::npos) continue;
            for (const std::string& con : list_dir(dir + "/drm/" + card)) {
                if (con.compare(0, card.size() + 1, card + "-") != 0) continue;
                if (read_file(dir + "/drm/" + card + "/" + con + "/status", &s) && s == "connected") ++g.connectors;
            }
        }
        read_file(dir + "/current_link_speed", &g.link_speed_cur);
        read_file(dir + "/max_link_speed", &g.link_speed_max);
        if (read_file(dir + "/current_link_width", &s)) g.link_width_cur = read_dec(s);
        if (read_file(dir + "/max_link_width", &s)) g.link_width_max = read_dec(s);
        for (int i = 0; i < 6; ++i) {
            struct stat sb{};
            if (stat((dir + "/resource" + std::to_string(i)).c_str(), &sb) == 0 && sb.st_size > 0) {
                g.bar_index.push_back(i);
                g.bar_sizes.push_back(static_cast<uint64_t>(sb.st_size));
            }
        }
        for (const std::string& e : list_dir(dir + "/drm")) {
            if (e.compare(0, 7, "renderD") == 0) {
                g.render_node = "/dev/dri/" + e;
                break;
            }
        }
        scan_link_path(dir, &g);
        out.push_back(std::move(g));
    }
    return out;
}

const PciGpu* select_gpu(const std::vector<PciGpu>& gpus, const std::string& spec) {
    if (gpus.empty()) return nullptr;
    std::string t = spec;
    if (t.find_first_not_of(" \t") == std::string::npos) {
        for (const PciGpu& g : gpus) {
            if (g.boot_vga) return &g;
        }
        return &gpus.front();
    }
    auto want = parse_bdf(t);
    if (!want) return nullptr;
    for (const PciGpu& g : gpus) {
        if (bdf_matches(*want, g.addr.domain, g.addr.bus, g.addr.device, g.addr.function)) return &g;
    }
    return nullptr;
}

std::string describe(const PciGpu& g) {
    char buf[256];
    std::snprintf(buf, sizeof buf, "%s %04x:%04x boot_vga=%d link=%s x%d (max %s x%d) render=%s", g.bdf.c_str(),
                  g.vendor, g.device, g.boot_vga ? 1 : 0, g.link_speed_cur.empty() ? "?" : g.link_speed_cur.c_str(),
                  g.link_width_cur, g.link_speed_max.empty() ? "?" : g.link_speed_max.c_str(), g.link_width_max,
                  g.render_node.empty() ? "-" : g.render_node.c_str());
    std::string s = buf;
    if (g.path_hops > 0) {
        std::snprintf(buf, sizeof buf, " path_link=%s x%d (narrowest at %s, %d hop(s) above the card)",
                      g.path_link_speed_cur.empty() ? "?" : g.path_link_speed_cur.c_str(), g.path_link_width_cur,
                      g.path_narrowest_bdf.empty() ? "?" : g.path_narrowest_bdf.c_str(), g.path_hops);
        s += buf;
    }
    for (size_t i = 0; i < g.bar_sizes.size(); ++i) {
        s += " bar" + std::to_string(g.bar_index[i]) + "=" + std::to_string(g.bar_sizes[i] >> 20) + "MiB";
    }
    return s;
}

void log_gpus(const std::vector<PciGpu>& gpus) {
    WDB_LOG_INFO("pci: %zu display device(s)", gpus.size());
    for (const PciGpu& g : gpus) WDB_LOG_INFO("pci: %s", describe(g).c_str());
}

}  // namespace wdb
