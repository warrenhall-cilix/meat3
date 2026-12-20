// Pure helpers for wdb_smoke (no Vulkan, no OS calls) so they can be unit-tested natively: the CPU reference
// functions the GPU results are checked against, the mismatch log, scenario selection and result formatting.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace smoke {

// ---- CPU references ---------------------------------------------------------------------------

// Reference for shaders/smoke_xform.comp (and smoke_bda.comp with k = 3).
inline uint32_t xform(uint32_t a, uint32_t i, uint32_t k, uint32_t bias = 0) { return ((a * k + i) ^ (a >> 5)) + bias; }

// Deterministic input words for (seed, stream).
inline uint32_t input_word(uint64_t seed, uint32_t stream, uint64_t idx) {
    uint64_t z = seed * 0x9e3779b97f4a7c15ULL + stream * 0xd1b54a32d192ed03ULL + idx * 0x94d049bb133111ebULL + 1;
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return static_cast<uint32_t>((z ^ (z >> 31)) >> 8);
}

// RGBA8 packed as the little-endian word of the R8G8B8A8 bytes (R in the low byte).
constexpr uint32_t pack_rgba8(uint32_t r, uint32_t g, uint32_t b, uint32_t a) { return r | (g << 8) | (b << 16) | (a << 24); }

struct Rect {
    int x0, y0, x1, y1;  // pixels, [x0,x1) x [y0,y1)
};

// NDC corners (x0, y0, x1, y1) of a pixel rectangle on a w x h target (Vulkan: y down, -1 = top edge).
inline void rect_to_ndc(const Rect& r, int w, int h, float out[4]) {
    out[0] = 2.0f * static_cast<float>(r.x0) / static_cast<float>(w) - 1.0f;
    out[1] = 2.0f * static_cast<float>(r.y0) / static_cast<float>(h) - 1.0f;
    out[2] = 2.0f * static_cast<float>(r.x1) / static_cast<float>(w) - 1.0f;
    out[3] = 2.0f * static_cast<float>(r.y1) / static_cast<float>(h) - 1.0f;
}

// Paints a rectangle (clipped to the image) into a row-major w*h image.
inline void paint_rect(std::vector<uint32_t>& img, int w, int h, const Rect& r, uint32_t colour) {
    for (int y = r.y0; y < r.y1; ++y)
        for (int x = r.x0; x < r.x1; ++x)
            if (x >= 0 && y >= 0 && x < w && y < h) img[static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)] = colour;
}

// Expected image after clearing to `bg` and drawing the rectangle in `fg` (row-major, w*h words).
inline std::vector<uint32_t> ref_rect_image(int w, int h, const Rect& r, uint32_t bg, uint32_t fg) {
    std::vector<uint32_t> img(static_cast<size_t>(w) * static_cast<size_t>(h), bg);
    paint_rect(img, w, h, r, fg);
    return img;
}

// Per-channel comparison with a tolerance (a driver may round a UNORM clear value differently).
inline bool rgba8_close(uint32_t a, uint32_t b, int tol) {
    for (int s = 0; s < 32; s += 8) {
        const int d = static_cast<int>((a >> s) & 0xff) - static_cast<int>((b >> s) & 0xff);
        if (d > tol || d < -tol) return false;
    }
    return true;
}

// True when every timestamp is >= its predecessor after masking to the queue's valid bits.
inline bool timestamps_monotonic(const std::vector<uint64_t>& t, uint32_t valid_bits) {
    const uint64_t mask = valid_bits >= 64 ? ~0ull : ((1ull << valid_bits) - 1);
    for (size_t i = 1; i < t.size(); ++i)
        if ((t[i] & mask) < (t[i - 1] & mask)) return false;
    return true;
}

