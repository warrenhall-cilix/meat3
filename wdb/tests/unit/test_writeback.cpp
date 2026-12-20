// Byte-exact twin-diff write-back (src/layer/mirror/writeback.h diff_runs).
#include "doctest/doctest.h"

#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <thread>
#include <utility>
#include <vector>

#include "layer/mirror/writeback.h"

using namespace wdb::mirror;

namespace {

using Runs = std::vector<std::pair<size_t, size_t>>;

Runs diff(const std::vector<uint8_t>& cur, const std::vector<uint8_t>& twin, size_t len) {
    Runs out;
    const size_t n = diff_runs(cur.data(), twin.data(), len, [&](size_t off, size_t cnt) { out.emplace_back(off, cnt); });
    CHECK(n == out.size());
    return out;
}

// The reference: maximal runs of differing bytes, byte by byte.
Runs naive(const std::vector<uint8_t>& cur, const std::vector<uint8_t>& twin, size_t len) {
    Runs out;
    size_t start = 0;
    bool in = false;
    for (size_t i = 0; i < len; ++i) {
        const bool d = cur[i] != twin[i];
        if (d && !in) {
            start = i;
            in = true;
        } else if (!d && in) {
            out.emplace_back(start, i - start);
            in = false;
        }
    }
    if (in) out.emplace_back(start, len - start);
    return out;
}

struct Rng {
    uint64_t s = 0x9E3779B97F4A7C15ull;
    uint64_t next() {
        s ^= s >> 12;
        s ^= s << 25;
        s ^= s >> 27;
        return s * 0x2545F4914F6CDD1Dull;
    }
};

}  // namespace

TEST_CASE("writeback: empty and equal inputs emit nothing") {
    std::vector<uint8_t> a(4096, 7), b(4096, 7);
    CHECK(diff(a, b, 0).empty());
    CHECK(diff(a, b, 4096).empty());
    CHECK(diff(a, b, 5).empty());
}

TEST_CASE("writeback: a fully different input is one run") {
    for (size_t len : {1u, 7u, 8u, 9u, 63u, 64u, 4096u, 4099u}) {
        CAPTURE(len);
        std::vector<uint8_t> a(len, 0x11), b(len, 0x22);
        const Runs r = diff(a, b, len);
        REQUIRE(r.size() == 1);
        CHECK(r[0] == std::make_pair(size_t{0}, len));
    }
}

TEST_CASE("writeback: word fast path and runs that cross words") {
    std::vector<uint8_t> a(256, 0), b(256, 0);
    for (size_t i = 16; i < 48; ++i) a[i] = 0xFF;  // four whole words: the no-zero-byte path
    CHECK(diff(a, b, 256) == Runs{{16, 32}});
    std::vector<uint8_t> c(256, 0), d(256, 0);
    c[7] = 1;  // last byte of word 0 and first byte of word 1: one run across the word boundary
    c[8] = 1;
    CHECK(diff(c, d, 256) == Runs{{7, 2}});
    c[13] = 1;  // inside word 1, separated by equal bytes: a second run
    CHECK(diff(c, d, 256) == Runs{{7, 2}, {13, 1}});
    std::vector<uint8_t> e(64, 0), f(64, 0);
    for (size_t i = 3; i < 29; ++i) e[i] = 5;  // starts mid-word, two whole words, ends mid-word
    CHECK(diff(e, f, 64) == Runs{{3, 26}});
}

TEST_CASE("writeback: equal bytes always split a run (no bridging)") {
    std::vector<uint8_t> a(64, 0), b(64, 0);
    for (size_t i = 0; i < 64; i += 2) a[i] = 1;  // alternating bytes
    const Runs r = diff(a, b, 64);
    REQUIRE(r.size() == 32);
    for (size_t k = 0; k < r.size(); ++k) CHECK(r[k] == std::make_pair(2 * k, size_t{1}));
    std::vector<uint8_t> c(16, 0), d(16, 0);
    c[0] = c[1] = c[2] = c[4] = c[5] = c[6] = c[7] = 9;  // one equal byte inside an otherwise different word
    CHECK(diff(c, d, 16) == Runs{{0, 3}, {4, 4}});
}

