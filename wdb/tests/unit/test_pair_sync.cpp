// Pair mode stage 3 pure logic (src/layer/pair/pair_sync.h): the semaphore records, the shadow plan (W1 / W2, owed waits, sinks, the
// signal placement of PMR-18, empty batches of Q10 a), the fence's batch, the stage-2 plan, frame attribution (PMR-7) and the
// unanchored placement (Q4). The last case is a randomised model check of the shadow plan against the driver's per-card ordering.
#include <doctest/doctest.h>

#include <algorithm>
#include <map>
#include <random>
#include <set>
#include <cstdlib>
#include <string>
#include <vector>

#include "layer/pair/pair_sync.h"

using namespace wdb::pair;

namespace {
CbIn owner_cb(uint8_t card, bool twin) {
    CbIn c;
    c.place.run = Run::Owner;
    c.place.card = card;
    c.place.twin = true;
    c.has_twin = twin;
    return c;
}
CbIn both_cb() {
    CbIn c;
    c.place.run = Run::Both;
    c.place.card = kCardBoth;
    return c;
}
SigRec rec(uint32_t q, uint64_t na, uint64_t nb, uint64_t frame = 1) {
    SigRec r;
    r.q = q;
    r.n[0] = na;
    r.n[1] = nb;
    r.frame = frame;
    return r;
}
WaitIn tl_wait(std::optional<SigRec> r, uint64_t stage = 0x1) {
    WaitIn w;
    w.timeline = true;
    w.stage = stage;
    w.rec = r;
    return w;
}
WaitIn bin_wait(std::optional<SigRec> r) {
    WaitIn w;
    w.timeline = false;
    w.stage = 0x2;
    w.rec = r;
    return w;
}
SyncOut plan(QState& qs, const std::vector<CbIn>& cbs, const std::vector<WaitIn>& w, bool sig, SyncOpts o = {}) {
    return plan_sync(qs, plan_batch(cbs, false, false), w, sig, o, 7);
}
const OWait* shadow_in(const OBatch& b, uint32_t q, uint8_t card) {
    for (const OWait& w : b.waits)
        if (w.shadow && w.q == q && w.card == card) return &w;
    return nullptr;
}
[[maybe_unused]] bool one_card_lean(const OBatch& b) { return b.kind != OKind::Empty && b.card == kCardB; }
bool app_in(const OBatch& b, uint32_t j) {
    for (const OWait& w : b.waits)
        if (!w.shadow && w.app == j) return true;
    return false;
}
}  // namespace

TEST_CASE("pair sync: the semaphore records") {
    SemBook b;
    b.timeline(1, 5, rec(0, 1, 0, 3));
    b.timeline(1, 9, rec(0, 2, 1, 4));
    b.timeline(1, 7, rec(1, 4, 4, 5));  // out of order (another queue): kept in value order
    CHECK(b.find(1, 5)->frame == 3);
    CHECK(b.find(1, 6)->q == 1);        // the smallest value >= 6 is 7
    CHECK(b.find(1, 9)->frame == 4);
    CHECK_FALSE(b.find(1, 10));         // nothing reaches 10: wait-before-signal / host signal: kept
    CHECK_FALSE(b.find(2, 1));
    CHECK_FALSE(b.reached(1, 4));       // a counter of 4 proves nothing recorded done
    CHECK(b.reached(1, 8)->q == 1);     // 8 proves 7 done
    CHECK(b.reached(1, 100)->frame == 4);
    b.binary(3, rec(2, 1, 1, 9));
    CHECK(b.peek_binary(3)->frame == 9);
    CHECK(b.take_binary(3)->q == 2);
    CHECK_FALSE(b.take_binary(3));      // consumed once
    b.forget(1);
    CHECK_FALSE(b.find(1, 1));
    for (uint64_t v = 1; v <= 200; ++v) b.timeline(4, v, rec(0, v, 0));
    CHECK_FALSE(b.find(4, 1)->n[0] == 1);  // the oldest are dropped: a wait for an old value takes a later (covering) record
    CHECK(b.find(4, 1)->n[0] == 200 - SemBook::kKeep + 1);
    CHECK(b.semaphores() == 1);  // semaphore 4 (3 was taken, 1 forgotten)
}

TEST_CASE("pair sync: a frame submit: owner + twin, the acquire kept, the signal on its own empty batch") {
    QState qs;
    // wait: the acquire (a binary the presentation engine signals: no record); cbs: one owner cb on B with a twin; signals: done
    SyncOut o = plan(qs, {owner_cb(kCardB, true)}, {bin_wait(std::nullopt)}, true);
    REQUIRE(o.b.size() == 3);
    CHECK(shape_of(o.b) == "B1~1+,tA1+,Es");
    CHECK(app_in(o.b[0], 0));             // consumed once, on the first batch
    CHECK(o.b[1].waits.empty());
    CHECK(o.b[0].shadow == 1);
    CHECK(o.b[1].shadow == 1);            // the twin covers card A's share
    CHECK(o.b[2].kind == OKind::Empty);
    CHECK(o.b[2].app_signals);
    CHECK_FALSE(o.b[0].app_signals);
    CHECK(o.rec.n[0] == 1);
    CHECK(o.rec.n[1] == 1);
    CHECK(o.n.bin_kept == 1);
    CHECK_FALSE(fence_needs_batch(o.b));  // the last batch is merged
    CHECK(qs.dirty[0] == false);
    CHECK(qs.dirty[1] == false);
}

TEST_CASE("pair sync: W1: a timeline wait becomes each card's own share; a card not reached owes it") {
    QState qs;
    qs.idx = 1;
    // the producer on queue 0: card A's share is done at L[0][A] = 3, card B's at L[0][B] = 5
    SyncOut o = plan(qs, {owner_cb(kCardA, true)}, {tl_wait(rec(0, 3, 5), 0x80)}, false);
    REQUIRE(o.b.size() == 2);
    const OWait* a = shadow_in(o.b[0], 0, kCardA);
    const OWait* b = shadow_in(o.b[1], 0, kCardB);
    REQUIRE(a);
    REQUIRE(b);
    CHECK(a->value == 3);
    CHECK(b->value == 5);
    CHECK(a->stage == 0x80);
    CHECK_FALSE(shadow_in(o.b[0], 0, kCardB));  // no card waits for the other card's share
    CHECK(o.n.sh_waits == 2);
    CHECK(o.b[0].shadow == 0);                  // no signal in this batch: no shadow signal needed yet
    CHECK(qs.dirty[0]);
    // no twin: card B is not reached; it owes the wait to its next batch on this queue
    QState q2;
    q2.idx = 1;
    SyncOut p = plan(q2, {owner_cb(kCardA, false)}, {tl_wait(rec(0, 3, 5))}, false);
    REQUIRE(p.b.size() == 1);
    CHECK(shadow_in(p.b[0], 0, kCardA)->value == 3);
    REQUIRE(q2.pending[1].size() == 1);
    CHECK(q2.pending[1][0].value == 5);
    CHECK(p.n.owed == 1);
    // the next batch on B takes it
    SyncOut r = plan(q2, {owner_cb(kCardB, false)}, {}, false);
    CHECK(shadow_in(r.b[0], 0, kCardB)->value == 5);
    CHECK(q2.pending[1].empty());
    CHECK(r.n.owed_used == 1);
    // a producer with nothing on the waiting card needs no wait there
    QState q3;
    SyncOut s = plan(q3, {owner_cb(kCardA, true)}, {tl_wait(rec(2, 0, 4))}, false);
    CHECK(s.b[0].waits.empty());
    CHECK(shadow_in(s.b[1], 2, kCardB)->value == 4);
    CHECK(s.n.sh_free == 1);
}

TEST_CASE("pair sync: W2: a binary is consumed exactly once") {
    // in a both-card batch when one is first on a card
    {
        QState qs;
        SyncOut o = plan(qs, {both_cb()}, {bin_wait(rec(0, 2, 3))}, false);
        REQUIRE(o.b.size() == 1);
        CHECK(app_in(o.b[0], 0));
        CHECK(o.n.bin_both == 1);
    }
    // owner A + twin B: consumed on the B batch; card A waits for its own share
    {
        QState qs;
        SyncOut o = plan(qs, {owner_cb(kCardA, true)}, {bin_wait(rec(0, 2, 3))}, false);
        REQUIRE(o.b.size() == 2);
        CHECK_FALSE(app_in(o.b[0], 0));
        CHECK(shadow_in(o.b[0], 0, kCardA)->value == 2);
        CHECK(app_in(o.b[1], 0));
        CHECK_FALSE(shadow_in(o.b[1], 0, kCardB));
        CHECK(o.n.bin_b == 1);
    }
    // card A alone: a card-B sink at the end consumes it
    {
        QState qs;
        SyncOut o = plan(qs, {owner_cb(kCardA, false)}, {bin_wait(rec(0, 2, 3))}, false);
        REQUIRE(o.b.size() == 2);
        CHECK(shape_of(o.b) == "A1~1,kB~1+");
        CHECK(shadow_in(o.b[0], 0, kCardA)->value == 2);
        CHECK(app_in(o.b[1], 0));
        CHECK(o.n.bin_sink == 1);
        CHECK(qs.n[1] == 1);  // the sink carries a shadow signal
    }
    // card A first (one card) then a both-card run: consumed in the both-card batch, A's first batch waits for its share
    {
        QState qs;
        SyncOut o = plan(qs, {owner_cb(kCardA, false), both_cb()}, {bin_wait(rec(0, 2, 3))}, false);
        REQUIRE(o.b.size() == 2);
        CHECK(shadow_in(o.b[0], 0, kCardA)->value == 2);
        CHECK(app_in(o.b[1], 0));
        CHECK(o.n.bin_both == 1);
    }
}

TEST_CASE("pair sync: a both-card batch keeps the application's waits; uncovered work gets sinks before the signal") {
    QState qs;
    SyncOut o = plan(qs, {both_cb()}, {tl_wait(rec(0, 2, 3))}, true);
    CHECK(shape_of(o.b) == "X1~1,kA+,kB+,Es");
    CHECK(app_in(o.b[0], 0));
    CHECK(o.n.in_both == 1);
    CHECK(o.n.sinks == 2);
    CHECK(o.rec.n[0] == 1);
    CHECK(o.rec.n[1] == 1);
    // owner + twin then a both run: the one-card batches before it get no shadow signal; the sinks cover both cards
    QState q2;
    SyncOut p = plan(q2, {owner_cb(kCardA, true), both_cb()}, {}, true);
    CHECK(shape_of(p.b) == "A1,tB1,X1,kA+,kB+,Es");
    // the last batch on each card is a one-card batch: it carries the shadow
    QState q3;
    SyncOut r = plan(q3, {both_cb(), owner_cb(kCardB, true)}, {}, true);
    CHECK(shape_of(r.b) == "X1,B1+,tA1+,Es");
}

