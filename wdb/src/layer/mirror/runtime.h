// Mirror mode runtime contract: the interface between the generated mirror code
// (src/generated/mirror_*.{h,cpp}, codegen/mirror.py) and the hand-written layer.
//
// Mirror mode shows the application ONE device while the layer drives two real devices, A and B.
//   * Dispatchable handles (VkDevice, VkQueue, VkCommandBuffer): the app handle is A's real handle;
//     the layer maps it to B's (mirror_device / mirror_queue / cb_state).
//   * Every device-level non-dispatchable handle the app sees is a `Wrapped` (32 bytes) holding the
//     real handle on each device. Null stays null. Instance-level handles are never wrapped.
//
// Everything here is header-only except the hooks marked "hand-written": those are declared, not
// defined, and are implemented by the layer (tests/unit/mirror_stubs.cpp stubs them for the unit-test
// link). Generated code never allocates on the heap on the hot path: temporary structs and arrays
// come from the thread-local Arena, rewound per call by ArenaScope.
#pragma once

#include <vulkan/vulkan.h>
#include <vulkan/utility/vk_dispatch_table.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <type_traits>

#include "common/log.h"
#include "generated/mirror_handles.h"
#include "layer/mirror/afr_logic.h"
#include "layer/mirror/afr_results_logic.h"
#include "layer/mirror/deferred.h"
#include "layer/mirror/mirror_drop_logic.h"
#include "layer/mirror/dep_head.h"
#include "layer/mirror/slab.h"
#include "layer/mirror/split_counters.h"
#include "layer/mirror/storage_rw.h"

namespace wdb::mirror {

// ---------------------------------------------------------------------------------------------
// Wrapper
// ---------------------------------------------------------------------------------------------
// magic_type = kWrapMagic | WrapType (both in the generated mirror_handles.h). The plan said "magic |
// VkObjectType", which does not fit: extension VkObjectType values are ~1e9, so the low half holds the
// dense generated WrapType; kWrapObjectType[] maps it back to VkObjectType for diagnostics.
inline constexpr uint8_t kMaskA = 1;  // exists on device A
inline constexpr uint8_t kMaskB = 2;  // exists on device B
inline constexpr uint8_t kMaskBoth = 3;
inline constexpr uint8_t kFlagSharedHost = 1;  // buffer backed by host-shared memory: B-side writes are dropped
inline constexpr uint8_t kFlagTimeline = 2;     // semaphore: timeline (else binary)
inline constexpr uint8_t kFlagHostRead = 4;     // buffer bound to host-visible memory the CPU reads from A (memory.h afr_host_read):
                                                // the CPU reads what the GPU writes into it, so AFR runs a command buffer writing it on A
                                                // in every frame (afr_rb_wanted -> kCbBoth) unless results tracking records the bytes.
                                                // On a descriptor set (Stage 2b P4): it holds a storage descriptor naming such a buffer
inline constexpr uint8_t kFlagUploadClass = 8;   // buffer / image bound to upload-class memory (memory.h classify_mem), whatever the rung, and
                                                 // the views and framebuffers made from them: a GPU write into it is detected (gpu_write_check).
                                                 // On a descriptor set: it holds upload-class storage descriptors (SetRecord, bound_sets_check)
inline constexpr uint8_t kFlagPipeUav = 0x10;   // pipeline: a stage may write storage descriptors (or could not be reflected); read by the
                                                // dependency recon only (WDB_AFR_REPORT, uav_cmds)
inline constexpr uint8_t kFlagPipeBda = 0x20;   // pipeline: a stage declares PhysicalStorageBufferAddresses (recon only, bda_cmds)
// Ruling 60 (docs/AFR.md 5.4), pipelines only (these bits mean other things on buffers, semaphores and sets, never on a pipeline):
inline constexpr uint8_t kFlagPipeBufW = 0x01;       // a stage may write a storage buffer or storage texel buffer descriptor (reflected
                                                     // writable; a writable binding whose type the layout does not tell, or MUTABLE_EXT)
inline constexpr uint8_t kFlagPipeNoReflect = 0x02;  // a stage could not be reflected (no code, unparsable): assumed to write buffers
inline constexpr uint8_t kFlagPipeBdaW = 0x04;       // a stage stores or does atomics through a PhysicalStorageBuffer pointer
inline constexpr uint8_t kFlagPipeBufAny = kFlagPipeBufW | kFlagPipeNoReflect | kFlagPipeBdaW;
inline constexpr uint8_t kFlagDep = 0x40;       // registered with a dependency recon tracker (dep.cpp): release_wrapped tells it
inline constexpr uint8_t kFlagPrivData = 0x80;  // layer-side private data is stored for this object (any type)

struct Wrapped {
    uint64_t real[2];     // the real handle on A, on B (bit pattern; 0 if absent)
    uint32_t magic_type;  // kWrapMagic | WrapType, checked on every unwrap
    uint8_t mask;         // bit0 = exists on A, bit1 = exists on B
    uint8_t flags;        // kFlag*
    uint16_t reserved;    // per type (below): images, views, framebuffers kResPresent + an image's format; fences, semaphores sync state; query pools their type
    union {
        void* ext;  // per-object hand-written state (see wrapped_ext_free)
        uint64_t ext_pad;
    };
};
static_assert(sizeof(Wrapped) == 32, "Wrapped must be 32 bytes");

// Wrapped::reserved (flags is full) means something different per handle type, and each meaning has its own bits:
//   VkImage        bit 0 kResPresent, bits 1-15 the image's VkFormat (kResFormatShift; 0 = unknown, and formats above 0x7FFF,
//                  the extension formats, are unknown); written once before the wrapper is handed out (vkCreateImage,
//                  vkGetSwapchainImagesKHR with the swapchain's format). wr_image_format / wr_set_image_format (state.h).
//   VkImageView, VkFramebuffer  bit 0 kResPresent only (inherit_upload_flag at creation).
//   VkFence, VkSemaphore        the sync state bits of syncstate.h (wr_bits / wr_store; changed at run time).
//   VkQueryPool    afr_results.cpp's pool type (kPoolTimestamp).
// kResPresent: a presentation image (a swapchain image), a view of one, or a framebuffer with one as an attachment. In mirror mode B
// has no swapchain, so every command naming such an object is dropped on B by design: those drops are counted apart
// (drop_present_image / drop_present_scope, MIRROR_LOG_FORMAT.md). present_obj reads the bit only on the three types that carry it
// (before 2026-11-20 it read bit 0 of any type: an image with an odd VkFormat number, a fence armed on A, a semaphore pending on A
// or a timestamp query pool counted as a presentation object, and a swapchain image's format read back as 1, R4G4_UNORM_PACK8).
inline constexpr uint16_t kResPresent = 1;
inline constexpr uint16_t kResFormatShift = 1;
inline bool present_type(const Wrapped* w) {
    return w->magic_type == WrapTraits<VkImage>::kMagic || w->magic_type == WrapTraits<VkImageView>::kMagic || w->magic_type == WrapTraits<VkFramebuffer>::kMagic;
}
inline bool present_obj(const Wrapped* w) { return w && present_type(w) && (w->reserved & kResPresent) != 0; }
// An image's VkFormat in Wrapped::reserved bits 1-15: kResPresent in bit 0 is kept. Formats above 0x7FFF are stored as 0 (unknown).
inline void wr_set_image_format(Wrapped* w, VkFormat f) {
    const uint16_t fmt = static_cast<uint32_t>(f) <= 0x7FFFu ? static_cast<uint16_t>(static_cast<uint32_t>(f) << kResFormatShift) : uint16_t{0};
    uint16_t cur = __atomic_load_n(&w->reserved, __ATOMIC_ACQUIRE);
    while (!__atomic_compare_exchange_n(&w->reserved, &cur, static_cast<uint16_t>((cur & kResPresent) | fmt), false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
    }
}
inline VkFormat wr_image_format(const Wrapped* w) {
    if (!w || w->magic_type != WrapTraits<VkImage>::kMagic) return VK_FORMAT_UNDEFINED;
    return static_cast<VkFormat>(__atomic_load_n(&w->reserved, __ATOMIC_ACQUIRE) >> kResFormatShift);
}

// Wrapped::flags gains bits after the wrapper is published (memory binds, private data, views) while other threads read it, so
// every access is atomic. Relaxed: what a flag guards (Wrapped::ext) is ordered by the application's own synchronisation between
// the call that set it and the use (a bind before the command buffer that uses the buffer is recorded).
inline uint8_t wflags(const Wrapped* w) { return __atomic_load_n(&w->flags, __ATOMIC_RELAXED); }
inline void wflags_or(Wrapped* w, uint8_t f) { (void)__atomic_fetch_or(&w->flags, f, __ATOMIC_RELAXED); }

template <class H>
inline uint64_t handle_bits(H h) {
    if constexpr (std::is_pointer_v<H>) return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(h));
    else return static_cast<uint64_t>(h);
}
template <class H>
inline H handle_from(uint64_t v) {
    if constexpr (std::is_pointer_v<H>) return reinterpret_cast<H>(static_cast<uintptr_t>(v));
    else return static_cast<H>(v);
}

template <class H>
inline constexpr uint32_t wrap_magic() {
    return WrapTraits<H>::kMagic;
}

// Hook (hand-written): frees Wrapped::ext when a wrapper is released. Only called when ext != nullptr.
void wrapped_ext_free(Wrapped* w);
// Hook (hand-written): drops the layer-side private data of a wrapper being released. Only called when
// kFlagPrivData is set.
void wrapped_priv_free(Wrapped* w);
// Hook (hand-written, dep.cpp): the dependency recon forgets a wrapper being released. Only called when kFlagDep is set.
void wrapped_dep_free(Wrapped* w);
// Hook (hand-written, afr_bufreg.cpp): a VkBuffer with kFlagDep is about to be destroyed (before the real handles go): waits until no
// dependency audit copy uses it (review F7). Called by the generated vkDestroyBuffer.
void wrapped_dep_destroy_pre(Wrapped* w);

// Process-wide: device B has been given up on (WDB_B_FAIL=degrade). New objects are created on A only
// (UnwrapCtx::in_mask starts without kMaskB), so every later command that names them is dropped on B.
inline std::atomic<bool> g_b_degraded{false};
// Of the drops: commands not replayed on B because B was not recording them (b_not_active) or went out of use while they were
// recorded (b_out_of_use) AFTER the degrade: expected once B is given up on. MIRROR_STATS drops_after_degrade= (appended);
// drops_unexpected leaves them out (mirror_drop_logic.h).
inline std::atomic<uint64_t> g_drops_after_degrade{0};

// Wrappers come from a per-WrapType slab (src/layer/mirror/slab.h): no heap allocation once the pool is warm, and
// an exact per-type live count for the leak report. The cmd id of a wrapper's type is its magic's low half.
namespace detail {
inline SlabPool<Wrapped, 2048> g_wrapped_slab[kWrapTypeCount + 1];
}
inline size_t wrapped_live(WrapType t) { return detail::g_wrapped_slab[static_cast<size_t>(t)].live(); }
inline size_t wrapped_chunks(WrapType t) { return detail::g_wrapped_slab[static_cast<size_t>(t)].chunks(); }

// Allocates a wrapper from the slab. nullptr on out of memory.
template <class H>
inline H new_wrapped(uint64_t a, uint64_t b, uint8_t mask) {
    Wrapped* w = detail::g_wrapped_slab[static_cast<size_t>(WrapTraits<H>::kType)].alloc();
    if (!w) return H{};
    w->real[0] = a;
    w->real[1] = b;
    w->magic_type = wrap_magic<H>();
    w->mask = mask;
    return handle_from<H>(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(w)));
}

