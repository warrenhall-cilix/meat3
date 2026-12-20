// DECISIONS ruling 56 (src/layer/mirror/afr_depsync_proof.h): the proof that an image's old contents are never used by a later
// frame. Every "may read" case, the three-frame minimum, break-then-promote, recreate-then-redo; and the tracker feeding it.
#include <doctest/doctest.h>

#include <algorithm>
#include <string>
#include <vector>

#include "layer/mirror/afr_depsync_logic.h"
#include "layer/mirror/afr_depsync_proof.h"
#include "layer/mirror/dep_track.h"

using namespace wdb::mirror::afr::dsync;
namespace pf = wdb::mirror::afr::dsync::proof;

namespace {
constexpr uint32_t kGeneral = 1, kShaderRead = 5, kTransferSrc = 6, kPresent = 1000001002, kDepthRo = 4;

// One frame shaped like vkd3d-proton's render target: it rests in COLOR_ATTACHMENT_OPTIMAL, a barrier COLOR -> COLOR, a clear
// over the full area (the image's first frame transitions it from UNDEFINED, the layout it is created in).
void rt_frame(pf::State& s, uint32_t f) {
    const uint32_t old = s.layout_known && s.layout == pf::kUndefined ? pf::kUndefined : pf::kColorAttachment;
    pf::on_barrier(s, f, old, pf::kColorAttachment, true, false);
    pf::on_discard(s, f, true, false, 10);
}
pf::Out at(const pf::State& s, uint32_t cur) { return pf::view(s, cur, 0); }
}  // namespace

TEST_CASE("proof: layouts no shader or copy reads from") {
    CHECK_FALSE(pf::readable_layout(pf::kUndefined));
    CHECK_FALSE(pf::readable_layout(pf::kColorAttachment));
    CHECK_FALSE(pf::readable_layout(pf::kDepthStencilAttachment));
    CHECK_FALSE(pf::readable_layout(pf::kTransferDst));
    CHECK_FALSE(pf::readable_layout(pf::kAttachmentOptimal));
    for (uint32_t l : {kGeneral, kShaderRead, kTransferSrc, kPresent, kDepthRo, 8u /*PREINITIALIZED*/, 1000117000u /*DEPTH_READ_ONLY_STENCIL_ATTACHMENT*/,
                       1000314000u /*READ_ONLY_OPTIMAL*/, 12345u})
        CHECK(pf::readable_layout(l));
}

TEST_CASE("proof: the three-frame minimum, then proved; the vkd3d-shaped render target") {
    pf::State s;
    pf::init(s, pf::kUndefined, 0);
    pf::on_barrier(s, 1, pf::kUndefined, pf::kColorAttachment, true, false);  // frame 0: creation's transition
    pf::on_discard(s, 1, true, false, 3);
    CHECK(at(s, 2).why == pf::Why::Pending);
    CHECK(at(s, 2).ok_frames == 1);
    rt_frame(s, 2);
    CHECK_FALSE(at(s, 3).proved);
    CHECK(at(s, 3).ok_frames == 2);
    rt_frame(s, 3);
    const pf::Out o = at(s, 4);
    CHECK(o.proved);
    CHECK(o.why == pf::Why::None);
    CHECK(o.ok_frames == 3);
    CHECK(std::string(pf::to_string(o.why)) == "proved");
    // The frame being built does not count until it is closed.
    rt_frame(s, 4);
    CHECK(at(s, 4).ok_frames == 3);
    CHECK(at(s, 5).ok_frames == 4);
}

TEST_CASE("proof: an image that rests in SHADER_READ_ONLY is never proved, even when each frame clears it (afr_gamelike's G-buffer)") {
    pf::State s;
    pf::init(s, pf::kUndefined, 0);
    pf::on_barrier(s, 1, pf::kUndefined, kShaderRead, true, false);  // setup: discarded, then left readable
    for (uint32_t f = 2; f < 6; ++f) {
        pf::on_barrier(s, f, kShaderRead, pf::kColorAttachment, true, false);
        pf::on_discard(s, f, true, false, 5);
        pf::on_barrier(s, f, pf::kColorAttachment, kShaderRead, true, false);
    }
    const pf::Out o = at(s, 6);
    CHECK_FALSE(o.proved);
    CHECK(o.broken);
    CHECK(o.why == pf::Why::ReadableLayout);
    CHECK(o.broken_frame == 2);
}

TEST_CASE("proof: a transition from UNDEFINED does not help when the image rested readable before it") {
    pf::State s;
    pf::init(s, pf::kUndefined, 0);
    for (uint32_t f = 1; f < 6; ++f) {
        pf::on_barrier(s, f, pf::kUndefined, pf::kColorAttachment, true, false);
        pf::on_discard(s, f, true, false, 5);
        pf::on_barrier(s, f, pf::kColorAttachment, kShaderRead, true, false);  // sampled later in the frame, left there
    }
    CHECK(at(s, 6).why == pf::Why::ReadableLayout);
    // ... and is proved when it goes back to an attachment layout after its last read.
    pf::State t;
    pf::init(t, pf::kUndefined, 0);
    for (uint32_t f = 1; f < 5; ++f) {
        pf::on_barrier(t, f, pf::kUndefined, pf::kColorAttachment, true, false);
        pf::on_discard(t, f, true, false, 5);
        pf::on_barrier(t, f, pf::kColorAttachment, kShaderRead, true, false);
        pf::on_read(t, f, 9);  // sampled after the overwrite: a read of this frame's contents
        pf::on_barrier(t, f, kShaderRead, pf::kColorAttachment, true, false);
    }
    CHECK(at(t, 5).proved);
}

