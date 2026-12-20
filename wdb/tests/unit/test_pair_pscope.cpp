// Pair mode round 18 (src/layer/pair/pair_pscope.h, pair_sync.h; M18-PRESENT-SCOPE.md): WDB_PAIR_PRESENT_SCOPE=merged|owner, the pure
// logic: the knob, the device-level inactive reasons, the learned / demoted present semaphores, the pending owner-scoped records, every
// fallback reason of ps_decide, the plan's shape test (ps_shape), the present's classification and retag (ps_present), the compensating
// lane waits of plan_sync for a GPU consumer of an owner-scoped binary (every placement of a binary), and a randomised model check of the
// shadow plan with owner-scoped binaries (no wait lost on either card; the negative control WDB_TEST_PAIR_PS_NOCOMP loses waits).
#include <doctest/doctest.h>

#include <map>
#include <optional>
#include <random>
#include <string>
#include <vector>

#include "layer/pair/pair_pscope.h"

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
SigRec rec(uint32_t q, uint64_t na, uint64_t nb, uint8_t own = 0, uint64_t frame = 1) {
    SigRec r;
    r.q = q;
    r.n[0] = na;
    r.n[1] = nb;
    r.frame = frame;
    r.own = own;
    return r;
}
WaitIn bin_wait(std::optional<SigRec> r) {
    WaitIn w;
    w.timeline = false;
    w.stage = 0x2;
    w.rec = r;
    return w;
}
SyncOut plan(QState& qs, const std::vector<CbIn>& cbs, const std::vector<WaitIn>& w, bool sig, SyncOpts o = {}) {
    return plan_sync(qs, plan_batch(cbs, false, false), w, sig, o, 7);
}
// the shadow wait of lane `card` on producer queue q in b (nullptr: none)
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
int count_lane(const std::vector<OBatch>& v, uint32_t q, uint8_t card) {
    int n = 0;
    for (const OBatch& b : v)
        for (const OWait& w : b.waits) n += w.shadow && w.q == q && w.card == card;
    return n;
}
}  // namespace

TEST_CASE("round 18: the knob and the device-level reasons it does not act") {
    CHECK(parse_pscope("") == PScope::Merged);
    CHECK(parse_pscope("merged") == PScope::Merged);
    CHECK(parse_pscope("owner") == PScope::Owner);
    CHECK_FALSE(parse_pscope("Owner"));
    CHECK_FALSE(parse_pscope("1"));
    CHECK(std::string(to_string(PScope::Owner)) == "owner");
    PsDevIn d;
    d.knob = PScope::Owner;
    d.paired = d.shadow = d.forms4 = true;
    CHECK(ps_inactive_why(d) == nullptr);  // acts
    PsDevIn x = d;
    x.knob = PScope::Merged;
    CHECK(std::string(ps_inactive_why(x)) == "knob");
    x = d;
    x.paired = false;
    CHECK(std::string(ps_inactive_why(x)) == "pair_off");
    x = d;
    x.dry = true;  // card B idle: a no-op by rule, whatever else holds
    CHECK(std::string(ps_inactive_why(x)) == "dry");
    x = d;
    x.shadow = false;
    CHECK(std::string(ps_inactive_why(x)) == "lean");
    x = d;
    x.forms4 = false;
    CHECK(std::string(ps_inactive_why(x)) == "forms");
    for (size_t i = 0; i < kPsWhyCount; ++i) CHECK(std::string(to_string(static_cast<PsWhy>(i))) != "?");
}

TEST_CASE("round 18: present semaphores: learned at presents, demoted for good at a GPU wait, forgotten with the handle") {
    PresentSems p;
    p.learn(10);
    CHECK(p.is_learned(10));
    CHECK_FALSE(p.demote(11));  // never learned: not a demotion
    CHECK(p.demote(10));
    CHECK_FALSE(p.is_learned(10));
    CHECK(p.is_demoted(10));
    p.learn(10);  // a present waits on it again: it stays merged
    CHECK_FALSE(p.is_learned(10));
    p.forget(10);  // destroyed (or the handle made again): a new semaphore
    CHECK_FALSE(p.is_demoted(10));
    p.learn(10);
    CHECK(p.is_learned(10));
    for (uint64_t s = 100; s < 100 + PresentSems::kMax + 5; ++s) p.learn(s);
    CHECK(p.learned.size() == PresentSems::kMax);
    CHECK(p.full == 6);  // 10 took one place
}