inline Wrapped* as_wrapped(uint64_t bits) { return reinterpret_cast<Wrapped*>(static_cast<uintptr_t>(bits)); }
template <class H>
inline Wrapped* as_wrapped(H h) {
    return as_wrapped(handle_bits(h));
}

inline void release_wrapped(Wrapped* w) {
    if (!w) return;
    const uint32_t t = w->magic_type & 0xffffu;
    if ((w->magic_type & 0xffff0000u) != kWrapMagic || t == 0 || t > kWrapTypeCount) return;  // not ours: leave it
    if (w->ext) wrapped_ext_free(w);
    if (wflags(w) & kFlagPrivData) wrapped_priv_free(w);
    if (wflags(w) & kFlagDep) wrapped_dep_free(w);
    w->magic_type = 0;  // a use-after-destroy reads as a bad magic rather than a stale mask
    detail::g_wrapped_slab[t].release(w);
}

// A bad magic means the app passed something that is not one of our wrappers: log once, then drop.
inline void log_bad_magic(const char* cmd) {
    static std::atomic<bool> once{false};
    if (!once.exchange(true)) WDB_LOG_ERROR("MIRROR_BAD_MAGIC in=%s (handle is not a mirror wrapper of the expected type; dropping)", cmd ? cmd : "?");
}

// ---------------------------------------------------------------------------------------------
// Drop counters
// ---------------------------------------------------------------------------------------------
enum class DropReason : uint8_t {
    MissingOnB,       // an input object does not exist on B (command, or one array element)
    MissingOnA,       // same for A
    ScopeSuppressed,  // inside / closing a render scope whose opener was dropped on B
    SharedHostDst,    // destination buffer is host-shared; B must not write it
    BNotActive,       // the command buffer is not being recorded on B
    NoState,          // unknown device / queue / command buffer
    BadMagic,         // a handle was not a mirror wrapper of the right type
    PnextStrict,      // WDB_MIRROR_STRICT: unknown or not-allowed sType in a pNext chain
    OutOfMemory,      // arena allocation failed
    NoEntryPoint,     // the next layer / driver has no such entry point
    Unsupported,      // a struct variant the layer cannot mirror (e.g. a hidden descriptor type)
    BOutOfUse,        // device B is out of use (degraded / lost): the B half is skipped (invariant 22)
    kCount
};
inline constexpr size_t kDropReasonCount = static_cast<size_t>(DropReason::kCount);
inline constexpr const char* kDropReasonNames[kDropReasonCount] = {
    "missing_on_B",   "missing_on_A", "scope_suppressed", "shared_host_dst", "b_not_active",
    "no_state",       "bad_magic",    "pnext_strict",     "oom",             "no_entry_point",
    "unsupported",    "b_out_of_use"};

// Cell [command id from mirror_handles.h][reason]; zero-initialised, never reset. Ruling 30: every recording thread counts
// into its own table (split_counters.h), folded into the totals at vkEndCommandBuffer (drops_fold_thread), at thread exit
// and by every read, so drop_count / drop_total give the same totals a shared atomic gave.
using DropCounters = SplitCounters<static_cast<size_t>(kMirrorCmdCount) * kDropReasonCount, struct MirrorDropTag>;

inline void count_drop(uint32_t cmd_id, DropReason r) {
    DropCounters::add(cmd_id * static_cast<uint32_t>(kDropReasonCount) + static_cast<uint32_t>(r));
}
// The same, inlined: only in functions that are themselves out of line (b_gate_slow).
[[gnu::always_inline]] inline void count_drop_here(uint32_t cmd_id, DropReason r) {
    DropCounters::add_inline(cmd_id * static_cast<uint32_t>(kDropReasonCount) + static_cast<uint32_t>(r));
}
// The presentation subset of the MissingOnB / ScopeSuppressed drops above (counted in both tables: drops_total keeps its meaning).
// Image: dropped on B because an input missing there is a presentation object (kResPresent) and nothing else is missing;
// Scope: suppressed inside / closing a render scope whose opener was dropped for that reason.
enum class PresentDrop : uint8_t { Image, Scope, kCount };
inline constexpr size_t kPresentDropCount = static_cast<size_t>(PresentDrop::kCount);
using PresentDropCounters = SplitCounters<static_cast<size_t>(kMirrorCmdCount) * kPresentDropCount, struct MirrorPresentDropTag>;
inline void count_present_drop(uint32_t cmd_id, PresentDrop k) {
    PresentDropCounters::add(cmd_id * static_cast<uint32_t>(kPresentDropCount) + static_cast<uint32_t>(k));
}
[[gnu::always_inline]] inline void count_present_drop_here(uint32_t cmd_id, PresentDrop k) {
    PresentDropCounters::add_inline(cmd_id * static_cast<uint32_t>(kPresentDropCount) + static_cast<uint32_t>(k));
}
inline uint64_t present_drop_count(uint32_t cmd_id, PresentDrop k) {
    return PresentDropCounters::get(cmd_id * static_cast<uint32_t>(kPresentDropCount) + static_cast<uint32_t>(k));
}
inline uint64_t present_drop_total(PresentDrop k) {
    PresentDropCounters::fold_all();
    uint64_t n = 0;
    for (uint32_t i = 0; i < kMirrorCmdCount; ++i) n += PresentDropCounters::folded(i * static_cast<uint32_t>(kPresentDropCount) + static_cast<uint32_t>(k));
    return n;
}
inline void drops_fold_thread() {
    DropCounters::fold_thread();
    PresentDropCounters::fold_thread();
}
inline uint64_t drop_count(uint32_t cmd_id, DropReason r) {
    return DropCounters::get(cmd_id * static_cast<uint32_t>(kDropReasonCount) + static_cast<uint32_t>(r));
}
inline uint64_t drop_total(DropReason r) {
    DropCounters::fold_all();
    uint64_t n = 0;
    for (uint32_t i = 0; i < kMirrorCmdCount; ++i) n += DropCounters::folded(i * static_cast<uint32_t>(kDropReasonCount) + static_cast<uint32_t>(r));
    return n;
}

// ---------------------------------------------------------------------------------------------
// Arena
// ---------------------------------------------------------------------------------------------
// Replaceable block allocator (tests install a counting one to prove "no heap use once warm").
struct ArenaHooks {
    void* (*alloc)(size_t) = [](size_t n) -> void* { return std::malloc(n); };
    void (*release)(void*) = [](void* p) { std::free(p); };
};
inline ArenaHooks& arena_hooks() {
    static ArenaHooks h;
    return h;
}

// Bump allocator over a list of blocks. The first block is 64 KiB; further blocks double. Blocks are
// kept across rewinds, so after warm-up an allocation never reaches the heap. Not thread-safe: use
// thread_arena().
class Arena {
public:
    static constexpr size_t kFirstBlock = 64 * 1024;
    static constexpr size_t kMaxAlloc = SIZE_MAX / 4;  // larger requests fail (no Vulkan count gets near it)

    struct Mark {
        void* block;
        size_t used;
        size_t live;
    };

    Arena() = default;
    Arena(const Arena&) = delete;
    Arena& operator=(const Arena&) = delete;
    ~Arena() { release_all(); }

    // nullptr on out of memory. Memory is uninitialised and 16-byte aligned.
    void* alloc(size_t n) {
        if (n > kMaxAlloc) return nullptr;  // the rounding below (and kHeader + cap) would wrap: SIZE_MAX came back as 16 bytes
        n = (n + 15u) & ~static_cast<size_t>(15);
        if (n == 0) n = 16;
        if (!cur_) {
            if (head_) {
                cur_ = head_;
                cur_->used = 0;
            } else {
                cur_ = head_ = new_block(n > kFirstBlock ? n : kFirstBlock, nullptr);
                if (!cur_) return nullptr;
            }
        }
        while (cur_->used + n > cur_->cap) {
            Block* nx = cur_->next;
            if (nx && nx->cap >= n) {
                cur_ = nx;
                cur_->used = 0;
                continue;
            }
            size_t cap = cur_->cap * 2 > n ? cur_->cap * 2 : n;
            Block* nb = new_block(cap, nx);  // keeps the rest of the chain
            if (!nb) return nullptr;
            cur_->next = nb;
            cur_ = nb;
        }
        void* p = reinterpret_cast<char*>(cur_) + kHeader + cur_->used;
        cur_->used += n;
        live_ += n;
        if (live_ > hwm_) hwm_ = live_;
        return p;
    }

