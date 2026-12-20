#include "layer/hud/parse.h"

#include <cctype>
#include <cstring>

#include "common/pci.h"

namespace wdb::hud {
namespace {

std::string_view trim_sv(std::string_view s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
    return s;
}

std::string lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

bool parse_u64(std::string_view s, uint64_t* out) {
    if (s.empty() || s.size() > 19) return false;
    uint64_t v = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
        v = v * 10 + static_cast<uint64_t>(c - '0');
    }
    *out = v;
    return true;
}

template <class T>
T rd(const uint8_t* p, size_t off) {
    T v;
    std::memcpy(&v, p + off, sizeof v);
    return v;
}

}  // namespace

// ---- knobs --------------------------------------------------------------------------------------------------

std::optional<Mode> parse_mode(std::string_view s) {
    const std::string t = lower(trim_sv(s));
    if (t.empty() || t == "0" || t == "off") return Mode::Off;
    if (t == "log") return Mode::Log;
    if (t == "1" || t == "compact") return Mode::Compact;
    if (t == "full") return Mode::Full;
    return std::nullopt;
}

const char* to_string(Mode m) {
    switch (m) {
        case Mode::Off: return "off";
        case Mode::Log: return "log";
        case Mode::Compact: return "compact";
        case Mode::Full: return "full";
    }
    return "off";
}

std::optional<Pos> parse_pos(std::string_view s) {
    const std::string t = lower(trim_sv(s));
    Pos p;
    if (t.empty() || t == "top-right") return p;
    if (t == "top-left") p.anchor = Anchor::TopLeft;
    else if (t == "bottom-left") p.anchor = Anchor::BottomLeft;
    else if (t == "bottom-right") p.anchor = Anchor::BottomRight;
    else {
        const size_t comma = t.find(',');
        if (comma == std::string::npos) return std::nullopt;
        uint64_t x = 0, y = 0;
        if (!parse_u64(trim_sv(std::string_view(t).substr(0, comma)), &x) ||
            !parse_u64(trim_sv(std::string_view(t).substr(comma + 1)), &y) || x > 65535 || y > 65535)
            return std::nullopt;
        p.anchor = Anchor::Xy;
        p.x = static_cast<int>(x);
        p.y = static_cast<int>(y);
    }
    return p;
}

std::string to_string(const Pos& p) {
    switch (p.anchor) {
        case Anchor::TopRight: return "top-right";
        case Anchor::TopLeft: return "top-left";
        case Anchor::BottomLeft: return "bottom-left";
        case Anchor::BottomRight: return "bottom-right";
        case Anchor::Xy: return std::to_string(p.x) + "," + std::to_string(p.y);
    }
    return "top-right";
}

std::optional<int> parse_scale(std::string_view s) {
    const std::string t = lower(trim_sv(s));
    if (t.empty() || t == "auto") return 0;
    if (t.size() == 1 && t[0] >= '1' && t[0] <= '4') return t[0] - '0';
    return std::nullopt;
}

std::optional<uint32_t> parse_period_ms(std::string_view s) {
    const std::string_view t = trim_sv(s);
    if (t.empty()) return 500u;
    uint64_t v = 0;
    if (!parse_u64(t, &v) || v < 100 || v > 5000) return std::nullopt;
    return static_cast<uint32_t>(v);
}

std::optional<TestBdf> parse_test_bdf(std::string_view s) {
    TestBdf out;
    for (const std::string& item : split_list(std::string(s))) {
        const size_t eq = item.find('=');
        if (eq == std::string::npos) return std::nullopt;
        const std::string key = lower(trim_sv(std::string_view(item).substr(0, eq)));
        std::optional<Bdf> b = parse_bdf(std::string_view(item).substr(eq + 1));
        if (!b) return std::nullopt;
        if (key == "a") out.a = format_bdf(*b);
        else if (key == "b") out.b = format_bdf(*b);
        else return std::nullopt;
    }
    return out;
}

namespace {

std::string bad(const char* knob, const std::string& v, const char* want) {
    return std::string(knob) + "='" + v + "' is not " + want + "; using the default";
}

}  // namespace

