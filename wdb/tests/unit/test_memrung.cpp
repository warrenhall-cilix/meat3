// Memory rung decisions, map offset maths, atom alignment, budget scaling and ReBAR hiding (src/layer/mirror/memory.h).
#include "doctest/doctest.h"

#include <string>

#include "layer/mirror/host_import_logic.h"
#include "layer/mirror/memory.h"

using namespace wdb::mirror;

namespace {
constexpr VkMemoryPropertyFlags DL = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, HV = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
                                HC = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, HCH = VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
}

TEST_CASE("memrung: decision table") {
    struct Row {
        VkMemoryPropertyFlags flags;
        bool da;
        HostRung ceiling;
        bool host_visible, readback;
        HostRung rung;
        bool shadowed, shared;
    };
    const Row rows[] = {
        // device-local only: no host rung at all
        {DL, false, HostRung::Dmabuf, false, false, HostRung::Shadow, false, false},
        // host visible, uncached: the ceiling decides, DEVICE_ADDRESS forces shadow
        {HV | HC, false, HostRung::Shadow, true, false, HostRung::Shadow, true, false},
        {HV | HC, false, HostRung::Dmabuf, true, false, HostRung::Dmabuf, false, true},
        {HV | HC, false, HostRung::Hostptr, true, false, HostRung::Hostptr, false, true},
        {HV | HC, true, HostRung::Dmabuf, true, false, HostRung::Shadow, true, false},
        {HV | HC, true, HostRung::Hostptr, true, false, HostRung::Shadow, true, false},
        // ReBAR (device-local and host visible) is shadowed like any other host-visible type
        {DL | HV | HC, false, HostRung::Shadow, true, false, HostRung::Shadow, true, false},
        {DL | HV | HC, true, HostRung::Dmabuf, true, false, HostRung::Shadow, true, false},
        // HOST_CACHED: readback, A's real mapping, whatever the ceiling or address
        {HV | HC | HCH, false, HostRung::Shadow, true, true, HostRung::Shadow, false, false},
        {HV | HC | HCH, false, HostRung::Dmabuf, true, true, HostRung::Shadow, false, false},
        {HV | HCH, true, HostRung::Dmabuf, true, true, HostRung::Shadow, false, false},
        // direct_a (record_only B): A's real memory, never shadowed or shared, with or without DEVICE_ADDRESS
        {HV | HC, false, HostRung::DirectA, true, false, HostRung::DirectA, false, false},
        {HV | HC, true, HostRung::DirectA, true, false, HostRung::DirectA, false, false},
        {DL | HV | HC, true, HostRung::DirectA, true, false, HostRung::DirectA, false, false},
        {HV | HC | HCH, false, HostRung::DirectA, true, true, HostRung::Shadow, false, false},
        // nothing at all
        {0, false, HostRung::Dmabuf, false, false, HostRung::Shadow, false, false},
    };
    int i = 0;
    for (const Row& r : rows) {
        CAPTURE(i++);
        const AllocDecision d = decide_alloc(r.flags, r.da, r.ceiling);
        CHECK(d.host_visible == r.host_visible);
        CHECK(d.readback == r.readback);
        CHECK(d.rung == r.rung);
        CHECK(d.shadowed() == r.shadowed);
        CHECK(d.shared() == r.shared);
        CHECK(d.direct() == (r.host_visible && !r.readback && r.rung == HostRung::DirectA));
    }
}

TEST_CASE("memrung: a dirty tracker (uffd) only below a direct_a ceiling") {
    // direct_a never shadows anything, and the ceiling never leaves direct_a at run time (a later record_only switch only
    // starts from a shadow ceiling), so no tracker and no userfaultfd is ever needed there.
    CHECK_FALSE(dirty_tracker_needed(HostRung::DirectA));
    CHECK(dirty_tracker_needed(HostRung::Shadow));
    CHECK(dirty_tracker_needed(HostRung::Hostptr));
    CHECK(dirty_tracker_needed(HostRung::Dmabuf));
}

