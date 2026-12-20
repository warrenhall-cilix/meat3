#include "doctest/doctest.h"

#include <string>

#include "layer/mirror/topology.h"
#include "layer/mirror/capture_replay.h"

#include <algorithm>
#include <string>
#include <vector>

#include <csignal>
#include <cstdio>

#include <sys/mman.h>
#include <sys/wait.h>

using namespace wdb::mirror;

TEST_CASE("topology: xreplay_verdict (ruling 42)") {
    // Measured on the owner's pair 2026-11-18: NVIDIA's device address 0xe000000000, RADV refuses it.
    CHECK(xreplay_verdict(VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS, 0xe000000000ull, 0, 0) == Tri::No);
    CHECK(xreplay_verdict(VK_SUCCESS, 0xe000000000ull, 0xe000000000ull, 0xe000000000ull) == Tri::Yes);
    // Both of B's addresses must match exactly.
    CHECK(xreplay_verdict(VK_SUCCESS, 0xe000000000ull, 0xe000000000ull, 0xffff80e000000000ull) == Tri::No);
    CHECK(xreplay_verdict(VK_SUCCESS, 0xe000000000ull, 0xffff80e000000000ull, 0xe000000000ull) == Tri::No);
    CHECK(xreplay_verdict(VK_SUCCESS, 0xe000000000ull, 0, 0) == Tri::No);
    // Another error, or no address from A: unknown.
    CHECK(xreplay_verdict(VK_ERROR_OUT_OF_DEVICE_MEMORY, 0xe000000000ull, 0, 0) == Tri::Unknown);
    CHECK(xreplay_verdict(VK_SUCCESS, 0, 0, 0) == Tri::Unknown);
}

TEST_CASE("topology: replay_outcome") {
    CHECK(replay_outcome(true, VK_SUCCESS) == Tri::Yes);
    CHECK(replay_outcome(true, VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS) == Tri::No);
    CHECK(replay_outcome(true, VK_ERROR_OUT_OF_DEVICE_MEMORY) == Tri::Unknown);
    CHECK(replay_outcome(false, VK_SUCCESS) == Tri::Unknown);
}

TEST_CASE("topology: replay_verdict needs both B buffers on A's address") {
    const char* why = nullptr;
    constexpr uint64_t A = 0xffffbfffffbc0000ull;
    // RADV two cards: the replayed memory gives both buffers A's address (buf_opaque is non-zero there and plays no part).
    CHECK(replay_verdict(Tri::Yes, A, A, A, A, &why) == Tri::Yes);
    CHECK(why == nullptr);
    // RADV one card (facts.md): the allocation is refused; the verdict passes the probe's No through.
    CHECK(replay_verdict(Tri::No, A, A, 0, 0, &why) == Tri::No);
    CHECK(replay_verdict(Tri::Unknown, A, A, 0, 0, &why) == Tri::Unknown);
    CHECK(replay_verdict(Tri::Yes, 0, A, A, A, &why) == Tri::Unknown);
    CHECK(std::string(why).find("no opaque") != std::string::npos);
    CHECK(replay_verdict(Tri::Yes, A, A, A + 0x10000, A, &why) == Tri::No);
    // A driver whose buffers carry their own address: the capture-replay buffer lands on A's address, a plain buffer (what
    // the pairing creates for the app) does not, so B would run BDA work with wrong pointers. Not isolated for our purposes.
    CHECK(replay_verdict(Tri::Yes, A, A, A, A + 0x200000, &why) == Tri::No);
    CHECK(std::string(why).find("plain buffer") != std::string::npos);
    CHECK(replay_verdict(Tri::Yes, A, A, A, 0, &why) == Tri::Unknown);
}

TEST_CASE("topology: replay_confirm_verdict (the NVIDIA confirmation step)") {
    // RADV answers at once; nothing is retried and the verdict is replay_outcome's.
    CHECK_FALSE(replay_confirm_wanted(VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS));
    CHECK_FALSE(replay_confirm_wanted(VK_SUCCESS));
    CHECK(replay_confirm_verdict(VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS, false, VK_SUCCESS, false) == Tri::No);
    CHECK(replay_confirm_verdict(VK_SUCCESS, false, VK_SUCCESS, false) == Tri::Yes);
    CHECK(replay_confirm_verdict(VK_ERROR_OUT_OF_HOST_MEMORY, false, VK_SUCCESS, false) == Tri::Unknown);
    // NVIDIA 615.78 on one card: the range is taken (OOM); after A frees it B gets exactly A's address => shared.
    CHECK(replay_confirm_wanted(VK_ERROR_OUT_OF_DEVICE_MEMORY));
    CHECK(replay_confirm_verdict(VK_ERROR_OUT_OF_DEVICE_MEMORY, true, VK_SUCCESS, true) == Tri::No);
    // Anything short of that proves nothing.
    CHECK(replay_confirm_verdict(VK_ERROR_OUT_OF_DEVICE_MEMORY, false, VK_SUCCESS, true) == Tri::Unknown);
    CHECK(replay_confirm_verdict(VK_ERROR_OUT_OF_DEVICE_MEMORY, true, VK_ERROR_OUT_OF_DEVICE_MEMORY, false) == Tri::Unknown);
    CHECK(replay_confirm_verdict(VK_ERROR_OUT_OF_DEVICE_MEMORY, true, VK_SUCCESS, false) == Tri::Unknown);
}

TEST_CASE("topology: drm heuristic") {
    CHECK(drm_heuristic(true, true, 0) == Tri::No);     // libdrm dedup: no new fd, same VM
    CHECK(drm_heuristic(true, true, 1) == Tri::Yes);    // a new fd on the same node: own drm_file
    CHECK(drm_heuristic(true, false, 1) == Tri::Unknown);
    CHECK(drm_heuristic(false, false, 0) == Tri::Unknown);
}

