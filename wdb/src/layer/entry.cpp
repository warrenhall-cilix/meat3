// WDB implicit Vulkan layer: minimal pass-through stub (WP0).
//
// Negotiates loader/layer interface v2, intercepts instance/device creation and
// destruction to build per-instance and per-device dispatch tables keyed by
// dispatch key, and forwards everything else down the chain.
// Log and config are initialised once, at the first vkCreateInstance. If the process
// filter (WDB_PROCESS) rejects the process, wdb::active() is false and the layer stays a
// pure pass-through. When WDB_MODE=recon (the default) the recon intercepts (recon.cpp) are
// returned from GIPA/GDPA for the functions they hook, but only where the next layer exposes the
// function, so extension availability is unchanged.

#include <vulkan/vulkan.h>
#include <vulkan/vk_layer.h>
#include <vulkan/utility/vk_dispatch_table.h>

#include <atomic>
#include <cstring>
#include <algorithm>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>

#include "common/config.h"
#include "common/log.h"
#include "common/pci.h"
#include "common/process_filter.h"
#include "common/sigdefer.h"
#include "layer/dispatch.h"
#include "layer/guard.h"
#include "layer/hud/hud.h"
#include "layer/live.h"
#include "layer/mirror/dep.h"
#include "layer/mirror/mirror.h"
#include "layer/mirror/vsync.h"
#include "layer/mode.h"
#include "layer/pair/pair.h"
#include "layer/pair/pair_tw_export.h"
#include "layer/pair/pair_tw_mv.h"
#include "layer/recon.h"
#include "layer/umutex.h"

#define WDB_EXPORT extern "C" __attribute__((visibility("default")))

namespace wdb {
namespace {
std::once_flag g_init_once;
bool g_active = false;
const Config* g_cfg = nullptr;  // heap copy kept for per-instance knobs; leaked like the registry
}  // namespace

// True when the layer should do more than pass calls through (process filter accepted).
// Valid after the first vkCreateInstance; false before.
bool active() { return g_active; }
}  // namespace wdb

namespace {

// WDB_LOG_MAX_MB in bytes (0 = unlimited); a malformed value is reported through `problem` and replaced by the default.
uint64_t log_max_bytes(const wdb::Config& cfg, std::string* problem) {
    if (!cfg.is_set("WDB_LOG_MAX_MB") || cfg.get_string("WDB_LOG_MAX_MB").empty()) return wdb::log::kDefaultMaxMb << 20;
    std::optional<int64_t> mb = cfg.get_int("WDB_LOG_MAX_MB");
    if (!mb || *mb < 0) {
        *problem = "WDB_LOG_MAX_MB='" + cfg.get_string("WDB_LOG_MAX_MB") + "' is not a non-negative integer; using the default";
        return wdb::log::kDefaultMaxMb << 20;
    }
    constexpr int64_t kCapMb = 1 << 20;  // 1 TiB: far beyond anything sensible, keeps the shift from overflowing
    return static_cast<uint64_t>(std::min(*mb, kCapMb)) << 20;
}

void init_once() {
    std::call_once(wdb::g_init_once, [] {
        wdb::prime_unwinder();  // before any thread can be ended by a forced unwind inside the layer (guard.h)
        // An exception here must neither escape into vkCreateInstance nor leave the layer half-initialised.
        try {
            // Config first (it only collects warnings), then the process filter (pure, so the log can be named after
            // the match), then the log, then report everything.
            wdb::Config cfg = wdb::Config::from_process();
            wdb::FilterDecision d = wdb::evaluate_filter_self(cfg.get_list("WDB_PROCESS"));
            wdb::log::Options lo;
            lo.path = cfg.get_string("WDB_LOG");
            lo.dir = cfg.get_string("WDB_LOG_DIR");
            lo.level = cfg.get_string("WDB_LOG_LEVEL");
            if (d.active) lo.process_token = d.matched;
            std::string problem;
            lo.max_bytes = log_max_bytes(cfg, &problem);
            wdb::log::init(lo);
            if (!problem.empty()) WDB_LOG_WARN("config: %s", problem.c_str());
            cfg.log_summary();
            wdb::g_cfg = new wdb::Config(cfg);
            // WDB_MODE=off (meat3's OFF switch, docs/MEAT3.md): loaded, but a pass-through exactly as an inactive process
            // filter: no device B, no recon, no threads, no HUD. Decided here, at the first vkCreateInstance.
            const std::optional<wdb::Mode> pm = wdb::parse_mode(cfg.get_string("WDB_MODE"));
            const bool mode_off = pm && *pm == wdb::Mode::Off;
            wdb::g_active = d.active && !mode_off;
            if (wdb::g_active) {
                const std::string ds = cfg.get_string("WDB_TEST_DEFER_SIGNAL");
                if (!ds.empty() && ds != "on" && ds != "off") WDB_LOG_WARN("config: WDB_TEST_DEFER_SIGNAL='%s' is not on|off; using on", ds.c_str());
                wdb::sig::set_enabled(ds != "off");
                wdb::sig::check("init");
            }
            if (d.active && mode_off) {
                WDB_LOG_INFO("WDB_OFF mode=off: the layer passes everything through (WDB_PROCESS matched='%s')", d.matched.c_str());
            } else if (d.active) {
                WDB_LOG_INFO("process filter: ACTIVE (WDB_PROCESS='%s', matched='%s')",
                             cfg.get_string("WDB_PROCESS").c_str(), d.matched.c_str());
                wdb::log_gpus(wdb::enumerate_gpus());
                wdb::recon::init(cfg);
                wdb::hud::init(cfg);  // WDB_HUD off (the default): nothing at all (invariant H1)
                if (pm && (*pm == wdb::Mode::Mirror || *pm == wdb::Mode::Afr)) wdb::live::init(cfg);  // WDB_LIVE (LIVE_INIT)
            } else {
                WDB_LOG_INFO("process filter: INACTIVE, pass-through (WDB_PROCESS='%s')",
                             cfg.get_string("WDB_PROCESS").c_str());
            }
        }
        WDB_RETHROW_FORCED_UNWIND
        catch (...) {
            wdb::g_active = false;  // pass-through
            wdb::log_caught("init", "exception during layer initialisation; layer is a pass-through");
        }
    });
}

}  // namespace

