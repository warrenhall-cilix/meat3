// Round 16 (lane "pic", M16-PICTURE.md): WDB_PAIR_CF_OTHER's pure logic (pair_cfother.h).
#include <doctest/doctest.h>

#include <vector>

#include "layer/pair/pair_cfother.h"

using namespace wdb::pair;

namespace {

// Cyberpunk 2077's conflict lists as PAIR_LIST shows them (M16-PICTURE.md 2): render+bufw_bind+xfer+hvdst+hvset (+ts)
constexpr uint32_t kCp = kPcRender | kPcBufwBind | kPcXfer | kPcHvDst | kPcHvSet;

PlaceIn conflict_in(uint32_t flags, uint8_t owner = kCardA) {
    PlaceIn in;
    in.phase = Phase::Frame;
    in.owner = owner;
    in.flags = flags;
    in.conflict = ConflictMode::All;
    return in;
}

CfOtherCfg cfg(CfOther m, uint32_t max = 0, uint32_t min = 0, CfTs ts = CfTs::Any) {
    CfOtherCfg c;
    c.mode = m;
    c.max = max;
    c.min = min;
    c.ts = ts;
    return c;
}

}  // namespace

TEST_CASE("round 16: WDB_PAIR_CF_OTHER parsing") {
    CHECK(parse_cf_other("") == CfOther::Full);
    CHECK(parse_cf_other("full") == CfOther::Full);
    CHECK(parse_cf_other("twin") == CfOther::Twin);
    CHECK(parse_cf_other("twinhv") == CfOther::TwinHv);
    CHECK(parse_cf_other("nohv") == CfOther::NoHv);
    CHECK_FALSE(parse_cf_other("Twin").has_value());
    CHECK_FALSE(parse_cf_other("owner").has_value());
    CHECK(parse_cf_ts("") == CfTs::Any);
    CHECK(parse_cf_ts("any") == CfTs::Any);
    CHECK(parse_cf_ts("ts") == CfTs::Ts);
    CHECK(parse_cf_ts("nots") == CfTs::NoTs);
    CHECK_FALSE(parse_cf_ts("yes").has_value());
    CHECK(cf_places(CfOther::Twin));
    CHECK(cf_places(CfOther::TwinHv));
    CHECK_FALSE(cf_places(CfOther::Full));
    CHECK_FALSE(cf_places(CfOther::NoHv));
    for (CfOther m : {CfOther::Full, CfOther::Twin, CfOther::TwinHv, CfOther::NoHv}) CHECK(parse_cf_other(to_string(m)) == m);
    for (CfTs t : {CfTs::Any, CfTs::Ts, CfTs::NoTs}) CHECK(parse_cf_ts(to_string(t)) == t);
}

