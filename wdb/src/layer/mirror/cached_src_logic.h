// Stage 2b P10 (DECISIONS addendum 2, ruling 27): CPU-written cached memory reaches B. Pure part: the per-command-buffer list
// of source byte ranges in readback-class (HOST_CACHED / refused) allocations that A's transfer commands read, copied from A's
// mapping to B's at submit (memory.cpp mem_cached_src_submit). Unit-tested without Vulkan (tests/unit/test_cached_src.cpp).
//
// Bounded: a command with more than kMaxRegions regions, or one whose bytes cannot be computed, lists its buffer's whole bound
// range; a full list widens the entry of the same allocation to the hull of both; a full list without an entry of that
// allocation loses the range (counted, B stays stale for it). The first two set `widened` (the cached_overflows counter).
//
// GPU-written bytes are not the CPU's: A's mapping may hold them before A's write finished, while B already ran (or will run, in
// queue order) its own write, or holds a B-only P4 write not yet delivered to A. So the list also notes the readback writes of the
// command buffer (`w`): a read listed after a write of the same bytes in the same command buffer is clipped at record time, and at
// submit the writes become per-allocation marks (`Marks`) that keep their bytes out of the copy until a host wait that began after
// that submit (fence, timeline, idle) reports done.
#pragma once

#include <cstdint>

namespace wdb::mirror::csrc {

inline constexpr uint32_t kMaxRegions = 16;  // regions per command listed one by one; more: the buffer's whole bound range
inline constexpr uint32_t kCap = 64;         // ranges per command buffer
inline constexpr uint32_t kCapW = 16;        // GPU-written ranges per command buffer
inline constexpr uint32_t kMarks = 8;        // in-flight GPU-written ranges per allocation; more: the whole allocation
inline constexpr uint32_t kPieces = kCapW + kMarks + 2;  // pieces left of one range after cutting (each cut adds at most one)

struct Range {
    const void* alloc;  // the allocation (MemExt*, opaque here)
    uint64_t off, len;  // allocation offsets
};
inline uint64_t range_end(const Range& r) { return r.off + r.len; }

enum class Added : uint8_t { Listed, Hull, Lost };

// [off, off + len) of `alloc` minus every cut of the same allocation: writes the pieces left, in order, to out (room for
// kPieces). Returns their number.
inline uint32_t cut(const void* alloc, uint64_t off, uint64_t len, const Range* cuts, uint32_t ncut, Range* out) {
    if (len == 0) return 0;
    uint32_t n = 1;
    out[0] = Range{alloc, off, len};
    for (uint32_t c = 0; c < ncut && n; ++c) {
        const Range& k = cuts[c];
        if (k.alloc != alloc || k.len == 0) continue;
        const uint64_t ks = k.off, ke = range_end(k);
        uint32_t m = n;
        for (uint32_t i = 0; i < m;) {
            const uint64_t s = out[i].off, e = range_end(out[i]);
            if (ke <= s || e <= ks) {
                ++i;
                continue;
            }
            const bool left = s < ks, right = ke < e;
            if (left && right && n < kPieces) {
                out[i].len = ks - s;
                out[n++] = Range{alloc, ke, e - ke};
                ++i;
            } else if (left) {
                out[i].len = ks - s;
                ++i;
            } else if (right) {
                out[i].off = ke;
                out[i].len = e - ke;
                ++i;
            } else {  // covered: drop it
                out[i] = out[--n];
                if (n < m) --m;
                else ++i;
            }
        }
    }
    for (uint32_t i = 1; i < n; ++i)  // in offset order (at most kPieces)
        for (uint32_t j = i; j > 0 && out[j].off < out[j - 1].off; --j) {
            const Range t = out[j];
            out[j] = out[j - 1];
            out[j - 1] = t;
        }
    return n;
}

struct List {
    Range r[kCap];
    uint32_t n = 0;
    bool widened = false;  // a command listed a whole bound range, or a range went into a hull (counted per submit)
    uint32_t lost = 0;     // ranges that found no room (no entry of their allocation in a full list)
    Range w[kCapW];        // readback writes of this command buffer (GPU-written bytes), in allocation offsets
    uint32_t nw = 0;
    bool w_lost = false;   // a write found no room: its bytes are not known (counted as cached_lost at submit)

    void clear() {
        n = 0;
        widened = false;
        lost = 0;
        nw = 0;
        w_lost = false;
    }

    // A GPU write of [off, off + len) of `alloc`, in command order. Merges like add(); a full list takes the hull with a write
    // of the same allocation (errs towards keeping more bytes out of the copy), else sets w_lost.
    void add_write(const void* alloc, uint64_t off, uint64_t len) {
        if (len == 0 || !alloc) return;
        const uint64_t end = off + len < off ? UINT64_MAX : off + len;
        for (uint32_t i = 0; i < nw; ++i) {
            Range& e = w[i];
            if (e.alloc != alloc || (nw < kCapW && (off > range_end(e) || end < e.off))) continue;
            const uint64_t lo = e.off < off ? e.off : off, hi = range_end(e) > end ? range_end(e) : end;
            e.off = lo;
            e.len = hi - lo;
            return;
        }
        if (nw < kCapW) {
            w[nw++] = Range{alloc, off, end - off};
            return;
        }
        w_lost = true;
    }

