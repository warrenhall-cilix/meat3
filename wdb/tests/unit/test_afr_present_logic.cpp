// AFR Stage 2b deferred present: the pure decisions (src/layer/mirror/afr_present_logic.h) and the queue protocol between
// the application threads and the present thread (src/layer/mirror/afr_present_queue.h), driven with a fake processor.
#include <doctest/doctest.h>

#include <chrono>
#include <cmath>
#include <thread>
#include <vector>

#include "layer/mirror/afr_present_logic.h"
#include "layer/mirror/afr_present_queue.h"

using namespace wdb::mirror::afr;

namespace {
uint64_t now_ns() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}
constexpr uint64_t kMs = 1000ull * 1000;
}  // namespace

TEST_CASE("afr present: plan_depth") {
    auto chk = [](DepthPlan p, uint32_t mi, uint32_t d, DepthReason w) {
        CHECK(p.min_images == mi);
        CHECK(p.depth == d);
        CHECK(p.why == w);
    };
    chk(plan_depth(3, 3, 0, 2, false, 0), 5, 2, DepthReason::Ok);
    chk(plan_depth(3, 3, 4, 2, false, 0), 4, 1, DepthReason::CapsMax);
    chk(plan_depth(3, 3, 3, 2, false, 0), 3, 0, DepthReason::CapsMax);
    chk(plan_depth(2, 3, 0, 2, false, 0), 5, 2, DepthReason::Ok);  // the application asked for less than the surface's minimum
    chk(plan_depth(3, 3, 0, 2, true, 0), 3, 0, DepthReason::SharedMode);
    chk(plan_depth(3, 3, 0, 0, false, 0), 3, 0, DepthReason::Knob);  // knob 0 leaves minImageCount alone (F14)
    chk(plan_depth(3, 3, 0, 2, false, 4), 4, 1, DepthReason::TestMax);
    chk(plan_depth(3, 3, 0, 2, false, 3), 3, 0, DepthReason::TestMax);
    chk(plan_depth(3, 3, 8, 2, false, 4), 4, 1, DepthReason::TestMax);
    chk(plan_depth(5, 2, 4, 2, false, 0), 5, 0, DepthReason::CapsMax);  // never below the application's own count
    CHECK(std::string(to_string(DepthReason::CapsMax)) == "caps_max");
}

TEST_CASE("afr present: plan_present") {
    ScView ok{true, true, 2, 0, false};
    ScView q1{true, true, 2, 1, false};
    ScView d0{true, true, 0, 0, false};
    ScView d0q{true, true, 0, 1, false};
    ScView unmade{true, false, 2, 0, false};
    ScView dead{true, true, 2, 1, true};
    // no present thread: Stage 2a, whatever the rest says
    CHECK(plan_present(false, 1, true, true, true, &ok, 1) == PresentPath::Stage2a);
    // B frame, nothing queued: deferred
    CHECK(plan_present(true, 1, true, true, true, &ok, 1) == PresentPath::DeferB);
    // A frame, nothing queued: inline; queued: behind the records
    CHECK(plan_present(true, 0, true, true, true, &ok, 1) == PresentPath::Inline);
    CHECK(plan_present(true, 0, true, true, true, &q1, 1) == PresentPath::DeferA);
    // B frame that cannot be handed over (B out of use, no B queue): A, inline or behind the records
    CHECK(plan_present(true, 1, false, true, true, &ok, 1) == PresentPath::Inline);
    CHECK(plan_present(true, 1, true, false, true, &q1, 1) == PresentPath::DeferA);
    // a dead swapchain (its report ends it): never B
    CHECK(plan_present(true, 1, true, true, true, &dead, 1) == PresentPath::DeferA);
    // depth 0, unknown pNext, a swapchain without the layer's objects: Stage 2a, after a drain when something is queued
    CHECK(plan_present(true, 1, true, true, true, &d0, 1) == PresentPath::Stage2a);
    CHECK(plan_present(true, 1, true, true, true, &d0q, 1) == PresentPath::DrainThenStage2a);
    CHECK(plan_present(true, 1, true, true, false, &ok, 1) == PresentPath::Stage2a);
    CHECK(plan_present(true, 1, true, true, false, &q1, 1) == PresentPath::DrainThenStage2a);
    CHECK(plan_present(true, 0, true, true, true, &unmade, 1) == PresentPath::Stage2a);
    // two swapchains
    ScView two[2] = {ok, q1};
    CHECK(plan_present(true, 1, true, true, true, two, 2) == PresentPath::DeferB);
    CHECK(plan_present(true, 0, true, true, true, two, 2) == PresentPath::DeferA);
    ScView mixed[2] = {q1, d0};
    CHECK(plan_present(true, 1, true, true, true, mixed, 2) == PresentPath::DrainThenStage2a);
    ScView mixed2[2] = {ok, unmade};
    CHECK(plan_present(true, 1, true, true, true, mixed2, 2) == PresentPath::Stage2a);
    // more swapchains than a record holds
    std::vector<ScView> many(kMaxHand + 1, ok);
    CHECK(plan_present(true, 1, true, true, true, many.data(), kMaxHand + 1) == PresentPath::Stage2a);
    many[0].queued = 1;
    CHECK(plan_present(true, 1, true, true, true, many.data(), kMaxHand + 1) == PresentPath::DrainThenStage2a);
}

