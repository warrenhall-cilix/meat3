// Dependency recon pure logic (src/layer/mirror/dep_logic.h): unit model, buckets, positions, segments, image units,
// histograms, classes, access-mask decoding and knobs.
#include <doctest/doctest.h>
#include <vulkan/vulkan_core.h>

#include <initializer_list>
#include <numeric>

#include "layer/mirror/dep_logic.h"

using namespace wdb::mirror::dep;

// The access bit values dep_logic.h hard-codes are Vulkan's (v1 and v2 share the low bits).
static_assert(acc::kIndirectCommandRead == VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT);
static_assert(acc::kIndexRead == VK_ACCESS_2_INDEX_READ_BIT && acc::kIndexRead == VK_ACCESS_INDEX_READ_BIT);
static_assert(acc::kVertexAttributeRead == VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT);
static_assert(acc::kUniformRead == VK_ACCESS_2_UNIFORM_READ_BIT);
static_assert(acc::kInputAttachmentRead == VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT);
static_assert(acc::kShaderRead == VK_ACCESS_2_SHADER_READ_BIT && acc::kShaderRead == VK_ACCESS_SHADER_READ_BIT);
static_assert(acc::kShaderWrite == VK_ACCESS_2_SHADER_WRITE_BIT && acc::kShaderWrite == VK_ACCESS_SHADER_WRITE_BIT);
static_assert(acc::kColorAttachmentRead == VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT);
static_assert(acc::kDepthStencilAttachmentRead == VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT);
static_assert(acc::kTransferRead == VK_ACCESS_2_TRANSFER_READ_BIT);
static_assert(acc::kMemoryRead == VK_ACCESS_2_MEMORY_READ_BIT && acc::kMemoryWrite == VK_ACCESS_2_MEMORY_WRITE_BIT);
static_assert(acc::kMemoryWrite == VK_ACCESS_MEMORY_WRITE_BIT);
static_assert(acc::kConditionalRenderingRead == VK_ACCESS_2_CONDITIONAL_RENDERING_READ_BIT_EXT);
static_assert(acc::kAccelerationStructureRead == VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR);
static_assert(acc::kTransformFeedbackCounterRead == VK_ACCESS_2_TRANSFORM_FEEDBACK_COUNTER_READ_BIT_EXT);
static_assert(acc::kShaderSampledRead == VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
static_assert(acc::kShaderStorageRead == VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
static_assert(acc::kShaderStorageWrite == VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
static_assert(acc::kShaderBindingTableRead == VK_ACCESS_2_SHADER_BINDING_TABLE_READ_BIT_KHR);

TEST_CASE("dep: barrier masks decode to the src side, the discard and the dst side") {
    CHECK(barrier_bits(0, 0, false) == 0);
    CHECK(barrier_bits(VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, false) == (kBarSrcShaderWrite | kBarDstRead));
    CHECK(barrier_bits(VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, 0, false) == kBarSrcShaderWrite);
    CHECK(barrier_bits(VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT, false) == (kBarSrcMemWrite | kBarDstRead));
    CHECK(barrier_bits(VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT, 0, false) == kBarSrcShaderWrite);  // shader wins
    CHECK(barrier_bits(VK_ACCESS_TRANSFER_READ_BIT, 0, true) == (kBarSrcRead | kBarOldUndefined));
    CHECK(barrier_bits(VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT, 0, false) == (kBarSrcRead | kBarSrcShaderWrite));
    // Attachment, transfer, vertex / index / indirect reads are recorded exactly by their commands: no declared dst read.
    CHECK(barrier_bits(0, VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, false) == 0);
    CHECK(barrier_bits(0, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT, false) == 0);
    CHECK(barrier_bits(0, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_INDEX_READ_BIT | VK_ACCESS_INDIRECT_COMMAND_READ_BIT, false) == 0);
    CHECK(barrier_bits(0, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, false) == kBarDstRead);
    CHECK(barrier_bits(0, VK_ACCESS_UNIFORM_READ_BIT, false) == kBarDstRead);
    // Writes that commands record exactly are not shader writes.
    CHECK(barrier_bits(VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, 0, false) == 0);
    // Host reads are not GPU reads.
    CHECK(barrier_bits(VK_ACCESS_HOST_READ_BIT, VK_ACCESS_HOST_READ_BIT, false) == 0);
}

namespace {
UnitState written_by_render(uint32_t frame, uint32_t ord = 10, uint8_t q = 3) {
    UnitState u;
    apply_access(u, frame, Acc::Write, true, true, ord);
    u.rw_q = q;  // as the close of `frame` would set it
    return u;
}
}  // namespace

TEST_CASE("dep: the first event of a frame, by kind") {
    struct Row {
        Acc a;
        bool full;
        First want;
    } rows[] = {{Acc::Read, false, First::Read},     {Acc::ReadDecl, false, First::Read}, {Acc::ReadWin, false, First::ReadWin},
                {Acc::Write, true, First::Over},     {Acc::Write, false, First::Rmw},     {Acc::Discard, true, First::Over},
                {Acc::UavWrite, false, First::Uav}};
    for (const Row& r : rows) {
        for (bool render : {false, true}) {
            UnitState u = written_by_render(4);
            apply_barrier(u, 5, 0, 0);  // the window opens in frame 5: src-side accesses belong to it
            const uint8_t res = apply_access(u, 5, r.a, r.full, render, 7);
            CHECK(res == kResFirst);
            CHECK(u.t_kind == r.want);
            CHECK(u.t_frame == 5);
            CHECK(u.t_ord == 7);
            CHECK(u.t_age == 1);
            CHECK(u.t_rwq == 3);
        }
    }
    // A second event of the frame changes the state, never the first event.
    UnitState u = written_by_render(4);
    apply_access(u, 5, Acc::Discard, true, false, 1);
    apply_access(u, 5, Acc::Read, false, false, 2);
    CHECK(u.t_kind == First::Over);
    CHECK(u.t_ord == 1);
    // Touch never becomes the first event.
    UnitState t = written_by_render(4);
    CHECK(apply_access(t, 5, Acc::Touch, false, false, 3) == 0);
    CHECK(t.t_frame == 4);
    // Age saturates; never-written units have age 0.
    UnitState old = written_by_render(1);
    apply_access(old, 70000, Acc::Read, false, false, 0);
    CHECK(old.t_age == 0xffff);
    UnitState fresh;
    apply_access(fresh, 9, Acc::Read, false, false, 0);
    CHECK(fresh.t_age == 0);
}

TEST_CASE("dep: write origin") {
    UnitState u = written_by_render(4);
    // Replicated partial: the rest is still render data.
    apply_access(u, 5, Acc::Write, false, false, 1);
    CHECK(u.rw_frame == 4);
    // Replicated full: current on both devices again.
    apply_access(u, 5, Acc::Write, true, false, 2);
    CHECK(u.rw_frame == 0);
    // Render (or derived from render): a write of this frame at its position.
    apply_access(u, 5, Acc::Write, false, true, 9);
    CHECK(u.rw_frame == 5);
    CHECK(u.rw_ord == 9);
    // Discard: nothing left.
    apply_access(u, 5, Acc::Discard, true, false, 10);
    CHECK(u.rw_frame == 0);
    // Reads change nothing.
    UnitState r = written_by_render(4);
    apply_access(r, 5, Acc::Read, false, false, 1);
    CHECK(r.rw_frame == 4);
}

TEST_CASE("dep: a src-side access belongs to the window it happened in (critique item 1)") {
    // Frame 4: rendered and sampled; the closing barrier (RT -> SRV) opens a window in frame 4.
    UnitState x;
    apply_access(x, 4, Acc::Discard, true, false, 0);
    apply_access(x, 4, Acc::Write, true, true, 1);
    apply_barrier(x, 4, barrier_bits(VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, false), 2);
    CHECK(x.sync_frame == 4);
    x.rw_q = 0;
    // Frame 5 opens with SRV -> RT (src SHADER_READ, dst COLOR_ATTACHMENT_READ|WRITE), then loadOp CLEAR.
    const uint8_t r = apply_barrier(x, 5, barrier_bits(VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, false), 0);
    CHECK(r == kResWinPrev);
    CHECK(x.t_frame != 5);  // not the first event
    apply_access(x, 5, Acc::Discard, true, false, 1);
    CHECK(x.t_kind == First::Over);
    CHECK(bucket_of(x, 5) == Bucket::Over);

    // A read in a window opened in this frame is the first event.
    UnitState y = written_by_render(4);
    apply_barrier(y, 5, 0, 0);  // execution-only barrier: opens a window, no event
    CHECK(y.t_frame != 5);
    CHECK(apply_barrier(y, 5, barrier_bits(VK_ACCESS_SHADER_READ_BIT, 0, false), 3) == kResFirst);
    CHECK(y.t_kind == First::ReadWin);
    CHECK(bucket_of(y, 5) == Bucket::Read);

    // A read before a discard in the same (current) window is a read of the old contents.
    UnitState z = written_by_render(4);
    apply_barrier(z, 5, 0, 0);
    apply_barrier(z, 5, barrier_bits(VK_ACCESS_SHADER_READ_BIT, 0, true), 2);
    CHECK(z.t_kind == First::ReadWin);
    CHECK(z.rw_frame == 0);
}

TEST_CASE("dep: a shader write declared in the next frame is a write of the frame its window opened in") {
    // Frame 4: GENERAL -> GENERAL (UAV) barrier opens the window; a dispatch writes (invisible).
    UnitState u;
    apply_barrier(u, 4, barrier_bits(0, VK_ACCESS_SHADER_WRITE_BIT, false), 5);
    // Frame 5 opens with UAV -> SRV: src SHADER_WRITE, dst SHADER_READ.
    const uint8_t r = apply_barrier(u, 5, barrier_bits(VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, false), 0);
    CHECK((r & kResWinPrev) != 0);
    CHECK((r & kResFirst) != 0);  // the dst-side read is frame 5's first event
    CHECK(u.rw_frame == 4);       // the write is frame 4's, at its end
    CHECK(u.rw_ord == kOrdLate);
    CHECK(u.rw_q == 3);
    CHECK(u.t_kind == First::Read);
    CHECK(u.t_age == 1);
    CHECK(bucket_of(u, 5) == Bucket::Read);  // not 'uav', and no fake frame-5 write
    CHECK(u.rw_frame != 5);

    // An exact write after the window opened is the content: the earlier window's shader write is not attributed.
    UnitState w;
    apply_barrier(w, 3, 0, 0);
    apply_access(w, 3, Acc::Write, true, false, 1);  // replicated upload in frame 3
    apply_barrier(w, 4, barrier_bits(VK_ACCESS_SHADER_WRITE_BIT, 0, false), 0);
    CHECK(w.rw_frame == 0);
}

TEST_CASE("dep: a MEMORY_WRITE src after a replicated transfer declares that transfer") {
    // Upload in frame 5, then the lazy MEMORY_WRITE -> MEMORY_READ barrier.
    UnitState u = written_by_render(3);
    apply_access(u, 5, Acc::Write, true, false, 1);
    CHECK(u.rw_frame == 0);
    const uint8_t r = apply_barrier(u, 5, barrier_bits(VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT, false), 2);
    CHECK((r & kResMemRepl) != 0);
    CHECK(u.rw_frame == 0);  // still replicated data
    // The same barrier after a render write (or with no exact write in the window) is a shader write.
    UnitState v;
    apply_barrier(v, 5, 0, 0);
    apply_barrier(v, 5, barrier_bits(VK_ACCESS_MEMORY_WRITE_BIT, 0, false), 4);
    CHECK(v.rw_frame == 5);
    CHECK(v.t_kind == First::Uav);
    // The window closes at every barrier: the next MEMORY_WRITE src no longer sees the transfer.
    apply_access(u, 6, Acc::Read, false, false, 0);
    apply_barrier(u, 6, barrier_bits(VK_ACCESS_MEMORY_WRITE_BIT, 0, false), 1);
    CHECK(u.rw_frame == 6);
}

TEST_CASE("dep: bucket_of is total, including stale first-event state (critique item 9)") {
    auto at = [](First k, uint16_t age, uint32_t t_frame, uint32_t rw_frame) {
        UnitState u;
        u.t_kind = k, u.t_age = age, u.t_frame = t_frame, u.rw_frame = rw_frame;
        return u;
    };
    const uint32_t cur = 10;
    CHECK(bucket_of(at(First::Read, 1, cur, 9), cur) == Bucket::Read);
    CHECK(bucket_of(at(First::ReadWin, 1, cur, 9), cur) == Bucket::Read);
    CHECK(bucket_of(at(First::Rmw, 1, cur, cur), cur) == Bucket::Rmw);
    CHECK(bucket_of(at(First::Uav, 1, cur, cur), cur) == Bucket::Uav);
    CHECK(bucket_of(at(First::Over, 1, cur, 0), cur) == Bucket::Over);
    CHECK(bucket_of(at(First::Read, 3, cur, 7), cur) == Bucket::OldOdd);
    CHECK(bucket_of(at(First::ReadWin, 4, cur, 6), cur) == Bucket::OldEven);
    CHECK(bucket_of(at(First::Rmw, 2, cur, cur), cur) == Bucket::OldEven);
    CHECK(bucket_of(at(First::Uav, 2, cur, cur), cur) == Bucket::None);
    CHECK(bucket_of(at(First::Over, 5, cur, cur), cur) == Bucket::None);
    CHECK(bucket_of(at(First::Read, 0, cur, 0), cur) == Bucket::None);  // never render data
    // Stale state from an earlier frame: the age rows do not apply.
    CHECK(bucket_of(at(First::Over, 1, cur - 1, cur - 1), cur) == Bucket::Unk);   // written in n-1, nothing seen in n
    CHECK(bucket_of(at(First::Read, 1, cur - 1, cur - 2), cur) == Bucket::None);  // stale read, older write
    CHECK(bucket_of(at(First::Uav, 1, cur - 3, cur - 1), cur) == Bucket::Unk);
    CHECK(bucket_of(at(First::Read, 1, cur - 2, 0), cur) == Bucket::None);
    CHECK(bucket_of(UnitState{}, 1) == Bucket::None);
    CHECK((observed(Bucket::Read) && observed(Bucket::Rmw) && !observed(Bucket::Uav)));
    CHECK((possible(Bucket::Uav) && possible(Bucket::Unk) && !possible(Bucket::Over)));
}

TEST_CASE("dep: quarters are command ordinals") {
    CHECK(quarter(0, 0) == 0);
    CHECK(quarter(5, 0) == 3);
    CHECK(quarter(0, 1) == 0);
    CHECK(quarter(1, 1) == 3);
    CHECK(quarter(0, 4) == 0);
    CHECK(quarter(1, 4) == 1);
    CHECK(quarter(3, 4) == 3);
    CHECK(quarter(1, 7) == 0);
    CHECK(quarter(2, 7) == 1);
    CHECK(quarter(4, 7) == 2);
    CHECK(quarter(6, 7) == 3);
    CHECK(quarter(kOrdLate, 7) == 3);
    UnitState u;
    u.t_kind = First::ReadWin, u.t_ord = 0;
    CHECK(read_bin(u, 10) == kQUnknown);
    u.t_kind = First::Read, u.t_ord = 9;
    CHECK(read_bin(u, 10) == 3);
}

TEST_CASE("dep: image ranges") {
    const uint64_t p = pack_range(2, 3, 5, 7, 1);
    CHECK(unpack_range(p) == Range{2, 3, 5, 7, 1});
    const Range all = unpack_range(pack_range(0, 0xffffffffu, 0, 0xffffffffu, 0xf));  // VK_REMAINING_*
    CHECK(all.mips == kRemainingMips);
    CHECK(all.layers == kRemainingLayers);
    const Range r = resolve_range(all, 10, 6);
    CHECK(r == Range{0, 10, 0, 6, 0xf});
    CHECK(resolve_range(unpack_range(pack_range(3, kRemainingMips, 2, kRemainingLayers, 1)), 10, 6) == Range{3, 7, 2, 4, 1});
    CHECK(resolve_range(Range{8, 5, 5, 5, 1}, 10, 6) == Range{8, 2, 5, 1, 1});  // clamped
    CHECK(resolve_range(Range{12, 1, 0, 1, 1}, 10, 6).mips == 0);
    // A view of mips 2.. layers 1..3, seen whole.
    const Range v{2, kRemainingMips, 1, 3, 1};
    CHECK(compose_range(v, Range{}) == Range{2, kRemainingMips, 1, 3, 1});
    CHECK(compose_range(v, Range{1, 1, 1, kRemainingLayers, 0}) == Range{3, 1, 2, 2, 1});
}

TEST_CASE("dep: image units and their bytes") {
    ImageLayout a = image_layout(1, 1);
    CHECK(a.units() == 1);
    ImageLayout b = image_layout(8, 8);  // 64: per subresource
    CHECK(!b.per_mip);
    CHECK(b.units() == 64);
    CHECK(b.unit(2, 3) == 19);
    ImageLayout c = image_layout(13, 6);  // 78 > 64: per mip
    CHECK(c.per_mip);
    CHECK(c.units() == 13);
    CHECK(c.unit(4, 5) == 4);
    CHECK(image_layout(0, 0).units() == 1);

    // Single subresource: exact.
    auto one = unit_bytes(16384, 64, 64, 1, a);
    CHECK(one == std::vector<uint64_t>{16384});
    // Mip chain: apportioned by texels, summing to the requirement size.
    const ImageLayout m = image_layout(4, 2);
    auto mb = unit_bytes(100003, 64, 32, 1, m);
    CHECK(mb.size() == 8);
    CHECK(std::accumulate(mb.begin(), mb.end(), uint64_t{0}) == 100003);
    CHECK(mb[0] >= mb[1]);
    CHECK(mb[0] - mb[1] <= 1);  // layers of one mip are within a byte of each other
    CHECK(mb[0] > 3 * mb[2]);  // mip 1 has a quarter of mip 0's texels
    auto pm = unit_bytes(1u << 30, 1024, 1024, 1, c);
    CHECK(std::accumulate(pm.begin(), pm.end(), uint64_t{0}) == (1u << 30));
    CHECK(pm[12] >= 1);
}

TEST_CASE("dep: full-cover predicates") {
    CHECK(area_full(pack_area(0, 0, 64, 64), 64, 64, 0));
    CHECK(!area_full(pack_area(0, 0, 63, 64), 64, 64, 0));
    CHECK(!area_full(pack_area(1, 0, 64, 64), 64, 64, 0));
    CHECK(area_full(pack_area(0, 0, 32, 32), 64, 64, 1));
    CHECK(area_full(pack_area(0, 0, 100000, 100000), 70000, 70000, 0));  // saturated
    CHECK(region_full(0, 0, 0, 64, 64, 1, 64, 64, 1, 0));
    CHECK(!region_full(0, 0, 0, 32, 32, 1, 64, 64, 1, 0));
    CHECK(region_full(0, 0, 0, 32, 32, 1, 64, 64, 1, 1));
    CHECK(!region_full(0, 0, 1, 64, 64, 1, 64, 64, 4, 0));
}

TEST_CASE("dep: buffer segments split, fill gaps, merge and coarsen") {
    SegList s;
    int calls = 0;
    s.touch(100, 50, [&](Seg& g) { g.s.rw_frame = 1, ++calls; });
    CHECK(calls == 1);
    REQUIRE(s.segs().size() == 1);
    // Overlapping the end and a gap after it: split at 120, a fresh piece for [150, 200).
    calls = 0;
    s.touch(120, 80, [&](Seg& g) { ++calls, g.s.t_frame = 2; });
    CHECK(calls == 2);
    REQUIRE(s.segs().size() == 3);
    CHECK(s.segs()[0].off == 100);
    CHECK(s.segs()[0].len == 20);
    CHECK(s.segs()[1].off == 120);
    CHECK(s.segs()[1].len == 30);
    CHECK(s.segs()[1].s.rw_frame == 1);  // the split piece kept its state
    CHECK(s.segs()[2].off == 150);
    CHECK(s.segs()[2].len == 50);
    CHECK(s.segs()[2].s.rw_frame == 0);  // the gap piece is fresh
    // Inside one segment: three pieces.
    s.touch(105, 5, [&](Seg& g) { g.s.t_ord = 9; });
    CHECK(s.segs().size() == 5);
    // A gap in front and between.
    s.touch(0, 10, [](Seg&) {});
    CHECK(s.segs().front().off == 0);
    CHECK(s.segs().size() == 6);
    // Open-ended: only the containing segment.
    int hit = 0;
    uint64_t hit_off = 0;
    CHECK(s.touch_containing(130, [&](Seg& g) { ++hit, hit_off = g.off; }));
    CHECK(hit_off == 120);
    CHECK(!s.touch_containing(50, [&](Seg&) { ++hit; }));
    CHECK(hit == 1);
    // Close: first-event fields of closed frames are cleared, equal neighbours merge.
    s.close(2);
    // [0,10) fresh; [100,105) rw=1; [105,110) rw=1 (t_ord cleared); [110,120) rw=1; [120,150) rw=1; [150,200) fresh.
    REQUIRE(s.segs().size() == 3);
    CHECK(s.segs()[1].off == 100);
    CHECK(s.segs()[1].len == 50);
    CHECK(s.segs()[2].off == 150);
    // Not adjacent: no merge.
    SegList g;
    g.touch(0, 10, [](Seg&) {});
    g.touch(20, 10, [](Seg&) {});
    g.close(1);
    CHECK(g.segs().size() == 2);
    // An event range that ends at UINT64_MAX does not wrap.
    SegList big;
    big.touch(UINT64_MAX - 10, 100, [](Seg&) {});
    CHECK(big.segs().size() == 1);
    CHECK(big.segs()[0].len == 10);
}

TEST_CASE("dep: coarsening keeps the most dependent state of the smallest pair") {
    SegList s;
    for (uint64_t i = 0; i < SegList::kMaxSegs + 3; ++i) {
        s.touch(i * 100, i == 5 ? 1 : 50, [&](Seg& g) {
            g.s.rw_frame = static_cast<uint32_t>(i + 1);  // distinct states: nothing merges by equality
            g.s.t_frame = 99;
            g.s.t_kind = i == 6 ? First::Read : First::Over;
        });
    }
    s.close(1);  // t_frame 99 > 1: kept
    CHECK(s.segs().size() == SegList::kMaxSegs);
    CHECK(s.coarsened() == 3);
    // The smallest combined pair was segment 5 (1 byte) with a neighbour: 4 or 6. [500,501)+[600,650) spans 150, [400,450)+[500,501)
    // spans 101: 4 and 5 merge first.
    const Seg* m45 = nullptr;
    for (const Seg& g : s.segs())
        if (g.off == 400) m45 = &g;
    REQUIRE(m45);
    CHECK(m45->len == 101);
    CHECK(m45->s.rw_frame == 6);
    // The most dependent first event wins.
    UnitState a, b;
    a.t_kind = First::Over, a.rw_frame = 3, b.t_kind = First::Rmw, b.rw_frame = 2, b.rw_q = 2;
    const UnitState m = SegList::merge_states(a, b);
    CHECK(m.t_kind == First::Rmw);
    CHECK(m.rw_frame == 3);
    CHECK(m.rw_q == 2);
}

TEST_CASE("dep: Log2Hist percentiles") {
    Log2Hist h;
    CHECK(h.pct(50) == 0);
    for (uint64_t v = 1; v <= 100; ++v) h.add(v);
    CHECK(h.count() == 100);
    CHECK(h.max() == 100);
    // 4 sub-buckets per power of two: p50 of 1..100 is 50, in bucket [48, 55].
    CHECK(h.pct(50) == 55);
    CHECK(h.pct(100) == 100);  // never above the true maximum
    CHECK(h.pct(1) == 1);
    for (uint64_t v : std::initializer_list<uint64_t>{0, 1, 2, 3}) CHECK(Log2Hist::upper(Log2Hist::index(v)) == v);
    for (uint64_t v : std::initializer_list<uint64_t>{4, 5, 7, 8, 1000, 123456789, UINT64_MAX}) {
        const size_t i = Log2Hist::index(v);
        CHECK(i < Log2Hist::kBuckets);
        CHECK(Log2Hist::upper(i) >= v);
        CHECK(Log2Hist::upper(i) - v <= v / 4 + 1);  // within a quarter of a power of two
    }
    Log2Hist z;
    z.add(0);
    z.add(0);
    CHECK(z.pct(95) == 0);
}

TEST_CASE("dep: resource classes") {
    ResCounts c;
    CHECK(res_class(c) == ResClass::XferOnly);
    c.frames_w = 100, c.e_read = 99;
    CHECK(res_class(c) == ResClass::Persistent);  // TAA history, accumulation
    c = ResCounts{};
    c.frames_w = 1, c.e_read = 1, c.old_odd = 14, c.old_even = 14;
    CHECK(res_class(c) == ResClass::Cache);  // rendered once, read for many frames
    c = ResCounts{};
    c.frames_w = 25, c.e_read = 25, c.old_odd = 25, c.old_even = 50;
    CHECK(res_class(c) == ResClass::Cache);  // refreshed every 4th frame, read every frame
    c = ResCounts{};
    c.frames_w = 100, c.e_read = 50, c.old_odd = 0, c.old_even = 50;
    CHECK(res_class(c) == ResClass::Cache);  // ping-pong read two frames later as often as one frame later
    c = ResCounts{};
    c.frames_w = 100, c.e_read = 4;
    CHECK(res_class(c) == ResClass::Transient);  // k = 5
    c.e_read = 5;
    CHECK(res_class(c) == ResClass::Persistent);
    c = ResCounts{};
    c.frames_w = 100, c.e_uav = 90;
    CHECK(res_class(c) == ResClass::Uav);
    c = ResCounts{};
    c.frames_w = 50, c.e_unk = 49;
    CHECK(res_class(c) == ResClass::Unknown);
    c = ResCounts{};
    c.frames_w = 100, c.e_over = 99;
    CHECK(res_class(c) == ResClass::Transient);
    c.old_odd = 1;
    CHECK(res_class(c) == ResClass::Transient);  // one old read is not a cache
    CHECK(std::string(to_string(ResClass::Cache)) == "cache");
    CHECK(std::string(to_string(ResClass::Unknown)) == "unknown");
}

TEST_CASE("dep: command buffer classes") {
    CHECK(cb_class(false, 0, 0, 0) == CbClass::Empty);
    CHECK(cb_class(false, 0, 0, 3) == CbClass::Xfer);  // barriers only
    CHECK(cb_class(false, 2, 2, 4) == CbClass::Xfer);
    CHECK(cb_class(true, 0, 9, 9) == CbClass::Render);
    CHECK(cb_class(true, 1, 9, 9) == CbClass::Mixed);
}

TEST_CASE("dep: the replicating commands are exactly P3's transfer-class commands") {
    // P3-xfer-variant.md 2.3 `afr xfer` lines, minus vkCmdPipelineBarrier*, vkCmdResetQueryPool and vkCmdExecuteCommands
    // (they write no resource).
    const char* p3[] = {"vkCmdCopyBuffer", "vkCmdCopyBuffer2", "vkCmdCopyBuffer2KHR", "vkCmdCopyImage", "vkCmdCopyImage2",
                        "vkCmdCopyImage2KHR", "vkCmdCopyBufferToImage", "vkCmdCopyBufferToImage2", "vkCmdCopyBufferToImage2KHR",
                        "vkCmdCopyImageToBuffer", "vkCmdCopyImageToBuffer2", "vkCmdCopyImageToBuffer2KHR", "vkCmdBlitImage",
                        "vkCmdBlitImage2", "vkCmdBlitImage2KHR", "vkCmdResolveImage", "vkCmdResolveImage2", "vkCmdResolveImage2KHR",
                        "vkCmdClearColorImage", "vkCmdClearDepthStencilImage", "vkCmdFillBuffer", "vkCmdUpdateBuffer"};
    CHECK(std::size(kReplicatingCmds) == std::size(p3));
    for (const char* c : p3) CHECK(cmd_replicates(c));
    // Render origin (critique item 3, ARCH D4 / D5): query results, markers, attachment clears, xfb.
    for (const char* c : {"vkCmdCopyQueryPoolResults", "vkCmdWriteBufferMarkerAMD", "vkCmdWriteBufferMarker2AMD", "vkCmdClearAttachments",
                          "vkCmdEndTransformFeedbackEXT", "vkCmdPipelineBarrier", "vkCmdResetQueryPool"})
        CHECK(!cmd_replicates(c));
}

TEST_CASE("dep: knobs") {
    std::vector<std::string> w;
    Options d = parse_options(nullptr, nullptr, nullptr, nullptr, &w);
    CHECK(d.level == 0);
    CHECK(!d.on());
    CHECK(d.top == 24);
    CHECK(d.period_s == 60);
    CHECK(d.buffers);
    CHECK(w.empty());
    Options o = parse_options("2", "256", "0", "0", &w);
    CHECK(o.level == 2);
    CHECK(o.on());
    CHECK(o.top == 256);
    CHECK(o.period_s == 0);
    CHECK(!o.buffers);
    CHECK(w.empty());
    Options bad = parse_options("yes", "0", "-1", "2", &w);
    CHECK(bad.level == 0);
    CHECK(bad.top == 24);
    CHECK(bad.period_s == 60);
    CHECK(bad.buffers);
    REQUIRE(w.size() == 4);
    CHECK(w[0] == "dep: WDB_AFR_REPORT='yes' is not 0|1|2; using 0");
    CHECK(w[1] == "dep: WDB_AFR_REPORT_TOP='0' is not 1..256; using 24");
    CHECK(w[2] == "dep: WDB_AFR_REPORT_PERIOD_S='-1' is not 0..86400; using 60");
    CHECK(w[3] == "dep: WDB_AFR_REPORT_BUFFERS='2' is not 0|1; using 1");
    w.clear();
    parse_options("3", "257", "", "1", &w);
    CHECK(w.size() == 3);
    parse_options("1", nullptr, nullptr, nullptr, nullptr);  // no warning sink
}
