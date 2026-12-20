// Mirror mode, byte-exact write-back of shadowed memory (docs/DESIGN.md invariants 18-20).
//
// A shadowed allocation keeps a private twin: what the layer last wrote to A and B. A dirty pass (memory.cpp
// writeback_pages) compares the shadow with the twin over the pages the dirty backend reported, and only the bytes that
// differ are copied (shadow -> twin -> A, B). Bytes the CPU did not change are never written, so GPU writes into the same
// page survive. Blind spot: a CPU write that restores a byte's twin value is invisible (the shadow equals the twin), which
// is only safe for memory the GPU never writes (the D3D12 UPLOAD contract; readback memory is never shadowed).
//
// Pure and header-only so it can be unit-tested and benchmarked without a device (tests/unit/test_writeback.cpp).
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace wdb::mirror {

// True when at least one byte of v is zero (the classic has-zero-byte bithack: exact, no false positives).
inline bool word_has_zero_byte(uint64_t v) { return ((v - 0x0101010101010101ull) & ~v & 0x8080808080808080ull) != 0; }

// Calls emit(off, n) for every maximal run of bytes in [0, len) where cur differs from twin, in ascending order. Runs may
// cross 64-bit words; an equal byte always ends a run (gaps are never bridged). Returns the number of runs.
//
// Word by word: XOR == 0 ends the current run; an XOR with no zero byte extends (or starts) the run by 8; otherwise the
// word's bytes are walked. `cur` may be written concurrently (the application's shadow): each word is loaded once and
// the byte walk uses that load, so the runs are consistent with one read of every word.
template <class Emit>
size_t diff_runs(const uint8_t* cur, const uint8_t* twin, size_t len, Emit&& emit) {
    size_t runs = 0, start = 0;
    bool in = false;
    size_t i = 0;
    for (; i + 8 <= len; i += 8) {
        uint64_t a, b;
        std::memcpy(&a, cur + i, 8);
        std::memcpy(&b, twin + i, 8);
        const uint64_t x = a ^ b;
        if (x == 0) {
            if (in) {
                emit(start, i - start);
                ++runs;
                in = false;
            }
            continue;
        }
        if (!word_has_zero_byte(x)) {
            if (!in) {
                start = i;
                in = true;
            }
            continue;
        }
        uint8_t xb[8];
        std::memcpy(xb, &x, 8);  // byte k of the word at address i + k, whatever the endianness
        for (size_t k = 0; k < 8; ++k) {
            if (xb[k]) {
                if (!in) {
                    start = i + k;
                    in = true;
                }
            } else if (in) {
                emit(start, i + k - start);
                ++runs;
                in = false;
            }
        }
    }
    for (; i < len; ++i) {  // the tail (< 8 bytes), clipped to len
        if (cur[i] != twin[i]) {
            if (!in) {
                start = i;
                in = true;
            }
        } else if (in) {
            emit(start, i - start);
            ++runs;
            in = false;
        }
    }
    if (in) {
        emit(start, len - start);
        ++runs;
    }
    return runs;
}

// vkInvalidateMappedMemoryRanges on a shadow (invariant 20): a three-way merge of [0, len). Where the shadow differs from the
// twin (CPU writes not yet written back) the shadow byte is kept and the twin left unchanged, so the next write-back still
// sends it; everywhere else A's byte (`real`) goes to the twin and the shadow. Returns the number of bytes taken from A (where the
// shadow equalled the twin).
//
// The application may write the shadow while this runs (the ruling 60 U3 merge runs at completion points on whatever thread waits,
// review F2). So the shadow is never written where A equals the twin (nothing changed there), and where A differs it is updated by
// compare-and-swap of the word read for the decision: a CPU store that lands between that read and the update fails the swap, the
// word is read again and the CPU's byte now differs from the twin, so it is kept (and written back by the next pass). A word whose
// swap keeps failing (kMergeRetries) is merged byte by byte: a byte whose swap fails was stored by the CPU and is kept, every other
// byte takes A's (each completion point merges a submit's ranges once, so nothing may be left for a later merge). `real` is read in
// chunks (A's mapping may be uncached: few wide reads). Not covered (as for every twin-diff): a CPU store of the twin's own value.
inline constexpr int kMergeRetries = 64;
inline size_t merge_invalidate(uint8_t* shadow, uint8_t* twin, const uint8_t* real, size_t len) {
    size_t taken = 0, i = 0;
    auto one_byte = [&](size_t k, uint8_t a) {
        uint8_t sv = __atomic_load_n(shadow + k, __ATOMIC_RELAXED);
        if (sv != twin[k]) return;  // a CPU write not written back yet
        ++taken;
        if (a == sv) return;
        if (__atomic_compare_exchange_n(shadow + k, &sv, a, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) twin[k] = a;
    };
    auto one_word = [&](size_t k, uint64_t a) {  // shadow + k is 8-byte aligned
        uint64_t* sp = reinterpret_cast<uint64_t*>(shadow + k);
        uint64_t t;
        std::memcpy(&t, twin + k, 8);
        uint64_t sv = __atomic_load_n(sp, __ATOMIC_RELAXED);
        for (int tries = 0;; ++tries) {
            const uint64_t x = sv ^ t;
            uint64_t same = 0;  // 0xff in every byte where the shadow equals the twin
            for (int b = 0; b < 8; ++b)
                if (((x >> (8 * b)) & 0xffu) == 0) same |= 0xffull << (8 * b);
            const uint64_t nv = (sv & ~same) | (a & same);
            if (nv == sv) {  // A equals the twin wherever the CPU did not write: nothing to store
                taken += static_cast<size_t>(__builtin_popcountll(same) / 8);
                return;
            }
            if (__atomic_compare_exchange_n(sp, &sv, nv, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
                taken += static_cast<size_t>(__builtin_popcountll(same) / 8);
                const uint64_t nt = (t & ~same) | (a & same);
                std::memcpy(twin + k, &nt, 8);
                return;
            }
            if (tries == kMergeRetries) {  // the CPU keeps storing into this word: byte by byte (a failed byte swap is a CPU byte, kept)
                uint8_t ab[8];
                std::memcpy(ab, &a, 8);
                for (size_t b = 0; b < 8; ++b) one_byte(k + b, ab[b]);
                return;
            }
        }
    };
    constexpr size_t kChunk = 4096;
    uint8_t buf[kChunk];
    while (i < len) {
        const size_t n = len - i < kChunk ? len - i : kChunk;
        std::memcpy(buf, real + i, n);
        size_t j = 0;
        for (; j < n && (reinterpret_cast<uintptr_t>(shadow + i + j) & 7u) != 0; ++j) one_byte(i + j, buf[j]);
        for (; j + 8 <= n; j += 8) {
            uint64_t a, t;
            std::memcpy(&a, buf + j, 8);
            std::memcpy(&t, twin + i + j, 8);
            if (a == t) {  // the GPU changed nothing here: count, never store
                const uint64_t sv = __atomic_load_n(reinterpret_cast<const uint64_t*>(shadow + i + j), __ATOMIC_RELAXED);
                const uint64_t x = sv ^ t;
                for (int b = 0; b < 8; ++b) taken += ((x >> (8 * b)) & 0xffu) == 0 ? 1 : 0;
                continue;
            }
            one_word(i + j, a);
        }
        for (; j < n; ++j) one_byte(i + j, buf[j]);
        i += n;
    }
    return taken;
}

}  // namespace wdb::mirror