// The ordering the specification guarantees for timestamps written by one command buffer, in recording order.
// vkCmdWriteTimestamp's first synchronization scope is the earlier commands limited to its stage, and the write may
// happen at any logically later stage. BOTTOM_OF_PIPE in a first scope means ALL_COMMANDS, so such a timestamp is
// written after everything recorded before it, earlier timestamp writes included: it must be >= every earlier value.
// TOP_OF_PIPE in a first scope means NONE: that timestamp waits for nothing, and a GPU that writes it as soon as the
// command processor reaches it (RADV) can return a value below an earlier BOTTOM_OF_PIPE timestamp that waited for
// a render pass to drain. `waits_for_prior[i]` is true for timestamps whose first scope is ALL_COMMANDS.
// Returns the index of the first timestamp that is below an earlier one it must follow, or -1.
inline int timestamps_order_violation(const std::vector<uint64_t>& t, const std::vector<bool>& waits_for_prior, uint32_t valid_bits) {
    const uint64_t mask = valid_bits >= 64 ? ~0ull : ((1ull << valid_bits) - 1);
    uint64_t max_before = 0;
    for (size_t i = 0; i < t.size(); ++i) {
        const uint64_t v = t[i] & mask;
        if (i > 0 && i < waits_for_prior.size() && waits_for_prior[i] && v < max_before) return static_cast<int>(i);
        if (i == 0 || v > max_before) max_before = v;
    }
    return -1;
}

// Rounds `v` up to a multiple of `a` (a == 0 -> v).
inline uint64_t align_up(uint64_t v, uint64_t a) { return a ? (v + a - 1) / a * a : v; }

// ---- mt_submit --------------------------------------------------------------------------------

// Queue used by thread t: phase 0 puts every thread on queue 0 (contention on one queue), phase 1 spreads them
// round-robin over the n queues.
inline uint32_t mt_submit_queue(uint32_t phase, uint32_t t, uint32_t nqueues) { return phase == 0 || nqueues == 0 ? 0 : t % nqueues; }

// How iteration `iter` is submitted and waited for; rotates so each queue sees every path from several threads.
enum class SubmitPath { Fence, Timeline, Submit2 };
inline SubmitPath mt_submit_path(uint32_t iter, bool timeline, bool sync2) {
    switch (iter % 3) {
        case 1: return timeline ? SubmitPath::Timeline : SubmitPath::Fence;
        case 2: return sync2 ? SubmitPath::Submit2 : SubmitPath::Fence;
        default: return SubmitPath::Fence;
    }
}

// Transform constant for (thread, iteration): distinct per pair and odd.
inline uint32_t mt_submit_k(uint32_t t, uint32_t iter) { return 3u + 2u * (t * 1000u + iter); }

// ---- afr_clear / afr_draw / afr_inflight ---------------------------------------------------------------------

struct AfrRgb {
    uint8_t r, g, b;
};

// Clear colour of application frame k (stored byte values, alpha is always 255): a pure function of k, so the layer log
// and the scenario agree without talking to each other. Consecutive frames differ in every channel.
inline AfrRgb afr_clear_rgb(uint32_t k) {
    return {static_cast<uint8_t>(k * 37u + 16u), static_cast<uint8_t>(k * 91u + 64u), static_cast<uint8_t>(k * 53u + 200u)};
}

// The centred quad of afr_draw: differs from the clear colour in every channel.
inline AfrRgb afr_quad_rgb(uint32_t k) {
    const AfrRgb c = afr_clear_rgb(k);
    return {static_cast<uint8_t>(c.r + 128u), static_cast<uint8_t>(c.g + 85u), static_cast<uint8_t>(c.b + 171u)};
}

// The linear clear / shader value that makes a UNORM (srgb = false) or SRGB (srgb = true) 8-bit target store `byte`.
inline float afr_linear_value(uint8_t byte, bool srgb) {
    const double s = static_cast<double>(byte) / 255.0;
    if (!srgb) return static_cast<float>(s);
    return static_cast<float>(s <= 0.04045 ? s / 12.92 : std::pow((s + 0.055) / 1.055, 2.4));
}

// The four bytes of a texel in memory order for B8G8R8A8 (bgra) or R8G8B8A8, as 8 lower-case hex digits ("AFR_EXPECT" px0 / pxc).
inline std::string afr_texel_hex(const AfrRgb& c, bool bgra) {
    const uint8_t b[4] = {bgra ? c.b : c.r, c.g, bgra ? c.r : c.b, 255};
    char s[9];
    std::snprintf(s, sizeof s, "%02x%02x%02x%02x", b[0], b[1], b[2], b[3]);
    return s;
}

