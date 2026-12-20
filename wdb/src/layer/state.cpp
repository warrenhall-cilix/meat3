#include "layer/state.h"

#include <time.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <map>

#if defined(__linux__)
#include <sys/syscall.h>
#include <unistd.h>
#elif defined(__APPLE__)
#include <pthread.h>
#endif

namespace wdb::recon {

uint64_t mono_ns() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1'000'000'000ull + static_cast<uint64_t>(ts.tv_nsec);
}

uint64_t current_tid() {
#if defined(__linux__)
    return static_cast<uint64_t>(syscall(SYS_gettid));
#elif defined(__APPLE__)
    uint64_t t = 0;
    pthread_threadid_np(nullptr, &t);
    return t;
#else
    return 1;
#endif
}

// ---- NameTable ----
const char* NameTable::prefix(Kind kind) {
    switch (kind) {
        case Semaphore: return "S";
        case Fence: return "F";
        case Swapchain: return "SC";
        case Image: return "I";
        case Queue: return "Q";
        case Memory: return "M";
        case PhysicalDevice: return "PD";
        case kKinds: break;
    }
    return "?";
}

ShortName NameTable::assign(Kind kind, uint64_t handle, uint32_t flags, uint32_t group, const char* custom) {
    std::lock_guard<wdb::UMutex> lock(mu_);
    auto& m = map_[kind];
    auto it = m.find(handle);
    if (it != m.end()) return it->second.name;
    Entry e;
    e.seq = next_seq_[kind]++;
    e.flags = flags;
    e.group = group;
    if (custom) std::snprintf(e.name.s, sizeof e.name.s, "%s", custom);
    else std::snprintf(e.name.s, sizeof e.name.s, "%s%u", prefix(kind), e.seq);
    m.emplace(handle, e);
    return e.name;
}

ShortName NameTable::name(Kind kind, uint64_t handle) { return assign(kind, handle); }

NameTable::Entry NameTable::entry(Kind kind, uint64_t handle) {
    std::lock_guard<wdb::UMutex> lock(mu_);
    auto& m = map_[kind];
    auto it = m.find(handle);
    if (it != m.end()) return it->second;
    Entry e;
    e.seq = next_seq_[kind]++;
    std::snprintf(e.name.s, sizeof e.name.s, "%s%u", prefix(kind), e.seq);
    m.emplace(handle, e);
    return e;
}

std::optional<NameTable::Entry> NameTable::lookup(Kind kind, uint64_t handle) const {
    std::lock_guard<wdb::UMutex> lock(mu_);
    auto it = map_[kind].find(handle);
    if (it == map_[kind].end()) return std::nullopt;
    return it->second;
}

void NameTable::lookup_many(Kind kind, const uint64_t* handles, size_t n, Entry* out, bool* found) const {
    std::lock_guard<wdb::UMutex> lock(mu_);
    for (size_t i = 0; i < n; ++i) {
        auto it = map_[kind].find(handles[i]);
        found[i] = it != map_[kind].end();
        if (found[i]) out[i] = it->second;
    }
}

bool NameTable::contains(Kind kind, uint64_t handle) const {
    std::lock_guard<wdb::UMutex> lock(mu_);
    return map_[kind].count(handle) != 0;
}

bool NameTable::erase(Kind kind, uint64_t handle) {
    std::lock_guard<wdb::UMutex> lock(mu_);
    return map_[kind].erase(handle) != 0;
}

size_t NameTable::erase_group(Kind kind, uint32_t group) {
    std::lock_guard<wdb::UMutex> lock(mu_);
    size_t n = 0;
    for (auto it = map_[kind].begin(); it != map_[kind].end();) {
        if (it->second.group == group) {
            it = map_[kind].erase(it);
            ++n;
        } else {
            ++it;
        }
    }
    return n;
}

size_t NameTable::size(Kind kind) const {
    std::lock_guard<wdb::UMutex> lock(mu_);
    return map_[kind].size();
}

