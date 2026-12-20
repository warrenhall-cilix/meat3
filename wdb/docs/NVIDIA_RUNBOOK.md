# Running the WDB kit on one NVIDIA card (RTX 5080, CachyOS)

For the owner of the RTX 5080 machine. Nothing in this project has run on NVIDIA's driver before: this run is a second data point next
to the one real run on an RX 9070 XT (RADV). You run three scripts, then one more command that makes the archive to send back.
The kit never needs root, never changes your driver or your games, and is removed completely at the end (section 6).

Marks used below: **[verified]** was checked against a source (named); **[expected]** is what we expect from knowledge of the driver, not
checked on a real RTX 5080 yet. If an expectation is wrong the kit says so in its own output; that is information, not a mistake of yours.

## 1. Before you start

- Run everything from a **terminal inside your desktop session** (Konsole on the Plasma desktop), or over ssh with the desktop session's
  display variables exported (below); not from a TTY. Some steps open small windows through XWayland and need `DISPLAY` /
  `WAYLAND_DISPLAY`; over a plain ssh login those steps are skipped and the run is worth much less.
- **Over ssh (supported):** log in while you are logged in on the desktop, and before the scripts run (bash syntax; in fish use `set -x`):
  ```
  export XDG_RUNTIME_DIR=/run/user/$(id -u) WAYLAND_DISPLAY=wayland-1 DISPLAY=:0 XAUTHORITY=$(ls /run/user/$(id -u)/xauth_* | head -1)
  ```
  (`ls $XDG_RUNTIME_DIR` shows the `wayland-N` socket name if it is not `wayland-1`.) The windowed steps then run as from Konsole. The
  inventory still records the ssh login's own session (`XDG_SESSION_TYPE=tty`, no `XDG_CURRENT_DESKTOP`) and the report shows that as the
  Session: expected over ssh, not a finding.
- Plasma on Wayland is fine (the default). Leave the machine alone while a script runs: **windows will appear and vanish by themselves
  (small test windows, a spinning cube from `vkcube`). Do not click them, move them, resize them or close them.** Moving a window
  changes its size and voids the measurement the step is making. The script prints when it is finished.
- Close games and anything else that uses the GPU heavily (browsers with video are fine). Do not start a game while a script runs.
- Unpack the kit under your home directory, in a path without spaces. The scripts warn if it is elsewhere.

Packages (CachyOS is Arch based; run once):

```
sudo pacman -S --needed vulkan-tools pciutils python binutils diffutils gawk procps-ng util-linux nvidia-utils lib32-nvidia-utils \
    vulkan-icd-loader lib32-vulkan-icd-loader xorg-xrandr
```

What each is for (every external command the scripts call was checked): `vulkan-tools` has `vulkaninfo` and `vkcube`;
`pciutils` has `lspci`; `python` is needed for the report (`kit_report.py`, standard library only); `binutils` has `readelf`;
`diffutils` has `cmp`; `gawk`, `procps-ng` (`pgrep`), `util-linux` (`dmesg`) are normally installed already; `nvidia-utils` has
`nvidia-smi` and the Vulkan driver, and the `lib32-` packages are what Steam's 32-bit side uses; `xorg-xrandr` lets the inventory
record your monitors through XWayland. The inventory also tries `kscreen-doctor` (comes with Plasma). `sudo` is optional: the kit
tries `sudo -n dmesg` and falls back to the journal.
You also need the driver itself: the RTX 50 series needs NVIDIA's **open** kernel modules (Arch's `nvidia-open` or `nvidia-open-dkms`; CachyOS ships them per kernel as `linux-cachyos-nvidia-open`
**[expected]**), which CachyOS installs by default for this card **[expected]**. The inventory lists every installed package with nvidia in its name
(`pacman -Qs nvidia`), so whichever name your machine uses is recorded. Nothing to do if `nvidia-smi` already works.

