#include "doctest/doctest.h"

#include "present_logic.h"

using namespace wdbt;
using namespace wdbt::pp;

namespace {

// The RX 9070 XT on RADV (facts.md section 5), with present support as the probe would report it.
std::vector<QFam> radv(bool f1_present) {
    return {{0, kQGraphics | kQCompute | kQTransfer | 0x8, 1, true},
            {1, kQCompute | kQTransfer | 0x8, 4, f1_present},
            {2, 0x20 /*VIDEO_DECODE*/, 1, false},
            {3, 0x40 /*VIDEO_ENCODE*/, 1, false},
            {4, 0x8 /*SPARSE_BINDING*/, 1, false}};
}

Summary sum_of(std::initializer_list<double> v) {
    Stats s;
    for (double x : v) s.add(x);
    return summarise(s);
}

// p95 defaults to the median: a tight distribution unless a test says otherwise.
Timing timing(double alone, double behind_p50, double behind_p99, double backlog, size_t late = 0, size_t n = 200,
              double behind_p95 = -1) {
    Timing t;
    t.ok = true;
    t.x_alone = sum_of({alone});
    t.x_behind.n = n;
    t.x_behind.p50 = behind_p50;
    t.x_behind.p95 = behind_p95 < 0 ? behind_p50 : behind_p95;
    t.x_behind.p99 = behind_p99;
    t.x_behind_late = late;
    t.backlog = sum_of({backlog});
    return t;
}

CandidateResult ok_cand(uint32_t fam, const Timing& t) {
    CandidateResult c;
    c.family = fam;
    c.present_ok = true;
    c.modes_ok = "concurrent,exclusive";
    c.timing = t;
    return c;
}

}  // namespace

TEST_CASE("plan_queues: RADV picks family 0 as G and family 1 as the candidate; video and sparse-only are not") {
    QueuePlan p = plan_queues(radv(true));
    CHECK(p.g == 0);
    REQUIRE(p.x_present.size() == 1);
    CHECK(p.x_present[0] == 1);
    CHECK(p.x_nopresent.empty());
    p = plan_queues(radv(false));
    CHECK(p.x_present.empty());
    REQUIRE(p.x_nopresent.size() == 1);
    CHECK(p.x_nopresent[0] == 1);
}

TEST_CASE("plan_queues: lavapipe has one family with one queue, so no candidate") {
    const QueuePlan p = plan_queues({{0, kQGraphics | kQCompute | kQTransfer, 1, true}});
    CHECK(p.g == 0);
    CHECK(p.x_present.empty());
    CHECK(p.x_nopresent.empty());
}

TEST_CASE("plan_queues: G prefers a graphics family that presents; graphics-only and compute-only imply transfer") {
    const QueuePlan p = plan_queues({{0, kQGraphics, 1, false}, {1, kQGraphics | kQCompute, 1, true}, {2, kQCompute, 2, true},
                                     {3, kQTransfer, 1, false}, {4, kQTransfer, 0, true}});
    CHECK(p.g == 1);
    CHECK(p.x_present == std::vector<uint32_t>{2});
    CHECK(p.x_nopresent == std::vector<uint32_t>{0, 3});  // family 4 has no queues
    CHECK(can_transfer(kQGraphics));
    CHECK(can_transfer(kQCompute));
    CHECK_FALSE(can_transfer(0x20));
}

TEST_CASE("plan_queues: no graphics family at all") {
    CHECK(plan_queues({{0, kQCompute | kQTransfer, 2, true}}).g == -1);
}

TEST_CASE("copy_region_ok: granularity rules") {
    const Ext3 img{2560, 1440, 1};
    CHECK(copy_region_ok({1, 1, 1}, {0, 0, 0}, img, img));
    CHECK(copy_region_ok({0, 0, 0}, {0, 0, 0}, img, img));             // whole level only
    CHECK_FALSE(copy_region_ok({0, 0, 0}, {0, 0, 0}, {2560, 720, 1}, img));
    CHECK(copy_region_ok({8, 8, 1}, {0, 0, 0}, {2560, 1440, 1}, img));
    CHECK(copy_region_ok({64, 64, 1}, {0, 0, 0}, img, img));           // 1440 % 64 != 0 but reaches the edge
    CHECK_FALSE(copy_region_ok({64, 64, 1}, {0, 0, 0}, {2560, 700, 1}, img));
    CHECK_FALSE(copy_region_ok({8, 8, 1}, {4, 0, 0}, {8, 8, 1}, img));
    CHECK(copy_region_ok({8, 8, 1}, {8, 16, 0}, {8, 8, 1}, img));
    const Ext3 odd{2560, 2, 1};  // the degenerate XWayland extent seen on the target machine
    CHECK(copy_region_ok({8, 8, 1}, {0, 0, 0}, odd, odd));
}

