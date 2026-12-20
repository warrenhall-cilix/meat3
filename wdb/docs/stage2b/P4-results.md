# P4-results: results come from the device that did the work (ARCH D5)

Build spec for Stage 2b package P4. Implements ARCH.md D5 against the Stage 2a code (snapshot `scratchpad/wt/kit/wdb`).
Read with `ARCH.md`, `wdb/docs/AFR.md` (A1-A12, F1-F9, addenda) and `wdb/docs/DESIGN.md` (invariants 1-22).
Function names are authoritative; line numbers are not (the snapshot is being reviewed elsewhere).

"A" = device 0 (the application's), "B" = device 1. "Owner route" = `afr::Route::OwnerA | OwnerB` (AFR on, `exec=owner`,
a swapchain with proxies exists). "Full variant" = the application's command buffer as recorded (A: the app handle; B:
`CbState::cb[1]`). "Xfer variant" = P3's transfer-only recording (ARCH D4). A command buffer "runs B-only" when its full
variant is in B's batch and not in A's.

---

## 0. Summary of the design

1. **Classification becomes reasoned.** Every reason that makes a command buffer `kCbBoth` gets a bit in a new
   `CbState::afr_why` (`uint16_t`). Statistics count submitted render command buffers that ran on both devices, per reason,
   in a new `AFR_RESULTS` line. Covered queries and readback writes into *paired* allocations stop setting `kCbBoth`.
2. **Queries.** Occlusion, pipeline-statistics, transform-feedback-stream, primitives-generated and mesh-primitives-generated
   pools are *covered*: each query remembers the device(s) that executed it last (decided at submit, in submission order).
   `vkGetQueryPoolResults` becomes hand-written and reads each query from that device, splitting the range into runs.
   `VK_QUERY_RESULT_WAIT_BIT` on B is bounded. Timestamps and all other query types keep `kCbBoth`.
   A pool on which results would cross devices (`vkCmdCopyQueryPoolResults` reading queries the copying device did not
   execute) becomes `Cross` (both devices from then on), and the one dangerous submit is repaired with a layer
   "query fill" command buffer so that no device ever reads a never-written query (hang / device loss on AMD).
3. **Readback.** Readback-class (and refused-class) allocations are *paired* when results tracking is on: the layer maps
   A and B whole at `vkAllocateMemory`; the application's `vkMapMemory` returns the layer's A mapping. Transfer writes into
   `kFlagHostRead` buffers are recorded per command buffer as exact byte ranges (record time, A pass). At submit, ranges of
   command buffers that run B-only become a *B-record* in a per-device ring; each such B submit is followed by an empty
   B submit with a layer fence. B's bytes are copied into A's mapping (invalidate B / flush A when not coherent) at every
   point where the application can learn the work finished, before that call returns, and opportunistically when the
   layer fence shows B finished. Later writes by A to the same bytes *mask* the copy (a late copy never clobbers newer data).
4. **Safety valves.** `WDB_AFR_RESULTS=off` restores Stage 2a classification exactly; anything the layer cannot describe
   exactly (unknown format, overflow, no mapping, storage descriptors naming readback memory) stays `kCbBoth` with its own
   reason counter.

What stays `kCbBoth` afterwards (each counted separately, section 9): timestamps (`both_timestamp`), events (`both_event`),
other query types (`both_query_other`), covered pools during probation and after crossing (`both_query_probation`,
`both_query_cross`), readback into allocations that could not be paired (`both_rb_unpaired`), into shadowed memory
(`both_rb_shadow`, lavapipe `shadow_cached` only), with a footprint the layer cannot compute (`both_rb_unsized`), storage
descriptors naming readback memory (`both_rb_storage`), per-command-buffer list overflow (`both_rec_full`), device ring full
(`both_ring_full`), and the generic `afr both` directive (`both_other`, expected 0: acceleration structures are not allowed).

---

## 1. Scope and non-goals

In scope: classification and its statistics; query owner tracking; `vkGetQueryPoolResults`, `vkResetQueryPool`,
`vkCmdResetQueryPool`, `vkCmdBeginQuery*`, `vkCmdEndQuery*`, `vkCmdCopyQueryPoolResults`; readback pairing, recording,
delivery; completion hooks in `vkWaitForFences`, `vkGetFenceStatus`, `vkWaitSemaphores(KHR)`,
`vkGetSemaphoreCounterValue(KHR)`, `vkQueueWaitIdle`, `vkDeviceWaitIdle`, `vkGetEventStatus`, `vkAcquireNextImage*KHR`,
the present (Stage 2a handover and P1's present thread); the storage-descriptor safety rule; `WDB_AFR_TS=raw` (a measurement
knob, default off); smoke scenarios, unit tests, bench and one-card kit steps.

Not in scope: timestamp translation (D10); compute / BDA writes into readback memory beyond the storage-descriptor rule
(invisible, see risks); images in host-visible memory read by the CPU (LINEAR images: stay unobserved, see risks);
GPU consumers of query results on the other device in a later frame (dependency synchronisation, D8/P7).

---

## 2. Knobs

Added to the known-knob table in `src/common/config.cpp` (with these help strings) and to `AFR.md` section 3.

| Variable | Default | Meaning |
|---|---|---|
| `WDB_AFR_RESULTS` | `auto` | `auto`: results tracking runs on a device where AFR is on at creation with `exec=owner`. `off`: Stage 2a classification (queries, readback, events, timestamps all `kCbBoth`), nothing paired, no `AFR_RESULTS` line. |
| `WDB_AFR_TS` | `both` | `both`: command buffers with timestamp writes run on both devices (ARCH D5). `raw`: timestamp pools are covered like occlusion pools; results come from the executing device's own clock, untranslated. Measurement knob for the two-card day (section 13, objection 5). |
| `WDB_TEST_AFR_RB_LATE` | `0` | testing: readback records are delivered only at mandatory points (fence / semaphore / idle waits); no opportunistic delivery, no present-point delivery. Exercises masking. |
| `WDB_TEST_AFR_RING` | `0` | testing: cap the device's record ring at this many records (0 = default 256). Exercises `both_ring_full`. |

Malformed values: one WARN each, default kept (afr.cpp `parse_options` pattern). Parsed into `afr::Options`
(`results`, `ts_raw`, `test_rb_late`, `test_ring`). Knobs are read once; downstream code reads `ResDev::on`, never the knob
(invariant 11).

**Results on** for a device iff: `md.afr` exists, `md.afr->on()` at `device_created`, `opt.exec == Exec::Owner`,
`opt.results == auto`. Then `md.afr->res = new ResDev` and `g_afr_results.store(true)` (process-wide, see 3.1). Never
switched on later (AFR never comes back, F7). When AFR turns off later, results tracking keeps running (records already made
are delivered; new submits are routed `Mirror`, so nothing new is recorded).

Log at `device_created` (INFO, one line, cap-exempt):
`AFR_RESULTS_INIT dev=D<n> results=<on|off> reason=<on|knob_off|exec_both|afr_off|no_afr> ts=<both|raw> late=<0|1> ring_recs=<n> ring_ranges=<n> marks=<n>`
(emitted only when `md.afr` exists; mirror mode logs nothing).

---

## 3. Classification (record time, A pass)

### 3.1 State

`runtime.h`:

```cpp
inline std::atomic<bool> g_afr_results{false};   // some device has results tracking on (afr_results.cpp)
struct AfrCbRec;                                 // afr_results.h
struct CbState {
    ... existing fields ...
    uint8_t afr;            // unchanged meaning
    uint16_t afr_why;       // NEW: afr::kWhy* bits (why kCbBoth, and informational kWhyQuery / kWhyRb)
    AfrCbRec* afr_rec;      // NEW: owned; query uses and readback ranges; null until first needed
};
```

`afr_logic.h` (pure, unit-tested):

```cpp
inline constexpr uint16_t kWhyTimestamp     = 1u << 0;   // vkCmdWriteTimestamp* (or a copy from a timestamp pool) under WDB_AFR_TS=both
inline constexpr uint16_t kWhyEvent         = 1u << 1;   // vkCmdSetEvent*, vkCmdResetEvent*, vkCmdWaitEvents*
inline constexpr uint16_t kWhyQueryOther    = 1u << 2;   // a query command on a pool type that is not covered
inline constexpr uint16_t kWhyRbUnpaired    = 1u << 3;   // transfer into kFlagHostRead memory that has no B mapping
inline constexpr uint16_t kWhyRbShadow      = 1u << 4;   // transfer into kFlagHostRead memory that is shadowed (lavapipe shadow_cached)
inline constexpr uint16_t kWhyRbUnsized     = 1u << 5;   // the written footprint cannot be computed exactly
inline constexpr uint16_t kWhyRbStorage     = 1u << 6;   // a storage descriptor naming kFlagHostRead memory is bound / pushed
inline constexpr uint16_t kWhyRecFull       = 1u << 7;   // the command buffer's AfrCbRec reached its cap
inline constexpr uint16_t kWhyOther         = 1u << 8;   // generic `afr both` directive (none expected)
inline constexpr uint16_t kWhyQuery         = 1u << 12;  // informational: covered query uses recorded (not a both reason)
inline constexpr uint16_t kWhyRb            = 1u << 13;  // informational: paired readback ranges recorded (not a both reason)
// submit-time (dynamic) reasons, never stored in CbState:
inline constexpr uint16_t kWhyQueryProbation = 1u << 9;
inline constexpr uint16_t kWhyQueryCross     = 1u << 10;
inline constexpr uint16_t kWhyRingFull       = 1u << 11;
inline constexpr uint16_t kWhyForcingMask    = 0x0FFF;   // bits that make a command buffer run on both
const char* why_name(uint16_t single_bit);   // "timestamp", "event", "query_other", "rb_unpaired", "rb_shadow", "rb_unsized",
                                             // "rb_storage", "rec_full", "other", "query_probation", "query_cross", "ring_full",
                                             // "query", "rb"
```

Hooks (runtime.h, inline fast path, slow path hand-written in `afr_results.cpp`):

```cpp
inline void afr_note_both(CbState* st, uint16_t why) { st->afr |= afr::kCbBoth; st->afr_why |= why; }
```

`reset_cb_state` (cmdbuf.cpp) also sets `afr_why = 0` and calls `afr::cb_rec_clear(e)` (keeps vector capacity: no heap once
warm, invariant 10). Every path that releases a `CbEntry` to the slab (`drop_pool_cbs`, `hw_vkFreeCommandBuffers`) calls
`afr::cb_rec_free(e)` first (deletes `afr_rec`). Unit tests that build a bare `CbState{}` get `afr_why = 0, afr_rec = nullptr`.

