// Mirror mode, GPU writes into shadowed upload memory (DESIGN.md invariant 20a, review finding F3 of round o, REALAPPS U3):
// the pure bookkeeping. memory.cpp feeds it; tests/unit/test_gpu_written.cpp tests it without Vulkan.
//
// What counts as a GPU write is decided on evidence only:
//   CbList   per command buffer, A's recording: the byte ranges its commands may write in upload-class allocations (transfer
//            destinations with their exact bytes, image / attachment / transform feedback destinations with the resource's bound
//            range), the (descriptor set, set index, pipeline) uses of draws and dispatches whose pipeline may write a storage
//            buffer binding of that set (resolved into ranges at submit, against the set's descriptors at that time), and whether a
//            draw or dispatch stores through a device address.
//   Tracker  per device: the submits that carry such ranges (entries), and what the host can learn about their completion. Each
//            recorded submit gets a serial on its queue; a fence, a timeline signal and a binary signal remember the submit that
//            signals them; a wait remembers which signal it waited for. Completion is learned only from the application's own
//            completion points: a fence seen signalled (every submit up to its serial on its queue is done: a fence's first
//            synchronisation scope holds every earlier command of the queue), a timeline value reached (every recorded signal of that
//            semaphore with a value not above it is done: timeline signals are strictly increasing in execution order), a queue or
//            the device idle, and, through the recorded waits, the submits a completed submit waited for. A done entry's ranges are
//            handed out once (take_done) and the entry goes; nothing is handed out for a submit that is not known to be done.
// Nothing is recorded while no entry is pending and the submit itself carries no range (active() false): then a completion
// point costs one load of an atomic in the caller.
#pragma once

#include <algorithm>
#include <cstdint>
#include <vector>

namespace wdb::mirror::gwr {

// A byte range of one allocation. In a CbList `alloc` is the VkDeviceMemory wrapper and `id` its allocation id (checked before
// use: the wrapper may have been reused); in the Tracker `alloc` is the allocation's state (MemExt), valid until forget_alloc.
struct Range {
    const void* alloc = nullptr;
    uint32_t id = 0;
    uint64_t off = 0, len = 0;
};
inline uint64_t range_end(const Range& r) { return r.off + r.len < r.off ? UINT64_MAX : r.off + r.len; }

// Adds [off, off + len) of `alloc` to v, merged into a range of the same allocation it overlaps or touches. Returns false when
// nothing was added (empty).
inline bool add_range(std::vector<Range>& v, const void* alloc, uint32_t id, uint64_t off, uint64_t len) {
    if (!alloc || len == 0) return false;
    const uint64_t end = off + len < off ? UINT64_MAX : off + len;
    for (Range& e : v) {
        if (e.alloc != alloc || e.id != id || off > range_end(e) || end < e.off) continue;
        const uint64_t lo = std::min(e.off, off), hi = std::max(range_end(e), end);
        e.off = lo;
        e.len = hi - lo;
        return true;
    }
    v.push_back(Range{alloc, id, off, end - off});
    return true;
}

// Sorts by (allocation, offset) and merges overlapping or touching ranges of the same allocation.
inline void normalise(std::vector<Range>& v) {
    std::sort(v.begin(), v.end(), [](const Range& a, const Range& b) {
        if (a.alloc != b.alloc) return a.alloc < b.alloc;
        if (a.id != b.id) return a.id < b.id;
        return a.off < b.off;
    });
    size_t o = 0;
    for (size_t i = 0; i < v.size(); ++i) {
        if (o && v[o - 1].alloc == v[i].alloc && v[o - 1].id == v[i].id && v[i].off <= range_end(v[o - 1])) {
            const uint64_t hi = std::max(range_end(v[o - 1]), range_end(v[i]));
            v[o - 1].len = hi - v[o - 1].off;
            continue;
        }
        v[o++] = v[i];
    }
    v.resize(o);
}

// Per command buffer (A's recording). Capacity is kept across resets (no heap once warm).
struct CbList {
    static constexpr size_t kCap = 64;  // ranges; past it each allocation's ranges collapse into one hull (counted)
    struct Use {
        const void* set;   // the VkDescriptorSet wrapper
        const void* pipe;  // what the pipeline writes (storage_rw.h PipeRw)
        uint32_t sidx;     // the set index it was bound at
    };
    std::vector<Range> r;
    std::vector<Use> uses;
    bool bda = false;     // a draw or dispatch may store through a device address
    uint32_t hulls = 0;   // collapses (kCap reached)