TEST_CASE("round 18: SemBook: owner-scoped binaries pending until consumed, forgotten or signalled again") {
    SemBook b;
    b.binary(1, rec(0, 1, 1, kCardA, 10));
    b.binary(2, rec(0, 1, 1, kCardB, 11));
    b.binary(3, rec(0, 1, 1, 0, 12));  // merged: not pending
    CHECK(b.own_pending(kCardA, 0) == 1);
    CHECK(b.own_pending(kCardB, 0) == 1);
    CHECK(b.own_pending(kCardB, 12) == 0);  // older than the window
    CHECK(b.own_live() == 2);
    CHECK(b.take_binary(1)->own == kCardA);  // the present (or a GPU wait) consumes it
    CHECK(b.own_pending(kCardA, 0) == 0);
    b.binary(2, rec(0, 1, 1, 0, 13));  // signalled again, merged this time
    CHECK(b.own_pending(kCardB, 0) == 0);
    b.binary(4, rec(0, 1, 1, kCardB, 14));
    b.forget(4);  // destroyed / the acquire's
    CHECK(b.own_live() == 0);
    CHECK(b.peek_binary(3)->own == 0);
}

TEST_CASE("round 18: ps_shape: the game's present submit, and the shapes that keep merged") {
    // Cyberpunk's present submit (pipe file, call 68326): an A frame's application batch, three command buffers on A (waits the acquire:
    // a binary without a record, kept on the first batch) and their twins on B; the signal of the present semaphore last
    {
        QState qs;
        SyncOut o = plan(qs, {owner_cb(kCardA, true)}, {bin_wait(std::nullopt)}, true);
        REQUIRE(shape_of(o.b) == "A1~1+,tB1+,Es");
        const PsShape s = ps_shape(o.b, {bin_wait(std::nullopt)}, kCardA);
        CHECK(s.owner_app);
        CHECK_FALSE(s.kept_off);
        forms4(o.b);
        CHECK(shape_of(o.b) == "A1~1^a,tB1^bs");  // the application's signals ride on card B's twin batch: merged covered B's twin
    }
    // the B frame (call 68347): owner B first with the acquire, A's twin last
    {
        QState qs;
        SyncOut o = plan(qs, {owner_cb(kCardB, true)}, {bin_wait(std::nullopt)}, true);
        const PsShape s = ps_shape(o.b, {bin_wait(std::nullopt)}, kCardB);
        CHECK(s.owner_app);
        CHECK_FALSE(s.kept_off);
    }
    // the owner has no command buffer of its own in the signalling batch: shape
    {
        QState qs;
        SyncOut o = plan(qs, {owner_cb(kCardB, true)}, {}, true);
        CHECK_FALSE(ps_shape(o.b, {}, kCardA).owner_app);
        QState q2;
        SyncOut e = plan(q2, {}, {bin_wait(std::nullopt)}, true);  // an application batch without command buffers
        CHECK_FALSE(ps_shape(e.b, {bin_wait(std::nullopt)}, kCardA).owner_app);
    }
    // a kept binary (the acquire) on a batch of the OTHER card: the owner's work would not follow it
    {
        std::vector<OBatch> v(2);
        v[0].kind = OKind::App;
        v[0].card = kCardB;
        v[0].count = 1;
        v[0].waits.push_back(OWait{});  // application wait 0
        v[1].kind = OKind::App;
        v[1].card = kCardA;
        v[1].count = 1;
        v[1].first = 1;
        CHECK(ps_shape(v, {bin_wait(std::nullopt)}, kCardA).kept_off);
        CHECK_FALSE(ps_shape(v, {bin_wait(std::nullopt)}, kCardB).kept_off);
        CHECK_FALSE(ps_shape(v, {bin_wait(rec(0, 1, 1))}, kCardA).kept_off);  // a recorded binary: rewritten per card (W1), fine
        WaitIn tw = bin_wait(std::nullopt);
        tw.timeline = true;  // a kept timeline wait goes to each card reached: fine
        CHECK_FALSE(ps_shape(v, {tw}, kCardA).kept_off);
        v[0].kind = OKind::Empty;  // an empty batch acts on both cards' queues: it reaches the owner
        v[0].card = kCardBoth;
        CHECK_FALSE(ps_shape(v, {bin_wait(std::nullopt)}, kCardA).kept_off);
        v[0].d7 = true;  // ... unless tagged one card (D7)
        v[0].card = kCardB;
        CHECK(ps_shape(v, {bin_wait(std::nullopt)}, kCardA).kept_off);
    }
}