TEST_CASE("proof: each may-read case of a frame's first use") {
    struct Case {
        const char* name;
        void (*frame)(pf::State&, uint32_t);
        pf::Why why;
    };
    const Case cases[] = {
        {"load LOAD", [](pf::State& s, uint32_t f) { pf::on_read(s, f, 1); }, pf::Why::Read},
        {"copy source", [](pf::State& s, uint32_t f) { pf::on_read(s, f, 1); pf::on_write(s, f, true, 1); }, pf::Why::Read},
        {"partial render area", [](pf::State& s, uint32_t f) { pf::on_discard(s, f, false, false, 1); }, pf::Why::PartialArea},
        {"partial copy destination", [](pf::State& s, uint32_t f) { pf::on_write(s, f, false, 1); }, pf::Why::PartialWrite},
        {"depth clear with the stencil loaded", [](pf::State& s, uint32_t f) { pf::on_discard(s, f, true, false, 4); pf::on_read(s, f, 4); }, pf::Why::SameCmdRead},
        {"partial transition from UNDEFINED", [](pf::State& s, uint32_t f) { pf::on_barrier(s, f, pf::kUndefined, pf::kColorAttachment, false, false); }, pf::Why::PartialRange},
        {"partial transition", [](pf::State& s, uint32_t f) { pf::on_barrier(s, f, pf::kColorAttachment, pf::kTransferDst, false, false); }, pf::Why::PartialRange},
        {"transition into a readable layout", [](pf::State& s, uint32_t f) { pf::on_barrier(s, f, pf::kColorAttachment, kShaderRead, true, false); pf::on_discard(s, f, true, false, 2); }, pf::Why::ReadableLayout},
        {"read-only depth layout", [](pf::State& s, uint32_t f) { pf::on_barrier(s, f, pf::kColorAttachment, kDepthRo, true, false); }, pf::Why::ReadableLayout},
        {"queue family transfer", [](pf::State& s, uint32_t f) { pf::on_barrier(s, f, pf::kColorAttachment, pf::kColorAttachment, true, true); pf::on_discard(s, f, true, false, 2); }, pf::Why::QueueFamily},
        {"a barrier naming another layout", [](pf::State& s, uint32_t f) { pf::on_barrier(s, f, pf::kTransferDst, pf::kColorAttachment, true, false); }, pf::Why::LayoutUnknown},
        {"a barrier whose layouts are not known", [](pf::State& s, uint32_t f) { pf::on_final_layout(s, f, 0, false); pf::on_discard(s, f, true, false, 2); }, pf::Why::LayoutUnknown},
    };
    for (const Case& c : cases) {
        CAPTURE(c.name);
        pf::State s;
        pf::init(s, pf::kUndefined, 0);
        rt_frame(s, 1);
        rt_frame(s, 2);
        rt_frame(s, 3);
        REQUIRE(at(s, 4).proved);
        c.frame(s, 4);
        const pf::Out o = at(s, 5);
        CHECK_FALSE(o.proved);
        CHECK(o.broken);
        CHECK(o.why == c.why);
        CHECK(o.broken_frame == 4);
        // Sticky: overwritten frames after it change nothing.
        rt_frame(s, 6);
        rt_frame(s, 7);
        rt_frame(s, 8);
        rt_frame(s, 9);
        CHECK(at(s, 10).broken);
        CHECK_FALSE(at(s, 10).proved);
    }
}

TEST_CASE("proof: what the layer cannot see is may-read") {
    pf::State s;
    pf::init(s, pf::kUndefined, 0);
    int q1, q2;
    pf::on_queue(s, 1, &q1);
    rt_frame(s, 1), rt_frame(s, 2), rt_frame(s, 3);
    pf::on_queue(s, 2, &q1), pf::on_queue(s, 3, &q1);
    CHECK(at(s, 4).proved);  // one queue throughout (a CONCURRENT image used so is provable)
    pf::on_queue(s, 4, &q2);  // used from a second queue
    CHECK(at(s, 5).why == pf::Why::QueueFamily);
    // A submit the recon could not follow (unobserved recording, dropped or unresolved events) since the image was created.
    pf::State u;
    pf::init(u, pf::kUndefined, 7);
    rt_frame(u, 1), rt_frame(u, 2), rt_frame(u, 3);
    CHECK(pf::view(u, 4, 7).proved);
    const pf::Out o = pf::view(u, 4, 8);
    CHECK(o.broken);
    CHECK(o.why == pf::Why::Unseen);
    // A frame with no event while the image rests in a readable layout (a descriptor may sample it).
    pf::State r;
    pf::init(r, pf::kUndefined, 0);
    pf::on_barrier(r, 1, pf::kUndefined, kGeneral, true, false);  // proved frame 0 ... left in GENERAL
    CHECK(at(r, 3).why == pf::Why::ReadableLayout);
    CHECK(at(r, 3).broken_frame == 2);
    // ... while an untouched frame in an attachment layout is neutral (not counted, not broken).
    pf::State n;
    pf::init(n, pf::kUndefined, 0);
    rt_frame(n, 1);
    rt_frame(n, 4);
    rt_frame(n, 6);
    CHECK(at(n, 7).proved);
    CHECK(at(n, 7).ok_frames == 3);
    // A legacy render pass whose final layout was not given leaves the layout unknown.
    pf::State l;
    pf::init(l, pf::kUndefined, 0);
    rt_frame(l, 1);
    pf::on_final_layout(l, 1, 0, false);
    rt_frame(l, 2);
    CHECK(at(l, 3).why == pf::Why::LayoutUnknown);
}

