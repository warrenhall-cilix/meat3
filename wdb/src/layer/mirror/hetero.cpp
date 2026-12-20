// Chaos exec (docs/CHAOS_EXEC.md): the Vulkan glue of a mismatched pair that executes. Building the pair (memory-type map, queue map,
// the intersection), the merged physical-device queries, B's device create info, the per-device state, B's budget and the hooks the
// generated code calls. Everything is reached only through a non-null HeteroPair / HeteroDev (H13).
#include "layer/mirror/hetero_pair.h"

#include <algorithm>
#include <cstring>
#include <memory>

#include "common/log.h"
#include "generated/enum_strings.h"
#include "generated/feature_names.h"
#include "generated/hetero_props.h"
#include "layer/mirror/chain.h"
#include "layer/mirror/memory.h"
#include "layer/mirror/policy.h"
#include "layer/mirror/state.h"

namespace wdb::mirror::hetero {
namespace {

std::string ext_name(const VkExtensionProperties& e) { return std::string(e.extensionName, strnlen(e.extensionName, sizeof e.extensionName)); }

std::vector<VkExtensionProperties> enum_exts(PFN_vkEnumerateDeviceExtensionProperties fn, VkPhysicalDevice pd) {
    std::vector<VkExtensionProperties> v;
    uint32_t n = 0;
    if (!fn || fn(pd, nullptr, &n, nullptr) != VK_SUCCESS || !n) return v;
    v.resize(n);
    if (fn(pd, nullptr, &n, v.data()) < 0) n = 0;
    v.resize(n);
    return v;
}

std::vector<QFam> families(PFN_vkGetPhysicalDeviceQueueFamilyProperties fn, VkPhysicalDevice pd) {
    std::vector<QFam> out;
    if (!fn) return out;
    uint32_t n = 0;
    fn(pd, &n, nullptr);
    std::vector<VkQueueFamilyProperties> v(n);
    if (n) fn(pd, &n, v.data());
    for (uint32_t i = 0; i < n; ++i) out.push_back(QFam{v[i].queueFlags, v[i].queueCount, v[i].minImageTransferGranularity, v[i].timestampValidBits});
    return out;
}

std::string ver(uint32_t v) {
    return std::to_string(VK_API_VERSION_MAJOR(v)) + "." + std::to_string(VK_API_VERSION_MINOR(v)) + "." + std::to_string(VK_API_VERSION_PATCH(v));
}

// Feature / property struct buffers: "last member end plus 64 bytes" for features (chaos.cpp does the same), the generated size for
// properties. Zeroed, sType set, pNext null.
std::vector<uint8_t> feature_buf(const gen::FeatureStructInfo& fi) {
    uint32_t end = 0;
    for (uint32_t i = 0; i < fi.member_count; ++i) end = std::max(end, fi.members[i].offset + static_cast<uint32_t>(sizeof(VkBool32)));
    std::vector<uint8_t> b(end + 64, 0);
    auto* h = reinterpret_cast<VkBaseOutStructure*>(b.data());
    h->sType = fi.stype;
    h->pNext = nullptr;
    return b;
}

std::atomic<bool> g_maps_logged{false};

bool queryable_on_b(const HeteroPair& p, const char* name, const char* requires_) {
    return feature_struct_queryable(name, requires_, p.b_instance_api, p.b_props.apiVersion, p.b_ext_names);
}

void once_per_stype(const char* tag, VkStructureType st, const char* in) {
    static std::mutex mu;
    static std::vector<std::pair<std::string, int>> seen;
    std::lock_guard<std::mutex> lk(mu);
    const std::pair<std::string, int> key{tag, static_cast<int>(st)};
    if (std::find(seen.begin(), seen.end(), key) != seen.end()) return;
    seen.push_back(key);
    const char* nm = gen::struct_name_for_stype(st);
    if (!std::strcmp(tag, "unmerged"))
        WDB_LOG_WARN("MIRROR_CHAOS_UNMERGED stype=%s in=%s", nm ? nm : std::to_string(static_cast<int>(st)).c_str(), in);
    else
        WDB_LOG_WARN("MIRROR_CHAOS_CHAIN_DROPPED stype=%s reason=not_on_b", nm ? nm : std::to_string(static_cast<int>(st)).c_str());
}

void query_subgroups(PFN_vkGetPhysicalDeviceProperties2 fn, VkPhysicalDevice pd, uint32_t api, bool sc_ext, SubgroupInfo* out) {
    if (!fn || api < VK_API_VERSION_1_1) return;
    VkPhysicalDeviceSubgroupProperties sg{};
    sg.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES;
    VkPhysicalDeviceSubgroupSizeControlProperties sc{};
    sc.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_PROPERTIES;
    const bool want_sc = api >= VK_API_VERSION_1_3 || sc_ext;
    sg.pNext = want_sc ? &sc : nullptr;
    VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &sg, {}};
    fn(pd, &p2);
    out->has = true;
    out->size = sg.subgroupSize;
    out->stages = sg.supportedStages;
    out->ops = sg.supportedOperations;
    if (want_sc) {
        out->has_control = true;
        out->min_size = sc.minSubgroupSize;
        out->max_size = sc.maxSubgroupSize;
        // requiredSubgroupSizeStages is not in SubgroupInfo: kept in `stages` of the control struct below by the caller
    }
}

bool capture_replay(PFN_vkGetPhysicalDeviceFeatures2 fn, VkPhysicalDevice pd) {
    if (!fn) return false;
    VkPhysicalDeviceBufferDeviceAddressFeatures b{};
    b.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES;
    VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &b, {}};
    fn(pd, &f2);
    return b.bufferDeviceAddress && b.bufferDeviceAddressCaptureReplay;
}

