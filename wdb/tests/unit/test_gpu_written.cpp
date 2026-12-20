// GPU writes into shadowed upload memory (src/layer/mirror/gpu_written_logic.h): the per-command-buffer ranges and uses, and the
// per-device tracker that hands a submit's ranges out only once the application can know that submit is done.
#include <doctest/doctest.h>

#include "layer/mirror/gpu_written_logic.h"

using namespace wdb::mirror::gwr;

namespace {
int a0, a1;
const void* const A = &a0;
const void* const B = &a1;
constexpr Key Q1 = 0x100, Q2 = 0x200, F1 = 0x10, F2 = 0x20, S1 = 0x30, T1 = 0x40;

std::vector<Range> one(const void* alloc, uint64_t off, uint64_t len) { return {Range{alloc, 1, off, len}}; }
}  // namespace

TEST_CASE("gpu written: a command buffer's ranges merge per allocation, collapse past the cap") {
    CbList l;
    CHECK(l.empty());
    l.add(A, 1, 0, 16);
    l.add(A, 1, 16, 16);  // touches
    l.add(A, 1, 100, 4);
    l.add(B, 1, 0, 16);
    l.add(A, 2, 0, 16);   // same wrapper, another allocation id: kept apart
    l.add(A, 1, 0, 0);    // empty
    REQUIRE(l.r.size() == 4);
    CHECK(l.r[0].len == 32);
    for (uint64_t i = 0; i < CbList::kCap + 4; ++i) l.add(B, 1, 1000 + i * 64, 8);
    CHECK(l.hulls >= 1);
    CHECK(l.r.size() <= CbList::kCap);
    bool hull = false;
    for (const Range& r : l.r)
        if (r.alloc == B && r.off == 0 && range_end(r) > 1000) hull = true;  // the collapse took B's ranges into one hull
    CHECK(hull);
    l.use(A, 0, B);
    l.use(A, 0, B);  // dedup
    l.use(A, 1, B);
    CHECK(l.uses.size() == 2);
    CbList s;
    s.bda = true;
    s.add(A, 1, 4096, 8);
    s.use(B, 3, A);
    const size_t before = l.r.size();
    l.merge(s);
    CHECK(l.bda);
    CHECK(l.uses.size() == 3);
    CHECK(l.r.size() == before + 1);
    l.clear();
    CHECK(l.empty());
}

TEST_CASE("gpu written: normalise merges overlapping ranges of one allocation") {
    std::vector<Range> v{{A, 1, 100, 10}, {A, 1, 0, 50}, {A, 1, 40, 20}, {B, 1, 0, 8}, {A, 1, 60, 1}};
    normalise(v);
    // A: [0,61) and [100,110); B: [0,8)
    size_t na = 0;
    for (const Range& r : v)
        if (r.alloc == A) ++na;
    CHECK(na == 2);
    CHECK(v.size() == 3);
}

TEST_CASE("gpu written: nothing is recorded or handed out without a range") {
    Tracker t;
    CHECK(!t.active());
    std::vector<Range> out;
    t.fence_done(F1);
    t.device_idle();
    CHECK(t.take_done(&out) == 0);
    CHECK(out.empty());
}

TEST_CASE("gpu written: a fence hands out its own submit and every earlier one on the queue, nothing later") {
    Tracker t;
    t.submit(Q1, 0, nullptr, 0, nullptr, 0, one(A, 0, 16));    // serial 1, no fence
    t.submit(Q1, F1, nullptr, 0, nullptr, 0, one(A, 64, 16));  // serial 2, fence F1
    t.submit(Q1, F2, nullptr, 0, nullptr, 0, one(A, 128, 16)); // serial 3, fence F2
    CHECK(t.pending() == 3);
    std::vector<Range> out;
    CHECK(t.take_done(&out) == 0);  // nothing known done yet
    t.fence_done(F1);
    CHECK(t.take_done(&out) == 2);
    REQUIRE(out.size() == 2);
    CHECK(out[0].off == 0);
    CHECK(out[1].off == 64);
    out.clear();
    CHECK(t.take_done(&out) == 0);  // handed out once
    t.fence_done(F2);
    CHECK(t.take_done(&out) == 1);
    CHECK(out[0].off == 128);
    CHECK(!t.active());
}

TEST_CASE("gpu written: a fence of another queue says nothing about this queue") {
    Tracker t;
    t.submit(Q1, 0, nullptr, 0, nullptr, 0, one(A, 0, 16));
    t.submit(Q2, F2, nullptr, 0, nullptr, 0, {});  // recorded because active
    t.fence_done(F2);
    std::vector<Range> out;
    CHECK(t.take_done(&out) == 0);
    t.queue_idle(Q1);
    CHECK(t.take_done(&out) == 1);
}

