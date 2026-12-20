// Ruling 57, the overlapped history copy (src/layer/mirror/afr_depsync_overlap.h): the knob, the timeline value book, the ring
// of jobs in flight (back-pressure), the resolve plan of every path, the second-queue rule; and the present / helper / submit
// protocol of afr_depsync.cpp driven by three threads over the pure parts (run under ThreadSanitizer by the sanitizer bench).
#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "layer/mirror/afr_depsync_overlap.h"
#include <vulkan/vulkan_core.h>

using namespace wdb::mirror::afr::dsync::overlap;

TEST_CASE("overlap: WDB_AFR_DEPSYNC_WAIT parses auto (default), cpu and gpu only") {
    Wait w = Wait::Gpu;
    CHECK(parse_wait(nullptr, &w));
    CHECK(w == Wait::Auto);
    w = Wait::Gpu;
    CHECK(parse_wait("", &w));
    CHECK(w == Wait::Auto);
    CHECK(parse_wait("gpu", &w));
    CHECK(w == Wait::Gpu);
    CHECK(parse_wait("cpu", &w));
    CHECK(w == Wait::Cpu);
    CHECK(parse_wait("auto", &w));
    CHECK(w == Wait::Auto);
    w = Wait::Cpu;
    CHECK_FALSE(parse_wait("GPU", &w));
    CHECK_FALSE(parse_wait("1", &w));
    CHECK(w == Wait::Cpu);
    CHECK(std::string(to_string(Wait::Gpu)) == "gpu");
    CHECK(std::string(to_string(Wait::Auto)) == "auto");
    CHECK(std::string(to_string(Fallback::NoFeature)) == "no_timeline_feature");
    CHECK(std::string(to_string(Fallback::None)) == "none");
}

TEST_CASE("overlap: ruling 67a, auto asks gpu on two physical devices both driven by RADV only") {
    CHECK(wants_gpu(Wait::Auto, true, true));
    CHECK_FALSE(wants_gpu(Wait::Auto, true, false));  // 67a: two devices of another driver (lavapipe's twin, NVIDIA, a mixed pair)
    CHECK_FALSE(wants_gpu(Wait::Auto, false, true));
    CHECK_FALSE(wants_gpu(Wait::Auto, false, false));
    for (bool two : {false, true})
        for (bool radv : {false, true}) {
            CHECK(wants_gpu(Wait::Gpu, two, radv));  // asked by name: forced anywhere
            CHECK_FALSE(wants_gpu(Wait::Cpu, two, radv));
        }
    CHECK(std::string(auto_why(true, true)) == "auto_radv_pair");
    CHECK(std::string(auto_why(true, false)) == "auto_unverified_driver");
    CHECK(std::string(auto_why(false, true)) == "auto_same_device");
    CHECK(std::string(auto_why(false, false)) == "auto_same_device");
    CHECK(kDriverRadv == static_cast<uint32_t>(VK_DRIVER_ID_MESA_RADV));
    CHECK(radv_pair(true, kDriverRadv, true, kDriverRadv));
    CHECK_FALSE(radv_pair(true, kDriverRadv, true, static_cast<uint32_t>(VK_DRIVER_ID_MESA_LLVMPIPE)));  // the twin: lavapipe
    CHECK_FALSE(radv_pair(true, static_cast<uint32_t>(VK_DRIVER_ID_NVIDIA_PROPRIETARY), true, kDriverRadv));
    CHECK_FALSE(radv_pair(false, kDriverRadv, true, kDriverRadv));  // no driver properties: not known to be RADV
    CHECK_FALSE(radv_pair(true, kDriverRadv, false, 0));
}

TEST_CASE("overlap: the value book hands out increasing values and signals each at most once, in order") {
    Book b;
    CHECK_FALSE(b.pending());
    const uint64_t v1 = b.reserve(), v2 = b.reserve();
    CHECK(v1 == 1);
    CHECK(v2 == 2);
    CHECK(b.pending());
    CHECK(b.note_signal(v1));
    CHECK_FALSE(b.note_signal(v1));  // never twice: a host signal must be greater than the current value
    CHECK(b.pending());
    CHECK(b.note_signal(v2));
    CHECK_FALSE(b.pending());
    // A value whose job was given up (never signalled) is covered by a later signal: its waiter is released by it.
    const uint64_t v3 = b.reserve(), v4 = b.reserve();
    CHECK(b.note_signal(v4));
    CHECK_FALSE(b.note_signal(v3));
    CHECK_FALSE(b.pending());
}

