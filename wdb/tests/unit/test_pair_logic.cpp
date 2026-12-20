// Pair mode pure logic (src/layer/pair/pair_logic.h): the backend switch, entry and health, the placement table, the split of a
// batch, the signal placement, the Loading booking rule (PMR-5), secondaries (PMR-12) and the frame owner of patterns ab / b / aab.
#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "layer/pair/pair_lfmap.h"
#include "layer/pair/pair_logic.h"

using namespace wdb::pair;

namespace {
InfoSnap healthy() {
    InfoSnap s;
    s.ok = true;
    s.cards = 2;
    s.spec = 3;
    return s;
}
PlaceIn frame_in(uint8_t owner, uint32_t flags) {
    PlaceIn in;
    in.phase = Phase::Frame;
    in.owner = owner;
    in.flags = flags;
    return in;
}
PlaceIn loading_in(uint32_t flags) {
    PlaceIn in;
    in.phase = Phase::Loading;
    in.owner = kCardA;
    in.flags = flags;
    return in;
}
CbIn cb(Run run, uint8_t card, bool twin = false) {
    CbIn c;
    c.place.run = run;
    c.place.card = card;
    c.place.twin = run == Run::Owner;
    c.has_twin = twin;
    return c;
}
}  // namespace

TEST_CASE("pair: WDB_AFR_BACKEND") {
    CHECK(parse_backend("") == Backend::Devices);
    CHECK(parse_backend("devices") == Backend::Devices);
    CHECK(parse_backend(" Pair ") == Backend::Pair);
    CHECK(parse_backend("AUTO") == Backend::Auto);
    CHECK(!parse_backend("mirror"));
    CHECK(!parse_backend("pairs"));
    CHECK(std::string(to_string(Backend::Devices)) == "devices");
    CHECK(std::string(to_string(Backend::Pair)) == "pair");
    CHECK(std::string(to_string(Backend::Auto)) == "auto");
    // devices never takes pair mode, pair always does (pass-through per device when it is not a pair), auto only with a pair
    CHECK_FALSE(use_pair(Backend::Devices, true));
    CHECK_FALSE(use_pair(Backend::Devices, false));
    CHECK(use_pair(Backend::Pair, false));
    CHECK(use_pair(Backend::Pair, true));
    CHECK(use_pair(Backend::Auto, true));
    CHECK_FALSE(use_pair(Backend::Auto, false));
}

TEST_CASE("pair: entry decision, every refusal reason") {
    EntryIn e;
    e.has_ext = true;
    e.has_entry = true;
    e.info = healthy();
    CHECK(entry_decision(e) == Reason::Ok);

    EntryIn x = e;
    x.has_ext = false;
    CHECK(entry_decision(x) == Reason::NoExt);
    x = e;
    x.has_entry = false;
    CHECK(entry_decision(x) == Reason::NoEntry);
    x = e;
    x.target_env = true;
    CHECK(entry_decision(x) == Reason::TargetEnv);
    x = e;
    x.hidden_enabled = true;
    CHECK(entry_decision(x) == Reason::HiddenExtEnabled);
    x = e;
    x.info.ok = false;
    CHECK(entry_decision(x) == Reason::InfoFailed);
    x = e;
    x.info.cards = 1;
    CHECK(entry_decision(x) == Reason::OneCard);
    x = e;
    x.info.lost[1] = true;
    CHECK(entry_decision(x) == Reason::CardLost);
    x = e;
    x.info.lost[0] = true;
    CHECK(entry_decision(x) == Reason::CardLost);
    x = e;
    x.info.device_lost = true;
    CHECK(entry_decision(x) == Reason::DeviceLost);
    x = e;
    x.info.fallback = 1;
    CHECK(entry_decision(x) == Reason::Fallback);
    x = e;
    x.info.refused = 3;
    CHECK(entry_decision(x) == Reason::Refused);
    x = e;
    x.info.a_only = 0;  // reported and zero: fine
    CHECK(entry_decision(x) == Reason::Ok);
    x.info.a_only = 2;
    CHECK(entry_decision(x) == Reason::AOnly);
    // spec 3 (ruling 72b): divergence and an untagged default of card A refuse entry; a driver below spec 3 is refused
    x = e;
    x.info.diverged = true;
    CHECK(entry_decision(x) == Reason::Diverged);
    x = e;
    x.info.untagged = VK_PAIR_TARGET_A_BIT_WDB;
    CHECK(entry_decision(x) == Reason::UntaggedA);
    x.info.untagged = VK_PAIR_TARGET_BOTH_WDB;
    CHECK(entry_decision(x) == Reason::Ok);
    x = e;
    x.info.spec = 2;
    CHECK(entry_decision(x) == Reason::OldSpec);
    // order: the extension and the entry point before the environment, the environment before the driver's state
    x = e;
    x.has_ext = false;
    x.target_env = true;
    x.info.fallback = 1;
    CHECK(entry_decision(x) == Reason::NoExt);
    x = e;
    x.target_env = true;
    x.info.fallback = 1;
    CHECK(entry_decision(x) == Reason::TargetEnv);
    for (uint8_t r = 0; r < static_cast<uint8_t>(Reason::kCount); ++r) CHECK(std::string(to_string(static_cast<Reason>(r))) != "?");
}

TEST_CASE("pair: health at a present: every counter is fatal (PMR-4)") {
    CHECK(health(healthy()) == Reason::Ok);
    InfoSnap s = healthy();
    s.fallback = 1;
    CHECK(health(s) == Reason::Fallback);
    s = healthy();
    s.refused = 1;
    CHECK(health(s) == Reason::Refused);
    s = healthy();
    s.device_lost = true;
    s.fallback = 1;
    CHECK(health(s) == Reason::DeviceLost);  // the device loss is named first
    s = healthy();
    s.a_only = 1;
    CHECK(health(s) == Reason::AOnly);
    s = healthy();
    s.diverged = true;
    CHECK(health(s) == Reason::Diverged);
    s = healthy();
    s.untagged = VK_PAIR_TARGET_A_BIT_WDB;
    CHECK(health(s) == Reason::UntaggedA);
    s = healthy();
    s.cards = 1;
    CHECK(health(s) == Reason::OneCard);
    s = healthy();
    s.ok = false;
    CHECK(health(s) == Reason::InfoFailed);
}

TEST_CASE("pair: round 17: a card-A-only object does not stop pair mode while card B is idle by plan (DRY), only then") {
    CHECK(a_only_dry_ok(true));
    CHECK_FALSE(a_only_dry_ok(false));
    // the periodic poll (poll_info: health(s, pd.dry))
    InfoSnap s = healthy();
    s.a_only = 3;
    CHECK(health(s) == Reason::AOnly);          // the default argument: the stop as before
    CHECK(health(s, false) == Reason::AOnly);   // not dry + a_only > 0: the stop as today
    CHECK(health(s, true) == Reason::Ok);       // dry + a_only > 0: on
    s.a_only = 0;
    CHECK(health(s, false) == Reason::Ok);
    CHECK(health(s, true) == Reason::Ok);
    s.a_only.reset();  // unreported (a driver below spec 3 is refused at entry anyway)
    CHECK(health(s, false) == Reason::Ok);
    CHECK(health(s, true) == Reason::Ok);
    // DRY relaxes ONLY the card-A-only count: every other reason still stops, with or without a card-A-only object
    for (bool dry : {false, true}) {
        for (uint64_t ao : {uint64_t{0}, uint64_t{5}}) {
            InfoSnap t = healthy();
            t.a_only = ao;
            InfoSnap x = t;
            x.fallback = 1;
            CHECK(health(x, dry) == Reason::Fallback);
            x = t;
            x.refused = 2;
            CHECK(health(x, dry) == Reason::Refused);
            x = t;
            x.device_lost = true;
            CHECK(health(x, dry) == Reason::DeviceLost);
            x = t;
            x.lost[1] = true;
            CHECK(health(x, dry) == Reason::CardLost);
            x = t;
            x.cards = 1;
            CHECK(health(x, dry) == Reason::OneCard);
            x = t;
            x.diverged = true;
            CHECK(health(x, dry) == Reason::Diverged);
            x = t;
            x.untagged = VK_PAIR_TARGET_A_BIT_WDB;
            CHECK(health(x, dry) == Reason::UntaggedA);
            x = t;
            x.ok = false;
            CHECK(health(x, dry) == Reason::InfoFailed);
            CHECK(health(t, dry) == (ao && !dry ? Reason::AOnly : Reason::Ok));
        }
    }
    // the entry (vkCreateDevice: EntryIn::card_b_idle = pd->dry)
    EntryIn e;
    e.has_ext = true;
    e.has_entry = true;
    e.info = healthy();
    e.info.a_only = 2;
    CHECK(entry_decision(e) == Reason::AOnly);  // the default (not dry): refused as before
    e.card_b_idle = true;
    CHECK(entry_decision(e) == Reason::Ok);     // dry: on
    // the entry's own refusals stay in front of it under DRY
    EntryIn x = e;
    x.target_env = true;
    CHECK(entry_decision(x) == Reason::TargetEnv);
    x = e;
    x.hidden_enabled = true;
    CHECK(entry_decision(x) == Reason::HiddenExtEnabled);
    x = e;
    x.info.spec = 2;
    CHECK(entry_decision(x) == Reason::OldSpec);
    x = e;
    x.info.refused = 1;
    CHECK(entry_decision(x) == Reason::Refused);
    x = e;
    x.card_b_idle = false;
    x.info.a_only = 0;
    CHECK(entry_decision(x) == Reason::Ok);
}

TEST_CASE("pair: frame owner and present tag, patterns ab / b / aab") {
    const Pattern ab;  // the default
    CHECK(frame_owner(ab, 0) == kCardA);  // Loading: A shows the loading frame (every command buffer runs on both, ruling 81b)
    CHECK(phase_of(0) == Phase::Loading);
    CHECK(phase_of(1) == Phase::Frame);
    // ab: frame f belongs to afr_logic.h pattern_owner(ab, f): odd frames B, even frames A
    for (uint64_t f = 1; f < 10; ++f) CHECK(frame_owner(ab, f) == (f % 2 ? kCardB : kCardA));
    const auto b = wdb::mirror::afr::parse_pattern("b");
    REQUIRE(b);
    for (uint64_t f = 1; f < 10; ++f) CHECK(frame_owner(*b, f) == kCardB);
    CHECK(frame_owner(*b, 0) == kCardA);
    const auto aab = wdb::mirror::afr::parse_pattern("aab");
    REQUIRE(aab);
    for (uint64_t f = 1; f < 12; ++f) CHECK(frame_owner(*aab, f) == (f % 3 == 2 ? kCardB : kCardA));
    // the present of frame f is tagged with the card that drew it; off: A
    CHECK(present_card(ab, 0, true) == kCardA);
    CHECK(present_card(ab, 1, true) == kCardB);
    CHECK(present_card(ab, 2, true) == kCardA);
    CHECK(present_card(*b, 7, true) == kCardB);
    CHECK(present_card(*b, 7, false) == kCardA);
    CHECK(card_of(0) == kCardA);
    CHECK(card_of(1) == kCardB);
    CHECK(other_card(kCardA) == kCardB);
    CHECK(other_card(kCardB) == kCardA);
    CHECK(std::string(card_name(kCardBoth)) == "both");
}

TEST_CASE("pair: placement, every row of the table") {
    // Loading (ruling 81b): EVERYTHING on both cards, side effects, timestamps, conflicts and unknown command buffers included
    for (uint32_t f : {0u, kPcRender | kPcXfer | kPcBufw, kPcRender | kPcSide, kPcTs, kPcTs | kPcBufw, kPcBufw | kPcSide, kPcBufw | kPcHvDst,
                       kPcRender | kPcUnknown, kPcHvSet | kPcBufwBind}) {
        CAPTURE(f);
        Place p = place_cb(loading_in(f));
        CHECK(p.run == Run::Both);
        CHECK(p.card == kCardBoth);
        CHECK_FALSE(p.twin);
        CHECK_FALSE(p.conflict);
        CHECK(p.off == OffWhy::None);
        CHECK(p.ts_both == ((f & kPcTs) != 0));
        PlaceIn in = loading_in(f);
        in.known = false;
        CHECK(place_cb(in).run == Run::Both);
        in = loading_in(f);
        in.twin_ok = false;
        CHECK(place_cb(in).run == Run::Both);
        in = loading_in(f);
        in.conflict = ConflictMode::Owner;
        CHECK(place_cb(in).run == Run::Both);
        // the reasons: Loading, and a side effect written twice
        const uint32_t why = both_why(loading_in(f), p);
        CHECK((why & kWhyLoading) != 0);
        CHECK(((why & kWhyLoadingSide) != 0) == ((hv_store(f) & kPcSide) != 0));
        CHECK(conflict_why(loading_in(f), p) == 0);
    }
    Place p;

    for (uint8_t owner : {kCardA, kCardB}) {
        CAPTURE(owner);
        // Frame, no buffer writes -> owner full, other twin (side effects or not)
        for (uint32_t f : {0u, kPcRender, kPcRender | kPcXfer, kPcSide, kPcTs, kPcXfer, kPcRender | kPcSide | kPcTs}) {
            CAPTURE(f);
            p = place_cb(frame_in(owner, f));
            CHECK(p.run == Run::Owner);
            CHECK(p.card == owner);
            CHECK(p.twin);
            CHECK_FALSE(p.conflict);
            CHECK(p.off == OffWhy::None);
        }
        // Frame, buffer writes, no side effect -> both
        p = place_cb(frame_in(owner, kPcRender | kPcBufw));
        CHECK(p.run == Run::Both);
        CHECK(p.card == kCardBoth);
        CHECK_FALSE(p.twin);
        // ... timestamps only, with buffer writes -> both, ts_both counted (PMR-1)
        p = place_cb(frame_in(owner, kPcRender | kPcBufw | kPcTs));
        CHECK(p.run == Run::Both);
        CHECK(p.ts_both);
        // Frame, buffer writes and a side effect -> owner full, other twin, conflict
        p = place_cb(frame_in(owner, kPcRender | kPcBufw | kPcSide));
        CHECK(p.run == Run::Owner);
        CHECK(p.card == owner);
        CHECK(p.conflict);
        p = place_cb(frame_in(owner, kPcBufw | kPcSide | kPcTs));
        CHECK(p.conflict);
        // exec=both: both, unless single
        PlaceIn in = frame_in(owner, kPcRender);
        in.exec_both = true;
        CHECK(place_cb(in).run == Run::Both);
        in.flags = kPcRender | kPcSide;
        p = place_cb(in);
        CHECK(p.run == Run::Owner);
        CHECK(p.card == owner);
        in.flags = kPcTs;
        CHECK(place_cb(in).run == Run::Owner);
        in.flags = kPcTs | kPcBufw;
        CHECK(place_cb(in).run == Run::Both);
        // a needed twin that is bad: not single -> both; single -> pair off (twin_lost)
        in = frame_in(owner, kPcRender | kPcXfer);
        in.twin_ok = false;
        p = place_cb(in);
        CHECK(p.run == Run::Both);
        CHECK(p.off == OffWhy::None);
        in.flags = kPcRender | kPcXfer | kPcSide;
        p = place_cb(in);
        CHECK(p.off == OffWhy::TwinLost);
        CHECK_FALSE(p.twin);
        // a bad twin that was not needed (nothing twin-class recorded) changes nothing
        in.flags = kPcRender | kPcSide;
        p = place_cb(in);
        CHECK(p.run == Run::Owner);
        CHECK(p.off == OffWhy::None);
        // unknown command buffer (PMR-19), or one that executed an unknown secondary (PMR-12): A alone, pair off
        in = frame_in(owner, 0);
        in.known = false;
        p = place_cb(in);
        CHECK(p.off == OffWhy::UnknownCb);
        CHECK(p.card == kCardA);
        CHECK_FALSE(p.twin);
        p = place_cb(frame_in(owner, kPcRender | kPcUnknown));
        CHECK(p.off == OffWhy::UnknownCb);
    }
    CHECK(std::string(to_string(OffWhy::UnknownCb)) == "unknown_cb");
    CHECK(std::string(to_string(OffWhy::TwinLost)) == "twin_lost");
}

TEST_CASE("pair: secondaries' flags go into the primary (PMR-12)") {
    CHECK(merge_secondary(kPcRender, true, kPcBufw) == (kPcRender | kPcBufw));
    CHECK(merge_secondary(kPcRender | kPcBufw, true, kPcTs) == (kPcRender | kPcBufw | kPcTs));
    CHECK(merge_secondary(0, false, 0) == kPcUnknown);
    // a primary placed both that executes a timestamp secondary is no longer both
    const uint32_t prim = merge_secondary(kPcRender | kPcBufw, true, kPcSide);
    CHECK(place_cb(frame_in(kCardB, prim)).run == Run::Owner);
    CHECK(place_cb(frame_in(kCardB, prim)).conflict);
}

