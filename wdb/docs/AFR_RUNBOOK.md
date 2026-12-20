# Stage 2 runbook (AFR, one RX 9070 XT)

Goal: exercise AFR (`WDB_MODE=afr`, design in `AFR.md`) on the real RADV driver on this machine before the second card is
installed. On one card the same GPU is both A (what the application, the loader and the swapchain see) and B (the layer's private
device). The kit runs with `WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full`: A and B are two `VkDevice`s on the same card and B
really executes. That exercises the driver paths AFR depends on (proxy images, the `PRESENT_SRC_KHR` layout on a non-swapchain image,
the handover through host memory, the present of a frame B rendered). You need no compiler and no root. Everything ends up in one
directory, then one `.tar.gz`.

## 1. Automatic part (about 30-60 minutes; the steps added in Stage 2b take most of it)

    tar xzf wdb-<version>-x86_64.tar.gz
    cd wdb-<version>-x86_64
    ./run_stage2.sh

Close games first and stay logged in to the desktop: the AFR steps are windowed (they need a swapchain; without `DISPLAY` or
`WAYLAND_DISPLAY` they are SKIPPED with the reason). The script prints a run directory,
`~/wdb-logs/stage2-<host>-<YYYYmmdd-HHMMSS>/` (called `<rundir>` below), runs the steps below one after the other (each has a hard
time limit; a failure or timeout never stops the others), writes `<rundir>/summary.txt` and archives the directory. Wait for the final
"Run directory archived" line. A step's full output is in `<rundir>/step-<name>.log`. Ctrl-C stops the running step at once, records
`INTERRUPTED` in `summary.txt` and still archives what was collected.

Unpack the kit under your home directory, in a path without spaces (the optional Darktide line below points into the kit). GPU
mode and GPU A are detected exactly as in `run_stage1.sh` (`MIRROR_RUNBOOK.md`, "Choosing GPU A"): the discrete AMD GPUs are
counted from sysfs, an enabled iGPU never counts, and when more than one AMD display device is present every launch line carries
`WDB_GPU_A=<bdf of the discrete card>`. Options: `--single-gpu`, `--dual-gpu` force the mode; `--help`.

Every step sets `WDB_ENABLE=1 WDB_MODE=afr WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full AMD_VULKAN_ICD=RADV` and the `WDB_AFR_*`
knobs shown. The `wdb_smoke` runs log at `WDB_LOG_LEVEL=debug` (capped at 256 MiB; `AFR_STATS` and `AFR_OFF` lines continue past the
cap) so that the per-frame `AFR_FRAME` lines exist.

