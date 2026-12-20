// WDB HUD-1: the HUD registry, the device hooks and the sampler thread "wdb-hud" (docs/HUD.md).
//
// Threads: the hooks run on the application's thread at vkCreateDevice / vkDestroyDevice (one registry insert / erase;
// the PCI address query happens at creation only). Everything periodic runs on the sampler thread (SCHED_BATCH, nice 19,
// all but the fault signals blocked): sysfs
// reads through fds kept open (pread at offset 0 into a stack buffer: no allocation per read), fdinfo of the process's
// own DRM fds, the WDB_CONFIG mtime check, and the log lines. The registry mutex is held only to copy the device list
// and take the layer snapshots (no I/O, formatting or logging under it); vkDestroyDevice takes it first, so a snapshot
// never sees a device whose recon / mirror state is being torn down.
//
// Not SCHED_IDLE: under full-core load an idle-class thread can be starved indefinitely, and the sampler is a producer
// of the log ring (src/common/ring.h): preempted between reserve and commit it would stall the writer and make the game
// threads' lines drop (the recon log's no-drop rule), and preempted inside the registry mutex it would stall vkDestroyDevice.
#include "layer/hud/hud.h"

#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#endif

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "common/log.h"
#include "common/sigblock.h"
#include "layer/guard.h"
#include "layer/hud/internal.h"
#include "layer/hud/layout.h"
#include "layer/hud/nvml.h"
#include "layer/recon.h"

extern char** environ;