TEST_CASE("round 16: the game's lists under each selection (G5, G20, the compute list, the big list)") {
    struct L {
        const char* name;
        uint32_t flags;
        uint32_t ndisp;
    };
    const L g5{"G5", kCp | kPcTs, 5}, g20{"G20", kCp, 20}, f18c{"f18c", kCp | kPcTs, 10}, big{"big", kCp | kPcTs, 350}, v8{"8-dispatch variant", kCp | kPcTs, 8};
    const std::vector<L> all{g5, g20, f18c, big, v8};
    auto treated = [&](const CfOtherCfg& c) {
        std::vector<const char*> t;
        for (const L& l : all) {
            const PlaceIn in = conflict_in(l.flags);
            const Place p = place_cb(in);
            REQUIRE(p.run == Run::Both);  // conflict=all: every one of them on both cards today
            REQUIRE(p.cf_both);
            if (cf_decide(c, in, p, l.ndisp) == CfWhy::Treat) t.push_back(l.name);
        }
        return t;
    };
    CHECK(treated(cfg(CfOther::Full)).empty());
    CHECK(treated(cfg(CfOther::NoHv)).empty());  // nohv is not a placement
    CHECK(treated(cfg(CfOther::Twin)).size() == 5);
    // MAX=8: G5 alone (what the pinned build's d8 rule did NOT do: it took G20 too, M16-PICTURE.md 0.1)
    const auto m8 = treated(cfg(CfOther::Twin, 8));
    REQUIRE(m8.size() == 1);
    CHECK(std::string(m8[0]) == "G5");
    // TS=nots: G20 alone
    const auto nots = treated(cfg(CfOther::TwinHv, 0, 0, CfTs::NoTs));
    REQUIRE(nots.size() == 1);
    CHECK(std::string(nots[0]) == "G20");
    // MIN=9 MAX=12: the compute list alone (the list left whole in the split configuration)
    const auto f = treated(cfg(CfOther::Twin, 12, 9));
    REQUIRE(f.size() == 1);
    CHECK(std::string(f[0]) == "f18c");
    // owner_small's d8t1 set, expressed with the knob: MAX=8 or no timestamps = two selections; MAX=30 TS=any = G5, G20, f18c, the variant
    CHECK(treated(cfg(CfOther::Twin, 30)).size() == 4);
    // the reasons
    const PlaceIn in = conflict_in(g20.flags);
    const Place p = place_cb(in);
    CHECK(cf_decide(cfg(CfOther::Twin, 8), in, p, 20) == CfWhy::Size);
    CHECK(cf_decide(cfg(CfOther::Twin, 0, 21), in, p, 20) == CfWhy::Size);
    CHECK(cf_decide(cfg(CfOther::Twin, 0, 0, CfTs::Ts), in, p, 20) == CfWhy::Ts);
    CHECK(cf_decide(cfg(CfOther::Twin, 21, 20, CfTs::NoTs), in, p, 20) == CfWhy::Treat);
}

TEST_CASE("round 16: cf_apply puts the list on its frame's owner with its twin, counted as a conflict") {
    for (uint8_t owner : {kCardA, kCardB}) {
        const PlaceIn in = conflict_in(kCp | kPcTs, owner);
        Place p = place_cb(in);
        REQUIRE(cf_decide(cfg(CfOther::Twin), in, p, 5) == CfWhy::Treat);
        cf_apply(p, in.owner);
        CHECK(p.run == Run::Owner);
        CHECK(p.card == owner);
        CHECK(p.twin);
        CHECK(p.conflict);
        CHECK_FALSE(p.cf_both);
        CHECK_FALSE(p.ts_both);
        CHECK_FALSE(p.split);
        CHECK(p.off == OffWhy::None);
        CHECK(category(p, true) == Cat::Conflict);
        CHECK(both_why(in, p) == 0);
        CHECK(conflict_both_why(in, p) == 0);
        CHECK((conflict_why(in, p) & kPcHvDst) != 0);
        // the split decision sees one card: nothing to split
        SplitIn s;
        s.run = p.run;
        s.off = p.off;
        s.known = true;
        s.flags = in.flags;
        s.info = true;
        s.drv_split = true;
        CHECK(split_decide(s) == SplitWhy::NotBoth);
        // the same placement as owner_small's for a small list
        PlaceIn os = in;
        os.conflict = ConflictMode::OwnerSmall;
        os.big = false;
        const Place q = place_cb(os);
        CHECK(q.run == p.run);
        CHECK(q.card == p.card);
        CHECK(q.twin == p.twin);
        CHECK(q.conflict == p.conflict);
    }
}

