// Hide policy: which extensions and features the layer withholds from the application. Pure logic
// (no Vulkan calls, no logging): recon builds the policy from WDB_HIDE, a mirror module will build
// one from an allowlist. Observers receive what was changed so the caller can log it (and dedupe).
#pragma once

#include <vulkan/vulkan.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "generated/core_features.h"
#include "generated/feature_names.h"

namespace wdb {

struct HideSet {
    std::vector<std::string> exts;  // sorted, unique extension names to hide
    bool policy = false;            // token "policy" was given
    bool sparse = false;            // token "sparse": clear the sparse bits of VkPhysicalDeviceFeatures
    std::vector<std::string> unknown;  // tokens that are neither special nor in the extension table
    bool empty() const { return exts.empty() && !sparse; }
    bool hides(const char* ext_name) const;
};
// Tokens: extension names, "policy" (every HIDE entry of ext_table), "sparse".
HideSet make_hide_set(const std::vector<std::string>& tokens);

// Receives each change made by the functions below. Any pointer argument may be null (no reporting).
class HideObserver {
public:
    virtual ~HideObserver() = default;
    // kind: "ext" | "feature" | "feature_struct". `where` names the struct / call / extension responsible.
    virtual void note(const char* kind, const char* name, const char* where) = 0;
    // A set member of a core feature struct that may belong to a hidden extension but cannot be mapped to one.
    virtual void incomplete(const char* name, const char* where, const char* reason) = 0;
};

// Appends to `kept` every entry of in[0..n) the policy does not hide; each hidden one is reported as note("ext", ...).
void filter_extension_properties(const HideSet& hide, const VkExtensionProperties* in, size_t n,
                                 std::vector<VkExtensionProperties>& kept, HideObserver* obs, const char* where);

// Clears the sparse members of VkPhysicalDeviceFeatures (no policy check: callers test hide.sparse).
void clear_sparse_features(VkPhysicalDeviceFeatures* f, HideObserver* obs);

// True if some hidden extension was promoted to core 1.<minor>.
bool hide_touches_core(const HideSet& hide, uint32_t minor);

// VkPhysicalDeviceVulkan1xFeatures: clears the members that mirror a feature of a hidden extension.
void clear_core_features(const HideSet& hide, const gen::FeatureStructInfo& fi, void* s, uint32_t minor, HideObserver* obs);

// Clears the feature structs of hidden extensions in a features pNext chain (at most 64 links). A struct several extensions
// provide (robustness2: VK_KHR_ and VK_EXT_) is cleared only when one of them is hidden and none of the others is both
// visible and in `exposed`, the extension names the device reports (null: assume it reports them all). So hiding one alias
// does not clear a shared struct while the device offers the other: to hide robustness2 in recon, hide both names.
// True if fi.requires_ names an extension (core versions do not count) that the policy does not hide and, when `exposed`
// is given, that the device reports. The canonical extension of the struct is judged by filter_feature_chain itself.
bool other_provider_visible(const HideSet& hide, const gen::FeatureStructInfo& fi,
                            const std::vector<std::string>* exposed = nullptr);

void filter_feature_chain(const HideSet& hide, void* pnext, HideObserver* obs,
                          const std::vector<std::string>* exposed = nullptr);

// Sparse bits of p2->features plus the pNext chain; a no-op for an empty policy.
void filter_features2(const HideSet& hide, VkPhysicalDeviceFeatures2* p2, HideObserver* obs,
                      const std::vector<std::string>* exposed = nullptr);

// The names in an extension property list (the `exposed` argument above).
std::vector<std::string> ext_names(const VkExtensionProperties* props, size_t n);

}  // namespace wdb
