// Chaos mode (WDB_TEST_CHAOS=1), C0 and C1: knob parsing, conflicts, B / A selection, hetero in decide_report, and the diff
// functions on synthetic data. The Vulkan collector is exercised by the icd_bringup integration run.
#include "doctest/doctest.h"

#include <algorithm>
#include <atomic>

#include "common/config.h"
#include "common/log.h"
#include "layer/mirror/chaos.h"
#include "layer/mirror/icd.h"
#include "layer/mirror/topology.h"

using namespace wdb;
using namespace wdb::mirror;

namespace {

DeviceIdentity gpu(const char* name, uint32_t device_id, uint32_t type, int bus, uint8_t uuid) {
    DeviceIdentity d;
    d.name = name;
    d.vendor_id = 0x1002;
    d.device_id = device_id;
    d.driver_version = 100;
    d.device_type = type;
    d.has_id = true;
    d.device_uuid.fill(uuid);
    d.has_pci = true;
    d.bdf = {0, bus, 0, 0};
    d.mem_types = {{1, 0}, {6, 1}};
    d.heaps = {{1000, 1}, {2000, 0}};
    d.limits = {{"maxImageDimension2D", 16384}, {"maxPushConstantsSize", 256}};
    return d;
}

DeviceIdentity dgpu(int bus = 3, uint8_t uuid = 1) { return gpu("AMD Radeon RX 9070 XT", 0x7550, VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU, bus, uuid); }
DeviceIdentity igpu(int bus = 14, uint8_t uuid = 2) { return gpu("AMD Radeon Graphics (RADV RAPHAEL_MENDOCINO)", 0x164e, VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU, bus, uuid); }

const ChaosRecord* find(const ChaosDiff& d, const std::string& kind, const std::string& name) {
    for (const ChaosRecord& r : d.records)
        if (r.kind == kind && r.name == name) return &r;
    return nullptr;
}

}  // namespace

TEST_CASE("chaos: WDB_TEST_CHAOS is a boolean knob, off by default") {
    CHECK_FALSE(IcdConfig::from_config(Config::build({}, "")).chaos);
    CHECK(IcdConfig::from_config(Config::build({"WDB_TEST_CHAOS=1"}, "")).chaos);
    CHECK(IcdConfig::from_config(Config::build({}, "WDB_TEST_CHAOS=true\n")).chaos);
    CHECK_FALSE(IcdConfig::from_config(Config::build({"WDB_TEST_CHAOS=0"}, "")).chaos);
    CHECK_FALSE(IcdConfig::from_config(Config::build({"WDB_TEST_CHAOS=maybe"}, "")).chaos);
    Config c = Config::build({"WDB_TEST_CHAOS=1"}, "");
    CHECK(c.warnings().empty());  // a known knob
    IcdConfig ic = IcdConfig::from_config(Config::build({"WDB_GPU_A= 0000:03:00.0 "}, ""));
    CHECK(ic.gpu_a_spec == "0000:03:00.0");
    CHECK(IcdConfig::from_config(Config::build({}, "")).gpu_a_spec.empty());
}

TEST_CASE("chaos: conflict resolution") {
    ChaosPlan p = resolve_chaos(false, true, IsolationMode::Got);  // no chaos: nothing to resolve
    CHECK_FALSE(p.active);
    CHECK_FALSE(p.conflict);
    CHECK_FALSE(p.isolation_ignored);

    p = resolve_chaos(true, false, IsolationMode::None);
    CHECK(p.active);
    CHECK_FALSE(p.conflict);
    CHECK_FALSE(p.isolation_ignored);

    p = resolve_chaos(true, true, IsolationMode::None);  // same device: refused
    CHECK_FALSE(p.active);
    CHECK(p.conflict);

    p = resolve_chaos(true, true, IsolationMode::Got);  // the refusal wins; no isolation warning
    CHECK(p.conflict);
    CHECK_FALSE(p.isolation_ignored);

    p = resolve_chaos(true, false, IsolationMode::Got);  // isolation is ignored with one warning
    CHECK(p.active);
    CHECK(p.isolation_ignored);
}

