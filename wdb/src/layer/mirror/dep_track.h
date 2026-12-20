// Dependency recon (Stage 2b P5, WDB_AFR_REPORT): the record-side access log of one command buffer recording (DepLog) and the
// per-device tracker that applies the logs in submit order, closes frames at the application's present and keeps the run
// statistics. No Vulkan: objects are opaque keys (the layer passes its Wrapped*), so the whole core is unit-tested on synthetic
// event streams (tests/unit/test_dep_tracker.cpp). The layer feeds it from dep.cpp (registry, submit, present, waits) and
// dep_record.cpp (the record hooks); docs/AFR.md section 14.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

#include "layer/mirror/afr_depsync_proof.h"
#include "layer/mirror/dep_head.h"
#include "layer/mirror/dep_logic.h"

namespace wdb::mirror::dep {

// ---- record side ---------------------------------------------------------------------------------------------------------
enum class Ev : uint8_t {
    Read,     // exact read
    Write,    // exact write (kEvFull: covers the whole unit / range)
    Discard,  // contents undefined (render scope loadOp CLEAR / DONT_CARE / NONE over the full area, initialLayout UNDEFINED)
    Barrier,  // an image or buffer barrier: aux = barrier_bits()
    RpLoad,   // render pass attachment load: ops from the render pass (b), image from the framebuffer (kEvFb) or the view
    RpStore,  // render pass attachment store / resolve
};
inline constexpr uint8_t kEvFull = 1;       // Write covers the unit (images: the whole subresource; buffers: the range)
inline constexpr uint8_t kEvRender = 2;     // write of render origin (attachment store, xfb, query results, buffer marker)
inline constexpr uint8_t kEvDerived = 4;    // transfer write: render origin when its source held render data (the XferSrc read just before it)
inline constexpr uint8_t kEvOpenEnded = 8;  // buffer read without a size: touches only the segment that contains the offset
inline constexpr uint8_t kEvView = 0x10;    // res is an image view; a = render area (pack_area): Discard / Write decide "full" against it
inline constexpr uint8_t kEvFb = 0x20;      // res is a framebuffer, aux = attachment index, a = render area, b = render pass key
inline constexpr uint8_t kEvBuffer = 0x40;  // res is a buffer; a = offset, b = size (UINT64_MAX: to the end of the buffer)
inline constexpr uint8_t kEvXferSrc = 0x80; // read that is a transfer's source: never deduplicated; feeds the next kEvDerived write

inline constexpr uint64_t kWholeSize = ~0ull;
// aux of a buffer Write: b is a texel region (pack_extent) of the image read just before it (vkCmdCopyImageToBuffer), not a
// byte size; the tracker turns it into bytes with that image's texel block (the record side does not know the format).
inline constexpr uint16_t kAuxTexels = 1;
// aux of a framebuffer RpLoad / RpStore: every attachment of the framebuffer (the record side does not know how many).
inline constexpr uint16_t kAuxAllAttachments = 0xffff;
// A texel region w x h x d x layers (16 bits each, saturating).
inline uint64_t pack_extent(uint32_t w, uint32_t h, uint32_t d, uint32_t layers) {
    auto c = [](uint32_t v) { return static_cast<uint64_t>(std::min<uint32_t>(v, 0xffff)); };
    return c(w) | c(h) << 16 | c(d) << 32 | c(layers) << 48;
}

struct DepEv {
    const void* res;  // image, buffer, image view (kEvView) or framebuffer (kEvFb)
    uint64_t a, b;    // image: a = pack_range(), b = 0 or (Write) the region as pack_area() (full when it covers the mip); view / fb:
                      // a = pack_area(), b = render pass key (Rp*); buffer: offset, size (aux kAuxTexels: pack_extent())
    uint32_t pos;     // the recording's work counter at the event
    Ev kind;
    uint8_t flags;    // kEv*
    uint16_t aux;     // Barrier: barrier_bits(); Fb / Rp*: attachment index
};
static_assert(sizeof(void*) != 8 || sizeof(DepEv) == 32, "DepEv is 32 bytes");

// LogHead (the cost samples of one recording) is in dep_head.h: runtime.h needs it inline.

// The open render scope of a recording (dynamic rendering: views and store ops; legacy: the framebuffer and render pass).
struct Scope {
    static constexpr uint32_t kMax = 10;  // 8 colour + depth + stencil
    struct Att {
        const void* view;
        const void* resolve;  // resolve target view or null
        bool store;
        uint64_t info = 0;    // pack_att() of its begin event (aspects and layers), 0: the whole view
        bool keep = false;    // review F8: not stored and nothing discards it (read-only layout, storeOp STORE / NONE): no end event
    };
    Att att[kMax];
    uint32_t n = 0;
    uint64_t area = 0;
    const void* fb = nullptr;  // legacy render pass instance: framebuffer and render pass keys
    const void* rp = nullptr;
    bool suspending = false;
};

// 64-entry direct-mapped cache of reads already logged in this recording: only the first read of a recording can be a unit's
// first event, so per-draw rebinds of the same vertex / index range cost one event.
struct ReadDedup {
    struct E {
        const void* res;
        uint64_t a, b;
    };
    E e[64] = {};
    static size_t slot(const void* r, uint64_t a, uint64_t b) {
        uint64_t h = reinterpret_cast<uintptr_t>(r) * 0x9e3779b97f4a7c15ull ^ a * 0xc2b2ae3d27d4eb4full ^ b;
        return static_cast<size_t>((h >> 29) & 63);
    }
    bool seen_or_add(const void* r, uint64_t a, uint64_t b) {
        E& x = e[slot(r, a, b)];
        if (x.res == r && x.a == a && x.b == b) return true;
        x = E{r, a, b};
        return false;
    }
    void clear() {
        for (E& x : e) x = E{nullptr, 0, 0};
    }
};

// One recording's access summary. Written by the one thread recording the command buffer (Vulkan external synchronisation);
// read under Tracker::mu at submit. Capacity grows by doubling from 64 up to kMaxEvents and is kept across recordings.
struct DepLog : LogHead {
    static constexpr uint32_t kMaxEvents = 16384;
    DepEv* ev = nullptr;
    uint32_t n = 0, cap = 0;
    uint32_t noted_cap = 0;  // capacity last reported to Tracker::note_log_bytes (log_end; not reset by begin)
    uint32_t work = 0, draws = 0, dispatches = 0, xfer_cmds = 0, uav_cmds = 0, bda_cmds = 0, bindless_binds = 0;
    uint32_t push_reads = 0, push_tmpl = 0, queries = 0, timestamps = 0, query_copies = 0, dropped = 0;
    uint8_t why = 0;  // kWhy* (the reason breakdown of Stage 2a's kCbBoth)
    bool has_render = false, in_render = false, secondary = false;
    uint8_t pipe_flags[2] = {0, 0};  // graphics, compute: the bound pipeline's kFlagPipeUav | kFlagPipeBda
    uint32_t scope_colors = 0;       // colour attachments at the front of scope.att (vkCmdClearAttachments)
    uint32_t applied = 0;            // times applied at submit (written under Tracker::mu)
    Scope scope;
    ReadDedup dedup;

