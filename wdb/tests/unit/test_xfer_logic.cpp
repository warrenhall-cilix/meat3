// AFR Stage 2b transport, the pure half (src/layer/mirror/xfer_logic.h; docs/stage2b/P2-transport.md 10.1).
#include "doctest/doctest.h"

#include "layer/mirror/xfer_logic.h"

using namespace wdb::mirror;
using namespace wdb::mirror::xfer;

namespace {

constexpr VkMemoryPropertyFlags DL = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, HV = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
                                HC = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, HCa = VK_MEMORY_PROPERTY_HOST_CACHED_BIT;

VkPhysicalDeviceMemoryProperties table(std::initializer_list<VkMemoryPropertyFlags> types) {
    VkPhysicalDeviceMemoryProperties mp{};
    for (VkMemoryPropertyFlags f : types) mp.memoryTypes[mp.memoryTypeCount++] = VkMemoryType{f, 0};
    mp.memoryHeapCount = 1;
    return mp;
}
// RADV on the RX 9070 XT (tester-triage/facts.md): 0,1 DL; 2 HV|HC (GTT write-combined); 3,4 DL|HV|HC (ReBAR); 5,6 HV|HC|HCached.
VkPhysicalDeviceMemoryProperties radv() { return table({DL, DL, HV | HC, DL | HV | HC, DL | HV | HC, HV | HC | HCa, HV | HC | HCa}); }
// lavapipe: one type, everything.
VkPhysicalDeviceMemoryProperties lvp() { return table({DL | HV | HC | HCa}); }

Layout plan(VkFormat f, uint32_t w, uint32_t h, uint32_t mips = 1, uint32_t layers = 1, VkDeviceSize max = 1ull << 32, const char** why = nullptr) {
    Shape s;
    s.format = f;
    s.extent = {w, h, 1};
    s.mips = mips;
    s.layers = layers;
    Layout l;
    const char* r = plan_layout(s, max, &l);
    if (why) *why = r;
    return l;
}

}  // namespace

TEST_CASE("xfer: knob parsing") {
    CHECK(parse_cap("auto") == Cap::Auto);
    CHECK(parse_cap("  DMABUF ") == Cap::Dmabuf);
    CHECK(parse_cap("Hostptr") == Cap::Hostptr);
    CHECK(parse_cap("memcpy") == Cap::Memcpy);
    CHECK_FALSE(parse_cap("host").has_value());
    CHECK_FALSE(parse_cap("").has_value());
    CHECK(parse_test_handle("opaque_fd") == Handle::OpaqueFd);
    CHECK(parse_test_handle(" DMA_BUF") == Handle::DmaBuf);
    CHECK_FALSE(parse_test_handle("opaque").has_value());
    CHECK(parse_export_mem("Cached") == ExportMem::Cached);
    CHECK(parse_export_mem("wc ") == ExportMem::Wc);
    CHECK_FALSE(parse_export_mem("uswc").has_value());

    auto f = parse_fail("hostptr:1");
    REQUIRE(f.has_value());
    CHECK(f->rung == Rung::Hostptr);
    CHECK(f->nth == 1);
    f = parse_fail(" DMABUF : 12 ");
    REQUIRE(f.has_value());
    CHECK(f->rung == Rung::Dmabuf);
    CHECK(f->nth == 12);
    CHECK_FALSE(parse_fail("hostptr:0").has_value());
    CHECK_FALSE(parse_fail("hostptr").has_value());
    CHECK_FALSE(parse_fail("bogus:1").has_value());
    CHECK_FALSE(parse_fail("memcpy:-1").has_value());

    auto b = parse_bench("256x256,640x480");
    REQUIRE(b.has_value());
    CHECK(b->n == 2);
    CHECK(b->ext[1].width == 640);
    CHECK(b->ext[1].height == 480);
    b = parse_bench(" 2560X1440 ");
    REQUIRE(b.has_value());
    CHECK(b->ext[0].width == 2560);
    CHECK_FALSE(parse_bench("").has_value());                          // 0 extents
    CHECK_FALSE(parse_bench("1x1,2x2,3x3,4x4,5x5").has_value());       // 5 extents
    CHECK_FALSE(parse_bench("0x5").has_value());
    CHECK_FALSE(parse_bench("100").has_value());
    CHECK_FALSE(parse_bench("100x").has_value());
    CHECK(parse_bench("1x1,2x2,3x3,4x4")->n == 4);

    CHECK(std::string(to_string(Rung::Hostptr)) == "hostptr");
    CHECK(std::string(to_string(Handle::OpaqueFd)) == "opaque_fd");
    CHECK(std::string(to_string(Handle::None)) == "-");
    CHECK(std::string(to_string(Dir::BtoA)) == "b2a");
    CHECK(std::string(to_string(Dir::AtoB)) == "a2b");
    CHECK(producer(Dir::BtoA) == 1);
    CHECK(consumer(Dir::BtoA) == 0);
    CHECK(cap_rung(Cap::Auto) == Rung::Dmabuf);
    CHECK(cap_rung(Cap::Hostptr) == Rung::Hostptr);
    CHECK(cap_rung(Cap::Memcpy) == Rung::Memcpy);
}

