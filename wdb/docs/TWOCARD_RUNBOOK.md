# Stage 3 runbook (two RX 9070 XT cards)

Goal: the first measurements with two physical cards, taken with one command and a few game sessions. The two cards will each be
on a PCIe 5.0 x8 link from the CPU (ASRock X870 Taichi Creator). The kit answers, in this order, whether the machine is what we
think it is (links, ReBAR, which card drives the display), whether memory and addresses can cross between the cards (peer-to-peer or
a bounce through host memory and how fast, buffer-device-address replay on B, the shadow path), whether mirror mode really runs on
two address spaces (`topology=TwoCard`, `b_exec=full`, the `bda` scenario), whether AFR is exact and routes frames correctly across
the cards, how long the handover of a full-size frame takes, and then what the game does. You need no compiler and no root.
Everything ends up in one directory, then one `.tar.gz`. Design: `DESIGN.md`, `AFR.md`; the one-card runs this builds on:
`MIRROR_RUNBOOK.md`, `AFR_RUNBOOK.md`. The short ordered list for the day, with the lines each step should print given the
2026-11-18 measurements on the mismatched pair: `TWO_CARD_DAY.md`.

## 0. Before the day

- BIOS: both cards in the CPU slots that split x8/x8, Above 4G Decoding and Resizable BAR on, the monitor on the card that will be A.
  The inventory step reads what the firmware actually did; a card on a chipset slot (x4, Gen4 or lower) is reported as such.
- BIOS: primary video adapter = the slot of the card with the monitor (not the iGPU, not the other card). KWin renders on the
  `boot_vga` device; when that is not A, every windowed frame from A is copied through another GPU and back, and the timings are
  wrong. The kit prints `THE COMPOSITOR IS PROBABLY NOT ON CARD A` and turns the full-size timing gate into WARN. If the BIOS cannot
  do it: `export KWIN_DRM_DEVICES=/dev/dri/by-path/pci-<A>-card` in `~/.config/plasma-workspace/env/kwin.sh`, log out and in.
- Kernel log access, checked once as the tester's user: `journalctl -k -b | head` must show kernel lines (else add the user to
  `systemd-journal` or `adm`), and `ls /var/log/journal` must exist (a persistent journal: without it a hang or reboot loses the
  kernel log of the crashed boot; `sudo mkdir -p /var/log/journal` and reboot once). The kit reports `journal: UNREADABLE` when it
  cannot read it.
