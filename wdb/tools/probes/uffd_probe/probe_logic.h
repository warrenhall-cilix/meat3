// uffd_probe: pure, platform-independent logic (statistics, dirty-set comparison,
// key=value formatting, verdict thresholds). Header-only so it can be unit-tested
// on any host; everything Linux-specific lives in uffd_probe.cpp.
#pragma once

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

namespace uffdprobe {

// ---- statistics ---------------------------------------------------------------------------

struct Stats {
    uint64_t count = 0;
    double mean = 0;
    uint64_t p50 = 0;
    uint64_t p99 = 0;
    uint64_t max = 0;
};

// Nearest-rank percentile of an ascending-sorted sample set; p in [0,100]. Empty -> 0.
inline uint64_t percentile_sorted(const std::vector<uint64_t>& sorted, double p) {
    if (sorted.empty()) return 0;
    if (p <= 0) return sorted.front();
    if (p >= 100) return sorted.back();
    const double rank = std::ceil(p / 100.0 * static_cast<double>(sorted.size()));
    size_t idx = rank < 1.0 ? 0 : static_cast<size_t>(rank) - 1;
    if (idx >= sorted.size()) idx = sorted.size() - 1;
    return sorted[idx];
}

// Sorts `samples` in place.
inline Stats compute_stats(std::vector<uint64_t>& samples) {
    Stats s;
    if (samples.empty()) return s;
    std::sort(samples.begin(), samples.end());
    long double sum = 0;
    for (uint64_t v : samples) sum += static_cast<long double>(v);
    s.count = samples.size();
    s.mean = static_cast<double>(sum / static_cast<long double>(samples.size()));
    s.p50 = percentile_sorted(samples, 50);
    s.p99 = percentile_sorted(samples, 99);
    s.max = samples.back();
    return s;
}

// ---- deterministic RNG and write-set selection --------------------------------------------

class Rng {
public:
    explicit Rng(uint64_t seed) : s_(seed ? seed : 0x9E3779B97F4A7C15ull) {}
    uint64_t next() {  // xorshift64*
        s_ ^= s_ >> 12;
        s_ ^= s_ << 25;
        s_ ^= s_ >> 27;
        return s_ * 0x2545F4914F6CDD1Dull;
    }
    uint64_t below(uint64_t n) { return n ? next() % n : 0; }

private:
    uint64_t s_;
};

// Fisher-Yates shuffle of 0..n-1.
inline std::vector<uint32_t> make_permutation(uint32_t n, uint64_t seed) {
    std::vector<uint32_t> p(n);
    for (uint32_t i = 0; i < n; ++i) p[i] = i;
    Rng r(seed);
    for (uint32_t i = n; i > 1; --i) {
        const uint32_t j = static_cast<uint32_t>(r.below(i));
        std::swap(p[i - 1], p[j]);
    }
    return p;
}

// One byte per page, exactly min(k, npages) of them set, chosen pseudo-randomly.
inline std::vector<uint8_t> random_subset(uint32_t npages, uint32_t k, uint64_t seed) {
    std::vector<uint8_t> out(npages, 0);
    const std::vector<uint32_t> p = make_permutation(npages, seed);
    for (uint32_t i = 0; i < std::min(k, npages); ++i) out[p[i]] = 1;
    return out;
}

// ---- dirty-set comparison -----------------------------------------------------------------

struct DirtyDiff {
    uint64_t expected = 0;  // pages written
    uint64_t reported = 0;  // pages the tracker reported
    uint64_t missing = 0;   // written but not reported (data-loss class of error)
    uint64_t extra = 0;     // reported but not written (harmless over-copy)
    int64_t first_bad = -1; // index of the first differing page, -1 if none
    bool exact() const { return missing == 0 && extra == 0; }
};

// Both vectors are one byte per page (non-zero = dirty). A shorter vector is padded with zeros.
inline DirtyDiff compare_dirty(const std::vector<uint8_t>& expected, const std::vector<uint8_t>& actual) {
    DirtyDiff d;
    const size_t n = std::max(expected.size(), actual.size());
    for (size_t i = 0; i < n; ++i) {
        const bool e = i < expected.size() && expected[i] != 0;
        const bool a = i < actual.size() && actual[i] != 0;
        d.expected += e;
        d.reported += a;
        if (e && !a) ++d.missing;
        if (!e && a) ++d.extra;
        if (e != a && d.first_bad < 0) d.first_bad = static_cast<int64_t>(i);
    }
    return d;
}

// ---- key=value output ---------------------------------------------------------------------

inline std::string sanitise_key(std::string_view k) {
    std::string out(k);
    for (char& c : out) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                        c == '_' || c == '.' || c == '-';
        if (!ok) c = '_';
    }
    return out;
}

// "key=value\n"; newlines in the value become spaces so every record stays on one line.
inline std::string kv_line(std::string_view key, std::string_view value) {
    std::string out = sanitise_key(key);
    out += '=';
    for (char c : value) out += (c == '\n' || c == '\r') ? ' ' : c;
    out += '\n';
    return out;
}

