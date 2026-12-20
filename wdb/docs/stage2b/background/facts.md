# The tester's machine: hardware and driver facts for AFR

Source: Stage 1 run `stage1-tester-pc-20261117-125000` (kit 46c7a4c, started 2026-11-17T19:50Z), unpacked under
`/private/tmp/claude-501/-Users-user-Desktop-ClaudeCode-meat3/60397887-f38c-47ba-a0a4-15b40ba3b43e/scratchpad/tester-stage1/stage1-tester-pc-20261117-125000`
(called RUN below). Layer source read: meat3 `wdb/` (same code as 46c7a4c) and `wdb/docs/AFR.md` sections 1, 2, 6, 11.
Tags: [LOG] proven by a log line quoted here; [CODE] proven by reading the layer source; [DERIVED] my arithmetic;
[HYP] not proven. No repository was modified; nothing was run.

## 1. Platform

| Fact | Value | Proof |
|---|---|---|
| dGPU (device A) | AMD Radeon RX 9070 XT (RADV GFX1201), 0000:03:00.0, 1002:7550, type DISCRETE, renderD128 (226:128), card1 (226:1), boot_vga=1 | [LOG] `MIRROR_ICD_DIAG device side=A name="AMD Radeon RX 9070 XT (RADV GFX1201)" vendor=0x1002 device=0x7550 type=2` and `ids side=A ... bdf=0000:03:00.0 drm_primary=226:1 drm_render=226:128` (RUN/vkcheck-host/mirror-lines.txt) |
| iGPU | AMD Ryzen 7 9800X3D (RADV RAPHAEL_MENDOCINO), 0000:74:00.0, 1002:13c0, type INTEGRATED, renderD129, card0, boot_vga=0, 2 GiB VRAM carve-out | [LOG] `MIRROR_CHAOS ... b=AMD_Ryzen_7_9800X3D_8-Core_Processor_(RADV_RAPHAEL_MENDOCINO),0000:74:00.0,0x13c0,integrated`; `hud-fixtures/0000:74:00.0/mem_info_vram_total` = 2147483648; summary.txt `igpu present: 0000:74:00.0 (vram 2147483648, by bridge)` |
| Driver | RADV, driverID=3 (MESA_RADV), driverName "radv", driverInfo "Mesa 26.2.4-arch1.1", driverVersion 0x6802004, device apiVersion 1.4.354, conformance 1.4.5.3, loader instance 1.4.363 | [LOG] `MIRROR_ICD_DIAG device side=A ... api=1.4.354 driverVersion=0x6802004 driverID=3 driverName="radv" driverInfo="Mesa 26.2.4-arch1.1"`; chaos_report/vulkaninfo-summary.txt |
| ICD binary | `/usr/lib/libvulkan_radeon.so`, iface=7, build_id ef8fecd5278b8dae9fcb12609d5e5dc52651c01b, icds_loaded=3 | [LOG] `MIRROR_ICD path=/usr/lib/libvulkan_radeon.so iface=7 selected=1:1 b_bdf=0000:03:00.0 match=ok` |
| Kernel | 7.2.9-1-MANJARO (PREEMPT_DYNAMIC, 2026-10-03), Manjaro, KDE | [LOG] recon.txt `Linux tester-pc 7.2.9-1-MANJARO`; `MIRROR_DIRTY ... kernel=7.2.9-1-MANJARO` |
| Kernel cmdline | `amdgpu.ppfeaturemask=0xffffffff acpi_enforce_resources=lax apparmor=1`; dmesg not readable (dmesg_restrict, no sudo), journal empty | [LOG] recon.txt `BOOT_IMAGE=...`; step-kernel.log |
| Session | Wayland: `XDG_SESSION_TYPE=wayland WAYLAND_DISPLAY=wayland-0 DISPLAY=:0 XDG_CURRENT_DESKTOP=KDE`. vkcube runs native Wayland (`Selected WSI platform: wayland`); wdb_smoke windowed runs use an xcb surface (XWayland) | [LOG] recon/display-summary.txt; vkcube-mirror/vkcube.out; `swapchain: 2560x2 format=44 images=4 surface=xcb` in smoke-mirror-win/stdout.txt |
| Displays | 3 monitors, all 2560x1440, all wired to the dGPU (card1): DP-2 @164.99-165.08 Hz VRR=Automatic, DP-3 @74.89-74.97 Hz VRR=Automatic, HDMI-A-1 @74.89-74.97 Hz VRR=Never. The iGPU (card0) has DP-4/5/6, HDMI-A-2 all disconnected. | [LOG] display-summary.txt; recon.txt lines 1221-1230 |
| PCIe / BARs | A: 32 GT/s x16 (PCIe 5.0), bar0=16384 MiB (Resizable BAR is active, whole VRAM CPU-visible), bar2=256 MiB, IOMMU group 16 type `identity`. iGPU: 16 GT/s x16 (internal), bar0=256 MiB, bar2=2 MiB, IOMMU group 34 type `identity`. The HUD's `link=x16@2.5` is the idle (downclocked) link state, not the capability. | [LOG] layer line `pci: 0000:03:00.0 1002:7550 boot_vga=1 link=32.0 GT/s PCIe x16 ... bar0=16384MiB bar2=256MiB`; recon.txt 495-530 |
| VRAM | A: 17095983104 B heap (16304 MiB); iGPU: 2 GiB dedicated | [LOG] `memheap idx=1 A=17095983104/0x1`; hud-fixtures |
| Kit config | gpu_mode single, `WDB_GPU_A=0000:03:00.0`, `AMD_VULKAN_ICD=RADV`, MangoHud + Steam overlay + fossilize + vkBasalt + Mesa anti_lag layers are all installed implicit layers next to VK_LAYER_WDB_afr | [LOG] summary.txt; vkcheck.out loader dump |

