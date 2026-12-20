// Unit tests for the generated mirror-mode code (src/generated/mirror_*.cpp) and its runtime contract
// (src/layer/mirror/runtime.h). The generated entry points run against a fake pair of devices: dispatch
// tables of recording functions, wired up through the hooks stubbed in mirror_stubs.cpp.
#include "common/sigdefer.h"
#include "doctest/doctest.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "common/log.h"
#include "generated/mirror_cmds.h"
#include "generated/mirror_unwrap.h"
#include "layer/mirror/hetero_pair.h"

namespace wdb::mirror::test {
extern MirrorDevice g_md;
struct HeteroFail {
    uint32_t cmd;
    VkResult rb;
    bool create;
};
extern std::vector<HeteroFail> g_hetero_failed;
extern VkuDeviceDispatchTable g_tab[2];
extern CbState g_cb;
extern std::vector<CbState*> g_cb_more;
extern int g_ext_freed;
extern std::vector<uint32_t> g_shadow_writes;
extern std::vector<std::pair<const Wrapped*, GpuWriteKind>> g_gpu_writes;
extern std::vector<const Wrapped*> g_fb_noted;
struct StorageBind {
    const Wrapped* set;
    const Wrapped* push_layout;
    uint32_t push_set, binding, elem;
    VkDescriptorType type;
    const Wrapped* res;
    VkDeviceSize off, range;
};
extern std::vector<StorageBind> g_storage_binds;
extern const DslInfo* g_dsl;
extern std::vector<std::array<uint32_t, 3>> g_slots_cleared;
extern std::vector<VkCopyDescriptorSet> g_copies;
extern std::vector<std::pair<const Wrapped*, uint32_t>> g_bound;
extern uint64_t g_redirect_real;
extern int g_redirect_calls;
extern bool g_defer_b;
extern std::vector<Deferred> g_deferred;
extern bool g_b_out_of_use;
extern int g_b_calls_noted;
extern VkCommandBuffer g_xfer_cb[2];
extern bool g_xfer_ok[2];
extern int g_xfer_calls[2];
struct XferExec {
    uint32_t d;
    std::vector<VkCommandBuffer> cbs;
};
extern std::vector<XferExec> g_xfer_exec;
}  // namespace wdb::mirror::test

using namespace wdb::mirror;