    // A transfer source read, in command order: the bytes an earlier command of this command buffer wrote are the GPU's, not
    // the CPU's, and are left out; what remains is listed (add).
    Added add_read(const void* alloc, uint64_t off, uint64_t len) {
        if (nw == 0) return add(alloc, off, len);
        Range pc[kPieces];
        const uint32_t np = cut(alloc, off, len, w, nw, pc);
        Added worst = Added::Listed;
        for (uint32_t i = 0; i < np; ++i) {
            const Added a = add(alloc, pc[i].off, pc[i].len);
            if (a == Added::Lost || (a == Added::Hull && worst == Added::Listed)) worst = a;
        }
        return worst;
    }

    // [off, off + len) of `alloc`. Merges into an entry of the same allocation that it overlaps or touches; otherwise appends;
    // a full list takes the hull with an entry of the same allocation, else loses it.
    Added add(const void* alloc, uint64_t off, uint64_t len) {
        if (len == 0 || !alloc) return Added::Listed;
        const uint64_t end = off + len < off ? UINT64_MAX : off + len;
        for (uint32_t i = 0; i < n; ++i) {
            Range& e = r[i];
            if (e.alloc != alloc || off > range_end(e) || end < e.off) continue;
            const uint64_t lo = e.off < off ? e.off : off, hi = range_end(e) > end ? range_end(e) : end;
            e.off = lo;
            e.len = hi - lo;
            return Added::Listed;
        }
        if (n < kCap) {
            r[n++] = Range{alloc, off, end - off};
            return Added::Listed;
        }
        for (uint32_t i = 0; i < n; ++i) {
            Range& e = r[i];
            if (e.alloc != alloc) continue;
            const uint64_t lo = e.off < off ? e.off : off, hi = range_end(e) > end ? range_end(e) : end;
            e.off = lo;
            e.len = hi - lo;
            widened = true;
            return Added::Hull;
        }
        ++lost;
        return Added::Lost;
    }

    // vkCmdExecuteCommands: the primary carries its secondaries' ranges (reads after the primary's earlier writes are
    // clipped), then their writes.
    void merge(const List& s) {
        for (uint32_t i = 0; i < s.n; ++i) add_read(s.r[i].alloc, s.r[i].off, s.r[i].len);
        for (uint32_t i = 0; i < s.nw; ++i) add_write(s.w[i].alloc, s.w[i].off, s.w[i].len);
        widened = widened || s.widened;
        lost += s.lost;
        w_lost = w_lost || s.w_lost;
    }
};

// One allocation's GPU-written ranges of submits not yet known done on A. `seq`: the device's mark sequence when the submit was
// made; a mark is live while seq > done, `done` being the newest sequence a finished host wait began after (the caller's
// atomics). Guarded by the caller's lock.
struct Marks {
    struct M {
        uint64_t off, len, seq;
    } m[kMarks];
    uint32_t n = 0;
    uint64_t all_seq = 0;  // the whole allocation (marks overflowed)

    uint64_t newest() const {
        uint64_t s = all_seq;
        for (uint32_t i = 0; i < n; ++i) s = m[i].seq > s ? m[i].seq : s;
        return s;
    }
    void add(uint64_t off, uint64_t len, uint64_t seq, uint64_t done) {
        if (len == 0) return;
        if (all_seq <= done) all_seq = 0;
        for (uint32_t i = 0; i < n;) {  // dead marks go first
            if (m[i].seq <= done) m[i] = m[--n];
            else ++i;
        }
        const uint64_t end = off + len < off ? UINT64_MAX : off + len;
        for (uint32_t i = 0; i < n; ++i) {
            M& e = m[i];
            if (off > e.off + e.len || end < e.off) continue;
            const uint64_t lo = e.off < off ? e.off : off, hi = e.off + e.len > end ? e.off + e.len : end;
            e.off = lo;
            e.len = hi - lo;
            e.seq = seq > e.seq ? seq : e.seq;
            return;
        }
        if (n < kMarks) {
            m[n++] = M{off, end - off, seq};
            return;
        }
        all_seq = seq > all_seq ? seq : all_seq;
    }
    // [off, off + len) minus the live marks: pieces to copy written to out (room for kPieces), their number returned.
    uint32_t pieces(const void* alloc, uint64_t off, uint64_t len, uint64_t done, Range* out) const {
        if (all_seq > done) return 0;
        Range live[kMarks];
        uint32_t k = 0;
        for (uint32_t i = 0; i < n; ++i)
            if (m[i].seq > done) live[k++] = Range{alloc, m[i].off, m[i].len};
        return cut(alloc, off, len, live, k, out);
    }
};

// A buffer-relative source range [off, off + len) placed in its allocation: clipped to the buffer's bound bytes [0, req_size).
// False when nothing of it lies inside (a malformed command: nothing listed).
inline bool place(uint64_t bind_off, uint64_t req_size, uint64_t off, uint64_t len, uint64_t* aoff, uint64_t* alen) {
    if (off >= req_size || len == 0) return false;
    if (len > req_size - off) len = req_size - off;
    *aoff = bind_off + off;
    *alen = len;
    return true;
}

}  // namespace wdb::mirror::csrc