TEST_CASE("xfer: plan_layout of colour swapchain shapes") {
    const char* why = "x";
    Layout l = plan(VK_FORMAT_B8G8R8A8_UNORM, 2560, 1440, 1, 1, 1ull << 32, &why);
    CHECK(why == nullptr);
    CHECK(l.nregions == 1);
    CHECK(l.bytes == 14745600);
    // Stage 2a's single region {0, 0, 0, {COLOR, 0, 0, layers}, {0,0,0}, {w, h, 1}}.
    CHECK(l.regions[0].bufferOffset == 0);
    CHECK(l.regions[0].bufferRowLength == 0);
    CHECK(l.regions[0].bufferImageHeight == 0);
    CHECK(l.regions[0].imageSubresource.aspectMask == VK_IMAGE_ASPECT_COLOR_BIT);
    CHECK(l.regions[0].imageSubresource.mipLevel == 0);
    CHECK(l.regions[0].imageSubresource.baseArrayLayer == 0);
    CHECK(l.regions[0].imageSubresource.layerCount == 1);
    CHECK(l.regions[0].imageExtent.width == 2560);
    CHECK(l.regions[0].imageExtent.height == 1440);
    CHECK(l.regions[0].imageExtent.depth == 1);
    CHECK(l.aspects == VK_IMAGE_ASPECT_COLOR_BIT);

    CHECK(plan(VK_FORMAT_B8G8R8A8_UNORM, 2560, 2).bytes == 20480);  // the degenerate xcb extent of facts.md
    CHECK(plan(VK_FORMAT_A2R10G10B10_UNORM_PACK32, 500, 500).bytes == 1000000);
    CHECK(plan(VK_FORMAT_R16G16B16A16_SFLOAT, 3840, 2160).bytes == 66355200);
    l = plan(VK_FORMAT_R8G8B8A8_UNORM, 64, 64, 1, 2);
    CHECK(l.nregions == 1);
    CHECK(l.regions[0].imageSubresource.layerCount == 2);
    CHECK(l.bytes == 2 * 64 * 64 * 4);
}

