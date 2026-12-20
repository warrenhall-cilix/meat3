// Unit tests for the two-phase wait policy of mirror mode (src/layer/mirror/syncstate.h, two_phase_wait): what an app wait
// does on both devices, with a fake clock and fake fences / semaphores. No Vulkan calls.
#include "doctest/doctest.h"

#include <cstdint>
#include <vector>

#include "layer/mirror/syncstate.h"

using namespace wdb::mirror::sync;

namespace {

// A world of N objects (fences or timeline values) that become done on A and on B at given fake times (ns; kNever = not
// in this test). poll(d, slice) blocks (advances the clock) like a wait on device d for `slice` ns.
constexpr uint64_t kNever = UINT64_MAX;

struct World {
    uint64_t t = 0;
    std::vector<uint64_t> a_at, b_at;
    bool wait_all = true;
    uint64_t now() const { return t; }
    bool done(const std::vector<uint64_t>& at, size_t i) const { return at[i] != kNever && at[i] <= t; }
    // Waits on one device for up to `slice` ns over the entries `idx`; VK_SUCCESS as soon as the condition holds.
    VkResult poll(const std::vector<uint64_t>& at, const std::vector<size_t>& idx, uint64_t slice) {
        const uint64_t end = t + slice;
        for (;;) {
            bool any = false, all = true;
            for (size_t i : idx) {
                const bool d = done(at, i);
                any |= d;
                all &= d;
            }
            if (idx.empty() ? true : (wait_all ? all : any)) return VK_SUCCESS;
            // Jump to the next completion inside the slice, else to the end of it.
            uint64_t next = end;
            for (size_t i : idx)
                if (at[i] != kNever && at[i] > t && at[i] < next) next = at[i];
            t = next;
            if (t >= end) {
                bool any2 = false, all2 = true;
                for (size_t i : idx) {
                    const bool d = done(at, i);
                    any2 |= d;
                    all2 &= d;
                }
                return (wait_all ? all2 : any2) ? VK_SUCCESS : VK_TIMEOUT;
            }
        }
    }
};

std::vector<size_t> all_idx(size_t n) {
    std::vector<size_t> v;
    for (size_t i = 0; i < n; ++i) v.push_back(i);
    return v;
}

// The fence wait as sync.cpp drives it: A over all entries; B over all (wait-all) or over the entries done on A (wait-any).
TwoPhase run(World& w, uint64_t app_timeout, uint64_t budget, uint64_t hint = 0, bool b_part = true) {
    std::vector<size_t> bidx = all_idx(w.a_at.size());
    std::vector<size_t> aidx = all_idx(w.a_at.size());
    return two_phase_wait(
        [&] { return w.now(); }, app_timeout, budget, hint, [&](uint64_t s) { return w.poll(w.a_at, aidx, s); },
        [&]() -> bool {
            if (!b_part) return false;
            if (!w.wait_all) {
                bool ad[8], pt[8], cd[8];  // up to 8 entries in these tests
                for (size_t i = 0; i < w.a_at.size(); ++i) {
                    ad[i] = w.done(w.a_at, i);
                    pt[i] = true;
                }
                if (plan_wait_any_b(ad, pt, static_cast<uint32_t>(w.a_at.size()), cd)) return false;
                bidx.clear();
                for (size_t i = 0; i < w.a_at.size(); ++i)
                    if (cd[i]) bidx.push_back(i);
            }
            return true;
        },
        [&](uint64_t s) { return w.poll(w.b_at, bidx, s); });
}

constexpr uint64_t ms(uint64_t v) { return ms_to_ns(v); }

}  // namespace

TEST_CASE("sync policy: A and B both quick") {
    World w;
    w.a_at = {ms(10)};
    w.b_at = {ms(12)};
    TwoPhase r = run(w, kForever, ms(3000));
    CHECK(r.end == TwoPhaseEnd::Satisfied);
    CHECK(r.b_used);
    CHECK(r.lag_ns == ms(2));  // B-after-A delay
    CHECK(r.a_slices == 1);
    CHECK(r.b_slices == 1);
}