    void clear() {
        r.clear();
        uses.clear();
        bda = false;
        hulls = 0;
    }
    bool empty() const { return r.empty() && uses.empty() && !bda; }
    void add(const void* alloc, uint32_t id, uint64_t off, uint64_t len) {
        if (!add_range(r, alloc, id, off, len)) return;
        if (r.size() <= kCap) return;
        collapse();
    }
    void use(const void* set, uint32_t sidx, const void* pipe) {
        for (const Use& u : uses)
            if (u.set == set && u.sidx == sidx && u.pipe == pipe) return;
        uses.push_back(Use{set, pipe, sidx});
    }
    // vkCmdExecuteCommands: the primary carries what its secondaries carry.
    void merge(const CbList& s) {
        for (const Range& x : s.r) add(x.alloc, x.id, x.off, x.len);
        for (const Use& u : s.uses) use(u.set, u.sidx, u.pipe);
        bda = bda || s.bda;
        hulls += s.hulls;
    }

private:
    void collapse() {
        ++hulls;
        std::vector<Range> out;
        out.reserve(r.size());
        for (const Range& x : r) {
            bool merged = false;
            for (Range& o : out)
                if (o.alloc == x.alloc && o.id == x.id) {
                    const uint64_t lo = std::min(o.off, x.off), hi = std::max(range_end(o), range_end(x));
                    o.off = lo;
                    o.len = hi - lo;
                    merged = true;
                    break;
                }
            if (!merged) out.push_back(x);
        }
        r.swap(out);
    }
};

using Key = uint64_t;  // an opaque handle: a queue, a fence, a semaphore (0: none)

// A signal or wait of a submit: a semaphore, and its value (timeline) or 0 (binary).
struct SemOp {
    Key sem = 0;
    uint64_t value = 0;
    bool timeline = false;
};

class Tracker {
public:
    struct Ref {
        Key q = 0;
        uint64_t s = 0;  // serial on q
    };

    // Entries waiting for completion (the caller mirrors this in an atomic for its fast path).
    size_t pending() const { return entries_.size(); }
    bool active() const { return !entries_.empty(); }

    // A submit to queue q, recorded while active() or when `ranges` is not empty: its serial, its fence, its signals and waits;
    // `ranges` (allocation state pointers) become a pending entry when not empty. Returns the submit's reference.
    Ref submit(Key q, Key fence, const SemOp* sig, uint32_t nsig, const SemOp* wait, uint32_t nwait, std::vector<Range>&& ranges) {
        Queue& qu = queue(q);
        const Ref me{q, ++qu.serial};
        if (fence) put_fence(fence, me);
        for (uint32_t i = 0; i < nwait; ++i) {
            const SemOp& w = wait[i];
            if (!w.sem) continue;
            Dep d;
            d.waiter = me;
            d.sem = w.sem;
            d.timeline = w.timeline;
            d.value = w.value;
            if (!w.timeline) {  // a binary wait consumes the semaphore's pending signal: the one recorded last
                bool found = false;
                for (size_t k = 0; k < sigs_.size(); ++k)
                    if (sigs_[k].sem == w.sem && !sigs_[k].timeline) {
                        d.on = sigs_[k].at;
                        found = true;
                        sigs_.erase(sigs_.begin() + static_cast<long>(k));
                        break;
                    }
                if (!found) continue;  // signalled before recording began: no pending entry can be behind it
            }
            deps_.push_back(d);
        }
        for (uint32_t i = 0; i < nsig; ++i) {
            const SemOp& s = sig[i];
            if (!s.sem) continue;
            if (!s.timeline)
                for (size_t k = 0; k < sigs_.size(); ++k)
                    if (sigs_[k].sem == s.sem && !sigs_[k].timeline) {
                        sigs_.erase(sigs_.begin() + static_cast<long>(k));
                        break;
                    }
            sigs_.push_back(Sig{s.sem, s.value, s.timeline, me});
        }
        if (!ranges.empty()) {
            normalise(ranges);
            entries_.push_back(Entry{me, std::move(ranges)});
            ++submits_with_ranges_;
        }
        return me;
    }

    // A vkQueueBindSparse call on queue q (ruling 61), recorded while active(): its fence, signals and waits, so that a completion
    // learned through it (its fence, a timeline value it signals, a submit that waits for its binary signal) carries on to the
    // submits it waited for, and so that a binary signal it consumes or replaces is never taken for another one. Sparse binding is
    // not ordered against q's command buffers, nor against q's other binds: each call gets a queue of its own (one serial, owner
    // q), so its completion says nothing about anything else submitted to q, and nothing else submitted to q says it is done
    // except q idle or the device idle. Returns its reference (cancel it when A's call failed); {0, 0}: nothing recorded.
    Ref bind(Key q, Key fence, const SemOp* sig, uint32_t nsig, const SemOp* wait, uint32_t nwait) {
        if (!active()) return Ref{};
        const Key pq = kBindTag | ++binds_;
        queues_.push_back(Queue{pq, 0, 0, q});
        return submit(pq, fence, sig, nsig, wait, nwait, {});
    }
    // A binary semaphore operation the tracker cannot follow (vkQueuePresentKHR waits, vkAcquireNextImageKHR signals): the pending
    // binary signal it remembers for `sem` is consumed or replaced, so no later wait is taken to depend on it.
    void binary_elsewhere(Key sem) {
        for (size_t k = 0; k < sigs_.size(); ++k)
            if (sigs_[k].sem == sem && !sigs_[k].timeline) {
                sigs_.erase(sigs_.begin() + static_cast<long>(k));
                return;
            }
    }

