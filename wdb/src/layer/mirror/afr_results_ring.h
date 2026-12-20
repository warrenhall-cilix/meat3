// AFR Stage 2b P4, pure logic, part 2: the per-device readback record ring, the range ring with eager masking, the
// completion marks, the delivery state machine and the B-side completion that query reads wait for. One ResCore per
// device with results tracking (ResDev in the layer). Every member function expects the caller to hold ResDev::mu (a leaf
// lock); nothing here blocks, allocates after construction, or calls Vulkan: B fence status and the B -> A byte copy are
// callbacks, and fences to return or park come back in an Actions list that the caller processes after releasing the lock
// (critique problem 11b). Unit-tested in tests/unit/test_afr_results.cpp; integration: docs/stage2b/P4-results.integration.md.
//
// A record ("RecB") stands for one application submit whose full variant ran on B only for at least one command buffer
// that wrote paired readback memory or ended a covered query. Its life:
//
//   reserve (plan, before the real submits)  -> Reserved
//   commit  (B half submitted, layer fence)  -> Submitted          drop (B half skipped / failed) -> Dropped
//   delivery point:  None -> Provisional (B proven only: poll, present, GPU-read sync)
//                    None | Provisional -> Final (B and the record's own A queue proven: fence / semaphore waits,
//                    idles; or B proven on a record whose A queue was already proven, a_proven)
//   retire from the ring head when Dropped, or Final with its fence seen signalled (or no fence), and not pinned.
//
// Provisional copies are made again at the Final point (critique problem 2: a point that proves only B finished cannot
// rule out an earlier A write to the same bytes still landing after the copy). Later writes never need a second copy:
// every write planned after a range (A-run or B-only) is subtracted from it at plan time (eager masking, critique
// problem 5), so no copy ever overwrites bytes a later submission wrote, and masks need no ring space.
#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "layer/mirror/afr_results_logic.h"

