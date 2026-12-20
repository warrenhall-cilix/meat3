// Pure, dependency-free logic shared by the WDB probe tools (no Vulkan, no OS calls), so it can be
// unit-tested natively: PRNG, statistics, allocation-pattern generator, size parsing, verdicts.
#pragma once

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>
#include <vector>

namespace wdbt {

constexpr uint64_t KiB = 1024;
constexpr uint64_t MiB = 1024 * KiB;
constexpr uint64_t GiB = 1024 * MiB;

// xoshiro256** seeded through splitmix64: reproducible across platforms and runs.
class Rng {
public:
    explicit Rng(uint64_t seed) {
        uint64_t x = seed;
        for (uint64_t& v : s_) {
            x += 0x9e3779b97f4a7c15ULL;
            uint64_t z = x;
            z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
            z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
            v = z ^ (z >> 31);
        }
    }
    uint64_t next() {
        const uint64_t r = rotl(s_[1] * 5, 7) * 9;
        const uint64_t t = s_[1] << 17;
        s_[2] ^= s_[0];
        s_[3] ^= s_[1];
        s_[1] ^= s_[2];
        s_[0] ^= s_[3];
        s_[2] ^= t;
        s_[3] = rotl(s_[3], 45);
        return r;
    }
    // Uniform in [0, n); n == 0 returns 0. Rejection sampling avoids modulo bias.
    uint64_t below(uint64_t n) {
        if (n == 0) return 0;
        const uint64_t lim = UINT64_MAX - (UINT64_MAX % n);
        uint64_t v;
        do { v = next(); } while (v >= lim);
        return v % n;
    }
    // Uniform integer in [lo, hi] inclusive.
    uint64_t range(uint64_t lo, uint64_t hi) { return lo + below(hi - lo + 1); }
    double unit() { return static_cast<double>(next() >> 11) * (1.0 / 9007199254740992.0); }  // [0,1)
    bool chance(double p) { return unit() < p; }
    // Log-uniform in [lo, hi] (lo >= 1).
    double log_uniform(double lo, double hi) { return std::exp(std::log(lo) + unit() * (std::log(hi) - std::log(lo))); }

private:
    static uint64_t rotl(uint64_t x, int k) { return (x << k) | (x >> (64 - k)); }
    uint64_t s_[4];
};

// Deterministic per-(id, index) 32-bit pattern word.
inline uint32_t pat_word(uint64_t id, uint64_t idx) {
    uint64_t z = id * 0x9e3779b97f4a7c15ULL + idx * 0xd1b54a32d192ed03ULL + 0x632be59bd9b4e019ULL;
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return static_cast<uint32_t>((z ^ (z >> 31)) >> 16);
}

// Sample statistics with linearly interpolated percentiles.
class Stats {
public:
    void add(double v) { v_.push_back(v); sorted_ = false; }
    size_t size() const { return v_.size(); }
    bool empty() const { return v_.empty(); }
    double min() const { return empty() ? 0.0 : *std::min_element(v_.begin(), v_.end()); }
    double max() const { return empty() ? 0.0 : *std::max_element(v_.begin(), v_.end()); }
    double mean() const {
        if (empty()) return 0.0;
        double s = 0;
        for (double v : v_) s += v;
        return s / static_cast<double>(v_.size());
    }
    double percentile(double p) const {  // p in [0,100]
        if (empty()) return 0.0;
        if (!sorted_) { std::sort(v_.begin(), v_.end()); sorted_ = true; }
        const double pos = std::clamp(p, 0.0, 100.0) / 100.0 * static_cast<double>(v_.size() - 1);
        const size_t lo = static_cast<size_t>(std::floor(pos));
        const size_t hi = std::min(lo + 1, v_.size() - 1);
        const double f = pos - static_cast<double>(lo);
        return v_[lo] + (v_[hi] - v_[lo]) * f;
    }

private:
    mutable std::vector<double> v_;
    mutable bool sorted_ = false;
};

// ---- Allocation pattern ----------------------------------------------------------------------

struct PlanOp {
    enum Kind : uint8_t { Alloc, Free } kind;
    uint32_t id;
    uint64_t size;  // bytes (Alloc) or the size of the freed allocation (Free)
};

struct PlanParams {
    uint32_t count = 5000;          // number of allocations
    uint64_t seed = 1;
    uint64_t min_size = 4 * KiB;
    uint64_t max_size = 256 * MiB;
    uint64_t budget = 6 * GiB;      // max live bytes
    double free_prob = 0.35;        // chance of an extra random free after each allocation
    uint64_t granule = 4 * KiB;     // sizes are rounded up to a multiple of this
};

inline std::vector<PlanOp> make_plan(const PlanParams& p) {
    Rng rng(p.seed);
    std::vector<PlanOp> ops;
    struct Live { uint32_t id; uint64_t size; };
    std::vector<Live> live;
    uint64_t live_bytes = 0;
    const uint64_t g = p.granule ? p.granule : 1;
    const uint64_t hi_cap = std::max(p.min_size, std::min(p.max_size, p.budget));
    auto free_random = [&] {
        const size_t i = static_cast<size_t>(rng.below(live.size()));
        ops.push_back({PlanOp::Free, live[i].id, live[i].size});
        live_bytes -= live[i].size;
        live[i] = live.back();
        live.pop_back();
    };
    for (uint32_t id = 0; id < p.count; ++id) {
        double d = rng.log_uniform(static_cast<double>(p.min_size), static_cast<double>(hi_cap));
        uint64_t size = (static_cast<uint64_t>(d) + g - 1) / g * g;
        size = std::clamp(size, p.min_size, hi_cap);
        while (!live.empty() && live_bytes + size > p.budget) free_random();
        ops.push_back({PlanOp::Alloc, id, size});
        live.push_back({id, size});
        live_bytes += size;
        if (!live.empty() && rng.chance(p.free_prob)) free_random();
    }
    return ops;
}

struct PlanStats {
    uint32_t allocs = 0, frees = 0, peak_live_count = 0, final_live = 0;
    uint64_t peak_live_bytes = 0, total_alloc_bytes = 0;
};

inline PlanStats summarise_plan(const std::vector<PlanOp>& ops) {
    PlanStats s;
    uint64_t live = 0;
    uint32_t n = 0;
    for (const PlanOp& o : ops) {
        if (o.kind == PlanOp::Alloc) {
            ++s.allocs; ++n; live += o.size; s.total_alloc_bytes += o.size;
        } else {
            ++s.frees; --n; live -= o.size;
        }
        s.peak_live_bytes = std::max(s.peak_live_bytes, live);
        s.peak_live_count = std::max(s.peak_live_count, n);
    }
    s.final_live = n;
    return s;
}

// ---- Parsing ----------------------------------------------------------------------------------

// Unsigned integer with an optional binary suffix K/M/G (case-insensitive, optional trailing "iB"/"B").
inline std::optional<uint64_t> parse_u64(const std::string& s) {
    if (s.empty()) return std::nullopt;
    size_t i = 0;
    uint64_t v = 0;
    bool any = false;
    int base = 10;
    if (s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) { base = 16; i = 2; }
    for (; i < s.size(); ++i) {
        const char c = s[i];
        int d;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (base == 16 && c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (base == 16 && c >= 'A' && c <= 'F') d = c - 'A' + 10;
        else break;
        if (v > (UINT64_MAX - static_cast<uint64_t>(d)) / static_cast<uint64_t>(base)) return std::nullopt;
        v = v * static_cast<uint64_t>(base) + static_cast<uint64_t>(d);
        any = true;
    }
    if (!any) return std::nullopt;
    std::string suf = s.substr(i);
    for (char& c : suf) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    uint64_t mul = 1;
    if (suf.empty() || suf == "b") mul = 1;
    else if (suf == "k" || suf == "kb" || suf == "kib") mul = KiB;
    else if (suf == "m" || suf == "mb" || suf == "mib") mul = MiB;
    else if (suf == "g" || suf == "gb" || suf == "gib") mul = GiB;
    else return std::nullopt;
    if (base == 16 && mul != 1) return std::nullopt;
    if (v > UINT64_MAX / mul) return std::nullopt;
    return v * mul;
}

// ---- Memory budgets ---------------------------------------------------------------------------

// MemAvailable from /proc/meminfo text, in bytes; 0 when the line is missing or unparsable.
inline uint64_t parse_meminfo_available(const std::string& text) {
    const std::string key = "MemAvailable:";
    size_t pos = 0;
    while (pos < text.size()) {
        size_t eol = text.find('\n', pos);
        if (eol == std::string::npos) eol = text.size();
        if (text.compare(pos, key.size(), key) == 0) {
            const char* p = text.c_str() + pos + key.size();
            char* end = nullptr;
            const unsigned long long kib = std::strtoull(p, &end, 10);
            return end == p ? 0 : kib * 1024ULL;
        }
        pos = eol + 1;
    }
    return 0;
}

struct HeapBudgetIn {
    bool have_budget = false;      // VK_EXT_memory_budget numbers are valid
    uint64_t heap_size = 0, budget = 0, usage = 0;
    bool host_backed = false;      // not discrete VRAM: the heap is (or is carved from) system RAM
    uint64_t mem_available = 0;    // /proc/meminfo MemAvailable in bytes; 0 = unknown
    uint32_t sharers = 1;          // devices of the probe allocating from this same heap (same-device runs: 2)
};

struct HeapBudgetOut {
    uint64_t bytes = 0;
    std::string why;
};

// Most a probe may hold live in one heap, per device: 60% of the headroom the driver reports
// (heapBudget - heapUsage; without VK_EXT_memory_budget 25% of the heap size), divided between sharers. Host
// backed heaps are further capped at 25% of MemAvailable divided between A and B (512 MiB when unknown).
inline HeapBudgetOut safe_heap_bytes(const HeapBudgetIn& h) {
    HeapBudgetOut o;
    uint64_t base;
    if (h.have_budget) {
        base = h.budget > h.usage ? h.budget - h.usage : 0;
        o.why = "60% of heapBudget-heapUsage";
    } else {
        base = h.heap_size / 4;
        o.why = "no VK_EXT_memory_budget: 60% of 25% of heap";
    }
    base = base / 5 * 3;
    if (h.sharers > 1) {
        base /= h.sharers;
        o.why += ", split " + std::to_string(h.sharers) + " ways (same heap)";
    }
    if (h.host_backed) {
        const uint64_t cap = h.mem_available ? h.mem_available / 4 / 2 : 512 * MiB;
        if (cap < base) {
            base = cap;
            o.why = h.mem_available ? "capped at 25% of MemAvailable shared by A and B" : "MemAvailable unknown: capped at 512 MiB";
        }
    }
    o.bytes = base;
    return o;
}

// ---- Verdicts ---------------------------------------------------------------------------------

struct BdaCounts {
    bool supported = true;          // capture/replay supported and enabled on both devices
    uint64_t attempts = 0;          // replay attempts on B
    uint64_t invalid_opaque = 0;    // VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS
    uint64_t other_errors = 0;      // any other failure on A or B
    uint64_t mismatches = 0;        // B address != A address
    uint64_t verify_ok = 0, verify_bad = 0;    // shader read on B
    uint64_t inverse_ok = 0, inverse_bad = 0;  // shader read on A
};

inline bool bda_pass(const BdaCounts& c) {
    return c.supported && c.attempts > 0 && c.invalid_opaque == 0 && c.other_errors == 0 && c.mismatches == 0 &&
           c.verify_bad == 0 && c.inverse_bad == 0 && c.verify_ok > 0;
}

// Per-scenario outcome. status: pass | fail | skip (no memory type / budget too small) | not_run (--scenarios).
struct ScenarioResult {
    std::string name, status = "not_run", why;
};

// Overall pass needs devlocal to have run and passed; a failed scenario that ran fails it, a skipped or
// not-run hostvis/rebar does not.
inline std::string overall_failure(const std::vector<ScenarioResult>& scs) {
    bool dev_ok = false;
    for (const ScenarioResult& sc : scs) {
        if (sc.name == "devlocal") dev_ok = sc.status == "pass";
        if (sc.status == "fail") return "scenario " + sc.name + " failed" + (sc.why.empty() ? "" : ": " + sc.why);
    }
    if (!dev_ok) return "devlocal scenario did not run and pass (required)";
    return "";
}

// hostshare: "pass" when every tested size round-tripped both ways, "skip" when the platform cannot
// export/import at all, else "fail".
inline const char* hostshare_verdict(bool supported, uint32_t sizes_tested, uint32_t sizes_ok) {
    if (!supported) return "skip";
    return (sizes_tested > 0 && sizes_ok == sizes_tested) ? "pass" : "fail";
}

enum class Placement { Unknown, Vram, Gtt };

inline const char* placement_name(Placement p) {
    return p == Placement::Vram ? "vram" : p == Placement::Gtt ? "gtt" : "unknown";
}

// Where did `size` bytes end up, judging by usage deltas (bytes; may be negative)? >= 90% in one pool and
// < 50% in the other decides; anything else is unknown.
inline Placement classify_placement(uint64_t size, int64_t vram_delta, int64_t gtt_delta) {
    const double s = static_cast<double>(size);
    const double v = static_cast<double>(vram_delta), g = static_cast<double>(gtt_delta);
    if (v >= 0.9 * s && g < 0.5 * s) return Placement::Vram;
    if (g >= 0.9 * s && v < 0.5 * s) return Placement::Gtt;
    return Placement::Unknown;
}

// PCIe payload ceiling in GB/s for a sysfs link string ("16.0 GT/s PCIe") and width; 0 when unknown.
inline double pcie_ceiling_gbps(const std::string& speed, int width) {
    if (width <= 0) return 0;
    char* end = nullptr;
    const double gt = std::strtod(speed.c_str(), &end);
    if (end == speed.c_str() || gt <= 0) return 0;
    const double enc = gt >= 8.0 ? 128.0 / 130.0 : 0.8;  // gen1/2 use 8b/10b, gen3+ 128b/130b
    return gt * width * enc / 8.0;
}

// Cross-check of a usage-delta placement claim against measured bandwidth. Device-wide counters are noisy
// (compositor, game), so a claim whose throughput cannot have crossed the link is downgraded to unknown.
// `link_gbps` is the slower endpoint's ceiling (0 = unknown: only an absolute PCIe 5.0 x16 sanity bound is
// used). With `no_link` (A and B are one device) the check is skipped: nothing crosses a link.
inline Placement crosscheck_placement(Placement claimed, double gbps, double link_gbps, bool no_link, std::string* reason) {
    if (claimed == Placement::Unknown || no_link || gbps <= 0) return claimed;
    constexpr double kPcie5x16 = 63.0, kSlack = 1.25;
    const double ceil = (link_gbps > 0 ? link_gbps : kPcie5x16) * kSlack;
    if (gbps > ceil) {
        char b[200];
        std::snprintf(b, sizeof b, "%s placement claimed but %.1f GB/s exceeds the %.1f GB/s %s ceiling: the copy did "
                      "not cross the link, so the counters are not trustworthy", placement_name(claimed), gbps,
                      link_gbps > 0 ? link_gbps : kPcie5x16, link_gbps > 0 ? "measured-link" : "PCIe 5.0 x16");
        *reason = b;
        return Placement::Unknown;
    }
    // Vice versa: a "VRAM peer access" that crawls below 1% of the link behaves like a system-memory bounce.
    if (claimed == Placement::Vram && link_gbps > 0 && gbps < 0.01 * link_gbps) {
        char b[200];
        std::snprintf(b, sizeof b, "vram placement claimed but only %.2f GB/s on a %.1f GB/s link: throughput does "
                      "not match a direct P2P path", gbps, link_gbps);
        *reason = b;
        return Placement::Unknown;
    }
    return claimed;
}

struct ModeResult {
    bool ok = false;
    Placement placement = Placement::Unknown;
    double gbps = 0;
};

// p2p: a VRAM-exported buffer (mode a or b) worked and verifiably stayed in VRAM. unknown_placement: a VRAM
// mode worked but placement could not be determined (no usable usage counters / ambiguous deltas), so the
// throughput numbers must decide. sysmem_bounce: only the system-memory path works, or the VRAM modes
// provably migrated to GTT. fail: nothing worked.
inline const char* p2p_verdict(const ModeResult& a, const ModeResult& b, const ModeResult& c) {
    if ((a.ok && a.placement == Placement::Vram) || (b.ok && b.placement == Placement::Vram)) return "p2p";
    if ((a.ok && a.placement == Placement::Unknown) || (b.ok && b.placement == Placement::Unknown))
        return "unknown_placement";
    if (c.ok || a.ok || b.ok) return "sysmem_bounce";
    return "fail";
}

inline int p2p_rank(const std::string& v) {
    return v == "p2p" ? 3 : v == "unknown_placement" ? 2 : v == "sysmem_bounce" ? 1 : 0;
}

// Overall verdict across sizes = the worst per-size verdict ("fail" if there are none).
inline std::string p2p_overall(const std::vector<std::string>& per_size) {
    if (per_size.empty()) return "fail";
    std::string worst = per_size[0];
    for (const std::string& v : per_size)
        if (p2p_rank(v) < p2p_rank(worst)) worst = v;
    return worst;
}

inline double fps_from_gbps(double gbps, uint64_t bytes) {
    return bytes ? gbps * 1e9 / static_cast<double>(bytes) : 0.0;
}

// ---- p2p_bench frame sizes ----
// Primary frames are the target display (default 2560x1440); 5120x1440 is measured in the same run for reference.
constexpr uint64_t kP2pRefW = 5120, kP2pRefH = 1440;

struct FrameSpec {
    std::string tag;  // "rgba8", "rgba16f", "custom"; reference frames "ref_rgba8", "ref_rgba16f"
    uint64_t w = 0, h = 0;  // 0 for custom
    uint64_t bytes = 0;
    bool reference = false;
};

// --size rgba8|rgba16f|both at w x h, followed by the same formats at 5120x1440 tagged as reference (none when the
// primary already is 5120x1440). Any other --size is a byte count (K/M suffix, >= 4096, multiple of 4) with no
// reference. Empty on a bad size.
inline std::vector<FrameSpec> p2p_frames(const std::string& size, uint64_t w, uint64_t h) {
    std::vector<FrameSpec> out;
    const bool r8 = size == "both" || size == "rgba8", r16 = size == "both" || size == "rgba16f";
    if (r8 || r16) {
        if (!w || !h) return out;
        const bool ref = !(w == kP2pRefW && h == kP2pRefH);
        if (r8) out.push_back({"rgba8", w, h, w * h * 4, false});
        if (r16) out.push_back({"rgba16f", w, h, w * h * 8, false});
        if (ref && r8) out.push_back({"ref_rgba8", kP2pRefW, kP2pRefH, kP2pRefW * kP2pRefH * 4, true});
        if (ref && r16) out.push_back({"ref_rgba16f", kP2pRefW, kP2pRefH, kP2pRefW * kP2pRefH * 8, true});
        return out;
    }
    const auto v = parse_u64(size);
    if (v && *v >= 4096 && *v % 4 == 0) out.push_back({"custom", 0, 0, *v, false});
    return out;
}

// ---- select_devices: GPU A when neither --gpu-a nor WDB_GPU_A names one ----
// One sysfs PCI GPU that has a Vulkan physical device (`phys` is its index in Instance::phys), in sysfs order.
struct GpuACand {
    int phys = -1;
    uint32_t vendor = 0;
    bool boot_vga = false;
    bool discrete = false;  // VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU
};
enum class GpuAWhy { BootVgaAmd, BootVgaDiscrete, Index, None };

// The boot_vga AMD GPU; else a boot_vga discrete GPU of any vendor (an NVIDIA machine, where the loader's index 0 could be
// llvmpipe); else the device index. A boot_vga iGPU (the monitor on the motherboard) is never taken ahead of the index, which
// the loader fills discrete-first, so the discrete card is not swapped for the iGPU. -1 / None when the index is out of range.
inline int default_gpu_a(const std::vector<GpuACand>& gpus, int device_index, int phys_count, GpuAWhy* why) {
    for (const GpuACand& g : gpus)
        if (g.phys >= 0 && g.boot_vga && g.vendor == 0x1002) return *why = GpuAWhy::BootVgaAmd, g.phys;
    for (const GpuACand& g : gpus)
        if (g.phys >= 0 && g.boot_vga && g.discrete) return *why = GpuAWhy::BootVgaDiscrete, g.phys;
    if (device_index >= 0 && device_index < phys_count) return *why = GpuAWhy::Index, device_index;
    *why = GpuAWhy::None;
    return -1;
}

// Decimal megabytes with one decimal: 14745600 -> "14.7 MB".
inline std::string frame_mb(uint64_t bytes) {
    char b[32];
    std::snprintf(b, sizeof b, "%.1f MB", static_cast<double>(bytes) / 1e6);
    return b;
}

}  // namespace wdbt