TEST_CASE("chaos: B auto-selection") {
    const DeviceIdentity a = dgpu();
    // Zero candidates (only A enumerated).
    BSelection s = select_b_chaos({a}, a, "");
    CHECK(s.status.code == IcdError::ChaosNoB);
    CHECK(select_b_chaos({}, a, "").status.code == IcdError::ChaosNoB);
    // One candidate, wherever it sits in the list.
    s = select_b_chaos({a, igpu()}, a, "");
    REQUIRE(s.status.ok());
    CHECK(s.device == 1);
    CHECK(s.how == "chaos-only");
    s = select_b_chaos({igpu(), a}, a, "");
    REQUIRE(s.status.ok());
    CHECK(s.device == 0);
    // Two candidates without WDB_GPU_B: ambiguous, and the detail lists them.
    s = select_b_chaos({a, igpu(14, 2), igpu(15, 3)}, a, "");
    CHECK(s.status.code == IcdError::ChaosAmbiguousB);
    CHECK(s.status.detail.find("0000:0e:00.0") != std::string::npos);
    CHECK(s.status.detail.find("0000:0f:00.0") != std::string::npos);
    CHECK(s.status.detail.find("0000:03:00.0") == std::string::npos);  // A is not a candidate
    // WDB_GPU_B resolves the ambiguity, with or without the domain.
    s = select_b_chaos({a, igpu(14, 2), igpu(15, 3)}, a, "0f:00.0");
    REQUIRE(s.status.ok());
    CHECK(s.device == 2);
    CHECK(s.how == "bdf");
    // WDB_GPU_B errors: malformed, absent, or A itself.
    CHECK(select_b_chaos({a, igpu()}, a, "bogus").status.code == IcdError::BadGpuBSpec);
    CHECK(select_b_chaos({a, igpu()}, a, "0000:09:00.0").status.code == IcdError::GpuBNotFound);
    CHECK(select_b_chaos({a, igpu()}, a, "0000:03:00.0").status.code == IcdError::ChaosNoB);
    // Devices without PCI info are listed by index.
    DeviceIdentity l1 = a, l2 = a;
    l1.has_pci = l2.has_pci = false;
    l1.device_uuid.fill(7);
    l2.device_uuid.fill(8);
    DeviceIdentity la = a;
    la.has_pci = false;
    s = select_b_chaos({la, l1, l2}, la, "");
    CHECK(s.status.code == IcdError::ChaosAmbiguousB);
    CHECK(s.status.detail.find("#1,#2") != std::string::npos);
}

TEST_CASE("chaos: A must be discrete or named") {
    std::string why;
    CHECK(chaos_a_allowed(dgpu(), false, &why));
    CHECK(why.empty());
    CHECK_FALSE(chaos_a_allowed(igpu(), false, &why));
    CHECK(why.find("integrated") != std::string::npos);
    CHECK(chaos_a_allowed(igpu(), true));  // named by WDB_GPU_A
    DeviceIdentity cpu = dgpu();
    cpu.device_type = VK_PHYSICAL_DEVICE_TYPE_CPU;
    CHECK_FALSE(chaos_a_allowed(cpu, false));
    CHECK(chaos_a_allowed(cpu, true));
}

TEST_CASE("chaos: error names and the MIRROR_CHAOS device string") {
    CHECK(std::string(to_string(IcdError::ChaosNoB)) == "chaos_no_b");
    CHECK(std::string(to_string(IcdError::ChaosAmbiguousB)) == "chaos_ambiguous_b");
    CHECK(std::string(to_string(IcdError::ChaosAIntegrated)) == "chaos_a_integrated");
    CHECK(std::string(to_string(IcdError::ChaosConflict)) == "chaos_conflict");
    CHECK(chaos_device_str(dgpu()) == "AMD_Radeon_RX_9070_XT,0000:03:00.0,0x7550,discrete");
    CHECK(chaos_device_str(igpu(14)) == "AMD_Radeon_Graphics_(RADV_RAPHAEL_MENDOCINO),0000:0e:00.0,0x164e,integrated");
    DeviceIdentity l;
    l.name = "llvmpipe (LLVM 15)";
    l.device_type = VK_PHYSICAL_DEVICE_TYPE_CPU;
    CHECK(chaos_device_str(l) == "llvmpipe_(LLVM_15),-,0x0,cpu");
    // The pair differs: compare_identity is the evidence.
    CHECK(compare_identity(dgpu(), igpu()).find("deviceID(0x7550!=0x164e)") != std::string::npos);
}

