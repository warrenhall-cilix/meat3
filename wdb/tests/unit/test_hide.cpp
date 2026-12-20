#include "doctest/doctest.h"

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

#include "layer/hide.h"
#include "layer/mode.h"

using namespace wdb;

namespace {

struct Rec final : HideObserver {
    std::vector<std::string> notes;       // "kind:name@where"
    std::vector<std::string> incompletes;  // "name@where"
    void note(const char* kind, const char* name, const char* where) override {
        notes.push_back(std::string(kind) + ":" + name + "@" + where);
    }
    void incomplete(const char* name, const char* where, const char*) override {
        incompletes.push_back(std::string(name) + "@" + where);
    }
    bool has(const std::string& n) const { return std::find(notes.begin(), notes.end(), n) != notes.end(); }
};

VkExtensionProperties ext(const char* n) {
    VkExtensionProperties p{};
    std::strncpy(p.extensionName, n, VK_MAX_EXTENSION_NAME_SIZE - 1);
    p.specVersion = 1;
    return p;
}

}  // namespace

TEST_CASE("make_hide_set: names, policy, sparse, unknown") {
    HideSet h = make_hide_set({"VK_EXT_descriptor_buffer", "sparse", "VK_bogus_thing", "VK_EXT_descriptor_buffer"});
    CHECK(h.sparse);
    CHECK_FALSE(h.policy);
    CHECK(h.hides("VK_EXT_descriptor_buffer"));
    CHECK_FALSE(h.hides("VK_KHR_swapchain"));
    CHECK_FALSE(h.hides(nullptr));
    REQUIRE(h.unknown.size() == 1);
    CHECK(h.unknown[0] == "VK_bogus_thing");
    CHECK(std::count(h.exts.begin(), h.exts.end(), "VK_EXT_descriptor_buffer") == 1);

    HideSet p = make_hide_set({"policy"});
    CHECK(p.policy);
    CHECK_FALSE(p.sparse);
    CHECK(p.hides("VK_KHR_ray_query"));
    CHECK(p.hides("VK_KHR_present_id"));
    CHECK(p.hides("VK_NV_ray_tracing_motion_blur"));  // glob entry
    CHECK_FALSE(p.hides("VK_KHR_swapchain"));
    CHECK(make_hide_set({}).empty());
    CHECK_FALSE(p.empty());
}
TEST_CASE("filter_extension_properties: drops hidden, keeps order, reports") {
    HideSet h = make_hide_set({"VK_EXT_descriptor_buffer"});
    std::vector<VkExtensionProperties> in = {ext("VK_KHR_swapchain"), ext("VK_EXT_descriptor_buffer"), ext("VK_KHR_maintenance1")};
    std::vector<VkExtensionProperties> kept;
    Rec r;
    filter_extension_properties(h, in.data(), in.size(), kept, &r, "enum");
    REQUIRE(kept.size() == 2);
    CHECK(std::strcmp(kept[0].extensionName, "VK_KHR_swapchain") == 0);
    CHECK(std::strcmp(kept[1].extensionName, "VK_KHR_maintenance1") == 0);
    REQUIRE(r.notes.size() == 1);
    CHECK(r.notes[0] == "ext:VK_EXT_descriptor_buffer@enum");

    std::vector<VkExtensionProperties> all;  // null observer, empty policy: everything kept
    filter_extension_properties(HideSet{}, in.data(), in.size(), all, nullptr, "enum");
    CHECK(all.size() == 3);
}