TEST_CASE("pair sync: round 4 experiment both_percard: a both-card batch's waits become each card's own share on sinks before it") {
    SyncOpts o;
    o.both_percard = true;
    QState qs;
    // a timeline wait on a producer with work on both cards (n = {2, 3}): card A's sink waits L[0][A] >= 2, card B's L[0][B] >= 3
    SyncOut a = plan(qs, {both_cb()}, {tl_wait(rec(0, 2, 3))}, true, o);
    CHECK(shape_of(a.b) == "kA~1+,kB~1+,X1,kA+,kB+,Es");
    CHECK(a.b[2].waits.empty());
    REQUIRE(a.b[0].waits.size() == 1);
    CHECK(a.b[0].waits[0].shadow);
    CHECK(a.b[0].waits[0].card == kCardA);
    CHECK(a.b[0].waits[0].value == 2);
    CHECK(a.b[1].waits[0].card == kCardB);
    CHECK(a.b[1].waits[0].value == 3);
    CHECK(a.n.in_both == 0);
    CHECK(a.n.both_percard == 1);
    // a producer with nothing on card A: no wait for card A at all (it does not wait for card B's share)
    QState q2;
    SyncOut b = plan(q2, {both_cb()}, {tl_wait(rec(0, 0, 5))}, false, o);
    CHECK(shape_of(b.b) == "kB~1+,X1");
    // a binary: consumed by card B's sink; card A waits for its own share
    QState q3;
    SyncOut c = plan(q3, {both_cb()}, {bin_wait(rec(0, 4, 6))}, false, o);
    CHECK(shape_of(c.b) == "kA~1+,kB~1+,X1");
    CHECK(c.b[0].waits[0].shadow);
    CHECK_FALSE(c.b[1].waits[0].shadow);  // the application's binary itself, on card B
    CHECK(c.n.bin_b == 1);
    // an application batch without command buffers: its recorded wait per card on sinks, the signals after them
    QState q5;
    SyncOut e = plan(q5, {}, {tl_wait(rec(1, 2, 3))}, true, o);
    CHECK(shape_of(e.b) == "kA~1+,kB~1+,Es");
    CHECK(e.n.both_percard == 1);
    CHECK(e.n.in_both == 0);
    // ... a wait without a record stays on the empty batch (both cards)
    QState q6;
    SyncOut e2 = plan(q6, {}, {tl_wait(rec(1, 2, 0)), tl_wait(std::nullopt)}, false, o);
    CHECK(shape_of(e2.b) == "kA~1+,Ew");
    // without the knob: the application's wait on the both-card batch (stage 3's W1)
    QState q4;
    SyncOut d = plan(q4, {both_cb()}, {tl_wait(rec(0, 2, 3))}, true);
    CHECK(shape_of(d.b) == "X1~1,kA+,kB+,Es");
}

TEST_CASE("pair sync: owed waits go to the card's next one-card batch, or a sink before its first both-card batch") {
    QState qs;
    qs.owe(1, {4, 9, 0x10});
    qs.owe(1, {4, 7, 0x20});  // the same source queue: one entry, the larger value
    REQUIRE(qs.pending[1].size() == 1);
    CHECK(qs.pending[1][0].value == 9);
    CHECK(qs.pending[1][0].stage == 0x30);
    SyncOut o = plan(qs, {both_cb()}, {}, false);
    CHECK(shape_of(o.b) == "kB~1+,X1");
    CHECK(o.n.sinks_pre == 1);
    CHECK(qs.pending[1].empty());
    // a queue that signals before the card that owes runs anything there: a sink on that card
    QState q2;
    q2.owe(0, {3, 2, 0});
    SyncOut p = plan(q2, {owner_cb(kCardB, false)}, {}, true);
    CHECK(shape_of(p.b) == "B1+,kA~1+,Es");
    CHECK(p.rec.n[0] == 1);
}

TEST_CASE("pair sync: PMR-18, vkd3d's two-batch submit: batch 0's signals before batch 1, no wait before its signal") {
    QState qs;
    qs.idx = 0;
    // previous submit left the serialising binary signalled (card A's share at 4, B's at 2)
    qs.n[0] = 4;
    qs.n[1] = 2;
    // batch 0: the transition cb (barriers: owner A + twin), signals the private timeline T = 1
    SyncOut b0 = plan(qs, {owner_cb(kCardA, true)}, {}, true);
    CHECK(shape_of(b0.b) == "A1+,tB1+,Es");
    CHECK(b0.rec.n[0] == 5);
    CHECK(b0.rec.n[1] == 3);
    // batch 1: waits T = 1 (the record just made) and the serialising binary (record of the previous submit), main cbs + twin,
    // signals the submission timeline and the binary
    SyncOut b1 = plan(qs, {owner_cb(kCardA, true)}, {tl_wait(b0.rec), bin_wait(rec(0, 4, 2))}, true);
    CHECK(shape_of(b1.b) == "A1~2+,tB1~2+,Es");
    // every shadow wait waits for a value already submitted (no wait before its signal: PMR-18's deadlock)
    for (const OBatch& b : b1.b)
        for (const OWait& w : b.waits)
            if (w.shadow) CHECK(w.value <= (w.card == kCardA ? 5u : 3u));
    CHECK(shadow_in(b1.b[0], 0, kCardA)->value == 5);  // T for A (covers the binary's 4)
    CHECK(app_in(b1.b[1], 1));                          // the binary consumed on B
    CHECK(b1.b[2].app_signals);
}

TEST_CASE("pair sync: empty application batches (Q10 a): passed merged; signals after sinks for uncovered work") {
    QState qs;
    // waits only: one empty batch with them
    SyncOut o = plan(qs, {}, {tl_wait(rec(1, 2, 2)), bin_wait(std::nullopt)}, false);
    CHECK(shape_of(o.b) == "Ew");
    CHECK(o.b[0].waits.size() == 2);
    CHECK(o.n.empty_waits == 1);
    // signals only: the waits above folded into both cards' queues after the last shadow values, so sinks cover them first
    SyncOut p = plan(qs, {}, {}, true);
    CHECK(shape_of(p.b) == "kA+,kB+,Es");
    // nothing uncovered: one empty batch (vkd3d's frame-complete batch)
    SyncOut p2 = plan(qs, {}, {}, true);
    CHECK(shape_of(p2.b) == "Es");
    // a both-card run left the queue uncovered: sinks first (after the waits), then the signals
    plan(qs, {both_cb()}, {}, false);
    CHECK(qs.dirty[0]);
    SyncOut r = plan(qs, {}, {tl_wait(rec(1, 2, 2))}, true);
    CHECK(shape_of(r.b) == "Ew,kA+,kB+,Es");
    CHECK(r.rec.n[0] == qs.n[0]);
}

TEST_CASE("pair sync: the fence's batch; the negative-control knobs") {
    std::vector<OBatch> v(1);
    v[0].shadow = 3;
    CHECK(fence_needs_batch(v));
    v[0].shadow = 0;
    CHECK_FALSE(fence_needs_batch(v));
    CHECK_FALSE(fence_needs_batch({}));
    // keep_waits: the application's wait on every card's first batch (one card then waits for the other's share)
    QState qs;
    SyncOpts keep;
    keep.keep_waits = true;
    SyncOut o = plan(qs, {owner_cb(kCardA, true)}, {tl_wait(rec(0, 1, 1))}, false, keep);
    CHECK(app_in(o.b[0], 0));
    CHECK(app_in(o.b[1], 0));
    CHECK(o.n.kept == 1);
    // drop_waits: no shadow waits
    QState q2;
    SyncOpts drop;
    drop.drop_waits = true;
    SyncOut p = plan(q2, {owner_cb(kCardA, true)}, {tl_wait(rec(0, 1, 1))}, false, drop);
    CHECK(p.b[0].waits.empty());
    CHECK(p.b[1].waits.empty());
}

TEST_CASE("pair sync: DRY: every batch tagged A, twins become sinks or go, each batch keeps its shadow lane") {
    QState qs;
    // owner B + twin A, signalling: "B1+,tA1+,Es": the twin carries card A's shadow; a twin without anything is put in front
    SyncOut o = plan(qs, {owner_cb(kCardB, true)}, {}, true);
    REQUIRE(shape_of(o.b) == "B1+,tA1+,Es");
    std::vector<OBatch> v = o.b;
    v.insert(v.begin(), OBatch{});
    v[0].kind = OKind::Twin;
    v[0].card = kCardA;
    std::vector<uint32_t> app{3, 7, 7, 7};
    CHECK(dry_sync(v, &app) == 2);
    REQUIRE(v.size() == 3);  // the bare twin went; the shadow-carrying twin became a sink
    CHECK(app == std::vector<uint32_t>{7, 7, 7});
    for (const OBatch& b : v) {
        CHECK(b.tag == kCardA);
        CHECK(b.kind != OKind::Twin);
    }
    CHECK(shape_of(v) == "B1+,kA+,Es");
    // the lanes stay apart: the batch made from card B's work still signals L[q][B], the sink L[q][A] (before this fix DRY
    // overwrote `card` with A, so both signalled L[q][A], A's values went backwards and B's were never signalled: the bench hung)
    CHECK(v[0].card == kCardB);
    CHECK(v[1].card == kCardA);
    CHECK(v[0].shadow == 1);
    CHECK(v[1].shadow == 1);
}

TEST_CASE("pair sync: the lean plan (WDB_PAIR_SHADOW=0, ruling 81f): the fewest driver batches") {
    SyncCount n;
    // each call on a fresh queue state (what one batch leaves owed is G2's own test case)
    auto lean_plan = [](const std::vector<DBatch>& r, const std::vector<WaitIn>& w, bool sig, SyncCount& c, SplitWait sw = SplitWait::Other) {
        QState q;
        return wdb::pair::lean_plan(q, r, w, sig, c, sw);
    };
    // one card, no twin: ONE batch with its own waits and signals (no leading wait batch, no trailing signal batch)
    std::vector<OBatch> v = lean_plan(plan_batch({owner_cb(kCardA, false), owner_cb(kCardA, false)}, false, false), {tl_wait(std::nullopt), bin_wait(std::nullopt)}, true, n);
    CHECK(shape_of(v) == "A2~2");
    CHECK(v[0].app_signals);
    CHECK(app_in(v[0], 0));
    CHECK(app_in(v[0], 1));
    // both cards in full: one batch
    v = lean_plan(plan_batch({both_cb()}, false, false), {bin_wait(std::nullopt)}, true, n);
    CHECK(shape_of(v) == "X1~1");
    // an empty application batch: one batch
    v = lean_plan(plan_batch({}, false, false), {tl_wait(std::nullopt)}, true, n);
    CHECK(shape_of(v) == "Ews");
    CHECK(v[0].ek == EKind::AppEmpty);
    // owner + twin, timeline waits only: the waits on the first batch of EACH card, the signals on the last; two batches
    n = SyncCount{};
    v = lean_plan(plan_batch({owner_cb(kCardB, true)}, false, false), {tl_wait(std::nullopt), tl_wait(std::nullopt)}, true, n);
    CHECK(shape_of(v) == "B1~2,tA1~2");
    CHECK(v[1].app_signals);
    CHECK_FALSE(v[0].app_signals);
    CHECK(n.wait_dup == 2);
    CHECK(n.lean_w == 0);
    // ... no waits: two batches
    v = lean_plan(plan_batch({owner_cb(kCardA, true)}, false, false), {}, true, n);
    CHECK(shape_of(v) == "A1,tB1");
    // owner + twin with a binary wait (a binary is waited once; a one-card batch's waits reach only its card): card A's batch first with
    // every wait, card B's batch with the timeline waits and waitOtherCard (it waits for card A's earlier work on the queue): two batches
    n = SyncCount{};
    v = lean_plan(plan_batch({owner_cb(kCardB, true)}, false, false), {tl_wait(std::nullopt), bin_wait(std::nullopt)}, true, n);
    CHECK(shape_of(v) == "tA1~2,B1~1");
    CHECK(v[0].kind == OKind::Twin);
    CHECK(v[0].card == kCardA);
    CHECK_FALSE(v[0].wait_other);
    CHECK(v[1].wait_other);
    CHECK(app_in(v[1], 0));
    CHECK_FALSE(app_in(v[1], 1));  // the binary is consumed once, on card A
    CHECK(v[1].app_signals);
    CHECK(n.wait_other == 1);
    CHECK(n.lean_w == 0);
    // owner A: already in that order
    v = lean_plan(plan_batch({owner_cb(kCardA, true)}, false, false), {bin_wait(std::nullopt)}, true, n);
    CHECK(shape_of(v) == "A1~1,tB1");
    CHECK(v[1].wait_other);
    // card B's batch followed by a both-card batch: card A's first batch is not directly after it: the extra batch
    n = SyncCount{};
    v = lean_plan(plan_batch({owner_cb(kCardB, false), both_cb()}, false, false), {bin_wait(std::nullopt)}, true, n);
    CHECK(shape_of(v) == "Ew,B1,X1");
    CHECK(n.lean_w == 1);
    // WDB_PAIR_SPLIT_WAIT=batch: the waits on a leading empty batch, which acts on both cards (one more driver batch)
    n = SyncCount{};
    v = lean_plan(plan_batch({owner_cb(kCardB, true)}, false, false), {tl_wait(std::nullopt), bin_wait(std::nullopt)}, true, n, SplitWait::Batch);
    CHECK(shape_of(v) == "Ew,B1,tA1");
    CHECK(v[0].ek == EKind::Wait);
    CHECK(v[0].waits.size() == 2);
    CHECK(v.back().app_signals);
    CHECK(n.lean_w == 1);
    // a split whose first batch runs on both cards carries the waits (both cards hold them): no extra batch
    v = lean_plan(plan_batch({both_cb(), owner_cb(kCardB, true)}, false, false), {bin_wait(std::nullopt)}, true, n);
    CHECK(shape_of(v) == "X1~1,B1,tA1");
    // nothing the shadow plan adds: no shadow signal, no sink, no owed wait (a split reaches both cards)
    std::vector<CbIn> cbs{owner_cb(kCardB, true), both_cb(), owner_cb(kCardB, true)};
    v = lean_plan(plan_batch(cbs, false, false), {tl_wait(std::nullopt)}, true, n);
    CHECK(shape_of(v) == "B1~1,tA1~1,X1,B1,tA1");
    for (const OBatch& b : v) {
        CHECK(b.shadow == 0);
        CHECK(b.kind != OKind::Sink);
        for (const OWait& w : b.waits) {
            CHECK_FALSE(w.shadow);
            CHECK(w.sem == 0);
        }
    }
    // every application command buffer in exactly one driver batch
    std::vector<int> seen(cbs.size(), 0);
    for (const OBatch& b : v)
        if (b.kind == OKind::App)
            for (uint32_t k = b.first; k < b.first + b.count; ++k) ++seen[k];
    CHECK(seen == std::vector<int>{1, 1, 1});
}