### 3.2 Codegen (`codegen/mirror_overrides.txt`, `codegen/mirror.py`; regenerate `src/generated/*`)

Directive grammar extended (header comment updated):

```
afr <render|both|both_timestamp|both_event|secondaries> <cmd-glob>...
afr_query <cmd> <begin|end|reset|copy> <pool-expr> <first-expr> <count-expr> [<flags-expr>]
```

`AFR_CLASSES` in `mirror.py`: `both_timestamp` emits `afr_note_both(wd_st, afr::kWhyTimestamp)`, `both_event` emits
`afr_note_both(wd_st, afr::kWhyEvent)`, `both` emits `afr_note_both(wd_st, afr::kWhyOther)`. `afr_query` emits, in A's pass
after the unwrap validated the handles (same position as today's `afr_note`):
`if (wd_d == 0) afr_note_query(wd_st, <pool>, <first>, <count>, afr::QueryOp::<Op>, <flags or 0>);`

New directive lines (replacing today's `afr both vkCmdBeginQuery* ... vkCmdResetQueryPool` and `afr both vkCmdSetEvent* ...`):

```
afr both_timestamp vkCmdWriteTimestamp*
afr both_event vkCmdSetEvent* vkCmdResetEvent* vkCmdWaitEvents*
afr_query vkCmdBeginQuery begin queryPool query 1
afr_query vkCmdBeginQueryIndexedEXT begin queryPool query 1
afr_query vkCmdEndQuery end queryPool query 1
afr_query vkCmdEndQueryIndexedEXT end queryPool query 1
afr_query vkCmdResetQueryPool reset queryPool firstQuery queryCount
afr_query vkCmdCopyQueryPoolResults copy queryPool firstQuery queryCount flags
```

(`vkCmdWriteTimestamp*` under `WDB_AFR_TS=raw` is handled in the hook: the directive stays `both_timestamp`, and
`afr_note_both` is replaced by `afr_note_timestamp(wd_st, queryPool, query)`, which calls `afr_note_query(..., Write)` when
`ts_raw`, else `afr_note_both(kWhyTimestamp)`. So the emitted call for timestamps is `afr_note_timestamp`.)

**Readback hooks replace `afr_note_dst`.** For every `shared_host` command the emitter today writes
`if (wd_d == 0) afr_note_dst(wd_st, <dst>)`. It now writes
`if (wd_d == 0 && afr_hostread(<dst>)) afr_rb(wd_st, <the command's parameters after commandBuffer>);`
where `afr_hostread(VkBuffer)` is `dst && (wflags(as_wrapped(dst)) & kFlagHostRead)` (one byte test, as today) and
`afr_rb` is a set of hand-written overloads in `afr_results.cpp`, one per shape (declared in `runtime.h`):

```cpp
void afr_rb(CbState*, VkBuffer src, VkBuffer dst, uint32_t n, const VkBufferCopy* r);                       // vkCmdCopyBuffer
void afr_rb(CbState*, const VkCopyBufferInfo2* info);                                                       // vkCmdCopyBuffer2{,KHR}
void afr_rb(CbState*, VkImage src, VkImageLayout, VkBuffer dst, uint32_t n, const VkBufferImageCopy* r);    // vkCmdCopyImageToBuffer
void afr_rb(CbState*, const VkCopyImageToBufferInfo2* info);                                                // vkCmdCopyImageToBuffer2{,KHR}
void afr_rb(CbState*, VkQueryPool, uint32_t first, uint32_t count, VkBuffer dst, VkDeviceSize off,
            VkDeviceSize stride, VkQueryResultFlags flags);                                                 // vkCmdCopyQueryPoolResults
void afr_rb(CbState*, VkBuffer dst, VkDeviceSize off, VkDeviceSize size, uint32_t data);                    // vkCmdFillBuffer
void afr_rb(CbState*, VkBuffer dst, VkDeviceSize off, VkDeviceSize size, const void* data);                 // vkCmdUpdateBuffer
void afr_rb(CbState*, VkPipelineStageFlagBits, VkBuffer dst, VkDeviceSize off, uint32_t marker);            // vkCmdWriteBufferMarkerAMD
void afr_rb(CbState*, VkPipelineStageFlags2, VkBuffer dst, VkDeviceSize off, uint32_t marker);              // vkCmdWriteBufferMarker2AMD
```

If an overload's parameter list does not match a generated command exactly, the emitter passes the parameters by name
from a small per-command table in `mirror.py` (`AFR_RB_ARGS = {cmd: "param, param, ..."}`); a `shared_host` command without
an entry is a generator error (no silent fallback).

**Storage-descriptor rule.** `bound_sets` commands additionally emit `if (wd_d == 0) afr_note_sets(wd_st, <arr>, <n>);`
and every `*PushDescriptorSet*` command emits `if (wd_d == 0 && wd_uc.hostread_storage) afr_note_both(wd_st, afr::kWhyRbStorage);`
after its unwrap (hand-written `hw_vkCmdPushDescriptorSetWithTemplate*` does the same by hand). See 3.5.

`gen.py --check` must pass; the regenerated code is checked in (DESIGN.md).

### 3.3 Query hook

```cpp
enum class QueryOp : uint8_t { Begin, End, Reset, Copy, Write };
void afr_note_query(CbState* st, VkQueryPool pool, uint32_t first, uint32_t count, QueryOp op, VkQueryResultFlags flags);
```

1. `!g_afr_results` (mirror, `exec=both`, `WDB_AFR_RESULTS=off`): `afr_note_both(st, kWhyQueryOther)` and return: the same
   `kCbBoth` as Stage 2a (the why bit is informational there; routes are `Mirror`, flags are not read).
2. `QueryPoolExt* qx = query_ext(pool)` (section 4.1). Null (pool not covered: timestamp without `ts_raw`, performance,
   result-status, video, acceleration-structure types, or created while results were off): `afr_note_both(st,
   pool type == TIMESTAMP ? kWhyTimestamp : kWhyQueryOther)`, return.
3. Covered: append `AfrQueryUse{qx, first, count, op, wait = (flags & VK_QUERY_RESULT_WAIT_BIT) != 0, self = ...}` to
   `st->afr_rec->q` (created on first use), `st->afr_why |= kWhyQuery`. For `Copy`: `self = 1` iff every query of
   `[first, first+count)` was `End`ed earlier in this command buffer (checked against the uses already in the list, including
   those merged from secondaries; a sorted interval list `AfrCbRec::ended` maintained on each `End`). A copy with
   `self = 0` stores `qx->state = Cross` (atomic, release) at record time and logs `AFR_QUERY_CROSS ... why=record` once per
   pool (section 4.3). More than `kMaxCbQueryUses = 4096` uses: `afr_note_both(st, kWhyRecFull)`, stop appending.
4. `Write` (only with `ts_raw`): recorded as `End` of one query (a timestamp is begun and ended by one command).

### 3.4 Readback hooks

Each `afr_rb` overload:

1. `!g_afr_results`: `afr_note_both(st, kWhyRbUnpaired)`, return (Stage 2a behaviour: `kCbBoth`).
2. `RbTarget t; mem_rb_target(as_wrapped(dst), &t)` (memory.cpp, section 6.2). `t.state`:
   `Unpaired` -> `afr_note_both(st, kWhyRbUnpaired)`; `Shadow` -> `afr_note_both(st, kWhyRbShadow)`; return.
3. `Paired`: compute the footprint with the pure functions of `afr_results_logic.h` (section 5) relative to the buffer,
   clip it to `[0, t.req_size)` (a footprint that needs clipping is a malformed command: `kWhyRbUnsized`), add `t.bind_off`.
   Any footprint the functions cannot compute (unknown format, `VK_REMAINING_ARRAY_LAYERS`, multi-plane aspect, unknown query
   value count): `afr_note_both(st, kWhyRbUnsized)`, return.
4. Append the `AfrRange`s to `st->afr_rec->rb`, `st->afr_why |= kWhyRb`. More than `kMaxCbRanges = 4096` ranges:
   `afr_note_both(st, kWhyRecFull)`, stop appending (the ones already in the list stay: they are harmless when the command
   buffer runs on both, because both-run command buffers produce no B-record).

`vkCmdCopyQueryPoolResults` gets both hooks: `afr_note_query(... Copy ...)` from the `afr_query` directive and
`afr_rb(...)` when its destination is host-read.

### 3.5 Storage descriptors naming readback memory

vkd3d-proton gives readback buffers `STORAGE_BUFFER` usage and may write them from compute (research
`interframe-dependencies.md` section 2). Stage 2a routes such a command buffer owner-only and the CPU then reads stale bytes
with no error. P4 closes the descriptor-visible part, conservatively:

- `inherit_upload_flag` (runtime.h) also ORs `kFlagHostRead` from a buffer into a buffer view (no `ext` change for it).
- `storage_elems_check` (runtime.h): when `g_afr_results` and the descriptor type is `STORAGE_BUFFER{,_DYNAMIC}` or
  `STORAGE_TEXEL_BUFFER` and the resource carries `kFlagHostRead`: on a set, `wflags_or(set, kFlagHostRead)` (on a descriptor
  set wrapper the bit means "holds a storage descriptor naming host-read memory"; sticky, never cleared); for push descriptors
  (`set == nullptr`) set `c.hostread_storage = true` (`UnwrapCtx` gains `mutable bool hostread_storage = false`).
  Copies (`storage_copy_check`): a source set with the bit gives the destination the bit.
- `afr_note_sets(st, sets, n)`: any set with `kFlagHostRead` -> `afr_note_both(st, kWhyRbStorage)`.

Writability (WP11b's `NonWritable` reflection) is deliberately not consulted: one flag test per set per bind, and the
counter tells the two-card run whether this matters (risk R3).

### 3.6 Secondaries

`afr_note_secondaries` additionally: `st->afr_why |= s->afr_why`, and appends the secondary's `afr_rec->q` (re-running the
`self` / `ended` bookkeeping in primary order) and `afr_rec->rb` to the primary's record (cap rules as above). An unknown
secondary keeps today's `kCbBIncomplete`.

### 3.7 Image formats for `vkCmdCopyImageToBuffer`

`hw_vkCreateImage` (memory.cpp) stores the image format in `Wrapped::reserved` (unused for images today; fences and semaphores
use it for `wr_bits`): `reserved = format <= 0xFFFE ? format : 0`. Swapchain image wrappers (`hw_vkGetSwapchainImagesKHR`) get
the swapchain's `imageFormat` the same way (kept in `SwapchainExt`, new field `VkFormat format`). `0` means unknown ->
`kWhyRbUnsized`. Extension formats above `0xFFFE` (multi-plane, ASTC HDR, ...) are therefore unsized: acceptable (readbacks
of such images are rare and are counted).

---

## 4. Queries

### 4.1 Per-pool state

`post_create vkCreateQueryPool afr_on_create_query_pool` (overrides). The hook (afr_results.cpp), when `g_afr_results`, the
device's `ResDev::on`, and the type is covered (OCCLUSION, PIPELINE_STATISTICS, TRANSFORM_FEEDBACK_STREAM_EXT,
PRIMITIVES_GENERATED_EXT, MESH_PRIMITIVES_GENERATED_EXT; TIMESTAMP only with `ts_raw`), allocates:

```cpp
struct QSlot {
    std::atomic<uint8_t> owner{kOwnNone};  // kOwnNone 0 | kOwnA 1 | kOwnB 2 | kOwnBoth 3: full-variant executors of its last End
    std::atomic<uint8_t> reset{0};         // bit d: reset on device d and not begun there since (kResetA 1, kResetB 2)
    std::atomic<uint64_t> seq{0};          // ResDev seq of the submit whose B-only End set owner = kOwnB (0 otherwise)
};
struct QueryPoolExt {
    MDev* md; VkQueryType type; VkQueryPipelineStatisticFlags stats; uint32_t count;
    uint8_t values;                        // values per query (5.3 query_values), 0 = unknown
    std::atomic<uint8_t> state{Probation}; // Probation | Owned | Cross
    std::atomic<uint64_t> first_frame{UINT64_MAX};  // AFR frame of the first submit that used it
    std::atomic<bool> cross_logged{false};
    std::unique_ptr<QSlot[]> q;            // count entries
};
```

`Wrapped::ext` of the `VkQueryPool` wrapper; `objects.cpp wrapped_ext_free` gains `case WrapType::VkQueryPool:
afr::query_pool_free(w)`. If the pool was created with `VK_QUERY_POOL_CREATE_RESET_BIT_KHR` (maintenance9, if allowed) every
slot starts with `reset = kResetA | kResetB`. All `QSlot` and `state` writes happen under `ResDev::mu` (the submit plan);
reads in `vkGetQueryPoolResults` are relaxed atomic loads without the lock.

### 4.2 Owner tracking at submit (inside the submit plan, section 7.2, in submission order)

For each command buffer in plan order, with `D` = the set of devices that run its **full** variant (from the routing decision
after dynamic reasons), for each `AfrQueryUse u` in record order:

| op | effect for each query q of the use |
|---|---|
| `Reset` | `q.reset |= D` |
| `Begin` | for each d in D without `q.reset & d`: request a **reset fill** on d (7.4); then `q.reset &= ~D` |
| `End` / `Write` | `q.owner = D == {A,B} ? kOwnBoth : D == {A} ? kOwnA : kOwnB`; `q.seq = (owner == kOwnB) ? plan.seq : 0` |
| `Copy` | hazard check (4.3) |

A use whose pool has `state == Probation` or `Cross` makes the whole command buffer run on both (dynamic reasons
`kWhyQueryProbation` / `kWhyQueryCross`), so `D = {A,B}` before the table is applied. Probation ends when
`md.afr->frame >= first_frame + kQueryProbationFrames` (`kQueryProbationFrames = 2`); the plan then stores `Owned`
(unless `Cross`). `first_frame` is set at the first plan that sees the pool.

Rationale for probation: vkd3d-proton resolves queries with `vkCmdCopyQueryPoolResults(WAIT)`, possibly in a later command
list (research `interframe-dependencies.md`, `command.c:5373`); running a pool's first frames on both devices lets
`self = 0` copies flag the pool `Cross` before any query of it executes on one device only, which keeps the hazard of 4.3
to pools whose cross-device use starts late.

### 4.3 Copy hazard and the availability fill

For a `Copy` use with sources S and devices D: for each d in D and each q in S with `q.owner` in {kOwnA, kOwnB} and
`q.owner != d`: device d would read a query it never executed (since its last reset). With `wait` this is a GPU wait that
never ends (hang, or instant device loss on AMD per vkd3d-proton); without `wait` the copy writes undefined/absent values.
Action:

- the pool becomes `Cross` (log `AFR_QUERY_CROSS dev=D<n> pool=0x<h> type=<t> why=submit` once per pool, INFO);
- with `wait`: request an **availability fill** of those queries on device d (7.4): `vkCmdResetQueryPool(q,1)`,
  `vkCmdBeginQuery(q)` / `vkCmdBeginQueryIndexedEXT(q, 0)` for transform feedback, `vkCmdEndQuery(q)`; the copy on d then
  reads zeros. Counted `q_fill_avail`; the frame on d sees zeros for that pool once.
- without `wait`: nothing is injected (no hang possible); counted `q_cross_nowait`.

`kOwnNone` sources (never executed since pool creation) and `kOwnBoth` are never a hazard.

### 4.4 `vkGetQueryPoolResults` (hand-written)

`hw vkGetQueryPoolResults` in the overrides (the generated A-only `query`-class function goes away). In `afr_results.cpp`:

```
hw_vkGetQueryPoolResults(device, pool, first, count, dataSize, pData, stride, flags):
  md = md_of_device(device); w = checked(pool)
  if !md || !w: same results/drops as the generated code (NoState / BadMagic -> VK_ERROR_UNKNOWN)
  qx = query_ext(w)
  if !qx: return A(first, count, dataSize, pData, flags)                          // Stage 2a path, byte-identical
  runs = split_query_runs(owners of [first, first+count), b_usable)              // pure, 5.4
  for each run (q0, n, dev):
     off = (q0 - first) * stride; ds = last run ? dataSize - off : n * stride
     dev == A:    r = A's GetQueryPoolResults(real[0], q0, n, ds, pData+off, stride, flags)
     dev == B:    r = b_query_read(md, qx, q0, n, ds, pData+off, stride, flags)
     dev == Lost: r = lost_fill(...)                                              // see below
     acc = combine_query_result(acc, r)                                           // pure, 5.4
  return acc
```

- **Runs.** Owner `kOwnB` with B usable -> B; `kOwnB` with B not usable (degraded / lost) -> Lost; anything else -> A.
  Statistics: `q_get` per call, `q_get_b` per call with at least one B run, `q_get_split` per call with more than one run.
- **`b_query_read`.** Gated `md->b_usable()`, `BSanctioned`, `dtab(md, 1)`.
  - No `WAIT_BIT`: one B call with the application's flags (`VK_NOT_READY` passes through).
  - `WAIT_BIT`: `seq = max(q.seq)` over the run. If the ring still holds the B-record with that `seq` and it has a layer
    fence (7.3): wait for that fence on B with `sync::bounded_wait` (slices, limit `md.wait_limit_ns`), then one B call with
    the application's flags (now cannot block). If the record is retired (fence signalled earlier): one B call with the
    application's flags. If the record exists without a fence (fence creation failed): poll B with
    `flags & ~(WAIT_BIT | PARTIAL_BIT)` every 200 us (first 20 polls `sched_yield`) until `VK_SUCCESS`, bounded by
    `md.wait_limit_ns`. Counted `q_wait_b`, `q_poll_b`; the wait time feeds `q_wait_b_us_max`.
  - Timeout or B error: `b_fail(md, "vkGetQueryPoolResults", "query_pool 0x<h>", timeout ? "query_wait_timeout" : "b_error",
    r, VK_SUCCESS)` (exported `fail_b`); under `degrade` the run is then answered by `lost_fill`; under `lost` the call
    returns `VK_ERROR_DEVICE_LOST`.
- **`lost_fill`** (B gone, results of a B-only execution can never arrive): with `WAIT_BIT`, zeros for every value and
  availability (and status) word = 1 if `WITH_AVAILABILITY` / `WITH_STATUS`, result `VK_SUCCESS`; without `WAIT_BIT`, zeros
  plus availability 0 when `WITH_AVAILABILITY`, otherwise nothing written, result `VK_NOT_READY`. Counted `q_lost` (queries);
  `AFR_QUERY_LOST dev=D<n> pool=0x<h> first=<q> count=<n> wait=<0|1>` WARN the first time per device, DEBUG after.
  Re-executing the query (now on A, AFR off) makes it an A run again.
- Element sizes come from `query_values` (5.3); writing zeros needs them; a pool with `values == 0` cannot be lost-filled ->
  return `VK_NOT_READY` / under `WAIT_BIT` `VK_ERROR_DEVICE_LOST` after logging ERROR (does not occur for covered types).

### 4.5 `vkResetQueryPool` (host reset; hand-written)

`hw vkResetQueryPool` (and the `EXT` alias if generated separately). Behaviour as the generated action (A then B, gated by
`b_live`, `BSanctioned`, B failure through D1), plus: when `query_ext(pool)`, under `ResDev::mu`, for each query
`reset = kResetA | (B reset done ? kResetB : 0)`, `owner = kOwnNone`, `seq = 0`.

### 4.6 What the application observes

- Results of a query come from the device that executed its last `End` (or both, then A). Partial ranges spanning devices
  work. Availability words are written by the device that answers that run.
- `WAIT_BIT` on a B run never blocks longer than `WDB_WAIT_LIMIT_MS`; expiry is D1 (`MIRROR_B_DEGRADED reason=query_wait_timeout`).
- `vkCmdCopyQueryPoolResults` in a command buffer routed to one device copies that device's results; a pool used across
  devices becomes `Cross` (both devices execute every command buffer that uses it from then on).
- `vkGetCalibratedTimestamps*` stays A-only (generated `query` class), unchanged.

---

## 5. Pure logic (`src/layer/mirror/afr_results_logic.h`, unit-tested in `tests/unit/test_afr_results.cpp`)

No Vulkan objects (only Vulkan enums / structs as plain data), no layer state.

### 5.1 Ranges

```cpp
struct Span { uint64_t off, len; };                    // contiguous bytes
struct StridedRange { uint64_t off, len, pitch; uint32_t count; };  // count rows of len bytes at off + i*pitch
// Writes `out` = row i of r minus the union of `masks` (each a StridedRange). Returns the number of spans; spans are
// sorted, disjoint, within the row. `cap` bounds out; on overflow returns cap + 1 (caller treats the row as fully masked
// and counts rb_mask_overflow, which errs towards not copying).
size_t subtract_row(const StridedRange& r, uint32_t row, const StridedRange* masks, size_t nmasks, Span* out, size_t cap);
bool overlaps(const StridedRange& a, const StridedRange& b);   // exact, by row enumeration bounded by min(count) * 2
```

### 5.2 Footprints

```cpp
struct Footprint { StridedRange r[kMaxFootprintSlices]; uint32_t n; bool ok; };  // kMaxFootprintSlices = 64
Footprint fp_buffer_copy(const VkBufferCopy& c);                                    // {dstOffset, size, 0, 1}
Footprint fp_fill(uint64_t off, uint64_t size, uint64_t buf_size);                  // WHOLE_SIZE: (buf_size - off) & ~3
Footprint fp_update(uint64_t off, uint64_t size);
Footprint fp_marker(uint64_t off);                                                  // 4 bytes
Footprint fp_query_copy(uint64_t off, uint64_t stride, uint32_t count, uint32_t values, VkQueryResultFlags f);
//   bytes per query = (values + ((f & (WITH_AVAILABILITY | WITH_STATUS_KHR)) ? 1 : 0)) * ((f & 64_BIT) ? 8 : 4);
//   {off, bytes, stride, count}; values == 0 -> !ok
Footprint fp_buffer_image_copy(const VkBufferImageCopy& c, VkFormat fmt);
//   texel = copy_texel_bytes(fmt, aspect) (block size for compressed formats), block extent (bw, bh) from vk_format_utils;
//   rowLength = bufferRowLength ? : imageExtent.width; imageHeight = bufferImageHeight ? : imageExtent.height;
//   row_bytes = ceil(width / bw) * texel; row_pitch = ceil(rowLength / bw) * texel;
//   rows = ceil(height / bh); slice_pitch = ceil(imageHeight / bh) * row_pitch;
//   slices = imageExtent.depth * layerCount; one StridedRange {bufferOffset + s * slice_pitch, row_bytes, row_pitch, rows}
//   per slice; slices > kMaxFootprintSlices -> one range per slice still required: !ok (unsized). layerCount ==
//   VK_REMAINING_ARRAY_LAYERS, fmt == 0, multi-plane format or plane aspect, texel == 0 -> !ok.
uint32_t copy_texel_bytes(VkFormat fmt, VkImageAspectFlags aspect);
//   depth aspect: D16 2, X8_D24 / D24S8 / D32 / D32S8 4; stencil aspect 1; colour: vkuFormatElementSize; else 0
```

`buf_size` for `fp_fill` is the buffer's requirement size (`RbTarget::req_size`): a `VK_WHOLE_SIZE` fill may therefore
cover the alignment padding at the end of the buffer's footprint; that padding belongs to no other resource (resources
occupy `[bind offset, bind offset + requirements size)`), so copying B's bytes there is harmless.