- Card B (no monitor) may power down when idle (amdgpu runtime PM, BACO, about 5 s after its last use) and drop its link to
  2.5 GT/s. The kit records `power/control`, `runtime_status`, `power_state` and the link of both cards before every cross-card step
  (`power-before-steps.txt`) and once a second during every monitored step (`<step dir>/util/links.csv`, columns 6 and 7), and
  reports the share of samples at each link speed. No unprivileged way to keep B awake was confirmed: an open render node does not
  (amdgpu takes no runtime-PM reference for it); `amdgpu_top`, which `gpu_log.sh` runs when installed, issues an ioctl every 0.5 s
  and probably does, but that is unverified on this card. To rule it out (optional, needs root, reverts at reboot):
  `echo on | sudo tee /sys/bus/pci/devices/<B's bdf>/power/control`, or boot with `amdgpu.runpm=0`. The gate
  "card B runtime PM (BACO)" says which was done (`WARN` when neither: step starts and first handovers then include B's resume).
- The kit runs on one card, and that is the way to try it first (the dry run described in section 6 was done in a container
  with stand-in tools; no real GPU has run `run_stage3.sh` yet):

      ./run_stage3.sh                 # one card: every two-card step is SKIPPED with its reason; inventory, uffd_probe, kernel log run
      ./run_stage3.sh --rehearse      # one card: the two-card steps run with A and B on the same card (WDB_TEST_SAME_DEVICE=1)

  A rehearsal exercises the kit's own commands, timing and parsing with the real tools. Its verdicts prove nothing about two cards:
  the decision table marks every result `r:` and says so in its first line. `bda_probe` and the `bda` scenario are skipped in a
  rehearsal (one GPU address space; B replaying A's addresses would write into A's buffers).
- Unpack the kit under your home directory, in a path without spaces. Close games first and run from a terminal inside the desktop
  session: the windowed steps need `DISPLAY` or `WAYLAND_DISPLAY`.

## 1. Automatic part (about 5 minutes on two cards: 4 min 24 s on two RX 9070 XT, 2026-11-23, probe_p2p skipped)

    tar xzf wdb-<version>-x86_64.tar.gz
    cd wdb-<version>-x86_64
    ./run_stage3.sh

The script prints a run directory, `~/wdb-logs/stage3-<host>-<YYYYmmdd-HHMMSS>/` (called `<rundir>` below), runs the steps below
one after the other (each is its own process with a hard time limit; a failure or timeout never stops the others), writes
`<rundir>/summary.txt` and archives the directory. A step's full output is in `<rundir>/step-<name>.log`. Ctrl-C stops the running
step at once, records `INTERRUPTED` and still archives what was collected. MangoHud is switched off for the kit's own programs
(`DISABLE_MANGOHUD=1`: MangoHud 0.8.4 crashes at exit in its amdgpu thread, which made passing short programs exit 134); the game
lines of section 3 switch it on again. Where the login environment sets `MANGOHUD=1` (the test machine's does), start the kit as
`DISABLE_MANGOHUD=1 ./run_stage3.sh` and put `DISABLE_MANGOHUD=1` in front of any Vulkan program run by hand without the layer: on
2026-11-23 a plain `vulkaninfo --summary` aborted inside MangoHud after GPU1 (`double free or corruption`). Every `vulkaninfo` the
kit runs sets it itself.

Options: `--single-gpu` (treat the machine as one card), `--rehearse`, `--chaos-pair` (section 5a: a rehearsal on two different GPUs), `--gpu-a <bdf>`, `--gpu-b <bdf>`, `--finish <rundir>`,
`--resume <rundir>`, `--rerun <step>[,<step>] <rundir>`, `--help`; `WDB_STAGE3_SKIP=<step>,<step>` leaves steps out (each gets a `SKIPPED`
row saying so; `--resume` does not count such a row, so a later `--resume` runs that step unless it is skipped again).
**To run one failed or timed-out step again**: `./run_stage3.sh --rerun <step> <rundir>` drops its old row, keeps its old log as
`step-<step>.log.prev`, runs only that step into the same directory and writes the decision table again.

Order: the first thing the kit does after choosing A and B and installing the layer is the **first check**, "is AFR alive on two
cards": `vkcheck_afr` and `afr_alive` (one 5-second pattern-b smoke: every presented frame rendered on B and handed over). It
prints one line, `AFR ON TWO CARDS (first check): ALIVE` (or `NOT ALIVE` / `NOT RUN`), and has its own gate. Then the other AFR steps
and the full-size handover, then the probes, mirror and shadow, and near the end `probe_p2p`, the only step that does real
VRAM-to-VRAM peer DMA between the cards (the riskiest; the console says so before it starts).

**If the machine hangs or reboots during a step**: reboot, then `./run_stage3.sh --resume <rundir>`. The step that was running gets
a `CRASHED` row (a FAIL in every gate that needs it), the kernel log of the crashed boot is collected
(`kernel/journal-kernel-prevboot.txt`, persistent journal needed), and only the steps without a row run, into the same directory.
Before every step that crosses the cards the kit saves the kernel log so far (`kernel/*pre-<step>*`), the PCIe AER counters
(`kernel/aer-pre-<step>.txt`) and follows the kernel log to disk while the step runs (`kernel/live-<step>.txt`). To leave the step
out altogether: `WDB_STAGE3_SKIP=<step> ./run_stage3.sh --resume <rundir>` (or a new run with the same variable).
`--finish <rundir>` also marks a crashed step.

Timed steps (`smoke_afr_big_owner`, the transport rungs' full-size runs, Stage 2's full-size steps) run at the layer's default log
level and without verification: at `WDB_LOG_LEVEL=debug` the layer's pixel scan and the verify compare run inside the handover and
are measured with it. Their verification is a separate, untimed step (`smoke_afr_big_both`, the rungs' verify runs). Transfer speed
is only ever given from exact times (the median `AFR_FRAME total_us`, a DEBUG line, or the layer's `AFR_XFER_BENCH`); the
`handover_us` p50 / p99 are histogram bucket edges and no MB/s is derived from them.
Anything you export from the Stage 2b knob set (`WDB_AFR_PACE`, `WDB_AFR_DEPTH`, ...) reaches every layer step; the kit itself
sets or clears `WDB_ENABLE`, `WDB_MODE`, `WDB_GPU_A`, `WDB_GPU_B`, `WDB_AFR_EXEC`, `WDB_AFR_PATTERN`, `WDB_AFR_VERIFY`, `WDB_VERIFY`
and the testing knobs. `WDB_STAGE3_BIG_ARGS` adds arguments to the full-size scenario's `wdb_smoke` call.

### Choosing A and B

A is the discrete card that drives the display, B the other discrete card. An iGPU never counts (it is listed as `igpu present`).
The kit decides from sysfs, in this order, and writes the reasoning to `summary.txt` and `<rundir>/ab-decision.txt`:

1. `WDB_GPU_A` (or `--gpu-a`) if you set it.
2. Otherwise, among the discrete cards, the one with the most connected display connectors (`/sys/class/drm/card*-*/status`);
3. then the `boot_vga` one; then the one with the most VRAM; then the lowest PCI address.

B is `WDB_GPU_B` (`--gpu-b`), else the other discrete card (the lowest address when there are three). Both are passed to every
layer step and every probe as `WDB_GPU_A=<bdf> WDB_GPU_B=<bdf>`, so an iGPU can never become B by accident. To make the other card
A, run `WDB_GPU_A=<other bdf> ./run_stage3.sh`; find the addresses with `lspci -nn -d 1002:`. Warnings are printed when both cards
have displays attached, when a display is on the iGPU (A is still a discrete card; the compositor copies A's frames), when A or B
is not a discrete card in sysfs and when there are more than two discrete cards.

### The steps

Each step is explained in two lines, then what a pass looks like, what a failure usually means and what to try. "Layer logs" are
`<step dir>/layer-*.log`; the line formats are in `MIRROR_LOG_FORMAT.md` and `AFR.md` sections 4, 6.3 and 7.

**`inventory`** (sysfs only). For each AMD display device: PCI address, IDs, driver, `boot_vga`, VRAM size, the CPU-visible VRAM and
BAR 0 size (ReBAR), the current and maximum link speed and width of the card and of every bridge above it, whether the path is
CPU lanes or goes through the chipset, NUMA node, IOMMU group, connected connectors. Also kernel, command line, Mesa, the kernel
configuration for peer-to-peer DMA (`/proc/config.gz`: `CONFIG_PCI_P2PDMA`, `DMABUF_MOVE_NOTIFY`, `HSA_AMD_P2P`, ...), the IOMMU.
- The link that counts is the SLOT link: the port above the card's own switch (the first bridge that is not a 1002 switch port). On
  RDNA boards the card's own endpoint link sits behind that switch and can read x16 in any slot, so the gates never read it.
  The inventory prints both, and `card_A_link_idle` / `card_B_link_idle` and the table are the slot's.
- Pass: both cards `lanes: cpu`, slot link `32.0 GT/s x8` (on the test machine's X870 board the port itself prints `max ... x8`; an idle card reads lower: the kit re-reads the link while `probe_p2p` and the
  AFR steps run and the table uses that), BAR 0 of 16384 MiB (ReBAR on), `CONFIG_PCI_P2PDMA=y`.
- A card behind the chipset (`lanes: chipset`, `x4`, `8.0 GT/s`) means the slot is not the CPU's: move it, or accept the number as
  the worst case. BAR 0 of 256 MiB means ReBAR is off in the BIOS. `CONFIG_PCI_P2PDMA` unset or unreadable means peer-to-peer
  between the cards cannot engage on this kernel (the bounce route still works); the kernel is the thing to change.

**`choose_ab`**. Prints the decision above and checks that A and B are two different cards and that Vulkan sees two discrete GPUs.
- Pass: two discrete GPUs in `vulkaninfo --summary` (by hand: `DISABLE_MANGOHUD=1 vulkaninfo --summary`). Fail: Vulkan sees fewer than the kernel does: the second card has no usable
  RADV device (power cable, `amdgpu` not bound: `dmesg | grep amdgpu`), or `AMD_VULKAN_ICD` points at one ICD only.

**`probe_bda`** (`bda_probe --count 2000`, two cards only). Allocates with capture/replay flags on A and replays the opaque
addresses on B with B's own allocations in between, proving each address by a shader read on B. Verdict line `BDA_PROBE_VERDICT`.
- Pass: `pass`, `invalid_opaque=0`, `mismatches=0`. This is the gate for replaying the game's buffer addresses on B.
- Fail with `invalid_opaque` > 0: B's address space cannot take A's addresses for part of the allocations; mirror mode's B then stays
  `record_only` for titles that use buffer device addresses (Darktide does). Send the step directory back; do not retry blindly.

**`probe_hostshare`** (`hostshare`). A allocates host-visible system memory exported as a dma-buf; B imports it; data both ways, B's
read bandwidth from the imported memory, and a replay of a BDA-flagged export on B at the same address. Verdict `HOSTSHARE_VERDICT`.
- Pass: `pass`; the note carries `B_reads_A_host_memory_gbps`, `replay_ok` and `same_address`. Expect several GB/s, bounded by the x8 link.
- Fail: dma-buf import across the two cards is refused (`ReBAR`, IOMMU, or a kernel without the export): the layer's shared host
  memory rung falls back to shadowing (`host_rung=shadow` in `MIRROR_TOPOLOGY`), which is slower but still correct.

**`probe_p2p`** (`p2p_bench`, all modes, frames of 2560x1440 RGBA8 and RGBA16F, plus 5120x1440 as reference). Copies a frame from B
to A by three routes: a = B writes into A's VRAM (peer-to-peer write), b = A reads B's VRAM (peer-to-peer read), c = a bounce through
system memory. It infers where the memory really sat (VRAM or host) from usage counters. Verdict `P2P_VERDICT=p2p|sysmem_bounce|fail`.
The kit samples both cards' link speed while it runs and prints a table of megabytes per second and milliseconds per frame per route.
- Pass: `p2p` (VRAM to VRAM engaged) or `sysmem_bounce` (works through host memory). The verdict shows what the bus can do; the
  layer's handover always uses route c (it exports B's cached GTT, not VRAM), so route c's time is the handover's transfer cost.
  Our estimate, not a measurement (`stage2b/background/cross-gpu-transfer.md`): a Gen5 x8 link moves 31.5 GB/s raw, so about
  0.5 ms for a 14.7 MB RGBA8 frame by one hop, about 1 ms or a little more by the bounce (two hops plus the host).
- `unknown_placement`: the numbers stand but the kit could not tell VRAM from host memory; read the throughput. `fail`: see
  `P2P_VERDICT_REASON` in the step log. Peer-to-peer on this card is expected to engage only from the CPU-visible VRAM type, never
  from device-local type 0 (the GFX12 DCC exclusion); mode a or b falling to host placement is therefore normal, not an error.
- A rate far below the link (a few GB/s) with `lanes: cpu`: look at the loaded link in the table (the card may be stuck at Gen1/Gen3
  from a riser or a BIOS setting) and at `kernel/dmesg-pci-auto.txt` for AER lines.

**`probe_uffd`** (`uffd_probe`). Which dirty-page tracking the shadow path can use on this kernel (userfaultfd, `PAGEMAP_SCAN`).
Needs no GPU, so it runs on one card too. Verdict `RECOMMENDED_PATH`. Pass: any path other than `none`; `uffd_async` is the best.

**`recon`**. `collect_recon.sh`: the long hardware and software inventory including `lspci -vvv` (ACS, ASPM, AER capability per
device). Slow, so it runs after the probes. Read `recon/recon.txt` when a probe fails and the cause is not obvious.

**`install`**. `install.sh` and a check of the manifest and library. Fail: the kit is not unpacked under your home directory, or
`~/.local/share/vulkan/implicit_layer.d` is not writable.

**`vkcheck_mirror`**. `vkcheck` with `WDB_MODE=mirror`, A and B named, debug log. The layer must be inserted (loader line) and
`MIRROR_TOPOLOGY` must read `topology=TwoCard b_exec=full bda_replay_b=yes` (`host_rung` and `vm_isolated` are recorded).
- Pass: those three values. `topology=SameShared` means A and B resolved to the same device (check `ab-decision.txt`);
  `b_exec=record_only` or `bda_replay_b=no` means B is not executing on its own address space: the `MIRROR_ICD_DIAG` lines in
  `vkcheck-mirror/mirror-lines.txt` give the probe results (`replay`, `va_overlap`) and `b_exec_reason`. A `MIRROR_FALLBACK` line says
  why B could not be brought up at all.
- Where `bda_replay_b` is judged: only in the steps that exercise buffer device address (`vkcheck_mirror`, `smoke_mirror`,
  `smoke_mirror_win`) and in the gate "address replay across cards". In every other step (all AFR steps, `vkcube_mirror`, `shadow`)
  a `bda_replay_b` other than `yes` is printed as `NOTE:` and recorded, never a FAIL: a replay problem must not hide whether AFR
  works. When the layer did not run its probe at all (`replay=skipped`: the app asked for Vulkan 1.0 or 1.1 without BDA, as vkcube
  does) the step prints `INFO: bda replay not probed` and `bda_replay_b=unknown` is not a two-card result.

**`smoke_mirror`**. Every headless `wdb_smoke` scenario in mirror mode with `WDB_VERIFY=1`, **including `bda`** (it needs two address
spaces, which is why the one-card kits never ran it). A rehearsal omits `bda`.
- Pass: `SMOKE_RESULT` with no failure, topology as above, `VERIFY_MISMATCH` absent, `MIRROR_B_DEGRADED` / `MIRROR_B_LOST` absent,
  `b_submits > 0`. A failed `bda` with the other scenarios passing is the finding that matters most: it is the Darktide case.

**`smoke_mirror_win`** (needs a display). `bda,present,present_static --windowed --frames 120`: the gate named in `DESIGN.md` D6 is
`wdb_smoke --scenario bda --windowed`. Pass and fail as above.

**`shadow`**. `mem_shadow` for every dirty-tracking backend (`uffd_async`, `uffd_sync`, `fullcopy`) times every mode (`default`,
`gpu_half`, `dirty_init`, `gpu_first`, `never_mapped`), with B executing: 15 runs of up to 90 s. The twin-diff write-back of
shadowed host-visible memory must be byte-exact on A, and the layer's own verify compares shadow, A and B.
- Pass: 15 `result=PASS` lines in `shadow/results.txt`, every one with `shadow_allocs` above 0 (0 means the shadow path was never
  taken and the pass means nothing). The pressure-vessel (Steam runtime) repetition of `run_stage1.sh` is not part of this kit.
- `TIMEOUT` or `FAIL` for one backend only: that tracker is unusable here; the layer's `auto` picks the next. `FAIL` for all: send back.

**`vkcube_mirror`**. A real presenting application for 600 frames in mirror mode, judged on the topology and degrade lines as above.
Skipped without `vkcube` (package `vulkan-tools`) or a display.

**`vkcheck_afr`**. `vkcheck` in `WDB_MODE=afr`: `AFR_INIT state=on` and the same topology line. `state=off reason=record_only` means B
does not execute (see `vkcheck_mirror`); `hetero` means the two devices differ; `no_b` means B was not found.

**`smoke_afr_both`**. Windowed `afr_clear,afr_draw,afr_inflight`, `WDB_AFR_EXEC=both WDB_AFR_VERIFY=1 WDB_AFR_PATTERN=ab`, 120
frames: both devices execute everything, the presented image alternates, and every frame handed over from B is compared with A's own
rendering of it. Per-card utilisation and power are sampled during it.
- Pass: `verify_ok > 0`, `verify_mismatch=0`, `handover_fail=0`. This is the AFR exactness gate across two real cards.
- `verify_mismatch > 0`: the first differing byte is in the `AFR_VERIFY` line (`first_diff`). Check the transfer route first (a
  host-memory coherency problem looks like stale rows; compare with `probe_hostshare`), then `kernel/` for faults at the same time.

**`smoke_afr_owner_ab`, `smoke_afr_owner_b`, `smoke_afr_owner_a`**. The same scenarios with `WDB_AFR_EXEC=owner` and patterns `ab`
(alternate), `b` (every frame rendered on B and handed over: the strictest handover test) and `a` (A only, B idle).
- Pass: AFR on, `frames_b > 0` and `handovers > 0` for `ab` and `b`, `handovers=0` for `a`, `handover_fail=0`, no `AFR_OFF`. The
  utilisation block shows B busy in `b` and idle in `a`.
- `AFR_OFF reason=handover` or `MIRROR_B_DEGRADED`: B or the handover did not finish within `WDB_WAIT_LIMIT_MS`; look in `kernel/`.

**`smoke_afr_present_both`, `smoke_afr_present_owner`**. `present,present_static` (plain present and a steady image) with
`exec=both` + verify and with `exec=owner`.

**`smoke_afr_big_owner`, `smoke_afr_big_both`**. The full-size handover scenario. The kit does not guess it from a name:
it runs the scenario named in `WDB_STAGE3_BIG_SCENARIO`, else every scenario that `wdb_smoke --list` tags `[full-size]`, with `exec=owner` (timing: `handover_us` p50 / p99) and with `exec=both` +
verify (exactness at full size). If neither exists the steps are SKIPPED with that reason and the table row says NOT RUN (it then shows the window-size
figures, labelled as such): the full-size gate is not measured, and the kit does not pretend otherwise. If the scenario needs a size argument, give it with
`WDB_STAGE3_BIG_ARGS='...'` (see `wdb_smoke --help` of this kit).
- Pass: no failure, `handover_fail=0`, and a `handover_us` p50 / p99 you can read against the frame time (16.7 ms at 60 fps). The kit's
  rule of thumb, not a design gate: a p99 under 8.3 ms leaves half a 60 fps frame for everything else.

**`smoke_afr_extra`**. Every other `afr_*` scenario of this `wdb_smoke` (Stage 2b's dependency scenarios: accumulation, queries,
mixed, layout, recreate) at window size with `exec=both` + verify. It feeds no row of the decision table: some are negative controls
that fail by design without their knob, so read each result against `wdb/docs/stage2b/`.

**`vkcube_afr`**. `vkcube --c 600` with `exec=owner`, pattern `ab`; the same judgement as the owner steps, with utilisation and power.

**`present_probe`**. The Stage 2b present-queue probe on card A only, without the layer (as in `run_stage2.sh`; one card is
enough): can the layer present from a queue family of its own, and does that queue run while A's graphics queue is busy (ruling
22). Needs an X display. Its verdict is in `facts.txt` and in the outcomes; `wdb/docs/stage2b/background/present-probe.md`
explains the verdicts. It feeds no gate.

**Stage 2b steps (the same code as `run_stage2.sh`, `kit_afr_steps.sh`; their full description is in `AFR_RUNBOOK.md` section 1).**
Each is an independent timed step with its own verdict in `summary.txt`:
`layer_knobs` (the layer's knob list; steps for an unlisted knob SKIP with the reason), `window_check` (does the desktop give 2560x1440; a
loud banner and a FAIL when not, which also voids `smoke_afr_big_*`), `smoke_afr_deferred_d2` / `_d0` (`afr_deep`, `afr_recreate`,
`afr_idle`, `afr_acquire`, `afr_late` under `exec=owner` at `WDB_AFR_DEPTH=2` and 0: late results, records queued, present-thread and
A-queue-mutex figures), `smoke_afr_xfer` (`afr_mixed`, `afr_layout`), `smoke_afr_tp_dmabuf` / `_hostptr` / `_memcpy` (each transport rung
forced with `WDB_AFR_TRANSPORT`, with verification and megabytes per second at 2560x1440; **on two cards a dmabuf request that the self-test
demotes to hostptr is a NOTE, not a FAIL: it is the finding**) and `smoke_afr_pq_app` / `_own` (`WDB_AFR_PRESENT_QUEUE`). The summary has
the same blocks (knob list, window check, deferred present, transport rungs, xfer variant, pacer and latency lines). The one-card
isolation steps do not apply to two cards (A and B already have separate address spaces) and are not in this kit. **Warning (ruling 62):** the one-card isolation mode `WDB_TEST_ISOLATE=got` reset two machines on 2026-11-20 (the reference machine's RX 9070 XT at about 03:07 UTC, the owner's integrated Radeon 610M at 03:30:25 UTC). Run it only attended, on a machine whose owner agrees. Two cards do not need it: do not set it on the two-card day.

**`kernel`**. `dmesg` (via `sudo -n` when that needs no password, else unprivileged when the kernel allows it) limited to the time since the
kit started (ISO timestamps; an old `dmesg` without them gives the whole boot buffer, and the README says so) and `journalctl -k`
since the start, filtered for `amdgpu`, and for PCIe and IOMMU lines (`pcieport`, `AER`, `IO_PAGE_FAULT`, `AMD-Vi`).
- Pass: no line that looks like a reset, a ring timeout, a VM or page fault, `*ERROR*`, an AER error (`AER: Corrected` and so on, not the
  routine boot line `AER: enabled with IRQ`) or an IO page fault. A new
  x8/x8 pair is where AER and IO page faults would first show. When `dmesg` is not permitted the README line says `amdgpu lines:
  unreadable` (never `0`) and, when the journal is readable, counts from the `journalctl -k` window instead (`from journalctl -k
  instead (session window): amdgpu lines: <n>`); the gate then rests on the journal (`read from: journalctl -k (dmesg not
  permitted)`). Neither readable is a WARN: 0 trouble lines then means not read. The test machine (2026-11-23): dmesg not
  permitted, journal readable and empty for the run.

## 2. summary.txt and the decision table

`summary.txt` holds, in this order: the header (GPU mode, A and B with the reason, warnings, display), the step table (`ok`, `FAIL`,
`TIMEOUT`, `SKIPPED` with the reason, `INTERRUPTED` after Ctrl-C, each with its notes), the cards (from the inventory), the mirror
outcomes (topology, `bda_replay_b`, `host_rung` per step, the failed scenarios), the shadow summary, the AFR outcomes per step (as in
`AFR_RUNBOOK.md`: **read `afr=` first**; `afr=off` with its reason means everything below measured a mirror run), the `wdb_smoke`
result lines, per-card utilisation and power during `probe_p2p` and the AFR steps, the transfer-route table, and last the decision table.

Utilisation: `gpu_log.sh` samples each card's `gpu_busy_percent`, power, VRAM, clock and temperature every 0.5 s
(`<step dir>/util/gpu_sysfs.csv`; `amdgpu_top --json` as well when installed); a second sampler reads the DRM fdinfo of the test
processes once a second and reports the share of the gfx engine used by each client (the layer's device B is its own client on card
B); a third reads the PCIe link of both cards. Expect, in pattern `b`, the display card A mostly idle apart from the copy-in and B
doing the rendering; in `a`, the reverse.

The decision table (`=== Decision table ===`, always the last block; `--finish` rewrites it after the game runs). Result words:
`PASS`, `FAIL`, `WARN` (could not be judged completely), `INFO` (a number, no verdict), `NOT RUN` (with the reason); `r:` before a
word marks a rehearsal.

| Gate | Source | PASS when |
|---|---|---|
| cards on CPU lanes, Gen5 x8 | this runbook, the board manual | both cards `lanes: cpu` and the highest link seen under load is at least 32 GT/s x8 on both |
| B's slot: P2P or >= x8 | `DESIGN.md` go/no-go gate after Stage 0 | `P2P_VERDICT=p2p`, or B's slot link under load is x8 or wider |
| AFR alive on two cards (first) | this runbook, section 1 | `vkcheck_afr` and `afr_alive` ok (TwoCard, `b_exec=full`, AFR on) with `frames_b > 0` and `handovers > 0`; nothing about replay, links or speed enters it |
| transfer route and speed | `ARCH.md` D3, `background/cross-gpu-transfer.md` | `p2p` or `sysmem_bounce`. The detail gives the route **the layer uses**: route c, the system-memory bounce (the layer exports host-visible, non-device-local memory, B's cached GTT, so B writes system memory and A reads it), with route c's MB/s and ms per 2560x1440 frame and the frame-rate ceiling from route c; the best P2P route only as "available, NOT used by the layer"; B's read of A's host memory is the other direction from the handover |
| address replay across cards | `DESIGN.md` D6, `MIRROR_LOG_FORMAT.md` (`MIRROR_TOPOLOGY`) | `BDA_PROBE_VERDICT=pass` and the layer's `bda_replay_b=yes` |
| mirror on two cards (incl. bda) | `DESIGN.md` D6 | `vkcheck_mirror`, `smoke_mirror` (with `bda`) and the windowed `bda,present` all ok |
| shadow path exact (B executing) | `MIRROR_RUNBOOK.md` WP11a | all 15 `mem_shadow` runs `PASS`, none with `shadow_allocs=0` |
| AFR verified exact (exec=both) | `AFR.md` sections 6 and 9 | `verify_ok > 0`, `verify_mismatch=0` in the scenarios and in present / present_static |
| AFR exec=owner ab, b, a | `AFR.md` section 6 | all three patterns and vkcube ok (`WARN` when only some were skipped) |
| handover time at full size | `ARCH.md` D2, D3 | the full-size scenario ran with `handover_fail=0` on a surface of the size asked for, and the **afr_fullsize** process's p99 is under 8300 us (else `WARN`); the detail gives the surface, MB per frame, that process's p50 and p99 in microseconds (bucket edges), and the step's other processes (`afr_gpuload`, `afr_gamelike`) under their names, not judged; `WARN` too when the processes cannot be matched to the scenarios (then the worst process, said so). `FAIL` "VOID" when the surface was not full size; `WARN` when `window_check` did not pass or the compositor is not on A (`NOT RUN` shows the window-size figures instead) |
| kernel log clean | none | no reset, fault, AER or IO page fault line, no increase of a nonfatal or fatal AER counter (an increase of correctable errors is `WARN`), and at least one kernel log source readable (else `WARN`); the detail names the source read (`dmesg`, `journalctl -k (dmesg not permitted)`, ...) |
| card B runtime PM (BACO) | this runbook, section 0 | `INFO` when B's `power/control` is `on` or the kernel has `amdgpu.runpm=0`, else `WARN`; the detail gives B's link speeds during the full-size step |
| both cards busy during AFR | none | `INFO` only: the utilisation of each card in pattern `b` |

## 3. Darktide on the two cards (manual)

`run_stage3.sh` prints five launch lines at the end (also saved as `<rundir>/NEXT_STEPS.txt`), each with its own log directory so one
run's Proton log never overwrites another's. Before each run start the GPU logger in a terminal
(`<kit>/bin/gpu_log.sh <rundir>/<run directory>`) and stop it with Ctrl-C after quitting the game. Steam > Darktide > Properties >
General > Launch Options, one line. Reach the Mourningstar, play 2 minutes, then one Psykhanium session of 3 minutes **on the same
route every time**; change nothing else in the video settings between runs and write the settings you used into `settings.txt` in the
run directory.

| Run | Directory | What it is | Expect |
|---|---|---|---|
| G0 | `g0-baseline` | no layer, MangoHud only | the reference frame rate |
| G1 | `g1-mirror` | `WDB_MODE=mirror`, A and B named, `WDB_VERIFY=1`, `WDB_RECON=1`, `WDB_AFR_REPORT=1` | about 0.5 to 0.9 of G0 (every call is made twice, now on two cards), no hangs, no `VERIFY_MISMATCH` |
| G2 | `g2-afr-both` | `WDB_MODE=afr WDB_AFR_EXEC=both WDB_AFR_VERIFY=1` | about G0 or a little less (no speed-up by design); `verify_mismatch=0` and an image that looks exactly like G0 |
| G3 | `g3-afr-owner-aa-off` | `WDB_AFR_EXEC=owner`, pattern `ab`, **temporal anti-aliasing and upscaling OFF** (anti-aliasing None or FXAA, upscaling / super resolution off in the game's video options), `WDB_AFR_REPORT=1`; `WDB_AFR_DEPSYNC` at its default `auto` (ruling 54) | the first real speed-up number; with little history the default copies little (`AFR_DEP_SYNC_TOTAL images=`) |
| G4 | `g4-afr-owner-aa-on` | the same line as G3 apart from the log directory, **temporal anti-aliasing and upscaling ON** | the default `WDB_AFR_DEPSYNC=auto` copies the history to the card that renders the next frame: no ghosting expected, and a lower frame rate than G3 (the cost of the copies, `AFR_DEP_SYNC_TOTAL us_avg=`). To see the unsynchronised behaviour add `WDB_AFR_DEPSYNC=off` (ghosting or flicker of moving edges is then the expected failure) and say so in `notes.txt` |

`WDB_AFR_REPORT=1` is the observe-only dependency recon of Stage 2b (it changes nothing; a kit built before it prints an "unknown
environment variable" warning). The kit creates the five run directories for you. G0 carries `DRI_PRIME=pci-<A>` so the baseline renders on A; confirm with
`gpu_sysfs.csv` that A was busy and B idle. If the game picks a different card from the one named in G1 to G4, the layer log's `MIRROR_ICD_DIAG device side=A ... bdf=` line says which one A really was: put that in `notes.txt`.

What to write into `<rundir>/<run directory>/notes.txt`:

- the frame rate you saw (the overlay), and later the MangoHud log, which `--finish` reads (average and 1 % low);
- artefacts: flicker, ghosting or smearing of moving edges, shimmering, wrong or stale textures, a frame that is visibly an older one;
  compare G4 with G3 in the same place;
- stutter: even or uneven frame times, hitches on loading, anything that was fine in G0 and is not in G1 to G4;
- a crash, a hang or a black screen, with the time; whether the game recovered.

## 4. Finish and what to send back

    ./run_stage3.sh --finish <rundir>

It copies a stray `~/steam-1361210.log`, collects the kernel log again, runs `log2summary.py` over every layer log when `python3`
exists (`<rundir>/SUMMARY.md`), runs `kit_report.py` (in the kit; `KIT_REPORT.md`) over the run directory into `<rundir>/REPORT.md`
after the block below is in `summary.txt`, appends one block per game run to `summary.txt` (average frame rate and 1 % low from each MangoHud
log, per-card busy and power from `gpu_sysfs.csv`, your `notes.txt`, the layer's AFR outcome: state and reason, handovers,
`verify_*`, `handover_us`, final `MIRROR_STATS`), writes the decision table again as the last block, re-creates
`~/wdb-logs/<dirname>.tar.gz` and prints "SEND THIS FILE BACK: ...". Send that one file. If you skip the game, `--finish` is still
worth running: it refreshes the kernel log and the archive.

## 5. Uninstall

Remove the launch option from Darktide (without `WDB_ENABLE=1` the layer does nothing anyway), then `./uninstall.sh` removes the layer
library and its manifest. The logs in `~/wdb-logs/` are yours to delete.

## 5a. Rehearsal on a mismatched pair (`--chaos-pair`)

Until the two identical cards are in, the only two physically separate GPUs are a discrete card plus the CPU's integrated GPU. This
mode lets the kit run its two-card stage on such a pair, with the layer's chaos exec (`docs/CHAOS_EXEC.md`, branch `chaos-exec`), so that at
the weekend only the tuning is left: the commands, the parsing, the step order and the report have all been used once. It is never
automatic: without the flag the kit still refuses a pair that is not two identical cards.

    ./run_stage3.sh --chaos-pair                       # A = the discrete card, B = the integrated GPU
    WDB_GPU_A=<bdf> WDB_GPU_B=<bdf> ./run_stage3.sh --chaos-pair   # name the cards (or --gpu-a / --gpu-b)

Both machines, the same command. **The owner's machine** (RTX 5080 as A, the integrated Ryzen GPU as B): two drivers (NVIDIA's and
RADV), so A's buffer addresses are never replayed on B: the address-replay gate is `SKIPPED` and the ladder's `c7_bda` is `n/a`
(the layer reports `b_exec=record_only b_exec_reason=chaos_bda_unreplayed`).
Log in on the session that drives the monitor; the iGPU is `boot_vga` here, so the compositor warning in `ab-decision.txt` is expected
and the kit names A explicitly (`WDB_GPU_A` on every launch line). **The tester's machine** (RX 9070 XT as A, the same iGPU as B): one
driver (RADV), so replay is possible and the ladder's `c7_bda` judges the gate. Everything else is identical.

What the run does, in order: inventory, A and B, install, then `chaos_knobs`: the kit reads the layer's own knob list (the `config:` lines
of its log, the `layer_knobs` mechanism). A layer that lists `WDB_TEST_CHAOS_B_MAX_MB` knows chaos exec (`WDB_TEST_CHAOS` alone does not
say so: an older layer knew it as report-only). **When it does not, the whole mode is skipped with one reason** (every later step a
`SKIPPED` row, `chaos_mode: SKIPPED (...)` in `summary.txt`, `CHAOS MODE SKIPPED` in the table; the verdict reads "0 of 12 two-card gates
exercised"); install a kit built from a layer with chaos exec and run it again.

**Who owns what.** The pair's ladder is `run_chaos.sh`'s (section 7): bring-up, mirror with B executing, host memory, present, AFR
exec=both with verification (`ab`, `aaab`), AFR exec=owner with the full-size (2560x1440) handover, and `bda`. `--chaos-pair` does not
repeat it: its step `chaos_ladder` calls `run_chaos.sh --gpu-a <A> --gpu-b <B> --bin <the kit's bin> --steps c1_bringup,...,c7_bda`
once (its logs under `chaos-ladder/` of the run directory; `c1_no_b` only on a pair of two drivers; the kit's install step already put the
layer in place), records each verdict as the fact `chaos_ladder_<step>`, and fails when one says `no`. The two-card steps the ladder owns
(`vkcheck_mirror`, `smoke_mirror`, `smoke_mirror_win`, `vkcube_mirror`, `smoke_afr_both`, `smoke_afr_both_aaab`, `smoke_afr_owner_ab`,
`smoke_afr_owner_aaab`, `smoke_afr_big_owner`) are `SKIPPED` rows "owned by run_chaos.sh (step chaos_ladder: <step> <verdict>)", and the
decision table's rungs 1 to 7 read the ladder's verdicts. What `--chaos-pair` adds on the pair, with `WDB_TEST_CHAOS=1` and `wdb_smoke
--no-bda` (as the ladder: an application with bufferDeviceAddress keeps a cross-driver B record-only and AFR off, CHAOS_EXEC.md H11) on
every launch line:

1. the first check, "AFR alive on the pair" (`vkcheck_afr`, `afr_alive`), at 640x360;
2. the AFR present scenarios, exec=both with tolerant verification (`WDB_AFR_VERIFY=1`; the layer's tolerance is `auto` = 2 for a chaos
   pair, a flat frame must be exact) and exec=owner, and vkcube in AFR mode; every window is small because B is slow and has about
   512 MiB (the layer's B budget is `WDB_TEST_CHAOS_B_MAX_MB`, default 256);
3. each transport rung forced (dmabuf, hostptr, memcpy), verification only, no timed run. A rung this pair cannot do is `SKIPPED` with
   "unavailable on this pair": never a FAIL;
4. recon and the kernel log, and the decision table with its second column set.

**B degrading.** Under chaos exec any B failure degrades B instead of failing the run. The kit records the reason (the note of the step, the
fact `chaos_degrade_<step>`, the gate "B degrade recorded") and counts it as a `WARN`, not a FAIL, when the reason is one of the pair's
known limits: `chaos_b_budget` (memory budget), `chaos_linear_layout`, `chaos_memtype_unmapped`, `chaos_reqs_unmapped`,
`chaos_queue_unmapped`, `chaos_shared_queue_wait`, or a reason naming an unsupported format. Any other reason (`chaos_b_error`,
`chaos_create`, `chaos_action`, `chaos_app_external`, `chaos_b_lag_timeout`, a lost device) stays a FAIL: those are layer problems. After a
known-limit degrade the checks that B owned frames and that frames were compared become WARN as well. Retry with a larger
`WDB_TEST_CHAOS_B_MAX_MB` (up to what B really has) to see how far it gets.

**What the run skips** (a `SKIPPED` row each, with the reason; the same steps run on identical cards): the link-speed and P2P gates for B
(B is not behind a slot), speed-up and handover-time claims and the depth / pacing / xfer tuning steps (an iGPU's numbers say nothing
about two identical cards), exec=both at full size, patterns `b` and `a` alone, the shadow matrix, the Stage 0 probes, and address replay
on the owner's cross-driver pair.

**What it can show:** the kit's commands and parsers work on a two-device run; the layer brings up a mismatched pair (`hetero=1`), mirrors,
runs AFR in both exec modes with verification inside the tolerance, hands frames over, and what the kernel log says about two
different GPUs. **What it cannot show:** that two identical cards are exact, how fast the handover is, that the links are right, that
replay works across two RX 9070 XT, or any speed. Hence the decision table of this mode has its own gates (twelve), each marked `r:PASS`,
`r:WARN` or `r:FAIL` when exercised, `SKIPPED` or `UNAVAILABLE` or `NOT RUN` when not, and a second column set below it:
what the same gate needs on identical cards. `kit_report.py` reads it and the verdict is always
`REHEARSAL ON A MISMATCHED PAIR: <n> of <m> two-card gates exercised`, followed by any `r:FAIL` gate, failed step and warning. **Never PASS.**

**Afterwards:** there is no game session in this mode; run `./run_stage3.sh --finish <rundir>` once (no games needed) to get `REPORT.md`, and
send back the archive it names.

**How long:** the ladder took about 6 minutes on the owner's pair (`run_chaos.sh`, 2026-11-18); the rest is the three transport steps
and a few short AFR runs; the first check alone is seconds. The hard limits sum to a few hours, so a run that
hangs is stopped by its step limit; Ctrl-C or `--resume <rundir>` as for the two-card run. The step `chaos_knobs` alone, to find out whether the layer is the right one, is a
few seconds (`WDB_STAGE3_SKIP` is not needed: a layer without chaos exec ends the run there).

## 6. What was tested without the second card

- `scripts/test-kit-twocard.sh`: the sysfs readers and the choice of A and B against fake trees (one card; two on CPU lanes with the
  display on the second; the second on a chipset x4 link; two cards plus an iGPU, with the display on the card, on the iGPU, on both;
  three cards; no GPU; the overrides), the transfer-route table, the MangoHud statistics, the utilisation summary. `scripts/test-kit-gpus.sh`
  runs the shared detection block of this kit as well.
- `scripts/test-kit-stage2.sh`: a dry run of `run_stage3.sh --rehearse` (and of `run_stage2.sh`) in a Debian container with stand-in tools
  that write the layer's log lines; for this kit it checks the Stage 2b steps and blocks above. It also dry-runs `--chaos-pair` on fake trees
  of both pairs (owner's: two drivers; tester's: one) with a layer that knows chaos exec and one that does not, a B degrade for a known
  limit and for an unknown one, a rung the pair cannot do, the flag's absence, and `kit_report.py` on each.
- A dry run of the whole script in a Debian container with a fake sysfs tree and stand-in tools that print canned results: two cards,
  one card, `--rehearse`, no GPU, injected failures, `--finish` over fake game directories. That checks the flow, the timing of the
  steps, the judging of the logs and the decision table. It checks nothing about the real tools' output beyond the lines the stand-ins
  copy from the source.

Not tested, and what to watch on the day:

- No real GPU has run this script. `gpu_log.sh` and the fdinfo sampler have been run only against canned samples; the first real
  utilisation block is the check that `drm-engine-gfx` and `drm-pdev` appear in the fdinfo of this kernel (when not, the block says so).
- The key names parsed from `p2p_bench`, `hostshare` and `bda_probe` are those in the source of this tree; a later change to them
  shows as an empty field in the table, with the raw output in `<step dir>/stdout.txt`.
- The full-size scenario must be tagged `[full-size]` in `wdb_smoke --list` or named in `WDB_STAGE3_BIG_SCENARIO`; its size arguments are not known to the kit (`WDB_STAGE3_BIG_ARGS`). This tree's `wdb_smoke` tags `afr_fullsize` (it asks for a 2560x1440 window itself); a `wdb_smoke` without the tag makes the handover gate read NOT RUN.
- The pressure-vessel (Steam runtime) repetition of `mem_shadow` is not part of this kit; neither is a swapped run (B to A and A to B).

## 7. Chaos exec: a mismatched pair (`run_chaos.sh`)

A **test mode**, not the product: A is the discrete card, B a different GPU (the CPU's integrated GPU), possibly on another vendor's
driver. It exercises the mirror and AFR against hardware that differs from A before (or besides) a second identical card. Design and
expected values: `CHAOS_EXEC.md` (sections 6 and 13); what the layer logs: `MIRROR_LOG_FORMAT.md` "Chaos exec lines".

```sh
./run_chaos.sh --machine owner      # A=0000:01:00.0 (RTX 5080, NVIDIA), B=0000:79:00.0 (iGPU, RADV)
./run_chaos.sh --machine tester       # A=0000:03:00.0 (RX 9070 XT), B=0000:74:00.0 (iGPU); both RADV
./run_chaos.sh --gpu-a BDF --gpu-b BDF
```

Options: `--layer-dir DIR` loads the layer from a manifest directory (`VK_IMPLICIT_LAYER_PATH`) and installs nothing; `--bin DIR`
takes the tools from a build tree; `--lock FILE` runs every GPU step under `flock FILE` (a machine other people use); `--steps a,b`.
Without `--layer-dir`, `c_install` installs this kit's layer over any other kit's; restore that one with its own `install.sh`. Logs:
`~/wdb-logs/chaos-<host>-<time>/` and its tarball; `summary.txt` has one verdict per step: `yes`, `no` (with the reason) or `n/a`.
`kit_report.py` does not read this archive (it refuses it in one line): `summary.txt` is its report; the same ladder inside `run_stage3.sh --chaos-pair` (step `chaos_ladder`) is reported.

| Step | Rung | What it proves | `yes` when |
|---|---|---|---|
| `c_inventory` | - | facts: both BDFs' sysfs, `vulkaninfo --summary` without the layer | always |
| `c_install` | - | the kit's layer is the one that loads | installed (`n/a` with `--layer-dir`) |
| `c1_bringup` | 1 | B is found on its own driver and created as a mismatched pair | vkcheck exit 0, `topology=TwoCard hetero=1`, `MIRROR_CHAOS_DEVICE_B created=1`, no fallback |
| `c1_no_b` | 1 | without `WDB_GPU_B` the old rule holds | owner: `MIRROR_FALLBACK reason=chaos_no_b`, exit 0; the tester: `n/a` |
| `c2_mirror` | 2 | B executes the compute, render and sync scenarios | `fail=0`; every process `b_submits > b_submits_sync_only`; no degrade except one `chaos_shared_queue_wait` in `timeline`; budget below the cap |
| `c3_memory` | 3 | host memory shared or shadowed with B executing (auto, shadow, hostptr) | `fail=0`, no `VERIFY_MISMATCH`, no degrade (ceilings reported) |
| `c4_present` | 4 | vkcube and the present scenarios with B executing | exit 0 / `fail=0`, `hetero=1 b_exec=full`, no degrade |
| `c5_afr_both` | 5 | AFR exec=both, every handed-over frame verified (patterns `ab`, `aaab`) | AFR on, handovers, `handover_fail=0`, `verify_mismatch=0`, every `flat=1` frame `exact=1` |
| `c6_afr_owner` | 6 | AFR exec=owner: B renders its frames, handed over across the device boundary, then at 2560x1440 | AFR on, `proxy=ok`, handovers, `handover_fail=0`, budget below the cap, the full-size surface really 2560x1440 |
| `c7_bda` | 7 | bufferDeviceAddress work on B | owner: `n/a` (cross-driver pair: `b_exec=record_only b_exec_reason=chaos_bda_unreplayed`, the scenario passes on A); the tester: `replay=yes b_exec=full`, pass |
| `c_kernel` | - | `amdgpu` / `NVRM` / Xid lines since the start (facts) | always |

What a `no` means: the reason column names the first failed check. A `MIRROR_B_DEGRADED reason=chaos_<what>` is the layer refusing to
let a B failure reach the application (the scenario still passes on A): `chaos_b_budget` (raise `WDB_TEST_CHAOS_B_MAX_MB`, default
256, if B really has the memory), `chaos_shared_queue_wait` outside `timeline`, `chaos_linear_layout`, `chaos_b_error` (a B driver
error: see the step's layer log and `c_kernel`). `AFR_INIT state=off reason=hetero` in c5 / c6: B is record-only (an application with
bufferDeviceAddress on a cross-driver pair; the kit passes `--no-bda` to wdb_smoke for that reason). `step=b_format`: B cannot make a
proxy of the swapchain's format or size. On the owner's machine every AFR process logs one kernel line `NVRM: memMap_IMPL: CPU mapping
not supported for addressSpace: 0x1`: NVIDIA refusing RADV's dma-buf in the transport self-test (the hostptr rung is used); it is not
an Xid.

## Troubleshooting

- Every layer step `SKIPPED` "needs two discrete AMD GPUs": the kit counted one. `inventory.txt` lists what sysfs shows; a card
  without the `amdgpu` driver bound still counts, an iGPU never does. Force nothing: fix the detection (`lspci -nn -d 1002:`).
- A step `FAIL` with `topology=SameShared`: A and B are the same device; check `ab-decision.txt` and any `WDB_GPU_A` / `WDB_GPU_B`
  exported in your shell.
- `b_exec=record_only` with two cards: B does not own an address space of its own as far as the layer can tell. `bda_replay_b=no`
  fails only the steps that use buffer device address (`vkcheck_mirror`, `smoke_mirror`, `smoke_mirror_win`) and the replay gate;
  AFR steps note it. Send `vkcheck-mirror/mirror-lines.txt` and `probe_bda`.
- The windowed steps and the vkcube steps `SKIPPED`: run from a terminal inside the desktop session.
- A step `TIMEOUT`: the step table's note gives the limit and `step-<name>.log` shows how far it got. Other programs using the cards
  make the steps slower than the limits assume: close them and run the kit again, or `./run_stage3.sh --rerun <step> <rundir>`
  (only that step, into the same directory).
- `dmesg: not permitted`: nothing to do; `journalctl -k` usually works.
