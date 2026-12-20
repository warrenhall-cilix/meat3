// AFR: the learning run (DECISIONS ruling 63, docs/AFR.md 17.14), pure logic. With WDB_AFR_EXEC=both, WDB_AFR_VERIFY=1 and
// WDB_AFR_LEARN=1 the layer spoils one candidate image (or a group of them) on device B before each frame, compares B's finished
// frame with A's, and writes what it found as a dependency profile (WDB_AFR_PROFILE) for owner mode. This header holds the parts
// that need no Vulkan: the knobs, which images can be spoiled and how, the noise floor and the judgement, the search schedule
// (one at a time or halving groups) and the profile text. Unit tests: tests/unit/test_afr_learn_logic.cpp. The runtime is in
// afr_depsync.cpp (learn_present, learn_sample).
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace wdb::mirror::afr::learn {

// ---- knobs ------------------------------------------------------------------------------------------------------------------
struct Knobs {
    bool on = false;          // WDB_AFR_LEARN=1
    uint32_t frames = 30;     // WDB_AFR_LEARN_FRAMES: frames a trial spoils and compares (each one a compared frame)
    uint32_t group = 8;       // WDB_AFR_LEARN_GROUP: candidates spoiled together at first (1: one at a time); halved on a difference
    uint32_t settle = 6;      // WDB_AFR_LEARN_SETTLE: frames after a trial's repair before the next trial starts
    uint32_t baseline = 30;   // WDB_AFR_LEARN_BASELINE: compared frames with nothing spoiled, before the first trial
    std::string out;          // WDB_AFR_LEARN_OUT: the profile file ("" = <WDB_LOG_DIR or .>/wdb-learned-<process>-<pid>.profile)
    // Ruling 64: an image judged uncertain is tried again alone, `repeats` times, each a control trial and a spoiled trial of
    // `retry_frames` compared frames (0 repeats: off, the old behaviour). Ruling 65: a needed image with more than one mip level or
    // array layer is learned level by level (levels=false: off).
    uint32_t repeats = 3;        // WDB_AFR_LEARN_REPEATS (0-9)
    uint32_t retry_frames = 90;  // WDB_AFR_LEARN_RETRY_FRAMES (8-2000)
    bool levels = true;          // WDB_AFR_LEARN_LEVELS (1 | 0)
    bool tiles = true;           // WDB_AFR_LEARN_TILES (1 | 0): measurement D, the share of 64x64 tiles a needed image changes per write
};
// "<n>" in [lo, hi]; false for anything else (the caller keeps the default and warns).
inline bool parse_count(const char* s, uint32_t lo, uint32_t hi, uint32_t* out) {
    if (!s || !*s) return false;
    char* e = nullptr;
    const unsigned long v = std::strtoul(s, &e, 10);
    if (*e || v < lo || v > hi || s[0] == '-' || s[0] == '+') return false;
    *out = static_cast<uint32_t>(v);
    return true;
}

// ---- what can be spoiled, and how ---------------------------------------------------------------------------------------------
enum class Spoil : uint8_t { Float, Uint, Sint, Depth, Stencil, DepthStencil, No };
struct SpoilKind {
    Spoil k = Spoil::No;
    const char* why = "";  // when No: compressed | multiplanar | multisampled | sparse | unknown_format
};
// fmt: the VkFormat name without "VK_FORMAT_" (or ""), flags: VkImageCreateFlags, samples: VkSampleCountFlagBits.
inline SpoilKind spoil_kind(std::string_view fmt, uint32_t flags, uint32_t samples) {
    SpoilKind s;
    if (samples > 1) return s.why = "multisampled", s;
    if (flags & 0x1u) return s.why = "sparse", s;  // VK_IMAGE_CREATE_SPARSE_BINDING_BIT: pages may be unbound
    if (fmt.empty() || fmt == "UNDEFINED") return s.why = "unknown_format", s;
    if (fmt.find("BLOCK") != std::string_view::npos) return s.why = "compressed", s;
    if (fmt.find("PLANE") != std::string_view::npos || fmt.find("422") != std::string_view::npos || fmt.find("420") != std::string_view::npos ||
        fmt.find("444") != std::string_view::npos)
        return s.why = "multiplanar", s;
    if (fmt == "S8_UINT") return s.k = Spoil::Stencil, s;
    if (fmt == "D16_UNORM" || fmt == "X8_D24_UNORM_PACK32" || fmt == "D32_SFLOAT") return s.k = Spoil::Depth, s;
    if (fmt == "D16_UNORM_S8_UINT" || fmt == "D24_UNORM_S8_UINT" || fmt == "D32_SFLOAT_S8_UINT") return s.k = Spoil::DepthStencil, s;
    if (fmt.find("UINT") != std::string_view::npos) return s.k = Spoil::Uint, s;
    if (fmt.find("SINT") != std::string_view::npos) return s.k = Spoil::Sint, s;
    return s.k = Spoil::Float, s;
}
inline const char* to_string(Spoil k) {
    switch (k) {
        case Spoil::Float: return "float";
        case Spoil::Uint: return "uint";
        case Spoil::Sint: return "sint";
        case Spoil::Depth: return "depth";
        case Spoil::Stencil: return "stencil";
        case Spoil::DepthStencil: return "depth_stencil";
        case Spoil::No: break;
    }
    return "no";
}
// The fill: values no game is expected to hold in a whole image (an odd, uniform colour; integer formats a 0x5A pattern).
inline constexpr float kSpoilFloat[4] = {0.734375f, 0.109375f, 0.96875f, 0.296875f};
inline constexpr uint32_t kSpoilUint[4] = {0x5A5A5A5Au, 0x0000A5A5u, 0x5Au, 0x3Cu};
inline constexpr float kSpoilDepth = 0.3671875f;
inline constexpr uint32_t kSpoilStencil = 0x5Au;

// ---- judging a frame ----------------------------------------------------------------------------------------------------------
// One compared frame (B's against A's): bytes equal, or how many texels differ and by how much (0..255 scale).
struct Sample {
    uint64_t frame = 0;
    bool exact = true;
    bool measured = true;  // false: the bytes differ but the format is not decoded (diff_px / max_delta unknown)
    uint64_t px = 0, diff_px = 0;
    uint32_t max_delta = 0;
};
// The noise floor: the comparison with nothing spoiled. exact: every such frame was bit-equal (the yardstick is then exactness).
struct Floor {
    uint32_t n = 0;
    bool exact = true;
    bool measured = true;  // every differing frame was measured
    uint64_t diff_px = 0;   // the most differing texels in one frame
    uint32_t max_delta = 0;  // the largest channel difference seen
    uint64_t px = 0;
};
inline void add_floor(Floor& f, const Sample& s) {
    ++f.n;
    f.px = std::max(f.px, s.px);
    if (s.exact) return;
    f.exact = false;
    if (!s.measured) f.measured = false;
    f.diff_px = std::max(f.diff_px, s.diff_px);
    f.max_delta = std::max(f.max_delta, s.max_delta);
}
// How one frame of a trial stands against the floor.
enum class Cmp : uint8_t { Within, Above, Uncertain };
// Exact floor: any difference is above it. A noisy floor: within when neither the differing texels nor the largest difference
// exceed what the unspoiled frames showed; clearly above when the differing texels exceed twice the floor's plus 0.1 % of the
// frame (a spoiled image that reaches the picture changes whole areas, noise does not double); anything between, or a
// difference that could not be measured, is uncertain (counted as needed).
inline Cmp compare(const Floor& f, const Sample& s) {
    if (s.exact) return Cmp::Within;
    if (f.exact) return Cmp::Above;
    if (!s.measured || !f.measured) return Cmp::Uncertain;
    if (s.diff_px <= f.diff_px && s.max_delta <= f.max_delta) return Cmp::Within;
    const uint64_t px = s.px ? s.px : f.px;
    if (s.diff_px > 2 * f.diff_px + px / 1000) return Cmp::Above;
    return Cmp::Uncertain;
}
enum class Verdict : uint8_t { NotNeeded, Needed, Uncertain };
inline const char* to_string(Verdict v) { return v == Verdict::NotNeeded ? "not_needed" : v == Verdict::Needed ? "needed" : "uncertain"; }
struct Judgement {
    Verdict v = Verdict::Uncertain;
    uint32_t frames = 0, differ = 0, above = 0, uncertain = 0;
    uint64_t max_diff_px = 0;
    uint32_t max_delta = 0;
    const char* why = "";  // above_floor | uncertain | too_few_frames | equal | within_floor
};
// A trial's frames against the floor. min_frames: fewer compared frames than this is uncertain.
inline Judgement judge(const Floor& f, const std::vector<Sample>& s, uint32_t min_frames) {
    Judgement j;
    for (const Sample& x : s) {
        ++j.frames;
        if (!x.exact) {
            ++j.differ;
            j.max_diff_px = std::max(j.max_diff_px, x.diff_px);
            j.max_delta = std::max(j.max_delta, x.max_delta);
        }
        switch (compare(f, x)) {
            case Cmp::Above: ++j.above; break;
            case Cmp::Uncertain: ++j.uncertain; break;
            case Cmp::Within: break;
        }
    }
    if (j.above) return j.v = Verdict::Needed, j.why = "above_floor", j;
    if (j.uncertain) return j.v = Verdict::Uncertain, j.why = "uncertain", j;
    if (j.frames < min_frames) return j.v = Verdict::Uncertain, j.why = "too_few_frames", j;
    j.v = Verdict::NotNeeded;
    j.why = j.differ ? "within_floor" : "equal";
    return j;
}

// W12-F1: a search or level trial judged against the baseline's floor (`base`) and the floor raised by control trials whose frames
// differed (`raised`, which holds `base`). A trial is not needed only when it is so against both: one that is within only the raised
// floor is uncertain (why=within_control_floor), so a single image is retried against the control nearest to it (judge_sets) and a
// group is split, instead of being written policy=discard because one control, in another scene, differed by more. With no control
// that differed the two floors are the same and this is judge().
inline Judgement judge_trial(const Floor& base, const Floor& raised, const std::vector<Sample>& s, uint32_t min_frames) {
    Judgement j = judge(raised, s, min_frames);
    if (j.v != Verdict::NotNeeded || judge(base, s, min_frames).v == Verdict::NotNeeded) return j;
    j.v = Verdict::Uncertain;
    j.why = "within_control_floor";
    return j;
}

// ---- ruling 64: an uncertain image tried again, judged against control trials of the same length ----------------------------------
// The square root of a finite x > 0 without libm (the layer must not link it: scripts/check-abi.sh; std::sqrt keeps a call to sqrt for
// errno). Starts from half the exponent, then Newton steps until they stop changing the value (quadratic: six or seven steps).
inline double sqrt_pos(double x) {
    if (!(x > 0.0) || x != x || x > 1.7976931348623157e308) return 0.0;
    uint64_t b;
    std::memcpy(&b, &x, sizeof b);
    b = (b >> 1) + (0x3ff0000000000000ULL >> 1);
    double y;
    std::memcpy(&y, &b, sizeof y);
    for (int i = 0; i < 64; ++i) {
        const double n = 0.5 * (y + x / y);
        if (i > 0 && n >= y) break;  // from the second step on y >= sqrt(x) and falls; a step that does not fall is the last bit
        y = n;
    }
    return y;
}
// The one-sided Mann-Whitney statistic (normal approximation, ties corrected) that the values of `a` tend to be larger than those of
// `b`; 0 when either is empty or every value is equal.
inline double mw_z(const std::vector<uint64_t>& a, const std::vector<uint64_t>& b) {
    const size_t na = a.size(), nb = b.size(), n = na + nb;
    if (!na || !nb) return 0.0;
    std::vector<std::pair<uint64_t, uint8_t>> v;
    v.reserve(n);
    for (uint64_t x : a) v.emplace_back(x, 0);
    for (uint64_t x : b) v.emplace_back(x, 1);
    std::sort(v.begin(), v.end());
    double ra = 0.0, ties = 0.0;
    for (size_t i = 0; i < n;) {
        size_t j = i;
        while (j < n && v[j].first == v[i].first) ++j;
        const double rank = (static_cast<double>(i) + static_cast<double>(j) + 1.0) / 2.0;  // mean of ranks i+1 .. j
        for (size_t k = i; k < j; ++k)
            if (v[k].second == 0) ra += rank;
        const double t = static_cast<double>(j - i);
        ties += t * t * t - t;
        i = j;
    }
    const double dna = static_cast<double>(na), dnb = static_cast<double>(nb), dn = static_cast<double>(n);
    const double u = ra - dna * (dna + 1.0) / 2.0;
    const double var = dna * dnb / 12.0 * ((dn + 1.0) - ties / (dn * (dn - 1.0)));
    if (var <= 0.0) return 0.0;
    return (u - dna * dnb / 2.0) / sqrt_pos(var);
}
inline constexpr double kRetryZ = 3.0;  // one-sided, about p = 0.0013
struct SetJudgement {
    Verdict v = Verdict::Uncertain;
    double z = 0.0;
    uint32_t n_spoiled = 0, n_control = 0, differ_spoiled = 0, differ_control = 0;
    uint64_t max_px_spoiled = 0, max_px_control = 0;
    uint32_t max_delta_spoiled = 0, max_delta_control = 0;
    const char* why = "";  // equal | above_exact | larger_delta | more_texels | like_control | unmeasured | too_few_frames
};
// One repeat: B's frames with the image spoiled against B's frames of the control trial just before (nothing spoiled), both after a
// full repair. Needed when the spoiled frames differ where nothing ever differs (an exact control and an exact floor), when they
// show a larger difference than any frame with nothing spoiled (control or floor), or when they differ in more texels than the
// control's frames do (Mann-Whitney over the per-frame counts of differing texels, z >= kRetryZ). Not needed when the spoiled
// frames are no different from the control's. A difference that could not be measured, or too few frames, is uncertain.
inline SetJudgement judge_sets(const Floor& f, const std::vector<Sample>& spoiled, const std::vector<Sample>& control, uint32_t min_frames) {
    SetJudgement j;
    std::vector<uint64_t> a, b;
    bool unmeasured = false;
    for (const Sample& x : spoiled) {
        ++j.n_spoiled;
        a.push_back(x.exact ? 0 : x.diff_px);
        if (x.exact) continue;
        ++j.differ_spoiled;
        unmeasured |= !x.measured;
        j.max_px_spoiled = std::max(j.max_px_spoiled, x.diff_px);
        j.max_delta_spoiled = std::max(j.max_delta_spoiled, x.max_delta);
    }
    for (const Sample& x : control) {
        ++j.n_control;
        b.push_back(x.exact ? 0 : x.diff_px);
        if (x.exact) continue;
        ++j.differ_control;
        unmeasured |= !x.measured;
        j.max_px_control = std::max(j.max_px_control, x.diff_px);
        j.max_delta_control = std::max(j.max_delta_control, x.max_delta);
    }
    j.z = mw_z(a, b);
    if (j.n_spoiled < min_frames || j.n_control < min_frames) return j.v = Verdict::Uncertain, j.why = "too_few_frames", j;
    if (!j.differ_spoiled) return j.v = Verdict::NotNeeded, j.why = "equal", j;
    if (unmeasured) return j.v = Verdict::Uncertain, j.why = "unmeasured", j;
    if (!j.differ_control && f.exact) return j.v = Verdict::Needed, j.why = "above_exact", j;
    if (j.max_delta_spoiled > std::max(j.max_delta_control, f.max_delta)) return j.v = Verdict::Needed, j.why = "larger_delta", j;
    if (j.z >= kRetryZ) return j.v = Verdict::Needed, j.why = "more_texels", j;
    j.v = Verdict::NotNeeded;
    j.why = "like_control";
    return j;
}
// The repeats together: needed or not needed when they all agree; uncertain when they disagree (or one was uncertain).
inline Verdict settle(const std::vector<Verdict>& reps) {
    if (reps.empty()) return Verdict::Uncertain;
    for (Verdict v : reps)
        if (v != reps.front()) return Verdict::Uncertain;
    return reps.front();
}

// ---- ruling 65: levels and layers --------------------------------------------------------------------------------------------------
// "0", "0-3", "0,2,5-7" for sorted, distinct indices (the profile's need_mips= / need_layers= syntax); "*" for none given.
inline std::string ranges_text(std::vector<uint32_t> idx) {
    if (idx.empty()) return "*";
    std::sort(idx.begin(), idx.end());
    idx.erase(std::unique(idx.begin(), idx.end()), idx.end());
    std::string o;
    for (size_t i = 0; i < idx.size();) {
        size_t j = i;
        while (j + 1 < idx.size() && idx[j + 1] == idx[j] + 1) ++j;
        if (!o.empty()) o += ',';
        o += std::to_string(idx[i]);
        if (j > i) o += '-' + std::to_string(idx[j]);
        i = j + 1;
    }
    return o;
}

// ---- measurement D: how much of a needed image changes between consecutive writes --------------------------------------------------
// The share (per cent) of tile x tile texel tiles of the base level that differ at all between two read-backs of the same image.
// a, b: the base level, tightly packed rows of w texels of bpp bytes, `planes` planes of h rows each (array layers, 3D slices).
inline double tiles_changed_pct(const uint8_t* a, const uint8_t* b, uint32_t w, uint32_t h, uint32_t planes, uint32_t bpp, uint32_t tile = 64) {
    if (!a || !b || !w || !h || !planes || !bpp || !tile) return 0.0;
    const uint32_t tx = (w + tile - 1) / tile, ty = (h + tile - 1) / tile;
    const size_t row = size_t{w} * bpp;
    uint64_t total = 0, changed = 0;
    for (uint32_t p = 0; p < planes; ++p)
        for (uint32_t y0 = 0; y0 < ty; ++y0)
            for (uint32_t x0 = 0; x0 < tx; ++x0) {
                ++total;
                const uint32_t ye = std::min(h, (y0 + 1) * tile);
                const size_t xb = size_t{x0} * tile * bpp, xn = size_t{std::min(w, (x0 + 1) * tile) - x0 * tile} * bpp;
                for (uint32_t y = y0 * tile; y < ye; ++y) {
                    const size_t off = (size_t{p} * h + y) * row + xb;
                    if (std::memcmp(a + off, b + off, xn) != 0) {
                        ++changed;
                        break;
                    }
                }
            }
    return total ? 100.0 * static_cast<double>(changed) / static_cast<double>(total) : 0.0;
}
// "min/median/max" of the samples, one decimal ("-" without any).
inline std::string pct_summary(std::vector<double> v) {
    if (v.empty()) return "-";
    std::sort(v.begin(), v.end());
    char b[64];
    std::snprintf(b, sizeof b, "%.1f/%.1f/%.1f", v.front(), v[v.size() / 2], v.back());
    return b;
}

// ---- the search: one at a time, or halving groups -------------------------------------------------------------------------------
// Candidates are indices (the caller's table). A group whose spoiling changes nothing clears every member; one that changes the
// frame is split in two halves, each tried again, down to single images. A member that could not be spoiled during the trial is
// not judged by it: it goes back to the pending list (twice at most; then it is not learnable).
enum class State : uint8_t { Pending, Testing, NotNeeded, Needed, Uncertain, NotLearnable };
inline const char* to_string(State s) {
    switch (s) {
        case State::Pending: return "untested";
        case State::Testing: return "testing";
        case State::NotNeeded: return "not_needed";
        case State::Needed: return "needed";
        case State::Uncertain: return "uncertain";
        case State::NotLearnable: return "not_learnable";
    }
    return "?";
}
inline bool decided(State s) { return s == State::NotNeeded || s == State::Needed || s == State::Uncertain || s == State::NotLearnable; }
// In the profile: needed and uncertain are synchronised (policy=transfer), not needed is left out (policy=discard), the rest is
// not written (the cautious rule decides in owner mode).
inline bool synchronise(State s) { return s == State::Needed || s == State::Uncertain; }

class Search {
public:
    explicit Search(uint32_t group = 8) : group_(std::max(1u, group)) {}
    // A new candidate (index i into the caller's table).
    void add(uint32_t i) {
        grow(i);
        if (st_[i] != State::Pending) return;
        pending_.push_back(i);
    }
    void not_learnable(uint32_t i) {
        grow(i);
        st_[i] = State::NotLearnable;
        drop_pending(i);
    }
    // The next group to try (empty: nothing to try). Split halves first, then up to `group` new candidates.
    std::vector<uint32_t> next() {
        std::vector<uint32_t> g;
        if (!split_.empty()) {
            g = std::move(split_.front());
            split_.pop_front();
        } else {
            while (!pending_.empty() && g.size() < group_) {
                g.push_back(pending_.front());
                pending_.pop_front();
            }
        }
        for (uint32_t i : g) st_[i] = State::Testing;
        return g;
    }
    // The trial of group g is judged. spoiled[k]: member g[k] was spoiled at least once. b_failed: B failed during the trial
    // (every member is needed). W12-F2: when both halves of a group that was judged needed or uncertain come back not needed
    // (two images that cover for each other, or a difference that needs both stale), their members are uncertain, not not needed
    // (policy=transfer evidence=uncertain); take_reopened() names them.
    void result(const std::vector<uint32_t>& g, const std::vector<bool>& spoiled, Verdict v, bool b_failed = false) {
        int32_t pair = -1;
        if (!g.empty() && g[0] < pair_of_.size()) pair = pair_of_[g[0]];
        for (uint32_t i : g)
            if (i < pair_of_.size()) pair_of_[i] = -1;
        bool cleared = !b_failed;  // this half's tried members all came back not needed
        result_inner(g, spoiled, v, b_failed, &cleared);
        if (pair < 0 || static_cast<size_t>(pair) >= pairs_.size()) return;
        Pair& p = pairs_[static_cast<size_t>(pair)];
        if (!cleared) p.kept = true;
        if (p.left && --p.left == 0 && !p.kept)
            for (uint32_t i : p.members)
                if (st_[i] == State::NotNeeded) st_[i] = State::Uncertain, reopened_.push_back(i);
    }
    std::vector<uint32_t> take_reopened() { return std::exchange(reopened_, {}); }
    State state(uint32_t i) const { return i < st_.size() ? st_[i] : State::Pending; }

private:
    void result_inner(const std::vector<uint32_t>& g, const std::vector<bool>& spoiled, Verdict v, bool b_failed, bool* cleared) {
        std::vector<uint32_t> tried;
        for (size_t k = 0; k < g.size(); ++k) {
            const uint32_t i = g[k];
            if (b_failed) {
                st_[i] = State::Needed;
                continue;
            }
            if (k < spoiled.size() && spoiled[k]) {
                tried.push_back(i);
            } else {
                grow(i);
                if (++strikes_[i] >= 2) st_[i] = State::NotLearnable;
                else st_[i] = State::Pending, pending_.push_back(i);
            }
        }
        if (b_failed || tried.empty()) {
            *cleared = false;
            return;
        }
        if (v == Verdict::NotNeeded) {
            for (uint32_t i : tried) st_[i] = State::NotNeeded;
            return;
        }
        *cleared = false;
        if (tried.size() == 1) {
            st_[tried[0]] = v == Verdict::Needed ? State::Needed : State::Uncertain;
            return;
        }
        const size_t h = tried.size() / 2;
        split_.emplace_front(tried.begin() + static_cast<std::ptrdiff_t>(h), tried.end());
        split_.emplace_front(tried.begin(), tried.begin() + static_cast<std::ptrdiff_t>(h));
        for (uint32_t i : tried) st_[i] = State::Pending;
        pairs_.push_back(Pair{2, false, tried});
        for (uint32_t i : tried) pair_of_[i] = static_cast<int32_t>(pairs_.size() - 1);
    }

public:
    // Ruling 64: the retries' final answer for one image (it was decided uncertain by a trial of its own).
    void decide(uint32_t i, State s) {
        grow(i);
        st_[i] = s;
    }
    bool idle() const { return pending_.empty() && split_.empty(); }
    size_t size() const { return st_.size(); }
    uint32_t count(State s) const {
        uint32_t n = 0;
        for (State x : st_) n += x == s ? 1 : 0;
        return n;
    }

private:
    void grow(uint32_t i) {
        if (i >= st_.size()) st_.resize(i + 1, State::Pending), strikes_.resize(i + 1, 0), pair_of_.resize(i + 1, -1);
    }
    void drop_pending(uint32_t i) { pending_.erase(std::remove(pending_.begin(), pending_.end(), i), pending_.end()); }
    struct Pair {
        uint8_t left = 2;  // halves not yet judged
        bool kept = false;  // a half kept something (needed, uncertain, split again, B failed, never spoiled)
        std::vector<uint32_t> members;
    };
    std::vector<Pair> pairs_;
    std::vector<int32_t> pair_of_;  // the pair a member's current half belongs to (-1: none)
    std::vector<uint32_t> reopened_;
    uint32_t group_;
    std::vector<State> st_;
    std::vector<uint8_t> strikes_;
    std::deque<uint32_t> pending_;
    std::deque<std::vector<uint32_t>> split_;
};

// ---- the profile ------------------------------------------------------------------------------------------------------------------
// One learned image. sig / ord: the profile's key (afr_dep_profile.h image_sig, the creation ordinal per signature).
struct Learned {
    std::string sig;
    uint32_t ord = 0;
    State st = State::Pending;
    uint64_t bytes = 0;
    const char* why = "";  // not learnable: the reason; else the judgement's
    uint32_t frames = 0, differ = 0;
    uint64_t max_diff_px = 0;
    uint32_t max_delta = 0;
    uint32_t seen = 0, written = 0;  // presents the image was looked at during the run, and those after which it had been written
    // Ruling 64: the retries (repeats judged needed / not needed / uncertain); ruling 65: the needed levels and layers, as the profile
    // writes them ("" or "*": all). levels_why: why the image stayed whole when it has several (e.g. "levels_inconsistent").
    uint32_t rep_needed = 0, rep_not = 0, rep_uncertain = 0;
    bool retried = false;
    std::string need_mips, need_layers;
    const char* levels_why = "";
    uint64_t sub_bytes = 0;  // W12-F4: the slot size of the needed levels and layers only (0: the whole image, `bytes`)
    std::string tiles;  // measurement D: tiles_changed_pct as min/median/max over the samples ("" or "-": none)
};
inline bool subset(const std::string& r) { return !r.empty() && r != "*"; }
// An image written in fewer than a quarter of the presents it was looked at (a texture rendered once at loading, a cache filled now and
// then). Spoiling it before a frame says nothing about the frames of owner mode that read the copy the other device never wrote,
// and keeping it synchronised costs one copy per write: the profile does not leave it out (the cautious rule decides, when=written).
inline bool rarely_written(const Learned& l) { return l.seen >= 8 && 4ull * l.written < l.seen; }
// The profile text (version 1 of afr_dep_profile.h): needed and uncertain images are policy=transfer when=written, not-needed
// images policy=discard; untested and not-learnable images are comments only (an image the profile does not name falls back to the
// cautious rule in owner mode). header: comment lines, each without the leading "# ". Rulings 64 / 65: an uncertain image's line
// says evidence=uncertain, a needed image's line names its needed levels and layers (need_mips= / need_layers=); such a line is
// followed by a plain policy=transfer line for the same image, which a reader that does not know those keys uses instead (it skips
// the first line as unknown_key; this reader matches the first line first).
inline std::string profile_text(const std::vector<Learned>& v, const std::vector<std::string>& header) {
    std::string o = "version 1\n";
    for (const std::string& h : header) o += "# " + h + "\n";
    char tail[256];
    for (const Learned& l : v) {
        std::snprintf(tail, sizeof tail, " # learned %s frames=%u differ=%u max_diff_px=%llu max_delta=%u bytes=%llu written=%u/%u%s%s", to_string(l.st), l.frames,
                      l.differ, static_cast<unsigned long long>(l.max_diff_px), l.max_delta, static_cast<unsigned long long>(l.bytes), l.written, l.seen,
                      *l.why ? " why=" : "", l.why);
        std::string extra;
        if (l.retried) extra += " retries=" + std::to_string(l.rep_needed) + "n/" + std::to_string(l.rep_not) + "nn/" + std::to_string(l.rep_uncertain) + "u";
        if (*l.levels_why) extra += std::string(" levels=") + l.levels_why;
        if (!l.tiles.empty() && l.tiles != "-") extra += " tiles_changed_pct=" + l.tiles;
        const std::string key = "sig=" + l.sig + " ord=" + std::to_string(l.ord);
        std::string keys;
        if (l.st == State::Uncertain) keys += " evidence=uncertain";
        if (l.st == State::Needed && subset(l.need_mips)) keys += " need_mips=" + l.need_mips;
        if (l.st == State::Needed && subset(l.need_layers)) keys += " need_layers=" + l.need_layers;
        if (synchronise(l.st) && !keys.empty()) {
            o += "image " + key + " policy=transfer when=written" + keys + tail + extra + "\n";
            o += "image " + key + " policy=transfer when=written # the same image for a reader without" + keys + ": transfer it whole\n";
        } else if (synchronise(l.st)) o += "image " + key + " policy=transfer when=written" + tail + extra + "\n";
        else if (l.st == State::NotNeeded && rarely_written(l)) o += "# rarely written, not_needed image " + key + tail + " (not written: the cautious rule decides)\n";
        else if (l.st == State::NotNeeded) o += "image " + key + " policy=discard" + tail + "\n";
        else o += "# " + std::string(to_string(l.st)) + " image " + key + tail + " (not written: the cautious rule decides)\n";
    }
    return o;
}

}  // namespace wdb::mirror::afr::learn