TEST_CASE("xfer: plan_layout with mips, blocks and depth/stencil") {
    Layout l = plan(VK_FORMAT_R8G8B8A8_UNORM, 67, 33, 4);
    REQUIRE(l.nregions == 4);
    const uint32_t w[4] = {67, 33, 16, 8}, h[4] = {33, 16, 8, 4};
    VkDeviceSize off = 0;
    for (uint32_t m = 0; m < 4; ++m) {
        CHECK(l.regions[m].imageSubresource.mipLevel == m);
        CHECK(l.regions[m].imageExtent.width == w[m]);
        CHECK(l.regions[m].imageExtent.height == h[m]);
        CHECK(l.regions[m].bufferOffset % 4 == 0);
        CHECK(l.regions[m].bufferOffset == off);
        off += VkDeviceSize{w[m]} * h[m] * 4;
    }
    CHECK(l.bytes == off);

    l = plan(VK_FORMAT_BC7_UNORM_BLOCK, 67, 33);
    CHECK(l.bytes == 2448);  // 17 x 9 blocks of 16 bytes
    CHECK(l.regions[0].imageExtent.width == 67);  // the mip extent, not the block-rounded one

    Shape s;
    s.format = VK_FORMAT_D32_SFLOAT_S8_UINT;
    s.extent = {64, 64, 1};
    Layout ds;
    REQUIRE(plan_layout(s, 1ull << 32, &ds) == nullptr);
    REQUIRE(ds.nregions == 2);
    CHECK(ds.regions[0].imageSubresource.aspectMask == VK_IMAGE_ASPECT_DEPTH_BIT);
    CHECK(ds.regions[0].bufferOffset == 0);
    CHECK(ds.regions[1].imageSubresource.aspectMask == VK_IMAGE_ASPECT_STENCIL_BIT);
    CHECK(ds.regions[1].bufferOffset == 16384);
    CHECK(ds.bytes == 16384 + 4096);
    CHECK(ds.aspects == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT));

    s.format = VK_FORMAT_D24_UNORM_S8_UINT;
    REQUIRE(plan_layout(s, 1ull << 32, &ds) == nullptr);
    CHECK(ds.regions[1].bufferOffset == 64 * 64 * 4);  // D24 packs into 4 bytes
    s.format = VK_FORMAT_D16_UNORM;
    REQUIRE(plan_layout(s, 1ull << 32, &ds) == nullptr);
    CHECK(ds.nregions == 1);
    CHECK(ds.bytes == 64 * 64 * 2);
    s.format = VK_FORMAT_D32_SFLOAT_S8_UINT;
    s.aspects = VK_IMAGE_ASPECT_STENCIL_BIT;  // one aspect only
    REQUIRE(plan_layout(s, 1ull << 32, &ds) == nullptr);
    CHECK(ds.nregions == 1);
    CHECK(ds.bytes == 4096);

    // 12-byte texels: every offset a multiple of 12 and of 4.
    l = plan(VK_FORMAT_R32G32B32_SFLOAT, 3, 1, 2);
    REQUIRE(l.nregions == 2);
    CHECK(l.regions[1].bufferOffset == 36);
    CHECK(l.regions[1].bufferOffset % 12 == 0);
    CHECK(l.regions[1].bufferOffset % 4 == 0);
    // An 8-bit format after an odd size: the next offset is aligned up to 4.
    l = plan(VK_FORMAT_R8_UNORM, 3, 1, 2);
    REQUIRE(l.nregions == 2);
    CHECK(l.regions[1].bufferOffset == 4);
    CHECK(l.bytes == 5);
}

