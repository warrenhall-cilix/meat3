# AFR (Stage 2) design and build spec

Design record and work-package spec for `WDB_MODE=afr`. It extends `DESIGN.md` (decisions, invariants 1-22, which all
still apply) and is the contract for the code in `src/layer/mirror/afr*.{h,cpp}`. "A" is device 0 (the device the
application, the loader and the swapchain see), "B" is device 1 (the layer's private device). Dated 2026-11-17.

## 1. What AFR is here

AFR is **mirror mode plus an ownership policy**. The mirror module already gives both devices every object, every
piece of CPU-written upload memory and a complete recording of every command buffer. AFR adds:

1. a **frame clock**: a frame is the interval between two `vkQueuePresentKHR` calls on the device;
2. an **owner** per frame (A or B), from a repeating pattern;
3. **routing**: at submit, a command buffer that carries render work goes to the frame's owner only; the other device
   gets the same submit with that command buffer left out (the semaphores and the fence still go to both devices, so
   every existing wait / fence / timeline rule keeps working);
4. a **backbuffer proxy** on B for every swapchain image, so that the final passes are recorded and executed on B;
5. a **handover** at the present of a B-owned frame: B's proxy is copied into A's swapchain image, then A presents.
   The application, the swapchain and the present always stay on A (DESIGN.md "Present handover happens at the
   backbuffer").

`WDB_MODE=afr` enters the mirror bring-up unchanged (`InstanceData::mirror`, `MDev`); AFR state hangs off it
(`InstanceState::afr`, `MDev::afr`, `SwapchainExt::afr`, `CbState::afr`). Nothing changes for `recon` and `mirror`.

## 2. Decisions

| # | Decision |
|---|---|
| A1 | AFR reuses the mirror module's state and entry points. New log lines use the prefix `AFR_`; `MIRROR_*` lines are unchanged and still emitted. |
| A2 | Frame = present-to-present on the device. A submit belongs to the frame being built when it is made. (vkd3d-proton issues submits and presents from one submission thread in order; an application that submits frame N+1 work before presenting N gets that work attributed to N.) |
| A3 | Owner pattern `WDB_AFR_PATTERN` (default `ab`). The owner of a frame is fixed when the previous present ends. |
| A4 | `WDB_AFR_EXEC=owner` (default) is AFR. `both` executes everything on both devices (mirror) and alternates only the presented image: no speed-up, correct for every application; it is the oracle for `WDB_AFR_VERIFY` and the first thing to run on new hardware. |
| A5 | Ownership is applied **at submit**, never at record: both recordings stay complete, and a command buffer recorded once and submitted in several frames works. |
| A6 | Command buffers are classified while A's half is recorded (`CbState::afr`): `kCbRender` (draws, dispatches, render scopes, ray tracing), `kCbBoth` (queries, events, writes into host-visible memory the CPU reads back, acceleration-structure builds), `kCbBIncomplete` (a command was dropped from B's recording). Routing table: `afr_logic.h cb_runs_on`. A command buffer without render work (uploads, copies, blits, clears, barriers) always runs on both devices, so static GPU resources stay valid on both. |
| A7 | Before the first swapchain with proxies exists, and after the last one is destroyed, there are no frames: every submit is routed as mirror (both devices). |
| A8 | B gets one proxy image per swapchain image (same format, extent, layers and usage, plus `TRANSFER_SRC`). The swapchain image wrapper then has `real[1] = proxy`, `mask = A|B`, and the generated code mirrors views, framebuffers, render scopes, barriers and copies onto B with no codegen change. The proxy is used on B in `VK_IMAGE_LAYOUT_PRESENT_SRC_KHR` exactly as the application says (B is created with `VK_KHR_swapchain`; RADV and lavapipe treat it as a read layout). If a driver objects, layouts are rewritten for B in a later package. |
| A9 | Handover transport `host` (the only one in this stage, and the one lavapipe needs): B `CopyImageToBuffer(proxy -> SB)`, the present thread waits for B (bounded, sliced), `memcpy(SB -> SA)`, A `CopyBufferToImage(SA -> swapchain image)`. The present of a B-owned frame therefore blocks until B finished the frame. A non-blocking handover (helper thread + timeline semaphore signal, or sync_fd) and a dma-buf transport are Stage 2b. |
| A10 | AFR runs only when B executes: `caps.b_exec == Full`, B not a hetero B that cannot execute (chaos exec, CHAOS_EXEC.md 3.10: a mismatched B that executes runs AFR; `reason=hetero` remains for one that cannot, e.g. a cross-driver B of an application with bufferDeviceAddress), B healthy, and B receives the application's CPU writes (a dirty tracker exists; else `no_host_mirror`). Anything else is `AFR_OFF reason=...` and the device behaves as mirror with every frame on A. AFR never comes back on for a device once off. Downstream code reads the device state, never the knobs (invariant 11). |
| A11 | A B failure is the existing D1 (`WDB_B_FAIL`): degrade turns AFR off and A carries on. A handover that fails presents A's image as it is (one bad frame) and turns AFR off. A is never "failed over" to B. |
| A12 | Queries, event status, addresses and readback memory stay answered from A (invariant 6). `kCbBoth` makes the work that produces them run on A in every frame. |

Known limits of this stage (measured by the statistics, addressed in Stage 2b):

- **Inter-frame GPU state.** With `exec=owner`, anything the GPU writes in frame N and reads in frame N+1 (temporal
  anti-aliasing and upscaler history, exposure history, cached shadow maps, GPU simulation) is one frame staler on the
  device that did not render N. Applications without such state (vkcube, the `wdb_smoke` scenarios) are exact; games
  with temporal effects will show artefacts until dependency synchronisation exists. `exec=both` is always exact.
- **Blocking handover** (A9): correct, but the present thread waits for B.
- **Buffer-device-address shader writes** are invisible to the classifier (as to the GPU-write detector).
- **GPU readbacks of B-rendered data.** `kCbBoth` keeps a command buffer that copies into readback memory on A, but in a
  B-owned frame the image or buffer it reads (an exposure target, a picking buffer) was rendered on B only, so A's copy
  reads A's older contents. The fix is the Stage 2b copy of B-written readback ranges into A's mapping (addendum 6).

## 3. Knobs

| Variable | Default | Meaning |
|---|---|---|
| `WDB_MODE=afr` | | mirror bring-up plus AFR |
| `WDB_AFR_PATTERN` | `ab` | `a`/`b` string, 1-32 characters, repeated: `ab`, `a`, `b`, `aab`, ... |
| `WDB_AFR_EXEC` | `owner` | `owner` \| `both` |
| `WDB_AFR_HANDOVER` | `host` | `host` |
| `WDB_AFR_VERIFY` | `0` | with `exec=both`: compare each handed-over frame with A's rendering of it |
| `WDB_AFR_VERIFY_TOL` | `auto` | per-channel tolerance (0..255) of `WDB_AFR_VERIFY`: `auto` = 2 on a chaos pair (`caps.hetero`, docs/CHAOS_EXEC.md 3.9), 0 otherwise (exact, as before) |
| `WDB_TEST_AFR_MARK` | `0` | testing: stamp a 32x32 block of `0xFF` bytes into the top-left corner of every handed-over frame |
| `WDB_AFR_XFER` | `on` | `on` \| `off`. With `exec=owner` the device that does not render a frame runs its xfer variant of the frame's command buffers (section 5.3); `off` is Stage 2a |
| `WDB_TEST_AFR_XFER_RECORD` | `0` | testing: record the xfer variants whenever `WDB_MODE=afr`, also with AFR off or `exec=both` (never submitted unless an owner route selects them): the record cost on a game whose B is `record_only` |
| `WDB_AFR_PACE_POLICY` | `release` | What the pacer evens under `exec=owner` with `WDB_AFR_PACE=auto` (pacing study section 12): `release` (today's: release times; on the application's queue B's copy-in follows the hold, DECISIONS 23) or `image` (image-complete times, for drivers whose queues are serialised: a B frame's copy-in is submitted and waited for before the hold on the application's queue too, B is released when its image is complete, A is held to B's last image plus half the running estimate of B's image interval, never more than that half past its own readiness). Use `image` with `WDB_AFR_DEPTH=3`: at depth 2 the model loses 25-45 % throughput. AFR_PACE_INIT prints `policy=`; AFR_PACE appends `img_ft_us_p95`, `img_ft_us_max`, `bimg_iv_us`, `img_held_a` |
| `WDB_AFR_PHASE` | `off` | Ruling 51, a tuning knob (not in meat3's daemon-file allowlist): `off` \| `half` \| `<1-999>` (per mille of the pair period). Under `exec=owner` pattern `ab`, while the pacer is GPU-bound, delays the start of one device's frames at the return of the application's `vkAcquireNextImageKHR` so the two devices' images complete half a period apart; a feedback on the measured completion phase, at most one period per hold (section 19.3). Measured on the RX 9070 XT + integrated GPU pair it makes on-screen alternation WORSE than `off` (pacing study 15): leave it `off` |
| `WDB_TEST_AFR_PHASE_MODE` | `shift` | testing: `shift` (one correction at one frame start, then nothing until its effect is measured) \| `hold` (the controlled delay at every frame start of the delayed device) \| `space` (every frame start, either device, held to the previous start + target x period x 15/16: start spacing; the variant to measure on two equal cards, pacing study 15.4) |
| `WDB_TEST_AFR_PHASE_MOVER` | `early` | testing: which device `WDB_AFR_PHASE` delays: `early` (the one that completes too soon after the other) \| `second` (the one whose frame the application starts right after the other's present) \| `a` \| `b` \| `faster` |
| `WDB_AFR_PACE` | `auto` | Stage 2b frame pacer, `exec=owner` only: `auto` holds a ready frame up to one target interval (release rule: docs/stage2b/P7-pacer-twin-icd.md A3.2); `off` presents every frame when ready and still collects the statistics |
| `WDB_TEST_PACE_FORCE` | `0` | testing: the pacer treats the pair as GPU-bound always (lavapipe meters); never in a kit run |
| `WDB_AFR_REPORT` | `0` | the dependency recon (section 14), mirror and afr mode, observe only: `1` per-frame lines, totals and the table; `2` also per-resource lines |
| `WDB_AFR_REPORT_TOP` / `_PERIOD_S` / `_BUFFERS` | `24` / `60` / `1` | rows of the table (1-256); seconds between periodic totals (`0`: at device destroy only); `0` tracks images only |
| `WDB_AFR_RESULTS` | `auto` | Stage 2b P4 (section 15): `auto` tracks query results and readback bytes per device when AFR is on at creation with `exec=owner` and `WDB_AFR_XFER=on`; `off` is Stage 2a (queries and readback copies run on both devices) |
| `WDB_AFR_BUFWRITE` | `both` | Ruling 60 (5.4): `both`: a command buffer whose work can write a buffer on the GPU in a way the owner route does not replicate runs on both devices; `owner`: it runs on the frame's owner only (the behaviour before ruling 60; wrong for GPU-kept buffer state) |
| `WDB_AFR_TS` | `both` | `both`: command buffers with timestamp writes run on both devices; `raw`: timestamp pools are covered like occlusion pools and answered from the executing device's own clock, untranslated (a measurement knob) |
| `WDB_TEST_AFR_RB_LATE` | `0` | testing: readback bytes reach A only at the points that prove the work finished on both devices (fence / semaphore waits, idles); no present-point or poll delivery |
| `WDB_TEST_AFR_RING` | `0` | testing: the device's readback record ring holds this many records (0 = 256) |
| `WDB_CACHED_SRC` | `auto` | Stage 2b P10 (section 16; mirror mode too): `auto` copies the bytes A's transfer commands read from CPU-written readback-class (HOST_CACHED / refused) memory from A's mapping to B's at every submit, whenever B executes work; `off`: B's copy of that memory stays stale |

A malformed value logs one WARN and keeps the default. All mirror knobs keep their meaning (`WDB_GPU_A/B`,
`WDB_TEST_SAME_DEVICE`, `WDB_TEST_B_EXEC`, `WDB_B_FAIL`, `WDB_B_LAG_MS`, `WDB_WAIT_LIMIT_MS`, ...).

## 4. Mode plumbing (E1)

- `entry.cpp`: `Mode::Afr` takes the same two branches as `Mode::Mirror` (`prepare_instance_create`,
  `on_instance_created`); the "afr mode not implemented yet" warning goes.
- `recon.cpp`: wherever the code tests `!= Mode::Mirror` (recon on/off, `WDB_BUDGET_PCT`), Afr behaves as Mirror
  (recon only as the `WDB_RECON=1` overlay).
- `hud/sampler.cpp`: `HUD_LAYER mode=` gains the value `afr`.
- `mirror/instance.cpp`: `st->afr = afr::parse_options(cfg, inst.mode == Mode::Afr)`.
- `mirror/device.cpp`: `afr::device_created(*md)` after `mem_device_created`; `afr::device_destroying(*md)` in
  `on_device_destroying` after the B drain and before `log_stats(md, "destroy")`.
- `mirror/stats.cpp log_stats`: calls `afr::log_stats(md, why)` after the `MIRROR_STATS` line.
- `common/log.cpp cap_exempt`: `AFR_STATS ` and `AFR_OFF ` continue past the log cap.

`device_created`: no AFR state unless `md.inst->afr.requested`. With it: `md.afr = new AfrDev`; off reason from the
capabilities (`RecordOnly` if `!md.b_executes()`, `Hetero`, `NoB`); `owner = pattern_owner(pattern, 0)` when on.
One line: `AFR_INIT dev=D<n> state=on|off reason=<r> pattern=<p> exec=<e> handover=<h> verify=<0|1>`.

`begin_present`: returns 0 without state or when off. Re-checks `md.b_usable() && md.b_executes()`; if false
`turn_off(BDegraded or RecordOnly)` and 0. Otherwise the stored `owner`.

`end_present(md, owner)`: `frames++`, `frames_a|b++`, `owner_forced_a++` when the pattern said B and `owner` is 0;
`frame++`; next `owner = on() ? pattern_owner(pattern, frame) : 0`; then `hud::note_frame_owner()` for the frame just
presented (its `owner` and frame number before the increment): `kFrameOwnerB` (1) when `owner` is 1, `kFrameOwnerForcedA`
(2) when `owner` is 0 but the pattern said B (the same test as `owner_forced_a`), else `kFrameOwnerA` (0). Any caller
that records frame owners passes these three values (docs/HUD.md, the frame-owner strip). A deferred present
(Stage 2b, `end_present(md, owner, deferred=true)` at the enqueue) skips the HUD call: the present thread's `process()`
makes it right after the real `vkQueuePresentKHR`, with `kFrameOwnerB` only when B's frame was copied in, so the strip
matches the counts (a B frame shown stale moves from `frames_b` to `frames_a` and `owner_forced_a` there). Every presented
frame is noted exactly once.

`turn_off`: compare-exchange `off` from None; on success store `owner = 0` and log
`AFR_OFF dev=D<n> reason=<r> frame=<f>` (WARN). Idempotent. Reason `live_off` (appended to `OffReason`): the owner's switch, `WDB_LIVE=off`
in the `WDB_CONFIG` file, applied after the application's present (docs/MEAT3.md section 9). After a `live_off` turn-off
only, device B is then put to rest (`MIRROR_B_DEGRADED reason=live_off ... waited_presents=<n>`, `b_state=degraded`) at the
first application present at which the deferred present queue is empty and no result is owed by B (undelivered results
records, queries whose result lives on B only): `live_logic.h b_rest_after_live_off`. Every other reason keeps B executing
the mirrored work (route `mirror`) for the rest of the run, as before.

`route_now(md)`: `route_for(md.afr && md.afr->on(), opt.exec, swapchains > 0, owner)`.

## 5. Classification and routing (E2)

### 5.1 Record time (device A's pass only)

New codegen directive in `codegen/mirror_overrides.txt`, emitted by `codegen/mirror.py` as one inline call in the
`d == 0` pass of the generated `mirror_vkCmd*` (same mechanism as `scope_literal` / `gpu_write_check`):

```
afr render  vkCmdDraw* vkCmdDispatch* vkCmdBeginRendering{,KHR} vkCmdBeginRenderPass{,2,2KHR} vkCmdTraceRays*
            vkCmdDrawMesh* vkCmdClearAttachments vkCmdExecuteGeneratedCommands*
afr both    vkCmdBeginQuery* vkCmdEndQuery* vkCmdWriteTimestamp* vkCmdCopyQueryPoolResults vkCmdResetQueryPool
            vkCmdSetEvent* vkCmdResetEvent* vkCmdWaitEvents* vkCmdBuildAccelerationStructures*
            vkCmdBuildMicromap* vkCmdCopyAccelerationStructure* vkCmdCopyMemoryToAccelerationStructure*
```

(Use the names that exist in the allowed set; a glob that matches nothing is an error, as for the other directives.)
`runtime.h`: `inline void afr_note(CbState* st, uint8_t f) { st->afr |= f; }`.

Three more sources of flags:

- **Readback destinations.** `memory.cpp note_bind` sets a new wrapper flag `kFlagHostRead` (next free bit of
  `Wrapped::flags`) on a buffer bound to host-visible memory that is not upload class (`MemClass::Readback` /
  `Refused`). At the existing `shared_host` sites (transfer commands with a buffer destination) the A pass calls
  `afr_note_dst(st, dst)`: flag set -> `kCbBoth`.
- **Secondaries.** `vkCmdExecuteCommands` ORs each secondary's `CbState::afr` into the primary's (hand-written hook
  called from the generated A pass).
- **B incomplete.** `b_gate` (every `false` return) and `b_dropped_missing`, plus the shared-host drop, set
  `kCbBIncomplete` on the command buffer. `hw_vkEndCommandBuffer` sets it when B's end fails or B went out of use.

### 5.2 Submit time (`sync.cpp`)

`submit_impl` takes `const afr::Route route = afr::route_now(*md)` once, before the device loop, and passes it to
`build_submit1/2`. The command-buffer loops become symmetric:

```
st    = cb_state(app_cb)                       // may be null (unknown): flags 0, b_ok false
b_ok  = md.b_executes() && st && st->b_active && st->cb[1]
if (afr::cb_runs_on(route, d, st ? st->afr : 0, b_ok)) batch gets (d == 0 ? app_cb : st->cb[1])
```

- `Route::Mirror` must produce exactly today's batches and today's `MIRROR_STATS` counters.
- A's `pNext` chain stays the application's (its timeline arrays follow the semaphore lists, which are not filtered).
- Counters under an owner route: `a_cbs_exec/skipped`, `b_cbs_exec/skipped`, `cbs_both` (render + both), and
  `cbs_b_incomplete` (owner B, render, B could not run it or its B recording is incomplete, `kCbBoth` or not:
  `afr_logic.h frame_split`; also bumps `AfrDev::incomplete_run`). Such a frame is split across the devices, so the first
  one turns AFR off at the submit (`turn_off(BIncomplete)`, `kIncompleteFramesLimit` = 1, fixed 2026-11-17 after review:
  the earlier limit of 8 handed over up to 8 frames that lacked A's part).
- An A batch with no command buffers is still submitted (as B's sync-only batches are today).
- **Sparse binding is "both"** (ruling 61, DESIGN.md "D8 reversed: the sparse mirror"). `vkQueueBindSparse` takes no route: every
  call is carried out on A and then on B, each with its own memory and its own halves of the call's semaphores and fence, under
  every route (`mirror`, owner A, owner B) and under `WDB_AFR_EXEC=both` and `owner` alike; a record-only B gets the semaphores and
  the fence without binds. A bind is never "owner only": a page bound on one card only would leave the other card's later frames
  sampling unbound memory. Sparse images are not handover or dependency-transfer candidates (`sparse_excluded_transfer`).

### 5.3 The xfer variant (Stage 2b P3; spec `docs/stage2b/P3-xfer-variant.md`, rulings `docs/stage2b/DECISIONS.md`)

Under an owner route the device that does not run a frame's render work used to get nothing of a render command buffer, so
it missed the uploads, copies and layout transitions recorded next to the draws (vkd3d-proton records every barrier and
every copy into ordinary command lists). Now each application command buffer has, per device, a second layer-made command
buffer, the **xfer variant**, recorded at the same time as the full one, and that device runs it instead.

- **Classes** (`codegen/mirror_overrides.txt`, every generated `vkCmd*` carries exactly one, checked by the generator):
  `xfer` (recorded when A is outside a render scope: barriers, buffer / image copies, blits, resolves, image clears, fills,
  updates, `vkCmdResetQueryPool`, `vkCmdExecuteCommands`), `xfer_always` (recorded wherever it is: legacy render-pass
  begin / next-subpass / end, so a render pass is replayed **empty** and still performs its attachment layout transitions;
  query begin / end and timestamps, so query availability stays the same on both devices; debug labels), `none` (draws,
  dispatches, dynamic rendering, binds, dynamic state, conditional rendering, transform feedback, event commands,
  `vkCmdCopyQueryPoolResults`, buffer markers). A transfer into a readback buffer (`kFlagHostRead`) is never recorded.
- **Record** (`cmdbuf.cpp`): begin decides `xrec` (`xfer_record_now`: AFR on with `exec=owner` and `WDB_AFR_XFER=on`, or the
  test knob); the first xfer-class command allocates the variant from the application's pool and begins it (`xfer_cb`); the
  generated code records the command into it right after the full recording with the same unwrapped arguments. A command
  dropped on a device (an input missing there, no entry point) leaves that device's variant **partial**: still replayed,
  since the command named an object the device does not have. Allocation, begin, end failures and a secondary without a
  usable variant make it **bad**. `kCbXfer` (bit 8 of `CbState::afr`, every mode) marks xfer-class work outside render
  scopes; with `kCbRender` the command buffer is "mixed". `CbState::rdepth` is A's render-scope depth (every mode).
- **Submit** (`sync.cpp cb_for`, `afr_logic.h cb_variant`): frame work (`kCbRender` without `kCbBoth`) under an owner route:

| B can run it in full | owner | A gets | B gets |
|---|---|---|---|
| yes | A | full | its variant if ready or partial; full if bad; nothing if bad and B incomplete (lost) |
| yes | B | its variant if ready or partial; full if bad | full |
| no | B | full (2a `cbs_b_incomplete`, AFR stops) | its variant if ready or partial, else nothing |
| no | A | full | its variant if ready or partial, else nothing |
| - (not frame work, or `kCbBoth`) | any | full | full if it can, else nothing (2a) |
| - | `Route::Mirror` | full | full if it can, else nothing (2a, F1) |

  An empty variant (`idle`) or none (`off`) gives nothing, as Stage 2a. A lost variant (`cbs_xfer_lost`) turns AFR off
  (`AFR_OFF reason=xfer_lost`): that device's layouts and uploads would diverge from the owner's. `afr::on_cb_routed` (empty
  in P3) is called after each device's submit returned `>= 0`, owner routes only; after a `Route::Mirror` submit both devices
  ran everything in full.
- **Lifetime**: the variants live in the application's pool, are reset and freed with the application's command buffer
  and die with its pool; on B they are never ended, reset or freed after B went out of use (invariant 22), they then go with
  B's pool.
- **What stays stale on the non-owner** (the input of the dependency packages): everything render work writes (attachments,
  storage and dispatch outputs, resolves at a dynamic scope's end, query results), legacy render-pass attachments (an empty
  instance runs only its load / clear / store), transfers whose source is stale there, query result copies, buffer markers,
  readback destinations, writes through device addresses.
- **On A's swapchain image in a B-owned frame** the variant performs the application's transitions (and its blits and
  transfer clears into it, or an empty legacy render pass's clear and store); the handover copy-in, ordered after it on the
  same queue by the application's present semaphores, then writes the image and leaves it in `PRESENT_SRC_KHR`. With the
  Stage 2b deferred present (P1) the A-side consume must keep that order: the consume and the copy-in on the same A queue
  with the wait's `dstStageMask = ALL_COMMANDS`, or the copy-in waiting for a layer semaphore the consume signals
  (DECISIONS.md item 3). Because the variant leaves the image in `PRESENT_SRC_KHR`, presenting it as it is (a dropped frame,
  DECISIONS.md item 2) is valid usage.
- **Evidence**: on lavapipe the Khronos validation layer sits below WDB on A and validates A's real command buffers, the
  variants included, with their layouts across submits (bench 5.8, patterns `ab`, `b`, `a`); `WDB_AFR_XFER=off` makes it
  report the layout errors on the scenarios' image. B gets the same generated calls with B's handles; there is no B-side
  validation before the two-device ICD (D9). The one-card RX 9070 XT run is a crash and pixel check only: RADV does not
  compress images as small as the scenarios' and GFX12 handles DCC independently of layouts, so a wrong layout on B would
  not show as wrong colours there.

Log lines: `AFR_INIT ... xfer=<on|off|inactive|record>` (`inactive`: `exec=both`, or AFR off at init; `record`: the test
knob); `AFR_XFER_FAIL dev=D<n> side=<a|b> step=<alloc|loader_data|begin|end|secondary|state> result=<VkResult> cb=0x<app
handle>` (WARN, at most 8 per process; every failure counted in `xfer_bad`); `AFR_XFER_CB cb=0x<hex> level=<p|s>
a=<state>:<cmds> b=<state>:<cmds> afr=0x<flags>` (DEBUG, at every end of a recording with `xrec`; states `off idle ready
partial bad`).

### 5.4 GPU buffer writes on both devices (DECISIONS ruling 60, `WDB_AFR_BUFWRITE`, 2026-11-19)

**Why.** Under `exec=owner` render work runs on the frame's owner only. The dependency synchronisation (section 17) copies
images, not buffers. A shader that writes a buffer in device-local memory through a storage descriptor (a particle or cloth
simulation, GPU culling state kept across frames, an exposure value) therefore advanced each device's copy only in that device's
own frames: each card showed its own state, at half speed (docs/REALAPPS.md R1). Direct3D unordered-access buffers through DXVK
and vkd3d-proton are the same pattern. Ruling 60: a correct picture comes before the frame rate; until buffers are synchronised
the way images are, the work that writes them runs on both devices.

**What is classified.** While A's half of a command buffer is recorded (codegen `afr bufw_*` directives in
`codegen/mirror_overrides.txt`, hooks `afr_bufw_*` in `runtime.h`, reasons in `afr_results_logic.h`), the following note
`kCbBoth` with a reason. A render command buffer that carries one runs on both devices whenever it is submitted under an
owner route (section 5.2); a command buffer without render work already runs on both (A6), so nothing changes for it.

| Reason (`AFR_BOTH_REASON reason=`) | What was recorded |
|---|---|
| `buf_storage` | A draw (`vkCmdDraw*`, `vkCmdDrawMesh*`) or dispatch (`vkCmdDispatch*`) while the bound pipeline of that bind point may write a storage buffer or storage texel buffer through a descriptor. Reflection (`spirv_reflect.h`, `storage_rw.cpp`) decides per stage: a storage binding without `NonWritable` is writable. An image-typed binding is a storage texel buffer when its `OpTypeImage` has `Dim` `Buffer` (a buffer write) and a storage image otherwise (not a buffer write, whatever the set layout says: a `MUTABLE_EXT` binding of vkd3d-proton's heaps that a shader declares as an `RWTexture` is an image). Descriptor indexing and bindless arrays need no special case: the decision is made on the shader's declarations, not on which descriptors are bound. |
| `buf_unreflected` | The same, with a pipeline whose stage could not be reflected (no code: a module identifier; a module that did not parse). It is assumed to write buffers. |
| `buf_bda` | The same, with a pipeline whose stage stores, copies or does atomics through a `PhysicalStorageBuffer` pointer (a buffer device address; `spirv::stores_physical`, which follows pointer values through access chains, conversions, bitcasts, loads, phis, selects, copies, function parameters and calls). Loads through device addresses do not count. |
| `buf_xfer` | `vkCmdCopyImageToBuffer*`, `vkCmdCopyQueryPoolResults` and `vkCmdWriteBufferMarker*AMD` into a buffer that is not readback memory (readback destinations are P4's, section 15), and `vkCmdBeginTransformFeedbackEXT` (the bound transform feedback and counter buffers). The xfer variant (5.3) leaves query copies, markers and transform feedback out, and replays an image-to-buffer copy from an image that only the owner rendered. |

Not classified, and why: `vkCmdFillBuffer`, `vkCmdUpdateBuffer`, `vkCmdCopyBuffer*` are transfers the xfer variant already
replays on the device that does not own the frame (their source is either CPU data, or a buffer whose writer this rule already
runs on both devices). Acceleration-structure builds, ray tracing and device-generated commands are not offered by the layer
(hidden), and acceleration-structure builds would be `kCbBoth` already (A6). Storage images are images: section 17's candidates
include every image with `STORAGE` usage, and the recon counts a shader write over an image's contents (`uav`) as a reason to
select it (17.5); REALAPPS' `computeshader` (storage images written by compute, read by the next pass) passes `owner-dl`. No gap
of the buffer kind was found there. What is not covered: buffer writes in a command buffer whose inputs an earlier command
buffer of the same frame produced on the owner only (the device that does not own the frame then computes from stale inputs:
form (b) runs the whole command buffer on both devices, not the frame); buffers written through device addresses by shaders
the reflection reads wrongly; writes on another queue than the present queue are routed by the same rule, but nothing orders
them with the dependency copies.

**Knob.** `WDB_AFR_BUFWRITE=both|owner`, default `both`. `owner` is the behaviour before ruling 60, for measuring what the
safety costs (and wrong for programs that keep state in GPU-written buffers). It acts only under `exec=owner` with AFR on at
device creation (`g_afr_bufw`, process-wide, set by `afr::device_created`); `AFR_INIT ... bufwrite=<both|owner|inactive>`
(`inactive`: `exec=both`, or AFR off at creation). A malformed value warns and is `both`. meat3 offers it through `extra` only.

**Statistics.**
- `AFR_BOTH_REASON dev=D<n> reason=<buf_storage|buf_unreflected|buf_bda|buf_xfer> cmd=<first command> object=0x<cb>` (INFO,
  once per reason per device; written by results tracking, section 15, which is on by default under `exec=owner`).
- `AFR_RESULTS ... both_buf_storage= both_buf_unreflected= both_buf_bda= both_buf_xfer=` (appended): render command buffers that
  ran on both devices, once per reason they carry.
- `AFR_BUFW` right after every `AFR_STATS`: `why= bufwrite= frames= cbs_submitted= cbs_render= cbs_owner_only= cbs_both=
  bufw_both= bufw_only= bufw_storage= bufw_unreflected= bufw_bda= bufw_xfer= owner_only_pct= render_per_frame=
  owner_only_per_frame=`. Counted on A's half of every submit under an owner route: `cbs_render` render command buffers,
  `cbs_owner_only` the ones that ran on the owner only, `cbs_both` the ones that ran on both devices for any reason, `bufw_both`
  the ones among them that carry a buffer-write reason, `bufw_only` the ones that carry nothing else (they would have run on the
  owner only without ruling 60). `owner_only_pct` = `cbs_owner_only` / `cbs_render`. A program whose `owner_only_pct` is near 0
  gains nothing from AFR; `bufw_only` close to `cbs_both` says ruling 60 is why.
- `MIRROR_REFLECT ... pipes= pipes_bufw= pipes_unreflected= pipes_bdaw=` (appended): pipelines by what they may write.
- With `WDB_AFR_REPORT` set by hand: `AFR_DEP ... both_bufw=` and `AFR_DEP_TOTAL ... both_bufw=` (appended), and at device destroy
  `AFR_BUFW_BUF dev=D<n> rank=<r> id=<n> buf=0x<wrapper> size=<bytes> how=<storage_rw|storage_unknown> memory=<device_local|host_visible>`
  for the largest buffers written through storage buffer descriptors (`WDB_AFR_REPORT_TOP` rows), then `AFR_BUFW_BUFS`
  with the totals (afr_bufreg.h). `how=storage_unknown`: no pipeline reflected so far uses the binding (counted as written).

**Form (a), not built.** The ruling's preferred form runs only the writing dispatch on the device that does not own the frame,
when everything it reads is current there. The layer cannot run part of a command buffer on one device: a command buffer is
recorded once per device (the full recording and the xfer variant, 5.3) and a submit picks one of them per device. Form (a)
needs a third per-device recording, a "buffer-write variant": the xfer variant plus the dispatches (and draws) whose pipeline
writes buffers, with their binds, push constants and dynamic state; recorded next to the other two, selected at submit for the
non-owner when the command buffer carries only `buf_*` reasons; and a proof per dispatch that everything it reads is current on
that device. That proof needs what the layer does not track today: the buffers and images each descriptor set names (the
registry of section 18.5 knows only storage buffers, and not per set), and for each of them whether owner-only render work of
this or an earlier frame wrote it (the recon's per-resource write origins, section 14, extended to descriptor reads). A
dispatch that reads an image the owner rendered this frame (GPU culling against a depth pyramid) is not sound there and would
fall back to form (b). Measured share of command buffers that form (b) sends to both devices: section 5.5.

**U3, GPU writes into shadowed upload memory (same ruling).** The layer shadows host-visible memory that is not
`HOST_CACHED` (upload class, DESIGN.md invariant 18): the application maps a shadow, and the write-back copies what the CPU
changed to A and B. A GPU write into such memory never reached the CPU (it read the shadow), and the old detector only logged
`MIRROR_ASSERT shadow_gpu_write` (REALAPPS U3: computecullandlod's draw statistics). Now the first sign that the GPU may write
a shadowed allocation (a transfer into it, or a storage descriptor at a binding not proven read-only) reclassifies it as memory
the CPU reads back (`MIRROR_SHADOW_GPU_READBACK`, WARN, once per allocation, instead of the assertion). At every completion
point the application can observe (`vkWaitForFences` on all fences or one, `vkGetFenceStatus` success, `vkWaitSemaphores`,
`vkQueueWaitIdle`, `vkDeviceWaitIdle`: `mem_host_sync_done`) each reclassified allocation that the application has mapped is
merged from A as `vkInvalidateMappedMemoryRanges` does (`shadow_invalidate`: where the CPU changed a byte since the last
write-back the CPU's byte is kept, everywhere else A's byte goes to the shadow and the twin, so the write-back never copies the
shadow over the GPU's bytes). This is sound because a correct program reads GPU results only after such a completion point,
and A executes the writing work: with ruling 60 a shader write runs on both devices, and fills and copies into it are replayed
by the xfer variant. The merge runs while the application may be writing the same memory: it never stores into the shadow where A's byte equals the
twin's (the GPU changed nothing there), and where it does store, it uses a compare-and-swap of the word it read, so a CPU store made
meanwhile is kept (review F2). The regions are picked under the pass lock and merged after it is released (review F4).
`MIRROR_SHADOW_GPU_READBACK_TOTAL allocs= merges= bytes=` at device destroy. Cost: per completion point and reclassified
allocation, one merge of the range the GPU may write (the hull of the buffers and descriptor ranges seen writing it, not the
whole allocation: a large suballocated upload chunk with one GPU-written buffer merges that buffer only; computecullandlod: 28
bytes per merge). Not covered: a program that reads
the memory while the GPU is still writing it (no completion point) sees A's bytes of the last completion point, and writes
through device addresses into upload memory are not detected (as before). `WDB_TEST_MEM=no_gpu_readback` turns the
reclassification off (the bench's negative control).

**U3 reworked (review finding F3 of round o, 2026-11-20; DESIGN.md invariant 20a).** The form above was measured in Cyberpunk 2077
through vkd3d-proton (docs/REALAPPS.md U3, 2026-11-19): vkd3d-proton binds its 24 MB and 8 MB upload chunks as storage buffers in a
binding no pipeline was reflected for yet, so a descriptor write reclassified them for good, and every completion point merged the
hull of those chunks from A: about 18 merges of about 15 MB a second, 6 to 11 s per frame. Now a descriptor write is no evidence.
What a submit may write is listed while A's half is recorded (the exact bytes of transfers; the (set, pipeline) pairs of draws and
dispatches whose pipeline's own reflection marks the binding writable, resolved into byte ranges at submit; device-address stores:
the shadowed upload buffers that have a device address), and is merged once, after a completion point proves that submit done
(its fence or a later one of its queue, a timeline value its signal did not exceed, an idle wait, or a completed submit that waited
for its semaphore). A completion point with nothing pending costs one atomic load. Under vkd3d-proton an upload buffer created
without `TRANSFER_DST` is a D3D12 UPLOAD-heap buffer and is never GPU-written (D3D12 forbids unordered access and copy destinations
on that heap type; vkd3d-proton strips `TRANSFER_DST` for it and for nothing else). A submit that fails on A leaves nothing
behind: its entry, its fence record and its semaphore signals go, so resetting that fence or signalling the same timeline value
later completes nothing. A `vkQueueBindSparse` call is recorded too, on a queue of its own: its fence or timeline signal
completes the submits it waited for and nothing else of the queue; a binary semaphore a present consumes or an acquire signals is
forgotten (DESIGN.md invariant 20a). Once device A is lost nothing is merged any more. An allocation the application never mapped is not merged
(nobody can read it); its first map merges it whole, once. New log line `MIRROR_GPU_WRITTEN` next to every
`MIRROR_MEM` (submits, merges, merged_bytes since the previous line, and the same per frame), and `MIRROR_SHADOW_GPU_READBACK_TOTAL`
gains `submits= ranges= listed_bytes= pending= cancels= d3d_upload_skips= d3d_upload_rule= hulls=`. Tests: AFR bench step 28
(`upload_storage_ro`: nothing merged; `upload_partial`: 16 bytes merged per frame; the negative control), the unit tests `gpu written:`
(tests/unit/test_gpu_written.cpp).

**Reading a game's log: is the merge cheap?** At the default log level a device that shadows upload memory writes a
`MIRROR_GPU_WRITTEN` line right after each of its periodic `MIRROR_MEM` lines (at most one a second, while the game submits work).
A log without `MIRROR_GPU_WRITTEN` lines has no shadowed memory (`MIRROR_MEM ... shadow_allocs=0`; `host_rung_used=` names the host
rung): nothing is merged at all. Read these fields of each line, which cover the time since the previous line:
- `presents=`: the application's presents in that time (its frames).
- `merges_per_frame=` and `merged_bytes_per_frame=`: the ranges merged from A's memory into what the application maps, and their
  bytes, per frame. `-` when the period had no present.
- `merges=`, `merged_bytes=` and `merged_bytes_per_s=`: the same figures for the whole period.
- `submits=`: the submits in that time that had evidence of a GPU write into shadowed upload memory.
- `pending=`: the submits whose writes are listed and not yet merged, at the time of the line.

The merge is cheap when `merged_bytes_per_frame` stays at the bytes the game's GPU writes into mapped upload memory each frame
(0 when it writes none), `merges_per_frame` stays small, and `pending` does not grow from line to line. Before this change
Cyberpunk 2077 merged about 15 MB per merge, 18 merges a second (57 GB in three minutes) with frames of 6.4 to 10.9 s; in these
fields that is about 2 to 3.5 GB per frame. At device destroy `MIRROR_SHADOW_GPU_READBACK_TOTAL` gives the totals (`merges=`,
`bytes=`, `submits=`), and `MIRROR_SHADOW_GPU_READBACK` names, once each, the allocations that had evidence of a GPU write. The game's
own frame time (`AFR_STATS` or the HUD) shows whether the merge costs time.

Measure this with the game's usual configuration. Do not set `WDB_TEST_ISOLATE=got` for it, and do not run any script, kit stage or
bench step that sets it, on a real machine: the lead's ruling 62 forbids it. On 2026-11-20 two machines with AMD GPUs reset hard
during this lane's tests with isolation on (the reference machine at about 03:07 UTC, the owner's PC at 03:30:25 UTC). The merge does
not depend on isolation: the figures below are the same with and without it.

**Measured on hardware (2026-11-20, the owner's PC: the integrated AMD GPU, RADV, Mesa 26.2.5, one device as A and B,
`WDB_TEST_MEM=shadow`, dirty tracking uffd_async, 120 frames, headless).** `upload_storage_ro` (read-only binding, five completion
points per frame): with this change 0 merges and 0 merged bytes at 1, 8 and 24 MiB, in mirror, afr both + verify and afr owner, in
the runs with isolation (`WDB_TEST_ISOLATE=got`, since forbidden on real machines) and in the runs without it; frame time p50 44-57 us at every size (no layer: 43-46 us). With join-k adad236 (before the
change) the same scenario merged 4 ranges per frame of the whole allocation: 4 MiB per frame and 11.0 ms per frame at 1 MiB, 96 MiB
per frame and 234 ms per frame at 24 MiB (mirror, isolation on). `upload_partial`: 1 merge of 16 bytes per frame in every mode and
size, every value right; with `WDB_TEST_MEM=no_gpu_readback` 16 mismatch lines (the GPU's words stale). The headless scenarios
present nothing, so under afr every frame ran on A (`frames_b=0`), and `presents=` is 0. These figures were measured by the engineer
of 2026-11-20 03:15-03:42 UTC (the table: the lane's TABLE-smoke.md); the fixes made after them (a failed submit unrecorded, a lost
A, a torn-down allocation never listed, nothing merged of an allocation the application never mapped, the per-frame fields) were
tested on lavapipe only. Not measured: 256 MiB, the RTX 5080, the
Direct3D programs. The PC reset hard 12 s into the join-k case `upload_storage_ro` 24 MiB, afr both + verify, isolation on (at the
same second another lane started a build on it); the previous boot's kernel log holds no message about it. Hardware work for this
lane stopped there.

### 5.5 What ruling 60 costs (measured)

**Correctness, lavapipe** (AFR bench step 26, twin ICD with `WDBTWIN_DEVLOCAL=1`, 30 frames, owner ab): wdb_smoke `afr_bufstate`
(a dispatch advances a 16-byte device-local state buffer every frame, a draw shows it) has 15 of 15 B frames right by default
and 15 of 15 wrong with `WDB_AFR_BUFWRITE=owner` (the half-speed state of R1); the same with the dispatch in its own command
buffer, where the draws' command buffers stay on the owner (`cbs_owner_only` 30 of 60). The audit (`WDB_AFR_AUDIT=4`) compares
the buffer: equal in 7 of 7 audits by default, different in 6 of 7 with the knob `owner`.

**Correctness and frame rate, the tester's PC** (RX 9070 XT at 0000:03:00.0 + the Ryzen 7 9800X3D's integrated GPU, Mesa 26.2.4, KDE
Wayland through XWayland; layer built from 2518dc1: the later commits narrow the U3 merge to the GPU-written range and change
scripts and docs, none of the paths measured here; commands and data in the lead's scratchpad, `tester/bufwrite/`). Pair = A the RX 9070 XT, B the integrated GPU (chaos test
mode); same = the RX 9070 XT as both devices. Owner ab, immediate present, three runs per cell, medians.

| Setup | Program, size | `WDB_AFR_BUFWRITE` | B frames right (1280x720, 120 frames) | fps (2560x1440, 300 frames) | render command buffers per frame on the owner only |
|---|---|---|---|---|---|
| pair | afr_bufstate | both | 60 / 60 | 69 | 0 of 1 (0 %) |
| pair | afr_bufstate | owner | 0 / 60 | 69 | 1 of 1 (100 %) |
| same | afr_bufstate | both | 60 / 60 | 70 | 0 of 1 |
| same | afr_bufstate | owner | 0 / 60 | 70 | 1 of 1 |
| pair | afr_gamelike `--gl-history on` | both / owner | | 152 / 151 | 0 of 1 (its timestamps put every frame on both devices: `reason=timestamp`, not ruling 60) |
| pair | afr_gamelike `--gl-history on --gl-queries off` | both / owner | | 176 / 175 | 1 of 1 (100 %) |
| same | afr_gamelike `--gl-history on` | both / owner | | 376 / 375 | 0 of 1 (`reason=timestamp`) |
| same | afr_gamelike `--gl-history on --gl-queries off` | both / owner | | 402 / 399 | 1 of 1 (100 %) |

afr_bufstate's frame rate does not depend on its GPU work (one invocation per frame; about 70 fps in every cell), so it shows the
correctness, not the cost: the cost of running a compute step on both devices is that step's GPU time on the device that does not
own the frame. afr_gamelike writes no buffer on the GPU (its storage buffer is `readonly`), so ruling 60 sends none of its command
buffers to both devices and its frame rate is unchanged (differences of 0.3-0.8 %, within the runs' spread).

**The kit's Direct3D programs through Proton on the pair** (`run_translate_hw.sh --pair 0000:74:00.0 --configs afr_owner`, 300
frames each, both PASS with either knob value; `D3D.txt`): d3d12_tri through vkd3d-proton (Proton Experimental) submits 2
command buffers per frame, 1 of them render work; d3d11 through DXVK (Proton 9.0) 2 render command buffers per frame. Ruling 60
sent none of them to both devices: `AFR_BUFW bufw_both=0`, `owner_only_pct=100.0` with `both` as with `owner`. Their pipelines:
vkd3d-proton made 39, of which 4 may write a storage buffer and 17 store through a device address (`MIRROR_REFLECT pipes_bufw=4
pipes_bdaw=17`): its internal pipelines, none bound while these programs render. DXVK made 6, none writing. What this suggests for
a real game: DXVK and vkd3d-proton record a whole chunk of a frame, or a whole command list, into one command buffer, so a frame
has few command buffers (here 1-2) and one compute dispatch that writes a UAV buffer (a particle update, a GPU culling pass, a
histogram for auto exposure, or one of vkd3d-proton's own address-writing helpers used during the frame) puts its whole chunk on
both devices. A game that does that once per frame in its main command list would show `owner_only_pct` near 0 and gain nothing
from AFR, as Godot does already for `rb_storage` (REALAPPS). The real-program sweep's counts follow.

**The Direct3D benches on lavapipe** (`test-dxvk-lavapipe.sh`, 2026-11-19, final commit): every owner-mode case of DXVK 2.6.2's
test program (plain, staging uploads, a hoisted mid-frame upload, occlusion queries, a constant-buffer update, many draws, a
mixed command buffer) has `bufw_both=0`: no command buffer went to both devices for a buffer write. The vkd3d-proton bench runs
its programs with AFR off at creation (`bufwrite=inactive`: they enable buffer device addresses, which a same-device B cannot
execute; `record_only`), so it says nothing about the cost.

**The real-program sweep on lavapipe** (docs/REALAPPS.md "Command buffers on both devices", card-like memory types): in
computecloth, computeparticles, computenbody and computecullandlod the compute command buffer of every frame runs on both devices
for `buf_storage` and the graphics command buffer stays on the owner (`owner_only_pct=50.0`; before ruling 60 these frames were
wrong, R1). vkmark (13 scenes) and computeshader: no command buffer affected (`owner_only_pct=100.0`). Godot: its main command
buffer already ran on both devices for `rb_storage`, so ruling 60 sends nothing more (`bufw_only=0`).

## 6. Proxies and handover (E3)

### 6.1 Swapchain creation

`hw_vkCreateSwapchainKHR`: when `md->afr && md->afr->on()`, `afr::edit_swapchain_ci(*md, a)` before the HUD's edit;
after the wrapper exists, `afr::swapchain_created(*md, w, a)`. `edit_swapchain_ci` asks
`GetPhysicalDeviceSurfaceCapabilitiesKHR` (A's instance table) and adds `TRANSFER_DST` (and `TRANSFER_SRC` under
verify) only when supported; unsupported -> `turn_off(Usage)`.

### 6.2 Proxies

`hw_vkGetSwapchainImagesKHR`, first call, after A's images are known: `afr::make_proxies(*md, w, ra, &rb)`; each
wrapper is then `new_wrapped<VkImage>(a, rb[i], rb[i] ? kMaskBoth : kMaskA)`.

`make_proxies` (only when AFR is on and `md.b_usable()`): for each image a B `VkImage` (2D, the swapchain's format,
extent, array layers, `usage | TRANSFER_SRC`, `MUTABLE_FORMAT` + format list when the swapchain has them, OPTIMAL,
1 mip, 1 sample, EXCLUSIVE, UNDEFINED) with its own device-local memory; per swapchain one staging buffer on B
(`TRANSFER_DST`, host visible, prefer `HOST_CACHED`) and one on A (`TRANSFER_SRC`, host visible), both persistently
mapped, size = `width * height * layers * texel size` (texel size from `vk_format_utils.h`; unknown ->
`turn_off(Format)`); per swapchain image one A semaphore. Per device (`HandoverDev`, made on first use): a command
pool and command buffers on A for the present queue's family (A's layer-made command buffers need the loader
dispatch pointer: `DeviceData::set_loader_data`, as the HUD does, invariant H7) and on B (`prepare_icd_dispatchable`),
and a B fence. Any failure rolls everything back (B objects through `BSanctioned` rollback), zeroes `rb` and
`turn_off(Proxy | Internal)`. On success `swapchains++` and
`AFR_SWAPCHAIN sc=<h> images=<n> format=<f> extent=<w>x<h> layers=<l> usage_added=<bits> staging_bytes=<b> proxy=ok`.

All A calls use `md.tab[0]` with real handles; all B calls are gated on `md.b_usable()`, fetched through
`dtab(&md, 1)` inside `BSanctioned`, and B queue submits take `bq_mutex(qe.b)` and re-check `b_usable()` under it
(invariants 9 and 22).

### 6.3 Present

`hw_vkQueuePresentKHR`, after `reap_consumes`:

```
owner = afr::begin_present(*md)
if (owner == 1) { hr = afr::handover(*md, qe, queue, pi, a); a = hr.present; }
... HUD filter_present, A's QueuePresentKHR, after_present (unchanged) ...
semaphore loop: when hr.consumed_b, the B pending bits were already cleared by the handover: no consume_on_b
afr::end_present(*md, hr.handed_over ? 1 : 0)        // also when owner == 0
```

`handover`, for each presented swapchain that has proxies (index `i`, image index `idx`):

1. **B copy-out** on `qe.b`: waits = the application's present wait semaphores that exist on B and are pending there
   (first swapchain only; clear their B bits, stage `ALL_COMMANDS`); commands: barrier proxy `PRESENT_SRC_KHR ->
   TRANSFER_SRC_OPTIMAL`, `CopyImageToBuffer(proxy[idx] -> SB)`, barrier back; fence FB.
2. **Wait** for FB: `sync::bounded_wait` slices, limit `md.wait_limit_ns`. Timeout or error -> `b_fail(...)` (D1),
   `handover_fail++`, `turn_off(HandoverFail)`, return the unchanged present info for the swapchains not done yet.
3. **Host copy**: invalidate SB's range if B's type is not coherent, `memcpy(SA, SB, bytes)`, `WDB_TEST_AFR_MARK`
   stamp, flush SA if A's type is not coherent. With verify: step 4 is preceded by an A `CopyImageToBuffer(swapchain
   image -> SV)` + wait, and the two buffers are compared: `AFR_VERIFY frame=<f> sc=<h> idx=<i> result=ok|mismatch
   bytes=<n> first_diff=<off|-> tol=<n> px=<n> diff_px=<n|-> max_delta=<n|-> flat=<0|1> exact=<0|1>` (mismatch is ERROR;
   counters `verify_ok` / `verify_mismatch`). The fields after `first_diff` are appended for chaos exec (H9, CHAOS_EXEC.md
   3.9): `memcmp` decides first; with a tolerance (`WDB_AFR_VERIFY_TOL`, resolved per device: 2 on a chaos pair, 0 otherwise)
   a frame whose bytes differ is compared per texel (`verify_diff`: 8-bit channels, the 10-bit channels of A2R10G10B10 /
   A2B10G10R10 in native units, R16G16B16A16_SFLOAT as floats) and is `ok` when at most 0.5 % of its texels have a channel
   above the tolerance, unless A's frame is one colour (`flat=1`: exact only) or the format is not decoded. `tol=0` (every run
   outside chaos) is exact only, as before: `diff_px` / `max_delta` are `-` there because the per-texel pass is not run.
   `px`: texels compared; `diff_px`: texels above the tolerance; `max_delta`: the largest channel difference on the 0..255
   scale; `exact`: the bytes are equal.
4. **A copy-in** on the application's queue (we are inside its present call, which holds the queue's external
   sync): waits = the application's present wait semaphores on A (first swapchain only; this consumes them, so clear
   their A bits here and not in the loop after the present), commands: barrier swapchain image `UNDEFINED ->
   TRANSFER_DST_OPTIMAL`, `CopyBufferToImage(SA -> image)`, barrier `TRANSFER_DST_OPTIMAL -> PRESENT_SRC_KHR`;
   signals the image's layer semaphore.
5. The returned present info (arena copy of `a`) waits for the layer semaphores of the handed-over images instead
   of the application's. The HUD then chains its own submit behind them as it does today.

Per image: `handovers++`, bytes, wait and copy time, the histogram; at DEBUG
`AFR_FRAME frame=<f> owner=b sc=<h> idx=<i> wait_us=<n> copy_us=<n> total_us=<n> px0=<8 hex> pxc=<8 hex> uniform=<0|1>`
(`px0` = first texel, `pxc` = centre texel, `uniform` = every texel equals the first; only computed at DEBUG). A-owned
frames log `AFR_FRAME frame=<f> owner=a` at DEBUG.

### 6.4 Destruction

`hw_vkDestroySwapchainKHR`: `afr::swapchain_destroying(*md, w)` before A's destroy: B objects go through `b_defer`
(deferred destroy when B is not settled, else destroyed now), A objects are destroyed directly, `swapchains--`.
`wrapped_swapchain_free` calls `afr::swapchain_free(w)`. `device_destroying` destroys `HandoverDev`. `oldSwapchain`
recreation needs nothing special: the old swapchain keeps its own proxies until it is destroyed.

## 7. Statistics

`AFR_STATS why=<periodic|forced|destroy> state=<on|off> off_reason=<r> pattern=<p> exec=<e> frame=<n> frames=<n>
frames_a=<n> frames_b=<n> owner_forced_a=<n> swapchains=<n> handovers=<n> handover_fail=<n> handover_bytes=<n>
handover_wait_us_avg=<n> handover_copy_us_avg=<n> handover_us_p50=<n> handover_us_p99=<n> handover_us_max=<n>
a_cbs_exec=<n> a_cbs_skipped=<n> b_cbs_exec=<n> b_cbs_skipped=<n> cbs_both=<n> cbs_b_incomplete=<n> verify_ok=<n>
verify_mismatch=<n> xfer=<on|off|inactive|record> xfer_cbs=<n> xfer_empty=<n> xfer_bad=<n> xfer_partial=<n> xfer_cmds=<n>
xfer_live=<n> a_cbs_xfer=<n> b_cbs_xfer=<n> cbs_xfer_partial=<n> cbs_xfer_full=<n> cbs_xfer_lost=<n>` — INFO, next to every
`MIRROR_STATS` line. Fields are only ever appended. After `live=` comes `verify_ok_tol=<n>` (chaos exec H9): frames counted in
`verify_ok` that passed only by `WDB_AFR_VERIFY_TOL` (their bytes differ); always 0 at `tol=0`; then `drains_destroy=<n>` (the
drains list below).

The Stage 2b P3 fields: `xfer_cbs` / `xfer_empty` / `xfer_bad` / `xfer_partial` count device recordings whose variant ended
ready / empty / bad / partial; `xfer_cmds` the commands recorded into variants; `xfer_live` the variant command buffers
allocated now (a gauge); `a_cbs_xfer` / `b_cbs_xfer` the variants put into A's / B's batches (a subset of `a_cbs_skipped` /
`b_cbs_skipped`, which keep their meaning: not run in full), `cbs_xfer_partial` of them partial; `cbs_xfer_full` how often a
non-owner ran the full recording because its variant was bad; `cbs_xfer_lost` how often it ran nothing although it needed
its variant (AFR then stops). Under owner routes `MIRROR_STATS b_submits_sync_only` is lower than in Stage 2a: a B batch
that carries a variant is not sync-only (dashboards that read it as "B skipped frames" use `b_cbs_skipped`).

Stage 2b pacer (D7, `src/layer/mirror/afr_pace.h`), only on a device with `exec=owner` and AFR on at creation (no line in
mirror mode, under `exec=both` or with AFR off at creation, F14):

- `AFR_PACE_INIT dev=D<n> mode=<auto|off> alternating=<0|1> force=<0|1> alpha_pm=950 warmup=8 max_interval_us=100000`:
  INFO, once per device.
- `AFR_PACE why=<periodic|forced|destroy> dev=D<n> mode=<auto|off> I_us=<n> svc_a_us=<n> svc_b_us=<n> samples_a=<n>
  samples_b=<n> c_app_us=<n> gpu_bound=<0|1> releases=<n> releases_a=<n> releases_b=<n> held=<n> late=<n> runts=<n>
  w_metered=<n> w_off=<n> w_pattern=<n> w_warmup=<n> w_late=<n> w_cpu_bound=<n> w_next_ready=<n> w_flush=<n>
  w_inline=<n> resets_soft=<n> resets_hard=<n> hold_us_avg=<n> hold_us_p50=<n> hold_us_p99=<n> hold_us_max=<n>
  ft_us_p50=<n> ft_us_p95=<n> ft_us_p99=<n> ft_us_max=<n> ft_a_us_p50=<n> ft_a_us_p99=<n> ft_b_us_p50=<n>
  ft_b_us_p99=<n> alt_pm=<n> anim_err_us_p50=<n> anim_err_us_p99=<n> win_releases=<n> win_ft_us_p50=<n>
  win_ft_us_p99=<n> win_alt_pm=<n> win_hold_us_p99=<n> stale_releases=<n> w_display_bound=<n> exact_a=<n> exact_b=<n>
  ub_a=<n> ub_b=<n> obs_a=<n> obs_b=<n> img_n=<n> img_ft_us_p50=<n> img_ft_us_p99=<n> img_alt_pm=<n> hr_I_us=<n>
  hr_svc_a_us=<n> hr_svc_b_us=<n> hr_samples_a=<n> hr_samples_b=<n> hr_c_app_us=<n>`: INFO, after every
  `AFR_STATS` line. The
  counters are per device. `w_*` count releases by reason (their sum is `releases`); `ft*` are release-to-release
  intervals (`ft_a` / `ft_b`: intervals that end in an A / B release); `alt_pm = 1000 * sum|d - prev_d| / sum d`
  (0 even, 1750 for a 30 / 2 ms pattern); `win_*` cover the releases since the previous `AFR_PACE` line of this device and
  are cleared when printed; `stale_releases` counts releases that reached the pacer after a later frame's (counted in
  `releases`, no interval). `hold_us_avg` averages over the frames the present thread released (inline frames have no
  hold). Fields are only ever appended. Wave 2 (DECISIONS 24, the pacing study's D1-D5): `w_display_bound` counts frames
  that were not GPU-bound while the application had waited for the display or the depth bound (headroom or an acquire
  that polled), which were `cpu_bound` before; `late` is judged only against a previous release whose ready time was
  known (an inline A frame's release is its present call); `exact_<o>` / `ub_<o>` / `obs_<o>` count, per device, exact
  service samples, upper bounds that lowered the estimate, and frames released with a ready time (`samples_<o>` is
  still exact plus accepted upper bounds); warm-up ends on B's exact samples, or on A's once B has been observed
  `warmup` times (A the slower card); `img_*` are the release statistics taken instead at the time the present thread
  saw A's work for the image complete (its poll of the released record's A fence: the copy-in, stale barrier or forward
  submit), between consecutive frames only, so they describe the image rather than the release (an inline A frame has
  no such time and breaks the chain). `hr_*` (2026-11-18, the first NVIDIA run): the estimator (`I_us`, `svc_*`, `samples_*`,
  `c_app_us`) as the last hard reset that cleared a non-empty one found it. The gauges are current, so the `why=destroy`
  line, written after the swapchain's destroy reset them, always read `I_us=0 samples_a=0 samples_b=0`; `hr_*` keep what the
  pacer had learnt (0 until such a reset). Constants: `alpha_pm` 950, `ema_shift` 2, `gpu_bound_pm` 1100; the application
  cadence `c_app` is the mean of the last two present intervals (one pair).
- `AFR_PACE_FRAME frame=<n> owner=<a|b> why=<why> I_us=<n> ready_us=<n> hold_us=<n> interval_us=<n> lat_us=<n>`:
  DEBUG, one per release (present thread and inline path). `ready_us = t_ready - t_boundary` (0 when not known),
  `hold_us = t_release - t_ready` (0 for inline frames), `interval_us` since the previous release (0 after a reset),
  `lat_us = t_release - t_boundary`.

`AFR_PACE` and `AFR_PACE_INIT` continue past the log cap.

## 8. Invariants (AFR)

- F1. `Route::Mirror` reproduces mirror mode exactly: same batches, same counters, same log lines.
- F2. Under an owner route a render command buffer runs in full on exactly one device, unless `kCbBoth`, or the non-owner's
  xfer variant is bad and that device can run the full recording (`cbs_xfer_full`; Stage 2b P3).
- F3. Every submit reaches both devices (possibly without command buffers), in A-then-B order, inside the app call.
- F4. The present order is the application's; a handover never lets a frame overtake another.
- F5. No app call waits for B longer than `WDB_WAIT_LIMIT_MS` because of AFR; on expiry B is failed (D1), never hung.
- F6. The application's `VkResult` of a present is A's present result (or D1's).
- F7. AFR never turns back on for a device; `owner` is 0 whenever AFR is off.
- F8. Layer objects on A never become wrapped handles and never reach B; layer objects on B follow invariant 22.
- F9. No heap allocation in the submit path; the present path of an A-owned frame allocates nothing. (The one-time
  `AFR_OFF` line of a `turn_off` from the submit path is the exception.)

Stage 2b P3, the xfer variant (numbered X1-X7 by the package; the integrator renumbers them into the F series):

- X1 Content. Device d's variant contains, in the application's order and with the arguments of d's full recording, the
  `xfer` commands recorded while A was outside a render scope plus every `xfer_always` command, minus transfers into
  `kFlagHostRead` buffers, minus shared-host writes on B (invariant 12: A's write reaches B through the shared bytes), minus
  commands dropped on d (the variant is then partial, or bad when the variant itself failed). Under `WDB_VERIFY` B's
  variant writes the twin buffer, as B's full recording does.
- X2 State equivalence. While `cbs_xfer_lost = 0`, after every submit both devices agree on every image subresource's
  layout, every queue-family ownership and every query's availability (a lost variant turns AFR off at once).
- X3 Invisible. Variants are never returned to the application, never keys of `cb_map()`, never wrapped (F8).
- X4 Selection. A variant is submitted only on an owner route, only for frame work, only to a device that does not run the
  full recording, only when ready or partial.
- X5 No silent loss. For every submitted application command buffer with frame work under an owner route each device runs
  its full recording, its variant, or (variant empty, off, or bad with the full recording impossible) nothing; the last case
  with a bad variant is counted in `cbs_xfer_lost` and turns AFR off (`xfer_lost`).
- X6 Lifetime. Variants are allocated from the application's pool and die with the application's command buffer or its
  pool; on B they are never freed, reset or ended after B went out of use (invariant 22), so `b_calls_after_degrade` stays 0.
  `xfer_live` counts a handle out once, when it leaves the entry (freed, abandoned to B's pool, or the pool destroyed).
- X7 Off is off. In mirror mode, with `exec=both`, AFR off at begin, or `WDB_AFR_XFER=off` (and the test knob unset), no
  variant is allocated and `xfer_live = 0`.

Stage 2b P5, the dependency recon (section 14; the spec's F15):

- F15 Observe only. `WDB_AFR_REPORT` changes no Vulkan call, argument, result or ordering on A or B, no `MIRROR_STATS` /
  `AFR_STATS` value, and no wrapper flag other code reads (`kFlagDep` is read by `release_wrapped` only, `kFlagPipeUav` /
  `kFlagPipeBda` by the recon only). The one extra Vulkan call is A's `vkGetImageMemoryRequirements` in `vkCreateImage`. The
  recon never calls B. Bench step 14.1 compares the deterministic `MIRROR_STATS` fields with and without it.
- F15a No heap on the submit path once warm, with the stated exemption: a log's first growth (recording thread) and a buffer
  segment list's growth past its reservation (submit thread) allocate, only with `WDB_AFR_REPORT` set; capacity is kept.

### AFR on a mismatched pair (chaos exec stage 3; CHAOS_EXEC.md 3.6.6, 3.9, 3.10, section 13)

Under `WDB_TEST_CHAOS=1` with a mismatched B (the owner's RTX 5080 + the 9800X3D's iGPU on RADV) AFR runs when B executes. What
differs from two identical cards: the layer's own B work (the handover Slot's and ring entries' command pools, the copy-out's
FOREIGN barriers, the transport self-test's pool and queue) uses B's queue family (`b_family_of`: the H6 map; A's own index
outside hetero); B's proxy image is first asked of B (`vkGetPhysicalDeviceImageFormatProperties2`: format, usage | TRANSFER_SRC,
MUTABLE / EXTENDED_USAGE, extent, layers) and B's refusal turns AFR off with `AFR_SWAPCHAIN ... proxy=fail step=b_format
vk=VK_ERROR_FORMAT_NOT_SUPPORTED` and `AFR_OFF reason=format`, never an error to the application; the proxies' CONCURRENT families
are B's; every B allocation of the proxies, the transport's slots and the self-test rig passes B's budget
(`WDB_TEST_CHAOS_B_MAX_MB`; a refusal degrades B: `step=b_budget`); TIMESTAMP pools are never answered from B (`AFR_RESULTS_INIT
... ts=both`: B's clock and period are not A's); `WDB_AFR_VERIFY` compares with the tolerance of 6.3. On the owner's pair the
transport is hostptr (the dmabuf self-test fails at `c_import`: NVIDIA refuses RADV's dma-buf, which the kernel log shows as one
`NVRM: memMap_IMPL: CPU mapping not supported for addressSpace: 0x1` per process).

## 9. Tests

- Unit: `tests/unit/test_afr_logic.cpp` (pattern, exec, route table); routing through the generated code with the
  fake devices of `mirror_stubs.cpp` where practical.
- `wdb_smoke` scenarios (windowed; E4): `afr_clear` (per-frame known clear colour through `vkCmdClearColorImage`),
  `afr_draw` (dynamic rendering into a swapchain image view, clear colour + a centred quad of another colour),
  `afr_inflight` (as `afr_clear` with two frames in flight: waits for the fence of frame k-2).
- `afr_gamelike` (windowed, UNORM, explicit only): a deferred renderer with temporal accumulation whose every cost scales on
  its own (`--gl-*` options), self-checking, for tuning on a pair of cards without a game: docs/GAMELIKE.md. Bench step 22.
- Stage 2b P3 scenarios (windowed, UNORM; one command buffer per frame mixes transfer and render work, a 1x1 or 16x16 image
  `T` is blitted to the whole swapchain image and read back on A after every frame in a separate command buffer):
  `afr_mixed` (an upload every third frame), `afr_layout` (a chain of layouts across frames), `afr_layout_rp` (the same with
  a legacy render pass doing the clear and the first transition), `afr_secondary` (the upload in a secondary, a
  render-pass-continue secondary in the dynamic rendering). Unit: `test_afr_logic` (`cb_variant`, `route_cb`),
  `test_mirror_unwrap` (the generated code with the stub `xfer_cb`), `tests/tools/test_codegen_afr.py` (the generator's
  checks). Bench steps 2.3, 3.3, 5.6-5.11 and 6.2 of `scripts/test-afr-lavapipe.sh`.
- `scripts/test-afr-lavapipe.sh` (E4): lavapipe, `WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full
  WDB_TEST_MEM=shadow_cached`; runs the full mirror smoke list under `WDB_MODE=afr WDB_AFR_EXEC=both` (must equal
  mirror), the afr scenarios under `exec=owner` with patterns `ab`, `b`, `a` and under `exec=both` with
  `WDB_AFR_VERIFY=1`, and a B stall during AFR. Assertions come from the layer log: `AFR_INIT state=on`,
  `AFR_STATS frames_b > 0`, `handovers > 0`, `handover_fail=0`, `verify_mismatch=0`, per-frame `AFR_FRAME ... px0`
  equal to the scenario's colour for that frame with `uniform=1` (clear scenarios), no `MIRROR_LEAK`,
  `b_calls_after_degrade=0`.

## 10. Work packages

| WP | Scope | Files it owns |
|---|---|---|
| E0 | Interface scaffold (done): `afr_logic.h`, `afr.h`, stubs, state fields, knob rows, CMake | - |
| E1 | Mode plumbing, options, per-device state, frame clock, health, `AFR_INIT/OFF/STATS` | `afr.cpp`, `entry.cpp`, `recon.cpp`, `hud/sampler.cpp`, `mirror/instance.cpp`, `mirror/device.cpp`, `mirror/stats.cpp`, `common/log.cpp` |
| E2 | Classification (codegen directive, hooks, regenerate) and submit routing | `codegen/*`, `src/generated/*`, `runtime.h`, `cmdbuf.cpp`, `memory.cpp` (note_bind flag only), `sync.cpp` (submit functions only), `tests/unit/mirror_stubs.cpp` |
| E3 | Proxies and handover | `afr_present.cpp`, `sync.cpp` (swapchain / present functions only) |
| E4 | Smoke scenarios and the lavapipe bench | `tools/wdb_smoke/*`, `scripts/test-afr-lavapipe.sh` |
| E5 | Docs and the one-card kit | `README.md`, `docs/*` except this file, `scripts/run_stage2.sh`, `scripts/package.sh` |

Stage 2b (not in these packages): non-blocking handover, dma-buf transport, the xfer-variant recording (built: section 5.3), inter-frame
dependency report and synchronisation, owner-aware query results, frame pacing. (The HUD frame-owner strip, also
listed here at first, is built: docs/HUD.md "AFR: the AFR lines and the frame-owner strip".)

## 11. Addenda (2026-11-17, from the gap reports; these override the sections above where they differ)

1. **lavapipe bench tokens.** lavapipe's only host-visible memory type is `HOST_CACHED`: without a token every
   allocation is readback class and B never receives CPU-written data. `wdb_smoke` under a B that executes needs
   `WDB_TEST_MEM=shadow_cached,noncoherent` with `WDB_TEST_B_EXEC=full WDB_TEST_SAME_DEVICE=1`; `vkcube` needs
   `shadow_cached` only (it asserts under `noncoherent`). `MIRROR_ASSERT shadow_gpu_write ... reclassified=1` lines
   are expected under `shadow_cached` and are whitelisted as in the mirror bench (steps 5.11 / 5.12).
2. **`kFlagHostRead` rule (section 5.1).** Set it on a buffer bound to memory whose type on A has `HOST_CACHED`
   (also when `WDB_TEST_MEM=shadow_cached` reclassified it as upload) or whose class is `Refused`. Not on plain
   upload memory, and not on device-local host-visible (ReBAR) types: vkd3d-proton readback heaps are the cached
   type, and flagging more would force most command buffers onto both devices.
3. **BDA on lavapipe.** lavapipe has no capture/replay and its device addresses are host pointers, so B's results
   for buffer-device-address work are wrong by construction. The windowed `bda` scenario is excluded from every run
   in which B executes (as it is from the one-card mirror runs); the AFR scenarios must not use device addresses.
4. **Handover objects (section 6).** The HUD's A-side objects are private to `hud/render.cpp` and exist only when the
   HUD is on, so the handover has its own set and its hooks never sit behind the `md->data->hud` guard. The A command
   pool must be for the family of the queue the application actually presents on, which is certain only at the
   present: make the pool (and its command buffers) per family on first use. A null `set_loader_data` callback means
   no layer-made A command buffers: `turn_off(Internal)`. The copy-in must leave the image in `PRESENT_SRC_KHR` with
   its contents (the HUD's pass loads it). Before re-using an image's copy-in command buffer and semaphore, wait
   (bounded) for that image's previous copy-in fence. After a present error outside {SUCCESS, SUBOPTIMAL,
   OUT_OF_DATE, SURFACE_LOST, FULL_SCREEN_EXCLUSIVE_MODE_LOST, DEVICE_LOST} a layer semaphore the present waited
   for may still be signalled: retire and replace it, never re-signal it (the HUD's `after_present` is the model).
5. **B-side helpers.** `bq_mutex`, `b_fail`, the internal fence pool and `reap_consumes` are file-local in
   `sync.cpp`. The handover either lives in `sync.cpp` or uses helpers exported through `state.h`; its fences must
   not be pushed onto the consume list (`reap_consumes` treats every live fence there as a present consume). A
   copy-out fence that timed out is parked where the teardown finds it, never recycled. Swapchains the application
   leaks are swept at device destroy.
6. **Research consequences for Stage 2b** (`scratchpad/research/*.md`, summarised): build an observe-only
   dependency recon first (it works with a record-only B on one card) and measure the target game's persistent
   bytes per frame before choosing a policy; give the skipping device a skeleton command buffer that fixes image
   layouts; copy B-written readback ranges into A's mapping before a wait on a B-owned frame is released; hide
   `VK_KHR_unified_image_layouts` in afr mode so layout transitions stay a trace of resource states; keep
   `exec=both` and a both-devices audit as the permanent oracle; treat compute-written and BDA-written resources as
   persistent by default; evaluate a fixed temporal tail on A against history transfer on the recon data.

## 12. Stage 2b: the deferred present (P1, as built)

Design and the reasons behind it: `docs/stage2b/P1-present-thread.md`, its critique and `docs/stage2b/DECISIONS.md` items 1-9.
This section records what the code does. Files: `afr_present_logic.h` (pure decisions, unit-tested), `afr_present_queue.h` (the
queue protocol between application threads and the present thread, header-only, unit-tested with a fake processor),
`afr_present_thread.cpp` (the present thread, the application side of the deferred present, drains, the acquire, the
watchdog), `afr_present.cpp` (objects, the transport's memcpy rung, the Stage 2a handover), `afr_present_internal.h`.

### 12.1 What changes for the application

- `WDB_AFR_DEPTH` (default 2 under `exec=owner`, 0 under `exec=both`; 0-3): records per swapchain an application present may run
  ahead of the real present. Depth 0 is Stage 2a, unchanged. The swapchain's `minImageCount` is raised by the depth when the
  surface allows it; otherwise the swapchain's depth is what fits (`AFR_SWAPCHAIN ... depth=<n> depth_reason=<r>`). Shared
  present modes get depth 0.
- A B frame's `vkQueuePresentKHR` returns once the application's semaphores are consumed on both devices: on A by a forward
  submit that waits for them and signals a layer semaphore (P1.c), on B by the copy-out (or an empty consume submit). A record
  goes to the device's present thread `wdb-present`, which waits for B's copy-out fence (bounded by `WDB_WAIT_LIMIT_MS`, in
  50 ms slices), copies through the transport, submits the copy-in on A and makes the real present, in FIFO order (F12).
- An A frame with nothing queued on its swapchains is presented in the application's call (`inline`); one queued behind records
  is deferred too (`kind=a`). A present with a `pNext` the record cannot carry (anything but `VkPresentRegionsKHR`, a LOCAL
  `VkDeviceGroupPresentInfoKHR` with masks 1, `VkFrameBoundaryEXT`), more than 8 swapchains or a swapchain without the
  layer's objects drains its swapchains' records and takes Stage 2a (`presents_not_deferrable`, `AFR_PRESENT
  pnext_not_deferrable`).
- Results arrive late: the present returns the worst real result not yet delivered for each swapchain, else the last real result;
  an acquire returns a pending `OUT_OF_DATE` / `SURFACE_LOST` / `FULL_SCREEN_EXCLUSIVE_MODE_LOST` without calling A, and turns
  `SUCCESS` into `SUBOPTIMAL` when one is pending (`AFR_LATE_RESULT`). `DEVICE_LOST` from a layer present is sticky.
- An acquire on a swapchain with records queued polls A with timeout 0 under the swapchain's mutex and waits for releases between
  polls (`acquire_poll_path`); with nothing queued it makes one A call with the application's timeout.
- Drains (every record of the scope is presented first): swapchain recreate (`oldSwapchain`) and destroy, `vkQueueWaitIdle`,
  `vkDeviceWaitIdle`, a present that cannot be deferred, `vkDestroySemaphore` / `vkDestroyFence` while records are queued
  (`drains_destroy`: the application presented before it destroyed; on the RTX 5080 a destroy that ran inside the driver
  while the present thread was in `vkQueuePresentKHR` crashed the process, at the end of an `afr_gpuload` run that
  destroyed its acquire semaphores after waiting only for its fences), and `vkDestroyDevice` (a hook that runs before the HUD's, which then
  stops the thread). Waits for room in the queue are bounded by `WDB_WAIT_LIMIT_MS + 1 s` and then enqueue past the depth
  (`depth_overflow`); waits that depend on A only are not capped (invariant 8, DECISIONS item 1) and log once per limit.
- A frame that cannot be shown (B failed or timed out, transport failure, no free stage slot) is still presented, with A's image
  as it is and its layout set to `PRESENT_SRC_KHR` (`AFR_DROP`, `presents_stale`; P1.f). B's failure is D1 as before.

### 12.2 Threads, locks, objects

- Every A queue call in afr mode holds that queue's layer mutex (`QueueEntry::aq`, `AqGuard`; `vkDeviceWaitIdle` holds all of
  them): application submits (A half), presents, wait-idles, queue debug labels (now hand-written), the HUD's submit (inside
  the present), the forward submit, the present thread's copy-in and present. Mirror mode has no such mutex.
- Lock order: `aq(Q)` -> `sc_mu(s)` (address order) -> `HandoverDev::mu` -> `bq(qB)` -> the stall / internal-fence / idle-probe
  mutexes. The record queue's mutex and the watchdog's are leaves. Only the Stage 2a depth-0 block holds `aq` across a (bounded)
  wait for B; the present thread therefore takes `aq` in 50 ms slices and runs the watchdog between them.
- B's queue mutexes are timed: afr mode takes them bounded (`b_queue_lock_timeout`, D1); the idle probe takes every stripe
  with `try_lock` or none (all or nothing). Mirror mode is unchanged.
- Each ring entry (per queue family, 10) has its own command pools on A and B, its fences and the forward semaphore; ownership
  passes Claimed (application) -> Queued (present thread) -> InFlightA, so no two threads ever touch one pool. Every record's A
  work on the present thread is one fenced submit that consumes the forward semaphore. Each swapchain has `depth + 1` stage
  slots (SB / SA / SV); a slot is never shared with a queued record.
- The present thread never takes `bq`, never submits on B and never calls the application; its B calls are fence waits and
  status reads (gated, `BSanctioned`) and the transport's invalidate.

### 12.3 The B-submit watchdog

Every B `vkQueueSubmit` in afr mode with a present thread runs inside `BWatch`. A submit older than `WDB_WAIT_LIMIT_MS` (lavapipe
blocks a submit whose binary wait's signal sits behind a stalled command buffer) is declared failed: `AFR_B_SUBMIT_BLOCKED`,
D1 with reason `b_submit_blocked`, which releases the stall gadget. The scan runs at every present-thread wake-up (at most
100 ms apart), between its `aq` slices and its B-fence slices, and in every bounded B queue lock. B submits made before the
present thread exists are unwatched, as in Stage 2a. `WDB_TEST_B_STALL=after_present:<frame>` stalls the first application B
submit once the thread runs and the frame clock reached `<frame>` (bench 8.2).

### 12.4 Knobs and lines

| Variable | Default | Meaning |
|---|---|---|
| `WDB_AFR_DEPTH` | `2` (`exec=owner`), `0` (`exec=both`) | 0-3, see 12.1 |
| `WDB_TEST_AFR_MAX_IMAGES` | `0` | testing: behave as if the surface's `maxImageCount` were this |
| `WDB_TEST_AFR_PT_DELAY_MS` | `0` | testing: the present thread sleeps this long before every real present |
| `WDB_TEST_AFR_PRESENT_RESULT` | unset | testing: `<frame>:<suboptimal\|out_of_date\|surface_lost>[,...]` (up to 4): the result reported for that frame's real present (every path) when it succeeded |
| `WDB_AFR_LATENCY` | `off` | wave 2 (12.7): the frame-start gate's mode, `off\|low\|ultra` |
| `WDB_AFR_LATENCY_SITE` | `auto` | where the gate acts, `auto\|present\|token\|none`; `present` only when asked; `token` when asked, or under `auto` when the frame-end detection is confident (wave 3, below) |
| `WDB_TEST_AFR_STALE_OFF` | `0` | testing: skip ruling 28's transition (negative control) |
| `WDB_TEST_AFR_COPYIN_FAIL` | `0` | testing: the present thread's B copy-ins fail to record (ruling 28's deferred fallback, bench 17.5) |
| `WDB_AFR_PRESENT_QUEUE` | `auto` | wave 2 (12.8): where the deferred present's copy-in and real present run, `auto\|app\|own`; `auto` is `own` when device A's driver is RADV and A has a second family that can copy (ruling 46), `app` on every other driver; between two physical devices only when the transport's route does not block (ruling 50 b, section 12.8); AFR_INIT `present_queue_why` names the rule |
| `WDB_TEST_AFR_OWN_SAME_FAMILY` | `0` | testing: `own` may take a queue of the application's present family (the lavapipe stand-in, 12.8) |
| `WDB_TEST_AFR_BREAK` | `off` | TEST ONLY, never for users: `copyin_no_wait\|write_after_present\|present_no_acquire_wait` makes one deliberate ordering fault, once per process from frame 10 (the validation benches' negative controls, SANITIZE.md 4.2) |

New and extended lines (DEBUG lines need `WDB_LOG_LEVEL=debug`):

```
AFR_INIT ... xfer=<on|off|inactive|record> depth=<n> transport=<rung>                          (appended: P3, P1, P2)
AFR_SWAPCHAIN ... min_images_app=<n> min_images=<n> depth=<n> depth_reason=<ok|caps_max|test_max|shared_mode|knob|afr_off>
              transport=<dmabuf|hostptr|memcpy|-> slots=<n>                                       (appended; transport: integration)
AFR_PRESENT_THREAD dev=D<n> state=started depth=<n> | stopped records_left=<n> waited_ms=<n> | stuck head=<h> waited_ms=<n> | start_failed errno=<e>
AFR_PRESENT frame=<f> seq=<s> owner=<a|b> kind=<inline|stage2a|a|b|stale> nsc=<n> sc=0x<h> idx=<i> queued=<n> call_us=<n>
            wait_b_us=<n> copy_us=<n> present_us=<n> release_lat_us=<n> result=<VkResult> reported=<VkResult>   DEBUG; seq=0 in the application's call
AFR_PRESENT blocked_ms=<n> head=<h> frame=<f>                                                     WARN, once per limit
AFR_PRESENT depth_overflow sc=0x<h> queued=<n> depth=<n>                                          WARN, once per swapchain
AFR_PRESENT pnext_not_deferrable stype=<n>                                                        WARN, when the sType changes
AFR_LATE_RESULT sc=0x<h> frame=<f> result=<VkResult> delivered_by=<present|acquire> frame_now=<f> INFO, per delivered late result
AFR_DROP frame=<f> sc=0x<h> idx=<i> reason=<r> shown=stale                                        WARN, first 8
AFR_DRAIN why=<w> records=<n> waited_us=<n>                                                       DEBUG
AFR_DRAIN slow|abandoned why=<w> waited_ms=<n> head=<h> records=<n>                               WARN / ERROR
AFR_B_SUBMIT_BLOCKED dev=D<n> age_ms=<n>                                                          WARN
MIRROR_LEAK mdev=1 reason=present_thread layer_pinned=<0|1>                                      ERROR (device destroyed while the thread is stuck in A; the layer is pinned)
```

`AFR_STATS` appends, in this order: `depth pt presents_stage2a presents_inline presents_deferred_b presents_deferred_a
presents_stale present_blocked present_blocked_us_max depth_overflow depth_hist=<1>/<2>/<3>/<4+> late_results acquire_polls
acquire_poll_path acquire_late_errors drains drain_us_max pt_wait_b_us_p50 pt_wait_b_us_p99 pt_wait_b_us_max
release_lat_us_p50 release_lat_us_p99 release_lat_us_max app_present_us_p50 app_present_us_p99 app_present_us_max
b_submit_watch_trips bwatch_full pt_present_errors presents_not_deferrable not_deferrable_stype aq_wait_app_us_p99
aq_wait_app_us_max aq_wait_pt_us_p99 aq_wait_pt_us_max`. A deferred B frame that the present thread shows stale (B timed out,
failed or went out of use, or the transport failed) moves from `frames_b` to `frames_a` and counts in `owner_forced_a`, as
Stage 2a's failed handover does, so `frames_b` counts frames B's image was shown for at every depth. `depth_hist` counts the FIFO size right after each deferred enqueue
(1, 2, 3, 4 or more). `release_lat` is the application's call to the real present's return; `app_present` the application's
`vkQueuePresentKHR` in afr mode, every path. `handover_us` keeps its name; in the deferred path it is enqueue to copy-in
submitted. `aq_wait_*` is the wait for an A queue's layer mutex, by the application's calls and by the present thread (the
real present runs under it: on a GPU with one graphics queue an application submit waits for the whole present).

### 12.5 Invariants added

P1-1 to P1-9 of the spec hold as written there, with these readings: the Stage 2a depth-0 block is the only holder of `aq`
across a B wait (P1-1, critique 2); every record is presented, stale if need be, unless A is lost or the device is destroyed
while the thread is stuck in an A call (P1-5); mirror mode runs no P1 code, and `exec=both` at the defaults differs from Stage
2a only by uncontended `aq` locks, the all-or-nothing idle probe and appended log fields (P1-9, F14 as ruled).

### 12.6 Pacing (D7, wired at integration)

The application thread calls `afr::pace_boundary` first in every afr present (it resolves the frame's kick: the first
forwarded submit since the last present, else the previous present's boundary) and stores the kick in the record. An inline or
Stage 2a present calls `pace_inline` after A's present with `t_release` taken just before it: an A frame is recorded, never
held (ready unknown, no sample); a depth-0 B frame brings B's ready time (fence wait and host step done) and is a service
sample only when B's fence was not yet signalled at the first look. The present thread, per record: waits for the frame (B:
copy-out fence; A queued behind others: the forward submit's fence, uncapped as DECISIONS 1 says) with no lock held, then
`pace_decide(frame, next_ready)` (the next record's fence handle is copied under the queue mutex and queried outside it), then
holds on the queue's condition variable until `release_at` (at most 100 ms per wait); a new record re-decides (only ever
earlier); a stop, a drain (`PresentThread::draining`), AFR off or B out of use ends the hold with `pace_flush`. It then takes
`aq` and the swapchain mutexes, makes the copy-in and the real present, and calls `pace_released(frame, t_release,
flush ? flush : why)` before the record is popped (P7 critique 1). Lock order: `aq` -> the queue mutex -> `pace_mu` (a leaf,
never held across a wait, a Vulkan call or a log). Resets: a swapchain destroy or `oldSwapchain` drain and a swapchain getting
proxies are hard resets; a `vkQueueWaitIdle` / `vkDeviceWaitIdle` drain is soft. The pacer exists only under `exec=owner` with
AFR on at creation; elsewhere every call is a no-op and no `AFR_PACE*` line is written (F14). Bench step 12 checks it.

### 12.7 Wave 2, the present lane (DECISIONS 24, 25, 28, 29)

**Pacer** (ruling 24, the pacing study's D1-D5): section 7's `AFR_PACE` paragraph lists the new fields and rules. The present
thread passes the completion its poll saw (`FrameIn::t_done`, exact when an earlier poll found the fence unsignalled) as the
estimators' sample, and `on_image_done` from its poll of released records' A fences.

**Frame-age accounting** (ruling 25; `afr_latency.h`, integration note `docs/stage2b/P8-latency.integration.md`). Made with
the pacer (exec=owner, AFR on at creation); mirror mode, `exec=both` and AFR off at creation have no `AFR_LAT` / `AFR_GATE`
line (F14). Every afr present calls `lat_call` after `begin_present` (the gate learns the frame; the record gets the gated
start). The present thread stamps `t_head` when it takes a record, the owner's completion (`t_done`, from its own wait or from
an earlier poll), the host step, the release and the present's return, and records them with `pace_released` in one
`pace_mu` section; the inline path does the same with `pace_inline` (an inline A frame is `unready`). **Polling:** while a
record queued behind the head has no completion yet, or a released record's A submit (copy-in, stale barrier, the bare wait
on `fwd`) is not yet seen complete, every wake of the present thread, every slice of its B and A waits, of its pacing hold and
of the test delay is cut to 1 ms and polls those fences with `vkGetFenceStatus` (B's gated, `BSanctioned`). The stamps are the
present thread's own. A released entry's last look is taken before the thread resets its fence. `MIRROR_STATS wait_slices`
still counts 50 ms slices.

**The frame-start gate** (`afr_gate.h`): `WDB_AFR_LATENCY=off|low|ultra` (default off), `WDB_AFR_LATENCY_SITE=auto|present|none`
(default auto). Only `present` is built: at the very end of the application's `vkQueuePresentKHR` (after `stats_tick`, no
layer lock held, only the application's own queue synchronisation), the gate may delay the return by at most I and 20 ms,
in 2 ms slices, opened at once by `gate_epoch` (pacer resets, AFR off). `auto` never chooses it, and it is refused for
vkd3d-proton and DXVK engines and while the site probe (64 presents, every submit fed while the knob says `present`) sees a
contradiction. Its `saved_us_avg` is the gate's own estimate, not a measurement (the frame-age percentiles with the gate off and
on are).

**The gate's token site** (wave 3, integration note 4.4). The gated call is the application's `vkWaitSemaphores` on the frame-end
timeline the recon's detection names (`Tracker::frame_end()`, section 14): after a successful wait (A and B satisfied, P4's and
P10's bookkeeping done, no layer lock held), when the wait has one semaphore, is that semaphore, comes from the detected waiter
thread and asks for a value above the last token's (`gate::is_token_wait`; a drain for an older value is not a frame start),
the gate decides for frame `v + L` and sleeps with the present site's bounds (I and 20 ms, 2 ms slices, `gate_epoch`: device
loss, swapchain created / destroyed / replaced, wait-idle, AFR off; A lost). `L` = (the next present call's frame) - `v`, the
mode of the last 8 tokens (`gate::TokenMap`; warm-up until then, counted `token_warmup`; learnt again after a swapchain is
replaced). The gated return is the frame's start for `s2rel`. Other threads' waits, counter reads and GPU waits are never
delayed. With `WDB_AFR_REPORT` off the detection runs alone (`MDev::fend`, made when `WDB_AFR_LATENCY` is on and the site knob is
`auto` or `token`): the tracker fed only with the submits' timeline signals, the presents and the semaphore waits, no command
buffer log, no registry, no `AFR_DEP` line, no `MIRROR_STATS` change. Site choice (`gate::choose_site`, `token_refusal`):

| Knob | Site |
|---|---|
| `none` | none (`knob`) |
| any, engine DXVK | none (`dxvk`) |
| `token` | token once a frame end and its waiter are known (`no_frame_end`, `no_waiter` otherwise) |
| `auto` | token when confident: a frame end, exactly one candidate (`frame_end_ambiguous`), 8 rising waits by the waiter (`token_waits`) and a waiter that is not the presenting thread (`waiter_presents`); none otherwise. Never `present` |
| `present` | as before (vkd3d-proton: none, `vkd3d`) |

`auto` refuses a waiter that presents because the layer cannot tell a frame loop (whose token is its frame start) from a render
or submission thread (vkd3d-proton under lavapipe waits on its own completion timeline from the queue thread that also presents,
P5 wave-2 report): the same reason the `present` site is opt-in (DECISIONS 25). `wdb_smoke --token` runs the afr scenarios'
frame loop on such a timeline (bench 17.6 / 17.7); `--load <n>` repeats each frame's clear or quad to make frames GPU-bound.

**Ruling 28, a stale frame is never presented UNDEFINED.** The submit path notes when A's half of a submit left render work
out (`AfrDev::a_skipped`, owner route B; cleared by `end_present`). A present of that frame that was not handed over (a failed
handover at depth 0, AFR turned off in the middle of a B frame by a B-incomplete command buffer or a B degrade, a swapchain
that could not be handed over) gets a layer submit on the present queue first (`stale_present`, application thread under the
queue's `aq`): it waits for the present's semaphores, moves each presented image that has the layer's objects
`UNDEFINED -> PRESENT_SRC_KHR` and signals the image's layer semaphore, which the present then waits for (one command buffer and
fence per queue family, made on first use). Deferred A records of such a frame become `Stale` records (the present thread's
existing barrier). `AFR_DROP ... reason=<handover_failed|a_skipped>` and `presents_stale` count them. `WDB_TEST_AFR_STALE_OFF=1`
skips the transition (testing: bench 17.1's negative control, which then sees `VUID-VkPresentInfoKHR-pImageIndices-01430`).
On the deferred path the same holds when a B record's copy-in cannot be recorded or submitted (the transport refuses the slot,
`vkBeginCommandBuffer` or the submit fails) under `exec=owner`: the present thread logs `AFR_HANDOVER fail
step=present_thread_copy_in`, turns AFR off, makes the record `Stale` (`AFR_DROP ... reason=copy_in`) and submits the stale
barrier instead; only if that fails too is the image presented on the forward semaphore alone (`step=present_thread_submit`).
`WDB_TEST_AFR_COPYIN_FAIL=1` forces the copy-in failure (bench 17.5).

**Ruling 29, the validation layer at depth 2.** With validation and synchronisation validation (VVL 1.4.309, the bench image's,
below WDB) at `WDB_AFR_DEPTH=2`, two messages remain. Both are false positives of that VVL, isolated to their mechanism in its
source and proven by a call trace and by a patched build of the same VVL (`background/sanitizer-findings.md` section 7, which
replaces the evidence first given here):

- `UNASSIGNED-VkPresentInfoKHR-pImageIndices-MissingAcquireWait` at the present thread's real present.
  `CoreChecks::ValidateImageAcquireWait` (cc_wsi.cpp:749) takes the acquire as waited when `!semaphore->CanBinaryBeWaited()`,
  which looks at the semaphore's newest signal, not at this image's acquire. When the application has acquired its next image
  with the same semaphore and not yet submitted the wait for it, the deferred present is reported although its own acquire was
  waited (in the application's submit, before the present). Needs the deferral and a reused acquire semaphore; timing decides
  whether it shows (which is what made sanitizer step 3.8 flip between WARN and FAIL). Fixed upstream after 1.4.309 (7dd19826).
- `SYNC-HAZARD-WRITE-AFTER-PRESENT` on the present thread's copy-in barrier (a ring entry's `a_in`) or its real present (also
  possible on any layer write between the two, such as the HUD's). The chain acquire -> application submit -> forward submit ->
  copy-in -> present is complete and VVL sees all of it. Synchronisation validation records the acquire's synchronisation of the
  previous present only in the state of the application's newest write to the image; when the application waits that frame's
  fence (before the deferred present runs), the fence wait erases that write as complete but never erases a present, and an
  older batch context that still holds the image as "written by the previous present, no barrier" (the snapshot behind a later
  acquire's semaphore, or a forward submit made before the re-acquire, waited by a copy-in) brings the unsynchronised present
  back. At depth 0 the present precedes the fence wait, so its own (newer) present write wins. Fixed upstream after 1.4.309
  (086adf1d "sync: Track synchronized present accesses").

The earlier reading that VVL "sits above the present thread's real present" (ruling 29's premise) was wrong, and so was the
reading of the forward-submit barrier experiment: nothing is missing from the chain, so no barrier could change the reports.
What the reports do not depend on, and what is checked in every run: the order of the real calls. Sanitizer step 3 and bench
steps 17 / 18 run with `VK_LAYER_WDB_sync_trace` between WDB and VVL and allow these two messages only through the shared list
`scripts/sanitize/vvl-exceptions.tsv` and only when that run's trace proves the acquire was waited (MissingAcquireWait) and
every present and layout-transition write of every swapchain image is ordered after the acquire that returned it after its
previous present (WRITE_AFTER_PRESENT); any other message, and either of these at depth 0, fails (`docs/SANITIZE.md` 4.1). 17.1
runs ruling 28's cases at depth 0 (no message at all) and 2; 17.2 the afr and xfer scenarios at depth 2; 17.5 and 18.6 too.

New lines and fields: `AFR_INIT ... latency=<off|low|ultra> latency_site=<auto|present|token|none>` (appended; `token` from wave 3); `AFR_LAT ...` and
`AFR_GATE ...` (INFO, after every `AFR_PACE` line; field lists in `format_lat_line` / `format_gate_line`; wave 3 appends
` token_waits=<n> token_held=<n> token_warmup=<n> token_L=<n|-> fend=<found|none> fend_cand=<n> fend_waiter=<none|same|other>
fend_waits=<n>`, and `site_why` gains `token_knob`, `token_confident`, `no_frame_end`, `no_waiter`, `frame_end_ambiguous`,
`token_waits`, `waiter_presents`, `vkd3d`; the gate-off default now reads `site_why=no_frame_end` where it read `auto`); `AFR_LAT_FRAME ...`
(DEBUG, per release); `AFR_RING family=<f> entry=<i> a_in=0x<h> a_verify=0x<h>` (DEBUG, once per ring entry made). An inline
(application-thread) present whose release has layer A work behind it (a depth-0 handover's copy-in, a stale barrier) is left
out of `post_*` / `k2img_*`: no later look at that A submit exists for it, and it is not counted `post_lost`.
`AFR_HANDOVER fail step=<stale_no_layer_image|stale_command_buffer|stale_fence|stale_previous|stale_submit|...>` (WARN: ruling
28's transition could not be made; the image is presented as it is). The race on `AfrSwap::made` (sanitizer-findings.md section
5) was still present in the rewritten code (`defer_present` and `plan_app_present` read it without `AfrSwap::mu`); `made` is now
an atomic published last.

### 12.8 Wave 2, the layer's own present queue (P9; DECISIONS 22, 23)

Why: on the game's graphics queue a deferred frame's copy-in and real present wait behind every frame the game has already
submitted to A, so frames reach the display in pairs and the pacer cannot help (`background/pacing-study.md` finding 1).
Files: `afr_own_queue.h` (the pure decisions, `tests/unit/test_afr_own_queue.cpp`), `device.cpp` (the create-info edit and
the queue), `afr_present.cpp` (the swapchain edit, the ring entries' command buffers), `afr_present_thread.cpp` (the order).

**The knob.** `WDB_AFR_PRESENT_QUEUE=auto|app|own`, default `auto`. `auto` resolves by device A's driver (ruling 46, amending
22 and 34; `ownq::classify_driver`, `ownq::auto_driver_rule`): on RADV (`VkPhysicalDeviceDriverProperties::driverID ==
VK_DRIVER_ID_MESA_RADV`) it asks for the queue exactly as `own` does, and a success reports `present_queue_why=auto_radv`
(the present probe measured a second family's copy 0.34 ms behind a 28.6 ms graphics backlog, and the one-card GPU-bound sweep
brought on-screen alternation from 454-2009 to 27-119 per mille). On NVIDIA's proprietary driver (measured serialised: ruling
45) it stays `app` with `present_queue_why=auto_nvidia_serialised`; on every other driver `auto_driver_unmeasured` (lavapipe
among them), and `auto_driver_unknown` when bring-up could not read the driver. Where `auto` stays `app` the layer asks for
nothing: mirror mode, `exec=both` and `exec=owner` are unchanged apart from appended fields. Whether the family can present to
the surface is known only when a swapchain is made: the per-swapchain fallback below (`surface_unsupported`) covers it.
**Ruling 50 (b), 2026-11-18.** Between two physical devices `auto` keeps the queue it took only when the transport's chosen
route does not block (section 13, the blocking test): `ownq::auto_route_rule`, applied in `afr::device_created` right after
`xfer::select` (the queue itself is taken before `vkCreateDevice`, the transport is tested after it, so a refused queue stays
created and unused). `present_queue_why`: `auto_radv` (one physical device: unchanged), `auto_radv_nonblocking` (two physical
devices; hostptr or memcpy, or a shared route measured not to block), `auto_route_blocks` / `auto_route_unmeasured` (the
deferred present stays on the application's queue). On the tester's RX 9070 XT + iGPU pair the layer now picks hostptr and the own
queue by itself (`auto_radv_nonblocking`); the dma-buf route made the own queue a 13-18 per cent frame-rate loss there (pacing
study 13), because every submission of device A waited for device B's in-flight work (pacing study 14). Measured default
on that pair (pacing study 14.3, 3 runs each, against the old `app` + dmabuf default): on-screen alternation 151-199 against
891-1444 per mille, p95 4.0-6.75 against 6.75-11.75 ms, p99 equal or lower, B's on-screen age about halved, frame rate equal
at 720p and -3 % at 1440p. What is left (about 160) is the depth-2 phase lock: both devices' images still complete in pairs
(`img_alt_pm` about 1980) and the pacer's hold spaces the releases; depth 3 (231), the image policy at depth 3 (202) and the
frame-start gates (`WDB_AFR_LATENCY=low|ultra`: 159 / 168) do not break it. Under 100 would need the two devices' frame starts
offset by half a period: built behind `WDB_AFR_PHASE` (ruling 51, section 19.3), and measured worse than the default on
this pair (pacing study 15).

`own` asks for the queue; when there is none it logs one `AFR_PRESENT_QUEUE dev=D<n> fallback=app why=<w>` WARN and behaves
as `app`.

**Device creation** (afr mode, a deferred present possible: `WDB_AFR_DEPTH` > 0). The application's present family P is taken
to be its first queue family with GRAPHICS (else its first). The candidates are the other families that can copy (GRAPHICS or
COMPUTE imply transfer) and have a queue, without a protected queue info of the application's; preferred: compute without
graphics (RADV's family 1, async compute), then transfer only, then another graphics family; within that a free queue index
before a shared one. The layer then (`present_how`):
- `new`: the application asked for no queue of that family: one more `VkDeviceQueueCreateInfo` (one queue, priority 1.0);
- `extra_index`: it asked for fewer queues than the family has: its info gets one more (its priorities, then 1.0) and the layer
  takes the next index;
- `shared`: it asked for all of them (DXVK and vkd3d-proton ask for compute queues): the layer uses its last one, under that
  queue's A-queue mutex (`register_queue` gives the application's entry the same mutex). The application's own async compute
  work on that queue then runs in order with the layer's copies: better than the graphics queue, not as good as a free one.

Only A's create info changes; B keeps the application's queue infos (B never presents). `MDev::families` (the transport
self-test's queue, the swapchain edit below) stays the application's. The queue is fetched below the loader and given the
loader's dispatch pointer, as the transport's self-test queue is. `vkDeviceWaitIdle` takes its mutex with the others.

**The swapchain** (`edit_swapchain_ci`, depth > 0). `vkGetPhysicalDeviceSurfaceSupportKHR` for the layer's family and the
surface: a surface that refuses it leaves the swapchain as it was, its records stay on the application's queue
(`AFR_SWAPCHAIN ... present_queue=app present_queue_why=surface_unsupported`, one WARN per device). Otherwise the images must
be usable from the layer's family: `VK_SHARING_MODE_EXCLUSIVE` becomes `CONCURRENT` over every family the application created
queues for plus the layer's (the application may use the images from any of its families; an EXCLUSIVE image would need an
ownership transfer for every deferred frame, B's copy-ins and A's own frames alike, which is what the probe's EXCLUSIVE
`g_render_x_present` run does); a `CONCURRENT` swapchain without the layer's family gets it added. B's proxies and every check
on the application's queue use the application's own sharing.

*Known limit: applications that transfer swapchain images between their own families.* On a CONCURRENT image a release /
acquire pair with real family indices is not one ownership transfer: each barrier is an ordinary barrier with its own layout
transition. An application that renders on family G and presents from family P with the usual pair (release on G and acquire on
P, both COLOR_ATTACHMENT_OPTIMAL -> PRESENT_SRC_KHR) therefore transitions the image twice under the edit, and the acquire's
oldLayout no longer matches the image (a validation error the application never made; the image itself ends in PRESENT_SRC_KHR).
Which applications do this is not knowable when the swapchain is created, so for them only `WDB_AFR_PRESENT_QUEUE=app` (the
default except on RADV, ruling 46) is valid; a fix (rewriting such an acquire's oldLayout at record time, or keeping EXCLUSIVE and transferring ownership
per frame) is not built.

*What CONCURRENT may cost* (none of it measured; the kit's step pair compares frame rates): on RADV the compression decisions
take the image's queue family mask into account; with the compute family in it some layouts lose fast clears or keep
compression only where the compute queue can read it (GFX10 and later can; GFX12, the RX 9070 XT, has compression that every
queue understands, so the cost there is expected to be small). On drivers whose candidate is a transfer-only family (an SDMA
engine), CONCURRENT with it usually disables colour compression for the swapchain images altogether, a cost in bandwidth on
every frame A renders. NVIDIA's and Intel's drivers make similar per-family decisions. If the kit shows a frame-rate loss on
`own` with the pacer off, the alternative is to keep EXCLUSIVE and transfer ownership per frame (not built).

**Records.** At the enqueue a record goes to the layer's queue when the device has one (`AfrDev::own_on`), every swapchain of
the present was edited for it (`AfrSwap::own_ok`) and the application did not present on that very queue (production: then
the order below would run on the application's queue, the pacing study's worst variant). Otherwise it stays on the
application's queue and counts in `own_fallbacks`. Each ring entry gets a command pool and command buffer of the layer's family
(`o_in`, the present thread's) when that family is not the entry's; the forward submit stays on the application's queue (it
consumes the application's semaphores inside its call). An entry whose `o_in` could not be made is still made (WARN `AFR_RING
own_queue_objects step=<...>` once): its records stay on the application's queue and count in `own_fallbacks`.

**Ruling 23's order, on the own queue only.** After B's fence and the host step, the present thread takes the queue's mutex,
submits the copy-in (or ruling 28's stale barrier, or for an A frame the bare wait on `fwd`) with the entry's fence and lets go
of the mutex; it waits for that fence (A-only: bounded by `WDB_WAIT_LIMIT_MS` only to keep the thread responsive, 1 ms slices
while other fences need polling); the frame's ready time for the pacer is then that fence's completion (`own_copyin`
histogram: submit to fence). Then the pacer decides and holds as before, and the real present (waiting for the image
semaphores the copy-in signalled) runs on the own queue under its mutex and the swapchains' `sc_mu`. On the application's
queue nothing changes: pace, then copy-in, then present. Frame age: a record whose A work was seen complete before its release
records `post` 0 (`AFR_LAT post_b_us_*`), and its completion time feeds the pacer's image intervals (D2). The own-queue submit
and the wait for its fence come before the pacer's decision, so the frame-age split counts them in `xfer` (`t_xfer_done` is the
fence's completion), not in `hold`: `AFR_LAT hold_*` and `AFR_PACE hold_us` measure the same span.

**The HUD** draws on the queue that presents (it is recorded for its graphics family). On the own queue of a compute-only family
it cannot draw: those frames skip it (`HUD_SKIP reason=queue_no_graphics`, once) and the HUD shows only on the frames presented on
the application's queue. A HUD drawn with a compute shader, or drawn on the graphics queue for B's frames at the cost of the
head-of-line wait, is open; run the kit's `own` steps without the HUD.

**Lines and fields** (appended):

```
AFR_INIT ... present_queue=<app|own> present_queue_knob=<auto|app|own> present_family=<f|-> present_index=<i|-> present_how=<new|extra_index|shared|->
         present_queue_why=<ok|auto_radv|knob|auto_nvidia_serialised|auto_driver_unmeasured|auto_driver_unknown|no_deferred_present|no_app_queue|no_second_family|family_protected|no_queue|create_info|afr_off>
AFR_SWAPCHAIN ... present_queue=<own|app> sharing_edit=<none|exclusive_to_concurrent|added_family> present_queue_why=<ok|surface_unsupported|too_many_families|->
AFR_STATS ... present_queue=<app|own> presents_own=<n> own_fallbacks=<n> own_copyin_us_p50=<n> own_copyin_us_p99=<n> own_copyin_us_max=<n>
AFR_STATS ... live=<on|off|off_restart_needed>                                  the WDB_LIVE switch (docs/MEAT3.md section 9); after stage2a_held_us_max
            verify_ok_tol=<n>    (appended, chaos exec H9: section 12.1)
            drains_destroy=<n>   (appended: semaphore / fence destroys that found records queued and drained them first)
AFR_PRESENT ... queue=<own|app>                                             DEBUG, deferred records (seq > 0)
AFR_RING ... o_in=0x<h>                                                     DEBUG
AFR_PRESENT_QUEUE dev=D<n> fallback=app why=<w> ...                         WARN, once: =own and no queue
AFR_PRESENT_QUEUE dev=D<n> fallback=app sc=- family=<f> why=<w> vk=<r> ...  WARN, once per device: a swapchain that cannot use it
```

**Handover figures without the diagnostics; the legs; Stage 2a's hold** (pre-mortem 5, 7, 8; AFR_STATS, appended after
`own_copyin_us_max`):

```
AFR_STATS ... handover_diag_us_p50=<n> handover_diag_us_p99=<n> handover_diag_us_max=<n>
              handover_host_leg_us_p50=<n> handover_host_leg_us_p99=<n> handover_host_leg_us_max=<n>
              stage2a_held_us_p50=<n> stage2a_held_us_p99=<n> stage2a_held_us_max=<n>
AFR_FRAME ... diag_us=<n> [held_us=<n>]                                      DEBUG; held_us on Stage 2a only
```

- `handover_us` (both paths) and AFR_FRAME `total_us` now LEAVE OUT the diagnostics: the DEBUG pixel scan (`frame_pixels`), the
  WDB_AFR_VERIFY compare and the verify's wait for A's own copy, each timed around the call. Their sum per handover is
  `handover_diag_us`. On the deferred path the present thread keeps a diagnostics clock, so a record's `handover_us` also leaves
  out the diagnostics of the records it queued behind (without that, a 200 ms scan of one frame showed up as queueing in the
  next). A debug-level run and an info-level run therefore report comparable `handover_us`. What still includes
  the scan: the pacer's ready time (`t_ready`, real time is what it paces on) and AFR_LAT's `xfer` / `k2rel` legs.
- `handover_host_leg_us`: the transport's host step alone (memcpy rung: the CPU copy plus the invalidate / flush; shared
  rungs: the invalidate / flush), without the diagnostics. Together with `own_copyin_us_*` (own queue: A's copy-in from submit
  to fence) and AFR_LAT `post_b` (app queue) it separates the host leg and A's copy-in from B's tail. B's copy-out GPU time on
  its own is NOT yet measured (it needs a timestamp pair in `b_out`): `pt_wait_b_us` is B's render tail plus its copy-out.
- `stage2a_held_us`: Stage 2a (exec=both at depth 0) does the whole handover inside the application's present while holding A's
  queue mutex: from the start of the B branch of the present to the copy-in submitted, diagnostics included. Every wait in it is
  bounded by `md.wait_limit_ns` (B's fence: `bounded_wait`; A's verify fence: `wait_a`), as on the deferred path. It is the
  figure to read next to `app_present_us_*` and `aq_wait_app_us_*` for G2; G2's frame rate is not an overhead number.

**Tested where.** Unit tests: the selection on the RX 9070 XT's families, on lavapipe (one queue, two queues), with the
application using the compute family (some and all of its queues), a protected info, the ranking, the create-info edits, the
sharing edits (exclusive, concurrent with and without the family, a refusing surface) and the per-record rule. lavapipe has one
queue family with one queue, so the bench (step 18) runs a stand-in: `WDB_TEST_AFR_OWN_SAME_FAMILY=1` lets `own` take a queue
of the present family, and with one queue that is the application's queue, shared. That runs the own-queue code path (the
separate submit before the hold, the ready time from its fence, the present on the own queue's handle, the shared mutex, the
drains) but not two queues side by side, not the sharing edit, not a second family's present, and not the HUD's skip. Those
need the real machine: the kit's step pair (`WDB_AFR_PRESENT_QUEUE=app` and `=own` on `afr_fullsize` and `afr_deep`, comparing
`AFR_LAT` and `AFR_PACE`), after `present_probe`.

### 12.9 The handover's legs: B's rendering separated from the transfer (lane w7-handover, 2026-11-18)

**Why.** `handover_wait_us_avg` was read as a transfer cost. It is the present thread's wait for B's fence, and that fence
covers B's own rendering of the frame as well as the layer's copy-out, so on a slow B or under FIFO (no backlog: B starts the
frame shortly before the thread looks) it is mostly B still rendering. The kit's full-size step (run_chaos.sh step c6
`fullsize`, FIFO by default) printed about 2.1 ms of it on every route and the row of `TWO_CARD_DAY.md` read that as the
handover; on two equal cards a reader could not tell a slow transfer from a slow frame.

**What.** B's copy-out command buffer (the deferred path's ring entry, `afr_present_thread.cpp` step 5) writes two GPU
timestamps on B: one at its start with `BOTTOM_OF_PIPE`, written when all earlier work on B's queue is complete (B's rendering
of the frame), and one after the copy. The present thread reads them (no wait: B's fence covers them) after `wait_b`. The
legs of one handover (`afr_handover_split.h`, pure, `tests/unit/test_afr_handover_split.cpp`):

- `queued`: enqueue to the present thread taking the record (it waited behind the record ahead);
- `b_render`: the part of the wait for B's fence before B's copy-out began = wait - copy-out (B still rendering: not a
  handover cost). The GPU and host clocks are not correlated, so the copy-out is placed at the end of the wait; the fence's
  wake-up latency (a few us) is counted here;
- `b_copyout`: B's copy-out on B's GPU (the first hop);
- `after_b`: B's fence seen to A's copy-in submitted (host step, submit; the DEBUG scan and the verify left out, as in
  `handover_us`);
- `copyin`: on the own queue, A's copy-in submitted to its fence seen (the second hop; `own_copyin_us_*` is the same quantity
  in log2 buckets).

`handover_us` = queued + b_render + b_copyout (or the part of it inside the wait) + after_b. **The transfer itself** =
b_copyout + after_b + copyin: the figure to set against the bus time of two hops.

**Line** (`AFR_STATS`, appended; averages in us over the deferred path's handovers; the B legs over those with B's timestamps):
` handover_split=<n> handover_ts=<n> handover_us_avg=<n> handover_queued_us_avg=<n> handover_b_render_us_avg=<n>
handover_b_copyout_us_avg=<n> handover_after_b_us_avg=<n> handover_copyin_us_avg=<n> handover_xfer_us_avg=<n>`.
`handover_ts=0` when B's queue family has no timestamps (`timestampValidBits=0`) or the query pool could not be made; the
Stage 2a inline path (depth 0) is not split (`handover_split` counts only deferred handovers). `AFR_FRAME` (DEBUG) appends
the same legs per frame: `queued_us= b_render_us= b_copyout_us= after_b_us= copyin_us= ts=<0|1>`. Read by `log2summary.py`
("AFR handover split") and `kit_report.py` (the handover parts: "legs ..."); the stage kits print
`handover legs avg us: ...` (`kit_premortem_lines`) and run_chaos.sh step c6 prints `owner fullsize legs: ...`.

**Measured** (RX 9070 XT + integrated GPU, the tester's PC, Mesa 26.2.4, the c6 command exactly: `wdb_smoke --no-bda --scenario
afr_fullsize --windowed --width 2560 --height 1440 --frames 120`, chaos exec, exec=owner, pattern ab, FIFO; 3 runs each;
scratchpad `tester/handover/`):

| configuration | handover_wait_us_avg | handover_us avg = queued + B rendering + B copy-out + fence to copy-in | A copy-in | transfer itself |
|---|---|---|---|---|
| c6 fullsize (B = iGPU), FIFO | 2119-2156 | 2171-2211 = 5-6 + 1068-1099 + 1019-1082 + 46-52 | 373-381 | 1447-1509 |
| same, IMMEDIATE | 220-232 | 780-822 = 523-553 + 4-7 + 216-225 (of a 702-739 copy-out, the rest ran before the look) + 35-36 | 497-516 | 1245-1278 |
| B = RX 9070 XT, A = iGPU, FIFO | 357-392 | 409-446 = 6 + 65-98 + 291-294 + 44-46 | 1021-1118 | 1360-1459 |
| one RX 9070 XT as A and B, FIFO | 320-323 | 349-355 = 5 + 48-50 + 271-272 + 23-26 | 327-328 | 624-625 |

The base build (no split) gave the same `handover_wait_us_avg` on every route and depth (hostptr 2135-2169, dmabuf 2077,
memcpy 2180, depth 1 2182, depth 3 2110, `WDB_AFR_SCREEN=1` 2147), scaling with B's load (afr_gpuload FIFO 1440p,
`--gpu-load-b 5`: 3091, `20`: 5513, B rendering 2347 / 4794 with the copy-out 715 unchanged) and with the size (1280x720:
1612). No poll interval or avoidable wait was found: the record waits 5-6 us behind the one ahead and B's fence to the
copy-in submit is 23-52 us. B's copy-out on the integrated GPU takes 1.02-1.08 ms under FIFO against 0.70-0.74 ms when it is
kept busy (IMMEDIATE): its clock, not the layer.

## 13. Stage 2b: the transport ladder (ARCH D3; package P2, 2026-11-17)

Build spec: `docs/stage2b/P2-transport.md` with its critique; code: `src/layer/mirror/xfer*.{h,cpp}`. One interface moves a
whole image from one device to the other through a linear buffer slot, either direction, over the best rung the device
proved: `dmabuf` (the producer exports host-visible, non-device-local memory, cached by default; the consumer imports the
fd) > `hostptr` (one anonymous mapping imported on both) > `memcpy` (Stage 2a's two staging buffers and a CPU copy). The
shared rungs use `VK_QUEUE_FAMILY_FOREIGN_EXT` release / acquire on both sides of every use, so afr mode (only) enables
`VK_EXT_queue_family_foreign` on both devices.

**Rung selection** (`xfer::select`, from `afr::device_created`, AFR initially on): prerequisites (extensions, external buffer
properties, `minImportedHostPointerAlignment`), then a functional self-test of every shared rung at or below
`WDB_AFR_TRANSPORT`: a 67x33 RGBA8 pattern uploaded on the producer, carried through a 2-slot channel, read back on the
consumer and compared, B to A then A to B, both slots. The highest rung that passed is `caps.xfer` (memcpy needs no test).

**Ruling 50 (a), the blocking test (2026-11-18).** Between two physical GPUs (`deviceUUID` differs or is unknown, and neither is a CPU-type device: two software devices share
the CPU's threads, so the test would measure that; the twin software ICD showed it) the
self-test of each shared rung that passed runs the handover's direction (b2a) twice more: device A's copy-in submitted right
after an unrelated job on B (copies inside a B-local buffer, calibrated in two passes to about 6 ms), and B's copy-out right
after such a job on A. `block_verdict`: the step waited when it finished in the second half of the job's remaining time; a job
under 3 ms cannot tell (`-`); `block_combine`: blocks when either step waited. Cost: about 33 ms per rung at device creation
(two physical devices only; one device: no test, nothing changes). Under `WDB_AFR_TRANSPORT=auto` a rung that blocks is
passed over (`xfer_rung_blocked`; memcpy, which shares no memory, is always below it), a demotion never lands on it, and
`AFR_XFER_BLOCKS ... skipped=1` (WARN) says so; when everything falls to memcpy that way the basis is `selftest_blocks`. An
explicit `WDB_AFR_TRANSPORT=dmabuf|hostptr` still forces its rung (`AFR_XFER_BLOCKS ... skipped=0` when it blocks). A rung
whose test was inconclusive is still taken (the present-queue rule then treats it as unmeasured). Measured on the RX 9070 XT
+ iGPU pair (RADV both, kernel 7.2): dmabuf blocks (A's copy 8.0-8.4 ms behind an 8 ms B job, every run), hostptr does not
(0.03-0.39 ms); the layer picks hostptr. The rule behind it (pacing study 14): a device that imports a dma-buf from another
amdgpu device waits, in every submission, for every submission the exporter has in flight; the exporter never waits for the
importer (system-memory exports). No user-space choice (memory per slot, export from the consumer, VRAM, opaque fd, the
sync-file ioctls) avoids it; one host allocation imported on both devices (hostptr) shares no fences. The direct routes of
ruling 49 (B's or A's VRAM exported) block the same way and are not built.
A channel that cannot be made on the live rung demotes the device, for good, to the next lower rung whose self-test passed
(else memcpy); a shape the transport refuses, host memory and a B out of use never demote. Only channel creation demotes: a
transfer that fails later (a submit error, a timeout, a verify mismatch) is the client's D1 business (B degrades, AFR turns
off), because it cannot be told apart from a B failure. This narrows ARCH D3's "a rung that fails at run time falls to the
next one" to creation time (the P2 critique's correction 10, kept as the spec's T8 decided). The self-test runs inside
`vkCreateDevice` (no application thread can reach the queues yet: DESIGN invariant 9's exception); every wait is bounded by
`min(2 s, WDB_WAIT_LIMIT_MS)`, and a B timeout degrades B whatever `WDB_B_FAIL` says.

**Status (integration round 1).** The handover runs over the transport (`docs/stage2b/P2-transport.port.md`): each swapchain
with proxies has one channel, B to A, `depth + 1` slots (stage k is slot k), made on the device's live rung, so memcpy remains
the fallback (a channel that cannot be made demotes the device). The host step's hook reads the DEBUG pixels and makes the
verify compare before the test mark writes into the bytes (one copy of the bytes on the shared rungs; on memcpy the hook runs
on the producer's HOST_CACHED staging before the CPU copy, never on the consumer's write-combined one, whose uncached CPU
reads made a DEBUG or verify handover 200-400 ms on an RTX 5080). `AFR_SWAPCHAIN` appends
`transport=<rung> slots=<n>`; `xfer_channels`, `xfer_bytes` and `xfer_host_us_avg` now count. `WDB_AFR_TRANSPORT=memcpy` is the
Stage 2a byte-for-byte oracle. On lavapipe the default rung is hostptr, so every afr bench step exercises it.

**The handover's legs on two physical devices (2026-11-18, pacing study 14.5).** RX 9070 XT + iGPU, 2560x1440 RGBA8,
hostptr and the own queue: B's copy-out 0.79 ms submit-to-fence in the bench (0.38 ms GPU), host leg 0, A's copy-in 0.34 ms
(bench) / 0.48-0.51 ms from B ready to copy-in done in the frame stream (AFR_LAT `xfer_b`, p99 1.7-2.4 ms). The 2.1 ms of
waiting measured earlier on the dmabuf rung was the implicit synchronisation of 13's ruling-50 paragraph, not a poll or a sleep.
Corrected by 12.9 (lane w7-handover): the 2.1 ms of the kit's c6 `fullsize` step (FIFO) is the same on every route; it is B still
rendering (about 1.1 ms) plus B's copy-out on the iGPU (about 1.05 ms under FIFO), read now from `AFR_STATS handover_b_*`.

**NVIDIA (615.78.08, RTX 5080, 2026-11-18).** A dma-buf exported from system memory (types 2 HV|HC and 3 HV|HC|HCACHED)
reports fd memory types 0 (no flags) and 3; an import into type 0 fails with `VK_ERROR_OUT_OF_DEVICE_MEMORY`, and in a
standalone two-device program that failure left every later allocation of every VkDevice of the process failing (all
types but 3, also after the exporter was freed; no kernel log line). The importer therefore takes the type equal to the
exporter's, else the host-visible type sharing the most flags with it, and never a type without HOST_VISIBLE for a
host-visible export (`c_memory_type` instead). The default cached export (type 3) always found type 3; the
`WDB_TEST_XFER_MEM=wc` export (type 2) used to fall to type 0 and fail its self-test, and now imports as type 3.

Knobs (afr mode only; a malformed value is one WARN and the default): `WDB_AFR_TRANSPORT=auto|dmabuf|hostptr|memcpy` (a
ceiling, for testing; an explicit value also takes a rung that blocks, ruling 50), `WDB_TEST_XFER_HANDLE=dma_buf|opaque_fd` (the dmabuf rung's code with OPAQUE_FD handles; only when A
and B are one physical device), `WDB_TEST_XFER_MEM=cached|wc` (the exporter's memory), `WDB_TEST_XFER_FAIL=<rung>:<n>` (the
n-th client channel creation on that rung fails before its import), `WDB_TEST_XFER_BENCH=WxH[,WxH...]` (1-4 extents: time
every rung that passed plus memcpy at device creation; the first channel goes through the ladder, so the fail knob
exercises a real fallback, and the first transfer of every combination is checked byte for byte).

Log lines (fields are only ever appended; `AFR_XFER` and `AFR_XFER_FALLBACK` continue past the log cap):

- `AFR_XFER dev=D<n> rung=<dmabuf|hostptr|memcpy> basis=<b> cap=<auto|dmabuf|hostptr|memcpy> handle=<dma_buf|opaque_fd> export_mem=<cached|wc> foreign=<0|1> host_align=<n> dmabuf=<ok|fail|skipped> hostptr=<ok|fail|skipped> dedicated=<a><b> two_phys=<0|1> dmabuf_blocks=<0|1|-> hostptr_blocks=<0|1|->`
  (INFO, once per device; the last three appended 2026-11-18, ruling 50). `basis`: `dmabuf_selftest`, `hostptr_selftest`, `cap_memcpy`, `selftest_blocks` (ruling 50: every rung that passed blocks), `selftest_failed` (a rung was
  tested and none passed), `selftest_not_run` (no queue for the test), or the prerequisite reason of the highest rung at or
  below the cap (`no_extensions`: API 1.0 applications, `no_foreign`, `opaque_needs_same_device`, `dmabuf_not_exportable`,
  `hostptr_not_importable`, `hostptr_align`); `afr_off` / `no_b` when AFR was off at creation. `dedicated`: DEDICATED_ONLY
  for the dmabuf handle on A and on B.
- `AFR_XFER_SELFTEST dev=D<n> rung=<dmabuf|hostptr> handle=<dma_buf|opaque_fd|host> result=<ok|fail|skipped> reason=<prereq reason|-> step=<step|-> vk=<VkResult> dir=<b2a|a2b|-> slot=<0|1|-> first_diff=<off|-> p_type=<i|-> c_type=<i|-> us=<n> blocks=<0|1|->[ c_us=<n> c_job_us=<n> p_us=<n> p_job_us=<n>]`
  (INFO; fail: WARN). Appended 2026-11-18 (ruling 50): `blocks=-` alone when the blocking test did not run (one physical
  device, a failed rung); else A's copy-in time and the B job's remaining time from its submit (`c_*`), B's copy-out and the
  A job's (`p_*`). `AFR_XFER_BLOCKS dev=D<n> rung=<r> skipped=<0|1> (...)` (WARN): a rung that blocks, passed over or forced. Steps: `no_queue`, `no_loader_data_callback`, `b_out_of_use`, `objects`, `channel:<create step>`,
  `p_record`, `p_submit`, `p_wait`, `host_step`, `c_record`, `c_submit`, `c_wait`, `compare`.
- `AFR_XFER_CHANNEL dev=D<n> client=<handover|dep|selftest|bench> tag=0x<h> dir=<b2a|a2b> rung=<r> slots=<n> bytes=<slot bytes> regions=<n> format=<VkFormat> extent=<w>x<h>x<d> mips=<m> layers=<l> p_type=<i|-> c_type=<i|-> result=<ok|fail> step=<s|-> vk=<VkResult>`
  (INFO for clients, DEBUG for the self-test and the bench, WARN on failure). Create steps: `shape:<format|msaa|regions|too_large|empty|slots>`,
  `p_buffer`, `p_memory_type`, `p_memory`, `p_bind`, `p_map`, `export_fd`, `fd_props`, `c_buffer`, `c_memory_type`,
  `c_memory`, `c_import`, `c_bind`, `c_map`, `host_align`, `mmap`, `host_props`, `p_import`, `test_fail`, `b_out_of_use`,
  `host_memory`.
- `AFR_XFER_FALLBACK dev=D<n> from=<r> to=<r> client=<c> step=<s> vk=<VkResult>` (WARN, once per demotion).
- `AFR_XFER_LEAK dev=D<n> client=<c> side=<A|B> slots=<n> bytes=<n> reason=<busy|range_held>` (WARN).
- `AFR_XFER_MISUSE dev=D<n> client=<c> slot=<i> op=<produce|host|consume|release|destroy> state=<s>` (WARN, first 8 per process).
- `AFR_XFER_BENCH dev=D<n> rung=<r> dir=<d> extent=<w>x<h> format=<VkFormat> bytes=<n> n=<n> total_p50_us=<n> total_p99_us=<n> produce_p50_us=<n> host_p50_us=<n> consume_p50_us=<n> gbps=<bytes/total_p50, 2 decimals> check=<ok|mismatch|->[ stopped=time]`
  (INFO; a failed combination is a WARN line with `result=fail step=<s>`).
- `AFR_INIT` appended: ` transport=<rung>` (the capability). `AFR_STATS` appended: ` transport=<live rung> transport_cap=<caps.xfer>
  xfer_channels=<n> xfer_channel_fail=<n> xfer_fallbacks=<n> xfer_bytes=<n> xfer_host_us_avg=<n> xfer_misuse=<n>`
  (process-wide; the self-test's and the bench's channels and bytes are not counted, demotions and misuse are).
- `MIRROR_DEVICE_CREATE internal_added` ends with `VK_EXT_queue_family_foreign` in afr mode.

Tests: `tests/unit/test_xfer_logic.cpp` (plans, picks, lengths, slot states, fallback rules), `test_xfer_record.cpp` (the
memcpy command stream equals Stage 2a's `cmd_copy_out` / `cmd_copy_in`; the shared rungs carry the FOREIGN protocol),
`test_topology.cpp` (the decision table); `tools/probes/xfer_probe` (the protocol outside the layer); bench step 7 of
`scripts/test-afr-lavapipe.sh`; kit steps `xfer_probe`, `xfer_select`, `xfer_bench` of `run_stage2.sh`.

## 14. Stage 2b: the dependency recon (P5, as built 2026-11-18)

Spec `docs/stage2b/P5-recon.md` with its critique and DECISIONS item 16; the core as built in wave 1 and its interface:
`docs/stage2b/P5-recon.wave1.md`. Code: `src/layer/mirror/dep_logic.h` (pure model), `dep_track.{h,cpp}` (tracker),
`dep_report.{h,cpp}` (lines), `dep.{h,cpp}` (knobs, registry, submit / present / wait hooks, logging), `dep_record.cpp` (the
record hooks), `generated/dep_hooks.h` (codegen `dep` directive, `codegen/mirror_overrides.txt`).

**What it answers.** For an application that runs normally (mirror, or afr with any route; B executing or record-only, which
is how a D3D12 game runs on one card): if frames alternated between two devices under `exec=owner` with the xfer variant,
which bytes would the device rendering frame N+1 read stale, and where in the frame are they written and read. It changes
nothing (F15): no Vulkan call, argument, result or ordering on A or B, no `MIRROR_STATS` / `AFR_STATS` value; it never calls
B. The one extra Vulkan call is A's `vkGetImageMemoryRequirements` in `vkCreateImage` while the recon is on. With
`WDB_AFR_REPORT` unset or `0` the device has no tracker (`MDev::dep` null), no command buffer gets a log, and the generated
code pays one load and a branch per command (the 1-in-64 command clock's test of `CbState::dep`) plus the same test before
its hook call.

**Where it looks.** A's pass of every generated `vkCmd*` (after the unwrap validated the handles) logs the command's accesses
into the command buffer's `DepLog` (`CbState::dep`, recording thread, no lock); at the application's submit, after the route is
known and before the device loop, the tracker applies the logs in batch order to the frame being built (`Tracker::mu`, a leaf);
the application's `vkQueuePresentKHR`, first thing (never the present thread), closes the frame and logs `AFR_DEP`. The
application's successful waits (fences, timeline waits, counter reads) feed frames in flight and the frame-end detection
(`fif_mu`, a leaf). Objects are registered from the create paths (every memory allocation, images with A's requirement size,
buffers and their binds, views, framebuffers, render passes through `post_create` hooks, swapchain images as excluded,
debug names) and forgotten from `release_wrapped` (`kFlagDep`) through a process-wide list of live trackers (critique item 5:
no device pointer is needed; lock order list mutex -> `Tracker::mu`; a destroyed device's tracker leaves the list before it is
freed). Recon mode (`WDB_MODE=recon`) has no tracker: `AFR_DEP_INIT state=off reason=mode mode=recon`, nothing else.

**Lines** (INFO, keys append-only; `AFR_DEP_INIT`, `AFR_DEP_TOTAL`, `AFR_DEP_TOP`, `AFR_DEP_FEND` continue past the log cap):

```
AFR_DEP_INIT dev=D0 state=on reason=none mode=mirror|afr b_exec=full|record_only level=1 buffers=1 top=24 period_s=60 pos=cmd_ordinal fif=app_waits buf_bytes=lower_bound blind=descriptor_reads,bda_reads,bda_writes,buffer_uav_writes,unbarriered_uav
AFR_DEP_INIT dev=D0 state=off reason=mode mode=recon
AFR_DEP dev=D0 frame= dt_us= work= submits= submits_off= cbs= cb_render= cb_mixed= cb_xfer= cb_empty= cb_unknown= cb_both= both_query= both_ts= both_event= both_readback= cb_incomplete= cb_resubmit= w_render= w_repl= e_read_img= e_read_buf= e_rmw_img= e_rmw_buf= e_uav_img= e_uav_buf= e_over_img= e_over_buf= e_unk_img= e_unk_buf= e_units= e_wq=a,b,c,d e_rq=a,b,c,d,? p_wq=a,b,c,d e_late_early= tail_pm=|- old_odd= old_even= old_odd_img= old_even_img= win_prev= mem_repl= draws= dispatches= uav_cmds= bda_cmds= bindless_binds= push_reads= push_tmpl= open_reads= queries= timestamps= query_copies= readback_bytes= readback_cmds= fif=|- fif_block=|- mirror_rec_us= dep_rec_us= rec_cmds= submit_us= submit_b_us= present_us= dep_us= dropped_ev= unresolved= both_other=
AFR_DEP_RES dev=D0 frame= kind=img|buf id= name="..."|- bucket=read|rmw|uav|unk|old_odd bytes= wq= rq=|- age=          (WDB_AFR_REPORT=2, up to 16 per frame)
AFR_DEP_TOTAL dev=D0 why=periodic|destroy frames= empty_frames= ... top_rows= both_other=                           (P5-recon.wave1.md section 2)
AFR_DEP_TOP dev=D0 why= rank= kind=img|buf id= name= fmt= extent= mips= layers= samples= usage= bytes= live= class=xfer_only|cache|persistent|uav|unknown|transient frames_w= e_read= e_rmw= e_uav= e_over= e_unk= old_odd= old_even= edge_bytes= wq= rq= first_w= last_w=
AFR_DEP_FEND dev=D0 why=change|destroy state=found|none [sem=0x.. shape=pre|post value_minus_frame= run= sig_tid= waiter_tid=|- waits= waits_seq= waiters=] candidates=
```

The buckets (per image subresource, per memory byte segment, at the close of frame N): `read` / `rmw` are observed
dependencies (written by render in N-1, read or partially rewritten first in N), `uav` / `unk` possible ones (rewritten by a
shader without a discard; no visible event at all), `over` none, `old_odd` / `old_even` reads of render data two or more frames
old (long-lived caches: class `cache`). Positions are command ordinals, not GPU time; frames in flight is an upper bound from
the application's own waits (`fif_block` from the waits that blocked); buffer bytes are a lower bound. `tools/log2summary.py`
prints the section "AFR dependency recon" with the verdict (images only, DECISIONS item 16).

`cb_both` and `both_*` (render work run on both devices, by reason): without a results plan (mirror, `exec=both`,
`WDB_AFR_RESULTS=off`) they are Stage 2a's record-time `kCbBoth` with the log's own reason bits. Under results tracking
(section 15) `dep::on_submit` runs after P4's submit plan and takes its decision per command buffer (`afr::ResPlan::both`):
`cb_both` is then exactly `AFR_STATS cbs_both`, and the groups are P4's reasons (`both_query`: `both_query_other`,
`_probation`, `_cross`; `both_ts`: `both_timestamp`; `both_event`; `both_readback`: `both_rb_*`; the appended `both_other`:
`both_rec_full`, `both_ring_full`, `both_other`, `both_queue_overflow`). P4 counts once per reason bit, the recon once per
command buffer and group. Bench 15.12 checks the equalities.

**Frame-end detection** (an output for P8's later `token` site, `docs/stage2b/P8-latency.integration.md` 4.4; nothing acts on
it): the timeline semaphore the application waits on to learn that a frame finished on the GPU, vkd3d-proton's swapchain
completion timeline. Rule (`dep_track.h` `FrameEnd`): signalled by a batch with no command buffers, from the thread that
presents, once per frame with the value up by one, for 8 frames in a row, either in that thread's last submit before the
present (`shape=pre`: vkd3d-proton 3.x, an empty batch in the blit submit, `background/vkd3d-on-wdb.md` section 4) or in its
first submit after it (`shape=post`: older versions, a separate empty submit); `pre` wins (an application fence signalled at
the start of each frame looks like `post`). `value_minus_frame` maps a value to the 0-based present it belongs to;
`waiter_tid` is the thread that waits for it with successive values (the swapchain-sync thread), `candidates` how many
semaphores met the rule. `AFR_DEP_FEND why=change` when the answer changes, `why=destroy` at device destroy;
`Tracker::frame_end()` is the interface.

**Deviations from the spec and the wave-1 note** (the wave-1 model's are in P5-recon.wave1.md section 1):

- `cb_both` counts command buffers with `kCbRender` and `kCbBoth` (render work Stage 2a runs on both devices), the
  definition of `AFR_STATS cbs_both` (`afr_logic.h` `route_cb`), so the two agree under `exec=owner` (bench 14.4); a
  transfer-only command buffer with `kCbBoth` (an upload into readback memory) is not counted. `both_*` stay the reason bits.
- The process-wide registry is a list of live trackers, each asked to forget a released wrapper, not a map of wrappers.
- The record side knows no object descriptions (critique item 12a), so: a transfer's destination region travels in the event
  and full coverage of the mip is decided at submit; an image-to-buffer copy writes the region's texels at the source image's
  texel block (`kAuxTexels`), decided at submit; a buffer-to-image copy reads open-ended (the containing segment); a legacy
  render pass names its framebuffer once and the tracker expands its attachments (`kAuxAllAttachments`); depth / stencil clears
  of one aspect count as full; `vkCmdClearAttachments` inside a legacy render pass is not resolved; disjoint images have 0 bytes.
- `present_us` is the application's present call minus nothing (it includes A's present and any Stage 2a handover);
  `submit_us` is the submit call minus the driver calls, `submit_b_us` B's driver time.
- The why bits of `vkCmdEndQuery*` and `vkCmdResetQueryPool` are set (they are in Stage 2a's `afr both` glob, critique item 4).
- Pipeline flags (`kFlagPipeUav` 0x10, `kFlagPipeBda` 0x20) are set on every pipeline whatever the knob (one OR at creation, read
  only by the recon); `DslInfo::bindless()` (1024 or more descriptors, `MUTABLE_EXT`, or `UPDATE_AFTER_BIND_POOL`).

**Tests.** `tests/unit/test_dep_logic.cpp`, `test_dep_tracker.cpp` (the dep_history shape, frame-end detection, the
destroy-time table, region coverage); `gen.py --check` (every generated `vkCmd*` has a `dep` directive); `wdb_smoke
dep_history` (DEP_EXPECT per frame from frame 4, `tools/dep_expect_check.py`); step 14 of `scripts/test-afr-lavapipe.sh`;
configurations `report` / `afr_report` of `scripts/test-vkd3d-lavapipe.sh`; the recon mode of `wdb_record_bench`
(`background/record-cost.md` section 11); kit step `dep_recon` of `run_stage2.sh` (`AFR_RUNBOOK.md`).
## 15. Stage 2b: results from the device that did the work (ARCH D5; package P4, as built)

Spec `docs/stage2b/P4-results.md`, its critique and `P4-results.integration.md` (the pure core, `afr_results_logic.h` and
`afr_results_ring.h`, unit-tested in `tests/unit/test_afr_results.cpp`); the ruling on queries in `DECISIONS.md`. The layer
side is `afr_results.cpp` / `afr_results.h`, with hooks in `sync.cpp`, `memory.cpp`, `cmdbuf.cpp`, the generated code and the
present thread.

**When.** Results tracking runs on a device whose AFR is on at creation with `exec=owner`, `WDB_AFR_XFER=on` (the skipping
device must replay query resets and empty begin / end pairs, ruling) and `WDB_AFR_RESULTS=auto`. Mirror mode, `exec=both`
and `WDB_AFR_RESULTS=off` keep Stage 2a: every hook notes exactly Stage 2a's `kCbBoth` (plus an informational why bit in
`CbState::afr_why`), nothing is paired, the only new line is `AFR_RESULTS_INIT` (afr mode only).

**Record time** (A's pass, no lock). Codegen directives `afr_query`, `afr both_timestamp`, `afr both_event`, `afr_read` and
the `shared_host` readback hooks (`mirror.py AFR_RB_ARGS`):
- a command on a covered query pool (occlusion, pipeline statistics, transform-feedback stream, primitives generated, mesh
  primitives generated; timestamps only under `WDB_AFR_TS=raw`) is recorded in the command buffer's `AfrCbRec` instead of
  setting `kCbBoth`; other pools, timestamps and events keep `kCbBoth` with their reason;
- a transfer into a `kFlagHostRead` buffer bound to a paired allocation records its exact bytes (footprints of copies, image
  copies by format, fills, updates, markers, query copies); anything the layer cannot size, an unpaired or shadowed
  allocation, or a storage descriptor naming readback memory (checked at bind and again at submit) keeps `kCbBoth`;
- GPU reads of paired readback memory by A (transfer sources, vertex / index / indirect buffers) are remembered per
  allocation.

**Pairing** (`memory.cpp`). A readback- or refused-class allocation is mapped whole on A and on B at `vkAllocateMemory`; the
application's map returns the layer's A mapping (`MIRROR_MEM_ALLOC ... rb_paired=<0|1>`). Image formats are kept in the image
wrapper for the image-copy footprints (swapchain images have none: such copies stay `kCbBoth`, `both_rb_unsized`).

**Submit** (`results_plan`, under `ResDev::mu`, after B's queue mutex when the route holds it). Submit-time reasons
(probation of a pool's first two frames, `Cross` pools, a full ring, a queue without a record slot, a readback writer whose GPU
reader is later in the same submit, a set written after its bind) force a command buffer onto both devices for both halves
alike (`BuildStats::force`). Each command buffer's query uses set the per-query owners (full variants only; an xfer
execution never owns a query); a command buffer whose full variant runs on B alone and writes readback ranges or ends /
resets covered queries gets a record. After B's submit an empty B batch with a layer fence follows on the same queue and
the record is committed; a B half not sent drops it (`AFR_RB_LOST`). Before A's half, B-only readback writes of earlier
submits that A's GPU reads now are waited for (bounded) and copied.

**Delivery.** B's bytes are copied into A's mapping before the application's call returns at every point where it can
learn the work finished: `vkWaitForFences`, `vkGetFenceStatus`, `vkWaitSemaphores*`, `vkGetSemaphoreCounterValue*`,
`vkQueueWaitIdle`, `vkDeviceWaitIdle` (Final copies). Opportunistically (Provisional, copied again at the Final point):
every present and acquire, after the handover's B wait (Stage 2a) or the present thread's, `vkGetEventStatus` returning SET,
and the start of every plan. Later writes to the same bytes mask older records at plan time, so a copy never overwrites
newer bytes.

**Queries.** `vkGetQueryPoolResults` is hand-written: a covered pool's range is split into runs by owner; A runs go to A, B
runs to B after the submit that ran them is proven finished on B (never `WAIT` on B, never B's availability as evidence;
`WAIT` reads are bounded by `WDB_WAIT_LIMIT_MS`, then D1); a B run of a read without `WAIT` that is not proven finished
answers `VK_NOT_READY` (availability 0); queries whose B execution can never arrive (B degraded) answer zeros (`q_lost`).
`vkResetQueryPool*` sets the owners back to none.

Log lines (fields are only ever appended; `AFR_RESULTS`, `AFR_RESULTS_INIT` and `AFR_BOTH_REASON` continue past the log cap):

- `AFR_RESULTS_INIT dev=D<n> results=<on|off> reason=<on|knob_off|exec_both|afr_off|no_afr|xfer_off> ts=<both|raw> late=<0|1> ring_recs=<n> ring_ranges=<n> marks=<n>`
  (INFO, once per afr device).
- `AFR_RESULTS why=<periodic|forced|destroy> results=on` followed by the counters of `afr_results_logic.h
  WDB_AFR_RES_FIELDS` in that order (INFO, after every `AFR_STATS` of a device with results tracking; process-wide):
  `pairs pair_fail res_cbs_b rb_recs rb_ranges rb_bytes rb_delivered rb_delivered_bytes rb_masked_bytes rb_lost
  rb_dropped_freed rb_no_fence rb_mark_overflow rb_mask_overflow rb_undelivered rb_flush_wait rb_flush_status rb_flush_sem
  rb_flush_idle rb_flush_present rb_flush_event rb_flush_poll rb_copy_us_max q_pools q_ends_b q_get q_get_b q_get_split
  q_wait_b q_poll_b q_wait_b_us_max q_lost q_cross_pools q_cross_glitch both_timestamp both_event both_query_other
  both_query_probation both_query_cross both_rb_unpaired both_rb_shadow both_rb_unsized both_rb_storage both_rec_full
  both_ring_full both_other both_queue_overflow rb_provisional rb_recopy rb_reserved_delivered rb_fence_timeout
  rb_gpu_read_sync rb_flush_gpu_read q_desync both_rb_gpu_read res_no_slot rb_deps_all res_oom`. `both_*` count render command buffers run on
  both devices under an owner route, once per reason; `rb_undelivered` is a gauge; `*_us_max` are maxima.
- `AFR_BOTH_REASON dev=D<n> reason=<r> cmd=<the first command, process-wide, that noted the reason, or ->
  object=0x<command buffer> name=-` (INFO, first time per device and reason).
- `AFR_RB_PAIR_FAIL alloc=<id> type=<i> size=<n> side=<a|b> vk=<r>` (WARN once per process, DEBUG after).
- `AFR_RB_LOST dev=D<n> seq=<s> records=<n> reason=<b_unusable|b_submit>` (WARN once per device, DEBUG after).
- `AFR_RB_REC dev=D<n> seq=<s> q=<slot> kind=b fence=<0|1>` (DEBUG, per committed record).
- `AFR_QUERY_CROSS dev=D<n> pool=0x<h> type=<VkQueryType> why=<record|submit>` (INFO, once per pool).
- `AFR_QUERY_LOST dev=D<n> pool=0x<h> first=<q> count=<n> wait=<0|1>` (WARN once per device, DEBUG after).
- `AFR_RESULTS_PLAN_ERROR dev=D<n> seq=<s>` (ERROR; expected never).
- `AFR_TEST_BREAK kind=<copyin_no_wait|write_after_present|present_no_acquire_wait> frame=<f> image=<i>[ vk=<VkResult>]` (WARN,
  once per process; only under `WDB_TEST_AFR_BREAK`, SANITIZE.md 4.2: the deliberate fault was made).

### 15.1 Invariants added

- F16. A query's results are read from the device(s) that ran its last End (or Reset) in full; under the ruling the device
  that skipped a frame always holds an available, meaningless value, which is never read as an answer.
- F17. Before a hooked wait / status / idle call returns success, every readback range written by B-only work that the call
  proves finished is in A's mapping, except bytes a later submission writes (masking). No copy writes bytes a later
  submission wrote.
- F18. With results off (mirror, `exec=both`, `WDB_AFR_RESULTS=off`) classification, routing, mappings and statistics are
  Stage 2a's; the only new output is `AFR_RESULTS_INIT` in afr mode. Exception since Stage 2b P10 (section 16, ruling 27):
  while `WDB_CACHED_SRC=auto` and B executes work, readback and refused allocations are mapped whole on A and B as here, and
  buffers bound there get the `BufExt` naming their bytes, in every mode.
- (Stage 2b P10) A command buffer that writes readback memory and later reads the same allocation on the GPU (a transfer
  source, vertex / index / indirect buffer) runs on both devices under an owner route (`both_rb_gpu_read`): the other
  device's xfer variant would run the read without the write, which never goes into a variant (P3 5.5). Found by
  `afr_cached_upload`'s copy through a buffer that lavapipe puts in readback memory.

### 15.2 Known limits

- Writes into readback memory through buffer device addresses or storage descriptors that are not visible at bind or submit
  are not recorded (R2); the storage-descriptor rule covers `STORAGE_BUFFER{,_DYNAMIC}` in sets and pushes, not storage texel
  buffers nor descriptor update templates pushed with `vkCmdPushDescriptorSetWithTemplate*`.
- `vkGetEventStatus` is an opportunistic point only (objection 3).
- Multiview occlusion queries use one query per view; the layer records one (R5).

Tests: `tests/unit/test_afr_results.cpp` (the core), `test_mirror_unwrap.cpp` (the why bits with results off); bench step 15
of `scripts/test-afr-lavapipe.sh` on the `afr_dep_*` scenarios (also under `--twin`); `scripts/afr-dep-baseline.sh`.

## 16. Stage 2b: CPU-written cached memory reaches B (DECISIONS ruling 27; package P10, as built)

Readback-class memory (HOST_CACHED, and refused types) is mapped by the application straight from A; B's copy is private.
D3D11 STAGING resources live there (DXVK), so a game that uploads through STAGING plus a copy gave B stale texels. P10
copies the bytes such uploads read, at submit, from A's mapping to B's. No shadow, no dirty tracking.

- Who: every device whose B executes work when it is created (`MIRROR_MEM_INIT cached_src=1`: mirror `b_exec=full`, afr with
  any `exec`), unless `WDB_CACHED_SRC=off`. A record-only B gets nothing (and a B that later turns record-only, a refused BDA
  replay, gets nothing from then on). The allocation is mapped whole on A and B at `vkAllocateMemory` (P4's pairing, section
  14; `MIRROR_MEM_ALLOC rb_paired=1`), and the application's `vkMapMemory` returns the layer's A mapping.
- Record: in A's pass of `vkCmdCopyBuffer{,2,2KHR}` and `vkCmdCopyBufferToImage{,2,2KHR}` (codegen `CSRC_ARGS` in
  `codegen/mirror.py`) a source buffer with `kFlagHostRead` bound to a paired allocation lists its bytes in the command
  buffer's list (`cached_src_logic.h`, `CbEntry::csrc`, owned and kept across resets): a copy's `srcOffset` / `size`, a
  buffer-to-image region's footprint (P4's `fp_buffer_image_copy` with the image's format; one hull per region). More than
  16 regions, or a footprint that cannot be computed: the buffer's whole bound range. Ranges of one allocation merge when
  they overlap or touch; the list holds 64, then takes the hull of the same allocation, then loses the range
  (`cached_lost`, WARN once). `vkCmdExecuteCommands` merges the secondaries' lists into the primary.
- Submit: `sync.cpp submit_impl`, after `mem_pre_submit` and P4's plan (whose waits bring A's copy of earlier B-only readback
  bytes up to date), before either half is built, whenever this submit has a B half: every listed range of every submitted
  command buffer is copied from A's mapping to B's (`memcpy`), then flushed on B when B's type is not coherent
  (`WDB_TEST_MEM=noncoherent` exercises it). Whatever variant B then runs (full or xfer) reads the CPU's bytes. No heap; one
  pass over the submit's command buffers when no range is listed.
- GPU-written bytes are not copied. The readback-write hooks (P4's `afr_rb_*`, reached whenever the device copies cached sources)
  also list each command's written bytes in the command buffer (`List::w`, 16, then the hull of the same allocation, then
  `cached_lost`). A source read after a write of the same bytes in the same command buffer is cut at record time. At submit,
  in batch order, each command buffer's sources are first cut by the allocation's live marks, then its own writes become marks
  (`cached_src_logic.h Marks`, 8 per allocation, then the whole allocation) carrying the submit's sequence. A mark lives until a
  host wait that began after its submit returns done on A (`vkWaitForFences` waiting for all or for one fence, a successful
  `vkGetFenceStatus`, `vkWaitSemaphores` for all or one, `vkQueueWaitIdle`, `vkDeviceWaitIdle`; `mem_host_sync_begin/done`).
  Until then A's bytes there may predate A's own write, while B already ran (mirror) or holds (a B-only P4 record) the GPU's
  bytes; the CPU may legally rewrite them only after such a wait, which ends the mark.
- Counters: `MIRROR_MEM` / `MIRROR_MEM_TOTAL` `cached_*` (docs/MIRROR_LOG_FORMAT.md), with `cached_gpu_skipped` and
  `cached_unpaired_allocs`.

### 16.1 Known limits

- Draws and dispatches that read CPU-written cached memory in place (vertex, index, uniform or storage buffers) are not
  covered (ruling 27). On lavapipe every host-visible allocation is HOST_CACHED, and DXVK writes its constant buffers in
  place (DEFAULT ones updated with `UpdateSubresource` too: DXVK 2.6 maps any host-visible buffer directly, `d3d11_buffer.cpp
  DetermineMapMode`), so dxvk_tri still needs `WDB_TEST_MEM=shadow_cached` for correct B frames there (DXVK bench 6.2). On a
  discrete GPU those buffers ask for `HOST_VISIBLE | HOST_COHERENT` without `HOST_CACHED` and are upload class (shadowed).
- The GPU-written exclusion is a proxy for "A finished the write": any host wait that began after the writing submit and
  returned done ends a mark, even one on an unrelated, older fence (the layer does not record which submit a fence covers). A
  transfer that then reads those bytes before A's write finished (GPU to GPU with an unrelated wait in between) still gets A's
  bytes on B. GPU writes the layer does not list (shader storage writes into readback memory, `kWhyRbStorage`) are not
  excluded. Exclusion is per byte range, not per buffer: a per-buffer exclusion was tried and dropped, because DXVK
  suballocates its STAGING buffers, readback and upload slices alike, from shared `VkBuffer`s. A widened range (a hull) still
  copies the CPU's bytes of other buffers between its ranges; GPU-written ones among them are cut by the marks.
- Memory the CPU writes is copied only when a transfer reads it; nothing else reaches B (e.g. indirect arguments written
  by the CPU into cached memory).

Tests: `tests/unit/test_cached_src.cpp` (the list); `scripts/test-afr-lavapipe.sh` step 16 (`afr_cached_upload` in mirror,
exec=both + verify, owner ab and b, non-coherent sides; `afr_mixed` and `afr_secondary` without `WDB_TEST_MEM`; the
`WDB_CACHED_SRC=off` negative control); `scripts/test-dxvk-lavapipe.sh` step 8 and 6.2 (DXVK's STAGING upload ranges copied).

## 17. Stage 2b: dependency synchronisation (ARCH D7; package P6, first runtime cut, as built 2026-11-18)

Without it a frame that reads what the previous frame wrote (accumulation buffers, temporal history, ping-pong targets)
renders wrongly under `exec=owner`: each device holds only every second frame's results. This first cut is the profile-driven
path of `docs/stage2b/P6-depsync-audit.md`, wired more simply than its integration note lays out (section 17.3). Code:
`src/layer/mirror/afr_depsync.{h,cpp}`, pure decisions `afr_depsync_logic.h` (tests `test_afr_depsync_logic.cpp`); the profile
parser and matcher are P6's pure core (`afr_dep_profile.h`). Nothing exists, runs or logs unless `WDB_AFR_PROFILE` is set (F14).

### 17.1 What it does

1. `WDB_AFR_PROFILE=<path>` is parsed once per instance (`AFR_PROFILE`). At device creation in afr mode, `exec=owner`, AFR on
   and a transport present, a profile with at least one `policy=transfer` rule gives the device its state (`AFR_DEP_INIT`).
2. `vkCreateImage`: the image's signature and ordinal (`image_sig`, `next_ord` per signature) are matched against the profile
   with an empty name (`match_image`). A `policy=transfer` image gets `TRANSFER_SRC | TRANSFER_DST` added to its usage on both
   devices and, after the creates, two transport channels (`xfer::create`, client `dep`, one per direction, one slot each):
   `AFR_DEP_IMAGE state=tracked`. A channel the transport refuses leaves the image untracked (`state=refused`).
3. Recording (A's pass, the generated `vkCmd*` while `CbState::dsync` is set): image barriers on a tracked image
   (`vkCmdPipelineBarrier{,2,2KHR}`, `vkCmdWaitEvents{,2,2KHR}`), legacy render pass instances whose framebuffer holds a
   tracked image's view, and the notes of secondaries at `vkCmdExecuteCommands` note, inline in the command buffer's state (8
   notes, no heap), the layout the recording leaves it in.
4. Submit (`submit_impl`, beside the recon's `on_submit`): the notes are applied in batch order to each image's logical layout;
   a render pass note resolves framebuffer -> view -> image and the attachment's `finalLayout`.
5. Present (`present_afr`, right after `begin_present`, before the handover): when the next frame belongs to the other device
   (`pattern_owner(f + 1) != owner`), every tracked image with a known layout goes from the owner to the other device: the owner
   copies it out (`xfer::record_produce`, from and back to its logical layout, ALL_COMMANDS / MEMORY_WRITE source scope) on its
   half of the present queue (A: the A queue's mutex; B: the timed B-queue lock, `b_usable()` re-checked, `BSanctioned`), the
   CPU waits for that fence (bounded, `WDB_WAIT_LIMIT_MS`), `xfer::host_step`, then the other device copies it in
   (`record_consume`, from UNDEFINED into the owner's layout) and the CPU waits again. Every later submit of the next frame
   therefore follows the copy-in. A failed step logs `AFR_DEP_FAIL` and turns AFR off (`AFR_OFF reason=dep_transfer`).

### 17.2 Knobs and lines (appended)

| Knob | Default | Meaning |
|---|---|---|
| `WDB_AFR_PROFILE` | unset | Path of the rule file (P6 spec section 4). Unset: nothing tracked or copied. |

```
AFR_PROFILE state=ok path=<p> rules=<n> recon=<n> default=<policy|none> errors=<n> name_rules=<0|1> transfer=<0|1>   INFO
AFR_PROFILE state=error reason=<unreadable|fatal reason> path=<p>                                                   ERROR
AFR_PROFILE_ERROR line=<n> reason=<r> text="<t>"                                       WARN, at most 64
AFR_DEP_INIT dev=D<n> tracking=<0|1> transfers=<0|1> wait=cpu sync=present reason=<ok|afr_off|exec_both|no_transport|no_transfer_rule>   INFO
AFR_DEP_IMAGE dev=D<n> state=tracked sig=<sig> ord=<n> line=<profile line> policy=transfer bytes=<slot bytes> rung=<rung>   INFO
AFR_DEP_IMAGE dev=D<n> state=refused sig=<sig> ord=<n> line=<n> step=<transport step> vk=<VkResult>               WARN
AFR_DEP_SYNC dev=D<n> frame=<f> from=<a|b> to=<a|b> images=<n> bytes=<n> us=<wall time of the whole transfer>     DEBUG, per present
AFR_DEP_FAIL dev=D<n> frame=<f> step=<a_command_pool|...|record_produce|submit|wait|host_step|record_consume|b_queue_lock|fence_lost> from= to= images= vk=   WARN
AFR_DEP_NAME dev=D<n> name="<n>" tracked=0 why=name_too_late                                                       DEBUG
AFR_DEP_SYNC_TOTAL dev=D<n> tracked= refused= syncs= images= bytes= bytes_per_sync= us_avg= us_max= fails= skip_same_owner= skip_no_images= skip_layout= overflow= skip_cap=   INFO, at destroy
```

`skip_layout` / `skip_cap` count images left out of a due transfer (layout unknown; more than 64 tracked images).

`AFR_OFF reason=dep_transfer` is appended to the off reasons. The transport's own `AFR_STATS xfer_*` counters include these
channels (`AFR_XFER_CHANNEL client=dep`).

### 17.3 Departures from the spec and its integration note, and what is not built

- **Sync at present, CPU-ordered.** The spec's bridge thread, per-queue `t_in` timelines, `JoinBook`, `TimelineBook`, ticket
  rings, pending copy-ins claimed by the reader's prelude and `WDB_AFR_DEP_WAIT=gpu` are not wired. The whole transfer runs in
  the application's present call and the CPU waits for both copies. Correct, and simple to reason about, but it serialises the
  owner's frame end with the reader's frame start (the bytes and the time it costs are in `AFR_DEP_SYNC` / `_TOTAL`).
- **`when=written`**: built in the second cut (17.5) when the recon runs; without it every tracked image is transferred at every
  owner change (`when=always` behaviour). `policy=replicate`, `discard`, `tolerate` change nothing yet.
- **One queue**: the copy-out is queue-ordered after the frame's work only on the present queue. Work on other queues
  (async compute writing a history) is not ordered (the spec's `afr_accum_mq` case).
- **Names**: an image is matched at creation without a name; a name rule cannot select it later (`name_too_late`, logged).
- **Layouts**: barriers and legacy render pass `finalLayout` only (`vkCmdExecuteCommands` appends the secondaries' notes),
  and more than 8 notes in one recording make every tracked image's layout unknown (skipped, `skip_layout`, `overflow`).
  `vkGetDeviceImageMemoryRequirements` is not edited with the added usage (DECISIONS 19).
- **Not built**: (the recon-driven automatic selection is built in the second cut, 17.5; the audit, `WDB_AFR_AUDIT*`, spec 3.7, is built since: section 18) `KeyState` outside afr mode,
  `kCbReplicate`, the copy plans with regions for mips and layers beyond what the transport's shape plans.

**Buffers (ruling 60, 2026-11-19).** The dependency synchronisation copies images only. Buffers that the GPU writes and a
later frame reads are kept equal instead by running the command buffers that write them on both devices (section 5.4,
`WDB_AFR_BUFWRITE=both`), and the audit compares them (18.5). Copying buffers at a change of owner, as images are copied, is not
built: it needs the buffers each frame writes (the registry of 18.5 knows storage buffers, not texel buffers or device-address
writes) and their written ranges.

### 17.4 Measured (2026-11-18)

Exec=owner, pattern ab, `WDB_SMOKE_SELFCHECK=0`, a profile `image usage_has=color_attachment policy=transfer`; B frames compared
with `AFR_EXPECT` (one count per channel). RTX 5080, one card as both devices (`WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full`,
transport rung dmabuf):

| Scenario, size, frames | Without profile: bad B frames | With: bad | Bytes per sync | Sync time avg / max | App present p50 without / with |
|---|---|---|---|---|---|
| afr_dep_accum 320x240, 30 | 15 / 15 | 0 / 15 | 307 200 | 746 / 2377 us | |
| afr_dep_pingpong 320x240, 30 | 15 / 15 | 0 / 15 | 614 400 (2 images) | 262 / 675 us | |
| afr_dep_accum_rp 320x240, 30 | 15 / 15 | 0 / 15 | 307 200 | 227 / 617 us | |
| afr_dep_mixed 320x240, 30 (no dependency) | 0 / 15 | 0 / 15 | 0 (nothing tracked) | | |
| afr_dep_accum 1280x720, 120 | 60 / 60 | 0 / 60 | 3 686 400 | 379 / 1289 us | 64 / 512 us |
| afr_dep_pingpong 1280x720, 120 | 60 / 60 | 0 / 60 | 7 372 800 | 532 / 892 us | 64 / 1024 us |

The sync time is the whole transfer in the present call (both CPU waits included); it lands on the application's present
(`AFR_STATS app_present`), which is the cost of this cut's CPU ordering. lavapipe (bench step 19, 640x360): the same three
scenarios 15 / 15 bad without the profile, 0 / 15 with it, 921 600 bytes per image per sync.

### 17.5 Second cut: `when=written` and the automatic selection (`WDB_AFR_DEPSYNC`, 2026-11-18)

**Knob.** `WDB_AFR_DEPSYNC=off|written|auto`, default `auto` since DECISIONS ruling 54 (17.8; before: `off`, with which nothing
below runs and the first cut is unchanged). Since ruling 56 `auto` selects with the exact rule (17.9): on the RX 9070 XT +
integrated GPU pair the default costs `afr_gamelike` 54 / 60 / 68 per cent of its frame rate (no history / one history / five
cross-frame images, 2560x1440) when its render targets rest in a readable layout between frames, and 3 / 37 / 57 per cent when
they rest in an attachment layout and only the images a later frame reads are copied (17.9). `written` and `auto` turn the dependency recon on (section 14; `WDB_AFR_REPORT=1`
when it is unset, so its `AFR_DEP` / `AFR_DEP_TOTAL` lines appear too). A malformed value warns and is the default, `auto`.

**`when=written` currency.** Whenever the recon runs (either knob value, or `WDB_AFR_REPORT` set by hand) a tracked image is
copied at an owner change only when the reader's copy is stale. Per image the layer keeps the pure core's `cur` (devices holding
the newest contents, `afr_dep_logic.h` `Currency::cur`) and the layout each device's copy is in. At every present of frame `f`
(owner `o`), before the transfer decision:

- *written*: the recon's per-image write counter (`Tracker::write_seqs`: write or discard events applied to any unit) moved since
  the previous present; or the recon could not follow every submit since (an unobserved recording, dropped or unresolved
  events: a tracker-wide counter); or, for a storage image, a recording had bindless binds. All of the frame's writes are the
  owner's (exec=owner; a both-device command buffer is taken as the owner's: one transfer too many at worst).
- *layout changed*: the reader's copy is in another layout than the one the owner's frame ends in; it counts as a write only on
  an owner that holds the contents.
- `written_decision` (`afr_depsync_logic.h`) folds that with `apply_write` (C2) and asks `decide` (spec 6.1). `Transfer`: the
  image is copied; afterwards `cur |= reader` and the reader's layout is the owner's. A stale owner that wrote anyway sends its
  copy (`diverged`, counted); a stale owner that did not write sends nothing (the reader holds the contents).
- A rule's `when=always`, or no recon, makes every present a write (first-cut behaviour).

Rule of thumb: a render target written once (a baked lookup table, a static shadow map) costs one transfer; an accumulation
written every frame costs one per owner change, as before.

**Automatic selection (`auto`).** Without a profile (or for images no rule decides, `policy=none`):

- *Candidates*, decided at `vkCreateImage` because the transport's usage cannot be added later: every image with a colour,
  depth/stencil or storage usage, single-sampled, not `TRANSIENT_ATTACHMENT` (`auto_candidate`). Each gets `TRANSFER_SRC |
  TRANSFER_DST` added on both devices and is registered for layout notes (`AFR_DEP_IMAGE state=candidate`, DEBUG), but no
  channels. This is the rule chosen for promotion after creation: the usage at creation, the channels lazily.
- *Learning window*: at a present, a candidate the recon has seen rendered (`frame_of_last_render_write` of its first unit)
  gets its two channels and is synchronised like a tracked image for `kLearnFrames` (8) presents (`state=learning`, DEBUG).
  Without it the first frame that reads the image on the other device reads a stale copy, and an accumulation keeps that wrong
  result for good (measured: every B frame of `afr_dep_accum` wrong after a learn-then-sync promotion).
- *Promotion*: a candidate the recon classes `persistent` (read or partly rewritten the frame after render wrote it), `cache`
  (read two or more frames later) or `uav` (rewritten by a shader over its contents) is promoted (`AFR_DEP_AUTO state=promoted`,
  INFO) and stays synchronised. A learning image unclassed at the end of its window loses its channels (`state=dropped`,
  DEBUG); it can still be promoted later. Currency at the start: the device that rendered the frame of its last render-origin
  write holds the contents (the recon's frame index equals the AFR frame counter: both count presents from the device's first).
- Up to 64 candidates are looked at per present, round robin. Channel creation happens in the present call, once per image.
- At device destroy each promoted image (live or destroyed) is printed as a profile line (`AFR_DEP_AUTO_PROFILE`): paste the text
  after `dev=D<n> ` into a `WDB_AFR_PROFILE` file (with `version 1`) to freeze the selection. Lines name the exact signature and
  ordinal, so they hold for the same creation order.

Lines (appended; existing lines gain fields only at their end):

```
AFR_DEP_INIT ... reason=<r> depsync=<off|written|auto> currency=<written|always>
AFR_DEP_IMAGE dev=D<n> state=candidate sig=<sig> ord=<n>                                                          DEBUG
AFR_DEP_AUTO dev=D<n> image=0x<handle> state=learning reason=<recon class|none> frame=<f> sig= ord= bytes= cur=<a|b|both>   DEBUG
AFR_DEP_AUTO dev=D<n> image=0x<handle> state=promoted reason=<persistent|cache|uav> frame=<f> sig= ord= bytes= rung= cur=   INFO
AFR_DEP_AUTO dev=D<n> image=0x<handle> state=dropped reason=<recon class|none> frame=<f> sig= ord=                 DEBUG
AFR_DEP_AUTO dev=D<n> image=0x<handle> state=refused reason=<class> frame=<f> sig= ord= step=<transport step> vk=  WARN
AFR_DEP_AUTO_PROFILE dev=D<n> image sig=<sig> ord=<n> policy=transfer when=written # reason=<class>                 INFO, at destroy
AFR_DEP_SYNC ... us=<n> skipped=<images current, not copied>
AFR_DEP_SYNC_TOTAL ... skip_cap= skip_current= syncs_none= diverged= candidates= promotions= promo_refused= learning= dropped=
```

`skip_current`: images a due transfer left out because the reader was current; `syncs_none`: owner changes at which nothing was
copied. `tracked` counts images with channels (profile-tracked, learning or promoted, minus dropped).

**Not built in the second cut.** Work on other queues ordered before the copy-out (`afr_accum_mq`) is still not ordered. The
recon's writes are attributed per image, not per subresource (a partial write sends the whole image). An image whose first
render write the recon misses (bindless storage writes only) is promoted only once classed, with no learning window (its first
read on the other device is stale). `vkGetDeviceImageMemoryRequirements` is still not edited with the added usage, which under
`auto` now concerns every candidate (DECISIONS 19). The added transfer usage on every candidate may cost compression on some
drivers; not measured.

**Measured (2026-11-18).** RTX 5080, one card as both devices (`WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full`, rung dmabuf),
exec=owner pattern ab, 30 frames, `WDB_SMOKE_SELFCHECK=0`, B frames against `AFR_EXPECT`. Conditions: off (no profile, auto off),
profile (first cut), written (profile + `WDB_AFR_DEPSYNC=written`), auto (`WDB_AFR_DEPSYNC=auto`, no profile).

| Scenario 1280x720 | off: bad B | profile: bad, syncs, bytes/frame, us avg | written: bad, syncs, bytes total | auto: bad, promotions, syncs, us avg |
|---|---|---|---|---|
| afr_dep_static (new) | 15 / 15 | 0, 30, 3 686 400, 385 | 0, **1**, 3 686 400 (skip_current=29) | 0, 1, **1**, 924 |
| afr_dep_accum | 15 / 15 | 0, 30, 3 686 400, 939 | 0, 30, 110 592 000 | 0, 1, 30, 472 |
| afr_dep_pingpong | 15 / 15 | 0, 30, 7 372 800, 562 | 0, 30, 221 184 000 | 0, 2, 30, 664 |

At 320x240 the same (`afr_dep_accum_rp` too: off 15 / 15 bad, auto 0 bad, 1 promotion); `afr_dep_mixed` under auto: 0
candidates, 0 promotions, 0 bytes, 0 bad. Bytes per frame are bytes per owner change (every frame under pattern ab). The
pingpong history written by the owner and the other history's layout change both count, hence 2 images per change. Sync time is
the whole CPU-waited transfer in the application's present call, as in 17.4.

### 17.6 Third cut: the conservative rule when the recon is blind to descriptor reads (DECISIONS ruling 41, 2026-11-18)

**Why.** The recon does not see reads made through descriptor sets (`AFR_DEP_INIT ... blind=descriptor_reads`). A history
written as a render target in one frame and only sampled in the next, through a descriptor array indexed in the shader (every
Direct3D 12 game through vkd3d-proton; "bindless" native engines), shows no visible access in the next frame: the recon classes
it `unknown`, and the second cut's rule (promote `persistent` / `cache` / `uav`, below "rule=reads") never selects it. Device
B's frames are then wrong (measured below). Nothing in this section changes anything unless `WDB_AFR_DEPSYNC=auto`.

**Blind, declared.** Per device, at a present: the device is blind once the recon has applied one submit with a recording
that bound a bindless-style set (`Tracker::bindless_submits() > 0`, `dsync::blind_declared`; a bindless-style layout is a
binding of 1024 or more descriptors, a `MUTABLE_EXT` binding, or an `UPDATE_AFTER_BIND_POOL` layout, the recon's existing
`bindless_binds` test). Sticky: the counter only goes up, so a device never becomes un-blind. Descriptor buffers need no
counter of their own: the layer does not offer `VK_EXT_descriptor_buffer` (vkd3d-proton falls back to sets). Reads through
small, ordinary descriptor sets are just as invisible but do not declare blindness (ruling 41 names the bindless forms; open
item below).

*(Superseded by 17.7, ruling 44: the conservative rule is now the default on every device from the first frame; "blind" is
reported only, and the `state=rule` line below is no longer logged.)*

**The rule in use** (`dsync::rule_in_use`): `reads` until the device is declared blind, `conservative` from then on.
`WDB_TEST_DEPSYNC_RULE=reads|conservative` (test only, a WARN when set; default `auto`) forces one. When the rule changes
(at the first present after the first bindless submit) `AFR_DEP_AUTO state=rule` is logged once, and every candidate not yet
promoted is looked at again by the new rule, dropped ones included (the round-robin scan of 64 per present is unchanged; a
dropped candidate the conservative rule selects gets its channels then, without a second learning window).

**The conservative rule** (`dsync::cons_verdict`, a pure function of the recon's per-image run counts `dep::ResCounts`, which
count, for every frame after a frame in which render wrote the image, the bucket of that next frame's first visible access):

- `Select` when render wrote the image (`frames_w > 0`) and at least one such next frame's first visible access was not a full
  overwrite: a read (`e_read`, or a read of older data `old_odd` / `old_even`: `first=read`), a partial overwrite or a shader
  write over it (`e_rmw` / `e_uav`: `first=partial`), or no visible access at all (`e_unk`: `first=untouched`, which is how a
  read through a descriptor looks).
- `Skip` when every such edge so far was a full overwrite (`e_over` only: a clear of the whole image, a render pass /
  dynamic-rendering load operation `CLEAR` or `DONT_CARE` over the full render area, a copy over the whole image, a barrier from
  `UNDEFINED`; `first=overwrite`). A depth buffer or G-buffer cleared every frame is this case.
- `Wait` while there is no edge yet (render wrote it in the latest frame only), or render never wrote it (`first=unwritten`:
  uploads are replicated, not a dependency).

The candidate rule (which images get `TRANSFER_SRC | TRANSFER_DST` at creation: colour, depth/stencil or storage usage,
single-sampled, not transient), the learning window (`kLearnFrames` = 8 presents, channels from the first render write) and
`when=written` currency are those of 17.5, unchanged. So: the swapchain's own images are never candidates (not created by
`vkCreateImage`), multisampled and transient attachments are not candidates, and an image cleared or discarded at the start
of every frame is synchronised during its learning window only and then dropped (`state=dropped first=overwrite`). An image
the conservative rule selects is promoted (`state=promoted reason=<recon class> rule=conservative first=<...>`) and from then
on copied at an owner change only when the owner wrote it (an image written once is copied once).

**Measure only ("would select").** Device B only records for Direct3D 12 on one card (the application uses buffer device
addresses), so nothing can be synchronised there; under `WDB_AFR_DEPSYNC=auto` the selection still runs and is only logged:

- `WDB_MODE=mirror` with the recon on (`WDB_AFR_REPORT=1`; the owner's real-game line, vkd3d-on-wdb.md 10.7): `AFR_DEP_INIT
  ... reason=mirror ... measure=1` (`reason=mirror_no_recon`, nothing else, without `WDB_AFR_REPORT`);
- `WDB_MODE=afr` where B cannot take a transfer (AFR off at creation, e.g. `record_only`; exec=both; no transport):
  `AFR_DEP_INIT ... measure=1` with that reason.

Then: candidates are registered without any usage edit, no layout notes are taken, no channel is made, nothing is copied. A
candidate the rule selects is logged once (`state=would_promote`); at every present after which the pattern
(`WDB_AFR_PATTERN`, default `ab`) would change owner, each selected image the recon saw written since the previous present
(the `when=written` test of 17.5) counts as one transfer of its A memory size (`AFR_DEP_WOULD_SYNC`, DEBUG; totals
`would_*` in `AFR_DEP_SYNC_TOTAL`). `AFR_DEP_AUTO_PROFILE` lines are printed for would-promoted images too (`syncs=0`).

Lines (appended; existing lines gain fields only at their end):

```
AFR_DEP_INIT ... audit=<n> rule=<reads|conservative> rule_knob=<auto|reads|conservative> measure=<0|1>   (rule: as at creation)
AFR_DEP_INIT dev=D<n> tracking=<0|1> transfers=0 wait=cpu sync=present reason=<mirror|mirror_no_recon> depsync=auto currency= audit=0 rule= rule_knob= measure=<1|0>   INFO, WDB_MODE=mirror
AFR_DEP_AUTO dev=D<n> state=rule rule=<reads|conservative> frame=<f> blind=<0|1> bindless_submits=<n> knob=<k>   INFO, when the rule changes
AFR_DEP_AUTO ... state=promoted ... cur=<c> rule=<r> first=<read|partial|untouched|class>
AFR_DEP_AUTO ... state=dropped ... ord=<n> rule=<r> first=<overwrite|none|unwritten|class>
AFR_DEP_AUTO dev=D<n> image=0x<h> state=would_promote reason=<recon class|none> frame=<f> sig= ord= bytes=<A memory size> rule= first=   INFO, measure only
AFR_DEP_WOULD_SYNC dev=D<n> frame=<f> from=<a|b> to=<a|b> images=<n> bytes=<n> first=0x<first image> rule=<r>   DEBUG, measure only
AFR_DEP_AUTO_PROFILE ... # reason=<class> first=<f> syncs=<copies made>
AFR_DEP_SYNC_TOTAL ... dropped= rule=<r at exit> blind=<0|1> blind_frame=<f|-1> sel_reads=<n> sel_conservative=<n> measure=<0|1>
                   would_owner_changes=<n> would_syncs=<n> would_images=<n> would_bytes=<n>
```

`first=class` marks a choice made by `rule=reads` (the recon's class). `sel_reads` / `sel_conservative` count promotions (or
would-promotions) made by each rule.

**Tests.** `test_afr_depsync_logic.cpp` (the knob, `blind_declared`, `rule_in_use`, `cons_verdict` on a ping-pong history, a
G-buffer, a static image, each non-overwrite bucket). `wdb_smoke afr_dep_bindless` (needs `WDB_SMOKE_BINDLESS=1`: descriptor
indexing on, buffer device addresses off, so that B can execute on one card; a SKIP with the reason otherwise): two history
images in `GENERAL`, frame k samples last frame's through a 1024-element, partially bound, update-after-bind combined image
sampler array indexed by a push constant and renders into the other, ordering by global memory barriers only (no command names
the history it reads); a half-size G-buffer cleared over its whole area at the start of every frame and a quarter-size image
rendered once in frame 0, both sampled through the array and added (black) into the history; pixels as `afr_dep_pingpong`.
Lavapipe bench (`scripts/test-afr-lavapipe.sh` step 19.8-19.12, 20.4-20.5; 19.5 and 19.7 check `rule=reads` stays for the
three existing scenarios and `afr_dep_static`).

**Measured (2026-11-18).** Lavapipe, 640x360, 30 frames, exec=owner pattern ab, `WDB_SMOKE_SELFCHECK=0`:

| Run | B frames bad | Selected | Syncs, bytes | Notes |
|---|---|---|---|---|
| 19.8 `rule=reads` forced | 11 / 15 | nothing promoted | 8 (learning only) | blind=1 blind_frame=0; first bad frame after the window |
| 19.9 auto (conservative) | 0 / 15 | 2 histories + static, `first=untouched` | 30, 29 548 800 | G-buffer dropped at frame 8, `first=overwrite` |
| 20.4 / 20.5 audit (`WDB_AFR_AUDIT=4`) | | | | conservative: 7 / 7 ok; reads: 5 / 7 mismatch, `stale_propagated` on the histories |

RTX 5080, one card as both devices (`WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full`, rung dmabuf), `afr_dep_bindless`
1280x720, 120 frames:

| Run | B frames bad (of 60) | Promotions | Syncs | Bytes per sync | Sync time avg / max |
|---|---|---|---|---|---|
| `WDB_TEST_DEPSYNC_RULE=reads` | 53 (first bad: frame 9) | 0 (4 dropped after learning) | 8 | | |
| auto, conservative | 0 | 3 (2 histories, static: `syncs=60, 60, 1`) | 120 | 3 749 760 | 390 / 985 us |

`d3d12_tri --history on` through Proton 9.0 (vkd3d-proton), `WDB_MODE=mirror WDB_AFR_REPORT=1 WDB_AFR_DEPSYNC=auto`
(`run_translate_hw.sh` configuration `measure`), 300 frames at 256x256, measure only: blind from frame 0 (`bindless_submits=1`
at the first present). Conservative: would-promoted the 16x16 history target (`first=read`, the recon sees it read in 295
edges), the three 256x256 DXGI back buffers vkd3d-proton blits to the swapchain (`first=untouched`: an over-selection, below),
and a 1x1 image written once; `AFR_DEP_WOULD_SYNC` at 298 of 300 owner changes, each with the history (1 024 bytes), including
frames 64, 128, 192 and 256 (263 168 bytes each: history + one back buffer); 78 161 920 bytes over 300 frames (0.26 MB per
frame). With `rule=reads` forced (`measure_reads`): the history only, 1 024 bytes per owner change.

**Open (third cut).**

- *Read then fully overwritten in the same frame.* A history sampled through a descriptor and then cleared or fully
  overwritten in the same frame (the d3d12_tri reset frames; a TAA that reads its history by SRV and writes a fresh one in place)
  has `over` as the first visible access of every later frame: the conservative rule skips it, as ruling 41 states. In
  d3d12_tri the history is selected anyway (its other frames show visible reads, `first=read`), and once selected it is copied
  at every owner change it was written, the reset frames included. An image that is only ever read that way is not selected.
- *Over-selection* (DXGI back buffers: resolved by 17.7, ruling 43; Proton 9.0's vkd3d-proton presents by a full-screen draw,
  not a blit). Images written in one frame and left untouched in the next are selected although nothing may read them:
  vkd3d-proton's DXGI back buffers (written every third frame, blitted to the swapchain in the same frame; 256 KiB per owner
  change at 256x256, about 33 MB at 3840x2160), and in general any render target written every other frame. The swapchain
  exception covers only the Vulkan swapchain images; telling a DXGI back buffer apart would need the recon to see vkd3d-proton's
  blit read (its own descriptor set). The audit (`WDB_AFR_AUDIT`) cannot see an unneeded transfer; the frozen
  `AFR_DEP_AUTO_PROFILE` lines let a user drop one.
- *Small descriptor sets* (resolved by 17.7, ruling 44: the conservative rule is the default). Reads through ordinary
  (non-bindless) sets are equally invisible but do not declare blindness: an engine that samples its history through a small
  set keeps `rule=reads`.
- `AFR_DEP_INIT rule=` is the rule at creation (blindness is only known at the first present); the rule in use is in
  `AFR_DEP_AUTO state=rule` and `AFR_DEP_SYNC_TOTAL rule=`.

### 17.7 Fourth cut: the conservative rule by default, presented images (DECISIONS rulings 44 and 43, 2026-11-18)

Nothing here changes anything unless `WDB_AFR_DEPSYNC=auto` (or its measure-only form, 17.6).

**Ruling 44: the default on every device.** The recon never sees a read made through a descriptor, in any binding form: not
only vkd3d-proton's bindless arrays but the one-descriptor sets of DXVK and native engines too. So `WDB_AFR_DEPSYNC=auto` uses
the conservative rule from the first frame on every device (`dsync::rule_in_use(knob)`: `conservative` unless the test knob
`WDB_TEST_DEPSYNC_RULE=reads` forces the old rule; `conservative` and `auto` mean the same). It is combined with what the
recon does see: a candidate is selected when `cons_verdict` selects it OR the old rule would (its recon class is `persistent`,
`cache` or `uav`, `first=class`; `dsync::rule_selects`), so nothing the old rule promoted is lost. Blindness (17.6's bindless
declaration) is still detected and reported (`AFR_DEP_AUTO state=blind`, once; `AFR_DEP_SYNC_TOTAL blind= blind_frame=`) but
chooses nothing. `WDB_TEST_DEPSYNC_RULE`, `WDB_TEST_AFR_BREAK` and `WDB_AFR_DEPSYNC_PRESENTED` are in the layer's list of known
variables (no "unknown environment variable" line). `sel_reads` now counts selections made on something the recon saw
(`first=read|partial|class`), `sel_conservative` those made on "untouched" alone (`first=untouched`).

The conservative verdict, in order (`dsync::cons_verdict(counts, sync_presented)`; counts per image over the run so far):

1. render never wrote it (`frames_w == 0`): Wait, `first=unwritten` (uploads are replicated; no learning window opens);
2. some later frame's first visible access was a read, or a read of older data: Select, `first=read`;
3. ... a partial overwrite or a shader write over it: Select, `first=partial`;
4. some later frame left it untouched (`e_unk`), and the image is PRESENTED (below) and `WDB_AFR_DEPSYNC_PRESENTED` is not
   `sync`: Skip, `first=presented`;
5. some later frame left it untouched: Select, `first=untouched`;
6. every later frame's first visible access was a full overwrite: Skip, `first=overwrite`;
7. no later frame yet: Wait.

Then, unchanged from 17.5 / 17.6: the candidate rule, the 8-present learning window (a candidate render wrote is synchronised
from its first write until the verdict selects it or the window ends), `when=written` currency, the 64-per-present scan (a
skipped or dropped candidate is looked at again at every scan, so one later frame that changes its counts promotes it then).

**Ruling 43: presented images.** `dep::ResCounts::frames_pres` counts the frames in which render wrote the image AND that same
frame presented it; `dsync::presented(c)` is `frames_w > 0 && frames_pres == frames_w`: every frame that wrote it so far
presented it (one frame that writes it without presenting it ends that for good). "Presented in a frame" is decided by the
tracker (`Tracker::apply_one` and the frame close), from the writes of the frame's presentation images (the images of a real
`VkSwapchainKHR`, `ImageDesc::swapchain`: never candidates themselves), in submit order, two signals:

- **copy signal** (sure): a transfer write into a presentation image (`vkCmdCopyImage*`, `vkCmdBlitImage*`,
  `vkCmdResolveImage*`: a `Write` with `kEvDerived`, right after its source's `kEvXferSrc` read) marks the SOURCE image
  presented in that frame. vkd3d-proton of Proton Experimental (vkd3d-1.1-5704) and GE-Proton11-11 (vkd3d-1.1-5656) present this
  way: `MIRROR_DROPS ... vkCmdBlitImage:missing_on_B=300` in a 300-frame run, one blit into the swapchain image per frame.
- **structural signal** (a heuristic: used because the read is invisible): a non-transfer write of a presentation image (a
  render pass / dynamic rendering store: a draw into it) marks the image the frame's render writes went to JUST BEFORE it,
  provided no other image is render-written after it up to the frame's close (any later render write cancels it; transfer
  writes into the swapchain image never use this signal). vkd3d-proton of Proton 9.0 (vkd3d-1.1-4308) presents this way: a
  full-screen draw that samples the back buffer through its own descriptor set (`MIRROR_DROPS ... vkCmdBeginRendering:
  missing_on_B=300 vkCmdDraw:scope_suppressed=300`, no blit). How sure: it is right for a swapchain blit-by-draw that comes
  right after the back buffer's last write, which is how a DXGI-style present works (the measured runs below: the back
  buffers are marked on Proton 9.0 as on the two blit-based Protons); it is wrong when an engine draws its own final pass into the swapchain
  image sampling an image OTHER than the last one it rendered (e.g. it renders a UI overlay image last but composites the scene
  colour): then the overlay image is marked presented and the scene image is not (no harm: the scene image is then judged as
  before, and a wrongly "presented" overlay is still selected by any seen read). The one harmful case is the ruling's accepted
  risk: an image that is both the last rendered before the present draw and sampled by the next frame through a descriptor (a
  previous-frame back buffer read by a sequential flip-model game): it is not selected, B's frames show it, the audit names it,
  `WDB_AFR_DEPSYNC_PRESENTED=sync` is the escape hatch. Not tried: a draw into the swapchain image whose pass visibly reads an
  image (an input attachment) is covered only by the structural signal.

A presented image the verdict skips is logged once (`AFR_DEP_AUTO state=presented`); in AFR it keeps its learning window (it is
synchronised for 8 presents, then dropped with `first=presented`), in measure-only mode it is never would-promoted. At every
owner change after its owner wrote it (the `when=written` test) it counts as one transfer not made: `presented_saved_syncs`,
`presented_bytes_saved` (A's memory size), `presented_mb_saved` in `AFR_DEP_SYNC_TOTAL`. A SEEN read in a later frame still
selects it (`afr_dep_pingpong` and `afr_dep_accum` blit / copy their history to the swapchain image and read it the next frame:
`first=read`).

**The one known blind case: in-place rewrite.** A history only sampled through a descriptor and fully overwritten IN THE SAME
FRAME (sampled into a scratch image, then the history is cleared and redrawn from it; an SRV-only TAA that rewrites in place)
has a full overwrite as the first visible access of every later frame: the conservative rule skips it (`first=overwrite`) and
device B's frames are wrong. It is not solved (ruling 41 accepts it). The audit (`WDB_AFR_AUDIT=n`, section 18) names it and
prints the line that fixes it: `wdb_smoke afr_dep_bindless` with `WDB_SMOKE_INPLACE=1` does exactly this, and bench 20.6 checks
`AFR_AUDIT_RES ... class=stale_propagated` for the history (and for the scratch image derived from it) and
`AFR_PROFILE_SUGGEST image sig=2d:B8G8R8A8_UNORM:640x360x1:m1:l1:s1:u0x17:f0x0:t0 ord=0 policy=transfer` (copy that line into a
`WDB_AFR_PROFILE` file). d3d12_tri's history reset frames are this shape too, but its other frames show visible reads, so it is
selected (`first=read`).

**Knobs and lines (appended):**

```
WDB_AFR_DEPSYNC_PRESENTED=skip|sync   (default skip; sync: presented images are selected as any other: ruling 43's escape hatch)
WDB_TEST_DEPSYNC_RULE=auto|conservative|reads   (test only; auto = conservative; since ruling 56 also exact, and auto = exact: 17.9)
AFR_DEP_INIT ... measure=<0|1> presented=<skip|sync>   (rule= is now the rule in use for the whole run)
AFR_DEP_AUTO dev=D<n> state=blind frame=<f> bindless_submits=<n> rule=<r>   INFO, once per device (replaces state=rule)
AFR_DEP_AUTO dev=D<n> image=0x<h> state=presented frame=<f> sig= ord= bytes=<A memory size> rule=<r>   INFO, once per image
AFR_DEP_AUTO ... state=dropped ... first=presented
AFR_DEP_SYNC_TOTAL ... would_bytes=<n> presented_skipped=<images> presented_saved_syncs=<n> presented_bytes_saved=<n> presented_mb_saved=<x.y>
```

**Tests.** `test_afr_depsync_logic.cpp`: `rule_in_use`, `parse_presented`, `presented`, the presented verdict (skip, the
escape hatch, a seen read or a partial rewrite still selecting, one unpresented write ending it), the reads rule's class inside
the conservative rule, the in-place case. `test_dep_tracker.cpp` "presented images (ruling 43)": the copy signal over three
rotating back buffers, the structural signal, and its cancellation by a later render write. `wdb_smoke afr_dep_sampled` (new,
DXVK-style): two histories in `GENERAL`, frame k samples last frame's through a set with ONE combined image sampler, global
barriers only, no blit of the history, no load of it: nothing but the invisible sampled read connects the frames; it is presented
through three rotating "back buffers" (a full-screen draw of the history, then `vkCmdCopyImage` to the swapchain image).
`afr_dep_bindless` now presents through an intermediate image (the history is blitted into it, it is copied to the swapchain
image: a TAA history is not what a game presents) and has `WDB_SMOKE_INPLACE=1`. Bench: 19.5-19.7 now under the default
(conservative), 19.9 checks `AFR_DEP_INIT rule=conservative rule_knob=auto` and `state=blind`, 19.13-19.15, 20.6.

**Measured (2026-11-18).** Lavapipe (`scripts/test-afr-lavapipe.sh`, 640x360, 30 frames, exec=owner ab):

| Step | Scenario, setting | B frames bad | Selected | Syncs, bytes | Notes |
|---|---|---|---|---|---|
| 19.5 | accum / pingpong / accum_rp, default | 0 / 15 each | 1 / 2 / 1, `sel_reads` (seen) | 30 each | `sel_conservative=0` |
| 19.6 | afr_dep_mixed, default | | nothing | 0, 0 | no learning window opens: its only candidate is upload-only |
| 19.7 | afr_dep_static, default | 0 / 15 | 1 | 1 | |
| 19.9 | afr_dep_bindless, default | 0 / 15 | 2 histories + static | 30, 36 921 600 | presented image dropped `first=overwrite` |
| 19.13 | afr_dep_sampled, `rule=reads` | 11 / 15 | nothing | 9 (learning) | blind=0 |
| 19.14 | afr_dep_sampled, default | 0 / 15 | 2 histories | 30, 35 942 400 | 3 back buffers `presented`, 21 transfers / 18.5 MB not made |
| 19.15 | afr_dep_sampled, `PRESENTED=sync` | 0 / 15 | 2 histories + 3 back buffers | 30, 55 296 000 | |
| 20.6 | afr_dep_bindless in place, audit | | | | 5 / 7 mismatch, the history's `AFR_PROFILE_SUGGEST ... ord=0` |

The learning window's cost where nothing is needed: `afr_dep_mixed` 0 (no render-written candidate); the three back buffers
of `afr_dep_sampled` are synchronised during their 8-present windows, then dropped; d3d11_tri on the RTX 5080 (below): one
candidate, 8 transfers of 256 KiB (2 MB) in the first 8 presents, then nothing.

RTX 5080, one card as both devices (`WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full`, rung dmabuf), 1280x720, 120 frames,
exec=owner ab:

| Run | B frames bad (of 60) | Promoted | Syncs, bytes per sync | Presented skipped, saved |
|---|---|---|---|---|
| afr_dep_sampled, `rule=reads` | 53 (first bad: frame 9) | nothing | 9 (learning) | |
| afr_dep_sampled, default | 0 | 2 histories, `first=untouched`, `syncs=60` each | 120, 3 962 880 | 3 back buffers, 111 transfers, 416.2 MB |
| afr_dep_bindless, `rule=reads` | 53 (first bad: frame 9) | nothing | 8 (learning) | |
| afr_dep_bindless, default | 0 | 2 histories (`syncs=60`), static (`syncs=1`) | 120, 3 995 520 | |

d3d11_tri through Proton 9.0 (DXVK v2.5.1), exec=owner ab, `WDB_AFR_DEPSYNC=auto`, 300 frames (`run_translate_hw.sh`
configuration `afr_dep`, `WDB_LOG_LEVEL=debug` for the `AFR_FRAME` lines): `result=pass`; one candidate (a 256x256 image,
262 144 bytes) synchronised during its learning window (8 syncs, 2 097 152 bytes), then dropped `first=overwrite`; nothing
after; `rule=conservative blind=0`. B frames against `AFR_EXPECT`: `pxc` (the quad's centre) right on 150 / 150; `px0` (the
corner, clear colour) differs by up to 6 counts with alpha 0xf9 on every B frame, the learning frames included. Not
investigated: the window was 264x261 against a 256x256 back buffer (a scaled present would filter the corner texel), and the
only candidate is cleared at the start of every frame, so it is not a missed dependency.

d3d12_tri `--history on`, measure only (`run_translate_hw.sh` configuration `measure`), 300 frames at 256x256, all three
Protons; the same result on each:

| Proton (vkd3d-proton) | Present path | Would-promoted | Presented (skipped) | would_bytes (per frame) | With `PRESENTED=sync` |
|---|---|---|---|---|---|
| 9.0 (1.1-4308) | draw (structural signal) | 16x16 history `first=read`; 1x1 written once | 3 x 256x256 back buffers | 305 152 (1 017 B) | 78 161 920 (0.26 MB) |
| Experimental (1.1-5704) | `vkCmdBlitImage` (copy signal) | same | same | 305 152 | 78 161 920 |
| GE-Proton11-11 (1.1-5656) | `vkCmdBlitImage` (copy signal) | same | same | 305 152 | 78 161 920 |

The history (1 024 bytes) is in every one of the 298 would-transfers; the back buffers in none (before: 297 of them carried
history + one back buffer, 263 168 bytes); `presented_bytes_saved=77 856 768` (74.2 MB). Still selected beyond the history:
the 1x1 image vkd3d-proton writes once in frame 0 (512 bytes, transferred once).

**Still over-selected / open.** An image written in one frame and left visibly untouched by the next that is neither read nor
presented (a render target written every other frame and never read; a scene image composited by a final draw that is not the
last render write before the present) is still selected; the audit cannot flag an unneeded transfer (the frozen
`AFR_DEP_AUTO_PROFILE` lines let a user drop one). Every render-written candidate costs its learning window. The in-place
rewrite above. The structural signal is a heuristic (above). Not measured: a real game.

### 17.8 Ruling 54: `auto` by default, where it does nothing, and what it costs (2026-11-18)

**Default.** `WDB_AFR_DEPSYNC` defaults to `auto` in the layer (`config.cpp`, `afr::Options::depsync`) and in meat3 (`depsync`
`"auto"`; written into `wdb.conf` only when `off`). A d3d12_tri that reads a history target is exact with it on the pair
(below); `off` stays selectable for a game with a complete profile or no history, and is its negative control.

**Where the default does nothing.** The knob's value now distinguishes "given" (`WDB_AFR_DEPSYNC` set in the environment or
the file, `afr::Options::depsync_set`) from "the default":

- `WDB_MODE=mirror`: the default writes no line and selects nothing (`mirror_device_created` returns); ruling 41's
  measure-only selection needs `WDB_AFR_DEPSYNC=auto` given (the kit's `measure` configuration gives it).
- `WDB_MODE=afr` where B cannot take a transfer (`exec=both`, AFR off at creation, no transport): `AFR_DEP_INIT ...
  reason=<why> depsync=auto tracking=0 measure=0`; no state, no usage edit, no layout note, no copy. The recon the default turned
  on at instance creation (`InstanceState::dep_for_default_depsync`) is not made for such a device (`dep::device_created`: no
  tracker unless depsync has state there): the same as `off`. With the knob given, the measure-only selection runs as before.
- No device B (one card, `MIRROR_FALLBACK action=pass_through`): no mirror device, nothing runs.
- The recon the default turns on writes no per-frame `AFR_DEP` / `AFR_DEP_RES` line (`dep::Options::quiet`; its
  `AFR_DEP_INIT`, `AFR_DEP_FEND` and totals stay; `WDB_AFR_REPORT` or the knob given restores them). Measured before this:
  about 700 bytes a frame, 18.8 MB of log in 25 s of `afr_clear` on lavapipe against 0.24 MB with `off`, which also outran
  meat3's log reader (the end-to-end check 3.1 saw no statistics for the game). The pair measurements below were taken with
  those lines still written at INFO.
- `exec=owner` with no image render writes across frames: candidates get the transfer usage at creation and a learning window
  opens only for render-written ones; nothing is copied after it.
- `WDB_TEST_SAME_DEVICE=1` (one card as both devices, the benches): two logical devices alternate frames exactly as a pair, so
  `auto` synchronises there like on two cards.

Proof by the existing benches (lavapipe, `scripts/test-afr-lavapipe.sh`, `test-mirror-lavapipe.sh`): every mirror step and
every `exec=both` step (4.1-4.3, 15.5, 22.3) passes unchanged under the new default; 19.6 (`afr_dep_mixed`: 0 candidates, 0
bytes) and 19.12 (measure only, with the knob given) unchanged. Steps that test the unsynchronised behaviour now say
`WDB_AFR_DEPSYNC=off`: 5.8's layout oracle (`WDB_AFR_XFER=off`), 17.6 / 17.7 (the token site's detection running alone, no
`AFR_DEP` line), 19.2 (no synchronisation) and the profile-only first cut 19.1 / 19.3 (`dsync_case` 0 and 1), 20.1 and 20.3 (the audit
without a profile; 20.4-20.6 give `auto`), 22.4 (gamelike, B frames wrong). On the pair (tables below): `exec=both` with the default against `off`, and
`afr_gpuload` (no image but the swapchain's) under `exec=owner`, differ by less than the run-to-run spread.

**Found while measuring, fixed.** (1) Layout notes: with `auto` the default every candidate's barriers are noted; 8 notes per
recording overflowed on `afr_gamelike --gl-hist-extra 3` (12 transitions), which made every tracked image's layout unknown and
left images out of due transfers (`skip_layout=248` in 120 frames: stale B frames). A barrier note for an image already noted
now replaces it (`dsync::add_layout_note`; recording order kept) and the cap is 32: `skip_layout=0`. (2) The P8 token site's
frame-end detection: with the recon on (`WDB_AFR_REPORT=1`, or now the default), `AFR_GATE ... site_why=no_frame_end fend=none`
on `afr_deep --token` (pair, and bench 17.6 / 17.7 under the default), while the detection alone finds it. The detection now
always has its own tracker (`MDev::fend`) when the gate wants the token, fed beside the recon, and the gate reads it first: on
the pair `fend=found fend_cand=1 fend_waiter=same site=token` under `off`, `off` + `WDB_AFR_REPORT=1` and the default. (The
recon's own detection was not root-caused.)

**Lines (appended).** `AFR_DEP_SYNC ... us_out=<n> us_host=<n> us_in=<n>` (DEBUG: the source device's copy-out with its CPU
fence wait, the host step, the reader's copy-in with its wait); `AFR_DEP_SYNC_TOTAL ... dir_ab_syncs= dir_ab_images=
dir_ab_us_out_avg= dir_ab_us_host_avg= dir_ab_us_in_avg= dir_ba_syncs= dir_ba_images= dir_ba_us_out_avg= dir_ba_us_host_avg=
dir_ba_us_in_avg=` (per direction: `ab` A's frame copied to B, `ba` B's to A). `wdb_smoke afr_gamelike --gl-hist-extra 0..3`
adds a depth history (D32), motion vectors (R16G16_SFLOAT) and an exposure value (R32_SFLOAT 1x1), each read (one texel to a
buffer) and then cleared by a render pass every frame (`GAMELIKE.md`).

**Measured on the pair** (RX 9070 XT = A at 0000:03:00.0, integrated GPU = B at 0000:74:00.0, `WDB_TEST_CHAOS=1`,
`WDB_TEST_CHAOS_B_MAX_MB=1024`: the test mode's B budget of 256 MB is too small for 3840x2160, so it was raised for every run;
transport hostptr; `exec=owner` ab; INFO log level; 300 frames, immediate present; `off` = `WDB_AFR_DEPSYNC=off`, `auto` = the
knob unset). Three runs per cell (r1/r2/r3); cost from the medians. Commands and raw logs:
`scratchpad/tester/depdefault/` of the lane.

Scenario: a = no history (--gl-history off); b = one frame-size history (ping-pong pair); c = b + depth history (D32) + motion
vectors (R16G16_SFLOAT) + exposure (R32_SFLOAT 1x1) (--gl-hist-extra 3). Values r1/r2/r3; cost from the medians.

| Size | Scen | fps off | fps auto | fps cost | frame us off | frame us auto | +us/frame | images selected (promoted) | needed per sync | images per sync | MB per sync | us per sync (CPU wait in present) | B->A: B copy-out / A copy-in us | A->B: A copy-out / B copy-in us |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| 2560x1440 | a | 452.6/444.6/443.4 | 208.5/203.2/209.8 | -53.1% | 2209/2249/2255 | 4797/4920/4766 | +2548 | 2/2/2 | 0 | 2.03/2.03/2.03 | 29.9/29.9/29.9 | 4347/4410/4318 | 3143/727; 3161/820; 3114/715 | 1618/3205; 1591/3246; 1573/3235 |
| 2560x1440 | b | 378.4/380.0/382.7 | 153.8/150.7/154.4 | -59.5% | 2642/2631/2613 | 6500/6637/6477 | +3869 | 4/4/4 | 1 | 3.03/3.03/3.03 | 44.6/44.6/44.6 | 5959/6074/5941 | 4275/1059; 4316/1198; 4276/1050 | 2047/4535; 1980/4653; 1908/4646 |
| 2560x1440 | c | 336.6/328.2/336.7 | 105.2/106.7/106.6 | -68.3% | 2971/3046/2969 | 9509/9375/9376 | +6405 | 7/7/7 | 4 | 6.03/6.03/6.03 | 74.1/74.1/74.1 | 8832/8724/8719 | 6100/1760; 6049/1709; 6057/1716 | 3111/6691; 3047/6642; 3073/6591 |
| 3840x2160 | a | 210.8/213.9/212.2 | 99.7/100.2/100.0 | -52.9% | 4744/4675/4712 | 10028/9982/9996 | +5284 | 2/2/2 | 0 | 2.03/2.03/2.03 | 67.2/67.2/67.2 | 9438/9412/9417 | 7298/1494; 7301/1485; 7288/1497 | 2053/8030; 2091/7946; 2137/7910 |
| 3840x2160 | b | 177.1/173.6/176.9 | 73.5/74.1/73.6 | -58.4% | 5645/5759/5653 | 13603/13501/13591 | +7938 | 4/4/4 | 1 | 3.03/3.03/3.03 | 100.4/100.4/100.4 | 12867/12806/12864 | 10041/2232; 10038/2179; 10060/2176 | 3482/9976; 3480/9914; 3469/10022 |
| 3840x2160 | c | 152.0/157.0/153.9 | 49.9/50.0/49.9 | -67.6% | 6577/6370/6497 | 20049/19994/20021 | +13524 | 7/7/7 | 4 | 6.03/6.03/6.03 | 166.8/166.8/166.8 | 19145/19106/19133 | 14478/3541; 14503/3522; 14543/3517 | 6153/14116; 6199/13985; 6227/13977 |

Host step (memcpy between the channels) 0 us in every run: the hostptr transport shares the host memory (dir_*_us_host_avg=0).

What the columns say. `us per sync` is the whole CPU-waited transfer inside the application's present call (17.4): the owner's
copy-out submitted after its frame and waited for (which includes the rest of the owner's frame on its GPU), then the reader's
copy-in waited for. Host step 0 us: the hostptr transport shares one host allocation, the bus traffic is inside the two copies.
Fitted on the medians: 2560x1440 about 1.5 ms per 14.7 MB image (b - a: 1.61 ms; (c - a) / 3: 1.46 ms) plus about 1.3 ms
per sync; 3840x2160 about 3.3 ms per 33.2 MB image plus about 2.8 ms per sync. By device, 2560x1440 b (3 images, 44.6 MB):
B's copy-in 4.6 ms (1.5 ms per image, about 10 GB/s: the integrated GPU), A's copy-in 1.1 ms (0.35 ms per image, about
42 GB/s); A's copy-out 2.0 ms of which about 0.9 ms is A's frame still running at present time; B's copy-out 4.3 ms. The frame
time grows by about 0.65 of `us per sync` (the other device renders meanwhile).

**Selected against needed** (the conservative rule; "needed" = images a later frame really reads, per owner change):
a: 2 selected, 0 needed; b: 4 selected (3 per sync), 1 needed; c: 7 selected (6 per sync), 4 needed; d3d12_tri: 2 selected
(the 16x16 history every sync, a 1x1 written once), 1 needed, the three DXGI back buffers skipped as presented
(`presented_saved_syncs=291`). The G-buffer and lighting targets of `afr_gamelike` are selected `first=read` although every
frame overwrites them: `wdb_smoke`'s `Ctx::transition` barrier has `dstAccessMask = MEMORY_READ|MEMORY_WRITE`, which the recon
takes as a declared read after the barrier (`kBarDstRead`), the first visible access of the next frame. An engine that
transitions its render targets with generic access masks pays for each such target (here 2 x 14.7 MB per owner change, 53 per
cent of the frame rate in scenario a); one with precise masks (vkd3d-proton's d3d12_tri) does not. Open: whether a declared
read on a barrier into an attachment layout that the frame then fully overwrites should count (the recon cannot see the
overwrite at the barrier; it would need the bucket to look past the barrier to the next exact access).

`exec=both`, the default against `off` (it must do nothing):

| Size | fps off | fps default | frame us off | frame us default | AFR_DEP_INIT | recon trackers |
|---|---|---|---|---|---|---|
| 2560x1440 | 323.0/321.5/324.5 | 321.0/321.4/327.6 | 3095/3110/3081 | 3115/3111/3052 | exec_both/auto/t0 | 0/0/0 |
| 3840x2160 | 152.2/153.2/154.5 | 152.5/150.6/151.0 | 6569/6526/6473 | 6555/6641/6623 | exec_both/auto/t0 | 0/0/0 |

`afr_gpuload --gpu-load 50` (no image but the swapchain's), `exec=owner` ab, the default against `off` (the recon runs, no
candidate is render-written, nothing is copied):

| Size | app frame us off | app frame us default | run ms off | run ms default | syncs / promotions (default) |
|---|---|---|---|---|---|
| 2560x1440 | 4729/4674/4624 | 4678/4629/4697 | 1810/1793/1779 | 1795/1779/1805 | 0/0; 0/0; 0/0 |
| 3840x2160 | 10467/10440/10419 | 10453/10386/10446 | 3541/3533/3523 | 3537/3517/3539 | 0/0; 0/0; 0/0 |

d3d12_tri (`--history on`, 256x256, 300 frames) and d3d12_tri_off through Proton Experimental on the pair
(`run_translate_hw.sh --pair 0000:74:00.0 --protons exp --programs "d3d12_tri d3d12_tri_off" --configs "afr_owner afr_dep
neg_depsync_off"`; `afr_owner` is now the default `auto`; `ms` is the program's own run time), three runs:

| Program | Config | verdict | result (frames, reason) | ms | syncs | images | bytes/sync | us/sync avg (max) | promoted | B->A out/in us | A->B out/in us |
|---|---|---|---|---|---|---|---|---|---|---|---|
| d3d12_tri | afr_dep | PASS/PASS/PASS | pass 300 none/pass 300 none/pass 300 none | 75/80/126 | 300/300/300 | 318/318/318 | 15878/15878/15878 | 76 (699)/78 (371)/159 (1877) | 2/2/2 | 30/47; 26/53; 64/84 | 40/34; 40/36; 116/51 |
| d3d12_tri | afr_owner | PASS/PASS/PASS | pass 300 none/pass 300 none/pass 300 none | 83/73/87 | 300/300/300 | 318/318/318 | 15878/15878/15878 | 89 (1265)/77 (371)/87 (805) | 2/2/2 | 34/56; 25/52; 28/54 | 47/39; 40/36; 50/40 |
| d3d12_tri | neg_depsync_off | PASS (expected mismatch)/PASS (expected mismatch)/PASS (expected mismatch) | fail 10 readback_mismatch_frame_9/fail 10 readback_mismatch_frame_9/fail 10 readback_mismatch_frame_9 | -/-/- | -/-/- | -/-/- | -/-/- | -/-/- | -/-/- | -; -; - | -; -; - |
| d3d12_tri_off | afr_dep | PASS/PASS/PASS | pass 300 none/pass 300 none/pass 300 none | 53/54/52 | 9/9/9 | 19/19/19 | 495275/495275/495275 | 166 (316)/177 (358)/194 (354) | 2/2/2 | 71/78; 78/77; 69/113 | 80/98; 77/115; 87/116 |
| d3d12_tri_off | afr_owner | PASS/PASS/PASS | pass 300 none/pass 300 none/pass 300 none | 53/55/58 | 9/9/9 | 19/19/19 | 495275/495275/495275 | 162 (292)/209 (347)/194 (369) | 2/2/2 | 67/80; 72/129; 71/84 | 75/97; 109/105; 84/139 |
| d3d12_tri_off | neg_depsync_off | PASS/PASS/PASS | pass 300 none/pass 300 none/pass 300 none | 46/48/47 | -/-/- | -/-/- | -/-/- | -/-/- | -/-/- | -; -; - | -; -; - |

**The overlapped, GPU-waited copy (ruling 37, integration note 3.4-3.7): estimate, written before it was built (built since by ruling 57 as `WDB_AFR_DEPSYNC_WAIT=gpu`, 17.10, which measures it).** It removes the CPU waits from
the present call (the copy-out is ordered after the owner's frame on its queue, the copy-in is a prelude of the reader's next
submit, both joined by semaphores) but not the copies' GPU time on each device's queue. On this pair B's copies run at about
1.5 ms per 2560x1440 image (3.3 ms at 3840x2160) on B's queue, which is also the device that bounds the frame rate (B's service
5.3 ms per frame in b-off): per pair of frames B would carry its frame plus one copy-out and one copy-in. For b as selected
(3 images per sync): 5.3 + 2 x 4.5 = 14.3 ms per pair, no better than the measured CPU-waited 13.0 ms (the iGPU's copy
bandwidth, not the waiting, is the cost); with exact selection (1 image): 5.3 + 3.0 = 8.3 ms per pair (about 240 fps) against
an estimated 2 x (2.6 + 1.8) = 8.9 ms CPU-waited (1.3 ms per sync plus 1.5 ms per image, times the 0.65 overlap measured): a
saving of about 7 per cent. On two equal discrete cards the copy is fast (A's copy-in here: 0.35 ms per 2560x1440 image) and the
per-sync wait (1.3 ms at 1440p, 2.8 ms at 2160p, mostly the owner's frame finishing) dominates: if the per-sync wait stays near
1.3 ms there, the overlap would take a frame with one 2560x1440 history image from about +1.3 ms (0.65 x (1.3 + 2 x 0.35)) to
about +0.35 ms per frame on each card's queue (estimated from the A-side figures; PCIe 5.0 x8 per card would double the copy
part). Recommendation: first make the selection exact where the recon can see it
(the generic-barrier over-selection above cost more than the history itself in a, b and c); build the overlapped copy when two
equal cards are measured, since on this pair it saves at most the waits and B's copy time stays.

### 17.9 Ruling 56: the exact rule, a proof that an image's old contents are never used (2026-11-18)

**Why.** 17.8 measured the default's cost on the pair and found the conservative rule selecting images nothing reads: 2 against
0 needed per change of owner in `afr_gamelike` a, 3 against 1 in b, 6 against 4 in c. Their barriers' destination access mask
holds a read bit (`wdb_smoke`'s `Ctx::transition`: MEMORY_READ | MEMORY_WRITE), which the recon takes as a declared read
before the frame's clear. Ruling 56 keeps the conservative rule as the base and adds: an access mask alone is not a read; an
image is left out when the layer can prove from what it does see that its old contents cannot be used.

**The rule** (`src/layer/mirror/afr_depsync_proof.h`, pure; fed by the recon's tracker in submit order, `Tracker::feed_proof`;
read by the selection, `afr_depsync.cpp selects`). An image is *proved* when, in every frame observed since it was created and
in at least three (`proof::kMinFrames`), its first use in the frame discarded or fully replaced its contents, and before that
use it never rested in a layout a shader or a copy can read from. Discarding uses: a barrier from UNDEFINED over the whole
image; a render pass or dynamic-rendering attachment with load operation CLEAR or DONT_CARE (or a legacy attachment with
initialLayout UNDEFINED, and with a separate stencil initial layout UNDEFINED as well) whose render area covers the whole image,
every layer of it (the instance's layerCount or multiview mask, or the framebuffer's layers) and, on a combined depth / stencil
image, both aspects (a dynamic-rendering instance that attaches only the depth or only the stencil does not discard the other);
a clear, copy, blit or resolve destination covering every texel. Load operation NONE keeps the old contents, and so does a
legacy attachment no subpass uses (its load and store operations are ignored): both count as reads. A render area over a 3D
image (a 2D view of some of its depth slices) never counts as covering it. Not followed: the layers of an imageless legacy
framebuffer (its views come with each begin, its layer count only with the framebuffer). Layouts no shader or copy reads from: UNDEFINED, COLOR_ATTACHMENT_OPTIMAL, DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
DEPTH_ATTACHMENT_OPTIMAL, STENCIL_ATTACHMENT_OPTIMAL, ATTACHMENT_OPTIMAL, TRANSFER_DST_OPTIMAL. Every other layout counts as
readable (GENERAL, SHADER_READ_ONLY, TRANSFER_SRC, PRESENT_SRC, the read-only and mixed depth / stencil layouts,
READ_ONLY_OPTIMAL, PREINITIALIZED, any layout not in the list). A frame with no event for the image is neutral (not counted)
while the image rests in a non-readable layout, and breaks the proof when it rests in a readable one (a descriptor may sample
it). Every proved frame must end in the same layout, and a frame whose first use is not a transition from UNDEFINED must start
in it, so that whichever device's copy the next frame finds is in the layout that frame's barrier names.

The layer follows each image's layout from barriers (their old and new layouts now travel in the recon's barrier event,
`DepEv::b`, `dep::pack_layouts`) and from legacy render passes' final layouts (`Tracker::add_render_pass` takes them).

**"May read" (the proof breaks, for good; `proof=` in the lines):** the frame's first use read the image (`read`: load
operation LOAD, a read-only attachment layout, an input attachment, a copy / blit / resolve source, a descriptor read the recon
logged); the discarding command also read it (`same_cmd_read`: a depth clear with the stencil loaded on the same attachment);
a render area or clear rectangle that does not cover the image (`partial_area`); a barrier, clear or copy over some mips,
layers or aspects only, so every multi-mip or multi-layer image overwritten piece by piece (`partial_range`); a first write
that does not cover the image (`partial_write`, also every copy region into a 3D image: the recon does not record z); the image
rested in a readable layout before its first discarding use (`readable_layout`); a layout the layer does not know (a barrier
naming another old layout than the one followed, a partial transition, a barrier without layouts: `layout_unknown`); frames
ending in different layouts (`layout_varies`); a queue family ownership transfer, or events submitted on a second queue (the
recon applies submits in call order, which is not the GPU's order across queues: `queue_family`; an image created
`VK_SHARING_MODE_CONCURRENT`, as vkd3d-proton creates every image, is judged by the queues it is really used from, not by its
declaration: `Tracker::submit` takes the submit's queue); and any submit the recon could not follow in full since the
image was created (an unobserved recording, dropped or unresolved events, a secondary it did not follow: `unseen`, which breaks
every image's proof).

**Selection** (the default `auto`, or `WDB_TEST_DEPSYNC_RULE=exact`; `proof::exact_choice`): proved: the image is left out (`AFR_DEP_AUTO
state=proved`, once; after its learning window it is dropped with `first=proved`); still pending (fewer than three frames)
while its learning window is open: not yet chosen (the window synchronises it meanwhile); broken after the proof had left it
out: promoted for good (`first=proof_break`; the frame that broke it may be stale once, which the audit reports; the images
the proof left out are looked at first at every present, up to 32 of them, so the promotion comes at the next present and not
when the round robin over every candidate reaches it; the two devices' layouts are recorded as unknown, so the next change of
owner counts as a layout change); broken
before it was ever left out, or pending when the window ends: the conservative rule decides exactly as in 17.7. The
`AFR_DEP_AUTO_PROFILE` lines at exit are the promoted images only, so an image the proof left out has none (bench 19.16 checks
the count against `promotions`). Measure-only mode (17.6) uses the same choice, with eight presents from an image's first look
standing in for the learning window. Lines: `docs/MIRROR_LOG_FORMAT.md` (fields appended by w8-depsel).

**What `auto` means.** The exact rule is what `auto` means since this lane (`dsync::kAutoRule = Rule::Exact`;
`AFR_DEP_INIT ... rule=exact rule_knob=auto`); `WDB_TEST_DEPSYNC_RULE=conservative` keeps the old selection for comparison and
`reads` the oldest. Ruling 56's condition was checked with exact as the default (a copy of the tree with only `kAutoRule`
changed) before the change: the full AFR bench without and with `--twin` (every pixel, audit and selection check passed; the only
failures were the checks that named the old default rule, `rule=conservative` in 19.5-19.14 and 20.4 and the unit test of
`rule_in_use(Auto)`, which now compare with the bench's `auto_rule`), `test-vkd3d-lavapipe.sh` and `test-dxvk-lavapipe.sh`
PASS; the audit clean wherever it ran (19.16: 7 / 7 in each form; 20.4: 7 / 7); on the pair d3d12_tri PASS 3 of 3 under
`afr_owner` and `afr_dep`, `neg_depsync_off` still failing as it must (`readback_mismatch_frame_9`, 3 of 3), d3d11 through
Proton 9.0 PASS 3 of 3 (tables below). The branch's own benches were then run again with the new default, and on the pair the
final build with the layer's defaults (no knob; `AFR_DEP_INIT ... rule=exact rule_knob=auto`) gave d3d12_tri and d3d12_tri_off
PASS under `afr_owner` / `afr_dep`, `neg_depsync_off` failing as it must, d3d11 PASS, and `afr_gamelike` at 2560x1440 the same
selection as the exact runs below (s: 2 / 4 / 7 promoted, t: 0 / 2 / 5; 210.9 / 152.4 / 105.9 and 458.1 / 240.6 / 140.7 fps, one
run each).

**Tests.** `tests/unit/test_afr_depsync_proof.cpp`: the layout list, the three-frame minimum, each "may read" case above
(each breaking a proved image for good), what the layer cannot see (a second queue, unseen, an untouched frame in a
readable layout against a neutral one in an attachment layout, an unknown final layout), frames ending in different layouts, full
clears / copies and legacy render passes, break-then-promote and recreate-then-redo (`exact_choice`), the knob, and the
tracker feeding it (a vkd3d-shaped target with generic masks proved while the conservative rule selects it `first=read`; a
sampled target not proved; an unobserved recording breaking a proof; a multi-mip image written at mip 0 only; an image used
from a second queue).
`wdb_smoke`: `afr_gamelike --gl-rt-layout sampled|attachment` (GAMELIKE.md) and `afr_dep_rtkeep` (a render target resting in
COLOR_ATTACHMENT, a barrier COLOR -> COLOR, CLEAR, copied to the swapchain image; `WDB_SMOKE_RT_ACCESS=memory` for generic
masks; `WDB_SMOKE_PRESERVE_AT=<k>` loads it once at frame k: the negative control). Bench `scripts/test-afr-lavapipe.sh`
19.16-19.20.

**Measured on lavapipe** (bench 19.16-19.20, 30 frames, exec=owner ab):

| Step | Scenario, setting | Conservative: promoted, images per change of owner | Exact: promoted, per change, left out by the proof | B frames bad (exact) | Audit (exact) |
|---|---|---|---|---|---|
| 19.16 | afr_gamelike a, `--gl-rt-layout attachment` | 2, 2.00 | 0, 0 (8 learning syncs), 3 | 0 | 7 / 7 ok |
| 19.16 | afr_gamelike b, attachment | 4, 3.00 | 2, 1.00, 3 | 0 | 7 / 7 ok |
| 19.16 | afr_gamelike c, attachment | 7, 6.00 | 5, 4.00, 3 | 0 | 7 / 7 ok |
| 19.17 | afr_gamelike a / b / c, sampled (the default) | 2 / 4 / 7 | 2 / 4 / 7 (G-buffer, lighting target: `proof=readable_layout`) | 0 | |
| 19.18 | afr_dep_rtkeep, generic masks | 1 (`first=read`), 30 syncs | 0, 8 syncs (learning), `state=proved` | 0 / 15 | |
| 19.18 | afr_dep_rtkeep, attachment masks | 0 | 0 | 0 / 15 | |
| 19.19 | afr_dep_rtkeep, `WDB_SMOKE_PRESERVE_AT=15` | | promoted at frame 15, `first=proof_break proof=read` | 1 / 15 (frame 15), then 0 | with `WDB_AFR_AUDIT=5`: frame 15 `stale_propagated`, 4 / 5 ok |
| 19.20 | afr_dep_pingpong / accum / accum_rp / static / sampled / bindless | 2 / 1 / 1 / 1 / 2 / 3 | the same, 0 left out | 0 each | |

"Needed" per change of owner in `afr_gamelike`: a 0, b 1 (one of the two ping-pong histories is written per frame), c 4 (b +
depth history, motion vectors, exposure). With the targets resting in an attachment layout the exact rule selects exactly
those; the three images it leaves out are the G-buffer, the lighting target and the depth buffer (the depth buffer, which rests
in DEPTH_STENCIL_ATTACHMENT and is cleared every frame, was already skipped by the conservative rule, `first=overwrite`).

**Measured on the pair** (RX 9070 XT = A at 0000:03:00.0, integrated GPU = B at 0000:74:00.0, `WDB_TEST_CHAOS=1`,
`WDB_TEST_CHAOS_B_MAX_MB=1024`, transport hostptr, exec=owner ab, 300 frames, immediate, INFO log level; off =
`WDB_AFR_DEPSYNC=off`, conservative / exact = `WDB_TEST_DEPSYNC_RULE=conservative|exact` on the lane's build before `auto` became exact; three runs
per cell, interleaved;
commands and raw logs: `scratchpad/tester/depsel/` of the lane):

Scenario: a = no history (`--gl-history off`); b = one frame-size history (a ping-pong pair: one written per frame); c = b + depth
history (D32) + motion vectors (R16G16_SFLOAT) + exposure (R32_SFLOAT 1x1) (`--gl-hist-extra 3`). Layout s: the G-buffer and the
lighting target rest in SHADER_READ_ONLY between frames (the scenario's default, as in 17.8); t: `--gl-rt-layout attachment`
(moved back to COLOR_ATTACHMENT after their last read). "promoted" counts images selected (needed: a 0, b 2, c 5); "syncs" and
"images per sync" are averages over the 300 presents, learning windows included (exact, t, a: 8 syncs of 3 images, all in the
learning windows, nothing after). Every run: exit 0, `AFR_INIT state=on` on both devices, no `AFR_OFF`, no `MIRROR_B_DEGRADED`.

| Size | Layout | Scen | fps off | fps conservative | fps exact | cost cons | cost exact | promoted cons / exact (needed) | left out by the proof | syncs cons / exact | images per sync cons / exact | MB per sync cons / exact | us per sync cons / exact | ok |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| 2560x1440 | s | a | 459.8/443.6/460.5 | 210.8/208.9/193.6 | 211.9/212.5/208.9 | -54.6% | -53.9% | 2/2/2 / 2/2/2 (0) | 1/1/1 | 300 / 300 | 2.03 / 2.03 | 29.9 / 29.9 | 4284 / 4256 | yes |
| 2560x1440 | s | b | 389.4/380.1/388.0 | 156.4/155.0/153.7 | 154.1/155.5/155.5 | -60.1% | -59.9% | 4/4/4 / 4/4/4 (2) | 1/1/1 | 300 / 300 | 3.03 / 3.03 | 44.6 / 44.6 | 5905 / 5918 | yes |
| 2560x1440 | s | c | 352.3/333.2/337.4 | 107.1/108.6/107.5 | 108.0/107.8/107.4 | -68.1% | -68.0% | 7/7/7 / 7/7/7 (5) | 1/1/1 | 300 / 300 | 6.03 / 6.03 | 74.1 / 74.1 | 8656 / 8658 | yes |
| 2560x1440 | t | a | 465.0/455.1/452.9 | 208.0/209.9/207.4 | 424.3/448.3/441.3 | -54.3% | -3.0% | 2/2/2 / 0/0/0 (0) | 3/3/3 | 300 / 8 | 2.03 / 3.0 | 29.9 / 44.2 | 4330 / 5187 | yes |
| 2560x1440 | t | b | 376.8/384.9/389.1 | 155.2/154.9/155.4 | 244.3/245.3/242.7 | -59.7% | -36.5% | 4/4/4 / 2/2/2 (2) | 3/3/3 | 300 / 300 | 3.03 / 1.08 | 44.6 / 15.9 | 5914 / 3635 | yes |
| 2560x1440 | t | c | 333.8/337.8/338.8 | 107.2/107.8/108.3 | 146.6/145.6/146.3 | -68.1% | -56.7% | 7/7/7 / 5/5/5 (5) | 3/3/3 | 300 / 300 | 6.03 / 4.08 | 74.1 / 45.4 | 8638 / 6295 | yes |
| 3840x2160 | s | a | 215.6/216.9/213.6 | 102.2/102.0/100.2 | 102.2/102.5/102.4 | -52.7% | -52.5% | 2/2/2 / 2/2/2 (0) | 1/1/1 | 300 / 300 | 2.03 / 2.03 | 67.2 / 67.2 | 9257 / 9162 | yes |
| 3840x2160 | s | b | 181.4/182.1/182.7 | 74.7/75.2/74.1 | 75.3/75.2/74.0 | -59.0% | -58.7% | 4/4/4 / 4/4/4 (2) | 1/1/1 | 300 / 300 | 3.03 / 3.03 | 100.4 / 100.4 | 12632 / 12564 | yes |
| 3840x2160 | s | c | 160.4/161.1/158.4 | 50.9/50.7/50.6 | 50.7/50.5/50.4 | -68.4% | -68.5% | 7/7/7 / 7/7/7 (5) | 1/1/1 | 300 / 300 | 6.03 / 6.03 | 166.8 / 166.8 | 18771 / 18893 | yes |
| 3840x2160 | t | a | 217.1/217.0/219.2 | 102.0/101.6/101.2 | 207.7/207.9/205.7 | -53.2% | -4.3% | 2/2/2 / 0/0/0 (0) | 3/3/3 | 300 / 8 | 2.03 / 3.0 | 67.2 / 99.5 | 9243 / 12134 | yes |
| 3840x2160 | t | b | 180.1/182.1/178.8 | 75.5/75.2/74.8 | 119.0/119.1/118.3 | -58.2% | -33.9% | 4/4/4 / 2/2/2 (2) | 3/3/3 | 300 / 300 | 3.03 / 1.08 | 100.4 / 35.8 | 12552 / 7848 | yes |
| 3840x2160 | t | c | 158.6/158.2/157.4 | 50.9/50.5/50.6 | 67.2/67.4/67.4 | -68.0% | -57.4% | 7/7/7 / 5/5/5 (5) | 3/3/3 | 300 / 300 | 6.03 / 4.08 | 166.8 / 102.2 | 18847 / 14075 | yes |

After the last code change of the lane (an image used from a second queue breaks the proof, below) the exact runs were repeated
once with the final build: the same selection in all twelve cells (`out/final`), frame rates within the spread above. Exactness on
the pair: `afr_gamelike` c at 1280x720, exact, 120 frames, `WDB_AFR_AUDIT=10`, `WDB_LOG_LEVEL=debug`: 11 / 11 audits ok (88
images compared), 60 / 60 B frames equal `AFR_EXPECT`, in both layouts.

Medians, the cost of dependency synchronisation against off (frame rate):

| Size | Scenario | conservative (the default before ruling 56) | exact (the default now), targets resting sampled | exact (the default now), targets resting in an attachment layout |
|---|---|---|---|---|
| 2560x1440 | a | -54.6% | -53.9% | -3.0% |
| 2560x1440 | b | -60.1% | -59.9% | -36.5% |
| 2560x1440 | c | -68.1% | -68.0% | -56.7% |
| 3840x2160 | a | -52.7% | -52.5% | -4.3% |
| 3840x2160 | b | -59.0% | -58.7% | -33.9% |
| 3840x2160 | c | -68.4% | -68.5% | -57.4% |

**The Direct3D programs on the pair** (`run_translate_hw.sh --gpu 0000:03:00.0 --pair 0000:74:00.0`, 256x256, 300 frames, three
repetitions per rule, on the lane's build before `auto` became exact; conservative = the knob unset (then the default), exact =
`WDB_TEST_DEPSYNC_RULE=exact` exported to the runner, which passes it to every configuration that does not set it; tables in
`TABLES-d3d.md` of the lane):

| Program (translator) | Config | conservative: verdict, syncs, images, promoted | exact: verdict, syncs, images, promoted, left out by the proof |
|---|---|---|---|
| d3d12_tri (Proton Experimental, vkd3d-proton) | afr_owner | PASS 3 / 3, 300, 318, 2 | PASS 3 / 3, 300, 318, 2, 0 |
| d3d12_tri | afr_dep | PASS 3 / 3, 300, 318, 2 | PASS 3 / 3, 300, 318, 2, 0 |
| d3d12_tri | neg_depsync_off | PASS (expected mismatch) 3 / 3: `readback_mismatch_frame_9` | the same |
| d3d12_tri_off | afr_owner / afr_dep | PASS 3 / 3, 9, 19, 2 | PASS 3 / 3, 9, 19, 2, 0 |
| d3d11 (Proton 9.0, DXVK) | afr_owner / afr_dep | PASS 3 / 3, 8, 8 (learning only), 0 | PASS 3 / 3, 8, 8, 0, 0 |

The proof left out no image of either translator, so the exact rule selected what the conservative one does. vkd3d-proton: all
six candidates `proof=readable_layout` (the 16x16 history and the 1x1 image are selected as before; the three DXGI back buffers
stay skipped as presented, the offscreen target stays skipped `first=overwrite`): between frames its images rest in a layout a
shader may read from. DXVK: its one candidate (the 256x256 target) `proof=readable_layout`, skipped `first=overwrite` as before.
Before the per-queue change below, the same runs showed every vkd3d-proton image `proof=concurrent` (vkd3d-proton creates its
images `VK_SHARING_MODE_CONCURRENT`); that is why the proof now judges the queues an image is really used from.

**Open.** Cases where the proof says "may read" although nothing reads, each costing one transfer per owner change for an
image that does not need it:

- *Resting in a readable layout.* An image cleared at its first use in every frame but left, between frames, in a layout a shader
  can read from (SHADER_READ_ONLY after its last sampling, GENERAL): `afr_gamelike`'s G-buffer and lighting target by default
  (2 x 14.7 MB per owner change at 2560x1440, the -54 per cent of scenario a), and every image of vkd3d-proton (Proton
  Experimental) and DXVK (Proton 9.0) in d3d12_tri and d3d11. The layer cannot tell such a frame from one that samples the old
  contents through a descriptor before the clear; a transition from UNDEFINED does not help, since the read could come before
  it. Telling them apart needs the reads made through descriptors, which the recon does not see (17.6).
- *Pieces.* A multi-mip or multi-layer image overwritten one mip or layer at a time (mip chains, bloom, cube and array shadow
  maps: `partial_range`); a render area smaller than the image (dynamic resolution: `partial_area`); a copy region into a 3D
  image; a depth / stencil image whose barrier or clear names one aspect.
- *What the recon cannot follow.* Any unobserved recording, dropped or unresolved event since an image was created breaks every
  image's proof (`unseen`); an image used from two queues (async compute) is may-read for good; frames that end in different
  layouts (`layout_varies`); a barrier whose old layout is neither UNDEFINED nor the one the layer followed (`layout_unknown`).
- *The first frames.* A render-written candidate is still synchronised for its 8-present learning window; the proof needs three
  frames and only shortens nothing there.

Not changed: the in-place rewrite (17.7) is still missed by every rule; the overlapped, GPU-waited copy of ruling 37 is built
since as an option (17.10), the default waiting for two equal cards. With exactly the needed images selected, scenario b still loses 34 to 37 per cent on this pair: one 14.7 MB (1440p)
or 33.2 MB (2160p) history per owner change, CPU-waited in the present call (17.8).

### 17.10 Ruling 57: the overlapped copy, waited for on the GPU (`WDB_AFR_DEPSYNC_WAIT=gpu`, 2026-11-19)

**Why.** Sections 17.1-17.9 copy a history image to the next frame's owner inside the application's present call, and the CPU
waits there for the source device's copy-out and then for the reader's copy-in (17.1 step 5). On the RX 9070 XT + integrated
GPU pair that is about 1.3 ms per change of owner plus about 1.5 ms per 2560x1440 image (17.8), and the application's thread
stands still for all of it. Ruling 57: the present no longer waits; the application records the next frame while the copy runs,
and that frame's work on the receiving device is ordered behind the copy on the GPU. The knob `WDB_AFR_DEPSYNC_WAIT=cpu|gpu`,
default `cpu`; the default changes only on a measurement of two equal cards. Code: `src/layer/mirror/afr_depsync.cpp`
(`present_gpu`, `process`, `helper_main`, `before_submit`, `drain`, `quiesce`), the pure parts in `afr_depsync_overlap.h`
(tests `tests/unit/test_afr_depsync_overlap.cpp`), the transport's `xfer::record_consume_ahead` / `mark_consuming`
(`xfer.h`).

**The mechanism.** With `gpu`, at a present whose next frame belongs to the other device and that has images to copy (the
same selection as `cpu`: nothing in 17.5-17.9 changes):

1. The application's thread records the source device's copy-out (as in `cpu`) and submits it on the source device's half of
   the present queue with a job fence. Queue order puts it behind the frame's work.
2. It then records the reader's copy-in (`xfer::record_consume_ahead`: the same commands as `record_consume`, preceded by a
   `HOST_WRITE -> TRANSFER_READ` memory barrier, recorded while the transport slot is still being produced) and submits it on
   the reader's half of the same present queue, with a wait (stage ALL_COMMANDS) for value `v` of a timeline semaphore the
   layer owns on the reader's device (`v` from that device's value book, `overlap::Book`). The copy-in's last barrier has
   ALL_COMMANDS / MEMORY_READ|WRITE as its second scope, so every later submit on that queue, the application's next frame
   included, executes after the copy-in by queue order: no application submit info is edited.
3. The job is handed to a helper thread (one per device pair, started at the first job) and the present goes on.
4. The helper waits for the copy-out's fence (bounded, `WDB_WAIT_LIMIT_MS`; B gated and checked usable), runs the transport's
   host step, signals `v` from the CPU (`vkSignalSemaphore`), waits for the copy-in's fence (bounded) and releases the slots.
5. A submit of the application whose half on a device goes to *another* queue than the one a job in flight uses on that device
   (the copy-out's queue on the source, the copy-in's on the reader) waits on the CPU until that job is resolved
   (`before_submit`, after the submit's route is read and before any queue lock; counted `second_queue_waits`). This keeps a
   second queue on the reader from running before the copy-in, and a second queue on the source from rewriting the image before
   the copy-out read it. The rule runs after the route (review F2): a present takes its job before it moves the owner, so a
   submit that reads the new owner also sees the job. A wait can span another present: the route is then read again and the
   rule applied again (at most four rounds).
6. Back-pressure: a job uses one ring entry (`overlap::Ring`, two entries). Owner changes alternate direction, so job k + 2
   reuses job k's transport slots and command buffers; a present whose entry is still busy waits for that job first (counted
   `backpressure`, bounded). The host memory a copy uses is therefore never rewritten before its copy-in completed.

**Departure from the lead's constraints, and why.** Constraint 1 had the helper submit the copy-in and constraint 2 had the
application's submits wait for value N. Here the copy-in is submitted by the present itself and waits for N; the helper only
signals. Reason: a copy-in submitted by the helper on the reader's queue after the application's next submit on that same queue
would sit behind a batch that waits for it, and a batch that waits for a signal submitted later to the same queue never runs
(a deadlock); submitting the copy-in first on that queue gives the order by queue order and leaves the application's const
submit infos untouched (no chain merge exists, so there is none to test). Other queues get the CPU wait of step 5 instead of a
semaphore wait: simpler to prove (the helper takes no queue lock and every step it waits for is bounded), and it costs only
applications that submit on two queues. It does not rule out a stall (review F3): an application that uses a timeline semaphore
wait-before-signal across queues, where frame N's work on the present queue waits for a value that a later submit on another
queue signals, has that later submit held in `before_submit` while the job's copy-out waits behind frame N for the value. Nothing
moves until the helper's bounded copy-out wait ends (`WDB_WAIT_LIMIT_MS`): the job fails (`AFR_DEP_FAIL step=wait`) and AFR
goes off at the next frame boundary. The CPU-waited form stalls the same way when that submit comes from the presenting thread
after the present; it gets through when another thread makes it. A GPU wait in place of the CPU wait would close the same cycle on
the GPU. Open: recognise the pattern (a second-queue submit that signals a timeline value a pending wait on the source device
needs) and leave such a submit unordered or fall back to cpu before the first job. The integration note's per-queue `t_in` timelines, `JoinBook`,
claimed copy-ins and bridge jobs (`P6-depsync-audit.integration.md` 3.4-3.6) are not built.

**What falls back to cpu** (`AFR_DEP_INIT ... wait=cpu ... wait_knob=gpu wait_why=<why>`, one WARN `AFR_DEP_OVERLAP
state=fallback`; for good on that device): an instance API version below 1.2 (`api_version`); a device without the
`timelineSemaphore` feature on A or on B (`no_timeline_feature`; the layer enables the feature itself when both have it and
the application did not, `device.cpp with_timeline`, only under `gpu`); a create chain the layer cannot copy (`create_chain`);
a dispatch table without `vkCreateSemaphore` / `vkSignalSemaphore` (`no_entry_point`); a timeline semaphore or the job
objects that cannot be made at the first owner change (`semaphore`, `pool`; the jobs in flight are resolved first). Nothing
else falls back: an application with a second queue runs `gpu` with the CPU wait of step 5 on that queue's submits.

**Every resolve path** (no wait the layer adds is left unresolved; `overlap::plan_after_out` / `finish`, unit-tested):

| Path | What happens |
|---|---|
| copy-out fence does not signal in time (source hung, B stalled) | the helper still signals `v` (the reader's queue goes on; its copy-in copies whatever the slot holds), waits for the copy-in, aborts the slots with the source side busy (`abort_slot`), logs `AFR_DEP_FAIL step=wait` and turns AFR off (`AFR_OFF reason=dep_transfer`), as `cpu` does. Under `cpu` the reader keeps its previous contents; under `gpu` it gets the slot's: both are wrong for that frame, and AFR is off from then on |
| host step fails | as above with `step=host_step` (bench 24.6, `WDB_TEST_DSYNC_FAIL`) |
| reader is B and B is out of use | `v` is not signalled (B is not called once out of use; counted `unsignalled`); B's queue is abandoned with B as every B queue is (the degrade path); slots aborted with B busy; `step=b_out_of_use` |
| `vkSignalSemaphore` fails (device lost) | `step=signal`; the copy-in stays busy; the device is lost anyway |
| record or submit fails inside the present | logged there at once (`AFR_DEP_FAIL step=record_produce\|record_consume\|submit\|b_queue_lock\|fence_lost`), AFR off; the helper resolves what was submitted |
| AFR turns off mid-flight (`WDB_LIVE`, a degrade, another off reason) | no new job; the jobs in flight complete normally (bench 24:21.x). After `WDB_LIVE=off`, B is put to rest only once no job is in flight (review F1, bench 24.11) |
| `process` throws (a fault the helper's guard catches) | the job is still resolved: `v` signalled when the copy-in was submitted and the reader can be called, the slots aborted with every submitted side busy, the entry's fences never reused, `AFR_DEP_FAIL step=helper_exception`, AFR off (review F6, bench 24.12, `WDB_TEST_DSYNC_FAIL=throw:<n>`) |
| a failure the helper finds (any `AFR_DEP_FAIL` from the helper) | AFR goes off at the end of the frame being submitted (`AFR_OFF_PENDING`, then `AFR_OFF` from `end_present`), not in its middle: that frame is not split between the devices; the next present copies nothing (review F4, bench 24.6) |
| B degrades with a copy in flight (handover stall) | the same `AFR_OFF reason=handover` and `MIRROR_B_DEGRADED reason=handover_timeout` as `cpu`; the job in flight is reported failed by the helper (`AFR_DEP_FAIL step=wait`, at or after the AFR_OFF frame) (bench 24.7) |
| `vkQueueWaitIdle` / `vkDeviceWaitIdle` | the jobs in flight are waited for first (`drain`, bounded, counted `drains`); the idle call then waits for queues that hold nothing unresolved (bench 24.4: after every present) |
| swapchain recreation | nothing to do: the copy does not involve the swapchain (afr_recreate passes; recreation calls wait-idle) |
| `vkDestroyImage` of a copied image, a learning window that drops its channels, the audit's readback | the jobs in flight are waited for first, then the channels are destroyed or read. When that wait reaches its bound (`state=drain_timeout`), the channels are kept alive (leaked, `AFR_DEP_OVERLAP state=channels_kept`, counted `channels_kept`) because a job may still hold them (review F5); a fallback to cpu that meets the same timeout turns AFR off (`AFR_DEP_FAIL step=fallback_drain`) instead of using slots a job holds |
| device destruction with a copy in flight | `before_device_destroy` (after the present thread's drain, before B's idle) waits for the jobs and joins the helper (`quiesce`); `device_destroying` again (bench 24.5) |
| a frame with no submit on the reader | the copy-in runs when `v` is signalled; nothing waits for it |
| a second queue | step 5 |

**Limits.** The copies' GPU time stays on both devices' queues (it is moved off the application's thread, not removed). The
copy-out is ordered behind the frame's work only on the present queue (as under `cpu`, 17.3 "One queue"); the second-queue
wait covers what is submitted after the present, not async work already queued before it. A failed copy leaves the slot's
bytes in the reader's image (under `cpu`: its previous contents). The present returns before the copy, so a failure is
reported up to one bounded wait later than under `cpu`, and AFR turns off then. `ahead_us` (`AFR_DEP_SYNC`, `ahead_*` in the
total) is how long before the copy-in could start the application had already submitted its next work on the reader's
queue: an upper bound of that work's wait on the GPU, not a measurement of it. The audit (`WDB_AFR_AUDIT`) waits for the
copies in flight before its readback, so an audit frame costs a CPU wait under `gpu` too. The validation layer's synchronisation
validation (VVL 1.4.309, the bench image's) reported `SYNC-HAZARD-PRESENT-AFTER-WRITE` and `SYNC-HAZARD-WRITE-AFTER-PRESENT` on
swapchain images (the latter once with `vkSignalSemaphore` as the call, when the layer's host signal released the batches behind the
copy-in) in two `gpu` runs during development (`afr_dep_pingpong` and `afr_dep_accum_rp`, depth 2), and `SYNC-HAZARD-WRITE-AFTER-PRESENT`
(exception VX2) in a `cpu` run; the final benches' 24.8 (16 runs, cpu and gpu, depths 2 and 0) had no message outside the
exceptions, and the pixels were right in every run. Investigated on 2026-11-19 (`docs/stage2b/background/sanitizer-findings.md` section 9): 24.8 run
8 times (64 runs, 32 under `gpu`), one `gpu` run at depth 2 reported `SYNC-HAZARD-PRESENT-AFTER-WRITE` twice; its call trace shows
every write of each presented image ordered before the present through submitted semaphore waits, with the copy-in's
host-signalled timeline wait ahead of them in the queue. It is listed as exception VX3 (`scripts/sanitize/vvl-exceptions.tsv`),
allowed only when the run's trace proves that order (`vvl_check.py write_before_present`) and the overlapped copy ran.

**Tests.** `tests/unit/test_afr_depsync_overlap.cpp`: the knob, the value book (increasing values, each signalled at most once, a
skipped value covered by a later one), the ring (the third job waits for the first), the resolve plan of every path (`plan_after_out`,
`finish`, `fail_step`), the second-queue rule, and the present / helper / second-queue protocol on three threads (400 jobs, failures
and unsignalled values mixed in; run under ThreadSanitizer by `scripts/test-sanitize-lavapipe.sh` 2.1). Bench
`scripts/test-afr-lavapipe.sh` step 24: steps 19-22 again with the knob (every pixel, audit and selection check, ids 24:19.1 ...
24:22.5), then 24.1 (every transferring device ran `gpu`, `overlapped` = `syncs`), 24.2 (the selections and audit results of
those runs equal the cpu runs of the same invocation: 49 runs compared, 49 equal), 24.3 a late copy (`WDB_TEST_DSYNC_HOLD_MS=30`:
the application's next submits reach the reader's queue about 28 ms before the copy-in can start, and every B frame is right),
24.4 `vkQueueWaitIdle` / `vkDeviceWaitIdle` after every present (`WDB_SMOKE_IDLE_EVERY=1`, a 10 ms copy), 24.5 a 300 ms copy in
flight at the end of the program, 24.6 a failed copy (`WDB_TEST_DSYNC_FAIL=5`), 24.7 B stalling at the handover with copies in
flight, cpu and gpu (AFR off and `MIRROR_B_DEGRADED reason=handover_timeout` in both; which bounded wait notices the stall first
is a race in both forms, so `AFR_OFF` says `reason=handover` or `reason=dep_transfer`), 24.8 the validation layer with
synchronisation validation, cpu and gpu, at depths 2 and 0. The sanitizer bench's N.10 runs the knob under ASan + UBSan and
ThreadSanitizer. `--twin` runs step 24 too. Test knobs (a WARN when set): `WDB_TEST_DSYNC_HOLD_MS`, `WDB_TEST_DSYNC_FAIL`, `WDB_TEST_DSYNC_RING` (17.11);
`wdb_smoke`'s `WDB_SMOKE_IDLE_EVERY=<n>` (the `afr_dep_*` scenarios: an idle call after every n-th present).

**Measured on the hardware** (2026-11-19, test machine of the earlier lanes; RX 9070 XT = A at 0000:03:00.0; `afr_gamelike`,
exec=owner ab, 300 frames, immediate, transport hostptr, `WDB_TEST_CHAOS_B_MAX_MB=1024`, INFO log level, three runs per cell,
runs of a cell interleaved with the other conditions; off = `WDB_AFR_DEPSYNC=off`, cpu = the defaults, gpu =
`WDB_AFR_DEPSYNC_WAIT=gpu`). Two setups: *pair*, B = the integrated GPU at 0000:74:00.0 (`WDB_TEST_CHAOS=1`); *same*, the RX 9070
XT as both devices (`WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full`, as lane w7-handover). Scenarios and layouts as in 17.9 (a: no
history, b: one frame-size history, c: b + depth history + motion vectors + exposure; s: targets resting sampled, t:
`--gl-rt-layout attachment`). Every run: exit 0, `AFR_INIT state=on`, no `AFR_OFF`, no `MIRROR_B_DEGRADED`; every gpu run
`wait=gpu`, `overlapped` = `syncs`, `fails=0`. Columns: frame rate r1/r2/r3; cost against off and gpu against cpu from the
medians; "us per sync": the whole copy (cpu: inside the present; gpu: from the present's start to the copy-in seen complete by
the helper, which includes the time the copy-in waited in the reader's queue: not comparable with cpu's); "present part": the
time of the dependency step inside the application's present call (cpu: the whole copy; gpu: recording, submitting and the
back-pressure wait); "app present p50": `AFR_STATS app_present_us_p50` (a power-of-two histogram, coarse); back-pressure:
presents of 300 that waited for the copy two owner changes earlier; "ahead": copies whose receiving queue already held the
application's next work, and by how long on average. Commands and raw logs: `scratchpad/tester/overlap/` of the lane.

**the pair (A = RX 9070 XT, B = integrated GPU, chaos test mode)**

| Size | Layout | Scen | fps off | fps cpu | fps gpu | cost cpu | cost gpu | gpu against cpu | syncs, images per sync (cpu / gpu) | us per sync cpu / gpu | app present p50 us off / cpu / gpu | dep part of the present us cpu / gpu | back-pressure gpu | submits ahead of the copy gpu: n, avg us | ok |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| 2560x1440 | s | a | 468.8/459.7/451.8 | 211.2/209.9/209.1 | 231.1/240.5/238.0 | -54.3% | -48.2% | +13.4% | 300, 2.03 / 300, 2.03 | 4304 / 9542 | 1024 / 4096 / 4096 | 4304 / 1180 | 290/287/292 | 299, 3570 | yes |
| 2560x1440 | s | b | 386.6/378.8/384.8 | 156.3/156.0/154.5 | 176.6/176.1/173.7 | -59.5% | -54.2% | +12.9% | 300, 3.03 / 300, 3.03 | 5879 / 13222 | 1024 / 8192 / 8192 | 5879 / 1954 | 291/288/291 | 299, 5032 | yes |
| 2560x1440 | s | c | 346.2/340.7/341.6 | 108.0/107.8/107.5 | 120.1/120.5/120.7 | -68.4% | -64.7% | +11.8% | 300, 6.03 / 300, 6.03 | 8649 / 20141 | 1024 / 8192 / 8192 | 8649 / 3611 | 296/296/294 | 299, 7644 | yes |
| 2560x1440 | t | a | 465.5/453.7/450.1 | 433.8/443.0/434.0 | 434.3/439.9/435.5 | -4.3% | -4.0% | +0.3% | 8, 3.0 / 8, 3.0 | 5224 / 11144 | 1024 / 1024 / 1024 | 5224 / 1599 | 6/6/6 | 8, 4799 | yes |
| 2560x1440 | t | b | 379.1/393.0/380.5 | 245.9/247.0/248.4 | 274.8/273.5/272.9 | -35.1% | -28.1% | +10.7% | 300, 1.08 / 300, 1.08 | 3606 / 7708 | 1024 / 4096 / 4096 | 3606 / 486 | 288/292/290 | 299, 2589 | yes |
| 2560x1440 | t | c | 342.2/340.0/342.7 | 146.2/144.8/146.1 | 166.4/164.9/164.5 | -57.3% | -51.8% | +12.9% | 300, 4.08 / 300, 4.08 | 6299 / 14040 | 1024 / 8192 / 8192 | 6299 / 2020 | 292/296/295 | 299, 5327 | yes |
| 3840x2160 | s | a | 216.5/215.3/217.8 | 101.8/101.8/102.2 | 112.4/113.7/113.0 | -53.0% | -47.8% | +11.0% | 300, 2.03 / 300, 2.03 | 9260 / 19982 | 2048 / 16384 / 8192 | 9260 / 2397 | 296/296/295 | 299, 7680 | yes |
| 3840x2160 | s | b | 180.9/181.0/180.7 | 75.0/74.9/74.8 | 84.2/84.5/84.4 | -58.6% | -53.3% | +12.7% | 300, 3.03 / 300, 3.03 | 12624 / 27388 | 2048 / 16384 / 8192 | 12624 / 3813 | 296/296/296 | 299, 10738 | yes |
| 3840x2160 | s | c | 161.0/160.0/158.9 | 50.7/50.9/50.6 | 54.7/54.7/54.6 | -68.3% | -65.8% | +7.9% | 300, 6.03 / 300, 6.03 | 18819 / 44345 | 4096 / 32768 / 16384 | 18819 / 7899 | 296/296/296 | 299, 17453 | yes |
| 3840x2160 | t | a | 217.2/217.5/218.9 | 209.1/207.2/207.4 | 208.5/209.9/209.2 | -4.6% | -3.8% | +0.9% | 8, 3.0 / 8, 3.0 | 11815 / 24615 | 2048 / 4096 / 4096 | 11815 / 3517 | 6/6/6 | 8, 10245 | yes |
| 3840x2160 | t | b | 181.1/181.4/182.2 | 119.3/119.8/119.5 | 127.5/126.7/127.5 | -34.1% | -29.7% | +6.7% | 300, 1.08 / 300, 1.08 | 7797 / 16867 | 2048 / 8192 / 8192 | 7797 / 1259 | 296/296/296 | 299, 5339 | yes |
| 3840x2160 | t | c | 160.4/161.6/159.4 | 67.4/67.4/67.0 | 74.6/74.4/74.5 | -58.0% | -53.6% | +10.5% | 300, 4.08 / 300, 4.08 | 14133 / 31353 | 3837 / 16384 / 16384 | 14133 / 4636 | 296/296/296 | 299, 12142 | yes |

**one RX 9070 XT as both devices (WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full)**

| Size | Layout | Scen | fps off | fps cpu | fps gpu | cost cpu | cost gpu | gpu against cpu | syncs, images per sync (cpu / gpu) | us per sync cpu / gpu | app present p50 us off / cpu / gpu | dep part of the present us cpu / gpu | back-pressure gpu | submits ahead of the copy gpu: n, avg us | ok |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| 2560x1440 | s | a | 1441.7/1433.1/1429.9 | 487.1/488.8/486.4 | 547.6/549.5/548.3 | -66.0% | -61.7% | +12.6% | 300, 2.03 / 300, 2.03 | 1724 / 4221 | 512 / 2048 / 2048 | 1724 / 602 | 295/296/296 | 299, 1493 | yes |
| 2560x1440 | s | b | 1436.8/1420.1/1420.7 | 383.8/385.5/384.7 | 417.2/420.1/418.6 | -72.9% | -70.5% | +8.8% | 300, 3.03 / 300, 3.03 | 2279 / 5638 | 512 / 4096 / 3864 | 2279 / 893 | 296/296/296 | 299, 2064 | yes |
| 2560x1440 | s | c | 1321.6/1325.7/1315.2 | 263.4/264.7/264.0 | 282.0/281.2/281.5 | -80.0% | -78.7% | +6.6% | 300, 6.03 / 300, 6.03 | 3443 / 8534 | 512 / 4096 / 4096 | 3443 / 1477 | 296/296/296 | 299, 3204 | yes |
| 2560x1440 | t | a | 1437.5/1436.3/1438.2 | 1371.0/1371.4/1378.4 | 1376.8/1374.9/1372.8 | -4.6% | -4.4% | +0.3% | 8, 3.0 / 8, 3.0 | 2382 / 5408 | 512 / 512 / 512 | 2382 / 577 | 6/6/6 | 8, 1837 | yes |
| 2560x1440 | t | b | 1433.3/1425.9/1434.4 | 670.4/665.6/658.7 | 770.0/774.3/773.3 | -53.6% | -46.0% | +16.2% | 300, 1.08 / 300, 1.08 | 1198 / 2879 | 512 / 2048 / 2048 | 1198 / 328 | 278/286/284 | 297, 956 | yes |
| 2560x1440 | t | c | 1325.3/1325.3/1334.9 | 372.5/370.4/374.4 | 406.5/406.2/406.8 | -71.9% | -69.3% | +9.1% | 300, 4.08 / 300, 4.08 | 2358 / 5781 | 512 / 4096 / 4096 | 2358 / 902 | 296/296/296 | 299, 2110 | yes |
| 3840x2160 | s | a | 759.1/761.1/762.0 | 246.9/247.0/247.9 | 260.7/260.5/260.7 | -67.5% | -65.7% | +5.5% | 300, 2.03 / 300, 2.03 | 3713 / 9259 | 1024 / 4096 / 4096 | 3713 / 1622 | 296/296/296 | 299, 3496 | yes |
| 3840x2160 | s | b | 749.3/753.5/754.1 | 188.5/188.9/188.8 | 196.2/196.2/196.1 | -74.9% | -74.0% | +3.9% | 300, 3.03 / 300, 3.03 | 4961 / 12403 | 1024 / 8192 / 8192 | 4961 / 2262 | 296/296/296 | 299, 4760 | yes |
| 3840x2160 | s | c | 706.0/703.6/703.7 | 126.6/127.1/126.9 | 130.3/130.4/130.2 | -82.0% | -81.5% | +2.7% | 300, 6.03 / 300, 6.03 | 7506 / 18867 | 1024 / 8192 / 8192 | 7506 / 3591 | 296/296/296 | 299, 7293 | yes |
| 3840x2160 | t | a | 762.7/762.4/759.2 | 712.1/714.4/709.8 | 708.0/706.5/708.4 | -6.6% | -7.1% | -0.6% | 8, 3.0 / 8, 3.0 | 4883 / 11215 | 1024 / 1024 / 1024 | 4883 / 1564 | 6/6/6 | 8, 4093 | yes |
| 3840x2160 | t | b | 754.7/755.1/753.9 | 349.6/348.5/349.1 | 374.8/374.7/375.0 | -53.7% | -50.3% | +7.4% | 300, 1.08 / 300, 1.08 | 2548 / 6266 | 1024 / 4096 / 4096 | 2548 / 994 | 290/292/290 | 299, 2292 | yes |
| 3840x2160 | t | c | 703.7/703.6/703.3 | 183.3/182.8/183.0 | 189.4/189.3/189.3 | -74.0% | -73.1% | +3.4% | 300, 4.08 / 300, 4.08 | 5122 / 12796 | 1024 / 8192 / 8192 | 5122 / 2303 | 296/296/296 | 299, 4877 | yes |

Medians, frame rate against off (where something is copied every owner change; scenario a with targets in an attachment layout
copies only in its learning windows and differs by less than the spread):

| Setup | Size | s-a | s-b | s-c | t-b | t-c |
|---|---|---|---|---|---|---|
| pair | 2560x1440 | cpu -54.3%, gpu -48.2% (+13.4%) | -59.5%, -54.2% (+12.9%) | -68.4%, -64.7% (+11.8%) | -35.1%, -28.1% (+10.7%) | -57.3%, -51.8% (+12.9%) |
| pair | 3840x2160 | -53.0%, -47.8% (+11.0%) | -58.6%, -53.3% (+12.7%) | -68.3%, -65.8% (+7.9%) | -34.1%, -29.7% (+6.7%) | -58.0%, -53.6% (+10.5%) |
| same | 2560x1440 | -66.0%, -61.7% (+12.6%) | -72.9%, -70.5% (+8.8%) | -80.0%, -78.7% (+6.6%) | -53.6%, -46.0% (+16.2%) | -71.9%, -69.3% (+9.1%) |
| same | 3840x2160 | -67.5%, -65.7% (+5.5%) | -74.9%, -74.0% (+3.9%) | -82.0%, -81.5% (+2.7%) | -53.7%, -50.3% (+7.4%) | -74.0%, -73.1% (+3.4%) |

(in parentheses: gpu against cpu). Exactness with gpu on both setups (`afr_gamelike` c, 1280x720, 120 frames,
`WDB_AFR_AUDIT=10`, `WDB_LOG_LEVEL=debug`, both layouts): 11 / 11 audits ok, 60 / 60 B frames equal `AFR_EXPECT`, 120 syncs all
overlapped, no `AFR_DEP_FAIL`, in all four runs.

What the tables say. On the pair the overlapped copy gains 7 to 13 per cent of frame rate wherever images are copied every owner
change: the application's present no longer contains the copy (the dependency part of the present falls from 3.6-18.8 ms to
0.5-7.9 ms), but the copies' GPU time stays on both queues, and B (the integrated GPU) carries its frame plus its copy-out and
copy-in (17.8). It does not remove the cost: scenario t-b still loses 28 per cent at 2560x1440 (35 under cpu). What is left in
the present is back-pressure: 278 to 296 of 300 presents waited for the copy two owner changes earlier, on both setups; the two
transport slots per image (one per direction) bound how far the application can run ahead of the copies. On one card as both
devices the gain is 3 to 16 per cent; that setup runs both devices' frames and copies on one GPU, so it shows the CPU-side
saving at the RX 9070 XT's copy speed (cpu, t-b at 2560x1440: the whole copy 1.2 ms per sync, of which the copy-in 0.36 ms per
14.7 MB image; gpu: 0.33 ms left in the present) but not two GPUs working at once.

What it suggests for two equal cards, and how sure. Under cpu each owner change costs the application about 1.2 ms of present
time at 2560x1440 with one history image on RX 9070 XT copy speeds (one card as both), about 2.5 ms at 3840x2160; under gpu that
falls to 0.3-1.0 ms, the rest being back-pressure. On two cards each card would carry one copy-out and one copy-in per pair of
frames on its own queue (about 0.35 ms per 14.7 MB image each way at x16 on this card; PCIe 5.0 x8 per card would about double
that), so the overlapped form should recover most of the per-frame CPU wait: of the order of 1 ms per frame at 1440p with one
history image, more with several. How sure: moderately for the direction (both setups, every copying cell, gpu ahead of cpu by
more than the run-to-run spread, the one exception being 2160p t-a where nothing is copied after the learning window), weakly
for the size: one card as both serialises everything on one GPU, and the near-constant back-pressure means the result depends
on how long a frame takes against the copy on each card, which only two cards show. The default stays cpu; the day measures it
(`docs/TWO_CARD_DAY.md` row 20). Open: a third transport slot per direction (deeper ring) to measure against the back-pressure.

**The Direct3D programs on the pair with gpu** (`run_translate_hw.sh --gpu 0000:03:00.0 --pair 0000:74:00.0`, 256x256, 300
frames, `WDB_AFR_DEPSYNC_WAIT=gpu` exported to the runner, which passes it to every configuration; three repetitions;
d3d12_tri / d3d12_tri_off through Proton Experimental (vkd3d-proton), d3d11 through Proton 9.0 (DXVK)). Every run of every
configuration ran `wait=gpu` with every sync overlapped; d3d12_tri PASS 3 of 3 under `afr_owner` and `afr_dep` (300 syncs, the
same 318 images and 2 promotions as the cpu runs of 17.9); `neg_depsync_off` still fails as it must
(`readback_mismatch_frame_9`, 3 of 3); d3d11 PASS 3 of 3. Neither translator submitted on a second queue while a copy was in
flight (`second_queue_waits=0`), and no present waited for back-pressure at these frame rates. "us/sync" under gpu is the wall
time to the copy-in seen complete (it includes the time the copy-in waited in the reader's queue; d3d11's 8193-8410 us values are
two of its eight learning-window syncs waiting behind the program's own work); "present part": the dependency step's time inside
the program's present call.

| Label | Program | Config | verdict | result (frames, reason) | syncs | images | us/sync avg | promoted | wait | overlapped | present part us avg | back-pressure | second-queue waits | AFR_DEP_FAIL / AFR_OFF |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| gpu | d3d12_tri | afr_dep | PASS/PASS/PASS | pass 300 none/pass 300 none/pass 300 none | 300/300/300 | 318/318/318 | 75/94/82 | 2/2/2 | gpu/gpu/gpu | 300/300/300 | 7/7/6 | 0/0/0 | 0/0/0 | 0 / 0/0 / 0/0 / 0 |
| gpu | d3d12_tri | afr_owner | PASS/PASS/PASS | pass 300 none/pass 300 none/pass 300 none | 300/300/300 | 318/318/318 | 88/82/85 | 2/2/2 | gpu/gpu/gpu | 300/300/300 | 7/6/7 | 0/0/0 | 0/0/0 | 0 / 0/0 / 0/0 / 0 |
| gpu | d3d12_tri | neg_depsync_off | PASS (expected mismatch)/PASS (expected mismatch)/PASS (expected mismatch) | fail 10 readback_mismatch_frame_9/fail 10 readback_mismatch_frame_9/fail 10 readback_mismatch_frame_9 | -/-/- | -/-/- | -/-/- | -/-/- | -/-/- | -/-/- | -/-/- | -/-/- | -/-/- | 0 / 0/0 / 0/0 / 0 |
| gpu | d3d12_tri_off | afr_dep | PASS/PASS/PASS | pass 300 none/pass 300 none/pass 300 none | 9/9/9 | 19/19/19 | 161/187/183 | 2/2/2 | gpu/gpu/gpu | 9/9/9 | 31/29/32 | 0/0/0 | 0/0/0 | 0 / 0/0 / 0/0 / 0 |
| gpu | d3d12_tri_off | afr_owner | PASS/PASS/PASS | pass 300 none/pass 300 none/pass 300 none | 9/9/9 | 19/19/19 | 181/257/238 | 2/2/2 | gpu/gpu/gpu | 9/9/9 | 31/31/36 | 0/0/0 | 0/0/0 | 0 / 0/0 / 0/0 / 0 |
| gpu | d3d12_tri_off | neg_depsync_off | PASS/PASS/PASS | pass 300 none/pass 300 none/pass 300 none | -/-/- | -/-/- | -/-/- | -/-/- | -/-/- | -/-/- | -/-/- | -/-/- | -/-/- | 0 / 0/0 / 0/0 / 0 |
| gpu | d3d11 | afr_dep | PASS/PASS/PASS | pass 300 none/pass 300 none/pass 300 none | 8/8/8 | 8/8/8 | 451/8410/420 | 0/0/0 | gpu/gpu/gpu | 8/8/8 | 62/54/60 | 0/0/0 | 0/0/0 | 0 / 0/0 / 0/0 / 0 |
| gpu | d3d11 | afr_owner | PASS/PASS/PASS | pass 300 none/pass 300 none/pass 300 none | 8/8/8 | 8/8/8 | 4782/8193/4398 | 0/0/0 | gpu/gpu/gpu | 8/8/8 | 49/56/55 | 0/0/0 | 0/0/0 | 0 / 0/0 / 0/0 / 0 |

The layer used on the hardware was built from the branch before its last code change (a guard in the CPU-waited path for a
pool that failed under gpu first, `afr_depsync.cpp on_present`, a failure path these runs never reached) and before the knob
entered the known-knob table (`config.cpp`): its gpu runs logged one `config: unknown environment variable WDB_AFR_DEPSYNC_WAIT`
WARN each, which changes nothing else (the knob is read by name).


**Ruling 67a (2026-11-23, review 4 N3).** Ruling 67 made `auto` (the default) mean `gpu` on any pair of two physical devices.
Under the twin (two lavapipe devices) with packing at depth 2 the validation layer then reports VUID-vkQueueSubmit-pWaitSemaphores-03238
and VUID-vkQueuePresentKHR-pWaitSemaphores-03268: the application's binary semaphore is signalled by a batch queued behind the
copy-in's wait for a timeline value the layer signals later from the CPU, so when the application waits that binary semaphore
its signal is not yet "pending" as the spec requires (the wait-before-signal pattern, F3). RADV serves timeline semaphores with a
submit thread and runs this correctly (measured and soaked on the two RX 9070 XT); no other driver is verified. So `auto` is
`gpu` only when **both** devices are driven by RADV (`driverID` `VK_DRIVER_ID_MESA_RADV`): `wait_why=auto_radv_pair`; every other
pair of two devices runs `cpu` (`wait_why=auto_unverified_driver`), one device used as both `auto_same_device`. `gpu` asked by
name still forces the form anywhere. The bench: the twin runs its default (`cpu`) again; bench 25.5 runs the gpu form once under
`--twin` (`pk-vvl-gpu-d2-afr_dep_pingpong`) and judges it against `scripts/sanitize/vvl-exceptions-gpu-wait.tsv`, the main list
plus VX4 (03238) and VX5 (03268), both with the condition `overlap_gpu`; the step note lists them (`gpu_twin_excepted=`) so the
problem stays visible. The F3 stall stays an accepted open risk on the RADV pair.

### 17.11 Review items closed after the merge of 17.9 and 17.10 (2026-11-19, branch join-i)

**F6, the open part: an image after a proof break, contents only on the next device.** 17.9's first fix recorded both devices'
layouts as unknown at a promotion after a proof break, so the next owner change counted a layout change, but only when the
owner held the contents (`written_decision`: a layout change on a stale owner moves nothing worth sending). When the contents
were only on the next frame's device and frames on the owner had changed the image's layout, nothing moved: the next frame ran
on a copy in another layout than the one it was recorded against, for as long as the image was not written again.

What the layer does now:

- *Per-device layouts are followed at submit* for every tracked image, with channels or without (`afr_depsync.cpp
  apply_notes`): a recording's layout notes set the logical layout and the layout of each device that runs the recording, its
  full form or its xfer variant (`sync.cpp dsync_runs`, the same decision as `cb_for`: `afr_logic.h cb_variant`; the variant
  holds every barrier recorded outside a render scope and replays legacy render passes empty, so it changes layouts as the full
  recording does). Under `WDB_AFR_XFER=off`, or for a recording a device cannot run, that device's layout stays where it was.
  Cost: two stores per note, under the lock the notes already take.
- *A promotion after a proof break keeps the followed layouts* (`promoted_layouts`); a first promotion and a learning window
  still take the logical layout for both, as before.
- *A layout repair* (`layout_fix`, `run_fixes`): at a change of owner, an image whose next device holds the contents but rests
  them in another layout than the logical one gets one barrier on that device's half of the present queue, from its followed
  layout to the logical one (contents kept), before the next frame's work there (queue order), waited for on the CPU in both
  wait forms. A next device whose layout is not known is counted (`skip_layout`): a transition from UNDEFINED would discard the
  contents. Counted: `AFR_DEP_SYNC_TOTAL layout_fixes=`; DEBUG `AFR_DEP_LAYOUT_FIX`; a failure is `AFR_DEP_FAIL
  step=layout_fix_<step>` and turns AFR off.

So after a proof break, within one change of owner in each direction both devices hold the current contents in the layout
their next frame expects: the device holding the contents is repaired in place when it is the next one, and the other device
gets the transfer (its copy-in starts from UNDEFINED and ends in the logical layout) at the following owner change.

Tests: `tests/unit/test_afr_depsync_proof.cpp` (the followed layouts kept after a break; `layout_fix` in every case; the whole
sequence over two owner changes). Bench 19.19 (and 24:19.19 under `gpu`): `afr_dep_rtkeep` with `WDB_SMOKE_FREEZE_AT=15` (frame
15, a B frame, moves the target to TRANSFER_SRC and copies it; no frame writes it again; 46 frames, so 30 read it after the
break), with the xfer variant (`layout_a=6 layout_b=6` at the promotion, no repair) and with `WDB_AFR_XFER=off` (`layout_a=2
layout_b=6`, `layout_fixes=1`): frame 15 stale once, 15 of 15 later B frames right, `skip_layout=0`, `fails=0`, under cpu and
gpu. Before this change the same bench gave right pixels too (lavapipe ignores layouts, and with the xfer variant both copies
followed the barriers anyway), but no layouts in the promotion line and no repair: the bench case fails before on those checks,
the unit tests on the decisions.

**The overlapped copy: a device destroyed without an idle call** (open item of 17.10). `wdb_smoke`'s `WDB_SMOKE_EXIT_NO_IDLE=1`
(the `afr_dep_*` scenarios): after the last frame's fence the program destroys nothing and calls `vkDestroyDevice` at once
(`SMOKE_EXIT_NO_IDLE destroy_device_ms=`). Bench 24.9, `afr_dep_accum`, 31 frames (the last frame is A's, so nothing the program
waits for waits for its copy), `WDB_TEST_DSYNC_HOLD_MS=300`: under `gpu` the last copy is still held on the helper when
`vkDestroyDevice` is called; the destroy waited for it (about 300 ms; the deferred present's drain at `before_device_destroy` met
it first) and returned, the copy completed, every B frame right; under `cpu` the destroy took a few ms. The sanitizer bench's
N.10 runs the same under ASan + UBSan and ThreadSanitizer (no layer report; the layer's `MIRROR_LEAK` for the objects the program
left is expected there). The layer code was not changed for this: the test is new.

**The overlapped copy: a deeper ring** (open item of 17.10, test knob `WDB_TEST_DSYNC_RING=2|3|4`, default 2). n ring entries,
`(n + 1) / 2` transport slots per image and direction (1, 2, 2), each direction rotating over its slots; the job's slot travels
with it (`overlap::job_slot`, `may_start`). The default keeps one slot and two entries. `AFR_DEP_SYNC_TOTAL ring=<n>`. Bench 24.10
(n = 2, 3, 4 on `afr_dep_pingpong` and `afr_dep_accum`, 10 ms hold): every B frame right, no failure; lavapipe's frames are too
slow for back-pressure there (0 in every run). Hardware: 17.12 (back-pressure gone, frame rate within -2.2 to +3.1 per cent: the default stays 2).

**A repeated direction under `gpu`** (found while building the ring). Owner changes alternate direction, but a change that copies
nothing makes no job, so two consecutive jobs can go the same way (a -> b with a job, b -> a without, a -> b again). With two
entries the second job's entry was free while the first could still be in flight on the same channel slot: the transport would
refuse the second (`record_produce` misuse, AFR off). A job now also waits for any job in flight on its own direction and slot
(`overlap::may_start`, counted as back-pressure; unit-tested). In the alternating case nothing changes. Not reproduced in a bench.

**F10: the true-completion fence and a second queue** (19.4 "Which queue").

**Validation under the overlapped copy** (17.10): exception VX3, `docs/stage2b/background/sanitizer-findings.md` section 9.

### 17.12 The merged build on the hardware, and the deeper ring (2026-11-19, branch join-i)

Test machine of the earlier lanes (RX 9070 XT = A at 0000:03:00.0; the layer built from join-i at da87b2d under
`~/wdb-test/harden`, loaded through a private manifest; the installed kit untouched). `afr_gamelike` at 2560x1440 only, scenarios
b and c, layouts s and t, exec=owner ab, 300 frames, immediate, `WDB_TEST_CHAOS_B_MAX_MB=1024`, INFO log level, three runs per
cell, the conditions of a cell run one after the other inside each repetition; off = `WDB_AFR_DEPSYNC=off`, cpu = the defaults,
gpu = `WDB_AFR_DEPSYNC_WAIT=gpu`, ring 3 / 4 = gpu with `WDB_TEST_DSYNC_RING=3|4`. Setups as in 17.10. Every run: exit 0, `AFR_INIT
state=on` on both devices, no `AFR_OFF`, no `MIRROR_B_DEGRADED`; every gpu run `wait=gpu`, `overlapped` = `syncs`, `fails=0`,
`ring=` as asked. "Overlap lane medians": the same cells of 17.10's runs (its build before the merge). Commands, scripts and raw
logs: the lane's `scratchpad/tester/harden/`.

**afr_gamelike at 2560x1440 on the pair (A = RX 9070 XT, B = integrated GPU, chaos test mode)**

| Layout | Scen | fps off | fps cpu | fps gpu | fps gpu ring 3 | fps gpu ring 4 | cost cpu | cost gpu | gpu against cpu | ring 3 / 4 against gpu | overlap lane medians off / cpu / gpu (its build) | merged against overlap lane: cpu / gpu | back-pressure gpu / ring 3 / ring 4 (medians) | back-pressure us gpu / ring 3 / ring 4 | dep part of the present us cpu / gpu / ring 3 / ring 4 | syncs, images per sync | ok |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| s | b | 382.1/381.4/383.9 | 156.2/155.5/155.2 | 177.7/177.3/175.8 | 177.3/176.4/176.7 | 178.0/176.8/178.6 | -59.3% | -53.6% | +14.0% | -0.3% / +0.4% | 384.8 / 156.0 / 176.1 | -0.3% / +0.7% | 291 / 0 / 0 | 572257 / 0 / 0 | 5871 / 1931 / 17 / 16 | 300, 3.03 | yes |
| s | c | 337.9/343.5/340.8 | 108.2/108.0/108.0 | 120.9/121.0/119.7 | 117.8/119.0/118.3 | 119.0/119.2/118.8 | -68.3% | -64.5% | +11.9% | -2.2% / -1.6% | 341.6 / 107.8 / 120.5 | +0.2% / +0.3% | 296 / 0 / 0 | 1068875 / 0 / 0 | 8617 / 3600 / 26 / 25 | 300, 6.03 | yes |
| t | b | 393.0/387.7/368.6 | 245.6/242.7/242.8 | 266.4/269.4/270.4 | 277.5/270.9/276.6 | 277.7/277.7/273.4 | -37.4% | -30.5% | +11.0% | +2.7% / +3.1% | 380.5 / 247.0 / 273.5 | -1.7% / -1.5% | 284 / 0 / 0 | 124788 / 0 / 0 | 3630 / 430 / 10 / 11 | 300, 1.08 | yes |
| t | c | 333.9/330.6/335.1 | 146.5/146.0/145.1 | 165.6/165.5/164.1 | 166.7/167.0/167.1 | 166.8/167.0/166.3 | -56.3% | -50.4% | +13.4% | +0.9% / +0.8% | 342.2 / 146.1 / 164.9 | -0.1% / +0.4% | 296 / 0 / 0 | 601945 / 0 / 0 | 6298 / 2033 / 19 / 20 | 300, 4.08 | yes |

**afr_gamelike at 2560x1440 on one RX 9070 XT as both devices (WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full)**

| Layout | Scen | fps off | fps cpu | fps gpu | fps gpu ring 3 | fps gpu ring 4 | cost cpu | cost gpu | gpu against cpu | ring 3 / 4 against gpu | overlap lane medians off / cpu / gpu (its build) | merged against overlap lane: cpu / gpu | back-pressure gpu / ring 3 / ring 4 (medians) | back-pressure us gpu / ring 3 / ring 4 | dep part of the present us cpu / gpu / ring 3 / ring 4 | syncs, images per sync | ok |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| s | b | 1417.4/1425.0/1438.2 | 382.4/379.3/382.3 | 418.2/418.1/414.1 | 415.6/418.2/417.3 | 417.9/416.8/414.0 | -73.2% | -70.7% | +9.4% | -0.2% / -0.3% | 1420.7 / 384.7 / 418.6 | -0.6% / -0.1% | 296 / 0 / 0 | 262650 / 0 / 0 | 2283 / 891 / 12 / 12 | 300, 3.03 | yes |
| s | c | 1322.3/1318.8/1295.5 | 261.6/258.1/261.2 | 280.9/281.2/280.6 | 279.9/279.7/279.0 | 280.0/279.0/280.2 | -80.2% | -78.7% | +7.5% | -0.4% / -0.3% | 1321.6 / 264.0 / 281.5 | -1.1% / -0.2% | 296 / 0 / 0 | 433683 / 0 / 0 | 3452 / 1469 / 19 / 20 | 300, 6.03 | yes |
| t | b | 1402.7/1411.2/1414.4 | 663.2/666.1/662.7 | 761.2/772.4/765.6 | 765.6/766.0/771.7 | 767.7/762.7/770.9 | -53.0% | -45.7% | +15.4% | +0.1% / +0.3% | 1433.3 / 665.6 / 773.3 | -0.4% / -1.0% | 277 / 0 / 0 | 93947 / 0 / 0 | 1198 / 323 / 7 / 8 | 300, 1.08 | yes |
| t | c | 1324.0/1323.0/1322.6 | 367.8/368.3/368.2 | 403.3/403.2/403.3 | 404.9/401.8/402.1 | 403.1/402.4/400.7 | -72.2% | -69.5% | +9.5% | -0.3% / -0.2% | 1325.3 / 372.5 / 406.5 | -1.2% / -0.8% | 296 / 0 / 0 | 268312 / 0 / 0 | 2361 / 912 / 15 / 15 | 300, 4.08 | yes |

What the tables say. The merged build measures what the overlap lane measured: every median within 1.7 per cent of 17.10's (cpu and
gpu, both setups), and gpu ahead of cpu by 7.5 to 15.4 per cent, as there. The deeper ring removes the back-pressure entirely (277
to 296 presents of 300 waited under the ring of two; 0 with three or four entries) and the dependency step's part of the
application's present falls from 0.3-3.6 ms to 7-26 us, but the frame rate moves by -2.2 to +3.1 per cent against the ring of
two: the copies' GPU time on both queues, not the present's wait, bounds these runs. It is not better on every cell (pair s-c
-2.2 / -1.6 per cent, same s-b and s-c within -0.4 per cent), so two stays the default and `WDB_TEST_DSYNC_RING` stays a test knob.
On two equal cards the copies would overlap the other card's frame; whether the deeper ring then pays is for the two-card day.

Exactness under gpu (`afr_gamelike` c, 1280x720, 120 frames, `WDB_AFR_AUDIT=10`, debug log, both layouts, both setups, ring 2 and
ring 4): 11 / 11 audits ok and 60 / 60 B frames equal `AFR_EXPECT` in all eight runs; 120 syncs, all overlapped, no `AFR_DEP_FAIL`.

The Direct3D programs on the pair with gpu (as 17.10: `run_translate_hw.sh --gpu 0000:03:00.0 --pair 0000:74:00.0`, 256x256,
300 frames, `WDB_AFR_DEPSYNC_WAIT=gpu` exported, three repetitions): d3d12_tri PASS 3 of 3 under `afr_owner` and `afr_dep` (300
syncs, 318 images, 2 promoted, every sync overlapped), `neg_depsync_off` still fails as it must (`readback_mismatch_frame_9`, 3 of
3), d3d12_tri_off PASS, d3d11 PASS 3 of 3; no back-pressure, no second-queue wait, no `AFR_DEP_FAIL` or `AFR_OFF`: what 17.10
measured.

| Label | Program | Config | verdict | result (frames, reason) | syncs | images | us/sync avg | promoted | wait | overlapped | present part us avg | back-pressure | second-queue waits | AFR_DEP_FAIL / AFR_OFF |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| gpu | d3d12_tri | afr_dep | PASS/PASS/PASS | pass 300 none/pass 300 none/pass 300 none | 300/300/300 | 318/318/318 | 81/82/77 | 2/2/2 | gpu/gpu/gpu | 300/300/300 | 7/7/7 | 0/0/0 | 0/0/0 | 0 / 0/0 / 0/0 / 0 |
| gpu | d3d12_tri | afr_owner | PASS/PASS/PASS | pass 300 none/pass 300 none/pass 300 none | 300/300/300 | 318/318/318 | 87/92/89 | 2/2/2 | gpu/gpu/gpu | 300/300/300 | 7/7/7 | 0/0/0 | 0/0/0 | 0 / 0/0 / 0/0 / 0 |
| gpu | d3d12_tri | neg_depsync_off | PASS (expected mismatch)/PASS (expected mismatch)/PASS (expected mismatch) | fail 10 readback_mismatch_frame_9/fail 10 readback_mismatch_frame_9/fail 10 readback_mismatch_frame_9 | -/-/- | -/-/- | -/-/- | -/-/- | -/-/- | -/-/- | -/-/- | -/-/- | -/-/- | 0 / 0/0 / 0/0 / 0 |
| gpu | d3d12_tri_off | afr_dep | PASS/PASS/PASS | pass 300 none/pass 300 none/pass 300 none | 9/9/9 | 19/19/19 | 160/172/181 | 2/2/2 | gpu/gpu/gpu | 9/9/9 | 29/28/32 | 0/0/0 | 0/0/0 | 0 / 0/0 / 0/0 / 0 |
| gpu | d3d12_tri_off | afr_owner | PASS/PASS/PASS | pass 300 none/pass 300 none/pass 300 none | 9/9/9 | 19/19/19 | 162/179/203 | 2/2/2 | gpu/gpu/gpu | 9/9/9 | 29/29/29 | 0/0/0 | 0/0/0 | 0 / 0/0 / 0/0 / 0 |
| gpu | d3d12_tri_off | neg_depsync_off | PASS/PASS/PASS | pass 300 none/pass 300 none/pass 300 none | -/-/- | -/-/- | -/-/- | -/-/- | -/-/- | -/-/- | -/-/- | -/-/- | -/-/- | 0 / 0/0 / 0/0 / 0 |
| gpu | d3d11 | afr_dep | PASS/PASS/PASS | pass 300 none/pass 300 none/pass 300 none | 8/8/8 | 8/8/8 | 384/449/435 | 0/0/0 | gpu/gpu/gpu | 8/8/8 | 62/65/63 | 0/0/0 | 0/0/0 | 0 / 0/0 / 0/0 / 0 |
| gpu | d3d11 | afr_owner | PASS/PASS/PASS | pass 300 none/pass 300 none/pass 300 none | 8/8/8 | 8/8/8 | 428/418/405 | 0/0/0 | gpu/gpu/gpu | 8/8/8 | 66/69/66 | 0/0/0 | 0/0/0 | 0 / 0/0 / 0/0 / 0 |

### 17.13 Review of the overlapped copy and the newest code (2026-11-19, branch join-i)

Nine findings. What changed:

- F1 (high). After `WDB_LIVE=off`, B was put to rest without waiting for overlapped copies in flight, so a copy could be cut off
  half-way on B. `live_logic.h b_rest_after_live_off` now also needs `copies_in_flight=0` (`afr::dsync::jobs_in_flight`); the
  reason is `copies_in_flight` (unit test `test_live.cpp`, bench 24.11).
- F2 (medium). The second-queue rule (`before_submit`) ran before the submit's route was read. A present on another thread
  could take its job and move the owner in between, and the submit then went to the new owner without waiting for the copy. The
  rule now runs after `route_now` and before any queue lock. After a wait the route is read again (source check
  `tests/tools/test_dsync_submit_order.py`).
- F3 (medium). The second-queue CPU wait can hold back a submit that signals a timeline value which frame N's work, and so the
  copy-out, waits for. The result is a stall of one `WDB_WAIT_LIMIT_MS` and then AFR off. Not fixed: 17.10 no longer says this
  path cannot deadlock, and it names the open item.
- F4 (low). A failure the helper finds now turns AFR off at the end of the frame being submitted (`AFR_OFF_PENDING`, applied in
  `end_present`), not in the middle of that frame. Bench 24.6 checks `presents_stale=0`.
- F5 (low). When a drain before freeing an image's channels times out, the channels are kept (leaked and counted
  `channels_kept`) and not freed under a job that may still hold them. A cpu fallback that meets the same timeout turns AFR off.
  No bench case reaches the timeout on lavapipe (a job would have to outlast two job bounds while the program destroys a copied
  image).
- F6 (low). A job whose processing threw is now resolved (`abandon`) and does not leave the reader's queue waiting for ever.
  Bench 24.12 uses `WDB_TEST_DSYNC_FAIL=throw:5`.
- F7 (low). The true-completion fence's render queue is now noted after the submit returned and belongs to the current frame
  only (cleared at each present). A frame whose render work went to more than one queue is unstamped (`td_other_queue`).
- F8 (low). At the end of a dynamic-rendering scope, an attachment in a read-only layout with storeOp STORE or NONE keeps its
  contents (no event; `dep_track.h att_end`). Before, this was logged as a Discard. NONE in a writable layout, and the legacy
  render pass's storeOp NONE, stay a Discard: whatever the scope wrote is undefined.
- F9 (low). Under gpu, `AFR_DEP_SYNC_TOTAL us_avg` / `us_max` are now the time the present spent on the copy, as under cpu. The
  job's wall time is `job_us_avg` / `job_us_max` (appended). `ahead_n` counts only submits whose half on the reader runs the
  application's recording (`overlap::counts_ahead`).

### 17.14 Ruling 63: the learning run, a profile from spoiled images (`WDB_AFR_LEARN`, lane w10-learn, 2026-11-20)

**Why.** Direct3D 12 and OpenGL keep a render target's contents when it is bound (load operation LOAD), so a target that a game
draws over in full looks to the layer like a read of last frame's picture, and the layer cannot see what shaders sample. The
selection (17.5-17.9) therefore promotes nearly every render target of a real engine: about 670 MB per change of owner in
Cyberpunk 2077 and 87 images (about 185 MB per change of owner in owner mode) in Unigine Superposition. Copying that at every
change of owner makes alternate frames slower than one card. Ruling 63: with both devices drawing every frame, spoil one candidate
image on device B, compare B's finished frame with A's, and write what was found as a dependency profile.

**What it does.** `WDB_AFR_LEARN=1` with `WDB_AFR_EXEC=both` and `WDB_AFR_VERIFY=1` (otherwise one WARN and learning stays off):

1. The pattern becomes `b` (`afr: WDB_AFR_LEARN=1: pattern ab -> b ...`): every frame is handed over from B and compared with A's
   rendering of it. Under `ab` only every second frame is compared, and an image that only the frames of one parity read (one
   image of a ping-pong pair) would never be tested.
2. Candidates are the images the selection would synchronise in owner mode: the measure-only form of the selection (17.6) runs in
   exec=both (`state=would_promote`), and each image it chooses becomes a candidate, named as a profile names it (signature and
   creation ordinal). Two images with the same signature are told apart by the ordinal. A candidate gets the transport's usage at
   creation (as under `auto`) and two transport channels when it is admitted (`AFR_LEARN_CANDIDATE`).
3. Baseline: 30 compared frames (`WDB_AFR_LEARN_BASELINE`) with nothing spoiled. All bit-equal: the yardstick is exactness.
   Otherwise the largest number of differing texels and the largest channel difference seen are the noise floor (`state=noisy`).
4. Trials: a group of candidates (`WDB_AFR_LEARN_GROUP`, 8; 1 = one at a time) is spoiled for `WDB_AFR_LEARN_FRAMES` (30) frames.
   Before each frame, at the present of the previous frame, the layer fills B's copy of each member with a value no game is
   expected to hold in a whole image (colour 0.734 / 0.109 / 0.969 / 0.297, integer formats a 0x5A pattern, depth 0.367 and stencil
   0x5A): on B's half of the present queue, after B's previous frame and before its next one, a barrier from UNDEFINED to
   TRANSFER_DST over every mip, layer and aspect, `vkCmdClearColorImage` or `vkCmdClearDepthStencilImage`, a barrier back to the
   layout B's copy rests in; waited for on the CPU. A is never touched. This asks owner mode's question in exec=both: B draws the
   frame from a copy of the image that is not A's; does the frame change?
5. After a trial every admitted candidate is copied from A to B (the repair: the transfer's own A -> B path), then
   `WDB_AFR_LEARN_SETTLE` (6) frames pass before the next trial. Every ninth trial is a control trial (nothing spoiled): if it
   differs beyond the floor, the floor is raised to it (`state=control_differs`, WARN). Since review W12-F1 (2026-11-20) the raised
   floor no longer makes anything not needed on its own: a search or level trial is not needed only when it is so against the
   baseline's floor too; a trial within only the raised floor is uncertain (`why=within_control_floor`), so a single image is
   retried against the control nearest to it (ruling 64) and a group is split. Since W12-F2, when both halves of a group judged
   needed or uncertain come back not needed, their members are uncertain (`AFR_LEARN_RESULT ... why=halves_inconsistent`,
   policy=transfer evidence=uncertain), in the image search and in the level search alike.
6. Judging (`afr_learn_logic.h judge`): exact floor: any differing frame means needed. Noisy floor: a frame is within the floor
   when neither its differing texels nor its largest difference exceed the floor's, clearly above it when its differing texels
   exceed twice the floor's plus 0.1 per cent of the frame (a spoiled image that reaches the picture changes whole areas, noise does
   not double), and uncertain otherwise or when the difference could not be measured (a format the verify does not decode). Any
   frame above: needed; else any uncertain: uncertain; fewer than half the trial's frames compared: uncertain; else not needed.
   Uncertain counts as needed in the profile.
7. Search (`afr_learn_logic.h Search`): a group that changes nothing clears every member; one that changes the frame is split in
   halves, each tried again, down to single images. A member that could not be spoiled during a trial (its layout on B unknown) is
   tried again, then marked not learnable. If B fails during a trial, its members are needed and learning stops.
8. The profile (`WDB_AFR_LEARN_OUT`, default `<WDB_LOG_DIR or .>/wdb-learned-<pid>.profile`) is written after each decided trial,
   when every candidate is decided (`state=idle`, with the final table `AFR_LEARN_TABLE` and `AFR_LEARN_SUMMARY`) and at exit. The
   format is version 1 of `afr_dep_profile.h` with nothing new in its syntax: needed and uncertain images
   `image sig=<sig> ord=<n> policy=transfer when=written`, not-needed images `image sig=<sig> ord=<n> policy=discard`, each with a
   comment giving the evidence. Not learnable and untested images are comment lines only. An image written in fewer than a quarter
   of the presents it was looked at (a texture rendered once at loading) is also a comment only, even when spoiling it changed
   nothing (`rarely_written`): the trial cannot see owner mode's case of a copy the other device never wrote, and keeping it
   synchronised costs one copy per write. An image the profile does not name falls back to the selection in owner mode.
9. The person at the screen is not shown spoiled frames: during learning a frame of B that differs is logged at INFO
   (`AFR_VERIFY ... learn=1 shown=a`) and A's own picture is presented instead (the bytes the copy-in carries are A's). A learning
   run therefore does not flicker; it runs at exec=both's speed less one handover per frame.

**Not learnable.** Compressed and multi-planar formats, multisampled and sparse images (the selection does not pick these as
candidates anyway), an image whose transport channels cannot be made (`no_channel`), and an image whose layout on B is unknown at
every spoil point of two trials (`never_spoiled`; Superposition's 1024x1024 D16 shadow maps, created with flags 0x1000, are all
this case: not investigated). Their profile lines are comments; the selection decides them in owner mode.

**Owner mode with a learned profile.** Under the default `WDB_AFR_DEPSYNC=auto`, `WDB_AFR_PROFILE` decides what it names: a
`policy=transfer` image is tracked from creation and copied at a change of owner when its owner wrote it; a `policy=discard`
image is left out of the selection (`AFR_DEP_IMAGE state=left_out`) but keeps the transport's usage and is followed for layouts;
an image the profile does not name is a candidate of the selection as before. With the audit on (`WDB_AFR_AUDIT=<n>`), a left-out
image the audit finds different (`stale_propagated`, `diverged`, `claim_broken`) is synchronised from the next present on for the
rest of the run, with one WARN line: `AFR_DEP_PROFILE_PROMOTED ... audit=<class>`. Use an odd audit period: under pattern `ab` an
even one only ever audits A's frames, and a stale read in B's frames is then never seen (measured: with `WDB_AFR_AUDIT=4` the
negative control below audited clean while 113 of 120 B frames were wrong; with 5 the audit promoted the image at frame 6).
Statistics: `AFR_DEP_SYNC_TOTAL ... profile_left= profile_left_bytes= profile_saved_syncs= profile_saved_bytes= profile_promoted=`
and, every 256 presents (a program stopped from outside never writes the totals), `AFR_DEP_SYNC_PERIOD` with the cumulative
syncs, images and bytes. Lines: `docs/MIRROR_LOG_FORMAT.md` "The learning run and learned profiles".

**Knobs** (`config.cpp`; none changes a default; meat3 writes none of them):

| Knob | Default | Meaning |
|---|---|---|
| `WDB_AFR_LEARN` | `0` | `1`: the learning run (needs `WDB_AFR_EXEC=both`, `WDB_AFR_VERIFY=1`, two devices that give bit-equal frames or a measured noise floor) |
| `WDB_AFR_LEARN_FRAMES` | `30` | compared frames per trial (4-1000) |
| `WDB_AFR_LEARN_GROUP` | `8` | candidates spoiled together in a first trial (1-64), halved on a difference |
| `WDB_AFR_LEARN_SETTLE` | `6` | frames after a trial's repair before the next (2-1000) |
| `WDB_AFR_LEARN_BASELINE` | `30` | compared frames with nothing spoiled before the first trial (4-10000) |
| `WDB_AFR_LEARN_OUT` | unset | the profile file |

**The recipe: learn, then play.**

1. Learn: the game with `WDB_MODE=afr WDB_AFR_EXEC=both WDB_AFR_VERIFY=1 WDB_AFR_LEARN=1 WDB_AFR_LEARN_OUT=<dir>/<game>.profile`
   on two devices that give bit-equal frames (two identical cards; or one card where B may execute). Play every kind of scene: the
   menu, a few minutes of gameplay in two or three places, a cut-scene if there is one; each new scene's images are tried as they
   appear. Done when `AFR_LEARN state=idle` is the last `AFR_LEARN` line after the last new scene (the table and the summary follow
   it). About a minute of play per hundred candidates at 50-60 frames a second.
2. Play: owner mode (the defaults) with `WDB_AFR_PROFILE=<dir>/<game>.profile` and an odd `WDB_AFR_AUDIT` (61 in play): compare
   `AFR_DEP_SYNC_PERIOD` images and bytes per sync and the frame rate with a run without the profile; any
   `AFR_DEP_PROFILE_PROMOTED` names an image to change to `policy=transfer` (or learn again in that scene).

**Tests.** `tests/unit/test_afr_learn_logic.cpp`: the knob counts, the spoil kind of each format class and what is not learnable,
the exact floor, too few frames, a Cyberpunk-like noisy floor (within, clearly above, between, not measured), the search one at a
time, halving groups finding two needed images among twenty in 15 trials, a member never spoiled, B failing, the profile read back
by the profile parser (transfer, discard, unknown, uncertain), rarely written images. `wdb_smoke afr_gamelike --gl-load load`
(GAMELIKE.md): the lighting target and the history being written are drawn over in full without a clear, as Direct3D 12 and
OpenGL engines bind them. Bench `scripts/test-afr-lavapipe.sh` step 29.

**Measured on lavapipe** (bench step 29, 128x72, `WDB_AFR_LEARN_FRAMES=8 WDB_AFR_LEARN_SETTLE=4 WDB_AFR_LEARN_BASELINE=12`, 420 frames;
2026-11-20, one lavapipe device as A and B): every learning run found exactly the two histories: targets resting sampled with the
extra images 7 candidates (11 trials in groups of 8, 7 one at a time), without them 4 (5 trials); resting in an attachment layout 6
and 3. Owner ab with the profile learned without the extras, `WDB_AFR_AUDIT=5`, 80 frames: sampled 3.21 -> 1.22 images and
118 272 -> 45 056 bytes per sync, attachment 2.31 -> 1.32 images and 84 992 -> 48 640 bytes, every B frame right, audits 15 / 15 ok;
the negative control: 13 of 32 B frames wrong, promoted at frame 6, 19 of 19 right after the history reset.

**Measured: wdb_smoke on the RTX 5080** (one card as A and B, `WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full WDB_TEST_MEM=no_shared
WDB_AFR_TRANSPORT=memcpy`; `afr_gamelike` 640x360, `--gl-history on --gl-hist-extra 3 --gl-load load --gl-rt-layout attachment`
with the bench's light load). The truth the scenario knows: only the two history images (R8G8B8A8_UNORM, ordinals 2 and 3)
carry what a later frame shows; the lighting target (ordinal 1) is drawn over in full, the depth history, motion vectors and
exposure are read by a copy nothing uses and then cleared.

| Run | Result |
|---|---|
| learning, 700 frames | baseline 30 frames exact; 6 candidates; 11 trials + 1 control (clean), idle at frame 483; needed exactly ordinals 2 and 3 (spoiled: 27-29 of 30 frames differ, up to every texel, delta up to 242), not needed the other four (0 of 30 frames differ) |
| owner ab, defaults, `WDB_AFR_AUDIT=4`, 240 frames | B frames 120 / 120 right; 6 promoted; 5.07 images and 3 747 844 bytes per sync; audit 59 / 59 ok |
| owner ab, learned profile, same | B frames 120 / 120 right; 1.07 images and 986 880 bytes per sync; `profile_left=4`; audit 59 / 59 ok |
| owner ab, the profile with ordinal 2 changed to `policy=discard`, `WDB_AFR_BUFWRITE=owner`, `WDB_AFR_AUDIT=4` | 113 of 120 B frames wrong; the audit clean (it only audits even frames, A's) |
| the same with `WDB_AFR_AUDIT=5` | audit frame 5 `stale_propagated` for ordinal 2, `AFR_DEP_PROFILE_PROMOTED ... ord=2 frame=6 audit=stale_propagated`; B frames wrong until the scenario's next history reset (frame 32: an accumulation that went wrong stays wrong until the program resets it), 83 of 83 right from frame 33 |

The negative control needs `WDB_AFR_BUFWRITE=owner` with `--gl-hist-extra 3`: the extras' one-texel copies into a device buffer
make ruling 60 run every frame on both devices (`AFR_BOTH_REASON reason=buf_xfer`), so nothing is split and nothing can be stale.

**Measured: Unigine Superposition through Zink on the RTX 5080** (the superpos lane's case `s4-same-afr-both`, REALAPPS.md: one
card as A and B, B forced to execute, `WDB_TEST_MEM=no_shared WDB_AFR_TRANSPORT=memcpy WDB_AFR_REPORT=1 WDB_BUDGET_PCT=50`, window
1280x720, the Medium preset's 1920x1080 frame; this lane's build, which is join-l: its read-back merge runs, about 220 merges a
second, so every rate here is below the w10-readback build's; the comparisons are within this build). Frame rate from MangoHud's
Vulkan layer over 20 s after 25 s; images and bytes per change of owner from the difference of two `AFR_DEP_SYNC_PERIOD` lines;
present time from the recon's `present_us` (p50). No kernel line after any run. Commands, profiles and line extracts: scratchpad
`tester/learn/` of the lane.

Learning: on the fixed frame (`-mode 0 -frame 900`, 240 s, 12 846 frames) and on the moving benchmark (`-mode 0`, the 17 scenes,
which ended at 177 s, 12 889 frames): the baseline was exact over 30 frames, and the first control trial (trial 9) then differed
in 3-7 texels by 1 (`control_differs`): the floor became noisy (4-7 texels, delta 1). Probably state the repair does not reach
(something derived from a spoiled image that is not a candidate); not investigated. Results:

| Learning run | Candidates | Needed | Uncertain | Not needed | Not learnable | Trials | Idle at frame | Bytes needed / not needed |
|---|---|---|---|---|---|---|---|---|
| fixed frame | 92 | 2 | 3 | 73 | 14 | 36 + 4 controls | 1 223 (last new candidate decided at 10 329) | 53.7 MB / 269.1 MB |
| moving benchmark (final build) | 89 | 2 | 2 | 72 (30 of them rarely written) | 13 | 32 + 3 controls | 9 358 | 44.9 MB / 267.1 MB |

Needed: the R16G16B16A16_SFLOAT 1920x1080 target with 11 mips (spoiled: up to 20 texels differ by 1) and the B10G11R11_UFLOAT
960x540 target (about 17 900 texels, delta up to 81); uncertain: two or three R8G8B8A8_UNORM 1920x1080 targets (up to 26 texels
by 1). The moving benchmark's profile: 4 `policy=transfer`, 42 `policy=discard`, the rest comments.

Owner mode (`-mode 0`, the defaults against `WDB_AFR_PROFILE=<the moving benchmark's profile>`):

| Run | fps | Present p50 | Images per change of owner | MB per change of owner | Promoted by the selection | Audit |
|---|---|---|---|---|---|---|
| exec=both (for reference) | 61.6 | | | | | |
| owner, defaults | 33.5 | 15.8 ms | 43.0 | 184.9 | 88 | |
| owner, learned profile | 58.2 | 3.3 ms | 4.0 | 40.8 | 52 (copied when written; 40 images left out) | |
| owner, learned profile, `WDB_AFR_AUDIT=61` | 53.5 (p99 75.9 ms: the audit frames) | 3.4 ms | 4.0 | 40.8 | 54 | 58 / 58 ok, nothing promoted |

The first profile (fixed frame, before the rarely-written rule) left out 26 textures written once while the benchmark loaded (a
4096x2048 image with 13 mips and 24 text-sized images of about 100 texels high): the first audit (frame 61) found them
`stale_propagated` and promoted all 26 (`AFR_DEP_PROFILE_PROMOTED`); every later audit was clean (59 / 60 ok). That is what the
rarely-written rule now prevents. A frame-by-frame comparison of owner-mode frames with an exec=both reference was not possible:
the benchmark's frame 900 is not the same picture from one frame to the next (the first and centre texels of 300 consecutive B
frames take 265 different pairs in exec=both too, 280 and 283 in owner mode without and with the profile); the audit is the evidence that the picture stayed right.

What it means: the learned profile took the copy at each change of owner from 43 images and 185 MB to 4 images and 41 MB, the time
in the present from 15.8 to 3.3 ms, and owner mode from 33.5 to 58.2 fps on this build, with the audit clean. On one card owner mode
cannot be faster than both devices drawing everything by much (both share the GPU) and this build's read-back merge limits every
mode; on two cards 41 MB per change of owner is about 1.4 ms at PCIe 5.0 x8 (about 30 GB/s), against about 6 ms for 185 MB.

**Open.** The repair copies candidates only: state outside them (buffers, images the selection did not pick) that a spoiled image
reached stays different on B, which is the likely cause of Superposition's control-trial difference; the floor then takes it in.
The shadow maps' unknown layout on B (`never_spoiled`). A profile is evidence about the scenes played: a scene not played can read
an image the profile leaves out; the audit with an odd period catches it at the cost of its hitches. Images created in another
order (another level loaded first, a resize) get other ordinals: the profile does not name them and the selection decides them.
Not run: a learning run on two cards, a learning run with a noisy baseline from the start (Cyberpunk's 3D scene), the learning run
through vkd3d-proton.

### 17.15 Ruling 66: each card keeps its own history (`WDB_AFR_HISTORY=own`, lane w11-learn2, 2026-11-20)

**Why.** What two-card drivers of the past did: nothing is copied, and each card reads the history it wrote itself two frames
earlier. It costs no copy and may shimmer, ghost or show a double image on movement, by game. The owner asked for it as a toggle.
It is off by default (`WDB_AFR_HISTORY=sync`); nothing changes unless it is set.

**What it does.** Under `WDB_AFR_EXEC=owner`, at each present after which the next frame belongs to the other device, every
image dependency synchronisation would copy is looked at (`afr_own_history.h`, the decision in `afr_depsync.cpp` `on_present`):

- The layer counts, per image and per device, the frames that device owned and after which the recon saw the image written
  (the same write counters `when=written` uses). An image qualifies when both devices wrote it in at least three quarters of
  their own frames, each looked at at least four times.
- When it first qualifies, that change of owner is its last synchronisation: it is copied if the copy was due (or the other
  device already holds the newest contents), so that neither device starts from contents it never had. From then on it is never
  copied again (`AFR_DEP_OWN ... state=own`, once per image). If the reader's copy rests in another layout than the next frame was
  recorded against, the layer moves it there with a barrier (contents kept), as for any image the reader holds.
- An image written less often keeps being synchronised as before: one rendered once at loading or refreshed now and then (the
  other device would otherwise never have its contents), and each half of a ping-pong pair under `ab` (each half is written by
  one device only: kept own, a device would read its own copy of the other half, which it never writes).
- A profile line `policy=own` does the same for one image whatever the switch says: the image is a transfer image until its first
  write has been copied to the other device, then it is kept own. A reader older than this build does not know `policy=own` and
  skips the line (`AFR_PROFILE_ERROR reason=bad_value`): the selection then decides that image. A reader of this build reads a
  policy it does not know as `policy=transfer` (`AFR_PROFILE_ERROR reason=unknown_policy`, the line kept), so a future policy can
  never leave an image out on a reader that does not know it.
- The audit (section 18) compares an image kept own as any other, but a difference is expected: it is classed `own_history`
  (never `stale_propagated`, `diverged` or `claim_broken`), the frame is not a mismatch for it, and the image is never promoted
  (`AFR_AUDIT ... own_history=<n>`, `AFR_AUDIT_STATS ... own_history=<n>`, `AFR_AUDIT_SUMMARY ... own_history=<n>`).
- `WDB_AFR_VERIFY=1` with the switch set logs once that frames reading a history kept own are expected to differ from a
  synchronised run. The verify needs `exec=both`, where both devices draw every frame and the switch does nothing, so it never
  sees such a difference.
- Statistics (appended): `AFR_DEP_SYNC_TOTAL ... history=<sync|own> own_images=<n> own_bytes=<n> own_saved_syncs=<n>
  own_saved_bytes=<n>` and the same on `AFR_DEP_SYNC_PERIOD` (now every 256 presents in owner mode, with or without a profile),
  so the gain is read next to the frame rate. `own_saved_syncs` counts image copies not made (an owner change at which one was
  due), `own_saved_bytes` their bytes.
- meat3: the setting **History images** next to **Vsync** on the Baconator page (*Copied between the cards* / *Each card keeps
  its own*), `meat3-baconator set history=own`, and per game; written to `wdb.conf` as `WDB_AFR_HISTORY=own` only when not `sync`.

**Proof on the twin software devices** (`scripts/test-afr-lavapipe.sh` step 30, with and without `--twin`). `afr_gamelike` has a
mode for it: `--gl-history single` keeps one history image updated in place every frame (a scratch target draws history + step,
then a copy writes it back), restarting over two frames every 32 frames; `--gl-static on` adds an image rendered once, in frame 0.
The scenario prints `AFR_EXPECT_OWN`: the pixels when each of two alternating devices reads the history it wrote two frames
earlier (`gamelike_logic.h` `gl_hist_own`). At 128x72, owner `ab`, 100 frames, `WDB_AFR_HISTORY=own`: the history, the scratch, the
G-buffer, the lighting target and the depth target became own at frame 7 (5 images, 184,320 bytes); there was no transfer after
frame 7 (8 synchronisations in the run, all before; 368 image copies not made); B's frames equalled `AFR_EXPECT` before frame 8,
lay between `AFR_EXPECT_OWN` and `AFR_EXPECT` (each channel) until the next restart of the history, and equalled `AFR_EXPECT_OWN`
exactly from frame 32 on (34 of 34; 31 of them differ from `AFR_EXPECT`): the difference is the two-frame-old history and nothing
else. The image rendered once was not kept own and its colour is in every B frame. With `WDB_AFR_AUDIT=5`: 19 audits, 19 ok, 48
image results `own_history`, no mismatch, nothing promoted. The default on the same scenario: 50 of 50 B frames right, nothing own,
100 synchronisations of 150,773 bytes on average. The ping-pong history (`--gl-history on`) under `own`: its two halves stayed
synchronised and 50 of 50 B frames were right. A profile with `policy=own` for the history and an unknown policy for the scratch:
only the history was own (from frame 0), the scratch was tracked `policy=transfer`, B frames right in every phase.

**What is not known.** How it looks in a game: the switch is judged by eye. On a game, read `own_images`, `own_bytes` and the frame
rate against the default; nobody judged a picture on the RTX 5080 runs of this lane (section 17.17).

### 17.16 Rulings 64 and 65: uncertain images settled, needed images learned level by level (lane w11-learn2, 2026-11-20)

**Ruling 64: an uncertain image is tried again instead of carried.** In Unigine Superposition two 1920x1080 R8G8B8A8 targets
(17 MB) came out "uncertain" (17.14): spoiled, up to 26 texels differed by 1, against a floor of 4 to 7 texels by 1 from the run's
control trials. Three changes:

- *Retries.* An image a trial of its own judged uncertain is tried again alone, `WDB_AFR_LEARN_REPEATS` times (default 3; 0 is the
  old behaviour). Each repeat is a control trial (nothing spoiled) of `WDB_AFR_LEARN_RETRY_FRAMES` compared frames (default 90)
  and then a trial with only that image spoiled, of the same length, both after a full repair (`AFR_LEARN_RETRY`). A repeat is
  judged by comparing the two sets of frames (`afr_learn_logic.h` `judge_sets`): needed when the spoiled frames differ where nothing
  ever differs (an exact control and an exact floor), when they show a larger difference than any frame with nothing spoiled, or
  when they differ in more texels than the control's frames (a one-sided Mann-Whitney test over the per-frame counts of differing
  texels, z >= 3.0, about p = 0.0013); not needed otherwise; uncertain when a difference could not be measured. The repeats together
  (`settle`): needed or not needed when they all agree, uncertain only when they disagree. The image's profile line and
  `AFR_LEARN_TABLE` say `retries=<needed>/<not needed>/<uncertain>`.
- *The wider repair.* After a trial the repair copies from A to B every image the selection could copy (every image with the
  transport's usage: the automatic candidates and a profile's images), not only the candidates admitted; an image without a channel
  gets an A -> B channel for this (`AFR_LEARN state=repair ... images=<n> new_channels=<n> no_channel=<n> layout_unknown=<n>`). It
  cannot reach buffers, images without the transport's usage, and images whose layout is unknown; the line says so. The learning
  run's speed does not matter.
- *The profile keeps uncertain apart.* An uncertain image's line is `policy=transfer when=written evidence=uncertain`, followed by
  a plain `policy=transfer when=written` line for the same image. A reader of this build matches the first line; a reader that does
  not know `evidence=` skips it (`AFR_PROFILE_ERROR reason=unknown_key`) and uses the second, so it copies the image as needed.
  `WDB_AFR_PROFILE_UNCERTAIN=transfer|discard` (default `transfer`) says what owner mode does with such an image: `discard` leaves it
  out as `policy=discard` would (followed by the audit, promoted if found different; `AFR_DEP_IMAGE state=left_out ...
  evidence=uncertain`). Exactness stays the default: nothing is left out on a guess.

Bench (step 29.6, lavapipe, with and without `--twin`): `WDB_TEST_LEARN_NOISE=300:6` (test only: 30 per cent of equal compared
frames count as differing in 1 to 6 texels by 1, a noisy pair on a renderer whose frames are exact) and 30-frame retries: the
baseline was noisy (5 texels by 1); three images first came out uncertain, each was tried again three times (z between -1.26 and
1.90) and settled as not needed (`retries=0/3/0`); the answer was the scenario's known one, the two histories, with nothing
uncertain, at frame 807 of 1600. 29.7: the learned profile with a needed history marked `evidence=uncertain`: under the default
every B frame was right; under `discard` 13 of 32 B frames were wrong until the audit promoted the image. Unit tests on recorded
samples (`tests/unit/test_afr_learn_logic.cpp`), among them Superposition's figures: the old judgement could only say uncertain;
with 60 of 90 spoiled frames differing in 8-26 texels against 9 of 90 control frames in 4-7, the retry says needed (z above 5); with
the spoiled frames drawn from the control's distribution it says not needed.

**Ruling 65: a needed image is learned level by level.** Superposition's 22 MB needed image is a 1920x1080 R16G16B16A16_SFLOAT
target with 11 mip levels. When an image is judged needed (by a trial of its own, or by its retries) and has more than one mip
level, the run goes on inside it (`WDB_AFR_LEARN_LEVELS=1`, the default; `0` turns it off): subsets of its levels are spoiled
(a clear of only those levels on B), first the two halves, then halves of every half that changes the frame, down to single
levels (`AFR_LEARN_TRIAL ... kind=level dim=mips subset=<levels>`); then the same over its array layers when it has several.
The levels (layers) whose spoiling never changed a frame are not needed; the rest are (a level that could not be spoiled counts
as needed). If no level alone is needed although the whole image is, the image stays whole (`levels=levels_inconsistent`).
`AFR_LEARN_LEVELS ... dim=<mips|layers> count=<n> needed=<list>`. The profile line names what is needed with the optional fields
`need_mips=<list>` / `need_layers=<list>` (`0`, `0-3`, `0,2,5-7`; absent means all), followed by a plain `policy=transfer` line: a
reader that does not know the fields skips the first line and copies the whole image (checked in
`tests/unit/test_afr_learn_logic.cpp` by renaming the keys).

Owner mode copies only those subresources: the image's transport channels are made with a subset (`xfer::Shape mip_mask`,
`layer_base` / `layer_count`; `afr_depsync_logic.h` `subset_of`): the copy-out, the host step and the copy-in move only the named
levels (one range of layers: the smallest that holds every named layer, `subset_why=layers_hull` when that is more), the slot and
`bytes=` shrink accordingly, and the audit (which reads through the same channels) compares only those levels. The copy-in still
moves the whole image from `UNDEFINED`: the levels left out hold nothing a later frame reads, which is exactly what spoiling them
showed. A named level the image does not have keeps the image whole (`subset_why=subset_out_of_range`). `AFR_DEP_IMAGE
state=tracked ... mip_mask=0x<m> layers=<base>+<count> subset_why=<w>`.

Bench (steps 29.8 and 29.9): `afr_gamelike --gl-mips on` adds two images of 4 levels written every frame, of which the next frame
reads only the base level of the first (texel (0,0)) and only the last level of the second (the centre texel). The learning run
found the two histories and the two mip images needed, the first `need_mips=0` and the second `need_mips=3`, in 8 level trials.
Owner `ab` with the audit every 5th frame, 80 frames: the default selection 253,056 bytes per synchronisation; the learned profile
without its `need_mips=` lines (each mip image whole) 142,976; the learned profile 82,496 (the second mip image's channel is 576
bytes, the first's 36,864); every B frame right and the audit clean (15 of 15) in all three.

**Measurement D: how much of a needed image changes per write.** The owner asked whether copying only changed tiles would pay.
Nothing of the kind is built; the learning run measures it (`WDB_AFR_LEARN_TILES=1`, the default; `0` turns it off): every 32
frames it reads back device A's copy of each needed image (up to 8, through the image's A -> B channel, as the audit reads) at one
frame and at the next, and when the image was written in between it counts the share of 64x64-texel tiles of the base level that
differ at all (`afr_learn_logic.h` `tiles_changed_pct`; up to 64 samples per image). `AFR_LEARN_TABLE ... tiles_changed_pct=<min>/
<median>/<max>` (`-`: no sample) and the profile line's comment carry it. In `afr_gamelike` every needed image is redrawn in full,
so every tile changes (100.0/100.0/100.0, bench 29.8). A share well below 100 in a game would mean a tiled copy could pay there.

Measured on Superposition: section 17.17.

### 17.17 Rulings 64-66 measured on Unigine Superposition (RTX 5080 as both devices, 2026-11-20)

Unigine Superposition through Zink on the owner's RTX 5080 as device A and device B (B forced to execute: `WDB_TEST_SAME_DEVICE=1
WDB_TEST_B_EXEC=full WDB_TEST_MEM=no_shared WDB_AFR_TRANSPORT=memcpy WDB_BUDGET_PCT=50`), 1280x720 window, the moving benchmark
(`-mode 0`); frame rate from MangoHud over 20 s after 25 s; one run per case. Images and megabytes are per change of owner (under
`ab` every present is one): `AFR_DEP_SYNC_PERIOD` images and bytes divided by its frame count. Commands: the learning lane's
(17.14), scripts kept in the lane's scratch directory (`tester/learn2/COMMANDS.txt`). Nobody looked at the screen: the picture is not
judged, only the audit and the counters.

Baseline, join-m (d80158b, with the read-back merge the learning lane did not have):

| Case | fps | present p50 | images / MB per change of owner |
|---|---|---|---|
| exec=both | 115.0 | 0.40 ms | (nothing copied) |
| owner, defaults | 44.2 | 15.7 ms | 43.0 / 185.1 |
| owner, the learning lane's profile | 101.7 | 3.40 ms | 4.09 / 41.3 |

This lane's build (55eab59), learning run on the moving benchmark (240 s, 25,143 frames): the baseline was exact (30 frames) and
stayed exact: 3 control trials, none differed; the wider repair copied 533-539 images after each trial (481 channels made for it,
19-20 images with an unknown layout left out). 89 candidates: 2 needed (11.3 MB: the R8G8B8A8 1920x1080 target ord=2, 8.8 MB, up to
150 texels by 1; the B10G11R11 960x540 target, 2.5 MB, up to 9,225 texels by 60), 65 not needed (202.6 MB), 22 not learnable
(`never_spoiled`: 12 D16 shadow maps, two 4096x2048 13-level textures, small UI targets, one 1920x1080 target), none uncertain,
none untested; 30 trials, finished at frame 1,112 and re-checked as new images appeared until frame 20,070. With an exact floor no
image was uncertain, so no retry ran (ruling 64's retries did not act here); the 11-level R16G16B16A16_SFLOAT target was judged not
needed as a whole (30 of 30 frames equal with it spoiled, in a group of two), so no level search ran (ruling 65 did not act here).
The learning lane's run had called that target needed and two R8G8B8A8 targets uncertain against a noisy floor; with the wider
repair the floor was exact and those calls did not recur. Measurement D: the needed R8G8B8A8 target changed 98.4/100.0/100.0 per
cent of its 64x64 tiles between consecutive writes (min/median/max), the B10G11R11 target 90.4/100.0/100.0 (128 samples): a tiled
copy would not pay for these two.

Owner mode with this build:

| Case | fps | present p50 | images / MB per change of owner | audit |
|---|---|---|---|---|
| the new profile | 106.3 | 3.06 ms | 3.08 / 15.4 | (off) |
| the new profile, `WDB_AFR_AUDIT=61` | 86.1 (p99 68.9 ms: the audit frames) | 3.39 ms | 3.08 / 15.4 | 104 of 104 ok, nothing promoted |
| `WDB_AFR_HISTORY=own` | 153.9 | 0.10 ms | 0.08 / 0.39 | (off) |
| `WDB_AFR_HISTORY=own`, audit 61 | 117.9 | 0.10 ms | 0.11 / 0.53 | 144 of 144 ok; 25 audits reported images as `own_history` |
| `own` with the new profile | 154.3 | 0.09 ms | 0.05 / 0.28 | (off) |
| `own` with the new profile, audit 61 | 118.8 | 0.10 ms | 0.07 / 0.37 | 144 of 144 ok, `own_history=0` in every audit |

With `own` alone 71 images (467 MB) were kept own by the end, among them an 8192x8192 D16 shadow map (134 MB) and the 11-level
R16G16B16A16_SFLOAT target; with the profile 29 images (286 MB), the two needed ones among them. The rest of the copies under
`own` are images written now and then. What these runs say: the new profile moves 15.4 MB per change of owner against 41.3 MB with
the learning lane's profile and 185 MB at the defaults (106.3 against 101.7 and 44.2 fps; on one card the copy is a memcpy through
host memory, so present time hardly falls below 3 ms); keeping histories own removes nearly all copying (0.3-0.4 MB) and reaches
154 fps, more than exec=both's 115 because each frame is drawn once. Whether the picture is acceptable with `own` is not known:
nobody saw it. On one card A and B share the GPU, so none of these frame rates is a two-card frame rate.

### 17.18 Ruling 67: the copy-in lands at the first touch (`WDB_AFR_DEPSYNC_AT=start|touch`, lane w13-late, 2026-11-23)

**Why.** On two RX 9070 XT (round 2, `dist/reports-2616904/twocard/round2/ROUND2.md`) a scene without frame-to-frame images
scales 1.92-1.98x in owner mode, and `afr_gamelike` with one 2560x1440 history read by every frame runs at 0.43-0.48x of one
card in every configuration. The copy is cheap (15.3 MB, 0.35-0.5 ms in the present under `gpu`); the order is not: under
`gpu` the copy-in is the first thing on the reader's queue, it waits (timeline semaphore) for the other card's whole frame, and
the reader's whole next frame queues behind it. The cards take turns. Ruling 67 moves the copy-in to just before the first
application submit that may use the history. Code: `src/layer/mirror/afr_depsync.cpp` (`flush_held`, `cancel_held`,
`close_frame`, `cb_facts`, `decide_submit`, `touch_submit`, and the held paths of `present_gpu`, `process`, `abandon`,
`drain_jobs`, `on_present`, `before_submit`), the pure parts in `afr_depsync_touch.h` (tests
`tests/unit/test_afr_depsync_touch.cpp`); `afr_depsync_overlap.h` gains `Wait::Auto`, `wants_gpu` and `Outcome::in_held`.

**1. `gpu` by default on two physical devices (since ruling 67a: on a pair of two RADV devices only, `wait_why=auto_radv_pair`;
cpu otherwise, `auto_unverified_driver`; review 5 F6).** `WDB_AFR_DEPSYNC_WAIT` is now `auto|cpu|gpu`, default `auto`: `gpu` when A and B
are two physical devices (`icd.cpp same_physical_device` false; `MDev::pair_two`, decided in `device.cpp` before the create
chain is built, so the layer enables `timelineSemaphore` itself as under `gpu`), `cpu` on one physical device used as both
(`WDB_TEST_SAME_DEVICE`, the Docker benches on lavapipe). Every fallback of 17.10 still applies (`wait_why=` names it); the
fallback WARN is written only when `gpu` was asked by name. `AFR_DEP_INIT` now always carries `wait_knob= wait_why= at=
at_knob=`; `wait_why` is a fallback's reason, `auto_two_devices`, `auto_same_device`, or `none` (asked by name and in use, as before).

**2. The held copy-in (`WDB_AFR_DEPSYNC_AT=touch`, default `start`; only under `gpu` in use, else `at=start at_why=wait_cpu`).**
At the owner-change present the copy-out is recorded and submitted as before; the copy-in is recorded (its fence reset) but
not submitted: the job is published with `in=Held` and becomes `Dev::held` (at most one: the next present flushes it before it
can make another job; both under `job_mu`, before the present returns and the owner moves, so a submit routed to the new owner
sees it). The held copy-in is submitted on the reader's half of its present queue, still behind its timeline wait, by
`flush_held` (under `hold_mu`, then the queue's lock; lock order `pool_mu -> hold_mu -> queue`), at the first of:

| Path | Where | `flush=` |
|---|---|---|
| an application submit that may touch an image of the job (below) | `before_submit` -> `touch_submit`, before the route's halves and any queue lock, each round of the second-queue loop | `touch_tracked` / `touch_blind` |
| the next present (a frame with no touching submit, a frame with no submit on the reader at all) | top of `on_present`, before the F6 layout fixes and the next copy-out | `present` (`off` when AFR is off then) |
| `vkQueueWaitIdle`, `vkDeviceWaitIdle`, `vkDestroyImage` of a copied image, the audit's readback (images and buffers), a learning window that drops its channels, the fallback to cpu, device destruction (`quiesce`) | `drain_jobs` flushes before it waits | `drain` |
| a submit the second-queue rule (17.10 step 5) would hold for the job | `touch_submit`, before the rule's wait (the job cannot resolve without its copy-in) | `second_queue` |
| AFR off (any reason) | the next application submit or present | `off` |
| the helper's bound | `process`: after it signalled the value it waits (bounded, `job_bound_ns`) until the copy-in left the held state; when the bound passes it submits it itself (WARN `AFR_DEP_OVERLAP state=held_bound`) | `bound` |

Back-pressure needs nothing new: a held copy-in is flushed at the next present, before that present takes a ring entry. The
helper learns that the copy-in was submitted from `Job::in` under `job_mu` (`job_cv` is notified by every flush); it signals the
value as before even while the copy-in is held (`plan_after_out`: `in_submitted || in_held`), so a copy-in flushed after the
copy-out completed runs at once. A reader that cannot be called (B out of use) is not signalled, and its held copy-in is
cancelled (`cancel_held`: `in=Failed`, never submitted); a flush that fails (B out of use at the flush, a lost queue) is logged
by the flush (`AFR_DEP_FAIL step=b_out_of_use|b_queue_lock|submit`, AFR off at the frame's end), and `finish` then counts only
the source side busy. An abandoned job (`process` threw, review F6) cancels its held copy-in first. The copy-out side is unchanged.

**3. "May touch" (`touch::decide`, pure).** For each command buffer of the submit (`cb_facts`): `names` when an event of the
recon's access log (`dep::DepLog`, which carries every executed secondary's events) names an image of the job directly (copy,
blit, resolve, clear, barrier, storage), through a view of it (dynamic-rendering attachments, push descriptors) or through a
framebuffer holding such a view (legacy render passes, `g_fb`), or when the layer's own layout notes (`CbState::dsync_note`)
name one or overflowed; `log` / `full` when that log exists and lost nothing (`dropped == 0`: no event lost to the cap, every
executed secondary had a log); `blind` when it draws or dispatches. The submit touches image X when a command buffer names it
(`touch_tracked`), or when one is blind while X's layout as the application's earlier submits left it (`Img::layout`) is one a
shader can read (`touch_blind`), or when one has no complete log (undecided: counted in `undecided=`, flushed as `touch_blind`).
Readable means every layout but the attachment-only ones, the transfer layouts, PRESENT_SRC and PREINITIALIZED (`UNDEFINED`
counts as readable: 0 is also the layer's "unknown"). One job per owner change: the first touch of any of its images flushes it
(ruling 67 point 4). A submit that does not touch leaves the image's layout as it was: a layout change needs a barrier naming
the image or a render pass using it, both of which the log records, so the copy-in recorded against that layout is still right
when it lands.

**What the recon cannot tell, and is treated as a touch.** The recon follows push descriptors only. It does not resolve ordinary
descriptor sets, and not bindless ones, to the images they hold (`dep_record.cpp bind_sets` counts bindless binds and nothing
else; there is no record of a set's image views at bind time). So it cannot tell which command buffers read an image through a
descriptor set: every command buffer that draws or dispatches is blind, whatever it binds. What would be needed: at
`vkUpdateDescriptorSets` / descriptor copies / templates, the image views each set holds, and at bind time those of the bound
sets (bindless sets would stay blind: their reads are indexed in the shader). Not built here (ruling 68's learned anchors are the
other road). Consequence: touch can move the copy-in only past submits in which the history rests in a layout no shader can
read (an attachment or transfer layout), which is how a renderer that leaves its last target in its last-use layout behaves,
and not past a blind submit while the history rests sampled or in GENERAL (vkd3d-proton keeps most resources in GENERAL).

**Lines.** `AFR_DEP_SYNC` (DEBUG, under `gpu`) is written when both the copy is complete and its frame is closed (the next
present), with ` at=<start|touch> flush=<why> land=<n> frame_submits=<n> held_us=<n>` appended. `AFR_DEP_SYNC_TOTAL` gains
` at= at_knob= flush_start= flush_touch_tracked= flush_touch_blind= flush_present= flush_drain= flush_second_queue= flush_off=
flush_bound= undecided= held_us_avg= held_us_max= landed= land_avg= frame_submits_avg= land_first= land_last=`.
`docs/MIRROR_LOG_FORMAT.md` "the copy-in at the first touch".

**Scenario.** `wdb_smoke afr_gamelike --gl-split off|late|early` (default off: one command buffer, one submit, unchanged) and
`--gl-hist-rest sampled|attachment` (default sampled). `late`: steps 0-3 (uploads, depth, G-buffer, lighting: the GPU load) in a
submit of their own, then the temporal pass (reads last frame's history, writes this frame's), then the post and the readback
(waits for the acquire, signals the present's semaphore and the slot's fence). `early`: steps 0-4 in the first submit (the
history is read there), the post in the second. `attachment`: the two ping-pong history targets rest in COLOR_ATTACHMENT_OPTIMAL;
the temporal pass moves the one it reads to SHADER_READ_ONLY, the post the one it reads, both go back after the post. The
expected pixels (`AFR_EXPECT`, the self-check) are those of the unsplit frame.

**Measured (two RX 9070 XT, tester-pc, 2026-11-23; `dist/reports-2616904/twocard/late/LATE.md`, tables `TABLES.md`).** `afr_gamelike`
2560x1440 IMMEDIATE, 600 frames, `--gl-history on --gl-rt-layout attachment --gl-queries off --gl-iters 4000` (round 2's load),
three runs per cell, runs of a group interleaved, `WDB_AFR_PATTERN=ab`, A 0000:03:00.0, B 0000:07:00.0, this lane's native build
through `VK_IMPLICIT_LAYER_PATH`. Every AFR run: `AFR_INIT state=on` on both devices' lines, no `AFR_OFF`, no `MIRROR_B_DEGRADED`,
no `AFR_DEP_FAIL`, `wait=gpu wait_why=auto_two_devices` (the new default). Busy / clock: medians of 4 Hz sysfs samples.

| Frame shape | Config | fps median (x one card) | runs | self-check bad | copy-in landed | A busy % / MHz | B busy % / MHz |
|---|---|---|---|---|---|---|---|
| split late, history rests as attachment | one card, no layer | 98.9 (1.00) | 99.0, 98.9, 98.8 | 0 | - | 100 / 3027 | - |
| | owner, at=start | 46.1 (0.47) | 46.1, 46.1, 46.0 | 0 | submit 0 of 3, 599 of 599 | 55 / 1512 | 53 / 1228 |
| | owner, at=touch | **163.0 (1.65)** | 163.0, 163.1, 162.9 | 0 | submit 1 of 3 (the temporal pass), 591 of 599 `touch_tracked`; 8 at submit 0 (learning window) | 96 / 3151 | 100 / 3171 |
| | owner, WDB_AFR_DEPSYNC=off (wrong pictures) | 189.6 (1.92) | 189.6, 189.6, 189.1 | 581 of 600 | - | 96 / 3060 | 99 / 3139 |
| | exec=both | 95.7 (0.97) | 95.7, 95.7, 95.9 | 0 | - | 100 / 3040 | 98 / 3141 |
| split early (history read in submit 0) | one card | 99.0 | | 0 | - | | |
| | owner, start / touch | 45.8 / 45.6 (0.46 / 0.46) | 46.0, 45.5, 45.8 / 45.6, 45.6, 45.8 | 0 / 0 | touch: submit 0 of 2, all `touch_tracked` | 54 / 1504, 54 / 1497 | 53 / 1213, 54 / 1222 |
| unsplit (round 2's frame) | one card | 98.9 | | 0 | - | | |
| | owner, start / touch | 45.8 / 45.7 (0.46 / 0.46) | 45.8, 45.8, 45.9 / 45.7, 45.7, 45.9 | 0 / 0 | touch: submit 0 of 1, 591 `touch_blind` (the history is read through a descriptor; the barrier names only this frame's target) | 54 / 1498, 54 / 1501 | 54 / 1216, 54 / 1212 |
| split late, history rests sampled | one card | 98.9 | | 0 | - | | |
| | owner, start / touch | 46.0 / 46.1 (0.47 / 0.47) | 46.0, 46.0, 46.2 / 46.0, 46.1, 46.1 | 0 / 0 | touch: submit 0 of 3, 591 `touch_blind` (the heavy submit draws while the history rests SHADER_READ_ONLY) | 55 / 1510, 54 / 1510 | 54 / 1231, 53 / 1234 |

Pictures: `WDB_AFR_AUDIT=61` on separate runs (split late touch and start, early touch, unsplit touch, split sampled touch): 9 of 9
audits `result=ok` in each, self-check 0 bad. exec=both with `WDB_AFR_VERIFY=1` (split late): `verify_ok=300 verify_mismatch=0`.
Held time (touch, split late): 1.5 ms on average from the present to the flush. Under touch the present still waits for the copy
two owner changes earlier (back-pressure 595 of 600, 4.6 ms of the present on average); a third ring entry
(`WDB_TEST_DSYNC_RING=3`) changes nothing (162.3 fps). The rest of the gap to 1.92x is the dependency chain each frame keeps: the
reader's temporal pass waits for the other card's whole frame, its copy-out, the helper's CPU round trip and the copy-in.

Regressions: `afr_gpuload --gpu-load 5171` (no history, 400 frames): one card 77.3, owner 153.0 (1.98x, start) and 152.8 (1.98x,
touch; nothing is copied, nothing held). Direct3D (round 2's runner with this layer, `WDB_AFR_DEPSYNC_AT=touch` exported; Proton
Experimental and 9.0): d3d12_tri PASS under `afr_owner` and `afr_dep` (30 of 30 readbacks; 300 syncs, the copy-in at submit 1
of 4, 299 `touch_tracked`), `neg_depsync_off` fails as it must (readback mismatch), d3d11 PASS (8 syncs, landed at submit 0).
Unit tests: `ctest` 7 of 7 on the machine (`test_afr_depsync_touch.cpp`, `test_afr_depsync_overlap.cpp` among them).

#### 17.18.1 As reviewed (REVIEW R1-R7 of 72322b6, rulings "Ruling 67, as built and reviewed"; lane w13-late, 2026-11-23)

`touch` stays behind the knob (default `start`). What changed, each with the test that failed before the change:

| Finding | Fix | Test |
|---|---|---|
| R1 a held copy-in submitted after the application destroyed its image or freed its memory | `vkDestroyImage` is hand-written (`memory.cpp hw_vkDestroyImage`, `codegen/mirror_overrides.txt`): for a tracked image, `before_destroy_image` drains every job (a held copy-in is flushed first) **before** the driver's destroy, under `start` too; `vkFreeMemory` does the same (`before_free_memory`) when a tracked image is bound to the memory. The copy-in command buffer names the B image, the channel's staging (layer-owned, freed after the drain in `forget`) and nothing else of the application (no view: it copies whole images). `flush_after_destroy=` counts a held copy-in that names a destroyed image (must be 0) | bench 32.5: `afr_gamelike --gl-hist-extra 1 --gl-drop-extra 40` frees the depth history's memory and destroys it after fence waits only. With the 72322b6 order the run crashed (SIGSEGV at the drop, lavapipe); now `flush_after_destroy=0`, `destroy_drains` above 32.1's, every B frame right |
| R2 a second-queue submit made while the present is between taking the ring entry and publishing the held copy-in waits for the helper's bound (up to 61 s) | the second-queue CPU wait is `touch::wait_second_queue`: it wakes when a copy-in becomes held (the present notifies `job_cv`), drops `job_mu`, flushes it (`flush=second_queue`) and waits on | `test_afr_depsync_touch_review.cpp` (the reviewer's model test): 72322b6's wait form is kept as the negative control and waits the bound; the fixed form returns at once |
| R3 the held copy-in queued behind a non-touching batch that waits on a timeline value the second-queue rule holds on the CPU | under `touch`, a submit on the copy-in's queue that waits on a TIMELINE semaphore (`kFlagTimeline`; an unknown semaphore counts) lands the copy-in first: `flush=touch_wait`. Binary waits do not count | `touch::on_submit(..., timeline_wait)` cases (72322b6 had no such input: the copy-in stayed held) |
| R4 `Img::layout` is one layout for the whole image | an image that ever had a layout note covering less than the whole image (a barrier's subresource range short of the mips, layers or aspects; a render pass on a view of part of it, `g_view_part`) is `partial` and counts as shader-readable in the decision (`touch::readable_for_decision`) | `decide(blind, COLOR_ATTACHMENT, partial)` is `Blind` (72322b6: `None`); `covers_whole` cases |
| R5 aliasing is not a touch | every binding of a device with dependency-sync state is kept per memory object (`on_bind`, from `vkBindBufferMemory*` / `vkBindImageMemory*` / sparse binds; the requirement size); a job with an image whose range overlaps another binding, or that was bound by a bind the layer did not see, is not held: its copy-in goes at the start (`nohold_aliased=` / `nohold_unbound=`). What the layer does not track: the destruction of buffers and untracked images (their bindings stay until the memory is freed), so an image in a suballocated heap whose ranges are reused counts as aliased from then on; a memory object with more than 256 bindings counts as aliased for every tracked image in it. Both can only stop a hold | `hold_refused` / `ranges_overlap` cases |
| R6 `vkQueueBindSparse` is not a flush point | it flushes a held copy-in (`flush=bind_sparse`) and its binds count as bindings (R5); a sparse job image is never held (`nohold_sparse=`; ruling 61 never registers one today, so this is a guard) | `hold_refused` cases |
| R7 tests and lines | the four-thread test lets the present and the submitter overlap (the present takes the ring entry, publishes later) and models the second-queue wait through `wait_second_queue`; pending `AFR_DEP_SYNC` lines are written at quiesce (the last job's line, under `start` too); `tools/kit_report.py` no longer reports `auto_two_devices` / `auto_same_device` as a fallback (`fell back:` names only real fallbacks) | `test_afr_depsync_touch.cpp` four-thread case; `test_kit_report.py` `test_p6_overlap_fields` |

**Measured after the fixes (tester-pc, two RX 9070 XT, final build; `dist/reports-2616904/twocard/late2/LATE2.md`).** Split late,
history resting as an attachment, 3 interleaved runs: one card 98.9 fps, owner start 46.2 (0.47x), owner touch 163.1 (1.65x,
copy-in at submit 1 of 3, `nohold_*` 0); self-check 0 bad everywhere, audit 9 of 9, exec=both verify 300 of 300. No history
(`afr_gpuload 5171`): 77.3 / 153.0 / 152.9 (1.98x). **R5 on the translation layers:** every job of d3d12_tri (vkd3d-proton) and
d3d11 (DXVK) is refused (`nohold_aliased` = syncs): vkd3d-proton binds a buffer over its whole heap allocation (16 MiB) and DXVK
one over its chunk (4 MiB), and every image placed there overlaps it (`AFR_DEP_ALIAS`). The copy-in then lands at the start, as
`start`; pictures right (12 of 12 runner results as expected). Under R5 as ruled, `touch` (and the anchors built on it) helps
only images with memory of their own.

Bench step 32 (`scripts/test-afr-lavapipe.sh --steps 32`, lavapipe, `WDB_AFR_DEPSYNC_WAIT=gpu` asked by name since one physical
device means `cpu` under `auto`): 32.1 split late under touch: every B frame right, the copy-in at submit 1 of 3 (`land_avg`
0.95: the first frames are the learning window); 32.2 start: submit 0; 32.3 split early and 32.4 unsplit under touch: submit 0,
as start; 32.5 R1; 32.6 the game-session lines below.

#### 17.18.2 The lines a game session prints (ruling 68 package L; RULING-68-design.md sections 10 and 11.4)

Under `WDB_AFR_REPORT=1` (the recon asked for, not the one ruling 54 turns on by default; `MDev::dsync_lines`) a device with
dependency-sync state prints, at bounded rates: `AFR_DEP_SKEL` (the frame's skeleton per owner: submits on the present queue with
a command buffer, tokens, `fp_hash`, stability), `AFR_DEP_JOBPOS` (per sampled job: each image's resting layout, its first
tracked use in the reader frame by submit and command buffer, the blind command buffers before it, where ruling 67 landed the
copy-in), `AFR_DEP_GPUPOS` (**CPU** submit times, `clock=cpu`: GPU timestamps between the application's submits would need a
layer submit or command buffer in every batch and are not built), `AFR_DEP_XQ` (other queues' submits: where, whether they may
touch, their CPU wait), `AFR_DEP_PAIR` (68.10's ping-pong test, observed only; `own_pairs` itself prints `AFR_DEP_OWNPAIR`, 17.19) and `AFR_DEP_FIRSTW` (first and last write
position of every tracked image). Formats: `docs/MIRROR_LOG_FORMAT.md`; summary: `tools/log2summary.py` "Where the copy-in could
land". The token and fingerprint (68.1) are `src/layer/mirror/afr_anchor_logic.h` (tests `test_afr_anchor_logic.cpp`); the
images a command buffer writes come from the recon (`dep::Tracker::written_images`), their signatures from `image_precreate`
(noted per image at creation while the lines are on). Without the knob nothing of it runs (one flag test per submit and present).
#### 17.18.3 Round 4 (REVIEW4 N1-N4, rulings 67a and 70; branch join-o, 2026-11-23)

`touch` stays behind the knob. What changed, each with its test (`tests/unit/test_afr_depsync_review4.cpp` unless named; the
model tests run the old form as a negative control that must show the fault):

| Finding | Fix | Test |
|---|---|---|
| N1 a present on another thread collects an image between the pre-destroy drain and the driver's destroy; `flush_after_destroy` only counted | `before_destroy_image` / `before_free_memory` take `pool_mu`, then `g_mu`, take the image (every image bound to the memory) out of `Dev::imgs` (`Img::dying`: no later present collects it into a job, a pair copy or an audit; it stays in `g_img` until `forget`), then drain, all before the driver's call; under `cpu` and `start` too (no `any_job` gate). A held copy-in naming an image no longer registered is **cancelled**, never submitted (`touch::held_action`): its value is still signalled by the helper, the job counts as lost (`flush_after_destroy`, the WARN, `AFR_DEP_FAIL step=held_image_destroyed`, AFR off at the frame's end) | two-thread model: the R1 form lets the present collect the destroyed image (negative control), the fixed form never; `held_action` and the plan / finish of a cancelled job. The lavapipe drop scenario with the present on a second thread was not built (wdb_smoke presents on the recording thread) |
| N2 `drain_jobs` waited plainly for `ring.idle()` (up to the helper's bound) when a present published a held copy-in after the drain's flush | `drain_jobs` waits through `touch::wait_second_queue` (`done = ring.idle()`, flush = `flush_held(Drain)`) | the reviewer's model (old form waits the bound; fixed form returns at once) |
| N3 the default gpu form (twin, depth 2, packing) raises VUID-vkQueueSubmit-pWaitSemaphores-03238 and VUID-vkQueuePresentKHR-pWaitSemaphores-03268 | ruling 67a (17.10): `auto` is gpu only on a pair of two RADV devices; the twin bench runs its default (cpu) again with no pin; 25.5 runs the gpu form once under `--twin` with the two messages as the documented exceptions VX4 / VX5 | `test_afr_depsync_overlap.cpp` (67a's table); bench 25.5 under `--twin` |
| N4 the XQ line read the held / newest job without `job_mu` | the job's images are copied under `job_mu` (the XQ line and `touch_submit` alike) and decided from the copy (`decide_submit_imgs`) | ThreadSanitizer over the unit tests (`test-sanitize-lavapipe.sh`); no model of the report-only race |
| R5 follow-up, ruling 70 | an overlap now records what the other resource is (`touch::AliasKind`: buffer, image, unknown when crowded); a hold is refused only when the bytes through the other resource are defined: another image, a LINEAR job image, or unknown (`touch::alias_refuses`). A buffer over a non-linear image (vkd3d-proton's heap buffer, DXVK's chunk buffer) no longer refuses: `hold_alias_buffer=` counts those holds. `AFR_DEP_ALIAS` gains `kind=`, `held=`, `linear=` and is printed for held images too | every arm of `alias_refuses`, `alias_max`, `hold_refused` with the folded refusal; on the pair the Direct3D runner (JOIN.md) |

The order in `sync.cpp submit_impl` after the join: the ruling-67 `before_submit` loop, then `pairs_before_submit` (68.10), then
`skel_submit` (package L), so the game-session line's `wait_us` includes a pair copy's CPU wait.

#### 17.18.4 Round 5 (REVIEW5 F1-F7 of join-o 9dde745, the lead's rulings "join-o as reviewed", 2026-11-23)

**Accepted risk under touch (F1).** Ruling 70 stands ONLY behind `WDB_AFR_DEPSYNC_AT=touch`, which stays off by default: under
touch, an application that reuses a carried image's memory through a buffer in the same frame can see the copy land over its data.
(A held copy-in lands just before the first submit that names a job image; the touch decision looks only at the job images, so a
submit that writes and then reads defined data through a buffer bound over the same range is not a touch, and the copy-in can
overwrite what it wrote. With a buffer of indirect arguments that can be a GPU fault. Under `start` the copy-in lands before the
frame's first submit and nothing is overwritten.) No more work on touch for Direct3D until the pair-driver direction (ruling 71)
settles what the copy path becomes.

| Finding | Fix | Test |
|---|---|---|
| F3 (default path) `before_free_memory` took `pool_mu` for every memory object the binding registry knew (buffers only included): a free waited for a present's transfer (under `cpu`, the other card's frame) | `afr_depsync_free.h` `free_memory_precheck`: under `g_mu` alone, memory with no tracked image bound is forgotten and the free goes on at once; only memory with a tracked image takes `pool_mu` and settles | `test_afr_depsync_review5.cpp`: a present holds `pool_mu` 300 ms; 9dde745's form waits (negative control), the fixed form returns at once and forgets the record; with an image bound it still settles |
| F7 images with DRM-format-modifier tiling or on external memory were held like any optimal image | `Img::external` (tiling `DRM_FORMAT_MODIFIER_EXT`, or a `VkExternalMemoryImageCreateInfo(NV)` with handle types: an image bound to imported memory must carry one) refuses the hold: `touch::NoHold::External`, counted as `nohold_external=` on `AFR_DEP_SYNC_TOTAL` | `touch::external_for_hold` and `hold_refused` order (sparse, unbound, external, aliased) |
| F6 texts said `auto` = gpu on any two devices | help text and comments: gpu on a pair of two RADV devices (67a), cpu otherwise | - |
| F2 | 17.19.1 below: P2 stays documented only; the read pattern does not protect | - |
| F5 the 25.5 twin gpu-form WAW (SYNC-HAZARD-WRITE-AFTER-WRITE) | exception entry VX6 with its reason (`vvl-exceptions-gpu-wait.tsv`) | 25.5 |
| F4 no test drives the production destroy / free hooks or the cancel path | listed: not built (the hooks need a device; a fault knob forcing a cancel was not added) | - |

### 17.19 Ruling 68.10: own history for ping-pong pairs (`WDB_AFR_HISTORY=own_pairs`, lane w13-pairs, 2026-11-23)

**Why.** The usual shape of temporal anti-aliasing is a ping-pong pair: two images of one description written in alternate
frames, each frame reading the one the previous frame wrote. Under `ab`, card A only ever writes one half and reads the other,
which only B writes: every frame needs the other card's half, and that copy serialises the cards (0.46x of one card on the pair,
1.65x at best with ruling 67 and only where the layer can see the read). Ruling 66's `own` does nothing for it (each half is
written by one device only, section 17.15). `own_pairs` removes the dependency instead of moving it: once a pair qualifies, after
each of its own frames a card copies the half it just wrote into the partner **on the same card**, so its next frame (two frames
later) reads its own two-frames-old history, and nothing of the pair crosses the cards again. The picture is approximate by
design: two interleaved accumulations, each fed by half the frames, each with a history two frames old, reprojected with motion
vectors one frame long; each card sees only the jitter phases of its own parity. It is a new value, off by default; `own` keeps
its meaning (it never pairs). Design: `RULING-68-design.md` section 4 (decision 68.10).

**The knob.** `WDB_AFR_HISTORY=sync|own|own_pairs` (`afr_own_history.h` `Knob`). `own_pairs` does everything `own` does (an
in-place history both devices write is kept own, 17.15) and pairs too (`inplace_on` / `pairs_on`): choice made here, so that one
setting covers a game that has both shapes; `own` alone never pairs. A malformed value warns
(`WDB_AFR_HISTORY='x' is not sync|own|own_pairs; using sync`). `AFR_DEP_INIT` gains `history=<sync|own|own_pairs>` (appended);
`AFR_DEP_OWN state=init history=own_pairs` says what it does.

**When a pair qualifies** (`afr_own_history.h` `pair_decide`, pure; called by `afr_depsync.cpp` `pairs_present` at each
present after which the next frame belongs to the other device, before the fold of that frame's writes). Every synchronised image
not yet kept own, nor already paired, broken or refused, is grouped by its signature (`image_sig`). Per signature:

- An image is *one-sided* when exactly one device ever wrote it in its own frames (ruling 66's write counters,
  `own::Freq`). A pair is exactly two one-sided images, each written by a different device in at least three quarters of that
  device's frames (`sole_writer`), both devices looked at at least 4 times (`kMinSeen`).
- Refused, for good (one `AFR_DEP_OWNPAIR state=refused why=<w>` line per reason, at most 8; `own_pair_refused`):
  - `third`: more than two one-sided images of the signature (which two pair is not known; a pool of four under `ab` is that);
  - `rotating`: three or more images of the signature written by both devices (a frame-graph pool that rotates);
  - `partial`: the recon saw a partial overwrite of the image or a shader write without a discard the frame after a write
    (`ResCounts e_rmw` / `e_uav`), or its profile line names a subset of its levels or layers (ruling 65);
  - `sparse` (a sparse create flag), `alias` (`VK_IMAGE_CREATE_ALIAS_BIT`), `planar` (a multi-planar or disjoint format: the
    copy is not done plane by plane);
  - `profile`: its profile line says otherwise: `policy=own` (kept own in place: such an image is grouped too, so that it refuses
    its signature) or `when=always` (its writes are not visible to the counters);
  - `profile_half`: only one half has `policy=own_pair` while the switch is not `own_pairs`.
- Not yet (looked at again at the next present, not logged): `unseen`, `no_pair` (an in-place history or nothing alternating),
  `both_writers` (an image written by both devices), `rare` (one-sided, below three quarters), `same_writer`.
- A third image of the signature that both devices write (a G-buffer target of the same size and format) does not stop a pair.
- Without the recon nothing pairs (no write is known). A frame pattern that is not alternate frames (`aabb`) never qualifies:
  each device writes both halves.
- In an audit frame (section 18: both devices execute it, A presents it, and its writes are booked to A) the counters are not
  fed while pairs are on, so a half written by B alone does not look written by A too. (`own` keeps its counting unchanged.)

**At qualification** (`AFR_DEP_OWNPAIR state=pair ... why=switch|profile`): that change of owner is the pair's last
synchronisation, as for ruling 66: the half the owner wrote in that frame is copied to the reader if due (`Act::Last`), and the
other half, which the reader already holds, is marked at the same point (never one half own without the other: both are marked
only once the copy went ahead, W12-F7). Then both are kept own (`AFR_DEP_OWN ... state=own`, one `AFR_DEP_IMAGE state=own_pair`
line per half with `partner_ord=` and `writer=`).

**The same-card copy** (`pairs_copy`, under `pool_mu`, at the present of a frame of owner o, after the F6 layout fixes and the
last-synchronisation marks, before the transfer of the other images). For each pair whose half x (the one o writes) was written
in the frame: one command buffer on o's half of the present queue, `vkCmdCopyImage` x -> y (every level, layer and aspect), from
a first barrier ALL_COMMANDS / MEMORY_WRITE (after all earlier work: the frame's writes of x, its read of y) to a last barrier
ALL_COMMANDS / every access (before all later work). y is overwritten from UNDEFINED and left in the layout the application last
left it in; x keeps its layout (GENERAL stays GENERAL). Ordering:

- **After the frame's last write of x:** queue order, as the copy-out of 17.1 and 17.10 relies on: the frame's submits on that
  queue precede its present; a write on another queue that the application did not order before its present is not covered
  (the same assumption as every copy-out).
- **Before the card's next frame reads y:** on the same queue by queue order. A submit of that device on another queue while the
  latest same-card copy is not seen done waits for it on the CPU (`pairs_before_submit`, called by `sync.cpp submit_impl` once the
  route is final, only for the devices the submit's halves run on; bounded; `second_queue_waits=` / `second_queue_wait_us=`).
- **A held ruling-67 copy-in, a job in flight:** `on_present` flushes a held copy-in before anything of the present reaches the
  reader, so the pair copy is behind it in queue order; after qualification the pair's halves are in no job (they are never
  transferred again); at the qualification present the half's last copy-out (a job's, under `gpu`) and the same-card copy both
  read x on the same queue, which needs no order.
- Not waited for at the present. Each device has two command buffers and fences per queue family (`Dev::PairRes`); a slot is
  reused two copies later, after its fence (`reuse_waits=`: the wait was already done on the pair). An image's destroy (`forget`)
  and the device's teardown wait for every copy in flight (`pairs_settle`). As for ruling 67's jobs (review R1), `forget` runs
  after the driver's destroy: an application that destroys a pair half after its own frame fence but before the copy behind it
  finished (microseconds) without a wait-idle is not covered; `vkQueueWaitIdle` / `vkDeviceWaitIdle` cover the copy (same queue).
- A frame that did not write x: nothing to copy (y already holds o's last write; `own_pair_idle`). A frame that wrote y on o (the
  owner wrote the other device's half), a layout the copy cannot use, or a destroyed partner: the pair goes back to
  synchronisation for good (`AFR_DEP_OWNPAIR state=broken|dissolved why=both_writers|layout|partner_gone|cap`); each half's newest
  contents are where `broken_cur` says and the next owner changes copy what the reader lacks.
- A failed record or submit: `AFR_DEP_FAIL step=own_pair_<step>`, AFR off (as any failed copy).

**Audit frames** (`pairs_audit`). Both devices execute the frame; each wrote the pattern owner's half h from its own other half.
On the pattern owner that is its frame as usual (h copied into the partner); the other device did one accumulation step more
than its own history holds, so its own half is copied back over h on that card: its next frame reads what it would have read
without the audit (`AFR_DEP_OWNPAIR_AUDIT`, debug). What the audit frame itself shows is A's rendering: when the frame belongs to B by
the pattern, it is A's accumulation one step on, not B's (a frame per two audits differs from the own picture; on the pair:
exactly frames 61, 183, 305, 427, 549 of 600 at `WDB_AFR_AUDIT=61`). The audit classes the halves `own_history` (a difference is
expected), never a mismatch (`AuditRead::own`: they are kept own).

**Profile.** `image ... policy=own_pair` (`afr_dep_profile.h` `Policy::OwnPair`, `tools/afr_profile.py`): a transfer image that
may pair whatever the switch says; both halves must say it (else `profile_half` with the switch off). A reader of this build reads
an unknown policy word as `transfer` (ruling 66): the reader before this one meets `own_pair` so, and the image stays
synchronised there (exact, slower). `AFR_DEP_IMAGE state=tracked ... policy=own_pair`. The learning run (17.14, `exec=both`)
judges both halves needed and writes `policy=transfer` lines for them (on the pair: `written=1499/2999` each, the halves of the
scene, needed=2 of 2 candidates); it does not write `own_pair` (choice made here: a learned profile stays exact; pairing is the
user's choice, by the switch or by editing the line). Under `own_pairs` such a learned profile's transfer lines pair (on the
pair: paired at frame 9, as without a profile).

**Lines** (MIRROR_LOG_FORMAT.md): `AFR_DEP_OWNPAIR dev=D<n> state=<pair|refused|broken|dissolved> frame=<f> sig=<sig> ords=<a>,<b>
writ_a=<w>/<n>,<w>/<n> writ_b=<w>/<n>,<w>/<n> why=<w>`; `AFR_DEP_IMAGE ... state=own_pair image= sig= ord= partner_ord= writer=
frame= bytes=`; `AFR_DEP_OWNPAIR_COPY` (debug, each copy); `AFR_DEP_OWNPAIR_DECIDE` (debug, every 64th present and at a pair: each
image's counters); `AFR_DEP_OWNPAIR_TOTAL dev=D<n> history= own_pairs= own_pair_copies= own_pair_bytes= own_pair_idle=
own_pair_refused= own_pair_broken= own_pair_dissolved= own_pair_fails= second_queue_waits= second_queue_wait_us= reuse_waits=`
at teardown, a line of its own (choice made here: `AFR_DEP_SYNC_TOTAL` keeps its fields while ruling 67's lane appends to it);
`AFR_DEP_SYNC_PERIOD ... own_pairs= own_pair_copies=` (appended).

**Test only.** `WDB_TEST_OWN_PAIR_FAULT=skip` (no same-card copy once a pair is own) and `=cross` (a pair kept own is still
synchronised across the cards): the negative controls of the picture check; a WARN when set.

**Proof on lavapipe** (`scripts/test-afr-lavapipe.sh` step 31, with and without `--twin`). `afr_gamelike --gl-history pairs` is
the ping-pong history of `on` restarted over two frames (`k % 32 < 2`), so that each card restarts its own accumulation:
synchronised H = `max(k % 32, 1)` steps, own pairs H = `k % 32 / 2 + 1` steps (`AFR_EXPECT_OWN`). 128x72, owner `ab`, 100 frames:
the halves (ords 2 and 3) paired at frame 9; no transfer after it; 91 same-card copies; B frames equal `AFR_EXPECT` before, lie
between `AFR_EXPECT_OWN` and `AFR_EXPECT` until the restart at 32 (11), and equal `AFR_EXPECT_OWN` from then on (34 of 34, 31
different from `AFR_EXPECT`). `WDB_TEST_OWN_PAIR_FAULT=skip` and `=cross` both fail that check (29 and 31 of the 34 own B frames wrong).
`WDB_AFR_AUDIT=5`: 19 audits, 19 ok, mismatch 0, the halves never a mismatch class, B frames still the own picture after each audit
frame. `sync` and `own` on the same scenario: no pair, 50 of 50 B frames right. A profile with `policy=own_pair` on both halves
pairs them with the switch at `sync` (`why=profile`); `policy=own` on one half refuses the pair (`why=profile`). `aabb`: nothing
pairs, B frames right. On lavapipe the application's self-check (`--gl-expect own`) runs every frame on both devices (the
readback forces both: `AFR_RESULTS both_rb_shadow`), so it cannot see own pairs there; it is exercised on two physical devices.
Unit tests: `tests/unit/test_afr_own_history.cpp` (qualification, every refusal, the step, the break, the picture model),
`tools/wdb_smoke/tests/test_gamelike_logic.cpp` (`GlOwnJudge`: a missed copy and a stray cross-card copy fail it),
`test_afr_dep_profile.cpp` and `tests/tools/test_afr_profile.py` (`policy=own_pair`, an older reader).

**Measured on the two RX 9070 XT** (tester-pc, 2026-11-23, `dist/reports-2616904/twocard/pairs/PAIRS.md`; `afr_gamelike` 2560x1440
IMMEDIATE, `--gl-iters 4000`, unsplit frame, `--gl-history pairs`, history resting sampled, targets resting as attachments, 600
frames, 3 runs each): one card 99.1 fps; owner `sync` 45.6 (0.46x); `own` 45.7 (0.46x: it does not take the pair); **`own_pairs`
176.8 (1.78x)**, every one of 600 frames equal to the two-interleaved-accumulations picture (`--gl-expect own`: 11 synchronised,
21 between, 568 exactly own, 0 bad, in each run), no byte across the cards per change of owner after the pair (frames 256-512),
591 same-card copies, both cards 97-100 % busy at 3062 / 3163 MHz (sync: 54 % at 1493 / 1215); the ceiling `WDB_AFR_DEPSYNC=off`
190.3 (1.92x, wrong pictures). One run each: split-late frame 177.3; `WDB_AFR_AUDIT=61` 136.9 (9 audits, 9 ok, mismatch 0, each
half `own_history=9`; 5 frames off the own picture, exactly the 5 audit frames of B's parity, which A renders); with the learned
profile 176.3, 0 bad; a profile with `policy=own_pair` and the switch at `sync` 174.7, 0 bad.

**What is not known.** How it looks in a game: judged by eye (TWO_CARD_DAY.md row 23: double edges or shimmer on moving objects,
flicker on fine detail; upscalers assume the exact history and jitter and will show more). Whether the games on record have clean
pairs: Darktide and Cyberpunk run blind (bindless) and their storage images count as written every frame by both devices
(`bs` of the write counters), so they do not pair; native Vulkan and Zink with tracked writes may. `AFR_DEP_OWNPAIR` lines in a
game session answer it.

#### 17.19.1 Round 4 (REVIEW4 P1-P5, ruling 68.10a; branch join-o, 2026-11-23)

`own_pairs` is an option, off by default. **What a false pair looks like.** Two images of one description refreshed in alternate
frames that are NOT one history (two shadow cascades, two sets of lighting probes, a checkerboard's halves) have the same write
counters as a ping-pong history. Paired, each card copies one over the other: the result is **wrong shadows or wrong lighting**
(a cascade or probe set showing the other's contents, flickering every other frame), not only the ghosting of a two-frames-old
history. Ruling 68.10a narrows it where the layer can see: when the recon sees reads of the halves (frame-to-frame read edges,
`dep::ResCounts::e_read`, counted per device's frames as `Freq::rd`), a pair also needs the history read pattern: in each
device's frames the half it writes is not read first (at most 1 in 8 of its frames) and the other half is (at least half of the
other device's frames). Otherwise `why=read_pattern` (looked at again at every present). Where no read is seen (descriptor
reads the recon does not resolve: most applications, afr_gamelike included) the pair qualifies as before; `AFR_DEP_OWNPAIR`
says `reads=seen|blind` (with `rd_a=` / `rd_b=`, each half's read frames). The read pattern cannot tell a fully refreshed cascade
pair (written first, read in the other device's frames) from a history: such a pair still qualifies, and only the eye
(TWO_CARD_DAY row 23) finds it.

**Review 5 F2: the read pattern does not protect (P2 stays documented only).** `e_read` counts only a first access that reads data
written in the PREVIOUS frame (`dep_logic.h bucket_of`), and under pattern `ab` a device's own half is two frames old in its own
frames, so `rd[writer]` is always 0 and the clause "the writer does not read its own half first" can never fire. Two shadow cascades
refreshed in alternate frames and sampled every frame, with their reads SEEN, give exactly the counters of a ping-pong history and
are paired (`test_review5.cpp` of the review proves it). Only "the partner is not read in half of the other device's frames" can
refuse. `reads=seen` is therefore not evidence that a pair is a history. `own_pairs` stays off by default and is judged by eye
(TWO_CARD_DAY row 23); no further work on the discriminator now.

| Finding | Fix | Test |
|---|---|---|
| P1 `forget` settled a pair copy only after the driver's destroy; `vkFreeMemory` not at all | the pre-destroy and pre-free hooks (N1, 17.18.3) settle the same-card copies under `pool_mu` when `pairs_any` and a pair half goes (not gated on `any_job`: wait=cpu too); a dying partner counts as gone (`partner_gone`) | two-thread model: without the settle the copy runs on a destroyed image (negative control); with it, never. The bench drop variant of 32.5 for a pair half was not built (afr_gamelike cannot drop a pair half and go on drawing) |
| P2 | ruling 68.10a above | `pair_decide` cases: the reviewer's (blind: pairs), a history with reads seen (pairs), reads of own half first, a half never read across frames (both `read_pattern`) |
| P3 audit frames before the first pair ran the pairs step with owner 0 | the step is never taken in an audit frame (`own::pairs_step_due`) | `pairs_step_due` cases |
| P4 `jobs_in_flight` ignored same-card copies | a pending pair copy counts (its fence is looked at without waiting; seen signalled, it is no longer pending) | bench 31 (live-off rest is not exercised with pairs: not run) |
| P5 two formats under one tag | the own_pairs lines are `AFR_DEP_OWNPAIR` / `_COPY` / `_AUDIT` / `_DECIDE` / `_TOTAL`; package L keeps `AFR_DEP_PAIR` | bench 31 greps; `test_log2summary.py` `test_own_pair_lines` |

Bench numbering: 31 = own_pairs, 32 = touch; ruling 68's anchors take step 33 (RULING-68-design.md had reserved 31 for them).

## 18. Stage 2b: the dependency audit (P6 spec section 9, decisions P6.12-P6.14; as built 2026-11-18)

Under `exec=owner` each device renders every second frame. Something the game carries from frame to frame that nobody
synchronises makes B's frames silently wrong. The audit finds it. Every n-th frame runs on both devices, and every candidate
image is compared between A and B: equal means no missing dependency; a difference names the image and the profile rule that
fixes it. Code: `src/layer/mirror/afr_audit.{h,cpp}`, pure decisions `afr_audit_logic.h` (tests `test_afr_audit_logic.cpp`);
comparison, classification, suggestions and line texts are P6's pure core `afr_dep_audit.h` (tests `test_afr_dep_audit.cpp`).
Nothing exists, runs or logs unless `WDB_AFR_AUDIT` is set (F14).

### 18.1 What it does

1. **State.** At device creation in afr mode, `exec=owner`, AFR on and a transport present, `WDB_AFR_AUDIT=<n>` gives the
   device section 17's tracking state even without a profile (`AFR_DEP_INIT tracking=1 transfers=0 reason=no_transfer_rule
   audit=<n>`) and its audit state (`AFR_AUDIT_INIT state=on`).
2. **Images.** `vkCreateImage` of a candidate (usage `COLOR_ATTACHMENT`, `DEPTH_STENCIL_ATTACHMENT` or `STORAGE`, one sample;
   with `WDB_AFR_AUDIT_SCOPE=profile` only images a profile rule matched) gets the transport's usage and two transport
   channels, exactly as a `policy=transfer` image does in section 17, while the audit's own channels fit
   `WDB_AFR_AUDIT_MAX_MB` (`AFR_AUDIT_IMAGE state=audited|cap`). It is tracked for layouts like a transfer image but never
   transferred. `policy=transfer` images are audited too, through the channels they already have.
3. **Frame choice and routing (P6.12).** `end_present` of frame f-1 sets `audit_now` when f >= n and f % n == 0. While it is
   set `route_now` returns `Route::Mirror` (both devices execute the whole frame) and the owner is A (A presents its own
   rendering, no handover; `owner_forced_a` does not count it).
4. **Readback (one copy path).** `dsync::audit_readback` copies each image out on both devices through its channels (`ch[0]`
   produced on A, `ch[1]` on B) with the transfer's own `run_side` (A queue mutex, B's timed queue lock, `b_usable()`,
   `BSanctioned`, bounded fence waits), the transport's host step makes the bytes visible, the audit reads both, and both
   slots go back to Free (nothing is consumed). The **pre phase** runs at the present of f-1, after that present's dependency
   transfer: the state frame f starts from. The **post phase** runs at the present of f.
5. **Compare.** `compare_plan` over the channel's regions with `cmp_format` per aspect (8-bit: integer steps; F16/F32 and D32:
   ULPs; D16/D24: the packed value; stencil: 8-bit; everything else per byte), tolerance `WDB_AFR_AUDIT_DELTA` per component
   and `WDB_AFR_AUDIT_PPM` per million texels. `classify(policy, pre, post, claimed_both)` (spec 9.4): pre differ + post
   differ = `stale_propagated` (an unsynchronised dependency), pre differ + post equal = `stale_harmless` (fully rewritten),
   pre equal + post differ = `diverged`, a transfer image whose pre differs = `claim_broken`.
6. **Report.** Per audit frame one `AFR_AUDIT` line (WARN on mismatch), per image one `AFR_AUDIT_RES` (WARN for
   `stale_propagated` / `diverged`, ERROR for `claim_broken`, INFO otherwise, DEBUG when ok). When the image is released, or
   at device destroy, `AFR_AUDIT_SUMMARY` and, where the class counts call for one, `AFR_PROFILE_SUGGEST` in the profile's rule
   syntax (`image sig=<sig> ord=<n>|name=<n> policy=transfer   # from <k> audits: ...`). `AFR_AUDIT_STATS` at destroy.

### 18.2 Knobs and lines (appended)

| Knob | Default | Meaning |
|---|---|---|
| `WDB_AFR_AUDIT` | `0` | `n >= 1`: frames f >= n with f % n == 0 are audit frames. `1`: every frame (one WARN). 0: off. |
| `WDB_AFR_AUDIT_SCOPE` | `written` | `written`: every candidate image. `profile`: only images a profile rule matched. |
| `WDB_AFR_AUDIT_MAX_MB` | `256` | Slot bytes of the audit's own channels per device (transfer images' channels are not counted). |
| `WDB_AFR_AUDIT_DELTA` | `0` | Per-component tolerance in format units (above). |
| `WDB_AFR_AUDIT_PPM` | `0` | Tolerated differing texels per million texels of an image. |
| `WDB_AFR_AUDIT_BUF_MB` | `64` | Ruling 60 (18.5): MiB of written storage buffers compared per audit (at most 16 buffers, the largest first); 0: no buffer. |

```
AFR_DEP_INIT ... currency=<c> audit=<n>                                                                (field appended)
AFR_AUDIT_INIT dev=D<n> state=<on|off> every=<n> scope=<written|profile> max_mb=<n> delta=<n> ppm=<n>        INFO
AFR_AUDIT_IMAGE dev=D<n> state=audited sig=<sig> ord=<n> line=<n> policy=<p> bytes=<n>                      INFO
AFR_AUDIT_IMAGE dev=D<n> state=cap sig=<sig> ord=<n> bytes=<n>                                              INFO
AFR_AUDIT frame=<f> result=<ok|mismatch|tolerated|incomplete> images= compared= skipped= mismatched= claim_broken=
  backbuffer=skipped bb_diff_texels=0 bb_texels=0 bb_max_delta=0 readback_bytes= pre_us= post_us= compare_us= dev=D<n>
                                                                     INFO; mismatch / incomplete WARN; claim_broken ERROR
AFR_AUDIT_RES  (spec 9.5 text)                                       DEBUG ok; WARN stale_propagated, diverged; ERROR claim_broken; else INFO
AFR_AUDIT_FAIL dev=D<n> frame=<f> phase=<pre|post> step=<run_side / host_step step> vk=<n>                 WARN
AFR_AUDIT_SUMMARY (spec 9.6 text)                                                                         INFO
AFR_PROFILE_SUGGEST (spec 9.6 text)                                                                       WARN
AFR_AUDIT_STATS why=destroy every= audits= ok= mismatch= tolerated= incomplete= skipped_busy=0 claim_broken= images_compared=
  readback_bytes= audit_us_avg= compare_us_avg= max_delta_seen= bb_mismatch=0 images= images_bytes= refused_cap=        INFO
```

`audit_us_avg` is the wall time of both phases per audit frame (readbacks, waits and compare), `compare_us_avg` the
compare's share; both land in the application's present calls. A failed readback ends the frame `incomplete`; it never
turns AFR off.

**Ruling 63 (17.14).** A left-out image of a learned profile (`policy=discard`) that the audit finds different is synchronised from
then on (`AFR_DEP_PROFILE_PROMOTED`). Use an odd period under pattern `ab`: an even one audits only A's frames.

### 18.3 Departures from the spec, and what is not built

- **Pre phase at the end of f-1**, not at frame f's first submit (`dep::prelude` does not exist in this cut). Equivalent here:
  nothing runs between that present and frame f's first submit except the application's own CPU work.
- **No audit thread**: the compare runs in the present call (about 0.45 ns per byte on the 9800X3D); `skipped_busy` is
  always 0. `WDB_AFR_AUDIT_ACTION` (turn AFR off on mismatch) is not built.
- **No backbuffer compare** (`backbuffer=skipped`): the swapchain image is the handover's; its `TRANSFER_SRC` edit is not
  made.
- **One queue, 64 images per readback** (section 17.3's limits): an image whose layout is unknown, or beyond 64, is
  `skipped`. `first_diff` is not located (`-`).
- The audit set is fixed at creation by the cap (no per-frame `select_audit_set` round robin).

### 18.4 Measured (2026-11-18)

`WDB_AFR_AUDIT=4`, exec=owner, pattern ab, 30 frames (7 audits), section 17.4's profile for "with". RTX 5080, one card as both
devices (`WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full`, dmabuf):

| Scenario, size | Without profile | With profile | Audit cost per audited frame (without / with) |
|---|---|---|---|
| afr_dep_accum 320x240 | mismatch 7/7, `stale_propagated`, max_delta 255, suggest `policy=transfer` | ok 7/7 | 1355 / 1002 us |
| afr_dep_pingpong 320x240 | mismatch 7/7, both images (ord 0, 1) named and suggested | ok 7/7 | 1861 / 920 us |
| afr_dep_accum_rp 320x240 | mismatch 6/7 (frame 4: both still equal), suggested | ok 7/7 | 1117 / 607 us |
| afr_dep_accum 1280x720 | mismatch 7/7, suggested | ok 7/7 | 7408 / 4251 us (compare 6657 / 3302) |
| afr_dep_pingpong 1280x720 | mismatch 7/7, both suggested | ok 7/7 | 13065 / 6411 us (compare 12019 / 5154) |
| afr_dep_accum_rp 1280x720 | mismatch 6/7, suggested | ok 7/7 | 6399 / 4180 us (compare 5663 / 3186) |
| afr_layout_rp 320x240 (no dependency, 1 render target) | ok 7/7 | | 398 us |
| afr_dep_mixed 320x240 (no candidate image) | ok 7/7, nothing compared | | 0 |

The cost per audited frame is on top of B executing the frame as well (one frame of GPU time on the device that would have
idled; not measured here, one card). It is dominated by the CPU compare, which runs in the present call: at n = 300-600 in
play that is about 0.01-0.02 ms per frame on average for a 1280x720 history, but a 7-13 ms hitch on the audited frame.

lavapipe (bench step 20, 640x360, `--steps 1,5,19,20`, 2026-11-18): 20.1 afr_dep_accum / pingpong / accum_rp without a
profile: mismatch 7/7, 7/7, 6/7, each naming the history image(s) with an `AFR_PROFILE_SUGGEST policy=transfer` (audit cost
3758 / 6887 / 3497 us per audited frame); 20.2 with the profile: ok 7/7 for all three (1396 / 2488 / 1417 us). 20.3 afr_dep_mixed
was clean; afr_layout_rp failed its own frame-0 CPU readback of T in that run because the step did not give it the xfer
scenarios' `WDB_TEST_MEM=shadow_cached,noncoherent` (step 5.6 does, addendum 1); the step now does, not yet re-run. On the
RTX 5080 afr_layout_rp with the audit passes and is clean (table above).

### 18.5 Buffers (DECISIONS ruling 60, 2026-11-19)

Before ruling 60 the audit compared images only, so GPU-kept buffer state that differed between the devices (REALAPPS R1)
showed only where it reached an audited image (computecloth's depth image) and stayed invisible otherwise (computeparticles and
computenbody draw their particles straight into the swapchain image). Now the post phase of every audit frame also compares the
buffers written through storage buffer descriptors (afr_bufreg.h: buffers with `STORAGE_BUFFER` usage named by a storage buffer
descriptor at a binding no reflected pipeline has proven read-only), in device-local memory on both devices (not upload class,
not readback memory, created on both), the largest first: at most 16 buffers and `WDB_AFR_AUDIT_BUF_MB` (default 64) MiB per
audit; a buffer larger than what is left of the budget is passed over. `afr_depsync.cpp audit_buffers` copies them on each
device into a host-visible buffer made for the call (the dependency transfer's pool and fences, the present queue's halves,
bounded CPU waits) and compares them byte for byte. No pre phase: a buffer that differs before the audit frame still differs
after it (both devices advance their own copy). A difference is `AFR_AUDIT_BUF ... result=differ` (WARN), counts in the audit
line's `mismatched` and makes the frame `result=mismatch`, so `AFR_AUDIT_STATS mismatch=` reports it as it reports an image.
Lines: MIRROR_LOG_FORMAT.md "GPU buffer writes on both devices".

Limits: storage texel buffers and buffers written only through device addresses are not compared (the registry does not see
them); buffers whose contents differ between devices in bytes nothing uses are reported as differences (values that depend on
the order of GPU atomics, as REALAPPS A1 for an image; REALAPPS P1: computecullandlod's indirect draw records of objects that are
not drawn, after the program's own frame-1 race; `AFR_AUDIT_BUF` prints both devices' bytes at the first difference to tell); the copy runs on the present queue only (state written on another queue is
compared as the present queue sees it). Cost: the copies and a CPU compare in the present call of the audit frame (afr_bufstate:
one 16-byte buffer per audit).

## 19. Screen timing (`WDB_AFR_SCREEN`, lane w4-screen-timing; as built 2026-11-18: mirror and afr modes, `present_wait` source)

**Why.** Everything the layer knew about frame cadence and frame age stopped at the release (its `vkQueuePresentKHR`) or
at a polled fence (`img_*`, about 1 ms resolution). The compositor and the display were invisible. `WDB_AFR_SCREEN=1`
(default `0`) asks for the time each frame really reached the screen, in afr and mirror mode (mirror is today's no-AFR
baseline with the same instrument; recon, the measure-only pass-through, is not wired yet: see Status).

**Instrument** (`src/layer/mirror/afr_screen_rt.cpp`). Where device A has `VK_KHR_present_id` and
`VK_KHR_present_wait` with both features, the layer enables them on A only (never on B, which never presents) and chains a
`VkPresentIdKHR` with its own increasing id onto every real present of a measured swapchain. One helper thread per
measured swapchain waits for each id in order (`vkWaitForPresentKHR`, bounded) and records the return time; where
`VK_EXT_present_timing` is enabled and reports actual present times it is the better source. `src=` says which. An
application that chains its own present id keeps its ids untouched: that present passes unchanged and the swapchain is
not measured from then on (in mirror and afr mode the layer hides both extensions from the application, so this cannot
happen there; the rule is for the recon wiring). A driver without the extensions (lavapipe) logs one `AFR_SCREEN_OFF
reason=no_extension` line per device and nothing else changes. The present path only pushes a fixed-size record into a
single-producer / single-consumer ring (no lock, no allocation, never blocks; a full ring counts `dropped`). The helper
thread follows the present thread's rules: it is stopped and joined before the swapchain is destroyed, it gives up on
device loss, and a forced thread exit passes through (DECISIONS addendum 3, ruling 33). The layer's own threads block every
signal, so Wine's thread-ending SIGQUIT never reaches them; an application thread that receives it inside a layer call (a
present, a submit, an AFR handover) finishes the call and ends on leaving the layer, except inside the blocking driver calls
(A's present, acquire, waits), which it interrupts at once (ruling 47, DESIGN.md "Deferred thread exit").

**Line** (INFO, one per measured swapchain, next to every `AFR_STATS` line: periodic, forced, destroy; fields only
appended; pure formatter `screen::format_line` in `src/layer/mirror/afr_screen.h`):

`AFR_SCREEN why=<periodic|forced|destroy> dev=D<n> sc=0x<handle> src=<present_wait|present_timing|none>
present_mode=<mode> released=<n> reported=<n> missed=<n> dropped=<n> reorder=<n> late_report=<n> int_n=<n>
int_us_p50|p95|p99|max=<n> alt_pm=<n> rel2scr_us_p50|p99=<n> age_a_n=<n> age_a_us_p50|p95|p99=<n> age_b_n=<n>
age_b_us_p50|p95|p99=<n> wait_timeouts=<n> wait_errors=<n> wait_err=<VkResult as a number, 0 = none> wait_retired=<0|1>`

- Appended 2026-11-18 (pacing study 14.6): `wait_timeouts` frames whose `vkWaitForPresentKHR` ran out its 1 s bound,
  `wait_errors` waits that returned an error, `wait_err` the first such error, `wait_retired` 1 when the swapchain stopped
  being measured. A wait error is that frame's miss only; 16 errors in a row retire the swapchain. (Under FIFO on X11 RADV's
  wait returns `VK_ERROR_DEVICE_LOST`, -4, for one early id while presents are fine; it used to end the measurement.)
- Appended (lane w7-handover): `wait_lost_timeouts` waits that returned `VK_ERROR_DEVICE_LOST` at their deadline and were
  taken as timeouts (the helper keeps waiting for that id). Root cause, from Mesa's source: the X11 WSI of Mesa before
  26.2.6 / 26.3.0 (`src/vulkan/wsi/wsi_common_x11.c`, `x11_wait_for_present`; fixed upstream by e102ea9f "vulkan/wsi: fix a
  bunch of incorrect error code checks", 2026-10-21) first waits for the present-id timeline semaphore (the GPU work), then
  on a condition variable for the X server's completion event until the call's deadline; `u_cnd_monotonic_timedwait` returns
  `thrd_timedout` (1) and the WSI compared it with `ETIMEDOUT` (110), so a deadline that passes in that second phase returns
  `VK_ERROR_DEVICE_LOST` instead of `VK_TIMEOUT`. The device is not lost (the presents and later waits succeed). It needs the
  GPU work done before the deadline and the X completion after it: FIFO (the completion waits for a refresh), on X11 /
  XWayland only (Mesa's Wayland WSI compares `thrd_timedout` correctly; not run: wdb_smoke has no Wayland surface). It does
  not need the deferred present thread, the own present queue, a swapchain recreation, AFR or two devices: measured on the
  pair with `WDB_TEST_SCREEN_WAIT_US=2000` (a 2 ms bound per call, TEST ONLY), afr_gpuload 1280x720 FIFO 300 frames, one
  swapchain: afr default (own queue, depth 2) 1760-1767 such returns per run (3 of 3 runs), application's queue 1761-1764
  (2 of 2), depth 0 (no present thread) 1781-1783 (2 of 2), mirror mode 1771-1775 (3 of 3), mirror on one physical device
  (`WDB_TEST_SAME_DEVICE=1`, topology SameShared) 1775-1777 (2 of 2); every run 294-296 of 300 frames reported,
  `wait_errors=0`, `pt_present_errors=0`. IMMEDIATE and MAILBOX with the same bound: 0 (3 of 3 each). A 10 ms bound: 294-295 per
  run (about one per frame on the 74.89 Hz output, 3 of 3). With the default 20 ms bound it needs a completion more than 20 ms
  after the call began, which happens around the first ids: 0 of 11 FIFO runs today; the earlier sweeps 6 of 15, 8 of 24 and
  11 of 40 FIFO runs, 0 of 226 IMMEDIATE. The rule: a
  `VK_ERROR_DEVICE_LOST` (-4) that took 90 per cent of the call's bound or more is that timeout (`screen::lost_is_timeout`,
  unit-tested); any other error stays the frame's miss; the device's state is never taken from this wait (the layer's
  presents report a real loss). Plain FIFO without `WDB_AFR_SCREEN` cannot meet it: the layer calls `vkWaitForPresentKHR`
  nowhere else, and hides present_wait from the application in mirror and afr mode.
- `released` presents the layer tried to record; `reported` frames with a screen time; `missed` never reported (wait
  error or timeout, swapchain retired or destroyed, device lost); `dropped` records the full ring refused.
- `int_*` intervals between the screen times of consecutively released frames that both reported (a missed or dropped
  frame breaks the chain; no interval is doubled). 250 us buckets, as `AFR_PACE`.
- `alt_pm` sum |d_i - d_(i-1)| / sum d_i over consecutive screen intervals, per mille: the pacer's `alt_pm` definition.
- `rel2scr_*` screen time minus release: what the compositor and the display add.
- `age_a_*` / `age_b_*` screen time minus the application's first submit of the frame (`AFR_LAT`'s kick), per owning
  device (outside afr everything is `a`).
- `reorder` frames whose screen time is earlier than that of an earlier-released frame (counted once per early frame);
  `late_report` screen time before the release (a clock-domain mismatch: counted, never recorded).

Tests: `tests/unit/test_afr_screen.cpp` (knob, device gate, the application's ids, ring, statistics, the line).

Other lines: `AFR_SCREEN_INIT dev=D<n> src=present_wait wait=<0|1>` (A has the extensions; the layer enabled them) or
`AFR_SCREEN_OFF dev=D<n> reason=<no_extension|no_feature|app_present_id|disabled>` once per device at creation;
`AFR_SCREEN_OFF dev=D<n> sc=0x<h> reason=<slots_full|thread>` for a swapchain the instrument could not take (16 measured
swapchains at once). The device-create edit adds `VK_KHR_present_id` / `VK_KHR_present_wait` and their feature structs on A
after B's create info was copied (so B and `MIRROR_DEVICE_CREATE internal_added` are unchanged). Hooks: A's real present in
`sync.cpp` (mirror, Stage 2a / inline afr) and in the present thread (`afr_present_thread.cpp`); swapchain create / destroy in
`sync.cpp` (the helper is joined after the afr drain, before the driver's destroy); device destroy in `device.cpp` (before
`afr::device_destroying`); the line in `stats.cpp` next to `afr::log_stats`. Owner `b` means the frame was handed over (B
rendered it); `age_*` needs the pacer's kick, so it is reported in afr mode only.

What a `present_wait` time is: the return of `vkWaitForPresentKHR`, which the driver signals when the presentation engine
reports the image presented. Under X11 / XWayland that is the X Present extension's completion event, i.e. when the X
server (XWayland) handed the buffer on to the compositor or flipped it, not a photon. The measurement on the RTX 5080
(below) shows what this means for each present mode.

**Status.** Built and measured: the statistics, the ring, the gates, the device edit, the helper threads, the hooks in mirror
and afr, the lines. Not built: `VK_EXT_present_timing` as a source (the RTX 5080 has it; `src=present_timing` is reserved),
recon mode (the pass-through "measure only" baseline: recon.cpp has its own device / swapchain / present hooks and no
MDev). The knob is on the unmapped-file knob list (`config.cpp` kKnobs) since the wave 4 join, so it works from meat3's
`wdb.conf` too: meat3 offers it through `extra` (`meat3-baconator set extra=WDB_AFR_SCREEN=1`).

### 19.1 First measurement (2026-11-18, RTX 5080, one card as A and B, KDE Wayland via XWayland, 120 Hz, 2560x1440)

`wdb_smoke --windowed --frames 300`, `WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full`, afr = `exec=owner pattern=ab`. All 15
runs: 300 released, 300 reported, 0 missed, 0 reorder. Present mode as the swapchain really got it (the scenario's own
line agrees): fifo for afr_fullsize / afr_deep, immediate for afr_gpuload. `rel` = AFR_PACE release intervals, `img` =
AFR_PACE image-complete intervals (fence poll), `scr` = AFR_SCREEN; intervals in us p50 / p99, alternation in per mille.

| scenario | run | rel ft p50/p99 | rel alt | img alt (n) | scr int p50/p95/p99 | scr alt | rel2scr p50/p99 | age A p50/p99 | age B p50/p99 |
|---|---|---|---|---|---|---|---|---|---|
| fullsize | mirror | - | - | - | 8500/9000/9000 | 26 | 500/695 | - | - |
| fullsize | d2 auto | 8250/9719 | 117 | 815 (6) | 8250/9250/9750 | 158 | 500/750 | 500/3000 | 1000/3750 |
| fullsize | d2 off | 8250/10500 | 128 | 369 (6) | 8000/9250/10750 | 167 | 500/750 | 250/2000 | 1000/5750 |
| fullsize | d3 auto | 8500/15750 | 220 | 454 (10) | 8250/11000/15000 | 267 | 1000/2000 | 1000/7000 | 1750/6750 |
| fullsize | d3 off | 8250/9750 | 119 | 759 (8) | 7750/9250/10000 | 159 | 500/750 | 250/2500 | 1000/3250 |
| deep | mirror | - | - | - | 8500/9000/10250 | 38 | 500/2250 | - | - |
| deep | d2 auto | 8250/9701 | 69 | 152 (4) | 8500/9000/9500 | 64 | 500/679 | 500/1750 | 750/2000 |
| deep | d2 off | 8250/9500 | 81 | 920 (6) | 8500/9000/9500 | 78 | 500/750 | 500/2500 | 750/6500 |
| deep | d3 auto | 8250/9750 | 75 | 159 (6) | 8500/9000/10000 | 71 | 500/750 | 500/2000 | 750/2000 |
| deep | d3 off | 8250/9500 | 72 | 408 (6) | 8500/9000/9500 | 63 | 500/678 | 500/1500 | 750/2000 |
| gpuload | mirror | - | - | - | 4000/6104/6104 | 393 | 10000/10086 | - | - |
| gpuload | d2 auto | 4750/6500 | 100 | 1293 (297) | 4500/10250/11000 | 1406 | 4250/9750 | 15750/24091 | 14500/18416 |
| gpuload | d2 off | 4250/10250 | 788 | 1964 (122) | 3750/10750/11000 | 1484 | 4250/10478 | 8500/18000 | 14500/18750 |
| gpuload | d3 auto | 4500/7750 | 108 | 1377 (293) | 1750/10250/10937 | 1482 | 4500/9500 | 15750/18125 | 14500/18500 |
| gpuload | d3 off | 4250/10500 | 1021 | 1787 (30) | 4500/10750/11000 | 1206 | 1000/10414 | 8500/12750 | 14500/20750 |

Reading (one card, so B's work shares A's queue engine; the two-card numbers will differ):
- fifo: the screen interval is the 120 Hz refresh (8.33 ms; the 250 us buckets print 8250-8500) and `rel2scr` is about
  0.5 ms: XWayland reports a fifo frame shortly after the release, because the application is already throttled to the
  refresh, so the release itself sits on the vblank cadence. The compositor quantises: the release-side and image-side
  alternation (up to 815 / 920 per mille from the fence polls) largely disappears on screen (64-267). Only afr_fullsize
  depth 3 with the pacer on shows a real cost at the screen (p99 15 ms: missed refreshes).
- immediate (afr_gpuload): XWayland passes immediate presents through without refresh quantisation (screen p50 4 ms in
  mirror, below the 8.33 ms refresh). Here the pacer's release-side evenness does NOT reach the screen: `AFR_PACE alt_pm`
  100-108 with `WDB_AFR_PACE=auto`, but the screen alternation is 1406 / 1482, as bad as with the pacer off (1484 / 1206).
  The image-complete alternation (1293 / 1377) predicted the screen, the release figure did not: the GPU-side completion,
  which a release cannot move, decides when the frame is shown. `rel2scr` is about 10 ms in mirror (the frame's GPU work
  queued behind about two frames) and 4-4.5 ms in afr. Frame age at the screen is 14.5-15.75 ms p50 with the pacer on
  against 8.5 (A) / 14.5 (B) ms off: on this run the pacer adds about 7 ms to A frames' age and buys no evenness.
- For the weekend: tune the pacer against `AFR_SCREEN alt_pm` and `int_us_p95`, not `AFR_PACE alt_pm`; take every figure
  in both fifo and immediate (fifo hides alternation behind the refresh).

### 19.2 Smoothness on a pair: `run_smooth_pair.sh` and per-device load (lane w4-pair-smooth, 2026-11-18)

The screen problem the pacer must solve needs two devices that truly render in parallel at about the SAME time per frame:
B's frame k finishes while A still renders k+1, its copy-in waits behind A's frame on A's queue, and the two images reach the
screen as a pair. One card cannot show it (it time-shares one GPU); a mismatched pair (RTX 5080 + the CPU's iGPU, under chaos
exec) can, if B's frames are made as cheap for the iGPU as A's are for the 5080.

- `wdb_smoke afr_gpuload --gpu-load-a <n> --gpu-load-b <n>`: the load pass's iterations per pixel in the frames A owns and in
  the frames B owns under `WDB_AFR_PATTERN` (the same rule the layer applies, `afr_owner_is_b`; without the layer every frame
  is A's). B's frames stay full size: only the shader cost differs. The expected pixels do not depend on the load.
- `--calibrate <ms>`: 64 frames before the measured run, fenced one at a time in four phases of 16 (64 iterations; scaled to
  the target; the linear fit of the two; verification), per owning device; prints `AFR_GPULOAD_CAL` with every phase and
  `AFR_GPULOAD ... load_a= load_b= svc_a_ms= svc_b_ms= calibrated=1`, so a run repeats exactly with `--gpu-load-a/-b` and no
  calibration. The application cannot read the layer's log, so the measure is the application's own submit-to-fence time of
  a frame alone on its device (for B's frames that includes the handover); the report shows the pacer's `hr_svc_a_us /
  hr_svc_b_us` beside it as the layer's view.
- `scripts/run_smooth_pair.sh` (in the kit; `--help`): one command: the pair (same device by default, with
  `WDB_TEST_B_EXEC=full`; `--pair <A bdf> <B bdf>` adds `WDB_TEST_CHAOS=1` when the two PCI ids differ and stops with one line
  when the layer's knob list lacks it), calibration (`--target-ms`, default 12), the sweep (pace off | auto, x
  `WDB_AFR_PACE_POLICY` release | image when listed, x depth 2 | 3, x present queue app | own when listed, x `--reps` 3; plus A
  alone without the layer and mirror), `WDB_AFR_SCREEN=1`, the display's resolution, `--present-mode` immediate (or mailbox).
  The layer comes only from a private manifest directory (`VK_IMPLICIT_LAYER_PATH`, empty `XDG_DATA_HOME`; each run's
  `layer_lib.txt` is the log's header line naming it). Every run in its own process group under `timeout` (and `flock --lock`);
  `--budget-s` (default 360) stops starting runs; a run with `rc.txt` is never redone (resume by running again).
  `tools/smooth_report.py` writes `SMOOTH.md`: one row per configuration (median of its runs), a pair statement at the top, a
  verdict line.
- Checks and options added on the tester's pair (2026-11-18, w5-tester-smooth): the script STOPS (exit 4, one line) when the probe,
  the calibration or any AFR run of the sweep has no alternate frames (`AFR_INIT state=on` and the last `MIRROR_TOPOLOGY
  b_exec=full`), or when the calibration measured no frame of B's (its 4th `t_b_ms` is 0). On a mismatched pair whose probe
  has no alternate frames it retries the probe once with `wdb_smoke --no-bda` (two drivers: bufferDeviceAddress keeps B
  record-only) and keeps that only if it helps; `--no-bda` forces it; `setup.txt smoke_extra=` says which. `--present-mode`
  takes `fifo`. `--wait-others <s>`: before every run wait up to s seconds while another test program of the same user runs
  (a machine shared with another engineer; `waits.txt`). `smooth_report.py` leaves a run whose `AFR_SCREEN` saw no frame
  (`reported=0`) out of the on-screen medians and lists it (FIFO on that pair, pacing-study 13.6).

**Rehearsal (one RTX 5080 as A and B, 2560x1440 immediate, XWayland 120 Hz, `src=present_wait`, 3 x 300 frames, 142 s).**
This layer has no `WDB_AFR_PACE_POLICY` (the image policy lives on w3-pacing), so the policy dimension did not run. Loads
calibrated a=4480 b=6296 for 12 ms; on one card the pacer saw about 20 ms per device frame (time-sharing). Screen interval
p50/p99 ms and alternation per mille: default (auto, d2, app) 10.50/22.63, 1335; auto d3 app 9.00/22.75, 1377; auto d3 own
11.25/31.75, 434; off d2 app 6.75/22.75, 1253; mirror 8.50/10.43, 216. As on one card in 19.1, the release-side evenness of
the pacer (rel alt 95-101 with the app queue) does not reach the screen (1335-1377). These figures prove the tool, not two cards.

**The pair.** Chaos exec has stage 1 only (B created on the other driver, mirror mode); AFR on a mismatched pair is its stage 3
(rungs 5-6), not started on 2026-11-18. When it is, from a tree that has both branches (environment as in the AFR runbook):

    WDB_GPU_A=0000:01:00.0 scripts/run_smooth_pair.sh --pair 0000:01:00.0 0000:79:00.0 --width 1280 --height 720 \
        --lock ~/wdb-test/.gpu.lock --smoke build/tools/wdb_smoke/wdb_smoke --layer-so build/libVkLayer_wdb_afr.so --out pair-720p

(the iGPU has about 512 MiB: start at 1280x720, then the display's size.)

### 19.3 The phase offset between the two devices (`WDB_AFR_PHASE`, ruling 51; as built 2026-11-18, lane w6-phase)

**What it is for.** With ruling 50's default the application, throttled at depth 2, starts device A's frame k and device
B's frame k+1 together, so the two images complete together and only the pacer's hold spaces the releases (pacing study
13-14: on-screen alternation 151-199 per mille, p99 two periods). `WDB_AFR_PHASE=half` (or a per mille of the pair
period) delays the START of one device's frames so that the images complete half a period apart. Default `off`.

**As built** (`src/layer/mirror/afr_phase.h`, pure, unit-tested in `tests/unit/test_afr_phase.cpp`; integration
`afr.cpp` `phase_start`, called from `sync.cpp` `acquire`):
- site: the return of the application's successful `vkAcquireNextImageKHR` / `vkAcquireNextImage2KHR`, once per frame
  (the frame being built, `AfrDev::frame`). Not the present's return: in a frame loop (own fence wait, acquire, record,
  submit, present) the acquire is the last call that can block before the frame's first submit, so a delay there moves
  that submit one for one; a delay at the present's return is absorbed by the application's own fence wait or by the
  layer's acquire poll while records are queued (`acquire_afr`). Sliced at 2 ms, opened by `gate_epoch` and device loss;
  no layer lock is held; no allocation, no thread;
- signal: the image completions the pacer sees (its ready time, or an earlier poll's completion), one phase sample per
  (A k, B k+1) pair against the MEASURED pair period (B-to-B completions, EMA 1/4). Frame starts were rejected because
  even starts give uneven completions whenever one device is slower; the pacer's period estimate (2 I) was rejected for
  the phase because a hold stretches the real cadence (measured 20 ms against an estimated 13.1 ms);
- controller: error e = target - phase, wrapped to half a period, dead band 1/40 period; the device that completes early
  is delayed (`WDB_TEST_AFR_PHASE_MOVER`); mode `shift` (default) holds one frame start by e and waits until the effect is
  measured, mode `hold` keeps a hold on every start of that device's frames, stepped by the error and clamped; every hold
  is at most one period (the shorter of the pacer's and the measured one, and 50 ms); mode `space` instead holds every
  frame start (either device) to the previous start + the target share of the period x 15/16, at most half a period; dropped while the pacer is not
  GPU-bound, the pattern is not `ab`, or in warm-up; where the frame-start gate (section 12.7, `WDB_AFR_LATENCY`) already held the start at
  least as long nothing is added, else the remainder. The pacer's application cadence (`c_app`) excludes the phase holds,
  else a hold reads as a CPU-bound application and switches pacing off;
- statistics, appended to AFR_PACE: `phase` (the knob), `phase_target_pm`, `phase_pm_p50` (B's completion after A's in
  per mille of the measured period, 25 pm buckets), `phase_samples`, `phase_holds` / `_a` / `_b`, `phase_held_us`,
  `phase_hold_us_max`, `phase_w_<why>` (in_band, in_flight, not_owner, not_bound, pattern, warmup, gate). AFR_PACE_INIT
  appends `phase=`, `phase_site=acquire`, `phase_mover=`, `phase_mode=`.

**Measured** (pacing study section 15): on the RX 9070 XT + integrated GPU pair no setting brings on-screen alternation
below the default's (157-174): `half` 253-483 at up to -20 % frame rate, `space` 196-372 at an equal frame rate; with the
pacer off the offset alone does nothing (1673-1976). A hold on one device's frame start is carried by the application's
single thread into the other device's next frame, so the pair moves as a whole; and with A's frames at 5.8-8 ms against
B's 11.4 ms even starts still give paired completions. It stays `off`; `space` is the variant to try on two equal cards
(section 15.4 lists what to measure).

**Amended 2026-11-19 (ruling 59, section 19.5).** Ruling 51's outcome ("measured worse, stays off") was decided on screen intervals
and frame rate only. Re-measured with the animation error (pacing study 17, 1200-frame runs): by the ruling's start (the present's
return) the default has the lowest p95 and `space` raises it (1.2-4.85 against 0.7-1.45 ms) and the on-screen p99 (+24 to +38 per
cent); `half` loses frame rate. By the acquire-based start `space` removes the default's half-period judder (anim(acq) p50 0.15-0.5
against 2.95-8.5 ms). Under rule (c) the outcome stands on this pair: off. The mode is now a setting, `WDB_AFR_PHASE_MODE` (the test
name still works).

**On the day** (`TWO_CARD_DAY.md` row 17): `run_smooth_pair.sh --pair <A> <B> --phase` runs the re-measure in one command:
after the probe and the calibration, `--reps` interleaved runs each of `afr_default` (the layer's defaults), `afr_pace-off`,
`afr_phase-half_space` (`WDB_AFR_PHASE=half WDB_AFR_PHASE_MODE=space`; the test name on an older layer), `afr_phase-half_space_pacer`
(when listed), `afr_phase-half` and `afr_pol-image_d3` (when listed), plus A alone without the layer, A alone through the layer
(`base_alone`) and mirror with a record-only B (`base_mirror`); SMOOTH.md then carries the columns `phase`, `phase_pm_p50`,
`phase_holds` and `phase_held_us` and the judder columns of 19.5, and the two verdicts compare against `afr_default`.
FIFO is a second run with `--present-mode fifo`. `kit_report.py` and `log2summary.py` print the AFR_PACE_INIT `phase=` /
`phase_mode=` and the AFR_PACE `phase_*` fields.


### 19.4 True completion times (`WDB_AFR_TRUE_DONE`) and the present thread's polling (`WDB_AFR_PT_POLL`) (lane w7-svc, 2026-11-18)

**Why.** The only completion time the layer had for a frame was the present thread's look (`PresentRecord::t_done_ns`): the
thread goes through the records in order and, while it waited for B's frame, it polled the records behind only when one of
them needed polling as that wait BEGAN. On the RX 9070 XT + iGPU pair the next A frame is let through the depth bound by the
release just made, so its record is queued a moment after the wait for B's frame began: it was first looked at when B's frame
was ready. A's frame k+1 was therefore "seen done" 10-12 us after B's frame k whatever A's own work took (pacing study 15.3),
AFR_LAT's `render_a` read 11.0 ms for about 7 ms of work, and the pacer's A estimator was starved (below).

**Instrument** (`src/layer/mirror/afr_truedone.h` pure statistics, unit-tested in `tests/unit/test_afr_truedone.cpp`;
`afr_truedone.cpp` runtime). `WDB_AFR_TRUE_DONE=1` (default `0`; exec=owner with the pacer only, else `AFR_TDONE_INIT
state=off`). At the start of every afr `vkQueuePresentKHR` (`sync.cpp present_afr`, right after `begin_present`, before the
depth-bound wait) the layer submits an EMPTY batch with a fence of its own on the queue of the device that owns the frame: A's
present queue under its `aq`, or B's matching queue under its `bq` lock (B gated, `BWatch`). An empty batch's fence signals
once every batch submitted to that queue before it is complete, i.e. when the frame's work on its own device is done. One
watcher thread per device (`wdb-tdone-a`, `wdb-tdone-b`, created with every signal blocked) waits for its fences in order
(`vkWaitForFences`, 20 ms slices so a stop is seen), stamps `mono_ns()`, resets the fence and frees its slot. The fences are a
pool of 8 per device that nothing else in the layer touches: the application thread claims a free one with an atomic (no
lock), only its watcher waits on, resets or frees it after the submit, and the pool is destroyed at `device_destroying`, after
the watchers were joined (`afr::td::stop`, called by `device.cpp before_device_destroy` after the present thread stopped) and
after B's drain (B's fences are left to B when B is out of use). So no fence is reset or destroyed under a waiter. A full pool
or a failed submit leaves that frame unstamped (`td_miss_*`). The present thread adds the B frames' image-complete time on A
(its own wait for the copy-in fence on the own queue, already exact) for the `td_img_*` series.

**Lines** (docs/MIRROR_LOG_FORMAT.md, "AFR true completion times"): `AFR_TDONE_INIT`, `AFR_PACE ... td=<0|1> td_*` (appended
after the phase fields; ` td=0` when off), `AFR_PACE_INIT ... pt_poll= td=` (appended), DEBUG `AFR_TDONE` / `AFR_TDONE_IMG`
per frame with absolute times. `tools/td_timeline.py <debug log>` prints the per-frame time line (kick, call, true done, seen
done, image on A, release) and the median of every leg; `smooth_report.py` adds the columns `true alt`, `true img alt`, `true
reorder`, `A call->done p50/p99` and `true svc A/B` when any run carried `td=1`. Both are in the kit.

**Cost when on**: one `vkQueueSubmit` of an empty batch per frame in the application's present call (on the owner's queue, under
its lock), one condition-variable signal, two threads asleep in `vkWaitForFences`, one leaf mutex per stamp. Off (the default):
`device_created` returns at the knob and every hook is one pointer test; the only trace is ` td=0` on AFR_PACE.

**`WDB_AFR_PT_POLL=start|always`** (default `start`, P8's rule unchanged; `afr_present_logic.h pt_wait_slice_ns`,
unit-tested): `always` cuts every slice of the present thread's waits (B's fence, an A record's forward fence, the own queue's
copy-in fence) to the 1 ms poll period wherever the accounting exists, so a record queued during a wait is looked at within
about 1 ms. It was built as the fix for the pacer's A estimate (below) and measured against `start` on the four sets of
pacing study 16 (3 runs each). It was not no-worse on every set, so it stays off. On the w7 build: 720p 12 ms on-screen
alternation 166 against 161 and p95 6.75 against 6.25 ms; 720p 20 ms alternation 185 against 165. On w8-svc (16.6): 1440p
alternation 161 against 159 and 185.1 against 185.8 fps; the other three sets equal or better. AFR_PACE_INIT appends `pt_poll=<start|always> td=<0|1>`.

**Which queue (review F10, 2026-11-19).** The submit hook (`sync.cpp submit_impl`, `afr::td::on_submit`; with the knob off one
pointer test) records, per device, the application queue of the last submit under an owner route that carried render work
(a command buffer with `kCbRender` and without `kCbBoth`, which only the owner runs). The fence goes behind that submit: on that
queue on A, or on its matching B queue (under its lock) on B, when it is not the present's queue (`td_render_q` counts those
frames; `afr_truedone.h fence_queue`, unit-tested). A render queue the layer cannot submit to on the owner device (no matching B
queue) leaves the frame unstamped, counted in `td_other_queue` (appended to AFR_PACE, not in `td_miss_*`): a stamp on the present
queue could be earlier than the rendering. Before this, a game that rendered on one queue and presented on another was stamped
on the present queue, which completes with its own work only: too early.

**Limits.** The fence covers the queue of the frame's last render submit on the owner device (the present's queue when the
application renders there). Work submitted to a third queue (async compute next to the render queue) before the present is not
covered by the stamp. `wdb_smoke` cannot render on one queue and present on another on lavapipe (lavapipe has one queue), so
the bench has no case of it; the choice is unit-tested. A frame with no stamp is counted (`td_miss_*`, `td_other_queue`), never
guessed.

**What the instrument showed on the RX 9070 XT + iGPU pair** (pacing study 16.6, branch w8-svc on base 6a4eb5f; IMMEDIATE,
300 frames, 3 runs per configuration, the layer's defaults: hostptr, own queue, pace auto, release, depth 2; the w7 build on
f0cb69c in 16.1-16.5 gave the same answers within the runs' spread):
- **A's frames do not complete in a pair with B's, and not evenly either: A's frame k+1 truly completes 3.7-3.8 ms (720p
  12 ms) / 1.6 ms (1440p 12 ms) BEFORE B's frame k** (p50 per run). A(k+1) is kicked 0.6 ms (720p) / 2.3-2.5 ms (1440p)
  after B(k). A's frame takes 6.9-7.0 / 6.7-6.8 ms and B's takes 11.3 / 10.7-10.9 ms. 143-147 of 299 frames, nearly every A
  frame, finish before the frame ahead of them. In frame order (the order the screen takes) the images are therefore ready
  in pairs for real: true completion alternation 1984-1989 per mille on all four sets, image-on-A alternation 1980-1987, the
  same as the pacer's `img_alt` of pacing study 14-15. The look did not create the pairing. It only hid that A is early.
- **A's 11.0 ms from present call to "done" (AFR_LAT `render_a`, 11.06-11.08 ms at 720p 12 ms) are A's own work (call to
  true completion 6.8-7.0 ms p50) plus the present thread's late look (4.15-4.28 ms p50).** A's record is queued while the
  thread waits for B's frame k and is looked at when that wait ends, 0.11-0.13 ms before B's frame k is complete on A. It
  is not a wait behind B's copy-in: the copy-in runs on the own queue (family 1), A's frame is complete 3.7 ms before B's
  frame k is even done on B, and A's work waits for nothing of B's (hostptr: no shared fences, pacing study 14.1). At 1440p:
  6.7 ms of work plus a 3.5-3.7 ms look (`render_a` 10.2-10.4 ms).
- **The pacer's `hr_svc_a`** measures the right interval (completion - max(kick, A's previous completion)), but it gets
  almost no samples. An A completion seen late is not exact, and its upper bound (seen - kick, about 11 ms) is above the
  estimate, so it is ignored by design. A therefore got 0-6 samples a run in 41 of the 42 runs without
  `WDB_AFR_PT_POLL=always` (one run had 20, 19 of them upper bounds), all from the first frames, so `hr_svc_a` reads those
  start-up frames: 3.9-15.9 ms per run (0 in the one run with no sample) against a true 4.2-12.4 ms. The "5.7 ms" of pacing study 15 was one such reading. (The pacer's interval `hr_I` is also
  about 5.7 ms at 720p 12 ms, but that is half of B's estimate.) It does not reach the pacer: `interval_ns()` takes A's
  estimate only once it has `warmup` (8) samples, so the interval is B's estimate alone, and B's is right (11.34-11.36 ms
  against a true 11.30 ms at 720p 12 ms, 10.78-10.89 against 10.70-10.76 at 1440p). The estimator of the slower device is
  the one that gets exact samples: the present thread blocks on that device's fence, so the look there is not late. When A
  is the slower device, A's estimate is fed and carries the interval (D1). So this is not a defect for what the pacer
  does, but the figure misleads, as documented here. `WDB_AFR_PT_POLL=always` feeds A's estimate (137-148 samples a run).
  Each sample is a 1 ms poll's look, though, so the estimate reads 13-18 per cent high (8.32 against 7.21 ms at 720p 12 ms,
  8.11 against 6.86 at 1440p). Once warm it enters the interval, which on two equal cards would lengthen the pacer's holds.
  That is another reason the knob stays off. A sound input would be the true completion (open: feeding the pacer from the
  watchers when `WDB_AFR_TRUE_DONE=1`).
- **Cost of `WDB_AFR_TRUE_DONE=1`**: none above the run-to-run spread on the four sets (frame rate within 0.4 per cent,
  on-screen p95 equal, p99 within 0.5 ms, alternation within the runs' spread; pacing study 16.6). `td_miss` was 0 in every
  run.


### 19.5 Judder: animation error and start-to-screen latency (ruling 59; as built 2026-11-19, lane w9-judder)

**Why.** Until now the pacer was judged by how evenly frames reach the screen (`AFR_SCREEN alt_pm`). A game advances its world by
the time between its frame starts, so what it shows is smooth only when each frame reaches the screen as far after the previous one
as the application advanced: two pictures that are nearly equal followed by a double step, shown at even intervals, is judder, and
no screen-interval figure sees it. Ruling 59: (a) the layer measures it; (b) the phase modes of ruling 51 are re-measured with it;
(c) the default becomes the configuration with the lowest 95th-percentile animation error whose frame rate is within 2 per cent of
today's default and whose on-screen 99th-percentile interval is within 15 per cent, on every measured configuration; if none
qualifies the default stays and the day decides on two equal cards with the same table.

**Definitions** (`src/layer/mirror/afr_screen.h`, pure, unit-tested in `tests/unit/test_afr_screen.cpp`):
- a frame's **start** is the return of the previous frame's `vkQueuePresentKHR` to the application, stamped after every hold the
  layer makes in that call (the depth bound, the frame-start gate at its present site, a phase hold at the present site). Why this
  one: it is the first moment the application's thread is back in its own code and can sample its clock for the next frame, it
  exists in every frame loop, and it does not depend on where the application puts its own frame-in-flight wait or its acquire. A
  hold of the layer that delays that return moves the start; a hold in the acquire moves the next start (the acquire is part of the
  present-to-present loop). Beside it the layer records the frame's first acquire return (after the phase hold) and its first submit
  (the pacer's kick) for the DEBUG line `AFR_SCREEN_FRAME`, and it computes the same error with the acquire return as the start
  (`anim_acq_*`): that is what an application sees that samples its clock after its own frame-in-flight fence wait or its acquire;
- the **screen** time is the one `AFR_SCREEN` already takes (the present-wait return); on a device without present_wait the
  layer's release stands in (`AFR_SCREEN_OFF ... fallback=release`, `AFR_SCREEN src=release`, no helper thread, no present id);
- per frame k whose predecessor also reported and both have a start: **animation error** = (screen[k] - screen[k-1]) - (start[k] -
  start[k-1]); **latency** = screen[k] - start[k], per owning device. anim_err[k] = latency[k] - latency[k-1]: with pattern ab the
  starts are as even as the screen exactly when both devices' frames have the same start-to-screen latency.

**Fields** appended to `AFR_SCREEN` (docs/MIRROR_LOG_FORMAT.md, "AFR judder"): `anim_n`, `anim_err_us_p50|p95|p99` (|error|,
50 us buckets, lower edge), `anim_pm_p50|p95` (per mille of the mean on-screen interval), `lat_a_n`, `lat_a_us_p50|p95`, `lat_b_n`,
`lat_b_us_p50|p95`, `lat_ab_diff_us` (|mean A - mean B|), `start_alt_pm` (`alt_pm`'s formula on the start intervals), `anim_acq_n`,
`anim_acq_us_p50|p95`, `anim_acq_pm_p95`, `acq_alt_pm`. Mirror mode and one device alone (afr pattern `a`) print the same fields:
the baseline. DEBUG `AFR_SCREEN_FRAME` per reported frame; `tools/judder_frames.py <log>` (in the kit) prints the error for the
three start definitions and a time line.

**Cost.** Always on where `WDB_AFR_SCREEN=1` is, no knob and no thread of its own. On the application's thread: one relaxed store
of `mono_ns()` at the return of each present and one compare-and-swap at the first acquire of a frame (one test of the screen knob
when it is off), two more words in the record; the statistics are computed on the screen helper thread. Not measured separately: the 300-frame
runs of 2026-11-19 (pacing study 17.1) give the default 175.2 / 185.5 / 301.0 / 106.6 fps at 720p 12 / 1440p 12 / 720p 8 / 720p
20 ms against 176.0 / 185.8 / 299.8 / 106.8 on the w8 build without it (pacing study 16.6), within the runs' spread.

**Status.** Built: the statistics, the hooks (`sync.cpp` acquire and the application's present return, `afr_present_thread.cpp`
defer_present and the real present, `present_stage2a`), the release fallback, the DEBUG line, `smooth_report.py` columns and the
judder verdict by rule (c), `log2summary.py` and `kit_report.py` lines, `run_smooth_pair.sh --phase` with the baselines and the
phase variants. Bench: `test-afr-lavapipe.sh` step 12.6 (lavapipe has no present_wait: the release fallback).

**Start spacing is a setting** (ruling 59): `WDB_AFR_PHASE_MODE=shift|hold|space` (unset: the earlier test name
`WDB_TEST_AFR_PHASE_MODE` still works, else `shift`). Two test knobs for the re-measure: `WDB_TEST_AFR_PHASE_SPACE_REF=pacer`
(space by the pacer's 2 I instead of the shorter of it and the measured period) and `WDB_TEST_AFR_PHASE_SITE=present` (the space
hold at the return of the application's present instead of its acquire). `AFR_PACE_INIT` appends `phase_space_ref=` and prints
`phase_site=acquire|present`. The meat3 side has no setting for any of these.

**Measured** (pacing study section 17, 2026-11-19, the tester's PC: RX 9070 XT as A + the Ryzen 7 9800X3D's integrated GPU as B,
afr_gpuload, 1200 frames per run so that the pacer's warm-up is about 1.5 per cent of the frames, three runs per cell): medians of three runs; anim in us, p95 per mille in brackets; start = the present's return; anim(acq) = start
at the first acquire; lat = start to screen p50, ms.

| set | one card (A alone through the layer): anim p50 / p95 | default: anim p50 / p95, anim(acq) p50, lat A / B, scr p99 ms | space: anim p50 / p95, anim(acq) p50, scr p99 ms |
|---|---|---|---|
| 720p 12 ms IMMEDIATE | 150 / 350 (59) | 500 / 950 (166), 5000, 17.25 / 17.75, 6.75 | 1000 / 2750 (480), 150, 8.50 |
| 1440p 12 ms IMMEDIATE | 100 / 400 (61) | 350 / 900 (166), 3800, 16.50 / 17.00, 6.25 | 400 / 1600 (294), 250, 7.75 |
| 720p 8 ms IMMEDIATE | 50 / 350 (87) | 150 / 700 (210), 2950, 10.25 / 10.50, 4.00 | 200 / 1200 (359), 150, 5.00 |
| 720p 20 ms IMMEDIATE | 150 / 450 (45) | 900 / 1450 (153), 8500, 28.25 / 29.25, 10.50 | 2900 / 4850 (514), 500, 14.50 |
| 720p 12 ms FIFO | 400 / 1350 (101) | 350 / 1100 (82), 350, 93.25 / 93.25, 14.50 | 350 / 1100 (82), 300, 14.50 |
| 720p 20 ms FIFO | 400 / 1450 (108) | 750 / 2250 (168), 700, 92.50 / 92.25, 14.50 | 750 / 2300 (172), 700, 14.75 |

(1440p and 720p 8 ms FIFO: every configuration within 0.15 ms of the one card's p95.) At the defaults the judder the ruling measures
is two to three times one card's at p95 (IMMEDIATE) and comes from the two devices' latencies differing by 0.25-1.0 ms. But the application's
frame starts by the acquire come in pairs: an application that samples its clock after its own frame-in-flight wait sees half a pair
period of error on every frame (anim(acq) 3-8.5 ms). The present returns are even; the B frame then waits in the application's fence
wait for B's previous frame, so its acquire lands next to A's (pacing study 17.3). Start spacing (`space`) removes that (anim(acq)
p50 0.15-0.5 ms) but raises the present-return figure and the on-screen p99 (+24 to +38 per cent).

**Decision by rule (c).** No configuration qualifies with a lower anim p95 than the default on every set (pacing study 17.5): pace off
fails the p99 condition (+80 to +86 per cent), `half` the frame rate (-1.2 to -21.8 per cent), `space` (either reference) and the
image policy at depth 3 the p99 condition; the space hold at the present's return qualifies but held nothing on this pair and equals
the default. **The default stays** (`WDB_AFR_PHASE=off`); no bench step changes. The day decides on two equal cards with the same
table (`TWO_CARD_DAY.md` rows 14 and 17), reading `anim_acq_*` beside `anim_err_*`: on this pair the two start definitions rank
start spacing in opposite order.

## 20. Vsync: `WDB_VSYNC` (ruling 55; as built 2026-11-18, lane w8-vsync)

`WDB_VSYNC=app|off|on`, default `app`. The layer leaves the present mode to the game unless the knob says otherwise: `off`
creates A's swapchain with IMMEDIATE, or MAILBOX when the surface (queried on device A at each swapchain creation) does not offer
IMMEDIATE, else keeps the game's mode with one WARN; `on` creates it with FIFO, which every surface offers. It acts in mirror
and afr mode, in every state of AFR (on, off, B degraded: vsync is not an AFR matter), because there the layer creates the
swapchain itself (`sync.cpp hw_vkCreateSwapchainKHR`, before AFR's and the HUD's edits of the create info, so the pacer, the
screen timing, the HUD and the recon's `PRESENT_TIMING` see the mode used). In recon mode the layer only observes a swapchain
the next layer creates, so the knob is not applied there and one line says so. A shared presentable image mode is kept
(`why=shared_kept_app`). The game's own queries of the surface are answered unchanged. Log: one `MIRROR_VSYNC` line per
swapchain (`MIRROR_LOG_FORMAT.md`), `MIRROR_STATS vsync= vsync_present_rewrites=` (appended); `log2summary.py` lists the line
under Swapchains, `kit_report.py` prints `present mode (MIRROR_VSYNC, knob requested->used why)` beside the on-screen timing.

**VK_KHR/EXT_swapchain_maintenance1.** The layer hides the extension in mirror and afr mode (ext_policy.txt: the layer owns
presentation), so a game cannot enable it and the generated chain walk strips its structures if one arrives anyway. The
per-present mode switch (`VkSwapchainPresentModeInfo`, which DXVK and vkd3d-proton use when the extension is there) and the
mode list at creation (`VkSwapchainPresentModesCreateInfo`) therefore never reach the driver; A's swapchain has the single mode
`used`, which is valid whatever the game listed. The rewrite of both structures (the list becomes exactly the forced mode; every
entry of a present's list becomes that swapchain's forced mode; a `VkSwapchainPresentScalingCreateInfo` is checked against the
forced mode's scaling capabilities, else the game's mode is kept with a WARN) is built and unit-tested
(`vsync_logic.h`, `tests/unit/test_vsync_logic.cpp`) for the day the policy lets the extension through; it is exercised neither
on lavapipe nor on hardware today. The present rewrite is made on the layer's arena copy of the present info
(`sync.cpp hw_vkQueuePresentKHR`, right after the copy); the deferred present copies only `VkPresentRegionsKHR` into its record
(`afr_present_thread.cpp pnext_deferrable` / `copy_regions`) and treats any other chain node, a present-mode info included, as
not deferrable, so such a present drains and takes the Stage 2a path, which presents that rewritten copy. Without the extension DXVK and vkd3d-proton change vsync by recreating the swapchain, which
goes through the same create path. Measured below: DXVK's log reads `swapchainMaintenance1 : 0` for both spellings and
`Present mode: ... (dynamic: no)`; `vsync_present_rewrites=0` in every run.

**Bench.** `scripts/test-afr-lavapipe.sh` step 23 (afr_clear windowed under Xvfb, the Khronos validation layer on, clean):
the program asking for fifo with `off` and for immediate with `on`, in mirror and in afr (owner ab, at `WDB_AFR_DEPTH=0` as
5.8: at depth 2 the validation layer below WDB reports `MissingAcquireWait` for the deferred present with or without the
knob; 23.8 counts it in three runs without `WDB_VSYNC`: 0 to 7 messages in four bench runs, plain and `--twin`); unset (`why=app`,
`supported=-`); a malformed value (WARN, app); recon mode (`why=not_applied_recon`). Lavapipe's X11 surface offers
`immediate,mailbox,fifo,fifo_relaxed`.

### 20.1 Measured (2026-11-18, the tester's PC: RX 9070 XT + the CPU's integrated GPU, KDE Wayland through XWayland)

The surface offered `immediate,mailbox,fifo,fifo_relaxed` in every run; no mode was refused and no run had an AFR_OFF or
MIRROR_B_DEGRADED line; AFR_INIT `state=on` in every afr run. Outputs: DP-2 2560x1440 at 164.99 Hz, DP-3 and HDMI-A-1 at
74.89 Hz. wdb_smoke's 2560x1440 window was paced at 74-75 per second under FIFO (the compositor placed it on a 74.89 Hz
output); the Direct3D programs' 720 px window at 165-168 per second (the 165 Hz output).

wdb_smoke `afr_gpuload --gpu-load 50`, 2560x1440, 300 frames, `WDB_AFR_SCREEN=1`, three runs each (frame rate from the
program's own mean frame time; on-screen alternation from the last `AFR_SCREEN alt_pm`). Mirror: the RX 9070 XT as A and B
(`WDB_TEST_SAME_DEVICE=1`). AFR: the chaos pair (B = the integrated GPU), exec=owner ab.

| program asks | WDB_VSYNC | MIRROR_VSYNC used / why | mirror fps | afr fps | afr on-screen alt_pm |
|---|---|---|---|---|---|
| fifo | unset | fifo / app | 75.7-75.8 | 76.1-76.2 | 41-47 |
| fifo | off | immediate / forced | 5000-5102 | 211.9-214.0 | 185-195 |
| fifo | on | fifo / forced | 75.7-75.8 | 76.3-76.4 | 40-52 |
| immediate | unset | immediate / app | 5000-5051 | 213.3-216.3 | 187-191 |
| immediate | off | immediate / forced | 5025-5051 | 212.4-216.8 | 183-203 |
| immediate | on | fifo / forced | 75.8 | 76.2-76.3 | 34-54 |

Direct3D through Proton Experimental (`run_translate_hw.sh --protons exp --programs "d3d11 d3d12_tri" --size 720
--interval 0|1`; d3d11 through DXVK, d3d12_tri through vkd3d-proton), 300 frames, one run each; mirror on the RX 9070 XT
alone, afr_owner on the pair. Every program passed (d3d12_tri: 30 of 30 readbacks right). d3d11_tri creates one swapchain,
d3d12_tri two (vkd3d-proton); every `MIRROR_VSYNC` line of a run had the same `used`, so the choice held for the whole run.

| sync interval (mode asked) | WDB_VSYNC | used | d3d11 mirror / afr fps | d3d12_tri mirror / afr fps |
|---|---|---|---|---|
| 0 (immediate) | unset | immediate | 3704 / 3333 | 111 / 2804 |
| 0 (immediate) | off | immediate | 12500 / 3297 | 10345 / 2655 |
| 0 (immediate) | on | fifo | 167.6 / 166.5 | 166.4 / 166.5 |
| 1 (fifo) | unset | fifo | 167.6 / 166.7 | 166.7 / 166.2 |
| 1 (fifo) | off | immediate | 726 / 3448 | 10000 / 2830 |
| 1 (fifo) | on | fifo | 167.3 / 166.8 | 166.4 / 165.5 |

The two low figures among the uncapped runs (d3d12_tri 111 unset at interval 0 in mirror, d3d11 726 off at interval 1 in
mirror) are single runs of a 300-frame program whose total time includes the window's first frames; their `MIRROR_VSYNC` and
`AFR_SCREEN present_mode=immediate` lines show the uncapped mode. Raw data and commands: the lane's scratchpad
(`tester/vsync/`).

## 21. Packed transfers: `WDB_AFR_XFER_PACK` (ruling 58; as built 2026-11-19, lane w8-pack)

**What it is.** An experiment, off by default: the transport (section 13) may send a frame or a dependency image in fewer bytes,
losslessly. `WDB_AFR_XFER_PACK=off|raw|drop|auto`, default `off`; with `off` no packing state exists, no line is written and every
command stream is what it was. `raw` keeps every transfer raw and only adds the GPU timestamps and the statistics (the
baseline of a measurement); `drop` is step 1 alone; `auto` is step 1 plus the block coder. Code: `src/layer/mirror/xfer_pack.h`,
`xfer_pack.cpp` (run time), `xfer_pack_logic.h` (layout, reference coder, back-off; unit-tested in
`tests/unit/test_xfer_pack_logic.cpp`), `src/layer/mirror/shaders/xfer_pack.comp` and `xfer_unpack.comp` (SPIR-V headers built
by `shaders/build_xfer.sh` and committed). The clients (the handover, the dependency copies, the audit) call the transport as
before; the handover only tells it whether the swapchain is opaque and whether its host-step hook reads the bytes.

**Step 1: send only what carries information.** A presented image whose swapchain has `compositeAlpha` OPAQUE and an 8-bit or
16-bit four-channel UNORM, SRGB or SFLOAT format is sent without its alpha (three bytes per texel for B8G8R8A8); the receiver
writes 1.0 there (0xFF, half 0x3C00), which is what the presentation engine assumes for every texel of an opaque image. The
format and the swapchain decide, never the pixels. Every other image, and every channel of it, is sent whole. "Padding
channels" do not occur in the formats that pack (the transport carries X8_D24 depth raw), and "the used extent" is the image's
extent: the transport copies whole images (section 13), and nothing in the layer knows a smaller written area.

**Step 2: the block coder.** For 8-bit four-channel and 16-bit four-channel formats (the presented frame, most history images,
HDR history); every other format goes raw. The raw texel stream (the transport's layout) is cut into blocks of 64 consecutive
texels, one compute workgroup each. Per block and per sent channel the encoder stores a base (the minimum of the 64 values,
read as their bit patterns: NaN payloads, infinities, denormals and negative zero are carried as they are) and a bit width (the
bits of maximum minus minimum; 0 for a constant channel), then the 64 differences in that many bits. A block whose channels need
every bit costs exactly its raw bytes plus an 8-byte (16-bit formats: 16-byte) header, so "a block that does not shrink is
stored raw" holds by construction. The layout (`xfer_pack_logic.h`): a 64-byte stream header (magic, mode, the encoder's byte
count, `raw_all`), the block headers, then one region per block at the block's raw size, so a block always fits and the slot
stays sized for the raw worst case (plus the headers: 3 per cent for 8-bit formats).

**Why this layout and no prefix sum.** On the hostptr and dmabuf rungs the slot is host memory that both devices map; what
crosses the bus is what the encoder writes and what the decoder reads, not the slot's size. So each block is written at a fixed
place (its raw offset) and only its packed words are written: no size pass, no prefix sum, no second dispatch, every block
independent, and the decoder of block i reads block i's header and its words, nothing else. The stream's byte count comes from
one atomic add per workgroup into a device-local counter that is copied into the stream header (for the statistics and the
auto back-off). A compacted stream would only pay where the whole slot is copied (the memcpy rung's CPU copy), and that rung
does not pack.

**The run-time path.** On the producer: the image is copied into a device-local scratch buffer (the raw layout, one per slot), the
encoder reads it and writes the packed stream into the slot's shared memory, the counter is copied into the stream header; on
the consumer: the decoder reads the slot and writes its own scratch buffer, which is copied into the image. The slot's buffers
get STORAGE usage on both devices (RADV on the RX 9070 XT and on the integrated GPU, and lavapipe, accept it on imported host
memory and on the dmabuf rung's export; a creation that fails with it is made again raw, `why=storage`). The FOREIGN acquire / release of section 13 is kept, with the shader stages added. The scratch
copy costs one image read and write in the card's own memory; reading the image directly from the shader would need STORAGE or
SAMPLED usage on the application's images, which the layer does not add. The overlapped copy (`WDB_AFR_DEPSYNC_WAIT=gpu`,
17.10) records the consumer ahead of the host step: the decoder then waits for the host step's writes (a HOST_WRITE to
SHADER_READ barrier) as the copy did. The deferred present thread runs the same calls. Both are covered by the lavapipe bench
(step 25.4, steps 25:7.x).

**Host-step readers.** The DEBUG pixel scan, the handover's verify, the test mark and the audit read raw texels. When such a
reader is on (the handover tells the transport per transfer; the audit always reads), the host step decodes the slot in place
on the CPU first (each block into a 64-texel buffer, then over its own region) and sets `raw_all`; the consumer's decoder then
copies the raw texels. So under DEBUG or verify the handover's GPU decoder is not used; the device's pack self-test covers it.
`WDB_TEST_AFR_MARK` (which writes into the bytes) keeps the handover raw (`why=test_mark`). A consumer queue family without
compute decodes on the host the same way (`why=queue`).

**Exactness.** Lossless, every bit of every channel the receiver keeps (the alpha of an opaque presented image excepted, which the
receiver sets to 1.0). Proved four ways: the reference coder's unit tests (all zeros, all ones, noise, gradients, scene, the
half-float specials NaN with payloads, both infinities, denormals and -0, sizes of 1, 63, 65 texels and 67x33); the **pack
self-test** at device creation (`AFR_XFER_PACK_SELFTEST`, every device with `drop` or `auto` on a shared rung): 67x33 images of
B8G8R8A8 and R16G16B16A16_SFLOAT, opaque and not, every content kind, both directions, through the real channel and shaders; the
GPU's stream must equal the reference encoder's byte for byte and the consumer's readback must equal the image (52 cases; a
failure turns packing off on the device, `why=selftest`); the handover's verify and DEBUG pixels (exec=both and owner) and the
audit of dependency images with the knob on (lavapipe step 25, the machine runs below).

**Auto.** Per channel: when the coded stream is not at least 15 per cent smaller than step 1 alone (the raw image for an image
that keeps its alpha) four transfers in a row, the next 120 transfers are sent as step 1 (an opaque image: it always pays) or
raw, then the coder is tried again. Noise-like content therefore costs one transfer in 31 at the coder's overhead.

**Failure.** Any step that cannot be made leaves the channel raw with one counted reason, never failing the channel or turning
AFR off: `format` (not an 8-bit or 16-bit four-channel colour format; under `drop` an image with nothing to drop), `rung` (memcpy:
the CPU copies the whole slot anyway), `pipeline` (the device's compute pipelines; once per device), `memory` (a scratch buffer,
descriptor set or query pool), `budget` (chaos exec with a budget on B's memory, `WDB_TEST_CHAOS_B_MAX_MB`: every packed channel
needs scratch memory on B, which could push B over the budget later and degrade it; measured: `afr_gamelike` t-c at 3840x2160
uses 1014 of the 1024 MB test budget without packing, and with the handover's scratch B was degraded, `chaos_b_budget`; so
under a budget nothing packs and the slots keep their size), `storage`, `range` (larger than `maxStorageBufferRange`),
`queue`, `test_mark`, `selftest`, `backoff`, `knob_raw`.

**Lines** (`MIRROR_LOG_FORMAT.md`, "Packed transfers"): `AFR_XFER_PACK_SELFTEST` and `AFR_XFER_PACK` (per device),
`AFR_XFER_PACK_CHANNEL` (per channel), `AFR_XFER_PACK_BENCH` (with `WDB_TEST_XFER_BENCH`), and `AFR_XFER_PACK_STATS` written right
after every `AFR_STATS` (its own line: `AFR_STATS` is near the log's 4352-byte line limit): per client (`handover`, `dep`) the
transfers, how many packed, raw and sent bytes, the ratio, the producer's and the consumer's leg on the GPU (timestamps at
BOTTOM_OF_PIPE before and after each leg: the leg includes the scratch copy and the coder), and the reasons for raw transfers.
`log2summary.py` prints them under AFR, `kit_report.py` with the handover parts.

**Timestamps.** Each leg's two stamps are copied on the GPU (`vkCmdCopyQueryPoolResults` with WAIT) into a small host-visible
buffer per channel and device and read from its mapping after the fence. The first cut read them with `vkGetQueryPoolResults`
on the host step: on lavapipe that call takes the queue's lock, which a queue thread blocked in a timeline wait of the
overlapped copy holds, and the overlapped copy deadlocked under load (every run of three parallel runs; none without packing).

**Limits.** The ratio on real games is unknown: no game may run on the test machine. The coder works on 64 texels in a row (one
image row segment), not 2D tiles; a 2D tile or a predictor (differences from the left neighbour) would code smooth content
better and is not built. The scratch buffers cost one raw image per slot and device in device memory (the handover at 2560x1440,
depth 2: three slots, 44 MB per device). The audit's reads are counted in the `dep` statistics. With DEBUG logging the handover is
decoded on the CPU (a few milliseconds at 2560x1440), so DEBUG runs do not time packing. Auto backs off by size only, not by
time: where the coder is slower than the bus (the integrated GPU, below) it still packs.

### 21.1 Measured (2026-11-19, the tester's PC: RX 9070 XT at PCIe 5.0 x16 and the Ryzen 7 9800X3D's integrated GPU, Mesa 26.2.4)

Commands and raw data: the lane's scratchpad (`tester/pack/`: `COMMANDS.txt`, `tools/`, `data/`, `TABLES.md` with every value).
Two setups as lane overlap's: *same*, the RX 9070 XT as both devices (`WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full`, the
transport forced to hostptr, the route two cards take); *pair*, A = RX 9070 XT, B = the integrated GPU (chaos exec, hostptr,
`WDB_TEST_CHAOS_B_MAX_MB=1024`). Three runs per cell; tables give the median and the three values where they matter. Every run
used had `AFR_INIT state=on` and no `AFR_OFF` or `MIRROR_B_DEGRADED` (the exceptions are named). The legs are GPU timestamps
(`AFR_XFER_PACK_BENCH`, `AFR_XFER_PACK_STATS`): out = the producer's leg (image to scratch and the encoder, or the plain copy),
in = the consumer's (decoder and copy, or the plain copy).

**Does transfer time follow the bytes? Yes, on this route.** Raw legs on one RX 9070 XT, B to A, the bench at device creation
(`WDB_TEST_XFER_BENCH`, knob `raw`; medians of three, us):

| image | MB | out | in | out per MB | in per MB |
|---|---|---|---|---|---|
| 1280x720 RGBA8 | 3.7 | 81 | 78 | 21.9 | 21.0 |
| 2560x720 RGBA8 | 7.4 | 138 | 147 | 18.7 | 19.9 |
| 2560x1440 RGBA8 | 14.7 | 269 | 283 | 18.2 | 19.2 |
| 2560x1440 RGBA16F | 29.5 | 526 | 555 | 17.8 | 18.8 |
| 3840x2160 RGBA8 | 33.2 | 591 | 624 | 17.8 | 18.8 |
| 3840x2160 RGBA16F | 66.4 | 1169 | 1247 | 17.6 | 18.8 |

Both legs are proportional to the bytes with a small constant (about 8 us): 18 to 19 us per MB, about 55 GB/s per leg, the bus.
A half image takes half the time and a quarter a quarter.

**The packed legs on one RX 9070 XT** (bench, B8G8R8A8 opaque unless named; ratio = bytes sent / raw; us, medians of three):

| image | variant | ratio | out | in | out + in | against raw |
|---|---|---|---|---|---|---|
| 2560x1440 RGBA8 | raw | 1.000 | 269 | 283 | 552 | |
| | drop (step 1) | 0.750 | 255 | 298 | 553 | 0 per cent |
| | auto, gradient | 0.224 | 201 | 173 | 375 | -32 per cent |
| | auto, scene | 0.561 | 233 | 247 | 480 | -13 per cent |
| | auto, noise (falls back to step 1) | 0.750 | 256 | 299 | 554 | 0 per cent |
| | auto, all zeros (headers only) | 0.031 | 63 | 48 | 111 | -80 per cent |
| 2560x1440 RGBA16F | raw | 1.000 | 526 | 555 | 1081 | |
| | drop | 0.750 | 447 | 472 | 918 | -15 per cent |
| | auto, gradient | 0.234 | 364 | 242 | 606 | -44 per cent |
| | auto, scene | 0.465 | 576 | 440 | 1017 | -6 per cent |
| 3840x2160 RGBA8 | raw | 1.000 | 591 | 624 | 1215 | |
| | drop | 0.750 | 560 | 679 | 1239 | +2 per cent |
| | auto, gradient | 0.218 | 403 | 386 | 789 | -35 per cent |
| | auto, scene | 0.563 | 493 | 556 | 1049 | -14 per cent |
| 3840x2160 RGBA16F | raw | 1.000 | 1169 | 1247 | 2416 | |
| | drop | 0.750 | 1081 | 1145 | 2224 | -8 per cent |
| | auto, scene | 0.465 | 1357 | 1078 | 2435 | +1 per cent |

The packed path does not scale with the bytes the way the copy does. The all-zero image (only the stream and block headers cross,
3 per cent) still costs 63 + 48 us at 2560x1440: the scratch copy on each side, the dispatch and the headers. Beyond that the
encoder writes its blocks' words at about 19 GB/s instead of the copy engine's 55 (gradient: 2.9 MB of block words in about 140
us), because each block writes a short run of its own (a block of 64 texels codes to 50 to 150 bytes) and the bus is used in
partial lines; the decoder reads at about the bus rate plus a constant (in = about 120 us + 16 us per MB sent). Step 1 saves a
quarter of the bytes and spends the same on the scratch copies. A layout that writes long runs (fixed-size groups of blocks, each
group packed densely with a local prefix sum, as the ruling's "two-level layout") is the next thing to try; it is not built. An
encoder without shared-memory atomics (a tree reduction and whole words per thread) was tried and was 5 to 10 per cent slower.

**Frame rate, the handover alone** (`afr_gpuload --gpu-load 1 --content <mode>`, immediate, 300 frames; fps, medians of three):

| setup | size | content | off | raw | drop | auto | auto against off |
|---|---|---|---|---|---|---|---|
| same | 2560x1440 | gradient | 2445 | 2457 | 2237 | 3247 | +33 per cent |
| same | 2560x1440 | scene | 850 | 853 | 881 | 910 | +7 per cent |
| same | 2560x1440 | noise | 2551 | 2463 | 2268 | 2227 | -13 per cent |
| same | 3840x2160 | gradient | 1163 | 1163 | 1211 | 1587 | +36 per cent |
| same | 3840x2160 | scene | 373 | 373 | 379 | 400 | +7 per cent |
| same | 3840x2160 | noise | 1208 | 1195 | 1080 | 1086 | -10 per cent |
| pair | 2560x1440 | gradient | 426 | 426 | 313 | 237 | -44 per cent |
| pair | 2560x1440 | scene | 55.4 | 55.4 | 53.0 | 51.7 | -7 per cent |
| pair | 2560x1440 | noise | 633 | 633 | 440 | 417 | -34 per cent |
| pair | 3840x2160 | gradient | 190 | 189 | 144 | 110 | -42 per cent |
| pair | 3840x2160 | scene | 24.5 | 24.5 | 23.6 | 23.2 | -5 per cent |
| pair | 3840x2160 | noise | 281 | 279 | 195 | 201 | -28 per cent |

The scene is expensive to draw (five octaves per pixel), so its frames are GPU-bound and the transfer is a smaller part of them.
`raw` costs nothing against `off` (the timestamps). Ratios in these runs: gradient 0.256 (1440p) / 0.230 (2160p), scene 0.551,
noise 0.752 (auto on noise ends in step 1, which on one card at x16 loses 10 to 13 per cent against off).

**With history** (`afr_gamelike --gl-history on --gl-rt-layout attachment`, t-b one history, t-c plus three more images; fps,
medians of three; the dependency ratio counts only the images that pack, RGBA8):

| setup | size | case | off | raw | drop | auto | handover ratio | dep ratio |
|---|---|---|---|---|---|---|---|---|
| same | 2560x1440 | t-b | 622 | 616 | 620 | 842 | 0.746 | 0.088 |
| same | 2560x1440 | t-c | 350 | 347 | 346 | 403 | 0.746 | 0.680 |
| same | 3840x2160 | t-b | 326 | 323 | 323 | 463 | 0.744 | 0.087 |
| same | 3840x2160 | t-c | 173 | 173 | 173 | 205 | 0.744 | 0.680 |
| pair | 2560x1440 | t-b | 246 | 245 | 215 | 165 | 0.746 | 0.088 |
| pair | 2560x1440 | t-c | 147 | 145 | 136 | 115 | 0.746 | 0.680 |

afr_gamelike's history images are its own accumulation of a constant step and a quad: they pack to 9 per cent of their bytes,
far better than a game's history would; read these rows as an upper bound for packing history, and its frame as a near-noise
image (0.746: the coder hardly beats step 1). In t-c the depth (D32), motion (R16G16) and exposure (R32) images go raw
(`format`).

**The pair (the integrated GPU as B).** Everything B encodes runs on two compute units: B's producer leg of a 2560x1440 RGBA8
handover takes 2.7 ms packed (scene) and 2.0 ms in step 1, against 0.72 ms raw (bench; 3840x2160: 6.0 / 4.5 / 1.8 ms); the
header-only all-zero image takes 2.6 ms, so it is the shader, not the bus. A's decoder legs are as fast as on one card. Packing
on the pair is a loss in every cell (above). These pair rows were measured with the first build; at 3840x2160 that build turned
AFR off in `afr_gamelike` t-b auto and t-c drop and auto (B's 1024 MB test budget, `chaos_b_budget`), which is why the final
build does not pack under a budget on B (`why=budget`; rerun three times each: no degrade, fps as raw, t-b 118.8 to 119.7, t-c
66.9 to 67.4).

**Exactness.** Every device that brought B up passed the pack self-test (`result=ok cases=52 packed=52`: the RX 9070 XT on the
hostptr and the dmabuf rungs, the integrated GPU). exec=both with `WDB_AFR_VERIFY=1`, 1280x720, 120 frames, every content mode,
auto and drop: `verify_ok=60 verify_mismatch=0 verify_ok_tol=0` in all six runs per setup (bit-exact, also on the pair whose
tolerance is 2); owner ab, the same six cases: every B frame's `AFR_FRAME` pixels equal `AFR_EXPECT` (60 of 60 per run);
`afr_gamelike` t-c with `WDB_AFR_AUDIT=10`, auto and drop: 11 audits, 11 clean, in each of the four runs. These runs were made
with the first build (on the pair it packed; the final build differs only in not packing under a budget on B). The lavapipe bench (`scripts/test-afr-lavapipe.sh` step 25)
reruns steps 5, 7, 19, 20 and 22 with the knob: every pixel, verify, selection and audit check equal to off.

**The peer-to-peer probe** (the kit's `p2p_bench --gpu-a 0000:03:00.0 --gpu-b 0000:74:00.0 --modes abc`, once):
`P2P_VERDICT=unknown_placement`. Route a (B writes A's VRAM) 39.9 GB/s, route b (A reads B's memory) 44.9 GB/s, route c (the
system-memory bounce) 21.2 GB/s serial, 40.2 overlapped; per 2560x1440 RGBA8 frame on the GPU: a 0.365 ms, b 0.325 ms. The probe
could not tell where B's buffer lives: the integrated GPU's "VRAM" is system memory behind the CPU's own fabric (B's link
reports 16 GT/s x16 at 0000:00:08.1), and route b's 44.9 GB/s exceeds the 31.5 GB/s it measured as that link's ceiling, so the
copy did not cross a PCIe link at all. There is no card-to-card hop between these two devices to measure; on the pair a
single-hop read by A (0.33 ms) would replace B's copy-out (0.72 ms on the integrated GPU) and A's copy-in (0.28 ms), but it is
a dma-buf import, which ruling 50 found to make A wait for B's work (section 13). For two cards the kit's row 13 measures it.

**Two cards at x8 each (an estimate, not a measurement).** Each leg crosses its own card's link; at x8 a bus-bound leg takes
twice as long: raw 2560x1440 RGBA8 about 540 + 570 us. If the packed legs' data part doubles too and the fixed part stays, auto on
the scene image gives about 400 + 450 us (-23 per cent of the transfer), gradient about 340 + 300 (-42 per cent), step 1 about
480 + 530 (-9 per cent); if the encoder's short-run writes, which run at about 19 GB/s, below x8's 25, do not slow down, scene
gains about -38 per cent (233 + 446 us). The frame-rate effect follows only where the transfer is on the frame's critical path. How sure: the
proportionality at x16 is measured; the x8 behaviour of the encoder's writes and the two-card route are not, and the content of
real games is unknown, so the sign for scene-like content is likely positive and the size is uncertain by a factor of two. On
two equal cards the encoder runs on a full GPU, so the pair's loss does not carry over.