TEST_CASE("pair sync: M1R-8 (probe P2): a kept timeline wait is carried to the card the batch does not reach") {
    QState qs;
    qs.idx = 0;
    WaitIn w = tl_wait(std::nullopt);  // a host signal or a semaphore without a record: kept
    w.sem = 0x77;
    w.value = 5;
    SyncOut o = plan(qs, {owner_cb(kCardA, false)}, {w}, false);
    CHECK(shape_of(o.b) == "A1~1");
    CHECK(o.n.kept_unreached == 1);
    CHECK(o.n.owed_app == 1);
    REQUIRE(qs.pending[1].size() == 1);
    CHECK(qs.pending[1][0].sem == 0x77);
    CHECK(qs.pending[1][0].value == 5);
    CHECK(qs.pending[0].empty());
    // the next batch on card B (same queue) waits for the application's semaphore itself
    o = plan(qs, {owner_cb(kCardB, false)}, {}, false);
    CHECK(shape_of(o.b) == "B1~1");
    REQUIRE(o.b[0].waits.size() == 1);
    CHECK(o.b[0].waits[0].sem == 0x77);
    CHECK(o.b[0].waits[0].value == 5);
    CHECK_FALSE(o.b[0].waits[0].shadow);
    CHECK(qs.pending[1].empty());
    // the mirror direction, and a signal before the other card's next batch: a sink on that card carries it
    QState q2;
    q2.idx = 1;
    w.value = 9;
    o = plan(q2, {owner_cb(kCardB, false)}, {w}, true);
    CHECK(shape_of(o.b) == "B1~1+,kA~1+,Es");
    CHECK(o.b[1].waits[0].sem == 0x77);
    // a larger value covers a smaller one (one entry per semaphore)
    QState q3;
    q3.idx = 2;
    w.value = 3;
    plan(q3, {owner_cb(kCardA, false)}, {w}, false);
    w.value = 4;
    plan(q3, {owner_cb(kCardA, false)}, {w}, false);
    REQUIRE(q3.pending[1].size() == 1);
    CHECK(q3.pending[1][0].value == 4);
}

TEST_CASE("pair sync: M1R-9 (probe P3): a host signal is recorded as no GPU work") {
    SemBook b;
    // the GPU signal of 6 is recorded (its producer ran on both cards); the host signals 5 (vkSignalSemaphore)
    b.timeline(1, 6, rec(0, 3, 4, 2));
    SigRec h;
    h.q = kHostQ;
    b.timeline(1, 5, h);
    std::optional<SigRec> r = b.find(1, 5);
    REQUIRE(r);
    CHECK(r->q == kHostQ);  // not the producer of 6: no over-wait, no deadlock if 6's producer waits on the waiter
    CHECK(r->n[0] == 0);
    CHECK(r->n[1] == 0);
    // a wait for 5 then needs nothing from either card
    QState qs;
    qs.idx = 3;
    SyncOut o = plan(qs, {owner_cb(kCardB, true)}, {tl_wait(r)}, false);
    CHECK(o.n.sh_waits == 0);
    CHECK(o.n.sh_free == 2);
    for (const OBatch& x : o.b) CHECK(x.waits.empty());
    // a wait for 6 is still the GPU producer's
    CHECK(b.find(1, 6)->q == 0);
}

TEST_CASE("pair sync: DRY=2: the rewrite stays active, each rewritten wait waits for both lanes' values (all work on card A)") {
    SyncOpts o;
    o.both_lanes = true;
    QState q0, q1;
    q0.idx = 0;
    q1.idx = 1;
    SyncOut p = plan_sync(q0, plan_batch({owner_cb(kCardA, true)}, false, false), {}, true, o, 1);  // A1+, tB1+, Es
    CHECK(p.rec.n[0] == 1);
    CHECK(p.rec.n[1] == 1);
    SyncOut c = plan_sync(q1, plan_batch({owner_cb(kCardB, false)}, false, false), {tl_wait(p.rec)}, false, o, 2);
    REQUIRE(c.b.size() == 1);
    CHECK(shadow_in(c.b[0], 0, kCardA));
    CHECK(shadow_in(c.b[0], 0, kCardB));
    CHECK(c.n.sh_waits == 2);
    // owed (card A not reached): both lanes owed
    CHECK(q1.pending[0].size() == 2);
    dry_sync(c.b);
    CHECK(c.b[0].tag == kCardA);
    CHECK(c.b[0].card == kCardB);  // the lane it signals stays B's
}

TEST_CASE("pair sync: frame attribution (PMR-7, ruling 75)") {
    std::vector<Edge> e;
    AttrIn in;
    in.q = 1;
    in.counter = 0;
    CHECK(attribute(in).rule == Rule::Loading);
    in.counter = 10;
    in.presenter = true;
    CHECK(attribute(in).rule == Rule::Presenter);
    CHECK(attribute(in).frame == 10);
    in.presenter = false;
    // no edge: unanchored, the counter
    Attr a = attribute(in);
    CHECK(a.rule == Rule::Unanchored);
    CHECK(a.unanchored);
    CHECK(a.frame == 10);
    // an edge on the submitting queue itself does not anchor (vkd3d's serialising binary)
    e.push_back({1, 10, Rule::GpuWait});
    in.edges = e.data();
    in.nedges = e.size();
    a = attribute(in);
    CHECK(a.unanchored);
    CHECK(a.same_q == 1);
    // a GPU wait on another queue's signal: anchored; frame = max(producer, counter) = the counter
    e.push_back({0, 9, Rule::GpuWait});
    e.push_back({2, 8, Rule::CounterRead});
    in.edges = e.data();
    in.nedges = e.size();
    a = attribute(in);
    CHECK(a.rule == Rule::GpuWait);
    CHECK_FALSE(a.unanchored);
    CHECK(a.frame == 10);
    CHECK_FALSE(a.ahead);
    // processor edges only: the strongest kind names the rule
    std::vector<Edge> c{{0, 10, Rule::Idle}, {2, 10, Rule::CounterRead}};
    in.edges = c.data();
    in.nedges = c.size();
    CHECK(attribute(in).rule == Rule::CounterRead);
    // a producer ahead of the counter (never with the present count as the clock) is taken and counted
    std::vector<Edge> f{{0, 12, Rule::CpuWait}};
    in.edges = f.data();
    in.nedges = f.size();
    a = attribute(in);
    CHECK(a.frame == 12);
    CHECK(a.ahead);
    // the thread's edges: one per (queue, kind), the newest frame
    ThreadEdges te;
    te.add({0, 3, Rule::CpuWait});
    te.add({0, 5, Rule::CpuWait});
    te.add({0, 4, Rule::CounterRead});
    CHECK(te.v.size() == 2);
    CHECK(te.v[0].frame == 5);
    te.clear();
    CHECK(te.v.empty());
}

TEST_CASE("pair sync: unanchored work runs on both cards unless it is single-card (Q4)") {
    PlaceIn in;
    in.phase = Phase::Frame;
    in.owner = kCardB;
    in.unanchored = true;
    in.flags = kPcRender | kPcXfer;
    Place p = place_cb(in);
    CHECK(p.run == Run::Both);
    CHECK((both_why(in, p) & kWhyUnanchored) != 0);
    in.flags = kPcRender | kPcQuery;  // a side effect: one card
    p = place_cb(in);
    CHECK(p.run == Run::Owner);
    CHECK(p.card == kCardB);
    in.flags = kPcTs;  // timestamps without buffer writes: one card
    CHECK(place_cb(in).run == Run::Owner);
    in.unanchored = false;
    in.flags = kPcRender;
    CHECK(place_cb(in).run == Run::Owner);
}

// ---- the model check ------------------------------------------------------------------------------------------------------------
// A simulator of the pair driver's ordering (INTERFACE.md 2.2, 5) with vector clocks: one lane per (queue, card); a one-card batch
// runs on its lane, a both-card batch on both, an empty batch folds its waits into both lanes and runs nothing; a this-card signal
// carries the lane's clock, a merged one the join of the queue's two lanes. Random application batches on three queues (owner /
// twin / both runs, timeline and binary waits on earlier signals, signals) go through plan_sync, and the simulator checks:
//   lost_wait   every batch running on (q, c) has observed card c's share of every application wait made so far on q (in submission
//               order: Vulkan orders a wait before all later work of the queue), transitively
//   cross_wait  no one-card batch on card X waits on an application semaphore, except a binary consumed on card B (W2)
//   early       no shadow wait waits for a value not yet submitted on that shadow (PMR-18's deadlock)
//   placement   the application's signals only on the last batch made from that application batch, an empty (merged) one
namespace {
using Clock = std::vector<uint64_t>;
void join(Clock& a, const Clock& b) {
    if (a.size() < b.size()) a.resize(b.size(), 0);
    for (size_t i = 0; i < b.size(); ++i) a[i] = std::max(a[i], b[i]);
}
bool covers_card(const Clock& have, const Clock& need, int card) {  // have >= need on every lane of `card`
    for (size_t i = static_cast<size_t>(card); i < need.size(); i += 2)
        if ((i < have.size() ? have[i] : 0) < need[i]) return false;
    return true;
}
struct Sim {
    static constexpr int kQ = 3;
    std::vector<Clock> lane = std::vector<Clock>(2 * kQ, Clock(2 * kQ, 0));
    std::map<std::pair<int, uint64_t>, Clock> shadow_sig;  // (lane, value) -> clock
    uint64_t shadow_top[2 * kQ] = {};
    int lost = 0, cross = 0, early = 0, placement = 0, order = 0;
};
}  // namespace

