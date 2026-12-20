// AFR Stage 2b P6, first runtime cut: profile-driven dependency synchronisation at present (afr_depsync.h).
#include "layer/mirror/btrace.h"
#include "layer/mirror/afr_depsync.h"

#include <algorithm>
#include <cerrno>
#include <unistd.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <optional>
#include <thread>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <shared_mutex>
#include <stdexcept>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "common/config.h"
#include "common/log.h"
#include "generated/enum_strings.h"
#include "layer/mirror/afr.h"
#include "layer/mirror/afr_anchor_logic.h"
#include "layer/mirror/afr_audit.h"
#include "layer/mirror/afr_dep_logic.h"
#include "layer/mirror/afr_dep_profile.h"
#include "layer/mirror/afr_depsync_free.h"
#include "layer/mirror/afr_depsync_logic.h"
#include "layer/mirror/afr_depsync_overlap.h"
#include "layer/mirror/afr_depsync_touch.h"
#include "layer/mirror/afr_learn_logic.h"
#include "layer/mirror/afr_own_history.h"
#include "layer/mirror/dep_track.h"
#include "layer/mirror/icd.h"
#include "layer/mirror/state.h"
#include "layer/mirror/syncstate.h"
#include "layer/mirror/xfer.h"

namespace wdb::mirror {

namespace afr::dsync {

struct ProfileRef {
    dep::Profile p;
};

namespace {

unsigned long long u(uint64_t v) { return static_cast<unsigned long long>(v); }
uint32_t dev_no(const MDev& md) { return md.data ? md.data->index : 0; }

// One tracked image: policy transfer (active from creation), or an auto candidate (active once promoted).
struct Img {
    MDev* md = nullptr;
    Wrapped* w = nullptr;
    xfer::Channel* ch[2] = {nullptr, nullptr};  // [from]: 0 = A -> B, 1 = B -> A
    uint32_t layout = kLayoutUnknown;           // as the application's submitted work leaves it (VkImageLayout)
    uint32_t line = 0;                          // the profile line that matched (0: auto)
    uint64_t bytes = 0;
    uint64_t syncs = 0;
    std::string sig;
    uint32_t ord = 0;
    xfer::Shape shape;
    // Second cut (fields below: under Dev::pool_mu, the present's lock).
    bool active = false;     // has its channels: synchronised at presents
    bool candidate = false;  // WDB_AFR_DEPSYNC=auto: may be promoted
    bool refused = false;    // a promotion's channels could not be made: never retried
    bool always = false;     // the rule says when=always
    bool storage = false;    // STORAGE usage: a bindless bind may have written it
    bool seen = false;       // seen_* hold the recon's counters as of the last present
    uint8_t cur = dep::kDevBoth;  // devices holding its newest contents (dep::Currency::cur)
    uint32_t dev_layout[2] = {kLayoutUnknown, kLayoutUnknown};  // the layout each device's copy is in
    uint64_t seen_w = 0, seen_u = 0, seen_b = 0;
    const char* why = nullptr;  // the promotion's recon class
    bool learned = false;       // its learning window was opened (once)
    uint64_t learn_end = 0;     // the present at which an unclassified learning image loses its channels
    bool audited = false;       // Stage 2b P6 audit (afr_audit.cpp) registered it: its channels stay while the image lives
    const char* first = nullptr;  // ruling 41: what the promotion's rule saw (cons_verdict first; "class" under rule=reads)
    // Ruling 43: the conservative verdict found it presented (first=presented) and did not select it. pseen / pseen_w: its write
    // counter at the last present, for presented_bytes_saved (an owner change after the owner wrote it).
    bool pres_skip = false, pseen = false;
    uint64_t pseen_w = 0;
    // Ruling 56 (rule=exact): the proof left it out (logged once, state=proved); the present it was first looked at (measure-only
    // mode's stand-in for the learning window).
    bool proof_left = false;
    uint64_t first_scan = UINT64_MAX;
    ::wdb::mirror::afr::dsync::proof::Out proof;  // as of the last selection (the lines' proof= / proof_ok=)
    // Ruling 63. Learning run: the candidate's index in the learning table (-1: not admitted). Owner mode with a profile: a
    // policy=discard line left it out (left: followed for layouts, never selected); audit_hit: the audit found it different
    // (set by audit_differs, acted on at the next present); prof_promoted: synchronised for good since.
    int32_t lidx = -1;
    uint32_t lseen = 0, lwrit = 0;  // the learning run: presents looked at since its selection, and those after a write
    bool left = false, prof_promoted = false, left_counted = false;
    std::atomic<bool> audit_hit{false};
    const char* audit_cls = "";
    // Ruling 66 (under pool_mu): how often each device wrote it in its own frames; kept own (nothing copied any more); a profile
    // line said policy=own.
    own::Freq ofreq;
    own::State ost = own::State::Sync;
    bool own_forced = false;
    bool heal_refused = false;  // ruling 64 (b): its repair channel could not be made (counted once)
    // Ruling 67 as reviewed. partial (R4): a layout note ever covered less than the whole image (set at recording, so the decision
    // treats it as shader-readable from then on). Under g_mu (R5 / R6): sparse; bound (by a bind the layer saw: mem, bind_off,
    // bind_size); aliased (its range overlaps another binding of that memory, or the memory has more bindings than kept).
    std::atomic<bool> partial{false};
    // Ruling 70: akind, the strongest overlap seen (touch::AliasKind; aliased == akind != None); linear: VK_IMAGE_TILING_LINEAR.
    bool sparse = false, bound = false, aliased = false, linear = false, external = false;  // external: review 5 F7
    touch::AliasKind akind = touch::AliasKind::None;
    const void* mem = nullptr;
    uint64_t bind_off = 0, bind_size = 0;
    // R5's evidence, for AFR_DEP_ALIAS (once per image): why it counts as aliased and the other binding's range.
    const char* alias_why = nullptr;
    uint64_t alias_off = 0, alias_size = 0;
    bool alias_logged = false;
    // Ruling 68.10 (under pool_mu): a half of a ping-pong pair (WDB_AFR_HISTORY=own_pairs / policy=own_pair). pst: kPair* below;
    // partner: the other half's wrapper (looked up in g_img: it may be destroyed first); pwriter: the device that writes this half;
    // pair_forced: its profile line said policy=own_pair; pair_bad: a static refusal (own::PairWhy, from the create info); cflags:
    // the create flags.
    uint8_t pst = 0;
    const void* partner = nullptr;
    uint32_t pwriter = 0;
    bool pair_forced = false;
    uint8_t pair_bad = 0;
    uint32_t cflags = 0;
    // Review 4 N1 / P1 (under g_mu, set with pool_mu held too): the application is destroying the image or freeing its memory. It
    // is out of Dev::imgs (no later present collects it into a job, a pair copy or an audit) and still in g_img until forget, so a
    // drain before the driver's call still submits a held copy-in that names it (the image is alive until then).
    bool dying = false;
    // Ruling 68.10a (under pool_mu): the recon's read-edge counter (dep::ResCounts::e_read) at the last present looked at.
    uint32_t seen_er = 0;
    bool er_known = false;
};
constexpr uint8_t kPairNone = 0, kPairPending = 1, kPairOwn = 2, kPairBroken = 3, kPairRefused = 4;
struct FbRec {
    std::vector<const void*> views;
};
struct RpRec {
    std::vector<uint32_t> final_layouts;
};

// Process-wide registry, keyed by the application's wrappers (unique for their lifetime). g_mu: writers (create, destroy,
// submit) exclusive, the record hooks shared. A leaf lock: no Vulkan call is made under it.
std::shared_mutex g_mu;
std::unordered_map<const void*, Img*> g_img;
std::unordered_map<const void*, const void*> g_view;  // view -> image (tracked images only)
std::unordered_map<const void*, FbRec> g_fb;          // framebuffers holding a tracked image's view
std::unordered_map<const void*, RpRec> g_rp;          // every render pass, while a device has P6 state
// Review R4: views of a tracked image that cover only part of it (a render pass on one makes the image `partial`).
std::unordered_map<const void*, bool> g_view_part;
// Review R5: every binding into a memory object of a device with P6 state (on_bind, on_bind_sparse), so that a tracked image
// whose range overlaps another resource's is known (aliased). Bindings of destroyed buffers stay until the memory is freed
// (a stale one can only make an image aliased: never held). More than kMemBinds bindings: crowded (every tracked image in it
// aliased). imgs: the tracked images bound into it.
struct MemBind {
    const void* obj;
    uint64_t off, size;
    bool image;  // ruling 70: the bound object is an image (else a buffer)
};
struct MemRec {
    std::vector<MemBind> b;
    std::vector<Img*> imgs;
    bool crowded = false;
};
constexpr size_t kMemBinds = 256;
std::unordered_map<const void*, MemRec> g_mem;

}  // namespace

struct Learn;  // ruling 63, the learning run's state (below)

namespace {
// Ruling 68 package L (WDB_AFR_REPORT=1 only): every image's signature and ordinal (image_precreate's), for the tokens.
std::mutex g_sig_mu;  // a leaf
std::unordered_map<const void*, std::pair<std::string, uint32_t>> g_sig;
}  // namespace

// Ruling 68 package L, per device (Dev::sk, under Dev::skel_mu; WDB_AFR_REPORT=1 only): what the game-session lines print
// (AFR_DEP_SKEL, AFR_DEP_JOBPOS, AFR_DEP_GPUPOS, AFR_DEP_XQ, AFR_DEP_PAIR, AFR_DEP_FIRSTW; docs/MIRROR_LOG_FORMAT.md).
struct SkelSt {
    struct Q {
        const void* q = nullptr;
        ::wdb::mirror::afr::anchor::Skeleton s;
        std::vector<uint32_t> t_us;  // CPU time of each skeleton submit after the last present (GPUPOS clock=cpu)
    };
    std::vector<Q> qs;                     // this frame's skeleton per queue
    std::unordered_set<const void*> seen;  // images written so far in the frame
    const void* main_q = nullptr;          // the queue of the last present (XQ: the others)
    uint64_t frame_t0 = 0, frame_work = 0, frames = 0;
    ::wdb::mirror::afr::anchor::Stability stab;
    ::wdb::mirror::afr::anchor::Rate skel_rate[2];
    ::wdb::mirror::afr::anchor::Skeleton last[2];  // the last skeleton of each owner (why=destroy)
    bool have_last[2] = {false, false};
    // FIRSTW (tracked images): per frame the first / last write's skeleton index and work ordinal, folded at each present.
    struct FW {
        uint32_t hf[64] = {}, hl[64] = {}, hn[64] = {}, pf[101] = {}, pl[101] = {};
        uint64_t frames = 0, of = 0, ol = 0;
        int32_t cf = -1, cl = -1;
        bool w = false;
    };
    std::unordered_map<const void*, FW> fw;
    // PAIR (tracked images): frames of each owner in which it was written.
    struct PW {
        uint64_t writ[2] = {0, 0};
    };
    std::unordered_map<const void*, PW> pw;
    uint64_t owner_frames[2] = {0, 0};
    struct PairSeen {
        std::string state, tail;  // the state last printed and its line's fields (re-printed with why=destroy)
        bool destroyed = false;
    };
    std::unordered_map<std::string, PairSeen> pair_state;  // sig -> what was last printed
    // JOBPOS: the job whose reader frame is being observed (set by present_gpu, printed at the next present).
    struct JO {
        bool on = false, any = false;
        uint64_t frame = 0, seq = 0;
        const void* job = nullptr;
        const void* q = nullptr;
        uint32_t to = 0, n = 0, blind_before = 0;
        const void* img[64] = {};
        std::string sig[64];
        uint32_t ord[64] = {}, layout[64] = {};
        int32_t fs[64] = {}, fc[64] = {};
        const char* kind[64] = {};
    };
    JO jo;
    uint64_t jobs = 0;
    ::wdb::mirror::afr::anchor::Rate jo_rate;
    // XQ: the other queues' submits of a sampled frame.
    struct XR {
        const void* q;
        uint32_t at_main;
        int may;
        const char* why;
        uint64_t wait_us;
    };
    std::vector<XR> xq;
    uint64_t xq_dropped = 0;
};

// Per device (AfrDev::dsync).
struct Dev {
    std::shared_ptr<const ProfileRef> profile;
    std::mutex key_mu;  // ordinals per signature (the spec's KeyState)
    std::unordered_map<std::string, uint32_t> next_ord;
    std::vector<Img*> imgs;  // under g_mu
    // The layer's own pools per queue family, made at the first present on that family (as the handover's).
    struct Pool {
        uint32_t family = UINT32_MAX;
        VkCommandPool pool[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
        VkCommandBuffer cb[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
        VkFence fence[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
        bool lost[2] = {false, false};  // a fence that did not signal in time: never reused, destroyed after B's drain
        // Ruling 57 (wait=gpu): per ring entry and device, the job's command buffer and fence (made at the first job on this
        // family). glost: the helper saw that fence time out (the entry is never reused: fence_lost).
        VkCommandBuffer gcb[overlap::kRingMax][2] = {};
        VkFence gfence[overlap::kRingMax][2] = {};
        bool gmade = false;
        std::atomic<bool> glost[overlap::kRingMax][2] = {};
    };
    std::mutex pool_mu;  // held across a whole present's transfer (presents of one device are serialised by it)
    std::deque<Pool> pools;  // a deque: the helper thread keeps pointers into it while a present may add a family
    // Statistics (AFR_DEP_SYNC_TOTAL).
    std::atomic<uint64_t> syncs{0}, images{0}, bytes{0}, ns{0}, ns_max{0}, fails{0};
    // Where a transfer's time goes, per direction ([from]: 0 a->b, 1 b->a): the source device's copy-out (submit + CPU fence
    // wait), the host step (the bus: memcpy between the channels' host memory, nothing on a shared host pointer), the reader's
    // copy-in (submit + CPU fence wait). Sum and count (AFR_DEP_SYNC_TOTAL dir_*; ruling 54's cost measurement).
    std::atomic<uint64_t> dir_n[2] = {}, dir_out_ns[2] = {}, dir_host_ns[2] = {}, dir_in_ns[2] = {}, dir_images[2] = {};
    std::atomic<uint64_t> skip[5] = {};
    std::atomic<uint64_t> skip_layout{0};  // an image left out of a due transfer: its layout is not known
    std::atomic<uint64_t> skip_cap{0};     // ... more than kMaxItems tracked images
    std::atomic<uint64_t> layout_fixes{0};  // F6: images the layer moved to the next frame's layout on the device holding them
    std::atomic<uint64_t> tracked{0}, refused{0}, overflow{0};
    // Second cut.
    Mode mode = Mode::Off;
    size_t scan = 0;  // promote's round-robin position in imgs (under pool_mu)
    size_t left_scan = 0;  // ... and among the images the proof left out
    std::vector<std::string> frozen, frozen_gone;  // AFR_DEP_AUTO_PROFILE lines: promoted images (frozen_gone: destroyed ones, under g_mu)
    std::atomic<uint64_t> skip_current{0};  // images a due transfer left out: the reader's copy was current (when=written)
    std::atomic<uint64_t> syncs_none{0};    // owner changes at which every image was current: nothing copied
    std::atomic<uint64_t> diverged{0}, candidates{0}, promotions{0}, promo_refused{0}, learning{0}, dropped{0};
    // Ruling 41 (under pool_mu unless atomic). knob: WDB_TEST_DEPSYNC_RULE; rule: the rule in use; blind: declared (sticky).
    RuleKnob knob = RuleKnob::Auto;
    Rule rule = Rule::Reads;
    bool blind = false;
    int64_t blind_frame = -1;
    // measure: auto with B unable to take transfers (AFR off at creation, exec=both, no transport): no usage edits, no channels,
    // no copies; the selection is only logged (state=would_promote) and the transfers it would make are counted.
    bool measure = false;
    Pattern pattern;     // measure: the owner pattern the would-transfers follow
    uint64_t mframe = 0;  // measure under WDB_MODE=mirror: presents counted here (no AFR frame counter)
    std::atomic<uint64_t> sel_reads{0}, sel_cons{0};
    // Ruling 43 (under pool_mu): WDB_AFR_DEPSYNC_PRESENTED=sync; presented images not selected; the bytes not transferred
    // because of it (each owner change after the owner wrote one, A's memory size; in measure-only mode as in AFR).
    bool sync_presented = false;
    uint64_t pres_skipped = 0, pres_saved_bytes = 0, pres_saved_n = 0;
    uint64_t would_syncs = 0, would_images = 0, would_bytes = 0, would_owner_changes = 0;
    // Ruling 56 (under pool_mu): images the proof left out; images promoted because the proof broke after it had left them out.
    uint64_t proof_left = 0, proof_promoted = 0;
    // Ruling 63 (under pool_mu unless atomic). learn: the learning run (exec=both); lrn its state. Owner mode with a profile:
    // images a policy=discard line left out, their bytes (A's memory size, at their first look), the transfers not made because
    // of it (an owner change after the owner wrote one) and their bytes, images the audit promoted, the periodic line's frame.
    bool learn = false;
    Learn* lrn = nullptr;
    // Ruling 66 (under pool_mu): WDB_AFR_HISTORY; images kept own and their bytes (each image's slot size, once); the transfers not
    // made because of it (an owner change at which one was due) and their bytes. Ruling 64: WDB_AFR_PROFILE_UNCERTAIN=discard.
    own::Knob hist = own::Knob::Sync;
    uint64_t own_images = 0, own_bytes = 0, own_saved_n = 0, own_saved_bytes = 0;
    // Ruling 68.10 (pairs_*; under pool_mu unless atomic). PairRes: per queue family, each device's command pool and two command
    // buffers / fences for the same-card copies (made at the first copy on that family). pair_mu (leaf): what the submit hook reads,
    // pq[dev] / pfence[dev] the latest same-card copy submitted on that device (pending: not yet seen done).
    struct PairRes {
        uint32_t family = UINT32_MAX;
        bool made = false, failed = false;
        VkCommandPool pool[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
        VkCommandBuffer cb[2][2] = {};
        VkFence fence[2][2] = {};
        bool sub[2][2] = {};   // submitted, not yet seen done (its command buffer may not be reused)
        bool lost[2][2] = {};  // a wait timed out: never reused, destroyed after the devices' drain
        uint32_t next[2] = {0, 0};
    };
    std::deque<PairRes> pres;
    bool pairs_any = false;      // a pair was ever made (destroy: settle the copies)
    std::atomic<bool> pair_live{false};  // a same-card copy may be in flight (the submit hook's fast path)
    std::mutex pair_mu;
    VkQueue pq[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    VkFence pfence[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    bool ppending[2] = {false, false};
    uint64_t pairs_made = 0, pair_refused = 0, pair_broken = 0, pair_dissolved = 0, pair_idle = 0, pair_fails = 0, pair_bytes = 0;
    uint64_t pair_logged[static_cast<int>(own::PairWhy::kCount)] = {};  // AFR_DEP_OWNPAIR refusals logged per reason (at most 8 each)
    std::atomic<uint64_t> pair_copies{0}, pair_xq{0}, pair_xq_ns{0}, pair_reuse_waits{0};
    // Test only (a WARN when set): WDB_TEST_OWN_PAIR_FAULT=skip (no same-card copy is made once a pair is own) | cross (a pair
    // kept own is still synchronised across the cards): the negative controls of the picture check (bench 31).
    uint8_t test_pair_fault = 0;
    bool unc_discard = false;
    std::atomic<uint64_t> prof_left{0};
    uint64_t prof_left_bytes = 0, prof_saved_n = 0, prof_saved_bytes = 0, prof_promoted = 0, period_frame = 0;

    // Ruling 57: the overlapped copy (WDB_AFR_DEPSYNC_WAIT=gpu; afr_depsync_overlap.h). knob: what was asked; fb: why gpu is not
    // in use (None: in use, or cpu asked). sem[d]: device d's timeline semaphore, waited for by d's copy-ins; book[d] its values.
    overlap::Wait knob_wait = overlap::Wait::Cpu;
    std::atomic<uint8_t> fb{0};  // overlap::Fallback
    VkSemaphore sem[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    bool sem_made = false;  // under pool_mu
    struct Job {
        uint64_t seq = 0, frame = 0, v = 0;
        uint32_t k = 0, from = 0, to = 1, n = 0, skipped = 0, slot = 0;
        xfer::Channel* ch[64] = {};
        uint64_t img_bytes[64] = {};
        VkFence fence[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
        Pool* pool = nullptr;
        VkQueue q[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};  // the queue each device's copy went to (the second-queue rule)
        const char* present_step = nullptr;  // the present's own failure (the copy-in's record or submit)
        VkResult present_r = VK_SUCCESS;
        overlap::Outcome o;
        uint64_t t0 = 0, t_out = 0, t_present = 0;  // present start, copy-out submitted, present done
        std::atomic<uint64_t> t_first_sub{0};       // the application's first submit on the reader's queue after the present
        bool signalled_flag = false;                // under job_mu: the value was signalled (or given up)
        // Ruling 67 (afr_depsync_touch.h; under job_mu unless noted). in: the copy-in's state (Held: recorded, not submitted); why:
        // what submitted it; img: the job's images (wrappers: the touch decision looks them up in g_img); hq / hcb: where the held
        // copy-in goes (written by the present before the job is published); land: the frame's application submits before it
        // landed; frame_subs: the frame's submits (known when the next present closes the frame); line: AFR_DEP_SYNC, printed by
        // whichever of the helper (line_ready) and the closing present (closed) comes second.
        touch::In in = touch::In::Start;
        touch::Why why = touch::Why::Start;
        const void* img[64] = {};
        QueueEntry hq{};
        VkCommandBuffer hcb = VK_NULL_HANDLE;
        uint64_t t_hold = 0, held_ns = 0;
        uint32_t land = 0, frame_subs = 0;
        bool closed = false, line_ready = false;
        const char* flush_step = nullptr;  // the flush's own failure (logged by the flush)
        uint32_t land_skel = 0;             // ruling 68 package L: the skeleton submits before it landed (JOBPOS flush_at)
        bool cancelled = false;             // review 4 N1: a flush cancelled the held copy-in (an image it names was destroyed)
        char line[768] = {};
    };
    std::mutex job_mu;  // leaf: no Vulkan call, no other lock under it
    std::condition_variable job_cv;
    overlap::Ring ring;             // under job_mu
    overlap::Book book[2];          // under job_mu
    Job jobs[overlap::kRingMax];
    uint32_t job_from[overlap::kRingMax] = {}, job_slot[overlap::kRingMax] = {};  // under job_mu: each entry's direction and slot
    uint32_t slots_dir = 1;          // transport slots per channel (overlap::slots_per_dir of ring.n)
    uint64_t dir_jobs[2] = {};       // under pool_mu: jobs made per direction (each rotates over its slots)
    std::deque<Job*> fifo;          // under job_mu: jobs for the helper, in order
    uint64_t done_seq = 0;          // under job_mu: jobs resolved (they resolve in order)
    bool stop = false;              // under job_mu
    std::thread helper;
    std::atomic<bool> any_job{false};  // a job was ever made (the submit hook's fast path)
    std::atomic<uint64_t> ov_syncs{0}, ov_bp{0}, ov_bp_ns{0}, ov_xq{0}, ov_xq_ns{0}, ov_present_ns{0}, ov_ahead_n{0}, ov_ahead_ns{0}, ov_ahead_max{0};
    std::atomic<uint64_t> ov_fallback_syncs{0}, ov_drains{0}, ov_drain_ns{0}, ov_unsignalled{0};
    std::atomic<uint64_t> ov_job_ns{0}, ov_job_max{0};  // review F9: the jobs' wall time (AFR_DEP_SYNC_TOTAL job_us_avg / job_us_max)
    std::atomic<uint64_t> ov_kept{0};  // review F5: images whose channels were kept at a drain timeout (leaked)
    // Test only (a WARN when set): WDB_TEST_DSYNC_HOLD_MS, the helper sleeps that long before it waits for each copy-out (a late
    // copy: back-pressure, second-queue waits, teardown and idle calls with a copy in flight); WDB_TEST_DSYNC_FAIL=<n>, the n-th
    // job's (from 1) host step fails (the failure path without a hung device).
    uint32_t test_hold_ms = 0;
    uint64_t test_fail_job = 0;
    uint64_t test_throw_job = 0;  // WDB_TEST_DSYNC_FAIL=throw:<n>: process() throws in the n-th job (review F6)
    // Ruling 67 (WDB_AFR_DEPSYNC_AT; afr_depsync_touch.h). wait_asked: WDB_AFR_DEPSYNC_WAIT as given (auto by default); at: in use
    // (touch needs gpu); at_knob: asked. held: the job whose copy-in is held (at most one: it is submitted at the next present at the
    // latest, before that present makes a job). hold_mu serialises the flushes (lock order pool_mu -> hold_mu -> a queue's lock; the
    // helper takes hold_mu with nothing held). fsub: the application's submits since the last present. last_job (under job_mu):
    // the newest job, whose frame the next present closes.
    overlap::Wait wait_asked = overlap::Wait::Auto;
    touch::At at = touch::At::Start, at_knob = touch::At::Start;
    std::mutex hold_mu;
    std::atomic<Job*> held{nullptr};
    std::atomic<uint32_t> fsub{0};
    Job* last_job = nullptr;
    std::atomic<uint64_t> fl_n[static_cast<int>(touch::Why::kCount)] = {};
    std::atomic<uint64_t> fl_undecided{0}, fl_held_ns{0}, fl_held_max{0}, fl_land_sum{0}, fl_subs_sum{0}, fl_closed{0}, fl_land_first{0}, fl_land_last{0};
    // Ruling 67 as reviewed: drains ahead of a driver destroy / free of a job image or its memory (R1); jobs not held (R5 / R6,
    // indexed by touch::NoHold); flushes after a job image was destroyed (must stay 0: a held copy-in naming a destroyed image).
    std::atomic<uint64_t> destroy_drains{0}, nohold_n[5] = {}, fl_after_destroy{0};
    std::atomic<uint64_t> hold_alias_buffer{0};  // ruling 70: jobs held although a buffer overlaps a (non-linear) job image
    // Ruling 68 package L (WDB_AFR_REPORT=1 only: null otherwise, and every hook returns at once). skel_mu: g_mu (shared),
    // g_sig_mu, the recon tracker's lock and job_mu may be taken under it (lock order pool_mu -> skel_mu). skel_main_n: the
    // skeleton submits of the frame so far on the last present's queue (a flush's flush_at).
    std::mutex skel_mu;
    std::unique_ptr<SkelSt> sk;
    std::atomic<uint32_t> skel_main_n{0};
};

namespace {

Dev* dev_of(const MDev& md) { return md.afr ? md.afr->dsync : md.dsync_measure; }
bool drain_jobs(MDev& md, Dev& d);  // ruling 57 (below)
bool flush_held(MDev& md, Dev& d, touch::Why why);  // ruling 67 (below)
// Ruling 68 package L (below; no-ops unless WDB_AFR_REPORT=1).
void skel_present(MDev& md, Dev& d, const void* queue, uint8_t owner, uint64_t frame);
void skel_job_start(MDev& md, Dev& d, const void* job, const void* queue, uint64_t frame, uint64_t seq, uint32_t to, Img* const* imgs, uint32_t n);
void skel_forget(MDev& md, Dev& d, const void* w, const std::string& sig, uint32_t ord);
void skel_destroy(MDev& md, Dev& d);
void note_kept(MDev& md, Dev& d, const Img* im, const char* why);  // review F5 (below)
uint64_t ns_of(const std::atomic<uint64_t>& a) { return a.load(std::memory_order_relaxed); }
void add_max(std::atomic<uint64_t>& mx, uint64_t v) {
    uint64_t m = mx.load(std::memory_order_relaxed);
    while (v > m && !mx.compare_exchange_weak(m, v, std::memory_order_relaxed)) {
    }
}


uint64_t dir_avg_us(const std::atomic<uint64_t>& ns, const std::atomic<uint64_t>& n) {
    const uint64_t c = n.load();
    return c ? ns.load() / c / 1000 : 0;
}

const char* fmt_name(VkFormat f) {
    const char* n = gen::enum_name_VkFormat(static_cast<int64_t>(f));
    if (n && std::strncmp(n, "VK_FORMAT_", 10) == 0) return n + 10;
    return n;
}

// Ruling 68.10: what refuses an image as a half of a ping-pong pair from its create info and its profile line alone.
bool planar_format(VkFormat f) {
    const auto v = static_cast<uint32_t>(f);
    return (v >= 1000156002u && v <= 1000156033u && v != 1000156006u && v != 1000156016u && v != 1000156026u) || (v >= 1000330000u && v <= 1000330003u);
}
own::PairWhy pair_static(const VkImageCreateInfo* ci, const ImageDecision& dec) {
    constexpr VkImageCreateFlags kSparse = VK_IMAGE_CREATE_SPARSE_BINDING_BIT | VK_IMAGE_CREATE_SPARSE_RESIDENCY_BIT | VK_IMAGE_CREATE_SPARSE_ALIASED_BIT;
    if (ci->flags & kSparse) return own::PairWhy::Sparse;
    if (ci->flags & VK_IMAGE_CREATE_ALIAS_BIT) return own::PairWhy::Alias;
    if (planar_format(ci->format) || (ci->flags & VK_IMAGE_CREATE_DISJOINT_BIT)) return own::PairWhy::Planar;
    if (dec.mip_mask || dec.layer_count) return own::PairWhy::Partial;  // ruling 65: the profile names a subset
    if (dec.own || dec.always) return own::PairWhy::Profile;          // policy=own (in place) or when=always (writes not visible)
    return own::PairWhy::Pair;
}

dep::ImageDesc desc_of(const VkImageCreateInfo* ci) {
    dep::ImageDesc d;
    d.type = static_cast<uint32_t>(ci->imageType);
    d.format = static_cast<uint32_t>(ci->format);
    d.w = ci->extent.width;
    d.h = ci->extent.height;
    d.d = ci->extent.depth;
    d.mips = ci->mipLevels;
    d.layers = ci->arrayLayers;
    d.samples = static_cast<uint32_t>(ci->samples);
    d.usage = ci->usage;
    d.flags = ci->flags;
    d.tiling = static_cast<uint32_t>(ci->tiling);
    d.sharing = static_cast<uint32_t>(ci->sharingMode);
    return d;
}

// The two transport channels of an image (client "dep"). False with *step / *r.
// ab_only (ruling 64's wider repair): only the A -> B channel. A channel that exists already is kept.
bool make_channels(MDev& md, Img* im, const char** step, VkResult* r, bool ab_only = false) {
    for (uint32_t from = 0; from < (ab_only ? 1u : 2u) && !*step; ++from) {
        if (im->ch[from]) continue;
        xfer::ChannelDesc cd;
        cd.shape = im->shape;
        cd.dir = from == 0 ? xfer::Dir::AtoB : xfer::Dir::BtoA;
        cd.slots = md.afr && md.afr->dsync ? md.afr->dsync->slots_dir : 1;  // ruling 57: more than one only with WDB_TEST_DSYNC_RING=3|4
        cd.client = "dep";
        cd.tag = reinterpret_cast<uintptr_t>(im->w);
        im->ch[from] = xfer::create(md, cd, step, r);
        if (!im->ch[from] && !*step) *step = "create";
    }
    if (*step) return false;
    im->bytes = xfer::slot_bytes(*im->ch[0]);
    if (!ab_only) im->active = true;
    return true;
}

// A destroy of a B handle through b_defer (invariant 22), as afr_present.cpp's b_release.
template <class H, class PFN>
void b_rel(MDev& md, PFN fn, H h, bool teardown) {
    if (!h || !fn) return;
    const Deferred e = deferred_destroy(fn, h, nullptr);
    if (teardown && !md.b_usable() && !md.deferred.settled()) {
        if (md.deferred.push(e)) return;
    } else if (b_defer(md, e)) {
        return;
    }
    fn(md.dev[1], h, nullptr);
}

// keep: a job in flight may still hold the channels (drain_jobs timed out, review F5): they are left alive (leaked, counted in
// AFR_DEP_SYNC_TOTAL channels_kept), never freed under the helper.
void destroy_img(Img* im, bool teardown, bool keep = false) {
    for (xfer::Channel*& c : im->ch)
        if (c) {
            if (!keep) xfer::destroy(*im->md, c, xfer::kBusyNone, teardown);  // every transfer is waited for before its present returns
            c = nullptr;
        }
    delete im;
}

}  // namespace

// Ruling 63, the learning run (defined after the selection, below).
namespace {
void learn_init(MDev& md, Dev& d);
void learn_present(MDev& md, Dev& d, const QueueEntry& qe, uint64_t frame);
void learn_finish(MDev& md, Dev& d, const char* why);
void learn_free(Dev& d);
void profile_present(MDev& md, Dev& d, uint64_t frame);
void pairs_settle(MDev& md, Dev& d);  // ruling 68.10 (below)
void pairs_free(MDev& md, Dev& d);
void pairs_total(MDev& md, const Dev& d);
}  // namespace

std::shared_ptr<const ProfileRef> load_profile(const Config& cfg) {
    const std::string path = cfg.get_string("WDB_AFR_PROFILE");
    if (path.empty()) return nullptr;
    std::ifstream f(path, std::ios::binary);
    if (!f) {
        WDB_LOG_ERROR("AFR_PROFILE state=error reason=unreadable path=%s", path.c_str());
        return nullptr;
    }
    std::string text(dep::kProfileMaxBytes + 1, '\0');
    f.read(text.data(), static_cast<std::streamsize>(text.size()));
    text.resize(static_cast<size_t>(f.gcount()));  // one byte more than the limit, so that the size check sees it
    auto ref = std::make_shared<ProfileRef>();
    ref->p = dep::parse_profile(text);
    const dep::Profile* p = &ref->p;
    if (p->fatal) {
        WDB_LOG_ERROR("AFR_PROFILE state=error reason=%s path=%s", p->fatal_reason.c_str(), path.c_str());
        return nullptr;
    }
    WDB_LOG_INFO("AFR_PROFILE state=ok path=%s rules=%zu recon=%zu default=%s errors=%zu name_rules=%d transfer=%d", path.c_str(), p->rules.size(),
                 p->recon.size(), p->def ? dep::to_string(p->def->policy) : "none", p->errors.size(), p->has_name_rules ? 1 : 0, p->has_transfer ? 1 : 0);
    size_t n = 0;
    for (const std::string& e : p->errors) {
        if (++n > 64) break;
        // "line <n>: <reason>: <text>"
        const size_t a = e.find(": "), b = a == std::string::npos ? a : e.find(": ", a + 2);
        if (a == std::string::npos || b == std::string::npos || e.compare(0, 5, "line ") != 0) {
            WDB_LOG_WARN("AFR_PROFILE_ERROR line=0 reason=other text=%s", dep::quote(e).c_str());
            continue;
        }
        WDB_LOG_WARN("AFR_PROFILE_ERROR line=%s reason=%s text=%s", e.substr(5, a - 5).c_str(), e.substr(a + 2, b - a - 2).c_str(),
                     dep::quote(e.substr(b + 2)).c_str());
    }
    return ref;
}

uint8_t parse_depsync(const Config& cfg) {
    // Ruling 54: unset is auto (the knob table's default); a malformed value is the default too (a wrong picture is the worse failure).
    if (!depsync_given(cfg)) return static_cast<uint8_t>(Mode::Auto);
    const std::string v = cfg.get_string("WDB_AFR_DEPSYNC");
    Mode m = Mode::Auto;
    if (!parse_mode(v.c_str(), &m)) {
        WDB_LOG_WARN("afr: WDB_AFR_DEPSYNC='%s' is not off|written|auto; using auto", v.c_str());
        m = Mode::Auto;
    }
    return static_cast<uint8_t>(m);
}

bool depsync_given(const Config& cfg) { return cfg.is_set("WDB_AFR_DEPSYNC") && !cfg.get_string("WDB_AFR_DEPSYNC").empty(); }

uint8_t parse_rule(const Config& cfg) {
    const std::string v = cfg.get_string("WDB_TEST_DEPSYNC_RULE");
    RuleKnob k = RuleKnob::Auto;
    if (!parse_rule_knob(v.c_str(), &k)) WDB_LOG_WARN("afr: WDB_TEST_DEPSYNC_RULE='%s' is not auto|reads|conservative|exact; using auto", v.c_str());
    else if (k != RuleKnob::Auto) WDB_LOG_WARN("afr: WDB_TEST_DEPSYNC_RULE=%s: the automatic selection's rule is forced (test only)", to_string(k));
    return static_cast<uint8_t>(k);
}

uint8_t parse_presented_knob(const Config& cfg) {
    const std::string v = cfg.get_string("WDB_AFR_DEPSYNC_PRESENTED");
    bool sync = false;
    if (!parse_presented(v.c_str(), &sync)) WDB_LOG_WARN("afr: WDB_AFR_DEPSYNC_PRESENTED='%s' is not skip|sync; using skip", v.c_str());
    return sync ? 1 : 0;
}

uint8_t parse_wait_knob(const Config& cfg) {
    const std::string v = cfg.get_string("WDB_AFR_DEPSYNC_WAIT");
    overlap::Wait w = overlap::Wait::Auto;
    if (!overlap::parse_wait(v.c_str(), &w)) WDB_LOG_WARN("afr: WDB_AFR_DEPSYNC_WAIT='%s' is not auto|cpu|gpu; using auto", v.c_str()), w = overlap::Wait::Auto;
    return static_cast<uint8_t>(w);
}

uint8_t parse_at_knob(const Config& cfg) {
    const std::string v = cfg.get_string("WDB_AFR_DEPSYNC_AT");
    touch::At t = touch::At::Start;
    if (!touch::parse_at(v.c_str(), &t)) WDB_LOG_WARN("afr: WDB_AFR_DEPSYNC_AT='%s' is not start|touch; using start", v.c_str());
    return static_cast<uint8_t>(t);
}

void device_created(MDev& md) {
    AfrDev* a = md.afr;
    const Mode mode = a ? static_cast<Mode>(a->opt.depsync) : Mode::Off;
    const bool audit = a && a->opt.audit_every > 0;  // Stage 2b P6 audit: tracking for its readback, without a profile too
    if (!a || (!a->opt.profile && mode == Mode::Off && !audit)) return;
    const bool rules = a->opt.profile && a->opt.profile->p.has_transfer;
    const char* reason = !a->on() ? "afr_off" : a->opt.exec != Exec::Owner ? "exec_both" : !a->xd ? "no_transport" : !rules && mode != Mode::Auto ? "no_transfer_rule" : "ok";
    const bool on = std::strcmp(reason, "ok") == 0;
    // currency: written when the recon runs (WDB_AFR_DEPSYNC=written|auto turns it on; or WDB_AFR_REPORT), else always.
    const bool recon = md.inst && md.inst->dep.on();
    // Ruling 41: auto where B cannot take a transfer (record-only B turns AFR off at creation; exec=both; no transport) still
    // selects, for the log only ("would select": a measure-only run of a real game shows what two cards would synchronise).
    // Ruling 54: only a GIVEN auto (WDB_AFR_DEPSYNC=auto set by hand): the default does nothing where nothing can be copied.
    const bool measure = !on && mode == Mode::Auto && a->opt.depsync_set && recon && !audit &&
                         (!std::strcmp(reason, "afr_off") || !std::strcmp(reason, "exec_both") || !std::strcmp(reason, "no_transport"));
    // Ruling 63: the learning run (exec=both, AFR on, verify, a transport for the repair copies).
    const char* lwhy = nullptr;
    if (a->opt.learn.on) {
        lwhy = !a->on() ? "afr_off" : a->opt.exec != Exec::Both ? "exec_owner" : !a->opt.verify ? "no_verify" : !a->xd ? "no_transport" : !recon ? "no_recon" : "ok";
        WDB_LOG_INFO("AFR_LEARN_INIT dev=D%u state=%s reason=%s frames=%u group=%u settle=%u baseline=%u", dev_no(md), std::strcmp(lwhy, "ok") ? "off" : "on", lwhy,
                     a->opt.learn.frames, a->opt.learn.group, a->opt.learn.settle, a->opt.learn.baseline);
    }
    const bool learning = lwhy && !std::strcmp(lwhy, "ok");
    const bool track = on || measure || learning || (audit && std::strcmp(reason, "no_transfer_rule") == 0);
    const RuleKnob knob = static_cast<RuleKnob>(a->opt.depsync_rule);
    // Ruling 57: wait=gpu asked; why it is not in use (none: in use). Ruling 67a: auto (the default) asks gpu on a pair of two RADV devices, cpu otherwise.
    const overlap::Wait wk = static_cast<overlap::Wait>(a->opt.depsync_wait);
    const bool want_gpu = overlap::wants_gpu(wk, md.pair_two, md.pair_radv);
    overlap::Fallback wfb = overlap::Fallback::None;
    if (want_gpu) {
        const VkuDeviceDispatchTable* tb = md.dev[1] ? dtab(&md, 1) : nullptr;
        if (!md.timeline) wfb = md.timeline_why ? static_cast<overlap::Fallback>(md.timeline_why) : overlap::Fallback::NoFeature;
        else if (!md.tab[0]->SignalSemaphore || !md.tab[0]->CreateSemaphore || !tb || !tb->SignalSemaphore || !tb->CreateSemaphore) wfb = overlap::Fallback::NoEntry;
    }
    // Ruling 67: always appended. wait_why: a fallback's reason, or why auto chose (auto_radv_pair / auto_unverified_driver / auto_same_device, ruling 67a), else none.
    const bool gpu_in_use = want_gpu && wfb == overlap::Fallback::None;
    const char* wwhy = wfb != overlap::Fallback::None ? overlap::to_string(wfb)
                       : wk == overlap::Wait::Auto ? overlap::auto_why(md.pair_two, md.pair_radv)
                                                   : "none";
    const touch::At atk = static_cast<touch::At>(a->opt.depsync_at);
    const touch::At at_use = gpu_in_use && !measure ? atk : touch::At::Start;
    char wtail[192] = "";
    std::snprintf(wtail, sizeof wtail, " wait_knob=%s wait_why=%s at=%s at_knob=%s%s history=%s", overlap::to_string(wk), wwhy, touch::to_string(at_use), touch::to_string(atk),
                  atk == touch::At::Touch && at_use != touch::At::Touch ? " at_why=wait_cpu" : "", own::to_string(static_cast<own::Knob>(a->opt.history)));
    WDB_LOG_INFO("AFR_DEP_INIT dev=D%u tracking=%d transfers=%d wait=%s sync=present reason=%s depsync=%s currency=%s audit=%u rule=%s rule_knob=%s measure=%d "
                 "presented=%s%s",
                 dev_no(md), track ? 1 : 0, on ? 1 : 0, want_gpu && wfb == overlap::Fallback::None ? "gpu" : "cpu", reason, to_string(mode),
                 recon ? "written" : "always", a->opt.audit_every, to_string(rule_in_use(knob)), to_string(knob), measure ? 1 : 0,
                 a->opt.depsync_presented ? "sync" : "skip", wtail);
    if (want_gpu && wfb != overlap::Fallback::None && wk == overlap::Wait::Gpu)
        WDB_LOG_WARN("AFR_DEP_OVERLAP dev=D%u state=fallback wait=cpu reason=%s (WDB_AFR_DEPSYNC_WAIT=gpu needs timeline semaphores on both devices)", dev_no(md),
                     overlap::to_string(wfb));
    if (!track) return;
    auto* d = new Dev;
    d->profile = a->opt.profile;
    d->mode = mode;
    d->knob = knob;
    d->rule = rule_in_use(knob);
    d->sync_presented = a->opt.depsync_presented != 0;
    d->measure = measure;
    d->pattern = a->opt.pattern;
    d->knob_wait = want_gpu && !measure ? overlap::Wait::Gpu : overlap::Wait::Cpu;
    if (d->knob_wait == overlap::Wait::Gpu) {
        const Config& cfg = Config::from_process();
        const std::string rs = cfg.get_string("WDB_TEST_DSYNC_RING");
        uint32_t rn = overlap::kRing;
        if (!overlap::parse_ring(rs.c_str(), &rn)) WDB_LOG_WARN("afr: WDB_TEST_DSYNC_RING=%s is not 2, 3 or 4: 2", rs.c_str());
        else if (rn != overlap::kRing)
            WDB_LOG_WARN("afr: WDB_TEST_DSYNC_RING=%u: the overlapped copy keeps %u jobs in flight with %u transport slots per direction (test only)", rn, rn,
                         overlap::slots_per_dir(rn));
        d->ring.n = rn;
        d->slots_dir = overlap::slots_per_dir(rn);
        d->test_hold_ms = static_cast<uint32_t>(std::strtoul(cfg.get_string("WDB_TEST_DSYNC_HOLD_MS").c_str(), nullptr, 10));
        const std::string tf = cfg.get_string("WDB_TEST_DSYNC_FAIL");
        if (tf.rfind("throw:", 0) == 0) d->test_throw_job = std::strtoull(tf.c_str() + 6, nullptr, 10);  // review F6
        else d->test_fail_job = std::strtoull(tf.c_str(), nullptr, 10);
        if (d->test_hold_ms || d->test_fail_job || d->test_throw_job)
            WDB_LOG_WARN("afr: WDB_TEST_DSYNC_HOLD_MS=%u WDB_TEST_DSYNC_FAIL=%llu: the overlapped copy is delayed / failed on purpose (test only)", d->test_hold_ms,
                         u(d->test_fail_job));
    }
    d->fb.store(static_cast<uint8_t>(wfb), std::memory_order_relaxed);
    d->wait_asked = wk;
    d->at_knob = atk;
    d->at = d->knob_wait == overlap::Wait::Gpu && wfb == overlap::Fallback::None ? atk : touch::At::Start;
    d->hist = static_cast<own::Knob>(a->opt.history);
    d->unc_discard = a->opt.profile_uncertain_discard;
    {  // ruling 68.10, test only
        const std::string pf = Config::from_process().get_string("WDB_TEST_OWN_PAIR_FAULT");
        d->test_pair_fault = pf == "skip" ? 1 : pf == "cross" ? 2 : 0;
        if (d->test_pair_fault)
            WDB_LOG_WARN("afr: WDB_TEST_OWN_PAIR_FAULT=%s: own pairs are broken on purpose (test only: the picture check must fail)", pf.c_str());
    }
    if (own::inplace_on(d->hist))
        WDB_LOG_INFO("AFR_DEP_OWN dev=D%u state=init history=%s exec=%s: an image both devices write in at least 3/4 of their own frames is copied once, "
                     "then each device keeps its own (frames may differ from a synchronised run: shimmer, ghosting)%s",
                     dev_no(md), own::to_string(d->hist), a->opt.exec == Exec::Owner ? "owner" : "both",
                     own::pairs_on(d->hist) ? "; a ping-pong pair (two images of one signature, each written by one device only) is copied once, then each device "
                                              "copies the half it wrote into the other half on its own card (ruling 68.10: two interleaved accumulations, "
                                              "moving edges ghost, half the jitter phases per card)"
                                            : "");
    if (learning) learn_init(md, *d);
    a->dsync = d;
}

bool has_state(const MDev& md) { return dev_of(md) != nullptr; }

void mirror_device_created(MDev& md) {
    // Ruling 54: the default auto does nothing in mirror mode (no line, no selection); only WDB_AFR_DEPSYNC=auto set by hand.
    if (md.afr || !md.inst || static_cast<Mode>(md.inst->afr.depsync) != Mode::Auto || !md.inst->afr.depsync_set) return;
    const bool recon = md.inst->dep.on();
    const RuleKnob knob = static_cast<RuleKnob>(md.inst->afr.depsync_rule);
    WDB_LOG_INFO("AFR_DEP_INIT dev=D%u tracking=%d transfers=0 wait=cpu sync=present reason=%s depsync=auto currency=%s audit=0 rule=%s rule_knob=%s measure=%d "
                 "presented=%s",
                 dev_no(md), recon ? 1 : 0, recon ? "mirror" : "mirror_no_recon", recon ? "written" : "always", to_string(rule_in_use(knob)),
                 to_string(knob), recon ? 1 : 0, md.inst->afr.depsync_presented ? "sync" : "skip");
    if (!recon) return;  // WDB_MODE=mirror does not turn the recon on by itself: WDB_AFR_REPORT=1
    auto* d = new Dev;
    d->mode = Mode::Auto;
    d->knob = knob;
    d->rule = rule_in_use(knob);
    d->sync_presented = md.inst->afr.depsync_presented != 0;
    d->measure = true;
    d->pattern = md.inst->afr.pattern;
    md.dsync_measure = d;
}

void mirror_device_destroying(MDev& md) {
    if (!md.afr && md.dsync_measure) device_destroying(md);
}

void device_destroying(MDev& md) {
    Dev* d = dev_of(md);
    if (!d) return;
    quiesce(md);  // ruling 57: every job resolved, the helper joined (a no-op without one)
    {
        std::lock_guard<std::mutex> lk(d->pool_mu);
        pairs_settle(md, *d);  // ruling 68.10: the same-card copies seen done
    }
    if (d->lrn) {  // ruling 63: the final table and the profile, before the images go
        std::lock_guard<std::mutex> lk(d->pool_mu);
        learn_finish(md, *d, "exit");
        learn_free(*d);
    }
    if (d->sk) skel_destroy(md, *d);  // ruling 68 package L: the destroy lines, while the images are still registered
    std::vector<Img*> mine;
    {
        std::unique_lock<std::shared_mutex> lk(g_mu);
        for (Img* im : d->imgs)
            if (im->why) d->frozen.push_back(auto_profile_line(im->sig, im->ord) + " # reason=" + im->why + " first=" + (im->first ? im->first : "class") +
                                             " syncs=" + std::to_string(im->syncs));
        for (const std::string& l : d->frozen_gone) d->frozen.push_back(l);
        mine.swap(d->imgs);
        for (Img* im : mine) {
            g_img.erase(im->w);
            for (auto it = g_view.begin(); it != g_view.end();) it = it->second == im->w ? g_view.erase(it) : std::next(it);
        }
    }
    for (Img* im : mine) destroy_img(im, true);
    {
        std::lock_guard<std::mutex> lk(d->pool_mu);
        for (Dev::Pool& p : d->pools) {
            if (p.pool[0]) {
                if (p.fence[0]) md.tab[0]->DestroyFence(md.dev[0], p.fence[0], nullptr);
                md.tab[0]->DestroyCommandPool(md.dev[0], p.pool[0], nullptr);
            }
            if (p.pool[1]) {
                if (p.fence[1]) b_rel(md, md.tab[1]->DestroyFence, p.fence[1], true);
                b_rel(md, md.tab[1]->DestroyCommandPool, p.pool[1], true);
            }
            for (uint32_t k = 0; k < overlap::kRingMax; ++k) {  // ruling 57: the job fences (their command buffers go with the pools)
                if (p.gfence[k][0]) md.tab[0]->DestroyFence(md.dev[0], p.gfence[k][0], nullptr);
                if (p.gfence[k][1]) b_rel(md, md.tab[1]->DestroyFence, p.gfence[k][1], true);
            }
        }
        d->pools.clear();
        pairs_free(md, *d);  // ruling 68.10
        if (d->sem[0]) md.tab[0]->DestroySemaphore(md.dev[0], d->sem[0], nullptr);
        if (d->sem[1]) b_rel(md, md.tab[1]->DestroySemaphore, d->sem[1], true);
        d->sem[0] = d->sem[1] = VK_NULL_HANDLE;
    }
    // The promotions as profile lines (a user freezes them into WDB_AFR_PROFILE). Collected before the images went.
    for (const std::string& l : d->frozen) WDB_LOG_INFO("AFR_DEP_AUTO_PROFILE dev=D%u %s", dev_no(md), l.c_str());
    const uint64_t n = d->syncs.load();
    uint64_t fl_held_n = 0;  // ruling 67: copy-ins that were held and flushed
    for (int w = 1; w < static_cast<int>(touch::Why::kCount); ++w) fl_held_n += ns_of(d->fl_n[w]);
    uint64_t ov_jobs;
    {
        std::lock_guard<std::mutex> lk(d->job_mu);
        ov_jobs = d->ring.seq;
    }
    WDB_LOG_INFO("AFR_DEP_SYNC_TOTAL dev=D%u tracked=%llu refused=%llu syncs=%llu images=%llu bytes=%llu bytes_per_sync=%llu us_avg=%llu us_max=%llu fails=%llu "
                 "skip_same_owner=%llu skip_no_images=%llu skip_layout=%llu overflow=%llu skip_cap=%llu skip_current=%llu syncs_none=%llu diverged=%llu "
                 "candidates=%llu promotions=%llu promo_refused=%llu learning=%llu dropped=%llu rule=%s blind=%d blind_frame=%lld sel_reads=%llu "
                 "sel_conservative=%llu measure=%d would_owner_changes=%llu would_syncs=%llu would_images=%llu would_bytes=%llu presented_skipped=%llu "
                 "presented_saved_syncs=%llu presented_bytes_saved=%llu presented_mb_saved=%.1f "
                 "dir_ab_syncs=%llu dir_ab_images=%llu dir_ab_us_out_avg=%llu dir_ab_us_host_avg=%llu dir_ab_us_in_avg=%llu "
                 "dir_ba_syncs=%llu dir_ba_images=%llu dir_ba_us_out_avg=%llu dir_ba_us_host_avg=%llu dir_ba_us_in_avg=%llu proof_left=%llu proof_promoted=%llu "
                 "wait=%s wait_knob=%s wait_why=%s overlapped=%llu ov_jobs=%llu present_us_avg=%llu backpressure=%llu backpressure_us=%llu "
                 "second_queue_waits=%llu second_queue_wait_us=%llu ahead_n=%llu ahead_us_avg=%llu ahead_us_max=%llu unsignalled=%llu fallback_syncs=%llu "
                 "drains=%llu drain_us=%llu layout_fixes=%llu ring=%u job_us_avg=%llu job_us_max=%llu channels_kept=%llu profile_left=%llu profile_left_bytes=%llu "
                 "profile_saved_syncs=%llu profile_saved_bytes=%llu profile_promoted=%llu learn=%d history=%s own_images=%llu own_bytes=%llu own_saved_syncs=%llu "
                 "own_saved_bytes=%llu profile_uncertain=%s at=%s at_knob=%s flush_start=%llu flush_touch_tracked=%llu flush_touch_blind=%llu flush_present=%llu "
                 "flush_drain=%llu flush_second_queue=%llu flush_off=%llu flush_bound=%llu undecided=%llu held_us_avg=%llu held_us_max=%llu landed=%llu "
                 "land_avg=%.2f frame_submits_avg=%.2f land_first=%llu land_last=%llu flush_touch_wait=%llu flush_bind_sparse=%llu nohold_sparse=%llu "
                 "nohold_unbound=%llu nohold_aliased=%llu destroy_drains=%llu flush_after_destroy=%llu hold_alias_buffer=%llu nohold_external=%llu",
                 dev_no(md), u(d->tracked.load()), u(d->refused.load()), u(n), u(d->images.load()), u(d->bytes.load()), u(n ? d->bytes.load() / n : 0),
                 u(n ? d->ns.load() / n / 1000 : 0), u(d->ns_max.load() / 1000), u(d->fails.load()), u(d->skip[static_cast<int>(Skip::SameOwner)].load()),
                 u(d->skip[static_cast<int>(Skip::NoImages)].load()), u(d->skip_layout.load()), u(d->overflow.load()), u(d->skip_cap.load()),
                 u(d->skip_current.load()), u(d->syncs_none.load()), u(d->diverged.load()), u(d->candidates.load()), u(d->promotions.load()),
                 u(d->promo_refused.load()), u(d->learning.load()), u(d->dropped.load()), to_string(d->rule), d->blind ? 1 : 0,
                 static_cast<long long>(d->blind_frame), u(d->sel_reads.load()), u(d->sel_cons.load()), d->measure ? 1 : 0, u(d->would_owner_changes),
                 u(d->would_syncs), u(d->would_images), u(d->would_bytes), u(d->pres_skipped), u(d->pres_saved_n), u(d->pres_saved_bytes),
                 static_cast<double>(d->pres_saved_bytes) / (1024.0 * 1024.0), u(d->dir_n[0].load()), u(d->dir_images[0].load()),
                 u(dir_avg_us(d->dir_out_ns[0], d->dir_n[0])), u(dir_avg_us(d->dir_host_ns[0], d->dir_n[0])), u(dir_avg_us(d->dir_in_ns[0], d->dir_n[0])),
                 u(d->dir_n[1].load()), u(d->dir_images[1].load()), u(dir_avg_us(d->dir_out_ns[1], d->dir_n[1])), u(dir_avg_us(d->dir_host_ns[1], d->dir_n[1])),
                 u(dir_avg_us(d->dir_in_ns[1], d->dir_n[1])), u(d->proof_left), u(d->proof_promoted),
                 d->knob_wait == overlap::Wait::Gpu && d->fb.load() == 0 ? "gpu" : "cpu", overlap::to_string(d->wait_asked),
                 overlap::to_string(static_cast<overlap::Fallback>(d->fb.load())), u(ns_of(d->ov_syncs)), u(ov_jobs),
                 u(ov_jobs ? ns_of(d->ov_present_ns) / ov_jobs / 1000 : 0), u(ns_of(d->ov_bp)), u(ns_of(d->ov_bp_ns) / 1000), u(ns_of(d->ov_xq)),
                 u(ns_of(d->ov_xq_ns) / 1000), u(ns_of(d->ov_ahead_n)), u(ns_of(d->ov_ahead_n) ? ns_of(d->ov_ahead_ns) / ns_of(d->ov_ahead_n) / 1000 : 0),
                 u(ns_of(d->ov_ahead_max) / 1000), u(ns_of(d->ov_unsignalled)), u(ns_of(d->ov_fallback_syncs)), u(ns_of(d->ov_drains)),
                 u(ns_of(d->ov_drain_ns) / 1000), u(d->layout_fixes.load()), d->ring.n,
                 u(ns_of(d->ov_syncs) ? ns_of(d->ov_job_ns) / ns_of(d->ov_syncs) / 1000 : 0), u(ns_of(d->ov_job_max) / 1000), u(ns_of(d->ov_kept)),
                 u(d->prof_left.load()), u(d->prof_left_bytes), u(d->prof_saved_n), u(d->prof_saved_bytes), u(d->prof_promoted), d->learn ? 1 : 0,
                 own::to_string(d->hist), u(d->own_images), u(d->own_bytes), u(d->own_saved_n), u(d->own_saved_bytes), d->unc_discard ? "discard" : "transfer",
                 touch::to_string(d->at), touch::to_string(d->at_knob), u(ns_of(d->fl_n[0])), u(ns_of(d->fl_n[1])), u(ns_of(d->fl_n[2])), u(ns_of(d->fl_n[3])),
                 u(ns_of(d->fl_n[4])), u(ns_of(d->fl_n[5])), u(ns_of(d->fl_n[6])), u(ns_of(d->fl_n[7])), u(ns_of(d->fl_undecided)), u(fl_held_n ? ns_of(d->fl_held_ns) / fl_held_n / 1000 : 0),
                 u(ns_of(d->fl_held_max) / 1000), u(ns_of(d->fl_closed)), ns_of(d->fl_closed) ? static_cast<double>(ns_of(d->fl_land_sum)) / static_cast<double>(ns_of(d->fl_closed)) : 0.0,
                 ns_of(d->fl_closed) ? static_cast<double>(ns_of(d->fl_subs_sum)) / static_cast<double>(ns_of(d->fl_closed)) : 0.0, u(ns_of(d->fl_land_first)), u(ns_of(d->fl_land_last)),
                 u(ns_of(d->fl_n[static_cast<int>(touch::Why::TouchWait)])), u(ns_of(d->fl_n[static_cast<int>(touch::Why::BindSparse)])),
                 u(ns_of(d->nohold_n[1])), u(ns_of(d->nohold_n[2])), u(ns_of(d->nohold_n[3])), u(ns_of(d->destroy_drains)), u(ns_of(d->fl_after_destroy)),
                 u(ns_of(d->hold_alias_buffer)), u(ns_of(d->nohold_n[static_cast<int>(touch::NoHold::External)])));
    pairs_total(md, *d);  // ruling 68.10
    if (md.afr) md.afr->dsync = nullptr;
    else md.dsync_measure = nullptr;
    delete d;
}

// ---- images, views, framebuffers, render passes ----------------------------------------------------------------------
bool image_precreate(MDev& md, const VkImageCreateInfo* ci, ImageDecision* dec, VkImageUsageFlags* usage_out) {
    Dev* d = dev_of(md);
    if (!d || !ci) return false;
    const dep::ImageDesc desc = desc_of(ci);
    dec->sig = dep::image_sig(desc, fmt_name(ci->format));
    {
        std::lock_guard<std::mutex> lk(d->key_mu);
        dec->ord = d->next_ord[dec->sig]++;
    }
    dep::Match m;
    if (d->profile) m = dep::match_image(d->profile->p, desc, dec->sig, dec->ord, {});
    // Ruling 64: a line the learning run could not decide (evidence=uncertain) is left out under WDB_AFR_PROFILE_UNCERTAIN=discard.
    if (m.policy == dep::Policy::Transfer && m.uncertain && d->unc_discard) m.policy = dep::Policy::Discard;
    dec->uncertain = m.uncertain;
    // Ruling 66: policy=own is a transfer image that is copied until its first write reached the other device, then kept own.
    dec->own = m.policy == dep::Policy::Own;
    if (dec->own) m.policy = dep::Policy::Transfer;
    // Ruling 68.10: policy=own_pair is a transfer image that may become a half of a ping-pong pair whatever WDB_AFR_HISTORY says.
    dec->own_pair = m.policy == dep::Policy::OwnPair;
    if (dec->own_pair) m.policy = dep::Policy::Transfer;
    dec->transfer = m.policy == dep::Policy::Transfer;
    if (dec->transfer) {  // ruling 65: only the named levels / layers travel
        const SubsetOut so = subset_of(m.mips, m.layers, ci->mipLevels, ci->arrayLayers);
        dec->mip_mask = so.mip_mask, dec->layer_base = so.layer_base, dec->layer_count = so.layer_count, dec->subset_why = so.why;
    }
    dec->line = m.line;
    dec->always = m.when == dep::When::Always;
    dec->policy = static_cast<uint8_t>(m.policy);
    dec->when = static_cast<uint8_t>(m.when);
    // Auto: the transport's usage on every candidate a rule does not decide (the usage cannot be added after creation).
    dec->candidate = !dec->transfer && m.policy == dep::Policy::None && d->mode == Mode::Auto && auto_candidate(ci->usage, ci->samples);
    // Ruling 63: under auto in owner mode a profile's policy=discard leaves the image out of the selection, but it keeps the
    // transport's usage and is followed for layouts, so that the audit can promote it if it is found different.
    dec->left = m.policy == dep::Policy::Discard && d->mode == Mode::Auto && !d->measure && !d->learn && auto_candidate(ci->usage, ci->samples);
    if (dec->left) dec->candidate = true;
    if (d->measure) return dec->transfer = false, false;  // ruling 41 measure-only: registered as a candidate, the image is not changed
    dec->audit = !dec->transfer && audit::wants(md, ci, m.line);  // Stage 2b P6 audit
    if (!dec->transfer && !dec->candidate && !dec->audit) return false;
    *usage_out = edited_usage(ci->usage);
    return true;
}

void image_created(MDev& md, Wrapped* w, const VkImageCreateInfo* ci, const ImageDecision& dec) {
    Dev* d = dev_of(md);
    if (!d || !w || !(dec.transfer || dec.candidate || dec.audit) || (w->mask != kMaskBoth && !d->measure)) return;
    auto* im = new Img;
    im->md = &md;
    im->w = w;
    im->line = dec.line;
    im->sig = dec.sig;
    im->ord = dec.ord;
    im->always = dec.always;
    im->own_forced = dec.own;
    im->pair_forced = dec.own_pair;  // ruling 68.10
    im->cflags = ci->flags;
    im->linear = ci->tiling == VK_IMAGE_TILING_LINEAR;  // ruling 70
    {  // review 5 F7: DRM-modifier tiling or external memory: the hold is refused
        bool ext = false;
        for (auto* s = static_cast<const VkBaseInStructure*>(ci->pNext); s; s = s->pNext)
            if (s->sType == VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO)
                ext = ext || reinterpret_cast<const VkExternalMemoryImageCreateInfo*>(s)->handleTypes != 0;
            else if (s->sType == VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO_NV)
                ext = ext || reinterpret_cast<const VkExternalMemoryImageCreateInfoNV*>(s)->handleTypes != 0;
        im->external = touch::external_for_hold(static_cast<uint32_t>(ci->tiling), ext);
    }
    im->pair_bad = static_cast<uint8_t>(pair_static(ci, dec));
    im->candidate = dec.candidate && !dec.left;
    im->left = dec.left;
    im->storage = (ci->usage & VK_IMAGE_USAGE_STORAGE_BIT) != 0;
    im->shape.format = ci->format;
    im->shape.extent = ci->extent;
    im->shape.mips = ci->mipLevels;
    im->shape.layers = ci->arrayLayers;
    im->shape.samples = ci->samples;
    im->sparse = (ci->flags & VK_IMAGE_CREATE_SPARSE_BINDING_BIT) != 0;  // review R6 (memory.cpp never registers one today)
    if (dec.transfer) im->shape.mip_mask = dec.mip_mask, im->shape.layer_base = dec.layer_base, im->shape.layer_count = dec.layer_count;
    if (dec.candidate && dec.audit) {  // Stage 2b P6 audit of an auto candidate: its channels now (a promotion keeps them)
        const char* astep = nullptr;
        VkResult ar = VK_SUCCESS;
        if (make_channels(md, im, &astep, &ar)) {
            audit::ImageInfo ai{dec.sig, dec.ord, dec.line, dec.policy, dec.when, false};
            im->audited = audit::image_registered(md, w, ci, ai, *im->ch[0]);
        }
        im->active = false;  // a candidate until promoted
        if (!im->audited)
            for (xfer::Channel*& c : im->ch)
                if (c) xfer::destroy(md, c, xfer::kBusyNone, false), c = nullptr;
    }
    if (dec.candidate) {  // channels at promotion (on_present)
        {
            std::unique_lock<std::shared_mutex> lk(g_mu);
            g_img[w] = im;
            d->imgs.push_back(im);
        }
        __atomic_fetch_or(&w->flags, kFlagDep, __ATOMIC_RELAXED);
        if (dec.left) {
            d->prof_left.fetch_add(1, std::memory_order_relaxed);
            WDB_LOG_INFO("AFR_DEP_IMAGE dev=D%u state=left_out sig=%s ord=%u line=%u policy=discard audited=%d evidence=%s", dev_no(md), dec.sig.c_str(), dec.ord,
                         dec.line, im->audited ? 1 : 0, dec.uncertain ? "uncertain" : "needed");
            return;
        }
        d->candidates.fetch_add(1, std::memory_order_relaxed);
        WDB_LOG_DEBUG("AFR_DEP_IMAGE dev=D%u state=candidate sig=%s ord=%u", dev_no(md), dec.sig.c_str(), dec.ord);
        return;
    }
    const char* step = nullptr;
    VkResult r = VK_SUCCESS;
    make_channels(md, im, &step, &r);
    if (step) {
        d->refused.fetch_add(1, std::memory_order_relaxed);
        WDB_LOG_WARN("AFR_DEP_IMAGE dev=D%u state=refused sig=%s ord=%u line=%u step=%s vk=%d", dev_no(md), dec.sig.c_str(), dec.ord, dec.line, step,
                     static_cast<int>(r));
        destroy_img(im, false);
        return;
    }
    {  // Stage 2b P6 audit: a transfer image is audited too; an audit-only image only while the audit's cap allows
        audit::ImageInfo ai{dec.sig, dec.ord, dec.line, dec.policy, dec.when, dec.transfer};
        im->audited = audit::image_registered(md, w, ci, ai, *im->ch[0]);
        if (!im->audited && !dec.transfer) {
            destroy_img(im, false);
            return;
        }
    }
    if (!dec.transfer) {  // audit-only: registered for layouts and readback, never transferred (AFR_AUDIT_IMAGE is the audit's line)
        im->active = false;
        std::unique_lock<std::shared_mutex> lk(g_mu);
        g_img[w] = im;
        d->imgs.push_back(im);
        __atomic_fetch_or(&w->flags, kFlagDep, __ATOMIC_RELAXED);
        return;
    }
    {
        std::unique_lock<std::shared_mutex> lk(g_mu);
        g_img[w] = im;
        d->imgs.push_back(im);
    }
    __atomic_fetch_or(&w->flags, kFlagDep, __ATOMIC_RELAXED);  // release_wrapped calls forget (dep.cpp wrapped_dep_free)
    d->tracked.fetch_add(1, std::memory_order_relaxed);
    WDB_LOG_INFO("AFR_DEP_IMAGE dev=D%u state=tracked sig=%s ord=%u line=%u policy=%s bytes=%llu rung=%s evidence=%s mip_mask=0x%x layers=%u+%u subset_why=%s", dev_no(md),
                 dec.sig.c_str(), dec.ord, dec.line, dec.own ? "own" : dec.own_pair ? "own_pair" : "transfer", u(im->bytes), xfer::to_string(xfer::rung(*im->ch[0])),
                 dec.uncertain ? "uncertain" : "needed", dec.mip_mask, dec.layer_base, dec.layer_count, *dec.subset_why ? dec.subset_why : "-");
}

void on_name(MDev& md, VkObjectType type, uint64_t handle, const char* name) {
    Dev* d = dev_of(md);
    if (d && type == VK_OBJECT_TYPE_IMAGE && handle && name) audit::note_name(md, type, handle, name);  // Stage 2b P6 audit
    if (!d || type != VK_OBJECT_TYPE_IMAGE || !handle || !name || !d->profile || !d->profile->p.has_name_rules) return;
    // First cut: names are matched only for logging; an image a name rule would select after creation is not promoted
    // (the spec's name_too_late: the transport's usage must be added at creation).
    Wrapped* w = reinterpret_cast<Wrapped*>(static_cast<uintptr_t>(handle));
    std::shared_lock<std::shared_mutex> lk(g_mu);
    if (!g_img.count(w)) WDB_LOG_DEBUG("AFR_DEP_NAME dev=D%u name=%s tracked=0 why=name_too_late", dev_no(md), dep::quote(name).c_str());
}

void on_view(MDev& md, Wrapped* view, const VkImageViewCreateInfo* ci) {
    if (!dev_of(md) || !view || !ci) return;
    Wrapped* img = checked(ci->image);
    std::unique_lock<std::shared_mutex> lk(g_mu);
    if (!img || !g_img.count(img)) return;
    g_view[view] = img;
    {  // review R4: a view of part of the image (a render pass on it leaves only that part in the render pass's final layout)
        const Img* im = g_img[img];
        const VkImageSubresourceRange& r = ci->subresourceRange;
        const uint32_t all = static_cast<uint32_t>(::wdb::mirror::afr::dep::format_aspects(im->shape.format));
        if (!touch::covers_whole(r.baseMipLevel, r.levelCount, r.baseArrayLayer, r.layerCount, r.aspectMask, im->shape.mips, im->shape.layers, all))
            g_view_part[view] = true;
    }
    __atomic_fetch_or(&view->flags, kFlagDep, __ATOMIC_RELAXED);
}

void on_framebuffer(MDev& md, Wrapped* fb, const VkFramebufferCreateInfo* ci) {
    if (!dev_of(md) || !fb || !ci || (ci->flags & VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT) || !ci->pAttachments) return;
    std::unique_lock<std::shared_mutex> lk(g_mu);
    bool any = false;
    FbRec r;
    r.views.resize(ci->attachmentCount);
    for (uint32_t i = 0; i < ci->attachmentCount; ++i) {
        r.views[i] = checked(ci->pAttachments[i]);
        any = any || g_view.count(r.views[i]);
    }
    if (!any) return;
    g_fb[fb] = std::move(r);
    __atomic_fetch_or(&fb->flags, kFlagDep, __ATOMIC_RELAXED);
}

void on_render_pass(MDev& md, Wrapped* rp, const uint32_t* final_layouts, uint32_t n) {
    if (!dev_of(md) || !rp) return;
    std::unique_lock<std::shared_mutex> lk(g_mu);
    g_rp[rp].final_layouts.assign(final_layouts, final_layouts + n);
    __atomic_fetch_or(&rp->flags, kFlagDep, __ATOMIC_RELAXED);
}

void forget(Wrapped* w) {
    Img* gone = nullptr;
    Dev* owner_dev = nullptr;
    {
        std::unique_lock<std::shared_mutex> lk(g_mu);
        auto it = g_img.find(w);
        if (it != g_img.end()) {
            gone = it->second;
            g_img.erase(it);
            if (gone->why) {
                if (Dev* od = dev_of(*gone->md))
                    od->frozen_gone.push_back(auto_profile_line(gone->sig, gone->ord) + " # reason=" + gone->why + " first=" + (gone->first ? gone->first : "class") +
                                              " syncs=" + std::to_string(gone->syncs));
            }
            if ((owner_dev = dev_of(*gone->md))) owner_dev->imgs.erase(std::remove(owner_dev->imgs.begin(), owner_dev->imgs.end(), gone), owner_dev->imgs.end());
        }
        g_view.erase(w);
        g_view_part.erase(w);
        g_fb.erase(w);
        g_rp.erase(w);
        if (gone && gone->mem) {  // review R5
            auto m = g_mem.find(gone->mem);
            if (m != g_mem.end()) m->second.imgs.erase(std::remove(m->second.imgs.begin(), m->second.imgs.end(), gone), m->second.imgs.end());
        }
    }
    if (!gone) return;
    audit::forget(w);  // Stage 2b P6 audit
    if (owner_dev && owner_dev->sk) skel_forget(*gone->md, *owner_dev, w, gone->sig, gone->ord);  // ruling 68 package L (FIRSTW)
    // A present that collected the image before the erase holds pool_mu until its transfer is done (lock order pool_mu -> g_mu;
    // g_mu is not held here).
    std::unique_lock<std::mutex> plk;
    if (owner_dev) plk = std::unique_lock<std::mutex>(owner_dev->pool_mu);
    const bool keep = owner_dev && !drain_jobs(*gone->md, *owner_dev);  // ruling 57: a job in flight may still use its channels
    if (owner_dev && gone->pst != kPairNone) pairs_settle(*gone->md, *owner_dev);  // ruling 68.10: a same-card copy may still use it
    if (keep) note_kept(*gone->md, *owner_dev, gone, "destroy");
    destroy_img(gone, false, keep);
}

// ---- review R1 / R5 / R6: bindings, destroys and frees ahead of the driver ---------------------------------------------
namespace {
// Under g_mu (exclusive): a binding [off, off+size) of obj into mem. Marks every tracked image it overlaps aliased, and obj itself
// when it is a tracked image overlapping an earlier binding.
// Ruling 70: each overlap is marked with what the other resource is (an image, a buffer; crowded: not known).
void add_binding(const void* obj, const void* mem, uint64_t off, uint64_t size, bool image) {
    MemRec& rec = g_mem[mem];
    Img* self = nullptr;
    if (auto it = g_img.find(obj); it != g_img.end()) self = it->second;
    using AK = touch::AliasKind;
    auto mark = [](Img* im, const char* why, uint64_t o, uint64_t sz, AK k) {
        if (!im->aliased || static_cast<uint8_t>(k) > static_cast<uint8_t>(im->akind)) im->alias_why = why, im->alias_off = o, im->alias_size = sz;
        im->aliased = true;
        im->akind = touch::alias_max(im->akind, k);
    };
    auto why_of = [](uint64_t a, uint64_t b) { return !a || !b ? "size_unknown" : "overlap"; };
    const AK self_kind = image ? AK::Image : AK::Buffer;
    for (Img* im : rec.imgs)
        if (im != self && (rec.crowded || touch::ranges_overlap(im->bind_off, im->bind_size, off, size)))
            mark(im, rec.crowded ? "crowded" : why_of(im->bind_size, size), off, size, rec.crowded ? AK::Unknown : self_kind);
    if (self) {
        self->bound = true;
        self->mem = mem;
        self->bind_off = off;
        self->bind_size = size;
        if (rec.crowded) mark(self, "crowded", 0, 0, AK::Unknown);
        for (const MemBind& b : rec.b)
            if (b.obj != obj && touch::ranges_overlap(b.off, b.size, off, size)) mark(self, why_of(b.size, size), b.off, b.size, b.image ? AK::Image : AK::Buffer);
        if (std::find(rec.imgs.begin(), rec.imgs.end(), self) == rec.imgs.end()) rec.imgs.push_back(self);
    }
    if (rec.crowded) return;
    rec.b.push_back(MemBind{obj, off, size, image});
    if (rec.b.size() > kMemBinds) {
        rec.crowded = true;
        rec.b.clear();
        rec.b.shrink_to_fit();
        for (Img* im : rec.imgs) mark(im, "crowded", 0, 0, AK::Unknown);
    }
}
}  // namespace

void on_bind(MDev& md, const Wrapped* obj, const Wrapped* mem, uint64_t off, uint64_t size, bool image) {
    if (!dev_of(md) || !obj || !mem) return;
    std::unique_lock<std::shared_mutex> lk(g_mu);
    add_binding(obj, mem, off, size, image);
}

void on_bind_sparse(MDev& md, uint32_t n, const VkBindSparseInfo* info) {
    Dev* d = dev_of(md);
    if (!d) return;
    if (d->held.load(std::memory_order_acquire)) (void)flush_held(md, *d, touch::Why::BindSparse);  // review R6
    std::unique_lock<std::shared_mutex> lk(g_mu);
    auto one = [&](const void* res, const VkSparseMemoryBind& b, bool image) {
        if (Wrapped* m = checked(b.memory)) add_binding(res, m, b.memoryOffset, b.size, image);
    };
    for (uint32_t i = 0; info && i < n; ++i) {
        const VkBindSparseInfo& s = info[i];
        for (uint32_t k = 0; s.pBufferBinds && k < s.bufferBindCount; ++k)
            for (uint32_t m = 0; s.pBufferBinds[k].pBinds && m < s.pBufferBinds[k].bindCount; ++m) one(checked(s.pBufferBinds[k].buffer), s.pBufferBinds[k].pBinds[m], false);
        for (uint32_t k = 0; s.pImageOpaqueBinds && k < s.imageOpaqueBindCount; ++k)
            for (uint32_t m = 0; s.pImageOpaqueBinds[k].pBinds && m < s.pImageOpaqueBinds[k].bindCount; ++m)
                one(checked(s.pImageOpaqueBinds[k].image), s.pImageOpaqueBinds[k].pBinds[m], true);
        for (uint32_t k = 0; s.pImageBinds && k < s.imageBindCount; ++k)
            for (uint32_t m = 0; s.pImageBinds[k].pBinds && m < s.pImageBinds[k].bindCount; ++m) {
                const VkSparseImageMemoryBind& ib = s.pImageBinds[k].pBinds[m];
                const VkSparseMemoryBind b{0, 0, ib.memory, ib.memoryOffset, 0};  // size 0: not known, overlaps everything
                one(checked(s.pImageBinds[k].image), b, true);
            }
    }
}

// Review 4 N1 / P1. Under pool_mu and g_mu (exclusive): the image leaves the presents' list for good (Img::dying).
namespace {
void mark_dying(Dev& d, Img* im) {
    im->dying = true;
    d.imgs.erase(std::remove(d.imgs.begin(), d.imgs.end(), im), d.imgs.end());
}
// Under pool_mu, after mark_dying: every job in flight resolves (a held copy-in is flushed first: the images it names are still
// alive) and, when a pair half goes, every same-card copy is seen done, all before the driver's destroy / free.
void settle_before_driver(MDev& md, Dev& d, bool pair_half) {
    if (d.any_job.load(std::memory_order_acquire)) {
        d.destroy_drains.fetch_add(1, std::memory_order_relaxed);
        (void)drain_jobs(md, d);
    }
    if (d.pairs_any && pair_half) pairs_settle(md, d);  // ruling 68.10 (P1): gated on pairs_any, not on any_job
}
}  // namespace

// Review R1, review 4 N1 / P1: ahead of the driver's vkDestroyImage. pool_mu first (lock order pool_mu -> g_mu): a present of this
// device that collected the image finishes its transfer first, and no present collects it any more (dying); then the jobs in
// flight resolve and the pair copies settle. Without pool_mu a present on another thread could collect the image between the
// drain and the driver's destroy (N1).
void before_destroy_image(MDev& md, Wrapped* w) {
    Dev* d = dev_of(md);
    if (!d || !w) return;
    {
        std::shared_lock<std::shared_mutex> lk(g_mu);
        if (!g_img.count(w)) return;  // not tracked: nothing of this module names it
    }
    std::lock_guard<std::mutex> plk(d->pool_mu);
    bool pair_half = false;
    {
        std::unique_lock<std::shared_mutex> lk(g_mu);
        auto it = g_img.find(w);
        if (it == g_img.end()) return;
        mark_dying(*d, it->second);
        pair_half = it->second->pst != kPairNone;
    }
    settle_before_driver(md, *d, pair_half);
}

// Review R1, review 4 N1 / P1: ahead of the driver's vkFreeMemory, the same for every tracked image bound to the memory (an image
// whose memory is gone is unusable: no copy may name it any more).
void before_free_memory(MDev& md, Wrapped* mem) {
    Dev* d = dev_of(md);
    if (!d || !mem) return;
    if (free_memory_precheck(g_mu, g_mem, static_cast<const void*>(mem)) != FreePath::Images) return;  // review 5 F3: no pool_mu
    std::lock_guard<std::mutex> plk(d->pool_mu);
    bool named = false, pair_half = false;
    {
        std::unique_lock<std::shared_mutex> lk(g_mu);
        auto m = g_mem.find(mem);
        if (m == g_mem.end()) return;
        named = !m->second.imgs.empty();
        for (Img* im : m->second.imgs) {
            im->mem = nullptr;  // its memory goes (the image itself is unusable from now on)
            mark_dying(*d, im);
            pair_half = pair_half || im->pst != kPairNone;
        }
        g_mem.erase(m);
    }
    if (named) settle_before_driver(md, *d, pair_half);
}

// ---- recording -------------------------------------------------------------------------------------------------------
void begin(MDev& md, CbState* st) {
    if (!st) return;
    const Dev* d = dev_of(md);
    st->dsync = d && !d->measure;  // measure-only: no layout notes (nothing is copied)
    st->dsync_n = 0;
    st->dsync_overflow = 0;
}

namespace {
void note(CbState* st, const void* key, const void* aux, uint32_t layout) {
    if (!add_layout_note(st->dsync_note, &st->dsync_n, CbState::kDsyncNotes, key, aux, layout)) st->dsync_overflow = 1;
}
template <class IB>
void barrier_notes(CbState* st, uint32_t n, const IB* ib) {
    for (uint32_t i = 0; ib && i < n; ++i) {
        Wrapped* w = checked(ib[i].image);
        if (!w || !(wflags(w) & kFlagDep) || ib[i].oldLayout == ib[i].newLayout) continue;
        std::shared_lock<std::shared_mutex> lk(g_mu);
        auto it = g_img.find(w);
        if (it == g_img.end()) continue;
        note(st, w, nullptr, static_cast<uint32_t>(ib[i].newLayout));
        const VkImageSubresourceRange& r = ib[i].subresourceRange;  // review R4
        const Img* im = it->second;
        if (!im->partial.load(std::memory_order_relaxed) &&
            !touch::covers_whole(r.baseMipLevel, r.levelCount, r.baseArrayLayer, r.layerCount, r.aspectMask, im->shape.mips, im->shape.layers,
                                 static_cast<uint32_t>(::wdb::mirror::afr::dep::format_aspects(im->shape.format))))
            it->second->partial.store(true, std::memory_order_relaxed);
    }
}
}  // namespace

}  // namespace afr::dsync

void dsync_rec_barriers(CbState* st, uint32_t n, const VkImageMemoryBarrier* ib) {
    guard_void("dsync_rec_barriers", [&] { afr::dsync::barrier_notes(st, n, ib); });
}
void dsync_rec_dep_info(CbState* st, uint32_t n, const VkDependencyInfo* di) {
    guard_void("dsync_rec_dep_info", [&] {
        for (uint32_t i = 0; di && i < n; ++i) afr::dsync::barrier_notes(st, di[i].imageMemoryBarrierCount, di[i].pImageMemoryBarriers);
    });
}
void dsync_rec_render_pass(CbState* st, const VkRenderPassBeginInfo* bi) {
    guard_void("dsync_rec_render_pass", [&] {
        if (!bi || !bi->framebuffer) return;
        Wrapped* fb = checked(bi->framebuffer);
        if (!fb || !(wflags(fb) & kFlagDep)) return;
        std::shared_lock<std::shared_mutex> lk(afr::dsync::g_mu);
        auto f = afr::dsync::g_fb.find(fb);
        if (f == afr::dsync::g_fb.end()) return;
        afr::dsync::note(st, fb, checked(bi->renderPass), 0);
        for (const void* v : f->second.views) {  // review R4: a view of part of a tracked image makes that image partial
            if (!afr::dsync::g_view_part.count(v)) continue;
            auto iv = afr::dsync::g_view.find(v);
            if (iv == afr::dsync::g_view.end()) continue;
            auto im = afr::dsync::g_img.find(iv->second);
            if (im != afr::dsync::g_img.end()) im->second->partial.store(true, std::memory_order_relaxed);
        }
    });
}

void dsync_rec_execute(CbState* st, uint32_t n, const VkCommandBuffer* cbs) {
    guard_void("dsync_rec_execute", [&] {
        for (uint32_t i = 0; cbs && i < n; ++i) {
            const CbState* s = cbs[i] ? cb_state(cbs[i]) : nullptr;
            if (!s || !s->dsync) continue;
            if (s->dsync_overflow) st->dsync_overflow = 1;
            for (uint32_t k = 0; k < s->dsync_n; ++k) afr::dsync::note(st, s->dsync_note[k].key, s->dsync_note[k].aux, s->dsync_note[k].layout);
        }
    });
}

namespace afr::dsync {

// ---- submit ----------------------------------------------------------------------------------------------------------
namespace {
// The layout a recording leaves an image in, logically and on each device that runs it (runs: kRunsA | kRunsB). F6: the per-device
// layouts are followed for every tracked image, with channels or without, so that an image the proof left out is promoted with
// its devices' real layouts.
void set_layout(Img* im, uint32_t layout, uint8_t runs) {
    im->layout = layout;
    if (runs & kRunsA) im->dev_layout[0] = layout;
    if (runs & kRunsB) im->dev_layout[1] = layout;
}
// Under g_mu (exclusive).
void apply_notes(Dev& d, const CbState* st, uint8_t runs) {
    if (!st || !st->dsync) return;
    if (st->dsync_overflow) {
        d.overflow.fetch_add(1, std::memory_order_relaxed);
        for (Img* im : d.imgs) set_layout(im, kLayoutUnknown, runs);
    }
    for (uint32_t i = 0; i < st->dsync_n; ++i) {
        const CbState::DsyncNote& n = st->dsync_note[i];
        if (!n.aux) {
            auto it = g_img.find(n.key);
            if (it != g_img.end()) set_layout(it->second, n.layout, runs);
            continue;
        }
        auto fb = g_fb.find(n.key);
        auto rp = g_rp.find(n.aux);
        if (fb == g_fb.end()) continue;
        for (size_t a = 0; a < fb->second.views.size(); ++a) {
            auto v = g_view.find(fb->second.views[a]);
            if (v == g_view.end()) continue;
            auto it = g_img.find(v->second);
            if (it == g_img.end()) continue;
            const bool known = rp != g_rp.end() && a < rp->second.final_layouts.size();
            set_layout(it->second, known ? rp->second.final_layouts[a] : kLayoutUnknown, runs);
        }
    }
}
}  // namespace

void on_submit(MDev& md, int kind, uint32_t n, const void* subs, RunsFn runs, const void* ctx) {
    Dev* d = dev_of(md);
    if (!d || d->measure || !subs) return;
    guard_void("dsync::on_submit", [&] {
        std::unique_lock<std::shared_mutex> lk(g_mu);
        uint32_t idx = 0;  // the command buffer's index in batch order (runs)
        auto one = [&](VkCommandBuffer cb) {
            const uint32_t i = idx++;
            const CbState* st = cb_state(cb);
            if (!st || !st->dsync || (!st->dsync_n && !st->dsync_overflow)) return;
            apply_notes(*d, st, runs ? runs(ctx, cb, i) : static_cast<uint8_t>(kRunsA | kRunsB));
        };
        for (uint32_t b = 0; b < n; ++b) {
            if (kind == 0) {
                const VkSubmitInfo& si = static_cast<const VkSubmitInfo*>(subs)[b];
                for (uint32_t i = 0; si.pCommandBuffers && i < si.commandBufferCount; ++i) one(si.pCommandBuffers[i]);
            } else {
                const VkSubmitInfo2& si = static_cast<const VkSubmitInfo2*>(subs)[b];
                for (uint32_t i = 0; si.pCommandBufferInfos && i < si.commandBufferInfoCount; ++i) one(si.pCommandBufferInfos[i].commandBuffer);
            }
        }
    });
}

// ---- present ---------------------------------------------------------------------------------------------------------
namespace {

constexpr VkAccessFlags kAnyAccess = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;

// Under pool_mu. Null with *step on failure.
Dev::Pool* pool_for(MDev& md, Dev& d, uint32_t family, const char** step, VkResult* r) {
    for (Dev::Pool& p : d.pools)
        if (p.family == family) return (p.pool[0] && p.pool[1]) ? &p : nullptr;
    Dev::Pool& p = d.pools.emplace_back();
    p.family = family;
    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, family};
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, 0, };
    const VkuDeviceDispatchTable& ta = *md.tab[0];
    if ((*r = ta.CreateCommandPool(md.dev[0], &pci, nullptr, &p.pool[0])) != VK_SUCCESS) {
        *step = "a_command_pool";
        p.pool[0] = VK_NULL_HANDLE;
        return nullptr;
    }
    VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, p.pool[0], VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    if ((*r = ta.AllocateCommandBuffers(md.dev[0], &ai, &p.cb[0])) != VK_SUCCESS) *step = "a_command_buffer";
    else if ((*r = md.data->set_loader_data(md.dev[0], p.cb[0])) != VK_SUCCESS) *step = "loader_data";
    else if ((*r = ta.CreateFence(md.dev[0], &fci, nullptr, &p.fence[0])) != VK_SUCCESS) *step = "a_fence";
    if (*step) return nullptr;
    if (!md.b_usable()) {
        *step = "b_out_of_use";
        *r = VK_ERROR_DEVICE_LOST;
        return nullptr;
    }
    const BSanctioned bs;  // gated above
    const VkuDeviceDispatchTable* tb = dtab(&md, 1);
    if ((*r = tb->CreateCommandPool(md.dev[1], &pci, nullptr, &p.pool[1])) != VK_SUCCESS) {
        *step = "b_command_pool";
        p.pool[1] = VK_NULL_HANDLE;
        return nullptr;
    }
    ai.commandPool = p.pool[1];
    if ((*r = tb->AllocateCommandBuffers(md.dev[1], &ai, &p.cb[1])) != VK_SUCCESS) {
        *step = "b_command_buffer";
        return nullptr;
    }
    prepare_icd_dispatchable(p.cb[1]);  // B is an ICD loaded directly: the stub dispatch pointer (icd.h)
    if ((*r = tb->CreateFence(md.dev[1], &fci, nullptr, &p.fence[1])) != VK_SUCCESS) {
        *step = "b_fence";
        return nullptr;
    }
    return &p;
}

constexpr uint32_t kMaxItems = 64;  // images per transfer (one command buffer per side); the rest: skip_cap

struct Item {
    Img* im;
    VkImage img[2];
    VkImageLayout layout;
};

// Records `cb` on device dev (produce when from == dev), submits it on that device's half of the present queue (the A queue's
// mutex, or B's timed lock with B re-checked) with `fence`. Ruling 57: `ahead` records the consume ahead of the host step
// (xfer::record_consume_ahead) and `wsem` / `wv` make the batch wait for that timeline value. VK_SUCCESS or the failing step.
VkResult submit_recorded(MDev& md, const QueueEntry& qe, uint32_t dev, VkCommandBuffer cb, VkFence fence, VkSemaphore wsem, uint64_t wv, const char** step);
// hold (ruling 67, at=touch): recorded and its fence reset, not submitted (submit_recorded does that later).
VkResult submit_side(MDev& md, const QueueEntry& qe, uint32_t dev, uint32_t from, Item* it, uint32_t n, VkCommandBuffer cb, VkFence fence, VkSemaphore wsem,
                     uint64_t wv, bool ahead, const char** step, const VkImageMemoryBarrier* fix = nullptr, uint32_t slot = 0, bool hold = false) {
    const bool b = dev == 1;
    if (b && !md.b_usable()) {
        *step = "b_out_of_use";
        return VK_ERROR_DEVICE_LOST;
    }
    const VkuDeviceDispatchTable& t = b ? *dtab(&md, 1) : *md.tab[0];
    VkResult r;
    {
        std::optional<BSanctioned> bs;
        if (b) bs.emplace();  // gated above
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
        r = t.BeginCommandBuffer(cb, &bi);
        if (fix && r == VK_SUCCESS)  // F6: layout repairs only (n image barriers, contents kept)
            t.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, n, fix);
        for (uint32_t i = 0; !fix && r == VK_SUCCESS && i < n; ++i) {
            xfer::Channel& ch = *it[i].im->ch[from];
            // Copy-out: from the layout the owner's frame left it in, back to it. Copy-in: the reader's contents are replaced, so
            // from UNDEFINED, into the owner's layout (the next frame was recorded against it).
            const xfer::ImageUse use{it[i].img[dev], dev == from ? it[i].layout : VK_IMAGE_LAYOUT_UNDEFINED, it[i].layout,
                                     VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, kAnyAccess};
            const bool ok = dev == from ? xfer::record_produce(ch, slot, t, cb, qe.family, use)
                            : ahead     ? xfer::record_consume_ahead(ch, slot, t, cb, qe.family, use)
                                        : xfer::record_consume(ch, slot, t, cb, qe.family, use);
            if (!ok) {
                *step = dev == from ? "record_produce" : "record_consume";
                r = VK_ERROR_UNKNOWN;
            }
        }
        if (r == VK_SUCCESS) r = t.EndCommandBuffer(cb);
        else (void)t.EndCommandBuffer(cb);
        if (r != VK_SUCCESS && !*step) *step = "record";
        if (r == VK_SUCCESS) r = t.ResetFences(md.dev[dev], 1, &fence);
    }
    if (r != VK_SUCCESS || hold) return r;
    return submit_recorded(md, qe, dev, cb, fence, wsem, wv, step);
}

// The submission half of submit_side: `cb` (recorded, its fence reset) on device dev's half of the present queue, waiting for
// value wv of wsem when given. Ruling 67: also the flush of a held copy-in (any thread; no lock of this module but hold_mu and
// possibly pool_mu held). VK_SUCCESS or the failing step.
VkResult submit_recorded(MDev& md, const QueueEntry& qe, uint32_t dev, VkCommandBuffer cb, VkFence fence, VkSemaphore wsem, uint64_t wv, const char** step) {
    const bool b = dev == 1;
    if (b && !md.b_usable()) {
        *step = "b_out_of_use";
        return VK_ERROR_DEVICE_LOST;
    }
    const VkuDeviceDispatchTable& t = b ? *dtab(&md, 1) : *md.tab[0];
    VkResult r;
    const VkPipelineStageFlags wstage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    const VkTimelineSemaphoreSubmitInfo tsi{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, nullptr, 1, &wv, 0, nullptr};
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &cb, 0, nullptr};
    if (wsem) {
        si.pNext = &tsi;
        si.waitSemaphoreCount = 1;
        si.pWaitSemaphores = &wsem;
        si.pWaitDstStageMask = &wstage;
    }
    if (b) {
        std::unique_lock<wdb::UTimedMutex> qlk;
        if (!b_queue_lock(md, qe.b, &qlk) || !md.b_usable()) {
            *step = "b_queue_lock";
            return VK_ERROR_DEVICE_LOST;
        }
        const BSanctioned bs;
        r = t.QueueSubmit(qe.b, 1, &si, fence);
        if (btrace::on()) btrace::layer_submit(md, 1, qe.b, "dsync_recorded", 1, &si, r);
    } else {
        const AqGuard aq(qe);
        r = t.QueueSubmit(qe.a, 1, &si, fence);
        if (btrace::on()) btrace::layer_submit(md, 0, qe.a, "dsync_recorded", 1, &si, r);
    }
    if (r != VK_SUCCESS) *step = "submit";
    return r;
}

// Device dev's fence, waited for on the CPU, bounded (WDB_WAIT_LIMIT_MS), B gated. check_b (the helper thread): a B out of use
// is not waited for (VK_ERROR_DEVICE_LOST).
VkResult wait_fence(MDev& md, uint32_t dev, VkFence fence, bool check_b) {
    const bool b = dev == 1;
    if (b && check_b && !md.b_usable()) return VK_ERROR_DEVICE_LOST;
    const VkuDeviceDispatchTable& t = b ? *dtab(&md, 1) : *md.tab[0];
    const sync::BoundedResult w = sync::bounded_wait(mono_ns, md.wait_limit_ns, md.wait_limit_ns, [&](uint64_t slice) {
        std::optional<BSanctioned> bs;
        if (b) bs.emplace();  // in flight: gated before the submit
        return t.WaitForFences(md.dev[dev], 1, &fence, VK_TRUE, slice);
    });
    return w.result;
}

// Submits as submit_side and waits for its fence, bounded (the CPU-waited form, 17.1). VK_SUCCESS or the failing step.
VkResult run_side(MDev& md, Dev::Pool& p, const QueueEntry& qe, uint32_t dev, uint32_t from, Item* it, uint32_t n, const char** step) {
    VkResult r = submit_side(md, qe, dev, from, it, n, p.cb[dev], p.fence[dev], VK_NULL_HANDLE, 0, false, step);
    if (r != VK_SUCCESS) return r;
    r = wait_fence(md, dev, p.fence[dev], false);
    if (r != VK_SUCCESS) {
        p.lost[dev] = true;
        *step = "wait";
        return r;
    }
    return VK_SUCCESS;
}

// F6: a barrier moving device dev's copy of the whole image from `from` to `to`, contents kept.
VkImageMemoryBarrier layout_barrier(const Img* im, uint32_t dev, uint32_t from, uint32_t to) {
    const VkImageAspectFlags asp = im->shape.aspects ? im->shape.aspects : dep::format_aspects(im->shape.format);
    return VkImageMemoryBarrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, VK_ACCESS_MEMORY_WRITE_BIT, kAnyAccess,
                                static_cast<VkImageLayout>(from), static_cast<VkImageLayout>(to), VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
                                handle_from<VkImage>(im->w->real[dev]), VkImageSubresourceRange{asp, 0, im->shape.mips, 0, im->shape.layers}};
}

// F6 (pool_mu held): the next frame's device holds the contents of `imgs` but rests them in another layout than the one that frame
// was recorded against; one barrier batch on that device's half of the present queue (queue order puts it before the next frame's
// work there), waited for on the CPU, bounded, in both wait forms (it is rare: after a proof break with the xfer variant off, or a
// device that could not run a recording). False: it failed (logged, AFR off).
bool run_fixes(MDev& md, Dev& d, const QueueEntry& qe, uint64_t frame, uint32_t owner, Img* const* imgs, const VkImageMemoryBarrier* fix, uint32_t n) {
    const uint32_t dev = owner ^ 1u;
    const char* step = nullptr;
    VkResult r = VK_SUCCESS;
    Dev::Pool* p = pool_for(md, d, qe.family, &step, &r);
    if (!p && !step) step = "a_command_pool", r = VK_ERROR_UNKNOWN;
    if (p && p->lost[dev]) step = "fence_lost", r = VK_ERROR_UNKNOWN;
    if (!step) {
        r = submit_side(md, qe, dev, owner, nullptr, n, p->cb[dev], p->fence[dev], VK_NULL_HANDLE, 0, false, &step, fix);
        if (r == VK_SUCCESS && (r = wait_fence(md, dev, p->fence[dev], false)) != VK_SUCCESS) {
            p->lost[dev] = true;
            step = "wait";
        }
    }
    if (step) {
        d.fails.fetch_add(1, std::memory_order_relaxed);
        WDB_LOG_WARN("AFR_DEP_FAIL dev=D%u frame=%llu step=layout_fix_%s from=%c to=%c images=%u vk=%d", dev_no(md), u(frame), step, owner ? 'b' : 'a',
                     dev ? 'b' : 'a', n, static_cast<int>(r));
        turn_off(md, OffReason::DepTransfer);
        return false;
    }
    {
        std::shared_lock<std::shared_mutex> lk(g_mu);
        for (uint32_t i = 0; i < n; ++i) imgs[i]->dev_layout[dev] = static_cast<uint32_t>(fix[i].newLayout);
    }
    d.layout_fixes.fetch_add(n, std::memory_order_relaxed);
    WDB_LOG_DEBUG("AFR_DEP_LAYOUT_FIX dev=D%u frame=%llu on=%c images=%u first=0x%llx old=%u new=%u", dev_no(md), u(frame), dev ? 'b' : 'a', n,
                  u(reinterpret_cast<uintptr_t>(imgs[0]->w)), static_cast<uint32_t>(fix[0].oldLayout), static_cast<uint32_t>(fix[0].newLayout));
    return true;
}

// ---- ruling 57: the overlapped copy (WDB_AFR_DEPSYNC_WAIT=gpu; afr_depsync_overlap.h, docs/AFR.md 17.10) ----------------

// The longest one job can take on the helper: two bounded fence waits plus the host step and the signal.
uint64_t job_bound_ns(const MDev& md) { return 3 * md.wait_limit_ns + 1000ull * 1000 * 1000; }

// Under pool_mu: the job command buffers and fences of every ring entry, on both devices, from the family's pools.
const char* make_gpu_objects(MDev& md, Dev& d, Dev::Pool& p, VkResult* r) {
    if (p.gmade) return nullptr;
    const uint32_t nr = d.ring.n;
    VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, VK_NULL_HANDLE, VK_COMMAND_BUFFER_LEVEL_PRIMARY, nr};
    const VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, 0};
    VkCommandBuffer cbs[overlap::kRingMax] = {};
    ai.commandPool = p.pool[0];
    if ((*r = md.tab[0]->AllocateCommandBuffers(md.dev[0], &ai, cbs)) != VK_SUCCESS) return "a_command_buffer";
    for (uint32_t k = 0; k < nr; ++k) {
        p.gcb[k][0] = cbs[k];
        if ((*r = md.data->set_loader_data(md.dev[0], cbs[k])) != VK_SUCCESS) return "loader_data";
        if ((*r = md.tab[0]->CreateFence(md.dev[0], &fci, nullptr, &p.gfence[k][0])) != VK_SUCCESS) return "a_fence";
    }
    if (!md.b_usable()) {
        *r = VK_ERROR_DEVICE_LOST;
        return "b_out_of_use";
    }
    const BSanctioned bs;  // gated above
    const VkuDeviceDispatchTable* tb = dtab(&md, 1);
    ai.commandPool = p.pool[1];
    if ((*r = tb->AllocateCommandBuffers(md.dev[1], &ai, cbs)) != VK_SUCCESS) return "b_command_buffer";
    for (uint32_t k = 0; k < nr; ++k) {
        p.gcb[k][1] = cbs[k];
        prepare_icd_dispatchable(cbs[k]);
        if ((*r = tb->CreateFence(md.dev[1], &fci, nullptr, &p.gfence[k][1])) != VK_SUCCESS) return "b_fence";
    }
    p.gmade = true;
    return nullptr;
}

// Under pool_mu: each device's timeline semaphore (value 0).
const char* make_semaphores(MDev& md, Dev& d, VkResult* r) {
    if (d.sem_made) return nullptr;
    VkSemaphoreTypeCreateInfo tci{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, nullptr, VK_SEMAPHORE_TYPE_TIMELINE, 0};
    const VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &tci, 0};
    if ((*r = md.tab[0]->CreateSemaphore(md.dev[0], &sci, nullptr, &d.sem[0])) != VK_SUCCESS) {
        d.sem[0] = VK_NULL_HANDLE;
        return "a_semaphore";
    }
    if (!md.b_usable()) {
        *r = VK_ERROR_DEVICE_LOST;
        return "b_out_of_use";
    }
    const BSanctioned bs;  // gated above
    if ((*r = dtab(&md, 1)->CreateSemaphore(md.dev[1], &sci, nullptr, &d.sem[1])) != VK_SUCCESS) {
        d.sem[1] = VK_NULL_HANDLE;
        return "b_semaphore";
    }
    d.sem_made = true;
    return nullptr;
}

// Jobs in flight are resolved (or the bound passed: false). Any thread but the helper; no lock of this module held but pool_mu.
bool flush_held(MDev& md, Dev& d, touch::Why why);
bool drain_jobs(MDev& md, Dev& d) {
    if (!d.any_job.load(std::memory_order_acquire)) return true;
    (void)flush_held(md, d, touch::Why::Drain);  // ruling 67: a held copy-in is submitted first (the job cannot resolve without it)
    std::unique_lock<std::mutex> lk(d.job_mu);
    if (d.ring.idle()) return true;
    const uint64_t t0 = mono_ns();
    // Review 4 N2: a copy-in that becomes held while this waits (a present on another thread took a ring entry before the flush
    // above and publishes its held copy-in later) is flushed from here, as in the second-queue rule (R2): the job cannot resolve
    // without it, and the helper would otherwise submit it only at its bound.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::nanoseconds(d.ring.n * job_bound_ns(md));
    const bool ok = touch::wait_second_queue(
        lk, d.job_cv, deadline, [&] { return d.ring.idle(); }, [&] { return d.held.load(std::memory_order_acquire) != nullptr; },
        [&] { return flush_held(md, d, touch::Why::Drain); });
    d.ov_drains.fetch_add(1, std::memory_order_relaxed);
    d.ov_drain_ns.fetch_add(mono_ns() - t0, std::memory_order_relaxed);
    if (!ok) WDB_LOG_WARN("AFR_DEP_OVERLAP dev=D%u state=drain_timeout jobs_done=%llu", dev_no(md), u(d.done_seq));
    return ok;
}

// Review F5: an image's channels kept alive because a job may still hold them (drain_jobs timed out).
void note_kept(MDev& md, Dev& d, const Img* im, const char* why) {
    d.ov_kept.fetch_add(1, std::memory_order_relaxed);
    WDB_LOG_WARN("AFR_DEP_OVERLAP dev=D%u state=channels_kept why=%s image=0x%llx", dev_no(md), why, u(reinterpret_cast<uintptr_t>(im->w)));
}

// helper: found on the helper thread, in the middle of the application's next frame: AFR goes off at that frame's end (review F4).
void log_fail(MDev& md, Dev& d, uint64_t frame, const char* step, uint32_t from, uint32_t to, uint32_t n, VkResult r, bool helper = false) {
    d.fails.fetch_add(1, std::memory_order_relaxed);
    WDB_LOG_WARN("AFR_DEP_FAIL dev=D%u frame=%llu step=%s from=%c to=%c images=%u vk=%d", dev_no(md), u(frame), step, from ? 'b' : 'a', to ? 'b' : 'a', n,
                 static_cast<int>(r));
    if (helper) turn_off_at_boundary(md, OffReason::DepTransfer);
    else turn_off(md, OffReason::DepTransfer);
}

// ---- ruling 67: the held copy-in (WDB_AFR_DEPSYNC_AT=touch; afr_depsync_touch.h) ----------------------------------------
// The held copy-in, if any, is submitted now on the reader's half of its present queue (behind its timeline wait). Any thread
// but one holding a queue lock or g_mu; hold_mu serialises it with the other flushes. True: something was flushed. A failed
// submission (B out of use, a lost queue) is logged here and turns AFR off at the frame's end; the copy-in never runs then.
bool flush_held(MDev& md, Dev& d, touch::Why why) {
    if (!d.held.load(std::memory_order_acquire)) return false;
    std::lock_guard<std::mutex> hl(d.hold_mu);
    Dev::Job* j = d.held.load(std::memory_order_acquire);
    if (!j) return false;  // another thread flushed it meanwhile
    bool gone = false;
    {  // review R1, review 4 N1: every image the held copy-in names must still be registered (destroys drain before the driver's call)
        std::shared_lock<std::shared_mutex> lk(g_mu);
        for (uint32_t i = 0; i < j->n && !gone; ++i) gone = !g_img.count(j->img[i]);
    }
    if (touch::held_action(gone) == touch::HeldAct::Cancel) {
        // Review 4 N1: never submitted (it would copy into a destroyed image). The helper still signals the value (cancelled), so
        // nothing waits on it; the job is lost: its other images are stale on the reader, so it fails (AFR off at the frame's end).
        d.fl_after_destroy.fetch_add(1, std::memory_order_relaxed);
        WDB_LOG_WARN("AFR_DEP_OVERLAP dev=D%u state=flush_after_destroy frame=%llu: a held copy-in names an image the application destroyed; cancelled",
                     dev_no(md), u(j->frame));
        {
            std::lock_guard<std::mutex> lk(d.job_mu);
            j->in = touch::In::Failed;
            j->cancelled = true;
            j->why = why;
            j->flush_step = "held_image_destroyed";
            d.held.store(nullptr, std::memory_order_release);
        }
        d.job_cv.notify_all();
        log_fail(md, d, j->frame, j->flush_step, j->from, j->to, j->n, VK_ERROR_UNKNOWN, true);
        return true;
    }
    const char* step = nullptr;
    const VkResult r = submit_recorded(md, j->hq, j->to, j->hcb, j->fence[j->to], d.sem[j->to], j->v, &step);
    const uint64_t held = mono_ns() - j->t_hold;
    {
        std::lock_guard<std::mutex> lk(d.job_mu);
        j->in = r == VK_SUCCESS ? touch::In::Submitted : touch::In::Failed;
        j->why = why;
        j->land = d.fsub.load(std::memory_order_relaxed);  // the frame's submits before this one (all of them at a present)
        j->land_skel = d.skel_main_n.load(std::memory_order_relaxed);
        j->held_ns = held;
        if (r != VK_SUCCESS) j->flush_step = step ? step : "submit";
        d.held.store(nullptr, std::memory_order_release);
    }
    d.job_cv.notify_all();
    d.fl_n[static_cast<int>(why)].fetch_add(1, std::memory_order_relaxed);
    d.fl_held_ns.fetch_add(held, std::memory_order_relaxed);
    add_max(d.fl_held_max, held);
    if (r != VK_SUCCESS) log_fail(md, d, j->frame, j->flush_step, j->from, j->to, j->n, r, true);
    return true;
}
// Abandon (review F6) or a value that will never be signalled: the held copy-in must never run (it would wait for ever, or copy a
// slot that was aborted). Removed from the held state as Failed.
void cancel_held(Dev& d, Dev::Job& j) {
    std::lock_guard<std::mutex> hl(d.hold_mu);
    std::lock_guard<std::mutex> lk(d.job_mu);
    if (j.in != touch::In::Held) return;
    j.in = touch::In::Failed;
    if (d.held.load(std::memory_order_relaxed) == &j) d.held.store(nullptr, std::memory_order_release);
    d.job_cv.notify_all();
}
// The AFR_DEP_SYNC line of a job whose helper part (line) and frame (closed) are both done. Under job_mu: copies the line out.
void emit_sync_locked(Dev::Job& j, char* out, size_t cap) {
    std::snprintf(out, cap, "%s at=%s flush=%s land=%u frame_submits=%u held_us=%llu", j.line, j.in == touch::In::Start ? "start" : "touch",
                  touch::to_string(j.why), j.land, j.frame_subs, u(j.held_ns / 1000));
}

// Ruling 67, at a present (any wait=gpu device, at=start too): the newest job's frame is over; its submit count is known now.
// Prints its AFR_DEP_SYNC when the helper already finished it; the landing totals count here. The frame's submit counter restarts.
void close_frame(MDev& md, Dev& d) {
    (void)md;
    char out[sizeof(Dev::Job::line) + 128];
    bool now = false;
    {
        std::lock_guard<std::mutex> lk(d.job_mu);
        Dev::Job* j = d.last_job;
        if (j && !j->closed && j->in != touch::In::Held) {
            j->closed = true;
            j->frame_subs = d.fsub.load(std::memory_order_relaxed);
            if (j->in == touch::In::Submitted) {
                d.fl_land_sum.fetch_add(j->land, std::memory_order_relaxed);
                d.fl_subs_sum.fetch_add(j->frame_subs, std::memory_order_relaxed);
                d.fl_closed.fetch_add(1, std::memory_order_relaxed);
                if (j->land == 0) d.fl_land_first.fetch_add(1, std::memory_order_relaxed);
                else if (j->land >= j->frame_subs) d.fl_land_last.fetch_add(1, std::memory_order_relaxed);
            } else if (j->in == touch::In::Start && j->o.in_submitted) {
                d.fl_n[0].fetch_add(1, std::memory_order_relaxed);
                d.fl_subs_sum.fetch_add(j->frame_subs, std::memory_order_relaxed);
                d.fl_closed.fetch_add(1, std::memory_order_relaxed);
                d.fl_land_first.fetch_add(1, std::memory_order_relaxed);
            }
            if ((now = j->line_ready)) emit_sync_locked(*j, out, sizeof out);
        }
        d.fsub.store(0, std::memory_order_relaxed);
    }
    if (now) WDB_LOG_DEBUG("%s", out);
}

// Review R7: the AFR_DEP_SYNC lines whose helper part is done but whose frame no later present closed (the last job of a run,
// under start too) are written now: quiesce and device destruction, after the helper has left. frame_submits: the submits so far.
void emit_pending_lines(Dev& d) {
    std::vector<std::string> out;
    {
        std::lock_guard<std::mutex> lk(d.job_mu);
        for (Dev::Job& j : d.jobs) {
            if (!j.line_ready || j.closed) continue;
            j.closed = true;
            j.frame_subs = d.fsub.load(std::memory_order_relaxed);
            char buf[sizeof(Dev::Job::line) + 128];
            emit_sync_locked(j, buf, sizeof buf);
            out.emplace_back(buf);
        }
    }
    for (const std::string& l : out) WDB_LOG_DEBUG("%s", l.c_str());
}

// The helper's work for one job: every path ends with the slots released or aborted, the ring entry free, and (when the copy-in
// was submitted and the reader can be called) its value signalled. afr_depsync_overlap.h plan_after_out / finish.
void process(MDev& md, Dev& d, Dev::Job& j) {
    VkResult r = VK_SUCCESS, rf = VK_SUCCESS;
    if (d.test_hold_ms) std::this_thread::sleep_for(std::chrono::milliseconds(d.test_hold_ms));  // WDB_TEST_DSYNC_HOLD_MS
    if (d.test_throw_job && j.seq + 1 == d.test_throw_job) throw std::runtime_error("WDB_TEST_DSYNC_FAIL=throw");  // review F6
    if (j.o.out_submitted) {
        r = wait_fence(md, j.from, j.fence[j.from], true);
        j.o.out_done = r == VK_SUCCESS;
        if (!j.o.out_done) {
            rf = r;
            if (j.pool) j.pool->glost[j.k][j.from].store(true, std::memory_order_relaxed);
        }
    }
    const uint64_t t1 = mono_ns();
    if (!j.present_step && j.o.out_done) {
        bool ok = !(d.test_fail_job && j.seq + 1 == d.test_fail_job);  // WDB_TEST_DSYNC_FAIL
        if (!ok) rf = VK_ERROR_UNKNOWN;
        for (uint32_t i = 0; ok && i < j.n; ++i) {
            uint64_t copy_ns = 0;
            if ((r = xfer::host_step(*j.ch[i], j.slot, nullptr, &copy_ns)) != VK_SUCCESS) ok = false, rf = r;
        }
        for (uint32_t i = 0; ok && i < j.n; ++i)
            if (!xfer::mark_consuming(*j.ch[i], j.slot)) ok = false, rf = VK_ERROR_UNKNOWN;
        j.o.host_done = ok;
    }
    const uint64_t t2 = mono_ns();
    j.o.can_signal = j.to == 0 || md.b_usable();
    {  // ruling 67: the copy-in may be held (recorded, not yet submitted) or already flushed
        std::lock_guard<std::mutex> lk(d.job_mu);
        j.o.in_held = j.in == touch::In::Held || j.cancelled;  // review 4 N1: a cancelled copy-in's value is still signalled
        if (j.in == touch::In::Submitted) j.o.in_submitted = true;
    }
    const overlap::Plan plan = overlap::plan_after_out(j.o);
    if (j.o.in_held && !plan.signal) cancel_held(d, j);  // a B out of use: the value is never signalled, so the copy-in must not run
    if (plan.signal) {
        bool need;
        {
            std::lock_guard<std::mutex> lk(d.job_mu);
            need = d.book[j.to].note_signal(j.v);
        }
        if (need) {
            const VkSemaphoreSignalInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO, nullptr, d.sem[j.to], j.v};
            std::optional<BSanctioned> bs;
            if (j.to == 1) bs.emplace();  // checked usable just above (can_signal)
            r = (j.to == 1 ? dtab(&md, 1) : md.tab[0])->SignalSemaphore(md.dev[j.to], &si);
            if (btrace::on()) btrace::layer_host_signal(md, j.to, d.sem[j.to], j.v, "dsync_signal", r);
            j.o.signalled = r == VK_SUCCESS;
            if (!j.o.signalled) rf = r;
        } else {
            j.o.signalled = true;
        }
    } else if (j.o.in_submitted) {
        d.ov_unsignalled.fetch_add(1, std::memory_order_relaxed);  // a B out of use: its queue is abandoned with it
    }
    const uint64_t t_sig = mono_ns();
    {
        std::lock_guard<std::mutex> lk(d.job_mu);
        j.signalled_flag = true;
    }
    if (j.o.in_held) {
        // Ruling 67: the copy-in is submitted by the reader's first touching submit, its next present, a drain or the second-queue
        // rule; the helper waits for that (bounded) and submits it itself when the bound passes (flush=bound).
        bool still;
        {
            std::unique_lock<std::mutex> lk(d.job_mu);
            still = !d.job_cv.wait_for(lk, std::chrono::nanoseconds(job_bound_ns(md)), [&] { return !touch::helper_must_wait_submit(j.in); });
        }
        if (still) {
            WDB_LOG_WARN("AFR_DEP_OVERLAP dev=D%u state=held_bound frame=%llu: a held copy-in was not submitted within the bound; the helper submits it",
                         dev_no(md), u(j.frame));
            (void)flush_held(md, d, touch::Why::Bound);
        }
        std::lock_guard<std::mutex> lk(d.job_mu);
        j.o.in_submitted = j.in == touch::In::Submitted;
        j.o.in_held = false;
    }
    if (j.o.signalled && j.o.in_submitted) {
        r = wait_fence(md, j.to, j.fence[j.to], true);
        j.o.in_done = r == VK_SUCCESS;
        if (!j.o.in_done) {
            rf = r;
            if (j.pool) j.pool->glost[j.k][j.to].store(true, std::memory_order_relaxed);
        }
    }
    const uint64_t t3 = mono_ns();
    const overlap::Finish f = overlap::finish(j.o, j.from, j.to);
    for (uint32_t i = 0; i < j.n; ++i) {
        if (f.ok) (void)xfer::release_slot(*j.ch[i], j.slot);
        else xfer::abort_slot(*j.ch[i], j.slot, f.busy);
    }
    if (!f.ok) {
        if (!j.present_step && !j.flush_step)  // the present or the flush logged its own
            log_fail(md, d, j.frame, overlap::fail_step(j.o, nullptr), j.from, j.to, j.n, rf, true);
    } else {
        uint64_t bytes = 0;
        for (uint32_t i = 0; i < j.n; ++i) bytes += j.img_bytes[i];
        const uint64_t ns = t3 - j.t0;
        const uint32_t dir = j.from & 1u;
        d.syncs.fetch_add(1, std::memory_order_relaxed);
        d.images.fetch_add(j.n, std::memory_order_relaxed);
        d.bytes.fetch_add(bytes, std::memory_order_relaxed);
        // us_avg / us_max keep their cpu meaning, the time the present spent on the copy (review F9); the job's wall time, from
        // the present's start to the copy-in seen done, is job_us_avg / job_us_max.
        d.ns.fetch_add(j.t_present - j.t0, std::memory_order_relaxed);
        add_max(d.ns_max, j.t_present - j.t0);
        d.ov_job_ns.fetch_add(ns, std::memory_order_relaxed);
        add_max(d.ov_job_max, ns);
        d.dir_n[dir].fetch_add(1, std::memory_order_relaxed);
        d.dir_images[dir].fetch_add(j.n, std::memory_order_relaxed);
        d.dir_out_ns[dir].fetch_add(t1 - j.t0, std::memory_order_relaxed);  // from the present's start to the copy-out seen done
        d.dir_host_ns[dir].fetch_add(t2 - t1, std::memory_order_relaxed);
        d.dir_in_ns[dir].fetch_add(t3 - t2, std::memory_order_relaxed);    // from the host step's end to the copy-in seen done
        d.ov_syncs.fetch_add(1, std::memory_order_relaxed);
        const uint64_t first = j.t_first_sub.load(std::memory_order_relaxed);
        int64_t ahead = -1;
        if (first && first < t_sig) {
            ahead = static_cast<int64_t>((t_sig - first) / 1000);
            d.ov_ahead_n.fetch_add(1, std::memory_order_relaxed);
            d.ov_ahead_ns.fetch_add(t_sig - first, std::memory_order_relaxed);
            add_max(d.ov_ahead_max, t_sig - first);
        }
        // Ruling 67: printed with at= flush= land= frame_submits= held_us= once the frame is closed too (emit_sync_locked).
        char head[512];
        std::snprintf(head, sizeof head,
                      "AFR_DEP_SYNC dev=D%u frame=%llu from=%c to=%c images=%u bytes=%llu us=%llu skipped=%u us_out=%llu us_host=%llu us_in=%llu wait=gpu "
                      "us_present=%llu ahead_us=%lld",
                      dev_no(md), u(j.frame), j.from ? 'b' : 'a', j.to ? 'b' : 'a', j.n, u(bytes), u(ns / 1000), j.skipped, u((t1 - j.t0) / 1000),
                      u((t2 - t1) / 1000), u((t3 - t2) / 1000), u((j.t_present - j.t0) / 1000), static_cast<long long>(ahead));
        char out[sizeof j.line + 128];
        bool now = false;
        {
            std::lock_guard<std::mutex> lk(d.job_mu);
            std::snprintf(j.line, sizeof j.line, "%s", head);
            j.line_ready = true;
            if ((now = j.closed)) emit_sync_locked(j, out, sizeof out);
        }
        if (now) WDB_LOG_DEBUG("%s", out);
    }
    std::lock_guard<std::mutex> lk(d.job_mu);
    d.ring.done(j.k);
    d.done_seq = j.seq + 1;
    d.job_cv.notify_all();
}

// Review F6: process() left through an exception; the job is resolved here so nothing waits for it for ever. The value is
// signalled when the copy-in was submitted and the reader can be called (its copy then runs on whatever the slot holds: the
// job failed, AFR goes off); each submitted side is waited for (bounded) and the slots are aborted with the sides not seen done
// kept busy (their fences are never reused); AFR_DEP_FAIL step=helper_exception.
void abandon(MDev& md, Dev& d, Dev::Job& j) {
    cancel_held(d, j);  // ruling 67: a held copy-in never runs once its job is abandoned
    bool resolved, need = false;
    {
        std::lock_guard<std::mutex> lk(d.job_mu);
        resolved = d.done_seq > j.seq;
        if (j.in == touch::In::Submitted) j.o.in_submitted = true;  // ruling 67: flushed before process() learned it
        if (!resolved && j.o.in_submitted && !j.signalled_flag && (j.to == 0 || md.b_usable())) need = d.book[j.to].note_signal(j.v);
        j.signalled_flag = true;
    }
    if (resolved) return;
    // The copy-out first (bounded), then the value, then the copy-in (bounded): a side seen done does not stay busy.
    const bool out_done = !j.o.out_submitted || j.o.out_done || wait_fence(md, j.from, j.fence[j.from], true) == VK_SUCCESS;
    bool signalled = j.o.signalled;
    if (need) {
        const VkSemaphoreSignalInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO, nullptr, d.sem[j.to], j.v};
        std::optional<BSanctioned> bs;
        if (j.to == 1) bs.emplace();
        signalled = (j.to == 1 ? dtab(&md, 1) : md.tab[0])->SignalSemaphore(md.dev[j.to], &si) == VK_SUCCESS;
        if (btrace::on()) btrace::layer_host_signal(md, j.to, d.sem[j.to], j.v, "dsync_signal_abandon", signalled ? VK_SUCCESS : VK_ERROR_UNKNOWN);
    }
    const bool in_done = !j.o.in_submitted || j.o.in_done || (signalled && wait_fence(md, j.to, j.fence[j.to], true) == VK_SUCCESS);
    const uint8_t busy = static_cast<uint8_t>((out_done ? 0 : overlap::dev_busy(j.from)) | (in_done ? 0 : overlap::dev_busy(j.to)));
    if (j.pool) {
        if (!out_done) j.pool->glost[j.k][j.from].store(true, std::memory_order_relaxed);
        if (!in_done) j.pool->glost[j.k][j.to].store(true, std::memory_order_relaxed);
    }
    for (uint32_t i = 0; i < j.n; ++i) xfer::abort_slot(*j.ch[i], j.slot, busy);
    log_fail(md, d, j.frame, "helper_exception", j.from, j.to, j.n, VK_ERROR_UNKNOWN, true);
    std::lock_guard<std::mutex> lk(d.job_mu);
    d.ring.done(j.k);
    d.done_seq = j.seq + 1;
    d.job_cv.notify_all();
}

void helper_main(MDev* md, Dev* d) {
    for (;;) {
        Dev::Job* j = nullptr;
        {
            std::unique_lock<std::mutex> lk(d->job_mu);
            d->job_cv.wait(lk, [&] { return d->stop || !d->fifo.empty(); });
            if (d->fifo.empty()) return;  // stop, nothing left
            j = d->fifo.front();
            d->fifo.pop_front();
        }
        if (!guarded("dsync::overlap_job", [&] { process(*md, *d, *j); })) guard_void("dsync::overlap_abandon", [&] { abandon(*md, *d, *j); });
    }
}

// Under pool_mu: gpu asked and usable for this present (the semaphores, the pools' job objects). A failure is a fallback to the
// CPU-waited form for good (logged once), after the jobs in flight are resolved.
bool gpu_ready(MDev& md, Dev& d, const QueueEntry& qe) {
    if (d.knob_wait != overlap::Wait::Gpu) return false;
    if (d.fb.load(std::memory_order_relaxed) != static_cast<uint8_t>(overlap::Fallback::None)) {
        d.ov_fallback_syncs.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    VkResult r = VK_SUCCESS;
    const char* step = nullptr;
    overlap::Fallback why = overlap::Fallback::None;
    if ((step = make_semaphores(md, d, &r))) {
        why = overlap::Fallback::Semaphore;
    } else {
        Dev::Pool* p = pool_for(md, d, qe.family, &step, &r);
        if (!p) return false;  // the family's pool itself failed: the CPU-waited form reports it as it always did (AFR off)
        if ((step = make_gpu_objects(md, d, *p, &r))) why = overlap::Fallback::Pool;
    }
    if (why == overlap::Fallback::None) return true;
    if (!drain_jobs(md, d)) {  // review F5: a job still holds the slots the CPU-waited form would use: no transfer now, AFR off
        log_fail(md, d, md.afr ? md.afr->frame.load(std::memory_order_relaxed) : 0, "fallback_drain", 0, 1, 0, VK_TIMEOUT);
        d.fb.store(static_cast<uint8_t>(why), std::memory_order_relaxed);
        return false;
    }
    d.fb.store(static_cast<uint8_t>(why), std::memory_order_relaxed);
    d.ov_fallback_syncs.fetch_add(1, std::memory_order_relaxed);
    WDB_LOG_WARN("AFR_DEP_OVERLAP dev=D%u state=fallback wait=cpu reason=%s step=%s vk=%d", dev_no(md), overlap::to_string(why), step ? step : "none",
                 static_cast<int>(r));
    return false;
}

// The GPU-waited transfer of `items` (pool_mu held): the copy-out and the copy-in submitted, the job handed to the helper.
void present_gpu(MDev& md, Dev& d, const QueueEntry& qe, uint64_t frame, uint32_t from, Item* items, uint32_t n, uint32_t current, uint64_t t0) {
    const uint32_t to = from ^ 1u;
    const uint32_t slot = overlap::job_slot(d.dir_jobs[from & 1u], d.slots_dir);  // pool_mu: presents of the device are serialised
    uint32_t k;
    uint64_t seq;
    {
        std::unique_lock<std::mutex> lk(d.job_mu);
        auto may = [&] { return overlap::may_start(d.ring, d.job_from, d.job_slot, from, slot); };
        if (!may()) {  // back-pressure: the entry's job (n owner changes ago), or a job in flight on the same slot, still runs
            d.ov_bp.fetch_add(1, std::memory_order_relaxed);
            const uint64_t tb = mono_ns();
            (void)d.job_cv.wait_for(lk, std::chrono::nanoseconds(d.ring.n * job_bound_ns(md)), may);
            d.ov_bp_ns.fetch_add(mono_ns() - tb, std::memory_order_relaxed);
            if (!may()) {
                lk.unlock();
                log_fail(md, d, frame, "backpressure", from, to, n, VK_TIMEOUT);
                return;
            }
        }
        seq = d.ring.seq;
        k = d.ring.take();
        d.job_from[k] = from;
        d.job_slot[k] = slot;
        ++d.dir_jobs[from & 1u];
        // What the submit hook reads (under job_mu) is set in the same hold as the take.
        Dev::Job& jj = d.jobs[k];
        jj.seq = seq;
        jj.from = from;
        jj.to = to;
        jj.q[0] = qe.a;
        jj.q[1] = qe.b;
        jj.signalled_flag = false;
        jj.t_first_sub.store(0, std::memory_order_relaxed);
        jj.in = touch::In::Start;  // ruling 67: set again below (Held) before the job is published
        jj.why = touch::Why::Start;
        jj.land = jj.frame_subs = 0;
        jj.held_ns = 0;
        jj.closed = jj.line_ready = false;
        jj.flush_step = nullptr;
        jj.land_skel = 0;
        jj.cancelled = false;
        jj.line[0] = 0;
    }
    Dev::Job& j = d.jobs[k];
    j.frame = frame;
    j.k = k;
    j.slot = slot;
    j.n = n;
    j.skipped = current;
    j.v = 0;
    j.o = overlap::Outcome{};
    j.present_step = nullptr;
    j.present_r = VK_SUCCESS;
    j.t0 = t0;
    for (uint32_t i = 0; i < n; ++i) {
        j.ch[i] = items[i].im->ch[from];
        j.img_bytes[i] = items[i].im->bytes;
        j.img[i] = items[i].im->w;
    }
    // Ruling 67: the copy-in is recorded now and submitted at the first touch; not held (reviews R5 / R6) when an image is sparse,
    // bound in a way the layer did not see, or shares its memory range with another binding: it goes at the start then.
    bool hold = d.at == touch::At::Touch;
    if (hold) {
        touch::ImgBind ib[kMaxItems];
        bool buf_alias = false;  // ruling 70: an image overlapped by buffers only (non-linear): held anyway
        bool need_log = false;
        {
            std::shared_lock<std::shared_mutex> lk(g_mu);
            for (uint32_t i = 0; i < n; ++i) {
                const Img* im = items[i].im;
                ib[i] = touch::ImgBind{im->sparse, im->bound && im->mem, im->aliased && touch::alias_refuses(im->akind, im->linear), im->external};
                buf_alias = buf_alias || (im->aliased && !ib[i].aliased);
                need_log = need_log || !(im->alias_logged || (!im->aliased && im->bound && im->mem && !im->sparse));
            }
        }
        const touch::NoHold nh = touch::hold_refused(ib, n);
        if (nh != touch::NoHold::None) {
            hold = false;
            d.nohold_n[static_cast<int>(nh)].fetch_add(1, std::memory_order_relaxed);
        } else if (buf_alias) {
            d.hold_alias_buffer.fetch_add(1, std::memory_order_relaxed);
        }
        // Review R5's evidence, once per image (ruling 70: kind= what overlaps it, held= whether this job was held).
        std::unique_lock<std::shared_mutex> lk(g_mu, std::defer_lock);
        if (need_log) lk.lock();
        for (uint32_t i = 0; need_log && i < n; ++i) {
            Img* im = items[i].im;
            if (im->alias_logged || (!im->aliased && im->bound && im->mem && !im->sparse)) continue;
            im->alias_logged = true;
            WDB_LOG_INFO("AFR_DEP_ALIAS dev=D%u sig=%s ord=%u nohold=%s why=%s off=%llu size=%llu other_off=%llu other_size=%llu kind=%s held=%d linear=%d", dev_no(md),
                         im->sig.c_str(), im->ord, im->sparse ? "sparse" : !(im->bound && im->mem) ? "unbound" : ib[i].aliased ? "aliased" : "none",
                         im->alias_why ? im->alias_why : "-", u(im->bind_off), u(im->bind_size), u(im->alias_off), u(im->alias_size), touch::to_string(im->akind),
                         hold ? 1 : 0, im->linear ? 1 : 0);
        }
    }
    const char* step = nullptr;
    VkResult r = VK_SUCCESS;
    Dev::Pool* p = pool_for(md, d, qe.family, &step, &r);  // made by gpu_ready
    j.pool = p;
    if (p) {
        j.fence[0] = p->gfence[k][0];
        j.fence[1] = p->gfence[k][1];
        if (p->lost[0] || p->lost[1] || p->glost[k][0].load(std::memory_order_relaxed) || p->glost[k][1].load(std::memory_order_relaxed)) {
            step = "fence_lost";
            r = VK_ERROR_UNKNOWN;
        }
    }
    if (!step) {
        r = submit_side(md, qe, from, from, items, n, p->gcb[k][from], p->gfence[k][from], VK_NULL_HANDLE, 0, false, &step, nullptr, slot);
        j.o.out_submitted = r == VK_SUCCESS;
    }
    j.t_out = mono_ns();
    if (!step) {
        {
            std::lock_guard<std::mutex> lk(d.job_mu);
            j.v = d.book[to].reserve();
        }
        r = submit_side(md, qe, to, from, items, n, p->gcb[k][to], p->gfence[k][to], d.sem[to], j.v, true, &step, nullptr, slot, hold);
        if (hold && r == VK_SUCCESS) {
            j.hq = qe;
            j.hcb = p->gcb[k][to];
            j.t_hold = mono_ns();
        } else {
            j.o.in_submitted = r == VK_SUCCESS;
        }
    }
    j.present_step = step;
    j.present_r = r;
    if (step) {
        log_fail(md, d, frame, step, from, to, n, r);  // as the CPU-waited form, at once; the helper resolves what was submitted
    } else {
        std::shared_lock<std::shared_mutex> lk(g_mu);
        for (uint32_t i = 0; i < n; ++i) {
            Img* im = items[i].im;
            ++im->syncs;
            im->cur |= dep::dev_bit(to);  // the reader's copy is current once the copy-in ran, in the owner's layout
            im->dev_layout[to] = items[i].layout;
        }
    }
    j.t_present = mono_ns();
    d.ov_present_ns.fetch_add(j.t_present - t0, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lk(d.job_mu);
        if (hold && !step) {
            j.in = touch::In::Held;
            d.held.store(&j, std::memory_order_release);  // before the owner moves (the present returns first): a submit routed to the
                                                           // new owner sees it
        }
        d.last_job = &j;
        d.fifo.push_back(&j);
        d.any_job.store(true, std::memory_order_release);
        if (!d.helper.joinable() && !d.stop) d.helper = std::thread(helper_main, &md, &d);
    }
    d.job_cv.notify_all();
    if (d.sk && !step) {  // ruling 68 package L: the reader frame's tracked uses of the job's images (JOBPOS), outside job_mu
        Img* ims[kMaxItems];
        for (uint32_t i = 0; i < n; ++i) ims[i] = items[i].im;
        skel_job_start(md, d, &j, qe.a, frame, j.seq, to, ims, n);
    }
}

}  // namespace

namespace {
// WDB_AFR_DEPSYNC=auto, under pool_mu. A candidate the owner rendered gets its channels at once and is synchronised for
// kLearnFrames presents ("learning": the recon has not yet seen whether a later frame reads it, and a frame that read a stale
// copy would leave its wrong result in an accumulation for good). At the end of the window it stays (promoted: the recon
// classes it persistent / cache / uav) or loses its channels (dropped). A candidate the recon classes so later is promoted
// then. Currency at the start: the device that rendered the frame of its last render-origin write holds the contents (none:
// replicated or undefined contents, current on both); every device's copy is taken to be in the logical layout; the recon's
// counters as of now. (The recon's frame index is its present count, as the AFR frame counter.)
// Ruling 44: the rule is fixed at creation (conservative unless WDB_TEST_DEPSYNC_RULE=reads). Blindness (ruling 41's bindless
// declaration) is still detected and reported, once (AFR_DEP_AUTO state=blind, AFR_DEP_SYNC_TOTAL blind= blind_frame=); it no
// longer changes the rule.
void update_rule(MDev& md, Dev& d, const ::wdb::mirror::dep::Tracker& t, uint64_t frame) {
    const uint64_t bs = t.bindless_submits();
    if (d.blind || !blind_declared(bs)) return;
    d.blind = true;
    d.blind_frame = static_cast<int64_t>(frame);
    WDB_LOG_INFO("AFR_DEP_AUTO dev=D%u state=blind frame=%llu bindless_submits=%llu rule=%s", dev_no(md), u(frame), u(bs), to_string(d.rule));
}

// Ruling 43: a candidate the conservative verdict did not select because it is presented (logged once per image).
void note_presented(MDev& md, Dev& d, Img* im, uint64_t frame, uint64_t bytes) {
    if (im->pres_skip) return;
    im->pres_skip = true;
    ++d.pres_skipped;
    WDB_LOG_INFO("AFR_DEP_AUTO dev=D%u image=0x%llx state=presented frame=%llu sig=%s ord=%u bytes=%llu rule=%s", dev_no(md), u(reinterpret_cast<uintptr_t>(im->w)),
                 u(frame), im->sig.c_str(), im->ord, u(bytes), to_string(d.rule));
}

// Ruling 43: at each present, every presented image left unselected (no channels) that the recon saw written since the previous
// present counts as one transfer not made when the owner changes (A's memory size).
void count_presented(Dev& d, const ::wdb::mirror::dep::Tracker& t, bool owner_change) {
    std::shared_lock<std::shared_mutex> lk(g_mu);
    for (Img* im : d.imgs) {
        if (!im->pres_skip || im->why || im->active) continue;
        uint64_t w = 0, us = 0, bs = 0;
        if (!t.write_seqs(im->w, &w, &us, &bs)) continue;
        const bool written = im->pseen && w != im->pseen_w;
        im->pseen = true, im->pseen_w = w;
        if (!written || !owner_change) continue;
        ::wdb::mirror::dep::ResCounts c;
        uint64_t b = 0;
        if (!t.image_counts(im->w, &c, &b)) continue;
        ++d.pres_saved_n;
        d.pres_saved_bytes += b;
    }
}

// The rule's choice for one candidate: select now? `first` says why (the conservative rule's first access, or the class; under
// rule=exact also proved | pending | proof_break).
bool selects(MDev& md, Dev& d, const ::wdb::mirror::dep::Tracker& t, Img* im, bool classed, ::wdb::mirror::dep::ResClass c, const char** first,
             uint64_t* tbytes, uint64_t frame) {
    ::wdb::mirror::dep::ResCounts counts;
    uint64_t b = 0;
    if (!t.image_counts(im->w, &counts, &b)) counts = {};
    if (tbytes) *tbytes = b;
    const bool by_reads = rule_selects(Rule::Reads, classed, c, counts);
    if (d.rule == Rule::Reads) {
        *first = "class";
        return by_reads;
    }
    if (d.rule == Rule::Exact) {
        namespace pf = ::wdb::mirror::afr::dsync::proof;
        if (im->first_scan == UINT64_MAX) im->first_scan = frame;
        if (t.image_proof(im->w, &im->proof)) {
            // The learning window covers a pending proof (it synchronises meanwhile); measure-only mode has none: kLearnFrames presents
            // from the first look stand in for it.
            const bool learning = (d.measure || d.learn) ? frame < im->first_scan + kLearnFrames : (!im->learned || (im->active && frame < im->learn_end));
            switch (pf::exact_choice(im->proof, im->proof_left, learning)) {
                case pf::Choice::LeaveOut:
                    if (!im->proof_left) {
                        im->proof_left = true;
                        ++d.proof_left;
                        WDB_LOG_INFO("AFR_DEP_AUTO dev=D%u image=0x%llx state=proved frame=%llu sig=%s ord=%u bytes=%llu rule=%s proof_ok=%u",
                                     dev_no(md), u(reinterpret_cast<uintptr_t>(im->w)), u(frame), im->sig.c_str(), im->ord, u(b), to_string(d.rule),
                                     im->proof.ok_frames);
                    }
                    *first = "proved";
                    return false;
                case pf::Choice::Promote:
                    ++d.proof_promoted;
                    *first = "proof_break";
                    return true;
                case pf::Choice::Defer: *first = "pending"; return false;
                case pf::Choice::Conservative: break;
            }
        }
    }
    // Ruling 44: the conservative verdict together with what the recon sees (the reads rule's class).
    const ConsOut co = cons_verdict(counts, d.sync_presented);
    if (co.v == Cons::Select) return *first = co.first, true;
    *first = by_reads ? "class" : co.first;
    return by_reads;
}

// Ruling 56: the proof's state for the AFR_DEP_AUTO lines (proof=<proved|pending|why> proof_ok=<frames>; "-" under other rules).
const char* proof_word(const Dev& d, const Img* im) {
    return d.rule == Rule::Exact ? ::wdb::mirror::afr::dsync::proof::to_string(im->proof.why) : "-";
}

void promote(MDev& md, Dev& d, uint64_t frame) {
    ::wdb::mirror::dep::Tracker* t = md.dep;
    if (!t) return;
    update_rule(md, d, *t, frame);
    Img* cand[kMaxItems];
    uint32_t n = 0;
    {
        std::shared_lock<std::shared_mutex> lk(g_mu);
        // Up to kMaxItems per present: the images the proof left out first (a broken proof promotes at the next present), then
        // round robin from where the last present stopped.
        n = pick_candidates(d.imgs, &d.scan, &d.left_scan, cand, kMaxItems, d.proof_left > 0,
                            [](const Img* im) { return im->candidate && !im->why && !im->refused; }, [](const Img* im) { return im->proof_left; });
    }
    for (uint32_t i = 0; i < n; ++i) {
        Img* im = cand[i];
        ::wdb::mirror::dep::ResClass c = ::wdb::mirror::dep::ResClass::Transient;
        const bool classed = t->resource_class(im->w, &c);
        const char* first = "none";
        uint64_t cb = 0;
        const bool keep = selects(md, d, *t, im, classed, c, &first, &cb, frame);
        if (keep) im->pres_skip = false;
        else if (!std::strcmp(first, "presented")) note_presented(md, d, im, frame, cb);
        const int64_t lw = t->frame_of_last_render_write(im->w, 0);
        const char* cls = classed ? ::wdb::mirror::dep::to_string(c) : "none";
        if (im->active) {  // learning
            if (keep) {
                im->why = cls;
                im->first = first;
                d.promotions.fetch_add(1, std::memory_order_relaxed);
                (std::strcmp(first, "untouched") ? d.sel_reads : d.sel_cons).fetch_add(1, std::memory_order_relaxed);
                WDB_LOG_INFO("AFR_DEP_AUTO dev=D%u image=0x%llx state=promoted reason=%s frame=%llu sig=%s ord=%u bytes=%llu rung=%s cur=%s rule=%s first=%s "
                             "proof=%s proof_ok=%u",
                             dev_no(md), u(reinterpret_cast<uintptr_t>(im->w)), im->why, u(frame), im->sig.c_str(), im->ord, u(im->bytes),
                             xfer::to_string(xfer::rung(*im->ch[0])), dep::dev_mask_name(im->cur), to_string(d.rule), first, proof_word(d, im),
                             im->proof.ok_frames);
            } else if (frame >= im->learn_end) {
                // ruling 57: no job uses them then; a drain that timed out keeps them (review F5)
                const bool keep = !im->audited && d.any_job.load(std::memory_order_acquire) && !drain_jobs(md, d);
                if (keep) note_kept(md, d, im, "drop");
                if (!im->audited)  // an audited image keeps its channels for the audit's readback
                    for (xfer::Channel*& ch : im->ch)
                        if (ch) {
                            if (!keep) xfer::destroy(md, ch, xfer::kBusyNone, false);  // every transfer was waited for in its present
                            ch = nullptr;
                        }
                im->active = false;
                d.dropped.fetch_add(1, std::memory_order_relaxed);
                d.tracked.fetch_sub(1, std::memory_order_relaxed);
                WDB_LOG_DEBUG("AFR_DEP_AUTO dev=D%u image=0x%llx state=dropped reason=%s frame=%llu sig=%s ord=%u rule=%s first=%s proof=%s proof_ok=%u",
                              dev_no(md), u(reinterpret_cast<uintptr_t>(im->w)), cls, u(frame), im->sig.c_str(), im->ord, to_string(d.rule), first,
                              proof_word(d, im), im->proof.ok_frames);
            }
            continue;
        }
        const bool learn = !keep && lw >= 0 && !im->learned && kLearnFrames > 0;
        if (!keep && !learn) continue;
        const char* step = nullptr;
        VkResult r = VK_SUCCESS;
        if (im->audited && im->ch[0] && im->ch[1]) {
            im->active = true;  // an audited candidate has had its channels since creation
        } else if (!make_channels(md, im, &step, &r)) {
            for (xfer::Channel*& ch : im->ch)
                if (ch) xfer::destroy(md, ch, xfer::kBusyNone, false), ch = nullptr;
            im->active = false;
            im->refused = true;
            d.promo_refused.fetch_add(1, std::memory_order_relaxed);
            WDB_LOG_WARN("AFR_DEP_AUTO dev=D%u image=0x%llx state=refused reason=%s frame=%llu sig=%s ord=%u step=%s vk=%d", dev_no(md),
                         u(reinterpret_cast<uintptr_t>(im->w)), cls, u(frame), im->sig.c_str(), im->ord, step, static_cast<int>(r));
            continue;
        }
        im->cur = lw < 0 ? dep::kDevBoth : dep::dev_bit(pattern_owner(md.afr->opt.pattern, static_cast<uint64_t>(lw)));
        uint32_t dl[2];
        {
            std::shared_lock<std::shared_mutex> lk(g_mu);  // the layouts are written by the submit hook under g_mu (exclusive)
            promoted_layouts(!std::strcmp(first, "proof_break"), im->layout, im->dev_layout);
            dl[0] = im->dev_layout[0], dl[1] = im->dev_layout[1];
        }
        im->seen = t->write_seqs(im->w, &im->seen_w, &im->seen_u, &im->seen_b);
        d.tracked.fetch_add(1, std::memory_order_relaxed);
        if (learn) {
            im->learned = true;  // one learning window per image
            im->learn_end = frame + kLearnFrames;
            d.learning.fetch_add(1, std::memory_order_relaxed);
            WDB_LOG_DEBUG("AFR_DEP_AUTO dev=D%u image=0x%llx state=learning reason=%s frame=%llu sig=%s ord=%u bytes=%llu cur=%s", dev_no(md),
                          u(reinterpret_cast<uintptr_t>(im->w)), cls, u(frame), im->sig.c_str(), im->ord, u(im->bytes), dep::dev_mask_name(im->cur));
            continue;
        }
        im->why = cls;
        im->first = first;
        d.promotions.fetch_add(1, std::memory_order_relaxed);
        (std::strcmp(first, "untouched") ? d.sel_reads : d.sel_cons).fetch_add(1, std::memory_order_relaxed);
        WDB_LOG_INFO("AFR_DEP_AUTO dev=D%u image=0x%llx state=promoted reason=%s frame=%llu sig=%s ord=%u bytes=%llu rung=%s cur=%s rule=%s first=%s "
                     "proof=%s proof_ok=%u layout_a=%u layout_b=%u",
                     dev_no(md), u(reinterpret_cast<uintptr_t>(im->w)), im->why, u(frame), im->sig.c_str(), im->ord, u(im->bytes),
                     xfer::to_string(xfer::rung(*im->ch[0])), dep::dev_mask_name(im->cur), to_string(d.rule), first, proof_word(d, im), im->proof.ok_frames,
                     dl[0], dl[1]);
    }
}

// Ruling 41, measure-only (Dev::measure): the same selection with no channels and no copies. A candidate the rule selects is
// logged once (state=would_promote); at every present after which the pattern would change owner, each selected image the recon
// saw written since the previous present (as when=written: its write counter, a submit it could not follow, a bindless bind for a
// storage image) is counted as one transfer of its A memory size (AFR_DEP_WOULD_SYNC, DEBUG; totals in AFR_DEP_SYNC_TOTAL).
void measure_present(MDev& md, Dev& d, uint64_t frame) {
    ::wdb::mirror::dep::Tracker* t = md.dep;
    if (!t) return;
    update_rule(md, d, *t, frame);
    Img* cand[kMaxItems];
    uint32_t n = 0;
    {
        std::shared_lock<std::shared_mutex> lk(g_mu);
        const size_t total = d.imgs.size();
        size_t i = 0;
        for (; i < total && n < kMaxItems; ++i) {
            Img* im = d.imgs[(d.scan + i) % total];
            if (im->candidate && !im->why) cand[n++] = im;
        }
        d.scan = total ? (d.scan + i) % total : 0;
    }
    for (uint32_t i = 0; i < n; ++i) {
        Img* im = cand[i];
        ::wdb::mirror::dep::ResClass c = ::wdb::mirror::dep::ResClass::Transient;
        const bool classed = t->resource_class(im->w, &c);
        const char* first = "none";
        uint64_t tb = 0;
        if (!selects(md, d, *t, im, classed, c, &first, &tb, frame)) {
            if (!std::strcmp(first, "presented")) note_presented(md, d, im, frame, tb);
            continue;
        }
        im->pres_skip = false;
        im->why = classed ? ::wdb::mirror::dep::to_string(c) : "none";
        im->first = first;
        im->bytes = tb;
        im->seen = t->write_seqs(im->w, &im->seen_w, &im->seen_u, &im->seen_b);
        d.promotions.fetch_add(1, std::memory_order_relaxed);
        (std::strcmp(first, "untouched") ? d.sel_reads : d.sel_cons).fetch_add(1, std::memory_order_relaxed);
        WDB_LOG_INFO("AFR_DEP_AUTO dev=D%u image=0x%llx state=would_promote reason=%s frame=%llu sig=%s ord=%u bytes=%llu rule=%s first=%s proof=%s proof_ok=%u",
                     dev_no(md), u(reinterpret_cast<uintptr_t>(im->w)), im->why, u(frame), im->sig.c_str(), im->ord, u(tb), to_string(d.rule), first,
                     proof_word(d, im), im->proof.ok_frames);
    }
    const Pattern& pt = d.pattern;
    const uint8_t owner = pattern_owner(pt, frame), next = pattern_owner(pt, frame + 1);
    count_presented(d, *t, owner != next);
    uint32_t imgs = 0;
    uint64_t bytes = 0, first_img = 0;
    {
        std::shared_lock<std::shared_mutex> lk(g_mu);
        for (Img* im : d.imgs) {
            if (!im->why) continue;
            uint64_t w = 0, us = 0, bs = 0;
            const bool known = t->write_seqs(im->w, &w, &us, &bs);
            const bool written = !known || !im->seen || w != im->seen_w || us != im->seen_u || (im->storage && bs != im->seen_b);
            if (known) im->seen = true, im->seen_w = w, im->seen_u = us, im->seen_b = bs;
            if (d.learn) ++im->lseen, im->lwrit += written ? 1 : 0;  // ruling 63: how often it is written (rarely_written)
            if (owner == next || !written) continue;
            if (!imgs) first_img = reinterpret_cast<uintptr_t>(im->w);
            ++imgs;
            bytes += im->bytes;
        }
    }
    if (owner == next) return;
    ++d.would_owner_changes;
    if (!imgs) return;
    ++d.would_syncs;
    d.would_images += imgs;
    d.would_bytes += bytes;
    WDB_LOG_DEBUG("AFR_DEP_WOULD_SYNC dev=D%u frame=%llu from=%c to=%c images=%u bytes=%llu first=0x%llx rule=%s", dev_no(md), u(frame), owner ? 'b' : 'a',
                  next ? 'b' : 'a', imgs, u(bytes), u(first_img), to_string(d.rule));
}
}  // namespace

// ---- ruling 63: the learning run (docs/AFR.md 17.14) ----------------------------------------------------------------------
// exec=both with verify: before each frame the device-B copies of the trial's candidates are spoiled (a layer-owned clear on B's
// half of the present queue, after B's previous frame, before its next one); B's finished frame is compared with A's by the
// verify (pattern b: every frame); a trial's frames are judged against the noise floor measured with nothing spoiled; then every
// candidate is copied from A to B (the repair) and a few frames pass before the next trial. Candidates: the images the selection
// would promote in owner mode (measure_present's choice, im->why), as profile lines name them (signature and ordinal).
struct Learn {
    learn::Knobs k;
    learn::Search search;
    std::vector<learn::Learned> tab;  // index = Img::lidx
    std::vector<uint32_t> seen, writ;  // per candidate: Img::lseen / lwrit as of the last present (kept when the image goes)
    std::mutex smu;                   // leaf: the verify's samples (afr_present.cpp, any thread)
    std::vector<learn::Sample> inbox;  // under smu
    enum class Ph : uint8_t { Warm, Base, BaseWait, Ready, Trial, Heal, Settle, Stopped } ph = Ph::Warm;
    std::unordered_map<uint64_t, uint32_t> expect;  // compared frame -> trial id (0: the baseline)
    learn::Floor floor;
    learn::Floor base;  // W12-F1: the baseline's floor alone (floor: raised by control trials that differed)
    uint32_t base_left = 0, trial = 0, done_frames = 0, trials = 0, since_control = 0, controls = 0, controls_differ = 0;
    bool control = false, reported_idle = false;
    std::vector<uint32_t> group;
    std::vector<bool> spoiled;
    std::vector<learn::Sample> got;
    uint64_t last_expect = 0, settle_until = 0, spoils = 0, spoil_skips = 0, heals = 0, heal_images = 0, heal_bytes = 0, heal_skips = 0;
    uint64_t last_frame = 0;
    std::string path;
    std::string stop_why;
    // Ruling 64: images judged uncertain by a trial of their own, tried again (a control trial then a spoiled trial of retry_frames,
    // `repeats` times); ctrl: the last retry control's frames; reps: each image's retry verdicts. Ruling 65: needed images learned
    // level by level (lv: the one in progress, a halving search over its levels, then its layers).
    enum class Kind : uint8_t { Search, Control, RetryControl, RetrySpoil, Level } kind = Kind::Search;
    uint32_t cur_frames = 0;  // compared frames of the trial in progress
    std::deque<uint32_t> unsettled;
    bool retry_spoil = false;
    std::vector<learn::Sample> ctrl;
    std::vector<std::vector<learn::Verdict>> reps;  // by table index
    uint64_t retries = 0, retry_controls = 0;
    struct Levels {
        uint32_t img = 0;
        bool layers = false;  // false: the mip levels; true: the array layers
        uint32_t n = 0;
        learn::Search s;
        std::vector<uint32_t> cur;  // the levels (or layers) spoiled by the trial in progress
        Levels() : s(1) {}
    };
    std::deque<uint32_t> lvq;  // needed images waiting for their levels to be learned
    std::optional<Levels> lv;
    uint64_t level_trials = 0;
    // Ruling 64 (b): the repair reaches every image the selection could copy (not only the candidates); logged once.
    bool repair_logged = false;
    uint64_t repair_extra = 0, repair_no_channel = 0;
    // Test only (a WARN when set): WDB_TEST_LEARN_NOISE=<per mille>:<texels>: that share of compared frames that were equal are
    // counted as differing in 1..<texels> texels by 1 (a noisy pair of devices on lavapipe, whose frames are exact).
    uint32_t noise_pm = 0, noise_px = 0;
    // Measurement D (WDB_AFR_LEARN_TILES, default 1): for each needed image, A's copy read back on pairs of consecutive frames, the
    // share of 64x64 tiles of its base level that changed (tiles_changed_pct). No tiled copy exists; this only measures.
    struct Tiles {
        std::vector<uint8_t> prev;
        uint32_t prev_writ = 0;
        bool have = false;
        std::vector<double> pct;
    };
    std::unordered_map<uint32_t, Tiles> tiles;
    bool tiles_on = true, tile_pair = false;
    uint64_t tile_next = 64, tile_samples = 0;
    explicit Learn(const learn::Knobs& kn) : k(kn), search(kn.group) {}
};

bool learning(const MDev& md) {
    const Dev* d = md.afr ? md.afr->dsync : nullptr;
    return d && d->learn && d->lrn;
}

void learn_sample(MDev& md, uint64_t frame, bool exact, bool measured, uint64_t px, uint64_t diff_px, uint32_t max_delta) {
    Dev* d = md.afr ? md.afr->dsync : nullptr;
    if (!d || !d->lrn) return;
    learn::Sample s;
    s.frame = frame;
    s.exact = exact;
    s.measured = measured;
    s.px = px;
    s.diff_px = diff_px;
    s.max_delta = max_delta;
    if (d->lrn->noise_pm && exact) {  // test only: deterministic per frame
        uint64_t x = frame * 0x9E3779B97F4A7C15ull + 0x632BE59BD9B4E019ull;
        x ^= x >> 29;
        x *= 0xBF58476D1CE4E5B9ull;
        x ^= x >> 32;
        if (x % 1000 < d->lrn->noise_pm) s.exact = false, s.diff_px = 1 + (x >> 20) % d->lrn->noise_px, s.max_delta = 1;
    }
    std::lock_guard<std::mutex> lk(d->lrn->smu);
    if (d->lrn->inbox.size() < 4096) d->lrn->inbox.push_back(s);
}

void audit_differs(MDev& md, const void* w, uint64_t frame, const char* cls) {
    Dev* d = dev_of(md);
    if (!d || !w) return;
    std::shared_lock<std::shared_mutex> lk(g_mu);
    auto it = g_img.find(w);
    if (it == g_img.end()) return;
    Img* im = it->second;
    if (!im->left || im->prof_promoted) return;
    im->audit_cls = cls;  // read under pool_mu after the flag (release / acquire)
    im->audit_hit.store(true, std::memory_order_release);
    WDB_LOG_DEBUG("AFR_DEP_PROFILE_AUDIT dev=D%u image=0x%llx frame=%llu class=%s", dev_no(md), u(reinterpret_cast<uintptr_t>(w)), u(frame), cls);
}

namespace {

std::string learn_default_path() {
    const Config& cfg = Config::from_process();
    std::string dir = cfg.get_string("WDB_LOG_DIR");
    if (dir.empty()) dir = ".";
    return dir + "/wdb-learned-" + std::to_string(static_cast<long long>(::getpid())) + ".profile";
}

void learn_init(MDev& md, Dev& d) {
    const AfrDev& a = *md.afr;
    d.learn = true;
    d.mode = Mode::Auto;  // the selection names the candidates (WDB_AFR_DEPSYNC does not matter here)
    d.measure = false;    // the candidates get the transport's usage and layout notes (spoil, repair)
    d.pattern = a.opt.learn_pattern;
    d.lrn = new Learn(a.opt.learn);
    d.lrn->path = a.opt.learn.out.empty() ? learn_default_path() : a.opt.learn.out;
    d.lrn->tiles_on = a.opt.learn.tiles;
    {
        const std::string nz = Config::from_process().get_string("WDB_TEST_LEARN_NOISE");
        unsigned pm = 0, px = 0;
        if (!nz.empty() && std::sscanf(nz.c_str(), "%u:%u", &pm, &px) == 2 && pm <= 1000 && px >= 1) {
            d.lrn->noise_pm = pm, d.lrn->noise_px = px;
            WDB_LOG_WARN("afr: WDB_TEST_LEARN_NOISE=%u:%u: equal compared frames are counted as differing on purpose (test only)", pm, px);
        } else if (!nz.empty()) {
            WDB_LOG_WARN("afr: WDB_TEST_LEARN_NOISE='%s' is not <per mille 0-1000>:<texels 1->; ignored", nz.c_str());
        }
    }
    WDB_LOG_INFO("AFR_LEARN state=start dev=D%u profile=%s owner_pattern=%s", dev_no(md), d.lrn->path.c_str(), to_string(d.pattern).c_str());
}

void learn_free(Dev& d) {
    delete d.lrn;
    d.lrn = nullptr;
}

// The table's row i, its state from the search.
learn::Learned row(const Learn& L, uint32_t i) {
    learn::Learned l = L.tab[i];
    l.seen = L.seen[i], l.written = L.writ[i];
    if (auto it = L.tiles.find(i); it != L.tiles.end()) l.tiles = learn::pct_summary(it->second.pct);
    const learn::State st = L.search.state(i);
    if (l.st != learn::State::NotLearnable) l.st = st == learn::State::Testing ? learn::State::Pending : st;
    return l;
}

void learn_write(MDev& md, Learn& L, const char* why) {
    if (L.tab.empty()) return;  // no candidate (a device without frames, e.g. a diagnostics child): never overwrite a profile with nothing
    std::vector<learn::Learned> v;
    v.reserve(L.tab.size());
    uint32_t n[6] = {};
    for (uint32_t i = 0; i < L.tab.size(); ++i) {
        v.push_back(row(L, i));
        ++n[static_cast<int>(v.back().st)];
    }
    char h[3][256];
    std::snprintf(h[0], sizeof h[0], "learned by WDB_AFR_LEARN=1 (docs/AFR.md 17.14) at frame %llu (%s); a profile is evidence about the scenes played, not a proof:",
                  u(L.last_frame), why);
    std::snprintf(h[1], sizeof h[1], "run owner mode with WDB_AFR_AUDIT on; an image this file leaves out that the audit finds different is synchronised from then on");
    std::snprintf(h[2], sizeof h[2], "baseline frames=%u exact=%d diff_px=%llu max_delta=%u; candidates=%zu needed=%u uncertain=%u not_needed=%u not_learnable=%u untested=%u",
                  L.floor.n, L.floor.exact ? 1 : 0, u(L.floor.diff_px), L.floor.max_delta, L.tab.size(), n[static_cast<int>(learn::State::Needed)],
                  n[static_cast<int>(learn::State::Uncertain)], n[static_cast<int>(learn::State::NotNeeded)], n[static_cast<int>(learn::State::NotLearnable)],
                  n[static_cast<int>(learn::State::Pending)]);
    const std::string text = learn::profile_text(v, {h[0], h[1], h[2]});
    const std::string tmp = L.path + ".tmp";
    bool ok = false;
    if (FILE* f = std::fopen(tmp.c_str(), "wb")) {
        ok = std::fwrite(text.data(), 1, text.size(), f) == text.size();
        ok = std::fclose(f) == 0 && ok;
        ok = ok && std::rename(tmp.c_str(), L.path.c_str()) == 0;
    }
    if (ok) WDB_LOG_INFO("AFR_LEARN_PROFILE dev=D%u state=written path=%s images=%zu why=%s", dev_no(md), L.path.c_str(), v.size(), why);
    else WDB_LOG_WARN("AFR_LEARN_PROFILE dev=D%u state=error path=%s errno=%d why=%s", dev_no(md), L.path.c_str(), errno, why);
}

// The final table (AFR_LEARN_TABLE per candidate), the summary and the profile.
void learn_finish(MDev& md, Dev& d, const char* why) {
    if (!d.lrn) return;
    Learn& L = *d.lrn;
    uint64_t b_need = 0, b_not = 0;
    uint32_t n[6] = {};
    for (uint32_t i = 0; i < L.tab.size(); ++i) {
        const learn::Learned l = row(L, i);
        ++n[static_cast<int>(l.st)];
        // W12-F4: a needed image learned level by level counts what owner mode copies of it (bytes_copied=), the rest not needed
        const uint64_t copied = l.st == learn::State::Needed && l.sub_bytes && l.sub_bytes < l.bytes ? l.sub_bytes : l.bytes;
        if (learn::synchronise(l.st)) b_need += copied, b_not += l.bytes - copied;
        else if (l.st == learn::State::NotNeeded) b_not += l.bytes;
        WDB_LOG_INFO("AFR_LEARN_TABLE dev=D%u n=%u sig=%s ord=%u result=%s bytes=%llu frames=%u differ=%u max_diff_px=%llu max_delta=%u why=%s retries=%u/%u/%u "
                     "need_mips=%s need_layers=%s tiles_changed_pct=%s bytes_copied=%llu",
                     dev_no(md), i, l.sig.c_str(), l.ord, learn::to_string(l.st), u(l.bytes), l.frames, l.differ, u(l.max_diff_px), l.max_delta, *l.why ? l.why : "-",
                     l.rep_needed, l.rep_not, l.rep_uncertain, learn::subset(l.need_mips) ? l.need_mips.c_str() : "*",
                     learn::subset(l.need_layers) ? l.need_layers.c_str() : "*", l.tiles.empty() ? "-" : l.tiles.c_str(),
                     u(learn::synchronise(l.st) ? copied : 0));
    }
    WDB_LOG_INFO("AFR_LEARN_SUMMARY dev=D%u why=%s frame=%llu candidates=%zu needed=%u uncertain=%u not_needed=%u not_learnable=%u untested=%u bytes_needed=%llu "
                 "bytes_not_needed=%llu trials=%u controls=%u controls_differ=%u spoils=%llu spoil_skips=%llu heals=%llu heal_images=%llu heal_skips=%llu "
                 "floor_frames=%u floor_exact=%d floor_diff_px=%llu floor_max_delta=%u profile=%s retries=%llu retry_controls=%llu level_trials=%llu repair_extra=%llu "
                 "repair_no_channel=%llu tile_samples=%llu",
                 dev_no(md), why, u(L.last_frame), L.tab.size(), n[static_cast<int>(learn::State::Needed)], n[static_cast<int>(learn::State::Uncertain)],
                 n[static_cast<int>(learn::State::NotNeeded)], n[static_cast<int>(learn::State::NotLearnable)], n[static_cast<int>(learn::State::Pending)] + n[static_cast<int>(learn::State::Testing)],
                 u(b_need), u(b_not), L.trials, L.controls, L.controls_differ, u(L.spoils), u(L.spoil_skips), u(L.heals), u(L.heal_images), u(L.heal_skips), L.floor.n,
                 L.floor.exact ? 1 : 0, u(L.floor.diff_px), L.floor.max_delta, L.path.c_str(), u(L.retries), u(L.retry_controls), u(L.level_trials), u(L.repair_extra),
                 u(L.repair_no_channel), u(L.tile_samples));
    learn_write(md, L, why);
}

VkImageAspectFlags spoil_aspects(learn::Spoil k) {
    switch (k) {
        case learn::Spoil::Depth: return VK_IMAGE_ASPECT_DEPTH_BIT;
        case learn::Spoil::Stencil: return VK_IMAGE_ASPECT_STENCIL_BIT;
        case learn::Spoil::DepthStencil: return VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
        default: return VK_IMAGE_ASPECT_COLOR_BIT;
    }
}
bool spoilable_layout(uint32_t l) { return copyable_layout(l) && l != VK_IMAGE_LAYOUT_UNDEFINED; }

// Fills each image's device-B copy with the spoil value: UNDEFINED -> TRANSFER_DST, clear every mip, layer and aspect, -> the
// layout B's copy rests in. On B's half of the present queue (after B's frame, before its next one), waited for on the CPU.
// Ruling 65: sub (with one image) spoils only those mip levels (layers=false) or array layers (layers=true), one range each.
VkResult spoil_b(MDev& md, Dev::Pool& p, const QueueEntry& qe, Img* const* imgs, const uint32_t* layouts, uint32_t n, const char** step,
                 const std::vector<uint32_t>* sub = nullptr, bool sub_layers = false) {
    if (!md.b_usable()) {
        *step = "b_out_of_use";
        return VK_ERROR_DEVICE_LOST;
    }
    const VkuDeviceDispatchTable& t = *dtab(&md, 1);
    VkResult r;
    {
        const BSanctioned bs;
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
        VkCommandBuffer cb = p.cb[1];
        r = t.BeginCommandBuffer(cb, &bi);
        for (uint32_t i = 0; r == VK_SUCCESS && i < n; ++i) {
            const Img* im = imgs[i];
            const char* fn = fmt_name(im->shape.format);
            const learn::SpoilKind sk = learn::spoil_kind(fn ? fn : "", 0, static_cast<uint32_t>(im->shape.samples));
            const VkImage img = handle_from<VkImage>(im->w->real[1]);
            std::vector<VkImageSubresourceRange> rgs;
            if (sub && i == 0) {
                for (uint32_t x : *sub)
                    rgs.push_back(sub_layers ? VkImageSubresourceRange{spoil_aspects(sk.k), 0, VK_REMAINING_MIP_LEVELS, x, 1}
                                             : VkImageSubresourceRange{spoil_aspects(sk.k), x, 1, 0, VK_REMAINING_ARRAY_LAYERS});
            } else {
                rgs.push_back(VkImageSubresourceRange{spoil_aspects(sk.k), 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS});
            }
            for (const VkImageSubresourceRange& rg : rgs) {
                VkImageMemoryBarrier b0{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                                        VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, img, rg};
                t.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b0);
                if (sk.k == learn::Spoil::Depth || sk.k == learn::Spoil::Stencil || sk.k == learn::Spoil::DepthStencil) {
                    const VkClearDepthStencilValue v{learn::kSpoilDepth, learn::kSpoilStencil};
                    t.CmdClearDepthStencilImage(cb, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &v, 1, &rg);
                } else {
                    VkClearColorValue v{};
                    if (sk.k == learn::Spoil::Float) std::memcpy(v.float32, learn::kSpoilFloat, sizeof v.float32);
                    else std::memcpy(v.uint32, learn::kSpoilUint, sizeof v.uint32);  // SINT: the same bits
                    t.CmdClearColorImage(cb, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &v, 1, &rg);
                }
                VkImageMemoryBarrier b1{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, VK_ACCESS_TRANSFER_WRITE_BIT, kAnyAccess, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                        static_cast<VkImageLayout>(layouts[i]), VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, img, rg};
                t.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b1);
            }
        }
        if (r == VK_SUCCESS) r = t.EndCommandBuffer(cb);
        else (void)t.EndCommandBuffer(cb);
        if (r == VK_SUCCESS) r = t.ResetFences(md.dev[1], 1, &p.fence[1]);
        if (r != VK_SUCCESS) {
            *step = "record";
            return r;
        }
    }
    {
        std::unique_lock<wdb::UTimedMutex> qlk;
        if (!b_queue_lock(md, qe.b, &qlk) || !md.b_usable()) {
            *step = "b_queue_lock";
            return VK_ERROR_DEVICE_LOST;
        }
        const BSanctioned bs;
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &p.cb[1], 0, nullptr};
        r = t.QueueSubmit(qe.b, 1, &si, p.fence[1]);
        if (btrace::on()) btrace::layer_submit(md, 1, qe.b, "dsync_pair", 1, &si, r);
    }
    if (r != VK_SUCCESS) {
        *step = "submit";
        return r;
    }
    r = wait_fence(md, 1, p.fence[1], true);
    if (r != VK_SUCCESS) {
        p.lost[1] = true;
        *step = "wait";
    }
    return r;
}

