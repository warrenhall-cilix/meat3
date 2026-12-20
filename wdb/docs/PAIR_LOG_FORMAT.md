# Pair log format (WDB_MODE=afr, WDB_AFR_BACKEND=pair)

Same line grammar as `docs/RECON_LOG_FORMAT.md`: `<mono ns> T<tid>/<thread> <LEVEL> <TAG> key=value ...`; values contain no
spaces; `-` means absent. Pair mode is the layer above ONE VkDevice of the patched pair driver (VK_WDB_pair) that spans two identical
cards (design: `dist/reports-2616904/twocard/pairmode/PAIR-MODE-DESIGN.md`, rulings 73-76; handover notes `pairmode/M1-NOTES.md`).
Code: `src/layer/pair/`.

## Lines

| Line | Level | When |
|---|---|---|
| `PAIR_BACKEND` | INFO | once per instance: `backend= physical_devices= pair_devices= chosen=pair\|devices`; ERROR `chosen=none reason=exception` when the decision itself threw (M1R-15: the instance is then a pass-through) |
| `PAIR_INIT` | INFO | once per device: `state=on\|off reason=...`, the knobs in force (`pattern exec twin shadow dry=0\|1\|2 conflict=all\|both\|owner\|owner_big\|owner_small big=d<n>w<n>t<0\|1>\|- split_wait=other\|batch forms=new\|old\|old_spec timing spec ...`; round 3: `big=` the size rule under owner_big / owner_small, else `-`; `forms=` the spec-4 forms: `new` in use, `old` by `WDB_PAIR_FORMS=old`, `old_spec` the driver reports spec < 4), `hidden=` the extensions pair mode hides. Extra lines for `dry=1`, `dry=2`, `WDB_TEST_PAIR_NO_TWIN=1` (WARN) and `exec=both` |
| `PAIR_FATAL` | ERROR | once: `reason= where= dry=`. A fallback, refusal or loss seen by `vkGetPairInfoWDB` (PMR-4), and (ruling 81d) pair mode stopping for any other reason: `unknown_cb`, `twin_lost`, `exception` (a layer exception in the submit path), `test` (`WDB_TEST_PAIR_OFF_AT`), and from round 5 / 6 `accel_event`, `accel_shared` (a structure, its scratch or a serialization in host-visible memory would be written by both cards), `rt_bufw_event` (ray tracing shown, a buffer writer with an event). With `dry=0` it is fatal: every batch of that call and every later submit and present returns `VK_ERROR_DEVICE_LOST` and goes to the card `route=` names (round 6, M5-REVIEW F1: `a` in a two-card pattern; under pattern `b` card `b`, which ran everything since Loading, after a stop the layer made, and `none` after a driver-side loss: the batches keep their waits, signals and fence, tagged A, WITHOUT command buffers). A stop the layer made also prints `submit=` (the call's number). With `dry=1\|2` (card B executed nothing) pair mode stops, every later batch is tagged A, and the application is not told |
| `PAIR_OFF` | - | no longer written (ruling 81d: `PAIR_FATAL`); watchers still kill on it |
| `PAIR_TWIN_FAIL` | WARN | first time only: a twin could not be allocated / given the loader's dispatch / begun (`step=`); that command buffer runs on both cards, or pair mode stops (`PAIR_FATAL reason=twin_lost`) if it has a side effect |
| `PAIR_KNOB` | WARN | a pair knob with a value the layer does not take (the default is used) |
| `PAIR_SEM_UNSEEN` | INFO | round 1c (G4): the first 8 semaphores waited on that the layer never saw created (`sem= q= frame= value= v2=`): counted binary, the safe side |
| `PAIR_ASSERT` | ERROR | once per site: a plan invariant broken (never an abort) |
| `PAIR_SPLIT` | DEBUG | the first 64 and every 1000th application batch: `shape=` its driver batches (below), `dry=` |
| `PAIR_APP_TAG`, `PAIR_PNEXT` | WARN | first time only: the application chained its own tag; a split batch dropped structs |
| `PAIR_STATS` | INFO | once a second (checked at each present: `why=periodic`) and at `vkDestroyDevice` (`why=destroy`, flushed) |

| `PAIR_SYNC` | INFO | with every `PAIR_STATS` line: the shadow timelines and the processor edges (below) |
| `PAIR_XQ` | INFO | with every `PAIR_STATS` line, one per application queue: how its submits were attributed to frames (below) |
| `PAIR_SYNC_OFF` | WARN | once: the layer could not make a shadow timeline or a sink command buffer (`reason=create_failed\|sink_failed`): from then on every wait and signal is the application's own (the stage-2 plan) |
| `PAIR_SINK_FAIL` | WARN | the sink command buffer of a queue family could not be made (`step=`) |

`PAIR_SPLIT shape=`: `A<n>` / `B<n>` / `X<n>` application command buffers on card A / card B / both cards, `tA<n>` / `tB<n>` the
twins of the `<n>` command buffers next to it, on that card, `kA` / `kB` a sink (one empty layer command buffer on that card), `E` a
batch without command buffers (`Ew` with waits, `Es` with the application's signals); `~<k>` the batch carries `k` waits, `+` it
signals its card's shadow timeline (this-card scope). `shadow=0` (the default, ruling 81e/81f: the lean plan, `pair_sync.h
lean_plan`): a frame submit with the acquire's binary wait is `A1~1,tB1` (owner A) or `tA1~1,B1` (owner B: card A's batch, here the
twin, goes first with the waits; card B's batch carries `waitOtherCard`); with `WDB_PAIR_SPLIT_WAIT=batch` `Ew,B1,tA1`. `shadow=1`:
`B1~1+,tA1+,Es`.

## `PAIR_SYNC` (stage 3: the shadow timelines, design 3.6 as built)

Totals since the device was created. Per application queue q and card c the layer owns a timeline `L[q][c]`; the one-card batch that ends
a card's work in an application batch that signals carries `L[q][c] = ++n` (this-card scope), and so does every sink. The application's
signals go on an empty batch of their own (merged: `signalScope` is per batch, so one batch cannot carry both).

| Field | Meaning |
|---|---|
| `shadow` | `on`, or why it is off: `off_knob` (`WDB_PAIR_SHADOW=0`), `no_timeline_feature` (the application did not enable timeline semaphores), `create_failed`, `sink_failed` |
| `queues` | application queues seen |
| `sh_waits` | waits rewritten to the waiting card's own share of the producer (one per card that got one) |
| `sh_free` | a known producer had nothing on the waiting card: no wait needed there |
| `wait_kept` | waits kept as the application made them: no producer the layer submitted (a host signal, the acquire, wait-before-signal), or `keep_waits` / DRY |
| `kept_known` | of those, the producer was known (DRY and `WDB_TEST_PAIR_KEEP_WAITS`: what a real run would have rewritten) |
| `kept_unreached` | a kept wait that a card of the queue did not get in this batch (the batch does not reach that card). Shadow on: carried as `owed_app` (M1R-8). Shadow off (round 1c, G2): carried too, see `lean_owed`, `owe_other`, `lean_w_one` |
| `in_both` | waits passed unchanged to a both-card batch |
| `bin_both`, `bin_b`, `bin_sink`, `bin_kept` | where each binary wait was consumed: in a both-card batch, in the first card-B batch, in a card-B sink at the end, kept (no producer known: on the first batch) |
| `sinks`, `sinks_pre` | sink batches (to cover a card's work before a signal, to consume a binary on B, or, `sinks_pre`, to carry owed waits before a both-card batch) |
| `shadow_sigs` | shadow values signalled |
| `empty_sig` | empty batches made to carry an application batch's signals |
| `empty_app`, `empty_waits`, `empty_signals` | application batches without command buffers (decision Q10 a: passed merged), of them with waits, with signals |
| `owed`, `owed_used` | waits owed by a card the application batch did not reach (Vulkan orders a wait before all later work of the queue), and applied to its later batch or sink |
| `owed_app` | of `owed`: kept timeline waits (no recorded producer) carried as the application's own semaphore (M1R-8) |
| `lean_w`, `wait_dup`, `wait_other` | shadow off (the lean plan): leading empty wait batches (a split batch with a binary wait whose card-A batch cannot go first, or `WDB_PAIR_SPLIT_WAIT=batch`; since round 1c also a card-B-only batch with a binary wait), timeline waits repeated on card B's first batch, card-B batches given `waitOtherCard` by a split |
| `lean_owed`, `lean_owed_used` | round 1c (G2), shadow off: timeline waits of a one-card batch owed to the other card (the application's own semaphore and value), and those put on that card's next batch with command buffers on the queue |
| `owe_other`, `owe_other_used`, `owe_other_sink` | round 1c (G2), shadow off: a card-A-only batch consumed a binary wait: card B's next batch with command buffers on the queue carries `waitOtherCard` (`used`); when that batch runs on both cards a card-B sink with the flag goes before it (`sink`) |
| `lean_w_one` | round 1c (G2): of `lean_w`, card-B-only batches with a binary wait (the waits on a leading empty batch, which reaches both cards) |
| `waits_tl`, `waits_bin`, `waits_tl_rec`, `waits_bin_rec`, `waits_unseen`, `wait_other_unseen` | round 1c (G4): every application wait by the layer's classification (timeline / binary; `_rec`: its producer was recorded), waits on semaphores the layer never saw created (counted binary), and wait batches / `waitOtherCard` made because of such a wait |
| `sems_tl`, `sems_bin` | round 1c (G4): semaphores created through the hook, by type |
| `host_signals` | `vkSignalSemaphore` calls recorded as "no GPU work" (M1R-9) |
| `fence_batches` | empty batches added so that a call's fence is signalled by a merged batch |
| `records`, `sems_recorded` | application signals recorded; semaphores with records now |
| `present_waits` | binary waits of presents (kept; the records are consumed) |
| `cpu_waits`, `cpu_wait_edges` | `vkWaitSemaphores` calls (wait-all only give edges), and edges made |
| `counter_reads`, `counter_edges` | `vkGetSemaphoreCounterValue` calls, and edges made (the newest recorded signal the value proves done, PMR-7 c) |
| `idles`, `wait_idle_q`, `wait_idle_dev` | edges made by idles; `vkQueueWaitIdle` / `vkDeviceWaitIdle` calls (passed through: they act on both cards) |
| `acquire_forgets` | acquire semaphores whose old record was dropped |
| `unknown_queue` | queues first seen at a submit (not through `vkGetDeviceQueue(2)`: family taken as 0) |
| `keep_waits`, `drop_waits` | the test knobs |

## `PAIR_XQ` (stage 3: frame attribution, design 3.5 as corrected by PMR-7 and ruling 75)

One line per application queue. `rule` counts each submit once: `loading` (before the first present), `presenter` (rule 1: made by the
thread that presents; its call order is exact), `gpu_wait` / `cpu_wait` / `counter_read` / `idle` (rule 2: anchored by an edge to a
producer on another queue, the strongest kind named), `unanchored` (rule 3, decision Q4: no edge; its command buffers run on both
cards unless single-card). With the present count as the frame clock a producer's frame is never above the counter, so rule 2's
`max(producer, counter)` is the counter; `ahead` counts the contrary (expected 0).

| Field | Meaning |
|---|---|
| `q`, `family`, `index`, `known` | the queue's dense index (the shadow timelines' `q`), its family and index (`known=0`: not seen through `vkGetDeviceQueue(2)`) |
| `submits` | submits on it |
| `loading`, `presenter`, `gpu_wait`, `cpu_wait`, `counter_read`, `idle`, `unanchored` | by rule (above) |
| `ahead` | a producer frame above the counter |
| `same_q_edges` | edges ignored because the producer was on this queue (vkd3d's serialising binary and transition timeline) |
| `cbs`, `both_unanchored` | command buffers submitted on it; of them run on both cards because their submit was unanchored |
| `batches`, `sinks`, `sh_waits`, `wait_kept`, `empty_app` | driver batches planned, sinks, rewritten and kept waits, empty application batches on this queue |
| `n_a`, `n_b` | the last shadow values of the queue's two timelines |

## `PAIR_STATS`

Every count is a total since the device was created. The `us_*` and `*_f` columns are per frame: on a `why=periodic` line over the
interval since the previous `PAIR_STATS` line, on the `why=destroy` line over the whole run (`iv_frames` frames either way).

### State and frames

| Key | Meaning |
|---|---|
| `state` | `on` pair mode running; `off` turned off / refused (every tag A) |
| `dry` | DRY mode (`WDB_PAIR_DRY`): everything below is counted as planned; card B executes nothing. 1: the driver gets each application batch as it is, tagged A; 2: the plan with the shadow rewrite active, every batch tagged A |
| `shadow` | as `PAIR_SYNC shadow` |
| `fatal` | 1 after `PAIR_FATAL` |
| `frames` | presents (the frame clock; frame 0 = Loading, before the first present) |
| `frames_a`, `frames_b` | frames by planned owner (pattern; Loading counts as A) |
| `present_b` | presents actually tagged card B (0 under DRY) |

### Submits and driver batches

| Key | Meaning |
|---|---|
| `submits`, `app_batches` | application `vkQueueSubmit*` calls and their batches |
| `a_path_submits` | submits sent with every batch tagged A because pair mode was off |
| `batches_a`, `batches_b`, `batches_both` | driver batches by card **as planned** (what a real run sends) |
| `batches_twin` | of those, twin batches (the other card's batch of a split) |
| `batches_wait` | of those, empty batches carrying waits (stage-2 plan: an application batch that split carries its waits on one leading both-card batch; shadow plan: an application batch without command buffers that waits) |
| `batches_empty` | of those, batches with no command buffers, and sinks (stage 3: every signalling application batch has one empty batch for its signals) |
| `sent_a`, `sent_b`, `sent_both` | driver batches by card **as sent**; equal to the planned ones except under DRY (`sent_b = sent_both = 0`) |
| `drv_app`, `drv_twin`, `drv_sink`, `drv_appempty`, `drv_wait`, `drv_sig`, `drv_fence` | driver batches **as sent**, by kind (ruling 81f): application command buffers, twins, sinks, the application's own empty batches, layer-made wait / signal / fence carriers |
| `drv_f`, `app_batches_f` | driver batches sent and application batches, per frame over the interval |
| `dry_twin_batches` | DRY: planned twin batches not sent (stage 3: a twin batch that carries waits or a shadow signal is sent as a sink on card A instead) |
| `splits` | application batches that became more than one driver batch |
| `forms` | round 3: `new` when the spec-4 forms are in use (`WDB_PAIR_FORMS=auto` and driver spec >= 4), else `old` |
| `drv_d7`, `drv_scoped` | round 3: batches sent with `VkPairBatchInfoWDB`: tagged empty batches (the D7 flag: their waits reach their card's queue only, no kernel job), batches with per-signal scopes (the shadow signals with a card scope next to the application's merged ones) |
| `f4_sinks_gone`, `f4_sinks_d7`, `f4_empties_gone` | round 3: what the forms did to the spec-3 plan: sinks merged away (their signal rides on the previous batch), sinks sent as tagged empty batches (they carry waits), empty signal / fence carriers merged away. Under the forms `batches_*` still count the spec-3 plan; `drv_*` / `sent_*` what was sent |

### Command buffers by placement

Counted at each submit of a command buffer (a command buffer submitted twice counts twice).

| Key | Meaning |
|---|---|
| `cbs` | application command buffers submitted |
| `cb_owner` | owner card in full, nothing for the other card (its twin is empty) |
| `cb_twin` | owner card in full, its twin on the other card |
| `cb_both` | both cards in full (one both-card batch) |
| `cb_conflict` | ruling 60 buffer writes with a non-timestamp side effect: owner only (plus its twin), counted (ruling 75 PMR-1) |
| `cb_unknown` | no layer state (or an unknown secondary): pair mode turned off at that submit (PMR-19) |
| `cbs_side`, `cbs_ts` | command buffers with a non-timestamp side effect / with timestamp writes |

Both-card command buffers by reason (a command buffer counts under every reason that applies):

| Key | Reason |
|---|---|
| `both_loading` | Loading (before the first present): EVERYTHING runs on both cards (ruling 81b), side effects and conflicts included |
| `both_side_loading` | of those, command buffers with a non-timestamp side effect (written twice, last writer wins) |
| `both_exec` | `WDB_AFR_EXEC=both` |
| `both_bufw_bind` | ruling 60 bufw_bind / draw / dispatch: a bound pipeline may write a storage (texel) buffer or store through an address (SPIR-V reflection at creation, inline stage SPIR-V and pipeline libraries included; unreflected pipelines count) |
| `both_bufw_dst` | ruling 60 bufw_dst: an image-to-buffer copy, query-result copy or buffer marker into a buffer that is not host-visible |
| `both_bufw_xfb` | ruling 60 bufw_xfb: transform feedback |
| `both_twin_bad` | the command buffer's twin failed (no side effect: it runs in full on both cards instead) |
| `ts_both` | buffer-writing with timestamp-only side effects: both cards, last writer wins (ruling 75 PMR-1) |
| `both_cf_hvdst` | buffer-writing whose only side effect is a readback into host-visible memory: both cards under `WDB_PAIR_CONFLICT=both` or `all` (ruling 81c) |
| `both_cf_all` | round 1c (G1): any other conflict, run on both cards under `WDB_PAIR_CONFLICT=all` (the default when the pattern gives frames to both cards) |
| `both_loading_event` | Loading command buffers that use events (ruling 81b runs them on both cards too: the hazard `cf_event_kept` avoids after Loading) |

Conflicts by reason (the side effects of the `cb_conflict` command buffers; one may count under several):

| Key | Side effect |
|---|---|
| `conflict` | the number of conflict command buffers (= `cb_conflict`) |
| `cf_query` | occlusion / statistics / other queries (begin, end, reset of a non-timestamp pool) |
| `cf_event` | events (set, reset, wait) |
| `cf_marker` | a buffer marker into host-visible memory |
| `cf_hvdst` | a transfer or query-result copy into host-visible memory (a readback), or into a buffer the layer does not know (a conflict only with another side effect, or under `WDB_PAIR_CONFLICT=owner`) |
| `cf_hvstore` | a writing pipeline bound with a descriptor set (or push descriptors) holding a storage (texel) buffer in host-visible memory: a shader may store into shared memory (M1R-11). Stores through a buffer device address are not visible to the layer |
| `cf_event_kept` | round 1c (G1): conflicts kept on the owner under `all` because they use events (an event is one shared word on the pair driver: run on both cards, one card's reset can strand the other card's wait, or its set release the other's wait early) |
| `cfb_query`, `cfb_marker`, `cfb_hvdst`, `cfb_hvstore` | round 1c (G1): the side effects of the conflicts that ran on BOTH cards (written twice, last writer wins; the processor reads after the merged signal) |
| `conflict_mode` | `all`, `both`, `owner`, `owner_big` or `owner_small` (`WDB_PAIR_CONFLICT`) |
| `cf_big_owner`, `cf_big_both`, `cf_small_owner`, `cf_small_both` | round 3 (ruling 89d), `owner_big` / `owner_small` only: event-free conflicts after the first present by size (the `WDB_PAIR_BIG_*` rule, judged at placement from the dispatches / draws counted while recorded) and by where they ran (owner only, or both cards); 0 under the other modes |
| `exceptions` | layer exceptions in the submit path (ruling 81d) |

PMR-8 (counted, not acted on):

| Key | Meaning |
|---|---|
| `hv_storage_live` | live buffers with storage usage bound to host-visible, host-cached memory (not the write-combined type Direct3D upload heaps use): a both-run shader could write them from both cards |
| `bufw_hvs` | buffer-writing command buffers submitted while `hv_storage_live > 0` |

### Twins (design 4.1, ruling 73.4)

| Key | Meaning |
|---|---|
| `twins` | twins in the plan (submitted, or dropped by DRY / the no-twin knob) |
| `twin_cmds` | commands in those twins (includes replayed render-pass ends and subpass changes) |
| `twin_cmds_rec` | twin-class commands recorded into twins (all recordings, submitted or not) |
| `twins_dropped` | twins not submitted because of `WDB_TEST_PAIR_NO_TWIN=1` |
| `twins_alloc` | twin command buffers allocated (one per application command buffer that ever needed one; reused afterwards) |
| `twin_fail` | allocation / begin / end failures |
| `twin_rp` | legacy render passes replayed empty in twins |
| `twin_waitev` | `vkCmdWaitEvents*` replayed in twins as a pipeline barrier (PMR-15) |
| `twin_left_swap` | transfers into swapchain images left out of twins |
| `twin_sec_exec` | secondaries' twins executed from a primary's twin |
| `app_tags`, `pnext_dropped`, `submit_errors` | as named |

### Timing (per frame over the interval)

| Key | What is timed |
|---|---|
| `us_classify` | placing every command buffer of every submit (`place_batch`) |
| `us_hooks` | the layer's own part of every intercepted `vkCmd*` and begin / end / reset, before the application's driver call |
| `us_twin` | recording into twins: the driver call into the twin, plus allocating and beginning twins |
| `us_split` | planning and building the driver batches of every submit |
| `us_present` | the layer's part of each present (tag, health poll, frame clock, statistics), without the driver's call |
| `us_total` | the sum of the five above: the layer's processor time per frame that is measured |
| `us_drv_submit`, `us_drv_present` | the driver's own submit and present calls (the present may block on the presentation engine) |
| `hooks_f`, `twin_cmds_f`, `submits_f` | intercepted commands, twin commands and submits per frame |
| `clock` | `rdtsc` (x86-64), `cntvct` (aarch64), `steady`, or `off` (`WDB_PAIR_TIMING=0`) |
| `clock_ns` | the cost of one clock read, measured at device creation as 4096 back-to-back reads: a lower bound (reads inside real work may cost more, out-of-order execution overlaps them less) |
| `reads_f` | clock reads per frame (2 per hook, 2 per twin command, 2 per classify / split / driver submit, 4 per present) |
| `us_measure` | `reads_f x clock_ns`: an estimate of what the measuring itself adds per frame |

Not measured: the call from the loader into the layer and back for every intercepted command (the trampoline), commands the layer
does not intercept (their pointers are the driver's own), and the statistics line itself.

Ticks become nanoseconds by the ratio of ticks to `steady_clock` time since the device was created (no calibration loop at start-up;
the first second's ratio is the least accurate).

## Round 2 diagnostics (pair_diag.cpp; every knob off by default; measurement only)

With every `WDB_PAIR_DIAG_*` knob unset none of these lines is written and nothing below runs. One `PAIR_DIAG dev= gputime=on(host_reset)|on(cmd_reset)|off|query_pool_failed period_ns= lists= submit= bufcmp= bufcmp_mb= dry=` line at device creation when any is on. All periodic lines come with every `PAIR_STATS` (once a second) and cover the interval since the previous one.

- `PAIR_GPUTIME dev= why= frames= ms_f_a= ms_f_b= idle_ms_f_a= idle_ms_f_b= stamped_batches= stamped_cbs= read_batches= skipped_full= skipped_both= lost= pending= (...): a_<class>=<ms per frame>/<command buffers per frame> ... b_<class>=...`
  (`WDB_PAIR_DIAG_GPUTIME=1`). GPU time of every application command buffer of a one-card batch, from a top-of-pipe and a bottom-of-pipe timestamp
  written by a small layer command buffer before and after it (n + 1 stamps for n command buffers, in the same batch): command buffer j's time is
  `bottom(j+1) - max(top(j), bottom(j))` (the overlap with the previous one counts once, a semaphore wait before the batch not at all), in the
  card's own clock (`timestampPeriod`). Classes: `owner_only`, `owner_twin` (its twin goes to the other card), `conflict` (buffer writes and a
  host-visible side effect, placed on both cards; before round 3 also the owner-only ones), `conflict_owner` (round 3: such a list placed on its
  frame's owner only: `conflict=owner`, the big list under `owner_big`, the small ones under `owner_small`), `both_bufw`, `both_other`, `twin` (a twin batch on the other card), `loading`. Per card
  (`a_`, `b_`). Summed over queues: queues overlap on the GPU, so the sum can exceed the frame time. Both-card batches are never stamped
  (INTERFACE.md 6: one writer per query slot): `skipped_both` counts their command buffers. `idle_ms_f_*`: the gaps on each queue between the end of
  one stamped batch and the start of the next (summed over queues).
- `PAIR_GPUQ dev= why= frames= (...): <card>_q<i>=<busy ms>/<idle ms>/<stamped batches>` per frame, per card and application queue (the
  `PAIR_XQ q=` index).
- `PAIR_GPUTOP dev= why=periodic|run|destroy rank= sig= class= q= cards= ms_f= per_frame= us_each= draws= dispatches= bp= flags=`: the lists
  (signature: the first 16 pipelines a command buffer binds, its class) with the most GPU time over the last five intervals (`run`: every 30
  intervals, the whole run so far). `draws` / `dispatches` need `WDB_PAIR_DIAG_LISTS=1` (0 otherwise). P4-DIAG: with the round-19 pipeline hashing on, the line
  ends with `pipes=<h1+h2+...>` (see the last section).
- `PAIR_LIST dev= sig= frame= q= class=conflict bp= draws= dispatches= flags= pipelines= label= writing=[<pipeline>[<why>|<name>] ...] wsets= via_sets{...} push_desc{...} bda_in_push_constants{...} readbacks{...}`
  (`WDB_PAIR_DIAG_LISTS=1`), once per new conflict signature (64 at most): why each bound pipeline may write a buffer (`ssbo(set.binding[,array])`,
  `texel_buffer(...)`, `bda_store`, `unreflected`, `unknown_module`), the buffers in the writable bindings of the sets bound with a writing
  pipeline at its draws / dispatches (`n MiB hv=<count>/<MiB> dl=<count>/<MiB> unknown` and the four largest device-local ones:
  `handle:MiB:usage:seq<creation ordinal>:name`; usage letters S storage, T storage texel, I indirect, V vertex, X index, U uniform, A device
  address), storage buffers in push descriptors, buffers whose device address appeared in push constants, readback destinations.
  `PAIR_LISTS dev= why= signatures= lines= conflicts_per_frame_by_sig: <sig>:<per frame> ...` per interval.
- `PAIR_DIAG_SUBMIT dev= why= thread=<id>/<name> calls_f= us_f= us_call= max_us_run= over_1ms= over_5ms=` (`WDB_PAIR_DIAG_SUBMIT=1`, needs
  `WDB_PAIR_TIMING=1`): time inside the driver's `vkQueueSubmit*` per thread (one line per thread that submitted in the interval).
- `PAIR_BUFCMP dev= scan= frame= regions= MiB= differ_buffers= differ_MiB= candidates= candidate_MiB= excluded_no_transfer_src=`
  (`WDB_PAIR_DIAG_BUFCMP=N`): every N frames, at the present and on the present queue, the next device-local buffers (storage / texel / indirect /
  vertex / index usage, with TRANSFER_SRC) in creation order, up to `WDB_PAIR_DIAG_BUFCMP_MB` MiB, are copied on card A into one host-visible
  staging buffer and on card B into another (two batches tagged A and B, one fence); a worker thread compares them (8-byte words; `differ_MiB` =
  differing words x 8). Under DRY no copy is made and the line has `why=` and the candidates only. `PAIR_BUFDIFF dev= scan= frame= buf= seq= size=
  usage= name= diff_bytes= first_diff= scans= diff_scans=` for each differing buffer (the first 400 lines); `PAIR_BUFDIFF_SUM` at
  `vkDestroyDevice`. An application destroying a buffer (or freeing memory) a scan in flight reads waits for that scan first.

## Round 4 diagnostics: the pipeline and the application's waits (raw records; pair_diag.cpp; off by default; measurement only)

`WDB_PAIR_DIAG_PIPE=1` (turns `WDB_PAIR_DIAG_GPUTIME`'s stamping on) and / or `WDB_PAIR_DIAG_APPWAIT=1` write one raw record per line into
`<the layer log>.D<n>.pipe.txt` (one file per pair device; buffered, flushed at every present and at `vkDestroyDevice`). The layer log gets one
`PAIR_DIAG dev= pipe= appwait= raw=<path> calibration=on|off|off(no_host_reset)` line. Every processor time is `CLOCK_MONOTONIC` in ns
(steady_clock); GPU times are raw ticks of the card's own clock (period in `H`). Handles are hex. The analyser is
`pairmode/logs/5/analysis/pipe.py` (reports dir).

| Record | Fields | When |
|---|---|---|
| `H` | `wdb-pair-pipe 1 dev= pid= period_ns= ts_mask= dry= pattern= pci_a= pci_b= pipe= appwait= host_reset= t0=` | once |
| `T` | `<thread id> <name>` (the layer's own thread id, the thread's name) | a thread's first record |
| `Q` | `<queue index> <VkQueue> <family> <index> <shadow lane A> <shadow lane B>` (0 when the shadows are off) | a queue's first submit |
| `S` | `<call> <thread> <queue index> <frame> <t_entry> <t_drv0> <t_drv1> <fence> <result> <driver batches>`: one driver call; t_entry = the layer's hook entered, t_drv0 / t_drv1 = the driver's call | PIPE or APPWAIT |
| `D` | `<call> <batch> <tag> <waitOtherCard> <signalScope> <scoped> <d7> <command buffers> <stamp slot or -1> <waits> <signals> <w list> <s list>`; lists are `sem:value,...` (the first 8; value 0 for a binary) or `-` | PIPE, per driver batch |
| `G` | `<call> <batch> <card A/B> <queue index> <frame> <top0> <bot0> <botN> <busy ns> <largest cb ns> <its class> <class mask hex> <its signature> <cbs>`: the batch's first stamp (top / bottom of pipe) and last stamp (bottom of pipe) in ticks; the batch ran from max(top0, bot0) to botN | PIPE, when the stamps are read (2+ frames later) |
| `C` | `<card> <lo> <hi> <ticks> <polls> <frame>`: the card's clock against the processor's: a thread polls a fresh stamp (pinned meanwhile) without waiting until it lands; the tick lies between lo (the start of the last poll that missed it) and hi (the end of the poll that saw it); lo = 0: it was already there (an upper bound only) | PIPE, ~4 a second per card; only with host query resets (vkd3d enables them) |
| `P` | `<frame> <thread> <VkQueue> <card> <t0> <t1> <result> <wait semaphores>`: the driver's present call | PIPE or APPWAIT |
| `W` | `<kind> <thread> <t0> <t1> <result> <timeout> <flags> <objects>`: kind `wait_sems` (objects `sem:value,...`, flags = VkSemaphoreWaitFlags), `wait_fences` (fences; flags 1 = wait all), `acquire` (`sem:fence:image`), `queue_idle`, `device_idle` | APPWAIT, every call (a zero-timeout wait on one fence counts as a poll, F) |
| `K` | `<thread> <sem> <old value> <new value> <polls at the old value> <first poll at the old value> <the poll that saw the new>`: `vkGetSemaphoreCounterValue` polls, one record per change of the value a thread sees | APPWAIT |
| `F` | `<thread> <fence> <polls> <first poll> <the poll that saw it signalled>`: `vkGetFenceStatus` / zero-timeout `vkWaitForFences` polls before a success | APPWAIT |
| `E` | `destroy t= lines=` | at `vkDestroyDevice` |

Cost: one `D` / `G` line per driver batch, an `S` per call (Cyberpunk at ~100 fps: ~1 MB/s); the calibration thread spins up to 40 ms ~8 times a
second on one processor core. Both-card batches are not stamped (INTERFACE.md 6): their GPU time is not seen.

## Round 5: acceleration structures and the one-card patterns (`PAIR_ACCEL`, with every PAIR_STATS line)

`PAIR_ACCEL dev=D<n> why=periodic|destroy|... rt=shown|hidden onecard=solo|twins|- frames= cb_accel= accel_both= accel_moved=
accel_side= accel_off= accel_loading= as_build= as_update= as_cmds= as_indirect= as_copy= as_copy_mem= as_props= cb_trace= trace_cmds=
cb_solo= conflict_mode= rt_moved= rt_off= as_hv= as_hv_off= as_compact= as_props_compact= as_props_compact_both= as_ser_hv= as_addr_unknown=
off_b= off_dropped=` (totals since the device was created; the fields from `rt_moved` on are round 6's):

| field | meaning |
|---|---|
| `cb_accel` | command buffers submitted in a frame (not Loading) that build, update or copy an acceleration structure (vkCmdBuildAccelerationStructures(Indirect)KHR, vkCmdCopyAccelerationStructure(ToMemory)KHR, vkCmdCopyMemoryToAccelerationStructureKHR) |
| `accel_both` | ... run on both cards (the rule; 0 in mode b under solo) |
| `accel_moved` | ... that the placement without the round-5 rule would have put on one card (owner + twin, a conflict on its owner, the size rule) |
| `accel_side` | ... with a host-visible side effect (e.g. a compacted-size query): written by both cards, last writer wins |
| `accel_off` | ... with an event: pair mode stopped (`PAIR_FATAL`/`PAIR_OFF reason=accel_event`) |
| `accel_loading` | such command buffers in Loading (both cards anyway) |
| `as_build`, `as_update` | geometry infos built (mode BUILD) / updated (mode UPDATE); `as_cmds` build commands, `as_indirect` of them indirect |
| `as_copy`, `as_copy_mem`, `as_props` | structure copies, copies to / from memory, vkCmdWriteAccelerationStructuresPropertiesKHR (any command buffer) |
| `cb_trace`, `trace_cmds` | command buffers with vkCmdTraceRays*KHR, and those commands |
| `cb_solo` | command buffers placed by `WDB_PAIR_ONECARD=solo` |
| `rt_moved`, `rt_off` | round 6 (F2): with ray tracing shown, buffer-writing command buffers the placement would have run on one card that run on both cards instead; and those with an event, which stopped pair mode (`rt_bufw_event`) |
| `as_hv`, `as_hv_off` | round 6 (F4 / F9): command buffers that write a structure (its buffer, from `vkCreateAccelerationStructureKHR`), its build scratch or a serialization (their addresses, mapped back to a buffer through `vkGetBufferDeviceAddress*`) into host-visible memory; and those that stopped pair mode (`accel_shared`: they would have run on both cards) |
| `as_compact`, `as_props_compact`, `as_props_compact_both` | round 6 (F3): copies in mode COMPACT; compacted-size property writes; ... in command buffers run on both cards in a frame (one shared query slot written by both cards; `WDB_PAIR_DIAG_ASCMP` measures whether the two sizes agree) |
| `as_ser_hv` | round 6 (F9): serializations (vkCmdCopyAccelerationStructureToMemoryKHR) into host-visible memory |
| `as_addr_unknown` | round 6: scratch / serialization addresses the layer could not map to a buffer (counted, NOT flagged) |
| `off_b`, `off_dropped` | round 6 (F1): application batches with command buffers sent after a fatal stop to card B (pattern b), or sent without their command buffers (a driver-side loss under b) |

Round 6: `PAIR_INIT ... rt=shown|hidden offroute=a|b` (where a fatal stop the layer makes would send the batches); under ray tracing in a
pattern that is not solo the conflict setting is `all` whatever `WDB_PAIR_CONFLICT` says (`PAIR_KNOB ... is refused with ray tracing shown`).

`PAIR_ASCMP dev= why= runs= compared= equal= differ= unavailable= max_a_gt_b= max_b_gt_a= tracked= destroy_waits=` (with every PAIR_STATS,
`WDB_PAIR_DIAG_ASCMP=N`, round 6, M5-REVIEW F3): every N frames each card writes the compacted size of up to 64 structures whose compacted
size the application queried in the last 2N frames into query slots only that card writes (two batches tagged A and B at the present,
after the frame's work); a later present compares them. `PAIR_ASDIFF dev= as= compacted_a= compacted_b= frame=` (ERROR, first 20): the two
cards disagree, so a COMPACT copy both cards run is sized by one of them. Not under DRY nor solo. A structure (or a buffer / memory) the
application destroys while a comparison that names it is in flight is waited for first (`destroy_waits`).

GPU time (`WDB_PAIR_DIAG_GPUTIME`): class `accel` = a frame's command buffers with acceleration-structure work.

## Round 7: stage 0 of SUBLIST-DESIGN.md (the per-command class model; no driver change; every knob off by default)

`PAIR_INIT ... segmodel=off|on|on+test|wrongclass segtime=0|1 rt_reflect=0|1 xwait=0|1`: the class model (`on+test`: the pair mock's test
entry `vkCmdPairTestClassWDB` was found, `wrongclass`: the negative control), SEGTIME in force (DRY only), ray-tracing pipelines placed by
their reflection, PM-2's explicit card-B waits. `PAIR_KNOB dev= stage 0: <why>; refused` when SEGTIME is asked outside DRY or the model
together with `WDB_PAIR_DIAG_LISTS`.

The class of each command (`pair_logic.h cmd_class`, SUBLIST-DESIGN.md 4.1): BOTH = a draw / dispatch / trace whose bound pipeline may write a
buffer (every stage reflected, ray-tracing stages and libraries included; unknown or unreflectable = writing), a draw under transform feedback,
a copy / fill / update / image-to-buffer copy / marker into memory that is not host-visible, every structure build / update / copy, a secondary
(`vkCmdExecuteCommands`: undecided), and image-only work under the application's conditional rendering (`forced`); OWNER = image-only work,
transfers into images, anything into host-visible memory, timestamps, query begin / end / reset, query-result copies, structure property writes.
Timestamps, queries, query-result copies, property writes and markers are POINTS: they never start or end a span. Barriers carry no class.

- `PAIR_SEGMODEL dev= why= model=on|wrongclass frames= cbs_f= changes_f= changes_any_f= key_changes_f= runs_owner_f= runs_both_f=
  in_render_changes_f= in_query_changes_f= condrender_changes_f= forced_f= undecided_f= lists_owner_f= lists_both_f= lists_mixed_f= lists_none_f=
  cf_cbs_f= cf_changes_f= cf_mixed_f= accel_cbs_f= accel_changes_f= both_cbs_f= both_changes_f= both_mixed_f= side_both= bufw_owner=
  secondary_cbs= unstamped= rt_pipes= rt_pipes_write= rt_libs= rt_deferred= (...): <kind>=<owner>/<both> ...` (`WDB_PAIR_SEGMODEL=1` or
  SEGTIME; with every `PAIR_STATS`, run-long, per frame over the frames presented; Loading not counted). `changes`: class changes between
  consecutive work commands of a command buffer (the cuts mechanism S would make); `changes_any`: points included; `key_changes`: span-key
  changes (class, structure work, trace: SEGTIME's stamps); `in_render` / `in_query` / `condrender`: changes inside a render scope, an active
  query, the application's conditional rendering; lists by what they hold (`mixed`: both classes: a sub-list split would cut it); `cf_*` the
  conflict lists, `accel_*` the structure lists, `both_*` the lists placed on both cards; `side_both` / `bufw_owner` are non-zero only under
  the negative control; `rt_pipes` ray-tracing pipelines reflected (`_write`: of which may write a buffer), `rt_libs` libraries,
  `rt_deferred` created through a deferred operation (not reflected: they stay unknown = writing). Per kind (`draw`, `dispatch`, `trace`,
  `xfer_buf`, `xfer_img`, `i2b`, `query_copy`, `ts`, `query`, `marker`, `accel_build`, `accel_copy`, `accel_props`, `clear_att`, `exec_sec`):
  commands a frame classed OWNER / BOTH.
- `PAIR_SEGTIME dev= why=periodic|destroy|total frames= lists_f= stamps_f= ms_f= ms_f_owner= ms_f_both= ms_f_none= ms_f_accel=
  ms_f_trace_owner= ms_f_trace_both= f_all= bothlists_ms_f= bothlists_f= bothlists_accel_ms_f= cf_ms_f= cf_f= accel_lists_ms_f= accel_lists_f=
  accel_share_rt= changes_f= key_changes_f= bothlists_changes_f= unstamped= lost= incomplete= nochunk= secondary= pending= chunks_free=`
  (`WDB_PAIR_DIAG_SEGTIME=1`, DRY only, implies the model; with every `PAIR_STATS`; `why=total` once at `vkDestroyDevice` after every stamp was
  read: the whole run). A bottom-of-pipe timestamp is written INTO each primary command buffer at its start, before every work command that
  changes the span key, and at its end (the layer's own query pool, in chunks of 32 stamps); a span's time is the difference of its two
  stamps, read a few frames later. `ms_f_*`: GPU ms per frame by span class; `f_all` = both / (owner + both) over every list; `bothlists_*`
  over the lists a real run puts on both cards (conflict on both, other buffer writers, structure lists): **`bothlists_f` is the design's f**;
  `cf_*` the conflict lists wherever they run; `accel_lists_*` the structure lists; `accel_share_rt` = structure-work time / all time (the build
  share at the ray-tracing settings); `unstamped`: span changes where no stamp could be written (a legacy render pass or multiview: the span
  merges with the next); `lost`: recordings whose stamps never became available; `incomplete`: submitted command buffers not fully stamped
  (no chunk free, a secondary); `nochunk`: chunk requests refused (pool full).
- `PAIR_SEG dev= why= rank= sig= class= q= per_frame= ms_f= ms_owner= ms_both= f_both= ms_accel= ms_trace= ms_none= changes= key_changes=
  draws_owner= draws_both= disp_owner= disp_both= builds= traces= in_render_changes= in_query_changes= condrender_changes= forced= undecided=
  unstamped=`: the lists (GPUTIME's signature and class) with the most SEGTIME time, 12 per interval, 40 in the total; `ms_*` and counts per
  list occurrence, `ms_f` per frame.
- Cost: the model installs draw / dispatch / conditional-rendering intercepts (timed in `us_hooks`); on the pair mock (lavapipe) it added
  0.009 us per classed command (afr_gamelike: 5813 classed commands a frame, `us_hooks` 1.5 -> 53 us a frame, round 7). SEGTIME also writes
  timestamps into the lists: on lavapipe they cost ~0.6-1.2 ms a list of GPUTIME's time, and its spans summed to 0.81 of GPUTIME's time of the
  same lists (round 7, M7-STAGE0.md): read f as a share, not the absolute times.
- `PAIR_XWAIT dev= why= marks= flags= sinks= had=` (`WDB_PAIR_XWAIT=1`, PM-2 of REVIEW9; not in DRY): card-A batches with a command buffer
  that writes shared (host-visible) memory or a timestamp; card-B batches given `waitOtherCard` because of one; card-B sinks with it put
  before a both-card batch; card-B batches that already carried it.

## Round 8 (M8-XWAIT.md): every cross-card order kept by the layer (`WDB_PAIR_XWAIT=1`; not in DRY)

`PAIR_XWAIT` gains (after `had=`): `inherit` card-A batches marked because card A waited there for another queue's card-A shared write
(row 2 transitively); `addr` marks from a device-address store while host-visible device-address memory lives (row 12); `xq` / `xq_dedup`
card-B waits on `L[q][A] >= xa` added for a producer on another queue whose card-A share wrote shared memory (shadow plan, row 2) / not
added because card B on that queue already waits for that value; `rec_xa` application signals whose record carries xa; `hv_bda`
host-visible device-address allocations alive at the line; `gw_both_loading`, `gw_both_frame`, `gw_one` command buffers with a GPU-side
wait (`vkCmdWaitEvents*`, a query-result copy with `VK_QUERY_RESULT_WAIT_BIT`) placed on both cards in Loading / in a frame / on one card
(REVIEW10 R10-F6); `export_dl` device-local allocations made for export (per card on the pair driver); `frames`, `flags_f`, `sinks_f`,
`xq_f` per frame. A query-result copy now also marks (it reads a pool the other card may reset next).

The pair mock's `WDBPAIR_XSYNC=1` (no implicit B-after-A order) prints `WDBPAIR_XSYNC_SUMMARY xsync=1 checks= xorder_ba= xorder_ab=
gpuwait_ba= gpuwait_ab= host_joins= objects= hv_bda= war_buf=` and fails `xorder` for card-B accesses that did not observe card A's
latest conflicting access to a shared object (tests/pair_icd header).

## Round 9 (REVIEW10B R10B-L1): the driver's switch turns WDB_PAIR_XWAIT on

`PAIR_INIT` gains, after `xwait=`: `xsync=on|off` (the driver's `RADV_PAIR_XSYNC` switch: card B does not implicitly wait for card A),
`xsync_src=driver|env` (driver: `VK_WDB_pair` spec 5's `VkPairDeviceSyncInfoWDB::noImplicitCrossCardWait`, read at `vkCreateDevice`;
env: a spec-4 driver, whose switch is `RADV_PAIR_XSYNC=1|true` in the process environment), `xwait_why=default|knob|forced_xsync|
refused_xsync|knob_off_card_b_idle`. With the switch on and `WDB_PAIR_XWAIT` not set, `xwait=1` and one line
`PAIR_XWAIT_FORCED dev=D<n> the driver's RADV_PAIR_XSYNC switch is on (<src>): ... forced on [(DRY: counted only, ...)]`. With the switch
on, `WDB_PAIR_XWAIT=0` set explicitly and card B able to execute (not DRY): `PAIR_INIT ... state=off reason=xsync_no_xwait ...
xwait_why=refused_xsync` and one `PAIR_XSYNC dev=D<n> REFUSED: ...` line (every submit and present tagged card A). Under DRY the explicit
0 is kept (`xwait_why=knob_off_card_b_idle`). The pair mock reports its `WDBPAIR_XSYNC=1` mode only with `WDBPAIR_SPEC=5`.

## Round 10 (M9-SPLIT.md): sub-list stage 1 (`WDB_PAIR_SPLIT=1`; off by default; a driver with VK_WDB_pair spec 6)

`PAIR_INIT` gains, at the end: `split=off|on|on_dry|old_spec|no_entry|unsupported|not_paired` (the knob's state: `on` / `on_dry` hand
classes to the driver; `on_dry` under `WDB_PAIR_DRY`, which never sends an owner), `split_drv=s<0|1>g<0|1>c<0|1>` (the driver's
`VkPairSplitPropertiesWDB`: split supported, graphics queue, compute queue; `-` when not read: the knob off or a driver below spec 6),
`split_rt=0|1` (`WDB_PAIR_SPLIT_RT`), `split_wrong=0|1` (`WDB_TEST_PAIR_SPLIT_WRONGCLASS`). With the knob on and the state `on` / `on_dry`
one more line `PAIR_INIT dev=D<n> split=<state>: ...`; with the knob on and any other state one `PAIR_KNOB dev=D<n> WDB_PAIR_SPLIT=1 is not
used: <state> ...` line (the game helper's watcher treats PAIR_KNOB as a failure).

With every PAIR_STATS line (knob on): `PAIR_SUBLIST dev= why= split= owner_sent=0|1 frames= both_lists_f= split_f= whole_f= why_unknown=
why_exec_both= why_unanchored= why_event= why_gpuwait= why_accel= why_noinfo= why_driver= owner_batches_f= owner_cbs_f= cbs_f= drv_split_f=
drv_unsplit_f= reasons=<r1>,...,<r9> owner_work_f= both_work_f= owner_writes_f= forced_both_f= pipe_owner= pipe_both= cls_calls_f= rb= rb_fail= gw_whole=`,
per frame over the frames presented (run so far):
- `both_lists_f`: command buffers placed on both cards in frames (Loading apart); `split_f` of them run split, `whole_f` whole, and why
  (totals): `unknown` (no state), `exec_both` (`WDB_AFR_EXEC=both`), `unanchored` (Q4: the frame is a guess), `event`, `gpuwait`
  (vkCmdWaitEvents*, a query-result copy with WAIT), `accel` (structure work or traces without `WDB_PAIR_SPLIT_RT=1`), `noinfo` (the
  driver's answer was not read), `driver` (the driver did not split it).
- `owner_batches_f` / `owner_cbs_f`: driver batches with `VkPairOwnerInfoWDB` and their command buffers, as planned (under DRY counted,
  not sent: `owner_sent=0`).
- The driver's answers (`vkGetCommandBufferPairInfoWDB` after each `vkEndCommandBuffer`, primaries) over every command buffer submitted in
  a frame: `cbs_f`, `drv_split_f`, `drv_unsplit_f`, `reasons` (notSplitReason 1-9 totals: 1 simultaneous use, 2 a query other than
  occlusion, 3 secondary or executes secondaries, 4 not the graphics queue family, 5 not paired, 6 no OWNER-class command, 7 no memory, 8
  gang, 9 the driver's NOPRED test), `owner_work_f` / `both_work_f` (draws + dispatches + traces recorded predicated / not),
  `owner_writes_f` (COND_EXEC blocks), `forced_both_f` (OWNER asked, BOTH recorded: conditional rendering, transform feedback, structures).
- `pipe_owner` / `pipe_both`: pipelines handed OWNER / BOTH at creation; `cls_calls_f`: `vkCmdSetPairClassWDB` calls; `rb` / `rb_fail`:
  answers read / calls that failed; `gw_whole`: lists run whole on both cards in a frame with a GPU-side wait (INTERFACE.md 2.9 rule
  (1): a WAIT query-result copy there would wait on the other card for slots an OWNER-class query wrote on the owner only; counted, not
  prevented: the game showed none, `gw_both_frame=0` in MACHINE-A2).
- C4 (`WDB_PAIR_SPLIT=1` with `WDB_PAIR_IMG_BOTH=all`; both 0 otherwise), at the END of PAIR_SUBLIST: `pipe_imgown` (pipelines carrying the `WDB_PAIR_IMG_OWNER` / `WDB_PAIR_IMG_PROMOTE` mark under the knob: demoted ones are OWNER, promoted ones BOTH; with
  `WDB_PAIR_IMG_PROMOTE` every pipeline that writes no buffer and is not promoted is OWNER, ClearAttachments stays OWNER) and `swap_whole` (lists placed on both cards in frames
  that wrote a swapchain image and so are never split: counted, then `why_unknown`). `vkCmdClearAttachments` is BOTH under the knob.

The pair mock at `WDBPAIR_SPEC=6` prints `WDBPAIR_SPLIT_SUMMARY spec= split= supported= cls_calls= pipe_cls= pipe_owner= cbinfo=
split_batches= split_cbs= split_onecard= split_missed= split_skips= split_owner= split_loading= split_unsplit= split_vouch= split_unsup=
seg_upload_owner=` (tests/pair_icd header).

## Round 11 (M9-SPLIT.md 11, REVIEW11 R11-F1 / F2 / F9, REVIEW10B R10B-L3 / L4)

`PAIR_INIT` is unchanged (no new field). `PAIR_SUBLIST` gains, at the end: `why_qpool= qp_taint_end= qp_taint_sub= qp_split_pools=
qp_split_lists= qp_whole_lists= qp_mix= qp_stop=` (totals):
- `why_qpool`: lists placed on both cards in frames that the driver split but the layer kept WHOLE because one of their query pools is
  marked whole-touched, or was first seen at a `vkEndCommandBuffer` less than two frames ago (INTERFACE.md 2.9 rule (1) enforced per pool:
  `pair_logic.h` "round 11").
- `qp_taint_end` / `qp_taint_sub`: pools marked whole-touched at a `vkEndCommandBuffer` (a recording whose contents keep it whole on both
  cards: events, a GPU-side wait, an unknown secondary, structures / traces, the driver's "not split", a secondary) / at a submit (a list
  run whole on both cards in a frame, for any reason but the age test).
- `qp_split_pools` / `qp_split_lists`: pools first touched by a split list; lists with a query command run split.
- `qp_whole_lists`: lists with a query command run whole on both cards in frames.
- `qp_mix`: lists that would run whole on both cards in a frame and touch a pool a split list used (the one case the marks cannot prevent:
  a whole list that first appears after the split ones); `qp_stop`: of them, stopped (`PAIR_FATAL reason=query_mix`: the list runs on card
  A alone and pair mode stops, fatal while card B may execute). Under DRY `qp_mix` is counted and nothing stops (`qp_stop=0`).

**Kill lines for the game scripts (two-card runs with `WDB_PAIR_SPLIT=1`)**: `qp_stop > 0` (and the `PAIR_FATAL reason=query_mix` line it
comes with), `qp_mix > 0`, and `gw_whole > 0`. In DRY runs `qp_mix > 0` is a FINDING (a two-card run would stop there), not a kill.

`PAIR_XWAIT` (printed with `WDB_PAIR_XWAIT` on) gains, at the end: `l3_hv_img= l3_xfb_hv= l4_gw_a_wb= l4_gw_both_wb= l4_gw_b=` (totals, as
planned, so DRY measures what a two-card run would do; counted only, never marked):
- `l3_hv_img`: lists in frames placed on card A or on both cards that write a host-visible image: a render target or resolve target
  (dynamic rendering, a framebuffer or an imageless framebuffer's attachments) of an image in host-visible memory, or a storage-image
  descriptor of one bound (sets, push descriptors, templates). `l3_xfb_hv`: the same with transform-feedback buffers in host-visible memory
  (`vkCmdBindTransformFeedbackBuffersEXT`). REVIEW10B R10B-L3.
- `l4_gw_a_wb` / `l4_gw_both_wb` / `l4_gw_b`: lists with a GPU-side wait (`vkCmdWaitEvents*`, a WAIT query-result copy) placed on card A
  alone / on both cards / on card B, whose waited event or query pool was set, reset or written by a list placed on card B or on both cards
  in an earlier frame (the writer can be card B). REVIEW10B R10B-L4: a card-B-executing run with the driver's switch needs the first two at 0.

R11-F2: with `WDB_PAIR_SPLIT=1` a transfer, fill, update, image-to-buffer copy or marker into a buffer the layer does not know or sees
unbound (or with its info structure missing) is handed BOTH, never OWNER (no log field).

The pair mock (`WDBPAIR_SPEC=6`) adds to `WDBPAIR_SPLIT_SUMMARY`: `split_qmix= qp_split= qp_whole= refl_list= refl_only= refl_disagree=`
(`split_qmix`: a FAIL, one class per pool across lists; `refl_*`: R11-F9, the scenes' own shaders answered by the mock's write list taken
from their GLSL sources, `refl_disagree` (FAIL `seg_refl_mismatch`) when the shared reflection disagrees with it).

## Round 12 (M11-EXTENSIONS.md): what pair mode shows; descriptor buffers on the safe side

`PAIR_INIT` gains, at the end (after `split_wrong=`): `show=<tokens|-> show_refused=<tokens|-> show_def=<n> show_new=<n>`:
- `show`: the `WDB_PAIR_SHOW` tokens whose extensions pair mode lists (and whose features it leaves); `show_refused`: tokens asked for and
  refused because card B may execute (`WDB_PAIR_DRY` unset; one `PAIR_KNOB WDB_PAIR_SHOW=<tokens> refused` line).
- `show_def`: how many of the default-shown extensions (`pair_logic.h kShowDefault`: shader-only / host-only, shown without a knob) the
  driver offers; `show_new`: how many extensions the application enabled that only round 12 shows (default or knob).
- `hidden=` loses the knob-shown names (`VK_EXT_calibrated_timestamps`, `VK_EXT_shader_module_identifier` ...) when they are shown.

`PAIR_EXT dev= why=init show= show_refused= shown_by_knob=<names> shown_default=<names> enabled_new=<names> db_rule=on|off_test` once at
`vkCreateDevice` when anything of round 12 applies; `PAIR_EXT dev= why=periodic|destroy show= frames= db_binds= db_offsets= db_samplers=
db_lists= db_lists_both= db_lists_one= db_hvstore= db_l3= hv_img_live= er2= asym_strip= pipes_unrefl=` with every `PAIR_STATS` when a knob
extension is shown or anything was counted (totals):
- `db_binds` / `db_offsets` / `db_samplers`: `vkCmdBindDescriptorBuffersEXT` / `vkCmdSetDescriptorBufferOffsets(2)EXT` /
  `vkCmdBindDescriptorBufferEmbeddedSamplers(2)EXT` recorded.
- `db_lists`: lists in frames that bound descriptor buffers (`kPcDescBuf`), by placement (`db_lists_both` / `db_lists_one`); `db_hvstore`:
  of them, the side-effect lists (the rule's `kPcHvSet` with a buffer-writing pipeline: `hv_store`).
- `db_l3` (with `WDB_PAIR_XWAIT`): such lists counted in `PAIR_XWAIT l3_hv_img` because an image in host-visible memory lived (`hv_img_live`).
- `er2`: `vkCmdEndRendering2KHR / EXT` (maintenance10: closes the layer's render scope); `asym_strip`: twin barriers replayed from
  `vkCmdWaitEvents2` with `VK_DEPENDENCY_ASYMMETRIC_EVENT_BIT_KHR` cleared (maintenance9); `pipes_unrefl`: pipelines with a stage without a
  module or SPIR-V (a module identifier: placed as writing, the safe side).

With descriptor buffers shown while card B may execute (only under `WDB_TEST_PAIR_SHOW_TWOCARD=1` in this round), outside solo, the
conflict setting is `all` whatever was asked (one `PAIR_KNOB ... is refused with descriptor buffers` line).

The pair mock prints `WDBPAIR_DB_SUMMARY desc= desc_hv= binds= offsets= hv_cbs=` when it saw descriptor-buffer work.

## Round 12b (REVIEW-L11 L11-1, L11-2, L11-3, L11-5, L11-7, L11-9; M9-SPLIT.md section 12)

`PAIR_INIT` gains `show_defaults=0|1` at the end (after `show_new=`): 1 = the default-shown extensions (`kShowDefault`) listed (the
default); 0 = `WDB_PAIR_SHOW_DEFAULTS=0`: hidden, as before round 12 (`show_def=` then counts 0).

`PAIR_SUBLIST` gains at the end (after `qp_stop=`): `qp_taint_qp= qp_pend= qp_wait= qp_done= qp_nosem= qp_sigs= qp_r11=`:
- `qp_taint_qp`: pools marked whole (kQpWhole) at the submit of a whole both-card list kept whole by the pool rule (L11-1's fix; counted
  also in `qp_taint_sub`).
- `qp_pend`: pending whole touches recorded (a list run on both cards in Loading; the young pools of a list held back solely by the age
  test); `qp_sigs`: calls that ended with the queue's completion signal (an empty merged batch); `qp_wait`: completion values a split call
  waited for in front (DRY: planned only, nothing sent); `qp_done`: pending touches the host saw complete (dropped); `qp_nosem`: splits
  refused because a pending touch has no completion timeline (the application did not enable timeline semaphores).
- `qp_r11`: 1 under the control `WDB_TEST_PAIR_QP_ROUND11=1` (round 11's rule exactly).
The extra batches count in `PAIR_STATS` as `drv_wait` (the leading wait batch) and `drv_sig` (the trailing signal batch), both-card, empty.

The pair mock's `WDBPAIR_SPLIT_SUMMARY` gains `qp_unordered= qp_could=` at the end: `split_qmix` failures by order (a split list's owner
had not observed, by its lane clock or by what the host saw done, a whole touch of the pool on the other card) and pools touched by a
whole list the mock could have split.

## Round 13 (M9-SPLIT.md section 13): the split decision weighted by GPU time; timestamp-only pools; REVIEW-L12 L12-2/3/4/6

`PAIR_INIT` gains at the end (after `show_defaults=`): `qp_ts=0|1 qp_test=-|any|half|occ qp_tl=0|1 qp_noprune=0|1`:
- `qp_ts`: `WDB_PAIR_QP_TS` as used (1 only with `WDB_PAIR_SPLIT` active and the round-12b pool rule; else 0, one `PAIR_KNOB` line when it
  was asked for); `qp_test`: its test knob `WDB_TEST_PAIR_QP_TS` (negative controls; `-` in any real run).
- `qp_tl` (L12-4): the application enabled timeline semaphores. 0 means pools touched whole in Loading or in their first frames never run
  split while card B may execute (the completion order needs the layer's own timeline: `qp_nosem`).
- `qp_noprune` (L12-6): the test knob `WDB_TEST_PAIR_QP_NOPRUNE` (must be 0 in any real run).

`PAIR_SUBLIST` gains at the end (after `qp_r11=`): `qp_ts= qp_ts_split= qp_ts_would= qp_xq= qp_unsent= qp_xcard=`:
- `qp_ts`: as in PAIR_INIT. `qp_ts_split`: lists run split (DRY: planned) whose timestamp-only pools were BOTH-class (the knob on).
  `qp_ts_would` (the knob off): lists the pool rule kept whole ONLY through timestamp-only pools (each would split with the knob).
- `qp_xq` (L12-2): planned waits of a split use on ANOTHER queue's completion timeline (counted in DRY too).
- `qp_unsent` (L12-2): split lists kept whole once because the completion value they would wait on had not yet been sent by its queue's
  call (never in DRY: nothing is reserved there).
- `qp_xcard` (L12-3, counted only): split uses of a pool whose last ONE-card touch (any query command of a list placed on one card) was on
  the other card in an earlier frame (an upper bound: a reset-only touch is not told apart from a write).

`PAIR_SPLITTIME` (new; with `WDB_PAIR_DIAG_GPUTIME=1` and `WDB_PAIR_SPLIT` active; with every PAIR_GPUTIME line, `why=total` at
vkDestroyDevice after every stamp is read). The run so far, per frame over the frames presented. GPUTIME stamps only command buffers of
one-card batches, so the line is complete only under DRY (every batch is card A's there); in a two-card run the both-card lists are
missing. Fields:
`split= qp_ts= frames= lists=` (stamped lists read); `ms_f` (all stamped time); `one_ms_f` (lists placed on one card), `loading_ms_f`,
`none_ms_f` (no decision: 0); `both_ms_f = split_ms_f + whole_ms_f` and the lists a frame `both_n_f split_n_f whole_n_f`;
`split_skip_est_ms_f`, `whole_skip_est_ms_f`: the time times the driver's owner-work share of each list (ownerWork / (ownerWork + bothWork)
of `vkGetCommandBufferPairInfoWDB`: draws, dispatches and traces predicated or not, not time): an ESTIMATE of what the card that is not the
owner would skip; `ts_would_ms_f ts_would_n_f ts_would_skip_est_ms_f` (the `qp_ts_would` lists); `ts_split_ms_f ts_split_n_f` (the
`qp_ts_split` lists); then the whole lists by reason, `<reason>=ms_f/lists_f/skip_est_ms_f` for `unknown exec_both unanchored event
gpuwait accel noinfo driver qpool` (always all nine).

The pair mock's `WDBPAIR_SPLIT_SUMMARY` gains `split_qocc= qp_bc=` at the end: a query of a pool that is not a TIMESTAMP pool begun BOTH-class
around OWNER-class work in a split list (failure), and split lists with BOTH-class query uses (counted). The mock now records each query
command's pool by the driver's class: BOTH-class uses are whole touches (`split_qmix`, its order check), so a pool used OWNER and BOTH
still fails `split_qmix`.

## Knobs

| Knob | Default | Meaning |
|---|---|---|
| `WDB_AFR_BACKEND` | `devices` | `pair` turns pair mode on (design 2.1) |
| `WDB_PAIR_DRY` | `0` | 1 / 2 = DRY mode (above); 3 = ghost mode (P4-DIAG, last section) |
| `WDB_PAIR_CONFLICT` | `all` if the pattern gives frames to both cards, else `both` | `all` (G1) = every conflict on both cards except one with events; `both` (ruling 81c) = only one whose only side effect is a readback; `owner` = every conflict on the owner; `owner_big` (round 3, ruling 89d) = as `all`, but a big conflict on its owner only; `owner_small` = the inverse |
| `WDB_PAIR_BIG_DISPATCHES`, `WDB_PAIR_BIG_DRAWS`, `WDB_PAIR_BIG_TS` | `30`, `0`, `1` | round 3: a conflict is big when it writes timestamps (unless `_TS=0`) and has at least `_DISPATCHES` `vkCmdDispatch*` or `_DRAWS` draws (each 0 = unused; secondaries' counts included). Dispatches are intercepted only under `owner_big` / `owner_small`, draws only with `_DRAWS` > 0 |
| `WDB_PAIR_FORMS` | `auto` | round 3: `auto` = the driver's spec-4 forms (tagged empty batches, per-signal scopes) on the shadow plan when the driver reports VK_WDB_pair spec >= 4; `old` = the spec-3 shapes |
| `WDB_PAIR_SPLIT_WAIT` | `other` | shadow off: a split batch with a binary wait: card A first + `waitOtherCard` on card B (`other`), or a leading empty wait batch (`batch`) |
| `WDB_PAIR_TIMING` | `1` | 0 = no clock reads, every `us_*` 0 |
| `WDB_TEST_PAIR_NO_TWIN` | `0` | test only: twins recorded, never submitted (the twin's negative control) |
| `WDB_TEST_PAIR_NO_OWED` | `0` | test only, shadow off: round 1b's lean plan, nothing carried to a card a batch does not reach (G2's negative control; the pair mock reports `lost_inherited`) |
| `WDB_TEST_PAIR_OFF_AT` | `0` | test only: pair mode stops at the present of this frame (`PAIR_FATAL reason=test`) |
| `WDB_TEST_PAIR_THROW_AT` | `0` | test only: the submit path throws at this submit (`PAIR_FATAL reason=exception`) |
| `WDB_TEST_PAIR_THROW_INSTANCE` | `0` | test only: the pair decision at `vkCreateInstance` throws (M1R-15) |
| `WDB_PAIR_SHADOW` | `0` | ruling 81e: 0 = the lean plan, every wait and signal the application's own, no shadow signal / sink / owed wait; 1 = the shadow timelines (`WDB_PAIR_DRY=2` turns them on) |
| `WDB_TEST_PAIR_NO_RT_RULE`, `WDB_TEST_PAIR_NO_ACCEL_HV_RULE`, `WDB_TEST_PAIR_OFF_TO_A` | `0` | TEST ONLY (round 6): the negative controls of the ray-tracing rule (mock `rt_bufw_single`), the shared-memory structure rule (mock `accel_shared`) and the fallback route (mock `as_stale`) |
| `WDB_PAIR_DIAG_ASCMP` | `0` | round 6: N > 0 = the compacted-size comparison every N frames (`PAIR_ASCMP`, `PAIR_ASDIFF`) |
| `WDB_PAIR_SEGMODEL` | `0` | round 7 (stage 0): 1 = the per-command class model (`PAIR_SEGMODEL`); installs draw / dispatch intercepts; refused with `WDB_PAIR_DIAG_LISTS`; changes no placement |
| `WDB_PAIR_DIAG_SEGTIME` | `0` | round 7 (stage 0): 1 = timestamps at class changes inside the lists, DRY only (`PAIR_SEGTIME`, `PAIR_SEG`); implies `WDB_PAIR_SEGMODEL=1` |
| `WDB_TEST_PAIR_SEG_WRONGCLASS` | `0` | TEST ONLY (round 7): every class inverted (the pair mock with `WDBPAIR_SEG=1` reports `seg_bufw_owner`, `seg_side_both`, `seg_accel_owner`, `seg_trace_unbuilt`) |
| `WDB_PAIR_RT_REFLECT` | `0` | round 7, with `WDB_PAIR_RT=1`: 1 = ray-tracing pipelines PLACED by their reflection (a list whose only buffer-writing candidate is an image-only ray-tracing pipeline may run on its owner); 0 = placed as buffer writers, as before (the class model reflects them either way) |
| `WDB_PAIR_XWAIT` | `0` | round 7 (PM-2 of REVIEW9): 1 = after a card-A batch that writes shared memory or a timestamp, card B's next batch with command buffers on that queue carries `waitOtherCard` (a card-B sink before a both-card batch); round 8: also after card A waited for such a write on another queue, after a query-result copy, after a device-address store while host-visible device-address memory lives, and (shadow plan) card B's rewritten wait on another queue's producer also waits card A's share when it wrote shared memory; only adds waits; not in DRY (`PAIR_XWAIT`); round 9: forced on when the driver reports its `RADV_PAIR_XSYNC` switch (unless set), an explicit 0 with the switch on stops pair mode outside DRY (`xwait_why=`) |
| `WDB_PAIR_SPLIT` | `0` | round 10 (M9-SPLIT.md, sub-list stage 1; a spec-6 driver reporting split support): 1 = classes handed to the driver (pipelines at creation; transfers, clears, queries, timestamps, markers where the class changes), the driver's answer read after `vkEndCommandBuffer`, and each list placed on both cards in a frame that the driver split and the layer vouches for sent with `VkPairOwnerInfoWDB` (the frame's owner): the other card skips the OWNER-class work. DRY: handed and counted, no owner sent (`PAIR_SUBLIST`) |
| `WDB_PAIR_SPLIT_RT` | `0` | round 10, TESTS ONLY: with `WDB_PAIR_SPLIT=1`, lists with structure work or traces may run split too |
| `WDB_TEST_PAIR_SPLIT_WRONGCLASS` | `0` | TEST ONLY (round 10): every class handed to the driver inverted (the pair mock at `WDBPAIR_SPEC=6 WDBPAIR_SPLIT=1` reports `seg_bufw_owner`) |
| `WDB_TEST_PAIR_NO_QPOOL_RULE` | `0` | TEST ONLY (round 11): the one-class-per-query-pool rule off (R11-F1's negative control: the mock's `split_qmix` fails on `afr_split` with `WDB_SMOKE_SPLIT_QMIX=1`) |
| `WDB_TEST_PAIR_QP_ROUND11` | `0` | TEST ONLY (round 12b): round 11's query-pool rule exactly (no L11-1 mark, no completion order, no lock): the mock's `split_qmix` fails on `afr_split` (plain: by order; `WDB_SMOKE_SPLIT_QMIX=taint`: the reviewer's case) |
| `WDB_TEST_PAIR_QP_NOPRUNE` | `0` | TEST ONLY (round 12b): a reached completion value is never dropped, so every split use of a pool waits on the GPU (the wait path) |
| `WDB_PAIR_SHOW_DEFAULTS` | `1` | round 12b (L11-5): 0 = the default-shown extensions hidden too (the extension list of 5e1e100 with `WDB_PAIR_SHOW` unset); `PAIR_INIT show_defaults=` |
| `WDB_PAIR_QP_TS` | `0` | round 13 (M9-SPLIT.md 13), with `WDB_PAIR_SPLIT=1`: 1 = every command on a TIMESTAMP query pool in a split list BOTH-class, such pools out of the pool rule; `PAIR_INIT qp_ts=` |
| `WDB_TEST_PAIR_QP_TS` | (empty) | TEST ONLY (round 13): `any` / `half` / `occ`, the negative controls of `WDB_PAIR_QP_TS` (bench 41.17) |
| `WDB_PAIR_SHOW` | (empty) | round 12 (M11-EXTENSIONS.md): extensions shown beyond the allow-list, tokens `descriptor_buffer present_id present_wait swapchain_maintenance1 present_timing calibrated_timestamps maintenance9 maintenance10 shader_module_identifier device_address_commands` or `all`; in this round only while card B executes nothing (`WDB_PAIR_DRY=1|2`), else refused |
| `WDB_TEST_PAIR_SHOW_TWOCARD` | `0` | TEST ONLY (round 12): `WDB_PAIR_SHOW` also while card B may execute (the mock's two-card checks); never `device_address_commands` |
| `WDB_TEST_PAIR_NO_DB_RULE` | `0` | TEST ONLY (round 12): a descriptor-buffer bind does not mark the list `kPcHvSet` (the mock's `side_both` fails on `afr_descbuf hv` under `WDB_PAIR_CONFLICT=owner`) |
| `WDB_TEST_PAIR_KEEP_WAITS` | `0` | test only: the shadow plan keeps every wait as the application made it (the pair mock reports `cross_wait`) |
| `WDB_TEST_PAIR_DROP_WAITS` | `0` | test only: the rewritten waits are left out (the pair mock reports `lost_wait`) |
| `WDB_AFR_PATTERN`, `WDB_AFR_EXEC` | `ab`, `owner` | as in the two-device mode |
| `WDB_PAIR_DIAG_GPUTIME` | `0` | round 2: GPU time per command buffer of one-card batches (`PAIR_GPUTIME`, `PAIR_GPUQ`, `PAIR_GPUTOP`; `PAIR_GPUTOP pipes=`: P4-DIAG, last section) |
| `WDB_PAIR_DIAG_LISTS` | `0` | round 2: what the conflict lists are (`PAIR_LIST`, `PAIR_LISTS`); intercepts draws, dispatches, push constants, device addresses, debug names |
| `WDB_PAIR_DIAG_WSET` | `0` | SN2-FASTER-AFR.md option C2: bytes of GPU state a frame's buffer-writing lists may write (`PAIR_WSET`, `PAIR_WSET_TOP`; last section W); allowed under `WDB_PAIR_DRY` |
| `WDB_PAIR_DIAG_SUBMIT` | `0` | round 2: driver submit time per thread (`PAIR_DIAG_SUBMIT`) |
| `WDB_PAIR_DIAG_BUFCMP`, `WDB_PAIR_DIAG_BUFCMP_MB` | `0`, `64` | round 2: buffers compared between the cards every N frames (`PAIR_BUFCMP`, `PAIR_BUFDIFF`) |
| `WDB_PAIR_DIAG_PIPE`, `WDB_PAIR_DIAG_APPWAIT` | `0`, `0` | round 4: raw pipeline / application-wait records (`.pipe.txt`, above); `PIPE=2` adds probe batches (one-card stamp batches B, A before and after every both-card batch) |
| `WDB_PAIR_EXP_BOTHWAIT_PERCARD` | `0` | round 4's experiment knob; since round 5 the per-card waits are the shadow plan's default (`WDB_PAIR_BOTHWAIT`): no effect |
| `WDB_PAIR_BOTHWAIT` | `percard` | round 5 (M5.md), the shadow plan (`WDB_PAIR_SHADOW=1`, not DRY): `percard` = no application wait with a known producer goes onto a batch that reaches both cards (a both-card batch that is a card's first of the application batch, or an application batch without command buffers): each card waits for its OWN share of the producer on a tagged empty batch / sink of that card before it; a binary is consumed on card B's. `merged` = round 3's form (the control). `PAIR_INIT ... bothwait=percard\|merged\|-` (`-`: shadow off or DRY); `PAIR_SYNC both_percard=` counts the waits made per card |
| `WDB_PAIR_ONECARD` | `solo` | round 5, a one-card pattern (`b`, `a`): `solo` = after Loading every command buffer runs on its frame's owner alone: no twin recorded or sent, nothing on both cards (the other card executes nothing; it shows no frame); `twins` = rounds 1-4's placement (the control). `PAIR_INIT ... onecard=solo\|twins\|-`; `PAIR_ACCEL cb_solo=` |
| `WDB_PAIR_RT` | `0` | round 5: `1` shows ray tracing (VK_KHR_acceleration_structure, ray_query, ray_tracing_pipeline, ray_tracing_maintenance1, ray_tracing_position_fetch, deferred_host_operations; hidden by default). A command buffer that builds, updates or copies an acceleration structure (`kPcAccel`) runs on BOTH cards in every `WDB_PAIR_CONFLICT` setting (with an event pair mode stops: `accel_event`). `PAIR_INIT ... rt=shown\|hidden`. Round 6 (M5-REVIEW F2): outside solo no buffer-writing command buffer runs on one card (the conflict setting is `all` whatever was asked; a buffer writer with an event stops pair mode: `rt_bufw_event`) |
| `WDB_TEST_PAIR_NO_ACCEL_RULE` | `0` | TEST ONLY: the negative control of the acceleration-structure rule (the mock reports `accel_single`) |

## Round 14 (M14-GPUWAIT.md): the list that waits on the GPU for query results

- `PAIR_INIT ... qp_noprune=<0|1> gw_b=<0|1>`: `WDB_PAIR_GPUWAIT_B` as used (1 only in a pattern that gives frames to both cards with
  `WDB_AFR_EXEC=owner`; otherwise one `PAIR_KNOB ... WDB_PAIR_GPUWAIT_B=1 is not used` line). With it on, one more
  `PAIR_INIT dev=D<n> gw_b=1: ...` line.
- `PAIR_GWB dev= why= gw_b= frames= lists= moved= would= a_side= a_dst= a_other= b_own= both= lists_f= moved_f= would_f=` with every
  PAIR_STATS while the GPU-wait marks are recorded (the knob, or `WDB_PAIR_DIAG_PIPE`): lists in frames with a query-result copy with
  `VK_QUERY_RESULT_WAIT_BIT`; `moved` run on card B by the knob; `would` movable with the knob off; kept on card A in a card-A frame
  because of another host-visible write (`a_side`), a destination that is not a readback buffer (`a_dst`), other one-card work
  (`a_other`); on card B in a card-B frame (`b_own`); on both cards (`both`).
- Pipeline records (`WDB_PAIR_DIAG_PIPE`): the `G` record gains a 16th field, the command buffers' `kPc*` flags ORed (hex); with PIPE on
  query-result copies set `kPcQRead` (bit 17) and WAIT copies / event waits `kPcGpuWait` (bit 16), so the record names the GPU-wait list
  directly (`logs/14/analysis/gw.py`). `PAIR_GPUTOP flags=` shows `gpuwait` and `qread`. Older analysers read fields 1-15 only.
- The pair mock (always): `WDBPAIR_GW_SUMMARY gw_b= gw_waits= gw_block_ab= gw_implicit_ba= gw_moved_ok= stall_us=` at vkDestroyDevice:
  WAIT copies checked; card-A batches that WAIT-copy a pool whose latest card-B write card A had not observed (card A blocks until it
  lands: its lane joins that write's clock; `WDBPAIR_GW_STALL_US=<n>` sleeps n us per block in the submit); card-B ones covered by the
  implicit B-after-A order; batches on card B in card-A frames allowed because every list in them is one the knob may move.

## Round 15 (M15-LOCKS.md): the locks on the per-call paths

`PAIR_STATS` gains 18 fields at its END (older parsers that read by key are unaffected). Every `_f` field is a count per frame over the
interval since the previous line (the `why=destroy` line: over the whole run). Always on; no knob.

| field | what it counts |
|---|---|
| `dsu_f` | descriptor-update calls: `vkUpdateDescriptorSets` + `vkUpdateDescriptorSetWithTemplate(KHR)` |
| `dsu_lock_f` | of them, calls that took a lock (an LfMap writers' lock: a set gaining a bit it did not have) |
| `dsu_cont_f` | of them, calls that found that lock held by another thread (try_lock failed first) |
| `tpl_f` | template reads (update and push-descriptor template hooks; lock-free since round 15) |
| `dsa_f`, `dsa_lock_f`, `dsa_cont_f` | `vkAllocateDescriptorSets` calls, those that took / found contended a lock (a reused set handle whose old entry had more bits) |
| `cbm_f`, `cbm_cont_f` | CbMap lookups that missed the thread-local cache and took a shard lock; of them, those that found it held |
| `tmu_f`, `tmu_cont_f` | the tables mutex (`Tables::mu`: command-buffer allocate / free, command-pool reset / destroy, memory, binds, modules, pipelines, swapchains) taken / found held |
| `amu_f`, `amu_cont_f` | the address mutex (`Tables::amu`: buffer device addresses, acceleration-structure commands, only while ray tracing is shown) |
| `lfw_f`, `lfw_cont_f` | every LfMap writers' lock (buffers, images, pipelines, query pools, descriptor sets, views, events, framebuffers, structures, the template index) |
| `syn_f`, `syn_cont_f` | `SyncState::mu` from the submit path (two per submit) and the semaphore hooks (counter reads, host waits / signals, present) |
| `tpl_full` | template creates refused because the snapshot store was full (1M creates; the template then reads as unknown: the safe side) |

## Round 16, lane pic (M16-PICTURE.md): WDB_PAIR_CF_OTHER

Off by default (`full`): no line below is written and nothing is placed or classed differently. Logic: `pair_cfother.h`.

- `PAIR_CFOTHER dev=D<n> why=init mode=<twin|twinhv|nohv> max=<n> min=<n> ts=<any|ts|nots> count=<0|1> (...)`: once at vkCreateDevice when
  the knob is used (`count=1`: dispatches are counted while recording, for `max` / `min`).
- `PAIR_KNOB dev=D<n> WDB_PAIR_CF_OTHER=<m> is not used: <why>; using full (round 16)` (pair mode off, a one-card pattern, exec=both, ray
  tracing or descriptor buffers shown while card B may execute, twin / twinhv without `WDB_PAIR_CONFLICT=all`, nohv without the split
  active), and `PAIR_KNOB dev=D<n> WDB_PAIR_CF_OTHER='<v>' is not full|twin|twinhv|nohv; ... using full` for a bad value.
- With every PAIR_STATS line (periodic and `why=destroy`), per frame over the frames presented (run so far):
  `PAIR_CFOTHER dev=D<n> why=<w> mode=<m> frames=<n> cand_f treated_f left_size_f left_ts_f left_block_f left_twinbad_f unanch_f owner_a_f
  owner_b_f twin_sent_f ts_f hv_in_f hv_lists_f hv_out_treated_f nohv_pipes mz_hv_other mz_block mz_both mz_split mz_off (...)`

| field | meaning |
|---|---|
| `cand_f` | event-free conflict lists `WDB_PAIR_CONFLICT=all` placed on both cards in frames (twin / twinhv) |
| `treated_f` | of them, placed on their frame's owner by the knob (the other card runs the twin) |
| `left_size_f`, `left_ts_f` | left as they were by `WDB_PAIR_CF_OTHER_MAX` / `_MIN` (dispatches) and by `WDB_PAIR_CF_OTHER_TS` |
| `left_block_f` | left because they hold an event, a GPU-side wait, a non-timestamp query, a query-result read, a marker, structure work, transform feedback, descriptor buffers or an unknown secondary (`kCfBlock`) |
| `left_twinbad_f` | left because their twin could not be made while they hold twin-class work |
| `unanch_f` | treated lists of submits without a producer edge (owner: the frame counter's, as for their placement) |
| `owner_a_f`, `owner_b_f`, `twin_sent_f`, `ts_f` | treated lists by owner card, with a twin sent, with timestamps (written by the owner only) |
| `hv_in_f` | twinhv: copies into host-visible buffers recorded into twins (every recording) |
| `hv_lists_f`, `hv_out_treated_f` | twinhv: treated lists whose twin carries such copies; their copies left out (render scope, image or unknown destination, before a buffer-writing pipeline was bound: those stay one-writer) |
| `nohv_pipes` | nohv: pipelines handed BOTH that round 15 hands OWNER (total) |
| `mz_hv_other` | MUST BE 0: a twin with host-visible copies sent for a list the knob did not treat |
| `mz_block`, `mz_both`, `mz_split`, `mz_off` | MUST BE 0: a treated list holding a `kCfBlock` flag, still on both cards, split, or one at which pair mode stops |

nohv's lists are PAIR_SUBLIST's split lists (the knob changes only the classes); the lists the driver does not split stay whole there
(`why_driver`, reason slot 4 for the compute queue).

## Round 16, lane pace (M16-PACE.md): pacing and the per-card intervals

`PAIR_PACE` is written with every `PAIR_STATS` line (and at `vkDestroyDevice`, `why=destroy`) on a device where pair mode alternates the
cards (paired, a pattern that gives frames to both cards), **with the knob on or off**. One `PAIR_PACE dev= why=init pct= at= max_us= gov= dry=`
line at device creation says what the knobs do; `WDB_PAIR_PACE_GOV=0` adds a WARN. Code: `src/layer/pair/pair_pace.h` (pure, unit test
`tests/unit/test_pair_pace.cpp`), `pair_pace.cpp` (the hooks and the line).

Two hook points, one set of fields each (the second set prefixed `r_`):
- **present**: `vkQueuePresentKHR`, before the driver's call. The event's card is the frame's owner (under DRY too; the present is then
  tagged A).
- **release** (`r_`): the return of a one-semaphore `vkWaitSemaphores(KHR)` on the semaphore the presenting queue signals right after
  each present, learned at run time (`rel=learning|locked`, `rel_thread=` the waiting thread's name once locked; `rel_locks`,
  `rel_unlocks`, `learn_calls`). Under vkd3d-proton it is the swapchain's wait thread (`vkd3d-swapchain`), and its wait for value v ends
  when both cards finished frame v-1 (merged scope). The event's card is the owner of frame v-1. Lock rule: the recorded signal was
  submitted on the presenting queue at most 4 presents back, the value rises by exactly 1 per wait, (signal frame - value) is constant,
  for 16 waits in a row, by a thread that is not the presenting thread and waits on no other semaphore; unlocked when that thread waits on
  anything else or after 64 presents without the release.

| field | meaning |
|---|---|
| `pct`, `at`, `max_us`, `gov`, `dry` | the knobs as used (`pct=0`: statistics only) |
| `p_us` | the smoothed two-frame period P (forwarded events two apart, 1/8 exponential) |
| `pct_now` | the percentage in force now (the governor may have lowered it) |
| `n_a`, `n_b` | events over this line's interval whose interval ENDS at a card-A / card-B event |
| `arr_a_mean_us`, `arr_a_p95_us`, `arr_b_*` | mean and 95th percentile (100 us buckets: the bucket's upper edge) of the arrival-to-arrival interval ending at card A's / card B's event, this interval |
| `fwd_a_*`, `fwd_b_*` | the same for the forwarded-to-forwarded interval (after any hold; equal to `arr_*` when nothing was held) |
| `events` | events seen while the statistics were kept (total) |
| `sleeps`, `sleep_us`, `capped` | holds made, their total time, holds cut to min(P/2, max_us) (totals) |
| `late`, `small` | judged and not held: at or past the target / within the dead band P/32 (totals) |
| `warm`, `unstable`, `slow`, `probe`, `noalt`, `resets` | not judged: fewer than 16 events since a discontinuity or P not known; the last 8 two-frame periods spread over 1.5x; P over 50 ms; the governor's unpaced probe; the cards did not alternate (state reset); an interval over 100 ms (state reset) (totals) |
| `gov_checks`, `gov_down`, `gov_up`, `gov_thin` | governor verdicts made, steps down (-50 points), steps up (+10, at most to `pct`), cycles without enough samples (totals) |
| `gov_probe_us`, `gov_paced_us` | the last verdict's mean two-frame ARRIVAL period in the probe window and in the paced windows around it |
| `busy_pres`, `busy_rel`, `busy_print` | events / printer passes that found the pacer's flag taken by another thread (never waited for: counted and skipped) |
| `<prefix>busy=1` | the printer could not take that pacer's flag: this block was not printed |

The governor: a cycle of 1024 paced events, then 4 + 16 unpaced (the probe), then 4 + 16 paced; the mean two-frame arrival period of the
16 + 16 measured paced events against the 16 measured probe events; paced more than 2 % longer -> `pct_now` - 50; 3 good verdicts in a row
-> + 10. The first cycle after a reset is 240 events. It sees a frame-rate cost of holding only as a longer arrival period at the same hook
point within about 50 events; it cannot see a cost that builds up more slowly, one hidden by a scene change between the windows, or a
change in what the screen shows. Its probes leave about 1 % of intervals unpaced.

Timing changes: `PAIR_STATS us_present` no longer includes the hold (the present's clock starts after it); the `P` record's t0 (PIPE /
APPWAIT) is after the hold.

Knobs: `WDB_PAIR_PACE` (0 = off; 1..100), `WDB_PAIR_PACE_AT` (`present` default, `release`), `WDB_PAIR_PACE_MAX_US` (6000; 1..50000),
`WDB_PAIR_PACE_GOV` (1; 0 = governor off, measurement only). Never a hold while pair mode is off or fatal, under DRY, when the cards do not
alternate, while P is over 50 ms or unstable, or within 16 events of a discontinuity.

## Round 17 (ruling 131d, FIX12 C): a card-A-only object under DRY

`PAIR_INIT` gains at the end (after `gw_b=`): `a_only_dry_ok=0|1`. 1 = card B is idle by plan on this device (`WDB_PAIR_DRY=1` or `2`):
a non-zero card-A-only count (`a_only=`, the driver's `aOnlyObjects`; `RADV_PAIR_STOCK=desc|cs|upload|shader` creates such objects)
then neither refuses entry (`PAIR_INIT state=off reason=a_only`) nor stops pair mode at a poll (`PAIR_FATAL reason=a_only`): nothing is
sent to card B in DRY, so the object can do no harm. 0 = not DRY: the stop is exactly as before (`state=off reason=a_only` at entry,
`PAIR_FATAL reason=a_only` at the present / submit-error / destroy poll, fatal with `dry=0`).

- `a_only=` itself is unchanged: the count at vkCreateDevice (`unreported` below spec 3). The count at a poll is not printed unless the
  poll stops pair mode for another reason (`PAIR_FATAL ... a_only=`).
- Only the card-A-only count is relaxed. Every other reason (`fallback`, `refused`, `device_lost`, `card_lost`, `one_card`, `diverged`,
  `untagged_a`, `info_failed`) still refuses entry and still stops at a poll under DRY, as before.
- DRY cannot become not-DRY at run time: `WDB_PAIR_DRY` is read once at vkCreateInstance (`PInst::dry`) and copied once at vkCreateDevice
  (`PDev::dry`, `dry_level`); nothing writes either field afterwards. The same `PDev::dry` that relaxes the count is the one that tags
  every batch and present card A.
- Scripts: a launch with a `RADV_PAIR_STOCK` word that creates card-A-only objects expects `state=on`, `a_only=` any value and
  `a_only_dry_ok=1`; `a_only` above 0 without such a word, `b_submits` above 0 or any `PAIR_FATAL` is still a failure.

## Round 18 (M18-PRESENT-SCOPE.md): the present semaphore's signal scope (`WDB_PAIR_PRESENT_SCOPE`)

Knob `WDB_PAIR_PRESENT_SCOPE=merged|owner` (default `merged`: every line and every batch exactly as before round 18, apart from the two
PAIR_INIT fields below). `owner`: the binary semaphore a present waits on is signalled with the scope of the card that drew the frame alone
(`VK_PAIR_SIGNAL_SCOPE_CARD_A_WDB` / `_CARD_B_WDB` in `VkPairBatchInfoWDB::pSignalScopes`), so the present's copy no longer waits for the
other card's share of the frame. Code: `src/layer/pair/pair_pscope.h` (pure, unit test `tests/unit/test_pair_pscope.cpp`), `pair_submit.cpp`
(plan_call), `pair_sync.cpp` (present, PAIR_PSCOPE), `pair_sync.h` (plan_sync's compensating lane waits).

- **PAIR_INIT** gains at the end (after `a_only_dry_ok=`): `present_scope=merged|owner present_scope_active=0|1`. Active only with pair mode
  on, not DRY (card B idle: a no-op by rule), the shadow plan (`shadow=on`) and the spec-4 forms (`forms=new`). Owner but not active: one
  `PAIR_KNOB dev= WDB_PAIR_PRESENT_SCOPE=owner is not used: <why>` WARN line. Owner and active: one `PAIR_INIT dev= present_scope=owner: ...`
  INFO line. An unknown value: `PAIR_KNOB ... WDB_PAIR_PRESENT_SCOPE='<v>' is not merged|owner; using merged`.
- **PAIR_PSCOPE** (only with the knob `owner`, active or not): with every PAIR_STATS line (`why=periodic|destroy`).

| field | meaning |
|---|---|
| `knob`, `active`, `off` | owner; 1 when it acts on this device; why not (`dry`, `lean`, `forms`, `pair_off`; `-` when active) |
| `presents`, `owner`, `merged` | presents this interval; of them, those whose every wait semaphore's last signal had one card's scope; the others |
| `m_<why>` | the merged presents of this interval by the FIRST reason found among their wait semaphores (below) |
| `retag` | presents this interval sent with another tag than the frame's owner (no record covered the planned card; MUST stay 0 in practice) |
| `t_presents`, `t_owner`, `t_merged`, `t_retag` | the same, totals |
| `t_why` | totals of the merged reasons, non-zero only, `reason:count,...` (`-`: none), e.g. `t_why=unlearned:4` |
| `uncovered` | presents whose tag no wait record covers and that could not be retagged (MUST BE 0 while pair mode is on) |
| `own_off` | presents after pair mode stopped whose owner-scoped record did not cover the tag (the fatal path; counted) |
| `sig_owner`, `sig_merged` | present-semaphore signals sent owner-scoped / kept merged (decided at the submit; totals) |
| `gpu_waits`, `demoted` | GPU submit waits on a (learned or demoted) present semaphore; semaphores demoted for good by one (totals) |
| `comp` | compensating lane waits added for a GPU consumer of an owner-scoped binary (`L[q][c] >= n_c` for the card the signal did not cover) |
| `nocarrier` | owner-scoped signals that found no batch carrying their application batch's signals (MUST BE 0; the signal then stayed merged) |
| `learned`, `demoted_sems`, `learn_full` | present semaphores known now; demoted ones known now; learns refused at the cap (256) |
| `pending_a`, `pending_b` | owner-scoped binary signals for card A / B not consumed yet |
| `test_wrong`, `test_nocomp` | the negative controls `WDB_TEST_PAIR_PS_WRONG=1` (the other card's scope is sent) / `WDB_TEST_PAIR_PS_NOCOMP=1` (no lane wait) |

Reasons (`m_<why>` / `t_why`), in the order they are tried at the submit: `inactive` (the knob does not act here), `demoted` (a GPU submit
waited on the semaphore before), `unlearned` (no present has waited on it yet: the first frame of each swapchain image), `loading` (frame
0), `thread` (the signalling submit was not the presenting thread's), `limit` (an application batch with more than 62 signals in the
call), `shape` (the signalling application batch has no command buffer of its own on the frame's card), `kept` (an unrecorded binary wait
of that batch, the acquire, sits on a batch that does not run on the frame's card), `pending` (an owner-scoped present signal for the
other card of the last 8 frames is not consumed yet); at the present: `norec` (a wait semaphore the layer has no decided record of), `off`
(pair mode is off).

- **Raw record `O`** (PIPE, only with the knob `owner`): `O <call> <batch> <scope,scope,...>`: after the `D` record of a batch that carries
  `VkPairBatchInfoWDB::pSignalScopes`, the scopes of its first 8 signals in the order of the `D` record's signal list (0 merged, 1 this
  card, 2 card A, 3 card B). The present semaphore's signal is the application signal with scope 2 (a card-A frame) or 3 (a card-B frame);
  the layer's shadow lane signals have 2 / 3 too (their handles are the `Q` record's lanes). Parsers that skip unknown records are
  unaffected.
- **Scripts:** with the knob, expect `present_scope=owner present_scope_active=1`, PAIR_PSCOPE `t_owner` close to `t_presents`, and
  `uncovered=0 nocarrier=0 t_retag=0`; `uncovered`/`nocarrier` above 0, a PAIR_PSCOPE_RETAG WARN line, any PAIR_FATAL or PAIR_ASSERT is a
  failure. `PAIR_PSCOPE_RETAG dev= frame= planned= sent= uncovered=` (WARN, at most 4): a present retagged (or left uncovered).
- **The pair mock** (`tests/pair_icd`): `WDBPAIR_PSCOPE_SUMMARY ps_sigs= ps_consumed= present_owner= present_merged= present_released=
  present_early= ps_consumer=` at vkDestroyDevice; checks `present_early` (a present waiting on an owner-scoped signal that does not cover
  its tag card's share of what the merged signal covered) and `ps_consumer` (a GPU wait on an owner-scoped binary whose batch misses a card's
  share); `signal_place` accepts the frame owner's card scope on a program BINARY signal.

## Round 19 (M19-PIPE-OWNER.md): the per-shader class (`WDB_PAIR_PIPE_OWNER` / `_KEEP`) and the naming diagnostics

Knobs, all off by default (with none of them set no line below appears and every existing line is unchanged): `WDB_PAIR_PIPE_OWNER=<hash>[+<hash>...]`,
`WDB_PAIR_PIPE_KEEP=<hash>[+...]`, `WDB_PAIR_DIAG_PIPES=1`, `WDB_PAIR_DIAG_SPV=1`, and the counters' selection `WDB_PAIR_PIPE_BIG_MIN` (default
30) / `WDB_PAIR_PIPE_BIG_TS=any|ts|nots` (default ts). A hash is 16 lowercase or uppercase hex digits; separators `+` (use this one inside
`CP77L_LAYER_EXTRA`, whose own separator is `,`), `:`, `,`, `;`, blanks. Code: `src/layer/pair/pair_pipeown.h` (pure: the hash, the parser,
the class, the SPIR-V naming; unit test `tests/unit/test_pair_pipeown.cpp`), `pair_pipeown.cpp`.

**The hash** (`hash=`, `big=` ...): FNV-1a 64 (basis cbf29ce484222325, prime 100000001b3) over the byte stream `"wdbpipe1"`, u32 kind (1
graphics, 2 compute), u32 stage count, then per stage sorted by stage bit: u32 stage bit, u32 entry-name length + bytes, u64 module hash, u32
specialization entries + per entry sorted by constantID (u32 id, u32 size, the bytes); then u32 library count + each library's pipeline hash.
Integers little-endian. Module hash (`mod=`) = FNV-1a 64 of the SPIR-V bytes as passed (= of the dumped `.spv` file). 0 = not hashable.

- **PAIR_INIT** (a line of its own, only when a round-19 knob is set): `PAIR_INIT dev= pipe_owner=<named> pipe_keep=<n> pipe_owner_active=0|1
  diag_pipes=0|1 diag_spv=0|1 pipe_big_min= pipe_big_ts= split= dry= (...)`. The main PAIR_INIT line is unchanged.
- **PAIR_KNOB** (WARN, one line, the knob then OFF for the run): `PAIR_KNOB dev= WDB_PAIR_PIPE_OWNER='<v>' WDB_PAIR_PIPE_KEEP='<v>' is not used:
  <why>; every pipeline keeps its class (round 19)`. Reasons: `malformed: WDB_PAIR_PIPE_OWNER|KEEP '<tok>' is not a hash (16 hex digits)` /
  `... more than 64 hashes` / `0000000000000000 is not a hash`; `WDB_PAIR_PIPE_KEEP without WDB_PAIR_PIPE_OWNER`; `pair mode is off`; `it
  needs WDB_PAIR_SPLIT=1 active ...`; `a one-card pattern ...`; `ray tracing is shown ...`; `descriptor buffers are shown while card B may
  execute ...`; `WDB_PAIR_CF_OTHER is set too ...`. Also `PAIR_KNOB dev= WDB_PAIR_PIPE_BIG_TS='<v>' is not any|ts|nots; using ts`.
- **PAIR_PIPEOWN** (knob used; with every PAIR_STATS line, `why=periodic|destroy`; per frame = over the frames presented, run so far):

| field | meaning |
|---|---|
| `named`, `keep`, `keep_unnamed` | hashes in OWNER, in KEEP, KEEP hashes not in OWNER (they do nothing) |
| `matched`, `matched_hashes` | pipelines created whose hash is named (any pipeline); distinct named hashes seen |
| `forced` | of them, pipelines handed OWNER because of the knob (buffer writers that would have been BOTH) |
| `kept`, `already_owner`, `rt` | named pipelines left BOTH by KEEP; named pipelines already OWNER (no buffer write); ray-tracing pipelines (never touched) |
| `unused=<n>:<h+h...>` | named hashes no pipeline had so far (`0:-`: none). A name that stays unused at destroy did not match this run |
| `writers`, `unhashed_writers` | buffer-writing graphics / compute pipelines created; of them not hashable (no SPIR-V: a module identifier, an unknown module or library) |
| `move_disp_f`, `move_draw_f` | (19b, L19-5: with the knob alone, i.e. without `WDB_PAIR_DIAG_PIPES` / `_SPV`, no draw intercept is installed and `move_draw_f` / `skip_draw_f` read 0; `cross_*` and `*_lists_f` still count every list that bound a forced pipeline) dispatches / draws of forced pipelines in frame command buffers the driver reported on: **PAIR_SUBLIST `owner_work_f` is higher and `both_work_f` lower by exactly `move_disp_f + move_draw_f`** than in the same run without the knob (draws under the application's conditional rendering or transform feedback excepted: the driver counts those in `forced_both`) |
| `skip_disp_f`, `skip_draw_f` | of them, in lists placed on both cards and SPLIT: what the other card skips because of the knob (in DRY: would skip) |
| `big_lists_f`, `big_work_f` | split lists of the big list's shape (`pipe_big_min`, `pipe_big_ts`) with a forced pipeline; its work there |
| `cross_pipes=<n>:<h+...>`, `cross_lists_f`, `cross_work_f` | forced hashes bound in a split both-card list that is NOT of the big list's shape (the small lists); such lists a frame; their skipped work. **0 expected** when OWNER is a PAIR_PIPESET `big=` set |
| `whole_work_f`, `one_work_f` | forced work in both-card lists run whole (the class does nothing there) and in one-card lists / Loading |
| `lists`, `over` | command buffers counted; buffer-writing pipelines past the 64 tracked per recording (a forced one past 64 escapes `cross_*`: `over` must read 0, REVIEW-L19 L19-8) |

- **PAIR_PIPEHASH** (`WDB_PAIR_DIAG_PIPES=1`; INFO, once per hash, written with the next PAIR_STATS after its first use in a list placed on
  both cards in a frame): `hash= kind=compute|graphics pipes=<created> class=owner|both why=<the class decision: off, not_named, kept,
  already_owner, forced, unhashed, rt> first_frame= first_list=q<family>.<index>#<position> (19b, L19-7: the position counts, from 0, only the both-card frame lists on that queue
  that bound a buffer-writing pipeline, since the present counter last changed; it is NOT the position among all of the frame's lists, and it
  follows the present counter, not the layer's frame attribution)
  list_dispatches=<that list's dispatches> stages=<n>` then per stage ` st=<stage>:<entry>:mod=<module hash>:words=<n>:entries=<model:name,...>
  :local=<x>x<y>x<z>[id]:src=<language>/<version>:names=<OpName+OpMemberName count>[first 6 OpNames]:strings=<OpString / OpSourceExtension /
  OpModuleProcessed / OpSource text, first 4; - none>:push=<push-constant blocks>:bind=<s<set>.b<binding>:<kind>[:rt|:arr]:<w|r>+...>`.
  Kinds: ubo, ssbo, sampled, storage_image, uniform_texel, storage_texel, sampler, combined, accel, other; `rt` = a runtime descriptor array
  (bindless), `arr` = sized; `w` = the layer's writer rule says it may be written (no NonWritable), `r` = read only. `nodesc`: no SPIR-V seen.
- **PAIR_PIPESET** (`WDB_PAIR_DIAG_PIPES=1`; with every PAIR_STATS line): `big_min= big_ts= big=<n>:<h+h...> cross=<n>:<h+...>
  other_split=<n>:<h+...> flip=<n>:<h+...>`: buffer-writing pipelines bound in split both-card lists of the big list's shape and in no other split list (the
  value for `WDB_PAIR_PIPE_OWNER`; at most 64 printed, then `+...`), in both kinds, only in other split lists (first 16). Sorted by work.
  Round 19b (REVIEW-L19 L19-1): `flip=` (first 16, sorted by hash) = hashes also bound in a both-card frame list the driver left WHOLE for want
  of OWNER work (notSplitReason 6). Naming such a hash would make it that list's only OWNER work, so the driver would split the list and the
  layer place it split: a flip counts as "another split list", so a flip hash is in `cross=` (or `other_split=`), never in `big=`.
- **PAIR_PIPEUSE** (`WDB_PAIR_DIAG_PIPES=1`; every 10th PAIR_STATS and at destroy; one line per hash used in a both-card frame list, at most
  64, by work): `hash= class= big_lists_f= big_disp_f= big_draws_f= other_lists_f= other_disp_f= other_draws_f= whole_lists_f= whole_disp_f=
  whole_draws_f= one_lists_f= one_disp_f= one_draws_f= indirect_f=<big>/<other>/<whole>/<one> where=q<f>.<i>#<pos>:<lists a frame>,...[,elsewhere:<f>]`
  (`#<pos>` as in PAIR_PIPEHASH: among the lists that bound a buffer writer only; indirect_f: of the draws + dispatches a frame, those whose arguments come from a buffer: DispatchIndirect, Draw*Indirect*; big / other: split
  both-card lists of / not of the big list's shape; whole: both-card lists run whole; one: one-card lists and Loading).
- **PAIR_SPV** (`WDB_PAIR_DIAG_SPV=1`; with every PAIR_STATS line): `dir=<log directory>/spv|NONE(no log directory) files= bytes= cap_files=2048 cap_bytes=268435456
  skipped_cap= lost=<no SPIR-V kept for a stage> exist=<already written by another process> fail= retained_MiB=<SPIR-V of writing modules
  kept for the dump> unretained=<modules over the 128 MiB keep cap>`. Files: `<dir>/<pipeline hash>.<stage>.spv`, the module's bytes as
  passed, one per stage of each buffer-writing pipeline at its first use in a both-card frame list; written with the periodic line.
  Round 19b: no log file, or a log path without a directory (`WDB_LOG=x.log`, `/x.log`): no dump at all (never `./spv`, L19-9), a
  `PAIR_SPV dev= no dump: the layer's log path ... has no directory` WARN at device creation, `dir=NONE(no log directory)`, every queued stage
  counted in `lost`. Only buffer-writing pipelines' inline SPIR-V (VkShaderModuleCreateInfo in a stage's pNext) is described or retained (L19-4;
  round 19 retained every pipeline's, using up the 128 MiB cap with non-writers).
- **The pair mock** (`tests/pair_icd`): reads `WDB_PAIR_PIPE_OWNER` / `_KEEP` (`WDBPAIR_PIPE_OWNER` replaces the first: the negative control),
  hashes each pipeline itself by the definition above, and lets a named, not kept buffer writer be OWNER (any other OWNER buffer writer is
  still `seg_bufw_owner`). `WDBPAIR_PIPEOWN_SUMMARY po= named= keep= skip_work=<OWNER-class work commands of split lists in owner batches>
  po_skips=<of them, the named pipelines'> po_owner_cmds= po_both_cmds= pipes_hashed=` at vkDestroyDevice (spec 6, split mode).
- **Scripts:** with the knob in a game: the round-19 PAIR_INIT line with `pipe_owner_active=1`; no PAIR_KNOB line for it; PAIR_PIPEOWN at
  destroy `unused=0:-` (or the names the lead expects to be absent), `forced` >= the named hashes, `cross_pipes=0:-`, and PAIR_SUBLIST
  `owner_work_f - both_work_f` moved by `2 x (move_disp_f + move_draw_f)` against a control; `qp_mix=qp_stop=qp_xq=0` as always.

## Round 22 (M22-CHAIN-SCOPE.md): a queue's chaining semaphore signalled with card B's scope (`WDB_PAIR_CHAIN_SCOPE`)

Knob `WDB_PAIR_CHAIN_SCOPE=merged|card` (default `merged`: every batch exactly as before round 22; only PAIR_INIT gains two fields). `card`:
a binary semaphore LEARNED as a queue's chain (consumed by GPU waits of the queue that signalled it, at least twice, and by nothing else:
vkd3d-proton's per-queue serialising binary) is signalled with card B's scope alone (`VK_PAIR_SIGNAL_SCOPE_CARD_B_WDB` in
`VkPairBatchInfoWDB::pSignalScopes`). Card B consumes it (W2) and its kernel job no longer depends on a two-card sync file; card A keeps its
own lane wait (W1). Code: `src/layer/pair/pair_cscope.h` (pure, unit test `tests/unit/test_pair_cscope.cpp`), `pair_submit.cpp` (plan_call:
learning at the waits, the decision at the signals, the bits after forms4; `sig_scopes`), `pair_sync.cpp` (`cscope_present`, PAIR_CSCOPE),
`pair_present.cpp`.

- **PAIR_INIT** gains at the end (after `present_scope_active=`): `chain_scope=merged|card chain_scope_active=0|1`. Active only with pair mode
  on, not DRY (a no-op by rule), the shadow plan, the spec-4 forms, and neither `WDB_PAIR_PRESENT_SCOPE=owner` nor `WDB_PAIR_PIPE_OWNER` acting
  on the device (one new behaviour per launch: refused together). Card but not active: one `PAIR_KNOB dev= WDB_PAIR_CHAIN_SCOPE=card is not
  used: <why>` WARN line. Card and active: one `PAIR_INIT dev= chain_scope=card: ...` INFO line. An unknown value: `PAIR_KNOB ...
  WDB_PAIR_CHAIN_SCOPE='<v>' is not merged|card; using merged`.
- **PAIR_CSCOPE** (only with the knob `card`, active or not): with every PAIR_STATS line (`why=periodic|destroy`).

| field | meaning |
|---|---|
| `knob`, `active`, `off` | card; 1 when it acts on this device; why not (`dry`, `lean`, `forms`, `pscope`, `pipe_owner`, `pair_off`; `-` when active) |
| `sigs`, `card`, `merged`, `consumed` | this interval: signals of chain semaphores (candidates, learned or demoted); of them card-scoped / merged; GPU waits that consumed a card-scoped record |
| `t_sigs`, `t_card`, `t_merged`, `t_consumed` | the same, totals |
| `t_why` | totals of the merged reasons, non-zero only (`-`: none): `inactive`, `demoted`, `unlearned` (first waits of each chain), `loading` (frame 0), `limit` (forms4 skipped), `kept` (an unrecorded binary wait of the signalling batch not on a card-B batch) |
| `consumed_other` | card-scoped records consumed by ANOTHER queue (the semaphore is demoted then; the consumer gets lane waits) |
| `learned`, `demoted` | semaphores learned as chains / learned ones demoted (a GPU wait of another queue, a wait without a record, a present) |
| `comp` | compensating lane waits added for consumers of card-scoped records (round 18's `comp`, `L[q][A] >= n_A` where card A consumes) |
| `nocarrier` | card-scoped signals that found no batch carrying their application batch's signals (MUST BE 0; the signal then stayed merged) |
| `present_hit`, `present_bad` | presents that waited on a card-scoped chain signal; of them tagged another card than B (MUST BE 0: the image's card not covered) |
| `chain_sems`, `cand_sems`, `demoted_sems`, `learn_full` | semaphores learned now; candidates now; demoted ones; candidates refused at the cap (256) |
| `test_wrong`, `test_nolearn` | the negative controls `WDB_TEST_PAIR_CS_WRONG=1` (card A's scope is sent) / `WDB_TEST_PAIR_CS_NOLEARN=1` (every recorded binary card-scoped, no shape test) |

- **PAIR_CSCOPE_PRESENT** `dev= frame= card= bad=` (WARN, at most 4): a present waited on a card-B-scoped chain signal while tagged card A.
- **Raw record `O`** (PIPE): written with this knob too (round 18's form): the chain semaphore's entry is `3` (card B) on its carrier.
- **Scripts:** with the knob, expect `chain_scope=card chain_scope_active=1`, PAIR_CSCOPE `t_card` close to `t_sigs` (`t_why=unlearned:<chains>`
  plus Loading), `learned` = the number of the game's chained queues (3 in Cyberpunk's dumps), `nocarrier=0 present_bad=0 consumed_other=0
  demoted=0`; any of those above 0, a PAIR_CSCOPE_PRESENT line, PAIR_FATAL or PAIR_ASSERT is a failure.
- **The pair mock** (`tests/pair_icd`): reads `WDB_PAIR_CHAIN_SCOPE` (ignored with `WDB_PAIR_PRESENT_SCOPE=owner`, as the layer); then a binary
  program signal may carry card B's scope (any other narrowed scope fails `signal_place`). `WDBPAIR_CSCOPE_SUMMARY chain= cs_sigs= consumed=
  bin_b= bin_cross_b= present_early= consumer=` at vkDestroyDevice: `bin_b` binaries consumed by card-B one-card batches, `bin_cross_b` those
  whose signal covered card A's work beyond what card B had observed (the dependency the knob removes).

## SN2-IMAGE-STATE-PLAN.md P2: WDB_PAIR_IMG_BOTH=off|all

Off by default: nothing below is recorded, placed or counted differently, and the new fields read 0. `all` makes every list that writes an image
(a graphics or compute pipeline bound, a render scope, `vkCmdClearAttachments`: `kPcImgW`) run on both cards as a buffer writer does
(placement: `pair_logic.h` `place_cb_base`, `PlaceIn::img_both`). A recording that wrote a swapchain image (a render scope with a swapchain view,
legacy or imageless; a transfer into one; a secondary's) gives up `kPcImgW` at `vkEndCommandBuffer` (`img_flag`) and keeps today's placement.

- **PAIR_INIT** gains `img_both=off|all|promote` (`promote`: `WDB_PAIR_IMG_PROMOTE` is in use; `img_owner=` then counts its hashes) after `chain_scope_active=` (before the trailing `(every submit and present tagged card A ...)` text).
- **PAIR_KNOB** (WARN, once at device creation): `WDB_PAIR_IMG_BOTH='<v>' is not off|all; using off`, and `WDB_PAIR_IMG_BOTH=all is not used: <why>; using
  off` when pair mode is off or the pattern gives frames to one card only, `WDB_PAIR_ONECARD=solo`, `WDB_PAIR_SPLIT=1` is active, `WDB_PAIR_GPUWAIT_B=1`,
  or `WDB_PAIR_CF_OTHER=twin|twinhv`. Allowed in DRY.
- **PAIR_STATS** gains at the END: `why_imgw` (lists in frames that are Both only because of the knob), `img_swap_kept` (recordings that wrote a
  swapchain image: `kPcImgW` dropped), `img_event_kept` (lists in frames with `kPcImgW` and an event: they stay on the owner).
- **Diagnostics:** the flag name `imgw` (bit 19) in the LISTS / signature flag text. `gcls_of` and the `seg_cf_*` counters still file image
  writers as non-writers.
- **The pair mock** (`tests/pair_icd`): reads `WDB_PAIR_IMG_BOTH` (off where the layer refuses it) and models image / swapchain writes itself
  (views and framebuffers through its own maps). Checks `img_single` (an image-only list, no buffer write / side effect / event / structure work, on one
  card outside Loading) and `img_swap_both` (a swapchain-writing list of that kind on both cards). `WDBPAIR_IMG_SUMMARY img_both=1 img_lists=
  img_lists_both= img_ts_both= swap_lists= swap_both=` at vkDestroyDevice with the knob on. `WDBPAIR_IMG_BOTH=all` is the negative control: the
  checks run with the layer's knob off and `img_single` must fail.

## SN2-IMAGE-STATE-PLAN.md P3: WDB_PAIR_IMG_OWNER=<hash>[+<hash>...]

Needs `WDB_PAIR_IMG_BOTH=all`; empty / unset = nothing demoted = exactly P2 (nothing below is recorded, counted or printed; the new fields read 0).
The list names "demoted" graphics / compute pipelines by the round-19 pipeline hash (`pair_pipeown.h`, unchanged, reproducible offline; the syntax is
`WDB_PAIR_PIPE_KEEP`'s: 16 hex digits separated by `+ : , ; ` or blanks, duplicates dropped, at most 64; there is no file form). At pipeline creation
the layer marks a pipeline whose hash is listed (`kPipeImgOwn`; one set lookup, nothing per draw). Binding it does not set `kPcImgW`. A recording gets
`kPcImgW` when it binds at least one pipeline that is not demoted, or has a pipeline-less image write (`vkCmdClearAttachments`; a render scope with
non-swapchain attachments that has no pipeline: none bound since it opened and, if it has a CLEAR load op or a resolve (a legacy render pass always counts as clearing), none counts from before it; a scope with LOAD / DONT_CARE ops only is covered by the graphics pipeline still bound from before it; a compute bind never covers a scope), and the swapchain rule still wins. Otherwise (every
image pipeline it binds is demoted, secondaries included) it goes back to its old placement. Pure logic: `pair_logic.h` `ImgDem` / `img_end`.

- **PAIR_INIT** gains `img_owner=<hashes in use>` right after `img_both=` (0 when unset, refused or ignored).
- **PAIR_KNOB** (WARN, once at device creation): `WDB_PAIR_IMG_OWNER='<list>' is not used: malformed: <why>` (the whole list is dropped, as for
  `WDB_PAIR_PIPE_OWNER`) or `... is not used: WDB_PAIR_IMG_BOTH is not on (all) here`; nothing is demoted. Duplicates are dropped silently, as by that parser.
- **PAIR_STATS** gains at the END: `img_demoted_binds` (binds of demoted pipelines), `img_demoted_lists` (primary recordings P2 would have flagged
  that the demotion left unflagged), `img_mixed_lists` (primary recordings binding demoted and other pipelines: they stay flagged). Swapchain-writing
  recordings are in neither list counter. Also `img_bare_lists` (primary recordings with demoted pipelines only that stay flagged only because of a
  bare scope or `vkCmdClearAttachments`), `img_own_pipes` (pipelines whose hash is in the list) and `img_over` (WDB_PAIR_DIAG_PIPES: distinct pipelines
  a recording bound beyond the 1024 the naming keeps per recording; a miss in `imgpipe=1` lines shows here).
- **PAIR_IMGOWN** (INFO, at destroy, only with a list): `promote=0|1 used=<n> listed= matched_hashes= matched_pipes= unused=<n>:<hashes>` (`promote=1`: the list is `WDB_PAIR_IMG_PROMOTE`'s and the entries are promoted pipelines, not demoted ones; `used`: list entries some pipeline had, equal to `matched_hashes`; `unused`: list entries no pipeline had).
- **PAIR_PIPEHASH / PAIR_PIPEUSE** (`WDB_PAIR_DIAG_PIPES=1` with `WDB_PAIR_IMG_BOTH=all` only): one extra line each per graphics / compute pipeline hash
  (buffer writers too; their round-19 lines are unchanged), recognised by the trailing `imgpipe=1`. PAIR_PIPEHASH, at the hash's first use in a frame
  list (written with the next PAIR_STATS): the round-19 fields with `class=- why=- first_list=- list_dispatches=0 stages=0` (no stage text) and then
  `imgpipe=1 bp=graphics|compute demoted=0|1` (`pipes=` pipelines created with the hash). PAIR_PIPEUSE (every 10th PAIR_STATS and at destroy, at most 64,
  by frames bound, at most 256 imgpipe lines): the round-19 fields zero-filled (`class=-`, `where=-`) and then `imgpipe=1 bp= demoted= frames_bound=<frames in which a frame list
  bound it> frames_bound_f=<frames_bound / frames>`. Only the primary recordings of submitted frame lists count (a secondary's binds are not merged
  into the primary's diagnostics).
- **The pair mock:** `WDBPAIR_IMG_DEMOTED=1` (the layer's list demotes the scene's image pipelines): `img_single` is not asked; the script reads
  `img_lists_both` in `WDBPAIR_IMG_SUMMARY`. Bench step 40.22.

## P4-DIAG (SN2-FASTER-AFR.md B.3 / C6b): ghost mode, `stores=`, `pipes=`, the SPIR-V caps

All default off. With every new knob off nothing changes except the new `=0` fields at the end of `PAIR_STATS` (`ghost=0 ghost_dropped_cbs=0
ghost_kept_side=0 ghost_kept_side_ms_f=0.000 ghost_twin_a=0 ghost_ts_stub=0 ghost_ts_writes=0 ghost_ts_overflow=0 ghost_fallback=0 ghost_ts_nostub=0 ghost_stub_ms_f=0.000`); `PAIR_GPUTOP` and `PAIR_PIPEHASH` are byte for byte as before unless the
pipeline hashing / `WDB_PAIR_DIAG_PIPES` is on (below).

**G. `WDB_PAIR_DRY=3` (ghost mode).** `PAIR_INIT dry=` still says `2` (the plan is DRY=2's; `PAIR_STATS ghost=1` and a `PAIR_INIT dry=3 (ghost)` line say
the rest). Placement, the plan (shadow timelines on, as DRY=2) and the present are DRY=2's; only the routing of the plan's batches differs: batches for
card A or both cards go to card A; an application batch for card B alone loses its command buffers unless one holds a timestamp, a query, an event, a
buffer marker, a write into host-visible memory (a copy, or a shader store: `hv_store`), a store through a device address or a GPU-side wait (`kPcQuery kPcEvent
kPcMarker kPcHvDst kPcHvStore kPcAddrStore kPcGpuWait`; a command buffer the layer holds no record of, or one that ran a secondary the layer has no state
for, is kept too): those are kept on A, in order, as pieces of their own. A command buffer whose ONLY such reason is a timestamp (`kPcTs`: timestamp writes,
resets of timestamp pools) is replaced on A by the layer's REPLAY STUB: a command buffer holding exactly its noted resets and `vkCmdWriteTimestamp` calls
(same pools, slots, stages, order), so every slot the application later reads or copies is still written. The note is taken at record time (only with ghost
on), at most 64 entries; a recording with more, a timestamp inside a render scope or with a stage above 32 bits, a secondary command buffer, a secondary's
timestamps, or a stub that could not be built is kept whole (`ghost_ts_overflow`). The stub is allocated from the application's pool at the end of the first
such recording and freed with the application's command buffer (as the twin); the
batch's waits ride on its first kept piece and its signals (shadow and the application's) on its last, or on a sink / tagged empty batch on A when the
piece at that end was dropped; a card-B batch with nothing kept is that sink (waits, signals) or nothing. A twin batch for card A is sent on A (its twin
command buffers); a twin batch for card B is a sink on A when it carries waits or signals, else gone (`dry_twin_batches` counts those only).
- **PAIR_KNOB** (WARN, once at device creation) `WDB_PAIR_DRY=3 refused: <why>; using DRY=2` under: solo, a one-card pattern, `WDB_PAIR_GPUWAIT_B`, the
  shadow timelines off, and `WDB_PAIR_SPLIT` active without `RADV_PAIR_TEST_SPLIT_ONECARD=1` in the environment (with it, the both-card batches go tagged A and keep `VkPairOwnerInfoWDB`). `PAIR_STATS ghost=0` then.
- **PAIR_STATS** gains at the END `ghost=0|1 ghost_dropped_cbs= ghost_kept_side= ghost_kept_side_ms_f= ghost_twin_a= ghost_ts_stub= ghost_ts_writes= ghost_ts_overflow= ghost_fallback= ghost_ts_nostub= ghost_stub_ms_f= ghost_split_owner=`:
  application command buffers dropped / kept whole for a side effect or a GPU-side wait (run so far, counted per command buffer; `ghost_ts_overflow` ones are
  also in `ghost_kept_side`); lists replaced by their replay stub, the timestamps those stubs replay, and lists kept whole for an unusable note;
  `ghost_split_owner`: both-card split batches ghost sent tagged A with the owner (0 without `WDB_PAIR_SPLIT`); `ghost_stub_ms_f`: GPU ms per frame (whole run) of the replay-stub lists, like `ghost_kept_side_ms_f` (`WDB_PAIR_DIAG_GPUTIME=1`; 0.000 otherwise); neither
  accumulates once the shadow plan has dropped out (`ghost=0`); `ghost_ts_nostub`: lists whose stub was skipped at `vkEndCommandBuffer` (it can never be used: kept
  whole for another reason, or buffer-writing, so on both cards) and that were routed as card-B lists after all: kept whole, expected 0 (the image-writer-on-both-cards
  case is not decidable at End and still builds the stub);
  application batches routed as DRY=1 because the shadow plan dropped out while ghost was asked (`ghost=` is 1 only while ghost is asked AND the shadow plan is
  active; the first such fallback logs one WARN `PAIR_GHOST_FALLBACK`); GPU ms per frame (whole run) of the kept lists (needs
  `WDB_PAIR_DIAG_GPUTIME=1`: the stamps time them as in DRY; 0.000 otherwise); twin batches for card A sent on A.
- `WDB_TEST_PAIR_GHOST_DROP_SIDE=1` (test only, the negative control): the lists with a query or a timestamp are dropped too (no stub); the mock's wait checker
  must then fail. A WARN `PAIR_INIT ... WDB_TEST_PAIR_GHOST_DROP_SIDE=1 is active` is logged at device creation; the layer has no way to tell the mock driver
  from a real one, so the knob is not refused.
- **The pair mock:** `WDBPAIR_GHOST=1` (the wait checker: `ghost_wait` when a WAIT query-result copy or an event wait names a query slot / event no
  earlier-submitted command buffer wrote / set; `WDBPAIR_GHOST_SUMMARY ghost=1 cbs= qwrites= qwaits= ewaits= hostreads= wait_fail=` at destroy; a host `vkGetQueryPoolResults` of a timestamp slot nothing wrote since its last reset fails the same way; a reset
  forgets the slots it covers) and
  `WDBPAIR_STREAM=1` (`WDBPAIR_STREAM q=<queue ordinal> frame=<program frame> tag=a|b|both sig=<what the mock saw recorded> ts_only=0|1` per command buffer that recorded
  something, in submit order). Bench step 40.23.

**S. `stores=`** is appended to every `PAIR_PIPEHASH` line (`WDB_PAIR_DIAG_PIPES=1`; the round-19 writer lines and the `imgpipe=1` lines):
`stores=ssbo:<0|1>,texel:<0|1>,img:<0|1>,bda:<0|1>,atom:<0|1>`, the union over the pipeline's stages (and libraries), scanned once per shader module at
its creation (`spirv::scan_stores`, spirv_reflect.h). `ssbo`: a store or atomic through a StorageBuffer pointer (a legacy BufferBlock under Uniform and
a ShaderRecordBuffer pointer count); `texel`: `OpImageWrite`, or `OpImageTexelPointer` used by an atomic, on an image with Dim=Buffer; `img`: the
same on any other image; `bda`: a store or atomic through a PhysicalStorageBuffer pointer; `atom`: an atomic on anything but Workgroup, Private or Function
memory. Anything the scan cannot classify counts as 1: a malformed module sets all five; an image written through a value of no known image type
sets `texel` and `img`; an atomic through a pointer of no known class sets `atom`; a stage without scanned SPIR-V (a module identifier, an unseen
module, a library the layer did not see) sets all five. Diagnostic only: `module_may_write_buffer` and every placement decision do not read it.

**H. `PAIR_GPUTOP pipes=<h1+h2+...>`** is appended to the line only while `PAIR_GPUTOP` is written and the round-19 pipeline hashing exists on the device
(`WDB_PAIR_DIAG_GPUTIME=1` with one of `WDB_PAIR_DIAG_PIPES`, `_SPV`, `WDB_PAIR_PIPE_OWNER`, `WDB_PAIR_IMG_OWNER`): the round-19 hashes (16 hex digits) of the
first 16 pipelines the signature binds, in bind order; a pipeline with no hash prints `-`, and so does a signature that binds none. Without the hashing
the field is absent and the line is as before.

**C. `WDB_PAIR_DIAG_SPV` caps** are 2048 files and 256 MiB (were 256 and 64 MiB): `PAIR_SPV cap_files=2048 cap_bytes=268435456`. The 128 MiB keep cap
(`unretained=`) is unchanged.

**W. `WDB_PAIR_DIAG_WSET=1`** (default off; measurement only; allowed under `WDB_PAIR_DRY`; no work and no new line when off). An alpha UPPER BOUND on the bytes a frame's
buffer-writing command buffers write, to weigh "run once on one card, copy the bytes" against both cards recomputing it. Every command buffer the placement
classes as a buffer writer (`kPcBufw`, or `kPcImgW` under `WDB_PAIR_IMG_BOTH`) in a Frame batch contributes: the storage buffers and storage texel buffers of the
descriptor sets it bound and of its push descriptors (the bound range; the rest of the buffer from the offset for `VK_WHOLE_SIZE`), the storage images (mip 0, all
layers, size x texel bytes) and the destinations of its transfers into device-local buffers / images. A resource counts once per frame by
(handle, offset, length); one seen as a storage descriptor and as a transfer destination counts as a storage one. Emitted with every `PAIR_GPUTIME` cadence
(each `PAIR_STATS`):
- `PAIR_WSET dev= why= frame= frame_bytes= buf_bytes= img_bytes= xfer_bytes= nres= frames= avg_frame_bytes= max_frame_bytes=`: the last COMPLETE frame; `frames` /
  `avg` / `max` cover the complete frames since the previous line.
- `PAIR_WSET_TOP dev= why= rank= kind=buf|img|xfer res=<handle> off= bytes= sig=`: the 10 largest of it; `sig` is the list signature of `PAIR_GPUTOP sig=` of the
  first command buffer that wrote it.
Overstated: every writable descriptor of a bound set counts (the pipeline may store to few of them), whole ranges count, dynamic offsets are ignored, a set
freed and reallocated keeps stale entries until rewritten. Missing: stores through buffer device addresses and descriptor buffers (the layer cannot see
them), a transfer into a buffer the layer sees unbound.