TEST_CASE("memrung: map window") {
    CHECK(map_window(65536, 0, VK_WHOLE_SIZE).ok);
    CHECK(map_window(65536, 0, VK_WHOLE_SIZE).size == 65536);
    CHECK(map_window(65536, 4096, VK_WHOLE_SIZE).size == 65536 - 4096);
    CHECK(map_window(65536, 4096, VK_WHOLE_SIZE).off == 4096);
    CHECK(map_window(65536, 100, 200).size == 200);
    CHECK(map_window(65536, 65535, 1).ok);
    CHECK_FALSE(map_window(65536, 65536, VK_WHOLE_SIZE).ok);   // offset at the end
    CHECK_FALSE(map_window(65536, 65537, 1).ok);
    CHECK_FALSE(map_window(65536, 4096, 65536).ok);            // runs past the end
    CHECK_FALSE(map_window(65536, 0, 0).ok);                   // zero size
    CHECK(map_window(65536, 0, 65536).ok);
}

TEST_CASE("memrung: atom alignment of flushed ranges") {
    AtomRange r = atom_align(4096, 4096, 64, 1 << 20);
    CHECK(r.off == 4096);
    CHECK(r.size == 4096);
    r = atom_align(100, 100, 64, 1 << 20);  // widened to the atom on both sides
    CHECK(r.off == 64);
    CHECK(r.size == 192);  // [64, 256)
    r = atom_align(4096, 100, 256, 4100);  // the end is clipped to the allocation, not rounded past it
    CHECK(r.off == 4096);
    CHECK(r.size == 4);
    r = atom_align(4096, 4, 0, 8192);  // an atom of 0 is treated as 1
    CHECK(r.off == 4096);
    CHECK(r.size == 4);
    CHECK(atom_align(8192, 10, 64, 8192).size == 0);  // past the end
    CHECK(atom_align(0, 0, 64, 8192).size == 0);
}

TEST_CASE("memrung: budget scaling") {
    CHECK(default_budget_pct(true) == 50);
    CHECK(default_budget_pct(false) == 100);
    CHECK(clamp_budget_pct(75) == 75);
    CHECK(clamp_budget_pct(0) == 1);
    CHECK(clamp_budget_pct(1000) == 100);
    CHECK(scale_bytes(1000, 50) == 500);
    CHECK(scale_bytes(16ull << 30, 50) == 8ull << 30);
    CHECK(scale_bytes(16ull << 30, 75) == 12ull << 30);
    CHECK(scale_bytes(~0ull, 100) == ~0ull);  // no overflow at the top of the range
    CHECK(scale_bytes(17, 50) == 8);

    VkPhysicalDeviceMemoryProperties mp{};
    mp.memoryHeapCount = 2;
    mp.memoryHeaps[0].size = 16ull << 30;
    mp.memoryHeaps[1].size = 32ull << 30;
    VkPhysicalDeviceMemoryProperties same = mp;
    scale_heaps(&same, 100);
    CHECK(same.memoryHeaps[0].size == mp.memoryHeaps[0].size);
    scale_heaps(&mp, 50);
    CHECK(mp.memoryHeaps[0].size == 8ull << 30);
    CHECK(mp.memoryHeaps[1].size == 16ull << 30);
    CHECK(mp.memoryHeaps[2].size == 0);  // beyond heapCount untouched

    VkPhysicalDeviceMemoryBudgetPropertiesEXT b{};
    b.heapBudget[0] = 15ull << 30;
    b.heapBudget[1] = 30ull << 30;
    b.heapUsage[0] = 3ull << 30;
    scale_budget(&b, 2, 50);
    CHECK(b.heapBudget[0] == (15ull << 30) / 2);
    CHECK(b.heapBudget[1] == 15ull << 30);
    CHECK(b.heapUsage[0] == 3ull << 30);  // usage is the driver's
    scale_budget(&b, 2, 100);
    CHECK(b.heapBudget[1] == 15ull << 30);
}

TEST_CASE("memrung: an explicit WDB_BUDGET_PCT (recon honours it only when set)") {
    CHECK_FALSE(explicit_budget_pct(std::nullopt));
    CHECK(explicit_budget_pct(50) == 50u);
    CHECK(explicit_budget_pct(75) == 75u);
    CHECK(explicit_budget_pct(1) == 1u);
    CHECK(explicit_budget_pct(100) == 100u);
    CHECK_FALSE(explicit_budget_pct(0));
    CHECK_FALSE(explicit_budget_pct(101));
    CHECK_FALSE(explicit_budget_pct(-5));
}