namespace wdb::hud {
namespace {

constexpr uint64_t kMs = 1000ull * 1000;
constexpr uint64_t kSec = 1000 * kMs;
constexpr uint64_t kEmitPeriodNs = kSec;        // HUD_STATS / HUD_LAYER at most 1 Hz
constexpr uint64_t kFdRescanNs = 10 * kSec;     // /proc/self/fd rescan for DRM fds
constexpr uint64_t kReopenNs = 5 * kSec;        // retry of a card whose sysfs directory was missing

uint64_t now_ns() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * kSec + static_cast<uint64_t>(ts.tv_nsec);
}

// ---- init-time state and the registry (heap-allocated and leaked, like the layer's other registries) -------------
struct Slot {
    char label[4] = "A";  // HUD_STATS gpu=<label>
    std::string bdf;       // "" = unknown (no sysfs data)
    bool alias_a = false;  // mirror same-device B: the same card and DRM client as A ("=A" proc columns)
};
struct DevEntry {
    DeviceData* dev = nullptr;
    uint32_t index = 0;
    bool mirror_mode = false;  // the instance runs WDB_MODE=mirror or afr (with or without a mirror pair behind this device)
    bool afr_mode = false;     // ... and it is afr (HUD_LAYER mode=afr)
    std::vector<Slot> slots;
};
struct Registry {
    std::mutex mu;
    std::vector<DevEntry> devs;
    std::map<std::string, char> recon_labels;  // bdf -> label, first come first served (recon devices)
    bool started = false;
};
Registry& reg() {
    static Registry* r = new Registry;
    return *r;
}

struct Init {
    bool enabled = false;
    Settings settings;               // as at init (period, sysfs root and test BDFs are not reloadable)
    std::vector<std::string> env;    // environment snapshot for live reload (environ is not read from the sampler)
    std::string config_path;         // WDB_CONFIG ("" = no live reload)
    ConfigProcess config_proc;       // $HOME, uid, user namespace: taken at init (getenv is not safe on the sampler thread)
};
Init& ini() {
    static Init* i = new Init;
    return *i;
}

std::atomic<int> g_mode{static_cast<int>(Mode::Off)};
// Live position / scale (HUD-2 reads them when it draws); guarded by g_live_mu.
std::mutex g_live_mu;
Pos g_pos;
int g_scale = 0;

void set_thread_name() {
#if defined(__linux__)
    pthread_setname_np(pthread_self(), "wdb-hud");
#elif defined(__APPLE__)
    pthread_setname_np("wdb-hud");
#endif
}

// ---- line builder ---------------------------------------------------------------------------------------------------
struct Line {
    char buf[1024];
    size_t n = 0;
    WDB_PRINTF(2, 3) void add(const char* fmt, ...) {
        if (n >= sizeof buf - 1) return;
        va_list ap;
        va_start(ap, fmt);
        int w = std::vsnprintf(buf + n, sizeof buf - n, fmt, ap);
        va_end(ap);
        if (w > 0) n = std::min(sizeof buf - 1, n + static_cast<size_t>(w));
    }
    void dash(const char* key) { add(" %s=-", key); }
};

// ---- sysfs ------------------------------------------------------------------------------------------------------------
// One small read of a sysfs attribute from offset 0 (sysfs regenerates the content on every read at offset 0). The
// result is NUL-terminated; -1 with errno on failure. No allocation.
ssize_t read_small(int fd, char* buf, size_t cap) {
    if (fd < 0 || cap < 2) {
        errno = EBADF;
        return -1;
    }
    ssize_t r;
    do {
        r = pread(fd, buf, cap - 1, 0);
    } while (r < 0 && errno == EINTR);
    buf[r > 0 ? r : 0] = 0;
    return r;
}

int open_ro(const std::string& path) { return ::open(path.c_str(), O_RDONLY | O_CLOEXEC); }

std::vector<std::string> list_dir(const std::string& path) {
    std::vector<std::string> out;
    if (DIR* d = opendir(path.c_str())) {
        while (dirent* e = readdir(d)) {
            if (e->d_name[0] != '.') out.emplace_back(e->d_name);
        }
        closedir(d);
    }
    std::sort(out.begin(), out.end());
    return out;
}

// Sources, in HUD_SOURCE order. Each card logs a source's first failure and first success once.
enum Src { kMetrics, kBusy, kVramUsed, kVramTotal, kSclk, kMclk, kTEdge, kTJunc, kTMem, kPowerAvg, kPowerIn, kFan, kSrcCount };
const char* const kSrcName[kSrcCount] = {"gpu_metrics",     "gpu_busy_percent", "mem_info_vram_used", "mem_info_vram_total",
                                         "pp_dpm_sclk",     "pp_dpm_mclk",      "hwmon_temp_edge",    "hwmon_temp_junction",
                                         "hwmon_temp_mem",  "hwmon_power1_average", "hwmon_power1_input", "hwmon_fan1_input"};

// Displayed values, each with the time it was last read successfully (kept for the staleness window).
enum Field { kFBusy, kFGfxAct, kFUmcAct, kFSclk, kFMclk, kFVramUsed, kFVramTotal, kFTEdge, kFTJunc, kFTMem, kFPower, kFFan,
             kFThrottle, kFLinkW, kFLinkS,
             kFTGpu, kFFanPct, kFProcVram,  // NVIDIA (NVML) only: the GPU sensor, fan duty, this process's memory
             kFieldCount };

struct Card {
    std::string bdf, dir, label;
    bool open = false;
    uint64_t retry_ns = 0;
    int fd[kSrcCount];
    std::string why[kSrcCount];  // why the fd could not be opened
    bool told_bad[kSrcCount] = {}, told_ok[kSrcCount] = {};
    double val[kFieldCount] = {};
    uint64_t at[kFieldCount] = {};
    bool metrics_now = false;  // gpu_metrics parsed this cycle (src=metrics)
    // fdinfo
    ClientMap prev, cur;
    uint64_t prev_ns = 0;
    ProcUsage usage;
    ProcTotals tot;
    bool proc_now = false, told_proc_ok = false, told_proc_bad = false;
    // NVIDIA (PCI vendor 0x10de): NVML instead of the amdgpu files and fdinfo (sample_nvml).
    bool nvml = false;
    uint64_t nvml_at = 0;   // when NVML last answered for the card (HUD_STATS src=nvml while not stale)
    bool told_nv_bad = false, told_nv_ok = false;
    std::map<std::string, std::pair<bool, bool>> told_nv_src;  // nvml_* source -> (told bad, told ok)
    Card() { std::fill(std::begin(fd), std::end(fd), -1); }
};

struct FdTrack {
    int info_fd = -1;
    std::string bdf;  // card of the DRM fd ("" = unknown)
};

// What the live reload compares to notice a changed WDB_CONFIG file (config_stamp).
struct ConfigStamp {
    struct timespec mtime{}, ctime{};
    off_t size = -1;
    bool operator==(const ConfigStamp& o) const {
        return mtime.tv_sec == o.mtime.tv_sec && mtime.tv_nsec == o.mtime.tv_nsec && ctime.tv_sec == o.ctime.tv_sec &&
               ctime.tv_nsec == o.ctime.tv_nsec && size == o.size;
    }
};

// Sampler-thread state (touched only by the sampler).
struct Sampler {
    std::map<std::string, Card> cards;  // by bdf
    std::vector<FdTrack> fds;
    uint64_t last_scan_ns = 0, last_emit_ns = 0;
    bool rescan = true;
    ConfigStamp cfg;                // the WDB_CONFIG file as last seen
    std::string cfg_refused;        // why the last re-read was refused ("" = it was not): the WARN is not repeated
    Settings live;  // reloadable knobs as now
    // HUD-2, per device (by DeviceData::index): the present-cost cursor and the samples of the current windows.
    struct DrawDev {
        uint32_t cursor = 0;
        std::vector<uint32_t> cost_1s, cost_10s;  // present-path costs (ns) since the last HUD_LAYER / in the 10 s window
        std::vector<uint32_t> submit_1s;          // of which vkQueueSubmit, since the last HUD_LAYER
        uint64_t window_start_ns = 0;
        bool told_budget = false;
    };
    std::map<uint32_t, DrawDev> draw;
    // AFR, per device (by DeviceData::index): the layer's cumulative AFR counters over about the last second.
    std::map<uint32_t, layout::CounterWindow> afr_rates;
    nvml::Source nv;  // started at the first NVIDIA card
    layout::Batch* batch = new layout::Batch;  // leaked with the sampler
};

constexpr uint64_t kBudgetWindowNs = 10 * kSec;
constexpr uint64_t kRateWindowNs = kSec;  // AFR fps and command-buffer shares: over about the last second
constexpr uint32_t kLogStrip = 44;        // HUD_LAYER afr_strip: the newest frames (the full panel's width)
constexpr uint32_t kBudgetP99Ns = 100 * 1000;  // HUD_BUDGET: present-path p99 above 100 us over 10 s

void source_bad(Card& c, Src s, const std::string& reason) {
    if (c.told_bad[s]) return;
    c.told_bad[s] = true;
    WDB_LOG_INFO("HUD_SOURCE gpu=%s bdf=%s src=%s state=unavailable reason=%s", c.label.c_str(), c.bdf.c_str(), kSrcName[s], reason.c_str());
}
void source_ok(Card& c, Src s) {
    if (c.told_ok[s]) return;
    c.told_ok[s] = true;
    WDB_LOG_INFO("HUD_SOURCE gpu=%s bdf=%s src=%s state=ok", c.label.c_str(), c.bdf.c_str(), kSrcName[s]);
}

std::string errno_reason(const char* what, int e) {
    const char* n = e == ENOENT ? "ENOENT" : e == EACCES ? "EACCES" : e == ENODEV ? "ENODEV" : e == EINVAL ? "EINVAL" : e == EIO ? "EIO" : e == EOPNOTSUPP ? "EOPNOTSUPP" : nullptr;
    return n ? std::string(what) + ":" + n : std::string(what) + ":errno_" + std::to_string(e);
}

void close_card(Card& c) {
    for (int& f : c.fd) {
        if (f >= 0) ::close(f);
        f = -1;
    }
    c.open = false;
}

void open_card(Card& c, const std::string& root, uint64_t now) {
    close_card(c);
    // The address must name a display-class PCI device of the (possibly fake) sysfs tree.
    bool found = false;
    for (const PciGpu& g : enumerate_gpus(root)) {
        if (g.bdf != c.bdf) continue;
        found = true;
        c.nvml = g.vendor == 0x10de;
    }
    if (!found) {
        for (int s = 0; s < kSrcCount; ++s) c.why[s] = "no_display_device_at_bdf";
        c.retry_ns = now + kReopenNs;
        return;
    }
    if (c.nvml) {  // NVIDIA: no amdgpu files to open; NVML answers for the card (sample_nvml)
        c.open = true;
        return;
    }
    const char* files[kSrcCount] = {"gpu_metrics", "gpu_busy_percent", "mem_info_vram_used", "mem_info_vram_total", "pp_dpm_sclk", "pp_dpm_mclk",
                                    nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};
    for (int s = 0; s < kSrcCount; ++s) {
        if (!files[s]) continue;
        c.fd[s] = open_ro(c.dir + files[s]);
        c.why[s] = c.fd[s] < 0 ? errno_reason("open", errno) : "";
    }
    // hwmon: the first hwmonN directory; temperatures by label.
    std::string hw;
    for (const std::string& e : list_dir(c.dir + "hwmon")) {
        if (e.compare(0, 5, "hwmon") == 0) {
            hw = c.dir + "hwmon/" + e + "/";
            break;
        }
    }
    for (int s = kTEdge; s < kSrcCount; ++s) c.why[s] = "no_hwmon";
    if (!hw.empty()) {
        std::vector<TempLabel> labels;
        for (const std::string& e : list_dir(hw)) {
            int idx = 0;
            char tail[16] = {};
            if (std::sscanf(e.c_str(), "temp%d_%15s", &idx, tail) != 2 || std::strcmp(tail, "label") != 0) continue;
            int lf = open_ro(hw + e);
            char buf[64];
            if (lf >= 0 && read_small(lf, buf, sizeof buf) > 0) labels.push_back({idx, buf});
            if (lf >= 0) ::close(lf);
        }
        const TempPick p = pick_temps(labels);
        const int pick[3] = {p.edge, p.junction, p.mem};
        for (int k = 0; k < 3; ++k) {
            const int s = kTEdge + k;
            if (pick[k] < 0) {
                c.why[s] = "no_label";
                continue;
            }
            c.fd[s] = open_ro(hw + "temp" + std::to_string(pick[k]) + "_input");
            c.why[s] = c.fd[s] < 0 ? errno_reason("open", errno) : "";
        }
        const char* more[3] = {"power1_average", "power1_input", "fan1_input"};
        for (int k = 0; k < 3; ++k) {
            const int s = kPowerAvg + k;
            c.fd[s] = open_ro(hw + more[k]);
            c.why[s] = c.fd[s] < 0 ? errno_reason("open", errno) : "";
        }
    }
    c.open = true;
}

// Reads source `s` as a decimal integer. Logs the source's first failure / success.
bool read_int(Card& c, Src s, int64_t* out) {
    if (c.fd[s] < 0) {
        source_bad(c, s, c.why[s].empty() ? "not_open" : c.why[s]);
        return false;
    }
    char buf[64];
    if (read_small(c.fd[s], buf, sizeof buf) <= 0) {
        source_bad(c, s, errno_reason("read", errno));
        return false;
    }
    std::optional<int64_t> v = parse_int(buf);
    if (!v) {
        source_bad(c, s, "parse");
        return false;
    }
    source_ok(c, s);
    *out = *v;
    return true;
}

void put(Card& c, Field f, double v, uint64_t now) {
    c.val[f] = v;
    c.at[f] = now;
}

void sample_card(Card& c, const std::string& root, uint64_t now) {
    c.metrics_now = false;
    if (c.nvml) return;  // NVIDIA: sample_nvml (the vendor is read once, when the card is opened)
    struct stat sb{};
    if (::stat(c.dir.c_str(), &sb) != 0) {  // the device (or the fake tree) went away: keep the last values until stale
        if (c.open) close_card(c);
        for (int s = 0; s < kSrcCount; ++s) source_bad(c, static_cast<Src>(s), "gone");
        return;
    }
    if (!c.open) {
        if (now < c.retry_ns) return;
        open_card(c, root, now);
        if (!c.open) {
            for (int s = 0; s < kSrcCount; ++s) source_bad(c, static_cast<Src>(s), c.why[s]);
            return;
        }
        if (c.nvml) return;  // just found to be NVIDIA
    }
    // gpu_metrics first: it is the fall-back of most fields and decides whether pp_dpm is read at all.
    GpuMetrics m;
    bool have_m = false;
    if (c.fd[kMetrics] < 0) {
        source_bad(c, kMetrics, c.why[kMetrics]);
    } else {
        alignas(8) char buf[512];
        const ssize_t n = read_small(c.fd[kMetrics], buf, sizeof buf);
        if (n < 0) {
            source_bad(c, kMetrics, errno_reason("read", errno));
        } else {
            MetricsHeader h;
            const MetricsResult r = parse_gpu_metrics(buf, static_cast<size_t>(n), &m, &h);
            if (r == MetricsResult::Ok) {
                have_m = true;
                source_ok(c, kMetrics);
            } else if (r == MetricsResult::Revision) {
                source_bad(c, kMetrics, "revision_v" + std::to_string(h.format_revision) + "_" + std::to_string(h.content_revision));
            } else {
                source_bad(c, kMetrics, "short_read_n" + std::to_string(n) + "_size" + std::to_string(h.structure_size));
            }
        }
    }
    c.metrics_now = have_m;
    int64_t v = 0;
    if (read_int(c, kBusy, &v)) put(c, kFBusy, static_cast<double>(v), now);
    else if (have_m && avail(m.gfx_activity)) put(c, kFBusy, m.gfx_activity, now);
    if (read_int(c, kVramUsed, &v)) put(c, kFVramUsed, static_cast<double>(v >> 20), now);
    if (read_int(c, kVramTotal, &v)) put(c, kFVramTotal, static_cast<double>(v >> 20), now);
    if (have_m && avail(m.gfx_activity)) put(c, kFGfxAct, m.gfx_activity, now);
    if (have_m && avail(m.umc_activity)) put(c, kFUmcAct, m.umc_activity, now);
    // Clocks: metrics, else the starred pp_dpm level (read only then).
    auto dpm = [&](Src s, Field f) {
        if (c.fd[s] < 0) {
            source_bad(c, s, c.why[s]);
            return;
        }
        char buf[512];
        if (read_small(c.fd[s], buf, sizeof buf) <= 0) {
            source_bad(c, s, errno_reason("read", errno));
            return;
        }
        if (std::optional<uint32_t> mhz = parse_pp_dpm_current(buf)) {
            source_ok(c, s);
            put(c, f, *mhz, now);
        } else {
            source_bad(c, s, "no_current_level");
        }
    };
    if (have_m && avail(m.cur_gfxclk)) put(c, kFSclk, m.cur_gfxclk, now);
    else dpm(kSclk, kFSclk);
    if (have_m && avail(m.cur_uclk)) put(c, kFMclk, m.cur_uclk, now);
    else dpm(kMclk, kFMclk);
    // Temperatures: hwmon by label (millidegrees), else metrics (degrees).
    const uint16_t mt[3] = {m.temp_edge, m.temp_hotspot, m.temp_mem};
    for (int k = 0; k < 3; ++k) {
        const Src s = static_cast<Src>(kTEdge + k);
        const Field f = static_cast<Field>(kFTEdge + k);
        if (read_int(c, s, &v)) put(c, f, static_cast<double>(v / 1000), now);
        else if (have_m && avail(mt[k])) put(c, f, mt[k], now);
    }
    // Power: hwmon power1_average, else power1_input (microwatts), else metrics (W).
    if (c.fd[kPowerAvg] >= 0 && read_int(c, kPowerAvg, &v)) put(c, kFPower, static_cast<double>(v) / 1e6, now);
    else if (read_int(c, kPowerIn, &v)) put(c, kFPower, static_cast<double>(v) / 1e6, now);
    else if (have_m && avail(m.socket_power)) put(c, kFPower, m.socket_power, now);
    if (c.fd[kPowerAvg] < 0) source_bad(c, kPowerAvg, c.why[kPowerAvg]);
    if (read_int(c, kFan, &v)) put(c, kFFan, static_cast<double>(v), now);
    else if (have_m && avail(m.fan_speed)) put(c, kFFan, m.fan_speed, now);
    // Metrics only.
    if (have_m && avail(m.throttle_status)) put(c, kFThrottle, m.throttle_status, now);
    if (have_m && avail(m.pcie_link_width) && avail(m.pcie_link_speed)) {
        put(c, kFLinkW, m.pcie_link_width, now);
        put(c, kFLinkS, m.pcie_link_speed, now);
    }
}

// ---- fdinfo ---------------------------------------------------------------------------------------------------------
// The card of DRM fd `n`: drm-pdev from its fdinfo, else the character device's sysfs link.
std::string fd_card(int n, const FdInfo& f, const std::string& root) {
    if (!f.pdev.empty()) {
        if (std::optional<Bdf> b = parse_bdf(f.pdev)) return format_bdf(*b);
    }
#if defined(__linux__)
    struct stat sb{};
    if (::stat(("/proc/self/fd/" + std::to_string(n)).c_str(), &sb) == 0 && S_ISCHR(sb.st_mode) && major(sb.st_rdev) == 226) {
        char link[512];
        const std::string p = root + "/dev/char/226:" + std::to_string(minor(sb.st_rdev)) + "/device";
        ssize_t l = readlink(p.c_str(), link, sizeof link - 1);
        if (l > 0) {
            link[l] = 0;
            const char* base = std::strrchr(link, '/');
            if (std::optional<Bdf> b = parse_bdf(base ? base + 1 : link)) return format_bdf(*b);
        }
    }
#else
    (void)n;
    (void)root;
#endif
    return "";
}

void rescan_fds(Sampler& S, const std::string& root) {
    for (FdTrack& t : S.fds) ::close(t.info_fd);
    S.fds.clear();
    DIR* d = opendir("/proc/self/fd");
    if (!d) return;
    std::vector<int> drm;
    while (dirent* e = readdir(d)) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
        char link[256];
        const ssize_t l = readlinkat(dirfd(d), e->d_name, link, sizeof link - 1);
        if (l <= 0) continue;
        link[l] = 0;
        if (std::strncmp(link, "/dev/dri/", 9) == 0) drm.push_back(std::atoi(e->d_name));
    }
    closedir(d);
    for (int n : drm) {
        FdTrack t;
        t.info_fd = open_ro("/proc/self/fdinfo/" + std::to_string(n));
        if (t.info_fd < 0) continue;
        char buf[4096];
        FdInfo f;
        if (read_small(t.info_fd, buf, sizeof buf) > 0 && parse_fdinfo(buf, &f)) t.bdf = fd_card(n, f, root);
        if (t.bdf.empty()) {
            ::close(t.info_fd);  // not amdgpu, or no card: not ours to watch
            continue;
        }
        S.fds.push_back(std::move(t));
    }
}

