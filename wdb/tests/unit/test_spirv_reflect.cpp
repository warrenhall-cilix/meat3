// Minimal SPIR-V reflection of storage descriptors (src/layer/mirror/spirv_reflect.h) and the per-binding writability union
// across pipelines (src/layer/mirror/storage_rw.h).
#include "doctest/doctest.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

#include "layer/mirror/spirv_reflect.h"
#include "layer/mirror/storage_rw.h"

// The wdb_smoke shaders as compiled for the tool (tools/common/shaders/build_smoke.sh).
#include "smoke_bda.comp.spv.h"
#include "smoke_desc.comp.spv.h"
#include "smoke_late.comp.spv.h"
#include "smoke_rect.frag.spv.h"
#include "smoke_rect.vert.spv.h"
#include "smoke_xform.comp.spv.h"

using namespace wdb::mirror;
using spirv::StorageBinding;

namespace {

// Hand-built modules: only the instructions the reflector reads, plus a header.
struct Mod {
    std::vector<uint32_t> w{0x07230203u, 0x00010500u, 0u, 256u, 0u};
    void op(uint32_t opcode, std::initializer_list<uint32_t> operands) {
        w.push_back(static_cast<uint32_t>((operands.size() + 1) << 16) | opcode);
        w.insert(w.end(), operands);
    }
    void decorate(uint32_t id, uint32_t dec, std::initializer_list<uint32_t> lits = {}) {
        std::vector<uint32_t> o{id, dec};
        o.insert(o.end(), lits);
        w.push_back(static_cast<uint32_t>((o.size() + 1) << 16) | spirv::kOpDecorate);
        w.insert(w.end(), o.begin(), o.end());
    }
    void member_decorate(uint32_t id, uint32_t member, uint32_t dec) { op(spirv::kOpMemberDecorate, {id, member, dec}); }
    void binding(uint32_t var, uint32_t set, uint32_t b) {
        decorate(var, spirv::kDecDescriptorSet, {set});
        decorate(var, spirv::kDecBinding, {b});
    }
};

constexpr uint32_t kUint = 2, kRtArr = 3;

std::vector<StorageBinding> reflect(const std::vector<uint32_t>& w, bool* ok = nullptr) {
    std::vector<StorageBinding> out;
    const bool r = spirv::reflect_storage(w.data(), w.size(), &out);
    if (ok) *ok = r;
    std::sort(out.begin(), out.end(), [](const StorageBinding& a, const StorageBinding& b) { return a.set != b.set ? a.set < b.set : a.binding < b.binding; });
    return out;
}
template <size_t N>
std::vector<StorageBinding> reflect_words(const uint32_t (&a)[N]) {
    bool ok = false;
    auto r = reflect(std::vector<uint32_t>(a, a + N), &ok);
    CHECK(ok);
    return r;
}

// A StorageBuffer block variable (id var) with `members` uint[] members over struct id st.
void ssbo(Mod& m, uint32_t st, uint32_t ptr, uint32_t var, uint32_t members, uint32_t sc = spirv::kScStorageBuffer) {
    if (members == 1) m.op(spirv::kOpTypeStruct, {st, kRtArr});
    else m.op(spirv::kOpTypeStruct, {st, kUint, kRtArr});
    m.op(spirv::kOpTypePointer, {ptr, sc, st});
    m.op(spirv::kOpVariable, {ptr, var, sc});
}

Mod base() {
    Mod m;
    m.op(21 /* OpTypeInt */, {kUint, 32, 0});
    m.op(spirv::kOpTypeRuntimeArray, {kRtArr, kUint});
    return m;
}

}  // namespace

TEST_CASE("spirv: storage buffers, read-only by member or variable decoration, writable otherwise") {
    Mod m = base();
    // set 0 binding 0: every member NonWritable -> read-only
    m.decorate(10, spirv::kDecBlock);
    m.member_decorate(10, 0, spirv::kDecNonWritable);
    m.binding(12, 0, 0);
    ssbo(m, 10, 11, 12, 1);
    // set 0 binding 1: no NonWritable -> writable
    m.decorate(20, spirv::kDecBlock);
    m.binding(22, 0, 1);
    ssbo(m, 20, 21, 22, 1);
    // set 1 binding 3: NonWritable on the variable -> read-only
    m.decorate(30, spirv::kDecBlock);
    m.decorate(32, spirv::kDecNonWritable);
    m.binding(32, 1, 3);
    ssbo(m, 30, 31, 32, 1);
    // set 1 binding 4: two members, only one NonWritable -> writable
    m.decorate(40, spirv::kDecBlock);
    m.member_decorate(40, 1, spirv::kDecNonWritable);
    m.binding(42, 1, 4);
    ssbo(m, 40, 41, 42, 2);
    // a uniform buffer (Uniform + Block) is not a storage descriptor
    m.decorate(50, spirv::kDecBlock);
    m.binding(52, 2, 0);
    ssbo(m, 50, 51, 52, 1, spirv::kScUniform);
    // a legacy storage buffer (Uniform + BufferBlock) is
    m.decorate(60, spirv::kDecBufferBlock);
    m.member_decorate(60, 0, spirv::kDecNonWritable);
    m.binding(62, 2, 1);
    ssbo(m, 60, 61, 62, 1, spirv::kScUniform);
    // a storage buffer without set / binding (not a descriptor) is ignored
    m.decorate(70, spirv::kDecBlock);
    ssbo(m, 70, 71, 72, 1);

    bool ok = false;
    const auto r = reflect(m.w, &ok);
    CHECK(ok);
    REQUIRE(r.size() == 5);
    CHECK((r[0].set == 0 && r[0].binding == 0 && !r[0].writable && !r[0].image));
    CHECK((r[1].set == 0 && r[1].binding == 1 && r[1].writable));
    CHECK((r[2].set == 1 && r[2].binding == 3 && !r[2].writable));
    CHECK((r[3].set == 1 && r[3].binding == 4 && r[3].writable));
    CHECK((r[4].set == 2 && r[4].binding == 1 && !r[4].writable));
}