TEST_CASE("sync policy: an infinite wait that only waits on A is never capped") {
    // A is signalled hours later (wait-before-signal by the CPU); B follows at once. Nothing may time out.
    World w;
    w.a_at = {ms(3600ull * 1000 * 5)};  // five hours
    w.b_at = {ms(3600ull * 1000 * 5)};
    TwoPhase r = run(w, kForever, ms(3000));
    CHECK(r.end == TwoPhaseEnd::Satisfied);
    CHECK(r.a_slices >= 3600ull * 1000 * 5 / 50);  // sliced at 50 ms the whole way
    CHECK(r.lag_ns == 0);
}

TEST_CASE("sync policy: the app's own timeout on A is the app's, not a failure") {
    World w;
    w.a_at = {kNever};
    w.b_at = {kNever};
    TwoPhase r = run(w, ms(120), ms(3000));
    CHECK(r.end == TwoPhaseEnd::AResult);
    CHECK(r.result == VK_TIMEOUT);
    CHECK(w.t == ms(120));
    CHECK(r.a_slices == 3);
    CHECK_FALSE(r.b_used);
}

TEST_CASE("sync policy: B lag is bounded by the budget once A is done (D1 input)") {
    World w;
    w.a_at = {ms(100)};
    w.b_at = {kNever};  // B stalled
    TwoPhase r = run(w, kForever, ms(3000));
    CHECK(r.end == TwoPhaseEnd::BLagExpired);
    CHECK(r.result == VK_TIMEOUT);
    CHECK(w.t == ms(100) + ms(3000));
    CHECK(r.lag_ns == ms(3000));
    CHECK(r.b_slices == 60);
}

TEST_CASE("sync policy: B that catches up inside the budget is not a failure") {
    World w;
    w.a_at = {ms(100)};
    w.b_at = {ms(100) + ms(2900)};
    TwoPhase r = run(w, kForever, ms(3000));
    CHECK(r.end == TwoPhaseEnd::Satisfied);
    CHECK(r.lag_ns == ms(2900));
}

TEST_CASE("sync policy: an app timeout shorter than the lag budget ends the wait without a failure") {
    World w;
    w.a_at = {ms(10)};
    w.b_at = {kNever};
    TwoPhase r = run(w, ms(60), ms(3000));
    CHECK(r.end == TwoPhaseEnd::AppTimeoutInB);
    CHECK(r.result == VK_TIMEOUT);
    CHECK(w.t == ms(60));
    CHECK(r.start_ns == ms(10));  // the caller stores this as the object's lag start
}

TEST_CASE("sync policy: a stored lag start shortens the next B phase (polling with short timeouts)") {
    World w;
    w.t = ms(2900);
    w.a_at = {0};
    w.b_at = {kNever};
    // The lag started at t=0 (stored on the fence); the app polls again at 2.9 s with a zero timeout: 100 ms of budget left.
    TwoPhase r = run(w, ms(50), ms(3000), /*hint=*/1);
    CHECK(r.end == TwoPhaseEnd::AppTimeoutInB);
    w.t = ms(3100);
    TwoPhase r2 = run(w, ms(50), ms(3000), /*hint=*/1);
    CHECK(r2.end == TwoPhaseEnd::BLagExpired);
}

TEST_CASE("sync policy: B not taking part ends after A") {
    World w;
    w.a_at = {ms(5)};
    w.b_at = {kNever};
    TwoPhase r = run(w, kForever, ms(3000), 0, /*b_part=*/false);
    CHECK(r.end == TwoPhaseEnd::Satisfied);
    CHECK_FALSE(r.b_used);
    CHECK(w.t == ms(5));
}

TEST_CASE("sync policy: wait-all waits for every fence on both devices") {
    World w;
    w.wait_all = true;
    w.a_at = {ms(10), ms(40)};
    w.b_at = {ms(15), ms(60)};
    TwoPhase r = run(w, kForever, ms(3000));
    CHECK(r.end == TwoPhaseEnd::Satisfied);
    CHECK(w.t == ms(60));
    CHECK(r.lag_ns == ms(20));  // A all done at 40, B all done at 60
}