TEST_CASE("chaos exec: decide_report under hetero (H11) and probe_topology's hetero branch") {
    DeviceIdentity a = dgpu(), b = igpu();
    ProbeInput in;
    in.a_id = &a;
    in.b_id = &b;
    in.hetero = true;
    // without buffer device addresses a hetero B executes
    TopologyReport r;
    decide_report(in, &r);
    CHECK(r.topology == Topology::TwoCard);
    CHECK(r.caps.hetero);
    CHECK(r.caps.b_exec == BExec::Full);
    CHECK(r.b_exec_reason == nullptr);

    // app_bda with a replay probe that did not say yes: record_only, and a forced full execution cannot override it
    in.app_bda = true;
    in.force = ExecForce::Full;
    TopologyReport u;
    decide_report(in, &u);
    CHECK(u.caps.b_exec == BExec::RecordOnly);
    REQUIRE(u.b_exec_reason != nullptr);
    CHECK(std::string(u.b_exec_reason) == "chaos_bda_unreplayed");
    CHECK(u.force_ignored);
    CHECK(u.caps.host_rung == HostRung::DirectA);

    // replay probe said yes (same-driver pair): full
    TopologyReport y;
    y.replay.ran = true;
    y.replay.outcome = Tri::Yes;
    in.force = ExecForce::Auto;
    decide_report(in, &y);
    CHECK(y.caps.b_exec == BExec::Full);
    CHECK(y.b_exec_reason == nullptr);

    // the same pair without hetero is the ordinary two-card case
    in.hetero = false;
    in.app_bda = false;
    TopologyReport n;
    decide_report(in, &n);
    CHECK_FALSE(n.caps.hetero);
    CHECK(n.caps.b_exec == BExec::Full);

    // probe_topology under hetero: va skipped as two cards, replay only when allowed; the host probes run (stage 2), and decline here
    // without a device call because neither side was created with the extensions; the dmabuf probe never runs across drivers (3.7)
    in.hetero = true;
    in.replay_allowed = false;
    TopologyReport p = probe_topology(in);
    CHECK_FALSE(p.replay.ran);
    CHECK_FALSE(p.va.ran);
    CHECK(p.va.note == "skipped: two cards");
    CHECK_FALSE(p.hostptr.ran);
    CHECK(p.hostptr.note.find("not enabled") != std::string::npos);
    CHECK_FALSE(p.dmabuf.ran);
    CHECK(p.dmabuf.note == "skipped: cross-driver dma-buf CPU map (SIGBUS)");
    CHECK(p.caps.host_rung == HostRung::Shadow);
    in.same_driver = true;
    TopologyReport sd = probe_topology(in);
    CHECK(sd.dmabuf.note.find("not enabled") != std::string::npos);  // same driver: the dmabuf probe is asked (and declines here)
    in.same_driver = false;
    in.b_cap = 4096;  // 3.8.3: a probe whose B allocation does not fit the cap is skipped before any device call
    in.a.ext_host = in.b.ext_host = true;
    TopologyReport bc = probe_topology(in);
    CHECK(bc.hostptr.note == "skipped: B budget (WDB_TEST_CHAOS_B_MAX_MB)");
    in.a.ext_host = in.b.ext_host = false;
    in.b_cap = 0;
    CHECK(p.caps.hetero);
    CHECK(p.caps.b_exec == BExec::Full);
    in.replay_allowed = true;  // allowed, but neither side was created with capture/replay: the probe declines without a device call
    TopologyReport q = probe_topology(in);
    CHECK_FALSE(q.replay.ran);
    CHECK(q.replay.note.find("not enabled") != std::string::npos);
}

TEST_CASE("chaos diff: extensions A has and B lacks") {
    ChaosDeviceInfo a, b;
    a.exts = {"VK_KHR_swapchain", "VK_EXT_foo", "VK_KHR_bar"};
    b.exts = {"VK_KHR_swapchain", "VK_KHR_baz"};  // B-only extensions are not reported
    ChaosDiff d;
    diff_exts(a, b, &d);
    CHECK(d.counts.exts == 2);
    REQUIRE(d.records.size() == 2);
    CHECK(format_record(d.records[0]) == "CHAOS_DIFF kind=ext name=VK_EXT_foo a=1 b=0");
    CHECK(find(d, "ext", "VK_KHR_bar") != nullptr);
}

TEST_CASE("chaos diff: features A=1 B=0 only") {
    ChaosDeviceInfo a, b;
    a.features = {{"S.x", 1}, {"S.y", 1}, {"S.z", 1}, {"T.w", 1}};
    b.features = {{"S.x", 1}, {"S.z", 0}, {"B.only", 1}};  // S.y missing, S.z zero: both lost; B.only is not a loss
    ChaosDiff d;
    diff_features(a, b, &d);
    CHECK(d.counts.features == 3);
    CHECK(find(d, "feature", "S.y") != nullptr);
    CHECK(find(d, "feature", "S.z") != nullptr);
    CHECK(find(d, "feature", "T.w") != nullptr);
    CHECK(find(d, "feature", "S.x") == nullptr);
    CHECK(find(d, "feature", "B.only") == nullptr);
    CHECK(format_record(*find(d, "feature", "S.y")) == "CHAOS_DIFF kind=feature name=S.y a=1 b=0");
}

TEST_CASE("chaos diff: queue families") {
    ChaosDeviceInfo a, b;
    a.queues = {{0xf, 1, 64, 1, 1, 1}, {0x2, 4, 64, 1, 1, 1}, {0x4, 2, 0, 16, 16, 8}};
    b.queues = {{0xf, 1, 64, 1, 1, 1}, {0x6, 2, 48, 8, 8, 1}};
    ChaosDiff d;
    diff_queues(a, b, &d);
    CHECK(find(d, "queue", "family0.flags") == nullptr);
    REQUIRE(find(d, "queue", "family1.flags") != nullptr);
    CHECK(find(d, "queue", "family1.flags")->a == "0x2");
    CHECK(find(d, "queue", "family1.flags")->b == "0x6");
    CHECK(find(d, "queue", "family1.count")->a == "4");
    CHECK(find(d, "queue", "family1.timestampValidBits")->b == "48");
    CHECK(find(d, "queue", "family1.minImageTransferGranularity")->b == "8x8x1");
    REQUIRE(find(d, "queue", "family2") != nullptr);  // present on A only
    CHECK(find(d, "queue", "family2")->a == "present");
    CHECK(find(d, "queue", "family2")->b == "absent");
    CHECK(d.counts.queues == 5);
}