const char* class_name(VkMemoryPropertyFlags f) {
    const MemClassification ci = classify_mem(f, MemTestFlags{});
    switch (ci.cls) {
        case MemClass::Upload: return "upload";
        case MemClass::Readback: return "readback";
        case MemClass::Refused: return "refused";
        default: break;
    }
    return "device";
}

}  // namespace

bool HeteroPair::b_has(const char* ext) const { return std::find(b_ext_names.begin(), b_ext_names.end(), ext) != b_ext_names.end(); }

const HeteroDev::Slot* HeteroDev::slot_of(uint32_t a_family, uint32_t a_index) const {
    for (const Slot& s : slots)
        if (s.a_family == a_family && s.a_index == a_index) return &s;
    return nullptr;
}

std::unique_ptr<HeteroPair> build_pair(InstanceData& inst, InstanceState& st, std::string* why) {
    auto p = std::make_unique<HeteroPair>();
    const IcdBringup& br = st.bring;
    const VkuInstanceDispatchTable& ta = inst.table;
    const VkuInstanceDispatchTable& tb = br.itab;
    const VkPhysicalDevice pa = st.phys_a, pb = br.phys;
    p->b_phys = pb;
    p->b_instance_api = br.api_version;
    p->b_icd_other = br.b_icd_other;
    p->b_features1 = tb.GetPhysicalDeviceFeatures;
    p->b_features2 = tb.GetPhysicalDeviceFeatures2 ? tb.GetPhysicalDeviceFeatures2 : tb.GetPhysicalDeviceFeatures2KHR;
    p->b_props2 = tb.GetPhysicalDeviceProperties2 ? tb.GetPhysicalDeviceProperties2 : tb.GetPhysicalDeviceProperties2KHR;
    p->b_fmt = tb.GetPhysicalDeviceFormatProperties;
    p->b_fmt2 = tb.GetPhysicalDeviceFormatProperties2 ? tb.GetPhysicalDeviceFormatProperties2 : tb.GetPhysicalDeviceFormatProperties2KHR;
    p->b_ifmt = tb.GetPhysicalDeviceImageFormatProperties;
    p->b_ifmt2 = tb.GetPhysicalDeviceImageFormatProperties2 ? tb.GetPhysicalDeviceImageFormatProperties2 : tb.GetPhysicalDeviceImageFormatProperties2KHR;
    // A's 2-commands as its instance allows them (Props2 of on_instance_created; the layer may have added the KHR extension itself)
    PFN_vkGetPhysicalDeviceProperties2 a_props2 = props2_pick(ta.GetPhysicalDeviceProperties2, ta.GetPhysicalDeviceProperties2KHR, st.a_props2);
    PFN_vkGetPhysicalDeviceFeatures2 a_features2 = props2_pick(ta.GetPhysicalDeviceFeatures2, ta.GetPhysicalDeviceFeatures2KHR, st.a_props2);

    if (ta.GetPhysicalDeviceMemoryProperties) ta.GetPhysicalDeviceMemoryProperties(pa, &p->a_mem);
    p->b_mem = br.b_mem;
    p->mem = map_memory_types(br.a.mem_types, br.b.mem_types);
    p->a_fams = families(ta.GetPhysicalDeviceQueueFamilyProperties, pa);
    p->b_fams = families(tb.GetPhysicalDeviceQueueFamilyProperties, pb);
    p->queues = map_queue_families(p->a_fams, p->b_fams);
    if (ta.GetPhysicalDeviceProperties) ta.GetPhysicalDeviceProperties(pa, &p->a_props);
    if (tb.GetPhysicalDeviceProperties) tb.GetPhysicalDeviceProperties(pb, &p->b_props);
    p->api_version = std::min(p->a_props.apiVersion, p->b_props.apiVersion);
    p->limits = p->a_props.limits;
    MergeReport rep;
    merge_struct(gen::kLimitsStruct, &p->limits, &p->b_props.limits, &rep);
    p->limits_changed = rep.changed;
    p->a_exts = enum_exts(ta.EnumerateDeviceExtensionProperties, pa);
    p->b_exts = enum_exts(tb.EnumerateDeviceExtensionProperties, pb);
    for (const VkExtensionProperties& e : p->b_exts) p->b_ext_names.push_back(ext_name(e));
    p->same_driver = same_driver(br.a, br.b);
    const bool cr_a = capture_replay(a_features2, pa), cr_b = capture_replay(p->b_features2, pb);
    p->replay_allowed = p->same_driver && cr_a && cr_b;
    p->xreplay_skip = xreplay_refusal(st.xreplay_probe, !same_physical_device(br.a, br.b), br.a, br.b, cr_a, cr_b);  // ruling 42
    p->xreplay = p->xreplay_skip == nullptr;
    std::vector<std::string> a_names;
    for (const VkExtensionProperties& e : p->a_exts) a_names.push_back(ext_name(e));
    query_subgroups(a_props2, pa, p->a_props.apiVersion, std::find(a_names.begin(), a_names.end(), "VK_EXT_subgroup_size_control") != a_names.end(), &p->sg_a);
    query_subgroups(p->b_props2, pb, p->b_props.apiVersion, p->b_has("VK_EXT_subgroup_size_control"), &p->sg_b);

    // The hide set (3.3.1): the mirror's own, A's extensions B lacks, the generator's unmergeable ones, I11's, and the extensions of
    // extension-only property structs whose eq members differ on this pair.
    std::vector<std::string> tokens{"sparse"};
    for (const std::string& e : mirror_hide_set().exts) tokens.push_back(e);
    for (const std::string& n : a_names) {
        if (!ext_visible_to_app(n.c_str())) continue;
        if (!p->b_has(n.c_str())) {
            tokens.push_back(n);
            ++p->hidden_b_missing;
        }
    }
    for (size_t i = 0; i < gen::kHeteroHiddenExtCount; ++i) {
        tokens.emplace_back(gen::kHeteroHiddenExts[i]);
        ++p->hidden_unmergeable;
    }
    for (const char* e : {"VK_KHR_fragment_shading_rate", "VK_EXT_sample_locations", "VK_KHR_cooperative_matrix"}) tokens.emplace_back(e);
    std::vector<std::string> unmerged = rep.unmerged;
    std::vector<std::string> nonpow2 = rep.nonpow2;
    if (a_props2 && p->b_props2) {
        for (size_t i = 0; i < gen::kPropStructCount; ++i) {
            const gen::MergeStruct& ms = gen::kPropStructs[i];
            if (!feature_struct_queryable(ms.name, ms.requires_, inst.api_version, p->a_props.apiVersion, a_names) ||
                !queryable_on_b(*p, ms.name, ms.requires_))
                continue;
            std::vector<uint8_t> ba(ms.size, 0), bb(ms.size, 0);
            reinterpret_cast<VkBaseOutStructure*>(ba.data())->sType = ms.stype;
            reinterpret_cast<VkBaseOutStructure*>(bb.data())->sType = ms.stype;
            VkPhysicalDeviceProperties2 qa{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, ba.data(), {}};
            VkPhysicalDeviceProperties2 qb{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, bb.data(), {}};
            a_props2(pa, &qa);
            p->b_props2(pb, &qb);
            MergeReport r;
            merge_struct(ms, ba.data(), bb.data(), &r);
            for (const std::string& n : r.nonpow2) nonpow2.push_back(n);
            if (r.unmerged.empty()) continue;
            if (ms.core) {
                for (const std::string& n : r.unmerged) unmerged.push_back(n);
            } else {
                std::string e = ms.exts;
                for (size_t s = 0, k; s <= e.size(); s = k + 1) {
                    k = e.find(',', s);
                    if (k == std::string::npos) k = e.size();
                    if (k > s) tokens.push_back(e.substr(s, k - s));
                }
                ++p->hidden_unmergeable;
            }
        }
    }
    p->hide = make_hide_set(tokens);
    // A2 pointClippingBehavior is `a`: named when it differs (4.4)
    for (const std::string& n : unmerged) p->unmerged += (p->unmerged.empty() ? "" : ",") + n;
    for (const std::string& n : nonpow2) p->nonpow2 += (p->nonpow2.empty() ? "" : ",") + n;

    // What the application will see (the mirror's own filter, then the intersection).
    std::vector<VkExtensionProperties> visible;
    for (const VkExtensionProperties& e : p->a_exts)
        if (ext_visible_to_app(e.extensionName)) visible.push_back(e);
    for (const VkExtensionProperties& e : intersect_exts(visible, p->b_exts, p->hide)) p->shown.push_back(ext_name(e));
    if (p->b_features2 && p->b_has("VK_EXT_subgroup_size_control")) {
        VkPhysicalDeviceSubgroupSizeControlFeatures sc{};
        sc.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES;
        VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &sc, {}};
        p->b_features2(pb, &f2);
        p->b_sg_control = sc.subgroupSizeControl == VK_TRUE;
    }
    if (p->b_props2 && (p->b_props.apiVersion >= VK_API_VERSION_1_3 || p->b_has("VK_EXT_subgroup_size_control"))) {
        VkPhysicalDeviceSubgroupSizeControlProperties sp{};
        sp.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_PROPERTIES;
        VkPhysicalDeviceProperties2 q{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &sp, {}};
        p->b_props2(pb, &q);
        p->b_sg_required_stages = sp.requiredSubgroupSizeStages;
    }

    // Logs: the maps once per process (like the C1 report), the intersection per instance.
    if (!g_maps_logged.exchange(true)) {
        for (uint32_t i = 0; i < p->mem.count_a; ++i) {
            const uint32_t j = p->mem.b[i];
            const MemTypeId& at = br.a.mem_types[i];
            std::string bf = "-";
            if (j != kNone && j < br.b.mem_types.size()) bf = format_mem_flags(br.b.mem_types[j].flags) + "/h" + std::to_string(br.b.mem_types[j].heap);
            WDB_LOG_INFO("MIRROR_CHAOS_MAP memtype a=%u a_flags=%s/h%u b=%s b_flags=%s how=%s class=%s", i, format_mem_flags(at.flags).c_str(), at.heap,
                         j == kNone ? "none" : std::to_string(j).c_str(), bf.c_str(), to_string(p->mem.how[i]), class_name(at.flags));
        }
        for (uint32_t i = 0; i < p->a_fams.size(); ++i) {
            const uint32_t j = p->queues.at(i);
            const bool ok = j != kNone && j < p->b_fams.size();
            WDB_LOG_INFO("MIRROR_CHAOS_MAP queue a_family=%u a_flags=%s a_count=%u b_family=%s b_flags=%s b_count=%s", i, queue_flags_str(p->a_fams[i].flags).c_str(),
                         p->a_fams[i].count, ok ? std::to_string(j).c_str() : "none", ok ? queue_flags_str(p->b_fams[j].flags).c_str() : "-",
                         ok ? std::to_string(p->b_fams[j].count).c_str() : "-");
        }
    }
    WDB_LOG_INFO("MIRROR_CHAOS_INTERSECT api=%s exts_a=%zu exts_b=%zu exts_shown=%zu hidden_b_missing=%u hidden_unmergeable=%u limits_changed=%u unmerged=%s nonpow2=%s",
                 ver(p->api_version).c_str(), p->a_exts.size(), p->b_exts.size(), p->shown.size(), p->hidden_b_missing, p->hidden_unmergeable, p->limits_changed,
                 p->unmerged.empty() ? "-" : p->unmerged.c_str(), p->nonpow2.empty() ? "-" : p->nonpow2.c_str());

    std::string w;
    if (!pair_usable(br.a.mem_types, p->mem, p->a_fams, p->queues, &w)) {
        if (why) *why = w;
        return nullptr;
    }
    return p;
}

