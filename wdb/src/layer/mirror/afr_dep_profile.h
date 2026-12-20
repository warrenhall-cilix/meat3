// AFR Stage 2b (P6), pure logic: the dependency profile (WDB_AFR_PROFILE), image signatures and rule matching.
// No Vulkan calls and no layer state, so it is unit-tested on its own (tests/unit/test_afr_dep_profile.cpp) and
// mirrored line for line by tools/afr_profile.py (tests/tools/test_afr_profile.py runs both over the same fixtures).
// Design: docs/stage2b/P6-depsync-audit.md section 4; integration: docs/stage2b/P6-depsync-audit.integration.md.
#pragma once

#include <cstdint>
#include <cstdio>
#include <optional>
#include <utility>
#include <string>
#include <string_view>
#include <vector>

namespace wdb::mirror::afr::dep {

// ---- policies ----------------------------------------------------------------------------------------
// Own (ruling 66): each device keeps the history it writes itself; copied once, then never (WDB_AFR_HISTORY=own for one image).
// OwnPair (ruling 68.10): a half of a ping-pong pair; once the pair qualifies each device keeps its own pair, the half it wrote
// copied into the partner on the same card (WDB_AFR_HISTORY=own_pairs for these images). A reader without it reads transfer.
enum class Policy : uint8_t { None, Transfer, Replicate, Tolerate, Discard, Own, OwnPair };
enum class When : uint8_t { Written, Always };
enum class WaitMode : uint8_t { Gpu, Cpu };

inline const char* to_string(Policy p) {
    switch (p) {
        case Policy::Transfer: return "transfer";
        case Policy::Replicate: return "replicate";
        case Policy::Tolerate: return "tolerate";
        case Policy::Discard: return "discard";
        case Policy::Own: return "own";
        case Policy::OwnPair: return "own_pair";
        case Policy::None: break;
    }
    return "none";
}
inline std::optional<Policy> parse_policy(std::string_view s) {
    if (s == "transfer") return Policy::Transfer;
    if (s == "replicate") return Policy::Replicate;
    if (s == "tolerate") return Policy::Tolerate;
    if (s == "discard") return Policy::Discard;
    if (s == "own") return Policy::Own;
    if (s == "own_pair") return Policy::OwnPair;
    return std::nullopt;
}
inline const char* to_string(When w) { return w == When::Always ? "always" : "written"; }
inline std::optional<When> parse_when(std::string_view s) {
    if (s == "written") return When::Written;
    if (s == "always") return When::Always;
    return std::nullopt;
}
inline const char* to_string(WaitMode m) { return m == WaitMode::Cpu ? "cpu" : "gpu"; }
inline std::optional<WaitMode> parse_wait_mode(std::string_view s) {
    if (s == "gpu") return WaitMode::Gpu;
    if (s == "cpu") return WaitMode::Cpu;
    return std::nullopt;
}

// ---- the image key -----------------------------------------------------------------------------------
// The application's VkImageCreateInfo, before the layer adds any usage, so a signature never depends on the layer.
// Plain integers (the Vulkan values) keep this header free of Vulkan types.
struct ImageDesc {
    uint32_t type = 1;  // VkImageType: 0 1d, 1 2d, 2 3d
    uint32_t format = 0, w = 1, h = 1, d = 1, mips = 1, layers = 1, samples = 1, usage = 0, flags = 0;
    uint32_t tiling = 0;   // VkImageTiling: 0 optimal, 1 linear, 1000158000 drm modifier
    uint32_t sharing = 0;  // VkSharingMode: 0 exclusive, 1 concurrent
};

inline const char* image_type_name(uint32_t t) { return t == 0 ? "1d" : t == 2 ? "3d" : "2d"; }

// "2d:R16G16B16A16_SFLOAT:1707x960x1:m1:l1:s1:u0x97:f0x0:t0". fmt_name: the VkFormat name without "VK_FORMAT_"
// (gen::enum_name_VkFormat), or null / empty when unknown, then the decimal value. Stable across runs and builds.
inline std::string image_sig(const ImageDesc& d, const char* fmt_name) {
    char fmt[16];
    if (!fmt_name || !*fmt_name) {
        std::snprintf(fmt, sizeof fmt, "%u", d.format);
        fmt_name = fmt;
    }
    const char* type = d.type <= 2 ? image_type_name(d.type) : nullptr;
    char tbuf[16];
    if (!type) {
        std::snprintf(tbuf, sizeof tbuf, "t%u", d.type);
        type = tbuf;
    }
    char tail[160];
    std::snprintf(tail, sizeof tail, ":%ux%ux%u:m%u:l%u:s%u:u0x%x:f0x%x:t%u", d.w, d.h, d.d, d.mips, d.layers, d.samples, d.usage,
                  d.flags, d.tiling);
    std::string s(type);
    s += ':';
    s += fmt_name;
    s += tail;
    return s;
}
// The format field of a signature ("" when the signature is malformed).
inline std::string_view sig_format(std::string_view sig) {
    const size_t a = sig.find(':');
    if (a == std::string_view::npos) return {};
    const size_t b = sig.find(':', a + 1);
    if (b == std::string_view::npos) return {};
    return sig.substr(a + 1, b - a - 1);
}

// ---- glob --------------------------------------------------------------------------------------------
// fnmatch without flags, case-sensitive: '*', '?', '[...]' with '!' negation and 'a-z' ranges; a ']' first in a class
// is literal; an unclosed '[' is a literal '['; backslash is not an escape. Written out (not libc fnmatch) so that the
// Python tool (afr_profile.py glob_match) implements exactly the same thing.
namespace detail {
// Class starting at p[i] == '['. Returns the index after its ']' and sets hit, or npos when the class is not closed.
inline size_t glob_class(std::string_view p, size_t i, char c, bool& hit) {
    size_t j = i + 1;
    bool neg = false;
    if (j < p.size() && p[j] == '!') {
        neg = true;
        ++j;
    }
    const size_t start = j;
    if (j < p.size() && p[j] == ']') ++j;
    while (j < p.size() && p[j] != ']') ++j;
    if (j >= p.size()) return std::string_view::npos;
    bool m = false;
    const auto uc = static_cast<unsigned char>(c);
    for (size_t k = start; k < j;) {
        const auto lo = static_cast<unsigned char>(p[k]);
        if (k + 2 < j && p[k + 1] == '-') {
            const auto hi = static_cast<unsigned char>(p[k + 2]);
            if (lo <= uc && uc <= hi) m = true;
            k += 3;
        } else {
            if (uc == lo) m = true;
            ++k;
        }
    }
    hit = neg ? !m : m;
    return j + 1;
}
}  // namespace detail

inline bool glob_match(std::string_view p, std::string_view s) {
    constexpr size_t npos = std::string_view::npos;
    size_t pi = 0, si = 0, star = npos, mark = 0;
    while (si < s.size()) {
        if (pi < p.size()) {
            const char pc = p[pi];
            if (pc == '*') {
                star = ++pi;
                mark = si;
                continue;
            }
            if (pc == '?') {
                ++pi;
                ++si;
                continue;
            }
            if (pc == '[') {
                bool hit = false;
                const size_t nx = detail::glob_class(p, pi, s[si], hit);
                if (nx == npos ? s[si] == '[' : hit) {
                    pi = nx == npos ? pi + 1 : nx;
                    ++si;
                    continue;
                }
            } else if (pc == s[si]) {
                ++pi;
                ++si;
                continue;
            }
        }
        if (star == npos) return false;
        pi = star;
        si = ++mark;
    }
    while (pi < p.size() && p[pi] == '*') ++pi;
    return pi == p.size();
}

// A glob that matches exactly s (for a name written into a rule): '*', '?' and '[' become one-character classes.
inline std::string glob_escape(std::string_view s) {
    std::string o;
    for (char c : s) {
        if (c == '*' || c == '?' || c == '[') {
            o.push_back('[');
            o.push_back(c);
            o.push_back(']');
        } else {
            o.push_back(c);
        }
    }
    return o;
}

// ---- the profile -------------------------------------------------------------------------------------
// usage_has= flag names (VkImageUsageFlagBits values).
struct UsageName {
    const char* name;
    uint32_t bit;
};
inline constexpr UsageName kUsageNames[] = {
    {"transfer_src", 0x1},  {"transfer_dst", 0x2},      {"sampled", 0x4},
    {"storage", 0x8},       {"color_attachment", 0x10}, {"depth_stencil_attachment", 0x20},
    {"input_attachment", 0x80},
};

struct Selector {
    std::string name_glob;  // fnmatch over the debug name; empty = not set. A set name never matches an unnamed image.
    std::string sig_glob;   // fnmatch over image_sig; empty = not set
    std::string format;     // exact format name without VK_FORMAT_; empty = any ("format=*")
    int64_t ord = -1;       // -1 = any
    uint32_t w = 0, h = 0, d = 0, mips = 0, layers = 0, samples = 0;  // 0 = any
    uint32_t usage_has = 0;  // every bit must be present
    enum class Recon : uint8_t { Off, Persistent, Unknown, Any } recon = Recon::Off;
    uint32_t count = 0;  // selectors written on the line (a "*" value counts: it was written)
    bool name_only() const { return !name_glob.empty() && count == 1; }
};
// Ruling 65: the mip levels or array layers of an image a frame really needs (need_mips= / need_layers=): ranges of indices,
// "0", "0-3", "0,2,5-7". Empty: every one (the line names none, or "*").
struct Subset {
    std::vector<std::pair<uint32_t, uint32_t>> r;  // [lo, hi], in the order written
    bool all() const { return r.empty(); }
    bool has(uint32_t i) const {
        if (r.empty()) return true;
        for (const auto& x : r)
            if (i >= x.first && i <= x.second) return true;
        return false;
    }
    std::string text() const {
        if (r.empty()) return "*";
        std::string o;
        for (const auto& x : r) {
            if (!o.empty()) o += ',';
            o += std::to_string(x.first);
            if (x.second != x.first) o += '-' + std::to_string(x.second);
        }
        return o;
    }
};
inline constexpr uint32_t kSubsetMaxIndex = 65535;
inline constexpr size_t kSubsetMaxRanges = 64;
struct Rule {
    Selector sel;
    Policy policy = Policy::None;
    When when = When::Written;
    uint32_t line = 0;
    // Ruling 64: evidence=uncertain (the learning run could not tell; WDB_AFR_PROFILE_UNCERTAIN decides). Ruling 65: the needed
    // mip levels and array layers (owner mode copies only those). A reader that does not know these keys skips the line
    // (unknown_key), so a writer puts a plain policy=transfer line for the same image after it (docs/AFR.md 17.15).
    bool uncertain = false;
    Subset mips, layers;
};
struct ReconEntry {  // one "recon" line: an image a previous run's recon table reported
    std::string sig;  // a glob (an exact signature has no glob characters, so it matches only itself); see the note
    std::string name;
    int64_t ord = -1;  // -1 = "*"
    uint64_t bytes = 0;
    enum class Class : uint8_t { Persistent, Unknown, Transient } cls = Class::Persistent;
    uint32_t line = 0;
};
inline const char* to_string(ReconEntry::Class c) {
    return c == ReconEntry::Class::Unknown ? "unknown" : c == ReconEntry::Class::Transient ? "transient" : "persistent";
}
inline const char* to_string(Selector::Recon r) {
    switch (r) {
        case Selector::Recon::Persistent: return "persistent";
        case Selector::Recon::Unknown: return "unknown";
        case Selector::Recon::Any: return "any";
        case Selector::Recon::Off: break;
    }
    return "off";
}

inline constexpr size_t kProfileMaxBytes = size_t{1} << 20;
inline constexpr size_t kProfileMaxRules = 4096;
inline constexpr size_t kProfileMaxRecon = 65535;

struct Profile {
    uint32_t version = 0;
    std::vector<Rule> rules;
    std::vector<ReconEntry> recon;
    std::optional<Rule> def;          // "default" line
    std::vector<std::string> errors;  // "line <n>: <reason>: <text>" (each such line is skipped)
    bool fatal = false;               // the whole profile is ignored
    std::string fatal_reason;         // "line <n>: <reason>: <text>" or "<reason>" (too_big, missing_version)
    bool has_name_rules = false, has_transfer = false, has_recon_rules = false;
};

namespace detail {
struct Tok {
    std::string key, val;  // key empty: a bare word in val
    bool kv = false;
};
// Splits one line into tokens. '#' outside quotes ends the line; '"' quotes with \" and \\ escapes (a backslash before
// anything else is kept as it is). Returns the error reason, or nullptr.
inline const char* tokenize(std::string_view ln, std::vector<Tok>& out) {
    out.clear();
    size_t i = 0;
    const size_t n = ln.size();
    while (i < n) {
        while (i < n && (ln[i] == ' ' || ln[i] == '\t')) ++i;
        if (i >= n || ln[i] == '#') break;
        Tok t;
        std::string cur;
        bool quoted_any = false;
        while (i < n && ln[i] != ' ' && ln[i] != '\t') {
            const char c = ln[i];
            if (c == '"') {
                quoted_any = true;
                ++i;
                bool closed = false;
                while (i < n) {
                    if (ln[i] == '\\' && i + 1 < n && (ln[i + 1] == '"' || ln[i + 1] == '\\')) {
                        cur.push_back(ln[i + 1]);
                        i += 2;
                    } else if (ln[i] == '"') {
                        closed = true;
                        ++i;
                        break;
                    } else {
                        cur.push_back(ln[i++]);
                    }
                }
                if (!closed) return "unterminated_quote";
                continue;
            }
            if (c == '#') break;  // a comment right after a token
            if (c == '=' && !t.kv && !quoted_any) {
                t.kv = true;
                t.key = cur;
                cur.clear();
                ++i;
                continue;
            }
            cur.push_back(c);
            ++i;
        }
        t.val = cur;
        out.push_back(std::move(t));
        if (i < n && ln[i] == '#') break;
    }
    return nullptr;
}
// Decimal, no sign, at most max. nullopt for anything else.
inline std::optional<uint64_t> parse_num(std::string_view s, uint64_t max) {
    if (s.empty() || s.size() > 20) return std::nullopt;
    uint64_t v = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return std::nullopt;
        const uint64_t dgt = static_cast<uint64_t>(c - '0');
        if (v > (max - dgt) / 10) return std::nullopt;
        v = v * 10 + dgt;
    }
    return v;
}
inline std::string err_line(uint32_t line, const char* reason, std::string_view text) {
    std::string s = "line " + std::to_string(line) + ": " + reason + ": ";
    s.append(text);
    return s;
}
// One "<n>|*" part of extent=. 0 = any; false on a malformed part (0 is malformed).
inline bool parse_dim(std::string_view s, uint32_t& out) {
    if (s == "*") {
        out = 0;
        return true;
    }
    auto v = parse_num(s, 0xffffffffu);
    if (!v || *v == 0) return false;
    out = static_cast<uint32_t>(*v);
    return true;
}
// Applies one key=value of an image / default line. Returns the error reason or nullptr. is_sel tells the caller
// whether it was a selector (a default line must not have one).
// "0", "0-3", "0,2,5-7" (each index <= kSubsetMaxIndex, lo <= hi, at most kSubsetMaxRanges parts) or "*". The error reason or nullptr.
inline const char* parse_subset(std::string_view v, Subset& out) {
    out.r.clear();
    if (v == "*") return nullptr;
    if (v.empty()) return "bad_value";
    while (true) {
        const size_t c = v.find(',');
        const std::string_view part = v.substr(0, c);
        const size_t dash = part.find('-');
        auto lo = parse_num(part.substr(0, dash), kSubsetMaxIndex);
        auto hi = dash == std::string_view::npos ? lo : parse_num(part.substr(dash + 1), kSubsetMaxIndex);
        if (!lo || !hi) return "bad_number";
        if (*hi < *lo || out.r.size() == kSubsetMaxRanges) return "bad_value";
        out.r.emplace_back(static_cast<uint32_t>(*lo), static_cast<uint32_t>(*hi));
        if (c == std::string_view::npos) break;
        v.remove_prefix(c + 1);
    }
    return nullptr;
}
// soft: set when the line is kept with a note (an unknown policy word is read as transfer, ruling 66: a policy this reader does not
// know must not leave an image out); the caller records it only if the line is accepted.
inline const char* apply_kv(const Tok& t, Rule& r, bool& has_policy, bool& is_sel, const char** soft = nullptr) {
    is_sel = true;
    Selector& s = r.sel;
    const std::string& k = t.key;
    const std::string& v = t.val;
    if (k == "evidence" || k == "need_mips" || k == "need_layers") {
        is_sel = false;
        if (k == "evidence") {
            if (v == "uncertain") r.uncertain = true;
            else if (v == "needed") r.uncertain = false;
            else return "bad_value";
            return nullptr;
        }
        return parse_subset(v, k == "need_mips" ? r.mips : r.layers);
    }
    if (k == "policy" || k == "when") {
        is_sel = false;
        if (k == "policy") {
            auto p = parse_policy(v);
            if (!p) {
                if (v.empty()) return "bad_value";
                if (soft) *soft = "unknown_policy";
                p = Policy::Transfer;
            }
            r.policy = *p;
            has_policy = true;
        } else {
            auto w = parse_when(v);
            if (!w) return "bad_value";
            r.when = *w;
        }
        return nullptr;
    }
    if (k == "name") {
        if (v.empty()) return "bad_value";
        s.name_glob = v;
    } else if (k == "sig") {
        if (v.empty()) return "bad_value";
        s.sig_glob = v;
    } else if (k == "format") {
        if (v.empty()) return "bad_value";
        s.format = v == "*" ? std::string() : v;
    } else if (k == "ord") {
        if (v == "*") {
            s.ord = -1;
        } else {
            auto n = parse_num(v, 0x7fffffffffffffffull);
            if (!n) return "bad_number";
            s.ord = static_cast<int64_t>(*n);
        }
    } else if (k == "extent") {
        std::string_view e = v;
        uint32_t dims[3] = {0, 0, 0};
        int nd = 0;
        while (true) {
            const size_t x = e.find('x');
            if (nd == 3) return "bad_value";
            if (!parse_dim(e.substr(0, x), dims[nd++])) return "bad_number";
            if (x == std::string_view::npos) break;
            e.remove_prefix(x + 1);
        }
        if (nd < 2) return "bad_value";
        s.w = dims[0];
        s.h = dims[1];
        s.d = dims[2];
    } else if (k == "mips" || k == "layers" || k == "samples") {
        auto n = parse_num(v, 0xffffffffu);
        if (!n || *n == 0) return "bad_number";
        (k == "mips" ? s.mips : k == "layers" ? s.layers : s.samples) = static_cast<uint32_t>(*n);
    } else if (k == "usage_has") {
        std::string_view e = v;
        uint32_t bits = 0;
        while (true) {
            const size_t c = e.find(',');
            const std::string_view f = e.substr(0, c);
            uint32_t b = 0;
            for (const auto& u : kUsageNames)
                if (f == u.name) b = u.bit;
            if (!b) return "bad_value";
            bits |= b;
            if (c == std::string_view::npos) break;
            e.remove_prefix(c + 1);
        }
        s.usage_has = bits;
    } else if (k == "recon") {
        if (v == "persistent") s.recon = Selector::Recon::Persistent;
        else if (v == "unknown") s.recon = Selector::Recon::Unknown;
        else if (v == "any") s.recon = Selector::Recon::Any;
        else return "bad_value";
    } else {
        is_sel = false;
        return "unknown_key";
    }
    ++s.count;
    return nullptr;
}
}  // namespace detail