// Every admitted candidate whose layout is known: A's copy to B (the transfer's own path, A -> B). B's copies are A's again.
const char* learn_heal(MDev& md, Dev& d, Dev::Pool& p, const QueueEntry& qe, VkResult* r) {
    Learn& L = *d.lrn;
    std::vector<Item> all;
    // Ruling 64 (b): every image the selection could copy (it has the transport's usage: an automatic candidate, a profile's
    // image), not only the candidates admitted: a spoiled image's traces in other images must not stay on B. An image without a
    // channel gets an A -> B channel for the repair only.
    std::vector<Img*> want;
    {
        std::shared_lock<std::shared_mutex> lk(g_mu);
        for (Img* im : d.imgs)
            if (im->lidx >= 0 || im->candidate || im->why || im->ch[0]) want.push_back(im);
    }
    uint32_t made = 0, refused = 0;
    for (Img* im : want) {
        if (im->ch[0] || im->heal_refused) continue;
        const char* cstep = nullptr;
        VkResult cr = VK_SUCCESS;
        if (make_channels(md, im, &cstep, &cr, true)) {
            ++made;
            ++L.repair_extra;
        } else {
            im->heal_refused = true;
            ++refused;
            ++L.repair_no_channel;
        }
    }
    uint32_t unknown = 0;
    {
        std::shared_lock<std::shared_mutex> lk(g_mu);
        for (Img* im : want) {
            if (!im->ch[0]) continue;
            if (!copyable_layout(im->layout)) {
                ++L.heal_skips;
                ++unknown;
                continue;
            }
            all.push_back(Item{im, {handle_from<VkImage>(im->w->real[0]), handle_from<VkImage>(im->w->real[1])}, static_cast<VkImageLayout>(im->layout)});
        }
    }
    if (!L.repair_logged || made || refused) {
        L.repair_logged = true;
        WDB_LOG_INFO("AFR_LEARN state=repair dev=D%u frame=%llu images=%zu new_channels=%u no_channel=%u layout_unknown=%u (not repaired: buffers, images without the "
                     "transport's usage, images whose layout is unknown)",
                     dev_no(md), u(L.last_frame), all.size(), made, refused, unknown);
    }
    for (size_t off = 0; off < all.size(); off += kMaxItems) {
        const uint32_t n = static_cast<uint32_t>(std::min<size_t>(kMaxItems, all.size() - off));
        Item* it = all.data() + off;
        const char* step = nullptr;
        *r = run_side(md, p, qe, 0, 0, it, n, &step);
        for (uint32_t i = 0; !step && i < n; ++i) {
            uint64_t ns = 0;
            if ((*r = xfer::host_step(*it[i].im->ch[0], 0, nullptr, &ns)) != VK_SUCCESS) step = "host_step";
            else L.heal_bytes += it[i].im->bytes;
        }
        if (!step) *r = run_side(md, p, qe, 1, 0, it, n, &step);
        for (uint32_t i = 0; i < n; ++i) {
            xfer::Channel& ch = *it[i].im->ch[0];
            if (!step) (void)xfer::release_slot(ch, 0);
            else xfer::abort_slot(ch, 0, (p.lost[0] ? xfer::kBusyA : 0) | (p.lost[1] ? xfer::kBusyB : 0));
        }
        if (step) return step;
        L.heal_images += n;
        std::shared_lock<std::shared_mutex> lk(g_mu);
        for (uint32_t i = 0; i < n; ++i) it[i].im->dev_layout[1] = it[i].layout;
    }
    ++L.heals;
    return nullptr;
}

