// Ruling 58, packed transfers (WDB_AFR_XFER_PACK; docs/AFR.md section 21): the pure half. The knob, which formats pack and
// how, the packed slot's layout, the reference encoder and decoder in plain C++ (the same layout the compute shaders in
// shaders/xfer_pack.comp and shaders/xfer_unpack.comp write and read, bit for bit), the auto mode's back-off and the reasons a
// transfer goes raw. No Vulkan calls and no layer state: unit-tested on its own (tests/unit/test_xfer_pack_logic.cpp).
//
// The coder works on the raw texel stream of a transfer (the bytes the raw transport would carry, plan_layout's layout, read
// as whole texels). Texels are grouped in blocks of 64 consecutive texels. Per block and per sent channel (the bit pattern of
// an 8-bit or 16-bit element, never its numeric meaning: NaN, infinity, denormals and unused bits are carried as they are) the
// coder stores a base (the minimum) and a bit width w (enough bits for maximum - minimum, 0 when the channel is constant), and
// then the 64 values minus the base, w bits each. A block whose channels need every bit (noise) has w = 8 (or 16): it costs
// exactly the raw bytes of its sent channels, plus its header. The "drop" step sends every channel at full width (no header,
// no search): it only leaves out the channels that carry no information (the alpha of an opaque presented image).
//
// Packed slot (little-endian 32-bit words; offsets in bytes):
//   [0, 64)            stream header: w0 magic 'WDBP', w1 mode (fixed | nch << 8 | esize << 16), w2 the block bytes written by
//                      the encoder (its counter), w3 raw_all (0; the host sets it to 1 after decoding the slot in place)
//   [64, data_off)     block headers (coded mode only), hdr_words per block: 8-bit: w0 the four bases (byte c = channel c),
//                      w1 the widths (4 bits per channel); 16-bit: w0 base0 | base1 << 16, w1 base2 | base3 << 16, w2 the
//                      widths (5 bits per channel), w3 0
//   [data_off, ...)    one region per block, block_bytes (64 texels of the raw format) apart, so a block's packed bits always
//                      fit (the slot stays sized for the raw worst case). Coded block: the sent channels' planes in channel
//                      order, plane c = 2 * w_c words (64 values of w_c bits; value i at bit i * w_c of the plane, low bits
//                      first, a value may straddle two words). Only the plane words are written and read: the space a block
//                      does not use never crosses the bus.
// raw_all = 1: every block region holds its texels as the raw format (all channels, alpha filled), so the consumer copies.
#pragma once

#include <vulkan/vulkan.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>

