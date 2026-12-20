// AFR Stage 2b P4 ("results come from the device that did the work"), pure logic, part 1: why a command buffer runs on
// both devices, byte ranges and their masking, the footprints of the commands that write readback memory, query
// bookkeeping (what a command buffer did to which queries, which device answers each query, splitting a
// vkGetQueryPoolResults range into runs), and the AFR_RESULTS line. No layer state and no Vulkan calls (Vulkan enums and
// structs are used as plain data), so all of it is unit-tested on its own (tests/unit/test_afr_results.cpp).
// Part 2, the per-device record ring and the delivery state machine, is afr_results_ring.h.
// Design: docs/stage2b/P4-results.md as amended by its critique and DECISIONS.md; how the layer calls this:
// docs/stage2b/P4-results.integration.md.
#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

#include <vulkan/vulkan_core.h>
#include <vulkan/utility/vk_format_utils.h>

namespace wdb::mirror::afr {

// ---- why a command buffer runs on both devices (CbState::afr_why) ----------------------------------------------------
// Record-time reasons (stored in CbState::afr_why by the A pass).
inline constexpr uint32_t kWhyTimestamp = 1u << 0;   // vkCmdWriteTimestamp* (or a copy from a timestamp pool), WDB_AFR_TS=both
inline constexpr uint32_t kWhyEvent = 1u << 1;       // vkCmdSetEvent*, vkCmdResetEvent*, vkCmdWaitEvents*
inline constexpr uint32_t kWhyQueryOther = 1u << 2;  // a query command on a pool type that is not covered
inline constexpr uint32_t kWhyRbUnpaired = 1u << 3;  // transfer into kFlagHostRead memory that has no B mapping
inline constexpr uint32_t kWhyRbShadow = 1u << 4;    // transfer into kFlagHostRead memory that is shadowed (lavapipe shadow_cached)
inline constexpr uint32_t kWhyRbUnsized = 1u << 5;   // the written footprint cannot be computed exactly
inline constexpr uint32_t kWhyRbStorage = 1u << 6;   // a storage descriptor naming kFlagHostRead memory is bound / pushed
inline constexpr uint32_t kWhyRecFull = 1u << 7;     // the command buffer's AfrCbRec reached a cap
inline constexpr uint32_t kWhyOther = 1u << 8;       // generic `afr both` directive (none expected)
// Submit-time (dynamic) reasons, never stored in CbState.
inline constexpr uint32_t kWhyQueryProbation = 1u << 9;   // a covered pool still in its first frames (C6)
inline constexpr uint32_t kWhyQueryCross = 1u << 10;      // a covered pool whose results crossed devices
inline constexpr uint32_t kWhyRingFull = 1u << 11;        // the device's record ring or range ring had no room
// Informational: results the layer tracks; not a reason to run on both.
inline constexpr uint32_t kWhyQuery = 1u << 12;  // covered query uses recorded
inline constexpr uint32_t kWhyRb = 1u << 13;     // paired readback ranges recorded
// Submit-time, added by the critique (problem 9): the queue's B queue has no record slot (more than kMaxSlots B queues).
inline constexpr uint32_t kWhyQueueOverflow = 1u << 14;
// Submit-time (review of critique 8): a later command buffer of the same submit reads, on the GPU, readback memory this one
// writes. Run B-only, its bytes would reach A only after the whole submit, so A's reader could never see them
// (rb_read_later).
inline constexpr uint32_t kWhyRbGpuRead = 1u << 15;
// Ruling 60 (docs/AFR.md 5.4, WDB_AFR_BUFWRITE=both): work that can write a buffer on the GPU in a way the owner route does
// not replicate on the other device. Noted only while g_afr_bufw is on (runtime.h afr_note_bufw*).
inline constexpr uint32_t kWhyBufStorage = 1u << 16;      // a draw / dispatch whose pipeline may write a storage (texel) buffer descriptor
inline constexpr uint32_t kWhyBufUnreflected = 1u << 17;  // a draw / dispatch whose pipeline the layer could not reflect (assumed to write)
inline constexpr uint32_t kWhyBufBda = 1u << 18;          // a draw / dispatch whose pipeline stores through a buffer device address
inline constexpr uint32_t kWhyBufXfer = 1u << 19;         // a buffer write the xfer variant does not replicate faithfully: image-to-buffer
                                                          // copies, query result copies, buffer markers, transform feedback
inline constexpr uint32_t kWhyBufMask = kWhyBufStorage | kWhyBufUnreflected | kWhyBufBda | kWhyBufXfer;
// Bits that make a command buffer run on both devices. The informational bits are left out.
inline constexpr uint32_t kWhyForcingMask = 0x0FFF | kWhyQueueOverflow | kWhyRbGpuRead | kWhyBufMask;
// Number of distinct reason bits.
inline constexpr uint32_t kWhyBits = 20;

// Name of one reason bit (the AFR_BOTH_REASON reason= field and the both_<name> fields of AFR_RESULTS); "?" for anything
// that is not exactly one known bit.
inline const char* why_name(uint32_t single_bit) {
    switch (single_bit) {
        case kWhyTimestamp: return "timestamp";
        case kWhyEvent: return "event";
        case kWhyQueryOther: return "query_other";
        case kWhyRbUnpaired: return "rb_unpaired";
        case kWhyRbShadow: return "rb_shadow";
        case kWhyRbUnsized: return "rb_unsized";
        case kWhyRbStorage: return "rb_storage";
        case kWhyRecFull: return "rec_full";
        case kWhyOther: return "other";
        case kWhyQueryProbation: return "query_probation";
        case kWhyQueryCross: return "query_cross";
        case kWhyRingFull: return "ring_full";
        case kWhyQuery: return "query";
        case kWhyRb: return "rb";
        case kWhyQueueOverflow: return "queue_overflow";
        case kWhyRbGpuRead: return "rb_gpu_read";
        case kWhyBufStorage: return "buf_storage";
        case kWhyBufUnreflected: return "buf_unreflected";
        case kWhyBufBda: return "buf_bda";
        case kWhyBufXfer: return "buf_xfer";
        default: return "?";
    }
}
inline uint32_t why_from_name(const char* s) {
    for (uint32_t b = 0; b < kWhyBits; ++b) {
        const uint32_t bit = 1u << b;
        if (std::strcmp(why_name(bit), s) == 0) return bit;
    }
    return 0;
}

// ---- byte ranges ------------------------------------------------------------------------------------------------------
struct Span {
    uint64_t off, len;  // contiguous bytes [off, off + len)
};
inline bool operator==(const Span& a, const Span& b) { return a.off == b.off && a.len == b.len; }

// `count` rows of `len` bytes, row i at off + i * pitch. pitch <= len (or count == 1) is one contiguous block.
struct StridedRange {
    uint64_t off = 0, len = 0, pitch = 0;
    uint32_t count = 0;
};
inline bool sr_empty(const StridedRange& r) { return r.count == 0 || r.len == 0; }
inline bool sr_contiguous(const StridedRange& r) { return r.count <= 1 || r.pitch <= r.len; }
inline uint64_t sr_begin(const StridedRange& r) { return r.off; }
inline uint64_t sr_end(const StridedRange& r) { return sr_empty(r) ? r.off : r.off + uint64_t{r.count - 1} * r.pitch + r.len; }
inline uint64_t sr_bytes(const StridedRange& r) { return sr_empty(r) ? 0 : sr_contiguous(r) ? sr_end(r) - r.off : uint64_t{r.count} * r.len; }
inline Span sr_row(const StridedRange& r, uint32_t row) { return {r.off + uint64_t{row} * r.pitch, r.len}; }
inline StridedRange sr_span(uint64_t off, uint64_t len) { return {off, len, len, len ? 1u : 0u}; }
// The smallest single span that covers r (used when a mask list overflows: errs towards masking more).
inline StridedRange sr_hull(const StridedRange& a, const StridedRange& b) {
    if (sr_empty(a)) return b;
    if (sr_empty(b)) return a;
    const uint64_t lo = std::min(sr_begin(a), sr_begin(b)), hi = std::max(sr_end(a), sr_end(b));
    return sr_span(lo, hi - lo);
}

// Does any row of m intersect [s, e)? O(1): the rows of a non-contiguous range are sorted and disjoint, so only the first
// row that ends after s can start before e.
inline bool sr_hits(const StridedRange& m, uint64_t s, uint64_t e) {
    if (sr_empty(m) || s >= e) return false;
    if (sr_contiguous(m)) return m.off < e && s < sr_end(m);
    const uint64_t first_end = m.off + m.len;
    const uint64_t j = s < first_end ? 0 : (s - first_end) / m.pitch + 1;
    if (j >= m.count) return false;
    return m.off + j * m.pitch < e;
}

// Exact overlap of two strided ranges, by enumerating the rows of the one with fewer rows (each row O(1)).
inline bool overlaps(const StridedRange& a, const StridedRange& b) {
    if (sr_empty(a) || sr_empty(b)) return false;
    if (sr_end(a) <= sr_begin(b) || sr_end(b) <= sr_begin(a)) return false;
    const StridedRange& few = (sr_contiguous(a) ? 1u : a.count) <= (sr_contiguous(b) ? 1u : b.count) ? a : b;
    const StridedRange& other = &few == &a ? b : a;
    if (sr_contiguous(few)) return sr_hits(other, few.off, sr_end(few));
    for (uint32_t i = 0; i < few.count; ++i) {
        const Span r = sr_row(few, i);
        if (sr_hits(other, r.off, r.off + r.len)) return true;
    }
    return false;
}

// Intervals one row may collect from all masks before subtract_row gives up (see below).
inline constexpr size_t kMaxRowMaskIntervals = 256;

// Writes `out` = row `row` of r minus the union of `masks`. Returns the number of spans (sorted, disjoint, inside the
// row). When the masks cut the row into more pieces than `cap`, or more than kMaxRowMaskIntervals mask rows touch it,
// returns cap + 1: the caller treats the row as fully masked and counts rb_mask_overflow (errs towards not copying).
inline size_t subtract_row(const StridedRange& r, uint32_t row, const StridedRange* masks, size_t nmasks, Span* out, size_t cap) {
    if (sr_empty(r) || row >= r.count) return 0;
    const Span rw = sr_row(r, row);
    const uint64_t s = rw.off, e = rw.off + rw.len;
    Span iv[kMaxRowMaskIntervals];
    size_t n = 0;
    for (size_t k = 0; k < nmasks; ++k) {
        const StridedRange& m = masks[k];
        if (sr_empty(m) || !sr_hits(m, s, e)) continue;
        if (sr_contiguous(m)) {
            if (n == kMaxRowMaskIntervals) return cap + 1;
            iv[n++] = {std::max(s, m.off), std::min(e, sr_end(m)) - std::max(s, m.off)};
            continue;
        }
        const uint64_t first_end = m.off + m.len;
        uint64_t j = s < first_end ? 0 : (s - first_end) / m.pitch + 1;
        for (; j < m.count; ++j) {
            const uint64_t ms = m.off + j * m.pitch;
            if (ms >= e) break;
            if (n == kMaxRowMaskIntervals) return cap + 1;
            const uint64_t lo = std::max(s, ms), hi = std::min(e, ms + m.len);
            if (hi > lo) iv[n++] = {lo, hi - lo};
        }
    }
    std::sort(iv, iv + n, [](const Span& x, const Span& y) { return x.off < y.off; });
    size_t w = 0;
    uint64_t pos = s;
    for (size_t k = 0; k < n; ++k) {
        if (iv[k].off > pos) {
            if (w == cap) return cap + 1;
            out[w++] = {pos, iv[k].off - pos};
        }
        pos = std::max(pos, iv[k].off + iv[k].len);
        if (pos >= e) break;
    }
    if (pos < e) {
        if (w == cap) return cap + 1;
        out[w++] = {pos, e - pos};
    }
    return w;
}

// ---- footprints: the bytes of a buffer a command writes (relative to the buffer) -------------------------------------
inline constexpr uint32_t kMaxFootprintSlices = 64;
struct Footprint {
    StridedRange r[kMaxFootprintSlices];
    uint32_t n = 0;
    bool ok = false;
};
inline Footprint fp_one(const StridedRange& r) {
    Footprint f;
    f.ok = true;
    if (!sr_empty(r)) f.r[f.n++] = r;
    return f;
}
inline Footprint fp_bad() { return Footprint{}; }

inline Footprint fp_buffer_copy(const VkBufferCopy& c) { return fp_one(sr_span(c.dstOffset, c.size)); }
inline Footprint fp_buffer_copy2(const VkBufferCopy2& c) { return fp_one(sr_span(c.dstOffset, c.size)); }
// vkCmdFillBuffer: VK_WHOLE_SIZE fills to the end of the buffer rounded down to a multiple of 4. buf_size is the buffer's
// requirement size: the padding after the buffer's own size belongs to no other resource, so covering it is harmless.
inline Footprint fp_fill(uint64_t off, uint64_t size, uint64_t buf_size) {
    if (size == VK_WHOLE_SIZE) {
        if (off > buf_size) return fp_bad();
        size = (buf_size - off) & ~uint64_t{3};
    }
    return fp_one(sr_span(off, size));
}
inline Footprint fp_update(uint64_t off, uint64_t size) { return fp_one(sr_span(off, size)); }
inline Footprint fp_marker(uint64_t off) { return fp_one(sr_span(off, 4)); }

// vkCmdCopyQueryPoolResults: per query (values + availability-or-status word) words of 4 or 8 bytes, every `stride`.
// values == 0 (a pool type whose value count is unknown) and stride 0 with more than one query (invalid) are unsized.
inline Footprint fp_query_copy(uint64_t off, uint64_t stride, uint32_t count, uint32_t values, VkQueryResultFlags f) {
    if (values == 0 || (count > 1 && stride == 0)) return fp_bad();
    const uint64_t word = (f & VK_QUERY_RESULT_64_BIT) ? 8 : 4;
    const uint64_t extra = (f & (VK_QUERY_RESULT_WITH_AVAILABILITY_BIT | VK_QUERY_RESULT_WITH_STATUS_BIT_KHR)) ? 1 : 0;
    return fp_one(StridedRange{off, (values + extra) * word, count > 1 ? stride : (values + extra) * word, count});
}

// Bytes of one texel (or block, for compressed formats) of `fmt` as vkCmdCopyImageToBuffer writes it for `aspect`; 0 =
// unknown (the copy is then unsized). Depth and stencil follow the buffer layout rules of the Vulkan spec ("Depth/stencil
// formats" under copies between buffers and images).
inline uint32_t copy_texel_bytes(VkFormat fmt, VkImageAspectFlags aspect) {
    if (aspect == VK_IMAGE_ASPECT_STENCIL_BIT) {
        switch (fmt) {
            case VK_FORMAT_S8_UINT: case VK_FORMAT_D16_UNORM_S8_UINT: case VK_FORMAT_D24_UNORM_S8_UINT:
            case VK_FORMAT_D32_SFLOAT_S8_UINT: return 1;
            default: return 0;
        }
    }
    if (aspect == VK_IMAGE_ASPECT_DEPTH_BIT) {
        switch (fmt) {
            case VK_FORMAT_D16_UNORM: case VK_FORMAT_D16_UNORM_S8_UINT: return 2;
            case VK_FORMAT_X8_D24_UNORM_PACK32: case VK_FORMAT_D24_UNORM_S8_UINT: case VK_FORMAT_D32_SFLOAT:
            case VK_FORMAT_D32_SFLOAT_S8_UINT: return 4;
            default: return 0;
        }
    }
    if (aspect != VK_IMAGE_ASPECT_COLOR_BIT) return 0;  // plane aspects and combinations: unsized
    if (fmt == VK_FORMAT_UNDEFINED || vkuFormatIsDepthOrStencil(fmt) || vkuFormatIsMultiplane(fmt)) return 0;
    return vkuFormatTexelBlockSize(fmt);
}

inline uint64_t div_up(uint64_t a, uint64_t b) { return (a + b - 1) / b; }

// vkCmdCopyImageToBuffer region: one strided range per depth slice / array layer (rows of blocks). Unsized (!ok): unknown
// format (0), multi-plane, plane or combined aspects, VK_REMAINING_ARRAY_LAYERS, 3D block formats, more than
// kMaxFootprintSlices slices.
inline Footprint fp_buffer_image_copy(const VkBufferImageCopy& c, VkFormat fmt) {
    const uint32_t texel = copy_texel_bytes(fmt, c.imageSubresource.aspectMask);
    if (texel == 0) return fp_bad();
    if (c.imageSubresource.layerCount == VK_REMAINING_ARRAY_LAYERS) return fp_bad();
    VkExtent3D blk{1, 1, 1};
    if (c.imageSubresource.aspectMask == VK_IMAGE_ASPECT_COLOR_BIT) blk = vkuFormatTexelBlockExtent(fmt);
    if (blk.width == 0 || blk.height == 0 || blk.depth != 1) return fp_bad();
    const uint64_t w = c.imageExtent.width, h = c.imageExtent.height;
    const uint64_t slices = uint64_t{c.imageExtent.depth} * c.imageSubresource.layerCount;
    Footprint f;
    f.ok = true;
    if (w == 0 || h == 0 || slices == 0) return f;
    if (slices > kMaxFootprintSlices) return fp_bad();
    const uint64_t row_len = c.bufferRowLength ? c.bufferRowLength : w;
    const uint64_t img_h = c.bufferImageHeight ? c.bufferImageHeight : h;
    if (row_len < w || img_h < h) return fp_bad();  // invalid region: never guess
    const uint64_t row_bytes = div_up(w, blk.width) * texel;
    const uint64_t row_pitch = div_up(row_len, blk.width) * texel;
    const uint64_t rows = div_up(h, blk.height);
    const uint64_t slice_pitch = div_up(img_h, blk.height) * row_pitch;
    if (rows > UINT32_MAX) return fp_bad();
    for (uint64_t s = 0; s < slices; ++s)
        f.r[f.n++] = StridedRange{c.bufferOffset + s * slice_pitch, row_bytes, row_pitch, static_cast<uint32_t>(rows)};
    return f;
}
inline Footprint fp_buffer_image_copy2(const VkBufferImageCopy2& c, VkFormat fmt) {
    const VkBufferImageCopy r{c.bufferOffset, c.bufferRowLength, c.bufferImageHeight, c.imageSubresource, c.imageOffset, c.imageExtent};
    return fp_buffer_image_copy(r, fmt);
}

// Clips a buffer-relative footprint to [0, req_size) and moves it to allocation offsets. A footprint that needs clipping
// is a malformed command: false (the caller notes kWhyRbUnsized).
inline bool fp_place(Footprint& f, uint64_t bind_off, uint64_t req_size) {
    if (!f.ok) return false;
    for (uint32_t i = 0; i < f.n; ++i) {
        if (sr_end(f.r[i]) > req_size) return false;
        f.r[i].off += bind_off;
    }
    return true;
}

// ---- queries: types, values -------------------------------------------------------------------------------------------
// Values per query as vkGetQueryPoolResults / vkCmdCopyQueryPoolResults write them (without the availability word).
inline uint32_t query_values(VkQueryType t, VkQueryPipelineStatisticFlags stats) {
    switch (t) {
        case VK_QUERY_TYPE_OCCLUSION: return 1;
        case VK_QUERY_TYPE_PIPELINE_STATISTICS: return static_cast<uint32_t>(__builtin_popcount(stats));
        case VK_QUERY_TYPE_TIMESTAMP: return 1;
        case VK_QUERY_TYPE_TRANSFORM_FEEDBACK_STREAM_EXT: return 2;
        case VK_QUERY_TYPE_PRIMITIVES_GENERATED_EXT: return 1;
        case VK_QUERY_TYPE_MESH_PRIMITIVES_GENERATED_EXT: return 1;
        default: return 0;
    }
}
// Covered pools (C1): their queries count work done on the device that ran it. TIMESTAMP only under WDB_AFR_TS=raw.
inline bool query_type_covered(VkQueryType t, bool ts_raw) {
    switch (t) {
        case VK_QUERY_TYPE_OCCLUSION: case VK_QUERY_TYPE_PIPELINE_STATISTICS: case VK_QUERY_TYPE_TRANSFORM_FEEDBACK_STREAM_EXT:
        case VK_QUERY_TYPE_PRIMITIVES_GENERATED_EXT: case VK_QUERY_TYPE_MESH_PRIMITIVES_GENERATED_EXT: return true;
        case VK_QUERY_TYPE_TIMESTAMP: return ts_raw;
        default: return false;
    }
}

// ---- queries: per-query owner ---------------------------------------------------------------------------------------
// The device(s) that ran the full recording containing a query's last End (or Write), or, after a Reset, the full-variant
// devices of the resetting command buffer (critique problem 1c). kOwnNone and kOwnBoth are answered by A.
inline constexpr uint8_t kOwnNone = 0, kOwnA = 1, kOwnB = 2, kOwnBoth = 3;
// Devices as a bit mask: bit 0 = A, bit 1 = B (so a mask is also an owner value).
inline constexpr uint8_t kDevA = 1, kDevB = 2;

// One query's owner, packed so that a reader without the lock sees owner, slot and seq of the same update:
// bits 0-1 owner, bits 2-7 record slot (the B queue's slot, afr_results_ring.h), bits 8-63 ResDev seq of the submit (only
// meaningful for kOwnB: the submit whose B-only full variant ended it).
inline uint64_t qown_pack(uint8_t owner, uint8_t slot, uint64_t seq) {
    return (owner & 3u) | (uint64_t{slot & 0x3Fu} << 2) | (seq << 8);
}
inline uint8_t qown_owner(uint64_t p) { return static_cast<uint8_t>(p & 3u); }
inline uint8_t qown_slot(uint64_t p) { return static_cast<uint8_t>((p >> 2) & 0x3Fu); }
inline uint64_t qown_seq(uint64_t p) { return p >> 8; }
inline constexpr uint64_t kQownSeqMax = (uint64_t{1} << 56) - 1;
// The packed slot of a B-owned query that has no record slot (afr_results_ring.h kSlotNone packs to this). It names no
// record, so ResCore::query_wait answers Lost for it, never Ready: a plan that let a results command buffer run B-only on a
// queue without a slot shows up as q_lost and res_no_slot instead of stale values.
inline constexpr uint8_t kQownNoSlot = 0x3F;

// Owner of a query after an End / Write / Reset run in full by the devices in `full` (critique problem 1c for Reset).
inline uint64_t qown_after(uint8_t full, uint8_t slot, uint64_t seq) {
    const uint8_t o = full & 3u;
    return qown_pack(o, o == kOwnB ? slot : 0, o == kOwnB ? seq : 0);
}

// Queries of every covered pool whose owner is kOwnB now (process-wide; QueryPoolCore keeps it). Such a query's result exists
// on device B only and is read from B by vkGetQueryPoolResults, so B must not be put to rest while it is above 0 (the WDB_LIVE
// rest, layer/live_logic.h b_rest_after_live_off). A sum over devices: with several devices it only delays the rest.
inline std::atomic<int64_t>& queries_on_b() {
    static std::atomic<int64_t> n{0};
    return n;
}

enum class PoolState : uint8_t { Probation, Owned, Cross };
// Frames a covered pool runs on both devices after its first use (C6). DECISIONS.md removed the hang that probation was
// for; it is kept because it still decides whether a resolve recorded after the End (vkd3d-proton resolves in a later
// command list) reads real values on its first use rather than one frame of meaningless ones. 0 switches it off.
inline constexpr uint64_t kQueryProbationFrames = 2;

// Per covered query pool (Wrapped::ext of the VkQueryPool). Writes of `state`, `first_frame` and `q[]` happen under
// ResDev::mu (the submit plan, vkResetQueryPool), except the record-time Cross store; reads in vkGetQueryPoolResults are
// lock-free (acquire).
struct QueryPoolCore {
    VkQueryType type = VK_QUERY_TYPE_OCCLUSION;
    VkQueryPipelineStatisticFlags stats = 0;
    uint32_t count = 0;
    uint32_t values = 0;  // query_values; 0 = unknown
    std::atomic<uint8_t> state{static_cast<uint8_t>(PoolState::Probation)};
    std::atomic<uint64_t> first_frame{UINT64_MAX};
    std::atomic<bool> cross_logged{false};
    std::unique_ptr<std::atomic<uint64_t>[]> q;  // count entries, qown_pack
    uint64_t handle = 0;                         // the application's VkQueryPool (log lines only)