    DepLog() = default;
    DepLog(const DepLog&) = delete;
    DepLog& operator=(const DepLog&) = delete;
    ~DepLog();

    // Start a recording: counters and events reset, capacity kept.
    void begin(bool is_secondary, bool render_pass_continue);
    // Append one event (a repeated plain read is dropped by the dedup cache). False when it was lost to the cap or to memory.
    bool push(const DepEv& e);
    // vkCmdExecuteCommands: the secondary's events (positions offset by this recording's work counter), counters and why bits.
    void append_secondary(const DepLog& s);
    // vkCmdExecuteCommands of one secondary: its log, or null when it has none (its allocation failed, or it was recorded before
    // the tracker existed): then this recording could not be followed in full (counted as a dropped event: the proof's Unseen).
    void execute(const DepLog* s) {
        if (s) append_secondary(*s);
        else ++dropped;
    }
    size_t bytes() const { return static_cast<size_t>(cap) * sizeof(DepEv); }
};

// ---- registry descriptions (from the create / bind paths) --------------------------------------------------------------
struct MemDesc {
    uint64_t size = 0;
    uint32_t type_index = 0;
    bool host_read = false;  // A's memory type is HOST_VISIBLE | HOST_CACHED or carries a refused flag: the CPU reads it back
};
struct ImageDesc {
    uint32_t w = 1, h = 1, d = 1, mips = 1, layers = 1, samples = 1;
    uint32_t format = 0, usage = 0, flags = 0;
    uint64_t bytes = 0;      // A's memory requirement size
    uint32_t block_bytes = 4, block_w = 1, block_h = 1;  // texel block of the format (copies into buffers)
    bool swapchain = false;  // excluded: the handover, not a dependency
    // Ruling 56's proof (afr_depsync_proof.h): the layout it is created in.
    uint32_t initial_layout = 0;
};
// Render pass attachment flags (add_render_pass).
inline constexpr uint8_t kRpLoad = 1;       // loadOp or stencilLoadOp LOAD (or the subpass uses it read-only)
inline constexpr uint8_t kRpStore = 2;      // storeOp or stencilStoreOp STORE
inline constexpr uint8_t kRpInitUndef = 4;  // initialLayout UNDEFINED
inline constexpr uint8_t kRpResolve = 8;    // a resolve attachment of some subpass: written in full at the end
inline constexpr uint8_t kRpUnused = 16;    // no subpass uses it: its load and store operations are ignored, its contents kept

// ---- attachment decisions (record side and render pass creation; numbers, so no Vulkan header is needed) -------------
// A load operation that keeps the old contents: LOAD reads them, and NONE (VK_ATTACHMENT_LOAD_OP_NONE) leaves them as they were
// (with no write and storeOp NONE they survive the pass). Both are "may read" for the recon and the proof.
inline constexpr uint32_t kLoadOpLoad = 0, kLoadOpNone = 1000400000, kStoreOpStore = 0, kLayoutUndefined = 0;
inline bool load_keeps(uint32_t load_op) { return load_op == kLoadOpLoad || load_op == kLoadOpNone; }
// Review F8: what the end of a dynamic-rendering scope does to an attachment, from its storeOp and whether its layout is read-only.
// STORE in a writable layout: Write. In a read-only layout nothing can have written it, so STORE and NONE keep the contents (no
// event); only DONT_CARE may discard them. NONE in a writable layout stays a Discard: contents written in the scope are undefined.
inline constexpr uint32_t kStoreOpDontCare = 1;
enum class AttEnd : uint8_t { Write, Keep, Discard };
inline AttEnd att_end(uint32_t store_op, bool read_only_layout) {
    if (read_only_layout) return store_op == kStoreOpDontCare ? AttEnd::Discard : AttEnd::Keep;
    return store_op == kStoreOpStore ? AttEnd::Write : AttEnd::Discard;
}
// VkFormat with a stencil aspect: S8_UINT, D16_UNORM_S8_UINT, D24_UNORM_S8_UINT, D32_SFLOAT_S8_UINT.
inline bool format_has_stencil(uint32_t format) { return format >= 127 && format <= 130; }
// One legacy render pass attachment as rp_flags (dep.cpp) reads it.
struct RpAttDesc {
    uint32_t format = 0, load_op = 0, stencil_load_op = 0, store_op = 0, stencil_store_op = 0;
    uint32_t initial_layout = 0;
    bool stencil_layout_given = false;  // VkAttachmentDescriptionStencilLayout chained
    uint32_t stencil_initial_layout = 0;
    bool used = true;  // some subpass uses it (colour, input, depth / stencil or resolve)
};
inline uint8_t rp_att_flags(const RpAttDesc& d) {
    if (!d.used) return static_cast<uint8_t>(kRpLoad | kRpUnused);  // untouched by the pass: its contents survive (a may-read)
    const bool st = format_has_stencil(d.format);
    uint8_t x = 0;
    if (load_keeps(d.load_op) || d.stencil_load_op == kLoadOpLoad || (st && d.stencil_load_op == kLoadOpNone)) x |= kRpLoad;
    if (d.store_op == kStoreOpStore || d.stencil_store_op == kStoreOpStore) x |= kRpStore;
    // initialLayout UNDEFINED discards the contents only when the stencil's own initial layout (if given) is UNDEFINED as well.
    const uint32_t sil = st && d.stencil_layout_given ? d.stencil_initial_layout : d.initial_layout;
    if (d.initial_layout == kLayoutUndefined && sil == kLayoutUndefined) x |= kRpInitUndef;
    return x;
}
// The layers a render pass instance renders, counted from the view's first layer: layerCount, or with multiview the run of
// views from view 0 (a view mask with a gap counts up to the gap: fewer layers is the conservative side for a discard or a write).
inline uint32_t mask_low_run(uint32_t mask) {
    uint32_t n = 0;
    while (n < 32 && (mask >> n) & 1u) ++n;
    return n;
}
inline uint32_t rendered_layers(uint32_t layer_count, uint32_t view_mask) { return view_mask ? mask_low_run(view_mask) : layer_count; }
// b of a dynamic-rendering or vkCmdClearAttachments event on a view (Read / Discard / Write with kEvView): the aspects the
// attachment covers (0: the view's) and the layers of the view it touches. b without kAttInfo: the whole view.
inline constexpr uint64_t kAttInfo = 1ull << 63;
inline uint64_t pack_att(uint32_t aspects, uint32_t base_layer, uint32_t layers) {
    return kAttInfo | (aspects & 0xffu) | static_cast<uint64_t>(std::min<uint32_t>(base_layer, 0xffff)) << 8 |
           static_cast<uint64_t>(std::min<uint32_t>(layers, 0xffff)) << 24;
}
inline uint32_t att_aspects(uint64_t b) { return static_cast<uint32_t>(b & 0xff); }
inline uint32_t att_base_layer(uint64_t b) { return static_cast<uint32_t>((b >> 8) & 0xffff); }
inline uint32_t att_layers(uint64_t b) { return static_cast<uint32_t>((b >> 24) & 0xffff); }
// A resolved range narrowed to `count` layers from `base` (both relative to the range).
inline Range narrow_layers(Range r, uint32_t base, uint32_t count) {
    const uint32_t b = std::min(base, r.layers);
    r.base_layer += b;
    r.layers = std::min(count, r.layers - b);
    return r;
}

// ---- reports -------------------------------------------------------------------------------------------------------------
inline constexpr int64_t kNone = -1;  // printed as '-'

struct ResLine {  // AFR_DEP_RES (level 2)
    uint64_t id = 0, bytes = 0;
    bool img = true;
    Bucket bucket = Bucket::None;
    uint8_t wq = 0, rq = 0, age = 0;
    char name[64] = {};
};

struct FrameReport {  // AFR_DEP
    uint64_t frame = 0, dt_us = 0, work = 0, submits = 0, submits_off = 0;
    uint64_t cbs = 0, cb_render = 0, cb_mixed = 0, cb_xfer = 0, cb_empty = 0, cb_unknown = 0;
    uint64_t cb_both = 0, both_query = 0, both_ts = 0, both_event = 0, both_readback = 0, cb_incomplete = 0, cb_resubmit = 0;
    uint64_t both_other = 0;  // kWhyOtherForce (results tracking only; appended to the line)
    uint64_t both_bufw = 0;   // kWhyBufWrite (ruling 60; appended to the line)
    uint64_t w_render = 0, w_repl = 0;
    uint64_t e[static_cast<size_t>(Bucket::kCount)][2] = {};  // bytes per bucket, [0] images, [1] buffers
    uint64_t e_units = 0;
    uint64_t e_wq[4] = {}, e_rq[5] = {}, p_wq[4] = {};
    uint64_t e_late_early = 0;
    int64_t tail_pm = kNone;
    uint64_t old_odd = 0, old_even = 0;  // bytes of first reads of render data two or more frames old, by age parity
    uint64_t win_prev = 0, mem_repl = 0;
    uint64_t draws = 0, dispatches = 0, uav_cmds = 0, bda_cmds = 0, bindless_binds = 0, push_reads = 0, push_tmpl = 0, open_reads = 0;
    uint64_t queries = 0, timestamps = 0, query_copies = 0, readback_bytes = 0, readback_cmds = 0;
    int64_t fif = kNone, fif_block = kNone;
    uint64_t mirror_rec_us = 0, dep_rec_us = 0, rec_cmds = 0, submit_us = 0, submit_b_us = 0, present_us = 0, dep_us = 0;
    uint64_t dropped_ev = 0, unresolved = 0;
    // AFR_DEP_RES candidates (level 2), largest first.
    static constexpr uint32_t kMaxRes = 16;
    ResLine res[kMaxRes];
    uint32_t n_res = 0;

