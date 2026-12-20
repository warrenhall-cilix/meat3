# Pacing study: AFR frame pacing in a model of the Stage 2b present pipeline (2026-11-17)

> **Every number in this document is a model output.** Nothing here was measured on a GPU or a display. The numbers
> come from `wdb/tests/bench/pace_sim` (a discrete-event model of the pipeline Stage 2b specifies: section 1). The model
> drives the layer's own pacer (`src/layer/mirror/afr_pace.h`, merged from `s2b-p7-pacer-twin` at 31e2f13) through its
> real interface with an injected clock. Treat the results as hypotheses for the two-card day, ranked by how much they
> change. Where the model rests on a fact that was not checked on hardware, the text says so.

> **Wave 2 update (2026-11-18, present lane).** `afr_pace.h` now carries the fixes for D1-D5 (section 9) and DECISIONS
> 24's constants (`alpha_pm` 950, `ema_shift` 2; `gpu_bound_pm` 1100), and the application cadence `c_app` is sampled over
> a pair of present intervals (a weight of 1/4 on single intervals swung across the GPU-bound threshold on bunched pairs).
> Every table of sections 4, 4.1, 6, 7, 7.1, 7.2, 8.1, 8.2 and F4's threshold table was re-run with that header (`pace_sim`
> at the lane's commit) and replaced: **those numbers are model outputs of the fixed header.** The release-reason table
> gained a `display_bound` column (D3). Rows of the `none`, `oracle` and `research` policies did not change (they do not use
> the header). Not re-run: the traces of section 5 (F2, F3, F4, F5 still show the first run's header; F4 is the defect that is
> now fixed, F5's `late` / `cpu_bound` counts now read `display_bound`), 8.3 and 8.4 (unchanged: they pass their constants
> explicitly or do not use the pacer), and the prose figures quoted in sections 0 and 7.1, which are the first run's unless
> marked "wave 2". Headline, wave 2: with the recommended structure (own queue, copy-in first, gate) the real pacer's mean
> alternation over 26 scenarios is 0.114 (first run, header defaults: 0.205; first run with 950 / 2: 0.150), mean age p50
> 0.87 ms below none, the same 2 scenarios worse than none (`mailbox`, `lat2`); `aslow40` is paced (0.117 against none's
> 0.765). On the pipeline as specified the pacer still rescues nothing (18 of 27 worse than none: the structural finding 1
> stands). With an own queue but P1's order 6 scenarios are now worse than none (first run 4), which again argues for the
> copy-in before the hold together with the own queue.

Inputs: `ARCH.md` D2 and D7, `DECISIONS.md` item 20, `P7-pacer-twin-icd.md` part A and its critique, `P1-present-thread.md`
and its critique, `background/pacing-and-prior-art.md` (sections 2-6, 9, 10) and `background/vkd3d-frame-structure.md`.

## 0. Findings the lead must act on