void learn_stop(MDev& md, Dev& d, const char* why) {
    Learn& L = *d.lrn;
    if (L.ph == Learn::Ph::Stopped) return;
    if (L.ph == Learn::Ph::Trial || L.ph == Learn::Ph::Heal || L.ph == Learn::Ph::Settle)
        if (!L.control && !L.group.empty()) L.search.result(L.group, L.spoiled, learn::Verdict::Needed, true);  // B failed during the trial
    L.ph = Learn::Ph::Stopped;
    L.stop_why = why;
    WDB_LOG_WARN("AFR_LEARN state=stopped dev=D%u frame=%llu why=%s (the images of the trial in progress count as needed; untested ones are left to the cautious rule)",
                 dev_no(md), u(L.last_frame), why);
    learn_finish(md, d, "stopped");
}

// Ruling 64 / 65: after a decision, an image is queued for its retries (decided uncertain alone, once) or its levels (needed).
void learn_follow(Learn& L, uint32_t i) {
    const learn::State st = L.search.state(i);
    if (st == learn::State::Uncertain && L.k.repeats && !L.tab[i].retried &&
        std::find(L.unsettled.begin(), L.unsettled.end(), i) == L.unsettled.end()) {
        L.unsettled.push_back(i);
        L.reps[i].clear();
    }
    if (st == learn::State::Needed && L.k.levels && std::find(L.lvq.begin(), L.lvq.end(), i) == L.lvq.end()) L.lvq.push_back(i);
}

