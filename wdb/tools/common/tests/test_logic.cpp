#include "doctest/doctest.h"

#include <set>

#include "logic.h"

using namespace wdbt;

TEST_CASE("rng: same seed reproduces, different seed differs") {
    Rng a(42), b(42), c(43);
    bool differs = false;
    for (int i = 0; i < 100; ++i) {
        const uint64_t x = a.next();
        CHECK(x == b.next());
        if (x != c.next()) differs = true;
    }
    CHECK(differs);
}

TEST_CASE("rng: range is inclusive") {
    Rng r(5);
    bool lo = false, hi = false;
    for (int i = 0; i < 1000; ++i) {
        const uint64_t v = r.range(3, 5);
        CHECK((v >= 3 && v <= 5));
        lo |= v == 3;
        hi |= v == 5;
    }
    CHECK(lo);
    CHECK(hi);
    CHECK(r.range(7, 7) == 7);
}

TEST_CASE("rng: below, unit and log_uniform stay in range") {
    Rng r(7);
    for (int i = 0; i < 10000; ++i) {
        CHECK(r.below(17) < 17);
        const double u = r.unit();
        CHECK((u >= 0.0 && u < 1.0));
        const double l = r.log_uniform(4096.0, 268435456.0);
        CHECK((l >= 4096.0 && l <= 268435456.0 * 1.0000001));
    }
    CHECK(r.below(0) == 0);
}

TEST_CASE("pat_word: deterministic and id/offset sensitive") {
    CHECK(pat_word(1, 2) == pat_word(1, 2));
    CHECK(pat_word(1, 2) != pat_word(2, 1));
    std::set<uint32_t> seen;
    for (uint64_t i = 0; i < 1000; ++i) seen.insert(pat_word(5, i));
    CHECK(seen.size() > 990);
}

TEST_CASE("stats: percentiles") {
    Stats s;
    CHECK(s.percentile(50) == 0.0);
    for (int i = 1; i <= 100; ++i) s.add(i);
    CHECK(s.min() == 1.0);
    CHECK(s.max() == 100.0);
    CHECK(s.mean() == doctest::Approx(50.5));
    CHECK(s.percentile(0) == 1.0);
    CHECK(s.percentile(100) == 100.0);
    CHECK(s.percentile(50) == doctest::Approx(50.5));
    CHECK(s.percentile(99) == doctest::Approx(99.01));
    s.add(1000);  // adding after a query re-sorts
    CHECK(s.max() == 1000.0);
    CHECK(s.percentile(100) == 1000.0);
}

TEST_CASE("plan: reproducible for a seed") {
    PlanParams p;
    p.seed = 99;
    auto a = make_plan(p), b = make_plan(p);
    REQUIRE(a.size() == b.size());
    for (size_t i = 0; i < a.size(); ++i) {
        CHECK(a[i].kind == b[i].kind);
        CHECK(a[i].id == b[i].id);
        CHECK(a[i].size == b[i].size);
    }
    p.seed = 100;
    auto c = make_plan(p);
    bool differs = c.size() != a.size();
    for (size_t i = 0; !differs && i < a.size(); ++i) differs = a[i].size != c[i].size;
    CHECK(differs);
}

TEST_CASE("plan: sizes, budget and liveness invariants") {
    PlanParams p;
    p.count = 5000;
    p.seed = 3;
    const auto ops = make_plan(p);
    std::set<uint32_t> live;
    uint64_t bytes = 0;
    uint32_t allocs = 0, frees = 0;
    uint64_t min_seen = UINT64_MAX, max_seen = 0;
    for (const PlanOp& o : ops) {
        if (o.kind == PlanOp::Alloc) {
            CHECK(live.insert(o.id).second);
            CHECK(o.size >= p.min_size);
            CHECK(o.size <= p.max_size);
            CHECK(o.size % p.granule == 0);
            bytes += o.size;
            ++allocs;
            min_seen = std::min(min_seen, o.size);
            max_seen = std::max(max_seen, o.size);
        } else {
            CHECK(live.erase(o.id) == 1);
            bytes -= o.size;
            ++frees;
        }
        REQUIRE(bytes <= p.budget);
    }
    CHECK(allocs == 5000);
    CHECK(frees > 1000);
    CHECK(min_seen < 16 * KiB);   // log-uniform reaches both ends
    CHECK(max_seen > 128 * MiB);
    const PlanStats s = summarise_plan(ops);
    CHECK(s.allocs == allocs);
    CHECK(s.frees == frees);
    CHECK(s.final_live == live.size());
    CHECK(s.peak_live_bytes <= p.budget);
}