TEST_CASE("chaos diff: memory types and heaps") {
    DeviceIdentity a = dgpu(), b = igpu();
    a.mem_types = {{VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0}, {VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, 1}, {VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 1}};
    b.mem_types = {{VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0}, {VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, 0}};
    a.heaps = {{16000, VK_MEMORY_HEAP_DEVICE_LOCAL_BIT}, {32000, 0}};
    b.heaps = {{2000, VK_MEMORY_HEAP_DEVICE_LOCAL_BIT}, {32000, 0}};
    ChaosDiff d;
    diff_mem(a, b, &d);
    CHECK(find(d, "mem_type", "type0") == nullptr);
    REQUIRE(find(d, "mem_type", "type1") != nullptr);  // heap index differs
    CHECK(find(d, "mem_type", "type1")->a == "HV/h1");
    CHECK(find(d, "mem_type", "type1")->b == "HV/h0");
    REQUIRE(find(d, "mem_type", "type2") != nullptr);  // absent on B
    CHECK(find(d, "mem_type", "type2")->b == "-");
    CHECK(d.counts.mem_types == 2);
    CHECK(d.counts.heaps == 1);
    REQUIRE(find(d, "heap", "heap0") != nullptr);
    CHECK(find(d, "heap", "heap0")->a == "16000/0x1");
    CHECK(find(d, "heap", "heap0")->b == "2000/0x1");
}

TEST_CASE("chaos diff: limits and subgroup properties") {
    DeviceIdentity a = dgpu(), b = igpu();
    b.limits = {{"maxImageDimension2D", 16384}, {"maxPushConstantsSize", 128}};
    ChaosDeviceInfo ia, ib;
    ia.subgroup = {true, 64, 0x7ff, 0xfff, true, 32, 64};
    ib.subgroup = {true, 64, 0x7ff, 0x1ff, true, 64, 64};
    ChaosDiff d;
    diff_limits(a, b, &d);
    diff_subgroup(ia, ib, &d);
    CHECK(find(d, "limit", "maxImageDimension2D") == nullptr);
    REQUIRE(find(d, "limit", "maxPushConstantsSize") != nullptr);
    CHECK(find(d, "limit", "maxPushConstantsSize")->a == "256");
    CHECK(find(d, "limit", "maxPushConstantsSize")->b == "128");
    CHECK(find(d, "subgroup", "subgroupSize") == nullptr);
    CHECK(find(d, "subgroup", "supportedStages") == nullptr);
    REQUIRE(find(d, "subgroup", "supportedOperations") != nullptr);
    CHECK(find(d, "subgroup", "supportedOperations")->a == "0xfff");
    CHECK(find(d, "subgroup", "supportedOperations")->b == "0x1ff");
    CHECK(find(d, "subgroup", "minSubgroupSize")->b == "64");
    CHECK(find(d, "subgroup", "maxSubgroupSize") == nullptr);
    CHECK(d.counts.limits == 3);  // subgroup records count under limits

    // A side without subgroup size control is reported as absent, not as 0.
    ib.subgroup.has_control = false;
    ChaosDiff e;
    diff_subgroup(ia, ib, &e);
    CHECK(find(e, "subgroup", "minSubgroupSize")->b == "-");
}

TEST_CASE("chaos diff: formats, per tiling, A has and B lacks") {
    ChaosDeviceInfo a, b;
    a.formats = {{37, "VK_FORMAT_R8G8B8A8_UNORM", 0x1, 0x7ff, 0x3}, {131, "VK_FORMAT_BC1_RGB_UNORM_BLOCK", 0, 0x1, 0}, {9, "VK_FORMAT_R8_UNORM", 0, 0x3, 0x1}};
    b.formats = {{37, "VK_FORMAT_R8G8B8A8_UNORM", 0x1, 0x3ff, 0x3}, {131, "VK_FORMAT_BC1_RGB_UNORM_BLOCK", 0, 0x1, 0}};  // R8 missing on B
    ChaosDiff d;
    diff_formats(a, b, &d);
    CHECK(find(d, "format", "VK_FORMAT_R8G8B8A8_UNORM.linear") == nullptr);
    REQUIRE(find(d, "format", "VK_FORMAT_R8G8B8A8_UNORM.optimal") != nullptr);
    CHECK(find(d, "format", "VK_FORMAT_R8G8B8A8_UNORM.optimal")->a == "0x7ff");
    CHECK(find(d, "format", "VK_FORMAT_R8G8B8A8_UNORM.optimal")->b == "0x3ff");
    CHECK(find(d, "format", "VK_FORMAT_BC1_RGB_UNORM_BLOCK.optimal") == nullptr);
    CHECK(find(d, "format", "VK_FORMAT_R8_UNORM.optimal") != nullptr);
    CHECK(find(d, "format", "VK_FORMAT_R8_UNORM.buffer") != nullptr);
    CHECK(d.counts.formats == 3);

    // B having more than A is not a loss.
    ChaosDiff r;
    diff_formats(b, a, &r);
    CHECK(r.counts.formats == 0);
}

TEST_CASE("chaos diff: format list covers the core range and the extension formats once") {
    std::vector<int64_t> v = chaos_format_list();
    CHECK(std::count(v.begin(), v.end(), 1) == 1);
    CHECK(std::count(v.begin(), v.end(), 184) == 1);
    CHECK(std::count(v.begin(), v.end(), 0) == 0);  // VK_FORMAT_UNDEFINED
    CHECK(std::count(v.begin(), v.end(), 1000156000) == 1);
    CHECK(std::count(v.begin(), v.end(), 1000340001) == 1);
    std::vector<int64_t> s = v;
    std::sort(s.begin(), s.end());
    CHECK(std::adjacent_find(s.begin(), s.end()) == s.end());
    CHECK(v.size() > 200);
}

