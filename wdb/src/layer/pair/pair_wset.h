// WDB_PAIR_DIAG_WSET=1 (SN2-FASTER-AFR.md option C2, item W; an alpha-quality UPPER BOUND, measurement only, default off): how many BYTES
// of GPU state the buffer-writing command buffers of one frame may write, so that "run once on one card and copy the bytes to the other"
// can be weighed against both cards recomputing it. Pure logic and tables (no Vulkan calls), so the unit tests drive it without a device.
//
// What is counted, per frame, for every command buffer the placement classes as a buffer writer (kPcBufw, or kPcImgW under IMG_BOTH):
//   buf   storage / texel buffers in the descriptor sets the recording bound (and in its push descriptors): the bound range, or the
//         whole buffer from the offset when the range is VK_WHOLE_SIZE
//   img   storage images in them: mip 0, every layer, image size x texel bytes
//   xfer  transfer destinations: copy / fill / update ranges of device-local buffers, mip-0 size of a destination image
// A resource is counted once per frame by (VkBuffer / VkImage, offset, length); a resource seen as buf and as xfer counts as buf.
// UPPER BOUND: every writable descriptor of every bound set counts (not only those the shaders store to), whole ranges count (not the
// bytes really written), dynamic offsets are ignored. NOT SEEN: buffer device address stores, descriptor buffers.
#pragma once

#include <vulkan/vulkan.h>

#include <algorithm>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>

namespace wdb::pair {

// the key of a Vulkan handle (a pointer or an integer)
template <class H>
inline uint64_t ws_key(H h) {
    return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(h));
}

inline constexpr uint8_t kWsBuf = 0, kWsImg = 1, kWsXfer = 2;  // the order is the priority when a resource is seen twice

struct WsRes {
    uint64_t key = 0, off = 0, len = 0;  // the handle, the range (an image: 0, its mip-0 bytes)
    uint8_t kind = kWsBuf;
};

// Texel bytes of a format (alpha: the storage-capable and common formats; anything else 4)
inline uint32_t ws_format_bytes(VkFormat f) {
    switch (f) {
        case VK_FORMAT_R8_UNORM: case VK_FORMAT_R8_SNORM: case VK_FORMAT_R8_UINT: case VK_FORMAT_R8_SINT: case VK_FORMAT_S8_UINT:
            return 1;
        case VK_FORMAT_R8G8_UNORM: case VK_FORMAT_R8G8_SNORM: case VK_FORMAT_R8G8_UINT: case VK_FORMAT_R8G8_SINT:
        case VK_FORMAT_R16_UNORM: case VK_FORMAT_R16_SNORM: case VK_FORMAT_R16_UINT: case VK_FORMAT_R16_SINT: case VK_FORMAT_R16_SFLOAT:
        case VK_FORMAT_D16_UNORM:
            return 2;
        case VK_FORMAT_R16G16B16A16_UNORM: case VK_FORMAT_R16G16B16A16_SNORM: case VK_FORMAT_R16G16B16A16_UINT: case VK_FORMAT_R16G16B16A16_SINT:
        case VK_FORMAT_R16G16B16A16_SFLOAT: case VK_FORMAT_R32G32_UINT: case VK_FORMAT_R32G32_SINT: case VK_FORMAT_R32G32_SFLOAT:
        case VK_FORMAT_D32_SFLOAT_S8_UINT:
            return 8;
        case VK_FORMAT_R32G32B32A32_UINT: case VK_FORMAT_R32G32B32A32_SINT: case VK_FORMAT_R32G32B32A32_SFLOAT:
            return 16;
        default:
            return 4;  // the 8-bit RGBA / BGRA, R16G16, R32, A2 packed, B10G11R11, D32, D24S8 ...
    }
}

// What one recording holds (PCb::ws; only allocated with the knob). `sets`: the descriptor sets bound (resolved at submit); `direct`:
// writable descriptors pushed and transfer destinations (resolved when recorded).
struct WsetCb {
    bool writer = false;  // a pipeline that may write was bound (kept for the report; the placement's class decides what counts)
    std::vector<uint64_t> sets;
    std::vector<WsRes> direct;
    static constexpr size_t kCapSets = 128, kCapDirect = 1024;
    void clear() {
        writer = false;
        sets.clear();
        direct.clear();
    }
    void add_set(uint64_t s) {
        if (!s || sets.size() >= kCapSets || std::find(sets.begin(), sets.end(), s) != sets.end()) return;
        sets.push_back(s);
    }
    void add_direct(const WsRes& r) {
        if (!r.key || !r.len || direct.size() >= kCapDirect) return;
        for (const WsRes& x : direct)
            if (x.key == r.key && x.off == r.off && x.len == r.len && x.kind == r.kind) return;
        direct.push_back(r);
    }
    void merge(const WsetCb& s) {  // a secondary's, at vkCmdExecuteCommands
        writer = writer || s.writer;
        for (uint64_t x : s.sets) add_set(x);
        for (const WsRes& r : s.direct) add_direct(r);
    }
};

