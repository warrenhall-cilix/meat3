# Stage 0 runbook

Goal: gather hardware facts, prove the layer loads (also inside Steam's pressure-vessel container) and record what
Darktide does. You need no compiler and no root. Everything ends up in one directory, then one `.tar.gz`.

## 1. Automatic part (about 5-15 minutes; bda_probe is the longest step)

    tar xzf wdb-<version>-x86_64.tar.gz
    cd wdb-<version>-x86_64
    ./run_stage0.sh

It prints a run directory, `~/wdb-logs/stage0-<host>-<YYYYmmdd-HHMMSS>/` (called `<rundir>` below), runs nine steps
(inventory, install, vkcheck on the host and inside pressure-vessel, uffd_probe on the host and inside pressure-vessel,
bda_probe, hostshare, p2p_bench) and ends with a table in `summary.txt`, followed by a "Display" block (session type,
current mode and refresh, VRR state as the desktop reports them; the queries and their absence are in
`recon/recon.txt`). A step that fails or times out does not stop
the others. The steps need the GPUs idle, so close games first. Wait for the final "Run directory archived" line.

If a step shows FAIL or TIMEOUT, carry on; the reason is in `<rundir>/step-<name>.log`.

GPU modes (recorded as `gpu_mode:` in `summary.txt` and in the console header): the script counts AMD display-class
GPUs in `/sys/bus/pci/devices`.
- Two or more: all nine steps run (`--dual-gpu` forces this).
- One (`--single-gpu` forces this): bda_probe and p2p_bench are SKIPPED (they need a second GPU) and hostshare runs as
  `hostshare_same` with `--same-device`. That validates the dma-buf export/import mechanics only, not cross-card
  sharing. Re-run `./run_stage0.sh` after installing the second card to complete the two-GPU probes.
- None: only the inventory, install and uffd steps run; the Vulkan steps are SKIPPED ("no AMD GPU detected").

The Darktide sessions below are single-GPU anyway and do not change.

The probes size their memory use from the machine: every bda_probe scenario is budgeted from `VK_EXT_memory_budget`
(heapBudget minus heapUsage, so a running game's VRAM is left alone), and host-backed heaps are also capped at 25% of
`MemAvailable` shared between GPU A and B. The chosen budgets are printed in the step log (`budget[...]` lines).
hostshare and p2p_bench skip any size that would not fit the same way. p2p_bench measures 2560x1440 frames (the target
display; RGBA8 14.7 MB, RGBA16F 29.5 MB) and, in the same run, 5120x1440 (29.5 MB / 59.0 MB) tagged as reference.

bda_probe cost and limits (chosen by `run_stage0.sh`): `--count 2000 --timeout 900`. That is 3 scenarios x (2 x 2000 +
1000 native-first) = 15000 allocation pairs. One pair costs two allocations, two shader fence waits and noise: measured
0.4 ms on llvmpipe, estimated at 1-6 ms on the real GPUs (not measured there), so roughly 0.5-5 minutes; the tool's own
default of `--count 5000` would be 33000 pairs. The 900 s watchdog leaves
about 3x headroom and the step's hard limit is 960 s. All other steps take well under two minutes each, so a normal
full run is about 5-15 minutes; the worst case (every step hanging until its timeout) is bounded by the step limits.
Verdicts are per scenario (`bda_<scenario>_verdict=pass|fail|SKIP`); the overall `BDA_PROBE_VERDICT=pass` needs devlocal to have
run and passed, while a skipped rebar or hostvis scenario does not fail it.

## 2. Darktide sessions

Runs 1 and 1b are mandatory. Runs 2 and 3 are quick. Each run has its own sub-directory in `<rundir>` so the Proton log of one run
never overwrites another's. `run_stage0.sh` prints these commands with `<rundir>` already filled in (also saved as
`<rundir>/NEXT_STEPS.txt`).

### Run 1: baseline, one GPU

1. In a terminal, before launching the game:

       bin/gpu_log.sh <rundir>/run1-baseline

   It logs both GPUs (load, VRAM, clocks, power from sysfs; `amdgpu_top --json` as well when installed) every 500 ms.
   Leave it running; Ctrl-C when the session is over.
2. Steam > Darktide > Properties > General > Launch Options (one line). `WDB_GPU_A=<bdf>` is the PCI address of the RX 9070 XT
   (`lspci -nn -d 1002:`), needed only when another AMD display device such as the iGPU is enabled; `run_stage0.sh` prints
   the lines with it filled in (`MIRROR_RUNBOOK.md`, "Choosing GPU A"). Leave it out on a one-GPU machine:

       WDB_ENABLE=1 WDB_GPU_A=<bdf> WDB_MODE=recon WDB_PROCESS=Darktide.exe WDB_LOG_DIR=<rundir>/run1-baseline AMD_VULKAN_ICD=RADV MANGOHUD=1 MANGOHUD_CONFIGFILE=<kit>/bin/MangoHud-wdb.conf MANGOHUD_CONFIG=read_cfg,output_folder=<rundir>/run1-baseline,log_duration=180,autostart_log=1 PROTON_LOG=1 PROTON_LOG_DIR=<rundir>/run1-baseline VKD3D_DEBUG=warn VK_LOADER_DEBUG=layer %command%

3. Launch. Play 2-3 minutes in the Mourningstar hub (walk around, open menus), then start a Psykhanium session and play
   2-3 minutes (shoot, move, fight the targets). Use one display at the usual resolution and settings.
4. Quit the game, press Ctrl-C in the gpu_log terminal.
5. Write the video settings you played with into `<rundir>/run1-baseline/settings.txt`: resolution, render scale,
   quality preset, upscaler, V-Sync, frame-rate cap.

### Run 1b: GPU-load test at render scale >= 150 %

The target display is 2560x1440, where Darktide is likely CPU-bound: the GPU waits for the game. Run 1b renders the
same scene with much more GPU work per frame. If the frame rate barely moves, the CPU sets the pace and a second GPU
(AFR) only has headroom at the high-scale setting.

1. In Darktide: Options > Video.
   - Turn the upscaler (FSR / DLSS / XeSS) off.
   - Set the render (resolution) scale to 150 % or more, the highest value it offers.
   - If the scale cannot reach 150 %, set it to its maximum and also select the highest graphics quality preset.
   - Change nothing else: the resolution, V-Sync and frame-rate cap stay as in run 1. A frame-rate cap or V-Sync limits
     both runs to the same rate, which hides a CPU limit, so note them in `settings.txt`.
2. In a terminal: `bin/gpu_log.sh <rundir>/run1b-scale`
3. Launch Options (one line): the run 1 line with the directory changed to `<rundir>/run1b-scale`:

       WDB_ENABLE=1 WDB_GPU_A=<bdf> WDB_MODE=recon WDB_PROCESS=Darktide.exe WDB_LOG_DIR=<rundir>/run1b-scale AMD_VULKAN_ICD=RADV MANGOHUD=1 MANGOHUD_CONFIGFILE=<kit>/bin/MangoHud-wdb.conf MANGOHUD_CONFIG=read_cfg,output_folder=<rundir>/run1b-scale,log_duration=180,autostart_log=1 PROTON_LOG=1 PROTON_LOG_DIR=<rundir>/run1b-scale VKD3D_DEBUG=warn VK_LOADER_DEBUG=layer %command%

4. Repeat run 1's route exactly: the same hub walk and the same Psykhanium session, with the same durations
   (2-3 minutes each). MangoHud logging and `gpu_log.sh` run as in run 1.
5. Quit, Ctrl-C `gpu_log.sh`, and write the settings into `<rundir>/run1b-scale/settings.txt`: the render scale in %
   (or "scale capped at N %, preset <name>"), upscaler off, V-Sync, frame-rate cap.
6. Put the video options back to your normal settings.

The menu names above are Darktide's as of writing; if a label differs, pick the closest match and write down what you
set.

Notes:
- `<kit>` is the absolute path of the unpacked kit; `run_stage0.sh` prints the lines with it filled in.
  `MANGOHUD_CONFIGFILE` points MangoHud at the kit's `bin/MangoHud-wdb.conf` (overlay for both GPUs: `gpu_list=0,1`,
  per-GPU load/temps/clocks/power/fan/VRAM, frame timing; on a one-GPU machine it shows the one card, out-of-range
  `gpu_list` indices are skipped). Precedence: when `MANGOHUD_CONFIG` is set MangoHud does not read the config file
  unless `read_cfg` is its first parameter, hence `MANGOHUD_CONFIG=read_cfg,...`; with it the file loads first and the
  `MANGOHUD_CONFIG` keys override it. The file leaves the logging keys unset; the launch line supplies them.
