# Stage 2b architecture decisions (2026-11-17)

Written by the lead designer. These decisions are settled; the per-package specs elaborate them against the code as
built (Stage 2a: `wdb/docs/AFR.md`, `wdb/src/layer/mirror/afr*.{h,cpp}`, the routing in `sync.cpp`). A package spec may
argue that a decision is wrong, but must then say exactly why and what breaks, not quietly do something else.

Goal of Stage 2b: everything a real game needs from AFR that can be built and tested before the second RX 9070 XT
arrives (about four days), on lavapipe in Docker and on one RX 9070 XT (two devices on the same card), so that the
two-card day is spent measuring, not building.

Hardware facts (from the first real run, `scratchpad/tester-triage/facts.md`): RADV Mesa 26.2.4, kernel 7.2.9; dma-buf and
host-pointer sharing between two devices on one card both pass; `VK_KHR_external_semaphore_fd` present; memory types
0,1 device-local, 2 host-visible coherent, 3,4 device-local host-visible (ReBAR), 5,6 host-visible cached; queue family
0 presents; swapchains seen B8G8R8A8_UNORM and A2R10G10B10_UNORM; two cards will each be on PCIe 5.0 x8.

## D1. A's queues get a layer mutex
Today only B's queues have one (`bq_mutex`); layer work on A happens inside the application's own call, under the
application's external synchronisation. Stage 2b adds a layer thread that submits and presents on A, so every use of an
A queue by the layer and by the forwarded application calls (`submit_impl`, present, the HUD, wait-idle) takes a
per-queue `aq_mutex`. Lock order: `aq_mutex(A queue)` then `bq_mutex(B queue)`; never the reverse.

## D2. Deferred present: the application's present returns at once
- A-owned frame with nothing deferred on any of its swapchains: presented inline exactly as today (same result, no
  added latency).
- B-owned frame: inside the application's call the layer (a) consumes the application's present wait semaphores on
  BOTH devices immediately (A: a small wait-only submit; B: the copy-out submit, as today), so the application may
  re-signal them at once; (b) queues a record {swapchains, image indices, B's copy-out fence, frame number} for the
  layer's present thread; (c) returns the swapchain's last known real present result (initially `VK_SUCCESS`).
- Any present made while records are queued for one of its swapchains is queued behind them, whoever owns it: frames
  never overtake (invariant F4).
- The present thread, per record in order: waits for B's fence on the CPU (bounded, sliced; `vkWaitForFences` on B needs
  no queue), then under `aq_mutex` submits the copy-in and performs the real `vkQueuePresentKHR` on A, stores the
  result as the swapchain's last known result, and releases the record.
- Real results arrive late: `VK_SUBOPTIMAL_KHR`, `VK_ERROR_OUT_OF_DATE_KHR`, surface loss are returned by the next
  present or acquire on that swapchain. `VK_ERROR_DEVICE_LOST` from A is sticky as today.
