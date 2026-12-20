// Ruling 60: the registry of buffers written through storage buffer descriptors (afr_bufreg.h).
#include "layer/mirror/afr_bufreg.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "common/log.h"
#include "layer/mirror/memory.h"
#include "layer/mirror/runtime.h"
#include "layer/mirror/state.h"
#include "layer/mirror/storage_rw.h"

namespace wdb::mirror {

namespace afr::bufreg {

namespace {

unsigned long long u(uint64_t v) { return static_cast<unsigned long long>(v); }
uint32_t dev_no(const MDev& md) { return md.data ? md.data->index : 0; }

struct Entry {
    const MDev* md = nullptr;
    uint64_t size = 0;
    uint32_t id = 0;
    How how = How::None;
    bool dl = false;  // freed entries (g_freed): device_local() when it was freed
    bool src = false;      // created with TRANSFER_SRC usage (the audit may copy it)
    bool dying = false;    // vkDestroyBuffer started: never picked again
    uint32_t busy = 0;     // picks not yet unpicked (destroy_pre waits for 0; g_cv)
};
// Written buffers the application has freed, kept for the report at device destroy (the application frees its buffers before
// vkDestroyDevice): the largest kMaxFreed, with the wrapper they had.
constexpr size_t kMaxFreed = 256;
std::vector<std::pair<const Wrapped*, Entry>>& g_freed() {
    static auto* v = new std::vector<std::pair<const Wrapped*, Entry>>;
    return *v;
}

// Process-wide, keyed by the application's buffer wrapper. A leaf lock: no Vulkan call and no other lock under it.
std::mutex g_mu;
std::condition_variable g_cv;  // Entry::busy dropped (g_mu)
std::unordered_map<const Wrapped*, Entry>& reg() {
    static auto* m = new std::unordered_map<const Wrapped*, Entry>;  // leaked: the application may call in after static destruction
    return *m;
}
std::atomic<uint32_t> g_next_id{0};

// Device-local on both devices: not bound to upload-class memory (kFlagUploadClass) or to memory the CPU reads back
// (kFlagHostRead), and created on both.
bool device_local(const Wrapped* w) { return w && w->mask == kMaskBoth && !(wflags(w) & (kFlagUploadClass | kFlagHostRead | kFlagSharedHost)); }

}  // namespace

void enable() { g_bufreg.store(true, std::memory_order_release); }

void on_buffer(MDev& md, Wrapped* w, VkDeviceSize size, VkBufferUsageFlags usage) {
    if (!w || !(usage & VK_BUFFER_USAGE_STORAGE_BUFFER_BIT)) return;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        Entry& e = reg()[w];
        e = Entry{&md, size, g_next_id.fetch_add(1, std::memory_order_relaxed) + 1, How::None};
        e.src = (usage & VK_BUFFER_USAGE_TRANSFER_SRC_BIT) != 0;
    }
    wflags_or(w, kFlagDep);  // release_wrapped calls forget (dep.cpp wrapped_dep_free)
}

void note_storage(const Wrapped* buf, bool writable_known) {
    const How h = writable_known ? How::StorageWritable : How::StorageUnknown;
    // Review F13: How only rises (None, StorageUnknown, StorageWritable), so a buffer already noted at this level needs neither the
    // lock nor the lookup: at most two locked updates per buffer, whatever the number of descriptors written for it.
    std::atomic<uint8_t>* mark = mem_bufreg_mark(buf);
    if (mark && mark->load(std::memory_order_relaxed) >= static_cast<uint8_t>(h)) return;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = reg().find(buf);
        if (it == reg().end()) return;
        if (static_cast<uint8_t>(h) > static_cast<uint8_t>(it->second.how)) it->second.how = h;
    }
    if (mark) {
        uint8_t cur = mark->load(std::memory_order_relaxed);
        while (cur < static_cast<uint8_t>(h) && !mark->compare_exchange_weak(cur, static_cast<uint8_t>(h), std::memory_order_relaxed)) {
        }
    }
}

void forget(const Wrapped* w) {
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = reg().find(w);
    if (it == reg().end()) return;
    if (it->second.how != How::None) {
        Entry e = it->second;
        e.dl = device_local(w);
        auto& f = g_freed();
        if (f.size() < kMaxFreed) {
            f.emplace_back(w, e);
        } else {
            auto mn = std::min_element(f.begin(), f.end(), [](const auto& a, const auto& b) { return a.second.size < b.second.size; });
            if (mn->second.size < e.size) *mn = std::make_pair(w, e);
        }
    }
    reg().erase(it);
}

size_t pick(const MDev& md, uint64_t budget, uint32_t max_n, Pick* out, uint32_t* no_src) {
    std::vector<Pick> all;
    uint32_t nsrc = 0;
    std::lock_guard<std::mutex> lk(g_mu);
    for (const auto& kv : reg()) {
        if (kv.second.md != &md || kv.second.how == How::None || !kv.second.size || kv.second.dying || !device_local(kv.first)) continue;
        if (!kv.second.src) {
            ++nsrc;
            continue;
        }
        all.push_back(Pick{kv.first, kv.second.size, kv.second.id, kv.second.how});
    }
    if (no_src) *no_src = nsrc;
    std::sort(all.begin(), all.end(), [](const Pick& a, const Pick& b) { return a.size != b.size ? a.size > b.size : a.id < b.id; });
    size_t n = 0;
    uint64_t used = 0;
    for (const Pick& p : all) {
        if (n == max_n) break;
        if (p.size > budget - used) continue;
        used += p.size;
        out[n++] = p;
        ++reg()[p.w].busy;
    }
    return n;
}

