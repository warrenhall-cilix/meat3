# vkd3d-proton under the WDB layer: what a real D3D12 title will meet (2026-11-17)

Every target game is a D3D12 title translated by vkd3d-proton. Until today the layer had only run under its own test
application (`wdb_smoke`) and vkcube. This note records what happened when vkd3d-proton itself ran under the layer, on
lavapipe in Docker, and what that means for Stage 2b. Bench: `scripts/test-vkd3d-lavapipe.sh` (repeatable, about 7 minutes
on the dev Mac including a vkd3d-proton rebuild; logs in `build-vkd3d/vkd3d-logs/<config>/<program>/`, facts in
`build-vkd3d/vkd3d-logs/facts.txt`).

## 0. Setup and what it can and cannot show

- vkd3d-proton **v3.1** (tag, commit `4522cc1a8b1347f1ab1b0f7b14a23ed9444d95d1`, 2026-10-28) with its submodules
  (dxil-spirv `8b48f0e`, Vulkan-Headers `ee2ec5f`, SPIRV-Headers `f88a2d7`), built **natively for linux/arm64** with its own
  documented native meson build (`-Denable_tests=true -Denable_extras=true`, widl from Debian's `mingw-w64-tools` through its
  `build-widl.txt`). No emulation was needed: the native arm64 build works as is.