TEST_CASE("proof: frames must end in one layout") {
    pf::State s;
    pf::init(s, pf::kUndefined, 0);
    rt_frame(s, 1);
    pf::on_barrier(s, 1, pf::kColorAttachment, pf::kTransferDst, true, false);  // ends in TRANSFER_DST
    pf::on_barrier(s, 2, pf::kTransferDst, pf::kColorAttachment, true, false);
    pf::on_discard(s, 2, true, false, 3);  // ends in COLOR_ATTACHMENT
    CHECK(at(s, 3).why == pf::Why::LayoutVaries);
}

TEST_CASE("proof: full clears and copies as the first use; legacy render passes") {
    pf::State s;
    pf::init(s, pf::kUndefined, 0);
    pf::on_barrier(s, 1, pf::kUndefined, pf::kTransferDst, true, false);
    for (uint32_t f = 2; f < 5; ++f) pf::on_write(s, f, true, 1);  // a full clear / copy destination in TRANSFER_DST
    CHECK(at(s, 5).proved);
    // A legacy render pass: initialLayout UNDEFINED, finalLayout COLOR_ATTACHMENT, the rest layout checked all the same.
    pf::State l;
    pf::init(l, pf::kUndefined, 0);
    for (uint32_t f = 1; f < 4; ++f) {
        pf::on_discard(l, f, true, true, 1);
        pf::on_final_layout(l, f, pf::kColorAttachment, true);
    }
    CHECK(at(l, 4).proved);
    pf::State g;
    pf::init(g, pf::kUndefined, 0);
    for (uint32_t f = 1; f < 4; ++f) {
        pf::on_discard(g, f, true, true, 1);
        pf::on_final_layout(g, f, kShaderRead, true);  // finalLayout SHADER_READ_ONLY: sampled by the next frame, maybe
    }
    CHECK(at(g, 4).why == pf::Why::ReadableLayout);
}

TEST_CASE("proof: break-then-promote and recreate-then-redo (exact_choice)") {
    pf::State s;
    pf::init(s, pf::kUndefined, 0);
    rt_frame(s, 1), rt_frame(s, 2);
    // Pending inside the learning window: deferred; outside it: the conservative rule decides.
    CHECK(pf::exact_choice(at(s, 3), false, true) == pf::Choice::Defer);
    CHECK(pf::exact_choice(at(s, 3), false, false) == pf::Choice::Conservative);
    rt_frame(s, 3);
    CHECK(pf::exact_choice(at(s, 4), false, true) == pf::Choice::LeaveOut);
    for (uint32_t f = 4; f < 20; ++f) rt_frame(s, f);
    CHECK(pf::exact_choice(at(s, 20), true, false) == pf::Choice::LeaveOut);
    pf::on_read(s, 20, 1);  // frame 19 preserves it (load operation LOAD) once
    rt_frame(s, 21);
    const pf::Out o = at(s, 22);
    CHECK(o.broken);
    CHECK(o.broken_frame == 20);
    CHECK(pf::exact_choice(o, true, false) == pf::Choice::Promote);        // it had been left out: promoted for good
    CHECK(pf::exact_choice(o, false, false) == pf::Choice::Conservative);  // never left out: the conservative rule as before
    // Recreated (a new image): the proof starts again from nothing.
    pf::init(s, pf::kUndefined, 0);
    CHECK(at(s, 22).why == pf::Why::Pending);
    rt_frame(s, 22), rt_frame(s, 23), rt_frame(s, 24);
    CHECK(at(s, 25).proved);
}

TEST_CASE("proof: the rule knob") {
    RuleKnob k = RuleKnob::Auto;
    CHECK(parse_rule_knob("exact", &k));
    CHECK(k == RuleKnob::Exact);
    CHECK(rule_in_use(k) == Rule::Exact);
    CHECK(std::string(to_string(Rule::Exact)) == "exact");
    CHECK(std::string(to_string(RuleKnob::Exact)) == "exact");
    CHECK(rule_in_use(RuleKnob::Auto) == kAutoRule);
    CHECK(rule_in_use(RuleKnob::Conservative) == Rule::Conservative);
    CHECK_FALSE(parse_rule_knob("exactly", &k));
}

// ---- the tracker feeds the proof from its event stream --------------------------------------------------------------------
namespace {
using namespace wdb::mirror::dep;
uint64_t g_ns = 0;
uint64_t fake_now() { return g_ns += 1000; }
int g_img, g_view, g_rt, g_view_rt, g_cb;
void barrier(DepLog& l, const void* img, uint32_t old_l, uint32_t new_l, uint64_t src, uint64_t dst, uint32_t mips = 1) {
    l.push(DepEv{img, pack_range(0, mips, 0, 1, 1), pack_layouts(old_l, new_l), l.work, Ev::Barrier, 0, barrier_bits(src, dst, old_l == 0)});
}
void render(DepLog& l, const void* view, uint32_t w, uint32_t h, bool load) {
    l.push(DepEv{view, pack_area(0, 0, w, h), 0, l.work, load ? Ev::Read : Ev::Discard, kEvView, 0});
    ++l.work;
    l.push(DepEv{view, pack_area(0, 0, w, h), 0, l.work, Ev::Write, kEvView | kEvRender, 0});
    ++l.work;
}
}  // namespace