    QueryPoolCore(VkQueryType t, VkQueryPipelineStatisticFlags s, uint32_t n)
        : type(t), stats(s), count(n), values(query_values(t, s)), q(new std::atomic<uint64_t>[n ? n : 1]) {
        for (uint32_t i = 0; i < (n ? n : 1); ++i) q[i].store(0, std::memory_order_relaxed);
    }
    ~QueryPoolCore() {
        int64_t b = 0;
        for (uint32_t i = 0; i < count; ++i) b += qown_owner(q[i].load(std::memory_order_relaxed)) == kOwnB ? 1 : 0;
        if (b) queries_on_b().fetch_sub(b, std::memory_order_acq_rel);
    }
    QueryPoolCore(const QueryPoolCore&) = delete;
    QueryPoolCore& operator=(const QueryPoolCore&) = delete;
    PoolState st() const { return static_cast<PoolState>(state.load(std::memory_order_acquire)); }
    uint64_t own(uint32_t i) const { return q[i].load(std::memory_order_acquire); }
    void set_own(uint32_t i, uint64_t p) {
        const uint64_t was = q[i].exchange(p, std::memory_order_acq_rel);
        const int d = (qown_owner(p) == kOwnB ? 1 : 0) - (qown_owner(was) == kOwnB ? 1 : 0);
        if (d) queries_on_b().fetch_add(d, std::memory_order_acq_rel);
    }
    // True the first time the pool becomes Cross (the caller logs AFR_QUERY_CROSS once and counts q_cross_pools).
    bool make_cross() {
        state.store(static_cast<uint8_t>(PoolState::Cross), std::memory_order_release);
        return !cross_logged.exchange(true, std::memory_order_acq_rel);
    }
    // Host reset (vkResetQueryPool) of [first, first + n): owner none on every query; A answers.
    void host_reset(uint32_t first, uint32_t n) {
        for (uint32_t i = first; i < first + n && i < count; ++i) set_own(i, 0);
    }
};

// ---- record time: what a command buffer did to queries and readback memory (AfrCbRec) --------------------------------
enum class QueryOp : uint8_t { Begin, End, Reset, Copy, Write };
struct AfrQueryUse {
    QueryPoolCore* pool;
    uint32_t first, count;
    QueryOp op;
    bool wait;  // Copy: VK_QUERY_RESULT_WAIT_BIT
    bool self;  // Copy: every source query was ended earlier in this command buffer (primary order)
};
// A write into paired readback memory: allocation (an opaque key, the MemExt) and the bytes as allocation offsets.
struct AfrRbWrite {
    const void* alloc;
    StridedRange r;
};
inline constexpr size_t kMaxCbQueryUses = 4096;
inline constexpr size_t kMaxCbRanges = 4096;
inline constexpr size_t kMaxCbReads = 64;  // distinct paired allocations a command buffer reads on the GPU (critique 8)
inline constexpr size_t kMaxCbSets = 64;   // descriptor sets bound (critique 7)

struct AfrCbRec {
    struct Ended {
        const QueryPoolCore* pool;
        uint32_t lo, hi;  // [lo, hi) ended in this command buffer and not reset since
    };
    std::vector<AfrQueryUse> q;
    std::vector<AfrRbWrite> rb;
    std::vector<const void*> reads;  // paired allocations read by transfers / vertex / index / indirect (critique 8)
    bool reads_all = false;          // `reads` overflowed: treat as reading every paired allocation
    bool rb_self_read = false;       // a GPU read of an allocation this command buffer wrote before (in recording order): a
                                     // variant on the other device would read it without the write (rb_read_later)
    std::vector<const void*> sets;   // descriptor sets bound (re-tested at submit, critique 7)
    bool sets_all = false;           // `sets` overflowed: the caller keeps kWhyRbStorage conservative
    std::vector<Ended> ended;
    uint32_t b_only_ends = 0;  // informational

