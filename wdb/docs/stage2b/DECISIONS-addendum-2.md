# Stage 2b rulings, addendum 2 (2026-11-18, before wave 2)

From the overnight lanes: the DXVK bench (`background/dxvk-on-wdb.md`), the sanitizer and validation bench
(`background/sanitizer-findings.md`), the record-cost benchmark (`background/record-cost.md`), the vkd3d-proton bench
(`background/vkd3d-on-wdb.md`), the present probe (`background/present-probe.md`) and wave 1's integration report.

## 26. A first real game on one card: D3D11 through DXVK on Proton 10.0

DXVK up to 2.6.x (Proton 10.0) does not enable `bufferDeviceAddress`, so on one card the layer chooses `b_exec=full`
by itself and alternate-frame rendering really runs (shown on dxvk-native over lavapipe; unproven under Proton on
RADV). DXVK 2.7 and later (Proton 11, Experimental) require the feature and cannot. The one-card kit therefore gets a
manual step: a 64-bit D3D11 game, forced to Proton 10.0, first with `WDB_AFR_EXEC=both WDB_AFR_VERIFY=1`, then
`exec=owner`. The two defects the bench reproduced are fixed by the xfer variant (wave 1) and by ruling 27.

## 27. CPU-written cached memory reaches B (new package P10)

Memory whose type has `HOST_CACHED` is "readback" class: the application maps A's real memory and B's copy is private
and never receives what the CPU writes. D3D11 STAGING resources live there, and a game that uploads textures through
STAGING plus a copy gives B stale texels. Ruling: **source-range synchronisation at submit**, not a shadow.

- While A's half of a transfer command is recorded, a source buffer that is `kFlagHostRead` adds its byte ranges
  (from the command's regions; whole bound range when there are too many) to a per-command-buffer list. Transfer
  commands with a buffer source: `vkCmdCopyBuffer*`, `vkCmdCopyBufferToImage*`.
- At submit, before B's half is submitted (and whichever variant B runs, full or xfer), the layer copies each listed
  range from A's mapping to B's mapping of the same allocation (B's mapping of readback-class allocations is created
  by the results package P4; P10 reuses it; flush when B's type is not coherent). The copy happens inside the
  application's submit call, after `mem_pre_submit`, under the same ordering rules.
- It applies whenever B executes work (mirror `b_exec=full` and afr), so mirror mode's B becomes right for these
  uploads too; with a record-only B nothing is copied.
- Draws that read vertex or constant data directly from cached memory are not covered (DXVK does not do it; the
  recon reports such bindings so a title that does is visible).
- Counters: ranges and bytes copied per second, and command buffers whose list overflowed.
P10 is built by the same lane as P4, after P4, because both own the readback-memory code.

## 28. A failed handover never presents an image A did not put in the present layout

Found by the validation layer: when a handover fails under `exec=owner`, A's swapchain image was never transitioned
by A (A skipped the frame) and is presented in `UNDEFINED`. Wave 1's deferred path presents a stale image correctly;
the depth-0 path and the "B could not run the frame" path must do the same: a layer command buffer on A transitions
the image to `PRESENT_SRC_KHR` (contents undefined, which is what "one bad frame" already means) before the present.

## 29. Validation at depth 2

Wave 1's integrator saw `MissingAcquireWait` and `SYNC-HAZARD-WRITE-AFTER-PRESENT` from the validation layer with the
deferred present at depth 2. They are not classified. The present lane must classify each as a false positive of the
layer's position (the validation layer sits above the present thread's real present) or a real ordering defect, by
tracing the semaphore chain acquire -> application submit -> forward submit -> copy-in -> present, and fix or document
it with the evidence; the afr bench then runs a validation step at depth 2 with the documented exceptions only.

## 30. Record-path cost

From the benchmark (arm64 figures; the target is x86_64): the shared drop counters and the command-buffer map's hit
counter are written by every recording thread and cost hundreds of nanoseconds per command at eight threads; `b_gate`
is not inlined by GCC. Ruling: per-thread drop counters folded into the totals at `vkEndCommandBuffer` and at the
statistics tick; the map's hit counter made per-thread or removed from the hot path; `b_gate`'s fast test inlined.
Statistics must report the same totals as before. The benchmark is re-run before and after, on arm64 and (under
emulation, for the ratio only) x86_64.

## 31. Order of work in wave 2

Lanes (parallel worktrees, then one integration): (A) P4 results wired in, then P10 in the same lane; (B) P5 recon
hooks and call sites; (C) present lane: P9 own queue (ruling 22), ruling 23's order, pacer defects and constants
(ruling 24), latency accounting with fence polling (ruling 25), rulings 28 and 29; (D) record-path cost (ruling 30);
(E) kit and runbooks: the present probe step, the full-size handover step, deferred depth and transport steps, the
isolation steps for a D3D12 game on one card (`WDB_TEST_ISOLATE=got`), the D3D11 / Proton 10.0 game step (ruling 26),
the measure-only run (`WDB_AFR_REPORT=1`), and `kit_report.py` wired into `--finish`; (F) meat3: sensors and tab
fields for the new statistics and knobs. Wave 3: P6 wired in (needs B), the frame-start gate's token site (needs B).
