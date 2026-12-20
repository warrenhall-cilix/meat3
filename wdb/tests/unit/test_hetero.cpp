// Chaos exec (docs/CHAOS_EXEC.md): the pure decisions of hetero.h and icd_manifest.h against the real pairs' tables (appendix A).
#include "doctest/doctest.h"

#include <cmath>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include "fixtures/hetero/igpu_owner.h"
#include "fixtures/hetero/limits_owner_expected.h"
#include "fixtures/hetero/pairs.h"
#include "fixtures/hetero/rtx5080.h"
#include "generated/feature_names.h"
#include "generated/hetero_props.h"
#include "layer/mirror/hetero.h"
#include "layer/mirror/icd_manifest.h"

using namespace wdb;
using namespace wdb::mirror;
using namespace wdb::mirror::hetero;

namespace {

std::vector<VkExtensionProperties> load_exts(const char* file) {
    std::vector<VkExtensionProperties> out;
    std::ifstream f(std::string(WDB_HETERO_FIXTURES) + "/" + file);
    std::string name;
    uint32_t rev = 0;
    while (f >> name >> rev) {
        VkExtensionProperties e{};
        std::strncpy(e.extensionName, name.c_str(), VK_MAX_EXTENSION_NAME_SIZE - 1);
        e.specVersion = rev;
        out.push_back(e);
    }
    return out;
}
bool has(const std::vector<VkExtensionProperties>& v, const char* n) {
    for (const auto& e : v)
        if (!std::strcmp(e.extensionName, n)) return true;
    return false;
}

}  // namespace

TEST_CASE("hetero H5: memory-type maps of the real pairs") {
    const MemTypeMap o = map_memory_types(fx::mem_rtx5080(), fx::mem_igpu());
    CHECK(o.count_a == 5);
    CHECK(o.b[0] == kNone);
    CHECK(o.how[0] == MapHow::None);
    CHECK(o.b[1] == 0);
    CHECK(o.b[2] == 2);
    CHECK(o.b[3] == 5);
    CHECK(o.b[4] == 3);
    for (int i = 1; i < 5; ++i) CHECK(o.how[i] == MapHow::Equal);

    const MemTypeMap l = map_memory_types(fx::mem_rx9070xt(), fx::mem_igpu());
    const uint32_t want_l[] = {0, 0, 2, 3, 3, 5, 5};
    for (int i = 0; i < 7; ++i) CHECK(l.b[i] == want_l[i]);

    const MemTypeMap r = map_memory_types(fx::mem_igpu(), fx::mem_rtx5080());
    const uint32_t want_r[] = {1, 1, 2, 4, 4, 3, 3};
    for (int i = 0; i < 7; ++i) CHECK(r.b[i] == want_r[i]);
    for (int i = 7; i < 11; ++i) CHECK(r.b[i] == kNone);  // AMD device-coherent flags are class bits

    const MemTypeMap s = map_memory_types({{0x3, 0}}, {{0x7, 0}});  // DL|HV -> DL|HV|HC
    CHECK(s.b[0] == 0);
    CHECK(s.how[0] == MapHow::Class);
    const MemTypeMap n = map_memory_types({{0x6, 0}}, {{0xe, 0}, {0x46, 0}});  // HV|HC -> HV|HC|HCACHED, HV|HC|DEVICE_COHERENT_AMD
    CHECK(n.b[0] == kNone);
    const MemTypeMap t = map_memory_types({{0xf, 0}}, {{0x6, 0}, {0xf, 0}});  // the twin's decoy first
    CHECK(t.b[0] == 1);
    CHECK(t.how[0] == MapHow::Equal);
}

TEST_CASE("hetero H6: queue maps, slots and B's queue infos") {
    const QueueMap o = map_queue_families(fx::q_rtx5080(), fx::q_igpu());
    for (int i = 0; i < 6; ++i) CHECK(o.b_family[i] == 0);  // lowest index wins: B family 0 has G|C|T
    const QueueMap l = map_queue_families(fx::q_rx9070xt(), fx::q_igpu());
    CHECK(l.b_family[0] == 0);
    CHECK(l.b_family[1] == 0);
    CHECK(l.b_family[2] == kNone);
    CHECK(l.b_family[3] == kNone);
    CHECK(l.b_family[4] == 0);  // sparse-only: B's lowest SPARSE_BINDING family (vkd3d-proton's semaphore-only submits, the tester's pair)
    const QueueMap r = map_queue_families(fx::q_igpu(), fx::q_rtx5080());
    CHECK(r.b_family[0] == 0);
    CHECK(r.b_family[1] == 0);
    CHECK(r.b_family[2] == kNone);
    const QueueMap sb = map_queue_families({fx::q(fx::SB, 1, 0)}, {fx::q(fx::G | fx::C, 1), fx::q(fx::T | fx::SB, 1)});
    CHECK(sb.b_family[0] == 1);  // sparse-only needs SPARSE_BINDING on B
    CHECK(map_queue_families({fx::q(fx::SB, 1, 0)}, {fx::q(fx::G | fx::C, 1)}).b_family[0] == kNone);
    CHECK(map_queue_families({fx::q(fx::VD, 1, 0)}, {fx::q(fx::G | fx::C | fx::T | fx::SB, 1)}).b_family[0] == kNone);
    const QueueMap s = map_queue_families({fx::q(fx::T, 1)}, {fx::q(fx::G | fx::C, 1)});
    CHECK(s.b_family[0] == 0);  // transfer implied by G / C

    // Granularity and timestamps (critique 9)
    QFam a{fx::T, 1, {1, 1, 1}, 64};
    QFam coarse{fx::T, 1, {8, 8, 8}, 64};
    QFam fine{fx::G | fx::C | fx::T, 1, {1, 1, 1}, 64};
    QFam no_ts{fx::T, 1, {1, 1, 1}, 0};
    CHECK(map_queue_families({a}, {coarse}).b_family[0] == kNone);
    CHECK(map_queue_families({a}, {coarse, fine}).b_family[0] == 1);
    CHECK(map_queue_families({a}, {no_ts}).b_family[0] == kNone);
    CHECK(granularity_ok({0, 0, 0}, {0, 0, 0}));
    CHECK_FALSE(granularity_ok({0, 0, 0}, {1, 1, 1}));
    CHECK_FALSE(granularity_ok({1, 1, 1}, {0, 0, 0}));

    const QSlot sl = map_queue(o, fx::q_igpu(), 0, 15);
    CHECK(sl.family == 0);
    CHECK(sl.index == 0);
    CHECK(map_queue(l, fx::q_igpu(), 2, 0).family == kNone);

    // wdb_smoke on the 5080: {0, 2 queues}, {2, 1 queue}
    const float p2[2] = {1.0f, 1.0f}, p1[1] = {1.0f};
    VkDeviceQueueCreateInfo app[2] = {{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, 0, 2, p2},
                                      {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, 2, 1, p1}};
    BQueueInfo out[4];
    REQUIRE(plan_b_queue_infos(app, 2, o, fx::q_igpu(), out, 4) == 1);
    CHECK(out[0].family == 0);
    CHECK(out[0].count == 1);
    CHECK(out[0].prio[0] == doctest::Approx(1.0f));
    VkDeviceQueueCreateInfo tester[2] = {{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, 0, 1, p1},
                                       {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, 1, 1, p1}};
    REQUIRE(plan_b_queue_infos(tester, 2, l, fx::q_igpu(), out, 4) == 1);
    CHECK(out[0].count == 1);
    const float pp[2] = {0.5f, 1.0f};
    VkDeviceQueueCreateInfo prio[1] = {{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, 0, 2, pp}};
    REQUIRE(plan_b_queue_infos(prio, 1, o, fx::q_igpu(), out, 4) == 1);
    CHECK(out[0].prio[0] == doctest::Approx(1.0f));
    VkDeviceQueueCreateInfo prot[1] = {{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, VK_DEVICE_QUEUE_CREATE_PROTECTED_BIT, 0, 1, p1}};
    CHECK(plan_b_queue_infos(prot, 1, o, fx::q_igpu(), out, 4) == 0);
}