TEST_CASE("spirv: arrays of storage buffers and storage images; sampled images are not storage") {
    Mod m = base();
    // set 0 binding 2: a runtime array of read-only blocks
    m.decorate(10, spirv::kDecBlock);
    m.member_decorate(10, 0, spirv::kDecNonWritable);
    m.op(spirv::kOpTypeStruct, {10, kRtArr});
    m.op(spirv::kOpTypeRuntimeArray, {11, 10});
    m.op(spirv::kOpTypePointer, {12, spirv::kScStorageBuffer, 11});
    m.binding(13, 0, 2);
    m.op(spirv::kOpVariable, {12, 13, spirv::kScStorageBuffer});
    // images: OpTypeImage result, sampled type, dim, depth, arrayed, ms, sampled, format
    m.op(spirv::kOpTypeImage, {20, kUint, 1 /* 2D */, 0, 0, 0, 2 /* storage */, 33 /* r32ui */});
    m.op(spirv::kOpTypeImage, {21, kUint, 5 /* Buffer */, 0, 0, 0, 2, 33});
    m.op(spirv::kOpTypeImage, {22, kUint, 1, 0, 0, 0, 1 /* sampled */, 0});
    m.op(spirv::kOpTypePointer, {23, spirv::kScUniformConstant, 20});
    m.op(spirv::kOpTypePointer, {24, spirv::kScUniformConstant, 21});
    m.op(spirv::kOpTypePointer, {25, spirv::kScUniformConstant, 22});
    m.decorate(30, spirv::kDecNonWritable);
    m.binding(30, 3, 0);  // read-only storage image
    m.binding(31, 3, 1);  // writable storage texel buffer
    m.binding(32, 3, 2);  // sampled image: not a storage descriptor
    m.op(spirv::kOpVariable, {23, 30, spirv::kScUniformConstant});
    m.op(spirv::kOpVariable, {24, 31, spirv::kScUniformConstant});
    m.op(spirv::kOpVariable, {25, 32, spirv::kScUniformConstant});
    bool ok = false;
    const auto r = reflect(m.w, &ok);
    CHECK(ok);
    REQUIRE(r.size() == 3);
    CHECK((r[0].set == 0 && r[0].binding == 2 && !r[0].writable && !r[0].image));
    CHECK((r[1].set == 3 && r[1].binding == 0 && !r[1].writable && r[1].image && !r[1].texel));
    CHECK((r[2].set == 3 && r[2].binding == 1 && r[2].writable && r[2].image && r[2].texel));
}

TEST_CASE("storage_rw: a writable storage image is not a buffer write, a storage texel buffer is (ruling 60, review F1)") {
    // vkd3d-proton's heaps are MUTABLE_EXT bindings: the set layout cannot say which kind a shader reads there, the declaration does.
    Mod m = base();
    m.op(spirv::kOpTypeImage, {20, kUint, 1 /* 2D */, 0, 0, 0, 2 /* storage */, 33});
    m.op(spirv::kOpTypeImage, {21, kUint, 5 /* Buffer */, 0, 0, 0, 2, 33});
    m.op(spirv::kOpTypeRuntimeArray, {22, 20});
    m.op(spirv::kOpTypeRuntimeArray, {23, 21});
    m.op(spirv::kOpTypePointer, {24, spirv::kScUniformConstant, 22});
    m.op(spirv::kOpTypePointer, {25, spirv::kScUniformConstant, 23});
    m.binding(30, 0, 0);  // RWTexture2D heap
    m.binding(31, 0, 1);  // RWBuffer heap
    m.op(spirv::kOpVariable, {24, 30, spirv::kScUniformConstant});
    m.op(spirv::kOpVariable, {25, 31, spirv::kScUniformConstant});
    m.decorate(10, spirv::kDecBlock);
    m.binding(12, 0, 2);  // RWStructuredBuffer
    ssbo(m, 10, 11, 12, 1);
    const auto r = reflect(m.w);
    REQUIRE(r.size() == 3);
    CHECK((r[0].binding == 0 && r[0].writable && r[0].image && !r[0].texel));
    CHECK(!may_write_buffer(r[0]));
    CHECK((r[1].binding == 1 && r[1].writable && r[1].image && r[1].texel));
    CHECK(may_write_buffer(r[1]));
    CHECK((r[2].binding == 2 && r[2].writable && !r[2].image));
    CHECK(may_write_buffer(r[2]));
}