TEST_CASE("round 18: ps_decide: owner only when every condition holds; each fallback reason in its order") {
    PsSigIn ok;
    ok.active = true;
    ok.learned = true;
    ok.frame = 5;
    ok.presenter = true;
    ok.limit_ok = true;
    ok.shape.owner_app = true;
    CHECK(ps_decide(ok) == PsWhy::Owner);
    PsSigIn x = ok;
    x.active = false;
    CHECK(ps_decide(x) == PsWhy::Inactive);
    x = ok;
    x.demoted = true;
    x.learned = false;
    CHECK(ps_decide(x) == PsWhy::Demoted);
    x = ok;
    x.learned = false;
    CHECK(ps_decide(x) == PsWhy::Unlearned);
    x = ok;
    x.frame = 0;
    CHECK(ps_decide(x) == PsWhy::Loading);
    x = ok;
    x.presenter = false;
    CHECK(ps_decide(x) == PsWhy::Thread);
    x = ok;
    x.limit_ok = false;
    CHECK(ps_decide(x) == PsWhy::Limit);
    x = ok;
    x.shape.owner_app = false;
    CHECK(ps_decide(x) == PsWhy::Shape);
    x = ok;
    x.shape.kept_off = true;
    CHECK(ps_decide(x) == PsWhy::Kept);
    x = ok;
    x.pending_other = 1;
    CHECK(ps_decide(x) == PsWhy::Pending);
    // the order: inactive before everything (DRY: a no-op whatever else)
    x = ok;
    x.active = false;
    x.demoted = true;
    x.frame = 0;
    CHECK(ps_decide(x) == PsWhy::Inactive);
    CHECK(ps_scope(kCardA) == VK_PAIR_SIGNAL_SCOPE_CARD_A_WDB);
    CHECK(ps_scope(kCardB) == VK_PAIR_SIGNAL_SCOPE_CARD_B_WDB);
}

TEST_CASE("round 18: ps_present: counted owner / merged with the reason; retag only when nothing covers the planned card") {
    using R = std::optional<SigRec>;
    SigRec own_a = rec(0, 1, 1, kCardA);
    own_a.ps_why = static_cast<uint8_t>(PsWhy::Owner);
    SigRec own_b = rec(0, 1, 1, kCardB);
    SigRec merged = rec(0, 1, 1, 0);
    merged.ps_why = static_cast<uint8_t>(PsWhy::Shape);
    {
        R r[1] = {own_a};
        PsPresentOut o = ps_present(kCardA, true, r, 1);
        CHECK(o.owner);
        CHECK(o.why == PsWhy::Owner);
        CHECK(o.card == kCardA);
        CHECK_FALSE(o.retag);
        CHECK_FALSE(o.uncovered);
    }
    {
        R r[1] = {merged};
        PsPresentOut o = ps_present(kCardA, true, r, 1);
        CHECK_FALSE(o.owner);
        CHECK(o.why == PsWhy::Shape);
        CHECK(o.card == kCardA);
    }
    {
        R r[1] = {rec(0, 1, 1, 0)};  // a merged record without a decision (made with the knob not deciding)
        CHECK(ps_present(kCardA, true, r, 1).why == PsWhy::NoRec);
        R n[1] = {std::nullopt};  // no record at all (a semaphore the layer did not signal)
        PsPresentOut o = ps_present(kCardB, true, n, 1);
        CHECK(o.why == PsWhy::NoRec);
        CHECK(o.card == kCardB);
        CHECK(ps_present(kCardB, true, n, 0).why == PsWhy::NoRec);  // a present without waits
    }
    {
        // another thread presented in between: the planned card is B, the only record covers A alone: retagged to A
        R r[1] = {own_a};
        PsPresentOut o = ps_present(kCardB, true, r, 1);
        CHECK(o.retag);
        CHECK(o.card == kCardA);
        CHECK(o.owner);
        // with a merged record too: B is covered, no retag
        R r2[2] = {own_a, merged};
        o = ps_present(kCardB, true, r2, 2);
        CHECK_FALSE(o.retag);
        CHECK(o.card == kCardB);
        CHECK_FALSE(o.owner);
        // both cards' owner-scoped records: the planned card is covered
        R r3[2] = {own_a, own_b};
        o = ps_present(kCardB, true, r3, 2);
        CHECK_FALSE(o.retag);
        CHECK(o.card == kCardB);
        // a record-less semaphore does not cover anything: still retagged to the card the owner-scoped one names
        R r4[2] = {own_a, std::nullopt};
        o = ps_present(kCardB, true, r4, 2);
        CHECK(o.retag);
        CHECK(o.card == kCardA);
    }
    {
        // pair mode off (the fatal path): never retagged; counted off; an uncovered owner record counted own_off
        R r[1] = {own_a};
        PsPresentOut o = ps_present(kCardB, false, r, 1);
        CHECK_FALSE(o.retag);
        CHECK(o.card == kCardB);
        CHECK(o.why == PsWhy::Off);
        CHECK_FALSE(o.owner);
        CHECK(o.own_off);
        CHECK_FALSE(ps_present(kCardA, false, r, 1).own_off);
    }
}

