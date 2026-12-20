// Ruling 66: each card keeps its own history (afr_own_history.h), and the audit's own_history class (afr_dep_audit.h).
#include <doctest/doctest.h>

#include <algorithm>
#include <string>
#include <vector>

#include "layer/mirror/afr_dep_audit.h"
#include "layer/mirror/afr_own_history.h"

using namespace wdb::mirror::afr::dsync::own;
namespace dep = wdb::mirror::afr::dep;

TEST_CASE("own history: the knob") {
    Knob k = Knob::Own;
    CHECK(parse_knob("", &k));
    CHECK(k == Knob::Sync);
    CHECK(parse_knob("own", &k));
    CHECK(k == Knob::Own);
    CHECK(parse_knob("sync", &k));
    CHECK(k == Knob::Sync);
    CHECK(!parse_knob("both", &k));
    CHECK(!parse_knob(nullptr, &k) == false);  // null is unset: sync
    CHECK(std::string(to_string(Knob::Own)) == "own");
    // ruling 68.10: own_pairs is a third value; own keeps its meaning (no pairs)
    CHECK(parse_knob("own_pairs", &k));
    CHECK(k == Knob::OwnPairs);
    CHECK(std::string(to_string(Knob::OwnPairs)) == "own_pairs");
    CHECK(!parse_knob("own_pair", &k));
    CHECK(!parse_knob("pairs", &k));
    CHECK(inplace_on(Knob::Own));
    CHECK(inplace_on(Knob::OwnPairs));
    CHECK(!inplace_on(Knob::Sync));
    CHECK(pairs_on(Knob::OwnPairs));
    CHECK(!pairs_on(Knob::Own));
    CHECK(!pairs_on(Knob::Sync));
}

TEST_CASE("own history: a history both devices write every frame qualifies, a ping-pong half or a once-written image does not") {
    // ab: A owns even frames, B odd ones.
    Freq hist, ping, once, rare;
    for (uint32_t k = 0; k < 16; ++k) {
        const uint32_t owner = k % 2;
        note(hist, owner, true);           // TAA-style: written in every frame by its owner
        note(ping, owner, owner == 0);     // hist[k % 2] of a ping-pong pair under ab: only A ever writes it
        note(once, owner, k == 0);         // rendered once at loading
        note(rare, owner, k % 4 < 2);      // written in half of each device's frames
    }
    CHECK(qualifies(hist));
    CHECK(!qualifies(ping));
    CHECK(!qualifies(once));
    CHECK(!qualifies(rare));
    // three quarters is enough; fewer than kMinSeen frames of either device is not
    Freq q;
    for (uint32_t k = 0; k < 8; ++k) note(q, 0, k != 3), note(q, 1, k != 5);
    CHECK(qualifies(q));
    Freq few;
    for (uint32_t k = 0; k < 2 * kMinSeen - 1; ++k) note(few, k % 2, true);
    CHECK(!qualifies(few));
    note(few, (2 * kMinSeen - 1) % 2, true);
    CHECK(qualifies(few));
    note(few, 2, true);  // not a device: ignored
    CHECK(few.seen[0] + few.seen[1] == 2 * kMinSeen);
}

TEST_CASE("own history: copied once when it qualifies, then never; a profile's own after its first write; the switch off changes nothing") {
    Freq f;
    for (uint32_t k = 0; k < 8; ++k) note(f, k % 2, true);
    CHECK(at_owner_change(State::Sync, false, false, f, true) == Act::Normal);  // WDB_AFR_HISTORY=sync
    CHECK(at_owner_change(State::Sync, false, true, f, true) == Act::Last);    // qualifies: this copy is the last
    CHECK(at_owner_change(State::Sync, false, true, f, false) == Act::Last);   // ... or the reader is already current
    CHECK(at_owner_change(State::Own, false, true, f, true) == Act::Skip);     // then never again
    CHECK(at_owner_change(State::Own, false, false, f, true) == Act::Skip);
    Freq none;
    CHECK(at_owner_change(State::Sync, false, true, none, true) == Act::Normal);  // not yet known: synchronised
    CHECK(at_owner_change(State::Sync, true, false, none, false) == Act::Normal);  // policy=own, not yet written
    CHECK(at_owner_change(State::Sync, true, false, none, true) == Act::Last);     // policy=own: its first write is copied
}

