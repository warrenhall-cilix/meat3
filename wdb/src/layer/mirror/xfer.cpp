// AFR Stage 2b transport: channels (create on all three rungs with the run-time fallback, destroy), the recorded commands,
// the host step and the slot states. Interface: xfer.h; selection and self-test: xfer_select.cpp; design:
// docs/stage2b/P2-transport.md and its critique.
#include "layer/mirror/xfer.h"

#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <new>

#include "common/log.h"
#include "generated/enum_strings.h"
#include "layer/mirror/state.h"
#include "layer/mirror/xfer_internal.h"
#include "layer/mirror/xfer_record.h"

namespace wdb::mirror::xfer {

namespace {

unsigned long long u(uint64_t v) { return static_cast<unsigned long long>(v); }

std::atomic<uint32_t> g_misuse_logged{0};
#ifdef MADV_DONTFORK
std::atomic<bool> g_dontfork_warned{false};
#endif

void misuse(const Channel& ch, uint32_t slot, const char* op, SlotState st) {
    afr::stats().xfer_misuse.fetch_add(1, std::memory_order_relaxed);
    if (g_misuse_logged.fetch_add(1, std::memory_order_relaxed) < 8)
        WDB_LOG_WARN("AFR_XFER_MISUSE dev=D%u client=%s slot=%u op=%s state=%s", ch.md ? dev_index(*ch.md) : 0u, ch.client, slot, op, to_string(st));
}

// The static "shape:<why>" step of a plan_layout refusal.
const char* shape_step(const char* why) {
    static const char* const kSteps[][2] = {{"format", "shape:format"}, {"msaa", "shape:msaa"},       {"regions", "shape:regions"},
                                            {"too_large", "shape:too_large"}, {"empty", "shape:empty"}, {"slots", "shape:slots"}};
    for (const auto& s : kSteps)
        if (why && std::strcmp(why, s[0]) == 0) return s[1];
    return "shape:other";
}

VkExternalMemoryHandleTypeFlagBits vk_handle(Handle h) {
    switch (h) {
        case Handle::DmaBuf: return VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        case Handle::OpaqueFd: return VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
        case Handle::Host: return VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
        case Handle::None: break;
    }
    return static_cast<VkExternalMemoryHandleTypeFlagBits>(0);
}

// A buffer of the slot on device d (B: the caller is inside BSanctioned after its gate). `ht` 0: no external info.
VkResult make_buffer(MDev& md, uint32_t d, VkDeviceSize size, VkBufferUsageFlags usage, VkExternalMemoryHandleTypeFlagBits ht, VkBuffer* out,
                     VkMemoryRequirements* mr) {
    const VkExternalMemoryBufferCreateInfo ext{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO, nullptr, static_cast<VkExternalMemoryHandleTypeFlags>(ht)};
    const VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, ht ? &ext : nullptr, 0, size, usage, VK_SHARING_MODE_EXCLUSIVE, 0, nullptr};
    const VkuDeviceDispatchTable* t = dtab(&md, d);
    const VkResult r = t->CreateBuffer(md.dev[d], &bci, nullptr, out);
    if (r == VK_SUCCESS) t->GetBufferMemoryRequirements(md.dev[d], *out, mr);
    return r;
}

bool is_coherent(const VkPhysicalDeviceMemoryProperties& mp, uint32_t type) {
    return type < mp.memoryTypeCount && (mp.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
}

// Chaos exec (docs/CHAOS_EXEC.md 3.8.3): a B allocation of the transport passes B's budget first (a refusal degrades B with
// chaos_b_budget); a no-op on A and outside hetero.
bool b_admit(MDev& md, uint32_t d, VkDeviceSize size, VkResult* r) {
    if (d != 1 || hetero::b_alloc_admit(md, size, "afr_xfer")) return true;
    *r = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    return false;
}
void b_admitted(MDev& md, uint32_t d, VkDeviceMemory mem, VkDeviceSize size) {
    if (d == 1) hetero::b_alloc_done(md, mem, size);
}

// Per-slot creation. nullptr: done; else the step (*r: its result). Objects made so far stay in the slot for the rollback.
// `fail_now`: WDB_TEST_XFER_FAIL hit this creation: fail just before the consumer's import / allocation.
const char* make_memcpy(MDev& md, const Dev& xd, Channel& ch, Slot& sl, bool fail_now, VkResult* r) {
    const uint32_t P = producer(ch.dir), C = consumer(ch.dir);
    const VkDeviceSize bytes = ch.layout.bytes;
    // Stage 2a's staging (critique 7): the producer's buffer is a copy destination only, the consumer's a source only.
    for (uint32_t pass = 0; pass < 2; ++pass) {
        const uint32_t d = pass == 0 ? P : C;
        Side& s = sl.side[d];
        const bool prod = pass == 0;
        VkMemoryRequirements mr{};
        if ((*r = make_buffer(md, d, bytes, prod ? VK_BUFFER_USAGE_TRANSFER_DST_BIT : VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                              static_cast<VkExternalMemoryHandleTypeFlagBits>(0), &s.buf, &mr)) != VK_SUCCESS)
            return prod ? "p_buffer" : "c_buffer";
        s.type = pick_staging_type(xd.mem[d], mr.memoryTypeBits, prod);
        if (s.type == UINT32_MAX) {
            *r = VK_ERROR_FEATURE_NOT_PRESENT;
            return prod ? "p_memory_type" : "c_memory_type";
        }
        s.coherent = is_coherent(xd.mem[d], s.type);
        if (!prod && fail_now) {
            *r = VK_ERROR_OUT_OF_DEVICE_MEMORY;
            return "test_fail";
        }
        const VkuDeviceDispatchTable* t = dtab(&md, d);
        const VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, s.type};
        if (!b_admit(md, d, mr.size, r)) return "b_budget";
        if ((*r = t->AllocateMemory(md.dev[d], &mai, nullptr, &s.mem)) != VK_SUCCESS) return prod ? "p_memory" : "c_memory";
        b_admitted(md, d, s.mem, mr.size);
        if ((*r = t->BindBufferMemory(md.dev[d], s.buf, s.mem, 0)) != VK_SUCCESS) return prod ? "p_bind" : "c_bind";
        void* p = nullptr;
        if ((*r = t->MapMemory(md.dev[d], s.mem, 0, VK_WHOLE_SIZE, 0, &p)) != VK_SUCCESS || !p) {
            if (*r == VK_SUCCESS) *r = VK_ERROR_MEMORY_MAP_FAILED;
            return prod ? "p_map" : "c_map";
        }
        s.map = static_cast<uint8_t*>(p);
    }
    return nullptr;
}

const char* make_hostptr(MDev& md, const Dev& xd, Channel& ch, Slot& sl, bool fail_now, VkResult* r) {
    const uint32_t P = producer(ch.dir), C = consumer(ch.dir);
    const VkBufferUsageFlags usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | ch.extra_usage;
    const auto ht = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    VkMemoryRequirements mr[2]{};
    if ((*r = make_buffer(md, P, ch.slot_size, usage, ht, &sl.side[P].buf, &mr[P])) != VK_SUCCESS) return "p_buffer";
    if ((*r = make_buffer(md, C, ch.slot_size, usage, ht, &sl.side[C].buf, &mr[C])) != VK_SUCCESS) return "c_buffer";
    const uint64_t align = xd.host_align;
    const uint64_t page = static_cast<uint64_t>(sysconf(_SC_PAGESIZE));
    if (!align || !page || align % page) {
        *r = VK_ERROR_FEATURE_NOT_PRESENT;
        return "host_align";
    }
    const uint64_t len = host_len(ch.slot_size, mr[P].size, mr[C].size, align);
    // An anonymous private range (amdgpu userptr needs anonymous memory), over-allocated to an `align`-aligned start.
    const size_t map_len = static_cast<size_t>(len + align - page);
    void* base = mmap(nullptr, map_len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (base == MAP_FAILED) {
        *r = VK_ERROR_OUT_OF_HOST_MEMORY;
        return "mmap";
    }
    sl.host_base = base;
    sl.host_base_len = map_len;
    sl.host = reinterpret_cast<uint8_t*>(round_up(reinterpret_cast<uintptr_t>(base), align));
    std::memset(sl.host, 0, static_cast<size_t>(len));  // pre-faults the pages
    // A fork (Steam, Proton helpers) must not turn the range copy-on-write under the GPU.
#ifdef MADV_DONTFORK  // Linux; the native macOS build only compiles this file
    if (madvise(base, map_len, MADV_DONTFORK) != 0 && !g_dontfork_warned.exchange(true))
        WDB_LOG_WARN("AFR_XFER madvise(MADV_DONTFORK) failed for a host-pointer slot; continuing (a fork would make the range copy-on-write)");
#endif
    for (uint32_t pass = 0; pass < 2; ++pass) {
        const uint32_t d = pass == 0 ? P : C;
        Side& s = sl.side[d];
        const VkuDeviceDispatchTable* t = dtab(&md, d);
        VkMemoryHostPointerPropertiesEXT hp{VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT, nullptr, 0};
        if (!t->GetMemoryHostPointerPropertiesEXT) {
            *r = VK_ERROR_EXTENSION_NOT_PRESENT;
            return "host_props";
        }
        if ((*r = t->GetMemoryHostPointerPropertiesEXT(md.dev[d], ht, sl.host, &hp)) != VK_SUCCESS) return "host_props";
        s.type = pick_hostptr_type(xd.mem[d], hp.memoryTypeBits & mr[d].memoryTypeBits);
        // Flushing a range that is not mapped through Vulkan is not possible: only coherent imports are usable.
        if (s.type == UINT32_MAX || !is_coherent(xd.mem[d], s.type)) {
            *r = VK_ERROR_FEATURE_NOT_PRESENT;
            return "host_props";
        }
        s.coherent = true;
        if (pass == 1 && fail_now) {
            *r = VK_ERROR_INVALID_EXTERNAL_HANDLE;
            return "test_fail";
        }
        const VkImportMemoryHostPointerInfoEXT imp{VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT, nullptr, ht, sl.host};
        const VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &imp, len, s.type};
        if (!b_admit(md, d, len, r)) return "b_budget";
        if ((*r = t->AllocateMemory(md.dev[d], &mai, nullptr, &s.mem)) != VK_SUCCESS) return pass == 0 ? "p_import" : "c_import";
        b_admitted(md, d, s.mem, len);
        if ((*r = t->BindBufferMemory(md.dev[d], s.buf, s.mem, 0)) != VK_SUCCESS) return pass == 0 ? "p_bind" : "c_bind";
    }
    return nullptr;
}

const char* make_dmabuf(MDev& md, const Dev& xd, Channel& ch, Slot& sl, bool fail_now, VkResult* r) {
    const uint32_t P = producer(ch.dir), C = consumer(ch.dir);
    const VkBufferUsageFlags usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | ch.extra_usage;
    const VkExternalMemoryHandleTypeFlagBits ht = vk_handle(xd.handle);
    Side& p = sl.side[P];
    Side& c = sl.side[C];
    const VkuDeviceDispatchTable* tp = dtab(&md, P);
    const VkuDeviceDispatchTable* tc = dtab(&md, C);
    // 1. The exporter: host-visible, not device-local (T3), export intent declared at allocation, mapped (the host view).
    VkMemoryRequirements pr{};
    if ((*r = make_buffer(md, P, ch.slot_size, usage, ht, &p.buf, &pr)) != VK_SUCCESS) return "p_buffer";
    p.type = pick_export_type(xd.mem[P], pr.memoryTypeBits, xd.export_mem);
    if (p.type == UINT32_MAX) {
        *r = VK_ERROR_FEATURE_NOT_PRESENT;
        return "p_memory_type";
    }
    p.coherent = is_coherent(xd.mem[P], p.type);
    const VkMemoryDedicatedAllocateInfo pded{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, nullptr, VK_NULL_HANDLE, p.buf};
    const VkExportMemoryAllocateInfo exp{VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, xd.dedicated[P] ? &pded : nullptr,
                                         static_cast<VkExternalMemoryHandleTypeFlags>(ht)};
    const VkMemoryAllocateInfo pai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &exp, pr.size, p.type};
    if (!b_admit(md, P, pr.size, r)) return "b_budget";
    if ((*r = tp->AllocateMemory(md.dev[P], &pai, nullptr, &p.mem)) != VK_SUCCESS) return "p_memory";
    b_admitted(md, P, p.mem, pr.size);
    if ((*r = tp->BindBufferMemory(md.dev[P], p.buf, p.mem, 0)) != VK_SUCCESS) return "p_bind";
    void* map = nullptr;
    if ((*r = tp->MapMemory(md.dev[P], p.mem, 0, VK_WHOLE_SIZE, 0, &map)) != VK_SUCCESS || !map) {
        if (*r == VK_SUCCESS) *r = VK_ERROR_MEMORY_MAP_FAILED;
        return "p_map";
    }
    p.map = static_cast<uint8_t*>(map);
    // 2. The fd: ours until an import consumes it; every other exit closes it exactly once.
    if (!tp->GetMemoryFdKHR) {
        *r = VK_ERROR_EXTENSION_NOT_PRESENT;
        return "export_fd";
    }
    int fd = -1;
    const VkMemoryGetFdInfoKHR gi{VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR, nullptr, p.mem, ht};
    if ((*r = tp->GetMemoryFdKHR(md.dev[P], &gi, &fd)) != VK_SUCCESS || fd < 0) {
        if (*r == VK_SUCCESS) *r = VK_ERROR_INVALID_EXTERNAL_HANDLE;
        return "export_fd";
    }
    auto fail_fd = [&](const char* step, VkResult res) {
        close(fd);
        *r = res;
        return step;
    };
    // 3. The importer's buffer and type.
    VkMemoryRequirements cr{};
    if (VkResult res = make_buffer(md, C, ch.slot_size, usage, ht, &c.buf, &cr); res != VK_SUCCESS) return fail_fd("c_buffer", res);
    if (xd.handle == Handle::DmaBuf) {
        if (!tc->GetMemoryFdPropertiesKHR) return fail_fd("fd_props", VK_ERROR_EXTENSION_NOT_PRESENT);
        VkMemoryFdPropertiesKHR fp{VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR, nullptr, 0};
        if (VkResult res = tc->GetMemoryFdPropertiesKHR(md.dev[C], ht, fd, &fp); res != VK_SUCCESS) return fail_fd("fd_props", res);
        c.type = pick_import_type(xd.mem[C], fp.memoryTypeBits & cr.memoryTypeBits, xd.mem[P].memoryTypes[p.type].propertyFlags);
    } else {
        c.type = (cr.memoryTypeBits >> p.type & 1u) ? p.type : UINT32_MAX;  // OPAQUE_FD: the exporter's index (must match)
    }
    if (c.type == UINT32_MAX || pr.size < cr.size) return fail_fd("c_memory_type", VK_ERROR_FEATURE_NOT_PRESENT);
    c.coherent = is_coherent(xd.mem[C], c.type);
    if (fail_now) return fail_fd("test_fail", VK_ERROR_INVALID_EXTERNAL_HANDLE);
    // 4. The import: on success the fd is the driver's.
    const VkMemoryDedicatedAllocateInfo cded{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, nullptr, VK_NULL_HANDLE, c.buf};
    const VkImportMemoryFdInfoKHR imp{VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR, xd.dedicated[C] ? &cded : nullptr, ht, fd};
    const VkMemoryAllocateInfo cai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &imp, pr.size, c.type};
    if (VkResult res = VK_SUCCESS; !b_admit(md, C, pr.size, &res)) return fail_fd("b_budget", res);
    if (VkResult res = tc->AllocateMemory(md.dev[C], &cai, nullptr, &c.mem); res != VK_SUCCESS) return fail_fd("c_import", res);
    b_admitted(md, C, c.mem, pr.size);
    // 5. Bound at 0; the importer is never mapped.
    if ((*r = tc->BindBufferMemory(md.dev[C], c.buf, c.mem, 0)) != VK_SUCCESS) return "c_bind";
    return nullptr;
}

