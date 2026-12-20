// AFR screen timing (src/layer/mirror/afr_screen.h): the knob, the device / swapchain gates, the SPSC ring and the
// statistics on synthetic traces.
#include <doctest/doctest.h>

#include <cstring>
#include <string>

#include "layer/mirror/afr_screen.h"

using namespace wdb::mirror::afr::screen;

namespace {
constexpr uint64_t kMs = 1'000'000;
constexpr uint64_t kT0 = 1'000'000'000;

Released rel(uint64_t id, uint8_t owner, uint64_t t_release, uint64_t t_kick = 0) {
    Released r;
    r.id = id;
    r.frame = id;
    r.owner = owner;
    r.t_release = t_release;
    r.t_kick = t_kick;
    return r;
}
uint64_t pm(const ScreenStats& s) { return wdb::mirror::afr::pace::per_mille(s.alt_num_ns.load(), s.alt_den_ns.load()); }
}  // namespace

TEST_CASE("afr_screen: knob") {
    CHECK(parse_knob("0") == false);
    CHECK(parse_knob("1") == true);
    CHECK(parse_knob("on") == true);
    CHECK(!parse_knob("2").has_value());
    CHECK(std::strcmp(to_string(Source::PresentWait), "present_wait") == 0);
    CHECK(std::strcmp(to_string(Source::PresentTiming), "present_timing") == 0);
}

TEST_CASE("afr_screen: device gate and the application's own ids") {
    DeviceCaps c;
    CHECK(device_off(false, c) == Off::Disabled);
    CHECK(device_off(true, c) == Off::NoExtension);  // lavapipe without the extensions: one line, nothing else
    c.has_present_id = c.has_present_wait = true;
    CHECK(device_off(true, c) == Off::NoFeature);
    c.feat_present_id = c.feat_present_wait = true;
    CHECK(device_off(true, c) == Off::None);
    CHECK(layer_owns_ids(true, false));
    CHECK_FALSE(layer_owns_ids(true, true));  // the application's ids pass through untouched
    CHECK_FALSE(layer_owns_ids(false, false));
}

TEST_CASE("afr_screen: ring is bounded, FIFO, and drops when full") {
    SpscRing<4> r;
    for (uint64_t i = 1; i <= 4; ++i) CHECK(r.push(rel(i, 0, i)));
    CHECK_FALSE(r.push(rel(5, 0, 5)));
    Released o;
    for (uint64_t i = 1; i <= 4; ++i) {
        REQUIRE(r.pop(o));
        CHECK(o.id == i);
    }
    CHECK_FALSE(r.pop(o));
    CHECK(r.push(rel(6, 0, 6)));
    CHECK(r.size() == 1);
}