TEST_CASE("plan: tiny budget still terminates and respects it") {
    PlanParams p;
    p.count = 200;
    p.budget = 8 * MiB;
    const auto ops = make_plan(p);
    const PlanStats s = summarise_plan(ops);
    CHECK(s.allocs == 200);
    CHECK(s.peak_live_bytes <= 8 * MiB);
}

TEST_CASE("parse_u64") {
    CHECK(*parse_u64("123") == 123);
    CHECK(*parse_u64("4K") == 4096);
    CHECK(*parse_u64("256MiB") == 256 * MiB);
    CHECK(*parse_u64("6g") == 6 * GiB);
    CHECK(*parse_u64("0x10") == 16);
    CHECK(!parse_u64(""));
    CHECK(!parse_u64("abc"));
    CHECK(!parse_u64("12Q"));
    CHECK(!parse_u64("99999999999999999999"));
    CHECK(!parse_u64("17179869184G"));
}

TEST_CASE("bda verdict") {
    BdaCounts c;
    CHECK(!bda_pass(c));  // no attempts
    c.attempts = 10;
    c.verify_ok = 5;
    CHECK(bda_pass(c));
    BdaCounts d = c;
    d.invalid_opaque = 1;
    CHECK(!bda_pass(d));
    d = c; d.mismatches = 1; CHECK(!bda_pass(d));
    d = c; d.other_errors = 1; CHECK(!bda_pass(d));
    d = c; d.verify_bad = 1; CHECK(!bda_pass(d));
    d = c; d.inverse_bad = 1; CHECK(!bda_pass(d));
    d = c; d.supported = false; CHECK(!bda_pass(d));
    d = c; d.verify_ok = 0; CHECK(!bda_pass(d));
}

TEST_CASE("hostshare verdict") {
    CHECK(std::string(hostshare_verdict(false, 0, 0)) == "skip");
    CHECK(std::string(hostshare_verdict(true, 5, 5)) == "pass");
    CHECK(std::string(hostshare_verdict(true, 5, 4)) == "fail");
    CHECK(std::string(hostshare_verdict(true, 0, 0)) == "fail");
}

TEST_CASE("placement classification") {
    const uint64_t s = 29491200;
    CHECK(classify_placement(s, static_cast<int64_t>(s), 0) == Placement::Vram);
    CHECK(classify_placement(s, 0, static_cast<int64_t>(s)) == Placement::Gtt);
    CHECK(classify_placement(s, static_cast<int64_t>(s), static_cast<int64_t>(s)) == Placement::Unknown);
    CHECK(classify_placement(s, 0, 0) == Placement::Unknown);
    CHECK(classify_placement(s, -5, static_cast<int64_t>(s)) == Placement::Gtt);
}

TEST_CASE("p2p verdict") {
    ModeResult vram{true, Placement::Vram, 20.0}, gtt{true, Placement::Gtt, 10.0}, unk{true, Placement::Unknown, 1.0};
    ModeResult bad;
    CHECK(std::string(p2p_verdict(vram, bad, gtt)) == "p2p");
    CHECK(std::string(p2p_verdict(bad, vram, bad)) == "p2p");
    CHECK(std::string(p2p_verdict(gtt, gtt, gtt)) == "sysmem_bounce");   // silently migrated
    CHECK(std::string(p2p_verdict(unk, bad, gtt)) == "unknown_placement");  // cannot prove VRAM: not a bounce
    CHECK(std::string(p2p_verdict(gtt, unk, gtt)) == "unknown_placement");
    CHECK(std::string(p2p_verdict(unk, vram, gtt)) == "p2p");
    CHECK(std::string(p2p_verdict(bad, bad, unk)) == "sysmem_bounce");   // c's placement is irrelevant
    CHECK(std::string(p2p_verdict(bad, bad, gtt)) == "sysmem_bounce");
    CHECK(std::string(p2p_verdict(bad, bad, bad)) == "fail");
    CHECK(p2p_overall({"p2p", "sysmem_bounce"}) == "sysmem_bounce");
    CHECK(p2p_overall({"p2p", "p2p"}) == "p2p");
    CHECK(p2p_overall({"p2p", "fail"}) == "fail");
    CHECK(p2p_overall({"p2p", "unknown_placement"}) == "unknown_placement");
    CHECK(p2p_overall({"unknown_placement", "sysmem_bounce"}) == "sysmem_bounce");
    CHECK(p2p_overall({}) == "fail");
}

TEST_CASE("fps_from_gbps") {
    CHECK(fps_from_gbps(29.4912, 29491200) == doctest::Approx(1000.0));
    CHECK(fps_from_gbps(1.0, 0) == 0.0);
}

