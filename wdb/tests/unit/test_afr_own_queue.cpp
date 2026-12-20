// AFR Stage 2b P9 (DECISIONS 22): the layer's own present queue on A, its pure decisions (src/layer/mirror/afr_own_queue.h)
// against fake device descriptions: the RX 9070 XT's queue families (background/facts.md section 5), a driver with one family
// (lavapipe, one queue or two), an application that already uses the compute family, a protected info, and a surface that
// refuses presentation from the second family.
#include <doctest/doctest.h>

#include <string>
#include <vector>

#include "layer/mirror/afr_own_queue.h"

using namespace wdb::mirror::afr::ownq;

namespace {

constexpr VkQueueFlags G = VK_QUEUE_GRAPHICS_BIT, C = VK_QUEUE_COMPUTE_BIT, T = VK_QUEUE_TRANSFER_BIT, S = VK_QUEUE_SPARSE_BINDING_BIT;
constexpr VkQueueFlags kVideoDecode = 0x20, kVideoEncode = 0x40;  // VK_QUEUE_VIDEO_{DECODE,ENCODE}_BIT_KHR

// RX 9070 XT, RADV 26.2.4 (A and B identical): 0 GCTS x1, 1 CTS x4, 2 video decode, 3 video encode, 4 sparse only.
const std::vector<Family> kNavi48 = {{G | C | T | S, 1}, {C | T | S, 4}, {kVideoDecode, 1}, {kVideoEncode, 1}, {S, 1}};
const std::vector<Family> kLavapipe1 = {{G | C | T | S, 1}};
const std::vector<Family> kLavapipe2 = {{G | C | T | S, 2}};

const float kPrio[4] = {1.0f, 0.5f, 0.5f, 0.5f};
VkDeviceQueueCreateInfo qi(uint32_t family, uint32_t count, VkDeviceQueueCreateFlags flags = 0) {
    return VkDeviceQueueCreateInfo{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, flags, family, count, kPrio};
}

Choice pick(Knob k, const std::vector<Family>& f, const std::vector<VkDeviceQueueCreateInfo>& app, bool test = false, bool deferred = true,
            Driver d = Driver::Radv) {
    return choose(k, d, deferred, test, f.data(), static_cast<uint32_t>(f.size()), app.data(), static_cast<uint32_t>(app.size()));
}

}  // namespace

TEST_CASE("own queue: knob parsing and names") {
    CHECK(parse_knob("auto") == Knob::Auto);
    CHECK(parse_knob("app") == Knob::App);
    CHECK(parse_knob("own") == Knob::Own);
    CHECK_FALSE(parse_knob("OWN").has_value());
    CHECK_FALSE(parse_knob("").has_value());
    CHECK(std::string(to_string(Knob::Own)) == "own");
    CHECK(std::string(to_string(How::ExtraIndex)) == "extra_index");
    CHECK(std::string(to_string(How::None)) == "-");
}