TEST_CASE("xfer: plan_layout refusals") {
    const char* why = nullptr;
    plan(VK_FORMAT_G8_B8R8_2PLANE_420_UNORM, 64, 64, 1, 1, 1ull << 32, &why);
    CHECK(std::string(why) == "format");
    plan(VK_FORMAT_UNDEFINED, 64, 64, 1, 1, 1ull << 32, &why);
    CHECK(std::string(why) == "format");
    plan(VK_FORMAT_R8G8B8A8_UNORM, 64, 64, 1, 1, 64 * 64 * 4 - 1, &why);
    CHECK(std::string(why) == "too_large");
    plan(VK_FORMAT_R8G8B8A8_UNORM, 64, 64, 1, 1, 64 * 64 * 4, &why);
    CHECK(why == nullptr);
    plan(VK_FORMAT_R8G8B8A8_UNORM, 0, 64, 1, 1, 1ull << 32, &why);
    CHECK(std::string(why) == "empty");
    plan(VK_FORMAT_R8G8B8A8_UNORM, 64, 64, 1, 0, 1ull << 32, &why);
    CHECK(std::string(why) == "empty");

    Shape s;
    s.format = VK_FORMAT_R8G8B8A8_UNORM;
    s.extent = {64, 64, 1};
    s.samples = VK_SAMPLE_COUNT_4_BIT;
    CHECK_FALSE(supports(s, 1ull << 32, &why));
    CHECK(std::string(why) == "msaa");
    s.samples = VK_SAMPLE_COUNT_1_BIT;
    s.aspects = VK_IMAGE_ASPECT_DEPTH_BIT;  // a colour format has no depth
    CHECK_FALSE(supports(s, 1ull << 32, &why));
    CHECK(std::string(why) == "format");

    s.format = VK_FORMAT_D32_SFLOAT_S8_UINT;
    s.aspects = 0;
    s.extent = {1u << 30, 1, 1};
    s.mips = 40;  // 40 mips x 2 aspects
    CHECK_FALSE(supports(s, ~0ull, &why));
    CHECK(std::string(why) == "regions");
    s.mips = 16;  // 32 regions: allowed
    CHECK(supports(s, ~0ull, &why));
    CHECK(why == nullptr);
}

TEST_CASE("xfer: memory-type picks") {
    const VkPhysicalDeviceMemoryProperties r = radv(), l = lvp();
    const uint32_t all = ~0u;
    CHECK(pick_export_type(r, all, ExportMem::Cached) == 5);
    CHECK(pick_export_type(r, all, ExportMem::Wc) == 2);
    CHECK(pick_import_type(r, all, HV | HC | HCa) == 5);
    CHECK(pick_import_type(r, 1u << 6, HV | HC | HCa) == 6);
    CHECK(pick_import_type(r, (1u << 2) | (1u << 3), HV | HC | HCa) == 2);  // no equal type: most shared, fewest extra
    CHECK(pick_import_type(r, (1u << 0) | (1u << 2), HV | HC) == 2);
    CHECK(pick_import_type(r, (1u << 3) | (1u << 5), DL | HV | HC) == 3);  // equal wins over a cached one
    // NVIDIA 615 (RTX 5080): a system-memory dma-buf comes as types 0 and 3 (fd properties 0x9); the import into type 0
    // fails, so a write-combined export (type 2) is imported as type 3, never the first allowed type.
    const VkPhysicalDeviceMemoryProperties nv = table({0, DL, HV | HC, HV | HC | HCa, DL | HV | HC});
    CHECK(pick_export_type(nv, all, ExportMem::Cached) == 3);
    CHECK(pick_export_type(nv, all, ExportMem::Wc) == 2);
    CHECK(pick_import_type(nv, 0x9, HV | HC | HCa) == 3);
    CHECK(pick_import_type(nv, 0x9, HV | HC) == 3);
    CHECK(pick_import_type(nv, 0x3, DL) == 1);
    CHECK(pick_import_type(nv, 0x1, HV | HC | HCa) == UINT32_MAX);  // host-visible export, no host-visible import type
    CHECK(pick_import_type(r, 1u << 0, HV | HC) == UINT32_MAX);
    CHECK(pick_hostptr_type(nv, all) == 3);
    CHECK(pick_staging_type(nv, all, true) == 3);   // memcpy producer: cached
    CHECK(pick_staging_type(nv, all, false) == 2);  // memcpy consumer: write-combined
    CHECK(pick_hostptr_type(r, all) == 5);
    CHECK(pick_hostptr_type(r, 1u << 2) == 2);
    CHECK(pick_staging_type(r, all, true) == 5);   // Stage 2a's SB
    CHECK(pick_staging_type(r, all, false) == 2);  // Stage 2a's SA
    for (bool p : {true, false}) CHECK(pick_staging_type(l, all, p) == 0);
    CHECK(pick_export_type(l, all, ExportMem::Cached) == 0);  // pass 2: UMA, every type device-local
    CHECK(pick_export_type(l, all, ExportMem::Wc) == 0);
    CHECK(pick_import_type(l, all, DL | HV | HC | HCa) == 0);
    CHECK(pick_hostptr_type(l, all) == 0);

    // Never PROTECTED or the AMD device-coherent types; empty bits -> none.
    VkPhysicalDeviceMemoryProperties p = table({HV | HC | HCa | VK_MEMORY_PROPERTY_PROTECTED_BIT, HV | HC | VK_MEMORY_PROPERTY_DEVICE_COHERENT_BIT_AMD, HV | HC});
    CHECK(pick_export_type(p, all, ExportMem::Cached) == 2);
    CHECK(pick_hostptr_type(p, all) == 2);
    CHECK(pick_import_type(p, all, HV | HC | HCa | VK_MEMORY_PROPERTY_PROTECTED_BIT) == 2);
    CHECK(pick_export_type(r, 0, ExportMem::Cached) == UINT32_MAX);
    CHECK(pick_import_type(r, 0, HV) == UINT32_MAX);
    CHECK(pick_hostptr_type(r, 0) == UINT32_MAX);
    CHECK(pick_staging_type(r, 0, true) == UINT32_MAX);
    CHECK(pick_hostptr_type(r, 1u << 0) == UINT32_MAX);  // device-local only
}

