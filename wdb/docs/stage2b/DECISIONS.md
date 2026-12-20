# Stage 2b: rulings on the specs (2026-11-17)

The lead designer's rulings after reading the seven package specs (`P*.md`), their objections to `ARCH.md` and the
critiques (`P*.critique.md`). Order of authority for a builder: this file, then the critique of the package, then the
package spec, then `ARCH.md`. Where two documents disagree and this file is silent, the later one in that list loses.

## Accepted objections (ARCH.md is amended by these)

1. **F13 / A-only waits (P1 O1).** Only waits that depend on B are bounded and end in a D1 degrade. Waits that depend
   on A alone (the application holding an A queue in `vkQueueWaitIdle`, A's own present blocking on the compositor, A
   copy-in fences) are not capped, as invariant 8 already says for application waits; they log one WARN per limit.
2. **A dropped frame is always presented stale (P1 O2).** No "only if it would deadlock" test.
3. **The A-side consume is a forward submit (P1 O3):** it waits for the application's present semaphores and signals a
   layer semaphore that the later copy-in (or the deferred present of an A-owned frame) waits for. A plain wait-only
   submit orders nothing.
4. **Deferred present depth defaults (P1 O4):** `WDB_AFR_DEPTH` default 2 under `exec=owner`, 0 under `exec=both` (so
   the oracle behaves as Stage 2a unless a bench asks for depth 2 with verify). F14 is read as: mirror mode, and afr
   `exec=both` with every Stage 2b knob at its default, keep Stage 2a's pixels, routing and existing counters.
5. **Queue debug-label commands become hand-written (P1 O5)** so that they take the queue mutexes.
6. **Swapchain external sync (P1 O6):** a per-swapchain mutex and a polling acquire while records are queued.
7. **`vkDeviceWaitIdle` holds every A queue mutex (P1 O7).**
8. **The device-destroy drain runs before the HUD's teardown (P1 O8)**, through an early hook in `entry.cpp`.
9. **The lavapipe blocking-submit hazard is bounded by a watchdog (P1 O9)** plus the timed B queue lock.
10. **`VK_EXT_queue_family_foreign` is enabled in afr mode only (P2 O1).** Mirror mode's device creation is unchanged.
11. **Transport memory is the cached host-visible type (P2 O4)** (RADV type 5), not write-combined.
12. **Invariants 9 and 12 get written exceptions (P2 O3, O5):** the device-creation self-test may submit on A and B
    (no application thread can reach the queues yet); layer-owned transport slots are not "shared host memory" in the
    sense of invariant 12.
13. **Legacy render passes are replayed empty in the xfer variant (P3, P6 O3):** `vkCmdBeginRenderPass*` /
    `vkCmdNextSubpass*` / `vkCmdEndRenderPass*` go into the xfer variant with no draws between, so the implicit
    initial / subpass / final layout transitions happen on the device that skips the frame. Dynamic rendering scopes
    stay out (they transition nothing).
14. **Debug labels go into the xfer variant (P3).**
15. **Transfers whose destination is a readback buffer (`kFlagHostRead`) stay out of the xfer variant (P3, P4).**
16. **Recon model (P5):** write origin is tracked (render / replicated), long-lived caches read for many frames are
    reported as their own class, `uav` and `unknown` are separate buckets, position in the frame is a command ordinal
    and is labelled as such, frames in flight is an upper bound from the application's own waits, buffer figures are
    labelled a lower bound. The go / no-go rests on images plus the audit.
17. **Audit compares every candidate image, not only those claimed current (P6 O1).**
18. **Dependency transfers are ordered by a host-signalled timeline semaphore on the reader (P6 O2)**, not a CPU wait
    in the reader's submit. Timeline semaphores are enabled on both devices in afr mode when the application did not.
19. **Transfer and audit usage flags (P6 O4)** are added to candidate images at `vkCreateImage` and identically in the
    device-level requirement queries, only under the P6 knobs.
20. **Pacer (P7):** inline A-owned frames are recorded, never held; the interval uses B's service time until A has
    samples; a 100 ms cap on the interval.
21. **The two-device software ICD is a go (P7):** one lavapipe library, two instances.

## The query conflict between P3 and P4 (ruling)

P3 wants query commands in the xfer variant; P4 (interface I3) and ARCH D4 want none. Ruling:

- The xfer variant **does** contain `vkCmdResetQueryPool`, and `vkCmdBeginQuery*` / `vkCmdEndQuery*` as empty pairs
  (emitted outside any render scope, in the order recorded), for the query types P4 covers. The device that skips a
  frame therefore always holds a valid, available, meaningless result for every query, and can never hang in a later
  `vkCmdCopyQueryPoolResults(WAIT)` or begin an un-reset query.