// The same four bytes as the little-endian word a host read of the texel gives.
inline uint32_t afr_texel_word(const AfrRgb& c, bool bgra) {
    return static_cast<uint32_t>(bgra ? c.b : c.r) | (static_cast<uint32_t>(c.g) << 8) | (static_cast<uint32_t>(bgra ? c.r : c.b) << 16) | (255u << 24);
}

// ---- --content (ruling 58): the CPU twin of tools/common/shaders/smoke_content.frag -------------------------------
inline uint32_t content_hash(uint32_t x) {
    x ^= x >> 16;
    x *= 0x7feb352dU;
    x ^= x >> 15;
    x *= 0x846ca68bU;
    x ^= x >> 16;
    return x;
}
inline uint32_t content_hash3(uint32_t a, uint32_t b, uint32_t c) {
    return content_hash(a * 0x9E3779B1u ^ content_hash(b * 0x85EBCA77u ^ content_hash(c + 0x165667B1u)));
}
inline uint32_t content_vnoise(uint32_t x, uint32_t y, uint32_t cell, uint32_t seed) {
    const uint32_t cx = x / cell, cy = y / cell;
    const uint32_t fx = (x % cell) * 256u / cell, fy = (y % cell) * 256u / cell;
    const uint32_t a = content_hash3(cx, cy, seed) >> 24, b = content_hash3(cx + 1u, cy, seed) >> 24;
    const uint32_t c = content_hash3(cx, cy + 1u, seed) >> 24, d = content_hash3(cx + 1u, cy + 1u, seed) >> 24;
    const uint32_t top = a * (256u - fx) + b * fx, bot = c * (256u - fx) + d * fx;
    return (top * (256u - fy) + bot * fy) >> 16;
}
inline uint32_t content_scene(uint32_t x, uint32_t y, uint32_t ch, uint32_t frame) {
    const uint32_t sx = x + frame * 2u, sy = y + frame;
    uint32_t v = (content_vnoise(sx, sy, 160u, ch * 7u + 1u) * 8u + content_vnoise(sx, sy, 80u, ch * 7u + 2u) * 4u +
                  content_vnoise(sx, sy, 40u, ch * 7u + 3u) * 2u + content_vnoise(sx, sy, 20u, ch * 7u + 4u) + content_vnoise(sx, sy, 10u, ch * 7u + 5u)) /
                 16u;
    const uint32_t bx = sx / 96u, by = sy / 72u, lx = sx % 96u, ly = sy % 72u;
    if ((content_hash3(bx, by, 11u) & 3u) == 0u && lx > 8u && lx < 88u && ly > 6u && ly < 66u)
        v = 40u + (content_hash3(bx, by, 12u + ch) >> 24) * 180u / 255u + (content_vnoise(sx, sy, 3u, 13u + ch) >> 4);
    v = v + (content_hash3(sx, sy, 20u + ch) >> 29);
    return v < 255u ? v : 255u;
}
// Channel ch (0 r, 1 g, 2 b) of the content `mode` (1 noise, 2 gradient, 3 scene) at pixel (x, y) of frame `frame`, w x h.
inline uint32_t content_value(uint32_t mode, uint32_t x, uint32_t y, uint32_t ch, uint32_t frame, uint32_t w, uint32_t h) {
    if (mode == 1u) return content_hash3(x, y, frame * 4u + ch) >> 24;
    if (mode == 2u) {
        const uint32_t d = content_hash3(x, y, frame * 4u + ch) >> 28;
        const uint32_t xs = (x + frame * 3u) % w;
        const uint32_t den0 = w > 1u ? w - 1u : 1u, den1 = h > 1u ? h - 1u : 1u, den2 = w + h > 2u ? w + h - 2u : 1u;
        const uint32_t num = ch == 0u ? xs * 255u * 16u / den0 : ch == 1u ? y * 255u * 16u / den1 : (xs + y) * 255u * 16u / den2;
        const uint32_t v = (num + d) >> 4;
        return v < 255u ? v : 255u;
    }
    return content_scene(x, y, ch, frame);
}
inline AfrRgb content_rgb(uint32_t mode, uint32_t x, uint32_t y, uint32_t frame, uint32_t w, uint32_t h) {
    return {static_cast<uint8_t>(content_value(mode, x, y, 0, frame, w, h)), static_cast<uint8_t>(content_value(mode, x, y, 1, frame, w, h)),
            static_cast<uint8_t>(content_value(mode, x, y, 2, frame, w, h))};
}