TEST_CASE("topology: decide_vm_isolated") {
    bool conflict = true;
    std::string basis;
    CHECK(decide_vm_isolated(Tri::Yes, Tri::Unknown, Tri::Unknown, &conflict, &basis) == Tri::Yes);
    CHECK(basis == "replay");
    CHECK_FALSE(conflict);
    CHECK(decide_vm_isolated(Tri::No, Tri::No, Tri::Unknown, &conflict, &basis) == Tri::No);
    CHECK_FALSE(conflict);
    // Primary says shared, heuristics say isolated: primary wins, conflict flagged.
    CHECK(decide_vm_isolated(Tri::No, Tri::Yes, Tri::Unknown, &conflict, &basis) == Tri::No);
    CHECK(conflict);
    CHECK(decide_vm_isolated(Tri::No, Tri::Unknown, Tri::Yes, &conflict, &basis) == Tri::No);
    CHECK(conflict);
    // No replay: VA overlap proves isolation, then the fd heuristic.
    CHECK(decide_vm_isolated(Tri::Unknown, Tri::No, Tri::Yes, &conflict, &basis) == Tri::Yes);
    CHECK(basis == "va_overlap");
    CHECK(decide_vm_isolated(Tri::Unknown, Tri::No, Tri::Unknown, &conflict, &basis) == Tri::No);
    CHECK(basis == "drm_fd");
    CHECK(decide_vm_isolated(Tri::Unknown, Tri::Unknown, Tri::Unknown, &conflict, &basis) == Tri::Unknown);
    CHECK(basis == "none");
    CHECK(decide_vm_isolated(Tri::Unknown, Tri::Unknown, Tri::Unknown, nullptr, nullptr) == Tri::Unknown);
}

TEST_CASE("topology: decide_topology") {
    CHECK(decide_topology(false, Tri::Unknown) == Topology::TwoCard);
    CHECK(decide_topology(false, Tri::No) == Topology::TwoCard);
    CHECK(decide_topology(true, Tri::Yes) == Topology::SameIso);
    CHECK(decide_topology(true, Tri::No) == Topology::SameShared);
    CHECK(decide_topology(true, Tri::Unknown) == Topology::SameShared);  // unknown is treated as shared
}

TEST_CASE("topology: b_exec policy") {
    CHECK(decide_b_exec(Topology::SameShared, true, ExecForce::Auto) == BExec::RecordOnly);
    CHECK(decide_b_exec(Topology::SameShared, false, ExecForce::Auto) == BExec::Full);
    CHECK(decide_b_exec(Topology::SameIso, true, ExecForce::Auto) == BExec::Full);
    CHECK(decide_b_exec(Topology::TwoCard, true, ExecForce::Auto) == BExec::Full);
    CHECK(decide_b_exec(Topology::SameShared, true, ExecForce::Full) == BExec::Full);
    CHECK(decide_b_exec(Topology::SameIso, false, ExecForce::RecordOnly) == BExec::RecordOnly);
    CHECK(parse_b_exec("") == ExecForce::Auto);
    CHECK(parse_b_exec("Record_Only") == ExecForce::RecordOnly);
    CHECK(parse_b_exec("full") == ExecForce::Full);
    CHECK_FALSE(parse_b_exec("both"));
}

TEST_CASE("topology: host rung ladder") {
    HostRungProbe p;
    CHECK(decide_host_rung(p) == HostRung::Shadow);  // nothing proven
    p.hostptr = Tri::Yes;
    CHECK(decide_host_rung(p) == HostRung::Hostptr);
    p.dmabuf = Tri::Yes;
    CHECK(decide_host_rung(p) == HostRung::Dmabuf);  // dmabuf first
    p.dmabuf = Tri::No;
    CHECK(decide_host_rung(p) == HostRung::Hostptr);
    p.hostptr = Tri::Unknown;
    p.dmabuf = Tri::Unknown;
    CHECK(decide_host_rung(p) == HostRung::Shadow);  // an unproven rung is never chosen
    p.dmabuf = Tri::Yes;
    p.hostptr = Tri::Yes;
    p.lavapipe = true;
    CHECK(decide_host_rung(p) == HostRung::Shadow);  // lavapipe policy
}

// Ruling 48: on two physical devices a live dma-buf import makes every submit of the importer wait for the exporter's work
// (hostshare --cross-sync on the RX 9070 XT + integrated RADV pair): hostptr, never dmabuf.
TEST_CASE("topology: host rung ladder on two physical devices") {
    HostRungProbe p;
    p.two_devices = true;
    p.dmabuf = Tri::Yes;
    p.hostptr = Tri::Yes;
    CHECK(decide_host_rung(p) == HostRung::Hostptr);
    CHECK(std::string(host_rung_basis(p)) == "hostptr_probe");
    p.hostptr = Tri::No;
    CHECK(decide_host_rung(p) == HostRung::Shadow);  // the dma-buf rung is never taken there
    CHECK(std::string(host_rung_basis(p)) == "dmabuf_serialises");
    p.dmabuf = Tri::No;
    CHECK(decide_host_rung(p) == HostRung::Shadow);
    CHECK(std::string(host_rung_basis(p)) == "baseline");
    p.b_record_only = true;
    CHECK(decide_host_rung(p) == HostRung::DirectA);  // unchanged
    // one physical device: unchanged, dmabuf first
    HostRungProbe one;
    one.dmabuf = Tri::Yes;
    one.hostptr = Tri::Yes;
    CHECK(decide_host_rung(one) == HostRung::Dmabuf);
    CHECK(std::string(host_rung_basis(one)) == "dmabuf_probe");
}

