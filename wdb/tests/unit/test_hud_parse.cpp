// HUD-1 pure parsers (src/layer/hud/parse.h): knobs, gpu_metrics v1_3, pp_dpm, hwmon labels, DRM fdinfo.
#include "doctest/doctest.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "common/config.h"
#include "layer/hud/parse.h"

using namespace wdb;
using namespace wdb::hud;

namespace {

// Test-side mirror of upstream struct gpu_metrics_v1_3 (drivers/gpu/drm/amd/include/kgd_pp_interface.h), natural
// alignment as in the kernel (no packing). The parser does not use it: it reads byte offsets with memcpy. The
// static_asserts below tie the parser's offset table to this layout.
struct MetricsHeaderMirror {
    uint16_t structure_size;
    uint8_t format_revision;
    uint8_t content_revision;
};
struct GpuMetricsV13Mirror {
    MetricsHeaderMirror common_header;
    uint16_t temperature_edge, temperature_hotspot, temperature_mem, temperature_vrgfx, temperature_vrsoc, temperature_vrmem;
    uint16_t average_gfx_activity, average_umc_activity, average_mm_activity;
    uint16_t average_socket_power;
    uint64_t energy_accumulator;
    uint64_t system_clock_counter;
    uint16_t average_gfxclk_frequency, average_socclk_frequency, average_uclk_frequency, average_vclk0_frequency,
        average_dclk0_frequency, average_vclk1_frequency, average_dclk1_frequency;
    uint16_t current_gfxclk, current_socclk, current_uclk, current_vclk0, current_dclk0, current_vclk1, current_dclk1;
    uint32_t throttle_status;
    uint16_t current_fan_speed;
    uint16_t pcie_link_width;
    uint16_t pcie_link_speed;
    uint16_t padding;
    uint32_t gfx_activity_acc;
    uint32_t mem_activity_acc;
    uint16_t temperature_hbm[4];  // NUM_HBM_INSTANCES
    uint64_t firmware_timestamp;
    uint16_t voltage_soc, voltage_gfx, voltage_mem;
    uint16_t padding1;
    uint64_t indep_throttle_status;
};
namespace mo = metrics_off;
static_assert(sizeof(GpuMetricsV13Mirror) == mo::kSize);
static_assert(offsetof(GpuMetricsV13Mirror, temperature_edge) == mo::temp_edge);
static_assert(offsetof(GpuMetricsV13Mirror, temperature_hotspot) == mo::temp_hotspot);
static_assert(offsetof(GpuMetricsV13Mirror, temperature_mem) == mo::temp_mem);
static_assert(offsetof(GpuMetricsV13Mirror, average_gfx_activity) == mo::gfx_activity);
static_assert(offsetof(GpuMetricsV13Mirror, average_umc_activity) == mo::umc_activity);
static_assert(offsetof(GpuMetricsV13Mirror, average_mm_activity) == mo::mm_activity);
static_assert(offsetof(GpuMetricsV13Mirror, average_socket_power) == mo::socket_power);
static_assert(offsetof(GpuMetricsV13Mirror, energy_accumulator) == mo::energy_accumulator);
static_assert(offsetof(GpuMetricsV13Mirror, system_clock_counter) == mo::system_clock_counter);
static_assert(offsetof(GpuMetricsV13Mirror, average_gfxclk_frequency) == mo::avg_gfxclk);
static_assert(offsetof(GpuMetricsV13Mirror, average_socclk_frequency) == mo::avg_socclk);
static_assert(offsetof(GpuMetricsV13Mirror, average_uclk_frequency) == mo::avg_uclk);
static_assert(offsetof(GpuMetricsV13Mirror, average_dclk1_frequency) == 52);
static_assert(offsetof(GpuMetricsV13Mirror, current_gfxclk) == mo::cur_gfxclk);
static_assert(offsetof(GpuMetricsV13Mirror, current_socclk) == mo::cur_socclk);
static_assert(offsetof(GpuMetricsV13Mirror, current_uclk) == mo::cur_uclk);
static_assert(offsetof(GpuMetricsV13Mirror, throttle_status) == mo::throttle_status);
static_assert(offsetof(GpuMetricsV13Mirror, current_fan_speed) == mo::fan_speed);
static_assert(offsetof(GpuMetricsV13Mirror, pcie_link_width) == mo::pcie_link_width);
static_assert(offsetof(GpuMetricsV13Mirror, pcie_link_speed) == mo::pcie_link_speed);
static_assert(offsetof(GpuMetricsV13Mirror, firmware_timestamp) == mo::firmware_timestamp);
static_assert(offsetof(GpuMetricsV13Mirror, voltage_soc) == mo::voltage_soc);
static_assert(offsetof(GpuMetricsV13Mirror, voltage_gfx) == mo::voltage_gfx);
static_assert(offsetof(GpuMetricsV13Mirror, voltage_mem) == mo::voltage_mem);
static_assert(offsetof(GpuMetricsV13Mirror, indep_throttle_status) == mo::indep_throttle_status);

std::string fixture(const char* name) {
    std::string path = std::string(WDB_HUD_FIXTURES) + "/" + name;
    std::string out;
    FILE* f = std::fopen(path.c_str(), "rb");
    REQUIRE_MESSAGE(f, "missing fixture ", path);
    char buf[4096];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, n);
    std::fclose(f);
    return out;
}

