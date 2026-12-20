// Stage 0 recon intercepts. See recon.h and docs/RECON_LOG_FORMAT.md.
//
// Rules this file keeps: never write through app memory, tolerate null pointers and VK_NULL_HANDLE,
// forward every call (a missing next-layer entry point yields VK_ERROR_EXTENSION_NOT_PRESENT / a
// dropped void call, never a crash), and keep hot paths (vkQueueSubmit*, vkCmd*) free of heap
// allocation: lines are built in stack buffers, the only locks are short and never held across a
// call into the driver or the logger.

#include "layer/recon.h"

#include <algorithm>
#include <cctype>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <set>
#include <string>
#include <type_traits>
#include <unordered_map>

#include "common/log.h"
#include "common/sigdefer.h"
#include "generated/core_features.h"
#include "generated/enum_strings.h"
#include "generated/ext_table.h"
#include "generated/feature_names.h"
#include "generated/recon_cmds.h"
#include <vulkan/vk_layer.h>

#include "layer/guard.h"
#include "layer/hide.h"
#include "layer/mirror/memory.h"
#include "layer/mirror/vsync.h"
#include "layer/pair/pair_tw_export.h"
#include "layer/state.h"

namespace wdb::recon {
namespace {

using NK = NameTable;
constexpr uint64_t kSecNs = 1'000'000'000ull;
constexpr uint64_t kPacingPeriodNs = 10 * kSecNs;  // PRESENT_TIMING why=periodic

struct Globals {
    bool on = false;
    bool cmds = false;  // WDB_RECON_CMDS=1
    CmdbufMode cmdbuf_mode = CmdbufMode::Interesting;  // WDB_RECON_CMDBUF
    FrameAggregator frames;  // FRAME_CMDBUFS
    FrameWindow window;
    HideSet hide;
    std::vector<std::string> probes;
    uint32_t budget_pct = 0;  // WDB_BUDGET_PCT when explicitly set (recon mode only, not the mirror overlay); 0 = not scaled

    std::atomic<uint64_t> frame{0};  // presents issued so far
    NameTable names;
    SwapchainTracker sc;
    CmdSummaryTable cbs;
    TrackedFilter tracked;     // images worth following (swapchain images, large colour targets)
    TrackedFilter sc_images;   // swapchain images only
    TrackedFilter views;       // image views of tracked images
    ViewImageMap view_map;     // view -> image, lock-free reads (vkCmdBeginRendering)
    uint64_t submit_frames = 1200;  // WDB_RECON_SUBMIT_FRAMES
    MemTotals mem;
    RateLimiter mem_alloc_log{40, kSecNs};
    RateLimiter mem_map_log{40, kSecNs};
    RateLimiter host_sem_log{200, kSecNs};

    DeltaCounters per_thread;  // submits per thread id
    DeltaCounters per_queue;   // submits per queue handle
    std::atomic<uint64_t> submit_seq{0};
    std::atomic<uint64_t> d_submits{0}, d_presents{0}, d_acquires{0}, d_sem_counter{0}, d_sem_wait{0},
        d_sem_signal{0}, d_fence_wait{0}, d_cmdbufs{0};
    PeriodicGate stats_gate, mem_gate, pacing_gate;
    std::atomic<uint64_t> last_stats_ns{0};