    template <class T>
    T* alloc_array(size_t n) {
        if (n > SIZE_MAX / sizeof(T)) return nullptr;
        return static_cast<T*>(alloc(n * sizeof(T)));
    }

    Mark mark() const { return Mark{cur_, cur_ ? cur_->used : 0, live_}; }
    void rewind(const Mark& m) {
        if (m.block) {
            cur_ = static_cast<Block*>(m.block);
            cur_->used = m.used;
        } else {
            cur_ = nullptr;  // the next alloc restarts at the first block
        }
        live_ = m.live;
    }

    size_t high_water() const { return hwm_; }  // peak bytes live at once (summed over blocks)
    size_t live() const { return live_; }
    size_t block_count() const {
        size_t n = 0;
        for (Block* b = head_; b; b = b->next) ++n;
        return n;
    }
    size_t capacity() const {
        size_t n = 0;
        for (Block* b = head_; b; b = b->next) n += b->cap;
        return n;
    }

    void release_all() {
        for (Block* b = head_; b;) {
            Block* nx = b->next;
            arena_hooks().release(b);
            b = nx;
        }
        head_ = cur_ = nullptr;
        live_ = 0;
    }

private:
    static constexpr size_t kHeader = 32;
    struct Block {
        Block* next;
        size_t cap;
        size_t used;
    };
    static_assert(sizeof(Block) <= kHeader);

    static Block* new_block(size_t cap, Block* next) {
        void* mem = arena_hooks().alloc(kHeader + cap);
        if (!mem) return nullptr;
        Block* b = static_cast<Block*>(mem);
        b->next = next;
        b->cap = cap;
        b->used = 0;
        return b;
    }

    Block* head_ = nullptr;
    Block* cur_ = nullptr;
    size_t live_ = 0;
    size_t hwm_ = 0;
};

inline Arena& thread_arena() {
    static thread_local Arena a;
    return a;
}

// Rewinds the thread's arena on scope exit; nests (inner scopes rewind to their own mark). A generated vkCmd* opens one only
// when its arguments are rebuilt in the arena (codegen ARENA_KINDS, ruling 30): a hook that allocates from the arena while
// called from any vkCmd* opens its own.
class ArenaScope {
public:
    ArenaScope() : a_(thread_arena()), m_(a_.mark()) {}
    ArenaScope(const ArenaScope&) = delete;
    ArenaScope& operator=(const ArenaScope&) = delete;
    ~ArenaScope() { a_.rewind(m_); }

private:
    Arena& a_;
    Arena::Mark m_;
};

// ---------------------------------------------------------------------------------------------
// Devices, queues and command buffers (hand-written hooks)
// ---------------------------------------------------------------------------------------------
namespace hetero {
struct HeteroDev;  // chaos exec (hetero_pair.h)
}
struct MirrorDevice {
    VkDevice dev[2];                        // real devices A and B
    const VkuDeviceDispatchTable* tab[2];  // next-layer dispatch tables for A and B
    const hetero::HeteroDev* hetero = nullptr;  // chaos exec: the mismatched pair's device state (MDev::hetero); null outside it
};

struct QueueRef {
    const MirrorDevice* md;
    VkQueue q[2];
};

enum class ScopeKind : uint8_t { Render, Conditional, Xfb, kCount };

// Per command buffer, keyed by A's VkCommandBuffer (the app's handle).
struct CbState {
    const MirrorDevice* dev;
    VkCommandBuffer cb[2];  // [0] == the app handle (A), [1] == B's
    bool b_active;          // B's command buffer is being recorded
    uint32_t suppress_depth;  // total dropped scope openers not yet closed
    uint32_t suppress[static_cast<size_t>(ScopeKind::kCount)];  // per ScopeKind
    uint32_t suppress_present[static_cast<size_t>(ScopeKind::kCount)];  // of those, openers dropped for a presentation object
    uint8_t afr;            // AFR: what was recorded into it (afr_logic.h kCbRender | kCbBoth | kCbBIncomplete | kCbXfer); 0 at begin
    // Stage 2b P3, the xfer variant (afr_logic.h; recorded by the generated code through xfer_cb, cmdbuf.cpp)
    uint8_t xrec;    // this recording records the xfer variant (decided at begin)
    uint8_t rdepth;  // render scopes open in A's recording (every mode; a render-pass-continue secondary starts at 1)
    uint8_t xs[2];   // afr::kX* per device
    uint8_t xdrop;   // bit d: an xfer-class command was dropped on device d (its variant ends partial, not ready)
    // Stage 2b P5, the dependency recon (WDB_AFR_REPORT): this recording's access log (a dep::DepLog, dep_track.h); null unless
    // the device has a tracker. Written by the recording thread only (dep_record.cpp), read under the tracker's lock at submit.
    dep::LogHead* dep;
    // Stage 2b P4 (afr_results_logic.h, afr_results.cpp; docs/stage2b/P4-results.md 3.1)
    uint32_t afr_why;        // afr::kWhy* bits noted by A's pass in every mode: why kCbBoth, and the informational kWhyQuery / kWhyRb
    afr::AfrCbRec* afr_rec;  // covered query uses, readback ranges, GPU reads, bound sets (results tracking only); owned, kept
                             // across resets (capacity: no heap once warm), deleted with the entry; null until first needed
    // Stage 2b P6 (afr_depsync.cpp, WDB_AFR_PROFILE): the layouts this recording leaves images in, in recording order (A's pass
    // only): a barrier on an image (key = the image's wrapper) or a legacy render pass instance (key = the framebuffer, aux = the
    // render pass; resolved at submit). Inline, so recording allocates nothing. dsync: notes are taken (decided at begin).
    struct DsyncNote {
        const void* key;
        const void* aux;
        uint32_t layout;  // VkImageLayout (barriers)
    };
    static constexpr uint32_t kDsyncNotes = 32;  // one per image (afr_depsync_logic.h add_layout_note merges an image's barrier notes)
    uint8_t dsync;
    uint8_t dsync_n;
    uint8_t dsync_overflow;  // more notes than kDsyncNotes: every tracked image's layout becomes unknown at submit
    DsyncNote dsync_note[kDsyncNotes];
    // Chaos exec (docs/CHAOS_EXEC.md 3.6.4): the A queue family of its command pool (UINT32_MAX: unknown); read by the generated
    // barrier rewrite under a mismatched pair only.
    uint32_t family_a;
    // Ruling 60 (WDB_AFR_BUFWRITE=both, afr_note_bufw*): kFlagPipeBufAny of the pipeline bound at the graphics [0] and compute [1]
    // bind points of A's recording; 0 at begin. Read by the draws and dispatches that follow.
    uint8_t bufw_pipe[2];
    // Review F3 (memory.cpp shw_*, gpu_written_logic.h): what decides which bytes of shadowed upload memory a draw or dispatch of A's
    // recording may write, in every mode: the bound pipeline's PipeRw (storage_rw.h; null: it writes no buffer) at the graphics [0]
    // and compute [1] bind points, the descriptor set bound at each set index (bit s of shw_setmask: shw_set[i][s] is one; the bits
    // are the truth, shw_set is not cleared at begin), and shw_dirty (a bind changed since a draw or dispatch last looked). 0 at begin.
    static constexpr uint32_t kShwSets = 32;
    const void* shw_pipe[2];
    const Wrapped* shw_set[2][kShwSets];
    uint32_t shw_setmask[2];
    uint8_t shw_dirty[2];
    // The hand-written layer may append more state after these fields.
};

// Stage 2b P6 record hooks (afr_depsync.cpp), called by the generated vkCmd* on A's pass when CbState::dsync is set.
void dsync_rec_barriers(CbState* st, uint32_t n, const VkImageMemoryBarrier* ib);
void dsync_rec_dep_info(CbState* st, uint32_t n, const VkDependencyInfo* di);
void dsync_rec_render_pass(CbState* st, const VkRenderPassBeginInfo* bi);
void dsync_rec_execute(CbState* st, uint32_t n, const VkCommandBuffer* cbs);  // the secondaries' notes, in order

// Hand-written: nullptr when unknown.
CbState* cb_state(VkCommandBuffer a);
// Hook (hand-written, sync.cpp): B is out of use (degraded / lost) and may still be executing work it was given before, so `e`
// (a destroy of a B handle) is queued until B is proven idle: returns true. False: B is in use or idle, destroy on B now
// (invariant 22).
bool b_defer_destroy(const MirrorDevice* md, const Deferred& e);
// Hook (hand-written, sync.cpp): B of this device takes part in new work (MDev::b_usable).
bool b_in_use(const MirrorDevice* md);
struct UnwrapCtx;
// Chaos exec (docs/CHAOS_EXEC.md 3.6.4, 3.8.1): hooks the generated code calls only when c.md->hetero / md->hetero is set.
// hetero_hooks.cpp: queue family values for B (special values unchanged; an unmapped family becomes IGNORED, counted), barrier
// ownership rewrite, B's pipeline create flags. state.cpp: a B failure in a generated create / action degrades B (true) or, without
// hetero, does nothing (false).
uint32_t hetero_map_family(const UnwrapCtx& c, uint32_t a_family);
void hetero_barrier(const UnwrapCtx& c, uint32_t* src, uint32_t* dst, VkImageLayout* old_layout, const VkImageLayout* new_layout);
void hetero_pipeline_flags(UnwrapCtx& c, VkGraphicsPipelineCreateInfo* o);
void hetero_pipeline_flags(UnwrapCtx& c, VkComputePipelineCreateInfo* o);
void hetero_pipeline_cache(UnwrapCtx& c, VkPipelineCacheCreateInfo* o);  // A's cache blob never goes to B (VI1)
void hetero_stage(UnwrapCtx& c, VkPipelineShaderStageCreateInfo* o);      // A's subgroup size on B (3.3.5)
bool hetero_b_failed(const MirrorDevice* md, uint32_t cmd_id, VkResult rb, bool create);
// Hook (hand-written, sync.cpp): a call into B made while B is out of use; counted (MIRROR_STATS b_calls_after_degrade, one WARN).
// The sanctioned ones (deferred destroys, the idle probe, the teardown drain) read MirrorDevice::tab directly and are not counted.
void note_b_call(const MirrorDevice* md);