TEST_CASE("writeback: the tail is clipped to len") {
    std::vector<uint8_t> a(32, 0), b(32, 0);
    for (size_t i = 0; i < 32; ++i) a[i] = 3;
    CHECK(diff(a, b, 13) == Runs{{0, 13}});  // the bytes past len differ too but are never reported
    std::vector<uint8_t> c(32, 0), d(32, 0);
    c[11] = 1;
    c[12] = 1;
    c[13] = 1;
    CHECK(diff(c, d, 13) == Runs{{11, 2}});
    CHECK(diff(c, d, 11).empty());
}

TEST_CASE("writeback: byte-exact against the naive reference (randomised)") {
    Rng rng;
    for (int iter = 0; iter < 400; ++iter) {
        const size_t len = 1 + rng.next() % 9000;
        std::vector<uint8_t> twin(len + 8), cur;
        for (auto& v : twin) v = static_cast<uint8_t>(rng.next());
        cur = twin;
        // A mix of patterns: sparse single bytes, short and long runs, whole words, and differences at the very end.
        const int writes = static_cast<int>(rng.next() % 64);
        for (int w = 0; w < writes; ++w) {
            const size_t off = rng.next() % len;
            const size_t n = std::min<size_t>(len - off, (rng.next() % 4 == 0) ? 1 + rng.next() % 300 : 1 + rng.next() % 9);
            for (size_t i = 0; i < n; ++i)
                if (rng.next() % 8) cur[off + i] = static_cast<uint8_t>(cur[off + i] + 1 + rng.next() % 255);  // some bytes stay equal
        }
        if (rng.next() % 3 == 0) cur[len - 1] = static_cast<uint8_t>(twin[len - 1] ^ 0x5A);
        CAPTURE(iter);
        CAPTURE(len);
        CHECK(diff(cur, twin, len) == naive(cur, twin, len));
        // An unaligned start (the caller passes page offsets, but nothing in diff_runs relies on alignment).
        if (len > 3) {
            std::vector<uint8_t> c2(cur.begin() + 3, cur.end()), t2(twin.begin() + 3, twin.end());
            CHECK(diff(c2, t2, len - 3) == naive(c2, t2, len - 3));
        }
    }
}

// Documents the coupling of twin-diff with the D3D12 UPLOAD contract (docs/DESIGN.md invariant 18): twin-diff only sees the
// bytes the CPU changed. If the GPU modifies a byte and the CPU then rewrites the value it had before, the shadow still equals
// the twin, so the write is never sent and A keeps the GPU's value. Safe only when the GPU never writes the memory.
TEST_CASE("writeback: same-value blind spot (a CPU rewrite of a GPU-modified byte to its twin value is invisible)") {
    std::vector<uint8_t> real(64, 0x10), twin(64, 0x10), shadow(64, 0x10);  // all three agree after a write-back
    real[5] = 0x99;                                                          // the GPU writes A's byte
    shadow[5] = 0x10;                                                        // the CPU writes the old value again
    CHECK(diff(shadow, twin, 64).empty());                                   // nothing is sent: A keeps 0x99, not the CPU's 0x10
    shadow[6] = 0x11;                                                        // a real change next to it is still seen
    CHECK(diff(shadow, twin, 64) == Runs{{6, 1}});
}

// vkInvalidateMappedMemoryRanges on a shadow (invariant 20): a three-way merge of shadow, twin and A.
TEST_CASE("writeback: merge_invalidate takes A where the shadow equals the twin") {
    std::vector<uint8_t> real(40, 0x77), twin(40, 0x10), shadow(40, 0x10);
    CHECK(merge_invalidate(shadow.data(), twin.data(), real.data(), 40) == 40);
    CHECK(shadow == real);
    CHECK(twin == real);
}

TEST_CASE("writeback: merge_invalidate keeps CPU writes that were not written back") {
    std::vector<uint8_t> real(64, 0x77), twin(64, 0x10), shadow(64, 0x10);
    for (size_t i = 9; i < 25; ++i) shadow[i] = 0xE1;  // the CPU wrote these, no write-back yet
    shadow[63] = 0x01;
    CHECK(merge_invalidate(shadow.data(), twin.data(), real.data(), 64) == 64 - 17);
    for (size_t i = 0; i < 64; ++i) {
        CAPTURE(i);
        const bool cpu = (i >= 9 && i < 25) || i == 63;
        CHECK(shadow[i] == (cpu ? (i == 63 ? 0x01 : 0xE1) : 0x77));
        CHECK(twin[i] == (cpu ? 0x10 : 0x77));  // left as it was: the next write-back still sends the CPU's bytes
    }
    // and the next write-back sends exactly the CPU's bytes
    CHECK(diff(shadow, twin, 64) == Runs{{9, 16}, {63, 1}});
}