TEST_CASE("chaos diff: bufferDeviceAddressCaptureReplay is always reported, from either feature struct") {
    ChaosDeviceInfo a, b;
    a.features["VkPhysicalDeviceVulkan12Features.bufferDeviceAddressCaptureReplay"] = 1;
    b.features["VkPhysicalDeviceBufferDeviceAddressFeatures.bufferDeviceAddressCaptureReplay"] = 1;
    CHECK(has_bda_replay(a));
    CHECK(has_bda_replay(b));
    ChaosDiff d;
    note_bda_replay(a, b, &d);
    REQUIRE(d.records.size() == 1);
    CHECK(format_record(d.records[0]) == "CHAOS_DIFF kind=bda_replay name=bufferDeviceAddressCaptureReplay a=1 b=1");
    ChaosDeviceInfo none;
    ChaosDiff e;
    note_bda_replay(a, none, &e);
    CHECK(e.records[0].b == "0");
}

TEST_CASE("chaos diff: diff_chaos orders the sections and the summary counts them") {
    DeviceIdentity ia = dgpu(), ib = igpu();
    ib.heaps = {{2000, 1}, {2000, 0}};
    ib.limits = {{"maxImageDimension2D", 8192}, {"maxPushConstantsSize", 256}};
    ChaosDeviceInfo a, b;
    a.exts = {"VK_A"};
    a.features = {{"S.x", 1}};
    a.queues = {{0xf, 1, 64, 1, 1, 1}};
    b.queues = {{0x7, 1, 64, 1, 1, 1}};
    a.formats = {{9, "VK_FORMAT_R8_UNORM", 0, 3, 0}};
    ChaosDiff d = diff_chaos(ia, a, ib, b);
    CHECK(d.counts.exts == 1);
    CHECK(d.counts.features == 1);
    CHECK(d.counts.queues == 1);
    CHECK(d.counts.mem_types == 0);
    CHECK(d.counts.heaps == 1);
    CHECK(d.counts.limits == 1);
    CHECK(d.counts.formats == 1);
    CHECK(format_summary(d.counts) == "CHAOS_DIFF_SUMMARY exts=1 features=1 queues=1 mem_types=0 heaps=1 limits=1 formats=1");
    std::vector<std::string> kinds;
    for (const ChaosRecord& r : d.records) kinds.push_back(r.kind);
    CHECK(kinds == std::vector<std::string>{"ext", "feature", "queue", "heap", "limit", "format", "bda_replay"});

    // Identical devices: only the always-reported bda_replay record.
    ChaosDiff same = diff_chaos(ia, a, ia, a);
    CHECK(same.records.size() == 1);
    CHECK(format_summary(same.counts) == "CHAOS_DIFF_SUMMARY exts=0 features=0 queues=0 mem_types=0 heaps=0 limits=0 formats=0");
}

// ---- C1 hardening: gates, n/a records, promoted-feature dedupe, once-per-process, the hetero decision ---------------

