// AFR Stage 2b transport (ARCH D3, docs/stage2b/P2-transport.md): the pure half. Rung, handle and direction names, knob
// parsing, the buffer layout of an image (plan_layout), memory-type picks, host-pointer lengths, the slot state machine,
// the FOREIGN ownership plan and the fallback rules. No Vulkan calls and no layer state: unit-tested on its own
// (tests/unit/test_xfer_logic.cpp). The run-time half is xfer.h / xfer.cpp / xfer_select.cpp.
#pragma once

#include <vulkan/vulkan.h>
#include <vulkan/utility/vk_format_utils.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>

namespace wdb::mirror {

// The device-level capability (topology.h Capabilities::xfer). Order = preference; "next" = +1.
enum class XferRung : uint8_t { Dmabuf, Hostptr, Memcpy };

namespace xfer {

using Rung = XferRung;
enum class Handle : uint8_t { DmaBuf, OpaqueFd, Host, None };   // what the shared memory is exchanged as
enum class Dir : uint8_t { BtoA, AtoB };                         // producer -> consumer
enum class Cap : uint8_t { Auto, Dmabuf, Hostptr, Memcpy };     // WDB_AFR_TRANSPORT (Auto == Dmabuf as a ceiling)
enum class ExportMem : uint8_t { Cached, Wc };                  // WDB_TEST_XFER_MEM

constexpr uint32_t kRungs = 3;
constexpr uint32_t kMaxSlots = 8;
constexpr uint32_t kMaxRegions = 32;

inline uint32_t producer(Dir d) { return d == Dir::BtoA ? 1u : 0u; }
inline uint32_t consumer(Dir d) { return d == Dir::BtoA ? 0u : 1u; }
inline uint32_t idx(Rung r) { return static_cast<uint32_t>(r); }
// The cap as the highest rung it allows.
inline Rung cap_rung(Cap c) { return c == Cap::Auto ? Rung::Dmabuf : static_cast<Rung>(static_cast<uint8_t>(c) - 1); }

inline const char* to_string(Rung r) {
    switch (r) {
        case Rung::Dmabuf: return "dmabuf";
        case Rung::Hostptr: return "hostptr";
        case Rung::Memcpy: return "memcpy";
    }
    return "?";
}
inline const char* to_string(Handle h) {
    switch (h) {
        case Handle::DmaBuf: return "dma_buf";
        case Handle::OpaqueFd: return "opaque_fd";
        case Handle::Host: return "host";
        case Handle::None: return "-";
    }
    return "?";
}
inline const char* to_string(Dir d) { return d == Dir::BtoA ? "b2a" : "a2b"; }
inline const char* to_string(Cap c) {
    switch (c) {
        case Cap::Auto: return "auto";
        case Cap::Dmabuf: return "dmabuf";
        case Cap::Hostptr: return "hostptr";
        case Cap::Memcpy: return "memcpy";
    }
    return "?";
}
inline const char* to_string(ExportMem m) { return m == ExportMem::Cached ? "cached" : "wc"; }

// ---- knob parsing (case-insensitive, surrounding blanks ignored) --------------------------------------------------
inline std::string knob_word(std::string_view s) {
    size_t b = 0, e = s.size();
    while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    std::string t(s.substr(b, e - b));
    for (char& c : t) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return t;
}
inline std::optional<Cap> parse_cap(std::string_view s) {
    const std::string t = knob_word(s);
    if (t == "auto") return Cap::Auto;
    if (t == "dmabuf") return Cap::Dmabuf;
    if (t == "hostptr") return Cap::Hostptr;
    if (t == "memcpy") return Cap::Memcpy;
    return std::nullopt;
}
inline std::optional<Handle> parse_test_handle(std::string_view s) {
    const std::string t = knob_word(s);
    if (t == "dma_buf") return Handle::DmaBuf;
    if (t == "opaque_fd") return Handle::OpaqueFd;
    return std::nullopt;
}
inline std::optional<ExportMem> parse_export_mem(std::string_view s) {
    const std::string t = knob_word(s);
    if (t == "cached") return ExportMem::Cached;
    if (t == "wc") return ExportMem::Wc;
    return std::nullopt;
}
inline std::optional<Rung> parse_rung(std::string_view s) {
    const std::string t = knob_word(s);
    if (t == "dmabuf") return Rung::Dmabuf;
    if (t == "hostptr") return Rung::Hostptr;
    if (t == "memcpy") return Rung::Memcpy;
    return std::nullopt;
}
// A decimal number of at most 9 digits (no sign, no blanks inside).
inline std::optional<uint32_t> parse_small_uint(std::string_view t) {
    if (t.empty() || t.size() > 9) return std::nullopt;
    uint32_t v = 0;
    for (char c : t) {
        if (c < '0' || c > '9') return std::nullopt;
        v = v * 10 + static_cast<uint32_t>(c - '0');
    }
    return v;
}

struct FailKnob {  // WDB_TEST_XFER_FAIL=<rung>:<n>, n >= 1
    Rung rung = Rung::Memcpy;
    uint32_t nth = 0;
};
inline std::optional<FailKnob> parse_fail(std::string_view s) {
    const std::string t = knob_word(s);
    const size_t c = t.find(':');
    if (c == std::string::npos) return std::nullopt;
    const std::optional<Rung> r = parse_rung(std::string_view(t).substr(0, c));
    const std::optional<uint32_t> n = parse_small_uint(knob_word(std::string_view(t).substr(c + 1)));
    if (!r || !n || *n == 0) return std::nullopt;
    return FailKnob{*r, *n};
}

struct BenchKnob {  // WDB_TEST_XFER_BENCH=WxH[,WxH...] (1-4 entries)
    uint32_t n = 0;
    VkExtent2D ext[4]{};
};
inline std::optional<BenchKnob> parse_bench(std::string_view s) {
    const std::string t = knob_word(s);
    BenchKnob b;
    size_t i = 0;
    while (i <= t.size()) {
        size_t j = t.find(',', i);
        if (j == std::string::npos) j = t.size();
        const std::string item = knob_word(std::string_view(t).substr(i, j - i));
        const size_t x = item.find('x');
        if (x == std::string::npos || b.n == 4) return std::nullopt;
        const std::optional<uint32_t> w = parse_small_uint(std::string_view(item).substr(0, x));
        const std::optional<uint32_t> h = parse_small_uint(std::string_view(item).substr(x + 1));
        if (!w || !h || *w == 0 || *h == 0 || *w > 16384 || *h > 16384) return std::nullopt;
        b.ext[b.n++] = VkExtent2D{*w, *h};
        i = j + 1;
    }
    if (b.n == 0) return std::nullopt;
    return b;
}

// ---- what one slot carries: a whole image -------------------------------------------------------------------------
struct Shape {
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkExtent3D extent{};             // depth 1 for 2D
    uint32_t mips = 1, layers = 1;
    VkImageAspectFlags aspects = 0;  // COLOR, or DEPTH and/or STENCIL; 0 = derive from the format
    VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
    // Ruling 65: only these subresources travel (a learned profile's need_mips= / need_layers=). mip_mask: bit m = mip level m
    // (0 = every level); layer_base / layer_count: one range of array layers (layer_count 0 = every layer). The copy-in still
    // moves the whole image from UNDEFINED (the levels and layers left out hold nothing a later frame reads, as the learning
    // run showed by spoiling them).
    uint32_t mip_mask = 0;
    uint32_t layer_base = 0, layer_count = 0;
};
struct Layout {
    VkDeviceSize bytes = 0;          // the slot's size
    uint32_t nregions = 0;
    VkImageAspectFlags aspects = 0;  // what the regions cover (the image barriers' aspect mask)
    VkBufferImageCopy regions[kMaxRegions]{};
};

inline uint64_t round_up(uint64_t v, uint64_t a) { return a ? (v + a - 1) / a * a : v; }
inline uint64_t gcd_u64(uint64_t a, uint64_t b) {
    while (b) {
        const uint64_t t = a % b;
        a = b;
        b = t;
    }
    return a;
}

// nullptr and *out filled, or the reason: "format" (undefined, multi-planar, unknown size, aspect not in the format) |
// "msaa" | "regions" (more than kMaxRegions) | "too_large" (bytes > max_bytes) | "empty" (an extent, mip or layer count 0) |
// "subset" (a mip_mask naming a level the image does not have or none it has, a layer range outside the image).
// One region per (mip, aspect), mip-major, each covering every layer (or the subset's); tightly packed (row length and image height 0);
// offsets aligned to lcm(block bytes, 4) (bufferOffset must be a multiple of the block size, and of 4 for depth/stencil).
inline const char* plan_layout(const Shape& s, VkDeviceSize max_bytes, Layout* out) {
    *out = Layout{};
    const VkFormat f = s.format;
    if (f == VK_FORMAT_UNDEFINED || vkuFormatIsMultiplane(f)) return "format";
    if (s.samples != VK_SAMPLE_COUNT_1_BIT) return "msaa";
    if (!s.extent.width || !s.extent.height || !s.extent.depth || !s.mips || !s.layers) return "empty";
    if (s.mip_mask && (s.mips < 32 ? (s.mip_mask >> s.mips) != 0 : false)) return "subset";
    if (s.layer_count && (s.layer_base >= s.layers || s.layer_count > s.layers - s.layer_base)) return "subset";
    const uint32_t lbase = s.layer_count ? s.layer_base : 0, lcount = s.layer_count ? s.layer_count : s.layers;
    VkImageAspectFlags asp = s.aspects;
    const bool ds = vkuFormatIsDepthOrStencil(f);
    if (!asp) asp = ds ? ((vkuFormatHasDepth(f) ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) | (vkuFormatHasStencil(f) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0))
                       : VK_IMAGE_ASPECT_COLOR_BIT;
    if (ds && (asp & VK_IMAGE_ASPECT_COLOR_BIT)) return "format";
    if (!ds && asp != VK_IMAGE_ASPECT_COLOR_BIT) return "format";
    if ((asp & VK_IMAGE_ASPECT_DEPTH_BIT) && !vkuFormatHasDepth(f)) return "format";
    if ((asp & VK_IMAGE_ASPECT_STENCIL_BIT) && !vkuFormatHasStencil(f)) return "format";
    // Per aspect: bytes per block and the block extent.
    struct Asp {
        VkImageAspectFlagBits bit;
        uint32_t bytes;
        VkExtent3D block;
    } aspects[2];
    uint32_t na = 0;
    if (!ds) {
        const uint32_t b = vkuFormatTexelBlockSize(f);
        const VkExtent3D be = vkuFormatTexelBlockExtent(f);
        if (!b || !be.width || !be.height || !be.depth) return "format";
        aspects[na++] = Asp{VK_IMAGE_ASPECT_COLOR_BIT, b, be};
    } else {
        if (asp & VK_IMAGE_ASPECT_DEPTH_BIT) {
            const uint32_t bits = vkuFormatDepthSize(f);  // the buffer packing: 16-bit depth 2 bytes, 24 and 32-bit depth 4
            const uint32_t b = bits == 16 ? 2u : (bits == 24 || bits == 32) ? 4u : 0u;
            if (!b) return "format";
            aspects[na++] = Asp{VK_IMAGE_ASPECT_DEPTH_BIT, b, {1, 1, 1}};
        }
        if (asp & VK_IMAGE_ASPECT_STENCIL_BIT) aspects[na++] = Asp{VK_IMAGE_ASPECT_STENCIL_BIT, 1, {1, 1, 1}};
    }
    if (uint64_t{s.mips} * na > kMaxRegions) return "regions";
    uint64_t off = 0;
    for (uint32_t m = 0; m < s.mips; ++m) {
        if (s.mip_mask && (m >= 32 || !(s.mip_mask >> m & 1u))) continue;
        const uint32_t w = std::max(1u, s.extent.width >> std::min(m, 31u));
        const uint32_t h = std::max(1u, s.extent.height >> std::min(m, 31u));
        const uint32_t d = std::max(1u, s.extent.depth >> std::min(m, 31u));
        for (uint32_t a = 0; a < na; ++a) {
            const Asp& x = aspects[a];
            const uint64_t align = x.bytes / gcd_u64(x.bytes, 4) * 4;  // lcm(bytes, 4)
            off = round_up(off, align);
            const uint64_t blocks = round_up(w, x.block.width) / x.block.width * (round_up(h, x.block.height) / x.block.height) *
                                    (round_up(d, x.block.depth) / x.block.depth);
            const uint64_t n = blocks * x.bytes * lcount;
            VkBufferImageCopy& r = out->regions[out->nregions++];
            r = VkBufferImageCopy{static_cast<VkDeviceSize>(off), 0, 0, {static_cast<VkImageAspectFlags>(x.bit), m, lbase, lcount}, {0, 0, 0}, {w, h, d}};
            off += n;
            if (off > max_bytes) {
                *out = Layout{};
                return "too_large";
            }
        }
    }
    out->bytes = off;
    out->aspects = asp;
    return nullptr;
}
inline bool supports(const Shape& s, VkDeviceSize max_bytes, const char** why) {
    Layout l;
    const char* w = plan_layout(s, max_bytes, &l);
    if (why) *why = w;
    return w == nullptr;
}

// ---- memory-type picks (UINT32_MAX = none) -----------------------------------------------------------------------
constexpr VkMemoryPropertyFlags kNeverFlags = VK_MEMORY_PROPERTY_PROTECTED_BIT | VK_MEMORY_PROPERTY_DEVICE_COHERENT_BIT_AMD |
                                              VK_MEMORY_PROPERTY_DEVICE_UNCACHED_BIT_AMD;
inline bool type_ok(const VkPhysicalDeviceMemoryProperties& mp, uint32_t bits, uint32_t i) {
    return i < mp.memoryTypeCount && i < 32 && (bits >> i & 1u) && !(mp.memoryTypes[i].propertyFlags & kNeverFlags);
}
// dmabuf exporter: pass 1 HOST_VISIBLE and not DEVICE_LOCAL, pass 2 (UMA drivers such as lavapipe whose only types are
// device-local) any HOST_VISIBLE; within a pass HOST_CACHED first (Cached) or not HOST_CACHED first (Wc).
inline uint32_t pick_export_type(const VkPhysicalDeviceMemoryProperties& mp, uint32_t bits, ExportMem pref) {
    for (int pass = 0; pass < 2; ++pass)
        for (int strict = 1; strict >= 0; --strict)
            for (uint32_t i = 0; i < mp.memoryTypeCount && i < 32; ++i) {
                if (!type_ok(mp, bits, i)) continue;
                const VkMemoryPropertyFlags f = mp.memoryTypes[i].propertyFlags;
                if (!(f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) continue;
                if (pass == 0 && (f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) continue;
                const bool cached = (f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) != 0;
                if (strict && cached != (pref == ExportMem::Cached)) continue;
                return i;
            }
    return UINT32_MAX;
}
// dmabuf importer: among `bits` the type whose flags equal `want` (the exporter's), else the one sharing the most of
// `want`'s flags, then with the fewest flags `want` lacks, then the lowest index. NVIDIA 615 offers a system-memory
// dma-buf as types 0 (no flags) and 3 (HV|HC|HCACHED) and fails the import into type 0 with
// VK_ERROR_OUT_OF_DEVICE_MEMORY: a write-combined (HV|HC) export, which has no equal type there, must land on type 3.
// A host-visible export is never imported into a type without HOST_VISIBLE (none: UINT32_MAX, the c_memory_type step):
// on that driver the failed import left every later allocation of the process's devices, except type 3, failing with
// VK_ERROR_OUT_OF_DEVICE_MEMORY (reproduced outside the layer, docs/AFR.md section 13).
inline uint32_t pick_import_type(const VkPhysicalDeviceMemoryProperties& mp, uint32_t bits, VkMemoryPropertyFlags want) {
    auto ones = [](uint32_t v) {
        int c = 0;
        for (; v; v &= v - 1) ++c;
        return c;
    };
    uint32_t best = UINT32_MAX;
    int best_shared = -1, best_extra = 0;
    for (uint32_t i = 0; i < mp.memoryTypeCount && i < 32; ++i) {
        if (!type_ok(mp, bits, i)) continue;
        const VkMemoryPropertyFlags f = mp.memoryTypes[i].propertyFlags;
        if ((want & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) && !(f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) continue;
        const int shared = ones(f & want), extra = ones(f & ~want);
        if (shared > best_shared || (shared == best_shared && extra < best_extra)) {
            best = i;
            best_shared = shared;
            best_extra = extra;
        }
    }
    return best;
}
// The same rule with a preferred index (the mirror host rung's dmabuf import: B's type of the index the application
// asked for) when its flags equal `want`, else the lowest type of `bits` whose flags equal `want`, else pick_import_type.
// The first two steps are exactly the mirror's old exact-match rule (RADV, where an equal type always exists: unchanged);
// where none exists the old rule gave up (dmabuf_import_failed, 631 times in a stage 1 run on the RTX 5080) and this
// takes the host-visible type sharing the most flags. Never a type without HOST_VISIBLE for a host-visible export.
inline uint32_t pick_import_type(const VkPhysicalDeviceMemoryProperties& mp, uint32_t bits, VkMemoryPropertyFlags want, uint32_t prefer) {
    auto equal = [&](uint32_t i) { return i < mp.memoryTypeCount && i < 32 && (bits >> i & 1u) && mp.memoryTypes[i].propertyFlags == want; };
    if (equal(prefer)) return prefer;
    for (uint32_t i = 0; i < mp.memoryTypeCount && i < 32; ++i)
        if (equal(i)) return i;
    return pick_import_type(mp, bits, want);
}
// hostptr: the first HOST_VISIBLE type of `bits`, HOST_CACHED first.
inline uint32_t pick_hostptr_type(const VkPhysicalDeviceMemoryProperties& mp, uint32_t bits) {
    for (int strict = 1; strict >= 0; --strict)
        for (uint32_t i = 0; i < mp.memoryTypeCount && i < 32; ++i) {
            if (!type_ok(mp, bits, i)) continue;
            const VkMemoryPropertyFlags f = mp.memoryTypes[i].propertyFlags;
            if (!(f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) continue;
            if (strict && !(f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT)) continue;
            return i;
        }
    return UINT32_MAX;
}
// memcpy: exactly Stage 2a's afr_present.cpp pick_type(need = HOST_VISIBLE, prefer): the producer's staging prefers
// HOST_CACHED, the consumer's HOST_COHERENT; only PROTECTED is excluded, as in 2a (T11: the byte-for-byte oracle).
inline uint32_t pick_staging_type(const VkPhysicalDeviceMemoryProperties& mp, uint32_t bits, bool producer_side) {
    const VkMemoryPropertyFlags need = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    const VkMemoryPropertyFlags prefer = producer_side ? VK_MEMORY_PROPERTY_HOST_CACHED_BIT : VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (int pass = 0; pass < 2; ++pass) {
        const VkMemoryPropertyFlags want = pass == 0 ? (need | prefer) : need;
        for (uint32_t i = 0; i < mp.memoryTypeCount && i < 32; ++i) {
            const VkMemoryPropertyFlags f = mp.memoryTypes[i].propertyFlags;
            if ((bits >> i & 1u) && (f & want) == want && !(f & VK_MEMORY_PROPERTY_PROTECTED_BIT)) return i;
        }
    }
    return UINT32_MAX;
}

// ---- host-pointer ranges ---------------------------------------------------------------------------------------------
constexpr uint64_t kMaxHostAlign = 2ull << 20;
inline bool pow2(uint64_t v) { return v && !(v & (v - 1)); }
// align = max(page, align_a, align_b); 0 when either device reports 0, a value is not a power of two, or align > 2 MiB.
inline uint64_t host_align(uint64_t page, uint64_t align_a, uint64_t align_b) {
    if (!align_a || !align_b || !pow2(page) || !pow2(align_a) || !pow2(align_b)) return 0;
    const uint64_t a = std::max({page, align_a, align_b});
    return a > kMaxHostAlign ? 0 : a;
}
// The imported length: the slot's bytes and both buffers' requirement sizes, rounded up to `align`. Both buffers are
// bound at offset 0, so their requirement alignments never matter.
inline uint64_t host_len(uint64_t bytes, uint64_t req_p, uint64_t req_c, uint64_t align) {
    return round_up(std::max({bytes, req_p, req_c}), align);
}

// ---- slot state machine and the ownership protocol -------------------------------------------------------------------
enum class SlotState : uint8_t { Free, Producing, Ready, Consuming, Lost };
inline const char* to_string(SlotState s) {
    switch (s) {
        case SlotState::Free: return "free";
        case SlotState::Producing: return "producing";
        case SlotState::Ready: return "ready";
        case SlotState::Consuming: return "consuming";
        case SlotState::Lost: return "lost";
    }
    return "?";
}
struct SlotOwn {
    bool p_released = false;  // the producer released its buffer to FOREIGN at its last use
    bool c_released = false;  // the consumer did
};
// The buffer barriers a recording emits on one side of a shared rung: an acquire from FOREIGN first? A release to
// FOREIGN last? Memcpy: neither. The producer acquires only after it released (the first use is owned by the first
// family that uses it); the consumer always acquires (the producer's release precedes it) and always releases, so its
// buffer object is not owned by it when the producer writes the same memory next.
struct OwnPlan {
    bool acquire;
    bool release;
};
inline OwnPlan own_plan(Rung r, const SlotOwn& o, bool producer_side) {
    if (r == Rung::Memcpy) return OwnPlan{false, false};
    return producer_side ? OwnPlan{o.p_released, true} : OwnPlan{true, true};
}
// One transition; false = misuse (the state is left as it was).
inline bool slot_step(SlotState* s, SlotState expect, SlotState next) {
    if (*s != expect) return false;
    *s = next;
    return true;
}

// Who may still access a slot (the client knows from its fences): destroy and abort masks.
enum Busy : uint8_t { kBusyNone = 0, kBusyA = 1, kBusyB = 2 };
// Destroy: is side `d` (0 = A, 1 = B) of a slot still busy? `busy` is the channel-wide mask the client gives destroy,
// `lost_busy` what abort_slot recorded for this slot (critique 5: a Lost slot is busy only on the sides it named).
inline bool side_busy(uint8_t busy, uint8_t lost_busy, uint32_t d) {
    return ((busy | lost_busy) >> d & 1u) != 0;
}

// ---- run-time fallback (T8 as corrected by the critique) -------------------------------------------------------------
// Does a channel-creation failure at `step` demote the device's rung? Only a Vulkan or OS failure in a rung-specific
// step does. Shape refusals (plan_layout runs before the ladder and fails the same on every rung), host memory and "B out
// of use" never do.
inline bool step_demotes(const char* step) {
    if (!step) return false;
    if (std::strncmp(step, "shape:", 6) == 0) return false;
    // b_budget (chaos exec, CHAOS_EXEC.md 3.8.3): B's budget refused the slot and degraded B; no lower rung can help.
    return std::strcmp(step, "host_memory") != 0 && std::strcmp(step, "b_out_of_use") != 0 && std::strcmp(step, "b_budget") != 0;
}
// The rung a demotion from `r` lands on: the next rung below `r` whose self-test passed (`ok_mask` bit per rung), else
// memcpy (never self-tested, always available). Memcpy itself has nowhere to go.
inline Rung next_rung(Rung r, uint8_t ok_mask) {
    for (uint32_t i = idx(r) + 1; i < idx(Rung::Memcpy); ++i)
        if (ok_mask >> i & 1u) return static_cast<Rung>(i);
    return Rung::Memcpy;
}

// The image barriers around a transfer copy (critique 6): which fields come from the client's ImageUse and which the
// role fixes.
//   producer in : src from ImageUse        -> TRANSFER / TRANSFER_READ,   layout before -> TRANSFER_SRC_OPTIMAL
//   producer out: TRANSFER / 0             -> dst from ImageUse,           TRANSFER_SRC_OPTIMAL -> after
//   consumer in : src from ImageUse        -> TRANSFER / TRANSFER_WRITE,  layout before -> TRANSFER_DST_OPTIMAL
//   consumer out: TRANSFER / TRANSFER_WRITE -> dst from ImageUse,          TRANSFER_DST_OPTIMAL -> after
struct ImageUse {
    VkImage image = VK_NULL_HANDLE;       // a real handle on the device the command buffer belongs to
    VkImageLayout before = VK_IMAGE_LAYOUT_UNDEFINED;  // producer: the image's layout now; consumer: may be UNDEFINED
    VkImageLayout after = VK_IMAGE_LAYOUT_UNDEFINED;   // the layout the image is left in
    VkPipelineStageFlags src_stage = 0;   // what must finish before the copy (Stage 2a: ALL_COMMANDS)
    VkAccessFlags src_access = 0;         // Stage 2a: MEMORY_WRITE (producer and consumer)
    VkPipelineStageFlags dst_stage = 0;   // what waits for the copy afterwards (Stage 2a: ALL_COMMANDS)
    VkAccessFlags dst_access = 0;         // Stage 2a: MEMORY_READ | MEMORY_WRITE (producer and consumer)
};

}  // namespace xfer
}  // namespace wdb::mirror
