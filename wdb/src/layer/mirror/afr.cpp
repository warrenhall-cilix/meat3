// AFR (Stage 2): options, per-device state, the frame clock, health and statistics. Interface and ownership: afr.h;
// design: docs/AFR.md sections 3, 4, 7 and 8.
#include "layer/mirror/afr.h"

#include "layer/live.h"

#include "layer/mirror/afr_results.h"
#include "layer/mirror/afr_audit.h"
#include "layer/mirror/afr_audit_logic.h"
#include "layer/mirror/afr_depsync.h"
#include "layer/mirror/afr_truedone_rt.h"
#include "layer/mirror/dep.h"
#include "layer/mirror/dep_track.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>

#include "common/log.h"
#include "layer/hud/hud.h"
#include "layer/mirror/memory.h"
#include "layer/mirror/state.h"
#include "layer/mirror/xfer.h"

namespace wdb::mirror::afr {
namespace {

unsigned long long u(uint64_t v) { return static_cast<unsigned long long>(v); }

std::string lower_trim(const std::string& s) {
    std::string t = trim(s);
    for (char& c : t) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return t;
}

uint32_t dev_index(const MDev& md) { return md.data ? md.data->index : 0; }

// A boolean knob: unset or empty keeps `def`, anything parse_bool does not know is one WARN.
bool knob_bool(const Config& cfg, const char* name, bool def) {
    const std::string v = cfg.get_string(name);
    if (trim(v).empty()) return def;
    if (std::optional<bool> b = parse_bool(v)) return *b;
    WDB_LOG_WARN("afr: %s='%s' is not a boolean; using %d", name, v.c_str(), def ? 1 : 0);
    return def;
}

// A plain unsigned decimal (at most 9 digits), nothing else.
std::optional<uint64_t> parse_uint(const std::string& v) {
    if (v.empty() || v.size() > 9) return std::nullopt;
    uint64_t n = 0;
    for (char c : v) {
        if (c < '0' || c > '9') return std::nullopt;
        n = n * 10 + static_cast<uint64_t>(c - '0');
    }
    return n;
}

}  // namespace

Stats& stats() {
    static Stats* s = new Stats();  // leaked: reachable from application threads during exit
    return *s;
}

Options parse_options(const Config& cfg, bool afr_mode) {
    Options o;
    o.requested = afr_mode;
    if (!afr_mode) {  // the knobs mean nothing outside WDB_MODE=afr: no warnings for them in mirror mode, except
        // ruling 41's measure-only selection (WDB_AFR_DEPSYNC=auto under WDB_MODE=mirror: afr_depsync.cpp mirror_device_created).
        o.depsync = dsync::parse_depsync(cfg);
        o.depsync_set = dsync::depsync_given(cfg);
        o.depsync_rule = dsync::parse_rule(cfg);
        o.depsync_presented = dsync::parse_presented_knob(cfg);
        return o;
    }
    {
        const std::string v = cfg.get_string("WDB_AFR_PATTERN");
        if (!trim(v).empty()) {
            if (std::optional<Pattern> p = parse_pattern(trim(v))) o.pattern = *p;
            else WDB_LOG_WARN("afr: WDB_AFR_PATTERN='%s' is not 1-32 characters of a|b; using %s", v.c_str(), to_string(o.pattern).c_str());
        }
    }
    {
        const std::string v = cfg.get_string("WDB_AFR_EXEC");
        if (!trim(v).empty()) {
            if (std::optional<Exec> e = parse_exec(lower_trim(v))) o.exec = *e;
            else WDB_LOG_WARN("afr: WDB_AFR_EXEC='%s' is not owner|both; using %s", v.c_str(), to_string(o.exec));
        }
    }
    {
        const std::string v = cfg.get_string("WDB_AFR_HANDOVER");
        if (!trim(v).empty()) {
            if (std::optional<Handover> h = parse_handover(lower_trim(v))) o.handover = *h;
            else WDB_LOG_WARN("afr: WDB_AFR_HANDOVER='%s' is not host; using %s", v.c_str(), to_string(o.handover));
        }
    }
    o.verify = knob_bool(cfg, "WDB_AFR_VERIFY", false);
    {
        const std::string v = cfg.get_string("WDB_AFR_VERIFY_TOL");
        if (!trim(v).empty() && !parse_verify_tol(lower_trim(v), &o.verify_tol)) {
            WDB_LOG_WARN("afr: WDB_AFR_VERIFY_TOL='%s' is not auto or 0..255; using auto", v.c_str());
            o.verify_tol = -1;
        }
    }
    o.test_mark = knob_bool(cfg, "WDB_TEST_AFR_MARK", false);
    {
        const std::string v = cfg.get_string("WDB_AFR_XFER");
        if (!trim(v).empty()) {
            const std::string t = lower_trim(v);
            if (t == "on") o.xfer = true;
            else if (t == "off") o.xfer = false;
            else WDB_LOG_WARN("afr: WDB_AFR_XFER='%s' is not on|off; using %s", v.c_str(), o.xfer ? "on" : "off");
        }
    }
    o.xfer_record = knob_bool(cfg, "WDB_TEST_AFR_XFER_RECORD", false);
    // Stage 2b, the deferred present (docs/stage2b/P1-present-thread.md section 10).
    o.depth = o.exec == Exec::Owner ? kDefaultDepthOwner : 0;
    {
        const std::string v = trim(cfg.get_string("WDB_AFR_DEPTH"));
        if (!v.empty() && !parse_depth(v, &o.depth))
            WDB_LOG_WARN("afr: WDB_AFR_DEPTH='%s' is not 0-%u; using %u", v.c_str(), kMaxDepth, o.depth);
    }
    {
        const std::string v = trim(cfg.get_string("WDB_TEST_AFR_MAX_IMAGES"));
        if (!v.empty()) {
            if (std::optional<uint64_t> n = parse_uint(v); n && *n <= 64) o.test_max_images = static_cast<uint32_t>(*n);
            else WDB_LOG_WARN("afr: WDB_TEST_AFR_MAX_IMAGES='%s' is not 0-64; ignored", v.c_str());
        }
    }
    {
        const std::string v = trim(cfg.get_string("WDB_TEST_AFR_PT_DELAY_MS"));
        if (!v.empty()) {
            if (std::optional<uint64_t> n = parse_uint(v); n && *n <= 1000) o.test_pt_delay_ms = static_cast<uint32_t>(*n);
            else WDB_LOG_WARN("afr: WDB_TEST_AFR_PT_DELAY_MS='%s' is not 0-1000; ignored", v.c_str());
        }
    }
    {
        const std::string v = trim(cfg.get_string("WDB_TEST_AFR_PRESENT_RESULT"));
        if (!v.empty() && !parse_present_results(v, o.test_result, &o.n_test_result))
            WDB_LOG_WARN("afr: WDB_TEST_AFR_PRESENT_RESULT='%s' is not <frame>:<suboptimal|out_of_date|surface_lost>[,...] (at most %u); ignored", v.c_str(),
                         kMaxResultHooks);
    }
    // Stage 2b transport knobs (docs/stage2b/P2-transport.md 6.4): inputs of xfer::select's decision, read nowhere else.
    {
        const std::string v = cfg.get_string("WDB_AFR_TRANSPORT");
        if (!trim(v).empty()) {
            if (std::optional<xfer::Cap> c = xfer::parse_cap(v)) o.xfer_cap = *c;
            else WDB_LOG_WARN("afr: WDB_AFR_TRANSPORT='%s' is not auto|dmabuf|hostptr|memcpy; using %s", v.c_str(), xfer::to_string(o.xfer_cap));
        }
    }
    {
        const std::string v = cfg.get_string("WDB_TEST_XFER_HANDLE");
        if (!trim(v).empty()) {
            if (std::optional<xfer::Handle> h = xfer::parse_test_handle(v)) o.xfer_handle = *h;
            else WDB_LOG_WARN("afr: WDB_TEST_XFER_HANDLE='%s' is not dma_buf|opaque_fd; using %s", v.c_str(), xfer::to_string(o.xfer_handle));
        }
    }
    {
        const std::string v = cfg.get_string("WDB_TEST_XFER_MEM");
        if (!trim(v).empty()) {
            if (std::optional<xfer::ExportMem> m = xfer::parse_export_mem(v)) o.xfer_mem = *m;
            else WDB_LOG_WARN("afr: WDB_TEST_XFER_MEM='%s' is not cached|wc; using %s", v.c_str(), xfer::to_string(o.xfer_mem));
        }
    }
    {
        const std::string v = cfg.get_string("WDB_TEST_XFER_FAIL");
        if (!trim(v).empty()) {
            if (std::optional<xfer::FailKnob> f = xfer::parse_fail(v)) o.xfer_fail = f;
            else WDB_LOG_WARN("afr: WDB_TEST_XFER_FAIL='%s' is not <dmabuf|hostptr|memcpy>:<n>, n >= 1; ignored", v.c_str());
        }
    }
    {
        const std::string v = cfg.get_string("WDB_TEST_XFER_BENCH");
        if (!trim(v).empty()) {
            if (std::optional<xfer::BenchKnob> b = xfer::parse_bench(v)) o.xfer_bench = b;
            else WDB_LOG_WARN("afr: WDB_TEST_XFER_BENCH='%s' is not 1-4 extents WxH[,WxH...]; ignored", v.c_str());
        }
    }
    {
        const std::string v = cfg.get_string("WDB_AFR_XFER_PACK");
        if (!trim(v).empty()) {
            if (std::optional<xfer::pack::Knob> k = xfer::pack::parse_knob(v)) o.xfer_pack = *k;
            else WDB_LOG_WARN("afr: WDB_AFR_XFER_PACK='%s' is not off|raw|drop|auto; using %s", v.c_str(), xfer::pack::to_string(o.xfer_pack));
        }
    }
    {
        const std::string v = cfg.get_string("WDB_AFR_PACE");
        if (!trim(v).empty()) {
            if (std::optional<pace::Mode> m = pace::parse_mode(lower_trim(v))) o.pace = *m;
            else WDB_LOG_WARN("afr: WDB_AFR_PACE='%s' is not auto|off; using %s", v.c_str(), pace::to_string(o.pace));
        }
    }
    {
        const std::string v = cfg.get_string("WDB_AFR_PACE_POLICY");
        if (!trim(v).empty()) {
            if (std::optional<pace::Policy> p = pace::parse_policy(lower_trim(v))) o.pace_policy = *p;
            else WDB_LOG_WARN("afr: WDB_AFR_PACE_POLICY='%s' is not release|image; using %s", v.c_str(), pace::to_string(o.pace_policy));
        }
    }
    o.pace_force = knob_bool(cfg, "WDB_TEST_PACE_FORCE", false);
    // Stage 2b P4 (docs/stage2b/P4-results.md section 2).
    {
        const std::string v = cfg.get_string("WDB_AFR_RESULTS");
        if (!trim(v).empty()) {
            const std::string t = lower_trim(v);
            if (t == "auto") o.results = true;
            else if (t == "off") o.results = false;
            else WDB_LOG_WARN("afr: WDB_AFR_RESULTS='%s' is not auto|off; using %s", v.c_str(), o.results ? "auto" : "off");
        }
    }
    {
        const std::string v = cfg.get_string("WDB_AFR_TS");
        if (!trim(v).empty()) {
            const std::string t = lower_trim(v);
            if (t == "both") o.ts_raw = false;
            else if (t == "raw") o.ts_raw = true;
            else WDB_LOG_WARN("afr: WDB_AFR_TS='%s' is not both|raw; using %s", v.c_str(), o.ts_raw ? "raw" : "both");
        }
    }
    {  // Ruling 60 (docs/AFR.md 5.4)
        const std::string v = cfg.get_string("WDB_AFR_BUFWRITE");
        if (!trim(v).empty()) {
            const std::string t = lower_trim(v);
            if (t == "both") o.bufw = true;
            else if (t == "owner") o.bufw = false;
            else WDB_LOG_WARN("afr: WDB_AFR_BUFWRITE='%s' is not both|owner; using %s", v.c_str(), o.bufw ? "both" : "owner");
        }
    }
    o.test_rb_late = knob_bool(cfg, "WDB_TEST_AFR_RB_LATE", false);
    {
        const std::string v = trim(cfg.get_string("WDB_TEST_AFR_RING"));
        if (!v.empty()) {
            if (std::optional<uint64_t> n = parse_uint(v); n && *n <= 65536) o.test_ring = static_cast<uint32_t>(*n);
            else WDB_LOG_WARN("afr: WDB_TEST_AFR_RING='%s' is not 0-65536; ignored", v.c_str());
        }
    }
    o.test_stale_off = knob_bool(cfg, "WDB_TEST_AFR_STALE_OFF", false);
    o.test_copyin_fail = knob_bool(cfg, "WDB_TEST_AFR_COPYIN_FAIL", false);
    // Stage 2b P8 (DECISIONS 25): the frame-start gate, off by default; its site is opt-in.
    {
        const std::string v = cfg.get_string("WDB_AFR_LATENCY");
        if (!trim(v).empty()) {
            if (std::optional<gate::Mode> m = gate::parse_mode(lower_trim(v))) o.latency = *m;
            else WDB_LOG_WARN("afr: WDB_AFR_LATENCY='%s' is not off|low|ultra; using %s", v.c_str(), gate::to_string(o.latency));
        }
    }
    {
        const std::string v = cfg.get_string("WDB_AFR_LATENCY_SITE");
        if (!trim(v).empty()) {
            if (std::optional<gate::SiteKnob> k = gate::parse_site_knob(lower_trim(v))) o.latency_site = *k;
            else WDB_LOG_WARN("afr: WDB_AFR_LATENCY_SITE='%s' is not auto|present|token|none; using auto", v.c_str());
        }
    }
    // Ruling 51: the phase offset between the two devices' frame starts, off by default.
    {
        const std::string v = cfg.get_string("WDB_AFR_PHASE");
        if (!trim(v).empty()) {
            if (std::optional<phase::Knob> k = phase::parse_knob(lower_trim(v))) o.phase = *k;
            else WDB_LOG_WARN("afr: WDB_AFR_PHASE='%s' is not off|half|<1-999 per mille>; using off", v.c_str());
        }
    }
    {
        const std::string v = cfg.get_string("WDB_TEST_AFR_PHASE_MOVER");
        if (!trim(v).empty()) {
            if (std::optional<uint8_t> m = phase::parse_mover(lower_trim(v))) o.phase_mover = *m;
            else WDB_LOG_WARN("afr: WDB_TEST_AFR_PHASE_MOVER='%s' is not early|second|a|b|faster; using early", v.c_str());
        }
    }
    {
        // Ruling 59: WDB_AFR_PHASE_MODE is the setting; WDB_TEST_AFR_PHASE_MODE, its earlier test name, still works when it is unset.
        const char* name = "WDB_AFR_PHASE_MODE";
        std::string v = lower_trim(cfg.get_string(name));
        if (v.empty()) {
            name = "WDB_TEST_AFR_PHASE_MODE";
            v = lower_trim(cfg.get_string(name));
        }
        if (v == "hold") o.phase_shift = false;
        else if (v == "space") o.phase_space = true;
        else if (!v.empty() && v != "shift") WDB_LOG_WARN("afr: %s='%s' is not shift|hold|space; using shift", name, v.c_str());
    }
    {
        const std::string v = lower_trim(cfg.get_string("WDB_TEST_AFR_PHASE_SITE"));
        if (v == "present") o.phase_site_present = true;
        else if (!v.empty() && v != "acquire") WDB_LOG_WARN("afr: WDB_TEST_AFR_PHASE_SITE='%s' is not acquire|present; using acquire", v.c_str());
    }
    {
        const std::string v = lower_trim(cfg.get_string("WDB_TEST_AFR_PHASE_SPACE_REF"));
        if (v == "pacer") o.phase_space_pacer = true;
        else if (!v.empty() && v != "measured") WDB_LOG_WARN("afr: WDB_TEST_AFR_PHASE_SPACE_REF='%s' is not measured|pacer; using measured", v.c_str());
    }
    // Stage 2b P9 (DECISIONS 22): the layer's own present queue; auto behaves as app until the kit's probe confirmed it.
    {
        const std::string v = cfg.get_string("WDB_AFR_PRESENT_QUEUE");
        if (!trim(v).empty()) {
            if (std::optional<ownq::Knob> k = ownq::parse_knob(lower_trim(v))) o.present_queue = *k;
            else WDB_LOG_WARN("afr: WDB_AFR_PRESENT_QUEUE='%s' is not auto|app|own; using auto", v.c_str());
        }
    }
    o.test_own_same_family = knob_bool(cfg, "WDB_TEST_AFR_OWN_SAME_FAMILY", false);
    o.true_done = knob_bool(cfg, "WDB_AFR_TRUE_DONE", false);  // docs/AFR.md 19.4
    {  // docs/AFR.md 19.4: when the present thread looks at records queued during one of its waits
        const std::string v = lower_trim(cfg.get_string("WDB_AFR_PT_POLL"));
        if (v == "always") o.pt_poll_always = true;
        else if (!v.empty() && v != "start") WDB_LOG_WARN("afr: WDB_AFR_PT_POLL='%s' is not start|always; using start", v.c_str());
    }
    o.profile = dsync::load_profile(cfg);  // Stage 2b P6: AFR_PROFILE lines; null unless WDB_AFR_PROFILE is set and usable
    o.depsync = dsync::parse_depsync(cfg);  // Stage 2b P6 second cut: WDB_AFR_DEPSYNC (default auto, ruling 54)
    o.depsync_set = dsync::depsync_given(cfg);
    o.depsync_rule = dsync::parse_rule(cfg);  // ruling 41: WDB_TEST_DEPSYNC_RULE (test only)
    o.depsync_presented = dsync::parse_presented_knob(cfg);  // ruling 43: WDB_AFR_DEPSYNC_PRESENTED
    o.depsync_wait = dsync::parse_wait_knob(cfg);            // ruling 57: WDB_AFR_DEPSYNC_WAIT (auto by default, ruling 67)
    o.depsync_at = dsync::parse_at_knob(cfg);                // ruling 67: WDB_AFR_DEPSYNC_AT
    {  // ruling 66: WDB_AFR_HISTORY; ruling 64: WDB_AFR_PROFILE_UNCERTAIN
        const std::string v = lower_trim(cfg.get_string("WDB_AFR_HISTORY"));
        dsync::own::Knob k = dsync::own::Knob::Sync;
        if (!dsync::own::parse_knob(v.c_str(), &k)) WDB_LOG_WARN("afr: WDB_AFR_HISTORY='%s' is not sync|own|own_pairs; using sync", v.c_str());
        o.history = static_cast<uint8_t>(k);
        const std::string u = lower_trim(cfg.get_string("WDB_AFR_PROFILE_UNCERTAIN"));
        if (u == "discard") o.profile_uncertain_discard = true;
        else if (!u.empty() && u != "transfer") WDB_LOG_WARN("afr: WDB_AFR_PROFILE_UNCERTAIN='%s' is not transfer|discard; using transfer", u.c_str());
    }
    audit::parse_options(cfg, &o);         // Stage 2b P6 audit: WDB_AFR_AUDIT*
    {  // TEST ONLY: the validation benches' negative controls (Options::test_break)
        const std::string v = lower_trim(cfg.get_string("WDB_TEST_AFR_BREAK"));
        if (v == "copyin_no_wait") o.test_break = Options::Break::CopyinNoWait;
        else if (v == "write_after_present") o.test_break = Options::Break::WriteAfterPresent;
        else if (v == "present_no_acquire_wait") o.test_break = Options::Break::PresentNoAcquireWait;
        else if (!v.empty() && v != "off") WDB_LOG_WARN("afr: WDB_TEST_AFR_BREAK='%s' is not off|copyin_no_wait|write_after_present|present_no_acquire_wait; ignored", v.c_str());
        if (o.test_break != Options::Break::Off) WDB_LOG_WARN("afr: WDB_TEST_AFR_BREAK=%s: a deliberate ordering fault for the validation benches (test only)", v.c_str());
    }
    // Verification compares B's frame with A's rendering of the same frame, which only exists when both execute it.
    if (o.verify && o.exec != Exec::Both) {
        WDB_LOG_WARN("afr: WDB_AFR_VERIFY=1 needs WDB_AFR_EXEC=both (A does not render B's frames under owner); verification is off");
        o.verify = false;
    }
    // Ruling 66: each device's own history is not what a synchronised run shows; the verify is told once.
    if (o.verify && dsync::own::inplace_on(static_cast<dsync::own::Knob>(o.history)))
        WDB_LOG_INFO("afr: WDB_AFR_HISTORY=own or own_pairs with WDB_AFR_VERIFY=1: frames that read a history kept own are expected to differ from a synchronised run "
                     "(the own history acts only under WDB_AFR_EXEC=owner; under exec=both, which the verify needs, both devices render every frame)");
    // Ruling 63, the learning run (docs/AFR.md 17.14): exec=both and verify, both devices bit-equal (or a measured noise floor).
    o.learn_pattern = o.pattern;
    o.learn.on = knob_bool(cfg, "WDB_AFR_LEARN", false);
    if (o.learn.on) {
        struct N {
            const char* name;
            uint32_t lo, hi;
            uint32_t* v;
        } const ns[] = {{"WDB_AFR_LEARN_FRAMES", 4, 1000, &o.learn.frames},
                        {"WDB_AFR_LEARN_GROUP", 1, 64, &o.learn.group},
                        {"WDB_AFR_LEARN_SETTLE", 2, 1000, &o.learn.settle},
                        {"WDB_AFR_LEARN_BASELINE", 4, 10000, &o.learn.baseline},
                        {"WDB_AFR_LEARN_REPEATS", 0, 9, &o.learn.repeats},
                        {"WDB_AFR_LEARN_RETRY_FRAMES", 8, 2000, &o.learn.retry_frames}};
        for (const N& n : ns) {
            const std::string v = trim(cfg.get_string(n.name));
            if (!v.empty() && !learn::parse_count(v.c_str(), n.lo, n.hi, n.v))
                WDB_LOG_WARN("afr: %s='%s' is not a number in %u..%u; using %u", n.name, v.c_str(), n.lo, n.hi, *n.v);
        }
        o.learn.out = trim(cfg.get_string("WDB_AFR_LEARN_OUT"));
        {  // ruling 65: level by level (1, the default) or whole images only (0)
            const std::string lv = trim(cfg.get_string("WDB_AFR_LEARN_LEVELS"));
            if (lv == "0") o.learn.levels = false;
            else if (!lv.empty() && lv != "1") WDB_LOG_WARN("afr: WDB_AFR_LEARN_LEVELS='%s' is not 0|1; using 1", lv.c_str());
            const std::string tl = trim(cfg.get_string("WDB_AFR_LEARN_TILES"));
            if (tl == "0") o.learn.tiles = false;
            else if (!tl.empty() && tl != "1") WDB_LOG_WARN("afr: WDB_AFR_LEARN_TILES='%s' is not 0|1; using 1", tl.c_str());
        }
        if (o.exec != Exec::Both || !o.verify) {
            WDB_LOG_WARN("afr: WDB_AFR_LEARN=1 needs WDB_AFR_EXEC=both and WDB_AFR_VERIFY=1 (B's frames are compared with A's); learning is off");
            o.learn.on = false;
        } else if (!(o.pattern.len == 1 && o.pattern.bits == 1)) {
            // Every frame is handed over from B and compared, so that frames of both parities are tested (an image read only
            // by the frames one device owns under ab is then tested too).
            WDB_LOG_INFO("afr: WDB_AFR_LEARN=1: pattern %s -> b for the learning run (every frame of B compared with A's)", to_string(o.pattern).c_str());
            o.pattern = *parse_pattern("b");
        }
    }
    return o;
}

void device_created(MDev& md) {
    if (!md.inst || !md.inst->afr.requested) return;
    auto* a = new AfrDev;
    a->opt = md.inst->afr;
    // Chaos exec (H10, docs/CHAOS_EXEC.md 3.10): a mismatched B that executes runs AFR; Hetero remains for one that cannot.
    OffReason why = initial_off_reason(md.icd_b.device != VK_NULL_HANDLE, md.report.caps.hetero && !md.b_executes(), md.b_usable(), md.b_executes());
    a->verify_tol = resolve_verify_tol(a->opt.verify_tol, md.report.caps.hetero);  // H9: auto = 2 under a chaos pair, 0 otherwise
    // Without a dirty tracker upload memory is A's only (memory.cpp): B would render its frames from stale constants,
    // vertices and indices. Harmless in mirror mode, where B's output is discarded; not under AFR.
    if (why == OffReason::None && !mem_b_gets_host_writes(md)) why = OffReason::NoHostMirror;
    a->off.store(static_cast<uint8_t>(why), std::memory_order_relaxed);
    a->owner.store(why == OffReason::None ? pattern_owner(a->opt.pattern, 0) : 0, std::memory_order_relaxed);
    // Stage 2b P3: the variants are recorded only while an owner route can select them; exec=both and AFR off at init say
    // "inactive" so that an operator never reads xfer=on for a run that records nothing (the test knob says "record").
    a->xfer_mode = a->opt.xfer_record ? "record" : !a->opt.xfer ? "off" : (a->opt.exec != Exec::Owner || why != OffReason::None) ? "inactive" : "on";
    // Ruling 60: GPU buffer writes go to both devices only where an owner route exists; the record-time hooks are process-wide.
    a->bufw_mode = !a->opt.bufw ? "owner" : (a->opt.exec != Exec::Owner || why != OffReason::None) ? "inactive" : "both";
    if (a->opt.bufw && a->opt.exec == Exec::Owner && why == OffReason::None) g_afr_bufw.store(true, std::memory_order_release);
    md.afr = a;  // published with the MDev (dev.mirror) after this returns
    xfer::select(md);  // xfer_select.cpp: the transport rung (prerequisites + self-test while AFR is on), AFR_XFER lines
    // P3's xfer variant owns "xfer="; P2's transport rung is reported as "transport=" (the knob is WDB_AFR_TRANSPORT).
    const char* site_knob = gate::to_string(a->opt.latency_site);
    // P9 (DECISIONS 22): the layer's own present queue, when device.cpp took one and frames can be deferred here.
    a->own_on = md.own.q != VK_NULL_HANDLE && why == OffReason::None;
    const char* own_why = md.own.q && why != OffReason::None ? "afr_off" : md.own.why;
    // Ruling 50 (b): `auto` keeps the queue it took on RADV only when the chosen route does not block (or A and B are one
    // physical device). The queue stays created and unused otherwise.
    if (a->own_on && a->opt.present_queue == ownq::Knob::Auto) {
        const XferRung rr = md.report.caps.xfer;
        const int blocks = md.report.xfer_blocks == Tri::Yes ? 1 : md.report.xfer_blocks == Tri::No ? 0 : -1;
        bool keep = true;
        own_why = ownq::auto_route_rule(md.report.xfer_two_phys, rr != XferRung::Memcpy, blocks, &keep);
        a->own_on = keep;
    }
    char own_fam[16] = "-", own_idx[16] = "-";
    if (a->own_on) {
        std::snprintf(own_fam, sizeof own_fam, "%u", md.own.family);
        std::snprintf(own_idx, sizeof own_idx, "%u", md.own.index);
    }
    WDB_LOG_INFO("AFR_INIT dev=D%u state=%s reason=%s pattern=%s exec=%s handover=%s verify=%d xfer=%s depth=%u transport=%s latency=%s latency_site=%s "
                 "present_queue=%s present_queue_knob=%s present_family=%s present_index=%s present_how=%s present_queue_why=%s bufwrite=%s",
                 dev_index(md), why == OffReason::None ? "on" : "off", to_string(why), to_string(a->opt.pattern).c_str(), to_string(a->opt.exec),
                 to_string(a->opt.handover), a->opt.verify ? 1 : 0, a->xfer_mode, a->opt.depth, xfer::to_string(md.report.caps.xfer),
                 gate::to_string(a->opt.latency), site_knob, a->own_on ? "own" : "app", ownq::to_string(a->opt.present_queue), own_fam, own_idx,
                 a->own_on ? ownq::to_string(static_cast<ownq::How>(md.own.how)) : "-", own_why, a->bufw_mode);
    if (a->opt.present_queue == ownq::Knob::Own && !a->own_on)
        WDB_LOG_WARN("AFR_PRESENT_QUEUE dev=D%u fallback=app why=%s (WDB_AFR_PRESENT_QUEUE=own: the deferred present stays on the application's queue)",
                     dev_index(md), own_why);
    // The pacer (D7) only where frames really alternate between two devices: exec=owner with AFR on. Mirror mode,
    // exec=both and AFR off at creation keep Stage 2a's lines and behaviour (F14). Allocated here, once (F9).
    if (why == OffReason::None && a->opt.exec == Exec::Owner) {
        const Pattern& pt = a->opt.pattern;
        pace::Params params;
        params.force_gpu_bound = a->opt.pace_force;
        params.policy = a->opt.pace_policy;
        const bool alternating = pt.len == 2 && (pt.bits == 0b10 || pt.bits == 0b01);
        a->pacer = new pace::Pacer(a->opt.pace, alternating, params);
        // P8: made where the pacer is (about 100 KB and 5 KB, once, F9).
        a->lat = new lat::Accounting;
        a->gate = new gate::Gate(a->opt.latency, alternating);
        if (a->opt.phase.on) {  // ruling 51 (about 1 KB, once)
            phase::Params pp;
            pp.mover = a->opt.phase_mover;
            pp.shift = a->opt.phase_shift;
            pp.space = a->opt.phase_space;
            pp.space_pacer = a->opt.phase_space_pacer;
            a->phase = new phase::Ctl(a->opt.phase, pp);
        }
        char line[448];
        const int n0 = pace::format_init_line(line, sizeof line, dev_index(md), *a->pacer);
        char kb[8];
        if (n0 > 0 && static_cast<size_t>(n0) < sizeof line)
            std::snprintf(line + n0, sizeof line - static_cast<size_t>(n0), " phase=%s phase_site=%s phase_mover=%s phase_mode=%s phase_space_ref=%s", phase::to_string(a->opt.phase, kb, sizeof kb), a->opt.phase_site_present ? "present" : "acquire",
                          a->opt.phase_mover == 1 ? "early" : a->opt.phase_mover == 2 ? "a" : a->opt.phase_mover == 3 ? "b" : a->opt.phase_mover == 4 ? "faster" : "second", a->opt.phase_space ? "space" : a->opt.phase_shift ? "shift" : "hold",
                          a->opt.phase_space_pacer ? "pacer" : "measured");
        {  // docs/AFR.md 19.4, appended: the present thread's polling rule and WDB_AFR_TRUE_DONE
            const size_t used = std::strlen(line);
            if (used < sizeof line)
                std::snprintf(line + used, sizeof line - used, " pt_poll=%s td=%d", a->opt.pt_poll_always ? "always" : "start", a->opt.true_done ? 1 : 0);
        }
        WDB_LOG_INFO("%s", line);
        td::device_created(md);  // WDB_AFR_TRUE_DONE (docs/AFR.md 19.4): nothing when the knob is off
    }
    results_device_created(md, why == OffReason::None);  // Stage 2b P4: AFR_RESULTS_INIT, ResDev when results tracking is on
    dsync::device_created(md);  // Stage 2b P6: AFR_DEP_INIT when WDB_AFR_PROFILE is set
    audit::device_created(md);  // Stage 2b P6 audit: AFR_AUDIT_INIT when WDB_AFR_AUDIT is set
}

void device_destroying(MDev& md) {
    if (!md.afr) return;
    audit::device_destroying(md);  // Stage 2b P6 audit: AFR_AUDIT_SUMMARY / AFR_PROFILE_SUGGEST / AFR_AUDIT_STATS (before dsync's images go)
    dsync::device_destroying(md);  // Stage 2b P6: its channels and pools (B is drained); AFR_DEP_SYNC_TOTAL
    results_device_destroying(md);  // Stage 2b P4: final deliveries, records dropped, fences returned (B is drained)
    td::destroy(md);  // WDB_AFR_TRUE_DONE: its fences (the watchers were joined at before_device_destroy)
    handover_dev_destroy(md);  // afr_present.cpp (E3): the layer's own pools, command buffers and fence on A and B
}

void device_free(MDev& md) {
    if (md.afr) xfer::dev_free(md);
    // Precondition (Stage 2b): the present thread has been joined (or abandoned without touching the pacer again) before
    // this point, so no pace_* call can follow.
    if (md.afr) present_thread_free(md);  // after its thread exited (before_device_destroy)
    if (md.afr) {
        delete md.afr->pacer;
        delete md.afr->lat;
        delete md.afr->gate;
        delete md.afr->phase;
        td::dev_free(md);
        results_device_free(md);
    }
    delete md.afr;
    md.afr = nullptr;
}

void turn_off(MDev& md, OffReason why) {
    AfrDev* a = md.afr;
    if (!a || why == OffReason::None) return;
    uint8_t expect = static_cast<uint8_t>(OffReason::None);
    if (!a->off.compare_exchange_strong(expect, static_cast<uint8_t>(why), std::memory_order_acq_rel)) return;  // already off
    a->owner.store(0, std::memory_order_release);
    if (a->pacer) {
        std::lock_guard<std::mutex> lk(a->pace_mu);  // leaf lock; the log line below is written after it
        a->pacer->set_off();
        if (a->gate) a->gate->set_off();  // for good (F7); the accounting keeps recording (every frame is A's now)
    }
    a->gate_epoch.fetch_add(1, std::memory_order_acq_rel);  // a sleeping gate opens at its next slice
    WDB_LOG_WARN("AFR_OFF dev=D%u reason=%s frame=%llu", dev_index(md), to_string(why), u(a->frame.load(std::memory_order_relaxed)));
    present_thread_kick(md);  // a pacing hold of the present thread ends with AFR (P7 critique 7)
}

void turn_off_at_boundary(MDev& md, OffReason why) {
    AfrDev* a = md.afr;
    if (!a || why == OffReason::None || !a->on()) return;
    uint8_t expect = static_cast<uint8_t>(OffReason::None);
    if (a->off_pending.compare_exchange_strong(expect, static_cast<uint8_t>(why), std::memory_order_acq_rel))
        WDB_LOG_INFO("AFR_OFF_PENDING dev=D%u reason=%s frame=%llu", dev_index(md), to_string(why), u(a->frame.load(std::memory_order_relaxed)));
}

uint8_t begin_present(MDev& md) {
    AfrDev* a = md.afr;
    if (!a || !a->on()) return 0;
    if (!md.b_usable()) {
        turn_off(md, OffReason::BDegraded);
        return 0;
    }
    if (!md.b_executes()) {  // a BDA replay B refused after creation (memory.cpp)
        turn_off(md, OffReason::RecordOnly);
        return 0;
    }
    return a->owner.load(std::memory_order_acquire);
}

void end_present(MDev& md, uint8_t owner, bool deferred) {
    AfrDev* a = md.afr;
    if (!a) return;
    Stats& s = stats();
    // The owner the frame's submits were routed by (route_now), before the clock moves on.
    const uint8_t routed = a->owner.load(std::memory_order_acquire);
    const uint64_t f = a->frame.fetch_add(1, std::memory_order_acq_rel);
    if (a->phase) a->phase_acq.present();  // ruling 51: the acquire this present answers is no longer ahead
    s.frames.fetch_add(1, std::memory_order_relaxed);
    (owner ? s.frames_b : s.frames_a).fetch_add(1, std::memory_order_relaxed);
    const bool was_audit = a->audit_now.load(std::memory_order_acquire);
    if (!owner && !was_audit && pattern_owner(a->opt.pattern, f)) s.owner_forced_a.fetch_add(1, std::memory_order_relaxed);

    // docs/AFR.md 5.2: a B-owned frame in which A had to run render work B could not; a clean one ends the run.
    if (routed) {
        const bool incomplete = a->incomplete_run.exchange(0, std::memory_order_acq_rel) != 0;
        const uint32_t run = next_incomplete_frames(a->incomplete_frames.load(std::memory_order_relaxed), incomplete);
        a->incomplete_frames.store(run, std::memory_order_relaxed);
        if (run >= kIncompleteFramesLimit) turn_off(md, OffReason::BIncomplete);
    }
    // Review F4: a turn-off a helper thread found during this frame applies now, at its end (this frame stayed whole).
    if (const uint8_t p = a->off_pending.exchange(0, std::memory_order_acq_rel)) turn_off(md, static_cast<OffReason>(p));

    // Stage 2b P6 audit (P6.12): an audit frame is executed by both devices (route_now: Mirror) and presented by A.
    const bool audit_next = audit::next_is_audit(a->on(), a->audit != nullptr, f, a->opt.audit_every);
    a->audit_now.store(audit_next, std::memory_order_release);
    a->owner.store(a->on() && !audit_next ? pattern_owner(a->opt.pattern, f + 1) : 0, std::memory_order_release);
    // A turn_off between the check and the store above must still leave owner 0 (F7).
    if (!a->on()) a->owner.store(0, std::memory_order_release);
    a->a_skipped.store(0, std::memory_order_relaxed);  // ruling 28: the next frame starts clean
    if (!deferred) hud::note_frame_owner(owner ? hud::kFrameOwnerB : pattern_owner(a->opt.pattern, f) ? hud::kFrameOwnerForcedA : hud::kFrameOwnerA);
}

bool xfer_record_now(const MDev& md) {
    const AfrDev* a = md.afr;
    if (!a) return false;
    return a->opt.xfer_record || (a->opt.xfer && a->opt.exec == Exec::Owner && a->on());
}

Route route_now(const MDev& md) {
    const AfrDev* a = md.afr;
    if (!a) return Route::Mirror;
    if (a->audit_now.load(std::memory_order_acquire) && a->on()) return Route::Mirror;  // Stage 2b P6 audit frame
    return route_for(a->on(), a->opt.exec, a->swapchains.load(std::memory_order_acquire) > 0, a->owner.load(std::memory_order_acquire));
}

void log_stats(const MDev* md, const char* why) {
    const AfrDev* a = md ? md->afr : nullptr;
    if (!a) return;
    const Stats& s = stats();
    const uint64_t ho = s.handovers.load(std::memory_order_relaxed);
    const uint64_t div = ho ? ho : 1;
    const OffReason off = static_cast<OffReason>(a->off.load(std::memory_order_acquire));
    char split_txt[512];
    if (split::format(split_txt, sizeof split_txt, s.handover_split) < 0) split_txt[0] = 0;

    WDB_LOG_INFO("AFR_STATS why=%s state=%s off_reason=%s pattern=%s exec=%s frame=%llu frames=%llu frames_a=%llu frames_b=%llu owner_forced_a=%llu "
                 "swapchains=%u handovers=%llu handover_fail=%llu handover_bytes=%llu handover_wait_us_avg=%llu handover_copy_us_avg=%llu "
                 "handover_us_p50=%llu handover_us_p99=%llu handover_us_max=%llu a_cbs_exec=%llu a_cbs_skipped=%llu b_cbs_exec=%llu b_cbs_skipped=%llu "
                 "cbs_both=%llu cbs_b_incomplete=%llu verify_ok=%llu verify_mismatch=%llu xfer=%s xfer_cbs=%llu xfer_empty=%llu xfer_bad=%llu "
                 "xfer_partial=%llu xfer_cmds=%llu xfer_live=%lld a_cbs_xfer=%llu b_cbs_xfer=%llu cbs_xfer_partial=%llu cbs_xfer_full=%llu "
                 "cbs_xfer_lost=%llu "
                 "depth=%u pt=%s presents_stage2a=%llu presents_inline=%llu presents_deferred_b=%llu presents_deferred_a=%llu presents_stale=%llu "
                 "present_blocked=%llu present_blocked_us_max=%llu depth_overflow=%llu depth_hist=%llu/%llu/%llu/%llu late_results=%llu "
                 "acquire_polls=%llu acquire_poll_path=%llu acquire_late_errors=%llu drains=%llu drain_us_max=%llu pt_wait_b_us_p50=%llu "
                 "pt_wait_b_us_p99=%llu pt_wait_b_us_max=%llu release_lat_us_p50=%llu release_lat_us_p99=%llu release_lat_us_max=%llu "
                 "app_present_us_p50=%llu app_present_us_p99=%llu app_present_us_max=%llu b_submit_watch_trips=%llu bwatch_full=%llu "
                 "pt_present_errors=%llu presents_not_deferrable=%llu not_deferrable_stype=%u aq_wait_app_us_p99=%llu aq_wait_app_us_max=%llu "
                 "aq_wait_pt_us_p99=%llu aq_wait_pt_us_max=%llu "
                 "transport=%s transport_cap=%s xfer_channels=%llu xfer_channel_fail=%llu xfer_fallbacks=%llu xfer_bytes=%llu xfer_host_us_avg=%llu "
                 "xfer_misuse=%llu present_queue=%s presents_own=%llu own_fallbacks=%llu own_copyin_us_p50=%llu own_copyin_us_p99=%llu "
                 "own_copyin_us_max=%llu handover_diag_us_p50=%llu handover_diag_us_p99=%llu handover_diag_us_max=%llu "
                 "handover_host_leg_us_p50=%llu handover_host_leg_us_p99=%llu handover_host_leg_us_max=%llu stage2a_held_us_p50=%llu "
                 "stage2a_held_us_p99=%llu stage2a_held_us_max=%llu live=%s verify_ok_tol=%llu drains_destroy=%llu%s",
                 why, off == OffReason::None ? "on" : "off", to_string(off), to_string(a->opt.pattern).c_str(), to_string(a->opt.exec),
                 u(a->frame.load(std::memory_order_relaxed)), u(s.frames.load()), u(s.frames_a.load()), u(s.frames_b.load()), u(s.owner_forced_a.load()),
                 a->swapchains.load(std::memory_order_relaxed), u(ho), u(s.handover_fail.load()), u(s.handover_bytes.load()),
                 u(s.handover_wait_ns.load() / div / 1000), u(s.handover_copy_ns.load() / div / 1000), u(s.handover_us.percentile_ns(50) / 1000),
                 u(s.handover_us.percentile_ns(99) / 1000), u(s.handover_us.max_ns() / 1000), u(s.a_cbs_exec.load()), u(s.a_cbs_skipped.load()),
                 u(s.b_cbs_exec.load()), u(s.b_cbs_skipped.load()), u(s.cbs_both.load()), u(s.cbs_b_incomplete.load()), u(s.verify_ok.load()),
                 u(s.verify_mismatch.load()), a->xfer_mode, u(s.xfer_cbs.load()), u(s.xfer_empty.load()), u(s.xfer_bad.load()), u(s.xfer_partial.load()),
                 u(s.xfer_cmds.load()), static_cast<long long>(s.xfer_live.load()), u(s.a_cbs_xfer.load()), u(s.b_cbs_xfer.load()),
                 u(s.cbs_xfer_partial.load()), u(s.cbs_xfer_full.load()), u(s.cbs_xfer_lost.load()),
                 a->opt.depth, a->pt.load(std::memory_order_acquire) ? "on" : "off", u(s.presents_stage2a.load()),
                 u(s.presents_inline.load()), u(s.presents_deferred_b.load()), u(s.presents_deferred_a.load()), u(s.presents_stale.load()),
                 u(s.present_blocked.load()), u(s.present_blocked_us_max.load()), u(s.depth_overflow.load()), u(s.depth_hist[0].load()),
                 u(s.depth_hist[1].load()), u(s.depth_hist[2].load()), u(s.depth_hist[3].load()), u(s.late_results.load()), u(s.acquire_polls.load()),
                 u(s.acquire_poll_path.load()), u(s.acquire_late_errors.load()), u(s.drains.load()), u(s.drain_us_max.load()),
                 u(s.pt_wait_b.percentile_ns(50) / 1000), u(s.pt_wait_b.percentile_ns(99) / 1000), u(s.pt_wait_b.max_ns() / 1000),
                 u(s.release_lat.percentile_ns(50) / 1000), u(s.release_lat.percentile_ns(99) / 1000), u(s.release_lat.max_ns() / 1000),
                 u(s.app_present.percentile_ns(50) / 1000), u(s.app_present.percentile_ns(99) / 1000), u(s.app_present.max_ns() / 1000),
                 u(s.b_submit_watch_trips.load()), u(s.bwatch_full.load()), u(s.pt_present_errors.load()), u(s.presents_not_deferrable.load()),
                 s.not_deferrable_stype.load(), u(s.aq_wait_app.percentile_ns(99) / 1000), u(s.aq_wait_app.max_ns() / 1000),
                 u(s.aq_wait_pt.percentile_ns(99) / 1000), u(s.aq_wait_pt.max_ns() / 1000),
                 xfer::to_string(xfer::live(*md)), xfer::to_string(md->report.caps.xfer), u(s.xfer_channels.load()),
                 u(s.xfer_channel_fail.load()), u(s.xfer_fallbacks.load()), u(s.xfer_bytes.load()),
                 u(s.xfer_host_ns.load() / std::max<uint64_t>(1, s.xfer_host_steps.load()) / 1000), u(s.xfer_misuse.load()),
                 a->own_on ? "own" : "app", u(s.presents_own.load()), u(s.own_fallbacks.load()), u(s.own_copyin.percentile_ns(50) / 1000),
                 u(s.own_copyin.percentile_ns(99) / 1000), u(s.own_copyin.max_ns() / 1000), u(s.handover_diag_us.percentile_ns(50) / 1000),
                 u(s.handover_diag_us.percentile_ns(99) / 1000), u(s.handover_diag_us.max_ns() / 1000),
                 u(s.handover_host_leg_us.percentile_ns(50) / 1000), u(s.handover_host_leg_us.percentile_ns(99) / 1000),
                 u(s.handover_host_leg_us.max_ns() / 1000), u(s.stage2a_held_us.percentile_ns(50) / 1000),
                 u(s.stage2a_held_us.percentile_ns(99) / 1000), u(s.stage2a_held_us.max_ns() / 1000), live::to_string(live::state()),
                 u(s.verify_ok_tol.load()), u(s.drains_destroy.load()), split_txt);
    // Ruling 60: its own line right after AFR_STATS (AFR_STATS is near the log's line limit). Render command buffers submitted under
    // an owner route (A's half), how many ran on both devices, how many of those for a GPU buffer write and how many for that alone.
    {
        const uint64_t sub = s.cbs_submitted.load(), ren = s.cbs_render.load(), both = s.cbs_both.load(), frames = s.frames.load();
        const uint64_t owner_only = ren > both ? ren - both : 0;
        WDB_LOG_INFO("AFR_BUFW why=%s bufwrite=%s frames=%llu cbs_submitted=%llu cbs_render=%llu cbs_owner_only=%llu cbs_both=%llu bufw_both=%llu "
                     "bufw_only=%llu bufw_storage=%llu bufw_unreflected=%llu bufw_bda=%llu bufw_xfer=%llu owner_only_pct=%llu.%llu "
                     "render_per_frame=%llu.%llu owner_only_per_frame=%llu.%llu",
                     why, a->bufw_mode, u(frames), u(sub), u(ren), u(owner_only), u(both), u(s.bufw_both.load()), u(s.bufw_only.load()),
                     u(s.bufw_storage.load()), u(s.bufw_unreflected.load()), u(s.bufw_bda.load()), u(s.bufw_xfer.load()),
                     u(ren ? owner_only * 100 / ren : 0), u(ren ? owner_only * 1000 / ren % 10 : 0), u(frames ? ren / frames : 0),
                     u(frames ? ren * 10 / frames % 10 : 0), u(frames ? owner_only / frames : 0), u(frames ? owner_only * 10 / frames % 10 : 0));
    }
    // Ruling 58: its own line right after AFR_STATS (AFR_STATS is near the log's line limit), only when WDB_AFR_XFER_PACK is set.
    if (a->opt.xfer_pack != xfer::pack::Knob::Off) {
        char pack_txt[1600];
        if (xfer::pack::stats_text(a->opt.xfer_pack, pack_txt, sizeof pack_txt) > 0) WDB_LOG_INFO("AFR_XFER_PACK_STATS why=%s%s", why, pack_txt);
    }
    results_log_stats(*md, why);  // Stage 2b P4: AFR_RESULTS next to AFR_STATS (only with results tracking)
    if (!a->pacer) return;
    // The window statistics are taken and cleared under pace_mu (periodic and forced lines can race); the rest is read
    // lock-free. Formatted and logged after the lock is released.
    pace::WindowSnap w;  // ~6.5 KB on the stack; log_stats runs at most once a second per device
    pace::Mode mode;
    {
        std::lock_guard<std::mutex> lk(md->afr->pace_mu);
        a->pacer->take_window(w);
        mode = a->pacer->mode();
    }
    char line[4352];
    const int pn = pace::format_pace_line(line, sizeof line, why, dev_index(*md), mode, a->pacer->stats(), w);
    if (pn > 0 && static_cast<size_t>(pn) < sizeof line) {
        size_t used = static_cast<size_t>(pn);
        const int qn = phase::format_fields(line + pn, sizeof line - static_cast<size_t>(pn), a->phase);  // ruling 51, appended
        if (qn > 0 && used + static_cast<size_t>(qn) < sizeof line) {
            used += static_cast<size_t>(qn);
            td::format_fields(line + used, sizeof line - used, *md);  // WDB_AFR_TRUE_DONE (docs/AFR.md 19.4), appended
        }
    }
    WDB_LOG_INFO("%s", line);
    // P8 (DECISIONS 25): AFR_LAT formatted without the lock, its window cleared under it (two readers must not both clear);
    // AFR_GATE lock-free, with the site in effect.
    if (a->lat) {
        lat::format_lat_line(line, sizeof line, a->lat->stats(), why, dev_index(*md), false);
        {
            std::lock_guard<std::mutex> lk(md->afr->pace_mu);
            lat::clear_window_stats(a->lat->stats());
        }
        WDB_LOG_INFO("%s", line);
    }
    if (a->gate) {
        gate::SiteChoice sc;
        gate::Mode gm;
        gate::TokenLine tk;
        tk.facts = token_facts(*md);  // the tracker's own lock, before pace_mu (both leaves)
        {
            std::lock_guard<std::mutex> lk(md->afr->pace_mu);
            sc = gate::choose_site(a->opt.latency_site, a->opt.engine, a->probe, tk.facts);
            gm = a->gate->mode();
        }
        tk.waits = a->token_waits.load(std::memory_order_relaxed);
        tk.held = a->token_held.load(std::memory_order_relaxed);
        tk.warmup = a->token_warmup.load(std::memory_order_relaxed);
        tk.have_lead = a->token_lead_set.load(std::memory_order_relaxed) != 0;
        tk.lead = a->token_lead.load(std::memory_order_relaxed);
        gate::format_gate_line(line, sizeof line, a->gate->stats(), gm, gate::to_string(sc.site), why, dev_index(*md), sc.why, &tk);
        WDB_LOG_INFO("%s", line);
    }
}

// ---- Stage 2b D7: the pacer --------------------------------------------------------------------------------
namespace {

// A release seen by the pacer, logged (DEBUG AFR_PACE_FRAME) from a copy after pace_mu is released.
void release_common(MDev& md, const pace::FrameIn& f, uint64_t t_release, pace::Why why, bool is_inline, const lat::FrameTimes* lt) {
    AfrDev* a = md.afr;
    if (!a || !a->pacer) return;
    pace::FrameLog l;
    lat::FrameSplit split;
    {
        std::lock_guard<std::mutex> lk(a->pace_mu);
        l.prev_release = a->pacer->prev_release_ns();
        if (is_inline) a->pacer->on_inline(f, t_release);
        else a->pacer->on_release(f, t_release, why);
        l.why = static_cast<pace::Why>(a->pacer->stats().g_last_why.load(std::memory_order_relaxed));
        l.interval_ns = a->pacer->interval_ns();
        // P8, in the same section (integration note 4.2 / 4.3): the frame's age and split, and the gate's view of the release
        if (lt && a->lat) split = a->lat->record(*lt);
        if (lt && a->gate) a->gate->on_release(lt->frame, lt->t_gpu_done ? lt->t_gpu_done : t_release, t_release);
        // Ruling 51: the frame's completion as the pacer's estimators took it (an earlier poll's, else the ready time)
        if (a->phase) a->phase->on_done(f.frame, f.owner, f.ready_known ? (f.t_done ? f.t_done : f.t_ready) : 0, f.t_boundary);
    }
    if (!::wdb::log::enabled(::wdb::log::Level::Debug)) return;
    if (lt && a->lat) {
        char ll[512];
        lat::format_frame_line(ll, sizeof ll, *lt, split);
        WDB_LOG_DEBUG("%s", ll);
    }
    l.frame = f.frame;
    l.owner = f.owner;
    l.t_boundary = f.t_boundary;
    l.t_ready = f.t_ready;
    l.ready_known = f.ready_known;
    l.t_release = t_release;
    char line[256];
    pace::format_frame_line(line, sizeof line, l);
    WDB_LOG_DEBUG("%s", line);
}

}  // namespace

void note_kick(MDev& md) {
    AfrDev* a = md.afr;
    if (!a || !a->pacer) return;
    if (a->kick_ns.load(std::memory_order_relaxed) != 0) return;  // one relaxed load per submit once the frame has its kick
    uint64_t zero = 0;
    a->kick_ns.compare_exchange_strong(zero, mono_ns(), std::memory_order_relaxed);
}

uint64_t take_kick(MDev& md) {
    AfrDev* a = md.afr;
    return a ? a->kick_ns.exchange(0, std::memory_order_relaxed) : 0;
}

bool pace_enabled(const MDev& md) { return md.afr && md.afr->pacer; }

uint64_t pace_boundary(MDev& md, uint64_t t_boundary) {
    AfrDev* a = md.afr;
    if (!a || !a->pacer) return 0;
    uint64_t kick = take_kick(md);
    const uint64_t prev = a->last_boundary_ns.exchange(t_boundary, std::memory_order_relaxed);
    if (kick == 0) kick = prev;  // no forwarded submit: the frame's work cannot have started before the previous present
    // Ruling 51: the phase offset's holds are the layer's, not the application's CPU time; the pacer's GPU-bound test sees the
    // cadence without them (else a hold would read as a CPU-bound application and switch pacing and the offset off).
    const uint64_t held = a->phase_held_ns.load(std::memory_order_relaxed);
    std::lock_guard<std::mutex> lk(a->pace_mu);
    a->pacer->on_boundary(t_boundary > held ? t_boundary - held : t_boundary);
    return kick;
}

pace::Decision pace_decide(MDev& md, const pace::FrameIn& f, bool next_ready) {
    AfrDev* a = md.afr;
    if (!a || !a->pacer) return {f.t_ready, 0, pace::Why::Off};
    std::lock_guard<std::mutex> lk(a->pace_mu);
    return a->pacer->decide(f, next_ready);
}

void pace_released(MDev& md, const pace::FrameIn& f, uint64_t t_release, pace::Why why, const lat::FrameTimes* lt) {
    release_common(md, f, t_release, why, false, lt);
}

void pace_inline(MDev& md, const pace::FrameIn& f, uint64_t t_release, const lat::FrameTimes* lt) {
    release_common(md, f, t_release, pace::Why::Inline, true, lt);
}

void pace_flush(MDev& md) {
    AfrDev* a = md.afr;
    if (!a || !a->pacer) return;
    std::lock_guard<std::mutex> lk(a->pace_mu);
    a->pacer->flush();
}

void pace_reset(MDev& md, pace::Reset r) {
    AfrDev* a = md.afr;
    if (!a || !a->pacer) return;
    {
        std::lock_guard<std::mutex> lk(a->pace_mu);
        a->pacer->reset(r);
        if (a->lat) a->lat->reset();
        if (a->gate) a->gate->reset(r == pace::Reset::Hard ? gate::Reset::Hard : gate::Reset::Soft);
        if (a->phase) a->phase->reset();
        if (a->phase) a->phase_acq.reset();
        if (r == pace::Reset::Hard) a->tmap.reset();  // a new swapchain: learn the token-to-frame lead again
    }
    a->gate_epoch.fetch_add(1, std::memory_order_acq_rel);
}

// ---- Stage 2b P8: frame-age accounting and the frame-start gate ---------------------------------------------------
namespace {
// An opaque id of the calling thread for the site probe (unique among live threads).
uint64_t thread_tag() {
    thread_local char tag;
    return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&tag));
}
}  // namespace