TEST_CASE("hetero H6: barrier families and sharing lists") {
    const QueueMap o = map_queue_families(fx::q_rtx5080(), fx::q_igpu());
    const uint32_t I = VK_QUEUE_FAMILY_IGNORED, E = VK_QUEUE_FAMILY_EXTERNAL, F = VK_QUEUE_FAMILY_FOREIGN_EXT;
    BarrierRewrite r = rewrite_barrier_families(2, 0, 2, o);
    CHECK(r.src == I);
    CHECK(r.dst == I);
    CHECK(r.keep_transition);
    r = rewrite_barrier_families(2, 0, 0, o);
    CHECK(r.src == I);
    CHECK(r.dst == I);
    CHECK_FALSE(r.keep_transition);
    r = rewrite_barrier_families(0, E, 0, o);
    CHECK(r.src == 0);
    CHECK(r.dst == E);
    CHECK(r.keep_transition);
    r = rewrite_barrier_families(I, I, 0, o);
    CHECK(r.src == I);
    CHECK(r.dst == I);
    r = rewrite_barrier_families(0, 0, 0, o);
    CHECK(r.src == 0);
    CHECK(r.dst == 0);
    CHECK(r.keep_transition);
    QueueMap twin;
    twin.count_a = 1;
    twin.b_family[0] = 1;
    r = rewrite_barrier_families(0, F, 0, twin);
    CHECK(r.src == 1);
    CHECK(r.dst == F);
    QueueMap two;
    two.count_a = 2;
    two.b_family[0] = 0;
    two.b_family[1] = 1;
    r = rewrite_barrier_families(1, 0, 1, two);
    CHECK(r.src == 1);
    CHECK(r.dst == 0);
    CHECK(r.keep_transition);

    uint32_t out[8];
    const uint32_t f02[2] = {0, 2};
    Sharing s = map_sharing(VK_SHARING_MODE_CONCURRENT, f02, 2, o, out, 8);
    CHECK(s.mode == VK_SHARING_MODE_EXCLUSIVE);
    CHECK(s.n == 0);
    const uint32_t f01[2] = {0, 1};
    s = map_sharing(VK_SHARING_MODE_CONCURRENT, f01, 2, two, out, 8);
    CHECK(s.mode == VK_SHARING_MODE_CONCURRENT);
    REQUIRE(s.n == 2);
    CHECK(out[0] == 0);
    CHECK(out[1] == 1);
    const uint32_t f03[2] = {0, 3};
    CHECK(map_sharing(VK_SHARING_MODE_CONCURRENT, f03, 2, two, out, 8).mode == VK_SHARING_MODE_EXCLUSIVE);
}

TEST_CASE("hetero H4: merged requirements and dedicated sizes") {
    const MemTypeMap m = map_memory_types(fx::mem_rtx5080(), fx::mem_igpu());
    MergedReqs r = merge_reqs({0x10000, 0x100, 0x1f}, {0x11000, 0x1000, 0x7ff}, m);
    CHECK(r.out.size == 0x11000);
    CHECK(r.out.alignment == 0x1000);
    CHECK(r.out.bits == 0x1e);
    CHECK(r.differ);
    CHECK_FALSE(r.b_unmapped);
    CHECK(restrict_type_bits(0x1e, 0x0b, m) == 0x12);
    r = merge_reqs({0x100, 0x100, 0x04}, {0x100, 0x100, 0x01}, m);
    CHECK(r.b_unmapped);
    CHECK(r.out.bits == 0x04);
    r = merge_reqs({0x100, 0x100, 0x02}, {0x100, 0x100, 0x01}, m);
    CHECK_FALSE(r.differ);
    CHECK(r.out.size == 0x100);
    Reqs da{0x100, 0x100, 0x2, false, false}, db{0x100, 0x100, 0x1, true, true};
    r = merge_reqs(da, db, m);
    CHECK(r.out.prefers_dedicated);
    CHECK(r.out.requires_dedicated);
    const MemTypeMap l = map_memory_types(fx::mem_rx9070xt(), fx::mem_igpu());
    CHECK(merge_reqs({0x100, 0x100, 0x7f}, {0x100, 0x100, 0x7ff}, l).out.bits == 0x7f);

    DedicatedPlan p = merge_dedicated(0x11000, 0x10000, 0x11000, false, false);
    CHECK_FALSE(p.keep[0]);
    CHECK(p.size[0] == 0x11000);
    CHECK(p.keep[1]);
    CHECK(p.size[1] == 0x11000);
    p = merge_dedicated(0x11000, 0x10000, 0x11000, true, false);
    CHECK(p.keep[0]);
    CHECK(p.size[0] == 0x10000);
}