namespace wdb::mirror::afr {

using Handle = uint64_t;  // a B VkFence (non-dispatchable handle) or 0

inline constexpr uint8_t kMaxSlots = 16;      // record slots, one per B queue (critique problem 9)
inline constexpr uint8_t kSlotNone = 0xFF;    // the queue has no slot: results-carrying command buffers run on both
static_assert(kMaxSlots < kQownNoSlot, "a packed owner slot must be able to say 'no slot'");
inline constexpr uint64_t kAnyQueue = UINT64_MAX;  // a proof that covers every A queue (device idle)
inline constexpr uint32_t kDefaultRingRecs = 256;
inline constexpr uint32_t kDefaultRingRanges = 4096;
inline constexpr uint32_t kDefaultMarks = 256;
inline constexpr uint8_t kMaxDead = 4;         // masks stored per range entry before they are merged into one hull
inline constexpr uint32_t kMaxActions = 64;    // fences handed back per call; the rest retire at the next call
inline constexpr size_t kCopySpans = 64;       // spans per sink call

enum class RecState : uint8_t { Reserved, Submitted, Dropped };
enum class Point : uint8_t { None, Provisional, Final };
enum class Trigger : uint8_t { Wait, Status, Sem, Idle, Present, Event, Poll, Free, GpuRead };
inline const char* to_string(Trigger t) {
    static const char* const k[] = {"wait", "status", "sem", "idle", "present", "event", "poll", "free", "gpu_read"};
    return static_cast<size_t>(t) < sizeof(k) / sizeof(k[0]) ? k[static_cast<size_t>(t)] : "?";
}
inline RS rs_flush(Trigger t) {
    switch (t) {
        case Trigger::Wait: return RS::rb_flush_wait;
        case Trigger::Status: return RS::rb_flush_status;
        case Trigger::Sem: return RS::rb_flush_sem;
        case Trigger::Idle: return RS::rb_flush_idle;
        case Trigger::Present: return RS::rb_flush_present;
        case Trigger::Event: return RS::rb_flush_event;
        case Trigger::Poll: return RS::rb_flush_poll;
        case Trigger::GpuRead: return RS::rb_flush_gpu_read;
        case Trigger::Free: return RS::kCount;
    }
    return RS::kCount;
}

// Process-wide (or per-device) counters. Relaxed atomics: the layer bumps its own ones (q_get, ...) without the lock and
// log_stats snapshots them without it.
struct ResStats {
    std::atomic<uint64_t> v[kResStatCount] = {};
    void add(RS s, uint64_t n = 1) {
        if (s != RS::kCount) v[static_cast<size_t>(s)].fetch_add(n, std::memory_order_relaxed);
    }
    void set(RS s, uint64_t n) { v[static_cast<size_t>(s)].store(n, std::memory_order_relaxed); }
    void max(RS s, uint64_t n) {
        std::atomic<uint64_t>& a = v[static_cast<size_t>(s)];
        uint64_t cur = a.load(std::memory_order_relaxed);
        while (n > cur && !a.compare_exchange_weak(cur, n, std::memory_order_relaxed)) {
        }
    }
    uint64_t get(RS s) const { return v[static_cast<size_t>(s)].load(std::memory_order_relaxed); }
    void snapshot(uint64_t* out) const {
        for (size_t i = 0; i < kResStatCount; ++i) out[i] = v[i].load(std::memory_order_relaxed);
    }
};

// What a delivery point proves. b: B finished everything the point covers (a B fence or semaphore reached, B idle). a: the
// slot's A queue finished it too (the application's own wait on A).
struct Proof {
    bool a, b;
};

// The B -> A byte copy (memory.cpp mem_rb_copy): copies n spans of `alloc` from B's mapping to A's (invalidate B / flush
// A when not coherent) for the record of submit `seq`. Returns the bytes copied, or -1 when B is not usable (nothing
// copied).
struct CopySink {
    void* ctx = nullptr;
    int64_t (*copy)(void* ctx, const void* alloc, uint64_t seq, const Span* spans, size_t n) = nullptr;
};
// Non-blocking B GetFenceStatus: 1 signalled, 0 not yet, -1 error (B failed).
struct FenceProbe {
    void* ctx = nullptr;
    int (*status)(void* ctx, Handle f) = nullptr;
};

// Work for the caller after it releases ResDev::mu (critique problems 11b, 11c).
struct Actions {
    Handle give[kMaxActions];  // signalled layer fences: give_internal_fence (reset, pooled)
    uint32_t ngive = 0;
    Handle park[kMaxActions];  // fences that may never signal (B gone): park_internal_fence
    uint32_t npark = 0;
    bool fence_timeout = false;  // a record fence stayed unsignalled past the limit: b_fail(..., "rb_fence_timeout")
    uint64_t timeout_seq = 0;
    bool b_error = false;  // a fence probe failed: b_fail(..., "b_error")
    bool b_gone = false;   // a copy found B unusable: call b_unusable() (under the lock) once B is marked failed
    bool full() const { return ngive == kMaxActions || npark == kMaxActions; }
};

struct ResRec {
    uint64_t seq = 0;
    uint8_t slot = 0;
    RecState state = RecState::Reserved;
    Point point = Point::None;
    bool fence_done = false;   // the layer fence was seen signalled
    bool b_proven = false;     // a point proved B finished this submit (fence_done may still be false)
    bool counted = false;      // counted in rb_recs
    bool timed_out = false;    // fence_timeout already reported
    bool closed = false;       // the submit thread is done with it (commit or drop): only then can it retire
    bool a_proven = false;     // its A queue is known to have finished it (a fence re-submitted after it, add_mark)
    Handle fence = 0;
    uint64_t aq = 0;           // the application's A queue of the submit (handle bits): which A proofs cover it
    uint64_t r0 = 0;           // range ring position of the first range
    uint32_t nr = 0;
    uint32_t nq = 0;           // covered query Ends / Writes / Resets run B-only (informational)
    uint32_t pins = 0;         // readers (query waits, GPU-read syncs) that copied the fence handle
    uint64_t submitted_ns = 0;
};

struct RangeEntry {
    const void* alloc = nullptr;
    StridedRange r;
    uint64_t seq = 0;
    uint32_t cb = 0;     // command buffer index in the submit (key = (seq, cb))
    uint64_t rec = 0;    // record position
    bool all_dead = false;
    uint8_t ndead = 0;
    StridedRange dead[kMaxDead];
};

enum class MarkKind : uint8_t { Fence, Timeline };
struct Mark {
    uint64_t obj = 0;     // the application's fence or timeline semaphore (wrapper address)
    uint64_t value = 0;   // timeline value (0 for fences)
    uint64_t seq = 0;
    uint8_t slot = 0;
    MarkKind kind = MarkKind::Fence;
    uint64_t aq = 0;      // the A queue the marked submit went to
};

// Per-submit plan state (lives on the submit thread's stack / arena).
struct SubmitRes {
    uint64_t seq = 0;
    uint8_t slot = kSlotNone;
    int64_t rec = -1;  // record position, -1 none
    uint64_t aq = 0;   // the application's queue (handle bits), the A queue of slot_for
};

// The answer of query_wait. Ready: B finished the submit, read B without WAIT. Fence: wait (bounded, non-blocking
// GetFenceStatus polls outside the lock) for the returned record fence, note_fence_done / unpin, and ask again. Pending:
// nothing to wait on yet (a Reserved record, or one committed without a fence): back off outside the lock and ask again,
// bounded. Lost: the B execution never arrives (lost_fill). B's query availability is never evidence: under the ruling the
// skipping device's empty begin / end pairs leave B's copy of a query available, with a meaningless value, until B runs
// the next reset (review of critique 1).
enum class QWait : uint8_t { Ready, Fence, Pending, Lost };

class ResCore {
public:
    ResCore(uint32_t recs, uint32_t ranges, uint32_t marks, ResStats* st)
        : rec_cap_(recs ? recs : 1), range_cap_(ranges ? ranges : 1), mark_cap_(marks ? marks : 1), recs_(rec_cap_), ranges_(range_cap_), st_(st) {
        marks_.reserve(mark_cap_);
        park_later_.reserve(kMaxActions);
    }
    ResCore(const ResCore&) = delete;
    ResCore& operator=(const ResCore&) = delete;

    // ---- slots (keyed by the B queue, critique problem 9) ----
    // The slot of a queue pair, created on first use; kSlotNone when kMaxSlots B queues already have one. A second A queue
    // on the same B queue makes the slot shared: an A-side proof then covers only the records of its own A queue
    // (ResRec::aq); the other queue's records get Provisional from it.
    uint8_t slot_for(uint64_t b_queue, uint64_t a_queue) {
        for (uint8_t i = 0; i < nslots_; ++i) {
            if (slots_[i].bq != b_queue) continue;
            if (slots_[i].aq != a_queue) slots_[i].shared = true;
            return i;
        }
        if (nslots_ == kMaxSlots) return kSlotNone;
        slots_[nslots_] = Slot{b_queue, a_queue, false, seq_};
        return nslots_++;
    }
    bool slot_shared(uint8_t s) const { return s < nslots_ && slots_[s].shared; }

