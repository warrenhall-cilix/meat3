// Round 22 (M22-CHAIN-SCOPE.md, pair_cscope.h): WDB_PAIR_CHAIN_SCOPE=merged|card. The knob and the device reasons; the chain semaphores
// (learned by their own queue's GPU waits, demoted by anything else); the decision per signal; the present check; plan_sync on Cyberpunk's
// chained call shape; and a randomised model check of one queue chained by a binary (as vkd3d-proton): no wait lost on either card in any
// form, card B's cross-card waits gone with the knob, and the negative controls (card A's scope: the cross-card waits stay; every binary
// card-scoped with a present on card A: the present's card is not covered).
#include <doctest/doctest.h>

#include <map>
#include <optional>
#include <random>
#include <string>
#include <vector>

#include "layer/pair/pair_cscope.h"

using namespace wdb::pair;

namespace {
CbIn owner_cb(uint8_t card, bool twin) {
    CbIn c;
    c.place.run = Run::Owner;
    c.place.card = card;
    c.place.twin = true;
    c.has_twin = twin;
    return c;
}
CbIn both_cb() {
    CbIn c;
    c.place.run = Run::Both;
    c.place.card = kCardBoth;
    return c;
}
SigRec rec(uint32_t q, uint64_t na, uint64_t nb, uint8_t own = 0, uint8_t cs = 0) {
    SigRec r;
    r.q = q;
    r.n[0] = na;
    r.n[1] = nb;
    r.frame = 5;
    r.own = own;
    r.cs = cs;
    return r;
}
WaitIn bin_wait(std::optional<SigRec> r) {
    WaitIn w;
    w.timeline = false;
    w.stage = 0x2;
    w.rec = r;
    return w;
}
const OWait* lane_in(const OBatch& b, uint32_t q, uint8_t card) {
    for (const OWait& w : b.waits)
        if (w.shadow && w.q == q && w.card == card) return &w;
    return nullptr;
}
bool app_in(const OBatch& b, uint32_t j) {
    for (const OWait& w : b.waits)
        if (!w.shadow && !w.sem && w.app == j) return true;
    return false;
}
}  // namespace

TEST_CASE("round 22: the knob and the device-level reasons it does not act") {
    CHECK(parse_cscope("") == CScope::Merged);
    CHECK(parse_cscope("merged") == CScope::Merged);
    CHECK(parse_cscope("card") == CScope::Card);
    CHECK_FALSE(parse_cscope("Card"));
    CHECK_FALSE(parse_cscope("b"));
    CHECK_FALSE(parse_cscope("1"));
    CHECK(std::string(to_string(CScope::Card)) == "card");
    CHECK(std::string(to_string(CScope::Merged)) == "merged");
    CsDevIn d;
    d.knob = CScope::Card;
    d.paired = d.shadow = d.forms4 = true;
    CHECK(cs_inactive_why(d) == nullptr);
    CsDevIn x = d;
    x.knob = CScope::Merged;
    CHECK(std::string(cs_inactive_why(x)) == "knob");
    x = d;
    x.paired = false;
    CHECK(std::string(cs_inactive_why(x)) == "pair_off");
    x = d;
    x.dry = true;
    x.pscope = true;  // DRY first: card B idle is a no-op whatever else holds
    CHECK(std::string(cs_inactive_why(x)) == "dry");
    x = d;
    x.shadow = false;
    CHECK(std::string(cs_inactive_why(x)) == "lean");
    x = d;
    x.forms4 = false;
    CHECK(std::string(cs_inactive_why(x)) == "forms");
    x = d;
    x.pscope = true;  // one new behaviour per launch: refused together with round 18's knob
    CHECK(std::string(cs_inactive_why(x)) == "pscope");
    x = d;
    x.pipe_owner = true;  // ... and with round 19's
    CHECK(std::string(cs_inactive_why(x)) == "pipe_owner");
    for (size_t i = 0; i < kCsWhyCount; ++i) CHECK(std::string(to_string(static_cast<CsWhy>(i))) != "?");
    CHECK(cs_scope(false) == 3u);  // VK_PAIR_SIGNAL_SCOPE_CARD_B_WDB
    CHECK(cs_scope(true) == 2u);   // the control: VK_PAIR_SIGNAL_SCOPE_CARD_A_WDB
    CHECK(kChainCard == kCardB);
}

