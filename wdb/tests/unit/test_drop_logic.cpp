// Mirror mode: the presentation drops (mirror_drop_logic.h).
#include "doctest/doctest.h"

#include "layer/mirror/mirror_drop_logic.h"

using namespace wdb::mirror;

TEST_CASE("drops: a drop is a presentation drop only when nothing but presentation objects was missing") {
    CHECK(present_only_drop(true, false));
    CHECK_FALSE(present_only_drop(true, true));   // a swapchain view and another A-only object: unexpected
    CHECK_FALSE(present_only_drop(false, true));
    CHECK_FALSE(present_only_drop(false, false));  // missing for another reason (a command buffer not on B)
}

TEST_CASE("drops: a suppressed scope is the presentation's only when every open suppressed opener of its kind is") {
    CHECK(present_scope_drop(1, 1));
    CHECK(present_scope_drop(2, 2));
    CHECK_FALSE(present_scope_drop(2, 1));  // nested: one opener dropped for another reason
    CHECK_FALSE(present_scope_drop(1, 0));
    CHECK_FALSE(present_scope_drop(0, 0));
}

TEST_CASE("drops: drops_unexpected is drops_total without the presentation drops") {
    CHECK(drops_unexpected(1504, 904, 600) == 0);  // the gamelike mirror run: 4 views + 300 x (BeginRendering + 2 barriers) + 600 scope
    CHECK(drops_unexpected(1510, 904, 600) == 6);
    CHECK(drops_unexpected(0, 0, 0) == 0);
    CHECK(drops_unexpected(5, 4, 3) == 0);  // never below zero (totals read at different instants)
    // kit-f chaos ladder: after the chaos_shared_queue_wait degrade, 16 b_not_active drops per process are expected
    CHECK(drops_unexpected(16, 0, 0, 16) == 0);
    CHECK(drops_unexpected(1520, 904, 600, 16) == 0);
    CHECK(drops_unexpected(1523, 904, 600, 16) == 3);  // anything else still counts
    CHECK(drops_unexpected(10, 0, 0, 12) == 0);        // never below zero
}