1. **As specified, a deferred present on A's graphics queue pairs frames, and holding it makes that worse.** P1 submits
   the copy-in and the real `vkQueuePresentKHR` on the application's present queue, which on RADV is the single graphics
   queue (research 5.1). A semaphore signal in `vkQueueSubmit` covers every command submitted earlier on that queue
   (Vulkan's first synchronisation scope for signal operations). Mesa's present signals the image through such a submit,
   and RADV ties an empty batch's signal to the queue's last submission (vkd3d-frame-structure 4.3). A frame that the
   present thread presents late therefore becomes visible only after **all A work the game has already submitted for
   later frames**. At frame latency 3 that is a frame or more of A work. In the model, the B frame and the next A frame
   become visible at almost the same moment. The panel then shows them as pairs (VRR: 6.06 ms apart at the 165 Hz cap,
   then a long gap). The median frame age rises by about 12 ms (`g144`: 35.4 ms against 23.1 ms with an own queue,
   section 4, trace F1). Holding makes it worse: holding an A frame pushes it behind the *next* A frame's work as well
   (`bslow` +6.6 ms, `slower` +9.7 ms of median age, alternation unchanged; F2).
   The claim is structural, and it has assumptions: one in-order graphics ring on A; GPU-bound play; A's queue not empty
   when the present thread releases (the game has already submitted later A work, which is what render-ahead means). Under
   those, B frame n cannot be eligible before A finishes the work queued ahead of its copy-in, which in AFR is A's own
   frame n+1. No release time changes that while the policy keeps the game's render-ahead depth. **The oracle is not
   evidence for this.** On the graphics queue it is not a bound: it loses to `none` on throughput and age (`g144` 118 fps
   and 42.1 ms against 136 fps and 35.4 ms), because every later release lands behind more A work. A policy that instead
   throttles the game so A's queue drains was only partly explored: the oracle with the 9.4 gate on the graphics queue
   (which throttles the game through its holds) cuts `g144`'s age to 30.1 ms but loses 12 % of throughput and raises
   alternation to 0.49 (section 4.1). The game at frame latency 1 (A's queue drains every frame) is not paired (alternation
   0.116) but renders 65 fps, one card's rate. No throttling policy that keeps both cards busy *and* drains A's queue was
   built; the structural argument says it would need A to wait for B's present, which is the one-card rate.
   Fix: issue the copy-in and the real present from an A queue that carries none of the game's frame work (section 6).
   Whether RADV can present from a compute queue, or whether a transfer queue plus a present on a
   second queue keeps the order (F12), is **not verified**. It is the first thing to check on one card: `vulkaninfo`
   per-family surface support, then a present from a compute queue while the graphics queue holds 20 ms of work.
2. **P1 copies the frame in after the hold; research 9.1 copies it in before the hold. Change the order only together
   with finding 1.** With P1's order, a B frame reaches the screen one copy-in (`X_in`) after the release the pacer
   metered, which eats the hold. `x3` with an own queue: the pacer's own release alternation is 0.20, the display's is
   unchanged at 0.445 (F3). With an own queue, copy in, wait for the copy-in fence (that is `t_ready`), then pace, then
   present. **On the graphics queue the same change is the worst variant the model tried** (section 6, "copy-in before
   the hold (gfx queue)": worse than none in 22 of 27 scenarios, +5.44 ms mean median age, 4.13 ms mean hold, against 17
   and +1.02 ms for P1 unchanged): the copy-in then waits behind A's queued frame work *before* the pacer sees the frame.
   If finding 1's check shows that no queue without the game's work can present, keep P1's order.
3. **With both fixes and the delay-only completion gate (research 9.4), the real pacer works as designed.** Over 26
   scenarios (`mailbox` left out of the means: F7) the mean alternation index falls from 0.459 to 0.205, the mean of the
   per-scenario median ages falls by 0.86 ms, and throughput is unchanged except `lat2` (-3.7 %, F6); 25 of 27 scenarios
   are no worse than no pacing (section 6). The residual is the 45/55 split that alpha 0.9 leaves by construction. The
   oracle shows the gap is the rule, not the model: over the 17 scenarios where it keeps none's throughput and the panel
   is not the limit, its mean alternation is 0.036 (real 0.246, none 0.549) at 0.6 ms less median age than none (real
   1.0 ms less). Section 7.1 gives the means and names what each leaves out. Caveat: the own queue is modelled as a free
   engine. A real compute-queue copy-in shares A's memory bandwidth and compute units; a crude sensitivity run that
   charges half or all of each copy-in to A's graphics queue as well changes nothing material (section 7.2), but the model
   cannot say how a real overlap behaves.
4. **Defect in the header (fixed in wave 2): when A is the slower card (by about 25-30 % or more), the pacer never left
   warm-up** (section 9, D1). B's fence is always signalled by the time the present thread reaches it, so B never gets an exact
   sample. The upper-bound path only ever lowers `S_B`, so `samples_[1]` stays below 8 and every frame is released
   `warmup` for the whole run. A carries the copy-ins, the compositor and the desktop, so this case is plausible.
5. **The pacer's statistics measure the release, not the display.** As specified, `alt_pm` would read about 185 in
   `g90` while the screen shows 0.948 (pairs). An `AFR_PACE` line cannot show defect 1 at all (F8). Release-time
   statistics need a display-side time (`t_shown` from present timing / present wait on A, research 10.2), or at least
   the copy-in completion.
6. **Display-bound runs are misread and cost latency the pacer could remove.** When the panel is the limit (VRR capped
   at 165 Hz, FIFO below the pair's rate), the pacer reports `late` and `cpu_bound` for most frames. `late` would then
   fail research 10.5's "late = 0" criterion in a healthy run. Frame age is about twice the oracle's: `fifo60` 110 ms
   against 59 ms, `g200` 38 ms against 18 ms. Each record of deferred-present depth adds a swapchain image and, when
   display-bound, a refresh of age: at 60 Hz FIFO, one card shows 83 ms, AFR depth 1 94 ms, depth 2 110 ms (section 8.4).
   A display-rate limiter through the 9.4 gate is the lever.
7. **The 9.4 gate is worth having, with one exception.** With an own queue it turns 4 "worse than none" scenarios into
   1 (`mailbox`, an artefact explained in F7) and lowers the median age. At frame latency 2 it costs 3.7 % of throughput (`lat2`). Keep it behind a knob, on by
   default only once the depth histogram shows the game runs at latency 3.
8. **Constants** (section 8; they matter only once findings 1 and 2 are fixed): `alpha_pm` 950 with `ema_shift` 2, as a
   pair (alternation 0.205 to 0.150 over 26 scenarios; median age 0.07 ms higher than the defaults, still 0.79 ms below
   none; the same 2 worse scenarios). `ema_shift` 2 alone: after a scene change that halves the GPU time, I settles in 34
   frames instead of 66, with 1.5 % instead of 5.5 % of frames lost meanwhile. Keep `gpu_bound_pm` at 1100: 1000 is too
   tight (alternation 0.312), and 1250 is not free. It measured the same as 1100 with the other defaults, but combined with
   `alpha_pm` 950 and `ema_shift` 2 it makes `long` lose 3 % of its frame rate (129.9 to 126.0 fps; 1500: 124.6), so the
   earlier recommendation of 1250 is withdrawn. `outlier_mult` 3, `max_interval_ns` 100 ms and `late_mult` 2 had no
   measurable effect in any scenario: keep them. The `next_ready` bypass had no effect with the fixes in place.

## 1. The model

`wdb/tests/bench/pace_model.h` (header; the simulator, the measures and four policies); `wdb/tests/bench/pace_sim.cpp`
(scenarios, tables, sweeps, traces); `wdb/tests/unit/test_pace_model.cpp` (conservation tests on the model). Plain
C++20, no Vulkan; the tool uses the standard library and libm freely (it is not layer code).

Per frame n, owner `n % 2` (pattern `ab`, frame 0 on A), or every frame on A for the one-card baseline:

| Actor | Modelled as |
|---|---|
| Game thread | Starts frame n, spends `cpu(n)`, issues its command lists in 4 submits spread from 25 % to the end of the CPU frame, calls Present, then blocks until present `n-(L-1)` is complete (vkd3d-proton's frame latency `L`, default 3; vkd3d-frame-structure 4.3). |
| vkd3d-proton's queue worker | One thread forwarding submits and present callbacks in order (research 4.2). A present acquires an image (blocks while all are held), submits the backbuffer blit on the owner, calls the layer's `vkQueuePresentKHR` (`t_boundary`), then submits the empty "complete" signal. |
| Layer, application side (D2, P1 1.1/1.3) | An A frame with nothing queued is presented inline. Any other frame waits for headroom (records < depth), then becomes a record: B gets a copy-out after its blit, with a fence; A gets the forward submit, whose fence is its ready time. The "complete" signal reaches both devices, so the game sees frame n complete when all work submitted before it is done on both cards (research 4.3). With the gate, it also waits for `release(n)` (research 9.4). |
| Present thread (P1 1.4, P7 A5.3) | One thread, records in FIFO order. Waits for the record's fence (`sample_ok` when it actually waited, critique 4). On the memcpy rung it then does the host copy. It asks the policy for a release time and holds, re-deciding whenever a record is pushed (`next_ready` from the next record's fence). At release it submits the copy-in and the real present, calls `on_release`, and pops the record (critique 1). |
| GPUs | In-order queues: a job submitted at t starts at `max(t, end of the previous job)`. A frame's GPU time is drawn per frame (relative standard deviation 5 %, optional long frames, hitches, heavy-frame patterns, a step change). The non-owner runs a 0.1 ms xfer variant per frame (D4); the owner runs a 0.1 ms blit. |
| Present signal | The real present's image is eligible when its copy-in (B) and the present's own signal complete. On the **graphics** queue (as specified) that signal waits for every A job submitted before it. On an **own** queue it waits only for the frame's fences. |
| Display | In-order. FIFO at a fixed refresh: one flip per vertical blank, no drops. MAILBOX: the newest eligible frame per blank; older queued frames are dropped. VRR within [48 Hz, 165 Hz]: a flip as soon as the frame is eligible and one 165 Hz frame time after the previous scan, with low-framerate repeats below 48 Hz. An image is held from its acquire until a later frame is shown or it is dropped; images = 3 + depth (P1 1.7). |
| Transfer | 1440p RGBA8 is 14.7 MB. PCIe 5.0 x8 is 31.5 GB/s raw; 80 % usable (research 5.3's ratio) is 25.2 GB/s, 0.59 ms per crossing. Two passes: B writes host memory (copy-out, on B) and A reads it (copy-in, on A). One pass: the copy-in is a local copy. Table below. The `xN` scenarios set the total directly. |

| frame | bytes/px | MB | one crossing (ms) | two passes: out + in (ms) | one pass: out + local in (ms) |
|---|---|---|---|---|---|
| 2560x1440 | 4 | 14.7 | 0.59 | 1.17 | 0.62 |
| 2560x1440 | 8 | 29.5 | 1.17 | 2.34 | 1.24 |
| 3840x2160 | 4 | 33.2 | 1.32 | 2.63 | 1.40 |
| 3840x2160 | 8 | 66.4 | 2.63 | 5.27 | 2.80 |

Policies, all behind one interface (`Policy`: `on_boundary`, `decide`, `on_release`, `on_inline`):

- `none`: release when ready.
- `oracle`: the bound, where it is one. It knows the long-run rendered period P (the mean release interval of a `none`
  run of the same workload, seed and structure; the shown rate would be wrong under MAILBOX, where `none` drops frames)
  and, through the simulator, exactly when a release would become eligible on the display with the queues as they stand.
  It keeps a grid of eligibility targets one P apart, releases each frame at the earliest time that meets its target, and
  has no hold cap and no bypass. A rate oracle with queue knowledge, not a clairvoyant scheduler. In scenarios with a step
  change its P is wrong after the step: ignore it there. It is a bound only where it keeps none's throughput: on the
  graphics queue (section 4) it does not, and where it loses more than 2 % of none's frame rate it is left out of its
  means (section 7.1).
- `research`: section 9.2 and 9.3 as written, in floating point. Service is taken from the observed ready time with no
  `sample_ok` filter, EMA 1/8, 3x clamp, `I = max(S_A, S_B)/2`, the four bypasses, hold cap I. Labelled as such; it is not
  the layer's code.
- `real`: `pace::Pacer` from `afr_pace.h`, unmodified, constructed `Mode::Auto, alternating = true`, fed exactly as P7
  A5.3 and the critique prescribe: `on_boundary` at every layer present; `t_kick` resolved by the caller; `sample_ok` from
  the present thread's observation; `decide` with `next_ready`, re-decided on every push; `on_release` before the pop;
  `on_inline` for inline A frames.

Not modelled: CPU contention between the game, vkd3d-proton and layer threads; GPU priorities and preemption; the
compositor's own latency; scan-out duration and tearing; D8 dependency transfers; PCIe contention; the HUD; swapchain
recreation; B failure; the depth-0 Stage 2a path; MAILBOX inside Mesa's X11/Wayland queues beyond "newest eligible wins".
The "own present queue" is a free, independent engine: its copy-in does not slow A's frame work, and the compositor's
work lands only on A's graphics queue. Section 7.2 has a crude sensitivity run against that.

Model checks (`test_pace_model.cpp`, in `wdb_mirror_tests`): over 9 pipeline variants and all four policies, every frame
is shown (or, under MAILBOX only, dropped), in order. Per frame, time never runs backwards (start, kick, boundary, fence,
ready, release, eligible, flip); releases are strictly increasing and never before ready. Images held never exceed the
swapchain, records never exceed the depth, FIFO flips land on vertical blanks and VRR flips are at least one 165 Hz frame
apart. The real pacer's releases stay within `t_ready + I`, and its own answers to a re-decision are never later than
its first answer (checked on the raw `Decision` before the simulator's spec A3.2 clamp, at frame latency 2, where about
230 records are re-decided; at latency 3 with depth 2 the record queue is full during every hold, so no push and no
re-decision happens at all). Runs are
deterministic per seed, and every policy sees the same drawn workload. Two textbook figures are reproduced: one card at
latency 3 gives period T and an age of about 3T; two cards give the pair's throughput and an age between T + X and 2T
(research 4.1).

## 2. Measures (research section 10, at the display)

| Column | Definition |
|---|---|
| fps | shown frames per second over the measured window (frames 300 to the end minus the drain) |
| ft p99, 1% low, 0.1% low | display intervals `flip(n) - flip(n-1)`, ms; "lows" are `1000 / p99` and `1000 / p99.9` |
| ft A/B mean | mean display interval ending in an A frame / a B frame (the AFR signature: unequal means) |
| alt idx | `sum |d_n - d_(n-1)| / sum d_n` over display intervals (the pacer's `alt_pm / 1000`, but at the display): 0 is even, 1.75 is the 2 ms / 30 ms pattern. The mean absolute difference itself, split by the owner of n, is in the full tables (`alt ms (A/B)`) |
| rel alt | the same on release times: what the pacer's own `AFR_PACE alt_pm` would report |
| anim p99 | `|(start(n) - start(n-1)) - (flip(n) - flip(n-1))|`, ms: PresentMon's animation error, with the game's frame start as its clock |
| age p50 / p99 | `flip(n) - start(n)`, ms: frame start to scan-out |
| hold mean/p99 | `t_release - t_ready` over records, ms: latency the pacer adds at release |
| rep/1k | FIFO: refreshes that repeated a frame, per 1000 shown; VRR: low-framerate repeats |

"Worse than none" (the `verdict` of the tool): higher alternation (+0.01), a worse p99 (+2 %), 2 % less throughput, or
more added median age than the alternation it removed (`age_p50 - none > alt_ms(none) - alt_ms`).

## 3. Scenarios (fixed seeds; `pace_sim list`)

Default pipeline: CPU 60 % of the pair's period (GPU-bound), latency 3, depth 2, 1440p RGBA8 in two passes, VRR 48-165 Hz.

| name | what |
|---|---|
| `g90` | GPU-bound, equal cards, 90 fps together, VRR 48-165 |
| `g144` | GPU-bound, equal cards, 144 fps together, VRR 48-165 |
| `g200` | GPU-bound, equal cards, 200 fps together (above the panel), VRR 48-165 |
| `single144` | one card, same workload as g144 (72 fps): the latency baseline |
| `cpu` | CPU-bound: cards could do 144 together, CPU 9 ms per frame |
| `cpu_edge` | CPU 6.6 ms vs pair period 6.9 ms: on the GPU-bound test's edge |
| `lh2` | light/heavy frames alternating (x1.6), period 2: every heavy frame lands on B |
| `lh3` | one heavy frame (x1.6) in three: heavy frames move between the cards |
| `bslow` | B 15 % slower |
| `aslow` | A 15 % slower and 0.3 ms of compositor work per scan-out |
| `x0.5` | g144 with transfer X = 0.5 ms (half copy-out on B, half copy-in on A) |
| `x1` | g144 with transfer X = 1 ms (half copy-out on B, half copy-in on A) |
| `x3` | g144 with transfer X = 3 ms (half copy-out on B, half copy-in on A) |
| `x6` | g144 with transfer X = 6 ms (half copy-out on B, half copy-in on A) |
| `hitch` | g144 with a 40 ms CPU hitch (shader compile) every 150 frames |
| `long` | g144 with 2 % long GPU frames (x2.5) |
| `fifo165` | g144 on fixed 165 Hz FIFO (VRR off) |
| `fifo120` | g144 on fixed 120 Hz FIFO: the pair outruns the display |
| `fifo60` | g90 on fixed 60 Hz FIFO |
| `fifo165_90` | g90 on fixed 165 Hz FIFO |
| `mailbox` | g144, MAILBOX at 165 Hz (vsync off without tearing) |
| `lat2` | g144 with frame latency 2 |
| `lat1` | g144 with frame latency 1 (waitable swapchain) |
| `4k8` | g144, 4K RGBA16F over the link in two passes (2.6 ms each) |
| `aslow40` | A 40 % slower than B (B's fence is already signalled when the present thread reaches it) |
| `depth1` | g144 with WDB_AFR_DEPTH 1 (a surface that cannot give two more images) |
| `faster` | g90 that halves its GPU time at frame 1500 (scene change) |
| `slower` | g180 that doubles its GPU time at frame 1500 |
| `single_fifo60` | one card, g90's per-card workload (45 fps) on fixed 60 Hz FIFO |

## 4. The pipeline as specified (copy-in and present on A's graphics queue, P1 order, no gate)

`pace_sim table` (research rows are omitted where they equal the real pacer's row exactly; the full table, with alternation
split by owner, depth, inline share and the share of records without an exact sample, is `pace_sim table`):

| scenario | policy | fps | ft p99 | 1% low | 0.1% low | ft A/B mean | alt idx | rel alt | anim p99 | age p50 | age p99 | hold mean/p99 | rep/1k |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| g90 | none | 86.7 | 26.89 | 37 | 37 | 15.77/7.30 | 0.907 | 0.983 | 12.92 | 53.1 | 65.5 | 0.00/0.00 | 14 |
| g90 | oracle | 74.8 | 26.89 | 37 | 37 | 18.95/7.80 | 0.836 | 0.825 | 17.59 | 67.1 | 85.4 | 9.58/25.17 | 151 |
| g90 | research | 86.7 | 19.37 | 52 | 37 | 17.00/6.06 | 0.948 | 0.185 | 12.59 | 53.0 | 65.6 | 2.31/10.49 | 3 |
| g90 | real | 86.7 | 19.37 | 52 | 37 | 17.00/6.06 | 0.948 | 0.084 | 12.59 | 53.0 | 65.6 | 2.78/11.18 | 3 |
| g144 | none | 136.1 | 11.92 | 84 | 69 | 8.36/6.33 | 0.336 | 0.913 | 6.09 | 35.4 | 41.7 | 0.00/0.00 | 0 |
| g144 | oracle | 118.2 | 14.92 | 67 | 64 | 10.46/6.46 | 0.474 | 0.825 | 8.58 | 42.1 | 51.1 | 6.09/15.51 | 0 |
| g144 | research | 136.1 | 10.12 | 99 | 93 | 8.63/6.06 | 0.350 | 0.179 | 5.85 | 35.4 | 41.7 | 1.35/6.67 | 0 |
| g144 | real | 136.1 | 10.12 | 99 | 93 | 8.63/6.06 | 0.350 | 0.083 | 5.85 | 35.4 | 41.7 | 1.64/7.09 | 0 |
| g200 | none | 165.0 | 6.06 | 165 | 165 | 6.06/6.06 | 0.000 | 1.541 | 1.81 | 37.8 | 38.9 | 0.00/0.00 | 0 |
| g200 | oracle | 164.9 | 6.06 | 165 | 120 | 6.07/6.06 | 0.002 | 0.199 | 2.37 | 31.2 | 32.9 | 6.00/6.60 | 0 |
| g200 | real | 165.0 | 6.06 | 165 | 165 | 6.06/6.06 | 0.000 | 1.540 | 1.81 | 37.8 | 38.9 | 0.00/0.00 | 0 |
| single144 | none | 71.5 | 15.64 | 64 | 62 | 13.99/0.00 | 0.055 | 0.056 | 2.33 | 42.0 | 44.8 | 0.00/0.00 | 0 |
| cpu | none | 111.1 | 17.88 | 56 | 50 | 6.08/11.93 | 0.650 | 1.395 | 8.02 | 23.1 | 27.3 | 0.00/0.00 | 0 |
| cpu | oracle | 110.7 | 15.15 | 66 | 57 | 11.94/6.14 | 0.650 | 0.220 | 6.66 | 36.3 | 44.7 | 8.75/9.59 | 0 |
| cpu | research | 111.1 | 17.88 | 56 | 50 | 6.08/11.93 | 0.650 | 1.395 | 8.02 | 23.1 | 27.3 | 0.00/0.00 | 0 |
| cpu | real | 111.1 | 17.88 | 56 | 50 | 6.08/11.93 | 0.650 | 1.394 | 8.02 | 23.1 | 27.3 | 0.00/0.00 | 0 |
| cpu_edge | none | 136.1 | 12.13 | 82 | 71 | 8.20/6.49 | 0.328 | 0.828 | 4.69 | 35.1 | 39.6 | 0.00/0.00 | 0 |
| cpu_edge | oracle | 118.6 | 15.08 | 66 | 63 | 10.42/6.44 | 0.473 | 0.811 | 8.72 | 42.0 | 51.4 | 6.10/15.39 | 0 |
| cpu_edge | research | 136.1 | 10.44 | 96 | 81 | 8.64/6.06 | 0.350 | 0.177 | 4.09 | 35.1 | 39.6 | 1.21/6.30 | 0 |
| cpu_edge | real | 136.1 | 10.25 | 98 | 82 | 8.64/6.06 | 0.350 | 0.084 | 4.06 | 35.1 | 39.6 | 1.48/6.75 | 0 |
| lh2 | none | 72.9 | 26.89 | 37 | 37 | 6.06/21.39 | 1.116 | 1.993 | 22.69 | 43.1 | 57.9 | 0.00/0.00 | 201 |
| lh2 | oracle | 72.7 | 18.50 | 54 | 53 | 16.81/10.71 | 0.444 | 0.083 | 9.24 | 55.0 | 64.8 | 10.69/14.26 | 0 |
| lh2 | research | 72.9 | 19.10 | 52 | 51 | 17.41/10.03 | 0.538 | 0.201 | 8.86 | 47.6 | 54.3 | 6.15/12.64 | 1 |
| lh2 | real | 72.9 | 19.10 | 52 | 51 | 17.41/10.03 | 0.538 | 0.114 | 8.86 | 47.6 | 54.3 | 6.50/13.48 | 1 |
| lh3 | none | 95.4 | 26.89 | 37 | 36 | 12.38/8.59 | 0.624 | 0.846 | 22.10 | 46.2 | 63.4 | 0.00/0.00 | 36 |
| lh3 | oracle | 79.4 | 27.40 | 36 | 35 | 17.67/7.53 | 0.841 | 0.751 | 22.83 | 63.8 | 74.7 | 9.63/27.89 | 166 |
| lh3 | research | 95.3 | 26.89 | 37 | 36 | 14.93/6.06 | 0.844 | 0.212 | 22.28 | 48.4 | 64.0 | 2.58/9.71 | 120 |
| lh3 | real | 95.3 | 26.89 | 37 | 36 | 14.93/6.06 | 0.845 | 0.092 | 22.28 | 48.4 | 64.1 | 4.35/10.65 | 120 |
| bslow | none | 119.4 | 12.39 | 81 | 76 | 6.06/10.69 | 0.552 | 1.982 | 8.56 | 26.2 | 32.4 | 0.00/0.00 | 0 |
| bslow | oracle | 119.1 | 12.68 | 79 | 71 | 10.73/6.06 | 0.556 | 0.138 | 4.56 | 36.1 | 41.1 | 6.35/8.91 | 0 |
| bslow | research | 119.4 | 13.36 | 75 | 69 | 10.69/6.06 | 0.553 | 0.201 | 5.00 | 32.7 | 36.0 | 3.74/7.69 | 0 |
| bslow | real | 119.4 | 13.36 | 75 | 69 | 10.69/6.06 | 0.553 | 0.110 | 4.84 | 32.7 | 36.0 | 3.96/8.22 | 0 |
| aslow | none | 115.2 | 13.10 | 76 | 72 | 11.30/6.06 | 0.603 | 1.984 | 9.38 | 43.8 | 50.6 | 0.00/0.00 | 0 |
| aslow | oracle | 103.1 | 17.45 | 57 | 54 | 12.70/6.70 | 0.618 | 0.694 | 11.41 | 48.0 | 59.7 | 7.87/20.51 | 0 |
| aslow | research | 115.2 | 12.97 | 77 | 74 | 11.30/6.06 | 0.603 | 0.201 | 9.25 | 44.0 | 50.7 | 3.87/7.92 | 0 |
| aslow | real | 115.2 | 12.97 | 77 | 74 | 11.30/6.06 | 0.603 | 0.111 | 9.25 | 44.0 | 50.7 | 4.11/8.46 | 0 |
| x0.5 | none | 139.2 | 11.38 | 88 | 70 | 8.17/6.20 | 0.306 | 1.039 | 5.79 | 35.2 | 40.8 | 0.00/0.00 | 0 |
| x0.5 | oracle | 120.1 | 15.01 | 67 | 64 | 10.24/6.41 | 0.462 | 0.800 | 8.86 | 41.8 | 51.1 | 6.02/15.86 | 0 |
| x0.5 | research | 139.2 | 9.83 | 102 | 94 | 8.31/6.06 | 0.313 | 0.182 | 5.69 | 35.2 | 40.9 | 1.55/6.53 | 0 |
| x0.5 | real | 139.2 | 9.83 | 102 | 94 | 8.31/6.06 | 0.313 | 0.084 | 5.69 | 35.2 | 40.9 | 1.85/6.95 | 0 |
| x1 | none | 136.6 | 11.68 | 86 | 70 | 8.35/6.29 | 0.334 | 0.977 | 6.00 | 35.4 | 41.5 | 0.00/0.00 | 0 |
| x1 | oracle | 118.2 | 15.07 | 66 | 64 | 10.47/6.46 | 0.474 | 0.834 | 8.80 | 42.2 | 51.3 | 6.05/15.57 | 0 |
| x1 | research | 136.6 | 10.07 | 99 | 93 | 8.58/6.06 | 0.344 | 0.181 | 5.86 | 35.4 | 41.6 | 1.46/6.63 | 0 |
| x1 | real | 136.6 | 10.07 | 99 | 93 | 8.58/6.06 | 0.344 | 0.083 | 5.86 | 35.4 | 41.6 | 1.75/7.06 | 0 |
| x3 | none | 128.1 | 13.09 | 76 | 67 | 8.91/6.70 | 0.434 | 0.941 | 6.83 | 37.0 | 44.0 | 0.00/0.00 | 0 |
| x3 | oracle | 112.7 | 15.11 | 66 | 63 | 11.13/6.62 | 0.509 | 0.897 | 8.38 | 43.4 | 52.4 | 6.28/14.46 | 0 |
| x3 | research | 128.1 | 11.10 | 90 | 84 | 9.55/6.06 | 0.447 | 0.180 | 6.63 | 37.0 | 44.1 | 1.49/7.07 | 0 |
| x3 | real | 128.1 | 11.10 | 90 | 84 | 9.55/6.06 | 0.447 | 0.084 | 6.63 | 37.0 | 44.1 | 1.75/7.53 | 0 |
| x6 | none | 116.9 | 14.13 | 71 | 67 | 10.01/7.10 | 0.542 | 0.937 | 8.20 | 39.5 | 47.1 | 0.00/0.00 | 0 |
| x6 | oracle | 105.4 | 15.03 | 67 | 64 | 12.14/6.84 | 0.559 | 0.971 | 7.41 | 45.3 | 53.0 | 6.71/13.16 | 0 |
| x6 | research | 116.9 | 12.58 | 79 | 76 | 11.05/6.06 | 0.583 | 0.183 | 7.56 | 39.7 | 47.1 | 1.62/7.69 | 0 |
| x6 | real | 116.9 | 12.58 | 79 | 76 | 11.05/6.06 | 0.583 | 0.086 | 7.56 | 39.7 | 47.1 | 1.89/8.16 | 0 |
| hitch | none | 132.9 | 15.26 | 66 | 50 | 8.49/6.57 | 0.342 | 0.778 | 12.24 | 35.4 | 41.6 | 0.00/0.00 | 1 |
| hitch | oracle | 119.2 | 15.31 | 65 | 53 | 10.16/6.61 | 0.449 | 0.621 | 11.65 | 39.0 | 50.6 | 6.59/15.75 | 0 |
| hitch | research | 132.9 | 15.26 | 66 | 50 | 8.71/6.34 | 0.351 | 0.204 | 12.24 | 35.4 | 41.7 | 1.13/6.60 | 0 |
| hitch | real | 132.7 | 15.26 | 66 | 44 | 8.72/6.36 | 0.355 | 0.114 | 12.19 | 35.2 | 41.3 | 2.22/7.59 | 1 |
| long | none | 129.2 | 26.89 | 37 | 31 | 8.17/7.30 | 0.395 | 1.295 | 24.87 | 35.0 | 58.2 | 0.00/0.00 | 13 |
| long | oracle | 118.9 | 18.62 | 54 | 31 | 10.40/6.43 | 0.491 | 0.428 | 22.02 | 38.2 | 64.2 | 6.96/15.74 | 10 |
| long | research | 128.9 | 26.89 | 37 | 31 | 9.24/6.28 | 0.412 | 0.238 | 22.23 | 35.8 | 58.9 | 2.63/8.09 | 11 |
| long | real | 128.4 | 26.89 | 37 | 31 | 9.29/6.29 | 0.415 | 0.192 | 23.31 | 35.7 | 59.6 | 3.18/9.49 | 11 |
| fifo165 | none | 136.0 | 12.12 | 83 | 55 | 8.13/6.58 | 0.346 | 0.879 | 8.28 | 36.4 | 43.4 | 0.00/0.00 | 213 |
| fifo165 | oracle | 118.3 | 18.18 | 55 | 55 | 10.41/6.49 | 0.515 | 0.821 | 10.85 | 44.7 | 55.2 | 6.08/15.47 | 395 |
| fifo165 | research | 136.0 | 12.12 | 83 | 83 | 8.65/6.06 | 0.352 | 0.181 | 6.68 | 37.1 | 43.6 | 1.32/6.64 | 214 |
| fifo165 | real | 136.0 | 12.12 | 83 | 83 | 8.65/6.06 | 0.352 | 0.088 | 6.68 | 37.1 | 43.6 | 1.58/7.05 | 214 |
| fifo120 | none | 120.0 | 8.33 | 120 | 120 | 8.33/8.33 | 0.000 | 1.504 | 2.67 | 52.1 | 53.7 | 0.00/0.00 | 0 |
| fifo120 | oracle | 120.0 | 8.33 | 120 | 120 | 8.34/8.33 | 0.001 | 0.142 | 3.02 | 49.4 | 51.6 | 8.28/8.87 | 0 |
| fifo120 | research | 120.0 | 8.33 | 120 | 120 | 8.33/8.33 | 0.000 | 1.502 | 2.67 | 52.1 | 53.7 | 0.01/0.00 | 0 |
| fifo120 | real | 120.0 | 8.33 | 120 | 120 | 8.33/8.33 | 0.000 | 1.503 | 2.67 | 52.1 | 53.7 | 0.01/0.00 | 0 |
| fifo60 | none | 60.0 | 16.67 | 60 | 60 | 16.67/16.67 | 0.000 | 0.759 | 4.12 | 110.4 | 113.1 | 0.00/0.00 | 0 |
| fifo60 | oracle | 60.0 | 16.67 | 60 | 60 | 16.67/16.67 | 0.000 | 0.070 | 4.45 | 89.4 | 92.1 | 16.62/17.20 | 0 |
| fifo60 | real | 60.0 | 16.67 | 60 | 60 | 16.67/16.67 | 0.000 | 0.759 | 4.12 | 110.4 | 113.1 | 0.00/0.00 | 0 |
| fifo165_90 | none | 86.5 | 24.24 | 41 | 41 | 14.39/8.72 | 0.861 | 0.948 | 17.44 | 54.2 | 68.2 | 0.00/0.00 | 906 |
| fifo165_90 | oracle | 75.0 | 24.24 | 41 | 41 | 18.95/7.72 | 0.841 | 0.801 | 17.44 | 67.5 | 84.9 | 9.66/25.25 | 1200 |
| fifo165_90 | research | 86.5 | 18.18 | 55 | 41 | 17.06/6.06 | 0.951 | 0.184 | 12.44 | 54.9 | 68.7 | 2.34/10.50 | 907 |
| fifo165_90 | real | 86.5 | 18.18 | 55 | 41 | 17.06/6.06 | 0.951 | 0.087 | 12.44 | 54.9 | 68.7 | 2.79/11.18 | 907 |
| mailbox | none | 83.7 | 18.18 | 55 | 55 | 10.82/12.49 | 0.364 | 0.838 | 9.78 | 31.9 | 38.3 | 0.00/0.00 | 0 |
| mailbox | oracle | 83.5 | 18.18 | 55 | 55 | 13.47/11.36 | 0.474 | 0.809 | 11.00 | 40.6 | 50.4 | 6.09/15.40 | 0 |
| mailbox | research | 76.7 | 18.18 | 55 | 55 | 12.09/13.17 | 0.350 | 0.181 | 6.48 | 32.5 | 39.1 | 1.22/6.64 | 0 |
| mailbox | real | 76.6 | 18.18 | 55 | 55 | 12.09/13.17 | 0.350 | 0.086 | 6.48 | 32.5 | 39.1 | 1.48/7.07 | 0 |
| lat2 | none | 128.0 | 11.91 | 84 | 77 | 6.06/9.57 | 0.449 | 0.980 | 3.52 | 21.1 | 23.3 | 0.00/0.00 | 0 |
| lat2 | oracle | 127.6 | 11.66 | 86 | 82 | 9.62/6.06 | 0.454 | 0.309 | 7.15 | 29.7 | 33.1 | 6.94/8.40 | 0 |
| lat2 | research | 128.0 | 12.54 | 80 | 67 | 6.81/8.81 | 0.368 | 0.610 | 7.83 | 21.4 | 27.5 | 0.72/4.10 | 0 |
| lat2 | real | 128.0 | 14.36 | 70 | 61 | 8.46/7.17 | 0.330 | 0.246 | 10.02 | 22.4 | 30.9 | 1.44/5.33 | 0 |
| lat1 | none | 65.2 | 17.57 | 57 | 55 | 14.46/16.20 | 0.116 | 1.455 | 3.34 | 15.7 | 17.6 | 0.00/0.00 | 0 |
| lat1 | oracle | 65.2 | 26.89 | 37 | 37 | 20.48/10.21 | 0.674 | 0.129 | 12.34 | 43.8 | 52.5 | 15.08/15.91 | 134 |
| lat1 | real | 65.2 | 17.57 | 57 | 55 | 14.46/16.20 | 0.116 | 1.455 | 3.34 | 15.7 | 17.6 | 0.00/0.00 | 0 |
| 4k8 | none | 119.3 | 13.87 | 72 | 67 | 9.53/7.24 | 0.519 | 0.947 | 8.02 | 38.6 | 45.9 | 0.00/0.00 | 0 |
| 4k8 | oracle | 107.1 | 15.06 | 66 | 64 | 11.89/6.78 | 0.547 | 0.949 | 7.67 | 44.8 | 53.2 | 6.63/13.38 | 0 |
| 4k8 | research | 119.3 | 12.24 | 82 | 76 | 10.70/6.06 | 0.554 | 0.181 | 6.79 | 38.8 | 46.0 | 1.61/7.66 | 0 |
| 4k8 | real | 119.3 | 12.24 | 82 | 76 | 10.70/6.06 | 0.554 | 0.086 | 6.79 | 38.8 | 46.0 | 1.88/8.13 | 0 |
| aslow40 | none | 98.9 | 16.12 | 62 | 59 | 14.17/6.06 | 0.801 | 1.989 | 12.44 | 51.2 | 60.0 | 0.00/0.00 | 0 |
| aslow40 | oracle | 84.9 | 26.89 | 37 | 37 | 16.18/7.39 | 0.750 | 0.858 | 16.73 | 58.8 | 73.8 | 9.36/27.32 | 15 |
| aslow40 | research | 98.9 | 16.16 | 62 | 59 | 14.17/6.06 | 0.801 | 0.201 | 12.37 | 51.2 | 60.0 | 4.52/9.30 | 0 |
| aslow40 | real | 98.9 | 16.16 | 62 | 59 | 14.17/6.06 | 0.801 | 0.115 | 12.37 | 51.2 | 60.0 | 4.78/9.92 | 0 |
| depth1 | none | 135.9 | 10.13 | 99 | 94 | 6.06/8.66 | 0.353 | 0.940 | 6.02 | 28.6 | 32.6 | 0.00/0.00 | 0 |
| depth1 | oracle | 90.8 | 16.13 | 62 | 60 | 7.36/14.66 | 0.663 | 1.885 | 2.62 | 43.7 | 46.0 | 3.68/7.36 | 0 |
| depth1 | research | 134.7 | 10.68 | 94 | 85 | 6.06/8.79 | 0.367 | 0.155 | 4.70 | 29.0 | 31.9 | 0.17/1.96 | 0 |
| depth1 | real | 133.9 | 10.90 | 92 | 84 | 6.06/8.88 | 0.377 | 0.097 | 4.54 | 29.1 | 32.2 | 0.26/2.13 | 0 |
| faster | none | 113.1 | 19.21 | 52 | 37 | 10.27/7.42 | 0.605 | 0.949 | 12.22 | 20.9 | 64.3 | 0.00/0.00 | 6 |
| faster | oracle | 91.6 | 26.89 | 37 | 37 | 14.89/6.95 | 0.727 | 0.695 | 18.10 | 44.2 | 82.3 | 8.34/23.85 | 114 |
| faster | research | 112.6 | 18.88 | 53 | 49 | 11.02/6.74 | 0.632 | 0.481 | 11.89 | 21.3 | 64.4 | 1.40/10.17 | 1 |
| faster | real | 112.9 | 18.88 | 53 | 49 | 10.98/6.73 | 0.632 | 0.422 | 11.89 | 21.3 | 64.4 | 1.57/10.84 | 1 |
| slower | none | 110.0 | 26.89 | 37 | 37 | 10.68/7.50 | 0.609 | 1.128 | 15.46 | 37.7 | 65.2 | 0.00/0.00 | 14 |
| slower | oracle | 86.4 | 26.89 | 37 | 37 | 15.84/7.31 | 0.737 | 0.796 | 17.85 | 62.3 | 82.4 | 8.34/24.19 | 112 |
| slower | research | 109.9 | 19.24 | 52 | 50 | 12.13/6.06 | 0.667 | 0.385 | 14.07 | 47.4 | 65.3 | 1.83/10.54 | 0 |
| slower | real | 109.9 | 19.24 | 52 | 50 | 12.13/6.06 | 0.667 | 0.293 | 14.07 | 47.4 | 65.3 | 2.15/11.21 | 0 |
| single_fifo60 | none | 44.8 | 33.33 | 30 | 30 | 22.31/0.00 | 0.506 | 0.506 | 13.12 | 75.1 | 85.8 | 0.00/0.00 | 338 |

Release reasons for the real pacer and the research rule (counts over the measured window):

| scenario | policy | metered | off | pattern | warmup | late | cpu_bound | next_ready | flush | inline | display_bound |
|---|---|---|---|---|---|---|---|---|---|---|---|
| g90 | research | 2647 | 0 | 0 | 0 | 0 | 2 | 44 | 0 | 0 | 0 |
| g90 | real | 2649 | 0 | 0 | 0 | 0 | 0 | 44 | 0 | 0 | 0 |
| g144 | research | 2654 | 0 | 0 | 0 | 0 | 0 | 39 | 0 | 0 | 0 |
| g144 | real | 2654 | 0 | 0 | 0 | 0 | 0 | 39 | 0 | 0 | 0 |
| g200 | research | 968 | 0 | 0 | 0 | 211 | 172 | 0 | 0 | 1342 | 0 |
| g200 | real | 55 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 1342 | 1296 |
| cpu | research | 0 | 0 | 0 | 0 | 1082 | 526 | 0 | 0 | 1085 | 0 |
| cpu | real | 15 | 0 | 0 | 0 | 0 | 1593 | 0 | 0 | 1085 | 0 |
| cpu_edge | research | 2679 | 0 | 0 | 0 | 0 | 0 | 14 | 0 | 0 | 0 |
| cpu_edge | real | 2679 | 0 | 0 | 0 | 0 | 0 | 14 | 0 | 0 | 0 |
| lh2 | research | 1347 | 0 | 0 | 0 | 0 | 0 | 1346 | 0 | 0 | 0 |
| lh2 | real | 1347 | 0 | 0 | 0 | 0 | 0 | 1346 | 0 | 0 | 0 |
| lh3 | research | 2492 | 0 | 0 | 0 | 0 | 78 | 123 | 0 | 0 | 0 |
| lh3 | real | 2516 | 0 | 0 | 0 | 0 | 0 | 122 | 0 | 0 | 55 |
| bslow | research | 1439 | 0 | 0 | 0 | 0 | 0 | 1254 | 0 | 0 | 0 |
| bslow | real | 1440 | 0 | 0 | 0 | 0 | 0 | 1253 | 0 | 0 | 0 |
| aslow | research | 1418 | 0 | 0 | 0 | 0 | 0 | 1275 | 0 | 0 | 0 |
| aslow | real | 1418 | 0 | 0 | 0 | 0 | 0 | 1275 | 0 | 0 | 0 |
| x0.5 | research | 2637 | 0 | 0 | 0 | 0 | 0 | 56 | 0 | 0 | 0 |
| x0.5 | real | 2637 | 0 | 0 | 0 | 0 | 0 | 56 | 0 | 0 | 0 |
| x1 | research | 2648 | 0 | 0 | 0 | 0 | 0 | 45 | 0 | 0 | 0 |
| x1 | real | 2648 | 0 | 0 | 0 | 0 | 0 | 45 | 0 | 0 | 0 |
| x3 | research | 2625 | 0 | 0 | 0 | 0 | 0 | 68 | 0 | 0 | 0 |
| x3 | real | 2625 | 0 | 0 | 0 | 0 | 0 | 68 | 0 | 0 | 0 |
| x6 | research | 2654 | 0 | 0 | 0 | 0 | 0 | 39 | 0 | 0 | 0 |
| x6 | real | 2654 | 0 | 0 | 0 | 0 | 0 | 39 | 0 | 0 | 0 |
| hitch | research | 2624 | 0 | 0 | 0 | 17 | 5 | 29 | 0 | 18 | 0 |
| hitch | real | 2632 | 0 | 0 | 0 | 17 | 0 | 26 | 0 | 18 | 0 |
| long | research | 2525 | 0 | 0 | 0 | 55 | 41 | 72 | 0 | 0 | 0 |
| long | real | 2498 | 0 | 0 | 0 | 55 | 3 | 63 | 0 | 0 | 74 |
| fifo165 | research | 2646 | 0 | 0 | 0 | 0 | 0 | 47 | 0 | 0 | 0 |
| fifo165 | real | 2631 | 0 | 0 | 0 | 0 | 0 | 47 | 0 | 0 | 15 |
| fifo120 | research | 1345 | 0 | 0 | 0 | 8 | 0 | 0 | 0 | 1340 | 0 |
| fifo120 | real | 26 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 1341 | 1326 |
| fifo60 | research | 1346 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 1347 | 0 |
| fifo60 | real | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 1347 | 1346 |
| fifo165_90 | research | 2640 | 0 | 0 | 0 | 0 | 0 | 53 | 0 | 0 | 0 |
| fifo165_90 | real | 2638 | 0 | 0 | 0 | 0 | 0 | 53 | 0 | 0 | 2 |
| mailbox | research | 2635 | 0 | 0 | 0 | 0 | 9 | 49 | 0 | 0 | 0 |
| mailbox | real | 2644 | 0 | 0 | 0 | 0 | 0 | 49 | 0 | 0 | 0 |
| lat2 | research | 1960 | 0 | 0 | 0 | 0 | 734 | 0 | 0 | 0 | 0 |
| lat2 | real | 2605 | 0 | 0 | 0 | 0 | 89 | 0 | 0 | 0 | 0 |
| lat1 | research | 0 | 0 | 0 | 0 | 1347 | 0 | 0 | 0 | 1348 | 0 |
| lat1 | real | 0 | 0 | 0 | 0 | 0 | 1347 | 0 | 0 | 1348 | 0 |
| 4k8 | research | 2612 | 0 | 0 | 0 | 0 | 0 | 81 | 0 | 0 | 0 |
| 4k8 | real | 2612 | 0 | 0 | 0 | 0 | 0 | 81 | 0 | 0 | 0 |
| aslow40 | research | 1346 | 0 | 0 | 0 | 0 | 0 | 1347 | 0 | 0 | 0 |
| aslow40 | real | 1346 | 0 | 0 | 0 | 0 | 0 | 1347 | 0 | 0 | 0 |
| depth1 | research | 2694 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| depth1 | real | 2694 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| faster | research | 1483 | 0 | 0 | 0 | 312 | 568 | 17 | 0 | 313 | 0 |
| faster | real | 1607 | 0 | 0 | 0 | 0 | 754 | 19 | 0 | 313 | 0 |
| slower | research | 2211 | 0 | 0 | 0 | 148 | 10 | 82 | 0 | 242 | 0 |
| slower | real | 2372 | 0 | 0 | 0 | 2 | 0 | 82 | 0 | 234 | 3 |

Against no pacing, the real pacer is worse in 17 of 27 scenarios here (`pace_sim sweep`, row `default`); the verdicts are
in `pace_sim table`. Every one of them traces back to F1 and F2 below. It is not worse on every measure: in `g90` it
cuts the low-framerate repeats (14 to 3 per 1000) and the p99 interval (26.9 to 19.4 ms), because no gap is left long
enough to fall below 48 Hz, while the alternation index still rises.

The oracle rows above are not a bound. On the graphics queue every later release lands behind more A work, so the
oracle loses 8-17 % of throughput in most GPU-bound scenarios (33 % in `depth1`) and adds age (`g144` 118.2 fps and 42.1 ms against none's 136.1 fps and 35.4 ms).
Over the 24 steady scenarios (`summary -`), it keeps none's throughput in only 8, and adds 5.2 ms of median age even
there:

| policy | scenarios | mean alt idx | mean age p50 - none (ms) | mean fps / none | fps < 98 % of none in |
|---|---|---|---|---|---|
| none | 24 | 0.455 | +0.00 | 1.000 | - |
| oracle | 24 | 0.512 | +7.25 | 0.908 | g90 g144 cpu_edge lh3 aslow x0.5 x1 x3 x6 hitch long fifo165 fifo165_90 4k8 aslow40 depth1  |
| oracle, without those | 8 | 0.347 | +5.21 | 0.998 | - |
| research | 24 | 0.450 | +0.70 | 0.999 | - |
| real | 24 | 0.449 | +0.73 | 0.999 | - |

### 4.1 Throttling on the graphics queue (`pace_sim variant gate`, `pace_sim summary gate`)

With the 9.4 gate, a policy's holds also throttle the game (the "complete" token waits for the release), so A's queue
holds less of the next frames' work. This is the only throttling policy tried on the graphics queue (six scenarios
shown; the full table is `pace_sim variant gate`):

| scenario | policy | fps | ft p99 | 1% low | 0.1% low | ft A/B mean | alt idx | rel alt | anim p99 | age p50 | age p99 | hold mean/p99 | rep/1k |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| g90 | none | 86.7 | 26.89 | 37 | 37 | 15.77/7.30 | 0.907 | 0.983 | 12.92 | 53.1 | 65.5 | 0.00/0.00 | 14 |
| g90 | oracle | 73.5 | 26.89 | 37 | 37 | 18.93/8.28 | 0.818 | 1.008 | 26.74 | 48.5 | 70.6 | 8.14/24.44 | 211 |
| g90 | research | 86.7 | 19.37 | 52 | 37 | 17.00/6.06 | 0.948 | 0.185 | 9.12 | 52.7 | 62.0 | 2.31/10.49 | 3 |
| g90 | real | 86.7 | 19.37 | 52 | 37 | 17.00/6.06 | 0.948 | 0.085 | 8.34 | 52.5 | 61.3 | 2.76/11.18 | 3 |
| g144 | none | 136.1 | 11.92 | 84 | 69 | 8.36/6.33 | 0.336 | 0.913 | 6.09 | 35.4 | 41.7 | 0.00/0.00 | 0 |
| g144 | oracle | 119.5 | 15.43 | 65 | 62 | 10.38/6.36 | 0.489 | 0.950 | 15.23 | 30.1 | 43.6 | 5.19/14.87 | 0 |
| g144 | research | 136.1 | 10.12 | 99 | 93 | 8.63/6.06 | 0.350 | 0.179 | 3.44 | 35.1 | 39.4 | 1.35/6.67 | 0 |
| g144 | real | 136.1 | 10.11 | 99 | 93 | 8.63/6.06 | 0.350 | 0.083 | 3.10 | 34.9 | 39.0 | 1.63/7.09 | 0 |
| g200 | none | 165.0 | 6.06 | 165 | 165 | 6.06/6.06 | 0.000 | 1.541 | 1.81 | 37.8 | 38.9 | 0.00/0.00 | 0 |
| g200 | oracle | 164.7 | 6.22 | 161 | 111 | 6.09/6.06 | 0.004 | 0.208 | 2.84 | 23.7 | 24.4 | 5.97/6.60 | 0 |
| g200 | real | 165.0 | 6.06 | 165 | 165 | 6.06/6.06 | 0.000 | 1.540 | 1.81 | 37.7 | 38.9 | 0.00/0.00 | 0 |
| bslow | none | 119.4 | 12.39 | 81 | 76 | 6.06/10.69 | 0.552 | 1.982 | 8.56 | 26.2 | 32.4 | 0.00/0.00 | 0 |
| bslow | oracle | 118.9 | 12.82 | 78 | 67 | 10.75/6.07 | 0.556 | 0.147 | 5.22 | 30.4 | 33.7 | 6.18/8.91 | 0 |
| bslow | research | 119.4 | 13.36 | 75 | 69 | 10.69/6.06 | 0.553 | 0.201 | 4.53 | 31.1 | 34.0 | 3.74/7.69 | 0 |
| bslow | real | 119.4 | 13.34 | 75 | 69 | 10.69/6.06 | 0.553 | 0.110 | 4.92 | 30.9 | 34.0 | 3.96/8.22 | 0 |
| lat2 | none | 128.0 | 11.91 | 84 | 77 | 6.06/9.57 | 0.449 | 0.980 | 3.52 | 21.1 | 23.3 | 0.00/0.00 | 0 |
| lat2 | oracle | 85.3 | 17.03 | 59 | 57 | 7.82/15.62 | 0.666 | 1.290 | 13.20 | 28.5 | 37.1 | 6.26/8.40 | 0 |
| lat2 | research | 127.9 | 12.02 | 83 | 77 | 6.06/9.57 | 0.449 | 0.280 | 3.12 | 22.0 | 24.8 | 0.30/2.69 | 0 |
| lat2 | real | 127.8 | 11.85 | 84 | 77 | 6.06/9.59 | 0.451 | 0.187 | 3.23 | 22.2 | 24.9 | 0.32/2.48 | 0 |
| lat1 | none | 65.2 | 17.57 | 57 | 55 | 14.46/16.20 | 0.116 | 1.455 | 3.34 | 15.7 | 17.6 | 0.00/0.00 | 0 |
| lat1 | oracle | 64.4 | 17.77 | 56 | 55 | 14.46/16.60 | 0.139 | 1.462 | 4.08 | 15.9 | 17.8 | 0.40/2.30 | 0 |
| lat1 | real | 65.2 | 17.57 | 57 | 55 | 14.46/16.20 | 0.116 | 1.455 | 3.34 | 15.7 | 17.6 | 0.00/0.00 | 0 |

| policy | scenarios | mean alt idx | mean age p50 - none (ms) | mean fps / none | fps < 98 % of none in |
|---|---|---|---|---|---|
| none | 24 | 0.455 | +0.00 | 1.000 | - |
| oracle | 24 | 0.504 | -5.04 | 0.900 | g90 g144 cpu_edge lh3 aslow x0.5 x1 x3 x6 hitch long fifo165 fifo165_90 lat2 4k8 aslow40 depth1  |
| oracle, without those | 7 | 0.267 | -9.09 | 0.994 | - |
| research | 24 | 0.453 | -0.01 | 0.999 | - |
| real | 24 | 0.454 | -0.29 | 0.999 | - |

The oracle's holds now buy age (`g144` 30.1 ms against 35.4 ms) by shrinking render-ahead, and pay for it in throughput
(-12 %) and alternation (0.489). It keeps throughput in seven scenarios only (`g200`, `fifo120`, `fifo60`, `cpu`, `lh2`,
`bslow`, `lat1`); three are display-bound, where the display already spaces the frames evenly and the holds cut age
(`g200` 37.8 to 23.7 ms), and in `bslow` it does not reduce alternation at all. At frame latency 1 (`lat1`, section 4
table) A's queue drains every frame and nothing pairs (alternation 0.116), at 65 fps: one card's rate. A policy that keeps
both cards busy and still drains A's queue before each B present was not built; by the argument of finding 1 it would
have to make A wait for B's present.

## 5. Failure cases, each with the trace that shows it

Trace columns: `card` the owner, `start` frame start, `kick` first forwarded submit, `bound` the layer's present entry, `done` the record's
fence (B: copy-out complete; A: forward submit complete), `ready` as the pacer was told (`ok` = `sample_ok`), `rel`
release, `elig` eligible for scan-out, `flip` scan-out, `d_flip` display interval, `age` flip - start, `I` the policy's
interval. Times in ms from frame 1000's start.

### F1. A deferred present on the graphics queue waits for later frames' A work (as specified, any policy)

| n | card | start | kick | bound | done | ready | ok | rel | why | hold | elig | flip | d_flip | age | I |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| 1000 | A | 0.00 | 0.86 | 8.87 | 23.73 | 23.729 | y | 23.73 | off | 0.00 | 39.00 | 39.00 | 9.21 | 39.0 | 0.00 |
| 1001 | B | 8.87 | 9.91 | 14.93 | 30.91 | 30.907 | y | 30.91 | off | 0.00 | 39.68 | 45.06 | 6.06 | 36.2 | 0.00 |
| 1002 | A | 15.69 | 16.82 | 23.73 | 39.00 | 38.997 | y | 39.00 | off | 0.00 | 53.08 | 53.08 | 8.02 | 37.4 | 0.00 |
| 1003 | B | 23.73 | 24.70 | 29.79 | 45.00 | 44.996 | y | 45.00 | off | 0.00 | 53.77 | 59.14 | 6.06 | 35.4 | 0.00 |
| 1004 | A | 30.91 | 32.09 | 39.00 | 53.08 | 53.080 | y | 53.08 | off | 0.00 | 67.73 | 67.73 | 8.59 | 36.8 | 0.00 |
| 1005 | B | 39.00 | 40.04 | 45.06 | 59.89 | 59.893 | y | 59.89 | off | 0.00 | 68.51 | 73.79 | 6.06 | 34.8 | 0.00 |

Frame 1000 (A) is ready at 23.73 and released at once, but becomes eligible at 39.00, which is when A finishes frame 1002.
The game submitted frame 1002's work at 16.82, before the release. Frame 1001 (B) is released at 30.91 and eligible at
39.68 (behind the same work, plus its copy-in). The panel shows 1000 at 39.00 and 1001 one 165 Hz frame later. The same
happens every pair. The cards' completions are spread through the period (`done` 23.73, 30.91, 39.00, 45.00); the
bunching is made by the present signal's queue position, not by the cards. No release can be earlier than ready, and
any later release only lands behind more A work while the game keeps its render-ahead; that is why the oracle loses
throughput here (`g144` oracle: -13 % fps, section 4) and why section 4.1's throttling trades throughput for age.

### F2. Holding an A frame on the graphics queue costs it a whole A frame (as specified; `bslow`, `slower`)

`none`, then `real`, same workload:

| n | card | start | kick | bound | done | ready | ok | rel | why | hold | elig | flip | d_flip | age | I |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| 1000 | A | 0.00 | 0.64 | 2.58 | 14.15 | 15.616 | n | 15.62 | off | 0.00 | 16.15 | 22.21 | 6.06 | 22.2 | 0.00 |
| 1001 | B | 2.58 | 3.40 | 5.85 | 31.86 | 31.858 | y | 31.86 | off | 0.00 | 32.44 | 32.44 | 10.23 | 29.9 | 0.00 |
| 1002 | A | 15.57 | 16.74 | 20.27 | 31.01 | 31.908 | n | 31.91 | off | 0.00 | 32.44 | 38.50 | 6.06 | 22.9 | 0.00 |
| 1003 | B | 20.27 | 21.17 | 23.88 | 48.30 | 48.298 | y | 48.30 | off | 0.00 | 48.88 | 48.88 | 10.38 | 28.6 | 0.00 |
| 1004 | A | 31.86 | 32.98 | 36.33 | 47.10 | 48.348 | n | 48.35 | off | 0.00 | 48.88 | 54.94 | 6.06 | 23.1 | 0.00 |
| 1005 | B | 36.33 | 37.15 | 39.64 | 65.87 | 65.868 | y | 65.87 | off | 0.00 | 66.45 | 66.45 | 11.51 | 30.1 | 0.00 |

| n | card | start | kick | bound | done | ready | ok | rel | why | hold | elig | flip | d_flip | age | I |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| 1000 | A | 0.00 | 0.64 | 2.58 | 14.15 | 15.616 | n | 23.02 | metered | 7.41 | 31.01 | 31.01 | 10.80 | 31.0 | 8.29 |
| 1001 | B | 2.58 | 7.62 | 7.70 | 31.86 | 31.858 | y | 31.86 | next_ready | 0.00 | 32.44 | 37.07 | 6.06 | 34.5 | 8.29 |
| 1002 | A | 15.57 | 16.74 | 20.27 | 31.01 | 31.908 | n | 39.30 | metered | 7.39 | 47.10 | 47.10 | 10.04 | 31.5 | 8.27 |
| 1003 | B | 20.27 | 23.12 | 23.88 | 48.30 | 48.298 | y | 48.30 | next_ready | 0.00 | 48.88 | 53.16 | 6.06 | 32.9 | 8.27 |
| 1004 | A | 31.86 | 32.98 | 36.33 | 47.10 | 48.348 | n | 55.74 | metered | 7.39 | 61.54 | 61.54 | 8.37 | 29.7 | 8.26 |
| 1005 | B | 36.33 | 39.40 | 39.64 | 65.87 | 65.868 | y | 65.87 | next_ready | 0.00 | 66.45 | 67.60 | 6.06 | 31.3 | 8.26 |

Under `real`, frame 1002 (A) is ready at 31.91 and held 7.39 ms to 39.30. By then the game has submitted frame 1004's A
work (kick 32.98), so 1002 becomes eligible only at 47.10, when 1004's work is done, instead of 32.44. Every B frame
leaves at once (`next_ready`: the A frame behind it is already done), so only A frames are held, and each hold costs
one A frame. Median age rises 6.6 ms in `bslow` and 9.7 ms in `slower`, and alternation does not improve.

### F3. The copy-in after the hold eats the hold (P1's order; own queue, `x3`)

P1 order (pace, then copy-in), then research 9.1 order (copy-in, then pace), both with an own present queue:

| n | card | start | kick | bound | done | ready | ok | rel | why | hold | elig | flip | d_flip | age | I |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| 1000 | A | 0.00 | 1.15 | 4.58 | 14.62 | 14.658 | n | 21.58 | metered | 6.92 | 21.58 | 22.17 | 6.06 | 22.2 | 7.75 |
| 1001 | B | 4.58 | 7.13 | 7.95 | 30.16 | 30.162 | y | 30.16 | next_ready | 0.00 | 31.66 | 31.66 | 9.49 | 27.1 | 7.75 |
| 1002 | A | 14.61 | 15.68 | 18.88 | 28.95 | 30.212 | n | 37.14 | metered | 6.93 | 37.14 | 37.72 | 6.06 | 23.1 | 7.75 |
| 1003 | B | 18.88 | 21.68 | 23.25 | 46.04 | 46.041 | y | 46.04 | next_ready | 0.00 | 47.54 | 47.54 | 9.82 | 28.7 | 7.75 |

| n | card | start | kick | bound | done | ready | ok | rel | why | hold | elig | flip | d_flip | age | I |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| 1000 | A | 0.00 | 1.60 | 4.58 | 15.08 | 16.158 | n | 23.08 | metered | 6.92 | 23.08 | 23.08 | 6.97 | 23.1 | 7.75 |
| 1001 | B | 4.58 | 8.63 | 8.71 | 30.16 | 31.662 | y | 31.66 | next_ready | 0.00 | 31.66 | 31.66 | 8.58 | 27.1 | 7.75 |
| 1002 | A | 14.61 | 16.21 | 18.88 | 29.48 | 31.712 | n | 38.64 | metered | 6.93 | 38.64 | 38.64 | 6.98 | 24.0 | 7.75 |
| 1003 | B | 18.88 | 23.18 | 23.26 | 46.04 | 47.541 | y | 47.54 | next_ready | 0.00 | 47.54 | 47.54 | 8.90 | 28.7 | 7.75 |

With P1's order the pacer releases the A frame 6.98 ms after B's release. B's frame becomes eligible 1.5 ms after its release
(copy-in), so the A frame lands 5.48 ms after it on the display, and the 165 Hz cap makes that 6.06. The display
alternation stays at none's 0.445 while the pacer's own statistic says 0.20. With the copy-in first, `ready` is the copy-in
completion, release and eligibility coincide, and the display intervals become 6.97 / 8.58 (the alpha residual only).

### F4. Warm-up that never ends (real pacer; A the slower card; `aslow40`)

| n | card | start | kick | bound | done | ready | ok | rel | why | hold | elig | flip | d_flip | age | I |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| 1000 | A | 0.00 | 1.03 | 4.13 | 36.55 | 36.546 | y | 36.55 | warmup | 0.00 | 36.55 | 36.55 | 13.22 | 36.5 | 9.81 |
| 1001 | B | 17.27 | 18.32 | 21.46 | 33.56 | 37.181 | n | 37.18 | warmup | 0.00 | 37.18 | 42.61 | 6.06 | 25.3 | 9.79 |
| 1002 | A | 21.46 | 22.49 | 25.58 | 55.59 | 55.592 | y | 55.59 | warmup | 0.00 | 55.59 | 55.59 | 12.99 | 34.1 | 9.79 |
| 1003 | B | 36.55 | 37.69 | 41.11 | 53.10 | 56.227 | n | 56.23 | warmup | 0.00 | 56.23 | 61.65 | 6.06 | 25.1 | 9.76 |

Every B record is `ok = n`: its fence (done 33.56) signalled while the present thread was still waiting for the slower A
frame ahead (ready 36.55). The real pacer takes no exact B sample, and the upper-bound sample only counts when it is
*below* `S_B`. So `samples_b` stays at 1 from start-up to the end of the run, and every frame is released `warmup`. The
research rule, which samples every observation, paces the same run to 0.202. Threshold (`pace_sim warmup`):

| structure | A / B GPU time | none alt idx | real alt idx | real `warmup` releases | real samples_b at the end | research alt idx |
|---|---|---|---|---|---|---|
| as specified | 1.00 | 0.341 | 0.350 | 0 | 1481 | 0.350 |
| as specified | 1.10 | 0.490 | 0.490 | 0 | 720 | 0.490 |
| as specified | 1.20 | 0.611 | 0.611 | 0 | 91 | 0.611 |
| as specified | 1.25 | 0.664 | 0.664 | 0 | 8 | 0.664 |
| as specified | 1.30 | 0.713 | 0.713 | 0 | 1 | 0.713 |
| as specified | 1.40 | 0.801 | 0.801 | 0 | 1 | 0.801 |
| as specified | 1.60 | 0.946 | 0.946 | 0 | 1 | 0.946 |
| own+first+gate | 1.00 | 0.344 | 0.099 | 0 | 1500 | 0.199 |
| own+first+gate | 1.10 | 0.433 | 0.099 | 0 | 1049 | 0.199 |
| own+first+gate | 1.20 | 0.562 | 0.109 | 0 | 322 | 0.200 |
| own+first+gate | 1.25 | 0.619 | 0.112 | 0 | 83 | 0.201 |
| own+first+gate | 1.30 | 0.672 | 0.116 | 0 | 8 | 0.201 |
| own+first+gate | 1.40 | 0.765 | 0.117 | 0 | 1 | 0.202 |
| own+first+gate | 1.60 | 0.918 | 0.117 | 0 | 1 | 0.202 |

### F5. Display-bound runs read as `late` and `cpu_bound` (`g200`, `fifo120`, `fifo60`)

| n | card | start | kick | bound | done | ready | ok | rel | why | hold | elig | flip | d_flip | age | I |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| 1000 | A | 0.00 | 6.76 | 12.78 | 16.86 | - | - | 12.78 | inline | 0.00 | 16.86 | 37.02 | 6.06 | 37.0 | 5.31 |
| 1001 | B | 5.22 | 12.83 | 18.84 | 23.43 | 23.432 | y | 23.43 | late | 0.00 | 29.33 | 43.08 | 6.06 | 37.9 | 5.31 |
| 1002 | A | 11.04 | 18.89 | 24.90 | 29.43 | - | - | 24.90 | inline | 0.00 | 29.43 | 49.14 | 6.06 | 38.1 | 5.31 |
| 1003 | B | 16.86 | 24.95 | 30.96 | 35.42 | 35.422 | y | 35.42 | cpu_bound | 0.00 | 41.34 | 55.20 | 6.06 | 38.3 | 5.31 |

The pair could deliver 200 fps; the panel takes 165. The pacer's I (5.31 ms, from service times) is below the cadence the
display enforces (6.06 ms). The application's cadence `c_app` therefore exceeds 1.1 I (`cpu_bound`). An inline A frame's
release is its present *call* (12.78), well before it is done (16.86) or shown (37.02), so the next B frame looks more
than 2 I late (`late`). Over the window, `g200` releases 726 frames `late` and 624 `cpu_bound` with 1 metered; `fifo120`
708 and 644. Nothing goes wrong on screen (the display paces), but the counters say "late" and "CPU-bound" for a
GPU-rich, display-bound run, and age stays at twice what a display-rate limiter would give (section 7, oracle rows).

### F6. The gate costs throughput at frame latency 2 (`lat2`, recommended structure)

`lat2` with own queue, copy-in first and the gate: `none` 128.0 fps, `real` 123.3 fps (-3.7 %), with alternation 0.444
to 0.303 and median age -0.6 ms. With only two frames in flight, a held release delays the game's next frame start by
the hold, and the GPUs idle. Without the gate the same run loses nothing (`pace_sim sweep own+first`).

### F7. MAILBOX: pacing removes most drops

`mailbox` (recommended structure, section 7): `none` shows 74 fps of 136 rendered, because bunched pairs land inside one refresh and the older
frame is dropped. `real` shows 136 fps with p99 12.1 ms against 18.2 ms; the oracle (with P from the rendered rate) also
shows 136 fps. The tool's verdict flags `real` only because age is measured over shown frames, and under `none` the
frames that survive are the young ones. Read it as a large improvement. For the same reason `mailbox` is left out of
every mean in sections 6, 7.1 and 8 (it still counts in "worse than none"): its fps ratio alone (1.84) would lift a mean
over 27 scenarios by 3 %.

### F8. What the pacer's own statistics would say

`rel alt` against `alt idx` in section 4: `g90` real 0.185 at release, 0.948 at the display; `bslow` 0.201 against 0.553;
`x3` 0.180 against 0.447. On the two-card day an `AFR_PACE` line with `alt_pm` about 200 would read as "pacing works"
while the screen alternates. The pacer's numbers become display numbers only when release equals eligibility (own queue
plus copy-in first) or when the layer records a display time.

## 6. Structural variants (the real pacer against none, the same structure for both)

`pace_sim structure`. Means over the 26 scenarios other than `mailbox` (F7); "worse than none" counts all 27; "age p50"
is the mean of per-scenario medians; the last column is the worst scenario's frame rate against none:

| variant | scenarios | worse than none | mean alt idx (none) | mean ft p99 / none | mean age p50 - none (ms) | mean hold (ms) | mean fps / none | min fps / none |
|---|---|---|---|---|---|---|---|---|
| default | 27 | 18 (g90 g144 cpu_edge lh3 bslow aslow x3 x6 hitch long fifo165 fifo165_90 mailbox lat2 4k8 depth1 faster slower) | 0.464 (0.466) | 0.934 | +1.06 | 2.07 | 0.999 | 0.985 (depth1) |
| gate (9.4) | 27 | 16 (g90 g144 cpu_edge lh3 bslow x3 x6 hitch long fifo165_90 mailbox lat2 4k8 depth1 faster slower) | 0.469 (0.466) | 0.935 | -0.09 | 2.00 | 0.999 | 0.985 (depth1) |
| own A present queue | 27 | 6 (lh3 x3 hitch long fifo165 mailbox) | 0.226 (0.457) | 0.911 | +0.87 | 2.82 | 0.999 | 0.994 (depth1) |
| own queue + every frame a record | 27 | 6 (lh3 x3 hitch long fifo165 mailbox) | 0.225 (0.457) | 0.911 | +0.88 | 2.81 | 0.999 | 0.992 (hitch) |
| own queue + gate | 27 | 1 (mailbox) | 0.224 (0.457) | 0.911 | -0.53 | 2.74 | 0.999 | 0.994 (depth1) |
| own queue + gate + every frame a record | 27 | 1 (mailbox) | 0.223 (0.457) | 0.911 | -0.53 | 2.73 | 0.999 | 0.991 (hitch) |
| copy-in before the hold (gfx queue) | 27 | 22 (g90 g144 cpu cpu_edge lh3 bslow aslow x0.5 x1 x3 x6 hitch long fifo165 fifo165_90 mailbox lat2 4k8 aslow40 depth1 faster slower) | 0.463 (0.497) | 1.011 | +5.56 | 4.42 | 0.978 | 0.558 (depth1) |
| own queue + copy-in first | 27 | 4 (hitch long fifo165 mailbox) | 0.113 (0.459) | 0.876 | +1.15 | 2.93 | 0.999 | 0.989 (long) |
| own queue + copy-in first + gate | 27 | 2 (mailbox lat2) | 0.114 (0.459) | 0.879 | -0.87 | 2.75 | 0.997 | 0.964 (lat2) |

"Own A present queue" means the copy-in and the real present go to an A queue that carries none of the game's frame work.
It has no effect on the number of inline frames: in GPU-bound play every A frame is already a record (inline share 0 %
in every GPU-bound scenario), so "every frame a record" changes nothing. "Copy-in before the hold" on the graphics queue
alone is the worst variant (+5.4 ms): the present thread then waits for the copy-in behind A's queued work *before*
pacing, and still presents behind more.

## 7. The recommended structure: own queue, copy-in first, gate

`pace_sim variant own+first+gate` (research rows omitted where equal to real):

| scenario | policy | fps | ft p99 | 1% low | 0.1% low | ft A/B mean | alt idx | rel alt | anim p99 | age p50 | age p99 | hold mean/p99 | rep/1k |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| g90 | none | 87.0 | 19.10 | 52 | 50 | 6.17/16.81 | 0.926 | 1.633 | 13.15 | 33.9 | 43.1 | 0.00/0.00 | 0 |
| g90 | oracle | 86.8 | 12.63 | 79 | 74 | 11.49/11.56 | 0.006 | 0.006 | 1.53 | 34.5 | 36.5 | 7.32/11.44 | 0 |
| g90 | research | 87.0 | 14.84 | 67 | 64 | 10.35/12.63 | 0.198 | 0.198 | 4.76 | 34.3 | 38.7 | 3.89/10.54 | 0 |
| g90 | real | 87.0 | 14.10 | 71 | 67 | 10.95/12.04 | 0.095 | 0.095 | 3.50 | 34.4 | 38.0 | 4.29/11.26 | 0 |
| g144 | none | 136.4 | 10.00 | 100 | 94 | 6.06/8.60 | 0.346 | 1.845 | 6.32 | 23.1 | 28.1 | 0.00/0.00 | 0 |
| g144 | oracle | 136.1 | 7.96 | 126 | 114 | 7.33/7.36 | 0.005 | 0.005 | 0.97 | 22.0 | 23.2 | 4.87/7.28 | 0 |
| g144 | research | 136.4 | 9.47 | 106 | 98 | 6.60/8.06 | 0.200 | 0.200 | 3.14 | 21.9 | 24.9 | 2.84/6.70 | 0 |
| g144 | real | 136.4 | 9.09 | 110 | 102 | 6.97/7.69 | 0.099 | 0.099 | 2.32 | 21.9 | 24.5 | 3.09/7.17 | 0 |
| g200 | none | 165.0 | 6.06 | 165 | 165 | 6.06/6.06 | 0.000 | 1.653 | 2.22 | 38.0 | 39.4 | 0.00/0.00 | 0 |
| g200 | oracle | 165.0 | 6.06 | 165 | 165 | 6.06/6.06 | 0.000 | 0.000 | 0.00 | 18.2 | 18.2 | 5.71/6.01 | 0 |
| g200 | research | 165.0 | 6.06 | 165 | 165 | 6.06/6.06 | 0.000 | 1.629 | 2.74 | 37.7 | 39.4 | 0.07/1.69 | 0 |
| g200 | real | 165.0 | 6.06 | 165 | 165 | 6.06/6.06 | 0.000 | 1.624 | 2.74 | 37.6 | 39.4 | 0.10/2.04 | 0 |
| cpu | none | 111.1 | 12.64 | 79 | 75 | 7.86/10.15 | 0.277 | 1.289 | 3.41 | 16.8 | 18.9 | 0.00/0.00 | 0 |
| cpu | oracle | 110.5 | 11.95 | 84 | 76 | 8.86/9.24 | 0.042 | 0.232 | 3.03 | 22.3 | 27.0 | 5.47/8.96 | 0 |
| cpu | research | 111.1 | 12.64 | 79 | 75 | 7.86/10.15 | 0.276 | 1.288 | 3.41 | 16.8 | 18.9 | 0.00/0.00 | 0 |
| cpu | real | 111.1 | 12.64 | 79 | 75 | 7.89/10.12 | 0.271 | 1.282 | 3.41 | 16.8 | 18.9 | 0.03/1.03 | 0 |
| cpu_edge | none | 136.4 | 10.02 | 100 | 95 | 6.06/8.60 | 0.346 | 1.702 | 4.16 | 22.0 | 25.6 | 0.00/0.00 | 0 |
| cpu_edge | oracle | 136.1 | 8.02 | 125 | 114 | 7.33/7.37 | 0.005 | 0.005 | 1.13 | 22.0 | 23.2 | 4.26/7.28 | 0 |
| cpu_edge | research | 136.4 | 9.50 | 105 | 101 | 6.60/8.06 | 0.199 | 0.199 | 2.92 | 21.7 | 24.6 | 2.52/6.66 | 0 |
| cpu_edge | real | 136.4 | 9.11 | 110 | 106 | 6.97/7.69 | 0.099 | 0.099 | 2.27 | 21.8 | 24.3 | 2.75/7.13 | 0 |
| lh2 | none | 72.9 | 26.89 | 37 | 37 | 6.06/21.39 | 1.116 | 1.993 | 22.69 | 43.1 | 57.9 | 0.00/0.00 | 201 |
| lh2 | oracle | 72.7 | 15.18 | 66 | 60 | 13.72/13.80 | 0.006 | 0.006 | 2.02 | 41.2 | 43.7 | 10.11/13.67 | 0 |
| lh2 | research | 72.9 | 17.80 | 56 | 53 | 12.35/15.10 | 0.201 | 0.201 | 5.84 | 41.0 | 46.4 | 6.15/12.64 | 1 |
| lh2 | real | 72.9 | 17.11 | 58 | 55 | 13.04/14.41 | 0.114 | 0.114 | 4.47 | 41.1 | 45.7 | 6.50/13.48 | 1 |
| lh3 | none | 96.1 | 26.89 | 37 | 37 | 8.68/12.14 | 0.551 | 0.883 | 17.34 | 31.8 | 43.5 | 0.00/0.00 | 16 |
| lh3 | oracle | 95.4 | 12.39 | 81 | 69 | 10.42/10.54 | 0.012 | 0.012 | 2.96 | 31.2 | 34.3 | 5.66/10.36 | 0 |
| lh3 | research | 96.0 | 17.70 | 56 | 52 | 9.71/11.12 | 0.176 | 0.176 | 8.65 | 30.6 | 37.6 | 2.91/9.72 | 0 |
| lh3 | real | 96.0 | 13.98 | 72 | 65 | 10.21/10.62 | 0.056 | 0.056 | 4.78 | 30.9 | 35.9 | 4.78/10.63 | 0 |
| bslow | none | 119.4 | 12.39 | 81 | 76 | 6.06/10.69 | 0.553 | 1.987 | 8.56 | 26.2 | 32.4 | 0.00/0.00 | 0 |
| bslow | oracle | 119.1 | 9.18 | 109 | 100 | 8.38/8.42 | 0.005 | 0.005 | 1.03 | 25.1 | 26.5 | 5.83/8.33 | 0 |
| bslow | research | 119.4 | 10.88 | 92 | 85 | 7.54/9.21 | 0.201 | 0.201 | 3.54 | 25.0 | 28.3 | 3.74/7.69 | 0 |
| bslow | real | 119.4 | 10.46 | 96 | 88 | 7.96/8.80 | 0.110 | 0.110 | 2.69 | 25.1 | 27.9 | 3.96/8.22 | 0 |
| aslow | none | 119.2 | 12.38 | 81 | 77 | 10.72/6.06 | 0.555 | 1.831 | 8.66 | 25.4 | 31.8 | 0.00/0.00 | 0 |
| aslow | oracle | 119.0 | 9.02 | 111 | 104 | 8.42/8.39 | 0.003 | 0.003 | 0.76 | 25.2 | 26.2 | 5.78/8.34 | 0 |
| aslow | research | 119.2 | 10.89 | 92 | 87 | 9.23/7.55 | 0.200 | 0.200 | 3.52 | 25.1 | 28.3 | 3.43/7.07 | 0 |
| aslow | real | 119.2 | 10.47 | 96 | 90 | 8.81/7.97 | 0.107 | 0.107 | 2.71 | 25.1 | 27.9 | 3.67/7.60 | 0 |
| x0.5 | none | 139.8 | 9.65 | 104 | 98 | 6.22/8.08 | 0.293 | 1.296 | 5.81 | 21.8 | 26.8 | 0.00/0.00 | 0 |
| x0.5 | oracle | 139.4 | 7.89 | 127 | 114 | 7.15/7.19 | 0.005 | 0.005 | 1.03 | 21.5 | 22.8 | 4.33/7.10 | 0 |
| x0.5 | research | 139.8 | 9.26 | 108 | 102 | 6.57/7.74 | 0.189 | 0.189 | 2.97 | 21.3 | 24.1 | 1.89/6.55 | 0 |
| x0.5 | real | 139.8 | 8.84 | 113 | 106 | 6.88/7.42 | 0.089 | 0.089 | 2.18 | 21.3 | 23.8 | 2.16/7.00 | 0 |
| x1 | none | 137.0 | 9.89 | 101 | 94 | 6.06/8.53 | 0.338 | 1.758 | 6.21 | 22.8 | 27.7 | 0.00/0.00 | 0 |
| x1 | oracle | 136.7 | 8.05 | 124 | 110 | 7.30/7.34 | 0.006 | 0.006 | 1.04 | 21.9 | 23.3 | 4.81/7.25 | 0 |
| x1 | research | 137.0 | 9.38 | 107 | 99 | 6.57/8.02 | 0.199 | 0.199 | 3.04 | 21.8 | 24.7 | 2.67/6.69 | 0 |
| x1 | real | 137.0 | 8.97 | 111 | 102 | 6.94/7.65 | 0.097 | 0.098 | 2.23 | 21.8 | 24.3 | 2.92/7.16 | 0 |
| x3 | none | 128.2 | 11.00 | 91 | 86 | 6.06/9.53 | 0.445 | 1.981 | 7.25 | 25.3 | 30.7 | 0.00/0.00 | 0 |
| x3 | oracle | 127.9 | 8.49 | 118 | 108 | 7.80/7.83 | 0.005 | 0.005 | 0.91 | 23.4 | 24.6 | 5.16/7.75 | 0 |
| x3 | research | 128.2 | 10.05 | 100 | 94 | 7.02/8.58 | 0.200 | 0.200 | 3.22 | 23.3 | 26.2 | 3.40/7.13 | 0 |
| x3 | real | 128.2 | 9.62 | 104 | 98 | 7.41/8.19 | 0.102 | 0.102 | 2.36 | 23.3 | 25.7 | 3.63/7.62 | 0 |
| x6 | none | 116.9 | 12.46 | 80 | 77 | 6.06/11.05 | 0.583 | 1.989 | 8.78 | 28.5 | 35.1 | 0.00/0.00 | 0 |
| x6 | oracle | 116.6 | 9.20 | 109 | 101 | 8.56/8.60 | 0.005 | 0.005 | 0.92 | 25.7 | 26.9 | 5.34/8.51 | 0 |
| x6 | research | 116.9 | 10.81 | 92 | 89 | 7.70/9.41 | 0.200 | 0.200 | 3.27 | 25.5 | 28.4 | 3.82/7.79 | 0 |
| x6 | real | 116.9 | 10.40 | 96 | 92 | 8.13/8.98 | 0.107 | 0.107 | 2.43 | 25.6 | 28.0 | 4.04/8.31 | 0 |
| hitch | none | 133.3 | 12.91 | 77 | 35 | 6.28/8.73 | 0.365 | 1.677 | 23.41 | 22.6 | 28.4 | 0.00/0.00 | 7 |
| hitch | oracle | 130.1 | 12.97 | 77 | 32 | 7.58/7.80 | 0.038 | 0.064 | 22.72 | 22.5 | 22.7 | 5.99/7.46 | 7 |
| hitch | research | 132.9 | 12.97 | 77 | 32 | 6.82/8.22 | 0.203 | 0.223 | 23.32 | 21.9 | 25.3 | 2.75/6.82 | 7 |
| hitch | real | 132.4 | 12.97 | 77 | 32 | 7.19/7.92 | 0.114 | 0.133 | 22.92 | 22.0 | 26.1 | 3.62/7.56 | 7 |
| long | none | 129.9 | 27.58 | 36 | 32 | 6.59/8.80 | 0.410 | 1.654 | 25.46 | 23.1 | 46.9 | 0.00/0.00 | 18 |
| long | oracle | 125.1 | 26.89 | 37 | 37 | 7.92/8.07 | 0.092 | 0.073 | 19.19 | 23.1 | 42.3 | 6.48/7.65 | 14 |
| long | research | 129.4 | 26.89 | 37 | 32 | 7.21/8.24 | 0.221 | 0.239 | 22.08 | 22.0 | 44.5 | 3.28/8.01 | 18 |
| long | real | 129.2 | 26.89 | 37 | 33 | 7.47/8.01 | 0.168 | 0.204 | 21.50 | 22.1 | 45.5 | 3.52/9.33 | 19 |
| fifo165 | none | 136.0 | 12.12 | 83 | 83 | 6.06/8.64 | 0.351 | 1.861 | 8.58 | 26.5 | 32.6 | 0.00/0.00 | 213 |
| fifo165 | oracle | 135.8 | 12.12 | 83 | 83 | 7.32/7.41 | 0.354 | 0.005 | 4.77 | 25.1 | 28.1 | 4.67/7.30 | 215 |
| fifo165 | research | 136.1 | 12.12 | 83 | 83 | 6.75/7.95 | 0.350 | 0.200 | 5.64 | 25.1 | 29.6 | 2.88/6.70 | 212 |
| fifo165 | real | 136.1 | 12.12 | 83 | 83 | 7.06/7.64 | 0.350 | 0.099 | 5.31 | 25.1 | 29.2 | 3.11/7.15 | 212 |
| fifo120 | none | 120.0 | 8.33 | 120 | 120 | 8.33/8.33 | 0.000 | 1.619 | 2.88 | 52.3 | 54.1 | 0.00/0.00 | 0 |
| fifo120 | oracle | 120.0 | 8.33 | 120 | 120 | 8.33/8.33 | 0.000 | 0.000 | 0.00 | 26.7 | 26.7 | 7.98/8.28 | 0 |
| fifo120 | research | 120.0 | 8.33 | 120 | 120 | 8.33/8.33 | 0.000 | 1.611 | 3.43 | 52.0 | 54.0 | 0.03/1.65 | 0 |
| fifo120 | real | 120.0 | 8.33 | 120 | 120 | 8.33/8.33 | 0.000 | 1.609 | 3.43 | 52.0 | 54.0 | 0.05/2.15 | 0 |
| fifo60 | none | 60.0 | 16.67 | 60 | 60 | 16.67/16.67 | 0.000 | 0.829 | 4.35 | 110.7 | 113.4 | 0.00/0.00 | 0 |
| fifo60 | oracle | 60.0 | 16.67 | 60 | 60 | 16.67/16.67 | 0.000 | 0.000 | 0.00 | 59.1 | 59.1 | 16.32/16.62 | 0 |
| fifo60 | real | 60.0 | 16.67 | 60 | 60 | 16.67/16.67 | 0.000 | 0.829 | 4.94 | 110.4 | 113.3 | 0.00/0.00 | 0 |
| fifo165_90 | none | 86.8 | 18.18 | 55 | 41 | 6.17/16.88 | 0.930 | 1.652 | 13.71 | 37.3 | 47.8 | 0.00/0.00 | 901 |
| fifo165_90 | oracle | 86.6 | 12.12 | 83 | 55 | 11.49/11.60 | 0.103 | 0.005 | 5.46 | 37.7 | 41.1 | 7.41/11.47 | 905 |
| fifo165_90 | research | 86.8 | 18.18 | 55 | 55 | 10.32/12.73 | 0.241 | 0.198 | 8.21 | 37.5 | 43.4 | 3.97/10.56 | 901 |
| fifo165_90 | real | 86.8 | 18.18 | 55 | 55 | 10.96/12.08 | 0.167 | 0.096 | 7.44 | 37.5 | 42.8 | 4.38/11.29 | 900 |
| mailbox | none | 74.1 | 18.18 | 55 | 55 | 13.64/11.91 | 0.341 | 1.853 | 8.47 | 19.1 | 27.2 | 0.00/0.00 | 0 |
| mailbox | oracle | 136.0 | 12.12 | 83 | 83 | 7.36/7.34 | 0.352 | 0.005 | 4.79 | 25.1 | 28.1 | 4.81/7.29 | 0 |
| mailbox | research | 136.3 | 12.12 | 83 | 83 | 6.55/8.12 | 0.348 | 0.200 | 5.65 | 25.1 | 29.5 | 2.86/6.70 | 0 |
| mailbox | real | 136.3 | 12.12 | 83 | 83 | 6.86/7.81 | 0.348 | 0.099 | 5.33 | 25.1 | 29.2 | 3.10/7.16 | 0 |
| lat2 | none | 128.0 | 11.00 | 91 | 87 | 6.08/9.55 | 0.444 | 1.129 | 3.80 | 16.8 | 19.5 | 0.00/0.00 | 0 |
| lat2 | oracle | 122.7 | 9.78 | 102 | 97 | 7.84/8.46 | 0.080 | 0.080 | 1.83 | 16.2 | 17.8 | 0.68/3.13 | 0 |
| lat2 | research | 123.3 | 10.83 | 92 | 89 | 6.88/9.33 | 0.303 | 0.309 | 2.38 | 16.2 | 18.0 | 0.59/3.27 | 0 |
| lat2 | real | 123.3 | 10.41 | 96 | 92 | 7.28/8.93 | 0.208 | 0.209 | 2.26 | 16.2 | 17.9 | 0.59/3.21 | 0 |
| lat1 | none | 65.2 | 17.57 | 57 | 55 | 14.46/16.20 | 0.116 | 1.531 | 3.34 | 15.7 | 17.6 | 0.00/0.00 | 0 |
| lat1 | oracle | 63.6 | 17.60 | 57 | 55 | 15.04/16.38 | 0.090 | 1.468 | 3.65 | 15.8 | 17.6 | 0.18/1.72 | 0 |
| lat1 | real | 64.0 | 17.59 | 57 | 55 | 15.04/16.20 | 0.082 | 1.465 | 3.34 | 15.7 | 17.6 | 0.00/0.00 | 0 |
| 4k8 | none | 119.3 | 12.15 | 82 | 79 | 6.06/10.70 | 0.553 | 1.989 | 8.48 | 27.9 | 34.2 | 0.00/0.00 | 0 |
| 4k8 | oracle | 119.0 | 9.07 | 110 | 100 | 8.38/8.42 | 0.005 | 0.005 | 0.93 | 25.1 | 26.6 | 5.33/8.33 | 0 |
| 4k8 | research | 119.3 | 10.68 | 94 | 89 | 7.54/9.22 | 0.200 | 0.200 | 3.31 | 25.0 | 28.0 | 3.74/7.66 | 0 |
| 4k8 | real | 119.3 | 10.27 | 97 | 93 | 7.96/8.80 | 0.106 | 0.106 | 2.49 | 25.1 | 27.6 | 3.96/8.16 | 0 |
| aslow40 | none | 101.8 | 15.57 | 64 | 62 | 13.58/6.06 | 0.765 | 1.870 | 11.86 | 30.8 | 38.1 | 0.00/0.00 | 0 |
| aslow40 | oracle | 101.5 | 10.81 | 93 | 87 | 9.88/9.82 | 0.006 | 0.006 | 1.41 | 29.5 | 31.2 | 6.82/9.77 | 0 |
| aslow40 | research | 101.8 | 12.82 | 78 | 74 | 10.80/8.84 | 0.202 | 0.202 | 4.23 | 29.3 | 33.3 | 4.10/8.45 | 0 |
| aslow40 | real | 101.8 | 12.35 | 81 | 77 | 10.31/9.33 | 0.117 | 0.117 | 3.24 | 29.4 | 32.8 | 4.35/9.06 | 0 |
| depth1 | none | 130.9 | 10.67 | 94 | 90 | 6.06/9.21 | 0.413 | 1.959 | 6.92 | 23.9 | 29.1 | 0.00/0.00 | 0 |
| depth1 | oracle | 128.6 | 9.09 | 110 | 105 | 7.65/7.91 | 0.035 | 0.035 | 1.61 | 23.2 | 24.9 | 0.88/3.31 | 0 |
| depth1 | research | 130.9 | 9.82 | 102 | 96 | 6.89/8.39 | 0.202 | 0.202 | 3.14 | 22.8 | 25.7 | 0.60/3.31 | 0 |
| depth1 | real | 130.5 | 9.47 | 106 | 100 | 7.25/8.08 | 0.113 | 0.113 | 2.42 | 22.9 | 25.3 | 0.65/3.41 | 0 |
| faster | none | 113.1 | 18.82 | 53 | 51 | 6.19/11.50 | 0.604 | 1.284 | 12.75 | 14.7 | 42.8 | 0.00/0.00 | 0 |
| faster | oracle | 99.7 | 16.04 | 62 | 59 | 8.86/11.20 | 0.234 | 0.234 | 7.55 | 26.5 | 39.9 | 6.16/8.79 | 0 |
| faster | research | 112.8 | 14.52 | 69 | 65 | 8.09/9.64 | 0.180 | 0.378 | 4.47 | 14.9 | 38.3 | 2.13/10.49 | 0 |
| faster | real | 112.9 | 13.88 | 72 | 68 | 8.34/9.37 | 0.122 | 0.301 | 3.26 | 14.8 | 37.7 | 2.31/11.20 | 0 |
| slower | none | 110.1 | 18.81 | 53 | 51 | 6.14/12.04 | 0.654 | 1.488 | 15.89 | 36.7 | 46.2 | 0.00/0.00 | 0 |
| slower | oracle | 95.8 | 15.79 | 63 | 60 | 9.12/11.76 | 0.256 | 0.256 | 7.07 | 31.2 | 39.8 | 5.97/9.04 | 0 |
| slower | research | 110.0 | 14.65 | 68 | 63 | 8.46/9.71 | 0.143 | 0.287 | 4.93 | 35.4 | 38.6 | 2.75/10.58 | 0 |
| slower | real | 110.0 | 13.91 | 72 | 68 | 8.79/9.38 | 0.069 | 0.163 | 3.37 | 35.3 | 38.0 | 3.03/11.26 | 0 |

Reading: the oracle shows that even display intervals are reachable at no cost in median age (`g144`: 0.005 at 22.0 ms
against none's 0.346 at 23.1 ms). The real pacer gets most of the way (0.200). In display-bound runs (`g200`,
`fifo120`, `fifo60`) the oracle halves the age (38 to 18 ms, 52 to 27 ms, 111 to 59 ms) by holding frames to the display
rate through the gate. The real pacer does nothing there (F5).

### 7.1 Policy means (`pace_sim summary own+first+gate`)

Over the 24 steady AFR scenarios (`mailbox`, `faster` and `slower` left out: F7, and the oracle's P is wrong after a
step). "age p50 - none" is the mean of per-scenario median differences. The second row of each policy leaves out the
scenarios where it loses more than 2 % of none's frame rate:

| policy | scenarios | mean alt idx | mean age p50 - none (ms) | mean fps / none | fps < 98 % of none in |
|---|---|---|---|---|---|
| none | 24 | 0.445 | +0.00 | 1.000 | - |
| oracle | 24 | 0.038 | -4.51 | 0.992 | hitch long lat2 lat1  |
| oracle, without those | 20 | 0.030 | -5.39 | 0.997 | - |
| research | 24 | 0.185 | -0.94 | 0.997 | lat2  |
| research, without those | 23 | 0.180 | -0.96 | 0.999 | - |
| real | 24 | 0.116 | -0.89 | 0.997 | lat2  |
| real, without those | 23 | 0.111 | -0.90 | 0.999 | - |

The oracle's -5.4 ms comes mostly from the display-bound scenarios (`g200`, `fifo120`, `fifo60`), where it holds frames to
the panel's rate. Without those three as well (17 scenarios) it is alternation 0.036 against none's 0.549 and the real
pacer's 0.246, at 0.6 ms less median age than none (the real pacer: 1.0 ms less).

### 7.2 Sensitivity: the own queue is not free (`pace_sim contention`)

The model's own queue (`qo_`) shares nothing with A's graphics queue. A real compute-queue copy-in competes with A's
rendering for memory bandwidth and compute units, most for the large frames. As a crude bound, `own_contention` charges
a fraction of each copy-in to A's graphics queue as well, as serialised time (an extra job queued on A when the copy-in
is submitted). The table also simulates the link cases that section 1 lists but the scenarios lacked (1440p at 8 bytes
per pixel, and one-pass transports):

| case | X_in (ms) | charged to A | none fps | real fps | none alt idx | real alt idx | none age p50 | real age p50 | verdict |
|---|---|---|---|---|---|---|---|---|---|
| g144 | 0.59 | 0 % | 136.4 | 136.4 | 0.346 | 0.099 | 23.1 | 21.9 | ok |
| g144 | 0.59 | 50 % | 136.4 | 136.4 | 0.345 | 0.096 | 22.9 | 21.9 | ok |
| g144 | 0.59 | 100 % | 136.2 | 136.1 | 0.312 | 0.082 | 22.5 | 21.9 | ok |
| x3 | 1.50 | 0 % | 128.2 | 128.2 | 0.445 | 0.102 | 25.3 | 23.3 | ok |
| x3 | 1.50 | 50 % | 128.2 | 128.2 | 0.445 | 0.102 | 25.3 | 23.3 | ok |
| x3 | 1.50 | 100 % | 128.1 | 128.1 | 0.400 | 0.086 | 24.3 | 23.3 | ok |
| x6 | 3.00 | 0 % | 116.9 | 116.9 | 0.583 | 0.107 | 28.5 | 25.6 | ok |
| x6 | 3.00 | 50 % | 116.9 | 116.9 | 0.583 | 0.107 | 28.5 | 25.6 | ok |
| x6 | 3.00 | 100 % | 116.9 | 116.9 | 0.538 | 0.091 | 27.5 | 25.6 | ok |
| 4k8 | 2.63 | 0 % | 119.3 | 119.3 | 0.553 | 0.106 | 27.9 | 25.1 | ok |
| 4k8 | 2.63 | 50 % | 119.3 | 119.3 | 0.553 | 0.106 | 27.9 | 25.1 | ok |
| 4k8 | 2.63 | 100 % | 119.3 | 119.3 | 0.502 | 0.090 | 26.7 | 25.1 | ok |
| 1440p 8 B/px, two passes | 1.17 | 0 % | 130.7 | 130.7 | 0.415 | 0.101 | 24.7 | 22.9 | ok |
| 1440p 8 B/px, two passes | 1.17 | 50 % | 130.7 | 130.7 | 0.415 | 0.100 | 24.7 | 22.9 | ok |
| 1440p 8 B/px, two passes | 1.17 | 100 % | 130.6 | 130.6 | 0.371 | 0.083 | 23.7 | 22.9 | ok |
| 1440p 4 B/px, one pass | 0.04 | 0 % | 135.9 | 135.9 | 0.352 | 0.099 | 22.6 | 22.0 | ok |
| 1440p 4 B/px, one pass | 0.04 | 50 % | 135.9 | 135.9 | 0.352 | 0.099 | 22.6 | 22.0 | ok |
| 1440p 4 B/px, one pass | 0.04 | 100 % | 135.9 | 135.9 | 0.352 | 0.099 | 22.6 | 22.0 | ok |
| 4K 8 B/px, one pass | 0.17 | 0 % | 119.6 | 119.6 | 0.551 | 0.107 | 24.9 | 25.0 | ok |
| 4K 8 B/px, one pass | 0.17 | 50 % | 119.6 | 119.6 | 0.551 | 0.107 | 24.9 | 25.0 | ok |
| 4K 8 B/px, one pass | 0.17 | 100 % | 119.6 | 119.6 | 0.551 | 0.107 | 24.9 | 25.0 | ok |

Charging the copy-in to A slows A slightly, which in this model even lowers none's alternation (A and B drift
closer). The pacer stays no worse than none in every case. This only says that the recommended structure's numbers do
not hinge on a free copy-in at these sizes; how a real compute queue overlaps with graphics work is a hardware question.

## 8. Constants

### 8.1 Sweep with the recommended structure (`pace_sim sweep own+first+gate`)

One constant varied at a time from the header's defaults, then three combinations: `alpha_pm` 950 with `ema_shift` 2 (the
recommendation), and the two earlier candidates with `gpu_bound_pm` 1250. Columns as in section 6 (`mailbox` out of the
means).

| variant | scenarios | worse than none | mean alt idx (none) | mean ft p99 / none | mean age p50 - none (ms) | mean hold (ms) | mean fps / none | min fps / none |
|---|---|---|---|---|---|---|---|---|
| default | 27 | 2 (mailbox lat2) | 0.114 (0.459) | 0.879 | -0.87 | 2.75 | 0.997 | 0.964 (lat2) |
| alpha_pm=800 | 27 | 2 (mailbox lat2) | 0.312 (0.459) | 0.947 | -0.94 | 2.10 | 0.998 | 0.964 (lat2) |
| alpha_pm=850 | 27 | 2 (mailbox lat2) | 0.252 (0.459) | 0.929 | -0.94 | 2.27 | 0.998 | 0.964 (lat2) |
| alpha_pm=950 | 27 | 2 (mailbox lat2) | 0.114 (0.459) | 0.879 | -0.87 | 2.75 | 0.997 | 0.964 (lat2) |
| alpha_pm=1000 | 27 | 5 (lh3 hitch long mailbox lat2) | 0.065 (0.459) | 0.820 | -0.46 | 4.36 | 0.986 | 0.843 (lh3) |
| ema_shift=2 | 27 | 2 (mailbox lat2) | 0.114 (0.459) | 0.879 | -0.87 | 2.75 | 0.997 | 0.964 (lat2) |
| ema_shift=4 | 27 | 2 (mailbox lat2) | 0.115 (0.459) | 0.882 | -0.86 | 2.73 | 0.997 | 0.964 (lat2) |
| outlier_mult=2 | 27 | 2 (mailbox lat2) | 0.115 (0.459) | 0.879 | -0.88 | 2.72 | 0.998 | 0.964 (lat2) |
| outlier_mult=5 | 27 | 2 (mailbox lat2) | 0.114 (0.459) | 0.879 | -0.87 | 2.75 | 0.997 | 0.964 (lat2) |
| max_interval=25ms | 27 | 2 (mailbox lat2) | 0.114 (0.459) | 0.879 | -0.87 | 2.75 | 0.997 | 0.964 (lat2) |
| max_interval=50ms | 27 | 2 (mailbox lat2) | 0.114 (0.459) | 0.879 | -0.87 | 2.75 | 0.997 | 0.964 (lat2) |
| gpu_bound_pm=1000 | 27 | 2 (mailbox lat2) | 0.294 (0.459) | 0.979 | -0.77 | 1.39 | 0.998 | 0.964 (lat2) |
| gpu_bound_pm=1250 | 27 | 3 (long mailbox lat2) | 0.112 (0.459) | 0.879 | -0.86 | 2.79 | 0.996 | 0.964 (lat2) |
| gpu_bound_pm=1500 | 27 | 3 (long mailbox lat2) | 0.112 (0.459) | 0.879 | -0.86 | 2.81 | 0.996 | 0.959 (long) |
| force_gpu_bound | 27 | 3 (long mailbox lat2) | 0.112 (0.459) | 0.879 | -0.86 | 2.81 | 0.996 | 0.959 (long) |
| late_mult=3 | 27 | 2 (mailbox lat2) | 0.114 (0.459) | 0.879 | -0.87 | 2.75 | 0.997 | 0.964 (lat2) |
| late_mult=4 | 27 | 2 (mailbox lat2) | 0.114 (0.459) | 0.879 | -0.87 | 2.75 | 0.997 | 0.964 (lat2) |
| no next_ready bypass | 27 | 2 (mailbox lat2) | 0.111 (0.459) | 0.879 | -0.88 | 2.76 | 0.997 | 0.964 (lat2) |
| alpha_pm=950 ema_shift=2 | 27 | 2 (mailbox lat2) | 0.114 (0.459) | 0.879 | -0.87 | 2.75 | 0.997 | 0.964 (lat2) |
| alpha_pm=900 ema_shift=2 gpu_bound_pm=1250 | 27 | 2 (mailbox lat2) | 0.181 (0.459) | 0.905 | -0.91 | 2.49 | 0.998 | 0.964 (lat2) |
| alpha_pm=950 ema_shift=2 gpu_bound_pm=1250 | 27 | 3 (long mailbox lat2) | 0.112 (0.459) | 0.879 | -0.86 | 2.79 | 0.996 | 0.964 (lat2) |

### 8.2 The same sweep on the pipeline as specified (`pace_sim sweep`)

| variant | scenarios | worse than none | mean alt idx (none) | mean ft p99 / none | mean age p50 - none (ms) | mean hold (ms) | mean fps / none | min fps / none |
|---|---|---|---|---|---|---|---|---|
| default | 27 | 18 (g90 g144 cpu_edge lh3 bslow aslow x3 x6 hitch long fifo165 fifo165_90 mailbox lat2 4k8 depth1 faster slower) | 0.464 (0.466) | 0.934 | +1.06 | 2.07 | 0.999 | 0.985 (depth1) |
| alpha_pm=800 | 27 | 16 (g90 g144 cpu_edge lh3 bslow aslow x3 x6 long fifo165 fifo165_90 mailbox 4k8 depth1 faster slower) | 0.464 (0.466) | 0.929 | +0.98 | 1.41 | 1.000 | 0.995 (depth1) |
| alpha_pm=850 | 27 | 16 (g90 g144 cpu_edge lh3 bslow aslow x3 x6 long fifo165 fifo165_90 mailbox 4k8 depth1 faster slower) | 0.462 (0.466) | 0.927 | +1.00 | 1.57 | 1.000 | 0.993 (depth1) |
| alpha_pm=950 | 27 | 18 (g90 g144 cpu_edge lh3 bslow aslow x3 x6 hitch long fifo165 fifo165_90 mailbox lat2 4k8 depth1 faster slower) | 0.464 (0.466) | 0.934 | +1.06 | 2.07 | 0.999 | 0.985 (depth1) |
| alpha_pm=1000 | 27 | 20 (g90 g144 cpu_edge lh3 bslow aslow x0.5 x1 x3 x6 hitch long fifo165 fifo165_90 mailbox lat2 4k8 depth1 faster slower) | 0.505 (0.466) | 0.998 | +4.82 | 5.99 | 0.956 | 0.729 (lh3) |
| ema_shift=2 | 27 | 18 (g90 g144 cpu_edge lh3 bslow aslow x3 x6 hitch long fifo165 fifo165_90 mailbox lat2 4k8 depth1 faster slower) | 0.464 (0.466) | 0.934 | +1.06 | 2.07 | 0.999 | 0.985 (depth1) |
| ema_shift=4 | 27 | 17 (g90 g144 cpu_edge lh3 bslow aslow x3 x6 long fifo165 fifo165_90 mailbox lat2 4k8 depth1 faster slower) | 0.464 (0.466) | 0.932 | +1.80 | 2.05 | 0.998 | 0.982 (faster) |
| outlier_mult=2 | 27 | 17 (g90 g144 cpu_edge lh3 bslow aslow x3 x6 long fifo165 fifo165_90 mailbox lat2 4k8 depth1 faster slower) | 0.464 (0.466) | 0.934 | +1.05 | 2.03 | 0.999 | 0.985 (depth1) |
| outlier_mult=5 | 27 | 18 (g90 g144 cpu_edge lh3 bslow aslow x3 x6 hitch long fifo165 fifo165_90 mailbox lat2 4k8 depth1 faster slower) | 0.464 (0.466) | 0.934 | +1.06 | 2.07 | 0.999 | 0.985 (depth1) |
| max_interval=25ms | 27 | 18 (g90 g144 cpu_edge lh3 bslow aslow x3 x6 hitch long fifo165 fifo165_90 mailbox lat2 4k8 depth1 faster slower) | 0.464 (0.466) | 0.934 | +1.06 | 2.07 | 0.999 | 0.985 (depth1) |
| max_interval=50ms | 27 | 18 (g90 g144 cpu_edge lh3 bslow aslow x3 x6 hitch long fifo165 fifo165_90 mailbox lat2 4k8 depth1 faster slower) | 0.464 (0.466) | 0.934 | +1.06 | 2.07 | 0.999 | 0.985 (depth1) |
| gpu_bound_pm=1000 | 27 | 17 (g90 g144 cpu_edge lh3 bslow x1 x3 x6 hitch long fifo165 fifo165_90 mailbox 4k8 depth1 faster slower) | 0.462 (0.466) | 1.039 | +0.76 | 1.14 | 1.000 | 0.993 (depth1) |
| gpu_bound_pm=1250 | 27 | 18 (g90 g144 cpu_edge lh3 bslow aslow x3 x6 hitch long fifo165 fifo165_90 mailbox lat2 4k8 depth1 faster slower) | 0.466 (0.466) | 0.924 | +1.12 | 2.14 | 0.998 | 0.958 (long) |
| gpu_bound_pm=1500 | 27 | 18 (g90 g144 cpu_edge lh3 bslow aslow x3 x6 hitch long fifo165 fifo165_90 mailbox lat2 4k8 depth1 faster slower) | 0.467 (0.466) | 0.924 | +1.13 | 2.15 | 0.997 | 0.951 (long) |
| force_gpu_bound | 27 | 18 (g90 g144 cpu_edge lh3 bslow aslow x3 x6 hitch long fifo165 fifo165_90 mailbox lat2 4k8 depth1 faster slower) | 0.467 (0.466) | 0.924 | +1.13 | 2.15 | 0.997 | 0.951 (long) |
| late_mult=3 | 27 | 18 (g90 g144 cpu_edge lh3 bslow aslow x3 x6 hitch long fifo165 fifo165_90 mailbox lat2 4k8 depth1 faster slower) | 0.464 (0.466) | 0.934 | +1.06 | 2.07 | 0.999 | 0.985 (depth1) |
| late_mult=4 | 27 | 18 (g90 g144 cpu_edge lh3 bslow aslow x3 x6 hitch long fifo165 fifo165_90 mailbox lat2 4k8 depth1 faster slower) | 0.464 (0.466) | 0.934 | +1.06 | 2.07 | 0.999 | 0.985 (depth1) |
| no next_ready bypass | 27 | 18 (g90 g144 cpu_edge lh3 bslow aslow x3 x6 hitch long fifo165 fifo165_90 mailbox lat2 4k8 depth1 faster slower) | 0.464 (0.466) | 0.934 | +1.09 | 2.09 | 0.999 | 0.985 (depth1) |
| alpha_pm=950 ema_shift=2 | 27 | 18 (g90 g144 cpu_edge lh3 bslow aslow x3 x6 hitch long fifo165 fifo165_90 mailbox lat2 4k8 depth1 faster slower) | 0.464 (0.466) | 0.934 | +1.06 | 2.07 | 0.999 | 0.985 (depth1) |
| alpha_pm=900 ema_shift=2 gpu_bound_pm=1250 | 27 | 17 (g90 g144 cpu_edge lh3 bslow aslow x3 x6 long fifo165 fifo165_90 mailbox lat2 4k8 depth1 faster slower) | 0.462 (0.466) | 0.929 | +1.04 | 1.80 | 0.999 | 0.991 (depth1) |
| alpha_pm=950 ema_shift=2 gpu_bound_pm=1250 | 27 | 18 (g90 g144 cpu_edge lh3 bslow aslow x3 x6 hitch long fifo165 fifo165_90 mailbox lat2 4k8 depth1 faster slower) | 0.466 (0.466) | 0.924 | +1.12 | 2.14 | 0.998 | 0.958 (long) |

No constant rescues the specified structure; `alpha_pm` 1000 makes it clearly worse (-5 % throughput, +5 ms age).

### 8.3 After a scene change (`pace_sim converge`: `faster`, GPU time halves at frame 1500)

| alpha_pm | ema_shift | frames until I < 6.4 ms | fps, frames 1500-1619 (none) | alt idx, frames 2000-2989 |
|---|---|---|---|---|
| 900 | 3 | 66 | 141.1 (149.3) | 0.158 |
| 950 | 3 | 86 | 133.4 (149.3) | 0.158 |
| 900 | 2 | 34 | 147.0 (149.3) | 0.158 |
| 950 | 2 | 38 | 144.4 (149.3) | 0.158 |
| 900 | 4 | 146 | 129.1 (149.3) | 0.158 |

The estimator converges more slowly than an EMA with weight 1/8 would on its own (66 frames to come within 15 %). Its
samples come from ready times that its own holds and the gate have stretched (critique 4's concern): the pacer has to
release a little early (alpha) before faster samples can appear. `ema_shift` 2 halves that. The steady-state
alternation is the same.

### 8.4 Display-bound latency and depth (`pace_sim depth`)

| case | display | fps | age p50 | age p99 |
|---|---|---|---|---|
| one card, 12 ms per frame | FIFO 60 Hz | 60.0 | 83.2 | 83.2 |
| AFR g90, depth 1, graphics present queue, no pacing | FIFO 60 Hz | 60.0 | 93.7 | 96.4 |
| AFR g90, depth 1, own present queue, no pacing | FIFO 60 Hz | 60.0 | 94.0 | 96.7 |
| AFR g90, depth 2, graphics present queue, no pacing | FIFO 60 Hz | 60.0 | 110.4 | 113.1 |
| AFR g90, depth 2, own present queue, no pacing | FIFO 60 Hz | 60.0 | 110.7 | 113.4 |
| one card, 12 ms per frame | FIFO 120 Hz | 82.6 | 40.6 | 45.9 |
| AFR g90, depth 1, graphics present queue, no pacing | FIFO 120 Hz | 86.6 | 47.3 | 56.3 |
| AFR g90, depth 1, own present queue, no pacing | FIFO 120 Hz | 86.8 | 39.8 | 49.7 |
| AFR g90, depth 2, graphics present queue, no pacing | FIFO 120 Hz | 86.6 | 56.4 | 69.1 |
| AFR g90, depth 2, own present queue, no pacing | FIFO 120 Hz | 86.8 | 39.8 | 49.7 |

### 8.5 Recommended values

| Constant | Header | Recommended | Evidence |
|---|---|---|---|
| `alpha_pm` | 900 | **950** (once findings 1 and 2 are fixed; with `ema_shift` 2) | 8.1: alternation 0.205 to 0.140 alone, 0.150 with `ema_shift` 2; median age 0.03-0.07 ms above the defaults (still about 0.8 ms below none); the same 2 worse scenarios. 1000 reaches 0.089 but adds 3 worse scenarios (`lh3`, `hitch`, `long`; `lh3` loses 13 % of its frame rate) and 1.7 ms of mean hold. With the specified structure it makes no difference (8.2). |
| `ema_shift` | 3 | **2** | 8.3: 34 instead of 66 frames to converge after a speed-up, 147 instead of 141 fps meanwhile; steady state 0.211 against 0.205 (8.1). |
| `gpu_bound_pm` | 1100 | **1100** (unchanged) | 8.1: 1000 loses half the benefit (alternation 0.312). 1250, 1500 and `force_gpu_bound` measure the same as 1100 with the other defaults, so the model gives no reason to move it, and one against: with `alpha_pm` 950 and `ema_shift` 2, 1250 makes `long` lose 3 % of its frame rate (129.9 to 126.0 fps; 1500: 124.6; 1100: 129.1, `pace_sim compare own+first+gate long 950 2 1250`). A looser threshold keeps more records held there (77 % at 1250, 80 % at 1500, 70 % at 1100), and with the gate the holds throttle the game. The earlier recommendation of 1250 was a judgement about margin, not a result, and is withdrawn. |
| `outlier_mult` | 3 | 3 | no measurable effect (2 and 5 equal) |
| `max_interval_ns` | 100 ms | 100 ms (DECISIONS 20) | never binds in any scenario (25 ms and 50 ms equal) |
| `late_mult` | 2 | 2 | no measurable effect; see D3 for what `late` counts |
| `warmup` | 8 | 8 | fine once D1 is fixed |
| `next_ready` bypass | on | on | no effect with the recommended structure; under the specified one it is what leaves every B frame unheld (F2) |

## 9. Defects in `afr_pace.h` (for its owner; the header was not edited in this lane)

Status, wave 2 (present lane, DECISIONS 24): all five are addressed in the header and unit-tested in
`tests/unit/test_afr_pace.cpp` ("pace: D1 ...", "pace: D2 ...", "pace: D3 ..."); the model's D1 regression test passes
without its decorator. D1: fix (b), warm-up ends on B's exact samples or on A's once B has been observed `warmup` times,
and the present thread additionally gives the estimator the completion time its 1 ms poll of queued records saw
(`FrameIn::t_done`, exact when an earlier poll found the fence unsignalled), which removes the cause on the layer side; F4's
threshold table shows 0 `warmup` releases at every A / B ratio. D2: `on_image_done` computes the interval statistics from
the time A's work for the image was seen complete (the present thread's poll of the released record's A fence: the copy-in
completion, the closest display-side time the layer has without present timing), appended to `AFR_PACE` as `img_*`. D3:
`late` only against a previous release with a known ready time; `display_bound` when the frame is not GPU-bound and the
application waited for headroom or in an acquire (`g200`: 1296 `display_bound`, 0 `late`, 0 `cpu_bound`, against 726 / 624
in the first run). D4: `exact_*`, `ub_*`, `obs_*` in `AFR_PACE`. D5: `ema_shift` 2.

**D1. Warm-up never ends when B never yields an exact sample.** `decide()` returns `Why::Warmup` while
`samples_[1] < p_.warmup`. `update_estimators()` increments `samples_[d]` only on an exact sample (`sample_ok &&
start_exact`) or on an upper bound that *lowers* `S_[d]` (`ub < S_[d]`). When the present thread always finds B's fence
already signalled, because the A frame ahead of it is slower, B gets at most one sample, and the pacer is off for the
life of the swapchain while the logs show only `w_warmup`. Trace F4, threshold table in F4 (from A/B = 1.25 to 1.30),
regression test `test_pace_model.cpp` "the real pacer leaves warm-up when A is the slower card" (it was marked
`should_fail`; the decorator is removed with the fix). Possible fixes, any of which the test will judge:
(a) end warm-up on observations, not accepted samples: count every release with `ready_known` per device;
(b) gate warm-up on the samples the interval actually uses (`interval_ns()` already uses `max(S_A, S_B)` once A has
`warmup` samples, so `samples_[0] >= warmup || samples_[1] >= warmup`);
(c) bootstrap `S_[d]` from the first upper bound when `samples_[d] == 0`. The existing lowering path then corrects it.
That needs (a) or (b) as well, because the lowering path rarely fires when frames are spaced by a slower card.
A present-thread-side improvement removes the cause rather than the symptom: while it holds or waits, the thread
already polls the next record's fence for `next_ready`. If it records the first poll that saw the fence signalled and
the last that did not, it gets a bracket, and can set `sample_ok` when the bracket is narrow.

**D2. Statistics are taken at `t_release`.** `ft_*`, `alt_pm`, `runts` and `anim_err` are computed from `on_release`'s
`t_release`. As specified, display intervals differ from release intervals by the copy-in and by the graphics queue's
backlog (F1, F3, F8). The two-card acceptance thresholds of research 10.5 would be judged on numbers that do not describe
the screen. Not fixable inside the header alone: the present thread should pass a display-side time (present timing or
present wait on A, research 10.2 `t_shown`), or at least the copy-in completion, and the header should compute the
interval statistics from it.

**D3. `late` and `cpu_bound` do not mean what their names say when the display is the limit, or after an inline A
frame.** `prev_release_` after an inline A frame is the A frame's present *call* (`on_inline`, `t_release = t_ready =`
the call), not its readiness. The next B frame is judged `late` against a time up to a frame earlier than A's real
completion. `c_app` measures the application's cadence *including* back-pressure from the display and the depth bound,
so a display-bound run reads `cpu_bound` (F5: `g200` 726 `late`, 624 `cpu_bound`, 1 metered). Releases are still at
`t_ready`, which is harmless, but the counters mislead and would fail research 10.5's `late = 0`. Suggested: name the
reason by cause (`display_bound` when the application was blocked in acquire or headroom, which the present-thread
package knows); judge `late` only against a previous release whose ready time was known.