void sample_fdinfo(Sampler& S, uint64_t now) {
    for (auto& [bdf, c] : S.cards) {
        (void)bdf;
        c.cur.clear();
    }
    for (const FdTrack& t : S.fds) {
        char buf[4096];
        FdInfo f;
        // The fd number may have been closed and reused since the scan: anything that is not an amdgpu client is skipped,
        // and a client of another card (drm-pdev) goes to that card, or nowhere when it is not shown, never to the card
        // cached for the number. Either way the fd table is out of date: rescan next cycle.
        if (read_small(t.info_fd, buf, sizeof buf) <= 0 || !parse_fdinfo(buf, &f)) continue;
        const std::string card = fdinfo_card(f, t.bdf);
        if (card != t.bdf) S.rescan = true;
        auto it = S.cards.find(card);
        if (it != S.cards.end()) add_client(&it->second.cur, f);
    }
    for (auto& [bdf, c] : S.cards) {
        (void)bdf;
        if (c.nvml) continue;  // fdinfo is an amdgpu source; NVML gives an NVIDIA card's per-process figures
        c.proc_now = !c.cur.empty();
        if (c.proc_now) {
            c.usage = usage_delta(c.prev, c.cur, c.prev_ns ? now - c.prev_ns : 0);
            c.tot = totals(c.cur);
            if (!c.told_proc_ok) {
                c.told_proc_ok = true;
                WDB_LOG_INFO("HUD_SOURCE gpu=%s bdf=%s src=fdinfo state=ok clients=%zu", c.label.c_str(), c.bdf.c_str(), c.tot.clients);
            }
        } else if (!c.told_proc_bad) {
            c.told_proc_bad = true;
            WDB_LOG_INFO("HUD_SOURCE gpu=%s bdf=%s src=fdinfo state=unavailable reason=%s", c.label.c_str(), c.bdf.c_str(),
                         S.fds.empty() ? "no_amdgpu_drm_fd" : "no_client_on_card");
        }
        c.prev.swap(c.cur);
        c.prev_ns = now;
    }
}