TEST_CASE("memrung: budget fields of MIRROR_BUDGET / recon BUDGET") {
    VkPhysicalDeviceMemoryProperties real{};
    real.memoryHeapCount = 2;
    real.memoryHeaps[0].size = 1000;
    real.memoryHeaps[1].size = 3000;
    VkPhysicalDeviceMemoryProperties shown = real;
    scale_heaps(&shown, 50);
    CHECK(budget_fields(real, shown, nullptr, nullptr) == " h0_real_size=1000 h0_size=500 h1_real_size=3000 h1_size=1500");
    VkPhysicalDeviceMemoryBudgetPropertiesEXT rb{}, sb{};
    rb.heapBudget[0] = 800;
    rb.heapUsage[0] = 100;
    rb.heapBudget[1] = 2000;
    sb = rb;
    scale_budget(&sb, 2, 50);
    CHECK(budget_fields(real, shown, &rb, &sb) ==
          " h0_real_size=1000 h0_size=500 h0_real_budget=800 h0_budget=400 h0_usage=100"
          " h1_real_size=3000 h1_size=1500 h1_real_budget=2000 h1_budget=1000 h1_usage=0");
}

TEST_CASE("memrung: hide rebar") {
    VkPhysicalDeviceMemoryProperties mp{};
    mp.memoryTypeCount = 4;
    mp.memoryTypes[0].propertyFlags = DL;
    mp.memoryTypes[1].propertyFlags = HV | HC;
    mp.memoryTypes[2].propertyFlags = DL | HV | HC;
    mp.memoryTypes[3].propertyFlags = HV | HC | HCH;
    CHECK(hide_rebar(&mp) == 1);
    CHECK(mp.memoryTypes[0].propertyFlags == DL);
    CHECK(mp.memoryTypes[1].propertyFlags == (HV | HC));
    CHECK(mp.memoryTypes[2].propertyFlags == DL);  // the type stays (indices do not move), minus the host bits
    CHECK(mp.memoryTypes[3].propertyFlags == (HV | HC | HCH));
    CHECK(hide_rebar(&mp) == 0);
}

TEST_CASE("memrung: WDB_TEST_MEM=noncoherent shows the types that would be shadowed without HOST_COHERENT") {
    VkPhysicalDeviceMemoryProperties mp{};
    mp.memoryTypeCount = 4;
    mp.memoryTypes[0].propertyFlags = DL;
    mp.memoryTypes[1].propertyFlags = HV | HC;
    mp.memoryTypes[2].propertyFlags = HV | HC | HCH;
    mp.memoryTypes[3].propertyFlags = HV;
    VkPhysicalDeviceMemoryProperties cached = mp;
    CHECK(test_hide_coherent(&mp, false) == 1);  // only the non-cached coherent type is shadowed
    CHECK(mp.memoryTypes[0].propertyFlags == DL);
    CHECK(mp.memoryTypes[1].propertyFlags == HV);
    CHECK(mp.memoryTypes[2].propertyFlags == (HV | HC | HCH));
    CHECK(mp.memoryTypes[3].propertyFlags == HV);
    CHECK(test_hide_coherent(&cached, true) == 2);  // shadow_cached: the cached coherent type is shadowed as well
    CHECK(cached.memoryTypes[2].propertyFlags == (HV | HCH));
}

