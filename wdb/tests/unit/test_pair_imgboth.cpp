// WDB_PAIR_IMG_BOTH (SN2-IMAGE-STATE-PLAN.md P2): the pure part of the wiring, img_flag (pair_logic.h). The hooks set kPcImgW on every
// pipeline bind, render scope and clear of attachments; a recording that wrote a swapchain image (swap_w) gives it up at vkEndCommandBuffer.
// The placement rule itself is P1's (test_pair_logic.cpp "pair: WDB_PAIR_IMG_BOTH placement").
#include <doctest/doctest.h>

#include "layer/pair/pair_logic.h"

using namespace wdb::pair;

namespace {
PlaceIn frame_cb(uint32_t flags, bool img_both) {
    PlaceIn in;
    in.phase = Phase::Frame;
    in.owner = kCardA;
    in.known = true;
    in.flags = flags;
    in.img_both = img_both;
    return in;
}
}  // namespace

TEST_CASE("pair: img_flag clears kPcImgW only for a swapchain-writing recording under the knob") {
    const uint32_t f = kPcRender | kPcImgW | kPcTs;
    CHECK(img_flag(true, false, f) == f);                 // knob on, no swapchain write: kept
    CHECK(img_flag(true, true, f) == (f & ~kPcImgW));     // knob on, swapchain write: only kPcImgW goes
    CHECK(img_flag(false, true, f) == f);                 // knob off: nothing is touched
    CHECK(img_flag(false, false, f) == f);
    CHECK(img_flag(true, true, 0u) == 0u);                // nothing to clear
    CHECK(img_flag(true, true, kPcBufwBind | kPcImgW) == kPcBufwBind);  // other bits stay
}

TEST_CASE("pair: img_flag then place_cb: a timestamped image-only list is Both, one that writes a swapchain image keeps today's placement") {
    const uint32_t img_ts = kPcRender | kPcImgW | kPcTs;
    const Place both = place_cb(frame_cb(img_flag(true, false, img_ts), true));
    CHECK(both.run == Run::Both);
    CHECK(both.ts_both);
    CHECK(both.img_moved);

    const Place swap = place_cb(frame_cb(img_flag(true, true, img_ts), true));
    const Place today = place_cb(frame_cb(img_ts, false));
    CHECK(swap.run == today.run);
    CHECK(swap.card == today.card);
    CHECK(swap.twin == today.twin);
    CHECK(swap.run == Run::Owner);
    CHECK_FALSE(swap.img_moved);

    // knob off: the flag is never set by the hooks; if it were, it would not be read
    const Place off = place_cb(frame_cb(img_flag(false, false, img_ts), false));
    CHECK(off.run == Run::Owner);
    CHECK_FALSE(off.img_moved);
}

// ---- C4 (SN2-FASTER-AFR.md): WDB_PAIR_SPLIT=1 under WDB_PAIR_IMG_BOTH=all -------------------------------------------------------------
TEST_CASE("pair: img_both + split: a graphics pipeline is BOTH, a demoted one OWNER, a demoted buffer writer BOTH") {
    constexpr uint32_t kO = VK_PAIR_CLASS_OWNER_WDB, kB = VK_PAIR_CLASS_BOTH_WDB;
    CHECK(split_pipe_class(false, false, true, false) == kB);   // an image pipeline, not demoted: carried state, BOTH
    CHECK(split_pipe_class(false, false, true, true) == kO);    // demoted, writes no buffer: OWNER
    CHECK(split_pipe_class(true, false, true, true) == kB);     // demoted but may write a buffer: BOTH
    CHECK(split_pipe_class(true, false, true, false) == kB);
    // knob off: today's rule, the demotion bit is not read
    CHECK(split_pipe_class(false, false) == kO);
    CHECK(split_pipe_class(false, false, false, true) == kO);
    CHECK(split_pipe_class(true, false, false, true) == kB);
    // the negative control inverts every class
    CHECK(split_pipe_class(false, true, true, true) == kB);
    CHECK(split_pipe_class(false, true, true, false) == kO);
}

TEST_CASE("pair: img_both + split: ClearAttachments is BOTH, nothing else of split_npc moves") {
    CHECK(split_npc(CKind::ClearAtt, false, false) == CCls::Owner);
    CHECK(split_npc(CKind::ClearAtt, false, false, false, false, true) == CCls::Both);
    for (CKind k : {CKind::XferBuf, CKind::XferImg, CKind::I2B, CKind::Marker, CKind::Ts, CKind::Query, CKind::QueryCopy, CKind::AccelBuild})
        for (bool dst_hv : {false, true})
            for (bool twin : {false, true}) CHECK(split_npc(k, dst_hv, twin, false, false, true) == split_npc(k, dst_hv, twin, false, false, false));
}