TEST_CASE("spirv: malformed modules are refused, never read out of bounds") {
    bool ok = true;
    CHECK(reflect({}, &ok).empty());
    CHECK_FALSE(ok);
    CHECK(reflect({0x07230203u, 0x00010000u, 0, 8}, &ok).empty());  // short header
    CHECK_FALSE(ok);
    CHECK(reflect({0xdeadbeefu, 0x00010000u, 0, 8, 0}, &ok).empty());  // bad magic
    CHECK_FALSE(ok);
    Mod m = base();
    m.w.push_back((0u << 16) | spirv::kOpDecorate);  // word count 0
    CHECK(reflect(m.w, &ok).empty());
    CHECK_FALSE(ok);
    Mod t = base();
    t.w.push_back((9u << 16) | spirv::kOpVariable);  // runs past the end
    t.w.push_back(1);
    CHECK(reflect(t.w, &ok).empty());
    CHECK_FALSE(ok);
    Mod big = base();
    big.op(spirv::kOpTypePointer, {1000000, spirv::kScStorageBuffer, 2});  // id beyond the header's bound
    CHECK(reflect(big.w, &ok).empty());
    CHECK_FALSE(ok);
}

TEST_CASE("spirv: the wdb_smoke shaders") {
    // smoke_xform: readonly In (binding 0), writeonly Out (binding 1: no NonWritable, so writable)
    auto x = reflect_words(smoke_xform_comp_spv);
    REQUIRE(x.size() == 2);
    CHECK((x[0].set == 0 && x[0].binding == 0 && !x[0].writable));
    CHECK((x[1].set == 0 && x[1].binding == 1 && x[1].writable));
    // smoke_late (tests/integration/storage_late): the reverse
    auto l = reflect_words(smoke_late_comp_spv);
    REQUIRE(l.size() == 2);
    CHECK((l[0].binding == 0 && l[0].writable));
    CHECK((l[1].binding == 1 && !l[1].writable));
    // smoke_desc: SSBO in (1, ro), SSBO out (2, rw), storage image (4, ro), storage texel buffer (6, ro), dynamic SSBO (8, ro)
    auto d = reflect_words(smoke_desc_comp_spv);
    REQUIRE(d.size() == 5);
    CHECK((d[0].binding == 1 && !d[0].writable && !d[0].image));
    CHECK((d[1].binding == 2 && d[1].writable && !d[1].image));
    CHECK((d[2].binding == 4 && !d[2].writable && d[2].image));
    CHECK((d[3].binding == 6 && !d[3].writable && d[3].image));
    CHECK((d[4].binding == 8 && !d[4].writable && !d[4].image));
    // buffer device addresses and push constants only: no storage descriptors
    CHECK(reflect_words(smoke_bda_comp_spv).empty());
    CHECK(reflect_words(smoke_rect_vert_spv).empty());
    CHECK(reflect_words(smoke_rect_frag_spv).empty());
}

