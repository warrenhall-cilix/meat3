// Ruling 30, the record path's shared counters: per-thread drop counters folded into the totals (split_counters.h and
// runtime.h count_drop), the command-buffer map's per-thread hit counter (cbmap.h) and b_gate's inlined fast test.
#include "doctest/doctest.h"

#include <atomic>
#include <thread>
#include <vector>

#include "layer/mirror/cbmap.h"
#include "layer/mirror/runtime.h"
#include "layer/mirror/split_counters.h"

using wdb::mirror::SplitCounters;

namespace wdb::mirror::test {
extern bool g_b_out_of_use;
}

namespace {

// Each test case its own counters (the state is per Tag).
struct TagSingle {};
struct TagThreads {};
struct TagExit {};
struct TagAlive {};
struct TagOverflow {};

constexpr size_t kCells = 400;  // more than one thread's table holds, so the overflow path runs too

TEST_CASE("split counters: one thread, exact before and after a fold") {
    using C = SplitCounters<kCells, TagSingle>;
    for (int i = 0; i < 10; ++i) C::add(3);
    C::add(7);
    CHECK(C::used_here() == 2);
    CHECK(C::get(3) == 10);  // a read folds: exact without the owner having folded
    CHECK(C::get(7) == 1);
    CHECK(C::get(5) == 0);
    C::add(3);
    CHECK(C::get(3) == 11);
    C::fold_thread();  // vkEndCommandBuffer
    CHECK(C::used_here() == 0);
    CHECK(C::folded(3) == 11);
    CHECK(C::get(3) == 11);  // folding twice never counts twice
    C::add(3);
    CHECK(C::get(3) == 12);
    C::fold_thread();
    C::fold_thread();  // nothing pending: no change
    CHECK(C::get(3) == 12);
}

TEST_CASE("split counters: totals equal under many threads, with a reader folding all the time") {
    using C = SplitCounters<kCells, TagThreads>;
    constexpr unsigned kThreads = 8;
    constexpr unsigned kPerThread = 20000;
    std::atomic<unsigned> finished{0};
    uint64_t last = 0;
    bool monotone = true;
    std::vector<std::thread> ts;
    for (unsigned t = 0; t < kThreads; ++t)
        ts.emplace_back([&, t] {
            for (unsigned i = 0; i < kPerThread; ++i) {
                C::add(i % 3);                                 // three cells shared by every thread
                C::add(static_cast<uint32_t>(10 + (i % 90)));  // ninety more: the table overflows into the totals
                if (i % 997 == 0) C::fold_thread();            // an "end of command buffer" now and then
            }
            if (t & 1u) C::fold_thread();  // odd threads end with a fold; even ones leave their counts to the exit fold
            finished.fetch_add(1);
        });
    while (finished.load() != kThreads) {  // the statistics thread: totals only ever grow
        const uint64_t n = C::get(0) + C::get(1) + C::get(2);
        if (n < last) monotone = false;
        last = n;
        std::this_thread::yield();
    }
    for (auto& th : ts) th.join();
    CHECK(monotone);
    uint64_t shared = 0, more = 0;
    for (uint32_t c = 0; c < 3; ++c) shared += C::get(c);
    for (uint32_t c = 10; c < 100; ++c) more += C::get(c);
    CHECK(shared == static_cast<uint64_t>(kThreads) * kPerThread);
    CHECK(more == static_cast<uint64_t>(kThreads) * kPerThread);
    CHECK(C::get(0) == static_cast<uint64_t>(kThreads) * 6667);  // i % 3 over 20000: 6667 / 6667 / 6666
    CHECK(C::get(1) == static_cast<uint64_t>(kThreads) * 6667);
    CHECK(C::get(2) == static_cast<uint64_t>(kThreads) * 6666);
    CHECK(C::threads_enrolled() == 0);  // every thread left the registry on exit
}

TEST_CASE("split counters: nothing is lost when a thread exits without folding") {
    using C = SplitCounters<kCells, TagExit>;
    std::thread t([] {
        for (int i = 0; i < 1234; ++i) C::add(42);
        C::add(43);
    });
    t.join();
    CHECK(C::threads_enrolled() == 0);
    CHECK(C::folded(42) == 1234);  // folded by the exit itself, not by this read
    CHECK(C::get(42) == 1234);
    CHECK(C::get(43) == 1);
}

TEST_CASE("split counters: a thread that never ends a command buffer is counted by every read") {
    using C = SplitCounters<kCells, TagAlive>;
    std::atomic<int> phase{0};
    std::thread t([&] {
        for (int i = 0; i < 500; ++i) C::add(9);
        phase.store(1);
        while (phase.load() != 2) std::this_thread::yield();
        for (int i = 0; i < 250; ++i) C::add(9);
        phase.store(3);
        while (phase.load() != 4) std::this_thread::yield();
    });
    while (phase.load() != 1) std::this_thread::yield();
    CHECK(C::threads_enrolled() == 1);
    CHECK(C::get(9) == 500);  // the statistics tick folds the live thread's table
    CHECK(C::get(9) == 500);
    phase.store(2);
    while (phase.load() != 3) std::this_thread::yield();
    CHECK(C::get(9) == 750);
    phase.store(4);
    t.join();
    CHECK(C::get(9) == 750);  // the exit fold adds nothing the reads already folded
    CHECK(C::threads_enrolled() == 0);
}

TEST_CASE("split counters: a full table sends new cells to the totals, exactly") {
    using C = SplitCounters<kCells, TagOverflow, 16>;
    for (uint32_t c = 0; c < kCells; ++c)
        for (uint32_t k = 0; k <= c % 4; ++k) C::add(c);
    CHECK(C::used_here() == C::kMaxUsed);
    for (uint32_t c = 0; c < kCells; ++c) CHECK(C::get(c) == c % 4 + 1);
    C::fold_thread();
    CHECK(C::used_here() == 0);
    for (uint32_t c = 0; c < kCells; ++c) CHECK(C::get(c) == c % 4 + 1);
}

}  // namespace