TEST_CASE("round 18: plan_sync: a GPU consumer of an owner-scoped binary waits for the other card's share too (every placement)") {
    // the producer on queue 0: card A's share at L[0][A] = 2, card B's at L[0][B] = 3
    // (1) owner A + twin B: consumed on the B batch (W2); merged: B waits nothing more; signal covered A only: B waits L[0][B] >= 3
    for (uint8_t own : {uint8_t(0), kCardA, kCardB}) {
        QState qs;
        qs.idx = 1;
        SyncOut o = plan(qs, {owner_cb(kCardA, true)}, {bin_wait(rec(0, 2, 3, own))}, false);
        REQUIRE(o.b.size() == 2);
        CHECK(lane_in(o.b[0], 0, kCardA)->value == 2);  // card A: its own share, as before
        CHECK(app_in(o.b[1], 0));
        if (own == kCardA) {
            REQUIRE(lane_in(o.b[1], 0, kCardB));
            CHECK(lane_in(o.b[1], 0, kCardB)->value == 3);
            CHECK(o.n.ps_comp == 1);
        } else {
            CHECK_FALSE(lane_in(o.b[1], 0, kCardB));  // merged (bit for bit) or the binary covers card B already
            CHECK(o.n.ps_comp == 0);
        }
        CHECK_FALSE(lane_in(o.b[1], 0, kCardA));  // never a cross-card wait on a one-card batch
    }
    // (2) a both-card batch consumes it: the card the signal did not cover waits its own share there
    for (uint8_t own : {kCardA, kCardB}) {
        QState qs;
        qs.idx = 1;
        SyncOut o = plan(qs, {both_cb()}, {bin_wait(rec(0, 2, 3, own))}, false);
        REQUIRE(o.b.size() == 1);
        CHECK(app_in(o.b[0], 0));
        const uint8_t other = other_card(own);
        REQUIRE(lane_in(o.b[0], 0, other));
        CHECK(lane_in(o.b[0], 0, other)->value == (other == kCardA ? 2u : 3u));
        CHECK_FALSE(lane_in(o.b[0], 0, own));
    }
    // (3) card A alone: the card-B sink at the end consumes it
    {
        QState qs;
        qs.idx = 1;
        SyncOut o = plan(qs, {owner_cb(kCardA, false)}, {bin_wait(rec(0, 2, 3, kCardA))}, false);
        REQUIRE(shape_of(o.b) == "A1~1,kB~2+");
        CHECK(lane_in(o.b[1], 0, kCardB)->value == 3);
    }
    // (4) kept (WDB_TEST_PAIR_KEEP_WAITS): on the first batch, card A; the signal covered B only
    {
        QState qs;
        qs.idx = 1;
        SyncOpts so;
        so.keep_waits = true;
        SyncOut o = plan(qs, {owner_cb(kCardA, true)}, {bin_wait(rec(0, 2, 3, kCardB))}, false, so);
        CHECK(app_in(o.b[0], 0));
        CHECK(lane_in(o.b[0], 0, kCardA)->value == 2);
    }
    // (5) an application batch without command buffers (its waits reach both cards' queues): merged waits (WDB_PAIR_BOTHWAIT=merged)
    {
        QState qs;
        qs.idx = 1;
        SyncOut o = plan(qs, {}, {bin_wait(rec(0, 2, 3, kCardA))}, true);
        REQUIRE(!o.b.empty());
        CHECK(app_in(o.b[0], 0));
        CHECK(lane_in(o.b[0], 0, kCardB)->value == 3);
    }
    // (6) the same with the per-card waits (the shadow plan's default): card B's sink consumes it and waits its share; A its own
    {
        QState qs;
        qs.idx = 1;
        SyncOpts so;
        so.both_percard = true;
        SyncOut o = plan(qs, {}, {bin_wait(rec(0, 2, 3, kCardA))}, true, so);
        int b_sinks = 0;
        for (const OBatch& b : o.b)
            if (b.kind == OKind::Sink && b.card == kCardB && app_in(b, 0)) {
                ++b_sinks;
                CHECK(lane_in(b, 0, kCardB)->value == 3);
            }
        CHECK(b_sinks == 1);
    }
    // (7) the per-card waits before a both-card batch: card B's sink before it consumes the binary and waits its share
    {
        QState qs;
        qs.idx = 1;
        SyncOpts so;
        so.both_percard = true;
        SyncOut o = plan(qs, {both_cb()}, {bin_wait(rec(0, 2, 3, kCardA))}, false, so);
        REQUIRE(shape_of(o.b).rfind("kA~1+,kB~2+,X1", 0) == 0);
        CHECK(lane_in(o.b[1], 0, kCardB)->value == 3);
        CHECK(app_in(o.b[1], 0));
    }
    // the controls: WDB_TEST_PAIR_PS_NOCOMP and drop_waits add nothing; a card that ran nothing on the producer queue needs nothing
    {
        QState qs;
        qs.idx = 1;
        SyncOpts so;
        so.ps_nocomp = true;
        SyncOut o = plan(qs, {owner_cb(kCardA, true)}, {bin_wait(rec(0, 2, 3, kCardA))}, false, so);
        CHECK_FALSE(lane_in(o.b[1], 0, kCardB));
        CHECK(o.n.ps_comp == 0);
        QState q2;
        q2.idx = 1;
        o = plan(q2, {owner_cb(kCardA, true)}, {bin_wait(rec(0, 2, 0, kCardA))}, false);
        CHECK(count_lane(o.b, 0, kCardB) == 0);
    }
}