TEST_CASE("topology: record_only B maps A's memory directly") {
    // B never executes: its memory contents do not matter, so nothing is shadowed or shared (whatever the probes said).
    HostRungProbe p;
    p.b_record_only = true;
    CHECK(decide_host_rung(p) == HostRung::DirectA);
    CHECK(std::string(host_rung_basis(p)) == "b_record_only");
    p.dmabuf = Tri::Yes;
    p.hostptr = Tri::Yes;
    CHECK(decide_host_rung(p) == HostRung::DirectA);
    p.lavapipe = true;
    CHECK(decide_host_rung(p) == HostRung::DirectA);
    // WDB_TEST_MEM=shadow: the normal ladder, so CI still exercises the shadow path.
    p.force_shadow = true;
    CHECK(decide_host_rung(p) == HostRung::Shadow);
    CHECK(std::string(host_rung_basis(p)) == "lavapipe");
    p.lavapipe = false;
    CHECK(decide_host_rung(p) == HostRung::Dmabuf);
    CHECK(std::string(host_rung_basis(p)) == "dmabuf_probe");
    p.dmabuf = Tri::No;
    CHECK(std::string(host_rung_basis(p)) == "hostptr_probe");
    p.hostptr = Tri::No;
    CHECK(decide_host_rung(p) == HostRung::Shadow);
    CHECK(std::string(host_rung_basis(p)) == "baseline");
    // B executes: the shadow override changes nothing.
    HostRungProbe q;
    q.force_shadow = true;
    CHECK(decide_host_rung(q) == HostRung::Shadow);
    CHECK(std::string(host_rung_basis(q)) == "baseline");
}

TEST_CASE("topology: WDB_TEST_MEM items are whole tokens") {
    CHECK(test_mem_has("shadow", "shadow"));
    CHECK(test_mem_has("verify, shadow", "shadow"));
    CHECK(test_mem_has("SHADOW,verify", "shadow"));
    CHECK_FALSE(test_mem_has("shadow_cached", "shadow"));
    CHECK_FALSE(test_mem_has("shadow_cached,verify", "shadow"));
    CHECK_FALSE(test_mem_has("", "shadow"));
    CHECK(test_mem_has("shadow_cached,shadow", "shadow"));
}

TEST_CASE("topology: host rung is per allocation") {
    // RADV ignores opaqueCaptureAddress on import: a DEVICE_ADDRESS allocation can only be shadowed.
    for (HostRung d : {HostRung::Dmabuf, HostRung::Hostptr, HostRung::Shadow}) {
        CHECK(host_rung_for_alloc(d, true) == HostRung::Shadow);
        CHECK(host_rung_for_alloc(d, false) == d);
    }
    // direct_a (record_only B) imports nothing, so DEVICE_ADDRESS does not matter.
    CHECK(host_rung_for_alloc(HostRung::DirectA, true) == HostRung::DirectA);
    CHECK(host_rung_for_alloc(HostRung::DirectA, false) == HostRung::DirectA);
}

TEST_CASE("topology: names") {
    CHECK(std::string(to_string(Topology::SameShared)) == "SameShared");
    CHECK(std::string(to_string(BExec::RecordOnly)) == "record_only");
    CHECK(std::string(to_string(HostRung::Dmabuf)) == "dmabuf");
    CHECK(std::string(to_string(HostRung::DirectA)) == "direct_a");
    CHECK(std::string(to_string(Tri::Unknown)) == "unknown");
}

TEST_CASE("topology: decide_report on lavapipe-like inputs") {
    DeviceIdentity id;
    id.vendor_id = 0x10005;
    id.has_driver = true;
    id.driver_id = static_cast<uint32_t>(VK_DRIVER_ID_MESA_LLVMPIPE);
    id.has_id = true;
    ProbeInput in;
    in.a_id = &id;
    in.b_id = &id;
    in.app_bda = true;
    TopologyReport r;
    r.replay.ran = true;
    r.replay.outcome = Tri::No;
    r.hostptr.outcome = Tri::Yes;  // lavapipe supports it, policy still says shadow
    decide_report(in, &r);
    CHECK(r.same_physical);
    CHECK(r.topology == Topology::SameShared);
    CHECK(r.caps.b_exec == BExec::RecordOnly);
    CHECK(r.caps.host_rung == HostRung::DirectA);  // record_only: B's memory contents do not matter
    CHECK(r.caps.bda_replay_b == Tri::No);
    CHECK(r.caps.vm_isolated == Tri::No);

    // WDB_TEST_MEM=shadow keeps the shadow path (lavapipe policy) under record_only.
    ProbeInput in_shadow = in;
    in_shadow.force_shadow = true;
    TopologyReport rs;
    rs.replay = r.replay;
    rs.hostptr = r.hostptr;
    decide_report(in_shadow, &rs);
    CHECK(rs.caps.b_exec == BExec::RecordOnly);
    CHECK(rs.caps.host_rung == HostRung::Shadow);

    // Forced full execution: the normal ladder.
    ProbeInput in_full = in;
    in_full.force = ExecForce::Full;
    TopologyReport rf;
    decide_report(in_full, &rf);
    CHECK(rf.caps.b_exec == BExec::Full);
    CHECK(rf.caps.host_rung == HostRung::Shadow);

    // Two different devices: TwoCard, isolated by construction.
    DeviceIdentity other = id;
    other.device_uuid.fill(9);
    in.b_id = &other;
    TopologyReport r2;
    decide_report(in, &r2);
    CHECK(r2.topology == Topology::TwoCard);
    CHECK(r2.caps.vm_isolated == Tri::Yes);
    CHECK(r2.caps.b_exec == BExec::Full);
}

