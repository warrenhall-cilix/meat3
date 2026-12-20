// Review 4 (REVIEW4.md of w13-late 8652f6c and w13-pairs 3c764d5) and the rulings on it ("Round 4 as reviewed", rulings 67a, 70,
// 68.10a): the reviewer's model tests (N2, P2) and the join's own. Each model follows afr_depsync.cpp where it matters and runs
// the old form as the negative control (it must show the fault) next to the fixed form.
#include <doctest/doctest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "layer/mirror/afr_depsync_overlap.h"
#include "layer/mirror/afr_depsync_touch.h"
#include "layer/mirror/afr_own_history.h"

using namespace wdb::mirror::afr::dsync;
using clk = std::chrono::steady_clock;

// ---- N2: drain_jobs during the present's take-then-publish window ----------------------------------------------------------
namespace {
// The reviewer's model (test_review4.cpp N2). fixed: drain_jobs waits through touch::wait_second_queue (flushing a copy-in that
// becomes held while it waits); else 547adde's plain wait for ring.idle(). Returns how long the drain waited.
long long n2_model(bool fixed, std::chrono::milliseconds bound) {
    std::mutex job_mu;
    std::condition_variable cv;
    overlap::Ring ring;
    touch::In in = touch::In::Start;
    std::atomic<bool> held{false};
    bool fifo = false;
    std::atomic<bool> taken{false}, drainer_past_flush{false};
    auto flush = [&] {  // flush_held(Drain): submits the held copy-in
        std::lock_guard<std::mutex> lk(job_mu);
        if (!held.load()) return false;
        in = touch::In::Submitted;
        held = false;
        cv.notify_all();
        return true;
    };
    std::thread present([&] {
        {
            std::lock_guard<std::mutex> lk(job_mu);
            (void)ring.take();
        }
        taken = true;
        while (!drainer_past_flush.load()) std::this_thread::yield();  // copy-out recorded and submitted meanwhile
        {
            std::lock_guard<std::mutex> lk(job_mu);
            in = touch::In::Held;
            held = true;
            fifo = true;
        }
        cv.notify_all();
    });
    std::thread helper([&] {
        std::unique_lock<std::mutex> lk(job_mu);
        cv.wait(lk, [&] { return fifo; });
        if (!cv.wait_for(lk, bound, [&] { return in != touch::In::Held; })) in = touch::In::Submitted, held = false;  // flush=bound
        ring.done(0);
        cv.notify_all();
    });
    clk::duration waited{};
    std::thread drainer([&] {
        while (!taken.load()) std::this_thread::yield();
        const auto t0 = clk::now();
        (void)flush();  // drain_jobs: flush_held(Drain) first: nothing is held yet
        drainer_past_flush = true;
        std::unique_lock<std::mutex> lk(job_mu);
        if (fixed)
            (void)touch::wait_second_queue(lk, cv, clk::now() + 4 * bound, [&] { return ring.idle(); }, [&] { return held.load(); },
                                           [&] { return flush(); });
        else
            (void)cv.wait_for(lk, 4 * bound, [&] { return ring.idle(); });
        waited = clk::now() - t0;
    });
    present.join();
    drainer.join();
    helper.join();
    return std::chrono::duration_cast<std::chrono::milliseconds>(waited).count();
}
}  // namespace

TEST_CASE("review4 N2: the old drain_jobs wait is released only by the helper's bound (negative control)") {
    CHECK(n2_model(false, std::chrono::milliseconds(300)) >= 250);
}

TEST_CASE("review4 N2: drain_jobs flushes a copy-in that becomes held while it waits") {
    CHECK(n2_model(true, std::chrono::milliseconds(300)) < 200);
}