TEST_CASE("memrung: classify_mem table (refusal first, then readback, then upload)") {
    constexpr VkMemoryPropertyFlags DCA = VK_MEMORY_PROPERTY_DEVICE_COHERENT_BIT_AMD, DUA = VK_MEMORY_PROPERTY_DEVICE_UNCACHED_BIT_AMD,
                                    PROT = VK_MEMORY_PROPERTY_PROTECTED_BIT, RDMA = VK_MEMORY_PROPERTY_RDMA_CAPABLE_BIT_NV;
    struct Row {
        VkMemoryPropertyFlags flags;
        MemTestFlags test;
        MemClass cls;
        VkMemoryPropertyFlags refuse_bit;
        bool reclassified;
    };
    const MemTestFlags none{}, sc{true, false, false}, rf{false, true, false}, rf_sc{true, true, false}, ns{false, false, true};
    const Row rows[] = {
        {0, none, MemClass::Device, 0, false},
        {DL, none, MemClass::Device, 0, false},
        {DL | DCA | DUA, none, MemClass::Device, 0, false},  // not host visible: device, whatever else it has
        {DL | PROT, rf_sc, MemClass::Device, 0, false},
        // host visible plus a flag that makes a shadow wrong: refused, checked before HOST_CACHED
        {HV | HC | DCA, none, MemClass::Refused, DCA, false},
        {HV | HC | DUA, none, MemClass::Refused, DUA, false},
        {DL | HV | HC | DCA | DUA, none, MemClass::Refused, DCA, false},  // the lowest refusing bit is the reason
        {HV | PROT, none, MemClass::Refused, PROT, false},
        {HV | HC | RDMA, none, MemClass::Refused, RDMA, false},
        {HV | HC | HCH | DCA, none, MemClass::Refused, DCA, false},
        {HV | HC | HCH | DCA, sc, MemClass::Refused, DCA, false},  // shadow_cached never un-refuses
        // HOST_CACHED: readback
        {HV | HC | HCH, none, MemClass::Readback, 0, false},
        {HV | HCH, none, MemClass::Readback, 0, false},
        {HV | HC | HCH, ns, MemClass::Readback, 0, false},
        {HV | HC | HCH, rf, MemClass::Readback, 0, false},  // `refuse` only touches upload types
        // host visible, not cached: upload
        {HV | HC, none, MemClass::Upload, 0, false},
        {HV, none, MemClass::Upload, 0, false},
        {DL | HV | HC, none, MemClass::Upload, 0, false},
        {HV | HC, sc, MemClass::Upload, 0, false},  // already upload: not reclassified
        {HV | HC, ns, MemClass::Upload, 0, false},
        // test tokens
        {HV | HC | HCH, sc, MemClass::Upload, 0, true},   // shadow_cached reclassifies (and implies non-coherent)
        {HV | HC, rf, MemClass::Refused, 0, false},       // refuse: every upload type
        {HV | HC | HCH, rf_sc, MemClass::Refused, 0, true},
        {DL | HV | HC, rf, MemClass::Refused, 0, false},
    };
    int i = 0;
    for (const Row& r : rows) {
        CAPTURE(i++);
        const MemClassification c = classify_mem(r.flags, r.test);
        CHECK(c.cls == r.cls);
        CHECK(c.refuse_bit == r.refuse_bit);
        CHECK(c.reclassified == r.reclassified);
    }
    CHECK(std::string(refuse_reason(DCA)) == "device_coherent_amd");
    CHECK(std::string(refuse_reason(DUA)) == "device_uncached_amd");
    CHECK(std::string(refuse_reason(PROT)) == "protected");
    CHECK(std::string(refuse_reason(RDMA)) == "rdma_capable_nv");
    CHECK(std::string(refuse_reason(0)) == "test_refuse");
    CHECK(std::string(to_string(MemClass::Upload)) == "upload");
    CHECK(std::string(to_string(MemClass::Readback)) == "readback");
    CHECK(std::string(to_string(MemClass::Refused)) == "refused");
    CHECK(std::string(to_string(MemClass::Device)) == "device");
}

TEST_CASE("memrung: decide_alloc with the classification and the test tokens") {
    constexpr VkMemoryPropertyFlags DCA = VK_MEMORY_PROPERTY_DEVICE_COHERENT_BIT_AMD;
    const MemTestFlags none{}, sc{true, false, false}, rf_sc{true, true, false}, ns{false, false, true};
    // refused: A's real memory, never shadowed / shared / direct, wherever the ceiling would shadow or share
    for (HostRung c : {HostRung::Shadow, HostRung::Dmabuf, HostRung::Hostptr}) {
        const AllocDecision d = decide_alloc(HV | HC | DCA, false, c, none);
        CHECK(d.host_visible);
        CHECK(d.refused);
        CHECK_FALSE(d.refused_direct);
        CHECK_FALSE(d.readback);
        CHECK_FALSE(d.shadowed());
        CHECK_FALSE(d.shared());
        CHECK_FALSE(d.direct());
    }
    // direct_a (one card, record_only B): every type is mapped from A anyway, so a refusing type keeps the direct mapping
    // and is not counted as refused (only noted)
    {
        const AllocDecision d = decide_alloc(HV | HC | DCA, false, HostRung::DirectA, none);
        CHECK_FALSE(d.refused);
        CHECK(d.refused_direct);
        CHECK(d.direct());
        CHECK_FALSE(d.readback);
    }
    // shadow_cached: the cached type is upload, so it follows the ceiling
    AllocDecision d = decide_alloc(HV | HC | HCH, false, HostRung::Shadow, sc);
    CHECK(d.shadowed());
    CHECK(d.reclassified);
    CHECK_FALSE(d.readback);
    d = decide_alloc(HV | HC | HCH, false, HostRung::DirectA, sc);
    CHECK(d.direct());
    d = decide_alloc(HV | HC | HCH, false, HostRung::Dmabuf, sc);
    CHECK(d.shared());
    // refuse + shadow_cached: everything host visible is refused (nothing is shadowed)
    d = decide_alloc(HV | HC | HCH, false, HostRung::Shadow, rf_sc);
    CHECK(d.refused);
    CHECK_FALSE(d.shadowed());
    d = decide_alloc(HV | HC, true, HostRung::Shadow, rf_sc);
    CHECK(d.refused);
    // no_shared caps the ceiling at shadow; direct_a and shadow stay
    CHECK(decide_alloc(HV | HC, false, HostRung::Dmabuf, ns).rung == HostRung::Shadow);
    CHECK(decide_alloc(HV | HC, false, HostRung::Hostptr, ns).rung == HostRung::Shadow);
    CHECK(decide_alloc(HV | HC, false, HostRung::Shadow, ns).rung == HostRung::Shadow);
    CHECK(decide_alloc(HV | HC, false, HostRung::DirectA, ns).rung == HostRung::DirectA);
    CHECK(decide_alloc(HV | HC, false, HostRung::Dmabuf, none).rung == HostRung::Dmabuf);
}