// One frame's result
struct WsetTop {
    WsRes r;
    uint64_t sig = 0;  // the list signature (PCb::dsig, as PAIR_GPUTOP sig=) of the first command buffer that wrote it
};
struct WsetFrame {
    uint64_t frame = 0, bytes = 0, buf = 0, img = 0, xfer = 0, nres = 0;
    std::vector<WsetTop> top;  // the 10 largest
};

struct WsetDev {
    std::mutex mu;
    // ---- object tables (alpha: this diagnostic's own, so the layer's tables stay as they are) ----
    struct BView {
        uint64_t buf = 0, off = 0, range = 0;
    };
    std::unordered_map<uint64_t, uint64_t> bufs;    // VkBuffer -> size
    std::unordered_map<uint64_t, uint64_t> imgs;    // VkImage -> mip-0 bytes
    std::unordered_map<uint64_t, BView> bviews;     // VkBufferView -> its buffer and range
    std::unordered_map<uint64_t, uint64_t> iviews;  // VkImageView -> its image
    // set -> binding -> array element -> the writable resource there (key 0: none)
    std::unordered_map<uint64_t, std::unordered_map<uint32_t, std::vector<WsRes>>> dsets;

    // ---- the frame being filled and the last complete one ----
    struct Item {
        WsRes r;
        uint64_t sig = 0;
    };
    struct KeyHash {
        size_t operator()(const std::tuple<uint64_t, uint64_t, uint64_t>& k) const {
            return std::hash<uint64_t>()(std::get<0>(k)) * 1000003u ^ std::hash<uint64_t>()(std::get<1>(k)) * 31u ^ std::hash<uint64_t>()(std::get<2>(k));
        }
    };
    std::unordered_map<std::tuple<uint64_t, uint64_t, uint64_t>, Item, KeyHash> cur;
    uint64_t cur_frame = UINT64_MAX;
    WsetFrame last;
    bool have_last = false;
    uint64_t frames = 0, sum_bytes = 0, max_bytes = 0;  // complete frames since the last report

    // ---- objects ----
    void buffer_made(uint64_t b, uint64_t size) {
        std::lock_guard<std::mutex> lk(mu);
        bufs[b] = size;
    }
    void buffer_gone(uint64_t b) {
        std::lock_guard<std::mutex> lk(mu);
        bufs.erase(b);
    }
    void image_made(uint64_t i, const VkImageCreateInfo& ci) {
        const uint64_t px = static_cast<uint64_t>(ci.extent.width) * ci.extent.height * ci.extent.depth;
        const uint64_t bytes = px * std::max<uint32_t>(ci.arrayLayers, 1) * std::max<uint32_t>(ci.samples, 1) * ws_format_bytes(ci.format);
        std::lock_guard<std::mutex> lk(mu);
        imgs[i] = bytes;
    }
    void image_gone(uint64_t i) {
        std::lock_guard<std::mutex> lk(mu);
        imgs.erase(i);
    }
    void bview_made(uint64_t v, uint64_t buf, uint64_t off, uint64_t range) {
        std::lock_guard<std::mutex> lk(mu);
        bviews[v] = {buf, off, range};
    }
    void bview_gone(uint64_t v) {
        std::lock_guard<std::mutex> lk(mu);
        bviews.erase(v);
    }
    void iview_made(uint64_t v, uint64_t img) {
        std::lock_guard<std::mutex> lk(mu);
        iviews[v] = img;
    }
    void iview_gone(uint64_t v) {
        std::lock_guard<std::mutex> lk(mu);
        iviews.erase(v);
    }