TEST_CASE("overlap: the ring takes entries in turn and blocks the third job until the first is done") {
    Ring r;
    CHECK(r.idle());
    CHECK(r.next_free());
    const uint32_t k0 = r.take();
    const uint32_t k1 = r.take();
    CHECK(k0 == 0);
    CHECK(k1 == 1);
    CHECK_FALSE(r.next_free());  // job 2 reuses job 0's slots and command buffers: back-pressure
    CHECK_FALSE(r.idle());
    r.done(k1);
    CHECK_FALSE(r.next_free());  // job 1 done does not free job 0's entry
    r.done(k0);
    CHECK(r.next_free());
    CHECK(r.idle());
    CHECK(r.take() == 0);
    r.done(7);  // out of range: ignored
}

namespace {
Outcome all_ok() {
    Outcome o;
    o.out_submitted = o.in_submitted = o.out_done = o.host_done = o.can_signal = o.signalled = o.in_done = true;
    return o;
}
}  // namespace

TEST_CASE("overlap: WDB_TEST_DSYNC_RING gives 2 (default), 3 or 4 entries and the matching slots per direction") {
    uint32_t n = 0;
    CHECK(parse_ring(nullptr, &n));
    CHECK(n == 2);
    CHECK(parse_ring("", &n));
    CHECK(n == 2);
    CHECK(parse_ring("3", &n));
    CHECK(n == 3);
    CHECK(parse_ring("4", &n));
    CHECK(n == 4);
    CHECK_FALSE(parse_ring("5", &n));
    CHECK_FALSE(parse_ring("1", &n));
    CHECK_FALSE(parse_ring("33", &n));
    CHECK(slots_per_dir(2) == 1);  // the default: one slot per channel, as before
    CHECK(slots_per_dir(3) == 2);
    CHECK(slots_per_dir(4) == 2);
    // A ring of 4: four jobs alternate directions and the fifth waits for the first.
    Ring r;
    r.n = 4;
    uint32_t from[kRingMax] = {}, slot[kRingMax] = {};
    uint64_t dir_jobs[2] = {};
    for (uint32_t j = 0; j < 4; ++j) {
        const uint32_t f = j & 1u, s = job_slot(dir_jobs[f], slots_per_dir(4));
        REQUIRE(may_start(r, from, slot, f, s));
        const uint32_t k = r.take();
        from[k] = f, slot[k] = s, ++dir_jobs[f];
    }
    CHECK(slot[0] == 0);
    CHECK(slot[2] == 1);  // the second job a -> b uses the channel's second slot
    CHECK_FALSE(may_start(r, from, slot, 0, job_slot(dir_jobs[0], 2)));  // entry 0 still busy
    r.done(0);
    CHECK(may_start(r, from, slot, 0, job_slot(dir_jobs[0], 2)));
}

// The default ring of two with a direction that repeats (an owner change copied nothing): job 1 goes a -> b again while job 0
// (a -> b, slot 0) is in flight; its entry is free, but the slot is not. Before: it started and reused the busy slot (the
// transport refuses it: record_produce misuse, AFR off). Now: it waits for job 0 (back-pressure).
TEST_CASE("overlap: a repeated direction waits for the job in flight on the same slot") {
    Ring r;
    uint32_t from[kRingMax] = {}, slot[kRingMax] = {};
    REQUIRE(may_start(r, from, slot, 0, 0));
    const uint32_t k0 = r.take();
    from[k0] = 0, slot[k0] = 0;
    CHECK(r.next_free());                       // the entry alone would let it start
    CHECK_FALSE(may_start(r, from, slot, 0, 0));  // the same direction and slot is still in flight
    CHECK(may_start(r, from, slot, 1, 0));        // the other direction may go
    r.done(k0);
    CHECK(may_start(r, from, slot, 0, 0));
}

