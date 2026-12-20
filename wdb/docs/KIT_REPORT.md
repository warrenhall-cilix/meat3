# kit_report.py: from a returned kit archive to a verdict

The loop for the next days is: build a kit, a colleague runs `run_stage1.sh` / `run_stage2.sh` on the real machine, the
`.tar.gz` comes back. `tools/kit_report.py` reads that archive (or the unpacked run directory) and writes one Markdown
report: the machine, a verdict per step with the reason, one overall verdict line, and the numbers that matter. Python 3
standard library only (3.8+), runs on the analyst's machine, executes nothing from the archive. Runbooks: `AFR_RUNBOOK.md`,
`MIRROR_RUNBOOK.md`. Related and separate: `tools/log2summary.py` summarises recon logs.

    tools/kit_report.py stage2-host-20261117-132858.tar.gz                 # Markdown on stdout
    tools/kit_report.py --out report.md run1.tar.gz run2/                  # several inputs, one report each
    tools/kit_report.py --json run1.tar.gz                                 # the same facts as JSON
    tools/kit_report.py --compare old.tar.gz new.tar.gz                    # two runs of one stage: "what changed" first
    tools/kit_report.py ~/wdb-logs/                                        # a directory holding several runs

Options: `--out FILE`, `--json`, `--compare`, `--tolerance PCT` (default 25), `--max-mb N` (unpacked size cap, default 1024).
Exit status: 0 report written, 2 usage error (for example `--compare` with two different stages), 3 an input was refused or
unreadable (the other inputs are still reported). The verdict is in the text, not in the exit status.

## What is read