// Invariant 22: once B is out of use nothing but the sanctioned calls reaches it. Every other B call fetches its entry point
// through dtab(), which counts a call that slipped through; b_live() is the gate. One relaxed load while no device has degraded.
// A call whose gate passed while B was still in use is in flight, not a leak, even when another thread degrades B before it is
// made; so are a create's rollback and a B wait slice already under way. Those run inside a BSanctioned scope (per thread, so
// one thread's sanctioned call never hides another thread's stray one) and are not counted. A missing gate still is: the
// scope is only ever opened after a gate passed.
inline thread_local uint32_t t_b_sanctioned = 0;
class BSanctioned {
public:
    explicit BSanctioned(bool on = true) : on_(on) {
        if (on_) ++t_b_sanctioned;
    }
    ~BSanctioned() {
        if (on_) --t_b_sanctioned;
    }
    BSanctioned(const BSanctioned&) = delete;
    BSanctioned& operator=(const BSanctioned&) = delete;

private:
    bool on_;
};
// g_b_degraded is stored before the device's B state (state.cpp b_failed), so a relaxed load that still reads false belongs to
// a decision made before the degrade (in flight); once it reads true, b_in_use() re-checks the B state with an acquire load.
inline void b_call(const MirrorDevice* md) {
    if (g_b_degraded.load(std::memory_order_relaxed) && t_b_sanctioned == 0) note_b_call(md);
}
inline const VkuDeviceDispatchTable* dtab(const MirrorDevice* md, uint32_t d) {
    if (d == 1) b_call(md);
    return md->tab[d];
}
inline bool b_live(const MirrorDevice* md) { return !g_b_degraded.load(std::memory_order_relaxed) || b_in_use(md); }
const MirrorDevice* mirror_device(VkDevice a);
bool mirror_queue(VkQueue a, QueueRef* out);

// What a vkCmd* does around a scope (generated per command; see codegen/mirror_overrides.txt).
enum class ScopeRole : uint8_t { None, Open, Close };
struct CmdScope {
    ScopeRole role;
    ScopeKind kind;
    bool inside_only;  // renderpass="inside" and not state-only: dropped on B while a render scope is suppressed
};

// AFR (docs/AFR.md 5.1): what device A's pass records into a command buffer (afr_logic.h kCb*). Noted in every mode: one
// byte OR, read only by the submit routing of an AFR device.
inline void afr_note(CbState* st, uint8_t f) { st->afr = static_cast<uint8_t>(st->afr | f); }

// ---- Stage 2b P4: why a command buffer runs on both devices, and the results it carries (docs/stage2b/P4-results.md 3) ----
// Some device has results tracking on (afr_results.cpp, set at device creation, never cleared). While it is false (mirror mode,
// exec=both, WDB_AFR_RESULTS=off, no AFR at all) every hook below notes exactly Stage 2a's kCbBoth plus an informational why bit.
inline std::atomic<bool> g_afr_results{false};
inline bool afr_results_on() { return g_afr_results.load(std::memory_order_relaxed); }
// Stage 2b P10: some device copies the bytes A's transfers read from CPU-written readback-class memory to B at submit
// (memory.cpp; set at device creation when WDB_CACHED_SRC=auto and B executes work, never cleared).
inline std::atomic<bool> g_cached_src{false};
// Review F3: some device of the process shadows upload memory (memory.cpp shadow set-up): transfers into upload-class buffers then go
// to the readback hooks too, which list their exact bytes (afr_results.cpp rb_note -> shw_xfer).
inline std::atomic<bool> g_shw_on{false};
void shw_merge_secondary(CbState* st, const CbState* sec);
// Hand-written (afr_results.cpp): the first command that set a why bit (AFR_BOTH_REASON cmd=); results tracking on only.
void afr_why_first(uint32_t why, uint32_t cmd_id);
// A reason to run on both devices (afr_results_logic.h kWhy*), noted in A's pass.
inline void afr_note_both(CbState* st, uint32_t why, uint32_t cmd_id = 0) {
    afr_note(st, afr::kCbBoth);
    st->afr_why |= why;
    if (cmd_id && afr_results_on()) afr_why_first(why, cmd_id);
}
// Hand-written (afr_results.cpp), called only while afr_results_on(): a command on a query pool (op Write: a timestamp).
void afr_query_slow(CbState* st, VkQueryPool pool, uint32_t first, uint32_t count, afr::QueryOp op, VkQueryResultFlags flags, uint32_t cmd_id);
// Codegen afr_query: vkCmdBeginQuery*, vkCmdEndQuery*, vkCmdResetQueryPool, vkCmdCopyQueryPoolResults.
inline void afr_note_query(CbState* st, VkQueryPool pool, uint32_t first, uint32_t count, afr::QueryOp op, VkQueryResultFlags flags, uint32_t cmd_id) {
    if (!afr_results_on()) return afr_note_both(st, afr::kWhyQueryOther);
    afr_query_slow(st, pool, first, count, op, flags, cmd_id);
}
// Codegen both_timestamp: vkCmdWriteTimestamp*. Covered (one query, op Write) only under WDB_AFR_TS=raw, else kWhyTimestamp.
inline void afr_note_timestamp(CbState* st, VkQueryPool pool, uint32_t query, uint32_t cmd_id) {
    if (!afr_results_on()) return afr_note_both(st, afr::kWhyTimestamp);
    afr_query_slow(st, pool, query, 1, afr::QueryOp::Write, 0, cmd_id);
}
// Readback writes (codegen shared_host): a transfer into a buffer the CPU reads back (kFlagHostRead). Stage 2a: kCbBoth. With
// results tracking the afr_rb_* hooks (afr_results.cpp) record its exact bytes, or note why they cannot (rb_unpaired, ...).
inline bool afr_rb_wanted(CbState* st, VkBuffer dst, uint32_t cmd_id) {
    if (!dst) return false;
    const uint8_t fl = wflags(as_wrapped(dst));
    if ((fl & kFlagHostRead) == 0) return (fl & kFlagUploadClass) && g_shw_on.load(std::memory_order_relaxed);  // review F3: rb_note -> shw_xfer
    if (afr_results_on() || g_cached_src.load(std::memory_order_relaxed)) return true;  // rb_note notes kWhyRbUnpaired without results
    afr_note_both(st, afr::kWhyRbUnpaired, cmd_id);
    return false;
}
void afr_rb_copy(CbState* st, VkBuffer dst, uint32_t n, const VkBufferCopy* r, uint32_t cmd_id);
void afr_rb_copy2(CbState* st, const VkCopyBufferInfo2* info, uint32_t cmd_id);
void afr_rb_image(CbState* st, VkImage src, VkBuffer dst, uint32_t n, const VkBufferImageCopy* r, uint32_t cmd_id);
void afr_rb_image2(CbState* st, const VkCopyImageToBufferInfo2* info, uint32_t cmd_id);
void afr_rb_query(CbState* st, VkQueryPool pool, uint32_t first, uint32_t count, VkBuffer dst, VkDeviceSize off, VkDeviceSize stride,
                  VkQueryResultFlags flags, uint32_t cmd_id);
void afr_rb_fill(CbState* st, VkBuffer dst, VkDeviceSize off, VkDeviceSize size, uint32_t cmd_id);
void afr_rb_update(CbState* st, VkBuffer dst, VkDeviceSize off, VkDeviceSize size, uint32_t cmd_id);
void afr_rb_marker(CbState* st, VkBuffer dst, VkDeviceSize off, uint32_t cmd_id);
// GPU reads of readback memory by A (critique 8; codegen afr_read): transfer sources, vertex / index / indirect buffers.
void afr_read_slow(CbState* st, VkBuffer buf);
inline void afr_note_read(CbState* st, VkBuffer buf) {
    if (afr_results_on() && buf && (wflags(as_wrapped(buf)) & kFlagHostRead)) afr_read_slow(st, buf);
}
inline void afr_note_reads(CbState* st, const VkBuffer* bufs, uint32_t n) {
    if (!afr_results_on() || !bufs) return;
    for (uint32_t i = 0; i < n; ++i) afr_note_read(st, bufs[i]);
}
// Descriptor sets bound (codegen bound_sets; critique 7): remembered and re-tested at submit; a set that names readback memory
// in a storage descriptor (kFlagHostRead on a set wrapper) makes the command buffer run on both devices (kWhyRbStorage).
void afr_sets_slow(CbState* st, const VkDescriptorSet* sets, uint32_t n, uint32_t cmd_id);
inline void afr_note_sets(CbState* st, const VkDescriptorSet* sets, uint32_t n, uint32_t cmd_id) {
    if (afr_results_on() && sets && n) afr_sets_slow(st, sets, n, cmd_id);
}

// ---- Stage 2b P10 (DECISIONS addendum 2, ruling 27): CPU-written cached memory reaches B ---------------------------------
// g_cached_src (above): while false every hook below costs one relaxed load.
// Codegen (mirror.py CSRC_ARGS): vkCmdCopyBuffer*, vkCmdCopyBufferToImage* in A's pass, the source in kFlagHostRead memory.
inline bool csrc_wanted(VkBuffer src) {
    return g_cached_src.load(std::memory_order_relaxed) && src && (wflags(as_wrapped(src)) & kFlagHostRead) != 0;
}
void csrc_copy(CbState* st, VkBuffer src, uint32_t n, const VkBufferCopy* r);
void csrc_copy2(CbState* st, const VkCopyBufferInfo2* info);
void csrc_image(CbState* st, VkBuffer src, VkImage dst, uint32_t n, const VkBufferImageCopy* r);
void csrc_image2(CbState* st, const VkCopyBufferToImageInfo2* info);
// vkCmdExecuteCommands: the primary lists its secondaries' ranges.
void csrc_merge_secondary(CbState* st, const CbState* sec);