// The synthetic blob the fixture file holds (tests/unit/fixtures/hud/README.md): every field set through the mirror
// struct, so the fixture and the struct must agree byte for byte.
GpuMetricsV13Mirror synthetic() {
    GpuMetricsV13Mirror m;
    std::memset(&m, 0xFF, sizeof m);
    m.common_header = {120, 1, 3};
    m.temperature_edge = 55;
    m.temperature_hotspot = 71;
    m.temperature_mem = 62;
    m.average_gfx_activity = 87;
    m.average_umc_activity = 34;
    m.average_socket_power = 245;
    m.energy_accumulator = 123456789;
    m.system_clock_counter = 987654321000ull;
    m.average_gfxclk_frequency = 2450;
    m.average_socclk_frequency = 1200;
    m.average_uclk_frequency = 1250;
    m.current_gfxclk = 2510;
    m.current_socclk = 1250;
    m.current_uclk = 1258;
    m.throttle_status = 0x00000004;
    m.current_fan_speed = 1650;
    m.pcie_link_width = 16;
    m.pcie_link_speed = 160;
    m.padding = 0;
    m.firmware_timestamp = 5555555;
    m.voltage_soc = 900;
    m.voltage_gfx = 1050;
    m.voltage_mem = 1350;
    m.padding1 = 0;
    m.indep_throttle_status = 0x10;
    return m;
}

}  // namespace

// ---- knobs ------------------------------------------------------------------------------------------------

TEST_CASE("hud: WDB_HUD values (default off)") {
    CHECK(parse_mode("") == Mode::Off);
    CHECK(parse_mode("0") == Mode::Off);
    CHECK(parse_mode("off") == Mode::Off);
    CHECK(parse_mode("log") == Mode::Log);
    CHECK(parse_mode(" LOG ") == Mode::Log);
    CHECK(parse_mode("1") == Mode::Compact);
    CHECK(parse_mode("compact") == Mode::Compact);
    CHECK(parse_mode("full") == Mode::Full);
    CHECK_FALSE(parse_mode("2"));
    CHECK_FALSE(parse_mode("yes"));
    CHECK(std::string(to_string(Mode::Compact)) == "compact");

    Settings s = settings_from(Config::build({}, ""));
    CHECK(s.mode == Mode::Off);
    CHECK(s.pos.anchor == Anchor::TopRight);
    CHECK(s.scale == 0);
    CHECK(s.period_ms == 500);
    CHECK(s.sysfs_root == "/sys");
    CHECK(s.test_bdf.a.empty());
    CHECK(s.warnings.empty());
    // The knob table default is "" (off), not the old "1".
    CHECK(Config::build({}, "").get_string("WDB_HUD").empty());
}