namespace wdb::mirror::xfer::pack {

// ---- the knob ---------------------------------------------------------------------------------------------------------
// off: nothing changes (the default). raw: the transport's timestamps and statistics only, every transfer raw (the baseline
// for a measurement). drop: step 1 (unused channels left out, no coder). auto: step 1 + the block coder, with the back-off.
enum class Knob : uint8_t { Off, Raw, Drop, Auto };
inline const char* to_string(Knob k) {
    switch (k) {
        case Knob::Off: return "off";
        case Knob::Raw: return "raw";
        case Knob::Drop: return "drop";
        case Knob::Auto: return "auto";
    }
    return "?";
}
inline std::optional<Knob> parse_knob(std::string_view s) {
    size_t b = 0, e = s.size();
    while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    std::string t(s.substr(b, e - b));
    for (char& c : t) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (t == "off" || t == "0") return Knob::Off;
    if (t == "raw") return Knob::Raw;
    if (t == "drop") return Knob::Drop;
    if (t == "auto" || t == "on" || t == "1") return Knob::Auto;
    return std::nullopt;
}

// ---- why a transfer went raw (one counted reason each) -----------------------------------------------------------------
enum class Why : uint8_t {
    None,       // packed
    KnobRaw,    // WDB_AFR_XFER_PACK=raw
    Rung,       // memcpy rung (no shared memory: the CPU copies the whole slot anyway)
    Format,     // not an 8-bit or 16-bit four-channel colour format, or nothing to drop under drop
    Pipeline,   // the device's compute pipelines could not be made
    Memory,     // a scratch buffer, descriptor set or query pool could not be made
    Storage,    // the slot's buffer cannot be a storage buffer (usage refused)
    TestMark,   // WDB_TEST_AFR_MARK writes into the bytes
    Selftest,   // the device's pack self-test failed: packing is off on the device
    Backoff,    // auto: the image did not shrink by 15 per cent several transfers in a row
    Queue,      // the recording queue family cannot run compute (or the consumer's: decoded on the host instead)
    Range,      // the slot or the scratch buffer is larger than the device's maxStorageBufferRange
    Budget,     // chaos exec: B's memory is budgeted (WDB_TEST_CHAOS_B_MAX_MB); B's scratch could push B over it and degrade it
    Count
};
constexpr uint32_t kWhy = static_cast<uint32_t>(Why::Count);
inline const char* to_string(Why w) {
    switch (w) {
        case Why::None: return "-";
        case Why::KnobRaw: return "knob_raw";
        case Why::Rung: return "rung";
        case Why::Format: return "format";
        case Why::Pipeline: return "pipeline";
        case Why::Memory: return "memory";
        case Why::Storage: return "storage";
        case Why::TestMark: return "test_mark";
        case Why::Selftest: return "selftest";
        case Why::Backoff: return "backoff";
        case Why::Queue: return "queue";
        case Why::Range: return "range";
        case Why::Budget: return "budget";
        case Why::Count: break;
    }
    return "?";
}

// ---- formats -----------------------------------------------------------------------------------------------------------
struct Fmt {
    uint32_t texel = 0;  // bytes per texel: 4 (8-bit x 4) or 8 (16-bit x 4); 0 = does not pack
    uint32_t esize = 0;  // bits per element: 8 or 16
    uint32_t nch = 4;    // channels sent: 4, or 3 (the alpha of an opaque presented image left out)
    uint32_t fill = 0;   // what the consumer writes into a channel not sent (1.0 in the format)
};
inline bool is_rgba8(VkFormat f) {
    switch (f) {
        case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SNORM: case VK_FORMAT_R8G8B8A8_USCALED: case VK_FORMAT_R8G8B8A8_SSCALED:
        case VK_FORMAT_R8G8B8A8_UINT: case VK_FORMAT_R8G8B8A8_SINT: case VK_FORMAT_R8G8B8A8_SRGB:
        case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_B8G8R8A8_SNORM: case VK_FORMAT_B8G8R8A8_USCALED: case VK_FORMAT_B8G8R8A8_SSCALED:
        case VK_FORMAT_B8G8R8A8_UINT: case VK_FORMAT_B8G8R8A8_SINT: case VK_FORMAT_B8G8R8A8_SRGB:
        case VK_FORMAT_A8B8G8R8_UNORM_PACK32: case VK_FORMAT_A8B8G8R8_SNORM_PACK32: case VK_FORMAT_A8B8G8R8_USCALED_PACK32:
        case VK_FORMAT_A8B8G8R8_SSCALED_PACK32: case VK_FORMAT_A8B8G8R8_UINT_PACK32: case VK_FORMAT_A8B8G8R8_SINT_PACK32:
        case VK_FORMAT_A8B8G8R8_SRGB_PACK32:
            return true;
        default: return false;
    }
}
inline bool is_rgba16(VkFormat f) {
    switch (f) {
        case VK_FORMAT_R16G16B16A16_UNORM: case VK_FORMAT_R16G16B16A16_SNORM: case VK_FORMAT_R16G16B16A16_USCALED:
        case VK_FORMAT_R16G16B16A16_SSCALED: case VK_FORMAT_R16G16B16A16_UINT: case VK_FORMAT_R16G16B16A16_SINT:
        case VK_FORMAT_R16G16B16A16_SFLOAT:
            return true;
        default: return false;
    }
}
// The alpha a presentation engine assumes for an opaque image, as the format stores 1.0; false: alpha is not dropped for this
// format (integer and signed formats are never presented in practice; they keep their alpha).
inline bool opaque_fill(VkFormat f, uint32_t* fill) {
    switch (f) {
        case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SRGB: case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_B8G8R8A8_SRGB:
        case VK_FORMAT_A8B8G8R8_UNORM_PACK32: case VK_FORMAT_A8B8G8R8_SRGB_PACK32:
            *fill = 0xFFu;
            return true;
        case VK_FORMAT_R16G16B16A16_UNORM: *fill = 0xFFFFu; return true;
        case VK_FORMAT_R16G16B16A16_SFLOAT: *fill = 0x3C00u; return true;  // half 1.0
        default: return false;
    }
}
// `opaque`: a presented image whose alpha the presentation engine ignores (the swapchain's compositeAlpha is OPAQUE). Only then
// is alpha left out; every other image sends every channel. The format and the swapchain decide, never the pixels.
inline Fmt classify(VkFormat f, bool opaque) {
    Fmt m;
    if (is_rgba8(f)) m.texel = 4, m.esize = 8;
    else if (is_rgba16(f)) m.texel = 8, m.esize = 16;
    else return Fmt{};
    uint32_t fill = 0;
    if (opaque && opaque_fill(f, &fill)) m.nch = 3, m.fill = fill;
    return m;
}

// ---- the packed slot's layout --------------------------------------------------------------------------------------------
constexpr uint32_t kBlock = 64;           // texels per block (one workgroup)
constexpr uint32_t kStreamHeader = 64;    // bytes
constexpr uint32_t kMagic = 0x50424457u;  // "WDBP"
constexpr uint64_t kDataAlign = 256;

struct Plan {
    Fmt fmt;
    bool fixed = false;        // drop: every sent channel at full width, no block headers
    uint64_t raw_bytes = 0;    // the raw layout's bytes (a whole number of texels)
    uint64_t ntex = 0;
    uint64_t nblocks = 0;
    uint32_t hdr_words = 0;    // per block (0 when fixed)
    uint64_t data_off = 0;     // bytes
    uint64_t block_bytes = 0;  // kBlock * texel
    uint64_t slot_bytes = 0;   // what the slot buffer must hold
    bool ok() const { return fmt.texel != 0; }
};
// nullopt when the raw stream is not a whole number of texels (never for plan_layout's colour layouts).
inline std::optional<Plan> plan(const Fmt& f, uint64_t raw_bytes, bool fixed) {
    if (!f.texel || !raw_bytes || raw_bytes % f.texel) return std::nullopt;
    Plan p;
    p.fmt = f;
    p.fixed = fixed;
    p.raw_bytes = raw_bytes;
    p.ntex = raw_bytes / f.texel;
    p.nblocks = (p.ntex + kBlock - 1) / kBlock;
    p.hdr_words = fixed ? 0u : (f.esize == 8 ? 2u : 4u);
    const uint64_t hdr_end = kStreamHeader + p.nblocks * p.hdr_words * 4ull;
    p.data_off = (hdr_end + kDataAlign - 1) / kDataAlign * kDataAlign;
    p.block_bytes = uint64_t{kBlock} * f.texel;
    p.slot_bytes = p.data_off + p.nblocks * p.block_bytes;
    return p;
}
inline uint32_t mode_word(const Plan& p) { return (p.fixed ? 1u : 2u) | (p.fmt.nch << 8) | (p.fmt.esize << 16); }
// The bytes that crossed: the stream header, the block headers and what the encoder wrote (its counter).
inline uint64_t sent_bytes(const Plan& p, uint64_t counter) { return kStreamHeader + p.nblocks * p.hdr_words * 4ull + counter; }
// The raw transfer's bytes for the same image (what WDB_AFR_XFER_PACK=off sends).
inline uint64_t raw_sent(const Plan& p) { return p.raw_bytes; }

inline uint32_t width_of(uint32_t range) {
    uint32_t w = 0;
    while (range) ++w, range >>= 1;
    return w;
}
inline uint32_t rd32(const uint8_t* p) { return uint32_t{p[0]} | uint32_t{p[1]} << 8 | uint32_t{p[2]} << 16 | uint32_t{p[3]} << 24; }
inline void wr32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v), p[1] = static_cast<uint8_t>(v >> 8), p[2] = static_cast<uint8_t>(v >> 16), p[3] = static_cast<uint8_t>(v >> 24);
}
inline uint32_t elem(const uint8_t* raw, const Fmt& f, uint64_t t, uint32_t c) {
    if (f.esize == 8) return raw[t * 4 + c];
    const uint8_t* q = raw + t * 8 + c * 2;
    return uint32_t{q[0]} | uint32_t{q[1]} << 8;
}
inline void set_elem(uint8_t* raw, const Fmt& f, uint64_t t, uint32_t c, uint32_t v) {
    if (f.esize == 8) {
        raw[t * 4 + c] = static_cast<uint8_t>(v);
        return;
    }
    uint8_t* q = raw + t * 8 + c * 2;
    q[0] = static_cast<uint8_t>(v), q[1] = static_cast<uint8_t>(v >> 8);
}