- P4's per-query "which device ran the real work" tracking decides which device answers `vkGetQueryPoolResults`. It
  takes the device from the command buffers routed with the **full** variant only; an xfer-variant execution never
  becomes the owner of a query.
- `vkCmdCopyQueryPoolResults` is routed with the full variant like any render-class command; it is **not** in the xfer
  variant. When its destination is a readback buffer, P4's delivery brings the owner's bytes to A.
- Timestamps and events stay `kCbBoth` (ARCH D5) and are counted by reason.
- P4's "probation" and "fill" machinery is kept only where this ruling does not already make the case impossible; the
  P4 builder states in the report which parts became unnecessary and removes them.
P3 is built first; P4 is built on top of it.

## Build order

- **Wave 1** (parallel lanes): P1 present thread and A-queue mutex; P3 xfer variant; P2 transport as a standalone
  module with its self-test and unit tests (the port of `afr_present.cpp` onto it is done at integration, after P1);
  P7 pacer header with its unit tests and the two-device ICD; P5 pure parts (logic header, tracker, report writer,
  `log2summary`, unit tests on synthetic events: no codegen, no hooks yet); the test-application fixes from the first
  real run (the window size) and a full-size handover scenario.
- **Integration 1:** merge, port the handover onto the transport, wire the pacer, every bench green, review, fix.
- **Wave 2:** P4 results; P5 hooks (codegen directive and call sites, on top of P3); kit steps for the new work and
  the measure-only run on a real game.
- **Integration 2**, then a kit for the one-card machine.
- **Wave 3:** P6 dependency synchronisation and audit; the meat3 sensors for the new statistics; documentation.

Shared files and who owns them in wave 1: `sync.cpp` present functions and locking: P1; `sync.cpp` command-buffer
selection (`build_submit*`, `b_cb_for`): P3; `codegen/*` and `src/generated/*`: P3 (P1 adds only its `hw` lines for the
debug-label commands and tells the integrator); `afr_present*.cpp`: P1; `cmdbuf.cpp`, `runtime.h`: P3; `topology.*`,
`xfer*`: P2; `state.h`, `afr.h`, `afr.cpp`, `config.cpp`, `log.cpp`, `CMakeLists.txt`: touched by several lanes, small
additive edits only, each lane lists them for the integrator.

# Stage 2b rulings, addendum 1 (2026-11-17 night, from the pacing study and the latency lane)

Sources: branch `on-pace-sim`
(`wdb/docs/stage2b/background/pacing-study.md`, every number a model output) and branch `on-latency-gate`
(`wdb/docs/stage2b/P8-latency.integration.md`).

## 22. The handover and the deferred present get their own queue on A (new package P9)

The study's structural finding: with the copy-in and the real present on the game's graphics queue, a frame rendered
on B can only become visible after all the work the game has already submitted to A for later frames (one in-order
queue). Frames then reach the display in pairs, the median frame age rises (model: about 12 ms at 144 frames per
second and three frames in flight), and no release policy can pace them. This is the same head-of-line problem the
research report warned about, now quantified.

Ruling: when device A has a queue family other than the one the application presents on that supports transfer and
presentation to the surface (on RADV: family 1, compute + transfer, four queues), the layer creates one queue of that
family for itself at device creation, makes the swapchain's images usable from it (the layer already edits the
swapchain create info: `VK_SHARING_MODE_CONCURRENT` with both families when the application asked for exclusive), and
issues the copy-in and the real present of deferred frames on that queue. `WDB_AFR_PRESENT_QUEUE=auto|app|own`
(default auto: own when available, else the application's queue as today). The A-queue mutex rules (D1) apply to the
layer's own queue as well; the HUD draws on whichever queue presents.

What must be established on real hardware before this is trusted (a kit step, runnable on one card): which queue
families of the RX 9070 XT report presentation support for the surface; that a present from the compute family works
on the KDE Wayland session; and a timing test: with a long backlog on the graphics queue, how long a copy and a
present on the compute queue take to complete. lavapipe has one family with one queue, so the own-queue path cannot
run in the benches: it needs unit tests with fake devices for the selection and the create-info edits, and the real
machine for everything else. Until the kit has confirmed it, `auto` behaves as `app` unless
`WDB_AFR_PRESENT_QUEUE=own` is set by the kit step.

## 23. Order in the present thread

Copy-in before the pacer's hold, with "ready" taken from the copy-in's fence, **only** when the present runs on the
layer's own queue (22). On the application's queue the order stays as the P1 spec has it (pace, then copy-in, then
present): the study shows the other order is worse there.

## 24. Pacer defects and constants

The pacer header's owner fixes defects D1-D5 listed in the pacing study (D1: the pacer never leaves warm-up when A is
the slower card). Constants: `alpha_pm` 950 with `ema_shift` 2; `gpu_bound_pm` stays 1100. Model evidence only; the
two-card run re-examines them.

