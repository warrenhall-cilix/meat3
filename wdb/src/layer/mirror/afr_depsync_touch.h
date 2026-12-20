// AFR Stage 2b P6, ruling 67: the copy-in lands at the first touch (WDB_AFR_DEPSYNC_AT=start|touch, docs/AFR.md 17.18). The pure
// parts of afr_depsync.cpp's held copy-in: the knob, the decision "may this application submit touch an image of the held job",
// the flush reasons, and the state of a held copy-in that the helper thread waits on. No Vulkan calls, no layer state;
// unit-tested in tests/unit/test_afr_depsync_touch.cpp.
//
// The mechanism in one paragraph. Under WDB_AFR_DEPSYNC_WAIT=gpu with at=touch, the present that changes the owner records and
// submits the copy-out as before and records the copy-in, but does not submit it: the copy-in is HELD. It is submitted on the
// reader's queue (still behind its timeline wait) immediately before the first application submit that may touch an image of
// the job, and at the latest at the next present; and before anything that drains (wait-idle, image destruction, the audit, the
// learning window, a fallback, teardown), before a submit the second-queue rule would hold, and when AFR is off. The helper thread
// signals the value as before; it then waits (bounded) until the copy-in left the held state, and submits it itself if the
// bound passes. "May touch" can only ever be too early: whatever the layer cannot decide counts as a touch.
#pragma once

#include <chrono>
#include <cstdint>
#include <cstring>

