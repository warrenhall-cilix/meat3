// Unit tests for the pure synchronisation state machines of mirror mode (src/layer/mirror/syncstate.h).
#include "doctest/doctest.h"

#include <algorithm>
#include <vector>

#include "layer/mirror/syncstate.h"

using namespace wdb::mirror::sync;

TEST_CASE("syncstate: binary semaphore pending bits (invariant 13)") {
    uint16_t p = 0;
    CHECK(plan_binary_wait(p, 0) == WaitPlan::Elide);
    CHECK(plan_binary_wait(p, 1) == WaitPlan::Elide);
    // The swapchain acquire signals on A only: B never waits for it.
    p = on_binary_signal(p, 0);
    CHECK(plan_binary_wait(p, 0) == WaitPlan::Wait);
    CHECK(plan_binary_wait(p, 1) == WaitPlan::Elide);
    p = on_binary_wait(p, 0);
    CHECK(p == 0);
    // A submit signals on both devices; a wait consumes each side separately.
    p = on_binary_signal(on_binary_signal(0, 0), 1);
    CHECK(plan_binary_wait(p, 1) == WaitPlan::Wait);
    p = on_binary_wait(p, 1);
    CHECK(plan_binary_wait(p, 1) == WaitPlan::Elide);
    CHECK(plan_binary_wait(p, 0) == WaitPlan::Wait);
}

TEST_CASE("syncstate: a present consumes on A only, so a B pending bit needs a B consume") {
    uint16_t p = on_binary_signal(on_binary_signal(0, 0), 1);  // signalled by a submit on both devices
    p = on_binary_wait(p, 0);                                   // the present's wait on A
    CHECK(needs_b_consume(p));
    p = on_binary_wait(p, 1);                                   // the consume submit
    CHECK_FALSE(needs_b_consume(p));
    // Signalled by an acquire (A only): nothing to consume on B.
    p = on_binary_wait(on_binary_signal(0, 0), 0);
    CHECK_FALSE(needs_b_consume(p));
}

TEST_CASE("syncstate: fences armed bits") {
    CHECK(fence_on_create(false) == 0);
    CHECK(fence_waitable(fence_on_create(true), 0));
    CHECK(fence_waitable(fence_on_create(true), 1));
    uint16_t a = fence_on_submit(0, 0);  // an acquire arms A only
    CHECK(fence_waitable(a, 0));
    CHECK_FALSE(fence_waitable(a, 1));
    a = fence_on_submit(a, 1);
    CHECK(fence_waitable(a, 1));
    CHECK(fence_on_reset(a) == 0);
}

TEST_CASE("syncstate: timeline counter is the minimum while B is in use") {
    CHECK(combine_counter(7, 5, true) == 5);
    CHECK(combine_counter(5, 7, true) == 5);
    CHECK(combine_counter(7, 0, false) == 7);  // degraded: A alone decides
    CHECK(combine_counter(0, 0, true) == 0);
}

namespace {
struct FakeClock {
    uint64_t t = 0;
    uint64_t now() const { return t; }
};
}  // namespace

TEST_CASE("syncstate: bounded wait slices at 50 ms and ends at the app timeout") {
    FakeClock c;
    std::vector<uint64_t> slices;
    BoundedResult r = bounded_wait([&] { return c.now(); }, ms_to_ns(120), kForever, [&](uint64_t s) {
        slices.push_back(s);
        c.t += s;
        return VK_TIMEOUT;
    });
    CHECK(r.result == VK_TIMEOUT);
    CHECK_FALSE(r.limit_hit);
    CHECK(r.slices == 3);
    REQUIRE(slices.size() == 3);
    CHECK(slices[0] == kSliceNs);
    CHECK(slices[1] == kSliceNs);
    CHECK(slices[2] == ms_to_ns(20));
}

TEST_CASE("syncstate: bounded wait reports the internal limit when it ends first") {
    FakeClock c;
    BoundedResult r = bounded_wait([&] { return c.now(); }, kForever, ms_to_ns(120), [&](uint64_t s) {
        c.t += s;
        return VK_TIMEOUT;
    });
    CHECK(r.result == VK_TIMEOUT);
    CHECK(r.limit_hit);
    CHECK(r.slices == 3);
    CHECK(c.t == ms_to_ns(120));
}

