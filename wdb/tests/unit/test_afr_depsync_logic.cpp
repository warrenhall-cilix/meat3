// AFR Stage 2b P6, first runtime cut (src/layer/mirror/afr_depsync_logic.h): when a present synchronises, which layouts a
// transfer may start from, the usage the transport adds.
#include <doctest/doctest.h>

#include <string>

#include "layer/mirror/afr_depsync_logic.h"
#include "layer/mirror/afr_logic.h"

using namespace wdb::mirror::afr;
using namespace wdb::mirror::afr::dsync;

TEST_CASE("dsync: a present synchronises only when the next frame belongs to the other device under exec=owner") {
    CHECK(present_decision(true, true, 0, 1, 1) == Skip::None);
    CHECK(present_decision(true, true, 1, 0, 3) == Skip::None);
    CHECK(present_decision(true, true, 0, 0, 1) == Skip::SameOwner);  // pattern aab: the second a needs nothing
    CHECK(present_decision(true, false, 0, 1, 1) == Skip::ExecBoth);
    CHECK(present_decision(false, true, 0, 1, 1) == Skip::Off);
    CHECK(present_decision(true, true, 0, 1, 0) == Skip::NoImages);  // a profile that matched nothing copies nothing
    CHECK(std::string(to_string(Skip::SameOwner)) == "same_owner");
}

TEST_CASE("dsync: pattern ab alternates the decision every frame") {
    const Pattern ab = *parse_pattern("ab");
    uint32_t syncs = 0;
    for (uint64_t f = 0; f < 10; ++f)
        if (present_decision(true, true, pattern_owner(ab, f), pattern_owner(ab, f + 1), 1) == Skip::None) ++syncs;
    CHECK(syncs == 10);
    const Pattern aab = *parse_pattern("aab");
    syncs = 0;
    for (uint64_t f = 0; f < 9; ++f)
        if (present_decision(true, true, pattern_owner(aab, f), pattern_owner(aab, f + 1), 1) == Skip::None) ++syncs;
    CHECK(syncs == 6);  // a->b and b->a once per period of three
}

TEST_CASE("dsync: copy sources need a known layout; the transport's usage is added") {
    CHECK_FALSE(copyable_layout(kLayoutUnknown));
    CHECK_FALSE(copyable_layout(kLayoutPreinit));
    CHECK(copyable_layout(6));  // TRANSFER_SRC_OPTIMAL
    CHECK(copyable_layout(1000001002));  // PRESENT_SRC_KHR
    CHECK(edited_usage(0x10) == 0x13);
    CHECK(edited_usage(0x3) == 0x3);
    CHECK(std::string(to_string(OffReason::DepTransfer)) == "dep_transfer");
}

// ---- second cut: when=written currency, the automatic selection --------------------------------------------------------
namespace {
WrittenIn wi(uint8_t cur, uint8_t owner, uint8_t next, bool written, bool layout_changed = false, bool always = false) {
    WrittenIn i;
    i.cur = cur;
    i.owner_dev = owner;
    i.next_dev = next;
    i.written = written;
    i.layout_changed = layout_changed;
    i.always = always;
    return i;
}
}  // namespace

TEST_CASE("dsync written: a static image is transferred once, then never again") {
    namespace d = wdb::mirror::afr::dep;
    // Created: current everywhere. Frame 0 on A writes it: A only, sent to B.
    WrittenOut o = written_decision(wi(d::kDevBoth, d::kDevA, d::kDevB, true));
    CHECK(o.transfer);
    CHECK(o.cur == d::kDevA);
    uint8_t cur = o.cur | d::kDevB;  // the copy-in made B current
    // Frames 1.. alternate, nothing writes it: nothing is copied.
    for (int f = 1; f < 8; ++f) {
        const bool a = (f & 1) == 0;
        o = written_decision(wi(cur, a ? d::kDevA : d::kDevB, a ? d::kDevB : d::kDevA, false));
        CHECK_FALSE(o.transfer);
        CHECK_FALSE(o.diverged);
        cur = o.cur;
    }
    CHECK(cur == d::kDevBoth);
}