TEST_CASE("own queue: auto resolves by device A's driver (ruling 46)") {
    const std::vector<VkDeviceQueueCreateInfo> app = {qi(0, 1)};
    CHECK(classify_driver(true, static_cast<uint32_t>(VK_DRIVER_ID_MESA_RADV)) == Driver::Radv);
    CHECK(classify_driver(true, static_cast<uint32_t>(VK_DRIVER_ID_NVIDIA_PROPRIETARY)) == Driver::NvidiaProprietary);
    CHECK(classify_driver(true, static_cast<uint32_t>(VK_DRIVER_ID_AMD_PROPRIETARY)) == Driver::Other);
    CHECK(classify_driver(true, static_cast<uint32_t>(VK_DRIVER_ID_MESA_NVK)) == Driver::Other);
    CHECK(classify_driver(true, static_cast<uint32_t>(VK_DRIVER_ID_MESA_LLVMPIPE)) == Driver::Other);
    CHECK(classify_driver(false, static_cast<uint32_t>(VK_DRIVER_ID_MESA_RADV)) == Driver::Unknown);
    SUBCASE("RADV with a free compute family: own, family 1, and the rule is named") {
        const Choice a = pick(Knob::Auto, kNavi48, app, false, true, Driver::Radv);
        REQUIRE(a.own);
        CHECK(a.family == 1);
        CHECK(a.how == How::NewInfo);
        CHECK(std::string(a.why) == "auto_radv");
        // the knob `own` on the same device reports "ok", not the driver rule
        CHECK(std::string(pick(Knob::Own, kNavi48, app, false, true, Driver::Radv).why) == "ok");
    }
    SUBCASE("NVIDIA proprietary: app, whatever its families") {
        const Choice a = pick(Knob::Auto, kNavi48, app, false, true, Driver::NvidiaProprietary);
        CHECK_FALSE(a.own);
        CHECK(a.how == How::None);
        CHECK(std::string(a.why) == "auto_nvidia_serialised");
        CHECK(a.present_family == 0);
        // the knob `own` still asks for it there (an experiment)
        CHECK(pick(Knob::Own, kNavi48, app, false, true, Driver::NvidiaProprietary).own);
    }
    SUBCASE("an unmeasured or unidentified driver: app") {
        CHECK(std::string(pick(Knob::Auto, kNavi48, app, false, true, Driver::Other).why) == "auto_driver_unmeasured");
        CHECK_FALSE(pick(Knob::Auto, kNavi48, app, false, true, Driver::Other).own);
        CHECK(std::string(pick(Knob::Auto, kNavi48, app, false, true, Driver::Unknown).why) == "auto_driver_unknown");
        CHECK_FALSE(pick(Knob::Auto, kNavi48, app, false, true, Driver::Unknown).own);
    }
    SUBCASE("RADV without a second family: app, no_second_family") {
        const Choice a = pick(Knob::Auto, kLavapipe2, app, false, true, Driver::Radv);
        CHECK_FALSE(a.own);
        CHECK(std::string(a.why) == "no_second_family");
    }
    SUBCASE("RADV, the application already uses the compute family: another of its queues, or its last one shared") {
        const Choice x = pick(Knob::Auto, kNavi48, {qi(0, 1), qi(1, 1)}, false, true, Driver::Radv);
        REQUIRE(x.own);
        CHECK(x.family == 1);
        CHECK(x.how == How::ExtraIndex);
        CHECK(x.index == 1);
        CHECK(std::string(x.why) == "auto_radv");
        const Choice s = pick(Knob::Auto, kNavi48, {qi(0, 1), qi(1, 4)}, false, true, Driver::Radv);
        REQUIRE(s.own);
        CHECK(s.how == How::Shared);
        CHECK(s.index == 3);
    }
    SUBCASE("RADV, no deferred present (depth 0): nothing taken") {
        CHECK(std::string(pick(Knob::Auto, kNavi48, app, false, false, Driver::Radv).why) == "no_deferred_present");
    }
}

TEST_CASE("own queue: auto keeps the queue only when the route does not block (ruling 50 b)") {
    bool keep = false;
    // One physical device: unchanged, whatever the route.
    CHECK(std::string(auto_route_rule(false, true, 1, &keep)) == "auto_radv");
    CHECK(keep);
    CHECK(std::string(auto_route_rule(false, true, -1, &keep)) == "auto_radv");
    CHECK(keep);
    // Two physical devices: a route measured not to block, or memcpy (shares nothing).
    CHECK(std::string(auto_route_rule(true, true, 0, &keep)) == "auto_radv_nonblocking");
    CHECK(keep);
    CHECK(std::string(auto_route_rule(true, false, -1, &keep)) == "auto_radv_nonblocking");
    CHECK(keep);
    CHECK(std::string(auto_route_rule(true, false, 1, &keep)) == "auto_radv_nonblocking");
    CHECK(keep);
    // A shared route that blocks (the RX 9070 XT + iGPU pair's dmabuf), or one not measured: the application's queue.
    CHECK(std::string(auto_route_rule(true, true, 1, &keep)) == "auto_route_blocks");
    CHECK_FALSE(keep);
    CHECK(std::string(auto_route_rule(true, true, -1, &keep)) == "auto_route_unmeasured");
    CHECK_FALSE(keep);
}

TEST_CASE("own queue: the knob app") {
    const std::vector<VkDeviceQueueCreateInfo> app = {qi(0, 1)};
    const Choice b = pick(Knob::App, kNavi48, app);
    CHECK_FALSE(b.own);
    CHECK(std::string(b.why) == "knob");
    CHECK(b.how == How::None);
    CHECK(b.present_family == 0);
}