    uint64_t bytes(Bucket b) const { return e[static_cast<size_t>(b)][0] + e[static_cast<size_t>(b)][1]; }
    uint64_t observed_bytes() const { return bytes(Bucket::Read) + bytes(Bucket::Rmw); }
    uint64_t possible_bytes() const { return bytes(Bucket::Uav) + bytes(Bucket::Unk); }
};

struct TotalReport {  // AFR_DEP_TOTAL
    const char* why = "periodic";
    uint64_t frames = 0, empty_frames = 0, res_img = 0, res_mem = 0, segs = 0, seg_coarsened = 0, mem_bytes = 0, log_bytes_hwm = 0;
    uint64_t e[static_cast<size_t>(Bucket::kCount)] = {};  // bytes over the run per bucket (images + buffers)
    uint64_t win_prev = 0, mem_repl = 0;
    uint64_t obs_p50 = 0, obs_p95 = 0, obs_max = 0, pos_p50 = 0, pos_p95 = 0, pos_max = 0, obs_img_p95 = 0, pos_img_p95 = 0;
    uint64_t dt_p50_us = 0, dt_p95_us = 0;
    int64_t fif_p50 = kNone, fif_max = kNone, fif_block_p50 = kNone, fif_block_max = kNone;
    uint64_t fif_block_n = 0;
    uint64_t layer_us_p50 = 0, layer_us_p95 = 0, dep_cost_us_p50 = 0, dep_cost_us_p95 = 0, dep_us_p50 = 0, dep_us_p95 = 0;
    uint64_t lock_wait_us_max = 0;
    uint64_t cb_render = 0, cb_mixed = 0, cb_xfer = 0, cb_both = 0, both_query = 0, both_ts = 0, both_event = 0, both_readback = 0;
    uint64_t dropped_ev = 0, unresolved = 0;
    uint64_t top_rows = 0;
    uint64_t both_other = 0;
    uint64_t both_bufw = 0;
};

struct TopRow {  // AFR_DEP_TOP
    uint64_t rank = 0, id = 0, bytes = 0, edge_bytes = 0;
    bool img = true, live = true;
    char name[64] = {};
    uint32_t format = 0, w = 0, h = 0, d = 0, mips = 0, layers = 0, samples = 0, usage = 0;
    ResClass cls = ResClass::Transient;
    ResCounts c;
    uint64_t wq[4] = {}, rq[5] = {};
    int64_t first_w = kNone, last_w = kNone;
};

// ---- frame-end detection (for P8's later token site; the recon only reports it) -----------------------------------------
// Which timeline semaphore tells the application that a frame finished on the GPU: vkd3d-proton's swapchain completion
// timeline S_complete (docs/stage2b/background/vkd3d-frame-structure.md 8.1, vkd3d-on-wdb.md section 4), which its
// vkd3d-swapchain-sync thread waits for with successive values. Rule: a timeline semaphore signalled by a batch with no command
// buffers, from the thread that presents, exactly once per frame with the value going up by one, for kFrameEndRun frames in a
// row, in one of two places: the present thread's last submit before the present ("pre": vkd3d-proton 3.x, an empty batch inside
// the blit submit) or its first submit after the present ("post": the separate empty submit of older versions). A "pre"
// semaphore wins over a "post" one (an application fence signalled at the start of each frame looks like "post").
inline constexpr uint32_t kFrameEndRun = 8;
struct FrameEnd {
    bool found = false;
    const void* sem = nullptr;      // the semaphore's wrapper (the layer prints it as a handle)
    bool pre = true;                // shape: pre | post
    int64_t value_minus_frame = 0;  // signalled value minus the 0-based frame (present call) it belongs to
    uint64_t run = 0;               // frames in a row that kept the rule
    uint64_t sig_tid = 0;           // the present thread, which signals it
    uint64_t waiter_tid = 0;        // the thread that waited for it most often with successive values (0: none seen)
    uint64_t waits = 0;             // single-semaphore waits on it that succeeded (any thread)
    uint64_t waits_seq = 0;         // of those, by waiter_tid with a value above its previous one
    uint32_t waiters = 0;           // distinct threads that waited on it (up to 4 are told apart)
    uint32_t candidates = 0;        // semaphores that meet the rule now (more than one: the reported one is the first by shape, then run)
};
// One timeline signal of a submit (note_submit_signals).
struct SigNote {
    const void* sem;
    uint64_t value;
    bool empty_batch;  // the batch that signals it has no command buffers
};

// ---- the tracker ---------------------------------------------------------------------------------------------------------
// One per device (MDev::dep). Every method takes Tracker::mu (a leaf: nothing is locked under it) except the frames-in-flight
// methods (fif_mu, also a leaf) and add_costs (atomics). Reports are returned by value to the caller, which logs them after the
// lock is released (critique item 12d).
class Tracker {
public:
    using Clock = uint64_t (*)();  // monotonic ns (the layer passes mono_ns; tests a fake)