bool lat_enabled(const MDev& md) { return md.afr && md.afr->lat; }

void lat_call(MDev& md, uint64_t frame, uint8_t owner, uint64_t kick, uint64_t t_call, VkQueue queue, uint64_t* t_start, uint64_t* gate_ns) {
    *t_start = *gate_ns = 0;
    AfrDev* a = md.afr;
    if (!a || !a->gate) return;
    {
        std::lock_guard<std::mutex> lk(a->pace_mu);
        if (a->opt.latency_site == gate::SiteKnob::Present) {
            a->probe.on_present(thread_tag(), static_cast<uint64_t>(reinterpret_cast<uintptr_t>(queue)));
            a->probe_refused.store(a->probe.state() == gate::SiteProbe::State::Refused ? 1 : 0, std::memory_order_relaxed);
        }
        a->gate->on_call(frame, owner, kick, t_call);
        a->tmap.on_call(frame);  // P8 token site: the lead from the latest token to this present call
    }
    *t_start = a->start_ns.exchange(0, std::memory_order_acq_rel);
    *gate_ns = a->gate_ns.exchange(0, std::memory_order_acq_rel);
}

void lat_gpu_done(MDev& md, uint64_t frame, uint8_t owner, uint64_t t, bool exact) {
    AfrDev* a = md.afr;
    if (!a || !a->gate) return;
    std::lock_guard<std::mutex> lk(a->pace_mu);
    a->gate->on_done(frame, owner, t, exact);
}

