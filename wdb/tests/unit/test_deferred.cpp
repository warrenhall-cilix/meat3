// Unit tests for the list of destroys held back on device B after a degrade (src/layer/mirror/deferred.h, invariant 22).
#include "doctest/doctest.h"

#include <utility>
#include <vector>

#include "layer/mirror/deferred.h"

using namespace wdb::mirror;

namespace {

VkDevice const kDev = reinterpret_cast<VkDevice>(static_cast<uintptr_t>(0xB0B0));
std::vector<std::pair<VkDevice, uint64_t>> g_ran;  // (device, handle) per destroy, in call order
std::vector<std::pair<bool, void*>> g_alloc_seen;  // (callbacks given, their pUserData): the entry's copy is gone after the run

VKAPI_ATTR void VKAPI_CALL fake_destroy_buffer(VkDevice d, VkBuffer b, const VkAllocationCallbacks* a) {
    g_ran.emplace_back(d, deferred_bits(b));
    g_alloc_seen.emplace_back(a != nullptr, a ? a->pUserData : nullptr);
}
VKAPI_ATTR void VKAPI_CALL fake_free_memory(VkDevice d, VkDeviceMemory m, const VkAllocationCallbacks* a) {
    g_ran.emplace_back(d, deferred_bits(m) | 0x1000000ull);
    g_alloc_seen.emplace_back(a != nullptr, a ? a->pUserData : nullptr);
}

VkBuffer buf(uint64_t v) { return deferred_handle<VkBuffer>(v); }

struct Reset {
    Reset() {
        g_ran.clear();
        g_alloc_seen.clear();
    }
};

}  // namespace

TEST_CASE("deferred: entries run oldest first (the application's order), on the device given, through their own entry point") {
    Reset r;
    DeferredList l;
    CHECK(l.push(deferred_destroy(&fake_destroy_buffer, buf(1), nullptr)));
    CHECK(l.push(deferred_destroy(&fake_free_memory, deferred_handle<VkDeviceMemory>(2), nullptr)));
    CHECK(l.push(deferred_destroy(&fake_destroy_buffer, buf(3), nullptr)));
    CHECK(l.size() == 3);
    CHECK(g_ran.empty());  // nothing runs while queued
    CHECK(l.pushed() == 3);
    CHECK(l.released() == 0);

    CHECK(l.release(kDev) == 3);
    REQUIRE(g_ran.size() == 3);
    CHECK(g_ran[0] == std::make_pair(kDev, uint64_t{1}));
    CHECK(g_ran[1] == std::make_pair(kDev, uint64_t{0x1000002}));
    CHECK(g_ran[2] == std::make_pair(kDev, uint64_t{3}));
    CHECK(l.size() == 0);
    CHECK(l.released() == 3);
    CHECK(l.release(kDev) == 0);  // runs once only
    CHECK(g_ran.size() == 3);
}

TEST_CASE("deferred: the allocation callbacks are copied, null stays null") {
    Reset r;
    DeferredList l;
    int user = 7;
    {
        VkAllocationCallbacks cb{};
        cb.pUserData = &user;
        l.push(deferred_destroy(&fake_destroy_buffer, buf(1), &cb));
        cb.pUserData = nullptr;  // the application's struct goes away after its call
    }
    l.push(deferred_destroy(&fake_destroy_buffer, buf(2), nullptr));
    l.release(kDev);
    REQUIRE(g_alloc_seen.size() == 2);
    CHECK(g_alloc_seen[0] == std::make_pair(true, static_cast<void*>(&user)));
    CHECK(g_alloc_seen[1] == std::make_pair(false, static_cast<void*>(nullptr)));
}