TEST_CASE("round 22: chain semaphores: learned by their own queue's GPU waits, demoted for good by anything else") {
    ChainSems c;
    CHECK_FALSE(c.on_wait(1, true, 2, 2));
    CHECK(c.is_cand(1));
    CHECK_FALSE(c.is_learned(1));  // one wait: not yet
    CHECK_FALSE(c.on_wait(1, true, 2, 2));
    CHECK(c.is_learned(1));        // kLearnMin = 2
    CHECK(c.on_wait(1, true, 2, 3));  // consumed by another queue: demoted (a learned one: true)
    CHECK(c.is_demoted(1));
    CHECK_FALSE(c.is_learned(1));
    CHECK_FALSE(c.on_wait(1, true, 2, 2));  // stays demoted
    CHECK_FALSE(c.is_learned(1));
    c.forget(1);  // destroyed: a new semaphore
    CHECK_FALSE(c.is_demoted(1));
    // a wait without a record of its signal, a host signal, a signal on another queue: demoted at once (never learned: false)
    CHECK_FALSE(c.on_wait(2, false, 0, 0));
    CHECK(c.is_demoted(2));
    CHECK_FALSE(c.on_wait(3, true, kHostQ, 0));
    CHECK(c.is_demoted(3));
    CHECK_FALSE(c.on_wait(4, true, 1, 0));
    CHECK(c.is_demoted(4));
    // a candidate whose queue changes: demoted
    c.on_wait(5, true, 0, 0);
    c.on_wait(5, true, 1, 1);
    CHECK(c.is_demoted(5));
    // a present: a learned one demoted (true); a semaphore only presents waited on before is never learned and never counted as demoted
    c.on_wait(6, true, 0, 0);
    c.on_wait(6, true, 0, 0);
    CHECK(c.on_present(6));
    CHECK(c.is_demoted(6));
    CHECK_FALSE(c.on_present(7));
    CHECK_FALSE(c.is_demoted(7));
    CHECK_FALSE(c.is_cand(7));
    c.on_wait(7, true, 0, 0);
    c.on_wait(7, true, 0, 0);
    CHECK_FALSE(c.is_learned(7));
    c.forget(7);
    c.on_wait(7, true, 0, 0);
    c.on_wait(7, true, 0, 0);
    CHECK(c.is_learned(7));  // a new semaphore under the old handle
    // the cap
    ChainSems f;
    for (uint64_t s = 100; s < 100 + ChainSems::kMax + 3; ++s) f.on_wait(s, true, 0, 0);
    CHECK(f.cand.size() == ChainSems::kMax);
    CHECK(f.full == 3);
}

TEST_CASE("round 22: cs_decide: card only when every condition holds; each fallback reason in its order") {
    CsSigIn in;
    in.active = true;
    in.learned = true;
    in.frame = 9;
    CHECK(cs_decide(in) == CsWhy::Card);
    CsSigIn x = in;
    x.active = false;
    x.demoted = true;
    CHECK(cs_decide(x) == CsWhy::Inactive);
    x = in;
    x.demoted = true;
    CHECK(cs_decide(x) == CsWhy::Demoted);
    x = in;
    x.learned = false;
    CHECK(cs_decide(x) == CsWhy::Unlearned);
    x = in;
    x.frame = 0;
    CHECK(cs_decide(x) == CsWhy::Loading);
    x = in;
    x.limit_ok = false;
    CHECK(cs_decide(x) == CsWhy::Limit);
    x = in;
    x.shape.kept_off = true;
    CHECK(cs_decide(x) == CsWhy::Kept);
    // the present check: a card-scoped chain record on a present of card A is bad; card B or a merged / round-18 record is not
    CHECK(cs_present_bad(kCardA, rec(0, 1, 1, kCardB, 1)));
    CHECK_FALSE(cs_present_bad(kCardB, rec(0, 1, 1, kCardB, 1)));
    CHECK_FALSE(cs_present_bad(kCardA, rec(0, 1, 1, 0, 0)));
    CHECK_FALSE(cs_present_bad(kCardA, rec(0, 1, 1, kCardB, 0)));
    CHECK_FALSE(cs_present_bad(kCardA, std::nullopt));
}