// ---- the model check (as test_pair_sync.cpp's, reduced to the shadow plan with the spec-4 forms) --------------------------------------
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
struct ModelOut {
    int lost = 0, early = 0, checked = 0, own_sigs = 0, own_consumed = 0, comp = 0, present_cover = 0, present_early_other = 0;
};
// Random application batches on three queues through plan_sync + forms4; binary signals owner-scoped at random (round 18): the
// binary's clock is then the lane of its card only, while the APPLICATION's obligation stays the merged clock. A "present" consumes a
// pending binary at random instead of a GPU wait: it must cover its card's lane of the merged clock (the image its card drew).
ModelOut model(uint32_t seed, bool nocomp, bool percard) {
    std::mt19937 rng(seed);
    ModelOut out;
    constexpr int kQ = 3;
    for (int seq = 0; seq < 200; ++seq) {
        SyncOpts opts;
        opts.ps_nocomp = nocomp;
        opts.both_percard = percard;
        std::vector<Clock> lane(2 * kQ, Clock(2 * kQ, 0));
        std::map<std::pair<int, uint64_t>, Clock> shadow_sig;
        uint64_t shadow_top[2 * kQ] = {};
        QState qs[kQ];
        for (int q = 0; q < kQ; ++q) qs[q].idx = static_cast<uint32_t>(q);
        SemBook book;
        bool bin_pending[4] = {};
        Clock bin_merged[4], bin_sent[4];
        uint8_t bin_own[4] = {};
        Clock oblig[kQ][2];
        for (int step = 0; step < 60; ++step) {
            const int q = static_cast<int>(rng() % kQ);
            std::vector<CbIn> cbs;
            const int ncb = static_cast<int>(rng() % 4);
            for (int i = 0; i < ncb; ++i) {
                const int k = static_cast<int>(rng() % 5);
                if (k == 0) cbs.push_back(both_cb());
                else cbs.push_back(owner_cb(k & 1 ? kCardA : kCardB, k >= 3));
            }
            // a present consumes a pending binary (it waits on what the signal sent: it must cover its card's share)
            if (rng() % 4 == 0)
                for (int t = 0; t < 4; ++t)
                    if (bin_pending[t] && bin_own[t]) {
                        const int c = cidx(bin_own[t]);
                        ++out.present_cover;
                        if (!covers_card(bin_sent[t], bin_merged[t], c)) ++out.early;  // the present's card not covered: MUST NOT happen
                        if (!covers_card(bin_sent[t], bin_merged[t], 1 - c)) ++out.present_early_other;  // released before the other card
                        book.take_binary(static_cast<uint64_t>(4 + t));
                        bin_pending[t] = false;
                        break;
                    }
            std::vector<WaitIn> waits;
            std::vector<Clock> wclock;  // the application's obligation (merged)
            std::vector<Clock> wsent;   // what the driver's signal carries
            const int nw = static_cast<int>(rng() % 3);
            for (int j = 0; j < nw; ++j) {
                int s = -1;
                for (int t = 0; t < 4; ++t)
                    if (bin_pending[t] && rng() % 2) s = t;
                if (s < 0) continue;
                std::optional<SigRec> r = book.take_binary(static_cast<uint64_t>(4 + s));
                if (r && r->own) ++out.own_consumed;
                waits.push_back(bin_wait(r));
                wclock.push_back(bin_merged[s]);
                wsent.push_back(bin_sent[s]);
                bin_pending[s] = false;
            }
            const bool sig = rng() % 3 != 0;
            SyncOut o = plan_sync(qs[q], plan_batch(cbs, false, false), waits, sig, opts, 1);
            out.comp += static_cast<int>(o.n.ps_comp);
            forms4(o.b);
            for (const Clock& w : wclock)
                for (int c = 0; c < 2; ++c) join(oblig[q][c], w);
            for (size_t bi = 0; bi < o.b.size(); ++bi) {
                const OBatch& b = o.b[bi];
                std::vector<int> lanes;
                if ((b.kind == OKind::Empty && !b.d7) || b.card == kCardBoth) lanes = {2 * q, 2 * q + 1};
                else lanes = {2 * q + cidx(b.card)};
                for (const OWait& w : b.waits) {
                    Clock wc;
                    if (w.shadow) {
                        const int sl = 2 * static_cast<int>(w.q) + cidx(w.card);
                        if (w.value > shadow_top[sl]) {
                            ++out.early;
                            continue;
                        }
                        wc = shadow_sig.lower_bound({sl, w.value})->second;
                    } else {
                        wc = wsent[w.app];  // the driver waits for what the signal carried (owner-scoped: one card's lane)
                    }
                    for (int l : lanes) join(lane[l], wc);
                }
                if (b.kind != OKind::Empty)
                    for (int l : lanes) {
                        const int c = l & 1;
                        if (b.kind != OKind::Sink && !covers_card(lane[l], oblig[q][c], c)) ++out.lost;
                        ++out.checked;
                        lane[l][static_cast<size_t>(l)] += 1;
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
                    const int t = static_cast<int>(rng() % 4);
                    if (!bin_pending[t]) {
                        SigRec r = o.rec;
                        const int pick = static_cast<int>(rng() % 3);  // merged, A, B
                        r.own = pick == 0 ? 0 : pick == 1 ? kCardA : kCardB;
                        book.binary(static_cast<uint64_t>(4 + t), r);
                        bin_merged[t] = m;
                        bin_sent[t] = r.own ? lane[static_cast<size_t>(2 * q + cidx(r.own))] : m;
                        bin_own[t] = r.own;
                        bin_pending[t] = true;
                        out.own_sigs += r.own != 0;
                    }
                }
            }
        }
    }
    return out;
}
}  // namespace

