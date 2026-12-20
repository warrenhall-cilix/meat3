// AFR Stage 2b: the queue protocol between the application threads and the layer's present thread (P1 sections 1.4, 1.5
// and 4). Header-only and free of Vulkan and of layer state: the record type, the processing of a record and the clock are
// parameters, so tests/unit/test_afr_present_logic.cpp drives exactly this code with a fake processor.
//
// Locking: `mu` guards the FIFO, the payload array and the counters below; it is a leaf (no Vulkan call, no GPU wait and
// no other lock while it is held). Callbacks marked "unlocked" run with `mu` released.
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>

#include "layer/mirror/afr_present_logic.h"

namespace wdb::mirror::afr {

template <class Rec, uint32_t N = kMaxRecords>
class PresentQueue {
public:
    using NowFn = uint64_t (*)();
    explicit PresentQueue(NowFn now) : now_(now) {}
    PresentQueue(const PresentQueue&) = delete;
    PresentQueue& operator=(const PresentQueue&) = delete;

    std::mutex mu;
    std::condition_variable cv_work;  // application -> thread: a record, stop
    std::condition_variable cv_done;  // thread -> application: a record released, the thread exited
    RecordFifo<N> fifo;
    Rec rec[N];                       // payload of seq s: rec[s % N]
    uint64_t released_seq = 1;        // every seq below it has been released
    bool stop = false;                // drain what is queued, then exit
    std::atomic<bool> alive{false};   // the thread runs (set by run())
    std::atomic<bool> exited{false};
    std::atomic<uint32_t> size_now{0};  // FIFO size, readable without mu
    uint64_t idle_wake_ns = 0;        // the thread's own (set from its wake()): wake at least this often while idle (0: wake_ns)

    // ---- application side (callers hold `lk` on mu) ---------------------------------------------------------------
    enum class Room : uint8_t { Ok, Overflow, Gone };
    // Waits in `slice_ns` slices of cv_done while needs() (called under mu). After `budget_ns`: Overflow, unless the FIFO is
    // full (then the wait goes on: the head is inside an A call, invariant 8), with slow(waited_ns) (unlocked) once per budget.
    // Gone: the thread is not alive (nothing will make room). *waited_ns: total time waited (0: no wait at all).
    template <class Needs, class Slow>
    Room wait_room(std::unique_lock<std::mutex>& lk, Needs&& needs, uint64_t budget_ns, uint64_t slice_ns, Slow&& slow, uint64_t* waited_ns) {
        *waited_ns = 0;
        if (!needs()) return Room::Ok;
        const uint64_t t0 = now_();
        uint64_t next_slow = budget_ns;
        for (;;) {
            if (!alive.load(std::memory_order_acquire) || stop) return Room::Gone;
            cv_done.wait_for(lk, std::chrono::nanoseconds(slice_ns));
            *waited_ns = now_() - t0;
            if (!needs()) return Room::Ok;
            if (*waited_ns >= next_slow) {
                if (!fifo.full()) return Room::Overflow;
                next_slow += budget_ns;
                lk.unlock();
                slow(*waited_ns);
                lk.lock();
            }
        }
    }
    // The payload the next push() publishes (valid while !fifo.full(), under mu).
    Rec& next_rec() { return rec[fifo.next_seq() % N]; }
    uint64_t push(const uint64_t* keys, uint32_t n) {
        const uint64_t s = fifo.push(keys, n);
        size_now.store(fifo.size(), std::memory_order_release);
        cv_work.notify_one();
        return s;
    }

    // Waits until every record that satisfies pred (seq, keys, n) is released. Unbounded while the thread lives (its head
    // is either inside an A call, invariant 8, or in a B wait it bounds itself), except by max_ns (0 = none); slow(waited_ns,
    // records) (unlocked) once per slow_ns. *records: how many were queued when it started. Returns false when it gave up:
    // the thread died or max_ns passed.
    template <class Pred, class Slow>
    bool drain(Pred&& pred, uint64_t slice_ns, uint64_t slow_ns, uint64_t max_ns, Slow&& slow, uint32_t* records, uint64_t* waited_ns) {
        std::unique_lock<std::mutex> lk(mu);
        *records = 0;
        *waited_ns = 0;
        const uint64_t target = fifo.last_matching(pred);
        if (!target) return true;
        for (uint64_t s = fifo.front_seq(); s && s <= target; ++s) ++*records;
        const uint64_t t0 = now_();
        uint64_t next_slow = slow_ns;
        while (released_seq <= target) {
            if (!alive.load(std::memory_order_acquire)) {
                *waited_ns = now_() - t0;
                return false;
            }
            cv_done.wait_for(lk, std::chrono::nanoseconds(slice_ns));
            *waited_ns = now_() - t0;
            if (max_ns && *waited_ns >= max_ns && released_seq <= target) return false;
            if (slow_ns && *waited_ns >= next_slow) {
                next_slow += slow_ns;
                lk.unlock();
                slow(*waited_ns, *records);
                lk.lock();
            }
        }
        return true;
    }

    // Asks the thread to drain and exit, waits for it up to bound_ns. True when it exited.
    bool stop_and_wait(uint64_t bound_ns) {
        std::unique_lock<std::mutex> lk(mu);
        stop = true;
        cv_work.notify_all();
        if (!alive.load(std::memory_order_acquire) && !started_) return true;
        return cv_done.wait_for(lk, std::chrono::nanoseconds(bound_ns), [&] { return exited.load(std::memory_order_acquire); });
    }
    void kick() {
        std::lock_guard<std::mutex> lk(mu);
        cv_work.notify_all();
    }

    // ---- the thread --------------------------------------------------------------------------------------------------
    // Before the thread is created: from now on stop_and_wait waits for it.
    void mark_started() {
        std::lock_guard<std::mutex> lk(mu);
        started_ = true;
        alive.store(true, std::memory_order_release);
    }
    // The present thread's loop. wake() (unlocked) runs at every wake-up, at most wake_ns apart. process(rec, seq) (unlocked)
    // handles the head record and returns true; false means the thread was abandoned and must return at once, touching nothing
    // (not even this queue). release(rec) (under mu) runs before the record is popped. Returns when stop is set and the FIFO
    // is empty.
    template <class Process, class Release, class Wake>
    void run(Process&& process, Release&& release, Wake&& wake, uint64_t wake_ns) {
        std::unique_lock<std::mutex> lk(mu);
        for (;;) {
            if (fifo.empty() && !stop) cv_work.wait_for(lk, std::chrono::nanoseconds(idle_wake_ns ? idle_wake_ns : wake_ns));
            lk.unlock();
            wake();
            lk.lock();
            if (fifo.empty()) {
                if (stop) break;
                continue;
            }
            const uint64_t seq = fifo.front_seq();
            Rec& r = rec[seq % N];
            lk.unlock();
            if (!process(r, seq)) return;
            lk.lock();
            release(r);
            fifo.pop();
            size_now.store(fifo.size(), std::memory_order_release);
            released_seq = seq + 1;
            cv_done.notify_all();
        }
        alive.store(false, std::memory_order_release);
        exited.store(true, std::memory_order_release);
        cv_done.notify_all();
    }

private:
    NowFn now_;
    bool started_ = false;
};

}  // namespace wdb::mirror::afr