TEST_CASE("pair: the split of one application batch") {
    // empty: one batch, both, with the waits and signals
    std::vector<DBatch> v = plan_batch({}, true, true);
    REQUIRE(v.size() == 1);
    CHECK(v[0].card == kCardBoth);
    CHECK(v[0].count == 0);
    CHECK(v[0].waits);
    CHECK(v[0].signals);
    CHECK(shape_of(v) == "X0");

    // the common frame shape without twins: one owner batch carrying waits and signals
    v = plan_batch({cb(Run::Owner, kCardB), cb(Run::Owner, kCardB), cb(Run::Owner, kCardB)}, true, true);
    REQUIRE(v.size() == 1);
    CHECK(v[0].card == kCardB);
    CHECK(v[0].count == 3);
    CHECK(v[0].waits);
    CHECK(v[0].signals);
    CHECK(shape_of(v) == "B3");

    // with twins (stage 2): [owner: all][other: twins]; waits on a leading both batch, signals on the last
    v = plan_batch({cb(Run::Owner, kCardA, true), cb(Run::Owner, kCardA, false)}, true, true);
    CHECK(shape_of(v) == "W,A2,tB2");
    REQUIRE(v.size() == 3);
    CHECK(v[0].kind == BKind::Wait);
    CHECK(v[0].card == kCardBoth);
    CHECK(v[0].waits);
    CHECK_FALSE(v[1].waits);
    CHECK_FALSE(v[1].signals);
    CHECK(v[2].kind == BKind::Twin);
    CHECK(v[2].signals);
    // no twin has commands: no other-card batch
    v = plan_batch({cb(Run::Owner, kCardA, false), cb(Run::Owner, kCardA, false)}, false, true);
    CHECK(shape_of(v) == "A2");

    // runs: owner / both / owner keep the application's order per card, every application cb exactly once
    v = plan_batch({cb(Run::Owner, kCardB, true), cb(Run::Both, kCardBoth), cb(Run::Both, kCardBoth), cb(Run::Owner, kCardB, true)},
                   false, true);
    CHECK(shape_of(v) == "B1,tA1,X2,B1,tA1");
    std::vector<int> seen(4, 0);
    for (const DBatch& b : v)
        if (b.kind == BKind::App)
            for (uint32_t i = b.first; i < b.first + b.count; ++i) ++seen[i];
    CHECK(seen == std::vector<int>{1, 1, 1, 1});
    CHECK(v.back().signals);
    for (size_t i = 0; i + 1 < v.size(); ++i) CHECK_FALSE(v[i].signals);
    for (const DBatch& b : v) CHECK_FALSE(b.waits);

    // a loading submit: a side-effect cb on A between two both cbs
    v = plan_batch({cb(Run::Both, kCardBoth), cb(Run::Owner, kCardA), cb(Run::Both, kCardBoth)}, true, false);
    CHECK(shape_of(v) == "W,X1,A1,X1");
    for (const DBatch& b : v) CHECK_FALSE(b.signals);
    // waits but only one batch: on it
    v = plan_batch({cb(Run::Both, kCardBoth), cb(Run::Both, kCardBoth)}, true, false);
    CHECK(shape_of(v) == "X2");
    CHECK(v[0].waits);
    // different owner cards in one batch are different runs
    v = plan_batch({cb(Run::Owner, kCardA), cb(Run::Owner, kCardB)}, false, false);
    CHECK(shape_of(v) == "A1,B1");
}

TEST_CASE("pair: signals per application batch (PMR-18)") {
    // vkd3d's two-batch submit: batch 0 signals a private timeline that batch 1 waits on. Each batch's signals stay on its own
    // last driver batch, so the wait of batch 1 is after the signal in the queue's order.
    const std::vector<DBatch> b0 = plan_batch({cb(Run::Owner, kCardA, true)}, false, true);
    const std::vector<DBatch> b1 = plan_batch({cb(Run::Owner, kCardA, true)}, true, true);
    CHECK(shape_of(b0) == "A1,tB1");
    CHECK(b0.back().signals);
    CHECK(shape_of(b1) == "W,A1,tB1");
    CHECK(b1.front().waits);
    CHECK(b1.back().signals);
}

TEST_CASE("pair: the Loading booking rule (PMR-5 under ruling 81b)") {
    // everything before the first present runs on both cards: a loading render write is current on both, always
    LoadBook lb;
    Place both;
    both.run = Run::Both;
    both.card = kCardBoth;
    CHECK(lb.render_write(Phase::Loading, both, kPcRender, kCardA) == kCardBoth);
    CHECK(lb.render_write(Phase::Loading, place_cb(loading_in(kPcRender | kPcTs)), kPcRender | kPcTs, kCardA) == kCardBoth);
    CHECK(lb.render_write(Phase::Loading, both, kPcRender, kCardA) == kCardBoth);
    // frames: the owner only, both-runs included
    Place own;
    own.run = Run::Owner;
    own.card = kCardB;
    CHECK(lb.render_write(Phase::Frame, own, kPcRender, kCardB) == kCardB);
    CHECK(lb.render_write(Phase::Frame, both, kPcRender | kPcBufw, kCardB) == kCardB);
}

TEST_CASE("pair: PAIR_SPLIT sampling") {
    CHECK(split_sampled(0));
    CHECK(split_sampled(63));
    CHECK_FALSE(split_sampled(64));
    CHECK_FALSE(split_sampled(999));
    CHECK(split_sampled(1000));
    CHECK(split_sampled(5000));
}

// ---- stage 2: lean contents (ruling 76c item 2) -----------------------------------------------------------------------------------

TEST_CASE("pair: ruling 60's four buffer classes each run on both cards; with a side effect each is a conflict (PMR-1, PMR-2)") {
    for (uint32_t bw : {kPcBufwBind, kPcBufwDst, kPcBufwXfb}) {
        for (uint8_t owner : {kCardA, kCardB}) {
            Place p = place_cb(frame_in(owner, kPcRender | bw));
            CHECK(p.run == Run::Both);
            CHECK(p.card == kCardBoth);
            CHECK_FALSE(p.conflict);
            PlaceIn in = frame_in(owner, kPcRender | bw);
            const uint32_t why = both_why(in, p);
            CHECK(why == (bw == kPcBufwBind ? kWhyBufwBind : bw == kPcBufwDst ? kWhyBufwDst : kWhyBufwXfb));
            // timestamps only: still both, counted as ts_both (PMR-1)
            p = place_cb(frame_in(owner, kPcRender | bw | kPcTs));
            CHECK(p.run == Run::Both);
            CHECK(p.ts_both);
            CHECK((both_why(frame_in(owner, kPcRender | bw | kPcTs), p) & kWhyTsBoth) != 0);
            // each non-timestamp side effect: a conflict on the owner, with its reason
            for (uint32_t side : {kPcQuery, kPcEvent, kPcMarker, kPcHvDst}) {
                in = frame_in(owner, kPcRender | bw | side);
                in.conflict = ConflictMode::Owner;  // WDB_PAIR_CONFLICT=owner: every conflict on the owner
                p = place_cb(in);
                CHECK(p.run == Run::Owner);
                CHECK(p.card == owner);
                CHECK(p.conflict);
                CHECK(conflict_why(in, p) == side);
                CHECK(category(p, true) == Cat::Conflict);
                CHECK(both_why(in, p) == 0);
            }
        }
    }
    // a side effect without buffer writes is not a conflict
    PlaceIn in = frame_in(kCardB, kPcRender | kPcQuery);
    Place p = place_cb(in);
    CHECK_FALSE(p.conflict);
    CHECK(conflict_why(in, p) == 0);
    // kPcSide / kPcBufw are exactly the union of their classes
    CHECK(kPcSide == (kPcQuery | kPcEvent | kPcMarker | kPcHvDst | kPcHvStore));
    CHECK(kPcBufw == (kPcBufwBind | kPcBufwDst | kPcBufwXfb));
    CHECK((kPcSide & kPcTs) == 0);
    CHECK((kPcSide & kPcBufw) == 0);
}

TEST_CASE("pair: the categories PAIR_STATS counts") {
    Place p = place_cb(frame_in(kCardA, kPcRender | kPcXfer));
    CHECK(category(p, true) == Cat::Twin);
    CHECK(category(p, false) == Cat::Owner);
    p = place_cb(frame_in(kCardA, kPcRender | kPcBufwBind));
    CHECK(category(p, false) == Cat::Both);
    PlaceIn in = frame_in(kCardA, kPcRender);
    in.known = false;
    p = place_cb(in);
    CHECK(category(p, false) == Cat::Unknown);
    p = place_cb(frame_in(kCardA, kPcRender | kPcUnknown));
    CHECK(category(p, false) == Cat::Unknown);
    // loading: both, with its reason; exec=both: its reason
    in = loading_in(kPcRender);
    p = place_cb(in);
    CHECK(both_why(in, p) == kWhyLoading);
    in = frame_in(kCardB, kPcRender);
    in.exec_both = true;
    p = place_cb(in);
    CHECK(both_why(in, p) == kWhyExecBoth);
    // a twin that failed: both, reason twin_bad
    in = frame_in(kCardB, kPcRender | kPcXfer);
    in.twin_ok = false;
    p = place_cb(in);
    CHECK(p.run == Run::Both);
    CHECK(both_why(in, p) == kWhyTwinBad);
}

TEST_CASE("pair: WDB_PAIR_DRY and WDB_PAIR_CONFLICT values") {
    CHECK(parse_dry("") == Dry::Off);
    CHECK(parse_dry("0") == Dry::Off);
    CHECK(parse_dry("1") == Dry::App);
    CHECK(parse_dry("on") == Dry::App);
    CHECK(parse_dry("2") == Dry::Rewrite);
    CHECK(!parse_dry("3"));
    const Pattern ab = *wdb::mirror::afr::parse_pattern("ab"), b = *wdb::mirror::afr::parse_pattern("b"), aab = *wdb::mirror::afr::parse_pattern("aab"),
                  a = *wdb::mirror::afr::parse_pattern("a"), bba = *wdb::mirror::afr::parse_pattern("bba");
    // G1: `all` is the default whenever the pattern gives frames to both cards
    CHECK(parse_conflict("", ab) == ConflictMode::All);
    CHECK(parse_conflict("", aab) == ConflictMode::All);
    CHECK(parse_conflict("", bba) == ConflictMode::All);
    CHECK(parse_conflict("", b) == ConflictMode::Both);
    CHECK(parse_conflict("", a) == ConflictMode::Both);
    CHECK(parse_conflict("all", b) == ConflictMode::All);
    CHECK(parse_conflict("both", ab) == ConflictMode::Both);
    CHECK(parse_conflict("owner", ab) == ConflictMode::Owner);
    CHECK(!parse_conflict("All", ab));
    CHECK(!parse_conflict("x", ab));
    CHECK(std::string(to_string(ConflictMode::All)) == "all");
    CHECK(std::string(to_string(ConflictMode::Both)) == "both");
    CHECK(std::string(to_string(ConflictMode::Owner)) == "owner");
}

TEST_CASE("pair: ruling 81c: a readback-only conflict runs on both cards under WDB_PAIR_CONFLICT=both; every other conflict on the owner") {
    for (uint8_t owner : {kCardA, kCardB}) {
        CAPTURE(owner);
        for (uint32_t bw : {kPcBufwBind, kPcBufwDst, kPcBufwXfb}) {
            CAPTURE(bw);
            // the readback is the only side effect: both (default), counted by its reason
            PlaceIn in = frame_in(owner, kPcRender | bw | kPcHvDst);
            Place p = place_cb(in);
            CHECK(p.run == Run::Both);
            CHECK(p.card == kCardBoth);
            CHECK(p.cf_both);
            CHECK_FALSE(p.conflict);
            CHECK((both_why(in, p) & kWhyCfHvDst) != 0);
            CHECK(conflict_why(in, p) == 0);
            CHECK(category(p, false) == Cat::Both);
            // ... with timestamps too: both (PMR-1), both reasons
            in = frame_in(owner, kPcRender | bw | kPcHvDst | kPcTs);
            p = place_cb(in);
            CHECK(p.run == Run::Both);
            CHECK(p.ts_both);
            CHECK((both_why(in, p) & (kWhyCfHvDst | kWhyTsBoth)) == (kWhyCfHvDst | kWhyTsBoth));
            // owner: a conflict, counted, on the frame's owner
            in = frame_in(owner, kPcRender | bw | kPcHvDst);
            in.conflict = ConflictMode::Owner;
            p = place_cb(in);
            CHECK(p.run == Run::Owner);
            CHECK(p.card == owner);
            CHECK(p.conflict);
            CHECK_FALSE(p.cf_both);
            CHECK(conflict_why(in, p) == kPcHvDst);
            // the readback with any other side effect: owner under both settings
            for (uint32_t other : {kPcQuery, kPcEvent, kPcMarker}) {
                for (bool cb : {true, false}) {
                    in = frame_in(owner, kPcRender | bw | kPcHvDst | other);
                    in.conflict = cb ? ConflictMode::Both : ConflictMode::Owner;
                    p = place_cb(in);
                    CHECK(p.run == Run::Owner);
                    CHECK(p.conflict);
                    CHECK(conflict_why(in, p) == (kPcHvDst | other));
                }
            }
        }
        // a readback without buffer writes: single (owner), not a conflict, under both settings
        PlaceIn in = frame_in(owner, kPcRender | kPcHvDst);
        CHECK(place_cb(in).run == Run::Owner);
        CHECK_FALSE(place_cb(in).conflict);
        // exec=both and unanchored do not change a readback-only cb without buffer writes
        in.exec_both = true;
        CHECK(place_cb(in).run == Run::Owner);
    }
}

TEST_CASE("pair: M1R-11: a shader store into host-visible storage is a side effect (owner only, counted)") {
    CHECK(hv_store(kPcHvSet | kPcBufwBind) == (kPcHvSet | kPcBufwBind | kPcHvStore));
    CHECK(hv_store(kPcHvSet) == kPcHvSet);                // a set bound but nothing that may write
    CHECK(hv_store(kPcBufwBind) == kPcBufwBind);          // a writer without such a set
    CHECK(hv_store(kPcHvSet | kPcBufwDst) == (kPcHvSet | kPcBufwDst));  // a copy, not a shader store
    for (uint8_t owner : {kCardA, kCardB}) {
        // a buffer-writing pipeline and a set with host-visible storage: the conflict, on the owner, under `both` and `owner` (G1's `all`:
        // its own test case)
        for (bool cb : {true, false}) {
            PlaceIn in = frame_in(owner, kPcRender | kPcBufwBind | kPcHvSet);
            in.conflict = cb ? ConflictMode::Both : ConflictMode::Owner;
            Place p = place_cb(in);
            CHECK(p.run == Run::Owner);
            CHECK(p.card == owner);
            CHECK(p.conflict);
            CHECK(conflict_why(in, p) == kPcHvStore);
            // ... with a readback too: still owner
            in.flags |= kPcHvDst;
            p = place_cb(in);
            CHECK(p.run == Run::Owner);
            CHECK(conflict_why(in, p) == (kPcHvStore | kPcHvDst));
            // exec=both and unanchored do not make it both
            in = frame_in(owner, kPcRender | kPcBufwBind | kPcHvSet);
            in.exec_both = true;
            in.unanchored = true;
            in.conflict = cb ? ConflictMode::Both : ConflictMode::Owner;
            CHECK(place_cb(in).run == Run::Owner);
        }
        // the set alone (no writing pipeline) changes nothing
        CHECK(place_cb(frame_in(owner, kPcRender | kPcHvSet)).run == Run::Owner);
        CHECK_FALSE(place_cb(frame_in(owner, kPcRender | kPcHvSet)).conflict);
    }
}

TEST_CASE("pair: the twin goes into the other card's batch of the split") {
    // an owner run whose second command buffer has no twin: the twin batch covers both, the submit path skips the empty one
    std::vector<CbIn> cbs = {cb(Run::Owner, kCardB, true), cb(Run::Owner, kCardB, false)};
    std::vector<DBatch> plan = plan_batch(cbs, false, true);
    CHECK(shape_of(plan) == "B2,tA2");
    CHECK(plan[1].card == kCardA);
    CHECK(plan[1].signals);
    // no twin at all (WDB_TEST_PAIR_NO_TWIN, or nothing twin-class): no other-card batch
    cbs = {cb(Run::Owner, kCardB, false)};
    plan = plan_batch(cbs, true, true);
    CHECK(shape_of(plan) == "B1");
}