// ---- NVML (NVIDIA cards) ------------------------------------------------------------------------------------------------
// The helper thread makes the NVML calls (nvml.h); the sampler waits for its answer at most half a period (200 ms at most).
// A request unanswered for kNvmlSlowNs makes the source unavailable (reason=timeout) until an answer comes.
constexpr uint64_t kNvmlSlowNs = 2 * kSec;
constexpr uint64_t kNvmlMaxWaitNs = 200 * kMs;

// HUD_SOURCE for the NVML source as a whole (src=nvml) and for each query (src=nvml_*): first failure, first success.
void nv_told(Card& c, const char* src, bool ok, const std::string& reason) {
    std::pair<bool, bool>& t = c.told_nv_src[src];
    bool& told = ok ? t.second : t.first;
    if (told) return;
    told = true;
    if (ok) WDB_LOG_INFO("HUD_SOURCE gpu=%s bdf=%s src=%s state=ok", c.label.c_str(), c.bdf.c_str(), src);
    else WDB_LOG_INFO("HUD_SOURCE gpu=%s bdf=%s src=%s state=unavailable reason=%s", c.label.c_str(), c.bdf.c_str(), src, reason.c_str());
}

void sample_nvml(Sampler& S, uint64_t now) {
    std::vector<std::string> bdfs;
    for (auto& [bdf, c] : S.cards) {
        if (c.nvml && c.open) bdfs.push_back(bdf);
    }
    if (bdfs.empty()) return;  // no NVIDIA card: NVML is never loaded
    nvml::Snapshot snap;
    S.nv.poll(bdfs, std::min<uint64_t>(ini().settings.period_ms * kMs / 2, kNvmlMaxWaitNs), kNvmlSlowNs, &snap);
    for (const std::string& bdf : bdfs) {
        Card& c = S.cards[bdf];
        if (!snap.fatal.empty()) {
            nv_told(c, "nvml", false, snap.fatal);
            continue;
        }
        if (snap.slow) {
            nv_told(c, "nvml", false, "timeout");
            continue;
        }
        if (!snap.fresh) continue;  // loading, or within the bound: the last values stand until they are stale
        const nvml::CardResult* r = nullptr;
        for (const nvml::CardResult& x : snap.cards) r = x.bdf == bdf ? &x : r;
        if (!r) continue;  // the answer is to an earlier request that did not name this card yet
        if (r->handle_rc != nvml::kSuccess) {
            nv_told(c, "nvml", false, "no_device_" + nvml::error_name(r->handle_rc));
            continue;
        }
        nv_told(c, "nvml", true, "");
        c.nvml_at = now;
        static const Field kMap[nvml::kFieldCount] = {kFBusy, kFUmcAct, kFTGpu, kFPower, kFSclk, kFMclk, kFVramUsed, kFVramTotal, kFFanPct, kFProcVram};
        for (int f = 0; f < nvml::kFieldCount; ++f) {
            const int rc = r->r.rc[f];
            nv_told(c, nvml::source_name(static_cast<nvml::Field>(f)), rc == nvml::kSuccess, nvml::error_name(rc));
            if (rc == nvml::kSuccess) put(c, kMap[f], r->r.v[f], now);
        }
    }
}

// ---- log lines -----------------------------------------------------------------------------------------------------
uint64_t stale_limit_ns(uint32_t period_ms) { return std::max<uint64_t>(2 * kSec, 3ull * period_ms * kMs); }

void emit_stats(const Slot& s, const Card* c, uint64_t now, uint64_t limit) {
    Line L;
    L.add("HUD_STATS gpu=%s bdf=%s src=%s", s.label, s.bdf.empty() ? "-" : s.bdf.c_str(),
          !c || !c->open ? "none"
          : c->nvml      ? (c->nvml_at && now - c->nvml_at <= limit ? "nvml" : "none")
          : c->metrics_now ? "metrics" : "sysfs");
    uint64_t oldest = 0;
    bool any = false;
    auto ok = [&](Field f) {
        if (!c || c->at[f] == 0 || now - c->at[f] > limit) return false;
        any = true;
        oldest = std::max(oldest, now - c->at[f]);
        return true;
    };
    auto num = [&](const char* key, Field f) {
        if (ok(f)) L.add(" %s=%.0f", key, c->val[f]);
        else L.dash(key);
    };
    num("busy", kFBusy);
    num("gfx_act", kFGfxAct);
    num("umc_act", kFUmcAct);
    num("sclk_mhz", kFSclk);
    num("mclk_mhz", kFMclk);
    num("vram_used_mib", kFVramUsed);
    num("vram_total_mib", kFVramTotal);
    num("t_edge_c", kFTEdge);
    num("t_junc_c", kFTJunc);
    num("t_mem_c", kFTMem);
    if (ok(kFPower)) L.add(" power_w=%.1f", c->val[kFPower]);
    else L.dash("power_w");
    num("fan_rpm", kFFan);
    if (ok(kFThrottle)) L.add(" throttle=0x%08x", static_cast<unsigned>(c->val[kFThrottle]));
    else L.dash("throttle");
    if (ok(kFLinkW) && ok(kFLinkS)) {
        const unsigned sp = static_cast<unsigned>(c->val[kFLinkS]);
        L.add(" link=x%.0f@%u.%u", c->val[kFLinkW], sp / 10, sp % 10);
    } else {
        L.dash("link");
    }
    if (s.alias_a) {
        L.add(" proc_src==A proc_gfx_pct==A proc_cmp_pct==A proc_vram_mib==A");
    } else if (c && c->nvml) {
        if (ok(kFProcVram)) L.add(" proc_src=nvml proc_gfx_pct=- proc_cmp_pct=- proc_vram_mib=%.0f", c->val[kFProcVram]);
        else L.add(" proc_src=none proc_gfx_pct=- proc_cmp_pct=- proc_vram_mib=-");
    } else if (c && c->proc_now) {
        L.add(" proc_src=fdinfo");
        if (c->usage.has_rate) L.add(" proc_gfx_pct=%.1f proc_cmp_pct=%.1f", c->usage.gfx_pct, c->usage.cmp_pct);
        else L.add(" proc_gfx_pct=- proc_cmp_pct=-");
        if (c->tot.has_vram) L.add(" proc_vram_mib=%llu", static_cast<unsigned long long>(c->tot.vram_bytes >> 20));
        else L.dash("proc_vram_mib");
    } else {
        L.add(" proc_src=none proc_gfx_pct=- proc_cmp_pct=- proc_vram_mib=-");
    }
    // NVIDIA cards append their own fields after stale_ms (taken first, so stale_ms covers them); amdgpu lines are unchanged.
    char nv[64] = "";
    if (c && c->nvml) {
        const bool tg = ok(kFTGpu), fp = ok(kFFanPct);
        char a[16] = "-", b[16] = "-";
        if (tg) std::snprintf(a, sizeof a, "%.0f", c->val[kFTGpu]);
        if (fp) std::snprintf(b, sizeof b, "%.0f", c->val[kFFanPct]);
        std::snprintf(nv, sizeof nv, " t_gpu_c=%s fan_pct=%s", a, b);
    }
    if (any) L.add(" stale_ms=%llu", static_cast<unsigned long long>(oldest / kMs));
    else L.dash("stale_ms");
    if (nv[0]) L.add("%s", nv);
    WDB_LOG_INFO("%s", L.buf);
}

