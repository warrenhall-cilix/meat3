# P8: frame age accounting and the frame-start gate: integration note

Lane `latency-gate`, Stage 2b, 2026-11-17, corrected after review the same night. For the integrator of P1 (present
thread, `s2b-p1-present`) and P7 (pacer, `s2b-p7-pacer-twin`). Nothing here is wired into the layer yet; this note says
exactly where it goes.

## 0. What exists, what was measured, what is only modelled

| Item | State |
|---|---|
| `src/layer/mirror/afr_latency.h` | Built. Pure, clock-injected frame-age accounting: per-frame split, the A-side completion after the release, fixed histograms, `AFR_LAT` / `AFR_LAT_FRAME` formatters. No Vulkan, no libm, no allocation after construction. |
| `src/layer/mirror/afr_gate.h` | Built. Pure decision logic of the delay-only frame-start gate (research 9.4), `WDB_AFR_LATENCY=off\|low\|ultra`, the site choice (`WDB_AFR_LATENCY_SITE`, `SiteProbe`, `choose_site`), the sliced sleep step, `AFR_GATE` formatter. Same constraints. |
| `tests/unit/test_afr_latency.cpp`, `tests/unit/test_afr_gate.cpp` | 26 doctest cases plus two evaluation printers (no-ops unless `WDB_GATE_EVAL=1`), green on macOS (AppleClang, `-Wall -Wextra -Wpedantic -Wshadow -Wconversion`, no warnings) and in the arm64 Docker build (`scripts/build-arm64-test.sh`, GCC 12). |
| `tests/unit/afr_frame_sim.h` | Test-only model of a game under AFR with the P1 deferred present, a D7-style pacer, a frame-start policy and (new) polled fence completions and two render-thread engine shapes. |
| Evaluation (section 9) | **Modelled only**, in two models: this lane's own and the pacing lane's (`tests/bench/pace_model.h`, branch `on-pace-sim`, merged here together with P7's `afr_pace.h` that it uses). Nothing here has seen a GPU, a compositor or a display. |
| Layer wiring, knobs, log lines in the layer, meat3 sensors | Not built. Sections 2-8 below are the plan. |

Nothing in this lane, and nothing in the layer once it is wired, measures input-to-photon latency. The fields are named
for their end points (`k2rel` = first submit to release, `k2img` = first submit to the image complete on A) so that
nobody reads them as "input lag".

**What the gate does on the shipped integration, plainly.** With the defaults (`WDB_AFR_LATENCY_SITE=auto`) the gate
decides nothing for any game: vkd3d-proton needs the token site, which needs P5's frame-end detection and is not
buildable yet, and `auto` never chooses the `present` site for any other engine (section 2). The `present` site is
opt-in and is for games known to start frames on the thread that presents (vkcube, the smoke scenarios, a native
single-threaded loop). Most of the benefit in section 9 is modelled at the token site.

## 1. Files and the shared-file edits

New files, plus two edits to shared files:

- `wdb/CMakeLists.txt`: two lines added to the `wdb_mirror_tests` source list, after `tests/unit/test_afr_pace.cpp` and
  `tests/unit/test_pace_model.cpp` (P7 and the pacing study): `tests/unit/test_afr_latency.cpp` and
  `tests/unit/test_afr_gate.cpp`, one per line.
- `wdb/tests/bench/pace_model.h` (the pacing lane's model, merged from `on-pace-sim`): an optional `StartHook` (the
  gate's view: present call, fence seen, release; it may delay the reporting of the frame-latency token and exempt a
  frame from the pacer's hold). Absent by default; `maybe_token` reports each token once when a hook is set (it was
  called a second time at release, harmless without a hook). With no hook the model behaves exactly as the study's: its
  own tests pass unchanged. The pacing lane's owner should take or reject this hunk.

Not touched: `afr_pace.h`, `test_afr_pace.cpp`, `afr_present*.cpp`, `sync.cpp`, `afr.h`, `afr.cpp`, `state.h`,
`runtime.h`, `config.cpp`, `log.cpp`, `baconator.py`.

## 2. Where the gate acts: only where the delayed thread starts the next frame

The gate delays the return of one call per application frame. It only makes frames younger if the thread it holds is
the thread that then starts the next frame and samples input for it. Candidates and verdicts:

| Site | Verdict | Reason |
|---|---|---|
| Return of the application's `vkQueuePresentKHR` | **Opt-in only** (`WDB_AFR_LATENCY_SITE=present`), and refused while `SiteProbe` sees a contradiction. Site `present`. | Right for a game whose frame loop presents: everything that thread does after the return belongs to the next frame. Wrong for an engine whose render or RHI thread presents: the delay then holds work built from input already sampled. The layer cannot tell the two apart (a render thread also presents and makes every submit), so it never chooses this site by itself. The sleep holds the application's `VkQueue` external synchronisation (section 5). |
| Return of `vkAcquireNextImageKHR` | **Never.** | vkd3d-proton acquires at the *end* of a frame, on its queue thread, right before the blit (vkd3d-frame-structure 4.2 step 2): delaying it delays the blit and present of a frame that is already rendered. Native loops usually acquire after they have polled input and waited for their fence, so a delay there ages input already sampled. P1 also makes acquire a polling loop under `sc_mu` while records are queued (P1.g); a sleep there holds `sc_mu` against the present thread. |
| Return of `vkQueuePresentKHR` under vkd3d-proton or DXVK | **Never**, even when `present` is asked for. | The present runs on the submission thread (`vkd3d_queue`, DXVK's submit thread), which also submits the next frame's command lists (vkd3d-frame-structure 2.1, 9.11). Holding it delays work whose input is already sampled and can starve the card; the game thread is not there. |
| The frame-latency token under vkd3d-proton: the `vkd3d-swapchain-sync` thread's `vkWaitSemaphores(vk_complete_semaphore >= k)` | **Yes, later.** Site `token`. Not buildable tonight. | This wait is what releases the game thread from `Present()` (vkd3d-frame-structure 4.3). With the default latency of 3 the game starts frame k+3 when present k is complete, while that frame's card is still busy with frame k+1: the queue the gate removes. Delaying the wait's return is delay-only (late completion is always legal, research 4.3). It needs the layer to recognise `S_complete` (the timeline signalled by the empty submit right after each present on the present queue, vkd3d-frame-structure 8.1), which is P5 recon's frame-end detection. |

What the latency handle already does: vkd3d-proton's own semaphore (latency 3) caps how far the game runs ahead; it
does not aim at "just in time". In the model (section 9) it leaves about 0.45 frame of the card's work queued at each
frame's first submit and 2.3 frames presented but not released at each present call. The gate does not replace it and
never releases it early; it only adds a bounded delay on top. If a game uses the waitable object at latency 1 the gate
finds no queue (`no_queue`) and does nothing.

**Site choice** (`gate::choose_site`, unit-tested), from the knob, the engine (`gate::classify_engine` on
`VkApplicationInfo::pEngineName` at `vkCreateInstance`) and the probe:

| Knob `WDB_AFR_LATENCY_SITE` | Engine `vkd3d*` | Engine `DXVK` | Any other or none |
|---|---|---|---|
| `none` | none | none | none |
| `auto` (default) | none (`token` once built) | none | **none** |
| `present` | none | none | `present` while `SiteProbe` is `Ok`; none while probing (64 presents) or once refused |

`SiteProbe` (necessary conditions only, watched for the device's life; one contradiction refuses the site for good): the
same thread makes every application present; the first forwarded submit after each present comes from that thread; no
other thread submits to the queue the application presents on. It is fed from `hw_vkQueuePresentKHR` (thread id, queue)
and from every forwarded `vkQueueSubmit` / `vkQueueSubmit2` (thread id, queue). A render-thread engine passes it, which
is why it does not make the site automatic. The engine strings are the ones Mesa's drirc keys on
(`engine_name_match`); confirm both from a Stage 0 log. With site `none` the gate object exists, decides nothing, and
`AFR_GATE` says `site=none site_why=<auto|knob|vkd3d_token_not_built|dxvk|probing|first_submit_thread|...>`.

The evidence for keeping `present` opt-in is in the model (section 9.1): at a render thread's present the gate removes
7.2 ms when the game thread is held one frame behind the render thread (back-pressure carries the delay to the input
sample), and 0.5 ms when the game thread is throttled by its own fence instead, while its own `saved_us_avg` reports
5.8 ms in both. The layer cannot see which of the two it is in.

## 3. Per-device state and knobs (afr.h / afr.cpp / config.cpp)

- `Options::latency` (`gate::Mode`, `WDB_AFR_LATENCY`, default `off`) and `Options::latency_site` (`gate::SiteKnob`,
  `WDB_AFR_LATENCY_SITE`, default `auto`); malformed: one WARN, keep the default. Rows in `config.cpp`'s known keys:
  `{"WDB_AFR_LATENCY", "off", "afr: frame-start gate under exec=owner: off | low (the next frame's first submit finds
  1/4 frame of its card's work queued) | ultra (1/16 frame); trades frame-rate headroom for younger frames"}` and
  `{"WDB_AFR_LATENCY_SITE", "auto", "afr: where the frame-start gate acts: auto (vkd3d token when built; nothing
  otherwise) | present (the application's present return; only for games that start frames on the presenting thread)
  | none"}`. `AFR_INIT` appends ` latency=<off|low|ultra> latency_site=<auto|present|none>`.
- `AfrDev` gains, next to P7's `pacer` (created and deleted at the same points, `device_created` / `device_free`, only
  where the pacer is created: AFR on, `exec=owner`):
  `lat::Accounting* lat = nullptr; gate::Gate* gate = nullptr; gate::SiteProbe probe; gate::Engine engine;
  std::atomic<uint64_t> gate_epoch{0} /* bumped by device loss, swapchain destroy/replace, wait-idle, turn_off */;
  std::atomic<uint64_t> start_ns{0} /* the gated return that started the frame being built */;
  std::atomic<uint64_t> gate_ns{0} /* the delay that start carried */`.
  `gate = new gate::Gate(opt.latency, alternating)` with the pacer's `alternating`. The objects are about 100 KB
  (`Accounting`: 28 histograms of 433 buckets) and 5 KB; heap, once (F9).
- No new lock: every `Accounting`, `Gate` and `SiteProbe` call is made under P7's `AfrDev::pace_mu`, inside the same
  critical sections as the pacer calls where one exists (section 5). All three are pure; they take no lock and never
  log.
- F14: no `lat` / `gate` object, no `AFR_LAT` / `AFR_GATE` line in mirror mode, under `exec=both`, or when AFR starts off,
  exactly like the pacer. Add `AFR_LAT` and `AFR_GATE` to P7's step 7.5 "no `AFR_PACE`" grep.

## 4. Call sites

Function names are P1's spec (`P1-present-thread.md` sections 1.1-1.6) and P7's wrappers (`afr.h` on
`s2b-p7-pacer-twin`, commit `74c7fcd`). New wrappers live in `afr.cpp` next to `pace_*`, are no-ops without the objects,
and take `pace_mu` for the duration of the pure calls only.

### 4.1 Application thread, `hw_vkQueuePresentKHR` (every AFR path: Stage2a, Inline, DrainThenStage2a, DeferA, DeferB)

| When | Call | Fills |
|---|---|---|
| Entry of the AFR branch | `t_call = mono_ns()`; P7: `kick = afr::pace_boundary(md, t_call)`; under `pace_mu`: `probe.on_present(tid, queue)` | `rec.t_call_ns`, `rec.t_kick` |
| Right after `owner = afr::begin_present(md)` (frame number `f` = `AfrDev::frame` of this present) | **new** `afr::lat_call(md, f, owner, kick, t_call)`: under `pace_mu`, `gate->on_call(f, owner, kick, t_call)`; returns `start_ns.exchange(0)` and `gate_ns.exchange(0)` | `rec.t_start`, `rec.gate_ns` (new record fields; for the Stage2a/Inline paths, locals) |
| Present thread record built (DeferA / DeferB, step 7 under `pt->mu`) | copy the fields above into the record | |
| **The gate**: the very end of the AFR branch, after `end_present` and `stats_tick`, holding no layer lock (not `aq`, not `sc_mu`, not `pt->mu`, not `pace_mu`), only when `choose_site(...)` is `present` | **new** `afr::gate_hold(md, f + 1, pattern_owner(f + 1))`: (1) under `pace_mu`: `d = gate->decide(mono_ns(), f + 1, owner)`, `e = gate_epoch`; (2) unlocked, while `w = sleep_until_slice(mono_ns(), d.start_at, 2 ms, e, gate_epoch)` is non-zero: `clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, w)` (each slice at most 2 ms; the delay is at most I and 20 ms; device loss, swapchain destroy, a wait-idle or `turn_off` bump `gate_epoch` and end it at the next slice); (3) `t = mono_ns()`, under `pace_mu`: `gate->on_start(f + 1, t)`; `start_ns = t`, `gate_ns = d.delay_ns` | |
| Site `present` but the call returned an error (`DEVICE_LOST`, an ending report) | no `gate_hold` (the application is about to recreate or exit; never delay an error) | |
| Site `none` / `token` | no `gate_hold`; `start_ns` is **not** set (a present return is not a frame start there, `afr_latency.h` header), so `s2rel` stays empty; `gate_ns = 0` | |

Every forwarded `vkQueueSubmit` / `vkQueueSubmit2` (in `sync.cpp`'s wrappers, after the forward succeeded): under
`pace_mu`, `probe.on_submit(tid, queue)` while the probe is `Probing` or `Ok` (it stops looking once refused; a relaxed
atomic copy of its state avoids the lock then).

The sleep is the only new blocking in the application's present. It happens after every D2 obligation of the call is
met (F11: semaphores consumed; the record queued).

### 4.2 Application thread, the inline paths (still under `aq`, after A's present returned, next to `pace_inline`)

- Inline A frame (`plan == Inline`, owner 0): under one `pace_mu` section with `pace_inline`:
  `lat->record({f, 0, t_start, kick, t_call, t_gpu_done = 0, exact = false, t_head = t_call, 0, 0, t_release,
  t_present_ret, gate_ns, inline_present = true})` (counted `unready`: its image is not known complete at release) and
  `gate->on_release(f, t_release, t_release)`. No `on_done`: the gate then predicts A from S_B (as the pacer does,
  DECISIONS 20).
- Depth-0 B frame (`plan == Stage2a`, owner 1): after the blocking handover wait returned (`t_ready`, `sample_ok` as
  P7 critique 6): under `pace_mu` `gate->on_done(f, 1, t_ready, sample_ok)`; after A's present, with `pace_inline`:
  `lat->record({..., t_gpu_done = t_ready, exact = sample_ok, t_head = t_call, xfer = the host copy's start/end when
  the memcpy rung did it, inline_present = true, a_work = true})` and `gate->on_release(f, t_ready, t_release)`.

### 4.3 Present thread, `process(rec)` (P1 1.4, as amended by P7 A5.3 and its critique)

**Polling queued records' fences (new; without it `queue` is always 0).** The present thread only looks at a record's
fence when the record reaches the head, so a frame that finished while the frame ahead of it was waited for or held is
first seen at the head, and its wait there would read as `render`. Fix: on every wake of the present thread, and between
the slices of its step-1 wait and its step-3 hold, it polls (`vkGetFenceStatus`, never blocking) the completion fence of
each queued record behind the head whose `t_gpu_done` is still 0: B's copy-out fence (`ring.b_fence`, gated and
`BSanctioned` like the step-1 wait; skipped when `!b_usable()`) or A's forward fence (P7 critique 3). The first poll
that finds it signalled stamps `t_gpu_done = mono_ns()`, with `gpu_done_exact = true` when an earlier poll or wait had
found it unsignalled. For the stamp to be exact to about 1 ms, the step-1 wait slices and the step-3 hold sleep are cut
to 1 ms while such a record exists (P1's step-1 slices are otherwise up to `limit`; the hold sleeps on `cv_work` until
`release`). Cost: one `vkGetFenceStatus` per queued record per millisecond, at most `kMaxRecords`. The stamp is written
on the present thread only and read by it only (the application side never touches a queued record), so it needs no
lock. The same polls, on the released records' `ring.a_fence` (the copy-in or stale barrier submitted at the release),
give `lat->record_a_done(rec.frame, t)` (under `pace_mu`) the first time each is seen signalled; P1 frees that ring entry
lazily, so the poll must happen before the entry is reclaimed (the reclaim check itself is a valid last look).

| P1 step | Call | Fills |
|---|---|---|
| `rec = fifo.front()` | `rec.t_head = mono_ns()` (new field) | `t_head` |
| 1 Wait for B (kind B) / P7 critique 3's bounded wait on the forward fence (kind A) | if the record has no stamp yet, on success: `t_gpu_done = return time`, `exact = sample_ok` per P7 critique 4 (a stamp from an earlier poll is kept); under `pace_mu`: `gate->on_done(rec.frame, rec.owner, t_gpu_done, exact)` | `t_gpu_done`, `gpu_done_exact` |
| 2 Bytes to A (`transport_b_to_a`) | `t_xfer_start` / `t_xfer_done` around the call, only when the rung did host work (memcpy); 0 on GPU-side rungs (their copy-out is inside B's fence, so it shows as `render`) | `t_xfer_*` |
| 3 Pace | P7's `pace_decide`. Whether the pacer may hold a frame the gate delayed is **open** (section 6); the default, needing no P7 change, is that it may | |
| 4 A work and the real present | `t_release` (P7) just before `QueuePresentKHR`, `t_present_ret` right after it; `a_work = true` when a copy-in or stale barrier was submitted | |
| After the present, before the record is popped (P7 critique 1) | in the same `pace_mu` section as `pace_released`: `s = lat->record(rec times)`, `gate->on_release(rec.frame, t_ready, t_release)`; after unlocking, the DEBUG `AFR_LAT_FRAME` line from `s` | |
| Kind Stale | `lat->record` with `t_gpu_done = 0` (unready); no `gate->on_done`; `gate->on_release` as usual | |

If the pacing study's recommended pipeline is adopted (own A present queue, copy-in before the hold), `t_xfer_*` moves
around the copy-in and `a_work` is false for B frames whose copy-in completed before the release.

### 4.4 Resets, drains, AFR off, statistics, the token site

- Wherever P7 calls `pace_reset(md, r)`: under the same `pace_mu`, `gate->reset(r == Hard ? gate::Reset::Hard :
  gate::Reset::Soft)` and `lat->reset()`; and `gate_epoch++` (a sleeping gate opens at its next slice). A Hard reset
  (swapchain created, destroyed or replaced) restarts the gate's warm-up (16 frames, and 4 exact service samples of B).
  `vkDeviceWaitIdle` / `vkQueueWaitIdle` and device loss also bump `gate_epoch`.
- `afr::turn_off` (any reason, B degrade included), next to `pacer->set_off()`: `gate->set_off()` (for good, F7) and
  `gate_epoch++`. The accounting keeps recording: after AFR is off every frame is an inline A frame and counts as
  `unready`.
- `afr::log_stats`, after P7's `AFR_PACE` line: `AFR_LAT` formatted **without** the lock (`clear_window = false`), then
  under `pace_mu` `lat::clear_window_stats(*lat)` (P7 critique 11.3: two concurrent readers must not both clear); then
  `AFR_GATE` (lock-free) with `site` and `site_why` from `choose_site`. `common/log.cpp cap_exempt`: add `AFR_LAT ` and
  `AFR_GATE ` next to `AFR_STATS ` and P7's `AFR_PACE `. `AFR_LAT_FRAME` is DEBUG and capped like `AFR_PACE_FRAME`.
- The `token` site (later, needs P5's frame-end detection): in `hw_vkWaitSemaphores`, after a successful wait whose
  single semaphore is the swapchain's `S_complete` and whose calling thread is the one that waits on it with successive
  values (not a `ResizeBuffers` drain), call the same `gate_hold` with `next_frame = v + L`, `L` learned as the mode of
  (frame number of the next present call) minus `v` over 8 tokens (warm-up until then). **Only that wait call is
  delayed.** `vkGetSemaphoreCounterValue`, other threads' waits and GPU waits on `S_complete` are left untouched: the
  value they see is the real one, which a completed wait never contradicts (the first version of this note proposed
  reporting `min(real, last released v)`, which could show a timeline value going backwards after another thread's wait
  had returned; dropped). A game that also polls the counter is simply gated less, never inconsistently.

## 5. Locks

| Lock | Held by the new code | Never |
|---|---|---|
| `pace_mu` (P7, leaf) | every `Accounting` / `Gate` / `SiteProbe` call, in short sections; no logging, no Vulkan, no sleep inside | across the gate's sleep; across formatting a line |
| `aq(Q)` | the inline-path `record` / `on_release` run where `pace_inline` already runs (under `aq`, P7's placement) | across the gate's sleep |
| `pt->mu`, `sc_mu`, `bq` | none | across the gate's sleep |
| **The application's own synchronisation of the `VkQueue` it presents on** | **held for the whole sleep**: the application called `vkQueuePresentKHR` with the queue externally synchronised (usually its own queue mutex) and does not release it until the call returns | |

Order stays P7's: `aq_mutex -> pt->mu -> pace_mu`, and `pace_mu` is taken alone by the gate's short sections. The
sleep holds no layer lock, so the present thread (which needs `aq`, `sc_mu`, `pt->mu`, `pace_mu`) is never blocked by
it, and drains (`vkDeviceWaitIdle`, swapchain destroy) from other threads proceed and open the gate through
`gate_epoch`. But any application thread that waits for the application's own queue lock waits for the gate too: an
upload or compute submit to that queue from a worker, or anything under a wider lock the application holds across
present (a global device mutex, which the layer cannot see). `SiteProbe` refuses the site when it sees another thread
submit to the present queue; it cannot see a wider application lock. F13 holds: the sleep is bounded by I and 20 ms and
by its slices, and depends on nothing.

## 6. The gate and the pacer: an open decision for the lead

They act on different moments of a frame's life. The gate acts at the frame's **start** (it delays the call that lets
the game begin frame N+1); the pacer acts at its **release** (it delays the real present of frame N). The gate runs
first in every frame's life, because only a delay before the frame starts makes the frame younger; a hold at release
only makes it older. Whether the pacer may then still hold a frame the gate delayed is **not settled**; the brief says
they must not both hold one frame, and both models say that rule costs smoothness. Two variants:

- **Variant H (pacer may hold gated frames; the lane's recommendation, and the integration default).** Gate first, then
  P7's `decide` unchanged, each delay bounded by I. Needs no change to P7. Pacing model, as-specified pipeline, every
  GPU-bound scenario: alternation index 0.179-0.181 (the pacer's own level, `off` 0.180-0.185), release frame time p99 as
  with the gate off; the gate still removes 4.3-7.3 ms of age p50 at release and 5.4-8.5 ms at the eligible point.
- **Variant X (the brief's rule: the pacer never holds a gated frame).** Pacing model: alternation index 0.18 -> 0.52-0.54
  in every GPU-bound scenario of the as-specified pipeline, release frame time p99 9.5 -> 13.2 ms at g144; it removes
  0.7-1.1 ms more age than H. Own model: anim error 0.6 -> 1.7 ms at 20/20 ms. Test `gate: in the pacing lane's model`
  records the alternation cost (`ultra.alt > off.alt + 0.2` as specified; `+ 0.05` in the recommended pipeline, where
  the floating-point model gives 0.29-0.33 against 0.20 depending on the compiler). It needs, from P7 (additive, a file
  this lane may not touch): `pace::FrameIn::gated`; in `decide`, after rule 6 (`next_ready`) and before rule 7 (`metered`):
  `gated -> release at t_ready, why = gated`; `Why::Gated` appended before `kCount` (string `"gated"`); ` w_gated=<n>`
  appended to `AFR_PACE`. **Do not request this change unless the lead chooses X.**

The two-card run settles it with `WDB_AFR_PACE=auto` under `ultra`, H against X (`win_ft_us_p99`, `alt_pm`,
`k2img_*_us_p50`). Switching is one condition in the present thread's step 3.

## 7. Log lines

Exact field lists and units are documented in the headers (`format_lat_line`, `format_frame_line`, `format_gate_line`).
Summary:

- `AFR_LAT why=<periodic|forced|destroy> dev=D<n> excl=input_sampling,compositor,scanout frames rec_a rec_b unready ooo
  own_unknown resets` then per owner `a`/`b`: `k2rel_<o>_us_p50|p99|max`, `c2rel_<o>_us_p50|p99|max`,
  `s2rel_<o>_us_p50|p99`, `{render,queue,xfer,hold,other}_<o>_us_avg|p99`, `own_<o>_us_p50`, `added_<o>_us_p50|p99`;
  then `cpu_us_p50|p99 present_us_p50|p99 ahead_avg_pm ahead_hist=<0>/<1>/<2>/<3+> win_frames win_k2rel_us_p50|p99
  win_added_us_p50|p99 blind_a blind_b`, per owner `post_<o>_us_avg|p99 k2img_<o>_us_p50|p99`, and `post_lost`. About
  2.1 KB, under the 4352-byte line cap.
- `AFR_LAT_FRAME frame owner ready inline s2rel_us k2rel_us c2rel_us render_us queue_us xfer_us hold_us other_us cpu_us
  present_us own_us added_us ahead gate_us blind` (DEBUG, per release).
- `AFR_GATE why dev mode site decisions gated w_<gated|off|afr_off|pattern|warmup|no_queue|late|no_slack>
  b_<queue|spacing|interval|cap> delay_us_p50|p99|max|avg starved late observed observed_gated saved_us_avg
  idle_us_total cost_pm svc_a_us svc_b_us ck_us I_us q_target_us extra_us qn_us no_queue absorbed absorbed_us_total
  site_why`.

Meaning of the split (`c2rel = render + queue + xfer + hold + other`, frame by frame): `render` the owner's GPU was
still busy (with this frame or the card's previous one) after the present call; `queue` a finished frame waited behind
earlier frames (F12 order), visible only with the polling of section 4.3, to within one poll period; `blind_<o>` counts
frames whose completion was first seen at the head, whose `render` may contain queue; `xfer` the present thread's host
copy (memcpy rung); `hold` the pacer's hold plus the thread's wake-up; `other` scheduling before the copy. `own` = the
owner's service for this frame from exact completions; `added = k2rel - own` = what AFR put on top (GPU queueing,
transfer, ordering, pacing). `added` is not a comparison with a single-card run, which renders at about half the rate
with its own queue. After the release: `post` = A's work for the image (copy-in, behind A's own queue) seen complete
minus the release, `k2img` = first submit to that moment. Compositor and scan-out come after `k2img` and are in no
field.

`saved_us_avg` is the gate's own estimate **at the release**: the delay applied minus the GPU idle it caused. It cannot
see the frame then waiting longer behind A's work (the eligible column of section 9.2 shows that this happens), it
counts delay the game's own wait absorbed (`absorbed_us_total` gives that part), and section 9.1 shows it can be off by
a factor of two or more either way. Read it as a sign of activity, not as a measurement; `k2img` off against on is the
measurement the layer can make.

## 8. meat3 monitor sensors

`meat3/core/baconator.py`: add `AFR_LAT` and `AFR_GATE` to `TAGS` and fields to `GAME_FIELDS`; `meat3/backends/
baconator.py` exposes them as sensors (`MEAT3.md` section 4). Values in ms with 0.1 ms resolution, from the window
fields where they exist (they cover the last second):

| Sensor id | Label | From | Unit |
|---|---|---|---|
| `baconator.lat_age_p50`, `baconator.lat_age_p99` | Frame age at release, from first submit (layer) | `win_k2rel_us_p50`, `win_k2rel_us_p99` | ms |
| `baconator.lat_age_b_p99` | ... frames rendered on B | `k2rel_b_us_p99` (cumulative) | ms |
| `baconator.lat_img_b_p50` | Frame age when its image is complete on A (layer), B frames | `k2img_b_us_p50` (cumulative) | ms |
| `baconator.lat_post_b_avg` | Wait on A after release (copy-in behind A's work) | `post_b_us_avg` | ms |
| `baconator.lat_added_p50` | Age added by AFR (queue, copy, order, pacing) | `win_added_us_p50` | ms |
| `baconator.lat_queue_b_avg` | Waiting behind earlier frames (B) | `queue_b_us_avg`; shown as "n/a" while `blind_b` is more than half of `rec_b` (no polling) | ms |
| `baconator.lat_hold_avg` | Held by the pacer | max of `hold_a_us_avg`, `hold_b_us_avg` | ms |
| `baconator.lat_xfer_b_avg` | Copy from B (host part) | `xfer_b_us_avg` | ms |
| `baconator.lat_ahead` | Frames queued ahead at each present | `ahead_avg_pm / 1000` | frames |
| `baconator.gate_mode` | Latency mode | `mode` (`site=none` shown as "off for this game" with `site_why`) | text |
| `baconator.gate_active_pct` | Frames the gate delayed | Δ`gated` / Δ`decisions` between two lines | % |
| `baconator.gate_delay_p50`, `baconator.gate_delay_p99` | Start delay applied | `delay_us_p50`, `delay_us_p99` | ms |
| `baconator.gate_saved_avg` | Estimated age removed at release (gate's estimate) | `saved_us_avg` | ms |
| `baconator.gate_cost_pct` | Estimated frame-rate cost (first-submit view) | `cost_pm / 10` | % |
| `baconator.gate_state` | Why it is (not) acting | the `w_*` field with the largest Δ between two lines | text |

Labels must not say "input lag" or "latency" alone: "frame age at release (layer)" is what is measured.

## 9. Evaluation (model only)

Both tables are printed by `WDB_GATE_EVAL=1 build-mac/wdb_mirror_tests -tc="gate: evaluation*"`. They are model
output; neither model has seen hardware.

### 9.1 This lane's model (`tests/unit/afr_frame_sim.h`)

Two cards with per-frame service `svc` (uniform jitter), the game's CPU time `c` from start to present call and `ck` to
its first submit (jitter 10 %), a B handover host copy of 1 ms, D2's present thread (a frame is taken after its
predecessor's release; a fence already signalled at the first look gives an inexact completion), P7's release rule with
the true I, and the game's own limit: vkd3d-shaped (`L` = frame latency, the token for present N-L lets frame N start,
the game thread also needs its previous frame's CPU work done), loop-shaped (the present return starts the frame, the
game then waits for its fence of frame N-L, D2 depth 2 blocks the present), or a render-thread engine (a game thread
samples input and hands the frame to a render thread that waits for its fence of N-L, submits and presents; the gate
holds the render thread's present return; "game 1 ahead": the game thread waits until the render thread took its
previous frame; "game on its own fence": it waits for its own fence of N-L instead). "Site" says where the gate decides:
`token` rows model the vkd3d site that cannot be built yet, `present` rows the only buildable site, which is opt-in.
"Age" is release minus the frame's modelled input sample; "age avg saved (true)" is the off row's mean age minus this
row's; "saved_us_avg" is what the gate's own statistic reports. "Queue at kick" is the card's remaining work when the
frame's first submit arrives, in frames. 1200 frames, the first 40 discarded. "ultra" rows exempt gated frames from the
pacer's hold (variant X of section 6); "ultra, pacer holds" is variant H.

| scenario | site | policy | age p50 ms | age p99 ms | age avg saved ms (true) | saved_us_avg (gate's estimate) ms | fps | card idle % | anim err ms | queue at kick (frames) | ahead at call | gated |
|---|---|---|---|---|---|---|---|---|---|---|---|---|
| vkd3d L3, 20/20 ms, c 4 ms, jitter 5% | token | off | 31.0 | 38.2 | 0.0 | - | 99.9 | 0.0 | 6.3 | 0.43 | 2.39 | 0 |
| vkd3d L3, 20/20 ms, c 4 ms, jitter 5% | token | low | 28.4 | 30.9 | 4.3 | 8.6 | 99.9 | 0.0 | 1.8 | 0.22 | 2.00 | 644 |
| vkd3d L3, 20/20 ms, c 4 ms, jitter 5% | token | ultra | 23.0 | 30.0 | 9.4 | 7.5 | 99.8 | 0.1 | 1.7 | 0.08 | 1.21 | 1175 |
| vkd3d L3, 20/20 ms, c 4 ms, jitter 5% | token | ultra, pacer holds | 23.7 | 30.0 | 8.7 | 7.5 | 99.8 | 0.1 | 0.6 | 0.08 | 1.35 | 1175 |
| vkd3d L3, 20/20 ms, c 4 ms, jitter 5% | token | naive proportional | 25.5 | 33.6 | 6.4 | - | 99.8 | 0.1 | 4.1 | 0.22 | 1.72 | 1142 |
| vkd3d L3, 20/20 ms, c 4 ms, jitter 5% | token | naive integral | 21.9 | 27.9 | 9.9 | - | 95.9 | 4.0 | 2.6 | -0.02 | 1.15 | 1005 |
| vkd3d L3, 20/20 ms, jitter 15% | token | off | 32.0 | 41.5 | 0.0 | - | 99.3 | 0.7 | 5.6 | 0.42 | 2.33 | 0 |
| vkd3d L3, 20/20 ms, jitter 15% | token | low | 28.6 | 35.4 | 4.4 | 7.2 | 99.3 | 0.7 | 2.4 | 0.22 | 1.96 | 734 |
| vkd3d L3, 20/20 ms, jitter 15% | token | ultra | 24.9 | 36.7 | 7.5 | 7.3 | 98.9 | 1.1 | 3.1 | 0.13 | 1.59 | 1010 |
| vkd3d L3, 20/20 ms, jitter 15% | token | ultra, pacer holds | 26.0 | 33.0 | 6.7 | 7.3 | 98.9 | 1.1 | 1.4 | 0.12 | 1.74 | 1043 |
| vkd3d L3, 20/20 ms, jitter 15% | token | naive proportional | 26.3 | 37.3 | 6.2 | - | 98.9 | 1.1 | 5.3 | 0.22 | 1.70 | 1021 |
| vkd3d L3, 20/20 ms, jitter 15% | token | naive integral | 23.2 | 32.3 | 9.2 | - | 90.5 | 9.4 | 3.9 | -0.06 | 1.16 | 960 |
| vkd3d L3, 8/8 ms, c 3 ms | token | off | 12.8 | 14.6 | 0.0 | - | 249.9 | 0.0 | 1.2 | 0.33 | 2.00 | 0 |
| vkd3d L3, 8/8 ms, c 3 ms | token | low | 12.3 | 13.1 | 0.7 | 2.0 | 249.8 | 0.0 | 0.3 | 0.24 | 1.99 | 654 |
| vkd3d L3, 8/8 ms, c 3 ms | token | ultra | 10.4 | 11.9 | 2.6 | 2.3 | 249.8 | 0.1 | 1.0 | 0.10 | 1.20 | 1145 |
| vkd3d L3, 8/8 ms, c 3 ms | token | ultra, pacer holds | 10.7 | 11.9 | 2.2 | 2.3 | 249.8 | 0.1 | 0.4 | 0.10 | 1.30 | 1145 |
| vkd3d L3, 50/50 ms, c 6 ms | token | off | 75.7 | 96.2 | 0.0 | - | 40.0 | 0.0 | 14.2 | 0.47 | 2.33 | 0 |
| vkd3d L3, 50/50 ms, c 6 ms | token | low | 69.6 | 79.6 | 11.4 | 15.5 | 40.0 | 0.0 | 3.4 | 0.26 | 2.00 | 849 |
| vkd3d L3, 50/50 ms, c 6 ms | token | ultra | 59.7 | 79.6 | 17.0 | 15.4 | 40.0 | 0.0 | 9.4 | 0.20 | 1.74 | 1091 |
| vkd3d L3, 50/50 ms, c 6 ms | token | ultra, pacer holds | 66.4 | 79.6 | 13.8 | 15.4 | 40.0 | 0.0 | 3.1 | 0.20 | 1.94 | 1091 |
| vkd3d L3, 16/22 ms (B slower) | token | off | 34.0 | 42.7 | 0.0 | - | 91.0 | 13.6 | 8.1 | 0.20 | 2.50 | 0 |
| vkd3d L3, 16/22 ms (B slower) | token | low | 33.4 | 35.7 | 3.5 | 11.0 | 91.0 | 13.6 | 1.1 | 0.04 | 2.00 | 586 |
| vkd3d L3, 16/22 ms (B slower) | token | ultra | 33.4 | 35.7 | 3.5 | 11.0 | 91.0 | 13.6 | 1.1 | 0.04 | 2.00 | 586 |
| vkd3d L3, 16/22 ms (B slower) | token | ultra, pacer holds | 33.4 | 35.7 | 3.5 | 11.0 | 91.0 | 13.6 | 1.1 | 0.04 | 2.00 | 586 |
| vkd3d L3, 20/20 ms, c 8 ms | token | off | 30.7 | 34.5 | 0.0 | - | 99.9 | 0.0 | 3.0 | 0.35 | 2.00 | 0 |
| vkd3d L3, 20/20 ms, c 8 ms | token | low | 27.9 | 30.6 | 2.9 | 8.0 | 99.9 | 0.0 | 1.0 | 0.21 | 1.49 | 659 |
| vkd3d L3, 20/20 ms, c 8 ms | token | ultra | 23.0 | 30.0 | 7.7 | 7.5 | 99.8 | 0.1 | 1.7 | 0.08 | 1.02 | 1175 |
| vkd3d L3, 20/20 ms, c 8 ms | token | ultra, pacer holds | 23.6 | 30.0 | 7.1 | 7.5 | 99.8 | 0.1 | 0.6 | 0.08 | 1.02 | 1175 |
| loop, 3 in flight, 20/20 ms | present | off | 29.9 | 32.6 | 0.0 | - | 99.9 | 0.0 | 2.0 | 0.31 | 2.00 | 0 |
| loop, 3 in flight, 20/20 ms | present | low | 28.1 | 30.0 | 2.3 | 4.2 | 99.9 | 0.0 | 2.1 | 0.20 | 2.00 | 641 |
| loop, 3 in flight, 20/20 ms | present | ultra | 22.9 | 28.9 | 7.1 | 6.0 | 99.8 | 0.1 | 1.5 | 0.07 | 1.14 | 1163 |
| loop, 3 in flight, 20/20 ms | present | ultra, pacer holds | 23.5 | 28.9 | 6.5 | 5.9 | 99.8 | 0.1 | 0.9 | 0.07 | 1.24 | 1163 |
| loop, 3 in flight, 20/20 ms | present | naive proportional | 24.9 | 34.0 | 4.4 | - | 99.2 | 0.7 | 4.4 | 0.19 | 1.61 | 1055 |
| loop, 3 in flight, 20/20 ms | present | naive integral | 22.3 | 28.2 | 7.1 | - | 93.8 | 6.1 | 1.9 | -0.00 | 1.26 | 1148 |
| loop, 3 in flight, 20/20 ms, jitter 15% | present | off | 30.1 | 35.8 | 0.0 | - | 99.3 | 0.7 | 2.0 | 0.31 | 2.00 | 0 |
| loop, 3 in flight, 20/20 ms, jitter 15% | present | low | 27.9 | 32.2 | 2.5 | 4.1 | 99.2 | 0.7 | 2.3 | 0.20 | 1.95 | 734 |
| loop, 3 in flight, 20/20 ms, jitter 15% | present | ultra | 24.4 | 31.5 | 5.7 | 5.9 | 98.8 | 1.2 | 3.3 | 0.08 | 1.52 | 966 |
| loop, 3 in flight, 20/20 ms, jitter 15% | present | ultra, pacer holds | 25.1 | 31.5 | 5.0 | 5.6 | 98.8 | 1.2 | 2.5 | 0.08 | 1.64 | 963 |
| loop, 3 in flight, 8/8 ms, c 3 ms | present | off | 11.9 | 13.0 | 0.0 | - | 249.9 | 0.0 | 0.8 | 0.25 | 2.00 | 0 |
| loop, 3 in flight, 8/8 ms, c 3 ms | present | low | 11.8 | 13.0 | 0.1 | 0.7 | 249.9 | 0.0 | 0.7 | 0.23 | 1.99 | 265 |
| loop, 3 in flight, 8/8 ms, c 3 ms | present | ultra | 10.7 | 11.9 | 1.4 | 1.2 | 249.8 | 0.1 | 0.8 | 0.10 | 1.30 | 891 |
| loop, 3 in flight, 8/8 ms, c 3 ms | present | ultra, pacer holds | 10.8 | 11.9 | 1.2 | 1.2 | 249.8 | 0.1 | 0.5 | 0.10 | 1.36 | 891 |
| loop, 3 in flight, 16/22 ms (B slower) | present | off | 32.8 | 35.7 | 0.0 | - | 91.0 | 13.6 | 2.2 | 0.04 | 2.00 | 0 |
| loop, 3 in flight, 16/22 ms (B slower) | present | low | 31.1 | 33.0 | 2.0 | 4.1 | 91.0 | 13.6 | 1.9 | -0.05 | 2.00 | 587 |
| loop, 3 in flight, 16/22 ms (B slower) | present | ultra | 28.1 | 32.9 | 4.3 | 8.2 | 91.0 | 13.6 | 5.7 | -0.15 | 1.72 | 587 |
| loop, 3 in flight, 16/22 ms (B slower) | present | ultra, pacer holds | 28.1 | 32.9 | 4.3 | 8.2 | 91.0 | 13.6 | 5.7 | -0.15 | 1.72 | 587 |
| loop, 3 in flight, 20/20 ms, c 8 ms | present | off | 29.9 | 32.6 | 0.0 | - | 99.9 | 0.0 | 2.0 | 0.31 | 2.00 | 0 |
| loop, 3 in flight, 20/20 ms, c 8 ms | present | low | 27.2 | 29.6 | 2.8 | 3.4 | 99.8 | 0.0 | 1.1 | 0.20 | 1.25 | 665 |
| loop, 3 in flight, 20/20 ms, c 8 ms | present | ultra | 23.2 | 25.6 | 6.8 | 2.6 | 99.8 | 0.1 | 1.2 | 0.07 | 1.00 | 930 |
| loop, 3 in flight, 20/20 ms, c 8 ms | present | ultra, pacer holds | 23.4 | 25.6 | 6.6 | 2.6 | 99.8 | 0.1 | 0.9 | 0.07 | 1.00 | 930 |
| loop, 2 in flight, 20/20 ms | present | off | 22.1 | 27.2 | 0.0 | - | 95.1 | 4.8 | 2.5 | -0.05 | 1.13 | 0 |
| loop, 2 in flight, 20/20 ms | present | low | 22.1 | 27.2 | 0.0 | - | 95.1 | 4.8 | 2.5 | -0.05 | 1.13 | 0 |
| loop, 2 in flight, 20/20 ms | present | ultra | 22.1 | 27.2 | 0.0 | - | 95.1 | 4.8 | 2.5 | -0.05 | 1.13 | 0 |
| loop, 2 in flight, 20/20 ms | present | ultra, pacer holds | 22.1 | 27.2 | 0.0 | - | 95.1 | 4.8 | 2.5 | -0.05 | 1.13 | 0 |
| render thread, game 1 ahead, 20/20 ms | present | off | 40.1 | 41.8 | 0.0 | - | 99.9 | 0.0 | 0.4 | 0.34 | 2.00 | 0 |
| render thread, game 1 ahead, 20/20 ms | present | low | 37.0 | 41.5 | 2.7 | 3.9 | 99.9 | 0.0 | 3.5 | 0.22 | 2.00 | 807 |
| render thread, game 1 ahead, 20/20 ms | present | ultra | 33.0 | 37.6 | 7.2 | 6.0 | 99.7 | 0.2 | 3.6 | 0.06 | 1.10 | 1172 |
| render thread, game 1 ahead, 20/20 ms | present | ultra, pacer holds | 33.3 | 37.5 | 6.5 | 5.9 | 99.7 | 0.2 | 2.2 | 0.06 | 1.24 | 1172 |
| render thread, game on its own fence, 20/20 ms | present | off | 30.8 | 35.0 | 0.0 | - | 99.7 | 0.3 | 2.7 | 0.15 | 1.66 | 0 |
| render thread, game on its own fence, 20/20 ms | present | low | 30.8 | 35.0 | 0.0 | 0.2 | 99.7 | 0.3 | 2.7 | 0.15 | 1.66 | 3 |
| render thread, game on its own fence, 20/20 ms | present | ultra | 30.6 | 35.0 | 0.5 | 5.8 | 99.6 | 0.3 | 3.6 | 0.06 | 1.11 | 1184 |
| render thread, game on its own fence, 20/20 ms | present | ultra, pacer holds | 30.7 | 35.0 | 0.0 | 5.8 | 99.6 | 0.3 | 2.7 | 0.06 | 1.15 | 1184 |
| vkd3d L3, CPU-bound (c 30 ms) | token | off | 30.6 | 34.1 | 0.0 | - | 33.4 | 63.4 | 2.1 | -1.74 | 0.00 | 0 |
| vkd3d L3, CPU-bound (c 30 ms) | token | low | 30.6 | 34.1 | 0.0 | - | 33.4 | 63.4 | 2.1 | -1.74 | 0.00 | 0 |
| vkd3d L3, CPU-bound (c 30 ms) | token | ultra | 30.6 | 34.1 | 0.0 | - | 33.4 | 63.4 | 2.1 | -1.74 | 0.00 | 0 |
| vkd3d L3, CPU-bound (c 30 ms) | token | ultra, pacer holds | 30.6 | 34.1 | 0.0 | - | 33.4 | 63.4 | 2.1 | -1.74 | 0.00 | 0 |

The polled-completion option of the model (`Cfg::poll_ns`) changes only what the accounting is told, not the
trajectory, so it does not change this table; it is exercised by the test `latency: a frame that finishes while the
head is held ...` (uneven cards, about half the frames finish behind a held head: without polling `queue` is 0 and
every such frame is `blind`; with a 1 ms poll `queue` is within 1 ms of the truth for every frame).

### 9.2 The pacing lane's model (`tests/bench/pace_model.h`): gate at the frame-latency token (site `token`, not buildable yet)

Its game thread, vkd3d-proton queue worker with chunked submits, P1's records and present thread, in-order GPU queues,
the PCIe link, VRR or FIFO display and the real P7 pacer, 3000 frames per run, scenarios as in
`background/pacing-study.md` section 3 (same seeds). "as specified" is P1's order; "own queue + copy-in first" is the
study's recommended pipeline. "pacer holds gated" = no is variant X of section 6, yes is variant H. Age = release minus
the game's frame start; "eligible" = when the image may be scanned out (copy-in and present signal complete on A),
minus the start: the point closest to the screen either model has. `lat2` rows (the gate never acts, `no_queue`,
identical to off) are omitted. This model has no `present`-site scenario.

| scenario | pipeline | gate | pacer holds gated | fps | age p50 ms | age p99 ms | eligible p50 ms | release ft p99 ms | alt idx | gated |
|---|---|---|---|---|---|---|---|---|---|---|
| g90 | as specified | off | - | 86.7 | 35.31 | 42.29 | 48.78 | 14.81 | 0.185 | 0 |
| g90 | as specified | low | no | 86.7 | 31.99 | 36.08 | 48.02 | 16.88 | 0.265 | 1915 |
| g90 | as specified | ultra | no | 86.6 | 26.87 | 35.83 | 38.96 | 20.92 | 0.538 | 2723 |
| g90 | as specified | ultra | yes | 86.6 | 28.01 | 35.46 | 40.32 | 14.72 | 0.179 | 2757 |
| g90 | own queue + copy-in first | off | - | 87.0 | 36.22 | 43.14 | 36.22 | 14.85 | 0.198 | 0 |
| g90 | own queue + copy-in first | low | no | 87.0 | 33.50 | 37.29 | 33.50 | 15.58 | 0.216 | 1544 |
| g90 | own queue + copy-in first | ultra | no | 87.0 | 32.08 | 37.65 | 32.08 | 21.72 | 0.546 | 2098 |
| g90 | own queue + copy-in first | ultra | yes | 87.0 | 32.18 | 36.98 | 32.18 | 14.85 | 0.196 | 2138 |
| g144 | as specified | off | - | 136.1 | 22.41 | 27.01 | 31.16 | 9.46 | 0.180 | 0 |
| g144 | as specified | low | no | 136.1 | 20.39 | 23.00 | 30.73 | 10.95 | 0.250 | 1979 |
| g144 | as specified | ultra | no | 136.0 | 17.17 | 22.41 | 24.55 | 13.17 | 0.544 | 2709 |
| g144 | as specified | ultra | yes | 136.0 | 17.91 | 22.41 | 25.72 | 9.45 | 0.179 | 2709 |
| g144 | own queue + copy-in first | off | - | 136.4 | 23.48 | 28.05 | 23.48 | 9.47 | 0.200 | 0 |
| g144 | own queue + copy-in first | low | no | 136.4 | 21.81 | 24.22 | 21.81 | 9.48 | 0.201 | 1493 |
| g144 | own queue + copy-in first | ultra | no | 136.4 | 21.71 | 25.44 | 21.71 | 13.80 | 0.328 | 1609 |
| g144 | own queue + copy-in first | ultra | yes | 136.4 | 21.68 | 24.18 | 21.68 | 9.47 | 0.200 | 1661 |
| bslow | as specified | off | - | 119.4 | 26.54 | 31.77 | 30.96 | 10.92 | 0.201 | 0 |
| bslow | as specified | low | no | 119.4 | 24.60 | 27.39 | 28.89 | 10.92 | 0.202 | 1488 |
| bslow | as specified | ultra | no | 119.4 | 24.60 | 27.39 | 28.89 | 10.92 | 0.202 | 1486 |
| bslow | as specified | ultra | yes | 119.4 | 24.60 | 27.39 | 28.89 | 10.92 | 0.201 | 1504 |
| bslow | own queue + copy-in first | off | - | 119.4 | 27.13 | 32.35 | 27.13 | 10.92 | 0.201 | 0 |
| bslow | own queue + copy-in first | low | no | 119.4 | 25.18 | 27.97 | 25.18 | 10.92 | 0.202 | 1488 |
| bslow | own queue + copy-in first | ultra | no | 119.4 | 25.20 | 30.45 | 25.20 | 16.23 | 0.254 | 1445 |
| bslow | own queue + copy-in first | ultra | yes | 119.4 | 25.17 | 27.97 | 25.17 | 10.92 | 0.201 | 1538 |
| x3 | as specified | off | - | 128.0 | 23.85 | 29.01 | 34.02 | 10.01 | 0.182 | 0 |
| x3 | as specified | low | no | 128.0 | 21.63 | 24.17 | 33.51 | 11.47 | 0.258 | 1955 |
| x3 | as specified | ultra | no | 127.9 | 18.35 | 24.05 | 27.38 | 14.17 | 0.522 | 2677 |
| x3 | as specified | ultra | yes | 128.0 | 19.04 | 24.04 | 28.47 | 10.01 | 0.181 | 2686 |
| x3 | own queue + copy-in first | off | - | 128.4 | 25.93 | 30.76 | 25.93 | 10.02 | 0.200 | 0 |
| x3 | own queue + copy-in first | low | no | 128.4 | 24.21 | 26.76 | 24.21 | 10.02 | 0.201 | 1494 |
| x3 | own queue + copy-in first | ultra | no | 128.4 | 24.21 | 26.83 | 24.21 | 10.08 | 0.204 | 1495 |
| x3 | own queue + copy-in first | ultra | yes | 128.4 | 24.21 | 26.76 | 24.21 | 10.02 | 0.200 | 1499 |
| cpu | as specified | off | - | 111.0 | 15.95 | 18.38 | 19.26 | 18.30 | 1.394 | 0 |
| cpu | as specified | low | no | 111.0 | 15.95 | 18.38 | 19.26 | 18.30 | 1.394 | 0 |
| cpu | as specified | ultra | no | 111.0 | 15.95 | 18.38 | 19.26 | 18.30 | 1.394 | 0 |
| cpu | as specified | ultra | yes | 111.0 | 15.95 | 18.38 | 19.26 | 18.30 | 1.394 | 0 |
| cpu | own queue + copy-in first | off | - | 111.0 | 16.49 | 18.94 | 16.82 | 18.83 | 1.289 | 0 |
| cpu | own queue + copy-in first | low | no | 111.0 | 16.49 | 18.94 | 16.82 | 18.83 | 1.289 | 0 |
| cpu | own queue + copy-in first | ultra | no | 111.0 | 16.49 | 18.94 | 16.82 | 18.83 | 1.289 | 0 |
| cpu | own queue + copy-in first | ultra | yes | 111.0 | 16.49 | 18.94 | 16.82 | 18.83 | 1.289 | 0 |
| fifo165 | as specified | off | - | 135.9 | 22.38 | 26.84 | 30.71 | 9.41 | 0.181 | 0 |
| fifo165 | as specified | low | no | 135.9 | 20.72 | 23.12 | 29.90 | 10.65 | 0.239 | 1853 |
| fifo165 | as specified | ultra | no | 135.9 | 17.31 | 22.75 | 23.78 | 13.39 | 0.516 | 2639 |
| fifo165 | as specified | ultra | yes | 135.8 | 18.06 | 22.46 | 24.99 | 9.44 | 0.181 | 2657 |
| fifo165 | own queue + copy-in first | off | - | 136.1 | 23.52 | 27.89 | 23.52 | 9.49 | 0.200 | 0 |
| fifo165 | own queue + copy-in first | low | no | 136.1 | 21.87 | 24.08 | 21.87 | 9.49 | 0.201 | 1507 |
| fifo165 | own queue + copy-in first | ultra | no | 136.1 | 21.81 | 25.08 | 21.81 | 13.47 | 0.291 | 1611 |
| fifo165 | own queue + copy-in first | ultra | yes | 136.1 | 21.79 | 24.08 | 21.79 | 9.49 | 0.200 | 1652 |

### 9.3 Reading it

Release age and the eligible point side by side, pacing lane's model, p50 reduction against `off` (ms):

| pipeline | mode | g90 | g144 | x3 | fifo165 | bslow |
|---|---|---|---|---|---|---|
| as specified | low, at release | 3.3 | 2.0 | 2.2 | 1.7 | 1.9 |
| as specified | low, at eligible | **0.8** | **0.4** | **0.5** | **0.8** | 2.1 |
| as specified | ultra (pacer holds), at release | 7.3 | 4.5 | 4.8 | 4.3 | 1.9 |
| as specified | ultra (pacer holds), at eligible | 8.5 | 5.4 | 5.6 | 5.7 | 2.1 |
| own queue + copy-in first | low (release = eligible) | 2.7 | 1.7 | 1.7 | 1.7 | 2.0 |
| own queue + copy-in first | ultra (pacer holds) (release = eligible) | 4.0 | 1.8 | 1.7 | 1.7 | 2.0 |

- **`low` in the as-specified pipeline saves under 1 ms where the image can reach the screen** (0.4-0.8 ms at the
  eligible point in the four even scenarios), although it saves 1.7-3.3 ms at the release: the frame is released
  earlier, then waits longer behind A's work for its copy-in. `ultra` saves at least as much at the eligible point as at
  the release there. In the recommended pipeline the two points coincide. The layer's `k2rel` and `saved_us_avg` end at
  the release and cannot show this; `k2img` / `post` (section 7) can.
- All of section 9.2 is the **token** site, which cannot be built yet. The **present** site (the only buildable one,
  opt-in) is evaluated only in this lane's model (9.1): for a frame loop with three frames in flight, `ultra` lowers age
  p50 by 23 % at 20/20 ms (29.9 -> 22.9 ms), 19 % at 15 % jitter, 22 % with `c` 8 ms, 14 % with B slower (16/22 ms) and
  10 % at 8/8 ms; `low` by 1-9 %. A loop that already allows only two frames in flight is left alone (`no_queue`).
- Token site, own model, `ultra`, GPU-bound: age p50 lower by 1.8 % (B slower, 16/22 ms: 34.0 -> 33.4; its mean falls
  3.5 ms) to 26 % (20/20 ms), 19 % at 8/8 ms. Pacing lane's model: 4.3-7.3 ms of age p50 (variant H) in the as-specified
  pipeline, 1.7-4.0 ms in the recommended pipeline, 1.9 ms with B 15 % slower; frame rate within 0.1 %.
- At a render thread's present (site `present`, which is why it is opt-in): 7.2 ms saved when the game thread is held
  by the render thread, 0.5 ms (and a worse animation error, 2.7 -> 3.6 ms) when the game thread runs on its own fence.
  `SiteProbe` passes in both.
- The gate's own `saved_us_avg` is not a measurement: against the true mean reduction it reads 11.0 for 3.5 ms (B
  slower), 8.2 for 4.3 ms (loop, B slower), 5.8 for 0.5 ms (render thread on its own fence), 2.6 for 6.8 ms (loop, `c`
  8 ms) and 8.6 for 4.3 ms (`low`, 20/20 ms); it is within 25 % only in the even, gated-every-frame `ultra` rows (the
  unit test checks that much on the vkd3d-shaped `c` 8 ms case). The earlier claim "within a factor of two" did not
  hold in general and is withdrawn.
- Frame-rate cost in both models: at most 0.4 % (`ultra`, 15 % service jitter); 0.1 % or less elsewhere. Both models
  give a frame's whole GPU work at (own model) or soon after (pacing model, chunked) its first submit; a game whose first
  submit is small and whose bulk comes later could idle a card the gate does not see (section 10).
- That model found two defects of the first version, both fixed: a spacing delay allowed to idle the card repeated
  every frame there and cost 3-5 % of frame rate (spacing now never pushes a first submit past the moment the card is
  free); and a card without any observed completion had its prediction chained from nothing (now predicted from its
  latest frame alone).
- The interval cap and the 20 ms absolute cap bind often: at 50 ms per frame, with B slower than A, and on one card's
  frames in the pacing lane's model. They are the brief's bounds; raising them is a two-card decision.
- The naive gates (own model) show what the structure prevents: the proportional one swings its delay by about its own
  mean from one frame of a card to the next (oscillation index 0.5-1.2 against this gate's 0-0.25) and loses on p99;
  the integral one winds up past zero queue and idles the cards 4-9 % (frame rate 4-9 % lower).
- A game that already starts just in time (loop with 2 in flight, `lat2`) and a CPU-bound game are left exactly as they
  were (`no_queue`; bit-identical traces, unit-tested in the own model, equal rows in the other).
- Variant X of section 6 raises the alternation index in every GPU-bound scenario of the pacing lane's model (0.18 ->
  0.52-0.54 as specified; up to 0.55 in the recommended pipeline); variant H keeps it at the pacer's level.

What the models leave out, any of which can change these numbers: real fence-observation delays and wake-ups, other
threads' submits, compositor back-pressure, the game's real input-sampling point, a first submit that carries little of
the frame's work (own model), and the vkd3d token mapping (`L` is known exactly in both models).

## 10. What only two cards and a real game can settle

- Whether the gate's estimates (`svc_*_us`, `ck_us`) are stable on real fences and a real game's frame structure, and
  whether `starved` stays near zero; the real frame-rate cost (`releases` per second with `WDB_AFR_LATENCY=off` against
  `ultra`, same scene) next to the gate's own `cost_pm`, which is measured at each frame's first submit and cannot see a
  card idle between a small first submit and the bulk of the frame.
- Whether frames feel younger: nothing in the layer measures input-to-photon. Only an external measurement (a camera or
  a photodiode on a click, LDAT-style) with the gate off and on can say so, and it includes the compositor and scan-out,
  which no `AFR_LAT` field contains. Inside the layer, `k2img` (off against on) is the closest figure, not `k2rel` and
  not `saved_us_avg`.
- vkd3d-proton: the token site (needs P5's `S_complete` detection), the learnt `L`, and whether Darktide's main thread
  (input) is held by the render thread's `Present` (it keeps the simulation at most one frame ahead, vkd3d-frame-structure
  4.3) so that delaying the token reaches the input sample at all.
- For any game run with `WDB_AFR_LATENCY_SITE=present`: that its frame loop really presents (the probe only rules out
  the obvious contradictions), and that no application thread stalls on the present queue's lock during the gate's
  sleep (frame-time spikes on worker-heavy scenes, off against on).
- The gate/pacer variant (section 6): smoothness against age with both cards, `WDB_AFR_PACE=auto` and `ultra`.
- Whether the A frames' service time is visible at all in the GPU-bound steady state (DeferA records with the forward
  fence) or the gate runs on S_B alone; whether `unready` (inline A frames) dominates `AFR_LAT` on real runs, in which
  case B-only age figures are what the monitor should show; how many frames stay `blind` with the 1 ms polling.
- lavapipe can prove only ordering and bounds: with `WDB_AFR_LATENCY=ultra`, `WDB_AFR_LATENCY_SITE=present` and
  `WDB_TEST_PACE_FORCE=1` on the single-threaded smoke scenarios, `AFR_GATE site=present` after 64 presents,
  `delay_us_max <= 20000`, no hang, every scenario's pixel checks green, and no `AFR_LAT` / `AFR_GATE` line in mirror,
  `exec=both` or AFR-off logs.

## 11. Open items for the lead

1. The gate/pacer variant (section 6): H (pacer may hold gated frames; no P7 change; the lane's recommendation) or X
   (the brief's rule; costs smoothness in both models, needs the P7 interface change). Decide before integration.
2. The pacing study's pipeline findings (own A present queue, copy-in before the hold) move the present thread's
   timestamps (`t_xfer_*` around the copy-in, `a_work` false for B frames whose copy-in completed before the release);
   section 4.3 is written against P1 as specified. In that pipeline `low` keeps its release-age saving at the eligible
   point; in P1's it does not (section 9.3).
3. P1 change for honest `queue` figures: the present thread polls queued records' fences at about 1 ms (section 4.3).
   Without it, drop `baconator.lat_queue_b_avg` and read `render` as "render or queue".
4. The gate does nothing by default for any game until the token site exists (vkd3d) or a user opts into `present`.
   Whether to ship the knob before the token site is a product decision.
5. The modes' constants (`low_q_pm 250`, `ultra_q_pm 62`, `min_margin 0.5 ms`, `cap 20 ms`, spacing `alpha 0.9`, poll
   1 ms, sleep slice 2 ms, probe 64 presents) are defaults chosen from the models; like the pacer's, they are not knobs
   and the two-card day should measure them.

## 12. Wave 3: the token site as built, and the first run on hardware (2026-11-18)

Lane `p8-token`. Built as section 4.4 says, with these differences:

- **The detection.** The gate reads `Tracker::frame_end()` (P5's frame-end detection). With `WDB_AFR_REPORT` off the tracker runs
  alone as `MDev::fend` (made in `dep::device_created` when `WDB_AFR_LATENCY` is on and `WDB_AFR_LATENCY_SITE` is `auto` or
  `token`; fed only by the submits' timeline signals, `present_fend` and the semaphore waits; no `AFR_DEP` line, no registry, no
  command buffer log; freed by `dep::device_free` after the final `AFR_GATE` line). `present_fend` is unit-tested against
  `present()` on the same frames.
- **The wait.** `sync.cpp wait_semaphores`, after a satisfied wait and its P4 / P10 bookkeeping, calls `afr::gate_token`: one
  semaphore, the frame-end one, from the detected waiter thread, a value above the last token's (`gate::is_token_wait`). Then
  `decide(v + L)` and the present site's sleep (`gate_sleep_and_start`, shared): I and 20 ms, 2 ms slices, `gate_epoch`, A lost.
- **L** is learnt per section 4.4 (`gate::TokenMap`, mode of 8; relearnt after a swapchain is replaced; `token_warmup` counts the
  waits it could not map yet).
- **The site rule** (`gate::choose_site`, `token_refusal`). `token` (new knob value): any engine but DXVK once a frame end and
  its waiter are known. `auto`: `token` only when the detection is confident (one candidate, 8 rising waits by the waiter, and a
  waiter that is **not** the presenting thread), `none` otherwise; `auto` never chooses `present` (DECISIONS 25 keeps `present`
  opt-in; the wave's brief asked for "present otherwise", which ruling 25 rules out). The presenting-thread exclusion follows P5's
  finding that vkd3d-proton under lavapipe waits on its completion timeline from the queue thread that also presents: there the
  wait is a submission thread's, and delaying it holds work built from input already sampled, as at that engine's present.
- `AFR_GATE` appends `token_waits token_held token_warmup token_L fend fend_cand fend_waiter fend_waits`. `AFR_LAT` is unchanged:
  a token start is the frame's start for `s2rel`, like a present-site start.
- `wdb_smoke --token`: the afr frame loops signal `k + 1` on a timeline in an empty batch right before each present and wait for
  `k + 1 - depth` at the top of frame k (the frame-end shape `pre`, the waiter the presenting thread). `--load <n>` repeats each
  frame's clear (or quad) n times with the same pixels. Bench 17.6 (`token` knob: site token, `fend_waiter=same`, `token_L=2` on
  afr_deep, delays <= 20 ms, no `AFR_DEP` line) and 17.7 (`auto`: `site_why=waiter_presents`, no decision).

### 12.1 RTX 5080, one card as both devices

`WDB_TEST_SAME_DEVICE=1`, exec=owner, pattern ab, `WDB_AFR_LATENCY=ultra` for the gated rows, depth 2 (default), FIFO, the same
`wdb_smoke --token` loop in every row (only the knob differs). AFR_LAT figures are from the destroy line (whole run; the
histogram buckets are coarse, about 1/16 of the value). "dur" is the scenario's own time for the run (frames include setup).

| run | site | frames | dur ms | k2rel_a p50/p99 us | k2rel_b p50/p99 us | c2rel_b p50/p99 us | k2img_b p50 us | gated / decisions | delay p50/max us | why mostly |
|---|---|---|---|---|---|---|---|---|---|---|
| afr_fullsize, load 3000 (depth 1) | off | 300 | 3609 | - | 8704/9991 | 8704/9980 | 11264 | - | - | - |
| | present | 300 | 3518 | - | 10240/10240 | 10240/10240 | 11264 | 0/237 | 0/0 | no_queue |
| | token | 300 | 3568 | - | 8704/10240 | 8704/10240 | 11600 | 0/283 | 0/0 | no_queue |
| afr_deep, load 600 (depth 3) | off | 600 | 5609 | 9728/12963 | 5120/13312 | 5120/13312 | 8704 | - | - | - |
| | present | 600 | 5649 | 9728/14782 | 7168/11264 | 7168/11264 | 8704 | 0/537 | 0/0 | no_queue |
| | token | 600 | 5769 | 8704/13384 | 5120/12288 | 5120/12288 | 8192 | 0/583 | 0/0 | no_queue |
| afr_deep, load 600, repeat | off | 600 | 5599 | 12800/17133 | 5120/10240 | 5120/10240 | 6400 | - | - | - |
| | present | 600 | 5609 | 9728/20228 | 5120/11776 | 5120/11776 | 8192 | 0/537 | 0/0 | no_queue |
| | token | 600 | 5779 | 8704/15215 | 7168/11776 | 7168/11776 | 8704 | 0/583 | 0/0 | no_queue |
| afr_deep, load 1500 | off | 400 | 6173 | 29696/41716 | 27648/40960 | 27648/40960 | 51200 | - | - | - |
| | present | 400 | 6232 | 28672/40906 | 26624/40960 | 26624/40960 | 51200 | 26/337 | 3712/6225 | no_queue, no_slack |
| | token | 400 | 6172 | 29696/40960 | 28672/40960 | 27648/40960 | 51200 | 53/383 | 2304/7450 | no_queue, no_slack |
| afr_deep, load 1500, repeat | off | 400 | 6233 | 29696/40885 | 27648/40960 | 27648/40960 | 51200 | - | - | - |
| | present | 400 | 6174 | 29696/42370 | 27648/40960 | 27648/40960 | 51200 | 16/337 | 2560/7708 | no_queue |
| | token | 400 | 6171 | 29696/40960 | 27648/38912 | 27648/38912 | 53248 | 37/383 | 1664/5379 | no_queue, no_slack |
| afr_deep, load 3000 | off | 300 | 8314 | 55296/73728 | 57344/69632 | 55296/69632 | 98304 | - | - | - |
| | present | 300 | 8343 | 53248/75781 | 47104/73728 | 47104/73728 | 98304 | 23/237 | 6656/12155 | no_queue, no_slack |
| | token | 300 | 8363 | 57344/75519 | 59392/77824 | 59392/77824 | 98304 | 10/283 | 1728/9478 | no_queue |

What it shows: the token site works end to end on the real driver (the detection finds the loop's timeline in 8 frames
without the recon, `fend_waiter=same`, `token_L=2` at depth 3 and 0 at depth 1, every token wait recognised, delays bounded,
every scenario green, no device loss; the kernel log shows only the NVRM "VA Space alloc failed" line every device creation
on this machine logs, from the bda_replay probe). The frame-rate cost of either site is within run-to-run
noise (dur within 1 %, the gate's own `cost_pm` 0-1). Frame age with the gate on is not measurably different from off at any
load: the gate seldom acts (4-14 % of decisions at loads 1500 and 3000, none at 600 or with depth 1).

What it does not show, and why: one card renders both devices' frames in turn, so the gate's model (two cards, each free when
its own previous frame completes) does not hold. Each device's measured service (`svc_a` about 26 ms, `svc_b` about 22 ms at load
1500) includes the other device's interleaved work, and the predicted free moment of "card B" is wrong by the other device's
frame; the queue estimate (`qn`) is mostly not positive, so the gate keeps to `no_queue` / `no_slack`, which is the safe answer.
At load 600 and with afr_fullsize (depth 1) the loop is display-bound (FIFO at the virtual output's 120 Hz) or already waits for
its previous frame, so no queue exists to remove. The two-card machine is the measurement that matters (section 10).