namespace wdb::mirror::afr::dsync::touch {

// WDB_AFR_DEPSYNC_AT: start (default: the copy-in is submitted at the present, ahead of the next frame) | touch (held).
enum class At : uint8_t { Start = 0, Touch = 1 };
// Unset or empty: start. False: malformed (the caller warns and keeps start).
inline bool parse_at(const char* s, At* out) {
    if (!s || !*s || !std::strcmp(s, "start")) return *out = At::Start, true;
    if (!std::strcmp(s, "touch")) return *out = At::Touch, true;
    return false;
}
inline const char* to_string(At a) { return a == At::Touch ? "touch" : "start"; }

// Why a held copy-in was submitted (AFR_DEP_SYNC flush=, AFR_DEP_SYNC_TOTAL flush_*). Start: not held (at=start).
// TouchWait (review R3): a submit on the copy-in's queue that waits on a timeline semaphore. BindSparse (review R6): a
// vkQueueBindSparse on the device. Appended: the AFR_DEP_SYNC_TOTAL keys are append-only.
enum class Why : uint8_t { Start = 0, TouchTracked, TouchBlind, Present, Drain, SecondQueue, Off, Bound, TouchWait, BindSparse, kCount };
inline const char* to_string(Why w) {
    switch (w) {
        case Why::Start: return "start";
        case Why::TouchTracked: return "touch_tracked";
        case Why::TouchBlind: return "touch_blind";
        case Why::Present: return "present";
        case Why::Drain: return "drain";
        case Why::SecondQueue: return "second_queue";
        case Why::Off: return "off";
        case Why::Bound: return "bound";
        case Why::TouchWait: return "touch_wait";
        case Why::BindSparse: return "bind_sparse";
        case Why::kCount: break;
    }
    return "?";
}

// VkImageLayout values (numbers: no Vulkan header here; tests/unit/test_afr_depsync_touch.cpp checks them against vulkan_core.h).
inline constexpr uint32_t kUndefined = 0, kGeneral = 1, kColorAttachment = 2, kDepthStencilAttachment = 3, kDepthStencilReadOnly = 4,
                          kShaderReadOnly = 5, kTransferSrc = 6, kTransferDst = 7, kPreinitialized = 8, kPresentSrc = 1000001002,
                          kDepthAttachment = 1000241000, kStencilAttachment = 1000241002, kAttachmentOptimal = 1000314001;

// Whether a shader may read an image resting in `layout` through a descriptor without a barrier that names the image first.
// Only the layouts a descriptor read is not valid in are "no": the attachment-only layouts (a render pass or rendering scope that
// uses the image as an attachment names it, which the recon sees), the transfer layouts, presentation and PREINITIALIZED.
// Everything else is "yes": GENERAL, every read-only and mixed depth / stencil layout, feedback-loop and local-read layouts,
// extension layouts this list does not know, and UNDEFINED, because 0 is also the layer's "layout not known"
// (afr_depsync_logic.h kLayoutUnknown).
inline bool shader_readable(uint32_t layout) {
    switch (layout) {
        case kColorAttachment:
        case kDepthStencilAttachment:
        case kTransferSrc:
        case kTransferDst:
        case kPreinitialized:
        case kPresentSrc:
        case kDepthAttachment:
        case kStencilAttachment:
        case kAttachmentOptimal:
            return false;
        default:
            return true;
    }
}

// What the layer knows about one command buffer of a submit (a primary with its executed secondaries folded in), for one image.
struct Cb {
    bool log = false;    // the recon recorded its access log (a dep::DepLog): without it nothing can be decided
    bool full = false;   // the log is complete: no event dropped, every executed secondary had a log
    bool names = false;  // an event of the log names the image (directly, through a view of it, or a framebuffer holding one), or
                         // the layer's own layout notes (CbState::dsync_note) name it or overflowed
    bool blind = false;  // it may read through descriptors the recon does not follow: it draws or dispatches (the recon follows push
                         // descriptors only; ordinary and bindless sets are not resolved to images, AFR.md 17.6)
};

enum class Touch : uint8_t { None = 0, Tracked, Blind, Undecided };
// May the command buffers cbs[0..n) touch an image whose layout, as the application's earlier submits left it, is `layout`?
// Tracked: a command buffer names it. Blind: one draws or dispatches while the layout is shader-readable. Undecided: one has no
// complete log (counts as a touch). None guarantees that nothing in the submit uses the image or changes its layout (a layout
// change needs a barrier naming it or a render pass using it, both recorded), so a copy-in recorded against `layout` and
// submitted after it is still right.
// Review R4: `partial` says the image ever had a layout note (a barrier's subresource range, a render pass on a view) that
// covered less than the whole image; Img::layout is then the layout of one part only, and the image counts as shader-readable.
inline bool readable_for_decision(uint32_t layout, bool partial) { return partial || shader_readable(layout); }
inline Touch decide(const Cb* cbs, uint32_t n, uint32_t layout, bool partial = false) {
    Touch t = Touch::None;
    const bool readable = readable_for_decision(layout, partial);
    for (uint32_t i = 0; i < n; ++i) {
        const Cb& c = cbs[i];
        if (c.names) return Touch::Tracked;  // the strongest answer: what touches it is known
        if (!c.log || !c.full) t = Touch::Undecided;
        else if (c.blind && readable && t == Touch::None) t = Touch::Blind;
    }
    return t;
}
// The flush reason of a decision (None: no flush). Undecided counts with the blind ones (AFR_DEP_SYNC_TOTAL undecided= tells them apart).
inline Why why_of(Touch t) {
    switch (t) {
        case Touch::Tracked: return Why::TouchTracked;
        case Touch::Blind:
        case Touch::Undecided: return Why::TouchBlind;
        case Touch::None: break;
    }
    return Why::Start;
}
// Several images in one job: the first image's strongest answer wins (Tracked over Undecided over Blind over None).
inline Touch combine(Touch a, Touch b) {
    auto rank = [](Touch t) { return t == Touch::Tracked ? 3 : t == Touch::Undecided ? 2 : t == Touch::Blind ? 1 : 0; };
    return rank(b) > rank(a) ? b : a;
}

// The copy-in of one job. Held: recorded, not submitted. Submitted / Failed: the flush ran (Failed: B out of use or the submit
// failed; the copy-in will never run). Start: submitted at the present (at=start) or never recorded.
enum class In : uint8_t { Start = 0, Held, Submitted, Failed };
// The helper may wait for the copy-in's fence only once it was submitted; it waits (bounded) while it is held.
inline bool helper_must_wait_submit(In s) { return s == In::Held; }

// What an application submit does with a held copy-in, before anything of it reaches a queue. The order matters: AFR off first
// (nothing more is decided), then the second-queue rule (the submit would wait for the job, which needs the copy-in submitted),
// then the touch decision.
// Review R3: timeline_wait = the submit is on the copy-in's queue and waits on a TIMELINE semaphore. Its signal may come from a
// later submit that the second-queue rule holds on the CPU until the job resolves, and the job needs the copy-in, which would
// sit behind this submit: so it lands before it. Binary semaphore waits do not count (their signal is already submitted, by the
// rules of the API). A tracked or blind touch keeps its own reason.
inline Why on_submit(bool held, bool afr_on, bool second_queue, Touch t, bool timeline_wait = false) {
    if (!held) return Why::Start;
    if (!afr_on) return Why::Off;
    if (second_queue) return Why::SecondQueue;
    const Why w = why_of(t);
    if (w == Why::Start && timeline_wait) return Why::TouchWait;
    return w;
}
// At the reader's next present (before anything of that present reaches a queue): a held copy-in is always submitted.
inline Why on_present(bool held, bool afr_on) { return !held ? Why::Start : afr_on ? Why::Present : Why::Off; }

// Review R4: does a subresource range (a barrier's, or an image view's) cover the whole image? level_count / layer_count may be
// VK_REMAINING_* (~0u). aspects: the range's aspect mask; all_aspects: the image format's aspects (0: not known, not compared).
inline constexpr uint32_t kRemaining = ~0u;
inline bool covers_whole(uint32_t base_mip, uint32_t level_count, uint32_t base_layer, uint32_t layer_count, uint32_t aspects, uint32_t mips,
                         uint32_t layers, uint32_t all_aspects) {
    if (base_mip != 0 || base_layer != 0) return false;
    if (level_count != kRemaining && level_count < mips) return false;
    if (layer_count != kRemaining && layer_count < layers) return false;
    if (all_aspects && (aspects & all_aspects) != all_aspects) return false;
    return true;
}

// Reviews R5 / R6: may this job's copy-in be held at all? Every image must be bound by a bind the layer saw (not sparse, not
// through a swapchain), and none may share memory with another resource's binding (an aliased resource written and read around
// the first submit that names the job image would be overwritten by the copy-in). Otherwise the copy-in goes at the start.
// External (review 5 F7): an image with DRM-format-modifier tiling or on exported / imported external memory: it has readers
// (another process, another API, the display) outside the aliasing rules the hold relies on.
enum class NoHold : uint8_t { None = 0, Sparse, Unbound, Aliased, External };
inline const char* to_string(NoHold h) {
    switch (h) {
        case NoHold::None: return "none";
        case NoHold::Sparse: return "sparse";
        case NoHold::Unbound: return "unbound";
        case NoHold::Aliased: return "aliased";
        case NoHold::External: return "external";
    }
    return "?";
}
struct ImgBind {
    bool sparse = false;  // VK_IMAGE_CREATE_SPARSE_BINDING_BIT (ruling 61 never registers one; kept as a guard)
    bool bound = false;   // bound by vkBindImageMemory{,2} to application memory the layer saw
    bool aliased = false; // its memory range overlaps another resource's binding (or a sparse bind into that memory)
    bool external = false; // review 5 F7: DRM-format-modifier tiling, or external memory (exported or imported): never held
};
// Review 5 F7: is an image of this create info "external" for the hold? tiling VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT (1000158000),
// or a VkExternalMemoryImageCreateInfo(NV) with any handle type in its chain (an image bound to imported memory must carry one).
inline bool external_for_hold(uint32_t tiling, bool external_handles) { return tiling == 1000158000u || external_handles; }
inline NoHold hold_refused(const ImgBind* imgs, uint32_t n) {
    for (uint32_t i = 0; i < n; ++i)
        if (imgs[i].sparse) return NoHold::Sparse;
    for (uint32_t i = 0; i < n; ++i)
        if (!imgs[i].bound) return NoHold::Unbound;
    for (uint32_t i = 0; i < n; ++i)
        if (imgs[i].external) return NoHold::External;
    for (uint32_t i = 0; i < n; ++i)
        if (imgs[i].aliased) return NoHold::Aliased;
    return NoHold::None;
}
// Ruling 70 (the R5 follow-up): what overlaps a job image's memory range. None: nothing; Buffer: only buffers; Image: another
// image (any tiling); Unknown: a bind the layer did not see, or the memory object's bindings overflowed. Ordered: the strongest
// overlap an image ever had is kept (alias_max).
enum class AliasKind : uint8_t { None = 0, Buffer = 1, Image = 2, Unknown = 3 };
inline const char* to_string(AliasKind k) {
    switch (k) {
        case AliasKind::None: return "none";
        case AliasKind::Buffer: return "buffer";
        case AliasKind::Image: return "image";
        case AliasKind::Unknown: return "unknown";
    }
    return "?";
}
inline AliasKind alias_max(AliasKind a, AliasKind b) { return static_cast<uint8_t>(b) > static_cast<uint8_t>(a) ? b : a; }
// Ruling 70: an overlap refuses the hold only when reading the image's bytes through the other resource is DEFINED by Vulkan's
// memory-aliasing rules: the other resource is an image (any tiling), or the job image itself is LINEAR, or the overlap is not
// known (unknown stays refused). A BUFFER overlapping a non-linear image does not refuse: what the buffer would see of the
// image is undefined, so no valid application reads the history through it (vkd3d-proton's heap buffer, DXVK's chunk buffer).
inline bool alias_refuses(AliasKind k, bool linear) {
    return k == AliasKind::Image || k == AliasKind::Unknown || (k == AliasKind::Buffer && linear);
}

// Two bindings [a, a+as) and [b, b+bs) of one memory object overlap (a size of 0 is not known: counts as overlapping).
inline bool ranges_overlap(uint64_t a, uint64_t as, uint64_t b, uint64_t bs) {
    if (!as || !bs) return true;
    return a < b + bs && b < a + as;
}

// Review 4 N1: what a flush does with a held copy-in. gone: an image it names is no longer registered (forget ran: the driver
// has destroyed it, or its memory was freed and the image destroyed). Such a copy-in is cancelled, never submitted (it would
// write a destroyed image); its value is still signalled by the helper, and the job counts as lost (flush_after_destroy).
enum class HeldAct : uint8_t { Submit, Cancel };
inline HeldAct held_action(bool gone) { return gone ? HeldAct::Cancel : HeldAct::Submit; }

// Review R2: the second-queue rule's CPU wait. Waits under `lk` (locked on entry and on return) until done(), or until the
// deadline; whenever a copy-in is held (held(), checked under the lock, so a job published while this waits is seen when the
// present notifies), the lock is dropped, flush() submits it, the lock is taken again and the wait goes on. A held copy-in can
// never be left waiting behind this thread: the job it waits for needs it. Returns false when the deadline passed first.
template <class Lock, class Cv, class Done, class Held, class Flush>
bool wait_second_queue(Lock& lk, Cv& cv, std::chrono::steady_clock::time_point deadline, Done done, Held held, Flush flush, uint32_t* flushes = nullptr) {
    for (;;) {
        if (done()) return true;
        if (held()) {
            lk.unlock();
            const bool f = flush();
            lk.lock();
            if (f && flushes) ++*flushes;
            if (f) continue;
        }
        if (std::chrono::steady_clock::now() >= deadline) return done();
        (void)cv.wait_until(lk, deadline, [&] { return done() || held(); });
    }
}

}  // namespace wdb::mirror::afr::dsync::touch
