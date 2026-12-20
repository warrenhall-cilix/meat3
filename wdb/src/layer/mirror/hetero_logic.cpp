// Chaos exec: the pure decisions of hetero.h (docs/CHAOS_EXEC.md). No Vulkan calls, no logging.
#include "layer/mirror/hetero.h"

#include <algorithm>
#include <cstring>

#include "common/config.h"
#include "common/pci.h"
#include "layer/mirror/host_import_logic.h"

namespace wdb::mirror::hetero {

const char* to_string(MapHow h) {
    switch (h) {
        case MapHow::Equal: return "equal";
        case MapHow::Class: return "class";
        case MapHow::None: break;
    }
    return "none";
}

MemTypeMap::MemTypeMap() {
    for (uint32_t i = 0; i < VK_MAX_MEMORY_TYPES; ++i) {
        b[i] = kNone;
        how[i] = MapHow::None;
    }
}

MemTypeMap map_memory_types(const std::vector<MemTypeId>& a, const std::vector<MemTypeId>& b) {
    MemTypeMap m;
    m.count_a = static_cast<uint32_t>(std::min<size_t>(a.size(), VK_MAX_MEMORY_TYPES));
    for (uint32_t i = 0; i < m.count_a; ++i) {
        const uint32_t fa = a[i].flags;
        for (uint32_t j = 0; j < b.size() && j < VK_MAX_MEMORY_TYPES; ++j)
            if (b[j].flags == fa) {
                m.b[i] = j;
                m.how[i] = MapHow::Equal;
                break;
            }
        if (m.b[i] != kNone) continue;
        for (uint32_t j = 0; j < b.size() && j < VK_MAX_MEMORY_TYPES; ++j) {
            const uint32_t fb = b[j].flags;
            if ((fb & fa) == fa && (fb & kClassBits) == (fa & kClassBits)) {
                m.b[i] = j;
                m.how[i] = MapHow::Class;
                break;
            }
        }
    }
    return m;
}

QueueMap::QueueMap() {
    for (uint32_t& f : b_family) f = kNone;
}

bool granularity_ok(VkExtent3D a, VkExtent3D b) {
    if (a.width == 0 && a.height == 0 && a.depth == 0) return b.width == 0 && b.height == 0 && b.depth == 0;
    if (b.width == 0 && b.height == 0 && b.depth == 0) return false;  // B whole mips only, A finer
    return b.width <= a.width && b.height <= a.height && b.depth <= a.depth;
}

QueueMap map_queue_families(const std::vector<QFam>& a, const std::vector<QFam>& b) {
    QueueMap m;
    m.count_a = static_cast<uint32_t>(std::min<size_t>(a.size(), 32));
    for (uint32_t i = 0; i < m.count_a; ++i) {
        VkQueueFlags need = a[i].flags & kUsedQueueBits;
        // A sparse-only family (RADV's last family): no command buffers, but an application may create its queue and submit
        // semaphore-only batches to it (vkd3d-proton does, at device teardown on the tester's pair: chaos_queue_unmapped). It maps to
        // B's lowest family with SPARSE_BINDING, so those batches mirror instead of degrading B. Video / optical flow: kNone.
        if (!need && (a[i].flags & VK_QUEUE_SPARSE_BINDING_BIT)) need = VK_QUEUE_SPARSE_BINDING_BIT;
        if (!need) continue;
        for (uint32_t j = 0; j < b.size(); ++j) {
            VkQueueFlags have = b[j].flags;
            if (have & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) have |= VK_QUEUE_TRANSFER_BIT;
            if ((have & need) != need || b[j].count == 0) continue;
            if (!granularity_ok(a[i].gran, b[j].gran)) continue;
            if (a[i].ts_bits != 0 && b[j].ts_bits == 0) continue;
            m.b_family[i] = j;
            break;
        }
    }
    return m;
}

QSlot map_queue(const QueueMap& m, const std::vector<QFam>& b, uint32_t a_family, uint32_t a_index) {
    const uint32_t f = m.at(a_family);
    if (f == kNone || f >= b.size() || b[f].count == 0) return QSlot{};
    return QSlot{f, std::min(a_index, b[f].count - 1)};
}

uint32_t plan_b_queue_infos(const VkDeviceQueueCreateInfo* app, uint32_t n, const QueueMap& m, const std::vector<QFam>& b, BQueueInfo* out,
                            uint32_t cap) {
    uint32_t k = 0;
    for (uint32_t i = 0; app && i < n; ++i) {
        const VkDeviceQueueCreateInfo& q = app[i];
        if (q.flags != 0) continue;
        for (uint32_t x = 0; x < q.queueCount; ++x) {
            const QSlot s = map_queue(m, b, q.queueFamilyIndex, x);
            if (s.family == kNone || s.index >= 16) continue;
            uint32_t at = k;
            for (uint32_t j = 0; j < k; ++j)
                if (out[j].family == s.family) at = j;
            if (at == k) {
                if (k >= cap) continue;
                out[k] = BQueueInfo{};
                out[k].family = s.family;
                ++k;
            }
            BQueueInfo& bi = out[at];
            bi.count = std::max(bi.count, s.index + 1);
            const float p = q.pQueuePriorities ? q.pQueuePriorities[x] : 1.0f;
            bi.prio[s.index] = std::max(bi.prio[s.index], p);
        }
    }
    return k;
}

Sharing map_sharing(VkSharingMode mode, const uint32_t* fams, uint32_t n, const QueueMap& m, uint32_t* out, uint32_t cap) {
    Sharing s;
    if (mode != VK_SHARING_MODE_CONCURRENT || !fams) return s;
    uint32_t k = 0;
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t f = m.at(fams[i]);
        if (f == kNone) continue;
        bool dup = false;
        for (uint32_t j = 0; j < k; ++j) dup = dup || out[j] == f;
        if (!dup && k < cap) out[k++] = f;
    }
    if (k < 2) return s;
    s.mode = VK_SHARING_MODE_CONCURRENT;
    s.n = k;
    return s;
}