// Rollback of a channel whose creation failed: nothing was ever submitted, so both sides go directly (B inside
// BSanctioned: the creates were gated). Unmaps host ranges after both imports are freed.
void free_unsubmitted(MDev& md, Channel& ch) {
    const BSanctioned rollback;
    for (uint32_t i = 0; i < ch.nslots; ++i) {
        Slot& sl = ch.slot[i];
        for (uint32_t d = 0; d < 2; ++d) {
            Side& s = sl.side[d];
            const VkuDeviceDispatchTable* t = dtab(&md, d);
            if (s.buf) t->DestroyBuffer(md.dev[d], s.buf, nullptr);
            if (s.mem && d == 1) hetero::b_alloc_free(md, s.mem);  // chaos exec: B's budget
            if (s.mem) t->FreeMemory(md.dev[d], s.mem, nullptr);  // unmaps
            s = Side{};
        }
        if (sl.host_base) munmap(sl.host_base, sl.host_base_len);
        sl.host_base = nullptr;
        sl.host = nullptr;
    }
}

// FreeMemory of B's host-pointer import, then the range (when A's import is gone too: aux = {base, len}, else {0, 0}).
void free_import_then_unmap(const Deferred& e, VkDevice dev) {
    reinterpret_cast<PFN_vkFreeMemory>(e.fn)(dev, deferred_handle<VkDeviceMemory>(e.h), e.has_alloc ? &e.alloc : nullptr);
    if (e.aux[0]) munmap(reinterpret_cast<void*>(static_cast<uintptr_t>(e.aux[0])), static_cast<size_t>(e.aux[1]));
}

}  // namespace

