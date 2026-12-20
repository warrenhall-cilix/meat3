// AFR Stage 2b P6, DECISIONS ruling 56: the "exact" selection's proof that an image's old contents cannot be used. Pure logic, no
// Vulkan and no layer state; fed by the dependency recon (dep_track.cpp Tracker::apply_one, in submit order) and read by the
// automatic selection (afr_depsync.cpp). Unit tests: tests/unit/test_afr_depsync_proof.cpp. docs/AFR.md 17.9.
//
// The rule. An image is left out of dependency synchronisation when, in every frame observed since it was created (at least
// kMinFrames), its first use in the frame discarded or fully replaced its contents (a barrier from UNDEFINED over the whole image,
// a render pass / dynamic-rendering load operation CLEAR or DONT_CARE (or initialLayout UNDEFINED) over the full area of the whole
// image, a full clear or copy / blit / resolve destination covering the whole image) and, before that use, the image was never in
// a layout a shader or a copy could read from. Every case the recon cannot see is "may read": the proof breaks, for good, and the
// selection falls back to the conservative rule (an image the proof had left out is then promoted). Strict on purpose: a wrong
// "proved" shows stale pixels; a wrong "may read" costs one transfer per owner change.
#pragma once

#include <cstdint>

namespace wdb::mirror::afr::dsync::proof {

inline constexpr uint32_t kMinFrames = 3;  // frames whose first use discarded the contents before the proof holds

// Why the proof does not hold (or what it is waiting for). Strings are the log's `proof=` values.
enum class Why : uint8_t {
    None = 0,        // proved
    Pending,         // fewer than kMinFrames frames proved so far, nothing broke it
    Read,            // the frame's first use read the contents (load operation LOAD, a copy / blit / resolve source, a read-only
                     // attachment layout, an input attachment, a descriptor read the recon saw)
    SameCmdRead,     // the discarding command also read (a depth clear with the stencil loaded on the same attachment)
    PartialArea,     // a render area, clear rectangle or copy region that does not cover the image
    PartialRange,    // a barrier, clear or copy over some mips, layers or aspects only (multi-mip / multi-layer images)
    PartialWrite,    // the first write did not cover the whole image (a resolve or copy into part of it, a store over part)
    ReadableLayout,  // before the first discarding use the image was in a layout a shader or copy can read from
    LayoutUnknown,   // the layer does not know the layout the image was in (a partial transition, a render pass without final layout)
    LayoutVaries,    // frames end in different layouts: the reader's copy may not be in the layout the next frame's barrier names
    QueueFamily,     // used from more than one queue (a queue family ownership transfer, or events submitted on two queues: the
                     // recon applies submits in call order, which is not the GPU's order across queues)
    Unseen,          // a submit the recon could not follow in full since the image was created (an unobserved recording,
                     // dropped or unresolved events, a secondary it did not follow): it may have read the image there
};
inline const char* to_string(Why w) {
    switch (w) {
        case Why::None: return "proved";
        case Why::Pending: return "pending";
        case Why::Read: return "read";
        case Why::SameCmdRead: return "same_cmd_read";
        case Why::PartialArea: return "partial_area";
        case Why::PartialRange: return "partial_range";
        case Why::PartialWrite: return "partial_write";
        case Why::ReadableLayout: return "readable_layout";
        case Why::LayoutUnknown: return "layout_unknown";
        case Why::LayoutVaries: return "layout_varies";
        case Why::QueueFamily: return "queue_family";
        case Why::Unseen: return "unseen";
    }
    return "?";
}

// VkImageLayout values (numbers, so that this header needs no Vulkan header).
inline constexpr uint32_t kUndefined = 0, kColorAttachment = 2, kDepthStencilAttachment = 3, kTransferDst = 7;
inline constexpr uint32_t kDepthAttachment = 1000241000, kStencilAttachment = 1000241002, kAttachmentOptimal = 1000314001;

// A layout in which no shader or copy can read the image: the attachment layouts that are not read-only, TRANSFER_DST and
// UNDEFINED. Everything else counts as readable (GENERAL, SHADER_READ_ONLY, TRANSFER_SRC, PRESENT_SRC, the read-only and mixed
// depth / stencil layouts, READ_ONLY_OPTIMAL, feedback-loop, PREINITIALIZED, any layout this list does not know).
inline bool readable_layout(uint32_t l) {
    switch (l) {
        case kUndefined:
        case kColorAttachment:
        case kDepthStencilAttachment:
        case kTransferDst:
        case kDepthAttachment:
        case kStencilAttachment:
        case kAttachmentOptimal: return false;
        default: return true;
    }
}

// Per image, over the run. Frames are the recon's stored frame numbers (frame + 1; 0 = none).
struct State {
    // The layout the application's submitted work leaves the image in.
    uint32_t layout = kUndefined;
    bool layout_known = true;
    // The frame being accumulated (its first use so far).
    enum class F : uint8_t { Open, Ok, Broken };
    uint32_t frame = 0;      // stored frame of the accumulation (0: none yet)
    F st = F::Open;
    Why fwhy = Why::None;    // the frame's reason when Broken
    uint32_t ok_pos = 0;     // position of the discarding command
    bool ok_undef = false;   // the discarding use was a transition from UNDEFINED (the old layout does not matter)
    uint32_t start_layout = kUndefined;  // the layout the frame's first use found
    // Over the run.
    uint32_t ok_frames = 0;
    bool broken = false;
    Why why = Why::Pending;
    uint32_t broken_frame = 0;  // stored frame that broke it
    bool end_set = false;
    uint32_t end_layout = kUndefined;  // the layout every proved frame ended in
    uint64_t useq0 = 0;  // the recon's "could not follow" counter when the image was created
    const void* queue = nullptr;  // the queue of its first event (opaque key)
    bool queue_set = false;
};

// What the selection reads.
struct Out {
    bool proved = false;  // left out: the contents cannot be used by a later frame
    bool broken = false;  // never provable again (sticky)
    Why why = Why::Pending;
    uint32_t ok_frames = 0;
    uint32_t broken_frame = 0;  // stored form (frame + 1)
};

inline void init(State& s, uint32_t initial_layout, uint64_t useq) {
    s = State{};
    s.layout = initial_layout;
    s.layout_known = true;
    s.useq0 = useq;
}

inline void break_for_good(State& s, Why w, uint32_t frame) {
    if (s.broken) return;
    s.broken = true;
    s.why = w;
    s.broken_frame = frame;
}

namespace detail {
inline void fbreak(State& s, Why w) {
    if (s.st == State::F::Broken) return;
    s.st = State::F::Broken;
    s.fwhy = w;
}
// Closes the accumulated frame (if any) and the frames after it up to `upto` (exclusive) in which the image had no event.
inline void fold(State& s, uint32_t upto) {
    if (s.frame != 0 && s.frame < upto) {
        if (s.st == State::F::Broken) {
            break_for_good(s, s.fwhy, s.frame);
        } else if (s.st == State::F::Ok) {
            // Every proved frame must end in one layout, and a frame that did not discard through UNDEFINED must have started in
            // it: then whichever device's copy the next frame finds, it is in the layout that frame's barrier names.
            if (!s.layout_known) break_for_good(s, Why::LayoutUnknown, s.frame);
            else if (s.end_set && s.end_layout != s.layout) break_for_good(s, Why::LayoutVaries, s.frame);
            else if (!s.ok_undef && s.start_layout != s.layout) break_for_good(s, Why::LayoutVaries, s.frame);
            else {
                s.end_set = true;
                s.end_layout = s.layout;
                ++s.ok_frames;
            }
        }
        // Open: touched without a use of the contents (a barrier between two non-readable layouts): neutral.
        const uint32_t last = s.frame;
        s.frame = 0;
        // Frames with no event after it: the image rested in s.layout; a shader may have read it there if that layout is readable.
        if (last + 1 < upto && (!s.layout_known || readable_layout(s.layout)))
            break_for_good(s, s.layout_known ? Why::ReadableLayout : Why::LayoutUnknown, last + 1);
    }
}
// The first event of frame `cur` for this image: fold what came before, open the accumulation.
inline void touch(State& s, uint32_t cur) {
    if (s.frame == cur) return;
    fold(s, cur);
    s.frame = cur;
    s.st = State::F::Open;
    s.fwhy = Why::None;
    s.ok_pos = 0;
    s.ok_undef = false;
    s.start_layout = s.layout;
}
// A use that is not a barrier, while the frame is still open: the image must rest in a known, non-readable layout.
inline bool layout_ok_for_use(State& s) {
    if (!s.layout_known) return fbreak(s, Why::LayoutUnknown), false;
    if (readable_layout(s.layout)) return fbreak(s, Why::ReadableLayout), false;
    return true;
}
}  // namespace detail

// Every event's queue (the submit's; an opaque key): an image used from a second queue is may-read for good. A
// VK_SHARING_MODE_CONCURRENT image (vkd3d-proton creates every image so) is judged by this, not by its declaration.
inline void on_queue(State& s, uint32_t cur, const void* queue) {
    if (!s.queue_set) {
        s.queue_set = true;
        s.queue = queue;
        return;
    }
    if (s.queue != queue) break_for_good(s, Why::QueueFamily, cur);
}

// ---- events, in submit order. `cur`: the recon's stored frame. `whole`: the event covers every mip, layer and aspect of the
// image (and, for an area, the full extent). ----

// An image memory barrier. old_layout / new_layout: VkImageLayout; qfot: a queue family ownership transfer.
inline void on_barrier(State& s, uint32_t cur, uint32_t old_layout, uint32_t new_layout, bool whole, bool qfot) {
    detail::touch(s, cur);
    if (qfot) {
        detail::fbreak(s, Why::QueueFamily);
        break_for_good(s, Why::QueueFamily, cur);
    }
    if (s.st == State::F::Open) {
        // Where it rested up to here must be a known layout no shader or copy reads from (a transition from UNDEFINED discards the
        // contents, but a shader may have sampled them earlier in the frame if they rested in a readable layout).
        if (!s.layout_known) detail::fbreak(s, Why::LayoutUnknown);
        else if (readable_layout(s.layout)) detail::fbreak(s, Why::ReadableLayout);
        else if (old_layout != kUndefined && old_layout != s.layout) detail::fbreak(s, Why::LayoutUnknown);  // not the layout followed
        else if (old_layout == kUndefined) {
            if (whole) s.st = State::F::Ok, s.ok_undef = true;
            else detail::fbreak(s, Why::PartialRange);
        } else if (!whole && old_layout != new_layout) {
            detail::fbreak(s, Why::PartialRange);
        } else if (readable_layout(new_layout)) {
            detail::fbreak(s, Why::ReadableLayout);  // readable before any overwrite
        }
    }
    if (whole) s.layout = new_layout, s.layout_known = true;
    else if (old_layout != new_layout) s.layout_known = false;
}

// A read the recon sees: an attachment load (LOAD, a read-only layout, an input attachment), a copy / blit / resolve source, a
// descriptor read logged at record time. pos: the recording position of the command.
inline void on_read(State& s, uint32_t cur, uint32_t pos) {
    detail::touch(s, cur);
    if (s.st == State::F::Open) detail::fbreak(s, Why::Read);
    else if (s.st == State::F::Ok && !s.ok_undef && pos == s.ok_pos) detail::fbreak(s, Why::SameCmdRead);
}

// A render pass / dynamic-rendering attachment that discards (load operation CLEAR, DONT_CARE or NONE; or a legacy attachment
// with initialLayout UNDEFINED: init_undef; the layout it rested in is checked all the same). whole: full area over the whole image.
inline void on_discard(State& s, uint32_t cur, bool whole, bool init_undef, uint32_t pos) {
    detail::touch(s, cur);
    if (s.st != State::F::Open) return;
    if (!detail::layout_ok_for_use(s)) return;
    if (!whole) return detail::fbreak(s, Why::PartialArea);
    s.st = State::F::Ok;
    s.ok_pos = pos;
    s.ok_undef = init_undef;
}

// A write: a clear, a copy / blit / resolve destination, an attachment store or resolve. whole: it covers every texel of the image.
inline void on_write(State& s, uint32_t cur, bool whole, uint32_t pos) {
    detail::touch(s, cur);
    if (s.st != State::F::Open) return;
    if (!detail::layout_ok_for_use(s)) return;
    if (!whole) return detail::fbreak(s, Why::PartialWrite);
    s.st = State::F::Ok;
    s.ok_pos = pos;
}

// A legacy render pass instance ended: the attachment's finalLayout (known: the render pass gave it).
inline void on_final_layout(State& s, uint32_t cur, uint32_t layout, bool known) {
    detail::touch(s, cur);
    s.layout = layout;
    s.layout_known = known;
}

// The selection's view at frame `cur` (the frame being built; every earlier frame is closed). useq: the recon's counter of submits
// it could not follow in full. Pure: works on a copy.
inline Out view(const State& in, uint32_t cur, uint64_t useq) {
    State s = in;
    detail::fold(s, cur);
    if (useq != s.useq0) break_for_good(s, Why::Unseen, cur > 0 ? cur - 1 : 0);
    Out o;
    o.ok_frames = s.ok_frames;
    o.broken = s.broken;
    o.broken_frame = s.broken_frame;
    if (s.broken) o.why = s.why;
    else if (s.ok_frames >= kMinFrames) o.proved = true, o.why = Why::None;
    else o.why = Why::Pending;
    return o;
}

// ---- the selection under rule=exact (afr_depsync.cpp selects) ----
// left_before: the proof already left this image out once; learning: its learning window is still open (or not yet opened).
enum class Choice : uint8_t {
    Conservative,  // the proof does not decide: the conservative rule's verdict stands
    LeaveOut,      // proved: not selected (first=proved)
    Promote,       // the proof broke after it had left the image out: selected for good (first=proof_break)
    Defer,         // fewer than kMinFrames frames yet, nothing broke it, the learning window covers it: not yet
};
inline Choice exact_choice(const Out& o, bool left_before, bool learning) {
    if (o.proved) return Choice::LeaveOut;
    if (o.broken) return left_before ? Choice::Promote : Choice::Conservative;
    return learning ? Choice::Defer : Choice::Conservative;
}

}  // namespace wdb::mirror::afr::dsync::proof
