// Command buffer lookup for mirror mode: A's VkCommandBuffer (the app's handle) -> per-command-buffer state.
//
// Every generated vkCmd* looks its command buffer up, usually many times in a row on one thread, so the map is
// a 16-shard hash (a lock per shard, taken only on a miss) behind a thread-local cache that needs no lock at
// all. The cache is validated by a global epoch that is bumped whenever an entry is erased (a command buffer
// freed, or a pool destroyed or reset): a thread that cached an entry before the erase sees the epoch move and
// looks again. Inserting never invalidates a cache (a cache only holds entries that were found).
//
// Entries are owned by the caller: erase() hands the pointer back and the caller frees it AFTER erase() returned
// (the epoch has moved by then, so no thread can find it through a cache any more).
//
// Cache hits are counted per thread, in the thread's own cache, and folded into the map's total at the thread's next miss
// (ruling 30: a shared counter written on every lookup cost hundreds of nanoseconds per command at eight threads). Hits a
// thread made on a map since its last miss there are lost when that thread's cache moves to another map: the count is a
// diagnostic (tests), not a statistic.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <unordered_map>

namespace wdb::mirror {

template <class T>
class CbMap {
public:
    static constexpr size_t kShards = 16;
    static constexpr size_t kWays = 2;  // thread-local cache entries

    CbMap() = default;
    CbMap(const CbMap&) = delete;
    CbMap& operator=(const CbMap&) = delete;

    // false if the key is already present.
    bool insert(uintptr_t key, T* v) {
        Shard& s = shard(key);
        std::lock_guard<std::mutex> lk(s.mu);
        return s.m.emplace(key, v).second;
    }

    T* find(uintptr_t key) const {
        Cache& c = cache();
        const uint64_t ep = epoch_.load(std::memory_order_acquire);
        if (c.owner != this || c.epoch != ep) {
            if (c.owner == this) fold_hits(c);
            else c.hits = 0;  // another map's, which may be gone
            c.owner = this;
            c.epoch = ep;
            for (size_t i = 0; i < kWays; ++i) c.key[i] = 0, c.val[i] = nullptr;
        }
        for (size_t i = 0; i < kWays; ++i) {
            if (c.key[i] == key && c.val[i]) {
                ++c.hits;
                return c.val[i];
            }
        }
        fold_hits(c);
        misses_.fetch_add(1, std::memory_order_relaxed);
        T* v = nullptr;
        {
            const Shard& s = shard(key);
            // try_lock first: a miss that found the shard held by another thread is counted (pair mode round 15, PAIR_STATS cbm_cont)
            std::unique_lock<std::mutex> lk(s.mu, std::try_to_lock);
            if (!lk.owns_lock()) {
                lk.lock();
                contended_.fetch_add(1, std::memory_order_relaxed);
            }
            auto it = s.m.find(key);
            if (it != s.m.end()) v = it->second;
        }
        if (v) {
            c.key[c.next] = key;
            c.val[c.next] = v;
            c.next = (c.next + 1) % kWays;
        }
        return v;
    }

    // Removes the entry and returns it (nullptr if absent). `bump` = false lets a caller erasing many entries
    // (a pool going away) call bump_epoch() once afterwards; the entries must not be freed before that.
    T* erase(uintptr_t key, bool bump = true) {
        T* v = nullptr;
        {
            Shard& s = shard(key);
            std::lock_guard<std::mutex> lk(s.mu);
            auto it = s.m.find(key);
            if (it != s.m.end()) {
                v = it->second;
                s.m.erase(it);
            }
        }
        if (v && bump) bump_epoch();
        return v;
    }

    void bump_epoch() { epoch_.fetch_add(1, std::memory_order_acq_rel); }
    uint64_t epoch() const { return epoch_.load(std::memory_order_acquire); }

    size_t size() const {
        size_t n = 0;
        for (const Shard& s : shards_) {
            std::lock_guard<std::mutex> lk(s.mu);
            n += s.m.size();
        }
        return n;
    }
    // Folded hits of every thread, plus the calling thread's own not yet folded.
    uint64_t cache_hits() const {
        const Cache& c = cache();
        return hits_.load(std::memory_order_relaxed) + (c.owner == this ? c.hits : 0);
    }
    uint64_t cache_misses() const { return misses_.load(std::memory_order_relaxed); }
    // misses that found their shard's lock held by another thread
    uint64_t cache_contended() const { return contended_.load(std::memory_order_relaxed); }

private:
    struct Shard {
        mutable std::mutex mu;
        std::unordered_map<uintptr_t, T*> m;
    };
    struct Cache {
        const void* owner = nullptr;
        uint64_t epoch = 0;
        uintptr_t key[kWays] = {};
        T* val[kWays] = {};
        size_t next = 0;
        uint64_t hits = 0;  // since the last fold, on `owner`
    };
    void fold_hits(Cache& c) const {
        if (c.hits) hits_.fetch_add(c.hits, std::memory_order_relaxed);
        c.hits = 0;
    }

    static Cache& cache() {
        static thread_local Cache c;
        return c;
    }
    Shard& shard(uintptr_t key) { return shards_[index(key)]; }
    const Shard& shard(uintptr_t key) const { return shards_[index(key)]; }
    static size_t index(uintptr_t key) { return static_cast<size_t>((key >> 4) ^ (key >> 9)) % kShards; }

    Shard shards_[kShards];
    std::atomic<uint64_t> epoch_{1};
    mutable std::atomic<uint64_t> hits_{0}, misses_{0}, contended_{0};
};

}  // namespace wdb::mirror
