# Sanitizer and validation findings on the Stage 2a AFR path

> **Status, wave 2 (2026-11-18, present lane):** finding 1 is fixed on every path (ruling 28; docs/AFR.md 12.7; bench
> `test-afr-lavapipe.sh` 17.1 reproduces it with the fix switched off and shows it gone with it on, depth 0 and 2). Finding 5 was
> re-checked against the rewritten `afr_present.cpp` / `afr_present_thread.cpp`: still present (`defer_present` and
> `plan_app_present` read `made` without `AfrSwap::mu`), fixed by making `AfrSwap::made` an atomic stored last. The sanitizer
> bench gained N.9 (the deferred present scenarios); its results are in the wave 2 report.
>
> **Status, 2026-11-18 (s2c-vvl, section 7):** the two validation messages left at depth 2 (`SYNC-HAZARD-WRITE-AFTER-PRESENT`,
> `UNASSIGNED-VkPresentInfoKHR-pImageIndices-MissingAcquireWait`) are isolated to their mechanism inside VVL 1.4.309 and shown to
> be false positives by a call trace of what VVL sees and by a patched build of that VVL; both are fixed upstream after 1.4.309.
> Step 3.8's WARN / FAIL flip was MissingAcquireWait, not `-01430`. Finding 2 is fixed (`image2d`). Both benches now judge
> validation messages with one list (`scripts/sanitize/vvl-exceptions.tsv`).
>
> **Status, 2026-11-18 (w3-vvl-control, section 8):** the two gaps a sceptic left open are closed. (1) End-to-end negative
> controls (`WDB_TEST_AFR_BREAK`, sanitizer 3.9, AFR 17.8): three real faults of the layer's own, each rejected by name; the
> first run caught the checker absorbing one (VX1 excepted in a run whose chain check failed), fixed. (2) The direct proof: an
> unpatched upstream VVL (v1.4.368, which contains 086adf1d, 90e06ebf, da7669ad and 7dd19826) with the exception list empty
> reports no validation message at all in 3.6, 3.8, 17.1, 17.2, 17.5 and 18.6 (45 runs, 35 of them with deferred
> presents), while it does report the real faults.

> **Real driver (RTX 5080), 2026-11-18:** see the section of that name at the end: ASan + UBSan, soak and window events on
> real hardware; nothing the layer's own code is responsible for.

Machine checking of the layer at commit a0de37f (Stage 2a), before tonight's Stage 2b changes land: AddressSanitizer +
UndefinedBehaviorSanitizer with leak checking, ThreadSanitizer, and the Khronos validation layer (VVL 1.4.309) on what
the layer sends to device A. Bench: `scripts/test-sanitize-lavapipe.sh` (lavapipe, Mesa 25.0.7, arm64 Debian trixie in
Docker); method: `docs/SANITIZE.md`. Dated 2026-11-17. Ordered by severity. For each: root cause, file and line, a
minimal reproduction, the fix, and whether the P1 rewrite of the present path (`P1-present-thread.md`) removes the code.

Tags: [TOOL] reported by a tool in a run named here; [REPRO] reproduced alone with the command given; [CODE] by reading
the source only.

## Summary

| # | Severity | What | Whose | Tool | P1 removes it |
|---|---|---|---|---|---|
| 1 | Medium | A failed AFR handover under `exec=owner` presents an A image that A never transitioned (`UNDEFINED`): `VUID-VkPresentInfoKHR-pImageIndices-01430` | layer: `afr_present.cpp` / `sync.cpp` present path | VVL | Partly: the deferred path (depth > 0) gets the fix (Stale record); depth 0 / Stage 2a paths and the B-incomplete trigger keep the bug |
| 2 | Low | `wdb_smoke` `after_degrade` creates an image view of a transfer-only image: `VUID-VkImageViewCreateInfo-image-04441` (fixed 2026-11-18, section 7.4) | test tool: `tools/wdb_smoke/vk.cpp` | VVL | No (not the present path) |
| 3 | Info | Best-practices hints on the layer's own A work (barrier stages and access masks of the copy-in / copy-out, deprecated KHR extensions enabled on A) | layer | VVL (best practices) | No: P1 keeps `cmd_copy_in` / `cmd_copy_out` |
| 4 | Info | Mesa gfxstream leaks on its own failed `vkCreateInstance`, reached through the layer's ICD probing | Mesa (not ours) | LSan | No (icd.cpp) |
| 5 | Low | `AfrSwap::made` is written under `AfrSwap::mu` only and read by the handover under `HandoverDev::mu`: unordered if a first `vkGetSwapchainImagesKHR` runs concurrently with a present of the same swapchain (section 5) | layer: `afr_present.cpp` | reading only [CODE] | P1 rewrites `make_proxies`; the rewrite must publish under the handover's lock |
| 6 | None (VVL) | `SYNC-HAZARD-WRITE-AFTER-PRESENT` at depth 2 on the present thread's copy-in barrier and real present: VVL 1.4.309 erases the acquire-synchronised write at a fence wait and re-imports an older context's unsynchronised present (section 7.2) | VVL 1.4.309 (fixed upstream 086adf1d) | VVL sync | - |
| 7 | None (VVL) | `UNASSIGNED-VkPresentInfoKHR-pImageIndices-MissingAcquireWait` at depth 2: VVL 1.4.309 asks whether the acquire semaphore can be waited at the moment of the deferred present, not whether that acquire was waited (section 7.3) | VVL 1.4.309 (fixed upstream 7dd19826) | VVL core | - |
| - | - | ASan, UBSan, LSan: no report with a layer frame in 44 runs | | | |
| - | - | ThreadSanitizer: no race with a layer frame in 44 runs; 29 driver-internal reports | | | |

Nothing reported has a layer frame under the sanitizers. The one layer defect found is a Vulkan usage error that only the
validation layer, placed where it sees the layer's own calls, can show.

## 1. A failed handover under `exec=owner` presents an untransitioned image (Medium) [TOOL] [REPRO]

**Symptom.** `VUID-VkPresentInfoKHR-pImageIndices-01430`: "pPresentInfo->pSwapchains[0] images passed to present must
be in layout VK_IMAGE_LAYOUT_PRESENT_SRC_KHR ... but is in VK_IMAGE_LAYOUT_UNDEFINED", on the application's
`vkQueuePresentKHR` as WDB forwards it to A. Bench sub-check 3.8 (`vvl-afr-stall-afr_draw`) fails with it; the oracle
re-run (VVL above WDB) does not report it, so it is the layer's.

**Root cause.** Under `WDB_AFR_EXEC=owner` the render command buffers of a B-owned frame are left out of A's batches
(`sync.cpp` `build_submit*` via `afr::cb_runs_on`), so A's swapchain image is neither rendered nor transitioned on A; the
handover's copy-in (`afr_present.cpp:388-397`, `cmd_copy_in`: `UNDEFINED -> TRANSFER_DST -> PRESENT_SRC_KHR`) is the only
thing that puts it in `PRESENT_SRC_KHR`. When the handover fails after it has decided to hand over, `handover_impl`
returns with `res->present` still the application's present info (`afr_present.cpp:561-568` for the B wait timeout; also
the returns at 426-428 (B degraded since the frame's submits), 434-439, 466-470, 481-485, 492-496, 499-503, 516-520,
540-543, 545-551 and the copy-in failure at 697-704), and `hw_vkQueuePresentKHR` (`sync.cpp:1717-1724`) presents A's image as it is. AFR.md A11 intends "A presents
its own image, one bad frame"; the bad frame is also invalid usage when it is the first use of that swapchain image on A
(every image of a new or recreated swapchain), because the image is then still in `UNDEFINED`. Presenting an image in
the wrong layout is undefined behaviour; what a real driver shows for it was not observed (the real-hardware runs did not
exercise a failed handover; lavapipe shows nothing wrong).

Second trigger, same root cause [CODE]: `note_b_incomplete` (`sync.cpp:1127-1133`) turns AFR off at a submit in the middle
of a B-owned frame, after earlier render submits of that frame already went to B only. The next `begin_present`
(`afr.cpp:111-123`) returns 0, no handover is attempted, and A presents an image whose render work never ran on A. No
smoke scenario produces a B-incomplete command buffer, so this trigger was not run.

Not affected: `exec=both` (A renders every frame; control run D below is clean), and `afr_clear` (its
`vkCmdClearColorImage` command buffer is not render work and runs on both devices, so A transitions the image).