TEST_CASE("afr present: needs_headroom") {
    ScView a{true, true, 2, 1, false}, b{true, true, 2, 2, false};
    CHECK(!needs_headroom(&a, 1, 1, 8));
    CHECK(needs_headroom(&b, 1, 2, 8));
    CHECK(needs_headroom(&a, 1, 8, 8));
    ScView two[2] = {a, b};
    CHECK(needs_headroom(two, 2, 3, 8));
}

TEST_CASE("afr present: result order and reports") {
    const VkResult order[] = {VK_SUCCESS, VK_SUBOPTIMAL_KHR, VK_ERROR_OUT_OF_HOST_MEMORY, VK_ERROR_FULL_SCREEN_EXCLUSIVE_MODE_LOST_EXT,
                              VK_ERROR_OUT_OF_DATE_KHR, VK_ERROR_SURFACE_LOST_KHR, VK_ERROR_DEVICE_LOST};
    for (size_t i = 0; i + 1 < sizeof order / sizeof order[0]; ++i) {
        CHECK(result_rank(order[i]) < result_rank(order[i + 1]));
        CHECK(worse(order[i], order[i + 1]) == order[i + 1]);
        CHECK(worse(order[i + 1], order[i]) == order[i + 1]);
    }
    CHECK(worse(VK_ERROR_OUT_OF_HOST_MEMORY, VK_ERROR_OUT_OF_DEVICE_MEMORY) == VK_ERROR_OUT_OF_HOST_MEMORY);  // ties: a
    CHECK(ends_swapchain(VK_ERROR_OUT_OF_DATE_KHR));
    CHECK(!ends_swapchain(VK_SUBOPTIMAL_KHR));

    SUBCASE("SUB then SUC: the present returns SUB once, then SUC") {
        Report r;
        report_real(r, VK_SUBOPTIMAL_KHR);
        report_real(r, VK_SUCCESS);
        CHECK(report_for_present(r) == VK_SUBOPTIMAL_KHR);
        CHECK(report_for_present(r) == VK_SUCCESS);
    }
    SUBCASE("OOD: the acquire returns it without A, the next present returns it as the last result") {
        Report r;
        report_real(r, VK_ERROR_OUT_OF_DATE_KHR);
        CHECK(report_for_acquire(r) == VK_ERROR_OUT_OF_DATE_KHR);
        CHECK(report_for_acquire(r) == VK_SUCCESS);
        CHECK(report_for_present(r) == VK_ERROR_OUT_OF_DATE_KHR);
    }
    SUBCASE("SUB pending and the acquire succeeds: SUBOPTIMAL") {
        Report r;
        report_real(r, VK_SUBOPTIMAL_KHR);
        report_real(r, VK_SUCCESS);
        CHECK(report_for_acquire(r) == VK_SUCCESS);  // not an ending error: left for later
        CHECK(acquire_merge(r, VK_SUCCESS) == VK_SUBOPTIMAL_KHR);
        CHECK(acquire_merge(r, VK_SUCCESS) == VK_SUCCESS);
        CHECK(report_for_present(r) == VK_SUCCESS);
    }
    SUBCASE("an acquire that returns OOD itself clears a pending SUB") {
        Report r;
        report_real(r, VK_SUBOPTIMAL_KHR);
        CHECK(acquire_merge(r, VK_ERROR_OUT_OF_DATE_KHR) == VK_ERROR_OUT_OF_DATE_KHR);
        CHECK(!r.has_pending);
    }
    SUBCASE("the worst pending result wins") {
        Report r;
        report_real(r, VK_ERROR_OUT_OF_DATE_KHR);
        report_real(r, VK_SUBOPTIMAL_KHR);
        CHECK(report_for_present(r) == VK_ERROR_OUT_OF_DATE_KHR);
    }
}