    std::mutex mu;  // guards the members below
    struct MemRec {
        uint32_t dev, type;
        uint64_t size;
    };
    std::unordered_map<uint64_t, MemRec> mems;
    std::unordered_map<uint64_t, std::vector<uint64_t>> sc_image_lists;
    std::set<std::string> hide_logged;
    std::set<uint64_t> pd_logged;
    std::set<uint64_t> display_timing_devs;  // VkDevice handles whose application enabled VK_GOOGLE_display_timing
    std::unordered_map<uint64_t, uint64_t> surface_logged;  // SURFACE_* query key -> hash of the last logged result
};

// vkCreateDevice is synchronous: prepare_create_device and on_device_created run on the same thread.
thread_local bool t_pending_display_timing = false;

Globals& g() {
    static Globals* p = new Globals;  // intentionally leaked: late threads must never see it destroyed
    return *p;
}

// ---- small formatting helpers ----
struct Str {
    char s[64] = {};
    const char* c_str() const { return s; }
};

// Enum name without the "VK_<prefix>" part. `prefix` is e.g. "VK_FORMAT_"; unnamed values print as numbers.
Str enum_str(const char* (*fn)(int64_t), int64_t v, const char* prefix) {
    Str o;
    const char* n = fn(v);
    if (!n) {
        std::snprintf(o.s, sizeof o.s, "%lld", static_cast<long long>(v));
        return o;
    }
    size_t pl = std::strlen(prefix);
    if (std::strncmp(n, prefix, pl) == 0) n += pl;
    std::snprintf(o.s, sizeof o.s, "%s", n);
    return o;
}

Str result_str(VkResult r) { return enum_str(gen::enum_name_VkResult, static_cast<int64_t>(r), "VK_"); }

struct FlagStr {
    char s[256] = {};
    const char* c_str() const { return s; }
};

// "A|B|0x40" for a flag word, using generated bit names with "VK_" and "_BIT" removed.
FlagStr flags_str(uint64_t v, const char* (*fn)(int64_t)) {
    FlagStr o;
    if (v == 0) {
        std::snprintf(o.s, sizeof o.s, "0");
        return o;
    }
    size_t pos = 0;
    for (unsigned bit = 0; bit < 64; ++bit) {
        uint64_t m = 1ull << bit;
        if (!(v & m) || pos + 2 >= sizeof o.s) continue;
        const char* n = fn(static_cast<int64_t>(m));
        char tmp[64];
        if (n) {
            if (std::strncmp(n, "VK_", 3) == 0) n += 3;
            std::snprintf(tmp, sizeof tmp, "%s", n);
            size_t l = std::strlen(tmp);
            if (l > 4 && std::strcmp(tmp + l - 4, "_BIT") == 0) tmp[l - 4] = '\0';
        } else {
            std::snprintf(tmp, sizeof tmp, "0x%llx", static_cast<unsigned long long>(m));
        }
        int w = std::snprintf(o.s + pos, sizeof o.s - pos, "%s%s", pos ? "|" : "", tmp);
        if (w > 0) pos = std::min(pos + static_cast<size_t>(w), sizeof o.s - 1);
    }
    return o;
}

Str ver_str(uint32_t v) {
    Str o;
    std::snprintf(o.s, sizeof o.s, "%u.%u.%u", VK_API_VERSION_MAJOR(v), VK_API_VERSION_MINOR(v),
                  VK_API_VERSION_PATCH(v));
    return o;
}

template <size_t N>
void add_clean(LineBuf<N>& b, const char* key, const char* in, size_t max = 120) {
    char tmp[160];
    size_t n = 0;
    if (in) {
        for (; in[n] && n < max && n < sizeof tmp - 1; ++n) {
            unsigned char c = static_cast<unsigned char>(in[n]);
            tmp[n] = (c < 0x20 || c == '"' || c == 0x7f) ? '_' : static_cast<char>(c);
        }
    }
    tmp[n] = '\0';
    if (in) b.add(" %s=\"%s\"", key, tmp);
    else b.add(" %s=null", key);
}

// pNext chain as sType names: "[VkFoo,VkBar]". Bounded; tolerates a null chain.
template <size_t N>
void add_pnext(LineBuf<N>& b, const char* key, const void* pnext) {
    b.add(" %s=[", key);
    const auto* p = static_cast<const VkBaseInStructure*>(pnext);
    for (int i = 0; p && i < 24; ++i, p = p->pNext) {
        const char* n = gen::struct_name_for_stype(p->sType);
        // The loader's link structs (VK_STRUCTURE_TYPE_LOADER_{INSTANCE,DEVICE}_CREATE_INFO) are not in the registry.
        if (!n && (p->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO || p->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO)) n = "LoaderLinkInfo";
        if (n) b.add("%s%s", i ? "," : "", n);
        else b.add("%s%d", i ? "," : "", static_cast<int>(p->sType));
    }
    b.add("]");
}

template <size_t N>
void add_timeout(LineBuf<N>& b, uint64_t t) {
    if (t == UINT64_MAX) b.add(" timeout_ns=inf");
    else b.add(" timeout_ns=%llu", static_cast<unsigned long long>(t));
}

const void* find_in_chain(const void* pnext, VkStructureType t) {
    const auto* p = static_cast<const VkBaseInStructure*>(pnext);
    for (int i = 0; p && i < 64; ++i, p = p->pNext) {
        if (p->sType == t) return p;
    }
    return nullptr;
}

template <class T>
uint64_t h64(T handle) {  // dispatchable handles are pointers, non-dispatchable ones uint64_t
    if constexpr (std::is_pointer_v<T>) return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(handle));
    else return static_cast<uint64_t>(handle);
}

void emit(const char* line) { WDB_LOG_INFO("%s", line); }

// Short name of a semaphore as "S1:b" (binary), "S1:t" (timeline) or "S1:?" (unknown type).
template <size_t N>
void add_sem(LineBuf<N>& b, VkSemaphore s, bool has_value, uint64_t value, bool has_stage, uint64_t stage) {
    NameTable::Entry e = g().names.entry(NK::Semaphore, h64(s));
    char t = e.flags == 1 ? 'b' : e.flags == 2 ? 't' : '?';
    b.add("%s:%c", e.name.c_str(), t);
    if (has_value && e.flags != 1) b.add("@%llu", static_cast<unsigned long long>(value));
    if (has_stage) b.add("/0x%llx", static_cast<unsigned long long>(stage));
}

DeviceData* dev_of(const void* dispatchable) { return dispatchable ? find_device(dispatch_key(dispatchable)) : nullptr; }

// ---- WDB_HIDE bookkeeping ----
void hide_note(const char* kind, const char* name, const char* where) {
    std::string key = std::string(kind) + ":" + name;
    {
        std::lock_guard<std::mutex> lock(g().mu);
        if (!g().hide_logged.insert(key).second) return;
    }
    WDB_LOG_INFO("HIDE kind=%s name=%s where=%s", kind, name, where);
}

void hide_incomplete(const char* name, const char* where, const char* reason) {
    std::string key = std::string("incomplete:") + name + ":" + where;
    {
        std::lock_guard<std::mutex> lock(g().mu);
        if (!g().hide_logged.insert(key).second) return;
    }
    WDB_LOG_WARN("HIDE_INCOMPLETE kind=core_feature name=%s where=%s reason=%s", name, where, reason);
}

// Logs each change the hide logic (hide.h) makes, once per distinct item.
struct HideLogger final : HideObserver {
    void note(const char* kind, const char* name, const char* where) override { hide_note(kind, name, where); }
    void incomplete(const char* name, const char* where, const char* reason) override { hide_incomplete(name, where, reason); }
};
HideLogger g_hide_logger;

// ---- STATS / MEM_TOTAL ticks ----
void thread_name(uint64_t tid, char* out, size_t n) {
    out[0] = '\0';
#if defined(__linux__)
    char p[64];
    std::snprintf(p, sizeof p, "/proc/self/task/%llu/comm", static_cast<unsigned long long>(tid));
    if (FILE* f = std::fopen(p, "r")) {
        if (std::fgets(out, static_cast<int>(n), f)) {
            size_t l = std::strlen(out);
            while (l && (out[l - 1] == '\n' || out[l - 1] == ' ')) out[--l] = '\0';
            for (size_t i = 0; i < l; ++i) {
                unsigned char c = static_cast<unsigned char>(out[i]);
                if (c <= 0x20 || c == 0x7f || out[i] == ',' || out[i] == ':') out[i] = '_';
            }
        }
        std::fclose(f);
    }
#else
    (void)tid;
#endif
    if (!out[0]) std::snprintf(out, n, "?");
}

void emit_stats(uint64_t now) {
    Globals& G = g();
    uint64_t prev = G.last_stats_ns.exchange(now);
    uint64_t dt = prev && now > prev ? now - prev : kSecNs;
    uint64_t presents = G.d_presents.exchange(0);
    LineBuf<2048> b;
    b.add("STATS dt_ms=%llu frame=%llu presents=%llu fps=%.1f submits=%llu acquires=%llu cmdbufs=%llu",
          static_cast<unsigned long long>(dt / 1'000'000ull),
          static_cast<unsigned long long>(G.frame.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(presents), static_cast<double>(presents) * 1e9 / static_cast<double>(dt),
          static_cast<unsigned long long>(G.d_submits.exchange(0)),
          static_cast<unsigned long long>(G.d_acquires.exchange(0)),
          static_cast<unsigned long long>(G.d_cmdbufs.exchange(0)));
    b.add(" sem_counter_calls=%llu sem_waits=%llu sem_signals=%llu fence_waits=%llu",
          static_cast<unsigned long long>(G.d_sem_counter.exchange(0)),
          static_cast<unsigned long long>(G.d_sem_wait.exchange(0)),
          static_cast<unsigned long long>(G.d_sem_signal.exchange(0)),
          static_cast<unsigned long long>(G.d_fence_wait.exchange(0)));
    b.add(" queues=");
    auto q = G.per_queue.drain();
    for (size_t i = 0; i < q.size(); ++i) {
        b.add("%s%s:%llu", i ? "," : "", G.names.name(NK::Queue, q[i].first).c_str(),
              static_cast<unsigned long long>(q[i].second));
    }
    if (q.empty()) b.add("-");
    b.add(" threads=");
    auto t = G.per_thread.drain();
    for (size_t i = 0; i < t.size(); ++i) {
        char nm[32];
        thread_name(t[i].first, nm, sizeof nm);
        b.add("%sT%llu/%s:%llu", i ? "," : "", static_cast<unsigned long long>(t[i].first), nm,
              static_cast<unsigned long long>(t[i].second));
    }
    if (t.empty()) b.add("-");
    b.add(" outstanding=");
    auto o = G.sc.outstanding_all();
    for (size_t i = 0; i < o.size(); ++i) {
        b.add("%s%s:%u", i ? "," : "", G.names.name(NK::Swapchain, o[i].first).c_str(), o[i].second);
    }
    if (o.empty()) b.add("-");
    uint64_t sup = G.host_sem_log.take_suppressed();
    if (sup) b.add(" host_sync_lines_suppressed=%llu", static_cast<unsigned long long>(sup));
    emit(b.c_str());
}

void emit_mem_totals(const DeviceData* only = nullptr) {
    Globals& G = g();
    (void)only;
    for (const auto& e : G.mem.drain_dirty()) {
        LineBuf<512> b;
        b.add("MEM_TOTAL dev=D%u type=%u allocs=%llu bytes=%llu frees=%llu freed_bytes=%llu live_bytes=%llu", e.first.dev,
              e.first.type, static_cast<unsigned long long>(e.second.allocs),
              static_cast<unsigned long long>(e.second.bytes), static_cast<unsigned long long>(e.second.frees),
              static_cast<unsigned long long>(e.second.freed_bytes),
              static_cast<unsigned long long>(e.second.bytes - e.second.freed_bytes));
        emit(b.c_str());
    }
    uint64_t a = G.mem_alloc_log.take_suppressed(), m = G.mem_map_log.take_suppressed();
    if (a || m) {
        WDB_LOG_INFO("MEM_SUPPRESSED allocs=%llu maps=%llu", static_cast<unsigned long long>(a),
                     static_cast<unsigned long long>(m));
    }
}

// PRESENT_TIMING: present-to-present pacing from CPU timestamps at vkQueuePresentKHR (see SwapchainTracker::Pacing).
void emit_pacing(const SwapchainTracker::Pacing& p, const char* why) {
    LineBuf<512> b;
    b.add("PRESENT_TIMING sc=%s why=%s present_mode=%s extent=%ux%u presents=%llu samples=%u",
          g().names.name(NK::Swapchain, p.sc).c_str(), why,
          enum_str(gen::enum_name_VkPresentModeKHR, p.present_mode, "VK_PRESENT_MODE_").c_str(), p.w, p.h,
          static_cast<unsigned long long>(p.presents), p.samples);
    b.add(" median_ms=%.3f p5_ms=%.3f p95_ms=%.3f p99_ms=%.3f hz=%.1f", p.median_ms, p.p5_ms, p.p95_ms, p.p99_ms, p.hz);
    if (p.refresh_ns >= 0) b.add(" refresh_ns=%lld", static_cast<long long>(p.refresh_ns));
    else b.add(" refresh_ns=unavailable");
    emit(b.c_str());
}

void emit_pacing_due() {
    SwapchainTracker::Pacing p[8];
    const size_t n = g().sc.take_pacing_due(p, 8);
    for (size_t i = 0; i < n; ++i) {
        if (p[i].samples) emit_pacing(p[i], "periodic");
    }
}

// Cheap enough for submit / acquire / present / allocate paths; no thread of our own.
void tick(uint64_t now) {
    Globals& G = g();
    if (G.stats_gate.due(now, kSecNs)) emit_stats(now);
    if (G.mem_gate.due(now, 5 * kSecNs)) emit_mem_totals();
    if (G.pacing_gate.due(now, kPacingPeriodNs)) emit_pacing_due();
}

}  // namespace

// =====================================================================================
// Instance level: instance, physical devices, hiding
// =====================================================================================
namespace {

void log_physical_device(InstanceData& id, VkPhysicalDevice pd) {
    Globals& G = g();
    if (!pd) return;
    {
        std::lock_guard<std::mutex> lock(G.mu);
        if (!G.pd_logged.insert(h64(pd)).second) return;
    }
    const VkuInstanceDispatchTable& t = *id.fwd;
    ShortName pn = G.names.assign(NK::PhysicalDevice, h64(pd));

    // Extensions the driver supports (unfiltered: the next layer's answer).
    std::vector<VkExtensionProperties> exts;
    if (t.EnumerateDeviceExtensionProperties) {
        uint32_t n = 0;
        if (t.EnumerateDeviceExtensionProperties(pd, nullptr, &n, nullptr) == VK_SUCCESS && n) {
            exts.resize(n);
            if (t.EnumerateDeviceExtensionProperties(pd, nullptr, &n, exts.data()) < 0) n = 0;
            exts.resize(n);
        }
    }
    auto has_ext = [&](const char* name) {
        for (const auto& e : exts) {
            if (!std::strcmp(e.extensionName, name)) return true;
        }
        return false;
    };

    VkPhysicalDeviceProperties props{};
    VkPhysicalDeviceIDProperties idp{};
    idp.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
    VkPhysicalDeviceDriverProperties drv{};
    drv.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES;
    VkPhysicalDevicePCIBusInfoPropertiesEXT pci{};
    pci.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PCI_BUS_INFO_PROPERTIES_EXT;
    bool have_id = false, have_drv = false, have_pci = false;

    PFN_vkGetPhysicalDeviceProperties2 gp2 = t.GetPhysicalDeviceProperties2;
    if (!gp2) gp2 = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(t.GetPhysicalDeviceProperties2KHR);
    if (gp2 && t.GetPhysicalDeviceProperties) {
        t.GetPhysicalDeviceProperties(pd, &props);
        uint32_t api = props.apiVersion;
        have_id = api >= VK_API_VERSION_1_1 || has_ext("VK_KHR_external_memory_capabilities");
        have_drv = api >= VK_API_VERSION_1_2 || has_ext("VK_KHR_driver_properties");
        have_pci = has_ext("VK_EXT_pci_bus_info");
        VkBaseOutStructure* tail = nullptr;
        VkPhysicalDeviceProperties2 p2{};
        p2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        auto chain = [&](void* s) {
            auto* o = static_cast<VkBaseOutStructure*>(s);
            if (tail) tail->pNext = o;
            else p2.pNext = o;
            tail = o;
        };
        if (have_id) chain(&idp);
        if (have_drv) chain(&drv);
        if (have_pci) chain(&pci);
        gp2(pd, &p2);
        props = p2.properties;
    } else if (t.GetPhysicalDeviceProperties) {
        t.GetPhysicalDeviceProperties(pd, &props);
    }

    LineBuf<1024> b;
    b.add("PDEV id=%s handle=0x%llx", pn.c_str(), static_cast<unsigned long long>(h64(pd)));
    add_clean(b, "name", props.deviceName);
    b.add(" type=%s vendor=0x%04x device=0x%04x api=%s driver_ver=0x%x",
          enum_str(gen::enum_name_VkPhysicalDeviceType, static_cast<int64_t>(props.deviceType),
                   "VK_PHYSICAL_DEVICE_TYPE_").c_str(),
          props.vendorID, props.deviceID, ver_str(props.apiVersion).c_str(), props.driverVersion);
    if (have_drv) {
        add_clean(b, "driver_name", drv.driverName);
        add_clean(b, "driver_info", drv.driverInfo);
        b.add(" driver_id=%s", enum_str(gen::enum_name_VkDriverId, static_cast<int64_t>(drv.driverID), "VK_DRIVER_ID_").c_str());
    }
    if (have_pci) b.add(" pci=%04x:%02x:%02x.%x", pci.pciDomain, pci.pciBus, pci.pciDevice, pci.pciFunction);
    if (have_id) {
        b.add(" uuid=");
        for (uint8_t c : idp.deviceUUID) b.add("%02x", c);
        b.add(" luid_valid=%u luid=", idp.deviceLUIDValid);
        for (uint8_t c : idp.deviceLUID) b.add("%02x", c);
    }
    emit(b.c_str());

    if (t.GetPhysicalDeviceMemoryProperties) {
        VkPhysicalDeviceMemoryProperties mp{};
        t.GetPhysicalDeviceMemoryProperties(pd, &mp);
        for (uint32_t i = 0; i < mp.memoryHeapCount && i < VK_MAX_MEMORY_HEAPS; ++i) {
            WDB_LOG_INFO("PDEV_HEAP pd=%s idx=%u size=%llu flags=%s", pn.c_str(), i,
                         static_cast<unsigned long long>(mp.memoryHeaps[i].size),
                         flags_str(mp.memoryHeaps[i].flags, gen::enum_name_VkMemoryHeapFlagBits).c_str());
        }
        for (uint32_t i = 0; i < mp.memoryTypeCount && i < VK_MAX_MEMORY_TYPES; ++i) {
            WDB_LOG_INFO("PDEV_MEMTYPE pd=%s idx=%u heap=%u flags=%s", pn.c_str(), i, mp.memoryTypes[i].heapIndex,
                         flags_str(mp.memoryTypes[i].propertyFlags, gen::enum_name_VkMemoryPropertyFlagBits).c_str());
        }
    }
    if (t.GetPhysicalDeviceQueueFamilyProperties) {
        uint32_t n = 0;
        t.GetPhysicalDeviceQueueFamilyProperties(pd, &n, nullptr);
        std::vector<VkQueueFamilyProperties> qf(n);
        if (n) t.GetPhysicalDeviceQueueFamilyProperties(pd, &n, qf.data());
        for (uint32_t i = 0; i < n && i < qf.size(); ++i) {
            WDB_LOG_INFO("PDEV_QFAM pd=%s idx=%u count=%u flags=%s ts_bits=%u granularity=%ux%ux%u", pn.c_str(), i,
                         qf[i].queueCount, flags_str(qf[i].queueFlags, gen::enum_name_VkQueueFlagBits).c_str(),
                         qf[i].timestampValidBits, qf[i].minImageTransferGranularity.width,
                         qf[i].minImageTransferGranularity.height, qf[i].minImageTransferGranularity.depth);
        }
    }
    for (const auto& e : exts) {
        const gen::ExtInfo* ei = gen::find_ext(e.extensionName);
        WDB_LOG_INFO("PDEV_EXT pd=%s name=%s spec=%u policy=%s", pn.c_str(), e.extensionName, e.specVersion,
                     ei ? gen::to_string(ei->policy) : "UNREGISTERED");
    }
}

VKAPI_ATTR VkResult VKAPI_CALL h_EnumeratePhysicalDevices(VkInstance instance, uint32_t* pCount, VkPhysicalDevice* pPds) {
    InstanceData* id = instance ? find_instance(dispatch_key(instance)) : nullptr;
    if (!id || !id->fwd->EnumeratePhysicalDevices) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult res = id->fwd->EnumeratePhysicalDevices(instance, pCount, pPds);
    if (pPds && pCount && (res == VK_SUCCESS || res == VK_INCOMPLETE)) {
        guarded("vkEnumeratePhysicalDevices", [&] {
            for (uint32_t i = 0; i < *pCount; ++i) log_physical_device(*id, pPds[i]);
        });
    }
    return res;
}

template <class Fn>
VkResult enumerate_groups(VkInstance instance, Fn fn, uint32_t* pCount, VkPhysicalDeviceGroupProperties* pGroups) {
    InstanceData* id = instance ? find_instance(dispatch_key(instance)) : nullptr;
    if (!id || !fn) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult res = fn(instance, pCount, pGroups);
    if (pGroups && pCount && (res == VK_SUCCESS || res == VK_INCOMPLETE)) {
      guarded("vkEnumeratePhysicalDeviceGroups", [&] {
        for (uint32_t i = 0; i < *pCount; ++i) {
            const VkPhysicalDeviceGroupProperties& gp = pGroups[i];
            LineBuf<512> b;
            b.add("PDEV_GROUP idx=%u count=%u subset_allocation=%u pds=", i, gp.physicalDeviceCount, gp.subsetAllocation);
            for (uint32_t k = 0; k < gp.physicalDeviceCount && k < VK_MAX_DEVICE_GROUP_SIZE; ++k) {
                log_physical_device(*id, gp.physicalDevices[k]);
                b.add("%s%s", k ? "," : "", g().names.name(NK::PhysicalDevice, h64(gp.physicalDevices[k])).c_str());
            }
            emit(b.c_str());
        }
      });
    }
    return res;
}

VKAPI_ATTR VkResult VKAPI_CALL h_EnumeratePhysicalDeviceGroups(VkInstance instance, uint32_t* pCount,
                                                              VkPhysicalDeviceGroupProperties* pGroups) {
    InstanceData* id = instance ? find_instance(dispatch_key(instance)) : nullptr;
    return enumerate_groups(instance, id ? id->fwd->EnumeratePhysicalDeviceGroups : nullptr, pCount, pGroups);
}

VKAPI_ATTR VkResult VKAPI_CALL h_EnumeratePhysicalDeviceGroupsKHR(VkInstance instance, uint32_t* pCount,
                                                                 VkPhysicalDeviceGroupProperties* pGroups) {
    InstanceData* id = instance ? find_instance(dispatch_key(instance)) : nullptr;
    return enumerate_groups(instance, id ? id->fwd->EnumeratePhysicalDeviceGroupsKHR : nullptr, pCount, pGroups);
}

// The hidden-extension filter of vkEnumerateDeviceExtensionProperties. Allocates, so it may throw.
VkResult filter_device_extensions(PFN_vkEnumerateDeviceExtensionProperties next, VkPhysicalDevice pd, uint32_t* pCount,
                                  VkExtensionProperties* pProps, const HideSet& hide) {
    uint32_t n = 0;
    VkResult res = next(pd, nullptr, &n, nullptr);
    if (res != VK_SUCCESS) return res;
    std::vector<VkExtensionProperties> all(n);
    if (n) {
        res = next(pd, nullptr, &n, all.data());
        if (res < 0) return res;
        all.resize(n);
    }
    std::vector<VkExtensionProperties> kept;
    filter_extension_properties(hide, all.data(), all.size(), kept, &g_hide_logger, "vkEnumerateDeviceExtensionProperties");
    if (!pProps) {
        *pCount = static_cast<uint32_t>(kept.size());
        return VK_SUCCESS;
    }
    uint32_t cap = *pCount;
    uint32_t copy = std::min<uint32_t>(cap, static_cast<uint32_t>(kept.size()));
    for (uint32_t i = 0; i < copy; ++i) pProps[i] = kept[i];
    *pCount = copy;
    return copy < kept.size() ? VK_INCOMPLETE : VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL h_EnumerateDeviceExtensionProperties(VkPhysicalDevice pd, const char* layerName,
                                                                   uint32_t* pCount, VkExtensionProperties* pProps) {
    InstanceData* id = pd ? find_instance(dispatch_key(pd)) : nullptr;
    if (!id || !id->fwd->EnumerateDeviceExtensionProperties) return VK_ERROR_INITIALIZATION_FAILED;
    const PFN_vkEnumerateDeviceExtensionProperties next = id->fwd->EnumerateDeviceExtensionProperties;
    const HideSet& hide = g().hide;
    if (layerName || !pCount || hide.exts.empty()) return next(pd, layerName, pCount, pProps);
    // If the filtering throws (it writes the caller's memory only after its last allocation), answer with the plain forward.
    VkResult out = VK_SUCCESS;
    if (guarded("vkEnumerateDeviceExtensionProperties", [&] { out = filter_device_extensions(next, pd, pCount, pProps, hide); })) {
        return out;
    }
    return next(pd, layerName, pCount, pProps);
}

VKAPI_ATTR void VKAPI_CALL h_GetPhysicalDeviceFeatures(VkPhysicalDevice pd, VkPhysicalDeviceFeatures* pFeatures) {
    InstanceData* id = pd ? find_instance(dispatch_key(pd)) : nullptr;
    if (!id || !id->fwd->GetPhysicalDeviceFeatures) return;
    id->fwd->GetPhysicalDeviceFeatures(pd, pFeatures);
    if (g().hide.sparse) guarded("vkGetPhysicalDeviceFeatures", [&] { clear_sparse_features(pFeatures, &g_hide_logger); });
}

// WDB_HIDE's feature filter, given the device's own extension list (a struct shared by two aliases stays while the device
// offers a visible one: see filter_feature_chain). Allocates, so it may throw.
void filter_device_features2(const InstanceData& id, VkPhysicalDevice pd, VkPhysicalDeviceFeatures2* pFeatures) {
    if (g().hide.empty()) return;
    std::vector<VkExtensionProperties> all;
    uint32_t n = 0;
    if (id.fwd->EnumerateDeviceExtensionProperties &&
        id.fwd->EnumerateDeviceExtensionProperties(pd, nullptr, &n, nullptr) == VK_SUCCESS && n) {
        all.resize(n);
        if (id.fwd->EnumerateDeviceExtensionProperties(pd, nullptr, &n, all.data()) < 0) n = 0;
        all.resize(n);
    }
    const std::vector<std::string> exposed = ext_names(all.data(), all.size());
    filter_features2(g().hide, pFeatures, &g_hide_logger, all.empty() ? nullptr : &exposed);
}

VKAPI_ATTR void VKAPI_CALL h_GetPhysicalDeviceFeatures2(VkPhysicalDevice pd, VkPhysicalDeviceFeatures2* pFeatures) {
    InstanceData* id = pd ? find_instance(dispatch_key(pd)) : nullptr;
    if (!id || !id->fwd->GetPhysicalDeviceFeatures2) return;
    id->fwd->GetPhysicalDeviceFeatures2(pd, pFeatures);
    guarded("vkGetPhysicalDeviceFeatures2", [&] { filter_device_features2(*id, pd, pFeatures); });
}

VKAPI_ATTR void VKAPI_CALL h_GetPhysicalDeviceFeatures2KHR(VkPhysicalDevice pd, VkPhysicalDeviceFeatures2* pFeatures) {
    InstanceData* id = pd ? find_instance(dispatch_key(pd)) : nullptr;
    if (!id || !id->fwd->GetPhysicalDeviceFeatures2KHR) return;
    id->fwd->GetPhysicalDeviceFeatures2KHR(pd, pFeatures);
    guarded("vkGetPhysicalDeviceFeatures2", [&] { filter_device_features2(*id, pd, pFeatures); });
}

// ---- Surface queries made by the application (SURFACE_CAPS, SURFACE_PRESENT_MODES) -------------------------------
// Read-only: the results are logged, never changed. A line is written only when the result for (query, pd, surface)
// differs from the last one logged, so an application that polls the capabilities every frame adds no lines.
uint64_t mix(uint64_t h, uint64_t v) { return (h ^ v) * 0x100000001b3ull; }

bool surface_changed(uint64_t key, uint64_t value) {
    Globals& G = g();
    std::lock_guard<std::mutex> lock(G.mu);
    auto it = G.surface_logged.find(key);
    if (it != G.surface_logged.end() && it->second == value) return false;
    G.surface_logged[key] = value;
    return true;
}

void log_surface_caps(const char* api, VkPhysicalDevice pd, VkSurfaceKHR surface, VkResult res,
                      const VkSurfaceCapabilitiesKHR& c) {
    uint64_t v = mix(mix(mix(mix(0xcbf29ce484222325ull, static_cast<uint64_t>(res)), c.currentExtent.width),
                         c.currentExtent.height), (static_cast<uint64_t>(c.minImageCount) << 32) | c.maxImageCount);
    v = mix(mix(v, (static_cast<uint64_t>(c.minImageExtent.width) << 32) | c.minImageExtent.height),
            (static_cast<uint64_t>(c.maxImageExtent.width) << 32) | c.maxImageExtent.height);
    if (!surface_changed(mix(mix(1, h64(pd)), h64(surface)), v)) return;
    LineBuf<512> b;
    b.add("SURFACE_CAPS pd=%s surface=0x%llx api=%s res=%s", g().names.name(NK::PhysicalDevice, h64(pd)).c_str(),
          static_cast<unsigned long long>(h64(surface)), api, result_str(res).c_str());
    if (res == VK_SUCCESS) {
        if (c.currentExtent.width == UINT32_MAX && c.currentExtent.height == UINT32_MAX) b.add(" current_extent=undefined");
        else b.add(" current_extent=%ux%u", c.currentExtent.width, c.currentExtent.height);
        b.add(" min_extent=%ux%u max_extent=%ux%u min_images=%u max_images=%u", c.minImageExtent.width,
              c.minImageExtent.height, c.maxImageExtent.width, c.maxImageExtent.height, c.minImageCount, c.maxImageCount);
    }
    emit(b.c_str());
}

VKAPI_ATTR VkResult VKAPI_CALL h_GetPhysicalDeviceSurfaceCapabilitiesKHR(VkPhysicalDevice pd, VkSurfaceKHR surface,
                                                                         VkSurfaceCapabilitiesKHR* pCaps) {
    InstanceData* id = pd ? find_instance(dispatch_key(pd)) : nullptr;
    if (!id || !id->fwd->GetPhysicalDeviceSurfaceCapabilitiesKHR) return VK_ERROR_EXTENSION_NOT_PRESENT;
    VkResult res = id->fwd->GetPhysicalDeviceSurfaceCapabilitiesKHR(pd, surface, pCaps);
    if (pCaps) guarded("vkGetPhysicalDeviceSurfaceCapabilitiesKHR", [&] { log_surface_caps("caps", pd, surface, res, *pCaps); });
    return res;
}

VKAPI_ATTR VkResult VKAPI_CALL h_GetPhysicalDeviceSurfaceCapabilities2KHR(VkPhysicalDevice pd,
                                                                          const VkPhysicalDeviceSurfaceInfo2KHR* pInfo,
                                                                          VkSurfaceCapabilities2KHR* pCaps) {
    InstanceData* id = pd ? find_instance(dispatch_key(pd)) : nullptr;
    if (!id || !id->fwd->GetPhysicalDeviceSurfaceCapabilities2KHR) return VK_ERROR_EXTENSION_NOT_PRESENT;
    VkResult res = id->fwd->GetPhysicalDeviceSurfaceCapabilities2KHR(pd, pInfo, pCaps);
    if (pInfo && pCaps) {
        guarded("vkGetPhysicalDeviceSurfaceCapabilities2KHR",
                [&] { log_surface_caps("caps2", pd, pInfo->surface, res, pCaps->surfaceCapabilities); });
    }
    return res;
}

VKAPI_ATTR VkResult VKAPI_CALL h_GetPhysicalDeviceSurfacePresentModesKHR(VkPhysicalDevice pd, VkSurfaceKHR surface,
                                                                         uint32_t* pCount, VkPresentModeKHR* pModes) {
    InstanceData* id = pd ? find_instance(dispatch_key(pd)) : nullptr;
    if (!id || !id->fwd->GetPhysicalDeviceSurfacePresentModesKHR) return VK_ERROR_EXTENSION_NOT_PRESENT;
    VkResult res = id->fwd->GetPhysicalDeviceSurfacePresentModesKHR(pd, surface, pCount, pModes);
    // Only the second call of the count/fill idiom carries the modes.
    if (!pModes || !pCount || (res != VK_SUCCESS && res != VK_INCOMPLETE)) return res;
    guarded("vkGetPhysicalDeviceSurfacePresentModesKHR", [&] {
        uint64_t v = mix(0xcbf29ce484222325ull, *pCount);
        for (uint32_t i = 0; i < *pCount; ++i) v = mix(v, static_cast<uint64_t>(pModes[i]));
        if (!surface_changed(mix(mix(2, h64(pd)), h64(surface)), v)) return;
        LineBuf<512> b;
        b.add("SURFACE_PRESENT_MODES pd=%s surface=0x%llx res=%s count=%u modes=",
              g().names.name(NK::PhysicalDevice, h64(pd)).c_str(), static_cast<unsigned long long>(h64(surface)),
              result_str(res).c_str(), *pCount);
        for (uint32_t i = 0; i < *pCount; ++i) {
            b.add("%s%s", i ? "," : "", enum_str(gen::enum_name_VkPresentModeKHR, static_cast<int64_t>(pModes[i]), "VK_PRESENT_MODE_").c_str());
        }
        if (!*pCount) b.add("-");
        emit(b.c_str());
    });
    return res;
}

// ---- WDB_BUDGET_PCT (owner note 5: does the game run with the reduced budget, before any mirror run) --------------------
// Installed only when WDB_BUDGET_PCT is set: the heap sizes and VK_EXT_memory_budget values the application sees are scaled
// exactly as mirror mode scales them (layer/mirror/memory.h), and BUDGET lines (the MIRROR_BUDGET fields) record both.

// Rate limited like MIRROR_BUDGET: the budget query is made every frame by some applications.
void log_budget(const VkPhysicalDeviceMemoryProperties& real, const VkPhysicalDeviceMemoryProperties& shown,
                const VkPhysicalDeviceMemoryBudgetPropertiesEXT* real_b, const VkPhysicalDeviceMemoryBudgetPropertiesEXT* shown_b) {
    static std::atomic<uint64_t> last_budget_ns{0}, last_props_ns{0};
    static std::atomic<uint32_t> n_props{0};
    const uint64_t now = mono_ns();
    std::atomic<uint64_t>& last = shown_b ? last_budget_ns : last_props_ns;
    const uint64_t prev = last.load(std::memory_order_relaxed);
    const bool early = !shown_b && n_props.load(std::memory_order_relaxed) < 4;
    if (!early && prev && now - prev < (shown_b ? 2 * kSecNs : 30 * kSecNs)) return;
    last.store(now, std::memory_order_relaxed);
    if (!shown_b) n_props.fetch_add(1, std::memory_order_relaxed);
    const std::string fields = mirror::budget_fields(real, shown, real_b, shown_b);
    WDB_LOG_INFO("BUDGET src=%s pct=%u heaps=%u%s", shown_b ? "budget" : "props", g().budget_pct, shown.memoryHeapCount, fields.c_str());
}

void scale_memory(VkPhysicalDeviceMemoryProperties* mp, VkPhysicalDeviceMemoryBudgetPropertiesEXT* budget) {
    const uint32_t pct = g().budget_pct;
    if (!mp || pct == 0) return;
    const VkPhysicalDeviceMemoryProperties real = *mp;
    VkPhysicalDeviceMemoryBudgetPropertiesEXT real_b{};
    if (budget) real_b = *budget;
    mirror::scale_heaps(mp, pct);
    if (budget) mirror::scale_budget(budget, mp->memoryHeapCount, pct);
    log_budget(real, *mp, budget ? &real_b : nullptr, budget);
}

VkPhysicalDeviceMemoryBudgetPropertiesEXT* find_budget(void* pnext) {
    for (auto* p = static_cast<VkBaseOutStructure*>(pnext); p; p = p->pNext)
        if (p->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT) return reinterpret_cast<VkPhysicalDeviceMemoryBudgetPropertiesEXT*>(p);
    return nullptr;
}

VKAPI_ATTR void VKAPI_CALL h_GetPhysicalDeviceMemoryProperties(VkPhysicalDevice pd, VkPhysicalDeviceMemoryProperties* m) {
    InstanceData* id = pd ? find_instance(dispatch_key(pd)) : nullptr;
    if (!id || !id->fwd->GetPhysicalDeviceMemoryProperties) return;
    id->fwd->GetPhysicalDeviceMemoryProperties(pd, m);
    guarded("vkGetPhysicalDeviceMemoryProperties", [&] { scale_memory(m, nullptr); });
}

VKAPI_ATTR void VKAPI_CALL h_GetPhysicalDeviceMemoryProperties2(VkPhysicalDevice pd, VkPhysicalDeviceMemoryProperties2* m) {
    InstanceData* id = pd ? find_instance(dispatch_key(pd)) : nullptr;
    if (!id || !id->fwd->GetPhysicalDeviceMemoryProperties2) return;
    id->fwd->GetPhysicalDeviceMemoryProperties2(pd, m);
    if (m) guarded("vkGetPhysicalDeviceMemoryProperties2", [&] { scale_memory(&m->memoryProperties, find_budget(m->pNext)); });
}

VKAPI_ATTR void VKAPI_CALL h_GetPhysicalDeviceMemoryProperties2KHR(VkPhysicalDevice pd, VkPhysicalDeviceMemoryProperties2* m) {
    InstanceData* id = pd ? find_instance(dispatch_key(pd)) : nullptr;
    if (!id || !id->fwd->GetPhysicalDeviceMemoryProperties2KHR) return;
    id->fwd->GetPhysicalDeviceMemoryProperties2KHR(pd, m);
    if (m) guarded("vkGetPhysicalDeviceMemoryProperties2", [&] { scale_memory(&m->memoryProperties, find_budget(m->pNext)); });
}

}  // namespace

void on_instance_created(const VkInstanceCreateInfo* ci, InstanceData& inst) {
    if (!g().on || !ci) return;
    const VkApplicationInfo* ai = ci->pApplicationInfo;
    inst.api_version = ai && ai->apiVersion ? ai->apiVersion : VK_API_VERSION_1_0;
    LineBuf<4096> b;
    b.add("INSTANCE handle=0x%llx", static_cast<unsigned long long>(h64(inst.instance)));
    if (ai) {
        add_clean(b, "app", ai->pApplicationName);
        b.add(" app_ver=0x%x", ai->applicationVersion);
        add_clean(b, "engine", ai->pEngineName);
        b.add(" engine_ver=0x%x", ai->engineVersion);
        b.add(" api=%s", ver_str(ai->apiVersion).c_str());
    } else {
        b.add(" app=null api=1.0.0");
    }
    b.add(" flags=0x%x layers=", ci->flags);
    for (uint32_t i = 0; i < ci->enabledLayerCount && ci->ppEnabledLayerNames; ++i) {
        b.add("%s%s", i ? "," : "", ci->ppEnabledLayerNames[i] ? ci->ppEnabledLayerNames[i] : "null");
    }
    if (!ci->enabledLayerCount) b.add("-");
    b.add(" exts=");
    for (uint32_t i = 0; i < ci->enabledExtensionCount && ci->ppEnabledExtensionNames; ++i) {
        b.add("%s%s", i ? "," : "", ci->ppEnabledExtensionNames[i] ? ci->ppEnabledExtensionNames[i] : "null");
    }
    if (!ci->enabledExtensionCount) b.add("-");
    add_pnext(b, "pnext", ci->pNext);
    emit(b.c_str());
}

// =====================================================================================
// Device creation, queues, objects
// =====================================================================================
namespace {

struct FeatureLogCtx {
    const HideSet* hide;
};

void log_feature(const char* struct_name, const char* member, void* user) {
    const auto* ctx = static_cast<const FeatureLogCtx*>(user);
    FeatureOrigin o = feature_origin(struct_name);
    char origin[96];
    const char* policy = "-";
    bool hidden = false;
    if (o.ext) {
        std::snprintf(origin, sizeof origin, "ext:%s", o.ext->name);
        policy = gen::to_string(o.ext->policy);
        hidden = ctx->hide->hides(o.ext->name);
    } else if (o.core_minor) {
        std::snprintf(origin, sizeof origin, "core:1.%u", o.core_minor);
    } else if (!std::strcmp(struct_name, "VkPhysicalDeviceFeatures") || !std::strcmp(struct_name, "VkPhysicalDeviceFeatures2")) {
        std::snprintf(origin, sizeof origin, "core:1.0");
    } else {
        std::snprintf(origin, sizeof origin, "unmapped");
    }
    WDB_LOG_INFO("DEVICE_FEATURE struct=%s member=%s origin=%s policy=%s hidden=%d", struct_name, member, origin, policy,
                 hidden ? 1 : 0);
}

}  // namespace

const VkDeviceCreateInfo* prepare_create_device(InstanceData& inst, VkPhysicalDevice pd, const VkDeviceCreateInfo* ci,
                                                CreateDeviceEdit& edit) {
    Globals& G = g();
    t_pending_display_timing = false;
    if (!G.on || !ci) return ci;
    log_physical_device(inst, pd);
    ShortName pn = G.names.name(NK::PhysicalDevice, h64(pd));
    {
        LineBuf<512> b;
        b.add("DEVICE_CREATE pd=%s flags=0x%x queue_infos=%u exts=%u", pn.c_str(), ci->flags, ci->queueCreateInfoCount,
              ci->enabledExtensionCount);
        b.add(" legacy_layers=%u features=%s", ci->enabledLayerCount, ci->pEnabledFeatures ? "VkPhysicalDeviceFeatures" : "none");
        add_pnext(b, "pnext", ci->pNext);
        emit(b.c_str());
    }
    for (uint32_t i = 0; i < ci->queueCreateInfoCount && ci->pQueueCreateInfos; ++i) {
        const VkDeviceQueueCreateInfo& q = ci->pQueueCreateInfos[i];
        LineBuf<512> b;
        b.add("DEVICE_QUEUE_CREATE idx=%u family=%u count=%u flags=0x%x priorities=", i, q.queueFamilyIndex, q.queueCount,
              q.flags);
        for (uint32_t k = 0; k < q.queueCount && k < 8 && q.pQueuePriorities; ++k) {
            b.add("%s%.2f", k ? "," : "", static_cast<double>(q.pQueuePriorities[k]));
        }
        add_pnext(b, "pnext", q.pNext);
        emit(b.c_str());
    }
    bool strip = false;
    for (uint32_t i = 0; i < ci->enabledExtensionCount && ci->ppEnabledExtensionNames; ++i) {
        const char* n = ci->ppEnabledExtensionNames[i];
        if (!n) continue;
        const gen::ExtInfo* ei = gen::find_ext(n);
        bool hidden = G.hide.hides(n);
        WDB_LOG_INFO("DEVICE_EXT name=%s policy=%s hidden=%d", n, ei ? gen::to_string(ei->policy) : "UNREGISTERED",
                     hidden ? 1 : 0);
        if (!hidden && !std::strcmp(n, VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME)) t_pending_display_timing = true;
        if (hidden) {
            WDB_LOG_ERROR("HIDE_VIOLATION kind=ext name=%s action=stripped (application enabled an extension hidden by WDB_HIDE)", n);
            strip = true;
        }
    }
    FeatureLogCtx ctx{&G.hide};
    gen::for_each_enabled_feature(ci, log_feature, &ctx);

    if (!strip) return ci;
    edit.exts.clear();
    for (uint32_t i = 0; i < ci->enabledExtensionCount; ++i) {
        const char* n = ci->ppEnabledExtensionNames[i];
        if (n && !G.hide.hides(n)) edit.exts.push_back(n);
    }
    edit.info = *ci;
    edit.info.enabledExtensionCount = static_cast<uint32_t>(edit.exts.size());
    edit.info.ppEnabledExtensionNames = edit.exts.empty() ? nullptr : edit.exts.data();
    return &edit.info;
}

void on_device_create_failed(VkResult res) {
    t_pending_display_timing = false;
    if (g().on) WDB_LOG_ERROR("DEVICE_CREATE_FAILED res=%s", result_str(res).c_str());
}

void on_device_created(InstanceData& inst, DeviceData& dev) {
    Globals& G = g();
    if (!G.on) return;
    if (inst.fwd->GetPhysicalDeviceMemoryProperties) {
        VkPhysicalDeviceMemoryProperties mp{};
        inst.fwd->GetPhysicalDeviceMemoryProperties(dev.phys, &mp);
        dev.mem_type_count = std::min<uint32_t>(mp.memoryTypeCount, VK_MAX_MEMORY_TYPES);
        for (uint32_t i = 0; i < dev.mem_type_count; ++i) {
            dev.mem_type_flags[i] = mp.memoryTypes[i].propertyFlags;
            dev.mem_type_heap[i] = mp.memoryTypes[i].heapIndex;
        }
    }
    WDB_LOG_INFO("DEVICE_CREATED dev=D%u handle=0x%llx pd=%s", dev.index, static_cast<unsigned long long>(h64(dev.device)),
                 G.names.name(NK::PhysicalDevice, h64(dev.phys)).c_str());
    if (t_pending_display_timing) {
        t_pending_display_timing = false;
        std::lock_guard<std::mutex> lock(G.mu);
        G.display_timing_devs.insert(h64(dev.device));
    }
    ProbeContext ctx{inst.instance, dev.phys, dev.device, &inst.table, &dev.table, inst.next_gipa, dev.next_gdpa, &G.probes};
    run_probes(ctx);
}

void on_device_destroying(DeviceData& dev) {
    Globals& G = g();
    if (!G.on) return;
    emit_mem_totals();
    WDB_LOG_INFO("DEVICE_DESTROY dev=D%u frame=%llu", dev.index,
                 static_cast<unsigned long long>(G.frame.load(std::memory_order_relaxed)));
    {
        std::lock_guard<std::mutex> lock(G.mu);
        G.display_timing_devs.erase(h64(dev.device));
    }
    G.names.erase_group(NK::Queue, dev.index);
}

// WP4 replaces this body (or moves it to its own translation unit).
void run_probes(const ProbeContext& ctx) {
    if (ctx.probes && !ctx.probes->empty()) {
        WDB_LOG_WARN("PROBE_HOOK probes requested (WDB_PROBE) but no probe implementation is linked yet");
    }
}

namespace {

void note_queue(DeviceData& d, VkQueue q, uint32_t family, uint32_t index, uint32_t flags) {
    Globals& G = g();
    if (!q) return;
    ShortName n;
    bool fresh = false;
    {
        std::lock_guard<std::mutex> lock(G.mu);
        if (G.names.contains(NK::Queue, h64(q))) {
            n = G.names.name(NK::Queue, h64(q));
        } else {
            char custom[24];
            if (d.index == 0) std::snprintf(custom, sizeof custom, "Q%u", d.queues_named++);
            else std::snprintf(custom, sizeof custom, "D%uQ%u", d.index, d.queues_named++);
            n = G.names.assign(NK::Queue, h64(q), 0, d.index, custom);
            fresh = true;
        }
    }
    if (fresh) {
        WDB_LOG_INFO("QUEUE dev=D%u name=%s family=%u index=%u flags=0x%x handle=0x%llx", d.index, n.c_str(), family, index,
                     flags, static_cast<unsigned long long>(h64(q)));
    }
}

VKAPI_ATTR void VKAPI_CALL h_GetDeviceQueue(VkDevice device, uint32_t family, uint32_t index, VkQueue* pQueue) {
    DeviceData* d = dev_of(device);
    if (!d || !d->fwd->GetDeviceQueue) return;
    d->fwd->GetDeviceQueue(device, family, index, pQueue);
    if (pQueue) guarded("vkGetDeviceQueue", [&] { note_queue(*d, *pQueue, family, index, 0); });
    if (pQueue && pair::tw::enabled()) guarded("tw::note_queue", [&] { pair::tw::note_queue(*d, *pQueue, family); });
}

VKAPI_ATTR void VKAPI_CALL h_GetDeviceQueue2(VkDevice device, const VkDeviceQueueInfo2* pInfo, VkQueue* pQueue) {
    DeviceData* d = dev_of(device);
    if (!d || !d->fwd->GetDeviceQueue2) return;
    d->fwd->GetDeviceQueue2(device, pInfo, pQueue);
    if (pInfo && pQueue) guarded("vkGetDeviceQueue2", [&] { note_queue(*d, *pQueue, pInfo->queueFamilyIndex, pInfo->queueIndex, pInfo->flags); });
    if (pInfo && pQueue && pair::tw::enabled()) guarded("tw::note_queue2", [&] { pair::tw::note_queue(*d, *pQueue, pInfo->queueFamilyIndex); });
}

// ---- semaphores / fences ----
VKAPI_ATTR VkResult VKAPI_CALL h_CreateSemaphore(VkDevice device, const VkSemaphoreCreateInfo* pInfo,
                                                 const VkAllocationCallbacks* pAlloc, VkSemaphore* pSem) {
    DeviceData* d = dev_of(device);
    if (!d || !d->fwd->CreateSemaphore) return VK_ERROR_EXTENSION_NOT_PRESENT;
    VkResult res = d->fwd->CreateSemaphore(device, pInfo, pAlloc, pSem);
    if (res != VK_SUCCESS || !pSem || !pInfo) return res;
    guarded("vkCreateSemaphore", [&] {
        const auto* tci = static_cast<const VkSemaphoreTypeCreateInfo*>(find_in_chain(pInfo->pNext, VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO));
        bool timeline = tci && tci->semaphoreType == VK_SEMAPHORE_TYPE_TIMELINE;
        g().names.erase(NK::Semaphore, h64(*pSem));
        ShortName n = g().names.assign(NK::Semaphore, h64(*pSem), timeline ? 2u : 1u, d->index);
        LineBuf<384> b;
        b.add("SEM_CREATE name=%s type=%s", n.c_str(), timeline ? "timeline" : "binary");
        if (timeline) b.add(" initial=%llu", static_cast<unsigned long long>(tci->initialValue));
        b.add(" handle=0x%llx", static_cast<unsigned long long>(h64(*pSem)));
        add_pnext(b, "pnext", pInfo->pNext);
        emit(b.c_str());
    });
    return res;
}

VKAPI_ATTR void VKAPI_CALL h_DestroySemaphore(VkDevice device, VkSemaphore sem, const VkAllocationCallbacks* pAlloc) {
    DeviceData* d = dev_of(device);
    if (!d || !d->fwd->DestroySemaphore) return;
    if (sem) {
        guarded("vkDestroySemaphore", [&] {
            WDB_LOG_DEBUG("SEM_DESTROY name=%s", g().names.name(NK::Semaphore, h64(sem)).c_str());
            g().names.erase(NK::Semaphore, h64(sem));
        });
    }
    d->fwd->DestroySemaphore(device, sem, pAlloc);
}

VKAPI_ATTR VkResult VKAPI_CALL h_CreateFence(VkDevice device, const VkFenceCreateInfo* pInfo, const VkAllocationCallbacks* pAlloc,
                                             VkFence* pFence) {
    DeviceData* d = dev_of(device);
    if (!d || !d->fwd->CreateFence) return VK_ERROR_EXTENSION_NOT_PRESENT;
    VkResult res = d->fwd->CreateFence(device, pInfo, pAlloc, pFence);
    if (res != VK_SUCCESS || !pFence || !pInfo) return res;
    guarded("vkCreateFence", [&] {
        g().names.erase(NK::Fence, h64(*pFence));
        ShortName n = g().names.assign(NK::Fence, h64(*pFence), 0, d->index);
        WDB_LOG_INFO("FENCE_CREATE name=%s flags=%s handle=0x%llx", n.c_str(),
                     flags_str(pInfo->flags, gen::enum_name_VkFenceCreateFlagBits).c_str(),
                     static_cast<unsigned long long>(h64(*pFence)));
    });
    return res;
}

VKAPI_ATTR void VKAPI_CALL h_DestroyFence(VkDevice device, VkFence fence, const VkAllocationCallbacks* pAlloc) {
    DeviceData* d = dev_of(device);
    if (!d || !d->fwd->DestroyFence) return;
    if (fence) {
        guarded("vkDestroyFence", [&] {
            WDB_LOG_DEBUG("FENCE_DESTROY name=%s", g().names.name(NK::Fence, h64(fence)).c_str());
            g().names.erase(NK::Fence, h64(fence));
        });
    }
    d->fwd->DestroyFence(device, fence, pAlloc);
}

}  // namespace
// =====================================================================================
// Submits and synchronisation
// =====================================================================================
namespace {

constexpr uint32_t kMaxListed = 8;  // semaphores / command buffers printed per batch before "+N"

template <size_t N>
void add_fence(LineBuf<N>& b, VkFence f) {
    if (f) b.add(" fence=%s", g().names.name(NK::Fence, h64(f)).c_str());
    else b.add(" fence=-");
}

template <size_t N>
void add_kinds(LineBuf<N>& b, uint8_t k) {
    static const struct {
        uint8_t bit;
        const char* n;
    } kNames[] = {{TK_Rt, "rt"},        {TK_BlitDst, "blit_dst"}, {TK_CopyDst, "copy_dst"},
                  {TK_Clear, "clear"},  {TK_Barrier, "barrier"},  {TK_ToPresent, "to_present"}};
    bool first = true;
    for (const auto& e : kNames) {
        if (k & e.bit) {
            b.add("%s%s", first ? "" : "+", e.n);
            first = false;
        }
    }
    if (first) b.add("none");
}

// Totals over the command buffers of one batch.
struct BatchAgg {
    uint32_t cbs = 0;
    uint32_t draws = 0, dispatches = 0, copies = 0, blits = 0, clears = 0, barriers = 0, renderings = 0;
    static constexpr int kMax = 8;
    CmdSummary::Target tg[kMax];
    int nt = 0;