void learn_judge(MDev& md, Dev& d) {
    Learn& L = *d.lrn;
    if (L.kind == Learn::Kind::RetryControl) {  // ruling 64: the control half of a retry
        L.ctrl = L.got;
        L.retry_spoil = true;
        uint32_t differ = 0;
        for (const learn::Sample& x : L.got) differ += x.exact ? 0 : 1;
        WDB_LOG_INFO("AFR_LEARN_RETRY dev=D%u trial=%u n=%u control=1 frames=%zu differ=%u", dev_no(md), L.trial, L.unsettled.empty() ? 0u : L.unsettled.front(),
                     L.got.size(), differ);
        return;
    }
    if (L.kind == Learn::Kind::RetrySpoil) {  // ruling 64: the image spoiled alone, against the control just before
        L.retry_spoil = false;
        if (L.unsettled.empty()) return;
        const uint32_t i = L.unsettled.front();
        const learn::SetJudgement sj = learn::judge_sets(L.floor, L.got, L.ctrl, std::max(4u, L.k.retry_frames / 2));
        L.reps[i].push_back(L.spoiled.empty() || !L.spoiled[0] ? learn::Verdict::Uncertain : sj.v);
        learn::Learned& l = L.tab[i];
        WDB_LOG_INFO("AFR_LEARN_RETRY dev=D%u trial=%u n=%u control=0 sig=%s ord=%u rep=%zu/%u spoiled=%d verdict=%s why=%s z=%.2f differ=%u/%u control_differ=%u/%u "
                     "max_diff_px=%llu/%llu max_delta=%u/%u",
                     dev_no(md), L.trial, i, l.sig.c_str(), l.ord, L.reps[i].size(), L.k.repeats, L.spoiled.empty() || !L.spoiled[0] ? 0 : 1,
                     learn::to_string(L.reps[i].back()), sj.why, sj.z, sj.differ_spoiled, sj.n_spoiled, sj.differ_control, sj.n_control, u(sj.max_px_spoiled),
                     u(sj.max_px_control), sj.max_delta_spoiled, sj.max_delta_control);
        if (L.reps[i].size() < L.k.repeats) return;
        const learn::Verdict fin = learn::settle(L.reps[i]);
        l.retried = true;
        l.rep_needed = l.rep_not = l.rep_uncertain = 0;
        for (learn::Verdict v : L.reps[i]) (v == learn::Verdict::Needed ? l.rep_needed : v == learn::Verdict::NotNeeded ? l.rep_not : l.rep_uncertain)++;
        const learn::State st = fin == learn::Verdict::Needed ? learn::State::Needed : fin == learn::Verdict::NotNeeded ? learn::State::NotNeeded : learn::State::Uncertain;
        L.search.decide(i, st);
        l.why = fin == learn::Verdict::Uncertain ? "retries_disagree" : "retries_agree";
        L.unsettled.pop_front();
        WDB_LOG_INFO("AFR_LEARN_RESULT dev=D%u n=%u sig=%s ord=%u result=%s bytes=%llu frames=%u differ=%u max_diff_px=%llu max_delta=%u trial=%u group=1 retries=%u/%u/%u",
                     dev_no(md), i, l.sig.c_str(), l.ord, learn::to_string(st), u(l.bytes), l.frames, l.differ, u(l.max_diff_px), l.max_delta, L.trial, l.rep_needed,
                     l.rep_not, l.rep_uncertain);
        learn_follow(L, i);
        learn_write(md, L, "progress");
        return;
    }
    if (L.kind == Learn::Kind::Level) {  // ruling 65: a subset of one needed image's levels (or layers)
        if (!L.lv) return;
        const learn::Judgement j = learn::judge_trial(L.base, L.floor, L.got, std::max(4u, L.k.frames / 2));
        const bool sp = !L.spoiled.empty() && L.spoiled[0];
        L.lv->s.result(L.lv->cur, std::vector<bool>(L.lv->cur.size(), sp), j.v);
        WDB_LOG_INFO("AFR_LEARN_TRIAL dev=D%u trial=%u control=0 kind=level n=%u dim=%s subset=%s spoiled=%d frames=%u differ=%u max_diff_px=%llu max_delta=%u verdict=%s "
                     "why=%s",
                     dev_no(md), L.trial, L.lv->img, L.lv->layers ? "layers" : "mips", learn::ranges_text(L.lv->cur).c_str(), sp ? 1 : 0, j.frames, j.differ,
                     u(j.max_diff_px), j.max_delta, learn::to_string(j.v), j.why);
        return;
    }
    const learn::Judgement j = L.control ? learn::judge(L.floor, L.got, std::max(4u, L.k.frames / 2))
                                         : learn::judge_trial(L.base, L.floor, L.got, std::max(4u, L.k.frames / 2));
    if (L.control) {
        ++L.controls;
        L.since_control = 0;
        if (j.v != learn::Verdict::NotNeeded) {
            ++L.controls_differ;
            for (const learn::Sample& s : L.got) learn::add_floor(L.floor, s);
            WDB_LOG_WARN("AFR_LEARN state=control_differs dev=D%u trial=%u frames=%u differ=%u max_diff_px=%llu max_delta=%u: with nothing spoiled B's frames differ "
                         "beyond the floor; the floor is raised to them, and a later trial within only the raised floor is uncertain (floor_exact=%d "
                         "diff_px=%llu max_delta=%u)",
                         dev_no(md), L.trial, j.frames, j.differ, u(j.max_diff_px), j.max_delta, L.floor.exact ? 1 : 0, u(L.floor.diff_px), L.floor.max_delta);
        } else {
            WDB_LOG_INFO("AFR_LEARN_TRIAL dev=D%u trial=%u control=1 frames=%u differ=%u verdict=%s", dev_no(md), L.trial, j.frames, j.differ, learn::to_string(j.v));
        }
        return;
    }
    uint32_t nsp = 0;
    std::string names;
    for (size_t k = 0; k < L.group.size(); ++k) {
        if (L.spoiled[k]) ++nsp;
        if (names.size() < 600) {
            const learn::Learned& l = L.tab[L.group[k]];
            names += (names.empty() ? "" : ",") + std::to_string(L.group[k]) + ":" + l.sig + "/" + std::to_string(l.ord);
        }
    }
    L.search.result(L.group, L.spoiled, j.v);
    WDB_LOG_INFO("AFR_LEARN_TRIAL dev=D%u trial=%u control=0 images=%zu spoiled=%u frames=%u differ=%u above=%u uncertain=%u max_diff_px=%llu max_delta=%u verdict=%s why=%s "
                 "members=%s",
                 dev_no(md), L.trial, L.group.size(), nsp, j.frames, j.differ, j.above, j.uncertain, u(j.max_diff_px), j.max_delta, learn::to_string(j.v), j.why,
                 names.c_str());
    bool any = false;
    for (size_t k = 0; k < L.group.size(); ++k) {
        const uint32_t i = L.group[k];
        const learn::State st = L.search.state(i);
        if (!learn::decided(st)) continue;
        learn::Learned& l = L.tab[i];
        if (l.st == learn::State::NotLearnable) continue;
        l.frames = j.frames, l.differ = j.differ, l.max_diff_px = j.max_diff_px, l.max_delta = j.max_delta;
        l.why = st == learn::State::NotLearnable ? "never_spoiled" : j.why;
        if (st == learn::State::NotLearnable) l.st = st;
        any = true;
        if (L.group.size() == 1) learn_follow(L, i);  // ruling 64: retried only when decided uncertain alone; 65: levels
        WDB_LOG_INFO("AFR_LEARN_RESULT dev=D%u n=%u sig=%s ord=%u result=%s bytes=%llu frames=%u differ=%u max_diff_px=%llu max_delta=%u trial=%u group=%zu", dev_no(md), i,
                     l.sig.c_str(), l.ord, learn::to_string(st), u(l.bytes), j.frames, j.differ, u(j.max_diff_px), j.max_delta, L.trial, L.group.size());
    }
    for (uint32_t i : L.search.take_reopened()) {  // W12-F2: both halves of a group that changed the frame came back not needed
        learn::Learned& l = L.tab[i];
        l.why = "halves_inconsistent";
        any = true;
        WDB_LOG_INFO("AFR_LEARN_RESULT dev=D%u n=%u sig=%s ord=%u result=%s bytes=%llu why=halves_inconsistent trial=%u", dev_no(md), i, l.sig.c_str(), l.ord,
                     learn::to_string(L.search.state(i)), u(l.bytes), L.trial);
    }
    if (any) learn_write(md, L, "progress");
}