### 5.3 Queries

```cpp
uint32_t query_values(VkQueryType t, VkQueryPipelineStatisticFlags stats);
//   OCCLUSION 1, PIPELINE_STATISTICS popcount(stats), TIMESTAMP 1, TRANSFORM_FEEDBACK_STREAM_EXT 2,
//   PRIMITIVES_GENERATED_EXT 1, MESH_PRIMITIVES_GENERATED_EXT 1, else 0
bool query_type_covered(VkQueryType t, bool ts_raw);
```

### 5.4 Result runs

```cpp
enum class RunDev : uint8_t { A, B, Lost };
struct QueryRun { uint32_t first, count; RunDev dev; };
// owners[i] for query first+i; maximal runs of equal RunDev (kOwnB -> B or Lost by b_usable, else A).
size_t split_query_runs(const uint8_t* owners, uint32_t n, uint32_t first, bool b_usable, QueryRun* out, size_t cap);
VkResult combine_query_result(VkResult acc, VkResult r);   // error > VK_NOT_READY > VK_SUCCESS; the first error wins
```

### 5.5 Ring bookkeeping helpers

`struct RecKey { uint64_t seq; uint16_t cb; };` ordering (seq, cb). `bool later(RecKey a, RecKey b)`. Retire rule as a pure
function over a small vector of `{kind, delivered, fence_done, key}` (7.6), so the head-of-line logic is tested.