namespace {
bool special(uint32_t f) { return f == VK_QUEUE_FAMILY_IGNORED || f == VK_QUEUE_FAMILY_EXTERNAL || f == VK_QUEUE_FAMILY_FOREIGN_EXT; }
}  // namespace

uint32_t map_family_value(uint32_t a_family, const QueueMap& m, bool* unmapped) {
    if (special(a_family)) return a_family;
    const uint32_t f = m.at(a_family);
    if (f == kNone) {
        if (unmapped) *unmapped = true;
        return VK_QUEUE_FAMILY_IGNORED;
    }
    return f;
}

BarrierRewrite rewrite_barrier_families(uint32_t src, uint32_t dst, uint32_t cb_family, const QueueMap& m) {
    const uint32_t I = VK_QUEUE_FAMILY_IGNORED;
    if (src == dst || src == I || dst == I) return {map_family_value(src, m, nullptr), map_family_value(dst, m, nullptr), true};
    if (special(src) || special(dst)) return {map_family_value(src, m, nullptr), map_family_value(dst, m, nullptr), true};
    const uint32_t ms = m.at(src), mdst = m.at(dst);
    if (ms != kNone && mdst != kNone && ms != mdst) return {ms, mdst, true};
    // Both map to one B family (or either is unmapped): no ownership transfer on B. The release half keeps the transition, the
    // acquire half drops it, so B transitions once.
    if (cb_family == dst && cb_family != src) return {I, I, false};
    return {I, I, true};
}

uint32_t restrict_type_bits(uint32_t a_bits, uint32_t b_bits, const MemTypeMap& m) {
    uint32_t out = 0;
    for (uint32_t i = 0; i < 32 && i < m.count_a; ++i) {
        if (!((a_bits >> i) & 1u)) continue;
        const uint32_t j = m.b[i];
        if (j != kNone && j < 32 && ((b_bits >> j) & 1u)) out |= 1u << i;
    }
    return out;
}