TEST_CASE("pair: img_both + split: a list with an event stays Event; a swapchain writer is never split") {
    SplitIn s;
    s.run = Run::Both;
    s.info = true;
    s.drv_split = true;
    s.flags = kPcRender | kPcImgW;
    CHECK(split_decide(s) == SplitWhy::Split);
    SplitIn ev = s;
    ev.flags |= kPcEvent;
    CHECK(split_decide(ev) == SplitWhy::Event);
    SplitIn sw = s;
    sw.swap_w = true;
    CHECK(split_decide(sw) != SplitWhy::Split);
    sw.flags |= kPcBufwBind;
    CHECK(split_decide(sw) != SplitWhy::Split);
}

TEST_CASE("pair: a swap_w recording never keeps kPcImgW, whatever its pipelines were") {
    const uint32_t f = kPcRender | kPcImgW;
    for (int mask = 0; mask < 8; ++mask) {
        ImgDem r;
        if (mask & 1) r.bind(true, true);    // a demoted bind
        if (mask & 2) r.bind(false, true);   // a plain bind
        if (mask & 4) r.clear_att();         // a bare image write
        CHECK((img_end(true, f, r) & kPcImgW) == 0);
    }
}

TEST_CASE("pair: ghost (DRY=3) and DRY=2 place identically with split on; only ghost's both-card batches keep the owner") {
    // place_cb and split_decide read nothing of ghost: the same recording is placed the same way. Routing differs only here.
    PlaceIn in = frame_cb(kPcRender | kPcImgW, true);
    in.known = true;
    const Place a = place_cb(in), b = place_cb(in);
    CHECK(a.run == b.run);
    CHECK(a.card == b.card);
    CHECK(a.twin == b.twin);
    // split_owner_ok(split_on, dry, ghost, app, planned_both, tag)
    CHECK(split_owner_ok(true, false, false, true, true, kCardBoth));    // a real run
    CHECK_FALSE(split_owner_ok(true, true, false, true, true, kCardA));  // DRY=1/2: a one-card batch runs everything
    CHECK(split_owner_ok(true, true, true, true, true, kCardA));         // ghost: the both-card batch (sent tagged A) keeps the owner
    CHECK_FALSE(split_owner_ok(true, true, true, true, false, kCardA));  // ghost: a card-A or kept card-B batch does not
    CHECK_FALSE(split_owner_ok(true, true, true, false, true, kCardA));  // not an application batch
    CHECK_FALSE(split_owner_ok(false, true, true, true, true, kCardA));  // split off
    CHECK_FALSE(split_owner_ok(true, false, false, true, false, kCardA));
}

// ---- WDB_PAIR_IMG_PROMOTE: only a promoted pipeline's bind sets kPcImgW; the split classes are the reverse of IMG_OWNER's ------------------
TEST_CASE("pair: img_promote + split: BOTH only for a buffer writer or a promoted pipeline") {
    constexpr uint32_t kO = VK_PAIR_CLASS_OWNER_WDB, kB = VK_PAIR_CLASS_BOTH_WDB;
    CHECK(split_pipe_class(false, false, true, false, true) == kO);  // an unpromoted image pipeline: OWNER (today's placement)
    CHECK(split_pipe_class(false, false, true, true, true) == kB);   // promoted: BOTH
    CHECK(split_pipe_class(true, false, true, false, true) == kB);   // a buffer writer: BOTH
    CHECK(split_pipe_class(true, false, true, true, true) == kB);
    CHECK(split_pipe_class(false, true, true, true, true) == kO);    // the negative control inverts
    // ClearAttachments stays OWNER (split_npc is handed img_both only for =all)
    CHECK(split_npc(CKind::ClearAtt, false, false, false, false, false) == CCls::Owner);
}

TEST_CASE("pair: img_promote: a promoted list goes Both, an unpromoted one keeps today's placement; swapchain and events as before") {
    // the hooks set kPcImgW only for a promoted bind: an unpromoted list never carries it
    const uint32_t promoted = kPcRender | kPcImgW, plain = kPcRender;
    const Place p = place_cb(frame_cb(promoted, true));
    const Place q = place_cb(frame_cb(plain, true));
    const Place today = place_cb(frame_cb(plain, false));
    CHECK(p.run == Run::Both);
    CHECK(p.img_moved);
    CHECK(q.run == today.run);
    CHECK(q.card == today.card);
    CHECK_FALSE(q.img_moved);
    // a swapchain writer gives kPcImgW up, an event list stays on the owner
    CHECK(place_cb(frame_cb(img_flag(true, true, promoted), true)).run == Run::Owner);
    CHECK(place_cb(frame_cb(promoted | kPcEvent, true)).run == Run::Owner);
}
