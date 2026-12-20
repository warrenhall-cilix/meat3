// Chaos exec (docs/CHAOS_EXEC.md 3.1): the per-instance pair and the per-device state of a mismatched pair that executes. Built by
// hetero.cpp; null outside hetero, so nothing here costs anything there (H13).
#pragma once

#include <vulkan/vulkan.h>
#include <vulkan/utility/vk_dispatch_table.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "layer/hide.h"
#include "layer/mirror/chaos.h"
#include "layer/mirror/hetero.h"

namespace wdb {
struct InstanceData;
}

namespace wdb::mirror {
struct InstanceState;
struct MDev;
}  // namespace wdb::mirror

namespace wdb::mirror::hetero {

// One per InstanceState (st->pair), null unless IcdBringup::hetero.
struct HeteroPair {
    bool same_driver = false;     // driverID equal, and driverUUID equal when both report one
    bool b_icd_other = false;     // B's ICD object is not A's (H2)
    bool replay_allowed = false;  // same_driver && both report bufferDeviceAddressCaptureReplay (H7, H11)
    bool xreplay = false;         // ruling 42: WDB_TEST_XREPLAY=probe and every condition of xreplay_refusal holds
    const char* xreplay_skip = "off";  // xreplay_refusal's reason when not (nullptr when xreplay)
    MemTypeMap mem;               // H5
    QueueMap queues;              // H6
    std::vector<QFam> a_fams, b_fams;
    VkPhysicalDeviceMemoryProperties a_mem{}, b_mem{};  // real tables (a_mem not budget-scaled)
    VkPhysicalDeviceProperties a_props{}, b_props{};    // 1.0 properties of both (b_props: what B is asked for VkPhysicalDeviceProperties)
    VkPhysicalDeviceLimits limits{};                    // merged (section 4)
    uint32_t api_version = 0;                           // min(A, B)
    std::vector<VkExtensionProperties> a_exts, b_exts;  // the devices' own lists
    std::vector<std::string> b_ext_names;
    std::vector<std::string> shown;                     // device extensions the application sees (after the mirror's own filter)
    HideSet hide;  // mirror_hide_set() + A extensions B lacks + kHeteroHiddenExts + I11 + eq-unmergeable (3.3.1)
    SubgroupInfo sg_a, sg_b;
    bool b_sg_control = false;   // B reports subgroupSizeControl
    VkShaderStageFlags b_sg_required_stages = 0;  // B's requiredSubgroupSizeStages (3.3.5)
    std::string unmerged;        // "Struct.member,..." left at A's value (MIRROR_CHAOS_INTERSECT unmerged=)
    std::string nonpow2;
    uint32_t limits_changed = 0, hidden_b_missing = 0, hidden_unmergeable = 0;
    // How B is asked (B's private instance, below the loader)
    VkPhysicalDevice b_phys = VK_NULL_HANDLE;
    uint32_t b_instance_api = VK_API_VERSION_1_0;
    PFN_vkGetPhysicalDeviceFeatures b_features1 = nullptr;
    PFN_vkGetPhysicalDeviceFeatures2 b_features2 = nullptr;
    PFN_vkGetPhysicalDeviceProperties2 b_props2 = nullptr;
    PFN_vkGetPhysicalDeviceFormatProperties b_fmt = nullptr;
    PFN_vkGetPhysicalDeviceFormatProperties2 b_fmt2 = nullptr;
    PFN_vkGetPhysicalDeviceImageFormatProperties b_ifmt = nullptr;
    PFN_vkGetPhysicalDeviceImageFormatProperties2 b_ifmt2 = nullptr;
    bool b_has(const char* ext) const;
};

// One per MDev (md->hetero, owned; MirrorDevice::hetero is the same pointer), null unless md->report.caps.hetero. Freed only where
// the MDev itself is freed (it leaks with a leaked MDev: critique 13).
struct HeteroDev {
    const HeteroPair* pair = nullptr;
    struct Slot {
        uint32_t a_family = 0, a_index = 0;
        QSlot b;
        bool shared = false;
    };
    std::vector<Slot> slots;  // every (A family, A index) the application created, decided at device creation
    uint64_t cap_bytes = 0;   // WDB_TEST_CHAOS_B_MAX_MB << 20 (3.8.3)
    uint64_t cap_mb = 0;
    std::mutex mu;            // b_alloc
    std::unordered_map<uint64_t, uint64_t> b_alloc;  // B VkDeviceMemory -> bytes (every B allocation the layer makes)
    std::atomic<uint64_t> b_bytes{0}, b_peak{0}, b_allocs{0};
    std::atomic<uint64_t> reqs_merged{0}, reqs_differ{0};
    mutable std::atomic<uint64_t> sg_forced{0}, sg_unforced{0};
    mutable std::atomic<uint64_t> family_rewrites{0}, family_unmapped{0};  // counted by the generated code's hooks (const access)
    std::atomic<bool> budget_logged{false};
    VkDeviceSize atom = 1;    // max(A, B) nonCoherentAtomSize
    bool sg_force = false;    // 3.3.5: B was created with subgroupSizeControl; hetero_stage forces A's size where B allows it
    // 3.4.1: each device's own requirement size of a resource whose sizes differ and that prefers or requires a dedicated allocation
    // on either side (keyed by the wrapper; taken by the dedicated allocation that names it).
    struct ResSizes {
        uint64_t size[2] = {0, 0};
        bool requires_[2] = {false, false};
    };
    std::mutex res_mu;
    std::unordered_map<const void*, ResSizes> res;
    std::atomic<uint32_t> reqs_logged{0};
    // 3.6.7: per timeline semaphore wrapper, the largest value submitted to B as a signal (B's counter is asked as well)
    std::mutex tl_mu;
    std::unordered_map<const void*, uint64_t> b_signalled;
    const Slot* slot_of(uint32_t a_family, uint32_t a_index) const;
};

// ---- instance (instance.cpp) ---------------------------------------------------------------------------------------------
// Builds the pair once both physical devices are known; logs MIRROR_CHAOS_MAP (once per process) and MIRROR_CHAOS_INTERSECT. Null
// with *why set when the pair is not usable (pair_usable). Never throws.
std::unique_ptr<HeteroPair> build_pair(InstanceData& inst, InstanceState& st, std::string* why);
// The application's view (3.3): each takes A's answer already in place and narrows it.
void shown_extensions(const HeteroPair& p, std::vector<VkExtensionProperties>* kept);
void and_features1(const HeteroPair& p, VkPhysicalDeviceFeatures* f);
void and_features2(const HeteroPair& p, VkPhysicalDeviceFeatures2* f);
void merge_properties1(const HeteroPair& p, VkPhysicalDeviceProperties* props);
void merge_properties2(const HeteroPair& p, VkPhysicalDeviceProperties2* props);
void merge_format_properties(const HeteroPair& p, VkFormat f, VkFormatProperties* out);
void merge_format_properties2(const HeteroPair& p, VkFormat f, VkFormatProperties2* out);
VkResult merge_image_format_properties(const HeteroPair& p, VkResult ra, VkFormat f, VkImageType t, VkImageTiling tiling, VkImageUsageFlags u,
                                       VkImageCreateFlags fl, VkImageFormatProperties* out);
VkResult merge_image_format_properties2(const HeteroPair& p, VkResult ra, const VkPhysicalDeviceImageFormatInfo2* info, VkImageFormatProperties2* out);

// ---- device creation (device.cpp) ----------------------------------------------------------------------------------------
// B's create info: extensions of the intersection, feature structs B cannot be asked about dropped, queue infos mapped (H6), the
// subgroup size feature when it is forced (3.3.5). Arena-allocated through `c`; *created_queues is the "family:count,..." string.
struct BCreate {
    std::vector<VkDeviceQueueCreateInfo> queues;
    std::vector<float> prios;
    std::vector<const char*> exts;
    std::string queue_str;
    bool sg_force = false;  // 3.3.5: B is created with subgroupSizeControl and its stages get A's subgroup size
    VkPhysicalDeviceSubgroupSizeControlFeatures sg_feature{};
};
// `api`: the application's API version (core 1.3 subgroup size control, else VK_EXT_subgroup_size_control on B). Edits B's chain
// (arena copies) to enable subgroupSizeControl when it forces A's subgroup size (3.3.5).
bool plan_b_device(const HeteroPair& p, VkDeviceCreateInfo* app_b, uint32_t api, BCreate* out);
// B's copy of the device create chain drops a feature struct B cannot be asked about (3.6.3); logged once per sType.
bool b_chain_drop(const HeteroPair& p, const VkBaseInStructure* n);
HeteroDev* make_dev(const HeteroPair& p, const InstanceState& st, const std::vector<std::pair<uint32_t, uint32_t>>& app_queues, bool sg_force);
void log_device_b(const HeteroPair& p, const BCreate& b, bool created, VkResult vk, bool replay);

// ---- B's budget (3.8.3) ---------------------------------------------------------------------------------------------------
// Before a B allocation of `size` bytes the layer makes: false = refused (B degraded with chaos_b_budget before the driver is asked).
// No-op (true) without hetero.
bool b_alloc_admit(MDev& md, uint64_t size, const char* what);
void b_alloc_done(MDev& md, VkDeviceMemory mem, uint64_t size);
void b_alloc_free(MDev& md, VkDeviceMemory mem);
void log_budget(MDev& md, const char* why);
// " chaos_b_bytes=..." for MIRROR_STATS under hetero, "" otherwise.
std::string stats_fields(const MDev& md);

}  // namespace wdb::mirror::hetero