// B-side gate for a vkCmd*: false => skip B (already counted; B's recording is then incomplete).
// b_gate_slow is the whole decision; b_gate's fast test (B recording, nothing degraded, no suppressed scope) is the common
// answer and is always inlined (ruling 30: GCC declined to inline the whole function). With suppress_depth 0 every
// suppress[k] is 0, so the slow path would answer true too.
[[gnu::noinline]] inline bool b_gate_slow(CbState* st, uint32_t cmd_id, const CmdScope& s) {
    if (!st->b_active) {
        count_drop_here(cmd_id, DropReason::BNotActive);
        if (g_b_degraded.load(std::memory_order_relaxed)) g_drops_after_degrade.fetch_add(1, std::memory_order_relaxed);
        afr_note(st, afr::kCbBIncomplete);
        return false;
    }
    if (!b_live(st->dev)) {  // B went out of use while this command buffer was being recorded: it will never be submitted there
        st->b_active = false;
        count_drop_here(cmd_id, DropReason::BOutOfUse);
        if (g_b_degraded.load(std::memory_order_relaxed)) g_drops_after_degrade.fetch_add(1, std::memory_order_relaxed);
        afr_note(st, afr::kCbBIncomplete);
        return false;
    }
    const size_t k = static_cast<size_t>(s.kind);
    if (s.role == ScopeRole::Close) {
        if (st->suppress[k] > 0) {
            // The closer is the presentation scope's when every open suppressed scope of its kind is one (present_scope_drop).
            if (present_scope_drop(st->suppress[k], st->suppress_present[k])) {
                --st->suppress_present[k];
                count_present_drop_here(cmd_id, PresentDrop::Scope);
            }
            --st->suppress[k];
            --st->suppress_depth;
            count_drop_here(cmd_id, DropReason::ScopeSuppressed);
            afr_note(st, afr::kCbBIncomplete);
            return false;
        }
        return true;
    }
    if (st->suppress_depth > 0 && st->suppress[static_cast<size_t>(ScopeKind::Render)] > 0 && s.inside_only) {
        constexpr size_t r = static_cast<size_t>(ScopeKind::Render);
        if (present_scope_drop(st->suppress[r], st->suppress_present[r])) count_present_drop_here(cmd_id, PresentDrop::Scope);
        count_drop_here(cmd_id, DropReason::ScopeSuppressed);
        afr_note(st, afr::kCbBIncomplete);
        return false;
    }
    return true;
}
[[gnu::always_inline]] inline bool b_gate(CbState* st, uint32_t cmd_id, const CmdScope& s) {
    if (st->b_active && st->suppress_depth == 0 && !g_b_degraded.load(std::memory_order_relaxed)) return true;
    return b_gate_slow(st, cmd_id, s);
}

// The command was dropped on B because an input is missing there: an opener starts a suppressed scope. `present`: only
// presentation objects were missing (present_only): counted apart too, and so is what the scope it opens suppresses.
inline void b_dropped_missing(CbState* st, uint32_t cmd_id, const CmdScope& s, bool present = false) {
    count_drop(cmd_id, DropReason::MissingOnB);
    if (present) count_present_drop(cmd_id, PresentDrop::Image);
    afr_note(st, afr::kCbBIncomplete);
    if (s.role == ScopeRole::Open) {
        ++st->suppress[static_cast<size_t>(s.kind)];
        if (present) ++st->suppress_present[static_cast<size_t>(s.kind)];
        ++st->suppress_depth;
    }
}

// ---- Stage 2b P3: the xfer variant (docs/AFR.md; afr_logic.h kX*) ---------------------------------------
// Whether a command of the xfer class goes into the variant of this recording: `always` for xfer_always commands (legacy
// render-pass instances, queries, labels), otherwise only outside a render scope (judged by A's scope state before the command).
inline bool xfer_on(const CbState* st, bool always) { return st->xrec && (always || st->rdepth == 0); }
// A's pass, an `xfer` command outside a render scope: the command buffer carries xfer-class work (every mode).
inline void afr_note_xfer(CbState* st) {
    if (st->rdepth == 0) afr_note(st, afr::kCbXfer);
}
// An xfer-class command dropped on device d (an input missing there, no entry point): its variant ends partial.
inline void xfer_drop(CbState* st, uint32_t d) {
    if (st->xs[d] != afr::kXOff) st->xdrop = static_cast<uint8_t>(st->xdrop | (1u << d));
}
// A's pass of a render-scope opener / closer, after the real call: one byte, needed by afr_note_xfer in every mode.
inline void xfer_scope(CbState* st, const CmdScope& s) {
    if (s.kind != ScopeKind::Render) return;
    if (s.role == ScopeRole::Open) {
        if (st->rdepth < 255) ++st->rdepth;
    } else if (s.role == ScopeRole::Close) {
        if (st->rdepth > 0) --st->rdepth;
    }
}
// Hand-written (cmdbuf.cpp): device d's xfer command buffer for this recording, allocated and begun on first use; null when
// the variant is off or bad for d (nothing to record). Counts the command. B: called inside the caller's BSanctioned scope.
VkCommandBuffer xfer_cb(CbState* st, uint32_t d);
// Hand-written (cmdbuf.cpp): vkCmdExecuteCommands into device d's variant: the secondaries' variants (`app_cbs` are the
// application's handles). A secondary without a usable variant makes the primary's variant bad.
void xfer_exec_secondaries(CbState* st, uint32_t d, const VkCommandBuffer* app_cbs, uint32_t n);

// ---------------------------------------------------------------------------------------------
// Unwrap context and helpers
// ---------------------------------------------------------------------------------------------
struct UnwrapCtx {
    const char* cmd = "?";   // command name, for logs
    uint32_t cmd_id = 0;     // MirrorCmdId
    uint8_t in_mask = g_b_degraded.load(std::memory_order_relaxed) ? kMaskA : kMaskBoth;  // AND of the mask of every wrapper seen (create: where the object may be made; B only while not degraded)
    bool missing = false;    // an input object does not exist on the device being built for
    // Why B lacks an input (unwrap for device B only): a presentation object (kResPresent) / anything else. present_only().
    bool miss_present = false, miss_other = false;
    VkResult err = VK_SUCCESS;  // set on bad magic / strict pNext failure / out of memory: drop on both devices
    DropReason err_reason = DropReason::BadMagic;
    bool filter_ok = false;  // nested struct arrays may drop elements that are missing (non-create commands)
    // Context the hand-written helpers need (vkCmdPushDescriptorSet*, vkBeginCommandBuffer inheritance):
    bool ignore_dst_set = false;       // VkWriteDescriptorSet::dstSet is ignored (push descriptors)
    // Storage-descriptor writability (WP11b): where a written descriptor's binding lives when there is no dstSet to ask.
    const Wrapped* push_layout = nullptr;  // push descriptors: the VkPipelineLayout wrapper (checked by magic before use)
    uint32_t push_set = 0;                 // push descriptors: the set number in push_layout
    CbState* push_st = nullptr;            // push descriptors: the command buffer (review F3: a writable push is a write of that recording)
    const Wrapped* tmpl_set = nullptr;     // vkUpdateDescriptorSetWithTemplate: the VkDescriptorSet wrapper
    // Stage 2b P4 (storage_elems_check): a pushed storage descriptor names readback memory (kFlagHostRead), results tracking on.
    mutable bool hostread_storage = false;
    bool render_pass_continue = false;  // VkCommandBufferInheritanceInfo renderPass/framebuffer are valid
    // WDB_VERIFY hook: while building for device B, this wrapper is replaced by redirect_real.
    const Wrapped* redirect_from = nullptr;
    uint64_t redirect_real = 0;
    // Chaos exec (docs/CHAOS_EXEC.md 3.6.4): the device being built for (md->hetero only for a mismatched pair) and, for a recorded
    // command, the A family of the command buffer's pool. Set by every generated command.
    const MirrorDevice* md = nullptr;
    uint32_t cb_family = UINT32_MAX;

    UnwrapCtx(const char* c, uint32_t id) : cmd(c), cmd_id(id) {}

    void fail(VkResult r, DropReason why) {
        if (err == VK_SUCCESS) {
            err = r;
            err_reason = why;
        }
    }
    void set_bad() {
        log_bad_magic(cmd);
        fail(VK_ERROR_UNKNOWN, DropReason::BadMagic);
    }
    void set_oom() { fail(VK_ERROR_OUT_OF_HOST_MEMORY, DropReason::OutOfMemory); }
    bool ok() const { return err == VK_SUCCESS; }

    template <class T>
    T* alloc(size_t n) {
        T* p = thread_arena().alloc_array<T>(n);
        if (!p) set_oom();
        return p;
    }
    void* alloc_bytes(size_t n) {
        void* p = thread_arena().alloc(n);
        if (!p) set_oom();
        return p;
    }
};

// B's half was dropped because only presentation objects are missing there (mirror_drop_logic.h present_only_drop).
inline bool present_only(const UnwrapCtx& c) { return present_only_drop(c.miss_present, c.miss_other); }
// A non-command (create, update, bind) dropped on device d because an input is missing there.
inline void count_missing(const UnwrapCtx& c, uint32_t cmd_id, uint32_t d) {
    count_drop(cmd_id, d == 0 ? DropReason::MissingOnA : DropReason::MissingOnB);
    if (d == 1 && present_only(c)) count_present_drop(cmd_id, PresentDrop::Image);
}