TEST_CASE("meminfo MemAvailable parsing") {
    CHECK(parse_meminfo_available("MemTotal: 65536000 kB\nMemFree: 1 kB\nMemAvailable:   32768000 kB\nBuffers: 5 kB\n") ==
          32768000ULL * 1024);
    CHECK(parse_meminfo_available("MemTotal: 1 kB\n") == 0);
    CHECK(parse_meminfo_available("MemAvailable: junk\n") == 0);
    CHECK(parse_meminfo_available("") == 0);
}

TEST_CASE("safe_heap_bytes: budget minus usage, host cap, sharers") {
    HeapBudgetIn vram;
    vram.have_budget = true;
    vram.heap_size = 16 * GiB;
    vram.budget = 15 * GiB;
    vram.usage = 5 * GiB;
    CHECK(safe_heap_bytes(vram).bytes == (10 * GiB) / 5 * 3);  // 60% of the headroom, game's usage excluded
    vram.sharers = 2;
    CHECK(safe_heap_bytes(vram).bytes == (10 * GiB) / 5 * 3 / 2);
    vram.usage = 20 * GiB;  // over budget: nothing is safe
    CHECK(safe_heap_bytes(vram).bytes == 0);

    HeapBudgetIn gtt;
    gtt.have_budget = true;
    gtt.host_backed = true;
    gtt.heap_size = 64 * GiB;
    gtt.budget = 32 * GiB;
    gtt.usage = 0;
    gtt.mem_available = 16 * GiB;
    CHECK(safe_heap_bytes(gtt).bytes == 2 * GiB);  // 25% of MemAvailable = 4 GiB, split between A and B
    gtt.mem_available = 0;
    CHECK(safe_heap_bytes(gtt).bytes == 512 * MiB);  // unknown RAM: conservative
    gtt.have_budget = false;  // no memory_budget: 25% of heap, 60%
    gtt.mem_available = 1000 * GiB;
    CHECK(safe_heap_bytes(gtt).bytes == (16 * GiB) / 5 * 3);
}

TEST_CASE("pcie ceiling") {
    CHECK(pcie_ceiling_gbps("16.0 GT/s PCIe", 16) == doctest::Approx(31.5).epsilon(0.01));
    CHECK(pcie_ceiling_gbps("8.0 GT/s PCIe", 8) == doctest::Approx(7.88).epsilon(0.01));
    CHECK(pcie_ceiling_gbps("5.0 GT/s PCIe", 1) == doctest::Approx(0.5));
    CHECK(pcie_ceiling_gbps("", 16) == 0);
    CHECK(pcie_ceiling_gbps("16.0 GT/s PCIe", 0) == 0);
}

TEST_CASE("crosscheck_placement downgrades implausible claims") {
    std::string why;
    // Gen4 x16 link (31.5 GB/s): a 400 GB/s "P2P" copy never crossed it.
    CHECK(crosscheck_placement(Placement::Vram, 400, 31.5, false, &why) == Placement::Unknown);
    CHECK(why.find("exceeds") != std::string::npos);
    why.clear();
    CHECK(crosscheck_placement(Placement::Gtt, 400, 31.5, false, &why) == Placement::Unknown);
    // Plausible numbers keep the claim.
    why.clear();
    CHECK(crosscheck_placement(Placement::Vram, 25, 31.5, false, &why) == Placement::Vram);
    CHECK(crosscheck_placement(Placement::Gtt, 12, 31.5, false, &why) == Placement::Gtt);
    CHECK(why.empty());
    // A VRAM claim that crawls like a bounce.
    CHECK(crosscheck_placement(Placement::Vram, 0.1, 31.5, false, &why) == Placement::Unknown);
    CHECK(why.find("does not match") != std::string::npos);
    // Unknown link: absolute PCIe 5 x16 bound only.
    CHECK(crosscheck_placement(Placement::Vram, 70, 0, false, &why) == Placement::Vram);
    CHECK(crosscheck_placement(Placement::Vram, 200, 0, false, &why) == Placement::Unknown);
    CHECK(crosscheck_placement(Placement::Vram, 0.1, 0, false, &why) == Placement::Vram);
    // Same device: no link to cross, never downgraded; unknown stays unknown.
    CHECK(crosscheck_placement(Placement::Vram, 400, 0, true, &why) == Placement::Vram);
    CHECK(crosscheck_placement(Placement::Unknown, 400, 31.5, false, &why) == Placement::Unknown);
}