// One block's header (bases and widths per channel; unsent channels 0).
struct BlockHdr {
    uint32_t base[4] = {};
    uint32_t width[4] = {};
};
inline void write_hdr(uint8_t* h, const Fmt& f, const BlockHdr& b) {
    if (f.esize == 8) {
        wr32(h, b.base[0] | b.base[1] << 8 | b.base[2] << 16 | b.base[3] << 24);
        wr32(h + 4, b.width[0] | b.width[1] << 4 | b.width[2] << 8 | b.width[3] << 12);
    } else {
        wr32(h, b.base[0] | b.base[1] << 16);
        wr32(h + 4, b.base[2] | b.base[3] << 16);
        wr32(h + 8, b.width[0] | b.width[1] << 5 | b.width[2] << 10 | b.width[3] << 15);
        wr32(h + 12, 0);
    }
}
inline BlockHdr read_hdr(const uint8_t* h, const Fmt& f) {
    BlockHdr b;
    if (f.esize == 8) {
        const uint32_t w0 = rd32(h), w1 = rd32(h + 4);
        for (uint32_t c = 0; c < 4; ++c) b.base[c] = w0 >> (8 * c) & 0xFFu, b.width[c] = w1 >> (4 * c) & 0xFu;
    } else {
        const uint32_t w0 = rd32(h), w1 = rd32(h + 4), w2 = rd32(h + 8);
        b.base[0] = w0 & 0xFFFFu, b.base[1] = w0 >> 16, b.base[2] = w1 & 0xFFFFu, b.base[3] = w1 >> 16;
        for (uint32_t c = 0; c < 4; ++c) b.width[c] = w2 >> (5 * c) & 0x1Fu;
    }
    return b;
}

