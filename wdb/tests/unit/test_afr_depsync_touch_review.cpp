// Review of w13-late (72322b6), finding R2, from the reviewer's model test (REVIEW.md R2), now part of wdb_mirror_tests.
// The model follows afr_depsync.cpp where it matters:
//  - present_gpu takes the ring entry and sets the job's queues under job_mu (the submit hook's wait loop sees the job busy from
//    then on), records and submits the copy-out (a few ms here), records the copy-in and only then publishes it as held;
//  - before_submit runs touch_submit first (held is loaded once; null -> nothing to flush), then, under job_mu, the second-queue
//    rule over every busy ring entry, waiting on job_cv for done_seq;
//  - the helper signals, then waits (bounded) for the copy-in to leave Held, then flushes it itself (flush=bound).
// The application's main thread presents and then blocks waiting for the second-queue thread's work (a D3D12 fence wait on the
// copy queue under vkd3d-proton, or a job system joining an upload thread), so nothing else flushes.
// Two forms of the second-queue wait run: 72322b6's (a plain wait for done_seq: released only by the helper's bound, the
// negative control, checked to wait that long) and the fix (touch::wait_second_queue, which flushes a copy-in that becomes held
// while it waits: released at once).
#include <doctest/doctest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

#include "layer/mirror/afr_depsync_overlap.h"
#include "layer/mirror/afr_depsync_touch.h"

using namespace wdb::mirror::afr::dsync;
using touch::Why;

namespace {
// Returns how long the second-queue submitter waited. fixed: the wait is touch::wait_second_queue (else 72322b6's).
std::chrono::milliseconds r2_model(bool fixed, std::chrono::milliseconds bound) {
    using clk = std::chrono::steady_clock;
    struct Job {
        uint64_t seq = 0;
        uint32_t k = 0;
        uint64_t q[2] = {0, 0};
        touch::In in = touch::In::Start;
    };
    std::mutex job_mu, hold_mu;
    std::condition_variable job_cv;
    overlap::Ring ring;
    Job jobs[overlap::kRingMax];
    std::atomic<Job*> held{nullptr};
    uint64_t done_seq = 0;
    bool fifo_has = false;
    Job* fifo_job = nullptr;  // what present_gpu pushes on the helper's fifo
    constexpr uint64_t kPresentQueueB = 0xB1, kCopyQueueB = 0xB2, kQueueA = 0xA1;

    auto flush = [&](Why) {
        if (!held.load()) return false;
        std::lock_guard<std::mutex> hl(hold_mu);
        Job* j = held.load();
        if (!j) return false;
        std::lock_guard<std::mutex> lk(job_mu);
        j->in = touch::In::Submitted;
        held.store(nullptr);
        job_cv.notify_all();
        return true;
    };

    std::atomic<bool> in_window{false}, submitter_past_touch{false};
    // present_gpu (owner change A -> B, the copy-in held on B's present queue)
    std::thread present([&] {
        Job* j;
        {
            std::lock_guard<std::mutex> lk(job_mu);
            const uint32_t k = ring.take();
            j = &jobs[k];
            *j = Job{};
            j->k = k;
            j->seq = ring.seq - 1;
            j->q[0] = kQueueA;
            j->q[1] = kPresentQueueB;
        }
        in_window = true;
        while (!submitter_past_touch.load()) std::this_thread::yield();  // the copy-out is recorded and submitted meanwhile
        {
            std::lock_guard<std::mutex> lk(job_mu);
            j->in = touch::In::Held;
            held.store(j);
            fifo_has = true;
            fifo_job = j;
        }
        job_cv.notify_all();
    });
    // helper (process): the value is signalled at once; then the bounded wait for the flush, then flush=bound
    std::thread helper([&] {
        Job* j = nullptr;
        {
            std::unique_lock<std::mutex> lk(job_mu);
            job_cv.wait(lk, [&] { return fifo_has; });
            j = fifo_job;
        }
        bool still;
        {
            std::unique_lock<std::mutex> lk(job_mu);
            still = !job_cv.wait_for(lk, bound, [&] { return !touch::helper_must_wait_submit(j->in); });
        }
        if (still) (void)flush(Why::Bound);
        std::lock_guard<std::mutex> lk(job_mu);
        ring.done(j->k);
        done_seq = j->seq + 1;
        job_cv.notify_all();
    });
    // the application's copy-queue thread on B: before_submit as in 72322b6
    clk::duration waited{};
    std::thread submitter([&] {
        while (!in_window.load()) std::this_thread::yield();
        const clk::time_point t0 = clk::now();
        // touch_submit: held is still null (not yet published): nothing to flush
        (void)held.load();
        submitter_past_touch = true;
        // the second-queue rule
        std::unique_lock<std::mutex> lk(job_mu);
        uint64_t wait_seq = 0;
        for (uint32_t k = 0; k < ring.n; ++k) {
            if (!ring.busy[k]) continue;
            const uint64_t sq[2] = {kQueueA, kCopyQueueB};
            bool w = false;
            for (uint32_t dev : {0u, 1u}) w = w || overlap::must_wait(true, jobs[k].q[dev], sq[dev]);
            if (w) wait_seq = std::max(wait_seq, jobs[k].seq + 1);
        }
        if (wait_seq && done_seq < wait_seq) {
            if (!fixed) {
                job_cv.wait_for(lk, 4 * bound, [&] { return done_seq >= wait_seq; });
            } else {
                (void)touch::wait_second_queue(lk, job_cv, clk::now() + 4 * bound, [&] { return done_seq >= wait_seq; }, [&] { return held.load() != nullptr; },
                                               [&] { return flush(Why::SecondQueue); });
            }
        }
        waited = clk::now() - t0;
    });
    present.join();
    submitter.join();
    helper.join();
    return std::chrono::duration_cast<std::chrono::milliseconds>(waited);
}
}  // namespace

TEST_CASE("touch review R2: 72322b6's second-queue wait is released only by the helper's bound (negative control)") {
    const auto bound = std::chrono::milliseconds(300);  // job_bound_ns: 61 s with WDB_WAIT_LIMIT_MS=20000; shortened here
    CHECK(r2_model(false, bound).count() >= 250);
}

TEST_CASE("touch review R2: a second-queue submit that passed touch_submit before the job was published is not left waiting for the bound") {
    const auto bound = std::chrono::milliseconds(300);
    CHECK(r2_model(true, bound).count() < 200);
}