---

## 6. Readback memory: pairing (memory.cpp / memory.h)

### 6.1 Allocation

`MemExt` gains:

```cpp
bool rb_paired = false;            // results on, readback or refused class, A and B both mapped whole
uint8_t* rb_map[2] = {nullptr, nullptr};  // persistent whole mappings of A's and B's real memory (rb_paired only)
std::atomic<bool> rb_app_mapped{false};   // the application has it mapped (bookkeeping only)
```

In `hw_vkAllocateMemory`, after the `MemExt` is built and the class is known: if `afr::results_on(*md)` and
`(x->readback || x->refused)` and not `no_tracker`, and the B allocation exists (`w->mask & kMaskB`, `md->b_usable()`):
`MapMemory(A, mem[0], 0, VK_WHOLE_SIZE, 0, &rb_map[0])`, then B (`BSanctioned`, `dtab(md,1)`). Either failing: unmap what was
mapped, `rb_paired = false`, `res.pair_fail++`, `AFR_RB_PAIR_FAIL alloc=<id> type=<i> size=<n> side=<a|b> vk=<r>` (WARN once
per process, DEBUG after). Success: `rb_paired = true`, `res.pairs++`. `MIRROR_MEM_ALLOC` (DEBUG) gains ` rb_paired=<0|1>`
(appended field).

### 6.2 API for afr_results.cpp

```cpp
struct RbTarget { void* alloc; uint64_t bind_off, req_size; enum : uint8_t { Unpaired, Shadow, Paired } state; uint32_t id; };
bool mem_rb_target(const Wrapped* buf, RbTarget* out);   // buf carries kFlagHostRead; false if no BufExt / MemExt
// Copies `n` spans of allocation `alloc` from B's mapping to A's: one vkInvalidateMappedMemoryRanges on B (atom-aligned,
// clipped, when B's side is not coherent), the memcpys, one vkFlushMappedMemoryRanges on A (when A's side is not coherent).
// Gated b_usable / BSanctioned / dtab. Returns bytes copied, or -1 when B is not usable (nothing copied).
int64_t mem_rb_copy(MDev& md, void* alloc, const Span* spans, size_t n);
```

`note_bind`: a buffer bound to non-upload memory still gets `kFlagHostRead` exactly as today (addendum 2's rule when the
reviewers land it; P4 does not change which buffers get the flag) and **now also a `BufExt`** with `mem`, `bind_off`,
`req_size` (as for upload buffers) so that `mem_rb_target` can resolve it. `mem_rb_target` maps: `x->shadowed` -> `Shadow`;
`x->rb_paired` -> `Paired`; anything else -> `Unpaired`.

### 6.3 Map / unmap / flush / invalidate / free

- `hw_vkMapMemory` / `map2`: for `rb_paired` allocations return `rb_map[0] + offset` without calling the driver (A stays
  mapped whole by the layer for the allocation's life); store `rb_app_mapped = true`. The pointer satisfies
  `minMemoryMapAlignment` exactly as the driver's would (the driver's whole-mapping base is aligned; `+ offset` is what the
  driver returns for an offset map). `VK_MEMORY_MAP_PLACED_BIT_EXT` cannot occur (`map_memory_placed` is hidden, D5).
- `hw_vkUnmapMemory` / `unmap2`: for `rb_paired`, `rb_app_mapped = false`, no driver call.
- `ranges` (flush / invalidate): unchanged (forwarded to A on A's real handles: valid, A is mapped).
- `hw_vkFreeMemory`: before anything else for an `rb_paired` allocation, `afr::results_alloc_freed(*md, x)` (drops every
  range of the allocation from the ring and the marks' records under `ResDev::mu`, counted `rb_dropped_freed`); then as today.
  The driver unmaps implicitly at free (A now, B with its possibly deferred free, invariant 22).

With results off nothing in 6.1-6.3 happens (F14).

---

## 7. Submit, records, delivery (`afr_results.cpp`, `sync.cpp`)

### 7.1 Per-device state

```cpp
struct RbRangeEntry { void* alloc; StridedRange r; RecKey key; };
struct ResRec {
    uint64_t seq;          // the submit's ResDev::seq
    uint8_t qslot;         // index into ResDev::queues
    uint8_t kind;          // RecB (ranges written by B-only command buffers; carries the B fence) | RecA (mask: ranges A wrote)
    uint8_t state;         // Reserved | Submitted | Dropped
    bool delivered;        // RecB: copied into A (or nothing to copy)
    bool fence_done;       // RecB: the layer fence was seen signalled (or there is none and delivery happened)
    VkFence b_fence;       // RecB: on B, from the internal fence pool; null if it could not be made
    uint32_t r0, nr;       // slice of the range ring
    uint32_t nq;           // covered query Ends executed B-only in this submit (informational)
};
struct ResMark { const Wrapped* obj; uint64_t value; uint64_t seq; uint8_t qslot; uint8_t kind; };  // Fence | Timeline
struct ResDev {
    std::mutex mu;                       // leaf lock; may be taken under bq_mutex (submit), never the reverse
    bool on, late, ts_raw;
    uint64_t seq = 0;                    // incremented once per owner-route submit plan
    Ring<ResRec> recs;                   // capacity WDB_TEST_AFR_RING or 256, preallocated at device_created
    Ring<RbRangeEntry> ranges;           // capacity 16384, preallocated
    FixedVec<ResMark> marks;             // capacity 256, preallocated
    struct Q { VkQueue a; } queues[16]; uint8_t nqueues;   // qslot = index; > 16 queues: the 17th+ share slot 15 (documented)
    FillPools fills;                     // 7.4
};
```

`AfrDev` gains `ResDev* res = nullptr` (afr.h); created in `afr::device_created` when results are on, destroyed in
`afr::device_destroying` after the B drain (returns or parks every fence, drops every record).

### 7.2 The submit plan

`sync.cpp submit_impl` today calls `b_cb_for` per device per command buffer. P4 introduces one plan per submit, made
**once, before the device loop**, so both halves use the same decisions:

```cpp
struct CbRun { uint8_t a, b; };          // 0 none, 1 full (P3 adds 2 = xfer)
struct SubmitPlan {
    CbRun* run;          // per application command buffer, flattened in batch order; null for Route::Mirror
    FillReq* fills; uint32_t nfills;     // (cb index, device, command buffer to insert before it)
    uint64_t seq;
    int32_t rec_b, rec_a;                // ring indices reserved for this submit, -1 none
};
VkResult afr::plan_submit(MDev& md, afr::Route route, bool b_half, int kind, uint32_t n, const void* subs,
                          const QueueEntry& qe, VkFence app_fence, SubmitPlan* out, UnwrapCtx& c);
```

- `Route::Mirror`: `out->run = nullptr`; `build_submit1/2` take today's path (`b_cb_for` with `d == 0` returning the app
  handle without a lookup): **F1 byte-for-byte**.
- Owner route, results off (`!md.afr->res`): plan computes `run` with today's `cb_runs_on` per command buffer (identical
  decisions to Stage 2a; one lookup per command buffer instead of two).