TEST_CASE("hud: WDB_HUD_POS, WDB_HUD_SCALE, WDB_HUD_PERIOD_MS") {
    CHECK(parse_pos("top-left")->anchor == Anchor::TopLeft);
    CHECK(parse_pos("bottom-left")->anchor == Anchor::BottomLeft);
    CHECK(parse_pos("bottom-right")->anchor == Anchor::BottomRight);
    CHECK(parse_pos("")->anchor == Anchor::TopRight);
    auto xy = parse_pos(" 40,1200 ");
    REQUIRE(xy);
    CHECK(xy->anchor == Anchor::Xy);
    CHECK(xy->x == 40);
    CHECK(xy->y == 1200);
    CHECK(to_string(*xy) == "40,1200");
    CHECK(to_string(Pos{}) == "top-right");
    CHECK_FALSE(parse_pos("middle"));
    CHECK_FALSE(parse_pos("-5,3"));
    CHECK_FALSE(parse_pos("5,"));
    CHECK_FALSE(parse_pos("1,2,3"));

    CHECK(parse_scale("auto") == 0);
    CHECK(parse_scale("") == 0);
    CHECK(parse_scale("1") == 1);
    CHECK(parse_scale("4") == 4);
    CHECK_FALSE(parse_scale("0"));
    CHECK_FALSE(parse_scale("5"));
    CHECK_FALSE(parse_scale("x"));

    CHECK(parse_period_ms("") == 500u);
    CHECK(parse_period_ms("100") == 100u);
    CHECK(parse_period_ms("5000") == 5000u);
    CHECK_FALSE(parse_period_ms("99"));
    CHECK_FALSE(parse_period_ms("5001"));
    CHECK_FALSE(parse_period_ms("1e3"));

    Settings s = settings_from(Config::build(
        {"WDB_HUD=full", "WDB_HUD_POS=10,20", "WDB_HUD_SCALE=2", "WDB_HUD_PERIOD_MS=250", "WDB_TEST_SYSFS_ROOT=/tmp/fake",
         "WDB_TEST_HUD_BDF=A=03:00.0,B=0000:0a:00.0"},
        ""));
    CHECK(s.mode == Mode::Full);
    CHECK(s.pos.anchor == Anchor::Xy);
    CHECK(s.scale == 2);
    CHECK(s.period_ms == 250u);
    CHECK(s.sysfs_root == "/tmp/fake");
    CHECK(s.test_bdf.a == "0000:03:00.0");
    CHECK(s.test_bdf.b == "0000:0a:00.0");
    CHECK(s.warnings.empty());

    // Malformed values warn and fall back to the defaults.
    Settings bad = settings_from(Config::build({"WDB_HUD=sometimes", "WDB_HUD_POS=centre", "WDB_HUD_SCALE=9", "WDB_HUD_PERIOD_MS=10",
                                                "WDB_TEST_HUD_BDF=C=03:00.0"},
                                               ""));
    CHECK(bad.mode == Mode::Off);
    CHECK(bad.pos.anchor == Anchor::TopRight);
    CHECK(bad.scale == 0);
    CHECK(bad.period_ms == 500u);
    CHECK(bad.warnings.size() == 5);
}

TEST_CASE("hud: WDB_TEST_HUD_BDF") {
    auto t = parse_test_bdf("A=0000:03:00.0");
    REQUIRE(t);
    CHECK(t->a == "0000:03:00.0");
    CHECK(t->b.empty());
    CHECK(parse_test_bdf("")->a.empty());
    CHECK(parse_test_bdf(" b=04:00.0 , a=03:00.0 ")->b == "0000:04:00.0");
    CHECK_FALSE(parse_test_bdf("A=zz"));
    CHECK_FALSE(parse_test_bdf("A"));
    CHECK_FALSE(parse_test_bdf("C=03:00.0"));
}