Settings settings_from(const Config& c) {
    Settings s;
    const std::string mode = c.get_string("WDB_HUD"), pos = c.get_string("WDB_HUD_POS"), scale = c.get_string("WDB_HUD_SCALE"),
                      period = c.get_string("WDB_HUD_PERIOD_MS"), bdf = c.get_string("WDB_TEST_HUD_BDF");
    if (auto m = parse_mode(mode)) s.mode = *m;
    else s.warnings.push_back(bad("WDB_HUD", mode, "0|log|1|compact|full (the HUD stays off)"));
    if (auto p = parse_pos(pos)) s.pos = *p;
    else s.warnings.push_back(bad("WDB_HUD_POS", pos, "top-right|top-left|bottom-left|bottom-right|x,y"));
    if (auto k = parse_scale(scale)) s.scale = *k;
    else s.warnings.push_back(bad("WDB_HUD_SCALE", scale, "auto|1-4"));
    if (auto p = parse_period_ms(period)) s.period_ms = *p;
    else s.warnings.push_back(bad("WDB_HUD_PERIOD_MS", period, "an integer in 100-5000"));
    if (auto t = parse_test_bdf(bdf)) s.test_bdf = *t;
    else s.warnings.push_back(bad("WDB_TEST_HUD_BDF", bdf, "A=<bdf>,B=<bdf>"));
    const std::string root = trim(c.get_string("WDB_TEST_SYSFS_ROOT"));
    if (!root.empty()) s.sysfs_root = root;
    return s;
}

void apply_reloadable(const Config& c, Settings* cur, std::vector<std::string>* warnings) {
    const std::string mode = c.get_string("WDB_HUD"), pos = c.get_string("WDB_HUD_POS"), scale = c.get_string("WDB_HUD_SCALE");
    if (auto m = parse_mode(mode)) cur->mode = *m;
    else warnings->push_back("WDB_HUD='" + mode + "' is not 0|log|1|compact|full; keeping " + to_string(cur->mode));
    if (auto p = parse_pos(pos)) cur->pos = *p;
    else warnings->push_back("WDB_HUD_POS='" + pos + "' is not a corner or x,y; keeping " + to_string(cur->pos));
    if (auto k = parse_scale(scale)) cur->scale = *k;
    else warnings->push_back("WDB_HUD_SCALE='" + scale + "' is not auto|1-4; keeping the current scale");
}

// ---- gpu_metrics ------------------------------------------------------------------------------------------

const char* to_string(MetricsResult r) {
    switch (r) {
        case MetricsResult::Ok: return "ok";
        case MetricsResult::Short: return "short";
        case MetricsResult::Revision: return "revision";
    }
    return "short";
}

MetricsResult parse_gpu_metrics(const void* buf, size_t n, GpuMetrics* out, MetricsHeader* hdr) {
    namespace o = metrics_off;
    const auto* p = static_cast<const uint8_t*>(buf);
    if (n < 4) return MetricsResult::Short;
    MetricsHeader h;
    h.structure_size = rd<uint16_t>(p, 0);
    h.format_revision = p[2];
    h.content_revision = p[3];
    if (hdr) *hdr = h;
    if (h.format_revision != 1 || h.content_revision != 3) return MetricsResult::Revision;
    if (h.structure_size < o::kSize || n < h.structure_size) return MetricsResult::Short;
    GpuMetrics m;
    m.temp_edge = rd<uint16_t>(p, o::temp_edge);
    m.temp_hotspot = rd<uint16_t>(p, o::temp_hotspot);
    m.temp_mem = rd<uint16_t>(p, o::temp_mem);
    m.gfx_activity = rd<uint16_t>(p, o::gfx_activity);
    m.umc_activity = rd<uint16_t>(p, o::umc_activity);
    m.mm_activity = rd<uint16_t>(p, o::mm_activity);
    m.socket_power = rd<uint16_t>(p, o::socket_power);
    m.energy_accumulator = rd<uint64_t>(p, o::energy_accumulator);
    m.system_clock_counter = rd<uint64_t>(p, o::system_clock_counter);
    m.avg_gfxclk = rd<uint16_t>(p, o::avg_gfxclk);
    m.avg_socclk = rd<uint16_t>(p, o::avg_socclk);
    m.avg_uclk = rd<uint16_t>(p, o::avg_uclk);
    m.cur_gfxclk = rd<uint16_t>(p, o::cur_gfxclk);
    m.cur_socclk = rd<uint16_t>(p, o::cur_socclk);
    m.cur_uclk = rd<uint16_t>(p, o::cur_uclk);
    m.throttle_status = rd<uint32_t>(p, o::throttle_status);
    m.fan_speed = rd<uint16_t>(p, o::fan_speed);
    m.pcie_link_width = rd<uint16_t>(p, o::pcie_link_width);
    m.pcie_link_speed = rd<uint16_t>(p, o::pcie_link_speed);
    m.firmware_timestamp = rd<uint64_t>(p, o::firmware_timestamp);
    m.voltage_soc = rd<uint16_t>(p, o::voltage_soc);
    m.voltage_gfx = rd<uint16_t>(p, o::voltage_gfx);
    m.voltage_mem = rd<uint16_t>(p, o::voltage_mem);
    m.indep_throttle_status = rd<uint64_t>(p, o::indep_throttle_status);
    *out = m;
    return MetricsResult::Ok;
}