TEST_CASE("own queue: RX 9070 XT, the game asks for family 0 only: a new info for one queue of family 1") {
    const std::vector<VkDeviceQueueCreateInfo> app = {qi(0, 1)};
    const Choice c = pick(Knob::Own, kNavi48, app);
    REQUIRE(c.own);
    CHECK(std::string(c.why) == "ok");
    CHECK(c.present_family == 0);
    CHECK(c.family == 1);
    CHECK(c.index == 0);
    CHECK(c.how == How::NewInfo);

    VkDeviceQueueCreateInfo out[2];
    float prio[4];
    REQUIRE(edit_queue_infos(app.data(), 1, c, out, prio, 4) == 2);
    CHECK(out[0].queueFamilyIndex == 0);
    CHECK(out[0].queueCount == 1);
    CHECK(out[0].pQueuePriorities == kPrio);  // the application's info is untouched
    CHECK(out[1].sType == VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO);
    CHECK(out[1].queueFamilyIndex == 1);
    CHECK(out[1].queueCount == 1);
    CHECK(out[1].flags == 0);
    CHECK(out[1].pQueuePriorities[0] == 1.0f);
    CHECK(edit_queue_infos(app.data(), 1, c, out, prio, 0) == 0);  // no room for the priority: the caller keeps the app's infos
}

TEST_CASE("own queue: the game already uses the compute family (DXVK / vkd3d-proton async compute)") {
    SUBCASE("two of four queues: the layer takes index 2 in the game's own info") {
        const std::vector<VkDeviceQueueCreateInfo> app = {qi(0, 1), qi(1, 2)};
        const Choice c = pick(Knob::Own, kNavi48, app);
        REQUIRE(c.own);
        CHECK(c.family == 1);
        CHECK(c.how == How::ExtraIndex);
        CHECK(c.index == 2);
        VkDeviceQueueCreateInfo out[3];
        float prio[4] = {};
        REQUIRE(edit_queue_infos(app.data(), 2, c, out, prio, 4) == 2);  // no new info: two of one family would be invalid
        CHECK(out[1].queueFamilyIndex == 1);
        CHECK(out[1].queueCount == 3);
        CHECK(out[1].pQueuePriorities == prio);
        CHECK(prio[0] == kPrio[0]);
        CHECK(prio[1] == kPrio[1]);
        CHECK(prio[2] == 1.0f);
        CHECK(out[0].queueCount == 1);
        CHECK(edit_queue_infos(app.data(), 2, c, out, prio, 2) == 0);  // the family's count does not fit
    }
    SUBCASE("all four queues: the layer shares the game's last one (index 3) under its A-queue mutex") {
        const std::vector<VkDeviceQueueCreateInfo> app = {qi(0, 1), qi(1, 4)};
        const Choice c = pick(Knob::Own, kNavi48, app);
        REQUIRE(c.own);
        CHECK(c.family == 1);
        CHECK(c.how == How::Shared);
        CHECK(c.index == 3);
        VkDeviceQueueCreateInfo out[3];
        float prio[4];
        REQUIRE(edit_queue_infos(app.data(), 2, c, out, prio, 4) == 2);
        CHECK(out[1].queueCount == 4);  // unchanged
        CHECK(out[1].pQueuePriorities == kPrio);
    }
    SUBCASE("the game lists the compute family first: the present family is still its graphics family") {
        const std::vector<VkDeviceQueueCreateInfo> app = {qi(1, 1), qi(0, 1)};
        const Choice c = pick(Knob::Own, kNavi48, app);
        CHECK(c.present_family == 0);
        CHECK(c.family == 1);
        CHECK(c.how == How::ExtraIndex);
        CHECK(c.index == 1);
    }
}

