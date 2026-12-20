// pace_sim: the trace-driven pacing study (docs/stage2b/background/pacing-study.md). Runs the pipeline model of
// pace_model.h over named scenarios with fixed seeds, under four release policies (none, oracle, research, and the
// layer's own pacer from src/layer/mirror/afr_pace.h), and prints Markdown tables. Every number is a model output.
//
//   pace_sim table [scenario...]        the policy comparison (default: every scenario)
//   pace_sim sweep [own|own+gate]       one-at-a-time sweep of the real pacer's constants and bypasses
//   pace_sim summary <variant|->        every policy's means over the scenarios, with the exclusions named
//   pace_sim compare <variant|-> <scenario> [alpha_pm ema_shift gpu_bound_pm]   none against real, with the verdict's reasons
//   pace_sim contention                 the own queue charged to A's graphics work as well (sensitivity), and link cases
//   pace_sim trace <scenario> <policy> <from> <count>   per-frame trace
//   pace_sim window <scenario> <variant|-> <lo> <hi>   the policies over frames [lo, hi) (transients)
//   pace_sim warmup | converge | depth  the study's focused experiments (defect 1, scene change, display-bound depth)
//   pace_sim list                       scenario names
//   pace_sim links                      the transfer-time table of the link model
//
// Not part of the default build or test run: cmake --build build --target pace_sim
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "pace_model.h"

using namespace wdb::pacesim;