// ---- module-internal (xfer_internal.h) ----------------------------------------------------------------------------------

uint32_t dev_index(const MDev& md) { return md.data ? md.data->index : 0; }
Dev* dev_of(const MDev& md) { return md.afr ? md.afr->xd : nullptr; }

void b_release_entry(MDev& md, const Deferred& e, bool teardown) {
    if (teardown && !md.b_usable() && !md.deferred.settled()) {
        if (md.deferred.push(e)) return;
    } else if (b_defer(md, e)) {
        return;
    }
    e.run(e, md.dev[1]);
}

Channel* create_on(MDev& md, const ChannelDesc& d, const Layout& l, Rung rung, bool count, const char** step, VkResult* r) {
    Dev* xd = dev_of(md);
    *step = nullptr;
    *r = VK_SUCCESS;
    if (!xd) {
        *step = "no_state";
        *r = VK_ERROR_INITIALIZATION_FAILED;
        return nullptr;
    }
    if (!md.b_usable()) {
        *step = "b_out_of_use";
        *r = VK_ERROR_DEVICE_LOST;
        return nullptr;
    }
    auto* ch = new (std::nothrow) Channel;
    if (!ch) {
        *step = "host_memory";
        *r = VK_ERROR_OUT_OF_HOST_MEMORY;
        return nullptr;
    }
    ch->md = &md;
    ch->rung = rung;
    ch->handle = rung == Rung::Dmabuf ? xd->handle : rung == Rung::Hostptr ? Handle::Host : Handle::None;
    ch->dir = d.dir;
    ch->shape = d.shape;
    ch->layout = l;
    ch->nslots = d.slots;
    ch->client = d.client ? d.client : "";
    ch->tag = d.tag;
    ch->counted = std::strcmp(ch->client, "selftest") != 0 && std::strcmp(ch->client, "bench") != 0;
    bool fail_now = false;
    if (count) {
        const uint32_t n = xd->creates[idx(rung)].fetch_add(1, std::memory_order_relaxed) + 1;
        fail_now = xd->fail && xd->fail->rung == rung && xd->fail->nth == n;
    }
    // Ruling 58: packing may need larger storage-capable slot buffers. Knob off: no state, the slots are layout.bytes.
    ch->slot_size = l.bytes;
    {
        uint64_t sb = l.bytes;
        VkBufferUsageFlags extra = 0;
        const bool mark = md.afr && md.afr->opt.test_mark && std::strcmp(ch->client, "handover") == 0;
        const bool b_budget = md.hetero && md.hetero->cap_bytes;
        ch->pk = pack::plan_channel(xd->pk.knob, l, d.shape.format, d.opaque, rung != Rung::Memcpy, mark, xd->pk.selftest_failed, b_budget, ch->client,
                                    &sb, &extra);
        ch->slot_size = sb;
        ch->extra_usage = extra;
    }
    {
        const BSanctioned bs;  // gated above: B's creates are in flight even if B degrades meanwhile
        for (int attempt = 0; attempt < 2; ++attempt) {
            for (uint32_t i = 0; i < ch->nslots && !*step; ++i) {
                Slot& sl = ch->slot[i];
                switch (rung) {
                    case Rung::Memcpy: *step = make_memcpy(md, *xd, *ch, sl, fail_now && i == 0, r); break;
                    case Rung::Hostptr: *step = make_hostptr(md, *xd, *ch, sl, fail_now && i == 0, r); break;
                    case Rung::Dmabuf: *step = make_dmabuf(md, *xd, *ch, sl, fail_now && i == 0, r); break;
                }
            }
            // A packing slot that could not be made is made again raw (why=storage): packing never fails a channel.
            if (!*step || !ch->extra_usage || std::strcmp(*step, "test_fail") == 0 || std::strcmp(*step, "b_budget") == 0) break;
            free_unsubmitted(md, *ch);
            for (uint32_t i = 0; i < ch->nslots; ++i) ch->slot[i] = Slot{};
            ch->pk->why = pack::Why::Storage;
            ch->slot_size = l.bytes;
            ch->extra_usage = 0;
            *step = nullptr;
            *r = VK_SUCCESS;
        }
        if (!*step && ch->pk) pack::build(md, *xd, *ch);
    }
    if (*step) {
        free_unsubmitted(md, *ch);
        if (ch->pk) pack::destroy(md, xd, *ch, false);
        delete ch;
        return nullptr;
    }
    return ch;
}

