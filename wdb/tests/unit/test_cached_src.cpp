// Stage 2b P10 pure logic (src/layer/mirror/cached_src_logic.h): the per-command-buffer list of CPU-written cached source
// ranges copied to B at submit (DECISIONS addendum 2, ruling 27).
#include <doctest/doctest.h>

#include "layer/mirror/cached_src_logic.h"

using namespace wdb::mirror::csrc;

namespace {
int a0, a1;  // two allocations (only their addresses matter)
const void* const A = &a0;
const void* const B = &a1;
}  // namespace

TEST_CASE("cached src: ranges of one allocation merge when they overlap or touch") {
    List l;
    CHECK(l.add(A, 0, 16) == Added::Listed);
    CHECK(l.add(A, 16, 16) == Added::Listed);  // touches: one range
    CHECK(l.n == 1);
    CHECK(l.r[0].off == 0);
    CHECK(l.r[0].len == 32);
    CHECK(l.add(A, 8, 100) == Added::Listed);  // overlaps
    CHECK(l.n == 1);
    CHECK(l.r[0].len == 108);
    CHECK(l.add(A, 200, 4) == Added::Listed);  // a gap: a second range
    CHECK(l.n == 2);
    CHECK(l.add(B, 0, 16) == Added::Listed);   // another allocation never merges
    CHECK(l.n == 3);
    CHECK(l.add(A, 0, 0) == Added::Listed);    // empty: nothing
    CHECK(l.n == 3);
    CHECK(!l.widened);
    CHECK(l.lost == 0);
}

TEST_CASE("cached src: a full list takes the hull of the same allocation, else loses the range") {
    List l;
    for (uint32_t i = 0; i < kCap; ++i) CHECK(l.add(A, uint64_t{i} * 64, 16) == Added::Listed);
    CHECK(l.n == kCap);
    CHECK(l.add(A, uint64_t{kCap} * 64 + 1000, 8) == Added::Hull);
    CHECK(l.widened);
    bool covered = false;
    for (uint32_t i = 0; i < l.n; ++i)
        if (l.r[i].off <= uint64_t{kCap} * 64 + 1000 && range_end(l.r[i]) >= uint64_t{kCap} * 64 + 1008) covered = true;
    CHECK(covered);
    CHECK(l.add(B, 0, 8) == Added::Lost);
    CHECK(l.lost == 1);
    l.clear();
    CHECK(l.n == 0);
    CHECK(!l.widened);
    CHECK(l.lost == 0);
}

TEST_CASE("cached src: a secondary's ranges, overflow and losses go to the primary") {
    List p, s;
    p.add(A, 0, 16);
    s.add(A, 16, 16);
    s.add(B, 0, 4);
    s.widened = true;
    s.lost = 2;
    p.merge(s);
    CHECK(p.n == 2);
    CHECK(p.r[0].len == 32);
    CHECK(p.widened);
    CHECK(p.lost == 2);
}

TEST_CASE("cached src: a source range is clipped to the buffer's bound bytes") {
    uint64_t o = 0, n = 0;
    CHECK(place(4096, 256, 16, 64, &o, &n));
    CHECK(o == 4112);
    CHECK(n == 64);
    CHECK(place(4096, 256, 200, 1000, &o, &n));  // runs past the buffer: clipped
    CHECK(o == 4296);
    CHECK(n == 56);
    CHECK(!place(4096, 256, 256, 4, &o, &n));    // outside
    CHECK(!place(4096, 256, 0, 0, &o, &n));      // empty
    CHECK(place(0, 256, 0, 256, &o, &n));        // the whole bound range
    CHECK(n == 256);
}

TEST_CASE("cached src: a range minus cuts of the same allocation, in offset order") {
    Range out[kPieces];
    const Range cuts[3] = {{A, 10, 10}, {B, 0, 100}, {A, 40, 5}};
    REQUIRE(cut(A, 0, 50, cuts, 3, out) == 3);  // [0,10) [20,40) [45,50); B's cut is another allocation
    CHECK(out[0].off == 0);
    CHECK(out[0].len == 10);
    CHECK(out[1].off == 20);
    CHECK(out[1].len == 20);
    CHECK(out[2].off == 45);
    CHECK(out[2].len == 5);
    const Range all{A, 0, 1000};
    CHECK(cut(A, 100, 50, &all, 1, out) == 0);  // covered: nothing left
    const Range edge{A, 100, 10};
    REQUIRE(cut(A, 90, 30, &edge, 1, out) == 2);
    CHECK(out[0].off == 90);
    CHECK(out[0].len == 10);
    CHECK(out[1].off == 110);
    CHECK(out[1].len == 10);
}

TEST_CASE("cached src: a read after a GPU write of the same command buffer leaves the written bytes out") {
    List l;
    CHECK(l.add_read(A, 0, 64) == Added::Listed);  // read first: the CPU's bytes, whatever is written later
    l.add_write(A, 32, 64);                        // e.g. vkCmdCopyImageToBuffer into the same staging
    CHECK(l.add_read(A, 0, 128) == Added::Listed); // [32, 96) is the GPU's now
    REQUIRE(l.n == 2);
    CHECK(l.r[0].off == 0);
    CHECK(l.r[0].len == 64);  // the first read keeps its bytes
    CHECK(l.r[1].off == 96);
    CHECK(l.r[1].len == 32);
    CHECK(l.nw == 1);
    l.add_read(B, 32, 64);  // another allocation is not cut
    CHECK(l.n == 3);
    // a secondary: its reads are cut by the primary's earlier writes, its writes follow
    List p, s;
    p.add_write(A, 0, 16);
    s.add_read(A, 0, 32);
    s.add_write(B, 0, 8);
    p.merge(s);
    REQUIRE(p.n == 1);
    CHECK(p.r[0].off == 16);
    CHECK(p.r[0].len == 16);
    CHECK(p.nw == 2);
    // writes past the cap: the hull of the same allocation, else lost
    List w;
    for (uint32_t i = 0; i < kCapW; ++i) w.add_write(A, uint64_t{i} * 100, 10);
    w.add_write(A, 5000, 10);
    CHECK(!w.w_lost);
    w.add_write(B, 0, 10);
    CHECK(w.w_lost);
    w.clear();
    CHECK(w.nw == 0);
    CHECK(!w.w_lost);
}

TEST_CASE("cached src: in-flight GPU-write marks keep their bytes out until a host wait proves them done") {
    Marks m;
    m.add(100, 50, 1, 0);
    m.add(300, 10, 2, 0);
    CHECK(m.newest() == 2);
    Range out[kPieces];
    REQUIRE(m.pieces(A, 0, 400, 0, out) == 3);  // [0,100) [150,300) [310,400)
    CHECK(out[1].off == 150);
    CHECK(out[1].len == 150);
    REQUIRE(m.pieces(A, 0, 400, 1, out) == 2);  // mark 1 is done: only [300,310) is out
    CHECK(out[0].len == 300);
    REQUIRE(m.pieces(A, 0, 400, 2, out) == 1);  // all done
    CHECK(out[0].len == 400);
    m.add(120, 10, 3, 2);  // dead marks go when a new one comes
    CHECK(m.n == 1);
    // overflow: the whole allocation until its sequence is done
    for (uint64_t i = 0; i < kMarks + 1; ++i) m.add(1000 + i * 100, 10, 4, 2);
    CHECK(m.all_seq == 4);
    CHECK(m.pieces(A, 0, 50, 3, out) == 0);
    CHECK(m.pieces(A, 0, 50, 4, out) == 1);
}
