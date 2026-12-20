# present_probe: can the layer present from a queue of its own? (evidence for ruling 22)

Ruling 22 (`DECISIONS-addendum-1.md`) moves the copy-in of frames rendered on B, and their real present, from the game's
graphics queue to a queue the layer creates for itself on A from another queue family (on RADV: family 1, compute +
transfer, four queues). The pacing study found that on the game's own queue those copies wait behind the work the game has
already submitted for later frames, so frames reach the display in pairs. The ruling rests on three facts about the real
driver that nobody had checked: that family 1 reports presentation support for the surface, that a present from it works,
and that work on it runs while the graphics queue is busy. `tools/probes/present_probe` measures exactly those, on one
card, without the WDB layer. Until its result is in, `WDB_AFR_PRESENT_QUEUE=auto` behaves as `app` (ruling 22).

## What it does

The probe disables implicit Vulkan layers (so neither WDB nor MangoHud is loaded), picks device A as the other probes do
(`--gpu-a`, else `$WDB_GPU_A`, else the boot_vga AMD GPU, else a boot_vga discrete GPU of another vendor (2026-11-18, for NVIDIA; never a boot_vga iGPU), else `--device-index`), opens a 2560x1440 xcb window with
fixed-size WM hints (an earlier tool without hints got a 2560x2 surface from KWin on XWayland; the probe waits up to a
second for the surface to report the requested size and says so if it does not) and creates a device with one queue of the
graphics family G and one queue of every other transfer-capable family X that reports present support. The features DXVK
and vkd3d-proton enable (buffer device address, descriptor indexing, timeline semaphores) are enabled when offered, so the
driver's buffer-list and synchronisation paths resemble a game's (`pp_device_features_enabled`).

Every swapchain is made as the layer would leave a game's: `COLOR_ATTACHMENT | TRANSFER_DST`, plus `TRANSFER_SRC` for the
readbacks (`pp_swapchain_usage`). On RADV usage and sharing affect compression (DCC) and the modifier, so a probe
swapchain without `COLOR_ATTACHMENT` could take a path the real one never does. Without `TRANSFER_DST` in
`supportedUsageFlags` the probe stops after the inventory with `fail` and says so. The present mode is IMMEDIATE when
offered, else MAILBOX, else FIFO (`--present-mode` overrides): neither test needs vblank pacing, and FIFO behind a hidden
or covered Xwayland window runs at about one frame a second.

