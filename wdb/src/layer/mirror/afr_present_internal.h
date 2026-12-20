// AFR: the structures shared by afr_present.cpp (proxies, stage slots, ring entries, the Stage 2a handover and the
// application side of the deferred present) and afr_present_thread.cpp (the present thread). Not for other files: their
// interface is afr.h. Design: docs/AFR.md section 6 (Stage 2a), docs/stage2b/P1-present-thread.md (Stage 2b).
#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <vector>

#include <vulkan/vulkan.h>
#include <vulkan/utility/vk_dispatch_table.h>

#include "layer/mirror/afr.h"
#include "layer/mirror/afr_present_logic.h"
#include "layer/mirror/afr_present_queue.h"
#include "layer/mirror/state.h"
#include "layer/mirror/xfer.h"

namespace wdb::mirror::afr {

struct Staging {
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    uint8_t* map = nullptr;
    bool coherent = true;
};

// One deferred present's layer objects (P1 section 2.5, critique 1): its own command pools on A and B, so that the
// application thread (claim, forward submit, copy-out) and the present thread (copy-in) never share a pool; the entry's
// state says which thread owns it. Free -[app claim]-> Claimed -[app enqueue]-> Queued -[thread after present]-> InFlightA
// -[next claimer sees the fences signalled]-> Free. Queued -[B fence not seen signalled]-> Parked (terminal: its B objects
// go with B; its A objects are destroyed at device destroy). A claim that fails before enqueue returns it to Free.
struct RingEntry {
    enum State : uint8_t { Free, Claimed, Queued, InFlightA, Parked };
    State state = Free;            // under HandoverDev::mu
    uint64_t gen = 0;              // claims so far (a stage slot remembers the entry and gen of the copy-in that read it)
    bool made = false;
    VkCommandPool a_pool = VK_NULL_HANDLE;
    VkCommandBuffer a_in = VK_NULL_HANDLE;      // present thread: copy-in / stale barriers
    VkCommandBuffer a_verify = VK_NULL_HANDLE;  // application thread: A's image -> SV (WDB_AFR_VERIFY)
    VkFence a_fence = VK_NULL_HANDLE;           // the present thread's A submit; created signalled
    VkFence a_ffence = VK_NULL_HANDLE;          // the forward submit; created signalled
    bool a_fence_idle = true;                   // signalled, or reset and never submitted (never waited for)
    bool a_ffence_idle = true;
    VkSemaphore fwd = VK_NULL_HANDLE;           // A binary: forward submit -> the present thread's A submit
    VkCommandPool b_pool = VK_NULL_HANDLE;
    VkCommandBuffer b_out = VK_NULL_HANDLE;     // application thread: proxy -> SB
    VkFence b_fence = VK_NULL_HANDLE;           // created unsignalled
    bool b_signalled = false;                   // seen signalled: reset before the next copy-out
    VkQueryPool b_ts = VK_NULL_HANDLE;          // B: two timestamps around the copy-out (AFR.md 12.9); null when B's family has none
    uint32_t b_ts_bits = 0;                     // ... B's family's timestampValidBits
    bool b_ts_written = false;                  // the copy-out recorded them
    // P9: the present thread's command buffer on the layer's own queue (MDev::own) when its family is not the entry's; made
    // with the entry. Same family (the bench's stand-in): a_in serves.
    VkCommandPool o_pool = VK_NULL_HANDLE;
    VkCommandBuffer o_in = VK_NULL_HANDLE;
};

// Per queue family on one device. The Stage 2a command buffers are re-recorded for every handover (a few commands); the
// A fence covers both A command buffers, SA and the image semaphores of the last copy-in on this family.
struct Slot {
    uint32_t family = UINT32_MAX;
    VkCommandPool a_pool = VK_NULL_HANDLE;
    VkCommandBuffer a_in = VK_NULL_HANDLE;      // copy-in: SA -> swapchain image
    VkCommandBuffer a_verify = VK_NULL_HANDLE;  // WDB_AFR_VERIFY: swapchain image -> SV
    VkFence a_fence = VK_NULL_HANDLE;           // created signalled
    bool a_dead = false;                        // reset and never submitted: nothing on A uses it, it never signals
    bool a_busy = false;                        // submitted and not seen signalled: SA, SV and the semaphores may be in use
    uint64_t a_seq = 0;                         // Stage 2a submits with a_fence so far (each waited for the previous one)
    VkCommandPool b_pool = VK_NULL_HANDLE;
    VkCommandBuffer b_out = VK_NULL_HANDLE;     // copy-out: proxy -> SB
    RingEntry ring[kRing];                      // the deferred path's entries, made on first claim
    uint32_t ring_next = 0;
    // Ruling 28 (stale_present): a frame whose render work A skipped, presented on this family without a handover. Made on
    // first use; the fence covers the command buffer and the image semaphores it signalled.
    VkCommandBuffer a_stale = VK_NULL_HANDLE;
    VkFence s_fence = VK_NULL_HANDLE;           // created signalled
    bool s_idle = true;                         // signalled, or reset and never submitted
};

// A stage slot: one frame in flight (P1 section 2.4). Its bytes travel through slot k of the swapchain's transport channel
// (AfrSwap::ch, stage k <-> slot k; P2-transport.port.md); SV is A's verify buffer (not a transfer). owner != 0 while a record
// holds it (critique 3: a slot is never shared); after the copy-in the GPU may still read the slot until `last`'s a_fence
// signals.
struct Stage {
    Staging sv;                  // A (verify)
    uint64_t owner = 0;          // under HandoverDev::mu
    RingEntry* last = nullptr;   // the entry whose a_fence covers the last copy-in from SA
    uint64_t last_gen = 0;
    Slot* last_2a = nullptr;     // stage 0: the family Slot whose a_fence covers Stage 2a's last copy-in from it
    uint64_t last_2a_seq = 0;    // ... its a_seq then
};

struct AfrSwap {
    std::mutex mu;  // make_proxies (two threads may ask for the images at once)
    uint64_t app = 0;                      // the application's swapchain handle (the wrapper): names it in logs, FIFO key
    VkSwapchainKHR real = VK_NULL_HANDLE;  // A's swapchain
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkExtent2D extent{};
    uint32_t layers = 1;
    VkImageUsageFlags usage = 0;           // A's swapchain usage (the layer's additions included)
    VkImageUsageFlags usage_added = 0;     // what edit_swapchain_ci added
    VkSwapchainCreateFlagsKHR flags = 0;
    VkCompositeAlphaFlagBitsKHR composite = VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;  // ruling 58: OPAQUE lets packing leave alpha out
    VkSharingMode sharing = VK_SHARING_MODE_EXCLUSIVE;  // the swapchain's; the proxies get the same (B's families are A's)
    std::vector<uint32_t> families;        // CONCURRENT: the swapchain's queue families
    std::vector<VkFormat> view_formats;    // VkImageFormatListCreateInfo of a MUTABLE_FORMAT swapchain
    uint32_t texel = 0;
    VkDeviceSize bytes = 0;                // one image, every layer, tightly packed
    bool tried = false, released = false, counted = false;
    // Published last by make_proxies (release) after everything it guards (proxies, stages, semaphores, the channel), read with
    // acquire by every path that then uses them: a present on one thread may race the first vkGetSwapchainImagesKHR on another
    // (sanitizer-findings.md section 5).
    std::atomic<bool> made{false};
    HandoverDev* ho = nullptr;
    std::vector<VkImage> a_img;            // A's swapchain images (real handles)
    std::vector<VkImage> proxy;            // B
    std::vector<VkDeviceMemory> proxy_mem; // B
    std::vector<VkSemaphore> sem;          // A, per image: signalled by the layer's last A submit, waited for by the present
    // Stage 2b (P1 sections 1.7, 2.4)
    uint32_t depth = 0, min_app = 0, min_set = 0;
    DepthReason depth_why = DepthReason::AfrOff;
    std::mutex sc_mu;                      // A's swapchain: the present thread's present against the application's acquire
    Report report;                         // under PresentThread's queue mutex
    uint64_t pending_frame = 0;            // ... the frame whose real present produced report.pending
    bool overflow_warned = false;          // AFR_PRESENT depth_overflow logged once (application thread, external sync)
    std::atomic<uint32_t> queued{0};       // records holding it: written under the queue mutex, read lock-free
    Stage stage[kMaxDepth + 1];            // stage[0] is Stage 2a's
    uint32_t nstage = 0, stage_next = 0;
    xfer::Channel* ch = nullptr;           // the transport: B to A, nstage slots (made with the proxies, destroyed by release_swap)
    // P9 (DECISIONS 22): A's swapchain was made usable from the layer's own queue (its family presents to the surface, the
    // sharing edit holds). `sharing` / `families` above stay the application's (the proxies and the app-queue checks use them).
    bool own_ok = false;
    const char* own_edit = "none";         // afr_own_queue.h Sharing::edit
    const char* own_why = "-";             // ok | surface_unsupported | too_many_families | - (no own queue)
};

struct HandoverDev {
    std::mutex mu;  // the Stage 2a handover, slot / ring-entry creation, ring and stage ownership, live, graveyard, destruction
    VkPhysicalDeviceMemoryProperties mem_a{};  // A's real memory properties (not the view the budget may scale)
    VkFence b_fence = VK_NULL_HANDLE;
    bool b_fence_lost = false;  // a copy-out that was not seen finished: never reset or reused; destroyed at teardown (after B's drain)
    std::deque<Slot> slots;     // a deque: records point at slots and ring entries
    std::vector<VkSemaphore> graveyard;  // A semaphores a present may still wait for
    std::vector<AfrSwap*> live;          // swapchains with proxies (destroyed with the device if the application leaks them)
};

// One deferred application present (P1 section 2.3). Written by the enqueuing application thread before the push (under
// the queue mutex), then only by the present thread until it is popped.
struct PresentRecord {
    uint64_t seq = 0, frame = 0;
    uint8_t owner = 0;                          // the frame's routed owner
    RecKind kind = RecKind::A;
    const char* stale_reason = nullptr;         // b_out_of_use, handover_timeout, b_error, transport, copy_out, overflow
    VkQueue queue = VK_NULL_HANDLE;
    QueueEntry qe{};
    Slot* slot = nullptr;
    RingEntry* ring = nullptr;
    uint32_t n = 0;
    VkSwapchainKHR sc[kMaxHand] = {};           // A's real handles
    uint32_t idx[kMaxHand] = {};
    VkResult res[kMaxHand] = {};
    AfrSwap* as[kMaxHand] = {};
    uint64_t key[kMaxHand] = {};
    uint8_t handed[kMaxHand] = {};
    uint8_t stage[kMaxHand] = {};
    bool has_regions = false;
    VkPresentRegionsKHR regions{};
    VkPresentRegionKHR reg[kMaxHand] = {};
    VkRectLayerKHR rect[kMaxRects] = {};
    bool verify = false;
    bool b_submitted = false;                   // the copy-out went to B with b_fence
    VkResult reported = VK_SUCCESS;             // what the application's call returned
    uint64_t t_call_ns = 0, t_enq_ns = 0, t_ready_ns = 0;
    uint64_t t_kick_ns = 0;                     // the pacer's kick for this frame (afr::pace_boundary)
    uint64_t t_app_start_ns = 0, t_app_acq_ns = 0;  // ruling 59: the application's start and first acquire (screen_rt::app_times)
    uint32_t queued_at_enq = 0;
    bool settled = false;                       // the present thread gave back its stage slots and ring entry
    bool app_blocked = false;                   // D3: the application waited for headroom or in an acquire before this present
    // P8 (DECISIONS 25). t_start / gate_ns from the application side; the rest written and read by the present thread only.
    uint64_t t_start_ns = 0, gate_ns = 0;       // the gated return that started this frame, and its delay
    uint64_t t_head_ns = 0;                     // the present thread took the record
    uint64_t t_done_ns = 0;                     // the owner's work (B copy-out / A forward submit) first seen complete
    bool done_exact = false;                    // ... and an earlier look had found it unsignalled (within one poll period)
    bool polled_unsignalled = false;            // a poll of a queued record found its fence unsignalled
    uint64_t t_xfer_start_ns = 0, t_xfer_done_ns = 0;  // the host step on the present thread
    uint64_t t_wait_end_ns = 0;                 // B's fence seen signalled (AFR.md 12.9)
    uint64_t b_copyout_ns = 0;                  // B's copy-out on B's GPU (timestamps), valid when b_ts_ok
    bool b_ts_ok = false;
    uint64_t diag_at_enq_ns = 0;                // diag_clock(pt) at the enqueue: the diagnostics the record queued behind are left out
    bool own = false;                           // P9: the copy-in and the real present go to MDev::own (ruling 23's order)
};

using RecordQueue = PresentQueue<PresentRecord, kMaxRecords>;

// The device's present thread (afr_present_thread.cpp). Heap-allocated; freed at device_free once it exited, leaked when it
// did not stop (abandoned, P1 section 4).
struct PresentThread {
    explicit PresentThread(MDev* m) : md(m), q(&mono_ns) {}
    MDev* md;
    RecordQueue q;
    enum class Head : uint8_t { Idle, WaitB, Copy, Pace, PresentA };
    std::atomic<uint8_t> head{0};
    std::atomic<uint64_t> head_since_ns{0};
    DiagClock diag;  // pre-mortem 5: the thread's time in diagnostics (written by the present thread only)
    std::atomic<bool> stop_hard{false};     // device destroy past the bound: stop waiting for B
    std::atomic<bool> abandoned{false};     // device destroy gave up on the thread: touch nothing after an A call returns
    std::atomic<uint32_t> draining{0};      // drains in progress: a pacing hold ends at once (P7, the flush rule)
    std::atomic<uint64_t> bwatch[kBWatchSlots] = {};
    uint64_t tripped[kBWatchSlots] = {};    // watchdog_scan's memory, under wd_mu
    std::mutex wd_mu;
    // P8 / D2: released records whose A submit (copy-in, stale barrier, or the bare wait on fwd) is not yet seen complete. The
    // present thread's own: it alone resets and resubmits an entry's a_fence, so a signalled status is this frame's.
    struct Post {
        RingEntry* e = nullptr;
        uint64_t frame = 0;
    };
    static constexpr uint32_t kPosts = kRing;
    Post post[kPosts] = {};
    uint32_t nposts = 0;
};
const char* to_string(PresentThread::Head h);

// ---- afr_present.cpp: helpers the present thread uses ------------------------------------------------------------
// What the host step does with B's frame bytes (the transport's HostHook), in Stage 2a's order: the DEBUG pixels, the
// WDB_AFR_VERIFY compare, then the WDB_TEST_AFR_MARK stamp. On the shared rungs there is one copy of the bytes, so the
// readers must see them before the mark writes into them (P2-transport.port.md section 3).
struct HandoverHook {
    MDev* md = nullptr;
    AfrSwap* s = nullptr;
    uint32_t k = 0, idx = 0;
    uint64_t frame = 0;
    bool debug = false, verify = false;  // verify: A's copy into SV of stage k is known finished
    char px0[9] = {'-', 0}, pxc[9] = {'-', 0};
    bool uniform = false;
    PresentThread* pt = nullptr;  // deferred path: the diagnostics are also marked on the thread's diag clock
    uint64_t diag_ns = 0;  // time spent in the DEBUG scan and the verify compare (left out of the reported handover figures)
};
// The transport (P1 section 7) over the swapchain's xfer channel (P2: dmabuf, hostptr or memcpy, chosen at device creation).
// `family`: A's queue family of the present queue (record_out maps it to B's own family, b_family_of: the same index except under a
// chaos pair, docs/CHAOS_EXEC.md 3.6.6). record_out / record_in false:
// misuse of the slot (nothing recorded); the caller fails the handover. transport_b_to_a false: the bytes are not
// trustworthy (a non-coherent B view with B out of use) or the host step failed.
const char* transport_make_stages(MDev& md, AfrSwap& s, uint32_t nstage, VkResult* r);
bool transport_record_out(MDev& md, const VkuDeviceDispatchTable& tb, VkCommandBuffer cb, uint32_t family, AfrSwap& s, uint32_t img, uint32_t k);
bool transport_b_to_a(MDev& md, AfrSwap& s, uint32_t k, bool b_usable, HandoverHook* hook, uint64_t* copy_ns);
bool transport_record_in(MDev& md, const VkuDeviceDispatchTable& ta, VkCommandBuffer cb, uint32_t family, AfrSwap& s, uint32_t img, uint32_t k);
const uint8_t* transport_b_bytes(AfrSwap& s, uint32_t k);
// A copy-out that B may still be running and will never be waited for (B is out of use by then): slot k is lost for good,
// its B side freed only through b_release (xfer::abort_slot kBusyB).
void transport_abort_b(AfrSwap& s, uint32_t k);

// old_layout -> PRESENT_SRC_KHR on each layer of A's image: a dropped frame is shown with its contents as they are (P1.f).
// exec=both: A ran the application's frame, which leaves the image in PRESENT_SRC_KHR; a transition from UNDEFINED would let
// the driver discard it (compression metadata). exec=owner: A's image layout is not known (B ran the frame): UNDEFINED.
void cmd_stale_barrier(const VkuDeviceDispatchTable& t, VkCommandBuffer cb, VkImage img, uint32_t layers, VkImageLayout old_layout);
// A's image -> SV of stage k (WDB_AFR_VERIFY), as Stage 2a's verify copy.
void cmd_verify_copy(const VkuDeviceDispatchTable& t, VkCommandBuffer cb, AfrSwap& s, uint32_t img, uint32_t k);
// DEBUG px0 / pxc / uniform of B's frame bytes `p` (the AFR_FRAME fields).
void frame_pixels(const AfrSwap& s, const uint8_t* p, char px0[9], char pxc[9], bool* uniform);
// Compares SV of stage k with B's frame bytes `b` (WDB_AFR_VERIFY): AFR_VERIFY line and counters.
void verify_compare(MDev& md, AfrSwap& s, uint32_t k, uint8_t* b, uint64_t frame, uint32_t idx);
// Waits (bounded) for A fences of the layer's.
VkResult wait_a(MDev& md, uint32_t n, const VkFence* f, uint64_t limit_ns);
// After the present thread's A submit (or a record that never used them): the stage slots of `rec` are free for the next
// claimer, which waits for rec.ring's a_fence when the copy-in may still read SA. Caller holds nothing.
void release_stages(PresentRecord& rec, bool copied_in);
// After the record was presented: its ring entry goes InFlightA (or Parked when `park`).
void release_ring(PresentRecord& rec, bool park);
// A present error after which the semaphores the present waited for may stay signalled: retire and replace them (the HUD's
// after_present rule). `waited_fwd`: the present waited for the entry's forward semaphore (it is never reused then).
void retire_after_present(MDev& md, PresentRecord& rec, const VkPresentInfoKHR* pi, const VkPresentInfoKHR* used, VkResult r, bool waited_fwd);

// Ring entries and stage slots for the deferred path (application thread). The device's HandoverDev (null: no swapchain
// has proxies); the Slot of `family` (made on first use); claim_ring: a Free / done entry, now Claimed (null: *step says why);
// unclaim_ring: back to Free before anything was submitted with it; claim_stage: a stage slot no record holds, owned by `token`
// (false: none free, or the wait for its last copy-in failed: *r).
HandoverDev* handover_dev(MDev& md);
Slot* present_slot(MDev& md, HandoverDev& ho, uint32_t family, const char** step, VkResult* r);
RingEntry* claim_ring(MDev& md, HandoverDev& ho, Slot& sl, const char** step, VkResult* r);
void unclaim_ring(HandoverDev& ho, RingEntry& e);
bool claim_stage(MDev& md, HandoverDev& ho, AfrSwap& s, uint64_t token, uint32_t* k, VkResult* r);

// ---- afr_present_thread.cpp: what the application side uses ----------------------------------------------------------
// Starts the device's present thread once (idempotent). False when it could not (every swapchain then behaves as depth 0).
bool present_thread_start(MDev& md);
// The swapchain's AFR state from its wrapper, or null.
AfrSwap* afr_swap(const Wrapped* w);

}  // namespace wdb::mirror::afr