namespace {

// ---- fake devices ---------------------------------------------------------------------------------
VkDevice const kDevA = reinterpret_cast<VkDevice>(static_cast<uintptr_t>(0x1000));
VkDevice const kDevB = reinterpret_cast<VkDevice>(static_cast<uintptr_t>(0x2000));
VkCommandBuffer const kCbA = reinterpret_cast<VkCommandBuffer>(static_cast<uintptr_t>(0x3000));
VkCommandBuffer const kCbB = reinterpret_cast<VkCommandBuffer>(static_cast<uintptr_t>(0x4000));

uint32_t side(VkDevice d) { return d == kDevA ? 0u : 1u; }
uint32_t side(VkCommandBuffer c) { return c == kCbA ? 0u : 1u; }

// What the fake driver functions saw.
struct Seen {
    int calls[2];
    std::vector<uint64_t> handles[2];  // handles/ints a function chose to record
    const void* ptr[2];
    uint32_t count[2];
    void clear() {
        for (uint32_t i = 0; i < 2; ++i) {
            calls[i] = 0;
            handles[i].clear();
            ptr[i] = nullptr;
            count[i] = 0;
        }
    }
};
Seen s_barrier, s_begin, s_end, s_draw, s_viewport, s_bindpipe, s_fill, s_create_view, s_destroy_view, s_create_gfx, s_destroy_pipe,
    s_update_sets, s_create_sampler;
VkResult g_create_view_result[2];
VkResult g_create_gfx_result[2];
uint64_t g_next_real = 0;
std::vector<std::pair<uint32_t, uint64_t>> g_destroy_order;  // (side, handle) of DestroyImageView

// Copy of a VkRenderingInfo as seen by a device.
struct BeginSeen {
    std::vector<uint64_t> color, resolve;
    uint64_t depth = 0, depth_resolve = 0, shading_rate = 0;
} g_begin[2];

template <class H>
H real(uint64_t v) {
    return handle_from<H>(v);
}
template <class H>
uint64_t bits(H h) {
    return handle_bits(h);
}

VKAPI_ATTR void VKAPI_CALL fake_barrier2(VkCommandBuffer cb, const VkDependencyInfo* di) {
    const uint32_t s = side(cb);
    ++s_barrier.calls[s];
    s_barrier.count[s] = di->imageMemoryBarrierCount;
    s_barrier.ptr[s] = di;
    for (uint32_t i = 0; i < di->imageMemoryBarrierCount; ++i) s_barrier.handles[s].push_back(bits(di->pImageMemoryBarriers[i].image));
    for (uint32_t i = 0; i < di->bufferMemoryBarrierCount; ++i) s_barrier.handles[s].push_back(bits(di->pBufferMemoryBarriers[i].buffer));
}
VKAPI_ATTR void VKAPI_CALL fake_begin_rendering(VkCommandBuffer cb, const VkRenderingInfo* ri) {
    const uint32_t s = side(cb);
    ++s_begin.calls[s];
    BeginSeen& b = g_begin[s];
    b = BeginSeen{};
    for (uint32_t i = 0; i < ri->colorAttachmentCount; ++i) {
        b.color.push_back(bits(ri->pColorAttachments[i].imageView));
        b.resolve.push_back(bits(ri->pColorAttachments[i].resolveImageView));
    }
    if (ri->pDepthAttachment) {
        b.depth = bits(ri->pDepthAttachment->imageView);
        b.depth_resolve = bits(ri->pDepthAttachment->resolveImageView);
    }
    for (auto* n = static_cast<const VkBaseInStructure*>(ri->pNext); n; n = n->pNext)
        if (n->sType == VK_STRUCTURE_TYPE_RENDERING_FRAGMENT_SHADING_RATE_ATTACHMENT_INFO_KHR)
            b.shading_rate = bits(reinterpret_cast<const VkRenderingFragmentShadingRateAttachmentInfoKHR*>(n)->imageView);
}
VKAPI_ATTR void VKAPI_CALL fake_end_rendering(VkCommandBuffer cb) { ++s_end.calls[side(cb)]; }
VKAPI_ATTR void VKAPI_CALL fake_draw(VkCommandBuffer cb, uint32_t, uint32_t, uint32_t, uint32_t) { ++s_draw.calls[side(cb)]; }
VKAPI_ATTR void VKAPI_CALL fake_set_viewport(VkCommandBuffer cb, uint32_t, uint32_t, const VkViewport* v) {
    ++s_viewport.calls[side(cb)];
    s_viewport.ptr[side(cb)] = v;
}
VKAPI_ATTR void VKAPI_CALL fake_bind_pipeline(VkCommandBuffer cb, VkPipelineBindPoint, VkPipeline p) {
    ++s_bindpipe.calls[side(cb)];
    s_bindpipe.handles[side(cb)].push_back(bits(p));
}
VKAPI_ATTR void VKAPI_CALL fake_fill_buffer(VkCommandBuffer cb, VkBuffer b, VkDeviceSize, VkDeviceSize, uint32_t) {
    ++s_fill.calls[side(cb)];
    s_fill.handles[side(cb)].push_back(bits(b));
}
VKAPI_ATTR VkResult VKAPI_CALL fake_create_view(VkDevice d, const VkImageViewCreateInfo* ci, const VkAllocationCallbacks*, VkImageView* out) {
    const uint32_t s = side(d);
    ++s_create_view.calls[s];
    s_create_view.handles[s].push_back(bits(ci->image));
    if (g_create_view_result[s] >= 0) *out = real<VkImageView>(++g_next_real + (s ? 0xB0000u : 0xA0000u));
    return g_create_view_result[s];
}
VKAPI_ATTR void VKAPI_CALL fake_destroy_view(VkDevice d, VkImageView v, const VkAllocationCallbacks*) {
    ++s_destroy_view.calls[side(d)];
    g_destroy_order.emplace_back(side(d), bits(v));
}
VKAPI_ATTR VkResult VKAPI_CALL fake_create_gfx(VkDevice d, VkPipelineCache, uint32_t n, const VkGraphicsPipelineCreateInfo* cis,
                                               const VkAllocationCallbacks*, VkPipeline* out) {
    const uint32_t s = side(d);
    ++s_create_gfx.calls[s];
    s_create_gfx.count[s] = n;
    for (uint32_t i = 0; i < n; ++i) {
        s_create_gfx.handles[s].push_back(bits(cis[i].layout));
        if (g_create_gfx_result[s] >= 0) out[i] = real<VkPipeline>(++g_next_real + (s ? 0xB0000u : 0xA0000u));
    }
    return g_create_gfx_result[s];
}
VKAPI_ATTR void VKAPI_CALL fake_destroy_pipe(VkDevice d, VkPipeline p, const VkAllocationCallbacks*) {
    ++s_destroy_pipe.calls[side(d)];
    s_destroy_pipe.handles[side(d)].push_back(bits(p));
}
VKAPI_ATTR void VKAPI_CALL fake_update_sets(VkDevice d, uint32_t nw, const VkWriteDescriptorSet* w, uint32_t, const VkCopyDescriptorSet*) {
    const uint32_t s = side(d);
    ++s_update_sets.calls[s];
    s_update_sets.count[s] = nw;
    for (uint32_t i = 0; i < nw; ++i) s_update_sets.handles[s].push_back(bits(w[i].dstSet));
}
VKAPI_ATTR VkResult VKAPI_CALL fake_create_bview(VkDevice d, const VkBufferViewCreateInfo*, const VkAllocationCallbacks*, VkBufferView* out) {
    *out = real<VkBufferView>(++g_next_real + (side(d) ? 0xB0000u : 0xA0000u));
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL fake_create_fb(VkDevice d, const VkFramebufferCreateInfo*, const VkAllocationCallbacks*, VkFramebuffer* out) {
    *out = real<VkFramebuffer>(++g_next_real + (side(d) ? 0xB0000u : 0xA0000u));
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL fake_push_desc(VkCommandBuffer, VkPipelineBindPoint, VkPipelineLayout, uint32_t, uint32_t, const VkWriteDescriptorSet*) {}
VKAPI_ATTR VkResult VKAPI_CALL fake_create_sampler(VkDevice d, const VkSamplerCreateInfo*, const VkAllocationCallbacks*, VkSampler* out) {
    ++s_create_sampler.calls[side(d)];
    *out = real<VkSampler>(++g_next_real + (side(d) ? 0xB0000u : 0xA0000u));
    return VK_SUCCESS;
}

// Wrappers the test created; released at scope end.
struct Pool {
    std::vector<Wrapped*> all;
    template <class H>
    H make(uint64_t a, uint64_t b, uint8_t mask = kMaskBoth) {
        H h = new_wrapped<H>(a, b, mask);
        all.push_back(as_wrapped(h));
        return h;
    }
    ~Pool() {
        for (Wrapped* w : all) release_wrapped(w);
    }
};

// Fresh fake device pair, hooked up for every test that calls generated entry points.
struct Fixture {
    Fixture() {
        for (Seen* s : {&s_barrier, &s_begin, &s_end, &s_draw, &s_viewport, &s_bindpipe, &s_fill, &s_create_view, &s_destroy_view,
                        &s_create_gfx, &s_destroy_pipe, &s_update_sets, &s_create_sampler})
            s->clear();
        g_destroy_order.clear();
        g_create_view_result[0] = g_create_view_result[1] = VK_SUCCESS;
        g_create_gfx_result[0] = g_create_gfx_result[1] = VK_SUCCESS;
        g_begin[0] = g_begin[1] = BeginSeen{};
        test::g_shadow_writes.clear();
        test::g_gpu_writes.clear();
        test::g_fb_noted.clear();
        test::g_storage_binds.clear();
        test::g_dsl = nullptr;
        test::g_slots_cleared.clear();
        test::g_copies.clear();
        test::g_bound.clear();
        test::g_redirect_real = 0;
        test::g_redirect_calls = 0;
        test::g_defer_b = false;
        test::g_deferred.clear();
        test::g_b_out_of_use = false;
        test::g_b_calls_noted = 0;
        g_b_degraded.store(false);
        test::g_md = MirrorDevice{};
        test::g_md.dev[0] = kDevA;
        test::g_md.dev[1] = kDevB;
        for (uint32_t i = 0; i < 2; ++i) {
            test::g_tab[i] = VkuDeviceDispatchTable{};
            VkuDeviceDispatchTable& t = test::g_tab[i];
            t.CmdPipelineBarrier2 = fake_barrier2;
            t.CmdBeginRendering = fake_begin_rendering;
            t.CmdEndRendering = fake_end_rendering;
            t.CmdDraw = fake_draw;
            t.CmdSetViewport = fake_set_viewport;
            t.CmdBindPipeline = fake_bind_pipeline;
            t.CmdFillBuffer = fake_fill_buffer;
            t.CreateImageView = fake_create_view;
            t.DestroyImageView = fake_destroy_view;
            t.CreateGraphicsPipelines = fake_create_gfx;
            t.DestroyPipeline = fake_destroy_pipe;
            t.UpdateDescriptorSets = fake_update_sets;
            t.CreateSampler = fake_create_sampler;
            t.CreateBufferView = fake_create_bview;
            t.CreateFramebuffer = fake_create_fb;
            t.CmdPushDescriptorSetKHR = fake_push_desc;
            test::g_md.tab[i] = &t;
        }
        test::g_cb = CbState{};
        test::g_cb_more.clear();
        test::g_cb.dev = &test::g_md;
        test::g_cb.cb[0] = kCbA;
        test::g_cb.cb[1] = kCbB;
        test::g_cb.b_active = true;
        test::g_ext_freed = 0;
    }
};

uint64_t drops(uint32_t id, DropReason r) { return drop_count(id, r); }

VkImageMemoryBarrier2 image_barrier(VkImage img) {
    VkImageMemoryBarrier2 b{};
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
    b.image = img;
    return b;
}

}  // namespace

// ---------------------------------------------------------------------------------------------------
TEST_CASE("mirror: wrapper layout and magic") {
    static_assert(sizeof(Wrapped) == 32);
    Pool p;
    VkBuffer b = p.make<VkBuffer>(0xA1, 0xB1);
    Wrapped* w = as_wrapped(b);
    CHECK(w->real[0] == 0xA1);
    CHECK(w->real[1] == 0xB1);
    CHECK(w->magic_type == (kWrapMagic | static_cast<uint32_t>(WrapType::VkBuffer)));
    CHECK(w->mask == kMaskBoth);

    UnwrapCtx c("test", kCmd_vkCmdDraw);
    CHECK(bits(unwrap_h(b, 0, c)) == 0xA1);
    CHECK(bits(unwrap_h(b, 1, c)) == 0xB1);
    CHECK(c.ok());
    CHECK(unwrap_h(VkBuffer{}, 1, c) == VK_NULL_HANDLE);  // null stays null
    CHECK(c.ok());

    // A wrapper of another type is a bad magic: dropped, error recorded.
    VkImage img = p.make<VkImage>(1, 2);
    UnwrapCtx bad("test", kCmd_vkCmdDraw);
    CHECK(unwrap_h(reinterpret_cast<VkBuffer>(img), 0, bad) == VK_NULL_HANDLE);
    CHECK(bad.err == VK_ERROR_UNKNOWN);
    CHECK(bad.err_reason == DropReason::BadMagic);
}

TEST_CASE("mirror: arena refuses sizes it cannot represent, and releases every block exactly once with the allocator that made it") {
    static size_t allocs, frees;
    static void* seen[64];
    allocs = frees = 0;
    ArenaHooks saved = arena_hooks();
    arena_hooks().alloc = [](size_t n) -> void* {
        void* p = std::malloc(n);
        if (!p) return p;
        if (allocs < 64) seen[allocs] = p;
        ++allocs;
        return p;
    };
    arena_hooks().release = [](void* p) {
        // Every pointer handed to release came from alloc, and none is released twice.
        bool known = false;
        for (size_t i = 0; i < allocs && i < 64; ++i)
            if (seen[i] == p) {
                known = true;
                seen[i] = nullptr;
            }
        CHECK(known);
        ++frees;
        std::free(p);
    };
    {
        Arena a;
        // A request near SIZE_MAX used to wrap in the 16-byte rounding and come back as a 16-byte allocation.
        CHECK(a.alloc(SIZE_MAX) == nullptr);
        CHECK(a.alloc(SIZE_MAX - 3) == nullptr);
        CHECK(a.alloc(SIZE_MAX / 2 + 1) == nullptr);
        CHECK(a.alloc_array<uint64_t>(SIZE_MAX / 8) == nullptr);
        CHECK(a.live() == 0);
        // Rewinds never free: nested marks, spills into new blocks, rewinds, then the destructor releases each block once.
        Arena::Mark m0 = a.mark();
        a.alloc(100);
        Arena::Mark m1 = a.mark();
        a.alloc(Arena::kFirstBlock);
        a.alloc(5 * Arena::kFirstBlock);
        a.rewind(m1);
        a.alloc(3 * Arena::kFirstBlock);
        a.rewind(m0);
        a.alloc(16);
        CHECK(frees == 0);
        a.release_all();  // what ~Arena does; the destructor then finds nothing left
        CHECK(frees == allocs);
        CHECK(a.block_count() == 0);
        void* again = a.alloc(32);  // usable after release_all (a late call on a thread whose arena was released)
        CHECK(again != nullptr);
    }
    CHECK(frees == allocs);
    arena_hooks() = saved;
}

TEST_CASE("mirror: arena rewinds, nests, and does not touch the heap once warm") {
    static size_t allocs, frees;
    allocs = frees = 0;
    ArenaHooks saved = arena_hooks();
    arena_hooks().alloc = [](size_t n) -> void* {
        ++allocs;
        return std::malloc(n);
    };
    arena_hooks().release = [](void* p) {
        ++frees;
        std::free(p);
    };
    {
        Arena a;
        CHECK(allocs == 0);  // lazy
        void* p0 = a.alloc(100);
        REQUIRE(p0 != nullptr);
        CHECK(allocs == 1);
        CHECK(a.capacity() == Arena::kFirstBlock);

        // A mixed-size pattern, including one that spills into a second and third block.
        auto pattern = [&] {
            Arena::Mark m = a.mark();
            for (int i = 0; i < 20; ++i) a.alloc(1000 + static_cast<size_t>(i) * 37);
            a.alloc(Arena::kFirstBlock);  // forces a second block
            a.alloc(3 * Arena::kFirstBlock);  // and a third, larger one
            a.rewind(m);
        };
        pattern();  // warm-up
        const size_t warm_allocs = allocs;
        const size_t warm_cap = a.capacity();
        CHECK(a.block_count() >= 3);
        for (int i = 0; i < 1000; ++i) pattern();
        CHECK(allocs == warm_allocs);  // no heap use once warm
        CHECK(a.capacity() == warm_cap);
        CHECK(a.high_water() >= 4 * Arena::kFirstBlock);

        // Nesting: an inner rewind leaves the outer allocations alone and hands the same memory out again.
        Arena::Mark outer = a.mark();
        auto* o1 = static_cast<unsigned char*>(a.alloc(256));
        std::memset(o1, 0xAB, 256);
        Arena::Mark inner = a.mark();
        void* i1 = a.alloc(512);
        a.rewind(inner);
        void* i2 = a.alloc(512);
        CHECK(i1 == i2);
        CHECK(o1[0] == 0xAB);
        CHECK(o1[255] == 0xAB);
        a.rewind(outer);
        CHECK(a.live() == outer.live);
    }
    CHECK(frees == allocs);  // every block is returned on destruction

    // ArenaScope on the thread arena: warm once, then a generated command is heap-free.
    Fixture fx;
    Pool pool;
    VkImage img = pool.make<VkImage>(0xA1, 0xB1);
    VkImageMemoryBarrier2 ib = image_barrier(img);
    VkDependencyInfo di{};
    di.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
    di.imageMemoryBarrierCount = 1;
    di.pImageMemoryBarriers = &ib;
    mirror_vkCmdPipelineBarrier2(kCbA, &di);  // warm-up
    const size_t before = allocs;
    const size_t live = thread_arena().live();
    for (int i = 0; i < 100; ++i) mirror_vkCmdPipelineBarrier2(kCbA, &di);
    CHECK(allocs == before);
    CHECK(thread_arena().live() == live);  // each call rewound its scope
    {
        ArenaScope outer_scope;
        void* a1 = thread_arena().alloc(64);
        {
            ArenaScope inner_scope;
            thread_arena().alloc(128);
        }
        void* a2 = thread_arena().alloc(128);
        CHECK(a1 != a2);
    }
    CHECK(thread_arena().live() == live);
    arena_hooks() = saved;
}

TEST_CASE("mirror: pNext walker strips unknown and not-allowed sTypes, counts and logs once") {
    Pool pool;
    std::vector<std::string> lines;
    wdb::log::set_sink([&](const std::string& s) { lines.push_back(s); });

    VkSamplerYcbcrConversion conv = pool.make<VkSamplerYcbcrConversion>(0xA77, 0xB77);
    VkSamplerYcbcrConversionInfo yc{};
    yc.sType = VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO;
    yc.conversion = conv;
    VkImageViewUsageCreateInfo usage{};
    usage.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO;
    VkBaseOutStructure unknown{};
    unknown.sType = static_cast<VkStructureType>(0x7FFF0001);
    VkPhysicalDeviceDescriptorBufferFeaturesEXT hidden{};  // known, but a hidden extension
    hidden.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_FEATURES_EXT;
    yc.pNext = &unknown;
    unknown.pNext = reinterpret_cast<VkBaseOutStructure*>(&hidden);
    hidden.pNext = &usage;

    const StypeInfo* info = find_stype(static_cast<uint32_t>(hidden.sType));
    REQUIRE(info != nullptr);
    CHECK_FALSE(info->allowed);
    CHECK(find_stype(0x7FFF0001) == nullptr);
    CHECK(find_stype(static_cast<uint32_t>(usage.sType))->allowed);

    for (uint32_t d = 0; d < 2; ++d) {
        UnwrapCtx c("vkTestCmd", kCmd_vkCmdDraw);
        auto* out = static_cast<const VkSamplerYcbcrConversionInfo*>(walk_pnext(&yc, d, c));
        REQUIRE(c.ok());
        REQUIRE(out != nullptr);
        CHECK(out != &yc);  // rebuilt in the arena
        CHECK(bits(out->conversion) == (d ? 0xB77u : 0xA77u));
        auto* next = static_cast<const VkImageViewUsageCreateInfo*>(out->pNext);
        REQUIRE(next != nullptr);
        CHECK(next->sType == VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO);
        CHECK(next->pNext == nullptr);
    }
    CHECK(yc.conversion == conv);  // the app's struct is untouched
    CHECK(yc.pNext == &unknown);
    CHECK(pnext_stripped_count(0x7FFF0001) == 2);
    CHECK(pnext_stripped_count(static_cast<uint32_t>(hidden.sType)) == 2);
    // Logged once per sType, with the name where known.
    int unk_lines = 0, hid_lines = 0;
    for (const std::string& l : lines) {
        if (l.find("MIRROR_PNEXT_STRIPPED stype=2147418113 in=vkTestCmd") != std::string::npos) ++unk_lines;
        if (l.find("MIRROR_PNEXT_STRIPPED stype=VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_FEATURES_EXT in=vkTestCmd") !=
            std::string::npos)
            ++hid_lines;
    }
    CHECK(unk_lines == 1);
    CHECK(hid_lines == 1);

    // WDB_MIRROR_STRICT: the call fails instead.
    Fixture fx;
    set_pnext_strict(true);
    VkSamplerCreateInfo sci{};
    sci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sci.pNext = &unknown;
    unknown.pNext = nullptr;
    VkSampler out = VK_NULL_HANDLE;
    CHECK(mirror_vkCreateSampler(kDevA, &sci, nullptr, &out) == VK_ERROR_FEATURE_NOT_PRESENT);
    CHECK(out == VK_NULL_HANDLE);
    CHECK(s_create_sampler.calls[0] == 0);
    CHECK(drops(kCmd_vkCreateSampler, DropReason::PnextStrict) == 1);
    set_pnext_strict(false);
    CHECK(mirror_vkCreateSampler(kDevA, &sci, nullptr, &out) == VK_SUCCESS);  // stripped, not failed
    CHECK(s_create_sampler.calls[0] == 1);
    CHECK(s_create_sampler.calls[1] == 1);
    pool.all.push_back(as_wrapped(out));
    wdb::log::set_sink({});
}

TEST_CASE("mirror: zero copy when nothing needs changing") {
    Fixture fx;
    // A chain of known, allowed, handle-free nodes comes back as the same pointer.
    VkImageViewUsageCreateInfo usage{};
    usage.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO;
    VkImageViewMinLodCreateInfoEXT lod{};
    lod.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_MIN_LOD_CREATE_INFO_EXT;
    usage.pNext = &lod;
    const size_t live = thread_arena().live();
    UnwrapCtx c("test", kCmd_vkCmdDraw);
    CHECK(walk_pnext(&usage, 0, c) == &usage);
    CHECK(walk_pnext(&usage, 1, c) == &usage);
    CHECK(walk_pnext(nullptr, 1, c) == nullptr);
    CHECK(thread_arena().live() == live);  // nothing was copied

    // A command whose arguments cannot reach a handle passes the app's pointers through to both devices.
    VkViewport vp{0, 0, 1, 1, 0, 1};
    mirror_vkCmdSetViewport(kCbA, 0, 1, &vp);
    CHECK(s_viewport.calls[0] == 1);
    CHECK(s_viewport.calls[1] == 1);
    CHECK(s_viewport.ptr[0] == &vp);
    CHECK(s_viewport.ptr[1] == &vp);
}

TEST_CASE("mirror: handles are rewritten per device in nested structs, arrays and pNext chains") {
    Fixture fx;
    Pool pool;
    VkImageView c0 = pool.make<VkImageView>(0xA10, 0xB10);
    VkImageView c1 = pool.make<VkImageView>(0xA11, 0xB11);
    VkImageView dv = pool.make<VkImageView>(0xA20, 0xB20);
    VkImageView dr = pool.make<VkImageView>(0xA21, 0xB21);
    VkImageView sr = pool.make<VkImageView>(0xA30, 0xB30);
    const VkImageView junk = reinterpret_cast<VkImageView>(static_cast<uintptr_t>(0xDEAD));

    VkRenderingAttachmentInfo colors[2]{};
    for (auto& a : colors) {
        a.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        a.resolveMode = VK_RESOLVE_MODE_NONE;
        a.resolveImageView = junk;  // ignored while resolveMode is NONE: the guard must keep it unread
    }
    colors[0].imageView = c0;
    colors[1].imageView = c1;
    VkRenderingAttachmentInfo depth{};
    depth.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    depth.imageView = dv;
    depth.resolveMode = VK_RESOLVE_MODE_AVERAGE_BIT;
    depth.resolveImageView = dr;
    VkRenderingFragmentShadingRateAttachmentInfoKHR sri{};
    sri.sType = VK_STRUCTURE_TYPE_RENDERING_FRAGMENT_SHADING_RATE_ATTACHMENT_INFO_KHR;
    sri.imageView = sr;
    VkRenderingInfo ri{};
    ri.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
    ri.pNext = &sri;
    ri.colorAttachmentCount = 2;
    ri.pColorAttachments = colors;
    ri.pDepthAttachment = &depth;

    mirror_vkCmdBeginRendering(kCbA, &ri);
    REQUIRE(s_begin.calls[0] == 1);
    REQUIRE(s_begin.calls[1] == 1);
    CHECK(g_begin[0].color == std::vector<uint64_t>{0xA10, 0xA11});
    CHECK(g_begin[1].color == std::vector<uint64_t>{0xB10, 0xB11});
    CHECK(g_begin[0].resolve == std::vector<uint64_t>{bits(junk), bits(junk)});  // untouched, never dereferenced
    CHECK(g_begin[0].depth == 0xA20);
    CHECK(g_begin[1].depth == 0xB20);
    CHECK(g_begin[0].depth_resolve == 0xA21);  // guard satisfied: rewritten
    CHECK(g_begin[1].depth_resolve == 0xB21);
    CHECK(g_begin[0].shading_rate == 0xA30);
    CHECK(g_begin[1].shading_rate == 0xB30);
    CHECK(colors[0].imageView == c0);  // the app's structs are never modified
    CHECK(depth.resolveImageView == dr);
}

TEST_CASE("mirror: array elements missing on B are filtered out for B only") {
    Fixture fx;
    Pool pool;
    VkImage i0 = pool.make<VkImage>(0xA1, 0xB1);
    VkImage i1 = pool.make<VkImage>(0xA2, 0, kMaskA);  // only on A
    VkImage i2 = pool.make<VkImage>(0xA3, 0xB3);
    VkBuffer b0 = pool.make<VkBuffer>(0xAB0, 0, kMaskA);
    VkImageMemoryBarrier2 ib[3] = {image_barrier(i0), image_barrier(i1), image_barrier(i2)};
    VkBufferMemoryBarrier2 bb{};
    bb.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2;
    bb.buffer = b0;
    VkDependencyInfo di{};
    di.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
    di.imageMemoryBarrierCount = 3;
    di.pImageMemoryBarriers = ib;
    di.bufferMemoryBarrierCount = 1;
    di.pBufferMemoryBarriers = &bb;

    const uint64_t before = drops(kCmd_vkCmdPipelineBarrier2, DropReason::MissingOnB);
    mirror_vkCmdPipelineBarrier2(kCbA, &di);
    CHECK(s_barrier.calls[0] == 1);
    CHECK(s_barrier.calls[1] == 1);  // the command still reaches B, minus the missing elements
    CHECK(s_barrier.handles[0] == std::vector<uint64_t>{0xA1, 0xA2, 0xA3, 0xAB0});
    CHECK(s_barrier.handles[1] == std::vector<uint64_t>{0xB1, 0xB3});
    CHECK(drops(kCmd_vkCmdPipelineBarrier2, DropReason::MissingOnB) == before + 2);  // one image, one buffer
    CHECK(di.imageMemoryBarrierCount == 3);  // the app's counts are untouched

    // A scalar handle missing on B drops the whole command on B.
    VkPipeline pl = pool.make<VkPipeline>(0xAF1, 0, kMaskA);
    mirror_vkCmdBindPipeline(kCbA, VK_PIPELINE_BIND_POINT_GRAPHICS, pl);
    CHECK(s_bindpipe.calls[0] == 1);
    CHECK(s_bindpipe.calls[1] == 0);
    CHECK(drops(kCmd_vkCmdBindPipeline, DropReason::MissingOnB) == 1);
}

TEST_CASE("mirror: noautovalidity guards are honoured") {
    Fixture fx;
    Pool pool;
    const uintptr_t junk_bits = 0xDEAD;
    // VkFramebufferCreateInfo.pAttachments is meaningless for IMAGELESS framebuffers.
    VkImageView views[2] = {pool.make<VkImageView>(0xA1, 0xB1), pool.make<VkImageView>(0xA2, 0xB2)};
    VkFramebufferCreateInfo fb{};
    fb.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    fb.attachmentCount = 2;
    fb.pAttachments = reinterpret_cast<const VkImageView*>(junk_bits);
    fb.flags = VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT;
    {
        VkFramebufferCreateInfo o = fb;
        UnwrapCtx c("test", kCmd_vkCreateFramebuffer);
        fix_VkFramebufferCreateInfo(&o, 1, c);
        CHECK(c.ok());
        CHECK(o.pAttachments == fb.pAttachments);  // not dereferenced, not replaced
    }
    {
        VkFramebufferCreateInfo o = fb;
        o.flags = 0;
        o.pAttachments = views;
        UnwrapCtx c("test", kCmd_vkCreateFramebuffer);
        fix_VkFramebufferCreateInfo(&o, 1, c);
        REQUIRE(c.ok());
        CHECK(o.pAttachments != views);
        CHECK(bits(o.pAttachments[0]) == 0xB1);
        CHECK(bits(o.pAttachments[1]) == 0xB2);
    }

    // basePipelineHandle only with DERIVATIVE_BIT (also via VkPipelineCreateFlags2CreateInfo); layout / renderPass
    // are ignored by a graphics pipeline library part with neither shader nor fragment output state.
    VkPipelineLayout layout = pool.make<VkPipelineLayout>(0xA50, 0xB50);
    const VkPipeline junk_pipe = reinterpret_cast<VkPipeline>(junk_bits);
    VkGraphicsPipelineCreateInfo gp{};
    gp.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    gp.layout = layout;
    gp.basePipelineHandle = junk_pipe;
    {
        VkGraphicsPipelineCreateInfo o = gp;
        UnwrapCtx c("test", kCmd_vkCreateGraphicsPipelines);
        fixo_VkGraphicsPipelineCreateInfo(&o, 0, c);
        CHECK(c.ok());
        CHECK(bits(o.layout) == 0xA50);
        CHECK(o.basePipelineHandle == junk_pipe);  // flags has no DERIVATIVE_BIT
    }
    VkPipeline base = pool.make<VkPipeline>(0xA60, 0xB60);
    {
        VkGraphicsPipelineCreateInfo o = gp;
        o.flags = VK_PIPELINE_CREATE_DERIVATIVE_BIT;
        o.basePipelineHandle = base;
        UnwrapCtx c("test", kCmd_vkCreateGraphicsPipelines);
        fixo_VkGraphicsPipelineCreateInfo(&o, 1, c);
        CHECK(c.ok());
        CHECK(bits(o.basePipelineHandle) == 0xB60);
    }
    {
        VkPipelineCreateFlags2CreateInfo f2{};
        f2.sType = VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO;
        f2.flags = VK_PIPELINE_CREATE_2_DERIVATIVE_BIT;
        VkGraphicsPipelineCreateInfo o = gp;
        o.pNext = &f2;
        o.basePipelineHandle = base;
        UnwrapCtx c("test", kCmd_vkCreateGraphicsPipelines);
        fixo_VkGraphicsPipelineCreateInfo(&o, 0, c);
        CHECK(c.ok());
        CHECK(bits(o.basePipelineHandle) == 0xA60);
    }
    {
        VkGraphicsPipelineLibraryCreateInfoEXT lib{};
        lib.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT;
        lib.flags = VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT;
        VkGraphicsPipelineCreateInfo o = gp;
        o.pNext = &lib;
        o.layout = reinterpret_cast<VkPipelineLayout>(junk_bits);
        o.renderPass = reinterpret_cast<VkRenderPass>(junk_bits);
        UnwrapCtx c("test", kCmd_vkCreateGraphicsPipelines);
        fixo_VkGraphicsPipelineCreateInfo(&o, 1, c);
        CHECK(c.ok());
        CHECK(o.layout == reinterpret_cast<VkPipelineLayout>(junk_bits));
        CHECK(o.renderPass == reinterpret_cast<VkRenderPass>(junk_bits));
    }

    // VkDescriptorUpdateTemplateCreateInfo: descriptorSetLayout / pipelineLayout by templateType.
    VkDescriptorSetLayout dsl = pool.make<VkDescriptorSetLayout>(0xA70, 0xB70);
    VkDescriptorUpdateTemplateCreateInfo tci{};
    tci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_UPDATE_TEMPLATE_CREATE_INFO;
    tci.templateType = VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_DESCRIPTOR_SET;
    tci.descriptorSetLayout = dsl;
    tci.pipelineLayout = reinterpret_cast<VkPipelineLayout>(junk_bits);
    {
        VkDescriptorUpdateTemplateCreateInfo o = tci;
        UnwrapCtx c("test", kCmd_vkCmdDraw);
        fix_VkDescriptorUpdateTemplateCreateInfo(&o, 1, c);
        CHECK(c.ok());
        CHECK(bits(o.descriptorSetLayout) == 0xB70);
        CHECK(o.pipelineLayout == reinterpret_cast<VkPipelineLayout>(junk_bits));
    }
    {
        VkDescriptorUpdateTemplateCreateInfo o = tci;
        o.templateType = VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_PUSH_DESCRIPTORS;
        o.descriptorSetLayout = reinterpret_cast<VkDescriptorSetLayout>(junk_bits);
        o.pipelineLayout = layout;
        UnwrapCtx c("test", kCmd_vkCmdDraw);
        fix_VkDescriptorUpdateTemplateCreateInfo(&o, 0, c);
        CHECK(c.ok());
        CHECK(o.descriptorSetLayout == reinterpret_cast<VkDescriptorSetLayout>(junk_bits));
        CHECK(bits(o.pipelineLayout) == 0xA50);
    }
}

TEST_CASE("mirror: template-free VkWriteDescriptorSet, one case per descriptor type") {
    Pool pool;
    VkDescriptorSet set = pool.make<VkDescriptorSet>(0xA100, 0xB100);
    VkSampler smp = pool.make<VkSampler>(0xA200, 0xB200);
    VkImageView view = pool.make<VkImageView>(0xA300, 0xB300);
    VkBuffer buf = pool.make<VkBuffer>(0xA400, 0xB400);
    VkBufferView bview = pool.make<VkBufferView>(0xA500, 0xB500);

    auto make_write = [&](VkDescriptorType t) {
        VkWriteDescriptorSet w{};
        w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w.dstSet = set;
        w.descriptorType = t;
        w.descriptorCount = 1;
        return w;
    };
    VkDescriptorImageInfo ii{smp, view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorBufferInfo bi{buf, 0, VK_WHOLE_SIZE};

    for (uint32_t d = 0; d < 2; ++d) {
        const uint64_t k = d ? 0x1000 : 0;  // B's real handles are A's + 0x1000
        auto check_set = [&](const VkWriteDescriptorSet& o) { CHECK(bits(o.dstSet) == 0xA100 + k); };
        UnwrapCtx c("vkUpdateDescriptorSets", kCmd_vkUpdateDescriptorSets);

        VkWriteDescriptorSet w = make_write(VK_DESCRIPTOR_TYPE_SAMPLER);
        w.pImageInfo = &ii;
        fixo_VkWriteDescriptorSet(&w, d, c);
        check_set(w);
        CHECK(bits(w.pImageInfo[0].sampler) == 0xA200 + k);
        CHECK(w.pImageInfo[0].imageView == VK_NULL_HANDLE);  // ignored for this type
        CHECK(ii.imageView == view);                        // the app's info is untouched

        w = make_write(VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER);
        w.pImageInfo = &ii;
        fixo_VkWriteDescriptorSet(&w, d, c);
        CHECK(bits(w.pImageInfo[0].sampler) == 0xA200 + k);
        CHECK(bits(w.pImageInfo[0].imageView) == 0xA300 + k);

        for (VkDescriptorType t : {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT}) {
            w = make_write(t);
            w.pImageInfo = &ii;
            fixo_VkWriteDescriptorSet(&w, d, c);
            CHECK(w.pImageInfo[0].sampler == VK_NULL_HANDLE);
            CHECK(bits(w.pImageInfo[0].imageView) == 0xA300 + k);
        }
        for (VkDescriptorType t : {VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER}) {
            w = make_write(t);
            w.pTexelBufferView = &bview;
            fixo_VkWriteDescriptorSet(&w, d, c);
            CHECK(bits(w.pTexelBufferView[0]) == 0xA500 + k);
        }
        for (VkDescriptorType t : {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                   VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC}) {
            w = make_write(t);
            w.pBufferInfo = &bi;
            fixo_VkWriteDescriptorSet(&w, d, c);
            CHECK(bits(w.pBufferInfo[0].buffer) == 0xA400 + k);
            CHECK(bi.buffer == buf);
        }
        // Inline uniform block: the data is in pNext, no handles; the chain passes through untouched.
        char data[4] = {1, 2, 3, 4};
        VkWriteDescriptorSetInlineUniformBlock iub{};
        iub.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_INLINE_UNIFORM_BLOCK;
        iub.dataSize = 4;
        iub.pData = data;
        w = make_write(VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK);
        w.descriptorCount = 4;
        w.pNext = &iub;
        fixo_VkWriteDescriptorSet(&w, d, c);
        CHECK(w.pNext == &iub);
        check_set(w);
        CHECK(c.ok());
    }

    // Mutable descriptors are written with their concrete type; the placeholder type itself is not a valid write.
    {
        UnwrapCtx c("vkUpdateDescriptorSets", kCmd_vkUpdateDescriptorSets);
        VkWriteDescriptorSet w = make_write(VK_DESCRIPTOR_TYPE_MUTABLE_EXT);
        fixo_VkWriteDescriptorSet(&w, 0, c);
        CHECK(c.err == VK_ERROR_FEATURE_NOT_PRESENT);
        CHECK(c.err_reason == DropReason::Unsupported);
    }
    // Push descriptors ignore dstSet: junk must not be read.
    {
        UnwrapCtx c("vkCmdPushDescriptorSet", kCmd_vkCmdPushDescriptorSet);
        c.ignore_dst_set = true;
        VkWriteDescriptorSet w = make_write(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
        w.dstSet = reinterpret_cast<VkDescriptorSet>(static_cast<uintptr_t>(0xDEAD));
        w.pBufferInfo = &bi;
        fixo_VkWriteDescriptorSet(&w, 1, c);
        CHECK(c.ok());
        CHECK(bits(w.pBufferInfo[0].buffer) == 0xB400);
    }
    // VkDescriptorSetLayoutBinding: immutable samplers only for sampler types.
    {
        UnwrapCtx c("vkCreateDescriptorSetLayout", kCmd_vkCreateDescriptorSetLayout);
        VkDescriptorSetLayoutBinding b{};
        b.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        b.descriptorCount = 1;
        b.pImmutableSamplers = &smp;
        fixo_VkDescriptorSetLayoutBinding(&b, 1, c);
        CHECK(bits(b.pImmutableSamplers[0]) == 0xB200);
        VkDescriptorSetLayoutBinding u{};
        u.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        u.descriptorCount = 1;
        u.pImmutableSamplers = reinterpret_cast<const VkSampler*>(static_cast<uintptr_t>(0xDEAD));
        fixo_VkDescriptorSetLayoutBinding(&u, 1, c);
        CHECK(c.ok());
        CHECK(u.pImmutableSamplers == reinterpret_cast<const VkSampler*>(static_cast<uintptr_t>(0xDEAD)));
    }

    // End to end through the generated vkUpdateDescriptorSets: a write whose set is missing on B is filtered for B.
    Fixture fx;
    VkDescriptorSet set_a_only = pool.make<VkDescriptorSet>(0xA101, 0, kMaskA);
    VkWriteDescriptorSet ws[3] = {make_write(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER), make_write(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER),
                                  make_write(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER)};
    for (auto& w : ws) w.pBufferInfo = &bi;
    ws[1].dstSet = set_a_only;
    mirror_vkUpdateDescriptorSets(kDevA, 3, ws, 0, nullptr);
    CHECK(s_update_sets.count[0] == 3);
    CHECK(s_update_sets.count[1] == 2);
    CHECK(s_update_sets.handles[1] == std::vector<uint64_t>{0xB100, 0xB100});
}

TEST_CASE("mirror: scope suppression, b_active and shared-host drops") {
    Fixture fx;
    Pool pool;
    VkImageView good = pool.make<VkImageView>(0xA1, 0xB1);
    VkImageView a_only = pool.make<VkImageView>(0xA2, 0, kMaskA);
    VkRenderingAttachmentInfo ca{};
    ca.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    ca.imageView = a_only;
    VkRenderingInfo ri{};
    ri.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &ca;
    VkViewport vp{};
    CbState& st = test::g_cb;

    // Opener dropped on B (attachment missing there): B enters suppression until the matching end.
    mirror_vkCmdBeginRendering(kCbA, &ri);
    CHECK(s_begin.calls[0] == 1);
    CHECK(s_begin.calls[1] == 0);
    CHECK(st.suppress_depth == 1);
    CHECK(drops(kCmd_vkCmdBeginRendering, DropReason::MissingOnB) == 1);

    mirror_vkCmdDraw(kCbA, 3, 1, 0, 0);  // renderpass="inside": dropped on B
    CHECK(s_draw.calls[0] == 1);
    CHECK(s_draw.calls[1] == 0);
    CHECK(drops(kCmd_vkCmdDraw, DropReason::ScopeSuppressed) == 1);

    mirror_vkCmdSetViewport(kCbA, 0, 1, &vp);  // state command (renderpass="both"): still forwarded
    CHECK(s_viewport.calls[0] == 1);
    CHECK(s_viewport.calls[1] == 1);

    mirror_vkCmdEndRendering(kCbA);  // the closer is dropped on B too, and ends the suppression
    CHECK(s_end.calls[0] == 1);
    CHECK(s_end.calls[1] == 0);
    CHECK(st.suppress_depth == 0);
    CHECK(drops(kCmd_vkCmdEndRendering, DropReason::ScopeSuppressed) == 1);

    mirror_vkCmdDraw(kCbA, 3, 1, 0, 0);  // outside any suppressed scope: both devices again
    CHECK(s_draw.calls[0] == 2);
    CHECK(s_draw.calls[1] == 1);

    // A balanced scope that both devices can run is forwarded untouched.
    ca.imageView = good;
    mirror_vkCmdBeginRendering(kCbA, &ri);
    mirror_vkCmdEndRendering(kCbA);
    CHECK(s_begin.calls[1] == 1);
    CHECK(s_end.calls[1] == 1);
    CHECK(st.suppress_depth == 0);

    // B not recording: nothing reaches B, and it is counted.
    st.b_active = false;
    mirror_vkCmdDraw(kCbA, 3, 1, 0, 0);
    CHECK(s_draw.calls[0] == 3);
    CHECK(s_draw.calls[1] == 1);
    CHECK(drops(kCmd_vkCmdDraw, DropReason::BNotActive) == 1);
    st.b_active = true;

    // Writes into host-shared buffers are dropped on B and counted; others are mirrored.
    VkBuffer shared = pool.make<VkBuffer>(0xA900, 0xB900);
    as_wrapped(shared)->flags = kFlagSharedHost;
    VkBuffer plain = pool.make<VkBuffer>(0xA901, 0xB901);
    mirror_vkCmdFillBuffer(kCbA, shared, 0, 16, 0);
    mirror_vkCmdFillBuffer(kCbA, plain, 0, 16, 0);
    CHECK(s_fill.calls[0] == 2);
    CHECK(s_fill.calls[1] == 1);
    CHECK(s_fill.handles[1] == std::vector<uint64_t>{0xB901});
    CHECK(drops(kCmd_vkCmdFillBuffer, DropReason::SharedHostDst) == 1);
    CHECK(drop_total(DropReason::SharedHostDst) >= 1);
}

TEST_CASE("mirror: a GPU write into an upload-class buffer is noted on A only, per command") {
    Fixture fx;
    Pool pool;
    VkBuffer upload = pool.make<VkBuffer>(0xA910, 0xB910);
    as_wrapped(upload)->flags = kFlagUploadClass;
    VkBuffer plain = pool.make<VkBuffer>(0xA911, 0xB911);
    mirror_vkCmdFillBuffer(kCbA, upload, 0, 16, 0);
    mirror_vkCmdFillBuffer(kCbA, plain, 0, 16, 0);
    mirror_vkCmdFillBuffer(kCbA, upload, 16, 16, 0);
    CHECK(test::g_shadow_writes == std::vector<uint32_t>{kCmd_vkCmdFillBuffer, kCmd_vkCmdFillBuffer});  // once per command, plain buffers not counted
    REQUIRE(test::g_gpu_writes.size() == 2);
    CHECK(test::g_gpu_writes[0].first == as_wrapped(upload));
    CHECK(test::g_gpu_writes[0].second == GpuWriteKind::Xfer);
    CHECK(s_fill.calls[0] == 3);  // A still executes them
    CHECK(s_fill.calls[1] == 3);  // upload memory is mirrored on B (only shared memory is dropped there)
    // A command A does not execute (an input missing on A) is not a write
    VkBuffer b_only = pool.make<VkBuffer>(0, 0xB912, kMaskB);
    as_wrapped(b_only)->flags = kFlagUploadClass;
    mirror_vkCmdFillBuffer(kCbA, b_only, 0, 16, 0);
    CHECK(test::g_gpu_writes.size() == 2);
}

TEST_CASE("mirror: definite GPU writes into upload-class images, attachments and transform feedback buffers") {
    Fixture fx;
    Pool pool;
    VkImage up_img = pool.make<VkImage>(0xA1, 0xB1);
    as_wrapped(up_img)->flags = kFlagUploadClass;
    VkImage img = pool.make<VkImage>(0xA2, 0xB2);
    VkImageView up_view = pool.make<VkImageView>(0xA3, 0xB3);
    as_wrapped(up_view)->flags = kFlagUploadClass;
    VkImageView view = pool.make<VkImageView>(0xA4, 0xB4);
    VkImageSubresourceRange rng{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkClearColorValue cv{};
    mirror_vkCmdClearColorImage(kCbA, up_img, VK_IMAGE_LAYOUT_GENERAL, &cv, 1, &rng);
    mirror_vkCmdClearColorImage(kCbA, img, VK_IMAGE_LAYOUT_GENERAL, &cv, 1, &rng);
    VkImageCopy ic{};
    mirror_vkCmdCopyImage(kCbA, img, VK_IMAGE_LAYOUT_GENERAL, up_img, VK_IMAGE_LAYOUT_GENERAL, 1, &ic);  // the destination counts
    mirror_vkCmdCopyImage(kCbA, up_img, VK_IMAGE_LAYOUT_GENERAL, img, VK_IMAGE_LAYOUT_GENERAL, 1, &ic);  // a source does not
    REQUIRE(test::g_gpu_writes.size() == 2);
    CHECK(test::g_shadow_writes == std::vector<uint32_t>{kCmd_vkCmdClearColorImage, kCmd_vkCmdCopyImage});
    CHECK(test::g_gpu_writes[1].first == as_wrapped(up_img));
    CHECK(test::g_gpu_writes[1].second == GpuWriteKind::Image);

    // Dynamic rendering: colour views, resolve views only with a resolve mode, depth / stencil.
    test::g_gpu_writes.clear();
    VkRenderingAttachmentInfo ca[2]{};
    for (auto& a : ca) a.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    ca[0].imageView = view;
    ca[0].resolveImageView = up_view;  // ignored: no resolve mode
    ca[1].imageView = up_view;
    VkRenderingAttachmentInfo da{};
    da.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    da.imageView = view;
    da.resolveMode = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
    da.resolveImageView = up_view;
    VkRenderingInfo ri{};
    ri.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
    ri.colorAttachmentCount = 2;
    ri.pColorAttachments = ca;
    ri.pDepthAttachment = &da;
    mirror_vkCmdBeginRendering(kCbA, &ri);
    mirror_vkCmdEndRendering(kCbA);
    REQUIRE(test::g_gpu_writes.size() == 2);  // colour 1 and the depth resolve
    CHECK(test::g_gpu_writes[0].first == as_wrapped(up_view));
    CHECK(test::g_gpu_writes[1].first == as_wrapped(up_view));

    // Render pass: the framebuffer's flag; an imageless framebuffer names its views at begin.
    test::g_gpu_writes.clear();
    VkFramebuffer up_fb = pool.make<VkFramebuffer>(0xA5, 0xB5);
    as_wrapped(up_fb)->flags = kFlagUploadClass;
    VkFramebuffer imageless = pool.make<VkFramebuffer>(0xA6, 0xB6);
    VkRenderPass rp = pool.make<VkRenderPass>(0xA7, 0xB7);
    VkRenderPassBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    bi.renderPass = rp;
    bi.framebuffer = up_fb;
    mirror_vkCmdBeginRenderPass(kCbA, &bi, VK_SUBPASS_CONTENTS_INLINE);
    const VkImageView views[2] = {view, up_view};
    VkRenderPassAttachmentBeginInfo ab{};
    ab.sType = VK_STRUCTURE_TYPE_RENDER_PASS_ATTACHMENT_BEGIN_INFO;
    ab.attachmentCount = 2;
    ab.pAttachments = views;
    bi.framebuffer = imageless;
    bi.pNext = &ab;
    mirror_vkCmdBeginRenderPass(kCbA, &bi, VK_SUBPASS_CONTENTS_INLINE);
    REQUIRE(test::g_gpu_writes.size() == 2);
    CHECK(test::g_gpu_writes[0].first == as_wrapped(up_fb));
    CHECK(test::g_gpu_writes[1].first == as_wrapped(up_view));
    CHECK(test::g_shadow_writes.back() == kCmd_vkCmdBeginRenderPass);

    // Transform feedback: every bound buffer, and the counter buffers at the end (null entries skipped).
    test::g_gpu_writes.clear();
    VkBuffer up_buf = pool.make<VkBuffer>(0xA8, 0xB8);
    as_wrapped(up_buf)->flags = kFlagUploadClass;
    VkBuffer buf = pool.make<VkBuffer>(0xA9, 0xB9);
    const VkBuffer xfb[2] = {buf, up_buf};
    const VkDeviceSize offs[2] = {0, 0};
    mirror_vkCmdBindTransformFeedbackBuffersEXT(kCbA, 0, 2, xfb, offs, nullptr);
    const VkBuffer counters[2] = {VK_NULL_HANDLE, up_buf};
    mirror_vkCmdEndTransformFeedbackEXT(kCbA, 0, 2, counters, offs);
    REQUIRE(test::g_gpu_writes.size() == 2);
    CHECK(test::g_gpu_writes[0].second == GpuWriteKind::Xfb);
    CHECK(test::g_shadow_writes == std::vector<uint32_t>{kCmd_vkCmdClearColorImage, kCmd_vkCmdCopyImage, kCmd_vkCmdBeginRendering, kCmd_vkCmdBeginRendering,
                                                         kCmd_vkCmdBeginRenderPass, kCmd_vkCmdBeginRenderPass, kCmd_vkCmdBindTransformFeedbackBuffersEXT,
                                                         kCmd_vkCmdEndTransformFeedbackEXT});
}

TEST_CASE("mirror: views and framebuffers inherit the upload-class flag of what they are made from") {
    Fixture fx;
    Pool pool;
    VkImage up_img = pool.make<VkImage>(0xA1, 0xB1);
    as_wrapped(up_img)->flags = kFlagUploadClass;
    VkImage img = pool.make<VkImage>(0xA2, 0xB2);
    VkImageViewCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    ci.image = up_img;
    VkImageView v_up = VK_NULL_HANDLE, v_plain = VK_NULL_HANDLE;
    REQUIRE(mirror_vkCreateImageView(kDevA, &ci, nullptr, &v_up) == VK_SUCCESS);
    ci.image = img;
    REQUIRE(mirror_vkCreateImageView(kDevA, &ci, nullptr, &v_plain) == VK_SUCCESS);
    pool.all.push_back(as_wrapped(v_up));
    pool.all.push_back(as_wrapped(v_plain));
    CHECK((as_wrapped(v_up)->flags & kFlagUploadClass) != 0);
    CHECK(as_wrapped(v_up)->ext == as_wrapped(up_img));  // the view names its image (not owned)
    CHECK((as_wrapped(v_plain)->flags & kFlagUploadClass) == 0);
    CHECK(as_wrapped(v_plain)->ext == nullptr);

    VkBuffer up_buf = pool.make<VkBuffer>(0xA3, 0xB3);
    as_wrapped(up_buf)->flags = kFlagUploadClass;
    VkBufferViewCreateInfo bci{};
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO;
    bci.buffer = up_buf;
    VkBufferView bv = VK_NULL_HANDLE;
    REQUIRE(mirror_vkCreateBufferView(kDevA, &bci, nullptr, &bv) == VK_SUCCESS);
    pool.all.push_back(as_wrapped(bv));
    CHECK((as_wrapped(bv)->flags & kFlagUploadClass) != 0);
    CHECK(as_wrapped(bv)->ext == as_wrapped(up_buf));

    // A framebuffer ORs its attachments' flags, and the layer is told which framebuffer it is.
    VkRenderPass rp = pool.make<VkRenderPass>(0xA4, 0xB4);
    const VkImageView atts[2] = {v_plain, v_up};
    VkFramebufferCreateInfo fci{};
    fci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    fci.renderPass = rp;
    fci.attachmentCount = 2;
    fci.pAttachments = atts;
    VkFramebuffer fb_up = VK_NULL_HANDLE, fb_plain = VK_NULL_HANDLE, fb_imageless = VK_NULL_HANDLE;
    REQUIRE(mirror_vkCreateFramebuffer(kDevA, &fci, nullptr, &fb_up) == VK_SUCCESS);
    fci.attachmentCount = 1;
    REQUIRE(mirror_vkCreateFramebuffer(kDevA, &fci, nullptr, &fb_plain) == VK_SUCCESS);
    fci.flags = VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT;
    fci.attachmentCount = 2;
    fci.pAttachments = reinterpret_cast<const VkImageView*>(static_cast<uintptr_t>(0xDEAD));  // ignored when imageless
    REQUIRE(mirror_vkCreateFramebuffer(kDevA, &fci, nullptr, &fb_imageless) == VK_SUCCESS);
    for (VkFramebuffer f : {fb_up, fb_plain, fb_imageless}) pool.all.push_back(as_wrapped(f));
    CHECK((as_wrapped(fb_up)->flags & kFlagUploadClass) != 0);
    CHECK((as_wrapped(fb_plain)->flags & kFlagUploadClass) == 0);
    CHECK((as_wrapped(fb_imageless)->flags & kFlagUploadClass) == 0);
    CHECK(test::g_fb_noted == std::vector<const Wrapped*>{as_wrapped(fb_up)});
}

TEST_CASE("mirror: storage descriptors naming upload-class resources are reported once, from A's write") {
    Fixture fx;
    Pool pool;
    VkDescriptorSet set = pool.make<VkDescriptorSet>(0xA1, 0xB1);
    VkBuffer up_buf = pool.make<VkBuffer>(0xA2, 0xB2);
    as_wrapped(up_buf)->flags = kFlagUploadClass;
    VkBuffer buf = pool.make<VkBuffer>(0xA3, 0xB3);
    VkBufferView up_bv = pool.make<VkBufferView>(0xA4, 0xB4);
    as_wrapped(up_bv)->flags = kFlagUploadClass;
    VkImageView up_iv = pool.make<VkImageView>(0xA5, 0xB5);
    as_wrapped(up_iv)->flags = kFlagUploadClass;
    VkDescriptorBufferInfo bis[2] = {{buf, 0, 64}, {up_buf, 256, 512}};
    VkDescriptorImageInfo ii{VK_NULL_HANDLE, up_iv, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet ws[5]{};
    for (auto& w : ws) {
        w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w.dstSet = set;
    }
    ws[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;  // element 1 is upload class
    ws[0].dstBinding = 3;
    ws[0].descriptorCount = 2;
    ws[0].pBufferInfo = bis;
    ws[1].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;  // not a storage descriptor
    ws[1].descriptorCount = 2;
    ws[1].pBufferInfo = bis;
    ws[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
    ws[2].dstBinding = 4;
    ws[2].descriptorCount = 1;
    ws[2].pTexelBufferView = &up_bv;
    ws[3].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    ws[3].dstBinding = 5;
    ws[3].descriptorCount = 1;
    ws[3].pImageInfo = &ii;
    ws[4].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;  // not a storage descriptor
    ws[4].descriptorCount = 1;
    ws[4].pImageInfo = &ii;
    mirror_vkUpdateDescriptorSets(kDevA, 5, ws, 0, nullptr);
    CHECK(s_update_sets.calls[1] == 1);  // B got the writes too, but they are reported once
    REQUIRE(test::g_storage_binds.size() == 3);
    const auto& b0 = test::g_storage_binds[0];
    CHECK(b0.set == as_wrapped(set));
    CHECK(b0.binding == 3);
    CHECK(b0.type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
    CHECK(b0.res == as_wrapped(up_buf));
    CHECK(b0.off == 256);
    CHECK(b0.range == 512);
    CHECK(test::g_storage_binds[1].res == as_wrapped(up_bv));
    CHECK(test::g_storage_binds[1].binding == 4);
    CHECK(test::g_storage_binds[2].res == as_wrapped(up_iv));
    CHECK(test::g_storage_binds[2].type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE);

    // Push descriptors: no set; the pipeline layout and set number say where the binding lives.
    test::g_storage_binds.clear();
    VkPipelineLayout layout = pool.make<VkPipelineLayout>(0xA6, 0xB6);
    ws[0].dstSet = reinterpret_cast<VkDescriptorSet>(static_cast<uintptr_t>(0xDEAD));  // ignored
    mirror_vkCmdPushDescriptorSetKHR(kCbA, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 2, 1, ws);
    REQUIRE(test::g_storage_binds.size() == 1);
    CHECK(test::g_storage_binds[0].set == nullptr);
    CHECK(test::g_storage_binds[0].push_layout == as_wrapped(layout));
    CHECK(test::g_storage_binds[0].push_set == 2);
}

TEST_CASE("mirror: a storage write that rolls over is attributed to the bindings that receive it") {
    Fixture fx;
    Pool pool;
    const VkDescriptorSetLayoutBinding lb[] = {
        {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_ALL, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2, VK_SHADER_STAGE_ALL, nullptr},
    };
    DslInfo* dsl = DslInfo::make(lb, 2);
    REQUIRE(dsl);
    test::g_dsl = dsl;
    VkDescriptorSet set = pool.make<VkDescriptorSet>(0xA1, 0xB1);
    VkBuffer up = pool.make<VkBuffer>(0xA2, 0xB2);
    as_wrapped(up)->flags = kFlagUploadClass;
    const VkDescriptorBufferInfo bis[3] = {{up, 0, 16}, {up, 16, 16}, {up, 32, 16}};
    VkWriteDescriptorSet w{};
    w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    w.dstSet = set;
    w.dstBinding = 0;
    w.descriptorCount = 3;
    w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    w.pBufferInfo = bis;
    mirror_vkUpdateDescriptorSets(kDevA, 1, &w, 0, nullptr);
    REQUIRE(test::g_storage_binds.size() == 3);
    CHECK(test::g_storage_binds[0].binding == 0);
    CHECK(test::g_storage_binds[0].elem == 0);
    CHECK(test::g_storage_binds[1].binding == 1);
    CHECK(test::g_storage_binds[1].elem == 0);
    CHECK(test::g_storage_binds[1].off == 16);
    CHECK(test::g_storage_binds[2].binding == 1);
    CHECK(test::g_storage_binds[2].elem == 1);
    CHECK(test::g_slots_cleared.empty());  // the set holds no upload-class storage descriptor yet (no flag): nothing to drop
    dsl->release();
}

TEST_CASE("mirror: sets holding upload-class storage descriptors are re-checked on writes, copies and binds; others cost a flag test") {
    Fixture fx;
    Pool pool;
    VkDescriptorSet held = pool.make<VkDescriptorSet>(0xA1, 0xB1);
    as_wrapped(held)->flags = kFlagUploadClass;  // memory.cpp sets it at the first upload-class storage descriptor
    VkDescriptorSet plain = pool.make<VkDescriptorSet>(0xA2, 0xB2);
    VkBuffer buf = pool.make<VkBuffer>(0xA3, 0xB3);
    const VkDescriptorBufferInfo bi{buf, 0, 16};
    VkWriteDescriptorSet ws[2]{};
    for (auto& w : ws) {
        w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;  // any type overwrites what the slot held
        w.dstBinding = 2;
        w.dstArrayElement = 1;
        w.descriptorCount = 1;
        w.pBufferInfo = &bi;
    }
    ws[0].dstSet = held;
    ws[1].dstSet = plain;
    VkCopyDescriptorSet cps[3]{};
    for (auto& cp : cps) {
        cp.sType = VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET;
        cp.descriptorCount = 4;
    }
    cps[0].srcSet = held;
    cps[0].dstSet = plain;
    cps[1].srcSet = plain;
    cps[1].dstSet = held;
    cps[2].srcSet = plain;
    cps[2].dstSet = plain;  // neither holds any: not looked at
    mirror_vkUpdateDescriptorSets(kDevA, 2, ws, 3, cps);
    REQUIRE(test::g_slots_cleared.size() == 1);  // device A only, the flagged set only
    CHECK(test::g_slots_cleared[0] == std::array<uint32_t, 3>{2, 1, 1});
    REQUIRE(test::g_copies.size() == 2);
    CHECK(test::g_copies[0].srcSet == held);  // the application's handles
    CHECK(test::g_copies[1].dstSet == held);
    CHECK(s_update_sets.calls[0] == 1);
    CHECK(s_update_sets.calls[1] == 1);

    const VkDescriptorSet bound[3] = {plain, held, plain};
    VkPipelineLayout layout = pool.make<VkPipelineLayout>(0xA4, 0xB4);
    mirror_vkCmdBindDescriptorSets(kCbA, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 3, bound, 0, nullptr);
    REQUIRE(test::g_bound.size() == 1);
    CHECK(test::g_bound[0].first == as_wrapped(held));
    CHECK(test::g_bound[0].second == kCmd_vkCmdBindDescriptorSets);
}

TEST_CASE("mirror: WDB_VERIFY redirect sends B's write to the twin instead of dropping it") {
    Fixture fx;
    Pool pool;
    VkBuffer shared = pool.make<VkBuffer>(0xA920, 0xB920);
    as_wrapped(shared)->flags = kFlagSharedHost;
    mirror_vkCmdFillBuffer(kCbA, shared, 0, 16, 0);  // no twin: dropped on B, as before
    CHECK(test::g_redirect_calls == 1);
    CHECK(s_fill.calls[0] == 1);
    CHECK(s_fill.calls[1] == 0);
    CHECK(test::g_shadow_writes.empty());  // shared memory is not shadow-backed
    test::g_redirect_real = 0xB9F0;        // a twin exists
    mirror_vkCmdFillBuffer(kCbA, shared, 0, 16, 0);
    CHECK(s_fill.calls[0] == 2);
    CHECK(s_fill.calls[1] == 1);
    CHECK(s_fill.handles[0].back() == 0xA920);
    CHECK(s_fill.handles[1].back() == 0xB9F0);  // A writes the real buffer, B the twin
}

TEST_CASE("mirror: bad magic drops the command on both devices") {
    Fixture fx;
    Pool pool;
    VkImage img = pool.make<VkImage>(1, 2);
    mirror_vkCmdBindPipeline(kCbA, VK_PIPELINE_BIND_POINT_COMPUTE, reinterpret_cast<VkPipeline>(img));
    CHECK(s_bindpipe.calls[0] == 0);
    CHECK(s_bindpipe.calls[1] == 0);
    CHECK(drops(kCmd_vkCmdBindPipeline, DropReason::BadMagic) == 1);
}

TEST_CASE("mirror: create wraps, ANDs input masks, and unwinds partial failures; destroy is B then A") {
    Fixture fx;
    Pool pool;
    VkImage img = pool.make<VkImage>(0xA1, 0xB1);
    VkImageViewCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    ci.image = img;

    VkImageView v = VK_NULL_HANDLE;
    REQUIRE(mirror_vkCreateImageView(kDevA, &ci, nullptr, &v) == VK_SUCCESS);
    REQUIRE(v != VK_NULL_HANDLE);
    Wrapped* w = as_wrapped(v);
    CHECK(w->mask == kMaskBoth);
    CHECK(w->magic_type == wrap_magic<VkImageView>());
    CHECK(s_create_view.handles[0] == std::vector<uint64_t>{0xA1});  // each device got its own image
    CHECK(s_create_view.handles[1] == std::vector<uint64_t>{0xB1});
    CHECK((w->real[0] & 0xF0000u) == 0xA0000u);
    CHECK((w->real[1] & 0xF0000u) == 0xB0000u);

    // Destroy runs B then A and releases the wrapper (and its ext state).
    w->ext = &g_next_real;
    mirror_vkDestroyImageView(kDevA, v, nullptr);
    REQUIRE(g_destroy_order.size() == 2);
    CHECK(g_destroy_order[0].first == 1);
    CHECK(g_destroy_order[1].first == 0);
    CHECK(test::g_ext_freed == 1);
    mirror_vkDestroyImageView(kDevA, VK_NULL_HANDLE, nullptr);  // null is a no-op
    CHECK(g_destroy_order.size() == 2);

    // Input that exists only on A: B is skipped and the result is A-only.
    s_create_view.clear();
    VkImage a_only = pool.make<VkImage>(0xA2, 0, kMaskA);
    ci.image = a_only;
    VkImageView v2 = VK_NULL_HANDLE;
    REQUIRE(mirror_vkCreateImageView(kDevA, &ci, nullptr, &v2) == VK_SUCCESS);
    CHECK(s_create_view.calls[0] == 1);
    CHECK(s_create_view.calls[1] == 0);
    CHECK(as_wrapped(v2)->mask == kMaskA);
    CHECK(drops(kCmd_vkCreateImageView, DropReason::MissingOnB) == 1);
    pool.all.push_back(as_wrapped(v2));

    // B fails: A's object is destroyed again, the worst result comes back and the output is null.
    s_create_view.clear();
    g_destroy_order.clear();
    ci.image = img;
    g_create_view_result[1] = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    VkImageView v3 = reinterpret_cast<VkImageView>(static_cast<uintptr_t>(0x1234));
    CHECK(mirror_vkCreateImageView(kDevA, &ci, nullptr, &v3) == VK_ERROR_OUT_OF_DEVICE_MEMORY);
    CHECK(v3 == VK_NULL_HANDLE);
    REQUIRE(g_destroy_order.size() == 1);
    CHECK(g_destroy_order[0].first == 0);
}

TEST_CASE("mirror: after a degrade a destroy is queued for B (invariant 22); A is destroyed at once") {
    Fixture fx;
    Pool pool;
    VkImage img = pool.make<VkImage>(0xA1, 0xB1);
    VkImageViewCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    ci.image = img;
    VkImageView v = VK_NULL_HANDLE;
    REQUIRE(mirror_vkCreateImageView(kDevA, &ci, nullptr, &v) == VK_SUCCESS);
    const uint64_t b_real = as_wrapped(v)->real[1];

    test::g_defer_b = true;
    VkAllocationCallbacks cb{};
    mirror_vkDestroyImageView(kDevA, v, &cb);
    REQUIRE(g_destroy_order.size() == 1);
    CHECK(g_destroy_order[0].first == 0);  // A only, now
    REQUIRE(test::g_deferred.size() == 1);
    CHECK(test::g_deferred[0].h == b_real);
    CHECK(test::g_deferred[0].has_alloc);

    // B proven idle: the queued entry destroys B's view through B's entry point.
    DeferredList l;
    l.push(test::g_deferred[0]);
    l.release(kDevB);
    REQUIRE(g_destroy_order.size() == 2);
    CHECK(g_destroy_order[1] == std::make_pair(uint32_t{1}, b_real));

    // An object that never existed on B asks for nothing.
    test::g_deferred.clear();
    VkImageView a_only = pool.make<VkImageView>(0xA9, 0, kMaskA);
    pool.all.erase(std::remove(pool.all.begin(), pool.all.end(), as_wrapped(a_only)), pool.all.end());
    mirror_vkDestroyImageView(kDevA, a_only, nullptr);
    CHECK(test::g_deferred.empty());
    CHECK(g_destroy_order.size() == 3);
}

TEST_CASE("mirror: batch creates are per element and valid only if every asked device made it") {
    Fixture fx;
    Pool pool;
    VkPipelineLayout l0 = pool.make<VkPipelineLayout>(0xA1, 0xB1);
    VkPipelineLayout l1 = pool.make<VkPipelineLayout>(0xA2, 0, kMaskA);
    VkPipelineLayout l2 = pool.make<VkPipelineLayout>(0xA3, 0xB3);
    VkGraphicsPipelineCreateInfo cis[3]{};
    const VkPipelineLayout layouts[3] = {l0, l1, l2};
    for (int i = 0; i < 3; ++i) {
        cis[i].sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
        cis[i].layout = layouts[i];
    }
    VkPipeline out[3] = {};
    CHECK(mirror_vkCreateGraphicsPipelines(kDevA, VK_NULL_HANDLE, 3, cis, nullptr, out) == VK_SUCCESS);
    CHECK(s_create_gfx.count[0] == 3);
    CHECK(s_create_gfx.count[1] == 2);  // the element that needs an A-only layout is not built on B
    CHECK(s_create_gfx.handles[1] == std::vector<uint64_t>{0xB1, 0xB3});
    REQUIRE(out[0] != VK_NULL_HANDLE);
    REQUIRE(out[1] != VK_NULL_HANDLE);
    REQUIRE(out[2] != VK_NULL_HANDLE);
    CHECK(as_wrapped(out[0])->mask == kMaskBoth);
    CHECK(as_wrapped(out[1])->mask == kMaskA);
    CHECK(as_wrapped(out[2])->mask == kMaskBoth);
    for (auto p : out) pool.all.push_back(as_wrapped(p));

    // B produces nothing and reports an error: elements that were also asked of B are invalid, so A's copies are
    // destroyed and their outputs are null; the A-only element stays valid. The worst result is returned.
    s_create_gfx.clear();
    g_create_gfx_result[1] = VK_ERROR_INITIALIZATION_FAILED;
    VkPipeline out2[3] = {reinterpret_cast<VkPipeline>(static_cast<uintptr_t>(1)), nullptr, nullptr};
    CHECK(mirror_vkCreateGraphicsPipelines(kDevA, VK_NULL_HANDLE, 3, cis, nullptr, out2) == VK_ERROR_INITIALIZATION_FAILED);
    CHECK(out2[0] == VK_NULL_HANDLE);
    CHECK(out2[2] == VK_NULL_HANDLE);
    REQUIRE(out2[1] != VK_NULL_HANDLE);
    CHECK(as_wrapped(out2[1])->mask == kMaskA);
    pool.all.push_back(as_wrapped(out2[1]));
    CHECK(s_destroy_pipe.calls[0] == 2);
    CHECK(s_destroy_pipe.calls[1] == 0);
}

TEST_CASE("mirror: command table is sorted, gated, and links the hand-written commands") {
    for (size_t i = 1; i < kMirrorCmdCount; ++i) CHECK(std::strcmp(kMirrorCmdNames[i - 1], kMirrorCmdNames[i]) < 0);
    uint32_t ver = 99;
    const char* exts = nullptr;
    CHECK(find_mirror_cmd("vkCmdDraw", &ver, &exts) == WDB_ENTRY(mirror_vkCmdDraw));
    CHECK(ver == VK_API_VERSION_1_0);
    CHECK(find_mirror_cmd("vkCmdPushDescriptorSetKHR", &ver, &exts) == WDB_ENTRY(mirror_vkCmdPushDescriptorSetKHR));
    CHECK(std::string(exts).find("VK_KHR_push_descriptor") != std::string::npos);
    CHECK(find_mirror_cmd("vkQueueSubmit", nullptr, nullptr) == WDB_ENTRY(hw_vkQueueSubmit));  // hand-written
    CHECK(find_mirror_cmd("vkQueueBindSparse", nullptr, nullptr) != nullptr);  // hand-written, rejects
    CHECK(find_mirror_cmd("vkCmdBuildAccelerationStructuresKHR", nullptr, nullptr) == nullptr);  // hidden extension
    // Hand-written, reports no requirements: vkd3d-proton fails device creation if a core command resolves to null.
    CHECK(find_mirror_cmd("vkGetImageSparseMemoryRequirements", nullptr, nullptr) ==
          WDB_ENTRY(hw_vkGetImageSparseMemoryRequirements));
    CHECK(find_mirror_cmd("vkGetDeviceImageSparseMemoryRequirements", &ver, nullptr) ==
          WDB_ENTRY(hw_vkGetDeviceImageSparseMemoryRequirements));
    CHECK(ver == VK_API_VERSION_1_3);
    CHECK(find_mirror_cmd("vkGetDeviceGroupPeerMemoryFeatures", nullptr, nullptr) == nullptr);  // hidden core command
    CHECK(find_mirror_cmd("vkCopyMemoryToImage", nullptr, nullptr) == nullptr);                  // host image copy
}

TEST_CASE("mirror: KHR aliases of promoted extensions resolve to the core handler") {
    // Hand-written: same hw_ symbol family, own entry per alias name.
    for (const char* n : {"vkEnumeratePhysicalDeviceGroupsKHR", "vkGetPhysicalDeviceFeatures2KHR", "vkGetPhysicalDeviceProperties2KHR",
                          "vkGetPhysicalDeviceMemoryProperties2KHR", "vkGetPhysicalDeviceSparseImageFormatProperties2KHR",
                          "vkGetBufferMemoryRequirements2KHR", "vkGetImageMemoryRequirements2KHR"}) {
        uint32_t ver = 99;
        const char* exts = nullptr;
        CHECK_MESSAGE(find_mirror_cmd(n, &ver, &exts) != nullptr, n);
        CHECK_MESSAGE(std::string(exts).find("VK_KHR_") != std::string::npos, n);
    }
    // Generated: the alias has its own entry point (it forwards to the dispatch member of its own name).
    CHECK(find_mirror_cmd("vkTrimCommandPoolKHR", nullptr, nullptr) == WDB_ENTRY(mirror_vkTrimCommandPoolKHR));
    CHECK(find_mirror_cmd("vkCreateSamplerYcbcrConversionKHR", nullptr, nullptr) ==
          WDB_ENTRY(mirror_vkCreateSamplerYcbcrConversionKHR));
    CHECK(find_mirror_cmd("vkTrimCommandPool", nullptr, nullptr) != find_mirror_cmd("vkTrimCommandPoolKHR", nullptr, nullptr));
    // The old EXT (not promoted) stays hidden.
    CHECK(find_mirror_cmd("vkGetBufferDeviceAddressEXT", nullptr, nullptr) == nullptr);
    CHECK(find_mirror_cmd("vkGetBufferDeviceAddressKHR", nullptr, nullptr) == WDB_ENTRY(hw_vkGetBufferDeviceAddressKHR));
}

TEST_CASE("mirror: after a degrade nothing but the sanctioned calls reaches B (invariant 22)") {
    Fixture fx;
    Pool pool;
    VkDescriptorSet set = pool.make<VkDescriptorSet>(0xA100, 0xB100);
    VkBuffer buf = pool.make<VkBuffer>(0xA400, 0xB400);
    VkDescriptorBufferInfo bi{buf, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet w{};
    w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    w.dstSet = set;
    w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    w.descriptorCount = 1;
    w.pBufferInfo = &bi;
    CbState& st = test::g_cb;

    g_b_degraded.store(true);  // another device degraded: B here is still in use
    mirror_vkUpdateDescriptorSets(kDevA, 1, &w, 0, nullptr);
    CHECK(s_update_sets.calls[1] == 1);

    test::g_b_out_of_use = true;  // this device's B is out of use now
    const uint64_t upd = drops(kCmd_vkUpdateDescriptorSets, DropReason::BOutOfUse);
    mirror_vkUpdateDescriptorSets(kDevA, 1, &w, 0, nullptr);
    CHECK(s_update_sets.calls[0] == 2);
    CHECK(s_update_sets.calls[1] == 1);
    CHECK(drops(kCmd_vkUpdateDescriptorSets, DropReason::BOutOfUse) == upd + 1);

    // A command buffer still recording when B went out of use stops recording on B.
    const uint64_t fill = drops(kCmd_vkCmdFillBuffer, DropReason::BOutOfUse);
    mirror_vkCmdFillBuffer(kCbA, buf, 0, 16, 0);
    mirror_vkCmdFillBuffer(kCbA, buf, 0, 16, 0);
    CHECK(s_fill.calls[0] == 2);
    CHECK(s_fill.calls[1] == 0);
    CHECK(!st.b_active);
    CHECK(drops(kCmd_vkCmdFillBuffer, DropReason::BOutOfUse) == fill + 1);
    CHECK(drops(kCmd_vkCmdFillBuffer, DropReason::BNotActive) >= 1);

    // A batch create after the degrade builds on A only: the pipelines exist there alone.
    VkPipelineLayout pl = pool.make<VkPipelineLayout>(0xA7, 0xB7);
    VkGraphicsPipelineCreateInfo gci{};
    gci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    gci.layout = pl;
    VkPipeline pipe = VK_NULL_HANDLE;
    const uint64_t gfx = drops(kCmd_vkCreateGraphicsPipelines, DropReason::BOutOfUse);
    CHECK(mirror_vkCreateGraphicsPipelines(kDevA, VK_NULL_HANDLE, 1, &gci, nullptr, &pipe) == VK_SUCCESS);
    CHECK(s_create_gfx.calls[0] == 1);
    CHECK(s_create_gfx.calls[1] == 0);
    REQUIRE(pipe != VK_NULL_HANDLE);
    CHECK(as_wrapped(pipe)->mask == kMaskA);
    pool.all.push_back(as_wrapped(pipe));
    CHECK(drops(kCmd_vkCreateGraphicsPipelines, DropReason::BOutOfUse) == gfx + 1);

    CHECK(test::g_b_calls_noted == 0);
    g_b_degraded.store(false);
}

TEST_CASE("mirror: a stray B call after a degrade is counted; one inside a sanctioned scope is not (invariant 22)") {
    Fixture fx;
    g_b_degraded.store(true);
    test::g_b_out_of_use = true;
    (void)dtab(&test::g_md, 0);
    CHECK(test::g_b_calls_noted == 0);  // A is never counted
    (void)dtab(&test::g_md, 1);
    CHECK(test::g_b_calls_noted == 1);
    {
        const BSanctioned in_flight;
        {
            const BSanctioned nested;
            (void)dtab(&test::g_md, 1);
        }
        (void)dtab(&test::g_md, 1);
    }
    CHECK(test::g_b_calls_noted == 1);
    const BSanctioned off(false);
    (void)dtab(&test::g_md, 1);
    CHECK(test::g_b_calls_noted == 2);
    g_b_degraded.store(false);
}

// ---- AFR classification (docs/AFR.md 5.1): A's pass of the generated vkCmd* notes what the command buffer carries -------------
namespace {
Seen s_reset_qp, s_exec;
VKAPI_ATTR void VKAPI_CALL fake_reset_query_pool(VkCommandBuffer cb, VkQueryPool, uint32_t, uint32_t) { ++s_reset_qp.calls[side(cb)]; }
VKAPI_ATTR void VKAPI_CALL fake_exec_cmds(VkCommandBuffer cb, uint32_t n, const VkCommandBuffer* cbs) {
    ++s_exec.calls[side(cb)];
    for (uint32_t i = 0; i < n; ++i) s_exec.handles[side(cb)].push_back(bits(cbs[i]));
}
}  // namespace

TEST_CASE("afr: render and both classes are noted in A's pass, and only for commands A executes") {
    Fixture fx;
    Pool pool;
    s_reset_qp.clear();
    for (auto& t : test::g_tab) t.CmdResetQueryPool = fake_reset_query_pool;
    CbState& st = test::g_cb;
    CHECK(st.afr == 0);

    VkBuffer plain = pool.make<VkBuffer>(0xA920, 0xB920);
    mirror_vkCmdFillBuffer(kCbA, plain, 0, 16, 0);  // transfer work: no routing class (kCbXfer only, Stage 2b P3)
    CHECK(st.afr == afr::kCbXfer);
    mirror_vkCmdDraw(kCbA, 3, 1, 0, 0);
    CHECK(st.afr == (afr::kCbRender | afr::kCbXfer));
    VkQueryPool qp = pool.make<VkQueryPool>(0xA921, 0xB921);
    mirror_vkCmdResetQueryPool(kCbA, qp, 0, 1);
    CHECK(st.afr == (afr::kCbRender | afr::kCbBoth | afr::kCbXfer));
    // Stage 2b P4 (I5): without results tracking the reason is noted beside Stage 2a's kCbBoth, nothing else changes
    CHECK(!g_afr_results.load());
    CHECK(st.afr_why == afr::kWhyQueryOther);
    CHECK(st.afr_rec == nullptr);
    CHECK(s_reset_qp.calls[0] == 1);
    CHECK(s_reset_qp.calls[1] == 1);

    // Missing on A: A does not run it, so it classifies nothing (B, which has the view, runs it as today).
    st.afr = 0;
    VkImageView b_only = pool.make<VkImageView>(0, 0xB922, kMaskB);
    VkRenderingAttachmentInfo ca{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    ca.imageView = b_only;
    VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &ca;
    mirror_vkCmdBeginRendering(kCbA, &ri);
    CHECK(s_begin.calls[0] == 0);
    CHECK(st.afr == 0);

    // Dynamic rendering both devices run is render work, and B's recording stays complete.
    VkImageView view = pool.make<VkImageView>(0xA923, 0xB923);
    ca.imageView = view;
    mirror_vkCmdBeginRendering(kCbA, &ri);
    mirror_vkCmdEndRendering(kCbA);
    CHECK(s_begin.calls[0] == 1);
    CHECK(s_begin.calls[1] == 2);
    CHECK(st.afr == afr::kCbRender);
}

TEST_CASE("afr: a transfer into a buffer the CPU reads back makes the command buffer run on both devices") {
    Fixture fx;
    Pool pool;
    CbState& st = test::g_cb;
    VkBuffer readback = pool.make<VkBuffer>(0xA930, 0xB930);
    as_wrapped(readback)->flags = kFlagHostRead;
    VkBuffer plain = pool.make<VkBuffer>(0xA931, 0xB931);
    mirror_vkCmdFillBuffer(kCbA, plain, 0, 16, 0);
    CHECK(st.afr == afr::kCbXfer);
    mirror_vkCmdFillBuffer(kCbA, readback, 0, 16, 0);
    CHECK(st.afr == (afr::kCbBoth | afr::kCbXfer));
    CHECK(st.afr_why == afr::kWhyRbUnpaired);  // Stage 2b P4: the reason, results tracking off (Stage 2a routing)
    CHECK(s_fill.calls[1] == 2);  // readback memory is mirrored on B as before (only shared memory is dropped there)
    CHECK(test::g_gpu_writes.empty());  // not upload class: not a GPU write into upload memory
}

TEST_CASE("afr: every way a command is left out of B's recording marks it incomplete") {
    Fixture fx;
    Pool pool;
    CbState& st = test::g_cb;

    // Shared-host destination: dropped on B.
    VkBuffer shared = pool.make<VkBuffer>(0xA940, 0xB940);
    as_wrapped(shared)->flags = kFlagSharedHost;
    mirror_vkCmdFillBuffer(kCbA, shared, 0, 16, 0);
    CHECK(st.afr == (afr::kCbBIncomplete | afr::kCbXfer));

    // An input missing on B, and the suppressed scope it opens.
    st.afr = 0;
    VkImageView a_only = pool.make<VkImageView>(0xA941, 0, kMaskA);
    VkRenderingAttachmentInfo ca{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    ca.imageView = a_only;
    VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &ca;
    mirror_vkCmdBeginRendering(kCbA, &ri);
    CHECK(st.afr == (afr::kCbRender | afr::kCbBIncomplete));
    st.afr = 0;
    mirror_vkCmdDraw(kCbA, 3, 1, 0, 0);  // suppressed on B
    CHECK(st.afr == (afr::kCbRender | afr::kCbBIncomplete));
    st.afr = 0;
    mirror_vkCmdEndRendering(kCbA);  // the closer is suppressed too
    CHECK(st.afr == afr::kCbBIncomplete);
    CHECK(st.suppress_depth == 0);

    // A command buffer B is not recording.
    st.afr = 0;
    st.b_active = false;
    mirror_vkCmdSetViewport(kCbA, 0, 1, nullptr);
    CHECK(st.afr == afr::kCbBIncomplete);
    st.b_active = true;

    // No entry point on B.
    st.afr = 0;
    test::g_tab[1].CmdSetViewport = nullptr;
    VkViewport vp{};
    mirror_vkCmdSetViewport(kCbA, 0, 1, &vp);
    CHECK(s_viewport.calls[0] == 2);
    CHECK(st.afr == afr::kCbBIncomplete);

    // A command both devices record leaves the flag alone.
    st.afr = 0;
    mirror_vkCmdDraw(kCbA, 3, 1, 0, 0);
    CHECK(st.afr == afr::kCbRender);
}

TEST_CASE("afr: vkCmdExecuteCommands gives the primary what its secondaries carry") {
    Fixture fx;
    s_exec.clear();
    for (auto& t : test::g_tab) t.CmdExecuteCommands = fake_exec_cmds;
    VkCommandBuffer const kSecA1 = reinterpret_cast<VkCommandBuffer>(static_cast<uintptr_t>(0x3100));
    VkCommandBuffer const kSecA2 = reinterpret_cast<VkCommandBuffer>(static_cast<uintptr_t>(0x3200));
    CbState sec1{}, sec2{};
    sec1.dev = sec2.dev = &test::g_md;
    sec1.cb[0] = kSecA1;
    sec1.cb[1] = kCbB;  // only side() of the fake matters
    sec1.b_active = true;
    sec1.afr = afr::kCbRender;
    sec2.cb[0] = kSecA2;
    sec2.cb[1] = kCbB;
    sec2.b_active = true;
    sec2.afr = afr::kCbBoth;
    test::g_cb_more = {&sec1, &sec2};
    CbState& st = test::g_cb;

    const VkCommandBuffer both[2] = {kSecA1, kSecA2};
    mirror_vkCmdExecuteCommands(kCbA, 2, both);
    CHECK(s_exec.calls[0] == 1);
    CHECK(s_exec.calls[1] == 1);
    CHECK(st.afr == (afr::kCbRender | afr::kCbBoth));

    // A secondary that is not recorded on B is filtered out of B's call: B's primary is incomplete.
    st.afr = 0;
    sec2.b_active = false;
    mirror_vkCmdExecuteCommands(kCbA, 2, both);
    CHECK(s_exec.handles[1].size() == 3);  // 2 + 1
    CHECK(st.afr == (afr::kCbRender | afr::kCbBoth | afr::kCbBIncomplete));

    // An unknown secondary: nothing to inherit, and B cannot run it.
    st.afr = 0;
    const VkCommandBuffer unknown = reinterpret_cast<VkCommandBuffer>(static_cast<uintptr_t>(0x3300));
    mirror_vkCmdExecuteCommands(kCbA, 1, &unknown);
    CHECK((st.afr & afr::kCbBIncomplete) != 0);
    test::g_cb_more.clear();
}

// ---- Stage 2b P3: the xfer variant through the generated entry points -------------------------------------------
namespace {
VkCommandBuffer const kXA = reinterpret_cast<VkCommandBuffer>(static_cast<uintptr_t>(0x5000));  // A's variant (stub xfer_cb)
VkCommandBuffer const kXB = reinterpret_cast<VkCommandBuffer>(static_cast<uintptr_t>(0x6000));  // B's
std::vector<VkCommandBuffer> g_xseen;  // every command buffer a recording fake below was called with, in order

void xrec(VkCommandBuffer cb) { g_xseen.push_back(cb); }
VKAPI_ATTR void VKAPI_CALL xfake_copy_buffer(VkCommandBuffer cb, VkBuffer, VkBuffer, uint32_t, const VkBufferCopy*) { xrec(cb); }
VKAPI_ATTR void VKAPI_CALL xfake_barrier2(VkCommandBuffer cb, const VkDependencyInfo*) { xrec(cb); }
VKAPI_ATTR void VKAPI_CALL xfake_draw(VkCommandBuffer cb, uint32_t, uint32_t, uint32_t, uint32_t) { xrec(cb); }
VKAPI_ATTR void VKAPI_CALL xfake_bind_pipeline(VkCommandBuffer cb, VkPipelineBindPoint, VkPipeline) { xrec(cb); }
VKAPI_ATTR void VKAPI_CALL xfake_set_viewport(VkCommandBuffer cb, uint32_t, uint32_t, const VkViewport*) { xrec(cb); }
VKAPI_ATTR void VKAPI_CALL xfake_begin_rendering(VkCommandBuffer cb, const VkRenderingInfo*) { xrec(cb); }
VKAPI_ATTR void VKAPI_CALL xfake_end_rendering(VkCommandBuffer cb) { xrec(cb); }
VKAPI_ATTR void VKAPI_CALL xfake_begin_rp(VkCommandBuffer cb, const VkRenderPassBeginInfo*, VkSubpassContents) { xrec(cb); }
VKAPI_ATTR void VKAPI_CALL xfake_next_subpass(VkCommandBuffer cb, VkSubpassContents) { xrec(cb); }
VKAPI_ATTR void VKAPI_CALL xfake_end_rp(VkCommandBuffer cb) { xrec(cb); }
VKAPI_ATTR void VKAPI_CALL xfake_label(VkCommandBuffer cb, const VkDebugUtilsLabelEXT*) { xrec(cb); }
VKAPI_ATTR void VKAPI_CALL xfake_end_label(VkCommandBuffer cb) { xrec(cb); }
VKAPI_ATTR void VKAPI_CALL xfake_exec(VkCommandBuffer cb, uint32_t, const VkCommandBuffer*) { xrec(cb); }
VKAPI_ATTR void VKAPI_CALL xfake_fill(VkCommandBuffer cb, VkBuffer, VkDeviceSize, VkDeviceSize, uint32_t) { xrec(cb); }

struct XFixture : Fixture {
    XFixture() {
        g_xseen.clear();
        test::g_xfer_cb[0] = kXA;
        test::g_xfer_cb[1] = kXB;
        test::g_xfer_ok[0] = test::g_xfer_ok[1] = true;
        test::g_xfer_calls[0] = test::g_xfer_calls[1] = 0;
        test::g_xfer_exec.clear();
        for (auto& t : test::g_tab) {
            t.CmdCopyBuffer = xfake_copy_buffer;
            t.CmdPipelineBarrier2 = xfake_barrier2;
            t.CmdDraw = xfake_draw;
            t.CmdBindPipeline = xfake_bind_pipeline;
            t.CmdSetViewport = xfake_set_viewport;
            t.CmdBeginRendering = xfake_begin_rendering;
            t.CmdEndRendering = xfake_end_rendering;
            t.CmdBeginRenderPass = xfake_begin_rp;
            t.CmdNextSubpass = xfake_next_subpass;
            t.CmdEndRenderPass = xfake_end_rp;
            t.CmdBeginDebugUtilsLabelEXT = xfake_label;
            t.CmdEndDebugUtilsLabelEXT = xfake_end_label;
            t.CmdExecuteCommands = xfake_exec;
            t.CmdFillBuffer = xfake_fill;
        }
    }
    ~XFixture() {
        g_b_degraded.store(false);
        test::g_b_out_of_use = false;
        test::g_cb_more.clear();
    }
    // the recording wants the variant on both devices (what hw_vkBeginCommandBuffer sets under AFR exec=owner)
    static void want() {
        test::g_cb.xrec = 1;
        test::g_cb.xs[0] = test::g_cb.xs[1] = afr::kXIdle;
    }
    static std::vector<VkCommandBuffer> seen_and_clear() {
        std::vector<VkCommandBuffer> v = g_xseen;
        g_xseen.clear();
        return v;
    }
};
using CbV = std::vector<VkCommandBuffer>;
const VkDependencyInfo kDep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
}  // namespace

TEST_CASE("afr xfer: without xrec nothing reaches a variant, kCbXfer is still noted (F1 at the generated level)") {
    XFixture fx;
    Pool pool;
    VkBuffer src = pool.make<VkBuffer>(0xA1, 0xB1), dst = pool.make<VkBuffer>(0xA2, 0xB2);
    VkBufferCopy rg{0, 0, 4};
    mirror_vkCmdCopyBuffer(kCbA, src, dst, 1, &rg);
    mirror_vkCmdPipelineBarrier2(kCbA, &kDep);
    CHECK(test::g_xfer_calls[0] == 0);
    CHECK(test::g_xfer_calls[1] == 0);
    CHECK(fx.seen_and_clear() == CbV{kCbA, kCbB, kCbA, kCbB});
    CHECK(test::g_cb.afr == afr::kCbXfer);
    CHECK(test::g_cb.xdrop == 0);
}

TEST_CASE("afr xfer: transfers and barriers outside render scopes go into each device's variant; render and state work do not") {
    XFixture fx;
    Pool pool;
    fx.want();
    VkBuffer src = pool.make<VkBuffer>(0xA1, 0xB1), dst = pool.make<VkBuffer>(0xA2, 0xB2);
    VkBufferCopy rg{0, 0, 4};
    mirror_vkCmdCopyBuffer(kCbA, src, dst, 1, &rg);
    CHECK(fx.seen_and_clear() == CbV{kCbA, kXA, kCbB, kXB});  // same arguments, right after each device's full recording
    mirror_vkCmdPipelineBarrier2(kCbA, &kDep);
    CHECK(fx.seen_and_clear() == CbV{kCbA, kXA, kCbB, kXB});
    CHECK(test::g_xfer_calls[0] == 2);
    CHECK(test::g_xfer_calls[1] == 2);
    mirror_vkCmdDraw(kCbA, 3, 1, 0, 0);
    mirror_vkCmdBindPipeline(kCbA, VK_PIPELINE_BIND_POINT_GRAPHICS, VK_NULL_HANDLE);
    VkViewport vp{};
    mirror_vkCmdSetViewport(kCbA, 0, 1, &vp);
    CHECK(fx.seen_and_clear() == CbV{kCbA, kCbB, kCbA, kCbB, kCbA, kCbB});
    CHECK(test::g_xfer_calls[0] == 2);
    CHECK(test::g_cb.afr == (afr::kCbXfer | afr::kCbRender));
    // A variant that could not be made (xfer_cb null) only loses the variant's copy of the command
    test::g_xfer_ok[1] = false;
    mirror_vkCmdPipelineBarrier2(kCbA, &kDep);
    CHECK(fx.seen_and_clear() == CbV{kCbA, kXA, kCbB});
}

TEST_CASE("afr xfer: a barrier inside a dynamic render scope is not in the variant and notes no kCbXfer") {
    XFixture fx;
    Pool pool;
    fx.want();
    VkImageView view = pool.make<VkImageView>(0xA3, 0xB3);
    VkRenderingAttachmentInfo ca{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    ca.imageView = view;
    VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &ca;
    mirror_vkCmdBeginRendering(kCbA, &ri);
    CHECK(test::g_cb.rdepth == 1);
    mirror_vkCmdPipelineBarrier2(kCbA, &kDep);
    CHECK(test::g_cb.afr == afr::kCbRender);  // no kCbXfer: inside a scope
    mirror_vkCmdEndRendering(kCbA);
    CHECK(test::g_cb.rdepth == 0);
    CHECK(fx.seen_and_clear() == CbV{kCbA, kCbB, kCbA, kCbB, kCbA, kCbB});
    CHECK(test::g_xfer_calls[0] == 0);
    mirror_vkCmdPipelineBarrier2(kCbA, &kDep);
    CHECK(fx.seen_and_clear() == CbV{kCbA, kXA, kCbB, kXB});
    CHECK(test::g_cb.afr == (afr::kCbRender | afr::kCbXfer));
}

TEST_CASE("afr xfer: a legacy render pass is replayed empty; labels inside it are replayed too") {
    XFixture fx;
    Pool pool;
    fx.want();
    VkRenderPass rp = pool.make<VkRenderPass>(0xA7, 0xB7);
    VkFramebuffer fb = pool.make<VkFramebuffer>(0xA8, 0xB8);
    VkRenderPassBeginInfo bi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    bi.renderPass = rp;
    bi.framebuffer = fb;
    mirror_vkCmdBeginRenderPass(kCbA, &bi, VK_SUBPASS_CONTENTS_INLINE);
    CHECK(test::g_cb.rdepth == 1);
    VkDebugUtilsLabelEXT lb{VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT};
    lb.pLabelName = "x";
    mirror_vkCmdBeginDebugUtilsLabelEXT(kCbA, &lb);
    mirror_vkCmdDraw(kCbA, 3, 1, 0, 0);                // render work: not replayed
    mirror_vkCmdPipelineBarrier2(kCbA, &kDep);         // inside a scope: not replayed
    mirror_vkCmdEndDebugUtilsLabelEXT(kCbA);
    mirror_vkCmdNextSubpass(kCbA, VK_SUBPASS_CONTENTS_INLINE);
    mirror_vkCmdEndRenderPass(kCbA);
    CHECK(test::g_cb.rdepth == 0);
    CHECK(fx.seen_and_clear() == CbV{kCbA, kXA, kCbB, kXB,   // begin
                                     kCbA, kXA, kCbB, kXB,   // label
                                     kCbA, kCbB,             // draw
                                     kCbA, kCbB,             // barrier
                                     kCbA, kXA, kCbB, kXB,   // end label
                                     kCbA, kXA, kCbB, kXB,   // next subpass
                                     kCbA, kXA, kCbB, kXB}); // end
    CHECK(test::g_cb.afr == afr::kCbRender);  // xfer_always commands note no kCbXfer
}

TEST_CASE("afr xfer: a transfer into a readback buffer is in neither device's variant") {
    XFixture fx;
    Pool pool;
    fx.want();
    VkBuffer readback = pool.make<VkBuffer>(0xA930, 0xB930);
    as_wrapped(readback)->flags = kFlagHostRead;
    mirror_vkCmdFillBuffer(kCbA, readback, 0, 16, 0);
    CHECK(fx.seen_and_clear() == CbV{kCbA, kCbB});
    CHECK(test::g_xfer_calls[0] + test::g_xfer_calls[1] == 0);
    CHECK((test::g_cb.afr & afr::kCbBoth) != 0);  // as Stage 2a
    VkBuffer plain = pool.make<VkBuffer>(0xA931, 0xB931);
    mirror_vkCmdFillBuffer(kCbA, plain, 0, 16, 0);
    CHECK(fx.seen_and_clear() == CbV{kCbA, kXA, kCbB, kXB});
}

TEST_CASE("afr xfer: every B drop of an xfer-class command marks B's variant partial; A's and other drops do not") {
    XFixture fx;
    Pool pool;
    fx.want();
    CbState& st = test::g_cb;
    st.xs[1] = afr::kXRec;  // B's variant is recording, b_active is true: only the drop under test can mark it
    VkBuffer src = pool.make<VkBuffer>(0xA1, 0xB1), dst = pool.make<VkBuffer>(0xA2, 0xB2);
    VkBufferCopy rg{0, 0, 4};

    // B's entry point missing
    test::g_tab[1].CmdCopyBuffer = nullptr;
    mirror_vkCmdCopyBuffer(kCbA, src, dst, 1, &rg);
    CHECK(st.xdrop == 2);
    CHECK(st.xs[1] == afr::kXRec);  // still recording: it ends partial (afr_logic.h xstate_at_end)
    CHECK(st.xs[0] == afr::kXIdle);
    test::g_tab[1].CmdCopyBuffer = xfake_copy_buffer;

    // an input missing on B
    st.xdrop = 0;
    VkBuffer a_only = pool.make<VkBuffer>(0xA5, 0, kMaskA);
    mirror_vkCmdCopyBuffer(kCbA, src, a_only, 1, &rg);
    CHECK(st.xdrop == 2);

    // a draw dropped on B is not in the variant: nothing to mark
    st.xdrop = 0;
    test::g_tab[1].CmdDraw = nullptr;
    mirror_vkCmdDraw(kCbA, 3, 1, 0, 0);
    CHECK(st.xdrop == 0);
    test::g_tab[1].CmdDraw = xfake_draw;

    // the shared-host drop: B never writes host-shared memory in either recording (invariant 12)
    VkBuffer shared = pool.make<VkBuffer>(0xA6, 0xB6);
    as_wrapped(shared)->flags = kFlagSharedHost;
    mirror_vkCmdFillBuffer(kCbA, shared, 0, 16, 0);
    CHECK(st.xdrop == 0);

    // B went out of use while recording (b_live): the gate drops it
    g_b_degraded.store(true);
    test::g_b_out_of_use = true;
    mirror_vkCmdCopyBuffer(kCbA, src, dst, 1, &rg);
    CHECK(st.xdrop == 2);
    CHECK(st.xs[0] == afr::kXIdle);
    CHECK(test::g_b_calls_noted == 0);
}

TEST_CASE("afr xfer: vkCmdExecuteCommands replays the secondaries' variants outside a scope, never inside one") {
    XFixture fx;
    Pool pool;
    fx.want();
    VkCommandBuffer const kSec = reinterpret_cast<VkCommandBuffer>(static_cast<uintptr_t>(0x3100));
    CbState sec{};
    sec.dev = &test::g_md;
    sec.cb[0] = kSec;
    sec.cb[1] = kCbB;
    sec.b_active = true;
    test::g_cb_more = {&sec};
    mirror_vkCmdExecuteCommands(kCbA, 1, &kSec);
    REQUIRE(test::g_xfer_exec.size() == 2);
    CHECK(test::g_xfer_exec[0].d == 0);
    CHECK(test::g_xfer_exec[1].d == 1);
    CHECK(test::g_xfer_exec[0].cbs == CbV{kSec});  // the application's handles
    CHECK(test::g_xfer_exec[1].cbs == CbV{kSec});
    test::g_xfer_exec.clear();
    test::g_cb.rdepth = 1;  // inside a render scope: the secondaries are render-pass-continue ones
    mirror_vkCmdExecuteCommands(kCbA, 1, &kSec);
    CHECK(test::g_xfer_exec.empty());
}

TEST_CASE("afr xfer: a render-pass-continue secondary (rdepth 1 from begin) notes no kCbXfer for its barriers") {
    XFixture fx;
    test::g_cb.rdepth = 1;
    mirror_vkCmdPipelineBarrier2(kCbA, &kDep);
    CHECK(test::g_cb.afr == 0);
    CHECK(test::g_xfer_calls[0] == 0);
}

// ---- chaos exec (docs/CHAOS_EXEC.md 3.6.4, 3.8.1): the generated code under a mismatched pair -------------------------------
namespace {
struct FamSeen {
    uint32_t src[2] = {}, dst[2] = {};
    VkImageLayout old_layout[2] = {}, new_layout[2] = {};
};
FamSeen s_fam;
VKAPI_ATTR void VKAPI_CALL fam_barrier2(VkCommandBuffer cb, const VkDependencyInfo* di) {
    const uint32_t s = side(cb);
    if (!di->imageMemoryBarrierCount) return;
    s_fam.src[s] = di->pImageMemoryBarriers[0].srcQueueFamilyIndex;
    s_fam.dst[s] = di->pImageMemoryBarriers[0].dstQueueFamilyIndex;
    s_fam.old_layout[s] = di->pImageMemoryBarriers[0].oldLayout;
    s_fam.new_layout[s] = di->pImageMemoryBarriers[0].newLayout;
}
uint32_t s_pool_family[2] = {};
VKAPI_ATTR VkResult VKAPI_CALL fam_create_pool(VkDevice d, const VkCommandPoolCreateInfo* ci, const VkAllocationCallbacks*, VkCommandPool* out) {
    const uint32_t s = side(d);
    s_pool_family[s] = ci->queueFamilyIndex;
    *out = real<VkCommandPool>(++g_next_real + (s ? 0xB0000u : 0xA0000u));
    return VK_SUCCESS;
}
VKAPI_ATTR void VKAPI_CALL fam_destroy_pool(VkDevice, VkCommandPool, const VkAllocationCallbacks*) {}
// B's cold cache: COMPILE_REQUIRED and a null element (VI1)
VKAPI_ATTR VkResult VKAPI_CALL cold_create_gfx(VkDevice d, VkPipelineCache, uint32_t n, const VkGraphicsPipelineCreateInfo* cis, const VkAllocationCallbacks*,
                                               VkPipeline* out) {
    const uint32_t s = side(d);
    for (uint32_t i = 0; i < n; ++i) {
        s_create_gfx.handles[s].push_back(static_cast<uint64_t>(cis[i].flags));
        out[i] = s ? VK_NULL_HANDLE : real<VkPipeline>(++g_next_real + 0xA0000u);
    }
    return s ? VK_PIPELINE_COMPILE_REQUIRED : VK_SUCCESS;
}
VkResult s_reset_event[2] = {VK_SUCCESS, VK_SUCCESS};
VKAPI_ATTR VkResult VKAPI_CALL fail_reset_event(VkDevice d, VkEvent) { return s_reset_event[side(d)]; }
}  // namespace

TEST_CASE("chaos exec: under a mismatched pair B failures degrade and queue families are mapped for B") {
    Fixture fx;
    Pool pool;
    hetero::HeteroPair pair;  // the owner's map: every A family -> B family 0
    pair.queues.count_a = 3;
    pair.queues.b_family[0] = pair.queues.b_family[1] = pair.queues.b_family[2] = 0;
    hetero::HeteroDev hd;
    hd.pair = &pair;
    test::g_md.hetero = &hd;
    test::g_hetero_failed.clear();

    // A create B fails: the wrapper is A's alone and the application gets A's result (one degrade, create)
    VkImage img = pool.make<VkImage>(0xA1, 0xB1);
    VkImageViewCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    ci.image = img;
    g_create_view_result[1] = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    VkImageView v = VK_NULL_HANDLE;
    CHECK(mirror_vkCreateImageView(kDevA, &ci, nullptr, &v) == VK_SUCCESS);
    REQUIRE(v != VK_NULL_HANDLE);
    CHECK(as_wrapped(v)->mask == kMaskA);
    pool.all.push_back(as_wrapped(v));
    REQUIRE(test::g_hetero_failed.size() == 1);
    CHECK(test::g_hetero_failed[0].create);
    CHECK(test::g_hetero_failed[0].rb == VK_ERROR_OUT_OF_DEVICE_MEMORY);

    // A batch create B answers VK_PIPELINE_COMPILE_REQUIRED with a null element: A's pipeline, VK_SUCCESS; B's copy has the
    // fail-on-compile flag cleared, A's keeps it
    test::g_hetero_failed.clear();
    s_create_gfx.clear();
    for (uint32_t i = 0; i < 2; ++i) test::g_tab[i].CreateGraphicsPipelines = cold_create_gfx;
    VkPipelineLayout lay = pool.make<VkPipelineLayout>(0xA5, 0xB5);
    VkGraphicsPipelineCreateInfo gci{};
    gci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    gci.layout = lay;
    gci.flags = VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT;
    VkPipeline p = VK_NULL_HANDLE;
    CHECK(mirror_vkCreateGraphicsPipelines(kDevA, VK_NULL_HANDLE, 1, &gci, nullptr, &p) == VK_SUCCESS);
    REQUIRE(p != VK_NULL_HANDLE);
    CHECK(as_wrapped(p)->mask == kMaskA);
    pool.all.push_back(as_wrapped(p));
    REQUIRE(test::g_hetero_failed.size() == 1);
    CHECK(test::g_hetero_failed[0].create);
    CHECK(s_create_gfx.handles[0] == std::vector<uint64_t>{VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT});
    CHECK(s_create_gfx.handles[1] == std::vector<uint64_t>{0});

    // An action B fails: A's result, one degrade (action)
    test::g_hetero_failed.clear();
    for (uint32_t i = 0; i < 2; ++i) test::g_tab[i].ResetEvent = fail_reset_event;
    s_reset_event[1] = VK_ERROR_DEVICE_LOST;
    VkEvent ev = pool.make<VkEvent>(0xA7, 0xB7);
    CHECK(mirror_vkResetEvent(kDevA, ev) == VK_SUCCESS);
    REQUIRE(test::g_hetero_failed.size() == 1);
    CHECK_FALSE(test::g_hetero_failed[0].create);

    // B's command pool gets B's family
    for (uint32_t i = 0; i < 2; ++i) {
        test::g_tab[i].CreateCommandPool = fam_create_pool;
        test::g_tab[i].DestroyCommandPool = fam_destroy_pool;
    }
    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, 0, 2};
    VkCommandPool pl = VK_NULL_HANDLE;
    CHECK(mirror_vkCreateCommandPool(kDevA, &pci, nullptr, &pl) == VK_SUCCESS);
    CHECK(s_pool_family[0] == 2);
    CHECK(s_pool_family[1] == 0);
    pool.all.push_back(as_wrapped(pl));

    // An ownership transfer 2 -> 0 recorded in a pool of family 0 (the acquire half): both families map to B family 0, so B sees no
    // transfer and drops the transition; A sees the application's barrier
    for (uint32_t i = 0; i < 2; ++i) test::g_tab[i].CmdPipelineBarrier2 = fam_barrier2;
    test::g_cb.family_a = 0;
    VkImageMemoryBarrier2 ib{};
    ib.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
    ib.srcQueueFamilyIndex = 2;
    ib.dstQueueFamilyIndex = 0;
    ib.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    ib.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    ib.image = img;
    VkDependencyInfo di{};
    di.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
    di.imageMemoryBarrierCount = 1;
    di.pImageMemoryBarriers = &ib;
    mirror_vkCmdPipelineBarrier2(kCbA, &di);
    CHECK(s_fam.src[0] == 2);
    CHECK(s_fam.dst[0] == 0);
    CHECK(s_fam.src[1] == VK_QUEUE_FAMILY_IGNORED);
    CHECK(s_fam.dst[1] == VK_QUEUE_FAMILY_IGNORED);
    CHECK(s_fam.old_layout[1] == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);  // the acquire half: no second transition on B
    CHECK(s_fam.old_layout[0] == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    CHECK(ib.srcQueueFamilyIndex == 2);  // the application's struct is never touched
    // the release half (recorded in family 2's pool) keeps the transition on B
    test::g_cb.family_a = 2;
    mirror_vkCmdPipelineBarrier2(kCbA, &di);
    CHECK(s_fam.old_layout[1] == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);

    // Outside a pair nothing of this happens (H13): a B failure is the worse result and the object is unwound
    test::g_md.hetero = nullptr;
    test::g_hetero_failed.clear();
    VkImageView v2 = VK_NULL_HANDLE;
    CHECK(mirror_vkCreateImageView(kDevA, &ci, nullptr, &v2) == VK_ERROR_OUT_OF_DEVICE_MEMORY);
    CHECK(v2 == VK_NULL_HANDLE);
    CHECK(test::g_hetero_failed.empty());
    mirror_vkCmdPipelineBarrier2(kCbA, &di);
    CHECK(s_fam.src[1] == 2);
}

// 2026-11-20 (the sparse engineer's report): Wrapped::reserved held both an image's VkFormat and kResPresent, so an odd format
// counted as a presentation image and a swapchain image's format read back as 1. Each fact has its own bits now, and only images,
// views and framebuffers carry kResPresent.
TEST_CASE("wrapper reserved bits: an image's format and kResPresent are separate facts") {
    using namespace wdb::mirror;
    VkImage img = new_wrapped<VkImage>(0x1000, 0x2000, kMaskBoth);
    Wrapped* w = as_wrapped(img);
    wr_set_image_format(w, VK_FORMAT_R16G16B16A16_SFLOAT);  // 97, odd
    CHECK(wr_image_format(w) == VK_FORMAT_R16G16B16A16_SFLOAT);
    CHECK(!present_obj(w));  // before: 97 & 1 made it a presentation image
    w->reserved |= kResPresent;  // a swapchain image
    CHECK(present_obj(w));
    CHECK(wr_image_format(w) == VK_FORMAT_R16G16B16A16_SFLOAT);  // the format survives the bit
    wr_set_image_format(w, VK_FORMAT_B8G8R8A8_UNORM);  // a swapchain's format stored after the bit
    CHECK(present_obj(w));
    CHECK(wr_image_format(w) == VK_FORMAT_B8G8R8A8_UNORM);  // before: a swapchain image's format read back as 1 (R4G4_UNORM_PACK8)
    wr_set_image_format(w, static_cast<VkFormat>(1000156000));  // an extension format: unknown, the bit stays
    CHECK(wr_image_format(w) == VK_FORMAT_UNDEFINED);
    CHECK(present_obj(w));
    // Other types keep their own meaning of the field: a fence's sync bits, a timestamp pool's type are never kResPresent.
    VkFence f = new_wrapped<VkFence>(0x3000, 0x4000, kMaskBoth);
    as_wrapped(f)->reserved = 1;  // armed on A
    CHECK(!present_obj(as_wrapped(f)));
    CHECK(wr_image_format(as_wrapped(f)) == VK_FORMAT_UNDEFINED);
    VkQueryPool q = new_wrapped<VkQueryPool>(0x5000, 0x6000, kMaskBoth);
    as_wrapped(q)->reserved = 1;  // kPoolTimestamp
    CHECK(!present_obj(as_wrapped(q)));
    release_wrapped(as_wrapped(img));
    release_wrapped(as_wrapped(f));
    release_wrapped(as_wrapped(q));
}