TEST_CASE("dsync written: a write, a layout change or when=always makes the reader stale") {
    namespace d = wdb::mirror::afr::dep;
    CHECK(written_decision(wi(d::kDevBoth, d::kDevB, d::kDevA, true)).transfer);
    CHECK(written_decision(wi(d::kDevBoth, d::kDevB, d::kDevA, false, true)).transfer);
    CHECK(written_decision(wi(d::kDevBoth, d::kDevA, d::kDevB, false, false, true)).transfer);
    // Same owner next (pattern aab): the fold happens, nothing is sent.
    const WrittenOut o = written_decision(wi(d::kDevBoth, d::kDevA, d::kDevA, true));
    CHECK_FALSE(o.transfer);
    CHECK(o.cur == d::kDevA);
    // The reader still current from before (B wrote nothing since A's copy came): no transfer from B to A.
    CHECK_FALSE(written_decision(wi(d::kDevA | d::kDevB, d::kDevB, d::kDevA, false)).transfer);
}

TEST_CASE("dsync written: an owner that is stale itself still sends its copy, flagged diverged") {
    namespace d = wdb::mirror::afr::dep;
    // B holds the newest contents (a transfer was left out), A writes part of it: nobody holds all of it.
    WrittenOut o = written_decision(wi(d::kDevB, d::kDevA, d::kDevB, true));
    CHECK(o.diverged);
    CHECK(o.transfer);
    CHECK(o.cur == d::kDevA);
    // Not written, a layout change on an owner that is not current: nothing moves (the reader B holds the contents).
    o = written_decision(wi(d::kDevB, d::kDevA, d::kDevB, false, true));
    CHECK_FALSE(o.transfer);
    CHECK(o.cur == d::kDevB);
    // Owner B stale, the next frame's device A current: nothing to send either.
    o = written_decision(wi(d::kDevA, d::kDevB, d::kDevA, false));
    CHECK_FALSE(o.transfer);
    CHECK(o.cur == d::kDevA);
}

TEST_CASE("dsync written: an image promoted after the owner of an earlier frame wrote it (auto)") {
    namespace d = wdb::mirror::afr::dep;
    // Frame 0 on A wrote it; promoted at frame 1's present (owner B, next A): A is current, B is not; nothing goes B -> A.
    WrittenOut o = written_decision(wi(d::kDevA, d::kDevB, d::kDevA, false, false));
    CHECK_FALSE(o.transfer);
    CHECK_FALSE(o.diverged);
    // Frame 2's present (owner A, next B): A's copy goes to B.
    o = written_decision(wi(o.cur, d::kDevA, d::kDevB, false, false));
    CHECK(o.transfer);
}

TEST_CASE("dsync mode: WDB_AFR_DEPSYNC values") {
    Mode m = Mode::Auto;
    CHECK(parse_mode(nullptr, &m));
    CHECK(m == Mode::Off);
    CHECK(parse_mode("written", &m));
    CHECK(m == Mode::Written);
    CHECK(parse_mode("auto", &m));
    CHECK(m == Mode::Auto);
    CHECK(parse_mode("off", &m));
    CHECK(m == Mode::Off);
    CHECK_FALSE(parse_mode("yes", &m));
    CHECK(std::string(to_string(Mode::Auto)) == "auto");
}

TEST_CASE("dsync auto: candidates and promotions") {
    using RC = wdb::mirror::dep::ResClass;
    CHECK(auto_candidate(0x10 | 0x4, 1));    // colour attachment, sampled
    CHECK(auto_candidate(0x8, 1));           // storage
    CHECK(auto_candidate(0x20, 1));          // depth
    CHECK_FALSE(auto_candidate(0x4 | 0x2, 1));  // a texture
    CHECK_FALSE(auto_candidate(0x10, 4));    // multisampled
    CHECK_FALSE(auto_candidate(0x10 | 0x40, 1));  // transient
    CHECK(auto_promote(RC::Persistent));
    CHECK(auto_promote(RC::Cache));
    CHECK(auto_promote(RC::Uav));
    CHECK_FALSE(auto_promote(RC::Transient));
    CHECK_FALSE(auto_promote(RC::Unknown));
    CHECK_FALSE(auto_promote(RC::XferOnly));
}