TEST_CASE("own queue: no second family") {
    SUBCASE("lavapipe, one family with one queue") {
        const std::vector<VkDeviceQueueCreateInfo> app = {qi(0, 1)};
        const Choice c = pick(Knob::Own, kLavapipe1, app);
        CHECK_FALSE(c.own);
        CHECK(std::string(c.why) == "no_second_family");
        VkDeviceQueueCreateInfo out[2];
        float prio[1];
        CHECK(edit_queue_infos(app.data(), 1, c, out, prio, 1) == 1);
    }
    SUBCASE("video and sparse-only families do not count") {
        const std::vector<Family> f = {{G | C | T, 1}, {kVideoDecode, 1}, {S, 1}};
        const Choice c = pick(Knob::Own, f, {qi(0, 1)});
        CHECK_FALSE(c.own);
        CHECK(std::string(c.why) == "no_second_family");
    }
    SUBCASE("a family the driver reports with no queue does not count") {
        const std::vector<Family> f = {{G | C | T, 1}, {C | T, 0}};
        CHECK_FALSE(pick(Knob::Own, f, {qi(0, 1)}).own);
    }
    SUBCASE("the application's protected info for the only candidate") {
        const Choice c = pick(Knob::Own, kNavi48, {qi(0, 1), qi(1, 1, VK_DEVICE_QUEUE_CREATE_PROTECTED_BIT)});
        CHECK_FALSE(c.own);
        CHECK(std::string(c.why) == "family_protected");
    }
    SUBCASE("no queue info at all") {
        const Choice c = pick(Knob::Own, kNavi48, {});
        CHECK_FALSE(c.own);
        CHECK(std::string(c.why) == "no_app_queue");
    }
    SUBCASE("no deferred present on the device (exec=both, depth 0)") {
        const Choice c = pick(Knob::Own, kNavi48, {qi(0, 1)}, false, false);
        CHECK_FALSE(c.own);
        CHECK(std::string(c.why) == "no_deferred_present");
    }
}

TEST_CASE("own queue: the bench's same-family stand-in") {
    SUBCASE("lavapipe with one queue: the application's queue, shared") {
        const Choice c = pick(Knob::Own, kLavapipe1, {qi(0, 1)}, true);
        REQUIRE(c.own);
        CHECK(c.family == 0);
        CHECK(c.how == How::Shared);
        CHECK(c.index == 0);
    }
    SUBCASE("lavapipe with two queues (newer Mesa): the second one") {
        const std::vector<VkDeviceQueueCreateInfo> app = {qi(0, 1)};
        const Choice c = pick(Knob::Own, kLavapipe2, app, true);
        REQUIRE(c.own);
        CHECK(c.how == How::ExtraIndex);
        CHECK(c.index == 1);
        VkDeviceQueueCreateInfo out[2];
        float prio[2];
        REQUIRE(edit_queue_infos(app.data(), 1, c, out, prio, 2) == 1);
        CHECK(out[0].queueCount == 2);
        CHECK(prio[1] == 1.0f);
    }
    SUBCASE("on the RX 9070 XT only family 0 is a candidate: one queue, shared") {
        const Choice c = pick(Knob::Own, kNavi48, {qi(0, 1)}, true);
        REQUIRE(c.own);
        CHECK(c.family == 0);
        CHECK(c.how == How::Shared);
    }
}

TEST_CASE("own queue: candidate ranking") {
    // graphics, transfer only, compute only, another graphics family
    const std::vector<Family> f = {{G | C | T, 1}, {T, 2}, {C | T, 2}, {G | C | T, 1}};
    SUBCASE("compute without graphics first") {
        const Choice c = pick(Knob::Own, f, {qi(0, 1)});
        CHECK(c.family == 2);
        CHECK(c.how == How::NewInfo);
    }
    SUBCASE("a shared compute queue still beats a free transfer-only one") {
        const Choice c = pick(Knob::Own, f, {qi(0, 1), qi(2, 2)});
        CHECK(c.family == 2);
        CHECK(c.how == How::Shared);
        CHECK(c.index == 1);
    }
    SUBCASE("transfer only before another graphics family") {
        const std::vector<Family> g = {{G | C | T, 1}, {G | C | T, 1}, {T, 1}};
        CHECK(pick(Knob::Own, g, {qi(0, 1)}).family == 2);
    }
    SUBCASE("within a rank, a free index before a shared one") {
        const std::vector<Family> g = {{G | C | T, 1}, {C | T, 1}, {C | T, 1}};
        const Choice c = pick(Knob::Own, g, {qi(0, 1), qi(1, 1)});
        CHECK(c.family == 2);
        CHECK(c.how == How::NewInfo);
    }
}