void unpick(const Pick* p, size_t n) {
    {
        std::lock_guard<std::mutex> lk(g_mu);
        for (size_t i = 0; i < n; ++i)
            if (auto it = reg().find(p[i].w); it != reg().end() && it->second.busy) --it->second.busy;
    }
    g_cv.notify_all();
}

void destroy_pre(const Wrapped* w) {
    std::unique_lock<std::mutex> lk(g_mu);
    auto it = reg().find(w);
    if (it == reg().end()) return;
    it->second.dying = true;
    g_cv.wait(lk, [&] {
        auto jt = reg().find(w);
        return jt == reg().end() || jt->second.busy == 0;
    });
}

void log_report(const MDev& md, uint32_t top) {
    struct Row {
        const Wrapped* w;
        Entry e;
        bool freed;
    };
    std::vector<Row> all;
    uint64_t n_live = 0, n_written = 0, bytes = 0, n_dl = 0, dl_bytes = 0, n_freed = 0;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        for (const auto& kv : reg()) {
            if (kv.second.md != &md) continue;
            ++n_live;
            if (kv.second.how == How::None) continue;
            Entry e = kv.second;
            e.dl = device_local(kv.first);
            all.push_back(Row{kv.first, e, false});
        }
        for (const auto& kv : g_freed())
            if (kv.second.md == &md) all.push_back(Row{kv.first, kv.second, true}), ++n_freed;
    }
    for (const Row& r : all) {
        ++n_written;
        bytes += r.e.size;
        if (r.e.dl) ++n_dl, dl_bytes += r.e.size;
    }
    std::sort(all.begin(), all.end(), [](const Row& a, const Row& b) { return a.e.size != b.e.size ? a.e.size > b.e.size : a.e.id < b.e.id; });
    for (size_t i = 0; i < all.size() && i < top; ++i) {
        const Row& r = all[i];
        WDB_LOG_INFO("AFR_BUFW_BUF dev=D%u rank=%zu id=%u buf=0x%llx size=%llu how=%s memory=%s state=%s", dev_no(md), i + 1, r.e.id,
                     u(reinterpret_cast<uintptr_t>(r.w)), u(r.e.size), to_string(r.e.how), r.e.dl ? "device_local" : "host_visible",
                     r.freed ? "freed" : "live");
    }
    WDB_LOG_INFO("AFR_BUFW_BUFS dev=D%u live_storage_buffers=%llu written=%llu written_bytes=%llu device_local=%llu device_local_bytes=%llu "
                 "freed=%llu listed=%zu",
                 dev_no(md), u(n_live), u(n_written), u(bytes), u(n_dl), u(dl_bytes), u(n_freed), std::min<size_t>(all.size(), top));
}

void device_destroying(const MDev& md) {
    std::lock_guard<std::mutex> lk(g_mu);
    auto& f = g_freed();
    f.erase(std::remove_if(f.begin(), f.end(), [&](const auto& kv) { return kv.second.md == &md; }), f.end());
    for (auto it = reg().begin(); it != reg().end();) {
        if (it->second.md == &md) it = reg().erase(it);
        else ++it;
    }
}

}  // namespace afr::bufreg

void wrapped_dep_destroy_pre(Wrapped* w) {
    guard_void("wrapped_dep_destroy_pre", [&] { afr::bufreg::destroy_pre(w); });
}

// ---- runtime.h hook: storage buffer descriptors written (only while g_bufreg) -----------------------------------------------
void bufreg_storage_slow(const UnwrapCtx& c, const Wrapped* set, uint32_t binding, uint32_t elem, uint32_t n, const void* base, size_t stride) {
    guard_void("bufreg_storage", [&] {
        const DslInfo* dsl = storage_layout_of(c, set);
        for (uint32_t i = 0; i < n; ++i) {
            VkDescriptorBufferInfo b;
            std::memcpy(&b, static_cast<const unsigned char*>(base) + static_cast<size_t>(i) * stride, sizeof b);
            const Wrapped* w = b.buffer ? as_wrapped(b.buffer) : nullptr;
            if (!w || w->magic_type != wrap_magic<VkBuffer>() || !(wflags(w) & kFlagDep)) continue;
            uint32_t bb = binding, be = elem + i;
            DslInfo::locate(dsl, binding, elem, i, &bb, &be);
            const BindRw rw = dsl ? dsl->lookup(bb) : BindRw::Unknown;
            if (rw == BindRw::ReadOnly) continue;
            afr::bufreg::note_storage(w, rw == BindRw::Writable);
        }
    });
}

}  // namespace wdb::mirror