    Tracker(const Options& o, Clock now);
    ~Tracker();
    Tracker(const Tracker&) = delete;
    Tracker& operator=(const Tracker&) = delete;

    const Options& options() const { return opt_; }

    // Registry (create / bind / name / destroy paths). Keys are the layer's wrapper pointers. Unknown keys are ignored.
    void add_memory(const void* key, uint64_t id, const MemDesc& d);
    void add_image(const void* key, uint64_t id, const ImageDesc& d);  // units are allocated here (critique item 12c)
    void add_buffer(const void* key, uint64_t size);
    void bind_buffer(const void* buf, const void* mem, uint64_t off);
    void add_view(const void* key, const void* image, uint64_t packed_range);
    // n = 0: imageless. layers: VkFramebufferCreateInfo::layers (0: not known).
    void add_framebuffer(const void* key, const void* const* views, uint32_t n, uint32_t layers = 0);
    // final_layouts (VkImageLayout per attachment, may be null): ruling 56's proof follows the layout a legacy render pass leaves.
    // view_masks (per attachment, may be null): the union of the multiview masks of the subpasses that use it (0: no multiview).
    void add_render_pass(const void* key, const uint8_t* att_flags, uint32_t n, const uint32_t* final_layouts = nullptr,
                         const uint32_t* view_masks = nullptr);
    void set_name(const void* key, const char* name);
    void forget(const void* key);  // destroy: its run statistics move to the retired list when they rank
    // Ruling 68 package L (afr_anchor_logic.h): the images one access log writes (Write, RpStore or Discard on an image, a view of
    // one or a framebuffer's attachment: attachment writes, clears, copy / blit / resolve destinations), as (image key, the event's
    // work position) in log order, repeats included. Views and framebuffers the tracker does not know are skipped.
    void written_images(const DepLog& log, std::vector<std::pair<const void*, uint32_t>>* out) const;
    void note_log_bytes(size_t bytes);

