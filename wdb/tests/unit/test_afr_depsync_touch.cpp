// Ruling 67, the copy-in at the first touch (src/layer/mirror/afr_depsync_touch.h): the knob, the decision "may this submit touch
// an image of the held job" (tracked uses of every kind, secondaries, blind command buffers with readable and unreadable layouts,
// the undecidable cases), the flush reasons, and the held copy-in's resolve paths driven by three threads over the pure parts
// (present, helper, application submitter: touch, present, drain, second queue, AFR off, B out of use, the helper's bound).
#include <doctest/doctest.h>
#include <vulkan/vulkan_core.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "layer/mirror/afr_depsync_logic.h"
#include "layer/mirror/afr_depsync_overlap.h"
#include "layer/mirror/afr_depsync_touch.h"

using namespace wdb::mirror::afr::dsync;
using touch::Cb;
using touch::Touch;
using touch::Why;

namespace {
Cb cb(bool log, bool full, bool names, bool blind) {
    Cb c;
    c.log = log;
    c.full = full;
    c.names = names;
    c.blind = blind;
    return c;
}
}  // namespace

TEST_CASE("touch: WDB_AFR_DEPSYNC_AT parses start (default) and touch only") {
    touch::At a = touch::At::Touch;
    CHECK(touch::parse_at(nullptr, &a));
    CHECK(a == touch::At::Start);
    a = touch::At::Touch;
    CHECK(touch::parse_at("", &a));
    CHECK(a == touch::At::Start);
    CHECK(touch::parse_at("touch", &a));
    CHECK(a == touch::At::Touch);
    CHECK(touch::parse_at("start", &a));
    CHECK(a == touch::At::Start);
    a = touch::At::Touch;
    CHECK_FALSE(touch::parse_at("TOUCH", &a));
    CHECK_FALSE(touch::parse_at("1", &a));
    CHECK(a == touch::At::Touch);
    CHECK(std::string(touch::to_string(touch::At::Touch)) == "touch");
    CHECK(std::string(touch::to_string(Why::TouchTracked)) == "touch_tracked");
    CHECK(std::string(touch::to_string(Why::TouchBlind)) == "touch_blind");
    CHECK(std::string(touch::to_string(Why::Present)) == "present");
    CHECK(std::string(touch::to_string(Why::Drain)) == "drain");
    CHECK(std::string(touch::to_string(Why::SecondQueue)) == "second_queue");
    CHECK(std::string(touch::to_string(Why::Off)) == "off");
    CHECK(std::string(touch::to_string(Why::Bound)) == "bound");
}

