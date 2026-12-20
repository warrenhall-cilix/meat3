# P4 results: integration note for the pure core

For the engineer who wires P4 into the layer once P1 (present thread, A-queue mutex) and P3 (xfer variant) have landed.
Read with `P4-results.md`, `P4-results.critique.md` and `DECISIONS.md` ("The query conflict between P3 and P4"). Where this
note departs from the spec, the reason is given in section 3; the critique and the ruling rank above the spec, and this note
only records how they were applied.

What exists (branch `on-p4a-results-core`, built on `a0de37f`):

| File | Contents |
|---|---|
| `src/layer/mirror/afr_results_logic.h` | why bits and names; `Span` / `StridedRange`, `overlaps`, `subtract_row`; footprints (`fp_*`, `copy_texel_bytes`, `fp_place`); `query_values`, `query_type_covered`; the packed per-query owner (`qown_*`); `QueryPoolCore` (one per covered pool); `AfrCbRec` and the record-time notes (`rec_note_query`, `rec_note_rb`, `rec_note_read`, `rec_note_set`, `rec_merge_secondary`); `rb_read_later`; the submit-time query rules (`query_dyn_reasons`, `query_apply`); `split_query_runs`, `combine_query_result`, `query_run_bytes`, `b_read_flags`, `lost_fill`; the `AFR_RESULTS` counters (`RS`, `rs_name`, `count_both_reasons`, `format_results_line`) and `AFR_RESULTS_INIT` (`results_decision`, `format_results_init`) |
| `src/layer/mirror/afr_results_ring.h` | `ResStats` (atomic counters); `ResCore`: record slots per B queue, the record ring, the range ring with eager masking, the marks, the delivery state machine (Reserved / Submitted / Dropped x None / Provisional / Final), polling, fence age limit, retirement, the B-completion watermark and query waits, GPU-read dependencies, degrade / free / drain; `SubmitRes`, `needs_record`, `plan_cb` |
| `tests/unit/test_afr_results.cpp` | 63 doctest cases in `wdb_mirror_tests` (ctest `mirror_unit`), including a model of the ruling and a randomised byte-level model of F16 |

Nothing in the layer includes these headers yet: the layer, the generated code and every bench are unchanged. The only
edit to a shared file is one line in `CMakeLists.txt` (the test file added to `wdb_mirror_tests`).

---

## 1. State the layer must add

- **`afr.h` / `afr.cpp`.** `Options` gains `results` (auto / off), `ts_raw`, `test_rb_late`, `test_ring` (knobs as spec
  section 2). `AfrDev` gains `ResDev* res = nullptr`:

  ```cpp
  struct ResDev {
      std::mutex mu;            // leaf; order aq_mutex -> bq_mutex -> ResDev::mu
      ResCore core;             // ResCore(test_ring ? test_ring : kDefaultRingRecs, kDefaultRingRanges, kDefaultMarks, &g_res_stats)
      bool late, ts_raw;
      uint64_t wait_limit_ns;   // md.wait_limit_ns
  };
  inline ResStats g_res_stats;  // process-wide, printed by log_stats
  ```

  `afr::device_created`: `results_decision(md.afr != nullptr, md.afr->on(), opt.exec == Exec::Owner, opt.results == auto,
  xfer knob on)`; log `format_results_init(...)` (INFO, cap-exempt) whenever `md.afr` exists; create `ResDev` and set
  `g_afr_results` only for `ResOff::On`.
  `afr::log_stats`: after `AFR_STATS`, when `md->afr->res`: `g_res_stats.snapshot(v)`, `format_results_line(buf, cap, why,
  true, v)`; cap-exempt prefixes `AFR_RESULTS `, `AFR_RESULTS_INIT `, `AFR_BOTH_REASON ` in `common/log.cpp cap_exempt`.