void log_channel(const MDev& md, const ChannelDesc& d, const Layout& l, Rung rung, const Channel* ch, const char* step, VkResult r) {
    const bool quiet = d.client && (std::strcmp(d.client, "selftest") == 0 || std::strcmp(d.client, "bench") == 0);
    const log::Level lvl = step ? log::Level::Warn : quiet ? log::Level::Debug : log::Level::Info;
    if (!log::enabled(lvl)) return;
    char pt[16] = "-", ct[16] = "-";
    if (ch) {
        const Slot& s0 = ch->slot[0];
        std::snprintf(pt, sizeof pt, "%u", s0.side[producer(ch->dir)].type);
        std::snprintf(ct, sizeof ct, "%u", s0.side[consumer(ch->dir)].type);
    }
    const char* fmt = gen::enum_name_VkFormat(static_cast<int64_t>(d.shape.format));
    const char* vk = gen::enum_name_VkResult(static_cast<int64_t>(r));
    log::write(lvl, "AFR_XFER_CHANNEL dev=D%u client=%s tag=0x%llx dir=%s rung=%s slots=%u bytes=%llu regions=%u format=%s extent=%ux%ux%u mips=%u layers=%u "
               "p_type=%s c_type=%s result=%s step=%s vk=%s",
               dev_index(md), d.client ? d.client : "-", u(d.tag), to_string(d.dir), to_string(rung), d.slots, u(l.bytes), l.nregions, fmt ? fmt : "?",
               d.shape.extent.width, d.shape.extent.height, d.shape.extent.depth, d.shape.mips, d.shape.layers, pt, ct, step ? "fail" : "ok",
               step ? step : "-", vk ? vk : "?");
}