namespace {

struct LogCapture {
    std::vector<std::string> lines;
    log::Level old;
    LogCapture() : old(log::level()) {
        log::set_level(log::Level::Info);
        log::set_sink([this](const std::string& l) { lines.push_back(l); });
    }
    ~LogCapture() {
        log::set_sink(nullptr);
        log::set_level(old);
    }
    // The message part of each line ("<ns> T../name LEVEL msg"): from the level word on.
    std::vector<std::string> messages() const {
        std::vector<std::string> v;
        for (std::string l : lines) {
            while (!l.empty() && l.back() == '\n') l.pop_back();
            for (const char* lv : {" INFO ", " WARN ", " ERROR "}) {
                size_t p = l.find(lv);
                if (p != std::string::npos) {
                    v.push_back(l.substr(p + 6));
                    break;
                }
            }
        }
        return v;
    }
};

FormatCaps fmt(int64_t id, const char* name, uint32_t lin, uint32_t opt, uint32_t buf, bool queried = true) {
    FormatCaps f;
    f.format = id;
    f.name = name;
    f.linear = lin;
    f.optimal = opt;
    f.buffer = buf;
    f.queried = queried;
    return f;
}

// A: the RX 9070 XT (RDNA4); B: the Raphael iGPU (RDNA2).
void xt_vs_raphael(DeviceIdentity* ia, ChaosDeviceInfo* a, DeviceIdentity* ib, ChaosDeviceInfo* b) {
    *ia = dgpu();
    *ib = igpu();
    ib->mem_types[1] = {7, 1};
    ib->heaps[0] = {500, 1};
    ib->limits[0].value = 8192;
    a->exts = {"VK_KHR_swapchain", "VK_KHR_ray_tracing_pipeline", "VK_EXT_mesh_shader", "VK_KHR_maintenance5", "VK_KHR_sampler_ycbcr_conversion"};
    b->exts = {"VK_KHR_swapchain", "VK_KHR_sampler_ycbcr_conversion", "VK_KHR_present_wait"};  // B-only extensions are not listed
    a->features = {{"VkPhysicalDeviceVulkan12Features.bufferDeviceAddress", 1},
                   {"VkPhysicalDeviceVulkan12Features.bufferDeviceAddressCaptureReplay", 1},
                   {"VkPhysicalDeviceVulkan12Features.shaderFloat16", 1},
                   {"VkPhysicalDeviceShaderFloat16Int8Features.shaderFloat16", 1},  // promoted: same member as the Vulkan12 record
                   {"VkPhysicalDeviceRayTracingPipelineFeaturesKHR.rayTracingPipeline", 1},
                   {"VkPhysicalDeviceMeshShaderFeaturesEXT.meshShader", 1},
                   {"VkPhysicalDeviceMeshShaderFeaturesEXT.taskShader", 1}};
    b->features = {{"VkPhysicalDeviceVulkan12Features.bufferDeviceAddress", 1}};
    b->unqueried_structs = {"VkPhysicalDeviceMeshShaderFeaturesEXT"};  // B has neither the extension nor the version: not asked
    a->queues = {{0x1f, 1, 64, 1, 1, 1}, {0x0e, 4, 64, 1, 1, 1}, {0x0c, 2, 64, 16, 16, 8}};
    b->queues = {{0x1f, 1, 64, 1, 1, 1}, {0x0e, 2, 64, 1, 1, 1}};
    a->subgroup = {true, 64, 0x1f, 0x1ff, true, 32, 64};
    b->subgroup = {true, 32, 0x1f, 0xff, false, 0, 0};
    a->formats = {fmt(37, "VK_FORMAT_R8G8B8A8_UNORM", 0x1, 0x7ff, 0x3), fmt(1000066000, "VK_FORMAT_ASTC_4x4_SFLOAT_BLOCK", 0, 0x1, 0),
                  fmt(1000054000, "VK_FORMAT_PVRTC1_2BPP_UNORM_BLOCK_IMG", 0, 0, 0)};
    b->formats = {fmt(37, "VK_FORMAT_R8G8B8A8_UNORM", 0x1, 0x1ff, 0x3), fmt(1000066000, "VK_FORMAT_ASTC_4x4_SFLOAT_BLOCK", 0, 0, 0, false),
                  fmt(1000054000, "VK_FORMAT_PVRTC1_2BPP_UNORM_BLOCK_IMG", 0, 0, 0, false)};
}

}  // namespace

TEST_CASE("chaos: feature struct gate (VulkanNN on min(instance, device); others on extension or promotion version)") {
    const std::vector<std::string> none, sg = {"VK_EXT_subgroup_size_control"};
    const uint32_t v10 = VK_API_VERSION_1_0, v11 = VK_API_VERSION_1_1, v12 = VK_API_VERSION_1_2, v13 = VK_API_VERSION_1_3;
    // Vulkan12Features: min(instance, device) >= 1.2
    CHECK(feature_struct_queryable("VkPhysicalDeviceVulkan12Features", "VK_VERSION_1_2", v13, v13, none));
    CHECK_FALSE(feature_struct_queryable("VkPhysicalDeviceVulkan12Features", "VK_VERSION_1_2", v11, v13, none));  // instance too old
    CHECK_FALSE(feature_struct_queryable("VkPhysicalDeviceVulkan12Features", "VK_VERSION_1_2", v13, v11, none));  // device too old
    CHECK(feature_struct_queryable("VkPhysicalDeviceVulkan12Features", "VK_VERSION_1_2", v12, v12, none));
    CHECK_FALSE(feature_struct_queryable("VkPhysicalDeviceVulkan12Features", "VK_VERSION_1_2", v12, VK_MAKE_API_VERSION(0, 1, 1, 200), {"VK_KHR_x"}));  // no extension alternative
    // VulkanMemoryModelFeatures is not a VulkanNN struct: the device version alone gates it
    CHECK(feature_struct_queryable("VkPhysicalDeviceVulkanMemoryModelFeatures", "VK_VERSION_1_2,VK_KHR_vulkan_memory_model", v10, v12, none));
    // promoted extension struct: satisfied by the device version (instance ignored) or by the extension
    CHECK(feature_struct_queryable("VkPhysicalDeviceSubgroupSizeControlFeatures", "VK_VERSION_1_3,VK_EXT_subgroup_size_control", v10, v13, none));
    CHECK(feature_struct_queryable("VkPhysicalDeviceSubgroupSizeControlFeatures", "VK_VERSION_1_3,VK_EXT_subgroup_size_control", v10, v12, sg));
    CHECK_FALSE(feature_struct_queryable("VkPhysicalDeviceSubgroupSizeControlFeatures", "VK_VERSION_1_3,VK_EXT_subgroup_size_control", v13, v12, none));
    // extension-only struct, and the empty gate
    CHECK(feature_struct_queryable("VkPhysicalDeviceMeshShaderFeaturesEXT", "VK_EXT_mesh_shader", v13, v13, {"VK_EXT_mesh_shader"}));
    CHECK_FALSE(feature_struct_queryable("VkPhysicalDeviceMeshShaderFeaturesEXT", "VK_EXT_mesh_shader", v13, v13, none));
    CHECK(feature_struct_queryable("VkPhysicalDeviceFeatures", "VK_VERSION_1_0", v10, v10, none));
    CHECK(feature_struct_queryable("VkPhysicalDeviceAnything", "", v10, v10, none));
}