// The block header the encoder chooses for texels [t0, t0 + n).
inline BlockHdr choose(const uint8_t* raw, const Plan& p, uint64_t t0, uint32_t n) {
    BlockHdr b;
    for (uint32_t c = 0; c < p.fmt.nch; ++c) {
        if (p.fixed) {
            b.base[c] = 0, b.width[c] = p.fmt.esize;
            continue;
        }
        uint32_t lo = UINT32_MAX, hi = 0;
        for (uint32_t i = 0; i < n; ++i) {
            const uint32_t v = elem(raw, p.fmt, t0 + i, c);
            lo = std::min(lo, v), hi = std::max(hi, v);
        }
        b.base[c] = lo, b.width[c] = width_of(hi - lo);
    }
    return b;
}
inline uint32_t block_words(const Plan& p, const BlockHdr& b) {
    uint32_t w = 0;
    for (uint32_t c = 0; c < p.fmt.nch; ++c) w += 2 * b.width[c];
    return w;
}

// The reference encoder: writes the stream header, the block headers and every block's plane words into `slot`
// (p.slot_bytes). Bytes of a block region past its plane words are not written (as on the GPU). Returns the counter (w2).
inline uint64_t encode(const uint8_t* raw, const Plan& p, uint8_t* slot) {
    uint64_t counter = 0;
    uint32_t words[4 * 2 * 16];
    for (uint64_t blk = 0; blk < p.nblocks; ++blk) {
        const uint64_t t0 = blk * kBlock;
        const uint32_t n = static_cast<uint32_t>(std::min<uint64_t>(kBlock, p.ntex - t0));
        const BlockHdr b = choose(raw, p, t0, n);
        if (!p.fixed) write_hdr(slot + kStreamHeader + blk * p.hdr_words * 4, p.fmt, b);
        const uint32_t nw = block_words(p, b);
        std::memset(words, 0, nw * 4);
        uint32_t off = 0;
        for (uint32_t c = 0; c < p.fmt.nch; ++c) {
            const uint32_t w = b.width[c];
            if (w)
                for (uint32_t i = 0; i < n; ++i) {
                    const uint64_t v = elem(raw, p.fmt, t0 + i, c) - b.base[c];
                    const uint32_t bit = i * w;
                    words[off + (bit >> 5)] |= static_cast<uint32_t>(v << (bit & 31));
                    if ((bit & 31) + w > 32) words[off + (bit >> 5) + 1] |= static_cast<uint32_t>(v >> (32 - (bit & 31)));
                }
            off += 2 * w;
        }
        uint8_t* d = slot + p.data_off + blk * p.block_bytes;
        for (uint32_t j = 0; j < nw; ++j) wr32(d + 4 * j, words[j]);
        counter += uint64_t{nw} * 4;
    }
    wr32(slot, kMagic);
    wr32(slot + 4, mode_word(p));
    wr32(slot + 8, static_cast<uint32_t>(counter));
    wr32(slot + 12, 0);
    return counter;
}