// ---- public -----------------------------------------------------------------------------------------------------------

Rung live(const MDev& md) {
    const Dev* xd = dev_of(md);
    return xd ? static_cast<Rung>(xd->live.load(std::memory_order_acquire)) : Rung::Memcpy;
}

void dev_free(MDev& md) {
    if (!md.afr) return;
    delete md.afr->xd;
    md.afr->xd = nullptr;
}

Channel* create(MDev& md, const ChannelDesc& d, const char** step, VkResult* r) {
    const char* st = nullptr;
    VkResult res = VK_SUCCESS;
    Dev* xd = dev_of(md);
    const Rung start = live(md);
    Layout l;
    // The shape first, once (critique 1): a refusal fails the same on every rung and is no reason to demote.
    const char* why = xd ? plan_layout(d.shape, xd->max_alloc, &l) : "no_state";
    if (!why && (d.slots == 0 || d.slots > kMaxSlots)) why = "slots";
    if (why) {
        st = xd ? shape_step(why) : "no_state";
        res = xd ? VK_ERROR_FORMAT_NOT_SUPPORTED : VK_ERROR_INITIALIZATION_FAILED;
        log_channel(md, d, l, start, nullptr, st, res);
        if (step) *step = st;
        if (r) *r = res;
        return nullptr;
    }
    const bool counted = d.client && std::strcmp(d.client, "selftest") != 0 && std::strcmp(d.client, "bench") != 0;
    afr::Stats& as = afr::stats();
    Rung rung = start;
    for (;;) {
        Channel* ch = create_on(md, d, l, rung, true, &st, &res);
        log_channel(md, d, l, rung, ch, st, res);
        if (ch) {
            if (counted) as.xfer_channels.fetch_add(1, std::memory_order_relaxed);
            if (ch->pk) {  // ruling 58
                const pack::Ch& pk = *ch->pk;
                const bool ok = pk.why == pack::Why::None;
                WDB_LOG_INFO("AFR_XFER_PACK_CHANNEL dev=D%u client=%s tag=0x%llx knob=%s mode=%s why=%s format=%s opaque=%d nch=%u blocks=%llu raw_bytes=%llu "
                             "slot_bytes=%llu",
                             dev_index(md), ch->client, u(ch->tag), pack::to_string(pk.knob), !ok ? "raw" : pk.plan.fixed ? "drop" : "code",
                             pack::to_string(pk.why), gen::enum_name_VkFormat(static_cast<int64_t>(d.shape.format)), d.opaque ? 1 : 0,
                             ok ? pk.plan.fmt.nch : 0u, u(ok ? pk.plan.nblocks : 0), u(l.bytes), u(ch->slot_size));
            }
            return ch;
        }
        if (counted) as.xfer_channel_fail.fetch_add(1, std::memory_order_relaxed);
        if (!step_demotes(st) || rung == Rung::Memcpy) break;
        const Rung next = next_rung(rung, xd->ok_mask);
        uint8_t expect = static_cast<uint8_t>(rung);
        if (xd->live.compare_exchange_strong(expect, static_cast<uint8_t>(next), std::memory_order_acq_rel)) {
            as.xfer_fallbacks.fetch_add(1, std::memory_order_relaxed);
            WDB_LOG_WARN("AFR_XFER_FALLBACK dev=D%u from=%s to=%s client=%s step=%s vk=%s", dev_index(md), to_string(rung), to_string(next),
                         d.client ? d.client : "-", st, gen::enum_name_VkResult(static_cast<int64_t>(res)));
        }
        // Another thread may have demoted further meanwhile: never go back up.
        rung = static_cast<Rung>(std::max<uint8_t>(static_cast<uint8_t>(next), xd->live.load(std::memory_order_acquire)));
    }
    if (step) *step = st;
    if (r) *r = res;
    return nullptr;
}