// Parses "key=value" (trailing newline allowed). Comment lines ("#...") and lines without '=' fail.
inline bool parse_kv(std::string_view line, std::string* key, std::string* value) {
    while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.remove_suffix(1);
    if (line.empty() || line.front() == '#') return false;
    const size_t eq = line.find('=');
    if (eq == std::string_view::npos || eq == 0) return false;
    *key = std::string(line.substr(0, eq));
    *value = std::string(line.substr(eq + 1));
    return true;
}

inline std::string fmt_double(double v, int prec = 3) {
    if (std::isnan(v)) return "nan";
    char buf[64];
    std::snprintf(buf, sizeof buf, "%.*f", prec, v);
    return buf;
}

inline std::string hex64(uint64_t v) {
    char buf[32];
    std::snprintf(buf, sizeof buf, "0x%llx", static_cast<unsigned long long>(v));
    return buf;
}

// Value of "Key:\tvalue" in /proc/self/status-style text; "" if absent.
inline std::string status_field(std::string_view text, std::string_view key) {
    size_t pos = 0;
    while (pos < text.size()) {
        size_t eol = text.find('\n', pos);
        if (eol == std::string_view::npos) eol = text.size();
        const std::string_view line = text.substr(pos, eol - pos);
        if (line.size() > key.size() && line.substr(0, key.size()) == key && line[key.size()] == ':') {
            std::string_view v = line.substr(key.size() + 1);
            while (!v.empty() && (v.front() == ' ' || v.front() == '\t')) v.remove_prefix(1);
            while (!v.empty() && (v.back() == ' ' || v.back() == '\t')) v.remove_suffix(1);
            return std::string(v);
        }
        pos = eol + 1;
    }
    return "";
}

inline const char* errno_name(int e) {
    switch (e) {
        case 0: return "OK";
        case EPERM: return "EPERM";
        case ENOENT: return "ENOENT";
        case EINTR: return "EINTR";
        case EIO: return "EIO";
        case EAGAIN: return "EAGAIN";
        case ENOMEM: return "ENOMEM";
        case EACCES: return "EACCES";
        case EFAULT: return "EFAULT";
        case EBUSY: return "EBUSY";
        case EEXIST: return "EEXIST";
        case ENODEV: return "ENODEV";
        case EINVAL: return "EINVAL";
        case EMFILE: return "EMFILE";
        case ENFILE: return "ENFILE";
        case ENOTTY: return "ENOTTY";
        case ENOSYS: return "ENOSYS";
        case EOPNOTSUPP: return "EOPNOTSUPP";
        default: return "E?";
    }
}

// ---- verdict ------------------------------------------------------------------------------

struct Candidate {
    std::string name;       // uffd_async | uffd_sync | soft_dirty
    bool available = false; // the mechanism could be armed at all
    bool exact = false;     // dirty set matched the written set exactly
    bool kread_ok = false;  // read(2) into a protected page succeeded and was tracked
    double overhead_ms = std::numeric_limits<double>::quiet_NaN();  // per-frame, worst of seq/rand at 32 MiB
};

struct Thresholds {
    double max_overhead_ms_32mib = 1.0;  // reject a path above this per-frame overhead at 32 MiB dirty
};

struct Verdict {
    std::string path = "none";
    std::string reason;
    std::string best_effort = "none";  // lowest-overhead candidate that is correct, even if too slow
};

// `cands` is in preference order. The first that is available, exact, kread-safe and within
// the overhead threshold wins; otherwise "none" (with the best correct-but-slow path reported).
inline Verdict choose_path(const std::vector<Candidate>& cands, const Thresholds& th) {
    Verdict v;
    std::string rejects;
    double best = std::numeric_limits<double>::infinity();
    for (const Candidate& c : cands) {
        std::string why;
        if (!c.available) why = "not available";
        else if (!c.exact) why = "dirty set not exact";
        else if (!c.kread_ok) why = "read(2) into protected page fails or is untracked";
        else if (std::isnan(c.overhead_ms)) why = "no throughput data";
        else {
            if (c.overhead_ms < best) { best = c.overhead_ms; v.best_effort = c.name; }
            if (c.overhead_ms > th.max_overhead_ms_32mib)
                why = "overhead " + fmt_double(c.overhead_ms) + " ms > " + fmt_double(th.max_overhead_ms_32mib) + " ms";
        }
        if (why.empty()) {
            v.path = c.name;
            v.reason = "exact, kernel-write safe, per-frame overhead at 32 MiB dirty " +
                       fmt_double(c.overhead_ms) + " ms <= " + fmt_double(th.max_overhead_ms_32mib) + " ms";
            return v;
        }
        if (!rejects.empty()) rejects += "; ";
        rejects += c.name + ": " + why;
    }
    v.reason = "no path qualified (" + rejects + ")";
    return v;
}

}  // namespace uffdprobe