TEST_CASE("hetero check.defects b: A requires a dedicated allocation smaller than B's") {
    const MemTypeMap m = map_memory_types(fx::mem_rtx5080(), fx::mem_igpu());
    // NVIDIA requires dedicated at 0x10000, RADV wants 0x11000: the application is shown A's size, never more than A will hold
    Reqs a{0x10000, 0x100, 0x1f, true, true}, b{0x11000, 0x1000, 0x7ff, false, false};
    MergedReqs r = merge_reqs(a, b, m);
    CHECK(r.out.size == 0x10000);
    CHECK(r.out.requires_dedicated);
    CHECK(r.out.alignment == 0x1000);
    // the application allocates what it was shown: A its own size (valid: dedicated == its requirement); B its own larger size,
    // dedicated (valid on B, covers every range of the application's), whether B requires it or not
    DedicatedPlan p = merge_dedicated(r.out.size, a.size, b.size, a.requires_dedicated, b.requires_dedicated);
    CHECK(p.keep[0]);
    CHECK(p.size[0] == 0x10000);
    CHECK(p.keep[1]);
    CHECK(p.size[1] == 0x11000);
    p = merge_dedicated(r.out.size, a.size, b.size, true, true);
    CHECK(p.size[1] == 0x11000);
    // A does not require it: the larger size is shown; A drops the dedicated info and allocates it plainly (never less than shown)
    a.requires_dedicated = false;
    r = merge_reqs(a, b, m);
    CHECK(r.out.size == 0x11000);
    p = merge_dedicated(r.out.size, a.size, b.size, false, false);
    CHECK_FALSE(p.keep[0]);
    CHECK(p.size[0] == 0x11000);
    // B requires a smaller size than the application's: B gets its own size and the caller degrades it (chaos_dedicated_size)
    p = merge_dedicated(0x11000, 0x11000, 0x10000, false, true);
    CHECK(p.size[0] == 0x11000);
    CHECK(p.size[1] == 0x10000);
    // in every case A holds at least what the application was shown
    for (bool ra : {false, true})
        for (bool rb : {false, true})
            for (uint64_t as : {uint64_t{0x10000}, uint64_t{0x11000}})
                for (uint64_t bs : {uint64_t{0x10000}, uint64_t{0x11000}}) {
                    const MergedReqs mr = merge_reqs(Reqs{as, 0x100, 0x1f, ra, ra}, Reqs{bs, 0x100, 0x7ff, rb, rb}, m);
                    const DedicatedPlan dp = merge_dedicated(mr.out.size, as, bs, ra, rb);
                    CHECK(dp.size[0] >= mr.out.size);
                    if (dp.keep[0]) CHECK(dp.size[0] == as);  // a dedicated allocation is exactly A's own size
                }
}

TEST_CASE("hetero check.defects a: WDB_MIRROR_STRICT never fails the application for the test's B") {
    CHECK_FALSE(strict_fails(false, false, false, "device_b:x"));
    CHECK(strict_fails(true, false, false, "device_b:x"));  // outside chaos: as always
    CHECK(strict_fails(true, true, false, "bring_up:no_icd"));  // chaos mode with an identical B: as always
    CHECK_FALSE(strict_fails(true, true, false, "chaos_no_b"));
    CHECK_FALSE(strict_fails(true, true, false, "chaos_unmappable"));
    CHECK_FALSE(strict_fails(true, true, true, "device_b:create_device vk=VK_ERROR_OUT_OF_DEVICE_MEMORY"));
    CHECK_FALSE(strict_fails(true, true, true, "chaos_unmappable: no B queue for the application's queues"));
    CHECK(strict_fails(true, false, false, "chaos_no_b"));  // the reason alone does not decide: chaos must be on
}

TEST_CASE("hetero check.defects c: an extension B lacks is dropped for B only") {
    AppExtRoute r = route_app_ext(true, true, false);
    CHECK(r.a);
    CHECK_FALSE(r.b);
    CHECK(std::string(r.why) == "chaos_not_on_b");
    r = route_app_ext(true, true, true);
    CHECK(r.a);
    CHECK(r.b);
    CHECK(r.why == nullptr);
    r = route_app_ext(true, false, false);  // no pair: both, as before
    CHECK(r.a);
    CHECK(r.b);
    r = route_app_ext(false, true, true);  // hidden by the mirror: neither
    CHECK_FALSE(r.a);
    CHECK_FALSE(r.b);
    CHECK(std::string(r.why) == "hidden_in_mirror_mode");
}

TEST_CASE("hetero check.defects d: under an owner route the shared-queue wait is checked before A's half") {
    CHECK(shared_wait_check_at(true) == SharedWaitCheck::BeforeA);
    CHECK(shared_wait_check_at(false) == SharedWaitCheck::BeforeB);
}