TEST_CASE("pair: LfMap, the lock-free handle map of the record path") {
    LfMap m;
    CHECK(m.get(0x1000) == 0);
    m.set(0x1000, 5);
    CHECK(m.get(0x1000) == 5);
    CHECK(m.add(0x1000, 2) == 7);
    CHECK(m.add(0x2000, 1) == 1);  // add inserts
    CHECK(m.erase(0x1000) == 7);
    CHECK(m.get(0x1000) == 0);
    CHECK(m.erase(0x1000) == 0);
    m.set(0x1000, 9);  // a reused handle: the tombstone is overwritten, the old bits are not inherited (PMR-16)
    CHECK(m.get(0x1000) == 9);
    CHECK(m.size() == 2);
    m.set(0, 3);  // key 0 is never stored
    CHECK(m.get(0) == 0);
    // growth and churn: many live and erased keys, every live one found
    for (uint64_t k = 1; k <= 20000; ++k) m.set(k * 64, static_cast<uint32_t>(k % 7 + 1));
    for (uint64_t k = 1; k <= 20000; k += 2) m.erase(k * 64);
    for (uint64_t k = 1; k <= 20000; ++k) CHECK(m.get(k * 64) == (k % 2 ? 0u : static_cast<uint32_t>(k % 7 + 1)));
    const size_t cap1 = m.capacity();
    for (int round = 0; round < 5; ++round) {  // churn with tombstones: the table compacts, it does not grow without bound
        for (uint64_t k = 1; k <= 20000; k += 2) m.set(k * 64 + 1000000 * (round + 1) + 3, 1);  // + 3: never one of the k * 64 keys
        for (uint64_t k = 1; k <= 20000; k += 2) m.erase(k * 64 + 1000000 * (round + 1) + 3);
    }
    CHECK(m.size() == 10000);  // 0x1000 and 0x2000 are among the even keys (64 * 64, 128 * 64)
    CHECK(m.capacity() <= cap1);
    // concurrent readers while a writer inserts and erases other keys: a key that was present throughout is always found
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> misses{0};
    std::vector<std::thread> rd;
    for (int t = 0; t < 4; ++t)
        rd.emplace_back([&] {
            while (!stop.load()) {
                for (uint64_t k = 2; k <= 20000; k += 2)
                    if (m.get(k * 64) == 0) misses.fetch_add(1);
            }
        });
    for (uint64_t k = 1; k <= 200000; ++k) {
        m.set(k * 64 + 7, 3);
        if (k % 3 == 0) m.erase(k * 64 + 7);
    }
    stop = true;
    for (auto& t : rd) t.join();
    CHECK(misses.load() == 0);
}

TEST_CASE("pair: G1: WDB_PAIR_CONFLICT=all runs EVERY conflict on both cards except one with events (owner, counted apart)") {
    for (uint8_t owner : {kCardA, kCardB}) {
        CAPTURE(owner);
        for (uint32_t bw : {kPcBufwBind, kPcBufwDst, kPcBufwXfb}) {
            CAPTURE(bw);
            // every combination of side effects (kPcHvStore derived from kPcHvSet + kPcBufwBind)
            const uint32_t sides[] = {kPcQuery, kPcEvent, kPcMarker, kPcHvDst, kPcHvSet};
            for (uint32_t m = 1; m < 32; ++m) {
                uint32_t f = kPcRender | bw;
                for (int i = 0; i < 5; ++i)
                    if (m & (1u << i)) f |= sides[i];
                CAPTURE(f);
                const uint32_t side = hv_store(f) & kPcSide;
                if (!side) continue;  // kPcHvSet without a writing pipeline: no side effect, not a conflict (ruling 60: both)
                for (bool ts : {false, true}) {
                    PlaceIn in = frame_in(owner, f | (ts ? kPcTs : 0u));
                    in.conflict = ConflictMode::All;
                    Place p = place_cb(in);
                    const bool event = (side & kPcEvent) != 0;
                    if (!event) {
                        // both cards: one both-card batch; not a conflict category; reasons per side effect
                        CHECK(p.run == Run::Both);
                        CHECK(p.card == kCardBoth);
                        CHECK(p.cf_both);
                        CHECK_FALSE(p.conflict);
                        CHECK_FALSE(p.cf_event);
                        CHECK_FALSE(p.twin);
                        CHECK(p.ts_both == ts);
                        CHECK(category(p, true) == Cat::Both);
                        CHECK(conflict_why(in, p) == 0);
                        CHECK(conflict_both_why(in, p) == side);
                        const uint32_t why = both_why(in, p);
                        CHECK((why & (side == kPcHvDst ? kWhyCfHvDst : kWhyCfAll)) != 0);
                        CHECK((why & (side == kPcHvDst ? kWhyCfAll : kWhyCfHvDst)) == 0);
                        // `both` (81c) runs only the readback-only one on both; `owner` none
                        in.conflict = ConflictMode::Both;
                        CHECK(place_cb(in).run == (side == kPcHvDst ? Run::Both : Run::Owner));
                        in.conflict = ConflictMode::Owner;
                        CHECK(place_cb(in).run == Run::Owner);
                    } else {
                        // events: owner only, a conflict, counted apart (cf_event); its twin on the other card
                        CHECK(p.run == Run::Owner);
                        CHECK(p.card == owner);
                        CHECK(p.conflict);
                        CHECK(p.cf_event);
                        CHECK_FALSE(p.cf_both);
                        CHECK(p.twin);
                        CHECK(category(p, true) == Cat::Conflict);
                        CHECK(conflict_why(in, p) == side);
                        CHECK(conflict_both_why(in, p) == 0);
                        CHECK(both_why(in, p) == 0);
                        // cf_event is only `all`'s: under both / owner the same command buffer is a plain conflict
                        in.conflict = ConflictMode::Both;
                        CHECK_FALSE(place_cb(in).cf_event);
                        CHECK(place_cb(in).conflict);
                    }
                    // exec=both / unanchored change nothing
                    in = frame_in(owner, f | (ts ? kPcTs : 0u));
                    in.conflict = ConflictMode::All;
                    in.exec_both = true;
                    in.unanchored = true;
                    CHECK(place_cb(in).run == (event ? Run::Owner : Run::Both));
                    // a bad twin: both when not single, else pair mode stops (as before)
                    in = frame_in(owner, f | kPcXfer);
                    in.conflict = ConflictMode::All;
                    in.twin_ok = false;
                    p = place_cb(in);
                    if (event) {
                        CHECK(p.off == OffWhy::TwinLost);
                    } else {
                        CHECK(p.run == Run::Both);
                        CHECK(p.off == OffWhy::None);
                    }
                }
            }
        }
        // `all` does not touch what is not a conflict: a side effect without buffer writes stays single (owner), timestamps alone too
        for (uint32_t f : {kPcRender | kPcQuery, kPcRender | kPcHvDst, kPcRender | kPcEvent, kPcTs, kPcRender | kPcHvSet}) {
            PlaceIn in = frame_in(owner, f);
            in.conflict = ConflictMode::All;
            Place p = place_cb(in);
            CHECK(p.run == Run::Owner);
            CHECK_FALSE(p.conflict);
            CHECK_FALSE(p.cf_event);
        }
        // buffer writes without a side effect: both, as before, under every mode
        for (ConflictMode m : {ConflictMode::Owner, ConflictMode::Both, ConflictMode::All}) {
            PlaceIn in = frame_in(owner, kPcRender | kPcBufwBind);
            in.conflict = m;
            CHECK(place_cb(in).run == Run::Both);
            CHECK_FALSE(place_cb(in).cf_both);
        }
        // Loading: everything both under every mode (ruling 81b); an event there is counted
        for (ConflictMode m : {ConflictMode::Owner, ConflictMode::Both, ConflictMode::All}) {
            PlaceIn in = loading_in(kPcRender | kPcBufwBind | kPcEvent);
            in.conflict = m;
            Place p = place_cb(in);
            CHECK(p.run == Run::Both);
            CHECK((both_why(in, p) & kWhyLoadingEvent) != 0);
            CHECK_FALSE(p.cf_event);
        }
    }
}

TEST_CASE("pair: ruling 89d: WDB_PAIR_CONFLICT=owner_big / owner_small place a conflict by its size") {
    // the size rule: timestamps (unless ts=0) and dispatches >= the threshold, or draws >= theirs (each 0 = unused)
    BigRule r;  // defaults: 30 dispatches, draws unused, timestamps required
    CHECK(r.dispatches == 30);
    CHECK(r.draws == 0);
    CHECK(r.ts);
    CHECK(is_big(r, 38, 16, kPcTs | kPcBufwBind));        // M2-DIAG's big list: timestamps and 38-380 dispatches
    CHECK(is_big(r, 380, 128, kPcTs));
    CHECK_FALSE(is_big(r, 20, 31, kPcBufwBind));          // the two mid lists: 20 dispatches, no timestamps
    CHECK_FALSE(is_big(r, 12, 0, kPcTs));                 // the async-compute list: 10-12 dispatches with timestamps
    CHECK_FALSE(is_big(r, 5, 0, kPcTs));                  // the small one
    CHECK_FALSE(is_big(r, 400, 0, kPcBufwBind));          // no timestamps: never big with ts=1
    CHECK(is_big(r, 30, 0, kPcTs));                       // the threshold is inclusive
    CHECK_FALSE(is_big(r, 29, 1000, kPcTs));              // draws do not count while draws=0
    BigRule nots{30, 0, false};
    CHECK(is_big(nots, 40, 0, 0));
    BigRule draws{0, 100, true};
    CHECK_FALSE(is_big(draws, 1000, 99, kPcTs));          // dispatches=0: dispatches never make it big
    CHECK(is_big(draws, 0, 100, kPcTs));
    BigRule none{0, 0, false};
    CHECK_FALSE(is_big(none, 100000, 100000, kPcTs));     // both unused: nothing is big
    CHECK(big_name(r) == "d30w0t1");
    CHECK(big_name(draws) == "d0w100t1");
    CHECK(parse_conflict("owner_big", Pattern{}) == ConflictMode::OwnerBig);
    CHECK(parse_conflict("owner_small", Pattern{}) == ConflictMode::OwnerSmall);
    CHECK_FALSE(parse_conflict("owner-big", Pattern{}));
    CHECK(std::string(to_string(ConflictMode::OwnerBig)) == "owner_big");
    CHECK(std::string(to_string(ConflictMode::OwnerSmall)) == "owner_small");
    CHECK(conflict_sized(ConflictMode::OwnerBig));
    CHECK_FALSE(conflict_sized(ConflictMode::All));

    for (uint8_t owner : {kCardA, kCardB}) {
        CAPTURE(owner);
        const uint32_t sides[] = {kPcQuery, kPcEvent, kPcMarker, kPcHvDst, kPcHvSet};
        for (uint32_t bw : {kPcBufwBind, kPcBufwDst, kPcBufwXfb})
            for (uint32_t m = 1; m < 32; ++m) {
                uint32_t f = kPcRender | bw | kPcTs;
                for (int i = 0; i < 5; ++i)
                    if (m & (1u << i)) f |= sides[i];
                const uint32_t side = hv_store(f) & kPcSide;
                if (!side) continue;
                const bool event = (side & kPcEvent) != 0;
                CAPTURE(f);
                for (ConflictMode mode : {ConflictMode::OwnerBig, ConflictMode::OwnerSmall})
                    for (bool big : {false, true}) {
                        CAPTURE(static_cast<int>(mode));
                        CAPTURE(big);
                        PlaceIn in = frame_in(owner, f);
                        in.conflict = mode;
                        in.big = big;
                        const Place p = place_cb(in);
                        CHECK(p.cf_big == big);
                        CHECK(p.cf_sized == !event);
                        // owner_big: the big one on the owner; owner_small: the small ones on the owner; events always on the owner
                        const bool on_owner = event || (mode == ConflictMode::OwnerBig ? big : !big);
                        if (on_owner) {
                            CHECK(p.run == Run::Owner);
                            CHECK(p.card == owner);
                            CHECK(p.twin);
                            CHECK(p.conflict);
                            CHECK_FALSE(p.cf_both);
                            CHECK(p.cf_event == event);
                            CHECK(category(p, true) == Cat::Conflict);
                            CHECK(conflict_why(in, p) == side);
                            CHECK(both_why(in, p) == 0);
                        } else {
                            // as `all`: one both-card batch, written twice
                            CHECK(p.run == Run::Both);
                            CHECK(p.card == kCardBoth);
                            CHECK(p.cf_both);
                            CHECK_FALSE(p.conflict);
                            CHECK_FALSE(p.cf_event);
                            CHECK(category(p, true) == Cat::Both);
                            CHECK(conflict_both_why(in, p) == side);
                            CHECK((both_why(in, p) & (kWhyCfAll | kWhyCfHvDst)) != 0);
                            // the same command buffer under `all`: both, whatever its size
                            PlaceIn a = in;
                            a.conflict = ConflictMode::All;
                            CHECK(place_cb(a).run == Run::Both);
                        }
                    }
            }
        // not a conflict: the size changes nothing (buffer writes alone on both; a side effect alone single; Loading both)
        for (ConflictMode mode : {ConflictMode::OwnerBig, ConflictMode::OwnerSmall})
            for (bool big : {false, true}) {
                PlaceIn in = frame_in(owner, kPcRender | kPcBufwBind | kPcTs);
                in.conflict = mode;
                in.big = big;
                CHECK(place_cb(in).run == Run::Both);
                CHECK_FALSE(place_cb(in).cf_sized);
                in = frame_in(owner, kPcRender | kPcQuery);
                in.conflict = mode;
                in.big = big;
                CHECK(place_cb(in).run == Run::Owner);
                CHECK_FALSE(place_cb(in).conflict);
                in = loading_in(kPcRender | kPcBufwBind | kPcQuery | kPcTs);
                in.conflict = mode;
                in.big = big;
                CHECK(place_cb(in).run == Run::Both);
                CHECK_FALSE(place_cb(in).cf_sized);
            }
    }
}

TEST_CASE("pair: round 5: a list that builds, updates or copies an acceleration structure is never owner-only") {
    // every conflict setting, both owners, the list with or without a writing pipeline, a timestamp, each side effect but events, big or not
    const ConflictMode modes[] = {ConflictMode::Owner, ConflictMode::Both, ConflictMode::All, ConflictMode::OwnerBig, ConflictMode::OwnerSmall};
    const uint32_t extras[] = {0u,
                               kPcXfer,
                               kPcBufwBind | kPcRender,
                               kPcBufwBind | kPcTs,
                               kPcQuery,
                               kPcQuery | kPcBufwBind | kPcTs,
                               kPcHvDst,
                               kPcHvDst | kPcBufwDst,
                               kPcHvSet | kPcBufwBind,
                               kPcMarker | kPcBufwBind | kPcTs,
                               kPcTs};
    int moved = 0, held = 0;
    for (ConflictMode mode : modes)
        for (uint8_t owner : {kCardA, kCardB})
            for (uint32_t x : extras)
                for (bool big : {false, true})
                    for (bool twin_ok : {true, false}) {
                        CAPTURE(static_cast<int>(mode));
                        CAPTURE(owner);
                        CAPTURE(x);
                        CAPTURE(big);
                        PlaceIn in = frame_in(owner, kPcAccel | x);
                        in.conflict = mode;
                        in.big = big;
                        in.twin_ok = twin_ok;
                        const Place p = place_cb(in);
                        CHECK(p.run == Run::Both);
                        CHECK(p.card == kCardBoth);
                        CHECK(p.off == OffWhy::None);
                        CHECK(p.accel);
                        CHECK_FALSE(p.twin);
                        CHECK_FALSE(p.conflict);
                        CHECK(p.ts_both == ((x & kPcTs) != 0));
                        CHECK(p.cf_both == ((hv_store(x) & kPcSide) != 0));  // its side effects are written by both cards
                        CHECK((both_why(in, p) & kWhyAccel) != 0);
                        CHECK(category(p, false) == Cat::Both);
                        // without the rule: what placed it on one card (owner + twin, a conflict, the size rule) is counted as moved
                        PlaceIn plain = in;
                        plain.flags = x;
                        const Place q = place_cb(plain);
                        CHECK(p.accel_moved == (q.run != Run::Both || q.off != OffWhy::None));
                        (p.accel_moved ? moved : held)++;
                    }
    CHECK(moved > 0);  // the rule did not already hold: e.g. a list with only builds and barriers was owner + twin (and the build is not in the twin)
    CHECK(held > 0);   // ... and for a buffer-writing list without a side effect it did
    // the pure build list (no pipeline, no side effect): before round 5 owner + twin; now both
    {
        PlaceIn in = frame_in(kCardB, kPcAccel | kPcXfer);
        in.conflict = ConflictMode::OwnerBig;
        const Place p = place_cb(in);
        CHECK(p.run == Run::Both);
        CHECK(p.accel_moved);
        in.flags = kPcXfer;
        CHECK(place_cb(in).run == Run::Owner);
    }
    // owner_big's big conflict with a build: both (the size rule does not apply to it)
    {
        PlaceIn in = frame_in(kCardA, kPcAccel | kPcBufwBind | kPcTs | kPcHvDst);
        in.conflict = ConflictMode::OwnerBig;
        in.big = true;
        CHECK(place_cb(in).run == Run::Both);
        in.flags &= ~kPcAccel;
        CHECK(place_cb(in).run == Run::Owner);  // (without it: the size rule's owner-only list)
    }
    // with an event: neither placement is safe: pair mode stops (AccelEvent)
    for (ConflictMode mode : modes) {
        PlaceIn in = frame_in(kCardB, kPcAccel | kPcEvent | kPcBufwBind);
        in.conflict = mode;
        const Place p = place_cb(in);
        CHECK(p.off == OffWhy::AccelEvent);
        CHECK(p.card == kCardA);
        CHECK(std::string(to_string(p.off)) == "accel_event");
    }
    // Loading: both cards, as everything (not counted as accel); exec=both: both; unknown: pair mode stops as before
    CHECK(place_cb(loading_in(kPcAccel)).run == Run::Both);
    {
        PlaceIn in = frame_in(kCardA, kPcAccel);
        in.exec_both = true;
        CHECK(place_cb(in).run == Run::Both);
        in.known = false;
        CHECK(place_cb(in).off == OffWhy::UnknownCb);
    }
}