void lat_a_done(MDev& md, uint64_t frame, uint64_t t) {
    AfrDev* a = md.afr;
    if (!a || !a->lat) return;
    std::lock_guard<std::mutex> lk(a->pace_mu);
    a->lat->record_a_done(frame, t);
    if (a->pacer) a->pacer->on_image_done(frame, t);
}

gate::SiteChoice gate_site(MDev& md) {
    AfrDev* a = md.afr;
    if (!a || !a->gate) return {};
    const gate::TokenFacts tk = token_facts(md);
    std::lock_guard<std::mutex> lk(a->pace_mu);
    return gate::choose_site(a->opt.latency_site, a->opt.engine, a->probe, tk);
}

namespace {
// The gate's sleep and the start it gives (both sites). No layer lock is held: only the application's own synchronisation of
// the queue (site present) or of nothing (site token, a host wait). Sliced at 2 ms; device loss, a swapchain destroy or replace,
// a wait-idle and AFR off move gate_epoch and open the gate at the next slice.
void gate_sleep_and_start(AfrDev* a, uint64_t next_frame, const gate::Decision& d, uint64_t epoch) {
    constexpr uint64_t kSlice = 2'000'000;
    for (uint64_t now = mono_ns();; now = mono_ns()) {
        const uint64_t until = gate::sleep_until_slice(now, d.start_at, kSlice, epoch, a->gate_epoch.load(std::memory_order_acquire));
        if (!until || a->a_lost.load(std::memory_order_acquire)) break;
        std::this_thread::sleep_for(std::chrono::nanoseconds(until - now));
    }
    const uint64_t t = mono_ns();
    {
        std::lock_guard<std::mutex> lk(a->pace_mu);
        a->gate->on_start(next_frame, t);
    }
    a->start_ns.store(t, std::memory_order_release);
    a->gate_ns.store(d.delay_ns, std::memory_order_release);
}
}  // namespace