// Admits the selection's new choices as candidates (under pool_mu).
void learn_admit(MDev& md, Dev& d) {
    Learn& L = *d.lrn;
    std::vector<Img*> fresh;
    {
        std::shared_lock<std::shared_mutex> lk(g_mu);
        for (Img* im : d.imgs)
            if (im->why && im->lidx < 0) fresh.push_back(im);
    }
    for (Img* im : fresh) {
        const uint32_t i = static_cast<uint32_t>(L.tab.size());
        learn::Learned l;
        l.sig = im->sig;
        l.ord = im->ord;
        l.bytes = im->bytes;
        L.tab.push_back(l);
        L.seen.push_back(0), L.writ.push_back(0);
        L.reps.emplace_back();
        im->lidx = static_cast<int32_t>(i);
        const char* fn = fmt_name(im->shape.format);
        const learn::SpoilKind sk = learn::spoil_kind(fn ? fn : "", 0, static_cast<uint32_t>(im->shape.samples));
        const char* no = sk.k == learn::Spoil::No ? sk.why : nullptr;
        if (!no && !(im->ch[0] && im->ch[1])) {
            const char* step = nullptr;
            VkResult r = VK_SUCCESS;
            if (!make_channels(md, im, &step, &r)) {
                for (xfer::Channel*& ch : im->ch)
                    if (ch) xfer::destroy(md, ch, xfer::kBusyNone, false), ch = nullptr;
                no = "no_channel";
            }
            im->active = false;  // channels for the repair only: never synchronised by the owner-mode path
        }
        if (no) {
            L.search.not_learnable(i);
            L.tab[i].st = learn::State::NotLearnable;
            L.tab[i].why = no;
            WDB_LOG_INFO("AFR_LEARN_CANDIDATE dev=D%u n=%u sig=%s ord=%u bytes=%llu state=not_learnable why=%s", dev_no(md), i, l.sig.c_str(), l.ord, u(l.bytes), no);
            continue;
        }
        L.search.add(i);
        L.reported_idle = false;
        WDB_LOG_INFO("AFR_LEARN_CANDIDATE dev=D%u n=%u sig=%s ord=%u bytes=%llu state=candidate spoil=%s reason=%s first=%s", dev_no(md), i, l.sig.c_str(), l.ord,
                     u(l.bytes), learn::to_string(sk.k), im->why ? im->why : "-", im->first ? im->first : "-");
    }
}

