// Event counters written by many recording threads and read rarely (ruling 30: the mirror drop counters).
//
// A process-wide atomic per counter costs a shared cache line per event: with several threads recording, every
// fetch_add bounces that line between cores (hundreds of nanoseconds per event at eight threads, record-cost.md). Here
// each thread counts into a small table of its own, and the counts reach the process totals by folding:
//   * fold_thread(): the calling thread folds its table and empties it (vkEndCommandBuffer);
//   * fold_all(): every thread's pending counts are folded (each read of a total, so the statistics tick);
//   * a thread that exits folds what it still holds.
// get() folds first, so it is exact for everything counted before the call by any thread (the same answer a shared
// atomic gave). Pure logic, no Vulkan: tests/unit/test_split_counters.cpp.
//
// A thread's table is single-writer: only its thread stores keys and counts (relaxed load + store, no locked
// instruction). Folders take the registry lock and only advance a slot's `folded` mark, so an increment racing a fold is
// picked up by the next one. The owner clears its table only under the lock. When a thread's table is full, further
// new cells go straight to the shared total (exact, just the old cost).
//
// The state is per class: Tag makes an independent set of counters (the unit tests use one per test case).
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace wdb::mirror {

template <size_t kCells, class Tag, size_t kSlots = 64>
class SplitCounters {
    static_assert((kSlots & (kSlots - 1)) == 0 && kSlots >= 8, "kSlots must be a power of two");
    static_assert(kCells < UINT32_MAX, "cells are keyed by cell + 1 in 32 bits");

public:
    static constexpr size_t kMaxUsed = kSlots * 3 / 4;  // keeps probe chains short

    // Out of line: callers are the generated commands' rare paths, and an inlined probe in each of them made every generated
    // command larger and slower (record-cost.md, 2026-11-18). add_inline is for a caller that is itself out of line and
    // counts on its hot path (b_gate_slow).
    [[gnu::noinline]] static void add(uint32_t cell) { add_inline(cell); }
    [[gnu::always_inline]] static void add_inline(uint32_t cell) {
        Local& l = local();
        const uint32_t key = cell + 1;  // 0 = empty slot
        size_t i = slot_of(key);
        for (size_t probe = 0; probe < kSlots; ++probe, i = (i + 1) & (kSlots - 1)) {
            Slot& s = l.slot[i];
            const uint32_t k = s.key.load(std::memory_order_relaxed);
            if (k == key) {
                s.count.store(s.count.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
                return;
            }
            if (k == 0) {
                if (l.used >= kMaxUsed) break;
                if (!l.registered) enrol(l);
                s.count.store(1, std::memory_order_relaxed);  // folded is 0: the slot was cleared under the lock
                s.key.store(key, std::memory_order_release);    // a folder that sees the key sees the count
                ++l.used;
                return;
            }
        }
        totals_[cell].fetch_add(1, std::memory_order_relaxed);  // table full
    }

    // The calling thread's counts into the totals; its table is emptied. Nothing to do (no lock) when it counted nothing.
    static void fold_thread() {
        Local& l = local();
        if (l.used == 0) return;
        Lock lk;
        fold_local(l);
        clear_local(l);
    }

    // Every thread's pending counts into the totals.
    static void fold_all() {
        Lock lk;
        for (Local* l = head_; l; l = l->next) fold_local(*l);
    }

    // Exact total of one cell: folds first.
    static uint64_t get(uint32_t cell) {
        fold_all();
        return totals_[cell].load(std::memory_order_relaxed);
    }
    // Total as of the last fold (callers that read many cells call fold_all() once first).
    static uint64_t folded(uint32_t cell) { return totals_[cell].load(std::memory_order_relaxed); }

    // Diagnostics for the tests: threads with a table in the registry, and slots in use by the calling thread.
    static size_t threads_enrolled() {
        Lock lk;
        size_t n = 0;
        for (Local* l = head_; l; l = l->next) ++n;
        return n;
    }
    static size_t used_here() { return local().used; }

private:
    struct Slot {
        std::atomic<uint32_t> key{0};
        std::atomic<uint64_t> count{0};
        uint64_t folded = 0;  // part of count already in the totals; only touched under the lock
    };
    // Trivially destructible, so the hot path's thread_local access needs no init guard; the thread-exit fold is done by
    // a separate thread_local (Exit) made only when the thread enrols. Its storage outlives the destructors of the thread's
    // thread_local objects, so Exit may still read it.
    struct Local {
        Slot slot[kSlots];
        size_t used = 0;  // owner only
        bool registered = false;
        Local* prev = nullptr;
        Local* next = nullptr;
    };
    struct Exit {
        Local* l = nullptr;
        Exit() = default;
        Exit(const Exit&) = delete;
        Exit& operator=(const Exit&) = delete;
        ~Exit() {  // thread exit: nothing counted is lost
            if (l) retire(*l);
        }
    };
    static void retire(Local& l) {
        Lock lk;
        if (!l.registered) return;
        fold_local(l);
        if (l.prev) l.prev->next = l.next;
        else head_ = l.next;
        if (l.next) l.next->prev = l.prev;
        l.prev = l.next = nullptr;
        l.registered = false;
    }
    // A spin lock: trivially destructible (usable from thread-exit destructors after static destruction began) and
    // only contended by folds, which are rare.
    struct Lock {
        Lock() {
            while (lock_.test_and_set(std::memory_order_acquire)) {
            }
        }
        ~Lock() { lock_.clear(std::memory_order_release); }
        Lock(const Lock&) = delete;
        Lock& operator=(const Lock&) = delete;
    };

    static Local& local() { return t_local_; }
    static size_t slot_of(uint32_t key) { return static_cast<size_t>((key * 0x9E3779B1u) >> 16) & (kSlots - 1); }
    static void enrol(Local& l) {
        static thread_local Exit exit;
        exit.l = &l;
        Lock lk;
        l.next = head_;
        if (head_) head_->prev = &l;
        head_ = &l;
        l.registered = true;
    }
    static void fold_local(Local& l) {  // under the lock
        for (Slot& s : l.slot) {
            const uint32_t k = s.key.load(std::memory_order_acquire);
            if (!k) continue;
            const uint64_t c = s.count.load(std::memory_order_relaxed);
            if (c == s.folded) continue;
            totals_[k - 1].fetch_add(c - s.folded, std::memory_order_relaxed);
            s.folded = c;
        }
    }
    static void clear_local(Local& l) {  // the owner, under the lock, after fold_local
        for (Slot& s : l.slot) {
            s.key.store(0, std::memory_order_relaxed);
            s.count.store(0, std::memory_order_relaxed);
            s.folded = 0;
        }
        l.used = 0;
    }

    static inline std::atomic<uint64_t> totals_[kCells];
    static inline std::atomic_flag lock_ = ATOMIC_FLAG_INIT;
    static inline Local* head_ = nullptr;
    static inline thread_local Local t_local_;
};

}  // namespace wdb::mirror