TEST_CASE("writeback: merge_invalidate against the byte-wise reference (randomised)") {
    Rng rng;
    for (int iter = 0; iter < 300; ++iter) {
        const size_t len = 1 + rng.next() % 5000;
        std::vector<uint8_t> real(len), twin(len), shadow;
        for (size_t i = 0; i < len; ++i) {
            real[i] = static_cast<uint8_t>(rng.next());
            twin[i] = static_cast<uint8_t>(rng.next());
        }
        shadow = twin;
        const int writes = static_cast<int>(rng.next() % 40);
        for (int w = 0; w < writes; ++w) {
            const size_t off = rng.next() % len, n = std::min<size_t>(len - off, 1 + rng.next() % 40);
            for (size_t i = 0; i < n; ++i) shadow[off + i] = static_cast<uint8_t>(rng.next());
        }
        std::vector<uint8_t> es = shadow, et = twin;
        size_t taken = 0;
        for (size_t i = 0; i < len; ++i)
            if (shadow[i] == twin[i]) {
                es[i] = et[i] = real[i];
                ++taken;
            }
        CAPTURE(iter);
        CHECK(merge_invalidate(shadow.data(), twin.data(), real.data(), len) == taken);
        CHECK(shadow == es);
        CHECK(twin == et);
    }
}