## 2. Memory types and the layer's class (A and B are the same card, identical tables)

[LOG] `MIRROR_ICD_DIAG memtype idx=N A=<flags>/h<heap>/<hex> B=...` (identical A and B for 0-6), `memheap idx=0 A=32395735040/0x0`,
`memheap idx=1 A=17095983104/0x1`. Class from `classify_mem` in `src/layer/mirror/memory.h:98` [CODE]
(not host visible -> device; host visible and HOST_CACHED -> readback; refusing flags -> refused; else upload).

| idx | flags | heap | class | note |
|---|---|---|---|---|
| 0, 1 | DEVICE_LOCAL (0x1) | 1 (15.9 GiB VRAM) | device | |
| 2 | HOST_VISIBLE\|HOST_COHERENT (0x6) | 0 (30.2 GiB system, not device-local) | upload | uncached/write-combined system memory: the D3D12 UPLOAD heap |
| 3, 4 | DEVICE_LOCAL\|HOST_VISIBLE\|HOST_COHERENT (0x7) | 1 | upload | ReBAR window into VRAM (bar0=16 GiB). The layer classes it upload, so CPU writes into it are shadowed/shared |
| 5, 6 | HOST_VISIBLE\|HOST_COHERENT\|HOST_CACHED (0xe) | 0 | readback | the vkd3d-proton readback heap; A mapped directly, B's copy private and stale |

No type carries DEVICE_COHERENT/UNCACHED_AMD, so nothing is `refused` on the 9070 XT [LOG: no MIRROR_MEM_REFUSE in any layer log; `refused_allocs=0`].
Every type is HOST_COHERENT, so no flush/invalidate is needed for the handover staging buffers (AFR.md 6.3 step 3 "if not coherent" never fires here) [LOG+CODE].
Budget (`WDB_BUDGET_PCT=50` default in the vkcube run): `MIRROR_BUDGET src=props pct=50 same_device=1 h0_size=16197867520 h1_size=8547991552` [LOG] (a same-card B shares the card: each device sees half).
Limits: `nonCoherentAtomSize=64`, `maxMemoryAllocationCount=4294967295`, `minImportedHostPointerAlignment=4096` [LOG: vulkaninfo JSON].
Pitfall for AFR's staging-buffer choice: a B staging buffer in "prefer HOST_CACHED" resolves to types 5/6 (readback class on A's table; the handover is B-private so the class does not matter, but the *layer's own* classifier would call the same type readback if the application ever saw it) [CODE].

## 3. Probes and what they mean for a two-devices-on-one-card AFR test

[LOG] `MIRROR_ICD_DIAG probe` and `MIRROR_TOPOLOGY` (identical for host and pressure-vessel; vkcheck-host and vkcheck-pv):

| Probe | Result | Line |
|---|---|---|
| hostptr | **yes** | `probe name=hostptr result=yes/VK_SUCCESS note="import + mapped pattern verified on A and B"` |
| dmabuf | **yes** | `probe name=dmabuf result=yes/VK_SUCCESS note="export on A, import on B, mapped pattern verified"` (this probes a buffer, not an image) |
| bda_replay | **no** | `result=no/VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS vk=-1000257000 note="opaque=0xffffbfffffbc0000 a_addr=0xffffbfffffbc0000 b_addr=0x0"` |
| va_overlap | unknown (inconclusive) | `a0=0xffff800100040000 b0=0xffff800100840000 overlaps=0 (no overlap: inconclusive)` |

