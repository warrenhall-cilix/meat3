#include "doctest/doctest.h"

#include <algorithm>
#include <cstring>
#include <atomic>
#include <set>
#include <thread>

#include "layer/state.h"

using namespace wdb;
using namespace wdb::recon;

TEST_CASE("LineBuf: formats and truncates without overflow") {
    LineBuf<32> b;
    b.add("a=%d", 5);
    b.add(" b=%s", "xy");
    CHECK(std::strcmp(b.c_str(), "a=5 b=xy") == 0);
    CHECK_FALSE(b.truncated());
    b.add(" long=%s", "0123456789012345678901234567890123456789");
    CHECK(b.truncated());
    CHECK(std::strlen(b.c_str()) == 31);
    CHECK(std::strcmp(b.c_str() + 28, "...") == 0);
    b.add("more");  // no-op once full
    CHECK(std::strlen(b.c_str()) == 31);
}

TEST_CASE("NameTable: stable names, per-kind sequences, erase, groups") {
    NameTable t;
    CHECK(std::strcmp(t.assign(NameTable::Semaphore, 0x10, 2).c_str(), "S0") == 0);
    CHECK(std::strcmp(t.assign(NameTable::Semaphore, 0x20, 1).c_str(), "S1") == 0);
    CHECK(std::strcmp(t.assign(NameTable::Semaphore, 0x10, 9).c_str(), "S0") == 0);  // existing wins
    CHECK(t.lookup(NameTable::Semaphore, 0x10)->flags == 2);
    CHECK(std::strcmp(t.assign(NameTable::Fence, 0x10).c_str(), "F0") == 0);  // separate namespace
    CHECK(std::strcmp(t.name(NameTable::Swapchain, 0x99).c_str(), "SC0") == 0);
    CHECK(std::strcmp(t.assign(NameTable::Queue, 0x5, 0, 1, "D1Q0").c_str(), "D1Q0") == 0);
    CHECK(t.erase(NameTable::Semaphore, 0x10));
    CHECK_FALSE(t.contains(NameTable::Semaphore, 0x10));
    CHECK(std::strcmp(t.name(NameTable::Semaphore, 0x10).c_str(), "S2") == 0);  // reuse of a handle gets a new name
    t.assign(NameTable::Queue, 0x6, 0, 1, "D1Q1");
    t.assign(NameTable::Queue, 0x7, 0, 0, "Q0");
    CHECK(t.erase_group(NameTable::Queue, 1) == 2);
    CHECK(t.size(NameTable::Queue) == 1);
}

TEST_CASE("TrackedFilter: no false negatives") {
    TrackedFilter f;
    CHECK_FALSE(f.maybe(0x1000));
    for (uint64_t h = 0x1000; h < 0x1000 + 200 * 16; h += 16) f.add(h);
    for (uint64_t h = 0x1000; h < 0x1000 + 200 * 16; h += 16) CHECK(f.maybe(h));
    int fp = 0;
    for (uint64_t h = 0x900000; h < 0x900000 + 1000 * 16; h += 16) fp += f.maybe(h) ? 1 : 0;
    CHECK(fp < 50);  // 200 entries in 64 Kbit: a handful of false positives at most
}

TEST_CASE("FrameWindow: inclusive range, absent means never") {
    CHECK_FALSE(FrameWindow::from(std::nullopt).contains(0));
    FrameWindow w = FrameWindow::from(FrameRange{10, 12});
    CHECK_FALSE(w.contains(9));
    CHECK(w.contains(10));
    CHECK(w.contains(12));
    CHECK_FALSE(w.contains(13));
    CHECK(FrameWindow::from(FrameRange{0, 0}).contains(0));
}

