#include "layer/hud/layout.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <iterator>

namespace wdb::hud::layout {
namespace {

constexpr uint32_t kFullCols = 44;
constexpr uint32_t kLabelCols = 15, kValueCols = 14;
constexpr uint32_t kCompactCols = 30;

bool known(double v) { return !std::isnan(v); }

// One value as text; a missing one is the dash glyph.
std::string num(double v, const char* fmt) {
    if (!known(v)) return std::string(1, static_cast<char>(kDash));
    char b[32];
    std::snprintf(b, sizeof b, fmt, v);
    return b;
}
// Right-aligned in `width`; a value too wide saturates (">999" for width 4). Fixed-width fields keep the panel from
// changing size: a changed rectangle makes the present path re-record its command buffers (invariant H4).
std::string sat(double v, int width, const char* fmt) {
    std::string s = num(v, fmt);
    const size_t w = static_cast<size_t>(width);
    if (s.size() > w) s = ">" + std::string(w - 1, '9');
    return s;
}
std::string field(double v, int width, const char* fmt) {
    std::string s = sat(v, width, fmt);
    const size_t w = static_cast<size_t>(width);
    if (s.size() < w) s.insert(0, w - s.size(), ' ');
    return s;
}
std::string pair(double a, double b, const char* fmt) { return num(a, fmt) + "/" + num(b, fmt); }
double gib(double mib) { return known(mib) ? mib / 1024.0 : kNone; }
double pct(double v) { return known(v) ? clamp_pct(v) : kNone; }

uint8_t state_color(const char* s) {
    if (!s || std::strcmp(s, "-") == 0) return kWhite;
    if (std::strcmp(s, "healthy") == 0) return kGreen;
    if (std::strcmp(s, "lost") == 0) return kRed;
    return kYellow;
}
uint8_t junc_color(double t) {
    if (!known(t)) return kWhite;
    return t >= 105 ? kRed : t >= 95 ? kYellow : kWhite;
}
// NVIDIA's GPU sensor: GeForce cards slow down at about 90 C.
uint8_t gpu_temp_color(double t) {
    if (!known(t)) return kWhite;
    return t >= 90 ? kRed : t >= 85 ? kYellow : kWhite;
}

// A row being written: text segments at a column, each with its colour.
struct Row {
    std::vector<Cell> c;
    void put(uint32_t col, const std::string& s, uint8_t color, uint32_t max_len = ~0u) {
        for (size_t i = 0; i < s.size() && i < max_len; ++i) {
            if (c.size() <= col + i) c.resize(col + i + 1);
            c[col + i] = Cell{s[i], color};
        }
    }
    // Appends after the last written cell.
    Row& add(const std::string& s, uint8_t color) {
        put(static_cast<uint32_t>(c.size()), s, color);
        return *this;
    }
};

Grid finish(std::vector<Row>& rows, uint32_t cols) {
    Grid g;
    g.cols = cols;
    g.rows = static_cast<uint32_t>(rows.size());
    g.cells.assign(static_cast<size_t>(g.cols) * g.rows, Cell{' ', kWhite});
    for (uint32_t r = 0; r < g.rows; ++r)
        for (uint32_t i = 0; i < rows[r].c.size() && i < cols; ++i) g.cells[r * cols + i] = rows[r].c[i];
    return g;
}

// ---- AFR ----------------------------------------------------------------------------------------------------------------
// The strip: the newest `cols` frames of v.afr.strip, one cell each, newest at the right.
Row strip_row(const AfrView& a, uint32_t cols) {
    Row r;
    const uint32_t n = std::min(cols, kStripMax);
    for (uint32_t i = 0; i < n; ++i) {
        const uint8_t o = a.strip[kStripMax - n + i];
        if (o == kOwnerNone) r.put(i, " ", kWhite);
        else r.put(i, std::string(1, static_cast<char>(kStripGlyph)), owner_color(o));
    }
    return r;
}
uint8_t fail_color(double n) { return known(n) && n > 0 ? kYellow : kWhite; }
const char* reason(const AfrView& a) { return a.off_reason && a.off_reason[0] ? a.off_reason : "-"; }

// Full: four lines and the strip. "AFR on pattern ab exec owner" / "AFR off handover pattern ab exec owner"; fps per
// device; handover p50 / p99 and failures; the share of command buffers each device left out.
void afr_full(const AfrView& a, std::vector<Row>& rows) {
    Row s;
    s.add("AFR ", kGrey);
    if (!a.known) s.add("-", kWhite);  // the device has no AFR state
    else s.add(a.on ? "on" : "off", a.on ? kGreen : kYellow);
    if (a.known && !a.on) s.add(" ", kGrey).add(reason(a), kYellow);
    s.add(" pattern ", kGrey).add(a.pattern, kWhite).add(" exec ", kGrey).add(a.exec, kWhite);
    rows.push_back(s);
    Row f;
    f.add("fps ", kGrey).add("A ", kCyan).add(num(a.fps_a, "%.1f"), kWhite).add(" B ", kGreen).add(num(a.fps_b, "%.1f"), kWhite);
    rows.push_back(f);
    Row h;
    h.add("handover ", kGrey).add(pair(a.handover_p50_ms, a.handover_p99_ms, "%.2f"), kWhite).add(" ms fail ", kGrey)
        .add(num(a.handover_fail, "%.0f"), fail_color(a.handover_fail));
    rows.push_back(h);
    Row k;
    k.add("cb skip ", kGrey).add("A ", kCyan).add(num(a.skip_a_pct, "%.0f") + "%", kWhite).add(" B ", kGreen)
        .add(num(a.skip_b_pct, "%.0f") + "%", kWhite);
    rows.push_back(k);
    rows.push_back(strip_row(a, kFullCols));
}

// Compact: one fixed-width line ("AFR on A 30 B 30 ho  4.10ms": fps per device, handover p99; off: the reason) and the strip.
void afr_compact(const AfrView& a, std::vector<Row>& rows) {
    Row s;
    s.add("AFR ", kGrey);
    if (!a.known) {
        s.add("-", kWhite);  // the device has no AFR state
    } else if (a.on) {
        s.add("on ", kGreen).add("A", kCyan).add(field(a.fps_a, 3, "%.0f"), kWhite).add(" B", kGreen).add(field(a.fps_b, 3, "%.0f"), kWhite)
            .add(" ho", kGrey).add(field(a.handover_p99_ms, 6, "%.2f"), kWhite).add("ms", kGrey);
    } else {
        s.add("off ", kYellow).add(reason(a), kYellow);
    }
    rows.push_back(s);
    rows.push_back(strip_row(a, kCompactCols));
}

Grid build_full(const View& v) {
    std::vector<Row> rows;
    const int ng = std::clamp(v.gpu_count, 1, 2);
    {
        Row r;
        char t[32];
        std::snprintf(t, sizeof t, "WDB %s D%u", v.afr.shown ? "afr" : v.mirror ? "mirror" : "recon", v.dev_index);
        r.put(0, t, kCyan);
        const std::string f = sat(v.fps, 6, "%.1f") + " fps " + sat(v.frame_ms, 6, "%.1f") + " ms";  // never over the title
        r.put(kFullCols - static_cast<uint32_t>(std::min<size_t>(f.size(), kFullCols)), f, kWhite);
        rows.push_back(r);
    }
    {
        Row r;
        for (int k = 0; k < ng; ++k) r.put(kLabelCols + kValueCols * static_cast<uint32_t>(k), std::string(1, v.gpu[k].label), kCyan);
        rows.push_back(r);
    }
    auto line = [&](const char* label, auto&& value) {
        Row r;
        r.put(0, label, kGrey, kLabelCols - 1);
        for (int k = 0; k < ng; ++k) {
            uint8_t color = kWhite;
            const std::string s = value(v.gpu[k], &color);
            r.put(kLabelCols + kValueCols * static_cast<uint32_t>(k), s, color, kValueCols - 1);
        }
        rows.push_back(r);
    };
    line("busy %", [](const GpuView& g, uint8_t*) { return num(g.busy, "%.0f"); });
    line("gfx/umc %", [](const GpuView& g, uint8_t*) { return pair(g.gfx_act, g.umc_act, "%.0f"); });
    line("sclk/mclk MHz", [](const GpuView& g, uint8_t*) { return pair(g.sclk_mhz, g.mclk_mhz, "%.0f"); });
    line("vram GiB", [](const GpuView& g, uint8_t*) { return pair(gib(g.vram_used_mib), gib(g.vram_total_mib), "%.1f"); });
    // Labels name the amdgpu sensors while any column is amdgpu; an NVIDIA column shows its one sensor and the fan in %.
    bool all_nvml = true;
    for (int k = 0; k < ng; ++k) all_nvml = all_nvml && v.gpu[k].nvml;
    line(all_nvml ? "gpu C" : "edge/jct/mem C", [](const GpuView& g, uint8_t* c) {
        if (g.nvml) {
            *c = gpu_temp_color(g.t_gpu_c);
            return num(g.t_gpu_c, "%.0f");
        }
        *c = junc_color(g.t_junc_c);
        return num(g.t_edge_c, "%.0f") + "/" + num(g.t_junc_c, "%.0f") + "/" + num(g.t_mem_c, "%.0f");
    });
    line("power W", [](const GpuView& g, uint8_t*) { return num(g.power_w, "%.0f"); });
    line(all_nvml ? "fan %" : "fan rpm", [](const GpuView& g, uint8_t*) { return g.nvml ? num(g.fan_pct, "%.0f") + "%" : num(g.fan_rpm, "%.0f"); });
    line("proc gfx/cmp %", [](const GpuView& g, uint8_t*) {
        return g.proc_alias ? std::string("=A") : pair(pct(g.proc_gfx_pct), pct(g.proc_cmp_pct), "%.0f");
    });
    line("proc vram GiB", [](const GpuView& g, uint8_t*) { return g.proc_alias ? std::string("=A") : num(gib(g.proc_vram_mib), "%.1f"); });
    const double budget = v.budget_pct ? static_cast<double>(v.budget_pct) : kNone;
    if (v.mirror) {
        Row a;
        a.add("topo ", kGrey).add(v.topo, kWhite).add(" b_exec ", kGrey).add(v.b_exec, kWhite);
        rows.push_back(a);
        Row b;
        b.add("host ", kGrey).add(v.host_rung, kWhite).add(" dirty ", kGrey).add(v.dirty, kWhite);
        rows.push_back(b);
        Row c;
        c.add("B ", kGrey).add(v.b_state, state_color(v.b_state)).add(" lag ", kGrey).add(pair(v.b_lag_p50_us, v.b_lag_p99_us, "%.0f"), kWhite).add(" us", kGrey);
        rows.push_back(c);
        Row d;
        d.add("degrade ", kGrey).add(num(v.degrade_events, "%.0f"), kWhite).add(" budget ", kGrey).add(num(budget, "%.0f") + "%", kWhite);
        rows.push_back(d);
    } else {
        Row a;
        a.add("recon", kWhite).add(" budget ", kGrey).add(num(budget, "%.0f") + "%", kWhite);
        rows.push_back(a);
    }
    if (v.afr.shown) afr_full(v.afr, rows);
    return finish(rows, kFullCols);
}

Grid build_compact(const View& v) {
    std::vector<Row> rows;
    const int ng = std::clamp(v.gpu_count, 1, 2);
    for (int k = 0; k < ng; ++k) {
        const GpuView& g = v.gpu[k];
        Row r;
        r.add(std::string(1, g.label), kCyan)
            .add(" " + field(g.busy, 3, "%.0f") + "%", kWhite)
            .add(" " + field(g.sclk_mhz, 4, "%.0f") + "MHz", kWhite)
            .add(" " + field(g.nvml ? g.t_gpu_c : g.t_junc_c, 3, "%.0f") + "C", g.nvml ? gpu_temp_color(g.t_gpu_c) : junc_color(g.t_junc_c))
            .add(" " + field(g.power_w, 3, "%.0f") + "W", kWhite)
            .add(" " + field(gib(g.vram_used_mib), 4, "%.1f") + "G", kWhite);
        rows.push_back(r);
    }
    if (!v.mirror) {
        Row r;
        r.add("recon", kWhite).add(" budget ", kGrey).add(num(v.budget_pct ? static_cast<double>(v.budget_pct) : kNone, "%.0f") + "%", kWhite);
        rows.push_back(r);
    }
    Row f;
    f.add(field(v.fps, 5, "%.1f") + "fps " + field(v.frame_ms, 5, "%.1f") + "ms", kWhite);
    if (v.mirror) f.add(" ", kWhite).add(v.b_state, state_color(v.b_state));
    rows.push_back(f);
    if (v.afr.shown) afr_compact(v.afr, rows);
    return finish(rows, kCompactCols);  // fixed: a longer row (a long B state) is cut, never widens the panel
}

}  // namespace

Grid build(const View& v, Mode mode) {
    if (mode == Mode::Full) return build_full(v);
    if (mode == Mode::Compact) return build_compact(v);
    return Grid{};
}

std::vector<std::string> lines(const Grid& g) {
    std::vector<std::string> out;
    for (uint32_t r = 0; r < g.rows; ++r) {
        std::string s;
        for (uint32_t c = 0; c < g.cols; ++c) s += g.cells[r * g.cols + c].ch;
        out.push_back(s);
    }
    return out;
}

int auto_scale(uint32_t image_height) {
    const uint32_t s = (image_height + 360) / 720;  // round(h / 720), half up; integer only (the layer links no libm)
    return static_cast<int>(std::clamp<uint32_t>(s, 1, 4));
}

Rect place(uint32_t w, uint32_t h, uint32_t cols, uint32_t rows, const Pos& pos, int scale) {
    Rect r;
    r.scale = static_cast<uint32_t>(scale >= 1 && scale <= 4 ? scale : auto_scale(h));
    r.w = cols * kCellW * r.scale;
    r.h = rows * kCellH * r.scale;
    const int64_t m = kCellW * r.scale;
    const int64_t W = w, H = h, pw = r.w, ph = r.h;
    int64_t x = 0, y = 0;
    switch (pos.anchor) {
        case Anchor::TopRight: x = W - m - pw, y = m; break;
        case Anchor::TopLeft: x = m, y = m; break;
        case Anchor::BottomLeft: x = m, y = H - m - ph; break;
        case Anchor::BottomRight: x = W - m - pw, y = H - m - ph; break;
        case Anchor::Xy: x = pos.x, y = pos.y; break;
    }
    x = std::clamp<int64_t>(x, 0, std::max<int64_t>(0, W - pw));
    y = std::clamp<int64_t>(y, 0, std::max<int64_t>(0, H - ph));
    r.x = static_cast<int32_t>(x);
    r.y = static_cast<int32_t>(y);
    return r;
}

void encode(const Grid& g, const Pos& pos, int scale, Batch* out) {
    out->cols = static_cast<uint16_t>(std::min<uint32_t>(g.cols, 255));
    out->rows = static_cast<uint16_t>(std::min<uint32_t>(g.rows, 63));
    out->anchor = static_cast<uint8_t>(pos.anchor);
    out->scale = static_cast<uint8_t>(scale >= 1 && scale <= 4 ? scale : 0);
    out->x = static_cast<uint16_t>(std::clamp(pos.x, 0, 65535));
    out->y = static_cast<uint16_t>(std::clamp(pos.y, 0, 65535));
    uint32_t n = 0;
    for (uint32_t r = 0; r < out->rows; ++r) {
        for (uint32_t c = 0; c < out->cols && n < kMaxGlyphs; ++c) {
            const Cell& cell = g.cells[r * g.cols + c];
            out->glyph[n++] = pack_glyph(c, r, static_cast<uint8_t>(cell.ch) & 0x7Fu, cell.color);
        }
    }
    out->count = n;
}

FrameStats frame_stats(const uint64_t* ts, size_t n, uint64_t now, uint64_t window_ns) {
    std::vector<uint64_t> t;
    t.reserve(n);
    for (size_t i = 0; i < n; ++i)
        if (ts[i] && ts[i] <= now && now - ts[i] < window_ns) t.push_back(ts[i]);
    std::sort(t.begin(), t.end());
    FrameStats f;
    f.frames = static_cast<uint32_t>(t.size());
    if (t.size() < 2 || t.back() == t.front()) return f;
    const double span = static_cast<double>(t.back() - t.front());
    f.fps = static_cast<double>(t.size() - 1) * 1e9 / span;
    f.frame_ms = span / 1e6 / static_cast<double>(t.size() - 1);
    std::vector<uint32_t> d;
    for (size_t i = 1; i < t.size(); ++i) d.push_back(static_cast<uint32_t>(std::min<uint64_t>(t[i] - t[i - 1], UINT32_MAX)));
    f.frame_p99_ms = percentile(d, 99) / 1e6;
    return f;
}

uint8_t owner_color(uint8_t owner) {
    switch (owner) {
        case kOwnerA: return kCyan;
        case kOwnerB: return kGreen;
        case kOwnerForcedA: return kYellow;
        default: return kWhite;
    }
}

void strip_from_ring(const uint16_t* ring, uint64_t total, uint32_t n, uint8_t* out) {
    for (uint32_t i = 0; i < n; ++i) {
        const uint64_t back = n - 1 - i;  // frames before the newest
        uint8_t o = kOwnerNone;
        if (back < total && back < kOwnerRing) {
            const uint64_t idx = total - 1 - back;
            const uint16_t e = ring[idx % kOwnerRing];
            if (e >> 8 == ((idx / kOwnerRing) & 0xFFu) && (e & 0xFFu) <= kOwnerForcedA) o = static_cast<uint8_t>(e & 0xFFu);
        }
        out[i] = o;
    }
}

void CounterWindow::add(uint64_t t, const uint64_t (&v)[kRateCounters], uint64_t window_ns) {
    Sample n;
    n.t = t;
    std::copy(std::begin(v), std::end(v), n.v);
    if (!s.empty()) {
        bool back = t <= s.back().t;
        for (size_t k = 0; k < kRateCounters; ++k) back = back || v[k] < s.back().v[k];
        if (back) s.clear();  // the clock or a counter went backwards: start again from here
    }
    s.push_back(n);
    // Keep the newest sample that is at least window_ns older than t, and everything after it.
    size_t keep = 0;
    for (size_t i = 0; i + 1 < s.size(); ++i)
        if (t - s[i].t >= window_ns) keep = i;
    s.erase(s.begin(), s.begin() + static_cast<std::ptrdiff_t>(keep));
}

bool CounterWindow::delta(uint64_t* dt_ns, uint64_t (&dv)[kRateCounters]) const {
    if (s.size() < 2 || s.back().t <= s.front().t) return false;
    for (size_t k = 0; k < kRateCounters; ++k) {
        if (s.back().v[k] < s.front().v[k]) return false;
        dv[k] = s.back().v[k] - s.front().v[k];
    }
    *dt_ns = s.back().t - s.front().t;
    return true;
}

const char* afr_state_field(const AfrView& a) { return !a.known ? "-" : a.on ? "on" : "off"; }
const char* afr_reason_field(const AfrView& a) { return !a.known ? "-" : a.on ? "none" : reason(a); }

double share_pct(uint64_t exec, uint64_t skipped) {
    const uint64_t n = exec + skipped;
    return n ? 100.0 * static_cast<double>(skipped) / static_cast<double>(n) : kNone;
}

uint32_t percentile(std::vector<uint32_t> v, uint32_t p) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    size_t rank = (size_t{p} * v.size() + 99) / 100;  // ceil(p * n / 100), integer only (the layer links no libm)
    rank = std::clamp<size_t>(rank, 1, v.size());
    return v[rank - 1];
}

}  // namespace wdb::hud::layout