TEST_CASE("gpu written: a timeline value reached completes every recorded signal up to it") {
    Tracker t;
    SemOp s5{T1, 5, true}, s6{T1, 6, true};
    t.submit(Q1, 0, &s5, 1, nullptr, 0, one(A, 0, 16));
    t.submit(Q2, 0, &s6, 1, nullptr, 0, one(B, 0, 16));
    std::vector<Range> out;
    t.timeline_reached(T1, 4);
    CHECK(t.take_done(&out) == 0);
    t.timeline_reached(T1, 5);
    CHECK(t.take_done(&out) == 1);
    CHECK(out[0].alloc == A);
    out.clear();
    t.timeline_reached(T1, 9);
    CHECK(t.take_done(&out) == 1);
    CHECK(out[0].alloc == B);
}

TEST_CASE("gpu written: a completed submit implies what it waited for (binary and timeline, across queues)") {
    Tracker t;
    SemOp sb{S1, 0, false};
    t.submit(Q1, 0, &sb, 1, nullptr, 0, one(A, 0, 16));  // Q1 writes, signals S1
    t.submit(Q2, F2, nullptr, 0, &sb, 1, {});             // Q2 waits S1, fence F2
    t.fence_done(F2);
    std::vector<Range> out;
    CHECK(t.take_done(&out) == 1);

    Tracker u;
    SemOp s3{T1, 3, true};
    u.submit(Q1, 0, &s3, 1, nullptr, 0, one(A, 0, 16));
    u.submit(Q2, F2, nullptr, 0, &s3, 1, {});
    u.fence_done(F2);
    out.clear();
    CHECK(u.take_done(&out) == 1);
}

TEST_CASE("gpu written: device idle hands out everything; a forgotten allocation is never handed out") {
    Tracker t;
    t.submit(Q1, 0, nullptr, 0, nullptr, 0, one(A, 0, 16));
    t.submit(Q2, 0, nullptr, 0, nullptr, 0, {Range{A, 1, 32, 8}, Range{B, 1, 0, 8}});
    t.forget_alloc(A);
    CHECK(t.pending() == 1);  // the first entry had only A
    t.device_idle();
    std::vector<Range> out;
    CHECK(t.take_done(&out) == 1);
    REQUIRE(out.size() == 1);
    CHECK(out[0].alloc == B);
    CHECK(t.records() == 0);  // nothing pending: nothing kept
}

TEST_CASE("gpu written: a cancelled submit leaves no entry") {
    Tracker t;
    const Tracker::Ref r = t.submit(Q1, F1, nullptr, 0, nullptr, 0, one(A, 0, 16));
    t.cancel(r);
    CHECK(!t.active());
    CHECK(t.records() == 0);
}

TEST_CASE("gpu written: a fence reset and reused on another queue names only its new submit") {
    // sync.cpp hands a reset (or destroyed) fence to fence_done: the spec allows a reset only once its submit is done.
    Tracker t;
    t.submit(Q1, F1, nullptr, 0, nullptr, 0, one(A, 0, 16));   // Q1 serial 1, F1
    std::vector<Range> out;
    t.fence_done(F1);                                           // vkResetFences(F1)
    CHECK(t.take_done(&out) == 1);
    t.submit(Q2, F1, nullptr, 0, nullptr, 0, one(B, 0, 16));   // F1 again, on Q2
    t.submit(Q1, 0, nullptr, 0, nullptr, 0, one(A, 64, 16));   // Q1 serial 2, no fence: not done
    out.clear();
    t.fence_done(F1);
    CHECK(t.take_done(&out) == 1);
    REQUIRE(out.size() == 1);
    CHECK(out[0].alloc == B);
    CHECK(t.pending() == 1);
    t.fence_done(F1);  // a second signal of F1 that no recorded submit made (an acquire's): says nothing
    out.clear();
    CHECK(t.take_done(&out) == 0);
}