// ---- N1: a destroy on one thread against a change-of-owner present on another ---------------------------------------------
namespace {
// The model of the registry (g_img, Dev::imgs), pool_mu and one job. present: under pool_mu, collects the registered images that
// are not dying into a job and holds its copy-in; the copy-in is flushed later (another submit) by naming each image.
// destroyer: before_destroy_image, then the driver's destroy (destroyed = true), then forget (unregistered).
// fixed: before_destroy_image takes pool_mu, marks the image dying, then drains (flushes a held job); else the R1 form (drain
// only, no pool_mu, nothing marked). The window: the present collects right after the destroyer's drain.
struct N1Out {
    bool copied_into_destroyed = false;  // a copy-in was submitted naming an image after its driver destroy
    bool cancelled = false;              // a flush found an image unregistered and cancelled the copy-in
};
N1Out n1_model(bool fixed) {
    std::mutex pool_mu;
    std::shared_mutex g_mu;
    struct Im {
        bool dying = false, destroyed = false;
    };
    Im img;
    bool registered = true;
    std::vector<Im*> imgs{&img};
    std::mutex job_mu;
    std::vector<Im*> held;  // the held copy-in's images
    bool held_on = false;
    N1Out out;
    auto flush = [&] {
        // as flush_held: g_mu (shared) is read and released before job_mu, a leaf (the present takes g_mu -> job_mu)
        bool gone = false;
        {
            std::shared_lock<std::shared_mutex> gl(g_mu);
            gone = !registered;
        }
        std::lock_guard<std::mutex> lk(job_mu);
        if (!held_on) return;
        held_on = false;
        if (fixed && touch::held_action(gone) == touch::HeldAct::Cancel) {
            out.cancelled = true;
            return;
        }
        for (Im* i : held)
            if (i->destroyed) out.copied_into_destroyed = true;
    };
    std::atomic<bool> drained{false}, collected{false};
    std::thread present([&] {
        while (!drained.load()) std::this_thread::yield();  // the window: right after the destroyer's drain
        {
            std::unique_lock<std::mutex> pl(pool_mu, std::defer_lock);
            if (fixed) pl.lock();  // on_present holds pool_mu across the whole collection
            std::shared_lock<std::shared_mutex> gl(g_mu);
            std::lock_guard<std::mutex> lk(job_mu);
            held.clear();
            for (Im* i : imgs)
                if (!i->dying) held.push_back(i);
            held_on = !held.empty();
        }
        collected = true;
    });
    std::thread destroyer([&] {
        {
            std::unique_lock<std::mutex> pl(pool_mu, std::defer_lock);
            if (fixed) {
                pl.lock();
                std::unique_lock<std::shared_mutex> gl(g_mu);
                img.dying = true;
                imgs.erase(std::remove(imgs.begin(), imgs.end(), &img), imgs.end());
            }
            flush();  // drain_jobs: a held copy-in is flushed (nothing held yet)
            drained = true;
            if (fixed) {
                pl.unlock();  // the present may run now: it no longer collects the image
            }
            while (!fixed && !collected.load()) std::this_thread::yield();  // the R1 form: the present collects inside the window
        }
        if (fixed) {
            while (!collected.load()) std::this_thread::yield();
        }
        img.destroyed = true;  // the driver's vkDestroyImage
        {
            std::unique_lock<std::shared_mutex> gl(g_mu);  // forget
            registered = false;
            imgs.erase(std::remove(imgs.begin(), imgs.end(), &img), imgs.end());
        }
    });
    present.join();
    destroyer.join();
    flush();  // the reader's next touching submit or present
    return out;
}
}  // namespace

TEST_CASE("review4 N1: the R1 form lets a present on another thread collect the image after the drain (negative control)") {
    const N1Out o = n1_model(false);
    CHECK(o.copied_into_destroyed);
}

TEST_CASE("review4 N1: pool_mu and dying keep the image out of every later job") {
    const N1Out o = n1_model(true);
    CHECK_FALSE(o.copied_into_destroyed);
    CHECK_FALSE(o.cancelled);  // nothing named it: no job is lost
}