TEST_CASE("hud: live reload takes WDB_HUD, WDB_HUD_POS and WDB_HUD_SCALE from the file; the environment wins") {
    Settings s = settings_from(Config::build({"WDB_HUD=log", "WDB_HUD_PERIOD_MS=200"}, ""));
    std::vector<std::string> warn;
    // The file changes all three plus the period; only POS and SCALE apply (HUD comes from the environment, the period
    // is not reloadable).
    apply_reloadable(Config::build({"WDB_HUD=log", "WDB_HUD_PERIOD_MS=200"},
                                   "WDB_HUD=full\nWDB_HUD_POS=bottom-left\nWDB_HUD_SCALE=3\nWDB_HUD_PERIOD_MS=1000\n"),
                     &s, &warn);
    CHECK(s.mode == Mode::Log);
    CHECK(s.pos.anchor == Anchor::BottomLeft);
    CHECK(s.scale == 3);
    CHECK(s.period_ms == 200u);
    CHECK(warn.empty());
    // Without the environment value the file's WDB_HUD applies; a malformed one keeps the current value.
    apply_reloadable(Config::build({}, "WDB_HUD=compact\n"), &s, &warn);
    CHECK(s.mode == Mode::Compact);
    CHECK(s.pos.anchor == Anchor::TopRight);  // no longer set anywhere: the default
    apply_reloadable(Config::build({}, "WDB_HUD=bogus\nWDB_HUD_SCALE=7\n"), &s, &warn);
    CHECK(s.mode == Mode::Compact);
    CHECK(s.scale == 0);
    CHECK(warn.size() == 2);
}

// ---- gpu_metrics ------------------------------------------------------------------------------------------

TEST_CASE("hud: gpu_metrics v1_3 synthetic blob (fixture file == mirror struct)") {
    const std::string blob = fixture("gpu_metrics_v1_3.bin");
    REQUIRE(blob.size() == 120);
    const GpuMetricsV13Mirror want = synthetic();
    CHECK(std::memcmp(blob.data(), &want, sizeof want) == 0);

    GpuMetrics m;
    MetricsHeader h;
    REQUIRE(parse_gpu_metrics(blob.data(), blob.size(), &m, &h) == MetricsResult::Ok);
    CHECK(h.structure_size == 120);
    CHECK(h.format_revision == 1);
    CHECK(h.content_revision == 3);
    CHECK(m.temp_edge == 55);
    CHECK(m.temp_hotspot == 71);
    CHECK(m.temp_mem == 62);
    CHECK(m.gfx_activity == 87);
    CHECK(m.umc_activity == 34);
    CHECK(m.mm_activity == kNa16);
    CHECK(m.socket_power == 245);
    CHECK(m.energy_accumulator == 123456789u);
    CHECK(m.system_clock_counter == 987654321000ull);
    CHECK(m.avg_gfxclk == 2450);
    CHECK(m.avg_socclk == 1200);
    CHECK(m.avg_uclk == 1250);
    CHECK(m.cur_gfxclk == 2510);
    CHECK(m.cur_socclk == 1250);
    CHECK(m.cur_uclk == 1258);
    CHECK(m.throttle_status == 4u);
    CHECK(m.fan_speed == 1650);
    CHECK(m.pcie_link_width == 16);
    CHECK(m.pcie_link_speed == 160);
    CHECK(m.firmware_timestamp == 5555555u);
    CHECK(m.voltage_soc == 900);
    CHECK(m.voltage_gfx == 1050);
    CHECK(m.voltage_mem == 1350);
    CHECK(m.indep_throttle_status == 0x10u);
    CHECK(avail(m.temp_edge));
    CHECK_FALSE(avail(m.mm_activity));
}