// ---- TrackedFilter ----
void TrackedFilter::probes(uint64_t h, size_t* w1, uint64_t* m1, size_t* w2, uint64_t* m2) {
    uint64_t a = (h >> 3) * 0x9E3779B97F4A7C15ull;
    uint64_t b = (h >> 3) * 0xC2B2AE3D27D4EB4Full + 0x165667B19E3779F9ull;
    uint64_t bit1 = a >> 48;  // 16 bits
    uint64_t bit2 = b >> 48;
    *w1 = static_cast<size_t>(bit1 >> 6);
    *m1 = 1ull << (bit1 & 63);
    *w2 = static_cast<size_t>(bit2 >> 6);
    *m2 = 1ull << (bit2 & 63);
}

void TrackedFilter::add(uint64_t handle) {
    size_t w1, w2;
    uint64_t m1, m2;
    probes(handle, &w1, &m1, &w2, &m2);
    bits_[w1].fetch_or(m1, std::memory_order_relaxed);
    bits_[w2].fetch_or(m2, std::memory_order_relaxed);
}

bool TrackedFilter::maybe(uint64_t handle) const {
    size_t w1, w2;
    uint64_t m1, m2;
    probes(handle, &w1, &m1, &w2, &m2);
    return (bits_[w1].load(std::memory_order_relaxed) & m1) && (bits_[w2].load(std::memory_order_relaxed) & m2);
}