TEST_CASE("spirv: stores through a buffer device address (ruling 60, stores_physical)") {
    // smoke_bda writes d.w[i] through a buffer_reference pointer; smoke_desc has no PhysicalStorageBuffer pointer at all.
    CHECK(spirv::stores_physical(smoke_bda_comp_spv, sizeof smoke_bda_comp_spv / 4));
    CHECK(!spirv::stores_physical(smoke_desc_comp_spv, sizeof smoke_desc_comp_spv / 4));
    CHECK(!spirv::stores_physical(smoke_rect_vert_spv, sizeof smoke_rect_vert_spv / 4));
    // Hand-built: a PSB pointer made from an integer and only loaded from is not a write; a store through it is, and so is an
    // atomic on a pointer reached by an access chain; a store to a Function variable is not.
    Mod m;
    m.op(spirv::kOpTypePointer, {10, 5349, kUint});   // %10 = PhysicalStorageBuffer pointer to uint
    m.op(spirv::kOpTypePointer, {20, 7, kUint});      // %20 = Function pointer to uint
    m.op(120, {10, 11, 5});                            // %11 = OpConvertUToPtr %10 %5
    m.op(61, {kUint, 12, 11});                         // %12 = OpLoad %uint %11
    m.op(spirv::kOpVariable, {20, 21, 7});             // %21 = Function variable
    m.op(62, {21, 12});                                // OpStore %21 %12 (not PSB)
    CHECK(!spirv::stores_physical(m.w.data(), m.w.size()));
    Mod st = m;
    st.op(62, {11, 12});                               // OpStore %11 %12
    CHECK(spirv::stores_physical(st.w.data(), st.w.size()));
    Mod at = m;
    at.op(65, {10, 13, 11, 6});                        // %13 = OpAccessChain %10 %11 %6
    at.op(234, {kUint, 14, 13, 7, 8, 9});              // %14 = OpAtomicIAdd %uint %13 ...
    CHECK(spirv::stores_physical(at.w.data(), at.w.size()));
    // Review F9: a cooperative-matrix store through a PSB pointer (KHR 4458, NV 5360: the pointer is operand 0) is a write.
    Mod cm = m;
    cm.op(4458, {11, 12, 6});                          // OpCooperativeMatrixStoreKHR %11 %12 %layout
    CHECK(spirv::stores_physical(cm.w.data(), cm.w.size()));
    Mod cn = m;
    cn.op(5360, {11, 12, 6, 7});                       // OpCooperativeMatrixStoreNV %11 %12 %stride %colmajor
    CHECK(spirv::stores_physical(cn.w.data(), cn.w.size()));
    // Pair mode round 12 (VK_NV_cooperative_matrix2 shown): OpCooperativeMatrixStoreTensorNV (5368, the pointer is operand 0) is a write.
    Mod ct = m;
    ct.op(5368, {11, 12, 6, 7});                       // OpCooperativeMatrixStoreTensorNV %11 %12 %tensorlayout %memoryoperand
    CHECK(spirv::stores_physical(ct.w.data(), ct.w.size()));
    // An untyped PSB pointer (SPV_KHR_untyped_pointers: OpTypeUntypedPointerKHR %res %sc) is a PSB pointer type; a store through a
    // value an instruction outside the known list produced with that type (OpUntypedAccessChainKHR 4419) is a write.
    Mod un;
    un.op(4417, {30, 5349});                           // %30 = OpTypeUntypedPointerKHR PhysicalStorageBuffer
    un.op(120, {30, 31, 5});                           // %31 = OpConvertUToPtr %30 %5
    un.op(4419, {30, 32, kUint, 31, 6});               // %32 = OpUntypedAccessChainKHR %30 %uint %31 %6
    CHECK(!spirv::stores_physical(un.w.data(), un.w.size()));
    un.op(62, {32, 12});                               // OpStore %32 %12
    CHECK(spirv::stores_physical(un.w.data(), un.w.size()));
    // A truncated module is assumed to write.
    std::vector<uint32_t> bad = m.w;
    bad.push_back((5u << 16) | 62u);  // an OpStore that claims more words than the module has
    CHECK(spirv::stores_physical(bad.data(), bad.size()));
}

TEST_CASE("storage_rw: a binding is writable if any reflected pipeline writes it, unknown until reflected") {
    const VkDescriptorSetLayoutBinding b[] = {
        {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_ALL, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_ALL, nullptr},
        {5, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_ALL, nullptr},
        {6, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_ALL, nullptr},
    };
    DslInfo* dsl = DslInfo::make(b, 4);
    REQUIRE(dsl);
    CHECK(dsl->lookup(0) == BindRw::Unknown);
    CHECK(dsl->lookup(6) == BindRw::Unknown);   // not a storage binding: never reflected
    CHECK(dsl->lookup(99) == BindRw::Unknown);  // no such binding
    DslInfo* other = DslInfo::make(b, 2);
    DslInfo* sets[3] = {dsl, nullptr, other};  // set 1 is a hole (independent sets)
    PlInfo* pl = PlInfo::make(sets, 3);
    REQUIRE(pl);
    dsl->release();  // the pipeline layout keeps its own reference
    other->release();

    // pipeline 1 reads binding 0, writes binding 1
    pl->apply({{0, 0, false, false}, {0, 1, true, false}, {1, 0, true, false}, {7, 0, true, false}});  // set 1 / set 7: ignored
    CHECK(pl->set(0)->lookup(0) == BindRw::ReadOnly);
    CHECK(pl->set(0)->lookup(1) == BindRw::Writable);
    CHECK(pl->set(0)->lookup(5) == BindRw::Unknown);
    CHECK(pl->set(2)->lookup(0) == BindRw::Unknown);
    // pipeline 2 writes binding 0 and reads binding 1: the union is writable for both, sticky
    pl->apply({{0, 0, true, false}, {0, 1, false, false}, {0, 5, false, true}});
    CHECK(pl->set(0)->lookup(0) == BindRw::Writable);
    CHECK(pl->set(0)->lookup(1) == BindRw::Writable);
    CHECK(pl->set(0)->lookup(5) == BindRw::ReadOnly);
    // pipeline 3 only reads binding 0 again: still writable
    pl->apply({{0, 0, false, false}});
    CHECK(pl->set(0)->lookup(0) == BindRw::Writable);
    CHECK(pl->set(1) == nullptr);
    CHECK(pl->set(9) == nullptr);

    // A descriptor set keeps its layout alive after the layout and the pipeline layout are gone.
    DslInfo* held = pl->set(0);
    held->retain();
    pl->release();
    CHECK(held->lookup(1) == BindRw::Writable);
    held->release();
    CHECK(to_string(BindRw::Unknown) == std::string("unknown"));
    CHECK(to_string(BindRw::ReadOnly) == std::string("0"));
    CHECK(to_string(BindRw::Writable) == std::string("1"));
}