    // ---- descriptors (callers hold no lock) ----
    static bool is_sbuf(VkDescriptorType t) { return t == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER || t == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC; }
    WsRes buf_res_locked(uint64_t buf, uint64_t off, uint64_t range) const {
        WsRes r;
        auto it = bufs.find(buf);
        if (!buf || it == bufs.end() || off >= it->second) return r;
        r.key = buf;
        r.off = off;
        r.len = range == VK_WHOLE_SIZE ? it->second - off : std::min<uint64_t>(range, it->second - off);
        r.kind = kWsBuf;
        return r;
    }
    WsRes res_locked(VkDescriptorType t, const VkDescriptorBufferInfo* bi, const VkBufferView* tv, const VkDescriptorImageInfo* ii) const {
        WsRes r;
        if (is_sbuf(t) && bi) return buf_res_locked(ws_key(bi->buffer), bi->offset, bi->range);
        if (t == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER && tv) {
            auto v = bviews.find(ws_key(*tv));
            if (v != bviews.end()) return buf_res_locked(v->second.buf, v->second.off, v->second.range);
        } else if (t == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE && ii) {
            auto v = iviews.find(ws_key(ii->imageView));
            if (v == iviews.end()) return r;
            auto im = imgs.find(v->second);
            if (im == imgs.end()) return r;
            r.key = v->second;
            r.len = im->second;
            r.kind = kWsImg;
        }
        return r;
    }
    // vkUpdateDescriptorSets (writes and copies): a binding rewritten with another type loses its writable resource
    void desc_update(uint32_t nw, const VkWriteDescriptorSet* w, uint32_t nc, const VkCopyDescriptorSet* c) {
        std::lock_guard<std::mutex> lk(mu);
        for (uint32_t i = 0; i < nw; ++i) {
            const VkWriteDescriptorSet& x = w[i];
            if (x.dstArrayElement + x.descriptorCount > (1u << 21)) continue;
            auto sit = dsets.find(ws_key(x.dstSet));
            const bool wr = is_sbuf(x.descriptorType) || x.descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER ||
                            x.descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            if (!wr && sit == dsets.end()) continue;
            auto& vec = dsets[ws_key(x.dstSet)][x.dstBinding];
            if (vec.size() < x.dstArrayElement + x.descriptorCount) vec.resize(x.dstArrayElement + x.descriptorCount);
            for (uint32_t k = 0; k < x.descriptorCount; ++k)
                vec[x.dstArrayElement + k] = wr ? res_locked(x.descriptorType, x.pBufferInfo ? x.pBufferInfo + k : nullptr,
                                                             x.pTexelBufferView ? x.pTexelBufferView + k : nullptr, x.pImageInfo ? x.pImageInfo + k : nullptr)
                                                : WsRes{};
        }
        for (uint32_t i = 0; i < nc; ++i) {
            const VkCopyDescriptorSet& x = c[i];
            auto sit = dsets.find(ws_key(x.srcSet));
            if (sit == dsets.end() || x.dstArrayElement + x.descriptorCount > (1u << 21)) continue;
            auto bit = sit->second.find(x.srcBinding);
            std::vector<WsRes> tmp(x.descriptorCount);
            if (bit != sit->second.end())
                for (uint32_t k = 0; k < x.descriptorCount; ++k)
                    if (x.srcArrayElement + k < bit->second.size()) tmp[k] = bit->second[x.srcArrayElement + k];
            auto& vec = dsets[ws_key(x.dstSet)][x.dstBinding];
            if (vec.size() < x.dstArrayElement + x.descriptorCount) vec.resize(x.dstArrayElement + x.descriptorCount);
            for (uint32_t k = 0; k < x.descriptorCount; ++k) vec[x.dstArrayElement + k] = tmp[k];
        }
    }
    // One template entry applied to `set` (set 0: a push, into `out`); `at` the first element's data
    void desc_template_entry(uint64_t set, uint32_t binding, uint32_t arr, VkDescriptorType t, uint32_t count, const unsigned char* at, size_t stride,
                             WsetCb* out) {
        const bool wr = is_sbuf(t) || t == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER || t == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        std::lock_guard<std::mutex> lk(mu);
        if (!set && !wr) return;
        if (set && arr + count > (1u << 21)) return;
        std::vector<WsRes>* vec = nullptr;
        if (set) {
            auto sit = dsets.find(set);
            if (!wr && sit == dsets.end()) return;
            vec = &dsets[set][binding];
            if (vec->size() < arr + count) vec->resize(arr + count);
        }
        for (uint32_t k = 0; k < count; ++k) {
            WsRes r;
            if (wr) {
                VkDescriptorBufferInfo bi{};
                VkBufferView tv = VK_NULL_HANDLE;
                VkDescriptorImageInfo ii{};
                if (is_sbuf(t)) std::memcpy(&bi, at + k * stride, sizeof bi);
                else if (t == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER) std::memcpy(&tv, at + k * stride, sizeof tv);
                else std::memcpy(&ii, at + k * stride, sizeof ii);
                r = res_locked(t, &bi, &tv, &ii);
            }
            if (vec) (*vec)[arr + k] = r;
            else if (out) out->add_direct(r);
        }
    }
    // Push descriptors: resolved now into the recording
    void push_writes(WsetCb& cb, uint32_t n, const VkWriteDescriptorSet* w) {
        std::lock_guard<std::mutex> lk(mu);
        for (uint32_t i = 0; i < n; ++i)
            for (uint32_t k = 0; k < w[i].descriptorCount; ++k)
                cb.add_direct(res_locked(w[i].descriptorType, w[i].pBufferInfo ? w[i].pBufferInfo + k : nullptr,
                                         w[i].pTexelBufferView ? w[i].pTexelBufferView + k : nullptr, w[i].pImageInfo ? w[i].pImageInfo + k : nullptr));
    }
    // Transfer destinations
    void xfer_buf(WsetCb& cb, uint64_t buf, uint64_t off, uint64_t size) {
        std::lock_guard<std::mutex> lk(mu);
        WsRes r = buf_res_locked(buf, off, size);
        r.kind = kWsXfer;
        cb.add_direct(r);
    }
    void xfer_img(WsetCb& cb, uint64_t img) {
        std::lock_guard<std::mutex> lk(mu);
        auto it = imgs.find(img);
        if (it == imgs.end()) return;
        WsRes r;
        r.key = img;
        r.len = it->second;
        r.kind = kWsXfer;
        cb.add_direct(r);
    }