**Reproduction** (inside the bench image, after `scripts/test-sanitize-lavapipe.sh --steps 3 --only 3.1` has built
`build-san-plain`; the normal layer order, WDB implicit and VVL from the environment):

```
mf=$HOME/.local/share/vulkan/implicit_layer.d; mkdir -p $mf
sed "s|@WDB_LIBRARY_PATH@|/src/build-san-plain/libVkLayer_wdb_afr.so|" /src/layer/VkLayer_wdb_afr.json.in >$mf/w.json
LP_NUM_THREADS=2 WDB_ENABLE=1 WDB_MODE=afr WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full WDB_TEST_MEM=shadow_cached \
  WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_TEST_B_STALL=handover WDB_B_FAIL=degrade WDB_WAIT_LIMIT_MS=2000 \
  VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation \
  xvfb-run -a -s "-screen 0 1280x720x24" /src/build-san-plain/tools/wdb_smoke/wdb_smoke --no-fork --windowed --scenario afr_draw --frames 12
```

Result: `ERROR VUID-VkPresentInfoKHR-pImageIndices-01430 ...` and `SMOKE scenario=afr_draw result=fail reason="1
validation error(s) ..."`; the layer log has `MIRROR_B_DEGRADED reason=handover_timeout` and `AFR_OFF dev=D1
reason=handover frame=1`. With `WDB_AFR_PATTERN=b` the same at frame 0. With `WDB_AFR_EXEC=both`: pass, 0 errors.
Without VVL the scenario passes (the AFR bench's 6.1 is green): lavapipe tolerates the layout, so only VVL shows it.

**Fix** (for the owner of `afr_present.cpp` / `sync.cpp`). Whenever a frame whose render work was routed to B is presented
without a successful copy-in, put A's images into `PRESENT_SRC_KHR` first, which is exactly P1.f's "Stale" record: on
the present queue, one command buffer with per presented AFR swapchain image a barrier `oldLayout = UNDEFINED`, `newLayout
= PRESENT_SRC_KHR` (srcStage `ALL_COMMANDS`, srcAccess `MEMORY_WRITE`, dstStage `BOTTOM_OF_PIPE`, dstAccess 0), submitted
waiting for the application's present semaphores and signalling the image's layer semaphore; the present waits for that
semaphore. The handover's own slot already has what it needs (`Slot::a_in`, `Slot::a_fence`, `AfrSwap::sem`); a failure
before `slot_for` succeeded must make the slot first or fall back to the present as today. Contents are undefined either
way (A11 accepts one bad frame); only the layout is fixed. For the B-incomplete trigger the present path needs to know
that the frame was routed to B: keep "the owner the frame was routed by" (`end_present` already reads it as `routed`)
and treat `routed == 1 && !hr.handed_over` like a failed handover.

**P1.** The deferred path does this already: a record that cannot be handed over becomes `kind = Stale` and gets the
`UNDEFINED -> PRESENT_SRC_KHR` barrier (P1-present-thread.md 1.4, the "kind Stale" item; failure table section 5). The
bug stays wherever P1 keeps the Stage 2a code under `exec=owner`: `WDB_AFR_DEPTH=0`, a swapchain whose surface leaves
depth 0 (P1.e), and every `DrainThenStage2a` present (P1.k: unknown `pNext`, more than `kMaxHand` swapchains); and the
B-incomplete trigger, whose frame is presented by the `Inline` / `DeferA` paths (owner 0), which have no stale barrier.
The bench's 3.8 will keep failing until the depth-0 path is fixed; with P1's default depth 2 the same command line takes
the deferred path, so after P1 lands run it with `WDB_AFR_DEPTH=0` as well.

## 2. `wdb_smoke` `after_degrade` creates a view of a transfer-only image (Low; test tool) [TOOL] [REPRO]

**Symptom.** `VUID-VkImageViewCreateInfo-image-04441` in `vvl-stall-degrade-after_degrade`; the oracle reports it too, and
it reproduces with no WDB loaded at all:

```
LP_NUM_THREADS=2 VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation /src/build-san-plain/tools/wdb_smoke/wdb_smoke --no-fork --scenario after_degrade --frames 20
```

**Root cause.** `Ctx::image2d` (`tools/wdb_smoke/vk.cpp:776-810`) always creates a `VkImageView`; `after_degrade` asks it for
an image with `TRANSFER_DST | TRANSFER_SRC` usage only (`tools/wdb_smoke/sc_degrade.cpp:68`). Never seen before because the
mirror bench runs `after_degrade` only without VVL (5.14).

**Fix.** In `image2d`, create the view only when the usage has a view-capable bit (`SAMPLED`, `STORAGE`, `COLOR_ATTACHMENT`,
`DEPTH_STENCIL_ATTACHMENT`, `INPUT_ATTACHMENT`, `TRANSIENT_ATTACHMENT`), or give `after_degrade`'s image `SAMPLED`. The bench
classifies it as the application's: on its own it makes sub-check 3.8 a WARN, not a FAIL. Today it is only a note on the
3.8 FAIL row (item 1 fails the same sub-check); it never downgrades a hard failure. Not the present path: P1 does not touch
it.

## 3. Best-practices hints on the layer's own A work (Info) [TOOL]

With best-practices validation on, comparing the normal chain against the oracle on `afr_draw` (6 frames,
`exec=owner` and `exec=both` + verify) leaves these messages that only the layer's calls produce (they scale with the
handovers):

- `BestPractices-ImageBarrierAccessLayout`: barriers into `PRESENT_SRC_KHR` with dstAccessMask
  `MEMORY_READ | MEMORY_WRITE` (expected 0): `cmd_copy_in`'s last barrier (`afr_present.cpp:394-396`) and `cmd_copy_out`'s
  barrier back (`afr_present.cpp:380`); the `MEMORY_WRITE`-only variant under verify is `cmd_copy_out` on A.
- `BestPractices-pipeline-stage-flags-compute`: `ALL_COMMANDS` as srcStage / dstStage in those barriers
  (`afr_present.cpp:377, 382, 391, 396`) and as the copy-in submit's wait stage (`afr_present.cpp:486`).
- `BestPractices-deprecated-extension`: `VK_KHR_external_memory`, `VK_KHR_external_semaphore` enabled on A's device by the
  layer (promoted to core; harmless).

Not errors. For a present-bound transfer the conventional masks are dstStage `BOTTOM_OF_PIPE` (or `NONE`) with
dstAccess 0 on the way to `PRESENT_SRC_KHR`; `ALL_COMMANDS` as the first barrier's srcStage is deliberate (it orders the
copy after a present without wait semaphores) and should stay. P1 keeps both helpers, so these stand after the rewrite.

## 4. Mesa gfxstream leaks on its own failed `vkCreateInstance` (Info; not ours) [TOOL] [REPRO]

LeakSanitizer reports 4 small allocations (54 bytes) per process in mirror / AFR runs:
`vk_strdup <- vk_instance_init (vk_instance.c:108) <- gfxstream_vk_CreateInstance (gfxstream_vk_device.cpp:344) <-
bring_up_cand (icd.cpp:688)`. The layer's device-B bring-up tries a private instance on every loaded ICD;
gfxstream (installed by `mesa-vulkan-drivers`, no device in the container) returns `VK_ERROR_INCOMPATIBLE_DRIVER` (layer log
`MIRROR_ICD_DIAG candidate path=.../libvulkan_gfxstream.so skipped="vkCreateInstance failed: VkResult -9"`) after
`vk_instance_init` without `vk_instance_finish`: the strings leak inside the driver and there is no handle to destroy.
The loader's own instance creation on gfxstream succeeds in the same process (its log: "treated as a 1.0 ICD" and later
"Removing driver libvulkan_gfxstream.so due to not having any physical devices"), which suggests the loader passes
gfxstream a different apiVersion than the layer's bring-up (the application's); not investigated further, harmless on
real machines (the ICD is skipped either way). Suppressed in `scripts/sanitize/lsan.supp` with this proof.

## 5. What the sanitizers ran, and what they cannot see

ASan + UBSan (`-fsanitize=address,undefined`, `-fno-sanitize-recover=undefined`, leak checking, `detect_odr_violation=2`,
`check_initialization_order=1`) and TSan, each over 44 processes: ctest (all five suites), the no-layer baseline, the mirror
full smoke list one scenario per process plus windowed present, AFR `exec=both` + verify, `exec=owner` ab / b / aab, AFR
with `WDB_HUD=full` and `WDB_TEST_AFR_MARK=1`, swapchain recreation (`present_static --present-case recreate`, 100 frames,
and `two_swapchains`), the mirror B stall under degrade (compute, after_degrade, after_degrade_mt) and lost, the AFR
handover stall (afr_clear, afr_draw), vkcube under AFR (uninstrumented, runtime `LD_PRELOAD`ed), a bogus `WDB_GPU_B`
(pass-through), mirror record_only. Result: no report with a layer frame. LeakSanitizer ran in every process (the gfxstream
suppression is counted in each `san.<pid>`).