// ---- the application's view (3.3) ---------------------------------------------------------------------------------------------

void shown_extensions(const HeteroPair& p, std::vector<VkExtensionProperties>* kept) {
    std::vector<VkExtensionProperties> out;
    for (const VkExtensionProperties& e : *kept)
        if (std::find(p.shown.begin(), p.shown.end(), ext_name(e)) != p.shown.end()) out.push_back(e);
    // specVersion = min(A, B)
    for (VkExtensionProperties& e : out)
        for (const VkExtensionProperties& b : p.b_exts)
            if (!std::strncmp(e.extensionName, b.extensionName, VK_MAX_EXTENSION_NAME_SIZE)) e.specVersion = std::min(e.specVersion, b.specVersion);
    *kept = std::move(out);
}

void and_features1(const HeteroPair& p, VkPhysicalDeviceFeatures* f) {
    const gen::FeatureStructInfo* fi = gen::find_feature_struct_by_name("VkPhysicalDeviceFeatures");
    if (!fi || !f) return;
    VkPhysicalDeviceFeatures b{};
    if (p.b_features1) p.b_features1(p.b_phys, &b);
    and_features(*fi, f, p.b_features1 ? &b : nullptr);
}

void and_features2(const HeteroPair& p, VkPhysicalDeviceFeatures2* f) {
    if (!f) return;
    and_features1(p, &f->features);
    auto* n = static_cast<VkBaseOutStructure*>(f->pNext);
    for (int i = 0; n && i < 64; ++i, n = n->pNext) {
        const gen::FeatureStructInfo* fi = gen::find_feature_struct(n->sType);
        if (!fi) continue;
        if (!p.b_features2 || !queryable_on_b(p, fi->struct_name, fi->requires_)) {
            and_features(*fi, n, nullptr);  // B cannot be asked: all zero on B
            continue;
        }
        std::vector<uint8_t> buf = feature_buf(*fi);
        VkPhysicalDeviceFeatures2 q{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, buf.data(), {}};
        p.b_features2(p.b_phys, &q);
        and_features(*fi, n, buf.data());
    }
}