TEST_CASE("topology: WDB_TEST_MEM=no_probe skips the host-memory probes; the rung follows the 'not yes' rule (2026-11-17)") {
    DeviceIdentity id;
    id.vendor_id = 0x1002;
    id.has_driver = true;
    id.driver_id = static_cast<uint32_t>(VK_DRIVER_ID_MESA_RADV);
    id.has_id = true;
    ProbeInput in;
    in.a_id = &id;
    in.b_id = &id;
    in.force = ExecForce::Full;
    CHECK(host_probe_skip(in) == nullptr);  // the default: both probes run
    in.no_probe = true;
    REQUIRE(host_probe_skip(in) != nullptr);
    CHECK(std::string(host_probe_skip(in)) == "skipped: WDB_TEST_MEM=no_probe");
    ProbeInput het = in;
    het.hetero = true;
    het.no_probe = false;
    CHECK(host_probe_skip(het) == nullptr);  // chaos exec stage 2: a hetero pair runs the host probes (H7)
    het.no_probe = true;
    CHECK(std::string(host_probe_skip(het)) == "skipped: WDB_TEST_MEM=no_probe");
    // 3.7 item 6: the dmabuf probe never runs on a cross-driver pair (B's CPU map of A's dma-buf raises SIGBUS), only on a same-driver one
    het.same_driver = false;
    REQUIRE(hetero_dmabuf_skip(het) != nullptr);
    CHECK(std::string(hetero_dmabuf_skip(het)) == "skipped: cross-driver dma-buf CPU map (SIGBUS)");
    het.same_driver = true;
    CHECK(hetero_dmabuf_skip(het) == nullptr);
    CHECK(hetero_dmabuf_skip(in) == nullptr);  // not hetero: never

    // What probe_topology leaves for skipped probes: ran=false, outcome unknown.
    auto skipped = [&](const ProbeInput& pin) {
        TopologyReport r;
        r.replay.ran = true;
        r.replay.outcome = Tri::No;
        r.hostptr.note = host_probe_skip(pin);
        r.dmabuf.note = host_probe_skip(pin);
        decide_report(pin, &r);
        return r;
    };
    // The tester's RADV card with the probes run: dmabuf. Skipped: shadow (baseline), as for any probe that did not say yes.
    TopologyReport ran;
    ran.replay.ran = true;
    ran.replay.outcome = Tri::No;
    ran.hostptr = ProbeResult{true, Tri::Yes, VK_SUCCESS, ""};
    ran.dmabuf = ProbeResult{true, Tri::Yes, VK_SUCCESS, ""};
    ProbeInput probed = in;
    probed.no_probe = false;
    decide_report(probed, &ran);
    CHECK(ran.caps.host_rung == HostRung::Dmabuf);
    const TopologyReport full = skipped(in);
    CHECK_FALSE(full.hostptr.ran);
    CHECK(full.hostptr.outcome == Tri::Unknown);
    CHECK(full.dmabuf.outcome == Tri::Unknown);
    CHECK(full.caps.b_exec == BExec::Full);
    CHECK(full.caps.host_rung == HostRung::Shadow);
    CHECK(std::string(full.rung_basis) == "baseline");
    // record_only: direct_a as without the token; with `shadow` as well: shadow.
    ProbeInput ro = in;
    ro.force = ExecForce::RecordOnly;
    CHECK(skipped(ro).caps.host_rung == HostRung::DirectA);
    ro.force_shadow = true;
    CHECK(skipped(ro).caps.host_rung == HostRung::Shadow);
    // The topology itself does not depend on these probes.
    CHECK(full.topology == ran.topology);
}

// ---- AFR transport capability (docs/stage2b/P2-transport.md 4.2, with the critique's correction 2) -------------------
namespace {
XferInput xfer_ok() {  // every prerequisite of both shared rungs holds, nothing tested yet
    XferInput in;
    in.afr = in.fns = in.foreign = in.ext_dmabuf = in.ext_host = in.dmabuf_props = in.host_props = true;
    in.host_align = 4096;
    in.same_uuid = true;
    return in;
}
std::string basis(const XferInput& in) { return xfer_rung_basis(in); }
std::string prereq_why(const XferInput& in, XferRung r) {
    const char* w = nullptr;
    xfer_prereq(in, r, &w);
    return w ? w : "-";
}
}  // namespace

TEST_CASE("topology: transport blocking verdict and rule (ruling 50 a)") {
    const uint64_t ms = 1000 * 1000;
    // The pair: A's copy-in 55 ms behind a 55 ms B job (waits); the hostptr copy 0.16 ms (does not).
    CHECK(block_verdict(55 * ms, 55 * ms, 3 * ms) == Tri::Yes);
    CHECK(block_verdict(ms / 6, 56 * ms, 3 * ms) == Tri::No);
    CHECK(block_verdict(4 * ms, 8 * ms, 3 * ms) == Tri::Yes);  // half the job: counted as waiting
    CHECK(block_verdict(ms, 2 * ms, 3 * ms) == Tri::Unknown);  // a job too short to tell
    CHECK(block_combine(Tri::Yes, Tri::No) == Tri::Yes);
    CHECK(block_combine(Tri::No, Tri::Yes) == Tri::Yes);
    CHECK(block_combine(Tri::No, Tri::No) == Tri::No);
    CHECK(block_combine(Tri::No, Tri::Unknown) == Tri::Unknown);
    CHECK(block_combine(Tri::Unknown, Tri::Unknown) == Tri::Unknown);

    // Who is tested: two physical GPUs; not one device, not a software (CPU) device on either side.
    const uint32_t gpu = VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU, igpu = VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU, cpu = VK_PHYSICAL_DEVICE_TYPE_CPU;
    CHECK(xfer_block_test_applies(false, gpu, igpu));
    CHECK_FALSE(xfer_block_test_applies(true, gpu, gpu));
    CHECK_FALSE(xfer_block_test_applies(false, cpu, cpu));  // the twin software ICD
    CHECK_FALSE(xfer_block_test_applies(false, gpu, cpu));

    // Two physical devices, both rungs pass, dmabuf blocks: hostptr.
    XferInput in = xfer_ok();
    in.same_uuid = false;
    in.two_phys = true;
    in.dmabuf_test = in.hostptr_test = Tri::Yes;
    in.dmabuf_blocks = Tri::Yes;
    in.hostptr_blocks = Tri::No;
    CHECK(xfer_rung_blocked(in, XferRung::Dmabuf));
    CHECK_FALSE(xfer_rung_blocked(in, XferRung::Hostptr));
    CHECK(decide_xfer_rung(in) == XferRung::Hostptr);
    CHECK(basis(in) == "hostptr_selftest");
    CHECK(xfer_blocks(in, XferRung::Hostptr) == Tri::No);
    // Both block: memcpy (it shares nothing), basis selftest_blocks.
    in.hostptr_blocks = Tri::Yes;
    CHECK(decide_xfer_rung(in) == XferRung::Memcpy);
    CHECK(basis(in) == "selftest_blocks");
    CHECK(xfer_blocks(in, XferRung::Memcpy) == Tri::Unknown);
    // Not measured (inconclusive): the rung is still taken (the present queue rule treats it as unmeasured).
    in.dmabuf_blocks = Tri::Unknown;
    CHECK(decide_xfer_rung(in) == XferRung::Dmabuf);
    // dmabuf does not block: dmabuf (the faster rung).
    in.dmabuf_blocks = Tri::No;
    CHECK(decide_xfer_rung(in) == XferRung::Dmabuf);
    // An explicit WDB_AFR_TRANSPORT forces a blocking rung.
    in.dmabuf_blocks = Tri::Yes;
    in.cap = xfer::Cap::Dmabuf;
    CHECK_FALSE(xfer_rung_blocked(in, XferRung::Dmabuf));
    CHECK(decide_xfer_rung(in) == XferRung::Dmabuf);
    CHECK(basis(in) == "dmabuf_selftest");
    in.cap = xfer::Cap::Hostptr;
    CHECK(decide_xfer_rung(in) == XferRung::Hostptr);
    // One physical device: the verdicts are never consulted (unchanged).
    in = xfer_ok();
    in.dmabuf_test = in.hostptr_test = Tri::Yes;
    in.dmabuf_blocks = in.hostptr_blocks = Tri::Yes;
    CHECK_FALSE(xfer_rung_blocked(in, XferRung::Dmabuf));
    CHECK(decide_xfer_rung(in) == XferRung::Dmabuf);
    CHECK(basis(in) == "dmabuf_selftest");
}