TEST_CASE("pair: round 5: WDB_PAIR_ONECARD=solo puts everything on the owner after Loading, no twin") {
    const uint32_t flags[] = {0u, kPcXfer, kPcBufwBind | kPcRender, kPcBufwBind | kPcTs, kPcQuery | kPcBufwBind, kPcHvDst | kPcBufwDst,
                              kPcEvent | kPcBufwBind, kPcAccel, kPcAccel | kPcEvent, kPcTs};
    for (uint8_t owner : {kCardA, kCardB})
        for (uint32_t f : flags)
            for (ConflictMode mode : {ConflictMode::Both, ConflictMode::All, ConflictMode::OwnerBig}) {
                CAPTURE(owner);
                CAPTURE(f);
                PlaceIn in = frame_in(owner, f);
                in.solo = true;
                in.conflict = mode;
                const Place p = place_cb(in);
                CHECK(p.run == Run::Owner);
                CHECK(p.card == owner);
                CHECK_FALSE(p.twin);
                CHECK(p.solo);
                CHECK(p.off == OffWhy::None);
                CHECK(category(p, false) == Cat::Owner);
            }
    // Loading stays on both cards; an unknown list still stops pair mode
    PlaceIn l = loading_in(kPcBufwBind);
    l.solo = true;
    CHECK(place_cb(l).run == Run::Both);
    PlaceIn u = frame_in(kCardB, 0);
    u.solo = true;
    u.known = false;
    CHECK(place_cb(u).off == OffWhy::UnknownCb);
    // the pattern decides: b and a are one-card patterns, ab and aab are not
    CHECK_FALSE(pattern_uses_both(*wdb::mirror::afr::parse_pattern("b")));
    CHECK_FALSE(pattern_uses_both(*wdb::mirror::afr::parse_pattern("a")));
    CHECK(pattern_uses_both(*wdb::mirror::afr::parse_pattern("ab")));
    CHECK(pattern_uses_both(*wdb::mirror::afr::parse_pattern("aab")));
}

// ---- round 6 (M5-REVIEW F1, F2, F4, F9) --------------------------------------------------------------------------------------------
TEST_CASE("pair: round 6 F1: once pair mode is off the batches go to a card that has everything, or nowhere") {
    const auto ab = *wdb::mirror::afr::parse_pattern("ab");
    const auto aab = *wdb::mirror::afr::parse_pattern("aab");
    const auto b = *wdb::mirror::afr::parse_pattern("b");
    const auto a = *wdb::mirror::afr::parse_pattern("a");
    // not fatal (refused at entry, or DRY: card B executed nothing): card A, as before
    for (const auto* p : {&ab, &aab, &b, &a})
        for (bool dry : {false, true})
            for (bool drv : {false, true}) {
                OffRoute r = off_route(*p, false, dry, drv, false);
                CHECK(r.card == kCardA);
                CHECK_FALSE(r.drop_cbs);
                r = off_route(*p, true, true, drv, false);  // fatal under DRY cannot happen (stop_pair keeps it off), but: A
                CHECK(r.card == kCardA);
                CHECK_FALSE(r.drop_cbs);
            }
    // two-card patterns: card A ran every buffer writer and every structure list: card A, as before
    for (const auto* p : {&ab, &aab})
        for (bool drv : {false, true}) {
            const OffRoute r = off_route(*p, true, false, drv, false);
            CHECK(r.card == kCardA);
            CHECK_FALSE(r.drop_cbs);
        }
    // pattern b: card B keeps the work while the driver is healthy (a layer-made stop); after a driver-side loss nothing runs
    {
        OffRoute r = off_route(b, true, false, true, false);
        CHECK(r.card == kCardB);
        CHECK_FALSE(r.drop_cbs);
        CHECK(std::string(route_name(r)) == "b");
        r = off_route(b, true, false, false, false);
        CHECK(r.drop_cbs);
        CHECK(r.card == kCardA);  // (the carrier of the waits, signals and fence)
        CHECK(std::string(route_name(r)) == "none");
    }
    // pattern a: card A ran everything
    CHECK(off_route(a, true, false, true, false).card == kCardA);
    CHECK_FALSE(off_route(a, true, false, false, false).drop_cbs);
    // the negative control: card A as before round 6
    CHECK(off_route(b, true, false, true, true).card == kCardA);
    CHECK_FALSE(off_route(b, true, false, false, true).drop_cbs);
}

TEST_CASE("pair: round 6 F2: with ray tracing shown no buffer-writing list runs on one card (outside solo)") {
    const ConflictMode modes[] = {ConflictMode::Owner, ConflictMode::Both, ConflictMode::All, ConflictMode::OwnerBig, ConflictMode::OwnerSmall};
    const uint32_t bufw[] = {kPcBufwBind, kPcBufwDst, kPcBufwXfb};
    const uint32_t extras[] = {0u, kPcTs, kPcQuery, kPcQuery | kPcTs, kPcHvDst, kPcMarker, kPcHvSet, kPcXfer, kPcQuery | kPcXfer, kPcRender};
    int moved = 0, held = 0;
    for (ConflictMode mode : modes)
        for (uint8_t owner : {kCardA, kCardB})
            for (uint32_t w : bufw)
                for (uint32_t x : extras)
                    for (bool big : {false, true})
                        for (bool twin_ok : {true, false}) {
                            CAPTURE(static_cast<int>(mode));
                            CAPTURE(owner);
                            CAPTURE(w | x);
                            CAPTURE(big);
                            PlaceIn in = frame_in(owner, w | x);
                            in.conflict = mode;
                            in.big = big;
                            in.twin_ok = twin_ok;
                            in.rt = true;
                            const Place p = place_cb(in);
                            CHECK(p.run == Run::Both);
                            CHECK(p.card == kCardBoth);
                            CHECK(p.off == OffWhy::None);
                            CHECK_FALSE(p.twin);
                            CHECK_FALSE(p.conflict);
                            PlaceIn plain = in;
                            plain.rt = false;
                            const Place q = place_cb(plain);
                            CHECK(p.rt_moved == (q.run != Run::Both || q.off != OffWhy::None));
                            if (p.rt_moved) {
                                CHECK(p.cf_both == ((hv_store(w | x) & kPcSide) != 0));
                                CHECK((both_why(in, p) & kWhyRt) != 0);
                            }
                            (p.rt_moved ? moved : held)++;
                        }
    CHECK(moved > 0);  // owner_big's big conflict, owner's conflicts, both's query conflicts: one card without the rule
    CHECK(held > 0);
    // the case of the gate: owner_big's big conflict without a structure build (cf_big_owner=2 in drybrt1): both cards now
    {
        PlaceIn in = frame_in(kCardB, kPcBufwBind | kPcTs | kPcQuery);
        in.conflict = ConflictMode::OwnerBig;
        in.big = true;
        CHECK(place_cb(in).run == Run::Owner);  // ray tracing hidden: the size rule
        in.rt = true;
        const Place p = place_cb(in);
        CHECK(p.run == Run::Both);
        CHECK(p.rt_moved);
        in.no_rt_rule = true;  // the negative control
        CHECK(place_cb(in).run == Run::Owner);
    }
    // a buffer writer with an event: neither placement is safe: pair mode stops
    for (ConflictMode mode : modes) {
        PlaceIn in = frame_in(kCardB, kPcBufwBind | kPcEvent);
        in.conflict = mode;
        in.rt = true;
        const Place p = place_cb(in);
        CHECK(p.off == OffWhy::RtBufwEvent);
        CHECK(std::string(to_string(p.off)) == "rt_bufw_event");
    }
    // not a buffer writer: unchanged (an image-only list on its owner, a twin for its transfers)
    for (uint32_t f : {0u, kPcRender, kPcXfer, kPcQuery, kPcTs, kPcEvent | kPcRender}) {
        PlaceIn in = frame_in(kCardB, f);
        const Place q = place_cb(in);
        in.rt = true;
        const Place p = place_cb(in);
        CHECK(p.run == q.run);
        CHECK(p.card == q.card);
        CHECK(p.off == q.off);
        CHECK_FALSE(p.rt_moved);
    }
    // solo (one card executes everything) and Loading: unchanged
    {
        PlaceIn in = frame_in(kCardB, kPcBufwBind | kPcQuery);
        in.rt = true;
        in.solo = true;
        const Place p = place_cb(in);
        CHECK(p.run == Run::Owner);
        CHECK(p.card == kCardB);
        CHECK_FALSE(p.rt_moved);
        PlaceIn l = loading_in(kPcBufwBind | kPcEvent);
        l.rt = true;
        CHECK(place_cb(l).run == Run::Both);
        CHECK(place_cb(l).off == OffWhy::None);
    }
}

TEST_CASE("pair: round 6 F4 / F9: a list that writes a structure, scratch or serialization into shared memory never runs on both cards") {
    // every placement that runs it on both cards stops pair mode instead
    for (ConflictMode mode : {ConflictMode::Both, ConflictMode::All, ConflictMode::OwnerBig})
        for (uint8_t owner : {kCardA, kCardB})
            for (uint32_t x : {0u, kPcXfer, kPcBufwBind, kPcQuery, kPcTs}) {
                CAPTURE(x);
                PlaceIn in = frame_in(owner, kPcAccel | kPcAccelHv | x);
                in.conflict = mode;
                const Place p = place_cb(in);
                CHECK(p.off == OffWhy::AccelShared);
                CHECK(p.run == Run::Owner);
                CHECK(p.card == kCardA);
                CHECK(std::string(to_string(p.off)) == "accel_shared");
                in.no_hv_rule = true;  // the negative control: both cards build into one object
                CHECK(place_cb(in).run == Run::Both);
            }
    // Loading and exec=both: both cards, so it stops too
    CHECK(place_cb(loading_in(kPcAccel | kPcAccelHv)).off == OffWhy::AccelShared);
    {
        PlaceIn in = frame_in(kCardA, kPcAccel | kPcAccelHv);
        in.exec_both = true;
        CHECK(place_cb(in).off == OffWhy::AccelShared);
    }
    // on one card (solo) it is harmless: one writer
    {
        PlaceIn in = frame_in(kCardB, kPcAccel | kPcAccelHv);
        in.solo = true;
        const Place p = place_cb(in);
        CHECK(p.off == OffWhy::None);
        CHECK(p.card == kCardB);
    }
    // an event stops it first as round 5 said (AccelEvent); unknown as before
    CHECK(place_cb(frame_in(kCardB, kPcAccel | kPcAccelHv | kPcEvent)).off == OffWhy::AccelEvent);
    {
        PlaceIn in = frame_in(kCardB, kPcAccel | kPcAccelHv);
        in.known = false;
        CHECK(place_cb(in).off == OffWhy::UnknownCb);
    }
}

// ---- stage 0 (SUBLIST-DESIGN.md 8): the per-command class model, ray-tracing reflection -----------------------------------------------
#include "smoke_bda.comp.spv.h"
#include "smoke_rect.frag.spv.h"
#include "smoke_split.rchit.spv.h"
#include "smoke_split.rgen.spv.h"
#include "smoke_split.rmiss.spv.h"
#include "smoke_split_bw.rgen.spv.h"
#include "smoke_split_rq.comp.spv.h"
#include "smoke_split_w.comp.spv.h"
#include "smoke_split_w.frag.spv.h"

namespace {
CmdOut cls_of(CKind k, bool known = true, bool writes = false, bool hv = false, bool xfb = false, bool cond = false) {
    CmdIn in;
    in.kind = k;
    in.pipe_known = known;
    in.pipe_writes = writes;
    in.dst_hv = hv;
    in.xfb = xfb;
    in.cond = cond;
    return cmd_class(in);
}
}  // namespace

TEST_CASE("pair: stage 0: the class of each command (SUBLIST-DESIGN.md 4.1)") {
    // draws, dispatches, traces: the bound pipeline's reflection; unknown = BOTH (undecided)
    for (CKind k : {CKind::Draw, CKind::Dispatch, CKind::Trace}) {
        CHECK(cls_of(k, true, false).cls == CCls::Owner);
        CHECK(cls_of(k, true, true).cls == CCls::Both);
        CHECK(cls_of(k, true, true).bufw);
        const CmdOut u = cls_of(k, false, false);
        CHECK(u.cls == CCls::Both);
        CHECK(u.undecided);
        // the application's conditional rendering forces an image-only command to BOTH (one predicate per stream), counted
        const CmdOut f = cls_of(k, true, false, false, false, true);
        CHECK(f.cls == CCls::Both);
        CHECK(f.forced);
        CHECK(f.work);
    }
    // transform feedback: draws write buffers
    CHECK(cls_of(CKind::Draw, true, false, false, true).cls == CCls::Both);
    CHECK(cls_of(CKind::Dispatch, true, false, false, true).cls == CCls::Owner);  // (xfb is a draw matter)
    // transfers: into a device-local buffer BOTH, into host-visible memory OWNER (a readback), into an image OWNER
    CHECK(cls_of(CKind::XferBuf, true, false, false).cls == CCls::Both);
    CHECK(cls_of(CKind::XferBuf, true, false, true).cls == CCls::Owner);
    CHECK(cls_of(CKind::XferBuf, true, false, true).side);
    CHECK(cls_of(CKind::I2B, true, false, false).cls == CCls::Both);
    CHECK(cls_of(CKind::I2B, true, false, true).cls == CCls::Owner);
    CHECK(cls_of(CKind::XferImg).cls == CCls::Owner);
    CHECK(cls_of(CKind::XferImg, true, false, true).cls == CCls::Owner);
    CHECK(cls_of(CKind::ClearAtt).cls == CCls::Owner);
    // queries, timestamps, query-result copies, property writes: OWNER points (no span change)
    for (CKind k : {CKind::Ts, CKind::Query, CKind::QueryCopy, CKind::AccelProps}) {
        const CmdOut o = cls_of(k);
        CHECK(o.cls == CCls::Owner);
        CHECK(o.side);
        CHECK_FALSE(o.work);
        CHECK(o.span == 0);
    }
    CHECK(cls_of(CKind::Marker, true, false, true).cls == CCls::Owner);
    CHECK(cls_of(CKind::Marker, true, false, false).cls == CCls::Both);
    // every structure build, update and copy: BOTH
    for (CKind k : {CKind::AccelBuild, CKind::AccelCopy}) {
        const CmdOut o = cls_of(k);
        CHECK(o.cls == CCls::Both);
        CHECK(o.accel);
        CHECK(o.span == (2 | kSpanAccel));
    }
    // a secondary: undecided, BOTH
    CHECK(cls_of(CKind::ExecSec).cls == CCls::Both);
    CHECK(cls_of(CKind::ExecSec).undecided);
    // span keys
    CHECK(cls_of(CKind::Trace, true, false).span == (1 | kSpanTrace));
    CHECK(cls_of(CKind::Dispatch, true, true).span == 2);
    CHECK(invert(CCls::Owner) == CCls::Both);
    CHECK(invert(CCls::Both) == CCls::Owner);
    CHECK(invert(CCls::None) == CCls::None);
}