MergedReqs merge_reqs(const Reqs& a, const Reqs& b, const MemTypeMap& m) {
    MergedReqs r;
    r.differ = a.size != b.size || a.alignment != b.alignment || a.prefers_dedicated != b.prefers_dedicated ||
               a.requires_dedicated != b.requires_dedicated;
    const uint32_t bits = restrict_type_bits(a.bits, b.bits, m);
    if (bits != a.bits) r.differ = true;
    if (bits == 0 && a.bits != 0) {
        r.out = a;
        r.b_unmapped = true;
        return r;
    }
    // A dedicated allocation must be exactly the resource's own size on A (VUID-VkMemoryDedicatedAllocateInfo-image-01433 /
    // buffer-01435), and A requiring one cannot drop it: when A requires it the application is shown A's size, so A never holds less
    // than the application maps, flushes or invalidates. B, if larger, allocates its own size (merge_dedicated). check.defects b.
    r.out.size = a.requires_dedicated ? a.size : std::max(a.size, b.size);
    r.out.alignment = std::max(a.alignment, b.alignment);
    r.out.bits = bits;
    r.out.prefers_dedicated = a.prefers_dedicated || b.prefers_dedicated;
    r.out.requires_dedicated = a.requires_dedicated || b.requires_dedicated;
    return r;
}

uint32_t pick_import_type_b(const VkMemoryPropertyFlags* flags, uint32_t count, uint32_t bits, uint32_t hint, VkMemoryPropertyFlags want) {
    const uint32_t t = pick_host_import_type(flags, count, bits, hint, want, HostImportRelax::CachedOrDeviceLocal);  // ruling 48 (b): one rule
    return t == kNoImportType ? kNone : t;
}

void normalise_linear_layout(VkSubresourceLayout* l, uint32_t array_layers, VkImageType type) {
    if (!l) return;
    if (array_layers <= 1) l->arrayPitch = 0;
    if (type != VK_IMAGE_TYPE_3D) l->depthPitch = 0;
}

bool linear_layouts_equal(const VkSubresourceLayout* a, const VkSubresourceLayout* b, uint32_t n) {
    for (uint32_t i = 0; i < n; ++i)
        if (a[i].offset != b[i].offset || a[i].rowPitch != b[i].rowPitch || a[i].arrayPitch != b[i].arrayPitch || a[i].depthPitch != b[i].depthPitch)
            return false;
    return true;
}

DedicatedPlan merge_dedicated(uint64_t app_size, uint64_t a_size, uint64_t b_size, bool a_requires, bool b_requires) {
    DedicatedPlan p;
    const uint64_t own[2] = {a_size, b_size};
    const bool req[2] = {a_requires, b_requires};
    for (int d = 0; d < 2; ++d) {
        p.size[d] = app_size;
        if (own[d] == 0 || own[d] == app_size) continue;
        if (own[d] > app_size || req[d]) {
            p.size[d] = own[d];
        } else {
            p.keep[d] = false;
        }
    }
    return p;
}

bool strict_fails(bool strict, bool chaos, bool hetero, const std::string& reason) {
    if (!strict) return false;
    if (chaos && (hetero || reason.compare(0, 6, "chaos_") == 0)) return false;
    return true;
}

AppExtRoute route_app_ext(bool visible, bool pair, bool b_has) {
    AppExtRoute r;
    if (!visible) {
        r.why = "hidden_in_mirror_mode";
        return r;
    }
    r.a = true;
    r.b = !pair || b_has;
    if (!r.b) r.why = "chaos_not_on_b";
    return r;
}