TEST_CASE("review4 N1: a held copy-in naming an unregistered image is cancelled, never submitted") {
    CHECK(touch::held_action(false) == touch::HeldAct::Submit);
    CHECK(touch::held_action(true) == touch::HeldAct::Cancel);
    // The helper still signals a cancelled copy-in's value (plan_after_out sees it as held), so nothing waits on it; the job fails.
    overlap::Outcome o;
    o.out_submitted = o.out_done = o.host_done = o.can_signal = true;
    o.in_held = true;  // afr_depsync.cpp process: in_held = Held || cancelled
    CHECK(overlap::plan_after_out(o).signal);
    o.in_held = false;
    o.signalled = true;
    CHECK_FALSE(overlap::finish(o, 0, 1).ok);  // lost: AFR_DEP_FAIL step=held_image_destroyed, AFR off at the frame's end
}

// ---- P1: a pair half destroyed while its same-card copy may still run ------------------------------------------------------
namespace {
// present: submits a same-card copy x -> y on the owner's card (a GPU thread runs it for ~30 ms) after the frame, whose own fence
// signals before the copy is done. destroyer: waits the frame's fence (an application's usual wait), then before_destroy_image,
// then the driver's destroy. fixed: before_destroy_image settles the pair copies (gated on pairs_any) under pool_mu; else the
// 3c764d5 form (nothing before the driver; forget settles only after it).
bool p1_model(bool fixed) {
    std::mutex pool_mu;
    std::atomic<bool> frame_done{false}, copy_done{false}, destroyed{false}, copy_saw_destroyed{false};
    bool pairs_any = false, copy_sub = false;
    std::thread gpu;
    {
        std::lock_guard<std::mutex> pl(pool_mu);  // on_present: pairs_copy under pool_mu
        pairs_any = true;
        copy_sub = true;
        gpu = std::thread([&] {
            frame_done = true;  // the frame's fence
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
            if (destroyed.load()) copy_saw_destroyed = true;  // the copy writes y
            copy_done = true;
        });
    }
    std::thread destroyer([&] {
        while (!frame_done.load()) std::this_thread::yield();  // vkWaitForFences on the frame
        if (fixed) {
            std::lock_guard<std::mutex> pl(pool_mu);
            const bool pair_half = true;
            if (pairs_any && pair_half && copy_sub) {  // pairs_settle: every submitted copy seen done
                while (!copy_done.load()) std::this_thread::yield();
                copy_sub = false;
            }
        }
        destroyed = true;  // the driver's vkDestroyImage
    });
    destroyer.join();
    gpu.join();
    return copy_saw_destroyed.load();
}
}  // namespace

TEST_CASE("review4 P1: without the pre-destroy settle the same-card copy runs on a destroyed image (negative control)") {
    CHECK(p1_model(false));
}

TEST_CASE("review4 P1: the pre-destroy settle waits for the same-card copy") {
    CHECK_FALSE(p1_model(true));
}

// ---- P2 / ruling 68.10a: two unrelated images refreshed in alternate frames ------------------------------------------------
namespace {
// Under ab, frame k belongs to device k % 2. writes: which devices write the image; reads: in which devices' frames its first
// access is a read of an earlier frame's write (a read edge the recon sees).
own::Freq run(uint32_t frames, bool even_w, bool odd_w, bool even_r = false, bool odd_r = false) {
    own::Freq f;
    for (uint32_t k = 0; k < frames; ++k) {
        own::note(f, k % 2, (k % 2 == 0) ? even_w : odd_w);
        own::note_read(f, k % 2, (k % 2 == 0) ? even_r : odd_r);
    }
    return f;
}
}  // namespace

TEST_CASE("review4 P2: write counters alone cannot tell two shadow cascades from a ping-pong history (the reviewer's case)") {
    own::PairCand c[2];
    c[0].f = run(32, true, false);  // cascade 2: refreshed in A's frames
    c[1].f = run(32, false, true);  // cascade 3: refreshed in B's frames
    const own::PairPick p = own::pair_decide(c, 2, true);
    CHECK(p.why == own::PairWhy::Pair);  // no reads seen (blind): pairs under the switch, as documented (AFR.md 17.19)
    CHECK_FALSE(p.reads_seen);
}

