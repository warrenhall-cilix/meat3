// Dependency recon tracker core and report lines (src/layer/mirror/dep_track.h, dep_report.h), driven by synthetic event streams
// shaped like the records the layer's hooks make (dep_record.cpp; docs/stage2b/P5-recon.wave1.md, docs/AFR.md section 14).
#include <doctest/doctest.h>
#include <vulkan/vulkan_core.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "layer/mirror/afr_logic.h"
#include "layer/mirror/dep_report.h"
#include "layer/mirror/dep_track.h"

using namespace wdb::mirror::dep;
namespace afr = wdb::mirror::afr;

namespace {

std::atomic<uint64_t> g_now{1'000'000'000};
uint64_t fake_now() { return g_now.load(); }

constexpr uint64_t kAll = 0;  // set below: the packed "every mip, every layer" range
uint64_t all_range() { return pack_range(0, kRemainingMips, 0, kRemainingLayers, 1); }

// Distinct object keys (the layer passes Wrapped*).
struct Keys {
    char k[256];
    const void* operator[](int i) const { return &k[i]; }
};
Keys g_keys;

// Builds one recording's events the way the record-side hooks will (positions = the work counter before the command).
struct Rec {
    DepLog& L;
    explicit Rec(DepLog& l, bool secondary = false) : L(l) { L.begin(secondary, false); }

    void push(const void* res, uint64_t a, uint64_t b, Ev k, uint8_t flags, uint16_t aux = 0) { L.push(DepEv{res, a, b, L.work, k, flags, aux}); }
    void copy_img(const void* src, const void* dst, bool full = true, uint64_t dst_range = 0) {
        push(src, all_range(), 0, Ev::Read, kEvXferSrc);
        push(dst, dst_range ? dst_range : all_range(), 0, Ev::Write, static_cast<uint8_t>((full ? kEvFull : 0) | kEvDerived));
        ++L.work, ++L.xfer_cmds;
    }
    void copy_buf(const void* src, uint64_t soff, const void* dst, uint64_t doff, uint64_t size) {
        push(src, soff, size, Ev::Read, kEvBuffer | kEvXferSrc);
        push(dst, doff, size, Ev::Write, kEvBuffer | kEvFull | kEvDerived);
        ++L.work, ++L.xfer_cmds;
    }
    void copy_buf_to_img(const void* src, uint64_t soff, uint64_t size, const void* dst) {
        push(src, soff, size, Ev::Read, kEvBuffer | kEvXferSrc);
        push(dst, all_range(), 0, Ev::Write, kEvFull | kEvDerived);
        ++L.work, ++L.xfer_cmds;
    }
    void copy_img_to_buf(const void* src, const void* dst, uint64_t off, uint64_t size) {
        push(src, all_range(), 0, Ev::Read, kEvXferSrc);
        push(dst, off, size, Ev::Write, kEvBuffer | kEvFull | kEvDerived);
        ++L.work, ++L.xfer_cmds;
    }
    void update_buf(const void* dst, uint64_t off, uint64_t size) {
        push(dst, off, size, Ev::Write, kEvBuffer | kEvFull);
        ++L.work, ++L.xfer_cmds;
    }
    void barrier_img(const void* img, uint64_t src, uint64_t dst, bool old_undefined, uint64_t range = 0) {
        push(img, range ? range : all_range(), 0, Ev::Barrier, 0, barrier_bits(src, dst, old_undefined));
    }
    void barrier_buf(const void* buf, uint64_t off, uint64_t size, uint64_t src, uint64_t dst) {
        push(buf, off, size, Ev::Barrier, kEvBuffer, barrier_bits(src, dst, false));
    }
    enum Load { LOAD, CLEAR, DONT_CARE };
    void begin_render(const void* view, Load load, uint32_t w = 64, uint32_t h = 64) {
        area = pack_area(0, 0, w, h);
        if (load == LOAD) push(view, area, 0, Ev::Read, kEvView);
        else push(view, area, 0, Ev::Discard, kEvView);
        ++L.work;
        L.has_render = true;
    }
    void draw(uint32_t n = 1) { L.work += n, L.draws += n; }
    void end_render(const void* view, bool store = true) {
        if (store) push(view, area, 0, Ev::Write, kEvView | kEvRender);
        else push(view, area, 0, Ev::Discard, kEvView);
    }
    void dispatch() { ++L.work, ++L.dispatches, L.has_render = true; }
    uint64_t area = 0;
};

constexpr uint64_t R = 16384;  // a 64x64 RGBA8 image's requirement size in these tests

struct Fixture {
    std::unique_ptr<Tracker> t;
    explicit Fixture(Options o = Options{1, 24, 0, true}) : t(new Tracker(o, fake_now)) {}
    void image(int k, uint64_t id, const char* name, uint32_t mips = 1, uint32_t layers = 1, bool swapchain = false) {
        ImageDesc d;
        d.w = 64, d.h = 64, d.mips = mips, d.layers = layers, d.bytes = R * layers, d.format = 37, d.usage = 0x17, d.swapchain = swapchain;
        t->add_image(g_keys[k], id, d);
        t->add_view(g_keys[k + 100], g_keys[k], all_range());  // its whole view: key + 100
        if (name) t->set_name(g_keys[k], name);
    }
    FrameReport present() {
        g_now += 16'000'000;
        FrameReport f;
        t->present(1, &f);
        return f;
    }
};

}  // namespace

// ---- the dep_history fixture with realistic barriers (critique items 1 and 7) ----------------------------------------------------
// Every barrier is listed with its real old layout and access masks (the vkd3d-proton way: masks from the before and after states,
// even when the layout does not change). Steps follow P5-recon.md 8.2, plus dep_rerender (critique item 7).
namespace hist {
enum Obj {
    Hist0 = 1, Hist1, Acc, Transient, Scratch, Scratch2, Partial, Uav, Unknown, Baked, Static, Rerender, Swap,
    MemBuf = 40, BufU, BufScratch, Const, MemReadback, Readback, MemUpload, Upload,
};
const void* K(int o) { return g_keys[o]; }
const void* V(int o) { return g_keys[o + 100]; }
constexpr uint64_t kSrcTW = VK_ACCESS_TRANSFER_WRITE_BIT, kTR = VK_ACCESS_TRANSFER_READ_BIT, kCAW = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
constexpr uint64_t kCARW = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
constexpr uint64_t kSR = VK_ACCESS_SHADER_READ_BIT, kSW = VK_ACCESS_SHADER_WRITE_BIT;

void setup(Fixture& F) {
    const char* names[] = {nullptr, "dep_hist0", "dep_hist1", "dep_acc", "dep_transient", "dep_scratch", "dep_scratch2", "dep_partial",
                           "dep_uav", "dep_unknown", "dep_baked", "dep_static", "dep_rerender"};
    for (int i = Hist0; i <= Rerender; ++i) F.image(i, static_cast<uint64_t>(i), names[i]);
    F.image(Swap, 99, nullptr, 1, 1, true);
    // Buffers sub-allocated from one device-local allocation (vkd3d-proton style); readback in host-cached memory.
    F.t->add_memory(K(MemBuf), 1, MemDesc{65536, 0, false});
    F.t->add_memory(K(MemReadback), 2, MemDesc{16384, 5, true});
    F.t->add_memory(K(MemUpload), 3, MemDesc{65536, 2, false});
    F.t->set_name(K(MemReadback), "dep_readback_mem");
    for (auto [b, mem, off, size, name] : {std::tuple{BufU, MemBuf, 0, 4096, "dep_bufu"}, std::tuple{BufScratch, MemBuf, 4096, 4096, "dep_bufscratch"},
                                           std::tuple{Const, MemBuf, 8192, 256, "dep_const"}, std::tuple{Readback, MemReadback, 0, 16384, "dep_readback"},
                                           std::tuple{Upload, MemUpload, 0, 65536, "dep_upload"}}) {
        F.t->add_buffer(K(b), static_cast<uint64_t>(size));
        F.t->set_name(K(b), name);
        F.t->bind_buffer(K(b), K(mem), static_cast<uint64_t>(off));
    }
}

// Frame 0: every image leaves UNDEFINED; dep_static is uploaded.
void frame0(Rec& r) {
    using enum Rec::Load;
    r.barrier_img(K(Hist0), 0, kTR, true);  // UNDEFINED -> TRANSFER_SRC
    r.barrier_img(K(Hist1), 0, kTR, true);
    for (int o : {Scratch, Scratch2, Partial, Static}) r.barrier_img(K(o), 0, kSrcTW, true);  // -> TRANSFER_DST
    for (int o : {Acc, Transient}) r.barrier_img(K(o), 0, kCARW, true);                        // -> COLOR_ATTACHMENT
    r.barrier_img(K(Uav), 0, kSR, true);                                                       // -> GENERAL
    for (int o : {Unknown, Rerender}) r.barrier_img(K(o), 0, kSR, true);                       // -> SHADER_READ_ONLY
    r.copy_buf_to_img(K(Upload), 0, R, K(Static));
    r.barrier_img(K(Static), kSrcTW, kSR, false);  // TRANSFER_DST -> SHADER_READ_ONLY
}

// Frame 1: dep_baked is rendered once.
void frame1(Rec& r) {
    using enum Rec::Load;
    r.barrier_img(K(Baked), 0, kCARW, true);  // UNDEFINED -> COLOR_ATTACHMENT
    r.begin_render(V(Baked), CLEAR);
    r.draw();
    r.end_render(V(Baked));
    r.barrier_img(K(Baked), kCAW, kTR, false);  // COLOR_ATTACHMENT -> TRANSFER_SRC
}

// Frame k >= 2: the xfer-only command buffer, then the main one.
void frame_xfer(Rec& r) { r.update_buf(K(Const), 0, 256); }
void frame_main(Rec& r, uint64_t k) {
    using enum Rec::Load;
    const int hw = (k % 2) ? Hist1 : Hist0, hr = (k % 2) ? Hist0 : Hist1;
    // 1. copies. dep_scratch / dep_scratch2 come back to TRANSFER_DST from last frame's use.
    r.barrier_img(K(Scratch), kTR, kSrcTW, false);      // TRANSFER_SRC -> TRANSFER_DST (src TRANSFER_READ: last frame's step 4)
    r.barrier_img(K(Scratch2), kSrcTW, kSrcTW, false);  // TRANSFER_DST -> TRANSFER_DST (write after write)
    r.copy_img(K(hr), K(Scratch));                      // hist[(k+1)%2] is TRANSFER_SRC since last frame's step 8
    r.copy_img(K(Baked), K(Scratch2));
    r.barrier_buf(K(BufScratch), 0, 4096, kTR, kSrcTW);
    r.copy_buf(K(BufU), 0, K(BufScratch), 0, 4096);
    // 2a. dep_rerender: rendered and sampled every frame, behind real barriers (critique item 7).
    r.barrier_img(K(Rerender), kSR, kCARW, false);  // SHADER_READ_ONLY -> COLOR_ATTACHMENT
    r.begin_render(V(Rerender), CLEAR);
    r.draw();
    r.end_render(V(Rerender));
    r.barrier_img(K(Rerender), kCAW, kSR, false);  // COLOR_ATTACHMENT -> SHADER_READ_ONLY
    // 2. dep_transient: CLEAR, 2 draws (the second samples dep_unknown, dep_static and dep_rerender through descriptors).
    r.barrier_img(K(Transient), kCAW, kCARW, false);  // COLOR_ATTACHMENT -> COLOR_ATTACHMENT
    r.begin_render(V(Transient), CLEAR);
    r.draw(2);
    r.end_render(V(Transient));
    // 3. dep_acc: LOAD, 1 draw.
    r.barrier_img(K(Acc), kCAW, kCARW, false);
    r.begin_render(V(Acc), LOAD);
    r.draw();
    r.end_render(V(Acc));
    // 4. partial copy dep_scratch -> dep_partial (32x32 at 0,0).
    r.barrier_img(K(Scratch), kSrcTW, kTR, false);   // TRANSFER_DST -> TRANSFER_SRC
    r.barrier_img(K(Partial), kSrcTW, kSrcTW, false);  // TRANSFER_DST -> TRANSFER_DST
    r.copy_img(K(Scratch), K(Partial), false);
    // 5. dispatch writing dep_uav and dep_bufu.
    r.barrier_img(K(Uav), kSR, kSW, false);  // GENERAL -> GENERAL (src: last frame's dst SHADER_READ)
    r.barrier_buf(K(BufU), 0, 4096, kTR, kSW);
    r.dispatch();
    r.barrier_img(K(Uav), kSW, kSR, false);
    r.barrier_buf(K(BufU), 0, 4096, kSW, kTR);
    // 6. even k: dep_unknown re-rendered (sampled every frame through a descriptor).
    if (k % 2 == 0) {
        r.barrier_img(K(Unknown), kSR, kCARW, false);  // SHADER_READ_ONLY -> COLOR_ATTACHMENT
        r.begin_render(V(Unknown), CLEAR);
        r.draw();
        r.end_render(V(Unknown));
        r.barrier_img(K(Unknown), kCAW, kSR, false);
    }
    // 7. hist[k%2]: DONT_CARE, last render of the frame.
    r.barrier_img(K(hw), kTR, kCARW, false);  // TRANSFER_SRC -> COLOR_ATTACHMENT (src: last frame's step 1 read)
    r.begin_render(V(hw), DONT_CARE);
    r.draw();
    r.end_render(V(hw));
    // 8. readback, timestamp.
    r.barrier_img(K(hw), kCAW, kTR, false);  // COLOR_ATTACHMENT -> TRANSFER_SRC
    r.copy_img_to_buf(K(hw), K(Readback), 0, 16384);
    ++r.L.timestamps, r.L.why |= kWhyTimestamp | kWhyReadback;
    // 9. the swapchain blit (swapchain images are excluded; the blit is one work command).
    r.copy_img(K(hw), K(Swap));
}
}  // namespace hist

TEST_CASE("dep tracker: the dep_history frame shape, with realistic barriers") {
    using namespace hist;
    Fixture F;
    setup(F);
    DepLog xfer, main;
    for (uint64_t k = 0; k < 30; ++k) {
        {
            auto s = F.t->submit(1);
            if (k == 0) {
                Rec r(main);
                frame0(r);
                s.cb(&main, 0);
            } else if (k == 1) {
                Rec r(main);
                frame1(r);
                s.cb(&main, afr::kCbRender);
            } else {
                Rec x(xfer);
                frame_xfer(x);
                Rec r(main);
                frame_main(r, k);
                s.cb(&xfer, 0);
                s.cb(&main, afr::kCbRender | afr::kCbBoth);
            }
        }
        const FrameReport f = F.present();
        CAPTURE(k);
        CHECK(f.frame == k);
        CHECK(f.unresolved == 0);
        CHECK(f.dropped_ev == 0);
        if (k < 4) continue;
        auto e = [&](Bucket b, int i) { return f.e[static_cast<size_t>(b)][i]; };
        const bool odd = k % 2;
        // DEP_EXPECT (corrected model).
        CHECK(e(Bucket::Read, 0) == 2 * R);  // hist[(k+1)%2] + dep_acc
        CHECK(e(Bucket::Rmw, 0) == R);       // dep_partial
        CHECK(e(Bucket::Uav, 0) == R);       // dep_uav
        CHECK(e(Bucket::Over, 0) == 4 * R);  // dep_transient + dep_scratch + dep_scratch2 + dep_rerender
        CHECK(e(Bucket::Unk, 0) == (odd ? R : 0));
        CHECK(e(Bucket::Read, 1) == 4096);  // dep_bufu read by the copy before the dispatch rewrites it
        CHECK(e(Bucket::Over, 1) == 4096 + 16384);
        CHECK(e(Bucket::Uav, 1) == 0);
        CHECK(e(Bucket::Unk, 1) == 0);
        CHECK(e(Bucket::Rmw, 1) == 0);
        CHECK(f.old_odd == (odd ? 0 : R));  // dep_baked, written in frame 1
        CHECK(f.old_even == (odd ? R : 0));
        // Written in the last quarter of k-1 and read in the first of k: the history, and dep_bufu on even k (its write, the barrier
        // after the dispatch at ordinal 13, is in the last quarter of the 17-command odd frames, not of the 19-command even ones).
        CHECK(f.e_late_early == R + (odd ? 0 : 4096));
        CHECK(f.cb_mixed == 1);
        CHECK(f.cb_xfer == 1);
        CHECK(f.cb_both == 1);
        CHECK(f.both_ts == 1);
        CHECK(f.both_readback == 1);
        CHECK(f.timestamps == 1);
        CHECK(f.readback_bytes == 16384);
        CHECK(f.readback_cmds == 1);
        CHECK(f.work == (odd ? 17u : 19u));
        CHECK(f.e_units == 2 + 1 + 1);  // units in read + rmw: 2 images, 1 partial, 1 buffer segment
        CHECK(f.tail_pm == static_cast<int64_t>((f.work - 1) * 1000 / f.work));  // the history read at frame position 1
        // The three barrier windows that ended in an earlier frame: scratch, rerender, uav (src read), hist (src read),
        // unknown on even frames, bufscratch, bufu.
        CHECK(f.win_prev >= 5);
        CHECK(f.mem_repl == 0);
        CHECK(f.w_render > 0);
    }
    TotalReport t;
    std::vector<TopRow> top;
    F.t->totals("destroy", &t, &top);
    CHECK(t.frames == 30);
    CHECK(t.top_rows == top.size());
    std::map<std::string, TopRow> by;
    for (const TopRow& r : top) by[r.name] = r;
    CHECK(to_string(by["dep_hist0"].cls) == std::string("persistent"));
    CHECK(to_string(by["dep_hist1"].cls) == std::string("persistent"));
    CHECK(to_string(by["dep_acc"].cls) == std::string("persistent"));
    CHECK(to_string(by["dep_partial"].cls) == std::string("persistent"));
    CHECK(to_string(by["dep_uav"].cls) == std::string("uav"));
    CHECK(to_string(by["dep_unknown"].cls) == std::string("unknown"));
    CHECK(to_string(by["dep_baked"].cls) == std::string("cache"));
    for (const char* n : {"dep_static", "dep_transient", "dep_rerender", "dep_scratch", "dep_scratch2"})
        CHECK((by.count(n) == 0 || by[n].edge_bytes == 0));
    CHECK(by["dep_hist0"].wq[3] > 0);
    CHECK(by["dep_hist0"].rq[0] > 0);
    // The buffer allocation is a row of its own, named after a buffer bound to it.
    CHECK(by.count("dep_bufu") == 1);
    CHECK(!by["dep_bufu"].img);
}

TEST_CASE("dep tracker: the critique's barrier attribution case, frame by frame") {
    using namespace hist;
    Fixture F;
    F.image(Transient, 4, "x");
    DepLog L;
    using enum Rec::Load;
    // Frame 0: rendered, then sampled (RT -> SRV).
    {
        Rec r(L);
        r.barrier_img(K(Transient), 0, kCARW, true);
        r.begin_render(V(Transient), CLEAR);
        r.draw();
        r.end_render(V(Transient));
        r.barrier_img(K(Transient), kCAW, kSR, false);
        F.t->submit(1).cb(&L, afr::kCbRender);
    }
    F.present();
    // Frame 1: SRV -> RT with the before state's masks, then CLEAR.
    {
        Rec r(L);
        r.barrier_img(K(Transient), kSR, kCARW, false);
        r.begin_render(V(Transient), CLEAR);
        r.draw();
        r.end_render(V(Transient));
        r.barrier_img(K(Transient), kCAW, kSR, false);
        F.t->submit(1).cb(&L, afr::kCbRender);
    }
    FrameReport f = F.present();
    CHECK(f.bytes(Bucket::Over) == R);
    CHECK(f.bytes(Bucket::Read) == 0);
    CHECK(f.win_prev == 1);
    // Frame 2: the same target leaves UNORDERED_ACCESS: src SHADER_WRITE is last frame's write, not a fresh one.
    {
        Rec r(L);
        r.barrier_img(K(Transient), kSR, kSW, false);  // -> GENERAL, in frame 2
        r.dispatch();
        F.t->submit(1).cb(&L, afr::kCbRender);
    }
    f = F.present();
    {
        Rec r(L);
        r.barrier_img(K(Transient), kSW, kCARW, false);  // UAV -> RT at the start of frame 3: the write was frame 2's
        r.begin_render(V(Transient), CLEAR);
        r.draw();
        r.end_render(V(Transient));
        F.t->submit(1).cb(&L, afr::kCbRender);
    }
    f = F.present();
    CHECK(f.bytes(Bucket::Uav) == 0);
    CHECK(f.bytes(Bucket::Over) == R);
    UnitState u;
    REQUIRE(F.t->unit_state(K(Transient), 0, &u));
    CHECK(u.rw_frame == 4);  // frame 3's store (stored +1)
}

TEST_CASE("dep tracker: ping-pong history, accumulation, a long-lived cache, discards") {
    Fixture F;
    F.image(1, 1, "pp0");
    F.image(2, 2, "pp1");
    F.image(3, 3, "acc");
    F.image(4, 4, "cache");
    F.image(5, 5, "disc");
    DepLog L;
    using enum Rec::Load;
    uint64_t cache_old = 0;
    for (uint64_t k = 0; k < 40; ++k) {
        Rec r(L);
        // Ping-pong: read the other one, write this one (DONT_CARE).
        const void* w = g_keys[101 + static_cast<int>(k % 2)];
        const void* rd = g_keys[1 + static_cast<int>((k + 1) % 2)];
        r.barrier_img(rd, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, false);  // decl read of the other
        r.begin_render(w, DONT_CARE);
        r.draw();
        r.end_render(w);
        // Accumulation: LOAD every frame.
        r.begin_render(g_keys[103], LOAD);
        r.draw();
        r.end_render(g_keys[103]);
        // Cache: rendered in frame 0 and every 10th frame, read through a decl barrier every frame.
        if (k % 10 == 0) {
            r.begin_render(g_keys[104], CLEAR);
            r.draw();
            r.end_render(g_keys[104]);
        }
        r.barrier_img(g_keys[4], VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, false);
        // Discarded at the start of every frame through oldLayout UNDEFINED, then written.
        r.barrier_img(g_keys[5], 0, VK_ACCESS_SHADER_WRITE_BIT, true);
        r.dispatch();
        r.barrier_img(g_keys[5], VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, false);
        F.t->submit(1).cb(&L, afr::kCbRender);
        const FrameReport f = F.present();
        if (k >= 2) {
            CAPTURE(k);
            // pp(other) read at age 1 (decl read), acc read at age 1: 2 images.
            CHECK(f.bytes(Bucket::Read) == (k % 10 == 1 ? 3 * R : 2 * R));
            CHECK(f.bytes(Bucket::Unk) == 0);
            CHECK(f.bytes(Bucket::Uav) == 0);  // the discard comes first every frame
            // 'disc' every frame; the cache's re-render (CLEAR) is over data ten frames old: no bucket.
            CHECK(f.bytes(Bucket::Over) == R);
        }
        cache_old += f.old_odd + f.old_even;
    }
    CHECK(cache_old == R * (40 - 4 - 4));  // every frame but those that render it or read it at age 1
    ResClass c;
    REQUIRE(F.t->resource_class(g_keys[4], &c));
    CHECK(c == ResClass::Cache);
    REQUIRE(F.t->resource_class(g_keys[1], &c));
    CHECK(c == ResClass::Persistent);
    REQUIRE(F.t->resource_class(g_keys[3], &c));
    CHECK(c == ResClass::Persistent);
    REQUIRE(F.t->resource_class(g_keys[5], &c));
    CHECK(c == ResClass::Transient);
    CHECK(F.t->frame_of_last_render_write(g_keys[4], 0) == 30);
}

TEST_CASE("dep tracker: transfers derive their origin from the source") {
    Fixture F;
    F.image(1, 1, "rt");
    F.image(2, 2, "copy_of_rt");
    F.image(3, 3, "uploaded");
    F.t->add_memory(g_keys[50], 50, MemDesc{1 << 20, 2, false});
    F.t->add_buffer(g_keys[51], 1 << 20);
    F.t->bind_buffer(g_keys[51], g_keys[50], 0);
    DepLog L;
    using enum Rec::Load;
    {
        Rec r(L);
        r.begin_render(g_keys[101], CLEAR);
        r.draw();
        r.end_render(g_keys[101]);
        r.copy_img(g_keys[1], g_keys[2]);                 // derived from render: render origin
        r.copy_buf_to_img(g_keys[51], 0, R, g_keys[3]);  // upload: replicated
        F.t->submit(1).cb(&L, afr::kCbRender);
    }
    FrameReport f = F.present();
    CHECK(f.w_render == 2 * R);
    CHECK(f.w_repl == R);
    // Next frame: nobody touches them: the render-origin ones are 'unk', the upload is nothing.
    {
        Rec r(L);
        r.dispatch();
        F.t->submit(1).cb(&L, afr::kCbRender);
    }
    f = F.present();
    CHECK(f.bytes(Bucket::Unk) == 2 * R);
}

TEST_CASE("dep tracker: buffers are memory ranges; aliasing buffers share units") {
    Fixture F;
    F.t->add_memory(g_keys[60], 60, MemDesc{1 << 16, 0, false});
    F.t->add_buffer(g_keys[61], 8192);
    F.t->add_buffer(g_keys[62], 4096);
    F.t->bind_buffer(g_keys[61], g_keys[60], 0);
    F.t->bind_buffer(g_keys[62], g_keys[60], 4096);  // aliases the second half of buffer 61
    F.t->set_name(g_keys[62], "alias");
    DepLog L;
    {
        Rec r(L);
        r.push(g_keys[61], 4096, 4096, Ev::Write, kEvBuffer | kEvFull | kEvRender);  // e.g. xfb into the upper half
        ++r.L.work;
        F.t->submit(1).cb(&L, afr::kCbRender);
    }
    F.present();
    {
        Rec r(L);
        r.push(g_keys[62], 0, kWholeSize, Ev::Read, kEvBuffer);  // read through the alias: the same bytes
        r.push(g_keys[61], 0, 100, Ev::Read, kEvBuffer);           // not written by render
        ++r.L.work;
        F.t->submit(1).cb(&L, afr::kCbRender);
    }
    FrameReport f = F.present();
    CHECK(f.e[static_cast<size_t>(Bucket::Read)][1] == 4096);
    CHECK(f.e[static_cast<size_t>(Bucket::Read)][0] == 0);
    // Open-ended read: only the segment that contains the offset.
    {
        Rec r(L);
        r.push(g_keys[61], 4096, 4096, Ev::Write, kEvBuffer | kEvFull | kEvRender);
        ++r.L.work;
        F.t->submit(1).cb(&L, afr::kCbRender);
    }
    F.present();
    {
        Rec r(L);
        r.push(g_keys[61], 4100, kWholeSize, Ev::Read, kEvBuffer | kEvOpenEnded);
        ++r.L.work;
        F.t->submit(1).cb(&L, afr::kCbRender);
    }
    f = F.present();
    CHECK(f.open_reads == 1);
    CHECK(f.e[static_cast<size_t>(Bucket::Read)][1] == 4096);
    // WDB_AFR_REPORT_BUFFERS=0: buffer events are ignored.
    Fixture G(Options{1, 24, 0, false});
    G.t->add_memory(g_keys[60], 60, MemDesc{1 << 16, 0, false});
    G.t->add_buffer(g_keys[61], 8192);
    G.t->bind_buffer(g_keys[61], g_keys[60], 0);
    {
        Rec r(L);
        r.push(g_keys[61], 0, 8192, Ev::Write, kEvBuffer | kEvFull | kEvRender);
        G.t->submit(1).cb(&L, afr::kCbRender);
    }
    CHECK(G.present().w_render == 0);
}

TEST_CASE("dep tracker: a MEMORY_WRITE -> MEMORY_READ barrier never makes a fresh render write") {
    Fixture F;
    F.image(7, 7, "partial");
    F.image(5, 5, "src");
    DepLog L;
    using enum Rec::Load;
    for (int k = 0; k < 3; ++k) {
        Rec r(L);
        r.begin_render(g_keys[105], CLEAR);
        r.draw();
        r.end_render(g_keys[105]);
        // vkd3d-proton's lazy barrier before and after a partial copy of render data.
        r.barrier_img(g_keys[7], VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, false);
        r.copy_img(g_keys[5], g_keys[7], false);
        F.t->submit(1).cb(&L, afr::kCbRender);
        const FrameReport f = F.present();
        if (k == 2) {
            // Observed (the dst MEMORY_READ is a declared read of last frame's data), never 'uav'.
            CHECK(f.observed_bytes() == R);
            CHECK(f.bytes(Bucket::Uav) == 0);
        }
    }
    // After an upload in the same window, MEMORY_WRITE is the upload: dropped.
    Fixture G;
    G.image(7, 7, "up");
    G.t->add_memory(g_keys[50], 50, MemDesc{1 << 20, 2, false});
    G.t->add_buffer(g_keys[51], 1 << 20);
    G.t->bind_buffer(g_keys[51], g_keys[50], 0);
    {
        Rec r(L);
        r.copy_buf_to_img(g_keys[51], 0, R, g_keys[7]);
        r.barrier_img(g_keys[7], VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT, false);
        G.t->submit(1).cb(&L, 0);
    }
    const FrameReport g = G.present();
    CHECK(g.mem_repl == 1);
    CHECK(g.w_render == 0);
}

TEST_CASE("dep tracker: per-mip units and partial layers") {
    Fixture F;
    ImageDesc d;
    d.w = 64, d.h = 64, d.mips = 2, d.layers = 40, d.bytes = 40 * R * 5 / 4;  // 80 subresources: per-mip units
    F.t->add_image(g_keys[8], 8, d);
    DepLog L;
    {
        Rec r(L);
        r.push(g_keys[8], pack_range(0, 1, 0, 40, 1), 0, Ev::Write, kEvFull | kEvRender);
        ++r.L.work;
        F.t->submit(1).cb(&L, afr::kCbRender);
    }
    F.present();
    {
        Rec r(L);
        r.push(g_keys[8], pack_range(0, 1, 3, 1, 1), 0, Ev::Write, kEvFull | kEvRender);  // one layer of a per-mip unit: partial
        ++r.L.work;
        F.t->submit(1).cb(&L, afr::kCbRender);
    }
    const FrameReport f = F.present();
    CHECK(f.bytes(Bucket::Rmw) == 40 * R);  // mip 0's unit
    CHECK(f.e_units == 1);
}

TEST_CASE("dep tracker: legacy render passes resolve through the framebuffer and the render pass") {
    Fixture F;
    F.image(1, 1, "color");
    F.image(2, 2, "resolve");
    F.image(3, 3, "depth");
    const void* views[] = {g_keys[101], g_keys[102], g_keys[103]};
    F.t->add_framebuffer(g_keys[70], views, 3);
    const uint8_t att[] = {kRpLoad | kRpStore, kRpResolve, kRpInitUndef | kRpStore};
    F.t->add_render_pass(g_keys[71], att, 3);
    const uint64_t rp = reinterpret_cast<uintptr_t>(g_keys[71]);
    DepLog L;
    auto pass = [&]() {
        Rec r(L);
        const uint64_t area = pack_area(0, 0, 64, 64);
        for (uint16_t i = 0; i < 3; ++i) r.push(g_keys[70], area, rp, Ev::RpLoad, kEvFb, i);
        ++r.L.work;
        r.draw();
        for (uint16_t i = 0; i < 3; ++i) r.push(g_keys[70], area, rp, Ev::RpStore, kEvFb, i);
        r.L.has_render = true;
        F.t->submit(1).cb(&L, afr::kCbRender);
        return F.present();
    };
    pass();
    const FrameReport f = pass();
    CHECK(f.bytes(Bucket::Read) == R);  // color LOAD of last frame's store
    CHECK(f.bytes(Bucket::Over) == 2 * R);  // depth: initialLayout UNDEFINED; the resolve target: not loaded, full area
    CHECK(f.unresolved == 0);
    CHECK(f.w_render == 3 * R);
    // The resolve target is written in full and never read: next frame 'unk' if nothing touches it.
    Rec r(L);
    r.dispatch();
    F.t->submit(1).cb(&L, afr::kCbRender);
    CHECK(F.present().bytes(Bucket::Unk) == 3 * R);
}

TEST_CASE("dep tracker: a partial render area neither discards nor fully overwrites") {
    Fixture F;
    F.image(1, 1, "rt");
    DepLog L;
    using enum Rec::Load;
    for (int k = 0; k < 2; ++k) {
        Rec r(L);
        r.begin_render(g_keys[101], CLEAR, 32, 64);  // CLEAR of half the image: no discard
        r.draw();
        r.end_render(g_keys[101]);  // partial store: rmw
        F.t->submit(1).cb(&L, afr::kCbRender);
        const FrameReport f = F.present();
        if (k == 1) CHECK(f.bytes(Bucket::Rmw) == R);
    }
}

TEST_CASE("dep tracker: secondaries, re-submits and unobserved command buffers") {
    Fixture F;
    F.image(1, 1, "rt");
    DepLog sec, prim;
    {
        Rec s(sec, true);
        s.draw(3);
        s.push(g_keys[1], all_range(), 0, Ev::Read, 0);  // at the secondary's position 3
        s.L.has_render = true;
        s.L.hooks = 4, s.L.hook_samples = 1, s.L.hook_sampled_ns = 2000, s.L.own_ns = 1000;
    }
    {
        Rec p(prim);
        p.L.work = 5;  // five work commands before vkCmdExecuteCommands
        p.L.append_secondary(sec);
        p.L.cmds = 64, p.L.samples = 1, p.L.sampled_ns = 5000;
    }
    CHECK(prim.n == 1);
    CHECK(prim.ev[0].pos == 8);
    CHECK(prim.work == 8);
    CHECK(prim.draws == 3);
    CHECK(prim.has_render);
    {
        auto s = F.t->submit(1);
        s.cb(&prim, afr::kCbRender);
        s.cb(&prim, afr::kCbRender);  // the same recording submitted twice: costs charged once
        s.cb(nullptr, 0);
    }
    g_now += 16'000'000;
    FrameReport f;
    F.t->present(1, &f);
    CHECK(f.cbs == 3);
    CHECK(f.cb_unknown == 1);
    CHECK(f.cb_resubmit == 1);
    CHECK(f.cb_render == 2);
    CHECK(f.rec_cmds == 64);
    CHECK(f.mirror_rec_us == 320);       // 64 commands at 5000 ns per sample
    CHECK(f.dep_rec_us == (1000 + 8000) / 1000);  // own 1000 ns + 4 hooks at 2000 ns
    CHECK(f.work == 16);
    CHECK(f.dt_us == 16000);
    CHECK(f.submits == 1);
    CHECK(f.submits_off == 1);  // no present seen yet on thread 1
    // Dedup: the same plain read twice in one recording is one event; transfer sources are never deduplicated.
    DepLog d;
    Rec r(d);
    r.push(g_keys[1], 1, 2, Ev::Read, 0);
    r.push(g_keys[1], 1, 2, Ev::Read, 0);
    r.push(g_keys[1], 1, 2, Ev::Read, kEvXferSrc);
    r.push(g_keys[1], 1, 2, Ev::Read, kEvXferSrc);
    CHECK(d.n == 3);
}

TEST_CASE("dep tracker: the event cap drops and counts") {
    DepLog L;
    Rec r(L);
    for (uint32_t i = 0; i < DepLog::kMaxEvents + 10; ++i) r.push(g_keys[1], i, 0, Ev::Write, 0);
    CHECK(L.n == DepLog::kMaxEvents);
    CHECK(L.dropped == 10);
    CHECK(L.bytes() == DepLog::kMaxEvents * sizeof(DepEv));
    L.begin(false, false);
    CHECK(L.n == 0);
    CHECK(L.cap == DepLog::kMaxEvents);  // capacity kept
}

TEST_CASE("dep tracker: destroyed resources are evaluated, then kept in the retired list when they rank") {
    Fixture F(Options{1, 3, 0, true});
    F.image(1, 1, "big");
    F.image(2, 2, "small");
    F.image(3, 3, "dies_mid_frame");
    DepLog L;
    using enum Rec::Load;
    for (int k = 0; k < 4; ++k) {
        Rec r(L);
        for (int i : {1, 2, 3}) {
            r.begin_render(g_keys[100 + i], LOAD);
            r.draw();
            r.end_render(g_keys[100 + i]);
        }
        F.t->submit(1).cb(&L, afr::kCbRender);
        if (k == 3) F.t->forget(g_keys[3]);  // destroyed after its last submit, before the present
        F.present();
    }
    F.t->forget(g_keys[1]);
    // Events on a destroyed object resolve as unresolved, never as freed memory.
    {
        Rec r(L);
        r.begin_render(g_keys[101], LOAD);
        F.t->submit(1).cb(&L, afr::kCbRender);
    }
    FrameReport f = F.present();
    CHECK(f.unresolved == 1);  // the view still exists; its image does not
    TotalReport t;
    std::vector<TopRow> top;
    F.t->totals("destroy", &t, &top);
    REQUIRE(top.size() == 3);
    CHECK(t.top_rows == 3);
    // 'small' had one more edge (unk in the last frame); the two destroyed ones tie and rank by id.
    CHECK(std::string(top[0].name) == "small");
    CHECK(top[0].live);
    CHECK(std::string(top[1].name) == "big");
    CHECK(!top[1].live);
    CHECK(std::string(top[2].name) == "dies_mid_frame");
    CHECK(!top[2].live);
    CHECK(top[2].c.e_read == 3);  // its last frame was evaluated before it was freed
    CHECK(top[0].rank == 1);
    CHECK(t.res_img == 1);
}

TEST_CASE("dep tracker: frames in flight from the application's waits") {
    Fixture F;
    const void* fence = g_keys[80];
    const void* tl = g_keys[81];
    DepLog L;
    for (uint64_t k = 0; k < 6; ++k) {
        {
            Rec r(L);
            r.dispatch();
            F.t->submit(1).cb(&L, afr::kCbRender);
        }
        F.t->note_fence_signal(fence);
        F.t->note_timeline_signal(tl, 10 * (k + 1));
        if (k >= 2) {
            // The application waits for the timeline value of frame k-2 and blocks (GPU-bound, 3 frames allowed).
            F.t->on_timeline_reached(tl, 10 * (k - 1), true);
        }
        const FrameReport f = F.present();
        CAPTURE(k);
        if (k < 2) {
            CHECK(f.fif == kNone);
            CHECK(f.fif_block == kNone);
        } else {
            CHECK(f.fif == 2);
            CHECK(f.fif_block == 2);
        }
    }
    // A non-blocking completion moves 'completed' without a blocking sample.
    F.t->on_fence_done(fence, false);
    FrameReport f = F.present();
    CHECK(f.fif == 1);  // frame 6 closes, completed = 5
    CHECK(f.fif_block == kNone);
    TotalReport t;
    F.t->totals("periodic", &t, nullptr);
    CHECK(t.fif_block_n == 4);
    CHECK(t.fif_block_p50 == 2);
    CHECK(t.fif_block_max == 2);
    CHECK(t.fif_max == 2);
    // Unknown fences and semaphores are ignored.
    F.t->on_fence_done(g_keys[90], true);
    F.t->on_timeline_reached(g_keys[91], 5, true);
    F.t->totals("periodic", &t, nullptr);
    CHECK(t.fif_block_n == 4);
}

TEST_CASE("dep tracker: the periodic totals are due after the period") {
    Fixture F(Options{1, 24, 1, true});
    FrameReport f;
    g_now += 500'000'000;
    CHECK(!F.t->present(1, &f));
    g_now += 600'000'000;
    CHECK(F.t->present(1, &f));
    g_now += 100'000'000;
    CHECK(!F.t->present(1, &f));
    CHECK(f.work == 0);
    TotalReport t;
    F.t->totals("periodic", &t, nullptr);
    CHECK(t.empty_frames == 3);
    CHECK(t.dt_p50_us == 0);  // empty frames are not in the distributions
}

TEST_CASE("dep tracker: costs and the layer's own time") {
    Fixture F;
    F.t->add_costs(5000, 2000, 0);
    F.t->add_costs(1000, 0, 3000);
    FrameReport f = F.present();
    CHECK(f.submit_us == 6);
    CHECK(f.submit_b_us == 2);
    CHECK(f.present_us == 3);
    f = F.present();
    CHECK(f.submit_us == 0);
}

// Many threads record their own command buffers; submits happen in a global order that differs from the recording order.
// The result must equal a single-threaded replay of the same submit order.
TEST_CASE("dep tracker: many threads recording, submitting out of order") {
    using namespace hist;
    constexpr int kThreads = 6, kFrames = 12;
    auto run = [&](bool threaded) {
        Fixture F;
        setup(F);
        std::vector<FrameReport> out;
        // Per frame: thread i records part i of the frame (in its own DepLog); submit order is reversed pairs.
        std::vector<std::unique_ptr<DepLog>> logs;
        for (int i = 0; i < kThreads; ++i) logs.emplace_back(new DepLog);
        for (int k = 0; k < kFrames; ++k) {
            auto record = [&](int i) {
                Rec r(*logs[static_cast<size_t>(i)]);
                switch (i) {
                    case 0: if (k == 0) frame0(r); break;
                    case 1: if (k == 1) frame1(r); break;
                    case 2: if (k >= 2) frame_xfer(r); break;
                    case 3: if (k >= 2) frame_main(r, static_cast<uint64_t>(k)); break;
                    default: r.dispatch(); break;
                }
            };
            if (threaded) {
                std::vector<std::thread> th;
                for (int i = kThreads - 1; i >= 0; --i) th.emplace_back(record, i);
                for (auto& x : th) x.join();
            } else {
                for (int i = 0; i < kThreads; ++i) record(i);
            }
            // Submit order: 0, 1, 2, 3 (the frame's dependencies need it), then 5, 4 from two submitting threads in turn.
            const int order[] = {0, 1, 2, 3, 5, 4};
            if (threaded) {
                std::atomic<int> next{0};
                std::vector<std::thread> th;
                for (int t = 0; t < 2; ++t) {
                    th.emplace_back([&, t] {
                        for (;;) {
                            int n = next.load();
                            if (n >= kThreads) return;
                            if (n % 2 != t) {
                                std::this_thread::yield();
                                continue;
                            }
                            F.t->submit(static_cast<uint64_t>(10 + t)).cb(logs[static_cast<size_t>(order[n])].get(), afr::kCbRender);
                            next.store(n + 1);
                        }
                    });
                }
                for (auto& x : th) x.join();
            } else {
                for (int n = 0; n < kThreads; ++n) F.t->submit(static_cast<uint64_t>(10 + n % 2)).cb(logs[static_cast<size_t>(order[n])].get(), afr::kCbRender);
            }
            out.push_back(F.present());
        }
        return out;
    };
    const auto a = run(false), b = run(true);
    REQUIRE(a.size() == b.size());
    for (size_t k = 0; k < a.size(); ++k) {
        CAPTURE(k);
        for (size_t bk = 0; bk < static_cast<size_t>(Bucket::kCount); ++bk) {
            CHECK(a[k].e[bk][0] == b[k].e[bk][0]);
            CHECK(a[k].e[bk][1] == b[k].e[bk][1]);
        }
        CHECK(a[k].work == b[k].work);
        CHECK(a[k].e_late_early == b[k].e_late_early);
        CHECK(a[k].tail_pm == b[k].tail_pm);
        CHECK(a[k].submits_off == b[k].submits_off);
        CHECK(a[k].unresolved == 0);
    }
    CHECK(a.back().bytes(Bucket::Read) == 2 * R + 4096);
}

// Concurrent registry changes, submits, presents and waits: no lost update and no crash (run under TSan when available).
TEST_CASE("dep tracker: concurrent registry, submit, present and wait calls") {
    Fixture F;
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> cbs{0};
    std::vector<std::thread> th;
    for (int t = 0; t < 4; ++t) {
        th.emplace_back([&, t] {
            DepLog L;
            uint64_t i = 0;
            while (!stop.load()) {
                const void* key = &g_keys.k[150 + t * 20 + static_cast<int>(i % 20)];
                ImageDesc d;
                d.bytes = 4096;
                F.t->add_image(key, i, d);
                Rec r(L);
                r.push(key, all_range(), 0, Ev::Write, kEvFull | kEvRender);
                r.dispatch();
                F.t->submit(static_cast<uint64_t>(t)).cb(&L, afr::kCbRender);
                cbs.fetch_add(1);
                F.t->note_fence_signal(key);
                F.t->on_fence_done(key, (i & 1) != 0);
                if (i % 3 == 0) F.t->forget(key);
                ++i;
            }
        });
    }
    uint64_t seen = 0;
    for (int k = 0; k < 200; ++k) {
        FrameReport f;
        F.t->present(99, &f);
        seen += f.cbs;
        std::this_thread::yield();
    }
    stop = true;
    for (auto& x : th) x.join();
    FrameReport f;
    F.t->present(99, &f);
    seen += f.cbs;
    CHECK(seen == cbs.load());
    TotalReport t;
    std::vector<TopRow> top;
    F.t->totals("destroy", &t, &top);
    CHECK(t.frames == 201);
}

// ---- report lines ------------------------------------------------------------------------------------------------------------
namespace {
std::vector<std::string> keys_of(const std::string& line) {
    std::vector<std::string> k;
    std::istringstream is(line);
    std::string tok;
    is >> tok;  // the tag
    while (is >> tok) {
        const size_t eq = tok.find('=');
        if (eq != std::string::npos) k.push_back(tok.substr(0, eq));
    }
    return k;
}
}  // namespace

TEST_CASE("dep report: AFR_DEP_INIT") {
    char b[kLineCap];
    InitInfo i;
    i.dev = 0, i.on = true, i.mode = "mirror", i.b_exec = "record_only", i.opt = Options{1, 24, 60, true};
    format_init(b, sizeof b, i);
    CHECK(std::string(b) ==
          "AFR_DEP_INIT dev=D0 state=on reason=none mode=mirror b_exec=record_only level=1 buffers=1 top=24 period_s=60 pos=cmd_ordinal "
          "fif=app_waits buf_bytes=lower_bound blind=descriptor_reads,bda_reads,bda_writes,buffer_uav_writes,unbarriered_uav");
    i.on = false, i.reason = "mode", i.mode = "recon", i.dev = 1;
    format_init(b, sizeof b, i);
    CHECK(std::string(b) == "AFR_DEP_INIT dev=D1 state=off reason=mode mode=recon");
}

TEST_CASE("dep report: AFR_DEP keys, in order") {
    FrameReport f;
    f.frame = 812, f.dt_us = 16702, f.work = 2311, f.tail_pm = 212, f.fif = 2;
    f.e[static_cast<size_t>(Bucket::Read)][0] = 29491200;
    f.e_wq[3] = 29556736, f.e_rq[4] = 7;
    char b[kLineCap];
    const size_t n = format_frame(b, sizeof b, 0, f);
    const std::string s(b, n);
    CHECK(s.rfind("AFR_DEP dev=D0 frame=812 dt_us=16702 work=2311 submits=0 ", 0) == 0);
    CHECK(s.find(" e_read_img=29491200 e_read_buf=0 ") != std::string::npos);
    CHECK(s.find(" e_wq=0,0,0,29556736 e_rq=0,0,0,0,7 p_wq=0,0,0,0 ") != std::string::npos);
    CHECK(s.find(" tail_pm=212 ") != std::string::npos);
    CHECK(s.find(" fif=2 fif_block=- ") != std::string::npos);
    const std::vector<std::string> want = {
        "dev", "frame", "dt_us", "work", "submits", "submits_off", "cbs", "cb_render", "cb_mixed", "cb_xfer", "cb_empty", "cb_unknown",
        "cb_both", "both_query", "both_ts", "both_event", "both_readback", "cb_incomplete", "cb_resubmit", "w_render", "w_repl",
        "e_read_img", "e_read_buf", "e_rmw_img", "e_rmw_buf", "e_uav_img", "e_uav_buf", "e_over_img", "e_over_buf", "e_unk_img",
        "e_unk_buf", "e_units", "e_wq", "e_rq", "p_wq", "e_late_early", "tail_pm", "old_odd", "old_even", "old_odd_img", "old_even_img",
        "win_prev", "mem_repl", "draws", "dispatches", "uav_cmds", "bda_cmds", "bindless_binds", "push_reads", "push_tmpl", "open_reads",
        "queries", "timestamps", "query_copies", "readback_bytes", "readback_cmds", "fif", "fif_block", "mirror_rec_us", "dep_rec_us",
        "rec_cmds", "submit_us", "submit_b_us", "present_us", "dep_us", "dropped_ev", "unresolved", "both_other", "both_bufw"};
    CHECK(keys_of(s) == want);
    // Twenty-digit values everywhere still fit.
    FrameReport big;
    std::memset(static_cast<void*>(&big), 0xff, sizeof big);
    big.n_res = 0;
    CHECK(format_frame(b, sizeof b, 9, big) < kLineCap - 1);
}

TEST_CASE("dep report: AFR_DEP_RES, AFR_DEP_TOTAL, AFR_DEP_TOP") {
    char b[kLineCap];
    ResLine l;
    l.id = 812, l.bytes = 29491200, l.bucket = Bucket::Read, l.wq = 3, l.rq = 0, l.age = 1;
    std::strcpy(l.name, "TAA_History");
    format_res(b, sizeof b, 0, 812, l);
    CHECK(std::string(b) == "AFR_DEP_RES dev=D0 frame=812 kind=img id=812 name=\"TAA_History\" bucket=read bytes=29491200 wq=3 rq=0 age=1");
    l.bucket = Bucket::Unk, l.rq = 0xff, l.name[0] = 0, l.img = false;
    format_res(b, sizeof b, 0, 813, l);
    CHECK(std::string(b) == "AFR_DEP_RES dev=D0 frame=813 kind=buf id=812 name=- bucket=unk bytes=29491200 wq=3 rq=- age=1");
    l.rq = kQUnknown;
    format_res(b, sizeof b, 0, 813, l);
    CHECK(std::string(b).find(" rq=? ") != std::string::npos);

    TotalReport t;
    t.why = "destroy", t.frames = 3600, t.fif_p50 = 2, t.top_rows = 3;
    format_total(b, sizeof b, 0, t);
    const std::string s(b);
    CHECK(s.rfind("AFR_DEP_TOTAL dev=D0 why=destroy frames=3600 empty_frames=0 ", 0) == 0);
    CHECK(s.find(" fif_p50=2 fif_max=- fif_block_n=0 fif_block_p50=- fif_block_max=- ") != std::string::npos);
    CHECK(s.find(" dep_cost_us_p50=0 ") != std::string::npos);
    CHECK(s.substr(s.size() - 36) == " top_rows=3 both_other=0 both_bufw=0");  // both_other (P4 integration), both_bufw (ruling 60) appended

    TopRow r;
    r.rank = 1, r.id = 812, r.img = true, r.format = 97, r.w = 2560, r.h = 1440, r.d = 1, r.mips = 1, r.layers = 1, r.samples = 1, r.usage = 0x8f;
    r.bytes = 29491200, r.cls = ResClass::Persistent, r.c.frames_w = 3600, r.c.e_read = 3599, r.edge_bytes = 106138521600ull;
    r.wq[3] = 3599, r.rq[3] = 3599, r.first_w = 4, r.last_w = 3603;
    std::strcpy(r.name, "TAA History");
    format_top(b, sizeof b, 0, "periodic", r, "R16G16B16A16_SFLOAT");
    CHECK(std::string(b) ==
          "AFR_DEP_TOP dev=D0 why=periodic rank=1 kind=img id=812 name=\"TAA History\" fmt=R16G16B16A16_SFLOAT extent=2560x1440x1 mips=1 "
          "layers=1 samples=1 usage=0x8f bytes=29491200 live=1 class=persistent frames_w=3600 e_read=3599 e_rmw=0 e_uav=0 e_over=0 e_unk=0 "
          "old_odd=0 old_even=0 edge_bytes=106138521600 wq=0,0,0,3599 rq=0,0,0,3599,0 first_w=4 last_w=3603");
    TopRow m;
    m.rank = 2, m.id = 5, m.img = false, m.live = false, m.bytes = 1 << 20, m.cls = ResClass::Unknown;
    format_top(b, sizeof b, 0, "destroy", m, nullptr);
    CHECK(std::string(b) ==
          "AFR_DEP_TOP dev=D0 why=destroy rank=2 kind=buf id=5 name=- fmt=- extent=- mips=0 layers=0 samples=0 usage=0x0 bytes=1048576 live=0 "
          "class=unknown frames_w=0 e_read=0 e_rmw=0 e_uav=0 e_over=0 e_unk=0 old_odd=0 old_even=0 edge_bytes=0 wq=0,0,0,0 rq=0,0,0,0,0 "
          "first_w=- last_w=-");
}

TEST_CASE("dep report: level 2 collects the largest per-resource lines") {
    Fixture F(Options{2, 24, 0, true});
    for (int i = 1; i <= 20; ++i) F.image(i, static_cast<uint64_t>(i), "r");
    DepLog L;
    using enum Rec::Load;
    for (int k = 0; k < 2; ++k) {
        Rec r(L);
        for (int i = 1; i <= 20; ++i) {
            r.begin_render(g_keys[100 + i], LOAD);
            r.draw();
            r.end_render(g_keys[100 + i]);
        }
        F.t->submit(1).cb(&L, afr::kCbRender);
        const FrameReport f = F.present();
        if (k == 1) {
            CHECK(f.n_res == FrameReport::kMaxRes);
            CHECK(f.res[0].bucket == Bucket::Read);
            CHECK(f.res[0].age == 1);
            CHECK(f.res[0].bytes == R);
        } else {
            CHECK(f.n_res == 0);
        }
    }
    (void)kAll;
}

// ---- wave 2: frame-end detection and the destroy-time table ----------------------------------------------------------------------
namespace {
// One vkd3d-proton 3.x frame on the present thread (tid 7): the fence signal (an empty submit at the start of the frame), the
// ExecuteCommandLists submit, the blit submit whose second batch is empty and signals S_complete; then the present.
struct Vkd3dFrames {
    Tracker& t;
    const void* s_sub;
    const void* s_complete;
    const void* app_fence;
    uint64_t sub = 0;
    void frame(uint64_t k, bool with_fence = true) {
        if (with_fence) {
            const SigNote f{app_fence, k + 1, true};
            t.note_submit_signals(7, &f, 1);
        }
        const SigNote e{s_sub, ++sub, false};
        t.note_submit_signals(7, &e, 1);
        const SigNote blit[2] = {{s_complete, k + 1, true}, {s_sub, ++sub, true}};
        t.note_submit_signals(7, blit, 2);
        FrameReport f;
        t.present(7, &f);
    }
};
}  // namespace

TEST_CASE("dep tracker: frame-end detection finds vkd3d-proton's completion timeline (pre) over an application fence (post)") {
    Fixture F;
    Vkd3dFrames v{*F.t, g_keys[200], g_keys[201], g_keys[202]};
    FrameEnd fe;
    // The first present names the present thread, so the run starts with frame 1.
    for (uint64_t k = 0; k <= kFrameEndRun; ++k) {
        CHECK(!F.t->frame_end(&fe));
        v.frame(k);
        // The swapchain-sync thread (tid 9) waits for each value; the fence thread (tid 11) waits on the submission timeline.
        F.t->on_timeline_reached(g_keys[201], k + 1, true, 9);
        F.t->on_timeline_reached(g_keys[200], v.sub, false, 11);
    }
    REQUIRE(F.t->frame_end(&fe));
    CHECK(fe.sem == g_keys[201]);
    CHECK(fe.pre);
    CHECK(fe.value_minus_frame == 1);  // the value of frame k is k + 1
    CHECK(fe.run >= kFrameEndRun);
    CHECK(fe.sig_tid == 7);
    CHECK(fe.waiter_tid == 9);
    CHECK(fe.waits_seq >= kFrameEndRun - 1);
    CHECK(fe.candidates == 2);  // the application fence (post) qualifies too; pre wins
    FrameEnd ch;
    CHECK(F.t->frame_end_changed(&ch));
    CHECK(!F.t->frame_end_changed(&ch));
    char buf[kLineCap];
    format_fend(buf, sizeof buf, 0, "change", ch);
    CHECK(std::string(buf).find("AFR_DEP_FEND dev=D0 why=change state=found sem=0x") == 0);
    CHECK(std::string(buf).find(" shape=pre value_minus_frame=1 ") != std::string::npos);
    CHECK(std::string(buf).find(" waiter_tid=9 ") != std::string::npos);
}

TEST_CASE("dep tracker: frame-end detection: post shape, broken runs, other threads") {
    SUBCASE("older vkd3d-proton: a separate empty submit right after the present") {
        Fixture F;
        for (uint64_t k = 0; k < kFrameEndRun + 2; ++k) {
            const SigNote post{g_keys[210], k + 4, true};  // after present 0: value 5, which belongs to frame 0
            if (k > 0) F.t->note_submit_signals(7, &post, 1);
            const SigNote work{g_keys[211], 100 + 3 * k, false};
            F.t->note_submit_signals(7, &work, 1);
            FrameReport f;
            F.t->present(7, &f);
        }
        FrameEnd fe;
        REQUIRE(F.t->frame_end(&fe));
        CHECK(fe.sem == g_keys[210]);
        CHECK(!fe.pre);
        CHECK(fe.value_minus_frame == 5);
    }
    SUBCASE("signalled from another thread than the present thread: nothing") {
        Fixture F;
        for (uint64_t k = 0; k < 2 * kFrameEndRun; ++k) {
            const SigNote s{g_keys[212], k + 1, true};
            F.t->note_submit_signals(8, &s, 1);
            FrameReport f;
            F.t->present(7, &f);
        }
        FrameEnd fe;
        CHECK(!F.t->frame_end(&fe));
    }
    SUBCASE("a value that skips breaks the run; twice in one frame is no token") {
        Fixture F;
        for (uint64_t k = 0; k < 2 * kFrameEndRun; ++k) {
            const SigNote s[2] = {{g_keys[213], 2 * k + 1, true}, {g_keys[213], 2 * k + 2, true}};
            F.t->note_submit_signals(7, s, 2);
            FrameReport f;
            F.t->present(7, &f);
        }
        FrameEnd fe;
        CHECK(!F.t->frame_end(&fe));
    }
}

TEST_CASE("dep tracker: an image destroyed while carried still ranks in the destroy-time table") {
    using namespace hist;
    Fixture F;
    F.image(hist::Acc, 3, "dep_acc");
    DepLog L;
    using enum Rec::Load;
    for (int k = 0; k < 4; ++k) {
        Rec r(L);
        r.begin_render(V(hist::Acc), k == 0 ? CLEAR : LOAD);
        r.draw();
        r.end_render(V(hist::Acc));
        F.t->submit(1).cb(&L, afr::kCbRender);
        F.present();
    }
    F.t->forget(K(hist::Acc));  // the application destroys it; it is on the next frame's carry list
    TotalReport t;
    std::vector<TopRow> top;
    F.t->totals("destroy", &t, &top);
    REQUIRE(top.size() == 1);
    CHECK(std::string(top[0].name) == "dep_acc");
    CHECK(!top[0].live);
    CHECK(to_string(top[0].cls) == std::string("persistent"));
}

TEST_CASE("dep tracker: an image write's region decides full coverage at apply; texel regions into buffers") {
    using namespace hist;
    Fixture F;
    F.image(Partial, 7, "p");
    F.t->add_memory(K(MemBuf), 1, MemDesc{65536, 0, false});
    F.t->add_buffer(K(BufU), 65536);
    F.t->bind_buffer(K(BufU), K(MemBuf), 0);
    DepLog L;
    {
        Rec r(L);
        r.begin_render(V(Partial), Rec::CLEAR);
        r.draw();
        r.end_render(V(Partial));
        F.t->submit(1).cb(&L, afr::kCbRender);
        F.present();
    }
    {
        Rec r(L);
        // A copy of the whole 64x64 mip (region given, no kEvFull): an overwrite. Then the image to the buffer as texels.
        r.push(K(Partial), all_range(), pack_area(0, 0, 64, 64), Ev::Write, 0);
        r.push(K(Partial), all_range(), 0, Ev::Read, kEvXferSrc);
        r.push(K(BufU), 128, pack_extent(64, 64, 1, 1), Ev::Write, kEvBuffer | kEvFull | kEvDerived, kAuxTexels);
        F.t->submit(1).cb(&L, afr::kCbRender);
        const FrameReport f = F.present();
        CHECK(f.bytes(Bucket::Over) == R);
        CHECK(f.w_repl == R + 64 * 64 * 4);  // the image's write had no render source, nor the buffer's (64x64 texels of 4 bytes)
        CHECK(f.w_render == 0);
    }
    {
        Rec r(L);
        r.push(K(Partial), all_range(), pack_area(0, 0, 32, 32), Ev::Write, 0);  // partial: read-modify-write
        F.t->submit(1).cb(&L, afr::kCbRender);
        F.present();
    }
    UnitState u;
    REQUIRE(F.t->unit_state(K(Partial), 0, &u));
    CHECK(u.t_kind == First::Rmw);
}

TEST_CASE("dep tracker: frame-end detection: the present thread's only submit of each frame is pre, once") {
    // vkd3d-proton with the swapchain thread doing just the blit submit and the present (ExecuteCommandLists from the queue
    // thread): one submit per frame on the present thread is both the first after a present and the last before the next.
    Fixture F;
    for (uint64_t k = 0; k < 2 * kFrameEndRun; ++k) {
        const SigNote work{g_keys[231], 100 + k, false};
        F.t->note_submit_signals(8, &work, 1);  // the queue thread
        const SigNote s{g_keys[230], k + 1, true};
        F.t->note_submit_signals(7, &s, 1);
        FrameReport f;
        F.t->present(7, &f);
    }
    FrameEnd fe;
    REQUIRE(F.t->frame_end(&fe));
    CHECK(fe.sem == g_keys[230]);
    CHECK(fe.pre);
    CHECK(fe.value_minus_frame == 1);
    CHECK(fe.run >= kFrameEndRun);
    CHECK(fe.candidates == 1);
}

TEST_CASE("dep tracker: frame-end detection alone (present_fend, P8 token site) gives the same answer as present()") {
    // The frame-end part only: the same vkd3d-proton frames through present_fend on one tracker and present on another.
    Fixture F, G;
    for (uint64_t k = 0; k < 2 * kFrameEndRun; ++k) {
        for (Tracker* t : {F.t.get(), G.t.get()}) {
            const SigNote f{g_keys[242], k + 1, true};
            t->note_submit_signals(7, &f, 1);  // an application fence at the start of the frame (post)
            const SigNote blit[2] = {{g_keys[240], k + 1, true}, {g_keys[241], 50 + k, true}};
            t->note_submit_signals(7, blit, 2);
        }
        FrameReport r;
        F.t->present(7, &r);
        G.t->present_fend(7);
        F.t->on_timeline_reached(g_keys[240], k + 1, true, 9);
        G.t->on_timeline_reached(g_keys[240], k + 1, true, 9);
    }
    FrameEnd a, b;
    REQUIRE(F.t->frame_end(&a));
    REQUIRE(G.t->frame_end(&b));
    CHECK(a.sem == b.sem);
    CHECK(a.pre == b.pre);
    CHECK(a.value_minus_frame == b.value_minus_frame);
    CHECK(a.run == b.run);
    CHECK(a.candidates == b.candidates);
    CHECK(a.waiter_tid == b.waiter_tid);
    CHECK(a.waits_seq == b.waits_seq);
}

TEST_CASE("dep tracker: frame-end detection: a submit without signals is still the present thread's latest") {
    Fixture F;
    for (uint64_t k = 0; k < 2 * kFrameEndRun; ++k) {
        const SigNote s{g_keys[220], k + 1, true};
        F.t->note_submit_signals(7, &s, 1);
        F.t->note_submit_signals(7, nullptr, 0);  // a later submit without a timeline signal: the signalling one is not the last
        FrameReport f;
        F.t->present(7, &f);
    }
    // The signalling submit is the first after each present and not the last before the next: post, never pre.
    FrameEnd fe;
    REQUIRE(F.t->frame_end(&fe));
    CHECK(!fe.pre);
    CHECK(fe.value_minus_frame == 2);  // a post signal belongs to the present before it: value k + 2 is signalled after present k
}

TEST_CASE("dep tracker: write_seqs counts writes, not reads or barriers (P6 when=written)") {
    Fixture F;
    F.image(1, 1, "rt");
    F.image(2, 2, "static");
    DepLog L;
    uint64_t w0 = 0, u0 = 0, b0 = 0, w = 0, us = 0, bs = 0;
    CHECK_FALSE(F.t->write_seqs(g_keys[9], &w, &us, &bs));  // not tracked
    REQUIRE(F.t->write_seqs(g_keys[2], &w0, &u0, &b0));
    {
        Rec r(L);
        r.copy_img(g_keys[1], g_keys[2]);  // the static image is written once
        F.t->submit(1).cb(&L, afr::kCbRender);
    }
    F.present();
    REQUIRE(F.t->write_seqs(g_keys[2], &w, &us, &bs));
    CHECK(w > w0);
    w0 = w;
    for (int f = 0; f < 3; ++f) {  // then only read and barriered
        Rec r(L);
        r.barrier_img(g_keys[2], 0, 0, false);
        r.copy_img(g_keys[2], g_keys[1]);
        F.t->submit(1).cb(&L, afr::kCbRender);
        F.present();
    }
    REQUIRE(F.t->write_seqs(g_keys[2], &w, &us, &bs));
    CHECK(w == w0);
    CHECK(us == u0);
    F.t->submit(1).cb(nullptr, afr::kCbRender);  // an unobserved recording: anything may have been written
    REQUIRE(F.t->write_seqs(g_keys[2], &w, &us, &bs));
    CHECK(us > u0);
}

// DECISIONS ruling 43: presented images. A copy / blit / resolve from an image into a swapchain image marks the source presented in
// the frame (the copy signal); a non-transfer write of the swapchain image (a render pass store: vkd3d-proton's full-screen draw,
// its read invisible) marks the image the frame's render writes went to just before (the structural signal), unless something else
// is render-written after it in the same frame.
TEST_CASE("dep tracker: presented images (ruling 43), the copy signal and the structural signal") {
    Fixture F;
    enum { Hist = 1, Bb0, Bb1, Bb2, Out, Late, Swap };
    for (int i = Hist; i <= Late; ++i) F.image(i, static_cast<uint64_t>(i), nullptr);
    F.image(Swap, 99, nullptr, 1, 1, true);
    auto K = [](int o) { return g_keys[o]; };
    auto V = [](int o) { return g_keys[o + 100]; };
    DepLog L;
    for (uint32_t k = 0; k < 12; ++k) {
        Rec r(L);
        using enum Rec::Load;
        // hist: rendered, blitted into the rotating back buffer bb[k%3], which is copied to the swapchain image (the copy signal).
        r.begin_render(V(Hist), CLEAR);
        r.draw();
        r.end_render(V(Hist));
        const int bb = Bb0 + static_cast<int>(k % 3);
        r.copy_img(K(Hist), K(bb));
        r.copy_img(K(bb), K(Swap));
        // out: rendered, then a full-screen draw into the swapchain image (the structural signal: out was the last render write).
        r.begin_render(V(Out), CLEAR);
        r.draw();
        r.end_render(V(Out));
        r.begin_render(V(Swap), DONT_CARE);
        r.draw();
        r.end_render(V(Swap));
        // late: in odd frames rendered AFTER a second swapchain draw: that frame's structural signal points nowhere (late is
        // render-written after the presentation image), so late is never presented.
        if (k % 2) {
            r.begin_render(V(Swap), LOAD);
            r.draw();
            r.end_render(V(Swap));
            r.begin_render(V(Late), CLEAR);
            r.draw();
            r.end_render(V(Late));
        }
        F.t->submit(1).cb(&L, afr::kCbRender);
        F.present();
    }
    ResCounts c;
    uint64_t b = 0;
    for (int o : {Bb0, Bb1, Bb2}) {
        CAPTURE(o);
        REQUIRE(F.t->image_counts(K(o), &c, &b));
        CHECK(c.frames_w == 4);
        CHECK(c.frames_pres == 4);
        CHECK(c.e_unk >= 3);
    }
    REQUIRE(F.t->image_counts(K(Hist), &c, &b));
    CHECK(c.frames_w == 12);
    CHECK(c.frames_pres == 0);  // copied into a back buffer, never into the presentation image
    REQUIRE(F.t->image_counts(K(Out), &c, &b));
    CHECK(c.frames_w == 12);
    CHECK(c.frames_pres == 6);  // even frames only: in odd frames late is render-written after the swapchain image
    REQUIRE(F.t->image_counts(K(Late), &c, &b));
    CHECK(c.frames_w == 6);
    CHECK(c.frames_pres == 0);
}

TEST_CASE("dep: the end of a dynamic-rendering scope keeps a read-only attachment's contents (review F8)") {
    using wdb::mirror::dep::att_end;
    using wdb::mirror::dep::AttEnd;
    constexpr uint32_t kStore = VK_ATTACHMENT_STORE_OP_STORE, kDontCare = VK_ATTACHMENT_STORE_OP_DONT_CARE, kNone = VK_ATTACHMENT_STORE_OP_NONE;
    CHECK(att_end(kStore, false) == AttEnd::Write);
    CHECK(att_end(kDontCare, false) == AttEnd::Discard);
    CHECK(att_end(kNone, false) == AttEnd::Discard);  // writable: what the scope wrote is undefined
    CHECK(att_end(kStore, true) == AttEnd::Keep);     // DEPTH_STENCIL_READ_ONLY with STORE: nothing written, nothing lost
    CHECK(att_end(kNone, true) == AttEnd::Keep);      // read-only depth, loadOp LOAD, storeOp NONE (the review's case)
    CHECK(att_end(kDontCare, true) == AttEnd::Discard);
}