TEST_CASE("memrung: WDB_TEST_MEM=shadow is the shadow rung (2026-11-17)") {
    // The tokens are whole tokens: shadow_cached does not imply shadow, and shadow does not imply shadow_cached.
    CHECK_FALSE(mem_test_flags("").no_shared);
    CHECK_FALSE(mem_test_flags("shadow_cached,verify").no_shared);
    CHECK_FALSE(mem_test_flags("shadow").shadow_cached);
    CHECK(mem_test_flags("shadow_cached").shadow_cached);
    CHECK(mem_test_flags("refuse").refuse);
    CHECK(mem_test_flags("no_shared").no_shared);
    CHECK(mem_test_flags("shadow").no_shared);
    CHECK(mem_test_flags("Shadow , verify").no_shared);
    CHECK_FALSE(mem_test_flags("hostptr").no_shared);
    CHECK_FALSE(mem_test_flags("no_probe").no_shared);
    // The tester's RADV run: record_only + shadow kept the ladder (dmabuf, both probes passed), and every upload allocation (type 2,
    // HOST_VISIBLE|HOST_COHERENT) was shared. With the decision it is shadowed whatever the shared ceiling.
    struct Row {
        const char* test_mem;
        HostRung ceiling;
        bool device_address;
        HostRung want;
    } rows[] = {
        {"shadow_cached,verify,shadow", HostRung::Dmabuf, false, HostRung::Shadow},
        {"shadow", HostRung::Dmabuf, false, HostRung::Shadow},
        {"shadow", HostRung::Hostptr, false, HostRung::Shadow},
        {"shadow,hostptr", HostRung::Hostptr, false, HostRung::Shadow},  // shadow wins over a forced shared rung
        {"shadow", HostRung::Shadow, false, HostRung::Shadow},
        {"shadow", HostRung::Dmabuf, true, HostRung::Shadow},
        {"shadow", HostRung::DirectA, false, HostRung::DirectA},  // direct_a is the topology's business (force_shadow), not the cap's
        {"", HostRung::Dmabuf, false, HostRung::Dmabuf},          // without the token the shared rung stays
        {"hostptr", HostRung::Hostptr, false, HostRung::Hostptr},
        {"shadow_cached", HostRung::Dmabuf, false, HostRung::Dmabuf},
    };
    for (const Row& r : rows) {
        CAPTURE(r.test_mem);
        const AllocDecision d = decide_alloc(HV | HC, r.device_address, r.ceiling, mem_test_flags(r.test_mem));
        CHECK(d.rung == r.want);
        if (r.want == HostRung::Shadow) {
            CHECK(d.shadowed());
            CHECK_FALSE(d.shared());
        }
    }
}