TEST_CASE("pair sync: model check: no wait lost, no cross-card wait, no wait before its signal (random submits on three queues)") {
    std::mt19937 rng(20261123);
    int runs = 0, checked_waits = 0, sinks = 0, owed = 0;
    // seq 300-349: DRY=1's plan (every batch on card A: the application's waits kept); 350-399: DRY=2 (the rewrite active, both lanes'
    // values waited, every batch on A); 400-499: the lean plan (WDB_PAIR_SHADOW=0): cross-card waits are its nature; since G2 it carries
    // a wait to a card a batch does not reach (owed timeline waits, waitOtherCard, or a leading empty batch), so every batch on a queue
    // is checked against every wait stated earlier on that queue, as for the shadow plan
    // seq 500-549: the negative control, the lean plan without the owed waits (WDB_TEST_PAIR_NO_OWED, round 1b): it must lose waits
    int lean_later = 0, owed_seen = 0, wait_other_seen = 0, ctrl_lost = 0;
    // seq 550-899 (round 3): the spec-4 forms (forms4) on the shadow plan (550-849, as 0-299) and on DRY=2 (850-899, as 350-399): tagged
    // empty batches (D7) for the sinks, per-signal scopes; the same checks, plus: no sink and no this-card batch scope left, shadow values
    // signalled in increasing order per lane
    int f4_sinks_before = 0, f4_d7 = 0, f4_jobs_before = 0, f4_jobs_after = 0, f4_batches_before = 0, f4_batches_after = 0;
    // seq 900-1299 (round 4): the experiment WDB_PAIR_EXP_BOTHWAIT_PERCARD (both_percard) on the shadow plan (as 0-199), without (900-1099)
    // and with (1100-1299) the spec-4 forms: the same checks (no wait lost on either card, no cross-card wait, none early)
    int percard = 0;
    for (int seq = 0; seq < 1300; ++seq) {
        const bool pc = seq >= 900;
        const bool f4 = pc ? seq >= 1100 : seq >= 550;
        const int sq = pc ? (seq - 900) % 200 : f4 ? (seq < 850 ? seq - 550 : seq - 500) : seq;  // the plan the sequence runs (forms on top)
        const bool dry = sq >= 300 && sq < 400;
        const bool lean = sq >= 400;
        const bool ctrl = sq >= 500;
        SyncOpts opts;
        opts.keep_waits = sq >= 300 && sq < 350;
        opts.both_lanes = sq >= 350 && sq < 400;
        opts.both_percard = pc;
        Sim sim;
        QState qs[Sim::kQ];
        for (int q = 0; q < Sim::kQ; ++q) qs[q].idx = static_cast<uint32_t>(q);
        SemBook book;
        // application semaphores: 0..3 timelines, 4..7 binaries
        uint64_t tl_value[4] = {};
        std::map<std::pair<int, uint64_t>, Clock> tl_clock;  // (sem, value) -> the merged signal's clock
        bool bin_pending[4] = {};
        Clock bin_clock[4];
        Clock oblig[Sim::kQ][2];  // what card c's later work on q must have observed (application waits so far on q)
        for (int step = 0; step < 60; ++step) {
            const int q = static_cast<int>(rng() % Sim::kQ);
            // the command buffers
            std::vector<CbIn> cbs;
            const int ncb = static_cast<int>(rng() % 4);  // 0: an empty batch
            for (int i = 0; i < ncb; ++i) {
                const int k = static_cast<int>(rng() % 5);
                if (k == 0) cbs.push_back(both_cb());
                else cbs.push_back(owner_cb(k & 1 ? kCardA : kCardB, k >= 3));
            }
            // the waits: on recorded timeline values, on pending binaries, or kept (no record)
            std::vector<WaitIn> waits;
            std::vector<Clock> wclock;  // the application's view: what the wait waits for (empty: unknown)
            std::vector<int> wbin;      // binary semaphore index or -1
            const int nw = static_cast<int>(rng() % 3);
            for (int j = 0; j < nw; ++j) {
                const int k = static_cast<int>(rng() % 3);
                if (k == 0) {
                    const int s = static_cast<int>(rng() % 4);
                    if (!tl_value[s]) continue;
                    const uint64_t v = 1 + rng() % tl_value[s];
                    std::optional<SigRec> r = book.find(static_cast<uint64_t>(s), v);
                    REQUIRE(r);
                    WaitIn w = tl_wait(r);
                    if (!opts.keep_waits) w.sem = static_cast<uint64_t>(s + 1);  // (as below) the application's semaphore (lean: owed as itself)
                    w.value = v;
                    waits.push_back(w);
                    wclock.push_back(tl_clock.lower_bound({s, v})->second);
                    wbin.push_back(-1);
                } else if (k == 1) {
                    int s = -1;
                    for (int t = 0; t < 4; ++t)
                        if (bin_pending[t]) s = t;
                    if (s < 0) continue;
                    waits.push_back(bin_wait(book.take_binary(static_cast<uint64_t>(4 + s))));
                    wclock.push_back(bin_clock[s]);
                    wbin.push_back(s);
                    bin_pending[s] = false;
                } else {
                    WaitIn w = tl_wait(std::nullopt);  // a host signal: nothing to check
                    // (not in seq 300-349, the keep_waits plan run through dry_sync, which is never sent: with M1R-8's owed host waits it
                    // loses a wait at seq 346 also on the round-1b code; not investigated, see M1-NOTES round 1c)
                    if (!opts.keep_waits) w.sem = 1000;
                    w.value = 1;
                    waits.push_back(w);
                    wclock.push_back({});
                    wbin.push_back(-1);
                }
            }
            const bool sig = rng() % 3 != 0;
            SyncOut o;
            if (lean) o.b = lean_plan(qs[q], plan_batch(cbs, false, false), waits, sig, o.n, seq % 2 ? SplitWait::Batch : SplitWait::Other, ctrl);
            else o = plan_sync(qs[q], plan_batch(cbs, false, false), waits, sig, opts, 1);
            if (dry) dry_sync(o.b);
            if (f4) {
                f4_batches_before += static_cast<int>(o.b.size());
                for (const OBatch& b : o.b) {
                    f4_sinks_before += b.kind == OKind::Sink;
                    f4_jobs_before += b.kind != OKind::Empty;
                }
                const F4Count fc = forms4(o.b);
                f4_d7 += static_cast<int>(fc.sinks_d7);
                f4_batches_after += static_cast<int>(o.b.size());
                for (const OBatch& b : o.b) {
                    REQUIRE(b.kind != OKind::Sink);  // the shadow plan's sinks never carry waitOtherCard: every one is gone
                    REQUIRE_FALSE(b.this_card());    // the batch scope stays merged (the fence)
                    f4_jobs_after += b.kind != OKind::Empty;
                }
            }
            runs += 1;
            percard += static_cast<int>(o.n.both_percard);
            sinks += o.n.sinks;
            owed += o.n.owed;
            // the application's semantics: card c's work on q from now on must follow card c's share of these waits
            for (const Clock& w : wclock)
                for (int c = 0; c < 2; ++c) join(oblig[q][c], w);
            // simulate the driver batches
            for (size_t bi = 0; bi < o.b.size(); ++bi) {
                const OBatch& b = o.b[bi];
                if (b.app_signals && bi + 1 != o.b.size()) ++sim.placement;
                // lean: on the last batch, whatever it is; spec-4 forms: on the last batch too, with merged per-signal scope
                if (b.app_signals && b.kind != OKind::Empty && !lean && !f4) ++sim.placement;
                std::vector<int> lanes;
                const uint8_t run_on = b.tag ? b.tag : b.card;  // where the driver runs it (DRY: A); b.card names the shadow lane
                // an empty batch acts on both cards, unless tagged with the D7 flag (spec 4): then on its tag's card only
                if ((b.kind == OKind::Empty && !b.d7) || run_on == kCardBoth) lanes = {2 * q, 2 * q + 1};
                else lanes = {2 * q + cidx(run_on)};
                const bool one_card = !dry && (b.kind != OKind::Empty || b.d7) && run_on != kCardBoth;
                if (b.wait_other && b.kind != OKind::Empty) {  // waitOtherCard: card X waits for the other card's earlier work on the queue
                    const Clock la = sim.lane[2 * q], lb = sim.lane[2 * q + 1];
                    for (int l : lanes) join(sim.lane[l], (l & 1) ? la : lb);
                    if (lean) ++wait_other_seen;
                }
                for (const OWait& w : b.waits) {
                    Clock wc;
                    if (w.shadow) {
                        const int sl = 2 * static_cast<int>(w.q) + cidx(w.card);
                        if (w.value > sim.shadow_top[sl]) {
                            ++sim.early;
                            continue;
                        }
                        wc = sim.shadow_sig.lower_bound({sl, w.value})->second;
                    } else if (w.sem && w.sem < 1000) {  // lean (G2): an owed wait on the application's timeline itself
                        auto it = tl_clock.lower_bound({static_cast<int>(w.sem - 1), w.value});
                        REQUIRE(it != tl_clock.end());
                        wc = it->second;
                        ++owed_seen;
                    } else if (w.sem) {
                        continue;  // an owed wait on a host-signalled semaphore: nothing to check
                    } else {
                        wc = wclock[w.app];
                        if (one_card && !lean && !wc.empty() && !(wbin[w.app] >= 0 && b.card == kCardB)) ++sim.cross;
                    }
                    for (int l : lanes) join(sim.lane[l], wc);
                }
                const bool work = b.kind != OKind::Empty;
                for (int l : lanes) {
                    if (work) {
                        const int c = l & 1;
                        // the application's work (a sink holds none: a sink before a both-card batch need not follow that batch's waits)
                        if (lean && !ctrl && b.kind != OKind::Sink && !covers_card(sim.lane[l], oblig[q][c], c)) ++lean_later;
                        if (b.kind != OKind::Sink && !covers_card(sim.lane[l], oblig[q][c], c)) {
                            if (!sim.lost && getenv("PAIR_SYNC_DEBUG")) {
                                std::string d;
                                for (const Clock* x : {&sim.lane[l], &oblig[q][c]}) {
                                    d += "[";
                                    for (uint64_t y : *x) d += std::to_string(y) + " ";
                                    d += "]";
                                }
                                MESSAGE("lost seq=" << seq << " step=" << step << " q=" << q << " lane=" << l << " batch=" << bi << " shape=" << shape_of(o.b)
                                                    << " waits=" << waits.size() << " " << d);
                            }
                            ++sim.lost;
                        }
                        ++checked_waits;
                        sim.lane[l][static_cast<size_t>(l)] += 1;
                    }
                }
                if (b.shadow) {  // a this-card signal: the clock of the lane it ran on, under the name of its shadow lane
                    const int sl = 2 * q + cidx(b.card);
                    if (b.shadow <= sim.shadow_top[sl]) ++sim.order;
                    sim.shadow_sig[{sl, b.shadow}] = sim.lane[static_cast<size_t>(lanes[0])];
                    sim.shadow_top[sl] = b.shadow;
                }
                for (int c = 0; c < 2; ++c) {  // spec 4: a scoped signal of lane c: the clock of the card its scope names (DRY: A)
                    if (!b.sig4[c]) continue;
                    const int sl = 2 * q + c;
                    if (b.sig4[c] <= sim.shadow_top[sl]) ++sim.order;
                    const uint32_t sc = sig4_scope(c, dry);
                    sim.shadow_sig[{sl, b.sig4[c]}] = sim.lane[static_cast<size_t>(2 * q + (sc == 3u ? 1 : 0))];
                    sim.shadow_top[sl] = b.sig4[c];
                }
                if (b.app_signals) {
                    Clock m = sim.lane[2 * q];
                    join(m, sim.lane[2 * q + 1]);
                    // the application's signals: one timeline and maybe a binary
                    const int s = static_cast<int>(rng() % 4);
                    tl_value[s] += 1 + rng() % 2;
                    book.timeline(static_cast<uint64_t>(s), tl_value[s], o.rec);
                    tl_clock[{s, tl_value[s]}] = m;
                    const int t = static_cast<int>(rng() % 4);
                    if (!bin_pending[t] && rng() % 2) {
                        book.binary(static_cast<uint64_t>(4 + t), o.rec);
                        bin_clock[t] = m;
                        bin_pending[t] = true;
                    }
                }
            }
        }
        if (ctrl) {
            ctrl_lost += sim.lost;
            sim.lost = 0;
        }
        REQUIRE(sim.lost == 0);
        REQUIRE(sim.cross == 0);
        REQUIRE(sim.early == 0);
        REQUIRE(sim.placement == 0);
        REQUIRE(sim.order == 0);
    }
    CHECK(runs == 1300 * 60);
    CHECK(percard > 1000);  // round 4: the experiment's per-card waits were exercised
    MESSAGE("both_percard (round 4 experiment): waits made per card " << percard);
    // the spec-4 forms: every sink gone (merged, or a tagged empty batch: no kernel job), fewer batches
    MESSAGE("spec-4 forms: driver batches " << f4_batches_before << " -> " << f4_batches_after << ", batches with command buffers (kernel jobs) "
            << f4_jobs_before << " -> " << f4_jobs_after << ", sinks " << f4_sinks_before << " (" << f4_d7 << " kept as tagged empty batches)");
    CHECK(f4_sinks_before > 100);
    CHECK(f4_jobs_after == f4_jobs_before - f4_sinks_before);
    CHECK(f4_batches_after < f4_batches_before);
    CHECK(f4_d7 > 10);
    CHECK(ctrl_lost > 10);  // the control: round 1b's lean plan loses waits stated earlier on the queue (G2)
    MESSAGE("negative control (no owed waits): sequences with a lost wait " << ctrl_lost);
    // G2: with the owed waits no lean batch misses a wait stated earlier on its queue (before G2: 456; the driver's implicit B-after-A
    // wait is not modelled, so nothing here leans on it)
    CHECK(lean_later == 0);
    CHECK(owed_seen > 100);
    CHECK(wait_other_seen > 100);
    MESSAGE("lean plan: owed timeline waits applied " << owed_seen << ", waitOtherCard batches " << wait_other_seen);
    CHECK(checked_waits > 10000);
    CHECK(sinks > 100);   // the sinks and the owed waits were exercised
    CHECK(owed > 100);
}