// The mirror host rung's dmabuf import before the one rule: the preferred index when equal, else the first equal type.
uint32_t old_mirror_rule(const VkPhysicalDeviceMemoryProperties& mp, uint32_t bits, uint32_t idx, VkMemoryPropertyFlags want) {
    if (idx < mp.memoryTypeCount && ((bits >> idx) & 1u) && mp.memoryTypes[idx].propertyFlags == want) return idx;
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i)
        if (((bits >> i) & 1u) && mp.memoryTypes[i].propertyFlags == want) return i;
    return UINT32_MAX;
}

TEST_CASE("xfer: the mirror host rung's import uses the same rule, RADV unchanged") {
    // RADV (RX 9070 XT) and lavapipe: wherever the old exact-match rule found a type, the one rule gives the same type,
    // for every preferred index, every exporter type and every subset of import bits.
    for (const VkPhysicalDeviceMemoryProperties& mp : {radv(), lvp()}) {
        const uint32_t n = mp.memoryTypeCount;
        for (uint32_t bits = 1; bits < (1u << n); ++bits)
            for (uint32_t t = 0; t < n; ++t)
                for (uint32_t prefer = 0; prefer <= n; ++prefer) {
                    const VkMemoryPropertyFlags want = mp.memoryTypes[t].propertyFlags;
                    const uint32_t before = old_mirror_rule(mp, bits, prefer, want);
                    const uint32_t now = pick_import_type(mp, bits, want, prefer);
                    if (before != UINT32_MAX) CHECK(now == before);
                    if (now != UINT32_MAX && (want & HV)) CHECK((mp.memoryTypes[now].propertyFlags & HV) != 0);
                }
    }
    // A same-device RADV dma-buf from GTT write-combined memory (type 2): bits as RADV reports them for GTT (2, 5, 6).
    const VkPhysicalDeviceMemoryProperties r = radv();
    CHECK(pick_import_type(r, (1u << 2) | (1u << 5) | (1u << 6), HV | HC, 2) == 2);
    CHECK(pick_import_type(r, (1u << 2) | (1u << 5) | (1u << 6), HV | HC | HCa, 6) == 6);  // preferred equal index kept
    // NVIDIA 615 (RTX 5080): bits 0x9 for a system-memory dma-buf. The old rule found no equal type for a write-combined
    // export (dmabuf_import_failed for every shared allocation); the one rule takes type 3 and never type 0.
    const VkPhysicalDeviceMemoryProperties nv = table({0, DL, HV | HC, HV | HC | HCa, DL | HV | HC});
    CHECK(old_mirror_rule(nv, 0x9, 2, HV | HC) == UINT32_MAX);
    CHECK(pick_import_type(nv, 0x9, HV | HC, 2) == 3);
    CHECK(pick_import_type(nv, 0x9, HV | HC | HCa, 3) == 3);
    CHECK(pick_import_type(nv, 0x9, HV | HC, 0) == 3);
    CHECK(pick_import_type(nv, 0x1, HV | HC, 0) == UINT32_MAX);  // only type 0 offered: no import at all
    for (uint32_t prefer = 0; prefer < 6; ++prefer)
        for (VkMemoryPropertyFlags want : {HV | HC, HV | HC | HCa, DL | HV | HC}) CHECK(pick_import_type(nv, 0x9, want, prefer) != 0);
}