TEST_CASE("dsync auto: the frozen profile line parses and selects exactly that image") {
    namespace d = wdb::mirror::afr::dep;
    d::ImageDesc desc;
    desc.type = 1;
    desc.format = 97;
    desc.w = 640, desc.h = 360, desc.d = 1, desc.mips = 1, desc.layers = 1, desc.samples = 1;
    desc.usage = 0x14;
    const std::string sig = d::image_sig(desc, "R16G16B16A16_SFLOAT");
    const std::string line = auto_profile_line(sig, 2);
    const d::Profile p = d::parse_profile("version 1\n" + line + " # reason=persistent\n");
    REQUIRE_FALSE(p.fatal);
    CHECK(p.errors.empty());
    CHECK(p.has_transfer);
    CHECK(d::match_image(p, desc, sig, 2, {}).policy == d::Policy::Transfer);
    CHECK(d::match_image(p, desc, sig, 1, {}).policy == d::Policy::None);
}

TEST_CASE("dsync rule (ruling 41): knob, blind declaration and the rule in use") {
    RuleKnob k = RuleKnob::Reads;
    CHECK(parse_rule_knob(nullptr, &k));
    CHECK(k == RuleKnob::Auto);
    CHECK(parse_rule_knob("reads", &k));
    CHECK(k == RuleKnob::Reads);
    CHECK(parse_rule_knob("conservative", &k));
    CHECK(k == RuleKnob::Conservative);
    CHECK_FALSE(parse_rule_knob("bogus", &k));
    CHECK_FALSE(blind_declared(0));
    CHECK(blind_declared(1));
    // Ruling 44: conservative is the default on every device; blind is reported only; reads only when forced.
    CHECK(rule_in_use(RuleKnob::Auto) == Rule::Exact);  // ruling 56: the default since the exact rule stayed exact everywhere
    CHECK(rule_in_use(RuleKnob::Reads) == Rule::Reads);
    CHECK(rule_in_use(RuleKnob::Conservative) == Rule::Conservative);
    bool sync = true;
    CHECK(parse_presented(nullptr, &sync));
    CHECK_FALSE(sync);
    CHECK(parse_presented("sync", &sync));
    CHECK(sync);
    CHECK(parse_presented("skip", &sync));
    CHECK_FALSE(sync);
    CHECK_FALSE(parse_presented("bogus", &sync));
    CHECK(std::string(to_string(Rule::Conservative)) == "conservative");
}