TEST_CASE("round 18: model check: owner-scoped binaries consumed by GPU waits lose no wait on either card; presents cover their card") {
    for (bool percard : {false, true}) {
        const ModelOut m = model(20261125, false, percard);
        CHECK(m.lost == 0);
        CHECK(m.early == 0);
        CHECK(m.checked > 5000);
        CHECK(m.own_sigs > 500);
        CHECK(m.own_consumed > 200);
        CHECK(m.comp > 100);
        CHECK(m.present_cover > 100);
        CHECK(m.present_early_other > 10);  // the point of the knob: some presents are released before the other card's share is done
        MESSAGE("percard=" << percard << " checked=" << m.checked << " owner-scoped signals=" << m.own_sigs << " consumed by GPU waits="
                           << m.own_consumed << " lane waits added=" << m.comp << " presents=" << m.present_cover
                           << " released before the other card=" << m.present_early_other);
    }
    // the negative control: without the compensating lane waits a GPU consumer misses the other card's share
    for (bool percard : {false, true}) {
        const ModelOut c = model(20261125, true, percard);
        CHECK(c.lost > 10);
        CHECK(c.comp == 0);
        MESSAGE("negative control (WDB_TEST_PAIR_PS_NOCOMP) percard=" << percard << ": lost waits " << c.lost);
    }
}