| Block | What | Key lines |
|---|---|---|
| 1. Inventory | Every queue family: flags, queue count, `timestampValidBits`, `minImageTransferGranularity`, `vkGetPhysicalDeviceSurfaceSupportKHR` for the probe's surface. The surface's formats, present modes, min / max image count, current / min / max extent and `supportedUsageFlags`, with TRANSFER_DST and TRANSFER_SRC called out (the copy-in needs DST; readback verification needs SRC). | `pp_qf<i>_flags/_count/_timestamp_valid_bits/_min_image_transfer_granularity/_present`, `pp_candidate_families_presenting`, `pp_surface_usage_transfer_dst/_src`, `pp_surface_present_modes`, `pp_surface_formats` |
| 2. Present from X | G renders a frame (a clear plus a rectangle that moves each frame) and copies it into a host-visible buffer: the stand-in for a frame that arrived from B through host memory. X copies that buffer into the acquired swapchain image and presents on X. The copy uses only TRANSFER stages and accesses (legal on a family without graphics or compute), waits for the acquire semaphore at TRANSFER, discards the old contents (UNDEFINED, so no image ownership transfer is needed even for EXCLUSIVE images) and copies the whole image (always within the granularity, which is still checked). On every fourth frame and the last the swapchain image is read back before the present and compared byte for byte with the frame. Six runs per X: swapchain CONCURRENT over {G, X} or EXCLUSIVE (the buffer then moves between the families with explicit release / acquire barriers), each with X presenting every frame (`x_only`), with G and X presenting alternate frames (`alternate`, as in AFR), and with G rendering the frame straight into the swapchain image and X presenting it (`g_render_x_present`: the layer's path for the frames A renders itself; X waits on G's semaphore; EXCLUSIVE releases the image from G to X and acquires it on X with `oldLayout = newLayout = PRESENT_SRC_KHR`, CONCURRENT presents from X with no X work at all except on readback frames, where X reads the image back and returns it to `PRESENT_SRC_KHR`). A G-only control run comes first. Each run is `pass`, `pass_throttled` (the deadline stopped it with no error after at least 8 presents and a verified readback; `_fps` says how slow), `refused` (`vkCreateSwapchainKHR` or `vkQueuePresentKHR` returned an error), `readback_mismatch` or `incomplete` (anything else: an acquire failure, a 0x0 window, OUT_OF_DATE again after one recreation, another driver error). On OUT_OF_DATE the swapchain is recreated once and the run continues within its deadline. | `pp_t2_f<X>_<concurrent\|exclusive>_<x_only\|alternate\|g_render_x_present>_{present_success, present_suboptimal, present_errors, acquire_failures, readback_ok, readback_mismatch, fps, throttled, recreated_after_out_of_date, first_error, note, result}`, `pp_t2_f<X>_x_only_ok`, `pp_t2_f<X>_g_render_x_present_ok`, `pp_t2_f<X>_sharing_modes_ok` (both) |
| 3. Timing | A graphics backlog on G: full-screen draws of a fragment shader that loops `iters` rounds of dependent ALU work per pixel into a 2560x1440 target, calibrated so one batch takes about 20 ms (GPU timestamps; at most 10 rounds), three batches queued back to back (about 60 ms). Per round, each series once: (a) the copy of test 2 at the swapchain's size (2560x1440 x 4 bytes = 14.7 MB) on X alone, then its present; (b) the same submitted on X right after the backlog on G; (c) the backlog alone; (d) the same copy on G behind the backlog (today's path, the study's problem); (e) the copy on G alone. Times are the copy's submission only, CPU `vkQueueSubmit` to its fence, seen by a polling thread so a blocking present cannot delay them; the present is not in them. The acquire is completed (fence waited) before anything is timed. GPU timestamps of X's copy (when X has compute; masked with X's own `timestampValidBits`) show whether the copy itself got slower. When `VK_KHR_present_id` and `VK_KHR_present_wait` are offered, three more series run from the same submit to `vkWaitForPresentKHR` returning (X alone, X behind the backlog, G behind the backlog): as far as the probe can follow a present; one failed wait ends those series. 200 rounds by default (about 0.3 s each), n / p50 / p95 / p99 / max per series. | `pp_t3_f<X>_x_copy_alone_*`, `_x_copy_behind_backlog_*`, `_x_copy_gpu_alone_*`, `_x_copy_gpu_behind_*`, `_x_present_wait_alone_*`, `_x_present_wait_behind_backlog_*`, `_backlog_*`, `_backlog_with_x_copy_*`, `_g_copy_behind_backlog_*`, `_ratio_x_behind_over_x_alone`, `_x_behind_over_backlog`, `_x_behind_late`, `_backlog_slowdown_by_x_pct`, `_batch_ms/_passes/_iters/_calibrated` |
| 4. Latency | Not measured: printed as such. | `pp_compositor_latency=not_measured` |

Then one summary line and the verdict:

```
PRESENT_PROBE_SUMMARY=surface=xcb_xwayland 2560x1440 B8G8R8A8_UNORM IMMEDIATE; usage TRANSFER_DST=yes TRANSFER_SRC=yes; G=family 0 (G-only control pass); family 1 present ok (concurrent,exclusive), G-render/X-present ok: concurrent,exclusive; family 1: copy (submit to fence, present not included) of 2560x1440 alone p50 ... ms; behind a ... ms G backlog (calibrated) p50 ... / p95 ... / p99 ... ms, n=200, ... waited >= half the backlog (x_behind/backlog ..., ratio to alone ...); GPU time of the X copy alone p50 ... ms, during the backlog p50 ... / p95 ... ms; same copy on G behind it p50 ... ms (g_behind/backlog ...); backlog slowed ...% by X; submit->vkWaitForPresentKHR on X alone p50 ... ms, behind p50 ... ms (n=...); compositor latency not measured
PRESENT_PROBE_VERDICT=own_queue_ok
PRESENT_PROBE_VERDICT_REASON=family 1: present ok (concurrent,exclusive); copy behind backlog p50 ... ms / p95 ... ms / p99 ... ms (n=200, 0 waited >= half the backlog) against a ... ms backlog; alone p50 ... ms
```

Every sub-test has a deadline: its cap (`--t2-deadline` 20 s per test 2 run, `--t3-deadline` 120 s per test 3 run) or
its weighted share of what is left of `--timeout` less 30 s, whichever is smaller (a test 2 run weighs 1, a test 3 run 4),
so the deadlines add up to less than the watchdog however many candidates there are. On the RX 9070 XT (one candidate)
the worst case is 7 x 20 s + 120 s = 260 s inside the kit's 420 s. Every fence and acquire wait has the op timeout
(`--op-timeout`, 10 s), and the whole run the watchdog (`--timeout`). A timeout marks the device wedged; in test 3 it ends
the timing tests but the verdict's reason keeps what test 2 established. Root is never needed. `--validation` loads `VK_LAYER_KHRONOS_validation` when it is
installed and prints its first messages and the counts (`pp_validation_errors`, `pp_validation_warnings`).

## What it does not measure