// The AFR fields HUD_LAYER appends (docs/HUD.md "Log lines"): "-" outside WDB_MODE=afr, and for a value not known yet.
void add_afr(Line& L, const layout::AfrView& a) {
    if (!a.shown) {
        L.add(" afr=- afr_off_reason=- afr_pattern=- afr_exec=- afr_fps_a=- afr_fps_b=- afr_handover_p50_ms=- afr_handover_p99_ms=-"
              " afr_handover_fail=- afr_a_skip_pct=- afr_b_skip_pct=- afr_strip=-");
        return;
    }
    L.add(" afr=%s afr_off_reason=%s afr_pattern=%s afr_exec=%s", layout::afr_state_field(a), layout::afr_reason_field(a), a.pattern,
          a.exec);
    auto val = [&](const char* key, double v, int decimals) {
        if (std::isnan(v)) L.dash(key);
        else L.add(" %s=%.*f", key, decimals, v);
    };
    val("afr_fps_a", a.fps_a, 1);
    val("afr_fps_b", a.fps_b, 1);
    val("afr_handover_p50_ms", a.handover_p50_ms, 3);
    val("afr_handover_p99_ms", a.handover_p99_ms, 3);
    val("afr_handover_fail", a.handover_fail, 0);
    val("afr_a_skip_pct", a.skip_a_pct, 1);
    val("afr_b_skip_pct", a.skip_b_pct, 1);
    // The newest kLogStrip frames, oldest first: a = A, b = B, f = the pattern's B frame that A took, . = none.
    char strip[kLogStrip + 1];
    for (uint32_t i = 0; i < kLogStrip; ++i) {
        const uint8_t o = a.strip[layout::kStripMax - kLogStrip + i];
        strip[i] = o == layout::kOwnerA ? 'a' : o == layout::kOwnerB ? 'b' : o == layout::kOwnerForcedA ? 'f' : '.';
    }
    strip[kLogStrip] = 0;
    L.add(" afr_strip=%s", strip);
}

void emit_layer(const DevEntry& d, const LayerSnap& s, const char* dirty, const detail::RenderSnap& rs, const std::vector<uint32_t>& cost,
                const std::vector<uint32_t>& submit, double fps, const layout::AfrView& afr) {
    Line L;
    L.add("HUD_LAYER dev=D%u mode=%s topo=%s b_exec=%s host_rung=%s dirty=%s b_state=%s", d.index,
          d.afr_mode ? "afr" : (d.mirror_mode ? "mirror" : "recon"), s.topo, s.b_exec, s.host_rung, s.mirror ? (s.dirty_direct_a ? "none" : (dirty ? dirty : "-")) : "-", s.b_state);
    if (s.mirror) L.add(" degrade_events=%llu", static_cast<unsigned long long>(s.degrade_events));
    else L.dash("degrade_events");
    if (s.mirror && s.b_lag_samples)
        L.add(" b_lag_p50_us=%llu b_lag_p99_us=%llu", static_cast<unsigned long long>(s.b_lag_p50_us), static_cast<unsigned long long>(s.b_lag_p99_us));
    else
        L.add(" b_lag_p50_us=- b_lag_p99_us=-");
    if (s.budget_pct) L.add(" budget_pct=%u", s.budget_pct);
    else L.dash("budget_pct");
    L.add(" hud_draw=%s", to_string(mode_now()));
    // HUD-2: the present path's cost (ns -> us, the presents that drew since the previous line; the driver's vkQueueSubmit
    // included, and on its own) and the overlay swapchains.
    if (rs.has && !cost.empty())
        L.add(" present_cpu_p50_us=%.1f present_cpu_p99_us=%.1f present_submit_p50_us=%.1f present_submit_p99_us=%.1f presents=%zu",
              layout::percentile(cost, 50) / 1000.0, layout::percentile(cost, 99) / 1000.0, layout::percentile(submit, 50) / 1000.0,
              layout::percentile(submit, 99) / 1000.0, cost.size());
    else
        L.add(" present_cpu_p50_us=- present_cpu_p99_us=- present_submit_p50_us=- present_submit_p99_us=- presents=0");
    if (rs.has) L.add(" hud_swapchains=%u", rs.drawing);
    else L.dash("hud_swapchains");
    if (std::isnan(fps)) L.dash("fps");
    else L.add(" fps=%.1f", fps);
    add_afr(L, afr);  // appended (the line's fields are a contract: new ones go at the end)
    WDB_LOG_INFO("%s", L.buf);
}

// ---- live reload ------------------------------------------------------------------------------------------------------
// The WDB_CONFIG file's mtime and size; false when it cannot be stat'ed. The change time too: chmod / chown alter only it,
// and a file refused for its mode or owner must be re-read once that is fixed.
bool config_stamp(const std::string& path, ConfigStamp* out) {
    struct stat sb{};
    if (::stat(path.c_str(), &sb) != 0) return false;
#if defined(__APPLE__)
    out->mtime = sb.st_mtimespec;
    out->ctime = sb.st_ctimespec;
#else
    out->mtime = sb.st_mtim;
    out->ctime = sb.st_ctim;
#endif
    out->size = sb.st_size;
    return true;
}

// The baseline, taken when the sampler starts (init already read the file): a change made before the first cycle is
// still a change.
void reload_baseline(Sampler& S) {
    const Init& I = ini();
    if (!I.config_path.empty()) config_stamp(I.config_path, &S.cfg);
}