TEST_CASE("proof: the tracker, a vkd3d-shaped target with generic masks is proved, a sampled one is not") {
    Options o;
    o.level = 1;
    Tracker t(o, fake_now);
    ImageDesc d;
    d.w = 64, d.h = 32, d.usage = 0x10 | 0x4, d.bytes = 8192;
    t.add_image(&g_img, 1, d);
    t.add_view(&g_view, &g_img, pack_range(0, 1, 0, 1, 1));
    t.add_image(&g_rt, 2, d);
    t.add_view(&g_view_rt, &g_rt, pack_range(0, 1, 0, 1, 1));
    const uint64_t kMem = acc::kMemoryRead | acc::kMemoryWrite;
    for (int f = 0; f < 5; ++f) {
        DepLog l;
        l.begin(false, false);
        // g_img: rests in COLOR_ATTACHMENT, MEMORY_READ | MEMORY_WRITE masks (a declared read for the conservative rule), cleared.
        barrier(l, &g_img, f == 0 ? 0 : 2, 2, kMem, kMem);
        render(l, &g_view, 64, 32, false);
        // g_rt: rests in SHADER_READ_ONLY (sampled each frame), cleared at its first use.
        barrier(l, &g_rt, f == 0 ? 0 : kShaderRead, 2, kMem, kMem);
        render(l, &g_view_rt, 64, 32, false);
        barrier(l, &g_rt, 2, kShaderRead, kMem, kMem);
        {
            auto s = t.submit(1);
            s.cb(&l, 0);
        }
        FrameReport fr;
        t.present(1, &fr);
    }
    pf::Out a, b;
    REQUIRE(t.image_proof(&g_img, &a));
    REQUIRE(t.image_proof(&g_rt, &b));
    CHECK(a.proved);
    CHECK(a.ok_frames == 5);
    CHECK_FALSE(b.proved);
    CHECK(b.why == pf::Why::ReadableLayout);
    // The conservative rule selects g_img (the barrier's MEMORY_READ is a declared read before the clear).
    ResCounts c;
    uint64_t bytes = 0;
    REQUIRE(t.image_counts(&g_img, &c, &bytes));
    CHECK(cons_verdict(c).v == Cons::Select);
    CHECK(std::string(cons_verdict(c).first) == "read");
    // An unobserved recording breaks every proof from then on.
    {
        auto s = t.submit(1);
        s.cb(nullptr, 0);
    }
    FrameReport fr;
    t.present(1, &fr);
    REQUIRE(t.image_proof(&g_img, &a));
    CHECK(a.why == pf::Why::Unseen);
}

TEST_CASE("proof: the tracker, an image used from a second queue is may-read") {
    Options o;
    o.level = 1;
    Tracker t(o, fake_now);
    ImageDesc d;
    d.w = 16, d.h = 16, d.usage = 0x10, d.bytes = 1024;
    int img, view, qa, qb;
    t.add_image(&img, 9, d);
    t.add_view(&view, &img, pack_range(0, 1, 0, 1, 1));
    for (int f = 0; f < 5; ++f) {
        DepLog l;
        l.begin(false, false);
        barrier(l, &img, f == 0 ? 0 : 2, 2, 0, 0);
        render(l, &view, 16, 16, false);
        {
            auto s = t.submit(1, f == 4 ? &qb : &qa);
            s.cb(&l, 0);
        }
        FrameReport fr;
        t.present(1, &fr);
        pf::Out a;
        REQUIRE(t.image_proof(&img, &a));
        if (f == 3) CHECK(a.proved);
        if (f == 4) CHECK(a.why == pf::Why::QueueFamily);
    }
}

TEST_CASE("proof: the tracker, a multi-mip image only partly overwritten is may-read") {
    Options o;
    o.level = 1;
    Tracker t(o, fake_now);
    ImageDesc d;
    d.w = 64, d.h = 64, d.mips = 4, d.usage = 0x10, d.bytes = 4 * 64 * 64 * 2;
    t.add_image(&g_cb, 3, d);
    int view0;
    t.add_view(&view0, &g_cb, pack_range(0, 1, 0, 1, 1));  // mip 0 only
    for (int f = 0; f < 4; ++f) {
        DepLog l;
        l.begin(false, false);
        if (f == 0) barrier(l, &g_cb, 0, 2, 0, 0, 4);
        render(l, &view0, 64, 64, false);
        {
            auto s = t.submit(1);
            s.cb(&l, 0);
        }
        FrameReport fr;
        t.present(1, &fr);
    }
    pf::Out a;
    REQUIRE(t.image_proof(&g_cb, &a));
    CHECK_FALSE(a.proved);
    CHECK(a.why == pf::Why::PartialArea);
}