TEST_CASE("bda_probe overall verdict needs devlocal; skipped extras do not fail it") {
    auto sc = [](const char* n, const char* st) { return ScenarioResult{n, st, ""}; };
    CHECK(overall_failure({sc("devlocal", "pass"), sc("rebar", "skip"), sc("hostvis", "skip")}).empty());
    CHECK(overall_failure({sc("devlocal", "pass"), sc("rebar", "pass"), sc("hostvis", "not_run")}).empty());
    CHECK(overall_failure({sc("devlocal", "skip"), sc("rebar", "pass"), sc("hostvis", "pass")}).find("devlocal") != std::string::npos);
    CHECK(overall_failure({sc("devlocal", "not_run"), sc("rebar", "pass")}).find("required") != std::string::npos);
    CHECK(overall_failure({sc("devlocal", "fail"), sc("rebar", "pass")}).find("devlocal failed") != std::string::npos);
    CHECK(overall_failure({sc("devlocal", "pass"), sc("hostvis", "fail")}).find("hostvis failed") != std::string::npos);
    CHECK(overall_failure({}).find("required") != std::string::npos);
}

TEST_CASE("p2p_bench frames: 2560x1440 primary, 5120x1440 reference, sizes in MB") {
    auto f = p2p_frames("both", 2560, 1440);
    REQUIRE(f.size() == 4);
    CHECK(f[0].tag == "rgba8");
    CHECK(f[0].bytes == 14745600);
    CHECK_FALSE(f[0].reference);
    CHECK(f[1].tag == "rgba16f");
    CHECK(f[1].bytes == 29491200);
    CHECK(f[2].tag == "ref_rgba8");
    CHECK(f[2].reference);
    CHECK(f[2].w == 5120);
    CHECK(f[2].h == 1440);
    CHECK(f[2].bytes == 29491200);
    CHECK(f[3].tag == "ref_rgba16f");
    CHECK(f[3].bytes == 58982400);
    CHECK(frame_mb(14745600) == "14.7 MB");
    CHECK(frame_mb(58982400) == "59.0 MB");
    // --width/--height override the primary only; the reference stays.
    f = p2p_frames("rgba8", 3840, 2160);
    REQUIRE(f.size() == 2);
    CHECK(f[0].bytes == 3840ull * 2160 * 4);
    CHECK(f[1].tag == "ref_rgba8");
    CHECK(f[1].bytes == 29491200);
    // A primary that is already 5120x1440 needs no reference copy.
    f = p2p_frames("both", 5120, 1440);
    CHECK(f.size() == 2);
    // Custom byte sizes: that size only, no reference.
    f = p2p_frames("64M", 2560, 1440);
    REQUIRE(f.size() == 1);
    CHECK(f[0].tag == "custom");
    CHECK(f[0].bytes == 64 * MiB);
    CHECK(p2p_frames("1000", 2560, 1440).empty());  // < 4096
    CHECK(p2p_frames("bogus", 2560, 1440).empty());
    CHECK(p2p_frames("both", 0, 1440).empty());
}

TEST_CASE("select_devices: default GPU A never takes a boot_vga iGPU ahead of the discrete card") {
    GpuAWhy why = GpuAWhy::None;
    // RX 9070 XT (index 0, discrete) plus an Intel iGPU driving the display (boot_vga): the index, i.e. the AMD card.
    std::vector<GpuACand> amd_igpu = {{1, 0x8086, true, false}, {0, 0x1002, false, true}};
    CHECK(default_gpu_a(amd_igpu, 0, 2, &why) == 0);
    CHECK(why == GpuAWhy::Index);
    // RTX 5080 plus a boot_vga Intel iGPU: the same, not the iGPU.
    std::vector<GpuACand> nv_igpu = {{1, 0x8086, true, false}, {0, 0x10de, false, true}};
    CHECK(default_gpu_a(nv_igpu, 0, 2, &why) == 0);
    CHECK(why == GpuAWhy::Index);
    // RTX 5080 driving the display, llvmpipe at index 0 (no PCI, so not a candidate): the boot_vga discrete card.
    std::vector<GpuACand> nv_only = {{1, 0x10de, true, true}};
    CHECK(default_gpu_a(nv_only, 0, 2, &why) == 1);
    CHECK(why == GpuAWhy::BootVgaDiscrete);
    // The AMD rule is unchanged: a boot_vga AMD GPU wins over a boot_vga discrete one of another vendor.
    std::vector<GpuACand> two = {{0, 0x10de, true, true}, {1, 0x1002, true, true}};
    CHECK(default_gpu_a(two, 0, 2, &why) == 1);
    CHECK(why == GpuAWhy::BootVgaAmd);
    // An AMD APU (integrated, boot_vga) is still A, as before.
    std::vector<GpuACand> apu = {{1, 0x1002, true, false}, {0, 0x10de, false, true}};
    CHECK(default_gpu_a(apu, 0, 2, &why) == 1);
    // No candidate and the index out of range.
    CHECK(default_gpu_a({}, 3, 2, &why) == -1);
    CHECK(why == GpuAWhy::None);
    CHECK(default_gpu_a({}, 1, 2, &why) == 1);
}
