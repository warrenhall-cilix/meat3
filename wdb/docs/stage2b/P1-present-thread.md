# P1 build spec: the A-queue mutex and the deferred present (ARCH D1, D2)

Package P1 of Stage 2b. It replaces Stage 2a's blocking handover inside `hw_vkQueuePresentKHR` with a deferred present
served by one layer thread per device, and gives every A queue a layer mutex. It is written against the green Stage 2a
snapshot (`wdb/src/layer/mirror/afr*.{h,cpp}`, `sync.cpp`, `device.cpp`, `entry.cpp`). Function names are exact;
line numbers are not given because the snapshot is being edited by reviewers.

Terms: A = device 0 (the application's), B = device 1 (the layer's). "Record" = one deferred application present.
"Present thread" = the per-device layer thread `wdb-present`. `limit` = `md.wait_limit_ns` (`WDB_WAIT_LIMIT_MS`,
default 20 s). `lag` = `md.b_lag_ns`. Invariants: DESIGN.md 1-22, AFR.md F1-F9, ARCH F10-F14, and the new P1-1 ... P1-9
in section 12.

---

## 0. Decisions taken here (where ARCH left a choice)

| # | Decision | Reason |
|---|---|---|
| P1.a | Deferral runs only when the swapchain's depth is > 0. `WDB_AFR_DEPTH` default is **2 under `exec=owner`, 0 under `exec=both`**. Depth 0 is the Stage 2a code path, unchanged. | F14 requires `exec=both` to behave as Stage 2a; an explicit `WDB_AFR_DEPTH=2` still lets the bench run the deferred path under `exec=both` + verify (the pixel oracle). |
| P1.b | The present thread is started at the first swapchain that gets proxies with depth > 0, and runs until device destroy. No thread otherwise. | Mirror mode and `exec=both` have no thread (F14); one thread per device keeps device-wide FIFO order (F12). |
| P1.c | The A-side consume of a B-owned (or queued) present is a submit that **waits for the application's semaphores and signals a layer semaphore** (`fwd`), not a wait-only submit. The copy-in or the real present waits for `fwd`. | A semaphore wait only orders work in its own batch; a later copy-in / present would not be ordered after the application's work on another queue (Objection O3). This is exactly what Mesa's WSI does at a present. |
| P1.d | The deferred present returns, per swapchain, the **worst real result not yet reported, else the last real result** (initially `VK_SUCCESS`). Errors that end the swapchain (`OUT_OF_DATE`, `SURFACE_LOST`, `FULL_SCREEN_EXCLUSIVE_MODE_LOST`) are also returned by the next acquire without calling A. | Matches the driver's own sticky behaviour and never loses a transient `SUBOPTIMAL`. |
| P1.e | `minImageCount` is raised by the depth; when the surface caps it, the swapchain's depth is what fits (2, 1 or 0). Shared present modes get depth 0. | ARCH D2. |
| P1.f | A record that cannot be shown (B failed, B timed out, transport failure) is **always** presented, with A's image put in `PRESENT_SRC_KHR` and its contents as they are ("stale"). It is never silently discarded, except at device destroy when the present thread is stuck in A. | Whether the application would deadlock on image count cannot be decided by the layer (Objection O2); stranding an acquired image can hang an infinite acquire, a stale frame cannot. |
| P1.g | Acquire on a swapchain with queued records polls A with timeout 0 under the swapchain mutex and waits for releases between polls; with nothing queued it calls A once with the application's timeout. | `pSwapchains[]` of a present and the swapchain of an acquire are externally synchronised (Objection O6); a blocking acquire must not hold a lock the present thread needs. |
| P1.h | The lavapipe binary-wait hazard is bounded by a **B-submit watchdog** on the present thread (section 9), not by moving B submits off the application thread. | The present thread never submits on B and never takes `bq_mutex`, so it can always declare B failed; `b_fail` sets the stall gadget's event, which is what unblocks lavapipe. Moving B submits to a helper costs a thread hop per present and does not help the application's own B halves, which block the same way. |
| P1.i | `bq_mutex` becomes a `std::timed_mutex`; in afr mode every taker is bounded; the idle probe uses `try_lock`. Mirror mode keeps `lock()`. | A thread stuck inside Mesa holds `bq_mutex`; the idle probe's "never blocks" contract is otherwise broken (b_defer would hang every destroy). |
| P1.j | `aq_mutex` exists only in afr mode (a per-queue `std::mutex` owned by the MDev); in mirror mode `QueueEntry::aq == nullptr` and every guard is a no-op. | F14 trivially, and no cost in mirror mode. |
| P1.k | Every present that cannot be deferred (unknown `pNext`, a swapchain with depth 0, more than `kMaxHand` swapchains) first drains the records of its swapchains and then takes the Stage 2a path. | Keeps F12 without a second ordering mechanism. |
| P1.l | Pacing (D7) is a hook called by the present thread; P1 ships a stub that releases at once. | D7 is its own package. |

---

## 1. Behaviour

### 1.1 Which path a present takes

`hw_vkQueuePresentKHR` (sync.cpp), after the existing unwrap and `reap_consumes`:

```
if md.afr == null                     -> mirror path, unchanged (byte for byte)
if md.afr->a_lost                     -> return VK_ERROR_DEVICE_LOST (no A call)
owner = afr::begin_present(md)        // unchanged: health re-check, AFR_OFF, owner
plan  = afr::plan_present(...)        // pure, afr_present_logic.h, section 6.1
switch plan:
  Stage2a          : Stage 2a code under aq(queue): handover if owner==1, HUD, A present, after_present; then the
                     B consume loop; end_present.                                   (no present thread, or depth 0)
  Inline           : as Stage2a with owner==0 (no handover) and the result merged with the swapchains' reports.
  DrainThenStage2a : afr::drain(md, swapchains of this present, "blocking_present"); then Stage2a.
  DeferB / DeferA  : afr::defer_present(...) (section 1.3); end_present(md, kind==B ? 1 : 0).
stats_tick(md, false)
```

`plan_present` (inputs: deferral available = present thread alive and not stopping; `owner`; `md.b_usable()`;
`qe.b != null`; `pnext_ok`; per swapchain `{has AfrSwap, made (proxies), depth, queued}`):

1. Deferral not available -> `Stage2a`.
2. `n > kMaxHand` (8), or `!pnext_ok`, or any swapchain with `made && depth == 0` -> `DrainThenStage2a` if any of its
   swapchains has `queued > 0`, else `Stage2a`.
3. `owner == 0` (or no swapchain is `made`, or `!b_usable`, or `qe.b == null`) and every `queued == 0` -> `Inline`.
4. `owner == 1` and at least one swapchain `made` and `b_usable` and `qe.b` and no swapchain's report is
   `OUT_OF_DATE`/`SURFACE_LOST`/`FSE_LOST` -> `DeferB`.
5. Otherwise -> `DeferA` (an A frame queued behind earlier records, or a B frame that cannot be handed over: counted in
   `owner_forced_a` as today).

`pnext_ok`: walk the application's `VkPresentInfoKHR::pNext` (the unwrapped copy `a`). `VkPresentRegionsKHR` is copied
into the record (dropped when its total rectangle count exceeds `kMaxRects` = 64: presenting without regions is always
valid); `VkDeviceGroupPresentInfoKHR` with `mode == LOCAL` and every mask 1 is dropped; any other structure makes
`pnext_ok` false (logged once: `AFR_PRESENT pnext_not_deferrable stype=<n>`, WARN). present_id / present_wait /
swapchain_maintenance1 are hidden by `ext_policy.txt`, so their structures cannot appear.

### 1.2 What the application's present returns

- `Stage2a`, `DrainThenStage2a`: A's present result exactly as Stage 2a (F6), then merged into each swapchain's report
  (`report_real`), and the undelivered part taken (`report_for_present`); the worse of the two is returned.
- `Inline`: the same.
- `DeferA` / `DeferB`: for each swapchain `i`, `res_i = report_for_present(report_i)`; `pResults[i] = res_i` when the
  application passed `pResults`; the return value is the worst `res_i` by `result_rank` (section 6.2). Then:
  `md.lost()` (B failed under `WDB_B_FAIL=lost`) or `a_lost` -> `VK_ERROR_DEVICE_LOST`.
- A present that returns an error from a report (`OUT_OF_DATE`, `SURFACE_LOST`) is still enqueued: the application's
  semaphores were consumed and the image must reach A's present, as the spec says for a rejected present.

### 1.3 Deferred enqueue, inside the application's call

`afr::defer_present(md, qe, queue, app_pi, a, kind)` (afr_present.cpp). Order matters; every step names its failure.

1. **Headroom** (section 1.5): wait until every swapchain has `queued < depth` and the device FIFO has a free entry.
2. **Ring entry**: `slot_for(md, ho, qe.family)` (existing, extended with the ring), then `claim_ring(slot)`: the next
   entry in `ring_next` order whose `state == Free` (not `Parked`); if its `a_fence` (last copy-in) is not signalled,
   `wait_a(limit)` (A-only, normally already done). Failure (no entry, A wait timeout) -> `turn_off(HandoverFail)`, plan
   becomes `DrainThenStage2a` for this present (counted `handover_fail`).