// ---- the mirror drop counters themselves (runtime.h) -------------------------------------------------------------------
TEST_CASE("count_drop: per-thread counts, drop_count and drop_total report what a shared counter reported") {
    using namespace wdb::mirror;
    const uint32_t id = kCmd_vkCmdDraw, id2 = kCmd_vkCmdDispatch;
    const uint64_t c0 = drop_count(id, DropReason::BNotActive), c1 = drop_count(id2, DropReason::BNotActive);
    const uint64_t t0 = drop_total(DropReason::BNotActive), t1 = drop_total(DropReason::BOutOfUse);
    constexpr unsigned kThreads = 6, kEach = 5000;
    std::vector<std::thread> ts;
    for (unsigned t = 0; t < kThreads; ++t)
        ts.emplace_back([t] {
            for (unsigned i = 0; i < kEach; ++i) {
                count_drop(i & 1u ? id : id2, DropReason::BNotActive);
                if (i % 100 == 0) count_drop(id, DropReason::BOutOfUse);
                if (t == 0 && i % 64 == 0) drops_fold_thread();
            }
        });
    for (auto& t : ts) t.join();
    CHECK(drop_count(id, DropReason::BNotActive) - c0 == kThreads * kEach / 2);
    CHECK(drop_count(id2, DropReason::BNotActive) - c1 == kThreads * kEach / 2);
    CHECK(drop_total(DropReason::BNotActive) - t0 == kThreads * kEach);
    CHECK(drop_total(DropReason::BOutOfUse) - t1 == kThreads * (kEach / 100));
    // this thread's own, not yet folded, are in the totals as well
    count_drop(id, DropReason::BNotActive);
    CHECK(drop_count(id, DropReason::BNotActive) - c0 == kThreads * kEach / 2 + 1);
}

// ---- b_gate: the inlined fast test answers what the full decision answers --------------------------------------------
TEST_CASE("b_gate: the fast path and the full decision agree in every state") {
    using namespace wdb::mirror;
    MirrorDevice md{};
    const ScopeRole roles[] = {ScopeRole::None, ScopeRole::Open, ScopeRole::Close};
    const ScopeKind kinds[] = {ScopeKind::Render, ScopeKind::Conditional, ScopeKind::Xfb};
    int cases = 0;
    for (int active = 0; active < 2; ++active)
        for (int degraded = 0; degraded < 2; ++degraded)
            for (int out_of_use = 0; out_of_use < 2; ++out_of_use)
                for (uint32_t supp = 0; supp < 4; ++supp)  // bit 0: a render scope suppressed, bit 1: a conditional one
                    for (ScopeRole role : roles)
                        for (ScopeKind kind : kinds)
                            for (int inside = 0; inside < 2; ++inside) {
                                CbState a{};
                                a.dev = &md;
                                a.b_active = active != 0;
                                a.suppress[static_cast<size_t>(ScopeKind::Render)] = supp & 1u;
                                a.suppress[static_cast<size_t>(ScopeKind::Conditional)] = (supp >> 1) & 1u;
                                a.suppress_depth = (supp & 1u) + ((supp >> 1) & 1u);
                                CbState b = a;
                                const CmdScope sc{role, kind, inside != 0};
                                g_b_degraded.store(degraded != 0);
                                test::g_b_out_of_use = out_of_use != 0;
                                const bool fast = b_gate(&a, kCmd_vkCmdDraw, sc);
                                const bool full = b_gate_slow(&b, kCmd_vkCmdDraw, sc);
                                CHECK(fast == full);
                                CHECK(a.b_active == b.b_active);
                                CHECK(a.suppress_depth == b.suppress_depth);
                                CHECK(a.afr == b.afr);
                                ++cases;
                            }
    g_b_degraded.store(false);
    test::g_b_out_of_use = false;
    CHECK(cases == 2 * 2 * 2 * 4 * 3 * 3 * 2);
}

// ---- cbmap: hits counted per thread, folded at the thread's next miss ---------------------------------------------------
TEST_CASE("cbmap: hits on several threads reach the total, and lookups write no shared counter") {
    struct E {
        int v;
    };
    wdb::mirror::CbMap<E> m;
    E e{1};
    m.insert(0x5000, &e);
    constexpr unsigned kThreads = 4, kHits = 1000;
    std::vector<std::thread> ts;
    for (unsigned t = 0; t < kThreads; ++t)
        ts.emplace_back([&] {
            CHECK(m.find(0x5000) == &e);  // miss: cached
            for (unsigned i = 0; i < kHits; ++i) CHECK(m.find(0x5000) == &e);
            CHECK(m.cache_hits() >= kHits);  // this thread's own, before any fold
            CHECK(m.find(0x6000) == nullptr);  // a miss folds this thread's hits
        });
    for (auto& t : ts) t.join();
    CHECK(m.cache_hits() >= static_cast<uint64_t>(kThreads) * kHits);
    CHECK(m.cache_misses() == static_cast<uint64_t>(kThreads) * 2);
}