TEST_CASE("dsync rule (ruling 41): the conservative verdict from an image's per-frame first accesses") {
    using wdb::mirror::dep::ResCounts;
    using RC = wdb::mirror::dep::ResClass;
    ResCounts c;
    CHECK(cons_verdict(c).v == Cons::Wait);  // never written by render
    CHECK(std::string(cons_verdict(c).first) == "unwritten");
    c.frames_w = 1;
    CHECK(cons_verdict(c).v == Cons::Wait);  // written in the latest frame only: no later frame yet
    // A ping-pong history sampled through a bindless array: the next frame shows no visible access at all.
    ResCounts pp;
    pp.frames_w = 30, pp.e_unk = 29;
    CHECK(cons_verdict(pp).v == Cons::Select);
    CHECK(std::string(cons_verdict(pp).first) == "untouched");
    CHECK(rule_selects(Rule::Conservative, true, RC::Unknown, pp));
    CHECK_FALSE(rule_selects(Rule::Reads, true, RC::Unknown, pp));  // the defect: rule=reads never selects it
    // A G-buffer / depth buffer cleared at the start of every frame: always overwritten first.
    ResCounts g;
    g.frames_w = 30, g.e_over = 29;
    CHECK(cons_verdict(g).v == Cons::Skip);
    CHECK(std::string(cons_verdict(g).first) == "overwrite");
    CHECK_FALSE(rule_selects(Rule::Conservative, true, RC::Transient, g));
    // One frame that does anything else is enough.
    ResCounts g1 = g;
    g1.e_unk = 1;
    CHECK(cons_verdict(g1).v == Cons::Select);
    g1 = g, g1.e_rmw = 1;
    CHECK(std::string(cons_verdict(g1).first) == "partial");
    g1 = g, g1.e_uav = 1;
    CHECK(cons_verdict(g1).v == Cons::Select);
    g1 = g, g1.old_odd = 1;
    CHECK(std::string(cons_verdict(g1).first) == "read");
    // A static image written once and left alone afterwards (one untouched edge).
    ResCounts s;
    s.frames_w = 1, s.e_unk = 1;
    CHECK(cons_verdict(s).v == Cons::Select);
    // A visible read: both rules agree.
    ResCounts r;
    r.frames_w = 10, r.e_read = 9;
    CHECK(rule_selects(Rule::Conservative, true, RC::Persistent, r));
    CHECK(rule_selects(Rule::Reads, true, RC::Persistent, r));
}

TEST_CASE("dsync rule (rulings 43, 44): presented images, and the conservative rule together with what the recon sees") {
    using wdb::mirror::dep::ResCounts;
    using RC = wdb::mirror::dep::ResClass;
    // vkd3d-proton's DXGI back buffers, rotated over three: written every third frame, presented in that frame, untouched next.
    ResCounts bb;
    bb.frames_w = 10, bb.frames_pres = 10, bb.e_unk = 10;
    CHECK(presented(bb));
    CHECK(cons_verdict(bb).v == Cons::Skip);
    CHECK(std::string(cons_verdict(bb).first) == "presented");
    CHECK_FALSE(rule_selects(Rule::Conservative, true, RC::Unknown, bb));
    // WDB_AFR_DEPSYNC_PRESENTED=sync: the escape hatch selects it as before.
    CHECK(cons_verdict(bb, true).v == Cons::Select);
    CHECK(std::string(cons_verdict(bb, true).first) == "untouched");
    CHECK(rule_selects(Rule::Conservative, true, RC::Unknown, bb, true));
    // One frame that wrote it without presenting it: no longer presented.
    ResCounts b2 = bb;
    b2.frames_w = 11;
    CHECK_FALSE(presented(b2));
    CHECK(cons_verdict(b2).v == Cons::Select);
    // A SEEN read in a later frame still selects a presented image (afr_dep_pingpong: blitted to the swapchain, read next frame).
    ResCounts pr = bb;
    pr.e_read = 1;
    CHECK(cons_verdict(pr).v == Cons::Select);
    CHECK(std::string(cons_verdict(pr).first) == "read");
    pr = bb, pr.e_rmw = 1;
    CHECK(cons_verdict(pr).v == Cons::Select);
    // Presented and always overwritten first: a skip either way.
    ResCounts po;
    po.frames_w = 10, po.frames_pres = 10, po.e_over = 9;
    CHECK(cons_verdict(po).v == Cons::Skip);
    CHECK(std::string(cons_verdict(po).first) == "overwrite");
    // Never written by render: not presented.
    ResCounts nw;
    CHECK_FALSE(presented(nw));
    // Ruling 44: the conservative rule includes what the reads rule promotes (the recon's class), also when the counts alone would
    // wait or skip (a cache class from reads two or more frames old).
    ResCounts cache;
    cache.frames_w = 3, cache.e_over = 2;
    CHECK(cons_verdict(cache).v == Cons::Skip);
    CHECK(rule_selects(Rule::Conservative, true, RC::Cache, cache));
    // The one known blind case (in-place rewrite): sampled through a descriptor, then fully overwritten in the same frame: the
    // next frame's first visible access is a full overwrite, so neither rule selects it (the audit names it).
    ResCounts inplace;
    inplace.frames_w = 20, inplace.e_over = 19;
    CHECK_FALSE(rule_selects(Rule::Conservative, true, RC::Transient, inplace));
}

