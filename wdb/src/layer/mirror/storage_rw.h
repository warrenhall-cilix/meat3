// Mirror mode, writability of storage descriptor bindings (docs/DESIGN.md, WP11b): whether any shader may write what is
// bound at a (descriptor set layout, binding). Every reflected pipeline (spirv_reflect.h) is mapped through its pipeline
// layout to the set layouts, and each storage binding it declares is marked read-only or writable there. The union is
// sticky: a binding is writable as soon as one pipeline lacks NonWritable on it; it is unknown until a pipeline that uses
// it has been reflected (counted as possibly written).
//
// DslInfo hangs off a VkDescriptorSetLayout wrapper (Wrapped::ext) and is shared, reference counted, with the pipeline
// layouts and descriptor sets made from it (both may outlive the set layout). PlInfo hangs off a VkPipelineLayout wrapper.
// SetRecord: the upload-class storage descriptors of a descriptor set (re-evaluated at bind, carried by copies).
// Header-only so it can be unit-tested (tests/unit/test_spirv_reflect.cpp).
#pragma once

#include <vulkan/vulkan.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <new>
#include <vector>

#include "layer/mirror/spirv_reflect.h"

namespace wdb::mirror {

enum class BindRw : uint8_t { Unknown, ReadOnly, Writable };
// The rw= of MIRROR_SHADOW_STORAGE_BIND.
inline const char* to_string(BindRw r) { return r == BindRw::Writable ? "1" : r == BindRw::ReadOnly ? "0" : "unknown"; }

// A descriptor type a shader can write through.
inline bool storage_descriptor(VkDescriptorType t) {
    return t == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER || t == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC || t == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER ||
           t == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE || t == VK_DESCRIPTOR_TYPE_MUTABLE_EXT;
}

// Ruling 60: may a writable storage binding the reflection found be a buffer? A storage buffer and a storage texel buffer (OpTypeImage
// Dim Buffer) are; a storage image (any other Dim) is not, whatever the set layout says (a MUTABLE_EXT binding included: the shader's
// declaration says which kind of descriptor it reads there). Images are section 17's (dependency synchronisation).
inline bool may_write_buffer(const spirv::StorageBinding& b) { return !b.image || b.texel; }

// Bumped whenever a reflected pipeline changes what a binding is known to be (DslInfo::note): a descriptor set whose upload-class
// storage entries were classified at an older generation is re-evaluated when it is bound (memory.cpp note_bound_set).
inline std::atomic<uint32_t>& storage_rw_gen() {
    static std::atomic<uint32_t> g{1};
    return g;
}

class DslInfo {
public:
    // Every binding with descriptors (rollover needs them all; writability is kept for the storage ones). nullptr on out of memory.
    static DslInfo* make(const VkDescriptorSetLayoutBinding* b, uint32_t n) {
        auto* d = new (std::nothrow) DslInfo;
        if (!d) return nullptr;
        static std::atomic<uint32_t> next_id{0};
        d->id_ = next_id.fetch_add(1, std::memory_order_relaxed) + 1;
        for (uint32_t i = 0; b && i < n; ++i)
            if (b[i].descriptorCount) d->bindings_.push_back({b[i].binding, b[i].descriptorCount, b[i].descriptorType, kNone});
        std::sort(d->bindings_.begin(), d->bindings_.end(), [](const Binding& x, const Binding& y) { return x.num < y.num; });
        d->bindings_.erase(std::unique(d->bindings_.begin(), d->bindings_.end(), [](const Binding& x, const Binding& y) { return x.num == y.num; }),
                           d->bindings_.end());
        size_t ns = 0;
        for (Binding& x : d->bindings_)
            if (storage_descriptor(x.type)) x.seen = ns++;
        d->seen_.reset(new (std::nothrow) std::atomic<uint8_t>[ns ? ns : 1]);
        if (!d->seen_) {
            delete d;
            return nullptr;
        }
        for (size_t i = 0; i < ns; ++i) d->seen_[i].store(0, std::memory_order_relaxed);
        return d;
    }
    void retain() { refs_.fetch_add(1, std::memory_order_relaxed); }
    void release() {
        if (refs_.fetch_sub(1, std::memory_order_acq_rel) == 1) delete this;
    }
    uint32_t id() const { return id_; }  // layout=<id> in MIRROR_REFLECT mutable_binding
    // One reflected use of `binding`: read-only or writable (sticky). True when it changed what lookup() returns.
    bool note(uint32_t binding, bool writable) {
        const size_t i = index(binding);
        if (i == kNone || bindings_[i].seen == kNone) return false;
        const uint8_t bit = writable ? kSeenRw : kSeenRo;
        const uint8_t before = seen_[bindings_[i].seen].fetch_or(bit, std::memory_order_relaxed);
        if (rw_of(before) == rw_of(static_cast<uint8_t>(before | bit))) return false;
        storage_rw_gen().fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    BindRw lookup(uint32_t binding) const {
        const size_t i = index(binding);
        if (i == kNone || bindings_[i].seen == kNone) return BindRw::Unknown;
        return rw_of(seen_[bindings_[i].seen].load(std::memory_order_relaxed));
    }
    VkDescriptorType type(uint32_t binding) const {
        const size_t i = index(binding);
        return i == kNone ? VK_DESCRIPTOR_TYPE_MAX_ENUM : bindings_[i].type;
    }
    bool is_mutable(uint32_t binding) const { return type(binding) == VK_DESCRIPTOR_TYPE_MUTABLE_EXT; }
    // Stage 2b P5 (recon, bindless_binds): a bindless-style layout: a binding of 1024 or more descriptors, a MUTABLE_EXT binding, or
    // an UPDATE_AFTER_BIND_POOL layout (set by on_create_set_layout).
    bool bindless() const {
        if (update_after_bind_) return true;
        for (const Binding& x : bindings_)
            if (x.count >= 1024 || x.type == VK_DESCRIPTOR_TYPE_MUTABLE_EXT) return true;
        return false;
    }
    void set_update_after_bind(bool v) { update_after_bind_ = v; }

    // The parts of a write / copy of `n` descriptors from (binding, elem) as the API attributes them: past the end of a binding
    // it rolls over to element 0 of the next binding that has descriptors. f(binding, first element, count, index in the write of
    // the first). Without a layout, or for a binding it does not have, one part (no rollover).
    template <class F>
    static void segments(const DslInfo* d, uint32_t binding, uint32_t elem, uint32_t n, F&& f) {
        size_t i = d ? d->index(binding) : kNone;
        if (i == kNone) {
            if (n) f(binding, elem, n, 0u);
            return;
        }
        uint32_t base = 0;
        while (n && i < d->bindings_.size()) {
            const uint32_t cnt = d->bindings_[i].count;
            if (elem >= cnt) {
                elem -= cnt;
                ++i;
                continue;
            }
            const uint32_t take = std::min(n, cnt - elem);
            f(d->bindings_[i].num, elem, take, base);
            base += take;
            n -= take;
            elem = 0;
            ++i;
        }
    }
    // The binding and element of descriptor i of a write that starts at (binding, elem).
    static void locate(const DslInfo* d, uint32_t binding, uint32_t elem, uint32_t i, uint32_t* ob, uint32_t* oe) {
        *ob = binding;
        *oe = elem + i;
        segments(d, binding, elem, i + 1, [&](uint32_t b, uint32_t first, uint32_t count, uint32_t base) {
            if (i >= base && i < base + count) {
                *ob = b;
                *oe = first + (i - base);
            }
        });
    }

private:
    static constexpr uint8_t kSeenRo = 1, kSeenRw = 2;
    static constexpr size_t kNone = ~size_t{0};
    struct Binding {
        uint32_t num, count;
        VkDescriptorType type;
        size_t seen;  // index into seen_, kNone for non-storage bindings
    };
    static BindRw rw_of(uint8_t v) { return (v & kSeenRw) ? BindRw::Writable : (v & kSeenRo) ? BindRw::ReadOnly : BindRw::Unknown; }
    DslInfo() = default;
    bool update_after_bind_ = false;
    size_t index(uint32_t binding) const {
        auto it = std::lower_bound(bindings_.begin(), bindings_.end(), binding, [](const Binding& x, uint32_t v) { return x.num < v; });
        return it != bindings_.end() && it->num == binding ? static_cast<size_t>(it - bindings_.begin()) : kNone;
    }
    std::atomic<uint32_t> refs_{1};
    uint32_t id_ = 0;
    std::vector<Binding> bindings_;                 // sorted by binding number, descriptorCount > 0
    std::unique_ptr<std::atomic<uint8_t>[]> seen_;  // per storage binding: kSeenRo | kSeenRw
};

class PlInfo {
public:
    // Holds a reference to every set layout (null entries: sets the layout leaves out, e.g. independent sets).
    static PlInfo* make(DslInfo* const* sets, uint32_t n) {
        auto* p = new (std::nothrow) PlInfo;
        if (!p) return nullptr;
        p->sets_.assign(sets, sets + n);
        for (DslInfo* d : p->sets_)
            if (d) d->retain();
        return p;
    }
    void retain() { refs_.fetch_add(1, std::memory_order_relaxed); }
    void release() {
        if (refs_.fetch_sub(1, std::memory_order_acq_rel) == 1) delete this;
    }
    DslInfo* set(uint32_t i) const { return i < sets_.size() ? sets_[i] : nullptr; }
    // One reflected shader stage of a pipeline made with this layout. on_change(set layout, binding, what it is now) for every
    // binding whose classification changed.
    template <class F>
    void apply(const std::vector<spirv::StorageBinding>& found, F&& on_change) const {
        for (const spirv::StorageBinding& s : found)
            if (DslInfo* d = set(s.set); d && d->note(s.binding, s.writable)) on_change(*d, s.binding, d->lookup(s.binding));
    }
    void apply(const std::vector<spirv::StorageBinding>& found) const {
        apply(found, [](const DslInfo&, uint32_t, BindRw) {});
    }

private:
    PlInfo() = default;
    ~PlInfo() {
        for (DslInfo* d : sets_)
            if (d) d->release();
    }
    std::atomic<uint32_t> refs_{1};
    std::vector<DslInfo*> sets_;
};

// What one pipeline may write through its storage bindings (review F3: decided at draw and dispatch time, per pipeline, not by
// the sticky per-layout union): the VkPipeline wrapper's ext, made by the pipeline create hooks only when a stage may write a
// buffer (storage_rw.cpp); a pipeline without one writes no buffer through descriptors or device addresses. Never changed after
// the pipeline is published; freed with the wrapper.
struct PipeRw {
    std::vector<uint32_t> keys;  // (set << 16) | binding of every binding a stage declares writable that may hold a buffer; sorted, unique
    uint32_t setmask = 0;        // bit s: set s holds one of them (sets above 31 fold into bit 31)
    bool all = false;            // a stage could not be reflected: every storage binding of every set counts as written
    bool bdaw = false;           // a stage stores or does atomics through a device address
    static uint32_t key(uint32_t set, uint32_t binding) { return (set << 16) | (binding & 0xffffu); }
    static uint32_t set_bit(uint32_t set) { return 1u << (set > 31 ? 31 : set); }
    void add(uint32_t set, uint32_t binding) {
        keys.push_back(key(set, binding));
        setmask |= set_bit(set);
    }
    void finish() {
        std::sort(keys.begin(), keys.end());
        keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
    }
    void merge(const PipeRw& o) {
        keys.insert(keys.end(), o.keys.begin(), o.keys.end());
        setmask |= o.setmask;
        all = all || o.all;
        bdaw = bdaw || o.bdaw;
        finish();
    }
    bool writes(uint32_t set, uint32_t binding) const { return all || std::binary_search(keys.begin(), keys.end(), key(set, binding)); }
    bool writes_set(uint32_t set) const { return all || (setmask & set_bit(set)) != 0; }
    bool any() const { return all || bdaw || !keys.empty(); }
};

struct Wrapped;
// One upload-class storage descriptor in a descriptor set (SetRecord): where it points, and how it was last classified.
struct UploadEntry {
    uint32_t binding = 0, elem = 0;
    VkDescriptorType type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    BindRw rw = BindRw::Unknown;  // the binding's writability when last evaluated
    bool noted = false;           // counted and marked as a possible GPU write
    const Wrapped* mem = nullptr; // the VkDeviceMemory wrapper (checked by magic and alloc_id before use)
    uint32_t alloc_id = 0;
    uint64_t off = 0, len = 0;    // bytes in the allocation the descriptor covers
    bool dyn = false;             // a dynamic storage buffer: the bind's offset moves it (counted to the end of the allocation)
};

// Wrapped::ext side record of a VkDescriptorSet (DescSetExt::rec) that holds upload-class storage descriptors, made at the first
// one: lets vkCmdBindDescriptorSets* re-evaluate them when later pipelines change a binding's writability, and lets
// VkCopyDescriptorSet carry them to the destination set. Sets without such descriptors have none (no cost).
struct SetRecord {
    std::mutex mu;
    std::atomic<uint32_t> gen{0};     // storage_rw_gen() when the entries were last evaluated
    std::vector<UploadEntry> entries; // mu

