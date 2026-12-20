# WDB status

One page for someone opening the repository cold. As of 2026-11-18, tree at commit `5edcdf6` (the kit built from that
commit is the newest one that has run on real hardware). Every cell names what it rests on; where this page and the file it
points to disagree, the file wins and this page is wrong.

## What the layer is

`VK_LAYER_WDB_afr` (`libVkLayer_wdb_afr.so`, source under `wdb/`) is a C++20 implicit Vulkan layer for Linux. Under
`WDB_ENABLE=1` it creates a second, private Vulkan device B next to the application's device A, and in `WDB_MODE=afr` it
renders alternate frames on B and copies them into A's swapchain at the present, so the application, the swapchain and the
present stay on A. Goal: alternate-frame rendering on two identical RX 9070 XT (RADV), for Darktide under Proton. In meat3
the feature is called Wendy's Double Baconator (WDB). Overview: `wdb/README.md`; design record: `wdb/docs/DESIGN.md`
(invariants 1-22); AFR as built: `wdb/docs/AFR.md`.

Modes (`WDB_MODE`, `wdb/src/layer/mode.h`): `recon` (record what a game does), `mirror` (B repeats every call made on A;
nothing is split), `afr` (mirror plus an ownership policy).

## In one paragraph

Everything that has run on a real GPU has run on **one card with A and B as two `VkDevice`s on it**
(`WDB_TEST_SAME_DEVICE=1`, topology `SameShared`), through the kits' own test programs (`wdb_smoke`, `vkcheck`, vkcube), never
through a game. On that footing mirror mode and AFR work on an RX 9070 XT (RADV) and on an RTX 5080 (NVIDIA), and the
newest layer code (Stage 2b waves 1 and 2) has run on the 5080 only. There is no run on two cards, no run in a game with AFR
on, and no speed-up measurement of any kind: one card cannot be faster than itself.

## What each part rests on

Columns are the machines and the kind of evidence. Cell labels:

- **ran**: ran on that target with the current code (`5edcdf6`), and passed.
- **ran, older build**: ran, but on a kit built before `5edcdf6`; the code has changed since, in the part named in the cell.
- **software only**: ran under lavapipe in Docker (and the unit tests) and nowhere else.
- **not run**: nothing in the evidence shows it running there; the cell says why where that is known.
- **not built**: the code does not exist yet.

"Software" is the lavapipe rasteriser: the benches `scripts/test-mirror-lavapipe.sh` and `scripts/test-afr-lavapipe.sh`
(each also with `--twin`, the two-device test ICD), the native unit tests, the sanitizer and validation benches. The RX 9070 XT
runs (2026-11-17) are from kits `46c7a4c` (first, partly failing) and `943407b` (the Stage 2a layer). The RTX 5080 runs
(2026-11-18) are from kit `4b68fbe` (a one-card AFR run and a mirror run) and `5edcdf6` (the Stage 2 kit with every Stage 2b
step). The run archives are not in the repository; the figures here are copied from their `summary.txt` files. "Real game" means a game under the layer with AFR
actually on; no cell in that column has a run.

