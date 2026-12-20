// WDB HUD-2: the sampler's published overlay batch (invariant H6). A double buffer with a sequence lock per buffer: one
// writer (the sampler thread), any number of readers (present threads), no lock and no waiting on either side. Every word
// goes through std::atomic_ref (relaxed) inside the sequence check, so the copy is formally race-free (TSan-clean) and a
// torn read is detected (the reader then uses nothing it copied). Pure; unit-tested (tests/unit/test_hud_draw.cpp).
#pragma once

#include <atomic>
#include <cstdint>
#include <cstring>

#include "layer/hud/layout.h"

namespace wdb::hud {

class BatchPub {
public:
    static constexpr size_t kWords = sizeof(layout::Batch) / 4;
    static constexpr size_t kHeaderWords = layout::kBatchHeaderBytes / 4;
    static_assert(sizeof(layout::Batch) % 4 == 0 && layout::kBatchHeaderBytes % 4 == 0, "batch is whole words");

    // The writer: publishes `b` as the next generation (1, 2, ...).
    void publish(const layout::Batch& b) noexcept {
        const uint64_t g = gen_.load(std::memory_order_relaxed) + 1;
        Buf& p = buf_[g & 1];
        const uint32_t s = p.seq.load(std::memory_order_relaxed);
        p.seq.store(s + 1, std::memory_order_relaxed);  // odd: being written
        std::atomic_thread_fence(std::memory_order_release);
        const size_t n = layout::batch_bytes(b) / 4;
        const auto* src = reinterpret_cast<const unsigned char*>(&b);
        for (size_t i = 0; i < n; ++i) {
            uint32_t w;
            std::memcpy(&w, src + 4 * i, 4);
            std::atomic_ref<uint32_t>(p.w[i]).store(w, std::memory_order_relaxed);
        }
        p.seq.store(s + 2, std::memory_order_release);
        gen_.store(g, std::memory_order_release);
    }

    // The last published generation (0 = none yet).
    uint64_t latest() const noexcept { return gen_.load(std::memory_order_acquire); }

    // Copies generation `g`'s header to *hdr and its glyphs (at most kMaxGlyphs words) to `glyphs`. False when the writer
    // was rewriting that buffer meanwhile: nothing copied may be used (the glyph words may be torn). On true the copy is
    // consistent: one published batch (`g`, or a later one of the same parity, which is as good).
    bool read(uint64_t g, layout::BatchHeader* hdr, uint32_t* glyphs) const noexcept {
        Buf& p = buf_[g & 1];
        const uint32_t s1 = p.seq.load(std::memory_order_acquire);
        if (s1 & 1u) return false;
        uint32_t h[kHeaderWords];
        for (size_t i = 0; i < kHeaderWords; ++i) h[i] = std::atomic_ref<uint32_t>(p.w[i]).load(std::memory_order_relaxed);
        std::memcpy(hdr, h, sizeof h);
        const uint32_t n = hdr->count < layout::kMaxGlyphs ? hdr->count : layout::kMaxGlyphs;
        for (uint32_t i = 0; i < n; ++i) glyphs[i] = std::atomic_ref<uint32_t>(p.w[kHeaderWords + i]).load(std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_acquire);
        if (p.seq.load(std::memory_order_relaxed) != s1) return false;
        hdr->count = n;
        return true;
    }

private:
    static_assert(sizeof(layout::BatchHeader) == layout::kBatchHeaderBytes, "header is the first words");
    struct Buf {
        std::atomic<uint32_t> seq{0};  // odd while the writer writes
        alignas(std::atomic_ref<uint32_t>::required_alignment) uint32_t w[kWords] = {};
    };
    std::atomic<uint64_t> gen_{0};
    mutable Buf buf_[2];
};

}  // namespace wdb::hud