- **Latency through the compositor** (test 4). The probe knows when its copy finished, when `vkQueuePresentKHR`
  returned and, with `VK_KHR_present_wait`, when the driver reported the present done (on X11 that is the Present
  extension's completion event from Xwayland), not when KWin showed the image.
- **The present in the copy times.** Test 3's copy series stop at the copy's fence. Whether the present itself then
  waits (for G's work through implicit synchronisation, or in Xwayland) shows only in the present-wait series, and only
  when the driver offers them; lavapipe does not.
- **The native Wayland path.** No tool in the tree has a Wayland window yet, so the probe uses xcb, which on the target
  desktop goes through XWayland. Proton games use XWayland by default (winex11), so this is the path that matters first;
  vkcube on the target used native Wayland and is not covered. `pp_surface_wayland=not_implemented` says so in the output.
- **A real game's backlog.** The backlog is fragment ALU work on one render target. A game also runs its own async compute,
  possibly on family 1 itself, and its frames vary. The measurement answers "does the hardware and driver run a family 1
  copy while the graphics ring is full", not "how will Darktide behave".
- **Two cards.** The frame "from B" is a host-visible buffer filled by G on the same card. The host transport is P2's
  subject; the probe only needs a source that is not the swapchain.
- **Priorities and several queues.** One queue per family, default priority, no global priority extension.

## Reading the verdict

The rule lives in `present_logic.h` (`decide`, `timing_verdict`), unit-tested in `test_present_logic.cpp`.

| Verdict | Meaning | Exit |
|---|---|---|
| `own_queue_ok` | A family other than G reports present support; in at least one sharing mode both its `x_only` and its `g_render_x_present` runs passed (or passed throttled) with byte-exact readbacks; and its copy behind a G backlog is not serialised (p50 under 25% of the backlog, and at most 2% of the copies took half the backlog or more) and fast enough to pace: p50 at most max(3 x the copy alone, the copy alone + 2 ms) and p95 at most 4 ms (a 144 Hz frame is 6.9 ms). Ruling 22's assumptions hold on this driver. | 0 |
| `own_queue_concurrent_but_slowed` | Not serialised, but the copy behind the backlog misses one of the absolute bounds above. On RADV the family 1 copy is a compute shader competing with the backlog for the shader engines; compare `_x_copy_gpu_alone_p50_ms` with `_x_copy_gpu_behind_p50_ms` (GPU time grew: contention) against the CPU series (GPU time unchanged but CPU time grew: queueing). The own queue runs but may not meet a frame budget. | 0 |
| `own_queue_presents_but_serialised` | The present from X works, but its copy waited for G: p50 at or above half the backlog, a median between 25% and 50%, or more than 2% of the copies at half the backlog or more (the reason says which, with n). The own queue would not pace frames on this driver; ruling 22's benefit is not there. | 0 |
| `no_second_family` | No family other than G supports transfer (lavapipe: one family, one queue). Decided by the families alone. | 0 |
| `present_refused` | Other transfer families exist but none reports present support for the surface, or in no sharing mode did both the `x_only` and the `g_render_x_present` run present, and the driver refused one of them: `vkCreateSwapchainKHR` or `vkQueuePresentKHR` returned an error (the reason carries the first one, e.g. `VK_ERROR_SURFACE_LOST_KHR`). A deadline, a slow window or OUT_OF_DATE is never a refusal. | 0 |
| `fail` | The probe could not decide: device or instance setup failed, the surface does not allow TRANSFER_DST, a readback did not match (the copy did not deliver the frame), X's runs were incomplete without a refusal, the G-only control failed as well (the environment, not X), test 3 collected fewer than max(15, a quarter of `--samples`) rounds or wedged, the calibrated backlog was under 10 ms or under five times the copy (queued and concurrent cannot be told apart), or a wait timed out. When test 2 had already shown family X presenting, the reason starts with that. | 1 |
| `skip` | A second family exists but there is no window surface (no `$DISPLAY`: the probe fell back to `VK_EXT_headless_surface`, whose present support says nothing about a real surface). | 3 |

With several candidates the best per-candidate verdict wins. The figures to read next to the verdict:

- `pp_t3_f1_ratio_x_behind_over_x_alone`: copy on X behind a G backlog over copy on X alone (p50). About 1: X runs while G
  is busy. About backlog / copy (printed beside it, around 60 ms / 1 ms = 60): X waited for G.
- `pp_t3_f1_g_behind_over_backlog`: the same for today's path on G; expected near 1.0 (the copy completes when the backlog
  does), which is the study's head-of-line finding measured on hardware.
- `pp_t3_f1_backlog_slowdown_by_x_pct`: what the layer's copies cost the game's GPU work.
- `pp_t3_f1_x_copy_gpu_alone_p50_ms` against `_x_copy_gpu_behind_p50_ms`: whether the copy itself ran slower during the
  backlog (on a compute queue RADV implements buffer-to-image copies with compute shaders, which compete with the
  backlog's fragment work for the same shader engines).
- `pp_t2_f1_x_only_ok`: `concurrent`, `exclusive` or both, for B's frames (X writes the image).
  `pp_t2_f1_g_render_x_present_ok`: the same for A's own frames (G writes the image, X presents it).
  `pp_t2_f1_sharing_modes_ok`: the modes in which both work, which is what the verdict uses. The layer's
  plan is to make the game's swapchain CONCURRENT over both families when the game asked for EXCLUSIVE; if only
  `exclusive` works in `g_render_x_present`, it must keep EXCLUSIVE and transfer the image's ownership from G to X for
  every frame A renders (the probe's EXCLUSIVE `g_render_x_present` run is exactly that release / acquire).
- `pp_t2_*_throttled=1` with a low `_fps`: the window was not being shown (screen locked or blanked, another virtual
  desktop, fully covered). Presents still worked; the timing figures are still valid, but rerunning with the window in
  view is better.

A lavapipe run under Xvfb (one family, one queue) gives `no_second_family`, the inventory (lavapipe's xcb surface reports
TRANSFER_SRC and TRANSFER_DST), and test 3's G-only baseline: copy alone about 0.8 ms, behind a 65 ms backlog about
65 ms (`g_behind_over_backlog` 1.00, n=200). With `--self-test-same-queue` the X code paths run on G's own queue: all six
test 2 runs pass with zero validation messages and test 3 shows the serialised signature (ratio about 58, every copy
late), as it must on one queue. Neither is evidence about RADV. Because X is then G's own family, the cross-family
ownership transfers (buffer and image) and the present-wait series (lavapipe does not offer present wait) have never
executed; the first RADV run is their first run.

## Kit step (to be added by the kit's owner)

For `run_stage2.sh` (one card, the KDE session; the step runs no layer, so it may go anywhere in the list). It needs the
desktop: the window opens for one to four minutes and should stay in view (a hidden window shows up as
`throttled=1`, not as a failure). Suggested place: after `vkcheck`.

```bash
# present_probe (ruling 22): can the layer present from a queue family of its own, and does that queue run while the
# graphics queue is busy? Runs WITHOUT the layer (the probe disables implicit layers). Needs the desktop session: an xcb
# window through XWayland. present-probe.md explains the verdicts.
step_present_probe() {
  gpu_required
  [ -x "$bin/present_probe" ] || skip "bin/present_probe missing"
  [ -n "${DISPLAY:-}" ] || skip "no X display (\$DISPLAY unset): present_probe needs XWayland"
  export_gpu_a
  local d=$rundir/present-probe rc=0
  mkdir -p "$d"
  AMD_VULKAN_ICD=RADV "$bin/present_probe" --out "$d" --timeout 420 > "$d/stdout.txt" 2>&1 || rc=$?
  grep -E '^(pp_qf[0-9]+_(flags|count|present)|pp_surface(_usage|_usage_transfer_(src|dst)|_present_modes|_current_extent)?|pp_swapchain_usage|pp_tested_(format|present_mode)|pp_window_(extent_matches_request|visible)|pp_device_features_enabled|pp_present_wait|pp_t2_.*_(result|first_error|throttled|fps|sharing_modes_ok|x_only_ok|g_render_x_present_ok)|pp_t3_.*_(n|p50_ms|p95_ms|p99_ms|ratio_x_behind_over_x_alone|x_behind_over_backlog|g_behind_over_backlog|x_behind_late|backlog_slowdown_by_x_pct|batch_calibrated|batch_ms|note)|pp_validation_.*|PRESENT_PROBE_[A-Z_]*)=' "$d/stdout.txt"
  grep -q '^PRESENT_PROBE_VERDICT=' "$d/stdout.txt" || { note "present_probe: no verdict line (exit $rc)"; return 1; }
  note "$(grep -E '^PRESENT_PROBE_VERDICT=' "$d/stdout.txt" | tail -1)"
  [ "$rc" -eq 3 ] && skip "$(grep -E '^PRESENT_PROBE_VERDICT_REASON=' "$d/stdout.txt" | tail -1)"
  return "$rc"
}
```

Dispatch (in the `--step` case): `present_probe) step_present_probe ;;`. Step list with its limit (the probe's own watchdog
is 420 s and its sub-test deadlines are fitted inside it; a normal run on the RX 9070 XT should take two to three
minutes, mostly test 3's 200 rounds):
`steps="recon:300 install:60 vkcheck:180 present_probe:480"` (then the existing smoke steps).

Summary block, at the end of `write_outcomes`:

```bash
  echo
  echo "present_probe (ruling 22: the layer's own present queue on A; no WDB layer; compositor latency not measured):"
  if [ -s "$r/present-probe/stdout.txt" ]; then
    grep -E '^PRESENT_PROBE_(VERDICT|VERDICT_REASON|SUMMARY)=' "$r/present-probe/stdout.txt" | cut -c1-2000 | sed 's/^/  /'
  else
    echo "  [not run]"
  fi
```

Exit status: 0 for any definite verdict (including `no_second_family`, `present_refused` and
`own_queue_presents_but_serialised`: those are findings, not tool failures), 3 for `skip`, 1 for `fail`, 124 for the
watchdog.

Build and package lines (also for the owners of those scripts):

- `scripts/build-sniper.sh`, in the `check-abi.sh` list after the hostshare line:
  `    build-sniper/tools/probes/present_probe/present_probe \`
- `scripts/package.sh`, in `tools=(...)` after the hostshare line:
  `  "present_probe:$build/tools/probes/present_probe/present_probe"`

## What would overturn ruling 22

- `present_refused` on the RX 9070 XT: family 1 cannot present to the session's surface (or the driver refuses its
  swapchain or its presents). The own-queue path does not exist on the target; `WDB_AFR_PRESENT_QUEUE` stays `app` and
  the pacing problem needs another answer (for example presenting from G but submitting the copy earlier, or accepting pairs).
- `own_queue_presents_but_serialised`: family 1 presents, but its copy completes only when G's backlog does (ratio near
  backlog / copy). The own queue then buys nothing for pacing on this driver, and ruling 22's change (and ruling 23's
  reordering, which depends on it) is not worth its complexity.
- `own_queue_concurrent_but_slowed`: family 1 runs beside G but its copy grows past the frame budget behind a busy GPU.
  Not a reversal of the mechanism, but the pacing gain is not shown either; it needs the GPU-timestamp figures and a
  decision on whether a cheaper copy (or a higher-priority queue) would close the gap.
- `pp_t2_f1_g_render_x_present_ok=none` with `pp_t2_f1_x_only_ok` not `none` (the verdict is then `present_refused`
  or `fail`): B's frames can go out from family 1 but A's own frames cannot; the layer would have to present A's frames
  on G and B's on family 1, which loses the ordering ruling 22 relies on.
- The present-wait series (when offered) far above the copy series behind the backlog: the copy runs early but the
  present still waits (for G's work through implicit synchronisation, or in Xwayland). Then the own queue does not help
  either, whatever the copy times say.
- `pp_t3_f1_backlog_slowdown_by_x_pct` well above a few percent: the copies would cost the game frame rate. Not a reversal
  by itself, but a cost to weigh against the pacing gain.
- `pp_t2_f1_sharing_modes_ok=exclusive` (CONCURRENT refused or broken in `x_only` or `g_render_x_present`): the ruling's create-info edit (EXCLUSIVE ->
  CONCURRENT) is wrong for this driver; the layer must keep EXCLUSIVE and transfer ownership of every image instead. The
  ruling stands, its mechanism changes.
- `pp_surface_usage_transfer_dst=0`: no copy-in into the swapchain at all, on either queue; that would overturn more than
  ruling 22.

`own_queue_ok` confirms the assumptions on this machine for the xcb / XWayland path; the native Wayland path and the
latency through the compositor remain open until a tool measures them.

## Building and testing

`present_probe` builds on Linux only (as the other probes): static libstdc++ / libgcc, glibc only, `libvulkan.so.1` and
`libxcb.so.1` are dlopened, so `check-abi.sh` passes in the Steam Runtime (sniper) build. The shaders are compiled into
checked-in headers by `tools/probes/present_probe/shaders/build.sh` (glslangValidator and spirv-val). The pure logic
(candidate selection, granularity rule, calibration bounds, deadline budget, test 2 classification, percentile summaries,
verdict) is unit-tested on any host: `ctest -R present_probe_logic`. `tools/common` gained an optional `InstanceOpts`
argument to `create_instance` (instance extensions and explicit layers, each enabled only when offered) and an optional
`valid_bits` argument to `GpuTimer` (the timestamp width of the queue family the stamps are written on); the existing
callers are unchanged.
