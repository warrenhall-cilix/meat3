# Stage 1 runbook (mirror mode, one RX 9070 XT)

Goal: prove that mirror mode works on RADV on this machine before Darktide, then run Darktide with a reduced memory
budget (no mirror), then with mirror. On one card the same GPU is both A (what the game uses) and B (the mirror). The two
share one GPU address space (topology `SameShared`), so B only records (`b_exec=record_only`): it receives every call but
does not execute command buffers. You need no compiler and no root. Everything ends up in one directory, then one
`.tar.gz`.

The kit also carries the Stage 0 kit unchanged (`run_stage0.sh`, `RECON_RUNBOOK.md`); its runs can be done in the same
session (section 3).

## 1. Automatic part (about 5-15 minutes)

    tar xzf wdb-<version>-x86_64.tar.gz
    cd wdb-<version>-x86_64
    ./run_stage1.sh

Close games first and stay logged in to the desktop (some steps open a window). The script prints a run directory,
`~/wdb-logs/stage1-<host>-<YYYYmmdd-HHMMSS>/` (called `<rundir>` below), runs the steps below one after the other (each
has a hard time limit; a failure or timeout never stops the others), writes `<rundir>/summary.txt` and archives the
directory. Wait for the final "Run directory archived" line. A step's full output is in `<rundir>/step-<name>.log`.
Ctrl-C stops the running step at once, records `INTERRUPTED` in `summary.txt` and still archives what was collected.

Unpack the kit under your home directory, in a path without spaces. Steam's pressure-vessel container (where Proton and
the game run) only sees `$HOME`, and the launch lines below point into the kit (`MANGOHUD_CONFIGFILE`, `gpu_log.sh`).
The script warns at the start when the kit path has spaces or lies outside `$HOME`, and `vkcheck_pv` is skipped
("kit at <path> not visible in pressure-vessel; unpack under $HOME") when the container cannot see the kit's `bin/`.

GPU mode: the **discrete** AMD GPUs counted from `/sys/bus/pci/devices` exactly as `run_stage0.sh` does, and printed at the
top (`gpu_mode:` in `summary.txt`). Discrete or integrated is decided from sysfs in this order: (1) the parent PCI
bridge (`readlink -f` of the device): a vendor-0x1002 PCIe switch port (class 0x0604xx) is discrete, a vendor-0x1022 bridge on bus 00 (the Raphael iGPU sits
behind `0000:00:08.1`) or a device on bus 00 is integrated; (2) a list of APU device IDs (0x164e Raphael, 0x13c0, 0x15bf / 0x15c8 Phoenix, 0x1681, 0x1638, ...);
(3) only as a fallback, `mem_info_vram_total` below `WDB_DISCRETE_MIN_VRAM_MIB` (default 6144; a non-numeric value is replaced by the default with a WARN), so a
generous 8 or 16 GiB UMA carve-out does not make the iGPU look discrete. `boot_vga` is not used, because it names the iGPU when that is the primary display. A
pre-RDNA card plugged straight into the CPU's root port would read as integrated by rule 1 (the 9070 XT has its own switch port). An enabled iGPU is logged as `igpu present: <bdf>` and neither makes the
mode `dual` nor un-skips the two-GPU steps. With no discrete AMD GPU only the inventory, install and kernel-log steps run.
On a two-card machine this kit still mirrors one card onto itself. Whenever more than one AMD display device is present the
kit passes `WDB_GPU_A=<bdf of the discrete card>` in every launch line (see "Choosing GPU A" below).