| Step | What it does | What it proves |
|---|---|---|
| `recon` | Stage 0 hardware/software inventory (`collect_recon.sh`) | Kernel, Mesa, firmware, PCIe facts for the diagnosis |
| `install` | `install.sh`, then checks the manifest and library | The layer is installed for this user |
| `vkcheck` | `vkcheck` with `WDB_MODE=afr`, `WDB_LOG_LEVEL=debug` | The layer loads in afr mode and `AFR_INIT state=on` (else the reason: `record_only`, `hetero`, `no_b`, `no_host_mirror`). `vkcheck/afr-lines.txt` holds `AFR_INIT`, `AFR_OFF`, `MIRROR_ICD`, `MIRROR_TOPOLOGY` |
| `smoke_afr_both` | windowed `wdb_smoke afr_clear,afr_draw,afr_inflight`, `WDB_AFR_EXEC=both WDB_AFR_VERIFY=1 WDB_AFR_PATTERN=ab`, 120 frames | The oracle run: both devices execute everything, frames alternate, every frame handed over from B is compared with A's own rendering of it (`AFR_VERIFY result=ok`, `verify_mismatch=0`). A failure here is a handover / proxy / layout problem, not a routing one |
| `smoke_afr_owner_ab` | the same scenarios, `WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab` | Real AFR routing on RADV: a render command buffer runs on its frame's owner only, B-owned frames are handed over. Checked on `frames_b > 0`, `handovers > 0`, `handover_fail=0` and, at DEBUG, `AFR_FRAME owner=b ... uniform=1` for the clear scenarios |
| `smoke_afr_owner_b` | `WDB_AFR_PATTERN=b` | Every frame rendered on B and handed over (the strictest handover test) |
| `smoke_afr_owner_a` | `WDB_AFR_PATTERN=a` | Every frame on A: AFR on, no handover (`handovers=0`); the routing table with an idle B |
| `smoke_afr_present_both` | windowed `wdb_smoke present,present_static`, `exec=both`, verify, `ab` | Plain present and a steady image (many identical frames) through the handover, verified |
| `smoke_afr_present_owner` | the same, `exec=owner`, `ab` | The same with real routing |
| `smoke_afr_fullsize_b` | windowed `wdb_smoke afr_fullsize` (afr_draw at 2560x1440, 300 frames; `--width` / `--height` change the size), `exec=owner`, pattern `b` | Handover measurement: every frame crosses from B to A. The summary's "Full-size handover" block gives the extent the swapchain really got (flagged `EXTENT MISMATCH` when it is not the size asked for), megabytes per frame, the handover p50 / p99 / max in milliseconds and megabytes per second |
| `smoke_afr_fullsize_ab` | the same, pattern `ab` | The same with every second frame handed over |
| `layer_knobs` | `vkcheck` at INFO, the layer's own `config: <KNOB>=<value> (<source>)` lines into `knobs.txt` | Which Stage 2b knobs the layer in this kit knows. A step that needs a knob the layer does not list is SKIPPED with that reason (never guessed from the version): `WDB_AFR_PRESENT_QUEUE`, `WDB_AFR_REPORT`, `WDB_AFR_LATENCY` come from lanes that finish later |
| `present_probe` | `bin/present_probe` without the layer (an xcb window through XWayland; 2-4 minutes, the window must stay in view), limit 480 s | The queue-family and concurrency verdict that decides ruling 22 (`wdb/docs/stage2b/background/present-probe.md`): does a family of its own present, and does it run while the graphics queue is busy. The summary prints the verdict, its reason and what it means. SKIPPED without `$DISPLAY` |
| `window_check` | `wdb_smoke afr_fullsize --width 2560 --height 1440` without the layer, 10 frames | Does the desktop give a 2560x1440 surface? `wdb_smoke` sets size hints on its window (the first real run got 2560x2 windows, so its handover times were those of a 20 KB frame); `SMOKE_EXTENT` says what was asked and obtained. FAILs with a loud banner when the surface is not the size asked for. Every step that prints a `SMOKE_EXTENT` mismatch repeats the banner |
| `smoke_afr_fullsize_b` / `_ab` | (above), now with `--width 2560 --height 1440` explicit | FAIL when the surface was not the requested size (the figures would be void) |
| `smoke_afr_deferred_d2` | `afr_deep,afr_recreate,afr_idle,afr_acquire,afr_late` under `exec=owner`, pattern `ab`, `WDB_AFR_DEPTH=2` | The deferred present (AFR.md section 12) on RADV. FAIL when the present thread did not start or stop with `records_left=0`, is `stuck`, a B submit watchdog tripped (`b_submit_watch_trips`) or the real present returned an error (`pt_present_errors`). `presents_stale` and `depth_overflow` are named, not failed |
| `smoke_afr_deferred_d0` | the same list at `WDB_AFR_DEPTH=0` | Stage 2a's blocking handover as the comparison: no present thread expected |
| `smoke_afr_xfer` | `afr_mixed,afr_layout` under `exec=owner` | The xfer variant (section 5.3): `xfer=on`, `xfer_bad=0`, `xfer_misuse=0` |
| `smoke_afr_tp_dmabuf` / `_hostptr` / `_memcpy` | each rung forced with `WDB_AFR_TRANSPORT=<rung>`: first `exec=both` with verification (`afr_clear,afr_draw,afr_inflight`), then `exec=owner` pattern `b` at 2560x1440 (`afr_fullsize`) | The transport ladder (section 13) rung by rung: the rung that ran (`transport=` in `AFR_STATS`) must be the one asked for, no channel failure, every handed-over frame verified, and megabytes per second per rung from the full-size run. The rung the device-creation self-test chooses is `xfer_select` (RADV: `dmabuf`) |
| `smoke_afr_pq_app` / `smoke_afr_pq_own` | `afr_draw,afr_inflight,afr_deep` under `exec=owner` with `WDB_AFR_PRESENT_QUEUE=app` and `=own` | The layer's own present queue (ruling 22) against the application's: present-thread and A-queue-mutex figures side by side. SKIPPED when the layer does not list `WDB_AFR_PRESENT_QUEUE`. Until the probe's verdict is in, the layer's `auto` behaves as `app`; this pair is where `own` is exercised |
| `smoke_mirror_iso` | `run_stage1.sh --step smoke_mirror_iso` (mirror, every scenario including `bda`, `WDB_TEST_ISOLATE=got`: device B in its own kernel VM; up to 40 minutes) | Single-card isolation (WP12, `docs/WP12_GOT_CORE.md`): `MIRROR_ISOLATE result=ok`, `topology=SameIso`, B executing |
| `smoke_afr_iso_both` / `smoke_afr_iso_owner` | `bda,afr_draw,afr_inflight` with `WDB_TEST_ISOLATE=got` and **no** `WDB_TEST_B_EXEC` (the layer decides, as for a game), `exec=both` with verification, then `exec=owner` | The answer to "can a D3D12 game run AFR on this one card": yes when every process isolated (`MIRROR_ISOLATE result=ok`, `SameIso`, `b_exec=full`) and AFR ran without handover failure or verification mismatch. The verdict is written to `iso-afr-both.verdict` / `iso-afr-owner.verdict` and printed plainly in `summary.txt` ("Single-card isolation of device B"); it selects the manual step (c) below |
| `vkcube_afr` | `vkcube --c 600`, `exec=owner`, `ab` | A real presenting application for 600 frames: its per-frame uniform upload, depth buffer and render pass through proxies and the handover. Skipped when vkcube (package `vulkan-tools`) or a display is missing |
| `dep_recon` | windowed `wdb_smoke dep_history`, 60 frames, `WDB_AFR_REPORT=1`, under `WDB_MODE=mirror` and under `exec=owner` pattern `ab` (`AFR.md` section 14) | The dependency recon on RADV: every `DEP_EXPECT` key equals the layer's `AFR_DEP` of the same frame (`dep_expect_check.py`; the scenario computes RADV's image sizes and memory types), `unresolved=0 dropped_ev=0`, the destroy-time classes (`dep_hist0` / `dep_acc` / `dep_partial` persistent, `dep_uav` uav, `dep_unknown` unknown, `dep_baked` cache). The measure-only run on a game (a D3D12 title with `WDB_MODE=mirror WDB_AFR_REPORT=1`, B record-only) is a manual step: its `AFR_DEP_TOTAL` / `AFR_DEP_TOP` and the "AFR dependency recon" section of `SUMMARY.md` are the go / no-go input, and `AFR_DEP_FEND` says whether the frame-end semaphore was found |
| `kernel` | `dmesg` (via `sudo -n` when it needs no password, else unprivileged when the kernel allows it) filtered for `amdgpu`, and `journalctl -k` since the start of the run | GPU resets, page faults, VM faults or ring timeouts during the steps |

