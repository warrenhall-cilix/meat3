# WDB design record

Authoritative design record for WDB (branch `stage1`). Decisions are dated; "planned" marks anything not yet in the
repo. Knob names are those of the known-knob table in `src/common/config.cpp` (see `README.md`). Operational steps for
Stage 0 are in `RECON_RUNBOOK.md`.

## Overview

- Implicit Vulkan layer `VK_LAYER_WDB_afr` (`libVkLayer_wdb_afr.so`).
- Goal: alternate-frame rendering (AFR) across two identical RX 9070 XT on RADV, for Darktide (vkd3d-proton) under
  Proton/pressure-vessel.
- Modes (`WDB_MODE`, `src/layer/mode.h`): `recon` (Stage 0), `mirror` (Stage 1), `afr` (Stage 2). `recon` is the default.
- Build: Steam Runtime sniper SDK (`scripts/build-sniper.sh`), static libstdc++/libgcc, glibc <= 2.31
  (`scripts/check-abi.sh`), three exports (`vkNegotiateLoaderLayerInterfaceVersion`, `vkGetInstanceProcAddr`,
  `vkGetDeviceProcAddr`; `layer/libVkLayer_wdb_afr.map`).
- Licence: Apache-2.0.

## Stages

| Stage | Mode | What it does | Status |
|---|---|---|---|
| 0 | `recon` | Pass-through plus logging of what the game does; hardware probes | implemented; logs pending |
| 1 | `mirror` | Device B mirrors every call made on device A; no frame split | implemented; chaos exec stages 1 and 2 (a mismatched pair that executes, its host-memory rungs and present, docs/CHAOS_EXEC.md) implemented; WP12 isolation's GOT core implemented and tested in Docker, not yet run on RADV (see "2026-11-17, WP12 GOT core"); run on one real RX 9070 XT, 2026-11-17 (see "2026-11-17, real-hardware results"); two-card mirror not yet run; see the work-package rows below |
| 2a | `afr` | Frames alternate between A and B; blocking host handover and present (`AFR.md`: decisions A1-A12, work packages E0-E5; kit `run_stage2.sh`) | implemented; green on lavapipe; run on one real RX 9070 XT with two devices on the one card, 2026-11-17 (see "2026-11-17, real-hardware results"); two-card run not yet done |
| 2b | `afr` | What a game needs on top of 2a: non-blocking present, dma-buf transport, mixed command buffers, inter-frame dependencies, pacing | in progress, tested on lavapipe and on one mismatched pair (RX 9070 XT + integrated GPU, the tester's PC); not yet on two equal cards. Wave 1 integrated: deferred present (present thread), xfer variant, transport, pacer, two-device test ICD. Pending: P4 results, P5 recon hooks, P6, P8, P9, P10. Specs and rulings 1-53 in `stage2b/` (`ARCH.md`, `DECISIONS.md` with addenda 1-4). Rulings 41-45 implemented or recorded (41/43/44: the conservative rule is `WDB_AFR_DEPSYNC=auto`'s default; 42: `WDB_TEST_XREPLAY=probe`). Ruling 47 implemented (the thread-ending signal is deferred while a thread is inside a layer call: every entry point is a trampoline, `src/common/sigdefer.h`; see "Deferred thread exit" under Approved decisions). Rulings 46 as amended by 50, 48, 49, 50 and 53 implemented: on two physical devices game upload memory is shared by host pointer, never by dma-buf (48; `host_rung_basis=dmabuf_serialises`, MIRROR_STATS `upload_*`); 49's direct routes are not built (both block, measured) and the handover's fixed wait is gone with the dma-buf route; the transport's self-test measures blocking between two physical GPUs and `auto` passes over a blocking route (50 a; AFR_XFER `two_phys` / `*_blocks`); `WDB_AFR_PRESENT_QUEUE=auto` resolves to `own` on RADV only over a non-blocking route (46 + 50 b; `present_queue_why=auto_radv_nonblocking`); device A by default is the discrete card that drives a display, one order in the layer, meat3 and the kit (53; `how=connected_display`). Ruling 51 built and off: `WDB_AFR_PHASE=off|half|<per mille>` defaults to `off` (on the mismatched pair every setting measured worse than the default's on-screen alternation; AFR_PACE `phase_*`; to be re-measured on two equal cards, `TWO_CARD_DAY.md`). Ruling 52 built: meat3's "Hold GPU clocks while active" (`meat3-baconator hold-clocks on|off`) holds the pair's AMD cards at the highest performance level while the switch is On and restores them; proven on fake sysfs trees only, its effect is measured on the day. Outcomes of 51-53 in `DECISIONS.md` and addendum 4 |

Go/no-go gate after Stage 0: Darktide is GPU-bound per MangoHud `gpu_load`, and card B's slot gives P2P or >= ~x8.

Work packages (Stage 1):

