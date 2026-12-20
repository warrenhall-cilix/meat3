// WDB_VSYNC (ruling 55): the pure decision (src/layer/mirror/vsync_logic.h).
#include <doctest/doctest.h>

#include <string>

#include "layer/mirror/vsync_logic.h"

using namespace wdb::mirror::vsync;

namespace {
const VkPresentModeKHR kAll[] = {VK_PRESENT_MODE_IMMEDIATE_KHR, VK_PRESENT_MODE_MAILBOX_KHR, VK_PRESENT_MODE_FIFO_KHR, VK_PRESENT_MODE_FIFO_RELAXED_KHR};
const VkPresentModeKHR kNoImmediate[] = {VK_PRESENT_MODE_MAILBOX_KHR, VK_PRESENT_MODE_FIFO_KHR};
const VkPresentModeKHR kFifoOnly[] = {VK_PRESENT_MODE_FIFO_KHR};
}  // namespace

TEST_CASE("vsync knob: values, default and malformed") {
    bool ok = false;
    CHECK(parse_knob("", &ok) == Knob::App);
    CHECK(ok);
    CHECK(parse_knob("app", &ok) == Knob::App);
    CHECK(parse_knob("OFF", &ok) == Knob::Off);
    CHECK(ok);
    CHECK(parse_knob("on", &ok) == Knob::On);
    CHECK(parse_knob("yes", &ok) == Knob::App);  // malformed: app, the caller warns
    CHECK_FALSE(ok);
    CHECK(std::string(to_string(Knob::Off)) == "off");
}

TEST_CASE("vsync decision: app changes nothing whatever the surface offers") {
    for (VkPresentModeKHR req : {VK_PRESENT_MODE_FIFO_KHR, VK_PRESENT_MODE_IMMEDIATE_KHR, VK_PRESENT_MODE_MAILBOX_KHR}) {
        const Decision d = decide(Knob::App, req, kAll, 4);
        CHECK(d.used == req);
        CHECK(d.reason == Reason::App);
        CHECK_FALSE(d.warn);
        CHECK(decide(Knob::App, req, nullptr, 0).used == req);
    }
}

TEST_CASE("vsync decision: off asks for IMMEDIATE, then MAILBOX, else keeps the application's mode with a WARN") {
    Decision d = decide(Knob::Off, VK_PRESENT_MODE_FIFO_KHR, kAll, 4);
    CHECK(d.used == VK_PRESENT_MODE_IMMEDIATE_KHR);
    CHECK(d.reason == Reason::Forced);
    CHECK_FALSE(d.warn);
    d = decide(Knob::Off, VK_PRESENT_MODE_FIFO_KHR, kNoImmediate, 2);
    CHECK(d.used == VK_PRESENT_MODE_MAILBOX_KHR);
    CHECK(d.reason == Reason::FallbackMailbox);
    CHECK(std::string(to_string(d.reason)) == "unsupported_fallback_mailbox");
    d = decide(Knob::Off, VK_PRESENT_MODE_FIFO_KHR, kFifoOnly, 1);
    CHECK(d.used == VK_PRESENT_MODE_FIFO_KHR);
    CHECK(d.reason == Reason::KeptApp);
    CHECK(d.warn);
    d = decide(Knob::Off, VK_PRESENT_MODE_FIFO_RELAXED_KHR, nullptr, 0);  // the query failed
    CHECK(d.used == VK_PRESENT_MODE_FIFO_RELAXED_KHR);
    CHECK(std::string(to_string(d.reason)) == "unsupported_kept_app");
    d = decide(Knob::Off, VK_PRESENT_MODE_IMMEDIATE_KHR, kAll, 4);  // already immediate
    CHECK(d.used == VK_PRESENT_MODE_IMMEDIATE_KHR);
    CHECK(d.reason == Reason::Forced);
}