TEST_CASE("touch: the layout numbers are Vulkan's, and the layer's unknown layout counts as readable") {
    CHECK(touch::kUndefined == VK_IMAGE_LAYOUT_UNDEFINED);
    CHECK(touch::kGeneral == VK_IMAGE_LAYOUT_GENERAL);
    CHECK(touch::kColorAttachment == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    CHECK(touch::kDepthStencilAttachment == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    CHECK(touch::kDepthStencilReadOnly == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
    CHECK(touch::kShaderReadOnly == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    CHECK(touch::kTransferSrc == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    CHECK(touch::kTransferDst == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    CHECK(touch::kPreinitialized == VK_IMAGE_LAYOUT_PREINITIALIZED);
    CHECK(touch::kPresentSrc == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    CHECK(touch::kDepthAttachment == VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL);
    CHECK(touch::kStencilAttachment == VK_IMAGE_LAYOUT_STENCIL_ATTACHMENT_OPTIMAL);
    CHECK(touch::kAttachmentOptimal == VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL);
    CHECK(kLayoutUnknown == 0);
    CHECK(touch::shader_readable(kLayoutUnknown));
    for (uint32_t l : {VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL,
                       VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_STENCIL_READ_ONLY_OPTIMAL,
                       VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_STENCIL_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL,
                       VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT, VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ_KHR, VK_IMAGE_LAYOUT_SHARED_PRESENT_KHR,
                       static_cast<VkImageLayout>(0x7ffffff0)})
        CHECK_MESSAGE(touch::shader_readable(l), "layout " << l);
    for (uint32_t l : {VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PREINITIALIZED, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                       VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_STENCIL_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL})
        CHECK_FALSE_MESSAGE(touch::shader_readable(l), "layout " << l);
}

TEST_CASE("touch: a command buffer that names the image touches it, whatever the layout and the other command buffers") {
    // "names" stands for every tracked use: attachment (rendering view, framebuffer), copy / blit / resolve / clear, a barrier, a push
    // descriptor read or write, a storage use, the layer's own layout notes, and the same inside an executed secondary (the
    // primary's log carries the secondary's events, dep_track.h DepLog::append_secondary).
    const Cb named = cb(true, true, true, false);
    for (uint32_t l : {VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_UNDEFINED}) {
        CHECK(touch::decide(&named, 1, l) == Touch::Tracked);
        const Cb two[2] = {cb(true, true, false, false), named};
        CHECK(touch::decide(two, 2, l) == Touch::Tracked);
        const Cb with_undecided[2] = {cb(false, false, false, false), named};
        CHECK(touch::decide(with_undecided, 2, l) == Touch::Tracked);
    }
    // Named by the layer's layout notes only (no recon log): still tracked.
    const Cb notes_only = cb(false, false, true, false);
    CHECK(touch::decide(&notes_only, 1, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) == Touch::Tracked);
}

TEST_CASE("touch: a blind command buffer touches an image only in a layout a shader can read") {
    const Cb blind = cb(true, true, false, true);
    CHECK(touch::decide(&blind, 1, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) == Touch::Blind);
    CHECK(touch::decide(&blind, 1, VK_IMAGE_LAYOUT_GENERAL) == Touch::Blind);
    CHECK(touch::decide(&blind, 1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL) == Touch::Blind);
    CHECK(touch::decide(&blind, 1, kLayoutUnknown) == Touch::Blind);
    CHECK(touch::decide(&blind, 1, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) == Touch::None);
    CHECK(touch::decide(&blind, 1, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) == Touch::None);
    CHECK(touch::decide(&blind, 1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL) == Touch::None);
    // A command buffer that neither draws nor dispatches (copies, clears of other images) cannot read it through a descriptor.
    const Cb xfer = cb(true, true, false, false);
    CHECK(touch::decide(&xfer, 1, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) == Touch::None);
    const Cb mixed[3] = {xfer, xfer, blind};
    CHECK(touch::decide(mixed, 3, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) == Touch::Blind);
    CHECK(touch::decide(mixed, 3, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) == Touch::None);
    // An empty submit (only semaphores or a fence) touches nothing.
    CHECK(touch::decide(nullptr, 0, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) == Touch::None);
}

TEST_CASE("touch: what cannot be decided counts as a touch") {
    const Cb nolog = cb(false, false, false, false);  // the recon did not observe the recording (or is off)
    const Cb dropped = cb(true, false, false, false);  // events lost to the cap, or a secondary without a log
    for (uint32_t l : {VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL}) {
        CHECK(touch::decide(&nolog, 1, l) == Touch::Undecided);
        CHECK(touch::decide(&dropped, 1, l) == Touch::Undecided);
        const Cb two[2] = {cb(true, true, false, true), dropped};
        CHECK(touch::decide(two, 2, l) == Touch::Undecided);
    }
    CHECK(touch::why_of(Touch::Undecided) == Why::TouchBlind);
    CHECK(touch::why_of(Touch::Blind) == Why::TouchBlind);
    CHECK(touch::why_of(Touch::Tracked) == Why::TouchTracked);
    CHECK(touch::why_of(Touch::None) == Why::Start);
}

TEST_CASE("touch: several images of one job, the strongest answer") {
    CHECK(touch::combine(Touch::None, Touch::None) == Touch::None);
    CHECK(touch::combine(Touch::None, Touch::Blind) == Touch::Blind);
    CHECK(touch::combine(Touch::Blind, Touch::Undecided) == Touch::Undecided);
    CHECK(touch::combine(Touch::Undecided, Touch::Tracked) == Touch::Tracked);
    CHECK(touch::combine(Touch::Tracked, Touch::None) == Touch::Tracked);
    // A blind draw with one image resting as an attachment and another resting sampled: the job is touched (one job per change of owner).
    const Cb blind = cb(true, true, false, true);
    Touch t = Touch::None;
    for (uint32_t l : {VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}) t = touch::combine(t, touch::decide(&blind, 1, l));
    CHECK(t == Touch::Blind);
}

TEST_CASE("touch: the submit rule: AFR off, then the second queue, then the decision") {
    CHECK(touch::on_submit(false, true, true, Touch::Tracked) == Why::Start);  // nothing held: nothing to do
    CHECK(touch::on_submit(true, false, true, Touch::Tracked) == Why::Off);
    CHECK(touch::on_submit(true, false, false, Touch::None) == Why::Off);  // AFR off: submitted whatever the submit does
    CHECK(touch::on_submit(true, true, true, Touch::None) == Why::SecondQueue);
    CHECK(touch::on_submit(true, true, false, Touch::Tracked) == Why::TouchTracked);
    CHECK(touch::on_submit(true, true, false, Touch::Blind) == Why::TouchBlind);
    CHECK(touch::on_submit(true, true, false, Touch::Undecided) == Why::TouchBlind);
    CHECK(touch::on_submit(true, true, false, Touch::None) == Why::Start);  // stays held
    CHECK(touch::on_present(true, true) == Why::Present);
    CHECK(touch::on_present(true, false) == Why::Off);
    CHECK(touch::on_present(false, true) == Why::Start);
}

TEST_CASE("touch: the helper signals a held copy-in's value and waits only while it is held") {
    overlap::Outcome o;
    o.out_submitted = o.out_done = o.host_done = o.can_signal = true;
    o.in_held = true;  // recorded, not yet submitted
    CHECK(overlap::plan_after_out(o).signal);  // the value is signalled ahead: the copy-in runs at once when it is submitted
    o.can_signal = false;  // B out of use: not signalled, and the layer cancels the held copy-in (it must never run)
    CHECK_FALSE(overlap::plan_after_out(o).signal);
    CHECK(touch::helper_must_wait_submit(touch::In::Held));
    CHECK_FALSE(touch::helper_must_wait_submit(touch::In::Submitted));
    CHECK_FALSE(touch::helper_must_wait_submit(touch::In::Failed));
    CHECK_FALSE(touch::helper_must_wait_submit(touch::In::Start));
    // A held copy-in that was never submitted (Failed): the job fails, only the source side can still be busy.
    o = overlap::Outcome{};
    o.out_submitted = o.out_done = o.host_done = o.can_signal = o.signalled = true;
    o.in_submitted = false;
    const overlap::Finish f = overlap::finish(o, 0, 1);
    CHECK_FALSE(f.ok);
    CHECK(f.busy == 0);
    CHECK(std::string(overlap::fail_step(o, "b_out_of_use")) == "b_out_of_use");
}

// The held copy-in's resolve paths at runtime, over the pure parts: a present thread makes 600 jobs (alternating reader), each
// copy-in held; an application thread submits the reader's frame (some submits touch, some do not, some go to a second queue,
// AFR goes off for a while); the helper signals, then waits for the copy-in to leave the held state (bounded, then submits it
// itself), then "completes" it. Presents flush what is still held, a drain thread flushes at random, and some jobs have a B out of
// use (cancelled, never submitted). Checked: every held copy-in is submitted exactly once or cancelled, never after the
// application's first touching submit of its frame (the landing is never late), never by two threads, every job resolves in
// order, nothing hangs.
TEST_CASE("touch: present, helper, submitter and drain on four threads with held copy-ins") {
    struct Job {
        uint64_t seq = 0;
        uint32_t k = 0;
        touch::In in = touch::In::Start;
        Why why = Why::Start;
        bool b_out = false;          // the reader is B and B is out of use when the helper looks
        uint32_t flushes = 0;        // submissions of the copy-in (must be at most 1)
        bool touched_before = false; // the application submitted a touching batch before the copy-in landed (a late landing)
    };
    std::mutex mu, hold_mu;
    std::condition_variable cv;
    overlap::Ring ring;
    Job jobs[overlap::kRing];
    std::deque<Job*> fifo;
    Job* held = nullptr;
    uint64_t done_seq = 0;
    bool stop = false;
    std::atomic<uint32_t> late{0}, double_flush{0}, bound_flush{0}, timeouts{0}, never{0};
    std::atomic<uint32_t> reasons[static_cast<int>(Why::kCount)] = {};
    constexpr uint64_t kJobs = 600;

    // flush_held: under hold_mu, then the state under mu (afr_depsync.cpp flush_held).
    auto flush = [&](Why w) {
        std::lock_guard<std::mutex> hl(hold_mu);
        std::lock_guard<std::mutex> lk(mu);
        Job* j = held;
        if (!j) return false;
        ++j->flushes;
        if (j->flushes > 1) ++double_flush;
        j->in = touch::In::Submitted;
        j->why = w;
        held = nullptr;
        ++reasons[static_cast<int>(w)];
        cv.notify_all();
        return true;
    };
    auto cancel = [&](Job& j) {
        std::lock_guard<std::mutex> hl(hold_mu);
        std::lock_guard<std::mutex> lk(mu);
        if (j.in != touch::In::Held) return;
        j.in = touch::In::Failed;
        if (held == &j) held = nullptr;
        cv.notify_all();
    };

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
            overlap::Outcome o;
            o.out_submitted = o.out_done = o.host_done = true;
            {
                std::lock_guard<std::mutex> lk(mu);
                o.in_held = j->in == touch::In::Held;
                o.in_submitted = j->in == touch::In::Submitted;
                o.can_signal = !j->b_out;
            }
            const overlap::Plan p = overlap::plan_after_out(o);
            if (o.in_held && !p.signal) cancel(*j);
            o.signalled = p.signal;
            if (o.in_held) {
                bool still;
                {
                    std::unique_lock<std::mutex> lk(mu);
                    still = !cv.wait_for(lk, std::chrono::milliseconds(20), [&] { return !touch::helper_must_wait_submit(j->in); });
                }
                if (still && flush(Why::Bound)) ++bound_flush;
                std::lock_guard<std::mutex> lk(mu);
                o.in_submitted = j->in == touch::In::Submitted;
            }
            o.in_done = o.signalled && o.in_submitted;
            const overlap::Finish f = overlap::finish(o, 0, 1);
            if (!f.ok) {
                std::lock_guard<std::mutex> lk(mu);
                if (!j->b_out) ++never;  // only a B out of use may leave a copy-in unsubmitted
            }
            std::lock_guard<std::mutex> lk(mu);
            ring.done(j->k);
            done_seq = j->seq + 1;
            cv.notify_all();
        }
    });
    std::atomic<bool> presents_done{false};
    // The application's frame: submits between presents. A touching submit (or a second-queue submit, or AFR off) flushes first;
    // a non-touching one leaves the copy-in held. Review R7: the submitter and the present thread overlap (no common lock: a
    // present may take a ring entry while a submit is being decided), and a second-queue submit waits on the CPU for the jobs in
    // flight as before_submit does (touch::wait_second_queue: it flushes a copy-in that becomes held while it waits, review R2).
    std::atomic<uint64_t> frame_no{0};
    std::atomic<uint32_t> xq_waits{0}, xq_flushes{0}, xq_slow{0};
    std::atomic<int64_t> xq_max_us{0};
    std::thread submitter([&] {
        uint32_t r = 12345;
        while (!presents_done.load()) {
            r = r * 1103515245u + 12345u;
            const uint32_t pick = (r >> 16) % 20;
            const bool second = (r >> 8) % 97 == 0;  // a second queue now and then (each waits for every job in flight)
            const bool afr_on = (frame_no.load() / 50) % 4 != 3;  // AFR off for a stretch now and then
            const Touch t = pick < 6 ? Touch::None : pick < 10 ? Touch::Tracked : pick < 13 ? Touch::Blind : pick < 14 ? Touch::Undecided : Touch::None;
            Job* was = nullptr;  // the job held when this submit is decided: it must have left the held state before the submit runs
            {
                std::lock_guard<std::mutex> lk(mu);
                was = held;
            }
            const Why w = touch::on_submit(was != nullptr, afr_on, second, t);
            if (w != Why::Start) (void)flush(w);
            if (t != Touch::None || second || !afr_on) {
                std::lock_guard<std::mutex> lk(mu);
                if (was && was->in == touch::In::Held) {
                    was->touched_before = true;
                    ++late;
                }
            }
            if (second) {  // the second-queue rule: wait for every job in flight now (taken entries included, published or not)
                const auto t0 = std::chrono::steady_clock::now();
                std::unique_lock<std::mutex> lk(mu);
                uint64_t wait_seq = 0;
                for (uint32_t k = 0; k < ring.n; ++k)
                    if (ring.busy[k]) wait_seq = std::max(wait_seq, jobs[k].seq + 1);
                if (wait_seq && done_seq < wait_seq) {
                    ++xq_waits;
                    uint32_t nf = 0;
                    (void)touch::wait_second_queue(
                        lk, cv, t0 + std::chrono::seconds(5), [&] { return done_seq >= wait_seq; }, [&] { return held != nullptr; },
                        [&] {
                            const bool f = flush(Why::SecondQueue);
                            if (f) ++xq_flushes;
                            return f;
                        },
                        &nf);
                }
                const int64_t us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
                if (us > xq_max_us.load()) xq_max_us = us;
                if (us > 15000) ++xq_slow;  // the helper's bound (20 ms here) released it: a held copy-in was left waiting
            }
            std::this_thread::sleep_for(std::chrono::microseconds(25));  // a few submits per frame
        }
    });
    std::thread drainer([&] {
        while (!presents_done.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(3));
            (void)flush(Why::Drain);  // wait-idle, an image destroyed, the audit: drain_jobs flushes first
        }
    });
    for (uint64_t i = 0; i < kJobs; ++i) {
        (void)flush(touch::on_present(true, true));  // the reader's next present: at the latest
        Job* jp = nullptr;
        {
            std::unique_lock<std::mutex> lk(mu);
            if (!ring.next_free() && !cv.wait_for(lk, std::chrono::seconds(5), [&] { return ring.next_free(); })) {
                ++timeouts;
                break;
            }
            const uint64_t seq = ring.seq;
            const uint32_t k = ring.take();  // the entry is busy from here: a second-queue waiter waits for it
            jp = &jobs[k];
            *jp = Job{};
            jp->seq = seq;
            jp->k = k;
            jp->b_out = i % 41 == 9;
        }
        // present_gpu records and submits the copy-out and records the copy-in before it publishes the job (the R2 window)
        std::this_thread::sleep_for(std::chrono::microseconds(i % 5 == 0 ? 300 : 20));
        {
            std::lock_guard<std::mutex> lk(mu);
            jp->in = touch::In::Held;
            held = jp;
            fifo.push_back(jp);
        }
        cv.notify_all();
        ++frame_no;
        std::this_thread::sleep_for(std::chrono::microseconds(i % 7 == 0 ? 400 : 50));
    }
    (void)flush(Why::Drain);  // device destruction: quiesce drains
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
    drainer.join();
    CHECK(late == 0);
    CHECK(xq_slow == 0);
    CHECK(double_flush == 0);
    CHECK(never == 0);
    CHECK(timeouts == 0);
    CHECK(reasons[static_cast<int>(Why::Present)] + reasons[static_cast<int>(Why::TouchTracked)] + reasons[static_cast<int>(Why::TouchBlind)] > 0);
    MESSAGE("flushes: touch_tracked " << reasons[1].load() << ", touch_blind " << reasons[2].load() << ", present " << reasons[3].load() << ", drain "
                                      << reasons[4].load() << ", second_queue " << reasons[5].load() << ", off " << reasons[6].load() << ", bound "
                                      << bound_flush.load() << "; second-queue waits " << xq_waits.load() << " (max " << xq_max_us.load()
                                      << " us, flushed from the wait " << xq_flushes.load() << ")");
}

// ---- ruling 67 as reviewed (REVIEW.md R3-R6): the pure parts of the fixes ------------------------------------------------

TEST_CASE("touch review R3: a submit on the copy-in's queue that waits on a timeline semaphore lands the copy-in first") {
    // On 72322b6 a non-touching submit stayed behind the held copy-in whatever it waited for (on_submit had no such input).
    CHECK(touch::on_submit(true, true, false, Touch::None, true) == Why::TouchWait);
    CHECK(touch::on_submit(true, true, false, Touch::None, false) == Why::Start);  // a binary wait (or none): stays held
    CHECK(touch::on_submit(true, true, false, Touch::Tracked, true) == Why::TouchTracked);  // a touch keeps its own reason
    CHECK(touch::on_submit(true, true, false, Touch::Blind, true) == Why::TouchBlind);
    CHECK(touch::on_submit(true, true, true, Touch::None, true) == Why::SecondQueue);
    CHECK(touch::on_submit(true, false, false, Touch::None, true) == Why::Off);
    CHECK(touch::on_submit(false, true, false, Touch::None, true) == Why::Start);
    CHECK(std::string(touch::to_string(Why::TouchWait)) == "touch_wait");
    CHECK(std::string(touch::to_string(Why::BindSparse)) == "bind_sparse");
    // The AFR_DEP_SYNC_TOTAL indices of the old reasons do not move (keys are append-only).
    CHECK(static_cast<int>(Why::Bound) == 7);
    CHECK(static_cast<int>(Why::TouchWait) == 8);
}

TEST_CASE("touch review R4: an image that had a layout note on part of it counts as shader-readable") {
    // A layered shadow atlas: layer k left COLOR_ATTACHMENT by the last barrier, the others SHADER_READ_ONLY.
    const Cb blind = cb(true, true, false, true);
    CHECK(touch::decide(&blind, 1, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) == Touch::None);  // 72322b6's answer: late
    CHECK(touch::decide(&blind, 1, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, true) == Touch::Blind);
    CHECK(touch::decide(&blind, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, true) == Touch::Blind);
    const Cb quiet = cb(true, true, false, false);  // no draw, no dispatch, names nothing: still nothing
    CHECK(touch::decide(&quiet, 1, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, true) == Touch::None);
    CHECK(touch::readable_for_decision(VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, true));
    CHECK_FALSE(touch::readable_for_decision(VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, false));
    // covers_whole: the subresource ranges of barriers and views.
    constexpr uint32_t R = VK_REMAINING_MIP_LEVELS, C = VK_IMAGE_ASPECT_COLOR_BIT, DS = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    static_assert(VK_REMAINING_MIP_LEVELS == touch::kRemaining && VK_REMAINING_ARRAY_LAYERS == touch::kRemaining);
    CHECK(touch::covers_whole(0, 1, 0, 1, C, 1, 1, C));
    CHECK(touch::covers_whole(0, R, 0, R, C, 4, 6, C));
    CHECK(touch::covers_whole(0, 4, 0, 6, C, 4, 6, C));
    CHECK_FALSE(touch::covers_whole(0, 1, 0, R, C, 4, 1, C));  // one mip of four
    CHECK_FALSE(touch::covers_whole(2, R, 0, R, C, 4, 1, C));  // from mip 2
    CHECK_FALSE(touch::covers_whole(0, R, 3, 1, C, 1, 6, C));  // layer 3 of 6
    CHECK_FALSE(touch::covers_whole(0, R, 0, 5, C, 1, 6, C));
    CHECK_FALSE(touch::covers_whole(0, R, 0, R, VK_IMAGE_ASPECT_DEPTH_BIT, 1, 1, DS));  // depth only of depth-stencil
    CHECK(touch::covers_whole(0, R, 0, R, DS, 1, 1, DS));
    CHECK(touch::covers_whole(0, R, 0, R, C, 1, 1, 0));  // aspects not known: not compared
}

TEST_CASE("touch review R5 / R6: a sparse, unseen-bound or aliased job image is never held") {
    touch::ImgBind ok;
    ok.bound = true;
    CHECK(touch::hold_refused(&ok, 1) == touch::NoHold::None);
    CHECK(touch::hold_refused(nullptr, 0) == touch::NoHold::None);
    touch::ImgBind v[3] = {ok, ok, ok};
    v[1].aliased = true;
    CHECK(touch::hold_refused(v, 3) == touch::NoHold::Aliased);
    v[2].bound = false;  // a swapchain bind, a bind the layer did not see: not sure, not held
    CHECK(touch::hold_refused(v, 3) == touch::NoHold::Unbound);
    v[0].sparse = true;
    CHECK(touch::hold_refused(v, 3) == touch::NoHold::Sparse);
    CHECK(std::string(touch::to_string(touch::NoHold::Aliased)) == "aliased");
    // Ranges of one memory object.
    CHECK(touch::ranges_overlap(0, 100, 50, 100));
    CHECK(touch::ranges_overlap(50, 100, 0, 100));
    CHECK_FALSE(touch::ranges_overlap(0, 100, 100, 100));  // adjacent: no overlap
    CHECK_FALSE(touch::ranges_overlap(200, 10, 0, 100));
    CHECK(touch::ranges_overlap(0, 0, 4096, 16));  // a size not known: overlaps
    CHECK(touch::ranges_overlap(0, 64, 0, 64));
}