// ---- review of the joined code (findings F1-F9): loads that keep the old contents, partial layers / aspects / slices -----------
namespace {
// Runs `frames` frames of `body` (one recording each) through a fresh submit and present; returns the image's proof.
template <class Body>
pf::Out run_frames(Tracker& t, const void* image, int frames, Body body) {
    for (int f = 0; f < frames; ++f) {
        DepLog l;
        l.begin(false, false);
        body(l, f);
        {
            auto s = t.submit(1);
            s.cb(&l, 0);
        }
        FrameReport fr;
        t.present(1, &fr);
    }
    pf::Out o;
    REQUIRE(t.image_proof(image, &o));
    return o;
}
// A whole-image barrier (every layer and aspect) from UNDEFINED in the first frame, then old -> new.
void wbarrier(DepLog& l, const void* img, int f, uint32_t layout, uint32_t layers = 1, uint32_t aspect = 1) {
    const uint32_t old_l = f == 0 ? 0 : layout;
    l.push(DepEv{img, pack_range(0, 1, 0, layers, aspect), pack_layouts(old_l, layout), l.work, Ev::Barrier, 0, barrier_bits(0, 0, old_l == 0)});
}
// A first use through a view event with b = pack_att() (or 0), then the store.
void att_frame(DepLog& l, const void* img, const void* view, uint32_t w, uint32_t h, int f, Ev load, uint64_t info, bool bar = true) {
    if (bar) barrier(l, img, f == 0 ? 0 : 2, 2, 0, 0);
    l.push(DepEv{view, pack_area(0, 0, w, h), info, l.work, load, kEvView, 0});
    ++l.work;
    l.push(DepEv{view, pack_area(0, 0, w, h), info, l.work, Ev::Write, kEvView | kEvRender, 0});
    ++l.work;
}
}  // namespace

TEST_CASE("review F1/F4/F7: render pass attachment flags (load NONE, unused attachments, a separate stencil initial layout)") {
    CHECK(load_keeps(kLoadOpLoad));
    CHECK(load_keeps(kLoadOpNone));  // F1: NONE keeps the contents: may-read, not a discard
    CHECK_FALSE(load_keeps(1));      // CLEAR
    CHECK_FALSE(load_keeps(2));      // DONT_CARE
    RpAttDesc d;
    d.format = 37, d.load_op = kLoadOpNone, d.stencil_load_op = 2, d.store_op = 1000301000, d.stencil_store_op = 1, d.initial_layout = 2;
    CHECK((rp_att_flags(d) & kRpLoad) != 0);  // F1 (legacy): loadOp NONE
    d.load_op = 1;
    CHECK(rp_att_flags(d) == 0);  // CLEAR, storeOp NONE: a discard
    d.stencil_load_op = kLoadOpNone;
    CHECK(rp_att_flags(d) == 0);  // a colour format's stencil ops are ignored (NONE there is not a load)
    d.format = 129;               // D24_UNORM_S8_UINT
    CHECK((rp_att_flags(d) & kRpLoad) != 0);  // stencilLoadOp NONE keeps the stencil
    // F4: an attachment no subpass uses keeps its contents whatever its ops say; it is neither stored nor resolved.
    RpAttDesc u;
    u.load_op = 1, u.store_op = 0, u.initial_layout = 0, u.used = false;
    CHECK(rp_att_flags(u) == (kRpLoad | kRpUnused));
    // F7: initialLayout UNDEFINED (depth) with stencilInitialLayout STENCIL_ATTACHMENT_OPTIMAL and stencilLoadOp LOAD.
    RpAttDesc s;
    s.format = 130, s.load_op = 1, s.stencil_load_op = 0, s.store_op = 0, s.initial_layout = 0;
    CHECK((rp_att_flags(s) & kRpInitUndef) != 0);  // no separate stencil layout: both aspects start undefined
    s.stencil_layout_given = true, s.stencil_initial_layout = 1000241002;
    CHECK((rp_att_flags(s) & kRpInitUndef) == 0);
    CHECK((rp_att_flags(s) & kRpLoad) != 0);
    s.stencil_initial_layout = 0;
    CHECK((rp_att_flags(s) & kRpInitUndef) != 0);
    // F2: the layers an instance renders.
    CHECK(rendered_layers(4, 0) == 4);
    CHECK(rendered_layers(1, 0b0001) == 1);
    CHECK(rendered_layers(1, 0b1111) == 4);
    CHECK(rendered_layers(1, 0b1101) == 1);  // a gap: counted up to it
    CHECK(rendered_layers(1, 0b1110) == 0);
}

TEST_CASE("review F1/F7: a load that keeps the contents is a read for the proof (legacy render pass)") {
    Options o;
    o.level = 1;
    Tracker t(o, fake_now);
    ImageDesc d;
    d.w = 32, d.h = 32, d.usage = 0x10, d.bytes = 4096, d.format = 37;
    int img, view, fb, rp;
    t.add_image(&img, 41, d);
    t.add_view(&view, &img, pack_range(0, 1, 0, 1, 1));
    const void* views[] = {&view};
    t.add_framebuffer(&fb, views, 1, 1);
    RpAttDesc a;
    a.format = 37, a.load_op = kLoadOpNone, a.store_op = 1000301000, a.initial_layout = 2;
    const uint8_t f[] = {rp_att_flags(a)};
    const uint32_t fl[] = {2};
    t.add_render_pass(&rp, f, 1, fl);
    const uint64_t rpk = reinterpret_cast<uintptr_t>(&rp);
    const pf::Out out = run_frames(t, &img, 4, [&](DepLog& l, int fr) {
        barrier(l, &img, fr == 0 ? 0 : 2, 2, 0, 0);
        l.push(DepEv{&fb, pack_area(0, 0, 32, 32), rpk, l.work, Ev::RpLoad, kEvFb, kAuxAllAttachments});
        ++l.work;
        l.push(DepEv{&fb, pack_area(0, 0, 32, 32), rpk, l.work, Ev::RpStore, kEvFb, kAuxAllAttachments});
        ++l.work;
    });
    CHECK_FALSE(out.proved);
    CHECK(out.why == pf::Why::Read);
}