TEST_CASE("xfer: host-pointer alignment and length") {
    CHECK(host_align(4096, 4096, 4096) == 4096);
    CHECK(host_align(4096, 65536, 4096) == 65536);
    CHECK(host_align(4096, 0, 4096) == 0);
    CHECK(host_align(4096, 12288, 4096) == 0);  // not a power of two
    CHECK(host_align(4096, 4u << 20, 4096) == 0);
    CHECK(host_align(16384, 4096, 4096) == 16384);  // the page wins
    CHECK(host_len(120000, 120000, 120000, 4096) == 122880);
    CHECK(host_len(120000, 131072, 120000, 4096) == 131072);  // a requirement larger than the bytes wins
    CHECK(host_len(8844, 8848, 8844, 4096) == 12288);
}

TEST_CASE("xfer: slot states and the ownership plan") {
    SlotOwn o;
    OwnPlan p = own_plan(Rung::Dmabuf, o, true);  // first produce: no acquire
    CHECK_FALSE(p.acquire);
    CHECK(p.release);
    p = own_plan(Rung::Hostptr, o, false);  // consume: acquire and release
    CHECK(p.acquire);
    CHECK(p.release);
    o.p_released = true;
    p = own_plan(Rung::Dmabuf, o, true);  // second produce: acquire, release
    CHECK(p.acquire);
    CHECK(p.release);
    p = own_plan(Rung::Memcpy, o, true);
    CHECK_FALSE(p.acquire);
    CHECK_FALSE(p.release);
    p = own_plan(Rung::Memcpy, o, false);
    CHECK_FALSE(p.acquire);
    CHECK_FALSE(p.release);

    SlotState s = SlotState::Free;
    CHECK_FALSE(slot_step(&s, SlotState::Ready, SlotState::Consuming));  // consume a Free slot
    CHECK(s == SlotState::Free);
    CHECK(slot_step(&s, SlotState::Free, SlotState::Producing));
    CHECK_FALSE(slot_step(&s, SlotState::Consuming, SlotState::Free));  // release a Producing slot
    CHECK(slot_step(&s, SlotState::Producing, SlotState::Ready));
    CHECK_FALSE(slot_step(&s, SlotState::Free, SlotState::Producing));  // produce a Ready slot
    CHECK(slot_step(&s, SlotState::Ready, SlotState::Consuming));
    CHECK(slot_step(&s, SlotState::Consuming, SlotState::Free));
    s = SlotState::Lost;  // terminal: nothing expects Lost
    for (SlotState e : {SlotState::Free, SlotState::Producing, SlotState::Ready, SlotState::Consuming})
        CHECK_FALSE(slot_step(&s, e, SlotState::Free));
    CHECK(s == SlotState::Lost);
    CHECK(std::string(to_string(SlotState::Consuming)) == "consuming");
}

TEST_CASE("xfer: destroy busy sides (critique 5)") {
    // A slot aborted with A busy keeps B destroyable.
    CHECK(side_busy(kBusyNone, kBusyA, 0));
    CHECK_FALSE(side_busy(kBusyNone, kBusyA, 1));
    CHECK(side_busy(kBusyB, kBusyNone, 1));
    CHECK_FALSE(side_busy(kBusyB, kBusyNone, 0));
    CHECK_FALSE(side_busy(kBusyNone, kBusyNone, 0));
    CHECK(side_busy(kBusyA, kBusyB, 0));
    CHECK(side_busy(kBusyA, kBusyB, 1));
}