void merge_properties1(const HeteroPair& p, VkPhysicalDeviceProperties* props) {
    if (!props) return;
    merge_struct(gen::kPropertiesStruct, props, &p.b_props, nullptr);
}

void merge_properties2(const HeteroPair& p, VkPhysicalDeviceProperties2* props) {
    if (!props) return;
    merge_properties1(p, &props->properties);
    auto* n = static_cast<VkBaseOutStructure*>(props->pNext);
    for (int i = 0; n && i < 64; ++i, n = n->pNext) {
        const gen::MergeStruct* ms = gen::find_prop_struct(n->sType);
        if (!ms) {
            once_per_stype("unmerged", n->sType, "vkGetPhysicalDeviceProperties2");
            continue;
        }
        if (!p.b_props2 || !queryable_on_b(p, ms->name, ms->requires_)) continue;  // its extension is not on B: hidden from the application
        std::vector<uint8_t> buf(ms->size, 0);
        reinterpret_cast<VkBaseOutStructure*>(buf.data())->sType = ms->stype;
        VkPhysicalDeviceProperties2 q{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, buf.data(), {}};
        p.b_props2(p.b_phys, &q);
        merge_struct(*ms, n, buf.data(), nullptr);
    }
}

void merge_format_properties(const HeteroPair& p, VkFormat f, VkFormatProperties* out) {
    if (!out) return;
    VkFormatProperties b{};
    if (p.b_fmt) p.b_fmt(p.b_phys, f, &b);
    *out = merge_format(*out, b);
}