// Real handle for device d. Null -> null. A missing object sets c.missing; a bad magic sets c.err.
template <class H>
inline H unwrap_h(H h, uint32_t d, UnwrapCtx& c) {
    if (!h) return H{};
    Wrapped* w = as_wrapped(h);
    if (w->magic_type != wrap_magic<H>()) {
        c.set_bad();
        return H{};
    }
    c.in_mask = static_cast<uint8_t>(c.in_mask & w->mask);
    if (d == 1 && c.redirect_from == w) return handle_from<H>(c.redirect_real);
    if (((static_cast<uint32_t>(w->mask) >> d) & 1u) == 0) {
        c.missing = true;
        if (d == 1) (present_obj(w) ? c.miss_present : c.miss_other) = true;
        return H{};
    }
    return handle_from<H>(w->real[d]);
}

// Array of wrapped handles -> arena array of real handles. A missing element marks the whole array
// missing (positional arrays cannot be filtered).
template <class H>
inline const H* unwrap_harr(const H* in, uint32_t n, uint32_t d, UnwrapCtx& c) {
    if (!in || n == 0) return in;
    H* out = c.alloc<H>(n);
    if (!out) return nullptr;
    for (uint32_t i = 0; i < n; ++i) out[i] = unwrap_h(in[i], d, c);
    return out;
}

// A's VkCommandBuffer -> device d's. d == 0 is the identity.
inline VkCommandBuffer unwrap_cb(VkCommandBuffer a, uint32_t d, UnwrapCtx& c) {
    if (!a || d == 0) return a;
    CbState* s = cb_state(a);
    if (!s) {
        c.fail(VK_ERROR_UNKNOWN, DropReason::NoState);
        return VK_NULL_HANDLE;
    }
    c.in_mask = static_cast<uint8_t>(c.in_mask & (s->b_active ? kMaskBoth : kMaskA));
    if (!s->b_active) {
        c.missing = true;
        c.miss_other = true;
        return VK_NULL_HANDLE;
    }
    return s->cb[1];
}

// Array of VkCommandBuffer (vkCmdExecuteCommands): for B, secondaries that are not active on B are
// filtered out (counted). *n is updated; zero left marks the command missing.
inline const VkCommandBuffer* unwrap_cbarr(const VkCommandBuffer* in, uint32_t* n, uint32_t d, UnwrapCtx& c) {
    if (!in || *n == 0 || d == 0) return in;
    VkCommandBuffer* out = c.alloc<VkCommandBuffer>(*n);
    if (!out) return nullptr;
    uint32_t k = 0;
    for (uint32_t i = 0; i < *n; ++i) {
        CbState* s = cb_state(in[i]);
        if (s && s->b_active) out[k++] = s->cb[1];
        else count_drop(c.cmd_id, s ? DropReason::MissingOnB : DropReason::NoState);
        c.miss_other = c.miss_other || !(s && s->b_active);
    }
    if (k == 0) c.missing = true;
    *n = k;
    return out;
}

// Worse VkResult of two: an error beats a non-success code beats VK_SUCCESS; a wins ties.
inline VkResult worse(VkResult a, VkResult b) {
    if (a < 0) return a;
    if (b < 0) return b;
    return a != VK_SUCCESS ? a : b;
}

// ---------------------------------------------------------------------------------------------
// Shared-host destination drop (B-drop of writes into host-shared memory)
// ---------------------------------------------------------------------------------------------
// True when B must not execute a command that writes `wrapped` (a Wrapped VkBuffer): the buffer is
// backed by memory both devices would write into the same host-visible bytes.
inline bool b_drop_shared_host(VkBuffer wrapped) {
    if (!wrapped) return false;
    const Wrapped* w = as_wrapped(wrapped);
    return w->magic_type == wrap_magic<VkBuffer>() && (wflags(w) & kFlagSharedHost) != 0;
}

// ---- Ruling 60 (docs/AFR.md 5.4): GPU buffer writes the owner route would not replicate run on both devices ----------------
// Set at device creation when AFR is on with exec=owner and WDB_AFR_BUFWRITE=both (the default); never cleared. While false
// every hook below costs one relaxed load (mirror mode, exec=both, WDB_AFR_BUFWRITE=owner).
inline std::atomic<bool> g_afr_bufw{false};
inline bool afr_bufw_on() { return g_afr_bufw.load(std::memory_order_relaxed); }
// Codegen `afr bufw_bind` (vkCmdBindPipeline): what the bound pipeline may write. Other bind points (ray tracing, hidden) note nothing.
// Review F3: what a pipeline may write through storage buffer bindings or device addresses (its PipeRw), null when nothing. A pipeline
// marked unreflected without one (out of memory at its creation) writes everything (shw_pipe_all, memory.cpp).
const void* shw_pipe_all();
inline const void* shw_pipe_rw(VkPipeline p) {
    if (!p) return nullptr;
    const Wrapped* w = as_wrapped(p);
    if (w->magic_type != wrap_magic<VkPipeline>()) return nullptr;
    if (w->ext) return w->ext;
    return (wflags(w) & kFlagPipeNoReflect) ? shw_pipe_all() : nullptr;
}
inline void afr_bufw_bind(CbState* st, VkPipelineBindPoint bp, VkPipeline p) {
    const uint32_t i = bp == VK_PIPELINE_BIND_POINT_GRAPHICS ? 0u : bp == VK_PIPELINE_BIND_POINT_COMPUTE ? 1u : 2u;
    if (i < 2) {  // review F3, every mode
        st->shw_pipe[i] = shw_pipe_rw(p);
        st->shw_dirty[i] = 1;
    }
    if (!afr_bufw_on()) return;
    if (i < 2) st->bufw_pipe[i] = p ? static_cast<uint8_t>(wflags(as_wrapped(p)) & kFlagPipeBufAny) : 0;
}
// Review F3 (codegen bound_sets, vkCmdBindDescriptorSets*): the sets bound at bind point i from set index `first`, remembered at
// their index whatever they hold now: an update-after-bind set may receive upload-class storage descriptors after the bind and
// before the submit, when its descriptors are resolved (memory.cpp shw_resolve; a set without any costs one load there).
inline void shw_bind_sets(CbState* st, uint32_t i, uint32_t first, const VkDescriptorSet* s, uint32_t n) {
    if (i > 1) return;
    for (uint32_t k = 0; s && k < n; ++k) {
        const uint32_t idx = first + k;
        if (idx >= CbState::kShwSets) break;
        const Wrapped* w = s[k] ? as_wrapped(s[k]) : nullptr;
        const uint32_t bit = 1u << idx;
        if (st->shw_set[i][idx] == w && ((st->shw_setmask[i] & bit) != 0) == (w != nullptr)) continue;
        st->shw_set[i][idx] = w;
        st->shw_setmask[i] = w ? (st->shw_setmask[i] | bit) : (st->shw_setmask[i] & ~bit);
        st->shw_dirty[i] = 1;
    }
}
inline void shw_bind_sets(CbState* st, VkPipelineBindPoint bp, uint32_t first, const VkDescriptorSet* s, uint32_t n) {
    shw_bind_sets(st, bp == VK_PIPELINE_BIND_POINT_GRAPHICS ? 0u : bp == VK_PIPELINE_BIND_POINT_COMPUTE ? 1u : 2u, first, s, n);
}
inline void shw_bind_sets2(CbState* st, const VkBindDescriptorSetsInfo* bi) {
    if (!bi) return;
    if (bi->stageFlags & VK_SHADER_STAGE_COMPUTE_BIT) shw_bind_sets(st, 1u, bi->firstSet, bi->pDescriptorSets, bi->descriptorSetCount);
    if (bi->stageFlags & VK_SHADER_STAGE_ALL_GRAPHICS) shw_bind_sets(st, 0u, bi->firstSet, bi->pDescriptorSets, bi->descriptorSetCount);
}
// Review F3: a draw or dispatch with a pipeline that may write: the (set, pipeline) pairs it may write through, and whether it
// stores through device addresses, go to the command buffer's list (memory.cpp).
void shw_work_slow(CbState* st, uint32_t i);
void afr_bufw_work_slow(CbState* st, uint8_t pipe_flags, uint32_t cmd_id);
// Codegen `afr bufw_draw` / `afr bufw_dispatch`: the work runs the bound pipeline (i = 0 graphics, 1 compute).
inline void afr_bufw_work(CbState* st, uint32_t i, uint32_t cmd_id) {
    if (st->shw_dirty[i] && st->shw_pipe[i]) shw_work_slow(st, i);  // review F3, every mode: one byte test per draw
    if (!afr_bufw_on()) return;
    if (const uint8_t pf = st->bufw_pipe[i]) afr_bufw_work_slow(st, pf, cmd_id);
}
void afr_bufw_xfer_slow(CbState* st, VkBuffer dst, uint32_t cmd_id);
// Codegen `afr bufw_dst` (vkCmdCopyImageToBuffer*, vkCmdCopyQueryPoolResults, vkCmdWriteBufferMarker*): a buffer the CPU does not
// read back (those are P4's, kFlagHostRead) written by a command the xfer variant leaves out or replays from a stale source.
// `afr bufw_xfb` (vkCmdBeginTransformFeedbackEXT): dst is null, the bound transform feedback buffers are written.
inline void afr_bufw_dst(CbState* st, VkBuffer dst, uint32_t cmd_id) {
    if (!afr_bufw_on()) return;
    if (!dst || (wflags(as_wrapped(dst)) & kFlagHostRead) == 0) afr_bufw_xfer_slow(st, dst, cmd_id);
}

// AFR: a transfer into a buffer the CPU reads back (kFlagHostRead) runs on A whoever owns the frame unless results tracking
// records its bytes (Stage 2b P4: afr_rb_wanted above replaces Stage 2a's afr_note_dst at the shared_host sites).

