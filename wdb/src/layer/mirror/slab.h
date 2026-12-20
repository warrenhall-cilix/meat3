// Small fixed-size object pools for the mirror layer's per-object bookkeeping.
//
// SlabPool<T> hands out value-initialised T objects from chunks of ChunkCount slots and recycles released
// slots through a free list. Once a pool is warm (the live high-water mark has been reached once) alloc() and
// release() touch no heap: a pop / push under a short spin lock. Chunks are never returned to the system
// (a mirror device creates and destroys objects in bursts, and the memory is reused by the next burst); the
// pool therefore only grows to the peak number of live objects. live() is exact and is what the per-type
// leak report at vkDestroyDevice reads.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <new>
#include <thread>
#include <type_traits>

namespace wdb::mirror {

// Test-and-set lock for critical sections of a few instructions; yields under contention.
class SpinLock {
public:
    void lock() noexcept {
        unsigned spins = 0;
        while (f_.test_and_set(std::memory_order_acquire)) {
            if (++spins > 64) std::this_thread::yield();
        }
    }
    void unlock() noexcept { f_.clear(std::memory_order_release); }

private:
    std::atomic_flag f_;
};

class SpinGuard {
public:
    explicit SpinGuard(SpinLock& l) noexcept : l_(l) { l_.lock(); }
    SpinGuard(const SpinGuard&) = delete;
    SpinGuard& operator=(const SpinGuard&) = delete;
    ~SpinGuard() { l_.unlock(); }

private:
    SpinLock& l_;
};

template <class T, size_t ChunkCount = 1024>
class SlabPool {
    static_assert(std::is_trivially_destructible_v<T>, "SlabPool does not run destructors");

public:
    SlabPool() = default;
    SlabPool(const SlabPool&) = delete;
    SlabPool& operator=(const SlabPool&) = delete;

    // nullptr on out of memory. The object is value-initialised.
    T* alloc() noexcept {
        Slot* s = nullptr;
        {
            SpinGuard g(lock_);
            if (free_) {
                s = free_;
                free_ = s->next;
            } else if (chunk_ && used_ < ChunkCount) {
                s = &chunk_->slot[used_++];
            } else {
                Chunk* c = static_cast<Chunk*>(::operator new(sizeof(Chunk), std::nothrow));
                if (!c) return nullptr;
                c->next = chunk_;
                chunk_ = c;
                used_ = 1;
                ++chunks_;
                s = &c->slot[0];
            }
            ++live_;
            if (live_ > hwm_) hwm_ = live_;
        }
        return new (static_cast<void*>(s)) T{};
    }

    void release(T* p) noexcept {
        if (!p) return;
        Slot* s = reinterpret_cast<Slot*>(p);
        SpinGuard g(lock_);
        s->next = free_;
        free_ = s;
        --live_;
    }

    size_t live() const noexcept {
        SpinGuard g(lock_);
        return live_;
    }
    size_t high_water() const noexcept {
        SpinGuard g(lock_);
        return hwm_;
    }
    size_t chunks() const noexcept {
        SpinGuard g(lock_);
        return chunks_;
    }

private:
    union Slot {
        Slot* next;
        alignas(T) unsigned char storage[sizeof(T)];
    };
    struct Chunk {
        Chunk* next;
        Slot slot[ChunkCount];
    };

    mutable SpinLock lock_;
    Slot* free_ = nullptr;
    Chunk* chunk_ = nullptr;
    size_t used_ = 0;
    size_t live_ = 0, hwm_ = 0, chunks_ = 0;
};

}  // namespace wdb::mirror
