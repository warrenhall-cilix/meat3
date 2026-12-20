// Pair mode: a read-mostly map from a raw Vulkan handle to a few flag bits, read on the record path without any lock (the lead's
// stage-2 brief: "no lock on the record path beyond the command buffer's own state"). Buffers, images, pipelines and query pools are
// looked up by every transfer, barrier and pipeline bind the application records, from many threads; they are created and destroyed
// far less often.
//
// - Open addressing, linear probing, power-of-two capacity; a slot is {key, value} as two atomics. Key 0 is "empty".
// - Readers: load the table pointer (acquire), probe, load key (acquire) then value. No lock, no write, no allocation.
// - Writers (create, bind, destroy hooks) hold one mutex. An insert writes the value before it publishes the key (release), so a
//   reader that sees the key sees the value. An erase writes value 0 (absent): the key stays as a tombstone that a later insert of
//   the same handle (the driver reuses handles) overwrites in place.
// - Growth: when live + tombstone slots pass half the capacity a new table (twice the live count, at least the old capacity) is
//   built from the live entries and published; the old table is kept (retired) until the map is destroyed, because a reader may
//   still be probing it. Memory: at most about twice the largest table.
// - Why a reader never misses a live key: the application created the object (its create hook inserted it) before it records a
//   command that names it, and the application's own synchronisation orders that create before the recording thread's lookup, so
//   the lookup's acquire load of the table pointer sees the table the insert went into or a later one (which holds the entry).
// Values are uint32_t with 0 meaning absent; callers keep a "known" bit in every stored value. Pure (no Vulkan): unit-tested in
// tests/unit/test_pair_logic.cpp.
//
// Round 15 (M15-LOCKS.md, ruling 125): the writers' paths return BEFORE the mutex when nothing would change. add() when the entry already
// holds every bit asked (bits only grow between an entry's set() at create and its erase() at destroy; the descriptor-update hooks call
// add() thousands of times a frame from the game's recording threads, almost always for bits the set already has); set() when the entry
// already holds exactly the value. Both are a lock-free get() and no write: equivalent to the locked operation ordered at that read
// (a concurrent set() / erase() of the SAME key would be a use of a destroyed handle, which Vulkan's object rules exclude). Every lock
// the map takes is counted (CountedMutex: try_lock first, so contention is counted too) for PAIR_STATS.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

namespace wdb::pair {

// What one hook call's lock acquisitions were (round 15): how many it took and how many of them another thread held at the time.
struct LockNote {
    uint32_t locked = 0, contended = 0;
};

// A std::mutex that counts its acquisitions and, with try_lock first, the ones it found held by another thread (round 15, PAIR_STATS).
// Lockable: std::lock_guard<CountedMutex> / std::unique_lock<CountedMutex> work. The counters are written only by the thread that has
// just taken the lock (relaxed RMW on the lock's own cache line, which that thread owns at that moment); read without the lock by the
// statistics line.
class CountedMutex {
public:
    void lock() { lock_noted(nullptr); }
    bool try_lock() {
        if (!m_.try_lock()) return false;
        locks_.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    void unlock() { m_.unlock(); }
    void lock_noted(LockNote* n) {
        bool cont = false;
        if (!m_.try_lock()) {
            cont = true;
            m_.lock();
            contended_.fetch_add(1, std::memory_order_relaxed);
        }
        locks_.fetch_add(1, std::memory_order_relaxed);
        if (n) {
            ++n->locked;
            if (cont) ++n->contended;
        }
    }
    uint64_t locks() const { return locks_.load(std::memory_order_relaxed); }
    uint64_t contended() const { return contended_.load(std::memory_order_relaxed); }

private:
    std::mutex m_;
    std::atomic<uint64_t> locks_{0}, contended_{0};
};
// A plain std::mutex taken with try_lock first, counting into two caller-owned counters (for a mutex whose type stays std::mutex).
inline std::unique_lock<std::mutex> lock_counted(std::mutex& m, std::atomic<uint64_t>& locks, std::atomic<uint64_t>& contended) {
    std::unique_lock<std::mutex> lk(m, std::try_to_lock);
    if (!lk.owns_lock()) {
        lk.lock();
        contended.fetch_add(1, std::memory_order_relaxed);
    }
    locks.fetch_add(1, std::memory_order_relaxed);
    return lk;
}

class LfMap {
public:
    LfMap() { publish(std::make_unique<Table>(kMinCap)); }
    LfMap(const LfMap&) = delete;
    LfMap& operator=(const LfMap&) = delete;