    // ---- plan (application's submit thread, before the real submits) ----
    uint64_t next_seq() { return ++seq_; }
    uint64_t seq_now() const { return seq_; }
    bool has_record_room() const { return rec_head_ - rec_tail_ < rec_cap_; }
    bool has_range_room(uint64_t n) const { return range_head_ - range_tail_ + n <= range_cap_; }
    // Can this submit take a B-only command buffer with `nranges` ranges (a new record if it has none yet)?
    bool room_for(const SubmitRes& sr, uint64_t nranges) const { return (sr.rec >= 0 || has_record_room()) && has_range_room(nranges); }

    // A new Reserved record. undelivered rises now, not at commit (critique problem 3), so the fast-path check of a
    // concurrent waiter already sees it. Precondition: has_record_room().
    uint64_t reserve(uint64_t seq, uint8_t slot, uint64_t aq) {
        const uint64_t pos = rec_head_++;
        ResRec& r = recs_[pos % rec_cap_];
        r = ResRec{};
        r.seq = seq;
        r.slot = slot;
        r.aq = aq;
        r.r0 = range_head_;
        undelivered_inc();
        return pos;
    }
    // A range written by a command buffer that runs B-only (record `rec`, command buffer index `cb`). Masks older
    // entries. Precondition: has_range_room(1) and the record is the newest (ranges of one record are contiguous).
    void add_range(uint64_t rec, const void* alloc, const StridedRange& r, uint32_t cb) {
        ResRec& R = recs_[rec % rec_cap_];
        mask_older(alloc, r, R.seq, cb);
        const uint64_t pos = range_head_++;
        RangeEntry& e = ranges_[pos % range_cap_];
        e = RangeEntry{};
        e.alloc = alloc;
        e.r = r;
        e.seq = R.seq;
        e.cb = cb;
        e.rec = rec;
        ++R.nr;
        st_->add(RS::rb_ranges);
        st_->add(RS::rb_bytes, sr_bytes(r));
    }
    // A range written by a command buffer A runs in full (alone or with B): A has the right bytes, so every older range
    // that may still be copied loses these bytes.
    void note_a_write(const void* alloc, const StridedRange& r, uint64_t seq, uint32_t cb) { mask_older(alloc, r, seq, cb); }
    void add_query_ends(uint64_t rec, uint32_t n) { recs_[rec % rec_cap_].nq += n; }

    // Marks: the application's fence and the timeline values the submit signals, when the slot holds a record that is not
    // Final with seq <= this submit's (this one included). Full: the oldest mark is dropped (rb_mark_overflow); that
    // object then delivers nothing, later points on the slot still do. A fence still marked from an earlier submit was
    // necessarily reset since (Vulkan forbids submitting a fence that is pending), so A finished that submit: its records
    // become a_proven and the mark moves to the new submit (its slot may differ; B is not proven by the reset).
    bool needs_marks(uint8_t slot, uint64_t seq) const {
        for (uint64_t p = rec_tail_; p < rec_head_; ++p) {
            const ResRec& r = recs_[p % rec_cap_];
            if (r.slot == slot && r.seq <= seq && pending(r)) return true;
        }
        return false;
    }
    void mark_fence(uint64_t obj, const SubmitRes& sr) { add_mark(Mark{obj, 0, sr.seq, sr.slot, MarkKind::Fence, sr.aq}); }
    void mark_timeline(uint64_t obj, uint64_t value, const SubmitRes& sr) { add_mark(Mark{obj, value, sr.seq, sr.slot, MarkKind::Timeline, sr.aq}); }
    size_t marks() const { return marks_.size(); }

    // ---- commit (submit thread, B half) ----
    // B's QueueSubmit returned success and the layer fence (0 if it could not be made: rb_no_fence) was submitted after
    // it. A record a waiter already delivered while Reserved stays delivered. Returns false when the record has no fence:
    // nothing could then prove its B execution to a query read, so the caller degrades B (b_fail "rb_no_fence", outside
    // the lock, then b_unusable) rather than leave readers to time out.
    bool commit(uint64_t rec, Handle fence, uint64_t now_ns) {
        ResRec& r = recs_[rec % rec_cap_];
        r.closed = true;
        if (r.state == RecState::Dropped) {  // B became unusable meanwhile (b_unusable): the fence may never signal
            if (fence) park_later_.push_back(fence);
            return true;
        }
        r.state = RecState::Submitted;
        r.fence = fence;
        r.submitted_ns = now_ns;
        if (!fence) st_->add(RS::rb_no_fence);
        count(r);
        return fence != 0;
    }
    // The B half was skipped or failed (counted = true: rb_lost, AFR_RB_LOST), or the application's own submit failed
    // (counted = false: the record never existed for the application).
    void drop(uint64_t rec, bool counted) {
        ResRec& r = recs_[rec % rec_cap_];
        r.closed = true;
        if (r.state == RecState::Dropped) return;
        if (counted || r.point != Point::None) count(r);
        if (counted && r.point == Point::None) st_->add(RS::rb_lost);
        if (pending(r)) undelivered_dec();
        r.state = RecState::Dropped;
    }

