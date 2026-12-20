# DXVK (Direct3D 9 / 10 / 11) on WDB: can a D3D11 game run AFR on one card?

Angle: `dxvk-bench`. Date: 2026-11-17. Bench: `scripts/test-dxvk-lavapipe.sh` (lavapipe, arm64 Docker), program
`tools/dxvk_tri/`.

Tags: **[SRC]** read in DXVK / Proton source at the pinned revision, with a path; **[RUN]** measured on lavapipe with the bench
(log directory `build-dxvk/dxvk-logs/<label>/`); **[INF]** my inference from those.

| Short name | What | Revision |
|---|---|---|
| `dxvk-3.1.1` | github.com/doitsujin/dxvk, current release | tag `v3.1.1` = `b1a1c99a` (2026-09-15) |
| `dxvk-3.1` | the release before | tag `v3.1` = `70d7508c` (2026-08-27): same feature table as 3.1.1 for everything below |
| `dxvk-2.7.1` | first release that requires bufferDeviceAddress | tag `v2.7.1` (2025-08-30) |
| `dxvk-2.6.2` | last release without it | tag `v2.6.2` (2025-06-10) |
| Proton | github.com/ValveSoftware/Proton, the `dxvk` submodule of each branch | see section 2 |

## 1. The answer

**Probably yes with Proton 10.0, for a 64-bit game, and no with anything newer.** "Probably": everything below that is tagged
[RUN] ran on dxvk-native over lavapipe, not under Wine / Proton on RADV. Wine's `winevulkan`, RADV, the dma-buf host path, DXVK's
transfer queue on family 1 and 32-bit games were never exercised (section 4, "Not exercised"); the first real-machine test (section
7) is what settles it.