TEST_CASE("clear_sparse_features: clears the nine sparse bits only") {
    VkPhysicalDeviceFeatures f{};
    f.sparseBinding = f.sparseResidencyBuffer = f.sparseResidencyImage2D = f.sparseResidencyImage3D = VK_TRUE;
    f.sparseResidency2Samples = f.sparseResidency4Samples = f.sparseResidency8Samples = VK_TRUE;
    f.sparseResidency16Samples = f.sparseResidencyAliased = VK_TRUE;
    f.robustBufferAccess = VK_TRUE;
    Rec r;
    clear_sparse_features(&f, &r);
    CHECK(f.sparseBinding == VK_FALSE);
    CHECK(f.sparseResidencyAliased == VK_FALSE);
    CHECK(f.robustBufferAccess == VK_TRUE);
    CHECK(r.notes.size() == 9);
    CHECK(r.notes[0] == "feature:sparseBinding@VkPhysicalDeviceFeatures");
    clear_sparse_features(nullptr, &r);  // tolerated
}

TEST_CASE("filter_features2: sparse flag, hidden feature struct, core member mapping") {
    HideSet h = make_hide_set({"VK_EXT_descriptor_buffer", "VK_KHR_timeline_semaphore", "sparse"});
    VkPhysicalDeviceVulkan12Features v12{};
    v12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
    v12.timelineSemaphore = VK_TRUE;
    v12.bufferDeviceAddress = VK_TRUE;
    VkPhysicalDeviceDescriptorBufferFeaturesEXT db{};
    db.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_FEATURES_EXT;
    db.descriptorBuffer = VK_TRUE;
    db.pNext = &v12;
    VkPhysicalDeviceFeatures2 p2{};
    p2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    p2.features.sparseBinding = VK_TRUE;
    p2.features.geometryShader = VK_TRUE;
    p2.pNext = &db;

    Rec r;
    filter_features2(h, &p2, &r);
    CHECK(p2.features.sparseBinding == VK_FALSE);
    CHECK(p2.features.geometryShader == VK_TRUE);
    CHECK(db.descriptorBuffer == VK_FALSE);
    CHECK(v12.timelineSemaphore == VK_FALSE);
    CHECK(v12.bufferDeviceAddress == VK_TRUE);  // its extension is not hidden
    CHECK(r.has("feature_struct:VkPhysicalDeviceDescriptorBufferFeaturesEXT@VK_EXT_descriptor_buffer"));
    CHECK(r.has("feature:timelineSemaphore@VkPhysicalDeviceVulkan12Features"));
    CHECK(r.has("feature:sparseBinding@VkPhysicalDeviceFeatures"));
}

TEST_CASE("filter_feature_chain: a struct two extensions share follows the visible one (DXVK)") {
    // VkPhysicalDeviceRobustness2FeaturesKHR is the canonical name of the struct of VK_EXT_robustness2 and VK_KHR_robustness2
    // (one sType). Mirror allows the EXT and hides the KHR: the struct must survive (DXVK 3.x requires robustBufferAccess2
    // through VK_EXT_robustness2 and refused the device when the layer zeroed it). The rule holds for every policy, mirror's
    // allowlist and WDB_HIDE alike (staging merge of on-dxvk-bench with on-vkd3d-bench: one implementation).
    auto run = [](std::vector<std::string> hidden) {
        HideSet h = make_hide_set(hidden);
        VkPhysicalDeviceRobustness2FeaturesEXT rb{};
        rb.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT;
        rb.robustBufferAccess2 = rb.nullDescriptor = VK_TRUE;
        filter_feature_chain(h, &rb, nullptr);
        return rb.robustBufferAccess2 == VK_TRUE && rb.nullDescriptor == VK_TRUE;
    };
    CHECK(run({"VK_KHR_robustness2"}));                          // EXT visible: kept
    CHECK_FALSE(run({"VK_KHR_robustness2", "VK_EXT_robustness2"}));  // both hidden: cleared
    CHECK(run({"VK_EXT_robustness2"}));                          // canonical KHR visible: kept, as before

    const gen::FeatureStructInfo* fi = gen::find_feature_struct(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT);
    REQUIRE(fi);
    CHECK(other_provider_visible(make_hide_set({"VK_KHR_robustness2"}), *fi));
    CHECK_FALSE(other_provider_visible(make_hide_set({"VK_KHR_robustness2", "VK_EXT_robustness2"}), *fi));

    // With the device's extension list, the visible provider must be advertised: a driver offering only the hidden KHR
    // name gets the struct cleared (else the application sees features no visible extension can enable).
    const std::vector<std::string> both{"VK_EXT_robustness2", "VK_KHR_robustness2"};
    const std::vector<std::string> khr_only{"VK_KHR_robustness2"};
    const std::vector<std::string> none{};
    CHECK(other_provider_visible(make_hide_set({"VK_KHR_robustness2"}), *fi, &both));
    CHECK_FALSE(other_provider_visible(make_hide_set({"VK_KHR_robustness2"}), *fi, &khr_only));
    CHECK_FALSE(other_provider_visible(make_hide_set({"VK_KHR_robustness2"}), *fi, &none));
    auto run_adv = [](const std::vector<std::string>& adv) {
        HideSet h = make_hide_set({"VK_KHR_robustness2"});
        VkPhysicalDeviceRobustness2FeaturesEXT rb{};
        rb.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT;
        rb.robustBufferAccess2 = VK_TRUE;
        VkPhysicalDeviceFeatures2 p2{};
        p2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        p2.pNext = &rb;
        filter_features2(h, &p2, nullptr, &adv);
        return rb.robustBufferAccess2 == VK_TRUE;
    };
    CHECK(run_adv(both));
    CHECK_FALSE(run_adv(khr_only));
}

