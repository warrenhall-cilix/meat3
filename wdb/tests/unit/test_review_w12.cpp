// Independent review of the learning run (rulings 63-65), lane w12: failing tests that prove findings. No fixes here.
// Each case states what it shows; the runtime glue it stands for is named (afr_depsync.cpp learn_judge).
#include <doctest/doctest.h>

#include <string>
#include <vector>

#include "layer/mirror/afr_learn_logic.h"

using namespace wdb::mirror::afr::learn;

namespace {
Sample exact_frame(uint64_t f) {
    Sample s;
    s.frame = f;
    s.px = 128 * 72;
    return s;
}
Sample differing_frame(uint64_t f, uint64_t diff_px, uint32_t max_delta) {
    Sample s = exact_frame(f);
    s.exact = false;
    s.diff_px = diff_px;
    s.max_delta = max_delta;
    return s;
}
}  // namespace

// W12-F1. Two equal cards give an exact floor. A control trial (nothing spoiled) whose B frames differ means B is no longer
// comparable with A (e.g. a buffer the repair cannot reach kept the traces of the previous trial's spoil). learn_judge
// (afr_depsync.cpp, `if (L.control) ... if (j.v != NotNeeded) ... add_floor(L.floor, s)`) then raises the floor to those frames,
// for the rest of the run. Every later trial whose spoil changes the frame by less than the diverged control did is then judged
// not needed, and its images are written policy=discard: owner mode with that profile leaves needed images out.
TEST_CASE("w12 learn: one control trial that differs must not let a later needed image's trial pass as not needed") {
    Floor f;
    for (uint64_t i = 0; i < 30; ++i) add_floor(f, exact_frame(i));  // the baseline on two equal cards
    REQUIRE(f.exact);
    // The control trial: nothing spoiled, B diverged (wide, large differences).
    std::vector<Sample> control;
    for (uint64_t i = 100; i < 130; ++i) control.push_back(differing_frame(i, 4000, 200));
    const Judgement jc = judge(f, control, 15);
    REQUIRE(jc.v != Verdict::NotNeeded);
    const Floor base = f;                                    // learn_judge keeps the baseline's floor (Learn::base)
    for (const Sample& s : control) add_floor(f, s);  // what learn_judge does with a control that differs
    // A later search trial of a group holding a history image: spoiling it changes 1500 texels by up to 120 in every frame.
    std::vector<Sample> trial;
    for (uint64_t i = 200; i < 230; ++i) trial.push_back(differing_frame(i, 1500, 120));
    const Judgement jt = judge_trial(base, f, trial, 15);  // what learn_judge calls for a search or level trial (fix of W12-F1)
    CHECK_MESSAGE(jt.v != Verdict::NotNeeded, "a trial whose spoil changed every frame was judged not_needed (why=" << std::string(jt.why) << ")");
    CHECK(std::string(jt.why) == "within_control_floor");
    // An exact trial is still not needed after the raise, and with no control that differed judge_trial is judge.
    std::vector<Sample> same;
    for (uint64_t i = 300; i < 330; ++i) same.push_back(exact_frame(i));
    CHECK(judge_trial(base, f, same, 15).v == Verdict::NotNeeded);
    CHECK(judge_trial(base, base, trial, 15).v == judge(base, trial, 15).v);
    // Above the raised floor (clearly more texels than the worst control): needed.
    std::vector<Sample> big;
    for (uint64_t i = 400; i < 430; ++i) big.push_back(differing_frame(i, 20000, 250));
    CHECK(judge_trial(base, f, big, 15).v == Verdict::Needed);
}