namespace {

// ---- link model -------------------------------------------------------------------------------------------------
// PCIe 5.0 x8: 31.5 GB/s raw per direction; 80 % usable (NVIDIA's figure for PCIe 3.0 x8, research 5.3), 25.2 GB/s.
constexpr double kLinkGBs = 31.5 * 0.8;
constexpr double kLocalGBs = 400;  // a copy inside one card's VRAM (the copy-in of a one-pass transport)
double frame_mb(int w, int h, int bpp) { return static_cast<double>(w) * h * bpp / 1e6; }
// Two passes: B writes host memory over its link, A reads it over its own. One pass: only one crossing; the other side's
// copy is local.
void set_link(Model& m, int w, int h, int bpp, int passes) {
    const double mb = frame_mb(w, h, bpp);
    m.xfer_out_ms = mb / kLinkGBs;
    m.xfer_in_ms = passes == 2 ? mb / kLinkGBs : mb / kLocalGBs;
}
void set_xfer_total(Model& m, double total_ms) {  // the "transfer time X" scenarios: X split over the two passes
    m.xfer_out_ms = total_ms / 2;
    m.xfer_in_ms = total_ms / 2;
}

// GPU-bound equal cards at `fps` frames per second together: each card takes 2/fps per frame; the CPU frame is 60 % of
// the pair's period (so the application is not the limit).
Model gpu_bound(double fps) {
    Model m;
    const double T = 2000.0 / fps;
    m.gpu_ms[0] = m.gpu_ms[1] = T;
    m.cpu_ms = 0.6 * T / 2;
    set_link(m, 2560, 1440, 4, 2);
    return m;
}

struct Scenario {
    std::string name, what;
    Model m;
};

std::vector<Scenario> scenarios() {
    std::vector<Scenario> v;
    auto add = [&v](const std::string& n, const std::string& w, Model m, uint64_t seed) {
        m.seed = seed;
        v.push_back({n, w, m});
    };
    add("g90", "GPU-bound, equal cards, 90 fps together, VRR 48-165", gpu_bound(90), 11);
    add("g144", "GPU-bound, equal cards, 144 fps together, VRR 48-165", gpu_bound(144), 12);
    add("g200", "GPU-bound, equal cards, 200 fps together (above the panel), VRR 48-165", gpu_bound(200), 13);
    {
        Model m = gpu_bound(144);
        m.afr = false;
        m.gpu_ms[0] = 13.9;
        add("single144", "one card, same workload as g144 (72 fps): the latency baseline", m, 12);
    }
    {
        Model m = gpu_bound(144);
        m.cpu_ms = 9.0;
        add("cpu", "CPU-bound: cards could do 144 together, CPU 9 ms per frame", m, 14);
    }
    {
        Model m = gpu_bound(144);
        m.cpu_ms = 6.6;
        add("cpu_edge", "CPU 6.6 ms vs pair period 6.9 ms: on the GPU-bound test's edge", m, 15);
    }
    {
        Model m = gpu_bound(120);
        m.heavy_period = 2;
        m.heavy_mult = 1.6;
        add("lh2", "light/heavy frames alternating (x1.6), period 2: every heavy frame lands on B", m, 16);
    }
    {
        Model m = gpu_bound(120);
        m.heavy_period = 3;
        m.heavy_mult = 1.6;
        add("lh3", "one heavy frame (x1.6) in three: heavy frames move between the cards", m, 17);
    }
    {
        Model m = gpu_bound(144);
        m.gpu_ms[1] *= 1.15;
        add("bslow", "B 15 % slower", m, 18);
    }
    {
        Model m = gpu_bound(144);
        m.gpu_ms[0] *= 1.15;
        m.comp_ms = 0.3;
        add("aslow", "A 15 % slower and 0.3 ms of compositor work per scan-out", m, 19);
    }
    for (double x : {0.5, 1.0, 3.0, 6.0}) {
        Model m = gpu_bound(144);
        set_xfer_total(m, x);
        char n[32];
        std::snprintf(n, sizeof n, "x%g", x);
        char w[96];
        std::snprintf(w, sizeof w, "g144 with transfer X = %g ms (half copy-out on B, half copy-in on A)", x);
        add(n, w, m, 20 + static_cast<uint64_t>(x * 2));
    }
    {
        Model m = gpu_bound(144);
        m.cpu_hitch_ms = 40;
        m.cpu_hitch_every = 150;
        add("hitch", "g144 with a 40 ms CPU hitch (shader compile) every 150 frames", m, 30);
    }
    {
        Model m = gpu_bound(144);
        m.long_p = 0.02;
        m.long_mult = 2.5;
        add("long", "g144 with 2 % long GPU frames (x2.5)", m, 31);
    }
    {
        Model m = gpu_bound(144);
        m.display = Display::Fifo;
        m.hz = 165;
        add("fifo165", "g144 on fixed 165 Hz FIFO (VRR off)", m, 32);
    }
    {
        Model m = gpu_bound(144);
        m.display = Display::Fifo;
        m.hz = 120;
        add("fifo120", "g144 on fixed 120 Hz FIFO: the pair outruns the display", m, 33);
    }
    {
        Model m = gpu_bound(90);
        m.display = Display::Fifo;
        m.hz = 60;
        add("fifo60", "g90 on fixed 60 Hz FIFO", m, 34);
    }
    {
        Model m = gpu_bound(90);
        m.display = Display::Fifo;
        m.hz = 165;
        add("fifo165_90", "g90 on fixed 165 Hz FIFO", m, 35);
    }
    {
        Model m = gpu_bound(144);
        m.display = Display::Mailbox;
        m.hz = 165;
        add("mailbox", "g144, MAILBOX at 165 Hz (vsync off without tearing)", m, 36);
    }
    {
        Model m = gpu_bound(144);
        m.latency = 2;
        add("lat2", "g144 with frame latency 2", m, 37);
    }
    {
        Model m = gpu_bound(144);
        m.latency = 1;
        add("lat1", "g144 with frame latency 1 (waitable swapchain)", m, 38);
    }
    {
        Model m = gpu_bound(144);
        set_link(m, 3840, 2160, 8, 2);
        add("4k8", "g144, 4K RGBA16F over the link in two passes (2.6 ms each)", m, 39);
    }
    {
        Model m = gpu_bound(144);
        m.gpu_ms[0] *= 1.4;
        add("aslow40", "A 40 % slower than B (B's fence is already signalled when the present thread reaches it)", m, 43);
    }
    {
        Model m = gpu_bound(144);
        m.depth = 1;
        add("depth1", "g144 with WDB_AFR_DEPTH 1 (a surface that cannot give two more images)", m, 40);
    }
    {
        Model m = gpu_bound(90);
        m.step_at = 1500;
        m.step_mult = 0.5;
        add("faster", "g90 that halves its GPU time at frame 1500 (scene change)", m, 41);
    }
    {
        Model m = gpu_bound(180);
        m.step_at = 1500;
        m.step_mult = 2.0;
        add("slower", "g180 that doubles its GPU time at frame 1500", m, 42);
    }
    {
        Model m = gpu_bound(90);
        m.afr = false;
        m.gpu_ms[0] = 22.2;
        m.display = Display::Fifo;
        m.hz = 60;
        add("single_fifo60", "one card, g90's per-card workload (45 fps) on fixed 60 Hz FIFO", m, 34);
    }
    return v;
}

const Scenario* find(const std::vector<Scenario>& v, const std::string& n) {
    for (auto& s : v)
        if (s.name == n) return &s;
    return nullptr;
}

// ---- running ----------------------------------------------------------------------------------------------------
Result run_one(const Model& m, Policy& p) {
    Sim s(m, p);
    s.run();
    return summarize(s, p);
}

// The oracle's P: the rate a no-pacing run of the same structure renders (its mean release interval), not the rate it
// shows. They differ only where frames are dropped (MAILBOX), where the shown rate would make the oracle throttle.
ns_t oracle_period(const Model& m) {
    Model mn = m;
    mn.gate = false;
    NonePolicy none;
    const Result r = run_one(mn, none);
    return ms(r.rel_mean);
}

std::unique_ptr<Policy> make_policy(const std::string& name, const Model& m) {
    if (name == "none") return std::make_unique<NonePolicy>();
    if (name == "oracle") return std::make_unique<OraclePolicy>(oracle_period(m));
    if (name == "research") return std::make_unique<ResearchPolicy>();
    if (name == "real") return std::make_unique<RealPolicy>();
    return nullptr;
}

void header() {
    std::printf("| scenario | policy | fps | ft p50 | ft p99 | 1%% low | 0.1%% low | ft A/B mean | alt ms (A/B) | alt idx | rel alt | anim p99 | age p50 | age p99 | hold mean/p99 | held | rep/1k | depth | inline | no sample | I |\n");
    std::printf("|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|\n");
}
void row(const std::string& sc, const Result& r) {
    std::printf("| %s | %s | %.1f | %.2f | %.2f | %.0f | %.0f | %.2f/%.2f | %.2f (%.2f/%.2f) | %.3f | %.3f | %.2f | %.1f | %.1f | %.2f/%.2f | %.0f%% | %.0f | %.2f | %.0f%% | %.0f%% | %.2f |\n",
                sc.c_str(), r.policy.c_str(), r.fps, r.ft_p50, r.ft_p99, r.low1, r.low01, r.ft_a_mean, r.ft_b_mean, r.alt_ms, r.alt_a_ms, r.alt_b_ms,
                r.alt_idx, r.rel_alt_idx, r.anim_p99, r.age_p50, r.age_p99, r.hold_mean, r.hold_p99, r.held_frac * 100, r.repeats_per_k, r.depth_mean,
                r.inline_frac * 100, r.sample_bad * 100, r.I_ms);
}
void why_row(const std::string& sc, const Result& r) {
    std::printf("| %s | %s |", sc.c_str(), r.policy.c_str());
    for (int i = 0; i < static_cast<int>(pace::Why::kCount); ++i) std::printf(" %d |", r.why[i]);
    std::printf("\n");
}

// Worse than none: higher alternation or a worse p99, or more added median age than the alternation it removed.
std::string verdict(const Result& none, const Result& r) {
    std::string v;
    if (r.alt_idx > none.alt_idx + 0.01) v += "alt worse; ";
    if (r.ft_p99 > none.ft_p99 * 1.02 + 0.05) v += "p99 worse; ";
    if (r.fps < none.fps * 0.98) v += "fps -" + std::to_string(static_cast<int>((1 - r.fps / none.fps) * 100 + 0.5)) + "%; ";
    const double dage = r.age_p50 - none.age_p50, djit = none.alt_ms - r.alt_ms;
    if (dage > 0.05 && dage > djit) {
        char b[96];
        std::snprintf(b, sizeof b, "adds %.2f ms age for %.2f ms less alternation; ", dage, djit);
        v += b;
    }
    return v.empty() ? "ok" : v;
}

int cmd_table(const std::vector<std::string>& names) {
    const auto all = scenarios();
    std::vector<const Scenario*> sel;
    if (names.empty())
        for (auto& s : all) sel.push_back(&s);
    for (auto& n : names) {
        const Scenario* s = find(all, n);
        if (!s) {
            std::fprintf(stderr, "unknown scenario %s\n", n.c_str());
            return 2;
        }
        sel.push_back(s);
    }
    std::vector<std::pair<std::string, Result>> rs;
    std::map<std::string, Result> none_of;
    for (const Scenario* s : sel) {
        for (const char* pn : {"none", "oracle", "research", "real"}) {
            if (!s->m.afr && std::strcmp(pn, "none") != 0) continue;
            auto p = make_policy(pn, s->m);
            const Result r = run_one(s->m, *p);
            if (std::strcmp(pn, "none") == 0) none_of[s->name] = r;
            rs.emplace_back(s->name, r);
        }
    }
    std::printf("### Policies by scenario (model output)\n\n");
    header();
    for (auto& [n, r] : rs) row(n, r);
    std::printf("\n### Release reasons over the measured window (records; inline = A frames presented from the application's thread)\n\n");
    std::printf("| scenario | policy |");  // one column per pace::Why, in its order
    for (int i = 0; i < static_cast<int>(pace::Why::kCount); ++i) std::printf(" %s |", pace::to_string(static_cast<pace::Why>(i)));
    std::printf("\n|---|---|");
    for (int i = 0; i < static_cast<int>(pace::Why::kCount); ++i) std::printf("---|");
    std::printf("\n");
    for (auto& [n, r] : rs)
        if (r.policy == "real" || r.policy == "research") why_row(n, r);
    std::printf("\n### Against no pacing\n\n| scenario | policy | verdict |\n|---|---|---|\n");
    for (auto& [n, r] : rs)
        if (r.policy != "none") std::printf("| %s | %s | %s |\n", n.c_str(), r.policy.c_str(), verdict(none_of[n], r).c_str());
    return 0;
}

// ---- the sweep --------------------------------------------------------------------------------------------------
struct Variant {
    std::string name;
    pace::Params p;
    bool no_next_ready = false, gate = false, own_queue = false, all_records = false, first = false;
};

int cmd_sweep(bool structural, const std::string& base) {
    const auto all = scenarios();
    std::vector<Variant> vs;
    vs.push_back({"default", {}});
    if (!structural) {
        for (uint32_t a : {800u, 850u, 950u, 1000u}) {
            Variant v{"alpha_pm=" + std::to_string(a), {}};
            v.p.alpha_pm = a;
            vs.push_back(v);
        }
        for (uint32_t e : {2u, 4u}) {
            Variant v{"ema_shift=" + std::to_string(e), {}};
            v.p.ema_shift = e;
            vs.push_back(v);
        }
        for (uint32_t o : {2u, 5u}) {
            Variant v{"outlier_mult=" + std::to_string(o), {}};
            v.p.outlier_mult = o;
            vs.push_back(v);
        }
        for (uint64_t c : {25u, 50u}) {
            Variant v{"max_interval=" + std::to_string(c) + "ms", {}};
            v.p.max_interval_ns = c * 1'000'000;
            vs.push_back(v);
        }
        for (uint32_t g : {1000u, 1250u, 1500u}) {
            Variant v{"gpu_bound_pm=" + std::to_string(g), {}};
            v.p.gpu_bound_pm = g;
            vs.push_back(v);
        }
        {
            Variant v{"force_gpu_bound", {}};
            v.p.force_gpu_bound = true;
            vs.push_back(v);
        }
        for (uint32_t l : {3u, 4u}) {
            Variant v{"late_mult=" + std::to_string(l), {}};
            v.p.late_mult = l;
            vs.push_back(v);
        }
        {
            Variant v{"no next_ready bypass", {}};
            v.no_next_ready = true;
            vs.push_back(v);
        }
        {
            Variant v{"alpha_pm=950 ema_shift=2", {}};
            v.p.alpha_pm = 950;
            v.p.ema_shift = 2;
            vs.push_back(v);
        }
        for (uint32_t a : {900u, 950u}) {  // the earlier recommended combinations
            Variant v{"alpha_pm=" + std::to_string(a) + " ema_shift=2 gpu_bound_pm=1250", {}};
            v.p.alpha_pm = a;
            v.p.ema_shift = 2;
            v.p.gpu_bound_pm = 1250;
            vs.push_back(v);
        }
    } else {
        Variant g{"gate (9.4)", {}};
        g.gate = true;
        vs.push_back(g);
        Variant o{"own A present queue", {}};
        o.own_queue = true;
        vs.push_back(o);
        Variant oa{"own queue + every frame a record", {}};
        oa.own_queue = true;
        oa.all_records = true;
        vs.push_back(oa);
        Variant og{"own queue + gate", {}};
        og.own_queue = true;
        og.gate = true;
        vs.push_back(og);
        Variant oga{"own queue + gate + every frame a record", {}};
        oga.own_queue = oga.gate = oga.all_records = true;
        vs.push_back(oga);
        Variant f{"copy-in before the hold (gfx queue)", {}};
        f.first = true;
        vs.push_back(f);
        Variant of{"own queue + copy-in first", {}};
        of.own_queue = of.first = true;
        vs.push_back(of);
        Variant ofg{"own queue + copy-in first + gate", {}};
        ofg.own_queue = ofg.first = ofg.gate = true;
        vs.push_back(ofg);
    }
    // The means leave out MAILBOX: there `none` drops about half the frames, so its shown rate and its survivors' age are
    // not comparable (study F7). It still counts in "worse than none". "age p50" is the mean of per-scenario medians.
    std::printf("| variant | scenarios | worse than none | mean alt idx (none) | mean ft p99 / none | mean age p50 - none (ms) | mean hold (ms) | mean fps / none | min fps / none |\n");
    std::printf("|---|---|---|---|---|---|---|---|---|\n");
    for (const Variant& v : vs) {
        int cnt = 0, worse = 0, nmean = 0;
        double alt = 0, alt_none = 0, p99r = 0, dage = 0, hold = 0, fpsr = 0, fps_min = 1e9;
        std::string fps_min_at;
        std::string worse_list;
        for (const Scenario& s : all) {
            if (!s.m.afr) continue;
            Model m = s.m;
            if (base.find("own") != std::string::npos) m.present_queue_own = true;
            if (base.find("gate") != std::string::npos) m.gate = true;
            if (base.find("first") != std::string::npos) m.copyin_first = true;
            m.no_next_ready = v.no_next_ready;
            m.gate = m.gate || v.gate;
            m.present_queue_own = m.present_queue_own || v.own_queue;
            m.copyin_first = m.copyin_first || v.first;
            if (v.all_records) m.inline_a = false;
            // none is run with the same structure, so the comparison isolates the pacer
            Model mn = m;
            mn.gate = false;
            NonePolicy none;
            const Result rn = run_one(mn, none);
            RealPolicy real(v.p);
            const Result r = run_one(m, real);
            ++cnt;
            if (verdict(rn, r) != "ok") ++worse, worse_list += s.name + " ";
            if (s.m.display == Display::Mailbox) continue;
            ++nmean;
            alt += r.alt_idx, alt_none += rn.alt_idx;
            p99r += r.ft_p99 / rn.ft_p99;
            dage += r.age_p50 - rn.age_p50;
            hold += r.hold_mean;
            fpsr += r.fps / rn.fps;
            if (r.fps / rn.fps < fps_min) fps_min = r.fps / rn.fps, fps_min_at = s.name;
        }
        std::printf("| %s | %d | %d %s | %.3f (%.3f) | %.3f | %+.2f | %.2f | %.3f | %.3f (%s) |\n", v.name.c_str(), cnt, worse,
                    worse ? ("(" + worse_list.substr(0, worse_list.size() - 1) + ")").c_str() : "", alt / nmean, alt_none / nmean, p99r / nmean,
                    dage / nmean, hold / nmean, fpsr / nmean, fps_min, fps_min_at.c_str());
        std::fflush(stdout);
    }
    return 0;
}

// Full table under one structural variant (own queue, gate, ...), for the doc.
int cmd_variant_table(const std::string& variant, const std::vector<std::string>& names) {
    const auto all = scenarios();
    std::printf("### Structural variant: %s (model output)\n\n", variant.c_str());
    header();
    std::vector<std::string> sel = names;
    if (sel.empty())
        for (auto& s : all)
            if (s.m.afr) sel.push_back(s.name);
    for (auto& n : sel) {
        const Scenario* s = find(all, n);
        if (!s) return 2;
        Model m = s->m;
        if (variant.find("own") != std::string::npos) m.present_queue_own = true;
        if (variant.find("records") != std::string::npos) m.inline_a = false;
        if (variant.find("first") != std::string::npos) m.copyin_first = true;
        for (const char* pn : {"none", "oracle", "research", "real"}) {
            Model mm = m;
            if (variant.find("gate") != std::string::npos && std::strcmp(pn, "none") != 0) mm.gate = true;
            auto p = make_policy(pn, mm);
            row(n, run_one(mm, *p));
        }
    }
    return 0;
}

// Applies a structure string ("own", "first", "gate", "records", combined with +) to a model.
void apply_structure(Model& m, const std::string& v) {
    if (v.find("own") != std::string::npos) m.present_queue_own = true;
    if (v.find("records") != std::string::npos) m.inline_a = false;
    if (v.find("gate") != std::string::npos) m.gate = true;
    if (v.find("first") != std::string::npos) m.copyin_first = true;
}

// Every policy's means over the AFR scenarios under one structure. Left out of every mean: `mailbox` (none's survivor
// artefact, F7) and the step-change scenarios `faster` and `slower` (the oracle's P is wrong after the step). The oracle
// is a bound only where it keeps none's throughput, so its mean is also given without the scenarios where it loses more
// than 2 % of none's frame rate; those are named.
int cmd_summary(const std::string& variant) {
    const auto all = scenarios();
    std::printf("### Policy means, structure: %s (model output)\n\n", variant.empty() ? "as specified" : variant.c_str());
    std::printf("| policy | scenarios | mean alt idx | mean age p50 - none (ms) | mean fps / none | fps < 98 %% of none in |\n|---|---|---|---|---|---|\n");
    for (const char* pn : {"none", "oracle", "research", "real"}) {
        int cnt = 0, cnt_ok = 0;
        double alt = 0, dage = 0, fpsr = 0, alt_ok = 0, dage_ok = 0, fpsr_ok = 0;
        std::string slow;
        for (const Scenario& s : all) {
            if (!s.m.afr || s.name == "mailbox" || s.name == "faster" || s.name == "slower") continue;
            Model m = s.m;
            apply_structure(m, variant);
            Model mn = m;
            mn.gate = false;
            NonePolicy none;
            const Result rn = run_one(mn, none);
            Model mm = m;
            if (std::strcmp(pn, "none") == 0) mm.gate = false;
            auto p = make_policy(pn, mm);
            const Result r = run_one(mm, *p);
            ++cnt;
            alt += r.alt_idx, dage += r.age_p50 - rn.age_p50, fpsr += r.fps / rn.fps;
            if (r.fps < 0.98 * rn.fps) {
                slow += s.name + " ";
                continue;
            }
            ++cnt_ok;
            alt_ok += r.alt_idx, dage_ok += r.age_p50 - rn.age_p50, fpsr_ok += r.fps / rn.fps;
        }
        std::printf("| %s | %d | %.3f | %+.2f | %.3f | %s |\n", pn, cnt, alt / cnt, dage / cnt, fpsr / cnt, slow.empty() ? "-" : slow.c_str());
        if (cnt_ok != cnt && cnt_ok > 0)
            std::printf("| %s, without those | %d | %.3f | %+.2f | %.3f | - |\n", pn, cnt_ok, alt_ok / cnt_ok, dage_ok / cnt_ok, fpsr_ok / cnt_ok);
    }
    return 0;
}

// none against the real pacer (optionally with other constants) in one scenario, with the verdict's reasons.
int cmd_compare(const std::string& variant, const std::string& sc, uint32_t alpha, uint32_t ema, uint32_t gpm) {
    const auto all = scenarios();
    const Scenario* s = find(all, sc);
    if (!s) return 2;
    Model m = s->m;
    apply_structure(m, variant);
    Model mn = m;
    mn.gate = false;
    NonePolicy none;
    pace::Params prm;
    if (alpha) prm.alpha_pm = alpha;
    if (ema) prm.ema_shift = ema;
    if (gpm) prm.gpu_bound_pm = gpm;
    RealPolicy real(prm, "real a" + std::to_string(prm.alpha_pm) + " e" + std::to_string(prm.ema_shift) + " g" + std::to_string(prm.gpu_bound_pm));
    const Result rn = run_one(mn, none), r = run_one(m, real);
    header();
    row(sc, rn);
    row(sc, r);
    std::printf("\nverdict: %s\n", verdict(rn, r).c_str());
    return 0;
}

// Sensitivity of the recommended structure to the own queue's cost on A, and the link cases the scenario list lacks.
int cmd_contention() {
    struct Case {
        std::string name;
        Model m;
    };
    const auto all = scenarios();
    std::vector<Case> cs;
    for (const char* n : {"g144", "x3", "x6", "4k8"}) cs.push_back({n, find(all, n)->m});
    {
        Model m = gpu_bound(144);
        set_link(m, 2560, 1440, 8, 2);
        m.seed = 44;
        cs.push_back({"1440p 8 B/px, two passes", m});
    }
    {
        Model m = gpu_bound(144);
        set_link(m, 2560, 1440, 4, 1);
        m.seed = 45;
        cs.push_back({"1440p 4 B/px, one pass", m});
    }
    {
        Model m = gpu_bound(144);
        set_link(m, 3840, 2160, 8, 1);
        m.seed = 46;
        cs.push_back({"4K 8 B/px, one pass", m});
    }
    std::printf("| case | X_in (ms) | charged to A | none fps | real fps | none alt idx | real alt idx | none age p50 | real age p50 | verdict |\n|---|---|---|---|---|---|---|---|---|---|\n");
    for (const Case& c : cs)
        for (double k : {0.0, 0.5, 1.0}) {
            Model m = c.m;
            m.present_queue_own = m.copyin_first = m.gate = true;
            m.own_contention = k;
            Model mn = m;
            mn.gate = false;
            NonePolicy none;
            RealPolicy real;
            const Result rn = run_one(mn, none), r = run_one(m, real);
            std::printf("| %s | %.2f | %.0f %% | %.1f | %.1f | %.3f | %.3f | %.1f | %.1f | %s |\n", c.name.c_str(), m.xfer_in_ms, k * 100, rn.fps, r.fps,
                        rn.alt_idx, r.alt_idx, rn.age_p50, r.age_p50, verdict(rn, r).c_str());
        }
    return 0;
}

int cmd_trace(const std::string& sc, const std::string& pn, int from, int count, const std::string& variant) {
    const auto all = scenarios();
    const Scenario* s = find(all, sc);
    if (!s) return 2;
    Model m = s->m;
    if (variant.find("own") != std::string::npos) m.present_queue_own = true;
    if (variant.find("records") != std::string::npos) m.inline_a = false;
    if (variant.find("gate") != std::string::npos) m.gate = true;
    if (variant.find("first") != std::string::npos) m.copyin_first = true;
    auto p = make_policy(pn, m);
    if (!p) return 2;
    Sim sim(m, *p);
    sim.run();
    const auto& fr = sim.frames();
    const ns_t base = fr[static_cast<size_t>(from)].start;
    std::printf("Trace %s / %s%s%s, times in ms from frame %d's start (model output)\n\n", sc.c_str(), pn.c_str(), variant.empty() ? "" : " / ",
                variant.c_str(), from);
    std::printf("| n | card | start | kick | bound | done | ready | ok | rel | why | hold | elig | flip | d_flip | age | I |\n");
    std::printf("|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|\n");
    for (int n = from; n < from + count && n < m.frames; ++n) {
        const Frame& f = fr[static_cast<size_t>(n)];
        const double dflip = n > 0 && fr[static_cast<size_t>(n - 1)].flip ? to_ms(f.flip - fr[static_cast<size_t>(n - 1)].flip) : 0;
        std::printf("| %d | %c | %.2f | %.2f | %.2f | %.2f | %s | %s | %.2f | %s | %.2f | %.2f | %.2f | %.2f | %.1f | %.2f |\n", n, f.owner ? 'B' : 'A',
                    to_ms(f.start - base), to_ms(f.kick - base), to_ms(f.boundary - base), to_ms(f.owner_done - base),
                    f.is_inline ? "-" : std::to_string(to_ms(f.t_ready - base)).substr(0, 6).c_str(), f.is_inline ? "-" : (f.sample_ok ? "y" : "n"),
                    to_ms(f.t_release - base), pace::to_string(f.why), f.is_inline ? 0.0 : to_ms(f.t_release - f.t_ready), to_ms(f.eligible - base),
                    to_ms(f.flip - base), dflip, to_ms(f.flip - f.start), static_cast<double>(f.interval_ns) / 1e6);
    }
    return 0;
}

// The policies over a frame window [lo, hi) of one scenario under a structural variant (transients).
int cmd_window(const std::string& sc, const std::string& variant, int lo, int hi) {
    const auto all = scenarios();
    const Scenario* s = find(all, sc);
    if (!s) return 2;
    std::printf("### %s, frames %d-%d%s%s (model output)\n\n", sc.c_str(), lo, hi - 1, variant.empty() ? "" : ", ", variant.c_str());
    header();
    for (const char* pn : {"none", "oracle", "research", "real"}) {
        Model m = s->m;
        if (variant.find("own") != std::string::npos) m.present_queue_own = true;
        if (variant.find("first") != std::string::npos) m.copyin_first = true;
        if (variant.find("gate") != std::string::npos && std::strcmp(pn, "none") != 0) m.gate = true;
        auto p = make_policy(pn, m);
        Sim sim(m, *p);
        sim.run();
        row(sc, summarize(sim, *p, lo, hi));
    }
    return 0;
}

// Defect 1 of the study: the real pacer against A's slowness (B's fence is then always signalled at the first look).
int cmd_warmup() {
    std::printf("| structure | A / B GPU time | none alt idx | real alt idx | real `warmup` releases | real samples_b at the end | research alt idx |\n|---|---|---|---|---|---|---|\n");
    for (int best = 0; best < 2; ++best)
        for (double a : {1.0, 1.1, 1.2, 1.25, 1.3, 1.4, 1.6}) {
            Model m = gpu_bound(144);
            m.gpu_ms[0] *= a;
            m.seed = 43;
            m.present_queue_own = m.copyin_first = m.gate = best != 0;
            NonePolicy n;
            RealPolicy rp;
            ResearchPolicy rs;
            const Result r0 = run_one(m, n), r1 = run_one(m, rp), r2 = run_one(m, rs);
            std::printf("| %s | %.2f | %.3f | %.3f | %d | %u | %.3f |\n", best ? "own+first+gate" : "as specified", a, r0.alt_idx, r1.alt_idx,
                        r1.why[static_cast<int>(pace::Why::Warmup)], rp.p->samples(1), r2.alt_idx);
        }
    return 0;
}

// After a scene change that halves the GPU time (scenario `faster`, step at frame 1500): frames until the real pacer's
// I is within 15 % of the new pair period, and the frame rate it costs meanwhile.
int cmd_converge() {
    std::printf("| alpha_pm | ema_shift | frames until I < 6.4 ms | fps, frames 1500-1619 (none) | alt idx, frames 2000-2989 |\n|---|---|---|---|---|\n");
    const auto all = scenarios();
    Model m = find(all, "faster")->m;
    m.present_queue_own = m.copyin_first = m.gate = true;
    NonePolicy np;
    Sim s0(m, np);
    s0.run();
    const Result w0 = summarize(s0, np, 1500, 1620);
    for (auto [a, e] : {std::pair{900u, 3u}, {950u, 3u}, {900u, 2u}, {950u, 2u}, {900u, 4u}}) {
        pace::Params p;
        p.alpha_pm = a;
        p.ema_shift = e;
        RealPolicy rp(p);
        Sim s(m, rp);
        s.run();
        int conv = -1;
        for (int n = 1500; n < m.frames; ++n) {
            const Frame& f = s.frames()[static_cast<size_t>(n)];
            if (f.interval_ns && f.interval_ns < 6'400'000) {
                conv = n - 1500;
                break;
            }
        }
        const Result w = summarize(s, rp, 1500, 1620), st = summarize(s, rp, 2000, 2990);
        std::printf("| %u | %u | %d | %.1f (%.1f) | %.3f |\n", a, e, conv, w.fps, w0.fps, st.alt_idx);
    }
    return 0;
}

// Display-bound latency against the deferred-present depth (each depth adds a swapchain image).
int cmd_depth() {
    std::printf("| case | display | fps | age p50 | age p99 |\n|---|---|---|---|---|\n");
    for (double hz : {60.0, 120.0}) {
        Model one = gpu_bound(90);
        one.afr = false;
        one.gpu_ms[0] = 12;
        one.display = Display::Fifo;
        one.hz = hz;
        one.seed = 34;
        NonePolicy n;
        const Result r = run_one(one, n);
        std::printf("| one card, 12 ms per frame | FIFO %.0f Hz | %.1f | %.1f | %.1f |\n", hz, r.fps, r.age_p50, r.age_p99);
        for (int depth : {1, 2})
            for (int own = 0; own < 2; ++own) {
                Model m = gpu_bound(90);
                m.display = Display::Fifo;
                m.hz = hz;
                m.seed = 34;
                m.depth = depth;
                m.present_queue_own = own != 0;
                NonePolicy n2;
                const Result a = run_one(m, n2);
                std::printf("| AFR g90, depth %d, %s present queue, no pacing | FIFO %.0f Hz | %.1f | %.1f | %.1f |\n", depth, own ? "own" : "graphics", hz, a.fps,
                            a.age_p50, a.age_p99);
            }
    }
    return 0;
}

int cmd_links() {
    std::printf("| frame | bytes/px | MB | one crossing (ms) | two passes: out + in (ms) | one pass: out + local in (ms) |\n|---|---|---|---|---|---|\n");
    const int res[2][2] = {{2560, 1440}, {3840, 2160}};
    for (auto& r : res)
        for (int bpp : {4, 8}) {
            const double mb = frame_mb(r[0], r[1], bpp);
            std::printf("| %dx%d | %d | %.1f | %.2f | %.2f | %.2f |\n", r[0], r[1], bpp, mb, mb / kLinkGBs, 2 * mb / kLinkGBs, mb / kLinkGBs + mb / kLocalGBs);
        }
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    const std::string cmd = argc > 1 ? argv[1] : "table";
    std::vector<std::string> rest;
    for (int i = 2; i < argc; ++i) rest.emplace_back(argv[i]);
    if (cmd == "list") {
        for (auto& s : scenarios()) std::printf("%-12s %s\n", s.name.c_str(), s.what.c_str());
        return 0;
    }
    if (cmd == "table") return cmd_table(rest);
    if (cmd == "sweep") return cmd_sweep(false, rest.empty() ? "" : rest[0]);
    if (cmd == "structure") return cmd_sweep(true, "");
    if (cmd == "variant" && !rest.empty()) return cmd_variant_table(rest[0], std::vector<std::string>(rest.begin() + 1, rest.end()));
    if (cmd == "links") return cmd_links();
    if (cmd == "summary") return cmd_summary(rest.empty() || rest[0] == "-" ? "" : rest[0]);
    if (cmd == "compare" && rest.size() >= 2)
        return cmd_compare(rest[0] == "-" ? "" : rest[0], rest[1], rest.size() > 2 ? static_cast<uint32_t>(std::atoi(rest[2].c_str())) : 0,
                           rest.size() > 3 ? static_cast<uint32_t>(std::atoi(rest[3].c_str())) : 0,
                           rest.size() > 4 ? static_cast<uint32_t>(std::atoi(rest[4].c_str())) : 0);
    if (cmd == "contention") return cmd_contention();
    if (cmd == "warmup") return cmd_warmup();
    if (cmd == "converge") return cmd_converge();
    if (cmd == "depth") return cmd_depth();
    if (cmd == "window" && rest.size() >= 4) return cmd_window(rest[0], rest[1] == "-" ? "" : rest[1], std::atoi(rest[2].c_str()), std::atoi(rest[3].c_str()));
    if (cmd == "trace" && rest.size() >= 4)
        return cmd_trace(rest[0], rest[1], std::atoi(rest[2].c_str()), std::atoi(rest[3].c_str()), rest.size() > 4 ? rest[4] : "");
    std::fprintf(stderr, "usage: pace_sim table [scenario...] | sweep [own|own+gate] | structure | variant <own|gate|records...> <scenario...> | trace <scenario> <policy> <from> <count> [variant] | window <scenario> <variant|-> <lo> <hi> | summary <variant|-> | compare <variant|-> <scenario> [alpha_pm ema_shift gpu_bound_pm] | contention | warmup | converge | depth | list | links\n");
    return 2;
}