TEST_CASE("hetero 3.7: B's type for an import of host memory") {
    // owner's iGPU (appendix A.1); RADV allows only type 5 (HV|HC|HCACHED) for a host pointer (measured: bits 0x20)
    const VkMemoryPropertyFlags ig[11] = {0x1, 0x1, 0x6, 0x7, 0x7, 0xe, 0xe, 0xc1, 0xc6, 0xc7, 0xce};
    CHECK(pick_import_type_b(ig, 11, 0x20, 2, 0x6) == 5);  // upload (A2 -> B2 HV|HC): the cached coherent type
    CHECK(pick_import_type_b(ig, 11, 0x24, 2, 0x6) == 2);  // the mapped type when the import allows it
    CHECK(pick_import_type_b(ig, 11, 0x60, 5, 0xe) == 5);  // readback: exact
    CHECK(pick_import_type_b(ig, 11, 0x40, 5, 0xe) == 6);  // exact, another index
    CHECK(pick_import_type_b(ig, 11, 0x20, 3, 0x7) == 5);  // DL|HV|HC: DEVICE_LOCAL may go (system memory)
    CHECK(pick_import_type_b(ig, 11, 0x100, 2, 0x6) == kNone);  // AMD device-coherent bits are never added
    CHECK(pick_import_type_b(ig, 11, 0x03, 2, 0x6) == kNone);   // nothing host visible
    CHECK(pick_import_type_b(ig, 11, 0x20, 0, 0x1) == kNone);   // a device-local-only want never takes a host type
    const VkMemoryPropertyFlags nc[2] = {0xa, 0x6};  // HV|HCACHED (not coherent) is never taken for a coherent want
    CHECK(pick_import_type_b(nc, 2, 0x1, 1, 0x6) == kNone);
    CHECK(pick_import_type_b(nc, 2, 0x3, 0, 0x6) == 1);
}

TEST_CASE("hetero 3.5.1: LINEAR layouts of A and B") {
    // one 2D 256x256 RGBA8 mip: the same pitch on both is equal; a pitch aligned differently (NVIDIA-style 256 vs a wider one) is not
    VkSubresourceLayout a[2] = {{0, 0x40000, 1024, 0, 0}, {0x40000, 0x10000, 512, 0, 0}};
    VkSubresourceLayout b[2] = {{0, 0x40000, 1024, 0, 0}, {0x40000, 0x10000, 512, 0, 0}};
    CHECK(linear_layouts_equal(a, b, 2));
    b[1].size = 0x20000;  // size alone does not move a texel
    CHECK(linear_layouts_equal(a, b, 2));
    b[1].rowPitch = 768;
    CHECK_FALSE(linear_layouts_equal(a, b, 2));
    CHECK(linear_layouts_equal(a, b, 1));  // only the first n are compared
    b[1].rowPitch = 512;
    b[0].offset = 0x100;
    CHECK_FALSE(linear_layouts_equal(a, b, 2));
    b[0].offset = 0;
    // undefined pitches (a non-array 2D image): whatever the drivers wrote, they are zeroed before the compare
    a[0].arrayPitch = 0x40000;
    b[0].arrayPitch = 0xdeadbeef;
    a[0].depthPitch = 7;
    b[0].depthPitch = 9;
    CHECK_FALSE(linear_layouts_equal(a, b, 1));
    normalise_linear_layout(&a[0], 1, VK_IMAGE_TYPE_2D);
    normalise_linear_layout(&b[0], 1, VK_IMAGE_TYPE_2D);
    CHECK(linear_layouts_equal(a, b, 1));
    // an array keeps arrayPitch, a 3D image keeps depthPitch
    a[0].arrayPitch = 0x40000;
    b[0].arrayPitch = 0x41000;
    normalise_linear_layout(&a[0], 4, VK_IMAGE_TYPE_2D);
    normalise_linear_layout(&b[0], 4, VK_IMAGE_TYPE_2D);
    CHECK_FALSE(linear_layouts_equal(a, b, 1));
    VkSubresourceLayout c = {0, 0, 256, 0, 0x4000}, d = {0, 0, 256, 0, 0x8000};
    normalise_linear_layout(&c, 1, VK_IMAGE_TYPE_3D);
    normalise_linear_layout(&d, 1, VK_IMAGE_TYPE_3D);
    CHECK_FALSE(linear_layouts_equal(&c, &d, 1));
    CHECK(linear_layouts_equal(&c, &d, 0));
}

TEST_CASE("hetero H3: extension intersection (owner's pair)") {
    const auto a = load_exts("ext-rtx5080.txt");
    const auto b = load_exts("ext-igpu.txt");
    REQUIRE(a.size() == 291);
    REQUIRE(b.size() == 245);
    // pair.hide: the mirror's hidden set is the test's stand-in list (the generated policy is not linked here) plus I11's three
    HideSet hide = make_hide_set({"VK_EXT_external_memory_host", "VK_KHR_fragment_shading_rate", "VK_EXT_sample_locations",
                                  "VK_KHR_cooperative_matrix", "VK_AMD_shader_core_properties", "VK_AMD_shader_core_properties2"});
    const auto x = intersect_exts(a, b, hide);
    CHECK_FALSE(has(x, "VK_EXT_pageable_device_local_memory"));
    CHECK_FALSE(has(x, "VK_KHR_cooperative_matrix"));
    CHECK_FALSE(has(x, "VK_KHR_unified_image_layouts"));
    CHECK_FALSE(has(x, "VK_KHR_fragment_shading_rate"));
    CHECK_FALSE(has(x, "VK_EXT_sample_locations"));
    CHECK_FALSE(has(x, "VK_EXT_external_memory_host"));  // LAYER_INTERNAL (critique 8)
    CHECK(has(x, "VK_EXT_memory_priority"));
    CHECK(has(x, "VK_EXT_custom_border_color"));
    CHECK(has(x, "VK_KHR_maintenance7"));
    CHECK_FALSE(has(x, "VK_AMD_shader_core_properties"));  // B only
    for (const auto& e : x) CHECK(has(b, e.extensionName));
}

TEST_CASE("hetero H3: features AND") {
    const gen::FeatureStructInfo* fi = gen::find_feature_struct(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES);
    REQUIRE(fi);
    VkPhysicalDeviceVulkan12Features a{}, b{};
    a.bufferDeviceAddress = b.bufferDeviceAddress = VK_TRUE;
    a.bufferDeviceAddressMultiDevice = VK_TRUE;
    a.vulkanMemoryModelAvailabilityVisibilityChains = VK_TRUE;
    a.timelineSemaphore = b.timelineSemaphore = VK_TRUE;
    CHECK(and_features(*fi, &a, &b) == 2);
    CHECK(a.bufferDeviceAddress);
    CHECK(a.timelineSemaphore);
    CHECK_FALSE(a.bufferDeviceAddressMultiDevice);
    CHECK_FALSE(a.vulkanMemoryModelAvailabilityVisibilityChains);
    CHECK(and_features(*fi, &a, nullptr) == 2);
    CHECK_FALSE(a.bufferDeviceAddress);
}