- Owner route, results on, under `ResDev::mu`:
  1. `poll_locked(md)` (7.6): non-blocking reap of the ring head.
  2. `seq = ++res.seq`.
  3. For each command buffer i in batch order: `st`, `f = st->afr`, `why = st->afr_why`, `rec = st->afr_rec`;
     `dyn = pool_dyn_reasons(rec)` (`kWhyQueryProbation` / `kWhyQueryCross` from 4.2); `f_eff = f | (dyn ? kCbBoth : 0)`;
     `b_ok` as today; `run_a = cb_runs_on(route, 0, f_eff, b_ok)`, `run_b = cb_runs_on(route, 1, f_eff, b_ok)`.
     If `run_b && !run_a && rec && (rec->rb.size() || has_end_uses(rec))` and the ring cannot take the ranges (and one record):
     `f_eff |= kCbBoth`, `dyn |= kWhyRingFull`, recompute. Apply 4.2 / 4.3 with D = {run_a ? A}, {run_b ? B}.
     Ranges: B-only -> append to the submit's RecB slice with key (seq, i); full on A and the ring holds an undelivered RecB
     (including this submit's) -> append to the submit's RecA slice (masks). Both-run command buffers with ranges and no older
     undelivered RecB -> nothing.
     Statistics for render command buffers (`f & kCbRender`) that end up `run_a && run_b`: for every bit of
     `(why | dyn) & kWhyForcingMask`, `both_<reason>++` (section 9); `res_cbs_b++` for a render command buffer that runs
     B-only and has `kWhyQuery | kWhyRb`.
  4. If a RecB slice exists, the RecB is `Reserved`. **Marks**: if the queue's slot has an undelivered RecB with `seq' <= seq`
     (this one included): a `Fence` mark for `app_fence` (if any), and a `Timeline` mark `(sem, value)` for every timeline
     semaphore the submit signals (any batch; `VkTimelineSemaphoreSubmitInfo` / `VkSemaphoreSubmitInfo::value`; binary
     semaphores are ignored: the host cannot wait on them). Marks full: drop the oldest mark (`rb_mark_overflow++`; that
     object then gets no mandatory delivery, only the later points).
- Fill requests (4.2 / 4.3) are collected under the lock and recorded **after** it is released (7.4).
- Arrays come from the thread arena (`c.alloc`): no heap in the submit path (F9) except the fill command buffers (7.4).

`build_submit1/2` read `plan.run[i]` instead of calling `b_cb_for`'s `cb_runs_on`; the AFR counters (`afr_exec`,
`afr_skipped`, `cbs_both`, `cbs_b_incomplete`) are computed from the plan exactly as `b_cb_for` computes them today.
Fill command buffers are inserted immediately before command buffer i in device d's batch.

**Commit.** After A's submit returned success: RecA `Submitted`. In the B half, under `bq_mutex(qe.b)`, after B's
`QueueSubmit` returned success: if a RecB exists, `take_internal_fence(md, &f)` and `QueueSubmit(qe.b, 0, nullptr, f)` (an
empty batch: the fence signals when everything before it on that queue is done); RecB `Submitted` with `b_fence = f`
(null if the fence or the empty submit failed: `rb_no_fence++`; an empty-submit failure is a B failure through `b_fail`).
B half skipped or failed: RecB `Dropped` (`rb_lost` += ranges; `AFR_RB_LOST dev=D<n> seq=<s> reason=<b_unusable|b_submit>`
WARN first time, DEBUG after); the queries it carried keep `owner = kOwnB` and answer through Lost (4.4). A failure returns
the application's error as today; the reserved records become `Dropped` without counting.

Records and marks are written **before** the real submits (under `ResDev::mu` in the plan), so a wait on the submit's
fence from another thread can never miss them; a record only becomes deliverable when `Submitted`.

### 7.3 Delivery

```cpp
enum class Trigger : uint8_t { Wait, Status, Sem, Idle, Present, Event, Poll, Free };
void afr::results_deliver(MDev& md, uint8_t qslot_or_all, uint64_t seq_limit, Trigger t);  // mandatory: no B wait
void afr::results_poll(MDev& md, Trigger t);                                             // opportunistic, non-blocking
```

`deliver_locked(rec)`: for each range entry of the RecB: `for row in 0..count-1`: `subtract_row(row, masks)` where masks
are all range entries in the ring (RecA or RecB, any state except `Dropped`) on the same `alloc` with a later key;
`mem_rb_copy(md, alloc, spans)`; bytes masked go to `rb_masked_bytes`. `delivered = true`; `rb_delivered++`,
`rb_delivered_bytes += n`, `rb_flush_<trigger>++`, `rb_copy_us_max`. `mem_rb_copy` returning -1 (B gone): the record
becomes `Dropped`, counted `rb_lost`. DEBUG:
`AFR_RB_DELIVER dev=D<n> seq=<s> q=<slot> trigger=<t> ranges=<n> bytes=<n> masked=<n> copy_us=<n>`.

Mandatory points (the application's call has proven the work finished **on both devices**, so no B wait is needed; the
copy happens before the call returns):

| Call | When | Delivers |
|---|---|---|
| `vkWaitForFences` | `Satisfied` with `r.b_used` or no fence participated on B | for each fence done on both (wait-all: all; wait-any: those with A `GetFenceStatus == SUCCESS` and, if they take part on B, B `GetFenceStatus == SUCCESS`): marks of that fence -> `results_deliver(slot, mark.seq, Wait)`; marks removed |
| `vkGetFenceStatus` | returns `VK_SUCCESS` after B also succeeded (or B does not take part) | same, `Status` |
| `vkWaitSemaphores(KHR)` | `Satisfied` | for each semaphore reached on both (wait-all: all; any: those whose A and B counters are `>=` their value), marks `(sem, value' <= value)` -> deliver, `Sem` |
| `vkGetSemaphoreCounterValue(KHR)` | returns `VK_SUCCESS` with value v | marks `(sem, value' <= v)`, `Sem` |
| `vkQueueWaitIdle` | `idle_b_after_a` succeeded | everything on that queue's slot, `Idle` |
| `vkDeviceWaitIdle` | succeeded | everything, `Idle` |
| present (B-owned frame) | after B's copy-out fence was waited successfully (Stage 2a: `afr::handover` after step 2; P1: the present thread after its CPU wait) | everything on the present queue's slot with `seq <= present_seq` (taken by `results_seq_now(md)` in the application's present call), `Present`; skipped under `WDB_TEST_AFR_RB_LATE=1` |

Each of these checks `ResDev` emptiness first with one relaxed atomic load (`res.undelivered`), so with nothing pending the
cost is that load. After every mandatory delivery `results_poll(md, t)` runs too.

Opportunistic (`results_poll`): for each `Submitted`, undelivered RecB with a fence: `GetFenceStatus(B)` (gated,
sanctioned); signalled -> `fence_done = true` and, unless `late`, `deliver_locked`. Called from: `plan_submit` (start),
every `vkQueuePresentKHR` (A-owned frames included), `vkAcquireNextImage*KHR` (after A's acquire), `vkGetEventStatus`
when A reports `VK_EVENT_SET` (section 7.5), and after every mandatory delivery. **Opportunistic delivery (poll and the
present point) requires that no device's xfer variant writes a `kFlagHostRead` destination** (interface I3 with P3): the
poll only proves B finished, not that A finished. If P3 cannot guarantee it, `results_poll` only reaps fences
(`fence_done`) and the present point is skipped; mandatory points stay correct because they prove A finished too.

### 7.4 Fill command buffers (queries)

`FillPools` (afr_results.cpp, created on first use): per device d and queue family, one command pool (A: `md.tab[0]`,
each command buffer passed through `DeviceData::set_loader_data`, invariant H7 as for the handover; B: `dtab(md,1)` and
`prepare_icd_dispatchable`). A fill command buffer is allocated, begun (`ONE_TIME_SUBMIT`), records the fills of one
(cb index, device) pair (`vkCmdResetQueryPool` per query for reset fills; reset + begin + end for availability fills; real
handles of device d), ended, and inserted before the application's command buffer. It is kept until device destroy (never
reused: at most `kMaxFills = 64` per device). Each one logs
`AFR_QUERY_FILL dev=D<n> device=<a|b> kind=<reset|avail> pool=0x<h> queries=<n> seq=<s>` (INFO). Counted `q_fill_reset`,
`q_fill_avail`.

Failure (cap reached, no `set_loader_data`, allocation or recording failure, a pipeline-statistics pool with graphics bits
on a queue family without graphics): `AFR_QUERY_FILL ... result=failed reason=<r>` (ERROR); the command buffer is then
**not run on the device that lacks the queries** (its `CbRun` for that device becomes none, so no read of a never-written
query can happen), and `turn_off(md, OffReason::Internal)` stops AFR from the next frame. One glitched frame, never a hang.

### 7.5 `vkGetEventStatus` (hand-written)

`hw vkGetEventStatus` in the overrides. Exactly the generated behaviour (both devices, `worse`, A's status wins), plus: if
`md.afr && md.afr->res` and A returned `VK_EVENT_SET`, `results_poll(md, Event)`. The status returned is unchanged (D5:
events stay both). See objection 3 for why the status is not delayed.

### 7.6 Retirement and B fences

`poll_locked` retires from the ring head while the head is: `Dropped`; or `RecA` with no older undelivered `RecB`; or
`RecB` with `delivered && (fence_done || !b_fence)`. A retired RecB returns its fence with `give_internal_fence` (signalled:
reset and pooled). Marks whose seq is below every undelivered RecB of their slot are removed. A RecB whose fence is
still unsignalled at device destroy is handled by the drain (B idle first); after a degrade its fence is parked
(`park_internal_fence`, never recycled, addendum 5). Query lookups (`seq` -> record) binary-search the ring by seq; a
seq older than the head is "retired" (done).

### 7.7 Device destroy, degrade

- `afr::device_destroying`: after the B drain, `results_device_idle` (delivers what is deliverable), then drops the rest,
  returns / parks fences, frees `FillPools` (A pools destroyed, B pools through `b_defer`), deletes `ResDev`.
- B degraded or lost (`!md.b_usable()` seen at any delivery): every undelivered RecB becomes `Dropped` (`rb_lost` +=
  ranges, one `AFR_RB_LOST ... reason=b_unusable`), fences parked. The application reads the bytes A has (stale for
  those frames): the "one bad frame" of the degrade policy, never an error, never a hang.

### 7.8 Locks and threads

- `ResDev::mu` is a leaf. Taken: in `plan_submit` (application's submit thread; `bq_mutex` not held yet), in the B-half
  commit (under `bq_mutex(qe.b)`, so order `bq_mutex -> ResDev::mu`), in deliveries and polls (no other layer lock held;
  P1's present thread calls `results_deliver` **before** taking `aq_mutex`), in `results_alloc_freed`, in
  `hw_vkResetQueryPool`. Under `ResDev::mu` the code calls only B/A `GetFenceStatus`, `InvalidateMappedMemoryRanges`,
  `FlushMappedMemoryRanges` and `memcpy`; never a queue operation, never `bq_mutex` / `aq_mutex`. Order overall:
  `aq_mutex -> bq_mutex -> ResDev::mu` (D1 extended).
- Every delivery of a given record happens once (flag under the lock); two threads proving the same work wait for each
  other on the lock, so the second one returns only after the copy is complete.
- The copy may run on the present thread while the application reads the same bytes on another thread. It never happens
  earlier than the GPU write would have happened natively (it follows B's completion), and masking (7.3) prevents it from
  overwriting bytes a later frame wrote; an application that reads a range while a GPU write to it may be in flight races
  natively too.

---

## 8. Interaction with other packages (interfaces)

### Offered by P4

- **I1 `afr::results_seq_now(MDev&) -> uint64_t`** and **`afr::results_deliver(md, qslot, seq, Trigger::Present)`**,
  **`afr::results_qslot(MDev&, VkQueue a) -> uint8_t`**: P1 stores `results_seq_now` and the slot in each present record
  (in the application's call) and calls `results_deliver` on the present thread after its CPU wait for B's copy-out fence,
  before taking `aq_mutex`. P4 itself wires the Stage 2a `afr::handover` the same way.
- **I2 `afr::results_poll(MDev&, Trigger)`**: P1 calls it on the present thread after each record (A-owned too).
- **I4 `afr::SubmitPlan` / `CbRun` and `afr::plan_submit`**: the single per-submit routing decision; P3 extends `CbRun`
  with `2 = xfer` for the non-owner (the plan already says which device runs the full variant).
- **I5 `afr::kWhy*`, `afr::why_name`, `CbState::afr_why`**: P5 (recon, D6) reports "command buffers forced both and why"
  from these bits; they are set in every mode (including mirror and record-only B), so a one-card Darktide recon run already
  shows the breakdown before AFR can run there.
- **I6 `afr::query_owner(const Wrapped* pool, uint32_t q) -> uint8_t`**: the last executor, for P7's dependency tracker.
- **I7 `afr_xfer_skip_dst(VkBuffer)`** (runtime.h inline): true for a `kFlagHostRead` destination while `g_afr_results`;
  P3 uses it to leave such transfers out of the xfer variant.

### Needed by P4

- **I3 from P3 (xfer variant):** the xfer variant contains no query command (`vkCmdBeginQuery*`, `vkCmdEndQuery*`,
  `vkCmdResetQueryPool`, `vkCmdCopyQueryPoolResults`, `vkCmdWriteTimestamp*`) and no transfer whose destination satisfies
  `afr_xfer_skip_dst`. Without the first, a non-owner can read a never-written query (hang); without the second,
  opportunistic delivery is unsafe (7.3).
- **From P1 (present thread):** calls of I1/I2 as described; `aq_mutex` is not held during delivery.
- **From sync.cpp (whoever lands first, P1 or P4):** `take_internal_fence`, `give_internal_fence`, `park_internal_fence`
  exported through `state.h` (today `take_fence` / `give_back_fence` are file-local; addendum 5: never pushed onto the
  consume list).
- **From the reviewers' Stage 2a fixes:** addendum 2's `kFlagHostRead` rule. P4 works with either rule; with addendum 2
  lavapipe `shadow_cached` buffers carry `kFlagHostRead` and resolve to `Shadow` (`both_rb_shadow`).

---

## 9. Statistics and log lines

### 9.1 `AFR_RESULTS` (INFO, next to every `AFR_STATS` line, only for a device with `ResDev`; cap-exempt)

Process-wide counters in `afr::ResStats` (atomics, relaxed), printed by `afr::log_stats` after `AFR_STATS`:

```
AFR_RESULTS why=<periodic|forced|destroy> results=<on|off> pairs=<n> pair_fail=<n>
 res_cbs_b=<n> rb_recs=<n> rb_ranges=<n> rb_bytes=<n> rb_delivered=<n> rb_delivered_bytes=<n> rb_masked_bytes=<n>
 rb_lost=<n> rb_dropped_freed=<n> rb_no_fence=<n> rb_mark_overflow=<n> rb_mask_overflow=<n> rb_undelivered=<n>
 rb_flush_wait=<n> rb_flush_status=<n> rb_flush_sem=<n> rb_flush_idle=<n> rb_flush_present=<n> rb_flush_event=<n>
 rb_flush_poll=<n> rb_copy_us_max=<n>
 q_pools=<n> q_ends_b=<n> q_get=<n> q_get_b=<n> q_get_split=<n> q_wait_b=<n> q_poll_b=<n> q_wait_b_us_max=<n> q_lost=<n>
 q_fill_reset=<n> q_fill_avail=<n> q_cross_pools=<n> q_cross_nowait=<n>
 both_timestamp=<n> both_event=<n> both_query_other=<n> both_query_probation=<n> both_query_cross=<n>
 both_rb_unpaired=<n> both_rb_shadow=<n> both_rb_unsized=<n> both_rb_storage=<n> both_rec_full=<n> both_ring_full=<n>
 both_other=<n>
```

(one line; wrapped here). `rb_undelivered` is the ring's current count of undelivered RecB (a gauge). `both_*` count render
command buffers submitted under an owner route that ran on both devices, once per reason they carry (so they can sum to
more than `AFR_STATS cbs_both`). `res_cbs_b` counts render command buffers that ran B-only and carried queries or readback:
each is one that Stage 2a would have run on both. Fields are only ever appended.

### 9.2 Other lines

| Line | Level | When |
|---|---|---|
| `AFR_RESULTS_INIT dev=D<n> results=... ` (section 2) | INFO | device creation (afr mode only) |
| `AFR_BOTH_REASON dev=D<n> reason=<r> cmd=<vkCmd...> object=0x<h> name=<debug name or ->` | INFO | first time per process per reason a command buffer submitted under an owner route runs both for that reason; `cmd`/`object` are the first command that set the bit (stored in `AfrCbRec::first_cmd[reason]`, `first_obj[reason]` at record time when `g_afr_results`) |
| `AFR_RB_PAIR_FAIL ...` | WARN once, DEBUG after | 6.1 |
| `AFR_RB_LOST ...` | WARN once per device, DEBUG after | 7.2, 7.7 |
| `AFR_RB_REC dev=D<n> seq=<s> q=<slot> kind=<b|a> ranges=<n> bytes=<n> queries=<n> fence=<0|1>` | DEBUG | commit |
| `AFR_RB_DELIVER ...` | DEBUG | 7.3 |
| `AFR_QUERY_CROSS dev=D<n> pool=0x<h> type=<t> why=<record|submit>` | INFO | once per pool |
| `AFR_QUERY_FILL ...` | INFO (ERROR on failure) | 7.4 |
| `AFR_QUERY_LOST ...` | WARN once per device, DEBUG after | 4.4 |

`common/log.cpp cap_exempt`: add `AFR_RESULTS `, `AFR_RESULTS_INIT `, `AFR_BOTH_REASON `. `docs/AFR.md` gains a
"Stage 2b: results" section listing these formats (the parse contract for the scripts and `tools/log2summary.py`).

---

## 10. What stays byte-for-byte the same, and the proof (F1, F14)

| Configuration | Same as Stage 2a because |
|---|---|
| `WDB_MODE=mirror`, `recon` | `md.afr` is null: no `ResDev`, `g_afr_results` false; hooks take the `!g_afr_results` branch, which sets exactly today's `kCbBoth` (the extra `afr_why` bits are never read); `vkGetQueryPoolResults` / `vkResetQueryPool` / `vkGetEventStatus` hand-written versions take the no-ext path, identical calls to the generated ones; no pairing; no new log line |
| `afr`, `exec=both` | `ResDev` not created (`reason=exec_both` in `AFR_RESULTS_INIT`, the only new line); routes are `Mirror`, `plan.run == nullptr`, `build_submit*` take today's path |
| `afr`, `exec=owner`, `WDB_AFR_RESULTS=off` | as above; the plan uses `cb_runs_on` with the unchanged flags: same batches and counters |

Note: `AFR_RESULTS_INIT` is a new line under `WDB_MODE=afr` in every exec mode; F14 is read as "behaviour and existing
statistics": no existing line or field changes.

Proof steps (in the build order, section 12): (1) unit test `test_mirror_unwrap.cpp`: the existing AFR classification checks
pass unchanged with `g_afr_results = false`; new checks show the why bits. (2) unit test of `plan_submit` on the fake
devices of `mirror_stubs.cpp`: `Route::Mirror` gives `run == nullptr`; owner route with results off gives exactly
`cb_runs_on` for a table of flag combinations. (3) `scripts/test-mirror-lavapipe.sh` full run green, and its saved
`MIRROR_STATS` field values for the deterministic scenarios equal the previous run's (the script's existing summary).
(4) `scripts/test-afr-lavapipe.sh` steps 1-6 green unchanged, with one added assertion in 4.1 and 4.2: no `AFR_RESULTS `
line and `AFR_RESULTS_INIT ... results=off reason=exec_both`.

---

## 11. Tests

### 11.1 Unit (`tests/unit/test_afr_results.cpp`, ctest)

- `fp_*`: buffer copy, fill (WHOLE_SIZE rounding), update, marker, query copy (64-bit, availability, status, stride 0 with
  count 1), buffer-image copy (rowLength / imageHeight 0 and non-0, BC1 4x4 blocks, D24S8 depth / stencil aspects, 3D depth
  slices, array layers, `VK_REMAINING_ARRAY_LAYERS` -> !ok, unknown format -> !ok, > 64 slices -> !ok).
- `subtract_row`: no mask, full mask, middle hole, multiple masks, strided masks crossing rows, overflow -> cap + 1.
- `split_query_runs` / `combine_query_result`: all A, all B, alternating, B unusable -> Lost, error precedence.
- `query_values` / `query_type_covered` for every `VkQueryType` value in the headers.
- retire rule (5.5) over hand-made sequences: head-of-line, A-records kept while an older RecB is undelivered.
- `why_name` round trip; `kWhyForcingMask` excludes the informational bits.
- Classification through the generated hooks (`test_mirror_unwrap.cpp`, fake devices): with `g_afr_results` false,
  today's expectations; with it true and a stubbed `mem_rb_target` returning `Paired`: a copy into a host-read buffer
  leaves `afr == kCbRender`, `afr_why == kWhyRb`, two `AfrRange`s for two regions; `Unpaired` -> `kCbBoth | kWhyRbUnpaired`;
  timestamp -> `kCbBoth | kWhyTimestamp`; begin/end on a covered pool -> no `kCbBoth`, `kWhyQuery`; on an uncovered one ->
  `kCbBoth | kWhyQueryOther`; secondaries merge lists and why; a set with `kFlagHostRead` bound -> `kWhyRbStorage`;
  copy with `self = 0` flips the pool to `Cross`.
- `plan_submit` (fake devices): routing per table; probation for 2 frames then owned; cross -> both; copy hazard produces a
  fill request on the right device; ring full -> `kWhyRingFull` both; owner tracking `End` B-only -> `kOwnB` with seq.

### 11.2 `wdb_smoke` scenarios (new file `tools/wdb_smoke/sc_afr_results.cpp`, windowed, explicit only)

All three print `AFR_FORMAT` / per-frame lines like `sc_afr.cpp`, never read device addresses (addendum 3), use no storage
descriptors and no CPU-written input data (on lavapipe without `shadow_cached` all memory is readback class, so B gets no
CPU uploads): inputs are push constants, `vkCmdUpdateBuffer`, `vkCmdFillBuffer` and clears. Each frame k presents once
(the layer's frame counter equals k). Frames in flight 2 (wait for fence k-2 before reusing a slot).

- **`afr_readback`**. Per frame k, one command buffer (render class through a dynamic-rendering clear + quad of the
  swapchain image, `make_rect_pipe` as `afr_draw`): (a) `vkCmdUpdateBuffer` of a device-class source buffer with 64 words
  `w(k, i)`; (b) `vkCmdCopyBuffer` source -> readback slot `k % 2` at offset 256 (two regions, to test multi-range);
  (c) `vkCmdFillBuffer(readback, slot area + 1024, 64, f(k))`; (d) an offscreen 16x8 `R8G8B8A8_UNORM` image cleared to
  colour(k), `vkCmdCopyImageToBuffer` into the slot with `bufferRowLength = 32` (strided rows: the gap bytes must keep the
  0xCD pattern the scenario wrote at start); (e) `vkCmdFillBuffer` of a **shared** range S (the same 16 bytes every frame)
  with `f(k)`. After waiting fence k-2 the host checks slot `(k-2) % 2` byte-exactly (words, fill, image rows, gaps).
  At the end: the scenario waits **only the newest fence**, checks S == f(last) (the masking check: the older frame's
  record must not overwrite the newer frame's bytes), then waits the rest. Env `WDB_SMOKE_AFR_TOLERATE=<n>` lets up to n
  frames mismatch (degrade test), each printed.
- **`afr_query`**. Per frame k: render pass into the swapchain image with three occlusion queries (whole target, outside,
  left half, as `queries`) and, when supported, one pipeline-statistics query (fragment invocations) around the quad; a
  `vkCmdResetQueryPool` at the start of the same command buffer. Checks per frame after fence k-2: `vkGetQueryPoolResults`
  without `WAIT_BIT` (must be `VK_SUCCESS` now), with `WAIT_BIT | WITH_AVAILABILITY`, a single call spanning both slots'
  queries (pools are per slot; one extra pool shared by both slots, queries `2*slot .. 2*slot+1`, gives a range whose two
  halves were executed by different devices: the split path), and `vkCmdCopyQueryPoolResults(WAIT)` into a readback buffer
  in the same command buffer (self-contained). Expected occlusion counts exact on lavapipe (`occl_precise`), else zero-ness.
  Option `--afr-cross-at <k>`: from frame k on, the copy of the previous frame's queries is made in the **next** frame's
  command buffer (not self-contained, after probation): exercises `Cross` and the availability fill; the scenario accepts
  at most one frame of zero values after k and requires the values from the frame after.
- **`afr_timestamp`**. As `afr_clear` plus `vkCmdWriteTimestamp` at the start and end of each frame's command buffer and
  `vkGetQueryPoolResults(WAIT)` after fence k-2; checks end >= start (same device). Under `WDB_AFR_TS=both` the command
  buffers run on both devices; under `raw` on the owner.

Without the layer and under `WDB_MODE=mirror` each scenario self-checks its expectations (proving the arithmetic), as
`sc_afr.cpp` does.

### 11.3 Lavapipe bench (`scripts/test-afr-lavapipe.sh`, new step 7; steps 1-6 unchanged + section 10's assertion)

Environment: `WDB_ENABLE=1 WDB_MODE=afr WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full WDB_LOG_LEVEL=debug`, **no
`WDB_TEST_MEM`** unless stated (so lavapipe's only memory type is readback class and every allocation is paired), xvfb,
`--frames 30`. Assertions read the last `AFR_STATS` / `AFR_RESULTS` of the scenario's process.

| Id | Run | Must show |
|---|---|---|
| 7.1 | `afr_readback`, owner, pattern `ab` | pass; `AFR_RESULTS_INIT results=on`; `pairs>0 pair_fail=0`; `rb_recs>0`, `rb_delivered == rb_recs - rb_lost`, `rb_lost=0`, `rb_undelivered=0` at destroy; `both_rb_*=0`; `AFR_STATS cbs_both=0 frames_b>0 b_cbs_exec>0`; `res_cbs_b>0`; `rb_flush_wait>0` |
| 7.2 | 7.1 with `WDB_AFR_PATTERN=ba WDB_TEST_AFR_RB_LATE=1` | pass (the end-of-run masking check); `rb_masked_bytes>0`; `rb_flush_present=0 rb_flush_poll=0` |
| 7.3 | 7.1 with `WDB_TEST_MEM=noncoherent` | pass (the layer's sides are non-coherent: invalidate / flush paths); same counters |
| 7.4 | 7.1 with `WDB_AFR_RESULTS=off` | pass; no `AFR_RESULTS` line; `AFR_STATS cbs_both>0` (Stage 2a behaviour) |
| 7.5 | 7.1 with `WDB_AFR_EXEC=both WDB_AFR_VERIFY=1` | pass; no `AFR_RESULTS`; `verify_mismatch=0` |
| 7.6 | `afr_query`, owner, `ab` | pass; `q_get_b>0`, `q_get_split>0`, `q_lost=0`, `q_fill_*=0`; `both_query_probation>0` and `<= 2 * pools`; `both_query_cross=0`; after probation `cbs_both` stops growing (`cbs_both == both_query_probation`) |
| 7.7 | `afr_query --afr-cross-at 10`, owner, `ab` | pass; `q_cross_pools>=1`; `AFR_QUERY_CROSS ... why=record` or `why=submit`; if `why=submit`, `q_fill_avail>=1` and an `AFR_QUERY_FILL kind=avail` line; no `MIRROR_B_DEGRADED` |
| 7.8 | `afr_timestamp`, owner, `ab` | pass; `both_timestamp >= frames - 1` (every frame command buffer); `AFR_BOTH_REASON reason=timestamp cmd=vkCmdWriteTimestamp` |
| 7.9 | 7.8 with `WDB_AFR_TS=raw` | pass; `both_timestamp=0`; `q_get_b>0` |
| 7.10 | 7.1 with `WDB_TEST_AFR_RING=2 WDB_TEST_AFR_RB_LATE=1` | pass; `both_ring_full>0` |
| 7.11 | 7.1 with `WDB_TEST_B_STALL=handover WDB_B_FAIL=degrade WDB_B_LAG_MS=2000 WDB_SMOKE_AFR_TOLERATE=2` | completes within 60 s; `AFR_OFF`; `MIRROR_B_DEGRADED`; `rb_lost>=0`; `b_calls_after_degrade=0`; no hang |
| 7.12 | the full mirror smoke list under `exec=owner` pattern `ab` with `WDB_TEST_MEM=shadow_cached,noncoherent` (headless scenarios route `Mirror`; windowed `present`) | identical pass set to step 4.1; `AFR_RESULTS` present with `rb_recs=0` |

Each id is a `run_sub` row; logs under `lavapipe-logs-afr/7.x-*`.

### 11.4 One RX 9070 XT (two devices on one card; `run_stage2.sh`, `AFR_RUNBOOK.md`)

New kit steps after the existing afr steps: `afr_results_owner` (the three new scenarios, `WDB_AFR_EXEC=owner
WDB_AFR_PATTERN=ab WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full`, 120 frames), `afr_results_both` (same, `exec=both`,
must pass with no `AFR_RESULTS`), `afr_results_off` (`WDB_AFR_RESULTS=off`). The kit prints the `AFR_RESULTS` line of each
process. What the run must show:

- RADV maps both sides: `pairs>0 pair_fail=0` (types 5/6 are readback class; `nonCoherentAtomSize=64`, all host-visible
  types coherent, so no invalidate / flush calls happen: `rb_flush_*` counts deliveries, not cache operations).
- `rb_lost=0`, `rb_undelivered=0` at destroy, `q_lost=0`, no `AFR_QUERY_FILL ... result=failed`, scenarios pass.
- `rb_copy_us_max` (expected tens of microseconds for KiB ranges) and `q_wait_b_us_max` as the first real costs.
- Darktide cannot run AFR on one card (BDA forces `record_only`, `AFR_OFF reason=record_only`); with P5's recon on, its
  `afr_why` breakdown is the first real data on which reasons matter (I5).

### 11.5 Only two cards can show

- Darktide's real mix: how many render command buffers carry timestamps (if most do, `both_timestamp` decides whether
  `WDB_AFR_TS=raw` or a calibrated translation is next), events, storage-written readback (`both_rb_storage`, vkd3d-proton's
  compute resolve path), cross-device query pools.
- Readback delivery latency against frame time, and whether vkd3d-proton's fence worker (`vkWaitSemaphores` on the
  submission timeline) is where every delivery happens (`rb_flush_sem` vs the others).
- Whether `q_wait_b` ever reaches the bound in a real game, and the AMD "never-written query" device-loss case
  (`q_fill_avail`, `q_cross_*`) in practice.
- Separate address spaces: lavapipe and one card share host memory and a VM, so a wrong pointer can still read plausible
  bytes there; two cards cannot.

---

## 12. Build order (small commits, every bench green after each)

1. **Pure logic.** `afr_results_logic.h` + `test_afr_results.cpp`. No behaviour change.
2. **Knobs and state.** `afr::Options` fields, config table rows, `ResDev` (empty ring), `AFR_RESULTS_INIT`,
   `AFR_RESULTS` with zeros, cap exemptions. Results "on" creates the state but nothing uses it.
3. **Why bits and storage rule.** `CbState::afr_why`, `afr_note_both`, codegen `both_timestamp` / `both_event`,
   `afr_note_sets`, push `hostread_storage`, view inheritance, reset/free of `afr_rec`; per-reason counting in the submit
   path (still via `b_cb_for`). Classification unchanged except the new `kWhyRbStorage` (only adds `kCbBoth`). Benches green;
   new unit checks.
4. **Submit plan.** `plan_submit` with `CbRun`, `build_submit*` consuming it; results on but no records yet. F1 unit test.
   Benches green.
5. **Pairing.** memory.cpp 6.1-6.3, `BufExt` for host-read buffers, `mem_rb_target`, `mem_rb_copy`, image format in
   `reserved`, `AFR_RB_PAIR_FAIL`. Classification unchanged (host-read still `kCbBoth`). Bench: 7.4-style run shows `pairs>0`.
6. **Readback records and delivery.** `afr_rb` hooks (codegen), `AfrCbRec::rb`, RecB / RecA, marks, layer B fence, all
   mandatory points, present point in Stage 2a handover, polls, masking, retirement, degrade / free / destroy paths.
   Paired readback stops being `kCbBoth`. New scenario `afr_readback`; bench 7.1-7.5, 7.10, 7.11.
7. **Queries.** `QueryPoolExt` (post_create), `afr_note_query` (codegen `afr_query`), owner tracking, probation / cross,
   fills, hand-written `vkGetQueryPoolResults`, `vkResetQueryPool`, `vkGetEventStatus`. New scenario `afr_query`; bench
   7.6, 7.7.
8. **Timestamps.** `afr_note_timestamp`, `WDB_AFR_TS=raw`, scenario `afr_timestamp`; bench 7.8, 7.9, 7.12.
9. **Kit and docs.** `run_stage2.sh` steps, `AFR_RUNBOOK.md`, `AFR.md` Stage 2b results section (decisions C1-C6 of section 15,
   formats, invariants F15-F17), `DESIGN.md` invariant 6 amended ("A is the source of truth ... except query results and
   readback bytes of work executed on B only under AFR, which come from B").

Each of 3-8 runs `scripts/test-mirror-lavapipe.sh` and `scripts/test-afr-lavapipe.sh` (steps 1-6, plus the new 7.x of that
commit) before the next.

---

## 13. Objections (where ARCH.md is wrong or incomplete)

1. **"`vkCmdCopyQueryPoolResults` ... else the command buffer stays `both`" (D5) can hang a device.** Running the copy on
   both devices means one of them reads queries it never executed since their reset. With `VK_QUERY_RESULT_WAIT_BIT`
   (vkd3d-proton always resolves with WAIT, possibly in a later command list) that is a GPU wait that never completes:
   vkd3d-proton itself notes instant device loss on AMD for reading a never-written query. Concrete failure: frame N
   (owner B) ends query q after an earlier reset that ran on both; frame N+1 (owner A) resolves q with WAIT in its own
   command buffer; "stays both" puts the resolve on A, where q is reset and never ended: A hangs. Specified instead:
   probation (both devices for a pool's first two frames), `Cross` from the first non-self-contained copy (record time) or
   hazard (submit time), and an availability fill on the lacking device for the one submit that is already committed (4.3).
   Without WAIT the copy is harmless but produces undefined values on that device (counted).
2. **Readback delivery "before any wait or status call returns" is not enough on its own.** (a) A late copy can overwrite
   newer data: frame N (B) and frame N+1 (A) write the same readback range; the application waits only for N+1's fence
   (which proves N finished too, same queue); copying N's B bytes at that point clobbers N+1's bytes. Masking against later
   writes (7.3) is required. (b) With D4's xfer variant the non-owner executes the transfers of B-owned command buffers,
   so A writes stale bytes into the same readback range; any copy made at a point that does not prove A finished (the present
   thread, a poll) can be overwritten by that stale write. P3 must leave `kFlagHostRead` destinations (and all query
   commands) out of the xfer variant (I3), or P4 restricts itself to mandatory points.
3. **Events as a completion point (D5 "Events: stay both", and the task's list).** The host can see an event `SET` that a
   both-run command buffer set while an earlier B-only command buffer's readback copy, in the same batch, has finished on B
   natively but the layer cannot prove it (its fence follows the batch). Delaying the reported status until the batch
   completes would deadlock the classic pattern "GPU sets E1, host sees E1, host sets E2, GPU waits E2". So events are only an
   opportunistic point: such an application reads stale bytes until its next fence / semaphore / idle wait. Documented, not
   counted (unobservable); vkd3d-proton does not synchronise readback through `VkEvent`.
4. **Readback written by shaders is not only a BDA blind spot.** vkd3d-proton gives readback buffers `STORAGE_BUFFER` usage;
   Stage 2a routes a command buffer that writes one through a descriptor owner-only, silently. P4 adds the conservative
   storage-descriptor rule (3.5, `both_rb_storage`); BDA writes remain invisible (risk R2).
5. **Timestamps "stay both" may leave AFR with nothing to do**, if the game writes timestamps in every command list (engines
   that show GPU frame time, or drive dynamic resolution from it). The decision stands (default `both`), but the measurement
   needs a cheap alternative to compare against on the two-card day: `WDB_AFR_TS=raw` (untranslated per-device ticks; durations
   inside one command buffer are right, absolute times and cross-frame differences are not). It is not the translation of
   D10. The clock problem: each device's counter has its own origin (and `timestampPeriod`-scaled rate, nominally equal on
   identical cards), so a B tick compared with an A tick, or with `vkGetCalibratedTimestampsKHR` (A only), is meaningless; a
   translation needs per-device calibration against `CLOCK_MONOTONIC` and periodic re-calibration for drift.
6. **Addendum 2 versus the code.** `note_bind` sets `kFlagHostRead` for every non-upload class today; addendum 2 also sets it
   for `shadow_cached`-reclassified (shadowed) memory. A shadowed allocation cannot be paired (the application maps the
   shadow, invariant 19/20 own it), so those buffers resolve to `Shadow` and stay `kCbBoth` (`both_rb_shadow`). This only
   affects the lavapipe bench with `shadow_cached`; the readback bench (11.3) runs without it for that reason.

---

## 14. Risks

- **R1 Head-of-line in the ring.** A RecB the application never waits for (no fence, no semaphore, no idle, not on a present
  queue) blocks retirement; the ring fills and new results-carrying command buffers run on both (`both_ring_full`). The
  opportunistic poll prevents this unless `late`. Watch `rb_undelivered` on the two-card day.
- **R2 Invisible writes into readback memory.** Buffer-device-address writes (vkd3d-proton root UAVs) and writes into
  host-visible LINEAR images are not recorded: the CPU then reads A's stale bytes. Not detectable by the layer; the AFR
  audit (D8) comparing a readback allocation between devices in an audit frame is the way to catch it.
- **R3 `both_rb_storage` may be large** if vkd3d-proton binds its global readback buffer as a storage descriptor (it
  sub-allocates buffers from global buffers spanning an allocation). Then the next step is per-descriptor ranges plus
  writability (WP11b), not a blanket flag.
- **R4 Multi-queue ordering.** Records and marks are per queue; a dependency through a binary semaphore to another queue is
  served by the opportunistic poll only. Correct whenever the application ends with a wait on any hooked object of a queue
  that (transitively) waited, provided P3's I3 holds; otherwise late by one completion point.
- **R5 Multiview occlusion queries** consume `popcount(viewMask)` consecutive queries; P4 records one. Owner tracking is then
  wrong for the extra queries (they read from A while B executed). Multiview is rare in vkd3d-proton (D3D12 view instancing).
- **R6 Query pools created before results tracking** (none in practice: tracking starts at device creation) and pools of
  uncovered types stay A-answered via `kCbBoth`, as in Stage 2a.
- **R7 Semantics of signal ordering.** Delivery at a fence / semaphore point assumes that a signalled object proves all
  earlier submissions on its queue finished (spec: first synchronisation scope of the signal includes all earlier
  submissions). The layer fence for polls is an empty submit right after the batch (submitted under the same `bq_mutex`).
- **R8 Lavapipe hides mapping bugs**: one process, one address space, host memory everywhere; an off-by-one in a footprint
  can still pass if the bytes happen to match. The scenarios use per-frame distinct values and gap patterns to make this
  visible.
- **R9 Fill command buffers** are recorded inside the application's submit call (a heap exception to F9, at most 64 per
  device); their failure turns AFR off rather than risking a hang.

---

## 15. Invariants added (for AFR.md)

- **F15.** A query's results are read from the device(s) that executed its last `End`; a device never executes a copy of, or
  is asked by the layer for, a query it did not execute since its last reset without the layer first making that query
  available there (fill) or answering from the other device.
- **F16.** Before a hooked wait / status / idle call returns success, every readback range written by B-only work that the
  call proves finished is in A's mapping, except bytes a later submission writes (masking). No copy ever writes bytes a
  later submission wrote.
- **F17.** With results off (mirror, `exec=both`, `WDB_AFR_RESULTS=off`) classification, routing, mappings and statistics are
  those of Stage 2a; the only new output is `AFR_RESULTS_INIT` in afr mode.

### Decisions taken where ARCH left a choice (with the reason)

- C1 Covered query types: occlusion, pipeline statistics, transform-feedback stream, primitives generated, mesh primitives
  generated: they count work done on the device that ran it, and identical cards give identical values. Others (performance,
  result status, video, acceleration-structure) stay `both`: hidden or need device-wide state.
- C2 `WAIT_BIT` on B is bounded by `WDB_WAIT_LIMIT_MS` (the layer-internal limit, invariant 8): the wait is for work the
  layer routed to B, not an application wait on A.
- C3 Lost queries answer zeros (with availability under WAIT): a one-frame culling glitch beats an error under the degrade
  policy.
- C4 A and B readback memory is mapped whole by the layer at allocation, and the application's map returns that mapping:
  the copy never needs the application's map state, and readback heaps are persistently mapped by vkd3d-proton anyway.
- C5 One layer fence (empty B submit) per results-carrying submit rather than a timeline semaphore on B: no feature has to be
  enabled on B, lavapipe runs it, and the cost is one extra submit per frame at most.
- C6 Probation of two frames per covered pool: the cheapest way to see cross-device resolves before they can hang a device.