TEST_CASE("review F2: a discard of some layers of a layered view does not prove the image") {
    Options o;
    o.level = 1;
    ImageDesc d;
    d.w = 32, d.h = 32, d.layers = 4, d.usage = 0x20, d.bytes = 4 * 4096, d.format = 126;
    int img, view;
    auto setup = [&](Tracker& t) {
        t.add_image(&img, 42, d);
        t.add_view(&view, &img, pack_range(0, 1, 0, 4, 2));
    };
    {  // dynamic rendering, layerCount 1 (or viewMask 0b0001) over a 4-layer view
        Tracker t(o, fake_now);
        setup(t);
        const pf::Out out = run_frames(t, &img, 4, [&](DepLog& l, int f) {
            wbarrier(l, &img, f, 3, 4, 2);
            att_frame(l, &img, &view, 32, 32, f, Ev::Discard, pack_att(0, 0, rendered_layers(1, 0b0001)), false);
        });
        CHECK_FALSE(out.proved);
        CHECK(out.why == pf::Why::PartialArea);
    }
    {  // every layer rendered: proved
        Tracker t(o, fake_now);
        setup(t);
        const pf::Out out = run_frames(t, &img, 4, [&](DepLog& l, int f) {
            wbarrier(l, &img, f, 3, 4, 2);
            att_frame(l, &img, &view, 32, 32, f, Ev::Discard, pack_att(0, 0, rendered_layers(4, 0)), false);
        });
        CHECK(out.proved);
    }
    {  // vkCmdClearAttachments of layer 3 only as the first use
        Tracker t(o, fake_now);
        setup(t);
        const pf::Out out = run_frames(t, &img, 4, [&](DepLog& l, int f) {
            wbarrier(l, &img, f, 3, 4, 2);
            l.push(DepEv{&view, pack_area(0, 0, 32, 32), pack_att(2, 3, 1), l.work, Ev::Write, kEvView | kEvRender, 0});
            ++l.work;
        });
        CHECK_FALSE(out.proved);
        CHECK(out.why == pf::Why::PartialWrite);
    }
    for (int legacy = 0; legacy < 2; ++legacy) {  // legacy: a 1-layer framebuffer, or a multiview mask of view 0
        Tracker t(o, fake_now);
        setup(t);
        int fb, rp;
        const void* views[] = {&view};
        t.add_framebuffer(&fb, views, 1, legacy == 0 ? 1 : 4);
        const uint8_t f[] = {kRpStore};
        const uint32_t fl[] = {3}, vm[] = {legacy == 0 ? 0u : 0b0001u};
        t.add_render_pass(&rp, f, 1, fl, vm);
        const uint64_t rpk = reinterpret_cast<uintptr_t>(&rp);
        const pf::Out out = run_frames(t, &img, 4, [&](DepLog& l, int fr) {
            wbarrier(l, &img, fr, 3, 4, 2);
            l.push(DepEv{&fb, pack_area(0, 0, 32, 32), rpk, l.work, Ev::RpLoad, kEvFb, kAuxAllAttachments});
            ++l.work;
            l.push(DepEv{&fb, pack_area(0, 0, 32, 32), rpk, l.work, Ev::RpStore, kEvFb, kAuxAllAttachments});
            ++l.work;
        });
        CHECK_FALSE(out.proved);
        CHECK(out.why == pf::Why::PartialArea);
    }
}

TEST_CASE("review F3: a depth-only attachment of a combined depth / stencil view does not discard the stencil") {
    Options o;
    o.level = 1;
    ImageDesc d;
    d.w = 32, d.h = 32, d.usage = 0x20, d.bytes = 8192, d.format = 129;  // D24_UNORM_S8_UINT
    for (int both = 0; both < 2; ++both) {
        Tracker t(o, fake_now);
        int img, view;
        t.add_image(&img, 43, d);
        t.add_view(&view, &img, pack_range(0, 1, 0, 1, 6));
        const uint32_t aspects = both ? 6u : 2u;  // pDepthAttachment only, or depth and stencil on the same view
        const pf::Out out = run_frames(t, &img, 4, [&](DepLog& l, int f) {
            wbarrier(l, &img, f, 3, 1, 6);
            l.push(DepEv{&view, pack_area(0, 0, 32, 32), pack_att(aspects, 0, 1), l.work, Ev::Discard, kEvView, 0});
            ++l.work;
        });
        CHECK(out.proved == (both == 1));
        if (!both) CHECK(out.why == pf::Why::PartialArea);
    }
}

