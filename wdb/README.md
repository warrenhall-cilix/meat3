# Wendys Double Baconator (WDB)

`VK_LAYER_WDB_afr` is an implicit Vulkan layer (`libVkLayer_wdb_afr.so`) for Linux x86_64 that
is built for two identical GPUs (RADV, 2x RX 9070 XT). It has three modes, chosen with `WDB_MODE`:

- `recon` (Stage 0, the default): passes calls through and records what a game does.
- `mirror` (Stage 1): a second device B, created inside the layer, mirrors every call the application makes on
  device A, including every object, host-visible upload and command buffer. No frame is split; this is the base AFR builds on.
- `afr` (Stage 2): mirror plus an ownership policy. Frames alternate between A and B; a frame rendered on B
  is copied into A's swapchain image, so the application, the swapchain and the present stay on A. The design and
  build spec is `docs/AFR.md`. Stage 2a is built and has run on a real RX 9070 XT with two devices on the one card
  (`WDB_TEST_SAME_DEVICE=1`; the Stage 2 kit `run_stage2.sh`), and the Stage 2b parts have run the same way on an RTX 5080; it is not yet usable on a game (see Status).

## Status (2026-11-18)

| Stage | State | Evidence |
|---|---|---|
| 0, `recon` | implemented | lavapipe; the real-game recon logs are still pending |
| 1, `mirror` | implemented; run on one real RX 9070 XT and on one RTX 5080 | `docs/DESIGN.md`, dated entry 2026-11-17 "2026-11-17, real-hardware results"; `docs/MIRROR_RUNBOOK.md`, "What a good run looks like" |
| 2a, `afr`, blocking host handover | implemented; run on one real RX 9070 XT (two devices on the one card) | same entry; `docs/AFR_RUNBOOK.md`, "What a good run looks like" |
| 2b | built and integrated except dependency sync (P6) and the frame-start gate's token site (P8): deferred present, transfer-only variant, transport, pacer, latency accounting, results from the owning device, cached-memory sync, dependency recon, own present queue. Software, and one RTX 5080 acting as both devices (kit `5edcdf6`); not on RADV, not on two cards | `docs/STATUS.md`, `docs/stage2b/` (`ARCH.md`, `DECISIONS.md` rulings 1-31, package specs) |

Nothing here has run on two cards, no game has run with AFR on, and no speed-up has been measured. `docs/STATUS.md` has
the table: each capability against software, the RX 9070 XT, the RTX 5080, two cards and a real game, with what each cell
rests on, and the known limits. When the second card is in: `docs/TWO_CARD_DAY.md` (what to run, in order, and what each step
should print), then `docs/TWOCARD_RUNBOOK.md` for the details.

The layer is enabled only when `WDB_ENABLE=1` is set, and disabled by `WDB_DISABLE=1`. It must
load inside the Steam Linux Runtime (pressure-vessel, sniper), so it links libstdc++/libgcc
statically, exports only the three loader entry points and depends on glibc alone. The shipped tools
follow the same rule and `dlopen` libvulkan.

## Build (dev host, needs Docker)

    scripts/build-sniper.sh

Builds a release inside the Steam Runtime sniper SDK (linux/amd64), runs `scripts/check-abi.sh` over
the layer (exports, no self-relocations, NEEDED libraries, glibc ceiling 2.31) and over every shipped
tool, and writes `dist/wdb-<version>-x86_64.tar.gz`.

Smoke test on an arm64 host under lavapipe (builds the tools too, runs `vkcheck` with the layer):

    scripts/build-arm64-test.sh

vkd3d-proton under the layer (no layer, recon, mirror, mirror strict, afr; one lavapipe device, B record-only): builds
vkd3d-proton v3.1 natively from its public source and runs its gears / triangle demos and a selection of its D3D12 tests,
about 7 minutes (findings: `docs/stage2b/background/vkd3d-on-wdb.md`):

    scripts/test-vkd3d-lavapipe.sh

Summarise recon logs on the dev host (Python 3, stdlib only; tests: `python3 -m unittest tests/tools/test_log2summary.py`):

    tools/log2summary.py ~/wdb-logs/stage0-*/ -o summary.md

## Stage 0 on the target machine (no toolchain needed)

    tar xzf wdb-<version>-x86_64.tar.gz
    cd wdb-<version>-x86_64
    ./run_stage0.sh

`run_stage0.sh` needs no root. It installs the layer, runs the checks and probes (each step has a timeout
and fails independently), writes everything to `~/wdb-logs/stage0-<host>-<time>/` with a `summary.txt`
and archives that directory. Then follow the printed manual steps (also in `RECON_RUNBOOK.md`): play Darktide
with the launch options below, and finish with

    ./run_stage0.sh --finish ~/wdb-logs/stage0-<host>-<time>

which prints the single `.tar.gz` to send back.

GPU modes: `run_stage0.sh` counts the AMD display GPUs in sysfs and records the mode in `summary.txt`. With one GPU
(single mode) bda_probe and p2p_bench are SKIPPED (they need a second GPU) and hostshare runs as `hostshare_same` with
`--same-device`, which validates the dma-buf export/import mechanics only, not cross-card sharing; re-run after
installing the second card. With no AMD GPU only the inventory, install and uffd steps run. `--single-gpu` and
`--dual-gpu` force a mode. The Darktide runs are unchanged.

Kit contents: `lib/libVkLayer_wdb_afr.so`, `VkLayer_wdb_afr.json.in`, `install.sh`, `uninstall.sh`, `run_stage0.sh`,
`run_stage1.sh`, `run_stage2.sh`, `collect_recon.sh`,
`bin/{vkcheck,p2p_bench,bda_probe,hostshare,present_probe,uffd_probe,xfer_probe,xreplay_probe,wdb_smoke,icd_bringup,mem_shadow,gpu_log.sh,MangoHud-wdb.conf}`, `log2summary.py`,
`RECON_RUNBOOK.md`, `MIRROR_RUNBOOK.md`, `AFR_RUNBOOK.md`, `AFR.md`, `README.md`, `VERSION`, `LICENSE`, `NOTICE`.

## Stage 1 on the target machine (one RX 9070 XT)

    ./run_stage1.sh

