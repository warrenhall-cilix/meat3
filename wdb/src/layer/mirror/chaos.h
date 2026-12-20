// Mirror mode, chaos mode (WDB_TEST_CHAOS=1), C1: the A/B difference report. Test-only.
// Line formats: docs/MIRROR_LOG_FORMAT.md (CHAOS_DIFF, CHAOS_DIFF_SUMMARY, CHAOS_DIFF_SKIPPED).
//
// B is a physical device that is not identical to A (the CPU's iGPU next to a discrete card). Once both physical devices are
// known, everything the later chaos work packages will have to bridge is queried from each side and every difference is
// logged once, so a first run on the real hardware gives data. Nothing here changes behaviour: the queries are
// instance-level (physical device) calls only, and no device is created.
//
// Split in three: pure diff functions on plain data (unit-tested), the Vulkan collector, and the logging. The collector takes
// the generated feature tables and the VkFormat namer as parameters, so this file links without src/generated/.
#pragma once

#include <vulkan/vulkan.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "generated/feature_names.h"
#include "layer/mirror/icd.h"

namespace wdb::mirror {

struct QueueFamilyInfo {
    uint32_t flags = 0, count = 0, timestamp_bits = 0;
    uint32_t gran_w = 0, gran_h = 0, gran_d = 0;  // minImageTransferGranularity
};
struct FormatCaps {
    int64_t format = 0;
    std::string name;
    uint32_t linear = 0, optimal = 0, buffer = 0;  // VkFormatProperties::{linear,optimal,buffer}TilingFeatures
    bool queried = true;  // false: the device's API version / extensions do not include the format, so it was not asked about (shown as n/a)
};
struct SubgroupInfo {
    bool has = false;  // VkPhysicalDeviceSubgroupProperties was filled
    uint32_t size = 0, stages = 0, ops = 0;
    bool has_control = false;  // VkPhysicalDeviceSubgroupSizeControlProperties was filled
    uint32_t min_size = 0, max_size = 0;
};

// What chaos mode learns about one physical device beyond DeviceIdentity (which already carries memory types, heaps and the
// compared limits).
struct ChaosDeviceInfo {
    std::vector<std::string> exts;
    std::map<std::string, uint32_t> features;  // "VkPhysicalDeviceVulkan12Features.bufferDeviceAddress" -> value; only non-zero values are kept
    uint32_t feature_structs_queried = 0;
    std::vector<QueueFamilyInfo> queues;
    SubgroupInfo subgroup;
    std::vector<FormatCaps> formats;
    std::vector<std::string> unqueried_structs;  // feature structs not asked about (the device lacks the version / extension); shown as n/a
    std::vector<std::string> skipped;  // "section:reason" for what could not be queried (reported as CHAOS_DIFF_SKIPPED)
};

struct ChaosRecord {
    std::string kind, name, a, b;
    bool dup = false;  // a promoted feature already reported through its VulkanNN struct: logged, not counted in the summary
};
struct ChaosCounts {
    uint32_t exts = 0, features = 0, queues = 0, mem_types = 0, heaps = 0, limits = 0, formats = 0;
};
struct ChaosDiff {
    std::vector<ChaosRecord> records;
    ChaosCounts counts;
};

// ---- what a device can be asked (pure, unit-tested) ------------------------------------------------------------------

// Is a feature struct queryable on a device? `requires_` is the generated gate (FeatureStructInfo::requires_): comma separated
// alternatives, a core version (VK_VERSION_1_2) or an extension name. VulkanNN structs are gated on min(instance API, device API);
// every other struct on its extension being in `exts`, or its promotion version being <= the device API. "" = always.
bool feature_struct_queryable(const char* struct_name, const char* requires_, uint32_t instance_api, uint32_t device_api, const std::vector<std::string>& exts);
// Extension formats: YCbCr needs 1.1 or VK_KHR_sampler_ycbcr_conversion; ASTC HDR 1.3 or VK_EXT_texture_compression_astc_hdr; 4444 and
// the 444 2-plane formats 1.3 or VK_EXT_4444_formats / VK_EXT_ycbcr_2plane_444_formats; A1B5G5R5 and A8 1.4 or VK_KHR_maintenance5;
// PVRTC VK_IMG_format_pvrtc. Core formats always.
bool format_queryable(int64_t format, uint32_t device_api, const std::vector<std::string>& exts);

// ---- pure diff functions (each appends to `out` and bumps its count) ----------------------------

void diff_exts(const ChaosDeviceInfo& a, const ChaosDeviceInfo& b, ChaosDiff* out);       // on A, missing on B
void diff_features(const ChaosDeviceInfo& a, const ChaosDeviceInfo& b, ChaosDiff* out);   // A=1, B=0
void diff_queues(const ChaosDeviceInfo& a, const ChaosDeviceInfo& b, ChaosDiff* out);     // by family index
void diff_mem(const DeviceIdentity& a, const DeviceIdentity& b, ChaosDiff* out);          // memory types and heaps, by index
void diff_limits(const DeviceIdentity& a, const DeviceIdentity& b, ChaosDiff* out);       // the compare_identity limits, by name
void diff_subgroup(const ChaosDeviceInfo& a, const ChaosDeviceInfo& b, ChaosDiff* out);   // counted under limits
void diff_formats(const ChaosDeviceInfo& a, const ChaosDeviceInfo& b, ChaosDiff* out);    // features A has and B lacks, per tiling
// bufferDeviceAddressCaptureReplay on each side: always one record (kind=bda_replay), not counted.
void note_bda_replay(const ChaosDeviceInfo& a, const ChaosDeviceInfo& b, ChaosDiff* out);
bool has_bda_replay(const ChaosDeviceInfo& d);
// All of the above, in the order of the summary line.
ChaosDiff diff_chaos(const DeviceIdentity& ida, const ChaosDeviceInfo& a, const DeviceIdentity& idb, const ChaosDeviceInfo& b);

std::string format_record(const ChaosRecord& r);     // "CHAOS_DIFF kind=<k> name=<n> a=<a> b=<b>" (without the log prefix)
std::string format_summary(const ChaosCounts& c);    // "CHAOS_DIFF_SUMMARY exts=N features=N queues=N mem_types=N heaps=N limits=N formats=N"
std::vector<int64_t> chaos_format_list();            // the VkFormat values queried: core range plus the common extension formats

// ---- collection and report ---------------------------------------------------------------------------------------

struct ChaosCollect {
    Props2 props2 = Props2::Auto;                          // which spelling of the 2-commands the side's instance allows
    const gen::FeatureStructInfo* features = nullptr;      // gen::kFeatureStructs
    size_t feature_count = 0;                              // gen::kFeatureStructCount
    const char* (*format_name)(int64_t) = nullptr;         // gen::enum_name_VkFormat
    uint32_t instance_api = VK_API_VERSION_1_0;            // the side's instance apiVersion (gates the VulkanNN feature structs)
};
// Queries one physical device through an instance-level GetInstanceProcAddr. False when even the queue-family query is
// unavailable. Sections that cannot be queried are named in out->skipped.
bool collect_chaos_info(PFN_vkGetInstanceProcAddr gipa, VkInstance inst, VkPhysicalDevice pd, const DeviceIdentity& id, const ChaosCollect& opt,
                        ChaosDeviceInfo* out);

struct ChaosSide {
    PFN_vkGetInstanceProcAddr gipa = nullptr;
    VkInstance inst = VK_NULL_HANDLE;
    VkPhysicalDevice pd = VK_NULL_HANDLE;
    const DeviceIdentity* id = nullptr;
    Props2 props2 = Props2::Auto;
    uint32_t instance_api = VK_API_VERSION_1_0;
};
// Collects both sides, diffs and logs (CHAOS_DIFF per item, then CHAOS_DIFF_SUMMARY). Returns the diff.
ChaosDiff chaos_report(const ChaosSide& a, const ChaosSide& b, const ChaosCollect& tables);
// The same from two snapshots already collected (what chaos_report ends with; unit-tested with synthetic snapshots).
ChaosDiff chaos_log_report(const DeviceIdentity& ida, const ChaosDeviceInfo& a, const DeviceIdentity& idb, const ChaosDeviceInfo& b);
void log_chaos_diff(const ChaosDiff& d, const ChaosDeviceInfo& a, const ChaosDeviceInfo& b);

// The report is written once per process (a game creates several instances, each would repeat several hundred lines). True for the
// first caller, false afterwards. With no argument the process-wide flag; tests pass their own.
bool claim_chaos_report(std::atomic<bool>* flag = nullptr);

// The decision at the end of bring-up under chaos (instance.cpp): the report (when this instance owns it). Chaos exec: a hetero B no
// longer ends here (the chaos_report_only fallback is retired, docs/CHAOS_EXEC.md 3.1); the caller builds the pair. The hooks are the
// ONLY calls it makes; nothing device-level is ever asked of B here (unit-tested with recording hooks).
struct ChaosHooks {
    std::function<void()> report;       // log the C1 report
    std::function<void()> tear_down_b;  // destroy B's private instance
};
struct ChaosGate {
    bool fall_back = false;  // end instance creation with MIRROR_FALLBACK reason/detail below
    std::string reason, detail;
};
ChaosGate chaos_after_bring_up(bool chaos, bool hetero, bool report_due, const std::string& diff, const ChaosHooks& hooks);

}  // namespace wdb::mirror