- DXVK up to 2.6.x (shipped in **Proton 10.0**, `proton-10.0-4b`: DXVK `v2.6.2-23-g3cb664e1`) does not enable
  `bufferDeviceAddress` on an AMD GPU. Under `WDB_MODE=afr WDB_TEST_SAME_DEVICE=1` the layer then picks `b_exec=full` **by
  itself** (`MIRROR_TOPOLOGY topology=SameShared ... app_bda=0 b_exec=full b_exec_forced=auto`), `AFR_INIT state=on`, and real
  alternate frame rendering runs: B renders every second frame alone and hands it over. Under `exec=owner` the two pixels the
  bench checks on every handed-over B frame (`px0`, the clear colour at (0,0), and `pxc`, the quad's centre) match the expected
  values in every workload except the known-limit ones below; whole-frame equality was checked only under `exec=both` +
  `WDB_AFR_VERIFY=1` (`verify_mismatch=0`). [RUN 3.1, 4.x, 5.x]
- DXVK 2.7 and later (**Proton 11.0**: DXVK `v2.7.1-498`; **Proton Experimental** / `bleeding-edge`: DXVK `v3.1.1-209` /
  `-226`) **require** `bufferDeviceAddress` (device creation fails without it), so the layer makes B record-only on one card and
  AFR is off: `AFR_INIT state=off reason=record_only`. This is not a flag the layer could hide: from 2.7 on DXVK's shaders read
  through device addresses (UAV counters; in 3.x, on RADV, every in-bounds constant buffer and buffer views passed as addresses in
  push constants), so B on a shared VM would read A's buffers. [SRC section 3, RUN 3.3 / 7.1]

What will go wrong on Proton 10 (details in section 5):

1. **Uploads recorded between draws are lost on the non-owner.** DXVK hoists most uploads into a separate command buffer (which
   runs on both devices), but an upload to a resource already used earlier in the same command list is recorded inline, between
   draws. The layer routes that command buffer as render work to the frame's owner only; the other device never gets the data and
   shows the old contents on every frame it renders from then on. Silent: no counter, no warning. Reproduced: 13 of 15 B frames
   wrong after one such texture update. [RUN 6.1]
   **Fixed by the xfer variant (Stage 2b P3, `WDB_AFR_XFER=on`, the default with `exec=owner`)** once wave 1 merged
   (2026-11-18): the non-owner runs the transfer-only variant of the command buffer, which keeps the inline upload; every B
   frame is right (`a_cbs_xfer=30 b_cbs_xfer=30`, 0 of 15 bad) [RUN 5.7]. 6.1 now pins the limit with `WDB_AFR_XFER=off`.
2. **D3D11 STAGING resources live in HOST_CACHED memory, which the layer treats as readback memory**: B's copy is private and
   never receives the CPU's writes. A game that streams textures through STAGING + `CopySubresourceRegion` gives B stale textures
   (visible as flicker between frames under `exec=owner`, and as `verify_mismatch` under `exec=both`). `WDB_TEST_MEM=shadow_cached`
   fixes B but breaks every CPU readback of such resources (they read the shadow: zeros), so it is no cure for a game.
   [SRC d3d11_buffer.cpp / d3d11_texture.cpp, RUN 6.2, 6.3]
3. **Occlusion queries put the frame's command buffer on both devices** (correct, no speed-up for that work). [RUN 5.6]
4. Everything AFR.md already lists: inter-frame GPU state (TAA, exposure history), readbacks of B-rendered data in B frames, the
   blocking host handover, and on one card no speed-up at all (one GPU, facts.md).
5. Before this branch DXVK 3.x could not even create its device under mirror / afr (the layer zeroed the robustness2 features);
   fixed here (section 6, L1). DXVK 2.6 was not affected (it enables robustness2 without checking). L1 changes what every
   mirror / afr application sees, vkd3d-proton included: RADV on the real machine advertises both `VK_EXT_robustness2` and
   `VK_KHR_robustness2` (tester-run2 `chaos_report/vulkaninfo-json0`), so before L1 every application there saw the robustness2
   features as unsupported, and after it sees them supported. No vkd3d-proton run is in the tester-run2 / tester-stage1 logs (they hold
   wdb_smoke, vkcheck and vkcube runs), so the effect on a D3D12 game is not measured; see the merge note in section 6.

## 2. Which DXVK a Steam game gets

| Proton (Steam compatibility tool) | DXVK submodule | bufferDeviceAddress on RADV | AFR on one card |
|---|---|---|---|
| Proton 8.0 (`proton_8.0`) | `1b31aa5d` = v2.3-21 | not enabled | possible |
| Proton 9.0 (`proton_9.0`) | `d96fa540` = v2.5.1-1 | not enabled | possible |
| **Proton 10.0** (`proton-10.0-4b`, branch `proton_10.0`) | `3cb664e1` = **v2.6.2-23** | **not enabled** | **possible** |
| Proton 11.0 (`proton_11.0`, 2026-11-10) | `a6764047` = v2.7.1-498 | **required** | off (record_only) |
| Proton Experimental (`experimental_11.0`) | `1039f682` = v3.1.1-209 | required | off |
| `bleeding-edge` | `c6f453f7` = v3.1.1-226 | required | off |

[SRC `git ls-tree <branch> dxvk` in each Proton branch; `git describe` in DXVK.] The 23 commits on top of v2.6.2 in Proton 10 are
per-game config entries, two D3D9 fixes and a gamescope present-fence workaround; none touches device creation. [SRC `git log
v2.6.2..3cb664e1`]

In DXVK <= 2.6 `bufferDeviceAddress` is turned on only for CUDA interop: `enableCudaInterop` needs `VK_NVX_binary_import` and
`VK_NVX_image_view_handle` (NVIDIA only, Wine only, 64-bit) [SRC dxvk-2.6.2 `src/dxvk/dxvk_adapter.cpp:283-294`, `:529`], and the D3D11
front end asks for it only for the NVX interop query [SRC `src/d3d11/d3d11_device.cpp:2548-2550`]. On the RX 9070 XT it is off.
Confirmed on lavapipe: `MIRROR_DEVICE_CREATE exts_app=16 ... bda_app=0`. [RUN 3.1]

## 3. DXVK's device: what it requires, what it enables, against the layer

### 3.1 Requirements that matter to WDB

| Item | 2.6.2 | 3.1 / 3.1.1 | Layer |
|---|---|---|---|
| `bufferDeviceAddress` | NVIDIA CUDA interop only | **required** (`ENABLE_FEATURE(vk12, bufferDeviceAddress, true)`, `dxvk_device_info.cpp:877`) | SameShared + app BDA => record_only (D2) |
| shader use of device addresses | none | UAV counters through BDA (since 2.7, `dxbc_compiler.cpp` `isBdaCounter`); on RADV / AMD `LowerInBoundsCbvToBda` turns in-bounds constant buffers into BDA loads from push data (`dxvk_device.cpp:798-802`, `dxvk_shader_ir.cpp:933-952`); buffer views and uniform buffers as VAs in push data (`dxvk_context.cpp:7543-7576`); mip-gen counter VA | B would read A's VAs |
| `VK_EXT_robustness2` (`robustBufferAccess2`, `nullDescriptor`) | required extension, features forced on without a support check | required features (checked) | ALLOW, but see L1: the struct was zeroed |
| `VK_EXT_descriptor_heap` / `VK_EXT_descriptor_buffer` | not used | used when available (RADV: heap, else descriptor buffer) | HIDE (ext_policy.txt); DXVK falls back to "Binding model: Legacy" [RUN 3.3] |
| sparse binding (D3D11 tiled resources, FL 12_0) | optional | optional | hidden (D5/D8): DXVK reports FL 11_1 at most |
| `VK_EXT_graphics_pipeline_library` | optional | optional | FORWARD |
| `VK_EXT_swapchain_maintenance1` | optional (present fences, dynamic present modes) | optional | HIDE in AFR (and absent from mirror's allowlist): DXVK allocates twice the semaphores and recreates the swapchain to change present mode [SRC `dxvk_presenter.cpp:785-790`, `:195`]; `dynamic: no` [RUN] |
| `VK_KHR_present_id` / `present_wait` | optional (frame pacing thread) | optional (+ `_2` variants) | HIDE: DXVK signals frame completion right after `vkQueuePresentKHR` returns instead of from a present-wait thread [SRC `dxvk_presenter.cpp:266-290`] |
| `VK_AMD_anti_lag`, `VK_NV_low_latency2` | NV only | NV only (Reflex) | HIDE / not allowed |
| `VK_KHR_swapchain_mutable_format` | optional | optional | not in mirror_allow: hidden |
| `VK_EXT_vertex_attribute_divisor` | used for `InstanceDataStepRate > 1` | same | **hidden** (only the KHR name is allowed and DXVK 2.6 knows only the EXT): step rates above 1 are silently treated as 1 [SRC `dxvk_graphics.cpp:118-125`] -> L3 |
| `VK_EXT_line_rasterization` | wide / smooth lines | same | hidden (only KHR allowed) -> L3 |
| `VK_EXT_multi_draw` | draw batching | same | hidden (not allowed) -> L4, performance only |
| `VK_EXT_shader_module_identifier`, `VK_EXT_hdr_metadata`, `VK_AMD_shader_fragment_mask` | optional | optional | hidden (D5 / not allowed); harmless |

Seen on lavapipe: DXVK 2.6.2 enables 21 device extensions without the layer and 16 with it; the five lost are exactly
`VK_EXT_line_rasterization`, `VK_EXT_multi_draw`, `VK_EXT_swapchain_maintenance1`, `VK_EXT_vertex_attribute_divisor` and
`VK_KHR_swapchain_mutable_format`. Under `WDB_MIRROR_STRICT=1` nothing is stripped (`pnext_stripped=0`) and DXVK runs.
[RUN 2.1 / 3.1 / 3.2, DXVK's "Enabled device extensions" list in stdout.txt]

### 3.2 How DXVK submits and presents (2.6.2)

- **Threads.** The application thread records D3D11 calls into CS chunks; `dxvk-cs` executes them into Vulkan command lists;
  `dxvk-submit` does every `vkQueueSubmit2` **and** every `vkQueuePresentKHR`, in order; `dxvk-queue` waits for completion. The
  acquire happens on the application thread inside `IDXGISwapChain::Present` (and again right after each present, on
  `dxvk-submit`). [SRC `d3d11_swapchain.cpp:380-450`, `dxvk_queue.cpp:130,223`, `dxvk_presenter.cpp:221-245`; RUN: every
  `AFR_FRAME` line comes from `T.../dxvk-submit`]. So, unlike vkd3d-proton, submits and presents are on one thread and AFR.md A2's
  present-to-present frame is exact.
- **A frame** is normally one command list, i.e. one `vkQueueSubmit2` on the graphics queue holding up to three command buffers in
  this order: `InitBarriers`, `InitBuffer` (uploads DXVK could move ahead of the frame), `ExecBuffer` (everything else: render
  passes, draws, queries, inline copies, and at the end the swapchain blit). A WSI-only submit follows that signals the timeline.
  More submits come when DXVK flushes early (many draws, `Flush()`, CPU waits). [SRC `dxvk_cmdlist.cpp` `submit()`, `:47-55`]
- **A dedicated "transfer" queue.** `SdmaBuffer` / `SdmaBarriers` go to a separate queue when the device has one; on RADV there is
  no transfer-only family, so DXVK takes family 1 (compute + transfer) for it and orders it against the graphics queue with
  timeline semaphores. Not testable on lavapipe (one family). [SRC `dxvk_device_info` / `dxvk_adapter.cpp` `findQueueFamily`,
  facts.md section 5; INF]
- **The swapchain image is touched once per frame**, by a fullscreen draw (`DxvkSwapchainBlitter::present`, `cmdDraw(3)`) at the end
  of `ExecBuffer`; the game's backbuffer is an ordinary image. Image count `minImageCount + 1` (4 on lavapipe/X11), present mode
  from the sync interval (IMMEDIATE / MAILBOX for 0, FIFO for 1). [SRC `dxvk_presenter.cpp:1083-1130`, RUN]
- **Frame latency.** DXGI's default maximum frame latency is 3, capped by the swapchain's buffer count and `dxgi.maxFrameLatency`;
  the application thread waits in `Present` for frame N-3 to have been presented (without present-wait: submitted to
  `vkQueuePresentKHR`). Two frames in flight are possible, which is what two devices need. [SRC `d3d11_swapchain.cpp:620-660`,
  `d3d11_device.h:895`]
- **Constant buffers** (`Map(WRITE_DISCARD)`, and `UpdateSubresource` on small buffers) rename: DXVK hands out a fresh slice of
  host-visible memory, no GPU copy. `UpdateSubresource` / initial data otherwise go through DXVK's staging buffer
  (HOST_VISIBLE | HOST_COHERENT, not cached: upload class) and a copy in `InitBuffer` or, when it cannot be hoisted, in `ExecBuffer`.
  [SRC `dxvk_staging.cpp:37-47`, RUN 4.4 / 5.5 / 6.1]
- **Memory types on RADV** (facts.md section 2): dynamic and constant buffers go to ReBAR / GTT types (upload class; on the real
  machine these should be shared through dma-buf, since DXVK 2.6 allocates no device addresses [INF: not run]); **every D3D11 STAGING resource** (and, for the 21 games
  DXVK's config marks `cachedDynamicResources`, dynamic ones too) goes to `HOST_VISIBLE | HOST_COHERENT | HOST_CACHED`, which is
  readback class. [SRC `d3d11_buffer.cpp:328-363`, `d3d11_texture.cpp:586-596`, `util/config/config.cpp`]
- **Queries.** Occlusion and pipeline-statistics queries are `vkCmdBeginQuery` inside `ExecBuffer`; timestamps only for the
  application's own timestamp queries and DXVK's HUD. Readbacks (`Map(READ)` of a STAGING resource after a copy) are a
  `vkCmdCopy*` into HOST_CACHED memory, also in `ExecBuffer`. [SRC `dxvk_gpu_query.cpp:351`]

### 3.3 Against Stage 2a's classification (AFR.md sections 2 and 5)

| DXVK command buffer | Contents | Layer's class | Effect under `exec=owner` |
|---|---|---|---|
| `InitBarriers` / `InitBuffer` | barriers, hoisted uploads, clears of new resources | no render work | runs on both: static data valid on both [RUN 5.5] |
| `ExecBuffer` of a normal frame | render passes, draws, final blit | `kCbRender` | owner only [RUN 5.1: `a_cbs_skipped=30 b_cbs_skipped=29`] |
| `ExecBuffer` with a query or a readback copy | + `vkCmdBeginQuery` / copy into HOST_CACHED | `kCbBoth` | both devices every frame; correct, no gain [RUN 5.6: `cbs_both` 29-30 of 30 frames] |
| `ExecBuffer` with an inline upload | + `vkCmdCopy*` / `vkCmdUpdateBuffer` between draws | `kCbRender` (mixed) | **non-owner misses the upload** [RUN 6.1] |
| `SdmaBuffer` (transfer queue) | uploads | no render work | both [INF; not on lavapipe] |

## 4. What the bench ran (lavapipe, Mesa 25.0.7, arm64, Xvfb)

DXVK native builds on arm64 Debian trixie without changes (meson, SDL2 window system, about 95 s per release at `-j4`), so no
amd64 emulation was needed. `dxvk_tri` (D3D11, feature level 11_0, 256x256, B8G8R8A8 swapchain chosen by DXVK, 4 images): per
frame a clear with a frame-dependent colour (`px0`) and a rotating quad over the centre whose colour is `cb.color * texel` (`pxc`),
optional extra draws each with its own constant-buffer write, `--late-upload F` (`UpdateSubresource` of the quad's texture in
frame F), `--staging` (the texel comes every frame from a STAGING texture: `Map(WRITE)` + `CopySubresourceRegion`), `--query`
(occlusion query per frame), `--readback` (copy of the backbuffer to a STAGING texture and `Map(READ)`). It prints the expected
`px0` / `pxc` per frame, compared with the layer's `AFR_FRAME owner=b ... px0= pxc=` lines (DEBUG). Shaders are DXBC made with
vkd3d-compiler 1.19 (`scripts/gen-dxvk-tri-shaders.sh`, checked in as `shaders.h`).

All runs `WDB_TEST_SAME_DEVICE=1`, 30 frames, pattern `ab` (frames 1, 3, 5 ... on B); "token" = `WDB_TEST_MEM=shadow_cached`
(AFR.md addendum 1: lavapipe's only host-visible type is HOST_CACHED).

| Run | DXVK | Layer | Result |
|---|---|---|---|
| no layer, `--readback` | 2.6.2 / 3.1.1 | - | pass, readback self-check ok |
| mirror, no override | 2.6.2 | `bda_app=0 b_exec=full`, `topology=SameShared` | pass; `MIRROR_DROPS` only the swapchain's own (`vkCreateImageView`, `vkCmdBeginRendering`, `vkCmdPipelineBarrier2` missing_on_B; `vkCmdDraw`, `vkCmdEndRendering` scope_suppressed: plain mirror has no B swapchain image) |
| mirror + `WDB_MIRROR_STRICT=1` | 2.6.2 | `pnext_stripped=0` | pass |
| mirror, no override | 3.1.1 | before L1: `D3D11CreateDevice` failed ("Device does not support required feature 'robustBufferAccess2'"); after: `bda_app=1 b_exec=record_only`, "Binding model: Legacy" | pass |
| afr both + verify + token | 2.6.2 | `AFR_INIT state=on`, 15 handovers, `verify_ok=15 verify_mismatch=0`, drops 0 | pass; every B frame equal to A's as a whole frame (verify), and px0 / pxc as expected (also with 200 draws, STAGING uploads, an upload after draws, queries) |
| afr owner + token | 2.6.2 | `frames_a=15 frames_b=15 handovers=15 handover_fail=0 a_cbs_skipped=30 b_cbs_skipped=29 cbs_both=0 cbs_b_incomplete=0` | pass; px0 and pxc as expected on every B frame (plain, 200 draws, `UpdateSubresource` constant buffers with 50 draws, STAGING uploads, an upload DXVK hoists, FIFO present); two pixels per frame only, not the whole frame |
| afr owner + token, `--query` | 2.6.2 | `cbs_both=29` | pass, px0 / pxc as expected |
| afr owner + token, `--late-upload 4 --draws 10` | 2.6.2 | nothing reported | **13 of 15 B frames show the old texture** (`pxc=ffffffff`, want `40a0e0ff`); the same with pattern `ba` and the upload in frame 5 (12 of 15). Since wave 1 (xfer variant on): pass, `a_cbs_xfer=30 b_cbs_xfer=30` (5.7); the old result needs `WDB_AFR_XFER=off` (6.1) |
| afr owner, no token | 2.6.2 | `AFR_INIT state=on`, nothing reported | **every B frame wrong** (quad missing: B never got the constant buffers); `--staging` likewise |
| afr both + token, `--readback` | 2.6.2 | `MIRROR_ASSERT shadow_gpu_write ... cmd=vkCmdCopyImageToBuffer2 reclassified=1` | **every readback returns zeros** (the shadow), on A too |
| afr, no override | 3.1.1 | `AFR_INIT state=off reason=record_only`, `owner_forced_a=15` | pass on A |

Under the token every run logs one `MIRROR_ASSERT shadow_gpu_write ... cmd=vkCmdClearColorImage reclassified=1` (DXVK clears a
new image through a host-visible allocation): expected under `shadow_cached`, as in the mirror bench (steps 5.11 / 5.12). No run
logged `MIRROR_LEAK`, `MIRROR_PNEXT_STRIPPED`, `AFR_OFF`, a crash or a hang. Handover on lavapipe at 256x256: p50 128-2048 us.

Not exercised: D3D9 and D3D10 (same DXVK core and adapter code: no BDA in 2.6 [SRC], but no D3D9 program was run), DXVK's
transfer queue (lavapipe has one queue family), the dma-buf shared rung (lavapipe has none, the bench uses shadow), Wine/Proton
itself (the bench uses dxvk-native; under Proton DXVK is a PE DLL calling winevulkan, which reaches the same host loader and
layer [INF], but winevulkan is not transparent: see section 5, item 6), 32-bit processes, RADV, real present modes.

## 5. What will go wrong on the RX 9070 XT, in order of likelihood

1. **Lost inline uploads (mixed command buffers)** (fixed by the xfer variant since wave 1; still true with `WDB_AFR_XFER=off`). Any game that updates a texture or buffer after it was already used in the same
   command list (streaming, UI atlases, dynamic textures updated with `UpdateSubresource`, `CopyResource` mid-frame) gets that
   update on the frame owner only. Data rewritten every frame heals itself; persistent data stays wrong on the other device:
   alternating stale textures. The layer counts nothing. Detect by eye (flicker), or with `exec=both` + verify, which is immune.
2. **STAGING uploads** (HOST_CACHED, readback class): B's textures stale or garbage. `exec=both` + verify reports
   `verify_mismatch` with B's frames; `exec=owner` flickers. Do not reach for `WDB_TEST_MEM=shadow_cached` in a game: it breaks the
   game's own CPU readbacks of STAGING resources on A as well.
3. **Queries / readbacks in most frames**: `cbs_both` close to `frames`, i.e. mirror-like execution: correct but no gain.
4. **Temporal effects**: TAA, motion blur history, auto-exposure history differ between the devices (AFR.md section 2).
5. **Hidden extensions**: instanced data step rates above 1 render wrong (L3); no visible effect otherwise.
6. **winevulkan's rewriting of the device create info** [INF, not run]. Under Proton the device the layer sees is the one
   winevulkan creates, not the one DXVK asked for: winevulkan maps Windows-only extensions to host ones (for example
   `VK_KHR_external_memory_win32`, which DXVK uses for D3D11 shared resources, becomes `VK_KHR_external_memory_fd`) and can add
   extensions of its own (external / placed memory under WoW64). Each of those passes the layer's hide and allow lists, which the
   bench never exercised: a hidden one fails device or shared-resource creation, a stripped pNext leaves B's recording
   incomplete. D1 checks this first (section 7).
7. **Transfer queue on family 1** with timeline semaphores against the graphics queue: the routing treats those command buffers as
   "both"; untested on any machine so far.
8. **Throughput**: one GPU, two devices, a blocking host handover of 2560x1440x4 = 14.7 MB per B frame: expect lower FPS than
   without the layer. The run proves correctness, not speed.

## 6. Layer changes

| # | Change | Size | Status |
|---|---|---|---|
| L1 | `filter_feature_chain`: keep a feature struct while any extension that provides it is visible **and advertised by the physical device** (a driver exposing only the hidden KHR name still gets the struct cleared). `VkPhysicalDeviceRobustness2FeaturesKHR` (canonical name since `VK_KHR_robustness2`) is also `VK_EXT_robustness2`'s struct; the canonical-name lookup mapped it to the hidden KHR and zeroed `robustBufferAccess2` / `nullDescriptor`, so DXVK >= 2.7 refused the device and every other app saw robustness2 as unsupported. The only such struct in the generated tables today. Merged in staging with the same fix from the vkd3d lane: one implementation, applied to every policy (mirror's allowlist and `WDB_HIDE`), so the `exhaustive` flag of this branch is gone | `hide.{h,cpp}`, `mirror/instance.cpp`, unit tests | **done** |
| L2 | `MIRROR_DROPS why=destroy|forced ... <cmd>:<reason>=<n>`: the per-command drop totals behind `drops_total`, so a reader can tell swapchain-only drops from drops that leave B incomplete; cap-exempt, documented in MIRROR_LOG_FORMAT.md | `mirror/stats.cpp`, `common/log.cpp` | **done in this branch** |
| L3 | `mirror_allow.txt`: `VK_EXT_vertex_attribute_divisor FORWARD` and `VK_EXT_line_rasterization FORWARD` (EXT twins of allowed KHR extensions: same structs, `vkCmdSetLineStippleEXT` is an alias of the allowed KHR command); regenerate | 2 lines + codegen | proposed (codegen is another lane's) |
| L4 | `mirror_allow.txt`: `VK_EXT_multi_draw FORWARD` (`vkCmdDrawMultiEXT`, `vkCmdDrawMultiIndexedEXT`; the AFR `vkCmdDraw*` render glob already covers them) | 1 line + codegen | proposed, optional (DXVK's draw batching) |
| L5 | Classify "transfer write inside a render command buffer" (`vkCmdCopy*`, `vkCmdUpdateBuffer`, `vkCmdFillBuffer`, `vkCmdClear*Image`, blits, resolves outside a render scope, after the first draw) as a new flag `kCbMixed`; count `cbs_mixed` in `AFR_STATS`; a knob `WDB_AFR_MIXED=owner|both` (default `both` until P3's xfer-variant recording exists) | codegen directive + `afr_logic.h` + `sync.cpp` routing | proposed: makes failure 1 visible and, with `both`, correct |
| L6 | A memory class for HOST_CACHED allocations the CPU writes: keep A's real mapping (readbacks stay right) and copy the CPU-dirty pages to B before each submit (uffd write-protect works on the target kernel, facts.md; twin-diff otherwise). Replaces the need for `shadow_cached` | `memory.cpp`, `dirty.cpp` | proposed: fixes failure 2 for D3D11 STAGING resources |
| L7 | AFR gate: turn AFR off with `no_host_mirror` when every host-visible type is readback class (lavapipe without a token), instead of running with a B that never sees a CPU write | `afr.cpp` | proposed, test-only value |

L1 and L2 touch no file another lane owns. L3 to L7 do, and are listed for the lead.

Merge note on L1: it changes the features every mirror / afr application sees on the real machine (robustness2 now visible), so
the next D3D12 (vkd3d-proton) mirror run there is not directly comparable with earlier ones: vkd3d-proton may take its
null-descriptor paths. After the merge, one vkd3d-proton mirror run on the real machine, with `MIRROR_DROPS`, `pnext_stripped`
and `MIRROR_DEVICE_CREATE` compared with the last run before L1, attributes any difference.

## 7. First test on the real machine (one RX 9070 XT, before the second card)

**Game.** A **64-bit** Direct3D 11 game (DX11 renderer selected, not DX12 or Vulkan), single player, that can sit in a static scene (a pause
menu over the 3D world, a benchmark scene, or standing still): an older forward renderer (roughly 2010-2018) **without** TAA, DLSS /
FSR 2+ or any temporal upscaler, motion blur off, ideally with a fixed camera. Avoid games with a built-in frame limiter tied to
present timing and anything with anti-cheat. Run it once without the layer first to confirm it works on Proton 10.0.

The layer kit is built for x86_64 only (no i386 / `-m32` build in `wdb/CMakeLists.txt` or the packaging). Many DX11 games of that
era ship a 32-bit executable; under Proton 10.0 such a game runs as a 32-bit process with the 32-bit Vulkan loader, which cannot
load the 64-bit layer [INF: Proton's newer WoW64 mode may differ; not tested]. The game then runs normally with no layer at all.
Check before choosing: `file "<game dir>/<Game>.exe"` must say `PE32+` (64-bit), not `PE32`; or, in the Proton log of the
no-layer run, the game is started by `wine64` / from `lib64`, not by `wine`. If a layered run leaves `<rundir>` empty, or no
`layer-*.log` in it has `process filter: ACTIVE`, the layer was not loaded in the game process, most often because the game is
32-bit (or `WDB_PROCESS` does not match the executable name).

**Steam > the game > Properties > Compatibility > Force "Proton 10.0-4"** (any 10.0-x; not 11.0, not Experimental: their DXVK
needs device addresses, section 2). Use the layer kit from this branch (L1 and L2 included).

Launch options (one run each; replace `<Game>.exe` with the game's Windows executable name as it appears in `ps` under Proton,
`<rundir>` with a fresh directory, keep `WDB_GPU_A` since the iGPU is also an AMD device):

Run D1, mirror, the layer decides alone (expect `bda_app=0 b_exec=full`):

    WDB_ENABLE=1 WDB_GPU_A=0000:03:00.0 WDB_MODE=mirror WDB_TEST_SAME_DEVICE=1 WDB_BUDGET_PCT=50 WDB_PROCESS=<Game>.exe WDB_LOG_DIR=<rundir>/d1-mirror AMD_VULKAN_ICD=RADV DXVK_LOG_LEVEL=info DXVK_LOG_PATH=<rundir>/d1-mirror PROTON_LOG=1 PROTON_LOG_DIR=<rundir>/d1-mirror %command%

Run D2, AFR with both devices executing everything and every B frame compared with A's (the oracle; 2-3 minutes in the scene):

    WDB_ENABLE=1 WDB_GPU_A=0000:03:00.0 WDB_MODE=afr WDB_AFR_EXEC=both WDB_AFR_VERIFY=1 WDB_AFR_PATTERN=ab WDB_TEST_SAME_DEVICE=1 WDB_BUDGET_PCT=50 WDB_PROCESS=<Game>.exe WDB_LOG_DIR=<rundir>/d2-afr-both AMD_VULKAN_ICD=RADV DXVK_LOG_LEVEL=info DXVK_LOG_PATH=<rundir>/d2-afr-both PROTON_LOG=1 PROTON_LOG_DIR=<rundir>/d2-afr-both %command%

Run D3, real AFR (B renders every second frame alone):

    WDB_ENABLE=1 WDB_GPU_A=0000:03:00.0 WDB_MODE=afr WDB_AFR_EXEC=owner WDB_AFR_PATTERN=ab WDB_TEST_SAME_DEVICE=1 WDB_BUDGET_PCT=50 WDB_PROCESS=<Game>.exe WDB_LOG_DIR=<rundir>/d3-afr-owner AMD_VULKAN_ICD=RADV DXVK_LOG_LEVEL=info DXVK_LOG_PATH=<rundir>/d3-afr-owner PROTON_LOG=1 PROTON_LOG_DIR=<rundir>/d3-afr-owner %command%

Do **not** add `WDB_TEST_B_EXEC` (the point is what the layer decides) or `WDB_TEST_MEM` (section 5.2). MangoHud is optional and
crashes at exit on this machine (DESIGN.md); leave it off. If D3 flickers, also run D3 with `WDB_AFR_PATTERN=b` for 30 seconds:
every frame from B makes stale data obvious.

**What to look at in `layer-*.log`** (the game's process is the one with `process filter: ACTIVE` and an `AFR_SWAPCHAIN` line):

- D1 first: `MIRROR_DEVICE_CREATE exts_app=<n>` (how many extensions winevulkan actually requested; a count only) against the
  length of DXVK's own "Enabled device extensions" list in its log, and every `MIRROR_EXT_DROPPED ext=<name>` and
  `MIRROR_PNEXT_STRIPPED` line (section 5, item 6). Any extension in DXVK's list that the layer dropped, or any stripped
  structure, goes in the report with its line. To see every requested name, add a run D0 before D1, the same line as D1 with
  `WDB_MODE=recon` instead of `WDB_MODE=mirror` (recon is the layer's observation mode): it logs one `DEVICE_EXT name=<ext>
  policy=<p> hidden=<0|1>` line per extension the device create request carries.
- `MIRROR_DEVICE_CREATE ... bda_app=0` and `MIRROR_TOPOLOGY ... app_bda=0 b_exec=full b_exec_forced=auto host_rung=dmabuf`. If
  `bda_app=1`, the game is not on DXVK 2.6 (check DXVK's log for `DXVK: v2.6.2`) or the GPU is NVIDIA.
- `AFR_INIT state=on reason=none`; any `AFR_OFF` line and its `reason=`.
- `AFR_SWAPCHAIN ... proxy=ok` with the game's format and extent.
- The last `AFR_STATS`: `frames_b > 0`, `handovers = frames_b`, `handover_fail=0`, `cbs_b_incomplete=0`; D2: `verify_ok`,
  `verify_mismatch` (with the first `AFR_VERIFY ... result=mismatch` line); D3: `a_cbs_skipped` / `b_cbs_skipped` (render work
  really split) against `cbs_both` (frames forced onto both by queries or readbacks), `handover_us_p50/p99`.
- `MIRROR_DROPS` (new): in D2 / D3 it should be absent or name only commands you can explain; anything with `missing_on_B` outside
  the swapchain commands means B's recording is incomplete.
- `MIRROR_PNEXT_STRIPPED`, `MIRROR_ASSERT`, `MIRROR_B_DEGRADED`, `MIRROR_LEAK`, `VERIFY_MISMATCH`: each one, with the line.
- DXVK's own log (`<rundir>/*/<Game>_d3d11.log`, `_dxgi.log`): the DXVK version, "Enabled device extensions", the presenter's
  "Actual swapchain properties", any `err:` line.

**Send back**: the whole `<rundir>` (layer logs, DXVK logs, `steam-<appid>.log`), the game and how it was set to DX11, the Proton
version string, and for D3 a sentence on what the screen showed (steady, flicker in textures, flicker in lighting / exposure,
black frames) and the FPS with and without the layer; a phone video of 5 seconds of D3 if anything flickers.

## 8. Reproducing

    scripts/test-dxvk-lavapipe.sh            # about 15 minutes the first time on a loaded machine (two DXVK builds), a few minutes after
    scripts/test-dxvk-lavapipe.sh --steps 5,6 --only 5.1,6.1

Steps 1-5 and 7 must PASS; step 6's rows read KNOWN while the limits of section 5 hold and CHANGED when one goes away.
`WDB_DXVK_TAGS="v2.6.2 v3.1.1"` picks the two DXVK releases (old one first).

The first run needs network access to github.com (the pinned DXVK tags are shallow-cloned inside the container) and to the Debian
mirror (the image); later runs reuse both. The container runs on the host's own architecture by default (`linux/amd64` on an
x86_64 host, `linux/arm64` otherwise; `WDB_LAVAPIPE_PLATFORM` overrides). A foreign platform runs under QEMU, many times
slower, and needs a larger `WDB_LAVAPIPE_TIMEOUT` than the default 3600 s. Only arm64 has actually been run.

## 9. 2026-11-18: the first real driver (RTX 5080, one card as both devices, Wine + Proton's own DXVK)

Lane `hw-translate`, base commit `5edcdf6`. Machine: the NVIDIA RTX 5080 of `nv5080/FACTS.md` (driver 615.78.08, CachyOS, KDE
Wayland, XWayland `:0`). No game and no Steam client were started; Proton's files were only read.

**Route chosen.** No MinGW cross compiler, no Windows SDK, no Wine headers (`/usr/include/wine` absent), no `meson` (so neither
dxvk-native nor vkd3d-proton's native demos can be built there) and Proton ships no Direct3D test programs. The machine does have
`clang` 23 (with the `x86_64-pc-windows-msvc` target), `lld-link`, `llvm-lib` and `llvm-dlltool`. So two header-free Windows
programs were written (`tools/d3d_win/`: `win_min.h` declares the few Win32 / DXGI / D3D11 / D3D12 types and vtable slots they
use, `win_rt.cpp` replaces the C runtime, import libraries come from `imports.txt` through `llvm-lib`): `d3d11_tri.exe` is
`dxvk_tri`'s default scene (clear with a per-frame colour, rotating quad, DYNAMIC constant buffer mapped every frame, 1x1 texture,
the same DXBC and the same `AFR_EXPECT` lines) and `d3d12_clear.exe` is a flip swapchain with a barrier + clear + barrier per frame
(no shaders). Built by `scripts/make-d3d-win.sh` in seconds; run with each Proton's own `wine` (`wine64` for 9.0) in a private
prefix made by that Proton's own `proton run`, with Proton's default DLL routing (`WINEDLLOVERRIDES=d3d11,d3d10core,d3d9,dxgi,
d3d12,d3d12core=n;nvapi,nvapi64=d`). `proton run` itself sends the program's stdout to nowhere, so the runs call `wine` directly.

| Proton | DXVK | vkd3d-proton | Wine |
|---|---|---|---|
| Proton 9.0 (Beta), `proton-9.0-4f` | `v2.5.1-1-gd96fa540` | `vkd3d-1.1-4308-gd686616d` | `files/bin/wine64` |
| Proton Experimental, `experimental-11.0-20261105c` | `v3.1.1-188-gcf0a0d90f` | `vkd3d-1.1-5704-g563eb6caa` | `files/bin/wine` (WoW64) |
| GE-Proton11-11 | `v3.1.1-134-g2cb40186c` | `vkd3d-1.1-5656-g0bb64c56c` | `files/bin/wine` |

**Without the layer** both programs pass on all three (300 frames, about 0.1 s for D3D11).

### 9.1 Defect 1 (blocking): every D3D program crashes in device creation under mirror / afr on NVIDIA

Under `WDB_MODE=mirror` or `afr` with `WDB_TEST_SAME_DEVICE=1`, with every Proton, both programs (12 of 12 runs) fail right
after `MIRROR_DEVICE_CREATE`: the BDA capture/replay probe (`probe_replay`, `src/layer/mirror/topology.cpp:331`, called from
`probe_topology` at `:699`, from `on_device_created` `mirror/device.cpp:359`) allocates on B with A's opaque capture address on
the same physical device, and the NVIDIA driver **segfaults** inside that `vkAllocateMemory` (read of address 0x43):

    0024:trace:seh:handle_syscall_fault code=c0000005 flags=0 addr=0x7ffaa16998d7 ...  info[1]=0000000000000043
    backtrace: /usr/lib/libnvidia-glcore.so.615.78.08 + 0xa998d7 <- +0xe2103a <- +0xfbab4a <- +0xcfbaec
               <- libVkLayer_wdb_afr.so + 0x232ee7 (probe_topology, topology.cpp:331) <- +0x111367 (device.cpp:359)
               <- +0x68776 (entry.cpp:371 wdb_CreateDevice) <- libvulkan.so.1 vkCreateDevice <- winevulkan.so
    kernel: NVRM: GPU0 virtmemAllocResources: VA Space alloc failed! Status Code: 0x51 Size: 0x10000 RangeLo: 0xe000000000 ...

Wine turns the fault inside its unix call into a status and winevulkan asserts (`Assertion failed: !status, file
../src-wine/dlls/winevulkan/loader.c, line 507` in Proton 9.0); the process then hangs until killed. Natively (vkcheck,
`FACTS.md`) the same allocation returns `VK_ERROR_OUT_OF_DEVICE_MEMORY` with the same kernel line; under Wine's address-space
layout it faults instead. The probe runs whenever the device has bufferDeviceAddress + capture/replay on both sides, i.e. always
on this card, whether or not the application uses device addresses (DXVK 2.5.1 does not), and no knob skips it. Every
Proton game on an NVIDIA card would crash at start in mirror or afr mode. Not fixed here (topology is another lane's file and the
fix is a decision, not a one-liner): on one physical device A's address is by construction taken in the shared VA space, so the
replay probe can only fail there; skipping it when `same_physical` (or for NVIDIA) is the obvious candidate.

Reproduce: `scripts/run_translate_hw.sh --layer <build>/libVkLayer_wdb_afr.so --out <dir> --gpu 0000:01:00.0 --protons p9
--programs d3d11 --configs mirror` (the run times out; `stderr.txt` holds the assertion); add `WINEDEBUG=+seh` to the wine
environment for the backtrace above.

**Diagnostic build.** To see past it, the rest of this section ran with a private build that only replaces line 699's
`r.replay = probe_replay(in);` by a "skipped" note (`MIRROR_TOPOLOGY ... replay=skipped/VK_SUCCESS`); it is **not** committed.

### 9.2 Proton 9.0 (DXVK 2.5.1) with the diagnostic build

- **Mirror** (`WDB_MODE=mirror WDB_AFR_REPORT=1`): device up. `MIRROR_DEVICE_CREATE exts_app=20 ... bda_app=0 bda_a=1
  bda_replay=1`, `MIRROR_TOPOLOGY topology=SameShared same_physical=1 ... app_bda=0 b_exec=full host_rung=dmabuf hostptr=yes`.
  **B executes** (no device addresses from the application). The program passes (300 frames).
- **What DXVK enables on NVIDIA.** Without the layer DXVK 2.5.1 enables 30 device extensions on the RTX 5080, among them
  `VK_NVX_binary_import` and `VK_NVX_image_view_handle` (CUDA interop), which make it turn on `bufferDeviceAddress` (section 2). Under
  the layer it gets 21 (`VK_EXT_hdr_metadata`, `VK_EXT_shader_module_identifier`, `VK_EXT_swapchain_maintenance1`,
  `VK_KHR_present_id`, `VK_KHR_present_wait`, both NVX extensions, `VK_NV_descriptor_pool_overallocation` and
  `VK_NV_raw_access_chains` are hidden), so **with the layer DXVK 2.5.1 does not use device addresses on NVIDIA** and B can
  execute; without hiding the NVX pair it would be record-only. Against lavapipe (section 3.1) the NVIDIA list adds
  `VK_EXT_attachment_feedback_loop_layout`, `conservative_rasterization`, `custom_border_color`, `depth_bias_control`,
  `extended_dynamic_state3`, `fragment_shader_interlock`, `graphics_pipeline_library`, `memory_priority`,
  `non_seamless_cube_map`, `pageable_device_local_memory`, `KHR_maintenance5`, `KHR_pipeline_library` and the Wine-side
  `VK_KHR_external_memory_win32`, `VK_KHR_external_semaphore_win32`, `VK_KHR_win32_keyed_mutex` (winevulkan maps the first two to
  their `_fd` forms and implements the keyed mutex itself: 21 asked, 20 reach the layer, `exts_app=20`). No
  `MIRROR_EXT_DROPPED`, no `MIRROR_PNEXT_STRIPPED`.
- **WARN**: two per run, `MIRROR_MEM host rung dmabuf fell back to shadow for an allocation (dmabuf_import_failed)`: the dma-buf
  import failure of `FACTS.md` open item 2, now on two DXVK allocations in every run. No ERROR.
- **afr exec=both + verify** (`WDB_AFR_EXEC=both WDB_AFR_VERIFY=1 WDB_AFR_PATTERN=ab`): `AFR_INIT state=on reason=none
  exec=both verify=1 transport=dmabuf`, `AFR_SWAPCHAIN images=4 format=VK_FORMAT_B8G8R8A8_UNORM extent=264x261 proxy=ok`; **145
  `AFR_VERIFY result=ok`, 0 mismatches**: every B frame handed over equals A's rendering of it, as a whole frame.
- **afr exec=owner** (`WDB_AFR_EXEC=owner`): `AFR_INIT state=on exec=owner xfer=on depth=2 transport=dmabuf`, swapchain raised to
  6 images (`min_images=6 depth=2`); 145 A frames, 144 B frames; **the quad's centre pixel (`pxc`) of all 144 B frames equals
  the program's `AFR_EXPECT`**. The corner pixel `px0` never does, on any frame: DXVK sizes its Vulkan swapchain to the window's
  client area (264x261, not the 256x256 back buffer) and blits with scaling, so (0,0) is a filtered edge sample, not the clear
  colour (alpha `f9`); the bench's `px0` check assumes equal sizes. A window sized to the client area would fix the check.
- **Process exit (defect 2).** In the first runs the program left its D3D11 objects alive and ended with `TerminateProcess` (an
  `ExitProcess` had hung in DLL detach once, without the layer). DXVK then never called `vkDestroyDevice`, and every layered D3D11
  run with a B that executes ended in a core dump after `result=pass` (`terminate called without an active exception` /
  `terminate called recursively`, exit 134). **Root cause, from the core file** (`coredumpctl debug <pid>`, `thread apply all
  bt`): at process end Wine stops every other thread with `pthread_exit` (`ntdll.so` `quit_handler` / `abort_thread` ->
  `pthread_exit_wrapper`), i.e. a forced unwind. DXVK's `dxvk-queue` thread was blocked in `vkWaitSemaphores`, inside the layer:

      #39 winevulkan.so wine_vk_wait_semaphores
      #38 wdb::mirror::hw_vkWaitSemaphores                      mirror/sync.cpp:1284
      #37 wdb::mirror::guard_ret<VkResult, ...>                  mirror/state.h:356 (noexcept, catch (...))
      #35 wait_semaphores -> two_phase_wait -> bounded_wait      mirror/sync.cpp:1154, 1158
      #28 libnvidia-glcore.so -> poll()   <- SIGQUIT -> pthread_exit -> _Unwind_ForcedUnwind
      #2  __gxx_personality_v0 (libVkLayer_wdb_afr.so) -> std::terminate -> abort

  The forced unwind cannot leave `guard_ret` (a `noexcept` function whose `catch (...)` would also swallow
  `abi::__forced_unwind`), so libstdc++ calls `std::terminate`; a second thread (blocked in `drmSyncobjTimelineWait` under the
  NVIDIA driver, layer frames deeper than the 40 printed) does the same ("terminate called recursively"). Any game thread that
  sits in a layer entry point (a wait, typically) when a Wine process exits or is killed takes this path, with any B mode: the
  Experimental `afr_owner` run (record-only B) left a core too, although the launcher reported rc 0. Not fixed here (the guards
  are shared by every entry point; not a one-line change): the guards would have to let `abi::__forced_unwind` through (rethrow
  it, and not be `noexcept` for it). Native processes ending with `exit()` do not cancel threads this way, which is why the
  native benches never showed it. Reproduce: a `d3d11_tri.cpp` that skips its final `Release` calls, `mirror` on Proton 9.0
  with the diagnostic build.
  The programs now release everything before `TerminateProcess`, so the device is destroyed and the totals below are written.
- **Totals at device destroy** (Proton 9.0, diagnostic build, the programs releasing everything; 300 frames each, all rc 0):

  | Config | Key totals |
  |---|---|
  | `mirror` (+ report) | `MIRROR_STATS b_exec=full record_only=0 a_submits=902 b_submits=1202 b_cmdbufs_dropped=0 drops_total=1518`; `MIRROR_DROPS vkCmdBeginRendering:missing_on_B=300 vkCmdDraw:scope_suppressed=300 vkCmdEndRendering:scope_suppressed=300 vkCmdPipelineBarrier2:missing_on_B=600 vkCreateImageView:missing_on_B=18`: only DXVK's per-frame swapchain blit (a draw into the swapchain image, which exists on A only) and the swapchain image views, as on lavapipe (section 4); `AFR_DEP_TOTAL frames=300 e_read=0 e_unk=0 cb_mixed=0 cb_both=0 unresolved=0 dropped_ev=0 fif_max=3` |
  | `afr_both` + verify | `AFR_STATS state=on frames_a=150 frames_b=150 handovers=150 handover_fail=0 cbs_b_incomplete=0 verify_ok=150 verify_mismatch=0 handover_us_p50=256 handover_us_p99=2582` |
  | `afr_owner` | `AFR_STATS state=on frames_a=150 frames_b=150 handovers=150 handover_fail=0 a_cbs_skipped=300 b_cbs_skipped=300 cbs_both=0 cbs_b_incomplete=0 xfer=on a_cbs_xfer=300 b_cbs_xfer=300 xfer_bad=0 cbs_xfer_lost=0 depth=2 pt=on pt_present_errors=0 handover_us_p50=2048 handover_us_p99=8192`; the render work really split (each device skipped the other's 300 render command buffers), 398 ms for 300 frames against 108 ms without the layer (one card, CPU-bound at 256x256: no speed-up is possible here) |

### 9.3 Proton Experimental and GE-Proton11-11 (DXVK 3.1.1)

With the committed layer both crash as in 9.1, after `MIRROR_DEVICE_CREATE exts_app=31 ... bda_app=1`. With the diagnostic build
(Experimental only, `mirror` and `afr_owner`): device up, `bda_app=1 b_exec=record_only`, `AFR_INIT state=off
reason=record_only`; the program passes (rc 0 as Wine reports it; the `afr_owner` process still left a core at exit, defect 2 in 9.2, since these runs predate the programs releasing their objects), no WARN or ERROR.
GE-Proton11-11 (DXVK 3.1.1-134) with the diagnostic build, `mirror` and `afr_both`: the same (`b_exec=record_only`, rc 0, no
WARN / ERROR, `MIRROR_DROPS total=1506`, only the swapchain blit's commands and image views).
DXVK 3.x requires device addresses, so on one card B never executes: section 2's prediction holds on NVIDIA too. A recon run
(`WDB_MODE=recon`, nothing hidden) shows what DXVK asks for on the card: 29 extensions for Proton 9.0's DXVK 2.5.1 (its own list
of 30 less the keyed mutex Wine implements) and 51 for Experimental's 3.1.1, which reach the layer as 31 under mirror; the 3.1.1
requests the mirror turns away include `VK_EXT_descriptor_heap`, `VK_EXT_multi_draw` (L4), `VK_KHR_swapchain_mutable_format`,
`VK_KHR_present_id2` / `present_wait2` / `swapchain_maintenance1`, `VK_EXT_present_timing`, `VK_NV_low_latency2`,
`VK_NV_raw_access_chains`, the NVX pair, `VK_KHR_maintenance8` - `11`, `VK_KHR_unified_image_layouts`,
`VK_KHR_shader_untyped_pointers` and `VK_EXT_sample_locations`; DXVK falls back for all of them. Under
`WDB_LOG_LEVEL=debug` the layer reports Wine-only commands as `MIRROR_PROC_NULL why=unmirrored` (`vkImportSemaphoreWin32HandleKHR`,
`vkAcquireFullScreenExclusiveModeEXT`, ...): winevulkan resolves every name it knows; none belongs to an enabled extension on the
host side.

### 9.4 Not exercised, and what it means

- `afr exec=both` / `exec=owner` with B executing ran only for D3D11 on Proton 9.0 (the only DXVK without device addresses), and
  only with the diagnostic build.
- Destroy-time totals exist only for the Proton 9.0 runs made after the programs started releasing their objects (9.2); the
  Experimental runs and the first Proton 9.0 runs have per-frame lines only (`AFR_FRAME`, `AFR_VERIFY`, `AFR_DEP_FEND`).
- 32-bit programs, D3D9 / D3D10, DXVK's transfer queue (the 5080 has transfer-only family 1; `d3d11_tri` does no uploads after
  start), GPU-bound timing (every run is CPU-bound at 256x256), and a game.
- Order of work for a real Proton game on an NVIDIA card: defect 1 first (nothing runs without it), then defect 2 (no totals at
  exit), then the dma-buf import fallback.

### 9.5 Repeating

On the machine (a desktop session; WDB_GPU_A is the card's PCI address):

    cmake -S wdb -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo && ninja -C build
    wdb/scripts/run_translate_hw.sh --layer build/libVkLayer_wdb_afr.so --out runs-translate --gpu 0000:01:00.0 \
        --protons "p9 exp ge" --lock ~/wdb-test/.gpu.lock --timeout 60

`runs-translate/summary.txt` has one block per run (result line, the layer's key lines, the WARN / ERROR count);
`runs-translate/runs/<proton>/<program>/<config>/` the full logs. A crashing run (9.1) times out and reports `no result line`.