// Decodes block `blk` of `slot` into `dst` (its texels 0..n-1 in the raw format, unsent channels filled). Returns n.
inline uint32_t decode_block(const uint8_t* slot, const Plan& p, uint64_t blk, uint8_t* dst) {
    const uint64_t t0 = blk * kBlock;
    const uint32_t n = static_cast<uint32_t>(std::min<uint64_t>(kBlock, p.ntex - t0));
    const uint8_t* d = slot + p.data_off + blk * p.block_bytes;
    if (rd32(slot + 12) == 1u) {  // raw_all
        std::memmove(dst, d, size_t{n} * p.fmt.texel);
        return n;
    }
    BlockHdr b;
    if (p.fixed) {
        for (uint32_t c = 0; c < p.fmt.nch; ++c) b.width[c] = p.fmt.esize;
    } else {
        b = read_hdr(slot + kStreamHeader + blk * p.hdr_words * 4, p.fmt);
    }
    const uint32_t emask = p.fmt.esize == 8 ? 0xFFu : 0xFFFFu;
    uint32_t off = 0;
    for (uint32_t c = 0; c < 4; ++c) {
        if (c >= p.fmt.nch) {
            for (uint32_t i = 0; i < n; ++i) set_elem(dst, p.fmt, i, c, p.fmt.fill);
            continue;
        }
        const uint32_t w = b.width[c];
        const uint64_t mask = w ? (uint64_t{1} << w) - 1 : 0;
        for (uint32_t i = 0; i < n; ++i) {
            uint64_t v = 0;
            if (w) {
                const uint32_t bit = i * w;
                const uint64_t lo = rd32(d + 4ull * (off + (bit >> 5)));
                const uint64_t hi = (bit & 31) + w > 32 ? rd32(d + 4ull * (off + (bit >> 5) + 1)) : 0;
                v = ((lo | hi << 32) >> (bit & 31)) & mask;
            }
            set_elem(dst, p.fmt, i, c, static_cast<uint32_t>(v + b.base[c]) & emask);
        }
        off += 2 * w;
    }
    return n;
}
// The reference decoder: the whole raw stream (p.raw_bytes) from a packed slot.
inline void decode(const uint8_t* slot, const Plan& p, uint8_t* raw) {
    for (uint64_t blk = 0; blk < p.nblocks; ++blk) (void)decode_block(slot, p, blk, raw + blk * p.block_bytes);
}
// Decodes the slot in place (the host step's readers: the DEBUG pixel scan, the verify, the test mark, the audit read whole
// raw texels): every block region then holds its texels in the raw format and raw_all = 1, so the consumer's decoder copies.
// Each block is decoded into a 64-texel buffer first and then written over its own region (a block's packed words never
// leave its region, so the blocks are independent). Block regions are contiguous, so the raw stream is then at data_off.
inline uint8_t* decode_in_place(uint8_t* slot, const Plan& p) {
    if (rd32(slot + 12) == 1u) return slot + p.data_off;
    uint8_t tmp[kBlock * 8];
    for (uint64_t blk = 0; blk < p.nblocks; ++blk) {
        const uint32_t n = decode_block(slot, p, blk, tmp);
        std::memcpy(slot + p.data_off + blk * p.block_bytes, tmp, size_t{n} * p.fmt.texel);
    }
    wr32(slot + 12, 1u);
    return slot + p.data_off;
}

