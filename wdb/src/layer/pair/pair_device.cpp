// Pair mode: the backend choice, entry and exit, what the application may see of a pair device, health polling, statistics and
// the name tables (design 2, 9.1 pair_device.cpp; ruling 75 Q2, Q7, PMR-3, PMR-4).
#include <algorithm>
#include <atomic>
#include <memory>
#include <stdexcept>
#include <cinttypes>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "common/log.h"
#include "common/sigdefer.h"
#include "layer/guard.h"
#include "layer/hide.h"
#include "layer/mirror/afr.h"
#include "layer/mirror/policy.h"
#include "layer/pair/pair.h"
#include "layer/pair/pair_diag.h"
#include "layer/pair/pair_internal.h"

namespace wdb::pair {
namespace {

// ---- what pair mode shows the application (design 2.4 + ruling 75 PMR-3) ----------------------------------------------------
// The allow-list is the two-device mode's (codegen/mirror_allow.txt: anything not listed there is hidden) minus these, which pair
// mode hides explicitly even where the mirror's list would show them, so the reason stays written down here.
const char* const kPairHidden[] = {
    // BVHs hold addresses and are built from per-card inputs (REVIEW2 B.9); out of milestone scope
    "VK_KHR_acceleration_structure", "VK_KHR_ray_query", "VK_KHR_ray_tracing_pipeline", "VK_KHR_ray_tracing_maintenance1",
    "VK_KHR_ray_tracing_position_fetch", "VK_KHR_deferred_host_operations",
    // any import is a card-A-only object: while it lives nothing may run on card B (INTERFACE.md 2.3)
    "VK_KHR_external_memory_fd", "VK_EXT_external_memory_dma_buf", "VK_EXT_external_memory_host",
    // card A's clock while card B's frames are timed with B's
    "VK_KHR_calibrated_timestamps", "VK_EXT_calibrated_timestamps",
    // writes into shared memory from whichever card runs
    "VK_AMD_buffer_marker",
    // PMR-3: work the classifier cannot see (shader objects), pipelines without SPIR-V to reflect, CPU writes into device-local
    // images that no twin carries
    "VK_EXT_shader_object", "VK_EXT_shader_module_identifier", "VK_KHR_pipeline_binary", "VK_EXT_host_image_copy",
    // the layer owns tagging
    "VK_WDB_pair",
};

// Round 5 (ruling 93b, task 4): WDB_PAIR_RT=1 shows ray tracing (these six: the first six of kPairHidden; the mirror hides them too).
// The layer then classifies acceleration-structure work (pair_cmd.cpp, kPcAccel; place_cb's rule: such a list runs on both cards).
// Process-wide (set at vkCreateInstance from the knob, read by the extension and feature filters).
const char* const kRtExts[] = {"VK_KHR_acceleration_structure", "VK_KHR_ray_query", "VK_KHR_ray_tracing_pipeline", "VK_KHR_ray_tracing_maintenance1",
                               "VK_KHR_ray_tracing_position_fetch", "VK_KHR_deferred_host_operations"};
std::atomic<bool> g_rt_shown{false};
bool rt_ext(const char* name) {
    for (const char* h : kRtExts)
        if (!std::strcmp(h, name)) return true;
    return false;
}

// Round 12 (M11-EXTENSIONS.md): the WDB_PAIR_SHOW tokens shown (pair_logic.h kShow*: show_decide at vkCreateInstance; process-wide as
// g_rt_shown). The default-shown extensions (pair_logic.h kShowDefault) need no knob.
std::atomic<uint32_t> g_show{0};
// Round 12b (REVIEW-L11 L11-5): WDB_PAIR_SHOW_DEFAULTS=0 hides the default-shown extensions too (kShowDefault), so that one build can be
// measured with and without them (with it and WDB_PAIR_SHOW unset the extension list is 5e1e100's). Process-wide, decided at vkCreateInstance.
std::atomic<bool> g_show_def{true};
// C4 (SN2-FASTER-AFR.md): the driver's test hook that makes a one-card batch predicate on the owner as the non-owner card would; ghost mode with
// WDB_PAIR_SPLIT=1 needs it (a launcher whitelist entry), else it is refused (DRY=2).
bool split_onecard_test() {
    const char* e = std::getenv("RADV_PAIR_TEST_SPLIT_ONECARD");
    return e && !std::strcmp(e, "1");
}
bool def_shown(const char* name) { return g_show_def.load(std::memory_order_relaxed) && show_default(name); }
bool knob_shown(const char* name) {
    const uint32_t b = show_bit_of(name);
    return b && (g_show.load(std::memory_order_relaxed) & b);
}

bool pair_hidden(const char* name) {
    if (g_rt_shown.load(std::memory_order_relaxed) && rt_ext(name)) return false;
    if (knob_shown(name)) return false;  // round 12: calibrated timestamps, module identifiers under WDB_PAIR_SHOW
    for (const char* h : kPairHidden)
        if (!std::strcmp(h, name)) return true;
    return false;
}

// True when the application may see (list, enable) `name` on a pair device.
bool ext_shown(const char* name) {
    if (name && g_rt_shown.load(std::memory_order_relaxed) && rt_ext(name)) return true;  // round 5: WDB_PAIR_RT=1
    if (name && (knob_shown(name) || def_shown(name))) return true;                   // round 12: WDB_PAIR_SHOW, the default list
    return name && mirror::ext_visible_to_app(name) && !pair_hidden(name);
}

std::string hidden_list() {
    std::string s;
    for (const char* h : kPairHidden) {
        if (!pair_hidden(h)) continue;
        if (!s.empty()) s += ',';
        s += h;
    }
    return s;
}

// The feature filter: the mirror's hide set (every device extension the mirror does not show, and sparse) plus pair mode's own
// (round 5: without the ray-tracing extensions under WDB_PAIR_RT=1; round 12: without the default-shown extensions and those WDB_PAIR_SHOW
// shows). One set per (ray tracing, shown tokens), made once and kept.
const HideSet& pair_hide_set() {
    const bool rt = g_rt_shown.load(std::memory_order_relaxed);
    const uint32_t show = g_show.load(std::memory_order_relaxed);
    auto keep = [&](const char* e) {
        if (rt && rt_ext(e)) return false;
        if (def_shown(e)) return false;
        const uint32_t b = show_bit_of(e);
        return !(b && (show & b));
    };
    static std::mutex mu;
    static std::map<uint64_t, const HideSet*> sets;  // leaked: queried from application threads at any time
    std::lock_guard<std::mutex> lk(mu);
    const bool def = g_show_def.load(std::memory_order_relaxed);
    const uint64_t key = (static_cast<uint64_t>(show) << 2) | (def ? 2u : 0u) | (rt ? 1u : 0u);
    auto it = sets.find(key);
    if (it != sets.end()) return *it->second;
    std::vector<std::string> tokens{"sparse"};
    for (const std::string& e : mirror::mirror_hide_set().exts)
        if (keep(e.c_str())) tokens.push_back(e);
    for (const char* e : kPairHidden)
        if (keep(e)) tokens.emplace_back(e);
    const HideSet* h = new HideSet(make_hide_set(tokens));
    sets[key] = h;
    return *h;
}

std::vector<VkExtensionProperties> device_exts(const InstanceData& id, VkPhysicalDevice pd) {
    std::vector<VkExtensionProperties> all;
    uint32_t n = 0;
    if (!id.table.EnumerateDeviceExtensionProperties || id.table.EnumerateDeviceExtensionProperties(pd, nullptr, &n, nullptr) != VK_SUCCESS)
        return all;
    all.resize(n);
    if (id.table.EnumerateDeviceExtensionProperties(pd, nullptr, &n, all.data()) < 0) n = 0;
    all.resize(n);
    return all;
}

bool lists_pair(const std::vector<VkExtensionProperties>& exts) {
    for (const VkExtensionProperties& e : exts)
        if (!std::strcmp(e.extensionName, VK_WDB_PAIR_EXTENSION_NAME)) return true;
    return false;
}

bool is_pair_pd(InstanceData& id, VkPhysicalDevice pd) {
    PInst* pi = id.pair;
    if (!pi) return false;
    {
        std::lock_guard<std::mutex> lk(pi->mu);
        auto it = pi->is_pair.find(pd);
        if (it != pi->is_pair.end()) return it->second;
    }
    const bool p = lists_pair(device_exts(id, pd));
    std::lock_guard<std::mutex> lk(pi->mu);
    pi->is_pair[pd] = p;
    return p;
}

InstanceData* inst_of_pd(VkPhysicalDevice pd) { return pd ? find_instance(dispatch_key(pd)) : nullptr; }

// ---- physical-device intercepts ----------------------------------------------------------------------------------------------
VKAPI_ATTR VkResult VKAPI_CALL pair_EnumerateDeviceExtensionProperties(VkPhysicalDevice pd, const char* layer, uint32_t* count,
                                                                      VkExtensionProperties* out) {
    InstanceData* id = inst_of_pd(pd);
    if (!id || !id->table.EnumerateDeviceExtensionProperties) return VK_ERROR_INITIALIZATION_FAILED;
    if (layer || !count || !is_pair_pd(*id, pd)) return id->table.EnumerateDeviceExtensionProperties(pd, layer, count, out);
    std::vector<VkExtensionProperties> kept;
    bool ok = guarded("pair_EnumerateDeviceExtensionProperties", [&] {
        for (const VkExtensionProperties& e : device_exts(*id, pd))
            if (ext_shown(e.extensionName)) kept.push_back(e);
    });
    if (!ok) return VK_ERROR_OUT_OF_HOST_MEMORY;
    if (!out) {
        *count = static_cast<uint32_t>(kept.size());
        return VK_SUCCESS;
    }
    const uint32_t n = std::min<uint32_t>(*count, static_cast<uint32_t>(kept.size()));
    for (uint32_t i = 0; i < n; ++i) out[i] = kept[i];
    *count = n;
    return n < kept.size() ? VK_INCOMPLETE : VK_SUCCESS;
}

void features2(VkPhysicalDevice pd, VkPhysicalDeviceFeatures2* f, PFN_vkGetPhysicalDeviceFeatures2 VkuInstanceDispatchTable::*fn) {
    InstanceData* id = inst_of_pd(pd);
    if (!id || !(id->table.*fn)) return;
    (id->table.*fn)(pd, f);
    if (!f || !is_pair_pd(*id, pd)) return;
    guarded("pair_GetPhysicalDeviceFeatures2", [&] {
        const std::vector<VkExtensionProperties> all = device_exts(*id, pd);
        const std::vector<std::string> exposed = ext_names(all.data(), all.size());
        filter_features2(pair_hide_set(), f, nullptr, all.empty() ? nullptr : &exposed);
        mirror::clear_core_hidden_features(f);  // protected memory, hostImageCopy (core 1.4)
    });
}
VKAPI_ATTR void VKAPI_CALL pair_GetPhysicalDeviceFeatures2(VkPhysicalDevice pd, VkPhysicalDeviceFeatures2* f) {
    features2(pd, f, &VkuInstanceDispatchTable::GetPhysicalDeviceFeatures2);
}
VKAPI_ATTR void VKAPI_CALL pair_GetPhysicalDeviceFeatures2KHR(VkPhysicalDevice pd, VkPhysicalDeviceFeatures2* f) {
    features2(pd, f, &VkuInstanceDispatchTable::GetPhysicalDeviceFeatures2KHR);
}

struct NamedFn {
    const char* name;
    PFN_vkVoidFunction fn;
};
const NamedFn kInstanceFns[] = {
    {"vkEnumerateDeviceExtensionProperties", WDB_ENTRY(pair_EnumerateDeviceExtensionProperties)},
    {"vkGetPhysicalDeviceFeatures2", WDB_ENTRY(pair_GetPhysicalDeviceFeatures2)},
    {"vkGetPhysicalDeviceFeatures2KHR", WDB_ENTRY(pair_GetPhysicalDeviceFeatures2KHR)},
};

uint32_t pair_spec(const std::vector<VkExtensionProperties>& exts) {
    for (const VkExtensionProperties& e : exts)
        if (!std::strcmp(e.extensionName, VK_WDB_PAIR_EXTENSION_NAME)) return e.specVersion;
    return 0;
}

// `spec`: the driver's VK_WDB_pair spec version. The driver fills the VkPairDeviceInfoWDB of ITS header without a size check, so
// the structure is read into padded storage: a driver whose structure is larger than this header's (stage 4 found the v3 driver
// writing 12 bytes past the v2 structure: "stack smashing detected" at vkCreateDevice) cannot write past it. Spec 3 fields are read
// only from a spec-3 driver (a spec-2 driver leaves them unwritten).
// Round 10 (spec 6): the driver's VkPairSplitPropertiesWDB, an output chained after the spec-5 structure (read only from a spec-6 driver).
struct SplitProps {
    bool read = false, supported = false, graphics = false, compute = false;
};
InfoSnap read_info(PFN_vkGetPairInfoWDB get, VkDevice dev, uint32_t spec, std::string pci[2], SplitProps* sp = nullptr) {
    InfoSnap s;
    s.spec = spec;
    if (!get) return s;
    union {
        VkPairDeviceInfoWDB info;
        unsigned char pad[1024];
    } u;
    std::memset(&u, 0, sizeof u);
    VkPairDeviceInfoWDB& info = u.info;
    info.sType = VK_STRUCTURE_TYPE_PAIR_DEVICE_INFO_WDB;
    // round 9 (spec 5, REVIEW10B R10B-L1): the driver's RADV_PAIR_XSYNC switch, an output structure chained into pNext; only from a spec-5
    // driver (a spec-4 driver leaves it untouched; it is zeroed and padded all the same)
    union {
        VkPairDeviceSyncInfoWDB si;
        unsigned char pad[256];
    } us;
    std::memset(&us, 0, sizeof us);
    us.si.sType = VK_STRUCTURE_TYPE_PAIR_DEVICE_SYNC_INFO_WDB;
    if (spec >= 5) info.pNext = &us.si;
    union {
        VkPairSplitPropertiesWDB p;
        unsigned char pad[256];
    } usp;
    std::memset(&usp, 0, sizeof usp);
    usp.p.sType = VK_STRUCTURE_TYPE_PAIR_SPLIT_PROPERTIES_WDB;
    if (spec >= 6 && sp) us.si.pNext = &usp.p;
    if (get(dev, &info) != VK_SUCCESS) return s;
    if (spec >= 5) s.xsync = us.si.noImplicitCrossCardWait != VK_FALSE;
    if (spec >= 6 && sp) {
        sp->read = true;
        sp->supported = usp.p.splitSupported != VK_FALSE;
        sp->graphics = usp.p.graphicsQueue != VK_FALSE;
        sp->compute = usp.p.computeQueue != VK_FALSE;
    }
    s.ok = true;
    s.cards = info.cardCount;
    s.lost[0] = info.cardLost[0];
    s.lost[1] = info.cardLost[1];
    s.device_lost = info.deviceLost;
    s.fallback = info.fallbackSubmits;
    s.refused = info.refusedSubmits;
    if (spec >= 3) {  // ruling 72b
        s.diverged = info.diverged != VK_FALSE;
        s.untagged = info.untaggedTarget;
        s.a_only = info.aOnlyObjects;
    }
    if (pci) {
        for (int i = 0; i < 2; ++i) pci[i] = std::string(info.pciAddress[i], strnlen(info.pciAddress[i], sizeof info.pciAddress[i]));
    }
    return s;
}

}  // namespace

Backend backend_of(const Config& cfg) {
    const std::string v = cfg.get_string("WDB_AFR_BACKEND");
    if (std::optional<Backend> b = parse_backend(v)) return *b;
    WDB_LOG_WARN("afr: WDB_AFR_BACKEND='%s' is not devices|pair|auto; using devices", v.c_str());
    return Backend::Devices;
}

bool on_instance_created(InstanceData& inst, const Config& cfg, Backend backend) {
    if (backend == Backend::Devices) return false;
    if (cfg.get_bool("WDB_TEST_PAIR_THROW_INSTANCE", false)) throw std::runtime_error("WDB_TEST_PAIR_THROW_INSTANCE");  // M1R-15 test
    uint32_t npd = 0, npair = 0;
    if (inst.table.EnumeratePhysicalDevices && inst.table.EnumeratePhysicalDevices(inst.instance, &npd, nullptr) == VK_SUCCESS && npd) {
        std::vector<VkPhysicalDevice> pds(npd);
        if (inst.table.EnumeratePhysicalDevices(inst.instance, &npd, pds.data()) >= 0) {
            pds.resize(npd);
            for (VkPhysicalDevice pd : pds)
                if (lists_pair(device_exts(inst, pd))) ++npair;
        }
    }
    if (!use_pair(backend, npair > 0)) {
        WDB_LOG_INFO("PAIR_BACKEND backend=%s physical_devices=%u pair_devices=0 chosen=devices", to_string(backend), npd);
        return false;
    }
    auto* pi = new PInst;
    pi->backend = backend;
    const mirror::afr::Options o = mirror::afr::parse_options(cfg, true);  // every AFR knob keeps its meaning (design 2.1)
    pi->pattern = o.pattern;
    pi->exec_both = o.exec == mirror::afr::Exec::Both;
    if (std::optional<int64_t> n = cfg.get_int("WDB_TEST_PAIR_OFF_AT"); n && *n > 0) pi->test_off_at = static_cast<uint64_t>(*n);
    {
        const std::string dv = cfg.get_string("WDB_PAIR_DRY");
        if (dv == "3") {  // P4-DIAG G: ghost mode is DRY=2's plan with card B's command buffers dropped (device creation may refuse it: DRY=2 then)
            pi->dry = Dry::Rewrite;
            pi->ghost = true;
        } else if (std::optional<Dry> d = parse_dry(dv)) pi->dry = *d;
        else {
            WDB_LOG_WARN("PAIR_KNOB WDB_PAIR_DRY='%s' is not 0|1|2|3; using 1 (card B executes nothing)", dv.c_str());
            pi->dry = Dry::App;
        }
        const std::string sw = cfg.get_string("WDB_PAIR_SPLIT_WAIT");
        if (sw == "batch") pi->split_wait_batch = true;
        else if (!sw.empty() && sw != "other") WDB_LOG_WARN("PAIR_KNOB WDB_PAIR_SPLIT_WAIT='%s' is not other|batch; using other", sw.c_str());
        const std::string cv = cfg.get_string("WDB_PAIR_CONFLICT");
        if (std::optional<ConflictMode> c = parse_conflict(cv, o.pattern)) pi->conflict = *c;
        else {
            pi->conflict = default_conflict(o.pattern);
            WDB_LOG_WARN("PAIR_KNOB WDB_PAIR_CONFLICT='%s' is not all|both|owner|owner_big|owner_small; using %s (the pattern's default)", cv.c_str(),
                         to_string(pi->conflict));
        }
        // ruling 89d: what a big conflict is
        if (std::optional<int64_t> v = cfg.get_int("WDB_PAIR_BIG_DISPATCHES"); v && *v >= 0) pi->big.dispatches = static_cast<uint32_t>(std::min<int64_t>(*v, 1000000));
        if (std::optional<int64_t> v = cfg.get_int("WDB_PAIR_BIG_DRAWS"); v && *v >= 0) pi->big.draws = static_cast<uint32_t>(std::min<int64_t>(*v, 1000000));
        pi->big.ts = cfg.get_bool("WDB_PAIR_BIG_TS", true);
        const std::string fv = cfg.get_string("WDB_PAIR_FORMS");
        if (fv == "old") pi->forms_old = true;
        else if (!fv.empty() && fv != "auto") WDB_LOG_WARN("PAIR_KNOB WDB_PAIR_FORMS='%s' is not auto|old; using auto", fv.c_str());
    }
    if (std::optional<int64_t> n = cfg.get_int("WDB_TEST_PAIR_THROW_AT"); n && *n > 0) pi->test_throw_at = static_cast<uint64_t>(*n);
    pi->no_twin = cfg.get_bool("WDB_TEST_PAIR_NO_TWIN", false);
    pi->ghost_test_drop = cfg.get_bool("WDB_TEST_PAIR_GHOST_DROP_SIDE", false);
    pi->no_owed = cfg.get_bool("WDB_TEST_PAIR_NO_OWED", false);
    pi->timing = cfg.get_bool("WDB_PAIR_TIMING", true);
    // ruling 81e: the shadow timelines are off by default; DRY=2 is the rewrite meeting the game with card B idle, so it turns them on
    pi->shadow = cfg.get_bool("WDB_PAIR_SHADOW", false) || pi->dry == Dry::Rewrite;
    pi->keep_waits = cfg.get_bool("WDB_TEST_PAIR_KEEP_WAITS", false);
    // round 5 (task 1): the per-card waits are the shadow plan's default; WDB_PAIR_BOTHWAIT=merged restores round 3's form (the control).
    // Round 4's experiment knob WDB_PAIR_EXP_BOTHWAIT_PERCARD is now the default's old name: 1 = percard (no effect), 0 = no effect.
    {
        const std::string bw = cfg.get_string("WDB_PAIR_BOTHWAIT");
        if (bw == "merged") pi->bothwait_merged = true;
        else if (!bw.empty() && bw != "percard") WDB_LOG_WARN("PAIR_KNOB WDB_PAIR_BOTHWAIT='%s' is not percard|merged; using percard", bw.c_str());
        (void)cfg.get_bool("WDB_PAIR_EXP_BOTHWAIT_PERCARD", false);
        // round 5 (task 2): one-card patterns (b, a): solo (default: everything on the owner after Loading, no twin) | twins (the control)
        const std::string oc = cfg.get_string("WDB_PAIR_ONECARD");
        if (oc == "twins") pi->onecard_twins = true;
        else if (!oc.empty() && oc != "solo") WDB_LOG_WARN("PAIR_KNOB WDB_PAIR_ONECARD='%s' is not solo|twins; using solo", oc.c_str());
        // round 5 (task 4): WDB_PAIR_RT=1 shows ray tracing (default 0: hidden, as before)
        pi->rt = cfg.get_bool("WDB_PAIR_RT", false);
        pi->no_accel_rule = cfg.get_bool("WDB_TEST_PAIR_NO_ACCEL_RULE", false);
        // round 6: the negative controls of the ray-tracing rule (F2), the shared-memory structure rule (F4 / F9), the fallback route (F1)
        pi->no_rt_rule = cfg.get_bool("WDB_TEST_PAIR_NO_RT_RULE", false);
        pi->no_hv_rule = cfg.get_bool("WDB_TEST_PAIR_NO_ACCEL_HV_RULE", false);
        pi->off_to_a = cfg.get_bool("WDB_TEST_PAIR_OFF_TO_A", false);
        g_rt_shown.store(pi->rt, std::memory_order_relaxed);
    }
    // round 12 (M11-EXTENSIONS.md): WDB_PAIR_SHOW; decided now (the extension list comes before vkCreateDevice): in this round every token
    // only while card B executes nothing (WDB_PAIR_DRY=1|2), unless the test-only WDB_TEST_PAIR_SHOW_TWOCARD=1 (never for dry_always tokens)
    {
        const ShowParse sp = parse_show(cfg.get_string("WDB_PAIR_SHOW"));
        pi->show_asked = sp.mask;
        pi->show_unknown = sp.unknown;
        pi->show_twocard = cfg.get_bool("WDB_TEST_PAIR_SHOW_TWOCARD", false);
        pi->no_db_rule = cfg.get_bool("WDB_TEST_PAIR_NO_DB_RULE", false);
        pi->show = show_decide(sp.mask, pi->dry == Dry::Off, pi->show_twocard);
        g_show.store(pi->show.shown, std::memory_order_relaxed);
        pi->show_defaults = cfg.get_bool("WDB_PAIR_SHOW_DEFAULTS", true);  // round 12b (L11-5)
        g_show_def.store(pi->show_defaults, std::memory_order_relaxed);
        if (!sp.unknown.empty())
            WDB_LOG_WARN("PAIR_KNOB WDB_PAIR_SHOW: unknown token(s) '%s' ignored (known: %s, all)", sp.unknown.c_str(), show_tokens(kShowAll).c_str());
        if (pi->show.refused)
            WDB_LOG_WARN("PAIR_KNOB WDB_PAIR_SHOW=%s refused: card B may execute (WDB_PAIR_DRY unset)%s; in this round the knob's extensions are shown "
                         "only while card B executes nothing (M11-EXTENSIONS.md: what must be true before a two-card mode may use each)",
                         show_tokens(pi->show.refused).c_str(), pi->show_twocard ? " and the token is never shown then (dry_always)" : "");
    }
    // round 2 diagnostics (pair_diag.h): all off by default
    pi->diag_gputime = cfg.get_bool("WDB_PAIR_DIAG_GPUTIME", false);
    pi->diag_lists = cfg.get_bool("WDB_PAIR_DIAG_LISTS", false);
    pi->diag_wset = cfg.get_bool("WDB_PAIR_DIAG_WSET", false);  // allowed under WDB_PAIR_DRY
    pi->diag_submit = cfg.get_bool("WDB_PAIR_DIAG_SUBMIT", false);
    if (std::optional<int64_t> n = cfg.get_int("WDB_PAIR_DIAG_PIPE"); n && *n > 0) pi->diag_pipe = static_cast<uint32_t>(std::min<int64_t>(*n, 2));
    pi->diag_appwait = cfg.get_bool("WDB_PAIR_DIAG_APPWAIT", false);
    if (std::optional<int64_t> n = cfg.get_int("WDB_PAIR_DIAG_BUFCMP"); n && *n > 0) pi->diag_bufcmp = static_cast<uint32_t>(std::min<int64_t>(*n, 100000));
    if (std::optional<int64_t> n = cfg.get_int("WDB_PAIR_DIAG_BUFCMP_MB"); n && *n > 0) pi->diag_bufcmp_mb = static_cast<uint32_t>(std::min<int64_t>(*n, 1024));
    if (std::optional<int64_t> n = cfg.get_int("WDB_PAIR_DIAG_ASCMP"); n && *n > 0) pi->diag_ascmp = static_cast<uint32_t>(std::min<int64_t>(*n, 100000));
    // stage 0 (SUBLIST-DESIGN.md 8): the per-command class model, SEGTIME (implies the model), its negative control; ray-tracing pipelines
    // placed by their reflection; PM-2's explicit B-after-A waits. All off by default.
    pi->segtime = cfg.get_bool("WDB_PAIR_DIAG_SEGTIME", false);
    pi->segmodel = cfg.get_bool("WDB_PAIR_SEGMODEL", false) || pi->segtime;
    pi->seg_wrong = cfg.get_bool("WDB_TEST_PAIR_SEG_WRONGCLASS", false);
    pi->rt_reflect = cfg.get_bool("WDB_PAIR_RT_REFLECT", false);
    pi->xwait = cfg.get_bool("WDB_PAIR_XWAIT", false);
    pi->xwait_set = cfg.is_set("WDB_PAIR_XWAIT");  // round 9 (R10B-L1): an explicit 0 is not overridden by the driver's switch
    pi->drop_waits = cfg.get_bool("WDB_TEST_PAIR_DROP_WAITS", false);
    // round 10 (sub-list stage 1): off by default; with it off nothing of round 10 runs (no class call, no owner, no readback)
    pi->split = cfg.get_bool("WDB_PAIR_SPLIT", false);
    pi->split_rt = cfg.get_bool("WDB_PAIR_SPLIT_RT", false);
    pi->split_wrong = cfg.get_bool("WDB_TEST_PAIR_SPLIT_WRONGCLASS", false);
    pi->no_qpool_rule = cfg.get_bool("WDB_TEST_PAIR_NO_QPOOL_RULE", false);  // round 11 (R11-F1's negative control)
    pi->qp_r11 = cfg.get_bool("WDB_TEST_PAIR_QP_ROUND11", false);           // round 12b (L11-1..3's negative control)
    pi->qp_noprune = cfg.get_bool("WDB_TEST_PAIR_QP_NOPRUNE", false);       // round 12b (the wait path, tests)
    pi->qp_ts = cfg.get_bool("WDB_PAIR_QP_TS", false);                       // round 13 (M9-SPLIT.md 13): off by default
    pi->qp_ts_test = parse_qp_ts_test(cfg.get_string("WDB_TEST_PAIR_QP_TS")); // round 13: negative controls (tests only)
    {  // SN2-IMAGE-STATE-PLAN.md P2: off by default (nothing below changes with it off)
        const std::string v = cfg.get_string("WDB_PAIR_IMG_BOTH");
        if (v == "all") pi->img_both = true;
        else if (!v.empty() && v != "off") pi->img_both_bad = v.substr(0, 32);
        pi->img_promote = cfg.get_string("WDB_PAIR_IMG_PROMOTE");  // the list of promoted pipeline hashes (parsed at vkCreateDevice)
        pi->img_owner = cfg.get_string("WDB_PAIR_IMG_OWNER");  // P3: the list of demoted pipeline hashes (parsed at vkCreateDevice)
    }
    pi->gw_b = cfg.get_bool("WDB_PAIR_GPUWAIT_B", false);                    // round 14 (M14-GPUWAIT.md): off by default
    {  // round 16 (M16-PICTURE.md, pair_cfother.h): off by default (full); a bad value is one PAIR_KNOB line and full
        const std::string m = cfg.get_string("WDB_PAIR_CF_OTHER"), t = cfg.get_string("WDB_PAIR_CF_OTHER_TS");
        const std::optional<CfOther> mo = parse_cf_other(m);
        const std::optional<CfTs> to = parse_cf_ts(t);
        if (!mo) pi->cfo_bad += " WDB_PAIR_CF_OTHER='" + m.substr(0, 32) + "' is not full|twin|twinhv|nohv;";
        if (!to) pi->cfo_bad += " WDB_PAIR_CF_OTHER_TS='" + t.substr(0, 32) + "' is not any|ts|nots;";
        if (mo && to) {
            pi->cfo.mode = *mo;
            pi->cfo.ts = *to;
            if (std::optional<int64_t> v = cfg.get_int("WDB_PAIR_CF_OTHER_MAX"); v && *v >= 0) pi->cfo.max = static_cast<uint32_t>(std::min<int64_t>(*v, 1000000));
            if (std::optional<int64_t> v = cfg.get_int("WDB_PAIR_CF_OTHER_MIN"); v && *v >= 0) pi->cfo.min = static_cast<uint32_t>(std::min<int64_t>(*v, 1000000));
        }
    }
    // round 19 (M19-PIPE-OWNER.md, pair_pipeown.h): all off by default; parsed and refused at vkCreateDevice (po_refusal)
    pi->po_owner = cfg.get_string("WDB_PAIR_PIPE_OWNER");
    pi->po_keep = cfg.get_string("WDB_PAIR_PIPE_KEEP");
    pi->po_diag = cfg.get_bool("WDB_PAIR_DIAG_PIPES", false);
    pi->po_spv = cfg.get_bool("WDB_PAIR_DIAG_SPV", false);
    pi->po_big_ts = cfg.get_string("WDB_PAIR_PIPE_BIG_TS");
    if (std::optional<int64_t> v = cfg.get_int("WDB_PAIR_PIPE_BIG_MIN"); v && *v >= 0) pi->po_big_min = static_cast<uint32_t>(std::min<int64_t>(*v, 1000000));
    // round 16 (M16-PACE.md): pacing, off by default (PAIR_PACE statistics are kept either way while pair mode alternates)
    if (std::optional<int64_t> n = cfg.get_int("WDB_PAIR_PACE"); n && *n > 0) pi->pace.pct = static_cast<uint32_t>(std::min<int64_t>(*n, 100));
    if (std::optional<int64_t> n = cfg.get_int("WDB_PAIR_PACE_MAX_US"); n && *n > 0) pi->pace.max_us = static_cast<uint32_t>(std::min<int64_t>(*n, 50000));
    pi->pace.gov = cfg.get_bool("WDB_PAIR_PACE_GOV", true);
    if (const std::string at = cfg.get_string("WDB_PAIR_PACE_AT"); at == "release") pi->pace.at_release = true;
    else if (!at.empty() && at != "present") WDB_LOG_WARN("PAIR_KNOB WDB_PAIR_PACE_AT=%s unknown (present|release): present", at.c_str());
    // round 18 (M18-PRESENT-SCOPE.md): the present semaphore's signal scope, merged by default (every line before round 18, bit for bit)
    {
        const std::string v = cfg.get_string("WDB_PAIR_PRESENT_SCOPE");
        if (std::optional<PScope> ps = parse_pscope(v)) pi->present_scope = *ps;
        else pi->present_scope_bad = v.substr(0, 32);
        pi->ps_test_wrong = cfg.get_bool("WDB_TEST_PAIR_PS_WRONG", false);
        pi->ps_nocomp = cfg.get_bool("WDB_TEST_PAIR_PS_NOCOMP", false);
    }
    // round 22 (M22-CHAIN-SCOPE.md): the queues' chain semaphores' signal scope, merged by default (every batch before round 22, bit for bit)
    {
        const std::string v = cfg.get_string("WDB_PAIR_CHAIN_SCOPE");
        if (std::optional<CScope> cs = parse_cscope(v)) pi->chain_scope = *cs;
        else pi->chain_scope_bad = v.substr(0, 32);
        pi->cs_test_wrong = cfg.get_bool("WDB_TEST_PAIR_CS_WRONG", false);
        pi->cs_test_nolearn = cfg.get_bool("WDB_TEST_PAIR_CS_NOLEARN", false);
    }
    inst.pair = pi;
    WDB_LOG_INFO("PAIR_BACKEND backend=%s physical_devices=%u pair_devices=%u chosen=pair (no device B is brought up)", to_string(backend), npd,
                 npair);
    return true;
}

void on_instance_destroying(InstanceData& inst) {
    delete inst.pair;
    inst.pair = nullptr;
}

PFN_vkVoidFunction get_instance_proc(InstanceData& inst, const char* name) {
    if (!inst.pair || !name) return nullptr;
    for (const NamedFn& f : kInstanceFns)
        if (!std::strcmp(f.name, name)) return f.fn;
    return nullptr;
}

void on_device_created(InstanceData& inst, DeviceData& dev, const VkDeviceCreateInfo* ci) {
    if (!inst.pair) return;
    PInst& pi = *inst.pair;
    if (!is_pair_pd(inst, dev.phys)) {
        WDB_LOG_INFO("PAIR_INIT dev=D%u state=off reason=%s (not a pair device: passed through, untouched)", dev.index, to_string(Reason::NoExt));
        return;
    }
    auto* pd = new PDev;
    pd->dd = &dev;
    pd->index = dev.index;
    pd->pattern = pi.pattern;
    pd->exec_both = pi.exec_both;
    pd->test_off_at = pi.test_off_at;
    pd->dry_level = pi.dry;
    pd->dry = pi.dry != Dry::Off;
    pd->ghost_test_drop = pi.ghost_test_drop;
    pd->conflict = pi.conflict;
    pd->big = pi.big;
    pd->count_work = conflict_sized(pi.conflict);
    pd->split_wait_batch = pi.split_wait_batch;
    pd->test_throw_at = pi.test_throw_at;
    pd->no_twin = pi.no_twin;
    pd->no_owed = pi.no_owed;
    pd->timing = pi.timing;
    pd->solo = !pattern_uses_both(pi.pattern) && !pi.onecard_twins && !pi.exec_both;  // round 5: a one-card pattern (b, a)
    pd->rt = pi.rt;
    pd->no_accel_rule = pi.no_accel_rule;
    pd->no_rt_rule = pi.no_rt_rule;
    pd->no_hv_rule = pi.no_hv_rule;
    pd->off_to_a = pi.off_to_a;
    // stage 0: the class model needs its own draw / dispatch intercepts; WDB_PAIR_DIAG_LISTS installs others for the same commands (refused
    // together: the model is turned off, one PAIR_KNOB line). SEGTIME writes timestamps into the application's command buffers: DRY only
    // (in a real run a list on both cards would have two writers per slot, INTERFACE.md 6)
    const char* seg_refused = nullptr;
    pd->segmodel = pi.segmodel;
    pd->seg_wrong = pi.seg_wrong && pi.segmodel;
    pd->segtime = pi.segtime;
    if (pd->segmodel && pi.diag_lists) {
        seg_refused = "WDB_PAIR_DIAG_LISTS=1 intercepts the same commands";
        pd->segmodel = pd->segtime = pd->seg_wrong = false;
    }
    if (pd->segtime && !pd->dry) {
        seg_refused = "WDB_PAIR_DIAG_SEGTIME needs WDB_PAIR_DRY=1|2 (timestamps inside lists that may run on both cards)";
        pd->segtime = false;
    }
    if (pd->segmodel) pd->test_class = reinterpret_cast<PFN_vkCmdPairTestClassWDB>(dev.next_gdpa(dev.device, "vkCmdPairTestClassWDB"));
    pd->rt_reflect = pi.rt_reflect;
    pd->xwait = pi.xwait;  // round 9: decided again below once the driver's switch is known (xwait_decision)
    // round 6 (M5-REVIEW F2): with ray tracing shown, outside solo, every event-free conflict runs on both cards: the conflict setting is
    // `all` whatever was asked (owner / both / owner_big / owner_small would leave a buffer written on one card, and a later both-card
    // structure build on the other card could read it stale); place_cb's rule covers the rest (an event: pair mode stops)
    const ConflictMode asked = pd->conflict;
    if (pd->rt && !pd->solo && !pd->no_rt_rule && pd->conflict != ConflictMode::All) {
        pd->conflict = ConflictMode::All;
        pd->count_work = false;
    }
    // round 12 (M11-EXTENSIONS.md): with descriptor buffers shown while card B may execute (only under WDB_TEST_PAIR_SHOW_TWOCARD=1 in this
    // round), outside solo, every event-free conflict runs on both cards (`all`), as under ray tracing: a list that binds descriptor buffers is
    // a side-effect list once it binds a buffer-writing pipeline (kPcHvSet), and under owner / both / owner_big / owner_small such a list would
    // run on ONE card, leaving the device-local buffers it may also write stale on the other (ruling 60). Not under DRY (counted as asked).
    bool db_forced = false;
    pd->show = pi.show.shown;
    pd->no_db_rule = pi.no_db_rule;
    if ((pd->show & kShowDescBuf) && !pd->dry && !pd->solo && !pd->no_db_rule && pd->conflict != ConflictMode::All) {
        pd->conflict = ConflictMode::All;
        pd->count_work = false;
        db_forced = true;
    }
    static std::atomic<uint64_t> serials{0};
    pd->serial = ++serials;
    pd->clk_t0 = clk::ticks();
    pd->clk_ns0 = clk::steady_ns();
    pd->clk_cost_mt = pd->timing ? clk::read_cost_milliticks() : 0;
    pd->last.ns = pd->clk_ns0;
    pd->last.ticks = pd->clk_t0;
    pd->next_stats_ns.store(pd->clk_ns0 + 1000000000ull);
    pd->get_info = reinterpret_cast<PFN_vkGetPairInfoWDB>(dev.next_gdpa(dev.device, "vkGetPairInfoWDB"));
    if (inst.table.GetPhysicalDeviceMemoryProperties) {
        VkPhysicalDeviceMemoryProperties mp{};
        inst.table.GetPhysicalDeviceMemoryProperties(dev.phys, &mp);
        pd->mem_count = mp.memoryTypeCount;
        for (uint32_t i = 0; i < mp.memoryTypeCount && i < VK_MAX_MEMORY_TYPES; ++i) pd->mem_flags[i] = mp.memoryTypes[i].propertyFlags;
    }
    EntryIn e;
    e.has_ext = true;
    e.has_entry = pd->get_info != nullptr;
    e.target_env = std::getenv("RADV_PAIR_TARGET") != nullptr;
    std::string enabled_hidden;
    if (ci) {
        for (uint32_t i = 0; i < ci->enabledExtensionCount; ++i) {
            const char* n = ci->ppEnabledExtensionNames[i];
            if (n && !ext_shown(n)) {
                if (!enabled_hidden.empty()) enabled_hidden += ',';
                enabled_hidden += n;
            }
        }
    }
    e.hidden_enabled = !enabled_hidden.empty();
    // round 12: what the driver offers of the default-shown and knob-shown extensions, and which of them the application enabled
    struct {
        uint32_t def_offered = 0, enabled_n = 0;
        std::string def, knob, enabled;
    } ext_new;
    {
        auto add = [](std::string& s, const char* n) {
            if (!s.empty()) s += ',';
            s += n;
        };
        for (const VkExtensionProperties& x : device_exts(inst, dev.phys)) {
            if (def_shown(x.extensionName)) {
                ++ext_new.def_offered;
                add(ext_new.def, x.extensionName);
            } else if (knob_shown(x.extensionName)) {
                add(ext_new.knob, x.extensionName);
            }
        }
        for (uint32_t i = 0; ci && i < ci->enabledExtensionCount; ++i) {
            const char* n = ci->ppEnabledExtensionNames[i];
            if (n && (def_shown(n) || knob_shown(n))) {
                ++ext_new.enabled_n;
                add(ext_new.enabled, n);
            }
        }
    }
    pd->spec = pair_spec(device_exts(inst, dev.phys));
    // spec-4 forms (pair_sync.h forms4): WDB_PAIR_FORMS=auto (default) uses them when the driver reports spec 4 or later
    pd->forms4 = !pi.forms_old && pd->spec >= 4;
    pd->forms_why = pi.forms_old ? "old" : pd->forms4 ? "new" : "old_spec";
    SplitProps sprops;
    e.info = read_info(pd->get_info, dev.device, pd->spec, pd->pci, pi.split ? &sprops : nullptr);  // (the knob off: the chain of 5e1e100)
    e.card_b_idle = pd->dry;  // round 17: set once above from WDB_PAIR_DRY (pi.dry, read at vkCreateInstance); never written again
    pd->entry = entry_decision(e);
    // round 9 (REVIEW10B R10B-L1): the switch forces WDB_PAIR_XWAIT on; an explicit WDB_PAIR_XWAIT=0 with the switch on and card B able
    // to execute stops pair mode here (never a silent mix); under DRY (card B executes nothing) the explicit 0 is kept (the control)
    pd->xsync_src = e.info.xsync ? XsyncSrc::Driver : XsyncSrc::Env;
    pd->xsync = e.info.xsync ? *e.info.xsync : xsync_env_on(std::getenv("RADV_PAIR_XSYNC"));
    XwaitIn xin;
    xin.xsync = pd->xsync;
    xin.knob_set = pi.xwait_set;
    xin.knob = pi.xwait;
    xin.card_b_may_execute = !pd->dry;
    const XwaitOut xo = xwait_decision(xin);
    pd->xwait = xo.xwait;
    pd->xwait_why = xo.why;
    if (pd->entry == Reason::Ok && xo.stop) pd->entry = Reason::XsyncNoXwait;
    pd->paired = pd->entry == Reason::Ok;
    pd->on.store(pd->paired);
    // round 10 (sub-list stage 1, WDB_PAIR_SPLIT=1): classes are handed only to a spec-6 driver that offers the three entry points and
    // reports split support on the graphics queue (INTERFACE.md 2.9: "check specVersion >= 6"); under DRY they are handed too (the driver
    // then predicates with 1 on card A: what the predication costs there is measured), but no owner is ever sent
    {
        SplitEntry se;
        se.knob = pi.split;
        se.paired = pd->paired;
        se.spec = pd->spec;
        se.dry = pd->dry;
        pd->split_props = sprops.read;
        pd->split_sup = sprops.supported;
        pd->split_gfx = sprops.graphics;
        pd->split_cmp = sprops.compute;
        se.supported = sprops.supported && sprops.graphics;
        if (pi.split && pd->paired && pd->spec >= 6) {
            pd->set_pipe_class = reinterpret_cast<PFN_vkSetPipelinePairClassWDB>(dev.next_gdpa(dev.device, "vkSetPipelinePairClassWDB"));
            pd->set_cls = reinterpret_cast<PFN_vkCmdSetPairClassWDB>(dev.next_gdpa(dev.device, "vkCmdSetPairClassWDB"));
            pd->get_cb_info = reinterpret_cast<PFN_vkGetCommandBufferPairInfoWDB>(dev.next_gdpa(dev.device, "vkGetCommandBufferPairInfoWDB"));
        }
        se.entries = pd->set_pipe_class && pd->set_cls && pd->get_cb_info;
        pd->split = split_state(se);
        pd->split_rt = pi.split_rt;
        pd->split_wrong = pi.split_wrong && pd->split_on();
        pd->no_qpool_rule = pi.no_qpool_rule && pd->split_on();
        pd->qp_r11 = pi.qp_r11 && pd->split_on();
        pd->qp_noprune = pi.qp_noprune && pd->split_on();
        pd->qp_ts = pi.qp_ts && pd->split_on() && !pd->no_qpool_rule && !pd->qp_r11;  // (the round-11 / no-rule controls: as before)
        pd->qp_ts_test = pd->qp_ts ? pi.qp_ts_test : QpTsTest::None;
    }
    pd->track_q = pd->split_on() || pd->xwait;  // round 11 (R11-F1; R10B-L3 / L4): the recordings note their pools and events
    // round 16 (M16-PICTURE.md): WDB_PAIR_CF_OTHER. twin / twinhv need pair mode on in a pattern that gives frames to both cards, exec=owner and
    // WDB_PAIR_CONFLICT=all (the knob is defined over `all`), and are refused with ray tracing or descriptor buffers forcing `all` (a buffer
    // written on one card could feed a structure build / an unseen descriptor); nohv needs the split active (the driver skips the readbacks).
    const char* cfo_refused = nullptr;
    if (pi.cfo.mode != CfOther::Full) {
        if (!pd->paired || !pattern_uses_both(pd->pattern) || pd->exec_both) cfo_refused = "it needs pair mode on, a pattern that gives frames to both cards and WDB_AFR_EXEC=owner";
        else if (pd->rt && !pd->no_rt_rule) cfo_refused = "ray tracing is shown (WDB_PAIR_RT=1: round 6 keeps every buffer writer on both cards)";
        else if (db_forced) cfo_refused = "descriptor buffers are shown while card B may execute (round 12 keeps every buffer writer on both cards)";
        else if (cf_places(pi.cfo.mode) && asked != ConflictMode::All) cfo_refused = "twin / twinhv need WDB_PAIR_CONFLICT=all";
        else if (pi.cfo.mode == CfOther::NoHv && !pd->split_on()) cfo_refused = "nohv needs WDB_PAIR_SPLIT=1 active (the driver skips the readbacks)";
        else {
            pd->cfo = pi.cfo;
            pd->cfo_hv = pi.cfo.mode == CfOther::TwinHv;
            pd->cfo_nohv = pi.cfo.mode == CfOther::NoHv;
            if (cf_places(pi.cfo.mode) && (pi.cfo.max || pi.cfo.min)) pd->count_work = true;  // dispatches counted (owner_small's intercepts)
        }
    }
    // SN2-IMAGE-STATE-PLAN.md P2: WDB_PAIR_IMG_BOTH=all needs pair mode on, a pattern that gives frames to both cards, card B placed as the
    // layer plans it (not solo), and none of the knobs that place lists on one card again (GPUWAIT_B, CF_OTHER twin / twinhv). C4: WDB_PAIR_SPLIT=1
    // is allowed (pair_logic.h split_pipe_class: an image pipeline is BOTH unless demoted, ClearAttachments BOTH)
    // WDB_PAIR_IMG_PROMOTE=<hashes> (IMG_BOTH=off): the img_both path with only the listed pipelines' binds marking a list as an image writer
    // (pipeline-less image writes are ignored, as under off); refused with IMG_BOTH=all and with IMG_OWNER
    PoList img_promote;
    std::string promote_msg;
    if (!pi.img_promote.empty()) {
        img_promote = parse_pipe_list(pi.img_promote);
        if (!img_promote.err.empty()) promote_msg = "malformed: " + img_promote.err;
        else if (pi.img_both) promote_msg = "WDB_PAIR_IMG_BOTH=all is on (it already runs every image writer on both cards)";
        else if (!pi.img_owner.empty()) promote_msg = "WDB_PAIR_IMG_OWNER is set (the two lists are refused together)";
        if (!promote_msg.empty()) img_promote.hashes.clear();
    }
    const bool promote_asked = !img_promote.hashes.empty();
    const char* img_refused = nullptr;
    if (pi.img_both || promote_asked) {
        if (!pd->paired || !pattern_uses_both(pd->pattern)) img_refused = "it needs pair mode on and a pattern that gives frames to both cards";
        else if (pd->solo) img_refused = "WDB_PAIR_ONECARD=solo runs everything on the owner";
        else if (pi.gw_b) img_refused = "WDB_PAIR_GPUWAIT_B=1 moves lists to card B";
        else if (cf_places(pd->cfo.mode)) img_refused = "WDB_PAIR_CF_OTHER=twin|twinhv puts conflict lists back on one card";
        else {
            pd->img_both = true;
            pd->img_promote = promote_asked;
        }
    }
    if (pd->img_promote) pd->img_owner_v = img_promote.hashes;  // marked kPipeImgOwn at creation (po_init), read as "promoted"
    // SN2-IMAGE-STATE-PLAN.md P3: WDB_PAIR_IMG_OWNER (the demotion list; same syntax as WDB_PAIR_PIPE_KEEP). Parsed before po_init, which hashes
    // pipelines only when something needs it. Empty / malformed / img_both off: nothing is demoted (P2's behaviour).
    PoList img_owner;
    std::string img_owner_msg;
    if (!pi.img_owner.empty()) {
        img_owner = parse_pipe_list(pi.img_owner);
        if (!img_owner.err.empty()) img_owner_msg = "malformed: " + img_owner.err;
        else if (!pd->img_both) img_owner_msg = "WDB_PAIR_IMG_BOTH is not on (all) here";
        if (!img_owner_msg.empty()) img_owner.hashes.clear();
        pd->img_owner_v = img_owner.hashes;
        pd->img_demote = !img_owner.hashes.empty();
    }
    // round 19 (M19-PIPE-OWNER.md): WDB_PAIR_PIPE_OWNER / _KEEP (refused: one PAIR_KNOB line, off), WDB_PAIR_DIAG_PIPES, WDB_PAIR_DIAG_SPV
    PoDevIn poi;
    const PoList po_owner = parse_pipe_list(pi.po_owner), po_keep = parse_pipe_list(pi.po_keep);
    poi.owner_set = !pi.po_owner.empty();
    poi.keep_set = !pi.po_keep.empty();
    poi.owner_err = po_owner.err;
    poi.keep_err = po_keep.err;
    poi.paired = pd->paired;
    poi.split_on = pd->split_on();
    poi.both_pattern = pattern_uses_both(pd->pattern);
    poi.rt_shown = pd->rt && !pd->no_rt_rule;
    poi.db_forced = (pd->show & kShowDescBuf) && !pd->dry && !pd->solo && !pd->no_db_rule;
    poi.cf_other = pi.cfo.mode != CfOther::Full;
    const char* po_refused = po_refusal(poi);
    guarded("pair::po_init", [&] { po_init(*pd, pi, poi, po_owner, po_keep, po_refused); });
    // round 14 (M14-GPUWAIT.md): WDB_PAIR_GPUWAIT_B in a pattern that gives frames to both cards (in a one-card pattern every list already
    // runs on its frame's owner); the GPU-wait marks recorded with it, and with WDB_PAIR_DIAG_PIPE (the G records' flags, PAIR_GWB)
    pd->gw_b = pi.gw_b && pd->paired && pattern_uses_both(pd->pattern) && !pd->exec_both;
    pd->rec_gw = pd->paired && (pd->gw_b || pi.diag_pipe > 0);
    sync_init(*pd, ci, pi.shadow, pi.keep_waits, pi.drop_waits);
    // P4-DIAG G (SN2-FASTER-AFR.md C6b): WDB_PAIR_DRY=3 is refused (DRY=2 stays) under a one-card pattern, solo, WDB_PAIR_GPUWAIT_B, without the
    // shadow timelines, and (routing rule 4 is not built) with WDB_PAIR_SPLIT active
    const char* ghost_refused = nullptr;
    if (pi.ghost && pd->paired) {
        if (pd->solo) ghost_refused = "solo (WDB_PAIR_ONECARD=solo: card A holds nothing card B drew)";
        else if (!pattern_uses_both(pd->pattern)) ghost_refused = "a one-card pattern";
        else if (pd->gw_b) ghost_refused = "WDB_PAIR_GPUWAIT_B (it moves GPU waits to card B)";
        else if (!pd->sync.shadow) ghost_refused = "the shadow timelines are off";
        else if (pd->split_on() && !split_onecard_test()) ghost_refused = "WDB_PAIR_SPLIT is active and RADV_PAIR_TEST_SPLIT_ONECARD=1 is not set (the driver would not predicate on card A)";
        pd->ghost = ghost_refused == nullptr;
    }
    // round 5 (task 1): the per-card waits are the shadow plan's default (never in DRY: every batch runs on card A there, and DRY=2 waits for
    // both lanes); WDB_PAIR_BOTHWAIT=merged is the control
    pd->sync.opts.both_percard = !pi.bothwait_merged && pd->sync.shadow && !pd->dry;
    // round 18 (M18-PRESENT-SCOPE.md, pair_pscope.h): WDB_PAIR_PRESENT_SCOPE=owner acts only with pair mode on, card B executing (not DRY),
    // the shadow plan (its lanes compensate a GPU consumer of a present semaphore) and the spec-4 per-signal scopes
    {
        PsDevIn psi;
        psi.knob = pi.present_scope;
        psi.paired = pd->paired;
        psi.dry = pd->dry;
        psi.shadow = pd->sync.shadow;
        psi.forms4 = pd->forms4;
        pd->ps_knob = pi.present_scope == PScope::Owner;
        const char* why = ps_inactive_why(psi);
        pd->ps_active = why == nullptr;
        pd->ps_off = why ? why : "-";
        pd->ps_test_wrong = pi.ps_test_wrong && pd->ps_active;
        pd->sync.opts.ps_nocomp = pi.ps_nocomp && pd->ps_active;
    }
    // round 22 (M22-CHAIN-SCOPE.md, pair_cscope.h): WDB_PAIR_CHAIN_SCOPE=card acts only with pair mode on, card B executing (not DRY), the
    // shadow plan (its lanes compensate a consumer elsewhere), the spec-4 per-signal scopes, and neither round 18's nor round 19's knob acting
    // on the device (one new behaviour per launch: refused together)
    {
        CsDevIn csi;
        csi.knob = pi.chain_scope;
        csi.paired = pd->paired;
        csi.dry = pd->dry;
        csi.shadow = pd->sync.shadow;
        csi.forms4 = pd->forms4;
        csi.pscope = pd->ps_active;
        csi.pipe_owner = pd->po && !po_refused && (poi.owner_set || poi.keep_set);
        pd->cs_knob = pi.chain_scope == CScope::Card;
        const char* why = cs_inactive_why(csi);
        pd->cs_active = why == nullptr;
        pd->cs_off = why ? why : "-";
        pd->cs_test_wrong = pi.cs_test_wrong && pd->cs_active;
        pd->cs_test_nolearn = pi.cs_test_nolearn && pd->cs_active;
    }
    const char* bothwait = pd->sync.opts.both_percard ? "percard" : (pd->sync.shadow && !pd->dry) ? "merged" : "-";
    dev.pair = pd;
    guarded("pair::diag_init", [&] { diag_init(inst, *pd, pi, ci); });
    guarded("pair::pace_init", [&] { pace_init(*pd, pi.pace); });  // round 16 (M16-PACE.md)
    if (seg_refused) WDB_LOG_WARN("PAIR_KNOB dev=D%u stage 0: %s; refused", dev.index, seg_refused);
    if (ghost_refused) WDB_LOG_WARN("PAIR_KNOB dev=D%u WDB_PAIR_DRY=3 refused: %s; using DRY=2", dev.index, ghost_refused);
    if (db_forced)
        WDB_LOG_WARN("PAIR_KNOB dev=D%u WDB_PAIR_CONFLICT=%s is refused with descriptor buffers shown while card B may execute (round 12, "
                     "M11-EXTENSIONS.md): a list that binds them with a buffer-writing pipeline would run on one card; using all",
                     dev.index, to_string(asked));
    else if (pd->conflict != asked)
        WDB_LOG_WARN("PAIR_KNOB dev=D%u WDB_PAIR_CONFLICT=%s is refused with ray tracing shown (WDB_PAIR_RT=1, round 6, M5-REVIEW F2): a buffer written "
                     "on one card could feed the other card's structure build; using all",
                     dev.index, to_string(asked));
    const char* depsync = "deferred";  // ruling 76b
    const std::string split_drv = !pd->split_props ? std::string("-")
                                                   : std::string("s") + (pd->split_sup ? "1" : "0") + "g" + (pd->split_gfx ? "1" : "0") + "c" +
                                                         (pd->split_cmp ? "1" : "0");
    WDB_LOG_INFO("PAIR_INIT dev=D%u state=%s reason=%s cards=%u pci_a=%s pci_b=%s pattern=%s exec=%s depsync=%s twin=%s copies=none "
                 "shadow=%s dry=%d conflict=%s big=%s split_wait=%s forms=%s timing=%s spec=%u diverged=%d untagged=%s a_only=%s target_env=%d enabled_hidden=%s hidden=%s bothwait=%s onecard=%s rt=%s offroute=%s segmodel=%s segtime=%d rt_reflect=%d xwait=%d xsync=%s xsync_src=%s xwait_why=%s split=%s split_drv=%s split_rt=%d split_wrong=%d show=%s show_refused=%s show_def=%u show_new=%u show_defaults=%d qp_ts=%d qp_test=%s qp_tl=%d qp_noprune=%d gw_b=%d a_only_dry_ok=%d present_scope=%s present_scope_active=%d chain_scope=%s chain_scope_active=%d img_both=%s img_owner=%zu%s",
                 dev.index, pd->paired ? "on" : "off", to_string(pd->entry), e.info.cards, pd->pci[0].empty() ? "-" : pd->pci[0].c_str(),
                 pd->pci[1].empty() ? "-" : pd->pci[1].c_str(), mirror::afr::to_string(pd->pattern).c_str(), pd->exec_both ? "both" : "owner",
                 depsync, pd->no_twin ? "recorded_not_submitted" : "on", pd->sync.shadow ? "on" : pd->sync.shadow_why, static_cast<int>(pd->dry_level),
                 to_string(pd->conflict), conflict_sized(pd->conflict) ? big_name(pd->big).c_str() : "-", pd->split_wait_batch ? "batch" : "other",
                 pd->forms_why, pd->timing ? clk::name() : "off",
                 e.info.spec, e.info.diverged ? 1 : 0,
                 !e.info.untagged ? "unreported" : *e.info.untagged == VK_PAIR_TARGET_BOTH_WDB ? "both" : "a",
                 e.info.a_only ? std::to_string(*e.info.a_only).c_str() : "unreported", e.target_env ? 1 : 0,
                 enabled_hidden.empty() ? "-" : enabled_hidden.c_str(), hidden_list().c_str(),
                 // round 5: the shadow plan's form of a both-card / empty batch's waits; the one-card patterns' placement; ray tracing shown
                 bothwait, pattern_uses_both(pd->pattern) ? "-" : pd->solo ? "solo" : "twins", pd->rt ? "shown" : "hidden",
                 // round 6 (F1): where a fatal stop made by the layer sends the batches (a driver-side loss: b becomes none)
                 route_name(off_route(pd->pattern, true, pd->dry, true, pd->off_to_a)),
                 // stage 0 / PM-2 (all off by default)
                 !pd->segmodel ? "off" : pd->seg_wrong ? "wrongclass" : pd->test_class ? "on+test" : "on", pd->segtime ? 1 : 0, pd->rt_reflect ? 1 : 0,
                 pd->xwait ? 1 : 0,
                 // round 9 (R10B-L1): the driver's RADV_PAIR_XSYNC switch, where the layer learned it, and why xwait is what it is
                 pd->xsync ? "on" : "off", to_string(pd->xsync_src), pd->xwait_why,
                 // round 10 (sub-list stage 1): the knob's state and the driver's VkPairSplitPropertiesWDB (s supported, g graphics, c compute)
                 to_string(pd->split), split_drv.c_str(), pd->split_rt ? 1 : 0, pd->split_wrong ? 1 : 0,
                 // round 12 (M11-EXTENSIONS.md): WDB_PAIR_SHOW's tokens shown / refused; default-shown extensions the driver offers; extensions
                 // the application enabled that only round 12 shows (names: the PAIR_EXT init line)
                 show_tokens(pi.show.shown).c_str(), show_tokens(pi.show.refused).c_str(), ext_new.def_offered, ext_new.enabled_n,
                 // round 12b (L11-5): WDB_PAIR_SHOW_DEFAULTS (1: the default-shown extensions listed; 0: hidden, the list of 5e1e100)
                 pi.show_defaults ? 1 : 0,
                 // round 13 (M9-SPLIT.md 13): WDB_PAIR_QP_TS as used (1 only with the split active), its test knob; REVIEW-L12 L12-4: the
                 // application enabled timeline semaphores (0: pools touched whole in Loading or their first frames never run split while
                 // card B may execute); L12-6: the test knob WDB_TEST_PAIR_QP_NOPRUNE
                 pd->qp_ts ? 1 : 0, to_string(pd->qp_ts_test), pd->sync.tl_feature ? 1 : 0, pd->qp_noprune ? 1 : 0,
                 // round 14 (M14-GPUWAIT.md): WDB_PAIR_GPUWAIT_B as used
                 pd->gw_b ? 1 : 0,
                 // round 17: 1 = card B idle by plan (DRY): a card-A-only object (a_only= above, and at every poll) does not stop pair mode
                 a_only_dry_ok(pd->dry) ? 1 : 0,
                 // round 18 (M18-PRESENT-SCOPE.md): WDB_PAIR_PRESENT_SCOPE as asked, and whether it acts here (PAIR_PSCOPE off= says why not)
                 to_string(pi.present_scope), pd->ps_active ? 1 : 0,
                 // round 22 (M22-CHAIN-SCOPE.md): WDB_PAIR_CHAIN_SCOPE as asked, and whether it acts here (PAIR_CSCOPE off= says why not)
                 to_string(pi.chain_scope), pd->cs_active ? 1 : 0,
                 // SN2-IMAGE-STATE-PLAN.md P2: WDB_PAIR_IMG_BOTH as used
                 pd->img_promote ? "promote" : pd->img_both ? "all" : "off", pd->img_owner_v.size(),
                 pd->paired ? "" : " (every submit and present tagged card A; nothing else changes)");
    if (!pi.present_scope_bad.empty())
        WDB_LOG_WARN("PAIR_KNOB dev=D%u WDB_PAIR_PRESENT_SCOPE='%s' is not merged|owner; using merged (round 18)", dev.index, pi.present_scope_bad.c_str());
    if (pd->ps_knob && !pd->ps_active)
        WDB_LOG_WARN("PAIR_KNOB dev=D%u WDB_PAIR_PRESENT_SCOPE=owner is not used: %s; every present semaphore keeps the merged scope (round 18, "
                     "M18-PRESENT-SCOPE.md)",
                     dev.index,
                     !std::strcmp(pd->ps_off, "dry")      ? "DRY (card B executes nothing: the knob is a no-op by rule)"
                     : !std::strcmp(pd->ps_off, "lean")   ? "it needs the shadow plan (WDB_PAIR_SHADOW=1 and the application's timeline semaphores)"
                     : !std::strcmp(pd->ps_off, "forms")  ? "it needs the driver's spec-4 per-signal scopes (WDB_PAIR_FORMS=auto, spec >= 4)"
                                                          : "pair mode is off");
    if (pd->ps_knob && pd->ps_active)
        WDB_LOG_INFO("PAIR_INIT dev=D%u present_scope=owner: the binary semaphore a present waits on is signalled with the scope of the card that "
                     "drew the frame alone (VK_PAIR_SIGNAL_SCOPE_CARD_A/B_WDB); the fence, every other signal and every other batch unchanged; "
                     "a GPU wait on such a semaphore demotes it and gets compensating lane waits (round 18, M18-PRESENT-SCOPE.md; PAIR_PSCOPE)%s%s",
                     dev.index, pd->ps_test_wrong ? "; WDB_TEST_PAIR_PS_WRONG=1: the OTHER card's scope is sent (negative control)" : "",
                     pd->sync.opts.ps_nocomp ? "; WDB_TEST_PAIR_PS_NOCOMP=1: no compensating lane wait (negative control)" : "");
    if (!pi.chain_scope_bad.empty())
        WDB_LOG_WARN("PAIR_KNOB dev=D%u WDB_PAIR_CHAIN_SCOPE='%s' is not merged|card; using merged (round 22)", dev.index, pi.chain_scope_bad.c_str());
    if (pd->cs_knob && !pd->cs_active)
        WDB_LOG_WARN("PAIR_KNOB dev=D%u WDB_PAIR_CHAIN_SCOPE=card is not used: %s; every chain semaphore keeps the merged scope (round 22, "
                     "M22-CHAIN-SCOPE.md)",
                     dev.index,
                     !std::strcmp(pd->cs_off, "dry")          ? "DRY (card B executes nothing: the knob is a no-op by rule)"
                     : !std::strcmp(pd->cs_off, "lean")       ? "it needs the shadow plan (WDB_PAIR_SHADOW=1 and the application's timeline semaphores)"
                     : !std::strcmp(pd->cs_off, "forms")      ? "it needs the driver's spec-4 per-signal scopes (WDB_PAIR_FORMS=auto, spec >= 4)"
                     : !std::strcmp(pd->cs_off, "pscope")     ? "WDB_PAIR_PRESENT_SCOPE=owner acts on this device (one new behaviour per launch: refused together)"
                     : !std::strcmp(pd->cs_off, "pipe_owner") ? "WDB_PAIR_PIPE_OWNER acts on this device (one new behaviour per launch: refused together)"
                                                              : "pair mode is off");
    if (pd->cs_knob && pd->cs_active)
        WDB_LOG_INFO("PAIR_INIT dev=D%u chain_scope=card: a binary semaphore a queue's own next submit waits on (vkd3d's chaining semaphore, learned "
                     "after %u such waits) is signalled with card B's scope alone (VK_PAIR_SIGNAL_SCOPE_CARD_B_WDB): card B consumes it (W2) and waits "
                     "for its own work only; card A keeps its own lane; the fence, every other signal and every other batch unchanged; a consumer "
                     "elsewhere demotes it and gets compensating lane waits (round 22, M22-CHAIN-SCOPE.md; PAIR_CSCOPE)%s%s",
                     dev.index, ChainSems::kLearnMin,
                     pd->cs_test_wrong ? "; WDB_TEST_PAIR_CS_WRONG=1: card A's scope is sent (negative control)" : "",
                     pd->cs_test_nolearn ? "; WDB_TEST_PAIR_CS_NOLEARN=1: every recorded binary signal is card-scoped (negative control)" : "");
    if (po_refused)
        WDB_LOG_WARN("PAIR_KNOB dev=D%u WDB_PAIR_PIPE_OWNER='%s' WDB_PAIR_PIPE_KEEP='%s' is not used: %s%s%s%s%s; every pipeline keeps its class (round 19)",
                     dev.index, pi.po_owner.substr(0, 48).c_str(), pi.po_keep.substr(0, 48).c_str(), po_refused,
                     po_owner.err.empty() ? "" : ": WDB_PAIR_PIPE_OWNER ", po_owner.err.c_str(), po_keep.err.empty() ? "" : ": WDB_PAIR_PIPE_KEEP ",
                     po_keep.err.c_str());
    if (pi.po_big_ts.size() && !parse_po_ts(pi.po_big_ts))
        WDB_LOG_WARN("PAIR_KNOB dev=D%u WDB_PAIR_PIPE_BIG_TS='%s' is not any|ts|nots; using ts (round 19)", dev.index, pi.po_big_ts.substr(0, 32).c_str());
    if (pd->po || poi.owner_set || poi.keep_set || pi.po_diag || pi.po_spv)
        WDB_LOG_INFO("PAIR_INIT dev=D%u pipe_owner=%zu pipe_keep=%zu pipe_owner_active=%d diag_pipes=%d diag_spv=%d pipe_big_min=%u pipe_big_ts=%s split=%s dry=%d "
                     "(round 19, M19-PIPE-OWNER.md: named buffer-writing pipelines handed OWNER at creation; the hash is FNV-1a 64 of the stages' "
                     "SPIR-V, entry points and specialization: pair_pipeown.h)%s",
                     dev.index, po_owner.hashes.size(), po_keep.hashes.size(), pd->po && !po_refused && (poi.owner_set || poi.keep_set) ? 1 : 0,
                     pd->po && pi.po_diag ? 1 : 0, pd->po && pi.po_spv ? 1 : 0, pi.po_big_min,
                     to_string(parse_po_ts(pi.po_big_ts).value_or(PoTs::Ts)), to_string(pd->split), static_cast<int>(pd->dry_level),
                     pd->dry && !po_refused && poi.owner_set ? " (DRY: the classes are handed and counted; card B executes nothing)" : "");
    if (!pi.img_both_bad.empty())
        WDB_LOG_WARN("PAIR_KNOB dev=D%u WDB_PAIR_IMG_BOTH='%s' is not off|all; using off", dev.index, pi.img_both_bad.c_str());
    if (img_refused) WDB_LOG_WARN("PAIR_KNOB dev=D%u WDB_PAIR_IMG_BOTH=all / WDB_PAIR_IMG_PROMOTE is not used: %s; using off", dev.index, img_refused);
    if (!promote_msg.empty())
        WDB_LOG_WARN("PAIR_KNOB dev=D%u WDB_PAIR_IMG_PROMOTE='%.80s' is not used: %s; using off", dev.index, pi.img_promote.c_str(), promote_msg.c_str());
    if (!img_owner_msg.empty())
        WDB_LOG_WARN("PAIR_KNOB dev=D%u WDB_PAIR_IMG_OWNER='%.80s' is not used: %s; nothing is demoted (SN2-IMAGE-STATE-PLAN.md P3)", dev.index,
                     pi.img_owner.c_str(), img_owner_msg.c_str());
    if (!pi.cfo_bad.empty()) WDB_LOG_WARN("PAIR_KNOB dev=D%u%s using full (round 16)", dev.index, pi.cfo_bad.c_str());
    if (cfo_refused)
        WDB_LOG_WARN("PAIR_KNOB dev=D%u WDB_PAIR_CF_OTHER=%s is not used: %s; using full (round 16)", dev.index, to_string(pi.cfo.mode), cfo_refused);
    if (pd->cfo.mode != CfOther::Full)
        WDB_LOG_INFO("PAIR_CFOTHER dev=D%u why=init mode=%s max=%u min=%u ts=%s count=%d (round 16, M16-PICTURE.md: %s)%s", dev.index,
                     to_string(pd->cfo.mode), pd->cfo.max, pd->cfo.min, to_string(pd->cfo.ts), pd->count_work ? 1 : 0,
                     pd->cfo.mode == CfOther::NoHv ? "every pipeline and vkCmdClearAttachments handed BOTH: in a split list the other card runs every draw "
                                                     "and dispatch and skips only OWNER-class non-pipeline commands (readbacks, queries, ...)"
                     : pd->cfo.mode == CfOther::TwinHv ? "a selected event-free conflict list runs on its frame's owner, the other card its twin WITH the "
                                                         "list's copies into host-visible buffers"
                                                       : "a selected event-free conflict list runs on its frame's owner, the other card its twin",
                     pd->dry ? " (DRY: planned and counted, every batch still tagged card A)" : "");
    if (pi.gw_b && pd->paired && !pd->gw_b)
        WDB_LOG_WARN("PAIR_KNOB dev=D%u WDB_PAIR_GPUWAIT_B=1 is not used: it needs a pattern that gives frames to both cards and WDB_AFR_EXEC=owner "
                     "(round 14): every list that waits on the GPU for query results stays where the placement put it",
                     dev.index);
    else if (pd->gw_b)
        WDB_LOG_INFO("PAIR_INIT dev=D%u gw_b=1: a list in a card-A frame whose only host-visible writes are query-result copies with WAIT into "
                     "readback buffers runs in full on card B, its twin on card A (round 14, M14-GPUWAIT.md; PAIR_GWB)%s",
                     dev.index, pd->dry ? " (DRY: planned and counted, every batch still tagged card A)" : "");
    if (pd->paired && (ext_new.def_offered || pi.show.shown || pi.show.refused))
        WDB_LOG_INFO("PAIR_EXT dev=D%u why=init show=%s show_refused=%s shown_by_knob=%s shown_default=%s enabled_new=%s db_rule=%s (round 12, M11-EXTENSIONS.md: "
                     "extensions pair mode shows beyond the two-device mode's allow-list; the knob's only while card B executes nothing%s)",
                     dev.index, show_tokens(pi.show.shown).c_str(), show_tokens(pi.show.refused).c_str(), ext_new.knob.empty() ? "-" : ext_new.knob.c_str(),
                     ext_new.def.empty() ? "-" : ext_new.def.c_str(), ext_new.enabled.empty() ? "-" : ext_new.enabled.c_str(),
                     pd->no_db_rule ? "off_test" : "on", pi.show_twocard ? "; WDB_TEST_PAIR_SHOW_TWOCARD=1: also while card B may execute (tests only)" : "");
    if (pi.split && pd->paired && !pd->split_on())
        WDB_LOG_WARN("PAIR_KNOB dev=D%u WDB_PAIR_SPLIT=1 is not used: %s (spec=%u split_drv=%s; INTERFACE.md 2.9: spec 6 and the driver's split "
                     "support on the graphics queue): every list placed on both cards runs whole there, as without the knob",
                     dev.index, to_string(pd->split), pd->spec, split_drv.c_str());
    if (pi.qp_ts && pd->paired && !pd->qp_ts)
        WDB_LOG_WARN("PAIR_KNOB dev=D%u WDB_PAIR_QP_TS=1 is not used: it needs WDB_PAIR_SPLIT=1 active (split=%s) and the round-12b pool rule (no "
                     "WDB_TEST_PAIR_NO_QPOOL_RULE / _QP_ROUND11): every query command of a split list stays OWNER (round 13)",
                     dev.index, to_string(pd->split));
    if (pd->split_on())
        WDB_LOG_INFO("PAIR_INIT dev=D%u split=%s: each pipeline's class at creation, the class of non-pipeline commands where it changes, %s "
                     "(sub-list stage 1, SUBLIST-DESIGN.md 8)%s%s%s%s%s%s%s",
                     dev.index, to_string(pd->split),
                     pd->dry ? "nothing sent with an owner (DRY: card B executes nothing; the driver predicates with 1 on card A)"
                             : "the frame's owner on the batches of the lists placed on both cards that the driver split",
                     pd->split_rt ? "; WDB_PAIR_SPLIT_RT=1: structure and trace lists split too (tests only)" : "",
                     pd->split_wrong ? "; WDB_TEST_PAIR_SPLIT_WRONGCLASS=1: every class handed over INVERTED (negative control)" : "",
                     pd->no_qpool_rule ? "; WDB_TEST_PAIR_NO_QPOOL_RULE=1: the one-class-per-query-pool rule OFF (negative control of R11-F1)" : "",
                     pd->qp_r11 ? "; WDB_TEST_PAIR_QP_ROUND11=1: round 11's pool rule exactly (no L11-1 mark, no completion order: negative control)" : "",
                     pd->qp_ts ? "; WDB_PAIR_QP_TS=1: in split lists every command on a TIMESTAMP query pool is BOTH-class (both cards write it, as in a "
                                 "whole list) and such pools are left out of the pool rule (round 13)" : "",
                     pd->qp_ts_test == QpTsTest::None ? "" : pd->qp_ts_test == QpTsTest::Any ? "; WDB_TEST_PAIR_QP_TS=any: EVERY pool left out of the pool rule (negative control)"
                                     : pd->qp_ts_test == QpTsTest::Half ? "; WDB_TEST_PAIR_QP_TS=half: only the timestamp write BOTH, its reset / copy OWNER (negative control)"
                                     : "; WDB_TEST_PAIR_QP_TS=occ: every query command BOTH, every pool left out (negative control)",
                     pd->qp_noprune ? "; WDB_TEST_PAIR_QP_NOPRUNE=1: every split use of a pool with a pending whole touch waits on the GPU (tests only)" : "");
    if (pd->entry == Reason::XsyncNoXwait)
        WDB_LOG_WARN("PAIR_XSYNC dev=D%u REFUSED: the driver's RADV_PAIR_XSYNC switch is on (%s: card B does not implicitly wait for card A) "
                     "and WDB_PAIR_XWAIT=0 was set explicitly while card B may execute: pair mode does not start (every submit and present "
                     "tagged card A). Unset WDB_PAIR_XWAIT (the switch then turns it on) or set it to 1 (REVIEW10B R10B-L1)",
                     dev.index, to_string(pd->xsync_src));
    else if (xo.forced && pd->paired)
        WDB_LOG_INFO("PAIR_XWAIT_FORCED dev=D%u the driver's RADV_PAIR_XSYNC switch is on (%s): card B does not implicitly wait for card A, so "
                     "WDB_PAIR_XWAIT is forced on%s (REVIEW10B R10B-L1)",
                     dev.index, to_string(pd->xsync_src), pd->dry ? " (DRY: counted only, nothing of it is sent)" : "");
    if (pd->paired && pd->dry_level == Dry::App)
        WDB_LOG_INFO("PAIR_INIT dev=D%u dry=1: everything is placed, planned, twinned and counted as in a real run; the driver gets each application "
                     "batch as it is, tagged card A, and every present tagged A: card B executes nothing",
                     dev.index);
    if (pd->paired && pd->dry_level == Dry::Rewrite)
        WDB_LOG_INFO("PAIR_INIT dev=D%u dry=2: the plan with the shadow rewrite active (waits on both lanes' values), every batch and present "
                     "tagged card A, twins as sinks on A: card B executes nothing%s",
                     dev.index, pd->sync.shadow ? "" : " (the shadow timelines are OFF here: the application enabled no timeline semaphores)");
    if (pd->paired && pd->ghost)
        WDB_LOG_INFO("PAIR_INIT dev=D%u dry=3 (ghost): dry=2's plan; card B's command buffers are dropped unless a query, event, marker, "
                     "host-visible write or GPU-side wait is in them (kept on card A; one with only timestamps is replaced by a replay of them); twin batches for card A kept; card A's own work and the "
                     "present as in DRY=2%s",
                     dev.index, pd->ghost_test_drop ? " (WDB_TEST_PAIR_GHOST_DROP_SIDE=1: a card-B list with a query is dropped too: negative control)" : "");
    if (pd->paired && pd->ghost_test_drop)  // (no check that the driver is the mock exists in the layer: the WARN is all the guard there is)
        WDB_LOG_WARN("PAIR_INIT dev=D%u WDB_TEST_PAIR_GHOST_DROP_SIDE=1 is active%s: TEST ONLY, card-B command buffers with a query or a timestamp "
                     "are dropped, so an application that reads those results gets nothing; never set it for a real run",
                     dev.index, pd->ghost ? "" : " (ghost mode is not: it has no effect)");
    if (pd->paired && pd->no_twin)
        WDB_LOG_WARN("PAIR_INIT dev=D%u WDB_TEST_PAIR_NO_TWIN=1: twins are recorded but never submitted (negative control; uploads in one card's "
                     "frames never reach the other)",
                     dev.index);
    if (pd->paired && pd->no_accel_rule)
        WDB_LOG_WARN("PAIR_INIT dev=D%u WDB_TEST_PAIR_NO_ACCEL_RULE=1: negative control of the round-5 rule: a list that builds / updates / copies an "
                     "acceleration structure is placed by its other classes (it may run on one card)",
                     dev.index);
    if (pd->paired && (pd->no_rt_rule || pd->no_hv_rule || pd->off_to_a))
        WDB_LOG_WARN("PAIR_INIT dev=D%u round-6 negative control:%s%s%s", dev.index,
                     pd->no_rt_rule ? " WDB_TEST_PAIR_NO_RT_RULE=1 (with ray tracing shown a buffer writer may run on one card)" : "",
                     pd->no_hv_rule ? " WDB_TEST_PAIR_NO_ACCEL_HV_RULE=1 (a structure in shared memory may be built by both cards)" : "",
                     pd->off_to_a ? " WDB_TEST_PAIR_OFF_TO_A=1 (after a fatal stop everything goes to card A, as before round 6)" : "");
    if (pd->paired && pd->no_owed)
        WDB_LOG_WARN("PAIR_INIT dev=D%u WDB_TEST_PAIR_NO_OWED=1: negative control of G2: a card an application batch does not reach gets none of its "
                     "waits (round 1b's lean plan)",
                     dev.index);
    if (pd->paired && (pd->sync.opts.keep_waits || pd->sync.opts.drop_waits))
        WDB_LOG_WARN("PAIR_INIT dev=D%u %s: negative control of the shadow timelines (%s)", dev.index,
                     pd->sync.opts.keep_waits ? "WDB_TEST_PAIR_KEEP_WAITS=1" : "WDB_TEST_PAIR_DROP_WAITS=1",
                     pd->sync.opts.keep_waits ? "every wait kept as the application made it: one card waits for the other's work" : "shadow waits left out: waits are lost");
    if (pd->paired && pd->exec_both) WDB_LOG_INFO("PAIR_INIT dev=D%u exec=both: every command buffer without a side effect runs on both cards; only the presenting card alternates", dev.index);
}

void on_device_destroying(DeviceData& dev) {
    PDev* pd = dev.pair;
    if (!pd) return;
    guarded("pair::on_device_destroying", [&] {
        if (pd->paired && !pd->fatal.load()) poll_info(*pd, "destroy");
        log_stats(*pd, "destroy");
        diag_destroy(*pd);
        if (pd->po) po_destroy(*pd);  // round 19
        pace_destroy(*pd);  // round 16
        sync_destroy(*pd);
        log::flush();  // bounded; an application that _exit()s right after vkDestroyDevice must not lose PAIR_STATS
    });
    dev.pair = nullptr;
    delete pd;
}

PFN_vkVoidFunction get_device_proc(DeviceData& dev, const char* name) {
    PDev* pd = dev.pair;
    if (!pd || !name || !dev.table.GetDeviceProcAddr) return nullptr;
    if (!dev.table.GetDeviceProcAddr(dev.device, name)) return nullptr;  // only what the next layer exposes
    if (PFN_vkVoidFunction f = submit_proc(name)) return f;
    if (PFN_vkVoidFunction f = present_proc(name)) return f;
    if (!pd->paired) return nullptr;  // refused at entry: only the tags (card A) are the layer's
    if (PFN_vkVoidFunction f = obj_proc(name)) return f;
    if (PFN_vkVoidFunction f = diag_proc(*pd, name)) return f;  // WDB_PAIR_DIAG_LISTS only (draws, dispatches, push constants, names)
    if (PFN_vkVoidFunction f = seg_proc(*pd, name)) return f;   // stage 0: the class model only (draws, dispatches, conditional rendering)
    if (PFN_vkVoidFunction f = count_proc(*pd, name)) return f;  // owner_big / owner_small only (dispatches; draws with WDB_PAIR_BIG_DRAWS)
    if (PFN_vkVoidFunction f = cmd_proc(name)) return f;
    if (PFN_vkVoidFunction f = sync_proc(name)) return f;
    return nullptr;
}

Reason poll_info(PDev& pd, const char* where) {
    const InfoSnap s = read_info(pd.get_info, pd.dd->device, pd.spec, nullptr);
    const Reason r = health(s, pd.dry);  // round 17: under DRY a card-A-only object does not stop pair mode (a_only_dry_ok)
    if (r == Reason::Ok || !pd.paired) return r;
    pd.driver_bad.store(true);  // round 6 (F1): card B is not usable: after this nothing runs on it (off_route)
    pd.fatal.store(true);
    pd.on.store(false);
    std::lock_guard<std::mutex> lk(pd.line_mu);
    if (!pd.fatal_logged) {
        pd.fatal_logged = true;
        WDB_LOG_ERROR("PAIR_FATAL dev=D%u reason=%s where=%s dry=%d frame=%" PRIu64 " cards=%u fallback=%" PRIu64 " refused=%" PRIu64
                      " lost=%d,%d device_lost=%d a_only=%s route=%s ; card B can no longer be trusted (ruling 75 PMR-4); every later submit "
                      "and present returns VK_ERROR_DEVICE_LOST; its batches go to card %s (round 6, F1: none = waits, signals and fence only, no "
                      "command buffers)",
                      pd.index, to_string(r), where, static_cast<int>(pd.dry_level), pd.frame.load(), s.cards, s.fallback, s.refused, s.lost[0] ? 1 : 0,
                      s.lost[1] ? 1 : 0, s.device_lost ? 1 : 0, s.a_only ? std::to_string(*s.a_only).c_str() : "unreported",
                      route_name(off_route(pd.pattern, true, pd.dry, false, pd.off_to_a)),
                      route_name(off_route(pd.pattern, true, pd.dry, false, pd.off_to_a)));
    }
    return r;
}

void stop_pair(PDev& pd, const char* why, const char* where) {
    // ruling 81d (M1R-3, M1R-5): while card B may execute, stopping is fatal: with no copies between the cards, card A holds none of the
    // frame-phase contents card B wrote (and the reverse), so "every later frame on A" is a fault risk, not a few wrong frames. Under
    // DRY card B executed nothing: pair mode just stops (every later batch tagged A), the application is not told; the line is the same.
    // M8-RT-GATE G1: fatal BEFORE on goes false, so a submit or present racing on another thread never sees "off and not fatal" (it
    // would take the plain card-A path with its command buffers; in pattern b card A never built this run's structures).
    if (!pd.dry) pd.fatal.store(true);
    const bool was = pd.on.exchange(false);
    std::lock_guard<std::mutex> lk(pd.line_mu);
    if (was && !pd.fatal_logged) {
        pd.fatal_logged = true;
        if (pd.dry)
            WDB_LOG_ERROR("PAIR_FATAL dev=D%u reason=%s where=%s dry=%d frame=%" PRIu64 " submit=%" PRIu64 ": DRY (card B executed nothing): not fatal here; pair "
                          "mode stops, every later submit and present tagged card A, the application is not told",
                          pd.index, why, where, static_cast<int>(pd.dry_level), pd.frame.load(), pd.c.submits.load());
        else
            WDB_LOG_ERROR("PAIR_FATAL dev=D%u reason=%s where=%s dry=0 frame=%" PRIu64 " submit=%" PRIu64 " route=%s ; card B may have executed this run's frames "
                          "(ruling 81d); every batch of this call and every later submit and present goes to card %s (round 6, F1: the card "
                          "that holds the frames' inputs) and returns VK_ERROR_DEVICE_LOST",
                          pd.index, why, where, pd.frame.load(), pd.c.submits.load(), route_name(off_route(pd.pattern, true, false, !pd.driver_bad.load(), pd.off_to_a)),
                          route_name(off_route(pd.pattern, true, false, !pd.driver_bad.load(), pd.off_to_a)));
    }
}

TStat& tstat(PDev& pd) {
    struct Slot {
        uint64_t serial = 0;
        TStat* st = nullptr;
    };
    static thread_local Slot cache[2];
    for (Slot& c : cache)
        if (c.serial == pd.serial) return *c.st;
    auto st = std::make_unique<TStat>();
    TStat* raw = st.get();
    {
        std::lock_guard<std::mutex> lk(pd.ts_mu);
        pd.tstats.push_back(std::move(st));
    }
    cache[1] = cache[0];  // two devices at a time keep their slots; a third evicts the older (it then gets a new slot: counted apart)
    cache[0] = Slot{pd.serial, raw};
    return *raw;
}

// Round 10 (PAIR_SUBLIST, WDB_PAIR_SPLIT=1): the sub-list counts, per frame over the frames presented (run so far).
void split_log(PDev& pd, const char* why, double fr) {
    const Counters& c = pd.c;
    auto f = [&](const std::atomic<uint64_t>& a) { return static_cast<double>(a.load()) / fr; };
    uint64_t both = 0;
    for (size_t i = static_cast<size_t>(SplitWhy::Unknown); i < static_cast<size_t>(SplitWhy::kCount); ++i) both += c.sl_why[i].load();
    both += c.sl_why[static_cast<size_t>(SplitWhy::Split)].load();
    std::string r;
    char b[48];
    for (size_t i = 1; i < 10; ++i) {
        std::snprintf(b, sizeof b, "%s%" PRIu64, i == 1 ? "" : ",", c.sl_reason[i].load());
        r += b;
    }
    auto w = [&](SplitWhy x) { return c.sl_why[static_cast<size_t>(x)].load(); };
    WDB_LOG_INFO("PAIR_SUBLIST dev=D%u why=%s split=%s owner_sent=%d frames=%.0f both_lists_f=%.2f split_f=%.2f whole_f=%.2f why_unknown=%" PRIu64
                 " why_exec_both=%" PRIu64 " why_unanchored=%" PRIu64 " why_event=%" PRIu64 " why_gpuwait=%" PRIu64 " why_accel=%" PRIu64 " why_noinfo=%" PRIu64
                 " why_driver=%" PRIu64 " owner_batches_f=%.2f owner_cbs_f=%.2f cbs_f=%.2f drv_split_f=%.2f drv_unsplit_f=%.2f reasons=%s owner_work_f=%.1f "
                 "both_work_f=%.1f owner_writes_f=%.1f forced_both_f=%.2f pipe_owner=%" PRIu64 " pipe_both=%" PRIu64 " cls_calls_f=%.1f rb=%" PRIu64
                 " rb_fail=%" PRIu64 " gw_whole=%" PRIu64 " why_qpool=%" PRIu64 " qp_taint_end=%" PRIu64 " qp_taint_sub=%" PRIu64 " qp_split_pools=%" PRIu64
                 " qp_split_lists=%" PRIu64 " qp_whole_lists=%" PRIu64 " qp_mix=%" PRIu64 " qp_stop=%" PRIu64
                 " qp_taint_qp=%" PRIu64 " qp_pend=%" PRIu64 " qp_wait=%" PRIu64 " qp_done=%" PRIu64 " qp_nosem=%" PRIu64 " qp_sigs=%" PRIu64 " qp_r11=%d"
                 " qp_ts=%d qp_ts_split=%" PRIu64 " qp_ts_would=%" PRIu64 " qp_xq=%" PRIu64 " qp_unsent=%" PRIu64 " qp_xcard=%" PRIu64
                 " pipe_imgown=%" PRIu64 " swap_whole=%" PRIu64
                 " (lists placed on both cards in frames: split / whole and why; batches and command buffers sent with an owner; the driver's "
                 "answers over the command buffers submitted in frames: split, not split, notSplitReason 1-9 totals, the work counts; round 11 "
                 "R11-F1: query pools kept to one class per pool; round 12b L11-1/2: marks by pool-rule lists, pending whole touches ordered before a split use; round 13: "
                 "timestamp-only pools BOTH-class / would split with WDB_PAIR_QP_TS=1, waits on another queue's value, unsent values, other-card one-card touches)",
                 pd.index, why, to_string(pd.split), pd.split == SplitState::On ? 1 : 0, fr, static_cast<double>(both) / fr, f(c.sl_why[0]),
                 static_cast<double>(both - c.sl_why[0].load()) / fr, w(SplitWhy::Unknown), w(SplitWhy::ExecBoth), w(SplitWhy::Unanchored),
                 w(SplitWhy::Event), w(SplitWhy::GpuWait), w(SplitWhy::Accel), w(SplitWhy::NoInfo), w(SplitWhy::Driver), f(c.sl_owner_batches),
                 f(c.sl_owner_cbs), f(c.sl_cbs_frame), f(c.sl_drv_split), f(c.sl_drv_unsplit), r.c_str(), f(c.sl_owner_work), f(c.sl_both_work),
                 f(c.sl_owner_writes), f(c.sl_forced_both), c.sl_pipe_owner.load(), c.sl_pipe_both.load(), f(c.sl_cls_calls), c.sl_rb.load(),
                 c.sl_rb_fail.load(), c.sl_gw_whole.load(), w(SplitWhy::QueryPool), c.sl_qp_taint_end.load(), c.sl_qp_taint_sub.load(),
                 c.sl_qp_split_pools.load(), c.sl_qp_split_lists.load(), c.sl_qp_whole_lists.load(), c.sl_qp_mix.load(), c.sl_qp_stop.load(),
                 c.sl_qp_taint_qp.load(), c.sl_qp_pend.load(), c.sl_qp_wait.load(), c.sl_qp_done.load(), c.sl_qp_nosem.load(), c.sl_qp_sigs.load(),
                 pd.qp_r11 ? 1 : 0, pd.qp_ts ? 1 : 0, c.sl_qp_ts_split.load(), c.sl_qp_ts_would.load(), c.sl_qp_xq.load(), c.sl_qp_unsent.load(),
                 c.sl_qp_xcard.load(), c.sl_pipe_imgown.load(), c.sl_swap_whole.load());
}

// Round 16 (PAIR_CFOTHER, WDB_PAIR_CF_OTHER, M16-PICTURE.md): per frame over the frames presented (run so far); mz_* must be 0.
void cfo_log(PDev& pd, const char* why, double fr) {
    const CfoCounters& c = pd.cfoc;
    auto f = [&](const std::atomic<uint64_t>& a) { return static_cast<double>(a.load()) / fr; };
    auto l = [&](CfWhy w) { return f(c.left[static_cast<size_t>(w)]); };
    WDB_LOG_INFO("PAIR_CFOTHER dev=D%u why=%s mode=%s frames=%.0f cand_f=%.3f treated_f=%.3f left_size_f=%.3f left_ts_f=%.3f left_block_f=%.3f "
                 "left_twinbad_f=%.3f unanch_f=%.3f owner_a_f=%.3f owner_b_f=%.3f twin_sent_f=%.3f ts_f=%.3f hv_in_f=%.3f hv_lists_f=%.3f "
                 "hv_out_treated_f=%.3f nohv_pipes=%" PRIu64 " mz_hv_other=%" PRIu64 " mz_block=%" PRIu64 " mz_both=%" PRIu64 " mz_split=%" PRIu64
                 " mz_off=%" PRIu64 " (round 16: event-free conflict lists on both cards in frames, placed on their owner by the knob or left "
                 "by reason; treated by owner card, with a twin sent, with timestamps; twinhv copies into host-visible buffers in twins; mz_* must be 0)",
                 pd.index, why, to_string(pd.cfo.mode), fr, f(c.cand), f(c.treated), l(CfWhy::Size), l(CfWhy::Ts), l(CfWhy::Block), l(CfWhy::TwinBad),
                 f(c.unanch), f(c.owner_a), f(c.owner_b), f(c.twin_sent), f(c.ts), f(c.hv_in), f(c.hv_lists), f(c.hv_out_treated), c.nohv_pipes.load(),
                 c.mz_hv_other.load(), c.mz_block.load(), c.mz_both.load(), c.mz_split.load(), c.mz_off.load());
}

// Stage 0 (PAIR_SEGMODEL): the class model's totals (run so far, per frame over the frames presented); PM-2's waits (PAIR_XWAIT).
void seg_model_log(PDev& pd, const char* why, double fr) {
    const Counters& c = pd.c;
    if (pd.segmodel) {
        std::string k;
        char b[96];
        for (size_t i = 1; i < static_cast<size_t>(CKind::kCount); ++i) {
            const uint64_t o = c.seg_cmds[i][1].load(), x = c.seg_cmds[i][2].load();
            if (!o && !x) continue;
            std::snprintf(b, sizeof b, " %s=%.1f/%.1f", to_string(static_cast<CKind>(i)), static_cast<double>(o) / fr, static_cast<double>(x) / fr);
            k += b;
        }
        auto f = [&](const std::atomic<uint64_t>& a) { return static_cast<double>(a.load()) / fr; };
        WDB_LOG_INFO("PAIR_SEGMODEL dev=D%u why=%s model=%s frames=%.0f cbs_f=%.2f changes_f=%.2f changes_any_f=%.2f key_changes_f=%.2f runs_owner_f=%.2f "
                     "runs_both_f=%.2f in_render_changes_f=%.2f in_query_changes_f=%.2f condrender_changes_f=%.2f forced_f=%.2f undecided_f=%.2f lists_owner_f=%.2f "
                     "lists_both_f=%.2f lists_mixed_f=%.2f lists_none_f=%.2f cf_cbs_f=%.2f cf_changes_f=%.2f cf_mixed_f=%.2f accel_cbs_f=%.2f accel_changes_f=%.2f "
                     "both_cbs_f=%.2f both_changes_f=%.2f both_mixed_f=%.2f side_both=%" PRIu64 " bufw_owner=%" PRIu64 " secondary_cbs=%" PRIu64
                     " unstamped=%" PRIu64 " rt_pipes=%" PRIu64 " rt_pipes_write=%" PRIu64 " rt_libs=%" PRIu64 " rt_deferred=%" PRIu64
                     " (per frame; cmds owner/both by kind):%s",
                     pd.index, why, pd.seg_wrong ? "wrongclass" : "on", fr, f(c.seg_cbs), f(c.seg_changes), f(c.seg_changes_any), f(c.seg_key_changes),
                     f(c.seg_runs_owner), f(c.seg_runs_both), f(c.seg_in_render), f(c.seg_in_query), f(c.seg_in_cond), f(c.seg_forced), f(c.seg_undecided),
                     f(c.seg_lists_owner), f(c.seg_lists_both), f(c.seg_lists_mixed), f(c.seg_lists_none), f(c.seg_cf_cbs), f(c.seg_cf_changes),
                     f(c.seg_cf_mixed), f(c.seg_accel_cbs), f(c.seg_accel_changes), f(c.seg_both_cbs), f(c.seg_both_changes), f(c.seg_both_mixed),
                     c.seg_side_both.load(), c.seg_bufw_owner.load(), c.seg_secondary.load(), c.seg_unstamped.load(), c.rt_pipes.load(), c.rt_pipes_write.load(),
                     c.rt_libs.load(), c.rt_deferred.load(), k.c_str());
    }
    if (pd.xwait)
        WDB_LOG_INFO("PAIR_XWAIT dev=D%u why=%s marks=%" PRIu64 " flags=%" PRIu64 " sinks=%" PRIu64 " had=%" PRIu64 " inherit=%" PRIu64
                     " addr=%" PRIu64 " xq=%" PRIu64 " xq_dedup=%" PRIu64 " rec_xa=%" PRIu64 " hv_bda=%" PRIu64 " gw_both_loading=%" PRIu64
                     " gw_both_frame=%" PRIu64 " gw_one=%" PRIu64 " export_dl=%" PRIu64 " frames=%.0f flags_f=%.2f sinks_f=%.2f xq_f=%.2f"
                     " l3_hv_img=%" PRIu64 " l3_xfb_hv=%" PRIu64 " l4_gw_a_wb=%" PRIu64 " l4_gw_both_wb=%" PRIu64 " l4_gw_b=%" PRIu64
                     " (PM-2: card-A batches that wrote shared memory; card-B batches given waitOtherCard; card-B sinks with it before a both-card batch; "
                     "already flagged; round 8: card-A batches marked for a wait on another queue's card-A shared write; marks from a device-address "
                     "store; card-B waits on card A's share of another queue's producer added / already waited; records carrying xa; host-visible "
                     "device-address allocations alive; lists with a GPU-side wait on both cards in Loading / in a frame / on one card; device-local "
                     "allocations for export; round 11 (REVIEW10B L3 / L4): lists in frames on card A or both cards writing a host-visible image / "
                     "transform feedback into a host-visible buffer; GPU-wait lists on card A / on both cards / on card B whose waited object a "
                     "list on card B or both cards wrote)",
                     pd.index, why, c.xw_marks.load(), c.xw_flags.load(), c.xw_sinks.load(), c.xw_had.load(), c.xw_inherit.load(), c.xw_addr.load(),
                     c.xw_xq.load(), c.xw_xq_dedup.load(), c.xw_rec_xa.load(), pd.hv_bda_live.load(), c.gw_both_loading.load(), c.gw_both_frame.load(),
                     c.gw_one.load(), c.mem_export_dl.load(), fr, static_cast<double>(c.xw_flags.load()) / fr, static_cast<double>(c.xw_sinks.load()) / fr,
                     static_cast<double>(c.xw_xq.load()) / fr, c.l3_hv_img.load(), c.l3_xfb_hv.load(), c.l4_gw_a_wb.load(), c.l4_gw_both_wb.load(),
                     c.l4_gw_b.load());
    if (pd.rec_gw)  // round 14 (M14-GPUWAIT.md)
        WDB_LOG_INFO("PAIR_GWB dev=D%u why=%s gw_b=%d frames=%.0f lists=%" PRIu64 " moved=%" PRIu64 " would=%" PRIu64 " a_side=%" PRIu64
                     " a_dst=%" PRIu64 " a_other=%" PRIu64 " b_own=%" PRIu64 " both=%" PRIu64 " lists_f=%.2f moved_f=%.2f would_f=%.2f (round 14: lists "
                     "in frames with a query-result copy with WAIT: moved from card A to card B by WDB_PAIR_GPUWAIT_B / movable with it off; kept on "
                     "card A in a card-A frame because of another host-visible write, a destination that is not a readback buffer, other one-card work; "
                     "on card B in a card-B frame; on both cards)",
                     pd.index, why, pd.gw_b ? 1 : 0, fr, c.gwb_lists.load(), c.gwb_moved.load(), c.gwb_would.load(), c.gwb_a_side.load(),
                     c.gwb_a_dst.load(), c.gwb_a_other.load(), c.gwb_b_own.load(), c.gwb_both.load(), static_cast<double>(c.gwb_lists.load()) / fr,
                     static_cast<double>(c.gwb_moved.load()) / fr, static_cast<double>(c.gwb_would.load()) / fr);
}

void log_stats(PDev& pd, const char* why) {
    std::lock_guard<std::mutex> lk(pd.stat_mu);
    const Counters& c = pd.c;
    // the interval since the previous line, and the clock
    StatSnap now;
    now.ns = clk::steady_ns();
    now.ticks = clk::ticks();
    now.frames = c.presents.load();
    {
        std::lock_guard<std::mutex> tl(pd.ts_mu);
        for (const auto& t : pd.tstats) {
            now.hook_ticks += t->hook_ticks.load(std::memory_order_relaxed);
            now.twin_ticks += t->twin_ticks.load(std::memory_order_relaxed);
            now.hooks += t->hooks.load(std::memory_order_relaxed);
            now.twin_calls += t->twin_calls.load(std::memory_order_relaxed);
            now.dsu += t->dsu.load(std::memory_order_relaxed);  // round 15
            now.dsu_lock += t->dsu_lock.load(std::memory_order_relaxed);
            now.dsu_cont += t->dsu_cont.load(std::memory_order_relaxed);
            now.tpl += t->tpl.load(std::memory_order_relaxed);
            now.dsa += t->dsa.load(std::memory_order_relaxed);
            now.dsa_lock += t->dsa_lock.load(std::memory_order_relaxed);
            now.dsa_cont += t->dsa_cont.load(std::memory_order_relaxed);
        }
    }
    // round 15 (M15-LOCKS.md): the locks left on per-call paths
    {
        const Tables& t = pd.t;
        now.cbm = t.cbs.cache_misses();
        now.cbm_cont = t.cbs.cache_contended();
        now.tmu = t.mu.locks();
        now.tmu_cont = t.mu.contended();
        now.amu = t.amu.locks();
        now.amu_cont = t.amu.contended();
        for (const LfMap* m : {&t.bufs, &t.images, &t.pipes, &t.qpools, &t.dsets, &t.bviews, &t.events, &t.iviews, &t.fbs, &t.accels}) {
            now.lfw += m->locks();
            now.lfw_cont += m->contended();
        }
        now.lfw += t.templates.locks();
        now.lfw_cont += t.templates.contended();
        now.syn = c.syn.load(std::memory_order_relaxed);
        now.syn_cont = c.syn_cont.load(std::memory_order_relaxed);
    }
    now.t_classify = c.t_classify.load();
    now.t_split = c.t_split.load();
    now.t_driver_submit = c.t_driver_submit.load();
    now.t_present = c.t_present.load();
    now.t_driver_present = c.t_driver_present.load();
    now.stamps = c.stamps.load();
    now.submits = c.submits.load();
    now.drv = c.drv_app.load() + c.drv_twin.load() + c.drv_sink.load() + c.drv_appempty.load() + c.drv_wait.load() + c.drv_sig.load() + c.drv_fence.load();
    now.app_batches = c.app_batches.load();
    // periodic lines: per frame over the interval since the previous line; the destroy line: per frame over the whole run
    StatSnap zero;
    zero.ns = pd.clk_ns0;
    zero.ticks = pd.clk_t0;
    const bool whole = std::strcmp(why, "destroy") == 0;
    const StatSnap& l = whole ? zero : pd.last;
    const double tpn = clk::ticks_per_ns(pd.clk_t0, pd.clk_ns0, now.ticks, now.ns);
    const uint64_t fr = now.frames - l.frames;
    const double div = fr ? static_cast<double>(fr) : 1.0;
    auto us_f = [&](uint64_t a, uint64_t b) { return static_cast<double>(a - b) / tpn / 1000.0 / div; };
    auto pf = [&](uint64_t a, uint64_t b) { return static_cast<double>(a - b) / div; };  // round 15: a count per frame
    const double classify = us_f(now.t_classify, l.t_classify), hooks = us_f(now.hook_ticks, l.hook_ticks), twin = us_f(now.twin_ticks, l.twin_ticks),
                 split = us_f(now.t_split, l.t_split), present = us_f(now.t_present, l.t_present);
    const uint64_t reads = 2 * (now.hooks - l.hooks) + 2 * (now.twin_calls - l.twin_calls) + (now.stamps - l.stamps);
    const double clock_ns = static_cast<double>(pd.clk_cost_mt) / 1000.0 / tpn;
    const double cat_n[5] = {static_cast<double>(c.cat[0].load()), static_cast<double>(c.cat[1].load()), static_cast<double>(c.cat[2].load()),
                             static_cast<double>(c.cat[3].load()), static_cast<double>(c.cat[4].load())};
    WDB_LOG_INFO(
        "PAIR_STATS dev=D%u why=%s state=%s dry=%d shadow=%s fatal=%d frames=%" PRIu64 " frames_a=%" PRIu64 " frames_b=%" PRIu64 " present_b=%" PRIu64
        " submits=%" PRIu64 " app_batches=%" PRIu64 " a_path_submits=%" PRIu64 " batches_a=%" PRIu64 " batches_b=%" PRIu64 " batches_both=%" PRIu64
        " batches_twin=%" PRIu64 " batches_wait=%" PRIu64 " batches_empty=%" PRIu64 " sent_a=%" PRIu64 " sent_b=%" PRIu64 " sent_both=%" PRIu64
        " dry_twin_batches=%" PRIu64 " splits=%" PRIu64 " cbs=%" PRIu64 " cb_owner=%.0f cb_twin=%.0f cb_both=%.0f cb_conflict=%.0f cb_unknown=%.0f"
        " cbs_side=%" PRIu64 " cbs_ts=%" PRIu64 " both_loading=%" PRIu64 " both_exec=%" PRIu64 " both_bufw_bind=%" PRIu64 " both_bufw_dst=%" PRIu64
        " both_bufw_xfb=%" PRIu64 " both_twin_bad=%" PRIu64 " ts_both=%" PRIu64 " both_cf_hvdst=%" PRIu64 " both_side_loading=%" PRIu64
        " conflict=%.0f cf_query=%" PRIu64 " cf_event=%" PRIu64
        " cf_marker=%" PRIu64 " cf_hvdst=%" PRIu64 " cf_hvstore=%" PRIu64 " cf_event_kept=%" PRIu64 " cfb_query=%" PRIu64 " cfb_marker=%" PRIu64
        " cfb_hvdst=%" PRIu64 " cfb_hvstore=%" PRIu64 " both_cf_all=%" PRIu64 " both_loading_event=%" PRIu64 " conflict_mode=%s cf_big_owner=%" PRIu64
        " cf_big_both=%" PRIu64 " cf_small_owner=%" PRIu64 " cf_small_both=%" PRIu64 " forms=%s drv_d7=%" PRIu64 " drv_scoped=%" PRIu64 " f4_sinks_gone=%" PRIu64
        " f4_sinks_d7=%" PRIu64 " f4_empties_gone=%" PRIu64 " hv_storage_live=%" PRIu64 " bufw_hvs=%" PRIu64 " twins=%" PRIu64
        " twin_cmds=%" PRIu64 " twin_cmds_rec=%" PRIu64 " twins_dropped=%" PRIu64 " twins_alloc=%" PRIu64 " twin_fail=%" PRIu64 " twin_rp=%" PRIu64
        " twin_waitev=%" PRIu64 " twin_left_swap=%" PRIu64 " twin_sec_exec=%" PRIu64 " app_tags=%" PRIu64 " pnext_dropped=%" PRIu64
        " submit_errors=%" PRIu64 " exceptions=%" PRIu64 " drv_app=%" PRIu64 " drv_twin=%" PRIu64 " drv_sink=%" PRIu64 " drv_appempty=%" PRIu64
        " drv_wait=%" PRIu64 " drv_sig=%" PRIu64 " drv_fence=%" PRIu64 " drv_f=%.2f app_batches_f=%.2f iv_frames=%" PRIu64 " us_classify=%.2f us_hooks=%.2f us_twin=%.2f us_split=%.2f us_present=%.2f us_total=%.2f"
        " us_drv_submit=%.2f us_drv_present=%.2f hooks_f=%.1f twin_cmds_f=%.1f submits_f=%.2f clock=%s clock_ns=%.1f reads_f=%.0f us_measure=%.2f"
        " dsu_f=%.1f dsu_lock_f=%.2f dsu_cont_f=%.2f tpl_f=%.1f dsa_f=%.1f dsa_lock_f=%.2f dsa_cont_f=%.2f cbm_f=%.1f cbm_cont_f=%.2f tmu_f=%.2f"
        " tmu_cont_f=%.2f amu_f=%.2f amu_cont_f=%.2f lfw_f=%.2f lfw_cont_f=%.2f syn_f=%.2f syn_cont_f=%.2f tpl_full=%" PRIu64
        " why_imgw=%" PRIu64 " img_swap_kept=%" PRIu64 " img_event_kept=%" PRIu64
        " img_demoted_binds=%" PRIu64 " img_demoted_lists=%" PRIu64 " img_mixed_lists=%" PRIu64
        " img_bare_lists=%" PRIu64 " img_own_pipes=%" PRIu64 " img_over=%" PRIu64
        " ghost=%d ghost_dropped_cbs=%" PRIu64 " ghost_kept_side=%" PRIu64 " ghost_kept_side_ms_f=%.3f ghost_twin_a=%" PRIu64 " ghost_ts_stub=%" PRIu64 " ghost_ts_writes=%" PRIu64 " ghost_ts_overflow=%" PRIu64 " ghost_fallback=%" PRIu64 " ghost_ts_nostub=%" PRIu64 " ghost_stub_ms_f=%.3f ghost_split_owner=%" PRIu64 "",
        pd.index, why, pd.on.load() ? "on" : "off", static_cast<int>(pd.dry_level), pd.sync.shadow ? "on" : pd.sync.shadow_why, pd.fatal.load() ? 1 : 0, now.frames, c.frames_a.load(), c.frames_b.load(),
        c.present_sent_b.load(), now.submits, c.app_batches.load(), c.a_path_submits.load(), c.batches_a.load(), c.batches_b.load(), c.batches_both.load(),
        c.batches_twin.load(), c.batches_wait.load(), c.batches_empty.load(), c.sent_a.load(), c.sent_b.load(), c.sent_both.load(),
        c.dry_twin_batches.load(), c.splits.load(), c.cbs.load(), cat_n[0], cat_n[1], cat_n[2], cat_n[3], cat_n[4], c.cbs_side.load(), c.cbs_ts.load(),
        c.why_loading.load(), c.why_exec.load(), c.why_bufw_bind.load(), c.why_bufw_dst.load(), c.why_bufw_xfb.load(), c.why_twin_bad.load(),
        c.why_ts_both.load(), c.why_cf_hvdst.load(), c.why_loading_side.load(), cat_n[3], c.cf_query.load(), c.cf_event.load(), c.cf_marker.load(),
        c.cf_hvdst.load(), c.cf_hvstore.load(), c.cf_event_kept.load(), c.cfb_query.load(), c.cfb_marker.load(), c.cfb_hvdst.load(), c.cfb_hvstore.load(),
        c.why_cf_all.load(), c.why_loading_event.load(), to_string(pd.conflict), c.cf_big_owner.load(), c.cf_big_both.load(), c.cf_small_owner.load(),
        c.cf_small_both.load(), pd.forms4 ? "new" : "old", c.drv_d7.load(), c.drv_scoped.load(), c.f4_sinks_gone.load(), c.f4_sinks_d7.load(),
        c.f4_empties_gone.load(), pd.hv_storage_live.load(), c.bufw_hvs.load(), c.twins_sub.load(), c.twin_cmds_sub.load(), now.twin_calls, c.twins_dropped.load(),
        c.twins_alloc.load(), c.twin_fail.load(), c.twin_rp.load(), c.twin_waitev.load(), c.twin_left_swap.load(), c.twin_sec_exec.load(),
        c.app_tags.load(), c.pnext_dropped.load(), c.submit_errors.load(), c.exceptions.load(), c.drv_app.load(), c.drv_twin.load(), c.drv_sink.load(),
        c.drv_appempty.load(), c.drv_wait.load(), c.drv_sig.load(), c.drv_fence.load(), static_cast<double>(now.drv - l.drv) / div,
        static_cast<double>(now.app_batches - l.app_batches) / div, fr, classify, hooks, twin, split, present,
        classify + hooks + twin + split + present, us_f(now.t_driver_submit, l.t_driver_submit), us_f(now.t_driver_present, l.t_driver_present),
        static_cast<double>(now.hooks - l.hooks) / div, static_cast<double>(now.twin_calls - l.twin_calls) / div,
        static_cast<double>(now.submits - l.submits) / div, pd.timing ? clk::name() : "off", clock_ns, static_cast<double>(reads) / div,
        static_cast<double>(reads) / div * clock_ns / 1000.0, pf(now.dsu, l.dsu), pf(now.dsu_lock, l.dsu_lock), pf(now.dsu_cont, l.dsu_cont),
        pf(now.tpl, l.tpl), pf(now.dsa, l.dsa), pf(now.dsa_lock, l.dsa_lock), pf(now.dsa_cont, l.dsa_cont), pf(now.cbm, l.cbm), pf(now.cbm_cont, l.cbm_cont),
        pf(now.tmu, l.tmu), pf(now.tmu_cont, l.tmu_cont), pf(now.amu, l.amu), pf(now.amu_cont, l.amu_cont), pf(now.lfw, l.lfw), pf(now.lfw_cont, l.lfw_cont),
        pf(now.syn, l.syn), pf(now.syn_cont, l.syn_cont), pd.t.templates.full(), c.why_imgw.load(), c.img_swap_kept.load(), c.img_event_kept.load(),
        c.img_demoted_binds.load(), c.img_demoted_lists.load(), c.img_mixed_lists.load(),
        c.img_bare_lists.load(), c.img_own_pipes.load(), c.img_over.load(), (pd.ghost && pd.sync.shadow) ? 1 : 0, c.ghost_dropped_cbs.load(), c.ghost_kept_side.load(),
        diag_ghost_side_ms(pd, now.frames), c.ghost_twin_a.load(), c.ghost_ts_stub.load(), c.ghost_ts_writes.load(), c.ghost_ts_overflow.load(),
        c.ghost_fallback.load(), c.ghost_ts_nostub.load(), diag_ghost_stub_ms(pd, now.frames), c.ghost_split_owner.load());
    pd.last = now;
    // round 5: acceleration structures and ray tracing; the one-card patterns' placement
    WDB_LOG_INFO("PAIR_ACCEL dev=D%u why=%s rt=%s onecard=%s frames=%" PRIu64 " cb_accel=%" PRIu64 " accel_both=%" PRIu64 " accel_moved=%" PRIu64
                 " accel_side=%" PRIu64 " accel_off=%" PRIu64 " accel_loading=%" PRIu64 " as_build=%" PRIu64 " as_update=%" PRIu64 " as_cmds=%" PRIu64
                 " as_indirect=%" PRIu64 " as_copy=%" PRIu64 " as_copy_mem=%" PRIu64 " as_props=%" PRIu64 " cb_trace=%" PRIu64 " trace_cmds=%" PRIu64
                 " cb_solo=%" PRIu64 " conflict_mode=%s rt_moved=%" PRIu64 " rt_off=%" PRIu64 " as_hv=%" PRIu64 " as_hv_off=%" PRIu64
                 " as_compact=%" PRIu64 " as_props_compact=%" PRIu64 " as_props_compact_both=%" PRIu64 " as_ser_hv=%" PRIu64 " as_addr_unknown=%" PRIu64
                 " off_b=%" PRIu64 " off_dropped=%" PRIu64,
                 pd.index, why, pd.rt ? "shown" : "hidden", pattern_uses_both(pd.pattern) ? "-" : pd.solo ? "solo" : "twins", now.frames,
                 c.cb_accel.load(), c.accel_both.load(), c.accel_moved.load(), c.accel_side.load(), c.accel_off.load(), c.accel_loading.load(),
                 c.as_build.load(), c.as_update.load(), c.as_cmds.load(), c.as_indirect.load(), c.as_copy.load(), c.as_copy_mem.load(), c.as_props.load(),
                 c.cb_trace.load(), c.trace_cmds.load(), c.cb_solo.load(), to_string(pd.conflict), c.rt_moved.load(), c.rt_off.load(), c.as_hv.load(),
                 c.as_hv_off.load(), c.as_compact.load(), c.as_props_compact.load(), c.as_props_compact_both.load(), c.as_ser_hv.load(),
                 c.as_addr_unknown.load(), c.off_b.load(), c.off_dropped.load());
    // round 12 (M11-EXTENSIONS.md): only when a knob extension is shown or something of it was counted (nothing new otherwise)
    if (pd.show || c.db_binds.load() || c.db_offsets.load() || c.er2.load() || c.asym_strip.load() || c.pipes_unrefl.load())
        WDB_LOG_INFO("PAIR_EXT dev=D%u why=%s show=%s frames=%" PRIu64 " db_binds=%" PRIu64 " db_offsets=%" PRIu64 " db_samplers=%" PRIu64 " db_lists=%" PRIu64
                     " db_lists_both=%" PRIu64 " db_lists_one=%" PRIu64 " db_hvstore=%" PRIu64 " db_l3=%" PRIu64 " hv_img_live=%" PRIu64 " er2=%" PRIu64
                     " asym_strip=%" PRIu64 " pipes_unrefl=%" PRIu64
                     " (descriptor-buffer binds / offset sets / embedded-sampler binds recorded; lists in frames that bound descriptor buffers, on both "
                     "cards / one card, and those the rule made side-effect lists; L3 counts from them; vkCmdEndRendering2 calls; twin barriers with the "
                     "asymmetric-event bit cleared; pipelines with a stage the layer cannot reflect)",
                     pd.index, why, show_tokens(pd.show).c_str(), now.frames, c.db_binds.load(), c.db_offsets.load(), c.db_samplers.load(), c.db_lists.load(),
                     c.db_lists_both.load(), c.db_lists_one.load(), c.db_hvstore.load(), c.db_l3.load(), pd.hv_img_live.load(), c.er2.load(),
                     c.asym_strip.load(), c.pipes_unrefl.load());
    if (pd.segmodel || pd.xwait || pd.rec_gw) seg_model_log(pd, why, static_cast<double>(std::max<uint64_t>(now.frames, 1)));  // round 14: PAIR_GWB
    if (pd.split != SplitState::Off) split_log(pd, why, static_cast<double>(std::max<uint64_t>(now.frames, 1)));  // round 10
    if (pd.cfo.mode != CfOther::Full) cfo_log(pd, why, static_cast<double>(std::max<uint64_t>(now.frames, 1)));  // round 16
    sync_log(pd, why);
    diag_log(pd, why);
    pace_log(pd, why);  // round 16 (M16-PACE.md): PAIR_PACE
    if (pd.ps_knob) pscope_log(pd, why);  // round 18 (M18-PRESENT-SCOPE.md): PAIR_PSCOPE, only with WDB_PAIR_PRESENT_SCOPE=owner
    if (pd.cs_knob) cscope_log(pd, why);  // round 22 (M22-CHAIN-SCOPE.md): PAIR_CSCOPE, only with WDB_PAIR_CHAIN_SCOPE=card
    if (pd.po) po_log(pd, why);  // round 19 (M19-PIPE-OWNER.md): PAIR_PIPEOWN / PIPEHASH / PIPESET / PIPEUSE / SPV
}

}  // namespace wdb::pair