ThreadSanitizer's reports are all inside lavapipe / LLVM, with no layer frame in an access stack. Final run (29):
`lp_fence_destroy`
(`lp_fence.c:130-131`, the fence's mutex destroyed by the thread that dropped the last reference while a rasteriser thread
last held it: lavapipe's reference count is an uninstrumented atomic, invisible to TSan) 24, `llvm::TimerGroup::TimerGroup`
(LLVM's static initialisation) 5; earlier runs also showed Mesa's `util_queue_thread_func` / `util_barrier_wait`
(`u_queue.c:294`, `u_thread.c:191`, the disk-cache queue's barrier), timing-dependent. The layer appears in some of them only as the creator of a mutex or thread (`entry.cpp:282`, the instance creation that
loads lavapipe), which the classifier rightly ignores.

Limits. lavapipe is one queue family and one queue per family in practice, executes B on host threads, and the smoke
scenarios present, acquire, get swapchain images and destroy swapchains on one thread; the sanitizers only see what runs.
Not exercised: a present on one thread concurrent with `vkGetSwapchainImagesKHR` / `vkDestroySwapchainKHR` of the same
swapchain on another, more than one A queue family, the dma-buf transport, real RADV.

From reading those paths [CODE], one formal data race, low: the publication of `AfrSwap::made`. `make_proxies`
(`afr_present.cpp:784`, called from the application's first `vkGetSwapchainImagesKHR`, `sync.cpp:1568`) fills the
swapchain's proxies, staging buffers and semaphores and sets `s->made = true` (`afr_present.cpp:904`) under `AfrSwap::mu`
only; it then takes `HandoverDev::mu` just to append `s` to `ho->live` (`afr_present.cpp:907-910`). `handover_impl` does not
find the `AfrSwap` through `ho->live`: it reaches it through the swapchain wrapper's `ext` (`afr_present.cpp:454-456`) and
reads `s->made`, then `s->proxy`, `s->sa`, `s->sem`, under `HandoverDev::mu` only (`afr_present.cpp:448, 460`). Nothing orders
the plain write of `made` before that read when a present's critical section on `HandoverDev::mu` runs before
`make_proxies` takes it; and a reader that sees `made == true` early has no happens-before on the objects it then uses.
It can only happen if an application calls `vkGetSwapchainImagesKHR` for the first time on one thread while presenting
the same swapchain on another (the swapchain is not externally synchronised for `vkGetSwapchainImagesKHR`); an application
that gets the images before acquiring, as every real one does, orders it itself. `AfrSwap::released` is not part of it:
on `make_proxies`' failure path (`afr_present.cpp:894-902`) `made` stays false, and `handover_impl` tests `!s->made` before
`s->released` (`afr_present.cpp:460`), so it never reads `released` for such a swapchain. **Fix:** set `made` inside the
`HandoverDev::mu` section with the `push_back` (or make it `std::atomic<bool>`, stored with release after everything it
publishes and loaded with acquire in `handover_impl`), so a handover that sees `made` also sees the proxies. P1 rewrites
`make_proxies` (P1 section 3): the rewrite should publish the swapchain's handover state the same way.

## 6. The validation layer and the layer's own calls (answer to the lane's question)

The premise that VVL sits between the application and WDB does not hold with the loader on the bench (1.4.309): implicit
layers are placed above the layers named in `VK_INSTANCE_LAYERS`, so the normal arrangement is application, WDB, VVL,
driver (sub-check 3.2 records the chain from `VK_LOADER_DEBUG=layer`). VVL therefore already validates everything WDB
sends to A: the handover's command buffers and objects, the swapchain usage it adds, the HUD's pass, the topology
probes, and the application's calls as WDB forwards them. Proven by a positive control: VVL reports the layer's own failed
dma-buf probe allocation on A (`BestPractices-Error-Result vkAllocateMemory ... VK_ERROR_OUT_OF_DEVICE_MEMORY`, next to the
layer log's `probe name=dmabuf result=no/VK_ERROR_OUT_OF_DEVICE_MEMORY`), and the reverse arrangement (WDB made explicit
and listed after VVL: the "oracle", 3.3) does not. The mirror bench's 5.3 has therefore been validating WDB's A-side
output all along; what was missing was AFR under VVL and the failure paths. The oracle is how the bench attributes an
error: reported in the normal chain only, the layer's; in both, the application's.

"Proxies never reach A" is covered by the same runs: VVL wraps A's handles, so a B handle passed to A would be reported
as an invalid handle; none was, in mirror, `exec=both`, `exec=owner` and the stalls. Device B itself is not validated:
see `docs/SANITIZE.md` section 5 for what loading VVL between WDB and the ICD (WP10) would take.

## 7. 2026-11-18 (s2c-vvl): the validation layer at depth 2, isolated

Open after the wave 2 verification of 5edcdf6: `test-sanitize-lavapipe.sh` 3.6 failed on `SYNC-HAZARD-WRITE-AFTER-PRESENT`
and `UNASSIGNED-VkPresentInfoKHR-pImageIndices-MissingAcquireWait` (afr `exec=owner`, ab / b / aab and the HUD case, depth 2 by
default), and 3.8 was WARN in one run and FAIL in the next. Ruling 29's classification rested on a chain trace by hand and a
barrier experiment; the mechanism inside VVL was not isolated. It is now, for both messages, against the source of the VVL in
the bench image. Everything below was run on lavapipe (Mesa 25.0.7) in the sanitizer bench image, arm64.

**Source.** The image's `vulkan-validationlayers 1.4.309.0-1` is Debian's build of the upstream tag `vulkan-sdk-1.4.309.0`
with no patches (`debian/patches/series` is empty; `apt-get source vulkan-validationlayers=1.4.309.0-1`). The files quoted
below have the same MD5 in Debian's source package and at the tag (commit 3ba0e590). Line numbers are the tag's.

### 7.1 Where VVL sits, and what it sees

The loader orders the chain application, implicit layers, environment-enabled explicit layers (`VK_INSTANCE_LAYERS`),
application-enabled explicit layers, driver: `docs/LoaderApplicationInterface.md` "Overall Layer Ordering" (the figure
`loader_layer_order_calls.png`) at the loader's tag `vulkan-sdk-1.4.309.0`, and in code `loader_enable_instance_layers`
(`loader/loader.c:4379-4387`: "Add any implicit layers first", then "Add any layers specified via environment variable next").
WDB is implicit, the benches name VVL in `VK_INSTANCE_LAYERS`, so the order is application, WDB, VVL, driver. The layers' own logs
prove it on every step 3 run: 3.2 records `VK_LOADER_DEBUG=layer`'s device callstack (`<Application>`, `<Loader>`,
`VK_LAYER_WDB_afr`, `VK_LAYER_WDB_sync_trace`, `VK_LAYER_KHRONOS_validation`, `<Device>`), VVL reports the layer's own failed
dma-buf probe allocation (a call no application makes) and does not in the oracle chain (3.3), and at depth 2 VVL names the
present thread's ring-entry command buffers (`VkCommandBuffer 0xaaaaf381b1f0` below is `AFR_RING entry=6 a_in=0xaaaaf381b1f0`).

So VVL sees **what WDB sends to device A, and only that**: WDB's own calls (the forward submit, the present thread's copy-ins,
stale barriers and real presents, the HUD's pass, probes) and the application's calls as WDB forwards them (B frames' command
buffers replaced by the xfer variant or left out, the application's `vkQueuePresentKHR` not passed down at all under the
deferred present: its semaphores are consumed by the forward submit and the image is presented later by the present thread). It
never sees the application's calls as the application made them. The premise of ruling 29 ("the validation layer sits above the
present thread's real present") is wrong: VVL sees the real present and every call before it. Neither message is a matter of
position; both are bookkeeping in VVL 1.4.309 about a sequence it sees completely.

The new trace layer `VK_LAYER_WDB_sync_trace` (`scripts/sanitize/sync_trace_layer.cpp`) sits in that same place (named before
VVL in `VK_INSTANCE_LAYERS`, so between WDB and VVL) and writes the sequence VVL validates, with VVL's handle values: submits
(waits with stages, command buffers, signals), presents, acquires, fence waits, command-buffer begins, image barriers and the
swapchain images. `#n` below is a line of such a trace.

### 7.2 SYNC-HAZARD-WRITE-AFTER-PRESENT: a false positive of VVL 1.4.309 (artefact, fixed upstream)

**One report, completely.** Run: `afr_clear`, `WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab`, depth 2, 12 frames, 6 swapchain images, one
acquire semaphore S = `0x3c000000003c` reused every frame (the scenario waits frame k-1's fence before acquiring for frame k).
VVL, with `syncval_message_extra_properties`:

```
vkQueuePresentKHR(): WRITE_AFTER_PRESENT hazard detected. vkQueuePresentKHR presents swapchain image 0 (VkImage 0x240000000024
from VkSwapchainKHR 0x230000000023), which was previously written by another vkQueuePresentKHR command.
prior_access = SYNC_PRESENT_ENGINE_SYNCVAL_PRESENT_PRESENTED_SYNCVAL   write_barriers = 0
```

- The image: swapchain image 0, `VkImage 0x240000000024`.
- The present VVL believes came first: `#38`, frame 0's present, made inline by the application thread inside its own
  `vkQueuePresentKHR` (`AFR_PRESENT frame=0 seq=0 kind=inline`): the only earlier present of image 0.
- The write it objects to: `#160`, the present thread's real present of frame 6 (`AFR_PRESENT frame=6 seq=6 kind=a queued=2`,
  an A frame queued behind a B frame). Its chain, every wait at `ALL_COMMANDS`, one queue:
  `#127` acquire of image 0 with S (after `#38`) -> `#134` the application's frame-6 submit (its A command buffer: UNDEFINED ->
  TRANSFER_DST, clear, -> PRESENT_SRC) waits S, signals 0x36 -> `#136` the forward submit made in the application's
  `vkQueuePresentKHR` (application thread, no command buffer) waits 0x36, signals ring entry 6's fwd 0x57 -> `#158` the present
  thread's submit for the A record (no command buffer) waits 0x57, signals the image's layer semaphore 0x30 -> `#160` waits 0x30.
- The B-frame flavour in the same run: `vkCmdPipelineBarrier (from VkCommandBuffer 0xaaaaf381b1f0 ...) writes to VkImage
  0x250000000025`, the copy-in barrier (UNDEFINED -> TRANSFER_DST) of ring entry 6's `a_in`, recorded and submitted (`#178`) by the
  present thread on the application's queue, waiting 0x5b <- `#162` forward submit of frame 7 <- 0x37 <- `#146` frame-7 submit
  waiting S <- `#139` acquire of image 1 (after `#70`, frame 1's real present, the "prior" present). Same mechanism.

**Why VVL orders them that way** (`layers/sync/`):

1. The acquire wait synchronises the old present, for the acquired image only: `RecordAcquireNextImageState`
   (`sync_validation.cpp:3217`) makes a queue-less batch from a snapshot of the presenting batch's whole context
   (`SetupAccessContext`, `sync_submit.cpp:505`: `access_context_.ResolveFromContext(presented.batch->access_context_)`) and
   registers it as S's signal; `#134`'s wait on S runs `QueueBatchContext::ResolveSubmitSemaphoreWait` (`sync_submit.cpp:372`),
   which applies `ApplyAcquireNextSemaphoreAction` (present engine -> the wait's stages) to the acquired image's range and then
   "Grab[s] the re[st] of the presenting QBC, with no effective barrier" (`ResolveFromContext(noop_barrier_op, from_context)`,
   line 385-388). `#134`'s own writes then make image 0's newest write an ordinary, barriered one.
2. A fence wait erases completed accesses, but never a present: `#137` the application waits frame 6's fence (`0x3d`, it retires
   frame 6 before acquiring for frame 7). `SyncValidator::WaitForFence` (`sync_validation.cpp:220`) -> `ApplyTaggedWait` over
   every batch context it tracks (`ForAllQueueBatchContexts`: each queue's last batch, every batch referenced by a pending
   semaphore signal, the swapchains' present batches) -> `QueueBatchContext::ApplyPredicatedWait` (`sync_submit.cpp:283`)
   erases each access the predicate covers. `WaitQueueTagPredicate` (`sync_access_state.cpp:604`) covers a write on that queue up
   to the fence's tag `&& !write_state.IsIndex(SYNC_PRESENT_ENGINE_SYNCVAL_PRESENT_PRESENTED_SYNCVAL)`. `#134`'s write to image 0
   is covered: image 0's entry disappears from those contexts, and with it the only record that `#38` was synchronised.
3. Older contexts still hold image 0 as "written by `#38`, no barrier", and are imported after the erasure. Two routes in this
   run: `#146` (frame 7's submit) waits S from `#139`, the acquire of image 1, whose snapshot is the context of `#70` (frame 1's
   present, made after `#38` and before `#134`), and step 1's "rest of the presenting QBC" import brings image 0's stale entry in;
   `#153` (the present thread's copy-in for frame 5) waits fwd 0x53 from `#123`, frame 5's forward submit, submitted before `#134`.
   `ResourceAccessState::Resolve` (`sync_access_state.cpp:383`) would keep the newer write, but the newer write was erased, so the
   stale present comes back unbarriered and every later batch on the queue inherits it through `ResolveLastBatch`
   (`sync_submit.cpp:404`).
4. `#160`: `DoQueuePresentValidate` (`sync_submit.cpp:440`) detects `PRESENTED` against image 0's state: prior write `#38`'s
   present, `write_barriers = 0`: WRITE_AFTER_PRESENT. A copy-in barrier after the same sequence is reported the same way.

Why only at depth > 0: at depth 0 frame k's present happens inside the application's call, before the application waits frame
k's fence; the newest write to the image is then that present, which fence waits never erase and which is newer than any stale
copy. Why only the layer's command buffers and the present are named: the application writes an image only after re-acquiring
it, and that acquire's barrier covers every present older than the acquire, stale copies included (`LastWriteTag() <= acq_tag_`).
The barrier added to the forward submit in ruling 29's experiment could not help: nothing is missing from the chain.

**The real order is right, in every run.** `scripts/sanitize/vvl_check.py` checks the trace: every present and every
layout-transition write of a swapchain image (and any command buffer VVL names) must come after the acquire that returned the
image after its previous present, with no present of the image in between, and its batch must reach that acquire's semaphore
signal through submitted semaphore waits. Over more than 160 traced runs (every 3.6 configuration repeatedly, the 3.8 stalls,
the 17.1 / 17.2 / 17.5 / 18.6 configurations, stock and patched VVL) not one use failed. The check is not vacuous: removing the
wait from one copy-in submit of a recorded trace fails that copy-in and its present; moving an acquire after its use fails too.
The case of the same image index acquired again while an older record for it is still queued cannot arise: the driver returns
image i only after its real present, so the trace always shows acquire(i) -> uses -> present(i) -> acquire(i); the image's
layer semaphore `sem[idx]` would otherwise be signalled twice (`VUID-vkQueueSubmit-pSignalSemaphores-00067`), which VVL never
reported. No stale ring entry is reused: a reused entry's `fwd` would resolve to another frame's forward submit and fail the check.

**Proof by experiment (driver calls unchanged).** VVL 1.4.309 built from that source package, with a patch that is switched on
only by an environment variable, so one binary runs both arms and WDB, the application and every call to the driver are
identical (the patch changes only VVL's bookkeeping; the traces of both arms pass the check). With `VVL_EXP_SYNCED_PRESENT=1`
a present access whose image was re-acquired and whose acquire semaphore a submit has waited counts as complete for a later
queue / fence wait (the idea of upstream's fix below, reduced to one queue):

```
sync_submit.cpp, ResolveSubmitSemaphoreWait, acquired-image branch:
+        if (syncval_exp::On() && signal_info.acquired_image->present_tag != kInvalidTag)
+            syncval_exp::NoteSynced(signal_info.acquired_image->present_tag, signal_info.acquired_image->acquire_tag);
sync_access_state.cpp, WaitQueueTagPredicate / WaitTagPredicate (write predicates):
+    if (syncval_exp::On() && write_state.IsIndex(SYNC_PRESENT_ENGINE_SYNCVAL_PRESENT_PRESENTED_SYNCVAL))
+        return syncval_exp::Synced(write_state.Tag(), tag);   // acquire tag <= the wait's tag
```

| Every 3.6 configuration (9 + HUD), twice | runs with WAP | WAP messages |
|---|---|---|
| gate off (stock behaviour, same binary) | 19 / 20 | 85 |
| `VVL_EXP_SYNCED_PRESENT=1` | 0 / 20 | 0 |

A narrower variant that only drops step 1's whole-context import left WAP in 14 / 20 runs (52 messages, against 70 with the
import): the stale entry also arrives through ordinary semaphore waits on batches older than the acquire wait (route `#153`
above), so the erased-then-reimported present, not one import, is the cause. With both experiment gates (this one and 7.3's) the
3.6 set gave no message at all in 2 x 10 runs, and the 17.1 / 17.5 / xfer-scenario / own-queue configurations none in 15 runs.

**Upstream.** Fixed after 1.4.309 by `086adf1d` (2025-09-12, "sync: Track synchronized present accesses: This fixes the problem
that import of accesses from another batch context can introduce unsynchronized present accesses, even though such accesses were
already properly synchronized. This results in false positives."), with `90e06ebf` (2026-04-29) and `da7669ad` (2026-09-28),
"Fix tracking of synchronized present accesses" 1 and 2. Not in the bench image's VVL.

**Decision: (b), an artefact of VVL 1.4.309's synchronisation bookkeeping.** No layer change.

### 7.3 MissingAcquireWait: a false positive of VVL 1.4.309 (artefact, fixed upstream)

The check is `CoreChecks::ValidateImageAcquireWait` (`layers/core_checks/cc_wsi.cpp:721`):

```
semaphore_was_waited = in_wait_list || !semaphore->CanBinaryBeWaited();      // line 749
```

`vvl::Semaphore::CanBinaryBeWaited` (`layers/state_tracker/semaphore_state.cpp:261`) looks at the semaphore's **latest** time
point (`timeline_.rbegin()`) and returns `!timepoint.HasWaiters()`; the swapchain image only remembers which semaphore its
acquire used (`vvl::Swapchain::AcquireImage`, `image_state.cpp:597`), not which signal. So the question asked at the present is
"is S's newest signal still unwaited", not "was the signal of this image's acquire waited". In the run of 7.2: image 2 is
acquired with S at `#53`, `#60` waits S (the acquire was waited), `#71` acquires image 3 with S again, the present thread presents
image 2 at `#81`, and the application's wait for `#71`'s signal comes at `#84`. At `#81` S's newest signal (`#71`) has no
waiter: reported. The earlier engineer's explanation (the application re-signals S with its next acquire before the deferred
real present) is right against the source. It needs the deferral (at depth 0 the present precedes the next acquire) and an
acquire semaphore reused before the present; whether the application's next acquire lands in that window is timing.

**Experiment.** Gate `VVL_EXP_ACQUIRE_WAITED=1` in the same build: the swapchain image records the semaphore's internal payload
counter at its acquire (`exp_acquire_payload`), and the check also counts the acquire as waited when S has been signalled again
since (a binary semaphore can only be re-signalled after its previous signal was waited; VVL itself reports the double signal):

| Every 3.6 configuration (9 + HUD) | MissingAcquireWait |
|---|---|
| no gate | 26 messages in 7 / 10 runs |
| `VVL_EXP_ACQUIRE_WAITED=1` | 0 in 10 runs (WAP unchanged: 38) |

The trace confirms the condition directly: in every traced run every present's acquire semaphore was waited before the present
(`acquire_unwaited=0`), and in most of them S was re-signalled before the deferred present (`acquire_resignalled`, e.g. 10 of 12
presents in 7.2's run). Upstream replaced the check after 1.4.309 (`7dd19826`, 2025-10-21, "layers: Fix acquire semaphore
validation"): the swapchain image now carries `acquire_semaphore_status == WasWaitedOn`, set when the acquire's signal is waited.

**Decision: (b), an artefact.** No layer change.

### 7.4 Step 3.8: WARN, then FAIL

Last night's two runs (`v/l8a.log`: 3.8 WARN; `v/l8b.log`: 3.8 FAIL) differ only in MissingAcquireWait: both have the test
tool's `VUID-VkImageViewCreateInfo-image-04441` (the application's: WARN); the FAIL run also has MissingAcquireWait in
`vvl-afr-stall-afr_clear` and `-afr_draw`, reported only below WDB and therefore counted as the layer's. Neither run has
`VUID-VkPresentInfoKHR-pImageIndices-01430`, and 12 further stall runs (afr_clear / afr_draw, depth 0 and 2, 3 each) had none:
no path presents an image in the wrong layout. The flaw was the step: it ran the handover stall only at the default depth 2, so
(a) a timing-dependent artefact of the deferred present decided the result, and (b) ruling 28's depth-0 transition
(`stale_present`, the case finding 1 was about) was not exercised by 3.8 at all.

Fixed: 3.8 runs the afr handover stall at depth 0 and 2 (afr_clear, afr_draw) and afr_draw at depth 0 with the xfer variant
off, requires `AFR_DROP ... shown=stale` wherever A skipped the frame's render work, fails on any `-01430`, and judges messages
with the shared list (7.5). afr_clear at depth 0 needs no transition: its command buffer has no render work, so A runs it in
every frame (`a_cbs_skipped=0`) and the failed frame is A's own complete frame, in PRESENT_SRC by A's barrier. Finding 2 is
fixed (`Ctx::image2d` makes a view only for a view-capable usage), so 3.8 is PASS, not WARN.

### 7.5 One list of exceptions for both benches

`scripts/sanitize/vvl-exceptions.tsv` (message ID, conditions, evidence: this section), judged by
`scripts/sanitize/vvl_check.py` on the run's validation output, trace and layer log; used by `test-sanitize-lavapipe.sh` step 3
(every normal-chain run has the trace layer; a listed message whose conditions hold is a `VVL_EXCEPTION`, everything else goes
to the oracle comparison as before) and by `test-afr-lavapipe.sh` 17.1, 17.2, 17.5 and 18.6 (everything not excepted fails).

| id | message | allowed only when |
|---|---|---|
| VX1 | `UNASSIGNED-VkPresentInfoKHR-pImageIndices-MissingAcquireWait` | the run deferred presents (a swapchain with depth >= 1 and `presents_deferred_a + presents_deferred_b > 0`), and the trace shows every present's acquire semaphore waited before the present, and the message's image and semaphore are such a traced acquire |
| VX2 | `SYNC-HAZARD-WRITE-AFTER-PRESENT` | the run deferred presents, and the trace check of 7.2 passes for every present and layout-transition write of every swapchain image, and the message's present or (command buffer, image) is one of the checked uses |

Without a trace, at depth 0, or with any chain failure in the run, both are unexplained. They are tied to VVL 1.4.309; when the
image's VVL is updated past the upstream fixes the list should become empty (re-check, do not keep entries that no longer occur).

### 7.6 Results (worktree s2c-vvl, on 5edcdf6)

- `test-sanitize-lavapipe.sh --steps 3`: PASS, every sub-check PASS (3.1-3.8); 39 runs in the normal chain, 65 messages
  excepted (VX1 / VX2), layer's 0, application's 0. 3.8 now runs 5 afr stall cases (depth 0: afr_clear, afr_draw, afr_draw with
  the xfer variant off; depth 2: afr_clear, afr_draw): every one without `-01430`, the ones A skipped shown stale.
- `test-afr-lavapipe.sh` (all steps but the twin-only 11): PASS. 17.1: 8 cases, `AFR_DROP reason=handover_failed` at depth 0 and
  `handover_timeout` at depth 2, the negative control still shows `-01430` without the fix; 17.2: 14 configurations at depth 2,
  only VX1 / VX2 seen, all excepted on the trace; 17.5 no message; 18.6: VX1 / VX2 only.
- `test-mirror-lavapipe.sh`: PASS (wdb_smoke changed).
- No layer source changed, so the native loop was not needed; the Linux build, ctest and `gen.py --check` ran in the AFR bench's
  step 1.

### 7.7 What is still open

- lavapipe only: one queue family with one queue. On a GPU with a second queue (the own queue of P9 on another family) VVL
  1.4.309 has a further race (`PreCallValidateQueuePresentKHR` calls `ClearPending()` for all queues without the submit mutex,
  fixed upstream in `196b5e2b`); the list's conditions still require the trace proof, so new messages there fail the bench, but
  their analysis is not done.
- The trace check covers presents and layout-transition writes (image barriers); a draw or copy VVL names in a command buffer
  without a barrier on the image is checked submit by submit (`check_cb_on_image`), which no run has needed yet.
- The trace layer writes acquires after they return and submits / presents before they are passed down; across threads the
  order is exact for the relations the check uses (an acquire is returned only after the image's present was issued; a wait is
  submitted only after its signal), not for unrelated calls.

## Real driver (RTX 5080), 2026-11-18

The first sanitizer and soak runs on real hardware: the owner's PC (NVIDIA RTX 5080, driver 615.78.08 open kernel module,
CachyOS, KDE Plasma 6.8.1 Wayland with XWayland; facts in the run notes), one card acting as both devices
(`WDB_TEST_SAME_DEVICE=1`, `WDB_GPU_A=0000:01:00.0`), commit 5edcdf6 plus this lane's tools. Native build (g++ 16.2, cmake
4.4, ninja): the normal build's ctest passes (7/7 suites). Every GPU run held the shared GPU lock and was bounded; nothing
was installed, the owner's installed WDB was left alone (a private manifest named by `VK_IMPLICIT_LAYER_PATH`; the first
lines of each layer log name the private build). Method for the sanitizer runs: `docs/SANITIZE.md` section 7.

### R1. ASan + UBSan: no report the layer's own code is responsible for [TOOL] [REPRO]

`-DWDB_SANITIZE=address,undefined`, `wdb_smoke --no-fork`, one scenario per process, windowed (XWayland, xcb), with
`fast_unwind_on_malloc=0` and the `nodlclose.so` shim (SANITIZE.md section 7: without them the driver's leak reports
are cut short or print `<unknown module>`, and the classifier's verdict means nothing). 44 processes, every scenario
`result=pass`, AFR `state=on` in every AFR run, transport dmabuf (both self-tests ok):

- AFR `exec=owner` pattern ab at `WDB_AFR_DEPTH=2` and `=0`: afr_clear, afr_draw, afr_inflight, afr_deep, afr_recreate,
  afr_idle, afr_acquire, afr_late, afr_mixed (18); afr_fullsize (2560x1440, 30 frames); patterns b and aab (afr_draw);
  `exec=both` + verify (afr_clear, afr_draw, afr_inflight); `WDB_HUD=full`; `WDB_AFR_TRANSPORT=hostptr` and `=memcpy`;
  `WDB_AFR_PRESENT_QUEUE=own`. 60 frames each unless named.
- Mirror, `b_exec=full`, `WDB_MIRROR_STRICT=1`: the bench's full list of 15 scenarios plus windowed present.
- Afterwards, vkcube (uninstrumented, its default WSI, 600 frames) under AFR `exec=owner` with the runtime and the shim
  `LD_PRELOAD`ed: `frames=600`, `handover_fail=0`, 15 leak reports, none with a layer frame.

Results: no AddressSanitizer error (no overflow, use-after-free, double free, alloc-dealloc mismatch, ODR violation), no
UndefinedBehaviorSanitizer report, no `MIRROR_LEAK`. Every process ends in LeakSanitizer reports (exit 86), all of them
also in the same scenario run without the layer (`WDB_ENABLE=0`) except the ones listed under R2. `classify.py` calls 211
leak reports in 29 processes (every windowed one) the layer's (each has a layer frame on its allocation stack); `alloc_site.py` (new, SANITIZE.md
section 7) shows that in every one the allocation is made inside the NVIDIA driver under a call the layer forwards, none by
the layer's code:

| Allocating module | Layer frame (the forwarded call) | Reports | Also without the layer |
|---|---|---|---|
| `libnvidia-glcore` (1392 + 2800 bytes per swapchain) | `hw_vkDestroySwapchainKHR` (`sync.cpp:1909`) | 93 | yes: the same sizes and counts under `~AfrSwap` (`sc_afr.cpp:144`) |
| `libnvidia-glcore` (1392 + 2800 bytes) | `hw_vkCreateSwapchainKHR` (`sync.cpp:1874`, the forward to A) | 6, afr_recreate only (the scenario's creations with `oldSwapchain`) | yes: afr_recreate without the layer leaks the same 1392 / 2800-byte objects under its creates with `oldSwapchain` (`sc_afr.cpp:119`), destroys (`:144`) and early destroy (`:150`) |
| `libxcb` (32-byte reply, via `libGLX_nvidia`) | `hw_vkCreateSwapchainKHR` (`sync.cpp:1874`) | 66 | yes: 2 per swapchain under `sc_afr.cpp:119` |
| `libxcb` (32 bytes) | `edit_swapchain_ci` (`afr_present.cpp:1123`): the layer's own `vkGetPhysicalDeviceSurfaceCapabilitiesKHR` | 44 | no: see R2 |
| `libxcb` (32 bytes) | `edit_swapchain_ci` (`afr_present.cpp:1134`): `vkGetPhysicalDeviceSurfaceSupportKHR` for the own present queue | 1 | no: see R2 |
| `libxcb` (32 bytes) | HUD `pick_family` (`hud/render.cpp:422`): `vkGetPhysicalDeviceSurfaceSupportKHR` | 1 | no: see R2 |

Command (on the machine, under the lock): `ASAN_OPTIONS=detect_leaks=1:halt_on_error=1:exitcode=86:detect_odr_violation=2:
check_initialization_order=1:fast_unwind_on_malloc=0:malloc_context_size=64:log_path=<dir>/san
LD_PRELOAD=/usr/lib/libasan.so.8:<dir>/nodlclose.so VK_IMPLICIT_LAYER_PATH=<private manifest dir> WDB_ENABLE=1 WDB_MODE=afr
WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab build-asan/tools/wdb_smoke/wdb_smoke
--no-fork --windowed --frames 60 --scenario afr_draw`, then `classify.py` and `alloc_site.py` on the `san.<pid>` file.

### R2. NVIDIA leaks an xcb reply on every surface query; the layer's own queries add to it (Info; not ours) [TOOL] [REPRO]

NVIDIA's `vkGetPhysicalDeviceSurfaceCapabilitiesKHR` and `vkGetPhysicalDeviceSurfaceSupportKHR` on an xcb surface leak
the reply of an X request (32 bytes, allocated by `xcb_wait_for_reply` inside `libGLX_nvidia`); the application's own queries
leak the same way (`sc_afr.cpp:67-71`, `vk.cpp:502` in the no-layer run). The layer makes such queries of its own: one
`GetPhysicalDeviceSurfaceCapabilitiesKHR` per AFR swapchain creation (`edit_swapchain_ci`, for the usage the handover adds
and the depth plan), one `GetPhysicalDeviceSurfaceSupportKHR` per swapchain with the own present queue (P9) and one in
the HUD's `pick_family`. Measured: afr_draw creates one swapchain and leaks 4 such replies with the layer, 2 without (the
two extra at `afr_present.cpp:1123`); afr_recreate (three swapchains) 12 with the layer, 6 without. About 64 bytes per swapchain creation, in the driver; nothing to fix in the layer
(the queries are needed and their results are correct). A caching of the capabilities per surface would remove the
layer's share but would also return stale capabilities after a resize: not worth it for 64 bytes per recreation.

### R4. Soak, normal build: no growth, every zero counter zero [TOOL] [REPRO]

`RelWithDebInfo` build, `WDB_MODE=afr WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_TEST_B_EXEC=full`, windowed 1280x720
(afr_fullsize 2560x1440), 3000 frames per process (vsync-bound at 120 Hz, about 25 s), `wdb_smoke --no-fork`, RSS sampled
every second from `/proc/<pid>/status`, the card's used memory from `nvidia-smi` before and after each run. Per run: every
scenario `pass`; from the destroy `AFR_STATS` line `frames=3000`, `handover_fail=0`, `xfer_bad=0`, `depth_overflow=0`,
`b_submit_watch_trips=0`, `presents_stale=0`; no `MIRROR_LEAK`; `b_state=healthy`; no stall (every run finished well
inside its 100 s bound).

| Scenario | Depth 2: RSS MB at 20 / 50 / 90 % of the run | Late results (depth 2) | Depth 0: RSS MB at 20 / 50 / 90 % | Late (depth 0) |
|---|---|---|---|---|
| afr_draw | 217.1 / 218.6 / 218.8 | 0 | 190.3 / 190.3 / 190.3 | 0 |
| afr_deep | 216.8 / 218.3 / 218.5 | 5 | 189.9 / 189.9 / 190.0 | 0 |
| afr_recreate | 216.8 / 218.0 / 218.2 | 5 | 189.9 / 189.9 / 189.9 | 0 |
| afr_idle | 215.5 / 216.9 / 217.6 | 2 | 188.6 / 188.7 / 188.7 | 0 |
| afr_acquire | 216.9 / 218.1 / 218.3 | 6 | 189.6 / 189.6 / 189.6 | 0 |
| afr_late | 216.8 / 218.1 / 218.4 | 2 | 189.8 / 189.8 / 189.8 | 0 |
| afr_mixed | 217.0 / 218.3 / 218.6 | 3 | 189.9 / 189.9 / 189.9 | 0 |
| afr_fullsize | 314.5 / 315.7 / 316.9 | 6 | 222.7 / 223.2 / 223.2 | 0 |

- **RSS.** Depth 0 is flat to within 0.6 MB. Depth 2 sits about 27 MB higher (afr_fullsize 92 MB higher: more full-size
  images in flight; not broken down further) and climbs about 1.5 MB in its first 25 s. A 9000-frame afr_draw at depth 2
  (75 s) shows it is a warm-up, not a leak: 217.1, 218.0, 218.5, 218.7, 218.8 MB in the first 25 s, then 218.8-218.9 MB flat
  for 40 s (a 0.6 MB step at teardown). Without the layer the same scenario is flat at 139.1 MB. Mirror windowed `present`,
  9000 frames: flat at 173.3 MB (0.4 MB step at teardown).
- **Card memory.** Used memory before and after each run is within the noise of the shared desktop (817-834 MiB, with other
  engineers' runs and KWin on the same card); no run left memory behind (after-values 817-821 MiB throughout).
- **Late results.** Only at depth 2 and only in a process's first six frames: every one is `VK_SUBOPTIMAL_KHR` for frames
  1-6, delivered by a later present (or acquire), never later in the run. The window is still being mapped and placed by
  KWin then; the real present's SUBOPTIMAL arrives a frame late through the deferred path as designed (AFR.md section 12).
  At depth 0 none were counted (the real present's result goes straight back to the application).
- **Mirror loops** (`WDB_MODE=mirror WDB_TEST_B_EXEC=full`, back-to-back processes for 75 s each; `wdb_smoke` runs a
  scenario name once per process, so the loop is of processes): churn 54 processes, mt_record 125, mt_submit 125, every one
  `pass`, `b_state=healthy`, `MIRROR_LEAK=0`, `drops_total=0`, no `ERROR` line; peak RSS per process 176.7 / 165.7 / 167.8 MB
  first, 176.5 / 165.9 / 167.8 MB last; card memory 823 to 821, 823 to 817, 834 to 833 MiB. The windowed present's
  `drop_missing_on_B` (3 per frame, 27000 in 9000 frames) is the documented swapchain-image case (MIRROR_LOG_FORMAT.md,
  `drops_total`).

Kernel log during and after the runs: only the known `NVRM: ... VA Space alloc failed` lines at each device creation (the
`bda_replay` probe, run notes item 3); no Xid, no fault. kwin_wayland and plasmashell alive throughout.

### R5. Window events on the real compositor [TOOL]

- **Two AFR processes at once** (one lock, started together, depth 2): instance 1 afr_draw + afr_deep + afr_recreate,
  instance 2 afr_inflight + afr_mixed + afr_idle, 1500 frames each scenario: all six `pass`, each process 4500 frames with
  `handover_fail=0`, `xfer_bad=0`, `depth_overflow=0`, `b_submit_watch_trips=0`, `presents_stale=0`, no `MIRROR_LEAK`;
  late results 9 and 2 (the first-frames SUBOPTIMAL of R4).
- **Swapchain recreation**: afr_recreate (two recreations with `oldSwapchain`, the old one destroyed after the first present
  on the new one, without a wait idle) passed at depth 2 and 0 for 3000 frames, under ASan (R1) and in the two-process run.
- **Resize from outside: not done.** `wdb_smoke` cannot be resized from outside by design (it fails a scenario whose
  recreated swapchain changes extent), so the plan was vkcube (which handles resize) under AFR (`exec=owner`, depth 2 and 0,
  2400 frames, xcb on XWayland) resized with `xdotool windowsize`. vkcube ran clean under the layer both times
  (`frames=2400`, `handovers=1200`, `handover_fail=0`, `presents_stale=0`, no `ERROR`), but `xdotool search` never found its
  window (not by PID: vkcube sets no `_NET_WM_PID`; not by name or class either: the window list showed only KDE's helper
  windows), so no resize was sent. Next step: give `wdb_smoke` a scenario that follows the surface's `currentExtent` on
  `VK_ERROR_OUT_OF_DATE_KHR` / `VK_SUBOPTIMAL_KHR` and resize its own window (`xcb_configure_window`) on a schedule, which
  needs no outside tool.

Run scripts (on the machine under `~/wdb-test/hw-robust/`; the ASan runner is `scripts/sanitize/real-driver-asan.sh`): one
process per scenario, `flock ~/wdb-test/.gpu.lock`, `timeout` on every process (a background `sleep` used as a timer
keeps the lock's file descriptor open after the run: avoid it in scripts that run under `flock`).

### R3. What the sanitizer runs could not see

ThreadSanitizer was not run on this machine (its runtime needs the whole process instrumented to say anything useful about
the driver's threads, and NVIDIA's are not; a TSan run would mostly produce unrestorable driver stacks). The sanitizers only
check what ran: one card as both devices (a real second card is the two-card machine's job), no device loss or stall (not
injected on this machine: the owner's desktop runs on the card), and no game was run under the ASan build.

## 8. 2026-11-18 (w3-vvl-control): an end-to-end negative control, and the upstream validation layer with no exceptions

Two gaps a sceptic left in section 7: the chain check's negative controls were edits of a recorded trace, never a broken layer
run end to end; and the artefact claim rested on the trace and on reduced patches of 1.4.309, not on upstream's own fixes.

### 8.1 The negative controls (`WDB_TEST_AFR_BREAK`)

A test-only knob (off by default; `docs/AFR.md` knob table; `AFR_TEST_BREAK` log line) makes the layer commit one real
ordering fault, once per process from frame 10, in `afr_present_thread.cpp` (one marked block and two marked call sites):

| Value | The fault | VVL 1.4.309 reports | upstream VVL reports | The checker |
|---|---|---|---|---|
| `copyin_no_wait` | the present thread's copy-in waits for nothing (fwd is consumed by a second batch of the same submit) | MissingAcquireWait (the usual VX1 artefact) or nothing | nothing | 2 x `VVL_CHAIN_FAIL` (the copy-in's write and the present do not reach the acquire): rejected |
| `write_after_present` | a layout transition (UNDEFINED to PRESENT_SRC) on the image just presented, in a submit that waits for nothing | `SYNC-HAZARD-WRITE-AFTER-PRESENT` (+ VX1 artefacts) | `SYNC-HAZARD-WRITE-AFTER-PRESENT`, `UNASSIGNED-non-acquired-swapchain-image-used` | WAP unexplained, chain fail "a present lies between its acquire and this use": rejected |
| `present_no_acquire_wait` | the layer acquires an image with its own semaphore and presents it with no wait (the semaphore is never waited) | MissingAcquireWait, WAP | MissingAcquireWait, WAP | `acquire_waited` fails ("1 traced present whose acquire semaphore was never waited"), chain fail: rejected |

**The checker absorbed one.** The first run of 3.9 (on 1.4.309) excepted the only message of the `copyin_no_wait` run, a
MissingAcquireWait, as VX1: `acquire_waited` only asks whether the acquire's semaphore was waited somewhere (the application's
submit waits it), not whether the present is ordered after that wait, and the run's two `VVL_CHAIN_FAIL` lines did not fail
anything by themselves. Fixed in `vvl_check.py`: (a) a new condition `chain_clean` (no traced use of a swapchain image fails
the chain check), added to VX1 (VX2's `use_after_acquire` already required it); (b) any `VVL_CHAIN_FAIL` fails the run whether
or not VVL reported anything, and step 3 now runs the chain check on every run, not only on runs with messages; (c) in a
negative control (`--expect-fault`), any excepted message of the run fails it (absorbed).

**Why VVL is silent on `copyin_no_wait`.** On lavapipe's one queue the copy-in is submitted after the application's submit
(which waited the acquire) and begins with a barrier from `ALL_COMMANDS`; its first synchronisation scope covers every earlier
submission on the queue, so the copy-in IS ordered after the acquire by submission order, and both VVL versions agree. It is a
real fault only when the copy-in runs on another queue (P9's own queue on a second family), which lavapipe cannot show. The
chain check follows semaphores only, so it is stricter than Vulkan here (section 7.7: conservative by design) and catches it;
its expected names are therefore `SYNC-HAZARD-WRITE-AFTER-PRESENT` or `VVL_CHAIN_FAIL`.

Making `VVL_CHAIN_FAIL` fatal on every run exposed a gap of the chain check itself: the full step 3 failed 3.5 (exec=both,
depth 0, no validation message), where the Stage 2a inline handover's copy-in (no semaphore wait; it signals the present's
semaphore) follows the host's wait for the verify submit's fence, and that submit waited the application's semaphore. Host
synchronisation orders it; the check followed semaphores only. "Reaches" now also follows host waits per thread (a fence seen
signalled by `vkWaitForFences` with waitAll or one fence, or `vkGetFenceStatus`; `vkQueueWaitIdle`; `vkDeviceWaitIdle`), and
the trace's `WAITFENCES` line gained ` all=<0|1>`. Re-judged: the 40 traced runs of that step 3 and the 27 traced afr runs
of 8.2 have no chain failure; the three controls are still rejected.

The trace layer now also records `vkCmdPipelineBarrier2` image barriers and render-pass / dynamic-rendering attachments
(`ATTACH`, via the image views and framebuffers it tracks); the chain check counts both as writes. In 3.6 the HUD run traces 6
render-pass and 12 dynamic-rendering attachments, all ordered after their acquire (0 chain failures over the step).

### 8.2 The upstream validation layer with an empty list

Built unpatched in the bench image (`wdb-sanitize-lavapipe`, Debian trixie, g++ / cmake there, dependencies by the project's
own `UPDATE_DEPS`): Vulkan-ValidationLayers tag `v1.4.368` (bbe07354, 2026-11-06), checked to contain 086adf1d, 90e06ebf,
da7669ad and 7dd19826 (`git merge-base --is-ancestor`; the SDK tag vulkan-sdk-1.4.363.1 lacks da7669ad). It was mounted over
the image's manifest and `scripts/sanitize/vvl-exceptions.tsv` over an empty list; the benches were otherwise unchanged
(`test-sanitize-lavapipe.sh --steps 3 --only 3.1,3.6,3.8,3.9`, `test-afr-lavapipe.sh --steps 1,17,18`).

| Configuration | Runs (normal chain) | with deferred presents | Validation messages |
|---|---|---|---|
| 3.6 (owner ab / b / aab x afr_clear / afr_draw / afr_inflight, + HUD) | 10 | 10 | 0 |
| 3.8 (mirror degrade x3, afr handover stall d0 / d2) | 8 | 2 | 0 |
| 17.1 (stale layout, d0 / d2, ab / b, xfer on / off) | 8 | 4 | 0 |
| 17.2 (14 configurations at depth 2) | 14 | 14 | 0 |
| 17.5 (copy-in failure) | 1 | 1 | 0 |
| 18.6 (own queue stand-in, ab / b x afr_clear / afr_draw) | 4 | 4 | 0 |

"Validation messages" leaves out one `VALIDATION-SETTINGS` warning per run: upstream's notice that `VK_LAYER_ENABLES` is a
deprecated spelling of `validate_sync` (it still takes effect). On the same configurations VVL 1.4.309 reports VX1 / VX2 in
most of the runs with deferred presents (section 7.6: 65 messages excepted over step 3; 3.6 on 1.4.309 today, same code: 46 messages
excepted as VX1 / VX2 in 9 of its 10 runs). The same upstream build still reports what it should: 17.1's
negative control gives `-01430` without the fix, and the negative controls above give WAP and MissingAcquireWait. Zero
messages with an empty list is the direct proof that both messages were artefacts of 1.4.309.

Recommendation: move the bench image's validation layer to a build at or after v1.4.368 (Debian trixie ships 1.4.309) and
empty `vvl-exceptions.tsv` then; until then the list stays, judged on the trace. Evidence (outside the repository):
the scratchpad's `vvl-up/` (source checkout, build script, install, manifest, empty list, and the benches' logs under
`vvl-up/tree/wdb/build-san-logs/vvl/` and `vvl-up/tree/wdb/build-lavapipe/lavapipe-logs-afr/`).

### 8.3 Still open

- Everything is still lavapipe: one queue. `copyin_no_wait` is a real hazard only across queues; the upstream VVL has not been
  run on a two-queue configuration (the RTX 5080 machine has no VVL installed).
- `ATTACH` assumes every attachment of a render pass is written (load, store or transition). That is conservative for the
  chain check; it would only matter for a read-only attachment of a swapchain image.


## 9. 2026-11-19 (harden lane): SYNC-HAZARD-PRESENT-AFTER-WRITE under the overlapped copy (exception VX3)

### 9.1 How often, and where

AFR bench 24.8 (`afr_dep_pingpong` and `afr_dep_accum_rp`, `WDB_AFR_DEPSYNC_WAIT=cpu|gpu`, depths 2 and 0, validation layer 1.4.309
with synchronisation validation, the call trace `VK_LAYER_WDB_sync_trace` between WDB and the validation layer) was run 8 times
on the branch join-i with the F6 change: 64 runs, 32 of them under `gpu`. Every run's B frames were right (15 / 15).
`SYNC-HAZARD-WRITE-AFTER-PRESENT` (VX2, excepted on the trace) came in 18 of the 64 runs, under cpu and gpu, at depth 2 only.
`SYNC-HAZARD-PRESENT-AFTER-WRITE` came in one run: iteration 4, `gpu`, depth 2, `afr_dep_accum_rp`, two messages (presents of
swapchain images 5 and 0), next to five VX2 messages in the same run (two of them reported by `vkSignalSemaphore`, the layer's
host signal of the copy-in's timeline value). It never came under `cpu` or at depth 0.

### 9.2 What the trace shows

The message: `vkQueuePresentKHR(): PRESENT_AFTER_WRITE hazard detected. vkQueuePresentKHR presents swapchain image 5 (VkImage
0x290000000029 ...), which was previously written during an image layout transition initiated by vkCmdPipelineBarrier.` One queue
(`0xaaaaf6c23d90`). For each of the five presents of image 5 in the trace, and each of the five of image 0, every traced write of
the image since the acquire that returned it reaches the present through submitted semaphore waits (the trace's positions, one
example, image 5, frame 15):

- `#288` the application's frame submit (its command buffer moves image 5 UNDEFINED -> TRANSFER_DST -> PRESENT_SRC) waits the
  acquire semaphore 0x4c, signals 0x3b;
- `#293` the copy-in of the overlapped copy (ruling 57) waits the layer's timeline semaphore 0x52, whose value the helper
  thread signals later from the CPU (`vkSignalSemaphore`): a wait-before-signal batch, ahead of the next two on the same queue;
- `#296` the forward submit waits 0x3b, signals 0x70;
- `#313` the present thread's submit (its command buffer moves image 5 UNDEFINED -> TRANSFER_DST -> PRESENT_SRC again: the handover's
  copy-in of a B frame) waits 0x70, signals 0x35;
- `#314` the present waits 0x35.

So both writes happen-before the present as Vulkan defines it (a semaphore signal operation's first scope is every command
submitted before it on that queue, `ALL_COMMANDS`). The validation layer's message says the synchronisation it found allows
attachment and shader stages "but to prevent this hazard, it must allow Unhandled VkAccessFlagBits2 accesses at Unhandled
VkPipelineStageFlagBits2": the present engine's pseudo-access, which only the present-batch machinery of syncval uses. The
batch that signals 0x35 sits on the queue behind `#293`, which waits for a value no submit signals; syncval keeps such batches
unresolved until the host signal arrives, while the present is validated at its call.

### 9.3 Verdict, and how sure

Not a fault of the layer: the trace proves every write of the presented image ordered before the present, and the pixels were
right. It is a message of the same validation layer (1.4.309) and the same present-batch machinery as VX1 / VX2 (DECISIONS ruling
40), seen only when a host-signalled timeline wait is ahead in the queue; whether upstream's fixes of VX2 (086adf1d and the
others of section 8.2) also remove it was not checked (no upstream build was available to this lane), so it is listed as its own
exception, VX3, under ruling 40's terms: allowed only when the run's own trace proves it (`vvl_check.py` condition
`write_before_present`: every present of the named image is reached from every write of it since its acquire), the run used the
overlapped copy (`overlap_gpu`), the present was deferred (`deferred_present`) and the chain check is clean (`chain_clean`).
Unit test: `tests/tools/test_vvl_check.py` (excepted when ordered; not excepted when the present does not wait for the write's
batch, nor without the overlapped copy). Re-check with the validation layer of section 8.2's recommendation and remove VX3 with
VX1 / VX2 when the image moves.