// ---- auto: back to raw for a while when the image does not shrink ----------------------------------------------------
constexpr uint32_t kGainPct = 15;   // packed must be at least 15 per cent smaller than raw ...
constexpr uint32_t kBadRun = 4;     // ... else, this many transfers in a row ...
constexpr uint32_t kHold = 120;     // ... send this many raw before trying again
struct Backoff {
    uint32_t bad_run = 0;
    uint32_t hold = 0;
};
// Before a transfer: pack this one? (Consumes one transfer of a hold.)
inline bool backoff_pack(Backoff* b) {
    if (b->hold) {
        --b->hold;
        return false;
    }
    return true;
}
// After a packed transfer: its sent and raw bytes.
inline void backoff_observe(Backoff* b, uint64_t sent, uint64_t raw) {
    if (sent * 100 > raw * (100 - kGainPct)) {
        if (++b->bad_run >= kBadRun) b->hold = kHold, b->bad_run = 0;
    } else {
        b->bad_run = 0;
    }
}

// ---- the GPU coder's push constants (shaders/xfer_pack.comp, xfer_unpack.comp) -----------------------------------------
struct Push {
    uint32_t ntex;
    uint32_t nblocks;
    uint32_t esize;      // 8 | 16
    uint32_t nch;        // 3 | 4
    uint32_t fixed;      // 1: drop (full widths, no headers)
    uint32_t fill;
    uint32_t data_word;  // data_off / 4
    uint32_t hdr_words;
    uint32_t counter_word;  // in the scratch buffer
    uint32_t gx;         // workgroups per row of the dispatch
    uint32_t mode;       // mode_word
    uint32_t pad;
};
static_assert(sizeof(Push) == 48, "push constant block");
constexpr uint32_t kGx = 256;
inline Push push_for(const Plan& p, uint32_t counter_word) {
    return Push{static_cast<uint32_t>(p.ntex), static_cast<uint32_t>(p.nblocks), p.fmt.esize, p.fmt.nch, p.fixed ? 1u : 0u, p.fmt.fill,
                static_cast<uint32_t>(p.data_off / 4), p.hdr_words, counter_word, kGx, mode_word(p), 0};
}
inline uint32_t groups_y(const Plan& p) { return static_cast<uint32_t>((p.nblocks + kGx - 1) / kGx); }

}  // namespace wdb::mirror::xfer::pack