TEST_CASE("own history: the audit reports own_history, never a mismatch") {
    using dep::AuditClass;
    for (AuditClass c : {AuditClass::StalePropagated, AuditClass::Diverged, AuditClass::ClaimBroken, AuditClass::StaleHarmless, AuditClass::Tolerated}) {
        CHECK(dep::own_history(c) == AuditClass::OwnHistory);
        CHECK(!dep::is_mismatch(dep::own_history(c)));
    }
    CHECK(dep::own_history(AuditClass::Ok) == AuditClass::Ok);
    CHECK(dep::own_history(AuditClass::Skipped) == AuditClass::Skipped);
    CHECK(std::string(dep::to_string(AuditClass::OwnHistory)) == "own_history");
    const AuditClass cls[2] = {AuditClass::Ok, AuditClass::OwnHistory};
    CHECK(dep::frame_result(cls, 2, dep::Eq::Skip, false) == dep::FrameResult::Ok);
    dep::AuditAgg a;
    a.add(AuditClass::OwnHistory);
    a.add(AuditClass::OwnHistory);
    CHECK(a.own_history == 2);
    CHECK(a.audits == 2);
    CHECK(std::string(dep::suggest(dep::Policy::Transfer, dep::When::Written, a)) == "keep");
}

// ---- ruling 68.10: ping-pong pairs ----------------------------------------------------------------------------------------

namespace {
// The write counters of `n` images under ab over `frames` frames: frame k (owner k % 2) writes the images writes(k) names.
template <class W>
std::vector<PairCand> run_ab(uint32_t n, uint32_t frames, W writes) {
    std::vector<PairCand> c(n);
    for (uint32_t k = 0; k < frames; ++k)
        for (uint32_t i = 0; i < n; ++i) note(c[i].f, k % 2, writes(k, i));
    return c;
}
}  // namespace

TEST_CASE("own pairs: a ping-pong pair qualifies, x written by A, y by B; the other ping-pong half order too") {
    auto c = run_ab(2, 16, [](uint32_t k, uint32_t i) { return k % 2 == i; });  // H[k % 2]
    CHECK(sole_writer(c[0].f) == 0);
    CHECK(sole_writer(c[1].f) == 1);
    PairPick p = pair_decide(c.data(), 2, true);
    REQUIRE(p.why == PairWhy::Pair);
    CHECK(p.x == 0);
    CHECK(p.y == 1);
    // the halves the other way round (B writes the first-created image)
    auto r = run_ab(2, 16, [](uint32_t k, uint32_t i) { return (k + 1) % 2 == i; });
    p = pair_decide(r.data(), 2, true);
    REQUIRE(p.why == PairWhy::Pair);
    CHECK(p.x == 1);
    CHECK(p.y == 0);
    // ruling 66 does not take either half: each is written by one device only
    CHECK(!qualifies(c[0].f));
    CHECK(!qualifies(c[1].f));
}

TEST_CASE("own pairs: the switch off, or a profile on one half only, makes no pair; a profile on both halves does") {
    auto c = run_ab(2, 16, [](uint32_t k, uint32_t i) { return k % 2 == i; });
    CHECK(pair_decide(c.data(), 2, false).why == PairWhy::NoPair);
    c[0].forced = true;
    CHECK(pair_decide(c.data(), 2, false).why == PairWhy::ProfileHalf);
    CHECK(final_refusal(PairWhy::ProfileHalf));
    c[1].forced = true;
    CHECK(pair_decide(c.data(), 2, false).why == PairWhy::Pair);
    CHECK(pair_decide(c.data(), 2, true).why == PairWhy::Pair);
}