void destroy(MDev& md, Channel* ch, uint8_t busy, bool teardown) {
    if (!ch) return;
    uint32_t leak_n[2] = {}, held = 0;
    bool b_misuse = false;
    bool a_freed[kMaxSlots] = {};
    if (ch->pk) {
        // Ruling 58: the pack objects go first (they reference the slot buffers). A channel-wide busy side keeps them.
        if (!(busy & kBusyA) && !((busy & kBusyB) && md.b_usable() && !teardown)) pack::destroy(md, dev_of(md), *ch, teardown);
        else {
            delete ch->pk;  // leaked with the busy side's buffers
            ch->pk = nullptr;
        }
    }
    // Every slot's A side first, then every slot's B side; the buffer before its memory (b_release runs oldest first).
    for (uint32_t i = 0; i < ch->nslots; ++i) {
        Slot& sl = ch->slot[i];
        Side& s = sl.side[0];
        if (side_busy(busy, sl.lost_busy, 0)) {
            if (s.buf || s.mem) ++leak_n[0];
            continue;
        }
        if (s.buf) md.tab[0]->DestroyBuffer(md.dev[0], s.buf, nullptr);
        if (s.mem) md.tab[0]->FreeMemory(md.dev[0], s.mem, nullptr);  // unmaps
        s = Side{};
        a_freed[i] = true;
    }
    for (uint32_t i = 0; i < ch->nslots; ++i) {
        Slot& sl = ch->slot[i];
        Side& s = sl.side[1];
        const bool bbusy = side_busy(busy, sl.lost_busy, 1);
        // The client must fail B before it gives up on a transfer B still runs. At teardown a B still in use has just been
        // drained (on_device_destroying: b_device_idle, else B is declared failed): its side is idle and freed.
        if (bbusy && md.b_usable() && !teardown) {
            if (s.buf || s.mem) ++leak_n[1];
            b_misuse = true;
            if (sl.host_base) ++held;
            continue;
        }
        if (s.buf && md.tab[1]) b_release_entry(md, deferred_destroy(md.tab[1]->DestroyBuffer, s.buf, nullptr), teardown);
        if (s.mem && md.tab[1]) {
            hetero::b_alloc_free(md, s.mem);  // chaos exec: B's budget (no-op outside hetero)
            Deferred e = deferred_destroy(md.tab[1]->FreeMemory, s.mem, nullptr);
            if (sl.host_base) {
                e.run = &free_import_then_unmap;
                if (a_freed[i]) {
                    e.aux[0] = reinterpret_cast<uintptr_t>(sl.host_base);
                    e.aux[1] = sl.host_base_len;
                } else {
                    ++held;  // A's import is leaked: the range must stay
                }
            }
            b_release_entry(md, e, teardown);
        } else if (sl.host_base) {
            if (a_freed[i]) munmap(sl.host_base, sl.host_base_len);
            else ++held;
        }
        s = Side{};
    }
    const uint32_t dv = dev_index(md);
    const unsigned long long bytes = u(ch->layout.bytes);
    if (leak_n[0]) WDB_LOG_WARN("AFR_XFER_LEAK dev=D%u client=%s side=A slots=%u bytes=%llu reason=busy", dv, ch->client, leak_n[0], bytes * leak_n[0]);
    if (leak_n[1]) WDB_LOG_WARN("AFR_XFER_LEAK dev=D%u client=%s side=B slots=%u bytes=%llu reason=busy", dv, ch->client, leak_n[1], bytes * leak_n[1]);
    if (held) WDB_LOG_WARN("AFR_XFER_LEAK dev=D%u client=%s side=%s slots=%u bytes=%llu reason=range_held", dv, ch->client, b_misuse ? "B" : "A", held, bytes * held);
    if (b_misuse) misuse(*ch, 0, "destroy", SlotState::Lost);
    delete ch;
}