TEST_CASE("topology: transport rung decision") {
    XferInput in = xfer_ok();
    in.afr = false;  // mirror mode, or AFR off
    CHECK(decide_xfer_rung(in) == XferRung::Memcpy);
    CHECK(basis(in) == "not_requested");
    CHECK(prereq_why(in, XferRung::Dmabuf) == "not_requested");

    in = xfer_ok();
    in.dmabuf_test = in.hostptr_test = Tri::Yes;
    CHECK(decide_xfer_rung(in) == XferRung::Dmabuf);
    CHECK(basis(in) == "dmabuf_selftest");

    in.cap = xfer::Cap::Memcpy;
    CHECK(decide_xfer_rung(in) == XferRung::Memcpy);
    CHECK(basis(in) == "cap_memcpy");
    CHECK(prereq_why(in, XferRung::Hostptr) == "cap");
    CHECK(xfer_prereq(in, XferRung::Memcpy, nullptr));

    // Cap hostptr with dmabuf passing: hostptr if hostptr passed, else memcpy selftest_failed.
    in = xfer_ok();
    in.cap = xfer::Cap::Hostptr;
    in.dmabuf_test = Tri::Yes;
    in.hostptr_test = Tri::Yes;
    CHECK(decide_xfer_rung(in) == XferRung::Hostptr);
    CHECK(basis(in) == "hostptr_selftest");
    CHECK(prereq_why(in, XferRung::Dmabuf) == "cap");
    in.hostptr_test = Tri::No;
    CHECK(decide_xfer_rung(in) == XferRung::Memcpy);
    CHECK(basis(in) == "selftest_failed");

    // No foreign: memcpy even when both tests would pass.
    in = xfer_ok();
    in.foreign = false;
    in.dmabuf_test = in.hostptr_test = Tri::Yes;
    CHECK(decide_xfer_rung(in) == XferRung::Memcpy);
    CHECK(basis(in) == "no_foreign");

    // lavapipe-shaped: dma-buf import only, hostptr works.
    in = xfer_ok();
    in.dmabuf_props = false;
    in.hostptr_test = Tri::Yes;
    CHECK(prereq_why(in, XferRung::Dmabuf) == "dmabuf_not_exportable");
    CHECK(decide_xfer_rung(in) == XferRung::Hostptr);
    CHECK(basis(in) == "hostptr_selftest");
    // ... and with WDB_AFR_TRANSPORT=dmabuf the cap is a ceiling: the ladder goes on to hostptr.
    in.cap = xfer::Cap::Dmabuf;
    CHECK(decide_xfer_rung(in) == XferRung::Hostptr);

    // Opaque test handle between different devices: the dmabuf prerequisite fails.
    in = xfer_ok();
    in.opaque_requested = true;
    in.same_uuid = false;
    in.dmabuf_test = Tri::Yes;  // (never run in practice)
    in.hostptr_test = Tri::Yes;
    CHECK(prereq_why(in, XferRung::Dmabuf) == "opaque_needs_same_device");
    CHECK(decide_xfer_rung(in) == XferRung::Hostptr);
    in.same_uuid = true;
    CHECK(decide_xfer_rung(in) == XferRung::Dmabuf);

    // API 1.0 application: no internal extensions.
    in = xfer_ok();
    in.fns = false;
    CHECK(decide_xfer_rung(in) == XferRung::Memcpy);
    CHECK(basis(in) == "no_extensions");
    in = xfer_ok();
    in.ext_dmabuf = false;
    in.ext_host = false;
    CHECK(basis(in) == "no_extensions");

    // Both tests No.
    in = xfer_ok();
    in.dmabuf_test = in.hostptr_test = Tri::No;
    CHECK(decide_xfer_rung(in) == XferRung::Memcpy);
    CHECK(basis(in) == "selftest_failed");
    // dmabuf failed, hostptr passed (critique 2: every rung is tested).
    in.hostptr_test = Tri::Yes;
    CHECK(decide_xfer_rung(in) == XferRung::Hostptr);
    // Prerequisites held but no test ran (no queue).
    in = xfer_ok();
    CHECK(decide_xfer_rung(in) == XferRung::Memcpy);
    CHECK(basis(in) == "selftest_not_run");

    // The hostptr prerequisites, in order.
    in = xfer_ok();
    in.host_props = false;
    CHECK(prereq_why(in, XferRung::Hostptr) == "hostptr_not_importable");
    in.host_props = true;
    in.host_align = 0;
    CHECK(prereq_why(in, XferRung::Hostptr) == "hostptr_align");
    in.dmabuf_props = false;
    CHECK(basis(in) == "dmabuf_not_exportable");  // nothing tested: the highest rung's reason
}

