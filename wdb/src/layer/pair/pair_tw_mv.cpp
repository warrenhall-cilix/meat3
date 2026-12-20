// Motion-vector tap, layer side. Contract with the game's shim: pair_tw_mvtap.h. Pure logic (probe sequence, latest tap): pair_tw_mvlogic.h.
//
// What happens. The shim records, once per DLSS evaluate, in the game's own command buffer: vkCmdUpdateBuffer(64-byte marker),
// vkCmdCopyImageToBuffer(motion image, 1x1), vkCmdCopyImageToBuffer(depth image, 1x1). The hooks below (handed out by mv_wrap_proc
// only when WDB_TW_MV=1; otherwise the application gets the same pointers as without this module, no extra branch at all) remember the
// marker per command buffer, take the two probes for what they are, and right after each probe record in the SAME command buffer a
// copy of the full valid subrect of that image (same image, same layout as the probe) into a layer-owned VkBuffer. The buffers are
// plain VkBuffers on dma-buf exportable memory: no modifier, no format import problem; rows are tightly packed (motion 4 or 8 bytes a
// pixel as stored; depth the 32-bit float of the DEPTH aspect). A ring of kMvRing motion + kMvRing depth buffers makes a "set"; the
// slot is chosen when the motion probe is recorded.
//
// Ordering and sync (why the viewer may read a slot once the colour frame is published). The colour export copies the swapchain image
// in a layer submit on the PRESENT queue that waits the application's present semaphores; the worker waits that copy's fence and only
// then publishes the frame (pair_tw_export.cpp worker_loop), so the viewer never sees a frame whose colour copy is unfinished. The
// motion/depth copies are not part of that submit: they execute inside the game's own submit that contains the DLSS command buffer.
// They are covered if, and only if, that submit is on the same VkQueue as the present's semaphore signal (a binary semaphore signal
// orders all earlier submissions of its queue before it; the present copy then waits that semaphore at the TRANSFER stage, the fence
// follows the copy). vkd3d-proton records DLSS into the direct queue's command buffers and presents from the direct queue, so this
// holds in the intended setup; an async-compute submit of the DLSS evaluate would NOT be covered (nothing is missing in the contract,
// the layer just has no way to know the queue). Residual hazards, all benign (a field that is a frame stale or torn, never a crash):
// a tap recorded but never submitted (its slot still holds an older tap), a command list the game executes twice, and the ring being
// 4 deep: slot s is rewritten by the tap kMvRing taps later, which the viewer (reading within about a frame of publishing) never
// races unless the game is 4 frames ahead of the exporter. Cross-device visibility is the same implicit dma-buf fencing the colour
// export relies on. Cost: the two copies run in the game's own queue, about 13 MB of PCIe writes per frame at 1705x960.
//
// Lifetime. A command buffer that recorded a copy into a buffer may be submitted long after it was recorded, and the application can
// keep recorded command buffers for the whole run, so a buffer a recorded command refers to must not be destroyed before the device is.
// On a size change (render resolution or motion format) the whole set is therefore RETIRED, not destroyed: it stays allocated until
// vkDestroyDevice, and a new set is created, announced with a new generation (pair_tw_export.cpp reannounce). A game that changes the
// render size every frame would leak: after kMaxRetiredSets retired sets motion is switched off with one log line. (Waiting N presents
// and freeing would be correct only for command buffers recorded and submitted within N frames; nothing guarantees that.)
// Taps recorded against a retired set are not published (TapQueue::take compares the set id).
//
// Threads. Command buffers are recorded on several threads. All state is behind one mutex per device, except a lock-free "anything live"
// counter that keeps vkBeginCommandBuffer / the probe check at one atomic load when no tap is pending. The extra copy itself is recorded
// outside the lock (a command buffer is externally synchronised by the application). Allocation happens under the lock, once per set.
// Not handled: pair-mode twin command buffers (the copy goes to the command buffer the hook was called with, on the device the layer
// sees), mirror mode (refused with one line), vkCmdCopyImageToBuffer2 (the contract names the original call).
#include "layer/pair/pair_tw_mv.h"

#include <unistd.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "common/log.h"
#include "common/sigdefer.h"
#include "layer/guard.h"
#include "layer/pair/pair_tw_export.h"
#include "layer/pair/pair_tw_mvlogic.h"

