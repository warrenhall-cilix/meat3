// AFR true completion times (src/layer/mirror/afr_truedone.h, docs/AFR.md 19.4): the knob, the in-order series built from
// stamps of two threads, the alternation, the per-owner legs and the AFR_PACE fields.
#include <doctest/doctest.h>

#include "layer/mirror/afr_truedone.h"
#include "layer/mirror/afr_present_logic.h"

#include <cstdint>
#include <cstring>
#include <memory>
#include <string>

using namespace wdb::mirror::afr;
using u64 = uint64_t;

namespace {
constexpr u64 kMs = 1'000'000;

std::string field(const std::string& line, const std::string& key) {
    const std::string k = " " + key + "=";
    const size_t p = line.find(k);
    if (p == std::string::npos) return "?";
    const size_t s = p + k.size();
    return line.substr(s, line.find(' ', s) - s);
}
}  // namespace

TEST_CASE("truedone: knob") {
    CHECK(td::parse_knob("1") == std::optional<bool>(true));
    CHECK(td::parse_knob("on") == std::optional<bool>(true));
    CHECK(td::parse_knob("0") == std::optional<bool>(false));
    CHECK(td::parse_knob("off") == std::optional<bool>(false));
    CHECK_FALSE(td::parse_knob("2").has_value());
}

TEST_CASE("truedone: even completions in frame order give alternation 0") {
    td::Series s;
    for (u64 f = 0; f < 20; ++f) s.add(f, 100 * kMs + f * 6 * kMs);
    CHECK(s.n() == 20);
    CHECK(s.alt_pm() == 0);
    CHECK(s.reorder() == 0);
    CHECK(s.gaps() == 0);
    CHECK(s.ft().percentile_ns(50) == 6 * kMs);  // bucket upper edge (6.0 ms is the edge of [5.75, 6.0))
}

TEST_CASE("truedone: paired completions (A k+1 right after B k) give alternation near 2000") {
    td::Series s;
    u64 t = 100 * kMs;
    for (u64 f = 0; f < 40; ++f) {
        t += (f % 2) ? 10'000 : 12 * kMs;  // 10 us, then a whole period
        s.add(f, t);
    }
    CHECK(s.alt_pm() > 1950);
}

TEST_CASE("truedone: stamps from two threads arrive out of frame order and are put back in order") {
    td::Series s;
    // A's frames (even) are stamped by one watcher, B's (odd) by the other: B's stamp of frame 1 arrives after A's of 2.
    s.add(0, 0 * kMs + kMs);
    s.add(2, 12 * kMs + kMs);
    s.add(1, 6 * kMs + kMs);
    s.add(4, 24 * kMs + kMs);
    s.add(3, 18 * kMs + kMs);
    CHECK(s.n() == 5);
    CHECK(s.alt_pm() == 0);
    CHECK(s.reorder() == 0);
}

TEST_CASE("truedone: a frame that truly completes before the frame ahead of it is a reorder, interval 0") {
    td::Series s;
    s.add(0, 10 * kMs);
    s.add(1, 20 * kMs);
    s.add(2, 19 * kMs);  // A's frame 2 done 1 ms before B's frame 1
    s.add(3, 30 * kMs);
    CHECK(s.reorder() == 1);
    CHECK(s.n() == 4);
    // the chain keeps its latest time: frame 3's interval counts from 20 ms, not 19
    CHECK(s.ft().max_ns() == 10 * kMs);
}

TEST_CASE("truedone: a frame without a stamp breaks the chain instead of doubling an interval") {
    td::Series s;
    for (u64 f = 0; f < 5; ++f) s.add(f, f * 10 * kMs);
    // frame 5 never comes
    for (u64 f = 6; f < 6 + td::Series::kWin; ++f) s.add(f, f * 10 * kMs);
    CHECK(s.gaps() == 1);
    CHECK(s.ft().max_ns() == 10 * kMs);  // no 20 ms interval across the hole
    CHECK(s.n() == 5 + td::Series::kWin);
    // a stamp that arrives after the chain gave up on it is counted, not used
    s.add(5, 50 * kMs);
    CHECK(s.late() == 1);
}

TEST_CASE("truedone: a jump far ahead skips the frames in between") {
    td::Series s;
    s.add(0, 0);
    s.add(1, 10 * kMs);
    s.add(100, 20 * kMs);
    s.add(101, 30 * kMs);
    CHECK(s.gaps() > 0);
    CHECK(s.ft().max_ns() == 10 * kMs);
}

TEST_CASE("truedone: per-owner legs, service against the device's previous completion") {
    td::Stats st;
    // A: kicked at 0, present call at 1 ms, done at 6 ms; next A frame kicked at 3 ms (A still busy until 6), done at 12 ms.
    u64 svc0 = st.on_done(td::Done{0, 0, 1 * kMs, 0 * kMs + 1, 6 * kMs});
    u64 svc2 = st.on_done(td::Done{2, 0, 4 * kMs, 3 * kMs, 12 * kMs});
    CHECK(svc0 == 6 * kMs - 1);
    CHECK(svc2 == 6 * kMs);  // from A's previous completion (6), not the kick (3)
    // B: done before its present call (the frame finished while the application was still recording the present)
    st.on_done(td::Done{1, 1, 9 * kMs, 1 * kMs, 8 * kMs});
    CHECK(st.early(1) == 1);
    CHECK(st.n(0) == 2);
    CHECK(st.n(1) == 1);
    CHECK(st.c2d(0).count() == 2);
    CHECK(st.c2d(0).max_ns() == 8 * kMs);
    st.on_miss(1);
    CHECK(st.miss(1) == 1);
    // the image series: A frames at their completion, B frames when the copy-in was seen done
    st.on_b_image(1, 10 * kMs);
    CHECK(st.img().n() == 3);
    CHECK(st.done().n() == 3);
}