    // ---- delivery points ----
    // vkWaitForFences / vkGetFenceStatus: the application's fence `obj` is done (proof.a) and, when it takes part on B,
    // done on B (proof.b). Delivers through the fence's marks and removes them.
    void prove_fence(uint64_t obj, Proof p, Trigger t, const CopySink& sink, Actions& act) { prove_marks(obj, MarkKind::Fence, UINT64_MAX, p, t, sink, act); }
    // vkWaitSemaphores / vkGetSemaphoreCounterValue: the timeline `obj` reached `value` (on B too when proof.b).
    void prove_timeline(uint64_t obj, uint64_t value, Proof p, Trigger t, const CopySink& sink, Actions& act) {
        prove_marks(obj, MarkKind::Timeline, value, p, t, sink, act);
    }
    // vkQueueWaitIdle(a_queue): A queue a_queue and the slot's B queue are idle. Submitted records of the slot are proven
    // on B; those of a_queue are Final, those of another A queue sharing the slot Provisional. Reserved ones belong to a
    // submit that is still being made and are left to their own points.
    void prove_slot(uint8_t slot, uint64_t a_queue, Proof p, Trigger t, const CopySink& sink, Actions& act) {
        for (uint64_t pos = rec_tail_; pos < rec_head_; ++pos) {
            ResRec& r = recs_[pos % rec_cap_];
            if (r.slot != slot || r.state != RecState::Submitted) continue;
            if (p.b && r.fence) r.fence_done = true;  // B's queue is idle: its fence has signalled
            deliver_proven(r, p, a_queue, t, sink, act);
        }
        retire(act);
    }
    // vkDeviceWaitIdle (succeeded on both devices) and the device-destroy drain: every A queue is idle, so even shared
    // slots get Final.
    void prove_all(Proof p, Trigger t, const CopySink& sink, Actions& act) {
        for (uint64_t pos = rec_tail_; pos < rec_head_; ++pos) {
            ResRec& r = recs_[pos % rec_cap_];
            if (r.state != RecState::Submitted) continue;
            if (p.b && r.fence) r.fence_done = true;
            deliver_proven(r, p, kAnyQueue, t, sink, act);
        }
        retire(act);
    }
    // Opportunistic (vkQueuePresentKHR, vkAcquireNextImage*, vkGetEventStatus SET, plan_submit start, after mandatory
    // points; the present point is a poll of the present queue's slot, see the integration note): non-blocking fence
    // probes, Provisional delivery of what B finished (unless `late`, WDB_TEST_AFR_RB_LATE), the fence age limit
    // (critique problem 11a), retirement. slot = kSlotNone polls every slot.
    void poll(uint8_t slot, const FenceProbe& probe, uint64_t now_ns, uint64_t limit_ns, bool late, Trigger t, const CopySink& sink, Actions& act) {
        for (uint64_t pos = rec_tail_; pos < rec_head_; ++pos) {
            ResRec& r = recs_[pos % rec_cap_];
            if (slot != kSlotNone && r.slot != slot) continue;
            if (r.state != RecState::Submitted || !r.fence || r.fence_done) continue;
            const int s = probe.status(probe.ctx, r.fence);
            if (s > 0) r.fence_done = true;
            else if (s < 0) {
                act.b_error = true;
                break;
            } else if (limit_ns && now_ns > r.submitted_ns && now_ns - r.submitted_ns > limit_ns && !r.timed_out) {
                r.timed_out = true;
                if (!act.fence_timeout) {
                    act.fence_timeout = true;
                    act.timeout_seq = r.seq;
                    st_->add(RS::rb_fence_timeout);
                }
            }
        }
        if (!late && !act.b_gone)
            for (uint64_t pos = rec_tail_; pos < rec_head_; ++pos) {
                ResRec& r = recs_[pos % rec_cap_];
                if (slot != kSlotNone && r.slot != slot) continue;
                if (r.state == RecState::Submitted && r.fence_done && r.point == Point::None) deliver(r, r.a_proven ? Point::Final : Point::Provisional, t, sink, act);
                else if (r.state == RecState::Submitted && r.fence_done && r.point == Point::Provisional && r.a_proven) deliver(r, Point::Final, t, sink, act);
                if (act.b_gone) break;
            }
        retire(act);
    }