// The spoil before a frame of the trial: every member alive with a known layout on B. False: B failed.
bool learn_spoil(MDev& md, Dev& d, const QueueEntry& qe) {
    Learn& L = *d.lrn;
    if (L.control) return true;
    Img* imgs[kMaxItems];
    uint32_t lay[kMaxItems];
    size_t at[kMaxItems];
    uint32_t n = 0;
    {
        std::shared_lock<std::shared_mutex> lk(g_mu);
        for (Img* im : d.imgs) {
            if (im->lidx < 0 || n == kMaxItems) continue;
            const auto pos = std::find(L.group.begin(), L.group.end(), static_cast<uint32_t>(im->lidx));
            if (pos == L.group.end()) continue;
            const uint32_t l = spoilable_layout(im->dev_layout[1]) ? im->dev_layout[1] : im->layout;
            if (!spoilable_layout(l)) continue;
            imgs[n] = im;
            lay[n] = l;
            at[n++] = static_cast<size_t>(pos - L.group.begin());
        }
    }
    if (!n) {
        ++L.spoil_skips;
        return true;
    }
    const char* step = nullptr;
    VkResult r = VK_SUCCESS;
    Dev::Pool* p = pool_for(md, d, qe.family, &step, &r);
    if (p && (p->lost[0] || p->lost[1])) step = "fence_lost";
    const bool lvl = L.kind == Learn::Kind::Level && L.lv;  // ruling 65: only the levels (or layers) of this trial
    if (!step) r = spoil_b(md, *p, qe, imgs, lay, n, &step, lvl ? &L.lv->cur : nullptr, lvl && L.lv->layers);
    if (step) {
        WDB_LOG_WARN("AFR_LEARN_FAIL dev=D%u frame=%llu step=spoil:%s images=%u vk=%d", dev_no(md), u(L.last_frame), step, n, static_cast<int>(r));
        return false;
    }
    for (uint32_t i = 0; i < n; ++i) L.spoiled[at[i]] = true;
    L.spoils += n;
    return true;
}

// The live image of table row i (null when it was destroyed).
Img* by_lidx(Dev& d, uint32_t i) {
    std::shared_lock<std::shared_mutex> lk(g_mu);
    for (Img* im : d.imgs)
        if (im->lidx == static_cast<int32_t>(i)) return im;
    return nullptr;
}

const char* kind_name(Learn::Kind k) {
    switch (k) {
        case Learn::Kind::Search: return "search";
        case Learn::Kind::Control: return "control";
        case Learn::Kind::RetryControl: return "retry_control";
        case Learn::Kind::RetrySpoil: return "retry";
        case Learn::Kind::Level: return "level";
    }
    return "?";
}

// Ruling 65: the levels (or layers) search of L.lv is over: what is needed goes into the table row.
void levels_done(MDev& md, Dev& d, Learn& L) {
    Learn::Levels& lv = *L.lv;
    std::vector<uint32_t> need;
    for (uint32_t x = 0; x < lv.n; ++x)
        if (lv.s.state(x) != learn::State::NotNeeded) need.push_back(x);  // needed, uncertain, never spoiled: kept
    learn::Learned& l = L.tab[lv.img];
    const char* why = "";
    if (need.empty()) {
        why = "levels_inconsistent";  // the whole image was needed, no part alone: keep it whole
        l.levels_why = why;
    }
    const std::string text = need.empty() || need.size() == lv.n ? std::string() : learn::ranges_text(need);
    (lv.layers ? l.need_layers : l.need_mips) = text;
    // W12-F4: what owner mode will copy of it (the slot of the named levels and layers), for the table and the summary
    l.sub_bytes = 0;
    if (const Img* im = by_lidx(d, lv.img); im && (learn::subset(l.need_mips) || learn::subset(l.need_layers))) {
        dep::Subset sm, sl;
        const bool ok = (!learn::subset(l.need_mips) || !dep::detail::parse_subset(l.need_mips, sm)) && (!learn::subset(l.need_layers) || !dep::detail::parse_subset(l.need_layers, sl));
        const SubsetOut so = ok ? subset_of(sm, sl, im->shape.mips, im->shape.layers) : SubsetOut{0, 0, 0, "bad_subset"};
        xfer::Shape sh = im->shape;
        sh.mip_mask = so.mip_mask, sh.layer_base = so.layer_base, sh.layer_count = so.layer_count;
        xfer::Layout lay;
        if (ok && !*so.why && !xfer::plan_layout(sh, ~VkDeviceSize{0}, &lay)) l.sub_bytes = lay.bytes;
    }
    WDB_LOG_INFO("AFR_LEARN_LEVELS dev=D%u n=%u sig=%s ord=%u dim=%s count=%u needed=%s%s%s", dev_no(md), lv.img, l.sig.c_str(), l.ord, lv.layers ? "layers" : "mips",
                 lv.n, text.empty() ? "*" : text.c_str(), *why ? " why=" : "", why);
}

// Ruling 65: the next level trial (g: the image), starting the next needed image's search when one is over. False: nothing to do.
bool level_next(MDev& md, Dev& d, std::vector<uint32_t>* g) {
    Learn& L = *d.lrn;
    for (int guard = 0; guard < 4096; ++guard) {
        if (!L.lv) {
            if (L.lvq.empty()) return false;
            const uint32_t i = L.lvq.front();
            L.lvq.pop_front();
            const Img* im = by_lidx(d, i);
            if (!im || L.search.state(i) != learn::State::Needed) continue;
            L.lv.emplace();
            L.lv->img = i;
            L.lv->layers = im->shape.mips <= 1;
            L.lv->n = L.lv->layers ? im->shape.layers : im->shape.mips;
        }
        Learn::Levels& lv = *L.lv;
        if (lv.n <= 1) {
            L.lv.reset();
            continue;
        }
        if (lv.s.size() == 0) {  // a new dimension: halves first (the whole is known to be needed)
            lv.s = learn::Search((lv.n + 1) / 2);
            for (uint32_t x = 0; x < lv.n; ++x) lv.s.add(x);
            WDB_LOG_INFO("AFR_LEARN_LEVELS dev=D%u n=%u sig=%s ord=%u dim=%s count=%u state=start", dev_no(md), lv.img, L.tab[lv.img].sig.c_str(), L.tab[lv.img].ord,
                         lv.layers ? "layers" : "mips", lv.n);
        }
        lv.cur = lv.s.next();
        if (!lv.cur.empty()) {
            g->push_back(lv.img);
            return true;
        }
        levels_done(md, d, L);
        const Img* im = by_lidx(d, lv.img);
        if (!lv.layers && im && im->shape.layers > 1) {  // then its layers
            const uint32_t img = lv.img, n = im->shape.layers;
            L.lv.emplace();
            L.lv->img = img;
            L.lv->layers = true;
            L.lv->n = n;
            continue;
        }
        L.lv.reset();
        learn_write(md, L, "progress");
    }
    return false;
}

bool learn_start(MDev& md, Dev& d) {
    Learn& L = *d.lrn;
    std::vector<uint32_t> g;
    Learn::Kind kind = Learn::Kind::Search;
    // Ruling 64: an image judged uncertain is settled first (a control trial, then the image spoiled alone, `repeats` times);
    // ruling 65: then the levels of the needed images; then the search goes on.
    if (!L.unsettled.empty()) {
        kind = L.retry_spoil ? Learn::Kind::RetrySpoil : Learn::Kind::RetryControl;
        if (L.retry_spoil) g.push_back(L.unsettled.front());
    } else if (L.k.levels && level_next(md, d, &g)) {
        kind = Learn::Kind::Level;
    } else if (L.since_control >= 8 && !L.search.idle()) {
        kind = Learn::Kind::Control;
    } else {
        g = L.search.next();
        if (g.empty()) return false;
    }
    ++L.trial;
    L.kind = kind;
    L.control = kind == Learn::Kind::Control || kind == Learn::Kind::RetryControl;
    L.group = std::move(g);
    L.spoiled.assign(L.group.size(), false);
    L.done_frames = 0;
    L.got.clear();
    L.cur_frames = kind == Learn::Kind::RetryControl || kind == Learn::Kind::RetrySpoil ? L.k.retry_frames : L.k.frames;
    if (kind == Learn::Kind::Search) ++L.trials, ++L.since_control;
    if (kind == Learn::Kind::RetryControl) ++L.retry_controls;
    if (kind == Learn::Kind::RetrySpoil) ++L.retries;
    if (kind == Learn::Kind::Level) ++L.level_trials;
    WDB_LOG_DEBUG("AFR_LEARN_TRIAL_START dev=D%u trial=%u control=%d kind=%s images=%zu frames=%u frame=%llu", dev_no(md), L.trial, L.control ? 1 : 0, kind_name(kind),
                  L.group.size(), L.cur_frames, u(L.last_frame));
    return true;
}

// Measurement D: A's copy of each needed image (up to 8) read back through its A -> B channel at the first frame of a pair and at the
// next one; a pair whose image was written between them gives one sample of the share of 64x64 tiles of its base level that changed.
void learn_tiles(MDev& md, Dev& d, const QueueEntry& qe, uint64_t frame) {
    Learn& L = *d.lrn;
    std::vector<Item> it;
    std::vector<uint32_t> idx;
    {
        std::shared_lock<std::shared_mutex> lk(g_mu);
        for (Img* im : d.imgs) {
            if (it.size() == 8) break;
            if (im->lidx < 0 || L.search.state(static_cast<uint32_t>(im->lidx)) != learn::State::Needed || !im->ch[0] || !copyable_layout(im->layout)) continue;
            if (L.tiles[static_cast<uint32_t>(im->lidx)].pct.size() >= 64) continue;
            it.push_back(Item{im, {handle_from<VkImage>(im->w->real[0]), handle_from<VkImage>(im->w->real[1])}, static_cast<VkImageLayout>(im->layout)});
            idx.push_back(static_cast<uint32_t>(im->lidx));
        }
    }
    const bool second = L.tile_pair;
    L.tile_pair = !second && !it.empty();
    L.tile_next = L.tile_pair ? frame + 1 : frame + 32;
    if (it.empty()) return;
    const char* step = nullptr;
    VkResult r = VK_SUCCESS;
    Dev::Pool* p = pool_for(md, d, qe.family, &step, &r);
    if (p && (p->lost[0] || p->lost[1])) step = "fence_lost";
    if (!step) r = run_side(md, *p, qe, 0, 0, it.data(), static_cast<uint32_t>(it.size()), &step);
    struct Cap {
        const uint8_t* bytes = nullptr;
        static void fn(void* c, uint8_t* b, VkDeviceSize) { static_cast<Cap*>(c)->bytes = b; }
    };
    for (size_t k = 0; !step && k < it.size(); ++k) {
        xfer::Channel& ch = *it[k].im->ch[0];
        Cap cap;
        const xfer::HostHook hook{&Cap::fn, &cap};
        uint64_t ns = 0;
        if (xfer::host_step(ch, 0, &hook, &ns) != VK_SUCCESS || !cap.bytes || !ch.layout.nregions) continue;
        const VkBufferImageCopy& r0 = ch.layout.regions[0];
        const uint32_t w = r0.imageExtent.width, h = r0.imageExtent.height, planes = r0.imageExtent.depth * r0.imageSubresource.layerCount;
        const VkDeviceSize end = ch.layout.nregions > 1 ? ch.layout.regions[1].bufferOffset : ch.layout.bytes;
        const uint64_t texels = uint64_t{w} * h * planes;
        const uint32_t bpp = texels ? static_cast<uint32_t>((end - r0.bufferOffset) / texels) : 0;
        if (!bpp) continue;
        const size_t n = static_cast<size_t>(texels * bpp);
        Learn::Tiles& t = L.tiles[idx[k]];
        const uint32_t writ = idx[k] < L.writ.size() ? L.writ[idx[k]] : 0;
        if (second && t.have && writ != t.prev_writ && t.prev.size() == n) {
            t.pct.push_back(learn::tiles_changed_pct(t.prev.data(), cap.bytes + r0.bufferOffset, w, h, planes, bpp));
            ++L.tile_samples;
        }
        t.have = !second;
        if (!second) t.prev.assign(cap.bytes + r0.bufferOffset, cap.bytes + r0.bufferOffset + n), t.prev_writ = writ;
    }
    const uint8_t busy = p && (p->lost[0] || p->lost[1]) ? (p->lost[0] ? xfer::kBusyA : 0) | (p->lost[1] ? xfer::kBusyB : 0) : xfer::kBusyNone;
    for (const Item& x : it) xfer::abort_slot(*x.im->ch[0], 0, busy);
    if (step) {
        L.tiles_on = false;  // a measurement: never worth a failure; off for the rest of the run
        WDB_LOG_WARN("AFR_LEARN_FAIL dev=D%u frame=%llu step=tiles:%s vk=%d (the tile measurement stops; learning goes on)", dev_no(md), u(frame), step, static_cast<int>(r));
    }
}

void learn_present(MDev& md, Dev& d, const QueueEntry& qe, uint64_t frame) {
    Learn& L = *d.lrn;
    L.last_frame = frame;
    measure_present(md, d, frame);  // the selection (state=would_promote): the candidates, and what owner mode would copy
    if (L.ph == Learn::Ph::Stopped) return;
    const AfrDev& a = *md.afr;
    if (!a.on() || !md.b_usable() || !qe.b) return learn_stop(md, d, !qe.b ? "no_b_queue" : "b_out_of_use");
    learn_admit(md, d);
    {
        std::shared_lock<std::shared_mutex> lk(g_mu);
        for (Img* im : d.imgs)
            if (im->lidx >= 0) L.seen[static_cast<size_t>(im->lidx)] = im->lseen, L.writ[static_cast<size_t>(im->lidx)] = im->lwrit;
    }
    {
        std::vector<learn::Sample> in;
        {
            std::lock_guard<std::mutex> lk(L.smu);
            in.swap(L.inbox);
        }
        for (const learn::Sample& s : in) {
            auto it = L.expect.find(s.frame);
            if (it == L.expect.end()) continue;
            const uint32_t id = it->second;
            L.expect.erase(it);
            if (id == 0) learn::add_floor(L.floor, s), learn::add_floor(L.base, s);
            else if (id == L.trial) L.got.push_back(s);
        }
        if (L.expect.size() > 4096) L.expect.clear();  // frames never compared (a handover that failed): forgotten
    }
    if (L.tiles_on && frame >= L.tile_next && L.ph != Learn::Ph::Heal) learn_tiles(md, d, qe, frame);  // measurement D
    switch (L.ph) {
        case Learn::Ph::Warm:
            if (frame < 8) return;
            L.ph = Learn::Ph::Base;
            L.base_left = L.k.baseline;
            [[fallthrough]];
        case Learn::Ph::Base:
            L.expect[frame + 1] = 0;
            L.last_expect = frame + 1;
            if (--L.base_left == 0) L.ph = Learn::Ph::BaseWait;
            return;
        case Learn::Ph::BaseWait:
            if (L.floor.n < L.k.baseline && frame <= L.last_expect + 16) return;
            WDB_LOG_INFO("AFR_LEARN state=baseline dev=D%u frame=%llu frames=%u exact=%d diff_px=%llu max_delta=%u px=%llu yardstick=%s", dev_no(md), u(frame), L.floor.n,
                         L.floor.exact ? 1 : 0, u(L.floor.diff_px), L.floor.max_delta, u(L.floor.px), L.floor.exact ? "exact" : "noise_floor");
            if (!L.floor.exact)
                WDB_LOG_WARN("AFR_LEARN state=noisy dev=D%u: with nothing spoiled B's frames already differ from A's (up to %llu texels, delta %u): an image is called "
                             "needed only when spoiling it raises the difference above that; doubtful ones count as needed",
                             dev_no(md), u(L.floor.diff_px), L.floor.max_delta);
            L.ph = Learn::Ph::Ready;
            [[fallthrough]];
        case Learn::Ph::Ready:
            if (!learn_start(md, d)) {
                if (!L.reported_idle && !L.tab.empty() && L.search.idle()) {
                    L.reported_idle = true;
                    WDB_LOG_INFO("AFR_LEARN state=idle dev=D%u frame=%llu: every candidate so far is decided (new ones are tried as they appear)", dev_no(md), u(frame));
                    learn_finish(md, d, "idle");
                }
                return;
            }
            L.ph = Learn::Ph::Trial;
            [[fallthrough]];
        case Learn::Ph::Trial:
            if (!learn_spoil(md, d, qe)) return learn_stop(md, d, "spoil_failed");
            L.expect[frame + 1] = L.trial;
            L.last_expect = frame + 1;
            if (++L.done_frames >= L.cur_frames) L.ph = Learn::Ph::Heal;
            return;
        case Learn::Ph::Heal: {
            if (frame < L.last_expect) return;  // the trial's last frame has run on B
            if (!L.control) {
                const char* step = nullptr;
                VkResult r = VK_SUCCESS;
                Dev::Pool* p = pool_for(md, d, qe.family, &step, &r);
                if (p && (p->lost[0] || p->lost[1])) step = "fence_lost";
                if (!step) step = learn_heal(md, d, *p, qe, &r);
                if (step) {
                    WDB_LOG_WARN("AFR_LEARN_FAIL dev=D%u frame=%llu step=repair:%s vk=%d", dev_no(md), u(frame), step, static_cast<int>(r));
                    return learn_stop(md, d, "repair_failed");
                }
            }
            L.settle_until = frame + L.k.settle;
            L.ph = Learn::Ph::Settle;
            return;
        }
        case Learn::Ph::Settle:
            if (frame < L.settle_until) return;
            if (L.got.size() < L.cur_frames && frame <= L.last_expect + 16) return;
            learn_judge(md, d);
            L.ph = Learn::Ph::Ready;
            return;
        case Learn::Ph::Stopped: return;
    }
}

// Ruling 66 (pool_mu held): image im is kept own from now on (AFR_DEP_OWN, once per image).
void own_mark(MDev& md, Dev& d, Img* im, uint64_t frame, const char* how) {
    im->ost = own::State::Own;
    ++d.own_images;
    d.own_bytes += im->bytes;
    WDB_LOG_INFO("AFR_DEP_OWN dev=D%u image=0x%llx state=own frame=%llu sig=%s ord=%u bytes=%llu why=%s last=%s written_a=%u/%u written_b=%u/%u", dev_no(md),
                 u(reinterpret_cast<uintptr_t>(im->w)), u(frame), im->sig.c_str(), im->ord, u(im->bytes), im->own_forced ? "profile" : "switch", how,
                 im->ofreq.writ[0], im->ofreq.seen[0], im->ofreq.writ[1], im->ofreq.seen[1]);
}

// ---- ruling 68.10: own history for ping-pong pairs (WDB_AFR_HISTORY=own_pairs; afr_own_history.h pair_decide) --------------
// One pair of this present: x is the half the owner writes, y its partner. copy: x was written in this frame (the same-card copy
// x -> y runs on the owner's card); pending: the pair qualified and its halves become own once their last synchronisation went
// ahead (on_present).
struct PairCopy {
    Img* x;
    Img* y;
    bool copy;
    bool pending;
};

// What the main loop of on_present will compute as `written` (the recon's counters against those of the last present), without
// changing anything. Under g_mu.
bool pair_peek_written(const ::wdb::mirror::dep::Tracker& t, const Img* im) {
    uint64_t w = 0, us = 0, bs = 0;
    if (!t.write_seqs(im->w, &w, &us, &bs)) return true;
    return !im->seen || w != im->seen_w || us != im->seen_u || (im->storage && bs != im->seen_b);
}

void pair_log(MDev& md, const char* state, const Img* a, const Img* b, const char* why, uint64_t frame) {
    WDB_LOG_INFO("AFR_DEP_OWNPAIR dev=D%u state=%s frame=%llu sig=%s ords=%u,%u writ_a=%u/%u,%u/%u writ_b=%u/%u,%u/%u why=%s reads=%s rd_a=%u,%u rd_b=%u,%u", dev_no(md), state,
                 u(frame), a->sig.c_str(), a->ord, b ? b->ord : 0u, a->ofreq.writ[0], a->ofreq.seen[0], b ? b->ofreq.writ[0] : 0u, b ? b->ofreq.seen[0] : 0u,
                 a->ofreq.writ[1], a->ofreq.seen[1], b ? b->ofreq.writ[1] : 0u, b ? b->ofreq.seen[1] : 0u, why,
                 b && own::reads_seen(a->ofreq, b->ofreq) ? "seen" : "blind", a->ofreq.rd[0], b ? b->ofreq.rd[0] : 0u, a->ofreq.rd[1], b ? b->ofreq.rd[1] : 0u);
}

// A pair goes back to synchronisation (the owner wrote the other device's half, a layout the copy cannot use, its partner was
// destroyed). Each half's newest contents are where afr_own_history.h broken_cur says; the main loop of on_present then decides
// as for any synchronised image (its next owner change copies what the reader lacks). Never paired again.
void pair_break(MDev& md, Dev& d, Img* x, Img* y, uint32_t owner, bool xw, bool yw, const char* why, uint64_t frame) {
    for (Img* im : {x, y}) {
        if (!im) continue;
        im->cur = own::broken_cur(im->pwriter, owner, im == x ? xw : yw);
        im->ost = own::State::Sync;
        im->pst = kPairBroken;
        im->partner = nullptr;
    }
    if (y) ++d.pair_broken;
    else ++d.pair_dissolved;
    pair_log(md, y ? "broken" : "dissolved", x, y, why, frame);
}

// Under pool_mu, before the main loop of on_present (exec=owner, an owner change, owner 0 or 1): new pairs are decided, and for
// each pair (pending or kept own) the step of this frame is taken. Returns the pairs of this present in out (at most cap).
uint32_t pairs_present(MDev& md, Dev& d, uint32_t owner, uint64_t frame, PairCopy* out, uint32_t cap) {
    ::wdb::mirror::dep::Tracker* t = md.dep;
    if (!t) return 0;  // without the recon no write is known: nothing pairs
    const bool sw = own::pairs_on(d.hist);
    uint32_t n = 0;
    std::shared_lock<std::shared_mutex> lk(g_mu);
    // 1. New pairs: every synchronised image not yet own, nor paired, broken or refused, grouped by signature.
    bool any_forced = false;
    for (Img* im : d.imgs) any_forced = any_forced || im->pair_forced;
    if (sw || any_forced) {
        std::unordered_map<std::string, std::vector<Img*>> by_sig;
        for (Img* im : d.imgs)
            // An image a profile keeps own in place (policy=own) is a candidate too, so that it refuses the signature (PairWhy::Profile).
            if (im->active && (im->ost == own::State::Sync || im->own_forced) && im->pst == kPairNone && im->ch[0] && im->ch[1]) by_sig[im->sig].push_back(im);
        for (auto& kv : by_sig) {
            std::vector<Img*>& v = kv.second;
            if (v.size() < 2) continue;
            std::vector<own::PairCand> c(v.size());
            for (size_t i = 0; i < v.size(); ++i) {
                c[i].f = v[i]->ofreq;
                c[i].forced = v[i]->pair_forced;
                c[i].bad = static_cast<own::PairWhy>(v[i]->pair_bad);
                ::wdb::mirror::dep::ResCounts rc;
                uint64_t b = 0;
                if (c[i].bad == own::PairWhy::Pair && t->image_counts(v[i]->w, &rc, &b) && (rc.e_rmw || rc.e_uav)) c[i].bad = own::PairWhy::Partial;
                if (c[i].bad == own::PairWhy::Pair && v[i]->always) c[i].bad = own::PairWhy::Profile;
            }
            const own::PairPick p = own::pair_decide(c.data(), static_cast<uint32_t>(c.size()), sw);
            if (frame % 64 == 0 || p.why == own::PairWhy::Pair) {
                std::string w;
                for (const Img* im : v) w += " " + std::to_string(im->ord) + ":" + std::to_string(im->ofreq.writ[0]) + "/" + std::to_string(im->ofreq.seen[0]) + "," +
                                             std::to_string(im->ofreq.writ[1]) + "/" + std::to_string(im->ofreq.seen[1]);
                WDB_LOG_DEBUG("AFR_DEP_OWNPAIR_DECIDE dev=D%u frame=%llu sig=%s images=%zu why=%s ord:writ_a/seen_a,writ_b/seen_b=%s", dev_no(md), u(frame), kv.first.c_str(),
                              v.size(), own::to_string(p.why), w.c_str());
            }
            if (p.why == own::PairWhy::Pair) {
                Img* xa = v[static_cast<size_t>(p.x)];  // written by A
                Img* yb = v[static_cast<size_t>(p.y)];  // written by B
                xa->pst = yb->pst = kPairPending;
                xa->partner = yb->w, yb->partner = xa->w;
                xa->pwriter = 0, yb->pwriter = 1;
                pair_log(md, "pair", xa, yb, xa->pair_forced && yb->pair_forced ? "profile" : "switch", frame);
            } else if (own::final_refusal(p.why)) {
                for (Img* im : v) im->pst = kPairRefused;
                ++d.pair_refused;
                uint64_t& lg = d.pair_logged[static_cast<int>(p.why)];
                if (lg++ < 8) pair_log(md, "refused", v[0], v[1], own::to_string(p.why), frame);
            }
        }
    }
    // 2. The step of this frame for each pair, visited from the half the owner writes.
    for (Img* x : d.imgs) {
        if ((x->pst != kPairPending && x->pst != kPairOwn) || x->pwriter != owner) continue;
        auto it = g_img.find(x->partner);
        Img* y = it == g_img.end() || it->second->dying ? nullptr : it->second;  // review 4 P1: a dying partner is gone
        if (!y || y->partner != x->w || (y->pst != kPairPending && y->pst != kPairOwn)) {
            pair_break(md, d, x, nullptr, owner, true, false, "partner_gone", frame);
            continue;
        }
        const bool xw = pair_peek_written(*t, x), yw = pair_peek_written(*t, y);
        const own::PairStep st = own::pair_step(xw, yw);
        if (st == own::PairStep::Break) {
            pair_break(md, d, x, y, owner, xw, yw, "both_writers", frame);
            continue;
        }
        const bool copy = st == own::PairStep::Copy;
        if (copy && (!copyable_layout(x->layout) || x->layout == VK_IMAGE_LAYOUT_UNDEFINED || !copyable_layout(y->layout) || y->layout == VK_IMAGE_LAYOUT_UNDEFINED)) {
            pair_break(md, d, x, y, owner, xw, yw, "layout", frame);
            continue;
        }
        if (!copy && x->pst == kPairOwn) ++d.pair_idle;
        if (n < cap) out[n++] = PairCopy{x, y, copy, x->pst == kPairPending};
        else pair_break(md, d, x, y, owner, xw, yw, "cap", frame);
    }
    return n;
}

// Under pool_mu: the same-card copy objects of `family` on both devices (made once; a failure is final for the family).
Dev::PairRes* pairs_res(MDev& md, Dev& d, uint32_t family, const char** step, VkResult* r) {
    for (Dev::PairRes& p : d.pres)
        if (p.family == family) return p.made ? &p : (*step = "pair_objects", *r = VK_ERROR_UNKNOWN, nullptr);
    Dev::PairRes& p = d.pres.emplace_back();
    p.family = family;
    const VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, family};
    const VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, 0};
    for (uint32_t dev = 0; dev < 2; ++dev) {
        if (dev == 1 && !md.b_usable()) return *step = "b_out_of_use", *r = VK_ERROR_DEVICE_LOST, nullptr;
        std::optional<BSanctioned> bs;
        if (dev == 1) bs.emplace();  // gated above
        const VkuDeviceDispatchTable& t = dev ? *dtab(&md, 1) : *md.tab[0];
        if ((*r = t.CreateCommandPool(md.dev[dev], &pci, nullptr, &p.pool[dev])) != VK_SUCCESS) return p.pool[dev] = VK_NULL_HANDLE, *step = "pair_command_pool", nullptr;
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, p.pool[dev], VK_COMMAND_BUFFER_LEVEL_PRIMARY, 2};
        if ((*r = t.AllocateCommandBuffers(md.dev[dev], &ai, p.cb[dev])) != VK_SUCCESS) return *step = "pair_command_buffer", nullptr;
        for (uint32_t s = 0; s < 2; ++s) {
            if (dev == 0 && (*r = md.data->set_loader_data(md.dev[0], p.cb[0][s])) != VK_SUCCESS) return *step = "loader_data", nullptr;
            if (dev == 1) prepare_icd_dispatchable(p.cb[1][s]);
            if ((*r = t.CreateFence(md.dev[dev], &fci, nullptr, &p.fence[dev][s])) != VK_SUCCESS) return p.fence[dev][s] = VK_NULL_HANDLE, *step = "pair_fence", nullptr;
        }
    }
    p.made = true;
    return &p;
}

// Under pool_mu: every same-card copy submitted is seen done (bounded; a fence that does not signal is marked lost and never
// reused). The images' destroy (forget) and the device's teardown call it.
void pairs_settle(MDev& md, Dev& d) {
    if (!d.pairs_any) return;
    for (Dev::PairRes& p : d.pres)
        for (uint32_t dev = 0; dev < 2; ++dev)
            for (uint32_t s = 0; s < 2; ++s) {
                if (!p.sub[dev][s] || p.lost[dev][s]) continue;
                if (dev == 1 && !md.b_usable()) continue;  // a B out of use is abandoned with its queue
                if (wait_fence(md, dev, p.fence[dev][s], true) == VK_SUCCESS) p.sub[dev][s] = false;
                else p.lost[dev][s] = true;
            }
    std::lock_guard<std::mutex> lk(d.pair_mu);
    d.ppending[0] = d.ppending[1] = false;
}

// Teardown (after pairs_settle and B's drain): the same-card copy objects (the command buffers go with their pools).
void pairs_free(MDev& md, Dev& d) {
    for (Dev::PairRes& p : d.pres) {
        for (uint32_t s = 0; s < 2; ++s) {
            if (p.fence[0][s]) md.tab[0]->DestroyFence(md.dev[0], p.fence[0][s], nullptr);
            if (p.fence[1][s]) b_rel(md, md.tab[1]->DestroyFence, p.fence[1][s], true);
        }
        if (p.pool[0]) md.tab[0]->DestroyCommandPool(md.dev[0], p.pool[0], nullptr);
        if (p.pool[1]) b_rel(md, md.tab[1]->DestroyCommandPool, p.pool[1], true);
    }
    d.pres.clear();
}