TEST_CASE("review F4: an attachment no subpass uses is a read, and its store is not a write") {
    Options o;
    o.level = 1;
    Tracker t(o, fake_now);
    ImageDesc d;
    d.w = 32, d.h = 32, d.usage = 0x10, d.bytes = 4096, d.format = 37;
    int img, view, fb, rp;
    t.add_image(&img, 44, d);
    t.add_view(&view, &img, pack_range(0, 1, 0, 1, 1));
    const void* views[] = {&view};
    t.add_framebuffer(&fb, views, 1, 1);
    RpAttDesc a;
    a.format = 37, a.load_op = 1, a.store_op = 0, a.initial_layout = 2, a.used = false;
    const uint8_t f[] = {rp_att_flags(a)};
    const uint32_t fl[] = {2};
    t.add_render_pass(&rp, f, 1, fl);
    const uint64_t rpk = reinterpret_cast<uintptr_t>(&rp);
    uint64_t w0 = 0, w1 = 0, us = 0, bs = 0;
    const pf::Out out = run_frames(t, &img, 4, [&](DepLog& l, int fr) {
        barrier(l, &img, fr == 0 ? 0 : 2, 2, 0, 0);
        l.push(DepEv{&fb, pack_area(0, 0, 32, 32), rpk, l.work, Ev::RpLoad, kEvFb, kAuxAllAttachments});
        ++l.work;
        l.push(DepEv{&fb, pack_area(0, 0, 32, 32), rpk, l.work, Ev::RpStore, kEvFb, kAuxAllAttachments});
        ++l.work;
    });
    CHECK_FALSE(out.proved);
    CHECK(out.why == pf::Why::Read);
    REQUIRE(t.write_seqs(&img, &w0, &us, &bs));
    (void)run_frames(t, &img, 1, [&](DepLog& l, int) {
        l.push(DepEv{&fb, pack_area(0, 0, 32, 32), rpk, l.work, Ev::RpStore, kEvFb, kAuxAllAttachments});
        ++l.work;
    });
    REQUIRE(t.write_seqs(&img, &w1, &us, &bs));
    CHECK(w1 == w0);  // the unused attachment's storeOp STORE wrote nothing
}

TEST_CASE("review F8: a render area over a 3D image (a 2D view of one slice) does not prove the volume") {
    Options o;
    o.level = 1;
    Tracker t(o, fake_now);
    ImageDesc d;
    d.w = 32, d.h = 32, d.d = 32, d.usage = 0x10 | 0x4, d.bytes = 32 * 4096, d.format = 37;
    int img, view;
    t.add_image(&img, 45, d);
    t.add_view(&view, &img, pack_range(0, 1, 0, 1, 1));  // slice 0 through a 2D view
    const pf::Out out = run_frames(t, &img, 4, [&](DepLog& l, int f) { att_frame(l, &img, &view, 32, 32, f, Ev::Discard, 0); });
    CHECK_FALSE(out.proved);
    CHECK(out.why == pf::Why::PartialArea);
}

TEST_CASE("review F9: a secondary command buffer without a log makes the recording unseen") {
    DepLog prim, sec;
    prim.begin(false, false);
    sec.begin(true, true);
    prim.execute(&sec);
    CHECK(prim.dropped == 0);
    prim.execute(nullptr);
    CHECK(prim.dropped == 1);
    Options o;
    o.level = 1;
    Tracker t(o, fake_now);
    ImageDesc d;
    d.w = 16, d.h = 16, d.usage = 0x10, d.bytes = 1024;
    int img, view;
    t.add_image(&img, 46, d);
    t.add_view(&view, &img, pack_range(0, 1, 0, 1, 1));
    pf::Out out = run_frames(t, &img, 4, [&](DepLog& l, int f) { att_frame(l, &img, &view, 16, 16, f, Ev::Discard, 0); });
    CHECK(out.proved);
    out = run_frames(t, &img, 1, [&](DepLog& l, int) {
        att_frame(l, &img, &view, 16, 16, 1, Ev::Discard, 0);
        l.execute(nullptr);
    });
    CHECK_FALSE(out.proved);
    CHECK(out.why == pf::Why::Unseen);
}

TEST_CASE("review F5: promote() scans the images the proof left out first") {
    struct X {
        bool cand = true, left = false;
    };
    std::vector<X> xs(300);
    std::vector<X*> v;
    for (X& x : xs) v.push_back(&x);
    xs[250].left = true;
    X* out[64];
    size_t scan = 0, left_scan = 0;
    auto elig = [](const X* x) { return x->cand; };
    auto left = [](const X* x) { return x->left; };
    uint32_t n = pick_candidates(v, &scan, &left_scan, out, 64, true, elig, left);
    CHECK(n == 64);
    CHECK(std::find(out, out + n, &xs[250]) != out + n);  // at the first present, not the fourth
    CHECK(std::count(out, out + n, &xs[250]) == 1);
    // Round robin over the others goes on as before (63 of them this time).
    CHECK(scan == 63);
    n = pick_candidates(v, &scan, &left_scan, out, 64, true, elig, left);
    CHECK(std::find(out, out + n, &xs[250]) != out + n);
    CHECK(out[1] == &xs[63]);
    // Nothing left out: the plain round robin.
    size_t s2 = 0, l2 = 0;
    xs[250].left = false;
    n = pick_candidates(v, &s2, &l2, out, 64, false, elig, left);
    CHECK(n == 64);
    CHECK(out[0] == &xs[0]);
    CHECK(s2 == 64);
}