**Warning (ruling 62):** the one-card isolation mode `WDB_TEST_ISOLATE=got` reset two machines on 2026-11-20 (the reference machine's RX 9070 XT at about 03:07 UTC, the owner's integrated Radeon 610M at 03:30:25 UTC). Run it only attended, on a machine whose owner agrees. The kit runs `smoke_mirror_iso`, `smoke_afr_iso_both` and `smoke_afr_iso_owner` only when started with `--with-isolation`; without it they are SKIPPED with that reason, which `tools/kit_report.py` treats as expected.

Scenarios not present in the kit's `wdb_smoke` (a kit built before the AFR scenarios) make their step SKIPPED with the missing names.
The bda scenario is never run: on one card A and B share one GPU address space, and B executing work that dereferences raw device
addresses would write into A's buffers (`MIRROR_RUNBOOK.md`, "Why `bda` is excluded").

### How each step is judged

From the layer logs (`<step dir>/layer-*.log`, one per process; `wdb_smoke` runs its scenarios in child processes), against the line
formats of `AFR.md` sections 4, 6.3 and 7. A step is `FAIL` when any of these holds:

- `wdb_smoke` exits non-zero or prints no `SMOKE_RESULT`, a scenario fails, or the step has no layer log;
- no `AFR_INIT` line (afr mode did not run), or any `AFR_INIT ... state=off` (the reason is printed: `record_only`, `hetero`, `no_b`, `no_host_mirror`), or
  any `AFR_OFF` line (AFR turned itself off during the run: `b_degraded`, `handover`, `usage`, `proxy`, `format`, `b_incomplete`, ...);
- any `MIRROR_B_DEGRADED` or `MIRROR_B_LOST`;
- `AFR_STATS frames=0` (no frame went through AFR);
- `handover_fail > 0`, or `verify_mismatch > 0` (an `AFR_VERIFY result=mismatch` line, ERROR level, with the first differing byte);
- the pattern contains `b` but `frames_b = 0` or `handovers = 0`; the pattern is `a` but `handovers > 0`;
- verification was requested (`exec=both`) but `verify_ok = 0`.

`AFR_FRAME` lines (DEBUG) are counted into the step note (`AFR_FRAME owner=b lines=<n> uniform=<m>`); the kit does not know the
scenarios' colours, so the pixel check against the scenario's expected colour is the lavapipe bench's job (`AFR.md` section 9). On
RADV the comparison with A's own rendering is `exec=both` + verify.