TEST_CASE("afr present: RecordFifo") {
    RecordFifo<4> f;
    CHECK(f.empty());
    const uint64_t k1[] = {10}, k12[] = {10, 20}, k3[] = {30};
    CHECK(f.push(k1, 1) == 1);
    CHECK(f.push(k12, 2) == 2);
    CHECK(f.push(k3, 1) == 3);
    CHECK(f.size() == 3);
    CHECK(f.count(10) == 2);
    CHECK(f.count(20) == 1);
    CHECK(f.count(40) == 0);
    CHECK(f.last_matching([](uint64_t, const uint64_t* k, uint32_t n) { return n && k[0] == 10; }) == 2);
    CHECK(f.last_matching([](uint64_t, const uint64_t*, uint32_t) { return false; }) == 0);
    CHECK(f.push(k1, 1) == 4);
    CHECK(f.full());
    CHECK(f.front_seq() == 1);
    f.pop();
    CHECK(f.front_seq() == 2);
    CHECK(f.count(10) == 2);
    // seq keeps counting past the capacity: payload index seq % N wraps
    CHECK(f.push(k3, 1) == 5);
    CHECK(f.next_seq() == 6);
    CHECK(f.count(30) == 2);
    for (int i = 0; i < 4; ++i) f.pop();
    CHECK(f.empty());
    CHECK(f.front_seq() == 0);
    for (uint64_t s = 6; s < 40; ++s) {
        CHECK(f.push(k1, 1) == s);
        CHECK(f.front_seq() == s);
        CHECK(f.count(10) == 1);
        f.pop();
    }
}

TEST_CASE("afr present: watchdog_scan with an injected clock") {
    std::atomic<uint64_t> slots[kBWatchSlots] = {};
    uint64_t tripped[kBWatchSlots] = {};
    uint64_t age = 0;
    const uint64_t limit = 2000 * kMs;
    CHECK(watchdog_scan(slots, tripped, kBWatchSlots, 5000 * kMs, limit, &age) == 0);  // nothing in progress
    slots[2].store(1000 * kMs);
    slots[5].store(4000 * kMs);
    CHECK(watchdog_scan(slots, tripped, kBWatchSlots, 2900 * kMs, limit, &age) == 0);   // younger than the limit
    CHECK(watchdog_scan(slots, tripped, kBWatchSlots, 3100 * kMs, limit, &age) == 1);   // slot 2 trips
    CHECK(age == 2100 * kMs);
    CHECK(watchdog_scan(slots, tripped, kBWatchSlots, 3500 * kMs, limit, &age) == 0);   // once per submit
    CHECK(watchdog_scan(slots, tripped, kBWatchSlots, 6500 * kMs, limit, &age) == 1);   // slot 5 now
    slots[2].store(0);                                                                   // the submit returned
    slots[2].store(7000 * kMs);                                                          // a new one in the same slot
    CHECK(watchdog_scan(slots, tripped, kBWatchSlots, 9500 * kMs, limit, &age) == 1);
    CHECK(watchdog_scan(slots, tripped, kBWatchSlots, 100 * kMs, limit, &age) == 0);    // a clock behind the entry: no trip
}

