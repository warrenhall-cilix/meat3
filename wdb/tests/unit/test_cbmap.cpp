// Unit tests for the command buffer map (src/layer/mirror/cbmap.h): lookups, the thread-local cache and the epoch.
#include "doctest/doctest.h"

#include <atomic>
#include <deque>
#include <thread>
#include <vector>

#include "layer/mirror/cbmap.h"

using wdb::mirror::CbMap;

namespace {
struct Entry {
    uint64_t gen;
};
}  // namespace

TEST_CASE("cbmap: insert / find / erase") {
    CbMap<Entry> m;
    Entry a{1}, b{2};
    CHECK(m.insert(0x1000, &a));
    CHECK_FALSE(m.insert(0x1000, &b));  // duplicate
    CHECK(m.insert(0x2000, &b));
    CHECK(m.size() == 2);
    CHECK(m.find(0x1000) == &a);
    CHECK(m.find(0x2000) == &b);
    CHECK(m.find(0x3000) == nullptr);
    CHECK(m.erase(0x1000) == &a);
    CHECK(m.erase(0x1000) == nullptr);
    CHECK(m.find(0x1000) == nullptr);
    CHECK(m.size() == 1);
}

TEST_CASE("cbmap: the thread-local cache serves repeated lookups without the shard lock") {
    CbMap<Entry> m;
    Entry a{1};
    m.insert(0x1000, &a);
    CHECK(m.find(0x1000) == &a);
    const uint64_t misses = m.cache_misses();
    for (int i = 0; i < 100; ++i) CHECK(m.find(0x1000) == &a);
    CHECK(m.cache_misses() == misses);
    CHECK(m.cache_hits() >= 100);
}

TEST_CASE("cbmap: an erase moves the epoch and invalidates the cached entry") {
    CbMap<Entry> m;
    Entry a{1};
    m.insert(0x1000, &a);
    CHECK(m.find(0x1000) == &a);  // cached
    const uint64_t ep = m.epoch();
    CHECK(m.erase(0x1000) == &a);
    CHECK(m.epoch() > ep);
    CHECK(m.find(0x1000) == nullptr);  // not served from the stale cache
}

TEST_CASE("cbmap: a bulk erase bumps the epoch once, after the last erase") {
    CbMap<Entry> m;
    std::vector<Entry> es(8, Entry{1});
    for (size_t i = 0; i < es.size(); ++i) m.insert(0x1000 + i * 0x100, &es[i]);
    for (size_t i = 0; i < es.size(); ++i) CHECK(m.find(0x1000 + i * 0x100) == &es[i]);
    const uint64_t ep = m.epoch();
    for (size_t i = 0; i < es.size(); ++i) CHECK(m.erase(0x1000 + i * 0x100, /*bump=*/false) == &es[i]);
    CHECK(m.epoch() == ep);
    m.bump_epoch();
    CHECK(m.epoch() == ep + 1);
    for (size_t i = 0; i < es.size(); ++i) CHECK(m.find(0x1000 + i * 0x100) == nullptr);
}

TEST_CASE("cbmap: two maps do not share a thread's cache") {
    CbMap<Entry> m1, m2;
    Entry a{1}, b{2};
    m1.insert(0x1000, &a);
    m2.insert(0x1000, &b);
    CHECK(m1.find(0x1000) == &a);
    CHECK(m2.find(0x1000) == &b);
    CHECK(m1.find(0x1000) == &a);
}

// Epoch churn: one key is reused by a writer that inserts generation g, erases it, and publishes g as gone. A reader
// that read `gone` BEFORE calling find() must never get an entry of a generation <= gone: that would be a stale cache.
TEST_CASE("cbmap: epoch churn, no reader ever sees an erased generation through its cache") {
    constexpr uint64_t kGens = 20000;
    constexpr int kReaders = 4;
    CbMap<Entry> m;
    std::deque<Entry> es;
    for (uint64_t g = 1; g <= kGens; ++g) es.push_back(Entry{g});
    std::atomic<uint64_t> gone{0};
    std::atomic<bool> done{false};
    std::atomic<uint64_t> stale{0}, found{0};
    std::vector<std::thread> readers;
    for (int r = 0; r < kReaders; ++r)
        readers.emplace_back([&] {
            while (!done.load(std::memory_order_acquire)) {
                const uint64_t g = gone.load(std::memory_order_acquire);
                Entry* e = m.find(0x7000);
                if (e) {
                    found.fetch_add(1, std::memory_order_relaxed);
                    if (e->gen <= g) stale.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    for (uint64_t g = 1; g <= kGens; ++g) {
        REQUIRE(m.insert(0x7000, &es[g - 1]));
        if (g % 16 == 0) std::this_thread::yield();
        Entry* back = m.erase(0x7000);
        REQUIRE(back == &es[g - 1]);
        gone.store(g, std::memory_order_release);
    }
    done.store(true, std::memory_order_release);
    for (auto& t : readers) t.join();
    CHECK(stale.load() == 0);
    CHECK(m.size() == 0);
    CHECK(m.epoch() >= kGens);
}

// ---- slab (src/layer/mirror/slab.h) and the per-type wrapper counters behind MIRROR_LEAK --------------------------------
#include "layer/mirror/runtime.h"
#include "layer/mirror/slab.h"

TEST_CASE("slab: live count is exact and slots are recycled without growing") {
    wdb::mirror::SlabPool<Entry, 8> p;
    std::vector<Entry*> v;
    for (int i = 0; i < 20; ++i) v.push_back(p.alloc());
    CHECK(p.live() == 20);
    CHECK(p.chunks() == 3);
    for (Entry* e : v) p.release(e);
    CHECK(p.live() == 0);
    CHECK(p.high_water() == 20);
    for (int i = 0; i < 20; ++i) CHECK(p.alloc() != nullptr);
    CHECK(p.chunks() == 3);  // warm: no new chunk
}

TEST_CASE("wrapped: per-type live counters see a leak and a release") {
    using namespace wdb::mirror;
    const size_t before = wrapped_live(WrapType::VkFence);
    VkFence f = new_wrapped<VkFence>(1, 2, kMaskBoth);
    VkFence g = new_wrapped<VkFence>(3, 4, kMaskA);
    CHECK(wrapped_live(WrapType::VkFence) == before + 2);
    release_wrapped(as_wrapped(f));
    CHECK(wrapped_live(WrapType::VkFence) == before + 1);
    release_wrapped(as_wrapped(g));
    CHECK(wrapped_live(WrapType::VkFence) == before);
    release_wrapped(as_wrapped(g));  // a second release of a dead wrapper is ignored (bad magic), not a double free
    CHECK(wrapped_live(WrapType::VkFence) == before);
}