void check_reload(Sampler& S) {
    const Init& I = ini();
    if (I.config_path.empty()) return;
    ConfigStamp now;
    if (!config_stamp(I.config_path, &now)) return;
    if (now == S.cfg) return;
    S.cfg = now;
    // The same rule as at start (config.h, read_config_file): a file that is now refused changes nothing. One WARN per
    // reason: a file rewritten every cycle while refused does not fill the log.
    std::string text, why;
    if (!read_config_file(I.config_path, I.config_proc, &text, &why)) {
        if (why != S.cfg_refused)
            WDB_LOG_WARN("HUD_CONFIG reload: WDB_CONFIG file '%s' %s; keeping the current settings", I.config_path.c_str(), why.c_str());
        S.cfg_refused = why;
        return;
    }
    S.cfg_refused.clear();
    Settings next = S.live;
    std::vector<std::string> warn;
    apply_reloadable(Config::build(I.env, text, self_identity()), &next, &warn);  // with this game's [process] blocks
    for (const std::string& w : warn) WDB_LOG_WARN("HUD_CONFIG reload: %s", w.c_str());
    if (next.mode == S.live.mode && to_string(next.pos) == to_string(S.live.pos) && next.scale == S.live.scale) return;
    S.live = next;
    g_mode.store(static_cast<int>(next.mode), std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(g_live_mu);
        g_pos = next.pos;
        g_scale = next.scale;
    }
    WDB_LOG_INFO("HUD_CONFIG source=reload hud=%s pos=%s scale=%s", to_string(next.mode), to_string(next.pos).c_str(),
                 next.scale ? std::to_string(next.scale).c_str() : "auto");
}

// ---- the thread --------------------------------------------------------------------------------------------------------
struct DevCopy {
    DevEntry e;
    LayerSnap snap;
    detail::RenderSnap rs;
};

// The overlay's view of one device from the sampler's last values (the same staleness rule as HUD_STATS).
layout::GpuView gpu_view(const Slot& s, const Card* c, uint64_t now, uint64_t limit) {
    layout::GpuView g;
    g.label = s.label[0];
    auto v = [&](Field f) { return c && c->at[f] != 0 && now - c->at[f] <= limit ? c->val[f] : layout::kNone; };
    g.busy = v(kFBusy);
    g.gfx_act = v(kFGfxAct);
    g.umc_act = v(kFUmcAct);
    g.sclk_mhz = v(kFSclk);
    g.mclk_mhz = v(kFMclk);
    g.vram_used_mib = v(kFVramUsed);
    g.vram_total_mib = v(kFVramTotal);
    g.t_edge_c = v(kFTEdge);
    g.t_junc_c = v(kFTJunc);
    g.t_mem_c = v(kFTMem);
    g.power_w = v(kFPower);
    g.fan_rpm = v(kFFan);
    g.proc_alias = s.alias_a;
    g.nvml = c && c->nvml;
    g.t_gpu_c = v(kFTGpu);
    g.fan_pct = v(kFFanPct);
    if (!s.alias_a && c && c->nvml) g.proc_vram_mib = v(kFProcVram);
    if (!s.alias_a && c && c->proc_now) {
        if (c->usage.has_rate) {
            g.proc_gfx_pct = c->usage.gfx_pct;
            g.proc_cmp_pct = c->usage.cmp_pct;
        }
        if (c->tot.has_vram) g.proc_vram_mib = static_cast<double>(c->tot.vram_bytes >> 20);
    }
    return g;
}

// The AFR lines and strip of one device: the snapshot's AFR block, its counter window (rates) and the owner ring.
layout::AfrView afr_view(const DevCopy& d, const layout::CounterWindow& w, const detail::OwnerSnap& owners) {
    layout::AfrView a;
    a.shown = d.e.afr_mode;
    if (!a.shown) return a;
    const LayerSnap& s = d.snap;
    a.known = s.afr;
    if (s.afr) {
        a.on = s.afr_on;
        a.off_reason = s.afr_off_reason;
        a.pattern = s.afr_pattern;
        a.exec = s.afr_exec;
        a.handover_fail = static_cast<double>(s.afr_handover_fail);
        if (s.afr_handover_samples) {
            a.handover_p50_ms = static_cast<double>(s.afr_handover_p50_us) / 1000.0;
            a.handover_p99_ms = static_cast<double>(s.afr_handover_p99_us) / 1000.0;
        }
        uint64_t dt = 0, dv[layout::kRateCounters] = {};
        if (w.delta(&dt, dv)) {
            a.fps_a = static_cast<double>(dv[0]) * 1e9 / static_cast<double>(dt);
            a.fps_b = static_cast<double>(dv[1]) * 1e9 / static_cast<double>(dt);
            a.skip_a_pct = layout::share_pct(dv[2], dv[3]);
            a.skip_b_pct = layout::share_pct(dv[4], dv[5]);
        }
    }
    layout::strip_from_ring(owners.ring, owners.total, layout::kStripMax, a.strip);
    return a;
}

layout::View device_view(const Sampler& S, const DevCopy& d, const char* dirty, const layout::FrameStats& fs, const layout::AfrView& afr,
                         uint64_t now, uint64_t limit) {
    layout::View v;
    v.dev_index = d.e.index;
    v.mirror = d.snap.mirror;
    v.afr = afr;
    if (d.snap.mirror) {
        v.topo = d.snap.topo;
        v.b_exec = d.snap.b_exec;
        v.host_rung = d.snap.host_rung;
        v.dirty = d.snap.dirty_direct_a ? "none" : (dirty ? dirty : "-");
        v.b_state = d.snap.b_state;
        v.degrade_events = static_cast<double>(d.snap.degrade_events);
        if (d.snap.b_lag_samples) {
            v.b_lag_p50_us = static_cast<double>(d.snap.b_lag_p50_us);
            v.b_lag_p99_us = static_cast<double>(d.snap.b_lag_p99_us);
        }
    }
    v.budget_pct = d.snap.budget_pct;
    v.gpu_count = static_cast<int>(std::min<size_t>(d.e.slots.size(), 2));
    for (int k = 0; k < v.gpu_count; ++k) {
        const Slot& s = d.e.slots[static_cast<size_t>(k)];
        auto it = S.cards.find(s.bdf);
        v.gpu[k] = gpu_view(s, it == S.cards.end() ? nullptr : &it->second, now, limit);
    }
    v.fps = fs.fps;
    v.frame_ms = fs.frame_ms;
    return v;
}