| Capability | Software (CI and benches) | One RX 9070 XT (RADV) | One RTX 5080 (NVIDIA) | Two cards | A real game |
|---|---|---|---|---|---|
| Mirror mode (Stage 1), shadow memory, dirty tracking | ran (mirror bench, vkd3d and DXVK benches, sanitizers) | ran, older build (`943407b`): every smoke scenario passes on the host and inside pressure-vessel; first run (`46c7a4c`) failed on host crashes and two scenarios, since fixed | ran, older build (`4b68fbe`): all steps pass except the isolation step; works inside pressure-vessel | not run | not run (recon and mirror logs from Darktide are still pending) |
| AFR on one card: ownership, host handover, `exec=both` verify | ran | ran, older build (`943407b`): frames alternate; 180 of 180 verified frames bit-identical in the smoke runs, 300 of 300 handed over in vkcube, no failures | ran: 180 of 180 verified bit-identical, 360 of 360 handed over with pattern `b`, no failures; the full-size scenario handed over 300 of 300 frames | not run | not run: a game using buffer device addresses runs B record-only, so AFR stays off (`record_only`) |
| Deferred present (P1, depth 0-3, default 2 with `exec=owner`) | ran (bench steps 7 and 8, B failure and teardown cases) | not run (kit predates it) | ran: depth 0 and depth 2 smoke passes, 300 handovers each, present thread started and stopped cleanly | not run | not run |
| Transfer path, `dmabuf` rung | ran, but with the test override that uses OPAQUE_FD handles (lavapipe cannot export dma-buf); `--twin` | not run (the mirror host-rung probe saw dma-buf; the AFR transport rungs have not run) | ran: the layer's self-test chooses it (cached exporter, memory type 3) and the dma-buf smoke passes. The earlier failures (standalone probe, and the self-test of the write-combined test run) imported into NVIDIA's flagless type 0, which fails; the import rule now never does that (fixed 2026-11-18, nv-dbg-xfer: probe 6 of 6, WC self-test ok). Standalone bench: 679 us per 2560x1440 RGBA8 frame | not run | not run |
| Transfer path, `hostptr` rung | ran | not run | ran: smoke passes; standalone bench 679 us for 2560x1440 RGBA8, 1316 us for 3840x2160 | not run | not run |
| Transfer path, `memcpy` rung | ran | not run (Stage 2a's handover is this path in spirit, 128 to 256 us p50 on small windows) | ran: the 207 / 397 ms handovers were the kit's debug-level pixel scan and verification reading write-combined memory, not the copy; fixed 2026-11-18 (nv-dbg-xfer): 2.1 ms (verify run) and 2.4 ms (full size) at the kit's settings, about 1 ms at the default log level, which was never affected | not run | not run |
| Transfer-only variant of command buffers (P3, `WDB_AFR_XFER`) | ran | not run | ran: 720 variant command buffers, no bad, partial or misused | not run | not run |
| Pacer (P7, `WDB_AFR_PACE`) | ran (bench step 12; the pacing study and simulations) | not run | ran: the kit's scenarios are bound by the 120 Hz display, so they never meter, and the destroy-time line read 0 after the swapchain's reset (now `hr_*` fields). A GPU-bound scenario (`afr_gpuload`, nv-dbg-pace) meters: release alternation drops from about 1000 to about 100 per mille; the on-screen cadence stays paired (needs design) | not run | not run |
| Latency accounting (`AFR_LAT`) | ran | not run | ran: lines are written (added by AFR on B, p50 about 1.5 to 1.9 ms) | not run | not run |
| Latency gate (`WDB_AFR_LATENCY`, default off) | software only (bench step 17): its bounds, order and site selection; it never delayed a frame (`gated=0`) | not run | ran only as `mode=off`, no decisions | not run | not run; the token site for D3D12 games is not built |
| Results from the owning device (P4: queries, readback) | software only (`afr_dep_*` scenarios, bench step 15) | not run | not run: the layer initialises it (`AFR_RESULTS_INIT results=on`); the acceptance scenarios are not in the kit | not run | not run |
| Sparse resources mirrored on both devices (ruling 61, `WDB_SPARSE`) | wdb_smoke sparse (mirror 5.22, T.15, T.16; AFR step 27 with a negative control), vkd3d-proton's tiled tests, texturesparseresidency | see the 2026-11-19 sparse lane notes (DESIGN.md "D8 reversed") | not run | not run | Darktide: not started yet with it (Friday) |
| Cached-memory source sync (P10, `WDB_CACHED_SRC`) | software only (`afr_cached_upload`, bench step 16, negative control) | not run | not run (no kit step) | not run | not run |
| Dependency recon (P5, `WDB_AFR_REPORT`) | ran (bench step 14, `dep_history`: 546 keys, none wrong) | not run | ran: `dep_history` under mirror and under afr owner `ab`, 1176 keys, none wrong or missing | not run | not run (the measuring run on Darktide is only a documented manual step) |
| Inter-frame dependency sync (P6) | not built | not built | not built | not built | not built |
| Own present queue (P9, `WDB_AFR_PRESENT_QUEUE`, `auto` acts as `app`) | software only (unit tests and bench step 18, a same-family stand-in on lavapipe) | not run | ran: queue-family 2 presents; smoke passes with `own` and with `app`. The present probe's verdict is `own_queue_presents_but_serialised`: a copy on that queue still waits behind the graphics backlog (61.5 ms against 61.1 ms), so the premise is not confirmed | not run | not run |
| Single-card isolation (`WDB_TEST_ISOLATE=got`) | falls back cleanly; the GOT core is tested on test libraries only (arm64, x86_64 under emulation) | not run on the current GOT core; the `943407b` kit run fell back with `no_slot` (the core was a stub) and the step failed | fails: `no_slot` (the technique is RADV-specific); three isolation steps fail, AFR reports `record_only` | not needed | not run |
| HUD, statistics lines (`HUD_STATS`, `HUD_LAYER`) | ran | ran, older build: GPU load, clocks, temperature and power from `gpu_metrics` and fdinfo | ran, older build: lines written, but with no GPU sensors (the sources are amdgpu only) | not run | not run |
| HUD, drawn overlay and frame-owner strip | ran (`test-hud-lavapipe.sh`) | overlay ran, older build (`hud_pv`, swapchain usage added); the strip is not run | overlay ran, older build; the strip is not run | not run | not run |
| meat3 side (daemon, GUI, TUI, CLI, installer, scanner) | ran (502 unit tests; mock daemon and fake `/proc` trees; GUI smoke offscreen) | not run against a real daemon with the layer | not run: meat3 only pairs identical AMD cards, so the tab does not drive an NVIDIA machine | not run | not run |

## Known limits

Read these before trusting a number or a game.

- **D3D12 games on one card.** vkd3d-proton titles (Darktide) use buffer device addresses. On one card both devices share one
  address space, so B cannot replay A's addresses and runs record-only: `AFR_OFF reason=record_only`. The way round is
  single-card isolation, which is RADV-only and unproven on a real RADV card with the current code.
- **DXVK 2.7 and later** (Proton 11.0, Proton Experimental) require buffer device addresses, so they hit the same limit on one
  card. Older DXVK does not (`background/dxvk-on-wdb.md`).
- **Inter-frame dependencies.** A game that reads on one frame what the other device wrote on the previous one (temporal
  anti-aliasing and upscalers, exposure and shadow-map history, GPU simulation) can show artefacts under `exec=owner` until
  package P6 lands. The recon measures the amount; nothing yet acts on it. `exec=both` is exact.
- **Validation layer at deferred depth 2.** With synchronisation validation below the layer, two message kinds remain at
  depth 2. One is classified as a validation-layer false positive with its source quoted; the other (`WRITE-AFTER-PRESENT`) is
  classified on the evidence of the call chain, but the cause inside the validation layer was not isolated, so the question
  is open (`docs/AFR.md` ruling 29; `docs/stage2b/background/sanitizer-findings.md`). Depth 0 is clean.
- **NVIDIA driver hazard after a failed dma-buf import.** On 615.78.08 one failed import (into memory type 0) made every later
  allocation of the process fail in a standalone program. The layer no longer attempts that import (nv-dbg-xfer, 2026-11-18);
  why a layer process did not show the same poisoning is unexplained.
- **On-screen cadence with the pacer on one card.** The pacer evens release times on a GPU-bound scenario on the RTX 5080
  (`afr_gpuload`), but image completion stays paired because B's copy-in waits on A's queue, and NVIDIA's own present queue is
  serialised behind the graphics backlog. Needs design; a present-timing measurement is the next step.
- Resolved on 2026-11-18 (merged from the NVIDIA debug lanes): the slow `memcpy` rung (a debug-level read of write-combined
  memory), the failing dma-buf import (a flagless importer type), and the bda replay probe's `unknown` (NVIDIA's two devices of
  one process share one VA space: the probe now confirms it and says `no`, once per process).