TEST_CASE("calib_next: converges on a linear cost model and stays within bounds") {
    for (double per_pass : {0.001, 0.03, 0.4, 3.0, 19.0}) {
        CalibLimits lim;
        Calib c;
        c.iters = 64;
        while (!c.done) {
            const double ms = per_pass * c.passes * (c.iters / 64.0);
            calib_next(c, ms, lim);
            CHECK(c.passes >= 1);
            CHECK(c.passes <= lim.max_passes);
            CHECK(c.iters >= lim.min_iters);
            CHECK(c.iters <= lim.max_iters);
            REQUIRE(c.rounds <= lim.max_rounds);
        }
        CHECK(c.converged);
        CHECK(c.last_ms >= lim.target_ms * 0.75);
        CHECK(c.last_ms <= lim.target_ms * 1.25);
    }
}

TEST_CASE("calib_next: one pass too slow lowers iters; too slow even at min iters stops with a note") {
    CalibLimits lim;
    Calib c;
    c.iters = 64;
    calib_next(c, 100.0, lim);  // one pass, 5x too slow
    CHECK(c.passes == 1);
    CHECK(c.iters == 12);
    c.iters = lim.min_iters;
    calib_next(c, 100.0, lim);
    CHECK(c.done);
    CHECK_FALSE(c.converged);
    CHECK_FALSE(c.note.empty());
}

TEST_CASE("calib_next: too cheap at the pass cap raises iters, and stops at both caps") {
    CalibLimits lim;
    lim.max_passes = 100;
    lim.max_iters = 256;
    Calib c;
    c.passes = 50;
    c.iters = 64;
    calib_next(c, 0.5, lim);  // wants 2000 passes
    CHECK(c.passes == 100);
    CHECK(c.iters == 256);
    calib_next(c, 2.0, lim);
    CHECK(c.done);
    CHECK_FALSE(c.converged);
}

TEST_CASE("calib_next: zero time grows, and the round cap ends an oscillating model") {
    CalibLimits lim;
    Calib c;
    calib_next(c, 0.0, lim);
    CHECK(c.passes == 16);
    Calib d;
    for (int i = 0; i < 100 && !d.done; ++i) calib_next(d, (i % 2) ? 1.0 : 100.0, lim);
    CHECK(d.done);
    CHECK(d.rounds == lim.max_rounds);
}

TEST_CASE("summarise: percentiles are the interpolated ones of Stats") {
    Stats s;
    for (int i = 1; i <= 100; ++i) s.add(i);
    const Summary m = summarise(s);
    CHECK(m.n == 100);
    CHECK(m.p50 == doctest::Approx(50.5));
    CHECK(m.p95 == doctest::Approx(95.05));
    CHECK(m.p99 == doctest::Approx(99.01));
    CHECK(m.max == 100);
    CHECK(m.mean == doctest::Approx(50.5));
    CHECK(summarise(Stats{}).n == 0);
    CHECK(safe_ratio(1, 0) == 0);
    CHECK(safe_ratio(3, 2) == doctest::Approx(1.5));
    CHECK(count_at_least({1, 30, 31, 2, 29.9}, 30) == 2);
    CHECK(count_at_least({}, 1) == 0);
}

TEST_CASE("summarise: with 60 samples one outlier moves p99 but not p95") {
    Stats s;
    for (int i = 0; i < 59; ++i) s.add(1.0);
    s.add(35.0);
    const Summary m = summarise(s);
    CHECK(m.p95 == doctest::Approx(1.0));
    CHECK(m.p99 > 10.0);
}

TEST_CASE("max_late: 2% of n, rounded down") {
    CHECK(max_late(15) == 0);
    CHECK(max_late(60) == 1);
    CHECK(max_late(200) == 4);
    CHECK(max_late(0) == 0);
}