    // ---- query reads (vkGetQueryPoolResults on a B run, critique problem 1) ----
    // B has finished every record of `slot` with seq <= the returned value (monotonic). Reserved records hold it back like
    // Submitted ones. Records that were dropped do not: a counted drop comes with B unusable (b_half false or B's submit
    // failed), so their queries are Lost, which split_query_runs decides before any wait. A seq with no record says
    // nothing about B; this is only sound because every kOwnB owner names a seq that has a record on its slot (plan_cb).
    // An unknown slot proves nothing (0).
    uint64_t b_done(uint8_t slot) {
        if (slot >= nslots_) return 0;
        uint64_t lo = seq_;
        for (uint64_t pos = rec_tail_; pos < rec_head_; ++pos) {
            const ResRec& r = recs_[pos % rec_cap_];
            if (r.slot != slot || r.state == RecState::Dropped || r.fence_done || r.b_proven) continue;
            lo = r.seq - 1;
            break;  // records are in seq order
        }
        slots_[slot].done_seq = std::max(slots_[slot].done_seq, lo);
        return slots_[slot].done_seq;
    }
    // How a reader waits for the B-only execution `seq` on `slot` (see QWait; the caller loops until Ready or Lost, bounded
    // by wait_limit_ns, and degrades B at the limit). Fence: *fence and *rec are set and that record is pinned (not
    // recyclable) until unpin(*rec); it is the record of `seq`, or, when `seq` has no record in the ring and b_done is
    // behind it, the oldest record that holds b_done back. "Not in the ring" is answered by b_done, never assumed done.
    // A slot with no record slot (kQownNoSlot, kSlotNone) or one never created names no record: Lost.
    QWait query_wait(uint8_t slot, uint64_t seq, Handle* fence, uint64_t* rec) {
        if (slot >= nslots_) return QWait::Lost;
        const int64_t pos = find(seq);
        if (pos >= 0) {
            ResRec& r = recs_[static_cast<uint64_t>(pos) % rec_cap_];
            if (r.slot == slot) {
                if (r.state == RecState::Dropped) return QWait::Lost;
                if (r.fence_done || r.b_proven) return QWait::Ready;
                return wait_on(r, static_cast<uint64_t>(pos), fence, rec);
            }
        }
        if (seq <= b_done(slot)) return QWait::Ready;
        for (uint64_t p = rec_tail_; p < rec_head_; ++p) {  // the record that holds b_done back
            ResRec& r = recs_[p % rec_cap_];
            if (r.seq >= seq) break;
            if (r.slot != slot || r.state == RecState::Dropped || r.fence_done || r.b_proven) continue;
            return wait_on(r, p, fence, rec);
        }
        return QWait::Pending;
    }
    void note_fence_done(uint64_t rec) {
        if (rec < rec_tail_ || rec >= rec_head_) return;
        recs_[rec % rec_cap_].fence_done = true;
    }
    void unpin(uint64_t rec) {
        if (rec < rec_tail_ || rec >= rec_head_) return;
        ResRec& r = recs_[rec % rec_cap_];
        if (r.pins) --r.pins;
    }

    // ---- GPU reads of readback memory by A (critique problem 8) ----
    // Records of earlier submits, not yet copied, that wrote any of `allocs` (all = every allocation). They are pinned; the
    // caller waits for each (fence, bounded; a Reserved one, another queue's submit in flight, by re-reading under the lock
    // until it is committed or dropped), then sync_deliver() under the lock before A's submit. Returns the number written
    // to out, or cap + 1 when more exist (the caller waits for the device's slots instead: prove_* through b_idle).
    // The submit being planned (`cur_seq`) is skipped: its record is copied only after A ran, so no wait can supply it.
    // rb_read_later routes such a writer to both devices before plan_cb; *same_submit (optional) reports a record of
    // cur_seq that wrote one of `allocs` anyway, a planning error the caller logs (A then reads stale bytes).
    size_t gpu_read_deps(const void* const* allocs, size_t n, bool all, uint64_t cur_seq, uint64_t* out, size_t cap, bool* same_submit = nullptr) {
        size_t k = 0;
        if (same_submit) *same_submit = false;
        for (uint64_t pos = rec_tail_; pos < rec_head_; ++pos) {
            ResRec& r = recs_[pos % rec_cap_];
            if (r.state == RecState::Dropped || r.point != Point::None) continue;
            bool hit = false;
            for (uint64_t e = r.r0; e < r.r0 + r.nr && !hit; ++e) {
                const RangeEntry& re = ranges_[e % range_cap_];
                if (re.all_dead) continue;
                if (all || std::find(allocs, allocs + n, re.alloc) != allocs + n) hit = true;
            }
            if (!hit || r.seq > cur_seq) continue;  // a later submit (planned since): A's reads here do not depend on it
            if (r.seq == cur_seq) {
                if (same_submit) *same_submit = true;
                continue;
            }
            if (k == cap) return cap + 1;
            ++r.pins;
            out[k++] = pos;
        }
        return k;
    }
    // B finished `rec` (its fence was waited): copy it now, Provisional (A's earlier writes are not proven). Unpins.
    void sync_deliver(uint64_t rec, const CopySink& sink, Actions& act) {
        if (rec < rec_tail_ || rec >= rec_head_) return;
        ResRec& r = recs_[rec % rec_cap_];
        if (r.pins) --r.pins;
        if (r.state == RecState::Dropped) return;
        r.fence_done = r.fence_done || r.state == RecState::Submitted;
        if (r.point == Point::None) {
            st_->add(RS::rb_gpu_read_sync);
            deliver(r, r.a_proven ? Point::Final : Point::Provisional, Trigger::GpuRead, sink, act);
        }
    }
    Handle rec_fence(uint64_t rec) const { return rec >= rec_tail_ && rec < rec_head_ ? recs_[rec % rec_cap_].fence : 0; }
    RecState rec_state(uint64_t rec) const { return recs_[rec % rec_cap_].state; }