TEST_CASE("overlap: every path signals the value when a copy-in waits for it and the reader can be called") {
    Outcome o = all_ok();
    o.signalled = o.in_done = false;
    CHECK(plan_after_out(o).signal);
    o.out_done = false;  // the copy-out timed out: the copy-in is still released (AFR turns off)
    CHECK(plan_after_out(o).signal);
    o.host_done = false;
    CHECK(plan_after_out(o).signal);
    o.in_submitted = false;  // nothing waits: nothing to signal
    CHECK_FALSE(plan_after_out(o).signal);
    o.in_submitted = true;
    o.can_signal = false;  // B out of use: not called (its queue is abandoned with it)
    CHECK_FALSE(plan_after_out(o).signal);
}

TEST_CASE("overlap: finish releases the slots only when every step ran, else names the sides still busy") {
    Finish f = finish(all_ok(), 0, 1);
    CHECK(f.ok);
    CHECK(f.busy == 0);
    Outcome o = all_ok();
    o.out_done = false;
    o.host_done = false;
    o.in_done = true;  // released by the signal, ran
    f = finish(o, 0, 1);
    CHECK_FALSE(f.ok);
    CHECK(f.busy == 1);  // A's copy-out may still write the slot
    CHECK(std::string(fail_step(o, nullptr)) == "wait");
    o = all_ok();
    o.signalled = false;
    o.in_done = false;
    o.can_signal = false;
    f = finish(o, 0, 1);
    CHECK(f.busy == 2);  // B's copy-in still waits; a later value would release it
    CHECK(std::string(fail_step(o, nullptr)) == "b_out_of_use");
    o.can_signal = true;
    CHECK(std::string(fail_step(o, nullptr)) == "signal");
    o = all_ok();
    o.host_done = false;
    CHECK(std::string(fail_step(o, nullptr)) == "host_step");
    o = all_ok();
    o.in_done = false;
    f = finish(o, 1, 0);
    CHECK(f.busy == 1);  // reader A
    // The present's own failure: the copy-in was not submitted; only what was submitted is busy.
    o = Outcome{};
    o.out_submitted = true;
    f = finish(o, 1, 0);
    CHECK(f.busy == 2);
    CHECK(std::string(fail_step(o, "submit")) == "submit");
    o.out_done = true;
    CHECK(finish(o, 1, 0).busy == 0);
    CHECK_FALSE(finish(o, 1, 0).ok);
}

TEST_CASE("overlap: the second-queue rule") {
    CHECK_FALSE(must_wait(true, 0x10, 0x10));  // the job's own queue: queue order
    CHECK(must_wait(true, 0x10, 0x20));
    CHECK_FALSE(must_wait(false, 0x10, 0x20));  // the job does not use that device
    CHECK_FALSE(must_wait(true, 0x10, 0));      // no half on that device
    CHECK_FALSE(must_wait(true, 0, 0x20));
}

TEST_CASE("overlap: a submit counts as ahead of a held copy-in only when the reader runs it (review F9)") {
    // Reader B (1): the submit's B half is the copy-in's queue.
    CHECK(counts_ahead(2, 1, 0x10, 0x10));         // routed to B (owner B): B runs the recording
    CHECK(counts_ahead(3, 1, 0x10, 0x10));         // mirror: both run it
    CHECK_FALSE(counts_ahead(1, 1, 0x10, 0x10));   // routed to A (an audit frame, AFR off): B never runs it
    CHECK_FALSE(counts_ahead(2, 1, 0x10, 0x20));   // another queue
    CHECK_FALSE(counts_ahead(2, 1, 0x10, 0));      // no B half
    // Reader A (0).
    CHECK(counts_ahead(1, 0, 0x30, 0x30));
    CHECK_FALSE(counts_ahead(2, 0, 0x30, 0x30));
    CHECK_FALSE(counts_ahead(3, 2, 0x30, 0x30));   // no such device
}

