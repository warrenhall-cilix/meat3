// Dependency recon (Stage 2b P5, ARCH D6, WDB_AFR_REPORT), pure logic: the per-unit state machine, the buckets a frame
// close assigns, positions, buffer segment lists, image unit layout, histograms, resource and command-buffer classes,
// access-mask decoding and the knob parsing. No Vulkan and no layer state, so it is unit-tested on its own
// (tests/unit/test_dep_logic.cpp). Design: docs/stage2b/P5-recon.md as corrected by P5-recon.critique.md and
// DECISIONS.md item 16; what this wave built and the hook interface: docs/stage2b/P5-recon.wave1.md.
//
// Frames are stored +1 everywhere (0 = never), so `cur` is the stored form of the frame being built.
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace wdb::mirror::dep {

// ---- access masks (VkAccessFlags2 values; the v1 bits are the same numbers, test_dep_logic.cpp checks them) ----------
namespace acc {
inline constexpr uint64_t kIndirectCommandRead = 0x1, kIndexRead = 0x2, kVertexAttributeRead = 0x4, kUniformRead = 0x8;
inline constexpr uint64_t kInputAttachmentRead = 0x10, kShaderRead = 0x20, kShaderWrite = 0x40, kColorAttachmentRead = 0x80;
inline constexpr uint64_t kDepthStencilAttachmentRead = 0x200, kTransferRead = 0x800, kMemoryRead = 0x8000, kMemoryWrite = 0x10000;
inline constexpr uint64_t kConditionalRenderingRead = 0x100000, kAccelerationStructureRead = 0x200000;
inline constexpr uint64_t kTransformFeedbackCounterRead = 0x4000000;
inline constexpr uint64_t kShaderSampledRead = 0x100000000ull, kShaderStorageRead = 0x200000000ull, kShaderStorageWrite = 0x400000000ull;
inline constexpr uint64_t kShaderBindingTableRead = 0x10000000000ull;
// GPU reads (host reads are not GPU accesses).
inline constexpr uint64_t kReadBits = kIndirectCommandRead | kIndexRead | kVertexAttributeRead | kUniformRead | kInputAttachmentRead |
                                      kShaderRead | kShaderSampledRead | kShaderStorageRead | kShaderBindingTableRead | kColorAttachmentRead |
                                      kDepthStencilAttachmentRead | kTransferRead | kMemoryRead | kTransformFeedbackCounterRead |
                                      kConditionalRenderingRead | kAccelerationStructureRead;
// Reads a barrier's dst side may announce that no command records exactly: shader, uniform, input-attachment and generic
// memory reads. Attachment loads, transfer sources, vertex / index / indirect / count / conditional-rendering / xfb-counter
// reads are recorded by their commands; counting them from a dst mask would invent a read where the command does not read
// (vkd3d-proton's RENDER_TARGET state has COLOR_ATTACHMENT_READ in every transition into it, followed by loadOp CLEAR).
inline constexpr uint64_t kDeclReadBits = kUniformRead | kInputAttachmentRead | kShaderRead | kShaderSampledRead | kShaderStorageRead |
                                          kShaderBindingTableRead | kAccelerationStructureRead | kMemoryRead;
// Writes a barrier declares that no command records exactly (UAV / storage writes). Attachment, transfer and xfb writes are
// recorded by their commands; counting them again from barriers would only move their position.
inline constexpr uint64_t kShaderWriteBits = kShaderWrite | kShaderStorageWrite;
}  // namespace acc

// ---- what one barrier on one resource says (DepEv::aux of a Barrier event) -------------------------------------------
inline constexpr uint16_t kBarSrcRead = 1;         // srcAccessMask has a read bit: a read happened in the window that ends here
inline constexpr uint16_t kBarSrcShaderWrite = 2;  // srcAccessMask has SHADER_WRITE / SHADER_STORAGE_WRITE
inline constexpr uint16_t kBarSrcMemWrite = 4;     // srcAccessMask has MEMORY_WRITE (and no shader write bit)
inline constexpr uint16_t kBarDstRead = 8;         // dstAccessMask has a declared-only read bit: a read follows (position: the barrier)
inline constexpr uint16_t kBarOldUndefined = 16;   // oldLayout UNDEFINED: the contents are discarded
inline constexpr uint16_t kBarQfot = 32;           // a queue family ownership transfer (src != dst family, neither IGNORED)

// DepEv::b of an image Barrier event (ruling 56's proof, afr_depsync_proof.h): old and new layout, with kBarLayouts set; 0 when the
// recording did not say (synthetic events of older tests).
inline constexpr uint64_t kBarLayouts = 1ull << 63;
inline uint64_t pack_layouts(uint32_t old_layout, uint32_t new_layout) {
    return kBarLayouts | static_cast<uint64_t>(old_layout & 0x7fffffffu) | static_cast<uint64_t>(new_layout & 0x7fffffffu) << 31;
}
inline uint32_t old_layout_of(uint64_t b) { return static_cast<uint32_t>(b & 0x7fffffffu); }
inline uint32_t new_layout_of(uint64_t b) { return static_cast<uint32_t>((b >> 31) & 0x7fffffffu); }

inline uint16_t barrier_bits(uint64_t src_access, uint64_t dst_access, bool old_undefined, bool qfot = false) {
    uint16_t b = qfot ? kBarQfot : 0;
    if (src_access & acc::kReadBits) b |= kBarSrcRead;
    if (src_access & acc::kShaderWriteBits) b |= kBarSrcShaderWrite;
    else if (src_access & acc::kMemoryWrite) b |= kBarSrcMemWrite;
    if (dst_access & acc::kDeclReadBits) b |= kBarDstRead;
    if (old_undefined) b |= kBarOldUndefined;
    return b;
}

// ---- per-unit accesses ----------------------------------------------------------------------------------------------
// Read:     exact read (transfer source, loadOp LOAD, read-only attachment, vertex / index / indirect / count buffer, ...)
// ReadDecl: read declared by a barrier's dst side (it follows the barrier)
// ReadWin:  read declared by a barrier's src side (it happened between the unit's previous barrier and this one)
// Write:    exact write; full or partial
// Discard:  the contents become undefined (oldLayout UNDEFINED, loadOp CLEAR / DONT_CARE / NONE over the full area)
// UavWrite: shader write declared by a barrier's src side (an upper bound of its position)
// Touch:    a barrier with no read or write bits and no discard: it only closes the window
enum class Acc : uint8_t { Read, ReadDecl, ReadWin, Write, Discard, UavWrite, Touch };

// The first event a unit had in the current frame (UnitState::t_kind).
enum class First : uint8_t { None, Read, ReadWin, Rmw, Uav, Over };
inline const char* to_string(First f) {
    static const char* const k[] = {"none", "read", "read_win", "rmw", "uav", "over"};
    return k[static_cast<uint8_t>(f) < 6 ? static_cast<uint8_t>(f) : 0];
}

inline constexpr uint32_t kOrdLate = 0xffffffffu;  // position of a write attributed to an earlier frame: its end (quarter 3)

inline constexpr uint8_t kUnitWSinceBar = 1;     // an exact write happened since the unit's last barrier
inline constexpr uint8_t kUnitReplSinceBar = 2;  // ... and the last such write was replicated (its MEMORY_WRITE src is that write)
inline constexpr uint8_t kUnitPartialLayers = 4; // per-mip unit (mips * layers > 64): an event on some layers is partial

struct UnitState {
    uint32_t rw_frame = 0;    // frame of the last render-origin write still in the unit (0: none, replaced by replicated data or discarded)
    uint32_t rw_ord = 0;      // its position in that frame (kOrdLate: attributed to the end of that frame)
    uint32_t t_frame = 0;     // frame of the unit's first event of the current frame
    uint32_t t_ord = 0;       // its position
    uint32_t sync_frame = 0;  // frame of the unit's last barrier or exact access: a src-side event belongs to the window opened then
    uint16_t t_age = 0;       // cur - rw_frame at the first event (0 when rw_frame == 0); saturates
    uint8_t rw_q = 0;         // quarter of rw_ord, set at the close of rw_frame (3 for kOrdLate)
    uint8_t t_rwq = 0;        // rw_q seen by the first event
    First t_kind = First::None;
    uint8_t flags = 0;        // kUnit*
    uint16_t pad = 0;
    bool operator==(const UnitState&) const = default;
};

// What apply_access / apply_barrier did (bits; the tracker counts the last two).
inline constexpr uint8_t kResFirst = 1;     // the access became the unit's first event of the frame
inline constexpr uint8_t kResWinPrev = 2;   // a src-side access attributed to a window opened in an earlier frame
inline constexpr uint8_t kResMemRepl = 4;   // a MEMORY_WRITE src dropped: it declares a replicated transfer write

// One access on one unit at position `pos` of frame `cur`. `render`: a write of render origin (attachment store, declared shader
// write, a transfer whose source held render data, query results, xfb). Pure; the order of the rules is the model
// (docs/stage2b/P5-recon.wave1.md, "Unit model").
inline uint8_t apply_access(UnitState& u, uint32_t cur, Acc a, bool full, bool render, uint32_t pos) {
    const bool src_side = a == Acc::ReadWin || a == Acc::UavWrite;
    if (a == Acc::Touch) return 0;
    if (src_side && u.sync_frame != 0 && u.sync_frame < cur) {
        // The access happened in the window opened in an earlier frame (critique item 1): it is never the first event of cur.
        // A read there changes nothing; a shader write is a write of that frame, unless an exact write came after the window
        // opened (that write is then the unit's content as far as the layer can tell).
        if (a == Acc::UavWrite && !(u.flags & kUnitWSinceBar) && u.sync_frame >= u.rw_frame) {
            u.rw_frame = u.sync_frame;
            u.rw_ord = kOrdLate;
            u.rw_q = 3;
        }
        return kResWinPrev;
    }
    uint8_t res = 0;
    if (u.t_frame != cur) {
        u.t_frame = cur;
        u.t_ord = pos;
        u.t_age = u.rw_frame ? static_cast<uint16_t>(std::min<uint32_t>(cur - u.rw_frame, 0xffff)) : 0;
        u.t_rwq = u.rw_q;
        switch (a) {
            case Acc::Read: case Acc::ReadDecl: u.t_kind = First::Read; break;
            case Acc::ReadWin: u.t_kind = First::ReadWin; break;
            case Acc::Write: u.t_kind = full ? First::Over : First::Rmw; break;
            case Acc::Discard: u.t_kind = First::Over; break;
            case Acc::UavWrite: u.t_kind = First::Uav; break;
            case Acc::Touch: break;
        }
        res = kResFirst;
    }
    switch (a) {
        case Acc::Write:
            if (render) {
                u.rw_frame = cur;
                u.rw_ord = pos;
                u.flags = static_cast<uint8_t>((u.flags | kUnitWSinceBar) & ~kUnitReplSinceBar);
            } else {
                if (full) u.rw_frame = 0;
                u.flags |= kUnitWSinceBar | kUnitReplSinceBar;
            }
            u.sync_frame = cur;
            break;
        case Acc::UavWrite:
            u.rw_frame = cur;
            u.rw_ord = pos;
            break;
        case Acc::Discard:
            u.rw_frame = 0;
            u.sync_frame = cur;
            break;
        case Acc::Read:
            u.sync_frame = cur;
            break;
        default: break;
    }
    return res;
}

// One barrier (barrier_bits) on one unit. Order: the src side (accesses before the barrier), the discard, the dst side; then
// the barrier opens a new window. A MEMORY_WRITE-only src whose window's last exact write was replicated declares that write,
// not a shader write (critique item 1): it is dropped (a read bit on the same src side still counts as ReadWin).
// Returns the kRes* bits of its accesses.
inline uint8_t apply_barrier(UnitState& u, uint32_t cur, uint16_t bits, uint32_t pos) {
    uint8_t out = 0;
    bool uav = (bits & kBarSrcShaderWrite) != 0;
    if (!uav && (bits & kBarSrcMemWrite)) {
        if ((u.flags & kUnitWSinceBar) && (u.flags & kUnitReplSinceBar)) out |= kResMemRepl;
        else uav = true;
    }
    if (uav) out |= apply_access(u, cur, Acc::UavWrite, false, true, pos);
    else if (bits & kBarSrcRead) out |= apply_access(u, cur, Acc::ReadWin, false, false, pos);
    if (bits & kBarOldUndefined) out |= apply_access(u, cur, Acc::Discard, true, false, pos);
    if (bits & kBarDstRead) out |= apply_access(u, cur, Acc::ReadDecl, false, false, pos);
    u.sync_frame = cur;
    u.flags = static_cast<uint8_t>(u.flags & ~(kUnitWSinceBar | kUnitReplSinceBar));
    return out;
}

// ---- buckets at the close of a frame ---------------------------------------------------------------------------------
enum class Bucket : uint8_t { None, Read, Rmw, Uav, Over, Unk, OldOdd, OldEven, kCount };
inline const char* to_string(Bucket b) {
    static const char* const k[] = {"none", "read", "rmw", "uav", "over", "unk", "old_odd", "old_even"};
    return k[static_cast<uint8_t>(b) < 8 ? static_cast<uint8_t>(b) : 0];
}

// Total function of a unit's state at the close of frame `cur` (critique item 9): the age rows need the first event in this
// frame; `unk` is a write in the previous frame with no event in this one.
//   read: first event a read of data render wrote in cur-1; rmw: a partial overwrite of it; uav: a declared shader write over
//   it; over: discarded or fully overwritten; unk: no visible event; old_odd / old_even: a read of render data two or more
//   frames old (under pattern ab an odd age means the other device wrote it).
inline Bucket bucket_of(const UnitState& u, uint32_t cur) {
    if (u.t_frame == cur) {
        if (u.t_age == 0) return Bucket::None;
        const bool reads = u.t_kind == First::Read || u.t_kind == First::ReadWin || u.t_kind == First::Rmw;
        if (u.t_age >= 2) return reads ? ((u.t_age & 1) ? Bucket::OldOdd : Bucket::OldEven) : Bucket::None;
        switch (u.t_kind) {
            case First::Read: case First::ReadWin: return Bucket::Read;
            case First::Rmw: return Bucket::Rmw;
            case First::Uav: return Bucket::Uav;
            case First::Over: return Bucket::Over;
            case First::None: return Bucket::None;
        }
        return Bucket::None;
    }
    return (cur >= 2 && u.rw_frame == cur - 1) ? Bucket::Unk : Bucket::None;
}
inline bool observed(Bucket b) { return b == Bucket::Read || b == Bucket::Rmw; }
inline bool possible(Bucket b) { return b == Bucket::Uav || b == Bucket::Unk; }

// ---- positions (command ordinal in the frame, not GPU time) ----------------------------------------------------------
inline uint8_t quarter(uint32_t pos, uint32_t work) {
    if (pos == kOrdLate) return 3;
    const uint64_t q = 4ull * pos / std::max<uint32_t>(work, 1);
    return static_cast<uint8_t>(std::min<uint64_t>(q, 3));
}
inline constexpr uint8_t kQUnknown = 4;  // the read bin of a ReadWin first event ('?'): the verdict treats it as quarter 0
inline uint8_t read_bin(const UnitState& u, uint32_t work) { return u.t_kind == First::ReadWin ? kQUnknown : quarter(u.t_ord, work); }

// ---- image ranges and units ------------------------------------------------------------------------------------------
// Packed subresource range of an image event (DepEv::a): base_mip:8 | mip_count:8 | base_layer:16 | layer_count:16 | aspect:8.
inline constexpr uint32_t kRemainingMips = 0xff, kRemainingLayers = 0xffff;
struct Range {
    uint32_t base_mip = 0, mips = kRemainingMips, base_layer = 0, layers = kRemainingLayers, aspect = 0;
    bool operator==(const Range&) const = default;
};
inline uint64_t pack_range(uint32_t base_mip, uint32_t mips, uint32_t base_layer, uint32_t layers, uint32_t aspect) {
    auto c = [](uint32_t v, uint32_t max) { return static_cast<uint64_t>(std::min(v, max)); };
    // VK_REMAINING_* (all ones) and anything above the field width saturate to "remaining".
    return c(base_mip, 0xfe) | c(mips, 0xff) << 8 | c(base_layer, 0xfffe) << 16 | c(layers, 0xffff) << 32 | c(aspect, 0xff) << 48;
}
inline Range unpack_range(uint64_t p) {
    return Range{static_cast<uint32_t>(p & 0xff), static_cast<uint32_t>((p >> 8) & 0xff), static_cast<uint32_t>((p >> 16) & 0xffff),
                 static_cast<uint32_t>((p >> 32) & 0xffff), static_cast<uint32_t>((p >> 48) & 0xff)};
}
// The range clamped to an image of `mips` x `layers`; empty (mips or layers 0) when it lies outside.
inline Range resolve_range(Range r, uint32_t mips, uint32_t layers) {
    Range o = r;
    o.base_mip = std::min(r.base_mip, mips);
    o.mips = r.mips == kRemainingMips ? mips - o.base_mip : std::min(r.mips, mips - o.base_mip);
    o.base_layer = std::min(r.base_layer, layers);
    o.layers = r.layers == kRemainingLayers ? layers - o.base_layer : std::min(r.layers, layers - o.base_layer);
    return o;
}
// A view's range seen through a sub-range of the view (render attachments use the whole view: sub = all remaining).
inline Range compose_range(Range view, Range sub) {
    Range o = view;
    o.base_mip = view.base_mip + sub.base_mip;
    o.mips = sub.mips == kRemainingMips ? (view.mips == kRemainingMips ? kRemainingMips : view.mips - std::min(view.mips, sub.base_mip))
                                        : sub.mips;
    o.base_layer = view.base_layer + sub.base_layer;
    o.layers = sub.layers == kRemainingLayers
                   ? (view.layers == kRemainingLayers ? kRemainingLayers : view.layers - std::min(view.layers, sub.base_layer))
                   : sub.layers;
    return o;
}

inline constexpr uint32_t kMaxUnitsPerImage = 64;  // above: one unit per mip level with all its layers
struct ImageLayout {
    uint32_t mips = 1, layers = 1;
    bool per_mip = false;  // units are mips, not subresources
    uint32_t units() const { return per_mip ? mips : mips * layers; }
    uint32_t unit(uint32_t mip, uint32_t layer) const { return per_mip ? mip : mip * layers + layer; }
};
inline ImageLayout image_layout(uint32_t mips, uint32_t layers) {
    mips = std::max<uint32_t>(mips, 1);
    layers = std::max<uint32_t>(layers, 1);
    return ImageLayout{mips, layers, static_cast<uint64_t>(mips) * layers > kMaxUnitsPerImage};
}
inline uint64_t mip_dim(uint32_t d, uint32_t mip) { return std::max<uint64_t>(1, static_cast<uint64_t>(d) >> std::min<uint32_t>(mip, 31)); }
inline uint64_t mip_texels(uint32_t w, uint32_t h, uint32_t d, uint32_t mip) { return mip_dim(w, mip) * mip_dim(h, mip) * mip_dim(d, mip); }

// 128-bit intermediate for the apportioning (size x texels can exceed 64 bits); __extension__ keeps -Wpedantic quiet.
__extension__ typedef unsigned __int128 U128;

// Bytes of each unit: the image's requirement size apportioned by texel count, rounded cumulatively so the units sum to it.
inline std::vector<uint64_t> unit_bytes(uint64_t size, uint32_t w, uint32_t h, uint32_t d, const ImageLayout& l) {
    std::vector<uint64_t> out(l.units(), 0);
    U128 total = 0;
    for (uint32_t m = 0; m < l.mips; ++m) total += static_cast<U128>(mip_texels(w, h, d, m)) * l.layers;
    if (total == 0) return out;
    U128 cum = 0;
    uint64_t prev = 0;
    for (uint32_t m = 0; m < l.mips; ++m) {
        const uint32_t per = l.per_mip ? 1 : l.layers;
        const uint64_t tex = mip_texels(w, h, d, m) * (l.per_mip ? l.layers : 1);
        for (uint32_t i = 0; i < per; ++i) {
            cum += tex;
            const uint64_t upto = static_cast<uint64_t>(cum * size / total);
            out[l.per_mip ? m : m * l.layers + i] = upto - prev;
            prev = upto;
        }
    }
    return out;
}

// Render area packed into a DepEv field: x:16 | y:16 | w:16 | h:16 (extents above 65535 saturate).
inline uint64_t pack_area(int32_t x, int32_t y, uint32_t w, uint32_t h) {
    auto c = [](int64_t v) { return static_cast<uint64_t>(std::clamp<int64_t>(v, 0, 0xffff)); };
    return c(x) | c(y) << 16 | c(w) << 32 | c(h) << 48;
}
// Does the area cover mip `mip` of a w x h image?
inline bool area_full(uint64_t area, uint32_t w, uint32_t h, uint32_t mip) {
    const uint64_t x = area & 0xffff, y = (area >> 16) & 0xffff, aw = (area >> 32) & 0xffff, ah = (area >> 48) & 0xffff;
    return x == 0 && y == 0 && aw >= std::min<uint64_t>(mip_dim(w, mip), 0xffff) && ah >= std::min<uint64_t>(mip_dim(h, mip), 0xffff);
}
// Does a copy / clear region at (x, y, z) of extent (ew, eh, ed) cover mip `mip` of the image?
inline bool region_full(int32_t x, int32_t y, int32_t z, uint32_t ew, uint32_t eh, uint32_t ed, uint32_t w, uint32_t h, uint32_t d, uint32_t mip) {
    return x == 0 && y == 0 && z == 0 && ew >= mip_dim(w, mip) && eh >= mip_dim(h, mip) && ed >= mip_dim(d, mip);
}

// ---- buffer segments of one allocation -------------------------------------------------------------------------------
// Sorted, non-overlapping byte ranges that ever had an event; each carries a UnitState. Split at every event boundary, merged
// at frame close.
struct Seg {
    uint64_t off, len;
    UnitState s;
};
class SegList {
public:
    static constexpr size_t kMaxSegs = 1024;

    explicit SegList(size_t reserve = 8) { segs_.reserve(reserve); }
    const std::vector<Seg>& segs() const { return segs_; }
    std::vector<Seg>& segs() { return segs_; }
    uint64_t coarsened() const { return coarsened_; }

    // Calls f(Seg&) for every piece of [off, off + len), splitting segments at both ends and creating fresh pieces for gaps.
    template <class F>
    void touch(uint64_t off, uint64_t len, F&& f) {
        if (len == 0) return;
        const uint64_t end = off + len < off ? UINT64_MAX : off + len;
        split_at(off);
        split_at(end);
        size_t i = lower(off);
        uint64_t at = off;
        while (at < end) {
            if (i < segs_.size() && segs_[i].off == at) {
                f(segs_[i]);
                at = segs_[i].off + segs_[i].len;
                ++i;
            } else {
                const uint64_t gap_end = i < segs_.size() ? std::min(end, segs_[i].off) : end;
                segs_.insert(segs_.begin() + static_cast<std::ptrdiff_t>(i), Seg{at, gap_end - at, UnitState{}});
                f(segs_[i]);
                at = gap_end;
                ++i;
            }
        }
    }
    // Only the segment that contains `off` (open-ended reads: a vertex / index bind without a size). False when none does.
    template <class F>
    bool touch_containing(uint64_t off, F&& f) {
        size_t i = lower(off);
        if (i < segs_.size() && segs_[i].off == off) return f(segs_[i]), true;
        if (i > 0 && segs_[i - 1].off + segs_[i - 1].len > off) return f(segs_[i - 1]), true;
        return false;
    }

    // At frame close (cur = the frame that closes): adjacent segments whose states are equal once the first-event fields of
    // past frames are cleared merge. Above kMaxSegs the adjacent pair with the smallest combined length merges conservatively.
    void close(uint32_t cur) {
        for (Seg& s : segs_) normalise(s.s, cur);
        size_t w = 0;
        for (size_t i = 0; i < segs_.size(); ++i) {
            if (w > 0 && segs_[w - 1].off + segs_[w - 1].len == segs_[i].off && segs_[w - 1].s == segs_[i].s) {
                segs_[w - 1].len += segs_[i].len;
            } else {
                segs_[w++] = segs_[i];
            }
        }
        segs_.resize(w);
        while (segs_.size() > kMaxSegs) coarsen_one();
    }

    // Exposed for tests: merges the adjacent pair with the smallest combined length (gaps between them become part of it).
    void coarsen_one() {
        if (segs_.size() < 2) return;
        size_t best = 0;
        uint64_t best_len = UINT64_MAX;
        for (size_t i = 0; i + 1 < segs_.size(); ++i) {
            const uint64_t l = segs_[i + 1].off + segs_[i + 1].len - segs_[i].off;
            if (l < best_len) best_len = l, best = i;
        }
        Seg& a = segs_[best];
        const Seg& b = segs_[best + 1];
        a.s = merge_states(a.s, b.s);
        a.len = b.off + b.len - a.off;
        segs_.erase(segs_.begin() + static_cast<std::ptrdiff_t>(best) + 1);
        ++coarsened_;
    }

    static int dependence(First f) {  // Read > Rmw > Uav > Over > nothing
        switch (f) {
            case First::Read: case First::ReadWin: return 4;
            case First::Rmw: return 3;
            case First::Uav: return 2;
            case First::Over: return 1;
            case First::None: return 0;
        }
        return 0;
    }
    static UnitState merge_states(const UnitState& a, const UnitState& b) {
        UnitState o = dependence(a.t_kind) >= dependence(b.t_kind) ? a : b;
        o.rw_frame = std::max(a.rw_frame, b.rw_frame);
        o.rw_ord = std::max(a.rw_ord, b.rw_ord);
        o.rw_q = std::max(a.rw_q, b.rw_q);
        o.sync_frame = std::max(a.sync_frame, b.sync_frame);
        o.flags = static_cast<uint8_t>(a.flags & b.flags);  // "since the barrier" holds only if it holds for both
        return o;
    }

private:
    std::vector<Seg> segs_;
    uint64_t coarsened_ = 0;

    static void normalise(UnitState& s, uint32_t cur) {
        if (s.t_frame <= cur) s.t_frame = 0, s.t_ord = 0, s.t_age = 0, s.t_rwq = 0, s.t_kind = First::None;
    }
    size_t lower(uint64_t off) const {  // first segment with seg.off >= off
        return static_cast<size_t>(std::lower_bound(segs_.begin(), segs_.end(), off, [](const Seg& s, uint64_t o) { return s.off < o; }) -
                                   segs_.begin());
    }
    void split_at(uint64_t at) {
        size_t i = lower(at);
        if (i < segs_.size() && segs_[i].off == at) return;
        if (i == 0) return;
        Seg& p = segs_[i - 1];
        if (p.off + p.len <= at) return;
        Seg tail{at, p.off + p.len - at, p.s};
        p.len = at - p.off;
        segs_.insert(segs_.begin() + static_cast<std::ptrdiff_t>(i), tail);
    }
};

// ---- histograms for percentiles (4 sub-buckets per power of two; the value reported is the bucket's upper bound) -------
class Log2Hist {
public:
    static constexpr size_t kBuckets = 256;
    static size_t index(uint64_t v) {
        if (v < 4) return static_cast<size_t>(v);
        const unsigned e = 63u - static_cast<unsigned>(__builtin_clzll(v));
        const uint64_t sub = (v >> (e - 2)) & 3;
        return 4 + (e - 2) * 4 + static_cast<size_t>(sub);
    }
    static uint64_t upper(size_t i) {
        if (i < 4) return i;
        const size_t shift = (i - 4) / 4, base = 5 + (i - 4) % 4;  // [4 + sub, 5 + sub) << shift
        if (shift >= 64 || base > (UINT64_MAX >> shift)) return UINT64_MAX;
        return (static_cast<uint64_t>(base) << shift) - 1;
    }
    void add(uint64_t v) {
        ++b_[index(v)];
        ++n_;
        max_ = std::max(max_, v);
    }
    uint64_t count() const { return n_; }
    uint64_t max() const { return max_; }
    // Smallest bucket bound with at least p % of the samples at or below it (0 when empty); never above the true maximum.
    uint64_t pct(double p) const {
        if (n_ == 0) return 0;
        uint64_t rank = static_cast<uint64_t>(p / 100.0 * static_cast<double>(n_) + 0.999999);
        rank = std::clamp<uint64_t>(rank, 1, n_);
        uint64_t seen = 0;
        for (size_t i = 0; i < kBuckets; ++i) {
            seen += b_[i];
            if (seen >= rank) return std::min(upper(i), max_);
        }
        return max_;
    }

private:
    uint64_t b_[kBuckets] = {};
    uint64_t n_ = 0, max_ = 0;
};

// ---- per-resource class over the run (AFR_DEP_TOP class=) ------------------------------------------------------------
// Counts are frames, not bytes: in how many frame closes the resource had units in that bucket.
struct ResCounts {
    uint32_t frames_w = 0;  // frames in which render wrote it (a unit still held that frame's write at the close)
    uint32_t e_read = 0, e_rmw = 0, e_uav = 0, e_over = 0, e_unk = 0, old_odd = 0, old_even = 0;
    bool repl_w = false;    // replicated writes seen
    // DECISIONS ruling 43: of the frames_w frames, those in which it was presented: its contents went into a presentation image
    // (a real swapchain image) in the frame that wrote it, by a copy / blit / resolve from it, or (the read invisible) as the
    // image the frame's last render writes went to just before a draw into the presentation image (Tracker::apply_one).
    uint32_t frames_pres = 0;
};
enum class ResClass : uint8_t { XferOnly, Cache, Persistent, Uav, Unknown, Transient };
inline const char* to_string(ResClass c) {
    static const char* const k[] = {"xfer_only", "cache", "persistent", "uav", "unknown", "transient"};
    return k[static_cast<uint8_t>(c) < 6 ? static_cast<uint8_t>(c) : 0];
}
// First match:
//   xfer_only:  render never wrote it (only replicated writes, or none);
//   cache:      long-lived render data: reads of data two or more frames old in at least 2 frames and at least as often as
//               reads of the previous frame's data (a baked probe, a shadow cache refreshed every k frames: stale on the other
//               device in every frame of the other parity, DECISIONS item 16);
//   persistent: read or partially rewritten the frame after render wrote it in at least k = max(1, frames_w / 20) frames;
//   uav:        rewritten by a shader without a discard in at least k frames;
//   unknown:    no visible event the frame after a write in at least k frames;
//   transient:  everything else (discarded or fully overwritten before any read).
inline ResClass res_class(const ResCounts& c) {
    if (c.frames_w == 0) return ResClass::XferOnly;
    const uint32_t k = std::max<uint32_t>(1, c.frames_w / 20);
    const uint32_t old = c.old_odd + c.old_even, e1 = c.e_read + c.e_rmw;
    if (old >= 2 && old >= e1) return ResClass::Cache;
    if (e1 >= k) return ResClass::Persistent;
    if (c.e_uav >= k) return ResClass::Uav;
    if (c.e_unk >= k) return ResClass::Unknown;
    return ResClass::Transient;
}

// ---- command buffer classes at submit ----------------------------------------------------------------------------------
enum class CbClass : uint8_t { Empty, Xfer, Render, Mixed };
inline CbClass cb_class(bool has_render, uint32_t xfer_cmds, uint32_t work, uint32_t events) {
    if (!has_render) return (work == 0 && events == 0) ? CbClass::Empty : CbClass::Xfer;
    return xfer_cmds > 0 ? CbClass::Mixed : CbClass::Render;
}
// Why Stage 2a would run a command buffer on both devices (the reason breakdown; cb_both itself is CbState::afr & kCbBoth).
inline constexpr uint8_t kWhyQuery = 1, kWhyTimestamp = 2, kWhyEvent = 4, kWhyReadback = 8;
// Under results tracking (Stage 2b P4) the breakdown is P4's own submit decision (afr_results.cpp results_plan), mapped onto the
// bits above; P4's reasons that fit none of them (record or ring full, queue overflow, the generic directive) are kWhyOtherForce.
inline constexpr uint8_t kWhyOtherForce = 16;
// Ruling 60 (docs/AFR.md 5.4): a GPU buffer write the owner route would not replicate (afr::kWhyBuf*).
inline constexpr uint8_t kWhyBufWrite = 32;
// What results_plan decided for one submitted command buffer (null: Stage 2a's record-time kCbBoth and the log's bits).
struct Forced {
    bool both = false;  // render work that ran on both devices (P4's both_* statistics count exactly these)
    uint8_t why = 0;    // kWhy* bits of P4's forcing reasons
};

// ---- write origin of transfer-class commands ---------------------------------------------------------------------------
// The commands ARCH D4 / P3 put into the xfer variant as transfers (P3 section 2.2, `afr xfer`, minus barriers, the query
// reset and vkCmdExecuteCommands, which write nothing): the device that skips a frame executes them too, so their writes are
// replicated unless a source held render data (derived) or the destination is readback memory (DECISIONS item 15: those stay
// out of the xfer variant). Every other write is render origin, including vkCmdCopyQueryPoolResults and the buffer markers
// (critique item 3: they depend on queries / work only the owner executes).
inline constexpr std::string_view kReplicatingCmds[] = {
    "vkCmdCopyBuffer", "vkCmdCopyBuffer2", "vkCmdCopyBuffer2KHR",
    "vkCmdCopyImage", "vkCmdCopyImage2", "vkCmdCopyImage2KHR",
    "vkCmdCopyBufferToImage", "vkCmdCopyBufferToImage2", "vkCmdCopyBufferToImage2KHR",
    "vkCmdCopyImageToBuffer", "vkCmdCopyImageToBuffer2", "vkCmdCopyImageToBuffer2KHR",
    "vkCmdBlitImage", "vkCmdBlitImage2", "vkCmdBlitImage2KHR",
    "vkCmdResolveImage", "vkCmdResolveImage2", "vkCmdResolveImage2KHR",
    "vkCmdClearColorImage", "vkCmdClearDepthStencilImage", "vkCmdFillBuffer", "vkCmdUpdateBuffer",
};
inline bool cmd_replicates(std::string_view name) {
    for (std::string_view c : kReplicatingCmds) if (c == name) return true;
    return false;
}

// ---- knobs -------------------------------------------------------------------------------------------------------------
struct Options {
    uint8_t level = 0;         // WDB_AFR_REPORT: 0 off, 1 the recon, 2 also AFR_DEP_RES lines
    uint32_t top = 24;         // WDB_AFR_REPORT_TOP: rows of AFR_DEP_TOP, 1..256
    uint32_t period_s = 60;    // WDB_AFR_REPORT_PERIOD_S: seconds between periodic totals; 0 = only at device destroy
    bool buffers = true;       // WDB_AFR_REPORT_BUFFERS: 0 tracks images only
    // Not a knob. Ruling 54: the recon turned on only by the DEFAULT WDB_AFR_DEPSYNC=auto writes no per-frame AFR_DEP /
    // AFR_DEP_RES line (about 700 bytes a frame: 18.8 MB in 25 s of afr_clear on lavapipe, which also outran meat3's log
    // reader); its INIT, FEND and totals stay.
    bool quiet = false;
    bool on() const { return level > 0; }
};
// Each argument is the variable's value, or null when it is unset. A malformed value keeps the default and appends one
// warning in the form "dep: WDB_AFR_REPORT='yes' is not 0|1|2; using 0".
inline Options parse_options(const char* report, const char* top, const char* period_s, const char* buffers, std::vector<std::string>* warnings) {
    Options o;
    auto num = [](const char* s, uint64_t max, uint64_t* out) {
        if (!s || !*s) return false;
        uint64_t v = 0;
        for (const char* p = s; *p; ++p) {
            if (*p < '0' || *p > '9') return false;
            v = v * 10 + static_cast<uint64_t>(*p - '0');
            if (v > max) return false;
        }
        *out = v;
        return true;
    };
    auto warn = [&](const char* name, const char* v, const char* want, const char* def) {
        if (warnings) warnings->push_back(std::string("dep: ") + name + "='" + v + "' is not " + want + "; using " + def);
    };
    uint64_t v = 0;
    if (report) {
        if (num(report, 2, &v)) o.level = static_cast<uint8_t>(v);
        else warn("WDB_AFR_REPORT", report, "0|1|2", "0");
    }
    if (top) {
        if (num(top, 256, &v) && v >= 1) o.top = static_cast<uint32_t>(v);
        else warn("WDB_AFR_REPORT_TOP", top, "1..256", "24");
    }
    if (period_s) {
        if (num(period_s, 86400, &v)) o.period_s = static_cast<uint32_t>(v);
        else warn("WDB_AFR_REPORT_PERIOD_S", period_s, "0..86400", "60");
    }
    if (buffers) {
        if (num(buffers, 1, &v)) o.buffers = v == 1;
        else warn("WDB_AFR_REPORT_BUFFERS", buffers, "0|1", "1");
    }
    return o;
}

}  // namespace wdb::mirror::dep
