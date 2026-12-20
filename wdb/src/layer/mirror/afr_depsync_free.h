// Review 5 F3: vkFreeMemory's pre-free check in the dependency synchroniser (afr_depsync.cpp before_free_memory), kept apart so
// the unit test drives the same code. Only a memory object with a TRACKED IMAGE bound to it needs pool_mu (a present that
// collected that image finishes its transfer first, then the jobs drain). A memory object the binding registry knows only for
// buffers or untracked images (most of them: every vkBind*Memory is recorded, R5) is forgotten under g_mu alone and the free goes
// on at once: it never waits for a present's transfer (which, under the cpu form, waits for the other card's frame).
#pragma once

#include <mutex>
#include <shared_mutex>

namespace wdb::mirror::afr::dsync {

enum class FreePath : unsigned char {
    Untracked = 0,  // the registry does not know the memory: nothing to do
    Forgotten,      // known, no tracked image bound: its record was erased under g_mu alone (no pool_mu)
    Images,         // a tracked image is bound to it: the caller takes pool_mu and settles (record left in place)
};

// Map: unordered_map<key, Rec> where Rec has a container `imgs`. Shared lock first (the common case costs no exclusive lock when
// the memory is unknown); the erase re-checks under the exclusive lock (an image bound between the two locks sends it to Images).
template <class Map, class Key>
FreePath free_memory_precheck(std::shared_mutex& mu, Map& mems, const Key& key) {
    {
        std::shared_lock<std::shared_mutex> lk(mu);
        auto it = mems.find(key);
        if (it == mems.end()) return FreePath::Untracked;
        if (!it->second.imgs.empty()) return FreePath::Images;
    }
    std::unique_lock<std::shared_mutex> lk(mu);
    auto it = mems.find(key);
    if (it == mems.end()) return FreePath::Untracked;
    if (!it->second.imgs.empty()) return FreePath::Images;
    mems.erase(it);
    return FreePath::Forgotten;
}

}  // namespace wdb::mirror::afr::dsync