// Under pool_mu, at the present of frame `frame` of device dev (the owner): for each pair, the half the owner just wrote is
// copied into the partner on the same card, in one command buffer on dev's half of the present queue. Queue order puts it after
// every write of the frame there (the frame's submits on that queue precede its present; the copy-out of 17.1 relies on the
// same order) and before the device's next frame on that queue; a submit of that device on another queue waits for it on the
// CPU (pairs_before_submit). Its first barrier orders it after all earlier work (ALL_COMMANDS, MEMORY_WRITE), its last before
// all later work. The partner is overwritten from UNDEFINED and left in the layout the application last left it in; the half
// read keeps its layout. Not waited for here: the command buffer of a slot is reused two copies later, after its fence. False:
// it failed (logged; AFR goes off, as for any failed copy).
bool pairs_copy(MDev& md, Dev& d, const QueueEntry& qe, uint64_t frame, uint32_t dev, const PairCopy* pc, uint32_t n) {
    uint32_t nc = 0;
    for (uint32_t i = 0; i < n; ++i) nc += pc[i].copy ? 1u : 0u;
    if (d.test_pair_fault == 1) nc = 0;  // WDB_TEST_OWN_PAIR_FAULT=skip
    if (!nc) return true;
    const char* step = nullptr;
    VkResult r = VK_SUCCESS;
    Dev::PairRes* p = pairs_res(md, d, qe.family, &step, &r);
    uint32_t s = 0;
    if (p) {
        s = p->next[dev];
        if (p->lost[dev][s]) s ^= 1u;
        if (p->lost[dev][s]) step = "pair_fence_lost", r = VK_ERROR_UNKNOWN;
    }
    if (!step && dev == 1 && !md.b_usable()) step = "b_out_of_use", r = VK_ERROR_DEVICE_LOST;
    if (!step && p->sub[dev][s]) {  // two copies ago on this device: long done in practice (its frame and the next are past)
        d.pair_reuse_waits.fetch_add(1, std::memory_order_relaxed);
        if ((r = wait_fence(md, dev, p->fence[dev][s], false)) != VK_SUCCESS) p->lost[dev][s] = true, step = "pair_wait";
        else p->sub[dev][s] = false;
    }
    uint64_t bytes = 0;
    if (!step) {
        const VkuDeviceDispatchTable& t = dev ? *dtab(&md, 1) : *md.tab[0];
        VkCommandBuffer cb = p->cb[dev][s];
        {
            std::optional<BSanctioned> bs;
            if (dev == 1) bs.emplace();  // gated above
            const VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
            r = t.BeginCommandBuffer(cb, &bi);
            std::vector<VkImageMemoryBarrier> pre, post;
            std::vector<VkImageCopy> rg;
            for (uint32_t i = 0; r == VK_SUCCESS && i < n; ++i) {
                if (!pc[i].copy) continue;
                const Img* x = pc[i].x;
                const Img* y = pc[i].y;
                const VkImageAspectFlags asp = x->shape.aspects ? x->shape.aspects : dep::format_aspects(x->shape.format);
                const VkImageSubresourceRange all{asp, 0, x->shape.mips, 0, x->shape.layers};
                const auto lx = static_cast<VkImageLayout>(x->layout), ly = static_cast<VkImageLayout>(y->layout);
                const VkImageLayout sl = lx == VK_IMAGE_LAYOUT_GENERAL ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
                const VkImageLayout dl = ly == VK_IMAGE_LAYOUT_GENERAL ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                const VkImage xi = handle_from<VkImage>(x->w->real[dev]), yi = handle_from<VkImage>(y->w->real[dev]);
                pre.push_back({VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, lx, sl, VK_QUEUE_FAMILY_IGNORED,
                               VK_QUEUE_FAMILY_IGNORED, xi, all});
                pre.push_back({VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, dl,
                               VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, yi, all});
                post.push_back({VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, 0, kAnyAccess, sl, lx, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, xi, all});
                post.push_back({VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, VK_ACCESS_TRANSFER_WRITE_BIT, kAnyAccess, dl, ly, VK_QUEUE_FAMILY_IGNORED,
                                VK_QUEUE_FAMILY_IGNORED, yi, all});
                bytes += y->bytes;
            }
            if (r == VK_SUCCESS)
                t.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, static_cast<uint32_t>(pre.size()),
                                     pre.data());
            for (uint32_t i = 0, k = 0; r == VK_SUCCESS && i < n; ++i) {
                if (!pc[i].copy) continue;
                const Img* x = pc[i].x;
                const VkImageAspectFlags asp = x->shape.aspects ? x->shape.aspects : dep::format_aspects(x->shape.format);
                rg.clear();
                for (uint32_t m = 0; m < x->shape.mips; ++m) {
                    VkImageCopy c{};
                    c.srcSubresource = {asp, m, 0, x->shape.layers};
                    c.dstSubresource = c.srcSubresource;
                    c.extent = {std::max(1u, x->shape.extent.width >> m), std::max(1u, x->shape.extent.height >> m), std::max(1u, x->shape.extent.depth >> m)};
                    rg.push_back(c);
                }
                t.CmdCopyImage(cb, pre[2 * k].image, pre[2 * k].newLayout, pre[2 * k + 1].image, pre[2 * k + 1].newLayout, static_cast<uint32_t>(rg.size()), rg.data());
                ++k;
            }
            if (r == VK_SUCCESS)
                t.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, static_cast<uint32_t>(post.size()),
                                     post.data());
            if (r == VK_SUCCESS) r = t.EndCommandBuffer(cb);
            else (void)t.EndCommandBuffer(cb);
            if (r != VK_SUCCESS) step = "pair_record";
            else if ((r = t.ResetFences(md.dev[dev], 1, &p->fence[dev][s])) != VK_SUCCESS) step = "pair_fence_reset";
        }
        if (!step) r = submit_recorded(md, qe, dev, cb, p->fence[dev][s], VK_NULL_HANDLE, 0, &step);
        if (!step) {
            p->sub[dev][s] = true;
            p->next[dev] = s ^ 1u;
            std::lock_guard<std::mutex> lk(d.pair_mu);
            d.pq[dev] = dev ? qe.b : qe.a;
            d.pfence[dev] = p->fence[dev][s];
            d.ppending[dev] = true;
            d.pair_live.store(true, std::memory_order_release);
        }
    }
    if (step) {
        ++d.pair_fails;
        d.fails.fetch_add(1, std::memory_order_relaxed);
        WDB_LOG_WARN("AFR_DEP_FAIL dev=D%u frame=%llu step=own_pair_%s on=%c pairs=%u vk=%d", dev_no(md), u(frame), step, dev ? 'b' : 'a', nc, static_cast<int>(r));
        turn_off(md, OffReason::DepTransfer);
        return false;
    }
    d.pair_copies.fetch_add(nc, std::memory_order_relaxed);
    d.pair_bytes += bytes;
    WDB_LOG_DEBUG("AFR_DEP_OWNPAIR_COPY dev=D%u frame=%llu on=%c pairs=%u bytes=%llu", dev_no(md), u(frame), dev ? 'b' : 'a', nc, u(bytes));
    return true;
}

// Under pool_mu, at the present of an audit frame (section 18: Route::Mirror, both devices executed it). For each pair kept own,
// with o the frame's owner by the pattern and h its half: both devices wrote h, each from its own copy of the other half. On o
// that is the frame as usual: h is copied into the partner. The other device o' did one accumulation step more than its own
// history holds: its half (untouched, its own write of the frame before) is copied back over h, so its next frame reads what it
// would have read without the audit. Pending pairs wait (their step is taken at the next owner change). False: a copy failed
// (logged, AFR off).
bool pairs_audit(MDev& md, Dev& d, const QueueEntry& qe, uint64_t frame) {
    const uint32_t o = pattern_owner(md.afr->opt.pattern, frame) & 1u;
    PairCopy po[kMaxItems], pb[kMaxItems];
    uint32_t no = 0, nb = 0;
    {
        std::shared_lock<std::shared_mutex> lk(g_mu);
        for (Img* x : d.imgs) {
            if (x->pst != kPairOwn || x->pwriter != o) continue;
            auto it = g_img.find(x->partner);
            Img* y = it == g_img.end() ? nullptr : it->second;
            if (!y || y->partner != x->w || y->pst != kPairOwn) {
                pair_break(md, d, x, nullptr, o, true, false, "partner_gone", frame);
                continue;
            }
            if (!copyable_layout(x->layout) || x->layout == VK_IMAGE_LAYOUT_UNDEFINED || !copyable_layout(y->layout) || y->layout == VK_IMAGE_LAYOUT_UNDEFINED ||
                no == kMaxItems) {
                pair_break(md, d, x, y, o, true, false, "layout", frame);
                continue;
            }
            po[no++] = PairCopy{x, y, true, false};
            pb[nb++] = PairCopy{y, x, true, false};
        }
    }
    if (!no) return true;
    WDB_LOG_DEBUG("AFR_DEP_OWNPAIR_AUDIT dev=D%u frame=%llu owner=%c pairs=%u", dev_no(md), u(frame), o ? 'b' : 'a', no);
    return pairs_copy(md, d, qe, frame, o, po, no) && pairs_copy(md, d, qe, frame, o ^ 1u, pb, nb);
}

// Device teardown: the pairs' totals (a line of its own beside AFR_DEP_SYNC_TOTAL, which keeps its fields).
void pairs_total(MDev& md, const Dev& d) {
    if (!own::pairs_on(d.hist) && !d.pairs_any && !d.pair_refused) return;
    WDB_LOG_INFO("AFR_DEP_OWNPAIR_TOTAL dev=D%u history=%s own_pairs=%llu own_pair_copies=%llu own_pair_bytes=%llu own_pair_idle=%llu own_pair_refused=%llu "
                 "own_pair_broken=%llu own_pair_dissolved=%llu own_pair_fails=%llu second_queue_waits=%llu second_queue_wait_us=%llu reuse_waits=%llu",
                 dev_no(md), own::to_string(d.hist), u(d.pairs_made), u(ns_of(d.pair_copies)), u(d.pair_bytes), u(d.pair_idle), u(d.pair_refused), u(d.pair_broken),
                 u(d.pair_dissolved), u(d.pair_fails), u(ns_of(d.pair_xq)), u(ns_of(d.pair_xq_ns) / 1000), u(ns_of(d.pair_reuse_waits)));
}

// The periodic line (every 256 presents in owner mode; a program stopped from outside never reaches AFR_DEP_SYNC_TOTAL).
void period_line(MDev& md, Dev& d, uint64_t frame) {
    if (frame < d.period_frame + 256) return;
    d.period_frame = frame;
    const uint64_t n = d.syncs.load();
    WDB_LOG_INFO("AFR_DEP_SYNC_PERIOD dev=D%u frame=%llu syncs=%llu images=%llu bytes=%llu us_avg=%llu promotions=%llu profile_left=%llu profile_left_bytes=%llu "
                 "profile_saved_syncs=%llu profile_saved_bytes=%llu profile_promoted=%llu history=%s own_images=%llu own_bytes=%llu own_saved_syncs=%llu "
                 "own_saved_bytes=%llu syncs_none=%llu own_pairs=%llu own_pair_copies=%llu",
                 dev_no(md), u(frame), u(n), u(d.images.load()), u(d.bytes.load()), u(n ? d.ns.load() / n / 1000 : 0), u(d.promotions.load()),
                 u(d.prof_left.load()), u(d.prof_left_bytes), u(d.prof_saved_n), u(d.prof_saved_bytes), u(d.prof_promoted), own::to_string(d.hist),
                 u(d.own_images), u(d.own_bytes), u(d.own_saved_n), u(d.own_saved_bytes), u(d.syncs_none.load()), u(d.pairs_made), u(ns_of(d.pair_copies)));
}

// Owner mode with a profile under auto (ruling 63): images a policy=discard line left out. The audit found one different: it is
// synchronised from now on. Each one the owner wrote counts, at an owner change, as one transfer not made. Every 256 presents an
// AFR_DEP_SYNC_PERIOD line (a program stopped from outside never reaches AFR_DEP_SYNC_TOTAL).
void profile_present(MDev& md, Dev& d, uint64_t frame) {
    ::wdb::mirror::dep::Tracker* t = md.dep;
    const AfrDev& a = *md.afr;
    const bool owner_change = pattern_owner(a.opt.pattern, frame) != pattern_owner(a.opt.pattern, frame + 1);
    std::vector<Img*> hit;
    {
        std::shared_lock<std::shared_mutex> lk(g_mu);
        for (Img* im : d.imgs) {
            if (!im->left || im->active) continue;
            if (im->audit_hit.load(std::memory_order_acquire) && !im->prof_promoted) {
                hit.push_back(im);
                continue;
            }
            if (!t) continue;
            uint64_t w = 0, us = 0, bs = 0;
            if (!t->write_seqs(im->w, &w, &us, &bs)) continue;
            const bool written = im->pseen && w != im->pseen_w;
            im->pseen = true, im->pseen_w = w;
            ::wdb::mirror::dep::ResCounts c;
            uint64_t b = 0;
            if (!t->image_counts(im->w, &c, &b)) continue;
            if (!im->left_counted) {  // A's memory size, once (im->bytes may already hold the audit channel's slot size)
                im->left_counted = true;
                d.prof_left_bytes += b;
            }
            if (!written || !owner_change) continue;
            ++d.prof_saved_n;
            d.prof_saved_bytes += b;
        }
    }
    for (Img* im : hit) {
        const char* step = nullptr;
        VkResult r = VK_SUCCESS;
        if (!(im->ch[0] && im->ch[1]) && !make_channels(md, im, &step, &r)) {
            for (xfer::Channel*& ch : im->ch)
                if (ch) xfer::destroy(md, ch, xfer::kBusyNone, false), ch = nullptr;
            im->prof_promoted = true;  // tried once
            WDB_LOG_WARN("AFR_DEP_PROFILE_PROMOTED dev=D%u image=0x%llx sig=%s ord=%u frame=%llu state=refused step=%s vk=%d", dev_no(md),
                         u(reinterpret_cast<uintptr_t>(im->w)), im->sig.c_str(), im->ord, u(frame), step, static_cast<int>(r));
            continue;
        }
        im->active = true;
        im->prof_promoted = true;
        im->why = "audit";
        im->first = "audit";
        im->cur = dep::dev_bit(0);  // the audit frame ran on both; A's copy is the one that was shown
        im->seen = false;           // counts as written: copied at the next change of owner
        {
            std::shared_lock<std::shared_mutex> lk(g_mu);
            im->dev_layout[0] = im->dev_layout[1] = kLayoutUnknown;
        }
        ++d.prof_promoted;
        d.tracked.fetch_add(1, std::memory_order_relaxed);
        WDB_LOG_WARN("AFR_DEP_PROFILE_PROMOTED dev=D%u image=0x%llx sig=%s ord=%u frame=%llu audit=%s: the profile left it out, the audit found it different; "
                     "synchronised from now on (fix the profile: policy=transfer)",
                     dev_no(md), u(reinterpret_cast<uintptr_t>(im->w)), im->sig.c_str(), im->ord, u(frame), im->audit_cls);
    }
}

}  // namespace

void mirror_present(MDev& md) {
    Dev* d = md.afr ? nullptr : md.dsync_measure;
    if (!d) return;
    guard_void("dsync::mirror_present", [&] {
        std::lock_guard<std::mutex> plk(d->pool_mu);
        measure_present(md, *d, d->mframe++);
    });
}

void on_present(MDev& md, const QueueEntry& qe, uint8_t owner, uint64_t frame) {
    Dev* d = dev_of(md);
    if (!d) return;
    guard_void("dsync::on_present", [&] {
        AfrDev& a = *md.afr;
        const uint8_t next = pattern_owner(a.opt.pattern, frame + 1);
        Item items[kMaxItems];
        uint32_t n = 0, unknown = 0, over = 0, current = 0, active = 0, nfix = 0;
        Img* fix_img[kMaxItems];
        VkImageMemoryBarrier fix_b[kMaxItems];
        bool own_last[kMaxItems];  // W12-F7: items on their last synchronisation, marked own only once the copy goes ahead
        Img* pair_cur[kMaxItems];  // ruling 68.10: halves of a qualified pair whose reader is current, marked own with the rest
        uint32_t npcur = 0;
        PairCopy pcs[kMaxItems];   // ruling 68.10: this present's pairs (pairs_present)
        uint32_t npc = 0;
        bool diverged = false;
        // Ruling 67: a held copy-in lands now at the latest, before anything of this present reaches the reader (the F6 fixes, the
        // next copy-out from the reader); then the frame it belonged to is closed (its submit count).
        if (d->any_job.load(std::memory_order_acquire)) {
            (void)flush_held(md, *d, touch::on_present(true, a.on()));
            close_frame(md, *d);
        } else {
            d->fsub.store(0, std::memory_order_relaxed);
        }
        if (d->sk) skel_present(md, *d, qe.a, owner, frame);  // ruling 68 package L: the frame just ended (WDB_AFR_REPORT=1)
        std::lock_guard<std::mutex> plk(d->pool_mu);  // before g_mu: forget waits for it before freeing a collected image
        // Ruling 68.10: the frame presented now is an audit frame (both devices executed it, A presents it: owner is 0 whatever the
        // pattern says); end_present moves audit_now to the next frame after this call (afr_audit_logic.h phase_for reads it so too).
        const bool was_audit = a.audit_now.load(std::memory_order_acquire);
        if (d->measure) return measure_present(md, *d, frame);  // ruling 41: would-select only, nothing copied
        if (d->learn) return learn_present(md, *d, qe, frame);  // ruling 63: the learning run (exec=both)
        if (a.off_pending.load(std::memory_order_acquire)) return;  // review F4: a failed copy turns AFR off at this frame's end
        if (d->mode == Mode::Auto && a.on() && a.opt.exec == Exec::Owner) {
            promote(md, *d, frame);
            if (md.dep) count_presented(*d, *md.dep, owner != next);
            profile_present(md, *d, frame);  // ruling 63: images a profile left out
        }
        if (a.on() && a.opt.exec == Exec::Owner) period_line(md, *d, frame);
        ::wdb::mirror::dep::Tracker* t = md.dep;  // null: the recon is off, every image counts as written (when=always)
        const bool fold = a.on() && a.opt.exec == Exec::Owner && owner <= 1;
        // Ruling 68.10: new pairs, and each pair's step in this frame (before the fold below takes this frame's writes in).
        // An audit frame instead: both devices wrote the pattern owner's half, each from its own other half; the pattern owner copies
        // it into the partner as after any of its frames, the other device copies its own half back over it (pairs_audit).
        const bool pair_audit = fold && was_audit && d->pairs_any;
        if (pair_audit && !pairs_audit(md, *d, qe, frame)) return;  // AFR off on failure
        // Review 4 P3: never in an audit frame (before the first pair too: owner is 0 there whatever the pattern says, and a
        // pending pair would break for good at a B-parity audit frame).
        if (own::pairs_step_due(fold, owner != next, was_audit)) npc = pairs_present(md, *d, owner, frame, pcs, kMaxItems);
        {
            std::shared_lock<std::shared_mutex> lk(g_mu);
            for (Img* im : d->imgs) {
                if (!im->active) continue;
                ++active;
                if (!fold) continue;
                // when=written: fold the frame's writes (the owner's), then decide.
                uint64_t w = 0, us = 0, bs = 0;
                const bool known = t && t->write_seqs(im->w, &w, &us, &bs);
                const bool written = !known || !im->seen || w != im->seen_w || us != im->seen_u || (im->storage && bs != im->seen_b);
                // ruling 66: how often each device writes it. Ruling 68.10: not in an audit frame with pairs on (both devices wrote,
                // and the writes are booked to A: a half written by B alone would look written by A too).
                if (known && im->seen && !(was_audit && (own::pairs_on(d->hist) || d->pairs_any))) {
                    own::note(im->ofreq, owner, written);
                    // Ruling 68.10a: the frame's read edges, for a candidate half only (own_pairs or policy=own_pair, not yet paired).
                    if ((own::pairs_on(d->hist) || im->pair_forced) && im->pst == kPairNone) {
                        ::wdb::mirror::dep::ResCounts rc;
                        uint64_t b = 0;
                        if (t->image_counts(im->w, &rc, &b)) {
                            if (im->er_known) own::note_read(im->ofreq, owner, rc.e_read != im->seen_er);
                            im->seen_er = rc.e_read;
                            im->er_known = true;
                        }
                    }
                }
                if (known) im->seen = true, im->seen_w = w, im->seen_u = us, im->seen_b = bs;
                WrittenIn wi;
                wi.cur = im->cur;
                wi.owner_dev = dep::dev_bit(owner);
                wi.next_dev = dep::dev_bit(next);
                wi.written = written;
                wi.always = im->always || !t;
                wi.layout_changed = im->dev_layout[next & 1u] != im->layout;
                const WrittenOut wo = written_decision(wi);
                im->cur = wo.cur;
                im->dev_layout[owner] = im->layout;
                if (owner == next) continue;
                // Ruling 66: kept own (nothing copied; the reader keeps the history it wrote itself, moved to the next frame's layout
                // when its copy rests in another), or this is its last synchronisation.
                // Ruling 68.10: a half of a qualified pair has its last synchronisation now (the owner's half, written in this frame,
                // goes to the reader; the other half is current there), then is kept own.
                const bool inplace = own::inplace_on(d->hist);
                const bool paired = im->pst == kPairPending || im->pst == kPairOwn;
                const own::Act oa = paired ? (im->ost == own::State::Own ? (im->pst == kPairOwn && d->test_pair_fault == 2 ? own::Act::Normal : own::Act::Skip)
                                                                         : own::Act::Last)
                                    : (inplace || im->own_forced || im->ost == own::State::Own)
                                        ? own::at_owner_change(im->ost, im->own_forced, inplace, im->ofreq, wo.transfer)
                                        : own::Act::Normal;
                if (oa == own::Act::Skip) {
                    im->cur = dep::kDevBoth;
                    if (wo.transfer) ++d->own_saved_n, d->own_saved_bytes += im->bytes;
                    switch (layout_fix(false, dep::kDevBoth, wi.next_dev, im->layout, im->dev_layout[next & 1u])) {
                        case Fix::Barrier:
                            if (nfix < kMaxItems) {
                                fix_img[nfix] = im;
                                fix_b[nfix++] = layout_barrier(im, next & 1u, im->dev_layout[next & 1u], im->layout);
                            } else {
                                ++over;
                            }
                            break;
                        case Fix::Unknown: ++unknown; break;
                        case Fix::None: break;
                    }
                    continue;
                }
                if (oa == own::Act::Last && !wo.transfer) {  // the reader's copy is current
                    if (paired) pair_cur[npcur++] = im;  // a pair: with its partner, after the skips below (never half own)
                    else own_mark(md, *d, im, frame, "current");
                }
                if (wo.diverged) diverged = true;
                if (!wo.transfer) {
                    ++current;
                    // F6: the reader holds the contents but its copy rests in another layout than the next frame expects.
                    switch (layout_fix(false, wo.cur, wi.next_dev, im->layout, im->dev_layout[next & 1u])) {
                        case Fix::Barrier:
                            if (nfix < kMaxItems) {
                                fix_img[nfix] = im;
                                fix_b[nfix++] = layout_barrier(im, next & 1u, im->dev_layout[next & 1u], im->layout);
                            } else {
                                ++over;
                            }
                            break;
                        case Fix::Unknown: ++unknown; break;
                        case Fix::None: break;
                    }
                    continue;
                }
                if (!copyable_layout(im->layout)) ++unknown;
                else if (n == kMaxItems) ++over;
                else {
                    own_last[n] = oa == own::Act::Last;
                    items[n++] = Item{im, {handle_from<VkImage>(im->w->real[0]), handle_from<VkImage>(im->w->real[1])}, static_cast<VkImageLayout>(im->layout)};
                }
            }
        }
        Skip why = present_decision(a.on(), a.opt.exec == Exec::Owner, owner, next, active);
        if (why == Skip::None && (owner > 1 || !qe.b)) why = Skip::Off;
        // Counted only where a transfer was due: an image left out of it reads stale data in the next frame.
        if (why == Skip::None || why == Skip::NoImages) {
            d->skip_layout.fetch_add(unknown, std::memory_order_relaxed);
            d->skip_cap.fetch_add(over, std::memory_order_relaxed);
            d->skip_current.fetch_add(current, std::memory_order_relaxed);
            if (diverged) d->diverged.fetch_add(1, std::memory_order_relaxed);
        }
        if (why != Skip::None) {
            d->skip[static_cast<int>(why)].fetch_add(1, std::memory_order_relaxed);
            return;
        }
        if (nfix && !run_fixes(md, *d, qe, frame, owner, fix_img, fix_b, nfix)) return;  // F6 (AFR off on failure)
        // Ruling 66: copied this one last time (a failed copy turns AFR off, as any failed transfer). W12-F7: after the skips above
        // (a present queue without a B half copies nothing), so an image never goes own without its reader receiving it.
        for (uint32_t k = 0; k < n; ++k)
            if (own_last[k]) own_mark(md, *d, items[k].im, frame, "copied");
        for (uint32_t k = 0; k < npcur; ++k) own_mark(md, *d, pair_cur[k], frame, "current");
        // Ruling 68.10: a qualified pair whose halves are both own now is kept own from here; then the owner's same-card copies.
        if (npc) {
            uint32_t m = 0;
            for (uint32_t k = 0; k < npc; ++k) {
                PairCopy& c = pcs[k];
                if (c.pending) {
                    if (c.x->ost != own::State::Own || c.y->ost != own::State::Own) continue;  // its last synchronisation did not go ahead
                    c.x->pst = c.y->pst = kPairOwn;
                    ++d->pairs_made;
                    d->pairs_any = true;
                    for (const Img* h : {c.x, c.y})
                        WDB_LOG_INFO("AFR_DEP_IMAGE dev=D%u state=own_pair image=0x%llx sig=%s ord=%u partner_ord=%u writer=%c frame=%llu bytes=%llu", dev_no(md),
                                     u(reinterpret_cast<uintptr_t>(h->w)), h->sig.c_str(), h->ord, h == c.x ? c.y->ord : c.x->ord, h->pwriter ? 'b' : 'a', u(frame),
                                     u(h->bytes));
                }
                pcs[m++] = c;
            }
            if (!pairs_copy(md, *d, qe, frame, owner, pcs, m)) return;  // AFR off on failure
        }
        if (n == 0) {  // every image current (or left out): nothing to copy
            d->syncs_none.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        const uint64_t t0 = mono_ns();
        if (gpu_ready(md, *d, qe)) return present_gpu(md, *d, qe, frame, owner, items, n, current, t0);  // ruling 57
        if (!a.on()) return;  // review F5: gpu_ready's fallback found a job still in flight and turned AFR off: nothing copied
        const char* step = nullptr;
        VkResult r = VK_SUCCESS;
        Dev::Pool* p = pool_for(md, *d, qe.family, &step, &r);
        const uint32_t from = owner, to = owner ^ 1u;
        if (!p && !step) {  // ruling 57: gpu_ready met the failed pool first (pool_for names a failure only once)
            step = "a_command_pool";
            r = VK_ERROR_UNKNOWN;
        }
        if (p && (p->lost[0] || p->lost[1])) {
            step = "fence_lost";
            r = VK_ERROR_UNKNOWN;
        }
        if (!step) r = run_side(md, *p, qe, from, from, items, n, &step);
        const uint64_t t1 = mono_ns();
        uint64_t bytes = 0;
        for (uint32_t i = 0; !step && i < n; ++i) {
            uint64_t copy_ns = 0;
            if ((r = xfer::host_step(*items[i].im->ch[from], 0, nullptr, &copy_ns)) != VK_SUCCESS) step = "host_step";
            else bytes += items[i].im->bytes;
        }
        const uint64_t t2 = mono_ns();
        if (!step) r = run_side(md, *p, qe, to, from, items, n, &step);
        const uint64_t t3 = mono_ns();
        // Every slot back to Free (a failed step leaves the slot where it was: release what can be, abort the rest).
        for (uint32_t i = 0; i < n; ++i) {
            xfer::Channel& ch = *items[i].im->ch[from];
            if (!step) (void)xfer::release_slot(ch, 0);
            else xfer::abort_slot(ch, 0, p && (p->lost[0] || p->lost[1]) ? (p->lost[0] ? xfer::kBusyA : 0) | (p->lost[1] ? xfer::kBusyB : 0) : xfer::kBusyNone);
        }
        const uint64_t ns = mono_ns() - t0;
        if (step) {
            d->fails.fetch_add(1, std::memory_order_relaxed);
            WDB_LOG_WARN("AFR_DEP_FAIL dev=D%u frame=%llu step=%s from=%c to=%c images=%u vk=%d", dev_no(md), u(frame), step, from ? 'b' : 'a', to ? 'b' : 'a', n,
                         static_cast<int>(r));
            turn_off(md, OffReason::DepTransfer);
            return;
        }
        {
            std::shared_lock<std::shared_mutex> lk(g_mu);
            for (uint32_t i = 0; i < n; ++i) {
                Img* im = items[i].im;
                ++im->syncs;
                im->cur |= dep::dev_bit(to);  // the reader's copy is current, in the owner's layout
                im->dev_layout[to] = items[i].layout;
            }
        }
        d->syncs.fetch_add(1, std::memory_order_relaxed);
        d->images.fetch_add(n, std::memory_order_relaxed);
        d->bytes.fetch_add(bytes, std::memory_order_relaxed);
        d->ns.fetch_add(ns, std::memory_order_relaxed);
        d->dir_n[from & 1u].fetch_add(1, std::memory_order_relaxed);
        d->dir_images[from & 1u].fetch_add(n, std::memory_order_relaxed);
        d->dir_out_ns[from & 1u].fetch_add(t1 - t0, std::memory_order_relaxed);
        d->dir_host_ns[from & 1u].fetch_add(t2 - t1, std::memory_order_relaxed);
        d->dir_in_ns[from & 1u].fetch_add(t3 - t2, std::memory_order_relaxed);
        uint64_t mx = d->ns_max.load(std::memory_order_relaxed);
        while (ns > mx && !d->ns_max.compare_exchange_weak(mx, ns, std::memory_order_relaxed)) {
        }
        WDB_LOG_DEBUG("AFR_DEP_SYNC dev=D%u frame=%llu from=%c to=%c images=%u bytes=%llu us=%llu skipped=%u us_out=%llu us_host=%llu us_in=%llu", dev_no(md), u(frame),
                      from ? 'b' : 'a', to ? 'b' : 'a', n, u(bytes), u(ns / 1000), current, u((t1 - t0) / 1000), u((t2 - t1) / 1000), u((t3 - t2) / 1000));
    });
}

const char* audit_readback(MDev& md, const QueueEntry& qe, void (*sink)(void* ctx, const AuditRead* items, uint32_t n), void* ctx,
                           uint32_t* skip_layout, uint32_t* skip_cap, VkResult* r) {
    Dev* d = dev_of(md);
    *r = VK_SUCCESS;
    if (!d) return "no_state";
    if (!qe.b || !md.b_usable()) return "b_out_of_use";
    Item items[kMaxItems];
    uint32_t n = 0;
    std::lock_guard<std::mutex> plk(d->pool_mu);  // before g_mu (as on_present)
    drain_jobs(md, *d);  // ruling 57: the slots and both devices' copies are settled (a no-op without a job)
    {
        std::shared_lock<std::shared_mutex> lk(g_mu);
        for (Img* im : d->imgs) {
            if (!im->audited || !im->ch[0] || !im->ch[1]) continue;  // registered with the audit (auto candidates may have no channels)
            if (!copyable_layout(im->layout)) ++*skip_layout;
            else if (n == kMaxItems) ++*skip_cap;
            else items[n++] = Item{im, {handle_from<VkImage>(im->w->real[0]), handle_from<VkImage>(im->w->real[1])}, static_cast<VkImageLayout>(im->layout)};
        }
    }
    if (!n) return nullptr;
    const char* step = nullptr;
    Dev::Pool* p = pool_for(md, *d, qe.family, &step, r);
    if (p && (p->lost[0] || p->lost[1])) step = "fence_lost";
    // Device dev copies each image out through ch[dev] (produce on dev: run_side with from == dev), from and back to its layout.
    for (uint32_t dev = 0; dev < 2 && !step; ++dev) *r = run_side(md, *p, qe, dev, dev, items, n, &step);
    struct Cap {
        const uint8_t* bytes = nullptr;
        static void fn(void* c, uint8_t* b, VkDeviceSize) { static_cast<Cap*>(c)->bytes = b; }
    };
    AuditRead reads[kMaxItems];
    for (uint32_t i = 0; !step && i < n; ++i) {
        reads[i].w = items[i].im->w;
        reads[i].own = items[i].im->ost == own::State::Own;
        for (uint32_t dev = 0; dev < 2 && !step; ++dev) {
            Cap cap;
            const xfer::HostHook hook{&Cap::fn, &cap};
            uint64_t copy_ns = 0;
            if ((*r = xfer::host_step(*items[i].im->ch[dev], 0, &hook, &copy_ns)) != VK_SUCCESS || !cap.bytes) step = "host_step";
            reads[i].bytes[dev] = cap.bytes;
        }
    }
    if (!step) sink(ctx, reads, n);
    // Nothing is consumed: every slot back to Free (a lost fence: the side that may still write it).
    const uint8_t busy = p && (p->lost[0] || p->lost[1]) ? (p->lost[0] ? xfer::kBusyA : 0) | (p->lost[1] ? xfer::kBusyB : 0) : xfer::kBusyNone;
    for (uint32_t i = 0; i < n; ++i)
        for (uint32_t dev = 0; dev < 2; ++dev) xfer::abort_slot(*items[i].im->ch[dev], 0, busy);
    return step;
}

// ---- ruling 60: the audit's buffers -------------------------------------------------------------------------------------
namespace {
struct HostBuf {
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    uint8_t* map = nullptr;
    bool coherent = true;
};
// A host-visible buffer of `bytes` on device d (B: the caller holds a BSanctioned scope after its gate). The failing step, or null.
const char* make_host_buf(MDev& md, uint32_t d, VkDeviceSize bytes, HostBuf* h, VkResult* r) {
    const VkuDeviceDispatchTable& t = d ? *dtab(&md, 1) : *md.tab[0];
    const VkPhysicalDeviceMemoryProperties& mp = md.afr->xd->mem[d];
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, nullptr};
    if ((*r = t.CreateBuffer(md.dev[d], &bci, nullptr, &h->buf)) != VK_SUCCESS) return "buf_staging";
    VkMemoryRequirements mr{};
    t.GetBufferMemoryRequirements(md.dev[d], h->buf, &mr);
    uint32_t type = UINT32_MAX;
    for (int pass = 0; pass < 2 && type == UINT32_MAX; ++pass) {
        const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | (pass == 0 ? VK_MEMORY_PROPERTY_HOST_CACHED_BIT : 0);
        for (uint32_t i = 0; i < mp.memoryTypeCount && i < 32 && type == UINT32_MAX; ++i) {
            const VkMemoryPropertyFlags f = mp.memoryTypes[i].propertyFlags;
            if ((mr.memoryTypeBits >> i & 1u) && (f & want) == want && !(f & VK_MEMORY_PROPERTY_PROTECTED_BIT)) type = i;
        }
    }
    if (type == UINT32_MAX) {
        *r = VK_ERROR_FEATURE_NOT_PRESENT;
        return "buf_staging_type";
    }
    h->coherent = (mp.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, type};
    if ((*r = t.AllocateMemory(md.dev[d], &mai, nullptr, &h->mem)) != VK_SUCCESS) return "buf_staging_memory";
    if ((*r = t.BindBufferMemory(md.dev[d], h->buf, h->mem, 0)) != VK_SUCCESS) return "buf_staging_bind";
    void* p = nullptr;
    if ((*r = t.MapMemory(md.dev[d], h->mem, 0, VK_WHOLE_SIZE, 0, &p)) != VK_SUCCESS || !p) {
        if (*r == VK_SUCCESS) *r = VK_ERROR_MEMORY_MAP_FAILED;
        return "buf_staging_map";
    }
    h->map = static_cast<uint8_t*>(p);
    return nullptr;
}
void free_host_buf(MDev& md, uint32_t d, HostBuf& h, bool lost) {
    if (lost) {  // a copy that did not finish in time may still write it: left alive (leaked)
    } else if (d == 0) {
        if (h.buf) md.tab[0]->DestroyBuffer(md.dev[0], h.buf, nullptr);
        if (h.mem) md.tab[0]->FreeMemory(md.dev[0], h.mem, nullptr);
    } else {
        b_rel(md, md.tab[1]->DestroyBuffer, h.buf, false);
        b_rel(md, md.tab[1]->FreeMemory, h.mem, false);
    }
    h = HostBuf{};
}
}  // namespace

const char* audit_buffers(MDev& md, const QueueEntry& qe, const Wrapped* const* bufs, const uint64_t* sizes, uint32_t n,
                          void (*sink)(void* ctx, const BufRead* items, uint32_t n), void* ctx, VkResult* r) {
    Dev* d = dev_of(md);
    *r = VK_SUCCESS;
    if (!d || !md.afr || !md.afr->xd) return "no_state";
    if (!n) return nullptr;
    if (!qe.b || !md.b_usable()) return "b_out_of_use";
    std::vector<VkDeviceSize> off(n);
    VkDeviceSize total = 0;
    for (uint32_t i = 0; i < n; ++i) {
        off[i] = total;
        total += (sizes[i] + 15) & ~VkDeviceSize{15};
    }
    std::lock_guard<std::mutex> plk(d->pool_mu);
    drain_jobs(md, *d);
    const char* step = nullptr;
    Dev::Pool* p = pool_for(md, *d, qe.family, &step, r);
    if (!p && !step) step = "a_command_pool", *r = VK_ERROR_UNKNOWN;
    if (p && (p->lost[0] || p->lost[1])) step = "fence_lost";
    HostBuf hb[2];
    bool lost[2] = {false, false};
    for (uint32_t dev = 0; dev < 2 && !step; ++dev) {
        const bool b = dev == 1;
        if (b && !md.b_usable()) {
            step = "b_out_of_use";
            break;
        }
        std::optional<BSanctioned> bs;
        if (b) bs.emplace();  // gated above
        if ((step = make_host_buf(md, dev, total, &hb[dev], r))) break;
        const VkuDeviceDispatchTable& t = b ? *dtab(&md, 1) : *md.tab[0];
        VkCommandBuffer cb = p->cb[dev];
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
        *r = t.BeginCommandBuffer(cb, &bi);
        if (*r == VK_SUCCESS) {
            const VkMemoryBarrier pre{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT};
            t.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &pre, 0, nullptr, 0, nullptr);
            for (uint32_t i = 0; i < n; ++i) {
                const VkBufferCopy c{0, off[i], sizes[i]};
                t.CmdCopyBuffer(cb, handle_from<VkBuffer>(bufs[i]->real[dev]), hb[dev].buf, 1, &c);
            }
            const VkMemoryBarrier post{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT};
            t.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &post, 0, nullptr, 0, nullptr);
            *r = t.EndCommandBuffer(cb);
        }
        if (*r == VK_SUCCESS) *r = t.ResetFences(md.dev[dev], 1, &p->fence[dev]);
        if (*r != VK_SUCCESS) {
            step = "buf_record";
            break;
        }
        const VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &cb, 0, nullptr};
        if (b) {
            std::unique_lock<wdb::UTimedMutex> qlk;
            if (!b_queue_lock(md, qe.b, &qlk) || !md.b_usable()) {
                step = "b_queue_lock";
                *r = VK_ERROR_DEVICE_LOST;
                break;
            }
            *r = t.QueueSubmit(qe.b, 1, &si, p->fence[dev]);
            if (btrace::on()) btrace::layer_submit(md, 1, qe.b, "dsync_buf", 1, &si, *r);
        } else {
            const AqGuard aq(qe);
            *r = t.QueueSubmit(qe.a, 1, &si, p->fence[dev]);
        }
        if (*r != VK_SUCCESS) {
            step = "buf_submit";
            break;
        }
        if ((*r = wait_fence(md, dev, p->fence[dev], false)) != VK_SUCCESS) {
            p->lost[dev] = lost[dev] = true;
            step = "buf_wait";
            break;
        }
        if (!hb[dev].coherent) {
            const VkMappedMemoryRange mr{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr, hb[dev].mem, 0, VK_WHOLE_SIZE};
            t.InvalidateMappedMemoryRanges(md.dev[dev], 1, &mr);
        }
    }
    if (!step) {
        std::vector<BufRead> reads(n);
        for (uint32_t i = 0; i < n; ++i) reads[i] = BufRead{bufs[i], sizes[i], {hb[0].map + off[i], hb[1].map + off[i]}};
        sink(ctx, reads.data(), n);
    }
    for (uint32_t dev = 0; dev < 2; ++dev) {
        std::optional<BSanctioned> bs;
        if (dev == 1) bs.emplace();
        free_host_buf(md, dev, hb[dev], lost[dev]);
    }
    return step;
}