TEST_CASE("filter_features2: empty policy and null are no-ops") {
    VkPhysicalDeviceFeatures2 p2{};
    p2.features.sparseBinding = VK_TRUE;
    Rec r;
    filter_features2(HideSet{}, &p2, &r);
    filter_features2(make_hide_set({"sparse"}), nullptr, &r);
    CHECK(p2.features.sparseBinding == VK_TRUE);
    CHECK(r.notes.empty());
}

TEST_CASE("filter_feature_chain / core features: unmapped members are reported as incomplete") {
    HideSet h = make_hide_set({"VK_KHR_timeline_semaphore"});  // promoted to 1.2
    CHECK(hide_touches_core(h, 2));
    CHECK_FALSE(hide_touches_core(h, 3));
    CHECK_FALSE(hide_touches_core(make_hide_set({"VK_EXT_descriptor_buffer"}), 2));

    const gen::FeatureStructInfo* fi = gen::find_feature_struct(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES);
    REQUIRE(fi);
    VkPhysicalDeviceVulkan12Features v12{};
    v12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
    for (uint32_t m = 0; m < fi->member_count; ++m) {
        *reinterpret_cast<VkBool32*>(reinterpret_cast<char*>(&v12) + fi->members[m].offset) = VK_TRUE;
    }
    Rec r;
    filter_feature_chain(h, &v12, &r);
    CHECK(v12.timelineSemaphore == VK_FALSE);
    CHECK_FALSE(r.incompletes.empty());  // members with no source extension struct, still set

    Rec r2;  // nothing hidden for 1.2: no reports at all
    VkPhysicalDeviceVulkan12Features v12b = v12;
    v12b.timelineSemaphore = VK_TRUE;
    filter_feature_chain(make_hide_set({"VK_EXT_descriptor_buffer"}), &v12b, &r2);
    CHECK(r2.notes.empty());
    CHECK(r2.incompletes.empty());
}