TEST_CASE("pair sync: model check, negative controls: keep_waits shows cross-card waits, drop_waits loses waits") {
    for (int mode = 0; mode < 2; ++mode) {
        SyncOpts o;
        (mode ? o.drop_waits : o.keep_waits) = true;
        QState q0, q1;
        q0.idx = 0;
        q1.idx = 1;
        // producer on queue 0: A's frame (owner A + twin B), signals
        SyncOut p = plan_sync(q0, plan_batch({owner_cb(kCardA, true)}, false, false), {}, true, o, 1);
        // consumer on queue 1, card B's frame, waits the producer
        SyncOut c = plan_sync(q1, plan_batch({owner_cb(kCardB, false)}, false, false), {tl_wait(p.rec)}, false, o, 2);
        if (mode == 0) {
            CHECK(app_in(c.b[0], 0));  // card B waits on the merged application signal: it waits for card A's share
        } else {
            CHECK(c.b[0].waits.empty());  // the wait is gone
        }
    }
}

TEST_CASE("pair sync: G2: with shadow off, a card a batch does not reach owes its waits to its later work on the queue") {
    // the gate's scenario: frame k (owner B), graphics queue: G1 waits T>=5 with only card-B command buffers; frame k+1 (owner A): G2 has
    // no wait and reads what T's producer uploaded: card A's G2 must wait for T>=5 (the application's own semaphore and value)
    SyncCount n;
    QState q;
    q.idx = 0;
    WaitIn t = tl_wait(std::nullopt);
    t.sem = 0x55;
    t.value = 5;
    std::vector<OBatch> v = lean_plan(q, plan_batch({owner_cb(kCardB, false)}, false, false), {t}, true, n);
    CHECK(shape_of(v) == "B1~1");
    CHECK(n.kept_unreached == 1);
    CHECK(n.lean_owed == 1);
    REQUIRE(q.pending[0].size() == 1);
    CHECK(q.pending[0][0].sem == 0x55);
    CHECK(q.pending[0][0].value == 5);
    CHECK(q.pending[1].empty());
    // frame k+1: owner A + twin on B, no wait of its own: card A's batch carries T>=5; card B owes nothing
    v = lean_plan(q, plan_batch({owner_cb(kCardA, true)}, false, false), {}, true, n);
    CHECK(shape_of(v) == "A1~1,tB1");
    REQUIRE(v[0].waits.size() == 1);
    CHECK(v[0].waits[0].sem == 0x55);
    CHECK(v[0].waits[0].value == 5);
    CHECK_FALSE(v[0].waits[0].shadow);
    CHECK(v[1].waits.empty());
    CHECK(n.lean_owed_used == 1);
    CHECK(q.pending[0].empty());
    // used once: the next card-A batch carries nothing
    v = lean_plan(q, plan_batch({owner_cb(kCardA, false)}, false, false), {}, false, n);
    CHECK(shape_of(v) == "A1");
    // a larger value covers a smaller one; two semaphores stay two entries
    WaitIn t2 = t;
    t2.value = 7;
    WaitIn u = t;
    u.sem = 0x66;
    lean_plan(q, plan_batch({owner_cb(kCardB, false)}, false, false), {t}, false, n);
    lean_plan(q, plan_batch({owner_cb(kCardB, false)}, false, false), {t2, u}, false, n);
    REQUIRE(q.pending[0].size() == 2);
    CHECK(q.pending[0][0].value == 7);
    // an empty application batch reaches both cards' queues but runs no work: the owed waits wait for a batch with command buffers
    v = lean_plan(q, plan_batch({}, false, false), {}, true, n);
    CHECK(shape_of(v) == "Es");
    CHECK(q.pending[0].size() == 2);
    // the owed waits go on card A's first batch even when it is a both-card batch (a timeline may be waited on both cards)
    v = lean_plan(q, plan_batch({both_cb()}, false, false), {}, false, n);
    CHECK(shape_of(v) == "X1~2");
    // the idle clears what is owed
    lean_plan(q, plan_batch({owner_cb(kCardB, false)}, false, false), {t}, false, n);
    CHECK(q.pending[0].size() == 1);
    q.clear_owed();
    CHECK(q.pending[0].empty());
    CHECK_FALSE(q.owe_other[1]);
}

TEST_CASE("pair sync: G2: a binary wait on a one-card batch: card A consumes it and card B waits for card A; card B's: a leading empty batch") {
    SyncCount n;
    // card A only, a binary wait: A carries every wait; card B owes waitOtherCard at its next batch with command buffers
    QState q;
    std::vector<OBatch> v = lean_plan(q, plan_batch({owner_cb(kCardA, false)}, false, false), {bin_wait(std::nullopt)}, true, n);
    CHECK(shape_of(v) == "A1~1");
    CHECK_FALSE(v[0].wait_other);
    CHECK(q.owe_other[1]);
    CHECK_FALSE(q.owe_other[0]);
    CHECK(n.owe_other == 1);
    // card B's next batch: B-only -> the flag on it
    v = lean_plan(q, plan_batch({owner_cb(kCardB, false)}, false, false), {}, false, n);
    CHECK(shape_of(v) == "B1");
    CHECK(v[0].wait_other);
    CHECK_FALSE(q.owe_other[1]);
    CHECK(n.owe_other_used == 1);
    // card B's next batch is a twin after card A's batch: the flag on the twin batch
    lean_plan(q, plan_batch({owner_cb(kCardA, false)}, false, false), {bin_wait(std::nullopt)}, false, n);
    v = lean_plan(q, plan_batch({owner_cb(kCardA, true)}, false, false), {}, false, n);
    CHECK(shape_of(v) == "A1,tB1");
    CHECK(v[1].wait_other);
    CHECK_FALSE(v[0].wait_other);
    // card B's next batch runs on both cards: a card-B sink with the flag right before it (card A must not wait for card B)
    lean_plan(q, plan_batch({owner_cb(kCardA, false)}, false, false), {bin_wait(std::nullopt)}, false, n);
    v = lean_plan(q, plan_batch({both_cb(), owner_cb(kCardA, true)}, false, false), {}, true, n);
    CHECK(shape_of(v) == "kB,X1,A1,tB1");
    CHECK(v[0].kind == OKind::Sink);
    CHECK(v[0].card == kCardB);
    CHECK(v[0].wait_other);
    CHECK_FALSE(v[1].wait_other);
    CHECK(v.back().app_signals);
    CHECK(n.owe_other_sink == 1);
    // card B only, a binary wait: the waits on a leading empty batch (both cards' queues, consumed once); nothing owed
    QState r;
    SyncCount m;
    WaitIn t = tl_wait(std::nullopt);
    t.sem = 0x9;
    t.value = 2;
    v = lean_plan(r, plan_batch({owner_cb(kCardB, false)}, false, false), {bin_wait(std::nullopt), t}, true, m);
    CHECK(shape_of(v) == "Ew,B1");
    CHECK(v[0].ek == EKind::Wait);
    CHECK(v[0].waits.size() == 2);
    CHECK(v[1].waits.empty());
    CHECK(v[1].app_signals);
    CHECK(m.lean_w == 1);
    CHECK(m.lean_w_one == 1);
    CHECK(r.pending[0].empty());
    CHECK(r.pending[1].empty());
    CHECK_FALSE(r.owe_other[0]);
    CHECK_FALSE(r.owe_other[1]);
    // SplitWait::Batch: a card-A-only batch with a binary takes the leading empty batch too (no waitOtherCard anywhere)
    QState w;
    v = lean_plan(w, plan_batch({owner_cb(kCardA, false)}, false, false), {bin_wait(std::nullopt)}, false, m, SplitWait::Batch);
    CHECK(shape_of(v) == "Ew,A1");
    CHECK_FALSE(w.owe_other[1]);
    // G4: a binary on a semaphore never seen created is counted where it made a wait batch / waitOtherCard
    QState z;
    SyncCount k;
    WaitIn ub = bin_wait(std::nullopt);
    ub.unseen = true;
    lean_plan(z, plan_batch({owner_cb(kCardA, false)}, false, false), {ub}, false, k);
    CHECK(k.wait_other_unseen == 1);
    lean_plan(z, plan_batch({owner_cb(kCardB, true)}, false, false), {ub}, false, k);
    CHECK(k.wait_other_unseen == 2);
}

TEST_CASE("pair sync: G2 probes P2 / P3 (M1-REVIEW) under the lean plan") {
    SyncCount n;
    // P2: a kept timeline wait (no record: a host signal) on a card-A batch; the next batch on card B waits for it (and the mirror)
    for (uint8_t card : {kCardA, kCardB}) {
        QState q;
        WaitIn w = tl_wait(std::nullopt);
        w.sem = 0x77;
        w.value = 5;
        std::vector<OBatch> v = lean_plan(q, plan_batch({owner_cb(card, false)}, false, false), {w}, false, n);
        REQUIRE(v.size() == 1);
        const int other = card == kCardA ? 1 : 0;
        REQUIRE(q.pending[other].size() == 1);
        v = lean_plan(q, plan_batch({owner_cb(other_card(card), false)}, false, false), {}, false, n);
        REQUIRE(v.size() == 1);
        REQUIRE(v[0].waits.size() == 1);
        CHECK(v[0].waits[0].sem == 0x77);
        CHECK(v[0].waits[0].value == 5);
    }
    // P3: a host signal of 5, a GPU signal of 6 recorded: the lean plan never rewrites, the owed wait is the application's own value 5
    // (no over-wait on 6's producer, so no deadlock if that producer waits on the waiter)
    QState q;
    WaitIn w = tl_wait(rec(1, 3, 4));  // (the record of 6, as find(5) would return it)
    w.sem = 0x88;
    w.value = 5;
    lean_plan(q, plan_batch({owner_cb(kCardB, false)}, false, false), {w}, false, n);
    REQUIRE(q.pending[0].size() == 1);
    CHECK(q.pending[0][0].value == 5);
    CHECK(q.pending[0][0].sem == 0x88);
    CHECK(q.pending[0][0].lane == -1);
}

