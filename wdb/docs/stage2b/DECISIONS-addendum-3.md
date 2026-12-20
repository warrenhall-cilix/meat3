# Stage 2b rulings, addendum 3 (2026-11-18, after the first runs on an NVIDIA RTX 5080)

Sources: the three kit runs on the owner's RTX 5080 (driver 615.78.08, one card as both devices), the hardware debug
lanes (`nv-dbg-xfer`, `nv-dbg-pace`), the first Direct3D runs through Proton's DXVK and vkd3d-proton on that card
(`background/dxvk-on-wdb.md`, `background/vkd3d-on-wdb.md`), the validation follow-up
(`background/sanitizer-findings.md` section 7), the pacing study's section 12 and the two-card pre-mortem.

## 32. The layer never asks a driver to place memory at an address it knows to be occupied

On NVIDIA's proprietary driver two devices of one process share one GPU address space (shown by experiment: a replay
of A's live address on B is refused, a replay after A's block is freed or in another process succeeds). Natively the
refusal is `VK_ERROR_OUT_OF_DEVICE_MEMORY` plus a kernel line; under Wine the driver segfaults, which crashed every
Direct3D program at device creation. Ruling: when A and B are the same physical device and the driver is NVIDIA's
proprietary one, the address-replay probe is not run and the verdict is "shared" by driver rule
(`vm_basis=driver_rule`). Other same-device pairs keep the probe (RADV answers
`VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS` cleanly). `alloc_paired` treats an out-of-memory answer to a replayed
allocation on NVIDIA as "replay refused". `WDB_TEST_REPLAY_PROBE=force|skip` overrides for experiments.

## 33. A forced unwind passes through the layer

Wine ends threads with `pthread_exit` while they are inside layer calls; glibc's forced unwind met the layer's
`noexcept` entry guards and the process aborted at exit. Ruling: no layer entry point, generated or hand-written, may
stop a forced unwind: it is rethrown before any catch-all and no `noexcept` frame sits between a blocking driver call
and the entry. Locks held across a blocking driver call are released by the unwind.

## 34. The own present queue is a per-driver matter; `auto` stays `app`

The present probe on the RTX 5080: a second queue family can present, but a copy on it waits for the graphics queue's
whole backlog (61.5 ms behind a 61.1 ms backlog). Ruling 22's premise fails on NVIDIA. `WDB_AFR_PRESENT_QUEUE=auto`
continues to mean `app` everywhere until a driver is shown to schedule the second queue ahead of the backlog; RADV is
decided by the same probe on the reference machine (and, if needed, by a queue created with a higher global priority).

## 35. On-screen cadence: the pacer's target is the completed image, not the release

Measured: with releases evened (alternation about 80-110 per mille) the completed images still arrive in pairs (about
1350), because B's copy-in waits behind A's next frame on a serialised queue. The model's remedy is the "image" policy
(`WDB_AFR_PACE_POLICY=image`: copy-in before the hold, B released when its image is complete, A held to the midpoint
of B's image interval) at deferred depth 3, for about 6 ms of extra age on A's frames and 0-4 per cent of frame rate;
at depth 2 it costs 25-45 per cent and is not to be used. One card cannot confirm or refute it. The default stays
`release` / depth 2 until a pair of physically separate devices has been measured (the mismatched pair of ruling 36
first, the two RX 9070 XT cards second). True on-screen times are to be measured with present ids
(`VK_KHR_present_wait` or `VK_EXT_present_timing`), not with fence polling.

## 36. A mismatched pair executes, as a test mode only ("chaos exec")

Decisions H1-H13 of the lead's brief, as corrected by the specification `docs/CHAOS_EXEC.md` (C1-C8): cross-driver
selection of B, the intersection of extensions, features and limits shown to the application, a memory-type map with
merged requirements, a queue map, B failure always degrading, tolerant verification, a memory cap on B. Nothing
changes outside `caps.hetero`. Purpose: run topology TwoCard on real hardware (an RTX 5080 with the CPU's integrated
GPU; an RX 9070 XT with the same) before two identical cards exist.

## 37. Dependency synchronisation: first cut as built, then automatic

The first cut (profile-driven, copy at every change of owner, waited on the CPU inside the present) stands as the
correctness baseline. Next, in this order: transfer only what was written since the other device's copy was made
current; automatic selection from the dependency recon (`WDB_AFR_DEPSYNC=auto`), which writes the equivalent profile
at exit; the audit (`WDB_AFR_AUDIT=<n>`); only then the overlapped, GPU-waited version of the integration note.

## 38. Device A by default is the discrete card

Without `WDB_GPU_A`: the only discrete GPU the application's instance lists; among several, the boot display device
if it is one of them, else the first by address with a warning; with none, the boot display device.

## 39. Measurements exclude diagnostics; the kit times at the default log level

The debug pixel scan and the verify compare are excluded from every handover time the layer reports, and the kit's
timed steps run at the default log level without verification, with verification as a separate untimed step.
Handover percentiles from the log2 histogram are bucket edges and are never turned into a transfer speed: speeds come
from `AFR_XFER_BENCH` or per-frame totals.

## 40. Validation exceptions are tied to a version and to a trace

`SYNC-HAZARD-WRITE-AFTER-PRESENT` and `MissingAcquireWait` under the deferred present are defects of the validation
layer at 1.4.309, fixed upstream. They are allowed in the benches only when the run's own call trace proves every
present and swapchain-image write ordered after its acquire. The exception list is emptied when the bench image's
validation layer contains the upstream fixes.