// ---- pp_dpm -------------------------------------------------------------------------------------------------

std::optional<uint32_t> parse_pp_dpm_current(std::string_view text) {
    while (!text.empty()) {
        size_t nl = text.find('\n');
        std::string_view line = text.substr(0, nl);
        text = nl == std::string_view::npos ? std::string_view() : text.substr(nl + 1);
        line = trim_sv(line);
        if (line.empty() || line.back() != '*') continue;
        // "<level>: <n>Mhz *"
        const size_t colon = line.find(':');
        if (colon == std::string_view::npos) return std::nullopt;
        std::string_view v = trim_sv(line.substr(colon + 1, line.size() - colon - 2));
        if (v.size() < 4 || lower(v.substr(v.size() - 3)) != "mhz") return std::nullopt;
        uint64_t mhz = 0;
        if (!parse_u64(trim_sv(v.substr(0, v.size() - 3)), &mhz) || mhz > 0xFFFFFFFFu) return std::nullopt;
        return static_cast<uint32_t>(mhz);
    }
    return std::nullopt;
}

// ---- hwmon --------------------------------------------------------------------------------------------------

TempPick pick_temps(const std::vector<TempLabel>& labels) {
    TempPick p;
    auto take = [](int* slot, int idx) {
        if (*slot < 0 || idx < *slot) *slot = idx;
    };
    for (const TempLabel& l : labels) {
        const std::string t = lower(trim_sv(l.label));
        if (t == "edge") take(&p.edge, l.index);
        else if (t == "junction") take(&p.junction, l.index);
        else if (t == "mem") take(&p.mem, l.index);
    }
    return p;
}

std::optional<int64_t> parse_int(std::string_view s) {
    s = trim_sv(s);
    bool neg = false;
    if (!s.empty() && s.front() == '-') {
        neg = true;
        s.remove_prefix(1);
    }
    uint64_t v = 0;
    if (!parse_u64(s, &v) || v > static_cast<uint64_t>(INT64_MAX)) return std::nullopt;
    return neg ? -static_cast<int64_t>(v) : static_cast<int64_t>(v);
}

// ---- fdinfo -------------------------------------------------------------------------------------------------

std::optional<uint64_t> parse_size(std::string_view v) {
    v = trim_sv(v);
    uint64_t mul = 1;
    if (v.size() > 3 && v.substr(v.size() - 3) == "KiB") {
        mul = 1024;
        v = trim_sv(v.substr(0, v.size() - 3));
    } else if (v.size() > 3 && v.substr(v.size() - 3) == "MiB") {
        mul = 1024 * 1024;
        v = trim_sv(v.substr(0, v.size() - 3));
    }
    uint64_t n = 0;
    if (!parse_u64(v, &n) || n > UINT64_MAX / mul) return std::nullopt;  // would wrap round
    return n * mul;
}