    // 0 when absent. Lock-free.
    uint32_t get(uint64_t key) const {
        if (!key) return 0;
        const Table* t = cur_.load(std::memory_order_acquire);
        const size_t mask = t->cap - 1;
        for (size_t i = hash(key) & mask, n = 0; n < t->cap; i = (i + 1) & mask, ++n) {
            const uint64_t k = t->slots[i].key.load(std::memory_order_acquire);
            if (k == key) return t->slots[i].val.load(std::memory_order_acquire);
            if (k == 0) return 0;
        }
        return 0;
    }
    // Overwrites the whole value (create hooks: PMR-16). v must not be 0. Round 15: no lock when the entry already holds exactly v.
    void set(uint64_t key, uint32_t v, LockNote* n = nullptr) {
        if (!key || !v) return;
        if (get(key) == v) return;  // the same value: the locked write would change nothing
        LockRef r{mu_, n};
        std::lock_guard<LockRef> lk(r);
        put_locked(key, v);
    }
    // ORs bits into a present entry, or inserts them (bind hooks). Returns the new value. Round 15: no lock when the entry already holds
    // every bit of `bits` (the value returned is then the one read).
    uint32_t add(uint64_t key, uint32_t bits, LockNote* n = nullptr) {
        if (!key || !bits) return 0;
        if (const uint32_t cur = get(key); (cur & bits) == bits) return cur;
        LockRef r{mu_, n};
        std::lock_guard<LockRef> lk(r);
        const uint32_t v = find_locked(key) | bits;
        put_locked(key, v);
        return v;
    }
    // Round 11: ORs `bits` into a PRESENT entry and, when none of `field_mask` is set yet, `field` too (one atomic step under the writers'
    // lock: a concurrent update never loses a bit). Absent: nothing (returns 0). Returns the new value.
    uint32_t update(uint64_t key, uint32_t bits, uint32_t field_mask = 0, uint32_t field = 0) {
        if (!key) return 0;
        std::lock_guard<CountedMutex> lk(mu_);
        uint32_t v = find_locked(key);
        if (!v) return 0;
        v |= bits;
        if (field_mask && !(v & field_mask)) v |= field;
        put_locked(key, v);
        return v;
    }
    // Returns the value it had (0 when absent).
    uint32_t erase(uint64_t key) {
        if (!key) return 0;
        std::lock_guard<CountedMutex> lk(mu_);
        Table* t = cur_.load(std::memory_order_relaxed);
        Slot* s = locate(*t, key);
        if (!s || s->key.load(std::memory_order_relaxed) != key) return 0;
        const uint32_t old = s->val.load(std::memory_order_relaxed);
        if (old) {
            s->val.store(0, std::memory_order_release);
            --live_;
        }
        return old;
    }
    size_t size() const {
        std::lock_guard<CountedMutex> lk(mu_);
        return live_;
    }
    size_t capacity() const { return cur_.load(std::memory_order_acquire)->cap; }
    size_t retired() const {
        std::lock_guard<CountedMutex> lk(mu_);
        return old_.size();
    }
    // Round 15: the writers' lock, taken how often and found held by another thread how often (PAIR_STATS lfw / lfw_cont).
    uint64_t locks() const { return mu_.locks(); }
    uint64_t contended() const { return mu_.contended(); }

private:
    // std::lock_guard over the map's mutex that also notes the acquisition in the caller's LockNote
    struct LockRef {
        CountedMutex& m;
        LockNote* n;
        void lock() { m.lock_noted(n); }
        void unlock() { m.unlock(); }
    };
    static constexpr size_t kMinCap = 256;
    struct Slot {
        std::atomic<uint64_t> key{0};
        std::atomic<uint32_t> val{0};
    };
    struct Table {
        explicit Table(size_t c) : cap(c), slots(new Slot[c]) {}
        size_t cap;
        std::unique_ptr<Slot[]> slots;
        size_t used = 0;  // slots with a key (live or tombstone); writers only
    };
    static size_t hash(uint64_t k) {
        k ^= k >> 33;
        k *= 0xff51afd7ed558ccdULL;
        k ^= k >> 33;
        return static_cast<size_t>(k);
    }
    // The slot holding `key`, else the first empty slot of its probe run, else null (full: never, growth keeps it half empty).
    static Slot* locate(Table& t, uint64_t key) {
        const size_t mask = t.cap - 1;
        for (size_t i = hash(key) & mask, n = 0; n < t.cap; i = (i + 1) & mask, ++n) {
            const uint64_t k = t.slots[i].key.load(std::memory_order_relaxed);
            if (k == key || k == 0) return &t.slots[i];
        }
        return nullptr;
    }
    uint32_t find_locked(uint64_t key) {
        Slot* s = locate(*cur_.load(std::memory_order_relaxed), key);
        return s && s->key.load(std::memory_order_relaxed) == key ? s->val.load(std::memory_order_relaxed) : 0;
    }
    void put_locked(uint64_t key, uint32_t v) {
        Table* t = cur_.load(std::memory_order_relaxed);
        if ((t->used + 1) * 2 > t->cap) t = grow_locked();
        Slot* s = locate(*t, key);
        if (s->key.load(std::memory_order_relaxed) == key) {
            if (!s->val.load(std::memory_order_relaxed)) ++live_;
            s->val.store(v, std::memory_order_release);
            return;
        }
        s->val.store(v, std::memory_order_relaxed);
        s->key.store(key, std::memory_order_release);  // publishes the value with it
        ++t->used;
        ++live_;
    }
    Table* grow_locked() {
        Table* t = cur_.load(std::memory_order_relaxed);
        size_t cap = t->cap;
        while ((live_ + 1) * 4 > cap) cap *= 2;  // the new table is at most a quarter full
        auto n = std::make_unique<Table>(cap);
        for (size_t i = 0; i < t->cap; ++i) {
            const uint64_t k = t->slots[i].key.load(std::memory_order_relaxed);
            const uint32_t v = t->slots[i].val.load(std::memory_order_relaxed);
            if (!k || !v) continue;
            Slot* s = locate(*n, k);
            s->val.store(v, std::memory_order_relaxed);
            s->key.store(k, std::memory_order_relaxed);
            ++n->used;
        }
        Table* raw = n.get();
        publish(std::move(n));
        return raw;
    }
    void publish(std::unique_ptr<Table> t) {
        Table* raw = t.get();
        old_.push_back(std::move(t));  // every table lives until the map does (readers may still probe a retired one)
        cur_.store(raw, std::memory_order_release);
    }