    // ---- degrade, free, destroy ----
    // B degraded or lost: records not yet copied are Dropped (rb_lost, AFR_RB_LOST reason=b_unusable); Provisional ones
    // become Final (nothing better can come); every fence not seen signalled is parked, never recycled (addendum 5).
    // Returns the number of records dropped.
    uint32_t b_unusable(Actions& act) {
        b_gone_ = true;
        uint32_t n = 0;
        for (uint64_t pos = rec_tail_; pos < rec_head_; ++pos) {
            ResRec& r = recs_[pos % rec_cap_];
            if (r.state == RecState::Dropped) continue;
            if (r.point == Point::None) {
                count(r);
                st_->add(RS::rb_lost);
                undelivered_dec();
                r.state = RecState::Dropped;
                ++n;
            } else if (r.point == Point::Provisional) {
                r.point = Point::Final;
                undelivered_dec();
            }
        }
        retire(act);
        return n;
    }
    // vkFreeMemory of a paired allocation: its ranges are never copied (rb_dropped_freed).
    void alloc_freed(const void* alloc) {
        for (uint64_t e = range_tail_; e < range_head_; ++e) {
            RangeEntry& re = ranges_[e % range_cap_];
            if (re.alloc != alloc || re.all_dead) continue;
            re.all_dead = true;
            // counted only when the bytes could still have been copied (a Final record's were delivered already)
            if (re.rec >= rec_tail_ && pending(recs_[re.rec % rec_cap_])) st_->add(RS::rb_dropped_freed);
        }
    }
    // Device destroy, after the B drain and prove_all: drops what is left and hands back every fence.
    void drain(Actions& act) {
        b_unusable(act);
        retire(act);
    }

    // ---- state ----
    // Records not Final and not Dropped. The atomic copy is the fast-path check of the hooked waits (one acquire load,
    // without the lock); it is raised at reservation.
    uint32_t undelivered() const { return undelivered_; }
    const std::atomic<uint32_t>& undelivered_atomic() const { return undelivered_a_; }
    uint64_t live_records() const { return rec_head_ - rec_tail_; }
    uint64_t live_ranges() const { return range_head_ - range_tail_; }
    const ResRec& rec(uint64_t pos) const { return recs_[pos % rec_cap_]; }
    bool b_gone() const { return b_gone_; }
    ResStats* stats() const { return st_; }

private:
    struct Slot {
        uint64_t bq = 0, aq = 0;
        bool shared = false;
        uint64_t done_seq = 0;
    };

    static bool pending(const ResRec& r) { return r.state != RecState::Dropped && r.point != Point::Final; }
    void undelivered_inc() {
        ++undelivered_;
        undelivered_a_.store(undelivered_, std::memory_order_release);
        st_->set(RS::rb_undelivered, undelivered_);
    }
    void undelivered_dec() {
        if (undelivered_) --undelivered_;
        undelivered_a_.store(undelivered_, std::memory_order_release);
        st_->set(RS::rb_undelivered, undelivered_);
    }
    void count(ResRec& r) {
        if (r.counted) return;
        r.counted = true;
        st_->add(RS::rb_recs);
    }

    void mask_older(const void* alloc, const StridedRange& w, uint64_t seq, uint32_t cb) {
        if (sr_empty(w)) return;
        for (uint64_t e = range_tail_; e < range_head_; ++e) {
            RangeEntry& re = ranges_[e % range_cap_];
            if (re.alloc != alloc || re.all_dead) continue;
            if (!(re.seq < seq || (re.seq == seq && re.cb < cb))) continue;  // only strictly older keys lose bytes
            if (re.rec < rec_tail_) continue;
            const ResRec& r = recs_[re.rec % rec_cap_];
            if (!pending(r)) continue;  // Final or Dropped: never copied again
            if (!overlaps(re.r, w)) continue;
            if (sr_contiguous(w) && w.off <= sr_begin(re.r) && sr_end(re.r) <= sr_end(w)) {
                re.all_dead = true;
                continue;
            }
            if (re.ndead < kMaxDead) re.dead[re.ndead++] = w;
            else {
                re.dead[kMaxDead - 1] = sr_hull(re.dead[kMaxDead - 1], w);  // errs towards copying less
                st_->add(RS::rb_mask_overflow);
            }
        }
    }

    void add_mark(const Mark& m) {
        for (Mark& x : marks_)
            if (x.kind == m.kind && x.obj == m.obj && x.value == m.value) {  // a re-submitted fence (see mark_fence)
                a_proven_upto(x);
                x = m;
                return;
            }
        if (marks_.size() == mark_cap_) {
            marks_.erase(marks_.begin());
            st_->add(RS::rb_mark_overflow);
        }
        marks_.push_back(m);
    }

    void prove_marks(uint64_t obj, MarkKind kind, uint64_t value, Proof p, Trigger t, const CopySink& sink, Actions& act) {
        for (size_t i = 0; i < marks_.size();) {
            const Mark m = marks_[i];
            if (m.obj != obj || m.kind != kind || m.value > value) {
                ++i;
                continue;
            }
            // Without proof.b the mark stays: only records whose own fence was seen are copied now, the rest wait for
            // a point that proves B (retire() drops the mark once nothing pending is behind it).
            if (p.b) marks_.erase(marks_.begin() + static_cast<ptrdiff_t>(i));
            else ++i;
            deliver_upto(m.slot, m.aq, m.seq, p, t, sink, act);
            if (act.b_gone) break;
        }
        retire(act);
    }

