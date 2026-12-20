// Unit tests for the sparse decisions (ruling 61, src/layer/mirror/sparse.h): WDB_SPARSE, the A/B capability comparison, the
// decision, the memory plan of a bind on B, and the policy's two hide sets.
#include "doctest/doctest.h"

#include "layer/mirror/policy.h"
#include "layer/mirror/sparse.h"

using namespace wdb::mirror;
using namespace wdb::mirror::sparse;

namespace {
Caps radv_like() {
    Caps c;
    for (int i = 0; i < 9; ++i) c.features[i] = VK_TRUE;
    c.features[7] = VK_FALSE;  // no 16 samples
    c.props.residencyStandard2DBlockShape = VK_TRUE;
    c.props.residencyNonResidentStrict = VK_TRUE;
    c.address_space = 0x10000000000ull;
    c.sparse_family = true;
    FormatEntry e;
    e.format = VK_FORMAT_R8G8B8A8_UNORM;
    e.type = VK_IMAGE_TYPE_2D;
    e.samples = VK_SAMPLE_COUNT_1_BIT;
    e.ifp_result = 0;
    e.sample_counts = 0xf;
    e.props.push_back(VkSparseImageFormatProperties{VK_IMAGE_ASPECT_COLOR_BIT, {128, 128, 1}, 0});
    c.formats.push_back(e);
    return c;
}
}  // namespace

TEST_CASE("sparse: WDB_SPARSE parses mirror (default) and hide only") {
    CHECK(parse_knob("") == Knob::Mirror);
    CHECK(parse_knob("mirror") == Knob::Mirror);
    CHECK(parse_knob("hide") == Knob::Hide);
    CHECK_FALSE(parse_knob("off").has_value());
    CHECK(std::string(to_string(Knob::Hide)) == "hide");
}

TEST_CASE("sparse: the comparison names the first difference") {
    const Caps a = radv_like();
    CHECK(compare(a, a).empty());
    Caps b = a;
    b.features[8] = VK_FALSE;
    CHECK(compare(a, b) == "feature:sparseResidencyAliased");
    b = a;
    b.props.residencyNonResidentStrict = VK_FALSE;
    CHECK(compare(a, b) == "property:residencyNonResidentStrict");
    b = a;
    b.address_space = 0x800000000000ull;
    CHECK(compare(a, b) == "limit:sparseAddressSpaceSize");
    b = a;
    b.sparse_family = false;
    CHECK(compare(a, b) == "queue:sparse_binding_family");
    b = a;
    b.formats[0].props[0].imageGranularity.width = 64;
    CHECK(compare(a, b) == "format:37/type1/samples1");
    b = a;
    b.formats.clear();
    CHECK(compare(a, b) == "formats:count");
}

TEST_CASE("sparse: the decision") {
    const Caps a = radv_like();
    Caps none;
    Decision d = decide(Knob::Hide, true, &a, &a);
    CHECK_FALSE(d.shown);
    CHECK(std::string(d.reason) == "knob_hide");
    d = decide(Knob::Mirror, true, &a, nullptr);
    CHECK(d.shown);
    CHECK(std::string(d.reason) == "same_device");
    d = decide(Knob::Mirror, false, &a, &a);
    CHECK(d.shown);
    CHECK(std::string(d.reason) == "agree");
    Caps b = a;
    b.props.residencyAlignedMipSize = VK_TRUE;
    d = decide(Knob::Mirror, false, &a, &b);
    CHECK_FALSE(d.shown);
    CHECK(std::string(d.reason) == "mismatch");
    CHECK(d.detail == "property:residencyAlignedMipSize");
    d = decide(Knob::Mirror, false, &a, nullptr);
    CHECK_FALSE(d.shown);
    CHECK(std::string(d.reason) == "b_unknown");
    d = decide(Knob::Mirror, true, &none, nullptr);
    CHECK_FALSE(d.shown);
    CHECK(std::string(d.reason) == "no_sparse");
}

TEST_CASE("sparse: what B gets for the memory of a bind") {
    CHECK(plan_memory(true, false, false) == MemPlan::Unbind);
    CHECK(plan_memory(false, true, false) == MemPlan::Use);
    CHECK(plan_memory(false, false, false) == MemPlan::Missing);
    CHECK(plan_memory(false, true, true) == MemPlan::SharedPages);
}

TEST_CASE("sparse: features_of takes the nine sparse members in order") {
    VkPhysicalDeviceFeatures f{};
    f.sparseBinding = VK_TRUE;
    f.sparseResidencyAliased = VK_TRUE;
    VkBool32 v[9];
    features_of(f, v);
    CHECK(v[0] == VK_TRUE);
    CHECK(v[8] == VK_TRUE);
    for (int i = 1; i < 8; ++i) CHECK(v[i] == VK_FALSE);
}

TEST_CASE("policy: the shown hide set is the mirror's without sparse") {
    const wdb::HideSet& h = mirror_hide_set();
    const wdb::HideSet& s = mirror_hide_set_sparse_shown();
    CHECK(h.sparse);
    CHECK_FALSE(s.sparse);
    CHECK(h.exts == s.exts);
}