TEST_CASE("hetero H3: limits RTX 5080 x iGPU (all 106 rows of 4.2)") {
    VkPhysicalDeviceLimits a = rtx5080_limits();
    const VkPhysicalDeviceLimits b = igpu_owner_limits();
    const VkPhysicalDeviceLimits want = owner_limits_expected();
    MergeReport rep;
    merge_struct(gen::kLimitsStruct, &a, &b, &rep);
    const gen::MergeStruct& s = gen::kLimitsStruct;
    REQUIRE(s.count == 106);
    for (uint32_t i = 0; i < s.count; ++i) {
        const gen::MergeMember& m = s.members[i];
        CAPTURE(m.name);
        const auto* pa = reinterpret_cast<const uint8_t*>(&a) + m.offset;
        const auto* pw = reinterpret_cast<const uint8_t*>(&want) + m.offset;
        if (m.kind == gen::MergeKind::F32) {
            for (uint32_t k = 0; k < m.count; ++k) {
                float fa, fw;
                std::memcpy(&fa, pa + 4 * k, 4);
                std::memcpy(&fw, pw + 4 * k, 4);
                CHECK(fa == doctest::Approx(fw).epsilon(0.001));
            }
        } else {
            CHECK(std::memcmp(pa, pw, m.size) == 0);
        }
    }
    CHECK(rep.nonpow2.empty());
    CHECK(rep.changed > 20);
}

TEST_CASE("hetero H3: property structs (owner's pair values of appendix A.3)") {
    const gen::MergeStruct* v11 = gen::find_prop_struct(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES);
    const gen::MergeStruct* v12 = gen::find_prop_struct(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES);
    const gen::MergeStruct* v13 = gen::find_prop_struct(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES);
    REQUIRE(v11);
    REQUIRE(v12);
    REQUIRE(v13);
    VkPhysicalDeviceVulkan11Properties a11{}, b11{};
    a11.subgroupSize = 32;
    b11.subgroupSize = 64;
    a11.pointClippingBehavior = VK_POINT_CLIPPING_BEHAVIOR_USER_CLIP_PLANES_ONLY;
    b11.pointClippingBehavior = VK_POINT_CLIPPING_BEHAVIOR_ALL_CLIP_PLANES;
    a11.maxMemoryAllocationSize = 0xffffffffffffffffull;
    b11.maxMemoryAllocationSize = 0xfffffffcull;
    a11.maxMultiviewViewCount = 32;
    b11.maxMultiviewViewCount = 8;
    a11.maxPerSetDescriptors = 4294967295u;
    b11.maxPerSetDescriptors = 22369621u;
    std::memset(a11.deviceUUID, 1, 16);
    std::memset(b11.deviceUUID, 2, 16);
    MergeReport rep;
    merge_struct(*v11, &a11, &b11, &rep);
    CHECK(a11.subgroupSize == 32);
    CHECK(a11.pointClippingBehavior == VK_POINT_CLIPPING_BEHAVIOR_USER_CLIP_PLANES_ONLY);
    CHECK(a11.maxMemoryAllocationSize == 0xfffffffcull);
    CHECK(a11.maxMultiviewViewCount == 8);
    CHECK(a11.maxPerSetDescriptors == 22369621u);
    CHECK(a11.deviceUUID[0] == 1);

    VkPhysicalDeviceVulkan12Properties a12{}, b12{};
    a12.denormBehaviorIndependence = VK_SHADER_FLOAT_CONTROLS_INDEPENDENCE_ALL;
    b12.denormBehaviorIndependence = VK_SHADER_FLOAT_CONTROLS_INDEPENDENCE_32_BIT_ONLY;
    a12.roundingModeIndependence = VK_SHADER_FLOAT_CONTROLS_INDEPENDENCE_ALL;
    b12.roundingModeIndependence = VK_SHADER_FLOAT_CONTROLS_INDEPENDENCE_32_BIT_ONLY;
    a12.framebufferIntegerColorSampleCounts = 0xf;
    b12.framebufferIntegerColorSampleCounts = 0x1;
    a12.driverID = VK_DRIVER_ID_NVIDIA_PROPRIETARY;
    b12.driverID = VK_DRIVER_ID_MESA_RADV;
    merge_struct(*v12, &a12, &b12, &rep);
    CHECK(a12.denormBehaviorIndependence == VK_SHADER_FLOAT_CONTROLS_INDEPENDENCE_32_BIT_ONLY);
    CHECK(a12.roundingModeIndependence == VK_SHADER_FLOAT_CONTROLS_INDEPENDENCE_32_BIT_ONLY);
    CHECK(a12.framebufferIntegerColorSampleCounts == 0x1);
    CHECK(a12.driverID == VK_DRIVER_ID_NVIDIA_PROPRIETARY);

    VkPhysicalDeviceVulkan13Properties a13{}, b13{};
    a13.minSubgroupSize = 32;
    b13.minSubgroupSize = 32;
    a13.maxSubgroupSize = 32;
    b13.maxSubgroupSize = 64;
    a13.maxComputeWorkgroupSubgroups = 32;
    b13.maxComputeWorkgroupSubgroups = 4294967295u;
    a13.requiredSubgroupSizeStages = 0x3fff;
    b13.requiredSubgroupSizeStages = VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_TASK_BIT_EXT | VK_SHADER_STAGE_MESH_BIT_EXT;
    a13.storageTexelBufferOffsetAlignmentBytes = 0x10;
    b13.storageTexelBufferOffsetAlignmentBytes = 0x4;
    a13.maxInlineUniformBlockSize = 256;
    b13.maxInlineUniformBlockSize = 4194304;
    merge_struct(*v13, &a13, &b13, &rep);
    CHECK(a13.minSubgroupSize == 32);
    CHECK(a13.maxSubgroupSize == 32);
    CHECK(a13.maxComputeWorkgroupSubgroups == 32);
    CHECK(a13.requiredSubgroupSizeStages == b13.requiredSubgroupSizeStages);
    CHECK(a13.storageTexelBufferOffsetAlignmentBytes == 0x10);
    CHECK(a13.maxInlineUniformBlockSize == 256);

    // eq: behavioural booleans name the member instead of making a claim about A (critique 21)
    const gen::MergeStruct* v14 = gen::find_prop_struct(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_PROPERTIES);
    REQUIRE(v14);
    VkPhysicalDeviceVulkan14Properties a14{}, b14{};
    a14.polygonModePointSize = VK_TRUE;
    MergeReport r14;
    merge_struct(*v14, &a14, &b14, &r14);
    CHECK(a14.polygonModePointSize == VK_TRUE);
    REQUIRE(r14.unmerged.size() == 1);
    CHECK(r14.unmerged[0] == "VkPhysicalDeviceVulkan14Properties.polygonModePointSize");

    // the mask rule (critique 7)
    const gen::MergeStruct* mesa = gen::find_prop_struct(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_ALIGNMENT_CONTROL_PROPERTIES_MESA);
    REQUIRE(mesa);
    VkPhysicalDeviceImageAlignmentControlPropertiesMESA ma{}, mb{};
    ma.supportedImageAlignmentMask = 0x1f000;
    mb.supportedImageAlignmentMask = 0x3f000;
    merge_struct(*mesa, &ma, &mb, nullptr);
    CHECK(ma.supportedImageAlignmentMask == 0x1f000);

    // the struct the generator hides
    bool amd = false;
    for (size_t i = 0; i < gen::kHeteroHiddenExtCount; ++i) amd = amd || !std::strcmp(gen::kHeteroHiddenExts[i], "VK_AMD_shader_core_properties");
    CHECK(amd);
}