TEST_CASE("hud: gpu_metrics rejects other revisions and short reads") {
    GpuMetricsV13Mirror s = synthetic();
    std::vector<uint8_t> b(sizeof s);
    std::memcpy(b.data(), &s, sizeof s);
    GpuMetrics m;
    MetricsHeader h;

    b[2] = 1;
    b[3] = 4;  // v1_4
    CHECK(parse_gpu_metrics(b.data(), b.size(), &m, &h) == MetricsResult::Revision);
    CHECK(h.content_revision == 4);
    b[2] = 2;
    b[3] = 3;  // v2_3 (APU layout)
    CHECK(parse_gpu_metrics(b.data(), b.size(), &m) == MetricsResult::Revision);
    b[2] = 1;
    b[3] = 3;
    CHECK(parse_gpu_metrics(b.data(), b.size(), &m) == MetricsResult::Ok);

    CHECK(parse_gpu_metrics(b.data(), 3, &m) == MetricsResult::Short);    // not even a header
    CHECK(parse_gpu_metrics(b.data(), 119, &m) == MetricsResult::Short);  // fewer bytes than structure_size
    const uint16_t small = 100;                                           // header claims less than v1_3 needs
    std::memcpy(b.data(), &small, 2);
    CHECK(parse_gpu_metrics(b.data(), b.size(), &m) == MetricsResult::Short);
    // A larger structure_size (a later driver appending fields) is fine when that many bytes were read.
    std::vector<uint8_t> big(160, 0xFF);
    std::memcpy(big.data(), &s, sizeof s);
    const uint16_t sz = 160;
    std::memcpy(big.data(), &sz, 2);
    CHECK(parse_gpu_metrics(big.data(), big.size(), &m) == MetricsResult::Ok);
    CHECK(m.cur_gfxclk == 2510);
    CHECK(parse_gpu_metrics(big.data(), 150, &m) == MetricsResult::Short);
}

TEST_CASE("hud: gpu_metrics 0xFFFF / 0xFFFFFFFF fields are unsupported") {
    GpuMetricsV13Mirror s;
    std::memset(&s, 0xFF, sizeof s);
    s.common_header = {120, 1, 3};
    GpuMetrics m;
    REQUIRE(parse_gpu_metrics(&s, sizeof s, &m) == MetricsResult::Ok);
    CHECK_FALSE(avail(m.temp_edge));
    CHECK_FALSE(avail(m.cur_gfxclk));
    CHECK_FALSE(avail(m.socket_power));
    CHECK_FALSE(avail(m.throttle_status));
    CHECK_FALSE(avail(m.indep_throttle_status));
    CHECK(m.throttle_status == kNa32);
}

// ---- pp_dpm -------------------------------------------------------------------------------------------------

TEST_CASE("hud: pp_dpm_sclk / pp_dpm_mclk: the starred level") {
    CHECK(parse_pp_dpm_current(fixture("pp_dpm_sclk")) == 2970u);
    CHECK(parse_pp_dpm_current(fixture("pp_dpm_mclk")) == 1258u);
    CHECK(parse_pp_dpm_current("0: 500Mhz *\n1: 2400Mhz\n") == 500u);
    CHECK(parse_pp_dpm_current("S: 19Mhz *\n0: 500Mhz\n") == 19u);  // deep sleep
    CHECK(parse_pp_dpm_current("0: 96MHz\n1: 456MHz *") == 456u);   // no trailing newline, MHz spelling
    CHECK_FALSE(parse_pp_dpm_current("0: 500Mhz\n1: 2400Mhz\n"));  // nothing starred
    CHECK_FALSE(parse_pp_dpm_current(""));
    CHECK_FALSE(parse_pp_dpm_current("garbage *\n"));
}

// ---- hwmon --------------------------------------------------------------------------------------------------

TEST_CASE("hud: hwmon temperature labels") {
    TempPick p = pick_temps({{1, "edge\n"}, {2, "junction"}, {3, "mem"}});
    CHECK(p.edge == 1);
    CHECK(p.junction == 2);
    CHECK(p.mem == 3);
    // Order and case do not matter; unknown labels are ignored; the first match wins.
    p = pick_temps({{3, "Junction"}, {5, "vddgfx"}, {2, "EDGE"}, {4, "edge"}});
    CHECK(p.edge == 2);
    CHECK(p.junction == 3);
    CHECK(p.mem == -1);
    p = pick_temps({});
    CHECK(p.edge == -1);
    CHECK(parse_int(" 54000\n") == 54000);
    CHECK(parse_int("-5") == -5);
    CHECK_FALSE(parse_int("54C"));
    CHECK_FALSE(parse_int(""));
}

// ---- fdinfo -------------------------------------------------------------------------------------------------