    // Submit: apply each command buffer's log in submit order to the current frame. Held for the whole submit call.
    class Submit {
    public:
        // log null: the recording was not observed (cb_unknown). afr: CbState::afr (Stage 2a's kCbRender / kCbBoth / kCbBIncomplete).
        // forced: P4's submit decision for it (results tracking under an owner route), or null.
        void cb(DepLog* log, uint8_t afr, const Forced* forced = nullptr);
        ~Submit();
        Submit(Submit&& o) noexcept : t_(o.t_), lk_(std::move(o.lk_)), t1_(o.t1_) { o.t_ = nullptr; }
        Submit(const Submit&) = delete;

    private:
        friend class Tracker;
        Submit(Tracker* t, uint64_t tid);
        Tracker* t_;
        std::unique_lock<std::mutex> lk_;
        uint64_t t1_ = 0;
    };
    // queue: the submit's queue (an opaque key; ruling 56's proof breaks for an image used from two queues).
    Submit submit(uint64_t tid, const void* queue = nullptr);

    // The application's vkQueuePresentKHR: closes the frame. Fills `out` (always) and returns true when the periodic totals
    // are due (call totals() then).
    bool present(uint64_t tid, FrameReport* out);
    // Frame-end detection only (Stage 2b P8 token site with the recon off, dep.cpp fend): the frame-end part of present() and
    // the frame count; no report, no command buffer logs. Never mixed with present() on one tracker.
    void present_fend(uint64_t tid);
    // Run totals and the top table (snapshot). why: "periodic" or "destroy".
    void totals(const char* why, TotalReport* out, std::vector<TopRow>* top);