TEST_CASE("share_deadline: capped, shared by weight, floored") {
    CHECK(share_deadline(400, 1, 10, 20, 5) == doctest::Approx(20));     // plenty left: the cap
    CHECK(share_deadline(100, 1, 10, 20, 5) == doctest::Approx(10));     // the share
    CHECK(share_deadline(100, 4, 10, 120, 5) == doctest::Approx(40));    // test 3 weighs 4
    CHECK(share_deadline(10, 1, 10, 20, 5) == doctest::Approx(5));       // never below the floor
    CHECK(share_deadline(30, 1, 0, 20, 5) == doctest::Approx(20));       // no weight left: the remainder, capped
    // The RADV plan (G control + 6 X variants at weight 1, one test 3 at weight 4) inside a 390 s budget: the deadlines add
    // up to no more than the budget.
    double left = 390, w = 7 + 4, used = 0;
    for (int i = 0; i < 7; ++i) {
        const double d = share_deadline(left, 1, w, 20, 5);
        used += d;
        left -= d;
        w -= 1;
    }
    used += share_deadline(left, 4, w, 120, 5);
    CHECK(used <= 390);
}

TEST_CASE("t2_outcome: refusals, throttling and environment failures are told apart") {
    T2Counts c;
    c.swap_created = true;
    c.want = 60;
    c.frames = c.presents_ok = 60;
    c.verify_ok = 16;
    CHECK(t2_outcome(c) == T2Outcome::Pass);

    T2Counts slow = c;  // FIFO behind a hidden window: the deadline stops it, no error
    slow.frames = slow.presents_ok = 29;
    slow.verify_ok = 8;
    slow.deadline_hit = true;
    CHECK(t2_outcome(slow) == T2Outcome::Throttled);
    CHECK(t2_ok(T2Outcome::Throttled));
    slow.presents_ok = slow.frames = 5;  // too few to call it working
    CHECK(t2_outcome(slow) == T2Outcome::Broken);
    slow.presents_ok = slow.frames = 20;
    slow.verify_ok = 0;  // nothing verified although it could have been
    CHECK(t2_outcome(slow) == T2Outcome::Broken);
    slow.verify_possible = false;
    CHECK(t2_outcome(slow) == T2Outcome::Throttled);

    T2Counts e = c;
    e.present_errors = 1;
    e.presents_ok = 59;
    CHECK(t2_outcome(e) == T2Outcome::Refused);
    e = c;
    e.swap_created = false;
    e.swap_refused = true;
    CHECK(t2_outcome(e) == T2Outcome::Refused);
    e = c;
    e.verify_bad = 1;
    CHECK(t2_outcome(e) == T2Outcome::Mismatch);
    e = c;
    e.window_unusable = true;  // OUT_OF_DATE again after the recreation, or a 0x0 window
    CHECK(t2_outcome(e) == T2Outcome::Broken);
    e = c;
    e.acquire_fail = 1;
    e.frames = e.presents_ok = 12;
    CHECK(t2_outcome(e) == T2Outcome::Broken);
    e = c;
    e.exception = true;
    CHECK(t2_outcome(e) == T2Outcome::Broken);
    CHECK(std::string(t2_outcome_name(T2Outcome::Throttled)) == "pass_throttled");
    CHECK(std::string(t2_outcome_name(T2Outcome::Broken)) == "incomplete");
}