    mutable CountedMutex mu_;
    std::atomic<Table*> cur_{nullptr};
    std::vector<std::unique_ptr<Table>> old_;  // includes the current table
    size_t live_ = 0;
};

// Round 15 (M15-LOCKS.md): a map from a raw handle to an IMMUTABLE value, read without any lock, write or allocation (descriptor update
// templates: created rarely, read by every vkUpdateDescriptorSetWithTemplate and vkCmdPushDescriptorSetWithTemplate*, thousands of times a
// frame from many threads; until round 15 each read took the device's tables mutex and copied a std::vector).
// - put() (create hook) publishes a new value under the writers' mutex: the value goes into the next slot of an append-only slot array
//   (chunks of kChunk atomic pointers, allocated on first need and never moved), then the key -> slot index (+1) goes into an LfMap.
// - get() reads the index from the LfMap (acquire), then the chunk pointer and the slot (acquire). The slot and its chunk were written
//   before the LfMap entry that names them (release), so a reader that finds the index finds the value complete.
// - erase() (destroy hook) only drops the key: the value stays allocated until the map goes, because a reader on another thread may still
//   be reading it (a template destroyed while another thread uses it is the application's error; reading freed memory would be the
//   layer's). Memory: one value per create, kept for the device's life.
// - Full (kChunk * kChunks creates): put() erases the key instead, so get() answers "unknown" (the callers' safe side) and full() counts it.
// Pure (no Vulkan): unit-tested in tests/unit/test_pair_logic.cpp.
template <class T, size_t Chunk = 1024, size_t Chunks = 1024>
class SnapMap {
public:
    static constexpr size_t kChunk = Chunk, kChunks = Chunks;  // (smaller in the unit test, to reach "full")
    SnapMap() = default;
    SnapMap(const SnapMap&) = delete;
    SnapMap& operator=(const SnapMap&) = delete;
    ~SnapMap() {
        for (auto& d : dir_) {
            std::atomic<const T*>* ch = d.load(std::memory_order_relaxed);
            if (!ch) continue;
            for (size_t i = 0; i < kChunk; ++i) delete ch[i].load(std::memory_order_relaxed);
            delete[] ch;
        }
    }
    // Publishes `v` for `key` (replacing what a reused handle had). False when the map is full (the key then reads as unknown).
    bool put(uint64_t key, std::unique_ptr<const T> v) {
        if (!key || !v) return false;
        std::lock_guard<std::mutex> lk(mu_);
        if (next_ >= kChunk * kChunks) {
            idx_.erase(key);
            full_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        const size_t i = next_++;
        std::atomic<const T*>* ch = dir_[i / kChunk].load(std::memory_order_relaxed);
        if (!ch) {
            ch = new std::atomic<const T*>[kChunk]();
            dir_[i / kChunk].store(ch, std::memory_order_release);
        }
        ch[i % kChunk].store(v.release(), std::memory_order_release);
        idx_.set(key, static_cast<uint32_t>(i + 1));  // publishes the slot (LfMap's release store of the value / key)
        return true;
    }
    void erase(uint64_t key) { idx_.erase(key); }
    // The value, or null when the key was never put (or erased, or the map was full). Lock-free; no write, no allocation.
    const T* get(uint64_t key) const {
        const uint32_t n = idx_.get(key);
        if (!n) return nullptr;
        const size_t i = n - 1;
        const std::atomic<const T*>* ch = dir_[i / kChunk].load(std::memory_order_acquire);
        return ch ? ch[i % kChunk].load(std::memory_order_acquire) : nullptr;
    }
    uint64_t full() const { return full_.load(std::memory_order_relaxed); }
    // the index map's writers' lock (counted with the other maps')
    uint64_t locks() const { return idx_.locks(); }
    uint64_t contended() const { return idx_.contended(); }

private:
    std::mutex mu_;   // writers (put)
    size_t next_ = 0;  // under mu_
    std::atomic<std::atomic<const T*>*> dir_[kChunks] = {};
    LfMap idx_;
    std::atomic<uint64_t> full_{0};
};

}  // namespace wdb::pair