namespace {
// The record of the queue-protocol test: which keys it holds and when it was processed.
struct FakeRec {
    uint64_t key[2] = {};
    uint32_t n = 0;
    uint32_t id = 0;
};
}  // namespace

TEST_CASE("afr present: the queue protocol with a slow fake processor") {
    PresentQueue<FakeRec, 4> q(&now_ns);
    std::vector<uint32_t> order;  // written by the thread only
    std::atomic<uint32_t> delay_ms{20};
    q.mark_started();
    std::atomic<uint32_t> wakes{0};
    std::thread th([&] {
        q.run([&](FakeRec& r, uint64_t) {
                  std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms.load()));
                  order.push_back(r.id);
                  return true;
              },
              [&](FakeRec&) {}, [&] { wakes.fetch_add(1); }, 10 * kMs);
    });
    constexpr uint32_t depth = 2;
    auto enqueue = [&](uint64_t key, uint32_t id, uint64_t budget_ns, typename PresentQueue<FakeRec, 4>::Room* room, uint64_t* waited) {
        std::unique_lock<std::mutex> lk(q.mu);
        *room = q.wait_room(lk, [&] { return q.fifo.full() || q.fifo.count(key) >= depth; }, budget_ns, 2 * kMs, [](uint64_t) {}, waited);
        if (*room == PresentQueue<FakeRec, 4>::Room::Gone) return;
        if (q.fifo.full()) {
            *room = PresentQueue<FakeRec, 4>::Room::Gone;
            return;
        }
        FakeRec& r = q.next_rec();
        r.key[0] = key;
        r.n = 1;
        r.id = id;
        q.push(&key, 1);
    };

    SUBCASE("FIFO order, blocking at the depth, drain by key, stop drains") {
        uint64_t blocked = 0;
        for (uint32_t i = 0; i < 9; ++i) {
            PresentQueue<FakeRec, 4>::Room room;
            uint64_t waited = 0;
            enqueue(100 + i % 3, i, 5000 * kMs, &room, &waited);
            CHECK(room == PresentQueue<FakeRec, 4>::Room::Ok);
            if (waited) ++blocked;
            if (i == 5) {
                uint32_t records = 0;
                uint64_t w = 0;
                const bool ok = q.drain([](uint64_t, const uint64_t* k, uint32_t n) { return n && k[0] == 101; }, 2 * kMs, 0, 0,
                                        [](uint64_t, uint32_t) {}, &records, &w);
                CHECK(ok);
                // every record of key 101 enqueued so far (ids 1 and 4) is released
                std::lock_guard<std::mutex> lk(q.mu);
                CHECK(q.fifo.count(101) == 0);
            }
        }
        CHECK(blocked > 0);  // three keys, depth 2, a 4-entry FIFO and a slow processor: the producer waited
        CHECK(q.stop_and_wait(5000 * kMs));
        th.join();
        REQUIRE(order.size() == 9);
        for (uint32_t i = 0; i < 9; ++i) CHECK(order[i] == i);
        CHECK(q.fifo.empty());
        CHECK(!q.alive.load());
        CHECK(wakes.load() > 0);
    }
    SUBCASE("a processor slower than the budget turns the producer into an overflow enqueue") {
        delay_ms.store(150);
        PresentQueue<FakeRec, 4>::Room room;
        uint64_t waited = 0;
        enqueue(7, 0, 20 * kMs, &room, &waited);
        enqueue(7, 1, 20 * kMs, &room, &waited);
        CHECK(room == PresentQueue<FakeRec, 4>::Room::Ok);
        enqueue(7, 2, 20 * kMs, &room, &waited);  // key 7 holds 2 (or 1 being processed + 1): waits 20 ms, then overflows
        CHECK(room == PresentQueue<FakeRec, 4>::Room::Overflow);  // enqueued anyway (the lambda pushes on Overflow)
        CHECK(waited >= 20 * kMs);
        CHECK(q.stop_and_wait(5000 * kMs));
        th.join();
        CHECK(order.size() == 3);
    }
    SUBCASE("drain with a bound gives up while the head is slow") {
        delay_ms.store(300);
        PresentQueue<FakeRec, 4>::Room room;
        uint64_t waited = 0;
        enqueue(9, 0, 5000 * kMs, &room, &waited);
        uint32_t records = 0, slow_calls = 0;
        uint64_t w = 0;
        const bool ok = q.drain([](uint64_t, const uint64_t*, uint32_t) { return true; }, 2 * kMs, 10 * kMs, 50 * kMs,
                                [&](uint64_t, uint32_t) { ++slow_calls; }, &records, &w);
        CHECK(!ok);
        CHECK(records == 1);
        CHECK(w >= 50 * kMs);
        CHECK(slow_calls > 0);
        CHECK(q.stop_and_wait(5000 * kMs));
        th.join();
        CHECK(order.size() == 1);
    }
}