TEST_CASE("timing_verdict: concurrent, serialised, partial, slowed, too short, incomplete") {
    CHECK(timing_verdict(timing(0.5, 0.7, 2.0, 60)).rank == Rank::Ok);
    CHECK(timing_verdict(timing(0.5, 58, 61, 60, 200)).rank == Rank::Serialised);
    const Verdict partial = timing_verdict(timing(0.5, 20, 40, 60, 40));
    CHECK(partial.rank == Rank::Serialised);
    CHECK(partial.reason.find("partly") != std::string::npos);
    // Good median, but 10 of 200 copies waited: more than 2%.
    const Verdict tail = timing_verdict(timing(0.5, 0.7, 40, 60, 10));
    CHECK(tail.rank == Rank::Serialised);
    CHECK(tail.reason.find("2%") != std::string::npos);
    // Good median, two hiccups in 200 (a compositor burst): p99 is large but the verdict holds.
    CHECK(timing_verdict(timing(0.5, 0.7, 35, 60, 2)).rank == Rank::Ok);
    // The reviewer's case: not serialised (under 25% of the backlog) but far too slow for pacing.
    const Verdict slowed = timing_verdict(timing(0.6, 12, 25, 60, 0, 200, 14));
    CHECK(slowed.rank == Rank::Slowed);
    CHECK(slowed.reason.find("3x") != std::string::npos);
    // Median within max(3x, +2 ms) but p95 over 4 ms.
    const Verdict tail_slow = timing_verdict(timing(0.6, 1.5, 9, 60, 0, 200, 6));
    CHECK(tail_slow.rank == Rank::Slowed);
    CHECK(tail_slow.reason.find("p95") != std::string::npos);
    CHECK(timing_verdict(timing(0.6, 2.5, 3.9, 60, 0, 200, 3.5)).rank == Rank::Ok);  // +1.9 ms: within alone + 2 ms
    CHECK(std::string(verdict_name(Rank::Slowed)) == "own_queue_concurrent_but_slowed");
    CHECK(timing_verdict(timing(0.5, 0.6, 0.7, 2.0)).rank == Rank::Fail);     // backlog under 10 ms
    CHECK(timing_verdict(timing(5.0, 5.0, 5.0, 20.0)).rank == Rank::Fail);    // backlog under 5x the copy
    Timing t = timing(0.5, 0.7, 2.0, 60);
    t.ok = false;
    CHECK(timing_verdict(t).rank == Rank::Fail);
    // The reason carries n so a reader can judge the tail.
    CHECK(timing_verdict(timing(0.5, 0.7, 2.0, 60)).reason.find("n=200") != std::string::npos);
}

TEST_CASE("decide: verdict ladder") {
    VerdictIn in;
    in.fams = {{0, kQGraphics | kQCompute | kQTransfer, 1, true}};
    CHECK(decide(in).rank == Rank::NoSecondFamily);
    in.surface_real = false;
    CHECK(decide(in).rank == Rank::NoSecondFamily);  // the families alone decide this

    in.fams = radv(true);
    CHECK(decide(in).rank == Rank::Skip);
    in.surface_real = true;
    CHECK(decide(in).rank == Rank::Fail);  // no candidate tested
    in.fams = radv(false);
    CHECK(decide(in).rank == Rank::PresentRefused);

    in.fams = radv(true);
    CandidateResult c;
    c.family = 1;
    c.present_ok = false;
    c.refused = true;
    c.present_error = "VK_ERROR_SURFACE_LOST_KHR";
    in.cands = {c};
    Verdict v = decide(in);
    CHECK(v.rank == Rank::PresentRefused);
    CHECK(v.reason.find("SURFACE_LOST") != std::string::npos);

    c.verify_bad = true;
    in.cands = {c};
    CHECK(decide(in).rank == Rank::Fail);

    c = ok_cand(1, timing(0.5, 0.7, 2.0, 60));
    in.cands = {c};
    v = decide(in);
    CHECK(v.rank == Rank::Ok);
    CHECK(v.reason.find("present ok (concurrent,exclusive)") != std::string::npos);
    c.timing = timing(0.5, 59, 61, 60, 200);
    in.cands = {c};
    CHECK(std::string(verdict_name(decide(in).rank)) == "own_queue_presents_but_serialised");

    // Two candidates: the better one decides.
    CandidateResult good = ok_cand(2, timing(0.5, 0.6, 1.0, 60));
    in.fams.push_back({5, kQTransfer, 1, true});
    in.cands = {c, good};
    v = decide(in);
    CHECK(v.rank == Rank::Ok);
    CHECK(v.reason.find("family 2") != std::string::npos);

    in.setup_ok = false;
    CHECK(decide(in).rank == Rank::Fail);
}