namespace {
template <class T>
T rd(const void* base, uint32_t off) {
    T v;
    std::memcpy(&v, static_cast<const uint8_t*>(base) + off, sizeof v);
    return v;
}
template <class T>
void wr(void* base, uint32_t off, T v) {
    std::memcpy(static_cast<uint8_t*>(base) + off, &v, sizeof v);
}
bool pow2(uint64_t v) { return v != 0 && (v & (v - 1)) == 0; }
bool alignment_like(const char* n) {
    return std::strstr(n, "Alignment") || std::strstr(n, "Granularity") || std::strstr(n, "AtomSize");
}
template <class T>
bool merge_num(void* a, const void* b, uint32_t off, gen::MergeRule r) {
    const T va = rd<T>(a, off), vb = rd<T>(b, off);
    T v = va;
    switch (r) {
        case gen::MergeRule::Min: v = vb < va ? vb : va; break;
        case gen::MergeRule::Max: v = vb > va ? vb : va; break;
        default: break;
    }
    if (v != va) wr<T>(a, off, v);
    return v != va;
}
}  // namespace

void merge_struct(const gen::MergeStruct& s, void* a, const void* b, MergeReport* rep) {
    for (uint32_t i = 0; i < s.count; ++i) {
        const gen::MergeMember& m = s.members[i];
        const std::string where = std::string(s.name) + "." + m.name;
        bool changed = false;
        if (m.rule == gen::MergeRule::A) continue;
        if (m.rule == gen::MergeRule::Nested) {
            if (m.nested) merge_struct(*m.nested, static_cast<uint8_t*>(a) + m.offset, static_cast<const uint8_t*>(b) + m.offset, rep);
            continue;
        }
        if (m.rule == gen::MergeRule::Eq) {
            if (std::memcmp(static_cast<const uint8_t*>(a) + m.offset, static_cast<const uint8_t*>(b) + m.offset, m.size) != 0 && rep)
                rep->unmerged.push_back(where);
            continue;
        }
        const uint32_t n = m.count ? m.count : 1;
        const uint32_t el = m.size / n;
        for (uint32_t k = 0; k < n; ++k) {
            const uint32_t off = m.offset + k * el;
            switch (m.kind) {
                case gen::MergeKind::U32:
                case gen::MergeKind::Flags32:
                    if (m.rule == gen::MergeRule::And) {
                        const uint32_t v = rd<uint32_t>(a, off) & rd<uint32_t>(b, off);
                        changed |= v != rd<uint32_t>(a, off);
                        wr<uint32_t>(a, off, v);
                    } else {
                        if (m.rule == gen::MergeRule::Max && alignment_like(m.name) && rep &&
                            (!pow2(rd<uint32_t>(a, off)) || !pow2(rd<uint32_t>(b, off))) && rd<uint32_t>(a, off) != rd<uint32_t>(b, off))
                            rep->nonpow2.push_back(where);
                        changed |= merge_num<uint32_t>(a, b, off, m.rule);
                    }
                    break;
                case gen::MergeKind::U64:
                case gen::MergeKind::Flags64:
                    if (m.rule == gen::MergeRule::And) {
                        const uint64_t v = rd<uint64_t>(a, off) & rd<uint64_t>(b, off);
                        changed |= v != rd<uint64_t>(a, off);
                        wr<uint64_t>(a, off, v);
                    } else {
                        if (m.rule == gen::MergeRule::Max && alignment_like(m.name) && rep &&
                            (!pow2(rd<uint64_t>(a, off)) || !pow2(rd<uint64_t>(b, off))) && rd<uint64_t>(a, off) != rd<uint64_t>(b, off))
                            rep->nonpow2.push_back(where);
                        changed |= merge_num<uint64_t>(a, b, off, m.rule);
                    }
                    break;
                case gen::MergeKind::I32:
                case gen::MergeKind::Enum:
                    if (m.rule == gen::MergeRule::Pick) {
                        const int32_t va = rd<int32_t>(a, off), vb = rd<int32_t>(b, off);
                        int ia = -1, ib = -1;
                        for (uint32_t p = 0; p < m.npick; ++p) {
                            if (m.pick[p] == va) ia = static_cast<int>(p);
                            if (m.pick[p] == vb) ib = static_cast<int>(p);
                        }
                        if (ia < 0 || ib < 0) {
                            if (va != vb && rep) rep->unmerged.push_back(where);
                        } else if (ib < ia) {
                            wr<int32_t>(a, off, vb);
                            changed = true;
                        }
                    } else {
                        changed |= merge_num<int32_t>(a, b, off, m.rule);
                    }
                    break;
                case gen::MergeKind::I64: changed |= merge_num<int64_t>(a, b, off, m.rule); break;
                case gen::MergeKind::F32:
                    if (m.rule == gen::MergeRule::Range) {
                        if (k == 0) changed |= merge_num<float>(a, b, off, gen::MergeRule::Max);
                        else changed |= merge_num<float>(a, b, off, gen::MergeRule::Min);
                    } else {
                        changed |= merge_num<float>(a, b, off, m.rule);
                    }
                    break;
                case gen::MergeKind::Bool: {
                    const VkBool32 v = (rd<VkBool32>(a, off) && rd<VkBool32>(b, off)) ? VK_TRUE : VK_FALSE;
                    if (m.rule == gen::MergeRule::And && v != rd<VkBool32>(a, off)) {
                        wr<VkBool32>(a, off, v);
                        changed = true;
                    }
                    break;
                }
                case gen::MergeKind::Extent2D:
                    changed |= merge_num<uint32_t>(a, b, off, m.rule);
                    changed |= merge_num<uint32_t>(a, b, off + 4, m.rule);
                    break;
                default: break;  // Bytes, Opaque, Ptr, Struct: rule a only (the generator enforces it)
            }
        }
        if (changed && rep) ++rep->changed;
    }
}