- MangoHud's own CSV log may not cover every GPU (MangoHud's source warns it logs only one GPU when several are active,
  and this is not documented otherwise). Per-GPU logging is covered by `bin/gpu_log.sh`; treat it as the source for GPU
  numbers.
- The options exist: MangoHud `output_folder`, `log_duration` (seconds), `autostart_log` (start after N seconds) are
  documented MangoHud keys; `PROTON_LOG=1` with `PROTON_LOG_DIR` is honoured by Proton's launcher script (current
  Proton and Proton Experimental). If the file `steam-1361210.log` ended up in your home directory instead, `--finish`
  copies it for you.
- One MangoHud log lasts `log_duration` = 180 seconds, enough for a whole 2-3 minute session. Press Shift_L+F2
  (default) to start another log during the session, e.g. once in the hub and once in the Psykhanium.
- `VK_LOADER_DEBUG=layer` makes the Vulkan loader print layer loading to the Proton log; the layer's own log is
  `layer-<matched WDB_PROCESS token>-<pid>.log`, i.e. `layer-Darktide.exe-<pid>.log` here, in the run sub-directory.
  Other processes that load the layer log as `layer-<process>-<pid>.log` and say `process filter: INACTIVE`.
- Two layer knobs bound the log size; the defaults are fine for these runs:
  `WDB_LOG_MAX_MB` (default 1024) caps one log file and ends it with a `LOG_TRUNCATED` line;
  `WDB_RECON_SUBMIT_FRAMES` (default 1200) limits the per-submit `SUBMIT`/`BATCH` lines to the first N frames plus the
  `WDB_RECON_FRAMES` window; later frames only get the per-frame `FRAME_CMDBUFS` aggregates.
  `log2summary.py` reads the per-frame statistics from `FRAME_CMDBUFS`, and reports `LOG_TRUNCATED`, `LOG_DROPPED n`,
  missing `SUBMIT` lines after frame N and any unparsable lines in a "Log integrity" section.