// ---- ViewImageMap ----
void ViewImageMap::insert(uint64_t view, uint64_t image) {
    if (!view) return;
    std::lock_guard<wdb::UMutex> lock(mu_);
    Slot* b = &slots_[bucket(view) * kWays];
    Slot* freeslot = nullptr;
    for (size_t i = 0; i < kWays; ++i) {
        uint64_t k = b[i].view.load(std::memory_order_relaxed);
        if (k == view) {
            b[i].image.store(image, std::memory_order_relaxed);
            return;
        }
        if (k == 0 && !freeslot) freeslot = &b[i];
    }
    if (!freeslot) {
        dropped_.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    freeslot->image.store(image, std::memory_order_relaxed);
    freeslot->view.store(view, std::memory_order_release);
}

void ViewImageMap::erase(uint64_t view) {
    if (!view) return;
    std::lock_guard<wdb::UMutex> lock(mu_);
    Slot* b = &slots_[bucket(view) * kWays];
    for (size_t i = 0; i < kWays; ++i) {
        if (b[i].view.load(std::memory_order_relaxed) == view) b[i].view.store(0, std::memory_order_release);
    }
}

uint64_t ViewImageMap::find(uint64_t view) const {
    if (!view) return 0;
    const Slot* b = &slots_[bucket(view) * kWays];
    for (size_t i = 0; i < kWays; ++i) {
        if (b[i].view.load(std::memory_order_acquire) == view) return b[i].image.load(std::memory_order_relaxed);
    }
    return 0;
}

// ---- feature_origin ----
namespace {

std::string norm(const std::string& s) {
    std::string o;
    for (char c : s) {
        if (c != '_') o += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return o;
}

// ext name "VK_<TAG>_<rest>" -> tag and normalised rest.
bool split_ext(const char* name, std::string* tag, std::string* rest) {
    if (std::strncmp(name, "VK_", 3) != 0) return false;
    const char* p = name + 3;
    const char* us = std::strchr(p, '_');
    if (!us) return false;
    tag->assign(p, static_cast<size_t>(us - p));
    *rest = norm(us + 1);
    return true;
}

struct ExtIndex {
    std::unordered_multimap<std::string, const gen::ExtInfo*> by_body;
    ExtIndex() {
        for (size_t i = 0; i < gen::kExtTableCount; ++i) {
            std::string tag, rest;
            if (split_ext(gen::kExtTable[i].name, &tag, &rest)) by_body.emplace(rest, &gen::kExtTable[i]);
        }
    }
};

}  // namespace

FeatureOrigin feature_origin(const char* struct_name) {
    FeatureOrigin out;
    if (!struct_name) return out;
    static const ExtIndex& index = *new ExtIndex;  // leaked: never destroyed, late threads may still call in
    std::string s(struct_name);
    static const char kPrefix[] = "VkPhysicalDevice";
    if (s.compare(0, sizeof kPrefix - 1, kPrefix) != 0) return out;
    s.erase(0, sizeof kPrefix - 1);
    if (s.size() > 6 && s.compare(0, 6, "Vulkan") == 0 && std::isdigit(static_cast<unsigned char>(s[6])) &&
        s.size() > 8 && s.compare(s.size() - 8, 8, "Features") == 0) {
        out.core_minor = static_cast<uint32_t>(s[7] - '0');  // Vulkan11Features -> 1
        return out;
    }
    size_t f = s.rfind("Features");
    if (f == std::string::npos) return out;
    std::string body = norm(s.substr(0, f));
    std::string tag = s.substr(f + 8);
    if (body.empty()) return out;  // VkPhysicalDeviceFeatures(2): core
    auto range = index.by_body.equal_range(body);
    const gen::ExtInfo* any = nullptr;
    for (auto it = range.first; it != range.second; ++it) {
        std::string t, r;
        split_ext(it->second->name, &t, &r);
        if (!tag.empty()) {
            if (t == tag) {
                out.ext = it->second;
                return out;
            }
        } else if (!any || it->second->promoted_core) {
            any = it->second;  // untagged struct: a promoted feature, prefer the promoted extension
        }
    }
    out.ext = any;
    if (any && any->promoted_core) out.core_minor = (any->promoted_core >> 12) & 0x3ff;
    return out;
}

// ---- SwapchainTracker ----
void SwapchainTracker::on_create(uint64_t sc, uint32_t w, uint32_t h, int32_t present_mode) {
    std::lock_guard<wdb::UMutex> lock(mu_);
    Sc& s = map_[sc];
    s = Sc{};
    s.w = w;
    s.h = h;
    s.present_mode = present_mode;
}

void SwapchainTracker::set_refresh(uint64_t sc, int64_t refresh_ns) {
    std::lock_guard<wdb::UMutex> lock(mu_);
    auto it = map_.find(sc);
    if (it != map_.end()) it->second.refresh_ns = refresh_ns;
}

void summarise_intervals(uint32_t* ns, uint32_t n, SwapchainTracker::Pacing* out) {
    out->samples = n;
    if (!n) {
        out->median_ms = out->p5_ms = out->p95_ms = out->p99_ms = out->hz = 0;
        return;
    }
    std::sort(ns, ns + n);
    // Nearest rank, as tools/log2summary.py pct(): index round(p/100 * (n-1)).
    auto at = [&](double p) { return static_cast<double>(ns[static_cast<uint32_t>(p / 100.0 * (n - 1) + 0.5)]) / 1e6; };
    out->p5_ms = at(5);
    out->median_ms = at(50);
    out->p95_ms = at(95);
    out->p99_ms = at(99);
    out->hz = out->median_ms > 0 ? 1000.0 / out->median_ms : 0;
}

void SwapchainTracker::fill_pacing(uint64_t sc, const Sc& s, Pacing* out) {
    out->sc = sc;
    out->w = s.w;
    out->h = s.h;
    out->present_mode = s.present_mode;
    out->refresh_ns = s.refresh_ns;
    out->presents = s.presents;
}

bool SwapchainTracker::pacing(uint64_t sc, Pacing* out) const {
    uint32_t tmp[kPacingRing];
    uint32_t n = 0;
    {
        std::lock_guard<wdb::UMutex> lock(mu_);
        auto it = map_.find(sc);
        if (it == map_.end()) return false;
        fill_pacing(sc, it->second, out);
        n = it->second.ring_n;
        std::copy(it->second.ring, it->second.ring + n, tmp);
    }
    summarise_intervals(tmp, n, out);
    return true;
}

size_t SwapchainTracker::take_pacing_due(Pacing* out, size_t max) {
    std::vector<uint64_t> due;
    {
        std::lock_guard<wdb::UMutex> lock(mu_);
        for (auto& kv : map_) {
            if (due.size() >= max) break;
            if (kv.second.presents != kv.second.reported_presents) {
                kv.second.reported_presents = kv.second.presents;
                due.push_back(kv.first);
            }
        }
    }
    std::sort(due.begin(), due.end());
    size_t k = 0;
    for (uint64_t sc : due) {
        if (pacing(sc, &out[k])) ++k;
    }
    return k;
}

void SwapchainTracker::on_images(uint64_t sc, uint32_t count) {
    std::lock_guard<wdb::UMutex> lock(mu_);
    auto it = map_.find(sc);
    if (it != map_.end()) it->second.images = count;
}

uint32_t SwapchainTracker::on_acquire(uint64_t sc, uint32_t index, uint64_t now_ns) {
    std::lock_guard<wdb::UMutex> lock(mu_);
    auto it = map_.find(sc);
    if (it == map_.end()) return 0;
    Sc& s = it->second;
    if (index < kMaxImages) {
        if (s.acquire_ns[index] == 0) ++s.outstanding;
        s.acquire_ns[index] = now_ns ? now_ns : 1;
    }
    return s.outstanding;
}

SwapchainTracker::PresentInfo SwapchainTracker::on_present(uint64_t sc, uint32_t index, uint64_t now_ns) {
    PresentInfo p;
    std::lock_guard<wdb::UMutex> lock(mu_);
    auto it = map_.find(sc);
    if (it == map_.end()) return p;
    Sc& s = it->second;
    p.known = true;
    ++s.presents;
    if (s.last_present_ns && now_ns >= s.last_present_ns) {
        const uint64_t dt = now_ns - s.last_present_ns;
        s.ring[s.ring_pos] = dt > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(dt);
        s.ring_pos = (s.ring_pos + 1) % kPacingRing;
        if (s.ring_n < kPacingRing) ++s.ring_n;
    }
    s.last_present_ns = now_ns;
    if (index < kMaxImages && s.acquire_ns[index] != 0) {
        p.had_acquire = true;
        p.latency_ns = now_ns >= s.acquire_ns[index] ? now_ns - s.acquire_ns[index] : 0;
        s.acquire_ns[index] = 0;
        if (s.outstanding) --s.outstanding;
    }
    p.outstanding = s.outstanding;
    p.presents = s.presents;
    return p;
}

void SwapchainTracker::on_destroy(uint64_t sc) {
    std::lock_guard<wdb::UMutex> lock(mu_);
    map_.erase(sc);
}

bool SwapchainTracker::matches_extent(uint32_t w, uint32_t h) const {
    std::lock_guard<wdb::UMutex> lock(mu_);
    for (const auto& kv : map_) {
        if (kv.second.w == w && kv.second.h == h) return true;
    }
    return false;
}

uint32_t SwapchainTracker::outstanding(uint64_t sc) const {
    std::lock_guard<wdb::UMutex> lock(mu_);
    auto it = map_.find(sc);
    return it == map_.end() ? 0 : it->second.outstanding;
}

std::vector<std::pair<uint64_t, uint32_t>> SwapchainTracker::outstanding_all() const {
    std::vector<std::pair<uint64_t, uint32_t>> v;
    std::lock_guard<wdb::UMutex> lock(mu_);
    for (const auto& kv : map_) v.emplace_back(kv.first, kv.second.outstanding);
    std::sort(v.begin(), v.end());
    return v;
}

uint64_t SwapchainTracker::presents(uint64_t sc) const {
    std::lock_guard<wdb::UMutex> lock(mu_);
    auto it = map_.find(sc);
    return it == map_.end() ? 0 : it->second.presents;
}

// ---- CmdSummary ----
void CmdSummary::reset(uint64_t rec_seq) {
    uint64_t keep_pool = pool;
    *this = CmdSummary{};
    pool = keep_pool;
    rec = rec_seq;
}

void CmdSummary::note_target(uint64_t image, uint8_t kind) {
    for (int i = 0; i < ntargets; ++i) {
        if (targets[i].image == image) {
            targets[i].kinds = static_cast<uint8_t>(targets[i].kinds | kind);
            return;
        }
    }
    if (ntargets < kMaxTargets) {
        targets[ntargets].image = image;
        targets[ntargets].kinds = kind;
        ++ntargets;
        return;
    }
    ++dropped_targets;
    if (kind & TK_Swapchain) {  // swapchain images are what we are after: evict a non-swapchain slot
        for (int i = 0; i < ntargets; ++i) {
            if (!(targets[i].kinds & TK_Swapchain)) {
                targets[i].image = image;
                targets[i].kinds = kind;
                return;
            }
        }
    }
}

CmdSummary* CmdSummaryTable::get(uint64_t cb) {
    Shard& s = shard(cb);
    std::lock_guard<wdb::UMutex> lock(s.mu);
    return &s.map[cb];
}

uint64_t CmdSummaryTable::begin(uint64_t cb) {
    uint64_t rec = 0;
    with(cb, [&](CmdSummary& s) {
        rec = s.rec + 1;
        s.reset(rec);
    });
    return rec;
}

CmdSummary CmdSummaryTable::snapshot(uint64_t cb) {
    Shard& s = shard(cb);
    std::lock_guard<wdb::UMutex> lock(s.mu);
    auto it = s.map.find(cb);
    return it == s.map.end() ? CmdSummary{} : it->second;
}

void CmdSummaryTable::erase(uint64_t cb) {
    Shard& s = shard(cb);
    std::lock_guard<wdb::UMutex> lock(s.mu);
    gen_.fetch_add(1, std::memory_order_relaxed);
    s.map.erase(cb);
}

size_t CmdSummaryTable::erase_pool(uint64_t pool) {
    size_t n = 0;
    gen_.fetch_add(1, std::memory_order_relaxed);
    for (Shard& s : shards_) {
        std::lock_guard<wdb::UMutex> lock(s.mu);
        for (auto it = s.map.begin(); it != s.map.end();) {
            if (it->second.pool == pool) {
                it = s.map.erase(it);
                ++n;
            } else {
                ++it;
            }
        }
    }
    return n;
}

size_t CmdSummaryTable::size() const {
    size_t n = 0;
    for (const Shard& s : shards_) {
        std::lock_guard<wdb::UMutex> lock(s.mu);
        n += s.map.size();
    }
    return n;
}

// ---- CmdbufMode / FrameAggregator ----
CmdbufMode parse_cmdbuf_mode(const std::string& in, bool* ok) {
    std::string t;
    for (char c : in) {
        if (!std::isspace(static_cast<unsigned char>(c))) t += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    if (ok) *ok = true;
    if (t == "all") return CmdbufMode::All;
    if (t == "off") return CmdbufMode::Off;
    if (t != "interesting" && !t.empty() && ok) *ok = false;
    return CmdbufMode::Interesting;
}

const char* to_string(CmdbufMode m) {
    switch (m) {
        case CmdbufMode::Interesting: return "interesting";
        case CmdbufMode::All: return "all";
        case CmdbufMode::Off: return "off";
    }
    return "?";
}

FrameTotals& FrameAggregator::slot(uint64_t queue) {
    for (size_t i = 0; i < n_; ++i) {
        if (v_[i].first == queue) return v_[i].second;
    }
    if (n_ == kMaxQueues) return v_[kMaxQueues - 1].second;  // fold the excess into the last slot
    v_[n_] = {queue, FrameTotals{}};
    return v_[n_++].second;
}

void FrameAggregator::add_submit(uint64_t queue) {
    std::lock_guard<wdb::UMutex> lock(mu_);
    ++slot(queue).submits;
}

void FrameAggregator::add_batch(uint64_t queue, uint32_t cmdbufs, uint32_t draws, uint32_t dispatches, uint32_t copies,
                                uint32_t blits, uint32_t barriers) {
    std::lock_guard<wdb::UMutex> lock(mu_);
    FrameTotals& t = slot(queue);
    t.cmdbufs += cmdbufs;
    t.draws += draws;
    t.dispatches += dispatches;
    t.copies += copies;
    t.blits += blits;
    t.barriers += barriers;
}

size_t FrameAggregator::take(Entry* out) {
    size_t k = 0;
    std::lock_guard<wdb::UMutex> lock(mu_);
    for (size_t i = 0; i < n_; ++i) {
        if (v_[i].second.submits || v_[i].second.cmdbufs) out[k++] = v_[i];
        v_[i].second = FrameTotals{};
    }
    std::sort(out, out + k, [](const Entry& a, const Entry& b) { return a.first < b.first; });
    return k;
}

// ---- DeltaCounters ----
void DeltaCounters::add(uint64_t key, uint64_t n) {
    if (key == 0) key = ~0ull;
    size_t start = static_cast<size_t>((key * 0x9E3779B97F4A7C15ull) >> 58) % kSlots;
    for (size_t i = 0; i < kSlots; ++i) {
        Slot& s = slots_[(start + i) % kSlots];
        uint64_t k = s.key.load(std::memory_order_acquire);
        if (k == 0) {
            uint64_t expected = 0;
            if (s.key.compare_exchange_strong(expected, key, std::memory_order_acq_rel)) k = key;
            else k = expected;
        }
        if (k == key) {
            s.count.fetch_add(n, std::memory_order_relaxed);
            return;
        }
    }
    overflow_.fetch_add(n, std::memory_order_relaxed);
}

std::vector<std::pair<uint64_t, uint64_t>> DeltaCounters::drain() {
    std::vector<std::pair<uint64_t, uint64_t>> out;
    for (Slot& s : slots_) {
        uint64_t k = s.key.load(std::memory_order_acquire);
        if (!k) continue;
        uint64_t c = s.count.exchange(0, std::memory_order_relaxed);
        if (c) out.emplace_back(k, c);
    }
    return out;
}

// ---- PeriodicGate / RateLimiter ----
bool PeriodicGate::due(uint64_t now_ns, uint64_t period_ns) {
    uint64_t n = next_.load(std::memory_order_relaxed);
    if (n == 0) {
        next_.compare_exchange_strong(n, now_ns + period_ns);
        return false;
    }
    if (now_ns < n) return false;
    return next_.compare_exchange_strong(n, now_ns + period_ns);
}

bool RateLimiter::allow(uint64_t now_ns) {
    std::lock_guard<wdb::UMutex> lock(mu_);
    if (count_ == 0 && start_ == 0) start_ = now_ns;
    if (now_ns - start_ >= window_) {
        start_ = now_ns;
        count_ = 0;
    }
    if (count_ < max_) {
        ++count_;
        return true;
    }
    ++suppressed_;
    return false;
}

uint64_t RateLimiter::take_suppressed() {
    std::lock_guard<wdb::UMutex> lock(mu_);
    uint64_t s = suppressed_;
    suppressed_ = 0;
    return s;
}

// ---- MemTotals ----
void MemTotals::on_alloc(uint32_t dev, uint32_t type, uint64_t size) {
    std::lock_guard<wdb::UMutex> lock(mu_);
    for (auto& e : v_) {
        if (e.first.dev == dev && e.first.type == type) {
            ++e.second.allocs;
            e.second.bytes += size;
            e.second.dirty = true;
            return;
        }
    }
    Total t;
    t.allocs = 1;
    t.bytes = size;
    t.dirty = true;
    v_.push_back({Key{dev, type}, t});
}

void MemTotals::on_free(uint32_t dev, uint32_t type, uint64_t size) {
    std::lock_guard<wdb::UMutex> lock(mu_);
    for (auto& e : v_) {
        if (e.first.dev == dev && e.first.type == type) {
            ++e.second.frees;
            e.second.freed_bytes += size;
            e.second.dirty = true;
            return;
        }
    }
}

std::vector<std::pair<MemTotals::Key, MemTotals::Total>> MemTotals::drain_dirty() {
    std::vector<std::pair<Key, Total>> out;
    std::lock_guard<wdb::UMutex> lock(mu_);
    for (auto& e : v_) {
        if (!e.second.dirty) continue;
        out.push_back(e);
        e.second.dirty = false;
    }
    std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    return out;
}

}  // namespace wdb::recon
