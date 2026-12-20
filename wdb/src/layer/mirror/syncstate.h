// Mirror mode synchronisation: the pure state machines (no Vulkan calls, no globals, no logging) behind
// submit, fences, semaphores and bounded waits, so that they can be unit-tested. The hand-written sync code
// (sync.cpp) applies them to real objects.
//
//  * Binary semaphores keep one "pending" bit per device (invariant 13). A signal that was submitted to a
//    device sets it; a wait submitted to that device clears it. A wait on a device where the semaphore is not
//    pending is elided there (it would never be satisfied): the swapchain acquire signals on A only, so B never
//    waits for it. A pending bit that survives to the end of a present (the present consumed the semaphore on
//    A only) gets a B "consume" submit so that the semaphore can be signalled again on B.
//  * Fences keep one "armed" bit per device: the fence is signalled or has a signal operation in flight on that
//    device, so a host wait on it terminates. The B fence of a fence that was only used on A (acquire) is not
//    armed and is never waited on.
//  * App waits are NOT capped while they only wait on A (vkd3d-proton waits on timeline values that the CPU signals much
//    later, with infinite timeouts). What is bounded is B's lag: once A's side of a wait is satisfied, B gets at most
//    WDB_B_LAG_MS more (two_phase_wait), in 50 ms slices. Layer-internal waits (consume submits, internal fences,
//    teardown) are bounded by WDB_WAIT_LIMIT_MS (bounded_wait). Invariant 8.
//  * What happens when B fails (WDB_B_FAIL): degrade (stop using B, keep A running) or lost.
#pragma once

#include <vulkan/vulkan.h>

#include <atomic>
#include <cstdint>
#include <optional>
#include <string>