// Parses a profile (section 4.1). Never throws on input; every problem is in errors / fatal.
inline Profile parse_profile(std::string_view text) {
    Profile p;
    if (text.size() > kProfileMaxBytes) {
        p.fatal = true;
        p.fatal_reason = "too_big";
        return p;
    }
    std::vector<detail::Tok> toks;
    uint32_t line = 0;
    size_t pos = 0;
    while (pos <= text.size()) {
        const size_t nl = text.find('\n', pos);
        std::string_view ln = text.substr(pos, nl == std::string_view::npos ? std::string_view::npos : nl - pos);
        pos = nl == std::string_view::npos ? text.size() + 1 : nl + 1;
        ++line;
        if (!ln.empty() && ln.back() == '\r') ln.remove_suffix(1);
        const char* terr = detail::tokenize(ln, toks);
        auto fail_fatal = [&](const char* reason) {
            p.fatal = true;
            p.fatal_reason = detail::err_line(line, reason, ln);
        };
        if (terr) {
            if (!p.version) {
                fail_fatal(terr);
                return p;
            }
            p.errors.push_back(detail::err_line(line, terr, ln));
            continue;
        }
        if (toks.empty()) continue;
        const detail::Tok& d0 = toks[0];
        if (!p.version) {
            if (d0.kv || d0.val != "version") {
                fail_fatal("missing_version");
                return p;
            }
            if (toks.size() != 2 || toks[1].kv || toks[1].val != "1") {
                fail_fatal("unsupported_version");
                return p;
            }
            p.version = 1;
            continue;
        }
        if (d0.kv) {
            p.errors.push_back(detail::err_line(line, "unknown_directive", ln));
            continue;
        }
        const std::string& dir = d0.val;
        if (dir == "version") {
            p.errors.push_back(detail::err_line(line, "duplicate_version", ln));
            continue;
        }
        if (dir == "buffer") {  // P6.16: buffers are not tracked in Stage 2b
            p.errors.push_back(detail::err_line(line, "unsupported_in_2b", ln));
            continue;
        }
        if (dir != "image" && dir != "default" && dir != "recon") {
            p.errors.push_back(detail::err_line(line, "unknown_directive", ln));
            continue;
        }
        // Every further token is key=value, and no key appears twice.
        const char* err = nullptr;
        for (size_t i = 1; i < toks.size() && !err; ++i) {
            if (!toks[i].kv || toks[i].key.empty()) err = "expected_key_value";
            for (size_t j = 1; j < i && !err; ++j)
                if (toks[j].key == toks[i].key) err = "duplicate_key";
        }
        if (err) {
            p.errors.push_back(detail::err_line(line, err, ln));
            continue;
        }
        if (dir == "recon") {
            ReconEntry e;
            e.line = line;
            bool has_sig = false, has_ord = false, has_cls = false;
            for (size_t i = 1; i < toks.size() && !err; ++i) {
                const auto& t = toks[i];
                if (t.key == "sig") {
                    if (t.val.empty()) err = "bad_value";
                    e.sig = t.val;
                    has_sig = true;
                } else if (t.key == "ord") {
                    has_ord = true;
                    if (t.val == "*") {
                        e.ord = -1;
                    } else {
                        auto n = detail::parse_num(t.val, 0x7fffffffffffffffull);
                        if (!n) err = "bad_number";
                        else e.ord = static_cast<int64_t>(*n);
                    }
                } else if (t.key == "name") {
                    e.name = t.val;
                } else if (t.key == "bytes") {
                    auto n = detail::parse_num(t.val, ~uint64_t{0});
                    if (!n) err = "bad_number";
                    else e.bytes = *n;
                } else if (t.key == "class") {
                    has_cls = true;
                    if (t.val == "persistent") e.cls = ReconEntry::Class::Persistent;
                    else if (t.val == "unknown") e.cls = ReconEntry::Class::Unknown;
                    else if (t.val == "transient") e.cls = ReconEntry::Class::Transient;
                    else err = "bad_value";
                } else {
                    err = "unknown_key";
                }
            }
            if (!err && (!has_sig || !has_ord || !has_cls)) err = "missing_key";
            if (err) {
                p.errors.push_back(detail::err_line(line, err, ln));
                continue;
            }
            if (p.recon.size() == kProfileMaxRecon) {
                fail_fatal("too_many_recon");
                return p;
            }
            p.recon.push_back(std::move(e));
            continue;
        }
        Rule r;
        r.line = line;
        bool has_policy = false, any_sel = false;
        const char* soft = nullptr;
        for (size_t i = 1; i < toks.size() && !err; ++i) {
            bool is_sel = false;
            err = detail::apply_kv(toks[i], r, has_policy, is_sel, &soft);
            any_sel |= is_sel && !err;
        }
        if (!err && dir == "default" && any_sel) err = "selector_in_default";
        if (!err && dir == "image" && !any_sel) err = "no_selector";
        if (!err && !has_policy) err = "no_policy";
        if (!err && dir == "default" && p.def) err = "duplicate_default";
        if (err) {
            p.errors.push_back(detail::err_line(line, err, ln));
            continue;
        }
        if (soft) p.errors.push_back(detail::err_line(line, soft, ln));  // kept: read as policy=transfer
        if (r.policy == Policy::Transfer || r.policy == Policy::Own || r.policy == Policy::OwnPair) p.has_transfer = true;
        if (dir == "default") {
            p.def = std::move(r);
            continue;
        }
        if (p.rules.size() == kProfileMaxRules) {
            fail_fatal("too_many_rules");
            return p;
        }
        if (!r.sel.name_glob.empty()) p.has_name_rules = true;
        if (r.sel.recon != Selector::Recon::Off) p.has_recon_rules = true;
        p.rules.push_back(std::move(r));
    }
    if (!p.version) {
        p.fatal = true;
        p.fatal_reason = "missing_version";
    }
    return p;
}

