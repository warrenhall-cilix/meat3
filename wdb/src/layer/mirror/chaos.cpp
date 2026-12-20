// Mirror mode, chaos mode C1: the A/B difference report. See chaos.h.

#include "layer/mirror/chaos.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <set>

#include "common/log.h"

namespace wdb::mirror {

namespace {

std::string hex(uint64_t v) {
    char b[32];
    snprintf(b, sizeof b, "0x%llx", static_cast<unsigned long long>(v));
    return b;
}

std::string dec(uint64_t v) { return std::to_string(v); }

void add(ChaosDiff* out, uint32_t* count, const char* kind, std::string name, std::string a, std::string b) {
    out->records.push_back({kind, std::move(name), std::move(a), std::move(b)});
    if (count) ++*count;
}

bool has_name(const std::vector<std::string>& v, const std::string& n) { return std::find(v.begin(), v.end(), n) != v.end(); }

std::string mem_type_str(const std::vector<MemTypeId>& v, size_t i) {
    if (i >= v.size()) return "-";
    return format_mem_flags(v[i].flags) + "/h" + std::to_string(v[i].heap);
}

std::string heap_str(const std::vector<HeapId>& v, size_t i) {
    if (i >= v.size()) return "-";
    return std::to_string(v[i].size) + "/" + hex(v[i].flags);
}

bool api_at_least(uint32_t api, uint32_t major, uint32_t minor) {
    return VK_API_VERSION_MAJOR(api) > major || (VK_API_VERSION_MAJOR(api) == major && VK_API_VERSION_MINOR(api) >= minor);
}

// "VkPhysicalDeviceVulkan12Features" (VulkanNN, digits after "Vulkan"), not VkPhysicalDeviceVulkanMemoryModelFeatures.
bool is_vulkan_nn_struct(const std::string& n) {
    static const std::string pre = "VkPhysicalDeviceVulkan", post = "Features";
    return n.size() > pre.size() + post.size() && n.compare(0, pre.size(), pre) == 0 && n.compare(n.size() - post.size(), post.size(), post) == 0 &&
           n[pre.size()] >= '0' && n[pre.size()] <= '9';
}

std::string struct_of(const std::string& feature_name) { return feature_name.substr(0, feature_name.find('.')); }
std::string member_of(const std::string& feature_name) { return feature_name.substr(feature_name.find('.') + 1); }

std::string gran_str(const QueueFamilyInfo& q) { return std::to_string(q.gran_w) + "x" + std::to_string(q.gran_h) + "x" + std::to_string(q.gran_d); }

}  // namespace

// ---- what a device can be asked --------------------------------------------------------------------------------------

bool feature_struct_queryable(const char* struct_name, const char* requires_, uint32_t instance_api, uint32_t device_api, const std::vector<std::string>& exts) {
    if (!requires_ || !*requires_) return true;
    const bool nn = is_vulkan_nn_struct(struct_name ? struct_name : "");
    const uint32_t eff = nn ? std::min(instance_api, device_api) : device_api;
    std::string rest = requires_;
    while (!rest.empty()) {
        const size_t c = rest.find(',');
        const std::string tok = rest.substr(0, c);
        rest = c == std::string::npos ? std::string() : rest.substr(c + 1);
        unsigned maj = 0, min = 0;
        if (std::sscanf(tok.c_str(), "VK_VERSION_%u_%u", &maj, &min) == 2) {
            if (api_at_least(eff, maj, min)) return true;
        } else if (!tok.empty() && has_name(exts, tok)) {
            return true;
        }
    }
    return false;
}

bool format_queryable(int64_t f, uint32_t api, const std::vector<std::string>& exts) {
    auto in = [&](int64_t lo, int64_t hi) { return f >= lo && f <= hi; };
    auto ver_or_ext = [&](uint32_t major, uint32_t minor, const char* ext) { return api_at_least(api, major, minor) || has_name(exts, ext); };
    if (in(1000156000, 1000156033)) return ver_or_ext(1, 1, "VK_KHR_sampler_ycbcr_conversion");
    if (in(1000066000, 1000066013)) return ver_or_ext(1, 3, "VK_EXT_texture_compression_astc_hdr");
    if (in(1000054000, 1000054007)) return has_name(exts, "VK_IMG_format_pvrtc");
    if (in(1000330000, 1000330003)) return ver_or_ext(1, 3, "VK_EXT_ycbcr_2plane_444_formats");
    if (in(1000340000, 1000340001)) return ver_or_ext(1, 3, "VK_EXT_4444_formats");
    if (in(1000470000, 1000470001)) return ver_or_ext(1, 4, "VK_KHR_maintenance5");
    return true;
}

// ---- pure diffs ------------------------------------------------------------------------------------------------------

void diff_exts(const ChaosDeviceInfo& a, const ChaosDeviceInfo& b, ChaosDiff* out) {
    for (const std::string& e : a.exts)
        if (!has_name(b.exts, e)) add(out, &out->counts.exts, "ext", e, "1", "0");
}

void diff_features(const ChaosDeviceInfo& a, const ChaosDeviceInfo& b, ChaosDiff* out) {
    // A struct one side cannot be asked about (its version / extension is missing there): one record, n/a on that side and the
    // number of features the other side has set in it. Nothing is logged when the other side has none set.
    auto count_set = [](const ChaosDeviceInfo& d, const std::string& st) {
        uint32_t n = 0;
        for (const auto& [name, v] : d.features)
            if (v && struct_of(name) == st) ++n;
        return n;
    };
    std::set<std::string> na(a.unqueried_structs.begin(), a.unqueried_structs.end());
    na.insert(b.unqueried_structs.begin(), b.unqueried_structs.end());
    for (const std::string& st : na) {
        const bool ua = has_name(a.unqueried_structs, st), ub = has_name(b.unqueried_structs, st);
        if (ua == ub) continue;
        const uint32_t n = count_set(ua ? b : a, st);
        if (n) add(out, &out->counts.features, "feature", st, ua ? "n/a" : dec(n), ub ? "n/a" : dec(n));
    }
    // Promoted features appear in a VulkanNN struct and in their extension struct under the same member name: every record is
    // logged, the summary counts each once (the extension-struct duplicates are not counted).
    std::set<std::string> nn_members;
    for (const auto& [name, v] : a.features)
        if (v && is_vulkan_nn_struct(struct_of(name))) {
            auto it = b.features.find(name);
            if (it == b.features.end() || !it->second) nn_members.insert(member_of(name));
        }
    for (const auto& [name, v] : a.features) {
        if (!v) continue;
        auto it = b.features.find(name);
        if (it != b.features.end() && it->second) continue;
        if (na.count(struct_of(name))) continue;  // reported above as n/a
        const bool dup = !is_vulkan_nn_struct(struct_of(name)) && nn_members.count(member_of(name));
        add(out, dup ? nullptr : &out->counts.features, "feature", name, "1", "0");
        out->records.back().dup = dup;
    }
}

void diff_queues(const ChaosDeviceInfo& a, const ChaosDeviceInfo& b, ChaosDiff* out) {
    const size_t n = std::max(a.queues.size(), b.queues.size());
    for (size_t i = 0; i < n; ++i) {
        const std::string fam = "family" + std::to_string(i);
        if (i >= a.queues.size() || i >= b.queues.size()) {
            add(out, &out->counts.queues, "queue", fam, i < a.queues.size() ? "present" : "absent", i < b.queues.size() ? "present" : "absent");
            continue;
        }
        const QueueFamilyInfo &x = a.queues[i], &y = b.queues[i];
        if (x.flags != y.flags) add(out, &out->counts.queues, "queue", fam + ".flags", hex(x.flags), hex(y.flags));
        if (x.count != y.count) add(out, &out->counts.queues, "queue", fam + ".count", dec(x.count), dec(y.count));
        if (x.timestamp_bits != y.timestamp_bits) add(out, &out->counts.queues, "queue", fam + ".timestampValidBits", dec(x.timestamp_bits), dec(y.timestamp_bits));
        if (x.gran_w != y.gran_w || x.gran_h != y.gran_h || x.gran_d != y.gran_d)
            add(out, &out->counts.queues, "queue", fam + ".minImageTransferGranularity", gran_str(x), gran_str(y));
    }
}

void diff_mem(const DeviceIdentity& a, const DeviceIdentity& b, ChaosDiff* out) {
    const size_t nt = std::max(a.mem_types.size(), b.mem_types.size());
    for (size_t i = 0; i < nt; ++i) {
        const bool same = i < a.mem_types.size() && i < b.mem_types.size() && a.mem_types[i].flags == b.mem_types[i].flags && a.mem_types[i].heap == b.mem_types[i].heap;
        if (!same) add(out, &out->counts.mem_types, "mem_type", "type" + std::to_string(i), mem_type_str(a.mem_types, i), mem_type_str(b.mem_types, i));
    }
    const size_t nh = std::max(a.heaps.size(), b.heaps.size());
    for (size_t i = 0; i < nh; ++i) {
        const bool same = i < a.heaps.size() && i < b.heaps.size() && a.heaps[i].size == b.heaps[i].size && a.heaps[i].flags == b.heaps[i].flags;
        if (!same) add(out, &out->counts.heaps, "heap", "heap" + std::to_string(i), heap_str(a.heaps, i), heap_str(b.heaps, i));
    }
}

void diff_limits(const DeviceIdentity& a, const DeviceIdentity& b, ChaosDiff* out) {
    for (const LimitEntry& x : a.limits) {
        const LimitEntry* y = nullptr;
        for (const LimitEntry& e : b.limits)
            if (std::strcmp(e.name, x.name) == 0) {
                y = &e;
                break;
            }
        if (!y) add(out, &out->counts.limits, "limit", x.name, dec(x.value), "-");
        else if (x.value != y->value) add(out, &out->counts.limits, "limit", x.name, dec(x.value), dec(y->value));
    }
}

void diff_subgroup(const ChaosDeviceInfo& a, const ChaosDeviceInfo& b, ChaosDiff* out) {
    const SubgroupInfo &x = a.subgroup, &y = b.subgroup;
    auto one = [&](const char* name, bool xs, uint64_t xv, bool ys, uint64_t yv, bool as_hex) {
        if (xs == ys && (!xs || xv == yv)) return;
        auto s = [&](bool present, uint64_t v) { return present ? (as_hex ? hex(v) : dec(v)) : std::string("-"); };
        add(out, &out->counts.limits, "subgroup", name, s(xs, xv), s(ys, yv));
    };
    one("subgroupSize", x.has, x.size, y.has, y.size, false);
    one("supportedStages", x.has, x.stages, y.has, y.stages, true);
    one("supportedOperations", x.has, x.ops, y.has, y.ops, true);
    one("minSubgroupSize", x.has_control, x.min_size, y.has_control, y.min_size, false);
    one("maxSubgroupSize", x.has_control, x.max_size, y.has_control, y.max_size, false);
}

void diff_formats(const ChaosDeviceInfo& a, const ChaosDeviceInfo& b, ChaosDiff* out) {
    std::map<int64_t, const FormatCaps*> bm;
    for (const FormatCaps& f : b.formats) bm[f.format] = &f;
    for (const FormatCaps& x : a.formats) {
        auto it = bm.find(x.format);
        const FormatCaps zero;
        const FormatCaps& y = it == bm.end() ? zero : *it->second;
        if (x.queried != y.queried) {
            // One side cannot be asked about this format (its version / extension is missing there): one record, n/a on that side;
            // nothing when the other side has no features for it.
            const FormatCaps& q = x.queried ? x : y;
            const uint32_t bits = q.linear | q.optimal | q.buffer;
            if (bits) add(out, &out->counts.formats, "format", x.name, x.queried ? hex(bits) : "n/a", y.queried ? hex(bits) : "n/a");
            continue;
        }
        if (!x.queried) continue;  // neither side can
        auto one = [&](const char* tiling, uint32_t xa, uint32_t yb) {
            if (xa & ~yb) add(out, &out->counts.formats, "format", x.name + "." + tiling, hex(xa), hex(yb));
        };
        one("linear", x.linear, y.linear);
        one("optimal", x.optimal, y.optimal);
        one("buffer", x.buffer, y.buffer);
    }
}

bool has_bda_replay(const ChaosDeviceInfo& d) {
    auto on = [&](const char* k) {
        auto it = d.features.find(k);
        return it != d.features.end() && it->second;
    };
    return on("VkPhysicalDeviceVulkan12Features.bufferDeviceAddressCaptureReplay") || on("VkPhysicalDeviceBufferDeviceAddressFeatures.bufferDeviceAddressCaptureReplay");
}

void note_bda_replay(const ChaosDeviceInfo& a, const ChaosDeviceInfo& b, ChaosDiff* out) {
    add(out, nullptr, "bda_replay", "bufferDeviceAddressCaptureReplay", has_bda_replay(a) ? "1" : "0", has_bda_replay(b) ? "1" : "0");
}

ChaosDiff diff_chaos(const DeviceIdentity& ida, const ChaosDeviceInfo& a, const DeviceIdentity& idb, const ChaosDeviceInfo& b) {
    ChaosDiff d;
    diff_exts(a, b, &d);
    diff_features(a, b, &d);
    diff_queues(a, b, &d);
    diff_mem(ida, idb, &d);
    diff_limits(ida, idb, &d);
    diff_subgroup(a, b, &d);
    diff_formats(a, b, &d);
    note_bda_replay(a, b, &d);
    return d;
}

std::string format_record(const ChaosRecord& r) { return "CHAOS_DIFF kind=" + r.kind + " name=" + r.name + " a=" + r.a + " b=" + r.b; }

std::string format_summary(const ChaosCounts& c) {
    return "CHAOS_DIFF_SUMMARY exts=" + dec(c.exts) + " features=" + dec(c.features) + " queues=" + dec(c.queues) + " mem_types=" + dec(c.mem_types) +
           " heaps=" + dec(c.heaps) + " limits=" + dec(c.limits) + " formats=" + dec(c.formats);
}

std::vector<int64_t> chaos_format_list() {
    std::vector<int64_t> v;
    auto range = [&](int64_t lo, int64_t hi) {
        for (int64_t f = lo; f <= hi; ++f) v.push_back(f);
    };
    range(1, 184);               // core 1.0: R4G4_UNORM_PACK8 .. ASTC_12x12_SRGB_BLOCK
    range(1000156000, 1000156033);  // 1.1 multi-planar YCbCr
    range(1000066000, 1000066013);  // 1.3 ASTC HDR
    range(1000054000, 1000054007);  // PVRTC
    range(1000330000, 1000330003);  // 1.3 ycbcr 2plane 444
    range(1000340000, 1000340001);  // 1.3 4444
    range(1000470000, 1000470001);  // 1.4 A1B5G5R5, A8
    return v;
}

// ---- collection ----------------------------------------------------------------------------------------------------

namespace {

template <class F>
F get_fn(PFN_vkGetInstanceProcAddr gipa, VkInstance i, const char* name) {
    return reinterpret_cast<F>(gipa(i, name));
}

}  // namespace

bool collect_chaos_info(PFN_vkGetInstanceProcAddr gipa, VkInstance inst, VkPhysicalDevice pd, const DeviceIdentity& id, const ChaosCollect& opt,
                        ChaosDeviceInfo* out) {
    *out = ChaosDeviceInfo{};
    auto enum_ext = get_fn<PFN_vkEnumerateDeviceExtensionProperties>(gipa, inst, "vkEnumerateDeviceExtensionProperties");
    auto gfeat1 = get_fn<PFN_vkGetPhysicalDeviceFeatures>(gipa, inst, "vkGetPhysicalDeviceFeatures");
    auto gqueue = get_fn<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(gipa, inst, "vkGetPhysicalDeviceQueueFamilyProperties");
    auto gfmt = get_fn<PFN_vkGetPhysicalDeviceFormatProperties>(gipa, inst, "vkGetPhysicalDeviceFormatProperties");
    PFN_vkGetPhysicalDeviceFeatures2 gfeat2 = nullptr;
    PFN_vkGetPhysicalDeviceProperties2 gprop2 = nullptr;
    if (opt.props2 == Props2::Auto || opt.props2 == Props2::Core) {
        gfeat2 = get_fn<PFN_vkGetPhysicalDeviceFeatures2>(gipa, inst, "vkGetPhysicalDeviceFeatures2");
        gprop2 = get_fn<PFN_vkGetPhysicalDeviceProperties2>(gipa, inst, "vkGetPhysicalDeviceProperties2");
    }
    if (opt.props2 == Props2::Auto || opt.props2 == Props2::Khr) {
        if (!gfeat2) gfeat2 = get_fn<PFN_vkGetPhysicalDeviceFeatures2>(gipa, inst, "vkGetPhysicalDeviceFeatures2KHR");
        if (!gprop2) gprop2 = get_fn<PFN_vkGetPhysicalDeviceProperties2>(gipa, inst, "vkGetPhysicalDeviceProperties2KHR");
    }
    if (!gqueue || !gfmt) return false;

    // Device extensions.
    if (enum_ext) {
        uint32_t n = 0;
        if (enum_ext(pd, nullptr, &n, nullptr) == VK_SUCCESS && n) {
            std::vector<VkExtensionProperties> v(n);
            if (enum_ext(pd, nullptr, &n, v.data()) >= 0) {
                v.resize(n);
                for (const VkExtensionProperties& e : v) out->exts.emplace_back(e.extensionName, strnlen(e.extensionName, sizeof e.extensionName));
            }
        }
    } else {
        out->skipped.push_back("extensions:no_enumerate");
    }

    // Features: every generated feature struct the device can answer for (feature_struct_queryable; the others are listed in
    // unqueried_structs), each chained alone into vkGetPhysicalDeviceFeatures2. The buffer is the last member's end plus slack: the
    // struct sizes are not in the table.
    if (opt.features && opt.feature_count) {
        for (size_t k = 0; k < opt.feature_count; ++k) {
            const gen::FeatureStructInfo& s = opt.features[k];
            const bool base = s.stype == VK_STRUCTURE_TYPE_MAX_ENUM;  // VkPhysicalDeviceFeatures: no sType, core query
            if (!base && !gfeat2) continue;
            if (base && !gfeat1 && !gfeat2) continue;
            if (!feature_struct_queryable(s.struct_name, s.requires_, opt.instance_api, id.api_version, out->exts)) {
                out->unqueried_structs.push_back(s.struct_name);  // the device does not have the version / extension: do not chain it
                continue;
            }
            uint32_t span = 0;
            for (uint32_t m = 0; m < s.member_count; ++m) span = std::max(span, s.members[m].offset + 4u);
            std::vector<uint64_t> buf((span + 512u) / 8u + 1u, 0);
            auto* base_struct = reinterpret_cast<VkBaseOutStructure*>(buf.data());
            if (base) {
                if (gfeat1) {
                    gfeat1(pd, reinterpret_cast<VkPhysicalDeviceFeatures*>(buf.data()));
                } else {
                    VkPhysicalDeviceFeatures2 f2{};
                    f2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
                    gfeat2(pd, &f2);
                    std::memcpy(buf.data(), &f2.features, std::min<size_t>(sizeof f2.features, buf.size() * 8));
                }
            } else {
                base_struct->sType = s.stype;
                base_struct->pNext = nullptr;
                VkPhysicalDeviceFeatures2 f2{};
                f2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
                f2.pNext = base_struct;
                gfeat2(pd, &f2);
            }
            ++out->feature_structs_queried;
            for (uint32_t m = 0; m < s.member_count; ++m) {
                uint32_t v;
                std::memcpy(&v, reinterpret_cast<const uint8_t*>(buf.data()) + s.members[m].offset, 4);
                if (v) out->features[std::string(s.struct_name) + "." + s.members[m].name] = v;
            }
        }
        if (!gfeat2) out->skipped.push_back("features2:no_features2_command");
    }

    // Queue families.
    {
        uint32_t n = 0;
        gqueue(pd, &n, nullptr);
        std::vector<VkQueueFamilyProperties> v(n);
        if (n) gqueue(pd, &n, v.data());
        v.resize(n);
        for (const VkQueueFamilyProperties& q : v)
            out->queues.push_back({q.queueFlags, q.queueCount, q.timestampValidBits, q.minImageTransferGranularity.width, q.minImageTransferGranularity.height,
                                   q.minImageTransferGranularity.depth});
    }

    // Subgroup properties (core 1.1) and subgroup size control (core 1.3 / VK_EXT_subgroup_size_control).
    if (gprop2 && id.api_version >= VK_API_VERSION_1_1) {
        VkPhysicalDeviceSubgroupProperties sg{};
        sg.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES;
        VkPhysicalDeviceSubgroupSizeControlProperties sc{};
        sc.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_PROPERTIES;
        const bool want_sc = id.api_version >= VK_API_VERSION_1_3 || has_name(out->exts, "VK_EXT_subgroup_size_control");
        sg.pNext = want_sc ? static_cast<void*>(&sc) : nullptr;
        VkPhysicalDeviceProperties2 p2{};
        p2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        p2.pNext = &sg;
        gprop2(pd, &p2);
        out->subgroup.has = true;
        out->subgroup.size = sg.subgroupSize;
        out->subgroup.stages = sg.supportedStages;
        out->subgroup.ops = sg.supportedOperations;
        if (want_sc) {
            out->subgroup.has_control = true;
            out->subgroup.min_size = sc.minSubgroupSize;
            out->subgroup.max_size = sc.maxSubgroupSize;
        }
    } else {
        out->skipped.push_back(gprop2 ? "subgroup:api_below_1_1" : "subgroup:no_properties2_command");
    }

    // Format features.
    for (int64_t f : chaos_format_list()) {
        VkFormatProperties fp{};
        FormatCaps c;
        c.format = f;
        const char* nm = opt.format_name ? opt.format_name(f) : nullptr;
        c.name = nm && *nm ? nm : "VK_FORMAT_" + std::to_string(f);
        if (!format_queryable(f, id.api_version, out->exts)) {
            c.queried = false;
            out->formats.push_back(std::move(c));
            continue;
        }
        gfmt(pd, static_cast<VkFormat>(f), &fp);
        c.linear = fp.linearTilingFeatures;
        c.optimal = fp.optimalTilingFeatures;
        c.buffer = fp.bufferFeatures;
        out->formats.push_back(std::move(c));
    }
    return true;
}

// ---- logging -------------------------------------------------------------------------------------------------------

void log_chaos_diff(const ChaosDiff& d, const ChaosDeviceInfo& a, const ChaosDeviceInfo& b) {
    for (const ChaosRecord& r : d.records) WDB_LOG_INFO("%s", format_record(r).c_str());
    for (const std::string& s : a.skipped) WDB_LOG_WARN("CHAOS_DIFF_SKIPPED side=A section=%s", s.c_str());
    for (const std::string& s : b.skipped) WDB_LOG_WARN("CHAOS_DIFF_SKIPPED side=B section=%s", s.c_str());
    WDB_LOG_INFO("%s", format_summary(d.counts).c_str());
}

ChaosDiff chaos_log_report(const DeviceIdentity& ida, const ChaosDeviceInfo& a, const DeviceIdentity& idb, const ChaosDeviceInfo& b) {
    ChaosDiff d = diff_chaos(ida, a, idb, b);
    log_chaos_diff(d, a, b);
    return d;
}

bool claim_chaos_report(std::atomic<bool>* flag) {
    static std::atomic<bool> process_flag{false};
    return !(flag ? flag : &process_flag)->exchange(true);
}

ChaosGate chaos_after_bring_up(bool chaos, bool hetero, bool report_due, const std::string& diff, const ChaosHooks& hooks) {
    ChaosGate g;
    if (!chaos) return g;
    if (report_due && hooks.report) hooks.report();
    // Chaos exec (docs/CHAOS_EXEC.md 3.1): a hetero B is kept and executes; the pair (memory-type map, queue map, intersection) is built
    // by the caller. The report_only fallback is retired; tear_down_b is never called here any more.
    (void)hetero;
    (void)diff;
    return g;
}

ChaosDiff chaos_report(const ChaosSide& a, const ChaosSide& b, const ChaosCollect& tables) {
    ChaosDeviceInfo ia, ib;
    ChaosCollect ca = tables, cb = tables;
    ca.props2 = a.props2;
    cb.props2 = b.props2;
    ca.instance_api = a.instance_api;
    cb.instance_api = b.instance_api;
    if (!collect_chaos_info(a.gipa, a.inst, a.pd, *a.id, ca, &ia)) ia.skipped.push_back("all:cannot_query_physical_device");
    if (!collect_chaos_info(b.gipa, b.inst, b.pd, *b.id, cb, &ib)) ib.skipped.push_back("all:cannot_query_physical_device");
    return chaos_log_report(*a.id, ia, *b.id, ib);
}

}  // namespace wdb::mirror