TEST_CASE("memrung: readback and refused memory is never shadowed or shared (invariant 18)") {
    const MemTestFlags tests[] = {{false, false, false}, {true, false, false}, {false, true, false}, {false, false, true}, {true, true, true}};
    for (uint32_t f = 0; f < (1u << 9); ++f) {  // every combination of the nine defined property bits
        VkMemoryPropertyFlags flags = 0;
        const VkMemoryPropertyFlags bits[] = {DL, HV, HC, HCH, VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT, VK_MEMORY_PROPERTY_PROTECTED_BIT,
                                              VK_MEMORY_PROPERTY_DEVICE_COHERENT_BIT_AMD, VK_MEMORY_PROPERTY_DEVICE_UNCACHED_BIT_AMD,
                                              VK_MEMORY_PROPERTY_RDMA_CAPABLE_BIT_NV};
        for (uint32_t b = 0; b < 9; ++b)
            if ((f >> b) & 1) flags |= bits[b];
        for (const MemTestFlags& t : tests)
            for (HostRung c : {HostRung::Shadow, HostRung::Dmabuf, HostRung::Hostptr, HostRung::DirectA})
                for (bool da : {false, true}) {
                    const AllocDecision d = decide_alloc(flags, da, c, t);
                    CAPTURE(flags);
                    if (d.refused_direct) CHECK(c == HostRung::DirectA);
                    if (d.readback || d.refused) {
                        CHECK_FALSE(d.shadowed());
                        CHECK_FALSE(d.shared());
                        CHECK_FALSE(d.direct());
                    }
                    CHECK_FALSE((d.readback && d.refused));
                    CHECK(int(d.shadowed()) + int(d.shared()) + int(d.direct()) <= 1);
                    if (!(flags & HV)) CHECK_FALSE(d.host_visible);
                }
    }
}

TEST_CASE("memrung: AFR readback destinations (kFlagHostRead, docs/AFR.md addendum 2)") {
    const MemTestFlags none{}, sc{true, false, false};
    auto host_read = [](VkMemoryPropertyFlags f, MemTestFlags t, bool no_tracker) {
        const MemClassification c = classify_mem(f, t);
        const AllocDecision d = decide_alloc(f, false, HostRung::Shadow, t);
        return afr_host_read(c.cls, c.reclassified, d.readback || (no_tracker && d.shadowed()));
    };
    CHECK(host_read(HV | HC | HCH, none, false));            // readback class
    CHECK(host_read(HV | HC | HCH, sc, false));              // shadow_cached made it upload: the CPU still reads it
    CHECK(host_read(HV | HC | VK_MEMORY_PROPERTY_DEVICE_COHERENT_BIT_AMD, none, false));  // refused
    CHECK(host_read(HV | HC, none, true));                   // upload without a dirty tracker: A is mapped directly
    CHECK(!host_read(HV | HC, none, false));                 // plain upload
    CHECK(!host_read(DL | HV | HC, none, false));            // ReBAR
    CHECK(!host_read(DL, none, false));                      // device local
}

TEST_CASE("memrung: two cards show the host heap at half, device-local heaps unchanged (pre-mortem 3)") {
    CHECK(default_budget_pct_host(false, 100) == 50);
    CHECK(default_budget_pct_host(false, 30) == 30);  // an explicit lower WDB_BUDGET_PCT wins
    CHECK(default_budget_pct_host(true, 50) == 50);   // one card: as before, every heap at budget_pct
    CHECK(default_budget_pct_host(true, 100) == 100);
    // An RX 9070 XT on RADV: heap 0 VRAM (DEVICE_LOCAL), heap 1 GTT (host).
    VkPhysicalDeviceMemoryProperties mp{};
    mp.memoryHeapCount = 2;
    mp.memoryHeaps[0] = {16ull << 30, VK_MEMORY_HEAP_DEVICE_LOCAL_BIT};
    mp.memoryHeaps[1] = {31ull << 30, 0};
    VkPhysicalDeviceMemoryBudgetPropertiesEXT b{};
    b.heapBudget[0] = 15ull << 30;
    b.heapBudget[1] = 30ull << 30;
    b.heapUsage[1] = 1ull << 30;
    VkPhysicalDeviceMemoryProperties two = mp;
    VkPhysicalDeviceMemoryBudgetPropertiesEXT tb = b;
    scale_budget_split(&tb, two, 100, default_budget_pct_host(false, 100));
    scale_heaps_split(&two, 100, default_budget_pct_host(false, 100));
    CHECK(two.memoryHeaps[0].size == 16ull << 30);
    CHECK(two.memoryHeaps[1].size == (31ull << 30) / 2);
    CHECK(tb.heapBudget[0] == 15ull << 30);
    CHECK(tb.heapBudget[1] == 15ull << 30);
    CHECK(tb.heapUsage[1] == 1ull << 30);  // usage is the driver's
    // One card: the old rule, every heap at 50.
    VkPhysicalDeviceMemoryProperties one = mp;
    scale_heaps_split(&one, 50, default_budget_pct_host(true, 50));
    CHECK(one.memoryHeaps[0].size == 8ull << 30);
    CHECK(one.memoryHeaps[1].size == (31ull << 30) / 2);
    // Heap flags are untouched (the budget is scaled from them after the heaps on the next query too).
    CHECK(two.memoryHeaps[0].flags == VK_MEMORY_HEAP_DEVICE_LOCAL_BIT);
}

