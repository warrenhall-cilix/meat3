// Ruling 68 (RULING-68-design.md 68.1, section 11.1), package L: the per-submit token, the skeleton and its fingerprint
// (src/layer/mirror/afr_anchor_logic.h). The encodings are fixed: later packages store them in profiles.
#include <doctest/doctest.h>

#include <algorithm>
#include <random>
#include <set>
#include <string>
#include <unordered_set>
#include <vector>

#include "layer/mirror/afr_anchor_logic.h"

using namespace wdb::mirror::afr::anchor;

namespace {
const std::string kG = "2d:R8G8B8A8_UNORM:2560x1440x1:m1:l1:s1:u0x17:f0x0:t0";
const std::string kH = "2d:R16G16B16A16_SFLOAT:2560x1440x1:m1:l1:s1:u0x97:f0x0:t0";
const std::string kD = "2d:D32_SFLOAT:2560x1440x1:m1:l1:s1:u0x26:f0x0:t0";
uint32_t fnv_str(const std::string& s) { return fnv1a32(s.data(), s.size()); }
}  // namespace

TEST_CASE("anchor: FNV-1a 32 and 64 are the standard functions") {
    CHECK(fnv1a32("", 0) == 0x811c9dc5u);
    CHECK(fnv_str("a") == 0xe40c292cu);
    CHECK(fnv_str("foobar") == 0xbf9cf968u);
    CHECK(fnv1a64("", 0) == 0xcbf29ce484222325ull);
    CHECK(fnv1a64("a", 1) == 0xaf63dc4c8601ec8cull);
    CHECK(fnv1a64("foobar", 6) == 0x85944171f73967e8ull);
}

TEST_CASE("anchor: the token is FNV-1a over the sorted signatures, each followed by a newline") {
    std::vector<std::string> v{kH, kG};
    const Token t = token_of(v);
    const std::string enc = (kG < kH ? kG + "\n" + kH + "\n" : kH + "\n" + kG + "\n");
    CHECK(t == fnv_str(enc));
    CHECK(v[0] <= v[1]);  // sorted in place
    std::vector<std::string> none;
    CHECK(token_of(none) == kNoWrite);  // a submit that first-writes nothing: 00000000
    std::vector<std::string> one{kG};
    CHECK(token_of(one) == fnv_str(kG + "\n"));
    CHECK(token_of(one) != kNoWrite);
}

TEST_CASE("anchor: the token does not depend on creation order or ordinals; two images of one signature count twice") {
    // The same frame from shuffled creations: the images' keys and ordinals differ, their signatures do not.
    std::vector<std::string> a{kG, kG, kH, kD}, b{kD, kH, kG, kG};
    CHECK(token_of(a) == token_of(b));
    std::mt19937 rng(7);
    for (int i = 0; i < 20; ++i) {
        std::vector<std::string> c{kG, kG, kH, kD};
        std::shuffle(c.begin(), c.end(), rng);
        CHECK(token_of(c) == token_of(a));
    }
    std::vector<std::string> once{kG, kH, kD};
    CHECK(token_of(once) != token_of(a));  // one G-buffer image fewer: another token
}

TEST_CASE("anchor: the skeleton skips command-buffer-less submits and its fingerprint is the token sequence") {
    Skeleton s;
    std::vector<std::string> w1{kG, kD}, w0, w2{kH}, sem{kG};
    CHECK(s.add(3, w1));
    CHECK_FALSE(s.add(0, sem));  // semaphores only: skipped (Zink and vkd3d-proton have many)
    CHECK(s.add(1, w0));
    CHECK(s.add(2, w2));
    REQUIRE(s.submits() == 3);
    CHECK(s.tokens[1] == kNoWrite);
    CHECK(s.tokenless() == 1);
    CHECK(s.cbs_total() == 6);
    CHECK(s.cbs_max() == 3);
    CHECK(s.hash() == fp_hash(s.tokens.data(), s.tokens.size()));
    // fp_hash: FNV-1a 64 over the tokens as 4 little-endian bytes each.
    const Token t[2] = {0x01020304u, 0u};
    const unsigned char b[8] = {4, 3, 2, 1, 0, 0, 0, 0};
    CHECK(fp_hash(t, 2) == fnv1a64(b, 8));
    CHECK(fp_hash(nullptr, 0) == kFnv64Basis);
    // An order change of the submits is a different fingerprint (a moved boundary must show).
    Skeleton r;
    std::vector<std::string> x{kH}, y{kG, kD}, z;
    r.add(2, x);
    r.add(1, z);
    r.add(3, y);
    CHECK(r.hash() != s.hash());
    s.clear();
    CHECK(s.submits() == 0);
    CHECK(s.hash() == kFnv64Basis);
}

TEST_CASE("anchor: a skeleton longer than its bound is kept to its first entries and marked too_long") {
    Skeleton s;
    std::vector<std::string> w;
    for (size_t i = 0; i < Skeleton::kMaxSubmits + 5; ++i) CHECK(s.add(1, w));
    CHECK(s.submits() == Skeleton::kMaxSubmits);
    CHECK(s.too_long);
}

TEST_CASE("anchor: first writes are the images no earlier submit of the frame wrote, each once") {
    std::unordered_set<int> seen;
    const std::vector<int> s1{1, 2, 2, 3}, s2{3, 4, 1}, s3{};
    CHECK(first_writes(seen, s1) == std::vector<int>{1, 2, 3});
    CHECK(first_writes(seen, s2) == std::vector<int>{4});
    CHECK(first_writes(seen, s3).empty());
    seen.clear();  // the next frame
    CHECK(first_writes(seen, s2) == std::vector<int>{3, 4, 1});
}

TEST_CASE("anchor: stability per owner compares each frame with the previous frame of the same owner") {
    Stability st;
    // Alternating parity skeletons (A always 1, B always 2): both stable, although consecutive frames differ.
    CHECK(st.note(0, 1));  // first frame of an owner: a change
    CHECK(st.note(1, 2));
    for (int i = 0; i < 10; ++i) {
        CHECK_FALSE(st.note(0, 1));
        CHECK_FALSE(st.note(1, 2));
    }
    CHECK(st.stable_pm(0) == 1000);
    CHECK(st.stable_pm(1) == 1000);
    CHECK(st.note(0, 9));  // A deviates once
    CHECK(st.stable_pm(0) == 909);  // 10 of 11
    CHECK(st.frames[0] == 12);
    Stability empty;
    CHECK(empty.stable_pm(0) == 0);
}

TEST_CASE("anchor: the line rate: periodic every n events, a change line at most once per gap") {
    Rate r;
    r.every = 4;
    r.min_gap = 3;
    std::vector<uint64_t> per, chg;
    for (int i = 0; i < 12; ++i) {
        ++r.n;
        if (r.periodic()) per.push_back(r.n);
        else if (r.change_ok()) chg.push_back(r.n);  // a change every event
    }
    CHECK(per == std::vector<uint64_t>{4, 8, 12});
    CHECK(chg == std::vector<uint64_t>{1, 5, 9});
    CHECK(chg.size() + per.size() <= 12 / 3 + 12 / 4 + 1);
}

TEST_CASE("anchor: the median of a position histogram") {
    uint32_t h[8] = {};
    CHECK(hist_p50(h, 8) == -1);
    h[2] = 3;
    CHECK(hist_p50(h, 8) == 2);
    h[5] = 4;
    CHECK(hist_p50(h, 8) == 5);
    h[0] = 10;
    CHECK(hist_p50(h, 8) == 0);
}