TEST_CASE("afr present: a queue whose thread never started stops at once") {
    PresentQueue<FakeRec, 4> q(&now_ns);
    {
        // Not stopped: Gone comes from the thread not being alive (a producer must not wait for room nobody makes).
        std::unique_lock<std::mutex> lk(q.mu);
        uint64_t waited = 0;
        const uint64_t key = 1;
        q.next_rec();
        q.push(&key, 1);  // a record nobody will process
        REQUIRE(!q.stop);
        CHECK(q.wait_room(lk, [&] { return true; }, 50 * kMs, kMs, [](uint64_t) {}, &waited) == PresentQueue<FakeRec, 4>::Room::Gone);
        CHECK(waited == 0);
    }
    CHECK(q.stop_and_wait(1 * kMs));
}

TEST_CASE("afr present: the payload of seq s is rec[s % N], across the wrap") {
    PresentQueue<FakeRec, 4> q(&now_ns);
    std::lock_guard<std::mutex> lk(q.mu);
    for (uint32_t id = 1; id <= 11; ++id) {
        const uint64_t key = 100 + id;
        FakeRec& r = q.next_rec();
        CHECK(&r == &q.rec[q.fifo.next_seq() % 4]);
        r.id = id;
        const uint64_t seq = q.push(&key, 1);
        CHECK(seq == id);
        CHECK(q.rec[seq % 4].id == id);
        CHECK(q.rec[q.fifo.front_seq() % 4].id == id);  // one in flight at a time: the head is the record just pushed
        q.fifo.pop();
    }
}

TEST_CASE("afr present: knob parsing") {
    uint32_t d = 9;
    CHECK(parse_depth("0", &d));
    CHECK(d == 0);
    CHECK(parse_depth("3", &d));
    CHECK(d == 3);
    CHECK(!parse_depth("4", &d));
    CHECK(!parse_depth("", &d));
    CHECK(!parse_depth("2x", &d));
    CHECK(!parse_depth("-1", &d));
    CHECK(kDefaultDepthOwner <= kMaxDepth);

    PresentResultHook h[kMaxResultHooks];
    uint32_t n = 0;
    CHECK(parse_present_results("10:suboptimal,20:out_of_date", h, &n));
    REQUIRE(n == 2);
    CHECK(h[0].frame == 10);
    CHECK(h[0].r == VK_SUBOPTIMAL_KHR);
    CHECK(h[1].frame == 20);
    CHECK(h[1].r == VK_ERROR_OUT_OF_DATE_KHR);
    CHECK(parse_present_results("7:surface_lost", h, &n));
    CHECK(h[0].r == VK_ERROR_SURFACE_LOST_KHR);
    CHECK(!parse_present_results("1:a,2:b", h, &n));
    CHECK(n == 0);
    CHECK(!parse_present_results(":suboptimal", h, &n));
    CHECK(!parse_present_results("x:suboptimal", h, &n));
    CHECK(!parse_present_results("1:suboptimal,2:suboptimal,3:suboptimal,4:suboptimal,5:suboptimal", h, &n));
    CHECK(parse_present_results("1:suboptimal,2:suboptimal,3:suboptimal,4:suboptimal", h, &n));
    CHECK(n == 4);
}