    // Completion points.
    void fence_done(Key f) {
        for (size_t i = 0; i < fences_.size(); ++i)
            if (fences_[i].fence == f) {
                const Ref r = fences_[i].at;
                fences_.erase(fences_.begin() + static_cast<long>(i));
                mark(r, 0);
                return;
            }
    }
    void timeline_reached(Key sem, uint64_t v) { reached(sem, v, 0); }
    void queue_idle(Key q) {  // q's submits and its binds
        std::vector<Ref> hit;
        for (const Queue& x : queues_)
            if (x.q == q || x.owner == q) hit.push_back(Ref{x.q, x.serial});
        for (const Ref& r : hit) mark(r, 0);
    }
    void device_idle() {
        for (size_t i = 0; i < queues_.size(); ++i) mark(Ref{queues_[i].q, queues_[i].serial}, 0);
    }
    // A submit that did not happen (A's vkQueueSubmit failed, or the layer could not build it): everything recorded for it goes, not
    // only its entry. Its fence and its signals stay unsignalled (a failed submit leaves them as they were), so a later reset of that
    // fence, or a later signal of the same value, must not be taken for its completion: that would mark every earlier submit of its
    // queue done while they may still run. A binary signal its wait consumed is put back (the wait did not happen). Its serial is not
    // handed out again (a submit on another queue may already wait for one of its signals); the hole is harmless: a later completion
    // of the queue covers it, and nothing names it any more. Returns whether an entry (ranges) went.
    bool cancel(const Ref& r) {
        bool had = false;
        for (size_t i = 0; i < entries_.size(); ++i)
            if (same(entries_[i].at, r)) {
                entries_.erase(entries_.begin() + static_cast<long>(i));
                had = true;
                break;
            }
        fences_.erase(std::remove_if(fences_.begin(), fences_.end(), [&](const FenceRec& x) { return same(x.at, r); }), fences_.end());
        sigs_.erase(std::remove_if(sigs_.begin(), sigs_.end(), [&](const Sig& x) { return same(x.at, r); }), sigs_.end());
        for (size_t i = 0; i < deps_.size();) {
            if (!same(deps_[i].waiter, r)) {
                ++i;
                continue;
            }
            const Dep d = deps_[i];
            deps_.erase(deps_.begin() + static_cast<long>(i));
            if (!d.timeline) sigs_.push_back(Sig{d.sem, 0, false, d.on});
        }
        prune();
        return had;
    }

    // Device A was lost: nothing it wrote is merged any more (its memory no longer holds defined results). Everything goes.
    void clear() {
        entries_.clear();
        fences_.clear();
        sigs_.clear();
        deps_.clear();
    }

    // Moves the ranges of every entry known done into out (normalised: each byte at most once) and drops those entries.
    // Returns the number of entries taken.
    size_t take_done(std::vector<Range>* out) {
        size_t taken = 0;
        for (size_t i = 0; i < entries_.size();) {
            const Entry& e = entries_[i];
            if (done(e.at)) {
                out->insert(out->end(), e.r.begin(), e.r.end());
                entries_.erase(entries_.begin() + static_cast<long>(i));
                ++taken;
                continue;
            }
            ++i;
        }
        if (taken) normalise(*out);
        prune();
        return taken;
    }

    // The allocation is going away: its ranges leave every entry (and an entry left without ranges goes).
    void forget_alloc(const void* alloc) {
        for (size_t i = 0; i < entries_.size();) {
            auto& v = entries_[i].r;
            v.erase(std::remove_if(v.begin(), v.end(), [&](const Range& x) { return x.alloc == alloc; }), v.end());
            if (v.empty()) {
                entries_.erase(entries_.begin() + static_cast<long>(i));
                continue;
            }
            ++i;
        }
        prune();
    }