- Queue depth is bounded (default 2 records per swapchain). A present that would exceed it blocks until the oldest is
  released (bounded by `WDB_WAIT_LIMIT_MS`, then D1 degrade). The swapchain is created with `minImageCount` raised by the
  depth when the surface allows it; when it cannot, the depth shrinks (down to 0 = today's blocking handover).
- Swapchain destroy / recreate (`oldSwapchain`), device wait-idle and device destroy drain the queue first (bounded).
- B failing with records queued: the frame cannot be shown (A did not render it under `exec=owner`). The record is
  dropped, the image is presented as it is only if the application would otherwise deadlock on image count, AFR turns
  off, and from the next frame A renders everything. No `VK_ERROR_DEVICE_LOST` under the degrade policy.
- Cross-device ordering is the present thread's CPU wait. sync_fd is NOT used in Stage 2b: with a present thread it
  buys nothing that the CPU wait does not, lavapipe cannot test it, and it can block without a timeout in Mesa.

## D3. Transport ladder for moving an image from one device to the other
One interface, used by the present handover and by dependency synchronisation (D8), in both directions (B to A and A
to B): `dmabuf` (a linear buffer in non-device-local memory exported from the consumer side or the producer side as the
research report recommends, imported on the other device, filled with `vkCmdCopyImageToBuffer`, read with
`vkCmdCopyBufferToImage`, queue-family ownership through `VK_QUEUE_FAMILY_FOREIGN_EXT`) > `hostptr` (one page-aligned
anonymous mapping imported on both devices with `VK_EXT_external_memory_host`; this is the rung lavapipe can run) >
`memcpy` (two staging buffers and a CPU copy: today's path, kept for ever as the fallback). The rung is chosen once per
device from capabilities plus a functional self-test (a pattern written through one device must be read back through
the other), never from a mode knob; `WDB_AFR_TRANSPORT=auto|dmabuf|hostptr|memcpy` only caps it for testing. A rung
that fails at run time falls to the next one and says so in the log. Shared-VRAM peer-to-peer is out of scope.

## D4. The xfer variant: what the non-owner executes
For every application command buffer each device records two layer command buffers: the full one (as today) and the
xfer one, which holds only: every pipeline barrier (all layout transitions and ownership transfers), and the
transfer-class commands recorded outside render scopes (buffer and image copies, blits, resolves, clears of images,
fills, updates). No draws, dispatches, render scopes, queries or events. At submit, for a command buffer that carries
render work, the frame's owner gets the full variant and the other device gets the xfer variant (instead of nothing).
Command buffers without render work still run in full on both. Effects: uploads inside mixed command buffers reach
both devices; image layouts stay in step on the device that skipped the frame. The xfer variant is only recorded when
AFR is running with `exec=owner` on the device; in mirror mode and `exec=both` nothing changes (invariant F1).

## D5. Results come from the device that did the work
`kCbBoth` (run on both devices) stays as the safe fallback, but Stage 2b removes the common reasons for it:
- Occlusion and pipeline-statistics queries: the layer tracks, per query, the device that executed it last (decided at
  submit, when the routing is known). `vkGetQueryPoolResults` reads that device. `vkCmdCopyQueryPoolResults` runs on the
  device that executed the query when its command buffer is routed there, else the command buffer stays `both`.
- Timestamp queries: the two devices' clocks are unrelated. A command buffer with timestamp queries stays `both` until
  the two-card run shows whether a calibrated translation (`VK_KHR_calibrated_timestamps`) is worth building; this is a
  measured decision, not built now. The statistics must count how many command buffers this forces.
- Readback memory: when a command buffer that writes a readback-class buffer ran only on B, B's bytes for that range
  are copied into A's mapping (the one the application holds) before any wait or status call that would tell the
  application the work is finished returns success. This needs B's mapping of readback allocations and a per-submit
  list of written ranges.
- Events: stay `both`.

## D6. Dependency recon: observe only, and it runs on one card
`WDB_AFR_REPORT=1` works in mirror and afr mode, including with a record-only B (so on Darktide on one card today). It
watches device A's recording and submission, changes nothing, and reports per frame and in total: bytes of images and
buffers written by the GPU in frame N and observably read in frame N+1 before being overwritten; bytes written in N and
neither rewritten with a discard nor observably read in N+1 (unknown); the position in the frame (first / last quarter)
of those writes and reads where the layer can see it; command buffers per frame by class (render, xfer only, mixed,
forced both and why); queries and readback bytes per frame; frames in flight; the layer's own CPU time per frame in
record and in submit. Granularity: image subresource and buffer byte range, never whole `VkBuffer` (vkd3d-proton
sub-allocates). At exit a table of the largest persistent resources with debug name, format, extent, size and their
write/read pattern. This is the go/no-go data for pure AFR against the fixed-temporal-tail hybrid.

## D7. Pacing
A pure, clock-injected pacer used by the present thread: target interval from the two devices' recent service times,
release at max(ready, min(previous release + 0.9 x interval, ready + interval)), never holds a ready frame longer than
one interval, bypassed when CPU-bound, when the next frame is already ready, after a late frame and when AFR is off.
`WDB_AFR_PACE=auto|off`. Unit-tested on synthetic traces; lavapipe proves ordering and bounds only.

## D8. Dependency synchronisation and the audit
Mechanism now, policy from the recon data later. Per resource a policy: `replicate` (both devices execute the producer;
only valid when its inputs are current on both), `transfer` (copy the resource from the device that wrote it to the
other before the other device's next frame, through D3), `discard`, `tolerate`. Stage 2b builds: the per-resource
"current on device" tracking the policies need, `transfer` for images selected by a rule file
(`WDB_AFR_PROFILE=<path>`: rules by debug name, by format and extent, by "persistent according to the recon"), the
scheduling point (end of the writer's frame, ordered before the reader's first submit), and the audit:
`WDB_AFR_AUDIT=<n>` makes every n-th frame execute on both devices and compares the resources the tracker claims current
(and the backbuffer) between the devices, logging `AFR_AUDIT` ok / mismatch. Without a profile nothing is transferred
(Stage 2a behaviour).

## D9. A two-device software ICD for tests
A test-only ICD that exposes two physical devices backed by two independent lavapipe instances, so the two-card
topology (`TwoCard`: different primary nodes, separate address spaces, no shared-VM shortcuts) runs in Docker before
the hardware exists. Feasibility first; if it cannot be made honest in a day it is dropped and said so.

## D10. Not in Stage 2b
sync_fd, VRAM peer-to-peer, timestamp translation, the fixed-temporal-tail hybrid (it is decided on the recon data),
the HUD frame-owner strip, single-card VM isolation (owner decision pending).

## Invariants added
- F10. No layer thread touches an A queue without `aq_mutex`; the application's own calls take it too.
- F11. The application's binary semaphores given to a present are consumed on both devices before that present call
  returns.
- F12. Presents reach the display in the application's order, whoever owns the frames.
- F13. Every wait the present thread or a blocked present performs is bounded; expiry is a D1 degrade, never a hang.
- F14. With `WDB_AFR_REPORT`, `WDB_AFR_AUDIT` and `WDB_AFR_PROFILE` unset and `exec=both` or mirror mode, behaviour and
  statistics are those of Stage 2a.