TEST_CASE("ruling 68.10a: where reads are seen, the history read pattern is required") {
    // A ping-pong history: x written in A's frames and read first in B's, y the reverse.
    {
        own::PairCand c[2];
        c[0].f = run(32, true, false, false, true);
        c[1].f = run(32, false, true, true, false);
        const own::PairPick p = own::pair_decide(c, 2, true);
        CHECK(p.why == own::PairWhy::Pair);
        CHECK(p.reads_seen);
    }
    // Two images each read first in every frame (an incremental refresh: each device reads its own half before writing it).
    {
        own::PairCand c[2];
        c[0].f = run(32, true, false, true, true);
        c[1].f = run(32, false, true, true, true);
        const own::PairPick p = own::pair_decide(c, 2, true);
        CHECK(p.why == own::PairWhy::ReadPattern);
        CHECK_FALSE(own::final_refusal(p.why));  // looked at again at every present
    }
    // Reads seen, but only of one half: the other is not read across frames (not a history).
    {
        own::PairCand c[2];
        c[0].f = run(32, true, false, false, true);
        c[1].f = run(32, false, true, false, false);
        CHECK(own::pair_decide(c, 2, true).why == own::PairWhy::ReadPattern);
    }
    // The owner reads its own half first (x read in A's frames): refused.
    {
        own::PairCand c[2];
        c[0].f = run(32, true, false, true, false);
        c[1].f = run(32, false, true, false, true);
        CHECK(own::pair_decide(c, 2, true).why == own::PairWhy::ReadPattern);
    }
    CHECK(std::string(own::to_string(own::PairWhy::ReadPattern)) == "read_pattern");
}

// ---- P3 ---------------------------------------------------------------------------------------------------------------------
TEST_CASE("review4 P3: no pairs step in an audit frame, before the first pair too") {
    CHECK(own::pairs_step_due(true, true, false));
    CHECK_FALSE(own::pairs_step_due(true, true, true));  // 3c764d5 took it when no pair was kept own yet (pair_audit false)
    CHECK_FALSE(own::pairs_step_due(true, false, false));
    CHECK_FALSE(own::pairs_step_due(false, true, false));
}

// ---- Ruling 70: which aliasing refuses a hold --------------------------------------------------------------------------------
TEST_CASE("ruling 70: a buffer over a non-linear image does not refuse the hold; an image, a linear job image or unknown does") {
    using touch::AliasKind;
    CHECK_FALSE(touch::alias_refuses(AliasKind::None, false));
    CHECK_FALSE(touch::alias_refuses(AliasKind::None, true));
    CHECK_FALSE(touch::alias_refuses(AliasKind::Buffer, false));  // vkd3d-proton's heap buffer, DXVK's chunk buffer: held (hold_alias_buffer)
    CHECK(touch::alias_refuses(AliasKind::Buffer, true));          // (b) a LINEAR job image: its bytes through the buffer are defined
    CHECK(touch::alias_refuses(AliasKind::Image, false));          // (a) another image, any tiling
    CHECK(touch::alias_refuses(AliasKind::Image, true));
    CHECK(touch::alias_refuses(AliasKind::Unknown, false));        // (c) not seen / the bindings overflowed
    CHECK(touch::alias_max(AliasKind::Buffer, AliasKind::Image) == AliasKind::Image);
    CHECK(touch::alias_max(AliasKind::Unknown, AliasKind::Buffer) == AliasKind::Unknown);
    CHECK(touch::alias_max(AliasKind::None, AliasKind::Buffer) == AliasKind::Buffer);
    CHECK(std::string(touch::to_string(AliasKind::Buffer)) == "buffer");
    CHECK(std::string(touch::to_string(AliasKind::Unknown)) == "unknown");
    // With the refusal folded into ImgBind::aliased, hold_refused keeps its order (sparse, unbound, aliased).
    touch::ImgBind ib[2] = {{false, true, touch::alias_refuses(AliasKind::Buffer, false)}, {false, true, false}};
    CHECK(touch::hold_refused(ib, 2) == touch::NoHold::None);
    ib[1].aliased = touch::alias_refuses(AliasKind::Image, false);
    CHECK(touch::hold_refused(ib, 2) == touch::NoHold::Aliased);
}