TEST_CASE("afr present: the reported handover leaves out the DEBUG scan and the verify (pre-mortem 5)") {
    using wdb::mirror::afr::minus_diag;
    // The 5080's memcpy-rung frame: 207 ms measured, 206.3 ms of it the uniform scan over write-combined staging.
    CHECK(minus_diag(207000000, 206300000) == 700000);
    CHECK(minus_diag(1000, 0) == 1000);
    CHECK(minus_diag(1000, 1000) == 0);
    CHECK(minus_diag(1000, 5000) == 0);  // never below zero (clock granularity)
}


TEST_CASE("afr present: the diagnostics clock leaves out what a record queued behind (pre-mortem 5)") {
    using namespace wdb::mirror::afr;
    DiagClock pt;
    CHECK(diag_clock(pt, 100) == 0);
    // Record 1's DEBUG scan runs 1000..201000 on the present thread; record 2 is enqueued at 50000, mid-scan.
    diag_begin(pt, 1000);
    const uint64_t at_enq2 = diag_clock(pt, 50000);
    CHECK(at_enq2 == 49000);  // the part before the enqueue is not record 2's
    diag_end(pt, 201000);
    CHECK(diag_clock(pt, 300000) == 200000);
    // Record 2's own verify wait 210000..212000; its copy-in submitted at 215000.
    diag_begin(pt, 210000);
    diag_end(pt, 212000);
    const uint64_t excluded = minus_diag(diag_clock(pt, 215000), at_enq2);
    CHECK(excluded == 151000 + 2000);
    // Measured enqueue -> copy-in 165000 us; reported 12000: the queueing behind the scan is gone, the rest stays.
    CHECK(minus_diag(215000 - 50000, excluded) == 12000);
}

// ---- chaos exec H9: verification across different rasterisers (docs/CHAOS_EXEC.md 3.9.1) -------------------------------------

namespace {
std::vector<uint8_t> frame_bgra(uint32_t w, uint32_t h, bool flat) {
    std::vector<uint8_t> v(size_t{w} * h * 4);
    for (size_t i = 0; i < v.size(); ++i) v[i] = flat ? static_cast<uint8_t>(0x40 + (i % 4)) : static_cast<uint8_t>(i * 7 + 13);
    for (size_t i = 0; i < v.size(); ++i)  // keep every channel away from 0 and 255 so that +-3 never wraps
        v[i] = static_cast<uint8_t>(16 + v[i] % 200);
    return v;
}
void bump(std::vector<uint8_t>& v, size_t texels, int by) {
    for (size_t t = 0; t < texels; ++t) v[t * 4 * 3 + 1] = static_cast<uint8_t>(v[t * 4 * 3 + 1] + by);  // every third texel, channel 1
}
uint32_t a2r10(uint32_t r, uint32_t g, uint32_t b, uint32_t a) { return b | g << 10 | r << 20 | a << 30; }
void put32(uint8_t* p, uint32_t v) {
    for (int i = 0; i < 4; ++i) p[i] = static_cast<uint8_t>(v >> (8 * i));
}
}  // namespace