void merge_format_properties2(const HeteroPair& p, VkFormat f, VkFormatProperties2* out) {
    if (!out) return;
    auto* f3 = const_cast<VkFormatProperties3*>(reinterpret_cast<const VkFormatProperties3*>(find_chain_node(out->pNext, VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3)));
    VkFormatProperties3 b3{VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3, nullptr, 0, 0, 0};
    VkFormatProperties2 b{VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, nullptr, {}};
    const bool want3 = f3 && (p.b_props.apiVersion >= VK_API_VERSION_1_3 || p.b_has("VK_KHR_format_feature_flags2"));
    if (want3) b.pNext = &b3;
    if (p.b_fmt2) p.b_fmt2(p.b_phys, f, &b);
    else if (p.b_fmt) p.b_fmt(p.b_phys, f, &b.formatProperties);
    out->formatProperties = merge_format(out->formatProperties, b.formatProperties);
    if (f3) {
        if (want3) *f3 = merge_format3(*f3, b3);
        else f3->linearTilingFeatures = f3->optimalTilingFeatures = f3->bufferFeatures = 0;
    }
    for (auto* n = static_cast<VkBaseOutStructure*>(out->pNext); n; n = n->pNext)
        if (n->sType != VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3) once_per_stype("unmerged", n->sType, "vkGetPhysicalDeviceFormatProperties2");
}