Topology: `topology=SameShared same_physical=1 bda_replay_b=no vm_isolated=no vm_basis=replay same_render_node=1 new_render_fds=0 hetero=0 host_rung=dmabuf` [LOG].
Meaning:
- Both logical devices are on one card, one kernel VM (same render node 226:128, one amdgpu context namespace), so a "second device" shares VRAM and the GPU engine with A. AFR here can test correctness (proxies, ownership, handover, sync) but **cannot show a speed-up**: A and B contend for the same graphics queue hardware. [LOG+reasoning]
- hostptr and dmabuf both work between the two devices, so the host transport (AFR A9) and the later dma-buf transport can both be tested on this one card. A dma-buf import for a *buffer* is proven; an *image* import (needs VK_EXT_image_drm_format_modifier, present on both devices, and a modifier both agree on) is not exercised yet [HYP].
- BDA capture/replay does not give B the same address (b_addr=0x0): B cannot reproduce A's device addresses, so BDA-using applications get wrong results on B. In `auto` the layer then picks `b_exec=record_only` whenever the app enables bufferDeviceAddress: `smoke-mirror-win` shows `app_bda=1 b_exec=record_only b_exec_forced=auto host_rung=direct_a` [LOG]. AFR.md A10 requires `b_exec==Full`, so **AFR is off by construction for vkd3d-proton games (Darktide) unless `WDB_TEST_B_EXEC=full` is forced**, and then BDA shader writes are wrong on B (AFR.md 11.3). Forced full works mechanically: `smoke-mirror-full-win` shows `app_bda=1 b_exec=full b_exec_forced=full host_rung=dmabuf`, `b_failures=0 degrade_events=0` [LOG].
- Host-rung ceiling is dmabuf on the real card (`host_rung_ceiling=dmabuf basis=dmabuf_probe`) [LOG]; with `b_exec=record_only` it drops to `direct_a`; with an API 1.0 app it falls back to `shadow` (section 4).
- Dirty-page backend `uffd_async` is selected and works on kernel 7.2.9 (`MIRROR_DIRTY backend=uffd_async requested=auto as_requested=1 flavour=usermode page_size=4096`). The standalone shadow_uffd tests fail (host 11 of 15, pv 13 of 15, several with exit 134 `free(): invalid size`): outside this task's scope (other triage), but note that vkcheck-host and vkcheck-pv also exit 134 after the check completes, so process exit is not clean under the layer on this machine [LOG: summary.txt, step-vkcheck_*.log last line `free(): invalid size`].

## 4. Internal extensions (what the layer enables on both devices)

[CODE] `src/layer/mirror/device.cpp:155-166`: kInternal = {VK_KHR_external_memory, VK_KHR_external_memory_fd, VK_EXT_external_memory_dma_buf,
VK_KHR_external_semaphore, VK_KHR_external_semaphore_fd, VK_EXT_external_memory_host}; added on both devices only if both support them
**and only if the application's instance API version is >= 1.1** (`v11 = inst.api_version >= VK_API_VERSION_1_1`). `VK_KHR_external_fence` / `_fd` are not in the list.
VK_KHR_buffer_device_address is added only for 1.1 apps that lack core BDA.

[LOG] `MIRROR_DEVICE_CREATE ... internal_added=VK_KHR_external_memory,VK_KHR_external_memory_fd,VK_EXT_external_memory_dma_buf,VK_KHR_external_semaphore,VK_KHR_external_semaphore_fd,VK_EXT_external_memory_host` (every wdb_smoke run, api 1.1+; vkcheck adds `,VK_KHR_buffer_device_address`).

- **VK_KHR_external_semaphore_fd is present on both A and B** (the 9070 XT and the iGPU): [LOG] it is in `internal_added`, which is computed from `both(n)`, and in both `VP_VULKANINFO_*.json` extension lists. So a sync_fd *extension* exists on RADV 26.2.4. Whether the SYNC_FD *handle type* is supported for binary semaphores (VkExternalSemaphoreProperties.externalSemaphoreFeatures with export+import) is **not in any log** [HYP] (RADV does support it on syncobj-capable kernels; verify, section 8).
- **VK_KHR_external_fence_fd is present on both devices** [LOG: vulkaninfo JSON] but is not requested today [CODE]. Adding it needs a one-line change to kInternal.
- Also present on both: VK_KHR_timeline_semaphore (feature true), VK_EXT_image_drm_format_modifier, VK_EXT_physical_device_drm, VK_KHR_swapchain_mutable_format, VK_KHR_present_id/present_wait, VK_KHR_swapchain_maintenance1, VK_EXT_host_image_copy, VK_EXT_external_memory_acquire_unmodified [LOG: JSON].
- **API 1.0 applications get none of it.** vkcube creates its instance with apiVersion 1.0 (`MIRROR_INSTANCE ... api=1.0.0`) and the device line reads `MIRROR_DEVICE_CREATE exts_app=1 exts_requested=1 internal_added=- bda_app=0 bda_a=0 bda_replay=0 ext_host=0 ext_dmabuf=0`; consequently all four probes say `skipped ... not enabled on A and B`, `host_rung=shadow host_rung_basis=baseline` [LOG: vkcube-mirror/layer-vkcube-76083.log]. Anything built on dma-buf / sync_fd (Stage 2b) will silently not exist for such an app. vkd3d-proton and DXVK request 1.3+, so a real game is fine [reasoning].
- The instance side of the capabilities extensions exists on the host: VK_KHR_external_memory_capabilities, VK_KHR_external_semaphore_capabilities, VK_KHR_external_fence_capabilities, VK_KHR_get_physical_device_properties2 are all instance extensions [LOG: vulkaninfo-summary.txt].