TEST_CASE("chaos: extension format gate") {
    const std::vector<std::string> none;
    const uint32_t v10 = VK_API_VERSION_1_0, v11 = VK_API_VERSION_1_1, v13 = VK_API_VERSION_1_3, v14 = VK_API_VERSION_1_4;
    CHECK(format_queryable(37, v10, none));  // core formats: always
    CHECK(format_queryable(1000156000, v11, none));
    CHECK_FALSE(format_queryable(1000156000, v10, none));
    CHECK(format_queryable(1000156000, v10, {"VK_KHR_sampler_ycbcr_conversion"}));
    CHECK(format_queryable(1000066000, v13, none));  // ASTC HDR
    CHECK_FALSE(format_queryable(1000066000, v11, none));
    CHECK(format_queryable(1000066013, v11, {"VK_EXT_texture_compression_astc_hdr"}));
    CHECK(format_queryable(1000340000, v13, none));  // 4444
    CHECK(format_queryable(1000340001, v11, {"VK_EXT_4444_formats"}));
    CHECK_FALSE(format_queryable(1000340001, v11, none));
    CHECK(format_queryable(1000330003, v13, none));  // 444 2-plane
    CHECK(format_queryable(1000330000, v11, {"VK_EXT_ycbcr_2plane_444_formats"}));
    CHECK_FALSE(format_queryable(1000330000, v11, none));
    CHECK(format_queryable(1000470000, v14, none));  // A1B5G5R5, A8
    CHECK_FALSE(format_queryable(1000470001, v13, none));
    CHECK(format_queryable(1000470001, v13, {"VK_KHR_maintenance5"}));
    CHECK_FALSE(format_queryable(1000054000, v14, none));  // PVRTC: the extension only
    CHECK(format_queryable(1000054007, v10, {"VK_IMG_format_pvrtc"}));
}

TEST_CASE("chaos: a 9070 XT against Raphael, exact records and counts") {
    DeviceIdentity ia, ib;
    ChaosDeviceInfo a, b;
    xt_vs_raphael(&ia, &a, &ib, &b);
    const ChaosDiff d = diff_chaos(ia, a, ib, b);
    std::vector<std::string> got;
    for (const ChaosRecord& r : d.records) got.push_back(format_record(r));
    const std::vector<std::string> want = {
        "CHAOS_DIFF kind=ext name=VK_KHR_ray_tracing_pipeline a=1 b=0",
        "CHAOS_DIFF kind=ext name=VK_EXT_mesh_shader a=1 b=0",
        "CHAOS_DIFF kind=ext name=VK_KHR_maintenance5 a=1 b=0",
        "CHAOS_DIFF kind=feature name=VkPhysicalDeviceMeshShaderFeaturesEXT a=2 b=n/a",
        "CHAOS_DIFF kind=feature name=VkPhysicalDeviceRayTracingPipelineFeaturesKHR.rayTracingPipeline a=1 b=0",
        "CHAOS_DIFF kind=feature name=VkPhysicalDeviceShaderFloat16Int8Features.shaderFloat16 a=1 b=0",
        "CHAOS_DIFF kind=feature name=VkPhysicalDeviceVulkan12Features.bufferDeviceAddressCaptureReplay a=1 b=0",
        "CHAOS_DIFF kind=feature name=VkPhysicalDeviceVulkan12Features.shaderFloat16 a=1 b=0",
        "CHAOS_DIFF kind=queue name=family1.count a=4 b=2",
        "CHAOS_DIFF kind=queue name=family2 a=present b=absent",
        "CHAOS_DIFF kind=mem_type name=type1 a=" + format_mem_flags(6) + "/h1 b=" + format_mem_flags(7) + "/h1",
        "CHAOS_DIFF kind=heap name=heap0 a=1000/0x1 b=500/0x1",
        "CHAOS_DIFF kind=limit name=maxImageDimension2D a=16384 b=8192",
        "CHAOS_DIFF kind=subgroup name=subgroupSize a=64 b=32",
        "CHAOS_DIFF kind=subgroup name=supportedOperations a=0x1ff b=0xff",
        "CHAOS_DIFF kind=subgroup name=minSubgroupSize a=32 b=-",
        "CHAOS_DIFF kind=subgroup name=maxSubgroupSize a=64 b=-",
        "CHAOS_DIFF kind=format name=VK_FORMAT_R8G8B8A8_UNORM.optimal a=0x7ff b=0x1ff",
        "CHAOS_DIFF kind=format name=VK_FORMAT_ASTC_4x4_SFLOAT_BLOCK a=0x1 b=n/a",
        "CHAOS_DIFF kind=bda_replay name=bufferDeviceAddressCaptureReplay a=1 b=0",
    };
    CHECK(got == want);
    // features: the n/a struct, rayTracingPipeline, the capture-replay bit and Vulkan12.shaderFloat16 count; the promoted
    // ShaderFloat16Int8 duplicate is logged but not counted. PVRTC (no bits on A) logs nothing.
    CHECK(format_summary(d.counts) == "CHAOS_DIFF_SUMMARY exts=3 features=4 queues=2 mem_types=1 heaps=1 limits=5 formats=2");
}

