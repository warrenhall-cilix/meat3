// AFR Stage 2b P6, first runtime cut: dependency synchronisation driven by the profile (WDB_AFR_PROFILE), "sync at present".
// docs/AFR.md "Dependency synchronisation (P6, first cut)" says what it does and what it does not yet do against the spec
// (docs/stage2b/P6-depsync-audit.md and its integration note). In short: images a profile rule gives policy=transfer get two
// transport channels (xfer.h, client "dep") at creation; the application's barriers and legacy render passes note the layout
// each recording leaves them in (CbState::dsync_note), applied in submission order; at the present of a frame whose next frame
// belongs to the other device, the owner copies every such image out, the host step moves it, and the other device copies it
// in, each step waited on the CPU (bounded), before the present goes on. The next frame's submits on the other device follow
// the copy-in on the CPU, so they see the owner's result.
//
// Nothing here exists, runs or logs unless WDB_AFR_PROFILE is set in afr mode (F14). Every B call is gated (b_usable,
// BSanctioned, the timed B-queue lock); A's submits take the A queue's mutex.
#pragma once

#include <vulkan/vulkan.h>

#include <cstdint>
#include <memory>
#include <string>

namespace wdb {
class Config;
}

namespace wdb::mirror {
struct MDev;
struct CbState;
struct Wrapped;
struct QueueEntry;

namespace afr::dsync {

struct ProfileRef;  // afr_depsync.cpp: holds the parsed afr_dep_profile.h Profile

// afr.cpp parse_options: reads WDB_AFR_PROFILE, logs AFR_PROFILE (and AFR_PROFILE_ERROR lines). Null: unset, unreadable or fatal.
std::shared_ptr<const ProfileRef> load_profile(const Config& cfg);

// afr.cpp parse_options: WDB_AFR_DEPSYNC as dsync::Mode (0 off, 1 written, 2 auto); a malformed value warns and is off.
uint8_t parse_depsync(const Config& cfg);
// WDB_AFR_DEPSYNC given (env or file, not empty): false means the default (auto since ruling 54).
bool depsync_given(const Config& cfg);
// WDB_TEST_DEPSYNC_RULE=auto|reads|conservative (test only, DECISIONS ruling 41): dsync::RuleKnob as a byte.
uint8_t parse_rule(const Config& cfg);
// WDB_AFR_DEPSYNC_PRESENTED: skip (default, 0) | sync (1): ruling 43's escape hatch.
uint8_t parse_presented_knob(const Config& cfg);
// WDB_AFR_DEPSYNC_WAIT=cpu|gpu (ruling 57, afr_depsync_overlap.h overlap::Wait as a byte); a malformed value warns and is cpu.
uint8_t parse_wait_knob(const Config& cfg);
// WDB_AFR_DEPSYNC_AT=start|touch (ruling 67, afr_depsync_touch.h touch::At as a byte); a malformed value warns and is start.
uint8_t parse_at_knob(const Config& cfg);
// afr.cpp device_created (after the transport is selected): AFR_DEP_INIT; the device's state when the profile asks for transfers.
void device_created(MDev& md);
// afr.cpp device_destroying (B is drained): AFR_DEP_SYNC_TOTAL; every channel and pool goes.
void device_destroying(MDev& md);
// Ruling 41, WDB_MODE=mirror with WDB_AFR_DEPSYNC=auto and the recon on (device.cpp): the measure-only selection (AFR_DEP_INIT
// reason=mirror measure=1, state=would_promote, AFR_DEP_WOULD_SYNC); no image is changed, nothing is copied.
void mirror_device_created(MDev& md);
void mirror_device_destroying(MDev& md);
// sync.cpp, after a mirror-mode present (the recon has closed the frame).
void mirror_present(MDev& md);
// memory.cpp: the device has dependency synchronisation state (AfrDev::dsync, or the mirror's measure-only state).
bool has_state(const MDev& md);

// memory.cpp hw_vkCreateImage. Before the creates: the signature, the ordinal and the match; true when the image gets the
// transport's usage (*usage_out). After both creates (w non-null): the image is registered.
struct ImageDecision {
    bool transfer = false;
    bool always = false;     // the matching rule says when=always
    bool candidate = false;  // WDB_AFR_DEPSYNC=auto: the transport's usage now, channels if the recon promotes it
    bool audit = false;      // Stage 2b P6 audit (afr_audit.cpp): channels for the audit's readback
    bool left = false;       // ruling 63: a profile's policy=discard under auto (candidate is set too, so the caller registers it)
    bool own = false;        // ruling 66: the profile said policy=own (transfer is set too)
    bool own_pair = false;   // ruling 68.10: the profile said policy=own_pair (transfer is set too)
    bool uncertain = false;  // ruling 64: the matching line says evidence=uncertain
    // Ruling 65: the subresources the profile line names (afr_depsync_logic.h subset_of; 0 = all) and why a named subset was not used.
    uint32_t mip_mask = 0, layer_base = 0, layer_count = 0;
    const char* subset_why = "";
    uint32_t ord = 0;
    uint32_t line = 0;
    std::string sig;
    uint8_t policy = 0, when = 0;  // the match's dep::Policy / dep::When (the audit's lines)
};
bool image_precreate(MDev& md, const VkImageCreateInfo* ci, ImageDecision* dec, VkImageUsageFlags* usage_out);
void image_created(MDev& md, Wrapped* w, const VkImageCreateInfo* ci, const ImageDecision& dec);
// Ruling 68 package L (WDB_AFR_REPORT=1 only, md.dep): every image's signature and ordinal (image_precreate's), for the skeleton's
// tokens (afr_anchor_logic.h); forgotten at vkDestroyImage.
void image_sig_note(MDev& md, Wrapped* w, const ImageDecision& dec);
// dep.cpp device_created, when WDB_AFR_REPORT made the recon (not ruling 54's default recon): the lines are on (MDev::dsync_lines).
void report_on(MDev& md);
void image_sig_forget(MDev& md, Wrapped* w);
// sync.cpp submit_impl, after the second-queue rule (WDB_AFR_REPORT=1 only): the submit's place in the frame's skeleton, the
// first writes, the observed job's tracked uses, a second-queue submit's record. wait_ns: what the second-queue rule waited.
void skel_submit(MDev& md, VkQueue queue, int kind, uint32_t n, const void* subs, uint64_t wait_ns);
// objects.cpp: a debug name on an image (name rules: an image matched by name at creation time is already registered).
void on_name(MDev& md, VkObjectType type, uint64_t handle, const char* name);
// dep.cpp post-create hooks: views of tracked images, framebuffers holding them, render passes' final layouts.
void on_view(MDev& md, Wrapped* view, const VkImageViewCreateInfo* ci);
void on_framebuffer(MDev& md, Wrapped* fb, const VkFramebufferCreateInfo* ci);
void on_render_pass(MDev& md, Wrapped* rp, const uint32_t* final_layouts, uint32_t n);
// dep.cpp wrapped_dep_free: an object this module registered is released.
void forget(Wrapped* w);
// Ruling 67 as reviewed. memory.cpp, after a successful bind (R5): a binding of obj (a buffer or an image) into mem, size bytes
// (0: not known) at off; a tracked image that shares its range with another binding is never held. sync.cpp vkQueueBindSparse,
// before it (R6): a held copy-in is submitted, and the sparse binds are bindings too.
void on_bind(MDev& md, const Wrapped* obj, const Wrapped* mem, uint64_t off, uint64_t size, bool image);  // ruling 70: image or buffer
void on_bind_sparse(MDev& md, uint32_t n, const VkBindSparseInfo* info);
// memory.cpp vkDestroyImage / vkFreeMemory, before the driver's call (R1): when the image is tracked (or a tracked image is bound
// to the memory) and a job may be in flight, it is flushed and every job resolved (bounded) first.
void before_destroy_image(MDev& md, Wrapped* w);
void before_free_memory(MDev& md, Wrapped* mem);

// cmdbuf.cpp hw_vkBeginCommandBuffer: notes start (or stay off).
void begin(MDev& md, CbState* st);
// sync.cpp submit_impl, after A's half succeeded: each command buffer's notes, in batch order. kind 0: VkSubmitInfo, else 2.
// runs(ctx, cb, i): the devices that run application command buffer cb, the i-th of the submit in batch order (kRunsA | kRunsB,
// afr_depsync_logic.h); each device's copy of a noted image follows only the recordings it runs (F6). Called only for a command
// buffer that carries notes.
using RunsFn = uint8_t (*)(const void* ctx, VkCommandBuffer cb, uint32_t i);
void on_submit(MDev& md, int kind, uint32_t n, const void* subs, RunsFn runs, const void* ctx);
// sync.cpp present_afr, right after begin_present: synchronises the frame's images to the next frame's owner.
void on_present(MDev& md, const QueueEntry& qe, uint8_t owner, uint64_t frame);

// Ruling 57 (WDB_AFR_DEPSYNC_WAIT=gpu; docs/AFR.md 17.10). Nothing happens unless a GPU-waited job was ever made.
// sync.cpp submit_impl, before any queue lock: a submit whose half on a device goes to another queue than a job in flight uses
// on that device waits on the CPU until the job is resolved (counted, bounded). queue: the A queue; qb: its B queue (or null).
// Called after the submit's route is known (review F2). full: the devices whose half runs the application's recording (bit 0 A,
// bit 1 B; afr_depsync_overlap.h counts_ahead). True: it waited (the caller reads the route again).
// Ruling 67 (WDB_AFR_DEPSYNC_AT=touch): before that, a held copy-in is submitted when this submit (kind 0: VkSubmitInfo, else 2;
// n batches at subs) may touch an image of its job, would wait under the second-queue rule, or AFR is off. round: 0 on the
// submit's first call (it is counted once in the frame's submits), then 1, 2, ... after a wait.
bool before_submit(MDev& md, VkQueue queue, VkQueue qb, uint8_t full, int kind, uint32_t n, const void* subs, int round);
// Ruling 68.10 (WDB_AFR_HISTORY=own_pairs; docs/AFR.md 17.19): sync.cpp submit_impl, after before_submit's rounds (the route is
// final). A submit whose half on a device it runs on (full: bit 0 A, bit 1 B) goes to another queue than that device's latest
// same-card pair copy waits on the CPU until that copy is done (bounded; counted). Nothing happens unless a pair copy was made.
void pairs_before_submit(MDev& md, VkQueue queue, VkQueue qb, uint8_t full);
// sync.cpp vkQueueWaitIdle / vkDeviceWaitIdle: every job in flight resolved (bounded).
void drain(MDev& md);
// sync.cpp live_apply (review F1): jobs not yet resolved (0 without a job ever made). B is not put to rest while one is.
uint32_t jobs_in_flight(MDev& md);
// device.cpp before_device_destroy (after the present thread is drained) and device_destroying: drain, then join the helper.
void quiesce(MDev& md);

// Stage 2b P6 audit (afr_audit.cpp): every registered image with a known layout is copied out on both devices through its two
// channels (ch[0] produced on A, ch[1] on B; the transfer's run_side, the present queue, bounded waits), the host step makes
// the bytes visible, `sink` reads both, then both slots go back to Free. Never turns AFR off. The failing step, or null.
struct AuditRead {
    Wrapped* w;
    const uint8_t* bytes[2];  // A's and B's readback (the channel's layout)
    bool own = false;         // ruling 66: each device keeps its own copy (WDB_AFR_HISTORY=own / policy=own): a difference is expected
};
const char* audit_readback(MDev& md, const QueueEntry& qe, void (*sink)(void* ctx, const AuditRead* items, uint32_t n), void* ctx,
                           uint32_t* skip_layout, uint32_t* skip_cap, VkResult* r);

// Ruling 63, the learning run (WDB_AFR_LEARN=1 with exec=both and verify; docs/AFR.md 17.14). learning: the device is learning
// (afr_present.cpp's verify feeds it). learn_sample: one compared frame (B's handed-over frame against A's); the caller presents
// A's own picture when it differs, so a spoiled frame is not shown.
bool learning(const MDev& md);
void learn_sample(MDev& md, uint64_t frame, bool exact, bool measured, uint64_t px, uint64_t diff_px, uint32_t max_delta);
// afr_audit.cpp, after a post phase: the audit found image w different between the devices (a mismatch class). An image a
// WDB_AFR_PROFILE line left out (policy=discard) is then synchronised for good from the next present (AFR_DEP_PROFILE_PROMOTED).
void audit_differs(MDev& md, const void* w, uint64_t frame, const char* cls);

// Ruling 60 (docs/AFR.md 18.5): the audit's buffers. Each of `n` application buffers (wrappers, `size` bytes each) is copied on
// both devices into a host-visible buffer made for this call (one per device, freed after), on the present queue's halves with the
// device's pool (bounded CPU waits, as audit_readback), and `sink` reads both copies. Never turns AFR off. The failing step, or null.
struct BufRead {
    const Wrapped* w;
    uint64_t size;
    const uint8_t* bytes[2];  // A's and B's copy
};
const char* audit_buffers(MDev& md, const QueueEntry& qe, const Wrapped* const* bufs, const uint64_t* sizes, uint32_t n,
                          void (*sink)(void* ctx, const BufRead* items, uint32_t n), void* ctx, VkResult* r);

}  // namespace afr::dsync
}  // namespace wdb::mirror