3. **Stage slots** (DeferB only): for each handed swapchain `s`, `k = s.stage_next++ % s.nstage`; if the stage slot's
   last copy-in (its `last_ring` entry's `a_fence`) is still pending, `wait_a(limit)`. Failure -> as step 2.
4. **A forward submit**, under `aq(queue)`: `QueueSubmit(queue, {waits = a->pWaitSemaphores (stage ALL_COMMANDS),
   cbs = [a_verify] when verify, signals = [ring.fwd]}, fence = verify ? ring.a_vfence : null)`. With verify the
   command buffer copies each handed swapchain image (A's own rendering) to the stage slot's `SV` (existing
   `cmd_copy_out` on A). On success clear the A pending bit of each binary wait semaphore (`wr_and_not(w, bit(0))`).
   On failure: nothing was consumed; `turn_off(HandoverFail)`, `handover_fail++`, and the present takes `Stage2a`
   (owner treated as A: A presents its image as it is, as Stage 2a A11).
5. **B copy-out** (DeferB only), without `aq`, under `bq_lock(md, qe.b)` with the `b_usable()` re-check: record
   `ring.b_out` (`cmd_copy_out` per handed swapchain: proxy[idx] -> stage `SB`, through the D3 transport interface,
   section 7), `ResetFences(ring.b_fence)`, submit waiting for the application's semaphores that are pending on B
   (clear their B bits, as Stage 2a step 1), fence `ring.b_fence`, the `WDB_TEST_B_STALL=handover` gadget in front as
   today (`test_stall_handover`). The submit runs inside a `BWatch` (section 9).
   - `b_usable()` false under the lock, or record/submit error -> `fail_b(...)` (D1), `turn_off(HandoverFail)`,
     `handover_fail++`, the record's `kind = Stale` (the forward semaphore is already signalled, so the record must
     still be queued and shown stale; P1.f).
6. **B consume** of semaphores still pending on B (every `DeferA` record, and a `DeferB` whose copy-out did not run):
   the existing `consume_on_b` (unchanged; inside a `BWatch`).
7. **Enqueue** under `pt->mu`: fill the record (section 2.3), `seq = fifo.push(keys)`, `s.queued++` for every
   swapchain, `cv_work.notify_one()`.
8. **Report** (section 1.2) and return. `end_present(md, kind == B ? 1 : 0)` is called by the caller.

F11 holds: on A the forward submit consumed every wait semaphore; on B the copy-out or `consume_on_b` consumed every
semaphore pending there (or B went out of use, after which B's semaphore state no longer matters).

### 1.4 The present thread, per record, in FIFO order

```
loop:
  wait on cv_work (timeout 100 ms) for: fifo non-empty, or stop
  every wake: watchdog_scan()                                        // section 9
  if stop and fifo empty: exit
  rec = fifo.front()        (pt->mu released while the record is processed; the app side never touches a queued record)
  ArenaScope; guarded("afr::present_record", process(rec))
  under pt->mu: per swapchain report_real(res[i]), s.queued--, released_seq = rec.seq + 1, fifo.pop(), cv_done.notify_all()
```

`process(rec)`:

1. **Wait for B** (kind B): `head = WaitB`. If `!md.b_usable()` -> `kind = Stale` (reason `b_out_of_use`).
   Otherwise `sync::bounded_wait(mono_ns, limit, limit, slice -> { gate: if !b_usable() return VK_ERROR_DEVICE_LOST
   (no call); BSanctioned; B WaitForFences(ring.b_fence, slice) })`; between slices the poll also returns early when
   `pt->stop_hard` is set. Results:
   - `VK_SUCCESS` -> continue (also when B was degraded by another thread while this slice was in flight: the bytes are
     complete in host memory; only a non-coherent `SB` that would need a B invalidate turns it Stale).
   - `VK_TIMEOUT` -> `ring.state = Parked` (never reset or reused, goes with B), `fail_b(md, "afr present wait",
     "fence:0x..", "handover_timeout", VK_TIMEOUT, VK_SUCCESS)`, `turn_off(HandoverFail)`, `kind = Stale`.
   - other error -> same with reason `b_error`.
   - B degraded during the wait (the gate) -> `kind = Stale`, reason `b_out_of_use`.
2. **Bytes to A** (kind B): `head = Copy`. For each handed swapchain: `transport_b_to_a(md, s, k)` (memcpy rung:
   invalidate `SB` when not coherent and B usable, `memcpy(SA, SB)`, test mark, flush `SA` when not coherent). DEBUG:
   `px0/pxc/uniform` from `SB` before the mark (Stage 2a code moved). With verify: `wait_a(ring.a_vfence, limit)` then
   compare `SV` with `SB`, `AFR_VERIFY` line and counters exactly as Stage 2a. A transport failure -> `kind = Stale`,
   `turn_off(HandoverFail)`, `handover_fail++`.
3. **Pace**: `head = Pace`. `release = afr::pace_release_ns(md, sample)` (D7 hook; stub returns `now`); sleep on
   `cv_work` until `release`, at most 100 ms, cut short by `stop`. Then the test hook `WDB_TEST_AFR_PT_DELAY_MS`.
4. **A work and the real present**: `head = PresentA`. Lock `aq(rec.queue)`, then `sc_mu` of each record swapchain
   that has an AfrSwap, in address order.
   - kind B: record `ring.a_in` = per handed swapchain `cmd_copy_in` (D3 interface), `ResetFences(ring.a_fence)`,
     submit `{waits = [ring.fwd] stage TRANSFER, cbs = [a_in], signals = sem[idx] of each handed image}`, fence
     `ring.a_fence`.
   - kind Stale: `ring.a_in` = per AFR swapchain one image barrier `UNDEFINED -> PRESENT_SRC_KHR` (srcStage
     ALL_COMMANDS, dst ALL_COMMANDS, src access MEMORY_WRITE, dst 0), same submit shape.
   - kind A: no submit.
   - Present info: `waits` = the `sem[idx]` list when the submit above succeeded, else `[ring.fwd]`; `swapchains`,
     `indices`, `pResults = rec.res`, `pNext = rec.has_regions ? &rec.regions : nullptr`. A failed copy-in / stale submit
     (`ring.a_stuck = true`, `turn_off(HandoverFail)`) still presents, waiting for `fwd` (A's image as it is).
   - HUD: when `md.data->hud`: `used = hud::filter_present(hud_ctx(md), rec.queue, rec.family, &pi)`; else `used = &pi`.
   - `WDB_TEST_AFR_PRESENT_RESULT` hook (section 10) may replace the result after the real call.
   - `r = md.tab[0]->QueuePresentKHR(rec.queue, used)`; `a_res(md, "vkQueuePresentKHR (afr)", r)`.
   - `hud::after_present(hud_ctx(md), used, r)` when the HUD is on; then `retire_after_present(md, rec, used, r)`
     (Stage 2a `after_present` rule, record-based: on an error outside {SUCCESS, SUBOPTIMAL, OUT_OF_DATE, SURFACE_LOST,
     FSE_LOST, DEVICE_LOST} and when the HUD did not consume our semaphores, retire to `ho->graveyard` and replace the
     semaphores the present waited for: `sem[idx]` of the handed images, or `ring.fwd`).
   - Unlock `sc_mu`s, then `aq`.
   - Per swapchain result: `rec.res[i]` when the driver wrote it, else `r`.
   - `r == VK_ERROR_DEVICE_LOST` -> `a_lost = true` (sticky; every later present and acquire returns it, remaining
     records are released without any A call).
5. **Statistics and logs** (section 11). kind B with a successful copy-in: `handovers++` per handed image, bytes,
   `handover_wait_ns`, `handover_copy_ns`, `handover_us.record(t_copyin_submitted - t_enq)`, the Stage 2a
   `AFR_FRAME frame=<rec.frame> owner=b ...` DEBUG line (same format). kind A: `AFR_FRAME frame=<f> owner=a` is logged
   by the app thread at enqueue as today. kind Stale: `AFR_DROP` (section 11).
6. Ring entry: `state = InFlightA` (freed lazily: the next claimer checks `a_fence`). A Parked entry stays Parked.

`process` never takes `pt->mu` except at the very end, never takes `bq_mutex`, never makes a B queue call (invariant 9
unchanged), and never calls into the application.

### 1.5 Bounds on the application side (headroom, drains)

**Headroom wait** (step 1 of 1.3): under `pt->mu`, `cv_done.wait_for` slices of 50 ms while `needs_headroom(...)`
(pure). Budget `limit + 1 s`. On expiry:
- FIFO full (`kMaxRecords`): keep waiting (the present thread is inside an A call: A-only, invariant 8), WARN
  `AFR_PRESENT blocked_ms=<n> head=<state> frame=<f>` once per `limit`.
- Otherwise enqueue anyway: `depth_overflow++`, WARN once per swapchain `AFR_PRESENT depth_overflow sc=0x.. queued=<n>
  depth=<n>`. The application's call is therefore bounded by `limit + 1 s` whenever the stall is B's (B waits are
  bounded by the present thread and turn into Stale records), and never waits for B longer than that (F5).
Counters: `present_blocked++` when the call waited at all, `present_blocked_us_max`.

**Drain** `afr::drain(md, pred, why)`: under `pt->mu`, `target = last seq in the FIFO with pred(rec)`; if none, return.
Wait on `cv_done` (50 ms slices) until `released_seq > target` or the thread is not alive. WARN
`AFR_DRAIN slow why=<w> waited_ms=<n> head=<state>` every `limit`; keep waiting while `head` is `PresentA` or `Copy`
(A-only), and while `head == WaitB` (bounded by the present thread itself). If the thread is not alive: ERROR
`AFR_DRAIN abandoned why=<w> records=<n>` and return. `drains++`, `drain_us_max`; DEBUG
`AFR_DRAIN why=<w> records=<n> waited_us=<n>`.

Drain points (all on application threads; none holds `aq`, `sc_mu` or `bq` while draining):

| Call | Predicate | Then |
|---|---|---|
| `vkQueuePresentKHR` planned `DrainThenStage2a` | records with any of this present's swapchains | Stage 2a path |
| `vkCreateSwapchainKHR` with `oldSwapchain` | records with `oldSwapchain` | create as today |
| `vkDestroySwapchainKHR` | records with this swapchain | HUD hook, `swapchain_destroying`, A destroy |
| `vkQueueWaitIdle(Q)` | records with `queue == Q` | `aq(Q)`; A QueueWaitIdle; release; B as today |
| `vkDeviceWaitIdle` | all records | lock every `aq` of the device (registration order); A DeviceWaitIdle; unlock all; B as today |
| `vkDestroyDevice` (new early hook, section 8) | all records | stop the present thread |

### 1.6 Acquire

`acquire()` in sync.cpp gains an afr branch (`md.afr` and the swapchain has an AfrSwap and the present thread exists);
everything else is unchanged:

```
if a_lost: return VK_ERROR_DEVICE_LOST
r = report_for_acquire(s.report)          (under pt->mu)   // OUT_OF_DATE / SURFACE_LOST / FSE_LOST not yet delivered
if r is an error: AFR_LATE_RESULT ... delivered_by=acquire; return r      (no A call: semaphore and fence untouched)
deadline = now + timeout (saturating; UINT64_MAX = none)
loop:
  lock s.sc_mu
  if s.queued == 0: r = A acquire(remaining timeout); unlock; break        // the present thread cannot need sc_mu now
  r = A acquire(timeout 0); unlock
  if r not in {VK_NOT_READY, VK_TIMEOUT}: break
  if now >= deadline: r = (timeout == 0 ? VK_NOT_READY : VK_TIMEOUT); break
  acquire_polls++; wait on pt->cv_done up to min(2 ms, deadline - now)
r = acquire_merge(s.report, r)            (under pt->mu)   // SUCCESS + undelivered SUBOPTIMAL -> SUBOPTIMAL
pending bits as today when r is SUCCESS or SUBOPTIMAL; a_res
```

Why it cannot deadlock: an image held by a record is released by the present thread, which needs `aq` (never held by an
acquiring thread) and `sc_mu` (released between polls); the application cannot present the swapchain while it acquires
on it (external synchronisation), so `queued == 0` stays true for the whole blocking A call.

### 1.7 minImageCount and depth

`edit_swapchain_ci` (afr_present.cpp) gains, after the existing usage edit and only while AFR is on:

```
caps = GetPhysicalDeviceSurfaceCapabilitiesKHR (already queried for usage; query it here when the usage edit returned early)
plan = plan_depth(app_min = a->minImageCount, caps.minImageCount, caps.maxImageCount, knob = opt.depth,
                  shared = presentMode is SHARED_DEMAND_REFRESH or SHARED_CONTINUOUS_REFRESH,
                  test_max = WDB_TEST_AFR_MAX_IMAGES)
a->minImageCount = plan.min_images
t_depth = plan  (thread-local to swapchain_created, as t_usage_added)
```

`plan_depth`: `want = max(app_min, caps_min) + knob`; `cap = caps_max (0 = none)`, further capped by `test_max` when set;
`min_images = cap ? min(want, cap) : want`, never below `app_min`; `depth = min(knob, min_images - max(app_min, caps_min))`;
`shared -> depth 0, min unchanged`. Reasons: `ok`, `caps_max`, `test_max`, `shared_mode`, `knob` (knob 0), `afr_off`.
A swapchain created while AFR is off still gets an AfrSwap (P1 change: `swapchain_created` no longer returns early when
`!ad->on()`; `made` stays false) with `depth = kMaxRecords` (it never needs B headroom) and no raise.

`AFR_SWAPCHAIN` (both `proxy=ok` and `proxy=fail`) appends ` min_images_app=<n> min_images=<n> depth=<n>
depth_reason=<r>`. A swapchain whose creation fails after the raise is logged by the HUD path as today; nothing else.

---

## 2. Data structures

### 2.1 New pure header `src/layer/mirror/afr_present_logic.h`

No layer state; includes `<vulkan/vulkan_core.h>` for the enums only. Unit-tested on its own.

```cpp
namespace wdb::mirror::afr {
inline constexpr uint32_t kMaxHand = 8;        // swapchains in one deferrable present (moved from afr_present.cpp)
inline constexpr uint32_t kMaxRecords = 8;     // queued records per device
inline constexpr uint32_t kMaxDepth = 3;       // WDB_AFR_DEPTH upper bound
inline constexpr uint32_t kRing = kMaxRecords + 2;  // ring entries per queue family
inline constexpr uint32_t kMaxRects = 64;

enum class DepthReason : uint8_t { Ok, CapsMax, TestMax, SharedMode, Knob, AfrOff };
const char* to_string(DepthReason);           // ok caps_max test_max shared_mode knob afr_off
struct DepthPlan { uint32_t min_images; uint32_t depth; DepthReason why; };
DepthPlan plan_depth(uint32_t app_min, uint32_t caps_min, uint32_t caps_max, uint32_t knob, bool shared, uint32_t test_max);

enum class RecKind : uint8_t { A, B, Stale };
enum class PresentPath : uint8_t { Stage2a, Inline, DrainThenStage2a, DeferA, DeferB };
struct ScView { bool afr = false; bool made = false; uint32_t depth = 0; uint32_t queued = 0; bool dead = false; /* report ends the swapchain */ };
PresentPath plan_present(bool deferral, uint8_t owner, bool b_usable, bool has_b_queue, bool pnext_ok,
                         const ScView* sc, uint32_t n);
bool needs_headroom(const ScView* sc, uint32_t n, uint32_t fifo_count, uint32_t fifo_cap);

int result_rank(VkResult r);   // DEVICE_LOST 7 > SURFACE_LOST 6 > OUT_OF_DATE 5 > FSE_LOST 4 > other errors 3 >
                               // SUBOPTIMAL 1 > SUCCESS 0
VkResult worse(VkResult a, VkResult b);
bool ends_swapchain(VkResult r);   // OUT_OF_DATE, SURFACE_LOST, FULL_SCREEN_EXCLUSIVE_MODE_LOST

struct Report { VkResult last = VK_SUCCESS; VkResult pending = VK_SUCCESS; bool has_pending = false; };
void report_real(Report& r, VkResult real);          // last = real; real != SUCCESS -> pending = worse(pending, real)
VkResult report_for_present(Report& r);              // has_pending ? worse(pending, last) : last; clears pending
VkResult report_for_acquire(Report& r);              // pending ends the swapchain -> return it, clear; else VK_SUCCESS
VkResult acquire_merge(Report& r, VkResult a);       // a == SUCCESS && pending == SUBOPTIMAL -> SUBOPTIMAL, clear;
                                                     // a != SUCCESS -> clears a pending of rank <= rank(a); returns a otherwise

// Device FIFO of records: order, per-key counts. No payload (the payload array is indexed by seq % N).
template <uint32_t N> class RecordFifo {
public:
    bool full() const; uint32_t size() const; bool empty() const;
    uint64_t push(const uint64_t* keys, uint32_t n);   // precondition !full(); returns seq (starts at 1)
    uint64_t front_seq() const; void pop();
    uint32_t count(uint64_t key) const;                // records holding key
    template <class Pred> uint64_t last_matching(Pred p) const;  // 0 = none; p(seq, keys, n)
};
}
```

### 2.2 Per device (`afr.h`)

`Options` gains `uint32_t depth` (parsed, see 10) and the test knobs. `AfrDev` gains:

```cpp
PresentThread* pt = nullptr;            // afr_present_thread.cpp; created by present_thread_start, never deleted while
                                        // the thread may run (leaked when it does not stop)
std::atomic<bool> a_lost{false};        // A returned DEVICE_LOST to a layer present: sticky
std::mutex pt_mu;                       // guards creation / stop of pt
```

`PresentThread` (new file `src/layer/mirror/afr_present_thread.cpp`, declared opaque in afr.h):

```cpp
struct PresentThread {
    MDev* md;
    std::mutex mu;                              // FIFO, records' queue state, AfrSwap::report / queued_locked, head
    std::condition_variable cv_work;            // app -> thread: record, stop
    std::condition_variable cv_done;            // thread -> app: record released, thread exited
    RecordFifo<kMaxRecords> fifo;
    PresentRecord rec[kMaxRecords];             // payload of seq s is rec[s % kMaxRecords]
    uint64_t released_seq = 1;                  // every seq < released_seq is released
    enum class Head : uint8_t { Idle, WaitB, Copy, Pace, PresentA } head = Head::Idle;
    uint64_t head_since_ns = 0;
    bool stop = false;                          // drain then exit
    std::atomic<bool> stop_hard{false};         // device destroy past the bound: stop waiting for B
    std::atomic<bool> alive{false}, exited{false};
    std::atomic<uint64_t> bwatch[8] = {};       // B submits in progress: mono_ns at entry, 0 = free slot (section 9)
};
```

All of it is heap-allocated and leaked at process exit; the thread touches no function-local static with a non-trivial
destructor (the bq stripes are `std::timed_mutex`, trivially destructible in libstdc++; if not, they become a leaked
heap array).

### 2.3 Record

```cpp
struct PresentRecord {
    uint64_t seq = 0, frame = 0;                // frame = AfrDev::frame at the call (AFR_FRAME numbering, unchanged)
    uint8_t owner = 0;                          // routed owner of the frame
    RecKind kind = RecKind::A;
    const char* stale_reason = nullptr;         // b_out_of_use, handover_timeout, b_error, transport, copy_out
    VkQueue queue = VK_NULL_HANDLE; uint32_t family = 0;
    Slot* slot = nullptr; uint32_t ring = 0;    // HandoverDev slot of `family`, ring entry
    uint32_t n = 0;
    VkSwapchainKHR sc[kMaxHand]; uint32_t idx[kMaxHand]; VkResult res[kMaxHand];
    AfrSwap* as[kMaxHand];                      // never null in afr mode (P1: every swapchain has one)
    uint64_t key[kMaxHand];                     // FIFO keys = AfrSwap::app (wrapper address)
    uint8_t handed[kMaxHand]; uint8_t stage[kMaxHand];
    bool has_regions = false; VkPresentRegionsKHR regions; VkPresentRegionKHR reg[kMaxHand]; VkRectLayerKHR rect[kMaxRects];
    bool verify = false;
    uint64_t t_call_ns = 0, t_enq_ns = 0, t_ready_ns = 0;
    uint32_t queued_at_enq = 0;                 // FIFO size at enqueue (depth histogram)
};
```

Owner: `PresentThread`. Written by the enqueuing application thread before `push` (under `pt->mu`), read and written
only by the present thread after that, until `pop`.

### 2.4 Per swapchain (`AfrSwap`, afr_present.cpp)

Added fields:

```cpp
uint32_t depth = 0, min_app = 0, min_set = 0; DepthReason depth_why = DepthReason::AfrOff;
std::mutex sc_mu;                    // A's swapchain: present thread's QueuePresentKHR vs the application's acquire
Report report;                       // guarded by pt->mu (plain fields under pt->mu when there is no pt: mirror-free)
std::atomic<uint32_t> queued{0};     // records holding it; written under pt->mu, read lock-free by acquire / plan
struct Stage { Staging sb, sa, sv; uint32_t last_ring = UINT32_MAX; Slot* last_slot = nullptr; };
Stage stage[kMaxDepth + 1]; uint32_t nstage = 0, stage_next = 0;   // replaces the single sb / sa / sv
```

`nstage = depth + 1` (1 when depth is 0: the Stage 2a path uses stage[0], which is the old `sb/sa/sv`, so Stage 2a code
changes only by the field path). Staging memory per swapchain: `nstage * 2 * bytes` (+ `SV` under verify); 2560x1440
RGBA8 at depth 2 is 88 MB of host memory (Stage 2a: 29 MB).

### 2.5 Per queue family (`Slot`, afr_present.cpp)

Added: `RingEntry ring[kRing]; uint32_t ring_next = 0;` made lazily per entry on first claim (failure: the claim fails,
section 1.3 step 2).

```cpp
struct RingEntry {
    enum State : uint8_t { Free, Claimed, Queued, InFlightA, Parked } state = Free;
    VkCommandBuffer a_in = VK_NULL_HANDLE, a_verify = VK_NULL_HANDLE, b_out = VK_NULL_HANDLE;
    VkFence a_fence = VK_NULL_HANDLE;    // A copy-in / stale barrier; created signalled
    VkFence a_vfence = VK_NULL_HANDLE;   // A verify (forward submit), created signalled
    VkFence b_fence = VK_NULL_HANDLE;    // B copy-out, created unsignalled
    VkSemaphore fwd = VK_NULL_HANDLE;    // A binary: forward submit -> copy-in / present
    bool a_stuck = false;                // A fence reset and never submitted, or not seen signalled: never waited again
    bool made = false;
};
```

State machine (owner in brackets): `Free -[app claim]-> Claimed -[app enqueue]-> Queued -[thread after present]->
InFlightA -[next claimer sees a_fence signalled]-> Free`. `Queued -[B wait timeout / error]-> Parked` (terminal; the
entry's B objects go with B). A claim that cannot complete (step 4 or 5 fails before enqueue) returns the entry to `Free`
if no fence was left pending, else `Parked`. The Stage 2a single `a_in / a_verify / b_out / a_fence` of the Slot stay for
the depth-0 path.

`HandoverDev` (afr_present.cpp): unchanged fields; `mu` is now held only for slot creation, ring-entry creation, `live`,
the graveyard and destruction. It is **not** held across waits or queue calls by the deferred path (the Stage 2a path
keeps its locking).

### 2.6 Per queue (state.h, device.cpp)

`QueueEntry` gains `std::mutex* aq = nullptr;`. `MDev` gains `std::deque<std::mutex> aq_store;` (guarded by `qmu`).
`register_queue`: when `md.inst && md.inst->afr.requested`, `aq_store.emplace_back()` and the new entry's `aq` points at
it. The mutexes live until `delete md` (after the present thread has stopped).

---

## 3. Functions to add or change

### sync.cpp

| Function | Change |
|---|---|
| `bq_mutex` | returns `std::timed_mutex&` (stripes unchanged). |
| new `bool bq_lock(MDev&, VkQueue qb, std::unique_lock<std::timed_mutex>* lk)` | mirror mode (`!md.afr`): `lock()`, true. afr mode: `try_lock_for(50 ms)` while `md.b_usable()` and total < `limit`; false when B went out of use; on the limit `b_fail(md, "b queue lock", "queue:0x..", "b_queue_lock_timeout", VK_TIMEOUT, VK_SUCCESS)` and false. Used by `submit_impl` (B half), `consume_on_b`, the copy-out (exported through `state.h` as `b_queue_lock`). A false return is handled exactly like the existing "B declared failed meanwhile" branch. |
| `probe_idle_locked` | `try_lock` on each B queue's stripe; busy -> return false ("not idle yet"; the caller retries on its next call). Applies in both modes (the contract already says "never blocks"). |
| `b_idle` | `try_lock_for(budget)` per queue; failure -> `VK_TIMEOUT` for the drain (same handling as a fence timeout). |
| new `struct AqGuard { AqGuard(const QueueEntry&); }` (state.h) | locks `qe.aq` when non-null. `AqGuardAll(MDev&)`: snapshots `md.queues` under `qmu`, locks every `aq` in registration order. |
| `submit_impl` | `AqGuard` around the `d == 0` QueueSubmit call only (not around the B half, not around `mem_pre_submit`). B half: `bq_lock`; `BWatch` around the B QueueSubmit. |
| `hw_vkQueuePresentKHR` | section 1.1. Stage 2a block (handover + HUD + present + after_present) under `AqGuard`. The B consume loop after it unchanged, its `consume_on_b` inside a `BWatch`. Records `app_present_us` in afr mode. |
| `consume_on_b` | `bq_lock` instead of `lock_guard`; `BWatch` around the submit. |
| `acquire` | section 1.6 (afr branch only). |
| `hw_vkQueueWaitIdle` | afr: `afr::drain(md, queue == Q, "queue_wait_idle")`, then `AqGuard` around A's QueueWaitIdle. |
| `hw_vkDeviceWaitIdle` | afr: `afr::drain(md, all, "device_wait_idle")`, then `AqGuardAll` around A's DeviceWaitIdle. |
| `hw_vkCreateSwapchainKHR` | afr and `ci->oldSwapchain`: `afr::drain(md, key == old, "recreate")` before A's create; `swapchain_created` also when AFR is off (2.4). |
| `hw_vkDestroySwapchainKHR` | afr: `afr::drain(md, key == sc, "destroy")` first. |
| new `hw_vkQueueBeginDebugUtilsLabelEXT`, `hw_vkQueueEndDebugUtilsLabelEXT`, `hw_vkQueueInsertDebugUtilsLabelEXT` | hand-written replacements of the generated ones (codegen: add them to the `hw` line of `mirror_overrides.txt`, regenerate): A under `AqGuard`; B under `bq_lock` behind the existing `b_live` gate, same drop counting as the generated code. Mirror mode: identical calls (no aq; `bq_lock` is `lock()`). |

### afr_present.cpp

| Function | Change |
|---|---|
| `edit_swapchain_ci` | depth plan (1.7). |
| `swapchain_created` | always creates the AfrSwap in afr mode; stores the depth plan; `nstage`. |
| `make_proxies` | makes `nstage` stage slots (`SB`, `SA`, `SV`) instead of one; appends the `AFR_SWAPCHAIN` fields; on success with `depth > 0` calls `present_thread_start(md)`. |
| `release_swap` | waits for every ring entry's `a_fence` of every slot that is `InFlightA` (bounded, as today) and frees all stage slots. |
| new `defer_present(...)` | section 1.3. |
| new `claim_ring(MDev&, Slot&, const char** step, VkResult*)`, `ring_entry_make(...)` | 2.5. |
| `handover_impl` | uses `stage[0]`; otherwise unchanged (depth 0). |
| new `retire_after_present(MDev&, PresentRecord&, const VkPresentInfoKHR* used, VkResult)` | 1.4 step 4. |
| `handover_dev_destroy` | also destroys ring entries: A objects after the bounded A fence wait (leaked on timeout, as today), B objects through `b_release(..., teardown)`; Parked entries' B fences are not destroyed (they go with B). |

### afr_present_thread.cpp (new)

`present_thread_start(MDev&)` (idempotent, under `ad.pt_mu`; `BlockAllSignals` around `pthread_create`, detached,
256 KiB stack, name `wdb-present`; failure: WARN `AFR_PRESENT_THREAD dev=D<n> state=start_failed errno=<e>`, `pt` stays
null, every swapchain then behaves as depth 0); `present_thread_stop(MDev&, const char* why)`; the loop and `process`
(1.4); `drain` (1.5); `wait_headroom` (1.5); `enqueue_record` (1.3 step 7); `acquire_afr` (1.6);
`report_present(MDev&, AfrSwap* const*, uint32_t, VkResult* per_sc)`; `watchdog_scan` (9); `BWatch` (9).

### afr.cpp

`parse_options`: `WDB_AFR_DEPTH` and the test knobs (10). `log_stats`: appended fields (11). `device_destroying`:
unchanged (the thread is already stopped by the early hook). New `before_device_destroy(MDev&)` (8).

### device.cpp, mirror.h, entry.cpp

`register_queue` (2.6). New `mirror::before_device_destroy(DeviceData&)` declared in `mirror.h`, defined in
`device.cpp` (calls `afr::before_device_destroy(*md)` under `guarded`), called by `wdb_DestroyDevice` in entry.cpp
**before** `hud::on_device_destroying` when `data->mirror` is set.

### common

`config.cpp`: knob rows (10). `log.cpp cap_exempt`: `AFR_PRESENT_THREAD ` added.

---

## 4. Locking and threading

Locks, in the only allowed nesting order (a lock may be taken while holding only locks to its left):

```
aq(Q)  ->  sc_mu(s) [address order]  ->  ho->mu  ->  bq(qB)  ->  stall_state().mu / ifences().mu / b_probe.mu
pt->mu : a leaf. Never held while calling Vulkan, waiting for a GPU, or taking any other lock.
md.qmu : a leaf (snapshot of md.queues only).
```

Rules:

- **L1** (F10). Every A queue call in afr mode is made under that queue's `aq`: application submits (A half),
  presents, queue wait-idle, device wait-idle (all queues), queue labels, the HUD's submit (inside the present), the
  Stage 2a handover (inside the present), the forward submit, the present thread's copy-in and present.
- **L2**. No thread holds `aq` while calling into B or waiting for B, except the Stage 2a depth-0 block, which is the
  only place `aq -> bq` nests. Consequence: the present thread's wait for `aq` depends on A only.
- **L3**. The present thread never takes `bq`, never submits on B, never calls application code. Its only B calls are
  `WaitForFences` (gated, sliced, `BSanctioned`) and `InvalidateMappedMemoryRanges` (gated) on the transport's behalf.
- **L4**. No application thread holds `aq`, `sc_mu` or `bq` while it waits for the present thread (headroom, drain).
- **L5**. An application thread blocked inside A's acquire holds only `sc_mu` of that swapchain, and only while the
  swapchain has no queued records.

Threads touching a record: the enqueuing application thread (until `push`), then only the present thread. Readers of
counters (HUD sampler, `log_stats`) read atomics only.

Present-thread lifetime:

```
not started --(make_proxies ok, depth > 0)--> running (alive=1)
running --(present_thread_stop: stop=1, notify)--> draining --(fifo empty)--> exited (alive=0, exited=1, cv_done)
draining --(bound passed: stop_hard=1)--> remaining records released without A or B calls --> exited
```

`present_thread_stop` waits for `exited` at most `min(2 s + limit, 2 * limit)`. On expiry (the thread is inside an A
call): WARN `AFR_PRESENT_THREAD dev=D<n> state=stuck head=<h> waited_ms=<n>`, `ad.pt` is left as it is and the MDev
is **not deleted** (`on_device_destroying` skips `delete md` and logs `MIRROR_LEAK mdev=1 reason=present_thread`):
deleting it would be a use-after-free when the driver call returns. The thread is detached; process exit never waits for
it (signals blocked, leaked state).

---

## 5. Failure paths

| Situation | What happens | Shown | Application told |
|---|---|---|---|
| B fence wait times out (`limit`) | `fail_b(... "handover_timeout")` (D1), `turn_off(HandoverFail)`, ring entry Parked, record Stale; later B records in the FIFO see `!b_usable` and go Stale at once | A's image as it is, layout fixed (stale) | degrade: the reports (no error). lost: `VK_ERROR_DEVICE_LOST` from the next call |
| B returns an error from the fence wait | as above, reason `b_error` | stale | as above |
| B degraded by another thread while records are queued | each B record goes Stale without a B call (a wait slice already in flight completes and may still succeed) | stale | as above |
| Forward submit on A fails | `turn_off(HandoverFail)`, Stage 2a path for this present | A's image as it is | A's present result |
| Copy-out record / submit on B fails | `fail_b`, `turn_off`, record queued as Stale | stale | as B failure |
| Ring entry / stage slot cannot be claimed | `turn_off(HandoverFail)`, `DrainThenStage2a` | A's image (Stage 2a failure behaviour) | A's result |
| Transport (`b_to_a`) fails | `turn_off(HandoverFail)`, Stale | stale | reports |
| Copy-in / stale barrier submit on A fails | `a_stuck`, `turn_off(HandoverFail)`, present waits for `fwd` | A's image, layout as the application left it | reports |
| Real present returns SUBOPTIMAL / OUT_OF_DATE / SURFACE_LOST / FSE_LOST | `report_real`; `AFR_LATE_RESULT` INFO when `last` changes | as the driver does | next present (worst pending) or acquire (ending errors) |
| Real present returns DEVICE_LOST | `a_lost` sticky; remaining records released without A calls | nothing | `VK_ERROR_DEVICE_LOST` from every later present / acquire (and from A's own calls) |
| Real present returns another error | semaphore retire rule; reported | - | next present |
| Headroom wait expires | overflow enqueue (or keep waiting when the FIFO is full) | - | nothing |
| A B submit blocked inside the driver longer than `limit` | watchdog: `fail_b(... "b_submit_blocked")` (section 9) | following B records stale | as B failure |
| Present thread cannot be created | depth 0 everywhere (Stage 2a) | - | - |
| Exception inside `process` | `log_caught`, `turn_off(Internal)`; the record is still released and, when nothing was presented yet, a stale present is attempted once | stale | reports |

After a B failure "from the next frame A renders everything" applies to frames routed after the failure; records already
routed to B (at most the depth, plus the one that failed) are shown stale. That is up to three stale frames at a degrade.

---

## 6. Pure logic contracts

### 6.1 `plan_present`
As 1.1. Table tests: every combination of `deferral`, `owner`, `b_usable`, `has_b_queue`, `pnext_ok`, and per-swapchain
`{afr, made, depth, queued, dead}` for n = 1, 2.

### 6.2 Results
`result_rank` as declared; `worse` returns the higher rank (ties: `a`). Reports as declared in 2.1. Sequences tested:
`SUB, SUC` -> present returns SUB once then SUC; `OOD` -> acquire returns OOD without A, then present returns OOD
(last); `SUB` pending + acquire SUCCESS -> SUBOPTIMAL; acquire returning OOD itself clears a pending SUB.

### 6.3 `plan_depth`
`(app 3, caps 3/0, knob 2) -> 5/2 ok`; `(3, 3/4, 2) -> 4/1 caps_max`; `(3, 3/3, 2) -> 3/0 caps_max`;
`(2, 3/0, 2) -> 5/2` (min below caps); shared -> `app/0 shared_mode`; knob 0 -> `app/0 knob`; `test_max` like caps_max.

---

## 7. What P1 needs from the D3 transport package (and ships first itself)

P1 builds against the memcpy rung, carved out of Stage 2a's `handover_impl` into four functions in afr_present.cpp
behind this interface (D3 replaces their bodies and may add fields to `AfrSwap::Stage`):

```cpp
// Make the stage slots of a swapchain (make_proxies). B objects inside BSanctioned after the caller's gate.
const char* transport_make_stages(MDev&, AfrSwap&, uint32_t nstage, VkResult* r);   // nullptr = ok, else the step
// App thread, recording B's copy-out command buffer: proxy[img] -> stage k (barriers included).
void transport_record_out(MDev&, const VkuDeviceDispatchTable& tb, VkCommandBuffer cb, AfrSwap&, uint32_t img, uint32_t k);
// Present thread, after B's fence: the bytes of stage k become readable by A. False = rung failure.
bool transport_b_to_a(MDev&, AfrSwap&, uint32_t k, bool b_usable, uint64_t* copy_ns);
// Present thread, under aq: stage k -> A's swapchain image img, ending in PRESENT_SRC_KHR.
void transport_record_in(MDev&, const VkuDeviceDispatchTable& ta, VkCommandBuffer cb, AfrSwap&, uint32_t img, uint32_t k);
// DEBUG pixels and verify: B's bytes of stage k as the host sees them (nullptr when the rung has no host view).
const uint8_t* transport_b_bytes(AfrSwap&, uint32_t k);
```

Contract for D3: every function is non-blocking except `transport_b_to_a` (bounded CPU copy); none submits; none takes
`aq` or `bq`; `nstage` slots are independent (P1 guarantees a slot is not reused before its copy-in finished).

---

## 8. Device destroy

`afr::before_device_destroy(md)` (called before the HUD's device hook):

1. `drain(md, all, "device_destroy")` (bounded as 1.5).
2. `present_thread_stop(md, "device_destroy")` (section 4).
3. Log `AFR_PRESENT_THREAD dev=D<n> state=stopped records_left=<n> waited_ms=<n>`.

Swapchains the application leaked are released later by `handover_dev_destroy` as today. Nothing queued can refer to
them any more.

---

## 9. B-submit watchdog (the lavapipe binary-wait hazard)

Hazard (integrator, `scratchpad/integ/bt-405.txt`): lavapipe executes command buffers on a host thread; a stalled
command buffer (`WDB_TEST_B_STALL`) leaves every later B submit unsubmitted in Mesa's queue thread, and a B
`vkQueueSubmit` that waits for a binary semaphore signalled by one of those blocks in `vk_queue_submit` ->
`VK_SYNC_WAIT_PENDING, UINT64_MAX` (`mesa src/vulkan/runtime/vk_queue.c`, threaded mode). With the deferred present the
application thread is no longer inside the bounded handover wait when that happens, so in Stage 2b the following
holds instead:

- `BWatch` (RAII, afr mode only, no-op without `ad.pt`): claims a free `pt->bwatch[i]` (CAS 0 -> `mono_ns()`, no slot
  free = not watched, counted `bwatch_full`), clears it on exit. Wrapped around every B `QueueSubmit` in afr mode:
  `submit_impl` B half, `consume_on_b`, the copy-out, `b_idle`'s empty submits.
- `watchdog_scan` on the present thread at every wake (at most 100 ms apart, also while it waits for B between slices):
  a slot older than `limit` -> WARN `AFR_B_SUBMIT_BLOCKED dev=D<n> age_ms=<n>`, `b_submit_watch_trips++`,
  `fail_b(md, "b submit", "queue", "b_submit_blocked", VK_TIMEOUT, VK_SUCCESS)` (once per slot).
- `b_fail` releases the stall gadget (`stall_release`, existing), which lets lavapipe execute, which lets Mesa flush the
  blocked submit: the blocked thread returns, sees `!b_usable()` on its next gate. Bound: `limit + 100 ms`.
- Why nothing else can hang: the present thread holds none of the locks a blocked thread holds (L3), `b_failed` takes
  no lock, `stall_release` takes only `stall_state().mu` (never held around a submit), and other threads waiting for
  `bq` give up when `b_usable()` turns false (`bq_lock`, P1.i). The idle probe uses `try_lock`.
- On RADV a B GPU stall does not block `vkQueueSubmit` (the kernel accepts submissions until a reset); a submit blocked
  inside RADV is an unsubmitted-signal pattern of the application itself. The watchdog then still declares B failed and
  logs it; the blocked thread stays in the driver (documented risk R3).
- Without a present thread (mirror, `exec=both`, depth 0) there is no watchdog: Stage 2a behaviour (F14).

---

## 10. Knobs

| Variable | Default | Meaning |
|---|---|---|
| `WDB_AFR_DEPTH` | `2` with `exec=owner`, `0` with `exec=both` | records per swapchain the present may run ahead of the real present; 0-3; 0 = Stage 2a blocking handover. Malformed / out of range: one WARN, default |
| `WDB_TEST_AFR_MAX_IMAGES` | `0` | testing: behave as if the surface's `maxImageCount` were this (shrinks the depth) |
| `WDB_TEST_AFR_PT_DELAY_MS` | `0` | testing: the present thread sleeps this long (0-1000) before every real present (forces queued records, blocked presents and acquire polling on lavapipe) |
| `WDB_TEST_AFR_PRESENT_RESULT` | unset | testing: `<frame>:<suboptimal\|out_of_date\|surface_lost>[,...]` (up to 4): the present thread reports that result for the record of that frame after a successful real present |

`AFR_INIT` appends ` depth=<n>`. Downstream code reads `AfrSwap::depth` and `ad.pt`, never the knob (invariant 11).

---

## 11. Log lines and statistics

New lines (all prefixed `AFR_`, rate limits in brackets):

```
AFR_PRESENT_THREAD dev=D<n> state=started|stopped|stuck|start_failed [records_left=<n> waited_ms=<n> head=<h> errno=<e>]   INFO/WARN
AFR_PRESENT frame=<f> seq=<s> owner=<a|b> kind=<inline|stage2a|a|b|stale> nsc=<n> sc=0x<h> idx=<i> queued=<n> call_us=<n>
            wait_b_us=<n> copy_us=<n> present_us=<n> release_lat_us=<n> result=<VkResult> reported=<VkResult>                DEBUG (per present)
AFR_PRESENT blocked_ms=<n> head=<h> frame=<f>                                                     WARN (once per limit)
AFR_PRESENT depth_overflow sc=0x<h> queued=<n> depth=<n>                                          WARN (once per swapchain)
AFR_PRESENT pnext_not_deferrable stype=<n>                                                        WARN (once per sType)
AFR_LATE_RESULT sc=0x<h> frame=<f> result=<VkResult> delivered_by=<present|acquire> frame_now=<f>  INFO (when `last` changes or an ending error is delivered)
AFR_DROP frame=<f> sc=0x<h> idx=<i> reason=<r> shown=stale                                        WARN (first 8, then counted)
AFR_DRAIN why=<w> records=<n> waited_us=<n>                                                       DEBUG
AFR_DRAIN slow|abandoned why=<w> waited_ms=<n> head=<h> records=<n>                               WARN / ERROR
AFR_B_SUBMIT_BLOCKED dev=D<n> age_ms=<n>                                                          WARN
```

`AFR_FRAME` and `AFR_VERIFY` keep their formats and frame numbering; deferred B frames are logged by the present thread.

`AFR_STATS` appends, in this order (all 0 / `pt=off` when no present thread ran):

```
depth=<cfg> pt=<on|off> presents_stage2a=<n> presents_inline=<n> presents_deferred_b=<n> presents_deferred_a=<n>
presents_stale=<n> present_blocked=<n> present_blocked_us_max=<n> depth_overflow=<n> depth_hist=<q0>/<q1>/<q2>/<q3+>
late_results=<n> acquire_polls=<n> acquire_late_errors=<n> drains=<n> drain_us_max=<n>
pt_wait_b_us_p50=<n> pt_wait_b_us_p99=<n> pt_wait_b_us_max=<n> release_lat_us_p50=<n> release_lat_us_p99=<n>
release_lat_us_max=<n> app_present_us_p50=<n> app_present_us_p99=<n> app_present_us_max=<n> b_submit_watch_trips=<n>
bwatch_full=<n> pt_present_errors=<n>
```

`depth_hist` = FIFO size seen by each deferred enqueue. `release_lat` = real present returned minus the application's
call. `app_present_us` = duration of the application's `vkQueuePresentKHR` in afr mode (all paths). `handover_us` keeps its
name; in the deferred path it is enqueue to copy-in submitted (documented in AFR.md 7). New `afr::Stats` fields are
atomics and three `sync::LagHistogram`s (`pt_wait_b`, `release_lat`, `app_present`).

---

## 12. Invariants added by P1

- **P1-1** (refines F10). In afr mode every A queue call holds that queue's `aq`; nothing holds `aq` while calling or
  waiting for B except the Stage 2a depth-0 block (L1, L2).
- **P1-2**. No layer submit on A waits for anything B signals. A B-owned frame's copy-in is submitted only after B's
  fence was seen signalled on the CPU. Hence no application-visible fence or semaphore on A depends on B through the
  layer: an application fence submitted after a copy-in includes it by queue order (fence first scope), and the copy-in
  depends only on the forward semaphore, which an earlier A submit signals.
- **P1-3** (refines F11). The forward submit (A) and the copy-out or `consume_on_b` (B) are made inside the
  application's present call; afterwards the application may re-signal every semaphore of the present.
- **P1-4** (F12). One FIFO per device; a present is deferred whenever any of its swapchains has a queued record; the
  present thread presents in FIFO order on the record's own queue.
- **P1-5**. A queued record is always presented (possibly stale) unless A is lost or the thread is stuck at device
  destroy.
- **P1-6**. The present thread waits for B at most `limit` per record (sliced, gated); every application wait for the
  present thread is bounded by `limit + 1 s` when the cause is B; waits whose only dependency is A follow invariant 8
  (not capped, logged once per `limit`).
- **P1-7**. The present thread never makes a B queue call, never takes `bq`, never calls application code (invariant 9
  holds unchanged).
- **P1-8**. No heap allocation on the deferred path once warm: records, ring entries and stage slots are fixed arrays;
  ring entries and stage slots are created on first use only (F9).
- **P1-9** (F14). With `md.afr == null` no P1 code runs (`aq == nullptr`, `bq_lock == lock()`, no thread, no watch). With
  `exec=both` and `WDB_AFR_DEPTH` unset the depth is 0: no thread, no `minImageCount` change, the Stage 2a present path;
  the only differences are uncontended `aq` locks, a `try_lock` in the idle probe, and appended zero-valued log fields.

---

## 13. Proof that F1 / F14 hold

1. Mirror bench `scripts/test-mirror-lavapipe.sh`, unchanged, green at every commit.
2. AFR bench step 4 unchanged: 4.1 (`exec=both` full smoke list equals mirror), 4.2 (`exec=both` + verify).
3. New 4.3: for each afr scenario, the deterministic `MIRROR_STATS` fields (`a_submits b_submits b_submits_sync_only
   b_cmdbufs_dropped b_waits_elided b_consumes`) under `WDB_MODE=afr WDB_AFR_EXEC=both` equal those under
   `WDB_MODE=mirror`; under `exec=both`, no `AFR_PRESENT_THREAD` line, `AFR_STATS pt=off presents_deferred_b=0
   presents_deferred_a=0`, every `AFR_SWAPCHAIN` has `depth=0 depth_reason=knob` and `min_images == min_images_app`.
4. Unit: `plan_depth(knob 0)` leaves `minImageCount` alone; `parse_options` gives depth 0 under `exec=both`.

---

## 14. Tests

### 14.1 Unit (`tests/unit/test_afr_present_logic.cpp`, added to the unit CMake list)

- `plan_depth` table (6.3); `plan_present` table (6.1); `needs_headroom`.
- `result_rank` / `worse` total order; `Report` sequences (6.2).
- `RecordFifo<4>`: push/pop order, per-key counts with multi-key records, `full`, `last_matching`, seq wrap with
  payload index `seq % N`.
- A threaded test of the queue protocol with a fake processor (no Vulkan; `PresentQueueTest` drives the same headroom /
  drain / stop helpers through an injected `process` callback): three keys, depth 2, a slow processor; asserts FIFO
  order, that the producer blocks at depth, that `drain(key)` returns only after that key's records, that stop drains,
  and that a processor exceeding the bound turns the producer into an overflow enqueue. Runs under TSan in CI.
- `parse_options`: `WDB_AFR_DEPTH` default per exec, range, malformed; the three test knobs.

### 14.2 New `wdb_smoke` scenarios (`tools/wdb_smoke/sc_afr.cpp`, windowed, explicit only)

All print the existing `AFR_FORMAT` / `AFR_EXPECT` lines so `afr_px_check` applies unchanged.

| Scenario | What it does | Pass condition (smoke side) |
|---|---|---|
| `afr_deep` | as `afr_clear` with 3 frames in flight (waits for the fence of frame k-3), `minImageCount = caps.min` | all frames presented; with no layer the self-check passes |
| `afr_recreate` | 40 frames; at frame 15 recreates the swapchain with `oldSwapchain` (same extent), destroys the old one after the first present on the new one; at frame 30 destroys and creates a fresh swapchain | no error; frames continue; `AFR_EXPECT` across both swapchains |
| `afr_idle` | each frame: present, then alternately `vkQueueWaitIdle` and `vkDeviceWaitIdle` right after the present | no hang; every call returns SUCCESS |
| `afr_acquire` | acquires with `timeout = 0` (spins on `VK_NOT_READY`, max 2 s) on odd frames and a 100 ms timeout on even frames | no `VK_TIMEOUT` beyond 2 s; all frames presented |
| `afr_late` | prints `AFR_RESULT frame=<k> present=<VkResult> acquire=<VkResult>` for every call; on `SUBOPTIMAL` continues, on `OUT_OF_DATE` recreates the swapchain and continues | ends normally |
| `afr_two` | two swapchains on two windows; even frames present both in one `vkQueuePresentKHR`, odd frames present them in two separate calls | no error; per-swapchain expectations (`AFR_EXPECT ... sc=<0|1>`, appended field) |

`afr_two` needs a second window in `window.cpp` (xcb); if that is more than a day's work it is dropped and the multi-
swapchain unit tests stand alone (say so in the commit).

### 14.3 Lavapipe bench (`scripts/test-afr-lavapipe.sh`)

Existing steps 1-6 must stay green at every commit; after the default flip (commit C8) step 5 runs the deferred path.
New steps (environment `afr_env` plus what is listed; `WDB_LOG_LEVEL=debug`):

| Step | Run | Assertions from the layer log (scenario process) |
|---|---|---|
| 4.3 | section 13 item 3 | as listed there |
| 7.1 | afr_clear/draw/inflight, `exec=owner`, `WDB_AFR_DEPTH=2`, patterns `ab`, `b` | Step 5 assertions, plus `AFR_PRESENT_THREAD ... state=started` and `state=stopped records_left=0`; `AFR_STATS pt=on presents_deferred_b>0 presents_stale=0 depth_overflow=0 b_submit_watch_trips=0`; every `AFR_FRAME owner=b` matches `AFR_EXPECT`; `AFR_SWAPCHAIN depth=2 min_images=<app+2>`; the `AFR_PRESENT` DEBUG lines have strictly increasing `seq` and `frame`; no `MIRROR_LEAK`, `b_calls_after_degrade=0` |
| 7.2 | afr_* with `WDB_AFR_DEPTH=2 WDB_TEST_AFR_PT_DELAY_MS=40` | as 7.1, plus `present_blocked>0`, `depth_hist` has a non-zero q2 bucket, `acquire_polls>0` (afr_deep / afr_acquire) |
| 7.3 | `exec=both WDB_AFR_DEPTH=2 WDB_AFR_VERIFY=1` | `verify_ok>0 verify_mismatch=0`, `presents_deferred_b>0` |
| 7.4 | `WDB_TEST_AFR_MAX_IMAGES` = app_min+1, then = app_min | `AFR_SWAPCHAIN depth=1 depth_reason=test_max`, then `depth=0` and `presents_stage2a == frames` with `pt` started only for the first |
| 7.5 | afr_recreate, afr_idle, afr_acquire, afr_two (when built) with depth 2 and `PT_DELAY_MS=20` | scenario passes; `AFR_DRAIN why=recreate` / `why=destroy` / `why=queue_wait_idle` / `why=device_wait_idle` lines with `records>0` at least once each; `presents_stale=0` |
| 7.6 | afr_late with `WDB_TEST_AFR_PRESENT_RESULT=10:suboptimal,20:out_of_date` | smoke stdout: a `SUBOPTIMAL` at present or acquire of frame 11 or 12; `OUT_OF_DATE` at frame 21 or 22 (present or acquire), then the recreate; layer: `AFR_LATE_RESULT ... delivered_by=` for both, `late_results=2` |
| 7.7 | vkcube `--c 300` (existing vkcube step env) with depth 2 and `WDB_HUD=compact` | exit 0, `pt=on`, `presents_deferred_b>0`, `HUD_SWAPCHAIN` present, no `HUD_DISABLED` |
| 8.1 | afr_clear, `WDB_TEST_B_STALL=handover WDB_B_FAIL=degrade WDB_WAIT_LIMIT_MS=2000`, depth 2 | scenario passes within the bench timeout; `MIRROR_B_DEGRADED reason=handover_timeout`; `AFR_OFF`; `presents_stale` between 1 and 3; `AFR_DROP` lines; final `state=off`; `b_calls_after_degrade=0`; frames after the drop are `owner=a` |
| 8.2 | as 8.1 with `WDB_TEST_B_STALL=1` (an application B submit stalls) | passes; `MIRROR_B_DEGRADED` with reason `handover_timeout` or `b_submit_blocked`; `b_submit_watch_trips<=1`; no thread left blocked (the scenario's process exits; the script's `timeout` did not fire) |
| 8.3 | 8.1 with `WDB_B_FAIL=lost` | the scenario sees `VK_ERROR_DEVICE_LOST` within `limit + 2 s` of the stall (smoke reports the device-lost path, as the mirror bench's lost step) |
| 8.4 | 7.1 with `WDB_RECON=1` | recon `PRESENT` lines = frames, `res=VK_SUCCESS`; `PRESENT_TIMING` present; AFR assertions as 7.1 |

### 14.4 One RX 9070 XT (two devices on one card), the Stage 2 kit

`scripts/run_stage2.sh` gains, for each afr smoke step, a depth-0 and a depth-2 run, and a vkcube depth-2 run with the
HUD; the summary prints the `AFR_STATS` fields above. The run must show:

- `AFR_PRESENT_THREAD state=started` and `stopped records_left=0` in every afr log; `presents_stale=0`,
  `depth_overflow=0`, `b_submit_watch_trips=0`, `handover_fail=0`.
- `AFR_SWAPCHAIN min_images_app=<n> min_images=<n+2> depth=2` on xcb (smoke) and on native Wayland (vkcube). A smaller
  depth with `depth_reason=caps_max` is a finding to report, not a failure.
- `app_present_us_p99` of the depth-2 runs far below `handover_us_p50` of the depth-0 runs (the blocking cost moved off
  the application thread); `release_lat_us_p50` reported.
- vkcube window resized by hand during the run: an `AFR_LATE_RESULT result=VK_ERROR_OUT_OF_DATE_KHR` (or SUBOPTIMAL)
  line, an `AFR_DRAIN why=recreate`, vkcube continues and exits 0.
- The `AFR_FRAME owner=b` pixel checks of the smoke steps pass (same assertions as lavapipe step 7.1).
- **Never** run the stall steps (8.x) on the card: a host-event wait on the GPU trips amdgpu's 2 s job timeout and resets
  the card the desktop runs on. The kit refuses `WDB_TEST_B_STALL` outside lavapipe.

---

## 15. Build order (each commit keeps every bench green)

| # | Commit | Gate |
|---|---|---|
| C1 | `afr_present_logic.h` + unit tests | ctest |
| C2 | `aq` plumbing (`QueueEntry::aq`, `AqGuard`, `AqGuardAll`), hand-written queue labels + codegen + regenerate, `bq` timed + `bq_lock` + probe `try_lock` + `b_idle` timed | mirror bench, AFR bench 1-6, `gen.py --check` |
| C3 | Knobs (`WDB_AFR_DEPTH` parsed but forced to 0 in this commit, test knobs), AfrSwap always created in afr mode, stage slots array (`nstage = 1`), `AFR_SWAPCHAIN` / `AFR_INIT` / `AFR_STATS` appended fields | AFR bench 1-6, 4.3 |
| C4 | Ring entries, transport interface (memcpy rung carved out of `handover_impl`; Stage 2a path uses it with stage 0), `retire_after_present` | AFR bench 1-6 (Stage 2a path byte-identical in logs) |
| C5 | Present thread, records, `defer_present`, reports, acquire branch, drains, early device-destroy hook, `minImageCount` raise; the depth knob is honoured (default still 0) | AFR bench 1-6 + 7.1-7.4, 8.4 |
| C6 | Watchdog (`BWatch`), stale path, drop logging | + 8.1-8.3 |
| C7 | New smoke scenarios + bench 7.5-7.7 | + 7.5-7.7 |
| C8 | Default depth 2 under `exec=owner`; docs: AFR.md section 12 (this design, knobs, lines), AFR_RUNBOOK.md, `run_stage2.sh` steps, `MIRROR_LOG_FORMAT.md` cross-reference | all benches; kit dry run |

---

## 16. Interfaces

Offered to other packages:

- `afr::AqGuard(const QueueEntry&)`, `afr::AqGuardAll(MDev&)` (state.h): every package that calls an A queue from a
  layer thread or a new hook must use them (D3 self-test submits, D8 transfers inside `submit_impl`).
- `b_queue_lock(MDev&, VkQueue, std::unique_lock<std::timed_mutex>*)` (state.h): bounded B queue lock.
- `afr::BWatch` (afr.h): any new layer B submit in afr mode should be inside one.
- `afr::drain(MDev&, DrainPred, const char* why)` (afr.h): D8 / D6 may need a "no records queued" point.
- `afr::records_queued(const MDev&)` (atomic read): D6 frames-in-flight report.
- Present-thread pacing hook points (D7): `uint64_t afr::pace_release_ns(MDev&, const PaceSample&)` and
  `void afr::pace_released(MDev&, uint64_t frame, uint8_t owner, uint64_t t_release_ns)`, with
  `struct PaceSample { uint64_t frame; uint8_t owner; uint64_t t_call_ns, t_ready_ns, now_ns; bool next_ready;
  uint32_t queued; }`. P1 ships weak stubs in afr_present_thread.cpp (`release = now`; `released` no-op).
- `PresentRecord` timestamps (`t_call_ns`, `t_enq_ns`, `t_ready_ns`) and the `AFR_PRESENT` line for the D7 statistics.

Needed from other packages:

- D3 transport: the five functions of section 7 (P1 ships the memcpy rung; D3 keeps the signatures).
- D7 pacer: the two hook functions above (optional; stubs until then).
- HUD: no change. P1 relies on `hud::filter_present` / `after_present` being callable from any thread for different
  swapchains (it uses thread-local storage for its copy, no locks, per-image objects); P1 never calls them
  concurrently for the same swapchain.
- D4 xfer variant: none (the copy-in starts from `UNDEFINED`).

---

## 17. Risks, and what only two cards can show

- **R1** WSI thread-safety: the real present now runs on `wdb-present` while the application's thread pumps the window
  system (X11/xcb, Wayland). Mesa's WSI is designed for this (vkd3d-proton presents from its own thread), but KDE
  Wayland with explicit sync is only seen on the one-card run.
- **R2** Head-of-line on A: the copy-in sits on A's only graphics queue behind the application's next-frame work.
  Harmless for correctness (P1-2), visible as release latency. If the application's next-frame work waits on an acquire
  semaphore whose release depends on a queued present, A's queue would stall until the present thread presents: the
  extra images from the `minImageCount` raise make this unreachable in normal use; `release_lat_us_max` shows it.
- **R3** A B submit blocked inside a real driver cannot be unblocked by the layer; the watchdog only declares B failed.
- **R4** Depth on Wayland may be capped (`maxImageCount`); depth 1 halves the overlap.
- **R5** One frame of extra display latency by design; vkd3d-proton's own latency (3) and depth 2 may make
  `present_blocked` non-zero; measured.
- **R6** Host memory: stage slots triple (88 MB per 1440p swapchain at depth 2) until D3's hostptr / dma-buf rungs.
- **R7** `vkSetHdrMetadataEXT` and similar swapchain state set while records are queued apply to those earlier presents
  too (cosmetic).
- **R8** Applications presenting several windows each frame get alternating owners per present call (Stage 2a frame
  clock), unchanged here.
- Two cards only: real overlap and scaling; release latency including PCIe copies; whether depth 2 keeps both cards
  busy; pacing (D7) on real service times; a real hang/reset of B alone with records queued (B's own kernel context
  timeout) and the stale frames it costs; FIFO back-pressure on a 165 Hz VRR display with two producers.

---

## 18. Objections to ARCH.md

- **O1 (F13 cannot be met as written).** "Every wait the present thread or a blocked present performs is bounded;
  expiry is a D1 degrade." Waits whose only dependency is A cannot be degraded away: the present thread waiting for
  `aq` held by the application's `vkQueueWaitIdle`, A's own `vkQueuePresentKHR` blocking for the compositor, an A copy-in
  fence. Degrading B does not unblock any of them, and capping them contradicts invariant 8 (vkd3d-proton's long A
  waits). Concrete failure: a capped `aq` wait that "degrades" would turn AFR off on every long `vkQueueWaitIdle` the game
  makes while a record is pending. P1 bounds everything B-dependent (P1-6), leaves A-only waits uncapped with a WARN per
  `limit`, and bounds the blocked application present by overflowing the depth instead of waiting.
- **O2 ("presented as is only if the application would otherwise deadlock").** The layer cannot know how many images the
  application will try to hold; vkd3d-proton acquires with `UINT64_MAX`. Concrete failure: two stranded images on a
  5-image FIFO swapchain (M = 3) leave `S - M = 2` images for an application that holds one and acquires another: the
  acquire never returns. P1 always presents the dropped frame (stale, layout fixed).
- **O3 (the A-side "wait-only submit").** A semaphore wait orders only the commands of its own batch. A later copy-in or
  a later present waiting for nothing is not ordered after the application's work that signalled the semaphore on
  another queue. Concrete failure: `exec=both` + verify with the application rendering on queue X and presenting on Q:
  the copy-in on Q races A's rendering on X (torn image, `AFR_VERIFY mismatch`); a deferred A frame is presented before
  its rendering finished. P1's forward submit signals a layer semaphore that the copy-in / present waits for.
- **O4 (F14 versus D2 under `exec=both`).** Taken literally, F14 forbids the deferred present under `exec=both`, so the
  oracle does not exercise the new path by default. P1 keeps F14 (depth 0 by default under `exec=both`) and adds an
  explicit `WDB_AFR_DEPTH=2` + verify bench step.
- **O5 (D1 list of A-queue users is incomplete).** `vkQueueBeginDebugUtilsLabelEXT` / `End` / `Insert` are generated
  pass-through calls on both queues; they take neither `aq` nor `bq`. Concrete failure: a label call on B's queue from one
  application thread while another thread's present submits the copy-out on that queue violates external
  synchronisation on B (pre-existing), and the same on A against the present thread. P1 hand-writes them.
- **O6 (swapchain external synchronisation is missing from D1/D2).** `vkQueuePresentKHR`'s `pSwapchains[]` and
  `vkAcquireNextImageKHR`'s swapchain are externally synchronised. With the real present on the present thread, the
  application's acquire on the same swapchain runs concurrently. A plain per-swapchain lock deadlocks: the acquire blocks
  for an image only the present thread can release. P1's `sc_mu` with a polling acquire (1.6) fixes both.
- **O7 (`vkDeviceWaitIdle`).** Draining is not enough: A's `vkDeviceWaitIdle` requires external synchronisation of every
  queue of the device, so it must hold every `aq`.
- **O8 (device destroy placement).** The drain must run before `hud::on_device_destroying` (entry.cpp), which runs first
  in `vkDestroyDevice`; a record presented after it calls `hud::filter_present` on freed HUD state. P1 adds an early
  mirror hook.
- **O9 (sync_fd export hazard, for completeness).** D2 says sync_fd "can block without a timeout in Mesa"; the same
  `VK_SYNC_WAIT_PENDING, UINT64_MAX` block applies to any binary-wait submit on lavapipe's threaded queue, which is the
  integrator's hazard; P1 handles it with the watchdog (section 9) rather than by avoiding sync_fd alone.