TEST_CASE("round 22: plan_sync on Cyberpunk's chained call: card B consumes the chain binary, card A its own lane; card B's scope adds nothing") {
    // The game's q2 call (raw file call 68308, an A frame): card A's command buffers, then card B's (the twins); the first application batch
    // waits on the chain binary the previous call signalled; its last signals it. The chain's producer: L[2][A] = 7, L[2][B] = 9.
    for (uint8_t own : {uint8_t(0), kCardB}) {
        QState qs;
        qs.idx = 2;
        const std::vector<WaitIn> w = {bin_wait(rec(2, 7, 9, own, own ? 1 : 0))};
        SyncOut o = plan_sync(qs, plan_batch({owner_cb(kCardA, true)}, false, false), w, true, SyncOpts{}, 7);
        REQUIRE(o.b.size() >= 2);
        CHECK(o.b[0].card == kCardA);
        CHECK(lane_in(o.b[0], 2, kCardA)->value == 7);  // W1: card A waits its own share
        CHECK_FALSE(app_in(o.b[0], 0));
        CHECK(o.b[1].card == kCardB);
        CHECK(app_in(o.b[1], 0));  // W2: card B consumes the binary
        CHECK_FALSE(lane_in(o.b[1], 2, kCardA));
        CHECK_FALSE(lane_in(o.b[1], 2, kCardB));  // card B's scope covers card B: no compensation needed
        CHECK(o.n.ps_comp == 0);
        CHECK(o.n.bin_b == 1);
    }
    // a both-card first batch, both forms of a both-card batch's waits
    {
        QState qs;
        qs.idx = 2;
        SyncOut o = plan_sync(qs, plan_batch({both_cb()}, false, false), {bin_wait(rec(2, 7, 9, kCardB, 1))}, true, SyncOpts{}, 7);
        CHECK(app_in(o.b[0], 0));
        REQUIRE(lane_in(o.b[0], 2, kCardA));  // WDB_PAIR_BOTHWAIT=merged: card A gets its share next to the binary (comp)
        CHECK(lane_in(o.b[0], 2, kCardA)->value == 7);
        CHECK(o.n.ps_comp == 1);
        QState q2;
        q2.idx = 2;
        SyncOpts so;
        so.both_percard = true;  // the shadow plan's default: card B's sink consumes it, card A's sink waits its lane
        o = plan_sync(q2, plan_batch({both_cb()}, false, false), {bin_wait(rec(2, 7, 9, kCardB, 1))}, true, so, 7);
        bool b_sink = false, a_sink = false;
        for (const OBatch& b : o.b) {
            if (b.kind == OKind::Sink && b.card == kCardB && app_in(b, 0)) b_sink = !lane_in(b, 2, kCardA);
            if (b.kind == OKind::Sink && b.card == kCardA && lane_in(b, 2, kCardA)) a_sink = !app_in(b, 0);
        }
        CHECK(b_sink);
        CHECK(a_sink);
        CHECK(o.n.ps_comp == 0);
    }
}