TEST_CASE("hetero H3: format and image format merges") {
    const VkFormatProperties a{0x1fd80, 0x1ffff, 0x58}, b{0x1c000, 0x0fd80, 0x48};
    const VkFormatProperties m = merge_format(a, b);
    CHECK(m.linearTilingFeatures == (0x1fd80u & 0x1c000u));
    CHECK(m.optimalTilingFeatures == (0x1ffffu & 0x0fd80u));
    CHECK(m.bufferFeatures == 0x48u);
    VkImageFormatProperties out{};
    const VkImageFormatProperties ia{{16384, 16384, 1}, 15, 2048, 15, 1ull << 40}, ib{{16384, 16384, 1}, 15, 8192, 0xf, 1ull << 31};
    CHECK(merge_image_format(VK_SUCCESS, ia, VK_SUCCESS, ib, &out) == VK_SUCCESS);
    CHECK(out.maxArrayLayers == 2048);
    CHECK(out.sampleCounts == 0xf);
    CHECK(out.maxResourceSize == (1ull << 31));
    CHECK(merge_image_format(VK_SUCCESS, ia, VK_ERROR_FORMAT_NOT_SUPPORTED, ib, &out) == VK_ERROR_FORMAT_NOT_SUPPORTED);
    CHECK(merge_image_format(VK_ERROR_FORMAT_NOT_SUPPORTED, ia, VK_SUCCESS, ib, &out) == VK_ERROR_FORMAT_NOT_SUPPORTED);

    LayoutSupport la{true, true, 4294967295u}, lb{true, true, 22369621u};
    LayoutSupport ls = merge_layout_support(la, lb);
    CHECK(ls.supported);
    CHECK(ls.max_var == 22369621u);
    lb.supported = false;
    CHECK_FALSE(merge_layout_support(la, lb).supported);
}

TEST_CASE("hetero 3.3.5: forcing A's subgroup size on B") {
    const VkShaderStageFlags fcm = VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_TASK_BIT_EXT | VK_SHADER_STAGE_MESH_BIT_EXT;
    CHECK(force_subgroup(32, 32, 64, fcm, VK_SHADER_STAGE_COMPUTE_BIT, 0, false));
    CHECK_FALSE(force_subgroup(32, 32, 64, fcm, VK_SHADER_STAGE_VERTEX_BIT, 0, false));
    CHECK_FALSE(force_subgroup(32, 32, 64, fcm, VK_SHADER_STAGE_COMPUTE_BIT, VK_PIPELINE_SHADER_STAGE_CREATE_ALLOW_VARYING_SUBGROUP_SIZE_BIT, false));
    CHECK_FALSE(force_subgroup(32, 32, 64, fcm, VK_SHADER_STAGE_COMPUTE_BIT, 0, true));
    CHECK_FALSE(force_subgroup(32, 64, 64, fcm, VK_SHADER_STAGE_COMPUTE_BIT, 0, false));
}

TEST_CASE("hetero H8: reasons, budget, knob") {
    CHECK(chaos_reason("b_error") == "chaos_b_error");
    CHECK(chaos_reason("chaos_b_budget") == "chaos_b_budget");
    const uint64_t MiB = 1ull << 20;
    CHECK(budget_admit(192 * MiB, 64 * MiB, 256 * MiB));
    CHECK_FALSE(budget_admit(200 * MiB, 64 * MiB, 256 * MiB));
    CHECK_FALSE(budget_admit(UINT64_MAX - 1, 2, 256 * MiB));
    CHECK(budget_admit(UINT64_MAX - 1, 2, 0));
    bool bad = false;
    CHECK(parse_b_max_mb("", &bad) == 256);
    CHECK_FALSE(bad);
    CHECK(parse_b_max_mb("1", &bad) == 1);
    CHECK(parse_b_max_mb("70000", &bad) == 256);
    CHECK(bad);
    CHECK(parse_b_max_mb("x", &bad) == 256);
    CHECK(bad);
}

TEST_CASE("hetero H11: same driver, replay allowed") {
    CHECK_FALSE(same_driver(fx::rtx5080(), fx::igpu_owner()));
    CHECK_FALSE(replay_allowed(fx::rtx5080(), fx::igpu_owner(), true, true));
    CHECK(same_driver(fx::rx9070xt(), fx::igpu_tester()));
    CHECK(replay_allowed(fx::rx9070xt(), fx::igpu_tester(), true, true));
    CHECK_FALSE(replay_allowed(fx::rx9070xt(), fx::igpu_tester(), true, false));
}