    void add(const CmdSummary& s) {
        ++cbs;
        draws += s.draws;
        dispatches += s.dispatches;
        copies += s.copies;
        blits += s.blits;
        clears += s.clears;
        barriers += s.barriers;
        renderings += s.renderings;
        for (int i = 0; i < s.ntargets; ++i) {
            int j = 0;
            for (; j < nt; ++j) {
                if (tg[j].image == s.targets[i].image) {
                    tg[j].kinds = static_cast<uint8_t>(tg[j].kinds | s.targets[i].kinds);
                    break;
                }
            }
            if (j == nt && nt < kMax) tg[nt++] = s.targets[i];
        }
    }
    template <size_t N>
    void print(LineBuf<N>& b) const {
        b.add(" draws=%u dispatches=%u copies=%u blits=%u clears=%u barriers=%u renderings=%u", draws, dispatches, copies,
              blits, clears, barriers, renderings);
        b.add(" targets=");
        bool any = false;
        for (int i = 0; i < nt; ++i) {
            auto e = g().names.lookup(NK::Image, tg[i].image);
            if (!e) continue;  // Bloom false positive or already destroyed
            b.add("%s%s:", any ? "," : "", e->name.c_str());
            add_kinds(b, tg[i].kinds);
            any = true;
        }
        if (!any) b.add("-");
    }
};

template <size_t N>
void add_cb(LineBuf<N>& b, BatchAgg& agg, VkCommandBuffer cb, uint32_t idx) {
    CmdSummary s = g().cbs.snapshot(h64(cb));
    agg.add(s);
    if (idx < kMaxListed) b.add("%s0x%llx/r%llu", idx ? "," : "", static_cast<unsigned long long>(h64(cb)),
                                static_cast<unsigned long long>(s.rec));
}

// Whether this submit gets full SUBMIT/BATCH lines (WDB_RECON_SUBMIT_FRAMES, WDB_RECON_FRAMES); the aggregates
// feeding FRAME_CMDBUFS and STATS are kept either way.
bool submit_full() {
    const Globals& G = g();
    return submit_lines_enabled(G.frame.load(std::memory_order_relaxed), G.submit_frames, G.window);
}

void feed_frame(VkQueue q, const BatchAgg& a) {
    if (g().cmdbuf_mode == CmdbufMode::Off) return;
    g().frames.add_batch(h64(q), a.cbs, a.draws, a.dispatches, a.copies, a.blits, a.barriers);
}

uint64_t begin_submit(VkQueue q) {
    if (g().cmdbuf_mode != CmdbufMode::Off) g().frames.add_submit(h64(q));
    Globals& G = g();
    thread_local const uint64_t tid = current_tid();
    G.per_thread.add(tid);
    G.per_queue.add(h64(q));
    G.d_submits.fetch_add(1, std::memory_order_relaxed);
    return G.submit_seq.fetch_add(1, std::memory_order_relaxed);
}

template <size_t N>
void add_header(LineBuf<N>& b, const char* tag, uint64_t seq, const char* api, VkQueue q, uint32_t batches, VkFence f) {
    b.add("%s seq=%llu api=%s q=%s frame=%llu batches=%u", tag, static_cast<unsigned long long>(seq), api,
          g().names.name(NK::Queue, h64(q)).c_str(),
          static_cast<unsigned long long>(g().frame.load(std::memory_order_relaxed)), batches);
    add_fence(b, f);
}

uint64_t log_submit1(VkQueue q, uint32_t n, const VkSubmitInfo* p, VkFence fence) {
    if (!p) n = 0;
    uint64_t seq = begin_submit(q);
    const bool full = submit_full();
    if (full) {
        LineBuf<512> h;
        add_header(h, "SUBMIT", seq, "vkQueueSubmit", q, n, fence);
        emit(h.c_str());
    }
    for (uint32_t i = 0; i < n; ++i) {
        const VkSubmitInfo& s = p[i];
        if (!full) {
            BatchAgg agg;
            for (uint32_t k = 0; k < s.commandBufferCount && s.pCommandBuffers; ++k) agg.add(g().cbs.snapshot(h64(s.pCommandBuffers[k])));
            feed_frame(q, agg);
            g().d_cmdbufs.fetch_add(s.commandBufferCount, std::memory_order_relaxed);
            continue;
        }
        const auto* tl = static_cast<const VkTimelineSemaphoreSubmitInfo*>(find_in_chain(s.pNext, VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO));
        LineBuf<4096> b;
        b.add("BATCH seq=%llu i=%u cbs=%u waits=", static_cast<unsigned long long>(seq), i, s.commandBufferCount);
        for (uint32_t k = 0; k < s.waitSemaphoreCount && k < kMaxListed && s.pWaitSemaphores; ++k) {
            bool hv = tl && k < tl->waitSemaphoreValueCount && tl->pWaitSemaphoreValues;
            bool hs = s.pWaitDstStageMask != nullptr;
            if (k) b.add(",");
            add_sem(b, s.pWaitSemaphores[k], hv, hv ? tl->pWaitSemaphoreValues[k] : 0, hs, hs ? s.pWaitDstStageMask[k] : 0);
        }
        if (!s.waitSemaphoreCount) b.add("-");
        else if (s.waitSemaphoreCount > kMaxListed) b.add(",+%u", s.waitSemaphoreCount - kMaxListed);
        b.add(" signals=");
        for (uint32_t k = 0; k < s.signalSemaphoreCount && k < kMaxListed && s.pSignalSemaphores; ++k) {
            bool hv = tl && k < tl->signalSemaphoreValueCount && tl->pSignalSemaphoreValues;
            if (k) b.add(",");
            add_sem(b, s.pSignalSemaphores[k], hv, hv ? tl->pSignalSemaphoreValues[k] : 0, false, 0);
        }
        if (!s.signalSemaphoreCount) b.add("-");
        else if (s.signalSemaphoreCount > kMaxListed) b.add(",+%u", s.signalSemaphoreCount - kMaxListed);
        b.add(" cb_list=");
        BatchAgg agg;
        for (uint32_t k = 0; k < s.commandBufferCount && s.pCommandBuffers; ++k) add_cb(b, agg, s.pCommandBuffers[k], k);
        if (!s.commandBufferCount) b.add("-");
        else if (s.commandBufferCount > kMaxListed) b.add(",+%u", s.commandBufferCount - kMaxListed);
        agg.print(b);
        feed_frame(q, agg);
        g().d_cmdbufs.fetch_add(s.commandBufferCount, std::memory_order_relaxed);
        emit(b.c_str());
    }
    return seq;
}

uint64_t log_submit2(VkQueue q, const char* api, uint32_t n, const VkSubmitInfo2* p, VkFence fence) {
    if (!p) n = 0;
    uint64_t seq = begin_submit(q);
    const bool full = submit_full();
    if (full) {
        LineBuf<512> h;
        add_header(h, "SUBMIT", seq, api, q, n, fence);
        emit(h.c_str());
    }
    for (uint32_t i = 0; i < n; ++i) {
        const VkSubmitInfo2& s = p[i];
        if (!full) {
            BatchAgg agg;
            for (uint32_t k = 0; k < s.commandBufferInfoCount && s.pCommandBufferInfos; ++k) {
                agg.add(g().cbs.snapshot(h64(s.pCommandBufferInfos[k].commandBuffer)));
            }
            feed_frame(q, agg);
            g().d_cmdbufs.fetch_add(s.commandBufferInfoCount, std::memory_order_relaxed);
            continue;
        }
        LineBuf<4096> b;
        b.add("BATCH seq=%llu i=%u cbs=%u flags=0x%x waits=", static_cast<unsigned long long>(seq), i, s.commandBufferInfoCount,
              s.flags);
        for (uint32_t k = 0; k < s.waitSemaphoreInfoCount && k < kMaxListed && s.pWaitSemaphoreInfos; ++k) {
            const VkSemaphoreSubmitInfo& w = s.pWaitSemaphoreInfos[k];
            if (k) b.add(",");
            add_sem(b, w.semaphore, true, w.value, true, w.stageMask);
        }
        if (!s.waitSemaphoreInfoCount) b.add("-");
        else if (s.waitSemaphoreInfoCount > kMaxListed) b.add(",+%u", s.waitSemaphoreInfoCount - kMaxListed);
        b.add(" signals=");
        for (uint32_t k = 0; k < s.signalSemaphoreInfoCount && k < kMaxListed && s.pSignalSemaphoreInfos; ++k) {
            const VkSemaphoreSubmitInfo& w = s.pSignalSemaphoreInfos[k];
            if (k) b.add(",");
            add_sem(b, w.semaphore, true, w.value, true, w.stageMask);
        }
        if (!s.signalSemaphoreInfoCount) b.add("-");
        else if (s.signalSemaphoreInfoCount > kMaxListed) b.add(",+%u", s.signalSemaphoreInfoCount - kMaxListed);
        b.add(" cb_list=");
        BatchAgg agg;
        for (uint32_t k = 0; k < s.commandBufferInfoCount && s.pCommandBufferInfos; ++k) {
            add_cb(b, agg, s.pCommandBufferInfos[k].commandBuffer, k);
        }
        if (!s.commandBufferInfoCount) b.add("-");
        else if (s.commandBufferInfoCount > kMaxListed) b.add(",+%u", s.commandBufferInfoCount - kMaxListed);
        agg.print(b);
        feed_frame(q, agg);
        g().d_cmdbufs.fetch_add(s.commandBufferInfoCount, std::memory_order_relaxed);
        emit(b.c_str());
    }
    return seq;
}

uint64_t log_bind_sparse(VkQueue q, uint32_t n, const VkBindSparseInfo* p, VkFence fence) {
    if (!p) n = 0;
    uint64_t seq = begin_submit(q);
    if (!submit_full()) return seq;
    LineBuf<512> h;
    add_header(h, "BIND_SPARSE", seq, "vkQueueBindSparse", q, n, fence);
    emit(h.c_str());
    for (uint32_t i = 0; i < n; ++i) {
        const VkBindSparseInfo& s = p[i];
        const auto* tl = static_cast<const VkTimelineSemaphoreSubmitInfo*>(find_in_chain(s.pNext, VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO));
        LineBuf<2048> b;
        b.add("BIND_BATCH seq=%llu i=%u buffer_binds=%u opaque_binds=%u image_binds=%u waits=", static_cast<unsigned long long>(seq),
              i, s.bufferBindCount, s.imageOpaqueBindCount, s.imageBindCount);
        for (uint32_t k = 0; k < s.waitSemaphoreCount && k < kMaxListed && s.pWaitSemaphores; ++k) {
            bool hv = tl && k < tl->waitSemaphoreValueCount && tl->pWaitSemaphoreValues;
            if (k) b.add(",");
            add_sem(b, s.pWaitSemaphores[k], hv, hv ? tl->pWaitSemaphoreValues[k] : 0, false, 0);
        }
        if (!s.waitSemaphoreCount) b.add("-");
        b.add(" signals=");
        for (uint32_t k = 0; k < s.signalSemaphoreCount && k < kMaxListed && s.pSignalSemaphores; ++k) {
            bool hv = tl && k < tl->signalSemaphoreValueCount && tl->pSignalSemaphoreValues;
            if (k) b.add(",");
            add_sem(b, s.pSignalSemaphores[k], hv, hv ? tl->pSignalSemaphoreValues[k] : 0, false, 0);
        }
        if (!s.signalSemaphoreCount) b.add("-");
        emit(b.c_str());
    }
    return seq;
}

void log_failure(const char* tag, uint64_t seq, VkResult res) {
    if (res != VK_SUCCESS) WDB_LOG_WARN("%s_RESULT seq=%llu res=%s", tag, static_cast<unsigned long long>(seq), result_str(res).c_str());
}

VKAPI_ATTR VkResult VKAPI_CALL h_QueueSubmit(VkQueue q, uint32_t n, const VkSubmitInfo* p, VkFence fence) {
    DeviceData* d = dev_of(q);
    if (!d || !d->fwd->QueueSubmit) return VK_ERROR_EXTENSION_NOT_PRESENT;
    tick(mono_ns());
    uint64_t seq = log_submit1(q, n, p, fence);
    VkResult res = d->fwd->QueueSubmit(q, n, p, fence);
    log_failure("SUBMIT", seq, res);
    return res;
}

template <class Fn>
VkResult submit2_impl(VkQueue q, const char* api, uint32_t n, const VkSubmitInfo2* p, VkFence fence, Fn next) {
    if (!next) return VK_ERROR_EXTENSION_NOT_PRESENT;
    tick(mono_ns());
    uint64_t seq = log_submit2(q, api, n, p, fence);
    VkResult res = next(q, n, p, fence);
    log_failure("SUBMIT", seq, res);
    return res;
}

VKAPI_ATTR VkResult VKAPI_CALL h_QueueSubmit2(VkQueue q, uint32_t n, const VkSubmitInfo2* p, VkFence fence) {
    DeviceData* d = dev_of(q);
    return submit2_impl(q, "vkQueueSubmit2", n, p, fence, d ? d->fwd->QueueSubmit2 : nullptr);
}

VKAPI_ATTR VkResult VKAPI_CALL h_QueueSubmit2KHR(VkQueue q, uint32_t n, const VkSubmitInfo2* p, VkFence fence) {
    DeviceData* d = dev_of(q);
    return submit2_impl(q, "vkQueueSubmit2KHR", n, p, fence, d ? d->fwd->QueueSubmit2KHR : nullptr);
}

VKAPI_ATTR VkResult VKAPI_CALL h_QueueBindSparse(VkQueue q, uint32_t n, const VkBindSparseInfo* p, VkFence fence) {
    DeviceData* d = dev_of(q);
    if (!d || !d->fwd->QueueBindSparse) return VK_ERROR_EXTENSION_NOT_PRESENT;
    tick(mono_ns());
    uint64_t seq = log_bind_sparse(q, n, p, fence);
    VkResult res = d->fwd->QueueBindSparse(q, n, p, fence);
    log_failure("BIND_SPARSE", seq, res);
    return res;
}

VKAPI_ATTR VkResult VKAPI_CALL h_QueueWaitIdle(VkQueue q) {
    DeviceData* d = dev_of(q);
    if (!d || !d->fwd->QueueWaitIdle) return VK_ERROR_EXTENSION_NOT_PRESENT;
    uint64_t t0 = mono_ns();
    VkResult res = sig::blocking(d->fwd->QueueWaitIdle, q);  // ruling 47: interruptible
    guarded("vkQueueWaitIdle", [&] {
        WDB_LOG_INFO("QUEUE_WAIT_IDLE q=%s res=%s dur_us=%llu", g().names.name(NK::Queue, h64(q)).c_str(), result_str(res).c_str(),
                     static_cast<unsigned long long>((mono_ns() - t0) / 1000));
    });
    return res;
}

VKAPI_ATTR VkResult VKAPI_CALL h_DeviceWaitIdle(VkDevice device) {
    DeviceData* d = dev_of(device);
    if (!d || !d->fwd->DeviceWaitIdle) return VK_ERROR_EXTENSION_NOT_PRESENT;
    uint64_t t0 = mono_ns();
    VkResult res = sig::blocking(d->fwd->DeviceWaitIdle, device);
    WDB_LOG_INFO("DEVICE_WAIT_IDLE dev=D%u res=%s dur_us=%llu", d->index, result_str(res).c_str(),
                 static_cast<unsigned long long>((mono_ns() - t0) / 1000));
    return res;
}

// ---- host-side semaphore / fence calls ----
constexpr uint64_t kSlowCallNs = 2'000'000;  // host waits slower than this are always logged

template <class Fn>
VkResult signal_impl(VkDevice device, const VkSemaphoreSignalInfo* info, Fn next) {
    if (!next) return VK_ERROR_EXTENSION_NOT_PRESENT;
    Globals& G = g();
    G.d_sem_signal.fetch_add(1, std::memory_order_relaxed);
    VkResult res = next(device, info);
    if (info && G.host_sem_log.allow(mono_ns())) {
        LineBuf<256> b;
        b.add("SEM_SIGNAL sem=");
        add_sem(b, info->semaphore, true, info->value, false, 0);
        b.add(" res=%s", result_str(res).c_str());
        emit(b.c_str());
    }
    return res;
}

VKAPI_ATTR VkResult VKAPI_CALL h_SignalSemaphore(VkDevice device, const VkSemaphoreSignalInfo* info) {
    DeviceData* d = dev_of(device);
    return signal_impl(device, info, d ? d->fwd->SignalSemaphore : nullptr);
}
VKAPI_ATTR VkResult VKAPI_CALL h_SignalSemaphoreKHR(VkDevice device, const VkSemaphoreSignalInfo* info) {
    DeviceData* d = dev_of(device);
    return signal_impl(device, info, d ? d->fwd->SignalSemaphoreKHR : nullptr);
}

template <class Fn>
VkResult wait_sem_impl(VkDevice device, const VkSemaphoreWaitInfo* info, uint64_t timeout, Fn next) {
    if (!next) return VK_ERROR_EXTENSION_NOT_PRESENT;
    Globals& G = g();
    G.d_sem_wait.fetch_add(1, std::memory_order_relaxed);
    uint64_t t0 = mono_ns();
    VkResult res = sig::blocking(next, device, info, timeout);
    uint64_t dt = mono_ns() - t0;
    if (info && (G.host_sem_log.allow(t0) || dt >= kSlowCallNs)) {
        LineBuf<1024> b;
        b.add("SEM_WAIT any=%d n=%u sems=", (info->flags & VK_SEMAPHORE_WAIT_ANY_BIT) ? 1 : 0, info->semaphoreCount);
        for (uint32_t k = 0; k < info->semaphoreCount && k < kMaxListed && info->pSemaphores; ++k) {
            if (k) b.add(",");
            add_sem(b, info->pSemaphores[k], info->pValues != nullptr, info->pValues ? info->pValues[k] : 0, false, 0);
        }
        if (info->semaphoreCount > kMaxListed) b.add(",+%u", info->semaphoreCount - kMaxListed);
        add_timeout(b, timeout);
        b.add(" res=%s dur_us=%llu", result_str(res).c_str(), static_cast<unsigned long long>(dt / 1000));
        emit(b.c_str());
    }
    return res;
}

VKAPI_ATTR VkResult VKAPI_CALL h_WaitSemaphores(VkDevice device, const VkSemaphoreWaitInfo* info, uint64_t timeout) {
    DeviceData* d = dev_of(device);
    return wait_sem_impl(device, info, timeout, d ? d->fwd->WaitSemaphores : nullptr);
}
VKAPI_ATTR VkResult VKAPI_CALL h_WaitSemaphoresKHR(VkDevice device, const VkSemaphoreWaitInfo* info, uint64_t timeout) {
    DeviceData* d = dev_of(device);
    return wait_sem_impl(device, info, timeout, d ? d->fwd->WaitSemaphoresKHR : nullptr);
}

// Polled at high rate by vkd3d-proton: counted, never logged per call (see STATS sem_counter_calls).
template <class Fn>
VkResult counter_impl(VkDevice device, VkSemaphore sem, uint64_t* pValue, Fn next) {
    if (!next) return VK_ERROR_EXTENSION_NOT_PRESENT;
    g().d_sem_counter.fetch_add(1, std::memory_order_relaxed);
    return next(device, sem, pValue);
}
VKAPI_ATTR VkResult VKAPI_CALL h_GetSemaphoreCounterValue(VkDevice device, VkSemaphore sem, uint64_t* pValue) {
    DeviceData* d = dev_of(device);
    return counter_impl(device, sem, pValue, d ? d->fwd->GetSemaphoreCounterValue : nullptr);
}
VKAPI_ATTR VkResult VKAPI_CALL h_GetSemaphoreCounterValueKHR(VkDevice device, VkSemaphore sem, uint64_t* pValue) {
    DeviceData* d = dev_of(device);
    return counter_impl(device, sem, pValue, d ? d->fwd->GetSemaphoreCounterValueKHR : nullptr);
}

VKAPI_ATTR VkResult VKAPI_CALL h_WaitForFences(VkDevice device, uint32_t n, const VkFence* pFences, VkBool32 waitAll,
                                               uint64_t timeout) {
    DeviceData* d = dev_of(device);
    if (!d || !d->fwd->WaitForFences) return VK_ERROR_EXTENSION_NOT_PRESENT;
    Globals& G = g();
    G.d_fence_wait.fetch_add(1, std::memory_order_relaxed);
    uint64_t t0 = mono_ns();
    VkResult res = sig::blocking(d->fwd->WaitForFences, device, n, pFences, waitAll, timeout);
    uint64_t dt = mono_ns() - t0;
    if (G.host_sem_log.allow(t0) || dt >= kSlowCallNs) {
        LineBuf<512> b;
        b.add("FENCE_WAIT n=%u all=%u fences=", n, waitAll ? 1u : 0u);
        for (uint32_t k = 0; k < n && k < kMaxListed && pFences; ++k) {
            b.add("%s%s", k ? "," : "", G.names.name(NK::Fence, h64(pFences[k])).c_str());
        }
        if (n > kMaxListed) b.add(",+%u", n - kMaxListed);
        add_timeout(b, timeout);
        b.add(" res=%s dur_us=%llu", result_str(res).c_str(), static_cast<unsigned long long>(dt / 1000));
        emit(b.c_str());
    }
    return res;
}

}  // namespace
// =====================================================================================
// Swapchain, acquire, present
// =====================================================================================
namespace {

// DISPLAY_REFRESH, once per swapchain: vkGetRefreshCycleDurationGOOGLE, only when the application itself enabled
// VK_GOOGLE_display_timing on this device (recon never enables an extension).
void log_display_refresh(VkDevice device, DeviceData* d, VkSwapchainKHR sc) {
    Globals& G = g();
    bool enabled;
    {
        std::lock_guard<std::mutex> lock(G.mu);
        enabled = G.display_timing_devs.count(h64(device)) != 0;
    }
    LineBuf<256> b;
    b.add("DISPLAY_REFRESH sc=%s", G.names.name(NK::Swapchain, h64(sc)).c_str());
    if (!enabled) {
        b.add(" refresh_ns=unavailable reason=display_timing_not_enabled");
    } else if (!d->fwd->GetRefreshCycleDurationGOOGLE) {
        b.add(" refresh_ns=unavailable reason=no_entry_point");
    } else {
        VkRefreshCycleDurationGOOGLE rc{};
        VkResult r = d->fwd->GetRefreshCycleDurationGOOGLE(device, sc, &rc);
        if (r == VK_SUCCESS) {
            G.sc.set_refresh(h64(sc), static_cast<int64_t>(rc.refreshDuration));
            b.add(" refresh_ns=%llu hz=%.3f res=%s", static_cast<unsigned long long>(rc.refreshDuration),
                  rc.refreshDuration ? 1e9 / static_cast<double>(rc.refreshDuration) : 0.0, result_str(r).c_str());
        } else {
            b.add(" refresh_ns=unavailable res=%s", result_str(r).c_str());
        }
    }
    emit(b.c_str());
}

VKAPI_ATTR VkResult VKAPI_CALL h_CreateSwapchainKHR(VkDevice device, const VkSwapchainCreateInfoKHR* ci,
                                                    const VkAllocationCallbacks* pAlloc, VkSwapchainKHR* pSc) {
    guarded("sig::check", [] { sig::check("swapchain"); });  // ruling 47: re-wrap a SIGQUIT handler installed since
    DeviceData* d = dev_of(device);
    if (!d || !d->fwd->CreateSwapchainKHR) return VK_ERROR_EXTENSION_NOT_PRESENT;
    Globals& G = g();
    VkSwapchainCreateInfoKHR tw_ci;  // WDB_TW_EXPORT=1: the copy-out reads the swapchain images
    if (ci && pair::tw::enabled()) {
        tw_ci = *ci;
        pair::tw::patch_swapchain(tw_ci);
        ci = &tw_ci;
    }
    VkResult res = d->fwd->CreateSwapchainKHR(device, ci, pAlloc, pSc);
    if (ci && res == VK_SUCCESS && pSc && pair::tw::enabled()) guarded("tw::note_swapchain", [&] { pair::tw::note_swapchain(*d, *pSc, *ci); });
    if (!ci) return res;
    guarded("vkCreateSwapchainKHR", [&] {
    LineBuf<1024> b;
    b.add("SWAPCHAIN_CREATE res=%s", result_str(res).c_str());
    if (res == VK_SUCCESS && pSc) {
        G.names.erase(NK::Swapchain, h64(*pSc));
        // PRESENT_TIMING present_mode= is the mode used: in mirror and afr mode WDB_VSYNC may have replaced the application's.
        int32_t used = static_cast<int32_t>(ci->presentMode);
        if (d->mirror) {
            const int32_t m = mirror::vsync::used_mode(*pSc);
            if (m >= 0) used = m;
        }
        G.sc.on_create(h64(*pSc), ci->imageExtent.width, ci->imageExtent.height, used);
        b.add(" sc=%s handle=0x%llx", G.names.assign(NK::Swapchain, h64(*pSc), 0, d->index).c_str(),
              static_cast<unsigned long long>(h64(*pSc)));
    }
    b.add(" flags=%s surface=0x%llx min_images=%u format=%s colourspace=%s extent=%ux%u layers=%u",
          flags_str(ci->flags, gen::enum_name_VkSwapchainCreateFlagBitsKHR).c_str(),
          static_cast<unsigned long long>(h64(ci->surface)), ci->minImageCount,
          enum_str(gen::enum_name_VkFormat, static_cast<int64_t>(ci->imageFormat), "VK_FORMAT_").c_str(),
          enum_str(gen::enum_name_VkColorSpaceKHR, static_cast<int64_t>(ci->imageColorSpace), "VK_COLOR_SPACE_").c_str(),
          ci->imageExtent.width, ci->imageExtent.height, ci->imageArrayLayers);
    b.add(" usage=%s sharing=%s qfamilies=%u transform=%s alpha=%s present_mode=%s clipped=%u",
          flags_str(ci->imageUsage, gen::enum_name_VkImageUsageFlagBits).c_str(),
          enum_str(gen::enum_name_VkSharingMode, static_cast<int64_t>(ci->imageSharingMode), "VK_SHARING_MODE_").c_str(),
          ci->queueFamilyIndexCount,
          flags_str(ci->preTransform, gen::enum_name_VkSurfaceTransformFlagBitsKHR).c_str(),
          flags_str(ci->compositeAlpha, gen::enum_name_VkCompositeAlphaFlagBitsKHR).c_str(),
          enum_str(gen::enum_name_VkPresentModeKHR, static_cast<int64_t>(ci->presentMode), "VK_PRESENT_MODE_").c_str(),
          ci->clipped ? 1u : 0u);
    if (ci->oldSwapchain) b.add(" old=%s", G.names.name(NK::Swapchain, h64(ci->oldSwapchain)).c_str());
    else b.add(" old=-");
    add_pnext(b, "pnext", ci->pNext);
    emit(b.c_str());
    if (res == VK_SUCCESS && pSc) log_display_refresh(device, d, *pSc);
    });
    return res;
}

VKAPI_ATTR void VKAPI_CALL h_DestroySwapchainKHR(VkDevice device, VkSwapchainKHR sc, const VkAllocationCallbacks* pAlloc) {
    DeviceData* d = dev_of(device);
    if (!d || !d->fwd->DestroySwapchainKHR) return;
    Globals& G = g();
    if (sc && pair::tw::enabled()) guarded("tw::on_swapchain_destroy", [&] { pair::tw::on_swapchain_destroy(*d, sc); });
    if (sc) guarded("vkDestroySwapchainKHR", [&] {
        WDB_LOG_INFO("SWAPCHAIN_DESTROY sc=%s presents=%llu", G.names.name(NK::Swapchain, h64(sc)).c_str(),
                     static_cast<unsigned long long>(G.sc.presents(h64(sc))));
        SwapchainTracker::Pacing pace;
        if (G.sc.pacing(h64(sc), &pace)) emit_pacing(pace, "destroy");
        std::vector<uint64_t> imgs;
        {
            std::lock_guard<std::mutex> lock(G.mu);
            auto it = G.sc_image_lists.find(h64(sc));
            if (it != G.sc_image_lists.end()) {
                imgs = std::move(it->second);
                G.sc_image_lists.erase(it);
            }
        }
        for (uint64_t im : imgs) G.names.erase(NK::Image, im);
        G.sc.on_destroy(h64(sc));
        G.names.erase(NK::Swapchain, h64(sc));
    });
    d->fwd->DestroySwapchainKHR(device, sc, pAlloc);
}

VKAPI_ATTR VkResult VKAPI_CALL h_GetSwapchainImagesKHR(VkDevice device, VkSwapchainKHR sc, uint32_t* pCount, VkImage* pImages) {
    DeviceData* d = dev_of(device);
    if (!d || !d->fwd->GetSwapchainImagesKHR) return VK_ERROR_EXTENSION_NOT_PRESENT;
    Globals& G = g();
    VkResult res = d->fwd->GetSwapchainImagesKHR(device, sc, pCount, pImages);
    if (!pImages || !pCount || (res != VK_SUCCESS && res != VK_INCOMPLETE)) return res;
    guarded("vkGetSwapchainImagesKHR", [&] {
    ShortName scn = G.names.name(NK::Swapchain, h64(sc));
    G.sc.on_images(h64(sc), *pCount);
    LineBuf<1024> b;
    b.add("SWAPCHAIN_IMAGES sc=%s count=%u images=", scn.c_str(), *pCount);
    std::vector<uint64_t> list;
    for (uint32_t i = 0; i < *pCount; ++i) {
        char nm[48];
        std::snprintf(nm, sizeof nm, "%s.%u", scn.c_str(), i);
        uint64_t h = h64(pImages[i]);
        G.names.erase(NK::Image, h);
        G.names.assign(NK::Image, h, 1u, d->index, nm);
        G.tracked.add(h);
        G.sc_images.add(h);
        list.push_back(h);
        b.add("%s%s=0x%llx", i ? "," : "", nm, static_cast<unsigned long long>(h));
    }
    {
        std::lock_guard<std::mutex> lock(G.mu);
        G.sc_image_lists[h64(sc)] = std::move(list);
    }
    emit(b.c_str());
    });
    return res;
}

template <size_t N>
void add_sem_or_dash(LineBuf<N>& b, const char* key, VkSemaphore s) {
    b.add(" %s=", key);
    if (s) add_sem(b, s, false, 0, false, 0);
    else b.add("-");
}

void log_acquire(VkDevice, VkSwapchainKHR sc, uint64_t timeout, VkSemaphore sem, VkFence fence, VkResult res, uint32_t idx,
                 uint64_t t0, uint64_t t1) {
    Globals& G = g();
    G.d_acquires.fetch_add(1, std::memory_order_relaxed);
    uint32_t outstanding = G.sc.outstanding(h64(sc));
    bool ok = res == VK_SUCCESS || res == VK_SUBOPTIMAL_KHR;
    if (ok) outstanding = G.sc.on_acquire(h64(sc), idx, t1);
    LineBuf<512> b;
    b.add("ACQUIRE sc=%s", G.names.name(NK::Swapchain, h64(sc)).c_str());
    add_sem_or_dash(b, "sem", sem);
    add_fence(b, fence);
    add_timeout(b, timeout);
    if (ok) b.add(" idx=%u", idx);
    else b.add(" idx=-");
    b.add(" res=%s dur_us=%llu outstanding=%u frame=%llu", result_str(res).c_str(),
          static_cast<unsigned long long>((t1 - t0) / 1000), outstanding,
          static_cast<unsigned long long>(G.frame.load(std::memory_order_relaxed)));
    emit(b.c_str());
}

VKAPI_ATTR VkResult VKAPI_CALL h_AcquireNextImageKHR(VkDevice device, VkSwapchainKHR sc, uint64_t timeout, VkSemaphore sem,
                                                     VkFence fence, uint32_t* pIdx) {
    DeviceData* d = dev_of(device);
    if (!d || !d->fwd->AcquireNextImageKHR) return VK_ERROR_EXTENSION_NOT_PRESENT;
    uint64_t t0 = mono_ns();
    VkResult res = sig::blocking(d->fwd->AcquireNextImageKHR, device, sc, timeout, sem, fence, pIdx);
    uint64_t t1 = mono_ns();
    log_acquire(device, sc, timeout, sem, fence, res, pIdx ? *pIdx : 0, t0, t1);
    tick(t1);
    return res;
}

VKAPI_ATTR VkResult VKAPI_CALL h_AcquireNextImage2KHR(VkDevice device, const VkAcquireNextImageInfoKHR* pInfo, uint32_t* pIdx) {
    DeviceData* d = dev_of(device);
    if (!d || !d->fwd->AcquireNextImage2KHR) return VK_ERROR_EXTENSION_NOT_PRESENT;
    uint64_t t0 = mono_ns();
    VkResult res = sig::blocking(d->fwd->AcquireNextImage2KHR, device, pInfo, pIdx);
    uint64_t t1 = mono_ns();
    if (pInfo) log_acquire(device, pInfo->swapchain, pInfo->timeout, pInfo->semaphore, pInfo->fence, res, pIdx ? *pIdx : 0, t0, t1);
    tick(t1);
    return res;
}

VKAPI_ATTR VkResult VKAPI_CALL h_QueuePresentKHR(VkQueue q, const VkPresentInfoKHR* p) {
    DeviceData* d = dev_of(q);
    if (!d || !d->fwd->QueuePresentKHR) return VK_ERROR_EXTENSION_NOT_PRESENT;
    Globals& G = g();
    uint64_t frame = G.frame.fetch_add(1, std::memory_order_relaxed);  // frame being presented
    uint64_t t0 = mono_ns();
    VkPresentInfoKHR tw_pi;  // WDB_TW_EXPORT=1: the present waits on the copy-out
    const VkPresentInfoKHR* pp = p;
    if (p && pair::tw::enabled()) {
        tw_pi = *p;
        if (guarded("tw::before_present", [&] { if (!pair::tw::before_present(*d, q, tw_pi)) tw_pi = *p; })) pp = &tw_pi;
    }
    VkResult res = sig::blocking(d->fwd->QueuePresentKHR, q, pp);
    uint64_t t1 = mono_ns();
    G.d_presents.fetch_add(1, std::memory_order_relaxed);
    if (G.cmdbuf_mode != CmdbufMode::Off) {
        G.frames.drain([&](uint64_t queue, const FrameTotals& t) {
            WDB_LOG_INFO("FRAME_CMDBUFS frame=%llu q=%s submits=%llu cmdbufs=%llu draws=%llu dispatches=%llu copies=%llu blits=%llu barriers=%llu",
                         static_cast<unsigned long long>(frame), G.names.name(NK::Queue, queue).c_str(),
                         static_cast<unsigned long long>(t.submits), static_cast<unsigned long long>(t.cmdbufs),
                         static_cast<unsigned long long>(t.draws), static_cast<unsigned long long>(t.dispatches),
                         static_cast<unsigned long long>(t.copies), static_cast<unsigned long long>(t.blits),
                         static_cast<unsigned long long>(t.barriers));
        });
    }
    if (p) {
        const VkPresentInfoKHR& pi = *p;
        const auto* id1 = static_cast<const VkPresentIdKHR*>(find_in_chain(pi.pNext, VK_STRUCTURE_TYPE_PRESENT_ID_KHR));
        const auto* id2 = static_cast<const VkPresentId2KHR*>(find_in_chain(pi.pNext, VK_STRUCTURE_TYPE_PRESENT_ID_2_KHR));
        const uint64_t* ids = id1 ? id1->pPresentIds : id2 ? id2->pPresentIds : nullptr;
        uint32_t id_n = id1 ? id1->swapchainCount : id2 ? id2->swapchainCount : 0;
        LineBuf<1024> b;
        b.add("PRESENT frame=%llu q=%s waits=", static_cast<unsigned long long>(frame),
              G.names.name(NK::Queue, h64(q)).c_str());
        for (uint32_t k = 0; k < pi.waitSemaphoreCount && k < kMaxListed && pi.pWaitSemaphores; ++k) {
            if (k) b.add(",");
            add_sem(b, pi.pWaitSemaphores[k], false, 0, false, 0);
        }
        if (!pi.waitSemaphoreCount) b.add("-");
        b.add(" swapchains=");
        uint64_t lat[4] = {};
        uint32_t outst = 0;
        for (uint32_t k = 0; k < pi.swapchainCount && k < kMaxListed && pi.pSwapchains; ++k) {
            uint32_t idx = pi.pImageIndices ? pi.pImageIndices[k] : 0;
            auto info = G.sc.on_present(h64(pi.pSwapchains[k]), idx, t1);
            if (k < 4) lat[k] = info.had_acquire ? info.latency_ns / 1000 : 0;
            outst = info.outstanding;
            b.add("%s%s:%u", k ? "," : "", G.names.name(NK::Swapchain, h64(pi.pSwapchains[k])).c_str(), idx);
        }
        if (!pi.swapchainCount) b.add("-");
        b.add(" results=");
        for (uint32_t k = 0; k < pi.swapchainCount && k < kMaxListed && pi.pResults; ++k) {
            b.add("%s%s", k ? "," : "", result_str(pi.pResults[k]).c_str());
        }
        if (!pi.pResults) b.add("-");
        b.add(" ids=");
        for (uint32_t k = 0; k < id_n && k < kMaxListed && ids; ++k) {
            b.add("%s%llu", k ? "," : "", static_cast<unsigned long long>(ids[k]));
        }
        if (!ids) b.add("-");
        b.add(" latency_us=%llu outstanding=%u res=%s dur_us=%llu", static_cast<unsigned long long>(lat[0]), outst,
              result_str(res).c_str(), static_cast<unsigned long long>((t1 - t0) / 1000));
        add_pnext(b, "pnext", pi.pNext);
        emit(b.c_str());
    }
    tick(t1);
    return res;
}

}  // namespace
// =====================================================================================
// Images, image views, memory, debug names
// =====================================================================================
namespace {

constexpr uint32_t kLargeW = 1280, kLargeH = 720;

VKAPI_ATTR VkResult VKAPI_CALL h_CreateImage(VkDevice device, const VkImageCreateInfo* ci, const VkAllocationCallbacks* pAlloc,
                                             VkImage* pImage) {
    DeviceData* d = dev_of(device);
    if (!d || !d->fwd->CreateImage) return VK_ERROR_EXTENSION_NOT_PRESENT;
    Globals& G = g();
    VkResult res = d->fwd->CreateImage(device, ci, pAlloc, pImage);
    if (res != VK_SUCCESS || !ci || !pImage) return res;
    guarded("vkCreateImage", [&] {
    uint64_t h = h64(*pImage);
    if (G.tracked.maybe(h)) G.names.erase(NK::Image, h);  // a destroyed image's handle was reused
    if (ci->imageType != VK_IMAGE_TYPE_2D) return;
    bool sc_extent = G.sc.matches_extent(ci->extent.width, ci->extent.height);
    bool large = (ci->usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) && ci->extent.width >= kLargeW && ci->extent.height >= kLargeH;
    if (!sc_extent && !large) return;
    ShortName n = G.names.assign(NK::Image, h, 0u, d->index);
    G.tracked.add(h);
    LineBuf<512> b;
    b.add("IMAGE_CREATE name=%s handle=0x%llx reason=%s format=%s extent=%ux%ux%u mips=%u layers=%u samples=%u tiling=%s",
          n.c_str(), static_cast<unsigned long long>(h), sc_extent ? "swapchain_extent" : "large_color",
          enum_str(gen::enum_name_VkFormat, static_cast<int64_t>(ci->format), "VK_FORMAT_").c_str(), ci->extent.width,
          ci->extent.height, ci->extent.depth, ci->mipLevels, ci->arrayLayers, static_cast<unsigned>(ci->samples),
          enum_str(gen::enum_name_VkImageTiling, static_cast<int64_t>(ci->tiling), "VK_IMAGE_TILING_").c_str());
    b.add(" usage=%s flags=%s", flags_str(ci->usage, gen::enum_name_VkImageUsageFlagBits).c_str(),
          flags_str(ci->flags, gen::enum_name_VkImageCreateFlagBits).c_str());
    add_pnext(b, "pnext", ci->pNext);
    emit(b.c_str());
    });
    return res;
}

VKAPI_ATTR void VKAPI_CALL h_DestroyImage(VkDevice device, VkImage image, const VkAllocationCallbacks* pAlloc) {
    DeviceData* d = dev_of(device);
    if (!d || !d->fwd->DestroyImage) return;
    Globals& G = g();
    if (image && G.tracked.maybe(h64(image))) {
        guarded("vkDestroyImage", [&] {
            if (auto e = G.names.lookup(NK::Image, h64(image))) {
                WDB_LOG_INFO("IMAGE_DESTROY name=%s", e->name.c_str());
                G.names.erase(NK::Image, h64(image));
            }
        });
    }
    d->fwd->DestroyImage(device, image, pAlloc);
}

VKAPI_ATTR VkResult VKAPI_CALL h_CreateImageView(VkDevice device, const VkImageViewCreateInfo* ci, const VkAllocationCallbacks* pAlloc,
                                                 VkImageView* pView) {
    DeviceData* d = dev_of(device);
    if (!d || !d->fwd->CreateImageView) return VK_ERROR_EXTENSION_NOT_PRESENT;
    Globals& G = g();
    VkResult res = d->fwd->CreateImageView(device, ci, pAlloc, pView);
    if (res == VK_SUCCESS && ci && pView && ci->image && G.tracked.maybe(h64(ci->image)) &&
        G.names.contains(NK::Image, h64(ci->image))) {
        G.view_map.insert(h64(*pView), h64(ci->image));
        G.views.add(h64(*pView));
    }
    return res;
}

VKAPI_ATTR void VKAPI_CALL h_DestroyImageView(VkDevice device, VkImageView view, const VkAllocationCallbacks* pAlloc) {
    DeviceData* d = dev_of(device);
    if (!d || !d->fwd->DestroyImageView) return;
    Globals& G = g();
    if (view && G.views.maybe(h64(view))) G.view_map.erase(h64(view));
    d->fwd->DestroyImageView(device, view, pAlloc);
}

VKAPI_ATTR VkResult VKAPI_CALL h_AllocateMemory(VkDevice device, const VkMemoryAllocateInfo* ai, const VkAllocationCallbacks* pAlloc,
                                                VkDeviceMemory* pMem) {
    DeviceData* d = dev_of(device);
    if (!d || !d->fwd->AllocateMemory) return VK_ERROR_EXTENSION_NOT_PRESENT;
    Globals& G = g();
    VkResult res = d->fwd->AllocateMemory(device, ai, pAlloc, pMem);
    if (!ai) return res;
    uint64_t now = mono_ns();
    guarded("vkAllocateMemory", [&] {
    if (res == VK_SUCCESS && pMem) {
        G.mem.on_alloc(d->index, ai->memoryTypeIndex, ai->allocationSize);
        std::lock_guard<std::mutex> lock(G.mu);
        G.mems[h64(*pMem)] = {d->index, ai->memoryTypeIndex, ai->allocationSize};
    }
    if (G.mem_alloc_log.allow(now)) {
        LineBuf<768> b;
        b.add("MEM_ALLOC dev=D%u mem=0x%llx size=%llu type=%u", d->index,
              static_cast<unsigned long long>(pMem ? h64(*pMem) : 0), static_cast<unsigned long long>(ai->allocationSize),
              ai->memoryTypeIndex);
        if (ai->memoryTypeIndex < d->mem_type_count) {
            b.add(" heap=%u props=%s", d->mem_type_heap[ai->memoryTypeIndex],
                  flags_str(d->mem_type_flags[ai->memoryTypeIndex], gen::enum_name_VkMemoryPropertyFlagBits).c_str());
        }
        const auto* fi = static_cast<const VkMemoryAllocateFlagsInfo*>(find_in_chain(ai->pNext, VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO));
        if (fi) b.add(" flags=%s devmask=0x%x", flags_str(fi->flags, gen::enum_name_VkMemoryAllocateFlagBits).c_str(), fi->deviceMask);
        else b.add(" flags=0");
        const auto* de = static_cast<const VkMemoryDedicatedAllocateInfo*>(find_in_chain(ai->pNext, VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO));
        if (de && de->image) {
            auto e = G.names.lookup(NK::Image, h64(de->image));
            if (e) b.add(" dedicated=image:%s", e->name.c_str());
            else b.add(" dedicated=image:0x%llx", static_cast<unsigned long long>(h64(de->image)));
        } else if (de && de->buffer) {
            b.add(" dedicated=buffer:0x%llx", static_cast<unsigned long long>(h64(de->buffer)));
        } else {
            b.add(" dedicated=-");
        }
        add_pnext(b, "pnext", ai->pNext);
        b.add(" res=%s", result_str(res).c_str());
        emit(b.c_str());
    }
    });
    tick(now);
    return res;
}

VKAPI_ATTR void VKAPI_CALL h_FreeMemory(VkDevice device, VkDeviceMemory mem, const VkAllocationCallbacks* pAlloc) {
    DeviceData* d = dev_of(device);
    if (!d || !d->fwd->FreeMemory) return;
    Globals& G = g();
    if (mem) {
        guarded("vkFreeMemory", [&] {
            Globals::MemRec r{};
            bool found = false;
            {
                std::lock_guard<std::mutex> lock(G.mu);
                auto it = G.mems.find(h64(mem));
                if (it != G.mems.end()) {
                    r = it->second;
                    found = true;
                    G.mems.erase(it);
                }
            }
            if (found) G.mem.on_free(r.dev, r.type, r.size);
        });
    }
    d->fwd->FreeMemory(device, mem, pAlloc);
}

void log_map(DeviceData* d, VkDeviceMemory mem, uint64_t offset, uint64_t size, uint32_t flags, const void* placed, bool v2,
             const void* ptr, VkResult res) {
    Globals& G = g();
    if (!G.mem_map_log.allow(mono_ns())) return;
    Globals::MemRec r{};
    {
        std::lock_guard<std::mutex> lock(G.mu);
        auto it = G.mems.find(h64(mem));
        if (it != G.mems.end()) r = it->second;
    }
    LineBuf<384> b;
    b.add("MEM_MAP dev=D%u api=%s mem=0x%llx type=%u offset=%llu size=", d->index, v2 ? "vkMapMemory2" : "vkMapMemory",
          static_cast<unsigned long long>(h64(mem)), r.type, static_cast<unsigned long long>(offset));
    if (size == VK_WHOLE_SIZE) b.add("whole");
    else b.add("%llu", static_cast<unsigned long long>(size));
    b.add(" flags=0x%x placed=", flags);
    if (placed) b.add("0x%llx", static_cast<unsigned long long>(h64(placed)));
    else b.add("-");
    b.add(" ptr=0x%llx res=%s", static_cast<unsigned long long>(h64(ptr)), result_str(res).c_str());
    emit(b.c_str());
}

VKAPI_ATTR VkResult VKAPI_CALL h_MapMemory(VkDevice device, VkDeviceMemory mem, VkDeviceSize offset, VkDeviceSize size,
                                           VkMemoryMapFlags flags, void** ppData) {
    DeviceData* d = dev_of(device);
    if (!d || !d->fwd->MapMemory) return VK_ERROR_EXTENSION_NOT_PRESENT;
    VkResult res = d->fwd->MapMemory(device, mem, offset, size, flags, ppData);
    log_map(d, mem, offset, size, flags, nullptr, false, res == VK_SUCCESS && ppData ? *ppData : nullptr, res);
    return res;
}

template <class Fn>
VkResult map2_impl(VkDevice device, const VkMemoryMapInfo* info, void** ppData, Fn next) {
    DeviceData* d = dev_of(device);
    if (!d || !next) return VK_ERROR_EXTENSION_NOT_PRESENT;
    VkResult res = next(device, info, ppData);
    if (info) {
        const auto* pl = static_cast<const VkMemoryMapPlacedInfoEXT*>(find_in_chain(info->pNext, VK_STRUCTURE_TYPE_MEMORY_MAP_PLACED_INFO_EXT));
        log_map(d, info->memory, info->offset, info->size, info->flags, pl ? pl->pPlacedAddress : nullptr, true,
                res == VK_SUCCESS && ppData ? *ppData : nullptr, res);
    }
    return res;
}
VKAPI_ATTR VkResult VKAPI_CALL h_MapMemory2(VkDevice device, const VkMemoryMapInfo* info, void** ppData) {
    DeviceData* d = dev_of(device);
    return map2_impl(device, info, ppData, d ? d->fwd->MapMemory2 : nullptr);
}
VKAPI_ATTR VkResult VKAPI_CALL h_MapMemory2KHR(VkDevice device, const VkMemoryMapInfo* info, void** ppData) {
    DeviceData* d = dev_of(device);
    return map2_impl(device, info, ppData, d ? d->fwd->MapMemory2KHR : nullptr);
}

// Short name of a layer-tracked object, or "" .
Str known_name(VkObjectType t, uint64_t h) {
    Str o;
    std::optional<NameTable::Entry> e;
    switch (t) {
        case VK_OBJECT_TYPE_SEMAPHORE: e = g().names.lookup(NK::Semaphore, h); break;
        case VK_OBJECT_TYPE_FENCE: e = g().names.lookup(NK::Fence, h); break;
        case VK_OBJECT_TYPE_SWAPCHAIN_KHR: e = g().names.lookup(NK::Swapchain, h); break;
        case VK_OBJECT_TYPE_IMAGE: e = g().names.lookup(NK::Image, h); break;
        case VK_OBJECT_TYPE_QUEUE: e = g().names.lookup(NK::Queue, h); break;
        default: break;
    }
    if (e) std::snprintf(o.s, sizeof o.s, "%s", e->name.c_str());
    return o;
}

VKAPI_ATTR VkResult VKAPI_CALL h_SetDebugUtilsObjectNameEXT(VkDevice device, const VkDebugUtilsObjectNameInfoEXT* info) {
    DeviceData* d = dev_of(device);
    if (!d || !d->fwd->SetDebugUtilsObjectNameEXT) return VK_ERROR_EXTENSION_NOT_PRESENT;
    VkResult res = d->fwd->SetDebugUtilsObjectNameEXT(device, info);
    if (info) guarded("vkSetDebugUtilsObjectNameEXT", [&] {
        LineBuf<384> b;
        b.add("DEBUG_NAME type=%s handle=0x%llx", enum_str(gen::enum_name_VkObjectType, static_cast<int64_t>(info->objectType), "VK_OBJECT_TYPE_").c_str(),
              static_cast<unsigned long long>(info->objectHandle));
        Str k = known_name(info->objectType, info->objectHandle);
        if (k.s[0]) b.add(" as=%s", k.c_str());
        add_clean(b, "name", info->pObjectName);
        emit(b.c_str());
    });
    return res;
}

VKAPI_ATTR VkResult VKAPI_CALL h_DebugMarkerSetObjectNameEXT(VkDevice device, const VkDebugMarkerObjectNameInfoEXT* info) {
    DeviceData* d = dev_of(device);
    if (!d || !d->fwd->DebugMarkerSetObjectNameEXT) return VK_ERROR_EXTENSION_NOT_PRESENT;
    VkResult res = d->fwd->DebugMarkerSetObjectNameEXT(device, info);
    if (info) {
        LineBuf<384> b;
        b.add("DEBUG_NAME type=%s handle=0x%llx",
              enum_str(gen::enum_name_VkDebugReportObjectTypeEXT, static_cast<int64_t>(info->objectType), "VK_DEBUG_REPORT_OBJECT_TYPE_").c_str(),
              static_cast<unsigned long long>(info->object));
        add_clean(b, "name", info->pObjectName);
        emit(b.c_str());
    }
    return res;
}

}  // namespace
// =====================================================================================
// Command buffers: per-buffer summaries (always) and vkCmd* tracing (WDB_RECON_CMDS, frame window)
// =====================================================================================
namespace {

// Per-thread cache of the summary of the command buffer being recorded. A command buffer is
// externally synchronised, so updating its summary needs no lock; the generation guards erasure.
CmdSummary* sum(VkCommandBuffer cb) {
    thread_local SummaryCache cache;
    uint64_t h = h64(cb);
    uint64_t gen = g().cbs.generation();
    if (CmdSummary* p = cache.find(h, gen)) return p;
    CmdSummary* p = g().cbs.get(h);  // miss: one shard lock, may insert
    cache.put(h, gen, p);
    return p;
}

void cnt(VkCommandBuffer cb, uint32_t CmdSummary::*field, uint32_t n = 1) { sum(cb)->*field += n; }

void tgt(VkCommandBuffer cb, VkImage img, uint8_t kind) {
    if (!img) return;
    Globals& G = g();
    uint64_t h = h64(img);
    if (!G.tracked.maybe(h)) return;
    if (G.sc_images.maybe(h)) kind = static_cast<uint8_t>(kind | TK_Swapchain);
    sum(cb)->note_target(h, kind);
}

void note_copy(VkCommandBuffer cb, VkImage dst) {
    cnt(cb, &CmdSummary::copies);
    tgt(cb, dst, TK_CopyDst);
}
void note_blit(VkCommandBuffer cb, VkImage dst) {
    cnt(cb, &CmdSummary::blits);
    tgt(cb, dst, TK_BlitDst);
}
void note_clear_image(VkCommandBuffer cb, VkImage img) {
    cnt(cb, &CmdSummary::clears);
    tgt(cb, img, TK_Clear);
}

void note_image_barrier(VkCommandBuffer cb, VkImage img, VkImageLayout new_layout) {
    uint8_t k = TK_Barrier;
    if (new_layout == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR) k = static_cast<uint8_t>(k | TK_ToPresent);
    tgt(cb, img, k);
}

void note_barrier1(VkCommandBuffer cb, uint32_t mem, uint32_t buf, uint32_t img, const VkImageMemoryBarrier* imgs) {
    cnt(cb, &CmdSummary::barriers, mem + buf + img);
    for (uint32_t i = 0; i < img && imgs; ++i) note_image_barrier(cb, imgs[i].image, imgs[i].newLayout);
}

void note_barrier2(VkCommandBuffer cb, const VkDependencyInfo* dep) {
    if (!dep) return;
    cnt(cb, &CmdSummary::barriers, dep->memoryBarrierCount + dep->bufferMemoryBarrierCount + dep->imageMemoryBarrierCount);
    for (uint32_t i = 0; i < dep->imageMemoryBarrierCount && dep->pImageMemoryBarriers; ++i) {
        note_image_barrier(cb, dep->pImageMemoryBarriers[i].image, dep->pImageMemoryBarriers[i].newLayout);
    }
}

void note_rendering(VkCommandBuffer cb, const VkRenderingInfo* ri) {
    cnt(cb, &CmdSummary::renderings);
    Globals& G = g();
    if (!ri) return;
    for (uint32_t i = 0; i < ri->colorAttachmentCount && ri->pColorAttachments; ++i) {
        VkImageView v = ri->pColorAttachments[i].imageView;
        if (!v || !G.views.maybe(h64(v))) continue;
        uint64_t img = G.view_map.find(h64(v));  // lock-free
        if (img) {
            uint8_t k = TK_Rt;
            if (G.sc_images.maybe(img)) k = static_cast<uint8_t>(k | TK_Swapchain);
            sum(cb)->note_target(img, k);
        }
    }
}

// Declares a vkCmd* hook: runs BODY (counting), logs through the generated hook when inside the
// frame window, then forwards to the next layer. PARAMS / ARGS are parenthesised; the first
// parameter is always `commandBuffer`.
#define WDB_UNP(...) __VA_ARGS__
#define WDB_CMD_HOOK(NAME, PARAMS, ARGS, BODY)                                                                \
    VKAPI_ATTR void VKAPI_CALL h_##NAME PARAMS {                                                              \
        BODY                                                                                                  \
        if (gen::recon_cmd_logging_enabled()) gen::log_cmd_vk##NAME(gen::recon_log_sink(), WDB_UNP ARGS);     \
        const VkuDeviceDispatchTable* t_ = gen::recon_device_table(commandBuffer);                            \
        if (t_ && t_->NAME) t_->NAME(WDB_UNP ARGS);                                                           \
    }

#define DRAWN cnt(commandBuffer, &CmdSummary::draws);
#define DISPN cnt(commandBuffer, &CmdSummary::dispatches);

// ---- draws ----
WDB_CMD_HOOK(CmdDraw, (VkCommandBuffer commandBuffer, uint32_t vertexCount, uint32_t instanceCount, uint32_t firstVertex, uint32_t firstInstance),
             (commandBuffer, vertexCount, instanceCount, firstVertex, firstInstance), DRAWN)
WDB_CMD_HOOK(CmdDrawIndexed, (VkCommandBuffer commandBuffer, uint32_t indexCount, uint32_t instanceCount, uint32_t firstIndex, int32_t vertexOffset, uint32_t firstInstance),
             (commandBuffer, indexCount, instanceCount, firstIndex, vertexOffset, firstInstance), DRAWN)
WDB_CMD_HOOK(CmdDrawIndirect, (VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset, uint32_t drawCount, uint32_t stride),
             (commandBuffer, buffer, offset, drawCount, stride), DRAWN)
WDB_CMD_HOOK(CmdDrawIndexedIndirect, (VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset, uint32_t drawCount, uint32_t stride),
             (commandBuffer, buffer, offset, drawCount, stride), DRAWN)
WDB_CMD_HOOK(CmdDrawIndirectCount, (VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset, VkBuffer countBuffer, VkDeviceSize countBufferOffset, uint32_t maxDrawCount, uint32_t stride),
             (commandBuffer, buffer, offset, countBuffer, countBufferOffset, maxDrawCount, stride), DRAWN)
WDB_CMD_HOOK(CmdDrawIndirectCountKHR, (VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset, VkBuffer countBuffer, VkDeviceSize countBufferOffset, uint32_t maxDrawCount, uint32_t stride),
             (commandBuffer, buffer, offset, countBuffer, countBufferOffset, maxDrawCount, stride), DRAWN)
WDB_CMD_HOOK(CmdDrawIndexedIndirectCount, (VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset, VkBuffer countBuffer, VkDeviceSize countBufferOffset, uint32_t maxDrawCount, uint32_t stride),
             (commandBuffer, buffer, offset, countBuffer, countBufferOffset, maxDrawCount, stride), DRAWN)
WDB_CMD_HOOK(CmdDrawIndexedIndirectCountKHR, (VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset, VkBuffer countBuffer, VkDeviceSize countBufferOffset, uint32_t maxDrawCount, uint32_t stride),
             (commandBuffer, buffer, offset, countBuffer, countBufferOffset, maxDrawCount, stride), DRAWN)
WDB_CMD_HOOK(CmdDrawMeshTasksEXT, (VkCommandBuffer commandBuffer, uint32_t groupCountX, uint32_t groupCountY, uint32_t groupCountZ),
             (commandBuffer, groupCountX, groupCountY, groupCountZ), DRAWN)
WDB_CMD_HOOK(CmdDrawMeshTasksIndirectEXT, (VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset, uint32_t drawCount, uint32_t stride),
             (commandBuffer, buffer, offset, drawCount, stride), DRAWN)
WDB_CMD_HOOK(CmdDrawMeshTasksIndirectCountEXT, (VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset, VkBuffer countBuffer, VkDeviceSize countBufferOffset, uint32_t maxDrawCount, uint32_t stride),
             (commandBuffer, buffer, offset, countBuffer, countBufferOffset, maxDrawCount, stride), DRAWN)
WDB_CMD_HOOK(CmdDrawIndirectByteCountEXT, (VkCommandBuffer commandBuffer, uint32_t instanceCount, uint32_t firstInstance, VkBuffer counterBuffer, VkDeviceSize counterBufferOffset, uint32_t counterOffset, uint32_t vertexStride),
             (commandBuffer, instanceCount, firstInstance, counterBuffer, counterBufferOffset, counterOffset, vertexStride), DRAWN)

// ---- dispatches ----
WDB_CMD_HOOK(CmdDispatch, (VkCommandBuffer commandBuffer, uint32_t groupCountX, uint32_t groupCountY, uint32_t groupCountZ),
             (commandBuffer, groupCountX, groupCountY, groupCountZ), DISPN)
WDB_CMD_HOOK(CmdDispatchBase, (VkCommandBuffer commandBuffer, uint32_t baseGroupX, uint32_t baseGroupY, uint32_t baseGroupZ, uint32_t groupCountX, uint32_t groupCountY, uint32_t groupCountZ),
             (commandBuffer, baseGroupX, baseGroupY, baseGroupZ, groupCountX, groupCountY, groupCountZ), DISPN)
WDB_CMD_HOOK(CmdDispatchBaseKHR, (VkCommandBuffer commandBuffer, uint32_t baseGroupX, uint32_t baseGroupY, uint32_t baseGroupZ, uint32_t groupCountX, uint32_t groupCountY, uint32_t groupCountZ),
             (commandBuffer, baseGroupX, baseGroupY, baseGroupZ, groupCountX, groupCountY, groupCountZ), DISPN)
WDB_CMD_HOOK(CmdDispatchIndirect, (VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset),
             (commandBuffer, buffer, offset), DISPN)

// ---- copies, blits, clears ----
WDB_CMD_HOOK(CmdCopyBuffer, (VkCommandBuffer commandBuffer, VkBuffer srcBuffer, VkBuffer dstBuffer, uint32_t regionCount, const VkBufferCopy* pRegions),
             (commandBuffer, srcBuffer, dstBuffer, regionCount, pRegions), cnt(commandBuffer, &CmdSummary::copies);)
WDB_CMD_HOOK(CmdCopyBuffer2, (VkCommandBuffer commandBuffer, const VkCopyBufferInfo2* pCopyBufferInfo),
             (commandBuffer, pCopyBufferInfo), cnt(commandBuffer, &CmdSummary::copies);)
WDB_CMD_HOOK(CmdCopyBuffer2KHR, (VkCommandBuffer commandBuffer, const VkCopyBufferInfo2* pCopyBufferInfo),
             (commandBuffer, pCopyBufferInfo), cnt(commandBuffer, &CmdSummary::copies);)
WDB_CMD_HOOK(CmdCopyImage, (VkCommandBuffer commandBuffer, VkImage srcImage, VkImageLayout srcImageLayout, VkImage dstImage, VkImageLayout dstImageLayout, uint32_t regionCount, const VkImageCopy* pRegions),
             (commandBuffer, srcImage, srcImageLayout, dstImage, dstImageLayout, regionCount, pRegions), note_copy(commandBuffer, dstImage);)
WDB_CMD_HOOK(CmdCopyImage2, (VkCommandBuffer commandBuffer, const VkCopyImageInfo2* pCopyImageInfo),
             (commandBuffer, pCopyImageInfo), note_copy(commandBuffer, pCopyImageInfo ? pCopyImageInfo->dstImage : VK_NULL_HANDLE);)
WDB_CMD_HOOK(CmdCopyImage2KHR, (VkCommandBuffer commandBuffer, const VkCopyImageInfo2* pCopyImageInfo),
             (commandBuffer, pCopyImageInfo), note_copy(commandBuffer, pCopyImageInfo ? pCopyImageInfo->dstImage : VK_NULL_HANDLE);)
WDB_CMD_HOOK(CmdCopyBufferToImage, (VkCommandBuffer commandBuffer, VkBuffer srcBuffer, VkImage dstImage, VkImageLayout dstImageLayout, uint32_t regionCount, const VkBufferImageCopy* pRegions),
             (commandBuffer, srcBuffer, dstImage, dstImageLayout, regionCount, pRegions), note_copy(commandBuffer, dstImage);)
WDB_CMD_HOOK(CmdCopyBufferToImage2, (VkCommandBuffer commandBuffer, const VkCopyBufferToImageInfo2* pCopyBufferToImageInfo),
             (commandBuffer, pCopyBufferToImageInfo), note_copy(commandBuffer, pCopyBufferToImageInfo ? pCopyBufferToImageInfo->dstImage : VK_NULL_HANDLE);)
WDB_CMD_HOOK(CmdCopyBufferToImage2KHR, (VkCommandBuffer commandBuffer, const VkCopyBufferToImageInfo2* pCopyBufferToImageInfo),
             (commandBuffer, pCopyBufferToImageInfo), note_copy(commandBuffer, pCopyBufferToImageInfo ? pCopyBufferToImageInfo->dstImage : VK_NULL_HANDLE);)
WDB_CMD_HOOK(CmdCopyImageToBuffer, (VkCommandBuffer commandBuffer, VkImage srcImage, VkImageLayout srcImageLayout, VkBuffer dstBuffer, uint32_t regionCount, const VkBufferImageCopy* pRegions),
             (commandBuffer, srcImage, srcImageLayout, dstBuffer, regionCount, pRegions), cnt(commandBuffer, &CmdSummary::copies);)
WDB_CMD_HOOK(CmdCopyImageToBuffer2, (VkCommandBuffer commandBuffer, const VkCopyImageToBufferInfo2* pCopyImageToBufferInfo),
             (commandBuffer, pCopyImageToBufferInfo), cnt(commandBuffer, &CmdSummary::copies);)
WDB_CMD_HOOK(CmdCopyImageToBuffer2KHR, (VkCommandBuffer commandBuffer, const VkCopyImageToBufferInfo2* pCopyImageToBufferInfo),
             (commandBuffer, pCopyImageToBufferInfo), cnt(commandBuffer, &CmdSummary::copies);)
WDB_CMD_HOOK(CmdResolveImage, (VkCommandBuffer commandBuffer, VkImage srcImage, VkImageLayout srcImageLayout, VkImage dstImage, VkImageLayout dstImageLayout, uint32_t regionCount, const VkImageResolve* pRegions),
             (commandBuffer, srcImage, srcImageLayout, dstImage, dstImageLayout, regionCount, pRegions), note_copy(commandBuffer, dstImage);)
WDB_CMD_HOOK(CmdResolveImage2, (VkCommandBuffer commandBuffer, const VkResolveImageInfo2* pResolveImageInfo),
             (commandBuffer, pResolveImageInfo), note_copy(commandBuffer, pResolveImageInfo ? pResolveImageInfo->dstImage : VK_NULL_HANDLE);)
WDB_CMD_HOOK(CmdResolveImage2KHR, (VkCommandBuffer commandBuffer, const VkResolveImageInfo2* pResolveImageInfo),
             (commandBuffer, pResolveImageInfo), note_copy(commandBuffer, pResolveImageInfo ? pResolveImageInfo->dstImage : VK_NULL_HANDLE);)
WDB_CMD_HOOK(CmdBlitImage, (VkCommandBuffer commandBuffer, VkImage srcImage, VkImageLayout srcImageLayout, VkImage dstImage, VkImageLayout dstImageLayout, uint32_t regionCount, const VkImageBlit* pRegions, VkFilter filter),
             (commandBuffer, srcImage, srcImageLayout, dstImage, dstImageLayout, regionCount, pRegions, filter), note_blit(commandBuffer, dstImage);)
WDB_CMD_HOOK(CmdBlitImage2, (VkCommandBuffer commandBuffer, const VkBlitImageInfo2* pBlitImageInfo),
             (commandBuffer, pBlitImageInfo), note_blit(commandBuffer, pBlitImageInfo ? pBlitImageInfo->dstImage : VK_NULL_HANDLE);)
WDB_CMD_HOOK(CmdBlitImage2KHR, (VkCommandBuffer commandBuffer, const VkBlitImageInfo2* pBlitImageInfo),
             (commandBuffer, pBlitImageInfo), note_blit(commandBuffer, pBlitImageInfo ? pBlitImageInfo->dstImage : VK_NULL_HANDLE);)
WDB_CMD_HOOK(CmdClearColorImage, (VkCommandBuffer commandBuffer, VkImage image, VkImageLayout imageLayout, const VkClearColorValue* pColor, uint32_t rangeCount, const VkImageSubresourceRange* pRanges),
             (commandBuffer, image, imageLayout, pColor, rangeCount, pRanges), note_clear_image(commandBuffer, image);)
WDB_CMD_HOOK(CmdClearAttachments, (VkCommandBuffer commandBuffer, uint32_t attachmentCount, const VkClearAttachment* pAttachments, uint32_t rectCount, const VkClearRect* pRects),
             (commandBuffer, attachmentCount, pAttachments, rectCount, pRects), cnt(commandBuffer, &CmdSummary::clears);)

// ---- barriers, rendering ----
WDB_CMD_HOOK(CmdPipelineBarrier, (VkCommandBuffer commandBuffer, VkPipelineStageFlags srcStageMask, VkPipelineStageFlags dstStageMask, VkDependencyFlags dependencyFlags, uint32_t memoryBarrierCount, const VkMemoryBarrier* pMemoryBarriers, uint32_t bufferMemoryBarrierCount, const VkBufferMemoryBarrier* pBufferMemoryBarriers, uint32_t imageMemoryBarrierCount, const VkImageMemoryBarrier* pImageMemoryBarriers),
             (commandBuffer, srcStageMask, dstStageMask, dependencyFlags, memoryBarrierCount, pMemoryBarriers, bufferMemoryBarrierCount, pBufferMemoryBarriers, imageMemoryBarrierCount, pImageMemoryBarriers),
             note_barrier1(commandBuffer, memoryBarrierCount, bufferMemoryBarrierCount, imageMemoryBarrierCount, pImageMemoryBarriers);)
WDB_CMD_HOOK(CmdPipelineBarrier2, (VkCommandBuffer commandBuffer, const VkDependencyInfo* pDependencyInfo),
             (commandBuffer, pDependencyInfo), note_barrier2(commandBuffer, pDependencyInfo);)
WDB_CMD_HOOK(CmdPipelineBarrier2KHR, (VkCommandBuffer commandBuffer, const VkDependencyInfo* pDependencyInfo),
             (commandBuffer, pDependencyInfo), note_barrier2(commandBuffer, pDependencyInfo);)
WDB_CMD_HOOK(CmdBeginRendering, (VkCommandBuffer commandBuffer, const VkRenderingInfo* pRenderingInfo),
             (commandBuffer, pRenderingInfo), note_rendering(commandBuffer, pRenderingInfo);)
WDB_CMD_HOOK(CmdBeginRenderingKHR, (VkCommandBuffer commandBuffer, const VkRenderingInfo* pRenderingInfo),
             (commandBuffer, pRenderingInfo), note_rendering(commandBuffer, pRenderingInfo);)
WDB_CMD_HOOK(CmdBeginRenderPass, (VkCommandBuffer commandBuffer, const VkRenderPassBeginInfo* pRenderPassBegin, VkSubpassContents contents),
             (commandBuffer, pRenderPassBegin, contents), cnt(commandBuffer, &CmdSummary::renderings);)
WDB_CMD_HOOK(CmdBeginRenderPass2, (VkCommandBuffer commandBuffer, const VkRenderPassBeginInfo* pRenderPassBegin, const VkSubpassBeginInfo* pSubpassBeginInfo),
             (commandBuffer, pRenderPassBegin, pSubpassBeginInfo), cnt(commandBuffer, &CmdSummary::renderings);)
WDB_CMD_HOOK(CmdBeginRenderPass2KHR, (VkCommandBuffer commandBuffer, const VkRenderPassBeginInfo* pRenderPassBegin, const VkSubpassBeginInfo* pSubpassBeginInfo),
             (commandBuffer, pRenderPassBegin, pSubpassBeginInfo), cnt(commandBuffer, &CmdSummary::renderings);)

// ---- command buffer lifecycle ----
VKAPI_ATTR VkResult VKAPI_CALL h_AllocateCommandBuffers(VkDevice device, const VkCommandBufferAllocateInfo* pInfo, VkCommandBuffer* pCbs) {
    DeviceData* d = dev_of(device);
    if (!d || !d->fwd->AllocateCommandBuffers) return VK_ERROR_EXTENSION_NOT_PRESENT;
    VkResult res = d->fwd->AllocateCommandBuffers(device, pInfo, pCbs);
    if (res == VK_SUCCESS && pInfo && pCbs) {
        // A layer above may allocate command buffers of its own through us and never give them the loader's dispatch
        // pointer (the low_latency_layer does, for its timestamp queries). Our command hooks find the device by that
        // pointer, so without it they answered VK_ERROR_EXTENSION_NOT_PRESENT and the game lost its device at the first
        // submit (2026-12-14). The loader writes the same value for the application's own buffers, so this is harmless.
        if (d->set_loader_data) {
            for (uint32_t i = 0; i < pInfo->commandBufferCount; ++i) {
                if (pCbs[i] && dispatch_key(pCbs[i]) != dispatch_key(device)) d->set_loader_data(device, pCbs[i]);
            }
        }
        guarded("vkAllocateCommandBuffers", [&] {
            for (uint32_t i = 0; i < pInfo->commandBufferCount; ++i) {
                g().cbs.with(h64(pCbs[i]), [&](CmdSummary& s) { s.pool = h64(pInfo->commandPool); });
            }
        });
    }
    return res;
}

VKAPI_ATTR void VKAPI_CALL h_FreeCommandBuffers(VkDevice device, VkCommandPool pool, uint32_t n, const VkCommandBuffer* pCbs) {
    DeviceData* d = dev_of(device);
    if (!d || !d->fwd->FreeCommandBuffers) return;
    for (uint32_t i = 0; i < n && pCbs; ++i) g().cbs.erase(h64(pCbs[i]));
    d->fwd->FreeCommandBuffers(device, pool, n, pCbs);
}

VKAPI_ATTR void VKAPI_CALL h_DestroyCommandPool(VkDevice device, VkCommandPool pool, const VkAllocationCallbacks* pAlloc) {
    DeviceData* d = dev_of(device);
    if (!d || !d->fwd->DestroyCommandPool) return;
    if (pool) guarded("vkDestroyCommandPool", [&] { g().cbs.erase_pool(h64(pool)); });
    d->fwd->DestroyCommandPool(device, pool, pAlloc);
}

VKAPI_ATTR VkResult VKAPI_CALL h_BeginCommandBuffer(VkCommandBuffer cb, const VkCommandBufferBeginInfo* pInfo) {
    const VkuDeviceDispatchTable* t = gen::recon_device_table(cb);
    if (!t || !t->BeginCommandBuffer) return VK_ERROR_EXTENSION_NOT_PRESENT;
    g().cbs.begin(h64(cb));
    return t->BeginCommandBuffer(cb, pInfo);
}

VKAPI_ATTR VkResult VKAPI_CALL h_EndCommandBuffer(VkCommandBuffer cb) {
    const VkuDeviceDispatchTable* t = gen::recon_device_table(cb);
    if (!t || !t->EndCommandBuffer) return VK_ERROR_EXTENSION_NOT_PRESENT;
    Globals& G = g();
    if (G.cmdbuf_mode == CmdbufMode::Off) return t->EndCommandBuffer(cb);
    const CmdSummary s = *sum(cb);  // recording is externally synchronised: no lock needed
    // Stage 1, lock-free: targets are only ever stored for Bloom-positive images. Stage 2: ONE locked lookup of
    // all of them settles false positives and destroyed images and yields the names for the line.
    NameTable::Entry ents[CmdSummary::kMaxTargets];
    bool found[CmdSummary::kMaxTargets] = {};
    uint64_t handles[CmdSummary::kMaxTargets];
    for (int i = 0; i < s.ntargets; ++i) handles[i] = s.targets[i].image;
    if (s.ntargets) G.names.lookup_many(NK::Image, handles, static_cast<size_t>(s.ntargets), ents, found);
    auto tracked = [&](uint64_t im) {
        for (int i = 0; i < s.ntargets; ++i) {
            if (handles[i] == im) return found[i];
        }
        return false;
    };
    if (!should_log_cmdbuf(G.cmdbuf_mode, G.window.contains(G.frame.load(std::memory_order_relaxed)),
                           writes_tracked(s, tracked))) {
        return t->EndCommandBuffer(cb);
    }
    LineBuf<768> b;
    b.add("CMDBUF cb=0x%llx rec=%llu draws=%u dispatches=%u copies=%u blits=%u clears=%u barriers=%u renderings=%u",
          static_cast<unsigned long long>(h64(cb)), static_cast<unsigned long long>(s.rec), s.draws, s.dispatches, s.copies,
          s.blits, s.clears, s.barriers, s.renderings);
    b.add(" targets=");
    bool any = false, sc = false;
    for (int i = 0; i < s.ntargets; ++i) {
        if (!found[i]) continue;  // Bloom false positive or already destroyed
        b.add("%s%s:", any ? "," : "", ents[i].name.c_str());
        add_kinds(b, s.targets[i].kinds);
        any = true;
        sc = sc || (ents[i].flags & 1u);
    }
    if (!any) b.add("-");
    b.add(" dropped=%u sc_touch=%d", s.dropped_targets, sc ? 1 : 0);
    emit(b.c_str());
    return t->EndCommandBuffer(cb);
}

}  // namespace
// =====================================================================================
// Intercept tables, init
// =====================================================================================
namespace {

struct InterceptEntry {
    const char* name;
    PFN_vkVoidFunction fn;
};
#define WDB_ICPT(n) {"vk" #n, WDB_ENTRY(h_##n)}  // ruling 47: the entry trampoline (common/sigdefer.h)

const InterceptEntry kInstanceIntercepts[] = {
    WDB_ICPT(EnumeratePhysicalDevices),
    WDB_ICPT(EnumeratePhysicalDeviceGroups),
    WDB_ICPT(EnumeratePhysicalDeviceGroupsKHR),
    WDB_ICPT(EnumerateDeviceExtensionProperties),
    WDB_ICPT(GetPhysicalDeviceFeatures),
    WDB_ICPT(GetPhysicalDeviceFeatures2),
    WDB_ICPT(GetPhysicalDeviceFeatures2KHR),
    // surface queries (logged only; intercepted only when the next layer exposes them)
    WDB_ICPT(GetPhysicalDeviceSurfaceCapabilitiesKHR),
    WDB_ICPT(GetPhysicalDeviceSurfaceCapabilities2KHR),
    WDB_ICPT(GetPhysicalDeviceSurfacePresentModesKHR),
};

// Only while WDB_BUDGET_PCT is set (recon mode): without it recon does not touch the memory properties.
const InterceptEntry kBudgetIntercepts[] = {
    WDB_ICPT(GetPhysicalDeviceMemoryProperties),
    WDB_ICPT(GetPhysicalDeviceMemoryProperties2),
    WDB_ICPT(GetPhysicalDeviceMemoryProperties2KHR),
};

const InterceptEntry kDeviceIntercepts[] = {
    // queues, sync
    WDB_ICPT(GetDeviceQueue), WDB_ICPT(GetDeviceQueue2), WDB_ICPT(CreateSemaphore), WDB_ICPT(DestroySemaphore),
    WDB_ICPT(CreateFence), WDB_ICPT(DestroyFence), WDB_ICPT(QueueSubmit), WDB_ICPT(QueueSubmit2), WDB_ICPT(QueueSubmit2KHR),
    WDB_ICPT(QueueBindSparse), WDB_ICPT(QueueWaitIdle), WDB_ICPT(DeviceWaitIdle), WDB_ICPT(SignalSemaphore),
    WDB_ICPT(SignalSemaphoreKHR), WDB_ICPT(WaitSemaphores), WDB_ICPT(WaitSemaphoresKHR), WDB_ICPT(GetSemaphoreCounterValue),
    WDB_ICPT(GetSemaphoreCounterValueKHR), WDB_ICPT(WaitForFences),
    // presentation
    WDB_ICPT(CreateSwapchainKHR), WDB_ICPT(DestroySwapchainKHR), WDB_ICPT(GetSwapchainImagesKHR),
    WDB_ICPT(AcquireNextImageKHR), WDB_ICPT(AcquireNextImage2KHR), WDB_ICPT(QueuePresentKHR),
    // resources
    WDB_ICPT(CreateImage), WDB_ICPT(DestroyImage), WDB_ICPT(CreateImageView), WDB_ICPT(DestroyImageView),
    WDB_ICPT(AllocateMemory), WDB_ICPT(FreeMemory), WDB_ICPT(MapMemory), WDB_ICPT(MapMemory2), WDB_ICPT(MapMemory2KHR),
    WDB_ICPT(SetDebugUtilsObjectNameEXT), WDB_ICPT(DebugMarkerSetObjectNameEXT),
    // command buffers
    WDB_ICPT(AllocateCommandBuffers), WDB_ICPT(FreeCommandBuffers), WDB_ICPT(DestroyCommandPool),
    WDB_ICPT(BeginCommandBuffer), WDB_ICPT(EndCommandBuffer),
    // vkCmd* that feed the per-command-buffer summary
    WDB_ICPT(CmdDraw), WDB_ICPT(CmdDrawIndexed), WDB_ICPT(CmdDrawIndirect), WDB_ICPT(CmdDrawIndexedIndirect),
    WDB_ICPT(CmdDrawIndirectCount), WDB_ICPT(CmdDrawIndirectCountKHR), WDB_ICPT(CmdDrawIndexedIndirectCount),
    WDB_ICPT(CmdDrawIndexedIndirectCountKHR), WDB_ICPT(CmdDrawMeshTasksEXT), WDB_ICPT(CmdDrawMeshTasksIndirectEXT),
    WDB_ICPT(CmdDrawMeshTasksIndirectCountEXT), WDB_ICPT(CmdDrawIndirectByteCountEXT), WDB_ICPT(CmdDispatch),
    WDB_ICPT(CmdDispatchBase), WDB_ICPT(CmdDispatchBaseKHR), WDB_ICPT(CmdDispatchIndirect), WDB_ICPT(CmdCopyBuffer),
    WDB_ICPT(CmdCopyBuffer2), WDB_ICPT(CmdCopyBuffer2KHR), WDB_ICPT(CmdCopyImage), WDB_ICPT(CmdCopyImage2),
    WDB_ICPT(CmdCopyImage2KHR), WDB_ICPT(CmdCopyBufferToImage), WDB_ICPT(CmdCopyBufferToImage2),
    WDB_ICPT(CmdCopyBufferToImage2KHR), WDB_ICPT(CmdCopyImageToBuffer), WDB_ICPT(CmdCopyImageToBuffer2),
    WDB_ICPT(CmdCopyImageToBuffer2KHR), WDB_ICPT(CmdResolveImage), WDB_ICPT(CmdResolveImage2), WDB_ICPT(CmdResolveImage2KHR),
    WDB_ICPT(CmdBlitImage), WDB_ICPT(CmdBlitImage2), WDB_ICPT(CmdBlitImage2KHR), WDB_ICPT(CmdClearColorImage),
    WDB_ICPT(CmdClearAttachments), WDB_ICPT(CmdPipelineBarrier), WDB_ICPT(CmdPipelineBarrier2),
    WDB_ICPT(CmdPipelineBarrier2KHR), WDB_ICPT(CmdBeginRendering), WDB_ICPT(CmdBeginRenderingKHR),
    WDB_ICPT(CmdBeginRenderPass), WDB_ICPT(CmdBeginRenderPass2), WDB_ICPT(CmdBeginRenderPass2KHR),
};

std::string lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

}  // namespace

void init(const Config& cfg) {
    Globals& G = g();
    std::string mode = lower(cfg.get_string("WDB_MODE"));
    const std::optional<Mode> m = parse_mode(mode);
    // Mirror and afr (the mirror bring-up plus AFR) run recon only as an overlay (WDB_RECON=1): recon then forwards
    // through the mirror front, so the log shows what the application sees.
    const bool mirror_like = m && (*m == Mode::Mirror || *m == Mode::Afr);
    G.on = m.has_value() && (!mirror_like || cfg.get_bool("WDB_RECON", false));
    if (!G.on) {
        WDB_LOG_INFO("recon: WDB_MODE=%s%s, recon intercepts not installed (pass-through)", mode.c_str(), mirror_like ? " without WDB_RECON=1" : "");
        return;
    }
    G.hide = make_hide_set(cfg.get_list("WDB_HIDE"));
    for (const std::string& u : G.hide.unknown) {
        WDB_LOG_WARN("recon: WDB_HIDE token '%s' is not a known extension, 'policy' or 'sparse'; hiding it anyway", u.c_str());
    }
    G.cmds = cfg.get_bool("WDB_RECON_CMDS", false);
    G.window = FrameWindow::from(cfg.get_range("WDB_RECON_FRAMES"));
    if (G.cmds && !G.window.has) {
        WDB_LOG_WARN("recon: WDB_RECON_CMDS=1 but WDB_RECON_FRAMES is unset or malformed; vkCmd* tracing stays off (set e.g. WDB_RECON_FRAMES=300-302)");
    }
    bool mode_ok = true;
    G.cmdbuf_mode = parse_cmdbuf_mode(cfg.get_string("WDB_RECON_CMDBUF"), &mode_ok);
    if (!mode_ok) {
        WDB_LOG_WARN("recon: WDB_RECON_CMDBUF='%s' is not interesting|all|off; using interesting", cfg.get_string("WDB_RECON_CMDBUF").c_str());
    }
    std::optional<int64_t> sf = cfg.get_int("WDB_RECON_SUBMIT_FRAMES");
    if (sf && *sf >= 0) {
        G.submit_frames = static_cast<uint64_t>(*sf);
    } else if (cfg.is_set("WDB_RECON_SUBMIT_FRAMES") && !cfg.get_string("WDB_RECON_SUBMIT_FRAMES").empty()) {
        WDB_LOG_WARN("recon: WDB_RECON_SUBMIT_FRAMES='%s' is not a non-negative integer; using %llu",
                     cfg.get_string("WDB_RECON_SUBMIT_FRAMES").c_str(), static_cast<unsigned long long>(G.submit_frames));
    }
    G.probes = cfg.get_list("WDB_PROBE");
    LineBuf<1024> b;
    b.add("RECON enabled=1 cmds=%d cmdbuf=%s submit_frames=%llu frames=", G.cmds ? 1 : 0, to_string(G.cmdbuf_mode),
          static_cast<unsigned long long>(G.submit_frames));
    if (G.window.has) b.add("%llu-%llu", static_cast<unsigned long long>(G.window.first), static_cast<unsigned long long>(G.window.last));
    else b.add("-");
    b.add(" hide_policy=%d hide_sparse=%d hide=", G.hide.policy ? 1 : 0, G.hide.sparse ? 1 : 0);
    for (size_t i = 0; i < G.hide.exts.size(); ++i) b.add("%s%s", i ? "," : "", G.hide.exts[i].c_str());
    if (G.hide.exts.empty()) b.add("-");
    b.add(" probes=");
    for (size_t i = 0; i < G.probes.size(); ++i) b.add("%s%s", i ? "," : "", G.probes[i].c_str());
    if (G.probes.empty()) b.add("-");
    emit(b.c_str());
    // WDB_BUDGET_PCT: honoured only when set explicitly, and not under the mirror overlay (mirror scales it itself).
    if (!mirror_like && cfg.is_set("WDB_BUDGET_PCT") && !cfg.get_string("WDB_BUDGET_PCT").empty()) {
        if (std::optional<uint32_t> pct = mirror::explicit_budget_pct(cfg.get_int("WDB_BUDGET_PCT"))) {
            G.budget_pct = *pct;
            WDB_LOG_INFO("BUDGET src=config pct=%u (heap sizes and VK_EXT_memory_budget shown to the application are scaled to %u%%)", G.budget_pct, G.budget_pct);
        } else {
            WDB_LOG_WARN("recon: WDB_BUDGET_PCT='%s' is not an integer in 1..100; the memory budget is not scaled", cfg.get_string("WDB_BUDGET_PCT").c_str());
        }
    }
}

bool enabled() { return g().on; }
uint32_t budget_pct() { return g().budget_pct; }

PFN_vkVoidFunction find_instance_intercept(const char* name) {
    if (!name || !g().on) return nullptr;
    for (const auto& e : kInstanceIntercepts) {
        if (!std::strcmp(e.name, name)) return e.fn;
    }
    if (g().budget_pct) {
        for (const auto& e : kBudgetIntercepts) {
            if (!std::strcmp(e.name, name)) return e.fn;
        }
    }
    return nullptr;
}

PFN_vkVoidFunction find_device_intercept(const char* name) {
    if (!name || !g().on) return nullptr;
    for (const auto& e : kDeviceIntercepts) {
        if (!std::strcmp(e.name, name)) return e.fn;
    }
    if (g().cmds && !std::strncmp(name, "vkCmd", 5)) return gen::find_cmd_intercept(name);
    return nullptr;
}

}  // namespace wdb::recon

// ---- hooks required by the generated vkCmd* intercepts (recon_cmds.h, "integration contract") ----
namespace wdb::gen {

bool recon_cmd_logging_enabled() {
    const auto& G = recon::g();
    return G.cmds && G.window.contains(G.frame.load(std::memory_order_relaxed));
}

LogFn recon_log_sink() {
    return [](const char* line) {
        WDB_LOG_INFO("CMD frame=%llu %s", static_cast<unsigned long long>(recon::g().frame.load(std::memory_order_relaxed)), line);
    };
}

const VkuDeviceDispatchTable* recon_device_table(VkCommandBuffer cb) {
    DeviceData* d = cb ? find_device(dispatch_key(cb)) : nullptr;
    return d ? d->fwd : nullptr;
}

}  // namespace wdb::gen
