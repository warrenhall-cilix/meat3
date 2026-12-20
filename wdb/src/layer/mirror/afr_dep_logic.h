// AFR Stage 2b (P6), pure logic of dependency synchronisation: per-image currency ("newest content on device") and
// layouts driven by the event log of each submitted command buffer, the end-of-frame transfer decision, the
// claim-then-submit copy-in protocol, the bridge's timeline bookkeeping and job queue, fence tickets that never name a
// recycled fence, slot and lifetime containers, and copy plans. No Vulkan calls and no layer state (Vulkan types only),
// so all of it is unit-tested (tests/unit/test_afr_dep_logic.cpp).
// Design: docs/stage2b/P6-depsync-audit.md sections 3, 5, 6 with the binding corrections of P6-depsync-audit.critique.md;
// how the layer calls it: docs/stage2b/P6-depsync-audit.integration.md.
#pragma once

#include <vulkan/vulkan.h>
#include <vulkan/utility/vk_format_utils.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <initializer_list>
#include <cstdint>
#include <memory>
#include <mutex>
#include <new>
#include <utility>
#include <vector>

#include "layer/mirror/afr_dep_profile.h"

namespace wdb::mirror::afr::dep {

inline constexpr uint8_t kDevA = 1, kDevB = 2, kDevBoth = 3;
inline constexpr uint8_t dev_bit(uint32_t d) { return d ? kDevB : kDevA; }
inline const char* dev_mask_name(uint8_t m) {
    static const char* const k[] = {"none", "a", "b", "both"};
    return k[m & 3];
}

// ---- record-time events (CbEntry::dep log) --------------------------------------------------------------
enum EvKind : uint8_t { kEvLayout = 1, kEvWrite = 2, kEvDiscard = 3, kEvPossibleWrite = 4 };
enum EvFlag : uint8_t {
    kFull = 1,    // the write provably covers every mip, layer and aspect
    kRender = 2,  // render class: only the full variant executes it (D4); without it the xfer variant does too
    kWhole = 4,   // a layout event covering the whole image
    kHasSrc = 8,  // a copy / blit / resolve whose source is a slotted image (src_slot, src gen in `layout`)
    kSomeUndef = 16,  // a write that left some aspect undefined (storeOp DONT_CARE on one aspect): the audit skips it
};
struct DepEv {
    uint16_t slot, gen;
    uint8_t kind, flags;
    uint16_t src_slot;
    uint32_t layout;  // kEvLayout: the new VkImageLayout. kEvWrite with kHasSrc: the source's slot generation.
};
static_assert(sizeof(DepEv) == 12, "DepEv is appended on the recording path: keep it 12 bytes");

// Where each half of one application command buffer ran (SubmitTrace exec bits, written by b_cb_for).
inline constexpr uint8_t kExecAFull = 1, kExecAXfer = 2, kExecBFull = 4, kExecBXfer = 8;
// Devices that executed an event: the full variant executes everything, the xfer variant only non-render events.
inline uint8_t executed_by(uint8_t exec, uint8_t ev_flags) {
    const bool render = (ev_flags & kRender) != 0;
    uint8_t e = 0;
    if ((exec & kExecAFull) || ((exec & kExecAXfer) && !render)) e |= kDevA;
    if ((exec & kExecBFull) || ((exec & kExecBXfer) && !render)) e |= kDevB;
    return e;
}

// ---- currency rules C1-C3 (spec 5.3) ------------------------------------------------------------------------
struct WriteResult {
    uint8_t cur;
    bool diverged;          // no device holds the newest content any more
    bool partial_on_stale;  // a partial write ran on a device that was stale
};
// exec_src: the devices that executed the write minus those on which a slotted source was stale.
inline WriteResult apply_write(uint8_t cur, uint8_t exec, uint8_t exec_src, bool full) {
    WriteResult r{cur, false, false};
    if (!exec) return r;
    r.cur = full ? exec_src : static_cast<uint8_t>(exec_src & cur);  // C1 / C2
    r.diverged = r.cur == 0;
    r.partial_on_stale = !full && (exec & ~cur & kDevBoth) != 0;
    return r;
}
// C3: undefined content is the newest content everywhere.
inline uint8_t apply_discard(uint8_t cur, uint8_t exec) { return exec ? kDevBoth : cur; }

// The tracker part of a slot (DepImage), guarded by DepDev::mu. Layouts are VkImageLayout values.
struct Currency {
    uint8_t cur = kDevBoth;  // devices holding the newest content
    uint32_t layout_log = VK_IMAGE_LAYOUT_UNDEFINED;  // the application's layout after the last submitted command buffer
    uint32_t layout_dev[2] = {VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_UNDEFINED};
    bool mixed_log = false;               // a partial barrier left the logical layout differing per subresource
    bool mixed_dev[2] = {false, false};   // the same per device: no copy, no readback until a whole-image layout event
    bool undefined = false;               // critique 8: contents undefined (discard, storeOp DONT_CARE) since `undefined_since`
    uint64_t undefined_since = 0;
    uint64_t ver = 0;                     // bumped on every applied write or discard
    uint64_t layout_ver = 0;              // bumped on every applied layout event (finish_copyin checks it)
    uint64_t write_frame = ~uint64_t{0};
    uint8_t wrote_in_frame = 0;           // devices that applied a write in write_frame
    uint64_t last_q = 0;                  // A queue (as an integer key) of the last applied write; 0 = unknown
    uint32_t last_family = UINT32_MAX;
    // Diagnostics only: per device, the queue and t_in value of the last applied submit that wrote or barriered the
    // image. Not a wait target: reads (sampling) leave no event, and one entry cannot hold two queues' uses. The
    // copy-in's wait for other queues' use (critique 1) is JoinBook::use_waits.
    uint64_t last_use_q[2] = {0, 0};
    uint64_t last_use_serial[2] = {0, 0};
    bool diverged_logged = false;
    // statistics
    uint64_t writes = 0, possible_writes = 0, discards = 0, diverged = 0, partial_on_stale = 0;
};

struct SubmitCtx {
    uint64_t queue = 0;   // the A queue handle as an integer (the key of everything per queue)
    uint32_t family = UINT32_MAX;
    uint64_t frame = 0;   // afr->frame at the submit
    uint64_t serial = 0;  // this submit's value on its queue's t_in timeline (JoinBook::advance), which the submit signals
};
struct ApplyStats {
    uint64_t events = 0, dead = 0, writes = 0, possible_writes = 0, discards = 0, layouts = 0, diverged_new = 0, partial_on_stale = 0;
};

// Applies one event to its slot. src: the source slot's currency for kHasSrc (nullptr: untracked or dead, taken as
// current everywhere, which is optimistic and documented). Returns true when the image newly diverged (log it once).
inline bool apply_event(Currency& s, const DepEv& ev, uint8_t exec, const Currency* src, const SubmitCtx& ctx, ApplyStats& st) {
    const uint8_t e = executed_by(exec, ev.flags);
    ++st.events;
    for (uint32_t d = 0; d < 2; ++d) {
        if (e & dev_bit(d)) {
            s.last_use_q[d] = ctx.queue;
            s.last_use_serial[d] = ctx.serial;
        }
    }
    switch (ev.kind) {
        case kEvLayout: {
            ++st.layouts;
            ++s.layout_ver;
            const bool whole = (ev.flags & kWhole) != 0;
            for (uint32_t d = 0; d < 2; ++d) {
                if (!(e & dev_bit(d))) continue;
                if (whole) {
                    s.layout_dev[d] = ev.layout;
                    s.mixed_dev[d] = false;
                } else if (ev.layout != s.layout_dev[d]) {
                    s.mixed_dev[d] = true;
                }
            }
            // The logical layout follows every layout event whoever executed it (it is the application's view).
            if (whole) s.mixed_log = false;
            else if (ev.layout != s.layout_log) s.mixed_log = true;
            s.layout_log = ev.layout;
            return false;
        }
        case kEvDiscard: {
            if (!e) return false;
            ++st.discards;
            ++s.discards;
            s.cur = apply_discard(s.cur, e);
            s.undefined = true;
            s.undefined_since = ctx.frame;
            ++s.ver;
            return false;
        }
        case kEvWrite:
        case kEvPossibleWrite: {
            if (!e) return false;
            uint8_t e_src = e;
            if ((ev.flags & kHasSrc) && src) e_src = static_cast<uint8_t>(e & src->cur);
            const bool full = ev.kind == kEvWrite && (ev.flags & kFull);
            const WriteResult r = apply_write(s.cur, e, e_src, full);
            s.cur = r.cur;
            if (r.partial_on_stale) {
                ++s.partial_on_stale;
                ++st.partial_on_stale;
            }
            bool newly = false;
            if (r.diverged) {
                ++s.diverged;
                if (!s.diverged_logged) {
                    s.diverged_logged = true;
                    newly = true;
                    ++st.diverged_new;
                }
            }
            if (s.write_frame != ctx.frame) s.wrote_in_frame = 0;
            s.write_frame = ctx.frame;
            s.wrote_in_frame = static_cast<uint8_t>(s.wrote_in_frame | e);
            s.last_q = ctx.queue;
            s.last_family = ctx.family;
            // A partial write keeps an undefined image undefined; a full one makes it defined, unless it left an
            // aspect undefined.
            if (ev.flags & kSomeUndef) {
                if (!s.undefined) s.undefined_since = ctx.frame;
                s.undefined = true;
            } else if (full) {
                s.undefined = false;
            }
            ++s.ver;
            if (ev.kind == kEvWrite) {
                ++s.writes;
                ++st.writes;
            } else {
                ++s.possible_writes;
                ++st.possible_writes;
            }
            return newly;
        }
        default: return false;
    }
}

// Applies one command buffer's log in recording order. lookup(slot, gen) -> Currency* (nullptr when the slot is dead
// or its generation moved on). on_diverged(slot) is called once per image when it first diverges.
template <class Lookup, class OnDiverged>
inline void apply_log(const DepEv* ev, size_t n, uint8_t exec, const SubmitCtx& ctx, Lookup&& lookup, OnDiverged&& on_diverged, ApplyStats& st) {
    for (size_t i = 0; i < n; ++i) {
        Currency* s = lookup(ev[i].slot, ev[i].gen);
        if (!s) {
            ++st.dead;
            continue;
        }
        const Currency* src = nullptr;
        if (ev[i].kind == kEvWrite && (ev[i].flags & kHasSrc)) src = lookup(ev[i].src_slot, static_cast<uint16_t>(ev[i].layout));
        if (apply_event(*s, ev[i], exec, src, ctx, st)) on_diverged(ev[i].slot);
    }
}

// ---- render-scope attachments (record time) ------------------------------------------------------------------
// What one attachment of a render scope contributes (critique 8): storeOp DONT_CARE leaves the contents undefined, so it
// is a discard, not a write. storeOp NONE leaves them undefined too when the pass wrote the attachment; record time
// cannot see shader writes, so NONE with loadOp LOAD or NONE is taken as a read-only attachment (the usual reason for
// NONE) and produces nothing, while NONE with loadOp CLEAR or DONT_CARE (the load itself wrote) counts as DONT_CARE.
// A store of one aspect next to an undefined other aspect is a write flagged kSomeUndef: currency follows the stored
// aspect, and the audit skips the image as undefined until a write that leaves nothing undefined.
// For a depth-stencil image pass both aspects (present = false for an aspect the format lacks). The events are
// returned in order into out[0..3); returns the count. Every event carries kRender. covers: the view and the render area
// cover the image (render_area_covers); view_covers_image: the view alone does (an initialLayout UNDEFINED transition
// and the final layout apply to the whole view, whatever the render area).
struct AspectOps {
    bool present = false;
    uint32_t load = 0, store = 0;  // VkAttachmentLoadOp / VkAttachmentStoreOp
};
inline uint32_t attachment_events(AspectOps a0, AspectOps a1, bool initial_undefined, bool covers, bool has_final_layout,
                                  uint32_t final_layout, bool view_covers_image, uint16_t slot, uint16_t gen, DepEv* out) {
    uint32_t n = 0;
    auto push = [&](uint8_t kind, uint8_t flags, uint32_t layout) { out[n++] = DepEv{slot, gen, kind, flags, 0, layout}; };
    if (initial_undefined && view_covers_image) push(kEvDiscard, kRender, 0);
    bool any_store = false, any_undef = false, full = covers;
    for (const AspectOps* a : {&a0, &a1}) {
        if (!a->present) continue;
        const bool overwrites = a->load == VK_ATTACHMENT_LOAD_OP_CLEAR || a->load == VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        if (a->store == VK_ATTACHMENT_STORE_OP_STORE) {
            any_store = true;
            if (!overwrites) full = false;
        }
        if (a->store == VK_ATTACHMENT_STORE_OP_DONT_CARE || (a->store == VK_ATTACHMENT_STORE_OP_NONE && overwrites)) any_undef = true;
    }
    if (any_store) push(kEvWrite, static_cast<uint8_t>(kRender | (full ? kFull : 0) | (any_undef ? kSomeUndef : 0)), 0);
    else if (any_undef && covers) push(kEvDiscard, kRender, 0);
    else if (any_undef) push(kEvPossibleWrite, kRender | kSomeUndef, 0);  // part of the image became undefined: a partial change
    if (has_final_layout) push(kEvLayout, static_cast<uint8_t>(kRender | (view_covers_image ? kWhole : 0)), final_layout);
    return n;
}

// ---- end-of-frame decision (spec 6.1) ---------------------------------------------------------------------
struct SchedIn {
    uint8_t cur;
    uint8_t owner_dev;  // kDevA / kDevB: the writer whose present this is
    uint8_t next_exec;  // devices executing the next frame (both: audit, AFR off, exec=both)
    Policy policy;
    When when;
    bool copyable;
    bool owner_rendered;  // the owner executed at least one render command buffer in the frame
};
struct SchedOut {
    enum Kind : uint8_t { None, Transfer, Diverged, Uncopyable, NotOnWriter } kind = None;
    uint8_t to = 0;
    uint8_t cur_after_always = 0;  // cur after the when=always write (store it back)
};
inline const char* to_string(SchedOut::Kind k) {
    static const char* const s[] = {"none", "transfer", "diverged", "uncopyable", "not_on_writer"};
    return s[k];
}
// Staleness drives transfers, not the write: an image current only on the writer is sent to a stale reader of the next
// frame even when the writer did not write it in this frame. NotOnWriter: the reader is stale but the writer is stale
// too (a skipped transfer earlier); counted, the next frame of the device that holds it repairs it.
inline SchedOut decide(const SchedIn& in) {
    SchedOut o;
    uint8_t cur = in.cur;
    if (in.policy == Policy::Transfer && in.when == When::Always && in.owner_rendered)
        cur = apply_write(cur, in.owner_dev, in.owner_dev, false).cur;  // an invisible partial write by the owner
    o.cur_after_always = cur;
    if (in.policy != Policy::Transfer) return o;
    if (!cur) {
        o.kind = SchedOut::Diverged;
        return o;
    }
    const uint8_t stale = static_cast<uint8_t>(in.next_exec & ~cur & kDevBoth);
    if (!stale) return o;
    if (!(cur & in.owner_dev) || stale != static_cast<uint8_t>(kDevBoth & ~in.owner_dev)) {
        o.kind = SchedOut::NotOnWriter;
        return o;
    }
    if (!in.copyable) {
        o.kind = SchedOut::Uncopyable;
        return o;
    }
    o.kind = SchedOut::Transfer;
    o.to = stale;
    return o;
}
// Skips of spec 6.1 step 4 (the image stays stale). w: 0 = A, 1 = B. nullptr: no skip.
inline const char* transfer_skip(const Currency& s, uint32_t w, bool exclusive, bool unissued_pending_to_writer) {
    if (s.mixed_dev[w] || s.mixed_log || s.layout_dev[w] == VK_IMAGE_LAYOUT_UNDEFINED || s.layout_dev[w] == VK_IMAGE_LAYOUT_PREINITIALIZED)
        return "layout";
    if (exclusive && s.last_family == UINT32_MAX) return "family";
    if (unissued_pending_to_writer) return "pending";
    return nullptr;
}

inline bool is_audit_frame(uint64_t f, uint32_t every) { return every > 0 && f >= every && f % every == 0; }

// Critique 12: the audit decision for frame f+1 is made once, at the present of f, and only copied by end_present.
struct AuditDecision {
    bool audit = false;
    bool skipped_busy = false;  // it would have been an audit frame, but the previous audit is still being compared
};
inline AuditDecision decide_audit(uint64_t next_frame, uint32_t every, bool afr_on, bool audit_busy) {
    AuditDecision a;
    if (!afr_on || !is_audit_frame(next_frame, every)) return a;
    if (audit_busy) a.skipped_busy = true;
    else a.audit = true;
    return a;
}

// ---- copy-in claims (critique 2) and the per-queue join ------------------------------------------------------
// One pending copy-in per image per reader device. Reserved: a bridge job was assigned a value but not yet pushed
// (nothing may wait for it). Pending: pushed, the reader's next first submit may claim it. Issuing: claimed by one
// thread, which records and submits the copy-in; nobody else can claim it.
// The claim in flight is kept apart (issuing / issuing_failed) because a newer reservation may replace the pending
// fields while the claimer is still recording: a bridge failure of the claimed job must still reach the claimer.
struct PendingIn {
    enum class St : uint8_t { None, Reserved, Pending, Issuing } st = St::None;
    uint8_t from = 0, slot = 0;
    uint64_t v = 0;      // t_bridge[reader] value the copy-in waits for
    uint64_t frame = 0;  // first frame whose submits may issue it
    uint64_t job = 0;    // bridge job id (0 = none)
    uint64_t ver = 0;    // Currency::ver when scheduled: a copy-in of an outdated version never claims currency
    // Set by claim() into the claimer's copy: the layout the copy-in's trailing barrier restores, and the layout
    // version it was read at (a layout event applied before the finish makes the device layout unknown).
    uint32_t layout = 0;
    bool layout_mixed = false;
    uint64_t layout_ver = 0;
    // The job a claimer is issuing (0: none) and whether that job failed meanwhile (its copy-in copies garbage).
    uint64_t issuing = 0;
    bool issuing_failed = false;
};
// Step 7 of on_present (under DepDev::mu, before the push). Returns true when an entry was superseded. A claim in
// flight is kept: its claimer still finishes it.
inline bool reserve_pending(PendingIn& p, uint64_t job, uint64_t v, uint8_t from, uint8_t slot, uint64_t frame, uint64_t ver) {
    const bool superseded = p.st == PendingIn::St::Reserved || p.st == PendingIn::St::Pending;
    const uint64_t issuing = p.issuing;
    const bool failed = p.issuing_failed;
    p = PendingIn{};
    p.st = PendingIn::St::Reserved;
    p.from = from;
    p.slot = slot;
    p.v = v;
    p.frame = frame;
    p.job = job;
    p.ver = ver;
    p.issuing = issuing;
    p.issuing_failed = failed;
    return superseded;
}
// After the push succeeded (under mu). False when the entry was meanwhile superseded or dropped by a bridge failure.
inline bool promote_pending(PendingIn& p, uint64_t job) {
    if (p.job != job || p.st != PendingIn::St::Reserved) return false;
    p.st = PendingIn::St::Pending;
    return true;
}
// Clears the pending fields and keeps a claim in flight.
inline void drop_pending(PendingIn& p) {
    const uint64_t issuing = p.issuing;
    const bool failed = p.issuing_failed;
    p = PendingIn{};
    p.issuing = issuing;
    p.issuing_failed = failed;
}
// The push failed (under mu): the entry is dropped; the caller completes the value in the TimelineBook.
inline void revert_pending(PendingIn& p, uint64_t job) {
    if (p.job == job && p.st == PendingIn::St::Reserved) drop_pending(p);
}
// Not while an earlier claim is still being issued: two copy-ins of one image on two queues would be unordered on the
// GPU. The later one is claimed by a later submit.
inline bool claimable(const PendingIn& p, uint64_t frame, bool concurrent, uint32_t last_family, uint32_t queue_family) {
    return p.st == PendingIn::St::Pending && !p.issuing && p.frame <= frame && (concurrent || last_family == queue_family);
}
// Claim under mu: from here on no other thread issues this copy-in. Returns the claimed copy (the thread's ticket),
// which carries the layout the trailing barrier must restore (record exactly claimed.layout, not a later layout_log).
inline PendingIn claim(PendingIn& p, const Currency& s) {
    p.st = PendingIn::St::Issuing;
    p.issuing = p.job;
    p.issuing_failed = false;
    PendingIn c = p;
    c.layout = s.layout_log;
    c.layout_mixed = s.mixed_log;
    c.layout_ver = s.layout_ver;
    return c;
}
// After the prelude was submitted (ok) or failed (under mu). alive: the slot's generation is unchanged (critique 6:
// re-checked before the submit too). Returns true when the reader became current. Not when the bridge job failed
// while the copy-in was being issued (it copied garbage), nor when a write or discard was applied since scheduling.
// A layout event applied since the claim leaves the device layout unknown (mixed) until the next whole-image event:
// the GPU order of that barrier and this copy-in's trailing barrier is not known here.
inline bool finish_copyin(PendingIn& p, const PendingIn& claimed, bool ok, bool alive, Currency& s, uint32_t d) {
    bool poisoned = false;
    if (p.issuing == claimed.job) {
        poisoned = p.issuing_failed;
        p.issuing = 0;
        p.issuing_failed = false;
    }
    if (p.job == claimed.job && p.st == PendingIn::St::Issuing) drop_pending(p);
    if (!ok || !alive) return false;
    // The copy-in's barriers ran whatever its content: the device layout follows them.
    if (s.layout_ver == claimed.layout_ver && !claimed.layout_mixed) {
        s.layout_dev[d] = claimed.layout;
        s.mixed_dev[d] = false;
    } else {
        s.mixed_dev[d] = true;
    }
    if (poisoned || s.ver != claimed.ver) return false;
    s.cur = static_cast<uint8_t>(s.cur | dev_bit(d));
    return true;
}
// A bridge job failed (under mu). Not yet claimed: dropped. Being issued: poisoned, the claimer's finish claims nothing.
// Issued and finished (the copy-in copied garbage): the reader is stale, but only when no later write was applied since
// the job was scheduled (critique 3: else a newer write's bit would be cleared).
enum class FailMark : uint8_t { Dropped, Poisoned, Cleared, Kept };
inline const char* to_string(FailMark m) {
    static const char* const s[] = {"dropped", "poisoned", "cleared", "kept"};
    return s[static_cast<uint8_t>(m)];
}
inline FailMark bridge_failed(PendingIn& p, uint64_t job, uint64_t ver_at_sched, Currency& s, uint32_t to) {
    if (p.job == job && (p.st == PendingIn::St::Reserved || p.st == PendingIn::St::Pending)) {
        drop_pending(p);  // keeps a claim in flight of an earlier job
        return FailMark::Dropped;
    }
    if (p.issuing == job) {
        p.issuing_failed = true;
        return FailMark::Poisoned;
    }
    if (s.ver != ver_at_sched) return FailMark::Kept;
    s.cur = static_cast<uint8_t>(s.cur & ~dev_bit(to));
    return FailMark::Cleared;
}

// Per device: one t_in timeline per queue (keyed by the A queue handle; critique 9), advanced by every tracked submit on
// that queue, and what each queue has joined. Every half-submit on the device takes the next value under DepDev::mu
// (inside its queue mutex, so a queue's values are signalled in submission order) and signals it: the application's
// batch, or the copy-in prelude batch, or, when the submit fails, a signal-only replacement, so no value is left that
// nobody signals. Two queues can claim copy-ins concurrently, and a timeline must only be signalled with increasing
// values, so one shared t_in per device (as the spec had it) could be signalled out of order; one per queue cannot.
//
// Waits (all GPU, wait-before-signal allowed): a submit joins every other queue's copy-in values it has not yet waited
// for (joins). A copy-in prelude additionally waits for every other queue's latest value (use_waits, critique 1): the
// copy-in overwrites an image that a submit on another queue may still read (sampling leaves no event, so no per-image
// record can say which queue last read it). Every wait names a value assigned earlier under DepDev::mu, together with
// the waiter's own value, so the waits form no cycle and each is bounded by the earlier submit (or its replacement).
// Guarded by DepDev::mu. A full book (kMaxQueues) refuses new queues: the caller degrades (see the integration note).
class JoinBook {
public:
    static constexpr int kMaxQueues = 16;
    struct Wait {
        int q;
        uint64_t v;
    };
    int index(uint64_t key) {
        for (int i = 0; i < n_; ++i)
            if (q_[i].key == key) return i;
        if (n_ == kMaxQueues) return -1;
        q_[n_] = Q{};
        q_[n_].key = key;
        return n_++;
    }
    int find(uint64_t key) const {
        for (int i = 0; i < n_; ++i)
            if (q_[i].key == key) return i;
        return -1;
    }
    // Every tracked submit on queue q without a copy-in: the value it signals on t_in[q] (also SubmitCtx::serial).
    uint64_t advance(int q) { return ++q_[q].v; }
    // A submit on queue q that carries copy-ins: the value its prelude signals. Other queues will join it.
    uint64_t claim(int q) {
        const uint64_t v = ++q_[q].v;
        q_[q].claimed = v;
        q_[q].seen[q] = v;
        return v;
    }
    // Every submit on queue q, after advance / claim: the other queues' copy-ins it has not yet waited for (written
    // into out, count returned), marked joined.
    int joins(int q, Wait* out) {
        int k = 0;
        for (int o = 0; o < n_; ++o) {
            if (o == q || q_[o].claimed <= q_[q].seen[o]) continue;
            out[k++] = Wait{o, q_[o].claimed};
            q_[q].seen[o] = q_[o].claimed;
        }
        return k;
    }
    // A copy-in prelude on queue q, after claim and joins (k waits already in out): raises or adds a wait for every
    // other queue's latest value. Returns the new count (at most size() - 1 entries in all).
    int use_waits(int q, Wait* out, int k) const {
        for (int o = 0; o < n_; ++o) {
            if (o == q || !q_[o].v) continue;
            int i = 0;
            while (i < k && out[i].q != o) ++i;
            if (i == k) out[k++] = Wait{o, q_[o].v};
            else out[i].v = std::max(out[i].v, q_[o].v);
        }
        return k;
    }
    uint64_t value(int q) const { return q_[q].v; }
    uint64_t claimed(int q) const { return q_[q].claimed; }
    uint64_t key(int q) const { return q_[q].key; }
    int size() const { return n_; }

private:
    struct Q {
        uint64_t key = 0, v = 0, claimed = 0;
        uint64_t seen[kMaxQueues] = {};
    };
    Q q_[kMaxQueues];
    int n_ = 0;
};

// ---- host-signalled timelines (t_bridge) -----------------------------------------------------------------------
// Values are reserved in order; each is completed exactly once (job done, job failed, push abandoned). The semaphore is
// signalled with the highest value below which everything is complete, so a waiter never passes a value whose data has
// not arrived, a reserved value is never left unsignalled (F13, critique 3), and signals only ever increase. Guarded by
// its own leaf mutex, held while the caller signals the value it returned (two threads may complete values).
class TimelineBook {
public:
    uint64_t reserve() { return ++assigned_; }
    // Returns the value to host-signal now (0: an earlier value is still outstanding, or nothing new). A second
    // completion of one value (a failure handler and the normal path both running) is ignored: kept twice, the copy
    // would stop the contiguous scan below for ever.
    uint64_t complete(uint64_t v) {
        if (v <= signalled_ || v > assigned_) return 0;
        if (std::binary_search(done_.begin(), done_.end(), v)) return 0;
        done_.insert(std::upper_bound(done_.begin(), done_.end(), v), v);
        uint64_t to = signalled_;
        size_t i = 0;
        while (i < done_.size() && done_[i] == to + 1) ++to, ++i;
        done_.erase(done_.begin(), done_.begin() + static_cast<std::ptrdiff_t>(i));
        if (to == signalled_) return 0;
        signalled_ = to;
        return to;
    }
    // Teardown (device_quiescing): every assigned value, whatever is outstanding. 0 when nothing to signal.
    uint64_t release_all() {
        done_.clear();
        if (signalled_ == assigned_) return 0;
        signalled_ = assigned_;
        return assigned_;
    }
    uint64_t assigned() const { return assigned_; }
    uint64_t signalled() const { return signalled_; }
    size_t outstanding() const { return static_cast<size_t>(assigned_ - signalled_); }

private:
    uint64_t assigned_ = 0, signalled_ = 0;
    std::vector<uint64_t> done_;  // completed values above signalled_, sorted (few: the bridge completes in order)
};

// ---- fixed rings ------------------------------------------------------------------------------------------------
// Not synchronised: the caller holds the owning mutex.
template <class T, size_t N>
class JobRing {
public:
    bool push(T v) {
        if (n_ == N) return false;
        buf_[(head_ + n_) % N] = std::move(v);
        ++n_;
        return true;
    }
    bool pop(T& out) {
        if (!n_) return false;
        out = std::move(buf_[head_]);
        head_ = (head_ + 1) % N;
        --n_;
        return true;
    }
    size_t size() const { return n_; }
    bool full() const { return n_ == N; }
    bool empty() const { return n_ == 0; }

private:
    T buf_[N]{};
    size_t head_ = 0, n_ = 0;
};

// The bridge's job queue: bounded, never grows (F9 / invariant 10), close() wakes everyone. push_wait is the bounded
// wait for space of spec 6.1 step 8, and is called with no other lock held (critique 3).
template <class T, size_t N>
class JobQueue {
public:
    enum class Push : uint8_t { Ok, Full, Closed };
    Push try_push(T v) {
        std::lock_guard<std::mutex> lk(mu_);
        return push_locked(std::move(v));
    }
    Push push_wait(T v, std::chrono::nanoseconds limit) {
        std::unique_lock<std::mutex> lk(mu_);
        if (!closed_ && ring_.full()) space_.wait_for(lk, limit, [&] { return closed_ || !ring_.full(); });
        return push_locked(std::move(v));
    }
    // False on timeout, or when closed and empty (the consumer then exits).
    bool pop_wait(T& out, std::chrono::nanoseconds slice) {
        std::unique_lock<std::mutex> lk(mu_);
        if (ring_.empty() && !closed_) ready_.wait_for(lk, slice, [&] { return closed_ || !ring_.empty(); });
        if (!ring_.pop(out)) return false;
        space_.notify_one();
        return true;
    }
    void close() {
        {
            std::lock_guard<std::mutex> lk(mu_);
            closed_ = true;
        }
        ready_.notify_all();
        space_.notify_all();
    }
    bool closed() const {
        std::lock_guard<std::mutex> lk(mu_);
        return closed_;
    }
    size_t size() const {
        std::lock_guard<std::mutex> lk(mu_);
        return ring_.size();
    }

private:
    Push push_locked(T v) {
        if (closed_) return Push::Closed;
        if (!ring_.push(std::move(v))) return Push::Full;
        ready_.notify_one();
        return Push::Ok;
    }
    mutable std::mutex mu_;
    std::condition_variable ready_, space_;
    JobRing<T, N> ring_;
    bool closed_ = false;
};

// ---- fence tickets (critique 5) ---------------------------------------------------------------------------------
// A ring of N reusable fences (one per in-flight layer submission). Nobody keeps a VkFence: they keep a Ticket
// (index, serial). A ticket whose serial the ring has moved past, or whose entry was retired, is complete. Not
// synchronised: the caller holds the ring's mutex (Pool::mu) for every call, and waits on a fence only outside it.
//
// Reuse (one submitter): take() reserves an entry, so a second submitter never gets the same one. When must_wait, the
// taker waits outside the lock on the entry's fence, then under the lock calls retire(prev). It may reset the fence
// once resettable(idx): no other waiter is still inside vkWaitForFences on it. Such waiters pinned the previous ticket
// before the retire, wait on a fence that has already signalled, and leave at once; after the retire nobody can pin
// (the ticket is complete), so resettable only ever turns true. Then reset, commit(idx), submit. A submitter that gives
// up before commit calls release(idx).
// Waiting for a ticket (anyone else): pin(t) under the lock (false: complete, do not wait), wait outside, unpin(t),
// then retire(t) (a stale ticket's retire is ignored, so it never marks a newer submission complete).
template <size_t N>
class TicketRing {
public:
    struct Ticket {
        uint32_t idx = 0;
        uint64_t serial = 0;  // 0 = no ticket
    };
    enum class St : uint8_t { None, Done, InFlight };
    struct Next {
        int idx = -1;            // -1: every entry is reserved or pinned (the caller fails the step)
        bool must_wait = false;  // the entry is still in flight: wait prev's fence, retire(prev), then resettable
        Ticket prev;             // the submission the entry last carried
    };
    // Reserves the next entry to reuse, round robin, skipping reserved and pinned ones.
    Next take() {
        for (size_t k = 0; k < N; ++k) {
            const size_t i = (cursor_ + k) % N;
            E& e = e_[i];
            if (e.reserved || e.waiters) continue;
            e.reserved = true;
            cursor_ = (i + 1) % N;
            return Next{static_cast<int>(i), e.busy, Ticket{static_cast<uint32_t>(i), e.serial}};
        }
        return Next{};
    }
    // The taker may reset the entry's fence now.
    bool resettable(uint32_t idx) const { return e_[idx].reserved && !e_[idx].busy && !e_[idx].waiters; }
    // The fence of idx was reset and is about to be submitted. Ticket{} when the entry is not resettable (a caller bug).
    Ticket commit(uint32_t idx) {
        E& e = e_[idx];
        if (!resettable(idx)) return Ticket{};
        e.serial = ++serial_;
        e.busy = true;
        e.reserved = false;
        return Ticket{idx, e.serial};
    }
    // Gives a reservation back without a submission.
    void release(uint32_t idx) { e_[idx].reserved = false; }
    // The ticket's fence was seen signalled (or its submission failed and the fence will never signal).
    void retire(Ticket t) {
        if (!t.serial) return;
        E& e = e_[t.idx];
        if (e.serial == t.serial) e.busy = false;
    }
    St status(Ticket t) const {
        if (!t.serial) return St::None;
        const E& e = e_[t.idx];
        if (e.serial != t.serial || !e.busy) return St::Done;
        return St::InFlight;
    }
    // Pin before waiting outside the lock; false when the ticket is already complete (do not wait).
    bool pin(Ticket t) {
        if (status(t) != St::InFlight) return false;
        ++e_[t.idx].waiters;
        return true;
    }
    void unpin(Ticket t) { --e_[t.idx].waiters; }
    uint32_t waiters(uint32_t idx) const { return e_[idx].waiters; }
    bool reserved(uint32_t idx) const { return e_[idx].reserved; }

private:
    struct E {
        uint64_t serial = 0;
        bool busy = false;
        bool reserved = false;
        uint32_t waiters = 0;
    };
    E e_[N];
    size_t cursor_ = 0;
    uint64_t serial_ = 0;
};

// ---- lifetimes (critique 6) -------------------------------------------------------------------------------------
// Refcount of a slot or a transport channel: a bridge job and a collected prelude pin it; vkDestroyImage kills it.
// Whoever brings it to (dead, unpinned) gets true exactly once and closes it. Guarded by DepDev::mu.
struct Lifetime {
    uint32_t pins = 0;
    bool dead = false, closed = false;
    bool pin() {
        if (dead) return false;
        ++pins;
        return true;
    }
    bool unpin() {
        if (pins) --pins;
        return take_close();
    }
    bool kill() {
        dead = true;
        return take_close();
    }

private:
    bool take_close() {
        if (!dead || pins || closed) return false;
        closed = true;
        return true;
    }
};

// ---- slot table (P6.2) ------------------------------------------------------------------------------------------
// 128 chunks x 256 entries, index 1..32767 (0 = no slot; the image wrapper stores 0x8000 | index). Chunk pointers never
// move, so a T* stays valid while DepDev::mu is dropped (lifetime is the Lifetime pins' business). Each slot has a
// 16-bit generation bumped on free; events and jobs carry (slot, gen). Freed slots wait in a FIFO and are reused only
// once more than kQuarantine are free (or the table is full), so an application that recreates one image every frame
// does not cycle one slot's generation: wrapping it takes 65536 x kQuarantine frees, not 65536. Guarded by DepDev::mu
// (critique 6).
template <class T>
class SlotTable {
public:
    static constexpr uint32_t kChunk = 256, kChunks = 128, kMax = kChunk * kChunks - 1;  // 32767
    static constexpr uint32_t kQuarantine = 256;
    struct Ref {
        uint16_t slot = 0, gen = 0;
    };
    // {0, 0} when exhausted.
    Ref alloc() {
        uint32_t i = 0;
        if (free_head_ && (free_n_ > kQuarantine || hwm_ == kMax)) {
            i = free_head_;
            free_head_ = at(i).next_free;
            if (!free_head_) free_tail_ = 0;
            --free_n_;
        } else if (hwm_ < kMax) {
            i = ++hwm_;
            const uint32_t c = i / kChunk;
            if (!chunks_[c]) chunks_[c] = std::make_unique<E[]>(kChunk);
        } else {
            ++exhausted_;
            return Ref{};
        }
        E& e = at(i);
        e.value.~T();
        new (&e.value) T();
        e.used = true;
        e.next_free = 0;
        ++live_;
        peak_ = std::max(peak_, live_);
        return Ref{static_cast<uint16_t>(i), e.gen};
    }
    void free(uint16_t slot) {
        if (!slot || slot > hwm_) return;
        E& e = at(slot);
        if (!e.used) return;
        e.used = false;
        e.gen = static_cast<uint16_t>(e.gen + 1);
        e.next_free = 0;
        if (free_tail_) at(free_tail_).next_free = slot;
        else free_head_ = slot;
        free_tail_ = slot;
        ++free_n_;
        --live_;
    }
    T* get(uint16_t slot, uint16_t gen) {
        if (!slot || slot > hwm_) return nullptr;
        E& e = at(slot);
        return e.used && e.gen == gen ? &e.value : nullptr;
    }
    T* get_any(uint16_t slot) {
        if (!slot || slot > hwm_) return nullptr;
        E& e = at(slot);
        return e.used ? &e.value : nullptr;
    }
    uint16_t gen(uint16_t slot) const { return slot && slot <= hwm_ ? cat(slot).gen : 0; }
    template <class F>
    void for_each(F&& f) {
        for (uint32_t i = 1; i <= hwm_; ++i)
            if (at(i).used) f(static_cast<uint16_t>(i), at(i).value);
    }
    uint32_t live() const { return live_; }
    uint32_t peak() const { return peak_; }
    uint64_t exhausted() const { return exhausted_; }

private:
    struct E {
        T value{};
        uint16_t gen = 0;
        bool used = false;
        uint32_t next_free = 0;
    };
    E& at(uint32_t i) { return chunks_[i / kChunk][i % kChunk]; }
    const E& cat(uint32_t i) const { return chunks_[i / kChunk][i % kChunk]; }
    std::unique_ptr<E[]> chunks_[kChunks];
    uint32_t hwm_ = 0, free_head_ = 0, free_tail_ = 0, free_n_ = 0, live_ = 0, peak_ = 0;
    uint64_t exhausted_ = 0;
};

// ---- image geometry and copy plans (spec 5.1, 6.1) --------------------------------------------------------------
inline VkImageAspectFlags format_aspects(VkFormat f) {
    if (vkuFormatIsDepthAndStencil(f)) return VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    if (vkuFormatIsDepthOnly(f)) return VK_IMAGE_ASPECT_DEPTH_BIT;
    if (vkuFormatIsStencilOnly(f)) return VK_IMAGE_ASPECT_STENCIL_BIT;
    return VK_IMAGE_ASPECT_COLOR_BIT;
}
// Bytes per texel (block) of one aspect in a buffer copy: depth D16 2, D24 (packed in 32 bits) and D32 4, stencil 1.
inline uint32_t aspect_block_bytes(VkFormat f, VkImageAspectFlags aspect) {
    if (aspect == VK_IMAGE_ASPECT_STENCIL_BIT) return 1;
    if (aspect == VK_IMAGE_ASPECT_DEPTH_BIT) return vkuFormatDepthSize(f) <= 16 ? 2u : 4u;
    return vkuFormatTexelBlockSize(f);
}
inline uint32_t mip_dim(uint32_t v, uint32_t m) { return std::max(1u, v >> m); }
inline uint64_t align_up(uint64_t v, uint64_t a) { return (v + a - 1) / a * a; }
inline uint64_t gcd64(uint64_t a, uint64_t b) {
    while (b) {
        const uint64_t t = a % b;
        a = b;
        b = t;
    }
    return a;
}

inline constexpr uint64_t kCopyMaxBytes = uint64_t{1} << 30;

struct CopyPlan {
    std::vector<VkBufferImageCopy> regions;
    uint64_t bytes = 0;
    const char* refuse = nullptr;  // multisample | multiplane | format | linear | too_big | empty
};
// One region per aspect per mip, every layer in it, tightly packed. Offsets are aligned to lcm(16, block bytes): 16
// for the usual formats, more for 3-, 6- and 12-byte texels (a buffer offset must be a multiple of the block size).
inline CopyPlan plan_copy(const ImageDesc& d) {
    CopyPlan p;
    const auto f = static_cast<VkFormat>(d.format);
    if (d.samples > 1) p.refuse = "multisample";
    else if (vkuFormatIsMultiplane(f)) p.refuse = "multiplane";
    else if (d.tiling != VK_IMAGE_TILING_OPTIMAL) p.refuse = "linear";
    else if (f == VK_FORMAT_UNDEFINED || vkuFormatTexelBlockSize(f) == 0) p.refuse = "format";
    else if (!d.w || !d.h || !d.d || !d.mips || !d.layers) p.refuse = "empty";
    if (p.refuse) return p;
    const VkImageAspectFlags all = format_aspects(f);
    const VkExtent3D blk = vkuFormatTexelBlockExtent(f);
    const uint32_t layers = d.type == VK_IMAGE_TYPE_3D ? 1u : d.layers;
    uint64_t off = 0;
    for (VkImageAspectFlags a : {VkImageAspectFlags{VK_IMAGE_ASPECT_COLOR_BIT}, VkImageAspectFlags{VK_IMAGE_ASPECT_DEPTH_BIT},
                                 VkImageAspectFlags{VK_IMAGE_ASPECT_STENCIL_BIT}}) {
        if (!(all & a)) continue;
        const uint64_t bb = aspect_block_bytes(f, a);
        const uint64_t al = 16 / gcd64(16, bb) * bb;
        const bool color = a == VK_IMAGE_ASPECT_COLOR_BIT;
        const uint32_t bw = color ? std::max(1u, blk.width) : 1u, bh = color ? std::max(1u, blk.height) : 1u,
                       bd = color ? std::max(1u, blk.depth) : 1u;
        for (uint32_t m = 0; m < d.mips; ++m) {
            const uint32_t w = mip_dim(d.w, m), h = mip_dim(d.h, m), dd = d.type == VK_IMAGE_TYPE_3D ? mip_dim(d.d, m) : 1u;
            off = align_up(off, al);
            VkBufferImageCopy r{};
            r.bufferOffset = off;
            r.imageSubresource = {a, m, 0, layers};
            r.imageExtent = {w, h, dd};
            p.regions.push_back(r);
            const uint64_t blocks = uint64_t{(w + bw - 1) / bw} * ((h + bh - 1) / bh) * ((dd + bd - 1) / bd);
            off += blocks * bb * layers;
            if (off > kCopyMaxBytes) {
                p.regions.clear();
                p.refuse = "too_big";
                return p;
            }
        }
    }
    p.bytes = off;
    return p;
}

// Where byte `off` of a plan's buffer lies (for first_diff=): aspect, mip, layer and the texel's block coordinates.
struct Where {
    bool valid = false;
    VkImageAspectFlags aspect = 0;
    uint32_t mip = 0, layer = 0, x = 0, y = 0, z = 0;
};
inline Where locate(const CopyPlan& p, const ImageDesc& d, uint64_t off) {
    Where w;
    const auto f = static_cast<VkFormat>(d.format);
    const VkExtent3D blk = vkuFormatTexelBlockExtent(f);
    for (size_t i = 0; i < p.regions.size(); ++i) {
        const VkBufferImageCopy& r = p.regions[i];
        const VkImageAspectFlags a = r.imageSubresource.aspectMask;
        const bool color = a == VK_IMAGE_ASPECT_COLOR_BIT;
        const uint32_t bw = color ? std::max(1u, blk.width) : 1u, bh = color ? std::max(1u, blk.height) : 1u,
                       bd = color ? std::max(1u, blk.depth) : 1u;
        const uint64_t bb = aspect_block_bytes(f, a);
        const uint64_t nx = (r.imageExtent.width + bw - 1) / bw, ny = (r.imageExtent.height + bh - 1) / bh,
                       nz = (r.imageExtent.depth + bd - 1) / bd;
        const uint64_t layer_bytes = nx * ny * nz * bb;
        const uint64_t end = r.bufferOffset + layer_bytes * r.imageSubresource.layerCount;
        if (off < r.bufferOffset || off >= end) continue;
        uint64_t t = (off - r.bufferOffset);
        w.valid = true;
        w.aspect = a;
        w.mip = r.imageSubresource.mipLevel;
        w.layer = static_cast<uint32_t>(t / layer_bytes);
        t = (t % layer_bytes) / bb;
        w.x = static_cast<uint32_t>(t % nx * bw);
        w.y = static_cast<uint32_t>(t / nx % ny * bh);
        w.z = static_cast<uint32_t>(t / (nx * ny) * bd);
        return w;
    }
    return w;
}

// A subresource range covers the image: every aspect of the format, every mip and layer (REMAINING counted).
inline bool covers_image(const ImageDesc& d, const VkImageSubresourceRange& r) {
    const VkImageAspectFlags all = format_aspects(static_cast<VkFormat>(d.format));
    if ((r.aspectMask & all) != all) return false;
    const uint32_t layers = d.type == VK_IMAGE_TYPE_3D ? 1u : d.layers;
    const uint32_t lc = r.levelCount == VK_REMAINING_MIP_LEVELS ? (r.baseMipLevel < d.mips ? d.mips - r.baseMipLevel : 0) : r.levelCount;
    const uint32_t yc = r.layerCount == VK_REMAINING_ARRAY_LAYERS ? (r.baseArrayLayer < layers ? layers - r.baseArrayLayer : 0) : r.layerCount;
    return r.baseMipLevel == 0 && lc >= d.mips && r.baseArrayLayer == 0 && yc >= layers;
}
// Copy / blit / resolve / buffer-to-image regions (destination side) cover the image: for every aspect, mip and layer
// some region with offset 0 and an extent reaching the mip's extent. Regions that tile a mip in pieces are not
// recognised (the write is then partial: over-conservative, never wrong). No allocation (recording path).
inline bool covers_image(const ImageDesc& d, const VkImageSubresourceLayers* sub, const VkOffset3D* off, const VkExtent3D* ext, uint32_t n) {
    const VkImageAspectFlags all = format_aspects(static_cast<VkFormat>(d.format));
    const bool is3d = d.type == VK_IMAGE_TYPE_3D;
    const uint32_t layers = is3d ? 1u : d.layers;
    auto full_extent = [&](uint32_t i, uint32_t m) {
        const VkOffset3D o = off ? off[i] : VkOffset3D{0, 0, 0};
        const uint32_t dd = is3d ? mip_dim(d.d, m) : 1u;
        return o.x == 0 && o.y == 0 && o.z == 0 && ext[i].width >= mip_dim(d.w, m) && ext[i].height >= mip_dim(d.h, m) && ext[i].depth >= dd;
    };
    for (VkImageAspectFlags a : {VkImageAspectFlags{VK_IMAGE_ASPECT_COLOR_BIT}, VkImageAspectFlags{VK_IMAGE_ASPECT_DEPTH_BIT},
                                 VkImageAspectFlags{VK_IMAGE_ASPECT_STENCIL_BIT}}) {
        if (!(all & a)) continue;
        for (uint32_t m = 0; m < d.mips; ++m) {
            uint32_t upto = 0;  // layers [0, upto) covered
            bool progress = true;
            while (upto < layers && progress) {
                progress = false;
                for (uint32_t i = 0; i < n; ++i) {
                    if (!(sub[i].aspectMask & a) || sub[i].mipLevel != m || !full_extent(i, m)) continue;
                    const uint32_t lc = sub[i].layerCount == VK_REMAINING_ARRAY_LAYERS ? layers - std::min(layers, sub[i].baseArrayLayer) : sub[i].layerCount;
                    const uint32_t end = sub[i].baseArrayLayer + lc;
                    if (sub[i].baseArrayLayer <= upto && end > upto) {
                        upto = end;
                        progress = true;
                    }
                }
            }
            if (upto < layers) return false;
        }
    }
    return true;
}
// A render-scope attachment view and render area cover the image: the view is the image's only mip and all its layers,
// the area starts at 0,0 and reaches the extent, and the scope renders every layer.
inline bool view_covers_image(const ImageDesc& d, uint32_t base_mip, uint32_t mip_count, uint32_t base_layer, uint32_t layer_count) {
    const uint32_t layers = d.type == VK_IMAGE_TYPE_3D ? 1u : d.layers;
    const uint32_t lc = layer_count == VK_REMAINING_ARRAY_LAYERS ? layers - std::min(layers, base_layer) : layer_count;
    const uint32_t mc = mip_count == VK_REMAINING_MIP_LEVELS ? d.mips - std::min(d.mips, base_mip) : mip_count;
    return d.mips == 1 && base_mip == 0 && mc >= 1 && base_layer == 0 && lc >= layers;
}
inline bool render_area_covers(const ImageDesc& d, uint32_t base_mip, uint32_t mip_count, uint32_t base_layer, uint32_t layer_count,
                               const VkRect2D& area, uint32_t render_layers) {
    if (!view_covers_image(d, base_mip, mip_count, base_layer, layer_count)) return false;
    const uint32_t layers = d.type == VK_IMAGE_TYPE_3D ? 1u : d.layers;
    return area.offset.x == 0 && area.offset.y == 0 && area.extent.width >= d.w && area.extent.height >= d.h && render_layers >= layers;
}

}  // namespace wdb::mirror::afr::dep