TEST_CASE("syncstate: bounded wait returns as soon as the poll succeeds") {
    FakeClock c;
    int calls = 0;
    BoundedResult r = bounded_wait([&] { return c.now(); }, kForever, kForever, [&](uint64_t s) {
        c.t += s;
        return ++calls == 4 ? VK_SUCCESS : VK_TIMEOUT;
    });
    CHECK(r.result == VK_SUCCESS);
    CHECK(r.slices == 4);
    CHECK_FALSE(r.limit_hit);
}

TEST_CASE("syncstate: bounded wait passes errors through and honours a zero timeout") {
    FakeClock c;
    BoundedResult e = bounded_wait([&] { return c.now(); }, kForever, kForever, [&](uint64_t) { return VK_ERROR_DEVICE_LOST; });
    CHECK(e.result == VK_ERROR_DEVICE_LOST);
    uint64_t last = 99;
    BoundedResult z = bounded_wait([&] { return c.now(); }, 0, kForever, [&](uint64_t s) {
        last = s;
        return VK_TIMEOUT;
    });
    CHECK(z.result == VK_TIMEOUT);
    CHECK(z.slices == 1);
    CHECK(last == 0);  // one non-blocking poll
}

TEST_CASE("syncstate: B lag budget never exceeds the wait limit") {
    CHECK(b_lag_budget_ns(3000, 20000) == ms_to_ns(3000));
    CHECK(b_lag_budget_ns(30000, 20000) == ms_to_ns(20000));
    CHECK(add_sat(UINT64_MAX, 5) == UINT64_MAX);
    CHECK(ms_to_ns(UINT64_MAX) == UINT64_MAX);
}

TEST_CASE("syncstate: WDB_B_FAIL policy") {
    CHECK(parse_fail_policy("") == FailPolicy::Degrade);
    CHECK(parse_fail_policy("degrade") == FailPolicy::Degrade);
    CHECK(parse_fail_policy("lost") == FailPolicy::Lost);
    CHECK_FALSE(parse_fail_policy("nonsense").has_value());
    CHECK(after_b_failure(BState::Healthy, FailPolicy::Degrade) == BState::Degraded);
    CHECK(after_b_failure(BState::Healthy, FailPolicy::Lost) == BState::Lost);
    CHECK(after_b_failure(BState::Lost, FailPolicy::Degrade) == BState::Lost);  // lost is sticky
    CHECK(b_in_use(BState::Healthy));
    CHECK_FALSE(b_in_use(BState::Degraded));
    CHECK_FALSE(b_in_use(BState::Lost));
    CHECK(result_after_b_failure(BState::Degraded, VK_SUCCESS) == VK_SUCCESS);  // A keeps running
    CHECK(result_after_b_failure(BState::Lost, VK_SUCCESS) == VK_ERROR_DEVICE_LOST);
}

TEST_CASE("syncstate: binary pending bits through an acquire -> submit -> present cycle (invariant 13)") {
    uint16_t sem_acq = 0, sem_render = 0;
    // vkAcquireNextImageKHR signals A only.
    sem_acq = on_binary_signal(sem_acq, 0);
    // The submit waits for it: A waits, B drops the wait (counted).
    CHECK(plan_binary_wait(sem_acq, 0) == WaitPlan::Wait);
    CHECK(plan_binary_wait(sem_acq, 1) == WaitPlan::Elide);
    sem_acq = on_binary_wait(sem_acq, 0);
    CHECK(sem_acq == 0);
    // The same submit signals the render semaphore on both devices; the present waits on A only.
    sem_render = on_binary_signal(on_binary_signal(sem_render, 0), 1);
    sem_render = on_binary_wait(sem_render, 0);
    CHECK(needs_b_consume(sem_render));
    sem_render = on_binary_wait(sem_render, 1);  // the B consume submit
    CHECK(sem_render == 0);
    // Reuse: an acquire signals again on A alone; B never has anything pending, so nothing to consume.
    sem_acq = on_binary_signal(sem_acq, 0);
    CHECK_FALSE(needs_b_consume(sem_acq));
}

