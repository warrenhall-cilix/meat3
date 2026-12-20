// Bounded lock-free multi-producer / single-consumer byte ring for log records.
//
// Producers (any thread) reserve space with one CAS on the head, copy their record in and publish it
// with a release store of the record header; they never block, never take a lock and never allocate.
// When the ring is full push() returns false and the caller counts the drop. Exactly one consumer
// thread calls drain(). Records are variable length (header 8 bytes, payload padded to 8) and never
// straddle the end of the buffer: a pad record fills the tail of the lap instead.
//
// A producer that is descheduled between reserving and publishing delays the consumer (it stops at the
// unpublished header) but never anyone else; the ring then fills and later pushes are dropped.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace wdb::log {

class MpscRing {
public:
    static constexpr size_t kHeader = 8;
    static constexpr size_t kMaxTag = 0xff;

    // `capacity` is rounded up to a power of two, at least 1 KiB. Memory is zero-filled and never
    // returned (the ring is meant to be leaked, like the rest of the logger's state).
    static size_t round_capacity(size_t capacity) {
        size_t c = 1024;
        while (c < capacity) c <<= 1;
        return c;
    }

    explicit MpscRing(size_t capacity) {
        size_t c = round_capacity(capacity);
        cap_ = c;
        mask_ = c - 1;
        buf_ = static_cast<unsigned char*>(std::calloc(c, 1));
    }
    MpscRing(const MpscRing&) = delete;
    MpscRing& operator=(const MpscRing&) = delete;
    ~MpscRing() { std::free(buf_); }

    bool valid() const { return buf_ != nullptr; }
    size_t capacity() const { return cap_; }
    // Largest record payload push() accepts.
    size_t max_payload() const { return cap_ / 4 - kHeader; }

    // Lock-free. False if the ring is full, the payload is too large or the ring failed to allocate.
    bool push(const void* data, size_t len, uint32_t tag) {
        if (!buf_ || len > max_payload() || tag > kMaxTag) return false;
        const size_t need = align8(kHeader + len);
        uint64_t h = head_.load(std::memory_order_relaxed);
        size_t pad;
        for (;;) {
            const size_t off = static_cast<size_t>(h & mask_);
            pad = off + need > cap_ ? cap_ - off : 0;
            const uint64_t t = tail_.load(std::memory_order_acquire);
            if (h + pad + need - t > cap_) return false;  // full
            if (head_.compare_exchange_weak(h, h + pad + need, std::memory_order_relaxed)) break;
        }
        if (pad) {
            Header* ph = header_at(h);
            ph->len_tag = 0;
            ph->word.store(kPadFlag | static_cast<uint32_t>(pad), std::memory_order_release);
            h += pad;
        }
        Header* rh = header_at(h);
        std::memcpy(reinterpret_cast<unsigned char*>(rh) + kHeader, data, len);
        rh->len_tag = static_cast<uint32_t>(len) | (tag << 24);
        rh->word.store(static_cast<uint32_t>(need), std::memory_order_release);
        return true;
    }

    // Single consumer. Calls f(const char* data, size_t len, uint32_t tag) for every published record
    // in order and returns how many. Stops at the first unpublished record.
    template <class F>
    size_t drain(F&& f) {
        size_t n = 0;
        uint64_t t = tail_.load(std::memory_order_relaxed);
        for (;;) {
            Header* h = header_at(t);
            const uint32_t w = h->word.load(std::memory_order_acquire);
            if (w == 0) break;
            const size_t total = w & ~kPadFlag;
            if (!(w & kPadFlag)) {
                const uint32_t lt = h->len_tag;
                f(reinterpret_cast<const char*>(h) + kHeader, static_cast<size_t>(lt & 0xffffffu), lt >> 24);
                std::memset(h, 0, total);  // later records may start anywhere inside this one
                ++n;
            } else {
                h->word.store(0, std::memory_order_relaxed);
            }
            t += total;
            tail_.store(t, std::memory_order_release);
        }
        return n;
    }

    // Positions in bytes since creation (monotonic): reserved by producers / consumed.
    uint64_t reserved() const { return head_.load(std::memory_order_acquire); }
    uint64_t consumed() const { return tail_.load(std::memory_order_acquire); }

private:
    static constexpr uint32_t kPadFlag = 0x80000000u;
    struct Header {
        std::atomic<uint32_t> word;  // 0 = not published; else total bytes (| kPadFlag for padding)
        uint32_t len_tag;            // payload length (24 bits) | tag << 24
    };
    static size_t align8(size_t n) { return (n + 7) & ~static_cast<size_t>(7); }
    Header* header_at(uint64_t pos) { return reinterpret_cast<Header*>(buf_ + (pos & mask_)); }

    size_t cap_ = 0, mask_ = 0;
    unsigned char* buf_ = nullptr;
    alignas(64) std::atomic<uint64_t> head_{0};
    alignas(64) std::atomic<uint64_t> tail_{0};
};

}  // namespace wdb::log