void cycle(Sampler& S, uint64_t now) {
    const Init& I = ini();
    // The device list and the layer snapshots, under the registry mutex: copies only (no I/O, formatting or logging here;
    // the process-wide values are read before it is taken).
    const uint32_t recon_budget = recon::budget_pct() ? recon::budget_pct() : 100;
    std::vector<DevCopy> devs;
    {
        Registry& r = reg();
        std::lock_guard<std::mutex> lk(r.mu);
        devs.resize(r.devs.size());
        for (size_t i = 0; i < r.devs.size(); ++i) {
            const DevEntry& e = r.devs[i];
            DevCopy& c = devs[i];
            c.e = e;
            if (e.dev) {
                mirror::hud_snapshot(*e.dev, &c.snap);
                if (!c.snap.mirror && !e.mirror_mode) c.snap.budget_pct = recon_budget;
                if (e.dev->hud) detail::render_snapshot(e.dev->hud, &S.draw[e.index].cursor, &c.rs);
            }
        }
    }
    // Cards: one per distinct address in use; dropped (fds closed) when no device names them any more.
    std::map<std::string, std::string> want;  // bdf -> label
    for (const DevCopy& d : devs) {
        for (const Slot& s : d.e.slots) {
            if (!s.bdf.empty() && !want.count(s.bdf)) want[s.bdf] = s.label;
        }
    }
    for (auto it = S.cards.begin(); it != S.cards.end();) {
        if (!want.count(it->first)) {
            close_card(it->second);
            it = S.cards.erase(it);
            S.rescan = true;
        } else {
            ++it;
        }
    }
    for (const auto& [bdf, label] : want) {
        if (S.cards.count(bdf)) continue;
        Card& c = S.cards[bdf];
        c.bdf = bdf;
        c.label = label;
        c.dir = I.settings.sysfs_root + "/bus/pci/devices/" + bdf + "/";
        S.rescan = true;
    }
    for (auto& [bdf, c] : S.cards) {
        (void)bdf;
        sample_card(c, I.settings.sysfs_root, now);
    }
    if (S.rescan || now - S.last_scan_ns >= kFdRescanNs) {
        rescan_fds(S, I.settings.sysfs_root);
        S.last_scan_ns = now;
        S.rescan = false;
    }
    sample_fdinfo(S, now);
    sample_nvml(S, now);

    const char* dirty = nullptr;
    for (const DevCopy& d : devs) {
        if (d.snap.mirror && !d.snap.dirty_direct_a) {
            dirty = mirror::hud_dirty_backend();
            break;
        }
    }
    const uint64_t limit = stale_limit_ns(I.settings.period_ms);
    // AFR: the counters' window and the owner ring (lock-free copies, outside the registry mutex).
    std::vector<layout::AfrView> afr(devs.size());
    {
        detail::OwnerSnap owners;
        bool copied = false;
        for (size_t i = 0; i < devs.size(); ++i) {
            const DevCopy& d = devs[i];
            if (!d.e.afr_mode) continue;
            if (!copied) detail::owner_snapshot(&owners), copied = true;
            layout::CounterWindow& w = S.afr_rates[d.e.index];
            if (d.snap.afr) {
                const uint64_t v[layout::kRateCounters] = {d.snap.afr_frames_a,   d.snap.afr_frames_b,   d.snap.afr_a_cbs_exec,
                                                           d.snap.afr_a_cbs_skipped, d.snap.afr_b_cbs_exec, d.snap.afr_b_cbs_skipped};
                w.add(now, v, kRateWindowNs);
            }
            afr[i] = afr_view(d, w, owners);
        }
    }
    // HUD-2: the present-path costs, and the overlay batch of every device with one (laid out and encoded here, then
    // published under the registry mutex: a copy only; the device may have gone meanwhile).
    std::vector<double> fps(devs.size(), layout::kNone);
    const Mode mode = mode_now();
    Pos pos;
    int scale = 0;
    {
        std::lock_guard<std::mutex> lk(g_live_mu);
        pos = g_pos;
        scale = g_scale;
    }
    for (size_t i = 0; i < devs.size(); ++i) {
        const DevCopy& d = devs[i];
        if (!d.rs.has) continue;
        Sampler::DrawDev& dd = S.draw[d.e.index];
        dd.cost_1s.insert(dd.cost_1s.end(), d.rs.cost.begin(), d.rs.cost.end());
        dd.submit_1s.insert(dd.submit_1s.end(), d.rs.submit.begin(), d.rs.submit.end());
        dd.cost_10s.insert(dd.cost_10s.end(), d.rs.cost.begin(), d.rs.cost.end());
        if (!dd.window_start_ns) dd.window_start_ns = now;
        if (now - dd.window_start_ns >= kBudgetWindowNs) {
            const uint32_t p99 = layout::percentile(dd.cost_10s, 99);
            if (p99 > kBudgetP99Ns && !dd.told_budget) {
                dd.told_budget = true;
                WDB_LOG_WARN("HUD_BUDGET dev=D%u present_cpu_p99_us=%.1f limit_us=%u window_s=%llu presents=%zu (the overlay's present-path cost "
                             "is above its budget; logged once)",
                             d.e.index, p99 / 1000.0, kBudgetP99Ns / 1000, static_cast<unsigned long long>(kBudgetWindowNs / kSec),
                             dd.cost_10s.size());
            }
            dd.cost_10s.clear();
            dd.window_start_ns = now;
        }
        const layout::FrameStats fs = layout::frame_stats(d.rs.frames, detail::kRing, now, kSec);
        fps[i] = fs.fps;
        if (!draws(mode) || d.rs.drawing == 0) continue;
        const layout::Grid g = layout::build(device_view(S, d, dirty, fs, afr[i], now, limit), mode);
        layout::encode(g, pos, scale, S.batch);
        Registry& r = reg();
        std::lock_guard<std::mutex> lk(r.mu);
        for (const DevEntry& e : r.devs)
            if (e.dev == d.e.dev && e.index == d.e.index && e.dev->hud) detail::render_publish(e.dev->hud, *S.batch);
    }

    if (S.last_emit_ns && now - S.last_emit_ns < kEmitPeriodNs) return;
    S.last_emit_ns = now;
    std::vector<std::pair<std::string, std::string>> done;  // (label, bdf) already emitted
    for (const DevCopy& d : devs) {
        for (const Slot& s : d.e.slots) {
            const std::pair<std::string, std::string> key(s.label, s.bdf);
            if (std::find(done.begin(), done.end(), key) != done.end()) continue;
            done.push_back(key);
            auto it = S.cards.find(s.bdf);
            emit_stats(s, it == S.cards.end() ? nullptr : &it->second, now, limit);
        }
    }
    for (size_t i = 0; i < devs.size(); ++i) {
        const DevCopy& d = devs[i];
        static const std::vector<uint32_t> kNoCost;
        auto it = S.draw.find(d.e.index);
        emit_layer(d.e, d.snap, dirty, d.rs, it == S.draw.end() ? kNoCost : it->second.cost_1s,
                   it == S.draw.end() ? kNoCost : it->second.submit_1s, fps[i], afr[i]);
        if (it != S.draw.end()) {
            it->second.cost_1s.clear();
            it->second.submit_1s.clear();
        }
    }
    // Devices that are gone: their windows go too.
    for (auto it = S.draw.begin(); it != S.draw.end();) {
        bool live = false;
        for (const DevCopy& d : devs) live = live || d.e.index == it->first;
        it = live ? std::next(it) : S.draw.erase(it);
    }
    for (auto it = S.afr_rates.begin(); it != S.afr_rates.end();) {
        bool live = false;
        for (const DevCopy& d : devs) live = live || d.e.index == it->first;
        it = live ? std::next(it) : S.afr_rates.erase(it);
    }
}

void* sampler_main(void*) {
    set_thread_name();
    const char* sched = "other";
    int niceness = 0;
#if defined(__linux__)
    // Background class, lowest weight: still scheduled under full load (see the top of this file). The nice value of a
    // Linux thread is its own: setpriority on its tid.
    sched_param sp{};
    if (pthread_setschedparam(pthread_self(), SCHED_BATCH, &sp) == 0) sched = "batch";
    if (setpriority(PRIO_PROCESS, static_cast<id_t>(syscall(SYS_gettid)), 19) == 0) niceness = 19;
#endif
    Sampler* S = new Sampler;  // leaked with the thread: the process may exit at any point of a cycle
    S->live = ini().settings;
    reload_baseline(*S);
    const uint32_t period = ini().settings.period_ms;
    WDB_LOG_INFO("HUD_THREAD started sched=%s nice=%d period_ms=%u", sched, niceness, period);
    for (;;) {
        timespec ts{static_cast<time_t>(period / 1000), static_cast<long>(period % 1000) * 1000000L};
        while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
        }
        try {
            check_reload(*S);
            if (mode_now() == Mode::Off) continue;  // switched off by a live reload: idle until switched back on
            cycle(*S, now_ns());
        }
        WDB_RETHROW_FORCED_UNWIND
        catch (...) {
            log_caught("hud sampler", "exception in a sampler cycle");
        }
    }
    return nullptr;
}

// The loader may dlclose the layer when the last instance goes; the detached sampler must never run unmapped code.
// False when the library could not be pinned: then there is no sampler.
bool pin_library() {
    Dl_info info{};
    if (dladdr(reinterpret_cast<void*>(&pin_library), &info) == 0 || !info.dli_fname) {
        WDB_LOG_WARN("HUD: dladdr failed; the layer library is not pinned");
        return false;
    }
    if (!dlopen(info.dli_fname, RTLD_NOW | RTLD_NOLOAD | RTLD_NODELETE)) {
        WDB_LOG_WARN("HUD: cannot pin %s: %s", info.dli_fname, dlerror());
        return false;
    }
    return true;
}

