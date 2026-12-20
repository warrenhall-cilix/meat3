#include "doctest/doctest.h"

#include <atomic>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "common/ring.h"

using wdb::log::MpscRing;

TEST_CASE("ring: FIFO, tags and lengths round-trip, wrap-around pads") {
    MpscRing r(1024);
    std::vector<std::string> got;
    std::vector<uint32_t> tags;
    auto drain = [&] { r.drain([&](const char* d, size_t n, uint32_t t) { got.emplace_back(d, n); tags.push_back(t); }); };
    // 300 records of varying size through a 1 KiB ring: many laps, so pads are exercised.
    size_t pushed = 0;
    for (int i = 0; i < 300; ++i) {
        std::string m = "rec" + std::to_string(i) + std::string(static_cast<size_t>(i % 37), 'x');
        if (!r.push(m.data(), m.size(), static_cast<uint32_t>(i % 3))) {
            drain();
            REQUIRE(r.push(m.data(), m.size(), static_cast<uint32_t>(i % 3)));
        }
        ++pushed;
    }
    drain();
    REQUIRE(got.size() == pushed);
    for (size_t i = 0; i < got.size(); ++i) {
        CHECK(got[i].compare(0, 3, "rec") == 0);
        CHECK(got[i] == "rec" + std::to_string(i) + std::string(i % 37, 'x'));
        CHECK(tags[i] == i % 3);
    }
    CHECK(r.reserved() == r.consumed());
}

TEST_CASE("ring: a full ring rejects pushes and recovers after draining") {
    MpscRing r(1024);
    std::string m(100, 'a');
    size_t ok = 0;
    while (r.push(m.data(), m.size(), 0)) ++ok;
    CHECK(ok >= 5);
    CHECK(ok < 10);
    CHECK_FALSE(r.push(m.data(), m.size(), 0));
    CHECK(r.drain([](const char*, size_t, uint32_t) {}) == ok);
    CHECK(r.push(m.data(), m.size(), 0));
    CHECK_FALSE(r.push(m.data(), r.max_payload() + 1, 0));  // oversized
}

TEST_CASE("ring: multi-producer stress, nothing lost or torn, per-producer order kept") {
    MpscRing r(1 << 16);
    constexpr int kProducers = 6;
    constexpr int kPer = 20000;
    std::atomic<uint64_t> rejected{0};
    std::atomic<bool> done{false};
    std::vector<std::thread> ts;
    for (int p = 0; p < kProducers; ++p) {
        ts.emplace_back([&, p] {
            for (int i = 0; i < kPer; ++i) {
                char buf[64];
                int n = std::snprintf(buf, sizeof buf, "%d:%d:%.*s", p, i, i % 20, "ABCDEFGHIJKLMNOPQRST");
                while (!r.push(buf, static_cast<size_t>(n), 0)) {  // retry so the count is exact
                    rejected.fetch_add(1, std::memory_order_relaxed);
                    std::this_thread::yield();
                }
            }
        });
    }
    std::vector<int> next(kProducers, 0);
    uint64_t total = 0, bad = 0;
    auto consume = [&] {
        r.drain([&](const char* d, size_t n, uint32_t) {
            int p = -1, i = -1;
            std::string s(d, n);
            if (std::sscanf(s.c_str(), "%d:%d:", &p, &i) != 2 || p < 0 || p >= kProducers) {
                ++bad;
                return;
            }
            std::string want = std::to_string(p) + ":" + std::to_string(i) + ":" + std::string("ABCDEFGHIJKLMNOPQRST").substr(0, static_cast<size_t>(i % 20));
            if (s != want || i != next[static_cast<size_t>(p)]++) ++bad;
            ++total;
        });
    };
    std::thread watcher([&] {
        for (auto& t : ts) t.join();
        done = true;
    });
    while (!done) consume();
    watcher.join();
    consume();
    CHECK(total == static_cast<uint64_t>(kProducers) * kPer);
    CHECK(bad == 0);
}
