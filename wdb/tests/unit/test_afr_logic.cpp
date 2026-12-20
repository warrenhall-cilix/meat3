// AFR pure logic (src/layer/mirror/afr_logic.h): ownership pattern, execution policy, per-command-buffer routing.
#include <doctest/doctest.h>

#include "layer/mirror/afr_logic.h"

using namespace wdb::mirror::afr;

TEST_CASE("afr: the ownership pattern") {
    const Pattern def;
    CHECK(to_string(def) == "ab");
    CHECK(pattern_owner(def, 0) == 0);
    CHECK(pattern_owner(def, 1) == 1);
    CHECK(pattern_owner(def, 2) == 0);

    auto aab = parse_pattern("aAb");
    REQUIRE(aab);
    CHECK(to_string(*aab) == "aab");
    for (uint64_t f = 0; f < 9; ++f) CHECK(pattern_owner(*aab, f) == (f % 3 == 2 ? 1 : 0));

    auto all_b = parse_pattern("b");
    REQUIRE(all_b);
    CHECK(pattern_owner(*all_b, 12345) == 1);

    CHECK(!parse_pattern(""));
    CHECK(!parse_pattern("abc"));
    CHECK(!parse_pattern(std::string(33, 'a')));
    CHECK(parse_pattern(std::string(32, 'b')));
}

TEST_CASE("afr: exec and handover names") {
    CHECK(parse_exec("owner") == Exec::Owner);
    CHECK(parse_exec("both") == Exec::Both);
    CHECK(!parse_exec("mirror"));
    CHECK(parse_handover("host") == Handover::Host);
    CHECK(!parse_handover("dmabuf"));
    for (uint8_t r = 0; r < static_cast<uint8_t>(OffReason::kCount); ++r) CHECK(std::string(to_string(static_cast<OffReason>(r))) != "?");
}

TEST_CASE("afr: the route of a submit") {
    CHECK(route_for(false, Exec::Owner, true, 1) == Route::Mirror);   // AFR off
    CHECK(route_for(true, Exec::Both, true, 1) == Route::Mirror);     // both devices execute everything
    CHECK(route_for(true, Exec::Owner, false, 1) == Route::Mirror);   // no swapchain: no frames
    CHECK(route_for(true, Exec::Owner, true, 0) == Route::OwnerA);
    CHECK(route_for(true, Exec::Owner, true, 1) == Route::OwnerB);
}

TEST_CASE("afr: which device executes a command buffer") {
    // Mirror: A always, B when it can.
    CHECK(cb_runs_on(Route::Mirror, 0, kCbRender, false));
    CHECK(!cb_runs_on(Route::Mirror, 1, kCbRender, false));
    CHECK(cb_runs_on(Route::Mirror, 1, kCbRender | kCbBIncomplete, true));

    for (Route r : {Route::OwnerA, Route::OwnerB}) {
        // No render work (uploads, copies, barriers): both devices, whoever owns the frame.
        CHECK(cb_runs_on(r, 0, 0, true));
        CHECK(cb_runs_on(r, 1, 0, true));
        CHECK(!cb_runs_on(r, 1, 0, false));
        // Render work that must be on both (queries, readbacks).
        CHECK(cb_runs_on(r, 0, kCbRender | kCbBoth, true));
        CHECK(cb_runs_on(r, 1, kCbRender | kCbBoth, true));
    }

    // Render work: exactly one device.
    CHECK(cb_runs_on(Route::OwnerA, 0, kCbRender, true));
    CHECK(!cb_runs_on(Route::OwnerA, 1, kCbRender, true));
    CHECK(!cb_runs_on(Route::OwnerB, 0, kCbRender, true));
    CHECK(cb_runs_on(Route::OwnerB, 1, kCbRender, true));

    // B owns the frame but cannot run this command buffer: A renders it.
    CHECK(cb_runs_on(Route::OwnerB, 0, kCbRender, false));
    CHECK(!cb_runs_on(Route::OwnerB, 1, kCbRender, false));
    CHECK(cb_runs_on(Route::OwnerB, 0, kCbRender | kCbBIncomplete, true));
    CHECK(!cb_runs_on(Route::OwnerB, 1, kCbRender | kCbBIncomplete, true));
}