TEST_CASE("own pairs: not before each device was looked at kMinSeen times; a newcomer of the signature is waited for") {
    auto c = run_ab(2, 2 * kMinSeen - 1, [](uint32_t k, uint32_t i) { return k % 2 == i; });
    CHECK(pair_decide(c.data(), 2, true).why == PairWhy::Unseen);
    note(c[0].f, 1, false), note(c[1].f, 1, true);  // B's kMinSeen-th frame
    CHECK(pair_decide(c.data(), 2, true).why == PairWhy::Pair);
    // a third image of the signature that appeared late (not yet seen): no decision yet
    c.push_back(PairCand{});
    CHECK(pair_decide(c.data(), 3, true).why == PairWhy::Unseen);
}

TEST_CASE("own pairs: three or more images of one signature rotating never pair") {
    // a pool of three targets used in turn (frame-graph engines): each written by both devices
    auto c3 = run_ab(3, 48, [](uint32_t k, uint32_t i) { return k % 3 == i; });
    CHECK(pair_decide(c3.data(), 3, true).why == PairWhy::Rotating);
    CHECK(final_refusal(PairWhy::Rotating));
    // a pool of four under ab: images 0 and 2 written by A only, 1 and 3 by B only: four one-sided images, which two pair is unknown
    auto c4 = run_ab(4, 64, [](uint32_t k, uint32_t i) { return k % 4 == i; });
    CHECK(pair_decide(c4.data(), 4, true).why == PairWhy::Third);
    // a ping-pong pair and a third image written by one device only: ambiguous
    auto c3b = run_ab(3, 32, [](uint32_t k, uint32_t i) { return i == 2 ? k % 4 == 0 : k % 2 == i; });
    CHECK(pair_decide(c3b.data(), 3, true).why == PairWhy::Third);
    CHECK(final_refusal(PairWhy::Third));
}

TEST_CASE("own pairs: a third image of the signature written by both devices does not stop a pair") {
    // a G-buffer target of the same size and format, written in every frame
    auto c = run_ab(3, 32, [](uint32_t k, uint32_t i) { return i == 2 ? true : k % 2 == i; });
    const PairPick p = pair_decide(c.data(), 3, true);
    REQUIRE(p.why == PairWhy::Pair);
    CHECK(p.x == 0);
    CHECK(p.y == 1);
}

TEST_CASE("own pairs: a writer on both devices, a rare writer, the same writer: no pair") {
    // an in-place history (ruling 66's case) and nothing alternating: no pair
    auto inplace = run_ab(2, 16, [](uint32_t, uint32_t) { return true; });
    CHECK(pair_decide(inplace.data(), 2, true).why == PairWhy::NoPair);
    // one half also written now and then by the other device
    auto both = run_ab(2, 32, [](uint32_t k, uint32_t i) { return k % 2 == i || (i == 0 && k == 9); });
    CHECK(sole_writer(both[0].f) == -1);
    CHECK(pair_decide(both.data(), 2, true).why == PairWhy::BothWriters);
    CHECK(!final_refusal(PairWhy::BothWriters));
    // a half written in only half of its writer's frames
    auto rare = run_ab(2, 32, [](uint32_t k, uint32_t i) { return i == 0 ? k % 4 == 0 : k % 2 == 1; });
    CHECK(pair_decide(rare.data(), 2, true).why == PairWhy::Rare);
    // three quarters is enough
    auto most = run_ab(2, 32, [](uint32_t k, uint32_t i) { return i == 0 ? (k % 2 == 0 && k % 8 != 0) : k % 2 == 1; });
    CHECK(pair_decide(most.data(), 2, true).why == PairWhy::Pair);
    // both written by A only (a pattern that is not alternate frames)
    auto same = run_ab(2, 32, [](uint32_t k, uint32_t) { return k % 2 == 0; });
    CHECK(pair_decide(same.data(), 2, true).why == PairWhy::SameWriter);
}