TEST_CASE("hud: fdinfo of an amdgpu client") {
    FdInfo f;
    REQUIRE(parse_fdinfo(fixture("fdinfo_amdgpu_total"), &f));
    CHECK(f.pdev == "0000:03:00.0");
    CHECK(f.has_client);
    CHECK(f.client_id == 17u);
    CHECK(f.has_gfx);
    CHECK(f.gfx_ns == 1000000000u);
    CHECK(f.has_compute);
    CHECK(f.compute_ns == 250000000u);
    CHECK(f.has_vram);
    CHECK(f.vram_bytes == 2048ull * 1024 * 1024);  // drm-total-vram wins over drm-memory-vram

    // Older kernels: drm-memory-vram only (KiB), no compute engine line.
    FdInfo g;
    REQUIRE(parse_fdinfo(fixture("fdinfo_amdgpu_memory"), &g));
    CHECK(g.client_id == 18u);
    CHECK(g.vram_bytes == 524288ull * 1024);
    CHECK_FALSE(g.has_compute);

    FdInfo n;
    CHECK_FALSE(parse_fdinfo(fixture("fdinfo_other"), &n));  // drm-driver: i915
    CHECK_FALSE(parse_fdinfo("pos:\t0\nflags:\t02\n", &n));    // not a DRM fd at all
}

TEST_CASE("hud: fdinfo sample is credited to its drm-pdev card, not the card cached for the fd number") {
    FdInfo f;
    REQUIRE(parse_fdinfo(fixture("fdinfo_amdgpu_total"), &f));  // drm-pdev: 0000:03:00.0
    CHECK(fdinfo_card(f, "0000:03:00.0") == "0000:03:00.0");
    // The fd number was closed and reused for another card since the scan: the sample belongs to that card.
    CHECK(fdinfo_card(f, "0000:0a:00.0") == "0000:03:00.0");
    f.pdev = "03:00.0";  // normalised like every other address
    CHECK(fdinfo_card(f, "0000:0a:00.0") == "0000:03:00.0");
    // No (or no parseable) drm-pdev: only the scan's mapping is known.
    f.pdev = "";
    CHECK(fdinfo_card(f, "0000:0a:00.0") == "0000:0a:00.0");
    f.pdev = "garbage";
    CHECK(fdinfo_card(f, "0000:0a:00.0") == "0000:0a:00.0");
}

TEST_CASE("hud: fdinfo size suffixes") {
    CHECK(parse_size("4096") == 4096u);
    CHECK(parse_size("4 KiB") == 4096u);
    CHECK(parse_size("3 MiB") == 3ull << 20);
    CHECK(parse_size("\t12  KiB\n") == 12288u);
    CHECK_FALSE(parse_size("4 GiB"));
    CHECK_FALSE(parse_size("KiB"));
    CHECK_FALSE(parse_size(""));
    CHECK(parse_size("17592186044415 MiB") == 17592186044415ull << 20);  // the largest that fits
    CHECK_FALSE(parse_size("17592186044416 MiB"));                       // 2^44 MiB = 2^64 bytes: used to wrap to 0
    CHECK_FALSE(parse_size("9999999999999999999 KiB"));
}

TEST_CASE("hud: fdinfo clients are deduplicated by client id") {
    FdInfo a;
    REQUIRE(parse_fdinfo(fixture("fdinfo_amdgpu_total"), &a));
    ClientMap m;
    add_client(&m, a);
    add_client(&m, a);  // a dup'd fd: same client
    CHECK(m.size() == 1);
    FdInfo b = a;
    b.client_id = 99;
    add_client(&m, b);
    CHECK(m.size() == 2);
    ProcTotals t = totals(m);
    CHECK(t.vram_bytes == 2 * (2048ull << 20));
    CHECK(t.clients == 2u);
}