    // ---- the frame ----
    void add_locked(const WsRes& r, uint64_t sig) {
        if (!r.key || !r.len) return;
        auto [it, fresh] = cur.try_emplace(std::make_tuple(r.key, r.off, r.len), Item{r, sig});
        if (!fresh && r.kind < it->second.r.kind) it->second.r.kind = r.kind;  // seen as a storage descriptor too: not a transfer
    }
    void finish_locked() {
        if (cur_frame == UINT64_MAX) return;
        WsetFrame f;
        f.frame = cur_frame;
        std::vector<const Item*> v;
        for (auto& [k, it] : cur) {
            f.bytes += it.r.len;
            (it.r.kind == kWsBuf ? f.buf : it.r.kind == kWsImg ? f.img : f.xfer) += it.r.len;
            ++f.nres;
            v.push_back(&it);
        }
        std::sort(v.begin(), v.end(), [](const Item* a, const Item* b) { return a->r.len != b->r.len ? a->r.len > b->r.len : a->r.key < b->r.key; });
        for (size_t i = 0; i < v.size() && i < 10; ++i) f.top.push_back({v[i]->r, v[i]->sig});
        cur.clear();
        if (!f.nres) return;
        last = std::move(f);
        have_last = true;
        ++frames;
        sum_bytes += last.bytes;
        max_bytes = std::max(max_bytes, last.bytes);
    }
    // A command buffer the placement classes as a buffer writer is submitted in `frame`: its writable resources join the frame's set
    void submit(const WsetCb& cb, uint64_t sig, uint64_t frame) {
        std::lock_guard<std::mutex> lk(mu);
        if (frame != cur_frame) {
            finish_locked();
            cur_frame = frame;
        }
        for (uint64_t s : cb.sets) {
            auto sit = dsets.find(s);
            if (sit == dsets.end()) continue;
            for (auto& [bind, vec] : sit->second)
                for (const WsRes& r : vec) add_locked(r, sig);
        }
        for (const WsRes& r : cb.direct) add_locked(r, sig);
    }

    // ---- the report: the last complete frame (none yet: no lines); `frames` / avg / max cover the frames since the previous report ----
    std::vector<std::string> report(uint32_t dev, const char* why) {
        std::lock_guard<std::mutex> lk(mu);
        std::vector<std::string> out;
        if (!have_last) return out;
        char b[512];
        std::snprintf(b, sizeof b,
                      "PAIR_WSET dev=D%u why=%s frame=%" PRIu64 " frame_bytes=%" PRIu64 " buf_bytes=%" PRIu64 " img_bytes=%" PRIu64 " xfer_bytes=%" PRIu64
                      " nres=%" PRIu64 " frames=%" PRIu64 " avg_frame_bytes=%" PRIu64 " max_frame_bytes=%" PRIu64,
                      dev, why, last.frame, last.bytes, last.buf, last.img, last.xfer, last.nres, frames, frames ? sum_bytes / frames : 0, max_bytes);
        out.emplace_back(b);
        static const char* const kn[] = {"buf", "img", "xfer"};
        uint32_t rank = 0;
        for (const WsetTop& t : last.top) {
            std::snprintf(b, sizeof b, "PAIR_WSET_TOP dev=D%u why=%s rank=%u kind=%s res=%016" PRIx64 " off=%" PRIu64 " bytes=%" PRIu64 " sig=%016" PRIx64, dev,
                          why, ++rank, kn[t.r.kind], t.r.key, t.r.off, t.r.len, t.sig);
            out.emplace_back(b);
        }
        frames = sum_bytes = max_bytes = 0;
        return out;
    }
};

}  // namespace wdb::pair