TEST_CASE("review F6: after a proof break the devices' followed layouts are kept; a first promotion takes the logical layout") {
    uint32_t dl[2] = {7, 7};
    promoted_layouts(false, 2, dl);
    CHECK(dl[0] == 2);
    CHECK(dl[1] == 2);
    // A left-out image whose two copies the frames left in different layouts (A ran a barrier to 6, B did not): kept as followed.
    dl[0] = 6, dl[1] = 2;
    promoted_layouts(true, 6, dl);
    CHECK(dl[0] == 6);
    CHECK(dl[1] == 2);
    // An image never render-written (cur = both), not written in the frame: only the layout change sends it.
    WrittenIn wi;
    wi.cur = wdb::mirror::afr::dep::kDevBoth;
    wi.owner_dev = wdb::mirror::afr::dep::kDevA, wi.next_dev = wdb::mirror::afr::dep::kDevB;
    wi.layout_changed = dl[1] != 6;
    CHECK(written_decision(wi).transfer);
}

// F6, the part left open by the first fix: the contents only on the next frame's device, the owner's frames changed the logical
// layout and the reader did not follow it. Before: nothing moved (no transfer: the owner does not hold the contents), and the reader's
// next frame ran against a layout its copy was not in. Now: a layout repair on the reader, contents kept; or, its layout unknown, counted.
TEST_CASE("review F6: a reader holding the contents in another layout gets a layout repair, not a transfer") {
    using wdb::mirror::afr::dep::kDevA;
    using wdb::mirror::afr::dep::kDevB;
    const uint32_t kColor = 2, kSrc = 6;
    // Present of A's frame (A stale), B next and current; A's frame moved the image COLOR -> TRANSFER_SRC; B did not run it.
    WrittenIn wi;
    wi.cur = kDevB;
    wi.owner_dev = kDevA, wi.next_dev = kDevB;
    wi.layout_changed = kColor != kSrc;
    const WrittenOut wo = written_decision(wi);
    CHECK_FALSE(wo.transfer);  // nothing to send: B holds the contents
    CHECK(wo.cur == kDevB);
    CHECK(layout_fix(wo.transfer, wo.cur, kDevB, kSrc, kColor) == Fix::Barrier);
    // B followed the barrier (its xfer variant ran it): nothing to do.
    CHECK(layout_fix(false, kDevB, kDevB, kSrc, kSrc) == Fix::None);
    // B's layout unknown: a transition from UNDEFINED would discard the contents: counted, not repaired.
    CHECK(layout_fix(false, kDevB, kDevB, kSrc, kLayoutUnknown) == Fix::Unknown);
    // A transfer replaces the reader's copy in the right layout: no repair.
    CHECK(layout_fix(true, kDevA, kDevB, kSrc, kColor) == Fix::None);
    // The reader stale: the transfer (or the owner's repair later) is what it needs, not a barrier over stale contents.
    CHECK(layout_fix(false, kDevA, kDevB, kSrc, kColor) == Fix::None);
    // The logical layout unknown or PREINITIALIZED: nothing to aim for.
    CHECK(layout_fix(false, kDevB, kDevB, kLayoutUnknown, kColor) == Fix::None);
    CHECK(layout_fix(false, kDevB, kDevB, kLayoutPreinit, kColor) == Fix::None);
    // Both current, layouts equal: nothing.
    CHECK(layout_fix(false, wdb::mirror::afr::dep::kDevBoth, kDevB, kColor, kColor) == Fix::None);
}

// The whole sequence of F6's case, both directions, as afr_depsync.cpp folds it: the proof broke at a read-only frame on B (frame k);
// the contents are A's (frame k-1); B's frame moved the layout COLOR -> TRANSFER_SRC and A did not run it (xfer variant off). Within
// one owner change in each direction both devices hold the contents, each in the layout its next frame expects.
TEST_CASE("review F6: after a proof break both devices are current and in the right layout within one owner change each way") {
    using wdb::mirror::afr::dep::kDevA;
    using wdb::mirror::afr::dep::kDevB;
    const uint32_t kColor = 2, kSrc = 6;
    uint8_t cur = kDevA;                  // promote: the owner of the last render write (frame k-1, A)
    uint32_t dev_layout[2] = {kColor, kSrc};  // followed: A ran frames up to k-1 (COLOR); B ran frame k (TRANSFER_SRC)
    const uint32_t layout = kSrc;
    promoted_layouts(true, layout, dev_layout);
    // Present of frame k (owner B, next A).
    WrittenIn wi;
    wi.cur = cur, wi.owner_dev = kDevB, wi.next_dev = kDevA, wi.layout_changed = dev_layout[0] != layout;
    WrittenOut wo = written_decision(wi);
    cur = wo.cur;
    dev_layout[1] = layout;
    CHECK_FALSE(wo.transfer);
    REQUIRE(layout_fix(wo.transfer, cur, kDevA, layout, dev_layout[0]) == Fix::Barrier);
    dev_layout[0] = layout;  // run_fixes
    CHECK((cur & kDevA) != 0);
    CHECK(dev_layout[0] == layout);  // A: current, in the layout its frame k+1 expects
    // Present of frame k+1 (owner A, next B): nothing written; B is stale and gets the transfer (copy-in into `layout`).
    wi = WrittenIn{};
    wi.cur = cur, wi.owner_dev = kDevA, wi.next_dev = kDevB, wi.layout_changed = dev_layout[1] != layout;
    wo = written_decision(wi);
    CHECK(wo.transfer);
    cur = static_cast<uint8_t>(wo.cur | kDevB);
    dev_layout[1] = layout;
    CHECK(cur == wdb::mirror::afr::dep::kDevBoth);
    CHECK(dev_layout[0] == layout);
    CHECK(dev_layout[1] == layout);
}