TEST_CASE("chaos: log_chaos_diff writes the records, the skips and the summary, in that order") {
    DeviceIdentity ia, ib;
    ChaosDeviceInfo a, b;
    xt_vs_raphael(&ia, &a, &ib, &b);
    a.skipped = {"subgroup:api_below_1_1"};
    b.skipped = {"features2:no_features2_command"};
    LogCapture cap;
    const ChaosDiff d = chaos_log_report(ia, a, ib, b);
    const std::vector<std::string> m = cap.messages();
    REQUIRE(m.size() == d.records.size() + 3);
    for (size_t i = 0; i < d.records.size(); ++i) CHECK(m[i] == format_record(d.records[i]));
    CHECK(m[d.records.size()] == "CHAOS_DIFF_SKIPPED side=A section=subgroup:api_below_1_1");
    CHECK(m[d.records.size() + 1] == "CHAOS_DIFF_SKIPPED side=B section=features2:no_features2_command");
    CHECK(m.back() == format_summary(d.counts));
    CHECK(cap.lines[0].find(" INFO CHAOS_DIFF kind=ext name=VK_KHR_ray_tracing_pipeline a=1 b=0\n") != std::string::npos);
    CHECK(cap.lines[d.records.size()].find(" WARN CHAOS_DIFF_SKIPPED ") != std::string::npos);
}

TEST_CASE("chaos: struct n/a on both sides or with nothing set on the other side logs nothing") {
    ChaosDeviceInfo a, b;
    a.unqueried_structs = {"VkPhysicalDeviceX", "VkPhysicalDeviceY"};
    b.unqueried_structs = {"VkPhysicalDeviceX"};          // X: both cannot
    b.features = {{"VkPhysicalDeviceY.someFeature", 0}};  // Y: B has nothing set
    a.formats = {fmt(1000066000, "F", 0, 0, 0, false)};
    b.formats = {fmt(1000066000, "F", 0, 0, 0, false)};
    ChaosDiff d;
    diff_features(a, b, &d);
    diff_formats(a, b, &d);
    CHECK(d.records.empty());
    b.features = {{"VkPhysicalDeviceY.someFeature", 1}};  // now B has one set and A cannot be asked: n/a on A
    diff_features(a, b, &d);
    REQUIRE(d.records.size() == 1);
    CHECK(format_record(d.records[0]) == "CHAOS_DIFF kind=feature name=VkPhysicalDeviceY a=n/a b=1");
    CHECK(d.counts.features == 1);
}

TEST_CASE("chaos: the report is claimed once per process (and once per flag)") {
    std::atomic<bool> flag{false};
    CHECK(claim_chaos_report(&flag));
    CHECK_FALSE(claim_chaos_report(&flag));
    CHECK_FALSE(claim_chaos_report(&flag));
    std::atomic<bool> other{false};
    CHECK(claim_chaos_report(&other));  // independent flags
    // The process-wide flag: the first call anywhere wins, every later one loses.
    const bool first = claim_chaos_report();
    (void)first;
    CHECK_FALSE(claim_chaos_report());
    CHECK_FALSE(claim_chaos_report());
}

TEST_CASE("chaos: hetero decision: report when due, nothing else, no fallback (chaos exec)") {
    std::vector<std::string> calls;
    ChaosHooks h;
    h.report = [&] {
        calls.push_back("report");
        DeviceIdentity ia, ib;
        ChaosDeviceInfo a, b;
        xt_vs_raphael(&ia, &a, &ib, &b);
        (void)chaos_log_report(ia, a, ib, b);
    };
    h.tear_down_b = [&] { calls.push_back("tear_down_b"); };

    {  // hetero, this instance owns the report
        LogCapture cap;
        ChaosGate g = chaos_after_bring_up(true, true, true, "deviceID,name", h);
        CHECK_FALSE(g.fall_back);
        CHECK(g.reason.empty());
        CHECK(calls == std::vector<std::string>{"report"});
        CHECK(cap.messages().back().rfind("CHAOS_DIFF_SUMMARY ", 0) == 0);
    }
    calls.clear();
    {  // hetero, a later instance: nothing at all
        ChaosGate g = chaos_after_bring_up(true, true, false, "deviceID", h);
        CHECK_FALSE(g.fall_back);
        CHECK(calls.empty());
    }
    calls.clear();
    {  // identical pair under chaos: the report only, the normal mirror path continues, B is not torn down
        ChaosGate g = chaos_after_bring_up(true, false, true, "ok", h);
        CHECK_FALSE(g.fall_back);
        CHECK(calls == std::vector<std::string>{"report"});
    }
    calls.clear();
    {  // identical pair, later instance: nothing at all
        ChaosGate g = chaos_after_bring_up(true, false, false, "ok", h);
        CHECK_FALSE(g.fall_back);
        CHECK(calls.empty());
    }
    {  // no chaos: nothing at all, even with stray inputs
        ChaosGate g = chaos_after_bring_up(false, true, true, "x", h);
        CHECK_FALSE(g.fall_back);
        CHECK(calls.empty());
    }
}