TEST_CASE("pair sync: G2 negative control: without the owed waits (round 1b's lean plan) the model check loses waits stated earlier") {
    // the gate's scenario on two queues: copy queue uploads and signals T (merged); graphics: a card-B-only batch waits T, then a card-A
    // batch with no wait: with no_owed card A's batch has not observed T
    QState q;
    SyncCount n;
    WaitIn t = tl_wait(std::nullopt);
    t.sem = 0x55;
    t.value = 5;
    lean_plan(q, plan_batch({owner_cb(kCardB, false)}, false, false), {t}, true, n, SplitWait::Other, true);
    CHECK(q.pending[0].empty());
    std::vector<OBatch> v = lean_plan(q, plan_batch({owner_cb(kCardA, true)}, false, false), {}, true, n, SplitWait::Other, true);
    CHECK(shape_of(v) == "A1,tB1");
    CHECK(v[0].waits.empty());
    // a binary on card B's batch: no leading empty batch, the binary waited on card B only
    v = lean_plan(q, plan_batch({owner_cb(kCardB, false)}, false, false), {bin_wait(std::nullopt)}, true, n, SplitWait::Other, true);
    CHECK(shape_of(v) == "B1~1");
    CHECK_FALSE(q.owe_other[0]);
}

TEST_CASE("pair sync: spec-4 forms (round 3): which batches go and which stay") {
    auto f4 = [](std::vector<OBatch> v) {
        forms4(v);
        return v;
    };
    // a frame submit: the shadow signals ride on their batches with a card scope, the application's signals join the last batch
    QState qs;
    SyncOut o = plan(qs, {owner_cb(kCardB, true)}, {bin_wait(std::nullopt)}, true);
    REQUIRE(shape_of(o.b) == "B1~1+,tA1+,Es");
    std::vector<OBatch> v = f4(o.b);
    CHECK(shape_of(v) == "B1~1^b,tA1^as");
    CHECK(v[0].sig4[1] == 1);
    CHECK(v[1].sig4[0] == 1);
    CHECK(v[1].app_signals);
    CHECK_FALSE(fence_needs_batch(v));  // no this-card batch scope: the fence rides on the last batch
    // a both-card batch: its two tail sinks and the signal batch become two scoped signals and the application's, on that batch
    QState q2;
    o = plan(q2, {both_cb()}, {tl_wait(rec(0, 2, 3))}, true);
    REQUIRE(shape_of(o.b) == "X1~1,kA+,kB+,Es");
    v = f4(o.b);
    CHECK(shape_of(v) == "X1~1^a^bs");
    CHECK(v[0].sig4[0] == 1);
    CHECK(v[0].sig4[1] == 1);
    // owed waits before a both-card batch: the sink becomes an empty batch tagged with its card (D7), its waits stay on it
    QState q3;
    q3.owe(1, {4, 9, 0x10});
    o = plan(q3, {both_cb()}, {}, false);
    REQUIRE(shape_of(o.b) == "kB~1+,X1");
    F4Count n;
    v = o.b;
    n = forms4(v);
    CHECK(shape_of(v) == "Ebw^b,X1");
    CHECK(v[0].kind == OKind::Empty);
    CHECK(v[0].d7);
    CHECK(v[0].card == kCardB);
    CHECK(v[0].waits.size() == 1);
    CHECK(n.sinks_d7 == 1);
    CHECK(n.sinks_gone == 0);
    // a card the batch does not reach owes a wait and must cover its work before the signal: a tagged empty batch with the wait, then
    // the application's signals on it (merged)
    QState q4;
    q4.owe(0, {3, 2, 0});
    o = plan(q4, {owner_cb(kCardB, false)}, {}, true);
    REQUIRE(shape_of(o.b) == "B1+,kA~1+,Es");
    v = f4(o.b);
    CHECK(shape_of(v) == "B1^b,Eaws^a");
    // an empty application batch with signals: the sinks' signals and the application's on one empty batch
    QState q5;
    plan(q5, {both_cb()}, {}, false);
    o = plan(q5, {}, {tl_wait(rec(1, 2, 2))}, true);
    REQUIRE(shape_of(o.b) == "Ew,kA+,kB+,Es");
    v = o.b;
    n = forms4(v);
    CHECK(shape_of(v) == "Ews^a^b");
    CHECK_FALSE(v[0].d7);  // the application's own waits act on both cards (untagged)
    CHECK(n.sinks_gone == 2);
    CHECK(n.empties_gone == 1);
    QState q6;
    plan(q6, {both_cb()}, {}, false);
    o = plan(q6, {}, {}, true);
    REQUIRE(shape_of(o.b) == "kA+,kB+,Es");
    v = f4(o.b);
    CHECK(shape_of(v) == "Eas^a^b");  // the first sink stays (nothing before it in this application batch), tagged A, no waits
    // a binary card B consumes in a sink: a tagged empty batch on B carries it
    QState q7;
    o = plan(q7, {owner_cb(kCardA, false)}, {bin_wait(rec(2, 1, 1))}, false);
    REQUIRE(shape_of(o.b) == "A1~1,kB~1+");
    v = f4(o.b);
    CHECK(shape_of(v) == "A1~1,Ebw^b");
    CHECK(v[1].d7);
    // across application batches of one call nothing merges: each application batch's signals stay on its own last batch
    QState q8;
    SyncOut a = plan(q8, {owner_cb(kCardA, true)}, {}, true);
    SyncOut b = plan(q8, {}, {}, true);
    std::vector<OBatch> call = a.b;
    std::vector<uint32_t> app(a.b.size(), 0);
    for (const OBatch& x : b.b) {
        call.push_back(x);
        app.push_back(1);
    }
    REQUIRE(shape_of(call) == "A1+,tB1+,Es,Es");
    forms4(call, &app);
    CHECK(shape_of(call) == "A1^a,tB1^bs,Es");
    CHECK(app == std::vector<uint32_t>{0, 0, 1});
    // the lean plan's waitOtherCard sink is kept (the driver ignores the flag on an empty batch)
    std::vector<OBatch> lean(2);
    lean[0].kind = OKind::Sink;
    lean[0].card = kCardB;
    lean[0].wait_other = true;
    lean[1].kind = OKind::App;
    lean[1].card = kCardBoth;
    lean[1].count = 1;
    v = f4(lean);
    CHECK(v[0].kind == OKind::Sink);
    CHECK(v[0].wait_other);
    // DRY=2: twins became sinks on A (dry_sync); the forms make them tagged empty batches on A or merge them; every scope is card A's
    QState q9;
    o = plan(q9, {owner_cb(kCardB, true)}, {}, true);
    v = o.b;
    dry_sync(v);
    REQUIRE(shape_of(v) == "B1+,kA+,Es");
    forms4(v);
    CHECK(shape_of(v) == "B1^a^bs");
    CHECK(v[0].tag == kCardA);
    CHECK(sig4_scope(1, true) == 2u);   // dry: the lane-B signal's scope is card A (all work there)
    CHECK(sig4_scope(1, false) == 3u);  // real: card B
    CHECK(sig4_scope(0, false) == 2u);
}

// ---- PM-2 (REVIEW9 4.3): the explicit B-after-A wait for shared-memory data on one queue (WDB_PAIR_XWAIT=1) ---------------------------
TEST_CASE("pair: PM-2: after card A writes shared memory, card B's next batch on the queue waits for card A explicitly") {
    auto app = [](uint8_t card, uint32_t first, uint32_t count) {
        OBatch b;
        b.kind = OKind::App;
        b.card = card;
        b.first = first;
        b.count = count;
        return b;
    };
    QState qs;
    XwaitCount n;
    // frame 1 on A: its list writes a readback (shared); frame 2 on B: waitOtherCard on its first batch
    std::vector<OBatch> v1{app(kCardA, 0, 1)};
    xwait_apply(qs, v1, [](const OBatch&) { return true; }, n);
    CHECK(qs.xw_a);
    CHECK(n.marks == 1);
    std::vector<OBatch> v2{app(kCardB, 0, 2), app(kCardB, 2, 1)};
    xwait_apply(qs, v2, [](const OBatch&) { return false; }, n);
    CHECK(v2[0].wait_other);
    CHECK_FALSE(v2[1].wait_other);  // once: the flag waits for everything card A submitted before
    CHECK_FALSE(qs.xw_a);
    CHECK(n.flags == 1);
    // nothing shared on A: no wait added
    std::vector<OBatch> v3{app(kCardA, 0, 1), app(kCardB, 1, 1)};
    xwait_apply(qs, v3, [](const OBatch&) { return false; }, n);
    CHECK_FALSE(v3[1].wait_other);
    // a both-card batch after a shared write on A: a card-B sink with the flag goes right before it (the flag on the both-card batch would
    // also make card A wait for card B)
    std::vector<OBatch> v4{app(kCardA, 0, 1), app(kCardBoth, 1, 1)};
    xwait_apply(qs, v4, [](const OBatch& b) { return b.card == kCardA; }, n);
    REQUIRE(v4.size() == 3);
    CHECK(v4[1].kind == OKind::Sink);
    CHECK(v4[1].card == kCardB);
    CHECK(v4[1].wait_other);
    CHECK_FALSE(v4[2].wait_other);
    CHECK(n.sinks == 1);
    // a both-card batch that writes shared memory marks too (its card-A part), so the next card-B batch waits
    std::vector<OBatch> v5{app(kCardB, 0, 1)};
    CHECK_FALSE(qs.xw_a);
    std::vector<OBatch> v6{app(kCardBoth, 0, 1)};
    xwait_apply(qs, v6, [](const OBatch&) { return true; }, n);
    CHECK(qs.xw_a);
    xwait_apply(qs, v5, [](const OBatch&) { return false; }, n);
    CHECK(v5[0].wait_other);
    // a card-B batch already flagged by the lean plan: counted, nothing added
    std::vector<OBatch> v7{app(kCardA, 0, 1)};
    xwait_apply(qs, v7, [](const OBatch&) { return true; }, n);
    std::vector<OBatch> v8{app(kCardB, 0, 1)};
    v8[0].wait_other = true;
    xwait_apply(qs, v8, [](const OBatch&) { return false; }, n);
    CHECK(n.had == 1);
    // empty batches and sinks are not work: the flag waits for the next batch with command buffers; the queue's idle clears it
    std::vector<OBatch> v9{app(kCardA, 0, 1)};
    xwait_apply(qs, v9, [](const OBatch&) { return true; }, n);
    OBatch e;
    e.kind = OKind::Empty;
    std::vector<OBatch> v10{e};
    xwait_apply(qs, v10, [](const OBatch&) { return false; }, n);
    CHECK(qs.xw_a);
    qs.clear_owed();
    CHECK_FALSE(qs.xw_a);
}