    // reset_cb_state: keep capacity (no heap once warm, invariant 10).
    void clear() {
        q.clear();
        rb.clear();
        reads.clear();
        sets.clear();
        ended.clear();
        reads_all = sets_all = rb_self_read = false;
        b_only_ends = 0;
    }
    bool has_results() const { return !q.empty() || !rb.empty(); }
    bool has_ends() const {
        for (const AfrQueryUse& u : q)
            if (u.op == QueryOp::End || u.op == QueryOp::Write || u.op == QueryOp::Reset) return true;
        return false;
    }
};

namespace detail {
inline void ended_add(AfrCbRec& r, const QueryPoolCore* p, uint32_t lo, uint32_t hi) {
    for (AfrCbRec::Ended& e : r.ended) {
        if (e.pool == p && lo <= e.hi && e.lo <= hi) {  // touching or overlapping: merge
            e.lo = std::min(e.lo, lo);
            e.hi = std::max(e.hi, hi);
            // a merge can make two entries touch: fold the others in
            for (size_t k = 0; k < r.ended.size();) {
                AfrCbRec::Ended& o = r.ended[k];
                if (&o != &e && o.pool == p && o.lo <= e.hi && e.lo <= o.hi) {
                    e.lo = std::min(e.lo, o.lo);
                    e.hi = std::max(e.hi, o.hi);
                    o = r.ended.back();
                    r.ended.pop_back();
                    k = 0;
                    continue;
                }
                ++k;
            }
            return;
        }
    }
    r.ended.push_back({p, lo, hi});
}
inline void ended_remove(AfrCbRec& r, const QueryPoolCore* p, uint32_t lo, uint32_t hi) {
    const size_t n = r.ended.size();
    for (size_t k = 0; k < n; ++k) {
        AfrCbRec::Ended e = r.ended[k];
        if (e.pool != p || hi <= e.lo || e.hi <= lo) continue;
        r.ended[k].hi = r.ended[k].lo;  // emptied; the pieces outside [lo, hi) are added back
        if (e.lo < lo) r.ended.push_back({p, e.lo, lo});
        if (hi < e.hi) r.ended.push_back({p, hi, e.hi});
    }
    r.ended.erase(std::remove_if(r.ended.begin(), r.ended.end(), [](const AfrCbRec::Ended& e) { return e.lo >= e.hi; }), r.ended.end());
}
inline bool ended_covers(const AfrCbRec& r, const QueryPoolCore* p, uint32_t lo, uint32_t hi) {
    uint32_t pos = lo;
    bool moved = true;
    while (pos < hi && moved) {
        moved = false;
        for (const AfrCbRec::Ended& e : r.ended)
            if (e.pool == p && e.lo <= pos && pos < e.hi) {
                pos = e.hi;
                moved = true;
            }
    }
    return pos >= hi;
}
}  // namespace detail

// Result of one record-time note: bits to OR into CbState::afr_why (kWhyQuery, kWhyRecFull), and whether this note made
// the pool Cross for the first time (the caller logs AFR_QUERY_CROSS ... why=record).
struct NoteOut {
    uint32_t why = 0;
    bool cross_first = false;
};

// A covered query command recorded in the A pass. `primary`: the command buffer is a primary. A Copy whose sources were
// not all ended earlier in the same command buffer (self = 0) makes the pool Cross at record time, but only in a primary:
// in a secondary the decision waits for the merge into its primary (critique 11d).
inline NoteOut rec_note_query(AfrCbRec& r, QueryPoolCore* p, uint32_t first, uint32_t count, QueryOp op, VkQueryResultFlags flags, bool primary) {
    NoteOut o;
    if (r.q.size() >= kMaxCbQueryUses) {
        o.why = kWhyRecFull;
        return o;
    }
    if (op == QueryOp::Write) count = 1;
    AfrQueryUse u{p, first, count, op, (flags & VK_QUERY_RESULT_WAIT_BIT) != 0, false};
    switch (op) {
        case QueryOp::End: case QueryOp::Write: detail::ended_add(r, p, first, first + count); break;
        case QueryOp::Reset: detail::ended_remove(r, p, first, first + count); break;
        case QueryOp::Copy:
            u.self = detail::ended_covers(r, p, first, first + count);
            if (!u.self && primary) o.cross_first = p->make_cross();
            break;
        case QueryOp::Begin: break;
    }
    r.q.push_back(u);
    o.why = kWhyQuery;
    return o;
}

// A readback write in the A pass, already placed (fp_place). Over the cap: kWhyRecFull (the ranges already in the list
// are harmless: a command buffer that runs on both devices produces no B record).
inline uint32_t rec_note_rb(AfrCbRec& r, const void* alloc, const Footprint& f) {
    if (r.rb.size() + f.n > kMaxCbRanges) return kWhyRecFull;
    for (uint32_t i = 0; i < f.n; ++i) r.rb.push_back({alloc, f.r[i]});
    return f.n ? kWhyRb : 0;
}
inline void rec_note_read(AfrCbRec& r, const void* alloc) {
    if (!r.rb_self_read)
        for (const AfrRbWrite& x : r.rb)
            if (x.alloc == alloc) {
                r.rb_self_read = true;
                break;
            }
    if (r.reads_all) return;
    if (std::find(r.reads.begin(), r.reads.end(), alloc) != r.reads.end()) return;
    if (r.reads.size() >= kMaxCbReads) {
        r.reads_all = true;
        r.reads.clear();
        return;
    }
    r.reads.push_back(alloc);
}
inline void rec_note_set(AfrCbRec& r, const void* set) {
    if (r.sets_all) return;
    if (std::find(r.sets.begin(), r.sets.end(), set) != r.sets.end()) return;
    if (r.sets.size() >= kMaxCbSets) {
        r.sets_all = true;
        r.sets.clear();
        return;
    }
    r.sets.push_back(set);
}

// vkCmdExecuteCommands: append a secondary's record to its primary in primary order, re-running the self / ended
// bookkeeping there (so a resolve in the secondary of a query the primary ended is self-contained). Returns the why bits to
// OR into the primary and the number of pools this merge made Cross for the first time (the caller logs each with
// why=record; `crossed` receives up to `cap` of them).
inline NoteOut rec_merge_secondary(AfrCbRec& prim, const AfrCbRec& sec, QueryPoolCore** crossed, size_t cap, size_t* ncrossed) {
    NoteOut o;
    size_t nc = 0;
    for (const AfrQueryUse& u : sec.q) {
        NoteOut n = rec_note_query(prim, u.pool, u.first, u.count, u.op, u.wait ? VK_QUERY_RESULT_WAIT_BIT : 0, true);
        o.why |= n.why;
        if (n.cross_first && nc < cap) crossed[nc++] = u.pool;
        if (n.why & kWhyRecFull) break;
    }
    if (prim.rb.size() + sec.rb.size() > kMaxCbRanges) o.why |= kWhyRecFull;
    else {
        prim.rb.insert(prim.rb.end(), sec.rb.begin(), sec.rb.end());
        if (!sec.rb.empty()) o.why |= kWhyRb;
    }
    prim.rb_self_read = prim.rb_self_read || sec.rb_self_read;
    if (sec.reads_all) {
        prim.reads_all = true;
        prim.reads.clear();
    } else
        for (const void* a : sec.reads) rec_note_read(prim, a);
    if (sec.sets_all) {
        prim.sets_all = true;
        prim.sets.clear();
    } else
        for (const void* s : sec.sets) rec_note_set(prim, s);
    if (ncrossed) *ncrossed = nc;
    return o;
}

// Before routing a submit (critique 8, the same-submit case): does command buffer i write readback memory that a later
// command buffer of the same submit reads on the GPU? Such a writer must not run B-only (kWhyRbGpuRead): its record is
// copied to A only once B finished the submit, which is after A ran the reader, so no wait inside the submit can supply the
// bytes. Conservative: it does not ask whether the reader will run on A. recs[k] may be null (no record).
// Also true when the writer itself reads such an allocation after writing it (rb_self_read): the other device's variant
// would run the read without the write (found by Stage 2b P10's afr_cached_upload on lavapipe).
inline bool rb_read_later(const AfrCbRec* const* recs, size_t n, size_t i) {
    const AfrCbRec* w = i < n ? recs[i] : nullptr;
    if (!w || w->rb.empty()) return false;
    if (w->rb_self_read) return true;
    for (size_t j = i + 1; j < n; ++j) {
        const AfrCbRec* r = recs[j];
        if (!r) continue;
        if (r->reads_all) return true;
        for (const AfrRbWrite& x : w->rb)
            if (std::find(r->reads.begin(), r->reads.end(), x.alloc) != r->reads.end()) return true;
    }
    return false;
}

// ---- submit time: query reasons and bookkeeping (under ResDev::mu, in submission order) ------------------------------
// Dynamic reasons from the pools a command buffer uses: probation (first kQueryProbationFrames frames after the pool's
// first submit) and Cross. Ends probation when it has run its course (stores Owned).
inline uint32_t query_dyn_reasons(const AfrCbRec* r, uint64_t frame) {
    if (!r) return 0;
    uint32_t why = 0;
    for (const AfrQueryUse& u : r->q) {
        QueryPoolCore* p = u.pool;
        PoolState s = p->st();
        if (s == PoolState::Cross) {
            why |= kWhyQueryCross;
            continue;
        }
        if (s == PoolState::Probation) {
            uint64_t ff = p->first_frame.load(std::memory_order_relaxed);
            if (ff == UINT64_MAX) {
                ff = frame;
                p->first_frame.store(frame, std::memory_order_relaxed);
            }
            if (frame >= ff + kQueryProbationFrames) {
                uint8_t exp = static_cast<uint8_t>(PoolState::Probation);
                p->state.compare_exchange_strong(exp, static_cast<uint8_t>(PoolState::Owned), std::memory_order_acq_rel);
                if (p->st() == PoolState::Cross) why |= kWhyQueryCross;
            } else
                why |= kWhyQueryProbation;
        }
    }
    return why;
}

struct QueryApplyOut {
    uint32_t ends_b = 0;      // covered Ends / Writes run in full on B only (q_ends_b)
    uint32_t cross_new = 0;   // pools made Cross for the first time by this command buffer (q_cross_pools; log why=submit)
    uint32_t glitch = 0;      // copies that read meaningless values on one device (q_cross_glitch)
    uint32_t desync = 0;      // pools made Cross because a device ran neither variant (q_desync)
    QueryPoolCore* crossed[8] = {};
    uint32_t ncrossed = 0;
};
namespace detail {
inline void cross(QueryPoolCore* p, QueryApplyOut* o) {
    if (p->make_cross()) {
        ++o->cross_new;
        if (o->ncrossed < 8) o->crossed[o->ncrossed++] = p;
    }
}
}  // namespace detail

// Owner bookkeeping for one command buffer (critique problems 1c, 4 and 10; DECISIONS.md "query conflict" ruling).
// full: devices that run its full variant (kDevA | kDevB). none: devices that execute this submit but run neither the
// full nor the xfer variant of it (a lost xfer variant, P3 X5): their query availability no longer follows the
// application, so every pool it uses becomes Cross (full variants on both devices from the next submit, whose resets
// re-synchronise the queries). An xfer-variant execution never becomes an owner (ruling).
//   Reset       owner = full (both -> none: A answers), seq when B only
//   End, Write  owner = full, seq when B only
//   Begin       nothing (the ruling's empty begin / end pairs keep availability equal: no reset fill exists)
//   Copy        for each device d in full and source query q owned by exactly the other device: the copy on d reads a
//               meaningless (but available) value. The pool becomes Cross; counted q_cross_glitch.
// Runs for every route while results tracking exists (critique problem 4): Mirror passes full = A | (B half ? B : 0).
inline void query_apply(const AfrCbRec* r, uint8_t full, uint8_t none, uint64_t seq, uint8_t slot, QueryApplyOut* o) {
    if (!r) return;
    for (const AfrQueryUse& u : r->q) {
        QueryPoolCore* p = u.pool;
        if (none) {
            if (p->st() != PoolState::Cross) ++o->desync;
            detail::cross(p, o);
        }
        if (!full) continue;
        const uint32_t end = std::min(u.first + u.count, p->count);
        switch (u.op) {
            case QueryOp::Begin: break;
            case QueryOp::Reset: case QueryOp::End: case QueryOp::Write: {
                // a reset on both devices leaves no owner (A answers, critique 1c); an End on both is kOwnBoth (also A)
                const uint64_t v = u.op == QueryOp::Reset && (full & 3u) == (kDevA | kDevB) ? 0 : qown_after(full, slot, seq);
                for (uint32_t i = u.first; i < end; ++i) p->set_own(i, v);
                if (u.op != QueryOp::Reset && (full & 3u) == kOwnB) o->ends_b += end > u.first ? end - u.first : 0;
                break;
            }
            case QueryOp::Copy: {
                bool hazard = false;
                for (uint32_t i = u.first; i < end && !hazard; ++i) {
                    const uint8_t ow = qown_owner(p->own(i));
                    if (ow != kOwnA && ow != kOwnB) continue;
                    if ((full & kDevA && ow == kOwnB) || (full & kDevB && ow == kOwnA)) hazard = true;
                }
                if (hazard) {
                    ++o->glitch;
                    detail::cross(p, o);
                }
                break;
            }
        }
    }
}

// ---- vkGetQueryPoolResults: which device answers which queries --------------------------------------------------------
enum class RunDev : uint8_t { A, B, Lost };
struct QueryRun {
    uint32_t first, count;
    RunDev dev;
};
inline RunDev run_dev(uint8_t owner, bool b_usable) { return owner == kOwnB ? (b_usable ? RunDev::B : RunDev::Lost) : RunDev::A; }
// owners[i] for query first + i: maximal runs of equal RunDev. Returns the number of runs, or cap + 1 if they do not fit.
inline size_t split_query_runs(const uint8_t* owners, uint32_t n, uint32_t first, bool b_usable, QueryRun* out, size_t cap) {
    size_t k = 0;
    for (uint32_t i = 0; i < n;) {
        const RunDev d = run_dev(owners[i], b_usable);
        uint32_t j = i + 1;
        while (j < n && run_dev(owners[j], b_usable) == d) ++j;
        if (k == cap) return cap + 1;
        out[k++] = {first + i, j - i, d};
        i = j;
    }
    return k;
}
// The same over a pool's live owner table (one acquire load per query; a concurrent submit may move a query between
// devices: the answer is then that of one of the two states, as a native read racing a submit would be).
inline size_t split_query_runs(const QueryPoolCore& p, uint32_t first, uint32_t n, bool b_usable, QueryRun* out, size_t cap) {
    size_t k = 0;
    for (uint32_t i = 0; i < n;) {
        const RunDev d = run_dev(first + i < p.count ? qown_owner(p.own(first + i)) : kOwnNone, b_usable);
        uint32_t j = i + 1;
        while (j < n && run_dev(first + j < p.count ? qown_owner(p.own(first + j)) : kOwnNone, b_usable) == d) ++j;
        if (k == cap) return cap + 1;
        out[k++] = {first + i, j - i, d};
        i = j;
    }
    return k;
}
// Results of several runs: the first error wins, then VK_NOT_READY, then VK_SUCCESS.
inline VkResult combine_query_result(VkResult acc, VkResult r) {
    if (acc < 0) return acc;
    if (r < 0) return r;
    if (acc == VK_NOT_READY || r == VK_NOT_READY) return VK_NOT_READY;
    return VK_SUCCESS;
}
// Bytes one run of `n` queries occupies in the application's buffer: the last query only needs its own words.
inline uint64_t query_run_bytes(uint32_t n, uint64_t stride, uint32_t values, VkQueryResultFlags f) {
    if (n == 0) return 0;
    const uint64_t word = (f & VK_QUERY_RESULT_64_BIT) ? 8 : 4;
    const uint64_t extra = (f & (VK_QUERY_RESULT_WITH_AVAILABILITY_BIT | VK_QUERY_RESULT_WITH_STATUS_BIT_KHR)) ? 1 : 0;
    return uint64_t{n - 1} * stride + (values + extra) * word;
}
// The flags of the one B call after the layer proved B finished (critique problem 1): WAIT and PARTIAL stripped, so the
// call can never block inside B's driver.
inline VkQueryResultFlags b_read_flags(VkQueryResultFlags f) { return f & ~static_cast<VkQueryResultFlags>(VK_QUERY_RESULT_WAIT_BIT | VK_QUERY_RESULT_PARTIAL_BIT); }

// Answer for queries whose B-only execution can never arrive (B degraded or lost, C3): zeros; with WAIT the availability /
// status word is 1 and the result VK_SUCCESS; without WAIT the availability word is 0 (when asked) and the result
// VK_NOT_READY. values == 0 cannot be filled: VK_ERROR_DEVICE_LOST under WAIT, else VK_NOT_READY, nothing written.
inline VkResult lost_fill(void* data, size_t data_size, uint64_t stride, uint32_t n, uint32_t values, VkQueryResultFlags f) {
    const bool wait = (f & VK_QUERY_RESULT_WAIT_BIT) != 0;
    if (values == 0) return wait ? VK_ERROR_DEVICE_LOST : VK_NOT_READY;
    const bool w64 = (f & VK_QUERY_RESULT_64_BIT) != 0;
    const size_t word = w64 ? 8 : 4;
    const bool avail = (f & (VK_QUERY_RESULT_WITH_AVAILABILITY_BIT | VK_QUERY_RESULT_WITH_STATUS_BIT_KHR)) != 0;
    const size_t per = (values + (avail ? 1 : 0)) * word;
    auto* base = static_cast<unsigned char*>(data);
    for (uint32_t i = 0; i < n; ++i) {
        const uint64_t off = uint64_t{i} * stride;
        if (off + per > data_size) break;
        std::memset(base + off, 0, per);
        if (avail && wait) {
            unsigned char* a = base + off + values * word;
            if (w64) {
                const uint64_t one = 1;
                std::memcpy(a, &one, 8);
            } else {
                const uint32_t one = 1;
                std::memcpy(a, &one, 4);
            }
        }
    }
    return wait ? VK_SUCCESS : VK_NOT_READY;
}

// ---- statistics: the AFR_RESULTS line ---------------------------------------------------------------------------------
// Counters in line order. Fields are only ever appended (the parse contract of docs/AFR.md and tools/log2summary.py).
#define WDB_AFR_RES_FIELDS(X)                                                                                                \
    X(pairs) X(pair_fail) X(res_cbs_b) X(rb_recs) X(rb_ranges) X(rb_bytes) X(rb_delivered) X(rb_delivered_bytes)              \
    X(rb_masked_bytes) X(rb_lost) X(rb_dropped_freed) X(rb_no_fence) X(rb_mark_overflow) X(rb_mask_overflow)                  \
    X(rb_undelivered) X(rb_flush_wait) X(rb_flush_status) X(rb_flush_sem) X(rb_flush_idle) X(rb_flush_present)                \
    X(rb_flush_event) X(rb_flush_poll) X(rb_copy_us_max) X(q_pools) X(q_ends_b) X(q_get) X(q_get_b) X(q_get_split)           \
    X(q_wait_b) X(q_poll_b) X(q_wait_b_us_max) X(q_lost) X(q_cross_pools) X(q_cross_glitch) X(both_timestamp) X(both_event)   \
    X(both_query_other) X(both_query_probation) X(both_query_cross) X(both_rb_unpaired) X(both_rb_shadow) X(both_rb_unsized)  \
    X(both_rb_storage) X(both_rec_full) X(both_ring_full) X(both_other) X(both_queue_overflow) X(rb_provisional)              \
    X(rb_recopy) X(rb_reserved_delivered) X(rb_fence_timeout) X(rb_gpu_read_sync) X(rb_flush_gpu_read) X(q_desync)  \
    X(both_rb_gpu_read) X(res_no_slot) X(rb_deps_all) X(res_oom) X(both_buf_storage) X(both_buf_unreflected)             \
    X(both_buf_bda) X(both_buf_xfer)

enum class RS : uint16_t {
#define WDB_X(n) n,
    WDB_AFR_RES_FIELDS(WDB_X)
#undef WDB_X
        kCount
};
inline constexpr size_t kResStatCount = static_cast<size_t>(RS::kCount);
inline const char* rs_name(RS s) {
    static const char* const k[] = {
#define WDB_X(n) #n,
        WDB_AFR_RES_FIELDS(WDB_X)
#undef WDB_X
    };
    return static_cast<size_t>(s) < kResStatCount ? k[static_cast<size_t>(s)] : "?";
}
// Gauges and maxima (every other field is a monotonic count).
inline bool rs_is_gauge(RS s) { return s == RS::rb_undelivered; }
inline bool rs_is_max(RS s) { return s == RS::rb_copy_us_max || s == RS::q_wait_b_us_max; }

// The both_<reason> counter of a forcing reason bit; RS::kCount for the informational bits.
inline RS rs_both(uint32_t bit) {
    switch (bit) {
        case kWhyTimestamp: return RS::both_timestamp;
        case kWhyEvent: return RS::both_event;
        case kWhyQueryOther: return RS::both_query_other;
        case kWhyQueryProbation: return RS::both_query_probation;
        case kWhyQueryCross: return RS::both_query_cross;
        case kWhyRbUnpaired: return RS::both_rb_unpaired;
        case kWhyRbShadow: return RS::both_rb_shadow;
        case kWhyRbUnsized: return RS::both_rb_unsized;
        case kWhyRbStorage: return RS::both_rb_storage;
        case kWhyRecFull: return RS::both_rec_full;
        case kWhyRingFull: return RS::both_ring_full;
        case kWhyOther: return RS::both_other;
        case kWhyQueueOverflow: return RS::both_queue_overflow;
        case kWhyRbGpuRead: return RS::both_rb_gpu_read;
        case kWhyBufStorage: return RS::both_buf_storage;
        case kWhyBufUnreflected: return RS::both_buf_unreflected;
        case kWhyBufBda: return RS::both_buf_bda;
        case kWhyBufXfer: return RS::both_buf_xfer;
        default: return RS::kCount;
    }
}
// A render command buffer submitted under an owner route that ran on both devices: once per forcing reason it carries
// (so the both_* fields can sum to more than AFR_STATS cbs_both). `v` is the snapshot / counter array.
template <typename T>
inline void count_both_reasons(uint32_t why, T* v) {
    why &= kWhyForcingMask;
    for (uint32_t b = 0; b < kWhyBits; ++b) {
        const uint32_t bit = 1u << b;
        if (!(why & bit)) continue;
        const RS s = rs_both(bit);
        if (s != RS::kCount) v[static_cast<size_t>(s)] += 1;
    }
}

// The AFR_RESULTS line (without the logger's prefix): "AFR_RESULTS why=<w> results=<on|off> name=value ...". Returns the
// length written (truncated to cap - 1, always terminated when cap > 0).
inline size_t format_results_line(char* buf, size_t cap, const char* why, bool on, const uint64_t* v) {
    if (cap == 0) return 0;
    size_t n = 0;
    auto put = [&](int w) {
        if (w < 0) return;
        n = std::min(cap - 1, n + static_cast<size_t>(w));
    };
    put(std::snprintf(buf, cap, "AFR_RESULTS why=%s results=%s", why, on ? "on" : "off"));
    for (size_t i = 0; i < kResStatCount && n + 1 < cap; ++i)
        put(std::snprintf(buf + n, cap - n, " %s=%llu", rs_name(static_cast<RS>(i)), static_cast<unsigned long long>(v[i])));
    buf[n] = 0;
    return n;
}

// Why results tracking is on or off for a device (AFR_RESULTS_INIT reason=), decided once at device creation.
enum class ResOff : uint8_t { On, KnobOff, ExecBoth, AfrOff, NoAfr, XferOff };
inline const char* to_string(ResOff r) {
    static const char* const k[] = {"on", "knob_off", "exec_both", "afr_off", "no_afr", "xfer_off"};
    return static_cast<size_t>(r) < sizeof(k) / sizeof(k[0]) ? k[static_cast<size_t>(r)] : "?";
}
// has_afr: the device has AFR state; afr_on: AFR is on at device_created; exec_owner: WDB_AFR_EXEC=owner; knob_auto:
// WDB_AFR_RESULTS=auto; xfer_on: WDB_AFR_XFER=on. Results need the xfer variant: without it the device that skips a
// frame runs none of its query commands and its queries never become available (DECISIONS.md ruling).
inline ResOff results_decision(bool has_afr, bool afr_on, bool exec_owner, bool knob_auto, bool xfer_on) {
    if (!has_afr) return ResOff::NoAfr;
    if (!knob_auto) return ResOff::KnobOff;
    if (!exec_owner) return ResOff::ExecBoth;
    if (!afr_on) return ResOff::AfrOff;
    if (!xfer_on) return ResOff::XferOff;
    return ResOff::On;
}
inline size_t format_results_init(char* buf, size_t cap, uint32_t dev, ResOff r, bool ts_raw, bool late, uint32_t ring_recs,
                                  uint32_t ring_ranges, uint32_t marks) {
    if (cap == 0) return 0;
    const int w = std::snprintf(buf, cap, "AFR_RESULTS_INIT dev=D%u results=%s reason=%s ts=%s late=%d ring_recs=%u ring_ranges=%u marks=%u", dev,
                                r == ResOff::On ? "on" : "off", to_string(r), ts_raw ? "raw" : "both", late ? 1 : 0, ring_recs, ring_ranges, marks);
    return w < 0 ? 0 : std::min(cap - 1, static_cast<size_t>(w));
}

}  // namespace wdb::mirror::afr
