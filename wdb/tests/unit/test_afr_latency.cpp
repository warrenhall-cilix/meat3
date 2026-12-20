// AFR frame-age accounting (src/layer/mirror/afr_latency.h): the histogram, the split of each frame's age, the
// exclusions, and the AFR_LAT line, on hand-built frames and on traces from the model in afr_frame_sim.h.
#include <doctest/doctest.h>

#include "afr_frame_sim.h"
#include "layer/mirror/afr_latency.h"

#include <string>

using namespace wdb::mirror::afr;
using afrsim::kMs;
using afrsim::u64;

namespace {
constexpr u64 kUs = 1000;
}

TEST_CASE("latency: histogram grid and percentiles") {
    // exact below 16 us; then 16 buckets per power of two
    for (u64 us = 0; us < 16; ++us) CHECK(lat::bucket_of_us(us) == us);
    CHECK(lat::bucket_of_us(16) == 16);
    CHECK(lat::bucket_of_us(31) == 31);
    CHECK(lat::bucket_of_us(32) == 32);
    CHECK(lat::bucket_of_us(33) == 32);  // 32..33 share a bucket of width 2
    CHECK(lat::bucket_edge_us(32) == 34);
    CHECK(lat::bucket_of_us(~0ull) == lat::kBuckets - 1);
    // every value lies below its bucket's upper edge, and the edge is at most 6.25 % (or 1 us) above it
    for (u64 us = 1; us < (1ull << 31); us = us * 3 / 2 + 1) {
        const uint32_t b = lat::bucket_of_us(us);
        const u64 e = lat::bucket_edge_us(b);
        if (b == lat::kBuckets - 1) continue;  // overflow
        CHECK(us < e);
        CHECK((e - us) * 16 <= us + 16);
        if (b > 0) CHECK(lat::bucket_edge_us(b - 1) <= us);
    }
    lat::Hist h;
    CHECK(h.percentile_ns(50) == 0);
    for (u64 i = 1; i <= 100; ++i) h.record(i * kMs);  // 1..100 ms
    CHECK(h.count() == 100);
    CHECK(h.max_ns() == 100 * kMs);
    CHECK(h.avg_ns() == 50'500 * kUs);
    const u64 p50 = h.percentile_ns(50), p99 = h.percentile_ns(99);
    CHECK(p50 > 50 * kMs);
    CHECK(p50 * 1000 <= 50 * kMs * 1063);
    CHECK(p99 >= 99 * kMs);
    CHECK(p99 <= 100 * kMs);                   // clamped to the max
    CHECK(h.percentile_ns(100) == 100 * kMs);
    h.clear();
    CHECK(h.count() == 0);
    CHECK(h.max_ns() == 0);
    CHECK(h.percentile_ns(99) == 0);
    h.record(5 * kMs);
    h.record(3'000'000 * kMs);  // 50 minutes: the overflow bucket reports the max, not its lower edge
    CHECK(h.percentile_ns(99) == 3'000'000 * kMs);
    // the last real bucket (just below 2^30 us) is not the overflow bucket: its percentile is its edge, not the max
    const u64 top = (1ull << 30) - 1;
    CHECK(lat::bucket_of_us(top) == lat::kBuckets - 2);
    CHECK(lat::bucket_of_us(1ull << 30) == lat::kBuckets - 1);
    CHECK(lat::bucket_edge_us(lat::kBuckets - 2) == (1ull << 30));
    lat::Hist t;
    t.record(top * kUs);
    t.record(top * kUs);
    t.record(3'000'000 * kMs);
    CHECK(t.percentile_ns(50) == (1ull << 30) * kUs);
}

TEST_CASE("latency: the split of one deferred B frame") {
    lat::Accounting acc;
    lat::FrameTimes f;
    f.frame = 7;
    f.owner = 1;
    f.t_start = 100 * kMs;
    f.t_kick = 101 * kMs;
    f.t_call = 104 * kMs;
    f.t_gpu_done = 120 * kMs;     // the GPU still had 16 ms to go after the present call
    f.gpu_done_exact = true;
    f.t_head = 118 * kMs;         // the present thread took it before the GPU finished
    f.t_xfer_start = 120 * kMs;
    f.t_xfer_done = 121 * kMs;
    f.t_release = 125 * kMs;      // 4 ms pacer hold
    f.t_present_ret = 125'300 * kUs;
    const auto s = acc.record(f);
    CHECK(s.ready);
    CHECK(s.c2rel == 21 * kMs);
    CHECK(s.k2rel == 24 * kMs);
    CHECK(s.s2rel == 25 * kMs);
    CHECK(s.render == 16 * kMs);
    CHECK(s.queue == 0);
    CHECK(s.xfer == 1 * kMs);
    CHECK(s.hold == 4 * kMs);
    CHECK(s.other == 0);
    CHECK(s.cpu == 3 * kMs);
    CHECK(s.present == 300 * kUs);
    CHECK(!s.own_known);          // no previous completion of B yet
    const auto& st = acc.stats();
    CHECK(st.recorded[1].load() == 1);
    CHECK(st.own_unknown.load() == 1);

    // the next B frame finished (at 140 ms) while the A frame ahead of it was held until 143 ms. The present thread's
    // poll of queued records (every 1 ms) saw its fence unsignalled at 139.5 and signalled at 140.5: that stamp is what
    // the integration produces, exact to within the poll period. The 2.5 ms after it are queue, not render.
    lat::FrameTimes g = f;
    g.frame = 9;
    g.t_start = 120 * kMs;
    g.t_kick = 121 * kMs;
    g.t_call = 124 * kMs;
    g.t_gpu_done = 140'500 * kUs; // service from max(kick 121, previous done 120) = 19.5 ms
    g.gpu_done_exact = true;      // an earlier poll saw it unsignalled
    g.t_head = 143 * kMs;         // the A frame in between was released at 143
    g.t_xfer_start = 143'200 * kUs;  // 0.2 ms before the copy started: other
    g.t_xfer_done = 144'200 * kUs;
    g.t_release = 144'200 * kUs;  // no hold
    g.t_present_ret = 0;
    const auto t = acc.record(g);
    CHECK(!t.blind);
    CHECK(t.render == 16'500 * kUs);
    CHECK(t.queue == 2'500 * kUs);
    CHECK(t.other == 200 * kUs);
    CHECK(t.xfer == 1 * kMs);
    CHECK(t.hold == 0);
    CHECK(t.render + t.queue + t.xfer + t.hold + t.other == t.c2rel);
    CHECK(t.own_known);
    CHECK(t.own == 19'500 * kUs);
    CHECK(t.added == t.k2rel - 19'500 * kUs);
    CHECK(t.present == 0);
    CHECK(t.ahead == 1);          // frame 7 was released at 125 ms, after this present call at 124 ms

    // without the poll the first look is at the head (143 ms) and finds the fence signalled: when the frame finished
    // is unknown, the queue part is inside render, and the frame is counted blind
    lat::FrameTimes h = g;
    h.frame = 11;
    h.t_start = 140 * kMs;
    h.t_kick = 141 * kMs;
    h.t_call = 144 * kMs;
    h.t_gpu_done = 163 * kMs;     // = t_head
    h.gpu_done_exact = false;
    h.t_head = 163 * kMs;
    h.t_xfer_start = 163 * kMs;
    h.t_xfer_done = 164 * kMs;
    h.t_release = 164 * kMs;
    const auto u = acc.record(h);
    CHECK(u.blind);
    CHECK(u.queue == 0);
    CHECK(u.render == 19 * kMs);
    CHECK(!u.own_known);          // an inexact completion gives no service time
    CHECK(acc.stats().blind[1].load() == 1);
}

TEST_CASE("latency: release to A's work done, and first submit to the image complete") {
    lat::Accounting acc;
    lat::FrameTimes b;  // a B frame: the copy-in is submitted at the release, behind A's own work
    b.frame = 2;
    b.owner = 1;
    b.t_kick = 100 * kMs;
    b.t_call = 103 * kMs;
    b.t_gpu_done = 118 * kMs;
    b.gpu_done_exact = true;
    b.t_head = 110 * kMs;
    b.t_release = 120 * kMs;
    b.a_work = true;
    acc.record(b);
    const auto& st = acc.stats();
    CHECK(st.post[1].count() == 0);          // not known until A's fence is seen
    acc.record_a_done(2, 127 * kMs);
    CHECK(st.post[1].count() == 1);
    CHECK(st.post[1].max_ns() == 7 * kMs);   // released at 120, the image complete on A at 127
    CHECK(st.k2img[1].max_ns() == 27 * kMs);
    acc.record_a_done(2, 130 * kMs);         // a second look at the same fence changes nothing
    CHECK(st.post[1].count() == 1);
    lat::FrameTimes a;  // an A frame presented by the present thread: its image is complete on A at the release
    a.frame = 3;
    a.owner = 0;
    a.t_kick = 110 * kMs;
    a.t_call = 113 * kMs;
    a.t_gpu_done = 125 * kMs;
    a.gpu_done_exact = true;
    a.t_head = 120 * kMs;
    a.t_release = 126 * kMs;
    acc.record(a);
    CHECK(st.post[0].count() == 1);
    CHECK(st.post[0].max_ns() == 0);
    CHECK(st.k2img[0].max_ns() == 16 * kMs);
    // completions that never come: the slot is reused and the loss counted
    for (u64 n = 10; n < 10 + lat::kPostRing + 1; ++n) {
        b.frame = n;
        acc.record(b);
    }
    CHECK(st.post_lost.load() == 1);
    acc.record_a_done(10, 200 * kMs);        // frame 10's slot was reused: nothing recorded
    CHECK(st.post[1].count() == 1);
}

TEST_CASE("latency: a frame that finishes while the head is held shows as queue when queued fences are polled") {
    // uneven cards: about half the frames finish while the frame ahead of them is still waited for or held
    for (u64 poll : {0ull, 1'000'000ull}) {
        CAPTURE(poll);
        afrsim::Cfg c;
        c.svc[0] = 16 * kMs;
        c.svc[1] = 22 * kMs;
        c.svc_jitter_pm = 50;
        c.cpu_jitter_pm = 100;
        c.frames = 1200;
        c.poll_ns = poll;
        afrsim::NoGate none;
        const auto r = afrsim::Sim(c).run(none);
        lat::Accounting acc;
        u64 early = 0, truth = 0, queue = 0;
        for (size_t n = 0; n < r.f.size(); ++n) {
            const auto s = acc.record(afrsim::Sim::times(r, n));
            REQUIRE(s.ready);
            CHECK(s.render + s.queue + s.xfer + s.hold + s.other == s.c2rel);
            queue += s.queue;
            if (r.f[n].done >= r.f[n].head) continue;
            ++early;
            const u64 q = r.f[n].head - r.f[n].done;
            truth += q;
            CHECK(s.queue <= q);
            if (poll) CHECK(s.queue + poll >= q);  // exact to within one poll period
        }
        REQUIRE(early > 400);
        const auto& st = acc.stats();
        if (!poll) {
            CHECK(queue == 0);                           // the head is the first look: every such frame is blind
            CHECK(st.blind[0].load() + st.blind[1].load() >= early);
        } else {
            CHECK(queue * 100 > truth * 40);             // most of the true queue is seen
            CHECK(st.blind[0].load() + st.blind[1].load() == 0);
        }
    }
}

TEST_CASE("latency: frames ahead at the present call") {
    lat::Accounting acc;
    // releases at 30, 40, 50 ms; a fourth frame presented at 35 ms finds two of them unreleased
    for (u64 i = 0; i < 3; ++i) {
        lat::FrameTimes f;
        f.frame = i;
        f.owner = static_cast<uint8_t>(i % 2);
        f.t_call = (5 + 5 * i) * kMs;
        f.t_gpu_done = (28 + 10 * i) * kMs;
        f.gpu_done_exact = true;
        f.t_release = (30 + 10 * i) * kMs;
        acc.record(f);
    }
    lat::FrameTimes f;
    f.frame = 3;
    f.owner = 1;
    f.t_call = 35 * kMs;
    f.t_gpu_done = 58 * kMs;
    f.t_release = 60 * kMs;
    CHECK(acc.record(f).ahead == 2);
    const auto& st = acc.stats();
    CHECK(st.ahead_hist[0].load() == 1);  // frame 0
    CHECK(st.ahead_hist[1].load() == 1);  // frame 1 found frame 0 unreleased
    CHECK(st.ahead_hist[2].load() == 2);  // frame 2 found frames 0 and 1, frame 3 found 1 and 2
}

TEST_CASE("latency: inline A frames are counted but kept out of every age; inline B after the wait is not") {
    lat::Accounting acc;
    lat::FrameTimes a;
    a.frame = 1;
    a.owner = 0;
    a.inline_present = true;
    a.t_kick = 10 * kMs;
    a.t_call = 14 * kMs;
    a.t_head = 14 * kMs;
    a.t_release = 14'100 * kUs;  // presented before its rendering is known to be finished
    const auto s = acc.record(a);
    CHECK(!s.ready);
    CHECK(s.c2rel == 0);
    CHECK(s.cpu == 4 * kMs);       // CPU span still counted
    const auto& st = acc.stats();
    CHECK(st.unready.load() == 1);
    CHECK(st.recorded[0].load() == 0);
    CHECK(st.c2rel[0].count() == 0);
    CHECK(st.k2rel[0].count() == 0);

    lat::FrameTimes b;  // depth-0 B frame: the blocking handover wait returned, then the inline present
    b.frame = 2;
    b.owner = 1;
    b.inline_present = true;
    b.t_kick = 15 * kMs;
    b.t_call = 18 * kMs;
    b.t_gpu_done = 30 * kMs;
    b.gpu_done_exact = true;
    b.t_head = 18 * kMs;
    b.t_release = 31 * kMs;
    const auto t = acc.record(b);
    CHECK(t.ready);
    CHECK(t.render == 12 * kMs);
    CHECK(t.hold == 1 * kMs);
    CHECK(st.recorded[1].load() == 1);
    // with its copy-in submitted at the release (a_work): left out of post / k2img, never parked to be counted post_lost
    b.a_work = true;
    const auto p0 = st.post[1].count(), k0 = st.k2img[1].count();
    for (u64 n = 3; n < 3 + lat::kPostRing + 2; ++n) {
        b.frame = n;
        b.t_kick += 20 * kMs;
        b.t_call += 20 * kMs;
        b.t_gpu_done += 20 * kMs;
        b.t_head += 20 * kMs;
        b.t_release += 20 * kMs;
        acc.record(b);
    }
    CHECK(st.post_lost.load() == 0);
    CHECK(st.post[1].count() == p0);
    CHECK(st.k2img[1].count() == k0);
}

TEST_CASE("latency: out-of-order and resets do not corrupt the chains") {
    lat::Accounting acc;
    auto fr = [](u64 n, uint8_t o, u64 kick, u64 done, u64 rel) {
        lat::FrameTimes f;
        f.frame = n;
        f.owner = o;
        f.t_kick = kick;
        f.t_call = kick + 2 * kMs;
        f.t_gpu_done = done;
        f.gpu_done_exact = true;
        f.t_release = rel;
        return f;
    };
    acc.record(fr(10, 1, 0 * kMs, 20 * kMs, 21 * kMs));
    acc.record(fr(12, 1, 10 * kMs, 40 * kMs, 41 * kMs));
    // frame 11 arrives late (the inline path overtook the bookkeeping): recorded, but the B chain stays at frame 12
    const auto late = acc.record(fr(11, 0, 5 * kMs, 30 * kMs, 31 * kMs));
    CHECK(late.ready);
    CHECK(acc.stats().out_of_order.load() == 1);
    const auto n14 = acc.record(fr(14, 1, 30 * kMs, 60 * kMs, 61 * kMs));
    CHECK(n14.own_known);
    CHECK(n14.own == 20 * kMs);  // from frame 12's completion at 40, not from anything frame 11 said
    acc.reset();
    const auto n16 = acc.record(fr(16, 1, 70 * kMs, 90 * kMs, 91 * kMs));
    CHECK(!n16.own_known);       // the chain was forgotten
    CHECK(acc.stats().resets.load() == 1);
    CHECK(acc.stats().out_of_order.load() == 1);  // frame 16 after a reset is in order again
}

TEST_CASE("latency: on model traces the split adds up and the ages are the model's") {
    for (auto app : {afrsim::Cfg::App::Vkd3d, afrsim::Cfg::App::Loop}) {
        afrsim::Cfg c;
        c.app = app;
        c.svc_jitter_pm = 100;
        c.cpu_jitter_pm = 100;
        c.frames = 600;
        afrsim::GatePolicy g(gate::Mode::Ultra);
        const auto r = afrsim::Sim(c).run(g);
        lat::Accounting acc;
        u64 ready = 0;
        for (size_t n = 0; n < r.f.size(); ++n) {
            const auto t = afrsim::Sim::times(r, n);
            const auto s = acc.record(t);
            REQUIRE(s.ready);
            ++ready;
            CHECK(s.render + s.queue + s.xfer + s.hold + s.other == s.c2rel);
            CHECK(s.k2rel == r.f[n].release - r.f[n].kick);
            CHECK(s.k2rel >= s.c2rel);
            // s2rel starts at the gated return, never after the frame's real start: an upper bound on the age of
            // anything sampled at or after that start (input in a frame-loop game)
            if (t.t_start) CHECK(s.s2rel >= r.f[n].release - r.f[n].start);
            if (s.own_known) CHECK(s.added + s.own >= s.k2rel);
            if (r.f[n].owner == 0) CHECK(s.xfer == 0);
        }
        const auto& st = acc.stats();
        CHECK(st.recorded[0].load() + st.recorded[1].load() == ready);
        CHECK(st.unready.load() == 0);
        CHECK(st.own[1].count() > 100);
        // the owner's service estimate is close to the model's 20 ms (jitter 10 %)
        CHECK(st.own[1].percentile_ns(50) > 17 * kMs);
        CHECK(st.own[1].percentile_ns(50) < 23 * kMs);
    }
}

TEST_CASE("latency: the AFR_LAT and AFR_LAT_FRAME lines") {
    afrsim::Cfg c;
    c.frames = 300;
    afrsim::NoGate none;
    const auto r = afrsim::Sim(c).run(none);
    lat::Accounting acc;
    lat::FrameSplit last;
    for (size_t n = 0; n < r.f.size(); ++n) last = acc.record(afrsim::Sim::times(r, n));
    char buf[4352];  // the layer's line cap
    const size_t n = lat::format_lat_line(buf, sizeof buf, acc.stats(), "periodic", 1, true);
    const std::string s(buf, n);
    CHECK(n < 3000);
    CHECK(s.rfind("AFR_LAT why=periodic dev=D1 excl=input_sampling,compositor,scanout frames=300 rec_a=150 rec_b=150 "
                  "unready=0 ooo=0 ",
                  0) == 0);
    for (const char* o : {"a", "b"})
        for (const char* stem : {"k2rel_%s_us_p50=", "k2rel_%s_us_p99=", "k2rel_%s_us_max=", "c2rel_%s_us_p50=",
                                 "c2rel_%s_us_p99=", "c2rel_%s_us_max=", "s2rel_%s_us_p50=", "s2rel_%s_us_p99=",
                                 "render_%s_us_avg=", "render_%s_us_p99=", "queue_%s_us_avg=", "queue_%s_us_p99=",
                                 "xfer_%s_us_avg=", "xfer_%s_us_p99=", "hold_%s_us_avg=", "hold_%s_us_p99=",
                                 "other_%s_us_avg=", "other_%s_us_p99=", "own_%s_us_p50=", "added_%s_us_p50=",
                                 "added_%s_us_p99="}) {
            char want[64];
            std::snprintf(want, sizeof want, stem, o);
            CHECK_MESSAGE(s.find(std::string(" ") + want) != std::string::npos, want);
        }
    for (const char* f : {" cpu_us_p50=", " cpu_us_p99=", " present_us_p50=", " present_us_p99=", " ahead_avg_pm=",
                          " ahead_hist=", " win_frames=300 ", " win_k2rel_us_p50=", " win_k2rel_us_p99=",
                          " win_added_us_p50=", " win_added_us_p99=", " own_unknown=", " resets=0", " blind_a=",
                          " blind_b=", " post_a_us_avg=", " post_a_us_p99=", " k2img_a_us_p50=", " k2img_a_us_p99=",
                          " post_b_us_avg=", " post_b_us_p99=", " k2img_b_us_p50=", " k2img_b_us_p99=", " post_lost=0"})
        CHECK_MESSAGE(s.find(f) != std::string::npos, f);
    CHECK(s.find(" xfer_a_us_avg=0 ") != std::string::npos);
    // the window was cleared by the reader; the cumulative fields were not
    CHECK(acc.stats().win_frames.load() == 0);
    CHECK(acc.stats().win_k2rel.count() == 0);
    CHECK(acc.stats().k2rel[1].count() == 150);
    const size_t n2 = lat::format_lat_line(buf, sizeof buf, acc.stats(), "forced", 1, false);
    CHECK(std::string(buf, n2).find(" win_frames=0 ") != std::string::npos);

    const size_t m = lat::format_frame_line(buf, sizeof buf, afrsim::Sim::times(r, 299), last);
    const std::string fl(buf, m);
    CHECK(fl.rfind("AFR_LAT_FRAME frame=299 owner=b ready=1 inline=0 s2rel_us=", 0) == 0);
    for (const char* f : {" k2rel_us=", " c2rel_us=", " render_us=", " queue_us=", " xfer_us=", " hold_us=", " other_us=",
                          " cpu_us=", " present_us=100 ", " own_us=", " added_us=", " ahead=", " gate_us=0 ", " blind="})
        CHECK_MESSAGE(fl.find(f) != std::string::npos, f);
    char small[8];
    CHECK(lat::format_lat_line(small, sizeof small, acc.stats(), "x", 0, false) == 7);
}