- Debian trixie, Mesa 25.0.7 lavapipe (Vulkan 1.4.305, one queue family with 2 queues, one memory type), Xvfb.
- Programs: the `gears` and `triangle` demos (they present through vkd3d-proton's own swapchain, `IDXGIVkSwapChainFactory`, i.e.
  the same code path Proton's DXGI uses), and 16 tests of its D3D12 suite, one per process: `test_query_occlusion`,
  `test_query_timestamp`, `test_query_pipeline_statistics`, `test_resolve_query_data_in_different_command_list`,
  `test_query_heap_cpu_resolve_occlusion`, `test_map_resource`, `test_map_placed_resources`, `test_copy_buffer_texture`,
  `test_write_buffer_immediate`, `test_create_heap`, `test_create_placed_resource`, `test_gpu_signal_fence`,
  `test_multithread_command_queue_exec`, `test_draw_instanced`, `test_execute_indirect`, `test_bundle_state_inheritance`. The
  native suite has no swapchain tests; presentation is covered by the demos only.
- Configurations: (a) no layer, (b) `WDB_MODE=recon`, (c) `WDB_MODE=mirror WDB_TEST_SAME_DEVICE=1`, (d) the same with
  `WDB_MIRROR_STRICT=1`, (e) `WDB_MODE=afr WDB_TEST_SAME_DEVICE=1`. vkd3d-proton enables buffer device addresses, so on one
  device B is **record-only** in (c)-(e): the configuration the first real game will run in on the one-card machine.
- Not shown here: anything that needs a real driver (RADV's extension set, several queue families, real present timing,
  B executing work), and anything that needs a real game's frame (several queues, async compute, large uploads). Section 5 adds
  what can be read statically from the RX 9070 XT's `vulkaninfo` and vkd3d-proton's source.

## 1. Bottom line

1. **Before the fixes in this branch, vkd3d-proton could not create a device under mirror (or afr) mode at all.** Every
   D3D12 game would have failed at `D3D12CreateDevice` (in a real game: an error box or a crash at start-up). Three
   independent blockers, each fatal on its own, each found by a run, each fixed in the commit
   "mirror: vkd3d-proton can create its device" (section 2).
2. **With those fixes every program passes in every configuration** (90 runs: 18 programs x 5 configurations; the results
   equal the no-layer run: same exit codes, same test counts, 0 failures), including `WDB_MIRROR_STRICT=1`: nothing is
   stripped from a pNext chain and no extension is dropped. No `MIRROR_ASSERT`, `MIRROR_BAD_MAGIC`, `MIRROR_LEAK`,
   `MIRROR_FALLBACK`, no crash, no hang. Every mirror device reaches `b_exec=record_only b_state=healthy`. In afr mode every
   device logs `AFR_INIT state=off reason=record_only` (an init-time off, not a later `AFR_OFF`) and otherwise behaves as
   mirror.
3. The only drops are expected ones: in record-only every application command buffer is left out of B
   (`b_cmdbufs_dropped`), and vkd3d-proton's present blit (`vkCmdBlitImage` + 2 barriers per frame into the swapchain image)
   and its 3 swapchain image views are `drop_missing_on_B` because swapchain images exist on A only (the same 3 per frame
   as `wdb_smoke --windowed` on the RX 9070 XT run).

## 2. Device creation: the three blockers (fixed here)

Found one after the other: each run got one step further.

| # | Symptom (vkd3d-proton's log) | Cause in the layer | Fix |
|---|---|---|---|
| 1 | `err:vkd3d_init_device_caps: Lacking support for VK_EXT_vertex_attribute_divisor.` | `codegen/mirror_allow.txt` listed `VK_KHR_vertex_attribute_divisor`; vkd3d-proton requires the **EXT** with spec version >= 3 (`libs/vkd3d/device.c` 2321, 2498). The same check, returning `E_INVALIDARG`, is in `device.c` of v2.12, v2.13, v2.14 and v3.0 too (fetched from GitHub and grepped, not built). | `VK_EXT_vertex_attribute_divisor FORWARD` (its structs alias the KHR's; the generated code was already there for the KHR). `VK_EXT_line_rasterization FORWARD` too: vkd3d-proton queries the EXT (optional). |
| 2 | `err:vkd3d_init_device_caps: Robustness2 features not supported. This is required.` | vk.xml 1.4.365 names the feature struct `VkPhysicalDeviceRobustness2FeaturesKHR` (also provided by `VK_EXT_robustness2`). `filter_feature_chain` (`src/layer/hide.cpp`) took the extension from the struct name, `VK_KHR_robustness2`, which is not on the allowlist, and **zeroed the features of the allowed EXT**. Also true on the RX 9070 XT: RADV 26.2.4 exposes both the EXT and the KHR. | A feature struct is cleared when one of its providers (the struct's `requires_` list; core versions do not count) is hidden and no other provider is both visible and reported by the device (`vkEnumerateDeviceExtensionProperties` of the next layer). So a driver offering only the hidden KHR still gets the features cleared, and in recon `WDB_HIDE` must name both aliases to hide robustness2 (one alone leaves the features while the device offers the other). Unit tests in `tests/unit/test_hide.cpp`. A scan of `feature_names.cpp` against the allowlist shows robustness2 is the only struct where this mattered today. |
| 3 | `err:vkd3d_load_vk_device_procs: Could not get device proc addr for 'vkGetDeviceImageSparseMemoryRequirements'.` | `mirror_overrides.txt` had `hide_cmd vkGetImageSparseMemoryRequirements{,2,2KHR} vkGetDeviceImageSparseMemoryRequirements{,KHR}`; vkd3d-proton loads core commands as mandatory (`VK_DEVICE_PFN` in `vulkan_procs.h`) and a null pointer fails device creation. All three null mandatory commands were these. | Hand-written (`hw`), reporting zero sparse requirements; sparse stays hidden (no sparse feature, so no sparse image can exist). `tests/unit/test_mirror_unwrap.cpp` updated: the old line asserted the hiding. |

Lesson for the allowlist: vkd3d-proton asks for EXT names where a KHR was promoted later, and for every core command by
name. A cheap static check is now possible (section 5): compare `libs/vkd3d/device.c`'s extension table and
`vulkan_procs.h` against `mirror_allow.txt` and the hidden commands.

## 3. What vkd3d-proton asked for and did not get (lavapipe)

- **Extensions.** Without the layer vkd3d-proton enables 39 device extensions on lavapipe; under mirror mode 29. The ten it
  does not get are all hidden by policy, and it **falls back** for each (every test passes): `VK_KHR_ray_tracing_pipeline`,
  `VK_KHR_acceleration_structure`, `VK_KHR_ray_query`, `VK_KHR_ray_tracing_maintenance1`, `VK_KHR_deferred_host_operations`,
  `VK_EXT_pipeline_library_group_handles` (DXR off), `VK_EXT_device_generated_commands` (ExecuteIndirect through its
  fallback: `test_execute_indirect` passes with plain `vkCmdDraw*Indirect*` / `vkCmdDispatchIndirect`),
  `VK_EXT_descriptor_buffer` (descriptor sets instead), `VK_EXT_swapchain_maintenance1` (no present fences / present-mode
  switching in `vkQueuePresentKHR`: the present pNext is `[]` under mirror, `[VkSwapchainPresentModeInfoKHR,
  VkSwapchainPresentFenceInfoKHR]` without the layer), `VK_EXT_external_memory_host` (layer-internal).
- **MIRROR_EXT_DROPPED**: none (vkd3d-proton only enables what is listed). **MIRROR_PNEXT_STRIPPED**: none, also under
  `WDB_MIRROR_STRICT=1`.
- **Hidden features it needed**: only robustness2 (blocker 2). The 12 feature members the recon classifies as HIDE belong to
  the hidden extensions above.
- **Commands with no entry point** (`MIRROR_PROC_NULL why=unmirrored`, a new debug record; filtered to vkd3d-proton's own list,
  because the loader also resolves every device command it knows): 93 names, all of them commands of extensions that are hidden
  or absent on lavapipe (ray tracing, DGC EXT/NV, descriptor buffer and heap, `VK_KHR_device_address_commands`' `*2KHR` draws and
  copies, NVX / NV / AMD vendor commands, present wait / timing, HDR metadata, latency, device fault KHR). None belongs to an
  enabled extension, so none is a gap today; on RADV the same list shows what a game loses (section 5).
- **MIRROR_STATS drops by reason** (final line per process): `drop_missing_on_B` only in the demos (the present blit, see 1.3),
  every other reason 0. `b_cmdbufs_dropped` = every application command buffer (record-only). A new `MIRROR_DROPS` breakdown
  (`<command>:<reason>=<n>` pairs, MIRROR_LOG_FORMAT.md) at device destroy says which commands: `vkCmdBlitImage` 1/frame, `vkCmdPipelineBarrier2` 2/frame,
  `vkCreateImageView` 3 per swapchain.
- **Asserts, bad magic, crashes, hangs**: none in 90 runs (and none in the earlier exploratory runs once the device was created).

## 4. How vkd3d-proton drives Vulkan (recon logs, gears; tests for queries)

Confirmations of `vkd3d-frame-structure.md`, now observed rather than read:

- **Threads.** All `vkQueueSubmit2`, `vkAcquireNextImageKHR` and `vkQueuePresentKHR` come from the queue's `vkd3d_queue`
  thread; the `vkd3d_fence` thread only waits (`vkWaitSemaphores` on the submission timeline). The application thread makes
  one submit at start (the memory-clear flush). `test_multithread_command_queue_exec`: 1100 submits on `vkd3d_queue`, one each
  from 6 application threads.
- **Per frame (gears)**: 3 submits, 3 command buffers on one queue:
  1. an empty submit signalling a timeline (the `ID3D12CommandQueue::Signal` of the demo's fence; `vkd3d_fence` then waits it);
  2. the ExecuteCommandLists submit: one batch, 2 command buffers (the list's own, and a shared one re-used every frame),
     signalling the queue's `submission_timeline`; no binary "serializing" semaphore on lavapipe;
  3. the present callback on the same thread: wait for the frame-latency timeline, `vkAcquireNextImageKHR(UINT64_MAX)`, record
     a fresh command buffer (2 barriers + `vkCmdBlitImage` from the game's backbuffer, an ordinary image, into the swapchain
     image), submit it with **two batches**: batch 0 waits the acquire semaphore and signals the present's binary semaphore,
     batch 1 has no command buffers and signals the swapchain's completion timeline and the submission timeline; then
     `vkQueuePresentKHR` waiting that binary semaphore.
  So the "frame complete" signal is an empty **batch** in the blit submit, not a separate empty submit (a correction to
  `vkd3d-frame-structure.md` 1.3 for this version; the boundary is the same).
- **Images in flight**: one acquired image at a time (outstanding at acquire = 1, at present = 0). Acquire comes right before
  the blit, at the end of the frame.
- **Swapchain**: `minImageCount = max(3, caps.minImageCount)` whatever the DXGI `BufferCount` (`swapchain.c` 2210), FIFO,
  `B8G8R8A8_UNORM`, usage `COLOR_ATTACHMENT | TRANSFER_DST`. After the first present vkd3d-proton destroyed the swapchain and
  created a new one **without `oldSwapchain`** (seen in the recon trace, i.e. with the layer; the no-layer run records no
  Vulkan trace, so it is not shown there).
- **Command lists are recorded once and re-submitted**: gears records its three command lists at start-up and executes them
  every frame; the per-frame trace shows only the present blit being recorded. vkd3d-proton begins command buffers without
  `ONE_TIME_SUBMIT`.
- **Uploads and draws share command buffers**: in the tests, `vkCmdCopyBuffer2` / `vkCmdUpdateBuffer` / `vkCmdFillBuffer` /
  `vkCmdCopyImageToBuffer2` sit in the same command buffers as the draws and dispatches. Barriers dominate the command stream
  (`test_query_occlusion`: 18 `vkCmdPipelineBarrier2` for 4 draws and 6 dispatches; `test_execute_indirect`: 26 for 5
  draws/dispatches). All rendering is dynamic rendering.
- **Queries** (source plus the occlusion trace):
  - Occlusion and stream-output statistics heaps are *virtual* (`d3d12_query_heap_type_is_inline`): vkd3d-proton uses its own
    pooled `VkQueryPool`s, reset on the host with `vkResetQueryPool` when a pool is taken from the device cache, ends with
    `vkCmdCopyQueryPoolResults(64_BIT | WAIT)` into an internal buffer and a compute "gather" dispatch into the query heap's
    buffer, all in the application's command buffer; `ResolveQueryData` is then a buffer copy. No `vkCmdResetQueryPool` and no
    `vkGetQueryPoolResults` on this path.
  - Pipeline statistics and timestamps use the heap's `VkQueryPool` directly, reset with `vkCmdResetQueryPool` in a separate
    "Query Resets" fix-up command buffer (or inline), timestamps via `vkCmdWriteTimestamp2`.
  - On first use of a heap vkd3d-proton's init command buffer resets the whole pool and writes an **empty begin/end pair (or a
    timestamp) for every query**, so every query is available even if never written.
  - `vkGetQueryPoolResults` only for heaps created with `D3D12_QUERY_HEAP_FLAG_CPU_RESOLVE` (non-inline types).
- **Events**: vkd3d-proton records no `vkCmdSetEvent` / `vkCmdWaitEvents` anywhere in `libs/vkd3d`.

## 5. Static check against the RX 9070 XT (RADV 26.2.4 `vulkaninfo` from the first real run)

Of vkd3d-proton v3.1's 99 optional device extensions, 76 exist on the card. With this branch's allowlist, these are hidden from
it (it falls back for all; none is in its hard-requirement list `device.c` 2498-2671):

- ray tracing: `VK_KHR_ray_tracing_pipeline`, `_acceleration_structure`, `_ray_query`, `_ray_tracing_maintenance1`,
  `VK_KHR_deferred_host_operations`, `VK_EXT_pipeline_library_group_handles` (no DXR);
- descriptors: `VK_EXT_descriptor_buffer`, `VK_EXT_descriptor_heap` (vkd3d-proton's newer heap path), `VK_EXT_device_generated_commands`;
- presentation: `VK_KHR_present_id`, `_present_wait`, `_present_id2`, `_present_wait2`, `VK_EXT_present_timing`,
  **`VK_EXT_hdr_metadata`** (HDR output loses its metadata);
- newer core-adjacent: `VK_KHR_maintenance9`, `_maintenance10`, `_maintenance11`,
  `VK_KHR_device_address_commands`, `VK_KHR_shader_untyped_pointers`, `VK_KHR_shader_abort`, `VK_KHR_shader_constant_data`,
  `VK_EXT_shader_float8`, `VK_KHR_device_fault`, `VK_EXT_shader_module_identifier`, `VK_EXT_device_address_binding_report`;
- vendor: `VK_AMD_shader_explicit_vertex_parameter` (SV_Barycentrics fallback), `VK_NV_compute_shader_derivatives`,
  `VK_VALVE_shader_mixed_float_dot_product`; `VK_EXT_external_memory_host` (layer-internal).

Not hidden, though `mirror_allow.txt` does not name it: `VK_KHR_dynamic_rendering_local_read` is core in 1.4, so the generated
policy makes it visible (`ExtVisibility::App`) and its commands (`vkCmdSetRenderingAttachmentLocations`,
`vkCmdSetRenderingInputAttachmentIndices` and their KHR aliases) are mirrored entry points. vkd3d-proton will use local read
on the card under mirror, so whatever routes or records those commands must handle them; lavapipe did not exercise them.

Not checked statically: hard feature requirements that RADV and lavapipe answer differently. The robustness2 case shows the
class; the one-card run will tell (look for `err:vkd3d_init_device_caps` in the Proton log, and for `MIRROR_PROC_NULL` at
`WDB_LOG_LEVEL=debug`). The script used: `scratchpad/overnight/vkd3d-bench/radv_vs_vkd3d.py` (not in the tree); it reads the generated `kMirrorExts`
table in `src/generated/mirror_policy.cpp`, not `mirror_allow.txt`, which leaves promoted extensions implicit.

## 6. What this means for Stage 2b (ARCH.md, DECISIONS.md)

Confirmed:

- **D2 / P1**: presents come from a vkd3d-proton thread, not the game's; acquire with `UINT64_MAX`, right before the present
  (P1 O2's premise). vkd3d-proton holds **one** acquired image at a time and its real swapchain has 3 images regardless of the
  game's DXGI buffer count, so the `minImageCount` raise by the depth (to 5 at depth 2, when the surface allows it) does not
  change anything the game sees. With `VK_EXT_swapchain_maintenance1` and present wait hidden there are no present fences and
  no present-mode switches to defer (the present pNext is empty under mirror).
- **D2 drain on swapchain destroy**: needed in practice, not only in theory: vkd3d-proton destroys and re-creates its swapchain
  after the first present without `oldSwapchain`.
- **F11**: the present's wait semaphore is one binary semaphore signalled by vkd3d-proton's own blit submit on the same queue
  and thread, immediately before the present.
- **D4 / P3**: uploads, copies and draws share command buffers; barriers are the bulk of the stream, as P3 assumed. Command
  lists are re-submitted without re-recording, so both variants must be recorded at record time (as P3 does), never at submit.
  The present blit's command buffer touches the swapchain image, which exists on A only: it must always be routed to A (in
  record-only it is `drop_missing_on_B` today).
- **DECISIONS query ruling**: empty begin/end pairs in the xfer variant mirror what vkd3d-proton itself does at heap
  initialisation, so a skipping device's pools are always in a state vkd3d-proton already produces.
- **D6 / P5**: one submitting thread per queue plus the application-thread clear submit; 3 submits per presented frame, one of
  them (the blit) layer-visible as present work.

Wrong or needing a correction:

- **P4 (results) aims at the wrong mechanism for occlusion queries.** vkd3d-proton never calls `vkGetQueryPoolResults` for
  occlusion / stream-output heaps and never resets those pools on the GPU: results travel as `vkCmdCopyQueryPoolResults(WAIT)`
  into a buffer, a compute gather dispatch, and buffer copies, all inside the application's render command buffers, from
  internal pools recycled across command lists and host-reset with `vkResetQueryPool`. So: (a) the per-query "which device ran
  it" table matters only for pipeline-statistics / timestamp heaps and `CPU_RESOLVE` heaps; (b) for occlusion the question is
  D5's readback delivery (the gather writes a device-local heap buffer, then a copy to the readback buffer), i.e. the result is
  correct exactly when the readback-range delivery is; (c) `vkResetQueryPool` (host) must reach both devices for the recycled
  pools, and an xfer-variant execution must leave the pool in a state where the next `CopyQueryPoolResults(WAIT)` on that device
  completes (the empty pairs do this). P4 should be re-read with this in hand before it is built.
- **`vkd3d-frame-structure.md` 1.3**: the frame-complete signal is an empty batch inside the blit submit in v3.1, not a separate
  empty submit (same boundary, different shape for anyone matching on "empty submit").
- **Allowlist assumptions in general**: the mirror allowlist was written in KHR terms; vkd3d-proton uses EXT names for
  promoted extensions and fails hard where they are missing. Any future allowlist edit should be checked with this bench.

Not answered here (needs RADV / a game): several queue families and async compute, staggered submission, real frame pacing,
memory-type behaviour (lavapipe has one type), large uploads, B executing work (record-only throughout), the real cost of the
layer per call.

## 7. Reproductions

All from `wdb/`, on the dev host with Docker:

- the whole bench: `scripts/test-vkd3d-lavapipe.sh` (`--configs mirror --programs gears` for one cell);
- blockers 1-3: revert the commit "mirror: vkd3d-proton can create its device" and run
  `scripts/test-vkd3d-lavapipe.sh --configs plain,mirror --programs gears`: the mirror run fails with the vkd3d-proton error
  of the first blocker still present in `build-vkd3d/vkd3d-logs/mirror/gears/stderr.txt`;
- a command trace of frames 200-201: inside the image, `WDB_ENABLE=1 WDB_MODE=recon WDB_RECON_CMDS=1 WDB_RECON_FRAMES=200-201`
  around `scripts/test-vkd3d-lavapipe.sh --demo <build>/vkd3d-proton/build/demos/gears 5` under `xvfb-run`.

## 8. 2026-11-18: the dependency recon on vkd3d-proton (Stage 2b P5, wave 2)

Bench: the same 18 programs under two new configurations of `scripts/test-vkd3d-lavapipe.sh`, `report` (mirror,
`WDB_AFR_REPORT=2 WDB_AFR_REPORT_PERIOD_S=0`) and `afr_report` (afr mode, the same knobs; both with a record-only B as the
other mirror configurations). Logs: `build-vkd3d/vkd3d-logs/{report,afr_report}/<program>/`, the recon lines in `facts.txt`,
log2summary's section in `dep-summary.md`. Data from one run of each; what follows is a reading of those lines.

**Nothing changed.** All 126 runs passed (7 configurations x 18 programs); under `report` and `afr_report` every program's result
equals the plain run's (exit codes, executed / failed / skipped / todo counts), every device logs `AFR_DEP_INIT state=on` and an
`AFR_DEP_TOTAL why=destroy`, `unresolved=0` and `dropped_ev=0` everywhere: every object a recorded event names was registered,
through vkd3d-proton's own creation paths (placed resources on heaps, the bindless descriptor sets, its swapchain blit). That
the knob changes no counter is shown by the mirror bench's step 13.1 (the deterministic `MIRROR_STATS` fields of the whole smoke
list equal with and without it), not here: the demos run for a wall-clock time, so their frame counts differ from run to run.

**The D3D12 tests present nothing**, so the recon has no frame to close: one `AFR_DEP_INIT`, an `AFR_DEP_TOTAL` with `frames=0`,
no table. Everything they submit is applied to frame 0, which never ends. The recon describes presenting applications only; a
compute-only or offscreen D3D12 workload needs another frame boundary (the research report's `S_complete` would be one), which
is out of scope (DECISIONS item 16: the recon uses the clock AFR routes by).

**gears** (4,672 frames in 8 s under `report`, 5,911 under `afr_report`; same shape):

- Per frame 3 submits and 3 or 4 command buffers: one render command buffer (the demo's command list, recorded once and
  re-submitted: `cb_resubmit=2` per frame counts it and the shared list), one transfer-only (the present blit: barriers and
  `vkCmdBlitImage` into the swapchain image, which the recon excludes), one empty (the fence signal). `cb_both=0`: nothing of
  gears is forced onto both devices. 6 draws, 8 work commands.
- **No observed dependency** (`e_read_img = e_rmw_img = 0` in every frame) and **one possible one**: each frame `unk` = 360,000
  bytes, the 300x300 B8G8R8A8 backbuffer rendered in the previous frame (`AFR_DEP_RES ... bucket=unk wq=3`). It is not read in
  the next frame: vkd3d-proton blits it into the swapchain image in the frame that rendered it, and the demo rotates three
  backbuffers, each cleared three frames later (age 3: no bucket). The recon cannot tell an untouched image from one read
  through a descriptor, so it reports it as possible; the three backbuffers rank as `class=unknown`. That is the model's stated
  blind spot, and it is why the go / no-go needs the audit (D8) as well. A second 360,000-byte image (the demo's depth buffer,
  by size) is `over` every frame: cleared before use, no dependency. On a real game with TAA the history would show as `read`
  if the game transitions it to a shader-resource state in the frame that samples it (vkd3d-proton turns that into an image
  barrier with a shader-read destination), and as `unk` if it does not.
- `bda_cmds` = every draw: the shaders dxil-spirv produces declare `PhysicalStorageBufferAddresses`, so on vkd3d-proton
  `kFlagPipeBda` marks every pipeline and the per-draw `bda_cmds` share says nothing; `uav_cmds=0` (no writable storage
  binding in gears' shaders), `bindless_binds=0` (gears binds no 1024-descriptor or mutable set layout on lavapipe).
- `buf` rows are lavapipe artefacts: its only memory type is host-cached, so every buffer counts as readback memory and every
  transfer write into one as render origin (the 16 MiB row is the start-up fill of an internal buffer, `unk` once).
- **Frames in flight.** `fif_block_max=1` over 4,770 blocking waits under `report`, so log2summary's verdict is "no-go: the
  application keeps fewer than 2 frames in flight". On lavapipe the GPU is the same CPU and every wait blocks at depth 1: this
  says nothing about the game on RADV (critique item 6's rule is meant for a GPU-bound real run). Under `afr_report` one wait
  saw 16 frames (`fif_block_max=16`): a demo-start stall, an outlier of the max.
- **Frame-end detection** (`AFR_DEP_FEND`, for P8's token site): found in both configurations, after 8 frames. The semaphore is
  signalled by an empty batch in the queue thread's last submit before each present (`shape=pre`, the v3.1 shape of section 4)
  with value = frame + 1 (`value_minus_frame=1`), for every one of the 4,671 frames after the first. **Its waiter is the queue
  thread itself** (`waiter_tid` = `sig_tid`, one waiting thread, two waits per frame of which one with a new value): in v3.1
  the wait that throttles the game is the present callback's wait for the frame-latency timeline before
  `vkAcquireNextImageKHR` (section 4, "per frame", item 3), on the thread that also submits; there is no separate
  swapchain-sync thread waiting on this semaphore in this version on lavapipe. For P8 this means the token site's wait is on
  the present thread, so delaying it delays that thread's next submits too (the P8 note assumes a separate thread). The second
  candidate (`candidates=2`) is the demo's own fence, signalled by an empty submit at the start of each frame (`post` shape),
  which the rule ranks below `pre` as intended.
- **Cost.** The recon's own CPU (`dep_rec_us + dep_us`) is 5 us p50 per frame, 0.31 % of gears' 1.3 ms frame on lavapipe
  (p95 0.58 %); `log2summary`'s 3 % gate passes. Per command see `record-cost.md` section 11.

**triangle** presents once (one frame, then waits for the window to close): one `AFR_DEP` line, nothing to compare.

## 9. 2026-11-18: vkd3d-proton on a real driver (RTX 5080, one card, Wine + Proton's own vkd3d-proton)

Lane `hw-translate`, base `5edcdf6`. The route, the programs, the machine and the exact commands are in `dxvk-on-wdb.md` section 9
(shared bench `scripts/run_translate_hw.sh`). The D3D12 program is `tools/d3d_win/d3d12_clear.cpp`: a DXGI flip swapchain (3
buffers) on a direct queue, per frame barrier PRESENT -> RENDER_TARGET, `ClearRenderTargetView` with a per-frame colour,
barrier back, `ExecuteCommandLists`, `Present(0)`, a fence keeping at most two frames in flight. No shaders (no compiler on the
machine), so this shows device creation, swapchain, submission and present, not draws. DXGI is DXVK's (Proton's default), which
hands D3D12 swapchains to vkd3d-proton (`dxgi_vk_swap_chain_*` in the log).

| Proton | vkd3d-proton |
|---|---|
| Proton 9.0 (Beta) | `vkd3d-1.1-4308-gd686616d` |
| Proton Experimental (`experimental-11.0-20261105c`) | `vkd3d-1.1-5704-g563eb6caa` |
| GE-Proton11-11 | `vkd3d-1.1-5656-g0bb64c56c` |

- **Without the layer**: passes on all three (300 frames, 0.12 s). (A first attempt through `proton runinprefix` used Wine's own
  `d3d12` on upstream vkd3d, `libvkd3d-1.dll`: `runinprefix` sets no DLL overrides. The bench sets Proton's.)
- **With the committed layer, mirror or afr**: **device creation crashes** in the NVIDIA driver, inside the layer's BDA
  capture/replay probe on B (`dxvk-on-wdb.md` 9.1, defect 1), with every Proton. vkd3d-proton always enables device addresses,
  so on this card no D3D12 title gets past `D3D12CreateDevice` in mirror or afr mode. `MIRROR_DEVICE_CREATE exts_app=36` (Proton
  9.0) / `exts_app=41` (Experimental, GE) before the crash.
- **With the diagnostic build** (replay probe skipped, not committed), Proton 9.0 `mirror` (+ `WDB_AFR_REPORT=1`), `afr_both`
  (+ verify), `afr_owner`, and Experimental `mirror`, `afr_owner`: the device comes up, `bda_app=1 b_exec=record_only`,
  `MIRROR_TOPOLOGY topology=SameShared same_physical=1 ... host_rung=direct_a`, in afr `AFR_INIT state=off reason=record_only`
  (as on lavapipe, section 1); the program passes and exits cleanly (rc 0), **no WARN, no ERROR, no `MIRROR_EXT_DROPPED`, no
  `MIRROR_PNEXT_STRIPPED`**. B only records (device addresses), so steps (2) and (3) of the plan cannot run B on one card with any
  shipped vkd3d-proton.
- **Frame-end detection on the real driver** (`AFR_DEP_FEND`, P8's token site): found after 8 frames on both versions,
  `shape=pre`, the queue thread signals and waits itself (`sig_tid` = `waiter_tid`, one waiter, `candidates=2`), as on lavapipe
  (section 8). The value offset differs by version: `value_minus_frame=2` with Proton 9.0's vkd3d-proton (4308), `1` with
  Experimental's (5704) and with v3.1 on lavapipe. P8 should not assume a fixed offset.
- **Extensions.** Under mirror 36 (Proton 9.0) and 41 (Experimental / GE) device extensions reach the layer. What vkd3d-proton
  asks for on the RTX 5080 with nothing hidden was read from a recon run (`WDB_MODE=recon`, one `DEVICE_EXT name=<ext>` line per
  extension; recon runs no topology probe, so the committed layer works there): **62** (Proton 9.0) and **79** (Experimental).
  Beyond the ray tracing, DGC, descriptor buffer and present wait / id / swapchain_maintenance1 families known from lavapipe
  (section 3), the NVIDIA-only requests the mirror allowlist turns away are `VK_NV_low_latency2` (Reflex),
  `VK_NV_memory_decompression`, `VK_NV_optical_flow`, `VK_NV_raw_access_chains`, `VK_NV_shader_sm_builtins`,
  `VK_NV_shader_subgroup_partitioned`, `VK_NV_compute_shader_derivatives`, `VK_NV_fragment_shader_barycentric`,
  `VK_NV_device_generated_commands(_compute)` (9.0), `VK_NV_ray_tracing_invocation_reorder` and
  `VK_NV_shader_atomic_float16_vector` (Experimental), `VK_NVX_binary_import` / `VK_NVX_image_view_handle`, plus
  `VK_EXT_mesh_shader`, `VK_EXT_conditional_rendering`, `VK_AMD_buffer_marker`, `VK_KHR_fragment_shading_rate` and, in
  Experimental, `VK_KHR_opacity_micromap`, `VK_KHR_device_address_commands`, `VK_KHR_shader_untyped_pointers`,
  `VK_KHR_maintenance8` - `11`, `VK_KHR_unified_image_layouts`, `VK_EXT_present_timing`. vkd3d-proton fell back for all of them
  (the program passes; no `err:vkd3d_init_device_caps`); a game may lose mesh shaders, VRS, Reflex and DXR under the layer.
  (Exact per-name diff against the mirror run: run recon and mirror back to back; the mirror log carries counts only.)
  Under `WDB_LOG_LEVEL=debug` Wine-only entry points show as `MIRROR_PROC_NULL why=unmirrored` (`vkGetMemoryWin32HandleKHR`,
  `vkGetSemaphoreWin32HandleKHR`, `vkImportSemaphoreWin32HandleKHR`): winevulkan resolves every command it knows; none belongs
  to an extension enabled on the host side.
- **Totals** (Proton 9.0, diagnostic build, once the program released every object so vkd3d-proton destroys its device; all rc 0):
  `MIRROR_DROPS total=1508 vkCmdBeginRendering:missing_on_B=300 vkCmdDraw:scope_suppressed=300 vkCmdEndRendering:scope_suppressed=300
  vkCmdPipelineBarrier2:missing_on_B=600 vkCreateImageView:missing_on_B=8` in `mirror`, `afr_both` and `afr_owner`: this
  vkd3d-proton (4308) presents with a **draw** into the swapchain image inside dynamic rendering, not v3.1's `vkCmdBlitImage`
  (section 4), and that blit is the only thing B lacks; `AFR_STATS state=off off_reason=record_only frames_a=300 frames_b=0
  owner_forced_a=150`; `AFR_DEP_TOTAL frames=300 e_read=0 e_unk=78381056 win_prev=297 cb_mixed=0 cb_both=0 unresolved=0
  dropped_ev=0 fif_max=3` (the unknown bytes are the three 256x256 back buffers, cleared every third frame: the blind spot of
  section 8). The first runs, which ended with the objects alive, wrote no totals. Experimental's and GE-Proton11-11's
  vkd3d-proton (diagnostic build, `mirror` and `afr_both`, all rc 0, no WARN / ERROR, `b_exec=record_only`,
  `AFR_INIT state=off reason=record_only`) present with `vkCmdBlitImage` again, as v3.1 on lavapipe: `MIRROR_DROPS total=906
  vkCmdBlitImage:missing_on_B=300 vkCmdPipelineBarrier2:missing_on_B=600 vkCreateImageView:missing_on_B=6`. Either way the only
  drops are the present copy into the swapchain image, which exists on A only (section 6: it must be routed to A).
- **Desktop health**: no device lost, no Xid; kwin_wayland and plasmashell alive after every batch. The only kernel lines
  in these runs are `NVRM: GPU0 virtmemAllocResources: VA Space alloc failed!`, with the committed build (the replay probe) and
  also with the diagnostic build (11 in the last 5 minutes of its runs: another allocation causes them too; not attributed, and
  other lanes share the machine).

## 10. 2026-11-18: a Direct3D 12 program with a real inter-frame dependency (RTX 5080, one card; lane `dx12`)

Branch `w5-dx12`, base `9fdc25d` (the joined branch). Question from the owner: "can we test with dx12 too?". Section 9's
`d3d12_clear` only clears; this section adds a program that draws and carries a history target between frames, runs it
through each installed Proton's vkd3d-proton without Steam, and answers from the layer's logs what stands between Direct3D 12
and alternate frames once B has its own address space.

### 10.1 The program: `tools/d3d_win/d3d12_tri.cpp`

Built like the other two (clang + lld-link, no SDK, no CRT; `win_min.h` gains the Direct3D 12 declarations it needs:
committed resources, root signatures, pipeline states, copies; `imports.txt` gains `D3D12SerializeRootSignature`). Shaders:
`tools/dxvk_tri/shaders.h`'s DXBC unchanged (vertex shader: a quad from `SV_VertexID`; pixel shader: `cb.color *
t0.Load(0,0)`), so no shader compiler is needed: the history pass reuses the pixel shader with additive blending. Per frame:

1. fence wait at the top of the frame for the frame that last used this command allocator (3 in flight at most);
2. constants written into a persistently mapped upload heap (ring of 256-byte slots); an upload-heap vertex buffer is bound
   (the shaders build the quad from `SV_VertexID`, so it is bound, not read);
3. scene pass into an offscreen target S (256x256): clear to the frame colour, draw the rotating centre quad with colour
   `quad_color(f) * HISTORY(0,0)`: **this frame depends on what the previous frame left in H**;
4. history pass into H (16x16): `H += (1, 2, 3, 0) / 255` by an additive-blend draw (t0 = a 1x1 white target), H cleared to
   `(0, 0, 0, 1)` first every 64th frame, so H after frame f is `(m, 2m, 3m, 255)` with `m = f % 64 + 1`;
5. `CopyResource` S -> back buffer, `Present`, `Signal`;
6. every `--readback N` (default 10) frames S is copied into a readback heap; the program waits and checks px0 and the centre
   against its own expectation (`D3D12_TRI readback frame=... ok|MISMATCH`; a mismatch fails the run with exit 1).

`--history off` binds the white target instead of H and skips the history pass (frames independent, as `d3d11_tri`).
`AFR_EXPECT scenario=d3d12_tri frame=<f> px0= pxc=` per frame. Options `--frames --size --interval --history on|off
--readback N --leak 1`. Bench rows (`scripts/run_translate_hw.sh --programs`): `d3d12_tri` (history on), `d3d12_tri_off`; new
configurations `afr_dep` (afr, `exec=owner`, `WDB_AFR_DEPSYNC=auto`, `WDB_AFR_REPORT=1`), `bexec` (mirror + report +
`WDB_TEST_B_EXEC=full`) and `bexec_afr` (`afr_dep` + `WDB_TEST_B_EXEC=full`).

### 10.2 Commands (exact)

```
# from the dev Mac
rsync -a --delete --exclude 'build*' --exclude dist <worktree>/wdb/ owner@owner-pc:wdb-test/dx12/src/
ssh -o BatchMode=yes owner@owner-pc bash -s <<'X'
cd ~/wdb-test/dx12
cmake -S src -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo && ninja -C build && ctest --test-dir build --output-on-failure
export XDG_RUNTIME_DIR=/run/user/$(id -u) WAYLAND_DISPLAY=wayland-1 DISPLAY=:0 \
       XAUTHORITY=$(ls /run/user/$(id -u)/xauth_* | head -1) DISABLE_MANGOHUD=1 WDB_GPU_A=0000:01:00.0 WDB_TEST_SAME_DEVICE=1
export XDG_DATA_HOME=$HOME/wdb-test/dx12/xdg
src/scripts/run_translate_hw.sh --layer build/libVkLayer_wdb_afr.so --out out-plain \
    --programs "d3d12_tri d3d12_tri_off d3d12" --configs plain --lock ~/wdb-test/.gpu.lock --timeout 90
src/scripts/run_translate_hw.sh --layer build/libVkLayer_wdb_afr.so --out out-layer \
    --programs "d3d12_tri d3d12_tri_off d3d12" --configs "mirror afr_dep bexec bexec_afr" --lock ~/wdb-test/.gpu.lock --timeout 90
X
```

ctest: 7 of 7 passed. The bench's private manifest directory (`VK_IMPLICIT_LAYER_PATH=<out>/layer`) loads only this build;
every layer log shows `process filter: ACTIVE (WDB_PROCESS='d3d12_tri.exe' ...)` from `out-layer/bin`. 300 frames, 256x256,
interval 0, one card as both devices. Protons and vkd3d-proton versions as section 9.

### 10.3 Results: every run passes; B record-only as expected; AFR off with `record_only` and nothing worse

All 45 runs (3 Protons x {`d3d12_tri`, `d3d12_tri_off`, `d3d12_clear`} x {plain, mirror, afr_dep, bexec, bexec_afr}): exit 0,
`result=pass`, no core dump (coredumpctl), every `d3d12_tri` run 30 of 30 readbacks `ok`. kwin_wayland and plasmashell alive
after the batches. Plain first: the program is right on its own on all three (frame 299: px0 `424cafff`, centre `2b5681ff` =
`(43, 86, 129)`, history `m = 298 % 64 + 1`).

| Config | Device creation and topology | AFR | MIRROR_DROPS (destroy) | WARN / ERROR |
|---|---|---|---|---|
| mirror (`WDB_AFR_REPORT=1`, no audit) | `MIRROR_DEVICE_CREATE exts_app=36` (9.0) / `41` (Exp, GE) `bda_app=1 bda_replay=0`; `MIRROR_TOPOLOGY topology=SameShared same_physical=1 bda_replay_b=no vm_isolated=no vm_basis=driver_rule replay=no/not_probed app_bda=1 b_exec=record_only host_rung=direct_a` | - | 9.0: `total=1508 vkCmdBeginRendering:missing_on_B=300 vkCmdDraw:scope_suppressed=300 vkCmdEndRendering:scope_suppressed=300 vkCmdPipelineBarrier2:missing_on_B=600 vkCreateImageView:missing_on_B=8`; Exp, GE: `total=906` (`vkCmdBlitImage` in place of the draw; section 9) | 2 WARN in `d3d12_tri`: `MIRROR_SHADOW_STORAGE_BIND alloc=1 type=4 size=128 desc=storage_buffer rw=unknown` and `MIRROR_SHADOW_UAV_BIND ... (a shader may write upload-class memory)`; none in `d3d12_clear`; no ERROR |
| afr_dep (`exec=owner`, `DEPSYNC=auto`) | as mirror | `AFR_INIT state=off reason=record_only`; `AFR_STATS state=off off_reason=record_only frames_b=0 handover_fail=0 cbs_both=0 owner_forced_a=150` | as mirror | as mirror |
| bexec (`WDB_TEST_B_EXEC=full`) | `b_exec=full b_exec_forced=full host_rung=dmabuf` | - | as mirror | as mirror |
| bexec_afr | as bexec | `AFR_INIT state=on`; `frames_a=150 frames_b=150 handovers=150 handover_fail=0 cbs_both=0` | none (`MIRROR_STATS drops_total=0`) | as mirror |

The two WARNs are vkd3d-proton's own 128-byte storage buffer in host-visible memory (type 4), bound as a UAV: the shadow
path cannot tell whether a shader writes it. (c) is exactly `record_only` on one card, nothing worse.

### 10.4 What the recon says about a real D3D12 frame

`AFR_DEP_TOP` of `d3d12_tri` (identical on the three Protons, mirror and afr_dep; ids are the recon's):

| id | Resource | Class | Edges | What it is |
|---|---|---|---|---|
| 6 | image 16x16 RGBA8, 1 KiB | **persistent** | `e_read=295 e_over=4` of 299 | **the history target H: found** |
| 1, 3, 4 | images 256x256 RGBA8 | unknown, 100 / 100 / 99 edges | `e_unk` | the three DXGI back buffers (D3D12 resources; vkd3d-proton presents them with its own draw or blit), each written every third frame |
| 10 | buffer 16 MiB | unknown, 29 edges | `e_unk` | vkd3d-proton's suballocation chunk holding the 256 KiB readback heap, written every 10th frame, read by the CPU |
| 7 | image 1x1 | unknown, 1 edge | | the white texture, written once at setup |

- **The history is found** as a persistent inter-frame dependency, 1 KiB per frame (`e_read=302080` bytes over 300 frames).
  With `--history off` no resource is persistent (`e_read=0`): the recon tells the two apart.
- **The 4 `e_over` edges are wrong**: they are the frames 64, 128, 192, 256, where H is read by the scene pass through a shader
  resource view and then cleared. The recon is blind to descriptor reads (`AFR_DEP_INIT ... blind=descriptor_reads,...`), so
  it sees the clear as the first access. In the other frames it presumably counts the history pass's blend (a load of H) as the read. A game whose
  history is read only through an SRV and then fully overwritten (a classic ping-pong TAA) would therefore be classed
  `over` every frame and not transferred. Not a defect with a local fix (the blind spot is documented); it is the first
  thing to check in a real game's report.
- **vkd3d-proton carries between frames by itself**: the back buffers (unknown edges, about 86 MB `e_unk` over 300 frames,
  0.29 MB per frame at 256x256) and its 16 MiB suballocation chunk (when it holds a readback heap). Upload-heap constants and
  the vertex buffer are host writes (not GPU edges: `mem_repl=0`); its descriptor heaps are never a GPU-written resource here.
  The scene target S is overwritten every frame (`e_over=78385152` = 299 x 256 KiB + the 4 x 1 KiB above).
- **Frame-end fence** (`AFR_DEP_FEND ... state=found shape=pre`, after 8 frames, `waiters=1 candidates=2`, the vkd3d queue
  thread signals and waits itself): `value_minus_frame=2` with Proton 9.0's vkd3d-proton, `1` with Experimental and GE, as
  section 9 found for `d3d12_clear`. The program's own top-of-frame `ID3D12Fence` wait is the application thread waiting on
  vkd3d-proton's timeline; the token site P8 needs is the queue thread's semaphore, not the application's wait.
- **Megabytes per frame**: needed transfer 1 KiB (H); recon total 0.29 MB `e_unk` + 1 KiB `e_read` per frame at 256x256.
- **depsync auto** (bexec_afr, B executing): `AFR_DEP_AUTO state=promoted reason=persistent frame=1 sig=2d:R8G8B8A8_UNORM:16x16x1
  ... bytes=1024`, `AFR_DEP_AUTO_PROFILE ... policy=transfer when=written`, `AFR_DEP_SYNC_TOTAL tracked=1 syncs=300 fails=0
  skip_layout=1 overflow=30`: the history is the one image selected; the readback frames overflow the 8 layout notes.

### 10.5 With B forced to execute: what stands between D3D12 and alternate frames on two cards

`bexec` / `bexec_afr` run B with vkd3d-proton's device addresses wrong by construction (one shared address space: B's
shaders dereference A's addresses, which in NVIDIA's one-process address space presumably reach A's memory). Their pixels and their passing
readbacks are **not** a result. What their logs say:

- **Command classes**: nothing forced onto both devices (`cbs_both=0`, `AFR_RESULTS both_*=0`; the 30 readbacks were paired by
  results tracking, `rb_delivered=30 rb_lost=0`). Nothing dropped in AFR (`drops_total=0`). In mirror the only drops are the
  present into the swapchain image, which exists on A only.
- **Extensions hidden from the application**: 62 asked (9.0) / 79 (Exp) in recon versus 36 / 41 under the mirror (section 9 has
  the list: ray tracing, mesh shaders, VRS, descriptor buffer, DGC, Reflex, present wait). vkd3d-proton fell back for all of
  them in these programs; a game may lose DXR, mesh shaders and VRS under the layer.
- **The address**: `bda_replay=0`, `replay=no/not_probed`, `vm_basis=driver_rule` (ruling 32). On two cards the mechanism
  that makes D3D12 executable on B is address replay; on this card it never runs.

**What tests the address capture / replay path today:**

| Test | Covers | Does not cover |
|---|---|---|
| `tests/unit/test_topology.cpp` (`replay_outcome`, `replay_verdict`, `replay_confirm_verdict`), `test_nvidia_rtx5080.cpp`, `test_chaos.cpp` (`note_bda_replay`) | the pure decisions: verdicts from result codes and addresses, the NVIDIA driver rule | no Vulkan call |
| `tests/integration/icd_bringup.cpp` (kit, RADV with `WDB_TEST_ISOLATE=got`) | explicit capture on A and replay on B at A's exact address, asserted when isolation said ok (`bda_replay=ok`, WP12) | `alloc_paired` itself |
| kit `smoke_afr_iso_both` / `_owner` (RX 9070 XT, SameIso) | `alloc_paired` with replay on real RADV, `wdb_smoke bda` | not runnable on NVIDIA; same driver only |
| `scripts/test-mirror-lavapipe.sh --twin` (step 6, T.1-T.8) | TwoCard topology; `b_exec=full` decided without force | **no replay**: `replay=skipped` (`bufferDeviceAddressCaptureReplay not enabled on A and B`, P7 fixture), `bda_replay=0`, so `alloc_paired`'s replay branch never runs; both lavapipe devices live in one process, so A's addresses (host pointers) are valid on B anyway |
| `scripts/test-vkd3d-lavapipe.sh` | vkd3d-proton under mirror / afr with `WDB_TEST_SAME_DEVICE=1` | B record-only throughout: no replay |

No software bench and no unit test exercises `alloc_paired`'s replay branch, `replay_chain`, or the per-allocation refusal path
(`AddressRefused` -> `record_only` mid-run). The only coverage is the kit on the RX 9070 XT.

### 10.6 Direct3D 12 on a pair

What a pair needs for a D3D12 game: vkd3d-proton always enables `bufferDeviceAddress` and writes device addresses into
buffers and push constants, so B can execute only where every address the application holds is valid on B: B's allocations
must sit at A's addresses. The mechanism is built (`memory.cpp` `alloc_paired` / `replay_chain`: every `DEVICE_ADDRESS`
allocation made on A with `CAPTURE_REPLAY`, its opaque address read back, B's allocation made at it under one process-wide
mutex; `topology.cpp` `probe_replay` at device creation; `capture_replay.h` `judge_replay`), and runs only when
`MDev::bda_replay` (both devices created with `bufferDeviceAddressCaptureReplay`) and `vm_isolated=yes`.

**The owner's pair** (RTX 5080 = A, the 9800X3D's integrated Radeon, RADV `RAPHAEL_MENDOCINO`, Mesa 26.2.5 = B), read from
`vulkaninfo` on the machine today: both report `bufferDeviceAddressCaptureReplay = true` (Vulkan 1.2 features; RADV reports
false for the EXT variant only). The chaos branch's H11 (`docs/CHAOS_EXEC.md` 3.11) allows replay only when the two are the
same driver, so this pair gets `b_exec=record_only` (`chaos_bda_unreplayed`) for every D3D12 game, AFR off. The tester's
pair (RX 9070 XT + the same iGPU, both RADV) passes H11.

**Could replay across drivers work?** Facts and gaps:

1. The Vulkan specification makes an opaque capture address meaningful only to the implementation that produced it (same
   driver, same device UUID). Handing NVIDIA's value to RADV is outside the specification; nothing promises an answer, but
   RADV's behaviour is simple: its opaque memory address **is** the GPU virtual address (`facts.md`: `opaque=0xffffbfffffbc0000
   a_addr=0xffffbfffffbc0000` on the RX 9070 XT), and asked to place a block at an address it cannot take it answers
   `VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS` (seen on the 9070 XT in a shared space; ruling 32), cleanly, no kernel line.
2. RADV places its own capture/replay blocks at the top of the upper half of a 48-bit space (the address above). Whether an
   address NVIDIA hands out falls in a range RADV's kernel driver lets a process map is **not known from anything recorded so
   far**: no log in the tree shows an NVIDIA device address. The probe below records it on its first run.
3. What the application holds are NVIDIA's **device addresses** (`vkGetBufferDeviceAddress`), not its opaque values. The
   layer hands B A's **opaque** memory value. On RADV the two coincide; on NVIDIA nothing says they do. For a cross-driver
   pair the value to hand to RADV is therefore A's device address of offset 0 of the block (a buffer bound there), since RADV
   reads its opaque value as an address. `probe_replay` already compares B's buffer addresses (a capture-replay buffer and a
   plain one) with A's exactly (`replay_verdict`), so a wrong interpretation shows as `replay=no` with a mismatch note, not as
   silent corruption.
4. Reverse (A = RADV, B = NVIDIA): no planned pair has it. NVIDIA as B is the risky side: under Wine it segfaulted inside the
   driver when asked for an occupied address (ruling 32, 12 of 12 runs). On a separate GPU A's address is not occupied in
   NVIDIA's space, but the crash path is unexplained, so the probe must not run with NVIDIA as B.
5. Risk of trying once per process, B = RADV: one 64 KiB allocation on each device at device creation; a refusal is a clean
   error, so the cost is two allocations and a log line. B = NVIDIA: a possible crash at device creation (do not try).
6. A pass at creation does not guarantee every later allocation: the application's next block may land where B already has
   something. `alloc_paired` handles that per allocation (`AddressRefused` -> `MIRROR_ASSERT`, B `record_only` from then on,
   AFR off mid-run, the frame still correct on A). With A NVIDIA the refusal is RADV's error code, but `alloc_paired` and
   `judge_replay` decide what counts as a refusal from `MDev::report.nvidia`, which is **A's** driver
   (`topology.cpp:697`); on a cross-driver pair it must be B's (10.8, item 2).

**Proposal for the lead** (a change to H11 on the chaos branch, test mode only, default off):

- Knob `WDB_TEST_XREPLAY=probe` (unset: H11 as written). Conditions, all required: `caps.hetero`, topology `TwoCard`, the
  application enables `bufferDeviceAddress`, both devices report `bufferDeviceAddressCaptureReplay`, **B's driver is RADV**
  (`VK_DRIVER_ID_MESA_RADV`; lavapipe too, for the twin bench), A any driver except a B-side NVIDIA proprietary one.
- Device creation: request capture/replay on both (`with_bda(..., true)`), run `probe_replay` once per process (cached by
  both UUIDs) with one change for cross-driver pairs: B's opaque value is A's **device address** of the block (a buffer at
  offset 0), not A's opaque value. Log `MIRROR_ICD_DIAG probe name=bda_replay_x result= a_addr= b_addr= b_plain_addr=
  a_driver= b_driver=`.
- Yes (`b_addr == b_plain_addr == a_addr`): `b_exec=full` for the address-using application, `vm_basis=replay`; every
  `DEVICE_ADDRESS` allocation goes through `alloc_paired` with the same substitution (A's device address, from a temporary
  buffer bound at offset 0 of A's block, when A's driver is not B's).
- No / Unknown, or any later refusal: today's fallback, `b_exec=record_only` (`chaos_bda_unreplayed`, or `MIRROR_ASSERT ...
  BDA replay refused` mid-run), AFR off, the game runs on A.
- Before relying on it, fix `report.nvidia` to mean B's driver where it judges B's answer (10.8), and run the probe on the
  owner's pair natively (`wdb_smoke bda` under `WDB_TEST_CHAOS=1 WDB_TEST_XREPLAY=probe`) before any Wine run: the first
  result line answers question 2.

### 10.7 For the owner: a real Direct3D 12 game, measure only, on the RTX 5080

Once the joined kit is installed (its layer, its manifest): the layer picks the discrete card by itself (ruling 38), so
`WDB_GPU_A` is not needed. B is a second device on the same card that only records (the game uses device addresses), so the
game runs exactly as without the layer apart from a small CPU cost; nothing is routed, AFR is not involved.

1. Make the log directory: `mkdir -p ~/wdb-runs/darktide-report` (one per game).
2. Steam > the game > Properties > General > Launch Options, one line (Darktide):

   ```
   WDB_ENABLE=1 WDB_MODE=mirror WDB_TEST_SAME_DEVICE=1 WDB_AFR_REPORT=1 WDB_AFR_DEPSYNC=auto WDB_PROCESS=Darktide.exe WDB_LOG_DIR=/home/user/wdb-runs/darktide-report VKD3D_DEBUG=warn %command%
   ```

   For Dead Space (2023) and Subnautica 2 replace `WDB_PROCESS=` with the game's executable as `ps -eo args | grep -i exe`
   shows it while the game runs (without the right name the layer stays inactive: no `process filter: ACTIVE` in the log),
   and the directory name.
3. Play two minutes in a normal scene (move, turn, one fight or area change), then quit to desktop through the game's menu
   (so the layer writes its totals at device destroy). Remove the launch line afterwards.
4. Send `~/wdb-runs/<game>-report/layer-*.log`.

What the report tells us: `AFR_DEP_TOP` lists the images and buffers the game carries from one frame into the next (class
`persistent` = read before being overwritten: temporal history, accumulation targets; their sizes are the bytes the two cards
must exchange per change of owner), `AFR_DEP_TOTAL` the per-frame totals (`e_read` / `e_rmw` / `e_uav` bytes = the transfer
cost; `e_unk` what the recon could not classify; `dropped_ev` and `unresolved` should be near 0), `AFR_DEP_FEND` the frame-end
fence the frame-start gate needs, and `MIRROR_DROPS` / `MIRROR_EXT_DROPPED` what the mirror did not replay or hid. That list
is what the weekend's two cards need as their transfer set. Known blind spot (10.4): a history read only through a shader
resource view and then fully overwritten is not seen as a read.

`WDB_AFR_DEPSYNC=auto` (added 2026-11-18, DECISIONS ruling 41, AFR.md 17.6) makes the layer also run its automatic selection
measure-only, exactly as two cards would under `WDB_MODE=afr`, without changing anything in the game (no image is changed,
nothing is copied; B still only records). How to read it in `layer-*.log`:

- `AFR_DEP_INIT ... reason=mirror ... measure=1`: the measure-only selection is on (`measure=0` / `reason=mirror_no_recon`:
  `WDB_AFR_REPORT=1` is missing from the line).
- `AFR_DEP_AUTO ... state=rule rule=conservative ... blind=1`: the layer saw vkd3d-proton bind its descriptor arrays and
  switched to the conservative rule (expected in every Direct3D 12 game, at the first frame).
- One `AFR_DEP_AUTO ... state=would_promote` line per image that would be synchronised: `sig=` (format and size), `bytes=`
  (its size), `first=` why (`read`: seen read the frame after; `untouched`: the next frame does not visibly touch it, which is
  how a shader read looks; `partial`). Images cleared or fully overwritten at the start of every frame (G-buffers, depth) are
  not listed.
- `AFR_DEP_SYNC_TOTAL ... would_owner_changes= would_syncs= would_images= would_bytes=` at exit: `would_bytes /
  would_owner_changes` is the bytes per frame two cards would exchange under pattern ab; `AFR_DEP_WOULD_SYNC` lines (debug
  level only, not in this line) give it per frame.
- `AFR_DEP_AUTO_PROFILE` lines at exit: the selection as profile lines (`syncs=0` here: nothing was copied).

Expect over-selection (AFR.md 17.6, open): vkd3d-proton's own DXGI back buffers (one per swapchain image, the game's
resolution) are listed with `first=untouched` and dominate `would_bytes`; render targets written every other frame too.
Measured on `d3d12_tri` (10.4's program, Proton 9.0): the 16x16 history at every owner change (frames 64 / 128 / 192 / 256
included) plus the three 256x256 back buffers, 0.26 MB per frame, of which 1 KiB is needed.

### 10.8 Defects and open items found (no layer source changed)

1. **Recon misses a history read through a shader resource view** when the same frame then overwrites the history (the 4
   `e_over` edges of 10.4). Documented blind spot (`blind=descriptor_reads`), now with a Direct3D 12 repro:
   `d3d12_tri --history on` (frames 64 / 128 / 192 / 256). A real TAA that reads its history only through an SRV and writes a
   fresh history every frame would not be selected by `WDB_AFR_DEPSYNC=auto`. No local fix: the reads are in descriptors.
2. **`report.nvidia` is A's driver** (`topology.cpp:697`, `r->nvidia = ... in.a_id->driver_id == NVIDIA_PROPRIETARY`), and
   `alloc_paired` / `judge_replay` use it to interpret **B's** answer to a replayed allocation. Harmless while replay runs only
   on same-driver pairs (A's driver is B's); wrong on a cross-driver pair (10.6). Not changed here (the chaos branch owns
   hetero pairs); to be fixed there with the proposal.
3. **The twin bench reports `vm_isolated=yes vm_basis=two_devices`** for two lavapipe devices that share one process's address
   space (lavapipe's device addresses are host pointers), so its `b_exec=full` with buffer device addresses passes for the same
   reason SameShared would. Not a layer defect (two lavapipe devices are a software stand-in); it means the twin cannot test
   address replay (10.5).
4. **Open**: whether NVIDIA's device addresses fall where RADV can place a block (10.6, question 2), until the probe runs.