VkResult merge_image_format_properties(const HeteroPair& p, VkResult ra, VkFormat f, VkImageType t, VkImageTiling tiling, VkImageUsageFlags u,
                                       VkImageCreateFlags fl, VkImageFormatProperties* out) {
    if (!out || !p.b_ifmt) return ra;
    VkImageFormatProperties b{};
    const VkResult rb = p.b_ifmt(p.b_phys, f, t, tiling, u, fl, &b);
    const VkImageFormatProperties a = *out;
    return merge_image_format(ra, a, rb, b, out);
}

VkResult merge_image_format_properties2(const HeteroPair& p, VkResult ra, const VkPhysicalDeviceImageFormatInfo2* info, VkImageFormatProperties2* out) {
    if (!out || !info || !p.b_ifmt2) return ra;
    // B's input: the base info plus the structs that narrow the question and carry nothing A-specific (an external-handle or DRM
    // modifier query is A's alone: I12)
    VkPhysicalDeviceImageFormatInfo2 bi = *info;
    bi.pNext = nullptr;
    VkImageFormatListCreateInfo fl{};
    VkImageStencilUsageCreateInfo su{};
    if (auto* n = find_chain_node(info->pNext, VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO)) {
        fl = *reinterpret_cast<const VkImageFormatListCreateInfo*>(n);
        fl.pNext = const_cast<void*>(bi.pNext);
        bi.pNext = &fl;
    }
    if (auto* n = find_chain_node(info->pNext, VK_STRUCTURE_TYPE_IMAGE_STENCIL_USAGE_CREATE_INFO)) {
        su = *reinterpret_cast<const VkImageStencilUsageCreateInfo*>(n);
        su.pNext = const_cast<void*>(bi.pNext);
        bi.pNext = &su;
    }
    if (find_chain_node(info->pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT)) return ra;
    VkImageFormatProperties2 bo{VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2, nullptr, {}};
    VkSamplerYcbcrConversionImageFormatProperties yc{VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_IMAGE_FORMAT_PROPERTIES, nullptr, 0};
    auto* ya = const_cast<VkSamplerYcbcrConversionImageFormatProperties*>(reinterpret_cast<const VkSamplerYcbcrConversionImageFormatProperties*>(
        find_chain_node(out->pNext, VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_IMAGE_FORMAT_PROPERTIES)));
    if (ya) bo.pNext = &yc;
    const VkResult rb = p.b_ifmt2(p.b_phys, &bi, &bo);
    const VkImageFormatProperties a = out->imageFormatProperties;
    const VkResult r = merge_image_format(ra, a, rb, bo.imageFormatProperties, &out->imageFormatProperties);
    if (r >= 0 && ya && rb >= 0) ya->combinedImageSamplerDescriptorCount = std::max(ya->combinedImageSamplerDescriptorCount, yc.combinedImageSamplerDescriptorCount);
    for (auto* n = static_cast<VkBaseOutStructure*>(out->pNext); n; n = n->pNext)
        if (n->sType != VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_IMAGE_FORMAT_PROPERTIES && n->sType != VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES)
            once_per_stype("unmerged", n->sType, "vkGetPhysicalDeviceImageFormatProperties2");
    return r;
}