namespace wdb {
namespace {

// Heap-allocated and deliberately leaked, like recon's g(): the loader (and the application's own
// static destructors) may call into the layer after this library's static destructors have run.
struct Registry {
    wdb::UMutex mu;
    std::unordered_map<void*, std::unique_ptr<InstanceData>> instances;  // instance + physical devices
    std::unordered_map<void*, std::unique_ptr<DeviceData>> devices;      // device + queues + command buffers (owner)
};
Registry& reg() {
    static Registry* r = new Registry;
    return *r;
}
std::atomic<uint32_t> g_next_device_index{0};

// Lock-free lookup for the first few devices: find_device runs on every intercepted vkCmd*.
// A slot is claimed with a sentinel, then published data-first, key-second (release); retired key-first.
constexpr size_t kFastSlots = 16;
struct FastSlot {
    std::atomic<void*> key{nullptr};
    std::atomic<DeviceData*> data{nullptr};
};
FastSlot g_fast[kFastSlots];
char g_claimed;  // sentinel address, never equal to a dispatch key

}  // namespace

InstanceData* find_instance(void* key) {
    Registry& r = reg();
    std::lock_guard<wdb::UMutex> lock(r.mu);
    auto it = r.instances.find(key);
    return it == r.instances.end() ? nullptr : it->second.get();
}

DeviceData* find_device(void* key) {
    for (FastSlot& s : g_fast) {
        if (s.key.load(std::memory_order_acquire) == key) return s.data.load(std::memory_order_acquire);
    }
    Registry& r = reg();
    std::lock_guard<wdb::UMutex> lock(r.mu);
    auto it = r.devices.find(key);
    return it == r.devices.end() ? nullptr : it->second.get();
}

uint32_t next_device_index() { return g_next_device_index.fetch_add(1); }

namespace {
void register_instance(void* key, std::unique_ptr<InstanceData> d) {
    Registry& r = reg();
    std::lock_guard<wdb::UMutex> lock(r.mu);
    r.instances[key] = std::move(d);
}

void unregister_instance(void* key) {
    Registry& r = reg();
    std::lock_guard<wdb::UMutex> lock(r.mu);
    r.instances.erase(key);
}

void register_device(void* key, std::unique_ptr<DeviceData> d) {
    DeviceData* raw = d.get();
    {
        Registry& r = reg();
        std::lock_guard<wdb::UMutex> lock(r.mu);
        r.devices[key] = std::move(d);
    }
    for (FastSlot& s : g_fast) {
        void* expected = nullptr;
        if (s.key.compare_exchange_strong(expected, &g_claimed, std::memory_order_acq_rel)) {
            s.data.store(raw, std::memory_order_release);
            s.key.store(key, std::memory_order_release);
            return;
        }
    }
}

void unregister_device(void* key) {
    for (FastSlot& s : g_fast) {
        if (s.key.load(std::memory_order_acquire) == key) {
            s.key.store(nullptr, std::memory_order_release);
            break;
        }
    }
    Registry& r = reg();
    std::lock_guard<wdb::UMutex> lock(r.mu);
    r.devices.erase(key);
}
}  // namespace
}  // namespace wdb