| WP | Scope | Status |
|---|---|---|
| WP1 | Refactor | done (44b907c) |
| WP2 | Codegen (`codegen/mirror.py`) | in progress |
| WP3 | ICD loading and topology | in progress |
| WP8 | `wdb_smoke` | in progress |
| WP4 | Core vertical slice | planned |
| WP5 | Memory | planned |
| WP6 | Sync, submit, present | planned |
| WP7 | Verify and stats (incl. dropped-B-write counter) | implemented (see "Deviations" and the `MIRROR_*` / `VERIFY_*` lines in `MIRROR_LOG_FORMAT.md`) |
| WP9 | Owner kit (`run_stage1.sh`: RADV smoke pass, Darktide budget check; `MIRROR_RUNBOOK.md`) | implemented (see "2026-10-21, WP9") |
| HUD | In-layer WDB HUD (`WDB_HUD`), after WP6 | planned |
| WP11a | Stage 2 blocker, part 1: twin-diff write-back, memory classification (`classify_mem`), `wdb_smoke` idle-before-unwind | implemented (see "Known blocker for Stage 2") |
| WP11b | Stage 2 blocker, part 2: GPU-write detector, verify skips GPU-touched pages (`gpu_pages`), codegen directives, storage descriptors | implemented (see "Resolution (WP11b)") |
| WP12 | GOT-patch VM isolation (`WDB_TEST_ISOLATE=got`): the only pre-two-card hardware test of the shadow path and B-side BDA replay on RADV (`src/layer/mirror/isolate.*`; invariant 21). The GOT core (scan + atomic store, `docs/WP12_GOT_CORE.md`) is implemented and tested on Linux arm64 and x86_64 against test DSOs (see "2026-11-17, WP12 GOT core"); unproven on RADV until the one-card run's `smoke_mirror_iso` step | implemented; RADV run pending |
| HUD-1 | HUD statistics and logging, no drawing (`WDB_HUD` default off; sampler thread `wdb-hud`; `HUD_STATS` / `HUD_LAYER`; `HUD.md`) | implemented |
| HUD-2 | HUD drawn overlay (`WDB_HUD=compact\|full`; font8x8; drawn below recon and the mirror at A's real present: one extra submit per present; `COLOR_ATTACHMENT` added at swapchain creation only; `HUD_SWAPCHAIN`, `HUD_BUDGET`; invariants H1-H8 in `HUD.md`) | implemented |
| WP10 | VVL under B | stretch |

## Approved decisions

### 2026-10-20, architecture pass 1

- Device B is created by loading the ICD directly inside the layer; the loader never sees it.
- Handles: dispatchable = A's handle mapped to B's; non-dispatchable = `Wrapped{real[2]}`, generated from vk.xml in the
  style of VVL's handle wrapping.
- Host-visible memory uses shared system memory as an optimisation where it is proven (see owner note 1).
- BDA capture/replay on every allocation: A then B under a global mutex; free B then A.
- Every submit goes to both cards; fences and host waits cover both. Cross-card edges use sync_fd with host relay as
  fallback (Stage 2).
- Present handover happens at the backbuffer, so the present thread always runs on A.
- Extension allowlist plus hidden list, including `VK_VALVE_descriptor_set_host_mapping`, anti_lag and
  `swapchain_maintenance1`.
- New knobs (see `README.md`).
- Apache-2.0.
- Generated code is checked in.
- Sniper build.
- Stage 1 records the full variant only (the xfer variant comes in Stage 2).
- On mismatch at device create, pass through on A; afterwards log and return `VK_ERROR_DEVICE_LOST`, never hang.

### 2026-10-20, Stage 1 design (D1-D10 approved)

| # | Decision |
|---|---|
| D1 | `WDB_B_FAIL=degrade` by default for gameplay; `lost` in CI |
| D2 | Detect a shared VM at runtime; with a shared VM and BDA, B runs `record_only`; isolation is opt-in |
| D3 | If B bring-up fails, pass through with ERROR |
| D4 | Show the app only GPU A |
| D5 | Extra Stage 1 hides: sparse (reversed by ruling 61, see below), `shader_module_identifier`, `host_image_copy`, `pipeline_executable_properties`, device groups, `map_memory_placed`, `device_address_binding_report`, protected memory. `graphics_pipeline_library` stays allowed but is first in line to hide |
| D6 | The BDA gate is `wdb_smoke --scenario bda --windowed` |
| D7 | Halve the reported memory budget in same-device mode; Darktide at low textures |
| D8 | Hide sparse; confirm via Stage 0 run 2. **Reversed 2026-11-19 by ruling 61**: "D8 reversed: the sparse mirror" below |
| D9 | App external fd objects are A-only and logged |
| D10 | Imported-memory BDA is decided after real two-card hostshare data |

### 2026-11-19, D8 reversed: the sparse mirror (ruling 61)

**Why.** On 2026-11-19 Warhammer 40,000: Darktide (Direct3D 12 through vkd3d-proton 3.1) did not start in mirror mode: the
Proton log said `Feature level 0xc000 is not supported` (twice), `D3D12CreateDevice failed, hr 0x80070057`, and the game exited.
In recon mode (nothing hidden) it ran, and made 900 `vkQueueBindSparse` calls in its first 2000 frames (texture streaming; every
batch `buffer_binds=0 image_binds=1`, often `opaque_binds=1`: a mip tail). Feature level 12_0 needs tiled resources, which
vkd3d-proton builds on Vulkan sparse binding and residency; D8 hid them.

**What vkd3d-proton 3.1 needs** (read in its source at tag v3.1, commit 4522cc1a8b13, `libs/vkd3d`):

- The feature level (`device.c d3d12_device_caps_init_feature_level`): 11_0 always. 11_1: `OutputMergerLogicOp`
  (`logicOp`), `vertexPipelineStoresAndAtomics`, `maxPerStageDescriptorStorageBuffers` and `...StorageImages` >= 64. 12_0: 11_1,
  `TiledResourcesTier` >= 2, `ResourceBindingTier` >= 2 (always 3 in 3.1) and `TypedUAVLoadAdditionalFormats` (format features of
  the typed UAV formats). 12_1: 12_0, `ROVsSupported` (`VK_EXT_fragment_shader_interlock` pixel and sample interlock) and
  `ConservativeRasterizationTier` >= 1 (`VK_EXT_conservative_rasterization`). 12_2: 12_1 and shader model 6.5, ray tracing tier
  1.1, mesh shaders, VRS tier 2, sampler feedback, tiled tier 3 and more. `VKD3D_FEATURE_LEVEL=12_0` forces the caps (not a fix:
  the game would then use tiled resources the device cannot do).
- The tiled-resources tier (`device.c d3d12_device_determine_tiled_resources_tier`). Tier 1: `sparseBinding`,
  `sparseResidencyAliased`, `sparseResidencyBuffer`, `sparseResidencyImage2D`, `residencyStandard2DBlockShape`, and a queue
  family with `VK_QUEUE_SPARSE_BINDING_BIT` that has queues. Tier 2 also: `shaderResourceResidency`, `shaderResourceMinLod`,
  `residencyAlignedMipSize` false, `residencyNonResidentStrict`, `filterMinmaxSingleComponentFormats`. Tier 3 (reported as 4):
  also `sparseResidencyImage3D` and `residencyStandard3DBlockShape`. Per format (`device.c` format support, `utils.c`):
  `vkGetPhysicalDeviceImageFormatProperties2` with the three sparse create flags (`D3D12_FORMAT_SUPPORT2_TILED`) and
  `vkGetPhysicalDeviceSparseImageFormatProperties2` per sample count (which sample counts can be tiled). Lavapipe (Mesa 25.0.7)
  gives tier 1 (no `shaderResourceMinLod`, no `residencyNonResidentStrict`): feature level 11_1 at most there.
- Reserved resources (`resource.c`): buffers with `VK_BUFFER_CREATE_SPARSE_BINDING_BIT | SPARSE_RESIDENCY | SPARSE_ALIASED` (size
  rounded up to 64 KiB tiles), images with the same three image flags (no tiled 1D). `vkGetImageSparseMemoryRequirements` is
  read at creation.
- `vkQueueBindSparse` (two callers). (1) `resource.c d3d12_resource_init_page_table`, at `CreateReservedResource`: on the
  device's internal sparse queue (the family chosen for `VKD3D_QUEUE_FAMILY_SPARSE_BINDING`; on RADV the sparse-only family),
  one batch, waiting value N and signalling N + 1 of the device's `sparse_init_timeline` (a timeline semaphore); every queue then
  waits for N + 1 before its next submission. It binds only metadata mip tails (`VK_SPARSE_MEMORY_BIND_METADATA_BIT`, to vkd3d's
  own metadata allocation) unless "explicit init" is on, which 3.1 never turns on (`d3d12_device_requires_explicit_sparse_init`
  returns false: the driver initialises page tables to unbound). (2) `command.c d3d12_command_queue_bind_sparse` /
  `..._flush_bind_sparse`, for `UpdateTileMappings` / `CopyTileMappings`: per flush one `VkBindSparseInfo` with buffer binds (a
  range per run of tiles), image binds (`VkSparseImageMemoryBind` per 64 KiB tile, or a whole subresource at once) and opaque
  image binds for the packed mip tail (one 64 KiB `VkSparseMemoryBind` per tile at the tile's `resourceOffset`), memory the
  heap's `VkDeviceMemory` and offset, or `VK_NULL_HANDLE` for a NULL mapping (an unbind); waiting value N and signalling N + 1 of
  the D3D12 queue's `submission_timeline`, on the queue itself when its family has `VK_QUEUE_SPARSE_BINDING_BIT`, else on the
  internal sparse queue; no fence. The queue's later submissions wait on N + 1 (`d3d12_command_queue_add_wait_semaphores`).
- Besides sparse, nothing the mirror policy hides stands between the layer and feature level 12_0 (`ResourceBindingTier` is fixed,
  the typed-UAV formats and `logicOp` / `vertexPipelineStoresAndAtomics` are not hidden). 12_1 is reachable too:
  `VK_EXT_fragment_shader_interlock` and `VK_EXT_conservative_rasterization` are FORWARD in `codegen/mirror_allow.txt`. 12_2 is
  not: ray tracing (`VK_KHR_acceleration_structure`, `VK_KHR_ray_tracing_pipeline`, `VK_KHR_ray_query`) is HIDE in
  `codegen/ext_policy.txt`. The field check (2026-11-19, 21:30 UTC, the lead's diagnostic 2a): Darktide in recon
  mode with `WDB_HIDE=policy` (every extension the mirror policy hides, sparse not hidden) started and presented thousands of
  frames with no `Feature level 0xc000 is not supported` line: of what the policy hides, sparse alone kept the game from
  starting (recon applies only `WDB_HIDE`, so features other code paths clear in mirror mode are not covered by it).

**The mirror (ruling 61).**

- *Decision* (`src/layer/mirror/sparse.{h,cpp}`, `instance.cpp`, once per instance after B's bring-up; line `MIRROR_SPARSE`,
  per device `MIRROR_SPARSE_DEVICE`). `WDB_SPARSE=hide`: hidden (the behaviour before ruling 61). A without `sparseBinding`:
  nothing to show. A and B one physical device: shown (they agree by construction). Two devices: shown when they report the same
  nine sparse features, the five `VkPhysicalDeviceSparseProperties`, `sparseAddressSpaceSize`, a `SPARSE_BINDING` queue family,
  and, for every core format (1-184), image type 2D and 3D, OPTIMAL tiling, usage sampled + transfer and every sample count the
  features allow, the same `vkGetPhysicalDeviceImageFormatProperties` answer with the sparse flags and the same
  `VkSparseImageFormatProperties` (aspect, granularity, flags); otherwise hidden, with the first difference logged once
  (`reason=mismatch detail=...`). The chaos pair follows the same rule (its hide set loses the sparse token when they agree).
- *Shown* means: the nine feature bits are left in `vkGetPhysicalDeviceFeatures{,2}`; `vkGetPhysicalDeviceSparseImageFormatProperties{,2}`
  answer A's; `vkGetImageSparseMemoryRequirements{,2}` and `vkGetDeviceImageSparseMemoryRequirements` answer A's for the real
  image (the codegen keeps them hand-written; `hide_struct VkSparse*` in `mirror_overrides.txt` only means no generated fixer: the
  structures are translated by hand in `sparse.cpp` and `sync.cpp`). Hidden: none of this, as before, and `vkQueueBindSparse`
  returns `VK_ERROR_FEATURE_NOT_PRESENT`.
- *Resources* (`memory.cpp`): the sparse create flags reach both devices unchanged; a sparse buffer never gets the dma-buf /
  host-pointer handle type. At a sparse image's creation
  B's `vkGetImageSparseMemoryRequirements` is compared with A's; a difference degrades B (`sparse_reqs_differ`): the application
  lays out its binds by A's answer.
- *Binds* (`sync.cpp bind_sparse_impl`): every `vkQueueBindSparse` is carried out on A (the application's queue, under the AFR
  queue mutex) and then on B (B's queue of that queue, under B's queue mutex), each with its own memory: buffer, opaque image and
  image binds are copied per device with the device's own buffer / image and the device's own `VkDeviceMemory` of the
  application's allocation; `VK_NULL_HANDLE` (an unbind) stays null; several batches and several resources per call are
  translated entry by entry. B's memory of an allocation is its paired allocation in every rung: device memory, the shadow rung
  (B's real allocation, filled by the dirty copies), readback / refused memory (B's private copy) and `direct_a` (record-only, see
  below). The one exception is the shared rungs (dmabuf, hostptr), where B's allocation is A's pages imported: B would write the
  same bytes in its own layout (whole-memory binds of OPTIMAL images get private B memory there; a sparse bind has no such way out),
  so such a bind is refused for B (`sparse_shared_memory`) and B degrades. A resource or memory without a B half
  (`sparse_missing_on_b`), and B's queue family of the application's queue without `VK_QUEUE_SPARSE_BINDING_BIT` (a mismatched
  pair's family map; `sparse_queue_family`), degrade B the same way. A failure of B's call degrades B (`WDB_B_FAIL`), as any B failure does; A is
  never affected. AFR classifies the call "both": it never goes to the owner only.
- *Ordering on B.* Sparse binding is not ordered against command buffers by submission order (the specification needs a
  semaphore), so a correct application orders its use of the bound pages with semaphores; vkd3d-proton waits on its queue's
  submission timeline, which the bind signals. B's half of the call gets B's halves of the same semaphores (timeline values
  rebuilt for the filtered lists, binary semaphores by the pending bits as in a submit) and B's half of the fence. So a B command
  buffer that samples or copies into those pages waits on B for B's bind, exactly as on A, at the cost of the same semaphore on B
  and nothing more. A binary wait whose signal B never saw (work that ran on A only, such as an acquire) is elided on B as in a
  submit: B's bind then runs earlier than A's, never later. The B call is made in the same application call as A's, under B's
  queue mutex, so B's queue order is A's.
- *Record-only B* (one card without isolation, `b_exec=record_only`, the reference machine's default for vkd3d-proton): B
  executes nothing; it gets the call's semaphores and fence with no binds (`sparse_skipped_record_only`), so B's semaphore graph
  stays whole. *B out of use* (degraded, lost, no B queue): nothing (`sparse_skipped_b_out_of_use`). *Mismatched pair*: sparse is
  hidden; no sparse resource can exist.
- *Recon, dependency tracker, transfers, audit, compares.* A sparse image is partially resident: reading an unbound page is
  undefined unless `residencyNonResidentStrict`. It is never registered with the dependency recon (its commands count as
  `unresolved` there), never a dependency-transfer candidate and never audited (`afr_depsync.cpp image_precreate` is not asked;
  counted `sparse_excluded_transfer`); the frame handover copies swapchain images and proxies only, which are never sparse; the
  byte compares (`WDB_VERIFY`'s shadow and twin samples) compare memory, never a sparse image's view of it.
- *Budget.* On one card A's and B's pages of every bound tile are two allocations of the same heap: sparse doubles the memory of
  streamed textures like any other resource, which the halved budget of the one-card topologies (D7, `WDB_BUDGET_PCT`, 50 by
  default) already accounts for: the game sizes its texture pool by the halved budget it is shown. Two cards: each card holds its
  own copy in its own memory (100 per cent shown).
- *Statistics*: the end of `MIRROR_STATS` (docs/MIRROR_LOG_FORMAT.md): `sparse=` and the `sparse_*` counters.
- *Not covered*: a sparse bind into memory both devices map (the shared rungs) degrades B instead of being mirrored; the GPU-write
  detector of upload memory (WP11b) does not see writes into sparse resources bound to upload-class memory (it follows
  whole-memory binds); `VkDeviceGroupBindSparseInfo` and `VkFrameBoundaryEXT` are hidden, so they are stripped from B's chain;
  under chaos exec, B's timeline signals made by a bind are not recorded for the shared-queue wait check (3.6.7). Tests:
  `tests/unit/test_sparse.cpp`; `wdb_smoke --scenario sparse`; mirror bench 5.22, T.15, T.16; AFR bench step 27; the vkd3d bench's
  tiled-resource tests; `tools/d3d_win/d3d12_tiled.cpp` through Proton (`run_translate_hw.sh`).
- *On real drivers (2026-11-20, join-l f8e70be + this commit's scripts, the owner's PC: RTX 5080 on NVIDIA 615.78.08 and the
  integrated Radeon 610M on RADV, Mesa 26.2.5; no isolation mode).* `wdb_smoke --scenario sparse` with one card as both devices
  and B executing everything (`WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full`, `--no-bda`, `WDB_TEST_MEM=no_shared
  WDB_AFR_TRANSPORT=memcpy`, `WDB_BUDGET_PCT=50`) passed on both drivers in mirror, afr exec=both with verification and afr
  exec=owner: `MIRROR_SPARSE shown=1 reason=same_device`, `sparse_bind_calls=5 sparse_binds_a=8 sparse_binds_b=8
  sparse_unbinds_b=2`, no `sparse_*` failure or refusal, no `MIRROR_B_DEGRADED`, 60 of 60 frames right (`AFR_SELFCHECK bad=0`),
  exec=both `verify_ok=30 verify_mismatch=0`, no kernel message. The blocks the scenario fills through a buffer that aliases the
  sparse image's memory sampled right on both drivers (so neither driver kept that image compressed), and its mip-tail and
  sparse-buffer checks passed. The drivers lay the
  image out differently (RADV: memory type 0, mip tail at offset 0; NVIDIA: memory type 1, mip tail at offset 327680; both a
  128 x 128 granularity and a 64 KiB page), which the per-device translation of the binds absorbs. The cross-vendor pair
  (`WDB_TEST_CHAOS=1`, the RTX 5080 as A, the Radeon 610M as B) hides sparse, as the rule above says: `MIRROR_SPARSE shown=0
  reason=mismatch detail=feature:sparseResidency2Samples` (NVIDIA offers sparse residency for 2, 4, 8 and 16 samples and
  `sparseImageFloat32AtomicAdd`, RADV on that GPU none of them); `wdb_smoke` then skips its scenario. `d3d12_tiled` through
  Proton 9.0 and Proton Experimental passed on both drivers: with sparse shown the device is created at feature level 12_0 and
  maps, unmaps and remaps its tiles with every readback right; with `WDB_SPARSE=hide` it is refused exactly as the game was
  (`Feature level 0xc000 is not supported`, hr 0x80070057, exit 3). In those runs B was record-only (vkd3d-proton uses buffer
  device addresses and one card without isolation cannot replay them), so B received the binds' semaphores only
  (`sparse_skipped_record_only`); a vkd3d-proton bind carried out on B has run only on lavapipe so far. Commands and tables:
  REALAPPS.md "Sparse on real drivers".

### 2026-10-20, owner's notes on the Stage 1 approval

1. Host-shared memory is an optimisation, not a requirement. The baseline for CPU-written memory is shadow buffers plus
   dirty tracking (uffd; the soft-dirty fall-back was dropped, see "Deviations"). A hostshare failure must not block Stage 2;
   it only selects the copy path.
2. Before any dlmopen work, investigate cheaper isolation: libdrm amdgpu device dedup, RADV winsys, a separate instance
   or render node, env knobs. dlmopen inside pressure-vessel is the last resort.
3. Single-card "B actually renders" is low priority, because two-card mode has no shared-VM problem. Record-only B is
   acceptable for Stage 1 plumbing.
4. lavapipe CI covers wrapping, sync and submit. The Stage 1 kit must include a RADV-specific `wdb_smoke` pass before
   Darktide, with logs designed to diagnose RADV-only failures (VM sharing, dma-buf, capture/replay placement) from one
   host session.
5. `run_stage1.sh` verifies that Darktide launches and reaches the Mourningstar with the halved budget before any mirror
   testing, and logs the budget the game sees. If it fails, fall back to ~75% and say so in the results.
6. Add an assertion counter for B writes into shared host memory that get dropped (stats).
7. Overlay: the MangoHud dual-GPU config ships in the kit (`scripts/MangoHud-wdb.conf`). An in-layer WDB HUD
   (`WDB_HUD`) is built after the Stage 1 present path. It shows per-GPU sysfs, `gpu_metrics` v1_3 and fdinfo stats plus
   layer stats; in afr mode also the AFR lines and the frame-owner strip (`HUD.md`).
8. The owner currently has one GPU; `run_stage0.sh` auto-detects single or dual mode.

### Deviations from the approvals (2026-10-20, WP7 review)

| Item | Approved | Now | Reason |
|---|---|---|---|
| Dirty-tracking fall-back (owner note 1: "uffd, with soft-dirty fallback") | auto order uffd_async, uffd_sync, soft_dirty, fullcopy | auto order **uffd_async, uffd_sync, fullcopy**; `soft_dirty` only with `WDB_DIRTY=soft_dirty`, which logs a one-time WARN | soft-dirty has an unfixable scan-to-clear race: a write that lands between the pagemap scan and `clear_refs` is lost, and vkd3d-proton writes upload heaps concurrently with submits. A lost write leaves B (and the next submit's data) stale with no error. fullcopy is slower but exact |
| Host-side signals | not specified | `vkSetEvent` and `vkSignalSemaphore(KHR)` flush the dirty shadows (all queues of the device) before they are forwarded, on both devices | vkd3d-proton implements `ID3D12Fence::Signal` from the CPU this way; the signal can release GPU work that reads upload memory written after the last submit |
| B failure log lines | `MIRROR_B_FAILED` followed by `MIRROR_B_DEGRADED` | one canonical line: `MIRROR_B_DEGRADED` (reason and object) or `MIRROR_B_LOST` (policy lost) | the pair duplicated every event |
| Teardown after degrade | skipped B's drain when B was unusable | bounded best-effort cleanup (`vkDeviceWaitIdle` on a helper thread, at most 2 s and never beyond `WDB_WAIT_LIMIT_MS`); when B goes idle (or reports lost) the destroys held back since the degrade run first, oldest first (invariant 22), then B's internal fences and stall objects, then B; abandoned (`MIRROR_B_ABANDONED deferred_abandoned=<n>`) when it does not go idle, leaking B with everything queued. An abandoned B also keeps what its driver's threads run on for the life of the process: B's private instance is not destroyed (`MIRROR_B_INSTANCE_KEPT`), its ICD reference is not dropped, and the shared objects behind B's entry points and the layer itself are pinned (`RTLD_NODELETE`, `pinned=` on the line) | skipping it leaked B's internal fences and stall objects and left layer-side records pointing at a deleted device. The abandon once crashed (SIGSEGV in lavapipe after `MIRROR_B_ABANDONED`, 1 in 160 runs under load; every run with `WDB_TEST_B_ABANDON=hold`): the layer destroyed B's private instance and dropped its ICD reference at vkDestroyInstance, then the loader dlclosed the library, unmapping the code B's queue thread was running. Destroying the application's objects on B at the time of the app call crashed lavapipe in about 15% of `WDB_TEST_B_STALL` degrade runs: the degrade releases the stall, B runs on, and its compute workers read descriptor pools, buffers and pipelines the application had just destroyed after A's fence signalled |
| Destroys after degrade | not specified (destroys followed the object mask) | invariant 22: queued per device (`DeferredList`, src/layer/mirror/deferred.h) while B is out of use and not proven idle; frees and resets of B command buffers, command pools, descriptor sets and descriptor pools are skipped (what they free goes with the pool). A non-blocking idle probe (an empty batch with a fence on each B queue, read on later destroys) runs the queue early once B is idle (`MIRROR_B_DEFERRED_RELEASED reason=b_idle`); the drain at vkDestroyDevice does it otherwise. Counted in `MIRROR_STATS deferred_destroys / deferred_released`. The probe is submitted from whichever app call first asks, under B's per-queue mutex: an exception to invariant 9, safe because every layer use of a B queue takes that mutex and a submit re-checks `b_usable()` under it | B out of use is not B idle: a B-lag timeout gives up waiting, it does not stop B. Waiting for B in the app call would undo the point of the degrade; queueing costs a lock and a vector push per destroy, and only after a degrade |

### 2026-10-21, WP9 (owner kit) layer changes

| Item | Change | Reason |
|---|---|---|
| Host memory under `b_exec=record_only` | The topology decision gives `host_rung=direct_a` when B only records: every host-visible allocation maps A's real memory, with no shadow, no dirty tracking and no copies. No dirty tracker is acquired at all (`dirty_tracker_needed`, memory.h), so the game process gets no userfaultfd and no uffd handler thread; `MIRROR_DIRTY backend=none reason=direct_a` is logged instead of the backend selection (selecting one would itself create a userfaultfd for its self-test). Decided in `decide_host_rung` (invariant 11). `WDB_TEST_MEM=shadow` keeps the normal ladder, and a tracker, for CI. Logged in `MIRROR_MEM_INIT` (`host_rung_basis`, `dirty_tracking`) | B never executes command buffers, so its memory contents do not matter; the fullcopy fall-back could overwrite GPU-written bytes in persistently mapped memory, which on one GPU would hurt the game on A for no benefit, and a uffd handler thread in the game would be cost for nothing. A later switch to record_only at run time (B refused a BDA replay address) does not change the ceiling: allocations made before it stay shadowed, with the tracker acquired at device creation. The ceiling never moves from `direct_a` to shadow (it is set once, and `b_exec` only ever moves to record_only), so a tracker is never needed later |
| `WDB_BUDGET_PCT` in recon | Honoured when set explicitly: heap sizes and VK_EXT_memory_budget values are scaled exactly as mirror does (shared helpers in `memory.h`), with `BUDGET` lines (the `MIRROR_BUDGET` fields). Unset changes nothing (the memory-property intercepts are not even installed). Not applied under the mirror overlay (mirror scales it itself) | Owner note 5: verify that Darktide reaches the Mourningstar with the reduced budget before any mirror testing (`run_stage1.sh` M0) |
| `wdb_smoke` hostmem | Skips with a reason when no host-visible coherent memory type exists | A device without one is not a mirror failure |
| vkcheck in the Stage 1 kit | Now reports `MIRROR_DIRTY backend=none reason=direct_a`; the pressure-vessel dirty backend comes from Stage 0's `uffd_pv` step | Follows from `host_rung=direct_a` above: no tracker is acquired, so none is selected |

### Flaws found in the approved design, and resolutions

| Flaw | Resolution |
|---|---|
| Imported memory cannot replay BDA per spec (VUID-VkMemoryAllocateInfo-opaqueCaptureAddress-03333) | D10 and owner note 1 |
| On one GPU, A and B share a VM | D2 |
| B's transfer writes would land in shared host memory | B drops transfer commands whose destination is shared host memory, or redirects them to a twin buffer under `WDB_VERIFY` |
| Mirror needs no cross-card sync | B consumes binary semaphores locally; sync_fd is deferred to Stage 2 |
| External-memory create info must be known at create time | Add DMA_BUF to all buffers and to LINEAR images; OPTIMAL images bound to host memory get private memory on B |
| Memory-type identity breaks for imported memory | Imported memory uses a type with equal property flags |

### Findings: RADV/libdrm VM sharing and import (2026-10-20)

Sources: Mesa 36bb11df (27.0.0-devel), libdrm b97cbde1 (2.4.134).

- **Kernel side:** the amdgpu kernel VM is per drm_file (per `open()` of the render node). This comes from a source
  summary and has not been checked line by line.
- **libdrm dedup:** `amdgpu_device_initialize()` dedups devices by primary node name (`amdgpu_device.c:49-66`,
  `229-231`). A second initialise on the same card returns the existing handle and keeps the first fd, so the VM is the
  same.
  - `amdgpu_device_initialize2(fd, deduplicate_device, ...)` exists (`amdgpu.h:562`).
  - Quirk: if a name lookup fails, the devices are treated as equal.
- **RADV:** uses `ac_drm_device_initialize` -> `amdgpu_device_initialize` with dedup on (`ac_linux_drm.c:58-59`;
  `radv_amdgpu_winsys.c:231`). The winsys is per VkDevice, but a dedup'd amdgpu_device means one shared VM per process
  per card.
  - A separate VkInstance does not help.
  - No env var or `RADV_DEBUG` option disables dedup.
- **Consequence:** on one GPU, A and B share a VM (`SameShared`), which confirms D2. Two distinct cards have different
  primary nodes, so they are not deduped and get separate VMs.
- **RADV dma-buf/fd import ignores opaqueCaptureAddress:** `radv_device_memory.c:124-127` -> `radv_bo_from_fd` with no
  replay address; `radv_amdgpu_bo.c:923` allocates the VA at base 0.
  - This confirms flaw 1 and settles D10 in practice. Any allocation that requests DEVICE_ADDRESS (vkd3d-proton does
    this for all of them) cannot use the dmabuf or hostptr host rungs.
  - The shadow + dirty-tracking path is therefore REQUIRED for host-visible, BDA-bearing memory in two-card mode, in
    line with owner note 1.
  - `host_rung` is chosen per allocation: dmabuf/hostptr only without DEVICE_ADDRESS, otherwise shadow.
  - **Two physical devices take hostptr, never dmabuf (ruling 48, 2026-11-18).** The device-level ceiling on TwoCard (and every
    chaos pair) is hostptr when its probe passes, else shadow (`host_rung_basis=dmabuf_serialises` when only the dmabuf probe
    passed). Measured on the tester's RX 9070 XT + integrated GPU (one RADV, kernel 7.2.9) with `hostshare --cross-sync` (each mode in
    its own process, three runs each, stable): while a host-visible dma-buf exported by A is imported on B, B's 64 KiB copy out of
    the import submitted 2 ms into a 50.7 ms job on A finished after 48.6 ms (48.4/48.6/49.4): it waited for A's job, which
    neither touched the buffer (touch=0) nor was related to it. The same copy with a host pointer imported on both devices, or out
    of a buffer private to B, took 0.10 ms; the reverse direction (B busy, A copies) 0.06-0.15 ms in every mode. In an earlier
    run with all three modes in one process, B's copy out of its PRIVATE buffer waited 48.9 ms as well: a live import alone makes
    every submit of the importer wait for the exporter's in-flight work (amdgpu implicit synchronisation through the shared
    reservation object, inferred from behaviour, not from the kernel side; hostshare's devices enable bufferDeviceAddress, under
    which RADV puts every buffer of the device into every submission, so this is what every DXVK / vkd3d-proton game gets;
    without it only the submits that use the import wait, which for upload memory read every frame is every frame). Shared game upload memory exported by A would put
    every B frame behind A's frame in flight: the two GPUs would stop running in parallel. Host pointers are two independent
    userptr buffers, with no shared reservation: no wait. (The AFR transport's dma-buf route on that pair, where B exports and A
    imports, shows the same wait from the other side: tester-smooth-pair-report, `premise`.)
    In the layer (afr_gamelike, 1280x720, each device rendering only its own frames, loads balanced at about 11.5 ms per frame,
    the mapped draw ring as upload memory, three runs each): shadow 167.9 fps and hostptr 167.9-168.2 fps with A's / B's service
    times 11.2-12.7 / 11.8-12.0 ms (the devices overlap: two frames per service time), forced dmabuf (`WDB_TEST_MEM=dmabuf`)
    78.6-78.8 fps with service times 24.3-24.8 / 25.2-25.8 ms (each device's frame lasts both frames: serialised).
  - **What the hostptr rung saves, and where it does not apply.** afr_gamelike with a 16 MiB streaming upload per frame
    (light GPU load, three runs each): shadowed, the layer's write-back took 16.6 MB of dirty pages per submit, 2.6-2.8 ms of
    copies plus 1.2-1.3 ms of twin diff per frame on the CPU, 222-243 fps in mirror mode and 232-242 fps under exec=owner;
    shared by host pointer, nothing per frame, 511-529 and 478-497 fps. A's GPU time per frame rose from 0.47 to 0.86 ms: its
    copy out of the 16 MiB now reads the cached (snooped) import instead of write-combined GTT. The Direct3D programs through
    Proton are unchanged: DXVK and vkd3d-proton put their upload heaps in ReBAR memory (`DL|HV|HC`, MIRROR_MEM
    `rebar_shadowed=2`) and allocate them with DEVICE_ADDRESS, so both rules keep them shadowed (about one dirty 4 KiB page per
    frame in d3d11_tri / d3d12_tri). Sharing those would need B's import at A's address, which RADV's host-pointer and dma-buf
    imports do not take, and system memory in place of VRAM.
  - **The dmabuf probe on two physical devices is GPU-side (ruling 48 a).** amdgpu cannot CPU-fault a dma-buf imported from
    another device through the importer (SIGBUS, CHAOS_EXEC.md 3.7 item 6), so `probe_dmabuf` on two devices exports each
    distinct upload-class type of A (`dmabuf_probe_types`: 2 and 3 on the RX 9070 XT), writes a pattern through A's mapping, has
    B's GPU copy its import into a host-visible buffer B owns and compares that (`dmabuf_read_mode` = `GpuCopyOnB`). The forked
    CPU read is kept as a debug-level diagnostic only (`MIRROR_ICD_DIAG probe name=dmabuf_cpu_diag`), deciding nothing. The rung
    as used never needs a CPU touch of B's import: the application maps A's memory (or the host pointer) only; B's GPU only
    reads shared memory, its writes into it are dropped (`kFlagSharedHost`, `DropReason::SharedHostDst`), and readback memory is
    never shared (invariant 18), so no path needs B's GPU to write shared memory for A's CPU to read. The probe still decides
    whether `WDB_TEST_MEM=dmabuf` may force that rung there; one physical device is unchanged (CPU read in process).
  - **The hostptr import type (ruling 48 b).** RADV's `vkGetMemoryHostPointerPropertiesEXT` allows only its `HV|HC|HCACHED` type
    for anonymous memory, while the application's upload type is `HV|HC` (GTT): the rung demanded identical flags, so every
    upload allocation was shadowed. `pick_host_import_type` (host_import_logic.h, one pure rule for the mirror's rung and the
    chaos pair's B import) takes an exact type first, then a type whose flags differ only by HOST_CACHED (never losing
    HOST_COHERENT, never adding or dropping DEVICE_LOCAL, AMD device-coherent / uncached, protected or RDMA bits; the chaos pair's
    B import may also drop DEVICE_LOCAL). ReBAR (`DL|HV|HC`) allocations stay shadowed: system memory is a different class.
    Buffers and LINEAR images get the host-allocation handle type under a hostptr ceiling (as they get the dma-buf one under dmabuf).
- **Capture/replay placement:** replayable VAs are allocated top-down (`amdgpu_vamgr.c:248`), others bottom-up. A failed
  replay with a non-zero address returns `VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS` (`radv_amdgpu_bo.c:480`).
- **Cheaper isolation options (not built; the owner decides).** The owner rated single-card isolation low priority.
  - (a) **In-process GOT patch:** when the layer creates device B, temporarily redirect RADV's GOT entry for
    `amdgpu_device_initialize` to a wrapper that calls `amdgpu_device_initialize2(fd, false, ...)`. Scope it to B's
    `vkCreateDevice` with a thread-local flag; full RELRO means an `mprotect` is needed around the write. Estimated ~200
    lines. No env changes, no dlmopen. Risk: fragile against Mesa changes and static-linking cases.
  - (b) **LD_PRELOAD shim:** a separate tiny .so with the same wrapping, enabled through the launch options. Env-only,
    but adds a second artifact and has to survive pressure-vessel.
  - (c) **dlmopen of RADV:** last resort, as before.
  - **Chosen and built: option (a), WP12** (`WDB_TEST_ISOLATE=got`, `src/layer/mirror/isolate.*`, invariant 21). The owner
    approved (a) behind the knob as the only pre-two-card hardware test of the shadow path and B-side BDA replay on RADV:
    with `record_only`/`direct_a` the shadow fixes cannot be exercised on RADV at all. The slot is restored immediately
    after B's `vkCreateDevice`, the scope is thread-local, isolation is verified at run time (distinct VM via drm-client-id
    then `kcmp`, plus B replaying A's capture address at the same address; VA overlap is logged as supporting evidence
    only), and any failure falls back to `record_only` with an ERROR. The libdrm
    "lookup failure = equal" quirk (`amdgpu_device.c fd_compare`) is handled explicitly by never comparing node names. The
    GOT scan and the atomic patch/restore store were left to the owner (`docs/WP12_GOT_CORE.md`) and implemented on
    2026-11-17 (see "2026-11-17, WP12 GOT core"). Not (b), not (c).

### Known blocker for Stage 2: shadow write-back clobbers GPU writes (found 2026-10-21, pre-dates WP9)

Being addressed by WP11a (implemented: twin-diff write-back, memory classification, the `wdb_smoke` unwind fix; invariants 18-20) and
WP11b (implemented: GPU-write detection, `verify_region` skipping GPU-touched pages). See "Resolution (WP11a)" at the end of this
section and "Resolution (WP11b)" after it.

- **Repro:** `wdb_smoke` on lavapipe with `WDB_MODE=mirror WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full
  WDB_TEST_MEM=shadow_cached,noncoherent`. Five scenarios fail: timeline, binary_chain, mt_record, mt_submit and
  upload_readback. They pass with `WDB_DIRTY=diff`.
- **Cause A:**
  - fullcopy, and the scan-failure `set_all` fall-back (`memory.cpp:506`), treat every page as dirty. `copy_pages`
    (`memory.cpp:388-419`) then writes the stale shadow over A and B, so GPU-written data is lost.
  - Even under uffd, whole-page copies clobber GPU writes that share a page with a CPU write.
  - `shadow_invalidate`'s memcpy marks pages dirty, and they are written back.
  - It affects A on two cards. It does not affect `direct_a` (single card / record_only).
- **Cause B:** coherent shadows never see GPU writes, because apps do not call `vkInvalidateMappedMemoryRanges` on
  coherent memory.
- **The SIGSEGV** is a `wdb_smoke` bug: it frees buffers while frames are in flight when `expect_ok` throws
  (`sc_mem.cpp:296`, `vk.cpp:500`).
- **`MIRROR_ASSERT shadow page differs`** is a `verify_region` false positive whenever the GPU wrote the page.
- **Proposed fix (awaiting owner sign-off):**
  - (a) Twin-diff write-back, byte-exact like the diff backend; otherwise refuse to shadow (A goes direct, B goes
    stale). Exclude invalidate-written bytes.
  - (b) Never shadow coherent memory that the GPU writes and the CPU reads.
  - (c) Fix the `wdb_smoke` idle-before-unwind bug; make verify skip GPU-touched pages; run bench step 5 under both
    fullcopy and diff.
  - Also: `shadow_gpu_writes` counts only transfer commands, so it under-reports shader writes.
- **Status:** must be fixed before Stage 2 on two cards. Stage 1 single-card is unaffected; verified at run time
  (`host_rung_ceiling=direct_a`, `dirty_tracking=off`, `passes=0`).
- **Resolution (WP11a, 2026-10-21):**
  - (a) Twin-diff write-back (`src/layer/mirror/writeback.h`, `memory.cpp writeback_pages`): every shadow has a private twin (what A
    and B were last given, never tracked). Each candidate page the dirty backend reports (all pages under fullcopy or after a scan
    failure, logged once as `MIRROR_WB fallback=all_pages`) is compared with the twin and only the differing bytes are copied
    (shadow -> twin -> A, B). Invalidate refreshes twin and shadow from A, so invalidate-written bytes are never written back.
    Fixes cause A under every backend.
  - (b) `classify_mem`: only upload memory (host visible, not cached) is shadowed or shared. Readback (HOST_CACHED) and refused types
    (DEVICE_COHERENT_AMD, DEVICE_UNCACHED_AMD, PROTECTED, RDMA_CAPABLE_NV) map A directly and leave B stale. Fixes cause B for
    real drivers; `WDB_TEST_MEM=shadow_cached` still forces it on lavapipe for testing.
  - (c) `wdb_smoke` waits for the device to go idle before RAII releases during an exception unwind (`Ctx::idle_for_unwind`).
  - Done in WP11b: `verify_region` skips GPU-written pages instead of flagging them (`MIRROR_ASSERT shadow page differs`), and
    `shadow_gpu_writes` covers image, attachment and transform feedback writes as well as transfers.
  - **Coupling (twin-diff and the UPLOAD contract):** twin-diff only sees bytes the CPU changed. If the GPU modifies a byte and the
    CPU then rewrites the value it had before, the shadow still equals the twin, so the write is never sent. That is only safe when
    the GPU never writes the memory: the D3D12 UPLOAD contract. Readback memory breaks it, so it is never shadowed.

### Resolution (WP11b, 2026-10-21): the GPU-write detector

The UPLOAD contract is now checked instead of assumed. Log lines: `docs/MIRROR_LOG_FORMAT.md` ("GPU-write detector").

- **Class tracking.** `MemExt::cls` holds `classify_mem` of A's type. A buffer or image bound to upload-class memory (any rung:
  shadow, dmabuf, hostptr, direct_a, no tracker) gets `kFlagUploadClass` (`note_bind`); buffers also record A's requirement size.
  Codegen `inherit_flag` passes the flag to buffer views, image views and framebuffers (OR over `pAttachments`; imageless framebuffers
  are checked at `vkCmdBeginRenderPass*` through `VkRenderPassAttachmentBeginInfo`). Buffers and images record A's requirement size
  at bind: a write is taken to cover [bind offset, bind offset + size). `Wrapped::flags` is only accessed atomically (bits are set
  after the wrapper is published).
- **Definite writes** (checked when A records the command, after the unwrap validated the handles; one byte load and test per handle,
  nothing more unless the flag is set): transfer destinations (`shared_host`, `vkCmdCopyQueryPoolResults` included), image destinations
  (`gpu_write_image`: copies, blits, resolves, clears), rendering attachments (`vkCmdBeginRendering*` views with resolve targets when a
  resolve mode is set; the framebuffer of `vkCmdBeginRenderPass*`) and transform feedback buffers (`gpu_write_xfb`). Into a shadowed
  allocation: `MIRROR_ASSERT shadow_gpu_write` (the twin-diff coupling above is broken); elsewhere `MIRROR_UPLOAD_GPU_WRITE` (WARN).
  Once per allocation, with size, type, debug name, command, rung and `reclassified`. No demotion: the allocation keeps its rung.
- **Possible writes:** storage buffer (dynamic), storage texel buffer and storage image descriptors that name upload-class memory, seen
  in `vkUpdateDescriptorSets`, update templates and push descriptors (device A only). Writability comes from the SPIR-V `NonWritable`
  decoration (`spirv_reflect.h`, a minimal reflector, no dependency): shader modules are reflected once at creation (inline maintenance5
  stages at pipeline creation), and every pipeline marks its bindings read-only or writable on the set layouts through its pipeline
  layout (`storage_rw.h`; a sticky union, so one writing pipeline makes the binding writable; a binding no reflected pipeline uses yet is
  "unknown" and counts as written: `shadow_uav_binds`, `MIRROR_SHADOW_UAV_BIND rw=unknown`, kept apart in
  `shadow_storage_binds_unknown`). Measured cost on lavapipe's `wdb_smoke` shaders: about 1 us per module of 400-900 words.
  Shader objects are hidden by the allow-list and ray tracing pipelines are not reflected (their bindings stay unknown).
  - A write that rolls over past the end of a binding is attributed to the bindings that receive it (`DslInfo::segments`).
  - **Late pipelines.** A descriptor is classified when it is written, but a pipeline created later (asynchronous compiles) can make
    its binding writable. A set that holds an upload-class storage descriptor gets `kFlagUploadClass` and a small `SetRecord`
    (allocation, byte range, binding, array element of each such descriptor); `vkCmdBindDescriptorSets*` re-evaluates the record when a
    pipeline changed any binding since (a global generation, `storage_rw_gen`), counting `shadow_storage_rw_transitions` and treating
    a binding that turned writable / unknown as a possible write (counted, marked, logged once per allocation). A set without such
    descriptors costs one flag test per bind. Push descriptors are classified when pushed (the push is the bind).
  - **Copies.** `VkCopyDescriptorSet` (vkd3d-proton copies from its CPU-only descriptor heaps into the shader-visible one) carries the
    source set's record entries to the destination, classified by the destination's (layout, binding).
  - **Mutable descriptors.** vkd3d-proton's bindless heaps put SRVs and UAVs in one `VK_DESCRIPTOR_TYPE_MUTABLE_EXT` binding. The
    writability is per binding, so the split is coarse there: once any shader writes the heap binding, every upload-class descriptor
    in it counts as a possible write. `MIRROR_REFLECT mutable_binding` (INFO) shows when that happens (Darktide logs will tell whether
    it does).
- **Verify:** pages a detected or possible write covered (`MemExt::gpu_pages`, kept only under `WDB_TEST_MEM=verify`) are skipped by
  the verify comparison and counted as `verify_skipped_gpu_pages`. `tests/integration/storage_late` shows both the late-pipeline
  re-evaluation and that the marking is needed (with it disabled, the record_only run reports `verify_mismatch_b=8`). The record_only false positive ("a=equal b=differs") that `mem_shadow` and `test-mirror-lavapipe.sh`
  tolerated after WP11a is gone; neither tolerates it any more.
- **Blind spot: buffer device addresses.** Shader writes through buffer device addresses (vkd3d-proton root descriptors and raw-VA
  views) are invisible to the layer: `shadow_gpu_writes=0` does not prove the GPU never wrote upload-class memory. `MIRROR_STATS`
  prints `bda_writes=unobservable` and a one-time INFO (`MIRROR_GPU_WRITE_DETECTOR`) says so.

### 2026-11-17, Stage 2 (AFR) start

Design and build spec: `AFR.md` (decisions A1-A12, invariants F1-F9, work packages E0-E5). In short:

- AFR is mirror mode plus an ownership policy: a frame is the interval between two presents, its owner (A or B) comes from
  `WDB_AFR_PATTERN`, and ownership is applied at submit, never at record (A1-A3, A5). A command buffer with render work goes to the owner
  only; everything else, and every semaphore and fence, still reaches both devices (A6, F2, F3).
- `WDB_AFR_EXEC=both` executes everything on both devices and alternates only the presented image: the oracle for `WDB_AFR_VERIFY`
  and the first run on new hardware (A4).
- B renders into a proxy of each swapchain image; at the present of a B-owned frame the proxy is copied to A's image through host
  memory (`host` handover, blocking) and A presents, so the application, the swapchain and the present stay on A (A8, A9).
- AFR runs only when B executes (`b_exec=full`, not hetero, healthy); anything else is `AFR_OFF reason=...` and the device behaves
  as mirror; it never turns back on, and a B failure is the existing D1 degrade (A10, A11, F7).
- Queries, event status, addresses and readback memory stay answered from A (A12, invariant 6).
- Known limits of this stage: inter-frame GPU state (temporal effects) is a frame stale on the device that did not render the
  previous frame under `exec=owner`; mixed upload-and-draw command buffers; the blocking handover.
- Stage 2b: non-blocking handover, dma-buf transport, the xfer-variant recording, inter-frame dependency synchronisation,
  owner-aware query results, frame pacing. (The HUD frame-owner strip is built: `HUD.md`.)
- One-card testing: `WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full` (A and B are two devices on one GPU, B executes); the kit is
  `run_stage2.sh` / `AFR_RUNBOOK.md`. A game that uses buffer device addresses (Darktide) runs with `b_exec=record_only` on one card,
  so AFR reports `AFR_OFF reason=record_only` for it until the second card is installed.

### 2026-11-17, first real-driver Stage 1 run (RX 9070 XT, RADV): test-token decisions

| Item | Decision | Reason |
|---|---|---|
| `WDB_TEST_MEM=shadow` | Means "the shadow rung": besides keeping record_only off `direct_a` (`ProbeInput::force_shadow`) it caps the shared rungs per allocation exactly as `no_shared` does (`mem_test_flags`, memory.h). `MIRROR_MEM_INIT` gains `no_shared=<0\|1>`; the ceiling it prints is still the device-level one | On RADV both the dma-buf and the host-pointer probe pass, so "keep the normal ladder" chose `dmabuf`: the kit's `shadow_uffd` step (`mem_shadow ... shadow` under record_only) shared every allocation (`shadow_allocs=0`) and tested the dma-buf rung while it claimed to test the shadow. Lavapipe always takes shadow, which hid it from CI. A test that names the shadow rung must get it |
| `WDB_TEST_MEM` matching | Every item is a whole token (`test_mem_has`), `hostptr` and `dmabuf` included (they were substring matches) | The tests (`mem_shadow`, `storage_late`) match whole tokens; the layer must read the same list the same way |
| `WDB_TEST_MEM=no_probe` (new, testing) | Skips `probe_hostptr` and `probe_dmabuf` (`host_probe_skip`, topology.h). They are logged as `skipped`, so the host rung follows the rule for a probe that did not say yes: `shadow`, or `direct_a` under record_only; `hostptr` / `dmabuf` then force nothing | On the same run every process that ran these probes on two devices of one GPU and then left through `exit()` aborted in glibc's `free()` (vkcheck 5 of 5; mem_shadow 16 of 30), while processes that skipped them or left through `_exit()` did not, and one plain `vulkaninfo` with no WDB aborted too. The token lets one re-run separate the probes from the rest of the layer. It is a diagnostic, not a fix: nothing proves the probes are at fault |
| Exit-time audit of the layer | What the layer does in `exit()`, measured on lavapipe (an `LD_PRELOAD` shim on `__cxa_atexit` / `__cxa_thread_atexit_impl` / `dlclose`, and `LD_DEBUG=files`): one thread-local destructor, `Arena::~Arena` (`thread_arena`, registered through `__cxa_thread_atexit_impl` on the first mirror call of a thread), and these static ones: `log::atexit_flush` (stops the writer, `fclose`s the log), `dirty::g_sel` (`optional<Selection>`), `dirty::g_tracker` (`unique_ptr<Tracker>`, empty once every device was destroyed), recon's `HideLogger` and libstdc++'s error categories (trivial). The loader's `dlclose` does not unload the layer: the pending thread-local destructor keeps it mapped (no NODELETE flag, no unique symbols, the HUD sampler's pin only with the HUD on), and its fini runs after `main` returns, while device_select's runs at its `dlclose`. So `Arena::release_all()` makes the first `free()` calls inside `exit()`, then the static destructors run. A backtrace through them is ambiguous: culprit, or first victim of earlier heap damage. The Arena allocates and releases its blocks with `malloc` / `free` only (no aligned allocation; hooks swapped only in a unit test), releases each block once (rewinds never free), and is safe to use after `release_all()`. The one defect found: a request near `SIZE_MAX` wrapped in the 16-byte rounding and returned 16 bytes; it now fails (`Arena::kMaxAlloc`). Not reachable from Vulkan counts, so not the cause of the aborts | The aborts happened after the loader printed "Unloading layer library" for every layer, which read as "after WDB was unloaded"; it was not unloaded |
| Exit-time abort on that machine (`free(): invalid size`, exit 134, in `vkcheck`, `mem_shadow`, `vulkaninfo`) | Not the layer. The kits export `DISABLE_MANGOHUD=1` for their own programs; the game launch lines they print keep MangoHud | A crash check on the machine the same day (5 runs per cell): `vkcheck` with MangoHud on aborts 4 of 5 without the layer and 4 of 5 with it; with MangoHud off 0 of 5 either way; `vulkaninfo` 2 of 5 on, 0 of 5 off. The systemd-coredump backtrace is `free()` called from `libMangoHud.so` on its `mangohud-amdgpu` thread while the main thread is in `exit()` (MangoHud 0.8.4, Mesa 26.2.4). The `abort_controls` matrix in `run_stage1.sh` stays for the next unexplained abort |

### 2026-11-17, real-hardware results (RX 9070 XT, RADV, one card)

Added, not rewriting the entries above. The first runs of the Stage 1 and Stage 2 kits (`wdb 943407b`, built 2026-11-17T20:23Z)
on the test machine: one discrete RX 9070 XT (`0000:03:00.0`) and the CPU's iGPU (`0000:74:00.0`), RADV
(Mesa 26.2.4), kernel 7.2.9, Wayland with XWayland. Topology `SameShared` throughout: A and B are two `VkDevice`s on one GPU
and one address space. The run directories were read only from `scratchpad/tester-run2/` (`stage1-*`, `stage2-*`, each with a
`summary.txt`); they are data from another machine.

**Stage 1 (mirror).**

- The shadow memory path is exact on RADV with every tracking back end, on the host and inside the Steam container
  (pressure-vessel): 15 of 15 `shadow_uffd` cells pass on each, `uffd_async`, `uffd_sync` and `fullcopy` times five modes, with
  `gpu_lost=0`, `cpu_lost=0`, `garbage=0` wherever printed and the shadow really taken (`shadow_allocs` 3, 4 or 68). The
  automatic choice was `uffd_async`.
- The smoke scenarios, fixed after the earlier run on this machine (the 2026-11-17 test-token entry above), now all pass on RADV:
  `plain`, `recon`, `mirror` 15 pass / 1 skip (`present` is windowed only), `mirror-full` 16 pass / 5 skip (those five are
  windowed-only scenarios; `bda` excluded on a shared VM), and the windowed runs 2/2 and 1/1.
- The one failing step is `smoke_mirror_iso`: the kit accepts the `fallback:no_slot` outcome (the GOT core of `WDB_TEST_ISOLATE=got` is a stub, `WP12_GOT_CORE.md`), but the step still fails: its `icd_bringup` check under `WDB_TEST_ISOLATE=got` printed `ICD_BRINGUP FAIL WDB_GPU_A matches no physical device vk=0` and then `FAIL: icd_bringup (iso) printed no result line (exit 1)`, while the same `icd_bringup` without isolation matched `0000:03:00.0` and passed. The cause is not yet known. It is an open failure, not expected behaviour; it is outside the documentation lane and has been flagged for root cause. B stays `record_only`. (Later the same day the
  "2026-11-17, WP12 GOT core" entry below gave the cause: the iso runs' `WDB_ENABLE=1` loaded the layer into `icd_bringup`,
  `VK_EXT_pci_bus_info` was then not visible and `WDB_GPU_A` matched no device. The kit now runs that check with
  `WDB_DISABLE=1` and without the layer environment, the GOT core is no longer a stub, and `no_slot` is no longer accepted.
  Neither change has run on RADV yet.)
- vkcube under mirror: `b_state=healthy`, `a_submits=601`, `b_submits=1201`. The chaos report sees the iGPU as the only other
  device (`MIRROR_CHAOS`, report only; B does not execute).

**Stage 2 (AFR, two devices on the one card).** Every step `ok` (`WDB_TEST_SAME_DEVICE=1 WDB_TEST_B_EXEC=full`, `topology=SameShared
b_exec=full`, `afr=on reason=-` throughout, no `MIRROR_B_DEGRADED`):

| Step | Pattern, exec | Frames | On B | Handovers (failed) | Verify ok / mismatch | Handover p50 / p99 us |
|---|---|---|---|---|---|---|
| `smoke_afr_both` | `ab`, both | 360 | 180 | 180 (0) | 180 / 0 | 128 / 749 |
| `smoke_afr_owner_ab` | `ab`, owner | 360 | 180 | 180 (0) | off | 128 / 914 |
| `smoke_afr_owner_b` | `b`, owner | 360 | 360 | 360 (0) | off | 128 / 1037 |
| `smoke_afr_owner_a` | `a`, owner | 360 | 0 | 0 (0) | off | 0 / 0 |
| `smoke_afr_present_both` | `ab`, both | 240 | 120 | 120 (0) | 120 / 0 | 256 / 964 |
| `smoke_afr_present_owner` | `ab`, owner | 240 | 120 | 120 (0) | off | 256 / 936 |
| `vkcube_afr` | `ab`, owner | 600 | 300 | 300 (0) | off | 256 / 1024 |

So on a real driver: frames alternated as the pattern said; every frame rendered on B was handed over and reached A's
swapchain image and the present; and in the runs with verification (`exec=both`) every such frame was bit-identical to A's own
rendering of it (300 of 300 over the two verified steps, 180 and 120). With `exec=owner` the non-owner really skipped the work
(`a_cbs_skipped=60`, `b_cbs_skipped=60` for pattern `ab` in `smoke_afr_owner_ab`; 300 and 300 in `vkcube_afr`); there the
check is the handover counts, not a pixel comparison. `vkcheck` reported `AFR_INIT state=on reason=none`.

**Known limit found in the same runs.** The `wdb_smoke` windowed scenarios created their swapchain at **2560x2** (`swapchain:
2560x2 format=44 images=4 surface=xcb`; the `HUD_SWAPCHAIN` line of Stage 1 shows the same extent), so their handover times are
for about 20 KB of image per frame. `vkcube_afr` ran at 500x500 in a 10-bit format (`AFR_SWAPCHAIN ... extent=500x500
staging_bytes=1000000`, so 1 MB per frame): p50 256 us, p99 1024 us, `copy_us_avg=48`, `wait_us_avg=124`. That is the one
non-trivial data point. The cost at 2560x1440 (about 14.7 MB at 8 bits) and at 4K is **not yet measured**.
The test window size is a defect of the test scenarios, not of the layer (that file belongs to the Stage 2b work).

**Not exercised by these runs.** Two physical cards; any game (Darktide uses buffer device addresses, so on one card it runs
`b_exec=record_only` and AFR is off for it: `AFR_OFF reason=record_only`); a speed-up (two devices on one GPU cannot give one);
the kernel log (`dmesg` was not permitted on that machine, so the `kernel` step counted zero lines and proves nothing);
pacing; temporal effects. The MangoHud abort noted above applies to the kits' own programs only.

### 2026-11-17, WP12 GOT core

The owner asked for the two functions left in `isolate.cpp`, so that a game using buffer device addresses (every vkd3d-proton
title, Darktide first) can run with B executing on one card before the second card arrives, instead of `b_exec=record_only`
and `AFR_OFF reason=record_only`.

- `scan_got` follows `WP12_GOT_CORE.md` section 2: the object's `dl_iterate_phdr` entry is found by its `PT_DYNAMIC` address
  (`l_ld`), then by name, never by load bias; `.rela.plt` then `.rela.dyn` are walked for `R_{X86_64,AARCH64}_{JUMP_SLOT,
  GLOB_DAT}` (other architectures: `ok=false`, `no_slot`); slots are de-duplicated by address; `d_ptr` values go through the
  `< l_addr` guard (glibc relocates `DT_SYMTAB` but not `DT_VERNEED`); the `.plt`/`.plt.sec` range comes from the file's
  section headers, else the one executable segment (`GotScan::detail` says which). `relro` means the part of `PT_GNU_RELRO`
  the loader made read-only, i.e. with both ends rounded down to a page, as `_dl_protect_relro` does.
- `got_store` refuses an unaligned or unmapped slot before writing, reads the page protection from `/proc/self/maps`, adds
  `PROT_WRITE` only when it is missing, does one `__atomic_store_n` release store, and puts back the protection it read. A
  failed final `mprotect` keeps the store and is reported (`*err`), which the window now logs as a WARN.
- New line `MIRROR_ISOLATE_SCAN` (INFO, `MIRROR_LOG_FORMAT.md`): where the slots are, what they held, the `.plt` source.
- Tests (`test_got.cpp`, run in Docker on Debian trixie arm64 natively and x86_64 under emulation): every relocation shape
  (lazy without RELRO, lazy in an object with RELRO, `-z now -z relro`, `-fno-plt` GLOB_DAT), an unbound lazy slot patched,
  restored to its stub and still binding, two slots, a versioned import, page protection put back, a thread calling through
  the slot while it is patched and restored 2000 times, 200 windows with a concurrent unrouted caller, a two-slot fake driver
  (writable JUMP_SLOT plus read-only GLOB_DAT), an Arch-like object (`-fno-plt -z now -z relro -z pack-relative-relocs`),
  patched copies of a test DSO for `DT_RELASZ` spanning `.rela.plt`, no section headers and a slot in RELRO's last partial
  page, and, in a forked child where seccomp denies `mprotect`, an install that fails (rollback, `reason=mprotect`) and a
  restore that fails (`reason=restore`, the slot stays on the hook, calls reach the original). The failure-injection cases
  run only on arm64 (seccomp is not applied under the x86_64 emulator), so on x86_64 those two paths are unexercised until
  the tests run on a real x86_64 Linux host. The concurrency tests show callers keep reaching a valid target; they cannot
  tell an atomic store from a plain aligned one, so the store's atomicity rests on `__atomic_store_n` in the code. Wrong
  implementations were checked to fail these tests: a fixed `PROT_READ` restore, no restore of the protection, an
  unrelocated `DT_VERNEED`, an unrounded RELRO end, no de-duplication by address.
- Kit (`run_stage1.sh`, `smoke_mirror_iso`): `no_slot` is no longer an accepted fallback (every fallback FAILs, with its
  detail); the activity counts (`b_submits`, `VERIFY_OK`, `shadow_allocs`, `diff_bytes`) are judged over the whole run, not per
  layer log (wdb_smoke's parent process creates a device and submits nothing, and some scenarios allocate no host memory, so
  the per-log check would have failed a fully isolated run), and are reported as a separate activity verdict next to the
  isolation verdict, since no RADV run has yet shown them non-zero; the final `b_exec=full` is now checked per log; the iso
  `icd_bringup` runs with `WDB_DISABLE=1` and without the layer environment the iso runs exported (on the first RADV run `WDB_ENABLE=1` loaded the layer
  into `icd_bringup`, `VK_EXT_pci_bus_info` was then not visible and `WDB_GPU_A` matched no device; its layer log also landed
  in `smoke-iso/`).
- Unproven until the one-card RADV run: that RADV's `libvulkan_radeon.so` has the slot where the scan looks (expected on the
  Arch machine: one `amdgpu_device_initialize:GLOB_DAT:relro`, unversioned, since Arch builds `-fno-plt -z now -z relro`; a
  PLT build gives `JUMP_SLOT:relro`; either is correct), that the shadow path engages under `WDB_TEST_MEM=no_shared`
  (`verify_ok>0`, `shadow_allocs>0`; never yet seen on RADV), that exactly one routed call happens
  inside B's `vkCreateDevice` (Mesa's lazy `radv_create_drm_device_locked` must not run inside it, else `multi_call`), that
  B's fd is proven distinct by drm-client-id, and that B replays A's capture address. Nothing here ran against RADV or a real
  libdrm.

## Stage 1 architecture

All of this is planned unless marked otherwise; `src/layer/` currently holds `dispatch.h`, `entry.cpp`, `guard.h`,
`hide.{h,cpp}`, `mode.h`, `recon.{h,cpp}`, `state.{h,cpp}` (recon and hide exist today). `codegen/` currently holds
`gen.py`, `registry.py`, `ext_policy.txt`; `mirror.py`, `mirror_allow.txt` and `mirror_overrides.txt` do not exist yet.

### Modules

- `hide`: extension and feature hiding (exists, `src/layer/hide.cpp`).
- `mirror/runtime.h`: the `Wrapped`/`Arena` contract (planned).
- `icd`, `topology`, `mirror`, `instance`, `device`, `objects`, `cmdbuf`, `memory`, `syncstate`, `sync`, `verify`
  (planned).
- Generated `mirror_*` files from `codegen/mirror.py`, driven by `mirror_allow.txt` and `mirror_overrides.txt` (planned;
  WP2 in progress).

### Command classes

| Class | Behaviour |
|---|---|
| create | A then B; mask = AND |
| destroy | B then A |
| `vkCmd*` | A then B, with scope suppression |
| query | A only |
| action | both; worst result wins |

Hand-written set: about 95 entry points (instance/physical device, device/queues, command buffers, submit/sync,
swapchain, memory, binding, BDA, requirements, descriptors/templates, debug/private data, external fds, device fault).

### Topology

`TwoCard | SameIso | SameShared`, with capabilities `bda_replay_b`, `vm_isolated`, `host_rung`, `b_exec`. Topology is
the only branch point between same-device and two-card behaviour. `host_rung` is `dmabuf | hostptr | shadow | direct_a`;
`direct_a` follows from `b_exec=record_only` (see "2026-10-21, WP9"). Related knobs: `WDB_TEST_SAME_DEVICE`,
`WDB_TEST_ISOLATE` (`none | got | dlmopen`; `got` is WP12, invariant 21), `WDB_TEST_B_EXEC` (`auto | full | record_only`),
`WDB_GPU_A`, `WDB_GPU_B`, `WDB_TEST_CHAOS` (adds `caps.hetero`; see "Chaos mode").

**Forced unwind (2026-11-18, defect 2 of the first Proton runs on NVIDIA).** At process exit Wine ends every Wine thread
with `pthread_exit` (ntdll `quit_handler` / `abort_thread`), a forced unwind; DXVK's queue thread was blocked in
`hw_vkWaitSemaphores -> guard_ret -> bounded_wait -> the driver's poll()`, and the forced unwind met `guard_ret`'s `noexcept`
(and its `catch (...)`): `std::terminate`, abort, core dump. Now the guards rethrow `abi::__forced_unwind` and are not `noexcept`;
unit test `test_forced_unwind.cpp` cancels / `pthread_exit`s a thread blocked in a fake driver wait inside each guard, while it
holds a mutex, and requires a clean thread end and a free mutex. Two more conditions, found on the real machine (Proton 9.0, a `d3d11_tri`
that exits with DXVK's threads alive): (1) the layer links libgcc statically, and its private `_Unwind_SetGR` aborts on the
system libgcc_s context of a forced unwind until the layer's own unwinder has run once: `prime_unwinder()` (one throw/catch at
`init_once`) initialises it; (2) a libc function glibc declares `noexcept` (`__THROW`: `ioctl`, `pthread_mutex_lock`, ...) leaves
no call-site entry in a caller with cleanups, so a signal-driven unwind from inside it terminates: the dirty tracker's ioctls
(`PAGEMAP_SCAN` on every submit) go through `unwindable_ioctl` (a pointer the compiler cannot see through). The blocking lock of
the layer's mutexes an application thread can wait for across or next to a driver call goes through `wdb::UMutex` /
`wdb::UTimedMutex` (`src/layer/umutex.h`: `pthread_mutex_lock` / `pthread_mutex_clocklock` through a volatile pointer to a
function type that is not `noexcept`, so the caller keeps a call-site entry): B's queue stripes (`bq_mutex`), the A-queue
mutexes (`QueueEntry::aq`, `MDev::aq_store`, `AqGuard` / `AqGuardAll`, the present thread's `lock_aq`), `md.qmu`,
`replay_mutex`, the HUD's `HudDev::mu`, and (ruling 47) the layer's registries (`entry.cpp` `Registry::mu`, the recon
registries in `src/layer/state.h`). The other `std::mutex`es (the dependency tracker, P6's transfer pool lock
`afr_depsync.cpp` `pool_mu`, the audit's `g_mu`, the dirty tracker's pass lock, mutexes paired with a
`std::condition_variable`) are not converted; under ruling 47 a thread is not ended inside a layer call, so they need not be. The conversions alone did not hold on RADV (2026-11-18, the tester's RX 9070 XT: `thread_exit`
aborted 6 of 6 runs with `WDB_TEST_ISOLATE=got`, 2 of 6 without; under the kit, kit 9fdc25d, 8 of 12 runs of
`smoke_mirror_iso`): the signal landed on non-call instructions of frames with
cleanups (`submit_impl` after a counter update, `bq_lock`'s prologue) or in a libc lock. Ruling 47 (addendum 4) therefore
stops making layer instructions unwindable and DEFERS the thread-ending signal instead; see "Deferred thread exit" below. Locks the layer holds across a blocking driver call, and what a
forced unwind leaves behind: B's queue stripes (`bq_mutex`, `unique_lock<timed_mutex>`: submits, `b_idle`, the idle probe, the
present lane), the A-queue mutexes (`AqGuard` / `AqGuardAll` around A's submits, `vkQueueWaitIdle`, `vkDeviceWaitIdle` and
present in afr mode), `md.qmu` (`lock_guard`, never across a driver call), `replay_mutex` (`unique_lock` around the paired
allocation), the HUD's `HudDev::mu` (`lock_guard`, around `vkWaitForFences` at swapchain destroy) and the present thread's
`PresentLocks` (destructor): all RAII, all released by the unwind. The AFR present thread's own-queue copy-in (`afr_present_thread.cpp`) holds `paq` in a `PresentLocks` too (it was locked
and unlocked by hand); that thread is the layer's own (created with `pthread_create`, not a Wine thread), which Wine's exit
does not `pthread_exit` and nothing cancels. State that is not a
lock (counters, a half-submitted idle probe, `BWatch` slots are RAII) may be left mid-update by a thread ended during play.
The driver's own locks are outside the layer's reach: `wdb_smoke thread_exit` (case 3 ends threads at arbitrary points inside
`vkQueueSubmit` / `vkQueueWaitIdle`) hangs at `exit()` on the RTX 5080 (driver 615.78.08) in 10 of 15 runs WITHOUT the layer,
3 of 15 under mirror and about 1 in 4 under afr (join, 2026-11-18): the main thread waits in `pthread_rwlock_wrlock` inside
`libnvidia-eglcore` from `libEGL_nvidia`'s exit handler, for a driver lock an ended thread held. No abort, no core, no
`terminate`: the layer's part holds. On NVIDIA the scenario's exit step is therefore not a verdict on the layer; on lavapipe
(benches 5.1 / 5.2 and the afr exec=both step) it is.

**Deferred thread exit (ruling 47, addendum 4, 2026-11-18; `src/common/sigdefer.h`, `sigdefer.cpp`).** Wine ends its threads
with SIGQUIT (`dlls/ntdll/unix/signal_x86_64.c`: `quit_handler -> abort_thread -> pthread_exit`, installed at start-up with
`SA_SIGINFO | SA_RESTART | SA_ONSTACK`, mask `server_block_set`; read in Valve's `proton_9.0` and `experimental_10.0`
branches). The layer:
(1) Every entry point it hands out is a trampoline, `wdb::sig::Entry<&fn>::call` (`WDB_ENTRY(fn)`): the generated tables
(`mirror_table.cpp`, `recon_cmds.cpp`: `codegen/mirror.py` / `gen.py` emit it), the recon intercept table (`WDB_ICPT`), the
HUD's intercepts, `wdb_Get*ProcAddr`'s own results and the negotiate struct. Nothing else is handed to the loader or the
application (`grep reinterpret_cast<PFN_vkVoidFunction>` in `src/`: only internal uses remain). The trampoline increments a
per-thread depth before the layer's function and decrements it after. The per-thread state is a slot of a static pool
(4096 slots, claimed at a thread's first layer call, released by a pthread key destructor at thread exit; no allocation)
reached through `pthread_getspecific`, NOT ELF TLS: the layer's TLS block is about 7 KiB, too large for glibc's static TLS
surplus, so an initial-exec variable makes `dlopen` of the layer fail ("cannot allocate memory in static TLS block", seen
on the test machine), and general-dynamic TLS goes through `__tls_get_addr`, which may allocate in a signal handler. The
key exists only once the wrapper is installed; until then (and in a process with no SIGQUIT handler) the trampolines track
nothing. Cost: see "2026-11-18, ruling 47 on the RX 9070 XT". It has no cleanups, so it carries
no LSDA (its FDE uses the `zR` CIE): a forced unwind passes any of its instructions, and the layer's function is called
through a laundered pointer so it is never inlined into it. (2) At initialisation (active processes) the layer reads
SIGQUIT's disposition; if a handler is installed it installs its wrapper in its place with the application's flags and
mask (alternate stack included) and chains to the original. While the depth is non-zero the wrapper records `pending` and
returns without running the application's handler; when the outermost trampoline brings the depth back to 0 it re-raises
SIGQUIT for the thread (`tgkill`), so the application's handler (`pthread_exit`) runs outside every layer frame. The wrapper
is async-signal-safe (`pthread_getspecific`, which never claims a slot there, no locks, no allocation, errno kept); on a thread whose `%fs` is not glibc's (a WoW64
thread interrupted in 32-bit code, `%fs` selector non-zero) it touches no TLS and chains at once. While the application's
handler runs (`exiting`) nothing is deferred or re-raised, so the unwind it starts and any second SIGQUIT pass straight
through. (3) Blocking driver calls the layer makes on an application thread stay interruptible: `sig::blocking(fn, args...)`
sets the depth to 0 around exactly the driver call (re-raising a pending signal first) and restores it after; it has no
cleanups either, and its callers reach it through a call that keeps a call-site entry (ruling 33's path). Wrapped: mirror
`vkWaitForFences` (A and B slices), `vkWaitSemaphores(KHR)` (A and B), `vkQueueWaitIdle`, `vkDeviceWaitIdle`,
`vkAcquireNextImage(2)KHR`, `vkQueuePresentKHR` (A's present call); recon's forwarding hooks for the same seven commands;
the HUD's `vkQueuePresentKHR`. Layer-internal waits (B fences in submits, the AFR handover, P6's transfer wait, teardown)
are NOT windows: a thread ended there finishes the layer call first (bounded by `WDB_WAIT_LIMIT_MS`) and ends on leaving it.
The layer's own threads block every signal (`BlockAllSignals`), so they never take SIGQUIT. Installing the wrapper pins the layer in memory (`dlopen(RTLD_NOLOAD | RTLD_NODELETE)` on itself): the loader dlcloses
the layer at the last `vkDestroyInstance`, and the wrapper and the key destructor must stay mapped (a failed pin installs
nothing: `result=refused_pin`). (4) Robustness of the chain:
a dlopen'ed layer cannot interpose `sigaction` for an application that already bound it, so the layer re-reads the
disposition at the slow paths (`vkCreateDevice`, `vkCreateSwapchainKHR`) and wraps a handler installed since (one
`SIG_DEFER result=rewrapped` line). An application that replaces its handler during play, between those points, runs
undeferred until the next device or swapchain creation (the state before ruling 47, nothing worse). `SIG_DFL` / `SIG_IGN`:
nothing is installed (no handler, nothing to defer). `SA_RESETHAND`: refused (`result=refused_resethand`), since the kernel
would reset the disposition at the deferred delivery. Other signals are untouched. `WDB_TEST_DEFER_SIGNAL=off` installs
nothing (comparison runs). Unit tests: `tests/unit/test_sigdefer.cpp` (the decisions, a real SIGQUIT raised inside a
trampoline and inside `blocking()`, 200 threads ended by `pthread_exit` from the handler at the re-raise, re-wrapping a
replaced handler, `SIG_DFL` left alone). Scenario `wdb_smoke thread_exit` installs its handler as Wine does, before the
layer loads, puts every thread on an alternate stack, and adds case 3: rounds of threads ended after a random delay
(queue threads, an object/fence-wait thread, and with `--windowed` a presenting thread). Results: see "2026-11-18, ruling 47
on the RX 9070 XT" below.

**2026-11-18, ruling 47 on the RX 9070 XT** (the tester's machine: one RX 9070 XT on RADV, Mesa 26.2.4; `wdb_smoke
--scenario thread_exit`, case 3 at 32 random rounds, every 5th run `--windowed` (the presenter thread), `WDB_TEST_SAME_DEVICE=1`,
mirror with `WDB_VERIFY=1`, afr with `WDB_AFR_EXEC=both WDB_TEST_B_EXEC=full`, isolation = `WDB_TEST_ISOLATE=got
WDB_TEST_MEM=no_shared`). Before (`WDB_TEST_DEFER_SIGNAL=off`): mirror 4 of 6 runs aborted with isolation, 1 of 6 without;
afr 3 of 4 with and 3 of 4 without (11 of 20 runs: SIGABRT, `std::terminate` in the forced unwind, one core each). After (`on`, the default):
mirror 50 of 50 with isolation and 50 of 50 without, afr 50 of 50 and 50 of 50: 200 runs, 19,200 threads ended, zero
aborts, zero cores (`coredumpctl list` over the whole after-campaign); every run's layer log says `SIG_DEFER result=installed
where=init`. Direct3D through Proton with isolation, the programs that exit with the translation layer's threads alive
(`run_translate_hw.sh` rows `leak` (mirror) and `leak_afr` (afr exec=both), `d3d11` and `d3d12_tri`, Proton 9.0, 10.0 and
Experimental), twice: 24 of 24 runs exit status 0, result=pass, no core; the layer found Wine's handler
(`prev_flags=0x1c000004`: `SA_SIGINFO | SA_ONSTACK | SA_RESTART | SA_RESTORER`) and wrapped it at init in every run, with
`MIRROR_ISOLATE result=ok`, `topology=SameIso`. Cost per entry point (x86_64, GCC, RelWithDebInfo; disassembly of
`Entry<&mirror_vkCmdDraw>::call`): about 25 instructions in the trampoline (the `g_ready` test, the
`pthread_getspecific` call (a handful more inside glibc), the increment, the call, the store and the pending test in
`leave`), no lock, no allocation after a thread's first call; all 798 trampolines, the `blocking` instances, `claim` and
`reraise_pending` use the LSDA-less CIE (`zR`). On lavapipe (benches 5.1 / 5.2 and the afr exec=both step) the scenario
found a driver property: lavapipe ends a thread killed inside `vkQueueWaitIdle` (a `pthread_cond_wait`) holding its device
mutex (glibc's cancellation cleanup re-takes the mutex; lavapipe has no cleanup to release it), so the next thread that
calls `vkGetFenceStatus` blocks forever. Without the layer (or with the knob off) that thread is ended in the lock by its
signal; with ruling 47 its signal is deferred inside the layer call, so it stays blocked until the process exits, which it
then does cleanly with `exit()` (as Wine's does). The scenario records such a thread (`stuck=1 stuck_where=...`, wait channel
and PC of the blocked thread) and goes to the exit step instead of failing. With that final scenario, 48 more runs on the
RX 9070 XT (12 per configuration, 64 rounds, every 4th windowed): 48 of 48 pass, no core; one windowed run (mirror, isolation)
had `stuck=1`: the presenter thread waited in glibc's malloc arena lock (`futex` on the arena's `malloc_state` mutex), which a
thread ended earlier by `pthread_exit` from the handler must have held (ending a thread from a signal handler can leave any
non-RAII lock taken, the driver's and libc's included; ruling 47 does not change that, it only keeps such a waiter inside the
layer call instead of ending it). The process still exited cleanly.

**Ruling 32 (addendum 3, 2026-11-18): never ask a driver for an occupied address.** When A and B are the same physical
device and A's driver is NVIDIA's proprietary one (`driverID`), the BDA replay probe is not run: the verdict is "shared VA
space" by driver rule (`vm_basis=driver_rule`, `replay=no/not_probed`). Evidence: the 2026-11-18 experiment on the RTX 5080
(driver 615.78.08): B's allocation at A's live capture address answers `VK_ERROR_OUT_OF_DEVICE_MEMORY` natively (with an
`NVRM ... VA Space alloc failed` kernel line each time) and segfaults inside libnvidia-glcore under Proton's Wine (12 of 12
Direct3D runs, three Proton versions, branch w3-hw-translate). Every other same-physical pair is probed as before (RADV answers
`VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS` cleanly). `WDB_TEST_REPLAY_PROBE=force|skip` overrides the rule for experiments.
Under the rule `bufferDeviceAddressCaptureReplay` is not enabled on A and B either (`MIRROR_DEVICE_CREATE bda_replay=0`): with it
on, vkd3d-proton (Proton Experimental) runs logged "VA Space alloc failed" lines (2 per process, about half the runs; 0 of 5
without it).
Completed (`src/layer/mirror/capture_replay.h`, pure decisions unit-tested in `test_topology.cpp` with the generated feature
table): (a) on a driver-rule pair (also under `WDB_TEST_REPLAY_PROBE=skip`) every `*CaptureReplay` feature the application
enables (every such member of `generated/feature_names`: bufferDeviceAddress, accelerationStructure, descriptorBuffer,
descriptorHeap, deviceGeneratedCompute, micromap, rayTracingPipelineShaderGroupHandle[Mixed]) is cleared in B's chain, A keeps
it (`MIRROR_DEVICE_CHAIN ... capture/replay feature(s) of the application cleared for device B`); (b) on every pair not shown
isolated (`vm_isolated != yes`, or the driver rule) an application capture address (`VkMemoryOpaqueCaptureAddressAllocateInfo`,
`VkBufferOpaqueCaptureAddressCreateInfo`, `VkBufferDeviceAddressCreateInfoEXT`) and the capture-replay allocate / create flags
are stripped from B's copy (`hw_vkAllocateMemory` -> `alloc_paired`, `hw_vkCreateBuffer`); B is record-only for such an
application by `decide_b_exec` (SameShared + app BDA => RecordOnly; the driver-rule verdict is SameShared). Acceleration
structures cannot carry a capture address to B: `VK_KHR_acceleration_structure` (and ray tracing, micromaps, descriptor
buffers, device-generated commands) is HIDE in mirror mode (`codegen/ext_policy.txt`), and `copy_chain` drops hidden
structures from B's chains. (c) When the stripped copy cannot be made (a node of unknown size) B is not asked: the object is
A-only and `b_exec` goes record_only (`MIRROR_MEM ... not created on B (A-only)`). (e) The layer's own replay on B
(`vm_isolated=yes` only) that is refused is retried without the address: success = the address was the problem (record_only,
`MIRROR_ASSERT BDA replay refused`), failure = a genuine out-of-memory on B (`MIRROR_MEM B out of memory for a replayed
allocation`), reported as such, `b_exec` unchanged (`judge_replay`). Not covered: the probe's own verdict "shared" on a pair
outside the driver rule comes after device creation, so there B keeps the application's capture/replay features (the
per-object strip still applies); image / descriptor capture data (`VkOpaqueCaptureDescriptorDataCreateInfoEXT`) is behind the
hidden descriptor-buffer extension.

Software coverage of the address pairing (2026-11-18): the two-device test ICD's address mode (`WDBTWIN_ADDR=1`,
`tests/twin_icd/twin_icd.c`) gives each twin device addresses of its own (not lavapipe's host pointers) and honours capture /
replay, so the layer picks TwoCard with separate address spaces and runs `alloc_paired`'s replay branch, `replay_chain`, the
per-allocation refusal (`WDBTWIN_REPLAY_REFUSE_NTH`, `WDBTWIN_REPLAY_REFUSE_TYPES`) and buffers on replayed memory in Docker:
`test-mirror-lavapipe.sh --twin` T.9-T.12 and `test-afr-lavapipe.sh --twin` 11.4, with the `MIRROR_STATS bda_replay_paired /
_refused / _oom` counters (`tally_replay`). Lavapipe's shaders dereference raw host pointers, so the twin translates its addresses in
push constants only (wdb_smoke bda runs with `WDB_SMOKE_BDA_PUSH_ONLY=1`; an address stored in memory is not translated). The
refusal test found that (e)'s retry still carried A's address (it was built from B's chain after the address had been added
to it), so on a refusal the retry was refused too and the application's allocation failed: fixed, the retry is built from B's
chain as it was before.

### Recon overlay

`WDB_RECON=1` with mirror: recon logging runs through the `fwd` pointer to the mirror front table. Today `fwd` points at
the layer's own table in recon mode (`src/layer/entry.cpp`).

## Chaos mode (test-only; C0 and C1 done 2026-10-23; chaos exec stages 1, 2 and 3 done 2026-11-18)

**Chaos exec (2026-11-18): C2-C10 are replaced by `docs/CHAOS_EXEC.md`** (the lead's brief H1-H13 turned into a specification, corrected
after a critique). Stage 1 is implemented: B may be on another ICD (`WDB_GPU_B`), a hetero B is created and **executes** through a
memory-type map and a queue-family map, the application sees the intersection of both devices (extensions, features, properties and
limits merged by generated tables, formats), requirements are merged, every B failure degrades B (never reaches the application), and
B's allocations are capped (`WDB_TEST_CHAOS_B_MAX_MB`). An application that enables bufferDeviceAddress gets a record-only B unless the
pair replays addresses (same driver; ruling 42's test knob `WDB_TEST_XREPLAY=probe` tries a cross-driver pair with RADV as B once:
on the owner's NVIDIA + RADV pair RADV refuses every NVIDIA address, `docs/CHAOS_EXEC.md` section 14). Stage 2 is implemented: the hostptr probe runs on the pair and the hostptr rung is used with B's
own import type; the dmabuf probe runs only on a same-driver pair (on the owner's NVIDIA + RADV pair B's CPU map of A's dma-buf raises
SIGBUS at every size), and on any two physical devices it checks B's import through B's GPU only (two amdgpu devices raise
SIGBUS on a CPU read there too: CHAOS_EXEC.md 3.7 item 6; ruling 48: the host rung on two devices is hostptr, never dmabuf); the imports count against B's budget; a LINEAR image whose layouts differ degrades B when bound to host-visible
memory; vkcube and the present scenarios run with B executing. Stage 3 is implemented: AFR runs on the pair when B executes (the
layer's own B work on B's queue families, B's proxy checked against B's format support, the B budget at the AFR sites, timestamps
answered by A, `WDB_AFR_VERIFY` with a tolerance: `WDB_AFR_VERIFY_TOL`, 2 on a chaos pair), with a kit (`scripts/run_chaos.sh`,
TWOCARD_RUNBOOK.md section 7); exec=both with verification and exec=owner up to a 2560x1440 handover pass on the owner's NVIDIA + RADV
pair (CHAOS_EXEC.md section 13). The text below is the C0/C1
record; where it says B does not execute or the instance ends with `chaos_report_only`, chaos exec supersedes it.

`WDB_TEST_CHAOS=1` (boolean, off by default) makes a physical device that is **not identical to A** device B, so the mirror can
be tested against different hardware before the second card arrives. The owner's rig: RX 9070 XT (`0x7550`) as A, the Ryzen 9800X3D's
Raphael iGPU (`0x164e`, RDNA2, UMA) as B. Outside chaos nothing changes (byte-identical behaviour; the gates below are not entered).

Work packages: **C0** knob, selection and guard; **C1** the diff report. Both change no behaviour of the mirror. **C2-C10**
(B-failure degrade, memory-type map, queue map, feature intersection, execution on B, ...) do not exist yet; chaos work packages
that need them are marked "future". Until the maps exist **B does not execute and is not even created**: see "Safety".

Selection (`select_b_chaos`, `chaos_a_allowed`, `resolve_chaos` in `icd.cpp`, all pure and unit-tested):

- B is `WDB_GPU_B` (a BDF) when set; otherwise the only physical device on A's ICD that is not A. None: `MIRROR_FALLBACK
  reason=chaos_no_b`; two or more without `WDB_GPU_B`: `chaos_ambiguous_b`, the candidates listed in `detail`.
- A must be `VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU` or named by `WDB_GPU_A`; otherwise `chaos_a_integrated`. (This is checked after B
  is chosen, so one-device systems such as lavapipe, whose type is `CPU`, report `chaos_no_b`.)
- `WDB_TEST_SAME_DEVICE=1` with chaos: `chaos_conflict`. `WDB_TEST_ISOLATE=got` with chaos: one WARN
  (`MIRROR_CHAOS_ISOLATE_IGNORED`, once per process); isolation is ignored because A and B are two cards (`TwoCardNoop`).
- The identity gate is evidence, not refusal: `compare_identity` mismatches no longer return `identity_mismatch`. `bring_up_icd`
  keeps the pair, sets `IcdBringup::hetero = true` and keeps the diff in `IcdBringup::match`; it logs `MIRROR_CHAOS`. A pair that
  compares equal under chaos is an ordinary mirror pair (`hetero=false`, `policy=mirror`).

`caps.hetero` follows the WP12 pattern: `decide_report` copies `ProbeInput::hetero` (from the bring-up evidence) into
`Capabilities::hetero`, and downstream code reads **caps, never the knob**. A hetero B forces `b_exec=record_only` with reason
`chaos_unmapped` (after `finalise_iso`, and over `WDB_TEST_B_EXEC=full`), and `probe_topology` skips all four probes.
`MIRROR_TOPOLOGY` carries `hetero=<0|1>`.

### Safety: what B would be asked to do under `record_only`, and why B stops at the report

`record_only` is not "B does nothing": B gets every object (buffers, images, pipelines, descriptor sets, command pools), its memory
(`alloc_paired`), recorded command buffers and sync-only submits, all with **A's indices** (memory type, queue family) and with
A's enabled extensions, features and queue create infos. Each of these is unsafe on a different card:

| B-side call | Why it is unsafe on a hetero B | C0 handling |
|---|---|---|
| `vkCreateDevice` with A's create info (`prepare_device_create`, `icd_create_device`) | A's extensions / features B lacks, queue families out of range or without the capabilities | not made: the instance ends first (`chaos_report_only`); `on_device_created` also refuses a hetero B (`chaos_report_only`) as defence in depth |
| `register_queue` -> `icd_get_queue(B, family, index)` | a family B did not create | not reached (no B device) |
| replay probe (`topology.cpp` `probe_replay`): B `AllocateMemory` with A's `memoryTypeIndex` | index out of range / wrong heap on B | `probe_topology` skips all four probes under `hetero` |
| `alloc_paired` / `mem_device_created` (memory.cpp): B `AllocateMemory(a.memoryTypeIndex)` | as above | not reached (no B device) |
| `create_wrapped` for buffers / images / pools / pipelines on B | queue family indices, format and feature support differ | not reached: `b_usable()` is false without a B device and `create_wrapped` masks B out; in practice there is no mirror state at all (`inst.mirror == nullptr`, the layer is a pass-through on A) |
| command recording and submits on B | B queues from A's family indices | not reached |

Making `record_only` safe needs the memory-type map, the queue map and the feature intersection (C2-C6): the exact work the
chaos packages are for. Therefore, per the C0 rule "if record_only cannot be made safe without those, end after the C1 report":
after `CHAOS_DIFF_SUMMARY`, `on_instance_created` tears B's private instance down and returns the ordinary non-strict fallback
`MIRROR_FALLBACK action=pass_through reason=chaos_report_only`: **the application runs on A alone**, exactly as in pass-through;
under `WDB_MIRROR_STRICT=1` instance creation fails like any other fallback. `decide_report`'s `caps.hetero` / `chaos_unmapped`
logic is in place and unit-tested for the day the instance gate is lifted. B-side instance-level calls that do happen are the
queries of the report (physical-device queries on B's private instance, which exists because bring-up created it): no device is
created and no memory allocated.

### C1: the diff report

Once both physical devices are known, `chaos_report` (`chaos.cpp`) queries each side through its instance-level
`GetInstanceProcAddr` and logs, once, `CHAOS_DIFF kind=<k> name=<item> a=<A> b=<B>` per difference, then `CHAOS_DIFF_SUMMARY`:
device extensions on A missing on B; every feature struct of `gen::kFeatureStructs` (A=1, B=0), each chained alone into
`vkGetPhysicalDeviceFeatures2`; queue families; memory types and heaps; the `compare_identity` limits plus subgroup properties;
format features (core range plus the common extension formats; A has, B lacks, per tiling); and `bufferDeviceAddressCaptureReplay`
on each side. Formats are in `docs/MIRROR_LOG_FORMAT.md`. The queries are physical-device calls only; a feature struct or
format the device cannot know (its API version or extension is missing) is not asked about, see below.
The `CHAOS_DIFF` block runs **once per process** (a process-wide atomic claimed in `bring_up_icd`, like the isolation WARN): a game creates
several layer instances, and each later one logs only `MIRROR_CHAOS ... report=already_logged`. Queries are gated on what the device supports
(`FeatureStructInfo::requires_`, generated by `codegen/gen.py`; extension formats by version or extension): a struct or format one side cannot be asked
about is logged as `n/a` instead of being chained blindly, and promoted features are counted once in the summary (`docs/MIRROR_LOG_FORMAT.md`).
Log cap: `MIRROR_CHAOS` and all `CHAOS_DIFF*` lines are **exempt** from `WDB_LOG_MAX_MB`. Worst case about 2300 lines (roughly 450 KiB) per process, written
at start-up; a real first run is several hundred. A dedicated cap was rejected as more machinery for a bounded, once-only block.

**Identical pair under chaos.** If `compare_identity` finds A and B equal (`hetero=0`), chaos still logs the report and then runs the **normal mirror path**
(`policy=mirror`): "B never executes" applies only to `hetero=1`. `MIRROR_TOPOLOGY` carries `hetero=0` in every run, chaos or not (an additive change).

**Testing the hetero path.** The decision at the end of bring-up (report, B teardown, `chaos_report_only`) is `chaos_after_bring_up` with injected hooks and is
unit-tested together with the diff functions on two synthetic snapshots (9070 XT against Raphael). Follow-up (not done): a mock two-device ICD, so the
full `vkCreateInstance` path with a hetero pair runs in CI without the owner's hardware.

### Owner decisions (2026-10-23)

1. **Features are intersected on A in chaos only** (future C6): under chaos A's `vkGetPhysicalDeviceFeatures2` answers with the
   features both devices have, so the application cannot enable what B lacks. Without chaos A's features are unchanged.
2. **B failure degrades rather than reaching the app, in chaos only** (future C2): under chaos a B that fails (an unsupported
   format, a failed allocation on the iGPU, ...) is switched off like a D1 degrade instead of returning its error. Invariant 7
   (the worse result wins; partial success is undone) is **unchanged** everywhere else.
3. **The kit uses `WDB_GPU_A`**: with more than one AMD display device (the iGPU) every launch line the kits run or print carries
   `WDB_GPU_A=<bdf of the 9070 XT>`; the kit counts discrete GPUs only (parent bridge first, APU ID list second, VRAM size only as a fallback; never `boot_vga` for discrete-vs-integrated) and logs `igpu present: <bdf>`. Which discrete card is A without `WDB_GPU_A` (ruling 53, amending 38): the most connected display connectors, then `boot_vga`, then the lowest PCI address, the same order in the layer, meat3 and the kit (no VRAM size); the layer reads `<bdf>/drm/cardN/cardN-*/status` (`PciGpu::connectors`) and logs `MIRROR_GPU_SELECT how=connected_display|... connectors=`.
   `MIRROR_RUNBOOK.md` M1c is the owner's chaos report run.

## Invariants

1. Recon unchanged.
2. No next-layer pointer leaks in mirror.
3. Create A then B, destroy B then A, BDA paired under the mutex.
4. `Wrapped` magic is checked on every unwrap; null stays null; instance-level handles are never wrapped.
5. Dispatchable handles are A's.
6. A is the source of truth for queries, cache data, properties, requirements, addresses and fds; mismatches log
   `MIRROR_ASSERT`. Exception (Stage 2b P4, docs/AFR.md section 15): under AFR with results tracking, the results of queries
   and the readback bytes of work executed on B alone come from B.
7. The worse result wins; partial success is undone. Exception (chaos exec only, owner decision 2 of 2026-10-23, docs/CHAOS_EXEC.md
   3.8.1): under `caps.hetero` a B failure degrades B and A's result stands; the object is kept on A alone.
8. Waits are sliced (50 ms) and B's lag is bounded. An app wait that only waits on A is never capped: vkd3d-proton waits
   on timeline values that will be signalled much later (possibly by the CPU), with `UINT64_MAX` timeouts during idle
   periods, and capping them would falsely return `VK_ERROR_DEVICE_LOST`. Once A's side of the wait is satisfied, B gets
   at most `WDB_B_LAG_MS` more; on expiry D1 applies (`degrade`: B is disabled, `MIRROR_B_DEGRADED` is logged, A's result
   is returned; `lost`: `VK_ERROR_DEVICE_LOST`). `WDB_WAIT_LIMIT_MS` bounds only layer-internal waits (consume submits,
   internal fences, teardown). The budget is per value: for a timeline polled with `vkGetSemaphoreCounterValue`, the timer is
   on the value A had when B was first seen behind and ends when B reaches that value, not only when a poll finds B level with
   A (the stall lane, `dist/reports-2616904/twocard/stall/STALL.md`: a B that trails by milliseconds at every poll is healthy).
9. Internal B queue operations only happen inside the app call holding A's queue sync. Exception (Stage 2b, DECISIONS 12):
   the AFR transport self-test and `WDB_TEST_XFER_BENCH` submit on A and B inside `vkCreateDevice`, before the device is
   published and before any application thread can reach its queues (`xfer_select.cpp`).
10. No heap on hot paths once warm.
11. Topology is the only branch point.
12. B never writes shared host memory via transfers. The AFR transport's slots (`xfer.h`) are not shared host memory in
    this sense (DECISIONS 12): they are layer-owned, never wrapped, never visible to the application.
13. Binary semaphore pending rules.
14. Memory-type identity, except imported memory.
15. Ignored fields are never dereferenced.
16. `guarded()` exception firewall (`src/layer/guard.h`). Forced unwinds (2026-11-18) are not exceptions to swallow: `abi::__forced_unwind` (glibc `pthread_exit` /
    `pthread_cancel`) is rethrown before every catch-all (`WDB_RETHROW_FORCED_UNWIND`), and no function between an entry point
    and a driver call is `noexcept` (`guarded`, `guard_ret`, `guard_void`, the HUD present / swapchain hooks). See "Forced
    unwind" under Topology.
17. A host-side signal (`vkSetEvent`, `vkSignalSemaphore(KHR)`) flushes the dirty shadows of the device before it is forwarded
    (`mem_pre_host_signal`), exactly as a submit does.
18. Only upload-class memory (host visible, not HOST_CACHED, no refusing flag; `memory.h classify_mem`) is shadowed. Readback and
    refused memory is never shadowed or shared: A maps its real memory, B's copy is private and stale. Under a `direct_a` ceiling every
    type is mapped from A anyway, so a refusing type is not counted as refused (only noted at DEBUG). Without a dirty tracker
    (`dirty::acquire` failed) upload memory gets the same readback mechanics. Stage 2b P10 (AFR.md 16): while B executes work,
    the bytes A's transfer commands read from readback / refused memory are copied from A's mapping to B's at every submit.
19. All four copies start identical: `shadow_create` runs in `vkAllocateMemory` and sets A, B, the shadow and the twin to the same
    bytes before the application can map the memory or submit GPU work that writes it (zeros written to A and B, flushed when
    non-coherent; with `shadow_cached` A's snapshot copied to B). The real mappings stay until the allocation is freed; the first
    map only hands out the shadow. A GPU write between allocation and the first map breaks the upload contract (WP11b detects it).
    If the set-up fails at allocation, the retry at the first map snapshots A into shadow, twin and B instead of zeroing
    (`init=snapshot_fallback`). Coherence is per side (A's type, B's type of the same index): each non-coherent side is flushed.
    Write-back is byte-exact: only bytes that differ from the twin are written, and A, B and the twin receive one snapshot taken via
    the twin (shadow -> twin, then twin -> A and twin -> B). Twin-diff only sees bytes the CPU changed (see the coupling note under
    "Known blocker for Stage 2"), which is why invariant 18 keeps GPU-written memory out of shadows.
20. `vkInvalidateMappedMemoryRanges` on a shadow is a three-way merge under the region's `wb_mu` (`writeback.h merge_invalidate`):
    where the shadow differs from the twin (CPU writes not yet written back) the shadow byte is kept and the twin left as it is, so it
    is still written back; elsewhere one read of A goes to the twin and the shadow (A -> twin -> shadow), so those bytes are never
    written back. A shadow's tracker range lives exactly as long as the shadow (registered at allocation, removed at free, mapped or
    not), and the tracker refuses overlapping ranges. Lock order: `g_pass_mu` -> `wb_mu`; nothing writes a shadow while
    holding `g_pass_mu`, and the uffd handler takes neither lock.
20a. GPU writes into shadowed upload memory (ruling 60 U3, reworked for review finding F3 of round o, 2026-11-20;
    `src/layer/mirror/gpu_written_logic.h`, `memory.cpp shw_*` / `mem_gw_*`). A shadowed allocation counts as GPU-written only on
    evidence, and only for the bytes and the submit the evidence names. Evidence, collected while A's half of a command buffer is
    recorded: (a) a transfer into a buffer bound to it (copies, fills, updates, image-to-buffer copies, query result copies, buffer
    markers) with the command's exact bytes, one hull per command; an image, attachment or transform feedback destination bound to
    it with the resource's bound range; (b) a draw or dispatch whose bound pipeline's reflection marks a storage buffer or storage
    texel buffer binding writable (per pipeline, `storage_rw.h PipeRw`; a stage that could not be reflected counts as writing every
    binding) while a descriptor set holding upload-class storage descriptors is bound at that set index: the (set, pipeline) pair is
    listed, and its descriptors are resolved into byte ranges at submit (the descriptors the GPU uses, update-after-bind included);
    a binding the pipeline's shaders do not declare writable is never counted, whatever the set layout's union says; (c) a pipeline
    that stores through a device address: every shadowed upload buffer created with `SHADER_DEVICE_ADDRESS` (MemDev::bda_reach);
    (d) a push descriptor at a binding not proven read-only by the pipelines reflected so far. A descriptor write alone is no
    evidence. D3D12's rule (vkd3d-proton only, engine name "vkd3d"): a buffer created without `TRANSFER_DST` is an UPLOAD-heap
    buffer (vkd3d-proton strips the bit for that heap type and for no other) and is never GPU-written: its storage descriptors are
    not recorded and it is not in bda_reach (`d3d_upload_skips`). What the rule rests on (vkd3d-proton 3.1, `libs/vkd3d/resource.c
    vkd3d_create_buffer`, `memory.c`): every buffer it creates for an application heap gets TRANSFER_DST except UPLOAD-heap buffers;
    READBACK-heap buffers live in HOST_CACHED memory, which is never shadowed (readback rung), and are written by copies and by
    vkd3d-proton's own device-address shaders (query resolves, D24 copies), which the transfer and device-address evidence cover;
    GPU_UPLOAD and CUSTOM heaps keep TRANSFER_DST and count normally. Assumed, not handled: a CUSTOM heap with WRITE_COMBINE pages
    in L0 is suballocated from the same chunks as UPLOAD heaps (vkd3d_normalize_heap_type), so a buffer placed there would carry
    the UPLOAD chunk's usage without TRANSFER_DST and its unordered-access writes would not be merged; no game is known to do this. Per submit, before A's half goes out, the ranges become an entry
    of the device's tracker with the submit's queue serial, its fence and its semaphore operations. The entry is merged once,
    when a completion point the application can observe proves that submit done: its fence or a later fence of the same queue seen
    signalled (wait or status), a timeline value reached (wait or counter poll) that a signal of that submit or a later one on the
    queue did not exceed, the queue or the device idle, or a completed submit that waited for one of its semaphores. A fence the application resets or
    destroys counts as seen signalled (Vulkan allows either only once the fence's submit is done) and its record goes, so a later
    signal of the same fence that no recorded submit made (an acquire's) is never taken for that submit's completion. A submit A
    refuses (or the layer cannot build) is unrecorded entirely: its entry, its fence record, its signals; a binary signal its wait
    consumed is given back. Its fence stays unsignalled and may be reset at once, and a later signal of the same timeline value comes
    from another submit, so neither may complete the queue's earlier submits. A `vkQueueBindSparse` call (ruling 61) is recorded
    while an entry is pending, with its fence and semaphore operations, on a queue of its own (sparse binding is not ordered against
    the queue's command buffers or its other binds): its fence, or a timeline value it signals, completes the submits it waited
    for and nothing else of the queue; the queue's idle completes it; a failed call is unrecorded like a failed submit. A binary
    semaphore a present waits for, or an acquire signals, drops the signal the tracker remembers for it, so a later wait is never
    taken to depend on a submit whose signal something else consumed (found when join-l and w10-readback were merged,
    2026-11-20; `tests/unit/test_gpu_written.cpp`). Once A is lost (`VK_ERROR_DEVICE_LOST` from A) the
    tracker is emptied and nothing more is listed or merged. The ranges of a submit name allocation states found without `gwq_mu`;
    `shadow_teardown` marks the allocation gone and bumps a generation under `gwq_mu` before it removes the allocation from the
    pending entries, and a submit whose resolve saw the generation move resolves again (after four rounds, under `gwq_mu`), so an
    allocation freed on another thread never enters the tracker after it was purged. The merge is
    `shadow_invalidate` of the entry's ranges (three-way, compare-and-swap, under the region's `wb_mu` only; no lock is held across
    it otherwise, nothing is written to a shadow under `g_pass_mu`). A word the CPU keeps storing into while it is merged (64 failed
    swaps) is merged byte by byte, so every byte the CPU did not store takes A's value: each submit's ranges are merged only once.
    An allocation the application has never mapped is not merged at completion points (nobody can read its shadow; on lavapipe every
    image lives in host-visible memory, and its attachment writes were merged whole every frame); the first map of an allocation with
    evidence of GPU writes merges all of it once, before the pointer is returned (`unmapped_skips=`, `first_maps=`). While no entry is pending a completion point costs one atomic
    load and no read of GPU memory; a submit costs one atomic load while no recording ever listed anything, and otherwise a look at
    each submitted command buffer's list. The write-back is unchanged (twin-diff: only bytes the CPU changed are copied), so it
    never copies over a byte the GPU wrote and the CPU did not; the twin's blind spot (a CPU store of the twin's own value) is closed
    for GPU-written bytes by the merge before the application can read them. On B the same ranges are written by B's own execution
    of the same work: under mirror with B executing and under `exec=both`, B runs everything; under `exec=owner` ruling 60 sends a
    command buffer with such a draw or dispatch (its pipeline has `kFlagPipeBufW`, `kFlagPipeBdaW` or is unreflected) to both
    devices, and the xfer variant replays transfers, so A, whose memory the merge reads, always executed the write. Not covered:
    `WDB_AFR_BUFWRITE=owner` (a B-owned frame's buffer writes then run on B only and A's bytes are stale), image attachments in upload
    memory written by owner-only render work, a completion the application learns without the layer seeing it, and cross-queue
    dependencies through semaphores signalled before recording began. Under `b_exec=record_only` the host rung is `direct_a`: nothing
    is shadowed. `WDB_TEST_MEM=no_gpu_readback` records nothing (the negative control); `d3d_upload_rule` / `no_d3d_upload_rule`
    force the D3D12 rule on or off.
21. GOT isolation (`WDB_TEST_ISOLATE=got`, WP12, `src/layer/mirror/isolate.*`) is scoped to exactly one call: the driver's
    `amdgpu_device_initialize` GOT slot is patched only for the duration of B's `vkCreateDevice`, routing happens only on the
    thread whose `t_isolate` is set (other threads calling through the slot during the window reach the original unchanged),
    and the slot is restored, byte for byte, before `icd_create_device` returns. The store is a single aligned 8-byte atomic,
    so a concurrent `_dl_fixup` or another thread's call never sees a torn pointer. Isolation is never assumed without proof:
    the window must have applied the patch and seen exactly one routed call with no `amdgpu_device_initialize2` failure, B's
    DRM file must be proven distinct from every other amdgpu `/dev/dri` fd (drm-client-id from fdinfo, else
    `kcmp(KCMP_FILE)`; node-name equality is never used - that is the libdrm "lookup failure = equal" quirk; B's fd absent from
    the snapshot, or no other amdgpu fd, is `Unknown`), and B must replay A's capture address (opaque != 0) at A's exact device
    address. VA overlap is supporting evidence only (logged, never decisive). Any failure, and any `Unknown`, is an ERROR plus
    a fall back to `b_exec=record_only` (the `direct_a` host rung); on success an explicit `WDB_TEST_B_EXEC=record_only` is
    still respected. The hooks' originals are published once, before the first slot store, and never cleared, so a slot that
    cannot be restored (`reason=restore`, an ERROR) stays safe forever: it points at a hook that, with `t_isolate` clear,
    calls the original on every thread. Invariant 11 still holds: `isolate.cpp`
    only produces evidence (`ProbeInput::iso`); the SameIso/record_only decision is made in `decide_report`, and nothing
    downstream reads `WDB_TEST_ISOLATE`.
22. After degrade, nothing is freed on B until B is proven idle. Once B is out of use (degraded or lost) every destroy or free of a B
    object (generated `mirror_vkDestroy*`, memory, private image memory and WDB_VERIFY twins, command and descriptor pools, descriptor
    update templates, fences, semaphores) is queued on the device's `DeferredList`, and frees / resets of command buffers, command
    pools, descriptor sets and descriptor pools are skipped on B; B's internal mapping of a shadowed allocation goes with B's deferred
    free, and an imported host range (hostptr rung) is unmapped by the same entry after it. The queue runs oldest first (the application's order, valid by construction) when B is
    proven idle (the idle probe, or the bounded teardown drain), and is leaked with B when B never goes idle. No app call ever
    waits for B to do this; the entries run without the list's or the probe's lock held, and a destroy queued while they run goes
    after them. Objects created after the degrade exist on A only (`UnwrapCtx::in_mask`, `create_wrapped`, the B half of a batch
    pipeline create is skipped), so only those made before it are ever queued. Nothing else reaches B either: host-side actions (descriptor updates and template updates,
    `vkResetQueryPool`, event set / reset / status, semaphore signal, debug names and tags, pipeline-cache merges, queue labels,
    `vkTrimCommandPool`, memory priority, binds, flushes and invalidates, WDB_VERIFY sampling) and recorded commands skip B's half
    (`b_live()`; a skipped command counts `drop_b_out_of_use`). Every B call fetches its entry point through `dtab()` (runtime.h),
    which counts one that slips through in `MIRROR_STATS b_calls_after_degrade` (expected 0) and logs
    `MIRROR_B_CALL_AFTER_DEGRADE` once; only the deferred destroys, the idle probe and the teardown drain read B's table directly.
    A call whose gate passed while B was in use is in flight, not a leak, even if another thread degrades B before it is made; so
    are a create's rollback and a B wait slice already under way. Those run in a per-thread `BSanctioned` scope (runtime.h), opened
    only after a gate passed, and are not counted, so a missing gate still is. `g_b_degraded` is stored (release) before the
    device's B state, so whoever sees the new state also sees the flag; the gate reads the flag relaxed and re-checks the state
    with an acquire load once it is set.

HUD invariants H1-H8 (off means off; below recon and the mirror, A only; swapchain usage decided once at creation; a
non-blocking present path; the application's VkResult; sampler-only formatting with a seqlock; the loader dispatch pointer
on every HUD command buffer; bounded teardown) are in `docs/HUD.md`, "Invariants (HUD)".

## Testing

- lavapipe arm64 CI: `scripts/test-mirror-lavapipe.sh` (planned; the existing smoke test is
  `scripts/build-arm64-test.sh`). Covers wrapping, sync and submit.
- Owner single-RX-9070-XT run (same-device topology; RADV `wdb_smoke` pass first, then Darktide): `scripts/run_stage1.sh`,
  `docs/MIRROR_RUNBOOK.md`. Order: automatic steps, M0 (recon with `WDB_BUDGET_PCT=50`, fallback 75), M1 (mirror), M2
  (optional, `WDB_B_FAIL=lost`).
- Chaos report on the owner's iGPU (M1c, `run_stage1.sh` step `chaos_report`; `scripts/test-mirror-lavapipe.sh` 5.16-5.18 cover the
  fall-backs and the report collector on lavapipe; `scripts/test-kit-gpus.sh` the kit's GPU detection).
- Later, the two-card run.

Same-device testing cannot validate: cross-GPU dma-buf/P2P, address identity on distinct hardware, two-card throughput,
per-card device loss, or ReBAR differences. In `SameShared` it cannot validate any B execution under BDA.

Existing tests: `tests/unit` (C++), `tests/tools/test_log2summary.py`. `wdb_smoke` is planned (WP8, in progress).

## Open items

- Stage 0 recon logs pending; they will confirm the allowlist and the frame-ownership heuristic.
- Isolation option (a)/(b) pending the owner's decision. (Resolved: option (a) chosen and built as WP12,
  `WDB_TEST_ISOLATE=got`; the GOT scan + atomic store implemented 2026-11-17, `docs/WP12_GOT_CORE.md`; first RADV run pending.)
- uffd dirty tracking is needed for two-card mirror/AFR (not just a fallback); built in WP5 (soft-dirty is explicit-only, see "Deviations").
- `WDB_VERIFY` coverage: shadow memory is compared A against B on sampled pages; the twin redirect only exists for the shared-host
  rungs (not exercised on lavapipe or the owner's single card). The `shadow_gpu_writes` counter (transfer commands only) will tell from
  the Darktide logs whether GPU writes into shadow-backed memory matter.
- Xfer variant (a second, transfer-only recording of mixed command buffers): built in Stage 2b P3 (`AFR.md` section 5.3, `WDB_AFR_XFER`).
- Second GPU ETA not given.