namespace wdb::pair::tw {

static_assert(kFmtR16G16Sfloat == VK_FORMAT_R16G16_SFLOAT && kFmtR16G16B16A16Sfloat == VK_FORMAT_R16G16B16A16_SFLOAT &&
                  kFmtR32Sfloat == VK_FORMAT_R32_SFLOAT && kFmtD32Sfloat == VK_FORMAT_D32_SFLOAT && kFmtD32SfloatS8Uint == VK_FORMAT_D32_SFLOAT_S8_UINT,
              "pair_tw_mvlogic.h spells VkFormat values out");
static_assert(kAspectColor == VK_IMAGE_ASPECT_COLOR_BIT && kAspectDepth == VK_IMAGE_ASPECT_DEPTH_BIT, "aspect bits");
static_assert(sizeof(WdbMvTapMarker) == 64, "the marker is 64 bytes");

namespace {

struct MvSet {
    uint32_t id = 0, w = 0, h = 0, mv_bpp = 0, mv_format = 0;
    uint64_t mv_size = 0, depth_size = 0;  // allocation sizes
    VkBuffer mvb[kMvRing] = {}, db[kMvRing] = {};
    VkDeviceMemory mvm[kMvRing] = {}, dm[kMvRing] = {};
    int mv_fd[kMvRing] = {-1, -1, -1, -1}, depth_fd[kMvRing] = {-1, -1, -1, -1};
    uint32_t ring = 0;  // next_slot's counter
};

struct ImgInfo {
    uint32_t format, w, h;
};

constexpr uint32_t kLogProbe = 1, kLogMotionFmt = 2, kLogDepthFmt = 4, kLogFit = 8, kLogMarker = 16;

}  // namespace

struct MvDev {
    DeviceData* dd = nullptr;
    PFN_vkCmdUpdateBuffer next_update = nullptr;
    PFN_vkCmdCopyImageToBuffer next_copy = nullptr;
    PFN_vkBeginCommandBuffer next_begin = nullptr;
    PFN_vkResetCommandBuffer next_reset = nullptr;
    PFN_vkFreeCommandBuffers next_free = nullptr;
    PFN_vkQueueSubmit next_submit = nullptr;
    PFN_vkQueueSubmit2 next_submit2 = nullptr, next_submit2_khr = nullptr;
    PFN_vkCreateImage next_create_image = nullptr;
    PFN_vkDestroyImage next_destroy_image = nullptr;