Same conventions as Stage 0 (no root, every step timed and independent, `~/wdb-logs/stage1-<host>-<time>/` with a
`summary.txt`, archived at the end). It runs mirror mode on one card (`WDB_TEST_SAME_DEVICE=1`): vkcheck on the host and
inside pressure-vessel, `icd_bringup`, a RADV `wdb_smoke` pass (no layer, recon, mirror, mirror with B executing; windowed
too when a display is set), vkcube in mirror, and the amdgpu kernel log. `summary.txt` lists the RADV-sensitive outcomes
(ICD path and build-id, topology, `vm_isolated`, `bda_replay_b`, host rung, dirty backend, B bring-up). Then follow the
printed Darktide steps (M0 budget check without mirror, M1 mirror, optional M2; `MIRROR_RUNBOOK.md`) and finish with
`./run_stage1.sh --finish <rundir>`.

**Warning (ruling 62):** the one-card isolation mode `WDB_TEST_ISOLATE=got` reset two machines on 2026-11-20 (the reference machine's RX 9070 XT at about 03:07 UTC, the owner's integrated Radeon 610M at 03:30:25 UTC). Run it only attended, on a machine whose owner agrees. `run_stage1.sh` and `run_stage2.sh` run its steps only with `--with-isolation`.

Single-card VM isolation (`WDB_TEST_ISOLATE=got`, WP12) is implemented: for the duration of B's `vkCreateDevice` RADV's GOT
slot for `amdgpu_device_initialize` is pointed at a hook that gives B its own kernel VM, so a game that uses buffer device
addresses (Darktide) can run with B executing on one card. It is tested against test libraries only, on Linux arm64 and on
x86_64 under emulation (where its mprotect-failure paths could not be injected);
the step `smoke_mirror_iso` is its first test on RADV and must show `MIRROR_ISOLATE result=ok` and `topology=SameIso` in every
iso run (`isolation=ok` in the summary's "VM isolation" block; a separate `activity` verdict says whether the shadow path
was exercised). Until it has, treat isolation as unproven (`docs/WP12_GOT_CORE.md`).

## Stage 2 on the target machine (one RX 9070 XT)

    ./run_stage2.sh

Same conventions as Stage 1 (no root, every step timed and independent, `~/wdb-logs/stage2-<host>-<time>/` with a
`summary.txt`, archived at the end). It runs AFR on one card with `WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full` (A and B are two
`VkDevice`s on the same GPU, B really executes): vkcheck, windowed `wdb_smoke` `afr_clear` / `afr_draw` / `afr_inflight` with
`WDB_AFR_EXEC=both WDB_AFR_VERIFY=1` and with `WDB_AFR_EXEC=owner` (patterns `ab`, `b`, `a`), `present` / `present_static`, vkcube
for 600 frames and the amdgpu kernel log. `summary.txt` lists the AFR outcomes (state and reason, handovers, `handover_fail`,
`verify_mismatch`, `handover_us` p50/p99, any `MIRROR_B_DEGRADED`). What one card can and cannot prove is in `AFR_RUNBOOK.md`.
Games that use buffer device addresses (vkd3d-proton titles such as Darktide) run with `b_exec=record_only` on one card, so
AFR reports `AFR_OFF reason=record_only` for them until the second card is installed.

The stage scripts exit 1 when a step FAILed, TIMED OUT or CRASHED (the console says which) and 0 otherwise (a SKIPPED step is not a
failure), as `run_chaos.sh` does.

The desktop: on the 2026-11-18 test machine (KDE on Wayland) window presentation occasionally stalls for a minute, with or without the
layer (Wine programs and vkcube without it stalled too). A single `TIMEOUT` step of a windowed program (vkcube, a `--windowed`
`wdb_smoke` step, a Direct3D row) is re-run alone, and compared with a run without the layer in the same minutes, before it is believed.

Install by hand: `./install.sh` copies the library to `~/.local/lib/wdb/` and writes the manifest to
`~/.local/share/vulkan/implicit_layer.d/VkLayer_wdb_afr.json`. Remove with `./uninstall.sh`.

## Steam launch options

Stage 0, baseline recon run (Darktide is Steam app 1361210; one line, `<rundir>` as printed by `run_stage0.sh`):

    WDB_ENABLE=1 WDB_GPU_A=<bdf> WDB_MODE=recon WDB_PROCESS=Darktide.exe WDB_LOG_DIR=<rundir> AMD_VULKAN_ICD=RADV MANGOHUD=1 MANGOHUD_CONFIGFILE=<kit>/bin/MangoHud-wdb.conf MANGOHUD_CONFIG=read_cfg,output_folder=<rundir>,log_duration=180,autostart_log=1 PROTON_LOG=1 PROTON_LOG_DIR=<rundir> VKD3D_DEBUG=warn VK_LOADER_DEBUG=layer %command%

`WDB_GPU_A=<bdf>` names GPU A by PCI address and is needed only when more than one AMD display device is present (for
example the CPU's iGPU next to the RX 9070 XT, where `boot_vga` may be the iGPU). Find it with `lspci -nn -d 1002:` (the
`VGA compatible controller` of the card with the 16 GB, e.g. `0000:03:00.0`); the kits detect it and print it filled in
(`docs/MIRROR_RUNBOOK.md`, "Choosing GPU A"). On a machine with a single AMD GPU leave it out.

`<kit>` is the absolute path of the unpacked kit (`run_stage0.sh` prints it filled in). `MangoHud-wdb.conf` is the
two-GPU overlay (`gpu_list=0,1`, per-GPU stats, frame timing). MangoHud ignores its config file when `MANGOHUD_CONFIG`
is set unless `read_cfg` is the first `MANGOHUD_CONFIG` parameter; with `read_cfg` the file is loaded first and the
`MANGOHUD_CONFIG` keys then override it. Logging toggle: Shift_L+F2. Per-GPU logging is covered by `bin/gpu_log.sh`.

Stage 2 (AFR) with two cards installed (not usable on one: there B only records and AFR reports `AFR_OFF reason=record_only`;
`docs/AFR.md`, `docs/AFR_RUNBOOK.md`):

    WDB_ENABLE=1 WDB_GPU_A=<bdf> WDB_MODE=afr AMD_VULKAN_ICD=RADV MANGOHUD=1 %command%

