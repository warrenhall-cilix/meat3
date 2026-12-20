// AFR Stage 2b P6 pure logic (src/layer/mirror/afr_dep_logic.h): currency and layouts from event logs, attachment
// events, the transfer decision, the copy-in claim protocol and joins, the bridge's timeline book and job queue, fence
// tickets, lifetimes, the slot table and copy plans.
#include <doctest/doctest.h>

#include <atomic>
#include <map>
#include <thread>
#include <vector>

#include "layer/mirror/afr_dep_logic.h"

using namespace wdb::mirror::afr::dep;

namespace {
ImageDesc img(VkFormat f, uint32_t w, uint32_t h, uint32_t mips = 1, uint32_t layers = 1) {
    ImageDesc d;
    d.format = static_cast<uint32_t>(f);
    d.w = w;
    d.h = h;
    d.mips = mips;
    d.layers = layers;
    d.usage = 0x13;
    return d;
}
DepEv ev(uint8_t kind, uint8_t flags, uint32_t layout = 0, uint16_t slot = 1, uint16_t gen = 0) { return DepEv{slot, gen, kind, flags, 0, layout}; }
// One command buffer run with the given exec bits against a single image.
void run(Currency& s, const std::vector<DepEv>& log, uint8_t exec, uint64_t frame = 0, uint64_t queue = 0x10) {
    ApplyStats st;
    SubmitCtx ctx{queue, 0, frame, 1};
    apply_log(log.data(), log.size(), exec, ctx, [&](uint16_t, uint16_t) { return &s; }, [](uint16_t) {}, st);
}
constexpr uint8_t kOwnerA = kExecAFull | kExecBXfer;  // an A-owned frame's render command buffer under D4
constexpr uint8_t kOwnerB = kExecBFull | kExecAXfer;
}  // namespace

TEST_CASE("dep: which device executed an event") {
    CHECK(executed_by(kExecAFull, 0) == kDevA);
    CHECK(executed_by(kExecAFull, kRender) == kDevA);
    CHECK(executed_by(kExecAXfer, 0) == kDevA);
    CHECK(executed_by(kExecAXfer, kRender) == 0);
    CHECK(executed_by(kOwnerA, kRender) == kDevA);
    CHECK(executed_by(kOwnerA, 0) == kDevBoth);
    CHECK(executed_by(kOwnerB, kRender) == kDevB);
    CHECK(executed_by(kExecAFull | kExecBFull, kRender) == kDevBoth);
    CHECK(executed_by(0, 0) == 0);
    CHECK(dev_bit(0) == kDevA);
    CHECK(dev_bit(1) == kDevB);
    CHECK(std::string(dev_mask_name(kDevBoth)) == "both");
    CHECK(std::string(dev_mask_name(0)) == "none");
}

TEST_CASE("dep: currency rules C1 C2 C3, every cur x exec x full") {
    for (uint8_t cur = 0; cur < 4; ++cur) {
        for (uint8_t exec = 0; exec < 4; ++exec) {
            for (int full = 0; full < 2; ++full) {
                const WriteResult r = apply_write(cur, exec, exec, full != 0);
                CAPTURE(cur);
                CAPTURE(exec);
                CAPTURE(full);
                if (!exec) {
                    CHECK(r.cur == cur);
                    CHECK(!r.diverged);
                    CHECK(!r.partial_on_stale);
                    continue;
                }
                const uint8_t want = full ? exec : static_cast<uint8_t>(exec & cur);
                CHECK(r.cur == want);
                CHECK(r.diverged == (want == 0));
                CHECK(r.partial_on_stale == (!full && (exec & ~cur & 3) != 0));
            }
            CHECK(apply_discard(cur, exec) == (exec ? kDevBoth : cur));
        }
    }
    // Spelled out: A writes part of an image that only B holds: nobody holds the newest content.
    CHECK(apply_write(kDevB, kDevA, kDevA, false).diverged);
    // A full write by A while B's source copy was stale: only A holds the result.
    CHECK(apply_write(kDevBoth, kDevBoth, kDevA, true).cur == kDevA);
    // A full write executed nowhere with a current source changes nothing.
    CHECK(apply_write(kDevB, 0, 0, true).cur == kDevB);
}