// ---- the model check: one queue chained by a binary, as vkd3d-proton (every call waits for the previous call's signal) --------------------
namespace {
using Clock = std::vector<uint64_t>;
void join(Clock& a, const Clock& b) {
    if (a.size() < b.size()) a.resize(b.size(), 0);
    for (size_t i = 0; i < b.size(); ++i) a[i] = std::max(a[i], b[i]);
}
bool covers_card(const Clock& have, const Clock& need, int card) {
    for (size_t i = static_cast<size_t>(card); i < need.size(); i += 2)
        if ((i < have.size() ? have[i] : 0) < need[i]) return false;
    return true;
}
uint64_t at(const Clock& c, size_t i) { return i < c.size() ? c[i] : 0; }
enum class Form { Merged, Card, Wrong, NoComp, NoLearnPresent };
struct ModelOut {
    int lost = 0, checked = 0, card_sigs = 0, merged_sigs = 0, consumed_card = 0, cross_b_app = 0, cross_b_lane = 0, b_consumers = 0;
    int presents = 0, present_early = 0;
};
// Two queues: q0 is chained by binary 1 (vkd3d's chaining semaphore); q1 runs other work and every few calls waits on q0's timeline value
// (its own lanes rewrite it, W1). The application's obligation for a card's batch is the MERGED clock of every wait it inherited on its queue;
// the driver's wait is what the signal carried: the merged clock, or (card) card B's lane alone, or (the control) card A's.
// A cross-card wait of card B: a batch that runs on card B joins a clock with card A's lane of q0 beyond what card B had observed.
ModelOut model(uint32_t seed, Form form, bool percard) {
    std::mt19937 rng(seed);
    ModelOut out;
    constexpr int kQ = 2;
    for (int seq = 0; seq < 200; ++seq) {
        SyncOpts opts;
        opts.both_percard = percard;
        opts.ps_nocomp = form == Form::NoComp;
        std::vector<Clock> lane(2 * kQ, Clock(2 * kQ, 0));
        std::map<std::pair<int, uint64_t>, Clock> shadow_sig;
        uint64_t shadow_top[2 * kQ] = {};
        QState qs[kQ];
        for (int q = 0; q < kQ; ++q) qs[q].idx = static_cast<uint32_t>(q);
        SemBook book;
        ChainSems chain;
        bool pend = false;
        Clock chain_merged, chain_sent;
        bool chain_src_a = true;
        Clock oblig[kQ][2];
        std::map<uint64_t, Clock> tl0;  // q0's timeline values (merged clocks)
        uint64_t tl0_top = 0;
        for (int step = 0; step < 60; ++step) {
            const int q = rng() % 4 == 0 ? 1 : 0;
            const uint64_t frame = static_cast<uint64_t>(step / 6);
            std::vector<CbIn> cbs;
            const int ncb = 1 + static_cast<int>(rng() % 3);
            for (int i = 0; i < ncb; ++i) {
                const int k = static_cast<int>(rng() % 5);
                if (k == 0) cbs.push_back(both_cb());
                else cbs.push_back(owner_cb(k & 1 ? kCardA : kCardB, k >= 3));
            }
            // the control: the chain binary consumed by a present on card A (never in vkd3d) instead of the next call
            if (form == Form::NoLearnPresent && q == 0 && pend && rng() % 5 == 0) {
                book.take_binary(1);
                ++out.presents;
                if (!covers_card(chain_sent, chain_merged, 0)) ++out.present_early;
                pend = false;
            }
            std::vector<WaitIn> waits;
            std::vector<Clock> wobl, wsent;
            std::vector<bool> wsrc_a;  // the driver's wait includes card A's fence directly (merged, or card A's scope)
            if (q == 0 && pend) {
                std::optional<SigRec> r = book.take_binary(1);
                chain.on_wait(1, r.has_value(), r ? r->q : kHostQ, 0);
                if (r && r->own) ++out.consumed_card;
                waits.push_back(bin_wait(r));
                wobl.push_back(chain_merged);
                wsent.push_back(chain_sent);
                wsrc_a.push_back(chain_src_a);
                pend = false;
            }
            if (q == 1 && tl0_top && rng() % 2) {
                const uint64_t v = 1 + rng() % tl0_top;
                WaitIn w;
                w.timeline = true;
                w.stage = 0x2;
                w.rec = book.find(2, v);
                waits.push_back(w);
                wobl.push_back(tl0.lower_bound(v)->second);
                wsent.push_back(tl0.lower_bound(v)->second);
                wsrc_a.push_back(true);
            }
            SyncOut o = plan_sync(qs[q], plan_batch(cbs, false, false), waits, true, opts, frame);
            forms4(o.b);
            for (const Clock& w : wobl)
                for (int c = 0; c < 2; ++c) join(oblig[q][c], w);
            for (const OBatch& b : o.b) {
                std::vector<int> lanes;
                if ((b.kind == OKind::Empty && !b.d7) || b.card == kCardBoth) lanes = {2 * q, 2 * q + 1};
                else lanes = {2 * q + cidx(b.card)};
                for (const OWait& w : b.waits) {
                    Clock wc;
                    const bool src_a = w.shadow ? w.card == kCardA : static_cast<bool>(wsrc_a[w.app]);
                    if (w.shadow) {
                        const int sl = 2 * static_cast<int>(w.q) + cidx(w.card);
                        REQUIRE(w.value <= shadow_top[sl]);
                        wc = shadow_sig.lower_bound({sl, w.value})->second;
                    } else {
                        wc = wsent[w.app];
                    }
                    for (int l : lanes) {
                        // (the chain's waits: q0's application waits; q1's timeline waits are not the chain)
                        if ((l & 1) && src_a && q == 0 && at(wc, 0) > at(lane[static_cast<size_t>(l)], 0)) ++(w.shadow ? out.cross_b_lane : out.cross_b_app);
                        if ((l & 1) && !w.shadow && q == 0) ++out.b_consumers;
                        join(lane[static_cast<size_t>(l)], wc);
                    }
                }
                if (b.kind != OKind::Empty)
                    for (int l : lanes) {
                        const int c = l & 1;
                        if (b.kind != OKind::Sink && !covers_card(lane[static_cast<size_t>(l)], oblig[q][c], c)) ++out.lost;
                        ++out.checked;
                        lane[static_cast<size_t>(l)][static_cast<size_t>(l)] += 1;
                    }
                for (int c = 0; c < 2; ++c) {
                    if (!b.sig4[c]) continue;
                    const int sl = 2 * q + c;
                    shadow_sig[{sl, b.sig4[c]}] = lane[static_cast<size_t>(sl)];
                    shadow_top[sl] = b.sig4[c];
                }
                if (b.app_signals) {
                    Clock m = lane[2 * q];
                    join(m, lane[2 * q + 1]);
                    if (q == 0) {
                        // the chain binary: the layer's decision (pair_submit.cpp plan_call), the driver's clock for what was sent
                        SigRec r = o.rec;
                        CsSigIn in;
                        in.active = form != Form::Merged;
                        in.learned = chain.is_learned(1) || form == Form::NoLearnPresent;
                        in.demoted = chain.is_demoted(1) && form != Form::NoLearnPresent;
                        in.frame = frame;
                        const bool card = cs_decide(in) == CsWhy::Card;
                        if (card) {
                            r.own = kChainCard;
                            r.cs = 1;
                        }
                        (card ? out.card_sigs : out.merged_sigs) += 1;
                        book.binary(1, r);
                        chain_merged = m;
                        chain_sent = !card ? m : form == Form::Wrong ? lane[0] : lane[1];
                        chain_src_a = !card || form == Form::Wrong;
                        pend = true;
                        // and q0's timeline (merged, as vkd3d's queue timeline)
                        book.timeline(2, ++tl0_top, o.rec);
                        tl0[tl0_top] = m;
                    }
                }
            }
        }
    }
    return out;
}
}  // namespace