TEST_CASE("hetero ruling 42: WDB_TEST_XREPLAY parse") {
    bool bad = true;
    CHECK_FALSE(parse_xreplay("", &bad));
    CHECK_FALSE(bad);
    CHECK_FALSE(parse_xreplay("off", &bad));
    CHECK_FALSE(bad);
    CHECK(parse_xreplay("probe", &bad));
    CHECK_FALSE(bad);
    CHECK_FALSE(parse_xreplay("yes", &bad));
    CHECK(bad);
}

TEST_CASE("hetero ruling 42: who may try cross-driver replay") {
    // The owner's pair (RTX 5080 = A, iGPU on RADV = B), two cards, both report capture/replay: allowed only with the knob.
    CHECK(xreplay_refusal(true, true, fx::rtx5080(), fx::igpu_owner(), true, true) == nullptr);
    CHECK(std::string(xreplay_refusal(false, true, fx::rtx5080(), fx::igpu_owner(), true, true)) == "off");
    // B's driver decides, never A's: NVIDIA as B is refused by name (ruling 32); a non-RADV B too.
    CHECK(std::string(xreplay_refusal(true, true, fx::igpu_owner(), fx::rtx5080(), true, true)) == "b_nvidia");
    auto lvp = fx::igpu_owner();
    lvp.driver_id = VK_DRIVER_ID_MESA_LLVMPIPE;
    lvp.driver_uuid.fill(0x11);
    CHECK(std::string(xreplay_refusal(true, true, fx::rtx5080(), lvp, true, true)) == "b_not_radv");
    auto unk = fx::igpu_owner();
    unk.has_driver = false;
    CHECK(std::string(xreplay_refusal(true, true, fx::rtx5080(), unk, true, true)) == "b_driver_unknown");
    // A same-driver pair replays under H11 (the tester's pair); one physical device is not TwoCard; capture/replay on both.
    CHECK(std::string(xreplay_refusal(true, true, fx::rx9070xt(), fx::igpu_tester(), true, true)) == "same_driver");
    CHECK(std::string(xreplay_refusal(true, false, fx::rtx5080(), fx::igpu_owner(), true, true)) == "not_two_card");
    CHECK(std::string(xreplay_refusal(true, true, fx::rtx5080(), fx::igpu_owner(), true, false)) == "no_capture_replay");
    CHECK(std::string(xreplay_refusal(true, true, fx::rtx5080(), fx::igpu_owner(), false, true)) == "no_capture_replay");
}

TEST_CASE("hetero ruling 42: the probe at device creation") {
    // Qualifying pair, an address-using application, both created with capture/replay: the probe runs.
    XReplayRun r = xreplay_run(true, nullptr, false, true, true);
    CHECK(r.run);
    CHECK(r.skip == nullptr);
    r = xreplay_run(true, nullptr, false, false, true);
    CHECK_FALSE(r.run);
    CHECK(std::string(r.skip) == "app_no_bda");
    r = xreplay_run(true, nullptr, false, true, false);
    CHECK_FALSE(r.run);
    CHECK(std::string(r.skip) == "not_created");
    // The knob off: nothing runs, nothing to log.
    r = xreplay_run(false, "off", false, true, true);
    CHECK_FALSE(r.run);
    CHECK(r.skip == nullptr);
    // The knob on, the pair refused: the pair's reason.
    r = xreplay_run(false, "b_nvidia", false, true, true);
    CHECK_FALSE(r.run);
    CHECK(std::string(r.skip) == "b_nvidia");
    // H11's same-driver replay wins: ruling 42 is not involved.
    r = xreplay_run(false, "same_driver", true, true, true);
    CHECK_FALSE(r.run);
    CHECK(r.skip == nullptr);
}

TEST_CASE("hetero 3.6.7: timeline waits on a shared B queue") {
    CHECK(shared_queue_wait_unsafe(true, 24, 22));
    CHECK_FALSE(shared_queue_wait_unsafe(true, 22, 22));
    CHECK_FALSE(shared_queue_wait_unsafe(false, 24, 22));
    CHECK_FALSE(shared_queue_wait_unsafe(true, 0, 0));
    // batch 0 waits on S=5, batch 1 of the same submit signals S=5: unsafe (its signal does not count yet)
    const TimelineOp w0{7, 5}, s1{7, 5};
    BatchOps b[2] = {{&w0, 1, nullptr, 0}, {nullptr, 0, &s1, 1}};
    uint64_t sem = 0;
    CHECK(submit_waits_unsafe(true, b, 2, [](uint64_t) { return 0ull; }, &sem) == 0);
    CHECK(sem == 7);
    // the other order: batch 0 signals, batch 1 waits: safe
    BatchOps c[2] = {{nullptr, 0, &s1, 1}, {&w0, 1, nullptr, 0}};
    CHECK(submit_waits_unsafe(true, c, 2, [](uint64_t) { return 0ull; }, &sem) == -1);
    CHECK(submit_waits_unsafe(false, b, 2, [](uint64_t) { return 0ull; }, &sem) == -1);
}

TEST_CASE("hetero 3.1: the pair gate") {
    std::string why;
    const MemTypeMap m = map_memory_types(fx::mem_rtx5080(), fx::mem_igpu());
    const QueueMap q = map_queue_families(fx::q_rtx5080(), fx::q_igpu());
    CHECK(pair_usable(fx::mem_rtx5080(), m, fx::q_rtx5080(), q, &why));
    QueueMap none;
    none.count_a = 6;
    CHECK_FALSE(pair_usable(fx::mem_rtx5080(), m, fx::q_rtx5080(), none, &why));
    CHECK(why.find("graphics") != std::string::npos);
    MemTypeMap empty;
    empty.count_a = 5;
    CHECK_FALSE(pair_usable(fx::mem_rtx5080(), empty, fx::q_rtx5080(), q, &why));
}