TEST_CASE("topology: ruling 32 - no replay probe on NVIDIA proprietary, one physical device") {
    // The rule: same physical device + NVIDIA proprietary => not probed, shared by driver rule.
    CHECK(plan_replay_probe(true, true, ReplayProbeKnob::Auto) == ReplayProbePlan::DriverRuleShared);
    // Every other pair is probed as before (RADV, lavapipe, two cards).
    CHECK(plan_replay_probe(true, false, ReplayProbeKnob::Auto) == ReplayProbePlan::Run);
    CHECK(plan_replay_probe(false, true, ReplayProbeKnob::Auto) == ReplayProbePlan::Run);
    CHECK(plan_replay_probe(false, false, ReplayProbeKnob::Auto) == ReplayProbePlan::Run);
    // WDB_TEST_REPLAY_PROBE overrides the rule both ways.
    CHECK(plan_replay_probe(true, true, ReplayProbeKnob::Force) == ReplayProbePlan::Run);
    CHECK(plan_replay_probe(true, false, ReplayProbeKnob::Skip) == ReplayProbePlan::Skip);
    CHECK(plan_replay_probe(true, true, ReplayProbeKnob::Skip) == ReplayProbePlan::Skip);
    CHECK(parse_replay_probe("") == ReplayProbeKnob::Auto);
    CHECK(parse_replay_probe("auto") == ReplayProbeKnob::Auto);
    CHECK(parse_replay_probe("force") == ReplayProbeKnob::Force);
    CHECK(parse_replay_probe("skip") == ReplayProbeKnob::Skip);
    CHECK_FALSE(parse_replay_probe("yes").has_value());
}

TEST_CASE("topology: ruling 32 - replay_refused (alloc_paired fallback)") {
    CHECK(replay_refused(VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS, false));
    CHECK(replay_refused(VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS, true));
    CHECK(replay_refused(VK_ERROR_OUT_OF_DEVICE_MEMORY, true));   // NVIDIA: the range is taken
    CHECK_FALSE(replay_refused(VK_ERROR_OUT_OF_DEVICE_MEMORY, false));  // elsewhere a real OOM stays an OOM
    CHECK_FALSE(replay_refused(VK_SUCCESS, true));
    CHECK_FALSE(replay_refused(VK_ERROR_OUT_OF_HOST_MEMORY, true));
}

TEST_CASE("topology: ruling 32 - a driver-rule verdict is shared, basis driver_rule") {
    DeviceIdentity a{}, b{};
    a.has_id = b.has_id = true;
    a.has_driver = b.has_driver = true;
    a.driver_id = b.driver_id = static_cast<uint32_t>(VK_DRIVER_ID_NVIDIA_PROPRIETARY);
    ProbeInput in;
    in.a_id = &a;
    in.b_id = &b;
    in.app_bda = true;
    TopologyReport r;
    r.replay.outcome = Tri::No;
    r.replay.by_rule = true;
    decide_report(in, &r);
    REQUIRE(r.same_physical);
    CHECK(r.basis == "driver_rule");
    CHECK(r.topology == Topology::SameShared);
    CHECK(r.caps.b_exec == BExec::RecordOnly);
    CHECK(r.nvidia);
    CHECK(r.nvidia_b);
}

TEST_CASE("topology: B's answers are read with B's driver (NVIDIA A, RADV B)") {
    DeviceIdentity a{}, b{};
    a.has_id = b.has_id = true;
    a.has_driver = b.has_driver = true;
    a.driver_id = static_cast<uint32_t>(VK_DRIVER_ID_NVIDIA_PROPRIETARY);
    b.driver_id = static_cast<uint32_t>(VK_DRIVER_ID_MESA_RADV);
    b.device_uuid[0] = 1;  // two physical devices
    ProbeInput in;
    in.a_id = &a;
    in.b_id = &b;
    TopologyReport r;
    decide_report(in, &r);
    CHECK(r.nvidia);
    CHECK_FALSE(r.nvidia_b);
    CHECK_FALSE(replay_refused(VK_ERROR_OUT_OF_DEVICE_MEMORY, r.nvidia_b));  // RADV's OOM is a real OOM
}

// ---- ruling 32 completed: capture/replay never reaches B in one shared address space (capture_replay.h) ----------------

TEST_CASE("capture_replay: every *CaptureReplay feature of the generated table is known") {
    std::vector<std::string> names;
    for (size_t i = 0; i < wdb::gen::kFeatureStructCount; ++i)
        for (uint32_t m = 0; m < wdb::gen::kFeatureStructs[i].member_count; ++m)
            if (is_capture_replay_feature(wdb::gen::kFeatureStructs[i].members[m].name)) names.emplace_back(wdb::gen::kFeatureStructs[i].members[m].name);
    auto has = [&](const char* n) { return std::find(names.begin(), names.end(), n) != names.end(); };
    CHECK(has("bufferDeviceAddressCaptureReplay"));
    CHECK(has("accelerationStructureCaptureReplay"));
    CHECK(has("descriptorBufferCaptureReplay"));
    CHECK(has("rayTracingPipelineShaderGroupHandleCaptureReplay"));
    CHECK(has("rayTracingPipelineShaderGroupHandleCaptureReplayMixed"));
    CHECK(has("micromapCaptureReplay"));
    CHECK_FALSE(is_capture_replay_feature("bufferDeviceAddress"));
    CHECK_FALSE(is_capture_replay_feature(nullptr));
}