**D4. `samples_` counts accepted corrections, not observations.** The upper-bound branch increments `samples_[d]` when it
lowers the estimate, so `g_samples_b` / `samples_b=` in `AFR_PACE` is neither the number of exact samples nor the number
of B frames. With D1 this hides the cause. Count exact samples, upper bounds and observations separately (three gauges)
so a log can show why the pacer is in warm-up.

**D5. Slow convergence after a speed-up (critique 4, residual).** The upper-bound fix works, but at `ema_shift` 3 the
estimate needs about 66 frames to follow a halving of GPU time with the gate on, and about 5.5 % of frames are lost
meanwhile (8.3). `ema_shift` 2 halves it. This is a constants issue, not a logic error.

Not defects, checked: every decision kept `t_ready <= release_at <= t_ready + I`, and the pacer's raw answer to a
re-decision was never later than its first (model test, at frame latency 2; at latency 3 with depth 2 no re-decision
occurs in the model, so the `next_ready` path is exercised only at latency 2 or below). Out-of-order releases did not occur in the model, which is single-threaded (critique 1's guard is
untested here).

## 10. What to change outside the header (integration notes)

1. P1 / D2: copy-in and real present on an A queue without the game's frame work (finding 1). Verify on one card first:
   per-family surface support, then a timing test with a long graphics-queue backlog. If no such queue can present, the
   specified deferral needs rethinking: presenting each deferred frame only after A's later work is done costs about
   12 ms of median age against an own queue (`g144`: 35.4 ms against 23.1 ms), and pairs the frames. Throttling the game
   on the graphics queue was only partly explored (section 4.1) and traded throughput for age.