// Stage 2b P3: a transfer into a readback buffer is never recorded into an xfer variant (A's variant would write stale bytes
// into the mapping the application reads once D5 routes such command buffers to their owner).
inline bool host_read_dst(VkBuffer dst) { return dst && (wflags(as_wrapped(dst)) & kFlagHostRead) != 0; }

// AFR, vkCmdExecuteCommands in A's pass: the primary carries what its secondaries carry. A secondary that is unknown or not
// recorded on B is filtered out of B's call (unwrap_cbarr), so B's primary is then incomplete.
// Stage 2b P4: the secondaries' why bits too, and with results tracking their records (afr_merge_secondary, afr_results.cpp).
void afr_merge_secondary(CbState* st, const CbState* sec);
inline void afr_note_secondaries(CbState* st, const VkCommandBuffer* cbs, uint32_t n) {
    for (uint32_t i = 0; cbs && i < n; ++i) {
        const CbState* s = cb_state(cbs[i]);
        afr_note(st, s ? (s->b_active ? s->afr : static_cast<uint8_t>(s->afr | afr::kCbBIncomplete)) : afr::kCbBIncomplete);
        if (!s) continue;
        st->afr_why |= s->afr_why;
        if (s->afr_rec && afr_results_on()) afr_merge_secondary(st, s);
        if (g_cached_src.load(std::memory_order_relaxed)) csrc_merge_secondary(st, s);  // Stage 2b P10
        shw_merge_secondary(st, s);  // review F3
    }
}

// WDB_VERIFY hook (hand-written, memory.cpp): called when b_drop_shared_host() is true, before the command is dropped on B.
// Return true after setting c.redirect_from / c.redirect_real to a twin buffer so B writes there instead; false (verify off,
// or the twin could not be made) drops the command on B.
bool b_verify_redirect(VkBuffer wrapped, UnwrapCtx& c);

// ---------------------------------------------------------------------------------------------
// GPU-write detector (WP11b): A's GPU writes into upload-class memory
// ---------------------------------------------------------------------------------------------
// Upload memory carries the D3D12 UPLOAD contract: the CPU writes, the GPU only reads (invariant 18). A shadowed allocation's
// write-back relies on it (twin-diff only sees CPU writes), so a GPU write into one is a MIRROR_ASSERT; elsewhere it is
// reported. Definite writes (transfer / image / attachment / transform feedback destinations) are checked when A records the
// command, after the handles were unwrapped (validated): one flag test per handle, nothing else unless kFlagUploadClass is
// set. Possible writes (storage descriptors) are checked when the descriptor is written. Shader writes through buffer
// device addresses are invisible here.
enum class GpuWriteKind : uint8_t { Xfer, Image, Xfb };

template <class H>
inline bool upload_flag(H h) {
    return h && (wflags(as_wrapped(h)) & kFlagUploadClass) != 0;
}

// Hand-written (memory.cpp): A executes `cmd_id`, which writes `obj` (a VkBuffer, VkImage, VkBufferView, VkImageView or
// VkFramebuffer wrapper with kFlagUploadClass). Counted per kind and command; logged once per allocation.
void note_gpu_write(CbState* st, const Wrapped* obj, uint32_t cmd_id, GpuWriteKind kind);

template <class H>
inline void gpu_write_check(CbState* st, H h, uint32_t cmd_id, GpuWriteKind k) {
    if (upload_flag(h)) note_gpu_write(st, as_wrapped(h), cmd_id, k);
}
template <class H>
inline void gpu_write_check_arr(CbState* st, const H* a, uint32_t n, uint32_t cmd_id, GpuWriteKind k) {
    for (uint32_t i = 0; a && i < n; ++i) gpu_write_check(st, a[i], cmd_id, k);
}
// Dynamic rendering: every attachment view the pass may write (resolve targets only with a resolve mode).
inline void gpu_write_check(CbState* st, const VkRenderingAttachmentInfo* a, uint32_t cmd_id, GpuWriteKind k) {
    if (!a) return;
    gpu_write_check(st, a->imageView, cmd_id, k);
    if (a->resolveMode != VK_RESOLVE_MODE_NONE) gpu_write_check(st, a->resolveImageView, cmd_id, k);
}
inline void gpu_write_check(CbState* st, const VkRenderingInfo* ri, uint32_t cmd_id, GpuWriteKind k) {
    if (!ri) return;
    for (uint32_t i = 0; ri->pColorAttachments && i < ri->colorAttachmentCount; ++i) gpu_write_check(st, &ri->pColorAttachments[i], cmd_id, k);
    gpu_write_check(st, ri->pDepthAttachment, cmd_id, k);
    gpu_write_check(st, ri->pStencilAttachment, cmd_id, k);
}
// Render pass: the framebuffer carries the OR of its attachments (inherit_upload_flag); an imageless one names the views here.
inline void gpu_write_check(CbState* st, const VkRenderPassBeginInfo* bi, uint32_t cmd_id, GpuWriteKind k) {
    if (!bi) return;
    gpu_write_check(st, bi->framebuffer, cmd_id, k);
    for (auto* n = static_cast<const VkBaseInStructure*>(bi->pNext); n; n = n->pNext)
        if (n->sType == VK_STRUCTURE_TYPE_RENDER_PASS_ATTACHMENT_BEGIN_INFO) {
            const auto* ab = reinterpret_cast<const VkRenderPassAttachmentBeginInfo*>(n);
            gpu_write_check_arr(st, ab->pAttachments, ab->attachmentCount, cmd_id, k);
        }
}

// inherit_flag (codegen): a view takes kFlagUploadClass from its buffer / image and remembers it in Wrapped::ext (not owned;
// checked by magic before use, wrapped_ext_free leaves it alone); a framebuffer ORs the flag over its attachments and the
// layer remembers which ones (note_upload_framebuffer). Imageless framebuffers are checked at vkCmdBeginRenderPass.
template <class H>
inline void inherit_upload_flag(Wrapped* dst, H src) {
    if (dst && src && as_wrapped(src)->magic_type == wrap_magic<H>() && present_obj(as_wrapped(src))) dst->reserved |= kResPresent;
    if (!dst || !upload_flag(src) || as_wrapped(src)->magic_type != wrap_magic<H>()) return;
    wflags_or(dst, kFlagUploadClass);
    dst->ext = as_wrapped(src);
}
// Hand-written (memory.cpp): `fb` has at least one upload-class attachment; remembers them for note_gpu_write.
void note_upload_framebuffer(Wrapped* fb, const VkFramebufferCreateInfo* ci);
inline void inherit_upload_flag(Wrapped* dst, const VkFramebufferCreateInfo* ci) {
    if (!dst || !ci || (ci->flags & VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT) || !ci->pAttachments) return;
    for (uint32_t i = 0; i < ci->attachmentCount; ++i) {
        const Wrapped* a = ci->pAttachments[i] ? as_wrapped(ci->pAttachments[i]) : nullptr;
        if (a && a->magic_type == wrap_magic<VkImageView>() && present_obj(a)) dst->reserved |= kResPresent;
    }
    bool any = false;
    for (uint32_t i = 0; i < ci->attachmentCount && !any; ++i) any = upload_flag(ci->pAttachments[i]);
    if (!any) return;
    wflags_or(dst, kFlagUploadClass);
    note_upload_framebuffer(dst, ci);
}

// Storage descriptors (possible writes). The checks run on device A only, with the application's (validated) handles; a write
// that rolls over past the end of a binding is attributed to the bindings that receive it (DslInfo::segments).
//
// Hand-written (storage_rw.cpp): the set layout that `set` (or, null, the push layout / set of c) was made with; null if unknown.
const DslInfo* storage_layout_of(const UnwrapCtx& c, const Wrapped* set);
// Hand-written (memory.cpp): descriptor (binding, elem) of `set` (null: push descriptors) now names `res` (a VkBuffer, VkBufferView or
// VkImageView wrapper with kFlagUploadClass; buffers: `off` / `range` as in VkDescriptorBufferInfo). A possible GPU write: counted,
// reported, and remembered in the set's SetRecord so that a later bind or copy re-evaluates it.
void note_storage_bind(const UnwrapCtx& c, const Wrapped* set, const DslInfo* dsl, uint32_t binding, uint32_t elem, VkDescriptorType type,
                       const Wrapped* res, VkDeviceSize off, VkDeviceSize range);
// Hand-written (memory.cpp): `set` carries kFlagUploadClass (it holds upload-class storage descriptors) and n descriptors from
// (binding, elem) are overwritten: drops what its SetRecord knew about them.
void storage_slots_clear(const UnwrapCtx& c, const Wrapped* set, uint32_t binding, uint32_t elem, uint32_t n);
// Hand-written (memory.cpp): a VkCopyDescriptorSet where the source or the destination carries kFlagUploadClass.
void note_storage_copy(const UnwrapCtx& c, const VkCopyDescriptorSet& cp);
// Hand-written (memory.cpp): `set` (with kFlagUploadClass) is bound by `cmd_id`: its entries are re-evaluated against the
// current writability when a pipeline changed it since (storage_rw_gen).
void note_bound_set(const Wrapped* set, uint32_t cmd_id);

// The upload-class resource of one storage descriptor (`elem` points at its VkDescriptorBufferInfo / VkBufferView /
// VkDescriptorImageInfo, possibly unaligned), or null.
inline const Wrapped* storage_elem_res(VkDescriptorType t, const void* elem, VkDeviceSize* off, VkDeviceSize* range) {
    *off = 0;
    *range = VK_WHOLE_SIZE;
    switch (t) {
        case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
        case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC: {
            VkDescriptorBufferInfo b;
            std::memcpy(&b, elem, sizeof b);  // a template blob need not be aligned
            if (!upload_flag(b.buffer)) return nullptr;
            *off = b.offset;
            *range = b.range;
            return as_wrapped(b.buffer);
        }
        case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER: {
            VkBufferView v;
            std::memcpy(&v, elem, sizeof v);
            return upload_flag(v) ? as_wrapped(v) : nullptr;
        }
        case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE: {
            VkDescriptorImageInfo i;
            std::memcpy(&i, elem, sizeof i);
            return upload_flag(i.imageView) ? as_wrapped(i.imageView) : nullptr;
        }
        default: return nullptr;
    }
}
// Ruling 60 (afr_bufreg.h): the registry of buffers written through storage buffer descriptors is kept (the dependency audit or the
// report is on for some device; set at device creation, never cleared). While false the hook below costs one relaxed load.
inline std::atomic<bool> g_bufreg{false};
void bufreg_storage_slow(const UnwrapCtx& c, const Wrapped* set, uint32_t binding, uint32_t elem, uint32_t n, const void* base, size_t stride);