TEST_CASE("pair: stage 0: class changes and SEGTIME's stamps over a list") {
    SegState s;
    auto step = [&](CmdOut o, CKind k, bool rp = false, bool q = false) { return s.step(o, k, rp, q, false); };
    const CmdOut img = cls_of(CKind::Draw, true, false), bw = cls_of(CKind::Dispatch, true, true), ts = cls_of(CKind::Ts),
                 build = cls_of(CKind::AccelBuild), tr = cls_of(CKind::Trace, true, false);
    CHECK(step(bw, CKind::Dispatch) == 0);  // the first work opens the first span: no stamp
    CHECK(step(bw, CKind::Dispatch) == 0);
    CHECK(step(ts, CKind::Ts) == 0);         // a point never ends a span
    CHECK(step(img, CKind::Draw, true) == 2);  // BOTH -> OWNER: the BOTH span ends here (inside a render pass)
    CHECK(step(img, CKind::Draw, true, true) == 0);
    CHECK(step(bw, CKind::Draw, true, true) == 1);  // OWNER -> BOTH inside a render pass and an active query
    CHECK(step(build, CKind::AccelBuild) == 2);     // BOTH plain -> BOTH structure work: same class, a new span (build time apart)
    CHECK(step(tr, CKind::Trace) == (2 | kSpanAccel));
    CHECK(s.changes == 3);        // BOTH->OWNER, OWNER->BOTH, BOTH->OWNER (the trace); the build is BOTH like the dispatch before it
    CHECK(s.key_changes == 4);
    CHECK(s.changes_any == 3);    // points included: the timestamp (OWNER) moves the BOTH -> OWNER change forward, it does not add one
    CHECK(s.in_render_changes == 2);
    CHECK(s.in_query_changes == 1);
    CHECK(s.runs[1] == 2);
    CHECK(s.runs[2] == 2);
    CHECK(s.n[static_cast<size_t>(CKind::Dispatch)][2] == 2);
    CHECK(s.n[static_cast<size_t>(CKind::Draw)][1] == 2);
    CHECK(s.n[static_cast<size_t>(CKind::Draw)][2] == 1);
    CHECK(s.cur == (1 | kSpanTrace));
    // the negative control's counters: an OWNER buffer writer, a BOTH side effect
    SegState w;
    CmdOut x = bw;
    x.cls = invert(x.cls);
    w.step(x, CKind::Dispatch, false, false, false);
    CmdOut y = ts;
    y.cls = invert(y.cls);
    w.step(y, CKind::Ts, false, false, false);
    CHECK(w.bufw_owner == 1);
    CHECK(w.side_both == 1);
    s.reset();
    CHECK(s.cur == 0);
    CHECK(s.changes == 0);
}

TEST_CASE("pair: stage 0: ray-tracing stages are reflected; an image-only pipeline does not write a buffer") {
    auto w = [](const uint32_t* p, size_t bytes) { return module_may_write_buffer(p, bytes); };
    CHECK_FALSE(w(smoke_split_rgen_spv, sizeof smoke_split_rgen_spv));    // traceRay + imageStore
    CHECK_FALSE(w(smoke_split_rmiss_spv, sizeof smoke_split_rmiss_spv));  // payload only
    CHECK_FALSE(w(smoke_split_rchit_spv, sizeof smoke_split_rchit_spv));
    CHECK(w(smoke_split_bw_rgen_spv, sizeof smoke_split_bw_rgen_spv));    // a storage-buffer store
    CHECK_FALSE(w(smoke_split_rq_comp_spv, sizeof smoke_split_rq_comp_spv));  // ray query, image store
    CHECK(w(smoke_split_w_comp_spv, sizeof smoke_split_w_comp_spv));
    CHECK(w(smoke_split_w_frag_spv, sizeof smoke_split_w_frag_spv));
    CHECK_FALSE(w(smoke_rect_frag_spv, sizeof smoke_rect_frag_spv));
    CHECK(w(smoke_bda_comp_spv, sizeof smoke_bda_comp_spv));              // a store through a device address
    // a store into the shader record (ShaderRecordBufferKHR): GLSL forbids it, a module may still do it. Made from smoke_bda.comp by
    // turning its PhysicalStorageBuffer pointer types into ShaderRecordBufferKHR ones (only the stores_class tracking is exercised)
    std::vector<uint32_t> m(smoke_bda_comp_spv, smoke_bda_comp_spv + sizeof smoke_bda_comp_spv / 4);
    size_t patched = 0;
    for (size_t i = 5; i < m.size();) {
        const uint32_t wc = m[i] >> 16, op = m[i] & 0xffffu;
        if (wc == 0) break;
        if ((op == 32 || op == 39) && wc >= 3 && m[i + 2] == wdb::mirror::spirv::kScPhysicalStorageBuffer) {
            m[i + 2] = wdb::mirror::spirv::kScShaderRecordBufferKHR;
            ++patched;
        }
        i += wc;
    }
    REQUIRE(patched > 0);
    CHECK_FALSE(wdb::mirror::spirv::stores_physical(m.data(), m.size()));
    CHECK(wdb::mirror::spirv::stores_class(m.data(), m.size(), wdb::mirror::spirv::kScShaderRecordBufferKHR));
    CHECK_FALSE(wdb::mirror::spirv::stores_class(smoke_bda_comp_spv, sizeof smoke_bda_comp_spv / 4, wdb::mirror::spirv::kScShaderRecordBufferKHR));
    // unparsable: writing (the safe side)
    const uint32_t junk[3] = {1, 2, 3};
    CHECK(w(junk, sizeof junk));
}

// ---- round 9 (REVIEW10B R10B-L1): the interlock between the driver's RADV_PAIR_XSYNC switch and WDB_PAIR_XWAIT -------------------------
TEST_CASE("pair: round 9 interlock: the driver's switch forces WDB_PAIR_XWAIT on; an explicit 0 with card B executing stops pair mode") {
    auto dec = [](bool xsync, bool set, bool knob, bool b_exec) {
        XwaitIn in;
        in.xsync = xsync;
        in.knob_set = set;
        in.knob = knob;
        in.card_b_may_execute = b_exec;
        return xwait_decision(in);
    };
    SUBCASE("switch off: the knob as set, default off, never forced, never a stop") {
        for (bool b : {false, true}) {
            XwaitOut o = dec(false, false, false, b);
            CHECK(!o.xwait); CHECK(!o.forced); CHECK(!o.stop); CHECK(std::string(o.why) == "default");
            o = dec(false, true, true, b);
            CHECK(o.xwait); CHECK(!o.forced); CHECK(!o.stop); CHECK(std::string(o.why) == "knob");
            o = dec(false, true, false, b);
            CHECK(!o.xwait); CHECK(!o.stop); CHECK(std::string(o.why) == "knob");
        }
    }
    SUBCASE("switch on, knob unset: forced on (card B executing or not)") {
        for (bool b : {false, true}) {
            const XwaitOut o = dec(true, false, false, b);
            CHECK(o.xwait); CHECK(o.forced); CHECK(!o.stop); CHECK(std::string(o.why) == "forced_xsync");
        }
    }
    SUBCASE("switch on, WDB_PAIR_XWAIT=1: on, not 'forced'") {
        const XwaitOut o = dec(true, true, true, true);
        CHECK(o.xwait); CHECK(!o.forced); CHECK(!o.stop);
    }
    SUBCASE("switch on, WDB_PAIR_XWAIT=0 explicitly, card B may execute: pair mode stops (never a silent mix)") {
        const XwaitOut o = dec(true, true, false, true);
        CHECK(o.stop); CHECK(!o.xwait); CHECK(std::string(o.why) == "refused_xsync");
    }
    SUBCASE("switch on, WDB_PAIR_XWAIT=0 explicitly, DRY (card B executes nothing): kept, the control measurement") {
        const XwaitOut o = dec(true, true, false, false);
        CHECK(!o.stop); CHECK(!o.xwait); CHECK(std::string(o.why) == "knob_off_card_b_idle");
    }
    SUBCASE("the reason's name") {
        CHECK(std::string(to_string(Reason::XsyncNoXwait)) == "xsync_no_xwait");
        CHECK(std::string(to_string(XsyncSrc::Driver)) == "driver");
        CHECK(std::string(to_string(XsyncSrc::Env)) == "env");
    }
    SUBCASE("RADV_PAIR_XSYNC as the driver parses it (a spec-4 driver: the environment is the switch)") {
        CHECK(xsync_env_on("1"));
        CHECK(xsync_env_on("true"));
        CHECK(!xsync_env_on(nullptr));
        CHECK(!xsync_env_on(""));
        CHECK(!xsync_env_on("0"));
        CHECK(!xsync_env_on("false"));
        CHECK(!xsync_env_on("uptr"));
        CHECK(!xsync_env_on("udma"));
        CHECK(!xsync_env_on("TRUE"));  // the driver refuses it (only 1 / true): the switch stays off
    }
    SUBCASE("the entry decision itself does not read the switch (a healthy spec-5 snapshot with xsync=true is still Ok there)") {
        EntryIn e;
        e.has_ext = e.has_entry = true;
        e.info = healthy();
        e.info.spec = 5;
        e.info.xsync = true;
        CHECK(entry_decision(e) == Reason::Ok);
    }
}

// ---- round 10: sub-list stage 1 (M9-SPLIT.md; WDB_PAIR_SPLIT=1) ----------------------------------------------------------------------
TEST_CASE("pair: round 10: when the layer hands classes (spec 6, the entry points, the driver's support; DRY hands them, sends no owner)") {
    SplitEntry e;
    CHECK(split_state(e) == SplitState::Off);  // the knob off: nothing of round 10 runs
    e.knob = true;
    CHECK(split_state(e) == SplitState::NotPaired);
    e.paired = true;
    e.spec = 5;
    e.entries = e.supported = true;
    CHECK(split_state(e) == SplitState::OldSpec);  // INTERFACE.md 2.9: check specVersion >= 6
    e.spec = 6;
    e.entries = false;
    CHECK(split_state(e) == SplitState::NoEntry);
    e.entries = true;
    e.supported = false;
    CHECK(split_state(e) == SplitState::Unsupported);
    e.supported = true;
    CHECK(split_state(e) == SplitState::On);
    CHECK(split_active(SplitState::On));
    e.dry = true;
    CHECK(split_state(e) == SplitState::Dry);
    CHECK(split_active(SplitState::Dry));
    for (SplitState s : {SplitState::Off, SplitState::OldSpec, SplitState::NoEntry, SplitState::Unsupported, SplitState::NotPaired}) CHECK_FALSE(split_active(s));
    CHECK(std::string(to_string(SplitState::Dry)) == "on_dry");
}

TEST_CASE("pair: round 10: the classes handed to the driver") {
    // pipelines: OWNER only when neither reflection says it may write a buffer; the negative control inverts
    CHECK(split_pipe_class(false, false) == VK_PAIR_CLASS_OWNER_WDB);
    CHECK(split_pipe_class(true, false) == VK_PAIR_CLASS_BOTH_WDB);
    CHECK(split_pipe_class(false, true) == VK_PAIR_CLASS_BOTH_WDB);
    CHECK(split_pipe_class(true, true) == VK_PAIR_CLASS_OWNER_WDB);
    // non-pipeline commands
    CHECK(split_npc(CKind::XferBuf, false, true) == CCls::Both);   // into a buffer the GPU keeps
    CHECK(split_npc(CKind::XferBuf, true, false) == CCls::Owner);  // a readback: one writer
    CHECK(split_npc(CKind::I2B, false, false) == CCls::Both);
    CHECK(split_npc(CKind::I2B, true, false) == CCls::Owner);
    CHECK(split_npc(CKind::Marker, false, false) == CCls::Both);
    CHECK(split_npc(CKind::Marker, true, false) == CCls::Owner);
    CHECK(split_npc(CKind::XferImg, false, true) == CCls::Both);    // an upload the twin would replay: the other card needs it
    CHECK(split_npc(CKind::XferImg, false, false) == CCls::Owner);  // a swapchain image (or inside a render scope): this frame's
    CHECK(split_npc(CKind::XferImg, true, false) == CCls::Owner);   // an image in host-visible memory: one writer
    CHECK(split_npc(CKind::ClearAtt, false, false) == CCls::Owner);
    for (CKind k : {CKind::Ts, CKind::Query, CKind::QueryCopy}) CHECK(split_npc(k, false, false) == CCls::Owner);
    for (CKind k : {CKind::AccelBuild, CKind::AccelCopy, CKind::AccelProps}) CHECK(split_npc(k, false, false) == CCls::Both);  // the floor
    for (CKind k : {CKind::Draw, CKind::Dispatch, CKind::Trace, CKind::ExecSec, CKind::None}) CHECK(split_npc(k, false, true) == CCls::None);
    CHECK(split_wire(CCls::Owner, false) == VK_PAIR_CLASS_OWNER_WDB);
    CHECK(split_wire(CCls::Both, false) == VK_PAIR_CLASS_BOTH_WDB);
    CHECK(split_wire(CCls::Owner, true) == VK_PAIR_CLASS_BOTH_WDB);
    CHECK(split_wire(CCls::Both, true) == VK_PAIR_CLASS_OWNER_WDB);
    // every buffer write the stage-0 model calls BOTH stays BOTH (never handed OWNER without the control)
    for (int k = 1; k < static_cast<int>(CKind::kCount); ++k)
        for (int hv = 0; hv < 2; ++hv)
            for (int tw = 0; tw < 2; ++tw) {
                CmdIn in;
                in.kind = static_cast<CKind>(k);
                in.dst_hv = hv != 0;
                in.pipe_known = true;
                const CmdOut o = cmd_class(in);
                const CCls c = split_npc(in.kind, hv != 0, tw != 0);
                if (c == CCls::None) continue;
                if (o.bufw || o.accel) CHECK(c == CCls::Both);
                if (o.side && in.kind != CKind::AccelProps) CHECK(c == CCls::Owner);
            }
}

TEST_CASE("pair: round 10: which lists run split") {
    SplitIn in;
    in.phase = Phase::Frame;
    in.run = Run::Both;
    in.info = in.drv_split = true;
    CHECK(split_decide(in) == SplitWhy::Split);
    SplitIn x = in;
    x.phase = Phase::Loading;
    CHECK(split_decide(x) == SplitWhy::Loading);
    x = in;
    x.run = Run::Owner;
    CHECK(split_decide(x) == SplitWhy::NotBoth);
    x = in;
    x.off = OffWhy::AccelShared;
    CHECK(split_decide(x) == SplitWhy::NotBoth);
    x = in;
    x.known = false;
    CHECK(split_decide(x) == SplitWhy::Unknown);
    x = in;
    x.flags = kPcUnknown;
    CHECK(split_decide(x) == SplitWhy::Unknown);
    x = in;
    x.exec_both = true;
    CHECK(split_decide(x) == SplitWhy::ExecBoth);
    x = in;
    x.unanchored = true;
    CHECK(split_decide(x) == SplitWhy::Unanchored);
    x = in;
    x.flags = kPcEvent;
    CHECK(split_decide(x) == SplitWhy::Event);
    x = in;
    x.flags = kPcGpuWait;
    CHECK(split_decide(x) == SplitWhy::GpuWait);
    x = in;
    x.flags = kPcAccel;
    CHECK(split_decide(x) == SplitWhy::Accel);
    x.rt_lists = true;
    CHECK(split_decide(x) == SplitWhy::Split);
    x = in;
    x.trace = true;
    CHECK(split_decide(x) == SplitWhy::Accel);
    x = in;
    x.info = false;
    CHECK(split_decide(x) == SplitWhy::NoInfo);
    x = in;
    x.drv_split = false;
    CHECK(split_decide(x) == SplitWhy::Driver);
    // a conflict under `all` (buffer writes and a readback / timestamps) is split
    x = in;
    x.flags = kPcBufwBind | kPcHvDst | kPcTs | kPcQuery;
    CHECK(split_decide(x) == SplitWhy::Split);
}

TEST_CASE("pair: round 10: split and whole command buffers never share a driver batch; without the knob the runs are unchanged") {
    auto both = [](bool split) {
        CbIn c;
        c.place.run = Run::Both;
        c.place.card = kCardBoth;
        c.place.split = split;
        return c;
    };
    std::vector<CbIn> v{both(false), both(false), both(false)};
    CHECK(shape_of(plan_batch(v, false, false)) == "X3");
    v = {both(true), both(true), both(false), both(true)};
    const std::vector<DBatch> d = plan_batch(v, true, true);
    CHECK(shape_of(d) == "W,X2,X1,X1");
    CHECK(d[1].first == 0);
    CHECK(d[1].count == 2);
    CHECK(d[2].first == 2);
    CHECK(d[3].first == 3);
    CHECK(d.back().signals);
}

TEST_CASE("pair: round 11 (R11-F2): a write into a buffer the layer does not know is BOTH, never OWNER") {
    // unknown or unbound destination (or the info structure missing): BOTH whatever dst_hv says
    CHECK(split_npc(CKind::XferBuf, true, false, true) == CCls::Both);
    CHECK(split_npc(CKind::I2B, true, false, true) == CCls::Both);
    CHECK(split_npc(CKind::Marker, true, false, true) == CCls::Both);
    CHECK(split_npc(CKind::XferImg, true, false, true) == CCls::Both);
    CHECK(split_npc(CKind::XferImg, false, false, true) == CCls::Both);
    // a KNOWN host-visible destination stays OWNER (a readback)
    CHECK(split_npc(CKind::XferBuf, true, false, false) == CCls::Owner);
    CHECK(split_npc(CKind::I2B, true, false) == CCls::Owner);
    // queries and timestamps are not destinations: unchanged (OWNER: one class for a query's life)
    CHECK(split_npc(CKind::QueryCopy, true, false, true) == CCls::Owner);
    CHECK(split_npc(CKind::Ts, false, false, true) == CCls::Owner);
}