// ---- matching ----------------------------------------------------------------------------------------
// The first recon line that describes this image: signature (a glob, see the integration note) and either the line's
// name equal to the image's, or a nameless line whose ord is "*" or equal. -1 when none.
inline int32_t find_recon(const Profile& p, std::string_view sig, uint32_t ord, std::string_view name) {
    for (size_t i = 0; i < p.recon.size(); ++i) {
        const ReconEntry& e = p.recon[i];
        if (!glob_match(e.sig, sig)) continue;
        if (!e.name.empty() ? e.name == name : (e.ord < 0 || static_cast<uint64_t>(e.ord) == ord)) return static_cast<int32_t>(i);
    }
    return -1;
}

// All selectors of s hold. ignore_name: decide as if every name= selector held (candidacy at vkCreateImage, before a
// name can exist); a rule that has only name= then does not hold (it cannot decide yet).
inline bool selector_holds(const Selector& s, const Profile& p, const ImageDesc& d, std::string_view sig, uint32_t ord,
                           std::string_view name, int32_t recon, bool ignore_name = false) {
    if (!s.name_glob.empty()) {
        if (ignore_name) {
            if (s.name_only()) return false;
        } else if (name.empty() || !glob_match(s.name_glob, name)) {
            return false;
        }
    }
    if (!s.sig_glob.empty() && !glob_match(s.sig_glob, sig)) return false;
    if (!s.format.empty() && sig_format(sig) != s.format) return false;
    if (s.ord >= 0 && static_cast<uint64_t>(s.ord) != ord) return false;
    if ((s.w && s.w != d.w) || (s.h && s.h != d.h) || (s.d && s.d != d.d)) return false;
    if ((s.mips && s.mips != d.mips) || (s.layers && s.layers != d.layers) || (s.samples && s.samples != d.samples)) return false;
    if ((d.usage & s.usage_has) != s.usage_has) return false;
    if (s.recon != Selector::Recon::Off) {
        if (recon < 0) return false;
        const auto c = p.recon[static_cast<size_t>(recon)].cls;
        if (s.recon == Selector::Recon::Persistent && c != ReconEntry::Class::Persistent) return false;
        if (s.recon == Selector::Recon::Unknown && c != ReconEntry::Class::Unknown) return false;
        if (s.recon == Selector::Recon::Any && c == ReconEntry::Class::Transient) return false;
    }
    return true;
}

