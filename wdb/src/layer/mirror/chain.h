// pNext chain copying for the hand-written mirror code. The generated walk_pnext() rebuilds chains for the
// generated commands; these helpers cover what it does not: editing one node of a chain (internal device
// requirements, memory allocate flags, timeline submit values) and rebuilding a chain for device B only.
#pragma once

#include <vulkan/vulkan.h>
#include <vulkan/vk_layer.h>

#include <cstring>

#include "generated/mirror_unwrap.h"
#include "layer/mirror/runtime.h"

namespace wdb::mirror {

// Size of a chain node the layer can copy: every sType of the generated table, and the loader's layer link
// structure. 0 = unknown (cannot be copied).
inline size_t chain_node_size(const VkBaseInStructure* n) {
    if (n->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO) return sizeof(VkLayerDeviceCreateInfo);
    if (n->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO) return sizeof(VkLayerInstanceCreateInfo);
    const StypeInfo* si = find_stype(static_cast<uint32_t>(n->sType));
    return si ? si->size : 0;
}

// Shallow copy of one node into the arena (pNext is copied as is). nullptr: unknown size, or out of memory
// (c.err is set for the latter).
inline VkBaseOutStructure* copy_chain_node(const VkBaseInStructure* n, UnwrapCtx& c) {
    const size_t sz = chain_node_size(n);
    if (sz == 0) return nullptr;
    void* mem = c.alloc_bytes(sz);
    if (!mem) return nullptr;
    std::memcpy(mem, n, sz);
    return static_cast<VkBaseOutStructure*>(mem);
}

// First node with this sType, or nullptr.
inline const VkBaseInStructure* find_chain_node(const void* head, VkStructureType s) {
    for (auto* n = static_cast<const VkBaseInStructure*>(head); n; n = n->pNext)
        if (n->sType == s) return n;
    return nullptr;
}

// Copies the whole chain into the arena for device d, skipping nodes `skip(node)` says to drop, and nodes of an
// unknown size or a sType that is not allowed in mirror mode (both reported through `on_unknown`). Handle-bearing nodes are unwrapped for d with their generated
// fixer. `edit` may modify each copy (it sees the sType). Returns the new head (nullptr for an empty chain).
template <class Skip, class Unknown, class Edit>
inline const void* copy_chain(const void* head, uint32_t d, UnwrapCtx& c, Skip&& skip, Unknown&& on_unknown, Edit&& edit) {
    VkBaseOutStructure* first = nullptr;
    VkBaseOutStructure* last = nullptr;
    for (auto* n = static_cast<const VkBaseInStructure*>(head); n; n = n->pNext) {
        if (skip(n)) continue;
        if (const StypeInfo* known = find_stype(static_cast<uint32_t>(n->sType)); known && !known->allowed) {
            on_unknown(n);  // hidden in mirror mode
            continue;
        }
        VkBaseOutStructure* cp = copy_chain_node(n, c);
        if (!cp) {
            if (!c.ok()) return nullptr;
            on_unknown(n);
            continue;
        }
        if (const StypeInfo* si = find_stype(static_cast<uint32_t>(n->sType)); si && si->fix) si->fix(cp, d, c);
        edit(cp);
        cp->pNext = nullptr;
        if (last) last->pNext = cp;
        else first = cp;
        last = cp;
    }
    return first;
}

}  // namespace wdb::mirror