void start_thread() {
    if (!pin_library()) {
        WDB_LOG_INFO("HUD_INIT sampler=off reason=pin_failed");
        return;
    }
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, 256 * 1024);
    pthread_t tid;
    int rc;
    {
        // Born with all but the fault signals blocked: process-directed signals (Wine's among them) go to the application's threads.
        BlockAllSignals block;
        rc = pthread_create(&tid, &attr, sampler_main, nullptr);
    }
    pthread_attr_destroy(&attr);
    if (rc != 0) WDB_LOG_WARN("HUD: cannot start the sampler thread (%s); no HUD_STATS", std::strerror(rc));
}

// ---- device -> PCI address ---------------------------------------------------------------------------------------
// VK_EXT_pci_bus_info through the instance table (the next layer's: nothing the application can observe changes), only
// when the device supports the extension and vkGetPhysicalDeviceProperties2 is core for both instance and device.
bool query_pci(const InstanceData& inst, VkPhysicalDevice pd, Bdf* out) {
    const VkuInstanceDispatchTable& t = inst.table;
    if (!pd || !t.EnumerateDeviceExtensionProperties || !t.GetPhysicalDeviceProperties || !t.GetPhysicalDeviceProperties2) return false;
    uint32_t n = 0;
    if (t.EnumerateDeviceExtensionProperties(pd, nullptr, &n, nullptr) != VK_SUCCESS || n == 0) return false;
    std::vector<VkExtensionProperties> exts(n);
    if (t.EnumerateDeviceExtensionProperties(pd, nullptr, &n, exts.data()) < 0) return false;
    bool has = false;
    for (uint32_t i = 0; i < n; ++i) has = has || std::strcmp(exts[i].extensionName, VK_EXT_PCI_BUS_INFO_EXTENSION_NAME) == 0;
    if (!has) return false;
    VkPhysicalDeviceProperties props{};
    t.GetPhysicalDeviceProperties(pd, &props);
    if (inst.api_version < VK_API_VERSION_1_1 || props.apiVersion < VK_API_VERSION_1_1) return false;
    VkPhysicalDevicePCIBusInfoPropertiesEXT pci{};
    pci.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PCI_BUS_INFO_PROPERTIES_EXT;
    VkPhysicalDeviceProperties2 p2{};
    p2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
    p2.pNext = &pci;
    t.GetPhysicalDeviceProperties2(pd, &p2);
    out->domain = static_cast<int>(pci.pciDomain);
    out->bus = static_cast<int>(pci.pciBus);
    out->device = static_cast<int>(pci.pciDevice);
    out->function = static_cast<int>(pci.pciFunction);
    return true;
}

}  // namespace

void init(const Config& cfg) {
    Init& I = ini();
    I.settings = settings_from(cfg);
    for (const std::string& w : I.settings.warnings) WDB_LOG_WARN("HUD: %s", w.c_str());
    if (I.settings.mode == Mode::Off) return;  // H1: nothing else happens with the HUD off
    I.enabled = true;
    g_mode.store(static_cast<int>(I.settings.mode), std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(g_live_mu);
        g_pos = I.settings.pos;
        g_scale = I.settings.scale;
    }
    for (char** e = environ; e && *e; ++e) I.env.emplace_back(*e);
    if (cfg.source("WDB_CONFIG") == Source::Env) I.config_path = trim(cfg.get_string("WDB_CONFIG"));
    if (!I.config_path.empty()) I.config_proc = config_process();
    WDB_LOG_INFO("HUD_INIT mode=%s draw=%s pos=%s scale=%s period_ms=%u sysfs_root=%s reload=%s", to_string(I.settings.mode),
                 draws(I.settings.mode) ? "overlay" : "none", to_string(I.settings.pos).c_str(),
                 I.settings.scale ? std::to_string(I.settings.scale).c_str() : "auto", I.settings.period_ms, I.settings.sysfs_root.c_str(),
                 I.config_path.empty() ? "-" : I.config_path.c_str());
}

bool enabled() { return ini().enabled; }

Mode mode_now() { return static_cast<Mode>(g_mode.load(std::memory_order_acquire)); }

void on_device_created(InstanceData& inst, DeviceData& dev, const VkDeviceCreateInfo* ci) {
    if (!enabled()) return;
    // Drawing first: dev.hud exists before the sampler can see the device.
    guarded("hud::render_device_created", [&] { detail::render_device_created(inst, dev, ci); });
    const Init& I = ini();
    DevEntry e;
    e.dev = &dev;
    e.index = dev.index;
    e.mirror_mode = inst.mode == wdb::Mode::Mirror || inst.mode == wdb::Mode::Afr;
    e.afr_mode = inst.mode == wdb::Mode::Afr;
    LayerSnap snap;
    mirror::hud_snapshot(dev, &snap);
    const char* how_a = "none";
    Registry& r = reg();
    if (snap.mirror) {
        Slot a, b;
        std::strcpy(b.label, "B");
        if (snap.a_pci) a.bdf = format_bdf(snap.a_bdf), how_a = "mirror_identity";
        else if (!I.settings.test_bdf.a.empty()) a.bdf = I.settings.test_bdf.a, how_a = "WDB_TEST_HUD_BDF";
        if (snap.b_pci) b.bdf = format_bdf(snap.b_bdf);
        else if (!I.settings.test_bdf.b.empty()) b.bdf = I.settings.test_bdf.b;
        else if (snap.same_physical) b.bdf = a.bdf;
        b.alias_a = snap.same_physical && b.bdf == a.bdf;
        e.slots = {a, b};
        WDB_LOG_INFO("HUD_DEVICE dev=D%u mode=mirror a_bdf=%s b_bdf=%s via=%s same_device=%d", e.index, a.bdf.empty() ? "-" : a.bdf.c_str(),
                     b.bdf.empty() ? "-" : b.bdf.c_str(), how_a, b.alias_a ? 1 : 0);
    } else {
        Slot s;
        Bdf pci;
        if (query_pci(inst, dev.phys, &pci)) s.bdf = format_bdf(pci), how_a = "pci_bus_info";
        else if (!I.settings.test_bdf.a.empty()) s.bdf = I.settings.test_bdf.a, how_a = "WDB_TEST_HUD_BDF";
        {
            std::lock_guard<std::mutex> lk(r.mu);
            auto it = r.recon_labels.find(s.bdf);
            const char l = it != r.recon_labels.end() ? it->second : static_cast<char>('A' + std::min<size_t>(r.recon_labels.size(), 25));
            r.recon_labels.emplace(s.bdf, l);
            s.label[0] = l;
            s.label[1] = 0;
        }
        e.slots = {s};
        WDB_LOG_INFO("HUD_DEVICE dev=D%u mode=%s gpu=%s bdf=%s via=%s", e.index, e.mirror_mode ? "mirror" : "recon", s.label,
                     s.bdf.empty() ? "-" : s.bdf.c_str(), how_a);
    }
    bool start = false;
    {
        std::lock_guard<std::mutex> lk(r.mu);
        r.devs.push_back(std::move(e));
        start = !r.started;
        r.started = true;
    }
    if (start) start_thread();
}

void on_device_destroying(DeviceData& dev) {
    if (!enabled()) return;
    Registry& r = reg();
    {
        std::lock_guard<std::mutex> lk(r.mu);
        r.devs.erase(std::remove_if(r.devs.begin(), r.devs.end(), [&](const DevEntry& e) { return e.dev == &dev; }), r.devs.end());
    }
    // Out of the registry: the sampler no longer snapshots or publishes to its drawing state.
    guarded("hud::render_device_destroying", [&] { detail::render_device_destroying(dev); });
}

}  // namespace wdb::hud