TEST_CASE("round 16: what is never treated (not a candidate, or completion the twin cannot place)") {
    const CfOtherCfg c = cfg(CfOther::Twin);
    // not a candidate
    {
        PlaceIn in = conflict_in(kCp);
        in.phase = Phase::Loading;
        CHECK(cf_decide(c, in, place_cb(in), 1) == CfWhy::NotCand);
    }
    {
        PlaceIn in = conflict_in(kCp);
        in.exec_both = true;
        CHECK(cf_decide(c, in, place_cb(in), 1) == CfWhy::NotCand);
    }
    {
        PlaceIn in = conflict_in(kCp);
        in.known = false;
        CHECK(cf_decide(c, in, place_cb(in), 1) == CfWhy::NotCand);
    }
    for (ConflictMode m : {ConflictMode::Owner, ConflictMode::Both, ConflictMode::OwnerBig, ConflictMode::OwnerSmall}) {
        PlaceIn in = conflict_in(kCp);
        in.conflict = m;
        CHECK(cf_decide(c, in, place_cb(in), 1) == CfWhy::NotCand);
    }
    {  // a buffer writer without a side effect (ruling 60: both cards, no readback): not a conflict
        PlaceIn in = conflict_in(kPcRender | kPcBufwBind | kPcXfer | kPcTs);
        CHECK(cf_decide(c, in, place_cb(in), 1) == CfWhy::NotCand);
    }
    {  // a single-card list (a readback without buffer writes)
        PlaceIn in = conflict_in(kPcXfer | kPcHvDst | kPcTs);
        const Place p = place_cb(in);
        CHECK(p.run == Run::Owner);
        CHECK(cf_decide(c, in, p, 0) == CfWhy::NotCand);
    }
    {  // an event: already kept on the owner by `all` (cf_event_kept)
        PlaceIn in = conflict_in(kCp | kPcEvent);
        CHECK(cf_decide(c, in, place_cb(in), 1) == CfWhy::NotCand);
    }
    {  // structure work: on both cards by round 5's rule
        PlaceIn in = conflict_in(kCp | kPcAccel);
        CHECK(cf_decide(c, in, place_cb(in), 1) == CfWhy::NotCand);
    }
    {  // ray tracing shown: a buffer writer moved to both by round 6 (rt_moved) is not touched (the device refuses the knob anyway)
        PlaceIn in = conflict_in(kCp);
        in.conflict = ConflictMode::OwnerSmall;
        in.rt = true;
        const Place p = place_cb(in);
        CHECK(p.run == Run::Both);
        CHECK(cf_decide(c, in, p, 1) == CfWhy::NotCand);
    }
    {  // an unknown secondary
        PlaceIn in = conflict_in(kCp | kPcUnknown);
        CHECK(cf_decide(c, in, place_cb(in), 1) == CfWhy::NotCand);
    }
    // candidates whose completion the twin cannot place: left alone (Block)
    for (uint32_t b : {kPcGpuWait, kPcQuery, kPcQRead, kPcMarker, kPcBufwXfb, kPcDescBuf}) {
        CAPTURE(b);
        PlaceIn in = conflict_in(kCp | b);
        const Place p = place_cb(in);
        REQUIRE(cf_candidate(in, p));
        CHECK(cf_decide(c, in, p, 1) == CfWhy::Block);
    }
    {  // a needed twin that could not be made: the other card would lose an upload
        PlaceIn in = conflict_in(kCp);
        in.twin_ok = false;
        const Place p = place_cb(in);
        REQUIRE(cf_candidate(in, p));
        CHECK(cf_decide(c, in, p, 1) == CfWhy::TwinBad);
        in.flags &= ~kPcXfer;  // no twin-class work: nothing to lose
        CHECK(cf_decide(c, in, place_cb(in), 1) == CfWhy::Treat);
    }
    {  // an unanchored submit: a candidate like any other (its owner: the frame counter's, given by the caller)
        PlaceIn in = conflict_in(kCp, kCardB);
        in.unanchored = true;
        Place p = place_cb(in);
        REQUIRE(cf_decide(c, in, p, 1) == CfWhy::Treat);
        cf_apply(p, in.owner);
        CHECK(p.card == kCardB);
    }
}