// The runtime protocol over the pure parts: a present thread makes 400 jobs (alternating direction), a helper resolves them
// in order (some fail at the copy-out, some cannot signal), a third thread submits on a second queue and waits for the jobs
// in flight. Checked: no job overtakes the ring, values are signalled in increasing order per device, every taken entry is
// resolved, the second-queue waits end, and nothing hangs (bounded waits throughout).
TEST_CASE("overlap: present, helper and a second-queue submitter on three threads") {
    struct Job {
        uint64_t seq = 0, v = 0;
        uint32_t k = 0, to = 0;
        bool fail_out = false, no_signal = false;
    };
    std::mutex mu;
    std::condition_variable cv;
    Ring ring;
    Book book[2];
    Job jobs[kRing];
    std::deque<Job*> fifo;
    uint64_t done_seq = 0;
    bool stop = false;
    std::vector<uint64_t> signalled[2];
    std::atomic<uint32_t> overtake{0}, bp{0}, xq{0}, timeouts{0};
    std::atomic<bool> in_use[kRing] = {};
    constexpr uint64_t kJobs = 400;

    std::thread helper([&] {
        for (;;) {
            Job* j = nullptr;
            {
                std::unique_lock<std::mutex> lk(mu);
                cv.wait(lk, [&] { return stop || !fifo.empty(); });
                if (fifo.empty()) return;
                j = fifo.front();
                fifo.pop_front();
            }
            Outcome o;
            o.out_submitted = o.in_submitted = true;
            o.out_done = !j->fail_out;
            o.host_done = o.out_done;
            o.can_signal = !j->no_signal;
            if (plan_after_out(o).signal) {
                std::lock_guard<std::mutex> lk(mu);
                if (book[j->to].note_signal(j->v)) signalled[j->to].push_back(j->v);
                o.signalled = true;
            }
            o.in_done = o.signalled;
            (void)finish(o, j->to ^ 1u, j->to);
            in_use[j->k].store(false);
            std::lock_guard<std::mutex> lk(mu);
            ring.done(j->k);
            done_seq = j->seq + 1;
            cv.notify_all();
        }
    });
    std::atomic<bool> presents_done{false};
    std::thread submitter([&] {
        while (!presents_done.load()) {
            std::unique_lock<std::mutex> lk(mu);
            uint64_t want = 0;
            for (uint32_t k = 0; k < kRing; ++k)
                if (ring.busy[k] && must_wait(true, 0x10, 0x20)) want = std::max(want, jobs[k].seq + 1);
            if (want && done_seq < want) {
                ++xq;
                if (!cv.wait_for(lk, std::chrono::seconds(5), [&] { return done_seq >= want; })) ++timeouts;
            }
            lk.unlock();
            std::this_thread::yield();
        }
    });
    for (uint64_t i = 0; i < kJobs; ++i) {
        std::unique_lock<std::mutex> lk(mu);
        if (!ring.next_free()) {
            ++bp;
            if (!cv.wait_for(lk, std::chrono::seconds(5), [&] { return ring.next_free(); })) {
                ++timeouts;
                break;
            }
        }
        const uint64_t seq = ring.seq;
        const uint32_t k = ring.take();
        if (in_use[k].exchange(true)) ++overtake;
        Job& j = jobs[k];
        j.seq = seq;
        j.k = k;
        j.to = static_cast<uint32_t>(i & 1u) ^ 1u;
        j.v = book[j.to].reserve();
        j.fail_out = i % 37 == 5;
        j.no_signal = i % 53 == 7;
        fifo.push_back(&j);
        cv.notify_all();
    }
    {
        std::unique_lock<std::mutex> lk(mu);
        CHECK(cv.wait_for(lk, std::chrono::seconds(10), [&] { return ring.idle(); }));
        CHECK(done_seq == kJobs);
        stop = true;
    }
    presents_done = true;
    cv.notify_all();
    helper.join();
    submitter.join();
    CHECK(overtake == 0);
    CHECK(timeouts == 0);
    for (uint32_t d = 0; d < 2; ++d) {
        for (size_t i = 1; i < signalled[d].size(); ++i) CHECK(signalled[d][i] > signalled[d][i - 1]);
        // Values never signalled (no_signal jobs) are covered by later ones except possibly the last of each device.
        CHECK(signalled[d].size() + 8 >= kJobs / 2);
    }
    MESSAGE("back-pressure waits: " << bp.load() << ", second-queue waits: " << xq.load());
}