TEST_CASE("truedone: AFR_PACE fields") {
    char buf[2048];
    CHECK(td::format_fields(buf, sizeof buf, nullptr) > 0);
    CHECK(std::string(buf) == " td=0");
    auto st = std::make_unique<td::Stats>();
    u64 t = 0;
    for (u64 f = 0; f < 10; ++f) {
        t += 6 * kMs;
        st->on_done(td::Done{f, static_cast<uint8_t>(f & 1), t - 5 * kMs, t - 6 * kMs, t});
        if (f & 1) st->on_b_image(f, t + 500'000);
    }
    const int n = td::format_fields(buf, sizeof buf, st.get());
    REQUIRE(n > 0);
    REQUIRE(static_cast<size_t>(n) < sizeof buf);
    const std::string line(buf);
    CHECK(field(line, "td") == "1");
    CHECK(field(line, "td_n_a") == "5");
    CHECK(field(line, "td_n_b") == "5");
    CHECK(field(line, "td_n") == "10");
    CHECK(field(line, "td_alt_pm") == "0");
    CHECK(field(line, "td_c2d_a_us_p50") == "5000");
    CHECK(field(line, "td_svc_b_us_p50") == "6000");
    CHECK(field(line, "td_img_n") == "10");
    CHECK(field(line, "td_img_alt_pm") != "?");
    CHECK(field(line, "td_svc_b_us_avg") == "6000");
    CHECK(field(line, "td_render_q") == "0");
    CHECK(field(line, "td_other_queue") == "0");  // the last field (review F10)
    CHECK(line.substr(line.size() - std::string(" td_other_queue=0").size()) == " td_other_queue=0");
    char fl[256];
    CHECK(td::format_frame_line(fl, sizeof fl, td::Done{7, 1, 2000 * 1000, 1000 * 1000, 2500 * 1000}, 1500 * 1000) > 0);
    CHECK(std::string(fl) == "AFR_TDONE frame=7 owner=b t_kick_us=1000 t_call_us=2000 t_done_us=2500 c2d_us=500 svc_us=1500");
}

// Review F10: a game that renders on one queue and presents on another. The fence used to go to the present queue, where an empty
// batch completes with that queue's own work, before the rendering: the completion time came out too early.
TEST_CASE("truedone F10: the fence goes behind the frame's last render submit; a queue it cannot use leaves the frame unstamped") {
    const u64 present_q = 0x1000, render_q = 0x2000;
    CHECK(td::fence_queue(0, present_q, false) == td::FenceQ::Present);              // no render submit seen
    CHECK(td::fence_queue(present_q, present_q, true) == td::FenceQ::Present);      // renders and presents on one queue
    CHECK(td::fence_queue(render_q, present_q, true) == td::FenceQ::Render);        // renders on another queue: the fence goes there
    CHECK(td::fence_queue(render_q, present_q, false) == td::FenceQ::Unstamped);    // ... which the owner device cannot take
    // Review F7: render work on more than one queue in the frame (graphics then async compute): no single fence stands for it.
    CHECK(td::fence_queue(render_q, present_q, true, true) == td::FenceQ::Unstamped);
    CHECK(td::fence_queue(present_q, present_q, true, true) == td::FenceQ::Unstamped);
    CHECK(td::fence_queue(0, present_q, false, false) == td::FenceQ::Present);
    td::Stats st;
    st.on_render_q();
    st.on_render_q();
    st.on_other_queue();
    char buf[2048];
    REQUIRE(td::format_fields(buf, sizeof buf, &st) > 0);
    const std::string line(buf);
    CHECK(field(line, "td_render_q") == "2");
    CHECK(field(line, "td_other_queue") == "1");
    CHECK(field(line, "td_miss_a") == "0");  // an unstamped frame of another queue is not a miss
    CHECK(field(line, "td_miss_b") == "0");
}

TEST_CASE("pt poll: every present-thread wait slice is cut to the poll period under `always`, P8's rule otherwise") {
    constexpr u64 kSlice = 50 * kMs, kPoll = kMs;
    // P8 (`start`): cut only when a queued record needed polling when the wait began
    CHECK(pt_wait_slice_ns(false, false, kSlice, kPoll) == kSlice);
    CHECK(pt_wait_slice_ns(false, true, kSlice, kPoll) == kPoll);
    // `always`: a record queued during the wait (the next A frame, let through the depth bound by the last release) is looked at
    // within one poll period although nothing needed polling at the start
    CHECK(pt_wait_slice_ns(true, false, kSlice, kPoll) == kPoll);
    CHECK(pt_wait_slice_ns(true, true, kSlice, kPoll) == kPoll);
    // a slice already shorter than the poll period (the end of a bounded wait) stays as it is
    CHECK(pt_wait_slice_ns(true, false, kPoll / 2, kPoll) == kPoll / 2);
}