TEST_CASE("pair: round 11 (R11-F1): the query-pool rule (one class per pool)") {
    constexpr uint32_t kQpKnown = 1, kQpTs = 2;  // (pair_state.h)
    // never seen at a vkEndCommandBuffer: blocks
    CHECK(qp_blocks_split(kQpKnown, 5));
    // first seen in frame f: blocks in f and f + 1, not from f + 2
    const uint32_t v = kQpKnown | qp_seen_field(3);
    CHECK(qp_blocks_split(v, 3));
    CHECK(qp_blocks_split(v, 4));
    CHECK_FALSE(qp_blocks_split(v, 5));
    CHECK_FALSE(qp_blocks_split(v | kQpSplit | kQpTs, 100));
    // a whole touch blocks for good
    CHECK(qp_blocks_split(v | kQpWhole, 100));
    // frame 0 is representable; the field clamps (a pool first seen after 2^24 - 2 frames never splits: the safe side)
    CHECK_FALSE(qp_blocks_split(kQpKnown | qp_seen_field(0), 2));
    CHECK(qp_blocks_split(kQpKnown | qp_seen_field(uint64_t{1} << 40), uint64_t{1} << 23));
    // the field never touches the low bits
    CHECK((qp_seen_field(~uint64_t{0}) & 0xffu) == 0u);
    CHECK((qp_seen_field(0) & (kQpKnown | kQpTs | kQpWhole | kQpSplit)) == 0u);

    // what keeps a recording whole when placed on both cards (its pools then get kQpWhole at vkEndCommandBuffer)
    CHECK_FALSE(qp_may_run_whole(kPcQuery | kPcTs | kPcBufwBind, false, false, false, true, true));
    CHECK(qp_may_run_whole(kPcQuery, false, false, true, true, true));     // a secondary
    CHECK(qp_may_run_whole(kPcQuery | kPcEvent, false, false, false, true, true));
    CHECK(qp_may_run_whole(kPcQuery | kPcGpuWait, false, false, false, true, true));
    CHECK(qp_may_run_whole(kPcQuery | kPcUnknown, false, false, false, true, true));
    CHECK(qp_may_run_whole(kPcQuery | kPcAccel, false, false, false, true, true));
    CHECK_FALSE(qp_may_run_whole(kPcQuery | kPcAccel, false, true, false, true, true));  // WDB_PAIR_SPLIT_RT=1
    CHECK(qp_may_run_whole(kPcQuery, true, false, false, true, true));     // traces
    CHECK(qp_may_run_whole(kPcQuery, false, false, false, false, true));   // no answer read
    CHECK(qp_may_run_whole(kPcQuery, false, false, false, true, false));   // the driver did not split it

    // split_decide: a blocking pool keeps an otherwise split list whole (after the driver's answer)
    SplitIn in;
    in.run = Run::Both;
    in.info = true;
    in.drv_split = true;
    CHECK(split_decide(in) == SplitWhy::Split);
    in.qp_block = true;
    CHECK(split_decide(in) == SplitWhy::QueryPool);
    CHECK(std::string(to_string(SplitWhy::QueryPool)) == "qpool");
    in.drv_split = false;
    CHECK(split_decide(in) == SplitWhy::Driver);
    in.phase = Phase::Loading;
    CHECK(split_decide(in) == SplitWhy::Loading);
    CHECK(std::string(to_string(OffWhy::QueryMix)) == "query_mix");
}

TEST_CASE("pair: round 12b (REVIEW-L11 L11-1, L11-2): every whole touch marks the pool or is ordered before its first split use") {
    constexpr uint32_t kQpKnown = 1;  // (pair_state.h)
    const uint32_t old = kQpKnown | qp_seen_field(0);  // first seen in frame 0: old from frame 2
    const uint32_t young = kQpKnown | qp_seen_field(4);
    CHECK_FALSE(qp_young(old, 5));
    CHECK(qp_young(young, 5));
    CHECK_FALSE(qp_young(young | kQpWhole, 5));  // marked is not young: it blocks for good
    CHECK(qp_young(kQpKnown, 5));                // never seen at an End
    // L11-1, the reviewer's case: list L touches pool X (kQpWhole) and the old unmarked pool Y; it is whole by the pool rule. Round 11 left Y
    // unmarked; now L is "held" (one of its pools carries kQpWhole), so EVERY pool of it is marked, Y included
    CHECK(qp_whole_touch(SplitWhy::QueryPool, true, old, 5) == QpTouch::Mark);
    CHECK(qp_whole_touch(SplitWhy::QueryPool, true, young, 5) == QpTouch::Mark);
    // a list held back SOLELY by youth: its young pools get a pending (ordered) touch, its old pools are marked
    CHECK(qp_whole_touch(SplitWhy::QueryPool, false, young, 5) == QpTouch::Pend);
    CHECK(qp_whole_touch(SplitWhy::QueryPool, false, old, 5) == QpTouch::Mark);
    // any other reason marks every pool, young or not (round 11's taint, unchanged)
    for (SplitWhy w : {SplitWhy::Driver, SplitWhy::NoInfo, SplitWhy::Unanchored, SplitWhy::GpuWait, SplitWhy::Event, SplitWhy::Accel, SplitWhy::Unknown,
                       SplitWhy::ExecBoth}) {
        CHECK(qp_whole_touch(w, false, young, 5) == QpTouch::Mark);
        CHECK(qp_whole_touch(w, false, old, 5) == QpTouch::Mark);
    }
    // a model of one frame on one queue (split_place's pool part): L in front of S, S touching Y only
    auto blocks = [](uint32_t v, uint64_t f) { return qp_blocks_split(v, f); };
    uint32_t X = old | kQpWhole, Y = old;
    const uint64_t f = 5;
    const bool l_block = blocks(X, f) || blocks(Y, f);
    REQUIRE(l_block);
    const bool l_held = (X & kQpWhole) || (Y & kQpWhole);
    if (qp_whole_touch(SplitWhy::QueryPool, l_held, Y, f) == QpTouch::Mark) Y |= kQpWhole;
    CHECK(blocks(Y, f));  // S is now kept whole: no split list shares Y with L (round 11: Y stayed unmarked, S split)

    // pending touches: one entry per completion timeline, the largest value; an entry without a semaphore cannot be ordered
    QpPend p;
    CHECK_FALSE(qp_pend_unordered(p));
    qp_pend_add(p, 0x10, 3);
    qp_pend_add(p, 0x10, 2);
    qp_pend_add(p, 0x20, 7);
    qp_pend_add(p, 0x10, 5);
    REQUIRE(p.size() == 2u);
    CHECK(p[0].sem == 0x10);
    CHECK(p[0].val == 5u);
    CHECK(p[1].val == 7u);
    CHECK_FALSE(qp_pend_unordered(p));
    qp_pend_add(p, 0, 0);
    CHECK(qp_pend_unordered(p));
}

TEST_CASE("pair: round 11: LfMap::update ORs bits into present entries only, and sets a field once") {
    LfMap m;
    CHECK(m.update(7, 4) == 0u);  // absent: nothing inserted
    CHECK(m.get(7) == 0u);
    m.set(7, 1);
    CHECK(m.update(7, 4, 0xff00u, 0x0300u) == (1u | 4u | 0x0300u));
    CHECK(m.update(7, 8, 0xff00u, 0x0500u) == (1u | 4u | 8u | 0x0300u));  // the field is kept once set
    CHECK(m.get(7) == (1u | 4u | 8u | 0x0300u));
    m.erase(7);
    CHECK(m.update(7, 4) == 0u);
}

// ---- round 12 (M11-EXTENSIONS.md): what pair mode shows; descriptor buffers on the safe side ------------------------------------------
TEST_CASE("pair: round 12: WDB_PAIR_SHOW tokens, implied tokens, the dry gate and the default list") {
    ShowParse p = parse_show("");
    CHECK(p.mask == 0u);
    CHECK(p.unknown.empty());
    p = parse_show("descriptor_buffer");
    CHECK(p.mask == kShowDescBuf);
    p = parse_show(" Descriptor_Buffer , present_wait,bogus");
    CHECK(p.mask == (kShowDescBuf | kShowPresentWait | kShowPresentId));  // present_wait implies present_id
    CHECK(p.unknown == "bogus");
    p = parse_show("present_timing");
    CHECK(p.mask == (kShowPresentTiming | kShowPresentId | kShowCalibrated));
    p = parse_show("all");
    CHECK(p.mask == kShowAll);
    CHECK(show_tokens(kShowAll) ==
          "descriptor_buffer,present_id,present_wait,swapchain_maintenance1,present_timing,calibrated_timestamps,maintenance9,maintenance10,"
          "shader_module_identifier,device_address_commands");
    CHECK(show_tokens(0) == "-");
    CHECK(parse_show("none").mask == 0u);
    CHECK(parse_show("0").unknown.empty());

    // extension -> token bit
    CHECK(show_bit_of("VK_EXT_descriptor_buffer") == kShowDescBuf);
    CHECK(show_bit_of("VK_KHR_present_wait2") == kShowPresentWait);
    CHECK(show_bit_of("VK_KHR_swapchain_maintenance1") == kShowSwapMaint1);
    CHECK(show_bit_of("VK_EXT_calibrated_timestamps") == kShowCalibrated);
    CHECK(show_bit_of("VK_KHR_device_address_commands") == kShowAddrCmds);
    CHECK(show_bit_of("VK_KHR_acceleration_structure") == 0u);  // ray tracing keeps WDB_PAIR_RT
    CHECK(show_bit_of("VK_EXT_external_memory_dma_buf") == 0u); // stays hidden
    CHECK(show_bit_of(nullptr) == 0u);

    // the default list: shader / host-only extensions; none of the knob's, none that stays hidden
    CHECK(show_default("VK_EXT_shader_float8"));
    CHECK(show_default("VK_EXT_hdr_metadata"));
    CHECK(show_default("VK_KHR_maintenance11"));
    CHECK_FALSE(show_default("VK_EXT_descriptor_buffer"));
    CHECK_FALSE(show_default("VK_KHR_maintenance10"));
    CHECK_FALSE(show_default("VK_AMD_buffer_marker"));
    CHECK_FALSE(show_default("VK_KHR_external_memory_fd"));
    CHECK_FALSE(show_default(nullptr));
    for (const char* e : kShowDefault) CHECK(show_bit_of(e) == 0u);

    // the gate: everything while card B executes nothing; nothing while it may execute; the test override lifts it except dry_always
    const uint32_t asked = parse_show("descriptor_buffer,present_wait,device_address_commands").mask;
    ShowDecision d = show_decide(asked, false, false);
    CHECK(d.shown == asked);
    CHECK(d.refused == 0u);
    d = show_decide(asked, true, false);
    CHECK(d.shown == 0u);
    CHECK(d.refused == asked);
    d = show_decide(asked, true, true);
    CHECK(d.shown == (kShowDescBuf | kShowPresentWait | kShowPresentId));
    CHECK(d.refused == kShowAddrCmds);
    // a refused token takes the tokens that imply it along
    d = show_decide(kShowPresentTiming | kShowPresentId | kShowCalibrated | kShowAddrCmds, true, true);
    CHECK((d.shown & kShowPresentTiming) != 0u);
    CHECK(show_decide(0, true, false).shown == 0u);
}

TEST_CASE("pair: round 12: a list that binds descriptor buffers is on the safe side of the placement") {
    // what the record path sets: kPcDescBuf | kPcHvSet (descbuf rule) on a list with a buffer-writing pipeline
    const uint32_t f = kPcRender | kPcBufwBind | kPcDescBuf | kPcHvSet;
    CHECK((hv_store(f) & kPcHvStore) != 0u);
    PlaceIn in;
    in.phase = Phase::Frame;
    in.owner = kCardB;
    in.flags = f;
    // owner / both: a side effect with buffer writes = a conflict on its owner (one writer of the host-visible store), twin on the other card
    for (ConflictMode m : {ConflictMode::Owner, ConflictMode::Both}) {
        in.conflict = m;
        const Place p = place_cb(in);
        CHECK(p.run == Run::Owner);
        CHECK(p.card == kCardB);
        CHECK(p.conflict);
        CHECK((conflict_why(in, p) & kPcHvStore) != 0u);
    }
    // all (the two-card default, G1): an event-free conflict runs on both cards, counted cf_both / cfb_hvstore
    in.conflict = ConflictMode::All;
    Place p = place_cb(in);
    CHECK(p.run == Run::Both);
    CHECK(p.cf_both);
    CHECK((conflict_both_why(in, p) & kPcHvStore) != 0u);
    // the negative control (WDB_TEST_PAIR_NO_DB_RULE=1: kPcDescBuf only): no side effect seen; under owner it would run on both cards
    in.conflict = ConflictMode::Owner;
    in.flags = kPcRender | kPcBufwBind | kPcDescBuf;
    p = place_cb(in);
    CHECK(p.run == Run::Both);
    CHECK_FALSE(p.conflict);
    // a list with descriptor buffers and NO buffer-writing pipeline is unaffected (render-only work: owner + twin)
    in.flags = kPcRender | kPcDescBuf | kPcHvSet;
    p = place_cb(in);
    CHECK(p.run == Run::Owner);
    CHECK_FALSE(p.conflict);
    // the split model does not read kPcHvSet / kPcDescBuf: classes rest on the pipelines' SPIR-V alone
    SplitIn si;
    si.run = Run::Both;
    si.info = true;
    si.drv_split = true;
    si.flags = kPcBufwBind | kPcDescBuf | kPcHvSet;
    CHECK(split_decide(si) == SplitWhy::Split);
    CHECK_FALSE(qp_may_run_whole(kPcQuery | kPcDescBuf | kPcHvSet, false, false, false, true, true));
}

// ---- round 13 (M9-SPLIT.md 13): timestamp-only pools BOTH-class in split lists (WDB_PAIR_QP_TS); REVIEW-L12 L12-2 ------------------------
TEST_CASE("pair: round 13: WDB_PAIR_QP_TS classes, the pools left out of the rule, and the per-card pool sequence") {
    constexpr uint32_t kKnown = 1u, kTs = 2u;  // pair_state.h kQpKnown / kQpTs
    const uint32_t ts_pool = kKnown | kTs, occ_pool = kKnown, unknown_pool = 0;
    // the classes: only with the knob, only a TIMESTAMP pool's commands; a pool not seen created keeps OWNER
    for (CKind k : {CKind::Ts, CKind::Query, CKind::QueryCopy}) {
        CHECK(split_npc(k, false, false, false, true) == CCls::Both);
        CHECK(split_npc(k, false, false, false, false) == CCls::Owner);
        CHECK(split_npc(k, true, false, true, false) == CCls::Owner);  // (round 11's unknown destination does not change a query's class)
    }
    CHECK(split_npc(CKind::ClearAtt, false, false, false, true) == CCls::Owner);
    CHECK(split_npc(CKind::XferBuf, true, false, false, true) == CCls::Owner);  // a readback stays one writer
    CHECK_FALSE(qp_cmd_both(ts_pool, false, QpTsTest::None, true));               // the knob off: round 12b
    CHECK(qp_cmd_both(ts_pool, true, QpTsTest::None, true));                       // timestamp write
    CHECK(qp_cmd_both(ts_pool, true, QpTsTest::None, false));                      // its reset / copy
    CHECK_FALSE(qp_cmd_both(occ_pool, true, QpTsTest::None, false));               // occlusion begin / end / reset / copy: OWNER
    CHECK_FALSE(qp_cmd_both(unknown_pool, true, QpTsTest::None, true));            // not seen created: OWNER (and it never splits)
    CHECK(qp_cmd_both(ts_pool, true, QpTsTest::Half, true));                       // control half: the write BOTH ...
    CHECK_FALSE(qp_cmd_both(ts_pool, true, QpTsTest::Half, false));                // ... its reset / copy OWNER
    CHECK(qp_cmd_both(occ_pool, true, QpTsTest::Occ, false));                      // control occ: every query command BOTH
    CHECK(qp_cmd_both(ts_pool, true, QpTsTest::Any, false));                       // control any: classes as without a control
    CHECK_FALSE(qp_cmd_both(occ_pool, true, QpTsTest::Any, false));
    // the pools left out of the rule
    CHECK_FALSE(qp_exempt(ts_pool, false, QpTsTest::None));
    CHECK(qp_exempt(ts_pool, true, QpTsTest::None));
    CHECK(qp_exempt(ts_pool | kQpWhole | kQpSplit, true, QpTsTest::None));
    CHECK_FALSE(qp_exempt(occ_pool, true, QpTsTest::None));
    CHECK_FALSE(qp_exempt(unknown_pool, true, QpTsTest::None));
    CHECK(qp_exempt(occ_pool, true, QpTsTest::Any));
    CHECK(qp_exempt(occ_pool, true, QpTsTest::Occ));
    CHECK_FALSE(qp_exempt(occ_pool, true, QpTsTest::Half));
    CHECK_FALSE(qp_exempt(unknown_pool, true, QpTsTest::Any));
    CHECK(parse_qp_ts_test("any") == QpTsTest::Any);
    CHECK(parse_qp_ts_test("half") == QpTsTest::Half);
    CHECK(parse_qp_ts_test("occ") == QpTsTest::Occ);
    CHECK(parse_qp_ts_test("") == QpTsTest::None);
    CHECK(parse_qp_ts_test("bogus") == QpTsTest::None);

    // The claim of M9-SPLIT.md 13, as a model: the pool operations each card makes, in order. A list as vkd3d-proton records a pass with
    // timestamps (reset, timestamp, OWNER draws, timestamp, a resolve copy) and, apart, an occlusion query around an OWNER draw. Whole on
    // both cards: each card runs every command. Split: the owner runs every command, the other card only the BOTH-class ones (INTERFACE.md
    // 2.9: the OWNER-class CP packets of queries are wrapped in COND_EXEC, skipped where the word is 0).
    struct Cmd {
        CKind k;
        bool ts_pool;  // the command names the timestamp pool (else the occlusion pool; draws: none)
        int pool;      // 0 timestamp pool, 1 occlusion pool, -1 none
    };
    const Cmd list[] = {{CKind::Query, true, 0}, {CKind::Ts, true, 0},     {CKind::Draw, false, -1},    {CKind::Ts, true, 0},
                        {CKind::Query, false, 1}, {CKind::Draw, false, -1}, {CKind::Query, false, 1}, {CKind::QueryCopy, true, 0}};
    auto run = [&](bool split, bool knob, bool owner, int pool) {
        std::vector<int> seq;  // the indexes of the pool's commands this card runs
        for (int i = 0; i < static_cast<int>(sizeof list / sizeof list[0]); ++i) {
            const Cmd& c = list[i];
            if (c.pool != pool) continue;
            const bool both = c.k == CKind::Draw ? false : split_npc(c.k, false, false, false,
                                                                      qp_cmd_both(c.ts_pool ? ts_pool : occ_pool, knob, QpTsTest::None, c.k == CKind::Ts)) == CCls::Both;
            if (!split || owner || both) seq.push_back(i);
        }
        return seq;
    };
    for (bool owner : {true, false}) {
        // the timestamp pool: with the knob each card's sequence in a split list equals the whole list's (same commands, same order)
        CHECK(run(true, true, owner, 0) == run(false, true, owner, 0));
        // the occlusion pool: never (the other card runs none of them): it stays under the round-12b rule
        if (!owner) CHECK(run(true, true, owner, 1) != run(false, true, owner, 1));
    }
    CHECK(run(true, false, false, 0) != run(false, false, false, 0));  // the knob off: the other card skips them (round 12b: the pool rule)
    CHECK(run(true, false, false, 0).empty());
}

