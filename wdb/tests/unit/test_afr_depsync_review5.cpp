// Review 5 (REVIEW5.md of join-o 9dde745) and the lead's rulings on it ("join-o as reviewed"): F3 (vkFreeMemory of memory with no
// tracked image bound never takes pool_mu, so it never waits for a present's transfer) and F7 (DRM-modifier and external-memory
// images refuse the hold).
#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "layer/mirror/afr_depsync_free.h"
#include "layer/mirror/afr_depsync_touch.h"

using namespace wdb::mirror::afr::dsync;
using clk = std::chrono::steady_clock;

namespace {
struct Rec {
    std::vector<int*> imgs;  // tracked images bound to the memory (afr_depsync.cpp MemRec::imgs)
};
// A present holds pool_mu for `hold` (its synchronous transfer, waiting for the other card's frame under the cpu form). A free on
// another thread runs the pre-free hook. fixed: before_free_memory as of F3 (free_memory_precheck first); else 9dde745's form
// (pool_mu whenever the registry knows the memory). Returns how long the free waited.
long long free_while_present(bool fixed, bool image_bound, std::chrono::milliseconds hold, FreePath* path_out, bool* erased) {
    // Static: one address each for the whole test binary. Stack mutexes reuse the addresses of other tests' mutexes (std::mutex has
    // no destroy call ThreadSanitizer sees), which made TSan join this model's order with review 4's into a false inversion.
    static std::shared_mutex g_mu;
    static std::mutex pool_mu;
    std::unordered_map<const void*, Rec> mems;
    int img = 0;
    const void* mem = &mems;  // any unique key
    mems[mem] = Rec{};
    if (image_bound) mems[mem].imgs.push_back(&img);
    std::atomic<bool> holding{false};
    std::thread present([&] {
        std::lock_guard<std::mutex> lk(pool_mu);
        holding = true;
        std::this_thread::sleep_for(hold);
    });
    while (!holding.load()) std::this_thread::yield();
    const auto t0 = clk::now();
    FreePath path = FreePath::Images;
    if (fixed) path = free_memory_precheck(g_mu, mems, mem);
    if (!fixed || path == FreePath::Images) {
        {
            std::shared_lock<std::shared_mutex> lk(g_mu);
            if (!mems.count(mem)) path = FreePath::Untracked;
        }
        if (path != FreePath::Untracked) {
            std::lock_guard<std::mutex> plk(pool_mu);  // the settle of afr_depsync.cpp
            std::unique_lock<std::shared_mutex> lk(g_mu);
            mems.erase(mem);
        }
    }
    const long long waited = std::chrono::duration_cast<std::chrono::milliseconds>(clk::now() - t0).count();
    present.join();
    if (path_out) *path_out = path;
    if (erased) *erased = !mems.count(mem);
    return waited;
}
}  // namespace

TEST_CASE("review5 F3: 9dde745's free of buffer-only memory waits for the present's transfer (negative control)") {
    const long long w = free_while_present(false, false, std::chrono::milliseconds(300), nullptr, nullptr);
    CHECK(w >= 250);
}

TEST_CASE("review5 F3: a free of memory with no tracked image bound does not wait for the present") {
    FreePath p{};
    bool erased = false;
    const long long w = free_while_present(true, false, std::chrono::milliseconds(300), &p, &erased);
    CHECK(w < 150);
    CHECK(p == FreePath::Forgotten);
    CHECK(erased);  // the binding record is forgotten all the same
}

TEST_CASE("review5 F3: a free of memory a tracked image is bound to still settles under pool_mu") {
    FreePath p{};
    bool erased = false;
    const long long w = free_while_present(true, true, std::chrono::milliseconds(300), &p, &erased);
    CHECK(w >= 250);
    CHECK(p == FreePath::Images);
    CHECK(erased);
}

TEST_CASE("review5 F3: unknown memory is untouched") {
    std::shared_mutex mu;
    std::unordered_map<const void*, Rec> mems;
    int k = 0;
    CHECK(free_memory_precheck(mu, mems, static_cast<const void*>(&k)) == FreePath::Untracked);
    mems[&k] = Rec{};
    int other = 0;
    CHECK(free_memory_precheck(mu, mems, static_cast<const void*>(&other)) == FreePath::Untracked);
    CHECK(mems.size() == 1);
}

TEST_CASE("review5 F7: DRM-format-modifier and external-memory images refuse the hold, before aliasing") {
    CHECK(touch::external_for_hold(1000158000u, false));  // VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT
    CHECK(touch::external_for_hold(0u, true));            // optimal tiling on external memory
    CHECK(touch::external_for_hold(1u, true));
    CHECK_FALSE(touch::external_for_hold(0u, false));
    CHECK_FALSE(touch::external_for_hold(1u, false));     // plain LINEAR: ruling 70's own arm
    touch::ImgBind ib[2] = {{false, true, false, false}, {false, true, false, true}};
    CHECK(touch::hold_refused(ib, 2) == touch::NoHold::External);
    ib[0].aliased = true;
    CHECK(touch::hold_refused(ib, 2) == touch::NoHold::External);
    ib[1].external = false;
    CHECK(touch::hold_refused(ib, 2) == touch::NoHold::Aliased);
    ib[0].bound = false;
    ib[1].external = true;
    CHECK(touch::hold_refused(ib, 2) == touch::NoHold::Unbound);  // unbound still names itself first
    CHECK(std::string(touch::to_string(touch::NoHold::External)) == "external");
}