struct Match {
    int32_t rule = -1;  // index into Profile::rules; -2 = the default line; -1 = nothing matched
    Policy policy = Policy::None;
    When when = When::Written;
    bool uncertain = false;  // ruling 64: evidence=uncertain
    Subset mips, layers;     // ruling 65: need_mips= / need_layers= (empty: all)
    int32_t recon = -1;  // index into Profile::recon, or -1
    uint32_t line = 0;   // the matching line (0: none)
};
// First match wins in file order; the default applies to candidates no rule matched.
inline Match match_image(const Profile& p, const ImageDesc& d, std::string_view sig, uint32_t ord, std::string_view name) {
    Match m;
    m.recon = find_recon(p, sig, ord, name);
    for (size_t i = 0; i < p.rules.size(); ++i) {
        const Rule& r = p.rules[i];
        if (selector_holds(r.sel, p, d, sig, ord, name, m.recon)) {
            m.rule = static_cast<int32_t>(i);
            m.policy = r.policy;
            m.when = r.when;
            m.line = r.line;
            m.uncertain = r.uncertain;
            m.mips = r.mips;
            m.layers = r.layers;
            return m;
        }
    }
    if (p.def) {
        m.rule = -2;
        m.policy = p.def->policy;
        m.when = p.def->when;
        m.line = p.def->line;
        m.uncertain = p.def->uncertain;
        m.mips = p.def->mips;
        m.layers = p.def->layers;
    }
    return m;
}