TEST_CASE("pair: round 13: REVIEW-L12 L12-2: pending touches per queue, the sent watermark, cross-queue waits") {
    std::atomic<uint64_t> sent1{0}, sent2{0};
    QpPend p;
    qp_pend_add(p, 0x10, 3, 1, &sent1);
    qp_pend_add(p, 0x10, 5, 1, &sent1);  // same timeline and queue: the largest value
    qp_pend_add(p, 0x20, 2, 2, &sent2);
    REQUIRE(p.size() == 2u);
    CHECK(p[0].val == 5u);
    CHECK(qp_pend_unsent(p));  // neither queue has sent its value yet
    sent1.store(5);
    CHECK(qp_pend_unsent(p));  // queue 2's value 2 not yet sent
    sent2.store(2);
    CHECK_FALSE(qp_pend_unsent(p));
    qp_pend_add(p, 0x20, 4, 2, &sent2);  // a later call on queue 2 reserved 4
    CHECK(qp_pend_unsent(p));
    sent2.store(9);
    CHECK_FALSE(qp_pend_unsent(p));
    CHECK(qp_pend_xq(p, 1) == 1u);  // a split use on queue 1 would wait on queue 2's timeline
    CHECK(qp_pend_xq(p, 3) == 2u);
    CHECK(qp_pend_sems(p) == 2u);
    // DRY: no timeline (sem 0), entries per queue: the planned waits count one per timeline (as round 12b), the cross-queue ones apart
    QpPend d;
    qp_pend_add(d, 0, 0, 1, nullptr);
    qp_pend_add(d, 0, 0, 2, nullptr);
    qp_pend_add(d, 0, 0, 1, nullptr);
    CHECK(d.size() == 2u);
    CHECK(qp_pend_sems(d) == 1u);
    CHECK(qp_pend_xq(d, 1) == 1u);
    CHECK_FALSE(qp_pend_unsent(d));  // nothing reserved in DRY: never "unsent"
    // the round-12b call form (no queue): unchanged
    QpPend o;
    qp_pend_add(o, 0x10, 3);
    qp_pend_add(o, 0x10, 4);
    CHECK(o.size() == 1u);
    CHECK(o[0].q == kQpNoQueue);
    CHECK(qp_pend_xq(o, 0) == 0u);
}

TEST_CASE("pair: round 14: WDB_PAIR_GPUWAIT_B moves a card-A frame's query-wait list to card B, its twin to card A") {
    const uint32_t gw = kPcXfer | kPcHvDst | kPcQRead | kPcGpuWait;  // a pipeline-less list: barriers, a WAIT copy into a readback buffer
    for (ConflictMode cm : {ConflictMode::All, ConflictMode::Both, ConflictMode::Owner, ConflictMode::OwnerBig, ConflictMode::OwnerSmall}) {
        PlaceIn in = frame_in(kCardA, gw);
        in.conflict = cm;
        Place p = place_cb(in);
        REQUIRE(p.run == Run::Owner);  // a side effect without buffer writes: one card (73.6)
        REQUIRE(p.card == kCardA);
        CHECK(gw_to_b(in, p, 1, 1) == GwWhy::Move);
        gw_apply(p);
        CHECK(p.card == kCardB);
        CHECK(p.gw_b);
        CHECK(p.twin);  // the twin (its device-local transfers) goes to card A
        CbIn c;
        c.place = p;
        c.has_twin = true;
        const std::vector<DBatch> v = plan_batch({c}, false, true);
        REQUIRE(v.size() == 2);
        CHECK(v[0].card == kCardB);
        CHECK(v[0].kind == BKind::App);
        CHECK(v[1].card == kCardA);
        CHECK(v[1].kind == BKind::Twin);
        CHECK(v[1].signals);  // the application's signals on the last batch (merged: they cover card B's copy, PMR-18)
        CHECK(shape_of(v) == "B1,tA1");
    }
    // card B's own frame: it already runs there
    {
        PlaceIn in = frame_in(kCardB, gw);
        Place p = place_cb(in);
        CHECK(p.card == kCardB);
        CHECK(gw_to_b(in, p, 1, 1) == GwWhy::NotA);
    }
    // Loading (both cards), unknown, solo, exec=both: not moved
    {
        PlaceIn in = loading_in(gw);
        CHECK(gw_to_b(in, place_cb(in), 1, 1) == GwWhy::NotA);
        PlaceIn u = frame_in(kCardA, gw);
        u.known = false;
        CHECK(gw_to_b(u, place_cb(u), 1, 1) == GwWhy::NotA);
        PlaceIn s = frame_in(kCardA, gw);
        s.solo = true;
        CHECK(gw_to_b(s, place_cb(s), 1, 1) == GwWhy::NotA);
        PlaceIn e = frame_in(kCardA, gw);
        e.exec_both = true;
        CHECK(gw_to_b(e, place_cb(e), 1, 1) == GwWhy::NotA);
    }
    // no WAIT copy (no kPcGpuWait / kPcQRead): not a candidate
    {
        PlaceIn in = frame_in(kCardA, kPcXfer | kPcHvDst | kPcQRead);
        CHECK(gw_to_b(in, place_cb(in), 1, 0) == GwWhy::NoWait);
    }
    // another host-visible write beside the copy (a readback of a GPU buffer: card B's copy of it could be stale in a card-A frame)
    {
        PlaceIn in = frame_in(kCardA, gw);
        CHECK(gw_to_b(in, place_cb(in), 2, 1) == GwWhy::Side);
    }
    // the WAIT copy into a buffer that is not a readback buffer (an upload-type or device-local-host-visible buffer a GPU may read)
    {
        PlaceIn in = frame_in(kCardA, gw);
        CHECK(gw_to_b(in, place_cb(in), 1, 0) == GwWhy::Dst);
    }
    // anything else one-card in it: render work, timestamps, queries, events, markers, buffer writes, descriptor sets
    for (uint32_t extra : {kPcRender, kPcTs, kPcQuery, kPcEvent, kPcMarker, kPcHvSet, kPcAccel}) {
        PlaceIn in = frame_in(kCardA, gw | extra);
        const Place p = place_cb(in);
        if (p.run != Run::Owner || p.card != kCardA || p.off != OffWhy::None) {
            CHECK(gw_to_b(in, p, 1, 1) == GwWhy::NotA);
            continue;
        }
        CHECK(gw_to_b(in, p, 1, 1) == GwWhy::Other);
    }
    // a buffer-writing list with the copy runs on both cards (or is a conflict): never moved
    {
        PlaceIn in = frame_in(kCardA, gw | kPcBufwBind);
        in.conflict = ConflictMode::All;
        const Place p = place_cb(in);
        CHECK(p.run == Run::Both);
        CHECK(gw_to_b(in, p, 1, 1) == GwWhy::NotA);
        in.conflict = ConflictMode::Owner;
        const Place q = place_cb(in);
        CHECK(q.run == Run::Owner);
        CHECK(gw_to_b(in, q, 1, 1) == GwWhy::Other);
    }
}

// ---- round 15 (M15-LOCKS.md, ruling 125): no lock and no allocation on the per-call descriptor paths when nothing changes -------------
TEST_CASE("pair: round 15: LfMap add / set take no lock when the entry already has the bits / the value") {
    LfMap m;
    LockNote n;
    m.set(0x1000, 3, &n);  // a new entry: locked
    CHECK(n.locked == 1);
    const uint64_t l0 = m.locks();
    m.set(0x1000, 3, &n);  // the same value: no lock
    CHECK(m.add(0x1000, 1, &n) == 3);  // bit present: no lock, the value read is returned
    CHECK(m.add(0x1000, 3, &n) == 3);
    CHECK(m.locks() == l0);
    CHECK(n.locked == 1);
    CHECK(m.add(0x1000, 4, &n) == 7);  // a missing bit: locked
    CHECK(n.locked == 2);
    m.set(0x1000, 1, &n);  // a different value (create of a reused handle): locked, overwritten (the old bits are not inherited)
    CHECK(n.locked == 3);
    CHECK(m.get(0x1000) == 1);
    CHECK(m.erase(0x1000) == 1);
    CHECK(m.add(0x1000, 1, &n) == 1);  // erased (tombstone, value 0): the add must insert, so it locks
    CHECK(n.locked == 4);
    CHECK(n.contended == 0);  // one thread: never contended
    CHECK(m.contended() == 0);
    CHECK(m.locks() == l0 + 4);  // add(4), set(1), erase, add after the erase
}

TEST_CASE("pair: round 15: LfMap add from many threads: no bit is ever lost, and the warm path takes no lock") {
    LfMap m;
    constexpr int kThreads = 8;
    constexpr uint64_t kKeys = 512;
    for (uint64_t k = 1; k <= kKeys; ++k) m.set(k * 16, 1);  // allocated (known)
    // phase 1: every thread ORs its own bit into every key while a writer inserts and erases unrelated keys (the table grows and
    // compacts under the readers' and the fast path's feet)
    std::atomic<bool> go{false}, stop{false};
    std::vector<std::thread> th;
    for (int t = 0; t < kThreads; ++t)
        th.emplace_back([&, t] {
            while (!go.load()) {
            }
            for (int rep = 0; rep < 20; ++rep)
                for (uint64_t k = 1; k <= kKeys; ++k) m.add(k * 16, 1u | (2u << t));
        });
    std::thread w([&] {
        while (!go.load()) {
        }
        uint64_t k = 1;
        while (!stop.load()) {
            m.set((1u << 30) + k * 16 + 3, 1);
            if (k % 2) m.erase((1u << 30) + (k - 1) * 16 + 3);
            ++k;
        }
    });
    go = true;
    for (auto& t : th) t.join();
    stop = true;
    w.join();
    const uint32_t all = 1u | (((1u << kThreads) - 1) << 1);
    for (uint64_t k = 1; k <= kKeys; ++k) CHECK(m.get(k * 16) == all);
    // phase 2: the same calls again (every bit present): not one lock in the map, from any thread
    const uint64_t l0 = m.locks();
    std::vector<std::thread> th2;
    std::atomic<uint64_t> noted{0};
    for (int t = 0; t < kThreads; ++t)
        th2.emplace_back([&, t] {
            LockNote n;
            for (int rep = 0; rep < 50; ++rep)
                for (uint64_t k = 1; k <= kKeys; ++k) {
                    m.add(k * 16, 1u | (2u << t), &n);
                    m.set(k * 16, all, &n);  // the same whole value: no lock either
                }
            noted.fetch_add(n.locked);
        });
    for (auto& t : th2) t.join();
    CHECK(m.locks() == l0);
    CHECK(noted.load() == 0);
}

TEST_CASE("pair: round 15: SnapMap, immutable template snapshots read without a lock") {
    struct E {
        uint32_t type = 0, count = 0;
        size_t offset = 0, stride = 0;
    };
    using V = std::vector<E>;
    SnapMap<V, 4, 3> m;  // room for 12 puts
    CHECK(m.get(0x10) == nullptr);
    CHECK(m.put(0x10, std::make_unique<V>(V{{7, 1, 0, 16}})));
    const V* a = m.get(0x10);
    REQUIRE(a);
    CHECK(a->size() == 1);
    CHECK((*a)[0].type == 7);
    // a reused handle: the new snapshot replaces it; the old one stays readable (a reader on another thread may hold it)
    CHECK(m.put(0x10, std::make_unique<V>(V{{6, 2, 8, 24}, {1, 1, 0, 0}})));
    const V* b = m.get(0x10);
    REQUIRE(b);
    CHECK(b != a);
    CHECK(b->size() == 2);
    CHECK((*a)[0].type == 7);
    m.erase(0x10);
    CHECK(m.get(0x10) == nullptr);  // destroyed: unknown (template_hv's safe side: true)
    CHECK(m.put(0, std::make_unique<V>()) == false);
    for (uint64_t k = 1; k <= 10; ++k) CHECK(m.put(0x100 + k, std::make_unique<V>(V(k))));
    CHECK(m.full() == 0);
    CHECK(m.put(0x100 + 1, std::make_unique<V>(V(99))) == false);  // full: the key reads as unknown, counted
    CHECK(m.get(0x100 + 1) == nullptr);
    CHECK(m.full() == 1);
    CHECK(m.get(0x100 + 2)->size() == 2);
}

TEST_CASE("pair: round 15: SnapMap readers never see a torn template while a writer re-creates it") {
    struct E {
        uint64_t mark = 0;
    };
    using V = std::vector<E>;
    SnapMap<V> m;
    constexpr uint64_t kKeys = 8;
    auto make = [](uint64_t mark) {
        auto v = std::make_unique<V>(static_cast<size_t>(mark % 17 + 1));
        for (E& e : *v) e.mark = mark;
        return v;
    };
    for (uint64_t k = 1; k <= kKeys; ++k) m.put(k, make(k));
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> bad{0}, reads{0}, missing{0};
    std::vector<std::thread> rd;
    for (int t = 0; t < 6; ++t)
        rd.emplace_back([&] {
            uint64_t n = 0;
            while (!stop.load(std::memory_order_relaxed)) {
                for (uint64_t k = 1; k <= kKeys; ++k) {
                    const V* v = m.get(k);
                    if (!v) {
                        missing.fetch_add(1);
                        continue;
                    }
                    const uint64_t mark = (*v)[0].mark;
                    if (v->size() != mark % 17 + 1 || mark % kKeys != k % kKeys) bad.fetch_add(1);
                    for (const E& e : *v)
                        if (e.mark != mark) bad.fetch_add(1);
                    ++n;
                }
            }
            reads.fetch_add(n);
        });
    for (uint64_t r = 1; r <= 20000; ++r) {
        const uint64_t k = r % kKeys + 1;
        m.put(k, make(k + kKeys * r));  // the same handle re-created with a new snapshot
    }
    stop = true;
    for (auto& t : rd) t.join();
    CHECK(bad.load() == 0);
    CHECK(missing.load() == 0);  // a re-created key is never absent (put replaces in place)
    CHECK(reads.load() > 0);
}