TEST_CASE("round 16: exhaustive: full changes nothing; a treated list never holds a blocked flag; only Run::Both cf_both lists move") {
    const uint32_t bits[] = {kPcRender, kPcQuery, kPcTs, kPcBufwBind, kPcXfer, kPcEvent, kPcMarker, kPcHvDst, kPcBufwDst,
                             kPcHvSet, kPcGpuWait, kPcQRead, kPcBufwXfb, kPcAccel, kPcDescBuf};
    constexpr size_t nb = sizeof bits / sizeof bits[0];
    uint64_t treated = 0, cands = 0;
    for (uint32_t m = 0; m < (1u << nb); ++m) {
        uint32_t flags = 0;
        for (size_t i = 0; i < nb; ++i)
            if (m & (1u << i)) flags |= bits[i];
        for (uint8_t owner : {kCardA, kCardB})
            for (bool unanch : {false, true})
                for (bool twin_ok : {true, false}) {
                    PlaceIn in = conflict_in(flags, owner);
                    in.unanchored = unanch;
                    in.twin_ok = twin_ok;
                    const Place p = place_cb(in);
                    CHECK(cf_decide(cfg(CfOther::Full), in, p, 3) == CfWhy::NotCand);
                    CHECK(cf_decide(cfg(CfOther::NoHv), in, p, 3) == CfWhy::NotCand);
                    for (CfOther mode : {CfOther::Twin, CfOther::TwinHv}) {
                        const CfWhy w = cf_decide(cfg(mode), in, p, 3);
                        if (w == CfWhy::NotCand) {
                            CHECK_FALSE(cf_candidate(in, p));
                            continue;
                        }
                        ++cands;
                        CHECK(p.run == Run::Both);
                        CHECK(p.cf_both);
                        CHECK((flags & kPcBufw) != 0);
                        if (w != CfWhy::Treat) continue;
                        ++treated;
                        CHECK((flags & kCfBlock) == 0);
                        CHECK((flags & kPcEvent) == 0);
                        Place q = p;
                        cf_apply(q, in.owner);
                        CHECK(q.run == Run::Owner);
                        CHECK(q.card == owner);
                        CHECK(q.twin);
                        CHECK(q.off == OffWhy::None);
                    }
                }
    }
    CHECK(cands > 0);
    CHECK(treated > 0);
    MESSAGE("candidates " << cands << ", treated " << treated);
}

TEST_CASE("round 16: nohv classes and the twinhv rule") {
    // nohv: every pipeline BOTH; without it the class is round 15's
    CHECK(cf_pipe_class(true, VK_PAIR_CLASS_OWNER_WDB) == VK_PAIR_CLASS_BOTH_WDB);
    CHECK(cf_pipe_class(true, VK_PAIR_CLASS_BOTH_WDB) == VK_PAIR_CLASS_BOTH_WDB);
    CHECK(cf_pipe_class(false, VK_PAIR_CLASS_OWNER_WDB) == VK_PAIR_CLASS_OWNER_WDB);
    CHECK(cf_pipe_class(false, VK_PAIR_CLASS_BOTH_WDB) == VK_PAIR_CLASS_BOTH_WDB);
    // nohv: ClearAttachments BOTH; every other non-pipeline class unchanged, so readbacks and queries stay OWNER (the other card skips
    // them) and timestamp pools follow WDB_PAIR_QP_TS as before
    CHECK(cf_npc(true, CKind::ClearAtt, split_npc(CKind::ClearAtt, false, false)) == CCls::Both);
    CHECK(cf_npc(false, CKind::ClearAtt, split_npc(CKind::ClearAtt, false, false)) == CCls::Owner);
    for (bool nohv : {false, true}) {
        CHECK(cf_npc(nohv, CKind::XferBuf, split_npc(CKind::XferBuf, true, false)) == CCls::Owner);   // a readback
        CHECK(cf_npc(nohv, CKind::I2B, split_npc(CKind::I2B, true, false)) == CCls::Owner);           // an image readback
        CHECK(cf_npc(nohv, CKind::QueryCopy, split_npc(CKind::QueryCopy, true, false)) == CCls::Owner);
        CHECK(cf_npc(nohv, CKind::Query, split_npc(CKind::Query, false, false)) == CCls::Owner);
        CHECK(cf_npc(nohv, CKind::Ts, split_npc(CKind::Ts, false, false, false, true)) == CCls::Both);  // QP_TS=1
        CHECK(cf_npc(nohv, CKind::XferBuf, split_npc(CKind::XferBuf, false, true)) == CCls::Both);    // an upload
        CHECK(cf_npc(nohv, CKind::XferImg, split_npc(CKind::XferImg, true, false)) == CCls::Owner);   // host-visible image
    }
    // twinhv: a known buffer destination, outside a render scope, after a buffer-writing pipeline was bound; never with the knob off
    for (uint32_t m = 0; m < 32; ++m) {
        const bool on = m & 1, buf = m & 2, unk = m & 4, out = m & 8;
        const uint32_t flags = (m & 16) ? kPcBufwBind : kPcRender;
        CHECK(cf_hv_to_twin(on, buf, unk, out, flags) == (on && buf && !unk && out && (m & 16)));
    }
}