Per run directory: `summary.txt` (header and step table), `stage*-console.log` (fallback when the summary is missing),
`step-<name>.log` (reasons, scenario results, shadow matrix rows), the layer logs below each step's directory
(`smoke-mirror/` for `smoke_mirror`, and so on; `smoke-iso/` for `smoke_mirror_iso`; any layer-format log such as
`shadow_uffd/host/<backend>-<mode>.log`), `recon/recon.txt` (kernel, OS, CPU, board, PCIe link of each display GPU from
sysfs), `recon/display-summary.txt`, `notes.txt` (the tester's words, quoted). Directories with layer logs that belong to no
step (a game run after `--finish`, such as `d1-afr/`) are reported as `manual:<dir>`. Steps the tool has never seen (a
future `run_stage3.sh`) get a row and a generic reason; nothing about the step list is hard-coded.

## Verdicts

Per step: `OK`, `WARN` (the step said ok but an unexplained ERROR/assert line, a signal death, AFR off, a handover failure or
a B degrade is in its logs), `FAIL`, `TIMEOUT`, `SKIPPED`, `KNOWN-ISSUE` (a known kit problem, see the `iso_icd_bringup_vk0` rule), `UNKNOWN` (a status the tool does not recognise: counted as a failure, so a future step state cannot give a false PASS), `INCOMPLETE` (a step
log with no summary row). Overall: `PASS`, `PASS WITH WARNINGS`, `FAIL` (any FAIL, TIMEOUT or UNKNOWN), `INCOMPLETE` (no summary, no
`finished:` line, or fewer steps than the console announced). A known issue lowers the run to PASS WITH WARNINGS; a skipped step does not fail it. Both are named in the verdict line.

## What it reports

- Machine: GPU(s) as Vulkan names them, driver, Mesa, API and loader versions, kernel, OS, session, displays, CPU, board,
  and for each display GPU the PCIe link at recon time (a width below the maximum is flagged; a speed below the maximum is
  not, an idle card downclocks the link). Kit version, build time, vulkan-headers. A llvmpipe/lavapipe device is called out as
  a test-bench run.
- Mirror steps: topology, whether B executed (b_exec=full and b_submits > 0, counted over the processes that submitted),
  host rung and its ceiling, dirty backend, drops by reason, degrade events.
- Pre-mortem fields (2026-11-18, only when the layer logs them): under each mirror step, `MIRROR_MEM` rebar_* / host_* (what each
  host-visible allocation really got: shared, shadowed, fallback, other), the shadow totals (`shadows_created`, `shadow_created_mib`,
  `shadow_mib_hwm`) and B's zeroing time, `MIRROR_BUDGET pct_host` and `MIRROR_ICD_TOLERATED`; under each AFR step, the exact
  `handover_diag_us` (diagnostics left out of `handover_us`), `handover_host_leg_us` and `stage2a_held_us` percentiles (worst process).
  With a layer that logs them, the handover's legs (AFR.md 12.9; averages weighted by `handover_split` / `handover_ts`): queued,
  B still rendering (not a handover cost), B's copy-out, fence to copy-in, A's copy-in and the transfer itself.
  The kit summaries (run_stage2.sh, run_stage3.sh) print the same fields, and stage 3 labels `p2p_link_A/B` as the path link first.
- Pacer under load (step `smoke_afr_gpuload`, stage 2 and stage 3): `afr_gpuload` with IMMEDIATE present is GPU-bound, so the
  pacer meters; its `AFR_PACE` hr_* and img_* fields appear in the pacer table and summary.txt. A measurement, not a gate.
- Address space of devices A and B (2026-11-18): the bda_replay probe's answers (`MIRROR_ICD_DIAG probe name=bda_replay`) over every
  step, MIRROR_TOPOLOGY's `vm_basis`, how many devices reused their process's first verdict (`cached`), and one sentence: separate
  spaces, RADV's shared answer (`INVALID_OPAQUE_CAPTURE_ADDRESS`), or NVIDIA's confirmed shared answer (`OUT_OF_DEVICE_MEMORY`, then
  B on A's exact address once A freed it; its one `NVRM: ... VA Space alloc failed` kernel line per process is that probe).
- AFR steps: state on/off with the reason, pattern and exec, frames per device, handovers, failures, verification results
  (or `off` when verification was not enabled), handover time p50/p99/max (worst process), and the frame size they were
  measured at: MB per frame (10^6 bytes, `handover_bytes / handovers`) and MB/s only from exact times: frame size over the median
  `AFR_FRAME total_us` (owner=b, DEBUG lines), else the layer's `AFR_XFER_BENCH` gbps, else `-`. No MB/s is derived from the
  handover percentiles (2026-11-18): they are upper edges of log2 buckets (a p50 of 2048 us means [1024, 2048) us) and time the
  whole handover (B's wait, verification, queueing), so frame size over them is neither exact nor a transfer speed. On a two-card
  run (stage 3, mode dual) the headline verdict also follows the decision table at the end of summary.txt: any gate FAIL makes it
  FAIL, a core gate NOT RUN makes it INCOMPLETE, a gate WARN makes it PASS WITH WARNINGS; the table is printed under the verdict. A
  step row `CRASHED` (the machine hung or rebooted during it) is a FAIL.
  A frame under 256 KB is reported as "too small to mean anything" (the time is fixed latency, not bandwidth); under 3.5 MB
  (smaller than 1280x720) as "extrapolate with care". Swapchain extents with a side under 16 pixels (the first real run's
  windows were 2560x2) are a caveat on every step that used them. Caveats are grouped in one section near the top and do not
  change a verdict.
- wdb_smoke: pass/fail/skip per step, each failed scenario with its reason and first mismatch line.
- Stage 2b sections (one card and two cards; present only when the run has the data): the layer's knob list (`knobs.txt`); the present
  probe's verdict with what it means for ruling 22 and its summary line; the window check (a loud warning when the surface was not the
  size asked for, repeated as a caveat on every step whose `wdb_smoke` output shows a `SMOKE_EXTENT` mismatch); the deferred present and
  the present-queue pair (depth, presents deferred / inline, stale, overflow, late results by how they were delivered, records queued
  from `depth_hist`, present-thread started / stopped / left, wait for B, release latency, application present time, A-queue mutex
  waits, B watchdog trips); the transport rungs (rung that ran, verification, MB per frame and the handover bucket edges of the full-size run, channels
  failed, fallbacks); the xfer variant counters; the pacer (`AFR_PACE`, with its `hr_*` fields: the estimator as the last swapchain reset
  found it, since the `why=destroy` line's own `I_us` reads 0) and latency (`AFR_LAT`) lines; and the single-card isolation
  answer (`iso-afr-*.verdict`) in one plain sentence. An ok step whose present thread left records, got stuck, tripped the B watchdog or
  returned an error from the real present, or whose xfer counters show `xfer_bad` / `xfer_misuse`, is a `WARN`.
- Rows of their own: a second directory of a step is a row `<step> [<what>]` ("full-size run" of each transport step, the fullcopy /
  uffd_sync / windowed runs of `smoke_mirror_iso`, the cached / write-combined exporter runs of `xfer_bench`), reported like a step but
  not counted in "N steps" and not mistaken for a game directory (`manual:`). Step names and directories are matched by the kit's naming
  (`smoke_afr_deferred_d2` reads `smoke-afr-deferred-d2/`), so a step the tool has never seen still gets its row; only the Stage 2b
  sections above know the new step names.
- Shadow-memory matrix: pass/fail per flavour and backend, the failures with the first FAIL line, the worst scan/diff/init-zero
  timings and the configuration they came from.
- Errors table: every ERROR/FATAL line plus every MIRROR_ASSERT, AFR_OFF, MIRROR_B_DEGRADED, MIRROR_B_LOST and MIRROR_LEAK,
  grouped per step and kind with a count and one example, each marked `expected: <rule>` or `UNEXPLAINED`; and deaths by
  signal (a step exit above 128, the shadow matrix's `exit=134`, or the shell's "Aborted" line, counted once).
- `--compare`: steps whose verdict changed, counters that moved by more than the tolerance (timings also need 50 us), failure
  type counters (fail, mismatch, degrade, B failures, unexplained findings, signals) on any change, environment differences
  (kit, kernel, Mesa, driver), steps present in only one run.

## Vendor, driver and the RADV reference

The report's second line names the GPU vendor and the Vulkan driver (`GPU and driver: NVIDIA, driver nvidia 580.95.05 (...)`). The source is
`facts.txt` of the run (the kit decides the driver once: vkcheck, else vulkaninfo, else the kernel driver in sysfs, see `scripts/kit_gpus.sh`),
else the summary header, else the driver line in the step logs (older archives). An NVIDIA `Xid` line (the summary shouts `!!! NVIDIA Xid`)
is shown at the top and keeps a PASS from being plain.

"Differences from the RADV reference run" lists the steps whose verdict differs from the per-stage table `RADV_REFERENCE` embedded in the
tool. The table is the verdict of each step in the RADV archives `stage1-tester-pc-20261117-133056` and `stage2-tester-pc-20261117-132858`
(source `archive`); a step those archives predate carries the verdict the kit expects on RADV (source `design`). A skipped step whose reason
says it is RADV / amdgpu specific or unavailable on this driver is marked `expected on this driver`; a skip whose reason is the machine's (no display, fewer than two display devices, a missing program) is marked `skipped on this machine`, on any driver; an isolation step skipped because the kit was started without `--with-isolation` (ruling 62) is marked `expected: isolation off (ruling 62)` on any driver, and the isolation block then says `Not run, as intended`; anything else that differs is `REVIEW`.
Stage 0 and stage 3 have no reference. The section also quotes the present_probe verdict and the transport rung the layer's self-test chose,
which are answers rather than verdicts.

## Known-noise rules

Explicit, listed with their hit count at the end of every report; nothing else is excused. Rules look at what the logs say,
never at a date.

| rule | excuses |
|---|---|
| `isolation_stub` | MIRROR_ISOLATE result=fallback reason=no_slot with a "stub" detail is not an error by itself: run_stage1.sh accepts fallback:no_slot. Detected from the layer lines, not from a date. |
| `iso_icd_bringup_vk0` | KNOWN ISSUE, not by design: smoke_mirror_iso with exit 1 whose only failures are `ICD_BRINGUP FAIL WDB_GPU_A matches no physical device vk=0` and `FAIL: icd_bringup (iso) printed no result line (exit 1)`, with the isolation fallback logged, shows as KNOWN-ISSUE (the run is at most PASS WITH WARNINGS) and quotes the logged line. Any other icd_bringup text or exit code stays FAIL. |
| `chaos_report_only` | MIRROR_FALLBACK reason=chaos_report_only (ERROR level by design in the chaos report). |
| `gpu_write_reclassified` | MIRROR_ASSERT shadow_gpu_write with reclassified=1 (only WDB_TEST_MEM=shadow_cached sets it). |
| `gpu_write_mem_shadow` | MIRROR_ASSERT shadow_gpu_write in the mem_shadow test program (it writes shadowed memory with the GPU on purpose). |
| `wb_fullcopy` | MIRROR_WB fallback=all_pages in a process whose dirty backend is fullcopy. |
| `afr_off_one_card_game` | AFR_OFF reason=record_only in a manual game run directory (the Stage 2 NEXT_STEPS text predicts it on one card). |

One more annotation, not a rule: a signal death in a step whose log shows `[MANGOHUD]` output is labelled "known cause:
MangoHud exit-time abort" (DESIGN.md). The step still fails; the kit built after commit ad78c96 runs its own programs without
MangoHud.

To add a rule: extend `RULES` and `classify_finding` (findings) or `classify_step` (step verdicts) in `tools/kit_report.py`,
add a test in `tests/tools/test_kit_report.py`, add a row above.

## Treating archives as untrusted

Archives are unpacked by the tool's own extractor into a fresh `tempfile.mkdtemp` directory that is removed on exit; it never
calls `extractall`. The whole archive is refused (exit 3, a line on stderr and in the report) on: an absolute path, a drive
prefix, a backslash or NUL in a name, a `..` component, a symbolic or hard link, a device node, a FIFO, any other non-regular
member, a damaged, encrypted, unsupported-method or name-conflicting zip, a member larger than its header says, more than 50000 members, or more bytes than `--max-mb`. Files are written 0600,
modes from the archive are ignored, and every destination is checked to resolve inside the temporary directory. Unpacked
directories handed in directly get the same care at read time: symbolic links are never followed (a `step-recon.log` that is a
link to a secret is skipped, and a `recon/` that is a link is not read), lines are cut at 64 KB, each file is read at most 512 MB. Nothing in a run is executed or imported.

Tests: `tests/tools/test_kit_report.py` (synthetic runs, the Stage 2b steps, hostile archives; the last class runs the three real
tester-pc runs when they exist on the machine), and `scripts/test-kit-stage2.sh`, which feeds the tool the run directories of a dry run
of the kit.

## A rehearsal on a mismatched pair

A run made with `run_stage3.sh --chaos-pair` (decision table `mode chaos`, header `gpu_mode: chaos`) is never judged PASS. The verdict is
`REHEARSAL ON A MISMATCHED PAIR: <n> of <m> two-card gates exercised`, where <m> is the number of rows of its decision table and <n> the rows
read `r:PASS`, `r:WARN` or `r:FAIL` (`SKIPPED`, `UNAVAILABLE` and `NOT RUN` rows are not exercised); after it come the reason when the
layer did not know chaos exec (the whole mode skipped: `0 of <m>`), each `r:FAIL` gate, each failed step and the warnings. The report
prints the decision table and its second column set (what the same gate needs on two identical cards). See `TWOCARD_RUNBOOK.md`, section 5a.

The ladder's one documented degrade (`MIRROR_B_DEGRADED reason=chaos_shared_queue_wait` in the step `c2`, one per process) is expected: it is no
WARN ("B degraded ... on a step that reported ok"), and the drops that follow it in that process (`drop_b_not_active`) are not counted in
`mirror.drops_unexpected` (the mirror table says "n expected" and how many drops it left out). A second degrade, or any other reason, still
warns. A standalone `run_chaos.sh` archive (`TWOCARD_RUNBOOK.md` section 7) is not a stage run: `kit_report.py` refuses it in one line
(`REFUSED: a standalone run_chaos.sh archive ...`); its `summary.txt` is its report.

## In the kit

`run_stage2.sh --finish <rundir>` and `run_stage3.sh --finish <rundir>` run this tool (`kit_report.py` sits next to them in the kit;
`scripts/package.sh` installs it with this file) after `SUMMARY.md` and the game outcomes are in `summary.txt`, write `<rundir>/REPORT.md` and
put it in the archive; a machine without `python3` skips it with a line. Read `REPORT.md` first; `summary.txt` has the raw blocks.