TEST_CASE("deferred: settle drains the queue once B is idle, then destroys go straight to B") {
    Reset r;
    DeferredList l;
    l.push(deferred_destroy(&fake_destroy_buffer, buf(1), nullptr));
    l.push(deferred_destroy(&fake_destroy_buffer, buf(2), nullptr));
    CHECK_FALSE(l.settled());
    size_t ran = 0;
    CHECK(l.settle(kDev, &ran));
    CHECK(ran == 2);
    CHECK(l.settled());
    REQUIRE(g_ran.size() == 2);
    CHECK(g_ran[0].second == 1);
    CHECK(g_ran[1].second == 2);
    CHECK_FALSE(l.settle(kDev, &ran));  // already settled: nothing runs, nothing to log
    CHECK_FALSE(l.push(deferred_destroy(&fake_destroy_buffer, buf(3), nullptr)));  // the caller destroys it now
    CHECK(l.size() == 0);
    CHECK(l.pushed() == 2);
    CHECK(l.released() == 2);
    CHECK(g_ran.size() == 2);
}

TEST_CASE("deferred: abandon forgets the queue without touching B") {
    Reset r;
    DeferredList l;
    l.push(deferred_destroy(&fake_destroy_buffer, buf(1), nullptr));
    l.push(deferred_destroy(&fake_destroy_buffer, buf(2), nullptr));
    CHECK(l.abandon() == 2);
    CHECK(g_ran.empty());
    CHECK(l.size() == 0);
    CHECK(l.abandoned() == 2);
    CHECK(l.released() == 0);
    CHECK(l.release(kDev) == 0);
    CHECK(g_ran.empty());
}

TEST_CASE("deferred: abandon can hand the entries over instead of dropping them") {
    Reset r;
    DeferredList l;
    std::vector<Deferred> keep;
    keep.push_back(deferred_destroy(&fake_destroy_buffer, buf(9), nullptr));
    l.push(deferred_destroy(&fake_destroy_buffer, buf(1), nullptr));
    l.push(deferred_destroy(&fake_destroy_buffer, buf(2), nullptr));
    CHECK(l.abandon(&keep) == 2);
    CHECK(g_ran.empty());  // nothing runs on B
    REQUIRE(keep.size() == 3);
    CHECK(keep[1].h == deferred_bits(buf(1)));  // appended, in order
    CHECK(keep[2].h == deferred_bits(buf(2)));
    CHECK(l.size() == 0);
    CHECK(l.abandoned() == 2);
}

TEST_CASE("deferred: a hand-written entry carries its own payload") {
    Reset r;
    DeferredList l;
    Deferred e;
    e.run = [](const Deferred& d, VkDevice dev) { g_ran.emplace_back(dev, d.aux[0] + d.aux[1]); };
    e.aux[0] = 40;
    e.aux[1] = 2;
    l.push(e);
    l.release(kDev);
    REQUIRE(g_ran.size() == 1);
    CHECK(g_ran[0].second == 42);
}

namespace {
DeferredList* g_list = nullptr;
VKAPI_ATTR void VKAPI_CALL push_while_running(VkDevice d, VkBuffer b, const VkAllocationCallbacks* a) {
    fake_destroy_buffer(d, b, a);
    if (deferred_bits(b) == 1) {
        // runs without the list's lock held: a destroy arriving now is queued behind, not run before the older ones
        CHECK(g_list->push(deferred_destroy(&fake_destroy_buffer, buf(9), nullptr)));
        size_t ran = 0;
        CHECK_FALSE(g_list->settle(d, &ran));  // another thread is draining: it picks the new entry up
        CHECK_FALSE(g_list->settled());
    }
}
}  // namespace

TEST_CASE("deferred: entries run without the lock; a destroy queued meanwhile runs after them, then the list settles") {
    Reset r;
    DeferredList l;
    g_list = &l;
    l.push(deferred_destroy(&push_while_running, buf(1), nullptr));
    l.push(deferred_destroy(&fake_destroy_buffer, buf(2), nullptr));
    size_t ran = 0;
    CHECK(l.settle(kDev, &ran));
    CHECK(ran == 3);
    CHECK(l.settled());
    REQUIRE(g_ran.size() == 3);
    CHECK(g_ran[0].second == 1);
    CHECK(g_ran[1].second == 2);
    CHECK(g_ran[2].second == 9);
    CHECK(l.released() == 3);
    g_list = nullptr;
}