// ---- device creation ---------------------------------------------------------------------------------------------------------

bool plan_b_device(const HeteroPair& p, VkDeviceCreateInfo* app_b, uint32_t api, BCreate* out) {
    BQueueInfo qi[32];
    const uint32_t n = plan_b_queue_infos(app_b->pQueueCreateInfos, app_b->queueCreateInfoCount, p.queues, p.b_fams, qi, 32);
    if (n == 0) return false;
    out->prios.assign(static_cast<size_t>(n) * 16, 0.0f);
    out->queues.clear();
    out->queue_str.clear();
    for (uint32_t i = 0; i < n; ++i) {
        float* pr = &out->prios[static_cast<size_t>(i) * 16];
        for (uint32_t k = 0; k < qi[i].count && k < 16; ++k) pr[k] = qi[i].prio[k];
        VkDeviceQueueCreateInfo q{};
        q.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        q.queueFamilyIndex = qi[i].family;
        q.queueCount = qi[i].count;
        q.pQueuePriorities = pr;
        out->queues.push_back(q);
        out->queue_str += (out->queue_str.empty() ? "" : ",") + std::to_string(qi[i].family) + ":" + std::to_string(qi[i].count);
    }
    out->exts.clear();
    for (uint32_t i = 0; i < app_b->enabledExtensionCount; ++i)
        if (p.b_has(app_b->ppEnabledExtensionNames[i])) out->exts.push_back(app_b->ppEnabledExtensionNames[i]);
    // 3.3.5: A's subgroup size on B where B can run it (B's default may differ: 64 on RADV against 32 on NVIDIA)
    const bool core13 = api >= VK_API_VERSION_1_3 && p.b_props.apiVersion >= VK_API_VERSION_1_3;
    const bool ext = !core13 && p.b_has("VK_EXT_subgroup_size_control");
    out->sg_force = p.sg_a.has && p.sg_b.has_control && p.b_sg_control && p.sg_a.size != p.sg_b.size && p.sg_a.size >= p.sg_b.min_size &&
                    p.sg_a.size <= p.sg_b.max_size && (core13 || ext);
    if (out->sg_force) {
        bool set = false;
        for (auto* n = static_cast<VkBaseOutStructure*>(const_cast<void*>(app_b->pNext)); n; n = n->pNext) {  // arena copies (copy_chain)
            if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES) {
                reinterpret_cast<VkPhysicalDeviceVulkan13Features*>(n)->subgroupSizeControl = VK_TRUE;
                set = true;
            } else if (n->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES) {
                reinterpret_cast<VkPhysicalDeviceSubgroupSizeControlFeatures*>(n)->subgroupSizeControl = VK_TRUE;
                set = true;
            }
        }
        if (!set) {
            out->sg_feature = VkPhysicalDeviceSubgroupSizeControlFeatures{};
            out->sg_feature.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES;
            out->sg_feature.subgroupSizeControl = VK_TRUE;
            out->sg_feature.pNext = const_cast<void*>(app_b->pNext);
            app_b->pNext = &out->sg_feature;
        }
        if (ext && std::none_of(out->exts.begin(), out->exts.end(), [](const char* e) { return !std::strcmp(e, "VK_EXT_subgroup_size_control"); }))
            out->exts.push_back("VK_EXT_subgroup_size_control");
    }
    return true;
}

bool b_chain_drop(const HeteroPair& p, const VkBaseInStructure* n) {
    const gen::FeatureStructInfo* fi = gen::find_feature_struct(n->sType);
    if (!fi || queryable_on_b(p, fi->struct_name, fi->requires_)) return false;
    once_per_stype("dropped", n->sType, "vkCreateDevice");
    return true;
}

HeteroDev* make_dev(const HeteroPair& p, const InstanceState& st, const std::vector<std::pair<uint32_t, uint32_t>>& app_queues, bool sg_force) {
    auto* h = new HeteroDev;
    h->pair = &p;
    h->sg_force = sg_force;
    h->cap_mb = st.chaos_b_max_mb;
    h->cap_bytes = st.chaos_b_max_mb << 20;
    h->atom = std::max<VkDeviceSize>(p.a_props.limits.nonCoherentAtomSize, p.b_props.limits.nonCoherentAtomSize);
    for (const auto& fc : app_queues)
        for (uint32_t i = 0; i < fc.second; ++i) h->slots.push_back(HeteroDev::Slot{fc.first, i, map_queue(p.queues, p.b_fams, fc.first, i), false});
    for (HeteroDev::Slot& s : h->slots)
        for (const HeteroDev::Slot& o : h->slots)
            if (&s != &o && s.b.family != kNone && s.b.family == o.b.family && s.b.index == o.b.index) s.shared = true;
    return h;
}