With the defaults each card renders every other frame (`WDB_AFR_EXEC=owner`) and **cross-frame images are synchronised**
(`WDB_AFR_DEPSYNC=auto`, the default since DECISIONS ruling 54): the layer finds the images a frame reads from an earlier
frame (temporal anti-aliasing and upscaler history, exposure, motion vectors) and copies them to the card that renders the
next frame, inside the game's present call. The picture is right; the copies cost frame rate (on the RX 9070 XT + integrated
GPU pair about 1.5 ms per 2560x1440 image and change of card, `docs/AFR.md` 17.8). Since DECISIONS ruling 56 an image the layer
can prove is cleared or fully overwritten before any read in every frame is not copied; an image that rests between frames in
a layout a shader could read from is copied although nothing may read it (the game-like test workload at 2560x1440 loses 54 to
68 per cent of its frame rate that way, 3 to 57 per cent when only the images a later frame reads are copied; `docs/AFR.md`
17.9). The layer log's `AFR_DEP_SYNC_TOTAL` says what was copied, what the proof left out (`proof_left=`) and how long it took. Add `WDB_AFR_DEPSYNC=off` only for a game that keeps no such history (or one with a
complete `WDB_AFR_PROFILE`): it is then faster, but a game that does read a history image shows wrong pixels on every other
frame (ghosting, flicker of moving edges). Under `WDB_AFR_EXEC=both`, in mirror mode and without a second card the default
does nothing.

## Environment knobs

All knobs are prefixed `WDB_`; the table is the known-knob table in `src/common/config.cpp`.
The environment wins over a `WDB_CONFIG` key=value file. Unknown `WDB_*` names are logged as warnings.