    // Frames in flight (fif_mu). At submit: the fence and the timeline values a batch signals; after the application's waits:
    // what completed and whether the wait blocked (its first A slice returned VK_TIMEOUT, or it took more than 100 us).
    void note_fence_signal(const void* fence);
    void note_timeline_signal(const void* sem, uint64_t value);
    void on_fence_done(const void* fence, bool blocked);
    // tid: the waiting thread (frame-end detection's waiter; 0 = unknown).
    void on_timeline_reached(const void* sem, uint64_t value, bool blocked, uint64_t tid = 0);
    // Every timeline signal of one submit call, in batch order (frames in flight as note_timeline_signal, and frame-end detection).
    void note_submit_signals(uint64_t tid, const SigNote* sigs, uint32_t n);
    // Frame-end detection: the current answer (false while nothing meets the rule). frame_end_changed: true once each time the
    // answer's semaphore, shape or offset changed since the last call (the layer logs AFR_DEP_FEND then).
    bool frame_end(FrameEnd* out) const;
    bool frame_end_changed(FrameEnd* out);

    // CallClock results (atomics): the layer's own time in a submit / present call and B's driver time in it.
    void add_costs(uint64_t submit_ns, uint64_t submit_b_ns, uint64_t present_ns);

    // For tests and offered interfaces (under mu).
    uint64_t frame() const;
    bool unit_state(const void* image, uint32_t unit, UnitState* out) const;
    bool resource_class(const void* key, ResClass* out) const;
    int64_t frame_of_last_render_write(const void* image, uint32_t unit) const;  // kNone when none
    // P6 when=written (afr_depsync.cpp): counters that only go up. wseq: write or discard events applied to the image (any
    // unit); useq: submits the tracker could not follow in full (an unobserved recording, dropped or unresolved events); bseq:
    // recordings with bindless binds (a shader may have written any storage image). False when the image is not tracked.
    bool write_seqs(const void* image, uint64_t* wseq, uint64_t* useq, uint64_t* bseq) const;
    // P6 automatic selection, conservative rule (DECISIONS ruling 41, afr_depsync.cpp): the image's run counts (its frame-to-frame
    // edges by the next frame's first visible access) and A's memory size. False when the image is not tracked.
    bool image_counts(const void* image, ResCounts* c, uint64_t* bytes) const;
    // Submits with a recording that bound a bindless-style set (a binding of 1024 or more descriptors, MUTABLE_EXT, or an
    // UPDATE_AFTER_BIND_POOL layout): reads through such a set are not seen (the recon's blind=descriptor_reads). Only goes up.
    uint64_t bindless_submits() const;
    // Ruling 56 (afr_depsync_proof.h): whether the image's old contents can be shown never to be used by a later frame, as of the
    // frames closed so far. False when the image is not tracked.
    bool image_proof(const void* image, ::wdb::mirror::afr::dsync::proof::Out* out) const;

private:
    struct Res;
    struct FrameAcc;
    Options opt_;
    Clock now_;
    mutable std::mutex mu_;
    std::unordered_map<const void*, Res*> map_;
    mutable const void* last_key_ = nullptr;
    mutable Res* last_res_ = nullptr;
    std::vector<Res*> work_, next_work_;  // resources with an event in the frame, plus those carried (render wrote them last frame)
    std::vector<TopRow> retired_;
    FrameAcc* acc_;
    uint64_t frame_ = 0;  // 0-based frame being built; units use frame_ + 1
    uint64_t present_tid_ = 0, last_present_ns_ = 0, period_start_ns_ = 0;
    uint64_t res_img_ = 0, res_mem_ = 0, log_bytes_hwm_ = 0;
    // Record-cost fallback when a recording had no sample.
    uint64_t sum_cmd_ns_ = 0, sum_cmd_samples_ = 0, sum_hook_ns_ = 0, sum_hook_samples_ = 0;
    uint64_t lock_wait_max_ns_ = 0;
    // Run totals.
    struct Run;
    Run* run_;
    // Frames in flight.
    mutable std::mutex fif_mu_;
    struct Fif;
    Fif* fif_;
    std::atomic<uint64_t> frame_pub_{0};  // frame_ for the fif methods (they do not take mu)
    std::atomic<uint64_t> c_submit_ns_{0}, c_submit_b_ns_{0}, c_present_ns_{0};