void log_device_b(const HeteroPair& p, const BCreate& b, bool created, VkResult vk, bool replay) {
    WDB_LOG_INFO("MIRROR_CHAOS_DEVICE_B created=%d queues=%s exts=%zu subgroup_force=%d replay=%d vk=%s", created ? 1 : 0, b.queue_str.empty() ? "-" : b.queue_str.c_str(),
                 b.exts.size(), b.sg_force ? 1 : 0, replay ? 1 : 0, gen::enum_name_VkResult(static_cast<int64_t>(vk)));
    (void)p;
}

// ---- B's budget (3.8.3) -------------------------------------------------------------------------------------------------------

bool b_alloc_admit(MDev& md, uint64_t size, const char* what) {
    HeteroDev* h = md.hetero;
    if (!h) return true;
    if (budget_admit(h->b_bytes.load(std::memory_order_relaxed), size, h->cap_bytes)) return true;
    const std::string obj = "bytes:" + std::to_string(size);
    (void)b_failed(md, what, VK_ERROR_OUT_OF_DEVICE_MEMORY, VK_SUCCESS, "chaos_b_budget", obj.c_str());
    if (!h->budget_logged.exchange(true)) log_budget(md, "degrade");
    return false;
}

void b_alloc_done(MDev& md, VkDeviceMemory mem, uint64_t size) {
    HeteroDev* h = md.hetero;
    if (!h || !mem) return;
    std::lock_guard<std::mutex> lk(h->mu);
    h->b_alloc[reinterpret_cast<uint64_t>(mem)] = size;
    const uint64_t now = h->b_bytes.fetch_add(size, std::memory_order_relaxed) + size;
    h->b_allocs.fetch_add(1, std::memory_order_relaxed);
    uint64_t peak = h->b_peak.load(std::memory_order_relaxed);
    while (now > peak && !h->b_peak.compare_exchange_weak(peak, now, std::memory_order_relaxed)) {
    }
}

void b_alloc_free(MDev& md, VkDeviceMemory mem) {
    HeteroDev* h = md.hetero;
    if (!h || !mem) return;
    std::lock_guard<std::mutex> lk(h->mu);
    auto it = h->b_alloc.find(reinterpret_cast<uint64_t>(mem));
    if (it == h->b_alloc.end()) return;
    h->b_bytes.fetch_sub(it->second, std::memory_order_relaxed);
    h->b_alloc.erase(it);
}

void log_budget(MDev& md, const char* why) {
    HeteroDev* h = md.hetero;
    if (!h) return;
    WDB_LOG_INFO("MIRROR_CHAOS_BUDGET cap_mb=%llu used=%llu peak=%llu allocs=%llu why=%s", static_cast<unsigned long long>(h->cap_mb),
                 static_cast<unsigned long long>(h->b_bytes.load()), static_cast<unsigned long long>(h->b_peak.load()),
                 static_cast<unsigned long long>(h->b_allocs.load()), why);
}

std::string stats_fields(const MDev& md) {
    const HeteroDev* h = md.hetero;
    if (!h) return std::string();
    char b[256];
    snprintf(b, sizeof b, " chaos_b_bytes=%llu chaos_b_peak=%llu chaos_reqs_differ=%llu chaos_sg_forced=%llu chaos_sg_unforced=%llu chaos_family_rewrites=%llu",
             static_cast<unsigned long long>(h->b_bytes.load()), static_cast<unsigned long long>(h->b_peak.load()),
             static_cast<unsigned long long>(h->reqs_differ.load()), static_cast<unsigned long long>(h->sg_forced.load()),
             static_cast<unsigned long long>(h->sg_unforced.load()), static_cast<unsigned long long>(h->family_rewrites.load()));
    return b;
}

}  // namespace wdb::mirror::hetero