TEST_CASE("vsync decision: on asks for FIFO, which every surface offers") {
    for (VkPresentModeKHR req : {VK_PRESENT_MODE_IMMEDIATE_KHR, VK_PRESENT_MODE_MAILBOX_KHR, VK_PRESENT_MODE_FIFO_RELAXED_KHR, VK_PRESENT_MODE_FIFO_KHR}) {
        Decision d = decide(Knob::On, req, kAll, 4);
        CHECK(d.used == VK_PRESENT_MODE_FIFO_KHR);
        CHECK(d.reason == Reason::Forced);
        d = decide(Knob::On, req, nullptr, 0);
        CHECK(d.used == VK_PRESENT_MODE_FIFO_KHR);
    }
}

TEST_CASE("vsync decision: a shared presentable image mode is kept") {
    for (Knob k : {Knob::Off, Knob::On}) {
        const Decision d = decide(k, VK_PRESENT_MODE_SHARED_DEMAND_REFRESH_KHR, kAll, 4);
        CHECK(d.used == VK_PRESENT_MODE_SHARED_DEMAND_REFRESH_KHR);
        CHECK(d.reason == Reason::SharedKeptApp);
        CHECK(d.warn);
    }
}

TEST_CASE("vsync maintenance1: the mode list becomes exactly the mode used; per-present modes are all rewritten") {
    VkPresentModeKHR one[1] = {VK_PRESENT_MODE_MAILBOX_KHR};
    CHECK(rewrite_mode_list(VK_PRESENT_MODE_IMMEDIATE_KHR, one) == 1);
    CHECK(one[0] == VK_PRESENT_MODE_IMMEDIATE_KHR);
    const VkPresentModeKHR in[3] = {VK_PRESENT_MODE_FIFO_KHR, VK_PRESENT_MODE_IMMEDIATE_KHR, VK_PRESENT_MODE_FIFO_KHR};
    VkPresentModeKHR out[3] = {};
    CHECK(rewrite_present_modes(in, 3, VK_PRESENT_MODE_IMMEDIATE_KHR, out) == 2);
    for (VkPresentModeKHR m : out) CHECK(m == VK_PRESENT_MODE_IMMEDIATE_KHR);
    CHECK(in[0] == VK_PRESENT_MODE_FIFO_KHR);  // the input is never written
    CHECK(rewrite_present_modes(in, 0, VK_PRESENT_MODE_FIFO_KHR, out) == 0);
}

TEST_CASE("vsync maintenance1: scaling info must be supported for the mode used") {
    CHECK(scaling_valid(0, 0, 0, 0, 0, 0));  // nothing asked
    CHECK(scaling_valid(VK_PRESENT_SCALING_STRETCH_BIT_KHR | VK_PRESENT_SCALING_ONE_TO_ONE_BIT_KHR, VK_PRESENT_GRAVITY_MIN_BIT_KHR,
                        VK_PRESENT_GRAVITY_MIN_BIT_KHR, VK_PRESENT_SCALING_STRETCH_BIT_KHR, VK_PRESENT_GRAVITY_MIN_BIT_KHR, 0));
    CHECK_FALSE(scaling_valid(VK_PRESENT_SCALING_ONE_TO_ONE_BIT_KHR, 0, 0, VK_PRESENT_SCALING_STRETCH_BIT_KHR, 0, 0));
    CHECK_FALSE(scaling_valid(VK_PRESENT_SCALING_STRETCH_BIT_KHR, VK_PRESENT_GRAVITY_MIN_BIT_KHR, 0, VK_PRESENT_SCALING_STRETCH_BIT_KHR,
                              VK_PRESENT_GRAVITY_CENTERED_BIT_KHR, 0));
}

TEST_CASE("vsync mode names match AFR_SCREEN's") {
    CHECK(std::string(mode_name(VK_PRESENT_MODE_IMMEDIATE_KHR)) == "immediate");
    CHECK(std::string(mode_name(VK_PRESENT_MODE_FIFO_KHR)) == "fifo");
    CHECK(std::string(mode_name(VK_PRESENT_MODE_FIFO_RELAXED_KHR)) == "fifo_relaxed");
}
