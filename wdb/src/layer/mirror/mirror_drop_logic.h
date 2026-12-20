// Mirror mode: which drops on B are the presentation drops (pure decisions, unit-tested in tests/unit/test_drop_logic.cpp).
// In mirror mode B has no swapchain: every command whose target or source is a presentation image (a swapchain image, a view
// of one, a framebuffer with one; Wrapped::reserved kResPresent) is dropped on B by design, and so is everything inside a
// render scope whose opener was dropped for that reason. MIRROR_STATS counts them apart (drop_present_image=,
// drop_present_scope=) and drops_unexpected= is the rest: the number a reader should look at (docs/MIRROR_LOG_FORMAT.md).
#pragma once

#include <cstdint>

namespace wdb::mirror {

// A command (or one array element) dropped on B for a missing input is a presentation drop when a presentation object was
// missing and nothing else was.
inline bool present_only_drop(bool missing_present, bool missing_other) { return missing_present && !missing_other; }

// Inside / closing a suppressed scope of one kind: `open` suppressed openers of that kind are not closed yet, `open_present` of
// them were dropped for a presentation object. Attributed to the presentation only when every open one is (nested scopes
// whose openers were dropped for different reasons count as unexpected: the conservative reading).
inline bool present_scope_drop(uint32_t open, uint32_t open_present) { return open_present > 0 && open_present >= open; }

// drops_unexpected = drops_total minus the presentation drops and minus the drops after B was degraded (b_not_active /
// b_out_of_use once g_b_degraded is set: expected, counted as drops_after_degrade); never below zero (the totals are read at
// different instants).
inline uint64_t drops_unexpected(uint64_t total, uint64_t present_image, uint64_t present_scope, uint64_t after_degrade = 0) {
    const uint64_t p = present_image + present_scope + after_degrade;
    return p >= total ? 0 : total - p;
}

}  // namespace wdb::mirror