- **Nothing measured on two real cards.** Not the speed-up, not the handover over PCIe, not the pacing, not the second
  card's isolation from the first.
- **Handover time at game resolution** is measured only for the smoke scenarios (a 2560x1440 window and a full-size scenario on the 5080, one card). The
  layer's own histogram reports power-of-two buckets, so a p50 of 2048 us means "in the 2 ms bucket".
- The kernel log was unreadable on the RX 9070 XT machine (`dmesg_restrict`), so a clean `kernel` step there proves nothing.
- MangoHud 0.8.4 can abort at exit; the kits switch it off for their own programs (`DISABLE_MANGOHUD=1`).

## What is in progress

Stage 2b wave 3, in parallel branches: inter-frame dependency sync (P6), the frame-start gate's token site (P8), HUD sensors
for NVIDIA, profiles, GPU selection, and fixes the sanitizers point to. Authority, in order:
`wdb/docs/stage2b/DECISIONS.md` and its addenda (rulings 1-31), the package specs and critiques
(`wdb/docs/stage2b/P*.md`), `wdb/docs/AFR.md`, `wdb/docs/DESIGN.md`. Research: `wdb/docs/stage2b/background/`.

## Map of the documents

| File | For | Says |
|---|---|---|
| `wdb/README.md` | everyone | what the layer is, kits, launch options, every `WDB_*` knob |
| `wdb/docs/STATUS.md` | everyone | this page |
| `wdb/docs/DESIGN.md` | engineers | dated decisions, findings, invariants 1-22, the real-hardware entries |
| `wdb/docs/AFR.md` | engineers | AFR as built: decisions, log formats, Stage 2b packages |
| `wdb/docs/stage2b/` | engineers | Stage 2b decisions, rulings, package specs, research |
| `wdb/docs/MEAT3.md` | engineers | the meat3 side as built: settings, protocol, scanner, CLI, installer |
| `wdb/docs/RECON_RUNBOOK.md`, `MIRROR_RUNBOOK.md`, `AFR_RUNBOOK.md`, `TWOCARD_RUNBOOK.md` | whoever runs a kit | what to run on the test machine, how each step is judged, what a good run looks like |
| `wdb/docs/MIRROR_LOG_FORMAT.md`, `RECON_LOG_FORMAT.md`, `RECON.md`, `HUD.md` | engineers | log line formats, recon, the HUD |
| `docs/baconator.md` | users of meat3 | getting started, installing, settings, starting a game |