### summary.txt

A table of the steps (`ok`, `FAIL`, `TIMEOUT`, `SKIPPED` with the reason, `INTERRUPTED` after Ctrl-C), then "AFR outcomes on RADV" per
run, counts summed over the run's processes and percentiles from the worst process:

- `afr=on|off reason=<r>`: AFR's state at the end and why (from `AFR_INIT` / `AFR_OFF`), with `pattern`, `exec`, `handover`, `verify`
  as logged by `AFR_INIT`. **Read this first**: `afr=off` means everything below measured a mirror run;
- `frames`, `frames_a`, `frames_b`, `owner_forced_a` (frames the pattern gave to B that ran on A because B was unusable), `swapchains`;
- `handovers`, `handover_fail`, `verify_ok`, `verify_mismatch`;
- `handover_us p50 / p99 / max` (whole handover per image: B copy-out, wait, host copy, A copy-in) and the average wait for B and
  host copy times;
- `a_cbs_skipped`, `b_cbs_skipped`, `cbs_both`, `cbs_b_incomplete` (command buffers the routing left out of a device, ran on both, or B
  could not run);
- the first `AFR_OFF` lines and any `MIRROR_B_DEGRADED` / `MIRROR_B_LOST` line;
- the ICD path and build-id of the RADV `.so` B was brought up from, and the topology (`SameShared` on one card) and `b_exec`.

Then the `wdb_smoke` result lines with each failed or skipped scenario and its reason.

After the present probe and the full-size block, the Stage 2b blocks (each says "[not run]" or "(no output ...)" for a step that was
skipped):

- **Layer knob list**: which of `WDB_AFR_DEPTH`, `_TRANSPORT`, `_XFER`, `_PACE`, `_PRESENT_QUEUE`, `_REPORT`, `_LATENCY`, `WDB_TEST_ISOLATE` the layer lists.
- **Present probe**: `PRESENT_PROBE_VERDICT`, its reason and summary line, then `=> <what it means for ruling 22>`.
- **Window size check**: requested, window and surface extent; a loud `!!! WARNING: THE SURFACE DID NOT GIVE THE REQUESTED SIZE !!!` when they differ.
- **Full-size handover** (`afr_fullsize`, 2560x1440): extent, megabytes per frame (MB here is 2^20 bytes; `REPORT.md` uses 10^6),
  handover p50 / p99 / max in milliseconds (histogram bucket edges, so no speed is derived from them) and the transfer speed only
  from exact times: frame size over the median `AFR_FRAME total_us` (DEBUG lines) or the layer's `AFR_XFER_BENCH`; `speed: -` when the
  step logged neither. The full-size steps are timed and run at the default log level without verification (at debug the pixel scan
  and the verify compare run inside the handover); `smoke_afr_both` is their untimed verification.