bool gate_wants_token(const MDev& md) {
    const AfrDev* a = md.afr;
    return a && a->gate && a->opt.latency != gate::Mode::Off &&
           (a->opt.latency_site == gate::SiteKnob::Auto || a->opt.latency_site == gate::SiteKnob::Token);
}

gate::TokenFacts token_facts(const MDev& md) {
    gate::TokenFacts tk;
    ::wdb::mirror::dep::FrameEnd fe;  // qualified: afr_audit_logic.h brings afr::dep into scope
    if (!::wdb::mirror::dep::frame_end_of(md, &fe)) return tk;
    tk.found = fe.found;
    tk.sem = fe.sem;
    tk.candidates = fe.candidates;
    tk.sig_tid = fe.sig_tid;
    tk.waiter_tid = fe.waiter_tid;
    tk.waits_seq = fe.waits_seq;
    return tk;
}

void gate_token(MDev& md, const VkSemaphoreWaitInfo* info) {
    AfrDev* a = md.afr;
    if (!gate_wants_token(md) || !info || info->semaphoreCount != 1 || !info->pSemaphores || !info->pValues) return;
    const gate::TokenFacts tk = token_facts(md);
    if (!tk.found) return;
    const void* sem = checked(info->pSemaphores[0]);
    const uint64_t v = info->pValues[0], tid = ::wdb::mirror::dep::thread_id();
    gate::Decision d;
    uint64_t epoch, next_frame;
    {
        std::lock_guard<std::mutex> lk(a->pace_mu);
        if (!gate::is_token_wait(tk, 1, sem, tid, v, a->token_sem == sem ? a->token_last_v : 0)) return;
        a->token_sem = sem;
        a->token_last_v = v;
        a->token_waits.fetch_add(1, std::memory_order_relaxed);
        a->tmap.on_token(v);
        if (gate::choose_site(a->opt.latency_site, a->opt.engine, a->probe, tk).site != gate::Site::Token) return;
        if (!a->tmap.next_frame(v, &next_frame)) {
            a->token_warmup.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        a->token_lead.store(static_cast<int64_t>(next_frame) - static_cast<int64_t>(v), std::memory_order_relaxed);
        a->token_lead_set.store(1, std::memory_order_relaxed);
        d = a->gate->decide(mono_ns(), next_frame, pattern_owner(a->opt.pattern, next_frame));
        epoch = a->gate_epoch.load(std::memory_order_acquire);
    }
    if (d.delay_ns) a->token_held.fetch_add(1, std::memory_order_relaxed);
    gate_sleep_and_start(a, next_frame, d, epoch);
}

void gate_hold(MDev& md, uint64_t next_frame, VkResult res) {
    AfrDev* a = md.afr;
    // Only an explicit opt-in ever reaches the decision (DECISIONS 25); an error result is never delayed (the application is
    // about to recreate or exit).
    if (!a || !a->gate || a->opt.latency == gate::Mode::Off || a->opt.latency_site != gate::SiteKnob::Present || res < 0) return;
    gate::Decision d;
    uint64_t epoch;
    {
        std::lock_guard<std::mutex> lk(a->pace_mu);
        if (gate::choose_site(a->opt.latency_site, a->opt.engine, a->probe).site != gate::Site::Present) return;
        d = a->gate->decide(mono_ns(), next_frame, pattern_owner(a->opt.pattern, next_frame));
        epoch = a->gate_epoch.load(std::memory_order_acquire);
    }
    // Only the application's own synchronisation of the queue is held across the sleep (integration note 5).
    gate_sleep_and_start(a, next_frame, d, epoch);
}

// Ruling 51. The site is the return of the application's acquire, not of its present: in a frame loop (wait for an own fence,
// acquire, record, submit, present) the acquire is the last call that can block before the frame's first submit, so a
// delay there moves that submit one for one. A delay at the present's return can be absorbed by the application's own
// fence wait or by an acquire that waits for an image (both come after it): measured as the application's frames-in-flight
// fence in wdb_smoke (retire) and the layer's acquire poll while records are queued (acquire_afr). Only the application's
// own synchronisation of the swapchain is held across the sleep (no layer lock).
namespace {
void phase_hold(MDev& md, AfrDev* a, uint64_t frame, uint8_t owner, uint64_t timeout);
}  // namespace

void phase_start(MDev& md, uint64_t timeout) {
    AfrDev* a = md.afr;
    if (!a || !a->phase || !a->pacer || !a->on()) return;
    if (a->opt.phase_site_present) return;  // ruling 59: WDB_TEST_AFR_PHASE_SITE=present holds at the present's return instead
    if (!a->phase_acq.acquire()) {  // an earlier acquire is not presented yet: frame/owner name that one's frame, not this
        a->phase->note(phase::Why::Ahead);
        return;
    }
    if (timeout == 0) {  // the application asked not to wait
        a->phase->note(phase::Why::NoWait);
        return;
    }
    const uint64_t frame = a->frame.load(std::memory_order_acquire);
    if (a->phase_frame.exchange(frame, std::memory_order_acq_rel) == frame) return;  // one decision per frame
    phase_hold(md, a, frame, a->owner.load(std::memory_order_acquire), timeout);
}

// Ruling 59 (WDB_TEST_AFR_PHASE_SITE=present, space mode only): the same start spacing held at the return of the application's
// vkQueuePresentKHR, before the frame's own synchronisation: the application's next frame (`next`) starts after it.
void phase_present_return(MDev& md, uint64_t next, VkResult res) {
    AfrDev* a = md.afr;
    if (!a || !a->phase || !a->pacer || !a->on() || !a->opt.phase_site_present || !a->phase->space_mode() || res < 0) return;
    if (a->phase_frame.exchange(next, std::memory_order_acq_rel) == next) return;
    phase_hold(md, a, next, pattern_owner(a->opt.pattern, next), UINT64_MAX);
}

namespace {
void phase_hold(MDev& md, AfrDev* a, uint64_t frame, uint8_t owner, uint64_t timeout) {
    (void)md;
    phase::Decision d;
    uint64_t epoch;
    {
        std::lock_guard<std::mutex> lk(a->pace_mu);
        phase::Inputs in;
        in.period_ns = 2 * a->pacer->interval_ns();
        in.gpu_bound = a->pacer->gpu_bound();
        in.alternating = a->pacer->alternating();
        in.warm = a->pacer->warm();
        in.svc_a_ns = a->pacer->service_ns(0);
        in.svc_b_ns = a->pacer->service_ns(1);
        in.gate_ns = a->gate_ns.load(std::memory_order_acquire);  // the latency gate's delay for this frame (taken at its present)
        d = a->phase->space_mode() ? a->phase->space(frame, mono_ns(), in) : a->phase->decide(frame, owner, in);
        epoch = a->gate_epoch.load(std::memory_order_acquire);
        if (!d.hold_ns) a->phase->on_start(mono_ns());
    }
    if (d.hold_ns > timeout) d.hold_ns = timeout;  // never longer than the application allowed its acquire to wait
    if (!d.hold_ns) return;
    constexpr uint64_t kSlice = 2'000'000;
    const uint64_t t0 = mono_ns(), until_at = t0 + d.hold_ns;
    for (uint64_t now = t0;; now = mono_ns()) {
        const uint64_t until = gate::sleep_until_slice(now, until_at, kSlice, epoch, a->gate_epoch.load(std::memory_order_acquire));
        if (!until || a->a_lost.load(std::memory_order_acquire)) break;
        std::this_thread::sleep_for(std::chrono::nanoseconds(until - now));
    }
    const uint64_t t1 = mono_ns();
    a->phase_held_ns.fetch_add(t1 - t0, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lk(a->pace_mu);
    a->phase->on_start(t1);
}
}  // namespace

void note_a_lost(MDev& md) {
    if (AfrDev* a = md.afr) a->gate_epoch.fetch_add(1, std::memory_order_acq_rel);
}

void note_submit_thread(MDev& md, VkQueue queue) {
    AfrDev* a = md.afr;
    if (!a || !a->gate || a->opt.latency_site != gate::SiteKnob::Present || a->probe_refused.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> lk(a->pace_mu);
    a->probe.on_submit(thread_tag(), static_cast<uint64_t>(reinterpret_cast<uintptr_t>(queue)));
    if (a->probe.state() == gate::SiteProbe::State::Refused) a->probe_refused.store(1, std::memory_order_relaxed);
}

void note_a_skipped(MDev& md) {
    AfrDev* a = md.afr;
    if (a && !a->a_skipped.load(std::memory_order_relaxed)) a->a_skipped.store(1, std::memory_order_relaxed);
}

bool frame_a_skipped(const MDev& md) { return md.afr && md.afr->a_skipped.load(std::memory_order_relaxed) != 0; }

}  // namespace wdb::mirror::afr