For the mirror-mode step that runs inside Steam's runtime (`vkcheck_pv`) the **Steam Linux Runtime 3.0 (sniper)** must be installed:
in Steam, Library, tick "Tools" in the filter, install "Steam Linux Runtime 3.0 (sniper)". If it is missing that step says so and is
skipped. Steam is your native package; the inventory records whether it is native or Flatpak.

## 2. Unpack and run

```
cd ~
tar xzf wdb-<version>-x86_64.tar.gz
cd wdb-<version>-x86_64
./run_stage0.sh      # 1. inventory
./run_stage1.sh      # 2. mirror mode
./run_stage2.sh      # 3. AFR on one card
```

Each script prints one line per step as it goes and a summary at the end. A step that fails does not stop the others. You do not
have to read the output; the report (section 3) does. If you want to look: `~/wdb-logs/<stage>-<host>-<date>/summary.txt`.

The run directories go under `~/wdb-logs` unless `WDB_STAGE0_LOGROOT`, `WDB_STAGE1_LOGROOT` or `WDB_STAGE2_LOGROOT` names another directory
for that stage (for example `WDB_STAGE2_LOGROOT=/data/wdb-logs ./run_stage2.sh`); every path below that says `~/wdb-logs` is then that
directory, `--finish` included.

| script | what it does | how long |
|---|---|---|
| `./run_stage0.sh` | Inventory of the machine (hardware, driver, Vulkan, Steam, session), installs the layer (inactive until a program asks for it), runs small test programs with and without it. | a few minutes **[expected]** |
| `./run_stage1.sh` | Mirror mode on one card: the layer makes a second Vulkan device on the same GPU and mirrors the work onto it; a series of test programs checks that nothing breaks. Some steps open windows. | several minutes; every step has a time limit, so it cannot hang |
| `./run_stage2.sh` | Alternate-frame rendering (AFR) on one card: two devices on the same GPU render alternate frames, plus probes of how frames could travel between devices and whether a present queue of its own works. Many steps open windows. | up to about half an hour on the slowest case; each step has a limit |

Stage 1 and 2 print "NEXT STEPS" at the end with launch lines for real games (Darktide, a Direct3D 11 game). Those are optional manual
extras: do them only if you want to, and tell us which. The automatic steps are what we need.

The optional Direct3D 11 game step (stage 2 NEXT STEPS, RUN (a)) needs a Proton whose DXVK does not use buffer device addresses:
**Proton 10.0-x or Proton 9.0-x** (Steam > the game > Properties > Compatibility > Force a specific tool). Not Proton 11.0 or
Experimental: their DXVK needs device addresses and cannot run AFR on one card. If neither 10.0 nor 9.0 is in that list, install
"Proton 10.0" from Steam's Library (it is listed under Tools) or "Proton 9.0", or skip RUN (a): it is optional, and the automatic steps
do not need any Proton.