std::vector<VkExtensionProperties> intersect_exts(const std::vector<VkExtensionProperties>& a, const std::vector<VkExtensionProperties>& b,
                                                  const HideSet& hide) {
    std::vector<VkExtensionProperties> out;
    for (const VkExtensionProperties& e : a) {
        if (hide.hides(e.extensionName)) continue;
        for (const VkExtensionProperties& f : b) {
            if (std::strncmp(e.extensionName, f.extensionName, VK_MAX_EXTENSION_NAME_SIZE) != 0) continue;
            VkExtensionProperties k = e;
            k.specVersion = std::min(e.specVersion, f.specVersion);
            out.push_back(k);
            break;
        }
    }
    return out;
}

uint32_t and_features(const gen::FeatureStructInfo& fi, void* a, const void* b) {
    uint32_t cleared = 0;
    for (uint32_t i = 0; i < fi.member_count; ++i) {
        auto* pa = reinterpret_cast<VkBool32*>(static_cast<uint8_t*>(a) + fi.members[i].offset);
        const VkBool32 vb = b ? *reinterpret_cast<const VkBool32*>(static_cast<const uint8_t*>(b) + fi.members[i].offset) : VK_FALSE;
        if (*pa && !vb) {
            *pa = VK_FALSE;
            ++cleared;
        }
    }
    return cleared;
}

VkFormatProperties merge_format(const VkFormatProperties& a, const VkFormatProperties& b) {
    return VkFormatProperties{a.linearTilingFeatures & b.linearTilingFeatures, a.optimalTilingFeatures & b.optimalTilingFeatures,
                              a.bufferFeatures & b.bufferFeatures};
}

VkFormatProperties3 merge_format3(const VkFormatProperties3& a, const VkFormatProperties3& b) {
    VkFormatProperties3 r = a;
    r.linearTilingFeatures = a.linearTilingFeatures & b.linearTilingFeatures;
    r.optimalTilingFeatures = a.optimalTilingFeatures & b.optimalTilingFeatures;
    r.bufferFeatures = a.bufferFeatures & b.bufferFeatures;
    return r;
}