TEST_CASE("feature_origin: struct name to extension") {
    CHECK(std::strcmp(feature_origin("VkPhysicalDeviceDescriptorBufferFeaturesEXT").ext->name, "VK_EXT_descriptor_buffer") == 0);
    CHECK(std::strcmp(feature_origin("VkPhysicalDeviceRayQueryFeaturesKHR").ext->name, "VK_KHR_ray_query") == 0);
    CHECK(std::strcmp(feature_origin("VkPhysicalDeviceAccelerationStructureFeaturesKHR").ext->name,
                      "VK_KHR_acceleration_structure") == 0);
    CHECK(std::strcmp(feature_origin("VkPhysicalDevicePresentIdFeaturesKHR").ext->name, "VK_KHR_present_id") == 0);
    CHECK(std::strcmp(feature_origin("VkPhysicalDeviceDescriptorSetHostMappingFeaturesVALVE").ext->name,
                      "VK_VALVE_descriptor_set_host_mapping") == 0);
    CHECK(std::strcmp(feature_origin("VkPhysicalDeviceMaintenance5FeaturesKHR").ext->name, "VK_KHR_maintenance5") == 0);
    FeatureOrigin core = feature_origin("VkPhysicalDeviceVulkan12Features");
    CHECK(core.ext == nullptr);
    CHECK(core.core_minor == 2);
    FeatureOrigin prom = feature_origin("VkPhysicalDeviceTimelineSemaphoreFeatures");
    REQUIRE(prom.ext != nullptr);
    CHECK(std::strcmp(prom.ext->name, "VK_KHR_timeline_semaphore") == 0);
    CHECK(prom.core_minor == 2);
    CHECK(feature_origin("VkPhysicalDeviceFeatures").ext == nullptr);
    CHECK(feature_origin(nullptr).ext == nullptr);
    CHECK(feature_origin("VkPhysicalDeviceNoSuchThingFeaturesEXT").ext == nullptr);
}

TEST_CASE("SwapchainTracker: acquire/present latency and outstanding images") {
    SwapchainTracker t;
    t.on_create(1, 2560, 1440);
    t.on_images(1, 3);
    CHECK(t.matches_extent(2560, 1440));
    CHECK_FALSE(t.matches_extent(1920, 1080));
    CHECK(t.on_acquire(1, 0, 1000) == 1);
    CHECK(t.on_acquire(1, 1, 1500) == 2);
    CHECK(t.outstanding(1) == 2);
    SwapchainTracker::PresentInfo p = t.on_present(1, 0, 4000);
    CHECK(p.known);
    CHECK(p.had_acquire);
    CHECK(p.latency_ns == 3000);
    CHECK(p.outstanding == 1);
    CHECK(p.presents == 1);
    p = t.on_present(1, 0, 5000);  // presented without a fresh acquire
    CHECK_FALSE(p.had_acquire);
    CHECK(p.presents == 2);
    CHECK(t.presents(1) == 2);
    CHECK(t.on_acquire(2, 0, 1) == 0);  // unknown swapchain
    CHECK_FALSE(t.on_present(2, 0, 1).known);
    t.on_destroy(1);
    CHECK_FALSE(t.matches_extent(2560, 1440));
    CHECK(t.outstanding(1) == 0);
}

TEST_CASE("summarise_intervals: nearest-rank percentiles and implied Hz") {
    uint32_t v[100];
    for (uint32_t i = 0; i < 100; ++i) v[i] = (100 - i) * 100'000u;  // 10.0 ms .. 0.1 ms, reversed
    SwapchainTracker::Pacing p;
    summarise_intervals(v, 100, &p);
    CHECK(p.samples == 100);
    CHECK(p.p5_ms == doctest::Approx(0.6));     // index round(0.05 * 99) = 5
    CHECK(p.median_ms == doctest::Approx(5.1)); // index round(0.50 * 99) = 50
    CHECK(p.p95_ms == doctest::Approx(9.5));
    CHECK(p.p99_ms == doctest::Approx(9.9));
    CHECK(p.hz == doctest::Approx(1000.0 / 5.1));
    SwapchainTracker::Pacing z;
    summarise_intervals(v, 0, &z);
    CHECK(z.samples == 0);
    CHECK(z.hz == 0);
}

