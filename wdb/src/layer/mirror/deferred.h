// Mirror mode: destroys held back on device B (invariant 22). Once B is out of use (WDB_B_FAIL degrade or lost) it may still be
// executing work it was given before: a B-lag timeout releases the stall and B runs on, while A's fences have signalled and the
// application destroys what A finished with. Nothing is destroyed, freed or reset on B until B is proven idle: each destroy of a
// B handle becomes an entry here (the B entry point, the handle, a copy of the allocation callbacks), run oldest first once B is
// idle (sync.cpp b_defer: an early idle probe, or the bounded drain at vkDestroyDevice) or dropped with B when it never goes idle.
// Oldest first is the application's own order, valid by construction (a view before its image, a buffer before its memory).
#pragma once

#include <vulkan/vulkan.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <type_traits>
#include <vector>

namespace wdb::mirror {

struct Deferred {
    void (*run)(const Deferred& e, VkDevice dev) = nullptr;  // performs it on `dev` (device B)
    PFN_vkVoidFunction fn = nullptr;  // B's entry point, cast back to its real type by run
    uint64_t h = 0;                   // B's handle (bit pattern)
    uint64_t aux[2] = {0, 0};         // payload of a hand-written run (memory.cpp: an imported host range)
    bool has_alloc = false;
    VkAllocationCallbacks alloc{};    // a copy: the application's struct need not outlive its call
};

template <class H>
inline uint64_t deferred_bits(H h) {
    if constexpr (std::is_pointer_v<H>) return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(h));
    else return static_cast<uint64_t>(h);
}
template <class H>
inline H deferred_handle(uint64_t v) {
    if constexpr (std::is_pointer_v<H>) return reinterpret_cast<H>(static_cast<uintptr_t>(v));
    else return static_cast<H>(v);
}

// vkDestroy* / vkFreeMemory shape: fn(device, handle, pAllocator).
template <class H, class PFN>
void deferred_destroy_run(const Deferred& e, VkDevice dev) {
    reinterpret_cast<PFN>(e.fn)(dev, deferred_handle<H>(e.h), e.has_alloc ? &e.alloc : nullptr);
}
template <class H, class PFN>
inline Deferred deferred_destroy(PFN fn, H h, const VkAllocationCallbacks* alloc) {
    Deferred e;
    e.run = &deferred_destroy_run<H, PFN>;
    e.fn = reinterpret_cast<PFN_vkVoidFunction>(fn);
    e.h = deferred_bits(h);
    if (alloc) {
        e.has_alloc = true;
        e.alloc = *alloc;
    }
    return e;
}

// Append-only until B is idle; then settle() runs what is queued and every later destroy goes straight to B again.
// Entries run without the lock held (an entry calls into the driver): drain() takes the queue, runs it oldest first, and repeats
// until it finds the queue empty, so a destroy queued meanwhile runs after the older ones, never before. One thread drains at a
// time; a second caller leaves its entries to the one already draining.
class DeferredList {
public:
    // Queues `e` and returns true; false once settled (the caller performs it on B now).
    bool push(const Deferred& e) {
        std::lock_guard<std::mutex> lk(mu_);
        if (settled_) return false;
        list_.push_back(e);
        pushed_.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    // B is idle: runs the queue on `dev`, oldest first, and lets later destroys go straight to B. True when this call settled
    // the list (*ran: how many entries it ran); false when it was settled already or another thread is draining it.
    bool settle(VkDevice dev, size_t* ran) {
        *ran = 0;
        return drain(dev, true, ran);
    }
    // Teardown with B idle: runs the queue on `dev`, oldest first. Returns how many ran.
    size_t release(VkDevice dev) {
        size_t ran = 0;
        drain(dev, false, &ran);
        return ran;
    }
    // Teardown with B stuck: forgets the queue without running anything (B and what it holds are leaked). Returns how many.
    // `keep`, when given, receives the entries: the caller keeps B's handles referenced for the life of the process (a
    // deliberate leak, not a lost one: LeakSanitizer then sees the driver's objects as reachable).
    size_t abandon(std::vector<Deferred>* keep = nullptr) {
        std::lock_guard<std::mutex> lk(mu_);
        const size_t n = list_.size();
        if (keep) keep->insert(keep->end(), list_.begin(), list_.end());
        list_.clear();
        abandoned_.fetch_add(n, std::memory_order_relaxed);
        return n;
    }
    bool settled() const {
        std::lock_guard<std::mutex> lk(mu_);
        return settled_;
    }
    size_t size() const {
        std::lock_guard<std::mutex> lk(mu_);
        return list_.size();
    }
    uint64_t pushed() const { return pushed_.load(std::memory_order_relaxed); }      // deferred_destroys
    uint64_t released() const { return released_.load(std::memory_order_relaxed); }  // deferred_released
    uint64_t abandoned() const { return abandoned_.load(std::memory_order_relaxed); }

private:
    bool drain(VkDevice dev, bool settle, size_t* ran) {
        std::vector<Deferred> batch;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (draining_ || (settle && settled_)) return false;
            draining_ = true;
        }
        for (;;) {
            {
                std::lock_guard<std::mutex> lk(mu_);
                if (list_.empty()) {
                    if (settle) settled_ = true;
                    draining_ = false;
                    return true;
                }
                batch.clear();
                batch.swap(list_);
            }
            for (const Deferred& e : batch)
                if (e.run) e.run(e, dev);
            *ran += batch.size();
            released_.fetch_add(batch.size(), std::memory_order_relaxed);
        }
    }

    mutable std::mutex mu_;
    std::vector<Deferred> list_;
    bool settled_ = false;
    bool draining_ = false;
    std::atomic<uint64_t> pushed_{0}, released_{0}, abandoned_{0};
};

}  // namespace wdb::mirror
