#include "doctest/doctest.h"

#include <cstring>

#include "generated/core_features.h"

using namespace wdb;

TEST_CASE("core features: promoted members map to their source extension") {
    auto* a = gen::find_core_feature_source(2, "bufferDeviceAddress");
    REQUIRE(a);
    CHECK(std::strcmp(a->source_ext, "VK_KHR_buffer_device_address") == 0);
    CHECK(std::strcmp(a->source_struct, "VkPhysicalDeviceBufferDeviceAddressFeatures") == 0);
    auto* t = gen::find_core_feature_source(2, "timelineSemaphore");
    REQUIRE(t);
    CHECK(std::strcmp(t->source_ext, "VK_KHR_timeline_semaphore") == 0);
    auto* d = gen::find_core_feature_source(3, "dynamicRendering");
    REQUIRE(d);
    CHECK(std::strcmp(d->source_ext, "VK_KHR_dynamic_rendering") == 0);
    auto* m = gen::find_core_feature_source(1, "multiview");
    REQUIRE(m);
    CHECK(std::strcmp(m->source_ext, "VK_KHR_multiview") == 0);
    auto* r = gen::find_core_feature_source(4, "maintenance5");
    REQUIRE(r);
    CHECK(std::strcmp(r->source_ext, "VK_KHR_maintenance5") == 0);
}

TEST_CASE("core features: members without an extension feature struct are unmapped (HIDE_INCOMPLETE)") {
    auto* c = gen::find_core_feature_source(2, "drawIndirectCount");
    REQUIRE(c);
    CHECK(c->source_ext == nullptr);
    CHECK(c->source_struct == nullptr);
    auto* p = gen::find_core_feature_source(1, "protectedMemory");
    REQUIRE(p);
    CHECK(p->source_ext == nullptr);
    CHECK(gen::find_core_feature_source(2, "noSuchMember") == nullptr);
    CHECK(gen::find_core_feature_source(3, "bufferDeviceAddress") == nullptr);  // wrong core version
}

TEST_CASE("core features: a member from a predecessor extension does not map to it") {
    // VK_EXT_line_rasterization was promoted to VK_KHR_line_rasterization, which went to 1.4.
    auto* l = gen::find_core_feature_source(4, "bresenhamLines");
    REQUIRE(l);
    CHECK(std::strcmp(l->source_ext, "VK_KHR_line_rasterization") == 0);
}
