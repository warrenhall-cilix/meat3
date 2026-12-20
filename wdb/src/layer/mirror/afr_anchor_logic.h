// Ruling 68 (RULING-68-design.md, decision 68.1), the pure parts every later anchor package builds on: the per-submit token, the
// skeleton of a frame and its fingerprint. Package L (the game-session lines AFR_DEP_SKEL / AFR_DEP_JOBPOS / AFR_DEP_XQ /
// AFR_DEP_FIRSTW, docs/MIRROR_LOG_FORMAT.md) uses them to print what a game's frames look like before any anchor is built. No
// Vulkan calls, no layer state; unit-tested in tests/unit/test_afr_anchor_logic.cpp.
//
// Definitions (68.1, kept exactly; the byte encodings below are this header's and are fixed from now on: profiles store them):
// - The skeleton of a frame is the ordered list of the application's submits on the frame's present queue that carry at least one
//   command buffer. Submits without a command buffer (semaphores only) are skipped.
// - Each submit of the skeleton is named by a token: FNV-1a 32-bit over the sorted list of the signatures (afr_dep_profile.h
//   image_sig of the application's create info) of the images that submit writes FIRST in the frame (attachment writes with any
//   load operation, clears, copy / blit / resolve destinations). An image appears once per image, so two images of one signature
//   appear twice. Encoding: the signatures sorted bytewise, each followed by one 0x0a byte, hashed in that order. A submit that
//   first-writes nothing has token 0x00000000; a non-empty list whose hash is 0 gets 0x00000001 (so 0 always means "nothing").
// - The fingerprint of a skeleton is the sequence of its tokens; fp_hash is FNV-1a 64-bit over the tokens, each as 4 bytes
//   little-endian, in order (the empty skeleton: the 64-bit offset basis).
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace wdb::mirror::afr::anchor {

inline constexpr uint32_t kFnv32Basis = 2166136261u, kFnv32Prime = 16777619u;
inline constexpr uint64_t kFnv64Basis = 14695981039346656037ull, kFnv64Prime = 1099511628211ull;

inline uint32_t fnv1a32(const void* p, size_t n, uint32_t h = kFnv32Basis) {
    const auto* b = static_cast<const unsigned char*>(p);
    for (size_t i = 0; i < n; ++i) h = (h ^ b[i]) * kFnv32Prime;
    return h;
}
inline uint64_t fnv1a64(const void* p, size_t n, uint64_t h = kFnv64Basis) {
    const auto* b = static_cast<const unsigned char*>(p);
    for (size_t i = 0; i < n; ++i) h = (h ^ b[i]) * kFnv64Prime;
    return h;
}

using Token = uint32_t;
inline constexpr Token kNoWrite = 0;

// The token of one submit from the signatures of the images it writes first in the frame (any order; duplicates are kept: one
// entry per image). The vector is sorted in place.
inline Token token_of(std::vector<std::string>& sigs) {
    if (sigs.empty()) return kNoWrite;
    std::sort(sigs.begin(), sigs.end());
    uint32_t h = kFnv32Basis;
    for (const std::string& s : sigs) {
        h = fnv1a32(s.data(), s.size(), h);
        const unsigned char nl = 0x0a;
        h = fnv1a32(&nl, 1, h);
    }
    return h == kNoWrite ? 1u : h;
}

// The fingerprint hash of a skeleton (its tokens in order).
inline uint64_t fp_hash(const Token* t, size_t n) {
    uint64_t h = kFnv64Basis;
    for (size_t i = 0; i < n; ++i) {
        const unsigned char b[4] = {static_cast<unsigned char>(t[i]), static_cast<unsigned char>(t[i] >> 8), static_cast<unsigned char>(t[i] >> 16),
                                    static_cast<unsigned char>(t[i] >> 24)};
        h = fnv1a64(b, 4, h);
    }
    return h;
}

// One frame's skeleton as it is built, submit by submit, on the frame's present queue. kMaxSubmits bounds it: a longer frame is
// kept to its first kMaxSubmits entries and marked too_long (AFR_DEP_SKEL state=too_long), its fingerprint over those.
struct Skeleton {
    static constexpr size_t kMaxSubmits = 256;
    std::vector<Token> tokens;
    std::vector<uint32_t> cbs;  // command buffers per submit
    bool too_long = false;
    // A submit of the frame. ncb == 0 (only semaphores): not part of the skeleton, false. Else its token from the signatures of
    // the images it writes first (sorted in place), true.
    bool add(uint32_t ncb, std::vector<std::string>& first_sigs) {
        if (ncb == 0) return false;
        if (tokens.size() >= kMaxSubmits) {
            too_long = true;
            return true;
        }
        tokens.push_back(token_of(first_sigs));
        cbs.push_back(ncb);
        return true;
    }
    size_t submits() const { return tokens.size(); }
    uint32_t cbs_total() const {
        uint32_t s = 0;
        for (uint32_t c : cbs) s += c;
        return s;
    }
    uint32_t cbs_max() const {
        uint32_t m = 0;
        for (uint32_t c : cbs) m = std::max(m, c);
        return m;
    }
    uint32_t tokenless() const { return static_cast<uint32_t>(std::count(tokens.begin(), tokens.end(), kNoWrite)); }
    uint64_t hash() const { return fp_hash(tokens.data(), tokens.size()); }
    void clear() {
        tokens.clear();
        cbs.clear();
        too_long = false;
    }
};

// "First in the frame": the images a submit writes that no earlier submit of the frame wrote. seen holds the frame's written
// images so far (keys are opaque: the layer's wrappers); written: this submit's written images (repeats allowed). Returns the
// first-written ones, each once, in the order first met, and adds them to seen.
template <class Key, class Set>
std::vector<Key> first_writes(Set& seen, const std::vector<Key>& written) {
    std::vector<Key> out;
    for (const Key& k : written)
        if (seen.insert(k).second) out.push_back(k);
    return out;
}

// Fingerprint stability per owner (AFR_DEP_SKEL stable_pm, frames): each frame of an owner is compared with the previous frame of
// the same owner. change(): true when this frame's fingerprint differs from the previous one of its owner (the first frame of an
// owner counts as a change).
struct Stability {
    uint64_t last[2] = {0, 0};
    bool have[2] = {false, false};
    uint64_t frames[2] = {0, 0}, equal[2] = {0, 0};
    bool note(uint32_t owner, uint64_t fp) {
        owner &= 1u;
        ++frames[owner];
        const bool same = have[owner] && last[owner] == fp;
        if (same) ++equal[owner];
        last[owner] = fp;
        have[owner] = true;
        return !same;
    }
    // Permille of the owner's frames (after its first) equal to the previous frame of the owner.
    uint32_t stable_pm(uint32_t owner) const {
        owner &= 1u;
        const uint64_t n = frames[owner] > 1 ? frames[owner] - 1 : 0;
        return n ? static_cast<uint32_t>(equal[owner] * 1000 / n) : 0;
    }
};

// A bounded rate for the game-session lines: at most one line per `every` events, and a change line at most once per
// `min_gap` events (so a fingerprint that changes every frame prints a bounded number of lines).
struct Rate {
    uint64_t every = 256, min_gap = 64;
    uint64_t n = 0, last_change = 0;
    bool any_change = false;
    // periodic: the event count reached a multiple of `every` (the first event excluded).
    bool periodic() const { return n && every && n % every == 0; }
    // A change line is allowed now (and is then counted).
    bool change_ok() {
        if (any_change && n - last_change < min_gap) return false;
        any_change = true;
        last_change = n;
        return true;
    }
};

// The median of a small histogram of positions (FIRSTW p50); -1 when empty.
inline int32_t hist_p50(const uint32_t* h, size_t n) {
    uint64_t tot = 0;
    for (size_t i = 0; i < n; ++i) tot += h[i];
    if (!tot) return -1;
    uint64_t acc = 0;
    for (size_t i = 0; i < n; ++i) {
        acc += h[i];
        if (acc * 2 >= tot) return static_cast<int32_t>(i);
    }
    return static_cast<int32_t>(n - 1);
}

}  // namespace wdb::mirror::afr::anchor