TEST_CASE("memrung: per-class allocation outcomes (pre-mortem 2)") {
    CHECK(host_class(VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) == HostClass::Rebar);
    CHECK(host_class(VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) == HostClass::Host);
    CHECK(alloc_outcome(true, false, false) == AllocOutcome::Shared);
    // A ReBAR allocation whose cross-device dma-buf import failed: shadowed after the try.
    CHECK(alloc_outcome(false, true, true) == AllocOutcome::Fallback);
    CHECK(alloc_outcome(false, false, true) == AllocOutcome::Shadowed);
    CHECK(alloc_outcome(false, false, false) == AllocOutcome::Other);  // readback / refused / direct_a / no tracker
}

// Ruling 48 (b): the type a host import goes into, on RADV's real tables (tester-pc, Mesa 26.2.4). RADV's
// vkGetMemoryHostPointerPropertiesEXT allows only type 5 (HV|HC|HCACHED) for an anonymous host pointer (bits 0x20, measured).
TEST_CASE("memrung: pick_host_import_type on RADV's memory types") {
    const VkMemoryPropertyFlags rx9070[7] = {DL, DL, HV | HC, DL | HV | HC, DL | HV | HC, HV | HC | HCH, HV | HC | HCH};
    const VkMemoryPropertyFlags igpu[11] = {0x1, 0x1, 0x6, 0x7, 0x7, 0xe, 0xe, 0xc1, 0xc6, 0xc7, 0xce};
    for (const VkMemoryPropertyFlags* t : {rx9070, igpu}) {
        const uint32_t n = t == rx9070 ? 7u : 11u;
        // GTT upload (HV|HC): no exact host-pointer type, so the cached coherent one (the rung that was unreachable before 48 b)
        CHECK(pick_host_import_type(t, n, 0x20, 2, HV | HC, HostImportRelax::CachedOnly) == 5);
        // an exact type when the import allows one, the hint first
        CHECK(pick_host_import_type(t, n, 0x24, 2, HV | HC, HostImportRelax::CachedOnly) == 2);
        CHECK(pick_host_import_type(t, n, 0x60, 6, HV | HC | HCH, HostImportRelax::CachedOnly) == 6);
        CHECK(pick_host_import_type(t, n, 0x40, 5, HV | HC | HCH, HostImportRelax::CachedOnly) == 6);
        // ReBAR (DL|HV|HC) is another class: never into system memory on the mirror's rung (stays shadowed)...
        CHECK(pick_host_import_type(t, n, 0x20, 3, DL | HV | HC, HostImportRelax::CachedOnly) == kNoImportType);
        // ...while the mismatched pair's B import may drop DEVICE_LOCAL (hetero::pick_import_type_b)
        CHECK(pick_host_import_type(t, n, 0x20, 3, DL | HV | HC, HostImportRelax::CachedOrDeviceLocal) == 5);
        // device-local only: never a host type
        CHECK(pick_host_import_type(t, n, 0x20, 0, DL, HostImportRelax::CachedOnly) == kNoImportType);
        CHECK(pick_host_import_type(t, n, 0x20, 0, DL, HostImportRelax::CachedOrDeviceLocal) == kNoImportType);
        CHECK(pick_host_import_type(t, n, 0x0, 2, HV | HC, HostImportRelax::CachedOnly) == kNoImportType);
    }
    // the AMD device-coherent / uncached types (0xc0) are never added or dropped
    CHECK(pick_host_import_type(igpu, 11, 0x100, 2, HV | HC, HostImportRelax::CachedOnly) == kNoImportType);
    CHECK(pick_host_import_type(igpu, 11, 0x20, 8, 0xc6, HostImportRelax::CachedOnly) == kNoImportType);
    CHECK(pick_host_import_type(igpu, 11, 0x20, 8, 0xc6, HostImportRelax::CachedOrDeviceLocal) == kNoImportType);
    // coherence is never lost: HV|HCACHED (not coherent) is not a coherent want's type, while a non-coherent want may gain it
    const VkMemoryPropertyFlags nc[2] = {HV | HCH, HV | HC};
    CHECK(pick_host_import_type(nc, 2, 0x1, 1, HV | HC, HostImportRelax::CachedOnly) == kNoImportType);
    CHECK(pick_host_import_type(nc, 2, 0x2, 0, HV, HostImportRelax::CachedOnly) == kNoImportType);  // HC would be added
    // the VkPhysicalDeviceMemoryProperties overload is the same rule
    VkPhysicalDeviceMemoryProperties mp{};
    for (VkMemoryPropertyFlags f : rx9070) mp.memoryTypes[mp.memoryTypeCount++].propertyFlags = f;
    CHECK(pick_host_import_type(mp, 0x20, 2, HV | HC, HostImportRelax::CachedOnly) == 5);
    CHECK(pick_host_import_type(mp, 0x20, 3, DL | HV | HC, HostImportRelax::CachedOnly) == kNoImportType);
}