    // Adds an entry, replacing the one at the same slot. mu held.
    void put(const UploadEntry& e) {
        for (UploadEntry& x : entries)
            if (x.binding == e.binding && x.elem == e.elem) {
                x = e;
                return;
            }
        entries.push_back(e);
    }
    // f(entry, index in the range) for the entries a write / copy of n descriptors from (binding, elem) covers. mu held.
    template <class F>
    void in_range(const DslInfo* d, uint32_t binding, uint32_t elem, uint32_t n, F&& f) const {
        DslInfo::segments(d, binding, elem, n, [&](uint32_t b, uint32_t first, uint32_t count, uint32_t base) {
            for (const UploadEntry& x : entries)
                if (x.binding == b && x.elem >= first && x.elem - first < count) f(x, base + (x.elem - first));
        });
    }
    // Drops the entries a write / copy of n descriptors from (binding, elem) overwrites. mu held. Returns how many.
    size_t erase(const DslInfo* d, uint32_t binding, uint32_t elem, uint32_t n) {
        const size_t before = entries.size();
        DslInfo::segments(d, binding, elem, n, [&](uint32_t b, uint32_t first, uint32_t count, uint32_t) {
            entries.erase(std::remove_if(entries.begin(), entries.end(),
                                         [&](const UploadEntry& x) { return x.binding == b && x.elem >= first && x.elem - first < count; }),
                          entries.end());
        });
        return before - entries.size();
    }
};

}  // namespace wdb::mirror