TEST_CASE("xfer: fallback rules (critique 1 and 2)") {
    // Shape refusals, host memory and B out of use never demote: they fail the same on every rung.
    CHECK_FALSE(step_demotes("shape:msaa"));
    CHECK_FALSE(step_demotes("shape:too_large"));
    CHECK_FALSE(step_demotes("host_memory"));
    CHECK_FALSE(step_demotes("b_out_of_use"));
    CHECK_FALSE(step_demotes("b_budget"));  // chaos exec: B degraded by its budget
    CHECK_FALSE(step_demotes(nullptr));
    for (const char* st : {"p_memory", "export_fd", "fd_props", "c_import", "mmap", "host_props", "p_import", "test_fail", "c_memory_type"})
        CHECK(step_demotes(st));
    // A demotion lands on a lower rung only when its self-test passed.
    const auto dm = static_cast<uint8_t>(1u << idx(Rung::Dmabuf)), hp = static_cast<uint8_t>(1u << idx(Rung::Hostptr));
    CHECK(next_rung(Rung::Dmabuf, dm | hp) == Rung::Hostptr);
    CHECK(next_rung(Rung::Dmabuf, dm) == Rung::Memcpy);  // hostptr never passed: straight to memcpy
    CHECK(next_rung(Rung::Hostptr, dm | hp) == Rung::Memcpy);
    CHECK(next_rung(Rung::Memcpy, 0xff) == Rung::Memcpy);
}

TEST_CASE("xfer: plan_layout of a subset of levels and layers (ruling 65)") {
    Shape s;
    s.format = VK_FORMAT_R16G16B16A16_SFLOAT;
    s.extent = {1920, 1080, 1};
    s.mips = 11;
    s.layers = 1;
    Layout all, one;
    REQUIRE(plan_layout(s, ~VkDeviceSize{0}, &all) == nullptr);
    s.mip_mask = 1u;  // the base level only
    REQUIRE(plan_layout(s, ~VkDeviceSize{0}, &one) == nullptr);
    CHECK(one.nregions == 1);
    CHECK(one.regions[0].imageSubresource.mipLevel == 0);
    CHECK(one.bytes == 1920ull * 1080 * 8);
    CHECK(one.bytes < all.bytes);
    s.mip_mask = 1u << 10;  // the last level only (1x1)
    REQUIRE(plan_layout(s, ~VkDeviceSize{0}, &one) == nullptr);
    CHECK(one.nregions == 1);
    CHECK(one.regions[0].imageSubresource.mipLevel == 10);
    CHECK(one.regions[0].bufferOffset == 0);
    CHECK(one.regions[0].imageExtent.width == 1);
    CHECK(one.bytes == 8);
    s.mip_mask = 0x5u;  // levels 0 and 2, packed one after the other
    REQUIRE(plan_layout(s, ~VkDeviceSize{0}, &one) == nullptr);
    CHECK(one.nregions == 2);
    CHECK(one.regions[1].imageSubresource.mipLevel == 2);
    CHECK(one.regions[1].bufferOffset == 1920ull * 1080 * 8);
    s.mip_mask = 1u << 11;  // a level the image does not have
    CHECK(std::string(plan_layout(s, ~VkDeviceSize{0}, &one)) == "subset");
    s.mip_mask = 0;
    s.layers = 6;
    s.layer_base = 2, s.layer_count = 2;
    REQUIRE(plan_layout(s, ~VkDeviceSize{0}, &one) == nullptr);
    CHECK(one.regions[0].imageSubresource.baseArrayLayer == 2);
    CHECK(one.regions[0].imageSubresource.layerCount == 2);
    s.layer_base = 5, s.layer_count = 2;
    CHECK(std::string(plan_layout(s, ~VkDeviceSize{0}, &one)) == "subset");
}