2. P1 1.4: copy-in before the pace step, and `t_ready` = copy-in fence (finding 2, research 9.1), **only together with
   note 1**. On the graphics queue this order is the worst variant in the model (22 of 27 scenarios worse than none,
   +5.44 ms mean median age; section 6). If note 1's check fails, keep P1's order.
3. P7 A1 / research 9.4: build the delay-only completion gate behind a knob. Turn it on by default only where the game
   runs at latency 3 (F6). Extend it to a display-rate limiter when display-bound (F5, 8.4).
4. P7 A9.4 and research 10.5: judge the two-card run on display-side times (D2), never on `AFR_PACE alt_pm` alone.
5. Expect frame pairs and about +12 ms of age on the two-card day if the specified structure ships unchanged. The model
   predicts that `AFR_PACE` will look healthy while the screen does not.

## 11. Reproducing

```
cmake -S wdb -B wdb/build-mac -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build wdb/build-mac --target pace_sim wdb_mirror_tests
wdb/build-mac/wdb_mirror_tests -tc="pace model*"           # the model's own checks
wdb/build-mac/pace_sim table                                # section 4
wdb/build-mac/pace_sim structure                            # section 6
wdb/build-mac/pace_sim variant own+first+gate               # section 7
wdb/build-mac/pace_sim sweep [own+first+gate]               # section 8.1 / 8.2
wdb/build-mac/pace_sim converge | warmup | depth | links    # sections 8.3, F4, 8.4, 1
wdb/build-mac/pace_sim summary <variant|->                  # sections 4, 4.1, 7.1
wdb/build-mac/pace_sim variant gate                         # section 4.1
wdb/build-mac/pace_sim contention                           # section 7.2
wdb/build-mac/pace_sim compare <variant|-> <scenario> [alpha_pm ema_shift gpu_bound_pm]
wdb/build-mac/pace_sim trace <scenario> <policy> <from> <count> [own|first|gate|records combined with +]
wdb/build-mac/pace_sim window <scenario> <variant|-> <lo> <hi>
cmake --build <build> --target pace_serial && <build>/pace_serial abcdfABCF   # section 12 (any policy letters)
```

Each scenario has a fixed seed; the whole study runs in a few seconds. Everything above is model output: the model is
only as good as its premises, and the premise behind finding 1 (the present's signal is ordered after earlier graphics
work on RADV) is the one to check first on hardware.

## 12. The serialised queue: pacing what reaches the screen (2026-11-18, w3-pacing)

> **Every number in 12.1-12.4 is a model output** of `wdb/tests/bench/pace_serial.cpp` (a separate, deliberately small model
> of the one case below; it does not use `pace_model.h`). Section 12.5 is the only hardware measurement, and it is one card.

**Why.** On the RTX 5080 (nv-dbg-pace, items 2b-2c) the pacer evened the RELEASE times (alt_pm 1011-1060 without it, 79-114
with it) while the time each image was COMPLETE stayed paired (img_alt_pm about 1350). With `WDB_AFR_PRESENT_QUEUE=app` B's
copy-in sits on A's one queue behind A's next frame (finding 1); the own queue that ruling 22 chose as the cure is serialised
behind the graphics queue on NVIDIA (present probe: 61.5 ms behind a 61.1 ms backlog). So on a driver whose queues of one
device are serialised the only queue is A's, and ruling 23 keeps "pace, copy-in, present" there.

### 12.1 The model