TEST_CASE("syncstate: lag verdict and timer start") {
    CHECK(lag_verdict(100, 100, 50) == LagVerdict::Waiting);
    CHECK(lag_verdict(100, 149, 50) == LagVerdict::Waiting);
    CHECK(lag_verdict(100, 150, 50) == LagVerdict::Expired);
    CHECK(lag_verdict(100, 90, 50) == LagVerdict::Waiting);  // a clock that went backwards never expires
    CHECK(lag_start(0, 500) == 500);                          // no stored timer: starts now
    CHECK(lag_start(300, 500) == 300);                        // an earlier stored start wins
    CHECK(lag_start(900, 500) == 500);                        // a stored start in the future is ignored
    CHECK(lag_left_ns(100, 130, 50) == 20);
    CHECK(lag_left_ns(100, 400, 50) == 0);
}

TEST_CASE("syncstate: wait-any needs the same entry done on A and on B") {
    bool a_done[3] = {false, true, false}, part[3] = {true, true, true}, cand[3];
    // Entry 1 is done on A: B must finish entry 1 (not entry 0 or 2).
    CHECK_FALSE(plan_wait_any_b(a_done, part, 3, cand));
    CHECK_FALSE(cand[0]);
    CHECK(cand[1]);
    CHECK_FALSE(cand[2]);
    // Done on A, but B takes no part in it (acquire fence): satisfied as far as B is concerned.
    part[1] = false;
    CHECK(plan_wait_any_b(a_done, part, 3, cand));
    // Nothing done on A: no B wait is planned (the A wait decides).
    bool none[3] = {false, false, false};
    part[1] = true;
    CHECK(plan_wait_any_b(none, part, 3, cand));
    // Two done on A, one of them without B: free pass; both with B: both are candidates.
    bool two[3] = {true, true, false};
    bool part2[3] = {true, false, true};
    CHECK(plan_wait_any_b(two, part2, 3, cand));
    bool part3[3] = {true, true, true};
    CHECK_FALSE(plan_wait_any_b(two, part3, 3, cand));
    CHECK(cand[0]);
    CHECK(cand[1]);
}

TEST_CASE("syncstate: lag histogram percentiles") {
    LagHistogram h;
    CHECK(h.count() == 0);
    CHECK(h.percentile_ns(50) == 0);
    for (int i = 0; i < 98; ++i) h.record(2000);        // 2 us
    h.record(5 * 1000 * 1000);                          // 5 ms
    h.record(900 * 1000 * 1000);                        // 900 ms
    CHECK(h.count() == 100);
    CHECK(h.max_ns() == 900ull * 1000 * 1000);
    CHECK(h.percentile_ns(50) <= 4000);                 // the 2 us bucket's upper edge
    CHECK(h.percentile_ns(50) >= 2000);
    CHECK(h.percentile_ns(99) >= 5ull * 1000 * 1000);   // the 99th sample is the 5 ms one
    CHECK(h.percentile_ns(99) <= 10ull * 1000 * 1000);
    CHECK(h.percentile_ns(100) == h.max_ns());          // clamped to the largest seen
    h.record(0);                                        // below 1 us lands in bucket 0
    CHECK(h.count() == 101);
}

// ---- the stall lane (STALL.md): a timeline semaphore's B lag is per value --------------------------------------------------------
namespace {
constexpr uint64_t kMsNs = 1000000ull;
// 9dde745's per-object timer (sync.cpp counter_value before the fix): started at the first poll that found B behind, ended only at
// a poll that found B level with A. Returns true when it would have expired.
struct OldLag {
    uint64_t start = 0;
    bool poll(uint64_t va, uint64_t vb, uint64_t now, uint64_t budget) {
        if (vb >= va) {
            start = 0;
            return false;
        }
        if (!start) start = now;
        return lag_verdict(start, now, budget) == LagVerdict::Expired;
    }
};
// Alternate-frame polling as Cyberpunk 2077 showed it (STALL.md): A reaches value v at v * 16 ms, B 6 ms later (it always has a
// frame queued); the application polls 2 ms after A reached each value, so every poll finds B one value behind.
struct Trailing {
    uint64_t lag_ns, period_ns, poll_after_ns;
    uint64_t a_at(uint64_t t) const { return t / period_ns; }
    uint64_t b_at(uint64_t t) const { return t < lag_ns ? 0 : (t - lag_ns) / period_ns; }
};
}  // namespace