Without a game, the kit's `translate/` directory runs small Direct3D 11 and 12 programs through each installed Proton's Wine,
DXVK and vkd3d-proton with this layer (mirror, afr both and owner, and the `leak` / `leak_afr` rows whose exit leaves DXVK's
threads running, as a game's exit does). It needs `clang++`, `lld-link` and `llvm-lib` and never touches Steam:
`translate/scripts/run_translate_hw.sh --layer "$PWD/lib/libVkLayer_wdb_afr.so" --out ~/wdb-translate --protons p9 --gpu <A's BDF>`
(add `--configs "plain mirror afr_both afr_owner leak leak_afr"` for the leak rows). A run passes on `result=pass`, exit status 0
and no core dump (coredumpctl) in its window.

## 3. Make the archive to send back

After `./run_stage2.sh` has finished:

```
./run_stage2.sh --finish ~/wdb-logs/stage2-*/     # the run directory (trailing slash: not the .tar.gz); one run, so the glob is fine
```

This collects the kernel log, writes `REPORT.md` (one verdict per step, and a section "Differences from the RADV reference run"), and prints
`SEND THIS FILE BACK: ~/wdb-logs/stage2-<host>-<date>.tar.gz`. Send that file. Do the same for stage 0 and stage 1, so a failed step there
is in a report too: `./run_stage0.sh --finish ~/wdb-logs/stage0-*/` and `./run_stage1.sh --finish ~/wdb-logs/stage1-*/` each write that
run's `REPORT.md` and print the archive to send. If you ran a game, run the same `--finish` for that stage after the game and send that
archive instead of the earlier one.
The archives contain logs and system information (hardware, kernel, driver, installed packages, your host name, monitor setup); they
contain no passwords or files of yours. Read `~/wdb-logs/*/recon/recon.txt` first if you want to be sure.

## 4. What is expected to differ on NVIDIA (not a failure)

The kit decides once per run which Vulkan driver it is talking to (from the driver's own answer: `vkcheck`, else `vulkaninfo`, else the
kernel driver) and writes it at the top of `summary.txt` and `REPORT.md`: `vulkan_driver: nvidia`, the driver version, whether the open
kernel modules are in use, the `nvidia-smi` line.

- **Skipped steps with a stated reason.** `smoke_mirror_iso`, `smoke_afr_iso_both`, `smoke_afr_iso_owner` (single-card isolation of the
  second device) say `SKIPPED ... is off by default (ruling 62 ...)`: since 2026-11-20 the kits run the isolation mode only when started
  with `--with-isolation`, because it reset two machines that day. Do not use that option on this machine. With it, on NVIDIA they
  would say `SKIPPED ... RADV / amdgpu specific`: the isolation mechanism patches RADV's libdrm_amdgpu.
  `hud_fixtures` (amdgpu's sysfs files) is skipped only when no AMD display device is present; with the CPU's integrated AMD GPU enabled
  next to the NVIDIA card it runs and passes on the iGPU's files (gpu_metrics, amdgpu fdinfo): also correct.
- **Stage 1 `chaos_report` SKIPPED with `cross-driver pair: needs the chaos exec work`** when the second display device is the AMD iGPU
  and A is the NVIDIA card: the layer's chaos mode today needs a B on A's own driver, and NVIDIA's driver cannot see the iGPU. A
  temporary skip (cross-driver pairs are being enabled), not a finding: the report's "Differences from the RADV reference run" table
  marks it `expected on this driver`, not `REVIEW`; NEXT_STEPS then offers no manual chaos (M1c) line. The summary line says what that leaves open: whether a game
  that uses buffer device addresses (every D3D12 game through vkd3d-proton, and DXVK 2.7+) still runs with B executing is the layer's
  own decision. Its `MIRROR_TOPOLOGY` line says `SameIso b_exec=full` (the replay probe said yes: two devices on one card have separate
  address spaces, no isolation needed) or `SameShared` (measure-only on one card: the layer itself leaves B recording only). The kit's
  AFR smoke steps nevertheless run with B executing, by the test knob `WDB_TEST_B_EXEC=full` (`MIRROR_TOPOLOGY ... b_exec_forced=full`);
  the report's "Topology under AFR" says `FORCED` for those, so "B executed yes" there is the kit's choice, not the layer's. Either is a valid answer; the kit
  does not assume one. A Direct3D 11 game is unaffected. **Measured on the RTX 5080 (driver 615.78.08, 2026-11-18): `SameShared`.**
  The two devices of one process share one GPU address space. With one NVIDIA card the layer runs **no replay probe** any more: every
  device says `bda_replay=no`, `bda_replay_probe=not_probed` and `vm_basis=driver_rule` (the layer's rule for the driver, not a
  measurement). The summary's `address_space:` line and the report's "Address space of devices A and B" section name that answer.
  (Kits before the joined branch ran the probe, which answered `VK_ERROR_OUT_OF_DEVICE_MEMORY` with `vm_basis=replay`.)
- **At most one `NVRM: ... VA Space alloc failed` kernel line in a stage 1 run** (range `0xe000000000`), and none from the layer. The layer
  logs none (a stage 2 run has 0 of them). The line comes from the test program `icd_bringup`, whose own replay probe collides on
  purpose with device A's block (its output says `ICD_BRINGUP_DIAG bda_replay=error opaque=0xe000000000 ...`); the stage 1 step
  `icd_bringup` says so in its note. It is not a fault and not an `Xid`. A VA line in any other step, or in stage 2, is worth reporting.
- **A transport rung the driver cannot do** (`smoke_afr_tp_dmabuf`, the dma-buf part of `xfer_probe`, `xfer_select`, `xfer_bench`) is
  reported as `UNAVAILABLE on this driver`, with what the layer's own self-test said. The step ends SKIPPED or records the answer. We do not
  know whether NVIDIA's driver exports dma-buf for these buffers the way RADV does **[expected: it may not, or only from another
  memory type]**. Either answer is new information. On the RTX 5080 (615.78.08) it does: the self-test chooses `dmabuf` with a cached
  exporter, memory type 3 (`HV|HC|HCH`), imported into type 3. `xfer_select` judges the exporter by its memory flags (host-visible and
  host-cached, not device-local), never by its index (5 on RADV, 3 here). `xfer_probe` lines end with the `p_type=` / `c_type=` the rung
  used.
- **The `present_probe` verdict.** NVIDIA's queue families differ from RADV's. Whatever the probe says
  (`own_queue_ok`, `own_queue_concurrent_but_slowed`, `own_queue_presents_but_serialised`, `no_second_family`, `present_refused`) is the
  answer to "can the layer present from a queue of its own on this driver"; it is not pass or fail.
- **Performance numbers** differ by driver and card and mean nothing against the RADV ones; they are recorded for the record. One card
  running two devices cannot show a speed-up on any driver. The handover times are upper edges of power-of-two buckets and cover the
  whole handover (waits included), so the kit derives no transfer speed from them; the speed of each rung is the `xfer_bench` table.
  The pacer's `AFR_PACE` line at the end of a run reads `I_us=0` (the swapchain was destroyed first); the kit prints its `hr_*` fields,
  what the pacer had learnt.
- **Environment variable names** in the launch lines (`AMD_VULKAN_ICD=RADV`) are RADV-era and ignored by NVIDIA's driver **[expected]**.
- **Vulkan ICD and layers.** The inventory lists the ICD manifests and implicit layers it finds. On Arch the NVIDIA driver installs
  `/usr/share/vulkan/icd.d/nvidia_icd.json` and its own implicit layer file `/usr/share/vulkan/implicit_layer.d/nvidia_layers.json`
  **[verified: the Arch AUR PKGBUILDs of nvidia-utils variants install both there; the official package's file list was not shown by the
  source, https://aur.archlinux.org/cgit/aur.git/tree/PKGBUILD?h=nvidia-535xx-utils, and Arch bug FS#65118]**. MangoHud and Steam's overlay
  layers may also be listed. All of these are normal.
- **`gpu_sysfs.csv`** from `gpu_log.sh` has only its header on NVIDIA: the numbers are in `nvidia_smi.csv` (utilisation, temperature, power,
  memory, clocks) **[verified: nvidia-smi query field names, https://github-redirect.dependabot.com/gpuopenanalytics/pynvml/blob/master/help_query_gpu.txt;
  `-lms` loop mode is an expectation]**. The PCIe link generation and width it reports can read low when the card is idle.
- **The kernel log is the run's time window only.** The kit filters `NVRM`, `Xid` and `nvidia` lines (`kernel/dmesg-nvidia-*.txt`) and,
  when the CPU's integrated AMD GPU is on, its `amdgpu` lines (`kernel/dmesg-amdgpu-*.txt`), both from the run's window like
  `journal-kernel-*.txt` (kits before this fix kept the whole ring buffer since boot in the amdgpu file: earlier ring timeouts of the
  iGPU, from before the run, showed up there). When the kit could not place the window (no `/proc/uptime`, or `--finish` on a run
  without its start time) the file holds everything dmesg held, and the timestamps tell.
- **Mirror host rung.** The summary's `host_rung=` is the ceiling the layer chose (`MIRROR_TOPOLOGY`); `host_rung_used=` is what the
  allocations got (`MIRROR_MEM`). On the RTX 5080 both say `dmabuf` (kits before 2026-11-18 fell back to the shadow rung for every
  shared allocation, `dmabuf_import_failed`). `host_rung_used=shadow` or `dmabuf+shadow` under a `dmabuf` ceiling is worth reporting.
- **Sparse (ruling 61), measured 2026-11-20 on the RTX 5080, driver 615.78.08.** One card as both devices: `MIRROR_SPARSE shown=1
  reason=same_device`, and `wdb_smoke --scenario sparse` passes in mirror, afr exec=both and exec=owner with B executing, as on RADV.
  What differs from RADV and is not a failure: the sparse image's memory type (1 on NVIDIA, 0 on RADV) and mip-tail offset
  (327680, 0 on RADV); NVIDIA offers sparse residency for 2, 4, 8 and 16 samples, so a pair with the AMD iGPU hides sparse
  (`reason=mismatch detail=feature:sparseResidency2Samples`); a windowed `wdb_smoke` with `--present-mode immediate` and the monitors
  off took about 55 s for 60 frames on NVIDIA (about 0.1 s on the iGPU), so do not judge speed there. `d3d12_tiled` through Proton
  creates its device at feature level 12_0 with the layer; vkd3d-proton reports tiled tier 3 with Proton 9 and tier 4 with
  Experimental. One `d3d11` run (DXVK) logged `MIRROR_MEM host rung dmabuf fell back to shadow ... (dmabuf_import_failed) type=4
  class=rebar` for one allocation under the `dmabuf` ceiling: worth reporting (the host rung bullet above).
- **Wayland.** Test windows run through XWayland (xcb); a window that is smaller than asked for, or `2560x2`, is flagged by the kit; that
  is a window-manager matter, not the driver, and the report says so.

### Smoothness and tuning on one card: `run_smooth_pair.sh` and `run_tune.sh`

Both ship in the kit, next to `run_stage*.sh`, and need the layer installed (the stage 0 install step) and a display. They are not part
of stages 0 to 2; run them after stage 2, one at a time.

```
./run_smooth_pair.sh --out ~/wdb-logs/smooth --frames 120 --reps 1 --budget-s 300 --per-run-s 40 --lock ~/wdb-test/.gpu.lock
./run_tune.sh --out ~/wdb-logs/tune --budget-min 6 --lock ~/wdb-test/.gpu.lock
```

- **One card is a rehearsal.** With one discrete card both tools use it as device A and device B (`WDB_TEST_SAME_DEVICE=1`): the two
  "devices" time-share one GPU. They prove that the tool, the knobs and the report work end to end; the cadence, alternation and frame-age
  figures do not describe two cards, and no speed-up is possible. Both reports say so at the top (`SAME DEVICE ... a rehearsal` in
  `SMOOTH.md`, `pair: rehearsal` in `TUNE.md`).
- **`SMOOTH.md`** (from `run_smooth_pair.sh`, which calibrates one load per device and then sweeps pace off or auto, pacing policy, depth 2
  or 3 and present queue app or own) has one row per configuration: on-screen frame intervals (p50, p95, p99), alternation in per mille
  (0 is perfectly even, higher is more uneven), the pacer's own cadence, frame age per device, late and dropped frames. Its last line,
  `Verdict:`, names the smoothest configuration **only among those whose p95 and p99 intervals are no worse than the default's by more than
  10 per cent**: a configuration with a lower alternation but a longer worst-case interval is not smoother. When none qualifies it says
  `No configuration is smoother than the default on this pair` and lists the nearest candidates. On one card the verdict is a rehearsal
  result, not advice.
- **`TUNE.md`** (from `run_tune.sh`, which measures the layer's knobs on four workloads) has a recommendation and the table behind it. On one
  card it says `rehearsal`, and `No AFR configuration was acceptable: keep AFR off` is the expected recommendation: cadence unevenness is
  far above the threshold because both devices share one GPU. That is not a finding about the layer. A run that ends because the budget
  ran out lists what was not measured (`pace_auto` often finishes only its first workload in a 6-minute budget).
- **`--lock FILE`** takes `flock FILE` around each single GPU run inside the tool, so a shared machine is not used by two runs at once.
  **Do not wrap either tool in an outer `flock` on the same lock file** (`flock FILE ./run_tune.sh --lock FILE`): the tool would wait for
  the lock its own wrapper holds, and never start. Use `--lock` alone, or wrap it in a flock on a different file.
- Both resume: run again with the same `--out` to finish an interrupted sweep.

## 5. What would be a real finding

Please do not try to fix any of these; send the archive.

- **An `Xid` line.** If the driver logs `NVRM: Xid ...` the script prints `!!! NVIDIA Xid` in the summary and the report puts it at the top.
  An Xid is the driver reporting a GPU fault (for example 79: the GPU fell off the bus; 13 and 31: a graphics-engine or memory-management
  error) **[expected meaning of these numbers]**. A run with an Xid is a finding even if every step passed.
- A **FAIL** (not a SKIPPED) in a step that is not RADV-specific: `vkcheck`, `smoke_afr_*`, `smoke_mirror*`, `smoke_plain*`, `smoke_recon*`,
  the deferred present, the xfer variant, full-size handover, `present_probe`. The report's "Differences from the RADV reference run"
  table marks such a step `REVIEW`; a skip the kit explains is marked `expected on this driver`, and a skip the machine explains (no display, no second display device, a missing program) `skipped on this machine`.
- A program that **crashes or hangs** (the step says `exit 134`, `SIGSEGV`, `TIMEOUT`).
- `verify_mismatch` above 0, `handover_fail` above 0, `MIRROR_B_DEGRADED`, `AFR_OFF` with a reason: the frames the second device made were
  wrong, or AFR switched itself off. These are what the layer exists to catch.
- `vkcheck` listing no NVIDIA device, or the layer not loading (`no layer log`): tell us what `vulkaninfo --summary` says.
- Anything the kit calls `UNEXPLAINED`.

## 6. Undo everything

```
cd ~/wdb-<version>-x86_64 && ./uninstall.sh     # removes the layer manifest and library (~/.local/share/vulkan/implicit_layer.d/VkLayer_wdb_afr.json, ~/.local/lib/wdb)
cd ~ && rm -rf wdb-<version>-x86_64 wdb-<version>-x86_64.tar.gz
rm -rf ~/wdb-logs                                # after you have sent the archives
```

If you added a Steam launch option for a game, remove it (Steam, the game, Properties, General, Launch Options). The layer does nothing
unless a program is started with `WDB_ENABLE=1`, so even before uninstalling nothing about your normal use of the machine changes.
The packages in section 1 are ordinary system packages; keep them or remove them with `sudo pacman -Rns vulkan-tools` (the others you
probably want anyway). The kit changes no driver setting, no kernel parameter and no file outside `~/.local`, `~/wdb-logs` and its own directory.

## 7. If something goes wrong

- `./run_stage2.sh` says `no discrete GPU detected` or the driver line says `other` / `unknown`: send `~/wdb-logs/<run>/facts.txt` and the output of
  `lspci -nn | grep -iE 'vga|3d|display'` and `vulkaninfo --summary`.
- A run stopped with Ctrl-C or a crash: run `--finish` on its directory anyway; the partial archive is useful.
- The machine freezes or the screen goes black: reboot, then send `journalctl -k -b -1 | grep -iE 'nvrm|xid'` together with the archive.