TEST_CASE("gpu written: a failed submit leaves no fence record, so resetting its fence completes nothing") {
    // A's vkQueueSubmit failed: the fence was never armed and may be reset at once (valid). Before 2026-11-20 the record stayed and
    // the reset marked every earlier submit of the queue done while it could still be writing.
    Tracker t;
    t.submit(Q1, 0, nullptr, 0, nullptr, 0, one(A, 0, 16));             // serial 1, still running
    const Tracker::Ref r = t.submit(Q1, F1, nullptr, 0, nullptr, 0, {});  // recorded (active), no ranges: its submit fails
    CHECK(!t.cancel(r));                                                  // no entry of its own went
    t.fence_done(F1);                                                     // vkResetFences(F1)
    std::vector<Range> out;
    CHECK(t.take_done(&out) == 0);
    t.submit(Q1, F1, nullptr, 0, nullptr, 0, {});  // the fence used again, by a submit that goes out
    t.fence_done(F1);
    CHECK(t.take_done(&out) == 1);
    CHECK(out[0].off == 0);
}

TEST_CASE("gpu written: a failed submit's timeline signal is not taken for a later signal of the same value") {
    Tracker t;
    t.submit(Q1, 0, nullptr, 0, nullptr, 0, one(A, 0, 16));  // Q1 serial 1, still running
    SemOp s7{T1, 7, true};
    const Tracker::Ref r = t.submit(Q1, 0, &s7, 1, nullptr, 0, one(A, 64, 16));
    CHECK(t.cancel(r));
    t.submit(Q2, 0, &s7, 1, nullptr, 0, one(B, 0, 16));  // the application signals 7 from another queue instead
    t.timeline_reached(T1, 7);
    std::vector<Range> out;
    CHECK(t.take_done(&out) == 1);
    REQUIRE(out.size() == 1);
    CHECK(out[0].alloc == B);  // Q1's first submit is not known done
}

TEST_CASE("gpu written: a failed submit's binary wait gives the signal back") {
    Tracker t;
    SemOp sb{S1, 0, false};
    t.submit(Q1, 0, &sb, 1, nullptr, 0, one(A, 0, 16));             // writes, signals S1
    const Tracker::Ref r = t.submit(Q2, 0, nullptr, 0, &sb, 1, {});   // waits S1: fails
    t.cancel(r);
    t.submit(Q2, F2, nullptr, 0, &sb, 1, {});                         // waits S1 again, goes out
    t.fence_done(F2);
    std::vector<Range> out;
    CHECK(t.take_done(&out) == 1);
}

TEST_CASE("gpu written: a timeline value reached completes every recorded signal up to it, however many") {
    Tracker t;
    for (uint64_t i = 1; i <= 40; ++i) {
        SemOp s{T1, i, true};
        t.submit(Q1 + i, 0, &s, 1, nullptr, 0, one(A, i * 64, 16));  // one queue each
    }
    t.timeline_reached(T1, 40);
    std::vector<Range> out;
    CHECK(t.take_done(&out) == 40);
    CHECK(!t.active());
}

TEST_CASE("gpu written: a command buffer submitted twice is two entries, each merged at its own completion") {
    Tracker t;
    t.submit(Q1, F1, nullptr, 0, nullptr, 0, one(A, 0, 16));
    t.submit(Q1, F2, nullptr, 0, nullptr, 0, one(A, 0, 16));  // the same list again
    std::vector<Range> out;
    t.fence_done(F1);
    CHECK(t.take_done(&out) == 1);
    CHECK(t.pending() == 1);
    t.fence_done(F2);
    out.clear();
    CHECK(t.take_done(&out) == 1);
}

TEST_CASE("gpu written: after device A is lost nothing is handed out") {
    Tracker t;
    t.submit(Q1, F1, nullptr, 0, nullptr, 0, one(A, 0, 16));
    t.clear();
    t.fence_done(F1);
    t.device_idle();
    std::vector<Range> out;
    CHECK(t.take_done(&out) == 0);
    CHECK(!t.active());
    CHECK(t.records() == 0);
}

TEST_CASE("gpu written: an idle wait on a queue nothing was recorded for completes nothing") {
    Tracker t;
    t.submit(Q1, 0, nullptr, 0, nullptr, 0, one(A, 0, 16));
    t.queue_idle(Q2);
    std::vector<Range> out;
    CHECK(t.take_done(&out) == 0);
}