TEST_CASE("chaos verify: B8G8R8A8 640x360 within the tolerance and the 0.5 per cent rule") {
    const uint32_t w = 640, h = 360;
    const size_t px = size_t{w} * h;
    const std::vector<uint8_t> a = frame_bgra(w, h, false);
    REQUIRE_FALSE(frame_flat(a.data(), a.size(), 4));
    {
        std::vector<uint8_t> b = a;
        bump(b, 1000, 2);
        const VerifyDiff d = verify_diff(a.data(), b.data(), px, VK_FORMAT_B8G8R8A8_UNORM, 2);
        CHECK(d.px == px);
        CHECK(d.diff_px == 0);  // a delta of 2 is not above tol 2
        CHECK(d.max_delta == 2);
        CHECK_FALSE(d.exact);
        CHECK(d.supported);
        CHECK(verify_ok(d, false, 2));
        CHECK_FALSE(verify_ok(d, false, 0));  // tol 0: exact only
    }
    for (size_t n : {size_t{1152}, size_t{1153}}) {
        std::vector<uint8_t> b = a;
        bump(b, n, 3);
        const VerifyDiff d = verify_diff(a.data(), b.data(), px, VK_FORMAT_B8G8R8A8_UNORM, 2);
        CHECK(d.diff_px == n);
        CHECK(d.max_delta == 3);
        CHECK(verify_ok(d, false, 2) == (n == 1152));  // 1152 * 1000 == 230400 * 5
    }
    {  // tol 0 with one texel off by one: a mismatch
        std::vector<uint8_t> b = a;
        bump(b, 1, 1);
        const VerifyDiff d = verify_diff(a.data(), b.data(), px, VK_FORMAT_B8G8R8A8_UNORM, 0);
        CHECK(d.diff_px == 1);
        CHECK_FALSE(verify_ok(d, false, 0));
    }
    {  // identical
        const VerifyDiff d = verify_diff(a.data(), a.data(), px, VK_FORMAT_B8G8R8A8_UNORM, 2);
        CHECK(d.exact);
        CHECK(d.diff_px == 0);
        CHECK(d.max_delta == 0);
        CHECK(verify_ok(d, false, 0));
        CHECK(verify_ok(d, true, 2));
    }
}

TEST_CASE("chaos verify: a flat frame must match exactly") {
    const uint32_t w = 64, h = 32;
    const std::vector<uint8_t> a = frame_bgra(w, h, true);
    CHECK(frame_flat(a.data(), a.size(), 4));
    std::vector<uint8_t> b = a;
    b[4 * 100] = static_cast<uint8_t>(b[4 * 100] + 1);
    CHECK_FALSE(frame_flat(b.data(), b.size(), 4));
    const VerifyDiff d = verify_diff(a.data(), b.data(), size_t{w} * h, VK_FORMAT_B8G8R8A8_UNORM, 2);
    CHECK(d.diff_px == 0);
    CHECK(d.max_delta == 1);
    CHECK_FALSE(verify_ok(d, true, 2));
    CHECK(verify_ok(d, false, 2));
}

TEST_CASE("chaos verify: A2R10G10B10 in native units") {
    uint8_t a[4], b[4];
    put32(a, a2r10(500, 600, 700, 3));
    put32(b, a2r10(508, 600, 700, 3));  // 8 ten-bit units: 2 on the 0..255 scale
    VerifyDiff d = verify_diff(a, b, 1, VK_FORMAT_A2R10G10B10_UNORM_PACK32, 2);
    CHECK(d.max_delta == 2);
    CHECK(d.diff_px == 0);  // 8 <= ceil(2 * 1023 / 255) = 9
    CHECK(verify_ok(d, false, 2));
    put32(b, a2r10(510, 600, 700, 3));  // 10 > 9
    d = verify_diff(a, b, 1, VK_FORMAT_A2R10G10B10_UNORM_PACK32, 2);
    CHECK(d.diff_px == 1);
    put32(b, a2r10(501, 600, 700, 3));  // one LSB at tol 0: never rounded away
    d = verify_diff(a, b, 1, VK_FORMAT_A2B10G10R10_UNORM_PACK32, 0);
    CHECK(d.diff_px == 1);
    CHECK_FALSE(d.exact);
    CHECK_FALSE(verify_ok(d, false, 0));
    put32(b, a2r10(500, 600, 700, 2));  // one alpha step = 85
    d = verify_diff(a, b, 1, VK_FORMAT_A2R10G10B10_UNORM_PACK32, 2);
    CHECK(d.max_delta == 85);
    CHECK(d.diff_px == 1);
}