bool record_produce(Channel& ch, uint32_t slot, const VkuDeviceDispatchTable& t, VkCommandBuffer cb, uint32_t family, const ImageUse& img) {
    if (slot >= ch.nslots) {
        misuse(ch, slot, "produce", SlotState::Lost);
        return false;
    }
    Slot& sl = ch.slot[slot];
    if (!slot_step(&sl.state, SlotState::Free, SlotState::Producing)) {
        misuse(ch, slot, "produce", sl.state);
        return false;
    }
    const OwnPlan own = own_plan(ch.rung, sl.own, true);
    const RecordSide side{ch.rung, sl.side[producer(ch.dir)].buf, &ch.layout, ch.shape.mips, ch.shape.layers};
    if (ch.pk) pack::record_produce(ch, slot, t, cb, family, side, own, img);
    else emit_produce(t, cb, family, side, own, img);
    if (own.release) sl.own.p_released = true;
    ++sl.uses;
    return true;
}

bool record_consume(Channel& ch, uint32_t slot, const VkuDeviceDispatchTable& t, VkCommandBuffer cb, uint32_t family, const ImageUse& img) {
    if (slot >= ch.nslots) {
        misuse(ch, slot, "consume", SlotState::Lost);
        return false;
    }
    Slot& sl = ch.slot[slot];
    if (!slot_step(&sl.state, SlotState::Ready, SlotState::Consuming)) {
        misuse(ch, slot, "consume", sl.state);
        return false;
    }
    const OwnPlan own = own_plan(ch.rung, sl.own, false);
    const RecordSide side{ch.rung, sl.side[consumer(ch.dir)].buf, &ch.layout, ch.shape.mips, ch.shape.layers};
    if (ch.pk) pack::record_consume(ch, slot, t, cb, family, side, own, img, false);
    else emit_consume(t, cb, family, side, own, img);
    if (own.release) sl.own.c_released = true;
    return true;
}

bool record_consume_ahead(Channel& ch, uint32_t slot, const VkuDeviceDispatchTable& t, VkCommandBuffer cb, uint32_t family, const ImageUse& img) {
    if (slot >= ch.nslots) {
        misuse(ch, slot, "consume_ahead", SlotState::Lost);
        return false;
    }
    Slot& sl = ch.slot[slot];
    if (sl.state != SlotState::Producing || sl.ahead) {
        misuse(ch, slot, "consume_ahead", sl.state);
        return false;
    }
    // The host step runs after this submit: its writes (memcpy rung; the source device's, through host memory, on the shared
    // rungs) are made visible to the copy by this barrier once the waited value is signalled.
    const VkMemoryBarrier hb{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_HOST_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT};
    t.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &hb, 0, nullptr, 0, nullptr);
    const OwnPlan own = own_plan(ch.rung, sl.own, false);
    const RecordSide side{ch.rung, sl.side[consumer(ch.dir)].buf, &ch.layout, ch.shape.mips, ch.shape.layers};
    if (ch.pk) pack::record_consume(ch, slot, t, cb, family, side, own, img, true);
    else emit_consume(t, cb, family, side, own, img);
    if (own.release) sl.own.c_released = true;
    sl.ahead = true;
    return true;
}

bool mark_consuming(Channel& ch, uint32_t slot) {
    if (slot >= ch.nslots) {
        misuse(ch, slot, "mark_consuming", SlotState::Lost);
        return false;
    }
    Slot& sl = ch.slot[slot];
    if (!sl.ahead || !slot_step(&sl.state, SlotState::Ready, SlotState::Consuming)) {
        misuse(ch, slot, "mark_consuming", sl.state);
        return false;
    }
    sl.ahead = false;
    return true;
}