    bool done(const Ref& r) const {
        const size_t qi = qidx(r.q);
        return qi < queues_.size() && r.s <= queues_[qi].done;
    }
    uint64_t submits_with_ranges() const { return submits_with_ranges_; }
    size_t records() const { return fences_.size() + sigs_.size() + deps_.size(); }
    size_t queues() const { return queues_.size(); }

private:
    struct Queue {
        Key q;
        uint64_t serial = 0, done = 0;
        Key owner = 0;  // a bind's own queue (bind()): the application's queue it was called on
    };
    static constexpr Key kBindTag = Key{1} << 63;  // never set in a dispatchable handle (a user-space pointer)
    struct FenceRec {
        Key fence;
        Ref at;
    };
    struct Sig {
        Key sem;
        uint64_t value;
        bool timeline;
        Ref at;
    };
    struct Dep {
        Ref waiter;
        Key sem = 0;
        bool timeline = false;
        uint64_t value = 0;
        Ref on;  // binary: the signal it consumed
    };
    struct Entry {
        Ref at;
        std::vector<Range> r;
    };

    static bool same(const Ref& a, const Ref& b) { return a.q == b.q && a.s == b.s; }
    size_t qidx(Key q) const {
        for (size_t i = 0; i < queues_.size(); ++i)
            if (queues_[i].q == q) return i;
        return queues_.size();
    }
    Queue& queue(Key q) {
        const size_t i = qidx(q);
        if (i < queues_.size()) return queues_[i];
        queues_.push_back(Queue{q});
        return queues_.back();
    }
    void put_fence(Key f, const Ref& r) {
        for (FenceRec& x : fences_)
            if (x.fence == f) {
                x.at = r;
                return;
            }
        fences_.push_back(FenceRec{f, r});
    }
    // Everything up to r.s on r.q is done; then what the waits of those submits imply. depth bounds the recursion (a cycle cannot
    // exist in valid use; the bound only keeps a malformed one finite). The queue is found by index each time: the recursion never
    // adds a queue (every Ref names one a submit recorded), but no reference into queues_ is held across it either way.
    void mark(const Ref& r, int depth) {
        if (depth > 64) return;
        size_t qi = qidx(r.q);
        if (qi == queues_.size()) return;  // never recorded: nothing of it can be pending
        if (r.s <= queues_[qi].done) return;
        queues_[qi].done = std::min(r.s, queues_[qi].serial);
        for (size_t i = 0; i < deps_.size();) {
            const uint64_t qdone = queues_[qi].done;
            if (deps_[i].waiter.q != r.q || deps_[i].waiter.s > qdone) {
                ++i;
                continue;
            }
            const Dep d = deps_[i];
            deps_.erase(deps_.begin() + static_cast<long>(i));
            if (d.timeline) reached(d.sem, d.value, depth + 1);
            else mark(d.on, depth + 1);
            qi = qidx(r.q);
            i = 0;  // the list changed under the recursion
        }
    }
    // Every recorded signal of the timeline with a value not above v is done (no cap on how many: the newest of each queue matters).
    void reached(Key sem, uint64_t v, int depth) {
        std::vector<Ref> hit;
        for (const Sig& s : sigs_)
            if (s.sem == sem && s.timeline && s.value <= v) hit.push_back(s.at);
        for (const Ref& r : hit) mark(r, depth);
    }
    // Records nothing can use any more: done fences / signals / waits; everything once no entry is pending.
    void prune() {
        if (entries_.empty()) {
            fences_.clear();
            sigs_.clear();
            deps_.clear();
            queues_.erase(std::remove_if(queues_.begin(), queues_.end(), [](const Queue& x) { return (x.q & kBindTag) != 0; }), queues_.end());
            return;
        }
        fences_.erase(std::remove_if(fences_.begin(), fences_.end(), [&](const FenceRec& x) { return done(x.at); }), fences_.end());
        sigs_.erase(std::remove_if(sigs_.begin(), sigs_.end(), [&](const Sig& x) { return done(x.at); }), sigs_.end());
        deps_.erase(std::remove_if(deps_.begin(), deps_.end(), [&](const Dep& x) { return done(x.waiter); }), deps_.end());
        // A bind's queue goes once it is done (its one serial) or holds no record any more: a later mark of it finds nothing to do.
        queues_.erase(std::remove_if(queues_.begin(), queues_.end(),
                                     [&](const Queue& x) {
                                         if (!(x.q & kBindTag)) return false;
                                         if (x.done >= x.serial) return true;
                                         for (const FenceRec& f : fences_)
                                             if (f.at.q == x.q) return false;
                                         for (const Sig& g : sigs_)
                                             if (g.at.q == x.q) return false;
                                         for (const Dep& d : deps_)
                                             if (d.waiter.q == x.q) return false;
                                         return true;
                                     }),
                      queues_.end());
    }

    std::vector<Queue> queues_;
    std::vector<FenceRec> fences_;
    std::vector<Sig> sigs_;
    std::vector<Dep> deps_;
    std::vector<Entry> entries_;
    uint64_t submits_with_ranges_ = 0;
    uint64_t binds_ = 0;
};

}  // namespace wdb::mirror::gwr