VkResult merge_image_format(VkResult ra, const VkImageFormatProperties& a, VkResult rb, const VkImageFormatProperties& b,
                            VkImageFormatProperties* out) {
    if (ra == VK_ERROR_FORMAT_NOT_SUPPORTED || rb == VK_ERROR_FORMAT_NOT_SUPPORTED) {
        if (out) *out = VkImageFormatProperties{};
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    }
    if (ra < 0 || rb < 0) {
        if (out) *out = VkImageFormatProperties{};
        return ra < 0 ? ra : rb;
    }
    if (out) {
        out->maxExtent.width = std::min(a.maxExtent.width, b.maxExtent.width);
        out->maxExtent.height = std::min(a.maxExtent.height, b.maxExtent.height);
        out->maxExtent.depth = std::min(a.maxExtent.depth, b.maxExtent.depth);
        out->maxMipLevels = std::min(a.maxMipLevels, b.maxMipLevels);
        out->maxArrayLayers = std::min(a.maxArrayLayers, b.maxArrayLayers);
        out->sampleCounts = a.sampleCounts & b.sampleCounts;
        out->maxResourceSize = std::min(a.maxResourceSize, b.maxResourceSize);
    }
    return ra;
}

LayoutSupport merge_layout_support(const LayoutSupport& a, const LayoutSupport& b) {
    LayoutSupport r = a;
    r.supported = a.supported && b.supported;
    if (a.has_var) r.max_var = b.has_var ? std::min(a.max_var, b.max_var) : a.max_var;
    return r;
}

bool force_subgroup(uint32_t a_size, uint32_t b_min, uint32_t b_max, VkShaderStageFlags b_stages, VkShaderStageFlagBits stage,
                    VkPipelineShaderStageCreateFlags flags, bool has_required) {
    if (has_required || a_size == 0) return false;
    if (flags & (VK_PIPELINE_SHADER_STAGE_CREATE_ALLOW_VARYING_SUBGROUP_SIZE_BIT | VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT)) return false;
    if (!(b_stages & stage)) return false;
    return a_size >= b_min && a_size <= b_max && b_min != b_max;
}

std::string chaos_reason(const std::string& reason) { return reason.rfind("chaos_", 0) == 0 ? reason : "chaos_" + reason; }

bool budget_admit(uint64_t used, uint64_t size, uint64_t cap) {
    if (cap == 0) return true;
    if (size > cap || used > cap) return false;
    return used <= cap - size;
}

uint64_t parse_b_max_mb(const std::string& text, bool* bad) {
    if (bad) *bad = false;
    const std::string t = trim(text);
    if (t.empty()) return 256;
    uint64_t v = 0;
    for (char ch : t) {
        if (ch < '0' || ch > '9' || v > 1000000) {
            if (bad) *bad = true;
            return 256;
        }
        v = v * 10 + static_cast<uint64_t>(ch - '0');
    }
    if (v < 1 || v > 65536) {
        if (bad) *bad = true;
        return 256;
    }
    return v;
}

bool same_driver(const DeviceIdentity& a, const DeviceIdentity& b) {
    if (!a.has_driver || !b.has_driver || a.driver_id != b.driver_id) return false;
    if (a.has_id && b.has_id && a.driver_uuid != b.driver_uuid) return false;
    return true;
}

bool replay_allowed(const DeviceIdentity& a, const DeviceIdentity& b, bool a_capture_replay, bool b_capture_replay) {
    return same_driver(a, b) && a_capture_replay && b_capture_replay;
}

bool parse_xreplay(const std::string& text, bool* bad) {
    if (bad) *bad = false;
    if (text.empty() || text == "off") return false;
    if (text == "probe") return true;
    if (bad) *bad = true;
    return false;
}