## How to build and run each test loop

Layer, from `wdb/`:

| Loop | Command | Takes |
|---|---|---|
| Native build and unit tests | `cmake -S . -B build-mac -G Ninja -DCMAKE_BUILD_TYPE=Release && cmake --build build-mac -- -k 0 && ctest --test-dir build-mac --output-on-failure` | seconds on a Mac; also builds natively on Linux. On a Mac the only expected build failure is the final link of `libVkLayer_wdb_afr.dylib` (`unsupported option '-static-libgcc'`); every test target still builds. 7 ctest tests |
| Generated code is current | `/usr/bin/python3 codegen/gen.py --check` | seconds |
| Layer loads on arm64 under lavapipe | `scripts/build-arm64-test.sh` (Docker) | about 30 s |
| Mirror bench | `scripts/test-mirror-lavapipe.sh` (Docker; `--twin`, `--steps`, `--only`, `--rebuild-image`) | several minutes |
| AFR bench | `scripts/test-afr-lavapipe.sh` (Docker; `--twin`) | minutes |
| Kit GPU detection | `scripts/test-kit-gpus.sh` (no GPU, no Docker) | seconds |
| Kit dry runs (stand-in tools; `kit_report.py` on the result) | `scripts/test-kit-stage2.sh`, `scripts/test-kit-twocard.sh` (Docker) | about 1.5 minutes |
| Layer tool tests | `/usr/bin/python3 -m unittest discover -s wdb/tests/tools` from the repository root | seconds |

Other benches: `test-degrade-lavapipe.sh`, `test-hud-lavapipe.sh`, `test-isolate-lavapipe.sh`, `test-vkd3d-lavapipe.sh`,
`test-dxvk-lavapipe.sh`, `test-sanitize-lavapipe.sh`, `fuzz-lavapipe.sh`. Docker on an Apple-silicon Mac runs arm64 natively
and amd64 under emulation (slow). A disk close to full makes Docker fail with "no space left on device" or turn read-only.

meat3, from the repository root: `python3 -B -m unittest discover -s tests` (stdlib only; 502 tests at the time of writing).
The GUI smoke test needs PySide6: `QT_QPA_PLATFORM=offscreen python tests/test_gui_smoke.py` rewrites the images in
`docs/screenshots`; check out the ones you did not mean to change.

## How to build a kit and run it

On a host with Docker, from `wdb/`: `scripts/build-sniper.sh`. It builds inside the Steam Runtime sniper SDK (linux/amd64),
checks the ABI of the layer and of every shipped tool with `scripts/check-abi.sh` (three exports, no self-relocations,
glibc 2.31 ceiling), and `scripts/package.sh` writes `dist/wdb-<version>-x86_64.tar.gz`, `<version>` being the short commit
(with `-dirty` when `wdb/` has uncommitted changes). On the test machine, unpack it and run `./run_stage0.sh`,
`./run_stage1.sh` or `./run_stage2.sh` (one card) or `./run_stage3.sh` (two cards; `--rehearse` on one). None needs root; each
step is timed and independent; each writes a `summary.txt` in `~/wdb-logs/<stage>-<host>-<time>/`. `--finish <rundir>`
collects the game logs and prints the one archive to send back. A machine with an NVIDIA card needs
`WDB_GPU_A=<bdf of the card>`, because the layer's default A is the boot display device (on the 5080 machine that is the iGPU).
The runbooks are the instructions for the person at the keyboard. meat3's installer builds the same layer by the same container
script (`packaging/baconator.sh`); see `wdb/docs/MEAT3.md` section 6.