TEST_CASE("round 22: model check: a chained queue loses no wait on either card; card B's cross-card waits through the chain are gone") {
    for (bool percard : {true, false}) {
        const ModelOut m = model(20261125, Form::Merged, percard);
        const ModelOut c = model(20261125, Form::Card, percard);
        CHECK(m.lost == 0);
        CHECK(c.lost == 0);
        CHECK(m.checked > 5000);
        CHECK(m.card_sigs == 0);
        CHECK(c.card_sigs > 5000);    // after the learning, every chain signal outside Loading
        CHECK(c.merged_sigs > 200);   // unlearned (2 per sequence) and Loading
        CHECK(c.consumed_card > 5000);
        CHECK(m.cross_b_app > 1000);  // merged: card B waits through the chain for card A's share
        CHECK(c.cross_b_app <= c.merged_sigs);      // card: only the merged signals (before learning, Loading) still make card B wait for A
        CHECK(c.cross_b_app < m.cross_b_app / 5);
        if (percard) CHECK(c.cross_b_lane == 0);    // and no lane wait of card A's reaches card B in the default form (with
                                                    // WDB_PAIR_BOTHWAIT=merged the compensation of a both-card consumer does: counted)
        MESSAGE("percard=" << percard << " checked=" << c.checked << " card-scoped=" << c.card_sigs << " merged=" << c.merged_sigs
                           << " card-B cross-card waits through the chain: merged " << m.cross_b_app << " -> card " << c.cross_b_app
                           << " (lane: " << m.cross_b_lane << " -> " << c.cross_b_lane << ")");
    }
}

TEST_CASE("round 22: model check: the controls") {
    for (bool percard : {true, false}) {
        // card A's scope sent while the layer's record says card B: no wait is lost (card B's own order on its queue is the ring's), but
        // card B keeps waiting for card A through the chain: the experiment would not happen
        const ModelOut m = model(20261125, Form::Merged, percard);
        const ModelOut w = model(20261125, Form::Wrong, percard);
        CHECK(w.lost == 0);
        CHECK(w.cross_b_app > m.cross_b_app / 2);
        // no compensating lane wait: on ONE queue nothing is lost either (each card's share of its own queue is its ring's order; the
        // compensation matters only for a consumer on another queue or a card that consumes the binary itself: round 18's model check)
        const ModelOut n = model(20261125, Form::NoComp, percard);
        CHECK(n.lost == 0);
        // every binary card-scoped, and the chain binary sometimes consumed by a present on card A: the present's card is not covered
        const ModelOut p = model(20261125, Form::NoLearnPresent, percard);
        CHECK(p.presents > 100);
        CHECK(p.present_early > 50);
        MESSAGE("percard=" << percard << " wrong: cross " << w.cross_b_app << " (merged " << m.cross_b_app << "); nolearn present: "
                           << p.present_early << " of " << p.presents << " presents not covered");
    }
}