// Review F2: the U3 merge runs while the application may write the shadow. Where A equals the twin (the GPU changed nothing) it
// must not store into the shadow at all (a store of the old value would overwrite a CPU write made since the compare). Shown with a
// read-only shadow page: a store there faults.
TEST_CASE("writeback: merge_invalidate never stores where A equals the twin (review F2)") {
    const size_t pg = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    auto* shadow = static_cast<uint8_t*>(mmap(nullptr, 2 * pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    REQUIRE(shadow != MAP_FAILED);
    std::vector<uint8_t> twin(2 * pg, 0x10), real(2 * pg, 0x10);
    std::memset(shadow, 0x10, 2 * pg);
    shadow[pg + 5] = 0xE1;                                // a CPU write on page 1, not written back yet
    for (size_t i = pg + 100; i < pg + 140; ++i) real[i] = 0x77;  // the GPU wrote page 1 there
    real[pg + 5] = 0x55;                                  // and under the CPU's byte (the CPU's byte wins)
    REQUIRE(mprotect(shadow, pg, PROT_READ) == 0);       // page 0: shadow == twin == A, must not be stored to
    // offset 3: the unaligned head and tail use the byte path
    CHECK(merge_invalidate(shadow + 3, twin.data() + 3, real.data() + 3, 2 * pg - 3) == 2 * pg - 3 - 1);
    for (size_t i = pg; i < 2 * pg; ++i) {
        CAPTURE(i);
        const uint8_t want = i == pg + 5 ? 0xE1 : (i >= pg + 100 && i < pg + 140) ? 0x77 : 0x10;
        CHECK(shadow[i] == want);
        CHECK(twin[i] == (i == pg + 5 ? 0x10 : want));
    }
    munmap(shadow, 2 * pg);
}

// The merge against a concurrent writer (review F2). Each round simulates a write-back (twin and A take the shadow), then a GPU
// write into A at byte 0 of every 64-byte line, then the merge. The CPU keeps storing a new value at byte 1 of every line and reads
// it back: the merge may change byte 0 only, so any other value read back is a lost CPU write.
TEST_CASE("writeback: merge_invalidate keeps concurrent CPU writes (review F2)") {
    constexpr size_t len = 1 << 16, line = 64;
    std::vector<uint64_t> sh(len / 8, 0);
    std::vector<uint8_t> tw(len), re(len);
    auto* shadow = reinterpret_cast<uint8_t*>(sh.data());
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> lost{0}, stores{0};
    std::thread writer([&] {
        uint8_t v = 1;
        while (!stop.load(std::memory_order_relaxed)) {
            v = static_cast<uint8_t>(v % 250 + 1);
            for (size_t k = 0; k < len; k += line) __atomic_store_n(shadow + k + 1, v, __ATOMIC_RELAXED);
            for (int spin = 0; spin < 4; ++spin)
                for (size_t k = 0; k < len; k += line)
                    if (__atomic_load_n(shadow + k + 1, __ATOMIC_RELAXED) != v) lost.fetch_add(1, std::memory_order_relaxed);
            stores.fetch_add(1, std::memory_order_relaxed);
        }
    });
    for (int r = 0; r < 3000 || stores.load() < 50; ++r) {
        for (size_t i = 0; i < len; ++i) tw[i] = re[i] = __atomic_load_n(shadow + i, __ATOMIC_RELAXED);  // the write-back
        for (size_t k = 0; k < len; k += line) re[k] = static_cast<uint8_t>(r * 7 + 3);                   // the GPU
        merge_invalidate(shadow, tw.data(), re.data(), len);
    }
    stop.store(true);
    writer.join();
    CHECK(lost.load() == 0);
}

// Not part of the normal run: wdb_mirror_tests --no-skip -tc="writeback: bench*"
TEST_CASE("writeback: bench diff_runs throughput (8 MiB changed in 256 MiB)" * doctest::skip()) {
    const size_t total = 256u << 20, changed = 8u << 20;
    std::vector<uint8_t> twin(total, 0), cur(total, 0);
    for (size_t i = 0; i < total; i += 4096) twin[i] = cur[i] = static_cast<uint8_t>(i >> 12);  // touch every page
    Rng rng;
    auto run = [&](const char* name) {
        uint64_t runs = 0, bytes = 0;
        double best = 1e30;
        for (int rep = 0; rep < 5; ++rep) {
            runs = bytes = 0;
            const auto t0 = std::chrono::steady_clock::now();
            diff_runs(cur.data(), twin.data(), total, [&](size_t, size_t n) {
                ++runs;
                bytes += n;
            });
            const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            best = std::min(best, s);
        }
        std::printf("BENCH diff_runs pattern=%s scanned_mib=%zu diff_mib=%.2f runs=%llu best_ms=%.2f scan_gbps=%.2f\n", name, total >> 20,
                    static_cast<double>(bytes) / (1 << 20), static_cast<unsigned long long>(runs), best * 1e3, static_cast<double>(total) / best / 1e9);
    };
    auto reset = [&] { std::memcpy(cur.data(), twin.data(), total); };
    // contiguous: one 8 MiB block
    reset();
    std::memset(cur.data() + (64u << 20), 0xAB, changed);
    run("contiguous_8mib");
    // scattered 256-byte constant-buffer-style writes at random 256-byte-aligned slots
    reset();
    for (size_t k = 0; k < changed / 256; ++k) std::memset(cur.data() + (rng.next() % (total / 256)) * 256, 0xCD, 256);
    run("scattered_256b");
    // scattered 16-byte writes (sparse, many short runs)
    reset();
    for (size_t k = 0; k < changed / 16; ++k) std::memset(cur.data() + (rng.next() % (total / 16)) * 16, 0xEF, 16);
    run("scattered_16b");
    // diff of only the candidate pages (what a uffd / diff backend hands over): the 8 MiB contiguous block's 2048 pages
    reset();
    std::memset(cur.data() + (64u << 20), 0xAB, changed);
    {
        double best = 1e30;
        uint64_t bytes = 0;
        for (int rep = 0; rep < 5; ++rep) {
            bytes = 0;
            const auto t0 = std::chrono::steady_clock::now();
            diff_runs(cur.data() + (64u << 20), twin.data() + (64u << 20), changed, [&](size_t, size_t n) { bytes += n; });
            best = std::min(best, std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
        }
        std::printf("BENCH diff_runs pattern=candidate_pages_only scanned_mib=8 diff_mib=%.2f best_ms=%.3f scan_gbps=%.2f\n",
                    static_cast<double>(bytes) / (1 << 20), best * 1e3, static_cast<double>(changed) / best / 1e9);
    }
}