TEST_CASE("sync policy: wait-any needs the SAME fence done on A and on B") {
    World w;
    w.wait_all = false;
    // Fence 0 is done on A at 10 ms but never on B; fence 1 is done on B at 5 ms but on A only at 500 ms.
    w.a_at = {ms(10), ms(500)};
    w.b_at = {kNever, ms(5)};
    TwoPhase r = run(w, kForever, ms(3000));
    // A-any is satisfied at 10 ms by fence 0. B must finish fence 0 (it never does), not fence 1: D1 after the budget.
    CHECK(r.end == TwoPhaseEnd::BLagExpired);
    CHECK(w.t == ms(10) + ms(3000));
}

TEST_CASE("sync policy: wait-any is satisfied by a fence done on both") {
    World w;
    w.wait_all = false;
    w.a_at = {ms(10), kNever};
    w.b_at = {ms(30), ms(5)};  // fence 1 is early on B but not done on A: it must not count
    TwoPhase r = run(w, kForever, ms(3000));
    CHECK(r.end == TwoPhaseEnd::Satisfied);
    CHECK(w.t == ms(30));
    CHECK(r.lag_ns == ms(20));
}

TEST_CASE("sync policy: wait-any with a fence B takes no part in is satisfied by A") {
    // plan_wait_any_b: the A-done fence has no B counterpart (an acquire fence).
    bool a_done[2] = {true, false}, part[2] = {false, true}, cand[2];
    CHECK(plan_wait_any_b(a_done, part, 2, cand));
}

TEST_CASE("sync policy: errors pass through unchanged") {
    // A device loss on A: the A result.
    {
        World w;
        w.a_at = {0};
        w.b_at = {0};
        TwoPhase r = two_phase_wait(
            [&] { return w.now(); }, kForever, ms(3000), 0, [&](uint64_t) { return VK_ERROR_DEVICE_LOST; }, [] { return true; }, [&](uint64_t) { return VK_SUCCESS; });
        CHECK(r.end == TwoPhaseEnd::AResult);
        CHECK(r.result == VK_ERROR_DEVICE_LOST);
        CHECK_FALSE(r.b_used);
    }
    // A device loss on B after A succeeded: BError (goes through D1).
    {
        World w;
        TwoPhase r = two_phase_wait(
            [&] { return w.now(); }, kForever, ms(3000), 0, [&](uint64_t) { return VK_SUCCESS; }, [] { return true; }, [&](uint64_t) { return VK_ERROR_DEVICE_LOST; });
        CHECK(r.end == TwoPhaseEnd::BError);
        CHECK(r.result == VK_ERROR_DEVICE_LOST);
    }
}

TEST_CASE("sync policy: D1 decides what the app call returns") {
    // The expiry of the B lag: degrade disables B and returns A's result (success); lost returns VK_ERROR_DEVICE_LOST.
    BState degraded = after_b_failure(BState::Healthy, FailPolicy::Degrade);
    CHECK(degraded == BState::Degraded);
    CHECK(result_after_b_failure(degraded, VK_SUCCESS) == VK_SUCCESS);
    CHECK_FALSE(b_in_use(degraded));  // later submits and waits skip B
    BState lost = after_b_failure(BState::Healthy, FailPolicy::Lost);
    CHECK(lost == BState::Lost);
    CHECK(result_after_b_failure(lost, VK_SUCCESS) == VK_ERROR_DEVICE_LOST);
    // A second failure while degraded under lost policy turns lost; a lost device stays lost under degrade.
    CHECK(after_b_failure(BState::Degraded, FailPolicy::Lost) == BState::Lost);
    CHECK(after_b_failure(BState::Lost, FailPolicy::Degrade) == BState::Lost);
    // Once degraded, the counter the app sees is A's alone.
    CHECK(combine_counter(9, 3, b_in_use(degraded)) == 9);
}

TEST_CASE("sync policy: stalled B returns within the budget plus one slice (the WDB_TEST_B_STALL bound)") {
    World w;
    w.a_at = {ms(20)};
    w.b_at = {kNever};
    TwoPhase r = run(w, kForever, ms(3000));
    CHECK(r.end == TwoPhaseEnd::BLagExpired);
    CHECK(w.t - ms(20) <= ms(3000) + kSliceNs);
}