TEST_CASE("decide: an incomplete run is not a refusal") {
    VerdictIn in;
    in.fams = radv(true);
    CandidateResult c;
    c.family = 1;
    c.present_error = "CONCURRENT: deadline reached after 3 frames";  // no driver refusal anywhere
    in.cands = {c};
    Verdict v = decide(in);
    CHECK(v.rank == Rank::Fail);
    CHECK(v.reason.find("without a refusal") != std::string::npos);

    // The G-only control failed too: the environment, whatever X's runs said.
    c.refused = true;
    in.cands = {c};
    in.g_control_ok = false;
    v = decide(in);
    CHECK(v.rank == Rank::Fail);
    CHECK(v.reason.find("G-only control") != std::string::npos);

    // Throttled presents still answer the present question.
    c = ok_cand(1, timing(0.5, 0.7, 2.0, 60));
    c.throttled = true;
    in.g_control_ok = true;
    in.cands = {c};
    v = decide(in);
    CHECK(v.rank == Rank::Ok);
    CHECK(v.reason.find("throttled") != std::string::npos);
}

TEST_CASE("decide: a test 3 wedge or a later timeout keeps the test 2 evidence") {
    VerdictIn in;
    in.fams = radv(true);
    CandidateResult c = ok_cand(1, Timing{});
    c.modes_ok = "concurrent";
    c.timing_error = "wedged: fence not signalled";
    in.cands = {c};
    Verdict v = decide(in);
    CHECK(v.rank == Rank::Fail);
    CHECK(v.reason.find("family 1: present ok (concurrent)") != std::string::npos);
    CHECK(v.reason.find("wedged") != std::string::npos);

    in.setup_ok = false;
    in.setup_error = "timeout: device wedged";
    v = decide(in);
    CHECK(v.rank == Rank::Fail);
    CHECK(v.reason.find("family 1 present ok (concurrent)") == 0);
    CHECK(v.reason.find("then timeout") != std::string::npos);
    CHECK(present_evidence({}).empty());
}

TEST_CASE("verdict names and exit codes") {
    CHECK(std::string(verdict_name(Rank::Ok)) == "own_queue_ok");
    CHECK(std::string(verdict_name(Rank::NoSecondFamily)) == "no_second_family");
    CHECK(std::string(verdict_name(Rank::PresentRefused)) == "present_refused");
    CHECK(std::string(verdict_name(Rank::Skip)) == "skip");
    CHECK(std::string(verdict_name(Rank::Fail)) == "fail");
    CHECK(exit_code(Rank::Ok) == 0);
    CHECK(exit_code(Rank::Serialised) == 0);
    CHECK(exit_code(Rank::Slowed) == 0);
    CHECK(exit_code(Rank::NoSecondFamily) == 0);
    CHECK(exit_code(Rank::PresentRefused) == 0);
    CHECK(exit_code(Rank::Skip) == 3);
    CHECK(exit_code(Rank::Fail) == 1);
    CHECK(std::string(verdict_name(Rank::Inconclusive)) == "inconclusive");
    CHECK(exit_code(Rank::Inconclusive) == 1);
}

TEST_CASE("decide: a swapchain smaller than the requested window is inconclusive, never a pass") {
    VerdictIn in;
    in.fams = radv(true);
    CandidateResult c;
    c.family = 1;
    c.present_ok = true;
    c.modes_ok = "concurrent,exclusive";
    c.timing = timing(0.05, 0.05, 0.1, 28.5);
    in.cands = {c};
    in.req_w = 2560;
    in.req_h = 1440;
    CHECK(decide(in).rank == Rank::Ok);
    in.surface_mismatch = "2560x2";  // KWin on XWayland, 2026-11-18
    const Verdict v = decide(in);
    CHECK(v.rank == Rank::Inconclusive);
    CHECK(v.reason.find("inconclusive: surface 2560x2 (requested 2560x1440)") == 0);
    CHECK(v.reason.find("family 1 present ok") != std::string::npos);
    CHECK(exit_code(v.rank) == 1);
}

TEST_CASE("parse_wxh") {
    uint32_t w = 0, h = 0;
    CHECK(parse_wxh("2560x1440", &w, &h));
    CHECK(w == 2560);
    CHECK(h == 1440);
    CHECK_FALSE(parse_wxh("2560", &w, &h));
    CHECK_FALSE(parse_wxh("0x10", &w, &h));
    CHECK_FALSE(parse_wxh("x10", &w, &h));
    CHECK_FALSE(parse_wxh("10x", &w, &h));
    CHECK_FALSE(parse_wxh("99999x10", &w, &h));
}