TEST_CASE("afr_screen: even cadence has zero alternation; uneven A/B cadence shows it") {
    Tracker even;
    for (uint64_t i = 1; i <= 100; ++i) even.on_screen(rel(i, i & 1, kT0 + i * 8 * kMs), kT0 + i * 8 * kMs + 3 * kMs);
    const ScreenStats& s = even.stats();
    CHECK(s.reported.load() == 100);
    CHECK(s.interval.count() == 99);
    CHECK(pm(s) == 0);
    CHECK(s.interval.percentile_ns(50) >= 8 * kMs);
    CHECK(s.interval.percentile_ns(50) <= 8 * kMs + 250'000);
    CHECK(s.rel2scr.percentile_ns(50) >= 3 * kMs);

    // 4 ms, 12 ms, 4 ms, ...: |12-4| / 12 and |4-12| / 4 alternate: sum diff 8 per interval, mean 8 => 1000 pm.
    Tracker uneven;
    uint64_t t = kT0;
    for (uint64_t i = 1; i <= 101; ++i) {
        t += (i & 1) ? 4 * kMs : 12 * kMs;
        uneven.on_screen(rel(i, i & 1, t - kMs), t);
    }
    CHECK(pm(uneven.stats()) >= 990);
    CHECK(pm(uneven.stats()) <= 1010);
}

TEST_CASE("afr_screen: age per device, misses break the chain, reorder is counted once") {
    Tracker tr;
    tr.on_screen(rel(1, 0, kT0 + 10 * kMs, kT0), kT0 + 20 * kMs);            // A: age 20 ms
    tr.on_screen(rel(2, 1, kT0 + 18 * kMs, kT0 + 2 * kMs), kT0 + 30 * kMs);  // B: age 28 ms
    tr.on_missed(rel(3, 0, kT0 + 26 * kMs));
    tr.on_screen(rel(4, 1, kT0 + 34 * kMs), kT0 + 50 * kMs);  // no kick: no age; interval chain broken by 3
    tr.on_screen(rel(5, 0, kT0 + 42 * kMs), kT0 + 45 * kMs);  // before 4's screen time: reordered
    tr.on_screen(rel(6, 1, kT0 + 50 * kMs), kT0 + 58 * kMs);
    const ScreenStats& s = tr.stats();
    CHECK(s.reported.load() == 5);
    CHECK(s.missed.load() == 1);
    CHECK(s.reorder.load() == 1);
    CHECK(s.age_n[0].load() == 1);
    CHECK(s.age_n[1].load() == 1);
    CHECK(s.age[0].max_ns() == 20 * kMs);
    CHECK(s.age[1].max_ns() == 28 * kMs);
    // Intervals: 1->2 (10 ms) and 5->6 (13 ms, from 5's own time); 3 missing and 4->5 negative record none.
    CHECK(s.interval.count() == 2);
    CHECK(s.interval.max_ns() == 13 * kMs);
}

TEST_CASE("afr_screen: release counters and the line") {
    Tracker tr;
    tr.count_release(true);
    tr.count_release(false);
    tr.on_screen(rel(1, 0, kT0, kT0 - kMs), kT0 + kMs);
    tr.on_screen(rel(2, 0, kT0 + 5 * kMs), kT0 + 4 * kMs);  // screen before release: clock mismatch, counted only
    char buf[2048];
    const int n = format_line(buf, sizeof buf, "periodic", 0, 0x1234, Source::PresentWait, "fifo", tr.stats());
    REQUIRE(n > 0);
    REQUIRE(static_cast<size_t>(n) < sizeof buf);
    const std::string l(buf);
    CHECK(l.rfind("AFR_SCREEN why=periodic dev=D0 sc=0x1234 src=present_wait present_mode=fifo released=2 reported=2 missed=0 dropped=1 ", 0) == 0);
    CHECK(l.find("late_report=1") != std::string::npos);
    CHECK(l.find("age_b_us_p99=0") != std::string::npos);
    CHECK(l.find(" wait_timeouts=0 wait_errors=0 wait_err=0 wait_retired=0") != std::string::npos);  // appended, pacing study 14
    CHECK(l.find(" wait_retired=0 wait_lost_timeouts=0") != std::string::npos);                       // appended, w7-handover
}

TEST_CASE("afr_screen: a present wait's error is the frame's; only a run of them ends the measurement (pacing study 14)") {
    CHECK_FALSE(wait_error_retires(1));  // FIFO on X11: one VK_ERROR_DEVICE_LOST from the wait, presents fine
    CHECK_FALSE(wait_error_retires(kRetireAfterErrors - 1));
    CHECK(wait_error_retires(kRetireAfterErrors));
}

TEST_CASE("afr_screen: Mesa's VK_ERROR_DEVICE_LOST at the wait's deadline is a timeout, an early one stays an error (w7-handover)") {
    constexpr uint64_t step = 20 * kMs;
    CHECK(lost_is_timeout(-4, step, step));               // returned at the deadline (Mesa < 26.2.6, x11_wait_for_present)
    CHECK(lost_is_timeout(-4, step + 3 * kMs, step));     // ... or late
    CHECK(lost_is_timeout(-4, 18 * kMs, step));           // 90 per cent of the bound
    CHECK_FALSE(lost_is_timeout(-4, 17 * kMs, step));
    CHECK_FALSE(lost_is_timeout(-4, 50'000, step));       // at once: a real loss (or anything else): the frame's miss
    CHECK_FALSE(lost_is_timeout(-1000000000, step, step));  // VK_ERROR_SURFACE_LOST_KHR is never re-read
    CHECK_FALSE(lost_is_timeout(2, step, step));          // VK_TIMEOUT itself
    CHECK_FALSE(lost_is_timeout(-4, step, 0));            // a zero timeout (a poll): no deadline to have passed
}

// ---- ruling 59: animation error, start-to-screen latency, start alternation ----------------------------------------
namespace {
Released relj(uint64_t id, uint8_t owner, uint64_t t_start, uint64_t t_release) {
    Released r = rel(id, owner, t_release);
    r.t_start = t_start;
    return r;
}
}  // namespace

TEST_CASE("afr_screen judder: even starts and even screens give no animation error") {
    Tracker tr;
    for (uint64_t k = 1; k <= 100; ++k) tr.on_screen(relj(k, k & 1, kT0 + k * 6 * kMs, kT0 + k * 6 * kMs + 3 * kMs), kT0 + k * 6 * kMs + 12 * kMs);
    const Judder j = judder(tr.stats());
    CHECK(j.anim_n == 99);
    CHECK(j.anim_p50_ns == 0);
    CHECK(j.anim_p95_ns == 0);
    CHECK(j.anim_pm_p95 == 0);
    CHECK(j.start_alt_pm == 0);
    CHECK(j.lat_n[0] == 50);
    CHECK(j.lat_n[1] == 50);
    CHECK(j.lat_p50_ns[0] == 12 * kMs);
    CHECK(j.lat_ab_diff_ns == 0);
}

TEST_CASE("afr_screen judder: starts in pairs shown evenly give half the period of error") {
    // The pair of pacing study 16: B's frame starts at 0, A's next at 0.6 ms; the screen shows one every 6 ms (period 12 ms).
    Tracker tr;
    for (uint64_t k = 0; k < 100; ++k) {
        const uint64_t pair = kT0 + (k / 2) * 12 * kMs;
        const uint64_t start = pair + (k & 1 ? 600'000 : 0);
        const uint64_t scr = kT0 + 20 * kMs + k * 6 * kMs;
        tr.on_screen(relj(k + 1, (k & 1) ? 0 : 1, start, scr - kMs), scr);
    }
    const Judder j = judder(tr.stats());
    // Start steps alternate 0.6 / 11.4 ms against screen steps of 6 ms: |error| 5.4 ms on every frame, 900 per mille of 6 ms.
    CHECK(j.anim_n == 99);
    CHECK(j.anim_p50_ns == 5'400'000);
    CHECK(j.anim_p95_ns == 5'400'000);
    CHECK(j.anim_pm_p50 == 900);
    CHECK(j.start_alt_pm == 1800);  // sum |11.4 - 0.6| / sum: (98 x 10.8) / (98 x 6) = 1.8
    // B's frames (the first of each pair) wait less than A's: latency alternates 20 and 25.4 ms.
    CHECK(j.lat_ab_diff_ns > 5'000'000);
    CHECK(j.lat_ab_diff_ns < 5'800'000);
    char buf[2048];
    REQUIRE(format_line(buf, sizeof buf, "periodic", 0, 1, Source::PresentWait, "immediate", tr.stats()) > 0);
    const std::string line(buf);
    CHECK(line.find(" wait_lost_timeouts=0 anim_n=99 anim_err_us_p50=5400 anim_err_us_p95=5400 anim_err_us_p99=5400 anim_pm_p50=900 "
                    "anim_pm_p95=900 lat_a_n=50 ") != std::string::npos);
    CHECK(line.find(" start_alt_pm=1800 anim_acq_n=0 anim_acq_us_p50=0 anim_acq_us_p95=0 anim_acq_pm_p95=0 acq_alt_pm=0") != std::string::npos);
}

TEST_CASE("afr_screen judder: even present returns, paired acquires: the acquire-based error is half the period") {
    // Pacing study 16 / ruling 59: the application's present returns every 6 ms, but B's frames wait 5.3 ms for their in-flight
    // fence before the acquire, so the acquires come in pairs. An application that samples its clock at the present's return
    // sees no error; one that samples after its fence wait sees 5.3 ms of error on every frame.
    Tracker tr;
    for (uint64_t k = 1; k <= 100; ++k) {
        Released r = relj(k, (k & 1) ? 1 : 0, kT0 + k * 6 * kMs, kT0 + k * 6 * kMs + 16 * kMs);
        r.t_acq = r.t_start + ((k & 1) ? 5'300'000 : 0);
        tr.on_screen(r, r.t_release + 500'000);
    }
    const Judder j = judder(tr.stats());
    CHECK(j.anim_p95_ns == 0);
    CHECK(j.anim_acq_n == 99);
    CHECK(j.anim_acq_p50_ns == 5'300'000);
    CHECK(j.anim_acq_pm_p95 == 883);
    CHECK(j.acq_alt_pm > 1700);
}

TEST_CASE("afr_screen judder: one late frame gives two errors of its lateness; a frame with no start breaks the chain") {
    Tracker tr;
    for (uint64_t k = 1; k <= 50; ++k) {
        const uint64_t late = k == 20 ? 3 * kMs : 0;
        tr.on_screen(relj(k, 0, kT0 + k * 10 * kMs, kT0 + k * 10 * kMs + 5 * kMs), kT0 + k * 10 * kMs + 8 * kMs + late);
    }
    Judder j = judder(tr.stats());
    CHECK(j.anim_n == 49);
    CHECK(j.anim_p50_ns == 0);
    CHECK(j.anim_p99_ns == 3 * kMs);  // frame 20 (+3 ms) and frame 21 (-3 ms)
    CHECK(tr.stats().anim.max_ns() == 3 * kMs);
    CHECK(j.lat_n[1] == 0);
    CHECK(j.lat_ab_diff_ns == 0);  // one device only: no difference
    // A frame without a start: no latency, and neither it nor the next frame gives an error.
    tr.on_screen(relj(51, 0, 0, kT0 + 515 * kMs), kT0 + 518 * kMs);
    tr.on_screen(relj(52, 0, kT0 + 520 * kMs, kT0 + 525 * kMs), kT0 + 528 * kMs);
    j = judder(tr.stats());
    CHECK(j.anim_n == 49);
    CHECK(j.lat_n[0] == 51);
    CHECK(anim_error_ns(0, 10, 5, 12) == -3);
}

TEST_CASE("afr_screen judder: the source names and the DEBUG frame line") {
    CHECK(std::strcmp(to_string(Source::Release), "release") == 0);
    Released r = relj(7, 1, 2'000'000, 9'000'000);
    r.t_acq = 3'000'000;
    r.t_kick = 4'000'000;
    char buf[512];
    REQUIRE(format_frame_line(buf, sizeof buf, 0, r, 12'000'000) > 0);
    CHECK(std::string(buf) ==
          "AFR_SCREEN_FRAME dev=D0 id=7 frame=7 owner=b t_start_us=2000 t_acq_us=3000 t_kick_us=4000 t_release_us=9000 t_screen_us=12000 lat_us=10000");
}
