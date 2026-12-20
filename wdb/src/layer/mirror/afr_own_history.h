// AFR: each card keeps its own history (DECISIONS ruling 66, docs/AFR.md 17.15), pure logic. With WDB_AFR_HISTORY=own, an image
// that dependency synchronisation would copy at a change of owner is left alone once both devices write it in their own frames
// (written in at least three quarters of the frames each device owns: a history image). It is copied one last time when it first
// qualifies, so that neither device starts from contents it never had, and never again. An image written less often (rendered once
// at loading, refreshed every few seconds, or written by one device only, as the two halves of a ping-pong pair under ab) keeps
// being synchronised. A profile line policy=own says the same for one image whatever the switch says. No Vulkan here: unit tests
// in tests/unit/test_afr_own_history.cpp; the runtime is afr_depsync.cpp (on_present).
#pragma once

#include <cstdint>
#include <cstring>

namespace wdb::mirror::afr::dsync::own {

// OwnPairs (ruling 68.10, docs/AFR.md 17.19): everything Own does, and ping-pong pairs too (pair_decide below).
enum class Knob : uint8_t { Sync, Own, OwnPairs };
inline const char* to_string(Knob k) { return k == Knob::OwnPairs ? "own_pairs" : k == Knob::Own ? "own" : "sync"; }
// "" (unset) and "sync" are Sync, "own" is Own, "own_pairs" is OwnPairs; anything else is false (the caller warns and keeps sync).
inline bool parse_knob(const char* s, Knob* out) {
    if (!s || !*s || !std::strcmp(s, "sync")) return *out = Knob::Sync, true;
    if (!std::strcmp(s, "own")) return *out = Knob::Own, true;
    if (!std::strcmp(s, "own_pairs")) return *out = Knob::OwnPairs, true;
    return false;
}
// In-place histories kept own (ruling 66): own and own_pairs. Ping-pong pairs (ruling 68.10): own_pairs only.
inline bool inplace_on(Knob k) { return k == Knob::Own || k == Knob::OwnPairs; }
inline bool pairs_on(Knob k) { return k == Knob::OwnPairs; }

// How often each device wrote the image in the frames it owned (owner changes and same-owner presents alike).
struct Freq {
    uint32_t seen[2] = {0, 0};  // presents of frames device d owned, at which the image's writes were known
    uint32_t writ[2] = {0, 0};  // ... after which it had been written
    // Ruling 68.10a (own_pairs only): ... in which the recon saw the image's first access be a read of an earlier frame's write
    // (a frame-to-frame read edge, dep::ResCounts::e_read). Descriptor reads the recon does not resolve are not seen.
    uint32_t rd[2] = {0, 0};
};
inline void note_read(Freq& f, uint32_t owner, bool read) {
    if (owner <= 1 && read) ++f.rd[owner];
}
inline void note(Freq& f, uint32_t owner, bool written) {
    if (owner > 1) return;
    ++f.seen[owner];
    f.writ[owner] += written ? 1u : 0u;
}
inline constexpr uint32_t kMinSeen = 4;  // frames of each device looked at before the image can qualify
// Both devices wrote it in at least three quarters of their own frames, each looked at kMinSeen times or more.
inline bool qualifies(const Freq& f, uint32_t min_seen = kMinSeen) {
    for (uint32_t d = 0; d < 2; ++d)
        if (f.seen[d] < min_seen || 4ull * f.writ[d] < 3ull * f.seen[d]) return false;
    return true;
}

enum class State : uint8_t { Sync, Own };
// At a present after which the next frame belongs to the other device, for an image that has channels. st: its state; forced:
// a profile line said policy=own; switch_on: WDB_AFR_HISTORY=own; due: the normal decision would copy it now (written by the
// owner since the reader's copy was current). Returns what to do:
//   Skip   - kept own: nothing is copied (counted as a transfer not made when due)
//   Last   - this owner change is its last synchronisation: the normal decision runs (the copy if due, else the reader is current),
//            then it is kept own
//   Normal - synchronised as before
enum class Act : uint8_t { Normal, Last, Skip };
inline Act at_owner_change(State st, bool forced, bool switch_on, const Freq& f, bool due) {
    if (st == State::Own) return Act::Skip;
    if (forced) return due ? Act::Last : Act::Normal;  // a profile's own: after its first write reached the other device
    if (switch_on && qualifies(f)) return Act::Last;
    return Act::Normal;
}

// ---- Ruling 68.10: own history for ping-pong pairs (WDB_AFR_HISTORY=own_pairs, profile policy=own_pair) -------------------
// Under ab, frame k writes H[k % 2] and reads H[(k + 1) % 2]: device A only ever writes one half, B only the other, and every
// frame needs the other card's half. A pair qualifies when two synchronised images of one signature are each written in at least
// three quarters of one device's own frames and never in the other's, by different devices, and no third image of that signature
// is written by one device only. Then the half the reader needs is copied across one last time (the normal decision at that
// owner change, Act::Last), and from then on, after each of its own frames, the owner copies the half it just wrote into the
// partner ON THE SAME CARD (afr_depsync.cpp pairs_copy): its next frame, two frames later, reads its own two-frames-old history.
// Nothing of the pair crosses the cards again. The picture is approximate by design (two interleaved accumulations).

// The device that wrote the image in at least 3/4 of its own frames while the other device never wrote it (both looked at
// min_seen times or more), or -1.
inline int sole_writer(const Freq& f, uint32_t min_seen = kMinSeen) {
    if (f.seen[0] < min_seen || f.seen[1] < min_seen) return -1;
    for (uint32_t d = 0; d < 2; ++d)
        if (f.writ[d ^ 1u] == 0 && f.writ[d] > 0 && 4ull * f.writ[d] >= 3ull * f.seen[d]) return static_cast<int>(d);
    return -1;
}
// Written by exactly one of the devices (at any rate): a candidate half, or a third image that makes the signature ambiguous.
inline bool one_sided(const Freq& f) { return (f.writ[0] == 0) != (f.writ[1] == 0); }

// Why an image (or a signature) does not pair. Static reasons come from the image itself and its profile line; the others from
// the write counters of every synchronised image of the signature.
enum class PairWhy : uint8_t {
    Pair,         // a pair
    Unseen,       // fewer than kMinSeen frames of either device looked at: not decided yet
    NoPair,       // fewer than two images written by one device only (an in-place history, or nothing alternating)
    Rotating,     // three or more images of the signature written by both devices (a pool of targets that rotates)
    BothWriters,  // an image written in both devices' frames (a writer on both devices)
    Rare,         // written by one device only, but in fewer than 3/4 of its frames
    SameWriter,   // both halves written by the same device
    Third,        // more than two images of the signature written by one device only: which two pair is ambiguous
    Partial,      // a partial write was seen (the recon's rmw / uav counts), or the profile names a subset of its levels or layers
    Sparse,       // a sparse image
    Alias,        // created with ALIAS_BIT (its memory may be another resource's)
    Planar,       // a multi-planar format (a plane-by-plane copy: not done here)
    Profile,      // its profile line says otherwise (policy=own: kept own in place; when=always: its writes are not visible)
    ProfileHalf,  // only one half has policy=own_pair while WDB_AFR_HISTORY is not own_pairs
    Layout,       // a layout the same-card copy cannot use (unknown, preinitialized)
    ReadPattern,  // ruling 68.10a: the recon sees reads of the halves, but not the history pattern (each device reads the half the
                  // other device writes, and not first the half it writes itself)
    kCount
};
inline const char* to_string(PairWhy w) {
    static const char* const s[] = {"pair",    "unseen", "no_pair", "rotating", "both_writers", "rare",    "same_writer", "third",
                                    "partial", "sparse", "alias",   "planar",   "profile",      "profile_half", "layout", "read_pattern"};
    const auto i = static_cast<uint32_t>(w);
    return i < static_cast<uint32_t>(PairWhy::kCount) ? s[i] : "?";
}
// Refusals that do not go away by playing on (logged once, counted as refused).
inline bool final_refusal(PairWhy w) {
    return w == PairWhy::Third || w == PairWhy::Partial || w == PairWhy::Sparse || w == PairWhy::Alias || w == PairWhy::Planar || w == PairWhy::Profile ||
           w == PairWhy::ProfileHalf || w == PairWhy::Rotating;
}

// One synchronised image of a signature, as pair_decide sees it. bad: a static refusal of the image itself (PairWhy::Pair when
// none); forced: its profile line says policy=own_pair.
struct PairCand {
    Freq f;
    PairWhy bad = PairWhy::Pair;
    bool forced = false;
};
struct PairPick {
    PairWhy why = PairWhy::NoPair;
    int x = -1, y = -1;  // indices into the candidates: x written by device A, y by device B (when why == Pair)
    bool reads_seen = false;  // ruling 68.10a: the recon saw reads of either half (AFR_DEP_OWNPAIR reads=seen|blind)
};
// Ruling 68.10a. Does the recon see reads of the pair at all (any read edge of either half)? Blind applications (descriptor reads
// the recon does not resolve) see none: such a pair may still qualify under the explicit switch (the docs warn).
inline bool reads_seen(const Freq& x, const Freq& y) { return (x.rd[0] | x.rd[1] | y.rd[0] | y.rd[1]) != 0; }
// The history read pattern of one half h written by device w (only when reads are seen): the other device reads it first in at
// least half of its frames, and w itself reads it first in at most one in eight of its own (w writes it, it reads the partner).
inline bool history_read(const Freq& h, uint32_t w) {
    const uint32_t o = w ^ 1u;
    return h.seen[o] > 0 && 2ull * h.rd[o] >= h.seen[o] && 8ull * h.rd[w] <= h.seen[w];
}
// The decision for every synchronised image of one signature that is not yet kept own (n of them). switch_on:
// WDB_AFR_HISTORY=own_pairs. A pair needs exactly two one-sided images, written each by a different device in at least 3/4 of its
// frames; a third one-sided image refuses the signature; so do three or more images written by both devices (a rotating pool).
inline PairPick pair_decide(const PairCand* c, uint32_t n, bool switch_on, uint32_t min_seen = kMinSeen) {
    PairPick p;
    uint32_t sided = 0, both = 0, unseen = 0;
    int idx[2] = {-1, -1};
    for (uint32_t i = 0; i < n; ++i) {
        if (c[i].f.seen[0] < min_seen || c[i].f.seen[1] < min_seen) {
            ++unseen;
            continue;
        }
        if (one_sided(c[i].f)) {
            if (sided < 2) idx[sided] = static_cast<int>(i);
            ++sided;
        } else if (c[i].f.writ[0] && c[i].f.writ[1]) {
            ++both;
        }
    }
    if (sided > 2) return p.why = PairWhy::Third, p;
    if (sided < 2) {
        if (n >= 3 && both >= 3) return p.why = PairWhy::Rotating, p;
        if (unseen) return p.why = PairWhy::Unseen, p;
        return p.why = both && sided ? PairWhy::BothWriters : PairWhy::NoPair, p;
    }
    // Exactly two one-sided images. A third image written by both devices does not stop them (a G-buffer of the same size and
    // format), but an image of the signature not yet seen often enough may still turn out one-sided: wait for it.
    if (unseen) return p.why = PairWhy::Unseen, p;
    const int wa = sole_writer(c[idx[0]].f, min_seen), wb = sole_writer(c[idx[1]].f, min_seen);
    if (wa < 0 || wb < 0) return p.why = PairWhy::Rare, p;
    if (wa == wb) return p.why = PairWhy::SameWriter, p;
    for (int k : idx)
        if (c[k].bad != PairWhy::Pair) return p.why = c[k].bad, p;
    // Ruling 68.10a (review 4 P2): two unrelated images refreshed in alternate frames have the same write counters as a ping-pong
    // history. Where the recon sees reads, the history pattern is required too: x written / y read in A's frames, the reverse in B's.
    p.reads_seen = reads_seen(c[idx[0]].f, c[idx[1]].f);
    if (p.reads_seen && (!history_read(c[idx[0]].f, static_cast<uint32_t>(wa)) || !history_read(c[idx[1]].f, static_cast<uint32_t>(wb))))
        return p.why = PairWhy::ReadPattern, p;
    if (!switch_on && !(c[idx[0]].forced && c[idx[1]].forced)) return p.why = c[idx[0]].forced || c[idx[1]].forced ? PairWhy::ProfileHalf : PairWhy::NoPair, p;
    p.why = PairWhy::Pair;
    p.x = wa == 0 ? idx[0] : idx[1];
    p.y = wa == 0 ? idx[1] : idx[0];
    return p;
}

// Review 4 P3: whether a present takes the pairs' step (new pairs, each pair's copy decision): an owner change of the folded
// frames (exec=owner, owner 0 or 1), and never in an audit frame (both devices executed it and A presents it: the owner is 0
// whatever the pattern says), before the first pair too (pairs_audit handles the pairs kept own there).
inline bool pairs_step_due(bool fold, bool owner_change, bool was_audit) { return fold && owner_change && !was_audit; }

// At the present of a frame of `owner` (0 or 1), for a pair kept own: what the frame did to the halves. x_wrote: the owner's half
// (the one whose sole writer is the owner) was written in this frame; y_wrote: the other half was. Copy: the owner's half goes into
// the partner on the owner's card; Idle: nothing written, nothing to do (the partner already holds the owner's last write);
// Break: the owner wrote the half the other device writes: no longer a pair (both go back to synchronisation).
enum class PairStep : uint8_t { Copy, Idle, Break };
inline PairStep pair_step(bool x_wrote, bool y_wrote) {
    if (y_wrote) return PairStep::Break;
    return x_wrote ? PairStep::Copy : PairStep::Idle;
}
// After a break, which device holds each half's newest contents (dep::dev_bit form: 1 A, 2 B): the owner when it wrote the half in
// this frame, else the half's own writer (its copy on the other device is a same-card copy, never the newest).
inline uint8_t broken_cur(uint32_t writer, uint32_t owner, bool wrote_now) { return static_cast<uint8_t>(1u << ((wrote_now ? owner : writer) & 1u)); }

}  // namespace wdb::mirror::afr::dsync::own