TEST_CASE("afr: whether AFR can start on a device") {
    CHECK(initial_off_reason(true, false, true, true) == OffReason::None);
    CHECK(initial_off_reason(false, false, false, false) == OffReason::NoB);
    CHECK(initial_off_reason(true, true, true, false) == OffReason::Hetero);  // a hetero B is also record_only
    CHECK(initial_off_reason(true, false, false, true) == OffReason::BDegraded);
    CHECK(initial_off_reason(true, false, true, false) == OffReason::RecordOnly);
}

TEST_CASE("afr: the incomplete B-frame run") {
    uint32_t run = 0;
    for (uint32_t i = 1; i < kIncompleteFramesLimit; ++i) CHECK((run = next_incomplete_frames(run, true)) == i);
    CHECK(next_incomplete_frames(run, false) == 0);  // a clean B-owned frame ends the run
    CHECK(next_incomplete_frames(run, true) == kIncompleteFramesLimit);
}

TEST_CASE("afr: a command buffer that splits a B-owned frame") {
    // B renders it faithfully, or it is no render work, or the frame is not B's: no split.
    CHECK(!frame_split(Route::OwnerB, kCbRender, true));
    CHECK(!frame_split(Route::OwnerB, kCbRender | kCbBoth, true));
    CHECK(!frame_split(Route::OwnerB, 0, false));
    CHECK(!frame_split(Route::OwnerB, kCbBIncomplete, true));
    CHECK(!frame_split(Route::OwnerA, kCbRender | kCbBIncomplete, true));
    CHECK(!frame_split(Route::Mirror, kCbRender | kCbBIncomplete, false));
    // B cannot run it, or its recording on B is partial (also when it must run on both): part of the frame is A's only.
    CHECK(frame_split(Route::OwnerB, kCbRender, false));
    CHECK(frame_split(Route::OwnerB, kCbRender | kCbBIncomplete, true));
    CHECK(frame_split(Route::OwnerB, kCbRender | kCbBoth | kCbBIncomplete, true));
    CHECK(frame_split(Route::OwnerB, kCbRender | kCbBoth, false));
    CHECK(kIncompleteFramesLimit == 1);  // the first split frame ends AFR (A11: one bad frame, never a run of them)
}

// ---- Stage 2b P3: the xfer variant -----------------------------------------------------------------------
TEST_CASE("afr xfer: state names and the begin / end tables") {
    CHECK(std::string(xstate_name(kXOff)) == "off");
    CHECK(std::string(xstate_name(kXIdle)) == "idle");
    CHECK(std::string(xstate_name(kXRec)) == "rec");
    CHECK(std::string(xstate_name(kXReady)) == "ready");
    CHECK(std::string(xstate_name(kXBad)) == "bad");
    CHECK(std::string(xstate_name(kXPartial)) == "partial");
    CHECK(std::string(xstate_name(77)) == "?");
    CHECK(std::string(to_string(Variant::None)) == "none");
    CHECK(std::string(to_string(Variant::Full)) == "full");
    CHECK(std::string(to_string(Variant::Xfer)) == "xfer");
    CHECK(std::string(to_string(OffReason::XferLost)) == "xfer_lost");

    CHECK(xstate_at_begin(false, true) == kXOff);
    CHECK(xstate_at_begin(false, false) == kXOff);
    CHECK(xstate_at_begin(true, true) == kXIdle);
    CHECK(xstate_at_begin(true, false) == kXBad);  // the device's full recording was not begun (B out of use, inheritance missing)

    for (bool dropped : {false, true}) {
        CHECK(xstate_at_end(kXRec, true, dropped) == (dropped ? kXPartial : kXReady));
        CHECK(xstate_at_end(kXRec, false, dropped) == kXBad);
        for (uint8_t s : {kXOff, kXIdle, kXBad}) CHECK(xstate_at_end(s, true, dropped) == s);  // never begun: unchanged
    }
    CHECK(xstate_submittable(kXReady));
    CHECK(xstate_submittable(kXPartial));
    for (uint8_t s : {kXOff, kXIdle, kXRec, kXBad}) CHECK(!xstate_submittable(s));
}