    std::mutex mu;
    std::unordered_map<VkCommandBuffer, Pending> pend;
    std::unordered_map<uint64_t, ImgInfo> imgs;  // only 2D images with TRANSFER_SRC usage: the only ones a probe can name
    TapQueue taps;
    std::unique_ptr<MvSet> cur;
    std::vector<std::unique_ptr<MvSet>> retired;
    uint32_t next_set_id = 0;
    bool failed = false, caps_checked = false;
    uint32_t logged = 0;
    std::atomic<uint32_t> live{0};  // pend.size() + (taps.any() ? 1 : 0), kept under mu; read without it as a fast path
};

namespace {

std::mutex g_create_mu;

uint64_t key_of(const void* h) { return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(h)); }

MvDev* dev_of(const void* dispatchable) {
    DeviceData* d = find_device(dispatch_key(dispatchable));
    return d ? d->tw_mv : nullptr;
}

void sync_live(MvDev& m) { m.live.store(static_cast<uint32_t>(m.pend.size()) + (m.taps.any() ? 1u : 0u), std::memory_order_relaxed); }  // mu held

// One log line per kind of refusal, ever. mu held.
bool first(MvDev& m, uint32_t bit) {
    if (m.logged & bit) return false;
    m.logged |= bit;
    return true;
}

uint32_t find_type(const DeviceData& dd, uint32_t bits, VkMemoryPropertyFlags want) {
    InstanceData* id = find_instance(dispatch_key(dd.phys));
    if (!id) return UINT32_MAX;
    VkPhysicalDeviceMemoryProperties mp{};
    id->table.GetPhysicalDeviceMemoryProperties(dd.phys, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}

void destroy_set(DeviceData& dd, MvSet& s) {
    const VkuDeviceDispatchTable& t = dd.table;
    for (uint32_t i = 0; i < kMvRing; ++i) {
        if (s.mvb[i]) t.DestroyBuffer(dd.device, s.mvb[i], nullptr);
        if (s.db[i]) t.DestroyBuffer(dd.device, s.db[i], nullptr);
        if (s.mvm[i]) t.FreeMemory(dd.device, s.mvm[i], nullptr);
        if (s.dm[i]) t.FreeMemory(dd.device, s.dm[i], nullptr);
        if (s.mv_fd[i] >= 0) close(s.mv_fd[i]);
        if (s.depth_fd[i] >= 0) close(s.depth_fd[i]);
        s.mvb[i] = s.db[i] = VK_NULL_HANDLE;
        s.mvm[i] = s.dm[i] = VK_NULL_HANDLE;
        s.mv_fd[i] = s.depth_fd[i] = -1;
    }
}

// One exportable buffer of `bytes` tightly packed bytes. Returns the allocation size in `alloc`, 0 on failure.
bool make_buffer(DeviceData& dd, uint64_t bytes, VkBuffer& buf, VkDeviceMemory& mem, int& fd, uint64_t& alloc) {
    const VkuDeviceDispatchTable& t = dd.table;
    VkDevice dev = dd.device;
    VkExternalMemoryBufferCreateInfo ext{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO};
    ext.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.pNext = &ext;
    bi.size = bytes;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (t.CreateBuffer(dev, &bi, nullptr, &buf) != VK_SUCCESS) return false;
    VkMemoryRequirements mr{};
    t.GetBufferMemoryRequirements(dev, buf, &mr);
    // System memory first, like the colour images: the viewer's card reaches it as a peer.
    uint32_t ty = find_type(dd, mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (ty == UINT32_MAX) ty = find_type(dd, mr.memoryTypeBits, 0);
    if (ty == UINT32_MAX) return false;
    VkMemoryDedicatedAllocateInfo ded{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
    ded.buffer = buf;
    VkExportMemoryAllocateInfo ex{VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO};
    ex.pNext = &ded;
    ex.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.pNext = &ex;
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = ty;
    if (t.AllocateMemory(dev, &mai, nullptr, &mem) != VK_SUCCESS) return false;
    if (t.BindBufferMemory(dev, buf, mem, 0) != VK_SUCCESS) return false;
    VkMemoryGetFdInfoKHR gi{VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR};
    gi.memory = mem;
    gi.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    if (t.GetMemoryFdKHR(dev, &gi, &fd) != VK_SUCCESS) return false;
    alloc = mr.size;
    return true;
}

// Can the device export a buffer as a dma-buf? One check per device; a "no" is logged once and switches motion off. mu held.
bool check_caps(MvDev& m) {
    DeviceData& dd = *m.dd;
    m.caps_checked = true;
    if (!dd.table.GetMemoryFdKHR) {
        WDB_LOG_WARN("TW_MV off: vkGetMemoryFdKHR is not available on this device");
        return false;
    }
    InstanceData* id = find_instance(dispatch_key(dd.phys));
    if (!id) return false;
    VkPhysicalDeviceExternalBufferInfo info{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO};
    info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    info.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    VkExternalBufferProperties props{VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES};
    if (id->table.GetPhysicalDeviceExternalBufferProperties) id->table.GetPhysicalDeviceExternalBufferProperties(dd.phys, &info, &props);
    else if (id->table.GetPhysicalDeviceExternalBufferPropertiesKHR) id->table.GetPhysicalDeviceExternalBufferPropertiesKHR(dd.phys, &info, &props);
    else {
        WDB_LOG_WARN("TW_MV off: vkGetPhysicalDeviceExternalBufferProperties is not available");
        return false;
    }
    if (!(props.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT)) {
        WDB_LOG_WARN("TW_MV off: the device cannot export a buffer as a dma-buf (features=0x%x)",
                     static_cast<unsigned>(props.externalMemoryProperties.externalMemoryFeatures));
        return false;
    }
    return true;
}

std::unique_ptr<MvSet> alloc_set(MvDev& m, uint32_t w, uint32_t h, uint32_t bpp, uint32_t mv_format) {
    DeviceData& dd = *m.dd;
    auto s = std::make_unique<MvSet>();
    s->id = ++m.next_set_id;
    s->w = w;
    s->h = h;
    s->mv_bpp = bpp;
    s->mv_format = mv_format;
    bool ok = true;
    for (uint32_t i = 0; i < kMvRing && ok; ++i) {
        uint64_t a = 0;
        ok = make_buffer(dd, tight_bytes(w, h, bpp), s->mvb[i], s->mvm[i], s->mv_fd[i], a);
        s->mv_size = a;
        if (!ok) break;
        ok = make_buffer(dd, tight_bytes(w, h, 4), s->db[i], s->dm[i], s->depth_fd[i], a);
        s->depth_size = a;
    }
    if (!ok) {
        dd.table.DeviceWaitIdle(dd.device);  // nothing recorded can refer to a set that never existed, but be safe
        destroy_set(dd, *s);
        return nullptr;
    }
    return s;
}

// The live set for these dimensions, made (and the old one retired) if needed. nullptr: motion is off. `changed` tells the caller to
// reannounce (outside every lock).
MvSet* ensure_set(MvDev& m, uint32_t w, uint32_t h, uint32_t bpp, uint32_t fmt, bool& changed) {
    std::lock_guard<std::mutex> lk(m.mu);
    changed = false;
    if (m.failed) return nullptr;
    if (m.cur && m.cur->w == w && m.cur->h == h && m.cur->mv_bpp == bpp && m.cur->mv_format == fmt) return m.cur.get();
    if (!m.caps_checked && !check_caps(m)) {
        m.failed = true;
        return nullptr;
    }
    if (m.cur && !may_retire(static_cast<uint32_t>(m.retired.size()))) {
        m.failed = true;
        WDB_LOG_WARN("TW_MV off: the render size changed %zu times (each size's buffers must stay until the device is destroyed)", m.retired.size());
        return nullptr;
    }
    std::unique_ptr<MvSet> s = alloc_set(m, w, h, bpp, fmt);
    if (!s) {
        m.failed = true;
        WDB_LOG_ERROR("TW_ERROR motion buffer allocation failed (%ux%u bpp %u): motion export off", w, h, bpp);
        return nullptr;
    }
    WDB_LOG_INFO("TW_MV_BUFFERS set=%u %ux%u mv_format=%u mv_bpp=%u depth_bpp=4 ring=%u mv_size=%llu depth_size=%llu retired=%zu", s->id, w, h, fmt, bpp, kMvRing,
                 static_cast<unsigned long long>(s->mv_size), static_cast<unsigned long long>(s->depth_size), m.retired.size() + (m.cur ? 1 : 0));
    if (m.cur) m.retired.push_back(std::move(m.cur));
    m.cur = std::move(s);
    changed = true;
    return m.cur.get();
}

MvSet* set_by_id(MvDev& m, uint32_t id) {  // mu held
    if (m.cur && m.cur->id == id) return m.cur.get();
    for (auto& r : m.retired)
        if (r->id == id) return r.get();
    return nullptr;
}

// The copy that follows a probe, in the probe's command buffer: image subrect -> buffer, tightly packed. A barrier before it orders it
// after the previous write of this slot (an earlier submit, kMvRing taps ago); one after it makes the write available.
void record_copy(DeviceData& dd, VkCommandBuffer cb, VkImage img, VkImageLayout layout, VkBuffer buf, uint32_t aspect, const VkBufferImageCopy& probe,
                 uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    const VkuDeviceDispatchTable& t = dd.table;
    VkBufferMemoryBarrier b{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.buffer = buf;
    b.offset = 0;
    b.size = VK_WHOLE_SIZE;
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    t.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 1, &b, 0, nullptr);
    VkBufferImageCopy r{};
    r.bufferOffset = 0;
    r.bufferRowLength = 0;  // tightly packed: rows are imageExtent.width texels
    r.bufferImageHeight = 0;
    r.imageSubresource = {aspect, probe.imageSubresource.mipLevel, probe.imageSubresource.baseArrayLayer, 1};
    r.imageOffset = {static_cast<int32_t>(x), static_cast<int32_t>(y), 0};
    r.imageExtent = {w, h, 1};
    t.CmdCopyImageToBuffer(cb, img, layout, buf, 1, &r);
    b.dstAccessMask = 0;
    t.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 1, &b, 0, nullptr);
}

// ---- the hooks ----

void on_marker(MvDev& m, VkCommandBuffer cb, VkBuffer tap, const void* data) {
    WdbMvTapMarker mk;
    std::memcpy(&mk, data, sizeof mk);
    std::lock_guard<std::mutex> lk(m.mu);
    if (m.failed) return;
    if (!marker_ok(mk)) {
        if (first(m, kLogMarker)) WDB_LOG_WARN("TW_MV marker ignored: render %ux%u out %ux%u scale %g,%g (further ones are silent)", mk.render_w, mk.render_h, mk.out_w, mk.out_h,
                                               static_cast<double>(mk.mv_scale_x), static_cast<double>(mk.mv_scale_y));
        m.pend.erase(cb);
        sync_live(m);
        return;
    }
    Pending p;
    p.phase = 1;
    p.tap_buf = key_of(tap);
    p.marker = mk;
    m.pend[cb] = p;  // a second marker in the same command buffer starts over
    sync_live(m);
}

void on_probe(MvDev& m, VkCommandBuffer cb, VkImage img, VkImageLayout layout, VkBuffer dst, uint32_t n, const VkBufferImageCopy* regions) {
    DeviceData& dd = *m.dd;
    ProbeRegion pr;
    if (n >= 1 && regions) {
        pr.aspect = regions[0].imageSubresource.aspectMask;
        pr.ex = regions[0].imageExtent.width;
        pr.ey = regions[0].imageExtent.height;
        pr.ez = regions[0].imageExtent.depth;
    }
    Pending p;
    ImgInfo ii{0, 0, 0};
    bool known = false;
    {
        std::lock_guard<std::mutex> lk(m.mu);
        auto it = m.pend.find(cb);
        if (it == m.pend.end()) return;
        const Probe what = classify(it->second, key_of(dst), n, pr);
        if (what == Probe::Ignore) return;
        if (what == Probe::Drop) {
            if (first(m, kLogProbe))
                WDB_LOG_WARN("TW_MV probe dropped: regionCount=%u extent %ux%ux%u aspect=0x%x (the shim's probes are one 1x1 region; later ones are silent)", n, pr.ex, pr.ey, pr.ez, pr.aspect);
            m.pend.erase(it);
            sync_live(m);
            return;
        }
        p = it->second;
        auto im = m.imgs.find(key_of(img));
        known = im != m.imgs.end();
        if (known) ii = im->second;
        if (!known) {  // an image without TRANSFER_SRC usage cannot be the target of the probe either
            if (first(m, kLogMotionFmt)) WDB_LOG_WARN("TW_MV: the probe's image was not seen at vkCreateImage with TRANSFER_SRC usage; tap dropped");
            m.pend.erase(it);
            sync_live(m);
            return;
        }
    }
    const WdbMvTapMarker& mk = p.marker;
    if (p.phase == 1) {  // ---- motion
        const uint32_t bpp = motion_bpp(ii.format);
        bool bad = false;
        {
            std::lock_guard<std::mutex> lk(m.mu);
            if (bpp == 0) {
                bad = true;
                if (first(m, kLogMotionFmt)) WDB_LOG_WARN("TW_MV: the motion image is VkFormat %u; only R16G16_SFLOAT (83) and R16G16B16A16_SFLOAT (97) are exported", ii.format);
            } else if (!region_fits(mk.mv_x, mk.mv_y, mk.render_w, mk.render_h, ii.w, ii.h)) {
                bad = true;
                if (first(m, kLogFit))
                    WDB_LOG_WARN("TW_MV: the motion subrect %ux%u at (%u,%u) does not fit the %ux%u image", mk.render_w, mk.render_h, mk.mv_x, mk.mv_y, ii.w, ii.h);
            }
            if (bad) {
                m.pend.erase(cb);
                sync_live(m);
                return;
            }
        }
        bool changed = false;
        MvSet* s = ensure_set(m, mk.render_w, mk.render_h, bpp, ii.format, changed);
        if (changed) reannounce(dd);  // no lock held
        if (!s) {
            std::lock_guard<std::mutex> lk(m.mu);
            m.pend.erase(cb);
            sync_live(m);
            return;
        }
        VkBuffer buf;
        uint32_t slot;
        {
            std::lock_guard<std::mutex> lk(m.mu);
            auto it = m.pend.find(cb);
            if (it == m.pend.end()) return;
            slot = next_slot(s->ring);
            it->second.phase = 2;
            it->second.set_id = s->id;
            it->second.slot = slot;
            it->second.mv_bpp = bpp;
            buf = s->mvb[slot];
        }
        record_copy(dd, cb, img, layout, buf, kAspectColor, regions[0], mk.mv_x, mk.mv_y, mk.render_w, mk.render_h);
        return;
    }
    // ---- depth (phase 2)
    VkBuffer buf = VK_NULL_HANDLE;
    {
        std::lock_guard<std::mutex> lk(m.mu);
        bool bad = false;
        MvSet* s = set_by_id(m, p.set_id);
        if (depth_bpp(ii.format) == 0) {
            bad = true;
            if (first(m, kLogDepthFmt)) WDB_LOG_WARN("TW_MV: the depth image is VkFormat %u; only D32_SFLOAT (126) and D32_SFLOAT_S8_UINT (130) are exported", ii.format);
        } else if (!region_fits(mk.depth_x, mk.depth_y, mk.render_w, mk.render_h, ii.w, ii.h)) {
            bad = true;
            if (first(m, kLogFit))
                WDB_LOG_WARN("TW_MV: the depth subrect %ux%u at (%u,%u) does not fit the %ux%u image", mk.render_w, mk.render_h, mk.depth_x, mk.depth_y, ii.w, ii.h);
        } else if (!s) {
            bad = true;
        }
        m.pend.erase(cb);
        if (bad) {
            sync_live(m);
            return;
        }
        buf = s->db[p.slot];
        m.taps.record(key_of(cb), p.set_id, p.slot, mk);  // complete: both copies are in the command buffer now
        sync_live(m);
    }
    record_copy(dd, cb, img, layout, buf, kAspectDepth, regions[0], mk.depth_x, mk.depth_y, mk.render_w, mk.render_h);
}

VKAPI_ATTR void VKAPI_CALL h_CmdUpdateBuffer(VkCommandBuffer cb, VkBuffer dst, VkDeviceSize off, VkDeviceSize size, const void* data) {
    MvDev* m = dev_of(cb);
    if (!m) return;  // cannot happen: the hook is handed out only after the MvDev exists, and lives until vkDestroyDevice
    m->next_update(cb, dst, off, size, data);
    if (size == sizeof(WdbMvTapMarker) && is_marker(data, size)) guarded("tw_mv::marker", [&] { on_marker(*m, cb, dst, data); });
}

VKAPI_ATTR void VKAPI_CALL h_CmdCopyImageToBuffer(VkCommandBuffer cb, VkImage img, VkImageLayout layout, VkBuffer dst, uint32_t n, const VkBufferImageCopy* r) {
    MvDev* m = dev_of(cb);
    if (!m) return;
    m->next_copy(cb, img, layout, dst, n, r);
    if (m->live.load(std::memory_order_relaxed) == 0) return;  // no tap pending anywhere: the pass-through costs this one load
    guarded("tw_mv::probe", [&] { on_probe(*m, cb, img, layout, dst, n, r); });
}

// A command buffer that starts again, is reset or is freed no longer holds what it recorded: its pending probes and its tap go.
void forget_cb(MvDev& m, VkCommandBuffer cb) {
    if (m.live.load(std::memory_order_relaxed) == 0) return;
    guarded("tw_mv::forget", [&] {
        std::lock_guard<std::mutex> lk(m.mu);
        m.pend.erase(cb);
        m.taps.forget_cb(key_of(cb));
        sync_live(m);
    });
}

VKAPI_ATTR VkResult VKAPI_CALL h_BeginCommandBuffer(VkCommandBuffer cb, const VkCommandBufferBeginInfo* bi) {
    MvDev* m = dev_of(cb);
    if (!m) return VK_ERROR_INITIALIZATION_FAILED;
    forget_cb(*m, cb);
    return m->next_begin(cb, bi);
}

VKAPI_ATTR VkResult VKAPI_CALL h_ResetCommandBuffer(VkCommandBuffer cb, VkCommandBufferResetFlags f) {
    MvDev* m = dev_of(cb);
    if (!m) return VK_ERROR_INITIALIZATION_FAILED;
    forget_cb(*m, cb);
    return m->next_reset(cb, f);
}

VKAPI_ATTR void VKAPI_CALL h_FreeCommandBuffers(VkDevice dev, VkCommandPool pool, uint32_t n, const VkCommandBuffer* cbs) {
    MvDev* m = dev_of(dev);
    if (!m) return;
    if (cbs)
        for (uint32_t i = 0; i < n; ++i)
            if (cbs[i]) forget_cb(*m, cbs[i]);
    m->next_free(dev, pool, n, cbs);
}

// Before the real submit: the present of this frame can follow at once, on another thread.
template <class Each>
void on_submit(MvDev& m, Each&& each) {
    if (m.live.load(std::memory_order_relaxed) == 0) return;
    guarded("tw_mv::submit", [&] {
        std::lock_guard<std::mutex> lk(m.mu);
        each([&](VkCommandBuffer cb) { m.taps.submit_cb(key_of(cb)); });
        sync_live(m);
    });
}

void on_submit2(MvDev& m, uint32_t n, const VkSubmitInfo2* p) {
    on_submit(m, [&](auto&& cb) {
        for (uint32_t i = 0; p && i < n; ++i)
            for (uint32_t k = 0; k < p[i].commandBufferInfoCount; ++k) cb(p[i].pCommandBufferInfos[k].commandBuffer);
    });
}

VKAPI_ATTR VkResult VKAPI_CALL h_QueueSubmit(VkQueue q, uint32_t n, const VkSubmitInfo* p, VkFence f) {
    MvDev* m = dev_of(q);
    if (!m) return VK_ERROR_INITIALIZATION_FAILED;
    on_submit(*m, [&](auto&& cb) {
        for (uint32_t i = 0; p && i < n; ++i)
            for (uint32_t k = 0; k < p[i].commandBufferCount; ++k) cb(p[i].pCommandBuffers[k]);
    });
    return m->next_submit(q, n, p, f);
}

VKAPI_ATTR VkResult VKAPI_CALL h_QueueSubmit2(VkQueue q, uint32_t n, const VkSubmitInfo2* p, VkFence f) {
    MvDev* m = dev_of(q);
    if (!m) return VK_ERROR_INITIALIZATION_FAILED;
    on_submit2(*m, n, p);
    return m->next_submit2(q, n, p, f);
}

VKAPI_ATTR VkResult VKAPI_CALL h_QueueSubmit2KHR(VkQueue q, uint32_t n, const VkSubmitInfo2* p, VkFence f) {
    MvDev* m = dev_of(q);
    if (!m) return VK_ERROR_INITIALIZATION_FAILED;
    on_submit2(*m, n, p);
    return m->next_submit2_khr(q, n, p, f);
}

VKAPI_ATTR VkResult VKAPI_CALL h_CreateImage(VkDevice dev, const VkImageCreateInfo* ci, const VkAllocationCallbacks* a, VkImage* out) {
    MvDev* m = dev_of(dev);
    if (!m) return VK_ERROR_INITIALIZATION_FAILED;
    const VkResult r = m->next_create_image(dev, ci, a, out);
    if (r == VK_SUCCESS && ci && out && ci->imageType == VK_IMAGE_TYPE_2D && (ci->usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT))
        guarded("tw_mv::create_image", [&] {
            std::lock_guard<std::mutex> lk(m->mu);
            m->imgs[key_of(*out)] = ImgInfo{static_cast<uint32_t>(ci->format), ci->extent.width, ci->extent.height};
        });
    return r;
}

VKAPI_ATTR void VKAPI_CALL h_DestroyImage(VkDevice dev, VkImage img, const VkAllocationCallbacks* a) {
    MvDev* m = dev_of(dev);
    if (!m) return;
    if (img)
        guarded("tw_mv::destroy_image", [&] {
            std::lock_guard<std::mutex> lk(m->mu);
            m->imgs.erase(key_of(img));
        });
    m->next_destroy_image(dev, img, a);
}

}  // namespace

bool mv_enabled() {
    static const bool on = [] {
        const char* e = std::getenv("WDB_TW_MV");
        const bool v = enabled() && e && e[0] == '1';
        if (v) WDB_LOG_INFO("TW_MV on (WDB_TW_MV=1): hooking vkCmdUpdateBuffer, vkCmdCopyImageToBuffer, command buffer lifetime calls and vkCreateImage/vkDestroyImage");
        return v;
    }();
    return on;
}

PFN_vkVoidFunction mv_wrap_proc(DeviceData& dd, const char* name, PFN_vkVoidFunction next) {
    if (!next || !name) return next;
    struct Hook {
        const char* name;
        PFN_vkVoidFunction fn;
    };
    enum { kUpdate, kCopy, kBegin, kReset, kFree, kCreateImage, kSubmit, kSubmit2, kSubmit2Khr, kDestroyImage };
    static const Hook kHooks[] = {
        {"vkCmdUpdateBuffer", WDB_ENTRY(h_CmdUpdateBuffer)},
        {"vkCmdCopyImageToBuffer", WDB_ENTRY(h_CmdCopyImageToBuffer)},
        {"vkBeginCommandBuffer", WDB_ENTRY(h_BeginCommandBuffer)},
        {"vkResetCommandBuffer", WDB_ENTRY(h_ResetCommandBuffer)},
        {"vkFreeCommandBuffers", WDB_ENTRY(h_FreeCommandBuffers)},
        {"vkCreateImage", WDB_ENTRY(h_CreateImage)},
        {"vkQueueSubmit", WDB_ENTRY(h_QueueSubmit)},
        {"vkQueueSubmit2", WDB_ENTRY(h_QueueSubmit2)},
        {"vkQueueSubmit2KHR", WDB_ENTRY(h_QueueSubmit2KHR)},
        {"vkDestroyImage", WDB_ENTRY(h_DestroyImage)},
    };
    int which = -1;
    for (int i = 0; i < static_cast<int>(sizeof kHooks / sizeof kHooks[0]); ++i)
        if (!std::strcmp(kHooks[i].name, name)) which = i;
    if (which < 0) return next;
    if (dd.mirror) {  // mirror mode hands out its own command buffers (A/B twins): not supported
        static std::atomic<bool> said{false};
        if (!said.exchange(true)) WDB_LOG_WARN("TW_MV off: mirror mode");
        return next;
    }
    std::lock_guard<std::mutex> lk(g_create_mu);
    if (!dd.tw_mv) {
        dd.tw_mv = new MvDev;
        dd.tw_mv->dd = &dd;
    }
    MvDev& m = *dd.tw_mv;
    // `next` is stored before the hook is returned: the application can call the hook only after this call returns.
    switch (which) {
        case kUpdate: m.next_update = reinterpret_cast<PFN_vkCmdUpdateBuffer>(next); break;
        case kCopy: m.next_copy = reinterpret_cast<PFN_vkCmdCopyImageToBuffer>(next); break;
        case kBegin: m.next_begin = reinterpret_cast<PFN_vkBeginCommandBuffer>(next); break;
        case kReset: m.next_reset = reinterpret_cast<PFN_vkResetCommandBuffer>(next); break;
        case kFree: m.next_free = reinterpret_cast<PFN_vkFreeCommandBuffers>(next); break;
        case kCreateImage: m.next_create_image = reinterpret_cast<PFN_vkCreateImage>(next); break;
        case kSubmit: m.next_submit = reinterpret_cast<PFN_vkQueueSubmit>(next); break;
        case kSubmit2: m.next_submit2 = reinterpret_cast<PFN_vkQueueSubmit2>(next); break;
        case kSubmit2Khr: m.next_submit2_khr = reinterpret_cast<PFN_vkQueueSubmit2>(next); break;
        default: m.next_destroy_image = reinterpret_cast<PFN_vkDestroyImage>(next); break;
    }
    return kHooks[which].fn;
}

bool mv_describe(DeviceData& dd, MvDesc& out) {
    MvDev* m = dd.tw_mv;
    if (!m) return false;
    std::lock_guard<std::mutex> lk(m->mu);
    if (m->failed || !m->cur) return false;
    const MvSet& s = *m->cur;
    out = MvDesc{};
    out.set_id = s.id;
    out.count = kMvRing;
    out.w = s.w;
    out.h = s.h;
    out.mv_bpp = s.mv_bpp;
    out.mv_format = s.mv_format;
    out.depth_bpp = 4;
    out.depth_format = kFmtR32Sfloat;
    out.mv_size = s.mv_size;
    out.depth_size = s.depth_size;
    for (uint32_t i = 0; i < kMvRing; ++i) {
        out.mv_fd[i] = s.mv_fd[i];
        out.depth_fd[i] = s.depth_fd[i];
    }
    return true;
}

bool mv_take_tap(DeviceData& dd, MvTap& out) {
    MvDev* m = dd.tw_mv;
    if (!m) return false;
    if (m->live.load(std::memory_order_relaxed) == 0) return false;
    std::lock_guard<std::mutex> lk(m->mu);
    if (!m->cur) return false;
    Tap t;
    const bool ok = m->taps.take(m->cur->id, t);
    sync_live(*m);
    if (!ok) return false;
    out.set_id = t.set_id;
    out.slot = t.slot;
    out.marker = t.marker;
    return true;
}

void mv_on_device_destroying(DeviceData& dd) {
    MvDev* m = dd.tw_mv;
    if (!m) return;
    dd.table.DeviceWaitIdle(dd.device);
    {
        std::lock_guard<std::mutex> lk(m->mu);
        if (m->cur) destroy_set(dd, *m->cur);
        for (auto& r : m->retired) destroy_set(dd, *r);
        m->cur.reset();
        m->retired.clear();
    }
    std::lock_guard<std::mutex> lk(g_create_mu);
    dd.tw_mv = nullptr;
    delete m;
}

}  // namespace wdb::pair::tw