    // A mark of submit S (A queue aq) on `slot` was proven. Records on the slot with seq <= S: B-proven ones (proof.b) are
    // copied even when still Reserved (critique problem 3: the B fence or semaphore of S signalled, so B's submit of S, and
    // on an unshared slot every earlier one of the slot, went through and finished); without proof.b only records whose
    // own fence was seen signalled. proof.a covers the records of A queue aq only (Final); another A queue's records on a
    // shared slot get Provisional.
    void deliver_upto(uint8_t slot, uint64_t aq, uint64_t S, Proof p, Trigger t, const CopySink& sink, Actions& act) {
        if (slot >= nslots_) return;
        const bool shared = slots_[slot].shared;
        for (uint64_t pos = rec_tail_; pos < rec_head_; ++pos) {
            ResRec& r = recs_[pos % rec_cap_];
            if (r.seq > S) break;
            if (r.slot != slot || !pending(r)) continue;
            if (r.state == RecState::Reserved && (!p.b || (shared && r.seq != S))) continue;
            deliver_proven(r, p, aq, t, sink, act);
            if (act.b_gone) return;
        }
    }
    // proof.a is about A queue a_cover (kAnyQueue: every A queue). On an unshared slot every record is of the slot's one A
    // queue, so the queue test only matters on a shared slot.
    void deliver_proven(ResRec& r, Proof p, uint64_t a_cover, Trigger t, const CopySink& sink, Actions& act) {
        if (!pending(r)) return;
        const bool b_ok = p.b || r.fence_done || r.b_proven;
        if (!b_ok) return;
        if (p.b) r.b_proven = true;
        const bool covers = a_cover == kAnyQueue || r.aq == a_cover || !(r.slot < nslots_ && slots_[r.slot].shared);
        deliver(r, (p.a && covers) || r.a_proven ? Point::Final : Point::Provisional, t, sink, act);
    }
    // The fence of mark x was reset and submitted again: A finished x's submit and, on its A queue, everything before it.
    void a_proven_upto(const Mark& x) {
        if (x.slot >= nslots_) return;
        const bool shared = slots_[x.slot].shared;
        for (uint64_t pos = rec_tail_; pos < rec_head_; ++pos) {
            ResRec& r = recs_[pos % rec_cap_];
            if (r.seq > x.seq) break;
            if (r.slot != x.slot || !pending(r) || (shared && r.aq != x.aq)) continue;
            r.a_proven = true;
        }
    }
    QWait wait_on(ResRec& r, uint64_t pos, Handle* fence, uint64_t* rec) {
        if (r.state != RecState::Submitted || !r.fence) return QWait::Pending;  // Reserved, or committed without a fence
        ++r.pins;
        *fence = r.fence;
        *rec = pos;
        return QWait::Fence;
    }

    // Copies record r up to point `to` (no-op when it is already there). Masks are the dead lists filled at plan time.
    void deliver(ResRec& r, Point to, Trigger t, const CopySink& sink, Actions& act) {
        if (!pending(r) || r.point >= to) return;
        if (r.state == RecState::Reserved) st_->add(RS::rb_reserved_delivered);
        const bool recopy = r.point == Point::Provisional;
        Span spans[kCopySpans];
        Span out[kCopySpans];
        uint64_t copied = 0, masked = 0;
        for (uint64_t e = r.r0; e < r.r0 + r.nr; ++e) {
            const RangeEntry& re = ranges_[e % range_cap_];
            const uint64_t total = sr_bytes(re.r);
            if (re.all_dead) {
                masked += total;
                continue;
            }
            size_t ns = 0;
            uint64_t row_bytes = 0;
            const uint32_t rows = sr_contiguous(re.r) ? 1u : re.r.count;
            const StridedRange whole = sr_contiguous(re.r) ? sr_span(re.r.off, total) : re.r;
            for (uint32_t row = 0; row < rows; ++row) {
                const size_t k = subtract_row(whole, row, re.dead, re.ndead, out, kCopySpans);
                const Span rw = sr_row(whole, row);
                if (k > kCopySpans) {
                    st_->add(RS::rb_mask_overflow);
                    masked += rw.len;
                    continue;
                }
                uint64_t got = 0;
                for (size_t i = 0; i < k; ++i) {
                    if (ns == kCopySpans) {
                        if (!flush(sink, re.alloc, r.seq, spans, ns, act)) return;
                        ns = 0;
                    }
                    spans[ns++] = out[i];
                    got += out[i].len;
                }
                row_bytes += got;
                masked += rw.len - got;
            }
            if (ns && !flush(sink, re.alloc, r.seq, spans, ns, act)) return;
            copied += row_bytes;
        }
        st_->add(rs_flush(t));
        if (recopy) st_->add(RS::rb_recopy);
        else {
            st_->add(RS::rb_delivered);
            st_->add(RS::rb_delivered_bytes, copied);
            st_->add(RS::rb_masked_bytes, masked);
        }
        if (to == Point::Provisional) st_->add(RS::rb_provisional);
        r.point = to;
        if (to == Point::Final) undelivered_dec();
    }
    bool flush(const CopySink& sink, const void* alloc, uint64_t seq, const Span* spans, size_t n, Actions& act) {
        if (!sink.copy) return true;
        if (sink.copy(sink.ctx, alloc, seq, spans, n) < 0) {
            act.b_gone = true;
            return false;
        }
        return true;
    }