namespace {

using wdb::dispatch_key;
using wdb::DeviceData;
using wdb::find_device;
using wdb::find_instance;
using wdb::InstanceData;

VkLayerInstanceCreateInfo* find_instance_link(const VkInstanceCreateInfo* info) {
    auto* p = static_cast<VkLayerInstanceCreateInfo*>(const_cast<void*>(info->pNext));
    while (p && !(p->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO && p->function == VK_LAYER_LINK_INFO)) {
        p = static_cast<VkLayerInstanceCreateInfo*>(const_cast<void*>(p->pNext));
    }
    return p;
}

VkLayerDeviceCreateInfo* find_device_link(const VkDeviceCreateInfo* info) {
    auto* p = static_cast<VkLayerDeviceCreateInfo*>(const_cast<void*>(info->pNext));
    while (p && !(p->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO && p->function == VK_LAYER_LINK_INFO)) {
        p = static_cast<VkLayerDeviceCreateInfo*>(const_cast<void*>(p->pNext));
    }
    return p;
}

// The loader's VK_LOADER_DATA_CALLBACK (pfnSetDeviceLoaderData), or null.
PFN_vkSetDeviceLoaderData find_set_loader_data(const VkDeviceCreateInfo* info) {
    for (auto* p = static_cast<const VkLayerDeviceCreateInfo*>(info->pNext); p; p = static_cast<const VkLayerDeviceCreateInfo*>(p->pNext)) {
        if (p->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO && p->function == VK_LOADER_DATA_CALLBACK) return p->u.pfnSetDeviceLoaderData;
    }
    return nullptr;
}

VKAPI_ATTR VkResult VKAPI_CALL wdb_CreateInstance(const VkInstanceCreateInfo* pCreateInfo,
                                                  const VkAllocationCallbacks* pAllocator, VkInstance* pInstance) {
    init_once();
    VkLayerInstanceCreateInfo* link = find_instance_link(pCreateInfo);
    if (!link || !link->u.pLayerInfo) return VK_ERROR_INITIALIZATION_FAILED;

    PFN_vkGetInstanceProcAddr next_gipa = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    auto next_create = reinterpret_cast<PFN_vkCreateInstance>(next_gipa(VK_NULL_HANDLE, "vkCreateInstance"));
    if (!next_create) return VK_ERROR_INITIALIZATION_FAILED;

    // Advance the chain for the next layer.
    link->u.pLayerInfo = link->u.pLayerInfo->pNext;

    // Mirror mode may add an instance extension A's identity queries need (apiVersion < 1.1); the application's own create info
    // stays what recon sees.
    wdb::mirror::InstanceCreate icreate;
    const VkInstanceCreateInfo* create_info = pCreateInfo;
    // WDB_AFR_BACKEND (ruling 75 Q2): devices (the default) is the two-device mode exactly as before; pair never brings device B up;
    // auto decides once the instance exists (a physical device listing VK_WDB_pair), so it prepares as the two-device mode does.
    wdb::pair::Backend backend = wdb::pair::Backend::Devices;
    if (wdb::active() && wdb::g_cfg) {
        std::optional<wdb::Mode> pm = wdb::parse_mode(wdb::g_cfg->get_string("WDB_MODE"));
        if (pm && *pm == wdb::Mode::Afr) wdb::guarded("pair::backend_of", [&] { backend = wdb::pair::backend_of(*wdb::g_cfg); });
        if (pm && (*pm == wdb::Mode::Mirror || *pm == wdb::Mode::Afr) && backend != wdb::pair::Backend::Pair)  // afr is the mirror bring-up plus AFR state
            wdb::guarded("mirror::prepare_instance_create", [&] { create_info = wdb::mirror::prepare_instance_create(pCreateInfo, icreate); });
    }

    // The layers below advance the same link structure as they pass the call on: a retry starts from this layer's next one.
    VkLayerInstanceLink* const next_link = link->u.pLayerInfo;
    VkResult res = next_create(create_info, pAllocator, pInstance);
    if (res == VK_ERROR_EXTENSION_NOT_PRESENT && create_info != pCreateInfo) {
        // The internal VK_KHR_get_physical_device_properties2 is not offered: the application's own create info, as it asked.
        link->u.pLayerInfo = next_link;
        create_info = pCreateInfo;
        res = next_create(create_info, pAllocator, pInstance);
    }
    if (res != VK_SUCCESS) return res;
    if (create_info != pCreateInfo) wdb::guarded("MIRROR_INSTANCE_EXT", [&] { wdb::mirror::log_instance_ext(pCreateInfo); });

    InstanceData* raw = nullptr;
    bool registered = wdb::guarded("vkCreateInstance", [&] {
        auto data = std::make_unique<InstanceData>();
        data->instance = *pInstance;
        data->next_gipa = next_gipa;
        vkuInitInstanceDispatchTable(*pInstance, &data->table, next_gipa);
        data->fwd = &data->table;
        raw = data.get();
        wdb::register_instance(dispatch_key(*pInstance), std::move(data));
    });
    if (!registered) {
        // Without dispatch data the layer cannot serve this instance: fail the call cleanly rather than crash later.
        if (auto next_destroy = reinterpret_cast<PFN_vkDestroyInstance>(next_gipa(*pInstance, "vkDestroyInstance"))) {
            next_destroy(*pInstance, pAllocator);
        }
        *pInstance = VK_NULL_HANDLE;
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    if (wdb::active()) {
        wdb::guarded("mode", [&] {
            // An unrecognised WDB_MODE is reported by recon::init; it stays Recon here.
            std::optional<wdb::Mode> m = wdb::parse_mode(wdb::g_cfg ? wdb::g_cfg->get_string("WDB_MODE") : "");
            raw->mode = m ? *m : wdb::Mode::Recon;
        });
    }
    bool pair_mode = false;
    bool pair_failed = false;
    if (wdb::active() && raw->mode == wdb::Mode::Afr && backend != wdb::pair::Backend::Devices) {
        // Pair mode (pairmode/PAIR-MODE-DESIGN.md 2.2): decided here, before the mirror would pick a device B.
        pair_failed = !wdb::guarded("pair::on_instance_created", [&] { pair_mode = wdb::pair::on_instance_created(*raw, *wdb::g_cfg, backend); });
        if (pair_failed) {
            // M1R-15: the decision itself failed. Under pair the create info was never prepared for the mirror, and under auto the
            // decision is unknown: neither mode comes up, the instance is a pass-through (no device B, no pair state).
            pair_mode = false;
            wdb::guarded("pair::on_instance_created", [&] {
                WDB_LOG_ERROR("PAIR_BACKEND backend=%s chosen=none reason=exception: the pair decision failed at vkCreateInstance; this instance is a "
                              "pass-through (no device B, no pair mode)",
                              wdb::pair::to_string(backend));
            });
        }
    }
    if (wdb::active() && !pair_mode && !pair_failed && (raw->mode == wdb::Mode::Mirror || raw->mode == wdb::Mode::Afr)) {
        // Mirror (and AFR) mode: bring up device B's private instance. Failure falls back to pass-through (inst.mirror stays null)
        // unless WDB_MIRROR_STRICT=1, which fails the instance.
        VkResult mres = VK_ERROR_INITIALIZATION_FAILED;
        bool ran = wdb::guarded("mirror::on_instance_created", [&] {
            mres = wdb::mirror::on_instance_created(*raw, create_info, *wdb::g_cfg, wdb::recon::enabled());
        });
        if (!ran || mres != VK_SUCCESS) {
            // The loader owns the instance it handed us and tears it down itself when the chain fails (destroying it here
            // too crashes it): only this layer's own state goes.
            wdb::guarded("mirror::on_instance_destroying", [&] { wdb::mirror::on_instance_destroying(*raw); });
            wdb::guarded("vkCreateInstance", [&] { wdb::unregister_instance(dispatch_key(*pInstance)); });
            *pInstance = VK_NULL_HANDLE;
            return ran ? mres : VK_ERROR_INITIALIZATION_FAILED;
        }
    }
    if (wdb::active()) wdb::guarded("recon::on_instance_created", [&] { wdb::recon::on_instance_created(pCreateInfo, *raw); });
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL wdb_DestroyInstance(VkInstance instance, const VkAllocationCallbacks* pAllocator) {
    if (!instance) return;
    void* key = dispatch_key(instance);
    InstanceData* data = find_instance(key);
    if (!data) return;
    PFN_vkDestroyInstance next_destroy = data->table.DestroyInstance;
    if (data->mirror) wdb::guarded("mirror::on_instance_destroying", [&] { wdb::mirror::on_instance_destroying(*data); });  // B's instance first
    if (data->pair) wdb::guarded("pair::on_instance_destroying", [&] { wdb::pair::on_instance_destroying(*data); });
    next_destroy(instance, pAllocator);
    wdb::guarded("vkDestroyInstance", [&] { wdb::unregister_instance(key); });
}

VKAPI_ATTR VkResult VKAPI_CALL wdb_CreateDevice(VkPhysicalDevice physicalDevice, const VkDeviceCreateInfo* pCreateInfo,
                                                const VkAllocationCallbacks* pAllocator, VkDevice* pDevice) {
    if (wdb::active()) wdb::sig::check("device");  // the application may have replaced its SIGQUIT handler since init
    InstanceData* idata = find_instance(dispatch_key(physicalDevice));
    VkLayerDeviceCreateInfo* link = find_device_link(pCreateInfo);
    if (!idata || !link || !link->u.pLayerInfo) return VK_ERROR_INITIALIZATION_FAILED;

    PFN_vkGetInstanceProcAddr next_gipa = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    PFN_vkGetDeviceProcAddr next_gdpa = link->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    const PFN_vkSetDeviceLoaderData set_loader_data = find_set_loader_data(pCreateInfo);
    auto next_create = reinterpret_cast<PFN_vkCreateDevice>(next_gipa(idata->instance, "vkCreateDevice"));
    if (!next_create) return VK_ERROR_INITIALIZATION_FAILED;

    // Advance the chain for the next layer.
    link->u.pLayerInfo = link->u.pLayerInfo->pNext;

    // Recon logs the request and strips extensions named by WDB_HIDE (pass-through otherwise).
    wdb::recon::CreateDeviceEdit edit;
    const VkDeviceCreateInfo* create_info = pCreateInfo;  // plain forwarding if the recon bookkeeping throws
    if (wdb::active()) {
        wdb::guarded("recon::prepare_create_device", [&] {
            create_info = wdb::recon::prepare_create_device(*idata, physicalDevice, pCreateInfo, edit);
        });
    }

    // Mirror mode: filter the (possibly recon-edited) create info and add the internal requirements; A gets dc.a_info.
    wdb::mirror::DeviceCreate dc;
    if (idata->mirror) {
        VkResult pr = VK_ERROR_INITIALIZATION_FAILED;
        bool ran = wdb::guarded("mirror::prepare_device_create", [&] { pr = wdb::mirror::prepare_device_create(*idata, physicalDevice, create_info, dc); });
        if (!ran || pr != VK_SUCCESS) return ran ? pr : VK_ERROR_INITIALIZATION_FAILED;
        create_info = &dc.a_info;
    }

    // WDB_TW_EXPORT=1 (async timewarp prototype): the external-memory extensions the exported buffers need
    VkDeviceCreateInfo tw_info{};
    std::vector<const char*> tw_exts;
    if (wdb::pair::tw::enabled()) wdb::guarded("tw::prepare_device_create", [&] { create_info = wdb::pair::tw::prepare_device_create(create_info, tw_info, tw_exts); });

    VkResult res = next_create(physicalDevice, create_info, pAllocator, pDevice);
    if (res != VK_SUCCESS) {
        if (wdb::active()) wdb::guarded("recon::on_device_create_failed", [&] { wdb::recon::on_device_create_failed(res); });
        return res;
    }

    DeviceData* raw = nullptr;
    bool registered = wdb::guarded("vkCreateDevice", [&] {
        auto data = std::make_unique<DeviceData>();
        data->device = *pDevice;
        data->phys = physicalDevice;
        data->instance = idata->instance;
        data->next_gdpa = next_gdpa;
        data->set_loader_data = set_loader_data;
        data->index = wdb::next_device_index();
        vkuInitDeviceDispatchTable(*pDevice, &data->table, next_gdpa);
        data->fwd = &data->table;
        raw = data.get();
        wdb::register_device(dispatch_key(*pDevice), std::move(data));
    });
    if (!registered) {
        if (auto next_destroy = reinterpret_cast<PFN_vkDestroyDevice>(next_gdpa(*pDevice, "vkDestroyDevice"))) {
            next_destroy(*pDevice, pAllocator);
        }
        *pDevice = VK_NULL_HANDLE;
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    if (idata->mirror) {
        VkResult mres = VK_ERROR_INITIALIZATION_FAILED;
        bool ran = wdb::guarded("mirror::on_device_created", [&] { mres = wdb::mirror::on_device_created(*idata, *raw, dc, wdb::recon::enabled()); });
        if (!ran || mres != VK_SUCCESS) {  // strict: device B could not be created; undo A
            void* key = dispatch_key(*pDevice);
            PFN_vkDestroyDevice next_destroy = raw->table.DestroyDevice;
            VkDevice dev = *pDevice;
            next_destroy(dev, pAllocator);
            wdb::guarded("vkCreateDevice", [&] { wdb::unregister_device(key); });
            *pDevice = VK_NULL_HANDLE;
            return ran ? mres : VK_ERROR_INITIALIZATION_FAILED;
        }
    }
    if (idata->pair) wdb::guarded("pair::on_device_created", [&] { wdb::pair::on_device_created(*idata, *raw, create_info); });
    if (wdb::active()) wdb::guarded("recon::on_device_created", [&] { wdb::recon::on_device_created(*idata, *raw); });
    // The dependency recon runs in mirror and afr mode only (critique item 10): under recon mode one line says so.
    if (wdb::active() && idata->mode == wdb::Mode::Recon && wdb::g_cfg) wdb::mirror::dep::recon_mode_device(raw->index, *wdb::g_cfg);
    // WDB_VSYNC acts where the layer wraps the swapchain (mirror and afr): under recon mode one line says so (ruling 55).
    if (wdb::active() && idata->mode == wdb::Mode::Recon && wdb::g_cfg) wdb::mirror::vsync::recon_mode_note(*wdb::g_cfg);
    if (wdb::active()) wdb::guarded("hud::on_device_created", [&] { wdb::hud::on_device_created(*idata, *raw, create_info); });
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL wdb_DestroyDevice(VkDevice device, const VkAllocationCallbacks* pAllocator) {
    if (!device) return;
    void* key = dispatch_key(device);
    DeviceData* data = find_device(key);
    if (!data) return;
    // AFR's present thread first: a deferred present must not reach the HUD's state after its hook freed it (P1 O8).
    if (data->mirror) wdb::guarded("mirror::before_device_destroy", [&] { wdb::mirror::before_device_destroy(*data); });
    // The HUD next: once it returns, its sampler no longer snapshots this device's recon / mirror state.
    if (wdb::active()) wdb::guarded("hud::on_device_destroying", [&] { wdb::hud::on_device_destroying(*data); });
    if (wdb::active()) wdb::guarded("recon::on_device_destroying", [&] { wdb::recon::on_device_destroying(*data); });
    if (data->mirror) wdb::guarded("mirror::on_device_destroying", [&] { wdb::mirror::on_device_destroying(*data); });  // B first
    if (data->pair) wdb::guarded("pair::on_device_destroying", [&] { wdb::pair::on_device_destroying(*data); });
    if (wdb::pair::tw::enabled()) wdb::guarded("tw::on_device_destroying", [&] { wdb::pair::tw::on_device_destroying(*data); });
    PFN_vkDestroyDevice next_destroy = data->table.DestroyDevice;
    next_destroy(device, pAllocator);
    wdb::guarded("vkDestroyDevice", [&] { wdb::unregister_device(key); });
}

// GIPA/GDPA proper. They are internal (not exported) and every self-reference names them, never
// the exported vkGetInstanceProcAddr/vkGetDeviceProcAddr: references to an exported symbol bind
// through the GOT, so when the application links libvulkan.so.1 directly (vkcube, many native
// games) they resolve to the loader's own trampolines. Handing those to the loader in
// vkNegotiateLoaderLayerInterfaceVersion makes it re-enter its own vkCreateInstance while holding
// loader_lock, a self-deadlock.
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL wdb_GetDeviceProcAddr(VkDevice device, const char* pName);
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL wdb_GetDeviceProcAddrInner(VkDevice device, const char* pName) {
    if (!device || !pName) return nullptr;
    if (!std::strcmp(pName, "vkGetDeviceProcAddr")) return WDB_ENTRY(wdb_GetDeviceProcAddr);
    if (!std::strcmp(pName, "vkDestroyDevice")) return WDB_ENTRY(wdb_DestroyDevice);

    DeviceData* data = find_device(dispatch_key(device));
    if (!data || !data->table.GetDeviceProcAddr) return nullptr;
    if (data->mirror) {
        // Mirror mode (invariant 2): only mirror entry points; never a next-layer pointer for a device-level command.
        PFN_vkVoidFunction f = wdb::mirror::get_device_proc(*data, pName);
        if (f && wdb::recon::enabled()) {
            if (PFN_vkVoidFunction r = wdb::recon::find_device_intercept(pName)) return r;  // recon overlay forwards to the mirror front
        }
        return f;
    }
    if (data->pair) {
        // Pair mode: its intercepts where the next layer exposes the command, the driver's own pointer for everything else. The
        // recon overlay and the HUD are not layered over it in milestone 1 (the HUD's own submits would be untagged: M2).
        PFN_vkVoidFunction f = nullptr;
        wdb::guarded("pair::get_device_proc", [&] { f = wdb::pair::get_device_proc(*data, pName); });
        return f ? f : data->table.GetDeviceProcAddr(device, pName);
    }
    PFN_vkVoidFunction next = data->table.GetDeviceProcAddr(device, pName);
    // Intercept only what the next layer exposes (extension actually enabled). With recon on, its swapchain / present
    // intercepts forward into the HUD through DeviceData::fwd; with recon off the HUD's are returned (WDB_HUD not off).
    if (next && wdb::recon::enabled()) {
        if (PFN_vkVoidFunction f = wdb::recon::find_device_intercept(pName)) return f;
    } else if (next && wdb::hud::draw_configured()) {
        if (PFN_vkVoidFunction f = wdb::hud::find_device_intercept(pName)) return f;
    }
    return next;
}

// WDB_TW_MV=1 (motion-vector tap, pair_tw_mv.cpp): the hooks sit in front of whatever the chain above would have returned (recon's, pair's,
// the next layer's), so they compose with every mode. Off: this is one branch on a cached bool per vkGetDeviceProcAddr, and the application
// gets exactly the pointers it got before; no per-command cost exists.
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL wdb_GetDeviceProcAddr(VkDevice device, const char* pName) {
    PFN_vkVoidFunction f = wdb_GetDeviceProcAddrInner(device, pName);
    if (f && wdb::pair::tw::mv_enabled()) {
        DeviceData* data = find_device(dispatch_key(device));
        if (data) wdb::guarded("tw::mv_wrap_proc", [&] { f = wdb::pair::tw::mv_wrap_proc(*data, pName, f); });
    }
    return f;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL wdb_GetInstanceProcAddr(VkInstance instance, const char* pName) {
    if (!pName) return nullptr;
    if (!std::strcmp(pName, "vkGetInstanceProcAddr")) return WDB_ENTRY(wdb_GetInstanceProcAddr);
    if (!std::strcmp(pName, "vkCreateInstance")) return WDB_ENTRY(wdb_CreateInstance);
    // vkCreateDevice is answered without an instance too: a layer above may look it up as gipa(NULL, "vkCreateDevice") (the
    // low_latency_layer that GE-Proton ships does); a null answer there made that layer fail the game's device creation
    // (VK_ERROR_INITIALIZATION_FAILED, "Failed to choose a D3D12 Adapter", 2026-12-14). wdb_CreateDevice finds its instance
    // from the physical device, so it needs none here.
    if (!std::strcmp(pName, "vkCreateDevice")) return WDB_ENTRY(wdb_CreateDevice);
    if (!instance) return nullptr;

    if (!std::strcmp(pName, "vkDestroyInstance")) return WDB_ENTRY(wdb_DestroyInstance);
    if (!std::strcmp(pName, "vkGetDeviceProcAddr")) return WDB_ENTRY(wdb_GetDeviceProcAddr);
    // Device-level commands requested through the instance must also route to our device hooks.
    if (!std::strcmp(pName, "vkDestroyDevice")) return WDB_ENTRY(wdb_DestroyDevice);

    InstanceData* data = find_instance(dispatch_key(instance));
    if (!data || !data->table.GetInstanceProcAddr) return nullptr;
    if (data->mirror) {
        PFN_vkVoidFunction f = wdb::mirror::get_instance_proc(*data, pName);
        if (f && wdb::recon::enabled()) {
            if (PFN_vkVoidFunction r = wdb::recon::find_instance_intercept(pName)) return r;
            if (PFN_vkVoidFunction r = wdb::recon::find_device_intercept(pName)) return r;
        }
        return f;
    }
    PFN_vkVoidFunction next = data->table.GetInstanceProcAddr(instance, pName);
    if (next && data->pair) {
        if (PFN_vkVoidFunction f = wdb::pair::get_instance_proc(*data, pName)) return f;  // a pair device's extensions and features
    }
    if (next && wdb::recon::enabled()) {
        if (PFN_vkVoidFunction f = wdb::recon::find_instance_intercept(pName)) return f;
        if (PFN_vkVoidFunction f = wdb::recon::find_device_intercept(pName)) return f;  // device commands asked via the instance
    } else if (next && wdb::hud::draw_configured()) {
        if (PFN_vkVoidFunction f = wdb::hud::find_device_intercept(pName)) return f;
    }
    return next;
}

}  // namespace

// Entry points of the layer proper for the hand-written mirror commands (dispatch.h).
namespace wdb {
VkResult layer_create_instance(const VkInstanceCreateInfo* ci, const VkAllocationCallbacks* alloc, VkInstance* out) { return wdb_CreateInstance(ci, alloc, out); }
void layer_destroy_instance(VkInstance instance, const VkAllocationCallbacks* alloc) { wdb_DestroyInstance(instance, alloc); }
VkResult layer_create_device(VkPhysicalDevice pd, const VkDeviceCreateInfo* ci, const VkAllocationCallbacks* alloc, VkDevice* out) { return wdb_CreateDevice(pd, ci, alloc, out); }
void layer_destroy_device(VkDevice device, const VkAllocationCallbacks* alloc) { wdb_DestroyDevice(device, alloc); }
PFN_vkVoidFunction layer_get_instance_proc_addr(VkInstance instance, const char* name) { return wdb_GetInstanceProcAddr(instance, name); }
PFN_vkVoidFunction layer_get_device_proc_addr(VkDevice device, const char* name) { return wdb_GetDeviceProcAddr(device, name); }
}  // namespace wdb

// Exported entry points: thin forwarders, for callers that dlsym the layer directly. They enter the layer through the entry
// trampoline like every pointer the layer hands out (ruling 47; tests/tools/test_entry_trampolines.py).
WDB_EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(VkDevice device, const char* pName) {
    return wdb::sig::Entry<&wdb_GetDeviceProcAddr>::call(device, pName);
}

WDB_EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance instance, const char* pName) {
    return wdb::sig::Entry<&wdb_GetInstanceProcAddr>::call(instance, pName);
}

WDB_EXPORT VKAPI_ATTR VkResult VKAPI_CALL vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface* pVersionStruct) {
    if (!pVersionStruct || pVersionStruct->sType != LAYER_NEGOTIATE_INTERFACE_STRUCT) return VK_ERROR_INITIALIZATION_FAILED;
    if (pVersionStruct->loaderLayerInterfaceVersion < 2) return VK_ERROR_INITIALIZATION_FAILED;
    pVersionStruct->loaderLayerInterfaceVersion = 2;
    pVersionStruct->pfnGetInstanceProcAddr = &wdb::sig::Entry<&wdb_GetInstanceProcAddr>::call;  // ruling 47
    pVersionStruct->pfnGetDeviceProcAddr = &wdb::sig::Entry<&wdb_GetDeviceProcAddr>::call;
    pVersionStruct->pfnGetPhysicalDeviceProcAddr = nullptr;
    return VK_SUCCESS;
}