Exactly the serialised case: one in-order queue on A carries A's frames and every B copy-in (`Tc` 0.6 ms); B's frame is
handed over `X` (0.6 ms) after B's render; two real cards render in parallel, service `T_a`, `T_b` (5 % normal jitter);
pattern ab; the game starts frame k once frame k-depth was released (the layer's depth bound), spends `C` (2 ms) of CPU and
makes its first submit at 25 % of it. The present thread handles records in order. An image is on screen at max(release,
image complete) and in order (IMMEDIATE, no vblank, no compositor). The pacer is the layer's rule simplified: hold to
prev_release + I, I = max(S_A, S_B)/2 from EMA(1/4) service samples taken as the layer takes them (ready - max(kick,
previous ready)), cap one I past readiness, warm after 8 B samples. Measured from frame 100 of 3000, mean of 3 seeds.

Policies:

| | |
|---|---|
| a | today's (`release`): B waits for its fence and host step, the pacer holds, then the copy-in, then the present |
| b | B's copy-in submitted the moment B's frame is handed over, independent of the present thread; B presented when the copy-in completes; A held to the midpoint between B's last image and its projection one last B interval on |
| c | the present thread in order; B's copy-in submitted before the hold and waited for; today's pacer, its ready time the image's completion for both owners |
| d | b's early copy-in plus a forwarding gate: A's first submit of frame k+1 waits until B's frame k copy-in is submitted, at most `W` = 4 ms; pacer as c |
| f | what the layer can build without splitting the present thread (`image`): c's order; B released at image completion (no hold); A held to B's last image + half an EMA(1/4) of B's image interval, at most that half past A's readiness |
| (upper case / "d3") | the same at depth 3 |

(e), d's gate only when B is predicted within W, never engaged in these scenarios (B's frame k always starts about half an
interval before A's frame k+1, so it is predicted later than kick + W) and equals c; it is left out of the table.

Measures: on-screen interval p50 / p99 (ms); `img alt pm`, the layer's `img_alt_pm` definition on on-screen intervals
(sum |d_n - d_n-1| / sum d_n, per mille: 0 = even, 2000 = every second interval zero); mean age per device (CPU start of
the frame to on screen, ms) and its change against a at depth 2; frames per second and its change against a at depth 2.

Scenarios: `equal` T 12/12; `bfast10` T_b 10; `bslow14` T_b 14; `a8b16` 8/16; `blate8` every 10th B frame 8 ms late;
`cpu9` C 9 ms (CPU-bound: 2C > T); `cpu6.5` C 6.5 ms (about balanced); `x2.5` X 2.5 ms and Tc 1.2 ms (4K or a slow link).

### 12.2 Results (model outputs: `ninja pace_serial && ./pace_serial abcdfABCF`)

| scenario | policy | scr p50 | scr p99 | img alt pm | age A | age B | +age A | +age B | fps | fps vs a |
|---|---|---|---|---|---|---|---|---|---|---|
| equal | a | 7.52 | 14.24 | 1908 | 13.45 | 19.56 | +0.00 | +0.00 | 151.4 | +0.0% |
| equal | b | 12.60 | 14.21 | 461 | 21.03 | 20.49 | +7.58 | +0.93 | 95.1 | -37.2% |
| equal | c | 12.13 | 14.34 | 123 | 24.42 | 24.42 | +10.97 | +4.86 | 81.9 | -45.9% |
| equal | d | 8.81 | 18.03 | 318 | 20.37 | 20.37 | +6.92 | +0.81 | 98.2 | -35.1% |
| equal | f | 12.25 | 14.33 | 229 | 23.32 | 23.16 | +9.87 | +3.60 | 85.8 | -43.3% |
| equal | a d3 | 6.65 | 11.17 | 792 | 18.95 | 21.45 | +5.50 | +1.89 | 158.3 | +4.6% |
| equal | b d3 | 6.56 | 7.93 | 77 | 19.68 | 19.68 | +6.23 | +0.12 | 152.5 | +0.7% |
| equal | c d3 | 7.22 | 7.42 | 6 | 21.64 | 21.64 | +8.19 | +2.08 | 138.6 | -8.4% |
| equal | f d3 | 6.56 | 7.83 | 73 | 19.68 | 19.68 | +6.23 | +0.12 | 152.5 | +0.7% |
| bfast10 | a | 6.11 | 13.93 | 1999 | 13.21 | 19.81 | +0.00 | +0.00 | 158.0 | +0.0% |
| bfast10 | b | 12.09 | 14.20 | 1002 | 16.94 | 15.84 | +3.73 | -3.96 | 118.1 | -25.2% |
| bfast10 | c | 10.47 | 14.32 | 233 | 22.26 | 22.26 | +9.05 | +2.45 | 89.8 | -43.1% |
| bfast10 | d | 7.56 | 14.55 | 123 | 15.91 | 15.91 | +2.70 | -3.89 | 125.7 | -20.4% |
| bfast10 | f | 11.06 | 14.21 | 649 | 19.03 | 18.52 | +5.82 | -1.28 | 105.1 | -33.5% |
| bfast10 | a d3 | 6.88 | 13.04 | 1478 | 18.94 | 23.60 | +5.73 | +3.79 | 158.5 | +0.3% |
| bfast10 | b d3 | 6.56 | 7.93 | 77 | 19.68 | 19.68 | +6.47 | -0.13 | 152.5 | -3.5% |
| bfast10 | c d3 | 7.20 | 7.42 | 6 | 21.60 | 21.60 | +8.39 | +1.79 | 138.9 | -12.1% |
| bfast10 | f d3 | 6.56 | 7.83 | 73 | 19.68 | 19.68 | +6.47 | -0.13 | 152.5 | -3.5% |
| bslow14 | a | 8.76 | 14.35 | 1453 | 15.20 | 20.41 | +0.00 | +0.00 | 131.6 | +0.0% |
| bslow14 | b | 13.08 | 14.35 | 57 | 25.86 | 25.82 | +10.66 | +5.40 | 77.4 | -41.2% |
| bslow14 | c | 12.72 | 14.35 | 47 | 25.74 | 25.74 | +10.54 | +5.32 | 77.7 | -40.9% |
| bslow14 | d | 10.67 | 18.21 | 299 | 24.33 | 24.32 | +9.13 | +3.91 | 82.2 | -37.5% |
| bslow14 | f | 13.05 | 14.35 | 53 | 25.90 | 25.87 | +10.69 | +5.46 | 77.3 | -41.3% |
| bslow14 | a d3 | 7.22 | 7.89 | 173 | 20.99 | 21.60 | +5.79 | +1.18 | 142.9 | +8.6% |
| bslow14 | b d3 | 6.98 | 8.49 | 74 | 20.99 | 20.99 | +5.79 | +0.57 | 142.9 | +8.6% |
| bslow14 | c d3 | 7.22 | 7.42 | 6 | 21.64 | 21.64 | +6.44 | +1.23 | 138.6 | +5.4% |
| bslow14 | f d3 | 6.99 | 8.37 | 72 | 20.99 | 20.99 | +5.79 | +0.57 | 142.9 | +8.6% |
| a8b16 | a | 8.64 | 11.04 | 240 | 17.23 | 17.95 | +0.00 | +0.00 | 116.0 | +0.0% |
| a8b16 | b | 9.23 | 10.18 | 32 | 18.47 | 18.47 | +1.24 | +0.53 | 108.3 | -6.7% |
| a8b16 | c | 8.94 | 10.49 | 58 | 18.21 | 18.21 | +0.98 | +0.27 | 109.8 | -5.4% |
| a8b16 | d | 12.06 | 13.92 | 116 | 24.38 | 24.38 | +7.14 | +6.43 | 82.0 | -29.3% |
| a8b16 | f | 9.23 | 10.15 | 35 | 18.46 | 18.46 | +1.23 | +0.52 | 108.3 | -6.6% |
| a8b16 | a d3 | 8.15 | 8.92 | 150 | 23.99 | 24.59 | +6.76 | +6.65 | 125.0 | +7.8% |
| a8b16 | b d3 | 8.00 | 9.79 | 83 | 23.99 | 23.99 | +6.75 | +6.04 | 125.1 | +7.8% |
| a8b16 | c d3 | 7.99 | 8.35 | 5 | 23.99 | 23.99 | +6.76 | +6.05 | 125.0 | +7.8% |
| a8b16 | f d3 | 7.99 | 9.64 | 79 | 23.99 | 23.99 | +6.75 | +6.04 | 125.1 | +7.8% |
| blate8 | a | 10.92 | 15.66 | 1672 | 14.53 | 20.08 | +0.00 | +0.00 | 138.7 | +0.0% |
| blate8 | b | 12.62 | 14.24 | 439 | 21.24 | 20.72 | +6.71 | +0.64 | 94.2 | -32.1% |
| blate8 | c | 12.16 | 14.34 | 121 | 24.46 | 24.46 | +9.93 | +4.38 | 81.8 | -41.1% |
| blate8 | d | 8.94 | 18.05 | 323 | 20.76 | 20.76 | +6.23 | +0.68 | 96.3 | -30.6% |
| blate8 | f | 12.29 | 14.34 | 220 | 23.43 | 23.28 | +8.91 | +3.20 | 85.3 | -38.5% |
| blate8 | a d3 | 6.80 | 9.78 | 291 | 19.89 | 20.98 | +5.37 | +0.90 | 149.9 | +8.1% |
| blate8 | b d3 | 6.59 | 9.73 | 112 | 20.02 | 20.02 | +5.49 | -0.05 | 149.8 | +8.0% |
| blate8 | c d3 | 7.49 | 7.76 | 7 | 22.47 | 22.47 | +7.94 | +2.39 | 133.5 | -3.8% |
| blate8 | f d3 | 6.64 | 9.46 | 101 | 20.02 | 20.02 | +5.49 | -0.06 | 149.9 | +8.0% |
| cpu9 | a | 9.83 | 19.73 | 2000 | 14.87 | 23.87 | +0.00 | +0.00 | 111.1 | +0.0% |
| cpu9 | b | 15.94 | 20.05 | 740 | 23.28 | 20.64 | +8.41 | -3.23 | 79.6 | -28.4% |
| cpu9 | c | 12.21 | 16.09 | 238 | 26.01 | 26.00 | +11.14 | +2.14 | 76.9 | -30.8% |
| cpu9 | d | 8.91 | 20.33 | 354 | 19.56 | 18.80 | +4.69 | -5.06 | 100.5 | -9.5% |
| cpu9 | f | 12.65 | 19.60 | 497 | 23.22 | 22.18 | +8.35 | -1.69 | 82.1 | -26.1% |
| cpu9 | a d3 | 9.83 | 19.73 | 2000 | 14.87 | 23.87 | +0.00 | +0.00 | 111.1 | +0.0% |
| cpu9 | b d3 | 9.00 | 11.22 | 98 | 23.87 | 23.87 | +9.00 | +0.00 | 111.1 | +0.0% |
| cpu9 | c d3 | 9.00 | 9.18 | 5 | 25.97 | 25.97 | +11.10 | +2.10 | 111.1 | +0.0% |
| cpu9 | f d3 | 9.00 | 10.85 | 80 | 23.87 | 23.87 | +9.00 | +0.00 | 111.1 | +0.0% |
| cpu6.5 | a | 8.05 | 15.48 | 1940 | 14.46 | 20.92 | +0.00 | +0.00 | 140.4 | +0.0% |
| cpu6.5 | b | 13.15 | 15.33 | 583 | 21.18 | 18.74 | +6.72 | -2.18 | 94.4 | -32.8% |
| cpu6.5 | c | 12.20 | 15.47 | 199 | 25.44 | 25.43 | +10.98 | +4.52 | 78.6 | -44.0% |
| cpu6.5 | d | 8.85 | 19.11 | 345 | 20.09 | 20.09 | +5.63 | -0.83 | 99.5 | -29.1% |
| cpu6.5 | f | 12.53 | 15.44 | 326 | 23.82 | 22.85 | +9.36 | +1.93 | 84.0 | -40.2% |
| cpu6.5 | a d3 | 7.26 | 14.21 | 1911 | 14.75 | 20.96 | +0.29 | +0.04 | 153.8 | +9.6% |
| cpu6.5 | b d3 | 7.14 | 8.79 | 79 | 21.40 | 21.43 | +6.94 | +0.51 | 139.8 | -0.4% |
| cpu6.5 | c d3 | 7.76 | 7.98 | 6 | 23.24 | 23.24 | +8.78 | +2.33 | 129.1 | -8.1% |
| cpu6.5 | f d3 | 7.14 | 8.46 | 70 | 21.39 | 21.43 | +6.93 | +0.51 | 140.0 | -0.3% |
| x2.5 | a | 9.25 | 14.95 | 1639 | 15.08 | 20.97 | +0.00 | +0.00 | 132.7 | +0.0% |
| x2.5 | b | 13.57 | 14.95 | 114 | 26.07 | 26.01 | +10.99 | +5.04 | 76.7 | -42.2% |
| x2.5 | c | 13.28 | 14.95 | 53 | 26.79 | 26.78 | +11.70 | +5.82 | 74.7 | -43.7% |
| x2.5 | d | 10.60 | 18.77 | 297 | 24.27 | 24.27 | +9.19 | +3.30 | 82.4 | -37.9% |
| x2.5 | f | 13.48 | 14.95 | 86 | 26.43 | 26.40 | +11.35 | +5.44 | 75.7 | -43.0% |
| x2.5 | a d3 | 7.71 | 10.23 | 485 | 20.21 | 21.84 | +5.13 | +0.88 | 148.4 | +11.8% |
| x2.5 | b d3 | 6.86 | 8.23 | 74 | 20.58 | 20.58 | +5.50 | -0.39 | 145.8 | +9.9% |
| x2.5 | c d3 | 7.51 | 7.72 | 6 | 22.52 | 22.53 | +7.44 | +1.56 | 133.2 | +0.4% |
| x2.5 | f d3 | 6.86 | 8.13 | 70 | 20.58 | 20.58 | +5.50 | -0.39 | 145.8 | +9.9% |

### 12.3 What the table says

1. **Today's order pairs the images on any serialised queue**: alternation 1450-2000 per mille in every GPU-bound scenario
   with comparable cards (the 5080's 1350 is the one-card form of the same thing). Only `a8b16` escapes (240), because A's
   short frames leave its queue idle when B's copy-in arrives.
2. **At depth 2 every policy that evens the screen costs 25-45 % of the frame rate** (b, c, d, f). The reason is structural,
   not the rule: B's image cannot complete before A's next frame does (the copy-in is behind it), so evening means holding
   A's frame about half an interval after its completion, and at depth 2 that hold is a slot the game is waiting for: the game
   starts A's frame k+3 late and A's card idles. d (the forwarding gate) puts the copy-in first by making A's card wait for B:
   the two cards stop overlapping, the same loss.
3. **At depth 3 the hold is absorbed.** f (and b, which it equals in every scenario to within 0.1 ms and 2 % of fps) gives
   70-100 per mille against today's 150-2000 at the same depth, at 0 to -4 % of today's depth-3 frame rate (-9 % in
   `cpu6.5`, where today's depth 3 gains most), with 0-1 ms more age on A and up to 2 ms less on B than today's depth 3. c (pacing B too) is evener still (5-7 per mille) but loses 4-12 % of the frame rate
   because the present thread's wait for B's copy-in also delays A's next release.
4. **What it costs against today's default (a, depth 2):** about +6 ms of age on A's frames and +0 to +0.6 ms on B's
   (`equal`: +6.2 / +0.1 ms; `cpu6.5`: +6.9 / +0.5), almost all of it from depth 3 itself (a at depth 3 already costs +5.5 /
   +1.9 ms). Frame rate: +0.7 % (`equal`), -3.5 % (`bfast10`), +8 % (`bslow14`, `blate8`), -0.3 % (`cpu6.5`), 0 (`cpu9`).
5. **Sensitivity.** T_a != T_b: f holds (73-79 per mille at 10/12, 14/12 and 8/16). A late B frame every 10th: 101 per mille
   (today: 291 at depth 3, 1672 at depth 2); the cap of half an interval past A's readiness bounds the damage to one frame.
   CPU-bound (`cpu9`): no throughput lost at depth 3 (the game is the limit), 80 per mille against 2000, but +9 ms on A's
   age: the hold spaces A's frame half a game interval after B's even when nothing else would. `x2.5`: unchanged.

### 12.4 Recommendation and its cost

On drivers whose queues of one device are serialised (NVIDIA 615 by the present probe; any driver where the own queue
cannot run ahead of the graphics backlog): **`WDB_AFR_PACE_POLICY=image` with `WDB_AFR_DEPTH=3`.** Cost: one more frame in
flight (about +6 ms on A's frames at 12 ms cards, a little on B's), the frame rate of depth 3, and one present-thread
wait on B's copy-in per B frame. Not at depth 2 (25-45 % frame rate lost in the model). Where an own queue really runs in
parallel (RADV per the study's sections 6-7), the own-queue structure of section 7 remains the recommendation: it does not
need the extra depth. The knob defaults to `release` (today's behaviour).

What the model leaves out: a compositor (with MAILBOX/FIFO the screen time is a vblank, not max(release, complete)); GPU
priorities or preemption on A's queue (a high-priority copy would change the picture); CPU contention; the real pacer's
bypasses other than its cap; the gate. That f equals b is a model result: the in-order present thread was not a cost here
because A's hold ends before B's next copy-in is due.

### 12.5 One-card measurement on the RTX 5080 (real hardware, 2026-11-18)

**Measured, not modelled.** RTX 5080, driver 615.78.08, one card as both devices (`WDB_TEST_SAME_DEVICE=1`,
`WDB_TEST_B_EXEC=full`), `wdb_smoke --windowed --scenario afr_gpuload --frames 300 --gpu-load 3000 --present-mode immediate
--width 2560 --height 1440`, `WDB_MODE=afr WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_AFR_PACE=auto`, present queue `app`
(auto: unconfirmed). Policy `release` (knob unset) and `image`, depth 2 and 3, three runs each; `image` six runs (three before
and three after commit "image chain polls"; the figures did not move). fps = 1e6 / AFR_GPULOAD app_ft_us_avg. Figures from
the scenario process's last AFR_PACE / AFR_LAT line (cumulative; percentiles are bucket edges: 250 us for AFR_PACE, log2
for AFR_LAT). The layer loaded was this branch's (AFR_PACE_INIT carries `policy=`, which the installed build does not print).

| config | fps | release alt_pm | release ft p50 / p99 (ms) | img_alt_pm | img ft p50 / p99 (ms) | img_n | k2rel A / B p50 (ms) | k2img A / B p50 (ms) |
|---|---|---|---|---|---|---|---|---|
| release, depth 2 | 161.7-162.1 | 84 / 89 / 92 | 6.25 / 7.75-11.75 | 1326 / 1362 / 1298 | 6.25-6.5 / 13.75-14.0 | 295-297 | 13.3-13.8 / 13.8 | 23.6 / 20.5 |
| image, depth 2 | 150.8-151.7 | 601-752 | 7.0 / 13.75-14.0 | 1005-1307 | 11.0-14.0 / 19.1-19.3 | 158-165 | 21.5 / 19.5 | 25.6-26.6 / 19.5 |
| release, depth 3 | 164.2-165.0 | 90 / 103 / 74 | 6.0 / 7.75-12.0 | 1391 / 1424 / 1328 | 10.25-10.5 / 13.5-13.75 | 287-293 | 12.3-12.8 / 12.8-13.8 | 23.6 / 20.5 |
| image, depth 3 | 162.0-165.2 | 331-487 | 6.25 / 13.75-19.5 | 1505-1851 | 11.25-11.5 / 13.5-14.25 | 215-256 | 18.4 / 19.5-20.5 | 25.6 / 19.5-20.5 |

What this shows: the knob works mechanically on real hardware (140 A frames of 150 held by the image rule, `bimg_iv_us`
12351 against I_us 6297 on a periodic line, i.e. B's image interval is twice the frame interval as it should be, no errors,
smoke pass, desktop alive). On ONE card it does not even the image cadence (img_alt_pm 1005-1851 against 1298-1424), it
un-evens the release cadence (331-752 against 74-103), it costs 7 % of the frame rate at depth 2 (about 0 at depth 3, as the
model predicts for the depth) and adds 2-3 ms to A's age at the image while B's falls by about 1 ms.

What it cannot show: the premise of section 12.1 is two cards rendering in parallel, so that B's frame k finishes while A's
frame k+1 is still rendering. On one card the two "devices" time-share one GPU: B's frame and A's frame never overlap, the
copy-in waits behind A's frame because A's frame is the GPU's whole backlog, and holding A half an interval does not let B's
next frame go any faster. Nothing about two cards' on-screen cadence follows from these numbers, in either direction. Also:
`img_n` is about half the frames under `image` (the image chain breaks when completions are seen out of frame order, not
explained yet; an extra poll after the copy-in wait did not change it), so its img_alt_pm is computed on half the intervals;
and the "image" time is the layer's look at a fence (1 ms poll), not the scan-out.

What would show the rest: (1) the mismatched pair once branch chaos-exec runs it (RTX 5080 as A, the Raphael iGPU
0000:79:00.0 as B), from this branch merged onto it, with the same scenario at a lighter load so the iGPU is not 10x behind:

```
for pol in release image; do for d in 2 3; do for r in 1 2 3; do
  env WDB_GPU_A=0000:01:00.0 WDB_GPU_B=0000:79:00.0 WDB_MODE=afr WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_AFR_PACE=auto \
      WDB_AFR_DEPTH=$d WDB_AFR_PACE_POLICY=$pol WDB_AFR_PRESENT_QUEUE=app WDB_LOG_DIR=$OUT/$pol-d$d-r$r \
      flock ~/wdb-test/.gpu.lock timeout 90 build/tools/wdb_smoke/wdb_smoke --windowed --scenario afr_gpuload --frames 600 \
      --gpu-load 300 --present-mode immediate --width 2560 --height 1440 --out $OUT/$pol-d$d-r$r
done; done; done
```

(no `WDB_TEST_SAME_DEVICE`; read img_alt_pm, img_ft_us_p50/p99, k2img_a/b_us_p50, AFR_GPULOAD app_ft_us_avg as above;
`pace_serial` with `Ta`/`Tb` set to the measured svc_a_us/svc_b_us is the model to compare against). (2) True on-screen
times: VK_KHR_present_id + VK_KHR_present_wait (vkWaitForPresentKHR returns when the image is shown, per present id) or
VK_EXT_present_timing (the driver's reported actual present time per id), both offered by the 5080. The layer would chain
VkPresentIdKHR onto its own vkQueuePresentKHR and a helper thread would wait for each id and record the time, giving the
real on-screen cadence and age including the compositor. **Neither was used here**: it needs new layer code (a present-id
chain that does not collide with an application's own ids, and a waiting thread), not done in this lane.

**Verdict for now.** Keep `release` as the default. `image` + depth 3 is the model's answer for a serialised queue on two
cards; its value is unproven on hardware until the two-card run above is made, and on one card it is a cost without a benefit.

## 13. Two physical devices with the display card on RADV (2026-11-18, w5-tester-smooth)

**Measured, not modelled.** the tester's PC: RX 9070 XT (0000:03:00.0, RADV / Mesa 26.2.4, kernel 7.2.9, KDE Plasma 6.7.5 Wayland;
the window on DP-2, 2560x1440 at 165 Hz) as device A, the CPU's integrated GPU (0000:74:00.0, RADV, no monitor) as device B,
under chaos exec (`WDB_TEST_CHAOS=1`, one driver: address replay works, `app_bda=1 b_exec=full`, no `--no-bda`). Layer and
wdb_smoke built on the machine from this branch (RelWithDebInfo; every run's log names the private manifest). Transport rung
chosen by the layer: `dmabuf`. `scripts/run_smooth_pair.sh --pair 0000:03:00.0 0000:74:00.0 --lock ~/wdb-test/.gpu.lock
--wait-others 300`, exec=owner pattern ab, `WDB_AFR_SCREEN=1` (present_wait), 300 frames, 3 runs per configuration; seven sweeps
of 42 runs plus 3 re-runs, every one rc=0, every AFR run `AFR_INIT state=on`. Files: scratchpad `tester/smooth-pair/` (sweeps/<sweep>/{SMOOTH.md, REPS.md,
setup.txt, runs/*/r*/cmd.txt}, premise/, tools/, DIGEST.md). The default `WDB_AFR_PRESENT_QUEUE=auto` already resolves to
`own` here (ruling 46, `present_queue_why=auto_radv`, family 1, `extra_index`): the sweep sets app / own explicitly.

### 13.1 Calibration and the premise

Calibration (fenced frames, verification phase): 720p 12 ms A 11.68 / B 13.20 ms (loads 9087 / 254); 20 ms A 19.80 / B 20.23;
8 ms A 8.21 / B 9.30; 1440p 12 ms A 11.99 / B 9.01 (B's floor at 1440p is about 9 ms: 64 iterations already took 10.7 ms
in phase 0, load_b 59). The layer's own service times under AFR (AFR_PACE `hr_svc_a/b`, default configuration) are equal
within 2 % in every IMMEDIATE sweep: 10.47 / 10.58 ms (720p 12), 18.95 / 18.83 (20), 6.72 / 6.65 (8), 10.47 / 10.55 (1440p
12): the pair is balanced as run. **But A under AFR is not A alone:** the same load that takes 10.3-10.5 ms per A frame under
AFR (AFR_LAT render_a) runs at 172.7 fps (5.8 ms per frame) without the layer. A idles half of each period under AFR and its
frames take about twice as long (most likely its clock management; not established). So the frame-rate gain over one device is
small on this pair: +9.7 % (720p 12), +5.4 % (20), +18.9 % (8), +8.0 % (1440p) for the old default.

Premise (pace off, depth 2, 720p, 12 ms, debug log; `tools/premise.py`, `tools/legs.py`, `tools/timeline.py`):
- The devices render in parallel (application frame time 5.27 ms against 10.5 ms per device frame) but IN PHASE: the
  application, throttled at depth 2, kicks a pair (A k, B k+1) within 0.1-0.6 ms of each other, so both finish together.
  A(k+1) is kicked before B(k) is ready in 139 of 139 B frames.
- Application queue: B(k) is ready (fence + host step) 0.27 ms after its render; its copy-in and present then wait behind A's
  in-flight frame on the graphics queue (AFR_LAT post_b avg 10.5 ms; k2img_b p50 21.5 ms against k2img_a 14.8); on screen
  alt 1985, age A 14.5 / B 21.25 ms.
- Own queue (dmabuf): B(k)'s copy-in on family 1 completes 10.6 ms after B(k)'s render (xfer_b p50 10548 us; own_copyin p99
  10.9 ms), i.e. 0.27-0.3 ms before B(k+2)'s render ends. With A's load halved the copy-in still ends at B(k+2)'s end (A's
  frame had ended 3 ms earlier); with B's load halved everything moves with B. **The copy-in waits for B's NEXT frame, not for
  A**: B's later submission fences the exported memory and A's import waits for it (most likely cross-device implicit
  synchronisation on the dma-buf's reservation object; not proven from the kernel side). B's frame reaches A one B frame late (age B 22.0 ms against
  A's 11.25) and together with A's next frame: alt 1989.
- Own queue on the `hostptr` rung (`WDB_AFR_TRANSPORT=hostptr`): the copy-in completes 0.44 ms after B's render (memcpy rung:
  0.57 ms), age B 11.5 ms. Still alt 1977 with the pacer off: the devices stay in phase, so B(k) and A(k+1) are ready together
  (release gap 16 us).

So the premise holds on RADV only with a transport that does not carry B's fences: the own queue then lands B's copy-in
mid-frame as on one card; on the dma-buf rung it does not, for a reason that has nothing to do with A's queues.

### 13.2 Results (medians of 3 runs; alt in per mille, 0 = even; ages are on-screen ages per device)

**p720-12**

| config | fps | scr p50 / p95 / p99 (ms) | scr alt (reps) | age A / B p50 (ms) |
|---|---|---|---|---|
| release d2 app (old default) | 189.5 | 5.50 / 10.75 / 11.00 | 950 (926-950-1054) | 19.00 / 21.25 |
| release d2 own (ruling 46 default) | 160.8 | 5.75 / 15.00 / 23.25 | 577 (575-577-671) | 16.00 / 18.25 |
| release d3 own | 181.6 | 5.50 / 12.25 / 14.50 | 841 (832-841-900) | 16.00 / 21.50 |
| image d2 own | 135.9 | 7.75 / 18.75 / 23.25 | 1041 (1014-1041-1068) | 17.75 / 21.50 |
| image d3 app | 186.4 | 5.50 / 8.50 / 11.75 | 580 (579-580-612) | 21.50 / 21.75 |
| image d3 own | 180.8 | 5.50 / 8.25 / 16.00 | 310 (252-310-330) | 20.25 / 21.75 |
| pace off d2 app | 189.6 | 1.25 / 12.50 / 15.00 | 1985 (1966-1985-1987) | 14.00 / 21.25 |
| pace off d2 own | 184.1 | 0.75 / 11.25 / 11.75 | 1989 (1979-1989-1989) | 11.25 / 22.00 |
| mirror | 172.6 | 6.00 / 6.25 / 6.25 | 29 (28-29-36) | - / - |
| A alone, no layer | 172.7 | - / - / - | - (-) | - / - |

**p720-20**

| config | fps | scr p50 / p95 / p99 (ms) | scr alt (reps) | age A / B p50 (ms) |
|---|---|---|---|---|
| release d2 app (old default) | 106.0 | 9.50 / 19.00 / 21.50 | 941 (939-941-943) | 36.00 / 37.75 |
| release d2 own (ruling 46 default) | 92.7 | 10.00 / 26.00 / 39.00 | 751 (748-751-812) | 29.75 / 31.50 |
| release d3 own | 102.7 | 9.50 / 22.25 / 29.00 | 925 (881-925-938) | 27.75 / 37.75 |
| image d2 own | 81.0 | 12.75 / 33.25 / 39.75 | 1102 (1068-1102-1115) | 27.50 / 34.75 |
| image d3 app | 105.6 | 9.50 / 18.25 / 22.00 | 785 (741-785-796) | 38.00 / 38.25 |
| image d3 own | 102.4 | 10.00 / 18.75 / 28.75 | 341 (327-341-452) | 35.50 / 38.75 |
| pace off d2 app | 106.8 | 1.25 / 20.00 / 27.91 | 1970 (1964-1970-1984) | 24.75 / 37.75 |
| pace off d2 own | 104.5 | 4.50 / 19.50 / 20.00 | 1990 (1969-1990-1992) | 19.50 / 38.50 |
| mirror | 100.6 | 10.00 / 10.50 / 10.50 | 24 (24-24-25) | - / - |
| A alone, no layer | 100.6 | - / - / - | - (-) | - / - |

**p720-8**

| config | fps | scr p50 / p95 / p99 (ms) | scr alt (reps) | age A / B p50 (ms) |
|---|---|---|---|---|
| release d2 app (old default) | 299.7 | 3.00 / 6.75 / 8.00 | 1216 (1181-1216-1265) | 9.50 / 13.50 |
| release d2 own (ruling 46 default) | 249.8 | 4.00 / 9.50 / 15.00 | 562 (495-562-566) | 10.25 / 11.75 |
| release d3 own | 288.5 | 3.50 / 7.75 / 9.50 | 781 (772-781-834) | 10.25 / 13.75 |
| image d2 own | 205.3 | 5.00 / 11.75 / 13.75 | 964 (920-964-1005) | 12.50 / 14.25 |
| image d3 app | 295.3 | 3.50 / 5.00 / 7.75 | 509 (507-509-529) | 13.50 / 13.75 |
| image d3 own | 287.6 | 3.50 / 4.50 / 10.00 | 251 (213-251-272) | 13.25 / 14.00 |
| pace off d2 app | 300.4 | 2.50 / 7.00 / 9.00 | 1982 (1974-1982-1985) | 9.00 / 13.50 |
| pace off d2 own | 289.4 | 1.75 / 7.25 / 7.75 | 1976 (1973-1976-1986) | 7.25 / 14.00 |
| mirror | 252.3 | 4.00 / 4.25 / 6.00 | 40 (40-40-41) | - / - |
| A alone, no layer | 252.1 | - / - / - | - (-) | - / - |

**p1440-12**

| config | fps | scr p50 / p95 / p99 (ms) | scr alt (reps) | age A / B p50 (ms) |
|---|---|---|---|---|
| release d2 app (old default) | 189.9 | 5.50 / 10.75 / 11.25 | 912 (897-912-1020) | 19.00 / 21.50 |
| release d2 own (ruling 46 default) | 155.5 | 6.25 / 17.25 / 21.00 | 568 (566-568-584) | 17.00 / 19.50 |
| release d3 own | 183.8 | 5.50 / 12.25 / 14.50 | 569 (546-569-642) | 18.00 / 21.50 |
| image d2 own | 129.6 | 7.75 / 15.00 / 21.00 | 870 (864-870-872) | 18.75 / 22.75 |
| image d3 app | 188.9 | 5.50 / 9.25 / 13.00 | 657 (633-657-666) | 21.00 / 21.50 |
| image d3 own | 183.1 | 5.50 / 7.25 / 16.00 | 272 (268-272-292) | 20.25 / 21.50 |
| pace off d2 app | 190.5 | 0.75 / 11.00 / 11.25 | 1988 (1969-1988-1988) | 14.25 / 21.50 |
| pace off d2 own | 179.5 | 2.25 / 11.75 / 12.25 | 1984 (1984-1984-1987) | 11.50 / 22.50 |
| mirror | 175.3 | 5.75 / 6.00 / 6.25 | 31 (31-31-33) | - / - |
| A alone, no layer | 175.9 | - / - / - | - (-) | - / - |

**hostptr-p720-12**

| config | fps | scr p50 / p95 / p99 (ms) | scr alt (reps) | age A / B p50 (ms) |
|---|---|---|---|---|
| release d2 app (old default) | 176.2 | 5.75 / 10.00 / 11.50 | 637 (634-637-648) | 18.75 / 12.00 |
| release d2 own (ruling 46 default) | 176.4 | 5.75 / 6.25 / 11.55 | 168 (150-168-190) | 17.25 / 12.00 |
| release d3 own | 176.0 | 5.75 / 7.75 / 11.57 | 221 (200-221-224) | 17.50 / 12.25 |
| image d2 own | 176.3 | 5.75 / 6.25 / 11.71 | 164 (142-164-172) | 17.50 / 12.00 |
| image d3 app | 175.9 | 5.75 / 9.50 / 10.75 | 560 (532-560-570) | 19.00 / 12.00 |
| image d3 own | 175.8 | 5.75 / 7.25 / 11.50 | 215 (175-215-219) | 17.75 / 12.25 |
| pace off d2 app | 176.2 | 5.75 / 11.75 / 11.75 | 1976 (1976-1976-1989) | 11.75 / 12.00 |
| pace off d2 own | 176.4 | 5.75 / 11.74 / 11.74 | 1984 (1983-1984-1984) | 11.75 / 12.00 |
| mirror | 171.0 | 6.00 / 6.25 / 6.25 | 29 (27-29-35) | - / - |
| A alone, no layer | 171.0 | - / - / - | - (-) | - / - |

**hostptr-p1440-12**

| config | fps | scr p50 / p95 / p99 (ms) | scr alt (reps) | age A / B p50 (ms) |
|---|---|---|---|---|
| release d2 app (old default) | 185.5 | 6.00 / 8.25 / 11.00 | 659 (636-659-662) | 18.00 / 12.25 |
| release d2 own (ruling 46 default) | 184.5 | 5.50 / 6.25 / 11.00 | 180 (178-180-186) | 16.50 / 12.75 |
| release d3 own | 186.5 | 5.50 / 6.25 / 11.00 | 193 (187-193-208) | 17.50 / 13.25 |
| image d2 own | 184.5 | 5.50 / 6.00 / 11.25 | 150 (136-150-150) | 16.75 / 12.75 |
| image d3 app | 185.1 | 5.75 / 7.75 / 9.00 | 503 (492-503-504) | 18.25 / 12.75 |
| image d3 own | 186.1 | 5.50 / 6.25 / 10.50 | 167 (154-167-180) | 17.75 / 13.25 |
| pace off d2 app | 183.2 | 6.75 / 11.25 / 11.50 | 1982 (1982-1982-1982) | 11.50 / 12.50 |
| pace off d2 own | 183.5 | 5.50 / 11.25 / 11.25 | 1981 (1981-1981-1982) | 11.25 / 12.75 |
| mirror | 153.0 | 6.75 / 7.00 / 7.00 | 30 (30-30-31) | - / - |
| A alone, no layer | 152.9 | - / - / - | - (-) | - / - |

**fifo720-12**

| config | fps | scr p50 / p95 / p99 (ms) | scr alt (reps) | age A / B p50 (ms) |
|---|---|---|---|---|
| release d2 app (old default) | 76.0 | 13.50 / 14.25 / 14.62 | 30 (29-31) | 80.00 / 80.00 |
| release d2 own (ruling 46 default) | 76.0 | 13.50 / 14.12 / 14.50 | 32 (31-32) | 80.00 / 80.00 |
| release d3 own | 76.4 | 13.50 / 14.25 / 14.88 | 44 (31-57) | 93.50 / 93.50 |
| image d2 own | 76.1 | 13.50 / 14.12 / 14.62 | 32 (32-33) | 80.00 / 80.00 |
| image d3 app | 76.3 | 13.50 / 14.25 / 14.75 | 34 (34-34-36) | 93.50 / 93.50 |
| image d3 own | 76.3 | 13.50 / 14.25 / 14.75 | 42 (37-42-48) | 93.50 / 93.50 |
| pace off d2 app | 76.0 | 13.50 / 14.25 / 14.50 | 35 (35) | 80.00 / 80.00 |
| pace off d2 own | 76.2 | 13.50 / 14.50 / 14.88 | 36 (35-36) | 80.00 / 80.00 |
| mirror | 75.7 | 13.50 / 14.12 / 14.50 | 25 (19-31) | - / - |
| A alone, no layer | 75.6 | - / - / - | - (-) | - / - |

UNSTABLE (range > 25 % of the median): only 720p 20 ms image d3 own (336 / 366 / 535; re-run 327 / 341 / 452; the re-run is in
the table). Every other configuration of every sweep repeated (REPS.md). Device B's budget peak: 33.2 MB (depth 2) / 40.5 MB
(depth 3) at 720p, 161.7 MB at 1440p; `WDB_TEST_CHAOS_B_MAX_MB` was not raised; no degrade line. The FIFO sweep ran at 76 fps
in every configuration including A alone: the frames were paced by a 74.89 Hz output (the desktop's other two monitors run at
74.89 Hz; DP-2 at 165), not by AFR.

### 13.3 The answer

**Do alternate frames from two physical devices reach the screen evenly with the display card on RADV and the layer's own
present queue? Not on the layer's default transport; nearly, on the hostptr rung.**
- dmabuf rung (what the layer picks): the own queue lowers on-screen alternation (best: image d3 own 251-341 against the old
  default's 912-1216) but never to one device's evenness (mirror 24-40), and it worsens the tail: on-screen p99 16.0 against
  11.0 ms (720p 12), 28.75 against 21.5 (20), 10.0 against 8.0 (8), 16.0 against 11.25 (1440p). **No configuration on this rung
  beats the old default under the rule "lowest alternation with p95 and p99 no worse"**: image d3 app comes closest (580 /
  p99 11.75 against 950 / 11.0 at 720p 12; 509 / 7.75 against 1216 / 8.0 at 8 ms, the one sweep where it passes; 657 / 13.0
  against 912 / 11.25 at 1440p). And ruling 46's default, release d2 own, COSTS here: 160.8 against 189.5 fps (-15 %) at 720p
  12, -13 % at 20 ms, -17 % at 8 ms, -18 % at 1440p, with p99 15-39 ms. Mechanism (13.1): B's copy-in waits for B's next
  frame through the dma-buf's implicit fences, and the depth-2 throttle keeps the devices in phase.
- hostptr rung: release d2 own gives alt 168 (150-190) at 720p and 180 at 1440p against 637 / 659 for release d2 app on the
  same rung, on-screen p95 6.25 against 10.0 / 8.25 ms, p99 11.55 against 11.50 and 11.0 against 11.0 (equal within one bucket),
  the same frame rate (176.4 / 184.5 fps against 176.2 / 185.5), A's age 1.5 ms lower, B's equal (12.0 ms). image d2 own is
  equal (164 / 150). Against the dmabuf rung's old default it costs 7 % of the frame rate at 720p (176.4 against 189.5; 1440p
  184.5 against 189.9, A's loads differ by 15 % between those two calibrations) and gains 9 ms of B's age (12.0 against 21.25).
  Against A alone: +3.2 % (720p) / +20.7 % (1440p, same sweep) frame rate; A alone's on-screen alternation is about 29.
- **The model's "image policy at depth 3"** is the smoothest IMMEDIATE configuration on the dmabuf rung in all four sweeps
 , but its p99 is worse than the default's, so it is not confirmed as a default; on the
  hostptr rung it is not needed (215 / 167, no better than release d2 own).
- **Release with the own queue suffices** where the copy-in really lands mid-frame (hostptr): yes, 168 / 180. On the dmabuf
  rung: no (562-751, p99 15-39 ms, 13-18 % of the frame rate lost).
- FIFO (vsync-locked, here at 74.89 Hz): every configuration is even on screen (alt 30-44, mirror 25) at 76 fps, with on-screen
  ages of 80 ms (depth 2) and 93.5 ms (depth 3): the display queue does the pacing and hides the pairs, at a large age cost and
  no frame-rate gain over A alone (75.6 fps).

**Proposed RADV default** (to be ruled, not built here): pace auto, policy release, depth 2, present queue own (ruling 46),
AND a transport whose import does not wait for B's later work: today the hostptr rung (`WDB_AFR_TRANSPORT=hostptr` reproduces
it), or a dma-buf rung fixed so that B's later submissions do not fence the slot A is reading (a buffer and export per slot
with B's submissions not referencing the slot being read, or explicit-sync flags on the shared buffers; to be designed). Until
then ruling 46 as built makes things worse on a two-device RADV pair that uses the dma-buf rung: the own queue should be
`auto` only where the transport is not dma-buf, or the transport fixed first.

**To re-measure on two identical RX 9070 XT cards** (B as fast as A; B's frames cross two bus hops on hostptr, B to system
memory then A from it, where a dma-buf of B's VRAM could be one peer-to-peer hop): (1) whether the dma-buf rung's copy-in waits
for B's next frame there too (premise legs: xfer_b against render_b, `tools/legs.py`); (2) hostptr against dmabuf in frame rate
and B's age at 1440p and 4K, where two hops of a full frame cost most; (3) whether A still runs at half speed under AFR (clock
management) when B is a second 9070 XT; (4) the frame-rate gain over one card, which this pair cannot show; (5) FIFO on the
165 Hz output (place the window on DP-2) and MAILBOX; (6) the same sweep at depth 3 to see whether the phase lock (pairs kicked
together) is what the remaining 150-190 per mille is.

### 13.4 Defects and oddities met

- run_smooth_pair.sh's first `--wait-others` matched its own command line (`--smoke .../wdb_smoke`) and waited its full bound
  before the probe (fixed in this branch; waits.txt `probe waited 301s`).
- AFR_SCREEN under FIFO: in 13 of 39 layer runs the screen measurement saw nothing (`AFR_SCREEN why=destroy ... present_mode=fifo
  released=2 reported=0 missed=2`, also in mirror); smooth_report.py took those as intervals of 0 (an "alt 0, p99 0.00"
  verdict). The report now leaves them out and lists them; the cause in the layer is not investigated.
- AFR_INIT printed `present_queue_why=ok` literally whenever the queue was taken; it now prints the deciding rule.
- B's calibration at 1440p cannot reach 12 ms from below (9.0 ms at the smallest load) while the layer's service times are
  still balanced (10.47 / 10.55): the fenced calibration and the AFR regime disagree on both devices (A: 12.0 fenced, 5.8 ms
  per frame pipelined alone, 10.5 ms under AFR).

## 14. The frame transport between two cards: implicit synchronisation, ruling 50 built (2026-11-18, w5-tester-smooth, transport lane)

**Measured, not modelled.** Same machine as section 13 (RX 9070 XT 0000:03:00.0 as A, the 9800X3D's integrated GPU
0000:74:00.0 as B, RADV / Mesa 26.2.4 on both, kernel 7.2.9-1-MANJARO), chaos exec (`WDB_TEST_CHAOS=1`), layer and tools built
on the machine from this branch (RelWithDebInfo), every GPU run under `flock ~/wdb-test/.gpu.lock timeout` after waiting for the
other engineers' programs. Files: scratchpad `tester/transport/` (`machine/out/<set>/runs/<config>/r<n>/{cmd.txt,stdout.txt,
wdb.log,rc.txt}`, `machine/out/isync/*.txt`, the scripts `srun.sh`, `sweep.sh`, `chain*.sh`, `clk.sh`, `sampler.sh`, `gpurun.sh`;
`mac/` the lavapipe logs). Every run below rc=0 except one (14.6).

### 14.1 The mechanism, proven: `tools/probes/isync_probe`

A standalone program (no layer; one forked child per setup). One device exports a buffer (in a VkDeviceMemory that also holds a
32 MiB sibling buffer), the other imports it; or both import one anonymous host mapping (hostptr). The "other" device runs a
~45-60 ms job (copies between two buffers of its own, calibrated); 3 ms after its submit the "victim" device submits a 1 MiB copy
that touches the shared buffer (`shared`) or only buffers of its own (`unrel`), and times submit to fence; `job=sib` makes the
other device's job write the sibling buffer in the shared memory instead. Three repetitions each, every verdict identical in all
three (`isync/try1.txt`, `isync/all1.txt`):

| setup (exporter, memory, handle) | victim A, other B's job | victim B, other A's job |
|---|---|---|
| B exports system memory (GTT, cached), dma-buf: **the layer's dmabuf rung** | `shared` 55.3-56.3 ms, `unrel` 55.1-55.7 ms, `sib` 57.2-60.1 ms: **waits** (B's job 55-60 ms) | 0.16-0.97 ms: does not wait |
| B exports VRAM (carve-out), dma-buf (ruling 49's direct read) | 55.3-55.8 ms: **waits** | 0.15 ms: does not wait |
| B exports GTT, opaque fd | 56.9-58.0 ms: **waits** | 0.17-0.27 ms: does not wait |
| A exports GTT, dma-buf (export from the consumer) | 0.12-0.42 ms: does not wait | 41.9-42.9 ms: **waits** (and `sib` 830 ms behind an 830 ms job) |
| A exports VRAM, dma-buf (ruling 49's direct write) | 52.2-52.7 ms: **waits** | 43.8-45.0 ms: **waits** |
| one host allocation imported on both (hostptr) | 0.08-0.16 ms: does not wait | 0.14-0.28 ms: does not wait |

While the other device's job runs, the dma-buf itself says so: `poll(POLLIN|POLLOUT)` on the fd is not ready and the sync file
from `DMA_BUF_IOCTL_EXPORT_SYNC_FILE` (read+write) is pending, for a job that never touches the buffer; both are ready once it
ends. **The rule:** between two amdgpu devices, a device that has imported a dma-buf from the other waits, in EVERY submission
(including ones that do not reference the buffer), for every submission the exporter has in flight; the exporter of a
system-memory buffer never waits for the importer. With a VRAM export of the discrete card both wait (most likely the buffer
migrating between VRAM and GTT for a peer that cannot reach VRAM; not traced). A host allocation imported on both devices
shares no fences.

Why, from the sources: RADV makes every VkDeviceMemory that is not a driver-local buffer resident in every submission (the
global BO list, in use whenever bufferDeviceAddress or descriptor indexing is enabled, as in every game and in the probe:
`bda=1/1`); exported and imported memory is never local. The kernel's command submission adds the job's fence to the
reservation object of every BO in the list (as a writer), and a dma-buf import from another device shares the exporter's
reservation object (`dma_buf->resv`). Before running a job it syncs to the fences of each listed BO: `AMDGPU_SYNC_EXPLICIT` (the
BO was created with `AMDGPU_GEM_CREATE_EXPLICIT_SYNC`, which RADV sets on its own allocations) skips them, `AMDGPU_SYNC_NE_OWNER`
(every other BO) waits for every fence that is not of the same device and owner, so every fence of the other device
(`amdgpu_sync.c` `amdgpu_sync_test_fence`, read for this study). The imported BO does not carry the exporter's EXPLICIT_SYNC flag
(`amdgpu_dma_buf_create_obj` copies only placement and caching flags: from memory of the source, the fetch was refused), so the
importer is implicitly synchronised and the exporter is not, which is exactly the table. The userptr BOs of hostptr are two
separate BOs with their own reservation objects.

What a layer can do from user space, tried where cheap: a separate memory object per slot (`unrel` / `none`: the export need
not be referenced at all) does not help; exporting from the consumer moves the wait to the producer (B's every submission,
its rendering included, would wait for A's in-flight frame); VRAM exports wait both ways; an opaque fd is the same dma-buf
underneath; `DMA_BUF_IOCTL_EXPORT_SYNC_FILE` only reads the fences and `IMPORT_SYNC_FILE` only adds them (there is no ioctl
that removes fences or sets EXPLICIT_SYNC on an import). **No dma-buf route between two amdgpu devices is non-blocking from user
space**; hostptr is. Consequence beyond the copy: with the dmabuf rung every submission of device A, the game's frames
included, waited for B's in-flight frame (14.4: A's service time 11.1 ms on dmabuf, 7.1 ms on hostptr). On two RX 9070 XT
cards the same rule applies (same driver, same kernel path); only the VRAM-placement detail may differ.

### 14.2 Ruling 50 (a) and (b) built

The transport's self-test (AFR.md 13) now measures, between two physical GPUs, whether each proven rung blocks: the handover's
direction with an unrelated ~6 ms job on the producer (A's copy-in timed) and on the consumer (B's copy-out timed), calibrated
in two passes; `AFR_XFER_SELFTEST ... blocks=<0|1|-> c_us c_job_us p_us p_job_us`. Auto skips a blocking rung (memcpy, which
shares nothing, is always below it); `WDB_AFR_TRANSPORT` still forces one. `WDB_AFR_PRESENT_QUEUE=auto` keeps the own queue on
RADV only for one physical device or a non-blocking route (`present_queue_why=auto_radv | auto_radv_nonblocking |
auto_route_blocks | auto_route_unmeasured`). On the pair, every device creation of this study: dmabuf `blocks=1` (A's copy
7.98-8.36 ms behind a 7.9-8.3 ms B job; B's copy-out 32-59 us), hostptr `blocks=0` (A's copy 34-387 us; B's 22-42 us); the layer
picks hostptr and the own queue (`AFR_XFER ... rung=hostptr ... two_phys=1 dmabuf_blocks=1 hostptr_blocks=0`,
`present_queue_why=auto_radv_nonblocking`). Self-test cost: about 33 ms per rung (was 12 ms), two physical GPUs only. The direct
routes of ruling 49 are NOT built: both VRAM exports block (14.1), so neither can be faster than hostptr without blocking.

### 14.3 The default, measured (no overrides beyond chaos exec; IMMEDIATE, `WDB_AFR_SCREEN=1`, 300 frames, 3 runs)

Loads from section 13's hostptr calibrations (720p 12 ms 9184/274, 1440p 12 ms 2589/59, 720p 8 ms 6210/158). "Old default" =
`WDB_AFR_PRESENT_QUEUE=app WDB_AFR_TRANSPORT=dmabuf` (pace auto, release, depth 2). fps | on-screen p50/p95/p99 ms | alt per
mille (per run) | on-screen age A/B p50 ms | pacer service A/B ms:

| set | default (hostptr, own, chosen by the layer) | old default (dmabuf, app) | A alone |
|---|---|---|---|
| 720p 12 ms | 175.6 / 5.75 / 6.75 / 11.55 / 164 (159, 199, 164) / 17.25 / 12.00 / 7.09 / 11.39 | 175.5 / 6.00 / 11.75 / 13.50 / 895 (891, 895, 913) / 20.50 / 23.00 / 11.11 / 11.41 | 169.8 |
| 1440p 12 ms | 185.1 / 5.50 / 6.25 / 10.75 / 159 (159, 162, 151) / 16.25 / 12.50 / 6.38 / 10.89 | 190.8 / 4.50 / 10.75 / 11.00 / 1422 (1422, 1370, 1444) / 14.50 / 21.50 / 10.64 / 10.47 | 153.2 |
| 720p 8 ms | 300.7 / 3.50 / 4.00 / 6.75 / 171 (171, 182, 127) / 10.25 / 7.25 / 4.97 / 6.63 | 300.6 / 3.00 / 6.75 / 7.00 / 1283 (1001, 1283, 1379) / 9.50 / 13.50 / 6.47 / 6.64 | 249.6 |

The default now gives what section 13's hostptr rows gave: alternation 151-199 (13: 150-190), p95 4.0-6.75 ms, p99 equal or
lower than the old default's (11.55 vs 13.50; 10.75 vs 11.00; 6.75 vs 7.00), B's age about halved. Frame rate equal at 720p,
-3.0 % at 1440p (185.1 vs 190.8). Every row repeats within its spread (fps within 2 %, alternation within 40 per mille except the
old default at 720p 8 ms, 1001-1379, unstable as in section 13).

**The remaining 150-190 (720p 12 ms, 3 runs each):**

| config | fps | p95 / p99 | alt (runs) | img alt | age A/B |
|---|---|---|---|---|---|
| default (pace auto, release, depth 2, own) | 176.0 | 6.75 / 11.56 | 160 (160, 168, 152) | 1981 | 17.25 / 12.00 |
| depth 3 | 175.9 | 7.75 / 11.75 | 231 (231, 238, 230) | 1981 | 17.50 / 12.25 |
| image policy, depth 3 | 175.6 | 7.25 / 11.75 | 202 (202, 212, 193) | 1984 | 17.75 / 12.25 |
| pace off | 176.1 | 11.75 / 12.25 | 1980 | 1983 | 11.75 / 12.00 |
| pace off, depth 3 | 175.4 | 13.00 / 14.00 | 1979 | 1980 | 12.00 / 12.25 |
| `WDB_AFR_LATENCY=low` | 176.0 | 6.25 / 11.55 | 159 (159, 163, 155) | 1981 | 17.25 / 12.00 |
| `WDB_AFR_LATENCY=ultra` | 175.9 | 6.50 / 11.56 | 168 (174, 157, 168) | 1984 | 17.25 / 12.00 |

The images still complete in pairs everywhere (`img alt` 1980-1984: A's frame k+1 and B's frame k are started together and
finish together, the depth-2 phase lock of section 13); it is the pacer's hold that spaces the releases (pace off: 1980). Depth
3 does not break the lock and makes it worse (231); neither frame-start gate changes it. The 150-190 left is the pacer evening
a paired stream: its p99 (11.5 ms, two periods) shows an occasional release that slips a whole period. What would bring it
under 100: breaking the phase lock at the source, i.e. starting the two devices' frames half a period apart (a frame-start
offset for every other frame), so that images arrive alternately and the pacer has nothing to space. Cost: up to half a period
of added latency on one device's frames (about 3 ms here) and a new gate rule; not built. Worth it only on a pair whose two
devices are equally fast: on this pair the gain is already small (14.4).

### 14.4 Device A at half speed under AFR, and the clocks

A's clock sampled every 10 ms from sysfs while running (read-only: hwmon `freq1_input` (sclk), `gpu_busy_percent`,
`pp_dpm_mclk`), 900 frames, 720p 12 ms loads, 3 runs (the first A-alone run's samples began during the wait for the lock and are
discarded):

| run | sclk MHz p10/p50/p90 | busy % p10/p50/p90 | mclk | frame time | A's per-frame service |
|---|---|---|---|---|---|
| A alone | 3036-3038 / 3047-3055 / 3071-3073 | 100 / 100 / 100 | 1258 MHz | 5.87 ms | 5.87 ms |
| default (hostptr, own) | 1965-1991 / 2531-2552 / 3015-3045 | 57-58 / 68-69 / 86-90 | 1258 MHz | 5.69-5.70 ms | 7.1 ms (AFR_PACE svc A) |
| old default (dmabuf, app) | 1911-2010 / 2469-2556 / 2999-3037 | 55-57 / 69-70 / 87-90 | 1258 MHz | 5.69-5.70 ms | 11.1 ms |

Two causes. Most of the old 10.5 ms (section 13) was the dma-buf rule of 14.1: every A submission waited for B's in-flight
frame (A's service 11.1 ms on dmabuf, 7.1 ms on hostptr, same clocks). The remaining 7.1 vs 5.87 ms (1.21x) matches A's clock:
it runs at a median 2530-2550 MHz under AFR (busy 68-69 %) against 3050 MHz alone (3050/2540 = 1.20). The memory clock does not
move. So yes, the card clocks down when it idles part of each period, by about 17 % here; it does not halve. For a gain at light
load this means: two equal cards each idle half the time lose about a fifth of their speed to clocking, so AFR at light load
gains at most about 1.6x rather than 2x; whether the 9070 XT holds its clock better when the other card is a second 9070 XT (and
both are busier) is to be measured on the two cards. Nothing was changed on the machine (no power profile, no forced level).

### 14.5 The handover's legs (ruling 49), 2560x1440 RGBA8, default (hostptr, own queue), info level

From the three 1440p default runs (AFR_LAT, AFR_STATS) and three runs with `WDB_TEST_XFER_BENCH=2560x1440` (the transport's
device-creation bench, 60 transfers):

| leg | how measured | value |
|---|---|---|
| B's copy-out (14.7 MB into the host allocation) | bench `produce_p50_us` (submit to fence seen) | 787-791 us (GPU copy alone: p2p_bench 0.377 ms) |
| B's fence to the present thread | inside AFR_LAT `render_b` / `pt_wait_b` | not separable at info level (no GPU timestamps on B) |
| host leg | `handover_host_leg_us_p50` | 0-1 us (hostptr: nothing to copy, coherent) |
| A's copy-in, submit to fence (own queue) | `own_copyin_us_p50/p99` (bucket edges) | 512 / 512-2048 us; bench `consume_p50_us` 340-342 us |
| B ready to copy-in done (wake, submit, copy, wake) | AFR_LAT `xfer_b_us_avg` / `p99` | 476-506 / 1728-2432 us |
| whole bench transfer | bench `total_p50/p99_us` | 1127-1134 / 1192-1367 us (memcpy rung: 1678-1739 / 2677-3427) |

Where the 2.1 ms of the earlier measurement went: it was the dmabuf rung's wait, i.e. A's copy-in waiting for B's next
submission (14.1), not a poll interval or a sleep. On the chosen route the handover after B's render costs 0.48-0.51 ms on
average (A's GPU copy 0.34 ms plus about 0.15 ms of submit and wake), plus B's copy-out inside B's frame (about 0.4-0.8 ms):
about 1.3 ms in all against two bus hops of 0.71 ms (p2p_bench mode c), so within ruling 49's "twice the bus time" at the
average, not at p99. Reviewed for avoidable waits: `wait_b` blocks in `vkWaitForFences` (1 ms slices only while other records
need polling, and a fence wait returns at the signal, so the slices add no latency); the own-queue path then waits for the
copy-in's fence before the pacer decides (ruling 23: the pacer's ready time is that fence) and presents. No poll interval,
sleep or redundant fence wait was found on the path; the one removable step would be submitting A's copy-in before B finishes
with a cross-device semaphore (sync_fd), which saves one thread wake-up (about 0.1 ms) but moves B's failure handling into a
GPU wait on A (invariant 8 and the deferred present's B-failure rules); not done. Nothing changed in the code for this item; B's
copy-out GPU time on its own still needs a timestamp pair on B (AFR.md 12.8).

**Correction (lane w7-handover, 2026-11-18; AFR.md 12.9).** The 2.1 ms above, and the kit's c6 `fullsize` figure that ruling
49 started from, is not the dma-buf rung's wait: that step runs FIFO, and the same build gives 2077 us on dmabuf, 2135-2169 on
hostptr and 2180 on memcpy. It is the present thread's wait for B's fence, which covers B's own rendering of the frame (B
starts it shortly before the thread looks under FIFO) and the copy-out. With a timestamp pair on B now built, a typical c6
handover (hostptr, own queue, 3 runs) is `handover_us` 2171-2211 us avg = 5-6 queued + 1068-1099 B still rendering + 1019-1082
B's copy-out on the iGPU's GPU (702-739 when the iGPU is kept busy) + 46-52 fence to copy-in submit; A's copy-in then 373-381.
The 1.3 ms of this section is a different sum: B's copy-out from the transport bench (`produce_p50_us` 787-791, submit to
fence) plus AFR_LAT `xfer_b` (B ready to copy-in done, 476-506, IMMEDIATE runs), i.e. the transfer without B's rendering; the
new `handover_xfer_us_avg` (B's copy-out + fence to copy-in + A's copy-in) is the same quantity measured per frame: 1447-1509
under FIFO, 1245-1278 under IMMEDIATE on the pair. The implicit synchronisation of 14.1 is real but shows elsewhere (A's
copy-in behind B's next frame in GPU-bound IMMEDIATE runs), not in this step.

### 14.6 FIFO: the on-screen timing that stopped after 1-3 frames

Cause (in the layer): the screen-timing helper ended a swapchain's measurement on the first `VK_ERROR_DEVICE_LOST` or
`VK_ERROR_SURFACE_LOST_KHR` returned by `vkWaitForPresentKHR`. Under FIFO on X11 (Xwayland) RADV returns
`VK_ERROR_DEVICE_LOST` from that wait for one of the first ids while the device and its presents are fine; the slot then went
dead, every later present skipped it, and AFR_SCREEN said `released=2 reported=0 missed=2`. Shown with the new appended fields
before the fix: mirror under FIFO 3 of 3 runs `released=3 reported=0 missed=3 wait_errors=1 wait_err=-4 wait_retired=1`. Fix
(9b436f3): a wait error is that frame's miss; only 16 errors in a row retire the swapchain. After: 12 of 12 FIFO runs measured
(default 6, old default 3, mirror 3), 6 of them with one `wait_err=-4` that would have ended the measurement before (default
alternation 32-50, age 80 ms on the 74.89 Hz output, as section 13). Why the WSI's wait reports a lost device is Mesa's
(investigated in lane w7-handover: Mesa's X11 WSI before 26.2.6 reports a wait that times out after the GPU work as `VK_ERROR_DEVICE_LOST`, the device is fine; the layer now takes such a return at the deadline as a timeout, `wait_lost_timeouts`; AFR.md 19). One run failed for a reason of mine: `d3-720-12 afr_default_d3 r2` rc=2, its runner script was
edited while it started; re-run (rc=0).

## 15. The phase offset between the two devices: ruling 51 built and measured (2026-11-18, w6-phase)

**Measured, not modelled.** Same machine and pair as sections 13-14 (RX 9070 XT 0000:03:00.0 as A on DP-2, the integrated
GPU 0000:74:00.0 as B, RADV / Mesa 26.2.4, chaos exec `WDB_TEST_CHAOS=1`), layer and wdb_smoke built on the machine from this
branch (RelWithDebInfo, ctest 7/7), loaded through a private manifest (every log header names `~/wdb-test/phase/manifest`;
`AFR_PACE_INIT ... phase=<knob> phase_site=acquire`). Every run: afr_gpuload, 300 frames, IMMEDIATE (FIFO where named),
`WDB_AFR_SCREEN=1`, exec=owner pattern ab, the layer's defaults otherwise (ruling 50: hostptr route, own present queue, pace
auto, release, depth 2), under `flock ~/wdb-test/.gpu.lock timeout`; three runs per configuration, interleaved; 189 runs, every
one rc=0, every one `AFR_INIT state=on`. Files: scratchpad `tester/phase/` (`TABLES.md`, `COMMANDS.txt`, `machine/` scripts and
`machine/out/<sweep>/{SMOOTH.md,PHASE.md,runs/<config>/r<n>/{cmd.txt,wdb.log,stdout.txt,rc.txt}}`, debug timelines under
`machine/out/probe*`).

### 15.1 What was built (AFR.md 19.3)

`WDB_AFR_PHASE=off|half|<per mille>` (default off; a tuning knob, not in meat3's allowlist). Pure logic `afr_phase.h`
(unit-tested: convergence from the locked state, a period change, one device suddenly slower, pattern change, leaving the
GPU-bound state, the latency gate, the bounds), integration `afr.cpp phase_start` at the return of the application's acquire
(the last call that can block before a frame's first submit in a frame loop; the present's return is followed by the
application's own fence wait and the layer's acquire poll, which absorb a delay there). Signal: the pacer's completion
times, one sample per (A k, B k+1) pair, against the measured pair period. Controller: the device that completes early is
held by the phase error, once, then nothing until the effect is measured (`shift`, default); test knobs
`WDB_TEST_AFR_PHASE_MODE=hold` (a controlled hold at every start of that device's frames) and `space` (every frame start
held to the previous start + half the period x 15/16: start spacing, both devices), `WDB_TEST_AFR_PHASE_MOVER`. Bounds: one
period, 50 ms; dropped when not GPU-bound, pattern not ab, warm-up; only the remainder of a latency-gate delay. The pacer's
`c_app` excludes the phase holds (else the first hold made the application look CPU-bound: 111 of 300 decisions
`not_bound` in the first probe). Statistics appended to AFR_PACE: `phase phase_target_pm phase_pm_p50 phase_samples
phase_holds(_a,_b) phase_held_us phase_hold_us_max phase_w_*`.

### 15.2 Results (medians of 3 runs; alt per mille, 0 = even; ages on screen per device; fps from AFR_SCREEN)

| sweep | config | fps | scr p50 / p95 / p99 (ms) | scr alt (reps) | img alt | age A / B p50 (ms) | pacer hold avg (ms) | phase holds / held (ms per run) |
|---|---|---|---|---|---|---|---|---|
| 720p 12 ms | default (phase off) | 175.8 | 5.75 / 6.75 / 11.58 | 161 (161-154-166) | 1983 | 17.25 / 12.00 | 2.6 | - |
| | half | 140.0 | 6.25 / 12.75 / 13.22 | 483 (483-487-482) | 1970 | 18.00 / 12.50 | 2.7 | 71 / 339 |
| | 400 | 146.4 | 6.25 / 12.25 / 12.66 | 414 (421-414-412) | 1982 | 17.75 / 12.50 | 2.7 | 71 / 256 |
| | 600 | 134.6 | 6.25 / 14.00 / 14.00 | 540 (534-540-544) | 1962 | 18.00 / 12.50 | 2.7 | 71 / 423 |
| | half, mover A | 162.6 | 5.75 / 11.75 / 13.96 | 362 (366-345-362) | 1008 | 11.75 / 14.25 | 1.9 | 61 / 491 |
| | half, hold mode | 113.0 | 5.75 / 17.75 / 18.25 | 1511 (1511-1519-1224) | 1475 | 11.75 / 13.50 | 0.4 | 136 / 922 |
| | half, space mode | 175.3 | 5.75 / 8.25 / 11.75 | 231 (457-231-230) | 1768 | 13.50 / 13.50 | 2.5 | 176 / - |
| | pace off | 175.8 | 3.50 / 11.75 / 12.11 | 1981 | 1982 | 11.75 / 12.00 | 0 | - |
| | pace off + half | 139.8 | 4.00 / 18.25 / 18.73 | 1969 | 1972 | 12.25 / 12.50 | 0 | 71 / 338 |
| | pace off + space | 175.6 | 3.50 / 13.25 / 13.98 | 1800 | 1809 | 8.25 / 13.00 | 0 | - |
| 1440p 12 ms | default | 186.0 | 5.50 / 6.25 / 10.75 | 157 (154-166-157) | 1982 | 16.25 / 12.50 | 2.4 | - |
| | half | 179.0 | 5.50 / 9.00 / 12.24 | 310 (310-464-307) UNSTABLE | 1683 | 13.75 / 12.50 | 2.2 | 70 / 262 |
| | half, space | 186.0 | 5.50 / 6.75 / 10.50 | 196 (185-196-197) | 1969 | 12.75 / 12.50 | 2.4 | 143 / - |
| | pace off + half | 166.7 | 5.00 / 16.75 / 18.00 | 1736 | 1737 | 11.00 / 12.75 | 0 | 70 / 277 |
| | pace off + space | 186.2 | 4.50 / 11.75 / 12.25 | 1971 | 1971 | 7.50 / 12.50 | 0 | - |
| 720p 8 ms | default | 300.9 | 3.50 / 4.00 / 6.75 | 174 (174-139-183) | 1979 | 10.25 / 7.25 | 1.5 | - |
| | half | 299.6 | 3.50 / 5.00 / 6.75 | 253 (253-253-264) | 1796 | 8.50 / 7.50 | 1.4 | 70 / 158 |
| | half, space | 297.4 | 3.50 / 4.50 / 6.75 | 207 (207-220-193) | 1815 | 8.25 / 8.00 | 1.5 | 191 / - |
| | pace off + half | 297.1 | 3.00 / 7.75 / 8.50 | 1786 | 1798 | 6.00 / 7.50 | 0 | 70 / 157 |
| 720p 20 ms | default | 106.6 | 9.50 / 10.50 / 18.75 | 172 (172-171-173) | 1987 | 28.00 / 19.50 | 4.3 | - |
| | half | 86.5 | 9.50 / 19.50 / 20.00 | 461 (461-464-461) | 1977 | 29.00 / 20.00 | 4.4 | 71 / 559 |
| | half, space | 106.6 | 9.00 / 14.00 / 19.00 | 372 (340-393-372) | 1659 | 21.50 / 21.50 | 3.6 | 151 / - |
| | pace off + half | 86.4 | 7.25 / 28.75 / 29.50 | 1976 | 1976 | 19.75 / 20.25 | 0 | 71 / 559 |
| 720p 12, B +30 % load | default | 136.0 | 7.25 / 8.25 / 14.88 | 170 (170-173-167) | 1987 | 22.25 / 15.50 | 3.3 | - |
| | half | 112.5 | 7.75 / 15.75 / 16.75 | 449 (449-457-298) UNSTABLE | 1958 | 22.75 / 15.75 | 3.5 | 71 / 424 |
| | half, space | 136.0 | 7.25 / 10.00 / 14.89 | 284 (276-286-284) | 1780 | 17.25 / 17.25 | 3.0 | 147 / - |
| 720p 12, A +30 % load | default | 175.3 | 5.75 / 6.25 / 11.58 | 161 (158-163-161) | 1980 | 17.25 / 12.00 | 2.6 | - |
| | half | 143.3 | 6.25 / 13.25 / 15.50 | 470 (410-470-523) | 1765 | 17.50 / 13.50 | 2.6 | 71 / 345 |
| | half, space | 174.6 | 5.75 / 6.75 / 11.58 | 170 (176-165-170) | 1862 | 13.50 / 13.50 | 2.4 | 153 / - |
| FIFO 720p 12 (74.89 Hz output) | default | 76.1 | 13.50 / 14.25 / 14.48 | 37 | 1292 | 80.00 / 80.00 | 0 | - |
| | half | 76.1 | 13.50 / 14.25 / 14.50 | 33 | 1102 | 80.00 / 80.00 | 0 | 0 / 0 (not GPU-bound) |
| | half, space | 76.0 | 13.50 / 14.25 / 14.50 | 36 | 847 | 80.00 / 80.00 | 0 | 0 |

(Space-mode "holds" count every held frame start, the others one hold per correction; "held" is the total per 300-frame run.
UNSTABLE: range above 25 % of the median. 720p 12 ms half, space: 457 / 231 / 230, one outlier run.) The +30 % loads change the
pacer's service estimates as listed in TABLES.md; on this pair A's estimate stays below B's even with A's load raised 30 %
(7.5 against 11.4 ms), so "A slower" was not reached. The FIFO sweep ran at 76 fps on a 74.89 Hz output: wdb_smoke has no window
position option and the KDE Wayland compositor places the window, so the 165 Hz DP-2 output could not be chosen.

### 15.3 What the timelines show (debug runs, `tools/timeline.py`, `legs.py`)

- Default: B(k) and A(k+1) present 0.6 ms apart and are seen complete 10 us apart (p50; `ready-A(k+1)end` -14 / -10 / -7 us
  p10/p50/p90), although A's own service is 5.8 ms (`own_a_us_p50` 5774) and A(k+1) is kicked 10.8 ms before B(k) ends.
- `half` (shift): the hold lands on B's frame start (B203 presents 5 ms later than the natural 24.7 ms) and the application
  starts A(k+1) 0.1 ms after B's present, as before: the single application thread carries the delay into the next frame of
  the other device, so the PAIR moves, not one device; the pair re-forms at once (`ready-A(k+1)end` -12 us), the controller
  measures the phase still at 800-875 per mille (`phase_pm_p50`) and corrects every other pair (70-71 holds per run), each
  correction costing the pair a fraction of a period: -20 % frame rate at 720p 12 and 20 ms, -4 % at 1440p, none at 8 ms.
- `space`: frame starts become even (present calls 5.4-6.0 ms apart), at the same frame rate, and A's on-screen age drops
  2.0-6.5 ms (B's rises 0-2.0); the images still complete in pairs (`img_alt` 1659-1969), A(k+1) seen complete 0.34 ms
  (p50) after B(k). With A's frame at 5.8-8 ms and B's at 11.4, even starts give paired completions (start gap P/2 + A's
  service - B's service ~ 0), and the in-order present thread then takes A(k+1) right behind B(k).
- The completion times of A's frames that the layer has are bounded by the in-order present thread (A(k+1) is looked at once
  B(k) is released), so the measured phase is pinned near the pair; this is the controller's signal, and the reason a
  measured `phase_pm_p50` of 500-525 in one probe (hold mode, mover B) went with on-screen alternation 750.

### 15.4 The answer

**Does the offset bring on-screen alternation under 100 with p99 no worse? No, in no configuration on this pair.** Every
`WDB_AFR_PHASE` setting raises on-screen alternation above the default's 157-174 (half: 253-483; 400 / 600: 414 / 540; the best
variant, start spacing, 170-372) and none breaks the image lock (`img_alt` 1008-1982 against 1979-1987). Costs: the default
shift costs 0-20 % of the frame rate (140.0 against 175.8 fps at 720p 12, 86.5 against 106.6 at 20 ms) and raises p95 / p99
(12.75 / 13.22 against 6.75 / 11.58 ms at 720p 12); spacing costs no frame rate and lowers A's on-screen age (13.5 against
17.25 ms at 720p 12) but still loses on alternation. **With the pacer off the offset alone does nothing** (1673-1976 against
1977-1992 with the pacer off and no offset): the pacer's hold is what makes the default 157-174, and it has no less to do
with the offset (hold avg 2.2-4.4 ms in both). **Unequal loads**: the controller stays bounded (holds of at most 6-8 ms, one
per correction, 71 per run; no runaway, no oscillation of the frame rate between runs) but does not reach its target.
**FIFO**: even in every configuration (33-37), 80 ms of age, the offset switched off by itself (not GPU-bound, 0 holds).
**Candidate default for two equal cards: not on this evidence.** It stays off (the default of ruling 51).

**To re-measure on two equal RX 9070 XT cards** (where A's and B's frames take the same time, which this pair cannot show):
(1) `WDB_TEST_AFR_PHASE_MODE=space` against the default: with equal service, even starts should give even completions, so
this is the one variant whose failure here is explained by the unequal pair; judge on `scr alt`, p95 / p99 and fps as above;
(2) whether A's completion as the layer sees it still follows B's previous frame (`legs.py` `ready-A(k+1)end`; a real wait
would show at about 0 us with equal cards too, an in-order look would not); (3) `half` (shift) and `hold` once more, to see
whether the application's thread still carries the hold into the other device's next frame; (4) FIFO on the 165 Hz output
(the window must be placed there by hand or by a compositor rule).

## 16. True completion times: are the pairs real, and where A's 11 ms go (2026-11-18, w7-svc)

**Measured, not modelled.** Same machine and pair as sections 13-15 (RX 9070 XT 0000:03:00.0 as A, the integrated GPU
0000:74:00.0 as B, RADV / Mesa 26.2.4, chaos exec), layer and wdb_smoke built on the machine from this branch (Release),
private manifest, `afr_gpuload`, 300 frames, IMMEDIATE, window sizes given (1280x720, 2560x1440), `WDB_AFR_SCREEN=1`, the
layer's defaults (hostptr, own queue, pace auto, release, depth 2), three runs per configuration interleaved, every run
under `flock ~/wdb-test/.gpu.lock` (another lane's runs shared the machine). 91 runs, every one rc=0, `AFR_INIT state=on`
on both devices, no `AFR_OFF`, no `MIRROR_B_DEGRADED`, `td_miss` 0 wherever the knob was on. Loads as section 15. Files:
scratchpad `tester/svc/` (the w7 lane's `SMOOTH.md` / `TDSUM.md` per set in `w7old/out/<set>/`, `timelines.txt`; its raw run
directories were not kept). Section 16.6 re-measures everything on the branch that carries the instrument now (w8-svc).
Instrument: AFR.md 19.4 (`WDB_AFR_TRUE_DONE=1`: a fence of the layer's own on an empty submit at the start of every present
call, on the owner's queue, one watcher thread per device).

### 16.1 True completions (`WDB_AFR_TRUE_DONE=1`, the layer's defaults otherwise; medians of 3, per run in brackets)

| set | true alt (runs) | reordered / frames | A call->true done p50 / p99 (ms) | AFR_LAT render_a (the look) | true svc A / B (ms) | pacer hr_svc A / B (ms) |
|---|---|---|---|---|---|---|
| 720p 12 ms | 1986 (1987-1981-1986) | 144 / 299 | 7.25 / 11.50 | 11.05 | 7.42 / 11.31 | 8.22 (8.22-9.16-7.40) / 11.36 |
| 1440p 12 ms | 1988 (1988-1982-1988) | 145 / 299 | 6.75 / 10.00 | 10.15 | 7.00 / 10.69 | 6.53 (6.53-7.60-6.33) / 10.76 |
| 720p 8 ms | 1991 (1991-1991-1989) | 147 / 299 | 4.25 / 8.00 | 6.40 | 4.34 / 6.60 | 4.81 / 6.63 |
| 720p 20 ms | 1986 (1982-1986-1988) | 140 / 299 | 11.25 / 18.75 | 18.40 | 12.53 / 18.69 | 14.95 (15.83-14.95-11.82) / 18.87 |

Image-on-A alternation (A frames at their completion, B frames at their copy-in) 1981-1986 in every set. A repeat on the
final build (the knob's two states, 3 runs each): 720p 1987 / 144 of 299 / A 7.00 ms / true svc 7.40 / 11.30; 1440p 1987 /
144 / 7.00 / 7.11 / 10.82.

### 16.2 A pair of frames, every leg (debug runs, `tools/td_timeline.py`, frames 20-299; p50 per run, three runs)

| leg (us) | 720p 12 ms | 1440p 12 ms |
|---|---|---|
| B(k) kick -> A(k+1) kick | 622 / 646 / 626 | 2416 / 2198 / 2328 |
| A(k+1) kick -> A(k+1) true done (A's own work) | 7216 / 6924 / 7035 (p10-p90 5.8-9.9 ms) | 6760 / 6800 / 6783 |
| A(k+1) true done -> B(k) true done (A is early) | 3448 / 3768 / 3538 | 1568 / 1564 / 1541 |
| B(k) kick -> B(k) true done (B's render) | 11301 / 11288 / 11290 | 10786 / 10616 / 10722 |
| B(k) true done -> copy-out seen done | 149 / 141 / 136 | 980 / 812 / 916 |
| B(k) true done -> image on A (copy-out, host step, A's copy-in, wakes) | 601 / 627 / 596 | 2356 / 2157 / 2285 |
| A(k+1) true done -> seen by the present thread (the look) | 3946 / 4316 / 4072 | 3550 / 3366 / 3484 |
| A(k+1) seen -> B(k) image on A | -130 / -131 / -121 | -342 / -343 / -341 |
| B(k) image on A -> B(k) release | 0-1 | 0-3 |
| B(k) release -> A(k+1) release (the pacer's hold of A) | 5460 / 5458 / 5452 | 5201 / 5113 / 5194 |

One typical pair, 720p 12 ms, run 1, frames 201 (B) and 202 (A), in us from B(201)'s kick: B kick 0, B present call 50, A
kick 669, A present call 701, **A true done 6956**, B true done 11367, A seen done 11862 (the present thread, right after
B's copy-out was seen at 11563), B image on A 11974, B released 11975, A released 17457 (held 5.5 ms).

### 16.3 What the knob costs (default against `WDB_AFR_TRUE_DONE=1`, 3 runs each; fps from the application's frame times)

| set | default: fps / p50 / p95 / p99 / alt (runs) | knob on: fps / p50 / p95 / p99 / alt (runs) |
|---|---|---|
| 720p 12 ms | 176.3 / 5.75 / 6.25 / 11.57 / 161 (155-164-161) | 176.1 / 5.75 / 6.25 / 11.57 / 165 (165-176-165) |
| 1440p 12 ms | 185.2 / 5.50 / 6.25 / 11.00 / 168 (181-168-168) | 185.8 / 5.50 / 6.25 / 10.75 / 165 (172-159-165) |
| 720p 8 ms | 301.0 / 3.50 / 4.00 / 6.75 / 180 (180-389-149) | 300.7 / 3.50 / 4.00 / 6.75 / 160 (170-160-158) |
| 720p 20 ms | 106.9 / 9.50 / 10.25 / 18.75 / 165 (165-202-163) | 106.7 / 9.50 / 10.50 / 18.85 / 183 (183-203-172) |
| 720p 12 ms, first sweep | 176.3 / 5.75 / 6.25 / 11.71 / 161 (161-164-158) | 176.2 / 5.75 / 6.25 / 11.55 / 163 (185-163-154) |
| 1440p 12 ms, first sweep | 186.9 / 5.50 / 6.25 / 10.50 / 160 (166-153-160) | 185.8 / 5.50 / 6.25 / 11.00 / 165 (154-165-171) |
| 720p 12 ms, final build | 176.5 / 5.75 / 6.25 / 11.56 / 158 (158-151-160) | 176.3 / 5.75 / 6.25 / 11.60 / 160 (156-161-160) |
| 1440p 12 ms, final build | 183.2 / 5.50 / 6.25 / 11.00 / 149 (151-141-149) | 183.9 / 5.50 / 6.25 / 11.00 / 155 (155-153-158) |

No difference above the runs' spread in either direction (the 720p 8 ms default's 389 and the 20 ms 202 / 203 are single
runs). One empty submit per frame and two sleeping threads do not show.

### 16.4 `WDB_AFR_PT_POLL=always` against the default `start` (3 runs each, same sweep)

| set | start (default): fps / p95 / p99 / alt | always: fps / p95 / p99 / alt | pacer hr_svc_a start / always / true |
|---|---|---|---|
| 720p 12 ms | 176.3 / 6.25 / 11.57 / 161 | 175.9 / 6.75 / 11.58 / 166 | 8.56 / 8.84 / 7.42 |
| 1440p 12 ms | 185.2 / 6.25 / 11.00 / 168 | 185.5 / 6.25 / 10.75 / 162 | 6.32 / 8.44 / 6.99 |
| 720p 8 ms | 301.0 / 4.00 / 6.75 / 180 | 301.1 / 4.00 / 6.75 / 154 | 4.88 / 5.08 / 4.31 |
| 720p 20 ms | 106.9 / 10.25 / 18.75 / 165 | 106.8 / 10.50 / 18.75 / 185 | 12.02 / 14.04 / 12.50 |

With `always` the look lag of A drops from 3.9-4.3 ms to 1.2 ms (p50; p90 2.3 ms) and the A estimator gets 146 samples a
run instead of 1-3 (`exact_a` 76, `ub_a` 70), but each sample is a 1 ms poll's look, so `hr_svc_a` reads 12-21 per cent
above the true service; releases do not move (B(k) to A(k+1) release 5442 against 5460 us). Worse at 720p 12 and 20 ms on
alternation and p95, better at 1440p and 8 ms: not "no worse on every configuration", so not a default (AFR.md 19.4).

### 16.5 The answer

- **B(1): truly in pairs, the look is not the cause.** A's frame k+1 completes 3.4-3.8 ms (720p 12 ms) / 1.5-1.6 ms (1440p)
  before B's frame k on almost every pair (140-147 of 299 frames reordered), because the application starts A(k+1) 0.6 /
  2.2-2.4 ms after B(k) and A is the faster device (7.0-7.4 against 10.7-11.3 ms of service). Shown in frame order, the
  images are ready in pairs: true alternation 1981-1991 per mille. Not even, and not "together" either: A is early and waits
  for its predecessor. On the screen the pacer's hold of 5.1-5.5 ms after B(k) is what spaces them (on-screen alternation
  141-203 per run, one outlier run 389, as in sections 14-15).
- **B(2): A's 11.0 ms** (AFR_LAT render_a, present call to "done") = A's own work, 6.9-7.2 ms, + the present thread's late
  look, 3.9-4.3 ms (A's record is queued while the thread waits for B(k) and is looked at when that wait ends, 0.12-0.13 ms
  before B(k)'s image is on A). Not a wait behind B's copy-in (that runs on the own queue, after A's frame is complete), not
  the present call itself (0.03-0.04 ms after the kick). At 1440p: 6.7-6.8 ms + 3.4-3.6 ms.
- **C: `hr_svc_a`** measures the right interval but takes 1-3 samples a run, all from the first frames (exact samples need an
  unsignalled first look, and the late look's upper bound is above the estimate and ignored by design), so it reads the
  start-up frames: 5.8-9.4 ms against a true 7.0-7.6 ms. It does not reach the pacer: with fewer than 8 samples the interval
  is B's estimate alone, and B's is exact (11.3-11.4 against a true 11.30 ms). No defect for what the pacer needs; the figure
  misleads (documented in AFR.md 19.4). Feeding it (`WDB_AFR_PT_POLL=always`) biases it high and would let it into the
  interval: off.
- **D: no evident cheap improvement.** Even completions on this pair would need A's frame started about P/2 + 3.5 ms later
  than the application starts it: the phase offset of section 15, measured worse here. Nothing new is built.

**To re-measure on two equal RX 9070 XT cards** (TWO_CARD_DAY row 18): with `WDB_AFR_TRUE_DONE=1`, (1) whether A(k+1) still
completes before B(k) (`true reorder` near half the frames) or after it: with equal service the pair should complete
together or, with A also carrying the copy-ins and the present, A slightly later; (2) `true svc A/B` against each other
(equal cards: within a few per cent) and against `svc A/B` (the pacer's): B's should match; A's is the start-up figure
unless the device-time line shows otherwise; (3) whether `true alt` stays near 2000 while `scr alt` is low (the pacer
spacing real pairs) or drops (the devices drifting apart by themselves); (4) the time line of one debug run per set.

### 16.6 Re-measured on w8-svc (base 6a4eb5f: the handover split and `WDB_AFR_DEPSYNC=auto` by default), 2026-11-18

The same machine, pair, loads and run script as 16.1-16.5 (`srun.sh` / `sweep.sh`: `afr_gpuload`, 300 frames, IMMEDIATE,
window size given, `WDB_AFR_SCREEN=1`, each run under `flock ~/wdb-test/.gpu.lock`), layer and `wdb_smoke` built on the
machine from this branch (Release), private manifest. Two sweeps in the same ten minutes: (1) default, `WDB_AFR_TRUE_DONE=1`,
and at 720p / 1440p 12 ms also `WDB_AFR_TRUE_DONE=1 WDB_LOG_LEVEL=debug`; (2) default again, `WDB_AFR_PT_POLL=always`, and
`always` with the knob. 66 runs, every one rc=0 with `AFR_INIT state=on` on both devices and no `AFR_OFF` or
`MIRROR_B_DEGRADED`; every knob-on run `AFR_TDONE_INIT state=on` and `td_miss` 0. Files: scratchpad `tester/svc/` (`TABLES.md`,
`COMMANDS.txt`, `w8/out/<set>/{SMOOTH.md,TDSUM.md,setup.txt,runs/*/*/cmd.txt}`, `w8/out/timelines.txt`).

True completions (`WDB_AFR_TRUE_DONE=1`; medians of 3, per run in brackets):

| set | true alt | image-on-A alt | reordered / frames | A call->true done p50 / p99 (ms) | AFR_LAT render_a (ms) | true svc A / B (ms) | pacer hr_svc A (runs) / B (ms) | A estimator samples |
|---|---|---|---|---|---|---|---|---|
| 720p 12 ms | 1986 (1986-1986-1987) | 1982 | 144 (143-144-145) / 299 | 7.00 / 11.45 | 11.07 | 7.22 / 11.30 | 7.24 (7.24-7.58-6.03) / 11.34 | 2-2-1 |
| 1440p 12 ms | 1987 (1987-1986-1987) | 1980 | 146 (146-144-146) / 299 | 6.75 / 9.75 | 10.22 | 6.95 / 10.76 | 6.66 (6.85-6.54-6.66) / 10.89 | 2-1-2 |
| 720p 8 ms | 1989 (1989-1990-1989) | 1980 | 147 (147-147-146) / 299 | 4.25 / 7.75 | 6.39 | 4.23 / 6.59 | 4.65 (4.65-4.72-4.29) / 6.64 | 3-3-2 |
| 720p 20 ms | 1984 (1984-1982-1985) | 1987 | 143 (143-138-143) / 300 | 10.75 / 18.62 | 18.39 | 12.35 / 18.68 | 9.61 (9.54-15.88-9.61) / 18.77 | 1-5-1 |

What the knob costs (`SMOOTH.md`; fps / on-screen p50 / p95 / p99 in ms / on-screen alternation per mille, per run in
brackets):

| set | default, sweep 1 | knob on, sweep 1 | default, sweep 2 |
|---|---|---|---|
| 720p 12 ms | 176.2 / 5.75 / 6.25 / 11.75 / 166 (156-166-170) | 176.4 / 5.75 / 6.25 / 11.56 / 161 (161-161-164) | 176.0 / 5.75 / 6.25 / 11.55 / 159 (159-163-159) |
| 1440p 12 ms | 185.4 / 5.50 / 6.25 / 10.75 / 156 (153-156-157) | 184.8 / 5.50 / 6.25 / 11.00 / 160 (160-160-157) | 185.8 / 5.50 / 6.25 / 10.50 / 159 (153-164-159) |
| 720p 8 ms | 299.9 / 3.50 / 4.00 / 7.25 / 182 (182-223-177) | 300.9 / 3.50 / 4.00 / 6.75 / 167 (180-157-167) | 299.8 / 3.50 / 4.00 / 6.75 / 157 (174-157-137) |
| 720p 20 ms | 106.7 / 9.50 / 10.50 / 18.75 / 168 (255-163-168) | 106.8 / 9.50 / 10.50 / 18.75 / 174 (225-174-162) | 106.8 / 9.50 / 10.50 / 18.75 / 169 (166-171-169) |

The two default columns differ by as much as the knob does (1440p p99 10.50-11.00, 720p 8 ms alternation 157-182): no cost
shows.

A pair of frames, every leg (debug runs, `tools/td_timeline.py <wdb.log> 200 4`, legs over frames 20-299, p50 per run):

| leg (us) | 720p 12 ms | 1440p 12 ms |
|---|---|---|
| B(k) kick -> A(k+1) kick | 613 / 614 / 599 | 2511 / 2362 / 2252 |
| A(k+1) kick -> A(k+1) true done (A's own work) | 6932 / 6876 / 7028 (p10-p90 5.8-9.4 ms) | 6740 / 6772 / 6768 |
| A(k+1) true done -> B(k) true done (A is early) | 3737 / 3801 / 3698 | 1603 / 1630 / 1644 |
| B(k) kick -> B(k) true done (B's render) | 11291 / 11289 / 11287 | 10883 / 10726 / 10682 |
| B(k) true done -> B's record seen done (copy-out) | 136 / 136 / 133 | 1094 / 922 / 888 |
| B(k) true done -> image on A (copy-out, host step, A's copy-in, wakes) | 585 / 596 / 574 | 2470 / 2318 / 2218 |
| A(k+1) true done -> seen by the present thread (the look) | 4198 / 4278 / 4153 | 3678 / 3586 / 3498 |
| A(k+1) seen -> B(k) image on A | -115 / -129 / -114 | -342 / -343 / -342 |
| B(k) hold (image on A -> release) | 0-1 | 0-1 |
| B(k) release -> A(k+1) release (the pacer's hold of A: 5.42-5.43 / 5.13-5.24 ms) | 5448 / 5449 / 5438 | 5259 / 5174 / 5144 |

A typical pair, in us from B(k)'s kick. 720p 12 ms, run 3, frames 201 (B) and 202 (A): B kick 0, B present call 40, A kick
653, A present call 686, **A true done 7918** (A's work 7265), **B true done 11349**, B seen done 11558, A seen done 11959
(look lag 4041), B image on A 12085, B released 12086, A released 17546 (held 5438). 1440p 12 ms, run 3, frames 201 and
202: B kick 0, B call 57, A kick 2228, A call 2282, **A true done 9170** (A's work 6942), **B true done 10656**, B seen done
11549, A seen done 12522 (look lag 3352), B image on A 12868, B released 12880, A released 18025 (held 5129).

`WDB_AFR_PT_POLL=always` against the default (sweep 2, 3 runs each; fps / p95 / p99 / alternation; the pacer's `hr_svc_a`
and its samples, and the true service from the knob-on runs):

| set | default | always | hr_svc_a default / always / true (ms) | A samples default / always |
|---|---|---|---|---|
| 720p 12 ms | 176.0 / 6.25 / 11.55 / 159 | 176.3 / 6.25 / 11.57 / 153 | 7.36 / 8.32 / 7.21 | 2 / 143 |
| 1440p 12 ms | 185.8 / 6.25 / 10.50 / 159 | 185.1 / 6.25 / 10.50 / 161 | 6.67 / 8.11 / 6.86 | 2 / 137 |
| 720p 8 ms | 299.8 / 4.00 / 6.75 / 157 | 300.7 / 4.00 / 6.75 / 157 | 3.85 / 4.86 / 4.24 | 1 / 56 |
| 720p 20 ms | 106.8 / 10.50 / 18.75 / 169 | 106.8 / 10.25 / 18.75 / 166 | 12.20 / 12.91 / 12.36 | 2 / 147 |

`always` is worse at 1440p (alternation 161 against 159, 185.1 against 185.8 fps; both within the runs' spread) and equal or
better elsewhere: not no worse on every set, so it stays off. It feeds A's estimator, but 13-18 per cent high at 12 ms.

**The answer on w8-svc is that of 16.5.** (B) In frame order the frames truly complete in pairs: A(k+1) finishes 3.7-3.8
ms (720p) / 1.6 ms (1440p) before B(k), because A starts 0.6 / 2.3-2.5 ms after B and needs 6.7-7.0 ms against B's
10.7-11.3. A's 11.0 ms are its own work (6.9-7.0 ms) plus the present thread's late look (4.2-4.3 ms); no wait behind B's
copy-in. (C) `hr_svc_a` takes 0-6 start-up samples a run and does not reach the interval; B's estimate, which does, is
within 1.5 per cent of B's true service. No defect; documented (AFR.md 19.4). (D) Nothing cheap: even completions on this
pair would need A started about half a pair period plus 3.7 ms later than the application starts it, which is the phase
offset of section 15, measured worse there. No default changed.

## 17. Judder: animation error and start-to-screen latency (ruling 59, 2026-11-19, w9-judder)

**Question.** The pacer was judged by how evenly frames reach the screen. A game advances its world by the time between its frame
starts; if the starts come in pairs while the screen shows the frames evenly, it draws two nearly equal pictures and then a double
step: judder that no screen-interval figure sees. Ruling 59: measure it (AFR.md 19.5), re-measure the phase modes of ruling 51 with
it, and make the default the configuration with the lowest 95th-percentile animation error whose frame rate is within 2 per cent of
today's default and whose on-screen p99 interval is within 15 per cent, on every measured configuration.

**Setup.** Same machine and pair as sections 13-16 (RX 9070 XT 0000:03:00.0 as A, the Ryzen 7 9800X3D's integrated GPU
0000:74:00.0 as B, RADV / Mesa 26.2.4, KDE Plasma 6.7.5 Wayland through XWayland, chaos exec, `WDB_TEST_CHAOS_B_MAX_MB=1024`), the
layer and wdb_smoke built on the machine from branch w9-judder (Release), `wdb_smoke --scenario afr_gpuload`, exec=owner pattern ab,
`WDB_AFR_SCREEN=1`, the loads calibrated in sections 13-14 (720p 12 ms 9184/274, 1440p 12 ms 2589/59, 720p 8 ms 6210/158, 720p
20 ms 15655/456), three runs per cell, interleaved. Every AFR run's log has `AFR_INIT state=on` on both devices and no `AFR_OFF` or
`MIRROR_B_DEGRADED` (352 of 352 runs of the main sweep, 176 of 176 of the short one); every on-screen time is `src=present_wait`.
Commands: scratchpad `tester/judder/COMMANDS.txt`.

Configurations: `base_alone` (A renders every frame through the layer: `WDB_AFR_PATTERN=a`), `base_mirror` (`WDB_MODE=mirror
WDB_TEST_B_EXEC=record_only`: A renders and presents every frame), `afr_default` (no knob), `afr_pace-off` (`WDB_AFR_PACE=off`),
`afr_phase-half` (`WDB_AFR_PHASE=half`, shift), `afr_phase-half_space` (`WDB_AFR_PHASE=half WDB_AFR_PHASE_MODE=space`: start
spacing), `afr_phase-half_space_pacer` (the same spaced by the pacer's interval, `WDB_TEST_AFR_PHASE_SPACE_REF=pacer`),
`afr_phase-half_space_present` (the space hold at the return of the application's present, `WDB_TEST_AFR_PHASE_SITE=present`),
`afr_pol-image_d3` (the image policy at depth 3, ruling 35: `WDB_AFR_PACE_POLICY=image WDB_AFR_DEPTH=3`; it still runs).

### 17.1 Run length: the pacer's warm-up

The first sweep ran 300 frames per run, as sections 13-16. Its animation error p95 at the defaults was 3.25-9.0 ms (817-978 per
mille of the interval) on all four IMMEDIATE sets. The debug time lines show where: the first 15-20 frames of every run, before the
pacer is warm, are shown in pairs (screen steps of 0 and 11.5 ms against start steps of 0.1-11.5 ms), and 6 per cent of 300 frames
is more than the 5 per cent a p95 leaves out. The main sweep therefore ran 1200 frames per run (warm-up about 1.5 per cent). It
also changes the on-screen figures of the default: `scr alt` 100-113 per mille and p99 4.0-10.5 ms at 1200 frames against 146-169
and 6.75-19.0 ms at 300 (the 300-frame figures of sections 13-16 carry the same warm-up). The 300-frame tables are in the scratchpad
(`tester/judder/data/JSUM-300.md`); the comparisons below use the 1200-frame sweep.

### 17.2 Results (1200 frames per run; median and the three runs in brackets)

Columns: fps (the application's frames per second), `scr alt` / p95 / p99 (on screen, AFR_SCREEN), `start alt` (alternation of the
start intervals, start = the previous present's return), `anim` p50 / p95 (|animation error| in us, and p95 in per mille of the
mean interval), `anim(acq)` (the same error with the frame's first acquire return as the start), `lat A` / `lat B` (start to screen
per device, p50, ms). `invalid` = runs with alternate frames off (none).

**1280x720, 12 ms, IMMEDIATE** (`L-p720-12-imm`)

| config | fps | scr alt | scr p95 ms | scr p99 ms | start alt | anim p50 us | anim p95 us | anim p95 pm | anim(acq) p50 us | anim(acq) p95 us | lat A p50 ms | lat B p50 ms | invalid |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| base_alone | 171.1 (170.6/171.1/171.1) | 30 (30/27/31) | 6.25 (6.25/6.25/6.25) | 6.25 (6.25/6.25/6.25) | 33 (33/30/34) | 150 (150/100/150) | 350 (350/350/400) | 59 (59/59/68) | 50 (100/50/50) | 350 (350/350/350) | 17.50 (17.50/17.50/17.50) | - | 0 |
| base_mirror | 170.4 (170.4/170.2/171.1) | 27 (27/30/27) | 6.25 (6.25/6.25/6.25) | 6.25 (6.25/6.50/6.25) | 30 (30/31/29) | 100 (100/100/100) | 350 (300/350/350) | 59 (51/59/59) | 50 (50/50/50) | 350 (350/400/350) | 17.75 (17.75/17.75/17.50) | - | 0 |
| afr_default | 175.4 (175.6/175.4/174.9) | 105 (106/105/105) | 6.25 (6.25/6.25/6.25) | 6.75 (6.75/6.75/6.75) | 115 (119/114/115) | 500 (500/500/550) | 950 (950/950/950) | 166 (166/166/166) | 5000 (5050/5000/5000) | 5500 (5500/5500/5500) | 17.25 (17.25/17.25/17.25) | 17.75 (17.75/17.75/17.75) | 0 |
| afr_pace-off | 175.6 (175.7/175.6/174.7) | 1994 (1994/1994/1994) | 11.75 (11.75/11.75/11.75) | 12.25 (12.25/12.25/12.14) | 1969 (1969/1970/1969) | 11300 (11300/11300/11400) | 11550 (11550/11550/11750) | 2028 (2028/2027/2053) | 350 (350/350/400) | 750 (700/750/850) | 11.75 (11.75/11.75/11.75) | 23.00 (23.00/23.00/23.25) | 0 |
| afr_phase-half | 137.1 (137.1/136.6/137.3) | 454 (454/457/451) | 12.75 (12.75/12.75/12.75) | 13.25 (13.25/13.25/13.25) | 1041 (1041/1043/1028) | 5150 (5150/5250/5150) | 7050 (7050/7050/7100) | 966 (966/962/974) | 5600 (5600/5600/5600) | 7450 (7450/7450/7450) | 18.25 (18.25/18.25/18.25) | 23.75 (23.75/24.00/23.75) | 0 |
| afr_phase-half_space | 174.9 (175.5/174.9/174.7) | 203 (203/207/193) | 7.75 (7.75/8.25/7.75) | 8.50 (8.50/8.50/8.50) | 206 (206/208/198) | 1000 (1000/1000/950) | 2750 (2750/2750/2750) | 480 (482/480/480) | 150 (200/150/150) | 2100 (2100/2150/2050) | 17.00 (17.00/17.00/17.00) | 18.00 (18.00/18.00/18.00) | 0 |
| afr_phase-half_space_pacer | 174.6 (175.8/174.6/174.6) | 192 (196/187/192) | 7.75 (7.75/7.75/7.75) | 8.50 (8.50/8.50/8.50) | 196 (196/193/197) | 950 (950/900/1000) | 2700 (2650/2700/2700) | 471 (465/471/471) | 150 (250/150/150) | 2000 (2000/2050/1950) | 17.00 (17.00/17.00/17.00) | 18.00 (18.00/18.00/18.00) | 0 |
| afr_pol-image_d3 | 174.8 (175.1/174.8/174.8) | 140 (153/136/140) | 6.75 (7.25/6.75/6.75) | 8.25 (8.50/8.25/8.25) | 1820 (1791/1826/1820) | 5250 (5250/5300/5250) | 6350 (6450/6350/6350) | 1110 (1129/1109/1110) | 5650 (5650/5650/5650) | 6600 (6800/6300/6600) | 18.00 (18.00/18.00/18.00) | 23.25 (23.25/23.25/23.25) | 0 |
| afr_phase-half_space_present | 174.9 (175.3/174.8/174.9) | 103 (101/104/103) | 6.25 (6.25/6.25/6.25) | 6.75 (6.75/6.75/6.75) | 113 (111/114/113) | 550 (500/550/550) | 1050 (950/1100/1050) | 183 (166/192/183) | 5000 (5050/5000/5000) | 5500 (5500/5500/5500) | 17.25 (17.25/17.25/17.25) | 17.75 (17.75/17.75/17.75) | 0 |

**2560x1440, 12 ms, IMMEDIATE** (`L-p1440-12-imm`)

| config | fps | scr alt | scr p95 ms | scr p99 ms | start alt | anim p50 us | anim p95 us | anim p95 pm | anim(acq) p50 us | anim(acq) p95 us | lat A p50 ms | lat B p50 ms | invalid |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| base_alone | 154.1 (154.0/154.1/154.1) | 24 (24/24/25) | 7.00 (6.75/7.00/7.00) | 7.00 (6.91/7.00/7.00) | 28 (28/28/28) | 100 (100/100/100) | 400 (350/400/400) | 61 (53/61/61) | 50 (50/50/50) | 350 (350/350/350) | 19.50 (19.50/19.50/19.50) | - | 0 |
| base_mirror | 153.8 (154.0/153.8/153.5) | 26 (26/25/26) | 7.00 (7.00/6.75/7.00) | 7.00 (7.00/7.00/7.00) | 28 (28/28/29) | 100 (100/100/100) | 400 (400/350/400) | 61 (61/53/61) | 50 (50/50/50) | 350 (350/300/350) | 19.50 (19.50/19.50/19.50) | - | 0 |
| afr_default | 184.8 (186.6/184.8/182.6) | 102 (102/115/94) | 6.25 (6.25/6.25/6.25) | 6.25 (6.25/6.25/6.25) | 113 (113/113/114) | 350 (400/350/300) | 900 (900/900/900) | 166 (167/166/164) | 3800 (3850/3800/3800) | 4150 (4150/4200/4000) | 16.50 (16.25/16.50/16.75) | 17.00 (16.75/17.00/17.00) | 0 |
| afr_pace-off | 184.5 (185.1/184.5/182.3) | 1992 (1993/1992/1992) | 11.25 (11.25/11.25/11.25) | 11.25 (11.25/11.25/11.75) | 1959 (1961/1959/1959) | 10800 (10650/10800/10900) | 11000 (11000/10900/11050) | 2014 (2036/2011/2014) | 1500 (1350/1500/1600) | 1700 (1700/1650/1750) | 11.25 (11.25/11.25/11.25) | 22.00 (22.00/22.00/22.25) | 0 |
| afr_phase-half | 165.2 (159.2/165.2/169.5) | 343 (394/343/324) | 11.25 (11.75/11.25/11.00) | 12.75 (12.75/12.75/12.75) | 580 (730/580/505) | 2300 (3250/2300/1800) | 6800 (6950/6800/6750) | 1123 (1106/1123/1144) | 3450 (4100/3450/3100) | 6400 (6500/6400/6100) | 16.50 (16.50/16.50/16.50) | 19.25 (21.00/19.25/18.50) | 0 |
| afr_phase-half_space | 184.7 (185.4/184.1/184.7) | 126 (134/124/126) | 6.25 (6.25/6.25/6.25) | 7.75 (7.75/7.75/7.25) | 137 (137/137/133) | 400 (450/350/400) | 1600 (1750/1600/1450) | 294 (324/294/267) | 250 (250/250/250) | 1250 (1200/1250/1250) | 16.50 (16.25/16.50/16.50) | 16.75 (16.75/17.00/16.75) | 0 |
| afr_phase-half_space_pacer | 185.2 (186.4/181.9/185.2) | 141 (141/125/142) | 6.25 (6.25/6.75/6.25) | 7.75 (7.50/7.75/7.75) | 141 (142/134/141) | 500 (500/400/500) | 1600 (1500/1600/1850) | 291 (279/291/342) | 250 (150/250/250) | 1250 (1250/900/1250) | 16.25 (16.25/16.75/16.25) | 16.75 (16.75/17.25/16.75) | 0 |
| afr_pol-image_d3 | 184.4 (183.6/185.4/184.4) | 91 (87/91/97) | 6.25 (6.25/6.25/6.25) | 6.75 (6.75/6.75/6.75) | 1189 (1172/1205/1189) | 3150 (3100/3150/3150) | 4050 (3950/4050/4050) | 746 (725/751/746) | 4450 (4350/4500/4450) | 4950 (4950/4950/4950) | 19.00 (19.00/18.75/19.00) | 22.00 (22.25/22.00/22.00) | 0 |
| afr_phase-half_space_present | 183.7 (183.7/183.4/186.6) | 104 (105/104/104) | 6.25 (6.25/6.25/6.25) | 6.25 (6.25/6.25/6.25) | 113 (113/113/114) | 350 (350/350/400) | 900 (950/900/900) | 167 (174/165/167) | 3800 (3800/3800/3800) | 4100 (4050/4100/4150) | 16.50 (16.50/16.50/16.25) | 17.00 (17.00/17.00/16.75) | 0 |

**1280x720, 8 ms, IMMEDIATE** (`L-p720-8-imm`)

| config | fps | scr alt | scr p95 ms | scr p99 ms | start alt | anim p50 us | anim p95 us | anim p95 pm | anim(acq) p50 us | anim(acq) p95 us | lat A p50 ms | lat B p50 ms | invalid |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| base_alone | 250.8 (250.8/251.3/250.3) | 46 (45/46/50) | 4.25 (4.25/4.25/4.50) | 4.50 (4.50/4.50/4.50) | 50 (47/50/51) | 50 (50/50/50) | 350 (350/350/350) | 87 (87/87/87) | 150 (150/150/200) | 400 (400/400/400) | 12.00 (12.00/12.00/12.00) | - | 0 |
| base_mirror | 251.4 (251.4/251.5/249.8) | 41 (41/39/49) | 4.25 (4.25/4.25/4.50) | 4.50 (4.50/4.50/4.50) | 43 (43/42/50) | 50 (50/50/50) | 350 (350/350/350) | 87 (87/88/87) | 50 (50/50/150) | 350 (350/350/450) | 12.00 (12.00/12.00/12.00) | - | 0 |
| afr_default | 300.3 (300.8/300.3/300.1) | 100 (100/97/100) | 4.00 (4.00/4.00/4.00) | 4.00 (4.25/4.00/4.00) | 114 (114/113/114) | 150 (150/150/150) | 700 (700/700/700) | 210 (210/210/210) | 2950 (2950/2950/2950) | 3050 (3050/3050/3050) | 10.25 (10.25/10.25/10.25) | 10.50 (10.50/10.50/10.50) | 0 |
| afr_pace-off | 300.2 (300.2/300.2/300.2) | 1990 (1989/1990/1991) | 7.00 (7.00/7.00/6.75) | 7.25 (7.25/7.25/7.25) | 1947 (1948/1946/1947) | 6550 (6550/6550/6550) | 6700 (6700/6700/6700) | 2011 (2011/2011/2011) | 300 (300/300/300) | 500 (500/500/500) | 7.00 (7.00/7.00/7.00) | 13.50 (13.50/13.50/13.50) | 0 |
| afr_phase-half | 296.6 (295.6/296.6/297.4) | 205 (199/213/205) | 5.00 (5.00/5.00/5.00) | 5.75 (6.25/5.75/5.00) | 191 (192/191/185) | 450 (400/450/450) | 1750 (1750/1750/1750) | 519 (517/519/520) | 950 (1000/950/950) | 2950 (2950/2950/2950) | 10.25 (10.25/10.25/10.25) | 10.50 (10.50/10.50/10.50) | 0 |
| afr_phase-half_space | 297.4 (296.5/297.4/299.4) | 140 (151/140/127) | 4.50 (4.50/4.50/4.00) | 5.00 (5.00/5.00/4.50) | 137 (145/137/119) | 200 (300/200/100) | 1200 (1250/1200/1200) | 359 (370/356/359) | 150 (150/150/150) | 900 (900/900/700) | 10.25 (10.25/10.25/10.25) | 10.50 (10.50/10.50/10.50) | 0 |
| afr_phase-half_space_pacer | 299.5 (298.9/299.5/299.7) | 133 (155/133/117) | 4.00 (4.50/4.00/4.00) | 5.00 (6.00/5.00/4.50) | 116 (126/116/114) | 100 (150/100/100) | 1200 (1250/1200/1200) | 359 (373/359/359) | 150 (150/150/150) | 700 (850/700/700) | 10.25 (10.25/10.25/10.25) | 10.50 (10.50/10.25/10.50) | 0 |
| afr_pol-image_d3 | 299.0 (299.1/299.0/299.0) | 171 (150/177/171) | 4.50 (4.00/4.50/4.50) | 5.00 (5.00/5.00/5.00) | 1715 (1773/1715/1700) | 3000 (3100/3000/2950) | 3750 (3700/3950/3750) | 1121 (1106/1180/1121) | 3150 (3150/3150/3150) | 4250 (4250/4250/4250) | 10.75 (10.75/10.75/10.75) | 13.75 (13.75/13.75/13.75) | 0 |
| afr_phase-half_space_present | 300.2 (300.1/300.7/300.2) | 104 (118/98/104) | 4.00 (4.00/4.00/4.00) | 4.00 (4.75/4.00/4.00) | 114 (116/114/114) | 150 (150/150/150) | 700 (750/700/700) | 210 (225/210/210) | 2950 (2950/2950/2950) | 3050 (3050/3050/3050) | 10.25 (10.25/10.25/10.25) | 10.50 (10.50/10.50/10.50) | 0 |

**1280x720, 20 ms, IMMEDIATE** (`L-p720-20-imm`)

| config | fps | scr alt | scr p95 ms | scr p99 ms | start alt | anim p50 us | anim p95 us | anim p95 pm | anim(acq) p50 us | anim(acq) p95 us | lat A p50 ms | lat B p50 ms | invalid |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| base_alone | 100.3 (100.3/100.3/100.3) | 20 (18/24/20) | 10.25 (10.25/10.25/10.25) | 10.50 (10.50/10.50/10.50) | 22 (21/23/22) | 150 (100/150/150) | 450 (400/450/450) | 45 (40/45/45) | 150 (150/150/150) | 400 (400/400/400) | 30.00 (30.00/30.00/30.00) | - | 0 |
| base_mirror | 100.2 (100.3/100.2/100.2) | 25 (23/26/25) | 10.25 (10.25/10.25/10.50) | 10.50 (10.50/10.50/10.50) | 23 (23/21/24) | 150 (150/150/150) | 450 (450/450/500) | 45 (45/45/50) | 150 (150/150/150) | 400 (400/400/450) | 30.00 (30.00/30.00/30.00) | - | 0 |
| afr_default | 106.0 (106.2/105.9/106.0) | 113 (141/113/111) | 10.50 (10.50/10.50/10.25) | 10.50 (16.75/10.50/10.50) | 118 (117/119/118) | 900 (900/900/900) | 1450 (1500/1450/1450) | 153 (159/153/153) | 8500 (8450/8500/8500) | 9050 (9100/9050/9050) | 28.25 (28.25/28.25/28.25) | 29.25 (29.00/29.25/29.25) | 0 |
| afr_pace-off | 106.0 (106.0/106.1/105.9) | 1995 (1995/1995/1995) | 19.50 (19.42/19.50/19.50) | 19.50 (19.42/19.50/19.50) | 1978 (1978/1978/1978) | 18700 (18700/18700/18700) | 19150 (19150/19150/19150) | 2029 (2029/2030/2028) | 350 (350/350/350) | 850 (850/850/850) | 19.25 (19.25/19.25/19.25) | 38.00 (38.00/38.00/38.00) | 0 |
| afr_phase-half | 84.6 (84.6/84.8/84.6) | 429 (428/429/432) | 20.00 (20.00/20.00/20.00) | 20.00 (20.00/20.00/20.00) | 1072 (1072/1072/1072) | 8750 (8750/8750/8800) | 10400 (10400/10400/10400) | 879 (879/881/879) | 8950 (8950/8950/8950) | 11050 (11050/11050/11050) | 29.25 (29.25/29.25/29.25) | 38.50 (38.50/38.25/38.50) | 0 |
| afr_phase-half_space | 106.0 (106.0/106.3/106.0) | 330 (336/327/330) | 14.00 (14.00/13.75/14.00) | 14.50 (16.75/14.50/14.50) | 329 (324/330/329) | 2900 (2900/2900/2900) | 4850 (4950/4800/4850) | 514 (524/510/514) | 500 (500/500/500) | 3900 (3950/3900/3900) | 28.25 (28.50/28.25/28.25) | 29.00 (29.00/29.00/29.25) | 0 |
| afr_phase-half_space_pacer | 106.2 (106.3/106.2/105.9) | 323 (322/323/333) | 13.75 (13.75/13.75/14.00) | 14.50 (14.50/14.25/14.50) | 323 (322/323/333) | 2900 (2900/2900/2950) | 4850 (4800/4850/4900) | 515 (510/515/518) | 500 (500/500/500) | 3900 (3900/3900/4000) | 28.25 (28.00/28.25/28.25) | 29.00 (29.00/29.00/29.25) | 0 |
| afr_pol-image_d3 | 105.8 (105.8/105.8/105.7) | 107 (107/103/113) | 10.50 (10.50/10.50/11.25) | 14.00 (14.50/14.00/14.00) | 1878 (1878/1886/1870) | 9150 (9150/9150/9150) | 10300 (10200/10300/10300) | 1088 (1079/1090/1088) | 9150 (9150/9150/9150) | 10350 (10350/10350/10500) | 29.00 (29.00/29.00/29.00) | 38.25 (38.25/38.25/38.25) | 0 |
| afr_phase-half_space_present | 105.9 (105.9/106.0/105.8) | 110 (108/110/113) | 10.50 (10.25/10.50/10.50) | 10.50 (10.50/10.50/10.50) | 118 (118/118/118) | 900 (900/900/900) | 1450 (1450/1450/1450) | 153 (153/153/153) | 8500 (8500/8500/8500) | 9050 (9050/9050/9050) | 28.25 (28.25/28.25/28.25) | 29.25 (29.25/29.25/29.25) | 0 |

**1280x720, 12 ms, FIFO** (`L-p720-12-fifo`)

| config | fps | scr alt | scr p95 ms | scr p99 ms | start alt | anim p50 us | anim p95 us | anim p95 pm | anim(acq) p50 us | anim(acq) p95 us | lat A p50 ms | lat B p50 ms | invalid |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| base_alone | 75.2 (75.2/75.2/75.2) | 47 (35/48/47) | 14.25 (14.25/14.25/14.25) | 14.50 (14.50/14.50/14.50) | 48 (37/50/48) | 400 (300/450/400) | 1350 (1150/1400/1350) | 101 (86/104/101) | 350 (250/350/400) | 1250 (1050/1250/1250) | 93.25 (93.25/93.25/93.25) | - | 0 |
| base_mirror | 75.1 (75.1/75.1/75.1) | 44 (44/42/44) | 14.25 (14.25/14.25/14.25) | 14.50 (14.75/14.50/14.50) | 44 (44/43/45) | 350 (350/350/350) | 1250 (1250/1150/1300) | 93 (93/86/97) | 350 (350/350/350) | 1200 (1200/1200/1300) | 66.75 (66.75/66.75/66.75) | - | 0 |
| afr_default | 75.3 (75.3/75.2/75.3) | 42 (43/35/42) | 14.25 (14.25/14.25/14.25) | 14.50 (14.50/14.50/14.50) | 42 (43/37/42) | 350 (400/250/350) | 1100 (1100/1050/1100) | 82 (82/78/82) | 350 (350/300/350) | 1100 (1150/1050/1100) | 93.25 (93.25/93.25/93.25) | 93.25 (93.25/93.25/93.25) | 0 |
| afr_pace-off | 75.3 (75.2/75.3/75.3) | 42 (43/42/37) | 14.25 (14.25/14.25/14.00) | 14.25 (14.50/14.25/14.25) | 43 (43/45/40) | 400 (400/400/350) | 1100 (1100/1200/1050) | 82 (82/89/78) | 300 (350/300/300) | 1100 (1150/1100/1050) | 93.25 (93.25/93.25/93.50) | 93.00 (93.00/93.00/93.25) | 0 |
| afr_phase-half | 75.2 (75.2/75.3/75.2) | 39 (39/39/39) | 14.25 (14.25/14.25/14.00) | 14.50 (14.50/14.50/14.25) | 40 (40/42/40) | 350 (350/350/350) | 1150 (1150/1150/1100) | 86 (86/86/82) | 350 (350/350/300) | 1050 (1050/1100/1050) | 93.25 (93.25/93.25/93.50) | 93.25 (93.25/93.25/93.25) | 0 |
| afr_phase-half_space | 75.2 (75.2/75.2/75.2) | 40 (40/39/40) | 14.25 (14.00/14.25/14.25) | 14.50 (14.50/14.50/14.25) | 40 (40/40/41) | 350 (350/350/350) | 1100 (1100/1150/1100) | 82 (82/86/82) | 300 (300/300/350) | 1100 (1100/1150/1050) | 93.25 (93.25/93.25/93.25) | 93.25 (93.25/93.25/93.25) | 0 |
| afr_phase-half_space_pacer | 75.3 (75.3/75.3/75.3) | 39 (39/36/39) | 14.25 (14.25/14.25/14.00) | 14.50 (14.50/14.50/14.25) | 41 (43/37/41) | 350 (350/300/350) | 1100 (1100/1050/1100) | 82 (82/78/82) | 300 (350/300/300) | 1050 (1200/1050/1050) | 93.25 (93.25/93.25/93.25) | 93.25 (93.25/93.25/93.25) | 0 |
| afr_pol-image_d3 | 75.3 (75.3/75.3/75.3) | 43 (43/41/44) | 14.25 (14.25/14.25/14.25) | 14.50 (14.50/14.50/14.50) | 45 (45/45/45) | 350 (350/350/350) | 1150 (1150/1150/1150) | 86 (86/86/86) | 400 (400/400/400) | 1250 (1250/1200/1250) | 108.27 (108.27/108.55/108.01) | 108.34 (109.14/108.34/108.09) | 0 |
| afr_phase-half_space_present | 75.2 (75.1/75.2/75.2) | 39 (37/40/39) | 14.25 (14.25/14.00/14.25) | 14.50 (14.50/14.25/14.50) | 39 (39/38/40) | 300 (300/350/300) | 1100 (1100/1050/1150) | 82 (82/78/86) | 300 (300/300/300) | 1100 (1100/1050/1200) | 93.25 (93.25/93.50/93.25) | 93.25 (93.25/93.25/93.25) | 0 |

**2560x1440, 12 ms, FIFO** (`L-p1440-12-fifo`)

| config | fps | scr alt | scr p95 ms | scr p99 ms | start alt | anim p50 us | anim p95 us | anim p95 pm | anim(acq) p50 us | anim(acq) p95 us | lat A p50 ms | lat B p50 ms | invalid |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| base_alone | 75.2 (75.3/75.1/75.2) | 41 (39/44/41) | 14.25 (14.25/14.25/14.25) | 14.50 (14.50/14.50/14.50) | 43 (40/46/43) | 350 (300/400/350) | 1200 (1200/1300/1200) | 89 (89/97/89) | 300 (300/350/300) | 1250 (1200/1350/1250) | 93.25 (93.25/93.25/93.25) | - | 0 |
| base_mirror | 75.1 (75.1/75.1/75.1) | 42 (42/41/45) | 14.25 (14.25/14.25/14.25) | 14.50 (14.50/14.50/14.50) | 43 (43/43/46) | 350 (350/250/350) | 1200 (1200/1200/1100) | 89 (89/89/82) | 350 (350/350/400) | 1250 (1200/1300/1250) | 66.75 (66.75/66.75/66.75) | - | 0 |
| afr_default | 75.2 (75.2/75.2/75.2) | 40 (42/38/40) | 14.25 (14.25/14.25/14.25) | 14.50 (14.50/14.75/14.50) | 43 (43/41/43) | 350 (350/300/350) | 1250 (1300/1250/1250) | 93 (97/93/93) | 250 (300/250/250) | 1200 (1200/1200/1150) | 93.25 (93.25/93.25/93.25) | 93.25 (93.25/93.25/93.25) | 0 |
| afr_pace-off | 75.2 (75.2/75.2/75.3) | 40 (40/39/42) | 14.25 (14.25/14.25/14.25) | 14.50 (14.50/14.50/14.50) | 42 (42/41/44) | 350 (350/350/400) | 1150 (1150/1150/1250) | 86 (86/86/93) | 300 (300/300/250) | 1100 (1100/1100/1150) | 93.25 (93.25/93.25/93.25) | 93.25 (93.25/93.25/93.25) | 0 |
| afr_phase-half | 75.2 (75.2/75.2/75.2) | 38 (42/38/38) | 14.25 (14.25/14.25/14.25) | 14.50 (14.50/14.50/14.75) | 42 (44/41/42) | 300 (400/300/300) | 1200 (1200/1250/1200) | 89 (89/93/89) | 300 (300/300/300) | 1150 (1100/1150/1200) | 93.25 (93.50/93.25/93.25) | 93.25 (93.25/93.25/93.25) | 0 |
| afr_phase-half_space | 75.2 (75.2/75.2/74.9) | 42 (40/42/54) | 14.25 (14.25/14.25/14.25) | 14.50 (14.50/14.50/15.00) | 44 (43/44/56) | 400 (400/350/400) | 1200 (1200/1200/1400) | 89 (89/89/104) | 350 (350/350/300) | 1250 (1150/1250/1450) | 93.25 (93.25/93.25/93.50) | 93.25 (93.25/93.25/93.25) | 0 |
| afr_phase-half_space_pacer | 75.2 (75.2/75.2/75.2) | 41 (41/39/42) | 14.25 (14.25/14.25/14.25) | 14.50 (14.50/14.50/14.50) | 43 (43/41/45) | 350 (350/350/300) | 1200 (1200/1200/1250) | 89 (89/89/93) | 350 (350/300/350) | 1250 (1250/1050/1300) | 93.25 (93.25/93.25/93.25) | 93.25 (93.25/93.25/93.25) | 0 |
| afr_pol-image_d3 | 75.3 (75.3/75.3/75.3) | 39 (38/39/43) | 14.25 (14.25/14.25/14.25) | 14.50 (14.45/14.50/14.50) | 43 (40/43/46) | 350 (350/350/350) | 1200 (1150/1200/1300) | 89 (86/89/97) | 350 (350/350/400) | 1150 (1150/1150/1300) | 107.64 (107.47/107.64/108.27) | 107.76 (107.46/107.76/108.15) | 0 |
| afr_phase-half_space_present | 75.2 (75.2/75.2/75.2) | 42 (40/43/42) | 14.25 (14.25/14.25/14.25) | 14.50 (14.50/14.50/14.50) | 45 (42/45/45) | 400 (400/400/350) | 1300 (1200/1300/1300) | 97 (89/97/97) | 300 (350/300/300) | 1200 (1100/1200/1250) | 93.25 (93.25/93.25/93.25) | 93.25 (93.25/93.25/93.25) | 0 |

**1280x720, 8 ms, FIFO** (`L-p720-8-fifo`)

| config | fps | scr alt | scr p95 ms | scr p99 ms | start alt | anim p50 us | anim p95 us | anim p95 pm | anim(acq) p50 us | anim(acq) p95 us | lat A p50 ms | lat B p50 ms | invalid |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| base_alone | 75.3 (75.3/75.3/75.2) | 41 (41/45/39) | 14.25 (14.25/14.25/14.25) | 14.50 (14.50/14.50/14.75) | 45 (45/47/41) | 400 (400/450/350) | 1350 (1450/1350/1250) | 101 (108/101/93) | 350 (350/400/250) | 1200 (1200/1300/1200) | 93.25 (93.25/93.25/93.25) | - | 0 |
| base_mirror | 75.2 (75.2/75.2/75.2) | 38 (37/38/49) | 14.25 (14.25/14.25/14.25) | 14.50 (14.50/14.50/14.50) | 40 (39/40/51) | 250 (300/250/250) | 1150 (1150/1000/1250) | 86 (86/74/93) | 350 (250/350/450) | 1250 (1250/1150/1550) | 66.75 (66.75/66.75/66.75) | - | 0 |
| afr_default | 75.3 (75.3/75.3/75.3) | 43 (45/38/43) | 14.25 (14.50/14.00/14.25) | 14.50 (14.75/14.50/14.50) | 46 (48/42/46) | 350 (400/350/350) | 1250 (1450/1250/1250) | 93 (108/93/93) | 350 (350/300/400) | 1300 (1350/1250/1300) | 93.25 (93.25/93.25/93.25) | 93.25 (93.25/93.25/93.25) | 0 |
| afr_pace-off | 75.3 (75.3/75.3/75.3) | 43 (46/43/40) | 14.25 (14.25/14.25/14.25) | 14.50 (14.50/14.50/14.75) | 47 (50/47/44) | 400 (400/400/350) | 1250 (1250/1200/1300) | 93 (93/89/97) | 400 (400/400/350) | 1300 (1300/1250/1300) | 93.25 (93.25/93.25/93.25) | 93.25 (93.25/93.25/93.25) | 0 |
| afr_phase-half | 75.3 (75.3/75.3/75.3) | 40 (38/40/43) | 14.25 (14.25/14.25/14.25) | 14.50 (14.50/14.50/14.50) | 43 (42/43/46) | 350 (350/350/400) | 1150 (1100/1300/1150) | 86 (82/97/86) | 350 (350/350/400) | 1200 (1150/1200/1250) | 93.25 (93.25/93.25/93.25) | 93.25 (93.25/93.25/93.25) | 0 |
| afr_phase-half_space | 75.3 (75.3/75.3/75.3) | 41 (41/46/40) | 14.25 (14.25/14.25/14.25) | 14.50 (14.50/14.75/14.50) | 45 (45/49/43) | 350 (350/400/350) | 1250 (1250/1400/1200) | 93 (93/104/89) | 350 (350/400/350) | 1250 (1250/1300/1150) | 93.25 (93.25/93.25/93.25) | 93.25 (93.25/93.25/93.25) | 0 |
| afr_phase-half_space_pacer | 75.3 (75.3/75.3/75.3) | 46 (46/48/39) | 14.25 (14.25/14.25/14.25) | 14.50 (14.50/14.75/14.50) | 49 (49/52/43) | 400 (400/450/350) | 1300 (1300/1350/1200) | 97 (97/101/89) | 400 (400/400/350) | 1350 (1350/1350/1200) | 93.25 (93.25/93.25/93.25) | 93.25 (93.25/93.25/93.25) | 0 |
| afr_pol-image_d3 | 75.3 (75.3/75.3/75.4) | 44 (44/45/41) | 14.25 (14.25/14.25/14.25) | 14.50 (14.50/14.50/14.50) | 46 (46/49/45) | 400 (450/400/350) | 1250 (1250/1500/1250) | 93 (93/112/93) | 400 (450/400/400) | 1250 (1250/1500/1250) | 108.51 (109.34/108.51/108.01) | 108.43 (108.00/108.73/108.43) | 0 |
| afr_phase-half_space_present | 75.3 (75.3/75.3/75.3) | 40 (41/39/40) | 14.25 (14.25/14.25/14.25) | 14.50 (14.50/14.50/14.50) | 44 (45/42/44) | 400 (400/350/400) | 1200 (1300/1200/1200) | 89 (97/89/89) | 350 (350/350/350) | 1150 (1150/1150/1300) | 93.25 (93.25/93.25/93.25) | 93.25 (93.25/93.25/93.25) | 0 |

**1280x720, 20 ms, FIFO** (`L-p720-20-fifo`)

| config | fps | scr alt | scr p95 ms | scr p99 ms | start alt | anim p50 us | anim p95 us | anim p95 pm | anim(acq) p50 us | anim(acq) p95 us | lat A p50 ms | lat B p50 ms | invalid |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| base_alone | 75.2 (75.2/75.2/75.2) | 43 (43/36/46) | 14.50 (14.50/14.25/14.50) | 14.50 (14.50/14.50/14.50) | 45 (45/35/48) | 400 (400/250/400) | 1450 (1450/1400/1550) | 108 (108/104/116) | 400 (400/250/400) | 1450 (1450/1350/1550) | 93.25 (93.25/93.25/93.25) | - | 0 |
| base_mirror | 75.0 (75.0/75.0/75.0) | 44 (44/40/45) | 14.50 (14.50/14.25/14.50) | 14.75 (14.75/14.50/14.75) | 45 (47/42/45) | 200 (200/100/200) | 1250 (1400/1050/1250) | 93 (104/78/93) | 300 (300/300/350) | 1550 (1600/1550/1500) | 66.75 (66.75/66.75/66.75) | - | 0 |
| afr_default | 75.2 (75.2/75.2/75.3) | 37 (33/39/37) | 14.25 (14.25/14.25/14.25) | 14.50 (14.50/14.75/14.50) | 107 (107/107/112) | 750 (750/700/750) | 2250 (2200/2250/2300) | 168 (164/168/172) | 700 (700/700/700) | 2050 (1950/2050/2050) | 92.50 (92.50/92.50/92.50) | 92.25 (92.00/92.25/92.25) | 0 |
| afr_pace-off | 75.2 (75.2/75.2/75.2) | 33 (29/43/33) | 14.25 (14.25/14.25/14.25) | 14.50 (14.50/14.75/14.50) | 110 (107/112/110) | 750 (700/750/750) | 2200 (1950/2250/2200) | 164 (146/168/164) | 700 (650/700/700) | 1950 (1850/2000/1950) | 92.50 (92.50/92.50/92.50) | 92.25 (92.25/92.25/92.25) | 0 |
| afr_phase-half | 75.2 (75.2/75.2/75.3) | 31 (31/31/36) | 14.25 (14.25/14.25/14.25) | 14.50 (14.50/14.50/14.50) | 107 (103/107/109) | 700 (700/700/700) | 2150 (2100/2250/2150) | 161 (157/168/161) | 650 (650/650/650) | 1900 (1850/1900/1950) | 92.50 (92.50/92.50/92.50) | 92.25 (92.25/92.25/92.25) | 0 |
| afr_phase-half_space | 75.3 (75.3/75.3/75.3) | 37 (39/37/36) | 14.25 (14.25/14.25/14.25) | 14.75 (14.50/14.75/14.75) | 113 (116/113/112) | 750 (750/750/700) | 2300 (2300/2300/2150) | 172 (172/172/161) | 700 (750/700/700) | 2050 (2050/2100/1900) | 92.50 (92.50/92.50/92.50) | 92.25 (92.25/92.25/92.25) | 0 |
| afr_phase-half_space_pacer | 74.8 (74.8/75.2/74.6) | 57 (65/43/57) | 14.25 (14.50/14.25/14.25) | 15.00 (15.50/14.75/15.00) | 128 (134/114/128) | 800 (850/800/800) | 2700 (3100/2600/2700) | 200 (231/194/200) | 750 (800/700/750) | 2200 (2750/2200/2200) | 92.75 (92.75/92.50/92.75) | 92.25 (92.25/92.25/92.25) | 0 |
| afr_pol-image_d3 | 75.3 (75.3/75.3/75.3) | 43 (43/43/32) | 14.50 (14.50/14.50/14.25) | 14.75 (14.50/14.75/14.75) | 113 (112/116/113) | 750 (700/750/750) | 2150 (2200/2150/2000) | 161 (164/161/149) | 750 (750/850/700) | 2300 (2300/2350/2050) | 108.26 (108.16/108.47/108.26) | 107.94 (107.94/108.40/107.87) | 0 |
| afr_phase-half_space_present | 75.2 (75.1/75.2/75.3) | 36 (40/34/36) | 14.25 (14.50/14.25/14.25) | 14.75 (14.75/14.75/14.75) | 108 (107/111/108) | 800 (800/800/700) | 2100 (2150/2100/2100) | 157 (160/157/157) | 750 (750/750/700) | 1950 (1950/2000/1950) | 92.50 (92.50/92.50/92.50) | 92.25 (92.25/92.25/92.25) | 0 |
### 17.3 Three start times, one pair of frames

The DEBUG line `AFR_SCREEN_FRAME` carries, per frame, the present return that started it, its first acquire return and its first
submit (`tools/judder_frames.py`). 720p 12 ms, 600 frames, run 1 of 2:

| configuration | start = present return: anim p50/p95 us, lat A/B p50 ms | start = first acquire | start = first submit |
|---|---|---|---|
| default | 522 / 973, 17.09 / 17.59 | 4789 / 5206, 17.07 / 12.29 | 4831 / 5221, 17.05 / 12.23 |
| space | 1007 / 2773, 16.76 / 17.74 | 316 / 2113, 13.60 / 13.54 | 342 / 2106, 13.55 / 13.49 |
| space, pacer's interval | 1015 / 2842, 16.76 / 17.74 | 375 / 2146, 13.57 / 13.53 | 382 / 2133, 13.54 / 13.48 |
| space at the present return | 528 / 1008, 17.09 / 17.58 | 4803 / 5205, 17.07 / 12.27 | 4846 / 5223, 17.06 / 12.22 |

A frame pair at the defaults, in us from frame 300's start (the present return of frame 299): frame 300 (A) start 0, acquire 15,
submit 28, screen 17377; frame 301 (B) start 5462, acquire 10751, submit 10868, screen 23006; frame 302 (A) start 11404, acquire
11417, submit 11427, screen 28507. The present returns are even (5.4-5.9 ms apart). Each B frame then waits 5.3 ms in the
application's own frame-in-flight fence wait (wdb_smoke waits for the fence of the frame two back, B's previous frame, before it
acquires), so B's acquire and first submit come 0.1-0.5 ms before A's next: in pairs. A's frames block in the present instead (the
depth bound). The time from present return to screen is the same for both devices (17.1 / 17.6 ms); the time from first submit to
screen is not (17.1 / 12.2 ms).

### 17.4 What the table says

- **At the defaults against one card (start = the present's return, the ruling's measure).** p95 0.70-1.45 ms (153-210 per mille)
  against 0.35-0.45 ms (42-87 per mille) for A alone through the layer or mirror, on the four IMMEDIATE sets; p50 0.15-0.9 ms
  against 0.05-0.15 ms. The two devices' latencies differ by 0.25-1.0 ms (p50 17.25 / 17.75 ms at 720p 12 ms), and that alternates
  frame by frame. Under FIFO the default equals one card (p95 1.1-1.25 ms against 1.15-1.35 ms; 2.25 against 1.25-1.45 ms at 20 ms,
  where B's 20 ms frame is longer than the 13.3 ms refresh).
- **For an application that reads its clock after its own frame-in-flight wait or its acquire, the defaults judder by half the pair
  period**: anim(acq) p50 2.95 ms (8 ms), 5.0 ms (720p 12), 3.8 ms (1440p 12), 8.5 ms (20 ms), against 0.05-0.15 ms on one card.
  That is the pairing the true-completion study (section 16) showed: B's frame and A's next start together. The figure the ruling
  ranks does not see it, because on this application the present returns are even and the pairing happens after them.
- **Start spacing** (`space`, either reference) removes most of that: anim(acq) p50 0.15-0.5 ms, p95 0.7-3.9 ms. It costs the
  ruling's measure: anim p95 1.2-4.85 ms against the default's 0.7-1.45 (its holds in the acquire move the next present return), and
  on-screen p99 +24 to +38 per cent (8.5 against 6.75 ms at 720p 12, 14.5 against 10.5 at 20 ms). Spacing by the pacer's interval
  instead of the measured period changes nothing measurable (within one 50 us bucket at the medians, the same p99).
- **The space hold at the present's return** held nothing (`phase_holds=0` on a 600-frame debug run): the present returns are already
  as far apart as the hold would make them, and the pairing comes from the B frame's own fence wait after the return. Its figures
  equal the default's within the runs' spread.
- **`half` (shift)** costs 1.2-21.8 per cent of the frame rate and raises the present-return judder
  on every IMMEDIATE set (anim p95 1.75-10.4 ms). **Pacer off**: the screen shows pairs
  (anim p95 6.7-19.2 ms) while the starts are even by the acquire (anim(acq) 0.3-1.5 ms): the opposite case. **The image policy at
  depth 3**: start alternation 1189-1878 and anim p95 3.75-10.3 ms.
- **FIFO** (the 74.9 Hz output the window lands on): anim p95 within 0.15 ms of the default in every configuration except start spacing by the
  pacer's interval at 20 ms (2.7 against 2.25 ms); on-screen
  alternation 31-57, start-to-screen latency 92-93 ms (mirror 67 ms, image policy at depth 3 108 ms).

### 17.5 Rule (c) and the answer

Rule (c), applied per set to the medians: a configuration qualifies when its frame rate is within 2 per cent below the default's and
its on-screen p99 within 15 per cent above it, on every set; among those the lowest anim p95 wins.
- `afr_pace-off`: p99 +80 to +86 per cent on the IMMEDIATE sets: out. `afr_phase-half`: frame rate -1.2 to -21.8 per cent: out.
  `afr_phase-half_space` and `_pacer`: p99 +24 to +38 per cent on the IMMEDIATE sets: out. `afr_pol-image_d3`: p99 +22 per cent at
  720p 12 ms, +25 at 8 ms and +33 at 20 ms: out.
- `afr_phase-half_space_present` qualifies, but its anim p95 is the default's or above on six of eight sets (1050 against 950 us at
  720p 12; 900 / 700 / 1450 equal at the other IMMEDIATE sets; FIFO 1100 / 1300 / 1200 / 2100 against 1100 / 1250 / 1250 / 2250, all
  within one or two 50 us buckets of the runs' spread) and it held nothing: it is the default with a no-op.
- **The default stays** (pace auto, release policy, depth 2, own queue, `WDB_AFR_PHASE=off`). Ruling 51's outcome for `space` holds
  under the new measure too, on this pair, by the ruling's figure. What the table adds: by the acquire-based figure `space` is the
  best configuration by a factor of 15-33 at p50, and that is what an application that samples its clock after its frame-in-flight
  wait would see. The ruling's figure was chosen as the start, so the rule's answer stands; the day decides on two equal cards.

**What this predicts for two equal cards.** On this pair A's frame takes 6.9 ms and B's 11.3 ms (section 16). B, the slower card,
sets the period, and A's frame can start as soon as the application is free, so the application's thread blocks in B's fence wait and
B's and A's frame starts come in pairs after even present returns. With two equal cards each device's frame takes the whole pair
period: the application blocks in each device's previous-frame fence wait in turn, the starts by the acquire should alternate less,
and start spacing has less to correct. What the pair predicts: (1) the present-return judder of the default will be small (it is
0.7-1.45 ms p95 here, against 0.35-0.45 for one card); (2) whether the acquire-based judder at the defaults is half a period on equal
cards is not predicted by this pair (its cause here is the unequal frame times plus the application's fence wait), so it must be
read from `anim_acq_*` on the day; (3) start spacing's cost to the on-screen p99 (+24 to +38 per cent here) may be smaller when both
devices take equal time (section 15.4's reason). Confidence: high for the instrument and for this pair's ranking (three runs per
cell, spreads of one or two buckets); low for the equal-card prediction, which has no measurement behind it.