TEST_CASE("dsync: layout notes merge per image and keep recording order (ruling 54, afr_gamelike overflow)") {
    struct N {
        const void* key;
        const void* aux;
        uint32_t layout;
    };
    N notes[4];
    uint8_t n = 0;
    int a, b, c, d, e, fb, rp;
    // the game-like frame: each target to ATTACHMENT (2) and back to SHADER_READ (5): one slot per image, the last layout kept
    for (const void* k : {(const void*)&a, (const void*)&b, (const void*)&c})
        CHECK(add_layout_note(notes, &n, 4, k, nullptr, 2u));
    CHECK(add_layout_note(notes, &n, 4, &a, nullptr, 5u));
    CHECK(n == 3);
    CHECK(notes[0].key == &b);  // a moved to the end: recording order of the latest notes
    CHECK(notes[2].key == &a);
    CHECK(notes[2].layout == 5u);
    // a render pass note is never merged, and a barrier note does not merge into it
    CHECK(add_layout_note(notes, &n, 4, &fb, &rp, 0u));
    CHECK(n == 4);
    CHECK(add_layout_note(notes, &n, 4, &b, nullptr, 7u));  // merged: still 4
    CHECK(n == 4);
    CHECK(notes[3].key == &b);
    CHECK(notes[3].layout == 7u);
    CHECK(notes[2].key == &fb);
    // full with distinct images: false (the caller marks the recording overflowed)
    CHECK_FALSE(add_layout_note(notes, &n, 4, &d, nullptr, 2u));
    CHECK_FALSE(add_layout_note(notes, &n, 4, &fb, &rp, 0u));
    CHECK(add_layout_note(notes, &n, 4, &c, nullptr, 1u));  // an image already noted still merges when full
    (void)e;
}

TEST_CASE("dsync: a profile line's needed levels and layers as the transport's subset (ruling 65)") {
    namespace dep = wdb::mirror::afr::dep;
    auto sub = [](const char* text) {
        const dep::Profile p = dep::parse_profile(std::string("version 1\nimage ord=0 policy=transfer ") + text + "\n");
        REQUIRE(p.rules.size() == 1);
        return p.rules[0];
    };
    dep::Rule r = sub("need_mips=0");
    SubsetOut o = subset_of(r.mips, r.layers, 11, 1);
    CHECK(o.mip_mask == 1u);
    CHECK(o.layer_count == 0);
    CHECK(std::string(o.why).empty());
    r = sub("need_mips=10");
    CHECK(subset_of(r.mips, r.layers, 11, 1).mip_mask == 1u << 10);
    r = sub("need_mips=0-10");  // every level: the whole image
    CHECK(subset_of(r.mips, r.layers, 11, 1).mip_mask == 0);
    r = sub("need_mips=11");    // a level the image does not have: whole, with the reason
    o = subset_of(r.mips, r.layers, 11, 1);
    CHECK(o.mip_mask == 0);
    CHECK(std::string(o.why) == "subset_out_of_range");
    r = sub("need_layers=1,4");  // one range holds both: layers 1-4
    o = subset_of(r.mips, r.layers, 1, 6);
    CHECK(o.layer_base == 1);
    CHECK(o.layer_count == 4);
    CHECK(std::string(o.why) == "layers_hull");
    r = sub("need_layers=0-5");
    CHECK(subset_of(r.mips, r.layers, 1, 6).layer_count == 0);
    r = sub("need_layers=6");
    CHECK(std::string(subset_of(r.mips, r.layers, 1, 6).why) == "subset_out_of_range");
    r = sub("need_mips=*");
    CHECK(subset_of(r.mips, r.layers, 4, 1).mip_mask == 0);
}
