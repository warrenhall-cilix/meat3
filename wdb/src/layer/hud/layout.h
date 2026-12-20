// WDB HUD-2 (docs/HUD.md): the overlay's text layout, its placement on a swapchain image and the glyph batch the GPU
// draws. Pure (no Vulkan, no I/O, no logging); unit-tested (tests/unit/test_hud_draw.cpp).
//
// The sampler thread turns its last values into a View, lays it out (build) into a Grid of 8x10 cells and encodes it
// (encode) into a Batch, which it publishes for the present path. The present thread only copies the batch into the
// swapchain image's slice and places it (place): it never formats.
#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

#include "layer/hud/parse.h"

namespace wdb::hud::layout {

// Colour indices into the palette (color.h encode_palette).
enum Color : uint8_t { kBg = 0, kWhite, kGrey, kGreen, kYellow, kRed, kCyan, kColorCount };

// The glyph shown for a missing value ("-" in the log lines): an em dash, drawn from font slot 0x7F (DEL), which is
// blank in font8x8_basic.
constexpr uint8_t kDash = 0x7F;
constexpr uint32_t kCellW = 8, kCellH = 10;  // pixels at scale 1: the 8x8 glyph with a blank row above and below
constexpr double kNone = std::numeric_limits<double>::quiet_NaN();  // a value that is not known (shown as kDash)
// One cell of the AFR frame-owner strip: a solid 7x8 block (glyph columns 0-6, rows 0-7) from font slot 0x01 (blank in
// font8x8_basic; shaders/build_hud.sh), so neighbouring frames stay apart by one pixel column and two pixel rows.
constexpr uint8_t kStripGlyph = 0x01;

// ---- the frame-owner strip (AFR) ----------------------------------------------------------------------------------
// What hud::note_frame_owner records per presented frame (hud.h kFrameOwner* has the same values).
enum FrameOwner : uint8_t { kOwnerA = 0, kOwnerB = 1, kOwnerForcedA = 2, kOwnerNone = 0xFF };
// Strip colours: A cyan, B green, a frame the pattern gave to B that A had to take yellow; none: an empty cell.
uint8_t owner_color(uint8_t owner);
constexpr uint32_t kOwnerRing = 128;  // entries in the present path's owner ring
// A ring entry: the owner in bits 0-7, and bits 8-15 the lap of the frame counter that wrote it ((index / kOwnerRing) &
// 0xFF), so a reader can tell a slot the present path has claimed but not yet written (it still holds the lap before).
constexpr uint16_t owner_entry(uint64_t index, uint8_t owner) {
    return static_cast<uint16_t>((((index / kOwnerRing) & 0xFFu) << 8) | owner);
}
// The newest `n` frames of the ring (`total` = frames recorded so far, the counter after the last claim), oldest first,
// newest at out[n - 1]. A frame not recorded yet, older than the ring, or whose slot holds another lap: kOwnerNone.
void strip_from_ring(const uint16_t* ring, uint64_t total, uint32_t n, uint8_t* out);
constexpr uint32_t kStripMax = 64;  // frames a View carries (the widest panel shows 44)

// ---- what is shown ------------------------------------------------------------------------------------------------
struct GpuView {
    char label = 'A';
    double busy = kNone, gfx_act = kNone, umc_act = kNone;
    double sclk_mhz = kNone, mclk_mhz = kNone;
    double vram_used_mib = kNone, vram_total_mib = kNone;
    double t_edge_c = kNone, t_junc_c = kNone, t_mem_c = kNone;
    double power_w = kNone, fan_rpm = kNone;
    // NVIDIA (NVML): one temperature (the GPU sensor) and the fan's duty in percent instead of the amdgpu sensors and RPM.
    bool nvml = false;
    double t_gpu_c = kNone, fan_pct = kNone;
    bool proc_alias = false;  // mirror same-device B: the same DRM client as A ("=A")
    double proc_gfx_pct = kNone, proc_cmp_pct = kNone, proc_vram_mib = kNone;  // raw (clamped to 0-100 for display)
};
// AFR (WDB_MODE=afr): the AFR lines and the frame-owner strip. Rates are over the sampler's last second.
struct AfrView {
    bool shown = false;                // the instance runs WDB_MODE=afr
    bool known = false;                // the device has AFR state (false: "AFR -", HUD_LAYER afr=- afr_off_reason=-)
    bool on = false;                   // AFR is running on the device (only when known)
    const char* off_reason = "-";      // when off (afr_logic.h OffReason names; "-" = unknown)
    const char* pattern = "-";         // WDB_AFR_PATTERN as a/b letters
    const char* exec = "-";            // owner | both
    double fps_a = kNone, fps_b = kNone;                      // frames presented per second that each device rendered
    double handover_p50_ms = kNone, handover_p99_ms = kNone;  // B -> A handover per image (since start)
    double handover_fail = kNone;                             // failed handovers (since start)
    double skip_a_pct = kNone, skip_b_pct = kNone;  // of the command buffers submitted under an owner route, the share A / B left out
    uint8_t strip[kStripMax];          // owners of the last kStripMax frames, oldest first (kOwnerNone: no frame)
    AfrView() {
        for (uint8_t& o : strip) o = kOwnerNone;
    }
};
struct View {
    uint32_t dev_index = 0;
    bool mirror = false;
    AfrView afr;
    // Mirror only; static literals, "-" = unknown.
    const char* topo = "-";
    const char* b_exec = "-";
    const char* host_rung = "-";
    const char* dirty = "-";
    const char* b_state = "-";
    double degrade_events = kNone;
    double b_lag_p50_us = kNone, b_lag_p99_us = kNone;
    uint32_t budget_pct = 0;  // 0 = unknown
    int gpu_count = 1;        // 1 (recon) or 2 (mirror: A and B)
    GpuView gpu[2];
    double fps = kNone, frame_ms = kNone;  // over the last second of presents
};

// ---- the text grid --------------------------------------------------------------------------------------------------
struct Cell {
    char ch = ' ';
    uint8_t color = kWhite;
};
struct Grid {
    uint32_t cols = 0, rows = 0;
    std::vector<Cell> cells;  // rows x cols, row-major
};
// Full: about 44x15 (title and fps line, the per-GPU A / B columns, the layer block). Compact: three lines of a fixed
// width. Any other mode: an empty grid. With v.afr.shown, full gains four AFR lines and the frame-owner strip (one cell
// per frame across the panel's width, newest at the right) at the bottom; compact gains one AFR line and the strip.
Grid build(const View& v, Mode mode);
std::vector<std::string> lines(const Grid& g);  // the characters, one string per row (kDash for a missing value)

// ---- placement --------------------------------------------------------------------------------------------------------
int auto_scale(uint32_t image_height);  // clamp(round(h / 720), 1, 4)
struct Rect {
    int32_t x = 0, y = 0;
    uint32_t w = 0, h = 0;
    uint32_t scale = 1;
};
// The panel of cols x rows cells on a w x h image: a corner with a margin of one cell width, or WDB_HUD_POS x,y; kept
// inside the image (at the origin when it is larger). scale 0 = auto.
Rect place(uint32_t w, uint32_t h, uint32_t cols, uint32_t rows, const Pos& pos, int scale);

// ---- the glyph batch ------------------------------------------------------------------------------------------------
// One swapchain image's slice of the HUD buffer (16 KiB): the VkDrawIndirectCommand at 0, the panel header (origin x,
// origin y, scale, 0: one uvec4 read by every instance through a stride-0 binding) at 16, the glyphs from 32.
constexpr uint32_t kSliceBytes = 16384;
constexpr uint32_t kSliceHeaderOffset = 16;
constexpr uint32_t kSliceGlyphOffset = 32;
constexpr uint32_t kMaxGlyphs = (kSliceBytes - kSliceGlyphOffset) / 4;

// Glyph instance: bits 0-7 column, 8-13 row, 14-20 character (0-127), 21-24 colour index.
constexpr uint32_t pack_glyph(uint32_t col, uint32_t row, uint32_t ch, uint32_t color) {
    return (col & 0xFFu) | ((row & 0x3Fu) << 8) | ((ch & 0x7Fu) << 14) | ((color & 0xFu) << 21);
}

constexpr size_t kBatchHeaderBytes = 16;
struct Batch {
    uint32_t count = 0;        // glyphs
    uint16_t cols = 0, rows = 0;
    uint8_t anchor = 0;        // Anchor
    uint8_t scale = 0;         // 0 = auto
    uint16_t pad = 0;
    uint16_t x = 0, y = 0;     // Anchor::Xy
    uint32_t glyph[kMaxGlyphs];
};
static_assert(offsetof(Batch, glyph) == kBatchHeaderBytes, "batch header layout");
// The header alone (the present path copies it out of a published Batch without a 16 KiB local).
struct BatchHeader {
    uint32_t count;
    uint16_t cols, rows;
    uint8_t anchor, scale;
    uint16_t pad, x, y;
};
static_assert(sizeof(BatchHeader) == kBatchHeaderBytes && offsetof(BatchHeader, x) == offsetof(Batch, x) &&
                  offsetof(BatchHeader, scale) == offsetof(Batch, scale) && offsetof(BatchHeader, rows) == offsetof(Batch, rows),
              "BatchHeader mirrors Batch");
// Every cell becomes a glyph (spaces too, so the panel background is one rectangle), at most kMaxGlyphs.
void encode(const Grid& g, const Pos& pos, int scale, Batch* out);
inline size_t batch_bytes(const Batch& b) { return kBatchHeaderBytes + 4u * b.count; }

// ---- statistics from the present path's rings -----------------------------------------------------------------------
struct FrameStats {
    uint32_t frames = 0;
    double fps = kNone, frame_ms = kNone, frame_p99_ms = kNone;
};
// Present timestamps (CLOCK_MONOTONIC ns, any order; 0 = an unused ring entry) within (now - window_ns, now].
FrameStats frame_stats(const uint64_t* ts, size_t n, uint64_t now, uint64_t window_ns);
// Nearest-rank percentile, p in percent (0 when empty).
uint32_t percentile(std::vector<uint32_t> v, uint32_t p);

// ---- rates from the layer's cumulative counters (the AFR lines) -----------------------------------------------------
// The sampler adds one sample of the counters per cycle; delta() is the newest minus the newest sample that is at least
// `window_ns` older (or the oldest one kept), so a rate covers about the last second whatever the sampling period.
constexpr size_t kRateCounters = 6;  // AFR: frames_a, frames_b, a_cbs_exec, a_cbs_skipped, b_cbs_exec, b_cbs_skipped
struct CounterWindow {
    struct Sample {
        uint64_t t = 0;
        uint64_t v[kRateCounters] = {};
    };
    std::vector<Sample> s;  // oldest first
    void add(uint64_t t, const uint64_t (&v)[kRateCounters], uint64_t window_ns);
    // False with fewer than two samples, a clock that did not advance, or a counter that went backwards (then the window
    // restarts from the newest sample at the next add).
    bool delta(uint64_t* dt_ns, uint64_t (&dv)[kRateCounters]) const;
};
// Of `exec + skipped` command buffers, the share left out in percent (kNone when there were none).
double share_pct(uint64_t exec, uint64_t skipped);
// HUD_LAYER's afr / afr_off_reason values of a shown view: "on" / "none", "off" / the AFR_OFF reason, or "-" / "-" when
// the device has no AFR state.
const char* afr_state_field(const AfrView& a);
const char* afr_reason_field(const AfrView& a);

}  // namespace wdb::hud::layout