    Res* find(const void* key) const;
    void free_res(Res* r);
    void retire(Res* r);
    void list(Res* r);
    void apply(DepLog& log, uint8_t afr, const Forced* forced);
    void apply_event(const DepEv& e, uint32_t base, bool& xsrc_render);
    void apply_one(const DepEv& e, uint32_t base, bool& xsrc_render);
    void feed_proof(Res* img, const DepEv& e, Ev kind, Acc a, const Range& rr, bool area_ev, bool region_ev, bool full, bool init_undef,
                    uint32_t cur, uint32_t pos);
    uint64_t useq_ = 0, bseq_ = 0;  // write_seqs (under mu)
    const void* cur_queue_ = nullptr;  // the queue of the submit being applied (under mu)
    Res* last_src_img_ = nullptr;  // the image of the latest transfer-source read being applied (kAuxTexels; ruling 43's copy source)
    // Ruling 43 (under mu, reset at each close): last_rw_, the latest image render wrote in the frame; pres_tent_, the image that
    // was last_rw_ when a presentation image was then written by a non-transfer (cleared by any later render write).
    Res* last_rw_ = nullptr;
    Res* pres_tent_ = nullptr;
    void close_frame(FrameReport* out);
    TopRow top_row(const Res* r) const;
    void fe_note(const SigNote& g, bool pre, uint64_t frame);  // frame-end detection, under fif_mu
};

}  // namespace wdb::mirror::dep
