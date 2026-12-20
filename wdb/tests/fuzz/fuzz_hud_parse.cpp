// libFuzzer harness: the HUD's pure parsers (src/layer/hud/parse.cpp): the WDB_HUD* knobs and the amdgpu data sources
// the sampler reads (gpu_metrics, pp_dpm_*, hwmon, /proc/self/fdinfo). The first byte picks the parser, the rest is
// its input; selector 0 feeds everything to every parser.
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#include "layer/hud/parse.h"

using namespace wdb::hud;

namespace {

void knobs(std::string_view s) {
    if (auto m = parse_mode(s)) (void)to_string(*m);
    if (auto p = parse_pos(s)) {
        // to_string(parse_pos(x)) must parse back to the same position.
        auto again = parse_pos(to_string(*p));
        if (!again || again->anchor != p->anchor || again->x != p->x || again->y != p->y) std::abort();
    }
    if (auto k = parse_scale(s)) {
        if (*k < 0 || *k > 4) std::abort();
    }
    if (auto ms = parse_period_ms(s)) {
        if (*ms < 100 || *ms > 5000) std::abort();
    }
    (void)parse_test_bdf(s);
}

void settings(std::string_view s) {
    // As knobs from a WDB_CONFIG file: the bytes are the file, plus one environment entry made from them.
    const std::string text(s);
    const wdb::Config c = wdb::Config::build({"WDB_HUD_POS=" + text.substr(0, 32)}, text);
    Settings st = settings_from(c);
    std::vector<std::string> warn;
    apply_reloadable(c, &st, &warn);
}

void metrics(std::string_view s) {
    // Exact heap copy so a read past the bytes the sampler read is caught.
    std::vector<uint8_t> buf(s.begin(), s.end());
    GpuMetrics m;
    MetricsHeader h;
    const MetricsResult r = parse_gpu_metrics(buf.empty() ? nullptr : buf.data(), buf.size(), &m, &h);
    (void)to_string(r);
}

void text_sources(std::string_view s) {
    (void)parse_pp_dpm_current(s);
    (void)parse_int(s);
    (void)parse_size(s);
    FdInfo f;
    if (parse_fdinfo(s, &f)) {
        (void)fdinfo_card(f, "0000:03:00.0");
        ClientMap prev, cur;
        add_client(&prev, f);
        add_client(&cur, f);
        add_client(&cur, f);
        (void)totals(cur);
        const ProcUsage u = usage_delta(prev, cur, s.size());
        (void)clamp_pct(u.gfx_pct);
        (void)clamp_pct(u.cmp_pct);
    }
    // hwmon labels: one per line, index = line number.
    std::vector<TempLabel> labels;
    size_t i = 0;
    int n = 0;
    while (i < s.size()) {
        size_t j = s.find('\n', i);
        if (j == std::string_view::npos) j = s.size();
        labels.push_back({n++, std::string(s.substr(i, j - i))});
        i = j + 1;
    }
    (void)pick_temps(labels);
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (size == 0) return 0;
    const std::string_view s(reinterpret_cast<const char*>(data + 1), size - 1);
    switch (data[0] % 5) {
        case 0:
            knobs(s);
            settings(s);
            metrics(s);
            text_sources(s);
            break;
        case 1: knobs(s); break;
        case 2: settings(s); break;
        case 3: metrics(s); break;
        case 4: text_sources(s); break;
    }
    return 0;
}