## 5. Queue families (A and B identical)

[LOG] vulkaninfo JSON (both devices, `queueFamiliesProperties`):

| family | queues | flags | timestampValidBits |
|---|---|---|---|
| 0 | **1** | GRAPHICS, COMPUTE, TRANSFER, SPARSE_BINDING | 64 |
| 1 | 4 | COMPUTE, TRANSFER, SPARSE_BINDING (async compute) | 64 |
| 2 | 1 | VIDEO_DECODE | 64 on 9070 XT, **0 on iGPU** |
| 3 | 1 | VIDEO_ENCODE | 64 |
| 4 | 1 | SPARSE_BINDING | 0 |

- **Family 0 presents.** Every HUD_SWAPCHAIN line says `family=0` (vkcube, smoke, hud-pv) [LOG].
- Family 0 has exactly one queue. The layer's A-side handover copy-in runs on the application's present queue (AFR.md 6.3 step 4), so it serialises with the application's own graphics work on that single queue, and B's graphics work on the same card shares the same engine [CODE+LOG].
- A transfer-only family does not exist; family 1 (compute+transfer, 4 queues) is the only candidate for an async copy queue [LOG].
- The 9070 XT also exposes `VK_KHR_unified_image_layouts` (the iGPU does not); AFR.md 11.6 plans to hide it [LOG: CHAOS_DIFF kind=ext].

## 6. Swapchains seen (formats, extents, counts, usage, modes)

| Run | Format | Colour space | Extent | Images | Usage requested by app | Layer added | Mode | Family | Present mode | Source |
|---|---|---|---|---|---|---|---|---|---|---|
| vkcube (Wayland) | **A2R10G10B10_UNORM_PACK32** (4 B/texel) | SRGB_NONLINEAR | 500x500 | 3 | not logged (COLOR_ATTACHMENT present: `usage_added=0`) | nothing | unorm | 0 | not logged; fps tracks the 165 Hz monitor so FIFO-like | [LOG] `HUD_SWAPCHAIN dev=D0 sc=0x56360570bba0 format=VK_FORMAT_A2R10G10B10_UNORM_PACK32 cs=VK_COLOR_SPACE_SRGB_NONLINEAR_KHR extent=500x500 images=3 usage_added=0 mode=unorm family=0` (a second, identically shaped swapchain `sc=0x5636058c55a0` appears 22 ms later) |
| wdb_smoke windowed, plain/recon/mirror/full, host and pressure-vessel (xcb) | B8G8R8A8_UNORM (4 B/texel) | SRGB_NONLINEAR | **2560x2** | 4 | `IMAGE_USAGE_TRANSFER_DST` only | `COLOR_ATTACHMENT` by the HUD (`usage_added=1`) | unorm | 0 | FIFO_KHR (`PRESENT_TIMING ... present_mode=FIFO_KHR median_ms=13.25 hz=75.5`) | [LOG] `SWAPCHAIN_CREATE ... min_images=4 format=B8G8R8A8_UNORM extent=2560x2 usage=IMAGE_USAGE_TRANSFER_DST sharing=EXCLUSIVE ... alpha=COMPOSITE_ALPHA_OPAQUE_BIT_KHR present_mode=FIFO_KHR clipped=1` |