// ---- Mismatch log -----------------------------------------------------------------------------

// Collects expected-vs-actual mismatches; only the first `max_print` are kept for printing, all are counted.
class MismatchLog {
public:
    explicit MismatchLog(size_t max_print = 16) : max_(max_print) {}

    // Returns true when equal.
    bool check(const std::string& what, uint64_t expected, uint64_t actual) {
        ++checks_;
        if (expected == actual) return true;
        ++total_;
        if (lines_.size() < max_) {
            char b[160];
            std::snprintf(b, sizeof b, "expected 0x%llx (%llu) got 0x%llx (%llu)", static_cast<unsigned long long>(expected),
                          static_cast<unsigned long long>(expected), static_cast<unsigned long long>(actual),
                          static_cast<unsigned long long>(actual));
            lines_.push_back(what + ": " + b);
        }
        return false;
    }
    template <class T>
    void check_words(const std::string& label, const std::vector<T>& expected, const T* actual, size_t n) {
        for (size_t i = 0; i < n; ++i) check(label + "[" + std::to_string(i) + "]", expected[i], actual[i]);
    }
    void fail(const std::string& what) {
        ++checks_;
        ++total_;
        if (lines_.size() < max_) lines_.push_back(what);
    }
    size_t total() const { return total_; }
    size_t checks() const { return checks_; }
    bool ok() const { return total_ == 0; }
    const std::vector<std::string>& lines() const { return lines_; }
    std::string summary() const {
        return std::to_string(total_) + " of " + std::to_string(checks_) + " checks mismatched" +
               (total_ > lines_.size() ? " (first " + std::to_string(lines_.size()) + " shown)" : "");
    }

private:
    size_t max_, total_ = 0, checks_ = 0;
    std::vector<std::string> lines_;
};

// ---- Scenario selection / result lines --------------------------------------------------------