TEST_CASE("capture_replay: B's copy of the application's feature structs loses capture/replay only") {
    VkPhysicalDeviceVulkan12Features v12{};
    v12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
    v12.bufferDeviceAddress = VK_TRUE;
    v12.bufferDeviceAddressCaptureReplay = VK_TRUE;
    v12.timelineSemaphore = VK_TRUE;
    CHECK(clear_capture_replay_features(reinterpret_cast<VkBaseOutStructure*>(&v12)) == 1);
    CHECK(v12.bufferDeviceAddress == VK_TRUE);
    CHECK(v12.timelineSemaphore == VK_TRUE);
    CHECK(v12.bufferDeviceAddressCaptureReplay == VK_FALSE);

    VkPhysicalDeviceBufferDeviceAddressFeatures bda{};
    bda.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES;
    bda.bufferDeviceAddress = VK_TRUE;
    bda.bufferDeviceAddressCaptureReplay = VK_TRUE;
    CHECK(clear_capture_replay_features(reinterpret_cast<VkBaseOutStructure*>(&bda)) == 1);
    CHECK(bda.bufferDeviceAddress == VK_TRUE);
    CHECK(bda.bufferDeviceAddressCaptureReplay == VK_FALSE);

    VkPhysicalDeviceRayTracingPipelineFeaturesKHR rt{};
    rt.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR;
    rt.rayTracingPipeline = VK_TRUE;
    rt.rayTracingPipelineShaderGroupHandleCaptureReplay = VK_TRUE;
    rt.rayTracingPipelineShaderGroupHandleCaptureReplayMixed = VK_TRUE;
    CHECK(clear_capture_replay_features(reinterpret_cast<VkBaseOutStructure*>(&rt)) == 2);
    CHECK(rt.rayTracingPipeline == VK_TRUE);
    CHECK(rt.rayTracingPipelineShaderGroupHandleCaptureReplay == VK_FALSE);
    CHECK(rt.rayTracingPipelineShaderGroupHandleCaptureReplayMixed == VK_FALSE);

    VkPhysicalDeviceAccelerationStructureFeaturesKHR as{};
    as.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR;
    as.accelerationStructureCaptureReplay = VK_TRUE;
    CHECK(clear_capture_replay_features(reinterpret_cast<VkBaseOutStructure*>(&as)) == 1);
    CHECK(as.accelerationStructureCaptureReplay == VK_FALSE);

    // Not a feature struct: untouched.
    VkMemoryAllocateFlagsInfo fl{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, nullptr, VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_CAPTURE_REPLAY_BIT, 0};
    CHECK(clear_capture_replay_features(reinterpret_cast<VkBaseOutStructure*>(&fl)) == 0);
    CHECK(fl.flags == VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_CAPTURE_REPLAY_BIT);
    CHECK(clear_capture_replay_features(nullptr) == 0);
}

TEST_CASE("capture_replay: the device plan (32 a, d)") {
    // NVIDIA proprietary, one physical device: shared by driver rule; skip keeps the rule's consequences.
    for (ReplayProbeKnob k : {ReplayProbeKnob::Auto, ReplayProbeKnob::Skip}) {
        const CaptureReplayPlan p = plan_capture_replay(true, true, k);
        CHECK_FALSE(p.layer_replay);
        CHECK(p.b_capture_off);
    }
    // force runs the probe (an experiment); the application's addresses still never reach B.
    CHECK(plan_capture_replay(true, true, ReplayProbeKnob::Force).layer_replay);
    CHECK(plan_capture_replay(true, true, ReplayProbeKnob::Force).b_capture_off);
    // Every other pair: decided per object by the probe's verdict.
    for (ReplayProbeKnob k : {ReplayProbeKnob::Auto, ReplayProbeKnob::Skip, ReplayProbeKnob::Force}) {
        CHECK(plan_capture_replay(true, false, k).layer_replay);
        CHECK_FALSE(plan_capture_replay(true, false, k).b_capture_off);
        CHECK_FALSE(plan_capture_replay(false, true, k).b_capture_off);
    }
}

TEST_CASE("capture_replay: per object (32 b, c)") {
    CHECK(strip_app_capture_for_b(true, Tri::Yes));
    CHECK(strip_app_capture_for_b(false, Tri::No));
    CHECK(strip_app_capture_for_b(false, Tri::Unknown));
    CHECK_FALSE(strip_app_capture_for_b(false, Tri::Yes));
    CHECK(b_capture_action(false, true, false) == BCaptureAction::Forward);
    CHECK(b_capture_action(true, false, false) == BCaptureAction::Forward);
    CHECK(b_capture_action(true, true, true) == BCaptureAction::Strip);
    CHECK(b_capture_action(true, true, false) == BCaptureAction::SkipB);  // never forwards the address
}

TEST_CASE("capture_replay: a refused replay is told apart from out-of-memory (32 e)") {
    CHECK(judge_replay(VK_SUCCESS, VK_ERROR_OUT_OF_DEVICE_MEMORY, true) == ReplayVerdict::Paired);
    CHECK(judge_replay(VK_ERROR_OUT_OF_DEVICE_MEMORY, VK_SUCCESS, true) == ReplayVerdict::AddressRefused);
    CHECK(judge_replay(VK_ERROR_OUT_OF_DEVICE_MEMORY, VK_ERROR_OUT_OF_DEVICE_MEMORY, true) == ReplayVerdict::OutOfMemory);
    CHECK(judge_replay(VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS, VK_SUCCESS, false) == ReplayVerdict::AddressRefused);
    CHECK(judge_replay(VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS, VK_ERROR_OUT_OF_DEVICE_MEMORY, false) == ReplayVerdict::OutOfMemory);
    CHECK(judge_replay(VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS, VK_ERROR_UNKNOWN, false) == ReplayVerdict::AddressRefused);
    CHECK(judge_replay(VK_ERROR_OUT_OF_DEVICE_MEMORY, VK_ERROR_UNKNOWN, true) == ReplayVerdict::Failed);
    CHECK(judge_replay(VK_ERROR_OUT_OF_DEVICE_MEMORY, VK_SUCCESS, false) == ReplayVerdict::Failed);  // not NVIDIA: an OOM is an OOM
}