namespace wdb::mirror::sync {

// ---- per-device bit sets (binary semaphore pending / fence armed) --------------------------------
// Bit d (0 = A, 1 = B) of a uint16_t.
inline constexpr uint16_t bit(uint32_t d) { return static_cast<uint16_t>(1u << d); }
inline constexpr bool has(uint16_t bits, uint32_t d) { return (bits & bit(d)) != 0; }
inline constexpr uint16_t set(uint16_t bits, uint32_t d) { return static_cast<uint16_t>(bits | bit(d)); }
inline constexpr uint16_t clear(uint16_t bits, uint32_t d) { return static_cast<uint16_t>(bits & ~bit(d)); }

// ---- binary semaphores ---------------------------------------------------------------------------
enum class WaitPlan : uint8_t { Wait, Elide };
// A wait on device d: submit it only when the semaphore is pending there.
inline constexpr WaitPlan plan_binary_wait(uint16_t pending, uint32_t d) { return has(pending, d) ? WaitPlan::Wait : WaitPlan::Elide; }
inline constexpr uint16_t on_binary_signal(uint16_t pending, uint32_t d) { return set(pending, d); }
inline constexpr uint16_t on_binary_wait(uint16_t pending, uint32_t d) { return clear(pending, d); }
// After a present consumed the semaphore on A: does B still hold a pending signal that needs a consume submit?
inline constexpr bool needs_b_consume(uint16_t pending) { return has(pending, 1); }

// ---- fences --------------------------------------------------------------------------------------
inline constexpr uint16_t fence_on_create(bool signalled) { return signalled ? static_cast<uint16_t>(bit(0) | bit(1)) : uint16_t{0}; }
inline constexpr uint16_t fence_on_submit(uint16_t armed, uint32_t d) { return set(armed, d); }
inline constexpr uint16_t fence_on_reset(uint16_t) { return 0; }
// Host wait / status on device d only makes sense when the fence is armed there.
inline constexpr bool fence_waitable(uint16_t armed, uint32_t d) { return has(armed, d); }

// ---- timeline semaphores -------------------------------------------------------------------------
// The counter the app sees: B is a mirror, so the semaphore has reached a value only when both devices have.
// Once B is not in use (degraded, lost, or never existed) A alone decides.
inline constexpr uint64_t combine_counter(uint64_t a, uint64_t b, bool b_used) { return b_used && b < a ? b : a; }

// ---- bounded waits -------------------------------------------------------------------------------
inline constexpr uint64_t kSliceNs = 50ull * 1000 * 1000;  // longest single blocking call of an internal wait
inline constexpr uint64_t kForever = UINT64_MAX;

inline constexpr uint64_t add_sat(uint64_t a, uint64_t b) { return a > UINT64_MAX - b ? UINT64_MAX : a + b; }
inline constexpr uint64_t ms_to_ns(uint64_t ms) { return ms > UINT64_MAX / 1000000ull ? UINT64_MAX : ms * 1000000ull; }

struct BoundedResult {
    VkResult result = VK_TIMEOUT;
    bool limit_hit = false;  // VK_TIMEOUT because `limit_ns` ran out first, not the caller's own timeout
    uint64_t slices = 0;     // number of blocking calls made
};

// Repeats poll(slice_ns) until it returns something other than VK_TIMEOUT or the deadline passes. The deadline
// is min(timeout_ns, limit_ns) after the first now(); limit_hit says which one ended the wait. poll must itself
// block for at most slice_ns (a fence / semaphore wait with that timeout). now() is a monotonic clock in ns.
template <class NowFn, class PollFn>
BoundedResult bounded_wait(NowFn&& now, uint64_t timeout_ns, uint64_t limit_ns, PollFn&& poll) {
    const bool limited = limit_ns < timeout_ns;
    const uint64_t eff = limited ? limit_ns : timeout_ns;
    const uint64_t t0 = now();
    const uint64_t end = add_sat(t0, eff);
    BoundedResult r;
    for (;;) {
        const uint64_t n = now();
        const uint64_t rem = end == UINT64_MAX ? UINT64_MAX : (n >= end ? 0 : end - n);
        const uint64_t slice = rem < kSliceNs ? rem : kSliceNs;
        ++r.slices;
        const VkResult res = poll(slice);
        if (res != VK_TIMEOUT) {
            r.result = res;
            return r;
        }
        if (rem <= slice) {
            r.result = VK_TIMEOUT;
            r.limit_hit = limited;
            return r;
        }
    }
}

// How long B may take after A has already finished the same wait: WDB_B_LAG_MS, never beyond WDB_WAIT_LIMIT_MS.
inline constexpr uint64_t b_lag_budget_ns(uint64_t lag_ms, uint64_t limit_ms) { return ms_to_ns(lag_ms < limit_ms ? lag_ms : limit_ms); }

// ---- B lag (invariant 8) ---------------------------------------------------------------------------
// A lag timer starts when A is seen done and B is not; it is kept per object where there is somewhere to keep it
// (fences, timeline semaphores), so that polling with a zero timeout (vkGetFenceStatus) is bounded too.
enum class LagVerdict : uint8_t { Waiting, Expired };
inline constexpr LagVerdict lag_verdict(uint64_t start_ns, uint64_t now_ns, uint64_t budget_ns) {
    return now_ns >= start_ns && now_ns - start_ns >= budget_ns ? LagVerdict::Expired : LagVerdict::Waiting;
}
// A timeline semaphore's B lag is kept per VALUE (the stall lane, 2026-11-23, wdb/dist/reports-2616904/twocard/stall/STALL.md): the
// timer is on the value A had reached when B was first seen behind (target), and it ends when B reaches THAT value, even if A has
// moved on again meanwhile; then a new timer starts on A's value of that poll. Only a value B has not reached for the budget
// expires. The per-object timer before it ended only at a poll that found B level with A, so an application that polls a busy
// timeline while B is always a little behind (alternate frames: one device always has work queued; Cyberpunk 2077 on two cards)
// saw B "late" after the budget although every value reached B within milliseconds: B degraded with nothing wrong.
struct ValueLag {
    uint64_t target = 0;    // the value the timer is on
    uint64_t start_ns = 0;  // 0: no timer
};
enum class ValueLagStep : uint8_t { Level, Behind, Expired };
// One poll: A reports va, B vb, at now. *sample_ns: when B reached the value its timer was on, how long that took (a b_lag
// sample), else 0.
inline ValueLagStep value_lag_poll(ValueLag& s, uint64_t va, uint64_t vb, uint64_t now_ns, uint64_t budget_ns, uint64_t* sample_ns) {
    *sample_ns = 0;
    if (s.start_ns && vb >= s.target) {
        *sample_ns = now_ns > s.start_ns ? now_ns - s.start_ns : 1;
        s = ValueLag{};
    }
    if (vb >= va) return ValueLagStep::Level;
    if (!s.start_ns) {
        s.target = va;
        s.start_ns = now_ns ? now_ns : 1;
        return ValueLagStep::Behind;
    }
    return lag_verdict(s.start_ns, now_ns, budget_ns) == LagVerdict::Expired ? ValueLagStep::Expired : ValueLagStep::Behind;
}

// The start of a lag timer given the stored one (0 = none): an earlier stored start wins.
inline constexpr uint64_t lag_start(uint64_t stored_ns, uint64_t now_ns) { return stored_ns != 0 && stored_ns < now_ns ? stored_ns : now_ns; }
inline constexpr uint64_t lag_left_ns(uint64_t start_ns, uint64_t now_ns, uint64_t budget_ns) {
    const uint64_t el = now_ns > start_ns ? now_ns - start_ns : 0;
    return el >= budget_ns ? 0 : budget_ns - el;
}

// Wait-any across both devices: satisfied when some fence (or semaphore) is satisfied on A AND that same one is
// satisfied on B. Given what A reports (a_done[i]) and which entries B takes part in (b_part[i]), decides whether B
// still has to be waited for and on which entries. cand[i] = entry i is done on A and B must also finish it.
// Returns true when B is not needed: nothing is done on A yet (the caller's A wait decides), or some entry done on A
// has no B counterpart (it is satisfied as far as B is concerned).
inline bool plan_wait_any_b(const bool* a_done, const bool* b_part, uint32_t n, bool* cand) {
    bool any_a = false, free_pass = false;
    for (uint32_t i = 0; i < n; ++i) {
        cand[i] = a_done[i] && b_part[i];
        if (a_done[i]) {
            any_a = true;
            if (!b_part[i]) free_pass = true;
        }
    }
    return !any_a || free_pass;
}

// B-after-A delays: log2 buckets of microseconds, lock-free. percentile_ns() returns the upper edge of the bucket the
// p-th sample falls in, clamped to the largest delay seen.
class LagHistogram {
public:
    static constexpr int kBuckets = 40;  // bucket i: [2^i, 2^(i+1)) us; bucket 0 also holds < 1 us
    void record(uint64_t ns) {
        const uint64_t us = ns / 1000;
        int b = 0;
        while (b < kBuckets - 1 && (us >> (b + 1)) != 0) ++b;
        bucket_[b].fetch_add(1, std::memory_order_relaxed);
        count_.fetch_add(1, std::memory_order_relaxed);
        uint64_t m = max_.load(std::memory_order_relaxed);
        while (ns > m && !max_.compare_exchange_weak(m, ns, std::memory_order_relaxed)) {
        }
    }
    uint64_t count() const { return count_.load(std::memory_order_relaxed); }
    uint64_t max_ns() const { return max_.load(std::memory_order_relaxed); }
    uint64_t percentile_ns(unsigned pct) const {
        const uint64_t n = count();
        if (n == 0) return 0;
        const uint64_t want = (n * pct + 99) / 100;  // rank, 1-based
        uint64_t seen = 0;
        for (int b = 0; b < kBuckets; ++b) {
            seen += bucket_[b].load(std::memory_order_relaxed);
            if (seen >= want && seen != 0) {
                const uint64_t edge = (uint64_t{2} << b) * 1000;
                return edge < max_ns() ? edge : max_ns();
            }
        }
        return max_ns();
    }

private:
    std::atomic<uint64_t> bucket_[kBuckets]{};
    std::atomic<uint64_t> count_{0};
    std::atomic<uint64_t> max_{0};
};

// ---- two-phase wait (app waits on both devices) ------------------------------------------------------
enum class TwoPhaseEnd : uint8_t {
    Satisfied,      // A done, and B done (or not needed)
    AResult,        // A's wait did not succeed: its timeout or error is the result
    AppTimeoutInB,  // A done, B not yet, and the app's own timeout ran out first: VK_TIMEOUT, no failure
    BLagExpired,    // A done, B did not follow within the lag budget: apply D1
    BError,         // B's wait returned an error
};
struct TwoPhase {
    TwoPhaseEnd end = TwoPhaseEnd::Satisfied;
    VkResult result = VK_SUCCESS;  // A's result, B's error, or VK_TIMEOUT
    uint64_t a_slices = 0, b_slices = 0;
    uint64_t lag_ns = 0;     // from the lag start until B finished (Satisfied with B used) or gave up
    uint64_t start_ns = 0;   // the lag start (A finished, or the earlier stored one)
    bool b_used = false;
};

// Phase A: poll_a(slice) in 50 ms slices against the app's timeout; an infinite timeout stays infinite (nothing is
// "bounded" here: the app may legitimately wait for a CPU signal that comes much later).
// Phase B (once A succeeded and between() says B is needed): poll_b(slice) in slices; B gets budget_ns after the lag
// start, which is the moment A finished or `lag_hint` (an earlier stored start, 0 = none), and never more than what is
// left of the app's timeout. now() is a monotonic clock in ns.
template <class NowFn, class PollA, class Between, class PollB>
TwoPhase two_phase_wait(NowFn&& now, uint64_t app_timeout_ns, uint64_t budget_ns, uint64_t lag_hint, PollA&& poll_a, Between&& between, PollB&& poll_b) {
    TwoPhase r;
    const uint64_t t0 = now();
    BoundedResult a = bounded_wait(now, app_timeout_ns, kForever, poll_a);
    r.a_slices = a.slices;
    if (a.result != VK_SUCCESS) {
        r.end = TwoPhaseEnd::AResult;
        r.result = a.result;
        return r;
    }
    const uint64_t ta = now();
    if (!between()) return r;
    r.b_used = true;
    const uint64_t start = lag_start(lag_hint, ta);
    r.start_ns = start;
    const uint64_t app_left = app_timeout_ns == kForever ? kForever : (ta - t0 >= app_timeout_ns ? 0 : app_timeout_ns - (ta - t0));
    const uint64_t lag_left = lag_left_ns(start, ta, budget_ns);
    BoundedResult b = bounded_wait(now, app_left, lag_left, poll_b);
    r.b_slices = b.slices;
    r.lag_ns = now() - start;
    if (b.result == VK_SUCCESS) return r;
    r.result = b.result;
    if (b.result != VK_TIMEOUT) r.end = TwoPhaseEnd::BError;
    else r.end = b.limit_hit ? TwoPhaseEnd::BLagExpired : TwoPhaseEnd::AppTimeoutInB;
    return r;
}

// Counters of the sync module that are not in Stats (state.h); one process-wide instance (sync.cpp).
struct SyncCounters {
    std::atomic<uint64_t> degrade_events{0};   // times D1 degraded B (MIRROR_B_DEGRADED)
    std::atomic<uint64_t> device_lost_a{0};    // VK_ERROR_DEVICE_LOST seen from A
    std::atomic<uint64_t> device_lost_b{0};    // VK_ERROR_DEVICE_LOST seen from B
    std::atomic<uint64_t> consume_inflight_hwm{0};
    LagHistogram b_lag;                        // B-after-A delay of every wait / status check that had to wait for B
};
SyncCounters& counters();

// ---- device B health (WDB_B_FAIL) ----------------------------------------------------------------
enum class FailPolicy : uint8_t { Degrade, Lost };
enum class BState : uint8_t { Healthy, Degraded, Lost };

inline std::optional<FailPolicy> parse_fail_policy(const std::string& s) {
    if (s.empty() || s == "degrade") return FailPolicy::Degrade;
    if (s == "lost") return FailPolicy::Lost;
    return std::nullopt;
}
inline const char* to_string(FailPolicy p) { return p == FailPolicy::Lost ? "lost" : "degrade"; }
inline const char* to_string(BState s) {
    switch (s) {
        case BState::Healthy: return "healthy";
        case BState::Degraded: return "degraded";
        case BState::Lost: return "lost";
    }
    return "?";
}
// The state after B failed. Lost is sticky; a degraded B that fails again under `lost` becomes lost.
inline constexpr BState after_b_failure(BState cur, FailPolicy p) {
    if (cur == BState::Lost || p == FailPolicy::Lost) return BState::Lost;
    return BState::Degraded;
}
inline constexpr bool b_in_use(BState s) { return s == BState::Healthy; }
// What the app call that observed the failure returns: A's result under degrade, DEVICE_LOST under lost.
inline constexpr VkResult result_after_b_failure(BState s, VkResult a_result) { return s == BState::Lost ? VK_ERROR_DEVICE_LOST : a_result; }

}  // namespace wdb::mirror::sync