TEST_CASE("chaos verify: R16G16B16A16_SFLOAT and unsupported formats") {
    auto put16 = [](uint8_t* p, uint16_t v) {
        p[0] = static_cast<uint8_t>(v);
        p[1] = static_cast<uint8_t>(v >> 8);
    };
    uint8_t a[8] = {}, b[8] = {};
    for (int c = 0; c < 4; ++c) {
        put16(a + 2 * c, 0x3800);  // 0.5
        put16(b + 2 * c, 0x3800);
    }
    put16(b, 0x3802);  // 0.5 + 2^-10: 255 * 0.000977 = 0.249, rounded up: 1
    VerifyDiff d = verify_diff(a, b, 1, VK_FORMAT_R16G16B16A16_SFLOAT, 0);
    CHECK(d.max_delta == 1);
    CHECK(d.diff_px == 1);
    d = verify_diff(a, b, 1, VK_FORMAT_R16G16B16A16_SFLOAT, 2);
    CHECK(d.diff_px == 0);
    put16(b, 0x7e00);  // NaN on one side only
    d = verify_diff(a, b, 1, VK_FORMAT_R16G16B16A16_SFLOAT, 2);
    CHECK(d.max_delta == 255);
    CHECK(vdiff::half_to_float(0x3c00) == 1.0f);
    CHECK(vdiff::half_to_float(0xc000) == -2.0f);
    CHECK(vdiff::half_to_float(0x0001) > 0.0f);
    // exact against the definition, every finite half (the bit rebuild replaced std::ldexp: no libm in the layer)
    for (uint32_t h = 0; h < 0x10000; ++h) {
        const int e = (h >> 10) & 0x1f, m = h & 0x3ff;
        if (e == 31) continue;
        const double want = (e == 0 ? m * std::pow(2.0, -24) : (1024 + m) * std::pow(2.0, e - 25)) * ((h & 0x8000) ? -1 : 1);
        REQUIRE(static_cast<double>(vdiff::half_to_float(static_cast<uint16_t>(h))) == want);
    }
    const uint8_t fa[4] = {0, 0, 0x80, 0x3f}, fb[4] = {0, 0, 0x80, 0x3f};
    d = verify_diff(fa, fb, 4, VK_FORMAT_R32_SFLOAT, 2);
    CHECK_FALSE(d.supported);
    CHECK(d.exact);
    const uint8_t fc[4] = {1, 0, 0x80, 0x3f};
    d = verify_diff(fa, fc, 4, VK_FORMAT_R32_SFLOAT, 2);
    CHECK_FALSE(d.exact);
    CHECK_FALSE(verify_ok(d, false, 2));  // not decoded: bytes only
}

TEST_CASE("chaos verify: WDB_AFR_VERIFY_TOL") {
    int32_t t = 99;
    CHECK(parse_verify_tol("auto", &t));
    CHECK(t == -1);
    CHECK(parse_verify_tol("0", &t));
    CHECK(t == 0);
    CHECK(parse_verify_tol("255", &t));
    CHECK(t == 255);
    CHECK_FALSE(parse_verify_tol("256", &t));
    CHECK_FALSE(parse_verify_tol("-1", &t));
    CHECK_FALSE(parse_verify_tol("", &t));
    CHECK_FALSE(parse_verify_tol("2x", &t));
    CHECK(resolve_verify_tol(-1, true) == 2);
    CHECK(resolve_verify_tol(-1, false) == 0);
    CHECK(resolve_verify_tol(5, false) == 5);
    CHECK(resolve_verify_tol(0, true) == 0);
}

TEST_CASE("afr present: a semaphore / fence destroy drains only what is queued") {
    CHECK(!destroy_needs_drain(false, 0));
    CHECK(!destroy_needs_drain(false, 3));  // Stage 2a / no thread: nothing is deferred
    CHECK(!destroy_needs_drain(true, 0));   // the common case mid-game: no wait at all
    CHECK(destroy_needs_drain(true, 1));    // the teardown crash: the last record was still being presented
    CHECK(destroy_needs_drain(true, kMaxDepth));
}
