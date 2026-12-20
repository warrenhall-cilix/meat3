// WDB HUD (docs/HUD.md): pure parsers for the HUD knobs and the amdgpu data sources. No I/O, no Vulkan, no logging:
// the sampler (sampler.cpp) reads the files and hands their bytes here. Unit-tested (tests/unit/test_hud_parse.cpp).
#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "common/config.h"

namespace wdb::hud {

// ---- knobs --------------------------------------------------------------------------------------------------
// WDB_HUD: unset / 0 / off = off (the default), log = HUD_* log lines only, 1 / compact and full = drawn overlay (HUD-2;
// until it lands they behave as log).
enum class Mode { Off, Log, Compact, Full };
std::optional<Mode> parse_mode(std::string_view s);  // case-insensitive, trimmed; nullopt when malformed
const char* to_string(Mode m);                       // off | log | compact | full
inline bool draws(Mode m) { return m == Mode::Compact || m == Mode::Full; }  // the overlay is drawn (HUD-2)

// WDB_HUD_POS: a corner or "x,y" (pixels from the top-left corner).
enum class Anchor { TopRight, TopLeft, BottomLeft, BottomRight, Xy };
struct Pos {
    Anchor anchor = Anchor::TopRight;
    int x = 0, y = 0;  // Anchor::Xy only
};
std::optional<Pos> parse_pos(std::string_view s);  // "" = top-right
std::string to_string(const Pos& p);
std::optional<int> parse_scale(std::string_view s);            // WDB_HUD_SCALE: "" / auto = 0, else 1-4
std::optional<uint32_t> parse_period_ms(std::string_view s);  // WDB_HUD_PERIOD_MS: "" = 500, else 100-5000

// WDB_TEST_HUD_BDF (testing): "A=0000:03:00.0,B=0000:0a:00.0", either part optional; BDFs normalised by format_bdf.
struct TestBdf {
    std::string a, b;
};
std::optional<TestBdf> parse_test_bdf(std::string_view s);

struct Settings {
    Mode mode = Mode::Off;
    Pos pos;
    int scale = 0;  // 0 = auto
    uint32_t period_ms = 500;
    std::string sysfs_root = "/sys";  // WDB_TEST_SYSFS_ROOT (testing)
    TestBdf test_bdf;
    std::vector<std::string> warnings;  // malformed values (each replaced by its default), not yet logged
};
Settings settings_from(const Config& c);
// Live reload: re-reads WDB_HUD, WDB_HUD_POS and WDB_HUD_SCALE from `c` (environment over file, as always) into `cur`.
// A knob set nowhere goes back to its default; a malformed one keeps the current value and adds a warning.
void apply_reloadable(const Config& c, Settings* cur, std::vector<std::string>* warnings);

// ---- gpu_metrics (amdgpu sysfs, binary) ------------------------------------------------------------------------
// Only struct gpu_metrics_v1_3 (format_revision 1, content_revision 3; drivers/gpu/drm/amd/include/kgd_pp_interface.h) is
// accepted. Read at the byte offsets below with memcpy (natural alignment as in the kernel, no packed struct). All-ones
// (0xFFFF, 0xFFFFFFFF, ...) means the ASIC does not report the field. Units as the kernel fills them for v1_x dGPUs:
// temperatures in degrees C, activity in percent, power in W, clocks in MHz, fan in RPM, link speed in 0.1 GT/s.
namespace metrics_off {
constexpr size_t temp_edge = 4, temp_hotspot = 6, temp_mem = 8;
constexpr size_t gfx_activity = 16, umc_activity = 18, mm_activity = 20;
constexpr size_t socket_power = 22;
constexpr size_t energy_accumulator = 24, system_clock_counter = 32;
constexpr size_t avg_gfxclk = 40, avg_socclk = 42, avg_uclk = 44;  // average_vclk0 .. average_dclk1: 46-52
constexpr size_t cur_gfxclk = 54, cur_socclk = 56, cur_uclk = 58;
constexpr size_t throttle_status = 68;
constexpr size_t fan_speed = 72;
constexpr size_t pcie_link_width = 74, pcie_link_speed = 76;
constexpr size_t firmware_timestamp = 96;
constexpr size_t voltage_soc = 104, voltage_gfx = 106, voltage_mem = 108;
constexpr size_t indep_throttle_status = 112;
constexpr size_t kSize = 120;  // sizeof(struct gpu_metrics_v1_3)
}  // namespace metrics_off

constexpr uint16_t kNa16 = 0xFFFF;
constexpr uint32_t kNa32 = 0xFFFFFFFFu;
constexpr uint64_t kNa64 = ~uint64_t{0};
inline bool avail(uint16_t v) { return v != kNa16; }
inline bool avail(uint32_t v) { return v != kNa32; }
inline bool avail(uint64_t v) { return v != kNa64; }

struct MetricsHeader {
    uint16_t structure_size = 0;
    uint8_t format_revision = 0, content_revision = 0;
};
struct GpuMetrics {
    uint16_t temp_edge = kNa16, temp_hotspot = kNa16, temp_mem = kNa16;
    uint16_t gfx_activity = kNa16, umc_activity = kNa16, mm_activity = kNa16;
    uint16_t socket_power = kNa16;
    uint64_t energy_accumulator = kNa64, system_clock_counter = kNa64;
    uint16_t avg_gfxclk = kNa16, avg_socclk = kNa16, avg_uclk = kNa16;
    uint16_t cur_gfxclk = kNa16, cur_socclk = kNa16, cur_uclk = kNa16;
    uint32_t throttle_status = kNa32;
    uint16_t fan_speed = kNa16;
    uint16_t pcie_link_width = kNa16, pcie_link_speed = kNa16;
    uint64_t firmware_timestamp = kNa64;
    uint16_t voltage_soc = kNa16, voltage_gfx = kNa16, voltage_mem = kNa16;
    uint64_t indep_throttle_status = kNa64;
};
enum class MetricsResult { Ok, Short, Revision };
const char* to_string(MetricsResult r);  // ok | short | revision
// `n` = bytes read. Short: n < 4, structure_size < 120, or n < structure_size. Revision: not v1_3 (`hdr` still filled).
MetricsResult parse_gpu_metrics(const void* buf, size_t n, GpuMetrics* out, MetricsHeader* hdr = nullptr);

// ---- pp_dpm_sclk / pp_dpm_mclk ------------------------------------------------------------------------------------
// "0: 500Mhz\n1: 2400Mhz *\n": the MHz of the level marked '*'. nullopt when none is marked or the line is malformed.
std::optional<uint32_t> parse_pp_dpm_current(std::string_view text);

// ---- hwmon ------------------------------------------------------------------------------------------------------
struct TempLabel {
    int index;          // N of tempN_label
    std::string label;  // file contents
};
struct TempPick {
    int edge = -1, junction = -1, mem = -1;  // N of tempN_input, -1 = no such label
};
// Labels compared trimmed and case-insensitively; the lowest N wins when a label repeats.
TempPick pick_temps(const std::vector<TempLabel>& labels);
std::optional<int64_t> parse_int(std::string_view s);  // trimmed decimal

// ---- DRM fdinfo (/proc/self/fdinfo/N) --------------------------------------------------------------------------------
struct FdInfo {
    std::string pdev;  // drm-pdev ("" when absent)
    bool has_client = false;
    uint64_t client_id = 0;
    bool has_gfx = false, has_compute = false, has_vram = false;
    uint64_t gfx_ns = 0, compute_ns = 0;  // drm-engine-gfx / drm-engine-compute: cumulative busy time
    uint64_t vram_bytes = 0;              // drm-total-vram, else drm-memory-vram
};
// True only for "drm-driver: amdgpu" (other drivers and non-DRM fds are not ours).
bool parse_fdinfo(std::string_view text, FdInfo* out);
// The card a sample of a tracked DRM fd belongs to: its drm-pdev (normalised by format_bdf) when present and parseable,
// else `cached`, the card found for that fd number at the last /proc/self/fd scan. The number may have been closed and
// reused for another card since: a sample is never credited to the old card when drm-pdev says otherwise.
std::string fdinfo_card(const FdInfo& f, std::string_view cached);
// "123", "123 KiB", "123 MiB" -> bytes; nullopt for anything else.
std::optional<uint64_t> parse_size(std::string_view v);

struct ClientUsage {
    bool has_gfx = false, has_compute = false, has_vram = false;
    uint64_t gfx_ns = 0, compute_ns = 0, vram_bytes = 0;
};
using ClientMap = std::map<uint64_t, ClientUsage>;  // drm-client-id -> usage, one card
// Adds a client; a client seen again (dup'd fd, the same DRM file twice) is counted once. fdinfo without a client id
// is ignored (its totals cannot be deduplicated).
void add_client(ClientMap* m, const FdInfo& f);
struct ProcTotals {
    bool has_vram = false;
    uint64_t vram_bytes = 0;
    size_t clients = 0;
};
ProcTotals totals(const ClientMap& m);
struct ProcUsage {
    bool has_rate = false;  // false: no client with a baseline (first sample) or dt == 0
    double gfx_pct = 0, cmp_pct = 0;  // raw: may exceed 100 with several rings or clients (clamp_pct for display)
};
// Busy percentages over `dt_ns` from the counters of the clients present in both samples. A counter that went backwards
// (reset) contributes 0 for this interval; a new client contributes from its next sample.
ProcUsage usage_delta(const ClientMap& prev, const ClientMap& cur, uint64_t dt_ns);
double clamp_pct(double v);  // 0-100

}  // namespace wdb::hud