TEST_CASE("hetero H2: B across drivers") {
    IcdRecord nv{"/usr/lib/libGLX_nvidia.so.0", "", 7, {fx::rtx5080()}};
    IcdRecord radv{"/usr/lib/libvulkan_radeon.so", "", 7, {fx::igpu_owner()}};
    const std::vector<IcdRecord> owner{nv, radv};
    CrossSel s = select_b_cross(owner, 0, fx::rtx5080(), "0000:79:00.0");
    REQUIRE(s.status.ok());
    CHECK(s.icd == 1);
    CHECK(s.device == 0);
    CHECK(s.how == "bdf-other-icd");
    s = select_b_cross(owner, 0, fx::rtx5080(), "");
    CHECK(s.status.code == IcdError::ChaosNoB);
    s = select_b_cross(owner, 0, fx::rtx5080(), "0000:01:00.0");
    CHECK(s.status.code == IcdError::ChaosNoB);
    CHECK(s.status.detail.find("names device A itself") != std::string::npos);
    s = select_b_cross(owner, 0, fx::rtx5080(), "0000:02:00.0");
    CHECK(s.status.code == IcdError::GpuBNotFound);
    CHECK(s.status.detail.find("libGLX_nvidia.so.0: 0000:01:00.0") != std::string::npos);
    CHECK(s.status.detail.find("libvulkan_radeon.so: 0000:79:00.0") != std::string::npos);
    s = select_b_cross(owner, 0, fx::rtx5080(), "79:00");
    CHECK(s.status.code == IcdError::BadGpuBSpec);

    IcdRecord tester{"/usr/lib/libvulkan_radeon.so", "", 7, {fx::rx9070xt(), fx::igpu_tester()}};
    s = select_b_cross({tester}, 0, fx::rx9070xt(), "0000:74:00.0");
    REQUIRE(s.status.ok());
    CHECK(s.icd == 0);
    CHECK(s.device == 1);
    CHECK(s.how == "bdf");
    s = select_b_cross({tester}, 0, fx::rx9070xt(), "");
    REQUIRE(s.status.ok());
    CHECK(s.device == 1);
    CHECK(s.how == "chaos-only");

    DeviceIdentity nopci = fx::igpu_owner();
    nopci.has_pci = false;
    IcdRecord r2{"/usr/lib/libvulkan_radeon.so", "", 7, {nopci}};
    s = select_b_cross({nv, r2}, 0, fx::rtx5080(), "0000:79:00.0");
    CHECK(s.status.code == IcdError::GpuBNotFound);
    CHECK(s.status.detail.find("libvulkan_radeon.so: -") != std::string::npos);
}

TEST_CASE("hetero H2: ICD manifests") {
    CHECK(parse_icd_library_path(R"({"file_format_version":"1.0.1","ICD":{"library_path":"libvulkan_radeon.so","api_version":"1.4.328"}})", "/usr/share/vulkan/icd.d") ==
          "libvulkan_radeon.so");
    CHECK(parse_icd_library_path(R"({"ICD":{"library_path":"./lib.so"}})", "/etc/vulkan/icd.d") == "/etc/vulkan/icd.d/./lib.so");
    CHECK(parse_icd_library_path(R"({"layer":{"name":"VK_LAYER_X","library_path":"libx.so"}})", "/d").empty());

    std::map<std::string, std::string> env{{"VK_DRIVER_FILES", "/a.json:/b.json"}};
    auto getenv_fn = [&](const char* n) -> const char* {
        auto it = env.find(n);
        return it == env.end() ? nullptr : it->second.c_str();
    };
    std::vector<std::string> dirs;
    auto list = [&](const std::string& d) {
        dirs.push_back(d);
        return std::vector<std::string>{};
    };
    CHECK(icd_manifest_paths(getenv_fn, list) == std::vector<std::string>{"/a.json", "/b.json"});
    env = {{"HOME", "/h"}};
    dirs.clear();
    (void)icd_manifest_paths(getenv_fn, list);
    CHECK(dirs == std::vector<std::string>{"/h/.config/vulkan/icd.d", "/etc/xdg/vulkan/icd.d", "/etc/vulkan/icd.d", "/h/.local/share/vulkan/icd.d",
                                           "/usr/local/share/vulkan/icd.d", "/usr/share/vulkan/icd.d"});

    CHECK(manifest_skip_reason("/usr/lib/libvulkan_lvp.so", 0x1002) == "cpu_icd");
    CHECK(manifest_skip_reason("/usr/lib/libvulkan_nouveau.so", 0x1002) == "other_vendor");
    CHECK(manifest_skip_reason("/usr/lib/libvulkan_radeon.so", 0x1002).empty());
    CHECK(manifest_skip_reason("libGLX_nvidia.so.0", 0x1002) == "other_vendor");
    CHECK(manifest_skip_reason("/usr/lib/libvulkan_intel.so", 0).empty());
}

TEST_CASE("hetero 3.10 / 3.6.6: B's proxy and the layer's own B families") {
    VkImageFormatProperties p{};
    p.maxExtent = {16384, 16384, 1};
    p.maxArrayLayers = 2048;
    CHECK(proxy_fits_b(VK_SUCCESS, p, 2560, 1440, 1));
    CHECK_FALSE(proxy_fits_b(VK_ERROR_FORMAT_NOT_SUPPORTED, p, 640, 360, 1));
    p.maxExtent = {2048, 2048, 1};
    CHECK_FALSE(proxy_fits_b(VK_SUCCESS, p, 2560, 1440, 1));
    CHECK(proxy_fits_b(VK_SUCCESS, p, 640, 360, 1));
    p.maxArrayLayers = 1;
    CHECK_FALSE(proxy_fits_b(VK_SUCCESS, p, 640, 360, 2));
    QueueMap m;
    m.count_a = 3;
    m.b_family[0] = 0;
    m.b_family[1] = 0;
    m.b_family[2] = kNone;
    CHECK(b_family_or_same(&m, 1) == 0);
    CHECK(b_family_or_same(&m, 2) == kNone);
    CHECK(b_family_or_same(&m, 7) == kNone);
    CHECK(b_family_or_same(nullptr, 2) == 2);
}
