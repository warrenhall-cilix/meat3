# Stage 2b rulings, addendum 1 (2026-11-17 night, from the pacing study and the latency lane)

Sources: branch `on-pace-sim`
(`wdb/docs/stage2b/background/pacing-study.md`, every number a model output) and branch `on-latency-gate`
(`wdb/docs/stage2b/P8-latency.integration.md`).

## 22. The handover and the deferred present get their own queue on A (new package P9)

The study's structural finding: with the copy-in and the real present on the game's graphics queue, a frame rendered
on B can only become visible after all the work the game has already submitted to A for later frames (one in-order
queue). Frames then reach the display in pairs, the median frame age rises (model: about 12 ms at 144 frames per
second and three frames in flight), and no release policy can pace them. This is the same head-of-line problem the
research report warned about, now quantified.

Ruling: when device A has a queue family other than the one the application presents on that supports transfer and
presentation to the surface (on RADV: family 1, compute + transfer, four queues), the layer creates one queue of that
family for itself at device creation, makes the swapchain's images usable from it (the layer already edits the
swapchain create info: `VK_SHARING_MODE_CONCURRENT` with both families when the application asked for exclusive), and
issues the copy-in and the real present of deferred frames on that queue. `WDB_AFR_PRESENT_QUEUE=auto|app|own`
(default auto: own when available, else the application's queue as today). The A-queue mutex rules (D1) apply to the
layer's own queue as well; the HUD draws on whichever queue presents.

What must be established on real hardware before this is trusted (a kit step, runnable on one card): which queue
families of the RX 9070 XT report presentation support for the surface; that a present from the compute family works
on the KDE Wayland session; and a timing test: with a long backlog on the graphics queue, how long a copy and a
present on the compute queue take to complete. lavapipe has one family with one queue, so the own-queue path cannot
run in the benches: it needs unit tests with fake devices for the selection and the create-info edits, and the real
machine for everything else. Until the kit has confirmed it, `auto` behaves as `app` unless
`WDB_AFR_PRESENT_QUEUE=own` is set by the kit step.

## 23. Order in the present thread

Copy-in before the pacer's hold, with "ready" taken from the copy-in's fence, **only** when the present runs on the
layer's own queue (22). On the application's queue the order stays as the P1 spec has it (pace, then copy-in, then
present): the study shows the other order is worse there.

## 24. Pacer defects and constants

The pacer header's owner fixes defects D1-D5 listed in the pacing study (D1: the pacer never leaves warm-up when A is
the slower card). Constants: `alpha_pm` 950 with `ema_shift` 2; `gpu_bound_pm` stays 1100. Model evidence only; the
two-card run re-examines them.

## 25. Latency accounting and the frame-start gate (package P8)

- Frame-age accounting (`afr_latency.h`, the `AFR_LAT` line) is wired in with the present thread; the present thread
  polls the fences of queued records about once a millisecond so that time spent queued behind an earlier frame is
  measured, not guessed.
- The gate (`afr_gate.h`, `WDB_AFR_LATENCY=off|low|ultra`, default off) ships with its `present` site as an explicit
  opt-in (`WDB_AFR_LATENCY_SITE=present`) because it is only right for engines that start each frame on the thread
  that presents. The site that vkd3d-proton games need (delaying the frame-latency wait) depends on the recon being
  able to identify the frame-end semaphore; it is built after the recon hooks land. Until then the gate acts on no
  D3D12 game, and the documentation says so.
- The pacer may hold a gated frame (the lane's variant H): no change to the pacer's interface.
- The gate's own "saved" statistic is an estimate and is labelled as one; the measured figures are the frame-age
  percentiles with the gate off and on.