// W12-F2. Halving search: a group whose spoil changed the frame is split; when neither half alone changes it (two images that
// cover for each other, or a difference that needs both stale at once), Search::result clears both halves and every member is
// written policy=discard. In owner mode both are then left out together, which is the case the group trial showed wrong. The
// level search of ruling 65 guards the same situation (levels_done: "levels_inconsistent", the image stays whole); the image
// search does not.
TEST_CASE("w12 learn search: a group that changed the frame is not cleared entirely when each half alone changes nothing") {
    Search s(8);
    s.add(0);
    s.add(1);
    std::vector<uint32_t> g = s.next();
    REQUIRE(g.size() == 2);
    s.result(g, {true, true}, Verdict::Needed);  // both spoiled: B's frames differ above the exact floor
    std::vector<uint32_t> h1 = s.next();
    REQUIRE(h1.size() == 1);
    s.result(h1, {true}, Verdict::NotNeeded);
    std::vector<uint32_t> h2 = s.next();
    REQUIRE(h2.size() == 1);
    s.result(h2, {true}, Verdict::NotNeeded);
    REQUIRE(s.idle());
    const bool both_discarded = s.state(0) == State::NotNeeded && s.state(1) == State::NotNeeded;
    CHECK_MESSAGE(!both_discarded, "both members of a group that changed the frame were judged not_needed (policy=discard)");
}

// W12-F2, more: only the halves' tried members are reopened; a half that kept something (needed) leaves its sibling's not needed;
// a level-style search (pending groups, no split pair) is unchanged; take_reopened() names the reopened members once.
TEST_CASE("w12 learn search: reopened members are uncertain and named; a needed half leaves its sibling not needed") {
    {
        Search s(8);
        s.add(0), s.add(1);
        std::vector<uint32_t> g = s.next();
        s.result(g, {true, true}, Verdict::Needed);
        std::vector<uint32_t> h1 = s.next();
        s.result(h1, {true}, Verdict::NotNeeded);
        std::vector<uint32_t> h2 = s.next();
        s.result(h2, {true}, Verdict::NotNeeded);
        CHECK(s.state(0) == State::Uncertain);
        CHECK(s.state(1) == State::Uncertain);
        CHECK(synchronise(s.state(0)));
        CHECK(s.take_reopened().size() == 2);
        CHECK(s.take_reopened().empty());
    }
    {
        Search s(8);
        for (uint32_t i = 0; i < 4; ++i) s.add(i);
        std::vector<uint32_t> g = s.next();
        REQUIRE(g.size() == 4);
        s.result(g, {true, true, true, true}, Verdict::Needed);
        std::vector<uint32_t> a = s.next();  // [0,1]
        s.result(a, {true, true}, Verdict::NotNeeded);
        std::vector<uint32_t> b = s.next();  // [2,3]
        s.result(b, {true, true}, Verdict::Needed);
        std::vector<uint32_t> b1 = s.next();  // [2]
        s.result(b1, {true}, Verdict::Needed);
        std::vector<uint32_t> b2 = s.next();  // [3]
        s.result(b2, {true}, Verdict::NotNeeded);
        REQUIRE(s.idle());
        CHECK(s.state(0) == State::NotNeeded);
        CHECK(s.state(1) == State::NotNeeded);
        CHECK(s.state(2) == State::Needed);
        CHECK(s.state(3) == State::NotNeeded);
        CHECK(s.take_reopened().empty());
    }
    {
        Search s(2);  // the level search: the first groups come from pending, not from a split
        for (uint32_t i = 0; i < 4; ++i) s.add(i);
        std::vector<uint32_t> a = s.next();
        s.result(a, {true, true}, Verdict::NotNeeded);
        std::vector<uint32_t> b = s.next();
        s.result(b, {true, true}, Verdict::Needed);  // [2,3] needed, then each alone not needed: both kept (uncertain)
        std::vector<uint32_t> b1 = s.next();
        s.result(b1, {true}, Verdict::NotNeeded);
        std::vector<uint32_t> b2 = s.next();
        s.result(b2, {true}, Verdict::NotNeeded);
        CHECK(s.state(0) == State::NotNeeded);
        CHECK(s.state(2) == State::Uncertain);
        CHECK(s.state(3) == State::Uncertain);
    }
}