TEST_CASE("afr xfer: cb_variant over every input") {
    const Route routes[] = {Route::Mirror, Route::OwnerA, Route::OwnerB};
    const uint8_t states[] = {kXOff, kXIdle, kXRec, kXReady, kXBad, kXPartial};
    for (Route r : routes)
        for (uint8_t f = 0; f < 16; ++f)
            for (bool b_ok : {false, true})
                for (bool b_exec : {false, true})
                    for (uint8_t xa : states)
                        for (uint8_t xb : states) {
                            CAPTURE(static_cast<int>(r));
                            CAPTURE(static_cast<int>(f));
                            CAPTURE(b_ok);
                            CAPTURE(b_exec);
                            CAPTURE(static_cast<int>(xa));
                            CAPTURE(static_cast<int>(xb));
                            const Variant va = cb_variant(r, 0, f, b_ok, true, xa);
                            const Variant vb = cb_variant(r, 1, f, b_ok, b_exec, xb);
                            const bool frame_work = (f & kCbRender) && !(f & kCbBoth);
                            // (i) Mirror is Stage 2a: Full exactly when cb_runs_on, never Xfer.
                            if (r == Route::Mirror) {
                                CHECK((va == Variant::Full) == cb_runs_on(r, 0, f, b_ok));
                                CHECK((vb == Variant::Full) == cb_runs_on(r, 1, f, b_ok));
                                CHECK(va != Variant::Xfer);
                                CHECK(vb != Variant::Xfer);
                                continue;
                            }
                            // Full whenever cb_runs_on says so (the 2a routing is a subset of the new one).
                            if (cb_runs_on(r, 0, f, b_ok)) CHECK(va == Variant::Full);
                            if (cb_runs_on(r, 1, f, b_ok)) CHECK(vb == Variant::Full);
                            // (iii) Xfer only from a submittable state, only when the device does not run it in full, only if it executes.
                            if (va == Variant::Xfer) CHECK((xstate_submittable(xa) && !cb_runs_on(r, 0, f, b_ok)));
                            if (vb == Variant::Xfer) CHECK((xstate_submittable(xb) && !cb_runs_on(r, 1, f, b_ok) && b_exec));
                            // (v) work that is not frame work is never Xfer, and is what 2a did.
                            if (!frame_work) {
                                CHECK(va != Variant::Xfer);
                                CHECK(vb != Variant::Xfer);
                                CHECK((va == Variant::Full) == cb_runs_on(r, 0, f, b_ok));
                                CHECK((vb == Variant::Full) == cb_runs_on(r, 1, f, b_ok));
                                continue;
                            }
                            // (iv) off and idle reproduce 2a.
                            if (xa == kXOff || xa == kXIdle || xa == kXRec) CHECK((va == Variant::Full) == cb_runs_on(r, 0, f, b_ok));
                            if (xb == kXOff || xb == kXIdle || xb == kXRec) CHECK((vb == Variant::Full) == cb_runs_on(r, 1, f, b_ok));
                            if (xa == kXOff || xa == kXIdle) CHECK(va != Variant::Xfer);
                            if (xb == kXOff || xb == kXIdle) CHECK(vb != Variant::Xfer);
                            // (ii) frame work with both devices executing: at least one renders it; two only when a variant is bad.
                            if (b_exec) {
                                const int full = (va == Variant::Full) + (vb == Variant::Full);
                                CHECK(full >= 1);
                                if (full == 2) CHECK((xa == kXBad || xb == kXBad));
                            }
                            // A bad variant on A always falls back to A's full recording.
                            if (xa == kXBad) CHECK(va == Variant::Full);
                            // xfer_lost is exactly "needed a variant, got nothing, because it was bad".
                            CHECK(xfer_lost(r, 1, f, b_ok, b_exec, xb) == (b_exec && xb == kXBad && vb == Variant::None));
                            CHECK(!xfer_lost(r, 0, f, b_ok, true, xa));
                        }
}

