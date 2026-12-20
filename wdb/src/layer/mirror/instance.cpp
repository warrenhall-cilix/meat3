// Mirror mode, instance and physical device: bring-up of device B's private instance, GPU A selection (D4),
// extension / feature filtering, routing of GetInstanceProcAddr.
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <memory>

#include "common/pci.h"
#include "generated/enum_strings.h"
#include "generated/feature_names.h"
#include "generated/mirror_cmds.h"
#include "layer/mirror/btrace.h"
#include "layer/mirror/chain.h"
#include "layer/mirror/chaos.h"
#include "layer/mirror/memory.h"
#include "layer/mirror/mirror.h"
#include "layer/mirror/policy.h"
#include "layer/mirror/dep.h"
#include "layer/mirror/hetero_pair.h"
#include "layer/mirror/sparse.h"
#include "layer/mirror/state.h"
#include "layer/mirror/vsync.h"

namespace wdb::mirror {
namespace {

InstanceData* inst_of_phys(VkPhysicalDevice pd) { return pd ? find_instance(dispatch_key(pd)) : nullptr; }
InstanceData* inst_of(VkInstance i) { return i ? find_instance(dispatch_key(i)) : nullptr; }

thread_local InstanceData* t_front_inst = nullptr;

// GetInstanceProcAddr of the mirror front: what recon forwards through (mirror entry points, the next layer's
// pointer for instance-level commands, never recon itself).
PFN_vkVoidFunction front_gipa(VkInstance, const char* name) {
    InstanceData* id = t_front_inst;
    if (!id) return nullptr;
    Route r = route_instance_proc(name);
    switch (r.kind) {
        case RouteKind::Mirror: return r.fn;
        case RouteKind::Passthrough: return id->next_gipa ? id->next_gipa(id->instance, name) : nullptr;
        case RouteKind::Hidden: break;
    }
    return nullptr;
}

// The standard two-call idiom over a vector.
template <class T>
VkResult two_call(const std::vector<T>& v, uint32_t* count, T* out) {
    if (!out) {
        *count = static_cast<uint32_t>(v.size());
        return VK_SUCCESS;
    }
    const uint32_t n = std::min(*count, static_cast<uint32_t>(v.size()));
    for (uint32_t i = 0; i < n; ++i) out[i] = v[i];
    *count = n;
    return n < v.size() ? VK_INCOMPLETE : VK_SUCCESS;
}

// MIRROR_BUDGET: what the application is shown against what the driver reports (D7). Rate limited: the budget query is made
// every frame by some applications.
void log_budget(const InstanceState& st, const VkPhysicalDeviceMemoryProperties& real, const VkPhysicalDeviceMemoryProperties& shown,
                const VkPhysicalDeviceMemoryBudgetPropertiesEXT* real_b, const VkPhysicalDeviceMemoryBudgetPropertiesEXT* shown_b, uint32_t rebar_hidden) {
    static std::atomic<uint64_t> last_budget_ns{0}, last_props_ns{0};
    static std::atomic<uint32_t> n_props{0};
    const uint64_t now = mono_ns();
    std::atomic<uint64_t>& last = shown_b ? last_budget_ns : last_props_ns;
    const uint64_t prev = last.load(std::memory_order_relaxed);
    const bool early = !shown_b && n_props.load(std::memory_order_relaxed) < 4;
    if (!early && prev && now - prev < (shown_b ? 2000000000ull : 30000000000ull)) return;
    last.store(now, std::memory_order_relaxed);
    if (!shown_b) n_props.fetch_add(1, std::memory_order_relaxed);
    const std::string fields = budget_fields(real, shown, real_b, shown_b);
    WDB_LOG_INFO("MIRROR_BUDGET src=%s pct=%u same_device=%d hide_rebar=%d rebar_types_hidden=%u heaps=%u%s pct_host=%u", shown_b ? "budget" : "props",
                 st.budget_pct, st.same_device ? 1 : 0, st.hide_rebar ? 1 : 0, rebar_hidden, shown.memoryHeapCount, fields.c_str(), st.budget_pct_host);
}

// D7 and WDB_HIDE_REBAR: the memory the application sees. `budget` (VK_EXT_memory_budget, in the pNext of the 2-variant) was
// filled by A's driver and is scaled in place.
void adjust_memory_properties(const InstanceData& id, VkPhysicalDeviceMemoryProperties* mp, VkPhysicalDeviceMemoryBudgetPropertiesEXT* budget) {
    const InstanceState* st = id.mirror;
    if (!st) return;
    const VkPhysicalDeviceMemoryProperties real = *mp;
    VkPhysicalDeviceMemoryBudgetPropertiesEXT real_b{};
    if (budget) real_b = *budget;
    uint32_t hidden = 0;
    if (st->hide_rebar) hidden = hide_rebar(mp);
    if (st->test_mem.find("noncoherent") != std::string::npos) (void)test_hide_coherent(mp, st->test_mem.find("shadow_cached") != std::string::npos);
    // Budget before heaps: both read the heap flags, which scaling leaves alone.
    if (budget) scale_budget_split(budget, *mp, st->budget_pct, st->budget_pct_host);
    scale_heaps_split(mp, st->budget_pct, st->budget_pct_host);
    guard_void("MIRROR_BUDGET", [&] { log_budget(*st, real, *mp, budget ? &real_b : nullptr, budget, hidden); });
}

VkPhysicalDeviceMemoryBudgetPropertiesEXT* find_budget(void* pnext) {
    return const_cast<VkPhysicalDeviceMemoryBudgetPropertiesEXT*>(
        reinterpret_cast<const VkPhysicalDeviceMemoryBudgetPropertiesEXT*>(find_chain_node(pnext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT)));
}

}  // namespace

const VkInstanceCreateInfo* prepare_instance_create(const VkInstanceCreateInfo* app, InstanceCreate& out) {
    const uint32_t api = (app->pApplicationInfo && app->pApplicationInfo->apiVersion) ? app->pApplicationInfo->apiVersion : VK_API_VERSION_1_0;
    if (api >= VK_API_VERSION_1_1) return app;
    for (uint32_t i = 0; i < app->enabledExtensionCount; ++i)
        if (app->ppEnabledExtensionNames[i] && !std::strcmp(app->ppEnabledExtensionNames[i], VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME)) return app;
    if (app->enabledExtensionCount) out.exts.assign(app->ppEnabledExtensionNames, app->ppEnabledExtensionNames + app->enabledExtensionCount);
    out.exts.push_back(VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME);
    out.info = *app;
    out.info.enabledExtensionCount = static_cast<uint32_t>(out.exts.size());
    out.info.ppEnabledExtensionNames = out.exts.data();
    out.props2_added = true;
    return &out.info;
}

void log_instance_ext(const VkInstanceCreateInfo* app) {
    const uint32_t api = (app->pApplicationInfo && app->pApplicationInfo->apiVersion) ? app->pApplicationInfo->apiVersion : VK_API_VERSION_1_0;
    WDB_LOG_INFO("MIRROR_INSTANCE_EXT added=%s reason=app_api_below_1_1 api=%u.%u.%u (internal: A's identity queries need it; the application does not see it)",
                 VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME, VK_API_VERSION_MAJOR(api), VK_API_VERSION_MINOR(api), VK_API_VERSION_PATCH(api));
}

// Chaos exec (H8, check.defects a): a failure of the test's device B never fails the application's create call, whatever
// WDB_MIRROR_STRICT says. One WARN per process; the MIRROR_FALLBACK line that follows says strict=0.
void chaos_strict_ignored(const std::string& why) {
    static std::atomic<bool> once{false};
    if (!once.exchange(true))
        WDB_LOG_WARN("MIRROR_CHAOS_STRICT requested=1 used=0 reason=%s (chaos exec: a failure of device B never fails the application; B is not used)", why.c_str());
}

VkResult on_instance_created(InstanceData& inst, const VkInstanceCreateInfo* ci, const Config& cfg, bool recon_overlay) {
    inst.api_version = (ci->pApplicationInfo && ci->pApplicationInfo->apiVersion) ? ci->pApplicationInfo->apiVersion : VK_API_VERSION_1_0;

    // A's identity needs vkGetPhysicalDeviceProperties2 (UUIDs, PCI bus). A call the application's own instance does not
    // allow is flagged by a validation layer below this one, so a 1.0 instance without the extension gets the 1.0 query only
    // (limitation: no UUID / PCI identity for A then; B matching falls back, see docs/MIRROR_LOG_FORMAT.md MIRROR_ICD_DIAG).
    Props2 props2 = inst.api_version >= VK_API_VERSION_1_1 ? Props2::Core : Props2::None;
    for (uint32_t i = 0; props2 == Props2::None && i < ci->enabledExtensionCount; ++i)
        if (ci->ppEnabledExtensionNames[i] && !std::strcmp(ci->ppEnabledExtensionNames[i], VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME)) props2 = Props2::Khr;

    auto st = std::make_unique<InstanceState>();
    st->inst = &inst;
    st->icd_cfg = IcdConfig::from_config(cfg);
    st->a_props2 = props2;
    st->strict = cfg.get_bool("WDB_MIRROR_STRICT", false);
    set_pnext_strict(st->strict);
    if (auto p = sync::parse_fail_policy(cfg.get_string("WDB_B_FAIL"))) {
        st->fail_policy = *p;
    } else {
        WDB_LOG_WARN("mirror: WDB_B_FAIL='%s' is not degrade|lost; using degrade", cfg.get_string("WDB_B_FAIL").c_str());
    }
    auto ms = [&](const char* name, uint64_t def) {
        std::optional<int64_t> v = cfg.get_int(name);
        if (v && *v > 0) return static_cast<uint64_t>(*v);
        if (cfg.is_set(name) && !cfg.get_string(name).empty()) WDB_LOG_WARN("mirror: %s='%s' is not a positive integer; using %llu", name, cfg.get_string(name).c_str(), static_cast<unsigned long long>(def));
        return def;
    };
    st->wait_limit_ms = ms("WDB_WAIT_LIMIT_MS", 20000);
    st->b_lag_ms = ms("WDB_B_LAG_MS", 3000);
    st->lag_per_object = cfg.get_bool("WDB_TEST_B_LAG_PER_OBJECT", false);  // the stall lane's negative control (bench 6.3)
    {  // WDB_B_TRACE (diagnostics): the bounded queue trace and its MIRROR_B_STALL dump (btrace.h)
        const std::optional<int64_t> at = cfg.get_int("WDB_TEST_B_TRACE_DUMP_AT");
        btrace::configure(cfg.get_bool("WDB_B_TRACE", false), at && *at > 0 ? static_cast<uint64_t>(*at) : 0);
    }
    if (auto f = parse_b_exec(cfg.get_string("WDB_TEST_B_EXEC"))) st->exec_force = *f;
    if (auto k = parse_replay_probe(cfg.get_string("WDB_TEST_REPLAY_PROBE"))) st->replay_knob = *k;
    else WDB_LOG_WARN("mirror: WDB_TEST_REPLAY_PROBE='%s' is not auto|force|skip; using auto", cfg.get_string("WDB_TEST_REPLAY_PROBE").c_str());
    st->dirty_knob = cfg.get_string("WDB_DIRTY");
    st->hide_rebar = cfg.get_bool("WDB_HIDE_REBAR", false);
    st->vsync = static_cast<uint8_t>(vsync::knob_from(cfg));  // ruling 55
    st->test_mem = cfg.get_string("WDB_TEST_MEM");
    st->verify = cfg.get_bool("WDB_VERIFY", false);
    st->test_b_corrupt = cfg.get_bool("WDB_TEST_B_CORRUPT", false);
    {  // Stage 2b P10 (ruling 27)
        const std::string v = cfg.get_string("WDB_CACHED_SRC");
        if (v == "off") st->cached_src = false;
        else if (!v.empty() && v != "auto") WDB_LOG_WARN("mirror: WDB_CACHED_SRC='%s' is not auto|off; using auto", v.c_str());
    }
    st->afr = afr::parse_options(cfg, inst.mode == Mode::Afr);
    st->dep = dep::options_from(cfg);  // the dependency recon (Stage 2b P5): mirror and afr mode
    // P6 second cut: WDB_AFR_DEPSYNC=written|auto reads the recon's write counters and classes, so it turns the recon on.
    if (inst.mode == Mode::Afr && st->afr.depsync && !st->dep.on()) {
        st->dep.level = 1;
        st->dep_for_default_depsync = !st->afr.depsync_set;  // ruling 54: dropped per device where depsync cannot copy (dep.cpp)
        st->dep.quiet = st->dep_for_default_depsync;          // ... and no per-frame AFR_DEP lines (dep_logic.h Options::quiet)
    }
    // P8: the frame-start gate never acts at the present site of an engine that presents from its submission thread.
    st->afr.engine = afr::gate::classify_engine(ci->pApplicationInfo ? ci->pApplicationInfo->pEngineName : nullptr);
    {
        const std::optional<int64_t> n = cfg.get_int("WDB_VERIFY_SAMPLE");
        st->verify_sample = n && *n > 0 ? static_cast<uint32_t>(std::min<int64_t>(*n, 256)) : 64u;
    }

    // `detail` (chaos reasons only) is a quoted free-text field after strict=; empty keeps the line as it always was.
    auto fallback = [&](const std::string& why, const std::string& detail = std::string()) -> VkResult {
        const std::string d = detail.empty() ? std::string() : " detail=\"" + detail + "\"";
        if (st->strict && !hetero::strict_fails(true, st->icd_cfg.chaos, st->bring.hetero, why)) chaos_strict_ignored(why);
        else if (st->strict) {
            WDB_LOG_ERROR("MIRROR_FALLBACK action=fail reason=%s strict=1%s", why.c_str(), d.c_str());
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        WDB_LOG_ERROR("MIRROR_FALLBACK action=pass_through reason=%s strict=0%s (this instance runs without device B)", why.c_str(), d.c_str());
        return VK_SUCCESS;
    };

    // GPU A: the only physical device the application will see.
    std::vector<VkPhysicalDevice> pds;
    if (inst.table.EnumeratePhysicalDevices) {
        uint32_t n = 0;
        if (inst.table.EnumeratePhysicalDevices(inst.instance, &n, nullptr) == VK_SUCCESS && n) {
            pds.resize(n);
            if (inst.table.EnumeratePhysicalDevices(inst.instance, &n, pds.data()) < 0) pds.clear();
            else pds.resize(n);
        }
    }
    std::vector<DeviceIdentity> ids(pds.size());
    for (size_t i = 0; i < pds.size(); ++i) query_identity(inst.next_gipa, inst.instance, pds[i], &ids[i], nullptr, props2);
    const GpuAChoice choice = choose_gpu_a(ids, enumerate_gpus(), cfg.get_string("WDB_GPU_A"));
    const std::optional<size_t> a = choice.index;
    if (!a) return fallback("gpu_a:" + choice.error);
    st->phys_a = pds[*a];
    {
        // Why this card is A; WARN when several discrete GPUs competed and WDB_GPU_A did not settle it.
        const DeviceIdentity& d = ids[*a];
        const std::string bdf = d.has_pci ? format_bdf(d.bdf) : std::string("-");
#define WDB_GPU_SELECT_FMT "MIRROR_GPU_SELECT how=%s a=%zu bdf=%s name=\"%s\" type=%s candidates=%s connectors=%s%s"
        const char* hint = choice.ambiguous ? " (several discrete GPUs: set WDB_GPU_A to choose)" : "";
        const char* conns = choice.connectors.empty() ? "-" : choice.connectors.c_str();
        const char* cands = choice.candidates.empty() ? "-" : choice.candidates.c_str();
        if (choice.ambiguous) WDB_LOG_WARN(WDB_GPU_SELECT_FMT, choice.how, *a, bdf.c_str(), d.name.c_str(), device_type_name(d.device_type), cands, conns, hint);
        else WDB_LOG_INFO(WDB_GPU_SELECT_FMT, choice.how, *a, bdf.c_str(), d.name.c_str(), device_type_name(d.device_type), cands, conns, hint);
#undef WDB_GPU_SELECT_FMT
    }
    WDB_LOG_INFO("MIRROR_INSTANCE gpu_a=%zu/%zu name=\"%s\" bdf=%s api=%u.%u.%u strict=%d b_fail=%s wait_limit_ms=%llu b_lag_ms=%llu", *a, pds.size(),
                 ids[*a].name.c_str(), ids[*a].has_pci ? format_bdf(ids[*a].bdf).c_str() : "-", VK_API_VERSION_MAJOR(inst.api_version),
                 VK_API_VERSION_MINOR(inst.api_version), VK_API_VERSION_PATCH(inst.api_version), st->strict ? 1 : 0, sync::to_string(st->fail_policy),
                 static_cast<unsigned long long>(st->wait_limit_ms), static_cast<unsigned long long>(st->b_lag_ms));

    // Device B's private instance, below the loader.
    ADevice ad{inst.next_gipa, inst.instance, st->phys_a, props2};
    AppView app{ci->pApplicationInfo, {}};
    for (uint32_t i = 0; i < ci->enabledExtensionCount; ++i)
        if (ci->ppEnabledExtensionNames[i]) app.instance_exts.emplace_back(ci->ppEnabledExtensionNames[i]);
    IcdStatus s = bring_up_icd(st->icd_cfg, ad, app, &st->bring);
    if (!s.ok()) {
        switch (s.code) {
            case IcdError::ChaosNoB:
            case IcdError::ChaosAmbiguousB:
            case IcdError::ChaosAIntegrated:
            case IcdError::ChaosConflict: return fallback(to_string(s.code), s.detail);  // reason=chaos_no_b etc., exactly
            default: break;
        }
        return fallback(std::string("bring_up:") + to_string(s.code) + (s.detail.empty() ? "" : " " + s.detail));
    }

    // Chaos C1: log every A/B difference (once per process), now that both physical devices are known. Changes no behaviour.
    // A hetero B then ends here (chaos_report_only): see chaos_after_bring_up.
    if (st->icd_cfg.chaos) {
        const std::string diff = st->bring.match;
        ChaosHooks hooks;
        hooks.report = [&] {
            guard_void("CHAOS_DIFF", [&] {
                const ChaosSide sa{inst.next_gipa, inst.instance, st->phys_a, &st->bring.a, props2, inst.api_version};
                const ChaosSide sb{st->bring.gipa, st->bring.instance, st->bring.phys, &st->bring.b,
                                   st->bring.api_version >= VK_API_VERSION_1_1 ? Props2::Core : Props2::Khr, st->bring.api_version};
                const ChaosCollect tables{Props2::Auto, gen::kFeatureStructs, gen::kFeatureStructCount, gen::enum_name_VkFormat};
                (void)chaos_report(sa, sb, tables);
                log::flush();  // up to about two thousand lines in one burst: do not leave them in the ring
            });
        };
        hooks.tear_down_b = [&] { tear_down_icd(&st->bring); };
        const ChaosGate g = chaos_after_bring_up(true, st->bring.hetero, st->bring.chaos_report_due, diff, hooks);
        if (g.fall_back) return fallback(g.reason, g.detail);
    }
    // Chaos exec (docs/CHAOS_EXEC.md 3.1): a hetero B executes through the pair (maps, intersection). Every B failure degrades (H8).
    if (st->bring.hetero) {
        bool bad = false;
        st->chaos_b_max_mb = hetero::parse_b_max_mb(cfg.get_string("WDB_TEST_CHAOS_B_MAX_MB"), &bad);
        if (bad) WDB_LOG_WARN("mirror: WDB_TEST_CHAOS_B_MAX_MB='%s' is not an integer in 1..65536; using 256", cfg.get_string("WDB_TEST_CHAOS_B_MAX_MB").c_str());
        st->xreplay_probe = hetero::parse_xreplay(cfg.get_string("WDB_TEST_XREPLAY"), &bad);
        if (bad) WDB_LOG_WARN("mirror: WDB_TEST_XREPLAY='%s' is not probe or off; off", cfg.get_string("WDB_TEST_XREPLAY").c_str());
        std::string why;
        std::unique_ptr<hetero::HeteroPair> pair;
        guard_void("MIRROR_CHAOS_MAP", [&] { pair = hetero::build_pair(inst, *st, &why); });
        if (!pair) {
            tear_down_icd(&st->bring);
            return fallback("chaos_unmappable", why.empty() ? std::string("the pair could not be built") : why);
        }
        st->pair = std::move(pair);
        if (st->fail_policy != sync::FailPolicy::Degrade) {
            static std::atomic<bool> once{false};
            if (!once.exchange(true)) WDB_LOG_WARN("MIRROR_CHAOS_FAIL_POLICY requested=%s used=degrade", sync::to_string(st->fail_policy));
            st->fail_policy = sync::FailPolicy::Degrade;
        }
    }

    // Ruling 61 (sparse.h): sparse resources are shown and mirrored when WDB_SPARSE=mirror (the default) and A and B report the same
    // sparse features, properties and per-format sparse properties; otherwise they stay hidden as before (D8), with the reason logged.
    {
        const std::string v = cfg.get_string("WDB_SPARSE");
        std::optional<sparse::Knob> k = sparse::parse_knob(v);
        if (!k) {
            WDB_LOG_WARN("mirror: WDB_SPARSE='%s' is not mirror|hide; using mirror", v.c_str());
            k = sparse::Knob::Mirror;
        }
        st->sparse_knob = static_cast<uint8_t>(*k);
        st->sparse_test_skip_b = cfg.get_bool("WDB_TEST_SPARSE_B_SKIP", false);
        sparse::Decision dec;
        guard_void("MIRROR_SPARSE", [&] {
            if (*k == sparse::Knob::Hide) return;
            const sparse::InstanceFns fa{inst.table.GetPhysicalDeviceFeatures, inst.table.GetPhysicalDeviceProperties,
                                         inst.table.GetPhysicalDeviceQueueFamilyProperties, inst.table.GetPhysicalDeviceImageFormatProperties,
                                         inst.table.GetPhysicalDeviceSparseImageFormatProperties};
            if (st->bring.same_physical) {
                sparse::Caps ca;
                VkPhysicalDeviceFeatures f{};
                if (fa.features) fa.features(st->phys_a, &f);
                sparse::features_of(f, ca.features);
                dec = sparse::decide(*k, true, &ca, nullptr);
                return;
            }
            const auto& bt = st->bring.itab;
            auto bfn = [&](auto tab_fn, const char* name) {
                using F = decltype(tab_fn);
                return tab_fn ? tab_fn : reinterpret_cast<F>(icd_get_physdev_proc(st->bring, name));
            };
            const sparse::InstanceFns fb{bfn(bt.GetPhysicalDeviceFeatures, "vkGetPhysicalDeviceFeatures"),
                                         bfn(bt.GetPhysicalDeviceProperties, "vkGetPhysicalDeviceProperties"),
                                         bfn(bt.GetPhysicalDeviceQueueFamilyProperties, "vkGetPhysicalDeviceQueueFamilyProperties"),
                                         bfn(bt.GetPhysicalDeviceImageFormatProperties, "vkGetPhysicalDeviceImageFormatProperties"),
                                         bfn(bt.GetPhysicalDeviceSparseImageFormatProperties, "vkGetPhysicalDeviceSparseImageFormatProperties")};
            const sparse::Caps ca = sparse::collect(fa, st->phys_a);
            if (!fb.features || !fb.properties || !fb.families || !fb.image_format || !fb.sparse_format) {
                dec = sparse::decide(*k, false, &ca, nullptr);
                return;
            }
            const sparse::Caps cb = sparse::collect(fb, st->bring.phys);
            dec = sparse::decide(*k, false, &ca, &cb);
        });
        st->sparse_shown = dec.shown;
        st->sparse_reason = dec.reason;
        st->sparse_detail = dec.detail;
        if (st->pair && dec.shown) st->pair->hide.sparse = false;  // chaos exec: a pair that agrees on sparse shows it too
        // Once per process at INFO (the reason of a hidden sparse included), DEBUG for later instances.
        static std::atomic<bool> once{false};
        wdb::log::write(once.exchange(true) ? wdb::log::Level::Debug : wdb::log::Level::Info,
                        "MIRROR_SPARSE knob=%s shown=%d reason=%s same_physical=%d detail=%s", sparse::to_string(*k), dec.shown ? 1 : 0, dec.reason,
                        st->bring.same_physical ? 1 : 0, dec.detail.empty() ? "-" : dec.detail.c_str());
    }

    // D7: the budget shown to the application (halved while A and B share one GPU's memory unless set).
    st->same_device = st->bring.same_physical;
    st->budget_pct = default_budget_pct(st->same_device);
    if (cfg.is_set("WDB_BUDGET_PCT") && !cfg.get_string("WDB_BUDGET_PCT").empty()) {
        std::optional<int64_t> v = cfg.get_int("WDB_BUDGET_PCT");
        if (v && *v >= 1 && *v <= 100) st->budget_pct = clamp_budget_pct(*v);
        else WDB_LOG_WARN("mirror: WDB_BUDGET_PCT='%s' is not an integer in 1..100; using %u", cfg.get_string("WDB_BUDGET_PCT").c_str(), st->budget_pct);
    }
    st->budget_pct_host = default_budget_pct_host(st->same_device, st->budget_pct);
    if (cfg.is_set("WDB_BUDGET_PCT_HOST") && !cfg.get_string("WDB_BUDGET_PCT_HOST").empty()) {
        std::optional<int64_t> v = cfg.get_int("WDB_BUDGET_PCT_HOST");
        if (v && *v >= 1 && *v <= 100) st->budget_pct_host = clamp_budget_pct(*v);
        else WDB_LOG_WARN("mirror: WDB_BUDGET_PCT_HOST='%s' is not an integer in 1..100; using %u", cfg.get_string("WDB_BUDGET_PCT_HOST").c_str(),
                          st->budget_pct_host);
    }

    if (recon_overlay) {
        t_front_inst = &inst;
        vkuInitInstanceDispatchTable(inst.instance, &st->front, front_gipa);
        t_front_inst = nullptr;
        inst.fwd = &st->front;
    }
    inst.mirror = st.release();
    return VK_SUCCESS;
}

void on_instance_destroying(InstanceData& inst) {
    InstanceState* st = inst.mirror;
    if (!st) return;
    inst.mirror = nullptr;
    inst.fwd = &inst.table;
    tear_down_icd(&st->bring);  // B first
    delete st;
}

PFN_vkVoidFunction get_instance_proc(InstanceData& inst, const char* name) {
    Route r = route_instance_proc(name);
    switch (r.kind) {
        case RouteKind::Mirror: return r.fn;
        case RouteKind::Passthrough: return inst.table.GetInstanceProcAddr ? inst.table.GetInstanceProcAddr(inst.instance, name) : nullptr;
        case RouteKind::Hidden: break;
    }
    return nullptr;
}

// ---- hand-written instance / physical device commands ---------------------------------------------------

VKAPI_ATTR VkResult VKAPI_CALL hw_vkCreateInstance(const VkInstanceCreateInfo* ci, const VkAllocationCallbacks* alloc, VkInstance* out) {
    return layer_create_instance(ci, alloc, out);
}
VKAPI_ATTR void VKAPI_CALL hw_vkDestroyInstance(VkInstance instance, const VkAllocationCallbacks* alloc) { layer_destroy_instance(instance, alloc); }
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL hw_vkGetInstanceProcAddr(VkInstance instance, const char* name) { return layer_get_instance_proc_addr(instance, name); }
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL hw_vkGetDeviceProcAddr(VkDevice device, const char* name) { return layer_get_device_proc_addr(device, name); }

VKAPI_ATTR VkResult VKAPI_CALL hw_vkEnumeratePhysicalDevices(VkInstance instance, uint32_t* count, VkPhysicalDevice* out) {
    InstanceData* id = inst_of(instance);
    if (!id || !id->mirror || !count) return VK_ERROR_INITIALIZATION_FAILED;
    return two_call(std::vector<VkPhysicalDevice>{id->mirror->phys_a}, count, out);  // D4: GPU A only
}

namespace {
VkResult enumerate_groups(VkInstance instance, uint32_t* count, VkPhysicalDeviceGroupProperties* out) {
    InstanceData* id = inst_of(instance);
    if (!id || !id->mirror || !count) return VK_ERROR_INITIALIZATION_FAILED;
    if (!out) {
        *count = 1;
        return VK_SUCCESS;
    }
    if (*count == 0) return VK_INCOMPLETE;
    out[0].physicalDeviceCount = 1;  // one group of one device: device groups are hidden
    out[0].physicalDevices[0] = id->mirror->phys_a;
    for (uint32_t i = 1; i < VK_MAX_DEVICE_GROUP_SIZE; ++i) out[0].physicalDevices[i] = VK_NULL_HANDLE;
    out[0].subsetAllocation = VK_FALSE;
    *count = 1;
    return VK_SUCCESS;
}
}  // namespace

VKAPI_ATTR VkResult VKAPI_CALL hw_vkEnumeratePhysicalDeviceGroups(VkInstance i, uint32_t* c, VkPhysicalDeviceGroupProperties* o) { return enumerate_groups(i, c, o); }
VKAPI_ATTR VkResult VKAPI_CALL hw_vkEnumeratePhysicalDeviceGroupsKHR(VkInstance i, uint32_t* c, VkPhysicalDeviceGroupProperties* o) { return enumerate_groups(i, c, o); }

VKAPI_ATTR VkResult VKAPI_CALL hw_vkEnumerateDeviceExtensionProperties(VkPhysicalDevice pd, const char* layer_name, uint32_t* count, VkExtensionProperties* out) {
    return guard_ret<VkResult>("vkEnumerateDeviceExtensionProperties", VK_ERROR_OUT_OF_HOST_MEMORY, [&]() -> VkResult {
        InstanceData* id = inst_of_phys(pd);
        if (!id || !id->table.EnumerateDeviceExtensionProperties || !count) return VK_ERROR_INITIALIZATION_FAILED;
        if (layer_name) return id->table.EnumerateDeviceExtensionProperties(pd, layer_name, count, out);
        uint32_t n = 0;
        VkResult r = id->table.EnumerateDeviceExtensionProperties(pd, nullptr, &n, nullptr);
        if (r != VK_SUCCESS) return r;
        std::vector<VkExtensionProperties> all(n);
        r = id->table.EnumerateDeviceExtensionProperties(pd, nullptr, &n, all.data());
        if (r < 0) return r;
        all.resize(n);
        std::vector<VkExtensionProperties> kept;
        kept.reserve(all.size());
        for (const VkExtensionProperties& e : all)
            if (ext_visible_to_app(e.extensionName)) kept.push_back(e);
        if (id->mirror && id->mirror->pair) hetero::shown_extensions(*id->mirror->pair, &kept);  // chaos exec: the intersection (H3)
        return two_call(kept, count, out);
    });
}

namespace {
// Ruling 61: the decision of this instance (InstanceState::sparse_shown).
bool sparse_shown(const InstanceData* id) { return id && id->mirror && id->mirror->sparse_shown; }
void features1(VkPhysicalDevice pd, VkPhysicalDeviceFeatures* f) {
    InstanceData* id = inst_of_phys(pd);
    if (!id || !id->table.GetPhysicalDeviceFeatures) return;
    id->table.GetPhysicalDeviceFeatures(pd, f);
    if (!sparse_shown(id)) clear_sparse_features(f, nullptr);  // ruling 61
    if (id->mirror && id->mirror->pair) guard_void("vkGetPhysicalDeviceFeatures", [&] { hetero::and_features1(*id->mirror->pair, f); });  // H3
}
void features2(VkPhysicalDevice pd, VkPhysicalDeviceFeatures2* f, PFN_vkGetPhysicalDeviceFeatures2 VkuInstanceDispatchTable::*fn) {
    InstanceData* id = inst_of_phys(pd);
    if (!id || !(id->table.*fn)) return;
    (id->table.*fn)(pd, f);
    guard_void("vkGetPhysicalDeviceFeatures2", [&] {
        // The device's own extension list, so a struct shared by a hidden and a visible alias is kept only when the device
        // really offers the visible one (filter_feature_chain).
        std::vector<VkExtensionProperties> all;
        uint32_t n = 0;
        if (id->table.EnumerateDeviceExtensionProperties &&
            id->table.EnumerateDeviceExtensionProperties(pd, nullptr, &n, nullptr) == VK_SUCCESS && n) {
            all.resize(n);
            if (id->table.EnumerateDeviceExtensionProperties(pd, nullptr, &n, all.data()) < 0) n = 0;
            all.resize(n);
        }
        const std::vector<std::string> exposed = ext_names(all.data(), all.size());
        const hetero::HeteroPair* pair = id->mirror ? id->mirror->pair.get() : nullptr;
        if (pair) {
            // chaos exec (H3): the pair's hide set and the shown names, then AND with B member by member
            filter_features2(pair->hide, f, nullptr, &pair->shown);
            clear_core_hidden_features(f);
            hetero::and_features2(*pair, f);
            return;
        }
        filter_features2(sparse_shown(id) ? mirror_hide_set_sparse_shown() : mirror_hide_set(), f, nullptr, all.empty() ? nullptr : &exposed);
        clear_core_hidden_features(f);
    });
}
void properties2(VkPhysicalDevice pd, VkPhysicalDeviceProperties2* p, PFN_vkGetPhysicalDeviceProperties2 VkuInstanceDispatchTable::*fn) {
    InstanceData* id = inst_of_phys(pd);
    if (!id || !(id->table.*fn)) return;
    (id->table.*fn)(pd, p);
    if (id->mirror && id->mirror->pair) guard_void("vkGetPhysicalDeviceProperties2", [&] { hetero::merge_properties2(*id->mirror->pair, p); });  // H3
}
const hetero::HeteroPair* pair_of(InstanceData* id) { return id && id->mirror ? id->mirror->pair.get() : nullptr; }
void memprops1(VkPhysicalDevice pd, VkPhysicalDeviceMemoryProperties* m) {
    InstanceData* id = inst_of_phys(pd);
    if (!id || !id->table.GetPhysicalDeviceMemoryProperties) return;
    id->table.GetPhysicalDeviceMemoryProperties(pd, m);
    adjust_memory_properties(*id, m, nullptr);
}
void memprops2(VkPhysicalDevice pd, VkPhysicalDeviceMemoryProperties2* m, PFN_vkGetPhysicalDeviceMemoryProperties2 VkuInstanceDispatchTable::*fn) {
    InstanceData* id = inst_of_phys(pd);
    if (!id || !(id->table.*fn)) return;
    (id->table.*fn)(pd, m);
    adjust_memory_properties(*id, &m->memoryProperties, find_budget(m->pNext));
}
}  // namespace

VKAPI_ATTR void VKAPI_CALL hw_vkGetPhysicalDeviceFeatures(VkPhysicalDevice pd, VkPhysicalDeviceFeatures* f) { features1(pd, f); }
VKAPI_ATTR void VKAPI_CALL hw_vkGetPhysicalDeviceFeatures2(VkPhysicalDevice pd, VkPhysicalDeviceFeatures2* f) { features2(pd, f, &VkuInstanceDispatchTable::GetPhysicalDeviceFeatures2); }
VKAPI_ATTR void VKAPI_CALL hw_vkGetPhysicalDeviceFeatures2KHR(VkPhysicalDevice pd, VkPhysicalDeviceFeatures2* f) { features2(pd, f, &VkuInstanceDispatchTable::GetPhysicalDeviceFeatures2KHR); }
VKAPI_ATTR void VKAPI_CALL hw_vkGetPhysicalDeviceProperties2(VkPhysicalDevice pd, VkPhysicalDeviceProperties2* p) { properties2(pd, p, &VkuInstanceDispatchTable::GetPhysicalDeviceProperties2); }
VKAPI_ATTR void VKAPI_CALL hw_vkGetPhysicalDeviceProperties2KHR(VkPhysicalDevice pd, VkPhysicalDeviceProperties2* p) { properties2(pd, p, &VkuInstanceDispatchTable::GetPhysicalDeviceProperties2KHR); }
VKAPI_ATTR void VKAPI_CALL hw_vkGetPhysicalDeviceMemoryProperties(VkPhysicalDevice pd, VkPhysicalDeviceMemoryProperties* m) { memprops1(pd, m); }
VKAPI_ATTR void VKAPI_CALL hw_vkGetPhysicalDeviceMemoryProperties2(VkPhysicalDevice pd, VkPhysicalDeviceMemoryProperties2* m) { memprops2(pd, m, &VkuInstanceDispatchTable::GetPhysicalDeviceMemoryProperties2); }
VKAPI_ATTR void VKAPI_CALL hw_vkGetPhysicalDeviceMemoryProperties2KHR(VkPhysicalDevice pd, VkPhysicalDeviceMemoryProperties2* m) { memprops2(pd, m, &VkuInstanceDispatchTable::GetPhysicalDeviceMemoryProperties2KHR); }

// Chaos exec (H3, docs/CHAOS_EXEC.md 3.3.3-3.3.4): properties, format and image format properties are the pair's merge. Without a pair
// every one of these is A's answer, unchanged.
VKAPI_ATTR void VKAPI_CALL hw_vkGetPhysicalDeviceProperties(VkPhysicalDevice pd, VkPhysicalDeviceProperties* p) {
    InstanceData* id = inst_of_phys(pd);
    if (!id || !id->table.GetPhysicalDeviceProperties) return;
    id->table.GetPhysicalDeviceProperties(pd, p);
    if (const hetero::HeteroPair* pair = pair_of(id)) guard_void("vkGetPhysicalDeviceProperties", [&] { hetero::merge_properties1(*pair, p); });
}
VKAPI_ATTR void VKAPI_CALL hw_vkGetPhysicalDeviceFormatProperties(VkPhysicalDevice pd, VkFormat f, VkFormatProperties* p) {
    InstanceData* id = inst_of_phys(pd);
    if (!id || !id->table.GetPhysicalDeviceFormatProperties) return;
    id->table.GetPhysicalDeviceFormatProperties(pd, f, p);
    if (const hetero::HeteroPair* pair = pair_of(id)) guard_void("vkGetPhysicalDeviceFormatProperties", [&] { hetero::merge_format_properties(*pair, f, p); });
}
namespace {
void format2(VkPhysicalDevice pd, VkFormat f, VkFormatProperties2* p, PFN_vkGetPhysicalDeviceFormatProperties2 VkuInstanceDispatchTable::*fn) {
    InstanceData* id = inst_of_phys(pd);
    if (!id || !(id->table.*fn)) return;
    (id->table.*fn)(pd, f, p);
    if (const hetero::HeteroPair* pair = pair_of(id)) guard_void("vkGetPhysicalDeviceFormatProperties2", [&] { hetero::merge_format_properties2(*pair, f, p); });
}
VkResult image_format2(VkPhysicalDevice pd, const VkPhysicalDeviceImageFormatInfo2* i, VkImageFormatProperties2* p,
                       PFN_vkGetPhysicalDeviceImageFormatProperties2 VkuInstanceDispatchTable::*fn) {
    InstanceData* id = inst_of_phys(pd);
    if (!id || !(id->table.*fn)) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = (id->table.*fn)(pd, i, p);
    if (const hetero::HeteroPair* pair = pair_of(id))
        r = guard_ret<VkResult>("vkGetPhysicalDeviceImageFormatProperties2", r, [&] { return hetero::merge_image_format_properties2(*pair, r, i, p); });
    return r;
}
}  // namespace
VKAPI_ATTR void VKAPI_CALL hw_vkGetPhysicalDeviceFormatProperties2(VkPhysicalDevice pd, VkFormat f, VkFormatProperties2* p) {
    format2(pd, f, p, &VkuInstanceDispatchTable::GetPhysicalDeviceFormatProperties2);
}
VKAPI_ATTR void VKAPI_CALL hw_vkGetPhysicalDeviceFormatProperties2KHR(VkPhysicalDevice pd, VkFormat f, VkFormatProperties2* p) {
    format2(pd, f, p, &VkuInstanceDispatchTable::GetPhysicalDeviceFormatProperties2KHR);
}
VKAPI_ATTR VkResult VKAPI_CALL hw_vkGetPhysicalDeviceImageFormatProperties(VkPhysicalDevice pd, VkFormat f, VkImageType t, VkImageTiling tl, VkImageUsageFlags u,
                                                                           VkImageCreateFlags fl, VkImageFormatProperties* p) {
    InstanceData* id = inst_of_phys(pd);
    if (!id || !id->table.GetPhysicalDeviceImageFormatProperties) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = id->table.GetPhysicalDeviceImageFormatProperties(pd, f, t, tl, u, fl, p);
    if (const hetero::HeteroPair* pair = pair_of(id))
        r = guard_ret<VkResult>("vkGetPhysicalDeviceImageFormatProperties", r, [&] { return hetero::merge_image_format_properties(*pair, r, f, t, tl, u, fl, p); });
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL hw_vkGetPhysicalDeviceImageFormatProperties2(VkPhysicalDevice pd, const VkPhysicalDeviceImageFormatInfo2* i, VkImageFormatProperties2* p) {
    return image_format2(pd, i, p, &VkuInstanceDispatchTable::GetPhysicalDeviceImageFormatProperties2);
}
VKAPI_ATTR VkResult VKAPI_CALL hw_vkGetPhysicalDeviceImageFormatProperties2KHR(VkPhysicalDevice pd, const VkPhysicalDeviceImageFormatInfo2* i, VkImageFormatProperties2* p) {
    return image_format2(pd, i, p, &VkuInstanceDispatchTable::GetPhysicalDeviceImageFormatProperties2KHR);
}

// Ruling 61: A's answer when sparse is shown (A and B agree on every format, compared at instance creation: MIRROR_SPARSE); none while it
// is hidden (D8, WDB_SPARSE=hide or a pair that differs).
VKAPI_ATTR void VKAPI_CALL hw_vkGetPhysicalDeviceSparseImageFormatProperties(VkPhysicalDevice pd, VkFormat f, VkImageType t, VkSampleCountFlagBits s, VkImageUsageFlags u, VkImageTiling tl, uint32_t* count, VkSparseImageFormatProperties* p) {
    InstanceData* id = inst_of_phys(pd);
    if (!sparse_shown(id) || !id->table.GetPhysicalDeviceSparseImageFormatProperties) {
        if (count) *count = 0;
        return;
    }
    id->table.GetPhysicalDeviceSparseImageFormatProperties(pd, f, t, s, u, tl, count, p);
}
namespace {
void sparse_format2(VkPhysicalDevice pd, const VkPhysicalDeviceSparseImageFormatInfo2* i, uint32_t* count, VkSparseImageFormatProperties2* p,
                    PFN_vkGetPhysicalDeviceSparseImageFormatProperties2 VkuInstanceDispatchTable::*fn) {
    InstanceData* id = inst_of_phys(pd);
    if (!sparse_shown(id) || !(id->table.*fn)) {
        if (count) *count = 0;
        return;
    }
    (id->table.*fn)(pd, i, count, p);
}
}  // namespace
VKAPI_ATTR void VKAPI_CALL hw_vkGetPhysicalDeviceSparseImageFormatProperties2(VkPhysicalDevice pd, const VkPhysicalDeviceSparseImageFormatInfo2* i, uint32_t* count, VkSparseImageFormatProperties2* p) {
    sparse_format2(pd, i, count, p, &VkuInstanceDispatchTable::GetPhysicalDeviceSparseImageFormatProperties2);
}
VKAPI_ATTR void VKAPI_CALL hw_vkGetPhysicalDeviceSparseImageFormatProperties2KHR(VkPhysicalDevice pd, const VkPhysicalDeviceSparseImageFormatInfo2* i, uint32_t* count, VkSparseImageFormatProperties2* p) {
    sparse_format2(pd, i, count, p, &VkuInstanceDispatchTable::GetPhysicalDeviceSparseImageFormatProperties2KHR);
}

}  // namespace wdb::mirror