// ---- round 8 (M8-XWAIT.md): the orders across queues (rows 2, 5-8 on other queues) and the inherited marks ----------------------------
TEST_CASE("pair: round 8 row 2: a card-B wait rewritten to card B's own share also waits card A's share when it wrote shared memory") {
    SyncOpts o;
    o.xwait = true;
    // the producer on queue 0 wrote shared memory on card A, covered by L[0][A] = 2 (its share ends at 3); card B's share ends at 5
    SigRec r = rec(0, 3, 5);
    r.xa = 2;
    QState qs;
    qs.idx = 1;
    SyncOut s = plan(qs, {owner_cb(kCardB, true)}, {tl_wait(r, 0x40)}, false, o);
    REQUIRE(s.b.size() == 2);
    CHECK(shadow_in(s.b[0], 0, kCardB)->value == 5);
    REQUIRE(shadow_in(s.b[0], 0, kCardA));
    CHECK(shadow_in(s.b[0], 0, kCardA)->value == 2);   // card B also waits for card A's shared write
    CHECK(shadow_in(s.b[0], 0, kCardA)->stage == 0x40);
    CHECK(shadow_in(s.b[1], 0, kCardA)->value == 3);   // card A: its own share only, as before
    CHECK_FALSE(shadow_in(s.b[1], 0, kCardB));
    CHECK(s.n.xw_xq == 1);
    // the same value again: card B on this queue waits for it already (dedup); a later one is waited
    SyncOut s2 = plan(qs, {owner_cb(kCardB, false)}, {tl_wait(r)}, false, o);
    CHECK_FALSE(shadow_in(s2.b[0], 0, kCardA));
    CHECK(s2.n.xw_xq_dedup == 1);
    r.xa = 3;
    SyncOut s3 = plan(qs, {owner_cb(kCardB, false)}, {tl_wait(r)}, false, o);
    CHECK(shadow_in(s3.b[0], 0, kCardA)->value == 3);
    // knob off: nothing added (the round-7 plan)
    QState q0;
    q0.idx = 1;
    SyncOut s4 = plan(q0, {owner_cb(kCardB, false)}, {tl_wait(r)}, false);
    CHECK_FALSE(shadow_in(s4.b[0], 0, kCardA));
    // a producer that had nothing on card B (sh_free) still gets the card-A wait
    SigRec ra = rec(0, 4, 0);
    ra.xa = 4;
    QState q1;
    q1.idx = 1;
    SyncOut s5 = plan(q1, {owner_cb(kCardB, false)}, {tl_wait(ra)}, false, o);
    REQUIRE(s5.b[0].waits.size() == 1);
    CHECK(shadow_in(s5.b[0], 0, kCardA)->value == 4);
    // card B not reached: it owes the card-A wait too, taken by its next batch
    QState q2;
    q2.idx = 1;
    SyncOut s6 = plan(q2, {owner_cb(kCardA, false)}, {tl_wait(r)}, false, o);
    CHECK(s6.b.size() == 1);
    bool owed_a = false;
    for (const PendWait& p : q2.pending[1]) owed_a = owed_a || (p.lane == 0 && p.value == 3);
    CHECK(owed_a);
    SyncOut s7 = plan(q2, {owner_cb(kCardB, false)}, {}, false, o);
    CHECK(shadow_in(s7.b[0], 0, kCardA)->value == 3);
    // the same queue: row 1's waitOtherCard covers it (no lane wait)
    QState q3;
    q3.idx = 0;
    SyncOut s8 = plan(q3, {owner_cb(kCardB, false)}, {tl_wait(r)}, false, o);
    CHECK_FALSE(shadow_in(s8.b[0], 0, kCardA));
    // a both-card batch keeps the merged application wait (it covers card A); the per-card experiment puts it on card B's sink
    QState q4;
    q4.idx = 1;
    SyncOpts op = o;
    op.both_percard = true;
    SyncOut s9 = plan(q4, {both_cb()}, {tl_wait(r)}, false, op);
    REQUIRE(s9.b[0].kind == OKind::Sink);
    bool sink_a = false;
    for (const OBatch& b : s9.b)
        if (b.kind == OKind::Sink && b.card == kCardB && shadow_in(b, 0, kCardA)) sink_a = true;
    CHECK(sink_a);
}

TEST_CASE("pair: round 8: xwait_plan: xa values, inherited marks, the lean epoch") {
    auto pred_none = [](const OBatch&) { return false; };
    auto pred_a = [](const OBatch& b) { return b.card != kCardB; };
    SyncOpts o;
    o.xwait = true;
    // shadow plan, queue 0: card A's list writes shared memory and signals: xa = the shadow value covering it
    QState q0;
    q0.idx = 0;
    XwaitCount n;
    SyncOut s = plan(q0, {owner_cb(kCardA, true)}, {}, true, o);
    const uint64_t xa = xwait_plan(q0, s.b, {}, true, pred_a, n);
    CHECK(xa == q0.n[0]);
    CHECK(xa > 0);
    REQUIRE(s.b.size() >= 2);
    CHECK(s.b[1].kind == OKind::Twin);
    CHECK(s.b[1].wait_other);  // row 1: the twin on card B (same queue) waits for card A's list
    // queue 1: card A waits for that signal (rewritten to its own share): the first card-A batch inherits the mark; queue 1's next signal
    // carries an xa of its own
    QState q1;
    q1.idx = 1;
    SigRec r = s.rec;
    r.xa = xa;
    std::vector<WaitIn> w{tl_wait(r)};
    SyncOut t = plan(q1, {owner_cb(kCardA, false)}, w, true, o);
    const uint64_t xa1 = xwait_plan(q1, t.b, w, true, pred_none, n);
    CHECK(n.inherit == 1);
    CHECK(xa1 == q1.n[0]);
    CHECK(q1.xw_a);
    // ... once per producer value (the next wait on the same record inherits nothing new)
    SyncOut t2 = plan(q1, {owner_cb(kCardA, false)}, w, false, o);
    xwait_plan(q1, t2.b, w, true, pred_none, n);
    CHECK(n.inherit == 1);
    // card A not reached: owed, inherited by its next batch
    QState q2;
    q2.idx = 2;
    SyncOut u = plan(q2, {owner_cb(kCardB, false)}, w, false, o);
    xwait_plan(q2, u.b, w, true, pred_none, n);
    CHECK(q2.xa_owed);
    SyncOut u2 = plan(q2, {owner_cb(kCardA, false)}, {}, true, o);
    CHECK(xwait_plan(q2, u2.b, {}, true, pred_none, n) == q2.n[0]);
    CHECK_FALSE(q2.xa_owed);
    // a card-A batch without shared writes or inherited ones: xa stays what it was (0)
    QState q3;
    SyncOut v = plan(q3, {owner_cb(kCardA, true)}, {}, true, o);
    CHECK(xwait_plan(q3, v.b, {}, true, pred_none, n) == 0);
    // the lean plan: an epoch per application batch with a mark
    QState q4;
    SyncCount lc;
    std::vector<OBatch> l1 = lean_plan(q4, plan_batch({owner_cb(kCardA, false)}, false, false), {}, true, lc);
    CHECK(xwait_plan(q4, l1, {}, false, pred_a, n) == 1);
    std::vector<OBatch> l2 = lean_plan(q4, plan_batch({owner_cb(kCardB, false)}, false, false), {}, true, lc);
    CHECK(xwait_plan(q4, l2, {}, false, pred_a, n) == 1);
    CHECK(l2[0].wait_other);  // row 1
    std::vector<OBatch> l3 = lean_plan(q4, plan_batch({owner_cb(kCardA, false)}, false, false), {}, true, lc);
    CHECK(xwait_plan(q4, l3, {}, false, pred_a, n) == 2);
}

// The model check of round 8: shared memory written and read by the application's command buffers, the driver WITHOUT its implicit
// B-after-A wait (RADV_PAIR_XSYNC; nothing here ever modelled it). The application's intent: an access is ordered after every shared write
// that came before it on its queue (submission order + barriers) or before a signal it waited for (transitively), as on one GPU. Checked:
// every access on card B has observed card A's execution of every such write. Card A after card B is not checked (never relied on, row 11).
// Knob off: the shadow plan, the lean plan and the forms must FAIL (the control); knob on: none may.
TEST_CASE("pair: round 8 model check: with WDB_PAIR_XWAIT no card-B access misses a card-A shared write it is ordered after") {
    for (int xw = 0; xw < 2; ++xw) {
        std::mt19937 rng(20261124);
        int hazards = 0, checked = 0, xq = 0, inherit = 0, flagged = 0;
        for (int seq = 0; seq < 600; ++seq) {
            const bool lean = seq >= 300 && seq < 450;
            const bool f4 = seq >= 450;
            SyncOpts opts;
            opts.both_percard = seq % 2 == 1;
            opts.xwait = xw == 1;
            constexpr int kQ = 3;
            std::vector<Clock> lane(2 * kQ, Clock(2 * kQ, 0));
            std::map<std::pair<int, uint64_t>, Clock> shadow_sig;
            QState qs[kQ];
            for (int q = 0; q < kQ; ++q) qs[q].idx = static_cast<uint32_t>(q);
            SemBook book;
            uint64_t tl_value[4] = {};
            std::map<std::pair<int, uint64_t>, Clock> tl_clock;
            std::map<std::pair<int, uint64_t>, std::set<int>> tl_set;  // the application's view: the shared writes a signal follows
            bool bin_pending[2] = {};
            Clock bin_clock[2];
            std::set<int> bin_set[2];
            std::set<int> app_set[kQ];                       // the writes later work on q is ordered after
            std::map<int, std::vector<std::pair<int, uint64_t>>> exec;  // write id -> (lane, counter) where it ran
            int next_id = 0;
            for (int step = 0; step < 50; ++step) {
                const int q = static_cast<int>(rng() % kQ);
                std::vector<CbIn> cbs;
                std::vector<int> wid;   // write id or -1
                std::vector<bool> rd;
                const int ncb = static_cast<int>(rng() % 4);
                for (int i = 0; i < ncb; ++i) {
                    const int k = static_cast<int>(rng() % 5);
                    if (k == 0) cbs.push_back(both_cb());
                    else cbs.push_back(owner_cb(k & 1 ? kCardA : kCardB, k >= 3));
                    wid.push_back(rng() % 3 == 0 ? next_id++ : -1);
                    rd.push_back(rng() % 2 == 0);
                }
                std::vector<WaitIn> waits;
                std::vector<Clock> wclock;
                std::vector<std::set<int>> wsets;
                const int nw = static_cast<int>(rng() % 3);
                for (int j = 0; j < nw; ++j) {
                    if (rng() % 3) {
                        const int s = static_cast<int>(rng() % 4);
                        if (!tl_value[s]) continue;
                        const uint64_t v = 1 + rng() % tl_value[s];
                        WaitIn w = tl_wait(book.find(static_cast<uint64_t>(s), v));
                        w.sem = static_cast<uint64_t>(s + 1);
                        w.value = v;
                        waits.push_back(w);
                        wclock.push_back(tl_clock.lower_bound({s, v})->second);
                        wsets.push_back(tl_set.lower_bound({s, v})->second);
                    } else {
                        const int s = static_cast<int>(rng() % 2);
                        if (!bin_pending[s]) continue;
                        waits.push_back(bin_wait(book.take_binary(static_cast<uint64_t>(4 + s))));
                        wclock.push_back(bin_clock[s]);
                        wsets.push_back(bin_set[s]);
                        bin_pending[s] = false;
                    }
                }
                // the application's view of this batch: what each command buffer is ordered after
                std::set<int> before = app_set[q];
                for (const std::set<int>& x : wsets) before.insert(x.begin(), x.end());
                std::vector<std::set<int>> intent(cbs.size());
                for (size_t i = 0; i < cbs.size(); ++i) {
                    intent[i] = before;
                    if (wid[i] >= 0) before.insert(wid[i]);
                }
                app_set[q] = before;
                const bool sig = rng() % 3 != 0;
                SyncOut o;
                if (lean) o.b = lean_plan(qs[q], plan_batch(cbs, false, false), waits, sig, o.n);
                else o = plan_sync(qs[q], plan_batch(cbs, false, false), waits, sig, opts, 1);
                o.rec.q = static_cast<uint32_t>(q);
                xq += static_cast<int>(o.n.xw_xq);
                if (xw) {
                    XwaitCount xc;
                    o.rec.xa = xwait_plan(qs[q], o.b, waits, !lean, [&](const OBatch& b) {
                        for (uint32_t j = b.first; j < b.first + b.count; ++j)
                            if (wid[j] >= 0) return true;
                        return false;
                    }, xc);
                    inherit += static_cast<int>(xc.inherit);
                    flagged += static_cast<int>(xc.flags + xc.sinks);
                }
                if (f4) forms4(o.b);
                for (size_t bi = 0; bi < o.b.size(); ++bi) {
                    const OBatch& b = o.b[bi];
                    std::vector<int> lanes;
                    if ((b.kind == OKind::Empty && !b.d7) || b.card == kCardBoth) lanes = {2 * q, 2 * q + 1};
                    else lanes = {2 * q + cidx(b.card)};
                    if (b.wait_other && b.kind != OKind::Empty) {
                        const Clock la = lane[2 * q], lb = lane[2 * q + 1];
                        for (int l : lanes) join(lane[l], (l & 1) ? la : lb);
                    }
                    for (const OWait& w : b.waits) {
                        Clock wc;
                        if (w.shadow) {
                            auto it = shadow_sig.lower_bound({2 * static_cast<int>(w.q) + cidx(w.card), w.value});
                            REQUIRE(it != shadow_sig.end());
                            wc = it->second;
                        } else if (w.sem) {
                            wc = tl_clock.lower_bound({static_cast<int>(w.sem - 1), w.value})->second;
                        } else {
                            wc = wclock[w.app];
                        }
                        for (int l : lanes) join(lane[l], wc);
                    }
                    if (b.kind == OKind::App || b.kind == OKind::Twin) {
                        for (int l : lanes) lane[l][static_cast<size_t>(l)] += 1;
                        for (int l : lanes) {
                            if (!(l & 1)) continue;  // card B's accesses
                            for (uint32_t j = b.first; j < b.first + b.count; ++j) {
                                const bool access = b.kind == OKind::Twin ? rd[j] : (rd[j] || wid[j] >= 0);
                                if (!access) continue;
                                for (int id : intent[j])
                                    for (const auto& [el, ev] : exec[id]) {
                                        if (el & 1) continue;  // card A's executions only
                                        ++checked;
                                        if (lane[l][static_cast<size_t>(el)] < ev) ++hazards;
                                    }
                            }
                        }
                        if (b.kind == OKind::App)
                            for (uint32_t j = b.first; j < b.first + b.count; ++j)
                                if (wid[j] >= 0)
                                    for (int l : lanes) exec[wid[j]].push_back({l, lane[l][static_cast<size_t>(l)]});
                    }
                    if (b.shadow) shadow_sig[{2 * q + cidx(b.card), b.shadow}] = lane[static_cast<size_t>(lanes[0])];
                    for (int c = 0; c < 2; ++c)
                        if (b.sig4[c]) shadow_sig[{2 * q + c, b.sig4[c]}] = lane[static_cast<size_t>(2 * q + c)];
                    if (b.app_signals) {
                        Clock m = lane[2 * q];
                        join(m, lane[2 * q + 1]);
                        const int s = static_cast<int>(rng() % 4);
                        tl_value[s] += 1;
                        book.timeline(static_cast<uint64_t>(s), tl_value[s], o.rec);
                        tl_clock[{s, tl_value[s]}] = m;
                        tl_set[{s, tl_value[s]}] = app_set[q];
                        const int t = static_cast<int>(rng() % 2);
                        if (!bin_pending[t] && rng() % 2) {
                            book.binary(static_cast<uint64_t>(4 + t), o.rec);
                            bin_clock[t] = m;
                            bin_set[t] = app_set[q];
                            bin_pending[t] = true;
                        }
                    }
                }
            }
        }
        MESSAGE("round 8 model check, WDB_PAIR_XWAIT=" << xw << ": card-B accesses checked against card-A writes " << checked << ", missed "
                << hazards << "; row-2 waits " << xq << ", inherited marks " << inherit << ", waitOtherCard " << flagged);
        CHECK(checked > 10000);
        if (xw) {
            CHECK(hazards == 0);
            CHECK(xq > 100);
            CHECK(inherit > 50);
        } else {
            CHECK(hazards > 100);  // the control: without the knob card B misses card A's writes once the implicit wait is gone
        }
    }
}