// P6.3: usage that makes an image a candidate on its own (colour / depth-stencil attachment, storage).
inline bool candidate_usage(uint32_t usage) { return (usage & (0x10u | 0x20u | 0x8u)) != 0; }
// Candidacy at vkCreateImage (no name yet): the usage, or a rule whose selectors other than name= all hold.
inline bool is_candidate(const Profile* p, const ImageDesc& d, std::string_view sig, uint32_t ord) {
    if (candidate_usage(d.usage)) return true;
    if (!p) return false;
    const int32_t rc = find_recon(*p, sig, ord, {});
    for (const Rule& r : p->rules)
        if (selector_holds(r.sel, *p, d, sig, ord, {}, rc, true)) return true;
    return false;
}

// ---- canonical dump (the parser agreement test: wdb_profile_check and afr_profile.py dump print the same) -----
inline std::string quote(std::string_view s) {
    std::string o = "\"";
    for (char c : s) {
        if (c == '"' || c == '\\') o.push_back('\\');
        o.push_back(c);
    }
    o.push_back('"');
    return o;
}
inline std::string dump_rule(const char* dir, const Rule& r) {
    const Selector& s = r.sel;
    char buf[256];
    std::snprintf(buf, sizeof buf, " ord=%lld w=%u h=%u d=%u mips=%u layers=%u samples=%u usage_has=0x%x recon=%s policy=%s when=%s\n",
                  static_cast<long long>(s.ord), s.w, s.h, s.d, s.mips, s.layers, s.samples, s.usage_has, to_string(s.recon),
                  to_string(r.policy), to_string(r.when));
    std::string o = std::string(dir) + " line=" + std::to_string(r.line) + " name=" + quote(s.name_glob) + " sig=" + quote(s.sig_glob) +
                    " format=" + quote(s.format) + buf;
    o.pop_back();  // the newline: rulings 64 / 65 append
    return o + " evidence=" + (r.uncertain ? "uncertain" : "needed") + " need_mips=" + r.mips.text() + " need_layers=" + r.layers.text() + "\n";
}
inline std::string dump_profile(const Profile& p) {
    std::string o;
    o += "version " + std::to_string(p.version) + "\n";
    o += "fatal " + std::string(p.fatal ? "1 " : "0 ") + quote(p.fatal_reason) + "\n";
    if (p.fatal) return o;
    o += "flags name_rules=" + std::to_string(p.has_name_rules ? 1 : 0) + " transfer=" + std::to_string(p.has_transfer ? 1 : 0) +
         " recon_rules=" + std::to_string(p.has_recon_rules ? 1 : 0) + "\n";
    for (const Rule& r : p.rules) o += dump_rule("rule", r);
    if (p.def) o += dump_rule("default", *p.def);
    for (const ReconEntry& e : p.recon)
        o += "recon line=" + std::to_string(e.line) + " sig=" + quote(e.sig) + " name=" + quote(e.name) + " ord=" +
             std::to_string(e.ord) + " bytes=" + std::to_string(e.bytes) + " class=" + to_string(e.cls) + "\n";
    for (const std::string& e : p.errors) o += "error " + e + "\n";
    return o;
}

}  // namespace wdb::mirror::afr::dep