TEST_CASE("filter_feature_chain: a struct shared by a visible and a hidden extension is kept") {
    // vkd3d-proton requires robustBufferAccess2 / nullDescriptor through VK_EXT_robustness2; vk.xml names the struct after
    // VK_KHR_robustness2. Hiding only the KHR must not clear the EXT's features; hiding both must.
    VkPhysicalDeviceRobustness2FeaturesEXT r2{};
    r2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT;
    r2.robustBufferAccess2 = r2.robustImageAccess2 = r2.nullDescriptor = VK_TRUE;
    Rec r;
    filter_feature_chain(make_hide_set({"VK_KHR_robustness2"}), &r2, &r);
    CHECK(r2.robustBufferAccess2 == VK_TRUE);
    CHECK(r2.nullDescriptor == VK_TRUE);
    CHECK(r.notes.empty());

    Rec r3;
    filter_feature_chain(make_hide_set({"VK_KHR_robustness2", "VK_EXT_robustness2"}), &r2, &r3);
    CHECK(r2.robustBufferAccess2 == VK_FALSE);
    CHECK(r2.nullDescriptor == VK_FALSE);
    CHECK(r3.has("feature_struct:VkPhysicalDeviceRobustness2FeaturesKHR@VK_KHR_robustness2"));

    // A single-extension struct is still cleared.
    VkPhysicalDeviceDescriptorBufferFeaturesEXT db{};
    db.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_FEATURES_EXT;
    db.descriptorBuffer = VK_TRUE;
    filter_feature_chain(make_hide_set({"VK_EXT_descriptor_buffer"}), &db, nullptr);
    CHECK(db.descriptorBuffer == VK_FALSE);
}

TEST_CASE("filter_feature_chain: a shared struct is kept only for a visible provider the device reports") {
    auto r2_on = [] {
        VkPhysicalDeviceRobustness2FeaturesEXT r{};
        r.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT;
        r.robustBufferAccess2 = r.robustImageAccess2 = r.nullDescriptor = VK_TRUE;
        return r;
    };
    const std::vector<std::string> both{"VK_EXT_robustness2", "VK_KHR_robustness2"};
    const std::vector<std::string> khr_only{"VK_KHR_robustness2"};
    const std::vector<std::string> ext_only{"VK_EXT_robustness2"};

    // Mirror on lavapipe / RADV: KHR hidden, both reported: the EXT keeps the features.
    auto a = r2_on();
    filter_feature_chain(make_hide_set({"VK_KHR_robustness2"}), &a, nullptr, &both);
    CHECK(a.nullDescriptor == VK_TRUE);

    // A driver reporting only the hidden KHR: nothing the application can enable provides them.
    auto b = r2_on();
    Rec rb;
    filter_feature_chain(make_hide_set({"VK_KHR_robustness2"}), &b, &rb, &khr_only);
    CHECK(b.robustBufferAccess2 == VK_FALSE);
    CHECK(b.nullDescriptor == VK_FALSE);
    CHECK(rb.has("feature_struct:VkPhysicalDeviceRobustness2FeaturesKHR@VK_KHR_robustness2"));

    // WDB_HIDE=VK_EXT_robustness2 on a device with only the EXT clears them (the struct is named after the KHR).
    auto c = r2_on();
    Rec rc;
    filter_feature_chain(make_hide_set({"VK_EXT_robustness2"}), &c, &rc, &ext_only);
    CHECK(c.robustImageAccess2 == VK_FALSE);
    CHECK(rc.has("feature_struct:VkPhysicalDeviceRobustness2FeaturesKHR@VK_EXT_robustness2"));

    // ... and keeps them while the device also offers the visible KHR.
    auto d = r2_on();
    filter_feature_chain(make_hide_set({"VK_EXT_robustness2"}), &d, nullptr, &both);
    CHECK(d.robustImageAccess2 == VK_TRUE);

    // Nothing hidden: kept whatever the device reports.
    auto e = r2_on();
    filter_feature_chain(make_hide_set({"VK_EXT_descriptor_buffer"}), &e, nullptr, &khr_only);
    CHECK(e.nullDescriptor == VK_TRUE);
}

TEST_CASE("parse_mode") {
    CHECK(*parse_mode("") == Mode::Recon);
    CHECK(*parse_mode("recon") == Mode::Recon);
    CHECK(*parse_mode("Mirror") == Mode::Mirror);
    CHECK(*parse_mode("AFR") == Mode::Afr);
    CHECK_FALSE(parse_mode("bogus").has_value());
}