TEST_CASE("hud: fdinfo busy deltas, clamping and counter resets") {
    ClientMap prev, cur;
    ClientUsage u;
    u.has_gfx = u.has_compute = true;
    u.gfx_ns = 1000;
    u.compute_ns = 0;
    prev[1] = u;
    u.gfx_ns = 1000 + 250000000;  // 250 ms of gfx in 500 ms
    u.compute_ns = 50000000;      // 50 ms of compute
    cur[1] = u;
    ProcUsage p = usage_delta(prev, cur, 500000000);
    REQUIRE(p.has_rate);
    CHECK(p.gfx_pct == doctest::Approx(50.0));
    CHECK(p.cmp_pct == doctest::Approx(10.0));

    // Two clients, several rings: raw above 100, clamped only for display.
    ClientUsage v = u;
    prev[2] = v;
    v.gfx_ns += 400000000;
    cur[2] = v;
    p = usage_delta(prev, cur, 500000000);
    CHECK(p.gfx_pct == doctest::Approx(130.0));
    CHECK(clamp_pct(p.gfx_pct) == doctest::Approx(100.0));
    CHECK(clamp_pct(-3.0) == doctest::Approx(0.0));

    // A counter that went backwards (client re-created under the same id, driver reset) contributes nothing this cycle.
    ClientMap reset = cur;
    reset[1].gfx_ns = 5;
    p = usage_delta(cur, reset, 500000000);
    REQUIRE(p.has_rate);
    CHECK(p.gfx_pct == doctest::Approx(0.0));
    // A new client has no baseline: no contribution; no common client at all: no rate.
    ClientMap fresh;
    fresh[7] = u;
    CHECK_FALSE(usage_delta(prev, fresh, 500000000).has_rate);
    CHECK_FALSE(usage_delta(prev, cur, 0).has_rate);
}

// ---- NVML (src/layer/hud/nvml.h): the pure half ---------------------------------------------------------------------
#include "layer/hud/nvml.h"

TEST_CASE("hud nvml: error names") {
    CHECK(nvml::error_name(nvml::kSuccess) == "ok");
    CHECK(nvml::error_name(nvml::kErrNotSupported) == "not_supported");
    CHECK(nvml::error_name(nvml::kErrDriverNotLoaded) == "driver_not_loaded");
    CHECK(nvml::error_name(nvml::kErrLibRmVersionMismatch) == "lib_rm_version_mismatch");
    CHECK(nvml::error_name(nvml::kErrGpuIsLost) == "gpu_is_lost");
    CHECK(nvml::error_name(nvml::kNoSymbol) == "no_symbol");
    CHECK(nvml::error_name(nvml::kPidNotListed) == "pid_not_listed");
    CHECK(nvml::error_name(42) == "err_42");
}

TEST_CASE("hud nvml: this process's memory from the running-process lists") {
    using nvml::ProcessInfo;
    const ProcessInfo g[] = {{100, 300ull << 20, 0, 0}, {4242, 512ull << 20, 0, 0}};
    const ProcessInfo c[] = {{4242, 256ull << 20, 0, 0}, {7, 1ull << 30, 0, 0}};
    nvml::ProcMem m = nvml::proc_mem(g, 2, c, 2, 4242);
    CHECK(m.rc == nvml::kSuccess);
    CHECK(m.bytes == (512ull << 20));  // listed twice: the larger entry, not the sum
    CHECK(nvml::proc_mem(g, 2, c, 2, 9).rc == nvml::kPidNotListed);
    CHECK(nvml::proc_mem(nullptr, 0, nullptr, 0, 4242).rc == nvml::kPidNotListed);
    const ProcessInfo na[] = {{4242, nvml::kNvmlValueNotAvailable, 0, 0}};
    CHECK(nvml::proc_mem(na, 1, nullptr, 0, 4242).rc == nvml::kValueNotAvailable);
    m = nvml::proc_mem(na, 1, c, 1, 4242);  // a figure in either list wins over a missing one
    CHECK(m.rc == nvml::kSuccess);
    CHECK(m.bytes == (256ull << 20));
}

TEST_CASE("hud nvml: HUD_SOURCE names of the fields") {
    CHECK(std::string(nvml::source_name(nvml::kUtilGpu)) == "nvml_utilization");
    CHECK(std::string(nvml::source_name(nvml::kUtilMem)) == "nvml_utilization");
    CHECK(std::string(nvml::source_name(nvml::kMemTotal)) == "nvml_memory");
    CHECK(std::string(nvml::source_name(nvml::kFan)) == "nvml_fan");
    CHECK(std::string(nvml::source_name(nvml::kProcMem)) == "nvml_proc");
    nvml::Reading r;
    for (int rc : r.rc) CHECK(rc == nvml::kNotAsked);
}