bool parse_fdinfo(std::string_view text, FdInfo* out) {
    FdInfo f;
    bool amdgpu = false;
    std::optional<uint64_t> total_vram, memory_vram;
    auto ns = [](std::string_view v, uint64_t* dst) {
        v = trim_sv(v);
        if (v.size() > 2 && v.substr(v.size() - 2) == "ns") v = trim_sv(v.substr(0, v.size() - 2));
        return parse_u64(v, dst);
    };
    while (!text.empty()) {
        const size_t nl = text.find('\n');
        const std::string_view line = text.substr(0, nl);
        text = nl == std::string_view::npos ? std::string_view() : text.substr(nl + 1);
        const size_t colon = line.find(':');
        if (colon == std::string_view::npos) continue;
        const std::string_view key = trim_sv(line.substr(0, colon));
        const std::string_view val = line.substr(colon + 1);
        if (key == "drm-driver") amdgpu = trim_sv(val) == "amdgpu";
        else if (key == "drm-pdev") f.pdev = std::string(trim_sv(val));
        else if (key == "drm-client-id") f.has_client = parse_u64(trim_sv(val), &f.client_id);
        else if (key == "drm-engine-gfx") f.has_gfx = ns(val, &f.gfx_ns);
        else if (key == "drm-engine-compute") f.has_compute = ns(val, &f.compute_ns);
        else if (key == "drm-total-vram") total_vram = parse_size(val);
        else if (key == "drm-memory-vram") memory_vram = parse_size(val);
    }
    if (!amdgpu) return false;
    if (total_vram || memory_vram) {
        f.has_vram = true;
        f.vram_bytes = total_vram ? *total_vram : *memory_vram;
    }
    *out = std::move(f);
    return true;
}

std::string fdinfo_card(const FdInfo& f, std::string_view cached) {
    if (!f.pdev.empty()) {
        if (std::optional<Bdf> b = parse_bdf(f.pdev)) return format_bdf(*b);
    }
    return std::string(cached);
}

void add_client(ClientMap* m, const FdInfo& f) {
    if (!f.has_client) return;
    ClientUsage& u = (*m)[f.client_id];  // a repeat is the same DRM file: the counters are equal, keep the larger
    if (f.has_gfx && (!u.has_gfx || f.gfx_ns > u.gfx_ns)) u.gfx_ns = f.gfx_ns;
    if (f.has_compute && (!u.has_compute || f.compute_ns > u.compute_ns)) u.compute_ns = f.compute_ns;
    if (f.has_vram && (!u.has_vram || f.vram_bytes > u.vram_bytes)) u.vram_bytes = f.vram_bytes;
    u.has_gfx = u.has_gfx || f.has_gfx;
    u.has_compute = u.has_compute || f.has_compute;
    u.has_vram = u.has_vram || f.has_vram;
}

ProcTotals totals(const ClientMap& m) {
    ProcTotals t;
    t.clients = m.size();
    for (const auto& [id, u] : m) {
        (void)id;
        if (!u.has_vram) continue;
        t.has_vram = true;
        t.vram_bytes += u.vram_bytes;
    }
    return t;
}

ProcUsage usage_delta(const ClientMap& prev, const ClientMap& cur, uint64_t dt_ns) {
    ProcUsage r;
    if (dt_ns == 0) return r;
    uint64_t gfx = 0, cmp = 0;
    for (const auto& [id, c] : cur) {
        auto it = prev.find(id);
        if (it == prev.end()) continue;
        const ClientUsage& p = it->second;
        r.has_rate = true;
        if (c.has_gfx && p.has_gfx && c.gfx_ns >= p.gfx_ns) gfx += c.gfx_ns - p.gfx_ns;
        if (c.has_compute && p.has_compute && c.compute_ns >= p.compute_ns) cmp += c.compute_ns - p.compute_ns;
    }
    if (!r.has_rate) return r;
    r.gfx_pct = 100.0 * static_cast<double>(gfx) / static_cast<double>(dt_ns);
    r.cmp_pct = 100.0 * static_cast<double>(cmp) / static_cast<double>(dt_ns);
    return r;
}

double clamp_pct(double v) { return v < 0 ? 0 : (v > 100 ? 100 : v); }

}  // namespace wdb::hud