- **`runtime.h`.** `CbState` gains `uint16_t afr_why` and `AfrCbRec* afr_rec` (created on first use, owned).
  `afr_note_both(st, why)` as spec 3.1. `afr_xfer_skip_dst` (I7) for P3.
- **`cmdbuf.cpp`.** `reset_cb_state`: `afr_why = 0`, `if (afr_rec) afr_rec->clear()` (keeps capacity). `drop_pool_cbs` and
  `hw_vkFreeCommandBuffers`: `delete afr_rec` before the entry goes back to the slab.
- **Query pools.** `post_create vkCreateQueryPool`: when `g_afr_results`, the device's `res`, and
  `query_type_covered(type, res->ts_raw)`: `w->ext = new QueryPoolCore(type, stats, count)`, `g_res_stats.add(RS::q_pools)`.
  `objects.cpp wrapped_ext_free`: `case WrapType::VkQueryPool: delete static_cast<QueryPoolCore*>(w->ext)`.
  `VK_QUERY_POOL_CREATE_RESET_BIT_KHR` needs nothing now (the per-query reset bits are gone, section 3, D1).

## 2. Every call into the core

All `ResCore` members require `ResDev::mu`. Nothing in the core blocks, calls Vulkan or takes another lock. Fences that
come back in an `Actions` are processed **after** `mu` is released: `give[]` with `give_internal_fence`, `park[]` with
`park_internal_fence`; `fence_timeout` -> `b_fail(md, "results", "seq <timeout_seq>", "rb_fence_timeout", VK_TIMEOUT,
VK_SUCCESS)`; `b_error` -> `b_fail(..., "b_error", ...)`; `b_gone` -> nothing more (B is already failed). After any `b_fail`
the caller takes `mu` again and calls `core.b_unusable(act)` (records lost, fences parked), then processes `act` unlocked.
`b_fail` itself is never called under `mu` (critique 11c).

The `CopySink` is `mem_rb_copy` (memory.cpp, spec 6.2) wrapped as `int64_t (*)(void*, const void* alloc, uint64_t seq,
const Span*, size_t)`, `ctx = &md`; `alloc` is the `MemExt*` that `mem_rb_target` returned at record time. It runs under
`mu` (memcpy, Invalidate on B, Flush on A only, as spec 7.8). The `FenceProbe` is B's `GetFenceStatus` (gated
`b_usable`, `BSanctioned`, `dtab(md, 1)`): 1 = `VK_SUCCESS`, 0 = `VK_NOT_READY`, -1 = anything else.

### 2.1 Record time (A pass, generated code and `runtime.h` / `afr_results.cpp` hooks; no lock)

| Hook | Calls |
|---|---|
| `afr_note_query(st, pool, first, count, op, flags)` (codegen `afr_query`) | `!g_afr_results` or `query_ext(pool) == null`: `afr_note_both(kWhyQueryOther / kWhyTimestamp)` as spec 3.3. Else `NoteOut o = rec_note_query(*rec(st), qx, first, count, op, flags, st is a primary)`; `st->afr_why |= o.why`; `o.why & kWhyRecFull` -> `afr_note_both(st, kWhyRecFull)`; `o.cross_first` -> log `AFR_QUERY_CROSS ... why=record`, `g_res_stats.add(RS::q_cross_pools)` |
| `afr_note_timestamp(st, pool, q)` | `ts_raw`: `afr_note_query(..., QueryOp::Write, 0)`; else `afr_note_both(kWhyTimestamp)` |
| `afr_rb(...)` overloads (codegen, spec 3.2) | `mem_rb_target` as spec 3.4; footprint with `fp_buffer_copy{,2}`, `fp_fill`, `fp_update`, `fp_marker`, `fp_query_copy`, `fp_buffer_image_copy{,2}` (image format from `Wrapped::reserved`, spec 3.7); `fp_place(f, t.bind_off, t.req_size)` false -> `kWhyRbUnsized`; else `st->afr_why |= rec_note_rb(*rec, t.alloc, f)` (`kWhyRecFull` -> `afr_note_both`) |
| GPU reads of `kFlagHostRead` buffers (transfer source, vertex / index / indirect binds; codegen directive to add, critique 8) | `rec_note_read(*rec, t.alloc)` for a paired target |
| `bound_sets` commands | `rec_note_set(*rec, set)` per set (critique 7), plus the bind-time `kWhyRbStorage` test of spec 3.5 |
| `afr_note_secondaries` | for each known secondary: `rec_merge_secondary(*rec(primary), *s->afr_rec, crossed, cap, &n)`; `afr_why |= s->afr_why | o.why`; log each crossed pool `why=record` |