TEST_CASE("afr xfer: the route table (spec 6.2)") {
    const uint8_t fw = kCbRender;
    // owner A, B can run it: A full, B its variant (bad: full; bad and B incomplete: nothing, lost)
    CHECK(cb_variant(Route::OwnerA, 0, fw, true, true, kXReady) == Variant::Full);
    CHECK(cb_variant(Route::OwnerA, 1, fw, true, true, kXReady) == Variant::Xfer);
    CHECK(cb_variant(Route::OwnerA, 1, fw, true, true, kXPartial) == Variant::Xfer);
    CHECK(cb_variant(Route::OwnerA, 1, fw, true, true, kXBad) == Variant::Full);
    CHECK(cb_variant(Route::OwnerA, 1, fw | kCbBIncomplete, true, true, kXBad) == Variant::None);
    CHECK(xfer_lost(Route::OwnerA, 1, fw | kCbBIncomplete, true, true, kXBad));
    CHECK(cb_variant(Route::OwnerA, 1, fw, true, true, kXIdle) == Variant::None);
    CHECK(cb_variant(Route::OwnerA, 1, fw, true, true, kXOff) == Variant::None);
    // a B drop that leaves the variant partial is still replayed (critique 1)
    CHECK(cb_variant(Route::OwnerA, 1, fw | kCbBIncomplete, true, true, kXPartial) == Variant::Xfer);
    // owner B: B full, A its variant (bad: A renders too)
    CHECK(cb_variant(Route::OwnerB, 1, fw, true, true, kXReady) == Variant::Full);
    CHECK(cb_variant(Route::OwnerB, 0, fw, true, true, kXReady) == Variant::Xfer);
    CHECK(cb_variant(Route::OwnerB, 0, fw, true, true, kXBad) == Variant::Full);
    CHECK(cb_variant(Route::OwnerB, 0, fw, true, true, kXIdle) == Variant::None);
    // owner B, B cannot run it: A full (2a), B its variant
    CHECK(cb_variant(Route::OwnerB, 0, fw, false, true, kXReady) == Variant::Full);
    CHECK(cb_variant(Route::OwnerB, 1, fw, false, true, kXReady) == Variant::Xfer);
    CHECK(cb_variant(Route::OwnerB, 1, fw | kCbBIncomplete, true, true, kXReady) == Variant::Xfer);
    // kCbBoth or no render work: both in full (2a)
    CHECK(cb_variant(Route::OwnerA, 1, fw | kCbBoth, true, true, kXReady) == Variant::Full);
    CHECK(cb_variant(Route::OwnerA, 1, kCbXfer, true, true, kXReady) == Variant::Full);
    CHECK(cb_variant(Route::OwnerA, 1, kCbXfer, false, true, kXReady) == Variant::None);
    // a submit without a B half: B executes nothing
    CHECK(cb_variant(Route::OwnerA, 1, fw, false, false, kXReady) == Variant::None);
    // kCbXfer never changes the 2a routing
    for (Route r : {Route::Mirror, Route::OwnerA, Route::OwnerB})
        for (uint8_t f = 0; f < 8; ++f)
            for (uint32_t d = 0; d < 2; ++d)
                for (bool b_ok : {false, true}) CHECK(cb_runs_on(r, d, f, b_ok) == cb_runs_on(r, d, static_cast<uint8_t>(f | kCbXfer), b_ok));
}

TEST_CASE("afr xfer: route_cb keeps the Stage 2a counters independent of the variant (critique 6)") {
    // A's own variant bad under OwnerB: A renders too (cbs_xfer_full), never a B-incomplete frame.
    CbRoute a = route_cb(Route::OwnerB, 0, kCbRender, true, true, kXBad);
    CHECK(a.v == Variant::Full);
    CHECK(a.xfer_full);
    CHECK(!a.split);
    CHECK(!a.both);
    CHECK(!a.xfer_lost);
    // B incomplete under OwnerB: the 2a split, whatever B's variant is
    for (uint8_t xs : {kXOff, kXIdle, kXReady, kXBad, kXPartial}) {
        CHECK(route_cb(Route::OwnerB, 0, kCbRender | kCbBIncomplete, true, true, xs).split);
        CHECK(route_cb(Route::OwnerB, 0, kCbRender | kCbBoth, true, true, xs).both);
    }
    // the lost case
    CbRoute b = route_cb(Route::OwnerA, 1, kCbRender | kCbBIncomplete, true, true, kXBad);
    CHECK(b.v == Variant::None);
    CHECK(b.xfer_lost);
    CHECK(!b.xfer_full);
    // Mirror counts nothing
    CbRoute m = route_cb(Route::Mirror, 0, kCbRender | kCbBoth, true, true, kXBad);
    CHECK(m.v == Variant::Full);
    CHECK((!m.both && !m.split && !m.xfer_full && !m.xfer_lost));
}