- **Deferred present**, depth 2 against depth 0: `depth`, `pt`, presents deferred / inline / stage 2a / stale / blocked, `depth_overflow`;
  records queued (`depth_hist`: the FIFO size right after each deferred enqueue, 1 / 2 / 3 / 4 or more); late results (`late_results` and
  the `AFR_LATE_RESULT` lines by how they were delivered); present thread started / stopped / `records_left`; `pt_wait_b_us`,
  `release_lat_us`, `app_present_us`; `aq_wait_us` (the wait for an A queue's layer mutex: the application's calls and the present
  thread's real present); `b_submit_watch_trips`.
- **Transport rungs**: the self-test's choice, then per forced rung the rung that ran, verification counts, channels, failures, fallbacks and
  the full-size block (its full-size run is timed: default log level, no verify; the verify run is the untimed check).
- **xfer variant**: the `xfer_*` counters of `AFR_STATS`.
- **Pacer and latency lines** per run (`AFR_PACE`: mode, releases, held, late, hold and frame-interval percentiles, `alt_pm`; `AFR_LAT`:
  frames, kick-to-release and added time per owner; both worst-process for percentiles), then the `WDB_AFR_PRESENT_QUEUE` pair. A layer
  without a pacer or latency accounting prints "no lines".
- **Single-card isolation of device B**: the mirror isolation verdict, the two AFR verdicts and one plain sentence.

## 2. Optional: real games on one card

`run_stage2.sh` prints the launch lines (also saved as `<rundir>/NEXT_STEPS.txt`), each with its own log directory below the run
directory. Before a run start the GPU logger in a terminal (`<kit>/bin/gpu_log.sh <that run's directory>`) and stop it with Ctrl-C after
quitting the game. Steam > the game > Properties > General > Launch Options, one line. Run each game once without the layer first and
note its frame rate. For every run write into `<rundir>/notes.txt`: the game and the run name, the frame rate without the layer and with it
(Steam's in-game FPS counter is enough), any artefact (flicker, stale or ghosting textures, black frames, wrong lighting), any crash or hang
with the time. `WDB_GPU_A` is in the printed lines only when more than one AMD display device is present.

| Run | Game and settings | Directory | What it asks |
|---|---|---|---|
| 0 | Darktide (app 1361210), `WDB_MODE=afr`, no isolation | `d1-afr` | The original step: expected `AFR_INIT state=off reason=record_only`, the game on A as in mirror mode. A crash, a hang, a black screen or `afr=on` is the interesting result |
| (a1) | a **64-bit Direct3D 11** game, DX11 renderer, forced to **Proton 10.0-x** (Steam > Properties > Compatibility; not 11.0 or Experimental), `exec=both` `WDB_AFR_VERIFY=1` | `g1-dx11-both` | Ruling 26: DXVK up to 2.6 does not enable `bufferDeviceAddress`, so on one card the layer chooses `b_exec=full` by itself and AFR can run. Look for `MIRROR_TOPOLOGY ... app_bda=0 b_exec=full`, `AFR_INIT state=on`, `verify_ok > 0`, `verify_mismatch=0` |
| (a2) | the same game, `exec=owner` (only if (a1) verified clean) | `g1-dx11-owner` | Real alternate-frame rendering: `frames_b > 0`, `handovers = frames_b`, `handover_fail=0`, `a_cbs_skipped` / `b_cbs_skipped`; flicker is stale data, `WDB_AFR_PATTERN=b` for 30 seconds makes it obvious |
| (b) | Darktide, `WDB_MODE=mirror WDB_AFR_REPORT=1` (measure only; B records only because the game uses device addresses) | `g2-report` | The dependency report: `AFR_DEP_TOTAL` (`dropped_ev`, `unresolved` near 0), `AFR_DEP_TOP`. Printed only when the layer lists `WDB_AFR_REPORT` (else "SKIPPED: ... does not list ...") |
| (c) | Darktide, `WDB_MODE=afr exec=both WDB_AFR_VERIFY=1 WDB_TEST_ISOLATE=got`, no `WDB_TEST_B_EXEC` | `g3-d3d12-iso` | A D3D12 game through AFR on one card with B in its own VM. Printed as a launch line only when `smoke_afr_iso_both` said yes; with a no it prints "NOT RECOMMENDED" and the reason |

A game for (a) must be 64-bit (`file <game dir>/<Game>.exe` says `PE32+`; a 32-bit game never loads the 64-bit layer, then no `layer-*.log` has
`process filter: ACTIVE`), single player, and able to sit in a static scene; an older forward renderer without TAA, DLSS / FSR 2+ or motion
blur is best (`docs/stage2b/background/dxvk-on-wdb.md` section 7 has the full selection and what to look at). Replace `<Game>.exe` with the
executable's name as it appears in `ps` under Proton. Do **not** add `WDB_TEST_B_EXEC` to any game line: with B executing in one shared VM,
buffer-device-address work would write into A's buffers, and the point of (a) and (c) is what the layer decides itself. MangoHud is left off
(it crashes at exit on this machine; run 0 keeps it as before).

**Warning (ruling 62):** the one-card isolation mode `WDB_TEST_ISOLATE=got` reset two machines on 2026-11-20 (the reference machine's RX 9070 XT at about 03:07 UTC, the owner's integrated Radeon 610M at 03:30:25 UTC). Run it only attended, on a machine whose owner agrees. Run (c) is printed only by a kit started with `--with-isolation`; otherwise NEXT_STEPS.txt says `RUN (c): SKIPPED` with the reason.

Run 0's expected result (before isolation): Darktide (vkd3d-proton) uses buffer device addresses, so on one card, where A and B share one
GPU address space, the layer keeps B `record_only` (decision D2) and AFR, which needs B to execute (decision A10), switches itself off at
once. With `WDB_TEST_ISOLATE=got` (run (c)) B has its own VM and can execute.

## 3. Finish and what to send back

    ./run_stage2.sh --finish <rundir>

It copies a stray `~/steam-1361210.log`, lists the layer logs that belong to the game (`process filter: ACTIVE`), collects the kernel
log again, runs `log2summary.py` over every layer log when `python3` exists (`<rundir>/SUMMARY.md`), appends the game's AFR outcome
(state and reason, final `MIRROR_STATS`) to `summary.txt`, runs `kit_report.py` (shipped in the kit; `KIT_REPORT.md`) over the run
directory into `<rundir>/REPORT.md` (one verdict per step with its reason, the Stage 2b sections, the game directories as `manual:` rows;
it needs only `python3`), re-creates `~/wdb-logs/<dirname>.tar.gz` and prints "SEND THIS FILE BACK:
...". Send that one file, plus a line on what you saw if `notes.txt` does not say it. If you skip the Darktide step, `--finish` is
still worth running: it refreshes the kernel log and the archive.

## 4. Uninstall

Remove the launch option from Darktide (without `WDB_ENABLE=1` the layer does nothing anyway), then

    ./uninstall.sh

removes the layer library and its manifest. The logs in `~/wdb-logs/` are yours to delete.

## What a good run looks like

Reference: the first real Stage 2 run, on the RX 9070 XT machine, 2026-11-17 (kit `wdb 943407b`, RADV, Mesa 26.2.4,
Wayland; gpu_mode `single`, one discrete AMD GPU and the CPU's iGPU, which the layer never uses). Every step `ok`, exit 0,
a few seconds each. The lines to compare yours with (the `step` table of `summary.txt`):

```
vkcheck                  ok  AFR_INIT state=on reason=none;
smoke_afr_both           ok  SMOKE_RESULT pass=3 fail=0 skip=0;frames=360 frames_b=180 handovers=180 handover_fail=0 verify_ok=180 verify_mismatch=0 handover_us_p50=128 p99=749;AFR_FRAME owner=b lines=180 uniform=120;
smoke_afr_owner_ab       ok  SMOKE_RESULT pass=3 fail=0 skip=0;frames=360 frames_b=180 handovers=180 handover_fail=0 verify_ok=0 verify_mismatch=0 handover_us_p50=128 p99=914;AFR_FRAME owner=b lines=180 uniform=120;
smoke_afr_owner_b        ok  SMOKE_RESULT pass=3 fail=0 skip=0;frames=360 frames_b=360 handovers=360 handover_fail=0 ...
smoke_afr_owner_a        ok  SMOKE_RESULT pass=3 fail=0 skip=0;frames=360 frames_b=0 handovers=0 handover_fail=0 ...
smoke_afr_present_both   ok  SMOKE_RESULT pass=2 fail=0 skip=0;frames=240 frames_b=120 handovers=120 handover_fail=0 verify_ok=120 verify_mismatch=0 handover_us_p50=256 p99=964;
smoke_afr_present_owner  ok  SMOKE_RESULT pass=2 fail=0 skip=0;frames=240 frames_b=120 handovers=120 handover_fail=0 ...
vkcube_afr               ok  frames=600 frames_b=300 handovers=300 handover_fail=0 verify_ok=0 verify_mismatch=0 handover_us_p50=256 p99=1024;
```

In the "AFR outcomes on RADV" block, the first line of each run begins `afr=on reason=-`, followed by the
pattern and exec of the step (`pattern=ab`, `b` or `a`; `exec=both` or `owner`), `handover=host`, and `verify=1` only for
`exec=both` (`verify=0` for `exec=owner` and for `vkcheck`), with `topology=SameShared b_exec=full` at the end. What makes it good:

- `afr=on reason=-` everywhere, `owner_forced_a=0`, no `MIRROR_B_DEGRADED`.
- `frames_b` is half of `frames` for pattern `ab` (all of it for `b`, none for `a`), and `handovers` equals `frames_b`, with
  `handover_fail=0`: every frame owned by B reached A's swapchain image.
- In the `exec=both` runs `verify_ok` equals `handovers` and `verify_mismatch=0`: each handed-over image was bit-identical to
  A's own rendering of the same frame. In the `exec=owner` runs verification is off (`verify_ok=0`), and
  in the `afr_*` scenario runs `a_cbs_skipped` / `b_cbs_skipped` are non-zero (60 and 60 for pattern `ab`,
  0 and 120 for `a`), which shows the routing really left work out; the `present` scenarios showed 0 in the reference run.
- Handover time on this machine: `handover_us` p50 128-256 us, p99 under about 1.1 ms, with the test windows (see below).
  `vkcube_afr` shows `copy_us_avg=48` and `wait_us_avg=124`.
- `wdb_smoke` results: `fail=0 skip=0` for every AFR scenario.

Not a defect, expected on this machine: the `kernel` step says `dmesg: not permitted (dmesg_restrict and no passwordless
sudo)` and counts zero amdgpu lines; it is `ok`.

**Known limit of this reference.** The `wdb_smoke` scenarios created their swapchain at `2560x2` (the test window is two
pixels high; `swapchain: 2560x2 format=44 images=4 surface=xcb` in `stdout.txt`), so their handover times are the
cost of copying about 20 KB per frame. `vkcube_afr` ran at 500x500 in a 10-bit format (`staging_bytes=1000000`, 1 MB per
frame; p50 256 us, p99 1024 us, `copy_us_avg=48`, `wait_us_avg=124`). Neither is a prediction for a game: the cost at
2560x1440 (about 14.7 MB) or 4K is not yet measured, and is the first thing a run with a real-size window should add.

## How the kit itself is tested

`scripts/test-kit-stage2.sh` (Docker, a Debian container, about a minute): the real `run_stage2.sh`, `run_stage1.sh --step`, `run_stage3.sh
--rehearse` and `kit_afr_steps.sh` over a fake sysfs tree and stand-in `vkcheck`, `wdb_smoke`, `present_probe` and `xfer_probe` that write the
log lines the layer would, steered by `FAKE_*` variables: all good; a layer without `WDB_AFR_REPORT` and `WDB_AFR_PRESENT_QUEUE`; a
2560x2 surface; isolation falling back; a transport that runs on another rung than the forced one. It checks which steps run, skip or
fail and why, the summary blocks, the printed manual steps, `--finish` and `REPORT.md` in the archive, and that `kit_report.py` reads the
result. `scripts/test-kit-gpus.sh` and `scripts/test-kit-twocard.sh` test the GPU detection. None of it measures anything real.

## What one card can and cannot prove

Can prove (on the real RADV driver, with real hardware):

- the proxy images, their memory and the `PRESENT_SRC_KHR` layout on a non-swapchain image on B are accepted and render correctly
  (`exec=both` + verify: the handed-over image equals A's own rendering of the same frame);
- the handover path on RADV: B copy-out, bounded wait, host copy through mapped staging buffers (coherent or not), A copy-in, present
  of a frame that B rendered; the swapchain usage additions (`TRANSFER_DST`, `TRANSFER_SRC` under verify) are accepted;
- routing at submit with a real second device: a render command buffer runs on one device only, every semaphore and fence reaches both,
  patterns `ab`, `b` and `a`, a command buffer reused across frames, two frames in flight;
- the cost of the handover as such (`handover_us`): it is a lower bound for the host-memory transport on this machine, because on one
  card there is no PCIe hop between two GPUs and the copy engines are shared;
- that AFR switches itself off cleanly (`AFR_OFF`) and A carries on, and that `record_only` titles are not disturbed.

Cannot prove:

- **Any speed-up.** A and B are one GPU: two devices doing alternate frames' work on the same shader engines and memory is not faster
  than one, and the handover adds a copy. `fps` here says nothing about two cards.
- (Since Stage 2b the kit also runs the one-card isolation steps: whether a D3D12 game can run AFR on this card is the "Single-card
  isolation of device B" answer in `summary.txt`, not an open question.)
- Anything cross-card: dma-buf / P2P between two GPUs, the host-memory transport over PCIe between two cards, per-card device loss,
  ReBAR differences between cards, two-card frame pacing.
- B rendering a game's work without isolation: Darktide and every title that uses buffer device addresses run with `b_exec=record_only`
  on one card, so AFR reports `AFR_OFF reason=record_only` for them (run 0) unless `WDB_TEST_ISOLATE=got` gives B its own VM (run (c)).
  The automatic steps measure no real game; the manual runs (a) to (c) are where a game's frame rate and artefacts are written down.
- Inter-frame GPU state (temporal anti-aliasing history, cached shadow maps, GPU simulation; `AFR.md` known limits): the scenarios
  have none, so a pass says nothing about artefacts in games; `exec=both` is always exact.
- Behaviour with a different B: chaos mode (the iGPU as B) only reports differences and B does not execute.

## The deferred present (Stage 2b) on one card

Under `exec=owner` the kit's AFR steps now run the deferred present (`WDB_AFR_DEPTH=2` by default, `AFR.md` section 12); set
`WDB_AFR_DEPTH=0` to get Stage 2a's blocking handover back for a comparison. In each afr log check: `AFR_PRESENT_THREAD
state=started` and `state=stopped records_left=0`; `AFR_SWAPCHAIN ... depth=2` (a smaller depth with `depth_reason=caps_max` is
a finding about the surface, not a failure); in `AFR_STATS`: `presents_stale=0 depth_overflow=0 b_submit_watch_trips=0
handover_fail=0`, `app_present_us_p99` (the application's present) far below the depth-0 run's `handover_us_p50`,
`release_lat_us_p50`, and `aq_wait_app_us_p99` / `aq_wait_pt_us_p99` (the cost of making the real present under the queue's
mutex). Never run the `WDB_TEST_B_STALL` steps on the card: a host-event wait on the GPU trips amdgpu's job timeout and resets
the card the desktop runs on.

## Troubleshooting

- Every AFR step `FAIL` with `AFR_INIT state=off reason=record_only`: B did not come up as an executing device. Check
  `vkcheck/afr-lines.txt` and `MIRROR_TOPOLOGY` (`b_exec`); the kit sets `WDB_TEST_B_EXEC=full`, so a `record_only` here means the layer
  refused to execute B (for example a `MIRROR_FALLBACK` reason in the same file).
- A step `FAIL` with `AFR_OFF reason=usage` / `proxy` / `format`: the swapchain could not get the extra usage or the proxy images could
  not be created on this driver; the `AFR_SWAPCHAIN` line and the step log have the details. That is a finding to send back.
- `AFR_OFF reason=handover` or `MIRROR_B_DEGRADED`: B or the handover did not finish within `WDB_WAIT_LIMIT_MS`; look in
  `kernel/` for a GPU reset or VM fault at the same time.
- `verify_mismatch > 0`: the first differing byte offset is in the `AFR_VERIFY` line (`first_diff`); with the step's `layer-*.log` this
  is the evidence to send back.
- The windowed steps and `vkcube_afr` SKIPPED: run the script from a terminal inside the desktop session (it needs `DISPLAY` or
  `WAYLAND_DISPLAY`).
- A step SKIPPED with "no scenario": the kit's `wdb_smoke` predates the AFR scenarios; use a newer kit.
- The `kernel` step says `dmesg: not permitted`: the kernel restricts dmesg to root and sudo wants a password; nothing to do,
  `journalctl -k` usually still works for members of the `wheel`/`adm`/`systemd-journal` groups.
- A step SKIPPED with "this layer does not list WDB_AFR_...": the layer in this kit predates that knob (`knobs.txt` is the list it printed);
  that is the intended skip, not a fault. "cannot read the layer's knob list" means `bin/vkcheck` is missing or the layer printed no `config:` lines.
- `window_check` FAIL with the banner "THE SURFACE DID NOT GIVE THE REQUESTED SIZE": the desktop resized the test window (a tiling or
  Wayland-via-XWayland window manager ignoring the size hints). The full-size steps then FAIL too and their megabytes per second are void;
  try a floating window rule for `wdb_smoke`, or another session type, and run the kit again.
- `smoke_afr_tp_<rung>` FAIL with "WDB_AFR_TRANSPORT=<rung> but the transport ran on '<other>'": the ladder demoted (see `AFR_XFER_FALLBACK` in
  the step's logs) or the cap did not take effect; that is the finding to send back.
- `smoke_mirror_iso` takes up to 40 minutes (four runs of every scenario); its own step limit is 2400 s. Ctrl-C stops it like any step.

## Tuning: one command, a recommended configuration

With the layer installed (`./install.sh`) and two cards in the machine, from the kit directory:

    ./run_tune.sh                  # about 15 minutes; writes tune-<host>/TUNE.md
    ./run_tune.sh --out DIR        # resume an interrupted run (finished runs are kept)
    ./run_tune.sh --budget-min 5   # a shorter budget: what does not fit is listed under "Not measured"

It detects the cards the way the kit does (`kit_gpus.sh`): one discrete card is a **same-device rehearsal** (speed-ups mean
nothing, TUNE.md says so), two matching cards are the real thing, anything else needs `--mismatched` (chaos mode: only
cadence and correctness mean anything). It calibrates `wdb_smoke afr_gpuload` to about 60, 120 and 200 fps without the layer
(plus `afr_gamelike` when the kit's wdb_smoke has it), at the display's resolution, then runs: the baseline without the layer,
mirror, AFR (exec=owner, pattern ab), and one knob at a time around it (`WDB_AFR_DEPTH`, `WDB_AFR_PACE`, `WDB_AFR_PACE_POLICY`,
`WDB_AFR_TRANSPORT`, `WDB_AFR_PRESENT_QUEUE`, `WDB_AFR_LATENCY`; a knob the layer's `config:` lines do not list is skipped), each
three times (more when the reps disagree by over 10%), then the combination of the winners. `tune_report.py` scores it: ACCEPTABLE
when nothing failed and the cadence unevenness is under 150 per mille; the best mean speed-up wins, ties (2%) go to the lower
frame age. TUNE.md ends with the environment line and the `meat3-baconator set ...` command. `--lock FILE` takes `flock FILE`
around each run on a shared machine.