### 2.2 The submit plan (`sync.cpp submit_impl`, application thread)

Take `ResDev::mu` **after** `bq_mutex(qe.b)` when the route holds B (`hold_b`), before A's half is built; under the Mirror
route take it before the device loop (no `bq_mutex` yet). Lock order stays `bq_mutex -> ResDev::mu`. Holding `bq_mutex`
first makes plan order equal B-queue order on the slot, which `b_done` and the mark rules rely on.

```
lock mu
  core.poll(kSlotNone, probe, now, res.wait_limit_ns, res.late, Trigger::Poll, sink, act)      // spec 7.2 step 1
  slot = core.slot_for(handle_bits(qe.b), handle_bits(queue))                                  // kSlotNone possible
  SubmitRes sr{core.next_seq(), slot, -1, handle_bits(queue)}
  recs[] = afr_rec of every application command buffer of the submit, in batch order (null when none)
  for each application command buffer i (batch order):
      rec = st->afr_rec; why = st->afr_why
      dyn = query_dyn_reasons(rec, md.afr->frame)
      if (slot == kSlotNone && rec && rec->has_results()) dyn |= kWhyQueueOverflow
      if (rb_read_later(recs, n, i)) dyn |= kWhyRbGpuRead          // a later cb of this submit reads what i writes
      [if rec && !rec->sets.empty(): re-test kFlagHostRead on each set; any -> why |= kWhyRbStorage (critique 7);
       rec->sets_all -> kWhyRbStorage]
      route with P3's cb_variant / cb_runs_on using f | (dyn & kWhyForcingMask ? kCbBoth : 0)
      if B runs it in full alone and needs_record(rec) and !core.room_for(sr, rec->rb.size()):
          dyn |= kWhyRingFull; route again
      full = (A runs full ? kDevA : 0) | (B runs full ? kDevB : 0)
      none = devices that execute this submit but run neither variant of it (P3 Variant::None with B half on)
      if (!plan_cb(core, sr, i, rec, full, none, &qo)): log a planning error (res_no_slot counted; its queries answer Lost)
      if A runs it in full and rec has reads:
          n = core.gpu_read_deps(rec->reads, ..., rec->reads_all, sr.seq, deps, cap, &same)   (pins; never this submit)
          same -> log a planning error (rb_read_later was not applied): A reads stale bytes, nothing to wait for
      statistics: render cb that runs on both -> count_both_reasons(why | dyn, g_res_stats.v);
                  render cb run B-only with kWhyQuery | kWhyRb -> RS::res_cbs_b; qo.ends_b -> RS::q_ends_b;
                  qo.glitch -> RS::q_cross_glitch; qo.desync -> RS::q_desync; qo.cross_new -> RS::q_cross_pools and
                  AFR_QUERY_CROSS ... why=submit for qo.crossed[]; first time per reason: AFR_BOTH_REASON
  if core.needs_marks(slot, sr.seq):
      app fence -> core.mark_fence(handle_bits(fence wrapper), sr)
      every timeline semaphore value signalled (any batch) -> core.mark_timeline(obj, value, sr)
unlock mu
process act (unlocked)
GPU-read deps: for each dep: wait for core.rec_fence(dep) on B (sync::bounded_wait over non-blocking GetFenceStatus,
    limit wait_limit_ns; a Reserved dep, another queue's submit in flight, has no fence yet: re-read under mu until
    committed or dropped, bounded); lock mu; core.sync_deliver(dep, sink, act); unlock. Expiry: b_fail(...,
    "rb_gpu_read_timeout"), then unpin under mu.
```