| Variable | Default | Meaning |
|---|---|---|
| `WDB_ENABLE` | unset | 1 loads the layer (loader manifest enable_environment) |
| `WDB_DISABLE` | unset | 1 prevents the layer loading (loader manifest disable_environment) |
| `WDB_MODE` | `recon` | operating mode: recon \| mirror \| afr |
| `WDB_PROCESS` | unset | comma list of process names the layer is active in (empty = all) |
| `WDB_GPU_A` | unset | PCI address of GPU A, e.g. 0000:03:00.0 (default: the only discrete GPU the application sees; several: the boot_vga one, else the lowest address; none: the boot_vga device) |
| `WDB_GPU_B` | unset | PCI address of GPU B (under `WDB_TEST_CHAOS=1` it may be on another driver: every ICD is searched) |
| `WDB_HIDE` | unset | comma list of items to hide from the application (a feature struct two aliases share, such as robustness2's, stays while the device offers an alias not in the list: name both) |
| `WDB_PROBE` | unset | comma list of probes to run |
| `WDB_VERIFY` | `0` | mirror: 1 compares device B's results with A's when work is observed complete (VERIFY_OK / VERIFY_MISMATCH; boolean) |
| `WDB_TEST_SAME_DEVICE` | `0` | 1 uses one physical device as both A and B (testing) |
| `WDB_RECON` | `0` | mirror: 1 adds the recon logging overlay on top of mirror (boolean) |
| `WDB_TEST_ISOLATE` | `none` | testing: how device B's driver is isolated: none \| got (bypass libdrm_amdgpu device dedup for B's `vkCreateDevice` so B gets its own VM; one-card RADV only, falls back to `record_only` on any failure; the GOT core is implemented, first RADV run pending: `docs/WP12_GOT_CORE.md`) \| dlmopen (not implemented) |
| `WDB_TEST_CHAOS` | `0` | testing: 1 makes a physical device that is not identical to A device B (`WDB_GPU_B`, possibly on another driver; else the only other device on A's ICD) and B executes: the application sees what both support (extensions, features, limits, formats), memory types and queue families are mapped, and any B failure degrades B (`MIRROR_CHAOS*` lines, `docs/CHAOS_EXEC.md`). An application that enables `bufferDeviceAddress` gets a record-only B unless the pair replays addresses (same driver). Needs a discrete A or an explicit `WDB_GPU_A`; conflicts with `WDB_TEST_SAME_DEVICE`; `docs/DESIGN.md` "Chaos mode" (boolean) |
| `WDB_TEST_CHAOS_B_MAX_MB` | `256` | testing, chaos only: the most the layer allocates on device B, in MiB (1..65536); past it B degrades (`reason=chaos_b_budget`) before the driver is asked |
| `WDB_TEST_DEFER_SIGNAL` | `on` | testing: on \| off. on (ruling 47): Wine's thread-ending SIGQUIT is deferred while a thread is inside a layer call and re-raised when it leaves the layer (`SIG_DEFER` lines, DESIGN.md "Deferred thread exit"); off installs nothing (a SIGQUIT inside the layer then runs the application's handler at once: the comparison runs) |
| `WDB_TEST_B_EXEC` | `auto` | testing: how device B executes work: auto \| full \| record_only |
| `WDB_MIRROR_STRICT` | `0` | mirror: 1 fails instead of degrading on a mirror setup problem (boolean) |
| `WDB_WAIT_LIMIT_MS` | `20000` | mirror: longest wait on device B before it is declared failed, in ms |
| `WDB_B_LAG_MS` | `3000` | mirror: how far device B may lag device A before it counts as lagging, in ms |
| `WDB_B_FAIL` | `degrade` | mirror: when device B fails: degrade (continue on A) \| lost (report VK_ERROR_DEVICE_LOST) |
| `WDB_AFR_PATTERN` | `ab` | afr: which device renders each frame, a string of a\|b repeated: ab (alternate) \| a (every frame on A) \| b (every frame on B, handed over) \| e.g. aab (B every third frame); 1-32 characters |
| `WDB_AFR_BACKEND` | `devices` | afr: which AFR backend (ruling 75 Q2; `dist/reports-2616904/twocard/pairmode/PAIR-MODE-DESIGN.md` 2.1, `M1-NOTES.md`): devices (the two-device mode: device B brought up and mirrored, unchanged) \| pair (pair mode on the patched pair driver, where one VkDevice spans two identical cards and lists `VK_WDB_pair`: no device B is brought up, the layer tags every submit and present with its card; a device that is not a healthy pair, or with `RADV_PAIR_TARGET` set, gets one `PAIR_INIT state=off reason=...` line and every submit and present tagged card A; any fallback or refusal the driver reports later is fatal: `PAIR_FATAL`, the application then gets `VK_ERROR_DEVICE_LOST`) \| auto (pair when a physical device lists `VK_WDB_pair`, else devices). Milestone 1 stage 1: tags and splits only, no twins and no dependency copies yet |
| `WDB_TEST_PAIR_OFF_AT` | `0` | testing, `WDB_AFR_BACKEND=pair`: stop pair mode at the present of this frame (`PAIR_FATAL reason=test`: fatal unless DRY, ruling 81d); 0 = never |
| `WDB_TEST_PAIR_THROW_AT` | `0` | testing, `WDB_AFR_BACKEND=pair`: the submit path throws at this submit (`PAIR_FATAL reason=exception`, every batch tagged card A) |
| `WDB_TEST_PAIR_THROW_INSTANCE` | `0` | testing, `WDB_AFR_BACKEND=pair\|auto`: the pair decision at `vkCreateInstance` throws (the instance is a pass-through) |
| `WDB_PAIR_DRY` | `0` | `WDB_AFR_BACKEND=pair`: card B executes nothing; everything placed, planned, twinned and counted as in a real run. 1 = the driver gets each application batch as it is, tagged card A; 2 = the plan with the shadow rewrite active (waits on both lanes' values), every batch tagged card A (docs/PAIR_LOG_FORMAT.md) |
| `WDB_PAIR_CONFLICT` | `all` when the pattern gives frames to both cards, else `both` | `WDB_AFR_BACKEND=pair` (rulings 81c, G1): `all` = every buffer-writing command buffer with a host-visible side effect (a conflict) runs on both cards (its stores, readbacks, queries, timestamps written twice, last writer wins) except one with events (owner only, `cf_event_kept`); `both` = only one whose only side effect is a readback runs on both cards; `owner` = every conflict on the frame's owner (counted); `owner_big` / `owner_small` (round 3) = as `all` but a big (resp. small) conflict on its owner only |
| `WDB_PAIR_SPLIT_WAIT` | `other` | `WDB_AFR_BACKEND=pair`, shadow off: a split batch with a binary wait puts card A's batch first with the waits and gives card B's `waitOtherCard` (`other`), or a leading empty wait batch (`batch`, one more driver batch) |
| `WDB_PAIR_TIMING` | `1` | `WDB_AFR_BACKEND=pair`: the per-frame processor-time columns of `PAIR_STATS` (CPU counter reads); 0 = none |
| `WDB_PAIR_SHADOW` | `0` | `WDB_AFR_BACKEND=pair` (ruling 81e): 1 = per-card shadow timelines (design 3.6: a GPU wait on an application semaphore waits only for the waiting card's share; adds sinks, signal batches, owed waits); 0 = the application's own waits and signals, the fewest driver batches |
| `WDB_PAIR_BIG_DISPATCHES` / `_DRAWS` / `_TS` | `30` / `0` / `1` | `WDB_AFR_BACKEND=pair`, `WDB_PAIR_CONFLICT=owner_big\|owner_small` (round 3, ruling 89d): a conflict command buffer is big when it writes timestamps (unless `_TS=0`) and has at least `_DISPATCHES` dispatches or `_DRAWS` draws (0 = unused); `owner_big` runs a big one on its frame's owner only and every other on both cards, `owner_small` the inverse |
| `WDB_PAIR_FORMS` | `auto` | `WDB_AFR_BACKEND=pair`, the shadow plan (round 3): `auto` = the driver's VK_WDB_pair spec-4 forms (tagged empty batches instead of sinks, per-signal scopes instead of empty signal batches) when the driver reports spec >= 4; `old` = the spec-3 shapes |
| `WDB_PAIR_DIAG_GPUTIME` | `0` | `WDB_AFR_BACKEND=pair`, diagnostics (measurement only): timestamps around every application command buffer of one-card batches, GPU ms per frame by placement class and per list (`PAIR_GPUTIME`, `PAIR_GPUTOP`); adds small layer command buffers to the batches |
| `WDB_PAIR_DIAG_LISTS` | `0` | diagnostics: what each buffer-writing list with a host-visible side effect is (`PAIR_LIST`): draws, dispatches, why its pipelines write, the buffers it can reach, debug names; intercepts draws / dispatches / push constants |
| `WDB_PAIR_DIAG_SUBMIT` | `0` | diagnostics: time inside the driver's submit per thread (`PAIR_DIAG_SUBMIT`) |
| `WDB_PAIR_DIAG_BUFCMP` / `_MB` | `0` / `64` | diagnostics: every N frames copy device-local storage / indirect / vertex / index buffers to staging on EACH card (two batches tagged A and B, at most `_MB` MiB each) and compare them (`PAIR_BUFCMP`, `PAIR_BUFDIFF`); nothing under DRY |
| `WDB_PAIR_DIAG_PIPE` / `WDB_PAIR_DIAG_APPWAIT` | `0` / `0` | diagnostics (round 4, measurement only): raw records into `<layer log>.D<n>.pipe.txt`: per driver call and batch the processor times, tags, waits and signals, the GPU start / end of stamped batches (PIPE turns GPUTIME's stamps on) with both cards' clocks calibrated against the processor's; every blocking or polling application call per thread (APPWAIT); docs/PAIR_LOG_FORMAT.md "Round 4" |
| `WDB_PAIR_EXP_BOTHWAIT_PERCARD` | `0` | round 4's experiment knob; since round 5 the per-card waits are the shadow plan's default (`WDB_PAIR_BOTHWAIT`): no effect |
| `WDB_PAIR_BOTHWAIT` | `percard` | round 5 (M5.md), the shadow plan (`WDB_PAIR_SHADOW=1`, not DRY): `percard` = no application wait with a known producer goes onto a batch that reaches both cards (a both-card batch that is a card's first of the application batch, or an application batch without command buffers): each card waits for its OWN share of the producer on a tagged empty batch / sink of that card before it; a binary is consumed on card B's. `merged` = round 3's form (the control). `PAIR_INIT ... bothwait=percard\|merged\|-` (`-`: shadow off or DRY); `PAIR_SYNC both_percard=` counts the waits made per card |
| `WDB_PAIR_ONECARD` | `solo` | round 5, a one-card pattern (`b`, `a`): `solo` = after Loading every command buffer runs on its frame's owner alone: no twin recorded or sent, nothing on both cards (the other card executes nothing; it shows no frame); `twins` = rounds 1-4's placement (the control). `PAIR_INIT ... onecard=solo\|twins\|-`; `PAIR_ACCEL cb_solo=` |
| `WDB_PAIR_RT` | `0` | round 5: `1` shows ray tracing (VK_KHR_acceleration_structure, ray_query, ray_tracing_pipeline, ray_tracing_maintenance1, ray_tracing_position_fetch, deferred_host_operations; hidden by default). A command buffer that builds, updates or copies an acceleration structure (`kPcAccel`) runs on BOTH cards in every `WDB_PAIR_CONFLICT` setting (with an event pair mode stops: `accel_event`). `PAIR_INIT ... rt=shown\|hidden` |
| `WDB_TEST_PAIR_NO_ACCEL_RULE` | `0` | TEST ONLY: the negative control of the acceleration-structure rule (the mock reports `accel_single`) |
| `WDB_PAIR_DIAG_ASCMP` | `0` | round 6 (M5-REVIEW F3): N > 0 = every N frames each card writes the compacted size of the structures the application queried into its own query slots; compared (`PAIR_ASCMP`, `PAIR_ASDIFF`) |
| `WDB_PAIR_SEGMODEL` | `0` | round 7 (stage 0 of SUBLIST-DESIGN.md, measurement only): the per-command class model (BOTH / OWNER per command, class changes counted, `PAIR_SEGMODEL`); draw / dispatch intercepts; refused with `WDB_PAIR_DIAG_LISTS`; no placement change |
| `WDB_PAIR_DIAG_SEGTIME` | `0` | round 7 (DRY only): timestamps inside the application's lists at every class change: GPU time per class, the share f (`PAIR_SEGTIME`, `PAIR_SEG`; docs/PAIR_LOG_FORMAT.md) |
| `WDB_TEST_PAIR_SEG_WRONGCLASS` | `0` | TEST ONLY (round 7): every command's class inverted (the pair mock's negative control) |
| `WDB_PAIR_RT_REFLECT` | `0` | round 7, with `WDB_PAIR_RT=1`: ray-tracing pipelines placed by their reflection instead of as buffer writers |
| `WDB_PAIR_XWAIT` | `0` | round 7 (REVIEW9 PM-2), round 8 (M8-XWAIT.md): explicit card-B-after-card-A waits wherever the driver's implicit wait used to give them (same queue, across queues, inherited, device-address stores), for a driver without the implicit wait (`RADV_PAIR_XSYNC`); only adds waits |
| `WDB_TEST_PAIR_NO_RT_RULE`, `WDB_TEST_PAIR_NO_ACCEL_HV_RULE`, `WDB_TEST_PAIR_OFF_TO_A` | `0` | TEST ONLY (round 6): the negative controls of the ray-tracing rule (F2), the shared-memory structure rule (F4 / F9) and the fallback route after a fatal stop (F1) |
| `WDB_PAIR_SPLIT` | `0` | round 10 (M9-SPLIT.md, sub-list stage 1, a VK_WDB_pair spec-6 driver): the lists placed on both cards run as ONE stream on both cards, the card that is not the frame's owner skipping their OWNER-class work (image-only draws and dispatches, readbacks, queries, timestamps); the layer hands the classes and names the owner; off: nothing changes |
| `WDB_PAIR_SPLIT_RT` | `0` | round 10, TESTS ONLY: lists with structure work or traces split too |
| `WDB_TEST_PAIR_SPLIT_WRONGCLASS` | `0` | TEST ONLY (round 10): every class handed to the driver inverted (the pair mock's negative control) |
| `WDB_TEST_PAIR_NO_QPOOL_RULE` | `0` | TEST ONLY (round 11): the one-class-per-query-pool rule (REVIEW11 R11-F1) off (the pair mock's negative control) |
| `WDB_TEST_PAIR_QP_ROUND11` | `0` | TEST ONLY (round 12b): round 11's query-pool rule exactly (REVIEW-L11 L11-1 / L11-2's negative control) |
| `WDB_TEST_PAIR_QP_NOPRUNE` | `0` | TEST ONLY (round 12b): every split use of a query pool waits for its pending whole touches on the GPU (the wait path) |
| `WDB_PAIR_SHOW_DEFAULTS` | `1` | round 12b (REVIEW-L11 L11-5): 0 = the extensions round 12 shows by default are hidden too (`PAIR_INIT show_defaults=0`) |
| `WDB_PAIR_QP_TS` | `0` | round 13 (M9-SPLIT.md 13), with `WDB_PAIR_SPLIT=1`: 1 = timestamp-only query pools BOTH-class in split lists (both cards write them, as in a whole list) and out of the one-class-per-pool rule; occlusion and other pools unchanged |
| `WDB_TEST_PAIR_QP_TS` | (empty) | TEST ONLY (round 13): `any` / `half` / `occ` negative controls of `WDB_PAIR_QP_TS` |
| `WDB_PAIR_GPUWAIT_B` | `0` | round 14 (M14-GPUWAIT.md), a pattern giving frames to both cards: 1 = a card-A frame's list whose only host-visible writes are query-result copies with WAIT into readback buffers (and nothing else one-card) runs in full on card B, its twin on card A (card A no longer spins on card B's query writes); PAIR_INIT `gw_b=`, PAIR_GWB |
| `WDB_PAIR_CF_OTHER` | `full` | round 16 (M16-PICTURE.md), `WDB_PAIR_CONFLICT=all`: what the card that does not own the frame runs for an event-free conflict list: `full` the whole list; `twin` the list on its owner, the other card its twin; `twinhv` the same with the list's copies into host-visible buffers in the twin; `nohv` (with `WDB_PAIR_SPLIT=1`) every pipeline and `vkCmdClearAttachments` BOTH-class. `PAIR_CFOTHER` |
| `WDB_PAIR_CF_OTHER_MAX` / `_MIN` / `_TS` | `0` / `0` / `any` | round 16: twin / twinhv only for lists with fewer than MAX / at least MIN dispatches, with (`ts`) or without (`nots`) timestamps |
| `WDB_PAIR_PACE`, `WDB_PAIR_PACE_AT`, `WDB_PAIR_PACE_MAX_US`, `WDB_PAIR_PACE_GOV` | `0`, `present`, `6000`, `1` | round 16 (M16-PACE.md), a pattern that alternates the cards: N = hold an early event to forwarded(previous) + N % of half the two-frame period, at the present (`present`) or at the return of the presenting queue's per-present signal wait (`release`); capped at min(half the period, MAX_US); a governor lowers N when holding costs frame rate. 0 = no hold. `PAIR_PACE` (per-card interval statistics) is written either way |
| `WDB_PAIR_SHOW` | (empty) | round 12 (M11-EXTENSIONS.md): extensions pair mode shows beyond the two-device mode's allow-list (`descriptor_buffer`, `present_id`, `present_wait`, `swapchain_maintenance1`, `present_timing`, `calibrated_timestamps`, `maintenance9`, `maintenance10`, `shader_module_identifier`, `device_address_commands`, or `all`); in this round only with `WDB_PAIR_DRY=1|2` (card B idle), else refused. Shader-only / host-only extensions are shown without it |
| `WDB_TEST_PAIR_SHOW_TWOCARD`, `WDB_TEST_PAIR_NO_DB_RULE` | `0` | TEST ONLY (round 12): the knob also while card B may execute (the pair mock); the descriptor-buffer rule off (the mock's negative control) |
| `WDB_TEST_PAIR_KEEP_WAITS` | `0` | testing, `WDB_AFR_BACKEND=pair`: every wait kept as the application made it (the mock reports `cross_wait`) |
| `WDB_TEST_PAIR_DROP_WAITS` | `0` | testing, `WDB_AFR_BACKEND=pair`: the rewritten waits left out (the mock reports `lost_wait`) |
| `WDB_TEST_PAIR_NO_OWED` | `0` | testing, `WDB_AFR_BACKEND=pair`, shadow off: round 1b's lean plan, nothing carried to a card a batch does not reach (G2's negative control) |
| `WDB_TEST_PAIR_NO_TWIN` | `0` | testing, `WDB_AFR_BACKEND=pair`: twins recorded but never submitted (the twin's negative control) |
| `WDB_AFR_EXEC` | `owner` | afr: owner (only a frame's owner executes its render work) \| both (both devices execute everything, only the presented image alternates: no speed-up, for verification) |
| `WDB_AFR_HANDOVER` | `host` | afr: how a frame rendered on B reaches A's swapchain: host (B copies to host memory, CPU copy, A uploads; the present waits for B) |
| `WDB_AFR_VERIFY` | `0` | afr: with WDB_AFR_EXEC=both, 1 compares every frame handed over from B with A's own rendering of it (AFR_VERIFY lines; boolean) |
| `WDB_AFR_VERIFY_TOL` | `auto` | afr: per-channel tolerance (0..255) of `WDB_AFR_VERIFY`; `auto` = 2 for a chaos pair (`WDB_TEST_CHAOS` with a mismatched B), 0 otherwise; with a tolerance a frame passes with at most 0.5 % of its pixels outside it, a one-colour frame only when exact |
| `WDB_TEST_AFR_MARK` | `0` | testing: 1 stamps a 32x32 marker block into the top-left corner of every frame handed over from B (boolean) |
| `WDB_AFR_XFER` | `on` | afr: on \| off. With WDB_AFR_EXEC=owner the device that does not render a frame runs its xfer variant of the frame's command buffers (barriers, transfers, legacy render passes emptied, query state, labels); off is Stage 2a (it runs nothing of them) |
| `WDB_TEST_AFR_XFER_RECORD` | `0` | testing: 1 records the xfer variants whenever WDB_MODE=afr, also with AFR off or WDB_AFR_EXEC=both (submitted only when an owner route selects them): measures their record cost (boolean) |
| `WDB_AFR_TRANSPORT` | `auto` | afr: the highest transport rung the device may use, for testing: auto \| dmabuf \| hostptr \| memcpy (the rung is still the self-tested capability at or below it) |
| `WDB_TEST_XFER_HANDLE` | `dma_buf` | testing: opaque_fd runs the dmabuf transport rung with OPAQUE_FD handles; only when A and B are the same physical device |
| `WDB_TEST_XFER_MEM` | `cached` | testing: cached \| wc: the memory the dmabuf transport rung exports (cached GTT, or write-combined as Mesa PRIME) |
| `WDB_TEST_XFER_FAIL` | unset | testing: <dmabuf\|hostptr\|memcpy>:<n>: the n-th transport channel creation on that rung fails at its import step (self-test excluded) |
| `WDB_TEST_XFER_BENCH` | unset | testing: WxH[,WxH...] (1-4): after the transport self-test, time every rung that passed (and memcpy) at these extents (AFR_XFER_BENCH lines) |
| `WDB_AFR_BUFWRITE` | `both` | afr: what happens to work that writes a buffer on the GPU under `WDB_AFR_EXEC=owner` (DECISIONS ruling 60, `docs/AFR.md` 5.4): both (a command buffer with a draw or dispatch whose pipeline may write a storage buffer, could not be reflected or stores through a device address, an image-to-buffer copy, query result copy or buffer marker into a non-readback buffer, or transform feedback, runs on both devices, so GPU-kept buffer state such as particles stays equal; `AFR_BUFW` after `AFR_STATS` says how many command buffers it sent to both) \| owner (such work runs on the frame's owner only: the behaviour before ruling 60, for measuring what the safety costs; wrong for GPU simulations) |
| `WDB_AFR_DEPSYNC_WAIT` | `auto` | afr: how a dependency copy at a change of owner (`WDB_AFR_DEPSYNC`) is waited for (DECISIONS rulings 57 and 67, `docs/AFR.md` 17.10, 17.18): auto (the default since ruling 67: gpu on a pair of two physical devices, cpu on one physical device used as both) \| cpu (inside the present call) \| gpu (the present returns once both copies are submitted; the next frame's work on the receiving device waits for the copy on the GPU; falls back to cpu where a device has no timeline semaphores, with one `AFR_DEP_OVERLAP state=fallback` WARN when gpu was asked by name) |
| `WDB_AFR_DEPSYNC_AT` | `start` | afr, under the GPU-waited copy: where the copy-in lands on the receiving device (DECISIONS ruling 67, `docs/AFR.md` 17.18): start (ahead of the next frame, as before) \| touch (held, and submitted immediately before the first application submit that may touch one of the copied images, at the latest at the next present; whatever the layer cannot decide counts as a touch). The default changes only after review and measurement |
| `WDB_AFR_XFER_PACK` | `off` | afr: packed transfers between the devices, an experiment (DECISIONS ruling 58, `docs/AFR.md` section 21): off (nothing changes) \| raw (every transfer raw, plus GPU timestamps and `AFR_XFER_PACK_STATS`: the baseline) \| drop (step 1: an opaque presented image is sent without its alpha) \| auto (step 1 plus a lossless block coder for 8-bit and 16-bit four-channel images, back to step 1 or raw while the image does not shrink by 15 per cent). Hostptr and dmabuf rungs only; nothing packs under chaos exec with a budget on B's memory; any failure leaves a channel raw with a counted reason |
| `WDB_AFR_REPORT` | `0` | mirror / afr: dependency recon (observe only): 0 off \| 1 AFR_DEP per frame, totals and the top table \| 2 also AFR_DEP_RES detail lines (docs/AFR.md section 14) |
| `WDB_AFR_REPORT_TOP` | `24` | dependency recon: rows of the AFR_DEP_TOP table (1-256) |
| `WDB_AFR_REPORT_PERIOD_S` | `60` | dependency recon: seconds between periodic AFR_DEP_TOTAL / AFR_DEP_TOP (0 = only at device destroy) |
| `WDB_AFR_REPORT_BUFFERS` | `1` | dependency recon: 0 tracks images only (if buffer tracking costs too much on a title) |
| `WDB_DIRTY` | `auto` | mirror: dirty-page tracking of shadowed host-visible memory: auto (uffd_async, uffd_sync, fullcopy) \| uffd_async \| uffd_sync \| fullcopy \| soft_dirty (explicit only: it can lose writes) |
| `WDB_BUDGET_PCT` | unset | mirror: percentage of the heap sizes / memory budget shown to the application (1-100; default 50 when A and B are one physical device, else 100). recon: scales the same way, only when set (`BUDGET` lines) |
| `WDB_TEST_MEM` | unset | testing: comma list: shadow_cached (shadow HOST_CACHED types too; copied as non-coherent) \| refuse (every upload type is refused: A mapped directly, B stale) \| no_shared (never the dmabuf / hostptr rung) \| noncoherent (copy shadowed memory as if it were non-coherent, and show those types without HOST_COHERENT so the application flushes/invalidates) \| verify (compare the shadow with A and B after every pass) \| hostptr \| dmabuf (use that host rung wherever its probe passed) \| dirty_init (A and B start as 0xA5 garbage before a shadow is initialised) \| shadow (the shadow rung: shadow host memory even when B only records, instead of mapping A directly, and never the dmabuf / hostptr rung, as no_shared) \| no_probe (skip the hostptr and dmabuf probes: reported as skipped, so the host rung is shadow, or direct_a when B only records). Items are whole tokens |
| `WDB_BUDGET_PCT_HOST` | unset | mirror: the same for heaps that are not DEVICE_LOCAL (1-100; default `WDB_BUDGET_PCT` on one physical device, on two cards the lower of it and 50: both cards draw on one system RAM) |
| `WDB_SPARSE` | `mirror` | mirror / afr: `mirror` shows sparse resources (features, properties, per-format sparse properties) when devices A and B report the same ones (always on one card; on two devices compared at start: `MIRROR_SPARSE`), and carries out every `vkQueueBindSparse` on both devices with each device's own memory (ruling 61; Direct3D 12 games need it for feature level 12_0); `hide` keeps sparse hidden, the behaviour before ruling 61. A pair that differs keeps it hidden whatever the knob (`MIRROR_SPARSE reason=mismatch`) |
| `WDB_HIDE_REBAR` | `0` | mirror: 1 hides HOST_VISIBLE on device-local (ReBAR) memory types (boolean) |
| `WDB_VSYNC` | `app` | mirror and afr: the swapchain's present mode (ruling 55; docs/AFR.md section 20). app: the application's own, untouched, nothing queried \| off: IMMEDIATE, else MAILBOX when the surface does not offer IMMEDIATE, else the application's mode with one WARN (no frame-rate cap; may tear) \| on: FIFO (capped at the display's refresh rate). A malformed value warns and is app. One `MIRROR_VSYNC` line per swapchain creation. Not applied in recon mode (one line says so) |
| `WDB_AFR_HISTORY` | `sync` | afr, exec=owner: history images (ruling 66; docs/AFR.md 17.15). sync: every image a later frame reads is copied to the next frame's owner \| own: an image both devices write in at least 3/4 of their own frames is copied once, then each device keeps the history it wrote itself (no copy; may shimmer, ghost or double on movement); images written less often are still copied. A profile line `policy=own` does the same for one image |
| `WDB_AFR_PROFILE_UNCERTAIN` | `transfer` | afr, owner mode with a learned profile: images marked `evidence=uncertain` (ruling 64; docs/AFR.md 17.14). transfer: copied as needed images \| discard: left out as `policy=discard` (followed by the audit, promoted if found different) |
| `WDB_AFR_LEARN_REPEATS` | `3` | afr learning run: an image a trial of its own judged uncertain is tried again this many times, each a control trial then the image spoiled alone, judged by comparing the two sets of frames; uncertain stays only when the repeats disagree (ruling 64; 0-9, 0 = no retries; docs/AFR.md 17.16) |
| `WDB_AFR_LEARN_RETRY_FRAMES` | `90` | afr learning run: compared frames of each retry's control and spoiled trial (8-2000) |
| `WDB_AFR_LEARN_LEVELS` | `1` | afr learning run: 1 learns a needed image with several mip levels or layers level by level (the profile names the needed ones: `need_mips=` / `need_layers=`; owner mode copies only those; ruling 65) \| 0 whole images only |
| `WDB_AFR_LEARN_TILES` | `1` | afr learning run: 1 measures, for each needed image, the share of 64x64 tiles of its base level that change between consecutive writes (`AFR_LEARN_TABLE tiles_changed_pct=`; a measurement only) \| 0 off |
| `WDB_TEST_LEARN_NOISE` | unset | testing: afr learning run: `<per mille>:<texels>`: that share of equal compared frames count as differing in 1..texels texels by 1 (a noisy pair on lavapipe) |
| `WDB_TEST_B_STALL` | `0` | testing: 1 makes device B's next submit stall; handover stalls the first AFR handover copy-out on B instead |
| `WDB_TEST_B_ABANDON` | `0` | testing: device B abandoned at teardown on purpose. 1: a B out of use at vkDestroyDevice is abandoned without the idle wait; hold: B never goes idle (no WDB_TEST_B_STALL stall is released, and a B still in use at vkDestroyDevice gets a stall on every queue first), so the bounded waits time out and B is abandoned |
| `WDB_TEST_B_CORRUPT` | `0` | testing: with WDB_VERIFY=1, flips one byte of B's copy to prove VERIFY_MISMATCH fires (boolean) |
| `WDB_VERIFY_SAMPLE` | `64` | verification: pages of shadow memory compared per check (1-256) |
| `WDB_HUD` | unset (off) | HUD (`docs/HUD.md`): unset/0 = off \| log (HUD_STATS / HUD_LAYER log lines only) \| compact (3-line overlay; 1 = legacy alias) \| full (drawn overlay plus the log lines; swapchain usage decided at creation) |
| `WDB_HUD_POS` | `top-right` | HUD position: top-right \| top-left \| bottom-left \| bottom-right \| x,y (pixels) |
| `WDB_HUD_SCALE` | `auto` | HUD scale: auto \| 1-4 |
| `WDB_HUD_PERIOD_MS` | `500` | HUD sampling period in ms (100-5000); HUD_* log lines at most once a second |
| `WDB_TEST_SYSFS_ROOT` | unset | testing: HUD reads <root>/bus/pci/devices/<bdf>/ instead of /sys/... |
| `WDB_TEST_HUD_BDF` | unset | testing: HUD PCI address of a device without PCI bus info: A=0000:03:00.0,B=0000:0a:00.0 |
| `WDB_RECON_CMDS` | unset | recon: 1 traces every vkCmd* inside the WDB_RECON_FRAMES window (boolean) |
| `WDB_RECON_FRAMES` | unset | recon: frame range to capture, a-b inclusive |
| `WDB_RECON_CMDBUF` | `interesting` | recon: CMDBUF lines: interesting \| all \| off |
| `WDB_RECON_SUBMIT_FRAMES` | `1200` | recon: per-submit SUBMIT/BATCH lines only for the first N frames (and the WDB_RECON_FRAMES window) |
| `WDB_HOSTSHARE` | unset | host-visible shared memory selection |
| `WDB_LOG` | unset | full log file path (overrides WDB_LOG_DIR) |
| `WDB_LOG_DIR` | unset | run directory for log files (default $HOME/wdb-logs/<timestamp>/) |
| `WDB_LOG_LEVEL` | `info` | error \| warn \| info \| debug \| trace |
| `WDB_LOG_MAX_MB` | `1024` | log file size cap in MiB (0 = unlimited); at the cap only STATS (and HUD_STATS / HUD_LAYER, and the once-per-instance chaos report) lines continue |
| `WDB_CONFIG` | unset | path of a key=value config file (environment wins); read only if it is a regular file (not a symlink) owned by root or the user, not group/other writable, at most 64 KiB, and, outside `$HOME`, in a directory owned by root or the user and not group/other writable; otherwise one WARN and the environment alone (inside a user namespace an owner shown as the overflow uid 65534 is accepted, with an INFO, but such a file sets only the knobs meat3 writes: never `WDB_LOG`, `WDB_LOG_DIR`, `WDB_LOG_MAX_MB` or a test switch meat3 does not use; the rest is named in one WARN). The file may give one process its own settings in `[process <names>]` blocks (see "Config file sections" below) |

## Config file sections

A `WDB_CONFIG` file may give one process its own settings. A line `[process <names>]` starts a block whose `KEY=value`
lines apply only in a process those names match; `<names>` is a comma list matched exactly as `WDB_PROCESS` matches
(case-insensitive basename of the executable or of any argv token, so `Darktide.exe` matches a Proton game, whose
Windows path is an argv token). `[all]` returns to the global block. Lines before the first header are global.

```
WDB_MODE=afr
WDB_HUD=log
[process Darktide.exe]
WDB_PROCESS=Darktide.exe
WDB_MODE=mirror
[all]
WDB_LOG_LEVEL=info
```

- Precedence, per knob: environment > a matching process block > the global block > the default. Several matching
  blocks all apply, a later line winning.
- A header that is neither `[process <one or more names>]` nor `[all]` (the keyword is case-insensitive; a header
  must end with `]`) is one WARN (`config: config file line N: ...`) and the lines of its block, up to the next good
  header, are ignored; the rest of the file still applies.
- Lines of a block that does not match are still checked, so an unknown key warns in every process.
- The file's trust rule and, for a file accepted via an unmapped owner, the knob allowlist apply inside every block
  (headers themselves are kept).
- The effective dump names the source `(process)` for a knob set by a block, and one INFO line names each block that
  applied: `config: process block [process <names>] (line N, matched '<basename>') applies`.
- A layer built before sections existed reads a header as a malformed line and applies every block's lines globally:
  meat3 writes blocks only when the user has per-game profiles (docs/MEAT3.md section 2.1).

## Documentation

- `docs/DESIGN.md`: design record (decisions, Stage 1 architecture, invariants, open items)
- `docs/RECON_RUNBOOK.md`: Stage 0 runbook
- `docs/MIRROR_RUNBOOK.md`: Stage 1 runbook (one-card mirror run, Darktide budget check); `docs/MIRROR_LOG_FORMAT.md`: mirror log format
- `docs/STATUS.md`: start here: what exists, what is proven where, how to run each test loop, the map of these documents
- `docs/stage2b/`: Stage 2b: architecture decisions, rulings and package specs
- `docs/MEAT3.md`: the meat3 side of the feature (daemon, GUI, CLI, installer), as built
- `docs/AFR.md`: AFR (Stage 2) design and build spec; `docs/AFR_RUNBOOK.md`: Stage 2 runbook (one-card AFR run, what it can and cannot prove)
- `docs/RECON.md`, `docs/RECON_LOG_FORMAT.md`: recon details and log format
- `docs/HUD.md`: the WDB HUD (`WDB_HUD`): knobs, data sources, `HUD_*` log lines, the drawn overlay, live reload

## Licence

Apache-2.0. See `LICENSE` and `NOTICE`.