// Ruling 61 met review F3 at the merge of join-l and w10-readback (2026-11-20): vkQueueBindSparse was invisible to the tracker.
// A bind that waited for a writing submit's signal and was then waited for (its fence) completed nothing, and a binary signal a
// bind consumed stayed remembered, so a later wait on the same semaphore (signalled again by something the tracker never saw) was
// taken to depend on the writing submit.
TEST_CASE("gpu written: a sparse bind's fence completes the submits it waited for, and nothing else of its queue") {
    Tracker t;
    SemOp sb{S1, 0, false};
    t.submit(Q1, 0, nullptr, 0, nullptr, 0, one(B, 0, 16));  // Q1 serial 1: writes B, still running
    t.submit(Q2, 0, &sb, 1, nullptr, 0, one(A, 0, 16));      // Q2 writes A, signals S1
    const Tracker::Ref r = t.bind(Q1, F1, nullptr, 0, &sb, 1);  // a bind on Q1 waits S1, fence F1
    CHECK(r.q != 0);
    CHECK(r.q != Q1);
    t.fence_done(F1);
    std::vector<Range> out;
    CHECK(t.take_done(&out) == 1);  // Q2's submit (waited for), not Q1's earlier submit (binds are not ordered against it)
    REQUIRE(out.size() == 1);
    CHECK(out[0].alloc == A);
    t.queue_idle(Q1);
    out.clear();
    CHECK(t.take_done(&out) == 1);
    CHECK(out[0].alloc == B);
    CHECK(t.queues() == 2);  // the bind's own queue went
}

TEST_CASE("gpu written: a sparse bind's completion says nothing about another bind on the same queue") {
    Tracker t;
    SemOp sb{S1, 0, false};
    t.submit(Q2, 0, &sb, 1, nullptr, 0, one(A, 0, 16));  // writes, signals S1
    t.bind(Q1, 0, nullptr, 0, &sb, 1);                   // bind 1 waits S1
    t.bind(Q1, F1, nullptr, 0, nullptr, 0);              // bind 2, fence F1
    t.fence_done(F1);
    std::vector<Range> out;
    CHECK(t.take_done(&out) == 0);
    t.queue_idle(Q1);  // every bind of Q1 is done: bind 1, and so the submit it waited for
    CHECK(t.take_done(&out) == 1);
}

TEST_CASE("gpu written: a timeline value a sparse bind signals carries to what it waited for") {
    Tracker t;
    constexpr Key T2 = 0x50;  // the sparse queue's own timeline (vkd3d-proton)
    SemOp s3{T1, 3, true}, s5{T2, 5, true};
    t.submit(Q2, 0, &s3, 1, nullptr, 0, one(A, 0, 16));  // writes, signals T1 = 3
    t.bind(Q1, 0, &s5, 1, &s3, 1);                       // waits T1 = 3, signals T2 = 5
    t.timeline_reached(T2, 5);
    std::vector<Range> out;
    CHECK(t.take_done(&out) == 1);
}

TEST_CASE("gpu written: a binary signal consumed by a bind or a present is not taken for a later signal") {
    SemOp sb{S1, 0, false};
    for (int how = 0; how < 2; ++how) {
        Tracker t;
        t.submit(Q2, 0, &sb, 1, nullptr, 0, one(A, 0, 16));  // writes, signals S1
        if (how == 0) {
            t.bind(Q1, 0, nullptr, 0, &sb, 1);  // a bind consumes S1
            t.bind(Q1, 0, &sb, 1, nullptr, 0);  // another bind signals S1 again, waiting for nothing
        } else {
            t.binary_elsewhere(S1);  // a present consumed S1; an acquire signals it again
        }
        t.submit(Q1, F1, nullptr, 0, &sb, 1, {});  // waits S1 (the new signal), fence F1
        t.fence_done(F1);
        std::vector<Range> out;
        CHECK(t.take_done(&out) == 0);  // the writing submit is not known done
    }
}

TEST_CASE("gpu written: a failed sparse bind gives its binary wait back and leaves no record") {
    Tracker t;
    SemOp sb{S1, 0, false};
    t.submit(Q2, 0, &sb, 1, nullptr, 0, one(A, 0, 16));
    const Tracker::Ref r = t.bind(Q1, F1, nullptr, 0, &sb, 1);
    CHECK(!t.cancel(r));
    t.fence_done(F1);  // vkResetFences after the failed call
    std::vector<Range> out;
    CHECK(t.take_done(&out) == 0);
    CHECK(t.queues() == 1);
    t.submit(Q1, F2, nullptr, 0, &sb, 1, {});  // the signal was given back: this wait finds it
    t.fence_done(F2);
    CHECK(t.take_done(&out) == 1);
}

TEST_CASE("gpu written: nothing is recorded for a sparse bind while nothing is pending") {
    Tracker t;
    const Tracker::Ref r = t.bind(Q1, F1, nullptr, 0, nullptr, 0);
    CHECK(r.q == 0);
    CHECK(t.queues() == 0);
}