TEST_CASE("stall lane: the per-object timer expires on a B that trails by 6 ms at every poll (negative control)") {
    const Trailing tr{6 * kMsNs, 16 * kMsNs, 2 * kMsNs};
    OldLag old;
    bool expired = false;
    uint64_t expired_at = 0;
    for (uint64_t v = 1; v < 1000 && !expired; ++v) {
        const uint64_t t = v * tr.period_ns + tr.poll_after_ns;
        REQUIRE(tr.b_at(t) + 1 == tr.a_at(t));  // B one value behind at every poll
        if (old.poll(tr.a_at(t), tr.b_at(t), t, 3000 * kMsNs)) expired = true, expired_at = t;
    }
    CHECK(expired);
    CHECK(expired_at >= 3000 * kMsNs);
    CHECK(expired_at < 3100 * kMsNs);
}

TEST_CASE("stall lane: the per-value timer never expires on a B that trails by 6 ms at every poll; its samples are the real lag") {
    const Trailing tr{6 * kMsNs, 16 * kMsNs, 2 * kMsNs};
    ValueLag s;
    uint64_t samples = 0, max_sample = 0;
    for (uint64_t v = 1; v < 5000; ++v) {  // 80 s
        const uint64_t t = v * tr.period_ns + tr.poll_after_ns;
        uint64_t sample = 0;
        const ValueLagStep st = value_lag_poll(s, tr.a_at(t), tr.b_at(t), t, 3000 * kMsNs, &sample);
        REQUIRE(st == ValueLagStep::Behind);
        if (sample) ++samples, max_sample = std::max(max_sample, sample);
    }
    CHECK(samples > 4000);              // each value B was behind on was reached by the next poll
    CHECK(max_sample == 16 * kMsNs);    // the poll interval bounds what the layer can see of a 6 ms lag
}

TEST_CASE("stall lane: the per-value timer expires when B stops short of a value (a real stall), at the budget") {
    ValueLag s;
    uint64_t sample = 0;
    // B follows to 100, then never reaches 101 while A goes on.
    ValueLagStep st = ValueLagStep::Level;
    uint64_t t = 0, expired_at = 0;
    for (uint64_t v = 1; v < 2000 && st != ValueLagStep::Expired; ++v) {
        t = v * 10 * kMsNs;
        const uint64_t vb = std::min<uint64_t>(v - 1, 100);
        st = value_lag_poll(s, v, vb, t, 3000 * kMsNs, &sample);
        if (st == ValueLagStep::Expired) expired_at = t;
    }
    CHECK(st == ValueLagStep::Expired);
    CHECK(s.target == 101);  // the value A had at the poll where B reached 100, its last value
    CHECK(expired_at >= 1010 * kMsNs + 3000 * kMsNs);
    CHECK(expired_at <= 1010 * kMsNs + 3010 * kMsNs);
}

TEST_CASE("stall lane: per-value timer, level polls and catching up") {
    ValueLag s;
    uint64_t sample = 0;
    CHECK(value_lag_poll(s, 5, 5, 10, 100, &sample) == ValueLagStep::Level);
    CHECK(s.start_ns == 0);
    CHECK(sample == 0);
    CHECK(value_lag_poll(s, 7, 5, 20, 100, &sample) == ValueLagStep::Behind);  // timer on 7 from 20
    CHECK(s.target == 7);
    CHECK(s.start_ns == 20);
    CHECK(value_lag_poll(s, 9, 6, 60, 100, &sample) == ValueLagStep::Behind);  // 7 not reached yet: same timer
    CHECK(s.target == 7);
    CHECK(sample == 0);
    CHECK(value_lag_poll(s, 12, 8, 110, 100, &sample) == ValueLagStep::Behind);  // 7 reached (90 ns): new timer on 12 from 110
    CHECK(sample == 90);
    CHECK(s.target == 12);
    CHECK(s.start_ns == 110);
    CHECK(value_lag_poll(s, 12, 12, 150, 100, &sample) == ValueLagStep::Level);  // level: timer ended, sampled
    CHECK(sample == 40);
    CHECK(s.start_ns == 0);
    CHECK(value_lag_poll(s, 13, 12, 200, 100, &sample) == ValueLagStep::Behind);
    CHECK(value_lag_poll(s, 13, 12, 299, 100, &sample) == ValueLagStep::Behind);
    CHECK(value_lag_poll(s, 13, 12, 300, 100, &sample) == ValueLagStep::Expired);  // 13 not reached for the budget
    CHECK(value_lag_poll(s, 1, 0, 0, 100, &sample) != ValueLagStep::Level);  // a poll at time 0 still starts a timer
}