A dependency is always a record of an earlier submit. Within one submit an A-run reader can never see what a B-only
command buffer before it writes (that record is copied only after A ran), so the plan must not create that case:
`rb_read_later` forces the writer to both devices (`kWhyRbGpuRead`, counted `both_rb_gpu_read`) before it is routed, and
`gpu_read_deps` skips the current seq rather than hand back a dependency that could only time out.

`plan_cb` must also run under the **Mirror** route whenever `md.afr->res` exists (critique 4), with `full = kDevA | (B half
runs this command buffer ? kDevB : 0)` and `none = 0`; under Mirror no record is ever made (B never runs B-only there, so
`plan_cb` only masks and updates owners).

Commit, in the B half (under `bq_mutex(qe.b)`): after B's `QueueSubmit` returned success, if `sr.rec >= 0`:
`take_internal_fence(md, &f)`, `QueueSubmit(qe.b, 0, nullptr, f)` (f = 0 if either failed), then under `mu`:
`ok = core.commit(sr.rec, f, mono_ns())`. `ok == false` (no fence): after releasing `mu`, `b_fail(md, "results", ...,
"rb_no_fence")`, then `b_unusable` under `mu`. A record without a fence has nothing that could prove its B execution to a
query read (B's query availability proves nothing, see 2.4), so B is degraded at once instead of leaving readers to time
out. Failures:
- A's submit failed (the application gets the error): under `mu`, `core.drop(sr.rec, false)`.
- B half skipped (`!b_half`) or B's submit failed: under `mu`, `core.drop(sr.rec, true)`; log `AFR_RB_LOST ...
  reason=<b_unusable|b_submit>` (WARN first, DEBUG after). The queries the record carried keep `kOwnB` and answer Lost.

Every path out of `submit_impl` after `plan_cb` reserved a record must call `commit` or `drop` exactly once: a record
whose submit thread never lets go is never retired (`ResRec::closed`), and the ring fills behind it.

### 2.3 Delivery points

Each checks `res->core.undelivered_atomic().load(acquire)` first and does nothing when it is 0 (and no fence was polled).

| Function (file) | When | Call (under `mu`) |
|---|---|---|
| `hw_vkWaitForFences` (sync.cpp) | `Satisfied`. Wait-all: every fence. Wait-any: each fence with A `GetFenceStatus == VK_SUCCESS`. | per fence `w`: `core.prove_fence(handle_bits(w), Proof{true, part[i] && (r.b_used \|\| B GetFenceStatus(w) == VK_SUCCESS)}, Trigger::Wait, sink, act)` |
| `hw_vkGetFenceStatus` | returns `VK_SUCCESS` | `prove_fence(w, Proof{true, B took part and succeeded}, Trigger::Status, ...)` |
| `wait_semaphores` (`hw_vkWaitSemaphores{,KHR}`) | `Satisfied` | per timeline semaphore reached on A and B: `core.prove_timeline(obj, value, Proof{true, b_reached}, Trigger::Sem, ...)` |
| `counter_value` | `VK_SUCCESS` with value v | `prove_timeline(obj, v, Proof{true, B counter >= v}, Trigger::Sem, ...)` (read B's counter only when B takes part) |
| `hw_vkQueueWaitIdle` | `idle_b_after_a` succeeded | `core.prove_slot(slot of (qe.b, queue), handle_bits(queue), Proof{true, true}, Trigger::Idle, ...)` |
| `hw_vkDeviceWaitIdle` | succeeded | `core.prove_all(Proof{true, true}, Trigger::Idle, ...)` |
| present, Stage 2a (`afr::handover`, afr_present.cpp) | after step 2 (B's copy-out fence waited) | `core.poll(slot of the present queue, probe, now, limit, res.late, Trigger::Present, ...)` |
| present, P1 (present thread) | after its CPU wait for B's copy-out fence, **before** `aq_mutex` | the same `poll`, `Trigger::Present` |
| `hw_vkQueuePresentKHR` (A-owned frames too), `acquire` (after A's acquire) | always | `core.poll(kSlotNone, ..., Trigger::Poll, ...)` |
| `hw vkGetEventStatus` (new, hand-written, spec 7.5) | A returned `VK_EVENT_SET` | `core.poll(kSlotNone, ..., Trigger::Event, ...)` |
| after every mandatory point | | `core.poll(kSlotNone, ..., t, ...)` |

`Trigger::Free` and `Proof{false, ...}` are not used by any point; they exist for completeness of the counters. The spec's
`results_seq_now` / `results_qslot` (I1) are not needed: see D11.

### 2.4 `vkGetQueryPoolResults` (hand-written, afr_results.cpp)

```
qx = query_ext(pool); !qx -> A's call unchanged (byte-identical Stage 2a path)
n = split_query_runs(*qx, first, count, md->b_usable(), runs, cap)    // cap + 1: fall back to one call per query
for each run: off = (q0 - first) * stride; ds = last run ? dataSize - off : query_run_bytes(n, stride, qx->values, flags)
  A:    A's GetQueryPoolResults(q0, n, ds, p + off, stride, flags)
  Lost: lost_fill(p + off, ds, stride, n, qx->values, flags); q_lost += n; AFR_QUERY_LOST (WARN first per device)
  B:    no WAIT: one B call with flags (VK_NOT_READY passes through)
        WAIT:   for each query of the run, w = qx->own(q), one deadline (wait_limit_ns) for the whole call:
                  loop {
                    lock mu; s = core.query_wait(qown_slot(w), qown_seq(w), &f, &rec); unlock
                    Ready: break.  Lost: lost_fill the run, next run.
                    Fence: bounded_wait polling B GetFenceStatus(f) (never WaitForFences with an unbounded timeout, never
                           WAIT on B); lock mu; note_fence_done(rec) if signalled; unpin(rec); unlock; ask again (the
                           fence may be an older record that holds b_done back, not the query's own).
                    Pending: back off (first 20 sched_yield, then 200 us sleeps) and ask again.
                    past the deadline: b_fail(..., "query_wait_timeout").
                  }
                Then one B call with b_read_flags(flags) (cannot block) and WITH_AVAILABILITY words as B wrote them.
        B's query availability is never used as evidence that B finished: under the ruling the device that skipped a
        frame ran an empty begin / end pair, so its copy of the query is available, with a meaningless value, until B
        executes the next submit's reset. Polling B without WAIT until VK_SUCCESS would return that value at once.
        timeout / B error: b_fail(md, "vkGetQueryPoolResults", pool, "query_wait_timeout" | "b_error") outside mu;
        degrade: lost_fill the run; lost: VK_ERROR_DEVICE_LOST.
  acc = combine_query_result(acc, r)
statistics: q_get, q_get_b, q_get_split, q_wait_b, q_poll_b (Pending back-offs), q_wait_b_us_max (ResStats::max)
```

Querying per query (not per run) is deliberate: a run of B queries can mix slots and seqs. With one slot and one seq per
frame it costs one `query_wait` per query under a briefly held lock; batch it per (slot, seq) if a profile shows it.

### 2.5 Other hooks

- `hw vkResetQueryPool{,EXT}` (hand-written): as the generated action, then under `mu` `qx->host_reset(first, count)`.
- `hw_vkFreeMemory` (memory.cpp), for a paired allocation, before anything else: under `mu` `core.alloc_freed(x)`.
- B degrade (`b_fail` path, sync.cpp, any caller) and `!md.b_usable()` seen at a delivery: lock `mu`,
  `core.b_unusable(act)` (returns the number lost: one `AFR_RB_LOST ... reason=b_unusable` line), unlock, process `act`.
- `afr::device_destroying`, after the B drain: if B usable, `core.prove_all(Proof{true, true}, Trigger::Idle, ...)`; then
  `core.drain(act)`; process `act`; delete `ResDev`. At this point `rb_delivered + rb_lost == rb_recs` and
  `rb_undelivered == 0` (critique 12, bench 7.11).
- I6 for P7: `query_owner(pool, q)` = `qown_owner(qx->own(q))`.

## 3. Departures from the spec, and why

- **D1. No fills.** The reset fill, the availability fill, `FillPools`, `kMaxFills`, `AFR_QUERY_FILL`, `q_fill_reset`,
  `q_fill_avail` and the per-query `reset` bits are gone (ruling: the xfer variant carries `vkCmdResetQueryPool`, empty
  begin / end pairs and, per P3's table, `vkCmdWriteTimestamp*`, so the device that skips a frame has the same query
  availability as the one that ran it). The test "the ruling's xfer variant makes the reset and availability fills
  unnecessary" models both devices' availability over random frames, owners and same-frame or next-frame `WAIT` resolves
  and finds no begin of an un-reset query and no `WAIT` copy of an unavailable one; the same model without the xfer variant
  finds the hazard. Critique 6 (fill pools, fill failure) and critique 10 (`Write` without a reset check) are therefore
  moot. What the fills covered that the ruling does not: a submit in which a device runs neither variant of a command
  buffer with query uses (P3 `cbs_xfer_lost`). `query_apply(..., none)` makes every pool it uses `Cross` (full variants on
  both devices from the next submit, whose resets resynchronise the queries) and counts `q_desync`.
- **D2. Probation stays, for values only.** The ruling removed the hang probation was guarding; it still decides whether a
  resolve recorded after the End (vkd3d-proton resolves in a later command list) reads real values on the pool's first use
  rather than one frame of meaningless ones. `kQueryProbationFrames = 2`; setting it to 0 removes it without other changes.
- **D3. The copy hazard injects nothing.** A copy on device d of a query the other device owns reads a valid, meaningless
  value (the ruling's empty pair). The pool becomes `Cross` (log `why=submit`), counted `q_cross_glitch` (replaces
  `q_cross_nowait`): one frame of meaningless values for that pool, the same outcome the spec accepted for the availability
  fill.
- **D4. Results need the xfer variant.** `results_decision` has a sixth outcome, `reason=xfer_off`: with
  `WDB_AFR_XFER=off` the skipping device runs no query command at all, so queries must stay `kCbBoth` (Stage 2a).
- **D5. Reset sets the owner** (critique 1c): both -> none, A -> A, B -> B with seq. Begin changes nothing.
- **D6. No `RecA`** (critique 5, its first option): every write planned after a range, by an A-run command buffer or a
  B-only one, is subtracted from it at plan time (`mask_older`), stored in the entry (up to `kMaxDead = 4` ranges, beyond
  that merged into one hull and counted `rb_mask_overflow`; a later write that covers the entry kills it). Masks need no
  ring space; a full ring only makes the next B-only command buffer run on both (`kWhyRingFull`).
- **D7. Provisional and Final** (critique 2, its first option): a point that proves only B (poll, present, GPU-read sync)
  copies Provisional; a point that proves B and the record's A queue (fence / semaphore wait through a mark, queue or device
  idle) copies Final, again if already Provisional (`rb_recopy`). A record retires only when Final. Counted
  `rb_provisional`, `rb_recopy`; `rb_delivered` counts the first copy, so `rb_delivered + rb_lost == rb_recs` holds.
- **D8. Reserved records at a proven mark** (critique 3): a mark proven on B delivers Reserved records with seq <= the
  mark's on its slot (`rb_reserved_delivered`); `undelivered` rises at reservation (release store, acquire load).
- **D9. Query waits** (critique 1, and its review): never `WAIT_BIT` on B, and never B's query availability (the spec's
  and this branch's first "poll B until VK_SUCCESS" answer was unsound under the ruling, see 2.4). `query_wait` answers
  Ready / Fence (pinned) / Pending / Lost; "not in the ring" is answered by `b_done(slot)`, a per-slot low watermark that
  never goes back and that Reserved records hold back; when it is behind the seq, the answer is a Fence on the record
  holding it back, or Pending. Every submit with a B-only End, Write or Reset gets a record (`needs_record`), so an owner
  seq always has one; a record committed without a fence makes the caller degrade B (`commit` returns false).
  An owner on a queue without a record slot (a planning error) packs `kQownNoSlot` and answers Lost.
- **D10. Slots per B queue** (critique 9): `slot_for(b_queue, a_queue)`; more than 16 B queues -> `kSlotNone` and the new
  forcing reason `kWhyQueueOverflow` (bit 14, `both_queue_overflow`); a B queue serving two A queues makes the slot shared.
  Each record and mark carries its A queue (`SubmitRes::aq`), so on a shared slot a fence, semaphore or queue-idle proof
  is Final for the records of its own A queue and Provisional for the other queue's (whose earlier A writes it does not
  cover); device idle is Final for all. (The first version gave Provisional to every record of a shared slot, so nothing
  retired before `vkDeviceWaitIdle` and the ring filled: after 256 B-only submits every results command buffer ran on
  both, `kWhyRingFull`. The test "a shared slot does not fill the ring" guards it.) Identical devices should map A queues
  one to one.
- **D11. The present point is a poll of the present queue's slot.** After the handover's B wait every record fence that
  precedes the handover on that B queue has signalled, so the non-blocking poll finds exactly what the spec's
  `seq <= present_seq` rule wanted, without trusting a seq taken on another thread. P1 needs no `results_seq_now` in its
  present record; it needs the slot (or `kSlotNone`).
- **D12. Fence age limit** (critique 11a): `poll` reports `fence_timeout` once per record past `wait_limit_ns`; the caller
  degrades. Fences and failures leave the lock in `Actions` (11b, 11c). Secondaries decide `Cross` only at the merge (11d).
- **D13. GPU reads** (critique 8, its first option): `AfrCbRec::reads` and `gpu_read_deps` / `sync_deliver`, counted
  `rb_gpu_read_sync` and `rb_flush_gpu_read`. The same-submit case (a B-only writer before an A-run reader in one submit)
  cannot be served by waiting: `rb_read_later` sends the writer to both devices (new forcing reason `kWhyRbGpuRead`,
  bit 15) and `gpu_read_deps` never returns the current submit's record. The copy is Provisional: an earlier A write to the same bytes that lands
  between the copy and A's reader is not excluded (rare: A write, then B write, then A GPU read of one readback range with no
  host wait). The final Final copy still makes the CPU's view right.
- **D14. Storage descriptors after bind** (critique 7): `AfrCbRec::sets` holds the bound sets; the plan re-tests them
  (one byte each). The sticky-flag effect on lavapipe without `shadow_cached` remains; the bench avoids readback-class
  storage descriptors as the critique says.
- **D15. Marks.** Drop-oldest on overflow is kept (the critique does not object); a mark is kept when its point did not
  prove B. A fence re-submitted while still marked moves its mark to the new submit (slot and A queue included); since
  Vulkan only lets a fence be submitted again after it signalled and was reset, A finished the old submit, so its records
  (and those before it on that A queue) become `a_proven` and are copied Final at the next point that proves B. The old
  mark is not kept: a later wait on the fence is about the new submit and says nothing about B's old queue. Residual: an
  application that waits only on an evicted object gets the copy at the next proven point on the slot.
- **D16. Ring sizes.** Range ring default 4096 entries (each carries its masks); `WDB_TEST_AFR_RING` caps records only.
- **D17. Counters.** `AFR_RESULTS` drops `q_fill_reset`, `q_fill_avail`, `q_cross_nowait` (never shipped) and appends
  `q_cross_glitch`, `both_queue_overflow`, `rb_provisional`, `rb_recopy`, `rb_reserved_delivered`, `rb_fence_timeout`,
  `rb_gpu_read_sync`, `rb_flush_gpu_read`, `q_desync`, `both_rb_gpu_read`, `res_no_slot`. The why bits 0-13 keep the spec's
  numbering (P5 reads I5); 14 and 15 are new.

## 4. What remains to be written

1. Knobs, `ResDev`, `AFR_RESULTS_INIT` / `AFR_RESULTS` lines, cap exemptions (spec build step 2).
2. `CbState::afr_why` / `afr_rec`, codegen directives `both_timestamp`, `both_event`, `afr_query`, the `afr_rb` overloads
   with `AFR_RB_ARGS`, a read directive for critique 8, `afr_note_sets`, push-descriptor `hostread_storage`, view
   inheritance (spec 3.2-3.6); `gen.py --check`.
3. `plan_submit` in `sync.cpp` on top of P3's `cb_for`, the commit / drop paths, `take_internal_fence` /
   `give_internal_fence` / `park_internal_fence` exported through `state.h` (I3 of the spec).
4. Pairing in memory.cpp (spec 6.1-6.3, critique 11e: gate the new `BufExt` on `results_on`), `mem_rb_target`,
   `mem_rb_copy`, image format in `Wrapped::reserved`.
5. Every delivery point of 2.3, the hand-written `vkGetQueryPoolResults`, `vkResetQueryPool`, `vkGetEventStatus`.
6. Smoke scenarios `afr_readback`, `afr_query`, `afr_timestamp` and bench step 7 with the critique's corrected assertions
   (12), plus the smoke option the critique asks for (a `WAIT` read in a frame whose B submit carried queries but no
   readback); kit steps; `AFR.md` / `DESIGN.md` texts (spec section 12, step 9).
7. Unit tests of `plan_submit` on the fake devices of `mirror_stubs.cpp` (F1: Mirror route `run == nullptr`; results off
   equals `cb_runs_on`), which need the layer types.

## 5. Tested here, and not

Run on this Mac: the native build and `ctest` (all five suites green; the only failure is the expected link of the layer
dylib), `codegen/gen.py --check`, and in Docker `scripts/build-arm64-test.sh`, `scripts/test-afr-lavapipe.sh` and
`scripts/test-mirror-lavapipe.sh` (none of which runs this code: nothing in the layer includes it yet; they show the new
files build with GCC 12 and change nothing else). Mutation checks: each of these edits makes the suite fail - answering
Ready for a seq not in the ring, letting `b_done` skip Reserved records, answering Ready for a fenceless record, dropping
`query_wait`'s slot check, packing a no-slot owner as slot 0, returning the current submit's record from `gpu_read_deps`,
the old cross-slot mark merge, the old shared-slot Provisional-only rule; and (from the first round) removing masking,
the Provisional-to-Final re-copy or Reserved delivery. Not exercised: anything that needs the layer to call the core,
real memory, real fences, threads. The unit tests are single-threaded: the lock discipline in section 2 is a design, not a
tested property.

Costs under `ResDev::mu`, all linear scans of what is live (no heap after construction except `park_later_` past 64
parked fences): `mask_older` walks the live ranges once per planned readback write; `needs_marks`, `b_done`, `poll` and
`retire` walk the live records; `gpu_read_deps` walks records x their ranges. With the expected handful of live records per
frame this is noise; if the two-card day shows `rb_undelivered` in the hundreds, index the ranges by allocation.