TEST_CASE("dep: layouts, logical and per device") {
    Currency s;
    // A whole-image barrier in an A-owned render command buffer (barriers are xfer class: both execute it).
    run(s, {ev(kEvLayout, kWhole, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL)}, kOwnerA);
    CHECK(s.layout_log == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    CHECK(s.layout_dev[0] == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    CHECK(s.layout_dev[1] == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    // A render pass final layout (kRender): only the full variant's device moves (spec objection O3).
    run(s, {ev(kEvLayout, kWhole | kRender, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL)}, kOwnerA);
    CHECK(s.layout_log == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    CHECK(s.layout_dev[0] == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    CHECK(s.layout_dev[1] == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    // A partial barrier: mixed until the next whole-image one.
    run(s, {ev(kEvLayout, 0, VK_IMAGE_LAYOUT_GENERAL)}, kOwnerB);
    CHECK(s.mixed_dev[0]);
    CHECK(s.mixed_dev[1]);
    CHECK(s.mixed_log);
    CHECK(s.layout_log == VK_IMAGE_LAYOUT_GENERAL);
    run(s, {ev(kEvLayout, kWhole, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)}, kOwnerB);
    CHECK(!s.mixed_dev[0]);
    CHECK(!s.mixed_dev[1]);
    CHECK(!s.mixed_log);
    // A partial barrier naming the layout a device already has does not make it mixed.
    run(s, {ev(kEvLayout, 0, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)}, kExecAFull);
    CHECK(!s.mixed_dev[0]);
    CHECK(!s.mixed_log);
    // Layout events change no currency and no version.
    CHECK(s.cur == kDevBoth);
    CHECK(s.ver == 0);
}

TEST_CASE("dep: afr_accum under pattern ab, with and without the transfer") {
    // Frame k: (k == 0) reset: UNDEFINED -> TRANSFER_DST (discard), full clear, -> COLOR; then a partial render write
    // (additive blend, loadOp LOAD); then -> TRANSFER_SRC. One command buffer per frame.
    const std::vector<DepEv> reset = {ev(kEvLayout, kWhole, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL), ev(kEvDiscard, 0),
                                      ev(kEvWrite, kFull), ev(kEvLayout, kWhole, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL)};
    const std::vector<DepEv> accum = {ev(kEvWrite, kRender), ev(kEvLayout, kWhole, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL)};
    auto frame = [&](Currency& s, uint64_t k, bool b_owner) {
        std::vector<DepEv> log = k == 0 ? reset : std::vector<DepEv>{ev(kEvLayout, kWhole, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL)};
        log.insert(log.end(), accum.begin(), accum.end());
        run(s, log, b_owner ? kOwnerB : kOwnerA, k);
    };
    SUBCASE("no profile: B's first frame diverges") {
        Currency s;
        frame(s, 0, false);
        CHECK(s.cur == kDevA);
        CHECK(s.wrote_in_frame == kDevBoth);  // the reset ran on both, the blend on A
        CHECK(s.undefined == false);
        frame(s, 1, true);
        CHECK(s.cur == 0);
        CHECK(s.diverged == 1);
        CHECK(s.partial_on_stale == 1);
        CHECK(s.diverged_logged);
    }
    SUBCASE("transfer at every present keeps both current at frame start") {
        Currency s;
        for (uint64_t k = 0; k < 8; ++k) {
            const bool b = k % 2 == 1;
            frame(s, k, b);
            const uint8_t owner = b ? kDevB : kDevA;
            CHECK(s.cur == owner);
            const SchedOut o = decide({s.cur, owner, static_cast<uint8_t>(kDevBoth & ~owner), Policy::Transfer, When::Written, true, true});
            REQUIRE(o.kind == SchedOut::Transfer);
            CHECK(o.to == (kDevBoth & ~owner));
            CHECK(transfer_skip(s, b ? 1 : 0, false, false) == nullptr);
            // The reader's prelude copies it in and claims currency.
            PendingIn p;
            reserve_pending(p, k + 1, k + 1, owner, 0, k + 1, s.ver);
            REQUIRE(promote_pending(p, k + 1));
            REQUIRE(claimable(p, k + 1, true, 0, 0));
            const PendingIn c = claim(p, s);
            CHECK(finish_copyin(p, c, true, true, s, b ? 0 : 1));
            CHECK(s.cur == kDevBoth);
            CHECK(p.st == PendingIn::St::None);
            // The copy-in leaves the reader in the logical layout.
            CHECK(s.layout_dev[b ? 0 : 1] == s.layout_log);
        }
        CHECK(s.diverged == 0);
    }
}

TEST_CASE("dep: sources, discards, dead slots and per-queue bookkeeping") {
    Currency src, dst;
    src.cur = kDevA;  // the copy's source is only current on A
    std::map<uint16_t, Currency*> slots{{1, &dst}, {2, &src}};
    DepEv cp = ev(kEvWrite, kFull | kHasSrc, 5 /* src gen */, 1, 0);
    cp.src_slot = 2;
    ApplyStats st;
    std::vector<uint16_t> diverged;
    auto lookup = [&](uint16_t slot, uint16_t gen) -> Currency* {
        auto it = slots.find(slot);
        if (it == slots.end()) return nullptr;
        if (slot == 2 && gen != 5) return nullptr;
        if (slot == 1 && gen != 0) return nullptr;
        return it->second;
    };
    const DepEv stale_gen = ev(kEvWrite, kFull, 0, 1, 9);
    const DepEv logv[] = {cp, stale_gen};
    apply_log(logv, 2, kExecAFull | kExecBFull, SubmitCtx{0x77, 2, 3, 41}, lookup, [&](uint16_t s) { diverged.push_back(s); }, st);
    CHECK(dst.cur == kDevA);  // C1 with source gating
    CHECK(st.dead == 1);
    CHECK(st.writes == 1);
    CHECK(dst.last_q == 0x77);
    CHECK(dst.last_family == 2);
    CHECK(dst.write_frame == 3);
    CHECK(dst.last_use_q[0] == 0x77);
    CHECK(dst.last_use_q[1] == 0x77);
    CHECK(dst.last_use_serial[1] == 41);
    CHECK(diverged.empty());
    // An untracked (dead) source is taken as current everywhere.
    slots.erase(2);
    Currency d2;
    slots[1] = &d2;
    d2.cur = kDevB;
    apply_log(&cp, 1, kExecAFull | kExecBFull, SubmitCtx{}, lookup, [&](uint16_t s) { diverged.push_back(s); }, st);
    CHECK(d2.cur == kDevBoth);
    // A partial write on B of an image only A holds: diverged, reported once.
    Currency d3;
    d3.cur = kDevA;
    slots[1] = &d3;
    const DepEv pw = ev(kEvPossibleWrite, kRender);
    apply_log(&pw, 1, kOwnerB, SubmitCtx{}, lookup, [&](uint16_t s) { diverged.push_back(s); }, st);
    apply_log(&pw, 1, kOwnerB, SubmitCtx{}, lookup, [&](uint16_t s) { diverged.push_back(s); }, st);
    CHECK(diverged == std::vector<uint16_t>{1});
    CHECK(d3.diverged == 2);
    CHECK(d3.possible_writes == 2);
    CHECK(d3.writes == 0);
    // A discard (critique 8) marks the image undefined until the next full write, and makes it current everywhere.
    run(d3, {ev(kEvDiscard, kRender)}, kOwnerA, 9);
    CHECK(d3.cur == kDevBoth);
    CHECK(d3.undefined);
    CHECK(d3.undefined_since == 9);
    run(d3, {ev(kEvWrite, kRender)}, kOwnerA, 10);
    CHECK(d3.undefined);  // a partial write keeps it undefined
    run(d3, {ev(kEvWrite, kRender | kFull)}, kOwnerA, 11);
    CHECK(!d3.undefined);
    // A render write executed by nobody (xfer variants only) applies nothing.
    Currency d4;
    run(d4, {ev(kEvWrite, kRender)}, kExecAXfer | kExecBXfer);
    CHECK(d4.ver == 0);
    CHECK(d4.writes == 0);
    // wrote_in_frame restarts with every frame.
    run(d4, {ev(kEvWrite, kFull)}, kExecAFull, 1);
    CHECK(d4.wrote_in_frame == kDevA);
    run(d4, {ev(kEvWrite, kFull)}, kExecBFull, 1);
    CHECK(d4.wrote_in_frame == kDevBoth);
    run(d4, {ev(kEvWrite, kFull)}, kExecBFull, 2);
    CHECK(d4.wrote_in_frame == kDevB);
}

TEST_CASE("dep: render-scope attachment events") {
    DepEv out[3];
    const AspectOps none;
    auto colour = [](uint32_t load, uint32_t store) { return AspectOps{true, load, store}; };
    // LOAD + STORE: a partial write (read-modify-write), then the final layout.
    uint32_t n = attachment_events(colour(VK_ATTACHMENT_LOAD_OP_LOAD, VK_ATTACHMENT_STORE_OP_STORE), none, false, true, true,
                                   VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, true, 4, 2, out);
    REQUIRE(n == 2);
    CHECK(out[0].kind == kEvWrite);
    CHECK(out[0].flags == kRender);
    CHECK(out[0].slot == 4);
    CHECK(out[0].gen == 2);
    CHECK(out[1].kind == kEvLayout);
    CHECK(out[1].flags == (kRender | kWhole));
    CHECK(out[1].layout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    // CLEAR + STORE over the whole image: full. Not covering: partial.
    n = attachment_events(colour(VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE), none, false, true, false, 0, true, 1, 0, out);
    REQUIRE(n == 1);
    CHECK(out[0].flags == (kRender | kFull));
    n = attachment_events(colour(VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_STORE), none, false, false, false, 0, true, 1, 0, out);
    CHECK(out[0].flags == kRender);
    // storeOp DONT_CARE (vkcube's depth): a discard, never a write (critique 8).
    n = attachment_events(colour(VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_DONT_CARE), none, false, true, false, 0, true, 1, 0, out);
    REQUIRE(n == 1);
    CHECK(out[0].kind == kEvDiscard);
    // ... over part of the image: a possible write (part became undefined).
    n = attachment_events(colour(VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_DONT_CARE), none, false, false, false, 0, false, 1, 0, out);
    REQUIRE(n == 1);
    CHECK(out[0].kind == kEvPossibleWrite);
    // storeOp NONE after LOAD (or loadOp NONE): nothing (a read-only attachment).
    n = attachment_events(colour(VK_ATTACHMENT_LOAD_OP_LOAD, VK_ATTACHMENT_STORE_OP_NONE), none, false, true, false, 0, true, 1, 0, out);
    CHECK(n == 0);
    n = attachment_events(colour(VK_ATTACHMENT_LOAD_OP_NONE_KHR, VK_ATTACHMENT_STORE_OP_NONE), none, false, true, false, 0, true, 1, 0, out);
    CHECK(n == 0);
    // storeOp NONE after CLEAR or DONT_CARE (a depth pre-pass whose result is not kept): the load wrote, so the
    // contents are undefined afterwards, as for DONT_CARE.
    n = attachment_events(colour(VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_NONE), none, false, true, false, 0, true, 1, 0, out);
    REQUIRE(n == 1);
    CHECK(out[0].kind == kEvDiscard);
    n = attachment_events(colour(VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_NONE), none, false, false, false, 0, true, 1, 0, out);
    REQUIRE(n == 1);
    CHECK(out[0].kind == kEvPossibleWrite);
    CHECK(out[0].flags == (kRender | kSomeUndef));
    // Render pass with initialLayout UNDEFINED: discard first.
    n = attachment_events(colour(VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_STORE), none, true, true, true,
                          VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, true, 1, 0, out);
    REQUIRE(n == 3);
    CHECK(out[0].kind == kEvDiscard);
    CHECK(out[1].kind == kEvWrite);
    CHECK(out[2].kind == kEvLayout);
    // Depth-stencil: depth cleared and stored, stencil loaded and stored: partial. Stencil DONT_CARE store: full.
    const AspectOps dclr{true, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE};
    n = attachment_events(dclr, AspectOps{true, VK_ATTACHMENT_LOAD_OP_LOAD, VK_ATTACHMENT_STORE_OP_STORE}, false, true, false, 0, true, 1, 0, out);
    CHECK(out[0].flags == kRender);
    // Depth stored, stencil DONT_CARE: a full write of depth with the stencil undefined. Currency follows the depth;
    // the audit must skip the image (undefined): comparing the stencil would report differences that are not real.
    n = attachment_events(dclr, AspectOps{true, VK_ATTACHMENT_LOAD_OP_LOAD, VK_ATTACHMENT_STORE_OP_DONT_CARE}, false, true, false, 0, true, 1, 0, out);
    REQUIRE(n == 1);
    CHECK(out[0].kind == kEvWrite);
    CHECK(out[0].flags == (kRender | kFull | kSomeUndef));
    {
        Currency s;
        s.cur = kDevB;
        run(s, {out[0]}, kOwnerA, 7);
        CHECK(s.cur == kDevA);
        CHECK(s.undefined);
        CHECK(s.undefined_since == 7);
        // A later full write that leaves nothing undefined makes it defined again.
        run(s, {ev(kEvWrite, kFull)}, kExecAFull, 8);
        CHECK(!s.undefined);
    }
    // Depth NONE after CLEAR next to a stored stencil: the same.
    n = attachment_events(AspectOps{true, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_NONE}, dclr, false, true, false, 0, true, 1, 0, out);
    REQUIRE(n == 1);
    CHECK(out[0].flags == (kRender | kFull | kSomeUndef));
    // Both aspects DONT_CARE: a discard.
    n = attachment_events(AspectOps{true, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_DONT_CARE},
                          AspectOps{true, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_DONT_CARE}, false, true, false, 0, true, 1, 0, out);
    REQUIRE(n == 1);
    CHECK(out[0].kind == kEvDiscard);
}

TEST_CASE("dep: the end-of-frame decision") {
    auto d = [](uint8_t cur, uint8_t owner, uint8_t next, Policy p = Policy::Transfer, When w = When::Written, bool copyable = true, bool rendered = true) {
        return decide({cur, owner, next, p, w, copyable, rendered});
    };
    // ab: A wrote, B renders next.
    CHECK(d(kDevA, kDevA, kDevB).kind == SchedOut::Transfer);
    CHECK(d(kDevA, kDevA, kDevB).to == kDevB);
    // aab, A -> A: no transfer (the reader is the writer).
    CHECK(d(kDevA, kDevA, kDevA).kind == SchedOut::None);
    // "a" or "b" patterns: same.
    CHECK(d(kDevB, kDevB, kDevB).kind == SchedOut::None);
    // Already current on both.
    CHECK(d(kDevBoth, kDevA, kDevB).kind == SchedOut::None);
    // Staleness, not the write, drives it: A did not render in f but only A holds the image, B renders next.
    CHECK(d(kDevA, kDevA, kDevB, Policy::Transfer, When::Written, true, false).kind == SchedOut::Transfer);
    // Next frame an audit / AFR off / exec=both: both execute next, the stale one gets it (heals).
    CHECK(d(kDevA, kDevA, kDevBoth).kind == SchedOut::Transfer);
    CHECK(d(kDevA, kDevA, kDevBoth).to == kDevB);
    // Diverged, uncopyable, not on the writer, not a transfer image.
    CHECK(d(0, kDevA, kDevB).kind == SchedOut::Diverged);
    CHECK(d(kDevA, kDevA, kDevB, Policy::Transfer, When::Written, false).kind == SchedOut::Uncopyable);
    CHECK(d(kDevB, kDevA, kDevA).kind == SchedOut::NotOnWriter);
    CHECK(d(kDevA, kDevA, kDevB, Policy::Tolerate).kind == SchedOut::None);
    CHECK(d(kDevA, kDevA, kDevB, Policy::None).kind == SchedOut::None);
    // when=always: an invisible write by the owner when it rendered. Current on both -> only the owner.
    SchedOut o = d(kDevBoth, kDevA, kDevB, Policy::Transfer, When::Always);
    CHECK(o.kind == SchedOut::Transfer);
    CHECK(o.cur_after_always == kDevA);
    // ... not when the owner rendered nothing.
    o = d(kDevBoth, kDevA, kDevB, Policy::Transfer, When::Always, true, false);
    CHECK(o.kind == SchedOut::None);
    CHECK(o.cur_after_always == kDevBoth);
    // ... an invisible write by a stale owner diverges.
    CHECK(d(kDevB, kDevA, kDevB, Policy::Transfer, When::Always).kind == SchedOut::Diverged);
    CHECK(std::string(to_string(SchedOut::NotOnWriter)) == "not_on_writer");

    Currency s;
    s.layout_dev[0] = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    s.layout_dev[1] = VK_IMAGE_LAYOUT_UNDEFINED;
    s.last_family = 0;
    CHECK(transfer_skip(s, 0, true, false) == nullptr);
    CHECK(std::string(transfer_skip(s, 1, false, false)) == "layout");
    s.mixed_dev[0] = true;
    CHECK(std::string(transfer_skip(s, 0, false, false)) == "layout");
    s.mixed_dev[0] = false;
    s.last_family = UINT32_MAX;
    CHECK(std::string(transfer_skip(s, 0, true, false)) == "family");
    CHECK(transfer_skip(s, 0, false, false) == nullptr);
    CHECK(std::string(transfer_skip(s, 0, false, true)) == "pending");
    s.layout_dev[0] = VK_IMAGE_LAYOUT_PREINITIALIZED;
    CHECK(std::string(transfer_skip(s, 0, false, false)) == "layout");
}

TEST_CASE("dep: audit frames and the single audit decision") {
    CHECK(!is_audit_frame(0, 0));
    CHECK(!is_audit_frame(8, 0));
    CHECK(!is_audit_frame(0, 8));
    CHECK(is_audit_frame(8, 8));
    CHECK(!is_audit_frame(9, 8));
    CHECK(is_audit_frame(16, 8));
    CHECK(is_audit_frame(1, 1));
    CHECK(is_audit_frame(2, 1));
    CHECK(decide_audit(8, 8, true, false).audit);
    CHECK(!decide_audit(8, 8, false, false).audit);
    CHECK(!decide_audit(8, 8, false, false).skipped_busy);
    CHECK(!decide_audit(8, 8, true, true).audit);
    CHECK(decide_audit(8, 8, true, true).skipped_busy);
    CHECK(!decide_audit(9, 8, true, true).skipped_busy);
}

TEST_CASE("dep: pending copy-ins are reserved, promoted, claimed once, finished") {
    Currency s;
    s.cur = kDevA;
    s.ver = 7;
    s.layout_log = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    PendingIn p;
    CHECK(!reserve_pending(p, 1, 10, 0, 0, 5, s.ver));
    CHECK(p.st == PendingIn::St::Reserved);
    // Nothing can claim a reserved entry: no GPU wait may name a value whose job is not in the ring yet.
    CHECK(!claimable(p, 5, true, 0, 0));
    CHECK(promote_pending(p, 1));
    CHECK(!claimable(p, 4, true, 0, 0));  // not before its frame
    CHECK(claimable(p, 5, true, 0, 0));
    CHECK(!claimable(p, 5, false, 1, 0));  // EXCLUSIVE: only on the image's family
    CHECK(claimable(p, 5, false, 0, 0));
    const PendingIn c = claim(p, s);
    CHECK(p.st == PendingIn::St::Issuing);
    CHECK(!claimable(p, 5, true, 0, 0));  // the second thread sees it claimed
    CHECK(finish_copyin(p, c, true, true, s, 1));
    CHECK(s.cur == kDevBoth);
    CHECK(s.layout_dev[1] == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    CHECK(p.st == PendingIn::St::None);

    SUBCASE("superseded and reverted") {
        PendingIn q;
        reserve_pending(q, 1, 10, 0, 0, 5, 1);
        promote_pending(q, 1);
        CHECK(reserve_pending(q, 2, 11, 0, 1, 6, 1));  // superseded: its own job still signals 10
        CHECK(!promote_pending(q, 1));
        revert_pending(q, 1);  // stale id: no effect
        CHECK(q.st == PendingIn::St::Reserved);
        revert_pending(q, 2);
        CHECK(q.st == PendingIn::St::None);
    }
    SUBCASE("a copy-in of an outdated version claims nothing") {
        Currency t;
        t.cur = kDevA;
        t.ver = 3;
        PendingIn q;
        reserve_pending(q, 4, 1, 0, 0, 0, t.ver);
        promote_pending(q, 4);
        const PendingIn cq = claim(q, t);
        ++t.ver;  // another write was applied after the transfer was scheduled
        CHECK(!finish_copyin(q, cq, true, true, t, 1));
        CHECK(t.cur == kDevA);
        CHECK(q.st == PendingIn::St::None);
    }
    SUBCASE("a failed or dead copy-in claims nothing") {
        Currency t;
        t.cur = kDevA;
        PendingIn q;
        reserve_pending(q, 4, 1, 0, 0, 0, 0);
        promote_pending(q, 4);
        PendingIn cq = claim(q, t);
        CHECK(!finish_copyin(q, cq, false, true, t, 1));
        reserve_pending(q, 5, 2, 0, 0, 0, 0);
        promote_pending(q, 5);
        cq = claim(q, t);
        CHECK(!finish_copyin(q, cq, true, false, t, 1));
        CHECK(t.cur == kDevA);
    }
    SUBCASE("a newer reservation during the issue survives the finish") {
        Currency t;
        PendingIn q;
        reserve_pending(q, 4, 1, 0, 0, 0, 0);
        promote_pending(q, 4);
        const PendingIn cq = claim(q, t);
        reserve_pending(q, 5, 2, 0, 1, 1, 0);
        finish_copyin(q, cq, true, true, t, 1);
        CHECK(q.st == PendingIn::St::Reserved);
        CHECK(q.job == 5);
    }
    SUBCASE("bridge failures (critique 3)") {
        Currency t;
        t.cur = kDevBoth;
        t.ver = 5;
        PendingIn q;
        reserve_pending(q, 9, 1, 0, 0, 0, 5);
        promote_pending(q, 9);
        CHECK(bridge_failed(q, 9, 5, t, 1) == FailMark::Dropped);  // not issued: never copied
        CHECK(q.st == PendingIn::St::None);
        CHECK(t.cur == kDevBoth);
        // Issued (claimed) before the failure: the reader copied garbage.
        reserve_pending(q, 10, 2, 0, 0, 0, 5);
        promote_pending(q, 10);
        const PendingIn cq = claim(q, t);
        finish_copyin(q, cq, true, true, t, 1);
        CHECK(bridge_failed(q, 10, 5, t, 1) == FailMark::Cleared);
        CHECK(t.cur == kDevA);
        // ... unless a later write was applied since: then the bit belongs to that write.
        t.cur = kDevBoth;
        t.ver = 6;
        CHECK(bridge_failed(q, 10, 5, t, 1) == FailMark::Kept);
        CHECK(t.cur == kDevBoth);
    }
    SUBCASE("a bridge failure while the copy-in is being issued poisons it") {
        // Claim, then the bridge fails the job (its value is still completed, so the prelude's wait passes and the
        // copy-in copies garbage), then the claimer finishes: the reader must not become current.
        Currency t;
        t.cur = kDevA;
        t.ver = 5;
        PendingIn q;
        reserve_pending(q, 10, 2, 0, 0, 0, 5);
        promote_pending(q, 10);
        const PendingIn cq = claim(q, t);
        CHECK(bridge_failed(q, 10, 5, t, 1) == FailMark::Poisoned);
        CHECK(std::string(to_string(FailMark::Poisoned)) == "poisoned");
        CHECK(t.cur == kDevA);
        CHECK(!finish_copyin(q, cq, true, true, t, 1));
        CHECK(t.cur == kDevA);
        CHECK(q.st == PendingIn::St::None);
        CHECK(q.issuing == 0);
        CHECK(!q.issuing_failed);
        // The barriers did run: B's layout follows them although its content is stale.
        CHECK(t.layout_dev[1] == t.layout_log);
    }
    SUBCASE("a failure of the claimed job reaches the claimer after a newer reservation") {
        Currency t;
        t.cur = kDevA;
        t.ver = 5;
        PendingIn q;
        reserve_pending(q, 10, 2, 0, 0, 0, 5);
        promote_pending(q, 10);
        const PendingIn cq = claim(q, t);
        CHECK(!reserve_pending(q, 11, 3, 0, 0, 1, 5));  // the next present: job 11 replaces nothing pending
        CHECK(promote_pending(q, 11));
        CHECK(q.issuing == 10);
        CHECK(!claimable(q, 1, true, 0, 0));  // job 10 still being issued: two copy-ins would be unordered
        CHECK(bridge_failed(q, 10, 5, t, 1) == FailMark::Poisoned);
        CHECK(q.st == PendingIn::St::Pending);  // job 11 untouched
        CHECK(!finish_copyin(q, cq, true, true, t, 1));
        CHECK(t.cur == kDevA);
        CHECK(q.st == PendingIn::St::Pending);
        CHECK(q.job == 11);
        CHECK(claimable(q, 1, true, 0, 0));
        // Job 11 itself then fails before anyone claims it: dropped.
        CHECK(bridge_failed(q, 11, 5, t, 1) == FailMark::Dropped);
        CHECK(q.st == PendingIn::St::None);
    }
    SUBCASE("a failure of a pending job while another is issued drops only the pending one") {
        Currency t;
        t.ver = 1;
        PendingIn q;
        reserve_pending(q, 20, 1, 0, 0, 0, 1);
        promote_pending(q, 20);
        const PendingIn cq = claim(q, t);
        reserve_pending(q, 21, 2, 0, 0, 0, 1);
        promote_pending(q, 21);
        CHECK(bridge_failed(q, 21, 1, t, 1) == FailMark::Dropped);
        CHECK(q.issuing == 20);  // the claim in flight survives
        t.cur = kDevA;
        CHECK(finish_copyin(q, cq, true, true, t, 1));
        CHECK(t.cur == kDevBoth);
    }
}

TEST_CASE("dep: a copy-in sets the device layout it recorded, or none") {
    Currency s;
    s.cur = kDevA;
    s.layout_log = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    s.layout_dev[0] = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    s.layout_dev[1] = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    PendingIn p;
    reserve_pending(p, 1, 1, 0, 0, 0, s.ver);
    promote_pending(p, 1);
    SUBCASE("no layout event in between: the recorded layout") {
        const PendingIn c = claim(p, s);
        CHECK(c.layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        CHECK(finish_copyin(p, c, true, true, s, 1));
        CHECK(s.layout_dev[1] == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        CHECK(!s.mixed_dev[1]);
    }
    SUBCASE("another queue's whole-image barrier lands between claim and finish") {
        const PendingIn c = claim(p, s);  // the trailing barrier is recorded back to SHADER_READ_ONLY
        run(s, {ev(kEvLayout, kWhole, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL)}, kExecAFull | kExecBFull);
        CHECK(s.layout_dev[1] == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        CHECK(finish_copyin(p, c, true, true, s, 1));  // the content is current: no write was applied
        CHECK(s.cur == kDevBoth);
        // The GPU order of the two barriers is unknown: B's layout is unknown, so no copy or readback uses it.
        CHECK(s.mixed_dev[1]);
        CHECK(std::string(transfer_skip(s, 1, false, false)) == "layout");
        // The next whole-image event executed on B settles it.
        run(s, {ev(kEvLayout, kWhole, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)}, kExecBFull);
        CHECK(!s.mixed_dev[1]);
    }
    SUBCASE("claimed while the logical layout was mixed") {
        s.mixed_log = true;
        const PendingIn c = claim(p, s);
        CHECK(finish_copyin(p, c, true, true, s, 1));
        CHECK(s.mixed_dev[1]);
    }
    SUBCASE("a failed submit leaves the device layout alone") {
        const PendingIn c = claim(p, s);
        CHECK(!finish_copyin(p, c, false, true, s, 1));
        CHECK(s.layout_dev[1] == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        CHECK(!s.mixed_dev[1]);
    }
}

TEST_CASE("dep: the join book, one t_in per queue") {
    JoinBook b;
    const int g = b.index(0xA1), c = b.index(0xA2), t = b.index(0xA3);
    CHECK(g == 0);
    CHECK(c == 1);
    CHECK(t == 2);
    CHECK(b.index(0xA2) == 1);
    CHECK(b.find(0xA3) == 2);
    CHECK(b.find(0xFF) == -1);
    JoinBook::Wait w[JoinBook::kMaxQueues];
    CHECK(b.joins(g, w) == 0);  // nothing claimed yet
    CHECK(b.claim(c) == 1);     // a copy-in on the compute queue
    REQUIRE(b.joins(g, w) == 1);
    CHECK(w[0].q == c);
    CHECK(w[0].v == 1);
    CHECK(b.joins(g, w) == 0);  // joined once
    CHECK(b.joins(c, w) == 0);  // the claimer has its own value
    CHECK(b.claim(g) == 1);
    CHECK(b.claim(c) == 2);
    REQUIRE(b.joins(t, w) == 2);  // the transfer queue joins both
    CHECK(w[0].q == g);
    CHECK(w[0].v == 1);
    CHECK(w[1].q == c);
    CHECK(w[1].v == 2);
    CHECK(b.value(c) == 2);
    CHECK(b.key(t) == 0xA3);
    for (uint64_t k = 4; k <= JoinBook::kMaxQueues; ++k) CHECK(b.index(0xB0 + k) >= 0);
    CHECK(b.size() == JoinBook::kMaxQueues);
    CHECK(b.index(0xDEAD) == -1);
}

TEST_CASE("dep: every submit advances its queue's t_in; copy-ins also wait for other queues' use (critique 1)") {
    JoinBook b;
    const int g = b.index(0xA1), c = b.index(0xA2), t = b.index(0xA3);
    JoinBook::Wait w[JoinBook::kMaxQueues];
    // Plain submits advance their queue's timeline and make nobody join.
    CHECK(b.advance(g) == 1);
    CHECK(b.advance(g) == 2);
    CHECK(b.joins(c, w) == 0);
    CHECK(b.claimed(g) == 0);
    // A copy-in claim on c takes c's next value; g and t join it once.
    CHECK(b.claim(c) == 1);
    CHECK(b.claimed(c) == 1);
    REQUIRE(b.joins(g, w) == 1);
    CHECK(w[0].q == c);
    CHECK(w[0].v == 1);
    CHECK(b.joins(g, w) == 0);
    CHECK(b.joins(t, w) == 1);
    // The copy-in on t waits for c's claim (a join) and for g's latest submit (use), whose value it raises or adds.
    CHECK(b.claim(t) == 1);
    b.advance(c);  // c's next plain submit: 2
    int k = b.joins(t, w);
    CHECK(k == 0);  // c's claim was joined above
    k = b.use_waits(t, w, k);
    REQUIRE(k == 2);
    std::map<int, uint64_t> got;
    for (int i = 0; i < k; ++i) got[w[i].q] = w[i].v;
    CHECK(got[g] == 2);
    CHECK(got[c] == 2);
    // A join of the same queue is raised, not duplicated.
    b.claim(g);  // g: 3
    b.advance(g);  // g: 4
    k = b.joins(c, w);
    REQUIRE(k == 2);  // g's claim 3 and t's claim 1
    k = b.use_waits(c, w, k);
    CHECK(k == 2);
    got.clear();
    for (int i = 0; i < k; ++i) got[w[i].q] = w[i].v;
    CHECK(got[g] == 4);
    CHECK(got[t] == 1);
}

TEST_CASE("dep: a copy-in waits for another queue's sampling submits, at a value that is signalled (critique 1)") {
    // The async compute queue samples history H 50 times and never claims a copy-in. The graphics queue's copy-in of H
    // must wait for the compute queue's 50th submit: a value that submit signals, not one nothing ever signals.
    JoinBook b;
    const int gfx = b.index(0xA1), comp = b.index(0xA2);
    uint64_t signalled = 0;
    for (int i = 0; i < 50; ++i) signalled = b.advance(comp);  // each submit signals its own value
    b.claim(gfx);
    JoinBook::Wait w[JoinBook::kMaxQueues];
    int k = b.joins(gfx, w);
    CHECK(k == 0);
    k = b.use_waits(gfx, w, k);
    REQUIRE(k == 1);
    CHECK(w[0].q == comp);
    CHECK(w[0].v == 50);
    CHECK(w[0].v <= signalled);
}

TEST_CASE("dep: per-queue timelines, joins and use waits never form a cycle") {
    // Random submits on 4 queues, each assigning its value and its waits atomically (as under DepDev::mu); a third carry
    // copy-ins. A GPU model then runs each queue's submits in order, a submit only once its waits are met. Every submit
    // must run: no wait names a value that is only signalled behind the waiter, and each timeline only increases.
    for (uint32_t seed = 1; seed <= 50; ++seed) {
        JoinBook b;
        constexpr int kQ = 4;
        int qi[kQ];
        for (int i = 0; i < kQ; ++i) qi[i] = b.index(static_cast<uint64_t>(0x100 + i));
        struct Sub {
            uint64_t v;
            std::vector<JoinBook::Wait> waits;
        };
        std::vector<Sub> subs[kQ];
        uint32_t x = seed;
        auto rnd = [&] {
            x = x * 1664525u + 1013904223u;
            return x >> 8;
        };
        for (int n = 0; n < 400; ++n) {
            const int q = qi[rnd() % kQ];
            const bool copyin = rnd() % 3 == 0;
            JoinBook::Wait w[JoinBook::kMaxQueues];
            const uint64_t v = copyin ? b.claim(q) : b.advance(q);
            int k = b.joins(q, w);
            if (copyin) k = b.use_waits(q, w, k);
            subs[q].push_back(Sub{v, std::vector<JoinBook::Wait>(w, w + k)});
        }
        uint64_t sig[kQ] = {};
        size_t next[kQ] = {};
        bool progress = true;
        while (progress) {
            progress = false;
            for (int q = 0; q < kQ; ++q) {
                while (next[q] < subs[q].size()) {
                    const Sub& sb = subs[q][next[q]];
                    bool ready = true;
                    for (const auto& wt : sb.waits) ready = ready && sig[wt.q] >= wt.v;
                    if (!ready) break;
                    CHECK(sb.v > sig[q]);
                    sig[q] = sb.v;
                    ++next[q];
                    progress = true;
                }
            }
        }
        for (int q = 0; q < kQ; ++q) CHECK(next[q] == subs[q].size());
    }
}

TEST_CASE("dep: two threads on two queues claim each copy-in exactly once (critique 2)") {
    // Device B with a graphics and a compute queue, each driven by its own application thread. At the start of every
    // frame the bridge leaves copy-ins pending for 8 images; both threads race to submit first. Under the mutex a
    // thread claims what is pending and takes a value on its own queue's timeline; every submit (from the first on)
    // joins the other queue's claimed values. The GPU is modelled by per-queue counters signalled after the "submit".
    constexpr int kImages = 8, kFrames = 200;
    std::mutex mu;
    JoinBook book;
    std::vector<PendingIn> pend(kImages);
    std::vector<Currency> cur(kImages);
    std::vector<int> copies(kImages * kFrames, 0);
    std::atomic<uint64_t> gpu[2];
    gpu[0] = 0;
    gpu[1] = 0;
    std::atomic<int> start_frame{-1};
    std::atomic<int> done[2];
    done[0] = -1;
    done[1] = -1;
    std::atomic<bool> bad{false};
    const int qi[2] = {book.index(0x100), book.index(0x200)};
    auto worker = [&](int me) {
        for (int f = 0; f < kFrames; ++f) {
            while (start_frame.load() < f) std::this_thread::yield();
            for (int sub = 0; sub < 3; ++sub) {
                std::vector<std::pair<int, PendingIn>> mine;
                JoinBook::Wait w[JoinBook::kMaxQueues];
                int nw = 0;
                uint64_t v = 0;
                {
                    std::lock_guard<std::mutex> lk(mu);
                    for (int i = 0; i < kImages; ++i)
                        if (claimable(pend[static_cast<size_t>(i)], static_cast<uint64_t>(f), true, 0, 0))
                            mine.emplace_back(i, claim(pend[static_cast<size_t>(i)], cur[static_cast<size_t>(i)]));
                    if (!mine.empty()) v = book.claim(qi[me]);
                    nw = book.joins(qi[me], w);
                }
                // "Record and submit": the copies are recorded outside the mutex, the prelude signals v on GPU.
                for (auto& m : mine) ++copies[static_cast<size_t>(f * kImages + m.first)];
                // The prelude is its own submit: it signals v without waiting for anything of this queue's batch.
                if (v) gpu[me].store(v);
                // The application's batch waits (GPU) for every joined value: model it as a CPU wait on the counter.
                for (int k = 0; k < nw; ++k) {
                    const int other = w[k].q == qi[0] ? 0 : 1;
                    while (gpu[other].load() < w[k].v) std::this_thread::yield();
                }
                // Whichever thread claimed them, every copy-in of the frame is done before this batch "reads".
                for (int i = 0; i < kImages; ++i)
                    if (copies[static_cast<size_t>(f * kImages + i)] != 1) bad = true;
                {
                    std::lock_guard<std::mutex> lk(mu);
                    for (auto& m : mine) finish_copyin(pend[static_cast<size_t>(m.first)], m.second, true, true, cur[static_cast<size_t>(m.first)], 1);
                    // Whatever this batch reads must have been copied in: everything this frame left pending is issued.
                    for (int i = 0; i < kImages; ++i)
                        if (pend[static_cast<size_t>(i)].st == PendingIn::St::Pending && sub == 2) bad = true;
                }
            }
            done[me].store(f);
        }
    };
    std::thread t0(worker, 0), t1(worker, 1);
    for (int f = 0; f < kFrames; ++f) {
        while (done[0].load() < f - 1 || done[1].load() < f - 1) std::this_thread::yield();
        {
            std::lock_guard<std::mutex> lk(mu);
            for (int i = 0; i < kImages; ++i) {
                PendingIn& p = pend[static_cast<size_t>(i)];
                reserve_pending(p, static_cast<uint64_t>(f * kImages + i + 1), static_cast<uint64_t>(f + 1), 0, 0, static_cast<uint64_t>(f), 0);
                promote_pending(p, static_cast<uint64_t>(f * kImages + i + 1));
            }
        }
        start_frame.store(f);
    }
    t0.join();
    t1.join();
    for (int k = 0; k < kImages * kFrames; ++k) CHECK(copies[static_cast<size_t>(k)] == 1);
    CHECK(!bad.load());
    for (auto& p : pend) CHECK(p.st == PendingIn::St::None);
}

TEST_CASE("dep: the timeline book never leaves a value unsignalled and never goes back") {
    TimelineBook t;
    const uint64_t v1 = t.reserve(), v2 = t.reserve(), v3 = t.reserve();
    CHECK(v1 == 1);
    CHECK(v3 == 3);
    CHECK(t.outstanding() == 3);
    CHECK(t.complete(v2) == 0);  // v1 still outstanding: signalling 2 would release a wait for 1 early
    CHECK(t.complete(v1) == 2);  // 1 and 2 together
    CHECK(t.complete(v1) == 0);  // twice: nothing
    CHECK(t.complete(99) == 0);  // never reserved
    CHECK(t.signalled() == 2);
    CHECK(t.complete(v3) == 3);
    CHECK(t.outstanding() == 0);
    // Teardown signals everything assigned.
    t.reserve();
    t.reserve();
    CHECK(t.release_all() == 5);
    CHECK(t.release_all() == 0);
    CHECK(t.complete(4) == 0);  // late completions after teardown are ignored
    CHECK(t.assigned() == 5);
    // A value completed twice before it could be signalled (a failure path and the normal path both ran) must not
    // wedge the book: the duplicate is ignored and 3 is still signalled.
    TimelineBook d;
    d.reserve();
    d.reserve();
    d.reserve();
    CHECK(d.complete(2) == 0);
    CHECK(d.complete(2) == 0);
    CHECK(d.complete(1) == 2);
    CHECK(d.complete(3) == 3);
    CHECK(d.signalled() == 3);
    CHECK(d.outstanding() == 0);
}

TEST_CASE("dep: on_present push-first protocol with a full ring (critique 3)") {
    // A ring of 2 jobs; the bridge is stalled. Present 3 reserves a value, cannot push, reverts its pending entry and
    // completes the value; it is signalled as soon as the earlier jobs complete, and nothing ever waits for it.
    struct Job {
        uint64_t id = 0, v = 0;
    };
    JobQueue<Job, 2> q;
    TimelineBook tb;
    PendingIn pend;
    std::vector<uint64_t> signals;
    auto present = [&](uint64_t id) {
        const uint64_t v = tb.reserve();
        reserve_pending(pend, id, v, 0, 0, id, 0);
        if (q.push_wait(Job{id, v}, std::chrono::milliseconds(5)) == JobQueue<Job, 2>::Push::Ok) {
            promote_pending(pend, id);
            return true;
        }
        revert_pending(pend, id);
        if (uint64_t s = tb.complete(v)) signals.push_back(s);
        return false;
    };
    CHECK(present(1));
    CHECK(present(2));
    CHECK(!present(3));
    CHECK(pend.st == PendingIn::St::None);  // the reader will not wait for 3
    CHECK(signals.empty());                 // 1 and 2 are still outstanding
    // The bridge runs.
    Job j;
    while (q.pop_wait(j, std::chrono::milliseconds(1)))
        if (uint64_t s = tb.complete(j.v)) signals.push_back(s);
    CHECK(signals == std::vector<uint64_t>{1, 3});  // 2 and the abandoned 3 together
    CHECK(tb.outstanding() == 0);
}

TEST_CASE("dep: job queue bounds, FIFO, close") {
    JobRing<int, 3> r;
    CHECK(r.empty());
    CHECK(r.push(1));
    CHECK(r.push(2));
    CHECK(r.push(3));
    CHECK(r.full());
    CHECK(!r.push(4));
    int x = 0;
    CHECK(r.pop(x));
    CHECK(x == 1);
    CHECK(r.push(4));
    CHECK(r.pop(x));
    CHECK(x == 2);
    CHECK(r.pop(x));
    CHECK(r.pop(x));
    CHECK(x == 4);
    CHECK(!r.pop(x));

    JobQueue<int, 4> q;
    using P = JobQueue<int, 4>::Push;
    for (int i = 0; i < 4; ++i) CHECK(q.try_push(i) == P::Ok);
    CHECK(q.try_push(9) == P::Full);
    const auto t0 = std::chrono::steady_clock::now();
    CHECK(q.push_wait(9, std::chrono::milliseconds(20)) == P::Full);
    CHECK(std::chrono::steady_clock::now() - t0 >= std::chrono::milliseconds(15));
    // A consumer frees space: a waiting producer gets in.
    std::thread cons([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        int v = 0;
        q.pop_wait(v, std::chrono::milliseconds(100));
    });
    CHECK(q.push_wait(10, std::chrono::seconds(5)) == P::Ok);
    cons.join();
    // FIFO across threads.
    std::vector<int> got;
    std::thread popper([&] {
        int v = 0;
        while (q.pop_wait(v, std::chrono::milliseconds(200))) got.push_back(v);
    });
    for (int i = 100; i < 140; ++i)
        while (q.push_wait(i, std::chrono::milliseconds(100)) != P::Ok) {
        }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    q.close();
    popper.join();
    REQUIRE(got.size() == 44);
    CHECK(got[0] == 1);
    CHECK(got[3] == 10);
    for (size_t i = 4; i < got.size(); ++i) CHECK(got[i] == static_cast<int>(96 + i));
    CHECK(q.try_push(1) == P::Closed);
    CHECK(q.closed());
    int v = 0;
    CHECK(!q.pop_wait(v, std::chrono::milliseconds(1)));
    // close() wakes a blocked consumer at once.
    JobQueue<int, 2> q2;
    std::atomic<bool> woke{false};
    std::thread c2([&] {
        int y = 0;
        q2.pop_wait(y, std::chrono::seconds(30));
        woke = true;
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    q2.close();
    c2.join();
    CHECK(woke.load());
}

TEST_CASE("dep: fence tickets never wait on a recycled fence (critique 5)") {
    TicketRing<2> r;
    using T = TicketRing<2>::Ticket;
    using St = TicketRing<2>::St;
    CHECK(r.status(T{}) == St::None);
    auto nx = r.take();
    REQUIRE(nx.idx == 0);
    CHECK(!nx.must_wait);
    CHECK(r.resettable(0));
    const T a = r.commit(0);  // the copy-out of a history image
    CHECK(r.status(a) == St::InFlight);
    nx = r.take();
    REQUIRE(nx.idx == 1);
    const T b = r.commit(1);
    nx = r.take();
    REQUIRE(nx.idx == 0);
    CHECK(nx.must_wait);  // reuse waits for the entry's fence first
    CHECK(nx.prev.serial == a.serial);
    CHECK(!r.resettable(0));
    CHECK(r.commit(0).serial == 0);  // not before the retire: a caller bug, refused
    r.retire(nx.prev);
    CHECK(r.status(a) == St::Done);
    const T c = r.commit(0);  // the ring reused entry 0 for unrelated work
    CHECK(r.status(a) == St::Done);  // the old ticket is complete: vkDestroyImage does not wait (no AFR_DEP_DESTROY_WAIT)
    CHECK(r.status(c) == St::InFlight);
    CHECK(!r.pin(a));  // nothing to wait for
    r.retire(a);       // a stale retire is ignored: c stays in flight
    CHECK(r.status(c) == St::InFlight);
    // A pinned entry is never taken: the waiter's fence stays its submission's.
    REQUIRE(r.pin(b));
    CHECK(r.waiters(1) == 1);
    r.retire(c);
    nx = r.take();
    CHECK(nx.idx == 0);  // entry 1 is pinned, skipped
    REQUIRE(r.pin(r.commit(0)));
    CHECK(r.take().idx == -1);  // every entry pinned: the caller fails the step instead of resetting a waited fence
    r.unpin(b);
    nx = r.take();
    CHECK(nx.idx == 1);
    r.release(1);  // given back without a submission
    CHECK(!r.reserved(1));
    CHECK(r.status(b) == St::InFlight);
    r.retire(b);
    CHECK(r.status(b) == St::Done);
}

TEST_CASE("dep: two submitters never take the same fence entry (critique 5)") {
    TicketRing<2> r;
    using T = TicketRing<2>::Ticket;
    r.take();
    const T a = r.commit(0);
    r.take();
    const T b = r.commit(1);
    // Thread X and thread Y both need a fence; both entries are in flight.
    const auto x = r.take();
    const auto y = r.take();
    REQUIRE(x.idx == 0);
    REQUIRE(y.idx == 1);  // not entry 0 again
    CHECK(x.must_wait);
    CHECK(y.must_wait);
    CHECK(r.take().idx == -1);  // a third submitter finds nothing and fails its step
    // A destroy waits for ticket a while X also waits for entry 0's fence.
    REQUIRE(r.pin(a));
    r.retire(x.prev);         // X saw the fence signalled
    CHECK(!r.resettable(0));  // the destroy's thread is still inside vkWaitForFences
    CHECK(!r.pin(a));         // nobody new can pin the completed ticket
    r.unpin(a);
    CHECK(r.resettable(0));
    const T xs = r.commit(0);
    r.retire(y.prev);
    const T ys = r.commit(1);
    CHECK(xs.serial != ys.serial);
    CHECK(r.status(xs) == TicketRing<2>::St::InFlight);
    CHECK(r.status(ys) == TicketRing<2>::St::InFlight);
    CHECK(r.status(b) == TicketRing<2>::St::Done);
}

TEST_CASE("dep: fence ring under concurrent submitters and waiters") {
    // Fake fences: no entry may have two owners between take and commit, and a fence may only be reset while nobody
    // waits on it.
    constexpr size_t N = 4;
    TicketRing<N> r;
    std::mutex mu;
    std::atomic<int> owners[N];
    std::atomic<int> in_wait[N];
    for (size_t i = 0; i < N; ++i) {
        owners[i] = 0;
        in_wait[i] = 0;
    }
    std::atomic<bool> bad{false};
    std::atomic<int> submitted{0};
    std::vector<TicketRing<N>::Ticket> recent(64);  // guarded by mu
    auto submitter = [&] {
        for (int n = 0; n < 2000; ++n) {
            TicketRing<N>::Next nx;
            {
                std::lock_guard<std::mutex> lk(mu);
                nx = r.take();
            }
            if (nx.idx < 0) {
                std::this_thread::yield();
                continue;
            }
            const auto i = static_cast<size_t>(nx.idx);
            if (owners[i].fetch_add(1) != 0) bad = true;
            std::this_thread::yield();  // "wait for the fence": the fake GPU completes at once
            std::unique_lock<std::mutex> lk(mu);
            r.retire(nx.prev);
            while (!r.resettable(static_cast<uint32_t>(i))) {
                lk.unlock();
                std::this_thread::yield();
                lk.lock();
            }
            if (in_wait[i].load() != 0) bad = true;  // resetting a fence somebody waits on
            owners[i].fetch_sub(1);
            const auto t = r.commit(static_cast<uint32_t>(i));
            if (!t.serial) bad = true;
            recent[static_cast<size_t>(submitted.fetch_add(1)) % recent.size()] = t;
        }
    };
    std::atomic<bool> stop{false};
    auto waiter = [&] {
        uint32_t k = 0;
        while (!stop.load()) {
            TicketRing<N>::Ticket t;
            bool pinned = false;
            {
                std::lock_guard<std::mutex> lk(mu);
                t = recent[k++ % recent.size()];
                pinned = r.pin(t);
                if (pinned) in_wait[t.idx].fetch_add(1);
            }
            if (!pinned) {
                std::this_thread::yield();
                continue;
            }
            std::this_thread::yield();  // inside vkWaitForFences
            std::lock_guard<std::mutex> lk(mu);
            in_wait[t.idx].fetch_sub(1);
            r.unpin(t);
        }
    };
    std::thread s1(submitter), s2(submitter), w1(waiter);
    s1.join();
    s2.join();
    stop = true;
    w1.join();
    CHECK(!bad.load());
    CHECK(submitted.load() > 0);
}

TEST_CASE("dep: lifetimes close exactly once") {
    Lifetime l;
    CHECK(l.pin());
    CHECK(l.pin());
    CHECK(!l.kill());  // pinned by a bridge job and a prelude: the destroy hands the close over
    CHECK(!l.pin());   // nothing new may pin a dead slot
    CHECK(!l.unpin());
    CHECK(l.unpin());  // the last unpinner closes
    CHECK(!l.unpin());
    CHECK(!l.kill());
    Lifetime m;
    CHECK(m.kill());  // unpinned: closed by the destroy itself
    CHECK(!m.kill());
}

TEST_CASE("dep: slot table") {
    struct V {
        int x = 0;
        std::atomic<uint8_t> policy{0};
    };
    auto t = std::make_unique<SlotTable<V>>();
    const auto r1 = t->alloc(), r2 = t->alloc();
    CHECK(r1.slot == 1);
    CHECK(r2.slot == 2);
    V* p1 = t->get(r1.slot, r1.gen);
    REQUIRE(p1);
    p1->x = 42;
    p1->policy = 3;
    CHECK(t->get(r1.slot, static_cast<uint16_t>(r1.gen + 1)) == nullptr);
    CHECK(t->get(0, 0) == nullptr);
    CHECK(t->get(9, 0) == nullptr);
    t->free(r1.slot);
    CHECK(t->get(r1.slot, r1.gen) == nullptr);  // events of the old image find nothing
    CHECK(t->get_any(r1.slot) == nullptr);
    t->free(r1.slot);  // twice: no effect
    // A freed slot is quarantined: an image recreated every frame does not cycle one slot's 16-bit generation.
    CHECK(t->alloc().slot == 3);
    CHECK(t->gen(1) == r1.gen + 1);
    for (uint32_t i = 0; i < SlotTable<V>::kQuarantine; ++i) t->free(t->alloc().slot);
    // Slot 1 heads the FIFO; it is reused once more than kQuarantine slots are free.
    const auto r3 = t->alloc();
    CHECK(r3.slot == 1);
    CHECK(r3.gen == r1.gen + 1);
    CHECK(t->get(r3.slot, r3.gen)->x == 0);
    CHECK(t->get(r3.slot, r3.gen)->policy.load() == 0);
    CHECK(t->gen(1) == r3.gen);
    CHECK(t->live() == 3);
    // Recreating one image 10000 times moves any slot's generation by at most 10000 / kQuarantine + 1.
    {
        auto u = std::make_unique<SlotTable<V>>();
        auto cur = u->alloc();
        for (int i = 0; i < 10000; ++i) {
            const auto nx = u->alloc();
            u->free(cur.slot);
            cur = nx;
        }
        uint32_t maxgen = 0;
        for (uint32_t i = 1; i <= SlotTable<V>::kQuarantine + 2; ++i) maxgen = std::max<uint32_t>(maxgen, u->gen(static_cast<uint16_t>(i)));
        CHECK(maxgen <= 10000 / SlotTable<V>::kQuarantine + 1);
    }
    // Chunk stability: a pointer survives allocating every other slot; exhaustion at 32767.
    V* p2 = t->get(r2.slot, r2.gen);
    uint32_t n = 3;
    while (t->alloc().slot) ++n;
    CHECK(n == SlotTable<V>::kMax);
    CHECK(t->live() == 32767);
    CHECK(t->exhausted() == 1);
    CHECK(t->get(r2.slot, r2.gen) == p2);
    CHECK(t->peak() == 32767);
    uint32_t seen = 0;
    t->for_each([&](uint16_t, V&) { ++seen; });
    CHECK(seen == 32767);
    // A full table reuses the oldest free slot at once rather than refusing.
    t->free(32767);
    const auto last = t->alloc();
    CHECK(last.slot != 0);
    CHECK(t->get(last.slot, last.gen) != nullptr);
    CHECK(t->exhausted() == 1);
}

TEST_CASE("dep: copy plans") {
    SUBCASE("colour, mips and layers") {
        const CopyPlan p = plan_copy(img(VK_FORMAT_R8G8B8A8_UNORM, 100, 60, 3, 2));
        REQUIRE(!p.refuse);
        REQUIRE(p.regions.size() == 3);
        CHECK(p.regions[0].imageSubresource.aspectMask == VK_IMAGE_ASPECT_COLOR_BIT);
        CHECK(p.regions[0].imageSubresource.layerCount == 2);
        CHECK(p.regions[0].imageExtent.width == 100);
        CHECK(p.regions[1].imageExtent.width == 50);
        CHECK(p.regions[1].imageExtent.height == 30);
        CHECK(p.regions[2].imageExtent.width == 25);
        CHECK(p.regions[2].imageExtent.height == 15);
        CHECK(p.regions[0].bufferOffset == 0);
        CHECK(p.regions[1].bufferOffset == 100 * 60 * 4 * 2);
        CHECK(p.regions[2].bufferOffset == 48000 + 50 * 30 * 4 * 2);
        CHECK(p.bytes == 48000 + 12000 + 25 * 15 * 4 * 2);
        for (const auto& r : p.regions) {
            CHECK(r.bufferOffset % 16 == 0);
            CHECK(r.bufferRowLength == 0);
        }
    }
    SUBCASE("mips halve down to 1") {
        const CopyPlan p = plan_copy(img(VK_FORMAT_R32_SFLOAT, 8, 2, 4));
        REQUIRE(p.regions.size() == 4);
        CHECK(p.regions[3].imageExtent.width == 1);
        CHECK(p.regions[3].imageExtent.height == 1);
        CHECK(p.regions[2].imageExtent.height == 1);
    }
    SUBCASE("depth and stencil aspects") {
        CopyPlan p = plan_copy(img(VK_FORMAT_D24_UNORM_S8_UINT, 10, 10));
        REQUIRE(p.regions.size() == 2);
        CHECK(p.regions[0].imageSubresource.aspectMask == VK_IMAGE_ASPECT_DEPTH_BIT);
        CHECK(p.regions[1].imageSubresource.aspectMask == VK_IMAGE_ASPECT_STENCIL_BIT);
        CHECK(p.regions[1].bufferOffset == 400);  // 4 bytes per depth texel
        CHECK(p.bytes == 400 + 100);
        p = plan_copy(img(VK_FORMAT_D32_SFLOAT_S8_UINT, 10, 10));
        CHECK(p.bytes == 400 + 100);
        p = plan_copy(img(VK_FORMAT_D16_UNORM_S8_UINT, 10, 10));
        CHECK(p.regions[1].bufferOffset == 208);  // 200, aligned to 16
        CHECK(p.bytes == 208 + 100);
        p = plan_copy(img(VK_FORMAT_D32_SFLOAT, 10, 10));
        REQUIRE(p.regions.size() == 1);
        CHECK(p.bytes == 400);
        p = plan_copy(img(VK_FORMAT_X8_D24_UNORM_PACK32, 3, 1));
        CHECK(p.bytes == 12);
        p = plan_copy(img(VK_FORMAT_S8_UINT, 3, 3));
        REQUIRE(p.regions.size() == 1);
        CHECK(p.regions[0].imageSubresource.aspectMask == VK_IMAGE_ASPECT_STENCIL_BIT);
        CHECK(p.bytes == 9);
    }
    SUBCASE("3D, compressed and odd texel sizes") {
        ImageDesc v = img(VK_FORMAT_R16G16B16A16_SFLOAT, 8, 8, 2);
        v.type = VK_IMAGE_TYPE_3D;
        v.d = 4;
        CopyPlan p = plan_copy(v);
        REQUIRE(p.regions.size() == 2);
        CHECK(p.regions[0].imageExtent.depth == 4);
        CHECK(p.regions[1].imageExtent.depth == 2);
        CHECK(p.regions[0].imageSubresource.layerCount == 1);
        CHECK(p.bytes == 8 * 8 * 4 * 8 + 4 * 4 * 2 * 8);
        p = plan_copy(img(VK_FORMAT_BC7_UNORM_BLOCK, 10, 6, 2));
        REQUIRE(p.regions.size() == 2);
        CHECK(p.regions[1].bufferOffset == 3 * 2 * 16);  // 3x2 blocks of 16 bytes
        CHECK(p.bytes == 96 + 2 * 1 * 16);                 // mip 1 is 5x3: 2x1 blocks
        p = plan_copy(img(VK_FORMAT_R8G8B8_UNORM, 5, 1, 2));
        REQUIRE(p.regions.size() == 2);
        CHECK(p.regions[1].bufferOffset == 48);  // lcm(16, 3)
        CHECK(p.regions[1].bufferOffset % 3 == 0);
    }
    SUBCASE("refusals") {
        ImageDesc d = img(VK_FORMAT_R8G8B8A8_UNORM, 4, 4);
        d.samples = 4;
        CHECK(std::string(plan_copy(d).refuse) == "multisample");
        CHECK(std::string(plan_copy(img(VK_FORMAT_G8_B8R8_2PLANE_420_UNORM, 4, 4)).refuse) == "multiplane");
        d = img(VK_FORMAT_R8G8B8A8_UNORM, 4, 4);
        d.tiling = VK_IMAGE_TILING_LINEAR;
        CHECK(std::string(plan_copy(d).refuse) == "linear");
        CHECK(std::string(plan_copy(img(VK_FORMAT_UNDEFINED, 4, 4)).refuse) == "format");
        CHECK(std::string(plan_copy(img(VK_FORMAT_R32G32B32A32_SFLOAT, 16384, 16384)).refuse) == "too_big");
        CHECK(plan_copy(img(VK_FORMAT_R32G32B32A32_SFLOAT, 8192, 8192)).refuse == nullptr);  // exactly 1 GiB
        CHECK(std::string(plan_copy(img(VK_FORMAT_R8_UNORM, 0, 4)).refuse) == "empty");
    }
}

TEST_CASE("dep: locating a byte of a plan") {
    const ImageDesc d = img(VK_FORMAT_R8G8B8A8_UNORM, 4, 2, 2, 3);
    const CopyPlan p = plan_copy(d);
    Where w = locate(p, d, 0);
    CHECK(w.valid);
    CHECK(w.mip == 0);
    CHECK(w.layer == 0);
    w = locate(p, d, 4 * (4 * 2) + 4 * 5 + 2);  // layer 1, texel 5 (x 1, y 1), byte 2
    CHECK(w.layer == 1);
    CHECK(w.x == 1);
    CHECK(w.y == 1);
    w = locate(p, d, p.regions[1].bufferOffset + 4 * 2 + 4);  // mip 1 (2x1), layer 1, x 1
    CHECK(w.mip == 1);
    CHECK(w.layer == 1);
    CHECK(w.x == 1);
    CHECK(!locate(p, d, p.bytes).valid);
    const ImageDesc ds = img(VK_FORMAT_D24_UNORM_S8_UINT, 4, 4);
    const CopyPlan pds = plan_copy(ds);
    w = locate(pds, ds, pds.regions[1].bufferOffset + 6);
    CHECK(w.aspect == VK_IMAGE_ASPECT_STENCIL_BIT);
    CHECK(w.x == 2);
    CHECK(w.y == 1);
    const ImageDesc bc = img(VK_FORMAT_BC1_RGB_UNORM_BLOCK, 16, 8);
    w = locate(plan_copy(bc), bc, 8 * 5);  // block 5: block x 1, block y 1
    CHECK(w.x == 4);
    CHECK(w.y == 4);
}

TEST_CASE("dep: coverage of ranges, regions and render areas") {
    const ImageDesc d = img(VK_FORMAT_R8G8B8A8_UNORM, 64, 32, 3, 4);
    CHECK(covers_image(d, VkImageSubresourceRange{VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS}));
    CHECK(covers_image(d, VkImageSubresourceRange{VK_IMAGE_ASPECT_COLOR_BIT, 0, 3, 0, 4}));
    CHECK(!covers_image(d, VkImageSubresourceRange{VK_IMAGE_ASPECT_COLOR_BIT, 0, 2, 0, 4}));
    CHECK(!covers_image(d, VkImageSubresourceRange{VK_IMAGE_ASPECT_COLOR_BIT, 1, VK_REMAINING_MIP_LEVELS, 0, 4}));
    CHECK(!covers_image(d, VkImageSubresourceRange{VK_IMAGE_ASPECT_COLOR_BIT, 0, 3, 1, VK_REMAINING_ARRAY_LAYERS}));
    const ImageDesc ds = img(VK_FORMAT_D24_UNORM_S8_UINT, 8, 8);
    CHECK(!covers_image(ds, VkImageSubresourceRange{VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1}));
    CHECK(covers_image(ds, VkImageSubresourceRange{VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, 0, 1, 0, 1}));

    // Regions: one per mip covering every layer.
    VkImageSubresourceLayers sub[4];
    VkOffset3D off[4] = {};
    VkExtent3D ext[4];
    for (uint32_t m = 0; m < 3; ++m) {
        sub[m] = {VK_IMAGE_ASPECT_COLOR_BIT, m, 0, 4};
        ext[m] = {mip_dim(64, m), mip_dim(32, m), 1};
    }
    CHECK(covers_image(d, sub, off, ext, 3));
    CHECK(!covers_image(d, sub, off, ext, 2));  // mip 2 missing
    // Layers in two pieces, in any order.
    sub[2] = {VK_IMAGE_ASPECT_COLOR_BIT, 2, 2, 2};
    sub[3] = {VK_IMAGE_ASPECT_COLOR_BIT, 2, 0, 2};
    ext[3] = ext[2];
    CHECK(covers_image(d, sub, off, ext, 4));
    sub[3] = {VK_IMAGE_ASPECT_COLOR_BIT, 2, 0, 1};  // a gap at layer 1
    CHECK(!covers_image(d, sub, off, ext, 4));
    // An offset or a short extent: partial.
    const ImageDesc one = img(VK_FORMAT_R8G8B8A8_UNORM, 64, 32);
    VkImageSubresourceLayers s1 = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    VkOffset3D o1 = {1, 0, 0};
    VkExtent3D e1 = {64, 32, 1};
    CHECK(!covers_image(one, &s1, &o1, &e1, 1));
    CHECK(covers_image(one, &s1, nullptr, &e1, 1));  // no offsets (buffer-to-image with zero offset)
    e1 = {64, 31, 1};
    CHECK(!covers_image(one, &s1, nullptr, &e1, 1));
    s1.layerCount = VK_REMAINING_ARRAY_LAYERS;
    e1 = {64, 32, 1};
    CHECK(covers_image(one, &s1, nullptr, &e1, 1));
    // Depth-stencil needs both aspects.
    VkImageSubresourceLayers sd = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
    VkExtent3D e8 = {8, 8, 1};
    CHECK(!covers_image(ds, &sd, nullptr, &e8, 1));
    sd.aspectMask |= VK_IMAGE_ASPECT_STENCIL_BIT;
    CHECK(covers_image(ds, &sd, nullptr, &e8, 1));

    const VkRect2D full = {{0, 0}, {64, 32}};
    CHECK(render_area_covers(one, 0, 1, 0, 1, full, 1));
    CHECK(!render_area_covers(one, 0, 1, 0, 1, VkRect2D{{0, 0}, {63, 32}}, 1));
    CHECK(!render_area_covers(one, 0, 1, 0, 1, VkRect2D{{1, 0}, {64, 32}}, 1));
    CHECK(!render_area_covers(d, 0, 1, 0, 4, full, 4));  // a mipped image: a view of one mip never covers it
    const ImageDesc arr = img(VK_FORMAT_R8G8B8A8_UNORM, 64, 32, 1, 4);
    CHECK(render_area_covers(arr, 0, 1, 0, VK_REMAINING_ARRAY_LAYERS, full, 4));
    CHECK(!render_area_covers(arr, 0, 1, 0, 4, full, 1));  // renders one layer of four
    CHECK(!render_area_covers(arr, 0, 1, 1, 3, full, 3));
    CHECK(view_covers_image(arr, 0, VK_REMAINING_MIP_LEVELS, 0, 4));
}