    // Retires from the head: Dropped records, and Final ones whose fence was seen signalled (or that have none); a pinned
    // record stops it. Fences go to `act` (give when signalled, park otherwise or once B is gone). Then drops marks that
    // nothing pending is left behind.
    void retire(Actions& act) {
        size_t moved = 0;
        for (; moved < park_later_.size() && act.npark < kMaxActions; ++moved) act.park[act.npark++] = park_later_[moved];
        park_later_.erase(park_later_.begin(), park_later_.begin() + static_cast<ptrdiff_t>(moved));
        while (rec_tail_ < rec_head_ && !act.full()) {
            ResRec& r = recs_[rec_tail_ % rec_cap_];
            if (r.pins || !r.closed) break;  // a submit thread still holds its position (commit / drop to come)
            const bool dropped = r.state == RecState::Dropped;
            const bool done = r.state == RecState::Submitted && r.point == Point::Final && (r.fence_done || !r.fence);
            if (!dropped && !done) break;
            if (r.fence) {
                if (r.fence_done && !b_gone_) act.give[act.ngive++] = r.fence;
                else act.park[act.npark++] = r.fence;
            }
            const uint64_t end = r.r0 + r.nr;
            if (end > range_tail_) range_tail_ = std::min(end, range_head_);
            ++rec_tail_;
        }
        if (marks_.empty()) return;
        uint64_t oldest[kMaxSlots];  // per slot, the oldest seq still pending
        std::fill(oldest, oldest + kMaxSlots, UINT64_MAX);
        for (uint64_t pos = rec_tail_; pos < rec_head_; ++pos) {
            const ResRec& r = recs_[pos % rec_cap_];
            if (r.slot < kMaxSlots && pending(r)) oldest[r.slot] = std::min(oldest[r.slot], r.seq);
        }
        marks_.erase(std::remove_if(marks_.begin(), marks_.end(),
                                    [&](const Mark& m) { return m.slot >= kMaxSlots || oldest[m.slot] > m.seq; }),
                     marks_.end());
    }

    int64_t find(uint64_t seq) const {
        uint64_t lo = rec_tail_, hi = rec_head_;
        while (lo < hi) {
            const uint64_t mid = lo + (hi - lo) / 2;
            const uint64_t s = recs_[mid % rec_cap_].seq;
            if (s == seq) return static_cast<int64_t>(mid);
            if (s < seq) lo = mid + 1;
            else hi = mid;
        }
        return -1;
    }

    uint32_t rec_cap_, range_cap_, mark_cap_;
    std::vector<ResRec> recs_;
    std::vector<RangeEntry> ranges_;
    std::vector<Mark> marks_;
    std::vector<Handle> park_later_;
    uint64_t rec_head_ = 0, rec_tail_ = 0, range_head_ = 0, range_tail_ = 0;
    uint64_t seq_ = 0;
    Slot slots_[kMaxSlots];
    uint8_t nslots_ = 0;
    uint32_t undelivered_ = 0;
    std::atomic<uint32_t> undelivered_a_{0};
    bool b_gone_ = false;
    ResStats* st_;
};

// ---- the plan of one submit (afr::plan_submit, under ResDev::mu) -------------------------------------------------------
// Does a command buffer that runs B-only need a record? Readback ranges, or a covered query whose owner becomes B (End,
// Write, Reset): every such submit gets a record with a layer fence, even without ranges (critique problem 1a).
inline bool needs_record(const AfrCbRec* r) { return r && (!r->rb.empty() || r->has_ends()); }

// Step 3 of the plan for command buffer `cb`, after routing: `full` and `none` as for query_apply. Must be preceded by
// the room check (ResCore::room_for with r->rb.size(), else the caller adds kWhyRingFull and routes it to both), the
// kWhyQueueOverflow test (sr.slot == kSlotNone) and rb_read_later (kWhyRbGpuRead). Returns false when the caller let a
// command buffer that needs a record run B-only on a queue without a slot (a planning error, counted res_no_slot): its
// ranges are never copied, and its queries are owned by kQownNoSlot so that every WAIT read answers Lost, never a stale
// Ready.
inline bool plan_cb(ResCore& core, SubmitRes& sr, uint32_t cb, const AfrCbRec* r, uint8_t full, uint8_t none, QueryApplyOut* qo) {
    if (!r) return true;
    const bool b_only = (full & 3u) == kDevB;
    bool ok = true;
    if (b_only && needs_record(r)) {
        if (sr.slot != kSlotNone) {
            if (sr.rec < 0) sr.rec = static_cast<int64_t>(core.reserve(sr.seq, sr.slot, sr.aq));
            for (const AfrRbWrite& w : r->rb) core.add_range(static_cast<uint64_t>(sr.rec), w.alloc, w.r, cb);
        } else {
            ok = false;
            core.stats()->add(RS::res_no_slot);
        }
    } else if (full & kDevA) {
        for (const AfrRbWrite& w : r->rb) core.note_a_write(w.alloc, w.r, sr.seq, cb);
    }
    const uint32_t before = qo->ends_b;
    query_apply(r, full, none, sr.seq, sr.slot == kSlotNone ? kQownNoSlot : sr.slot, qo);
    if (sr.rec >= 0 && qo->ends_b > before) core.add_query_ends(static_cast<uint64_t>(sr.rec), qo->ends_b - before);
    return ok;
}

}  // namespace wdb::mirror::afr