// The tester's pair, 2026-11-18 (RX 9070 XT + the integrated GPU, one RADV driver): B's CPU read of its import of A's dma-buf raised
// SIGBUS at offset 0 inside vkCreateDevice. Two physical devices read B's mapping only in a forked child; one device in process.
TEST_CASE("topology: dmabuf_read_mode") {
    DeviceIdentity a;
    a.has_pci = true;
    a.bdf = wdb::Bdf{0, 3, 0, 0};
    DeviceIdentity b = a;
    b.bdf = wdb::Bdf{0, 0x74, 0, 0};
    ProbeInput in;
    CHECK(dmabuf_read_mode(in) == DmabufRead::GpuCopyOnB);  // no identities: assume two devices
    in.a_id = &a;
    CHECK(dmabuf_read_mode(in) == DmabufRead::GpuCopyOnB);
    in.b_id = &b;
    CHECK(dmabuf_read_mode(in) == DmabufRead::GpuCopyOnB);  // TwoCard (and every chaos pair): never in process
    in.hetero = true;
    in.same_driver = true;
    CHECK(dmabuf_read_mode(in) == DmabufRead::GpuCopyOnB);
    in.hetero = false;
    in.b_id = &a;
    CHECK(dmabuf_read_mode(in) == DmabufRead::InProcess);  // SameShared / SameIso: A's own buffer
}

// Ruling 48 (a): the types the two-device dmabuf probe exports, on RADV's real tables (tester-pc, Mesa 26.2.4).
TEST_CASE("topology: dmabuf_probe_types on RADV") {
    auto table = [](std::initializer_list<VkMemoryPropertyFlags> f) {
        VkPhysicalDeviceMemoryProperties m{};
        for (VkMemoryPropertyFlags x : f) m.memoryTypes[m.memoryTypeCount++].propertyFlags = x;
        return m;
    };
    const VkPhysicalDeviceMemoryProperties rx9070 = table({0x1, 0x1, 0x6, 0x7, 0x7, 0xe, 0xe});
    CHECK(dmabuf_probe_types(rx9070) == 0xcu);  // GTT HV|HC and ReBAR DL|HV|HC; the cached readback types are never shared
    const VkPhysicalDeviceMemoryProperties igpu = table({0x1, 0x1, 0x6, 0x7, 0x7, 0xe, 0xe, 0xc1, 0xc6, 0xc7, 0xce});
    CHECK(dmabuf_probe_types(igpu) == 0xcu);  // the AMD device-coherent types are refused classes: never exported
    CHECK(dmabuf_probe_types(table({0x1})) == 0u);
    CHECK(dmabuf_probe_types(table({0x1, 0xe})) == 0u);  // only cached host memory: nothing the rung would share
}

namespace {
std::vector<uint8_t> probe_pattern(size_t n) {
    std::vector<uint8_t> v(n);
    for (size_t i = 0; i < n; ++i) v[i] = static_cast<uint8_t>(i * 7 + 1);
    return v;
}
}  // namespace

TEST_CASE("topology: child_read_pattern survives a SIGBUS in the child") {
    const size_t n = 65536;
    std::vector<uint8_t> good = probe_pattern(n);
    ChildRead ok = child_read_pattern(good.data(), n, 5000);
    CHECK(ok.kind == ChildRead::Kind::Ok);
    CHECK(describe(ok) == "ok");

    good[n - 1] ^= 0xFF;
    ChildRead bad = child_read_pattern(good.data(), n, 5000);
    CHECK(bad.kind == ChildRead::Kind::Mismatch);

    // A shared mapping beyond the end of its file faults with SIGBUS on the first read, as B's import does on two amdgpu devices.
    FILE* f = tmpfile();
    REQUIRE(f != nullptr);
    void* m = mmap(nullptr, n, PROT_READ, MAP_SHARED, fileno(f), 0);
    REQUIRE(m != MAP_FAILED);
    ChildRead bus = child_read_pattern(static_cast<const volatile uint8_t*>(m), n, 5000);
    CHECK(bus.kind == ChildRead::Kind::Signal);
    CHECK(bus.sig == SIGBUS);
    CHECK(describe(bus) == "SIGBUS");
    munmap(m, n);
    fclose(f);

    // The parent is alive and its own wait(-1) does not see the clone child (exit signal 0).
    CHECK(waitpid(-1, nullptr, WNOHANG) <= 0);
}

TEST_CASE("capture_replay: alloc_paired replays only a device-address allocation of a separated pair (replay_wanted)") {
    CHECK(replay_wanted(true, true, Tri::Yes, true, false));
    CHECK_FALSE(replay_wanted(false, true, Tri::Yes, true, false));    // the layer's capture/replay is not enabled on both
    CHECK_FALSE(replay_wanted(true, false, Tri::Yes, true, false));    // B out of use
    CHECK_FALSE(replay_wanted(true, true, Tri::No, true, false));      // one shared address space: A's range is taken there
    CHECK_FALSE(replay_wanted(true, true, Tri::Unknown, true, false));
    CHECK_FALSE(replay_wanted(true, true, Tri::Yes, false, false));    // no DEVICE_ADDRESS: nothing has an address to pair
    CHECK_FALSE(replay_wanted(true, true, Tri::Yes, true, true));      // the application replays itself (ruling 32)
}

TEST_CASE("capture_replay: each paired allocation is tallied once (tally_replay, MIRROR_STATS bda_replay_*)") {
    CHECK(tally_replay(false, 0x1000, VK_SUCCESS, false, ReplayVerdict::Paired) == ReplayTally::None);
    CHECK(tally_replay(true, 0, VK_SUCCESS, false, ReplayVerdict::Paired) == ReplayTally::None);  // A gave no address
    CHECK(tally_replay(true, 0x1000, VK_SUCCESS, false, ReplayVerdict::Paired) == ReplayTally::Paired);
    CHECK(tally_replay(true, 0x1000, VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS, true, ReplayVerdict::AddressRefused) == ReplayTally::Refused);
    CHECK(tally_replay(true, 0x1000, VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS, true, ReplayVerdict::OutOfMemory) == ReplayTally::OutOfMemory);
    CHECK(tally_replay(true, 0x1000, VK_ERROR_OUT_OF_DEVICE_MEMORY, true, ReplayVerdict::Failed) == ReplayTally::None);
    CHECK(tally_replay(true, 0x1000, VK_ERROR_DEVICE_LOST, false, ReplayVerdict::Paired) == ReplayTally::None);  // not a refusal
}