TEST_CASE("own pairs: a static refusal of either half refuses the pair, with its reason") {
    for (PairWhy w : {PairWhy::Partial, PairWhy::Sparse, PairWhy::Alias, PairWhy::Planar, PairWhy::Profile}) {
        for (int half = 0; half < 2; ++half) {
            auto c = run_ab(2, 16, [](uint32_t k, uint32_t i) { return k % 2 == i; });
            c[half].bad = w;
            CHECK(pair_decide(c.data(), 2, true).why == w);
            CHECK(final_refusal(w));
        }
    }
    CHECK(std::string(to_string(PairWhy::Partial)) == "partial");
    CHECK(std::string(to_string(PairWhy::Sparse)) == "sparse");
    CHECK(std::string(to_string(PairWhy::Alias)) == "alias");
    CHECK(std::string(to_string(PairWhy::Rotating)) == "rotating");
    CHECK(std::string(to_string(PairWhy::Profile)) == "profile");
    CHECK(std::string(to_string(PairWhy::Pair)) == "pair");
    CHECK(std::string(to_string(PairWhy::kCount)) == "?");
    CHECK(!final_refusal(PairWhy::Unseen));
    CHECK(!final_refusal(PairWhy::Rare));
    CHECK(!final_refusal(PairWhy::Layout));
}

TEST_CASE("own pairs: each frame's step; a break puts the newest contents where they are") {
    CHECK(pair_step(true, false) == PairStep::Copy);
    CHECK(pair_step(false, false) == PairStep::Idle);
    CHECK(pair_step(true, true) == PairStep::Break);
    CHECK(pair_step(false, true) == PairStep::Break);
    // owner A broke the pair by writing B's half: B's half is newest on A, A's half on A (written now) or on its writer A
    CHECK(broken_cur(1, 0, true) == 1);
    CHECK(broken_cur(0, 0, true) == 1);
    CHECK(broken_cur(0, 0, false) == 1);
    // B's half not written in A's frame: B holds it
    CHECK(broken_cur(1, 0, false) == 2);
    CHECK(broken_cur(0, 1, false) == 1);
    CHECK(broken_cur(1, 1, true) == 2);
}

TEST_CASE("own pairs: the picture model the same-card copy gives (afr_gamelike --gl-history pairs)") {
    // Simulate two cards under ab with own pairs from frame q on: each card's H[k % 2] = (reset ? 0 : its own H[(k + 1) % 2]) + 1,
    // and after each frame the owner copies H[k % 2] into H[(k + 1) % 2] on its card. Reset over two frames (k % 32 < 2). The
    // frames after the first reset that follows q equal k % 32 / 2 + 1 steps; a missed copy or a stray copy from the other card
    // does not.
    auto run = [](int fault) {  // 0 none, 1 a missed same-card copy at frame 70, 2 a stray cross-card copy before frame 71
        uint32_t h[2][2] = {};  // [card][half]
        const uint32_t q = 20;
        bool ok = true;
        for (uint32_t k = 0; k < 128; ++k) {
            const uint32_t o = k % 2, w = k % 2, r = (k + 1) % 2;
            const bool reset = k % 32 < 2;
            if (k < q) {  // synchronised: the reader holds the other card's last write
                h[o][r] = h[o ^ 1][r];
            }
            if (fault == 2 && k == 71) h[o][r] = h[o ^ 1][r];
            const uint32_t v = (reset ? 0 : h[o][r]) + 1;
            h[o][w] = v;
            if (k >= q && !(fault == 1 && k == 70)) h[o][r] = h[o][w];  // the same-card copy
            if (k >= 32 * ((q + 31) / 32) && v != k % 32 / 2 + 1) ok = false;
            if (k < q && v != std::max<uint32_t>(k % 32, 1)) ok = false;
        }
        return ok;
    };
    CHECK(run(0));
    CHECK(!run(1));
    CHECK(!run(2));
}