inline std::vector<std::string> split_list(const std::string& s, char sep = ',') {
    std::vector<std::string> out;
    std::string cur;
    for (char c : s) {
        if (c == sep) {
            if (!cur.empty()) out.push_back(cur);
            cur.clear();
        } else {
            cur += c;
        }
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

// "all" or a comma separated list of names -> names in `known` order (duplicates collapse). Unknown name: false. "all" leaves
// out the names flagged in `explicit_only` (same order as `known`).
inline bool select_scenarios(const std::string& arg, const std::vector<std::string>& known, std::vector<std::string>* out,
                             std::string* err, const std::vector<bool>& explicit_only = {}) {
    out->clear();
    const std::vector<std::string> want = split_list(arg);
    if (want.empty()) {
        *err = "empty --scenario";
        return false;
    }
    std::vector<bool> take(known.size(), false);
    for (const std::string& w : want) {
        if (w == "all") {
            for (size_t i = 0; i < known.size(); ++i)
                if (i >= explicit_only.size() || !explicit_only[i]) take[i] = true;
            continue;
        }
        bool found = false;
        for (size_t i = 0; i < known.size(); ++i)
            if (known[i] == w) take[i] = found = true;
        if (!found) {
            *err = "unknown scenario '" + w + "'";
            return false;
        }
    }
    for (size_t i = 0; i < known.size(); ++i)
        if (take[i]) out->push_back(known[i]);
    return true;
}

// Reason text as a single key=value token: "-" when empty, else double quoted with quotes/control characters -> '_'.
inline std::string quote_reason(const std::string& r) {
    if (r.empty()) return "-";
    std::string s = "\"";
    for (char c : r) s += (c == '"' || static_cast<unsigned char>(c) < 0x20) ? '_' : c;
    return s + "\"";
}

inline std::string smoke_line(const std::string& name, const std::string& result, const std::string& reason, uint64_t dur_ms,
                              uint32_t val_errors) {
    return "SMOKE scenario=" + name + " result=" + result + " reason=" + quote_reason(reason) +
           " dur_ms=" + std::to_string(dur_ms) + " val_errors=" + std::to_string(val_errors);
}

inline std::string smoke_result_line(unsigned pass, unsigned fail, unsigned skip) {
    return "SMOKE_RESULT pass=" + std::to_string(pass) + " fail=" + std::to_string(fail) + " skip=" + std::to_string(skip);
}

// "Mesa 25.0.7-2" from the driver info/name text; "" when it is not Mesa.
inline std::string mesa_version(const std::string& driver_name, const std::string& driver_info) {
    const std::string all = driver_name + " " + driver_info;
    const size_t p = all.find("Mesa ");
    if (p == std::string::npos) return "";
    size_t e = p + 5;
    while (e < all.size() && all[e] != ' ' && all[e] != '(' && all[e] != ')') ++e;
    return all.substr(p + 5, e - p - 5);
}

// Child -> parent result message "<result>\t<reason>\t<val_errors>" (reason never contains a tab or newline).
inline std::string encode_child_result(const std::string& result, std::string reason, uint32_t val_errors) {
    for (char& c : reason)
        if (c == '\t' || c == '\n' || c == '\r') c = ' ';
    return result + "\t" + reason + "\t" + std::to_string(val_errors) + "\n";
}

inline bool decode_child_result(const std::string& msg, std::string* result, std::string* reason, uint32_t* val_errors) {
    const size_t a = msg.find('\t');
    if (a == std::string::npos) return false;
    const size_t b = msg.find('\t', a + 1);
    if (b == std::string::npos) return false;
    *result = msg.substr(0, a);
    *reason = msg.substr(a + 1, b - a - 1);
    *val_errors = static_cast<uint32_t>(std::strtoul(msg.c_str() + b + 1, nullptr, 10));
    return *result == "pass" || *result == "fail" || *result == "skip";
}

// ---- afr_gpuload: per-device load and calibration ------------------------------------------------

// Which device owns frame k under the layer's WDB_AFR_PATTERN (a string of a|b; anything else or empty = "ab"),
// the same rule the layer applies (exec=owner): true when B renders it.
inline bool afr_owner_is_b(const std::string& pattern, uint64_t k) {
    bool ok = !pattern.empty() && pattern.size() <= 32;
    for (char ch : pattern) ok = ok && (ch == 'a' || ch == 'b');
    const std::string p = ok ? pattern : std::string("ab");
    return p[static_cast<size_t>(k % p.size())] == 'b';
}

// Two fenced measurements (load l1 took t1 ms, l2 > l1 took t2 ms) on one device, frame time assumed linear in the load:
// the load that takes about `target_ms`. Clamped to [1, max_load]; a flat or inverted slope (noise, or a device not
// shader-bound) scales l2 by target / t2 instead.
inline uint32_t calib_load(double t1, uint32_t l1, double t2, uint32_t l2, double target_ms, uint32_t max_load = 1000000) {
    double l;
    const double slope = l2 > l1 ? (t2 - t1) / static_cast<double>(l2 - l1) : 0.0;
    if (slope > 1e-9 && t2 > t1 * 1.2) {
        const double base = t1 - slope * l1;
        l = (target_ms - (base > 0 ? base : 0.0)) / slope;
    } else {
        l = t2 > 0 ? l2 * target_ms / t2 : static_cast<double>(l2);
    }
    if (!(l >= 1.0)) l = 1.0;
    if (l > max_load) l = max_load;
    return static_cast<uint32_t>(l + 0.5);
}

// Median of a sample set in milliseconds (0 when empty).
inline double median_ms(std::vector<double> v) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

}  // namespace smoke