// n descriptors of type t written at (binding, elem) of `set` (null: push descriptors); descriptor i at base + i * stride. Costs a
// byte test of the set and, for storage types, one flag test per descriptor; the layout is looked up only for an upload-class one.
inline void storage_elems_check(const UnwrapCtx& c, const Wrapped* set, uint32_t binding, uint32_t elem, VkDescriptorType t, uint32_t n,
                                const void* base, size_t stride) {
    if (t == VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK) return;  // n counts bytes; never storage
    if (base && g_bufreg.load(std::memory_order_relaxed) && (t == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER || t == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC))
        bufreg_storage_slow(c, set, binding, elem, n, base, stride);
    // Stage 2b P4 (spec 3.5): a storage buffer descriptor naming readback memory marks the set (sticky) or the push; a shader may
    // write it, which the layer cannot record, so command buffers that bind it run on both devices (kWhyRbStorage).
    if (base && afr_results_on() && (t == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER || t == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC)) {
        for (uint32_t i = 0; i < n; ++i) {
            VkDescriptorBufferInfo b;
            std::memcpy(&b, static_cast<const unsigned char*>(base) + static_cast<size_t>(i) * stride, sizeof b);
            if (!b.buffer || as_wrapped(b.buffer)->magic_type != wrap_magic<VkBuffer>() || !(wflags(as_wrapped(b.buffer)) & kFlagHostRead)) continue;
            if (set) wflags_or(const_cast<Wrapped*>(set), kFlagHostRead);
            else c.hostread_storage = true;
            break;
        }
    }
    if (set && (wflags(set) & kFlagUploadClass)) storage_slots_clear(c, set, binding, elem, n);
    if (!base || (t != VK_DESCRIPTOR_TYPE_STORAGE_BUFFER && t != VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC && t != VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER &&
                  t != VK_DESCRIPTOR_TYPE_STORAGE_IMAGE))
        return;
    const DslInfo* dsl = nullptr;
    bool have_dsl = false;
    for (uint32_t i = 0; i < n; ++i) {
        VkDeviceSize off, range;
        const Wrapped* res = storage_elem_res(t, static_cast<const unsigned char*>(base) + static_cast<size_t>(i) * stride, &off, &range);
        if (!res) continue;
        if (!have_dsl) {
            dsl = storage_layout_of(c, set);
            have_dsl = true;
        }
        uint32_t b, e;
        DslInfo::locate(dsl, binding, elem, i, &b, &e);
        note_storage_bind(c, set, dsl, b, e, t, res, off, range);
    }
}
// Every storage descriptor of a VkWriteDescriptorSet (vkUpdateDescriptorSets, vkCmdPushDescriptorSet*).
inline void storage_write_check(const VkWriteDescriptorSet& w, const UnwrapCtx& c) {
    const Wrapped* set = c.ignore_dst_set ? nullptr : as_wrapped(w.dstSet);
    const void* base = nullptr;
    size_t stride = 0;
    switch (w.descriptorType) {
        case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
        case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC:
            base = w.pBufferInfo;
            stride = sizeof(VkDescriptorBufferInfo);
            break;
        case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
            base = w.pTexelBufferView;
            stride = sizeof(VkBufferView);
            break;
        case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
            base = w.pImageInfo;
            stride = sizeof(VkDescriptorImageInfo);
            break;
        default: break;
    }
    storage_elems_check(c, set, w.dstBinding, w.dstArrayElement, w.descriptorType, w.descriptorCount, base, stride);
}
// VkCopyDescriptorSet: two byte tests unless a set holds upload-class storage descriptors.
inline void storage_copy_check(const VkCopyDescriptorSet& cp, const UnwrapCtx& c) {
    if (cp.srcSet && cp.dstSet && (wflags(as_wrapped(cp.srcSet)) & kFlagHostRead)) wflags_or(as_wrapped(cp.dstSet), kFlagHostRead);  // P4 3.5
    if ((cp.srcSet && (wflags(as_wrapped(cp.srcSet)) & kFlagUploadClass)) || (cp.dstSet && (wflags(as_wrapped(cp.dstSet)) & kFlagUploadClass)))
        note_storage_copy(c, cp);
}
// vkCmdBindDescriptorSets*: one byte test per set (codegen bound_sets).
inline void bound_sets_check(const VkDescriptorSet* s, uint32_t n, uint32_t cmd_id) {
    for (uint32_t i = 0; s && i < n; ++i)
        if (upload_flag(s[i])) note_bound_set(as_wrapped(s[i]), cmd_id);
}

// ---------------------------------------------------------------------------------------------
// pNext stripping policy
// ---------------------------------------------------------------------------------------------
inline std::atomic<bool>& pnext_strict_flag() {
    static std::atomic<bool> f{false};
    return f;
}
// WDB_MIRROR_STRICT: an unknown / not-allowed sType fails the call with VK_ERROR_FEATURE_NOT_PRESENT.
inline void set_pnext_strict(bool on) { pnext_strict_flag().store(on, std::memory_order_relaxed); }

namespace detail {
struct StripSlot {
    uint32_t stype;
    uint64_t count;
};
inline constexpr size_t kStripSlots = 128;
struct StripTable {
    std::atomic_flag lock = ATOMIC_FLAG_INIT;
    StripSlot slot[kStripSlots] = {};
    size_t used = 0;
    uint64_t overflow = 0;
};
inline StripTable& strip_table() {
    static StripTable t;
    return t;
}
}  // namespace detail

// Number of times sType was stripped from a pNext chain.
inline uint64_t pnext_stripped_count(uint32_t stype) {
    auto& t = detail::strip_table();
    while (t.lock.test_and_set(std::memory_order_acquire)) {
    }
    uint64_t n = 0;
    for (size_t i = 0; i < t.used; ++i)
        if (t.slot[i].stype == stype) n = t.slot[i].count;
    t.lock.clear(std::memory_order_release);
    return n;
}

// Called by the generated pNext walker for each sType it would strip. Counts it, logs the first
// occurrence of each sType (MIRROR_PNEXT_STRIPPED stype=<name> in=<cmd>) and returns whether the
// walker may go on stripping (false under WDB_MIRROR_STRICT: the call must fail).
inline bool pnext_stripped(uint32_t stype, const char* name, const char* in_cmd) {
    auto& t = detail::strip_table();
    while (t.lock.test_and_set(std::memory_order_acquire)) {
    }
    bool first = false;
    size_t i = 0;
    while (i < t.used && t.slot[i].stype != stype) ++i;
    if (i == t.used) {
        if (t.used < detail::kStripSlots) {
            t.slot[t.used] = {stype, 0};
            ++t.used;
            first = true;
        } else {
            ++t.overflow;
            i = detail::kStripSlots;
        }
    }
    if (i < detail::kStripSlots) ++t.slot[i].count;
    t.lock.clear(std::memory_order_release);
    if (first) {
        char buf[24];
        if (!name) {
            std::snprintf(buf, sizeof buf, "%u", stype);
            name = buf;
        }
        WDB_LOG_WARN("MIRROR_PNEXT_STRIPPED stype=%s in=%s", name, in_cmd ? in_cmd : "?");
    }
    return !pnext_strict_flag().load(std::memory_order_relaxed);
}

// True if a pNext chain contains a node with this sType (for guard expressions).
inline bool has_stype(const void* chain, VkStructureType s) {
    for (auto* n = static_cast<const VkBaseInStructure*>(chain); n; n = n->pNext)
        if (n->sType == s) return true;
    return false;
}
// Pipeline create flags as the driver sees them: VkPipelineCreateFlags2CreateInfo, when chained, replaces `flags`.
inline uint64_t pipeline_flags(uint32_t flags, const void* pnext) {
    for (auto* n = static_cast<const VkBaseInStructure*>(pnext); n; n = n->pNext)
        if (n->sType == VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO)
            return reinterpret_cast<const VkPipelineCreateFlags2CreateInfo*>(n)->flags;
    return flags;
}
// VkGraphicsPipelineCreateInfo layout / renderPass are ignored by a graphics pipeline library part that
// has no pre-rasterisation / fragment shader / fragment output state; used by guards in mirror_overrides.txt.
inline bool gpl_needs(const void* pnext, VkGraphicsPipelineLibraryFlagsEXT wanted) {
    for (auto* n = static_cast<const VkBaseInStructure*>(pnext); n; n = n->pNext)
        if (n->sType == VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT)
            return (reinterpret_cast<const VkGraphicsPipelineLibraryCreateInfoEXT*>(n)->flags & wanted) != 0;
    return true;  // not a library part: the whole pipeline is built
}

// ---------------------------------------------------------------------------------------------
// Hand-written commands (see the hw list in codegen/mirror_overrides.txt)
// ---------------------------------------------------------------------------------------------
// Each hand-written command is a function `hw_<vkName>` with the registry signature, declared in the
// generated src/generated/mirror_cmds.h and referenced by mirror_table.cpp. A missing definition is a
// link error. Hand-written struct helpers (VkWriteDescriptorSet, VkDescriptorSetLayoutBinding) are
// declared in mirror_unwrap.h and implemented in src/layer/mirror/descriptors_unwrap.cpp.

}  // namespace wdb::mirror
