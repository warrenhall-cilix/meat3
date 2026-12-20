// The deferred handover's legs (src/layer/mirror/afr_handover_split.h; docs/AFR.md 12.9): B's rendering separated from the
// transfer, the sums and the appended AFR_STATS fields.
#include <doctest/doctest.h>

#include <string>

#include "layer/mirror/afr_handover_split.h"

using namespace wdb::mirror::afr::split;

namespace {
constexpr uint64_t kUs = 1000;
}

TEST_CASE("afr_handover_split: GPU ticks to ns, masked to the valid bits") {
    uint64_t ns = 0;
    CHECK(ticks_to_ns(1000, 1400, 64, 10.0f, &ns));
    CHECK(ns == 4000);
    CHECK_FALSE(ticks_to_ns(1400, 1000, 64, 10.0f, &ns));  // backwards on a 64-bit counter: unusable
    CHECK(ticks_to_ns(0xfffffff0ull, 0x10ull, 32, 1.0f, &ns));  // one wrap of a 32-bit counter
    CHECK(ns == 0x20);
    CHECK_FALSE(ticks_to_ns(0, 10, 0, 1.0f, &ns));    // no timestamps on the family
    CHECK_FALSE(ticks_to_ns(0, 10, 64, 0.0f, &ns));   // no period
}

TEST_CASE("afr_handover_split: a FIFO handover on the mismatched pair: the wait is B's rendering, not the transfer") {
    // Enqueued at 0, taken at 20 us, B's fence seen at 2170 us (wait 2150), copy-in submitted at 2200 us, B's copy-out took 400 us
    // on B's GPU, the own queue's copy-in 500 us.
    const Legs l = legs(0, 20 * kUs, 2150 * kUs, 2170 * kUs, 2200 * kUs, 0, 2200 * kUs, true, 400 * kUs, 500 * kUs);
    CHECK(l.queued_ns == 20 * kUs);
    CHECK(l.b_render_ns == 1750 * kUs);
    CHECK(l.b_copyout_ns == 400 * kUs);
    CHECK(l.after_b_ns == 30 * kUs);
    CHECK(l.copyin_ns == 500 * kUs);
    CHECK(l.queued_ns + l.b_render_ns + l.b_copyout_ns + l.after_b_ns == l.total_ns);  // every microsecond of handover_us
    Sums s;
    s.add(l);
    char buf[512];
    REQUIRE(format(buf, sizeof buf, s) > 0);
    const std::string t(buf);
    CHECK(t == " handover_split=1 handover_ts=1 handover_us_avg=2200 handover_queued_us_avg=20 handover_b_render_us_avg=1750 "
               "handover_b_copyout_us_avg=400 handover_after_b_us_avg=30 handover_copyin_us_avg=500 handover_xfer_us_avg=930");
}

TEST_CASE("afr_handover_split: B already done when the thread looks; no timestamps; diagnostics left out") {
    // The copy-out finished before the wait began: the wait (5 us) is all copy-out, nothing is B's rendering.
    Legs l = legs(0, 900 * kUs, 5 * kUs, 905 * kUs, 950 * kUs, 0, 950 * kUs, true, 400 * kUs, 0);
    CHECK(l.b_render_ns == 0);
    CHECK(l.queued_ns == 900 * kUs);
    // No timestamps on B: the B legs stay 0 and are not averaged.
    l = legs(0, 10 * kUs, 2000 * kUs, 2010 * kUs, 2040 * kUs, 0, 2040 * kUs, false, 0, 0);
    CHECK(l.b_render_ns == 0);
    CHECK(l.b_copyout_ns == 0);
    Sums s;
    s.add(l);
    char buf[512];
    REQUIRE(format(buf, sizeof buf, s) > 0);
    CHECK(std::string(buf).find(" handover_ts=0 ") != std::string::npos);
    CHECK(std::string(buf).find(" handover_b_render_us_avg=0 ") != std::string::npos);
    CHECK(std::string(buf).find(" handover_after_b_us_avg=30 ") != std::string::npos);
    // The DEBUG scan / verify between the fence and the copy-in are left out of after_b (as of handover_us).
    l = legs(0, 0, 100 * kUs, 100 * kUs, 400 * kUs, 250 * kUs, 150 * kUs, true, 50 * kUs, 0);
    CHECK(l.after_b_ns == 50 * kUs);
    CHECK(l.queued_ns == 0);  // no head stamp
    // Saturation: a stamp out of order never wraps.
    l = legs(100, 50, 0, 200, 150, 0, 0, true, 10, 0);
    CHECK(l.queued_ns == 0);
    CHECK(l.after_b_ns == 0);
}