## 25. Latency accounting and the frame-start gate (package P8)

- Frame-age accounting (`afr_latency.h`, the `AFR_LAT` line) is wired in with the present thread; the present thread
  polls the fences of queued records about once a millisecond so that time spent queued behind an earlier frame is
  measured, not guessed.
- The gate (`afr_gate.h`, `WDB_AFR_LATENCY=off|low|ultra`, default off) ships with its `present` site as an explicit
  opt-in (`WDB_AFR_LATENCY_SITE=present`) because it is only right for engines that start each frame on the thread
  that presents. The site that vkd3d-proton games need (delaying the frame-latency wait) depends on the recon being
  able to identify the frame-end semaphore; it is built after the recon hooks land. Until then the gate acts on no
  D3D12 game, and the documentation says so.
- The pacer may hold a gated frame (the lane's variant H): no change to the pacer's interface.
- The gate's own "saved" statistic is an estimate and is labelled as one; the measured figures are the frame-age
  percentiles with the gate off and on.

# Stage 2b rulings, addendum 2 (2026-11-18, before wave 2)

From the overnight lanes: the DXVK bench (`background/dxvk-on-wdb.md`), the sanitizer and validation bench
(`background/sanitizer-findings.md`), the record-cost benchmark (`background/record-cost.md`), the vkd3d-proton bench
(`background/vkd3d-on-wdb.md`), the present probe (`background/present-probe.md`) and wave 1's integration report.

## 26. A first real game on one card: D3D11 through DXVK on Proton 10.0

DXVK up to 2.6.x (Proton 10.0) does not enable `bufferDeviceAddress`, so on one card the layer chooses `b_exec=full`
by itself and alternate-frame rendering really runs (shown on dxvk-native over lavapipe; unproven under Proton on
RADV). DXVK 2.7 and later (Proton 11, Experimental) require the feature and cannot. The one-card kit therefore gets a
manual step: a 64-bit D3D11 game, forced to Proton 10.0, first with `WDB_AFR_EXEC=both WDB_AFR_VERIFY=1`, then
`exec=owner`. The two defects the bench reproduced are fixed by the xfer variant (wave 1) and by ruling 27.

## 27. CPU-written cached memory reaches B (new package P10)

Memory whose type has `HOST_CACHED` is "readback" class: the application maps A's real memory and B's copy is private
and never receives what the CPU writes. D3D11 STAGING resources live there, and a game that uploads textures through
STAGING plus a copy gives B stale texels. Ruling: **source-range synchronisation at submit**, not a shadow.

- While A's half of a transfer command is recorded, a source buffer that is `kFlagHostRead` adds its byte ranges
  (from the command's regions; whole bound range when there are too many) to a per-command-buffer list. Transfer
  commands with a buffer source: `vkCmdCopyBuffer*`, `vkCmdCopyBufferToImage*`.
- At submit, before B's half is submitted (and whichever variant B runs, full or xfer), the layer copies each listed
  range from A's mapping to B's mapping of the same allocation (B's mapping of readback-class allocations is created
  by the results package P4; P10 reuses it; flush when B's type is not coherent). The copy happens inside the
  application's submit call, after `mem_pre_submit`, under the same ordering rules.
- It applies whenever B executes work (mirror `b_exec=full` and afr), so mirror mode's B becomes right for these
  uploads too; with a record-only B nothing is copied.
- Draws that read vertex or constant data directly from cached memory are not covered (DXVK does not do it; the
  recon reports such bindings so a title that does is visible).
- Counters: ranges and bytes copied per second, and command buffers whose list overflowed.
P10 is built by the same lane as P4, after P4, because both own the readback-memory code.

## 28. A failed handover never presents an image A did not put in the present layout

Found by the validation layer: when a handover fails under `exec=owner`, A's swapchain image was never transitioned
by A (A skipped the frame) and is presented in `UNDEFINED`. Wave 1's deferred path presents a stale image correctly;
the depth-0 path and the "B could not run the frame" path must do the same: a layer command buffer on A transitions
the image to `PRESENT_SRC_KHR` (contents undefined, which is what "one bad frame" already means) before the present.

## 29. Validation at depth 2

Wave 1's integrator saw `MissingAcquireWait` and `SYNC-HAZARD-WRITE-AFTER-PRESENT` from the validation layer with the
deferred present at depth 2. They are not classified. The present lane must classify each as a false positive of the
layer's position (the validation layer sits above the present thread's real present) or a real ordering defect, by
tracing the semaphore chain acquire -> application submit -> forward submit -> copy-in -> present, and fix or document
it with the evidence; the afr bench then runs a validation step at depth 2 with the documented exceptions only.

## 30. Record-path cost

From the benchmark (arm64 figures; the target is x86_64): the shared drop counters and the command-buffer map's hit
counter are written by every recording thread and cost hundreds of nanoseconds per command at eight threads; `b_gate`
is not inlined by GCC. Ruling: per-thread drop counters folded into the totals at `vkEndCommandBuffer` and at the
statistics tick; the map's hit counter made per-thread or removed from the hot path; `b_gate`'s fast test inlined.
Statistics must report the same totals as before. The benchmark is re-run before and after, on arm64 and (under
emulation, for the ratio only) x86_64.

## 31. Order of work in wave 2

Lanes (parallel worktrees, then one integration): (A) P4 results wired in, then P10 in the same lane; (B) P5 recon
hooks and call sites; (C) present lane: P9 own queue (ruling 22), ruling 23's order, pacer defects and constants
(ruling 24), latency accounting with fence polling (ruling 25), rulings 28 and 29; (D) record-path cost (ruling 30);
(E) kit and runbooks: the present probe step, the full-size handover step, deferred depth and transport steps, the
isolation steps for a D3D12 game on one card (`WDB_TEST_ISOLATE=got`), the D3D11 / Proton 10.0 game step (ruling 26),
the measure-only run (`WDB_AFR_REPORT=1`), and `kit_report.py` wired into `--finish`; (F) meat3: sensors and tab
fields for the new statistics and knobs. Wave 3: P6 wired in (needs B), the frame-start gate's token site (needs B).

# Stage 2b rulings, addendum 3 (2026-11-18, after the first runs on an NVIDIA RTX 5080)

Sources: the three kit runs on the owner's RTX 5080 (driver 615.78.08, one card as both devices), the hardware debug
lanes (`nv-dbg-xfer`, `nv-dbg-pace`), the first Direct3D runs through Proton's DXVK and vkd3d-proton on that card
(`background/dxvk-on-wdb.md`, `background/vkd3d-on-wdb.md`), the validation follow-up
(`background/sanitizer-findings.md` section 7), the pacing study's section 12 and the two-card pre-mortem.

## 32. The layer never asks a driver to place memory at an address it knows to be occupied

On NVIDIA's proprietary driver two devices of one process share one GPU address space (shown by experiment: a replay
of A's live address on B is refused, a replay after A's block is freed or in another process succeeds). Natively the
refusal is `VK_ERROR_OUT_OF_DEVICE_MEMORY` plus a kernel line; under Wine the driver segfaults, which crashed every
Direct3D program at device creation. Ruling: when A and B are the same physical device and the driver is NVIDIA's
proprietary one, the address-replay probe is not run and the verdict is "shared" by driver rule
(`vm_basis=driver_rule`). Other same-device pairs keep the probe (RADV answers
`VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS` cleanly). `alloc_paired` treats an out-of-memory answer to a replayed
allocation on NVIDIA as "replay refused". `WDB_TEST_REPLAY_PROBE=force|skip` overrides for experiments.

## 33. A forced unwind passes through the layer

Wine ends threads with `pthread_exit` while they are inside layer calls; glibc's forced unwind met the layer's
`noexcept` entry guards and the process aborted at exit. Ruling: no layer entry point, generated or hand-written, may
stop a forced unwind: it is rethrown before any catch-all and no `noexcept` frame sits between a blocking driver call
and the entry. Locks held across a blocking driver call are released by the unwind.

## 34. The own present queue is a per-driver matter; `auto` stays `app`

The present probe on the RTX 5080: a second queue family can present, but a copy on it waits for the graphics queue's
whole backlog (61.5 ms behind a 61.1 ms backlog). Ruling 22's premise fails on NVIDIA. `WDB_AFR_PRESENT_QUEUE=auto`
continues to mean `app` everywhere until a driver is shown to schedule the second queue ahead of the backlog; RADV is
decided by the same probe on the reference machine (and, if needed, by a queue created with a higher global priority).

## 35. On-screen cadence: the pacer's target is the completed image, not the release

Measured: with releases evened (alternation about 80-110 per mille) the completed images still arrive in pairs (about
1350), because B's copy-in waits behind A's next frame on a serialised queue. The model's remedy is the "image" policy
(`WDB_AFR_PACE_POLICY=image`: copy-in before the hold, B released when its image is complete, A held to the midpoint
of B's image interval) at deferred depth 3, for about 6 ms of extra age on A's frames and 0-4 per cent of frame rate;
at depth 2 it costs 25-45 per cent and is not to be used. One card cannot confirm or refute it. The default stays
`release` / depth 2 until a pair of physically separate devices has been measured (the mismatched pair of ruling 36
first, the two RX 9070 XT cards second). True on-screen times are to be measured with present ids
(`VK_KHR_present_wait` or `VK_EXT_present_timing`), not with fence polling.

## 36. A mismatched pair executes, as a test mode only ("chaos exec")

Decisions H1-H13 of the lead's brief, as corrected by the specification `docs/CHAOS_EXEC.md` (C1-C8): cross-driver
selection of B, the intersection of extensions, features and limits shown to the application, a memory-type map with
merged requirements, a queue map, B failure always degrading, tolerant verification, a memory cap on B. Nothing
changes outside `caps.hetero`. Purpose: run topology TwoCard on real hardware (an RTX 5080 with the CPU's integrated
GPU; an RX 9070 XT with the same) before two identical cards exist.

## 37. Dependency synchronisation: first cut as built, then automatic

The first cut (profile-driven, copy at every change of owner, waited on the CPU inside the present) stands as the
correctness baseline. Next, in this order: transfer only what was written since the other device's copy was made
current; automatic selection from the dependency recon (`WDB_AFR_DEPSYNC=auto`), which writes the equivalent profile
at exit; the audit (`WDB_AFR_AUDIT=<n>`); only then the overlapped, GPU-waited version of the integration note.

## 38. Device A by default is the discrete card

Without `WDB_GPU_A`: the only discrete GPU the application's instance lists; among several, the boot display device
if it is one of them, else the first by address with a warning; with none, the boot display device.

## 39. Measurements exclude diagnostics; the kit times at the default log level

The debug pixel scan and the verify compare are excluded from every handover time the layer reports, and the kit's
timed steps run at the default log level without verification, with verification as a separate untimed step.
Handover percentiles from the log2 histogram are bucket edges and are never turned into a transfer speed: speeds come
from `AFR_XFER_BENCH` or per-frame totals.

## 40. Validation exceptions are tied to a version and to a trace

`SYNC-HAZARD-WRITE-AFTER-PRESENT` and `MissingAcquireWait` under the deferred present are defects of the validation
layer at 1.4.309, fixed upstream. They are allowed in the benches only when the run's own call trace proves every
present and swapchain-image write ordered after its acquire. The exception list is emptied when the bench image's
validation layer contains the upstream fixes.

# Stage 2b rulings, addendum 4 (2026-11-18, after the first Direct3D 12 runs and the mismatched pair)

## 41. Automatic dependency synchronisation must not depend on seeing reads

The dependency recon cannot see reads made through descriptors when the application indexes a large descriptor array
in the shader (vkd3d-proton does this for every Direct3D 12 game; the recon's own line says `blind=descriptor_reads`).
A temporal history that is written as a render target in one frame and only sampled in the next is then never seen
being read, and `WDB_AFR_DEPSYNC=auto` would not select it: device B's frames would be wrong in exactly the games the
feature exists for. Ruling: when the recon reports that it is blind to descriptor reads in a process, automatic
selection switches to a conservative rule that needs no read to be seen: at a change of frame owner, an image written
during the outgoing owner's frame is synchronised UNLESS the learning window showed that every later frame's first
visible access to it is a full overwrite (a clear, a load operation that discards, a whole-image copy into it). An
image that some later frame leaves untouched, or first touches by anything other than a full overwrite, is treated as
read. The cost is transfers that were not needed (an image written every other frame and never read); the audit
(`WDB_AFR_AUDIT`) measures whether the choice was right in either direction, and the frozen profile lines written at
exit let a user trim it. The rule is reported in `AFR_DEP_INIT` / `AFR_DEP_AUTO` (`rule=reads|conservative`).

## 42. Address replay across drivers is tried once, on a mismatched pair only, with RADV as device B

Direct3D 12 needs device B's buffers at device A's addresses. On a mismatched pair with separate address spaces the
layer may try it behind a test knob (`WDB_TEST_XREPLAY=probe`, off by default): only when the pair is a test-mode
pair, the topology is TwoCard, both devices report the capture / replay feature, and device B is RADV (it refuses
cleanly); device B is given device A's device address for the block; the probe runs once per process and compares
both of B's addresses with A's exactly. Any refusal, then or later, is today's fallback (B records only). The probe
never runs with NVIDIA's driver as device B.

## 43. Images that are only presented are not synchronised by the conservative rule

Under the conservative rule (41) vkd3d-proton's own back buffers (ordinary images that it copies to the real swapchain
image at present) look like "written, then untouched in the next frame" and would be selected: one full-resolution
image per change of owner for nothing. Ruling: an image whose contents were copied or blitted into a presentation
image in the frame that wrote it is a "presented image"; the conservative rule does not select it unless a later frame
is SEEN reading it. The risk (a game that samples its previous back buffer through a descriptor under a sequential flip
model) is accepted and is what the audit exists to catch; `WDB_AFR_DEPSYNC_PRESENTED=sync` forces the old behaviour.

## 44. The conservative rule is the default of automatic selection, on every device

The recon never sees a read made through a descriptor, in any binding form (its own line has always said
`blind=descriptor_reads`): not only bindless arrays (vkd3d-proton) but also the small per-draw sets DXVK and native
engines use. A history that is rendered in one frame and only sampled in the next is invisible to `rule=reads`
everywhere; the three original test scenes passed only because each also reads its history in a visible way (a blit,
a blend that loads). Ruling: `WDB_AFR_DEPSYNC=auto` uses the conservative rule (41) from the first frame on every
device, together with what the recon does see; "blind" is no longer a condition. `rule=reads` remains as a test knob
only. The cost is over-selection, bounded by ruling 43 (presented images), by the learning window (images always
overwritten first are dropped) and measured per game by the measure-only run.

## 45. Smoothness on two separate devices: what was measured, and the direction

Measured on a real pair (RTX 5080 as A on NVIDIA's driver, an integrated GPU as B, per-device load calibrated to equal
frame times; 4 sweeps x 12 configurations x 3 runs, true on-screen timing): alternate frames nearly double the frame
rate (about 1.95 x mirror) but reach the screen IN PAIRS in every configuration (on-screen alternation 1330-1987 per
mille). The "image" policy at depth 3 (ruling 35's candidate) is REFUTED on this pair: it evens the releases and not
the screen, and adds 8-22 ms of age to A's frames. Mechanism: B's frame k is ready just after A's frame k+1 was
kicked; everything the layer then submits on A (copy-in, and on this driver apparently the present too) waits behind
A's in-flight frame, so B's image completes together with A's next frame; and the application, throttled by the
deferred queue, is released in pairs, which locks the two devices in phase.
Direction (to be settled by experiment, in this order):
(a) AMD first, because it is the target: on RADV a second queue is not serialised behind the graphics queue (probe on
    the reference machine). The same sweep on the RX 9070 XT + integrated GPU pair with the layer's own present queue
    decides whether copy-in and present can land mid-frame there and give an even cadence with release pacing.
(b) Serialised drivers (NVIDIA): no hold on a busy queue can help if presents are serialised too. Candidates are
    display-side: a FIFO present mode (the display paces a pair across two refreshes), and scheduled presents
    (VK_EXT_present_timing target times issued while the queue is still free). Whether a bare present of a complete
    image is delayed by a backlog is the first thing to measure.
(c) The default stays `release` / depth 2 / application queue until (a) or (b) shows something better on screen.
The pacer's GPU-bound test (1100 per mille) is seldom met under AFR on a real pair (the pacer rarely metered under the
default): its inputs are to be re-examined with the pair's data.

## 46. The own present queue is the default on RADV (ruling 34 amended)

Measured on the reference RX 9070 XT (Mesa 26.2.4): a full-size copy on the second queue family does not wait behind
the graphics backlog (0.34 ms behind 28.6 ms, three runs; no cost to the backlog), and in the GPU-bound sweep the own
queue brings on-screen alternation from 454-2009 per mille to 27-119 and halves the on-screen frame age, at an
unchanged frame rate (one card as both devices: it shows device A's queue scheduling, not two-card parallelism).
Ruling: `WDB_AFR_PRESENT_QUEUE=auto` resolves to `own` when device A's driver is RADV and A has a queue family other
than the application's that supports transfer and can present to the surface; on NVIDIA's proprietary driver (measured
serialised) and on every unmeasured driver it stays `app`. The per-swapchain fallback to `app` stays. To be rechecked
on a pair of physical devices with A on RADV.

Amended by ruling 50 (b): on a pair of physical devices `auto` resolves to `own` on RADV only when the transport's chosen
route does not block (or the two devices are one physical device); otherwise `app`.

## 47. A thread that is ended inside the layer must not abort the process (ruling 33 completed)

On RADV the test that ends a thread inside a layer call the way Wine does (a signal handler calling pthread_exit) still
aborts often (6 of 6 under isolation): the signal lands on a non-call instruction of a layer frame that has cleanups,
or the thread sits in a libc lock. Unwind-table tricks cannot cover every instruction. Ruling: the layer DEFERS the
thread-ending signal while a thread is inside a layer critical section: a thread-local depth counter set by the entry
guards; a chained handler for the signal Wine uses that, when the counter is non-zero, records "pending" and returns;
the guard's exit re-raises it for the thread once the counter returns to zero. Blocking driver calls made by the layer
(waits, presents) are left interruptible (counter dropped around them; those frames are already unwind-transparent).
The handler chain respects whatever the application installed before or after the layer. The cost per call is one
thread-local increment and decrement. Proven when the thread-exit scenario and the Proton exit rows show no abort in
many runs on both drivers.

## 48. Host memory shared between two cards: a GPU-side dma-buf probe, and host pointers without exact flags

Measured on two AMD devices (RX 9070 XT + integrated GPU, one driver): the CPU cannot touch device B's mapping of a
dma-buf exported by device A (SIGBUS at every size, type and direction); every GPU path through the same import works.
The layer's probe did that CPU read inside the application's vkCreateDevice and would have crashed every game on two
cards; it now reads in a forked child (fixed), and the result is "dma-buf: no", so the mirror falls to the host-pointer
rung, which in turn never matched (RADV offers host-pointer imports only into a cached type, the rung demanded exact
flags): upload memory ended up SHADOWED (dirty tracking and write-back on every submit). Ruling:
(a) the dma-buf host rung is probed through the GPU when there are two physical devices: device B copies its import
    into a buffer it owns and the layer compares that; the CPU never touches the import. The rung needs nothing else
    from the CPU on B (the application maps A's memory only). When the GPU-side probe passes, dma-buf is the preferred
    rung: device A's allocation stays exactly what the application asked for.
(b) the host-pointer rung may import into a memory type whose flags differ from the requested type only by HOST_CACHED
    (on either device), when no exact type exists; never across classes.
(c) the statistics say per process how many upload allocations were shared, by which rung, and how many were shadowed.

## 49. The frame handover between two cards: use the direct route and remove the fixed wait

Measured on the same pair at 2560x1440: the layer's handover costs 2.9 ms per frame (about 2.1 ms of it waiting),
while the standalone benchmark moves the same frame in 0.86 ms end to end when device A reads device B's exported
buffer directly. Ruling: the transport's choice of route and its waits are re-examined on a pair of physical devices:
the route is chosen by measurement at device creation among those the self-test proves (B exports and A copies from
it directly; A exports and B writes into it; the system-memory staging used today), and the handover's waits (the
fence wait on B, the wake-up of the present thread, the copy-in submit) are timed leg by leg and the avoidable part
removed. The target on two discrete cards is a handover within twice the bus time of the frame.

## 50. The frame transport must not make device A wait for device B's later work; ruling 46 is conditional on it

Measured on two physical AMD devices (RX 9070 XT as A, integrated GPU as B, RADV on both), 294 runs: with the
transport's dma-buf route (B exports, A imports and copies) device A's copy of B's frame k completes only when B's
NEXT frame has finished rendering (copy-in 10.5 ms behind a 0.3 ms-old image; B's frames reach the screen 22 ms old
against A's 11 ms), on either present queue. With the host-pointer route the copy completes 0.44 ms after B's render
and the own present queue then gives an on-screen alternation of 150-190 per mille (app queue: 637-659; one device
alone: about 30) at no cost in frame rate and with equal p99. On the dma-buf route the own queue is a regression
(-13 to -18 per cent frame rate, worse tail). The likely mechanism is implicit synchronisation on the shared buffer
(B's every submission leaves a fence on it that A's driver waits for); it is to be proven, not assumed.
Ruling:
(a) a transport route is acceptable on two physical devices only if a copy on the consumer does not wait for the
    producer's unrelated later work (and, for a route the producer writes into, the producer's write does not wait
    for the consumer's in-flight frame). The self-test at device creation measures this for each proven route (a
    long unrelated job on the other device, a copy timed against it) and the route is chosen as the fastest one that
    does not block; a blocking route is used only when nothing else works, and the log says so.
(b) ruling 46 is amended: WDB_AFR_PRESENT_QUEUE=auto resolves to "own" on RADV only when the chosen route does not
    block (or the two devices are one physical device); otherwise "app".
(c) the product default on RADV is then: pace auto, policy release, depth 2, own queue. The image policy at depth 3
    is not the default anywhere (least paired on a blocking route, worse tail; unnecessary on a non-blocking one).
(d) vsync-locked presentation (FIFO) is even in every configuration and is the documented fallback for a pair that
    cannot be made even otherwise, at 80-94 ms of on-screen age at depth 2-3 on a 75 Hz output.

## Outcomes of rulings 48-50 (measured on the RX 9070 XT + integrated GPU pair, 2026-11-18)

- The mechanism is proven (tools/probes/isync_probe, hostshare --cross-sync): between two amdgpu devices, a device
  that has IMPORTED the other's dma-buf waits, in every submission it makes, for every job the exporter has in
  flight, whether or not the submission touches the shared buffer. Nothing in user space removes it (per-slot memory,
  exporting from the consumer, VRAM export, opaque fd, the sync-file ioctls: all tried). A host allocation imported
  by both devices does not block.
- 48: on two physical devices game upload memory is shared by HOST POINTER (cached import when no exact type
  exists); the dma-buf host rung is never used there (forced, it halves the frame rate: 78.8 against 167.9 fps).
  Memory in the ReBAR class and memory allocated with a device address (every DXVK / vkd3d-proton upload heap) stays
  shadowed.
- 49: the direct transport routes are not built: both block. The 2.1 ms of handover waiting was the implicit
  synchronisation; on the host-pointer route a 2560x1440 handover is about 1.3 ms against 0.71 ms of bus time.
- 50: built. The self-test measures blocking between two physical GPUs; auto picks host pointer and, on RADV, the
  own present queue (present_queue_why=auto_radv_nonblocking). With no overrides: on-screen alternation 151-199 per
  mille (old default 895-1422; one device about 30), p95 4.0-6.75 ms, p99 equal or lower, frame rate equal (-3 per
  cent at 1440p), device B's on-screen age 12 ms instead of 21-23 ms, device A's time per frame 7.1 ms instead of
  11.1 ms.

## 51. The remaining pairing: a half-period offset between the two devices' frame starts, behind a knob

With the default of ruling 50 the two devices' images still complete in pairs (the application, throttled at depth
2, starts A's frame k and B's frame k+1 within half a millisecond) and only the pacer's hold spaces the releases:
about 160 per mille remains, with an occasional release slipping a whole period (p99 two periods). Depth 3, the
image policy and the latency gates do not break the lock. Ruling: the layer may delay the start of ONE device's
frames by half the measured pair period (at the same gate the latency modes use: the application's acquire or
present return for that device's frame), so the two devices run half a period apart and their images complete
evenly; the pacer then has little to hold. WDB_AFR_PHASE=off|half|<per mille of the period>, default off until two
equal cards have been measured; the offset follows the pacer's measured period, is dropped whenever the pacer is
not GPU-bound or the pattern is not ab, and is bounded (never more than one period, never accumulating). It is
judged by on-screen alternation, p95 / p99 and on-screen age per device against the default.

## 52. meat3 may hold both cards' clocks up while the Baconator is on

Measured: under alternate frames the display card idles part of each period and its core clock drops about 17 per
cent (3050 to 2540 MHz; busy 69 per cent), which costs the same in time per frame and would cap the gain of two
equal cards near 1.6 times at light load. The layer cannot change that; meat3's root daemon can. Ruling: an
experimental option on the Baconator page, off by default: while the master switch is on, the daemon sets each
participating AMD card's performance level to the highest (the amdgpu sysfs control), remembers what was there and
restores it when the switch goes off, when the option is cleared, and when the daemon stops or crashes on restart;
it never touches a card that is not part of the pair, never a non-AMD card, and refuses when the control is absent.
Its effect is measured on the day (clock and busy per card, frame rate with and without).

## 53. Device A by default is the discrete card that drives a display (amends ruling 38)

On two identical cards the kit's stage 3 chose the card with connected display connectors while the layer and meat3
chose the firmware's primary adapter (boot_vga); when those differ a game started from meat3 renders on the card
without the monitor and every frame crosses to the other card once more. Ruling: without WDB_GPU_A, among several
discrete GPUs the order is: the one with connected display connectors (the most, if both have some); then the boot
display device; then the lowest PCI address, with a warning. The layer, meat3 (daemon, GUI, CLI) and every kit script
use this one order and say in their log or status line which rule decided.

## Outcomes of rulings 51-53 (2026-11-18)

51 (branch w6-phase, b4484d7; measured on the RX 9070 XT + integrated GPU pair, 189 runs). `WDB_AFR_PHASE` is built
behind its knob and stays `off`. No setting brought on-screen alternation under 100 and none beat the default: default
157-174 per mille; `half` 253-483 with up to 20 per cent of the frame rate lost; start spacing
(`WDB_TEST_AFR_PHASE_MODE=space`) 196-372 at no cost in frame rate. Cause on this pair: the application has one
thread, so a held start moves the pair as a whole; and the two devices' frame times are unequal (A 5.8-8 ms, B
11.4 ms), so even starts do not give even completions. It is the pacer, not the offset, that produces the default's
160. To re-measure on two equal cards, in this order: `space` against the default; `half`; FIFO on the 165 Hz output.
Two findings carried forward as work, not rulings: the completion time the layer has for A's frames is bounded by the
in-order present thread (so the phase signal is weak), and the pacer's service estimate for A (5.7 ms) disagrees with
what A's frames take (11.0 ms).

52 (branch w6-clocks, 9c5ec4c; this Mac only). Built as ruled, with one mechanism:
`power_dpm_force_performance_level=high` on the cards of the pair, the previous level saved to
`/run/meat3/clock_hold.json` before the first write and restored exactly; a card set to `manual`, already at
`high`, or carrying meat3's clock pin is left alone; a level changed by someone else while held is left and not
restored over. `meat3-baconator hold-clocks on|off`; status shows level, sclk and busy per card. Proven against fake
sysfs trees only: the effect and its cost in idle power and noise are measured on the day.

53 (branch w6-pick-a, 51a0770; in join-f fe0c02a). One order in the layer, meat3 and the kit: most connected display
connectors, then boot_vga, then lowest PCI address; rule name `connected_display`; VRAM is no longer part of the
kit's order. The layer is held to the shared table by recorded expectations in its unit test, the kit and meat3 by a
cross-check over 11 fake trees.