TEST_CASE("storage_rw: a write that rolls over is attributed to the following bindings (count 0 skipped)") {
    const VkDescriptorSetLayoutBinding b[] = {
        {3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2, VK_SHADER_STAGE_ALL, nullptr},
        {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3, VK_SHADER_STAGE_ALL, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 0, VK_SHADER_STAGE_ALL, nullptr},  // empty: skipped by rollover
        {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_ALL, nullptr},
    };
    DslInfo* dsl = DslInfo::make(b, 4);
    REQUIRE(dsl);
    auto at = [&](const DslInfo* d, uint32_t bnd, uint32_t el, uint32_t i) {
        uint32_t ob = 0, oe = 0;
        DslInfo::locate(d, bnd, el, i, &ob, &oe);
        return std::pair<uint32_t, uint32_t>(ob, oe);
    };
    // binding 0 elements 1..2, then binding 2 element 0 (binding 1 has none), then binding 3 elements 0..1
    CHECK(at(dsl, 0, 1, 0) == std::pair<uint32_t, uint32_t>(0, 1));
    CHECK(at(dsl, 0, 1, 1) == std::pair<uint32_t, uint32_t>(0, 2));
    CHECK(at(dsl, 0, 1, 2) == std::pair<uint32_t, uint32_t>(2, 0));
    CHECK(at(dsl, 0, 1, 3) == std::pair<uint32_t, uint32_t>(3, 0));
    CHECK(at(dsl, 0, 1, 4) == std::pair<uint32_t, uint32_t>(3, 1));
    // no layout, or a binding it does not have: no rollover
    CHECK(at(nullptr, 0, 1, 4) == std::pair<uint32_t, uint32_t>(0, 5));
    CHECK(at(dsl, 9, 0, 2) == std::pair<uint32_t, uint32_t>(9, 2));
    std::vector<std::array<uint32_t, 4>> segs;  // binding, first element, count, index of the first in the write
    DslInfo::segments(dsl, 0, 1, 5, [&](uint32_t bnd, uint32_t first, uint32_t count, uint32_t base) { segs.push_back({bnd, first, count, base}); });
    REQUIRE(segs.size() == 3);
    CHECK(segs[0] == std::array<uint32_t, 4>{0, 1, 2, 0});
    CHECK(segs[1] == std::array<uint32_t, 4>{2, 0, 1, 2});
    CHECK(segs[2] == std::array<uint32_t, 4>{3, 0, 2, 3});
    CHECK(dsl->type(2) == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
    dsl->release();
}

TEST_CASE("storage_rw: the per-set record of upload-class storage entries") {
    const VkDescriptorSetLayoutBinding b[] = {
        {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2, VK_SHADER_STAGE_ALL, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2, VK_SHADER_STAGE_ALL, nullptr},
    };
    DslInfo* dsl = DslInfo::make(b, 2);
    REQUIRE(dsl);
    SetRecord r;
    UploadEntry e;
    e.binding = 0;
    e.elem = 1;
    e.alloc_id = 7;
    r.put(e);
    e.binding = 1;
    e.elem = 0;
    e.alloc_id = 8;
    r.put(e);
    e.alloc_id = 9;  // same slot: replaces
    r.put(e);
    REQUIRE(r.entries.size() == 2);
    // entries inside a rolled-over range, with their index in that range
    std::vector<std::pair<uint32_t, uint32_t>> seen;  // alloc id, index
    r.in_range(dsl, 0, 1, 2, [&](const UploadEntry& x, uint32_t i) { seen.push_back({x.alloc_id, i}); });
    REQUIRE(seen.size() == 2);
    CHECK(seen[0] == std::pair<uint32_t, uint32_t>(7, 0));
    CHECK(seen[1] == std::pair<uint32_t, uint32_t>(9, 1));
    // overwriting binding 0 element 1 .. binding 1 element 0 (rollover) drops both
    CHECK(r.erase(dsl, 0, 1, 2) == 2);
    CHECK(r.entries.empty());
    dsl->release();
}

TEST_CASE("storage_rw: writability changes bump the generation and report mutable bindings") {
    const VkDescriptorSetLayoutBinding b[] = {
        {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_ALL, nullptr},
        {1, VK_DESCRIPTOR_TYPE_MUTABLE_EXT, 4, VK_SHADER_STAGE_ALL, nullptr},
    };
    DslInfo* dsl = DslInfo::make(b, 2);
    REQUIRE(dsl);
    DslInfo* sets[1] = {dsl};
    PlInfo* pl = PlInfo::make(sets, 1);
    REQUIRE(pl);
    std::vector<std::pair<uint32_t, BindRw>> changes;
    auto cb = [&](const DslInfo&, uint32_t bnd, BindRw now) { changes.push_back({bnd, now}); };
    const uint32_t g0 = storage_rw_gen().load();
    pl->apply({{0, 1, false, false}}, cb);
    CHECK(storage_rw_gen().load() != g0);
    REQUIRE(changes.size() == 1);
    CHECK(changes[0] == std::pair<uint32_t, BindRw>(1, BindRw::ReadOnly));
    CHECK(dsl->is_mutable(1));
    CHECK_FALSE(dsl->is_mutable(0));
    const uint32_t g1 = storage_rw_gen().load();
    pl->apply({{0, 1, false, false}}, cb);  // no change: no bump, no callback
    CHECK(storage_rw_gen().load() == g1);
    CHECK(changes.size() == 1);
    pl->apply({{0, 1, true, false}}, cb);
    REQUIRE(changes.size() == 2);
    CHECK(changes[1] == std::pair<uint32_t, BindRw>(1, BindRw::Writable));
    CHECK(dsl->id() != 0);
    pl->release();
    dsl->release();
}

// ---- malformed modules (tests/fuzz/fuzz_spirv.cpp): one id declared as several kinds must never index past the id table ----

TEST_CASE("spirv: a pointer id later redeclared as a variable keeps its pointee (no read past the id table)") {
    // %2 = OpTypePointer StorageBuffer %3, %4 = OpVariable %2 StorageBuffer (set 0 binding 0), then %2 again as a variable
    // whose storage class (0x40000000) used to overwrite the pointer's pointee: ids[0x40000000] was then read.
    Mod m = base();
    m.decorate(10, spirv::kDecBlock);
    m.op(spirv::kOpTypeStruct, {10, kRtArr});
    m.op(spirv::kOpTypePointer, {20, spirv::kScStorageBuffer, 10});
    m.binding(30, 0, 0);
    m.op(spirv::kOpVariable, {20, 30, spirv::kScStorageBuffer});
    m.op(spirv::kOpVariable, {kUint, 20, 0x40000000u});
    bool ok = false;
    const auto r = reflect(m.w, &ok);
    CHECK(ok);
    REQUIRE(r.size() == 1);  // %30 is still a writable storage buffer through %20's original pointee
    CHECK(r[0].writable);
}

TEST_CASE("spirv: a variable id later redeclared as a struct or a pointer keeps its type (no read past the id table)") {
    // %30 = OpVariable %20 StorageBuffer, then %30 = OpTypeStruct with 60000 members: the member count used to replace the
    // variable's type id, and ids[60000] was read with a bound of 256.
    Mod m = base();
    m.decorate(10, spirv::kDecBlock);
    m.op(spirv::kOpTypeStruct, {10, kRtArr});
    m.op(spirv::kOpTypePointer, {20, spirv::kScStorageBuffer, 10});
    m.binding(30, 0, 0);
    m.op(spirv::kOpVariable, {20, 30, spirv::kScStorageBuffer});
    std::vector<uint32_t> st(60001, kUint);
    st[0] = 30;
    m.w.push_back(static_cast<uint32_t>((st.size() + 1) << 16) | spirv::kOpTypeStruct);
    m.w.insert(m.w.end(), st.begin(), st.end());
    bool ok = false;
    auto r = reflect(m.w, &ok);
    CHECK(ok);
    CHECK(r.size() == 1);
    // The same with a pointer declaration over the variable id (storage class 0x7fffffff, an out-of-range "type").
    Mod p = base();
    p.decorate(10, spirv::kDecBlock);
    p.op(spirv::kOpTypeStruct, {10, kRtArr});
    p.op(spirv::kOpTypePointer, {20, spirv::kScStorageBuffer, 10});
    p.binding(30, 0, 0);
    p.op(spirv::kOpVariable, {20, 30, spirv::kScStorageBuffer});
    p.op(spirv::kOpTypePointer, {30, 0x7fffffffu, 10});
    r = reflect(p.w, &ok);
    CHECK(ok);
    CHECK(r.size() == 1);
}

TEST_CASE("spirv: the id table is sized by the ids the module uses, not by a huge header bound") {
    // A valid 5-word module claiming the largest accepted bound: nothing to reflect, and no 4M-entry table.
    const std::vector<uint32_t> w{spirv::kMagic, 0x00010500u, 0u, spirv::kMaxBound, 0u};
    bool ok = false;
    CHECK(reflect(w, &ok).empty());
    CHECK(ok);
    // Ids at the bound are still refused, ids below it accepted, whatever the table size.
    Mod m;
    m.w[3] = spirv::kMaxBound;
    m.decorate(spirv::kMaxBound - 1, spirv::kDecBlock);
    CHECK(reflect(m.w, &ok).empty());
    CHECK(ok);
    m.decorate(spirv::kMaxBound, spirv::kDecBlock);
    (void)reflect(m.w, &ok);
    CHECK_FALSE(ok);
}

TEST_CASE("spirv: has_capability reads the leading OpCapability block only (Stage 2b P5, kFlagPipeBda)") {
    using namespace wdb::mirror::spirv;
    const uint32_t cap = (2u << 16) | kOpCapability;
    std::vector<uint32_t> w{kMagic, 0x00010500u, 0u, 16u, 0u, cap, 1u /* Shader */, cap, kCapPhysicalStorageBufferAddresses};
    CHECK(has_capability(w.data(), w.size(), kCapPhysicalStorageBufferAddresses));
    CHECK(!has_capability(w.data(), w.size(), 4u));
    // The same number after the capability section (an operand of another instruction) is not a capability.
    std::vector<uint32_t> v{kMagic, 0x00010500u, 0u, 16u, 0u, cap, 1u, (3u << 16) | 14u /* OpMemoryModel */, 5348u, 1u, cap, kCapPhysicalStorageBufferAddresses};
    CHECK(!has_capability(v.data(), v.size(), kCapPhysicalStorageBufferAddresses));
    // Truncated or not SPIR-V.
    CHECK(!has_capability(w.data(), 7, kCapPhysicalStorageBufferAddresses));
    w[0] = 0;
    CHECK(!has_capability(w.data(), w.size(), kCapPhysicalStorageBufferAddresses));
    CHECK(!has_capability(nullptr, 0, 1));
}

// ---- P4-DIAG S: the stores= scan (PAIR_PIPEHASH): which kinds of store a module holds; anything unclassified counts as a writer ----
namespace {
struct Stores { bool ssbo, texel, img, bda, atom; };
Stores scan(const Mod& m) {
    const spirv::StoreScan s = spirv::scan_stores(m.w.data(), m.w.size());
    return {s.ssbo, s.texel, s.img, s.bda, s.atom};
}
bool same(const Stores& a, const Stores& b) { return a.ssbo == b.ssbo && a.texel == b.texel && a.img == b.img && a.bda == b.bda && a.atom == b.atom; }
// ids: 2 uint, 10 SB pointer to uint, 11 SB variable (a uint through a pointer type of its own), 12 access chain
Mod sb_mod() {
    Mod m;
    m.op(21, {kUint, 32, 0});
    m.op(spirv::kOpTypePointer, {10, 12, kUint});  // StorageBuffer pointer to uint
    m.op(spirv::kOpVariable, {10, 11, 12});        // a pointer-typed variable of StorageBuffer class (the scan needs no block)
    m.op(65, {10, 13, 11, 5});                     // %13 = OpAccessChain %10 %11 %5
    return m;
}
// ids: 2 uint, 20 image type, 21 pointer to it (UniformConstant), 22 variable, 23 loaded image, 24 coordinate (a plain id)
Mod image_mod(uint32_t dim) {
    Mod m;
    m.op(21, {kUint, 32, 0});
    m.op(spirv::kOpTypeImage, {20, kUint, dim, 0, 0, 0, 2, 0});
    m.op(spirv::kOpTypePointer, {21, 0, 20});
    m.op(spirv::kOpVariable, {21, 22, 0});
    m.op(61, {20, 23, 22});                        // %23 = OpLoad %20 %22
    return m;
}
}  // namespace

TEST_CASE("stores scan: a store through a StorageBuffer access chain is ssbo only") {
    Mod m = sb_mod();
    CHECK(same(scan(m), {false, false, false, false, false}));
    m.op(62, {13, 5});  // OpStore %13 %5
    CHECK(same(scan(m), {true, false, false, false, false}));
}

TEST_CASE("stores scan: an atomic on an SSBO is ssbo and atom") {
    Mod m = sb_mod();
    m.op(234, {kUint, 14, 13, 6, 7, 8});  // %14 = OpAtomicIAdd %uint %13 ...
    CHECK(same(scan(m), {true, false, false, false, true}));
}

TEST_CASE("stores scan: OpImageWrite on a Dim=Buffer image is texel, on a 2D storage image img") {
    Mod buf = image_mod(spirv::kDimBuffer);
    CHECK(same(scan(buf), {false, false, false, false, false}));  // loaded, not written
    buf.op(99, {23, 24, 24});                                       // OpImageWrite %23 %coord %texel
    CHECK(same(scan(buf), {false, true, false, false, false}));
    Mod two = image_mod(1);  // Dim 2D
    two.op(99, {23, 24, 24});
    CHECK(same(scan(two), {false, false, true, false, false}));
}

TEST_CASE("stores scan: OpImageTexelPointer plus an atomic is texel / img and atom") {
    for (uint32_t dim : {spirv::kDimBuffer, 1u}) {
        Mod m = image_mod(dim);
        m.op(spirv::kOpTypePointer, {30, 11, kUint});  // Image-class pointer to uint
        m.op(60, {30, 31, 22, 5, 6});                  // %31 = OpImageTexelPointer %30 %22 %coord %sample
        CHECK(same(scan(m), {false, false, false, false, false}));  // a pointer made, nothing done through it
        m.op(234, {kUint, 32, 31, 6, 7, 8});            // OpAtomicIAdd through it
        CHECK(same(scan(m), {false, dim == spirv::kDimBuffer, dim != spirv::kDimBuffer, false, true}));
    }
}

TEST_CASE("stores scan: a store through a buffer device address is bda; an atomic on Workgroup memory is nothing") {
    Mod m;
    m.op(21, {kUint, 32, 0});
    m.op(spirv::kOpTypePointer, {10, 5349, kUint});
    m.op(120, {10, 11, 5});  // OpConvertUToPtr
    m.op(62, {11, 5});
    CHECK(same(scan(m), {false, false, false, true, false}));
    Mod wg;
    wg.op(21, {kUint, 32, 0});
    wg.op(spirv::kOpTypePointer, {10, 4, kUint});  // Workgroup
    wg.op(spirv::kOpVariable, {10, 11, 4});
    wg.op(234, {kUint, 12, 11, 6, 7, 8});
    CHECK(same(scan(wg), {false, false, false, false, false}));
}

TEST_CASE("stores scan: a read-only module scans clean") {
    Mod m = image_mod(1);
    m.op(61, {kUint, 40, 22});  // loads only
    CHECK(same(scan(m), {false, false, false, false, false}));
    CHECK(same(scan(sb_mod()), {false, false, false, false, false}));
}

TEST_CASE("stores scan: anything the scan cannot classify counts as a writer") {
    // an image written through a value of no known type (its id is never defined): texel and img both
    Mod u = image_mod(1);
    u.op(99, {90, 24, 24});
    CHECK(same(scan(u), {false, true, true, false, false}));
    // an image value whose type is not an image type
    Mod nt = image_mod(1);
    nt.op(61, {kUint, 41, 22});
    nt.op(99, {41, 24, 24});
    CHECK(same(scan(nt), {false, true, true, false, false}));
    // an atomic through a pointer the scan never saw made
    Mod ua = sb_mod();
    ua.op(234, {kUint, 14, 91, 6, 7, 8});
    CHECK(scan(ua).atom);
    // an unknown opcode (an extension's) with a result type: the value it makes is classified by its type, an image write through it is img
    Mod ex = image_mod(1);
    ex.op(5000, {20, 42, 23});
    ex.op(99, {42, 24, 24});
    CHECK(same(scan(ex), {false, false, true, false, false}));
    // an image-pointer atomic whose image pointer has no known type
    Mod ut = image_mod(1);
    ut.op(spirv::kOpTypePointer, {30, 11, kUint});
    ut.op(60, {30, 31, 92, 5, 6});
    ut.op(234, {kUint, 32, 31, 6, 7, 8});
    CHECK(same(scan(ut), {false, true, true, false, true}));
    // malformed: no module at all, a truncated instruction, a bad header
    CHECK(spirv::scan_stores(nullptr, 0).ssbo);
    Mod bad = image_mod(1);
    bad.w.push_back((5u << 16) | 99u);
    const spirv::StoreScan b = spirv::scan_stores(bad.w.data(), bad.w.size());
    CHECK((b.ssbo && b.texel && b.img && b.bda && b.atom));
    Mod hdr = image_mod(1);
    hdr.w[0] = 0;
    const spirv::StoreScan h = spirv::scan_stores(hdr.w.data(), hdr.w.size());
    CHECK((h.ssbo && h.texel && h.img && h.bda && h.atom));
}

TEST_CASE("stores scan: it changes nothing about the writer rule (module_may_write_buffer inputs)") {
    // the scan only reads: reflect_storage and stores_physical give the same answers before and after it
    Mod m = sb_mod();
    m.op(62, {13, 5});
    std::vector<StorageBinding> a, b;
    const bool ra = spirv::reflect_storage(m.w.data(), m.w.size(), &a);
    const bool pa = spirv::stores_physical(m.w.data(), m.w.size());
    (void)spirv::scan_stores(m.w.data(), m.w.size());
    const bool rb = spirv::reflect_storage(m.w.data(), m.w.size(), &b);
    CHECK(ra == rb);
    CHECK(a.size() == b.size());
    CHECK(pa == spirv::stores_physical(m.w.data(), m.w.size()));
}