TEST_CASE("pair: round 15: CountedMutex and lock_counted count acquisitions and contention") {
    CountedMutex cm;
    {
        std::lock_guard<CountedMutex> lk(cm);
    }
    CHECK(cm.locks() == 1);
    CHECK(cm.contended() == 0);
    std::atomic<bool> held{false}, release{false};
    std::thread t([&] {
        std::lock_guard<CountedMutex> lk(cm);
        held = true;
        while (!release.load()) {
        }
    });
    while (!held.load()) {
    }
    std::thread u([&] { std::lock_guard<CountedMutex> lk(cm); });  // finds it held
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    release = true;
    t.join();
    u.join();
    CHECK(cm.locks() == 3);
    CHECK(cm.contended() <= 1);  // 1 when u reached the lock within the 20 ms (timing: not asserted)
    std::mutex m;
    std::atomic<uint64_t> l{0}, c{0};
    { auto lk = lock_counted(m, l, c); }
    CHECK(l.load() == 1);
    CHECK(c.load() == 0);
}

// WDB_PAIR_IMG_BOTH (SN2-IMAGE-STATE-PLAN.md P1): kPcImgW (an image write the other card's later reads would miss) makes a list Both
// exactly as ruling 60's buffer writes do, but only with PlaceIn::img_both; without it nothing changes.
namespace {
// REFERENCE ONLY: place_cb_base verbatim as it was before kPcImgW / img_both (c05c4c7). Do not edit; the sweep below holds the new
// function to it for every input with img_both=false.
Place place_cb_base_before_imgw(const PlaceIn& in) {
    Place p;
    if (in.phase == Phase::Loading) {
        p.run = Run::Both;
        p.card = kCardBoth;
        p.ts_both = (in.flags & kPcTs) != 0;
        return p;
    }
    if (!in.known || (in.flags & kPcUnknown)) {
        p.card = kCardA;
        p.off = OffWhy::UnknownCb;
        return p;
    }
    const uint32_t flags = hv_store(in.flags);
    const uint32_t side_bits = flags & kPcSide;
    const bool ts = flags & kPcTs, bufw = flags & kPcBufw;
    const bool conflict = bufw && side_bits;
    const bool event = (side_bits & kPcEvent) != 0;
    const bool sized_owner = conflict && !event && ((in.conflict == ConflictMode::OwnerBig && in.big) ||
                                                    (in.conflict == ConflictMode::OwnerSmall && !in.big));
    const bool cf_both = conflict && !sized_owner &&
                         ((conflict_all_like(in.conflict) && !event) ||
                          (in.conflict != ConflictMode::Owner && side_bits == kPcHvDst));
    const bool single = (side_bits && !cf_both) || (ts && !bufw);
    const bool both_wanted = in.exec_both || in.unanchored || bufw;
    if (conflict && conflict_sized(in.conflict)) {
        p.cf_big = in.big;
        p.cf_sized = !event;
    }
    if (both_wanted && !single) {
        p.run = Run::Both;
        p.card = kCardBoth;
        p.ts_both = ts;
        p.cf_both = cf_both;
        return p;
    }
    p.run = Run::Owner;
    p.card = in.owner;
    p.twin = true;
    p.conflict = conflict;
    p.cf_event = conflict && event && conflict_all_like(in.conflict);
    if (!in.twin_ok && (flags & kPcXfer)) {
        if (!single) {
            p.run = Run::Both;
            p.card = kCardBoth;
            p.twin = false;
            p.ts_both = ts;
            p.conflict = false;
            p.cf_event = false;
        } else {
            p.twin = false;
            p.off = OffWhy::TwinLost;
        }
    }
    return p;
}
// every field of Place (new ones included: add here when Place grows)
bool same_place(const Place& a, const Place& b) {
    return a.run == b.run && a.card == b.card && a.twin == b.twin && a.conflict == b.conflict && a.cf_both == b.cf_both &&
           a.cf_event == b.cf_event && a.cf_big == b.cf_big && a.cf_sized == b.cf_sized && a.accel == b.accel &&
           a.accel_moved == b.accel_moved && a.solo == b.solo && a.rt_moved == b.rt_moved && a.ts_both == b.ts_both &&
           a.off == b.off && a.split == b.split && a.sw == b.sw && a.qp_ts_would == b.qp_ts_would &&
           a.qp_ts_split == b.qp_ts_split && a.gw_b == b.gw_b && a.img_moved == b.img_moved;
}
PlaceIn img_in(uint32_t flags, ConflictMode m = ConflictMode::All) {
    PlaceIn in = frame_in(kCardB, flags);
    in.conflict = m;
    in.img_both = true;
    return in;
}
}  // namespace

TEST_CASE("pair: WDB_PAIR_IMG_BOTH placement") {
    static_assert((kPcBufw & kPcImgW) == 0, "kPcImgW is not part of kPcBufw");
    static_assert((kPcSide & kPcImgW) == 0, "kPcImgW is not a side effect");
    // kPcImgW alone: Both, no timestamps
    for (uint8_t owner : {kCardA, kCardB}) {
        PlaceIn in = img_in(kPcImgW | kPcRender);
        in.owner = owner;
        for (ConflictMode m : {ConflictMode::Owner, ConflictMode::Both, ConflictMode::All, ConflictMode::OwnerBig, ConflictMode::OwnerSmall}) {
            CAPTURE(std::string(to_string(m)));
            in.conflict = m;
            Place p = place_cb(in);
            CHECK(p.run == Run::Both);
            CHECK(p.card == kCardBoth);
            CHECK_FALSE(p.twin);
            CHECK_FALSE(p.ts_both);
            CHECK_FALSE(p.cf_both);
            CHECK_FALSE(p.conflict);
            CHECK(p.off == OffWhy::None);
            CHECK(p.img_moved);
            // the same list without the knob: today's owner placement
            in.img_both = false;
            p = place_cb(in);
            CHECK(p.run == Run::Owner);
            CHECK_FALSE(p.img_moved);
            in.img_both = true;
        }
    }
    // kPcImgW with timestamps: Both, ts_both (as kPcBufw | kPcTs, PMR-1)
    {
        Place p = place_cb(img_in(kPcImgW | kPcTs));
        CHECK(p.run == Run::Both);
        CHECK(p.ts_both);
        CHECK(p.img_moved);
    }
    // kPcImgW with a query: both under `all` (cf_both), the owner with a conflict under `owner`
    {
        Place p = place_cb(img_in(kPcImgW | kPcQuery, ConflictMode::All));
        CHECK(p.run == Run::Both);
        CHECK(p.cf_both);
        CHECK_FALSE(p.conflict);
        CHECK(p.img_moved);
        p = place_cb(img_in(kPcImgW | kPcQuery, ConflictMode::Owner));
        CHECK(p.run == Run::Owner);
        CHECK(p.card == kCardB);
        CHECK(p.conflict);
        CHECK_FALSE(p.cf_both);
        CHECK_FALSE(p.img_moved);  // it is on the owner: nothing moved
    }
    // kPcImgW with an event: the owner, conflict, cf_event under `all`; events never run on both cards
    for (ConflictMode m : {ConflictMode::Owner, ConflictMode::Both, ConflictMode::All, ConflictMode::OwnerBig, ConflictMode::OwnerSmall}) {
        CAPTURE(std::string(to_string(m)));
        for (uint32_t extra : {0u, kPcRender, kPcTs, kPcQuery}) {
            Place p = place_cb(img_in(kPcImgW | kPcEvent | extra, m));
            CHECK(p.run == Run::Owner);
            CHECK(p.conflict);
            CHECK(p.cf_event == conflict_all_like(m));
            CHECK_FALSE(p.img_moved);
        }
    }
    // Loading, unknown and solo keep their rows with the knob on; twin_lost keeps its row
    {
        Place p = place_cb(loading_in(kPcImgW));
        PlaceIn in = loading_in(kPcImgW);
        in.img_both = true;
        CHECK(same_place(place_cb(in), p));
        in = img_in(kPcImgW);
        in.known = false;
        p = place_cb(in);
        CHECK(p.run == Run::Owner);
        CHECK(p.card == kCardA);
        CHECK(p.off == OffWhy::UnknownCb);
        in = img_in(kPcImgW | kPcUnknown);
        CHECK(place_cb(in).off == OffWhy::UnknownCb);
        in = img_in(kPcImgW);
        in.solo = true;
        p = place_cb(in);
        CHECK(p.run == Run::Owner);
        CHECK(p.solo);
        // twin lost: a single list stays lost; a not single one is Both as before (here because of the image write)
        in = img_in(kPcImgW | kPcXfer | kPcQuery, ConflictMode::Owner);
        in.twin_ok = false;
        p = place_cb(in);
        CHECK(p.run == Run::Owner);
        CHECK(p.off == OffWhy::TwinLost);
    }
    // the accel and ray-tracing rules are unchanged by kPcImgW
    {
        PlaceIn in = img_in(kPcImgW | kPcAccel);
        CHECK(place_cb(in).accel);
        in = img_in(kPcImgW | kPcAccelHv);
        CHECK(place_cb(in).off == OffWhy::AccelShared);
        in = img_in(kPcImgW | kPcRender);
        in.rt = true;
        Place p = place_cb(in);
        CHECK(p.run == Run::Both);
        CHECK_FALSE(p.rt_moved);  // already Both: the ray-tracing rule had nothing to move
    }

    // negative control: kPcImgW set, img_both false: nothing changes
    {
        std::vector<uint32_t> bases = {0u, kPcRender, kPcTs, kPcQuery, kPcEvent, kPcBufwBind, kPcBufwDst | kPcQuery, kPcXfer,
                                       kPcBufw | kPcTs, kPcHvDst, kPcUnknown, kPcAccel, kPcHvSet | kPcBufwBind};
        for (uint32_t f : bases) {
            for (ConflictMode m : {ConflictMode::Owner, ConflictMode::Both, ConflictMode::All, ConflictMode::OwnerBig, ConflictMode::OwnerSmall}) {
                for (Phase ph : {Phase::Loading, Phase::Frame}) {
                    CAPTURE(f);
                    PlaceIn a = frame_in(kCardA, f), b = frame_in(kCardA, f | kPcImgW);
                    a.conflict = b.conflict = m;
                    a.phase = b.phase = ph;
                    CHECK(same_place(place_cb(a), place_cb(b)));
                    CHECK(same_place(place_cb_base(a), place_cb_base(b)));
                }
            }
        }
    }

    // sweep: img_both=false equals the old function for every combination of the 19 low flag bits (kPcRender .. kPcDescBuf) and kPcImgW
    // (bit 19), x 5 conflict modes x 2 phases x {twin_ok, exec_both, unanchored} x {owner A, B} (known / big / solo / rt / test knobs
    // stay at their defaults: the function reads them only on the paths the sweep's flags and modes already reach); and with img_both=true
    // and no kPcImgW the result is the same. With kPcImgW and img_both=true a changed run is always img_moved (Frame, to Both, never an event list).
    uint64_t n = 0, moved = 0;
    for (uint32_t flags = 0; flags < (1u << 20); ++flags) {
        const bool imgw = (flags & kPcImgW) != 0;
        for (int mi = 0; mi < 5; ++mi) {
            for (int ph = 0; ph < 2; ++ph) {
                for (int k = 0; k < 16; ++k) {
                    PlaceIn in;
                    in.phase = ph ? Phase::Frame : Phase::Loading;
                    in.owner = (k & 8) ? kCardB : kCardA;
                    in.flags = flags;
                    in.conflict = static_cast<ConflictMode>(mi);
                    in.twin_ok = (k & 1) == 0;
                    in.exec_both = (k & 2) != 0;
                    in.unanchored = (k & 4) != 0;
                    in.big = (k & 8) != 0;
                    const Place old = place_cb_base_before_imgw(in);
                    ++n;
                    if (!same_place(place_cb_base(in), old)) FAIL("img_both=false differs from the old function, flags=" << flags << " mode=" << mi << " phase=" << ph << " k=" << k);
                    in.img_both = true;
                    const Place nw = place_cb_base(in);
                    {  // kPcImgW with img_both is a buffer write for the placement: the same as kPcBufwDst without it (img_moved aside)
                        PlaceIn a = in, b = in;
                        a.flags = flags | kPcImgW;
                        b.flags = flags | kPcBufwDst;
                        b.img_both = false;
                        Place pa = place_cb_base(a);
                        pa.img_moved = false;
                        if (!same_place(pa, place_cb_base(b))) FAIL("kPcImgW (img_both) differs from kPcBufwDst, flags=" << flags << " mode=" << mi << " phase=" << ph << " k=" << k);
                    }
                    if (!imgw) {
                        if (!same_place(nw, old)) FAIL("img_both=true without kPcImgW differs, flags=" << flags << " mode=" << mi << " phase=" << ph << " k=" << k);
                    } else if (nw.img_moved) {
                        ++moved;
                        if (!(nw.run == Run::Both && old.run != Run::Both && ph == 1)) FAIL("img_moved but not a Frame move to Both, flags=" << flags << " mode=" << mi << " k=" << k);
                        if (nw.conflict || nw.twin || nw.cf_event) FAIL("moved list keeps owner fields, flags=" << flags << " mode=" << mi << " k=" << k);
                    } else {
                        // not moved: the run is the old one, and nothing became Both without img_moved
                        if (nw.run != old.run) FAIL("run changed without img_moved, flags=" << flags << " mode=" << mi << " k=" << k);
                    }
                    if (imgw && (flags & kPcEvent) && ph == 1 && nw.run == Run::Both && old.run != Run::Both) FAIL("an event list became Both, flags=" << flags);
                }
            }
        }
    }
    CHECK(n == (uint64_t(1) << 20) * 5 * 2 * 16);
    CHECK(moved > 0);
}

TEST_CASE("pair: ghost mode classes (P4-DIAG G): what a card-B command buffer becomes") {
    // nothing recorded that a one-card run needs: dropped
    CHECK(ghost_cls(0, false, false) == GhostCls::Drop);
    CHECK(ghost_cls(kPcRender, false, false) == GhostCls::Drop);
    // every side effect keeps the list whole, with or without a timestamp note
    for (uint32_t f : {kPcQuery, kPcEvent, kPcMarker, kPcHvDst, kPcGpuWait, kPcAddrStore, kPcUnknown}) {
        CHECK(ghost_cls(f, false, false) == GhostCls::Keep);
        CHECK(ghost_cls(f | kPcTs, true, false) == GhostCls::Keep);
    }
    // a shader store into host-visible memory: derived by hv_store (a host-visible set and a buffer-writing pipeline), also kept
    CHECK(ghost_cls(kPcHvSet | kPcBufwBind, false, false) == GhostCls::Keep);
    CHECK(ghost_cls(kPcHvSet | kPcBufwBind | kPcTs, true, false) == GhostCls::Keep);
    CHECK(ghost_cls(kPcHvStore, false, false) == GhostCls::Keep);
    // either half alone is no store
    CHECK(ghost_cls(kPcHvSet, false, false) == GhostCls::Drop);
    CHECK(ghost_cls(kPcBufwBind, false, false) == GhostCls::Drop);
    // timestamps only: the replay stub, or whole when the note is unusable
    CHECK(ghost_cls(kPcTs, true, false) == GhostCls::Stub);
    CHECK(ghost_cls(kPcTs | kPcBufwBind, true, false) == GhostCls::Stub);
    CHECK(ghost_cls(kPcTs, false, false) == GhostCls::Over);
    // the negative control drops query and timestamp lists whatever else they carry
    CHECK(ghost_cls(kPcTs, true, true) == GhostCls::Drop);
    CHECK(ghost_cls(kPcQuery | kPcTs, false, true) == GhostCls::Drop);
    CHECK(ghost_cls(kPcEvent, false, true) == GhostCls::Keep);
}

TEST_CASE("pair: ghost mode replay stub is built only where a stub can ever be used (P4b)") {
    CHECK(ghost_stub_possible(kPcTs));
    CHECK(ghost_stub_possible(kPcTs | kPcRender));
    CHECK_FALSE(ghost_stub_possible(0));  // no timestamp: no note
    for (uint32_t f : {kPcQuery, kPcEvent, kPcMarker, kPcHvDst, kPcGpuWait, kPcAddrStore, kPcUnknown, kPcHvStore})
        CHECK_FALSE(ghost_stub_possible(kPcTs | f));
    CHECK_FALSE(ghost_stub_possible(kPcTs | kPcHvSet | kPcBufwBind));  // a shader store into host-visible memory (hv_store)
    for (uint32_t f : {kPcBufwBind, kPcBufwDst, kPcBufwXfb}) CHECK_FALSE(ghost_stub_possible(kPcTs | f));  // runs on both cards
    // whatever the build decides, a recording it skips is never classed as a stub
    CHECK(ghost_cls(kPcTs | kPcBufwBind, false, false) == GhostCls::Over);
}
