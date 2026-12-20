#include "layer/hide.h"

#include <algorithm>
#include <string>
#include <string_view>

#include "generated/ext_table.h"
#include "layer/state.h"

namespace wdb {

bool HideSet::hides(const char* ext_name) const {
    if (!ext_name) return false;
    return std::binary_search(exts.begin(), exts.end(), std::string(ext_name));
}

HideSet make_hide_set(const std::vector<std::string>& tokens) {
    HideSet h;
    for (const std::string& t : tokens) {
        if (t == "policy") {
            h.policy = true;
            for (size_t i = 0; i < gen::kExtTableCount; ++i) {
                if (gen::kExtTable[i].policy == gen::ExtPolicy::Hide) h.exts.emplace_back(gen::kExtTable[i].name);
            }
        } else if (t == "sparse") {
            h.sparse = true;
        } else {
            if (!gen::find_ext(t.c_str())) h.unknown.push_back(t);
            h.exts.push_back(t);
        }
    }
    std::sort(h.exts.begin(), h.exts.end());
    h.exts.erase(std::unique(h.exts.begin(), h.exts.end()), h.exts.end());
    return h;
}

std::vector<std::string> ext_names(const VkExtensionProperties* props, size_t n) {
    std::vector<std::string> v;
    v.reserve(n);
    for (size_t i = 0; i < n; ++i) v.emplace_back(props[i].extensionName);
    return v;
}

void filter_extension_properties(const HideSet& hide, const VkExtensionProperties* in, size_t n,
                                 std::vector<VkExtensionProperties>& kept, HideObserver* obs, const char* where) {
    kept.reserve(kept.size() + n);
    for (size_t i = 0; i < n; ++i) {
        if (hide.hides(in[i].extensionName)) {
            if (obs) obs->note("ext", in[i].extensionName, where);
        } else {
            kept.push_back(in[i]);
        }
    }
}

namespace {
const char* kSparseMembers[] = {"sparseBinding",          "sparseResidencyBuffer",   "sparseResidencyImage2D",
                                "sparseResidencyImage3D", "sparseResidency2Samples", "sparseResidency4Samples",
                                "sparseResidency8Samples", "sparseResidency16Samples", "sparseResidencyAliased"};
}  // namespace

void clear_sparse_features(VkPhysicalDeviceFeatures* f, HideObserver* obs) {
    if (!f) return;
    f->sparseBinding = f->sparseResidencyBuffer = f->sparseResidencyImage2D = f->sparseResidencyImage3D =
        f->sparseResidency2Samples = f->sparseResidency4Samples = f->sparseResidency8Samples =
            f->sparseResidency16Samples = f->sparseResidencyAliased = VK_FALSE;
    if (obs) {
        for (const char* m : kSparseMembers) obs->note("feature", m, "VkPhysicalDeviceFeatures");
    }
}

bool hide_touches_core(const HideSet& hide, uint32_t minor) {
    for (const std::string& e : hide.exts) {
        const gen::ExtInfo* ei = gen::find_ext(e.c_str());
        if (ei && ((ei->promoted_core >> 12) & 0x3ff) == minor && ei->promoted_core) return true;
    }
    return false;
}

// Members with no known source extension are reported once (by the observer) as incomplete when a hidden
// extension was promoted to that version.
void clear_core_features(const HideSet& hide, const gen::FeatureStructInfo& fi, void* s, uint32_t minor, HideObserver* obs) {
    bool touched = hide_touches_core(hide, minor);
    for (uint32_t m = 0; m < fi.member_count; ++m) {
        const gen::CoreFeatureSource* src = gen::find_core_feature_source(minor, fi.members[m].name);
        VkBool32* v = reinterpret_cast<VkBool32*>(reinterpret_cast<char*>(s) + fi.members[m].offset);
        if (src && src->source_ext) {
            if (!hide.hides(src->source_ext)) continue;
            *v = VK_FALSE;
            if (obs) obs->note("feature", fi.members[m].name, fi.struct_name);
        } else if (touched && *v) {
            if (obs) obs->incomplete(fi.members[m].name, fi.struct_name, "no_source_extension_struct");
        }
    }
}

namespace {
// Calls f(name) for each extension (not a VK_VERSION_*) in a comma-separated requirement list.
template <class F>
void for_each_required_ext(const char* requires_, F f) {
    if (!requires_) return;
    std::string_view s(requires_);
    while (!s.empty()) {
        const size_t c = s.find(',');
        const std::string_view item = s.substr(0, c);
        if (item.substr(0, 3) == "VK_" && item.substr(0, 11) != "VK_VERSION_") f(std::string(item));
        if (c == std::string_view::npos) break;
        s.remove_prefix(c + 1);
    }
}

// Not hidden, and on the device when the device's list is known.
bool provider_ok(const HideSet& hide, const std::string& e, const std::vector<std::string>* exposed) {
    return !hide.hides(e.c_str()) && (!exposed || std::find(exposed->begin(), exposed->end(), e) != exposed->end());
}
}  // namespace

bool other_provider_visible(const HideSet& hide, const gen::FeatureStructInfo& fi, const std::vector<std::string>* exposed) {
    bool any = false;
    for_each_required_ext(fi.requires_, [&](const std::string& e) { any = any || provider_ok(hide, e, exposed); });
    return any;
}

void filter_feature_chain(const HideSet& hide, void* pnext, HideObserver* obs, const std::vector<std::string>* exposed) {
    auto* s = static_cast<VkBaseOutStructure*>(pnext);
    for (int i = 0; s && i < 64; ++i, s = s->pNext) {
        const gen::FeatureStructInfo* fi = gen::find_feature_struct(s->sType);
        if (!fi) continue;
        recon::FeatureOrigin o = recon::feature_origin(fi->struct_name);
        if (!o.ext && o.core_minor) {
            clear_core_features(hide, *fi, s, o.core_minor, obs);
            continue;
        }
        if (!o.ext) continue;
        // The struct name gives one extension, but several may provide the same struct (VkPhysicalDeviceRobustness2FeaturesKHR
        // is also VK_EXT_robustness2's). It is cleared when some provider is hidden and no provider is both visible and on
        // the device: the application can then enable none of them. Core versions in the list do not keep it (a hidden
        // extension promoted to core is still hidden). Without `exposed` every provider counts as on the device.
        std::string hidden_by;
        auto note_hidden = [&](const std::string& e) {
            if (hidden_by.empty() && hide.hides(e.c_str())) hidden_by = e;
        };
        note_hidden(o.ext->name);
        for_each_required_ext(fi->requires_, note_hidden);
        if (hidden_by.empty()) continue;
        if (provider_ok(hide, o.ext->name, exposed) || other_provider_visible(hide, *fi, exposed)) continue;
        for (uint32_t m = 0; m < fi->member_count; ++m) {
            *reinterpret_cast<VkBool32*>(reinterpret_cast<char*>(s) + fi->members[m].offset) = VK_FALSE;
        }
        if (obs) obs->note("feature_struct", fi->struct_name, hidden_by.c_str());
    }
}

void filter_features2(const HideSet& hide, VkPhysicalDeviceFeatures2* p2, HideObserver* obs,
                      const std::vector<std::string>* exposed) {
    if (!p2 || hide.empty()) return;
    if (hide.sparse) clear_sparse_features(&p2->features, obs);
    filter_feature_chain(hide, p2->pNext, obs, exposed);
}

}  // namespace wdb