- `SURFACE_CAPS pd=PD0 api=caps res=SUCCESS current_extent=2560x2 min_extent=2560x2 max_extent=2560x2 min_images=3 max_images=0` [LOG: smoke-plain-win/layer-wdb_smoke-73306.log]. The 2560x2 height is the XWayland/xcb surface's current extent (min=max, so it is the surface, not the smoke program's choice); do not treat it as a real resolution. It is a degenerate case worth keeping as a regression extent (2 rows).
- **Texel sizes the handover must support: both are 4 bytes** (A2R10G10B10_UNORM_PACK32, B8G8R8A8_UNORM). `afr_present.cpp:768` rejects compressed, multiplane, depth/stencil and non-1 texels-per-block formats and turns AFR off with `Format`, so both seen formats pass [CODE]. A game on Wayland/Proton may also ask for A2B10G10R10, R16G16B16A16_SFLOAT (HDR) or B8G8R8A8_SRGB: all of these have TRANSFER_SRC and TRANSFER_DST in optimalTilingFeatures on both GPUs [LOG: JSON `formats`], texel 4 or 8 B [reasoning].
- **supportedUsageFlags is not printed by any log.** The layer's recon prints SURFACE_CAPS without it, and the HUD comment says COLOR_ATTACHMENT "always" is supported [CODE: hud/render.cpp:610]. Indirect evidence: the smoke swapchain was created successfully with `usage=TRANSFER_DST|COLOR_ATTACHMENT` (TRANSFER_DST requested, COLOR_ATTACHMENT added) on RADV/xcb, so **TRANSFER_DST is accepted on the xcb surface** [LOG]. **TRANSFER_SRC is never requested anywhere** and is therefore unknown for both xcb and Wayland [HYP]. For vkcube/Wayland even TRANSFER_DST is untested.
- Format-level support (not the surface's): TRANSFER_SRC|TRANSFER_DST|COLOR_ATTACHMENT|BLIT|SAMPLED all present for the formats above on both GPUs [LOG].
- AFR.md 6.1 adds TRANSFER_DST only when supported (via A's `GetPhysicalDeviceSurfaceCapabilitiesKHR`) and `turn_off(Usage)` otherwise; the proxy on B (not the swapchain image) carries TRANSFER_SRC, so only TRANSFER_DST on the *swapchain* image matters for the host-transport handover [CODE].
- Image count: smoke 4 (= its own min_images=4; surface min 3, max unbounded), vkcube 3 [LOG]. Per-image proxy memory at 2560x1440x4 B = 14.75 MB x 3-4 images = 44-59 MB per swapchain on B, plus two staging buffers of 14.75 MB [DERIVED].
- Host-transport bandwidth at the monitor rates: 2560x1440x4 B = 14,745,600 B/frame; at 165 Hz that is about 2.4 GB/s per hop (B->staging, memcpy, staging->A), at 75 Hz about 1.1 GB/s [DERIVED]. No log measures it.

## 7. vkcube under mirror, b_exec=full (RUN/vkcube-mirror)

[LOG] `MIRROR_STATS why=destroy` (final), 4.8 s, 601 frames: `b_state=healthy b_exec=full record_only=0 a_submits=601 b_submits=1201 b_submits_sync_only=600 b_cmdbufs_dropped=0 b_waits_elided=600 b_consumes=600 drops_total=1824 drop_missing_on_B=624 drop_scope_suppressed=1200 drop_shared_host_dst=0 (all other drop_* = 0) wait_slices=1212 wait_timeouts=0 b_failures=0 degrade_events=0 b_calls_after_degrade=0 device_lost_a=0 device_lost_b=0 b_lag_samples=608 b_lag_p50_us=2 b_lag_p99_us=2 b_lag_max_us=131`.
Periodic lines: b_lag_p99_us 131, 128, 8, 8, 4, 2 (first second is warm-up). `MIRROR_MEM_TOTAL` shows 666 dirty pages, 0 flushes, `b_map_failures=0 scan_failures=0 refused_allocs=0`. `MIRROR_REFLECT modules=2 failed=0`. fps 80.7, 74.9, 98.5, 165.0, 165.1 in the HUD (the first seconds are the compositor settling to the 165 Hz monitor).
- **No `MIRROR_ASSERT`, no `MIRROR_B_DEGRADED`/degrade line, no `MIRROR_LEAK` in any layer log of the run** (grep over all `layer-*.log`; the only ERROR-level lines are the intended `MIRROR_FALLBACK chaos_report_only` and `MIRROR_ISOLATE ... fallback reason=no_slot` lines) [LOG].
- Reading the numbers [CODE: MIRROR_LOG_FORMAT.md lines 359-370]: per frame A makes 1 submit and B 2: one real submit with a command buffer (`b_cmdbufs_dropped=0`: nothing was left out of B's submit) and one sync-only "consume" submit for the present semaphore (`b_submits_sync_only=600`, `b_consumes=600`). `b_waits_elided=600` is the swapchain acquire semaphore that only exists on A. **What B ran is not the draw**: the swapchain image exists on A only, so its views, framebuffers and render scopes are `missing_on_B` (1.04/frame) and `scope_suppressed` (2/frame); the cube's render pass is therefore suppressed on B. That B accepted 600 real submits on RADV with no failure, lag p99 of 2-8 us (steady state) and no device loss proves submission/sync/queue plumbing on B on real hardware; it does **not** prove B rendered anything visible. Proxies (AFR) are exactly what changes that. `shadow_gpu_writes=0` throughout.
- The forced-full smoke runs add evidence for B executing real work on RADV: `smoke-mirror-full` (non-windowed, b_exec=full, 17 scenario processes) have `b_cmdbufs_dropped=0 b_failures=0 degrade_events=0` per process, e.g. 288 submits and p99 lag 128 us in the churn scenario [LOG: smoke-mirror-full/layer-wdb_smoke-72398.log]; `smoke-mirror-full-win` present run: `a_submits=60 b_submits=120 b_cmdbufs_dropped=0 drops_total=180 b_lag_p99_us=16` [LOG]. Their pass/fail is the program's own: timeline and queries fail identically with no layer at all (`smoke-plain`: `timeline semaphores: 1 of 16400 checks mismatched`, `queries: 4 of 47 checks mismatched`), so those two failures are baseline RADV/smoke behaviour, not the layer [LOG].
- Default (auto) mirror for the same smoke binary is `b_exec=record_only` (BDA app), where B's commands are not submitted at all (`b_cmdbufs_dropped == a_submits`) [LOG: smoke-mirror-win].

## 8. HUD present-path cost

[LOG] `HUD_LAYER ... present_cpu_p50_us / p99 / present_submit_p50_us / p99` (the cost of the layer's present hook with the compact HUD on; "submit" is the driver's vkQueueSubmit for the HUD pass alone):

| Run | present_cpu p50 / p99 | submit p50 / p99 | fps |
|---|---|---|---|
| vkcube, last sample | 5.0 / 10.8 us | 4.3 / 8.6 us | 165.1 |
| vkcube, other samples | 5.0-6.0 / 10.1-22.6 us | 4.2-5.1 / 7.5-17.0 us | 75-165 |
| hud-pv (pressure-vessel, xcb, 2560x2) | 6.4 / 18.2 us | 5.5 / 17.1 us | 61.4 |

So the HUD's extra queue submit in the present path costs about 4-6 us of CPU, p99 under 25 us; the layer's own present work is a few microseconds, on a path whose budget is 6 ms at 165 Hz [LOG+DERIVED]. This says nothing about GPU time and nothing about the handover (which blocks on B's fence and copies 14.7 MB). HUD GPU sources all work on the 9070 XT (gpu_metrics v1_3, 120 bytes; fdinfo; hwmon edge/junction/mem/power/fan; `unavailable: none`); the iGPU's gpu_metrics is v2_1 [LOG: hud-fixtures, hud-pv]. `HUD_DEVICE ... a_bdf=0000:03:00.0 b_bdf=0000:03:00.0 via=mirror_identity same_device=1`: with one card the B counters are copies of A's (`proc_src==A`), so HUD cannot separate A's and B's load here [LOG].

## 9. Pressure-vessel (Proton) vs host

| | host | pressure-vessel (sniper) |
|---|---|---|
| ICD path seen by the layer | `/usr/lib/libvulkan_radeon.so` | `/usr/lib/pressure-vessel/overrides/lib/x86_64-linux-gnu/libvulkan_radeon.so` (the loader log shows it resolving to `/run/host/usr/lib/libvulkan_radeon.so`) |
| ICD build_id | ef8fecd5278b8dae9fcb12609d5e5dc52651c01b | identical: the container uses the host's Mesa, not the runtime's |
| Runtime | n/a | `/home/user/.local/share/Steam/steamapps/common/SteamLinuxRuntime_sniper`, `home_shared=yes`, `kit_visible=yes` (layer and logs reachable from inside) |
| Probes, topology, host_rung, dirty backend | hostptr yes, dmabuf yes, bda_replay no, SameShared, host_rung=dmabuf, uffd_async | **identical in every field** [LOG: summary.txt "RADV-sensitive outcomes", vkcheck-host vs vkcheck-pv] |
| hud-pv swapchain | n/a | B8G8R8A8_UNORM 2560x2 images=4 usage_added=1 (same as host smoke) |
| shadow_uffd tests | 11 of 15 failed | 13 of 15 failed (both with several exit 134 aborts) |

Conclusion: the container does not change the Vulkan-visible hardware facts. The difference that remains is in the process (aborts, shadow_uffd) rather than in the driver: the AFR-relevant facts (probes, memory types, extensions) can be taken from the host runs [LOG].

## 10. Chaos report: 9070 XT (A) vs iGPU (B)

[LOG] `MIRROR_CHAOS a=...(RADV_GFX1201),0000:03:00.0,0x7550,discrete b=...(RADV_RAPHAEL_MENDOCINO),0000:74:00.0,0x13c0,integrated diff=deviceID(0x7550!=0x13c0),memory(types=7/11,heaps=2/2),limit:maxImageDimension2D(32768!=16384),limit:maxImageDimension3D(16384!=8192) policy=report`;
`CHAOS_DIFF_SUMMARY exts=6 features=16 queues=1 mem_types=4 heaps=2 limits=2 formats=0`; then `MIRROR_FALLBACK action=pass_through reason=chaos_report_only ... chaos C2-C5 (memory type, queue and feature maps) are not implemented, B does not execute` (3 identical runs).
**With the iGPU as B the layer never creates B** (`hetero = match != "ok"`, `icd.cpp:902`; `chaos_after_bring_up` ends a hetero B, `chaos.cpp:434`; AFR.md A10 "B not hetero") [CODE+LOG]. The table is what would still have to be mapped.

| Difference | A (9070 XT) / B (iGPU) | What it would block if the iGPU were B |
|---|---|---|
| deviceID / type | 0x7550 discrete / 0x13c0 integrated | Marks the pair hetero: B is refused outright today. Pipeline caches, shader-module identifiers, `shaderBinaryUUID`, pipelineCacheUUID differ: nothing can be shared byte-for-byte between the two |
| Memory types | A 7 types / B 11 types: B has extra type7 `DEVICE_LOCAL`/h1, type8 `HV\|HC`/h0, type9 `DL\|HV\|HC`/h1, type10 `HV\|HC\|HCH`/h0 (types 0-6 have identical flags and heap indices) | The layer replays A's `memoryTypeIndex` on B verbatim, which is only valid when the tables match. Index 7-10 do not exist on A; indices 0-6 happen to agree in flags, but a type-chosen-by-`memoryTypeBits` on B can exclude the index A used. Needs the C2 memory-type map |
| Heaps | heap0 32395735040 / 11514404864 (non-DL), heap1 17095983104 / 23028813824 (DL); both flagged `0x1` for heap1 | B's "device local" heap is a 21.4 GiB window of system memory (the iGPU has 2 GiB carve-out): budget logic that assumes B's heap1 is VRAM-sized or fast is wrong; B would be slower and use shared RAM [LOG+reasoning] |
| maxImageDimension2D | 32768 / 16384 | A swapchain/proxy larger than 16384 px cannot exist on B; irrelevant at 2560x1440 |
| maxImageDimension3D | 16384 / 8192 | Only for 3D images wider than 8192 |
| Extensions only on A | VK_KHR_cooperative_matrix, VK_KHR_shader_bfloat16, VK_KHR_unified_image_layouts, VK_KHR_video_encode_av1, VK_EXT_shader_float8, VK_EXT_shader_split_barrier | An app that enables any of them on A: mirrored `vkCreateDevice` to B fails (extension not present) unless filtered. `unified_image_layouts` matters to AFR specifically (AFR.md 11.6 hides it) |
| Features only on A | CooperativeMatrix, ShaderBfloat16, ShaderFloat8, ShaderSplitBarrier, UnifiedImageLayouts, VideoEncodeAV1, ShaderAtomicFloat (buffer/image/sparse Float32AtomicAdd), ShaderMixedFloatDotProductVALVE (BFloat16Acc, Float16AccFloat16, Float8AccFloat32) | Chain structures the app fills for A would enable features B lacks: `vkCreateDevice` on B fails or shaders using them (FSR/ML upscalers, atomics) cannot run on B |
| Features only on B | CoherentMemoryFeaturesAMD, ImageCompressionControl(+Swapchain)EXT, PerformanceQueryFeaturesKHR | Harmless for A-driven chains (B has more), but `PerformanceQuery` is 2 on B vs n/a on A: a feature map must not turn them on |
| Queue families | `family2.timestampValidBits` 64 vs 0 (video decode) | Only timestamp queries on the video-decode family; no impact on graphics family 0 (all other families equal) |
| BDA capture/replay | both 1 | Not a difference per se (`CHAOS_DIFF kind=bda_replay a=1 b=1`), but on two different VMs replay would be needed and works only on matching address space [CODE] |
| Handover paths | iGPU displays nothing, is PCIe-internal (16 GT/s) and shares system RAM | dma-buf between two different GPUs needs matching modifiers and a system-memory (GTT) placement: the VRAM-to-VRAM path of a same-card test does not exist |

Formats: `formats=0` differences in the checked list [LOG]. Not covered by the report and still unknown: image-format properties for the swapchain formats on the iGPU as a dma-buf import target with modifiers [HYP].
iGPU facts of use: gpu_metrics v2_1, `VK_KHR_external_semaphore_fd`, `VK_KHR_external_fence_fd`, `VK_EXT_external_memory_dma_buf`, `VK_EXT_image_drm_format_modifier`, `VK_EXT_external_memory_host` (min align 4096) all present, queue families 0-3 same as A [LOG: JSON].

## 11. Safe to assume on this machine

1. A is the RX 9070 XT (RADV, Mesa 26.2.4-arch1.1, Vulkan 1.4.354), kernel 7.2.9 Manjaro, Wayland/KDE with XWayland, three 2560x1440 monitors (165/75/75 Hz) all on the dGPU. The iGPU is enabled but drives nothing.
2. Host and pressure-vessel see the same ICD binary (build_id ef8fecd5...) and give identical probe results; one set of hardware facts serves both.
3. A second logical device on the same card works as B (`b_exec=full` forced: 0 failures, 0 degrade events, p99 lag a few microseconds in steady state). Topology is SameShared, one VM, same render node: no speed-up is possible, a handover test is.
4. hostptr import and dma-buf buffer export/import between the two devices both work (dmabuf host_rung available) when the app is API 1.1+.
5. VK_KHR_external_semaphore_fd, VK_KHR_external_fence_fd, VK_KHR_timeline_semaphore, VK_EXT_image_drm_format_modifier, VK_EXT_external_memory_dma_buf are advertised by both devices; only the first (plus memory_fd/dma_buf/host) is enabled by the layer.
6. Memory: every host-visible type is HOST_COHERENT (no flush/invalidate on staging buffers); host-visible memory types 2,3,4 are upload class, 5,6 readback, 0,1 device; Resizable BAR is on (types 3/4 are CPU-visible VRAM, 16 GiB).
7. Present is on queue family 0, which has a single queue; swapchain formats seen are 4-byte (A2R10G10B10_UNORM_PACK32, B8G8R8A8_UNORM), 3-4 images, SRGB_NONLINEAR, FIFO.
8. All formats seen (and A2B10G10R10, RGBA16F, BGRA8_SRGB) have TRANSFER_SRC and TRANSFER_DST format features on both GPUs; the swapchain created with TRANSFER_DST|COLOR_ATTACHMENT succeeded on the xcb surface.
9. `WDB_MODE=mirror` with a BDA-enabling app defaults to `b_exec=record_only`: AFR would be OFF (A10) until `WDB_TEST_B_EXEC=full` is set; BDA results on B are wrong anyway (replay fails, b_addr=0x0).
10. The iGPU cannot be B today (hetero, B never created). The present path costs the layer 4-6 us CPU per present (HUD on).
11. Baseline smoke failures `timeline` (1 of 16400) and `queries` (4 of 47) happen with no layer at all; they are not AFR regressions.

## 12. Still unknown, with the cheapest way to find out

| Unknown | Cheapest way |
|---|---|
| Surface `supportedUsageFlags` (is TRANSFER_DST / TRANSFER_SRC allowed) on the **Wayland** surface and for 1440p | Run `vulkaninfo` (the kit already runs it; `--show-formats` is not needed) on Wayland and read `supportedUsageFlags` under "Surface Capabilities", or add `supportedUsageFlags` to the layer's `AFR_SWAPCHAIN`/`SURFACE_CAPS` log. A one-line addition, then a vkcube run |
| Is SYNC_FD a supported handle type for binary semaphores on RADV (export and import), and for timeline? | `vulkaninfo` does not print it. Add a probe next to the dma-buf probe: `vkGetPhysicalDeviceExternalSemaphoreProperties` with `HANDLE_TYPE_SYNC_FD` (and `_OPAQUE_FD`) on both devices, log `externalSemaphoreFeatures`. Same for `vkGetPhysicalDeviceExternalFenceProperties` |
| Does dma-buf work for **images** (with modifiers) A<->B on the same card, and which modifiers | New probe: create a linear / modifier image on A with `VkExternalMemoryImageCreateInfo`, export, import on B, copy; log `VkImageDrmFormatModifierPropertiesEXT` and `vkGetPhysicalDeviceImageFormatProperties2` external features |
| Actual handover cost (host transport) at 2560x1440, and whether B-owned frames stall A's single graphics queue | Run the AFR host-transport bench once built (`AFR_FRAME wait_us/copy_us/total_us` at DEBUG) with vkcube forced to API 1.1 or any 1.1+ app; compare against the arithmetic in section 6 |
| Behaviour of the proxy layout `PRESENT_SRC_KHR` on B (AFR.md A8: "RADV treats it as a read layout") | The first AFR run under `WDB_AFR_EXEC=both` with `WDB_AFR_VERIFY=1` on RADV, check `AFR_VERIFY result=ok`. No log yet |
| What a real game (Darktide via vkd3d-proton) needs: swapchain format (likely A2B10G10R10 or B8G8R8A8 UNORM/SRGB, maybe HDR), image count, whether it enables BDA (certain: yes) | The M0/M1 logs from the manual Darktide sessions (`m0-budget50`, `m1-mirror`, etc.) in the RUN directory are empty/not run; the tester needs to run them (step M1 in NEXT_STEPS.txt) and read `SWAPCHAIN_CREATE` / `HUD_SWAPCHAIN` |
| Present mode and image count on the Wayland surface for a real game, VRR interaction | Same Darktide M1 run; HUD_SWAPCHAIN does not print present mode, `SWAPCHAIN_CREATE` (recon) does |
| Whether the aborts (`free(): invalid size`, exit 134 in vkcheck host/pv and several shadow_uffd runs) affect a long AFR run, and whether they come from the layer's unload or from MangoHud/other layers | Another triage has this; cheapest probe: rerun `vkcheck` with `DISABLE_MANGOHUD=1 MANGOHUD=0` and with `WDB_DISABLE=1`; under ASan on the lavapipe container |
| Whether B's real draws on RADV are numerically right (vkcube proves only submission, since the swapchain render pass is suppressed on B) | Needs the proxy path (AFR E3) with `WDB_AFR_VERIFY=1`, or `wdb_smoke` render scenarios with `WDB_VERIFY=1` against the forced-full runs (their pass results are already ok) |
| Whether Linux fence/semaphore sync is fast enough between two devices of the same card (any cross-device implicit sync issue) | Measure `wait_us` of the first working handover; same-VM, same-engine so the cost should be near zero [HYP] |
| iGPU as B: dma-buf to a different GPU, performance, and format modifiers | Not testable before C2-C5; the chaos report gives the difference list only. Cheapest: `vulkaninfo --json=1` already collected; a probe run with `WDB_GPU_B` after the hetero maps exist |
| Resizable BAR and `bar0=16384MiB` on A, but PCIe `LnkSta`/ACS details were unprivileged | `sudo lspci -vvv -s 03:00.0` once (not needed for AFR) |