TEST_CASE("memrung: the ReBAR class goes straight to shadow on the hostptr rung (kit-f, DXVK 2.5.1)") {
    // RADV on the RX 9070 XT: host pointers import only into the cached GTT types (bits 0x60 as probed; 0x20 in kit-f's log).
    const VkMemoryPropertyFlags rx9070[7] = {DL, DL, HV | HC, DL | HV | HC, DL | HV | HC, HV | HC | HCH, HV | HC | HCH};
    const uint32_t ok = hostptr_importable_types(rx9070, 7, 0x60, true);
    CHECK(ok == ((1u << 2) | (1u << 5) | (1u << 6)));  // GTT HV|HC (through the cached type) and the cached types; never DL
    CHECK(hostptr_importable_types(rx9070, 7, 0x20, true) == ((1u << 2) | (1u << 5) | (1u << 6)));
    // the decision: ReBAR types (3, 4) and device-local types never attempt the import; GTT keeps hostptr
    for (uint32_t t : {3u, 4u, 0u, 1u}) CHECK(hostptr_rung_for_type(HostRung::Hostptr, HostRung::Hostptr, HostRung::Shadow, ok, t) == HostRung::Shadow);
    for (uint32_t t : {2u, 5u, 6u}) CHECK(hostptr_rung_for_type(HostRung::Hostptr, HostRung::Hostptr, HostRung::Shadow, ok, t) == HostRung::Hostptr);
    // other rungs are left alone, whatever the mask says
    CHECK(hostptr_rung_for_type(HostRung::Dmabuf, HostRung::Hostptr, HostRung::Shadow, 0u, 3) == HostRung::Dmabuf);
    CHECK(hostptr_rung_for_type(HostRung::Shadow, HostRung::Hostptr, HostRung::Shadow, ok, 2) == HostRung::Shadow);
    CHECK(hostptr_rung_for_type(HostRung::DirectA, HostRung::Hostptr, HostRung::Shadow, 0u, 3) == HostRung::DirectA);
    // a probe that failed: every type, the attempt decides as before
    CHECK(hostptr_importable_types(rx9070, 7, 0, false) == 0x7fu);
    CHECK(hostptr_rung_for_type(HostRung::Hostptr, HostRung::Hostptr, HostRung::Shadow, hostptr_importable_types(rx9070, 7, 0, false), 3) == HostRung::Hostptr);
    // an integrated GPU (UMA: every host type also DEVICE_LOCAL) whose imports allow those types keeps them
    const VkMemoryPropertyFlags uma[3] = {DL, DL | HV | HC, DL | HV | HC | HCH};
    CHECK(hostptr_importable_types(uma, 3, 0x6, true) == 0x6u);
    CHECK(hostptr_rung_for_type(HostRung::Hostptr, HostRung::Hostptr, HostRung::Shadow, 0x6u, 1) == HostRung::Hostptr);
    // out of range type index: shadow
    CHECK(hostptr_rung_for_type(HostRung::Hostptr, HostRung::Hostptr, HostRung::Shadow, 0xffffffffu, 40) == HostRung::Shadow);
}