| Step | What it does | What it proves |
|---|---|---|
| `recon` | Stage 0 hardware/software inventory (`collect_recon.sh`) | Kernel, Mesa, firmware, PCIe and IOMMU facts for the diagnosis |
| `install` | `install.sh`, then checks the manifest and library | The layer is installed for this user |
| `vkcheck_host` | `vkcheck` with `WDB_MODE=mirror WDB_TEST_SAME_DEVICE=1` | The layer loads and device B comes up through RADV's ICD on the host. `vkcheck-host/mirror-lines.txt` holds `MIRROR_ICD`, `MIRROR_ICD_DIAG`, `MIRROR_TOPOLOGY`, `MIRROR_DIRTY`. When vkcheck itself dies on a signal (exit 134: glibc `free(): invalid size` / `invalid pointer` during `exit()` on the first RADV run; the status is kept even when the mirror judge also fails), `abort_controls` re-runs it 3 times, round-robin, in six configurations, each setting MangoHud explicitly (`MANGOHUD=1`, or `MANGOHUD` unset plus `DISABLE_MANGOHUD=1`): `wdb+mh`, `wdb`, `mh` (no WDB), `none`, `wdb+noprobe` (`WDB_TEST_MEM=no_probe`: the host-pointer and dma-buf probes skipped) and `wdb+malloccheck` (`GLIBC_TUNABLES=glibc.malloc.check=3 MALLOC_CHECK_=3`, with glibc's `libc_malloc_debug.so.0` preloaded when present, without which glibc 2.34 and later ignore both). It notes `abort_controls: wdb+mh=… wdb=… mh=… none=… wdb+noprobe=… wdb+malloccheck=…` (`hang`: killed by the 20 s watchdog; `budget`: not run, the step's time was used up); `vkcheck-abort/<cfg>-backtrace.txt` holds the coredumpctl record of each configuration's first abort. The abort comes after the loader printed "Unloading layer library" for every layer, but that does not mean WDB's code was gone: the layer's thread-local `Arena` has a destructor (registered through `__cxa_thread_atexit_impl`), so glibc keeps the library mapped and `Arena::release_all()` makes the first `free()` calls in `exit()`. A backtrace through it is ambiguous: culprit, or the first victim of earlier heap damage |
| `vkcheck_pv` | The same inside Steam's pressure-vessel (sniper) | The same where Proton runs: the ICD path and the dirty-page backend found here are what Darktide gets |
| `icd_bringup` | Brings device B up directly (no layer), runs the topology probes, one fenced submit on B | B bring-up, BDA capture/replay, VA layout and dma-buf/host-pointer behaviour on RADV, separated from the layer's own code |
| `smoke_plain` | `wdb_smoke --scenario all`, no layer | The scenarios themselves pass on RADV (a failure here is not WDB's) |
| `smoke_recon` | The same with `WDB_MODE=recon` | Recon pass-through is transparent on RADV |
| `smoke_mirror` | The same with `WDB_MODE=mirror WDB_TEST_SAME_DEVICE=1 WDB_VERIFY=1` | What Darktide will get: B records everything (`record_only`), host-visible memory is mapped directly from A (`direct_a`), results on A stay correct |
| `smoke_mirror_full` | The same with `WDB_TEST_B_EXEC=full`, every scenario except `bda` | B really executes the work on RADV: wrapping, descriptors, sync, queries, host memory through shadows and dirty tracking, with `WDB_VERIFY` comparing B's results with A's |
| `smoke_mirror_iso` | `wdb_smoke` with `WDB_TEST_ISOLATE=got` (one card, B gets its own VM): all scenarios **including `bda`**, `WDB_VERIFY=1 WDB_TEST_MEM=no_shared`, then the same under `WDB_DIRTY=fullcopy` and `uffd_sync`, plus windowed `bda,present` and `icd_bringup` with `got` | The only pre-two-card hardware test of the shadow path and B-side BDA replay on RADV. When the GOT patch isolates B (`MIRROR_ISOLATE result=ok`, `topology=SameIso`), B executes every scenario and host memory goes through shadows + dirty tracking, with `WDB_VERIFY` comparing B against A (per layer log, the isolation verdict: `result=ok`, `SameIso`, `b_exec=full`, 0 verify mismatches; over the run, the activity verdict: `b_submits>0`, `shadow_allocs>0`, `diff_bytes>0`, `VERIFY_OK`). Both verdicts are printed apart (`iso <run>: isolation=ok activity=...`): an activity FAIL with `isolation=ok` means the shadow path did not engage, not that isolation failed. The GOT core is implemented (`docs/WP12_GOT_CORE.md`), so any fallback, `no_slot` included, is a FAIL that skips the fullcopy / uffd_sync / windowed iso runs and prints its reason and detail; so is `noop`. `icd_bringup` with `got` (run with `WDB_DISABLE=1`, without the layer environment) must report `result=ok` and exit 0 (it fails itself when isolation says ok without an exact BDA replay). The outcomes table prints `isolate=<result>:<reason>` next to the topology, so a fallback run's probe-derived `vm_isolated` is not read as isolation |
| `chaos_report` | Optional, only when two or more AMD display devices (the iGPU counts) are present: `wdb_smoke compute,fences` with `WDB_TEST_CHAOS=1 WDB_GPU_A=<bdf> WDB_GPU_B=<iGPU bdf>` (`WDB_MIRROR_STRICT` unset), plus `vulkaninfo --json` of exactly A and B (found through `vulkaninfo --summary` by PCI vendor / device ID) | The A/B difference report on this machine: `chaos_report/chaos-lines.txt` holds `MIRROR_CHAOS`, the `CHAOS_DIFF` records and `CHAOS_DIFF_SUMMARY`; `chaos_report/vulkaninfo-json*/` the raw Vulkan properties. Skipped (with the reason) on a one-GPU machine. Report only: B does not execute (M1c) |
| `smoke_*_win` | The windowed parts (`bda`, `present`; `present` only for the full variant) of the four runs above | Swapchain acquire/present through the layer. Skipped (with the reason) when no display is set |
| `vkcube_mirror` | `vkcube --c 600` in mirror | A real presenting application for 600 frames. Skipped when vkcube (package `vulkan-tools`) or a display is missing |
| `shadow_uffd` | `bin/mem_shadow` (mirror, `WDB_TEST_SAME_DEVICE=1 WDB_TEST_MEM=shadow`, B `record_only`; since 2026-11-17 `shadow` caps the shared rungs in the layer, and mem_shadow adds `no_shared` as well: on the first RADV run the dma-buf probe passed, the ceiling was `dmabuf` and every allocation was shared instead of shadowed. `MIRROR_MEM_INIT ... no_shared=1` and `shadow_allocs>0` show the shadow path was taken) in its default, `gpu_half`, `dirty_init`, `gpu_first` and `never_mapped` modes under `WDB_DIRTY=uffd_async`, `uffd_sync` and `fullcopy`, on the host and, when the kit is visible there, inside pressure-vessel (sniper) when the kit is visible there and a `vkcheck` there shows the loader inserting the WDB layer (else skipped with the reason; `shadow_uffd/pv-vkcheck.out`); 90 s per run (`result=TIMEOUT(90s)` when killed); 256 MiB extra allocation for the zeroing time. Results in `shadow_uffd/results.txt`, logs per run in `shadow_uffd/<host|pv>/` | The twin-diff write-back (WP11a) is byte-exact on A with the dirty backends this kernel really offers (userfaultfd cannot be tested in CI's Docker): a GPU write next to a CPU write in one page survives (`gpu_half`), a shadow's real memory starts identical to it (`dirty_init`), what the GPU wrote before the first map stays on A (`gpu_first`), a freed never-mapped shadow leaves the tracker so a new shadow at its address keeps its writes (`never_mapped`; matters under uffd_sync), and which backend each request actually got |
| `kernel` | `dmesg` (via `sudo -n` when it needs no password, else unprivileged when the kernel allows it; which one is recorded) filtered for `amdgpu`, and `journalctl -k` since the start of the run | GPU resets, page faults, VM faults or ring timeouts during the steps |

**Warning (ruling 62):** the one-card isolation mode `WDB_TEST_ISOLATE=got` reset two machines on 2026-11-20 (the reference machine's RX 9070 XT at about 03:07 UTC, the owner's integrated Radeon 610M at 03:30:25 UTC). Run it only attended, on a machine whose owner agrees. `run_stage1.sh` runs `smoke_mirror_iso` only when started with `--with-isolation`; without it the step is SKIPPED with that reason.

Why `bda` is excluded from the full-execution run: on one card A and B live in one GPU virtual address space, and the
driver refuses to place B's buffers at A's captured addresses (`bda_replay_b=no`). The `bda` scenario's shaders write
through raw device addresses taken from A's buffers (push constants and a pointer table). Executed on B, the same command
buffer writes through those addresses too, i.e. into A's buffers, racing A's own work and corrupting its results. That is
exactly why the layer runs B `record_only` here (decision D2). The other scenarios bind B's own buffers through
descriptors and never dereference a raw address, so B executing them is safe. The script builds the list from
`wdb_smoke --list` minus `bda` and records it in `summary.txt`.

### summary.txt

A table of the steps (`ok`, `FAIL`, `TIMEOUT`, `SKIPPED` with the reason, `INTERRUPTED` after Ctrl-C), then "RADV-sensitive outcomes" per run:
- `b_bringup`: `ok` (with the identity `match`), or the `MIRROR_FALLBACK` reason; for `icd_bringup` its `b_submit`
  result (or the `ICD_BRINGUP_ERROR` code, vk result and detail), with the ICD path, build-id and topology fields below
  taken from its result line;
- `icd_path`, `build_id`: which RADV `.so` B was brought up from (the same file A uses, found loaded in the process);
- `topology`, `vm_isolated` (and what it was decided from), `bda_replay_b`, `b_exec`, `host_rung`;
- `host_rung_ceiling` and its `basis` (`b_record_only` means direct_a: no shadows), `dirty_tracking`;
- `dirty_backend` and why: the requested backend, the flavour, the kernel and the backends tried (uffd_async, uffd_sync,
  fullcopy) - the pressure-vessel line matters most. Under `direct_a` (every one-card run except `smoke_mirror_full`) it
  is `none`: no tracker and no userfaultfd is created in the process. The uffd availability inside pressure-vessel is
  then measured by `run_stage0.sh` (`uffd_probe`, step `uffd_pv`);
- "shadow write-back on this kernel": one line per `shadow_uffd` run: where (`host` / `pv`), the requested and the selected backend (a uffd request that fell back shows `fullcopy`), the mode, `PASS` / `FAIL` / `TIMEOUT(90s)`, `gpu_lost` (GPU-written bytes the write-back overwrote), `cpu_lost` (CPU writes missing on A), `garbage` (`dirty_init` / `gpu_first`: 0xA5 initial garbage the GPU read back), `diff_bytes`, `scan_us` / `diff_us`, `init_zero_us_max` (the slowest A+B zeroing of one shadow) and `shadow_allocs` (allocations the layer shadowed: 0 means the shadow path was not taken and the run proves nothing, which mem_shadow reports as FAIL);
- every wdb_smoke result line, with each failed or skipped scenario and its reason.

## 2. Darktide sessions

`run_stage1.sh` prints these launch options with `<rundir>` and `<kit>` filled in (also saved as `<rundir>/NEXT_STEPS.txt`).
Steam > Darktide > Properties > General > Launch Options, one line. Before each run start the GPU logger in a terminal
and stop it with Ctrl-C after quitting the game:

    <kit>/bin/gpu_log.sh <rundir>/<run directory>

The snippets below show `WDB_GPU_A=<bdf>`; the printed lines have your card's address in it, or no `WDB_GPU_A` at all on a
one-GPU machine.

### Choosing GPU A (`WDB_GPU_A`)

With one discrete GPU the layer picks A by itself, even when the CPU's iGPU is the boot display device: without
`WDB_GPU_A` it takes the only discrete GPU the application sees (`MIRROR_GPU_SELECT how=only_discrete` in the log). With
**two or more discrete cards** it takes the `boot_vga` one if that is among them, else the lowest PCI address, and logs a
WARN naming the candidates: name A explicitly there. Older layer builds (before the `MIRROR_GPU_SELECT` line) used the
`boot_vga` device, which is the iGPU when the BIOS makes it the primary display, so keep `WDB_GPU_A` with those. The kit
does this for you: when it finds more than one AMD display device it prints
`gpu_a: <bdf>` in `summary.txt` (the discrete device with the most VRAM), and every launch line it runs or prints carries `WDB_GPU_A=<bdf>`. To find it yourself:

    lspci -nn -d 1002:

Take the address of the `VGA compatible controller` that is the RX 9070 XT (the `1002:7550` one), e.g. `03:00.0`, and set
`WDB_GPU_A=0000:03:00.0` (the domain `0000:` is optional). The iGPU shows as `1002:164e`. An enabled iGPU is logged by the kit
as `igpu present: <bdf>` and never counts as a GPU for the GPU mode or for the two-GPU steps.

### M0: budget check, no mirror (do this first)

Recon mode with the memory budget the game sees reduced to 50%, as mirror mode will show it (owner note 5). Nothing is
mirrored; this only answers "does Darktide run with half the VRAM reported".

    WDB_ENABLE=1 WDB_GPU_A=<bdf> WDB_MODE=recon WDB_HUD=compact WDB_BUDGET_PCT=50 WDB_PROCESS=Darktide.exe WDB_LOG_DIR=<rundir>/m0-budget50 AMD_VULKAN_ICD=RADV MANGOHUD=1 MANGOHUD_CONFIGFILE=<kit>/bin/MangoHud-wdb.conf MANGOHUD_CONFIG=read_cfg,output_folder=<rundir>/m0-budget50,log_duration=180,autostart_log=1 PROTON_LOG=1 PROTON_LOG_DIR=<rundir>/m0-budget50 VKD3D_DEBUG=warn %command%

Reach the Mourningstar and play 2 minutes. If the game refuses to start, crashes, warns about video memory or misbehaves,
retry at 75% and write what happened into `<rundir>/notes.txt`:

    WDB_ENABLE=1 WDB_GPU_A=<bdf> WDB_MODE=recon WDB_HUD=compact WDB_BUDGET_PCT=75 WDB_PROCESS=Darktide.exe WDB_LOG_DIR=<rundir>/m0-budget75 AMD_VULKAN_ICD=RADV MANGOHUD=1 MANGOHUD_CONFIGFILE=<kit>/bin/MangoHud-wdb.conf MANGOHUD_CONFIG=read_cfg,output_folder=<rundir>/m0-budget75,log_duration=180,autostart_log=1 PROTON_LOG=1 PROTON_LOG_DIR=<rundir>/m0-budget75 VKD3D_DEBUG=warn %command%

The layer log records what the game was shown (`BUDGET src=props|budget` lines: real and scaled heap sizes and budgets).

### M1: mirror

Use `WDB_BUDGET_PCT=50`, or 75 if M0 needed it. In the game set textures to LOW. Play 10 minutes: the Mourningstar hub, then
a Psykhanium session.

    WDB_ENABLE=1 WDB_GPU_A=<bdf> WDB_MODE=mirror WDB_TEST_SAME_DEVICE=1 WDB_HUD=compact WDB_BUDGET_PCT=50 WDB_RECON=1 WDB_VERIFY=1 WDB_PROCESS=Darktide.exe WDB_LOG_DIR=<rundir>/m1-mirror AMD_VULKAN_ICD=RADV MANGOHUD=1 MANGOHUD_CONFIGFILE=<kit>/bin/MangoHud-wdb.conf MANGOHUD_CONFIG=read_cfg,output_folder=<rundir>/m1-mirror,log_duration=600,autostart_log=1 PROTON_LOG=1 PROTON_LOG_DIR=<rundir>/m1-mirror VKD3D_DEBUG=warn %command%

Expected: about 0.4-0.55x the M0 frame rate (every call is made twice on one GPU), no hangs. `WDB_RECON=1` adds the recon
log on top of mirror; `WDB_VERIFY=1` is cheap here (B executes nothing, so there is nothing to compare). A hang, a crash,
a black screen or a big stutter is the interesting result: note the time and what you were doing.

### M2 (optional): does B ever fail?

M1 with `WDB_B_FAIL=lost` (by default a failing B is switched off and the game carries on on A; with `lost` the game stops
with a device-lost error instead, so a B failure cannot go unnoticed):

    WDB_ENABLE=1 WDB_GPU_A=<bdf> WDB_MODE=mirror WDB_TEST_SAME_DEVICE=1 WDB_HUD=compact WDB_BUDGET_PCT=50 WDB_RECON=1 WDB_VERIFY=1 WDB_B_FAIL=lost WDB_PROCESS=Darktide.exe WDB_LOG_DIR=<rundir>/m2-blost AMD_VULKAN_ICD=RADV MANGOHUD=1 MANGOHUD_CONFIGFILE=<kit>/bin/MangoHud-wdb.conf MANGOHUD_CONFIG=read_cfg,output_folder=<rundir>/m2-blost,log_duration=600,autostart_log=1 PROTON_LOG=1 PROTON_LOG_DIR=<rundir>/m2-blost VKD3D_DEBUG=warn %command%

### M3 (optional): isolated mirror, B really executes (WDB_TEST_ISOLATE=got)

**Warning (ruling 62):** the one-card isolation mode `WDB_TEST_ISOLATE=got` reset two machines on 2026-11-20 (the reference machine's RX 9070 XT at about 03:07 UTC, the owner's integrated Radeon 610M at 03:30:25 UTC). Run it only attended, on a machine whose owner agrees. Game sessions on one card stop at mirror mode M1 (ruling 62 d); M3 is for a later, attended investigation only.

**Optional, and only once `run_stage1.sh`'s `smoke_mirror_iso` step has passed on this machine** (it reports
`MIRROR_ISOLATE result=ok`; the WP12 GOT core is implemented, `docs/WP12_GOT_CORE.md`, but unproven on RADV until then). This gives device B its own kernel VM on the
one card, so B executes Darktide's command buffers for real and host-visible memory goes through shadows + dirty tracking -
the only way to measure the real diff cost of Darktide's upload pattern before the second card arrives. On one card it
roughly doubles GPU work **and** the budget is still halved, so expect well under M1's frame rate and treat it as a
measurement run, not a playable one. Use the budget that worked in M0.

    WDB_ENABLE=1 WDB_GPU_A=<bdf> WDB_MODE=mirror WDB_TEST_SAME_DEVICE=1 WDB_TEST_ISOLATE=got WDB_HUD=compact WDB_BUDGET_PCT=50 WDB_VERIFY=1 WDB_TEST_MEM=no_shared WDB_PROCESS=Darktide.exe WDB_LOG_DIR=<rundir>/m3-iso AMD_VULKAN_ICD=RADV MANGOHUD=1 MANGOHUD_CONFIGFILE=<kit>/bin/MangoHud-wdb.conf MANGOHUD_CONFIG=read_cfg,output_folder=<rundir>/m3-iso,log_duration=300,autostart_log=1 PROTON_LOG=1 PROTON_LOG_DIR=<rundir>/m3-iso VKD3D_DEBUG=warn %command%

Check `m3-iso`'s layer log for `MIRROR_ISOLATE mode=got result=ok` and `topology=SameIso`; if it says `result=fallback`, B
ran `record_only` as usual (the `reason` and `detail` say why) and M3 adds nothing over M1. A hang, a black screen, a
`VERIFY_MISMATCH` or a GPU reset in dmesg is the interesting result - note the time and what you were doing.

### M1c (optional): chaos report-only run (the iGPU as B)

Chaos mode (`WDB_TEST_CHAOS=1`, `docs/DESIGN.md` "Chaos mode") makes the CPU's iGPU (Raphael, `0x164e`, RDNA2, UMA) device B so
that the layer can be tested against hardware that is not identical to A. In this build it only **reports**: it logs one
`MIRROR_CHAOS` line and every difference between the RX 9070 XT and the iGPU (`CHAOS_DIFF` lines and a `CHAOS_DIFF_SUMMARY`),
then runs the game on A alone (`MIRROR_FALLBACK ... reason=chaos_report_only`). B is never created, so the game runs as in
M0. The report is the result; send it back so the later chaos work packages (memory-type map, queue map, feature
intersection) are built on real data.

**BIOS** (the iGPU is usually off or auto when a discrete card is fitted):

- iGPU / Integrated Graphics: Enabled (or Force), not Auto.
- Primary display: PEG / PCIe (the discrete card), so the 9070 XT stays the boot display. If the iGPU is the primary display
  the layer refuses to run chaos without `WDB_GPU_A` (`chaos_a_integrated`), which is why the launch line names A.
- UMA frame buffer size: 2-4 GB (the iGPU's "VRAM" is this carve-out of system RAM; the kit tells the iGPU from the card by
  `mem_info_vram_total`, below 6 GiB is integrated).
- The monitor stays on the 9070 XT.

**Check the machine** (nothing here needs the layer):

    lspci -nn -d 1002:                       # two display controllers: the 9070 XT (e.g. 1002:7550) and the iGPU (1002:164e)
    grep . /sys/bus/pci/devices/*/boot_vga   # which device the firmware made primary (1 = boot_vga)
    ls /dev/dri                              # card0 card1 renderD128 renderD129
    vulkaninfo --summary                     # both GPUs on the host: the 9070 XT as DISCRETE_GPU, the iGPU as INTEGRATED_GPU
    ~/.local/share/Steam/steamapps/common/SteamLinuxRuntime_sniper/run -- vulkaninfo --summary   # the same inside pressure-vessel

If the second command is missing from the sniper output, Steam's container does not see the iGPU: note it in `notes.txt`.

**Capture both devices' Vulkan properties** into the run's logs folder (`<rundir>/m1c-chaos`; `--json=N` writes
`VP_VULKANINFO_<device>.json` into the current directory, N is the device index of `vulkaninfo --summary`):

    mkdir -p <rundir>/m1c-chaos/vulkaninfo-json0 <rundir>/m1c-chaos/vulkaninfo-json1
    (cd <rundir>/m1c-chaos/vulkaninfo-json0 && vulkaninfo --json=0 > stdout.txt)
    (cd <rundir>/m1c-chaos/vulkaninfo-json1 && vulkaninfo --json=1 > stdout.txt)

**The run** (a short one is enough: the report is written when the game creates its Vulkan instance). `<bdf>` is the 9070 XT's:

    WDB_ENABLE=1 WDB_GPU_A=<bdf> WDB_MODE=mirror WDB_TEST_CHAOS=1 WDB_PROCESS=Darktide.exe WDB_LOG_DIR=<rundir>/m1c-chaos AMD_VULKAN_ICD=RADV MANGOHUD=1 MANGOHUD_CONFIGFILE=<kit>/bin/MangoHud-wdb.conf MANGOHUD_CONFIG=read_cfg,output_folder=<rundir>/m1c-chaos,log_duration=120,autostart_log=1 PROTON_LOG=1 PROTON_LOG_DIR=<rundir>/m1c-chaos VKD3D_DEBUG=warn %command%

Reach the Mourningstar, play a minute, quit. Do not add `WDB_TEST_SAME_DEVICE=1` (it conflicts: `chaos_conflict`).

**Read the result** in `<rundir>/m1c-chaos/layer-*.log`:

    grep -h ' MIRROR_CHAOS ' <rundir>/m1c-chaos/layer-*.log       # the pair and the compare_identity diff
    grep -h ' CHAOS_DIFF' <rundir>/m1c-chaos/layer-*.log          # one record per difference, then CHAOS_DIFF_SUMMARY
    grep -h ' MIRROR_FALLBACK ' <rundir>/m1c-chaos/layer-*.log    # expected: none (chaos exec: B executes)

Expected: `MIRROR_CHAOS` with `policy=exec` (chaos exec, `docs/CHAOS_EXEC.md`: the iGPU is created as B and executes; before chaos exec
`policy=report` and `reason=chaos_report_only`), a few hundred `CHAOS_DIFF` records, written once per process (the other instances of the game add only a `MIRROR_CHAOS ... report=already_logged` line each) (the iGPU lacks features, has other queue
families, one memory heap in system RAM, other limits and format support), the `MIRROR_CHAOS_MAP` / `MIRROR_CHAOS_INTERSECT` lines, and
`MIRROR_TOPOLOGY ... hetero=1`. Other reasons say
what to fix: `chaos_no_b` (the ICD sees no second device: the iGPU is off, or Steam's runtime does not see it),
`chaos_ambiguous_b` (more than two devices: set `WDB_GPU_B=<iGPU bdf>`), `chaos_a_integrated` (A is not a discrete GPU: set
`WDB_GPU_A`). `run_stage1.sh` runs the same thing automatically as the `chaos_report` step when it finds a second AMD device
(wdb_smoke compute and fences with the report, plus both `vulkaninfo --json` files, in `<rundir>/chaos_report/`).

## 3. Stage 0 runs in the same session

The Stage 0 Darktide runs (`RECON_RUNBOOK.md`, runs 1-3) can be done in the same sitting. Either run `./run_stage0.sh`
(its own run directory and tarball), or take its launch lines and point `WDB_LOG_DIR`, `output_folder` and
`PROTON_LOG_DIR` at `<rundir>/run1-baseline`, `<rundir>/run2-hide` and `<rundir>/run3-cmds` (created already), so the
Stage 1 `--finish` collects them as well.

## 4. Finish and what to send back

    ./run_stage1.sh --finish <rundir>

It copies a stray `~/steam-1361210.log`, lists the layer logs that belong to the game (`process filter: ACTIVE`), collects
the kernel log again (now covering the game sessions), runs `log2summary.py` over every layer log when `python3` exists
(`<rundir>/SUMMARY.md`), appends the game outcomes (budget seen, topology, final `MIRROR_STATS`, B failures) to
`summary.txt`, re-creates `~/wdb-logs/<dirname>.tar.gz` and prints "SEND THIS FILE BACK: ...". Send that one file, plus a
line on what you saw if `notes.txt` does not say it.

## 5. Uninstall

Remove the launch options from Darktide (without `WDB_ENABLE=1` the layer does nothing anyway), then

    ./uninstall.sh

removes the layer library and its manifest. The logs in `~/wdb-logs/` are yours to delete.

## What a good run looks like

Reference: the first real Stage 1 run, on the RX 9070 XT machine, 2026-11-17 (kit `wdb 943407b`, RADV, Mesa 26.2.4, kernel
7.2.9; one discrete card, the CPU's iGPU also present). Every step but one was `ok`:

```
vkcheck_host           ok  layer inserted;mirror engaged: topology=SameShared dirty=uffd_async;
vkcheck_pv             ok  sniper: ...SteamLinuxRuntime_sniper;home_shared=yes;kit_visible=yes;layer inserted;mirror engaged: topology=SameShared dirty=uffd_async;
icd_bringup            ok  ICD_BRINGUP icd_path=/usr/lib/libvulkan_radeon.so iface=7 ... topology=SameShared host_rung=direct_a b_exec=record_only ...
smoke_plain            ok  SMOKE_RESULT pass=15 fail=0 skip=1;
smoke_mirror           ok  SMOKE_RESULT pass=15 fail=0 skip=1;
smoke_mirror_full      ok  ... (bda excluded: shared VM);SMOKE_RESULT pass=16 fail=0 skip=5;
smoke_mirror_win       ok  SMOKE_RESULT pass=2 fail=0 skip=0;
smoke_mirror_iso       FAIL  ... isolation fallback reason=no_slot (GOT core not implemented yet); remaining iso runs skipped;
vkcube_mirror          ok  b_state=healthy b_exec=full a_submits=601 b_submits=1201;
shadow_uffd            ok  host: 0 failed of 15;pressure-vessel: 0 failed;
```

What to compare:

- Topology `SameShared` and `b_bringup=ok (match=ok)` for both the host and the pressure-vessel run, with the same
  `icd_path` build-id in both (`ef8fecd5...` on that machine); `dirty_backend=uffd_async` with `host_rung=dmabuf` in the
  full-execution run, and `direct_a` / `dirty_backend=none` in the `record_only` runs.
- `skip=1` in the non-windowed runs is the `present` scenario ("windowed only"); the `-win` runs cover it.
- `shadow_uffd`: all 15 host and all 15 pressure-vessel cells `PASS` (three back ends, `uffd_async`, `uffd_sync` and
  `fullcopy`, times five modes), with `gpu_lost=0`, `cpu_lost=0` and `garbage=0` wherever they are printed, and
  `shadow_allocs` of 3, 4 or 68 (never 0).
- `vkcube_mirror`: `b_state=healthy`, B submitting twice as often as A in the count (`b_submits=1201`, `a_submits=601`).
- **`smoke_mirror_iso` failed in the reference run (kit `943407b`, before the GOT core).** The expected isolation outcome while the GOT
  core was a stub (`docs/WP12_GOT_CORE.md`) is `fallback:no_slot` with an `icd_bringup` result line; the kit accepts that.
  In the reference run the step failed anyway because `icd_bringup` under `WDB_TEST_ISOLATE=got` printed `ICD_BRINGUP FAIL
  WDB_GPU_A matches no physical device vk=0` ("FAIL: icd_bringup (iso) printed no result line"), while the same check
  without isolation passed. Do not treat this as expected: report any `ICD_BRINGUP FAIL`, and report a different failure in
  this step as a regression. The cause was later traced (`DESIGN.md`, "2026-11-17, WP12 GOT core"): the iso runs'
  `WDB_ENABLE=1` loaded the layer into `icd_bringup`. The kit now runs that check with `WDB_DISABLE=1`, and with the GOT core
  implemented `no_slot` is a FAIL (see the `smoke_mirror_iso` row above), so this reference line will not recur as shown.
- The `chaos_report` step names the CPU's iGPU as the second device (`MIRROR_CHAOS ... policy=report`); B did not execute
  there (that reference run predates chaos exec, where it is `policy=exec` and B executes).
- The `hud_pv` step's `HUD_SWAPCHAIN` line shows `extent=2560x2` (the windowed smoke test's window), which is why its
  present costs are not those of a game window. (`vkcube` windows are 500x500.)

## What one card cannot prove

- B executing the game's work: in `SameShared` B only records, so nothing about B's rendering of Darktide is tested. The
  full-execution smoke run covers B executing simple work, without device addresses.
- Anything cross-card: dma-buf / P2P between two GPUs, address identity of BDA replay on distinct hardware, per-card
  device loss, ReBAR differences between cards, two-card throughput.
- The host-memory shadows under a game: on one card `direct_a` maps A's memory directly (no shadows, no dirty-page copies).
  Their cost and correctness in a game wait for the second card; the smoke run with `WDB_TEST_B_EXEC=full` covers them in
  small.
- Frame pacing of AFR (Stage 2).
- Anything about B executing on different hardware: chaos mode (M1c) only reports the differences; B does not execute
  until the chaos work packages that map memory types, queues and features exist (`docs/DESIGN.md` "Chaos mode").

## Troubleshooting

- `vkcheck_pv` SKIPPED: Steam's `SteamLinuxRuntime_sniper` is not installed (it is fetched the first time a Proton game
  needs it). Launch Darktide once, then re-run.
- `vkcheck_*` FAIL with `fallback: ...`: device B could not be brought up; the reason (`MIRROR_FALLBACK`, `MIRROR_ICD
  match=...`) is in `summary.txt` and `vkcheck-*/mirror-lines.txt`. The game would then run without B (pass-through).
- `smoke_*_win` and `vkcube_mirror` SKIPPED: run the script from a terminal inside the desktop session (it needs `DISPLAY`
  or `WAYLAND_DISPLAY`).
- The `kernel` step says `dmesg: not permitted`: the kernel restricts dmesg to root and sudo wants a password; nothing to do,
  `journalctl -k` usually still works for members of the `wheel`/`adm`/`systemd-journal` groups.