TEST_CASE("own queue: the swapchain's sharing") {
    const uint32_t dev[] = {0};
    SUBCASE("exclusive becomes concurrent over the device's families and the layer's") {
        const Sharing s = plan_sharing(VK_SHARING_MODE_EXCLUSIVE, nullptr, 0, dev, 1, 1, true);
        CHECK(s.ok);
        CHECK(s.changed);
        CHECK(s.mode == VK_SHARING_MODE_CONCURRENT);
        REQUIRE(s.n == 2);
        CHECK(s.fam[0] == 0);
        CHECK(s.fam[1] == 1);
        CHECK(std::string(s.edit) == "exclusive_to_concurrent");
    }
    SUBCASE("the device's families include the compute family the game uses") {
        const uint32_t dev2[] = {0, 1};
        const Sharing s = plan_sharing(VK_SHARING_MODE_EXCLUSIVE, nullptr, 0, dev2, 2, 1, true);
        CHECK(s.mode == VK_SHARING_MODE_CONCURRENT);
        CHECK(s.n == 2);  // no duplicate
    }
    SUBCASE("a surface that refuses presentation from the second family: unchanged, records stay on the app's queue") {
        const Sharing s = plan_sharing(VK_SHARING_MODE_EXCLUSIVE, nullptr, 0, dev, 1, 1, false);
        CHECK_FALSE(s.ok);
        CHECK_FALSE(s.changed);
        CHECK(s.mode == VK_SHARING_MODE_EXCLUSIVE);
        CHECK(std::string(s.why) == "surface_unsupported");
        const uint32_t app[] = {0, 2};
        const Sharing t = plan_sharing(VK_SHARING_MODE_CONCURRENT, app, 2, dev, 1, 1, false);
        CHECK_FALSE(t.ok);
        CHECK(t.mode == VK_SHARING_MODE_CONCURRENT);
        CHECK(t.n == 2);
    }
    SUBCASE("concurrent without the layer's family: added") {
        const uint32_t app[] = {0, 2};
        const Sharing s = plan_sharing(VK_SHARING_MODE_CONCURRENT, app, 2, dev, 1, 1, true);
        CHECK(s.ok);
        CHECK(s.changed);
        REQUIRE(s.n == 3);
        CHECK(s.fam[2] == 1);
        CHECK(std::string(s.edit) == "added_family");
    }
    SUBCASE("concurrent with it already: unchanged") {
        const uint32_t app[] = {1, 0};
        const Sharing s = plan_sharing(VK_SHARING_MODE_CONCURRENT, app, 2, dev, 1, 1, true);
        CHECK(s.ok);
        CHECK_FALSE(s.changed);
        CHECK(s.n == 2);
    }
    SUBCASE("the same-family stand-in: exclusive stays exclusive") {
        const Sharing s = plan_sharing(VK_SHARING_MODE_EXCLUSIVE, nullptr, 0, dev, 1, 0, true);
        CHECK(s.ok);
        CHECK_FALSE(s.changed);
        CHECK(s.mode == VK_SHARING_MODE_EXCLUSIVE);
        CHECK(s.n == 0);
    }
    SUBCASE("more families than fit") {
        uint32_t many[kMaxShareFamilies + 1];
        for (uint32_t i = 0; i < kMaxShareFamilies + 1; ++i) many[i] = i;
        const Sharing s = plan_sharing(VK_SHARING_MODE_EXCLUSIVE, nullptr, 0, many, kMaxShareFamilies, 99, true);
        CHECK_FALSE(s.ok);
        CHECK(std::string(s.why) == "too_many_families");
    }
}

TEST_CASE("own queue: which records go to the layer's queue") {
    CHECK(use_own(true, true, false, false));
    CHECK_FALSE(use_own(false, true, false, false));
    CHECK_FALSE(use_own(true, false, false, false));            // a swapchain whose surface refused the family
    CHECK_FALSE(use_own(true, true, true, false));              // the application presents on the shared queue itself
    CHECK(use_own(true, true, true, true));                     // ... which the same-family test does on purpose
}