// ---- ruling 67: may this submit touch an image of the held job (afr_depsync_touch.h decide) ------------------------------
namespace {
// What the recon and the layout notes recorded for one application command buffer, against the job's images img[0..ni).
// names: an event (or a layout note) names one of them, through the image, a view of it, or a framebuffer holding such a view.
// Under g_mu (shared).
touch::Cb cb_facts(VkCommandBuffer cb, const void* const* img, uint32_t ni) {
    touch::Cb c;
    const CbState* st = cb ? cb_state(cb) : nullptr;
    if (!st) return c;  // not a command buffer the layer knows: undecided
    auto is_job = [&](const void* w) {
        for (uint32_t i = 0; w && i < ni; ++i)
            if (img[i] == w) return true;
        return false;
    };
    auto fb_names = [&](const void* fb) {
        auto f = g_fb.find(fb);
        if (f == g_fb.end()) return false;  // holds no view of a tracked image (on_framebuffer registers every one that does)
        for (const void* v : f->second.views) {
            auto it = g_view.find(v);
            if (it != g_view.end() && is_job(it->second)) return true;
        }
        return false;
    };
    // The layer's own layout notes (barriers on tracked images, legacy render passes), when they were taken.
    if (st->dsync) {
        if (st->dsync_overflow) c.names = true;
        for (uint32_t k = 0; !c.names && k < st->dsync_n; ++k) c.names = st->dsync_note[k].aux ? fb_names(st->dsync_note[k].key) : is_job(st->dsync_note[k].key);
    }
    const auto* l = static_cast<const ::wdb::mirror::dep::DepLog*>(st->dep);
    if (!l) return c;  // the recon is off or did not observe this recording: undecided (unless named above)
    c.log = true;
    c.full = l->dropped == 0;
    c.blind = l->draws + l->dispatches > 0;
    namespace dp = ::wdb::mirror::dep;
    for (uint32_t i = 0; !c.names && i < l->n; ++i) {
        const dp::DepEv& e = l->ev[i];
        if (e.flags & dp::kEvBuffer) continue;
        if (e.flags & dp::kEvFb) c.names = fb_names(e.res);
        else if (e.flags & dp::kEvView) {
            auto it = g_view.find(e.res);
            c.names = it != g_view.end() && is_job(it->second);
        } else {
            c.names = is_job(e.res);
        }
    }
    return c;
}

// The decision for one submit and the held job j (under nothing; takes g_mu shared). An image of the job that is no longer
// registered (destroyed meanwhile) or more command buffers than the decision holds: undecided.
// The touch decision for the images img[0..ni) (ni <= 64). The caller owns img (a held job's, or a copy taken under job_mu).
touch::Touch decide_submit_imgs(const void* const* img, uint32_t ni, int kind, uint32_t n, const void* subs) {
    constexpr uint32_t kMaxCbs = 64;
    touch::Cb cbs[kMaxCbs];
    uint32_t nc = 0;
    bool over = false;
    std::shared_lock<std::shared_mutex> lk(g_mu);
    uint32_t layout[64];
    bool partial[64];
    struct {
        uint32_t n;
        const void* const* img;
    } j{ni, img};
    for (uint32_t i = 0; i < j.n; ++i) {
        auto it = g_img.find(j.img[i]);
        if (it == g_img.end()) return touch::Touch::Undecided;
        layout[i] = it->second->layout;  // as the application's earlier submits left it (this submit's notes are applied later)
        partial[i] = it->second->partial.load(std::memory_order_relaxed);  // review R4: a part may rest readable
    }
    auto one = [&](VkCommandBuffer cb) {
        if (nc == kMaxCbs) return void(over = true);
        cbs[nc++] = cb_facts(cb, j.img, j.n);
    };
    for (uint32_t b = 0; b < n; ++b) {
        if (kind == 0) {
            const VkSubmitInfo& si = static_cast<const VkSubmitInfo*>(subs)[b];
            for (uint32_t i = 0; si.pCommandBuffers && i < si.commandBufferCount; ++i) one(si.pCommandBuffers[i]);
        } else {
            const VkSubmitInfo2& si = static_cast<const VkSubmitInfo2*>(subs)[b];
            for (uint32_t i = 0; si.pCommandBufferInfos && i < si.commandBufferInfoCount; ++i) one(si.pCommandBufferInfos[i].commandBuffer);
        }
    }
    if (over) return touch::Touch::Undecided;
    touch::Touch t = touch::Touch::None;
    for (uint32_t i = 0; i < j.n; ++i) t = touch::combine(t, touch::decide(cbs, nc, layout[i], partial[i]));
    return t;
}

// Before the submit's halves: the held copy-in (if any) is flushed when AFR is off, when the second-queue rule would hold this
// submit for its job, or when the submit may touch one of its images.
// Review R3: does any batch wait on a timeline semaphore?
bool waits_timeline(int kind, uint32_t n, const void* subs) {
    for (uint32_t b = 0; subs && b < n; ++b) {
        if (kind == 0) {
            const VkSubmitInfo& si = static_cast<const VkSubmitInfo*>(subs)[b];
            for (uint32_t i = 0; si.pWaitSemaphores && i < si.waitSemaphoreCount; ++i)
                if (Wrapped* w = checked(si.pWaitSemaphores[i]); !w || (wflags(w) & kFlagTimeline)) return true;  // unknown: counts
        } else {
            const VkSubmitInfo2& si = static_cast<const VkSubmitInfo2*>(subs)[b];
            for (uint32_t i = 0; si.pWaitSemaphoreInfos && i < si.waitSemaphoreInfoCount; ++i)
                if (Wrapped* w = checked(si.pWaitSemaphoreInfos[i].semaphore); !w || (wflags(w) & kFlagTimeline)) return true;
        }
    }
    return false;
}

void touch_submit(MDev& md, Dev& d, VkQueue queue, VkQueue qb, int kind, uint32_t n, const void* subs) {
    Dev::Job* j = d.held.load(std::memory_order_acquire);
    if (!j) return;
    bool second = false, same_q = false;
    const void* img[64];
    uint32_t ni = 0;
    {
        std::lock_guard<std::mutex> lk(d.job_mu);
        if (j->in != touch::In::Held) return;  // flushed meanwhile
        const VkQueue sq[2] = {queue, qb};
        for (uint32_t dev : {j->from, j->to}) second = second || overlap::must_wait(true, reinterpret_cast<uint64_t>(j->q[dev]), reinterpret_cast<uint64_t>(sq[dev]));
        same_q = j->q[j->to] == sq[j->to];  // the copy-in's queue (review R3)
        ni = std::min<uint32_t>(j->n, 64u);  // review 4 N4: the images, copied under job_mu (the entry may be flushed and reused)
        std::copy(j->img, j->img + ni, img);
    }
    const bool on = md.afr && md.afr->on();
    const touch::Touch t = on && !second ? decide_submit_imgs(img, ni, kind, n, subs) : touch::Touch::None;
    const bool tl = on && !second && same_q && t == touch::Touch::None && waits_timeline(kind, n, subs);
    const touch::Why w = touch::on_submit(true, on, second, t, tl);
    if (w == touch::Why::Start) return;
    if (flush_held(md, d, w) && t == touch::Touch::Undecided) d.fl_undecided.fetch_add(1, std::memory_order_relaxed);
}

// ---- ruling 68 package L: the lines a game session prints (WDB_AFR_REPORT=1; afr_anchor_logic.h) ----------------------
namespace an = ::wdb::mirror::afr::anchor;
constexpr uint64_t kSkelEvery = 256, kSkelGap = 64, kJobEvery = 64, kJobGap = 16, kXqEvery = 64, kGpuPosEvery = 256, kPairEvery = 64;
constexpr size_t kXqMax = 16, kTokPrint = 32;

const char* ev_kind(::wdb::mirror::dep::Ev k, uint8_t flags) {
    namespace dp = ::wdb::mirror::dep;
    switch (k) {
        case dp::Ev::Read: return (flags & dp::kEvXferSrc) ? "copy_src" : "read";
        case dp::Ev::Write: return "write";
        case dp::Ev::Discard: return "discard";
        case dp::Ev::Barrier: return "barrier";
        case dp::Ev::RpLoad: return "load";
        case dp::Ev::RpStore: return "store";
    }
    return "?";
}

// JOBPOS: one command buffer of the reader's frame against the observed job's images. Under g_mu (shared).
void jo_cb(SkelSt::JO& jo, VkCommandBuffer cb, uint32_t sub, uint32_t ci) {
    const CbState* st = cb ? cb_state(cb) : nullptr;
    auto idx = [&](const void* w) -> int {
        for (uint32_t i = 0; w && i < jo.n; ++i)
            if (jo.img[i] == w) return static_cast<int>(i);
        return -1;
    };
    bool found = false;
    auto mark = [&](int i, const char* kind) {
        if (i < 0 || jo.fs[i] >= 0) return;
        jo.fs[i] = static_cast<int32_t>(sub);
        jo.fc[i] = static_cast<int32_t>(ci);
        jo.kind[i] = kind;
        found = true;
    };
    auto fb_each = [&](const void* fb, const char* kind) {
        auto f = g_fb.find(fb);
        if (f == g_fb.end()) return;
        for (const void* v : f->second.views) {
            auto it = g_view.find(v);
            if (it != g_view.end()) mark(idx(it->second), kind);
        }
    };
    if (!st) return;
    if (st->dsync)
        for (uint32_t k = 0; k < st->dsync_n; ++k) {
            if (st->dsync_note[k].aux) fb_each(st->dsync_note[k].key, "render_pass");
            else mark(idx(st->dsync_note[k].key), "layout_barrier");
        }
    const auto* l = static_cast<const ::wdb::mirror::dep::DepLog*>(st->dep);
    bool blind = false;
    if (l) {
        namespace dp = ::wdb::mirror::dep;
        blind = l->draws + l->dispatches > 0;
        for (uint32_t i = 0; i < l->n; ++i) {
            const dp::DepEv& e = l->ev[i];
            if (e.flags & dp::kEvBuffer) continue;
            const char* kd = ev_kind(e.kind, e.flags);
            if (e.flags & dp::kEvFb) fb_each(e.res, kd);
            else if (e.flags & dp::kEvView) {
                auto it = g_view.find(e.res);
                if (it != g_view.end()) mark(idx(it->second), kd);
            } else {
                mark(idx(e.res), kd);
            }
        }
    }
    if (!jo.any && !found && (blind || !l)) ++jo.blind_before;  // no log: as blind (the decision's undecided)
    if (found) jo.any = true;
}

void skel_submit_impl(MDev& md, Dev& d, VkQueue queue, int kind, uint32_t n, const void* subs, uint64_t wait_ns) {
    std::vector<VkCommandBuffer> cbs;
    for (uint32_t b = 0; subs && b < n; ++b) {
        if (kind == 0) {
            const VkSubmitInfo& si = static_cast<const VkSubmitInfo*>(subs)[b];
            for (uint32_t i = 0; si.pCommandBuffers && i < si.commandBufferCount; ++i) cbs.push_back(si.pCommandBuffers[i]);
        } else {
            const VkSubmitInfo2& si = static_cast<const VkSubmitInfo2*>(subs)[b];
            for (uint32_t i = 0; si.pCommandBufferInfos && i < si.commandBufferInfoCount; ++i) cbs.push_back(si.pCommandBufferInfos[i].commandBuffer);
        }
    }
    std::lock_guard<std::mutex> sl(d.skel_mu);
    SkelSt& S = *d.sk;
    const void* q = queue;
    const bool main = !S.main_q || q == S.main_q;
    // XQ: a submit on another queue in a sampled frame, decided against the held (or the newest) job.
    if (!main && S.frames % kXqEvery == 0) {
        if (S.xq.size() < kXqMax) {
            // Review 4 N4: the job's images are copied under job_mu (a present may refill that ring entry meanwhile).
            const void* img[64];
            uint32_t ni = 0;
            {
                std::lock_guard<std::mutex> lk(d.job_mu);
                Dev::Job* j = d.held.load(std::memory_order_acquire);
                if (!j) j = d.last_job;
                if (j) {
                    ni = std::min<uint32_t>(j->n, 64u);
                    std::copy(j->img, j->img + ni, img);
                }
            }
            int may = -1;
            const char* why = "no_job";
            if (ni) {
                const touch::Touch t = decide_submit_imgs(img, ni, kind, n, subs);
                may = t != touch::Touch::None ? 1 : 0;
                why = t == touch::Touch::Tracked ? "tracked" : t == touch::Touch::Blind ? "blind" : t == touch::Touch::Undecided ? "undecided" : "none";
            }
            S.xq.push_back(SkelSt::XR{q, d.skel_main_n.load(std::memory_order_relaxed), may, why, wait_ns / 1000});
        } else {
            ++S.xq_dropped;
        }
    }
    // The submit's writes, in command-buffer order (the recon's logs), with their work ordinals in the frame.
    std::vector<std::pair<const void*, uint32_t>> w;
    std::vector<uint64_t> wpos;
    for (VkCommandBuffer cb : cbs) {
        const CbState* st = cb ? cb_state(cb) : nullptr;
        const auto* l = st ? static_cast<const ::wdb::mirror::dep::DepLog*>(st->dep) : nullptr;
        if (!l) continue;
        const size_t before = w.size();
        md.dep->written_images(*l, &w);
        for (size_t k = before; k < w.size(); ++k) wpos.push_back(S.frame_work + w[k].second);
        S.frame_work += l->work;
    }
    std::vector<const void*> keys;
    keys.reserve(w.size());
    for (const auto& e : w) keys.push_back(e.first);
    const std::vector<const void*> first = an::first_writes(S.seen, keys);
    std::vector<std::string> sigs;
    {
        std::lock_guard<std::mutex> lk(g_sig_mu);
        for (const void* k : first) {
            auto it = g_sig.find(k);
            sigs.push_back(it != g_sig.end() ? it->second.first : std::string("-"));
        }
    }
    SkelSt::Q* qq = nullptr;
    for (SkelSt::Q& x : S.qs)
        if (x.q == q) qq = &x;
    if (!qq) {
        S.qs.emplace_back();
        qq = &S.qs.back();
        qq->q = q;
    }
    const uint32_t main_before = d.skel_main_n.load(std::memory_order_relaxed);
    const bool added = qq->s.add(static_cast<uint32_t>(cbs.size()), sigs);
    uint32_t pos = main_before;  // the skeleton index of this submit (another queue: the main queue's submits before it)
    if (main && added) {
        pos = static_cast<uint32_t>(qq->s.submits() - 1);
        d.skel_main_n.store(static_cast<uint32_t>(qq->s.submits()), std::memory_order_relaxed);
        if (qq->t_us.size() < an::Skeleton::kMaxSubmits) qq->t_us.push_back(static_cast<uint32_t>((mono_ns() - S.frame_t0) / 1000));
    }
    std::shared_lock<std::shared_mutex> gl(g_mu);
    // FIRSTW: tracked images' first and last write of the frame.
    for (size_t k = 0; k < w.size(); ++k) {
        if (!g_img.count(w[k].first)) continue;
        SkelSt::FW& f = S.fw[w[k].first];
        if (!f.w) {
            f.w = true;
            f.cf = static_cast<int32_t>(pos);
            f.of = wpos[k];
        }
        f.cl = static_cast<int32_t>(pos);
        f.ol = wpos[k];
    }
    // JOBPOS: the observed job's reader frame, on the job's queue.
    if (S.jo.on && q == S.jo.q && added)
        for (uint32_t ci = 0; ci < cbs.size(); ++ci) jo_cb(S.jo, cbs[ci], pos, ci);
}

void skel_line(MDev& md, const SkelSt& S, const an::Skeleton& sk, const char* why, uint8_t owner, const void* q) {
    char tok[kTokPrint * 9 + 8] = "";
    size_t o = 0;
    for (size_t i = 0; i < sk.tokens.size() && i < kTokPrint; ++i) o += static_cast<size_t>(std::snprintf(tok + o, sizeof tok - o, "%s%08x", i ? "," : "", sk.tokens[i]));
    if (!o) std::snprintf(tok, sizeof tok, "-");
    WDB_LOG_INFO("AFR_DEP_SKEL dev=D%u why=%s owner=%c queue=0x%llx submits=%zu cbs=%u cbs_per_submit_max=%u tokens=%u tokenless=%u fp_hash=%016llx stable_pm=%u frames=%llu%s tok=%s%s",
                 dev_no(md), why, owner ? 'b' : 'a', u(reinterpret_cast<uintptr_t>(q)), sk.submits(), sk.cbs_total(), sk.cbs_max(),
                 static_cast<unsigned>(sk.submits() - sk.tokenless()), sk.tokenless(), u(sk.hash()), S.stab.stable_pm(owner), u(S.stab.frames[owner & 1u]),
                 sk.too_long ? " state=too_long" : "", tok, sk.tokens.size() > kTokPrint ? ",..." : "");
}

void firstw_line(MDev& md, const SkelSt::FW& f, const std::string& sig, uint32_t ord) {
    if (!f.frames) return;
    WDB_LOG_INFO("AFR_DEP_FIRSTW dev=D%u why=destroy sig=%s ord=%u first_w_submit_p50=%d last_w_submit_p50=%d of=%d first_w_ord_pm=%d last_w_ord_pm=%d frames=%llu",
                 dev_no(md), sig.c_str(), ord, an::hist_p50(f.hf, 64), an::hist_p50(f.hl, 64), an::hist_p50(f.hn, 64), an::hist_p50(f.pf, 101) * 10,
                 an::hist_p50(f.pl, 101) * 10, u(f.frames));
}

// PAIR (68.10's test, observed only): per signature with two or more tracked images on this device, the two most written. pair:
// two images, each written in at least three quarters of one owner's frames and never in the other's; ambiguous: a third image of
// the signature shows such a pattern too; unstable: neither (printed only after a pair was seen). Under skel_mu and g_mu (shared).
void pair_lines(MDev& md, SkelSt& S, bool destroy) {
    std::unordered_map<std::string, std::vector<const Img*>> by;
    for (const auto& kv : g_img) {
        const Img* im = kv.second;
        if (im->md == &md && S.pw.count(kv.first)) by[im->sig].push_back(im);
    }
    for (auto& kv : by) {
        if (kv.second.size() < 2) continue;
        const uint64_t fa = S.owner_frames[0], fb = S.owner_frames[1];
        if (fa < 16 || fb < 16) continue;
        auto writ = [&](const Img* im, int o) { return S.pw[im->w].writ[o]; };
        auto only = [&](const Img* im, int o) { return writ(im, o) * 4 >= (o ? fb : fa) * 3 && writ(im, o ^ 1) == 0; };
        const Img* a = nullptr;
        const Img* b = nullptr;
        uint32_t na = 0, nb = 0;
        for (const Img* im : kv.second) {
            if (only(im, 0)) ++na, a = a ? a : im;
            if (only(im, 1)) ++nb, b = b ? b : im;
        }
        const std::string st = na == 1 && nb == 1 ? "pair" : (na >= 1 && nb >= 1) ? "ambiguous" : "unstable";
        SkelSt::PairSeen& prev = S.pair_state[kv.first];
        if (st == "unstable" && prev.state.empty()) continue;  // nothing was ever a pair: no line
        if (!a) a = kv.second[0];
        if (!b) b = kv.second[1] != a ? kv.second[1] : kv.second[0];
        char tail[256];
        std::snprintf(tail, sizeof tail, "ords=%u,%u state=%s writ_a=%llu/%llu writ_b=%llu/%llu", a->ord, b->ord, st.c_str(), u(writ(a, 0)), u(fa), u(writ(b, 1)), u(fb));
        char tail2[128];
        std::snprintf(tail2, sizeof tail2, "cross_a=%llu cross_b=%llu images=%zu", u(writ(b, 0)), u(writ(a, 1)), kv.second.size());
        prev.tail = std::string(tail) + "|" + tail2;  // the newest evaluation (a destroy line repeats it)
        if (!destroy && st == prev.state) continue;
        prev.state = st;
        if (destroy) prev.destroyed = true;
        WDB_LOG_INFO("AFR_DEP_PAIR dev=D%u sig=%s %s why=%s %s", dev_no(md), kv.first.c_str(), tail, destroy ? "destroy" : "qualification", tail2);
    }
}

void skel_present(MDev& md, Dev& d, const void* queue, uint8_t owner, uint64_t frame) {
    guard_void("dsync::skel_present", [&] {
        std::lock_guard<std::mutex> sl(d.skel_mu);
        SkelSt& S = *d.sk;
        owner &= 1u;
        static const an::Skeleton kEmpty;
        const SkelSt::Q* mq = nullptr;
        for (const SkelSt::Q& x : S.qs)
            if (x.q == queue) mq = &x;
        const an::Skeleton& sk = mq ? mq->s : kEmpty;
        const uint64_t fp = sk.hash();
        const bool changed = S.stab.note(owner, fp);
        an::Rate& r = S.skel_rate[owner];
        r.every = kSkelEvery;
        r.min_gap = kSkelGap;
        ++r.n;
        if (r.periodic()) skel_line(md, S, sk, "periodic", owner, queue);
        else if (changed && r.change_ok()) skel_line(md, S, sk, "change", owner, queue);
        S.last[owner] = sk;
        S.have_last[owner] = true;
        // GPUPOS: the CPU times of the skeleton's submits (no GPU timestamps are written: see MIRROR_LOG_FORMAT).
        if (S.frames % kGpuPosEvery == 0 && mq && !mq->t_us.empty()) {
            std::string t;
            for (size_t i = 0; i < mq->t_us.size() && i < kTokPrint; ++i) t += (i ? "," : "") + std::to_string(mq->t_us[i]);
            WDB_LOG_INFO("AFR_DEP_GPUPOS dev=D%u frame=%llu owner=%c submits=%zu t_us=%s%s clock=cpu present_us=%llu", dev_no(md), u(frame), owner ? 'b' : 'a',
                         sk.submits(), t.c_str(), mq->t_us.size() > kTokPrint ? ",..." : "", u((mono_ns() - S.frame_t0) / 1000));
        }
        {
            std::shared_lock<std::shared_mutex> gl(g_mu);
            // FIRSTW fold
            for (auto& kv : S.fw) {
                SkelSt::FW& f = kv.second;
                if (!f.w) continue;
                f.w = false;
                ++f.frames;
                f.hf[std::min<int32_t>(f.cf, 63)]++;
                f.hl[std::min<int32_t>(f.cl, 63)]++;
                f.hn[std::min<size_t>(sk.submits(), 63)]++;
                const uint64_t wk = S.frame_work ? S.frame_work : 1;
                f.pf[std::min<uint64_t>(f.of * 100 / wk, 100)]++;
                f.pl[std::min<uint64_t>(f.ol * 100 / wk, 100)]++;
            }
            // PAIR: the frame's owner wrote these tracked images
            ++S.owner_frames[owner];
            for (const void* k : S.seen)
                if (g_img.count(k)) S.pw[k].writ[owner]++;
            if (S.frames && S.frames % kPairEvery == 0) pair_lines(md, S, false);
        }
        // JOBPOS: the observed reader frame is over.
        if (S.jo.on) {
            S.jo.on = false;
            uint32_t land = 0;
            const char* fwhy = "start";
            {
                std::lock_guard<std::mutex> lk(d.job_mu);
                const auto* j = static_cast<const Dev::Job*>(S.jo.job);
                if (j->seq == S.jo.seq) {
                    land = j->land_skel;
                    fwhy = touch::to_string(j->why);
                    if (j->in == touch::In::Held) fwhy = "held";
                }
            }
            S.jo_rate.every = kJobEvery;
            S.jo_rate.min_gap = kJobGap;
            ++S.jo_rate.n;
            const bool sample = S.jobs % kJobEvery == 1 || (changed && S.jo_rate.change_ok());
            if (sample) {
                std::string imgs;
                for (uint32_t i = 0; i < S.jo.n && i < 16; ++i) {
                    char b[96];
                    std::snprintf(b, sizeof b, ":%u:%u:", S.jo.ord[i], S.jo.layout[i]);
                    imgs += " img=" + S.jo.sig[i] + b + (S.jo.fs[i] >= 0 ? std::to_string(S.jo.fs[i]) : "-") + ":" +
                            (S.jo.fc[i] >= 0 ? std::to_string(S.jo.fc[i]) : "-") + ":" + (S.jo.kind[i] ? S.jo.kind[i] : "-");
                }
                WDB_LOG_INFO("AFR_DEP_JOBPOS dev=D%u frame=%llu job=%llu to=%c submits=%zu flush_at=%u flush_cb=- flush_why=%s%s blind_cbs_before=%u images=%u",
                             dev_no(md), u(S.jo.frame), u(S.jo.seq), S.jo.to ? 'b' : 'a', sk.submits(), land, fwhy, imgs.c_str(), S.jo.blind_before, S.jo.n);
            }
        }
        // XQ
        if (S.frames % kXqEvery == 0) {
            for (const SkelSt::XR& x : S.xq)
                WDB_LOG_INFO("AFR_DEP_XQ dev=D%u frame=%llu queue=0x%llx at_main_submit=%u may_touch=%s why=%s wait_us=%llu main_submits=%zu", dev_no(md), u(frame),
                             u(reinterpret_cast<uintptr_t>(x.q)), x.at_main, x.may < 0 ? "-" : x.may ? "1" : "0", x.why, u(x.wait_us), sk.submits());
            if (S.xq_dropped) WDB_LOG_INFO("AFR_DEP_XQ dev=D%u frame=%llu state=dropped dropped=%llu", dev_no(md), u(frame), u(S.xq_dropped));
        }
        S.xq.clear();
        S.xq_dropped = 0;
        // The next frame.
        for (SkelSt::Q& x : S.qs) {
            x.s.clear();
            x.t_us.clear();
        }
        S.seen.clear();
        S.frame_work = 0;
        S.frame_t0 = mono_ns();
        S.main_q = queue;
        ++S.frames;
        d.skel_main_n.store(0, std::memory_order_relaxed);
    });
}

void skel_job_start(MDev& md, Dev& d, const void* job, const void* queue, uint64_t frame, uint64_t seq, uint32_t to, Img* const* imgs, uint32_t n) {
    (void)md;
    guard_void("dsync::skel_job_start", [&] {
        std::lock_guard<std::mutex> sl(d.skel_mu);
        SkelSt::JO& jo = d.sk->jo;
        jo = SkelSt::JO{};
        jo.on = true;
        jo.job = job;
        jo.q = queue;
        jo.frame = frame;
        jo.seq = seq;
        jo.to = to;
        jo.n = std::min<uint32_t>(n, 64);
        std::shared_lock<std::shared_mutex> gl(g_mu);
        for (uint32_t i = 0; i < jo.n; ++i) {
            jo.img[i] = imgs[i]->w;
            jo.sig[i] = imgs[i]->sig;
            jo.ord[i] = imgs[i]->ord;
            jo.layout[i] = imgs[i]->layout;
            jo.fs[i] = jo.fc[i] = -1;
        }
        ++d.sk->jobs;
    });
}

void skel_forget(MDev& md, Dev& d, const void* w, const std::string& sig, uint32_t ord) {
    std::lock_guard<std::mutex> sl(d.skel_mu);
    auto it = d.sk->fw.find(w);
    if (it != d.sk->fw.end()) {
        firstw_line(md, it->second, sig, ord);
        d.sk->fw.erase(it);
    }
    d.sk->pw.erase(w);
    // PAIR: the first image of a reported signature to go prints that signature's last evaluation again, as why=destroy.
    auto p = d.sk->pair_state.find(sig);
    if (p != d.sk->pair_state.end() && !p->second.destroyed && !p->second.tail.empty()) {
        p->second.destroyed = true;
        const size_t bar = p->second.tail.find('|');
        WDB_LOG_INFO("AFR_DEP_PAIR dev=D%u sig=%s %s why=destroy %s", dev_no(md), sig.c_str(), p->second.tail.substr(0, bar).c_str(),
                     p->second.tail.substr(bar + 1).c_str());
    }
}

void skel_destroy(MDev& md, Dev& d) {
    guard_void("dsync::skel_destroy", [&] {
        std::lock_guard<std::mutex> sl(d.skel_mu);
        SkelSt& S = *d.sk;
        for (uint8_t o = 0; o < 2; ++o)
            if (S.have_last[o]) skel_line(md, S, S.last[o], "destroy", o, S.main_q);
        std::shared_lock<std::shared_mutex> gl(g_mu);
        pair_lines(md, S, true);
        for (auto& kv : S.fw) {
            auto it = g_img.find(kv.first);
            if (it != g_img.end()) firstw_line(md, kv.second, it->second->sig, it->second->ord);
        }
        S.fw.clear();
    });
}
}  // namespace

// ---- ruling 68.10: a submit on another queue than the latest same-card copy of a device it runs on ------------------------
void pairs_before_submit(MDev& md, VkQueue queue, VkQueue qb, uint8_t full) {
    Dev* d = md.afr ? md.afr->dsync : nullptr;
    if (!d || !d->pair_live.load(std::memory_order_acquire)) return;
    guard_void("dsync::pairs_before_submit", [&] {
        const VkQueue sq[2] = {queue, qb};
        for (uint32_t dev = 0; dev < 2; ++dev) {
            if (!(full >> dev & 1u)) continue;
            VkFence f;
            {
                std::lock_guard<std::mutex> lk(d->pair_mu);
                if (!d->ppending[dev] || sq[dev] == d->pq[dev]) continue;  // nothing in flight, or queue order covers it
                f = d->pfence[dev];
            }
            if (dev == 1 && !md.b_usable()) continue;
            const uint64_t t0 = mono_ns();
            const VkResult r = wait_fence(md, dev, f, true);
            d->pair_xq.fetch_add(1, std::memory_order_relaxed);
            d->pair_xq_ns.fetch_add(mono_ns() - t0, std::memory_order_relaxed);
            std::lock_guard<std::mutex> lk(d->pair_mu);
            if (r == VK_SUCCESS && d->pfence[dev] == f) d->ppending[dev] = false;
        }
    });
}

// ---- ruling 57: the submit hook, the idle calls, teardown --------------------------------------------------------------
bool before_submit(MDev& md, VkQueue queue, VkQueue qb, uint8_t full, int kind, uint32_t n, const void* subs, int round) {
    Dev* d = md.afr ? md.afr->dsync : nullptr;
    if (!d || !d->any_job.load(std::memory_order_acquire)) return false;
    guard_void("dsync::touch_submit", [&] {
        touch_submit(md, *d, queue, qb, kind, n, subs);  // ruling 67 (a no-op unless a copy-in is held)
        if (round == 0) d->fsub.fetch_add(1, std::memory_order_relaxed);
    });
    bool waited = false;
    guard_void("dsync::before_submit", [&] {
        const uint64_t now = mono_ns();
        uint64_t wait_seq = 0;
        std::unique_lock<std::mutex> lk(d->job_mu);
        for (uint32_t k = 0; k < d->ring.n; ++k) {
            if (!d->ring.busy[k]) continue;
            Dev::Job& j = d->jobs[k];
            const VkQueue sq[2] = {queue, qb};
            bool w = false;
            for (uint32_t dev : {j.from, j.to})
                w = w || overlap::must_wait(true, reinterpret_cast<uint64_t>(j.q[dev]), reinterpret_cast<uint64_t>(sq[dev]));
            if (w) wait_seq = std::max(wait_seq, j.seq + 1);
            // The application's first submit on the reader's queue before the value was signalled (AFR_DEP_SYNC ahead_us), counted
            // only when the reader's half runs the application's recording (review F9).
            if (!j.signalled_flag && overlap::counts_ahead(full, j.to, reinterpret_cast<uint64_t>(j.q[j.to]), reinterpret_cast<uint64_t>(sq[j.to])) &&
                !j.t_first_sub.load(std::memory_order_relaxed))
                j.t_first_sub.store(now, std::memory_order_relaxed);
        }
        if (!wait_seq || d->done_seq >= wait_seq) return;
        d->ov_xq.fetch_add(1, std::memory_order_relaxed);
        const btrace::WaitMark wm("dsync_second_queue", reinterpret_cast<uint64_t>(queue));  // WDB_B_TRACE
        // Review R2: a copy-in that becomes held while this waits (the present takes the ring entry first and publishes the held
        // copy-in at its end) is flushed from here: the job this waits for cannot resolve without it.
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::nanoseconds(d->ring.n * job_bound_ns(md));
        (void)touch::wait_second_queue(
            lk, d->job_cv, deadline, [&] { return d->done_seq >= wait_seq; }, [&] { return d->held.load(std::memory_order_acquire) != nullptr; },
            [&] { return flush_held(md, *d, touch::Why::SecondQueue); });
        d->ov_xq_ns.fetch_add(mono_ns() - now, std::memory_order_relaxed);
        waited = true;
    });
    return waited;
}

void report_on(MDev& md) {
    Dev* d = dev_of(md);
    if (!d || d->sk) return;
    d->sk = std::make_unique<SkelSt>();  // before the application's first submit (device creation)
    d->sk->frame_t0 = mono_ns();
    md.dsync_lines = true;
}

void skel_submit(MDev& md, VkQueue queue, int kind, uint32_t n, const void* subs, uint64_t wait_ns) {
    Dev* d = dev_of(md);
    if (!d || !d->sk || !md.dep) return;
    guard_void("dsync::skel_submit", [&] { skel_submit_impl(md, *d, queue, kind, n, subs, wait_ns); });
}

void image_sig_note(MDev& md, Wrapped* w, const ImageDecision& dec) {
    if (!w || !md.dsync_lines) return;
    std::lock_guard<std::mutex> lk(g_sig_mu);
    g_sig[w] = {dec.sig, dec.ord};
}
void image_sig_forget(MDev& md, Wrapped* w) {
    (void)md;
    std::lock_guard<std::mutex> lk(g_sig_mu);
    g_sig.erase(w);
}

void drain(MDev& md) {
    Dev* d = md.afr ? md.afr->dsync : nullptr;
    if (!d) return;
    guard_void("dsync::drain", [&] { (void)drain_jobs(md, *d); });
}

uint32_t jobs_in_flight(MDev& md) {
    Dev* d = md.afr ? md.afr->dsync : nullptr;
    if (!d) return 0;
    uint32_t n = 0;
    if (d->any_job.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> lk(d->job_mu);
        for (uint32_t k = 0; k < d->ring.n; ++k) n += d->ring.busy[k] ? 1u : 0u;
    }
    // Review 4 P4: a same-card pair copy (ruling 68.10) still pending on a device counts too (B's may run behind B's work). Its
    // fence is looked at without waiting; one seen signalled is no longer pending.
    if (d->pair_live.load(std::memory_order_acquire)) {
        for (uint32_t dev = 0; dev < 2; ++dev) {
            VkFence f;
            {
                std::lock_guard<std::mutex> lk(d->pair_mu);
                if (!d->ppending[dev]) continue;
                f = d->pfence[dev];
            }
            if (dev == 1 && !md.b_usable()) continue;  // a B out of use is abandoned with its queue
            VkResult r;
            if (dev == 1) {
                BSanctioned bs;
                r = dtab(&md, 1)->GetFenceStatus(md.dev[1], f);
            } else {
                r = md.tab[0]->GetFenceStatus(md.dev[0], f);
            }
            std::lock_guard<std::mutex> lk(d->pair_mu);
            if (r == VK_SUCCESS && d->pfence[dev] == f) d->ppending[dev] = false;
            else if (r != VK_SUCCESS) ++n;
        }
    }
    return n;
}

void quiesce(MDev& md) {
    Dev* d = md.afr ? md.afr->dsync : nullptr;
    if (!d) return;
    guard_void("dsync::quiesce", [&] {
        (void)drain_jobs(md, *d);
        {
            std::lock_guard<std::mutex> lk(d->job_mu);
            d->stop = true;
        }
        d->job_cv.notify_all();
        if (d->helper.joinable()) d->helper.join();  // every step of a job is bounded: the helper leaves
        emit_pending_lines(*d);                        // review R7
        if (md.afr)  // review F4: a turn-off the helper found after the last present
            if (const uint8_t p = md.afr->off_pending.exchange(0, std::memory_order_acq_rel)) turn_off(md, static_cast<OffReason>(p));
    });
}

}  // namespace afr::dsync
}  // namespace wdb::mirror