### Run 2: hidden-list test

Same as run 1 with `WDB_HIDE=policy,sparse` added and the directory changed to `<rundir>/run2-hide` (start gpu_log.sh with that
directory too):

    WDB_ENABLE=1 WDB_GPU_A=<bdf> WDB_MODE=recon WDB_HIDE=policy,sparse WDB_PROCESS=Darktide.exe WDB_LOG_DIR=<rundir>/run2-hide AMD_VULKAN_ICD=RADV MANGOHUD=1 MANGOHUD_CONFIGFILE=<kit>/bin/MangoHud-wdb.conf MANGOHUD_CONFIG=read_cfg,output_folder=<rundir>/run2-hide,log_duration=180,autostart_log=1 PROTON_LOG=1 PROTON_LOG_DIR=<rundir>/run2-hide VKD3D_DEBUG=warn VK_LOADER_DEBUG=layer %command%

Play 2 minutes. The question is whether the game still starts and runs with the hidden list; any crash, black screen or
vkd3d error is the interesting result, so write down what you saw (a line in `<rundir>/notes.txt` is enough).

### Run 3 (optional): command trace of four frames

    WDB_ENABLE=1 WDB_GPU_A=<bdf> WDB_MODE=recon WDB_RECON_CMDS=1 WDB_RECON_FRAMES=600-603 WDB_PROCESS=Darktide.exe WDB_LOG_DIR=<rundir>/run3-cmds AMD_VULKAN_ICD=RADV PROTON_LOG=1 PROTON_LOG_DIR=<rundir>/run3-cmds %command%

Let the game render in the hub for a minute (frame 600 is reached after about ten seconds).

## 3. Finish

Remove the launch options if you do not want the layer to stay active (it only loads when `WDB_ENABLE=1`). Then:

    cd wdb-<version>-x86_64
    ./run_stage0.sh --finish <rundir>

It copies stray Proton logs, lists the layer logs whose `process filter: ACTIVE` line shows they belong to the game,
warns only when no layer log in the run tree is ACTIVE, re-creates
`~/wdb-logs/<dirname>.tar.gz` and prints "SEND THIS FILE BACK: ...". Send that one file.

`./uninstall.sh` removes the layer completely.

## Troubleshooting

- `vkcheck_pv` says SKIPPED: Steam's `SteamLinuxRuntime_sniper` is not installed (it is fetched when a Proton game that
  needs it is first launched), or it lives in an unusual library. Launch Darktide once, then re-run.
- The layer log is empty or missing for the game: check `WDB_PROCESS=Darktide.exe` and that `WDB_LOG_DIR` exists.
  `grep -l 'process filter: ACTIVE' <rundir>/*/layer-*.log` shows which logs belong to the game.
- A step takes very long: each has a hard timeout (the longest is 16 minutes, bda_probe); just wait.