// ---- P4-DIAG G: the pieces of a ghost-routed card-B batch (ghost_pieces; review of P4: untested before) -------------------------------
namespace {
// a card-B application batch of n command buffers [10, 10 + n), with `nw` application waits, an optional shadow signal and application signals
OBatch gp_batch(uint32_t n, uint32_t nw, uint64_t shadow, bool app_sig) {
    OBatch b;
    b.kind = OKind::App;
    b.card = kCardB;
    b.first = 10;
    b.count = n;
    for (uint32_t i = 0; i < nw; ++i) {
        OWait w;
        w.app = i;
        b.waits.push_back(w);
    }
    b.shadow = shadow;
    b.app_signals = app_sig;
    return b;
}
// "A<first>+<count>" a piece of command buffers, "S" a sink; w = waits, s = shadow, a = application signals; a trailing "k" marks stub entries
std::string gp_shape(const std::vector<OBatch>& v) {
    std::string s;
    for (const OBatch& b : v) {
        if (!s.empty()) s += ",";
        s += b.kind == OKind::Sink ? "S" : "A" + std::to_string(b.first) + "+" + std::to_string(b.count);
        if (!b.waits.empty()) s += "w" + std::to_string(b.waits.size());
        if (b.shadow) s += "s";
        if (b.app_signals) s += "a";
        for (char c : b.stub)
            if (c) {
                s += "k";
                break;
            }
    }
    return s;
}
std::vector<OBatch> gp(const OBatch& b, std::vector<char> keep) {
    std::vector<OBatch> out;
    ghost_pieces(b, keep, out);
    return out;
}
}  // namespace

TEST_CASE("ghost pieces: all dropped (00): nothing, or one sink carrying every wait and signal") {
    CHECK(gp(gp_batch(2, 0, 0, false), {0, 0}).empty());
    CHECK(gp_shape(gp(gp_batch(2, 2, 0, false), {0, 0})) == "Sw2");
    CHECK(gp_shape(gp(gp_batch(2, 0, 5, true), {0, 0})) == "Ssa");
    CHECK(gp_shape(gp(gp_batch(2, 1, 5, true), {0, 0})) == "Sw1sa");
}

TEST_CASE("ghost pieces: all kept (11): one piece, waits first, signals last") {
    CHECK(gp_shape(gp(gp_batch(2, 0, 0, false), {1, 1})) == "A10+2");
    CHECK(gp_shape(gp(gp_batch(2, 2, 0, false), {1, 1})) == "A10+2w2");
    CHECK(gp_shape(gp(gp_batch(2, 0, 7, true), {1, 1})) == "A10+2sa");
    CHECK(gp_shape(gp(gp_batch(2, 1, 7, true), {1, 1})) == "A10+2w1sa");
}

TEST_CASE("ghost pieces: kept, dropped, kept (101): two pieces; waits on the first, signals on the last") {
    CHECK(gp_shape(gp(gp_batch(3, 0, 0, false), {1, 0, 1})) == "A10+1,A12+1");
    CHECK(gp_shape(gp(gp_batch(3, 2, 0, false), {1, 0, 1})) == "A10+1w2,A12+1");
    CHECK(gp_shape(gp(gp_batch(3, 0, 9, true), {1, 0, 1})) == "A10+1,A12+1sa");
    CHECK(gp_shape(gp(gp_batch(3, 1, 9, true), {1, 0, 1})) == "A10+1w1,A12+1sa");
}

TEST_CASE("ghost pieces: dropped, kept, dropped (010): waits on a sink before, signals on a sink after") {
    CHECK(gp_shape(gp(gp_batch(3, 0, 0, false), {0, 1, 0})) == "A11+1");
    CHECK(gp_shape(gp(gp_batch(3, 2, 0, false), {0, 1, 0})) == "Sw2,A11+1");
    CHECK(gp_shape(gp(gp_batch(3, 0, 9, true), {0, 1, 0})) == "A11+1,Ssa");
    CHECK(gp_shape(gp(gp_batch(3, 1, 9, true), {0, 1, 0})) == "Sw1,A11+1,Ssa");
}

TEST_CASE("ghost pieces: the signals' lane is the batch's card; stubs make pieces with a stub marker; a stub run merges with kept neighbours") {
    const std::vector<OBatch> v = gp(gp_batch(3, 0, 4, false), {0, 1, 0});
    REQUIRE(v.size() == 2);
    CHECK(v[1].kind == OKind::Sink);
    CHECK(v[1].card == kCardB);  // the sink signals L[q][B]: the lane of the batch it stands for
    CHECK(v[1].shadow == 4);
    // 2 = a replay stub: kept as a piece, marked per command buffer
    const std::vector<OBatch> w = gp(gp_batch(3, 0, 0, false), {2, 1, 0});
    REQUIRE(w.size() == 1);
    CHECK(w[0].first == 10);
    CHECK(w[0].count == 2);
    CHECK(w[0].stub == std::vector<char>{1, 0});
    // no stub in the run: no marker vector
    CHECK(gp(gp_batch(3, 0, 0, false), {1, 1, 0})[0].stub.empty());
    // a stub piece is a kept piece for the waits / signals rules
    CHECK(gp_shape(gp(gp_batch(2, 1, 3, true), {2, 2})) == "A10+2w1sak");
}

TEST_CASE("ghost pieces: every wait and signal exactly once, in order, whatever the pattern") {
    for (uint32_t pat = 0; pat < 64; ++pat) {
        std::vector<char> keep(6);
        for (uint32_t j = 0; j < 6; ++j) keep[j] = (pat >> j) & 1;
        for (uint32_t w = 0; w < 3; w += 2)
            for (int sig = 0; sig < 4; ++sig) {
                const OBatch b = gp_batch(6, w, (sig & 1) ? 8 : 0, (sig & 2) != 0);
                const std::vector<OBatch> v = gp(b, keep);
                size_t nw = 0, ns = 0, na = 0;
                uint32_t next = 0, last_end = 0;
                bool first = true;
                for (const OBatch& p : v) {
                    nw += p.waits.size();
                    ns += p.shadow ? 1 : 0;
                    na += p.app_signals ? 1 : 0;
                    for (const OWait& x : p.waits) CHECK(x.app == next++);  // the application's waits in order
                    if (p.kind == OKind::App) {
                        CHECK((first || p.first >= last_end));  // pieces in recording order
                        last_end = p.first + p.count;
                        first = false;
                        for (uint32_t j = p.first; j < p.first + p.count; ++j) CHECK(keep[j - 10]);
                    }
                }
                CHECK(nw == w);
                CHECK(ns == ((sig & 1) ? 1u : 0u));
                CHECK(na == ((sig & 2) ? 1u : 0u));
                size_t kept = 0;
                for (char c : keep) kept += c;
                size_t covered = 0;
                for (const OBatch& p : v)
                    if (p.kind == OKind::App) covered += p.count;
                CHECK(covered == kept);  // no kept command buffer lost, no dropped one sent
                // a wait never comes after a piece, a signal never before one
                bool seen_piece = false, signal_before = false, wait_after = false;
                for (const OBatch& p : v) {
                    if (p.kind == OKind::App) seen_piece = true;
                    if (!p.waits.empty() && seen_piece && p.kind == OKind::Sink) wait_after = true;
                    if ((p.shadow || p.app_signals) && !seen_piece && kept) signal_before = true;
                }
                CHECK_FALSE(wait_after);
                CHECK_FALSE(signal_before);
            }
    }
}