TEST_CASE("SwapchainTracker: present pacing ring, refresh and periodic reports") {
    SwapchainTracker t;
    t.on_create(1, 2560, 1440, 2);  // FIFO
    SwapchainTracker::Pacing p;
    CHECK(t.pacing(1, &p));
    CHECK(p.samples == 0);           // no present yet
    CHECK(p.refresh_ns == -1);
    CHECK(p.present_mode == 2);
    const uint64_t step = 6'944'444;  // 144 Hz
    for (uint64_t i = 0; i < 11; ++i) t.on_present(1, 0, 1'000'000 + i * step);
    CHECK(t.pacing(1, &p));
    CHECK(p.samples == 10);          // the first present has no predecessor
    CHECK(p.presents == 11);
    CHECK(p.w == 2560);
    CHECK(p.h == 1440);
    CHECK(p.median_ms == doctest::Approx(6.944444).epsilon(1e-6));
    CHECK(p.hz == doctest::Approx(144.0).epsilon(1e-4));
    t.set_refresh(1, 6'944'444);
    CHECK(t.pacing(1, &p));
    CHECK(p.refresh_ns == 6'944'444);

    // The ring keeps the last kPacingRing intervals: older (slow) ones fall out.
    SwapchainTracker r;
    r.on_create(2, 1920, 1080, 0);
    uint64_t now = 1;
    for (uint32_t i = 0; i < 100; ++i) r.on_present(2, 0, now += 50'000'000);  // 20 Hz
    for (uint32_t i = 0; i < SwapchainTracker::kPacingRing; ++i) r.on_present(2, 0, now += 10'000'000);  // 100 Hz
    CHECK(r.pacing(2, &p));
    CHECK(p.samples == SwapchainTracker::kPacingRing);
    CHECK(p.p99_ms == doctest::Approx(10.0));
    CHECK(p.hz == doctest::Approx(100.0));

    // Intervals beyond the uint32 range saturate rather than wrap.
    r.on_present(2, 0, now + 10'000'000'000ull);
    CHECK(r.pacing(2, &p));
    CHECK(p.p99_ms == doctest::Approx(10.0));
    CHECK(p.samples == SwapchainTracker::kPacingRing);

    // take_pacing_due: only swapchains with presents since their last report, each reported once.
    SwapchainTracker::Pacing out[4];
    CHECK(r.take_pacing_due(out, 4) == 1);
    CHECK(out[0].sc == 2);
    CHECK(r.take_pacing_due(out, 4) == 0);
    r.on_present(2, 0, now + 20'000'000'000ull);
    CHECK(r.take_pacing_due(out, 4) == 1);
    CHECK_FALSE(r.pacing(3, &p));  // unknown swapchain
    r.on_destroy(2);
    CHECK_FALSE(r.pacing(2, &p));
    CHECK(r.take_pacing_due(out, 4) == 0);
}

TEST_CASE("CmdSummaryTable: aggregation, target merging, reset on begin") {
    CmdSummaryTable t;
    CHECK(t.begin(0xA0) == 1);
    t.with(0xA0, [](CmdSummary& s) {
        s.draws += 3;
        s.dispatches += 1;
        s.note_target(0x77, TK_Rt);
        s.note_target(0x77, TK_Barrier);
        s.note_target(0x88, TK_BlitDst);
    });
    CmdSummary s = t.snapshot(0xA0);
    CHECK(s.rec == 1);
    CHECK(s.draws == 3);
    REQUIRE(s.ntargets == 2);
    CHECK(s.targets[0].image == 0x77);
    CHECK(s.targets[0].kinds == (TK_Rt | TK_Barrier));
    CHECK(s.targets[1].kinds == TK_BlitDst);
    CHECK(t.begin(0xA0) == 2);  // re-record: counters reset, sequence advances
    CHECK(t.snapshot(0xA0).draws == 0);
    CHECK(t.snapshot(0xA0).ntargets == 0);
    CHECK(t.snapshot(0xBEEF).rec == 0);  // unknown
    t.erase(0xA0);
    CHECK(t.size() == 0);
}

TEST_CASE("CmdSummary: target overflow is counted, not stored") {
    CmdSummary s;
    for (uint64_t i = 1; i <= 8; ++i) s.note_target(i, TK_CopyDst);
    CHECK(s.ntargets == CmdSummary::kMaxTargets);
    CHECK(s.dropped_targets == 2);
}

TEST_CASE("CmdSummaryTable: concurrent recording on distinct buffers") {
    CmdSummaryTable t;
    std::vector<std::thread> th;
    for (uint64_t i = 0; i < 4; ++i) {
        th.emplace_back([&t, i] {
            uint64_t cb = 0x1000 + i * 0x10;
            t.begin(cb);
            for (int n = 0; n < 1000; ++n) t.with(cb, [](CmdSummary& s) { ++s.draws; });
        });
    }
    for (auto& x : th) x.join();
    for (uint64_t i = 0; i < 4; ++i) CHECK(t.snapshot(0x1000 + i * 0x10).draws == 1000);
}

TEST_CASE("DeltaCounters: accumulate and drain") {
    DeltaCounters c;
    c.add(5);
    c.add(5, 2);
    c.add(9);
    auto d = c.drain();
    std::set<std::pair<uint64_t, uint64_t>> got(d.begin(), d.end());
    CHECK(got == std::set<std::pair<uint64_t, uint64_t>>{{5, 3}, {9, 1}});
    CHECK(c.drain().empty());
    c.add(5);
    CHECK(c.drain().size() == 1);
    for (uint64_t k = 1; k <= DeltaCounters::kSlots + 10; ++k) c.add(k);
    CHECK(c.take_overflow() >= 10);
}

TEST_CASE("PeriodicGate: arms on first call, then fires once per period") {
    PeriodicGate g;
    CHECK_FALSE(g.due(1000, 100));  // arms, next=1100
    CHECK_FALSE(g.due(1050, 100));
    CHECK(g.due(1100, 100));
    CHECK_FALSE(g.due(1150, 100));
    CHECK(g.due(5000, 100));
}

TEST_CASE("RateLimiter: caps per window and counts suppressed") {
    RateLimiter r(3, 1000);
    CHECK(r.allow(10));
    CHECK(r.allow(11));
    CHECK(r.allow(12));
    CHECK_FALSE(r.allow(13));
    CHECK_FALSE(r.allow(14));
    CHECK(r.take_suppressed() == 2);
    CHECK(r.take_suppressed() == 0);
    CHECK(r.allow(1010));  // new window
}

TEST_CASE("MemTotals: per type totals, dirty drain") {
    MemTotals m;
    m.on_alloc(0, 3, 100);
    m.on_alloc(0, 3, 50);
    m.on_alloc(0, 1, 10);
    m.on_free(0, 3, 100);
    auto d = m.drain_dirty();
    REQUIRE(d.size() == 2);
    CHECK(d[0].first.type == 1);
    CHECK(d[1].first.type == 3);
    CHECK(d[1].second.allocs == 2);
    CHECK(d[1].second.bytes == 150);
    CHECK(d[1].second.frees == 1);
    CHECK(d[1].second.freed_bytes == 100);
    CHECK(m.drain_dirty().empty());
    m.on_free(0, 1, 10);
    CHECK(m.drain_dirty().size() == 1);
}

TEST_CASE("CmdSummaryTable: cached pointers, generation, pool erase") {
    CmdSummaryTable t;
    CmdSummary* a = t.get(0x10);
    a->pool = 7;
    t.get(0x20)->pool = 7;
    t.get(0x30)->pool = 8;
    uint64_t g0 = t.generation();
    CHECK(t.get(0x10) == a);          // stable
    CHECK(t.begin(0x10) == 1);
    CHECK(a->pool == 7);              // reset keeps the pool
    CHECK(t.generation() == g0);      // get/begin do not invalidate caches
    CHECK(t.erase_pool(7) == 2);
    CHECK(t.generation() != g0);      // erasing does
    CHECK(t.size() == 1);
    uint64_t g1 = t.generation();
    t.erase(0x30);
    CHECK(t.generation() != g1);
}

TEST_CASE("CmdSummary: swapchain targets evict others when full") {
    CmdSummary s;
    for (uint64_t i = 1; i <= CmdSummary::kMaxTargets; ++i) s.note_target(i, TK_Rt);
    s.note_target(100, TK_Rt | TK_Swapchain);
    bool found = false;
    for (int i = 0; i < s.ntargets; ++i) found = found || s.targets[i].image == 100;
    CHECK(found);
    CHECK(s.dropped_targets == 1);
    s.note_target(101, TK_Rt);  // non-swapchain: dropped
    for (int i = 0; i < s.ntargets; ++i) CHECK(s.targets[i].image != 101);
}

TEST_CASE("SwapchainTracker: outstanding_all is sorted") {
    SwapchainTracker t;
    t.on_create(5, 1, 1);
    t.on_create(2, 1, 1);
    t.on_acquire(5, 0, 10);
    auto v = t.outstanding_all();
    REQUIRE(v.size() == 2);
    CHECK(v[0].first == 2);
    CHECK(v[1].second == 1);
}

TEST_CASE("parse_cmdbuf_mode: values, default, unknown") {
    bool ok = false;
    CHECK(parse_cmdbuf_mode("all", &ok) == CmdbufMode::All);
    CHECK(ok);
    CHECK(parse_cmdbuf_mode(" OFF ", &ok) == CmdbufMode::Off);
    CHECK(ok);
    CHECK(parse_cmdbuf_mode("interesting", &ok) == CmdbufMode::Interesting);
    CHECK(parse_cmdbuf_mode("", &ok) == CmdbufMode::Interesting);
    CHECK(ok);
    CHECK(parse_cmdbuf_mode("bogus", &ok) == CmdbufMode::Interesting);
    CHECK_FALSE(ok);
    CHECK(std::strcmp(to_string(CmdbufMode::All), "all") == 0);
}

TEST_CASE("should_log_cmdbuf: mode / window / tracked-write matrix") {
    for (bool w : {false, true}) {
        for (bool t : {false, true}) {
            CHECK(should_log_cmdbuf(CmdbufMode::All, w, t));
            CHECK_FALSE(should_log_cmdbuf(CmdbufMode::Off, w, t));
            CHECK(should_log_cmdbuf(CmdbufMode::Interesting, w, t) == (w || t));
        }
    }
}

TEST_CASE("writes_tracked: only writes to tracked images count") {
    auto tracked = [](uint64_t im) { return im == 0x10 || im == 0x20; };
    CmdSummary s;
    CHECK_FALSE(writes_tracked(s, tracked));
    s.note_target(0x10, TK_Barrier | TK_ToPresent);  // barrier only
    CHECK_FALSE(writes_tracked(s, tracked));
    s.note_target(0x99, TK_BlitDst);  // write, but untracked
    CHECK_FALSE(writes_tracked(s, tracked));
    s.note_target(0x20, TK_Rt);
    CHECK(writes_tracked(s, tracked));
    for (uint8_t k : {TK_BlitDst, TK_CopyDst, TK_Clear, TK_Rt}) {
        CmdSummary c;
        c.note_target(0x10, k);
        CHECK(writes_tracked(c, tracked));
    }
}

namespace {
std::vector<std::pair<uint64_t, FrameTotals>> drain_all(FrameAggregator& f) {
    std::vector<std::pair<uint64_t, FrameTotals>> v;
    f.drain([&](uint64_t q, const FrameTotals& t) { v.emplace_back(q, t); });
    return v;
}
}  // namespace

TEST_CASE("FrameAggregator: per-queue totals, drain resets") {
    FrameAggregator f;
    CHECK(drain_all(f).empty());
    f.add_submit(2);
    f.add_batch(2, 3, 10, 1, 2, 0, 5);
    f.add_batch(2, 1, 4, 0, 0, 1, 1);
    f.add_submit(2);
    f.add_submit(1);
    f.add_batch(1, 2, 0, 7, 0, 0, 0);
    auto d = drain_all(f);
    REQUIRE(d.size() == 2);
    CHECK(d[0].first == 1);
    CHECK(d[0].second.dispatches == 7);
    CHECK(d[1].first == 2);
    CHECK(d[1].second.submits == 2);
    CHECK(d[1].second.cmdbufs == 4);
    CHECK(d[1].second.draws == 14);
    CHECK(d[1].second.copies == 2);
    CHECK(d[1].second.blits == 1);
    CHECK(d[1].second.barriers == 6);
    CHECK(drain_all(f).empty());
    f.add_submit(1);
    CHECK(drain_all(f).size() == 1);
}

TEST_CASE("FrameAggregator: more queues than slots fold into the last slot") {
    FrameAggregator f;
    for (uint64_t q = 1; q <= FrameAggregator::kMaxQueues + 5; ++q) f.add_submit(q);
    auto d = drain_all(f);
    REQUIRE(d.size() == FrameAggregator::kMaxQueues);
    uint64_t total = 0;
    for (auto& e : d) total += e.second.submits;
    CHECK(total == FrameAggregator::kMaxQueues + 5);
}

TEST_CASE("submit_lines_enabled: first N frames plus the window") {
    FrameWindow none;
    FrameWindow w = FrameWindow::from(FrameRange{100, 102});
    CHECK(submit_lines_enabled(0, 5, none));
    CHECK(submit_lines_enabled(4, 5, none));
    CHECK_FALSE(submit_lines_enabled(5, 5, none));
    CHECK_FALSE(submit_lines_enabled(0, 0, none));
    CHECK(submit_lines_enabled(101, 5, w));      // window overrides the cap
    CHECK_FALSE(submit_lines_enabled(103, 5, w));
}

TEST_CASE("ViewImageMap: insert, overwrite, erase, bucket overflow is counted") {
    ViewImageMap m;
    CHECK(m.find(0x10) == 0);
    m.insert(0x10, 0xa);
    m.insert(0x18, 0xb);
    CHECK(m.find(0x10) == 0xa);
    m.insert(0x10, 0xc);
    CHECK(m.find(0x10) == 0xc);
    m.erase(0x10);
    CHECK(m.find(0x10) == 0);
    CHECK(m.find(0x18) == 0xb);
    for (uint64_t v = 1; v <= 20000; ++v) m.insert(v * 8, v);  // far beyond capacity of some buckets
    CHECK(m.dropped() > 0);
    uint64_t hit = 0;
    for (uint64_t v = 1; v <= 20000; ++v) hit += (m.find(v * 8) == v);
    CHECK(hit + m.dropped() >= 20000);
}

TEST_CASE("ViewImageMap: lock-free readers while a writer churns") {
    ViewImageMap m;
    m.insert(0x1000, 7);
    std::atomic<bool> stop{false};
    std::thread w([&] {
        for (uint64_t i = 1; i < 20000; ++i) {
            m.insert(0x2000 + i * 8, i);
            m.erase(0x2000 + i * 8);
        }
        stop = true;
    });
    uint64_t bad = 0;
    while (!stop) bad += (m.find(0x1000) != 7);
    w.join();
    CHECK(bad == 0);
}

TEST_CASE("SummaryCache: multi-entry, generation flush, round-robin replacement") {
    SummaryCache c;
    CmdSummary s[10];
    CHECK(c.find(1, 1) == nullptr);
    for (uint64_t i = 0; i < 8; ++i) c.put(i + 1, 1, &s[i]);
    for (uint64_t i = 0; i < 8; ++i) CHECK(c.find(i + 1, 1) == &s[i]);  // all eight resident at once
    c.put(100, 1, &s[8]);                                               // evicts the oldest (cb 1)
    CHECK(c.find(100, 1) == &s[8]);
    CHECK(c.find(1, 1) == nullptr);
    CHECK(c.find(2, 1) == &s[1]);
    CHECK(c.find(2, 2) == nullptr);                                     // a newer generation empties the cache
    c.put(2, 2, &s[1]);
    CHECK(c.find(3, 2) == nullptr);
}

TEST_CASE("NameTable::lookup_many: one call, found flags") {
    NameTable t;
    t.assign(NameTable::Image, 5, 1);
    t.assign(NameTable::Image, 9, 0);
    uint64_t h[3] = {5, 7, 9};
    NameTable::Entry e[3];
    bool found[3];
    t.lookup_many(NameTable::Image, h, 3, e, found);
    CHECK(found[0]);
    CHECK_FALSE(found[1]);
    CHECK(found[2]);
    CHECK(e[0].flags == 1);
}