VkResult host_step(Channel& ch, uint32_t slot, const HostHook* hook, uint64_t* copy_ns) {
    if (copy_ns) *copy_ns = 0;
    if (slot >= ch.nslots || ch.slot[slot].state != SlotState::Producing) {
        misuse(ch, slot, "host", slot < ch.nslots ? ch.slot[slot].state : SlotState::Lost);
        return VK_ERROR_UNKNOWN;
    }
    MDev& md = *ch.md;
    Slot& sl = ch.slot[slot];
    const uint32_t P = producer(ch.dir), C = consumer(ch.dir);
    const VkDeviceSize n = ch.layout.bytes;
    // A call on device d: A directly; B gated (skipped when out of use: the bytes are what the mapping shows).
    auto range_call = [&](uint32_t d, VkDeviceMemory mem, bool flush) -> VkResult {
        const VkMappedMemoryRange mr{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr, mem, 0, VK_WHOLE_SIZE};
        if (d == 1 && !md.b_usable()) return VK_SUCCESS;
        const BSanctioned bs(d == 1);
        const VkuDeviceDispatchTable* t = dtab(&md, d);
        return flush ? t->FlushMappedMemoryRanges(md.dev[d], 1, &mr) : t->InvalidateMappedMemoryRanges(md.dev[d], 1, &mr);
    };
    uint8_t* bytes = nullptr;
    uint32_t written = P;  // the device whose mapping the hook may write
    uint64_t t_copy = 0;
    VkResult r = VK_SUCCESS;
    switch (ch.rung) {
        case Rung::Memcpy: {
            Side& p = sl.side[P];
            Side& c = sl.side[C];
            if (!p.coherent && (r = range_call(P, p.mem, false)) != VK_SUCCESS) return r;
            // The hook runs on the producer's staging (HOST_CACHED preferred) before the copy, never on the consumer's:
            // that one prefers HOST_COHERENT and is write-combined on discrete GPUs (NVIDIA type 2, RADV's GTT), where
            // every CPU read is uncached (the DEBUG pixel scan and the verify memcmp took 200-400 ms per frame on an
            // RTX 5080). The copy carries the hook's writes (the test mark) to the consumer: it reads the same bytes.
            if (hook && hook->fn) {
                hook->fn(hook->ctx, p.map, n);
                // Host writes into a non-coherent producer view are flushed before the producer's device writes it again.
                if (!p.coherent && (r = range_call(P, p.mem, true)) != VK_SUCCESS) return r;
            }
            const uint64_t t0 = mono_ns();
            std::memcpy(c.map, p.map, static_cast<size_t>(n));
            t_copy = mono_ns() - t0;
            written = C;  // bytes stays null: the hook already ran
            break;
        }
        case Rung::Hostptr:
            bytes = sl.host;  // coherent on both devices by construction
            break;
        case Rung::Dmabuf: {
            Side& p = sl.side[P];
            if (!p.coherent && (r = range_call(P, p.mem, false)) != VK_SUCCESS) return r;
            bytes = p.map;
            break;
        }
    }
    // Ruling 58: a packed slot's size and leg; decoded in place when the hook reads the bytes (or the consumer needs it).
    if (ch.pk) bytes = pack::host_after_produce(ch, slot, bytes, hook && hook->fn && hook->reads);
    if (bytes && hook && hook->fn) hook->fn(hook->ctx, bytes, n);
    if (ch.rung != Rung::Hostptr) {
        const Side& w = sl.side[written];
        if (!w.coherent && (r = range_call(written, w.mem, true)) != VK_SUCCESS) return r;
    }
    sl.state = SlotState::Ready;
    if (copy_ns) *copy_ns = t_copy;
    if (ch.counted) {
        afr::Stats& as = afr::stats();
        as.xfer_bytes.fetch_add(n, std::memory_order_relaxed);
        as.xfer_host_ns.fetch_add(t_copy, std::memory_order_relaxed);
        as.xfer_host_steps.fetch_add(1, std::memory_order_relaxed);
    }
    return VK_SUCCESS;
}

bool release_slot(Channel& ch, uint32_t slot) {
    if (slot >= ch.nslots) {
        misuse(ch, slot, "release", SlotState::Lost);
        return false;
    }
    Slot& sl = ch.slot[slot];
    if (!slot_step(&sl.state, SlotState::Consuming, SlotState::Free)) {
        misuse(ch, slot, "release", sl.state);
        return false;
    }
    if (ch.pk) pack::after_consume(ch, slot);
    return true;
}

void abort_slot(Channel& ch, uint32_t slot, uint8_t busy) {
    if (slot >= ch.nslots) return;
    Slot& sl = ch.slot[slot];
    sl.ahead = false;
    if (sl.state == SlotState::Lost) {
        sl.lost_busy = static_cast<uint8_t>(sl.lost_busy | busy);
        return;
    }
    if (busy == kBusyNone) {
        sl.state = SlotState::Free;
    } else {
        sl.state = SlotState::Lost;
        sl.lost_busy = busy;
    }
}

Rung rung(const Channel& ch) { return ch.rung; }
VkDeviceSize slot_bytes(const Channel& ch) { return ch.layout.bytes; }
uint32_t slots(const Channel& ch) { return ch.nslots; }
Dir dir(const Channel& ch) { return ch.dir; }
bool producer_coherent(const Channel& ch) {
    return ch.rung == Rung::Hostptr || !ch.nslots || ch.slot[0].side[producer(ch.dir)].coherent;
}
const uint8_t* peek(const Channel& ch, uint32_t slot) {
    if (slot >= ch.nslots) return nullptr;
    const Slot& sl = ch.slot[slot];
    return ch.rung == Rung::Hostptr ? sl.host : sl.side[producer(ch.dir)].map;
}

}  // namespace wdb::mirror::xfer