XReplayRun xreplay_run(bool pair_xreplay, const char* pair_skip, bool replay_allowed, bool app_bda, bool created_with_replay) {
    XReplayRun r;
    if (replay_allowed) return r;  // same driver: H11's probe, nothing of ruling 42
    if (!pair_xreplay) {
        r.skip = pair_skip && std::string(pair_skip) != "off" ? pair_skip : nullptr;
        return r;
    }
    if (!app_bda) r.skip = "app_no_bda";
    else if (!created_with_replay) r.skip = "not_created";
    else r.run = true;
    return r;
}

const char* xreplay_refusal(bool knob, bool two_card, const DeviceIdentity& a, const DeviceIdentity& b, bool a_capture_replay, bool b_capture_replay) {
    if (!knob) return "off";
    if (same_driver(a, b)) return "same_driver";  // H11's own replay applies
    if (!two_card) return "not_two_card";
    if (!b.has_driver) return "b_driver_unknown";
    if (b.driver_id == static_cast<uint32_t>(VK_DRIVER_ID_NVIDIA_PROPRIETARY)) return "b_nvidia";
    if (b.driver_id != static_cast<uint32_t>(VK_DRIVER_ID_MESA_RADV)) return "b_not_radv";
    if (!a_capture_replay || !b_capture_replay) return "no_capture_replay";
    return nullptr;
}

bool shared_queue_wait_unsafe(bool b_queue_shared, uint64_t wait_value, uint64_t b_known) { return b_queue_shared && wait_value > b_known; }

bool pair_usable(const std::vector<MemTypeId>& a_types, const MemTypeMap& mem, const std::vector<QFam>& a_fams, const QueueMap& q,
                 std::string* why) {
    for (uint32_t i = 0; i < a_fams.size(); ++i) {
        if (!(a_fams[i].flags & VK_QUEUE_GRAPHICS_BIT)) continue;
        if (q.at(i) == kNone) {
            if (why) *why = "A's graphics family " + std::to_string(i) + " maps to no B family";
            return false;
        }
        break;
    }
    bool dl = false, hv = false;
    for (uint32_t i = 0; i < a_types.size() && i < VK_MAX_MEMORY_TYPES; ++i) {
        if (mem.at(i) == kNone) continue;
        if (a_types[i].flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) dl = true;
        if (a_types[i].flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) hv = true;
    }
    if (!dl || !hv) {
        if (why) *why = std::string("no ") + (!dl ? "DEVICE_LOCAL" : "HOST_VISIBLE") + " memory type of A maps to a B type";
        return false;
    }
    return true;
}

std::string queue_flags_str(VkQueueFlags f) {
    static const struct {
        VkQueueFlags bit;
        const char* name;
    } kBits[] = {{VK_QUEUE_GRAPHICS_BIT, "G"},          {VK_QUEUE_COMPUTE_BIT, "C"},          {VK_QUEUE_TRANSFER_BIT, "T"},
                 {VK_QUEUE_SPARSE_BINDING_BIT, "SB"},   {VK_QUEUE_PROTECTED_BIT, "P"},        {VK_QUEUE_VIDEO_DECODE_BIT_KHR, "VD"},
                 {VK_QUEUE_VIDEO_ENCODE_BIT_KHR, "VE"}, {VK_QUEUE_OPTICAL_FLOW_BIT_NV, "OF"}};
    std::string s;
    for (const auto& b : kBits)
        if (f & b.bit) s += (s.empty() ? "" : "|") + std::string(b.name);
    return s.empty() ? "-" : s;
}

bool proxy_fits_b(VkResult r, const VkImageFormatProperties& p, uint32_t width, uint32_t height, uint32_t layers) {
    return r == VK_SUCCESS && p.maxExtent.width >= width && p.maxExtent.height >= height && p.maxArrayLayers >= layers;
}

uint32_t b_family_or_same(const QueueMap* m, uint32_t a_family) { return m ? m->at(a_family) : a_family; }

}  // namespace wdb::mirror::hetero
