// The memory type an import of host memory (a host pointer, or another device's dma-buf of host-visible memory) goes into.
// Pure (no Vulkan calls): one rule for the mirror's hostptr rung on A and B, and for B's imports under a mismatched pair
// (hetero::pick_import_type_b). DECISIONS-addendum-4 ruling 48 (b); tests: tests/unit/test_hetero.cpp, test_memrung.cpp.
#pragma once

#include <vulkan/vulkan.h>

#include <cstdint>

namespace wdb::mirror {

// How far an import's type may stray from the type the application asked for when no type of `bits` has exactly its flags.
enum class HostImportRelax : uint8_t {
    // Ruling 48 (b), every pair: the flags may differ only by HOST_CACHED (either way). RADV offers host-pointer imports only
    // in its HV|HC|HCACHED type, while the upload types the application maps are HV|HC (GTT) and DL|HV|HC (ReBAR): HV|HC is
    // shared through the cached type, ReBAR stays where it was (DEVICE_LOCAL is a different class: never taken or dropped).
    CachedOnly,
    // Mismatched pair (docs/CHAOS_EXEC.md 3.7 item 4), B's import only: CachedOnly, and DEVICE_LOCAL may also go (the imported
    // memory is system memory whatever B's type says; B's GPU reads it, the layer never CPU-maps B's import).
    CachedOrDeviceLocal,
};

inline constexpr uint32_t kNoImportType = UINT32_MAX;

// `flags`: the importer's table (count entries), `bits`: what the importer allows for this import, `hint`: the preferred type
// (the application's, or the mapped B type), `want`: the flags the import must have. First `hint` when its flags are `want`,
// then the lowest allowed type with exactly `want`; then, only when `want` is HOST_VISIBLE, the lowest allowed type that keeps
// want's HOST_VISIBLE | HOST_COHERENT, adds nothing but HOST_CACHED and drops nothing but HOST_CACHED (and DEVICE_LOCAL under
// CachedOrDeviceLocal). Never across classes: no AMD device-coherent / uncached, protected or RDMA bit is added or dropped,
// coherence is never lost. kNoImportType when nothing qualifies.
inline uint32_t pick_host_import_type(const VkMemoryPropertyFlags* flags, uint32_t count, uint32_t bits, uint32_t hint, VkMemoryPropertyFlags want,
                                      HostImportRelax relax) {
    const uint32_t n = count < 32 ? count : 32;
    auto allowed = [&](uint32_t i) { return i < n && ((bits >> i) & 1u); };
    if (allowed(hint) && flags[hint] == want) return hint;
    for (uint32_t i = 0; i < n; ++i)
        if (allowed(i) && flags[i] == want) return i;
    if (!(want & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) return kNoImportType;
    VkMemoryPropertyFlags may_differ = VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    if (relax == HostImportRelax::CachedOrDeviceLocal) may_differ |= VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    const VkMemoryPropertyFlags keep = want & (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    for (uint32_t i = 0; i < n; ++i) {
        if (!allowed(i) || (flags[i] & keep) != keep) continue;
        const VkMemoryPropertyFlags diff = flags[i] ^ want;
        const VkMemoryPropertyFlags added = flags[i] & ~want;
        if ((diff & ~may_differ) == 0 && (added & ~VK_MEMORY_PROPERTY_HOST_CACHED_BIT) == 0) return i;
    }
    return kNoImportType;
}

// The A types an allocation of which the hostptr rung can share: a bit per type of A's table whose own flags have an import type
// among `bits_a` (what vkGetMemoryHostPointerPropertiesEXT allows on A, probed once per device) under CachedOnly. On RADV the
// ReBAR types (DEVICE_LOCAL | HOST_VISIBLE) never do: a host pointer is system memory (kit-f, DXVK 2.5.1: one mmap and one failed
// import per ReBAR allocation, and a WARN). `bits_a` unknown (the probe failed): every type, the attempt decides as before.
inline uint32_t hostptr_importable_types(const VkMemoryPropertyFlags* flags, uint32_t count, uint32_t bits_a, bool bits_known) {
    const uint32_t n = count < 32 ? count : 32;
    if (!bits_known) return n >= 32 ? 0xffffffffu : ((1u << n) - 1u);
    uint32_t m = 0;
    for (uint32_t i = 0; i < n; ++i)
        if (pick_host_import_type(flags, n, bits_a, i, flags[i], HostImportRelax::CachedOnly) != kNoImportType) m |= 1u << i;
    return m;
}

// The rung of one upload allocation of A's type `type` once decide_alloc chose `rung`: hostptr goes straight to shadow (its
// final rung) when the type cannot take a host-pointer import at all, with no attempt and no fall-back line. Other rungs as given.
template <typename Rung>
inline Rung hostptr_rung_for_type(Rung rung, Rung hostptr, Rung shadow, uint32_t importable_types, uint32_t type) {
    if (rung != hostptr) return rung;
    return (type < 32 && ((importable_types >> type) & 1u)) ? rung : shadow;
}

// The same over a VkPhysicalDeviceMemoryProperties.
inline uint32_t pick_host_import_type(const VkPhysicalDeviceMemoryProperties& mp, uint32_t bits, uint32_t hint, VkMemoryPropertyFlags want,
                                      HostImportRelax relax) {
    VkMemoryPropertyFlags f[VK_MAX_MEMORY_TYPES];
    const uint32_t n = mp.memoryTypeCount < VK_MAX_MEMORY_TYPES ? mp.memoryTypeCount : VK_MAX_MEMORY_TYPES;
    for (uint32_t i = 0; i < n; ++i) f[i] = mp.memoryTypes[i].propertyFlags;
    return pick_host_import_type(f, n, bits, hint, want, relax);
}

}  // namespace wdb::mirror
