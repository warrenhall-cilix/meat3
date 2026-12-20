# Cross-GPU transfer for WDB Stage 2 (AFR): mechanics and cost

Angle: moving one backbuffer per B-frame from device B to device A, and ordering the two devices, on Linux with
RADV on two RX 9070 XT (Navi 48, GFX12), with lavapipe as the test target.

Marking: **[V]** = read in a primary source in this session (cited). **[I]** = my inference from those sources.
**[U]** = not confirmed; collected in section 7.

Sources pinned for this report:

- Mesa `main` at `01638af585b55e2119c3ed91c8b45205032694df` (27.0.0-devel, 2026-11-17), plus tags `mesa-25.0.7`
  (`742a20f4`), `mesa-25.2.0`, `mesa-25.3.0`, `mesa-26.0.0`, `mesa-26.1.2`. Cited as `mesa:<path>:<line>`
  (browse: `https://gitlab.freedesktop.org/mesa/mesa/-/blob/01638af585b55e2119c3ed91c8b45205032694df/<path>`).
- Linux `master` at `666539eecdf4db623f5e3c3e55cf9f2dfad24aa4` (2026-11-17). Cited as `linux:<path>:<line>`
  (browse: `https://git.kernel.org/pub/scm/linux/kernel/git/torvalds/linux.git/tree/<path>`).
- Vulkan reference pages, `https://registry.khronos.org/vulkan/specs/latest/man/html/<name>.html`.
- The project's own test image `wdb-mirror-lavapipe:72f3be6ed2` (debian:trixie, arm64, Docker Desktop), run in this
  session.
- Working copies of the files are under
  `/private/tmp/claude-501/-Users-user-Desktop-ClaudeCode-meat3/60397887-f38c-47ba-a0a4-15b40ba3b43e/scratchpad/research/`
  (`mesa/`, `dl/`, `spec/`).

## 1. Bottom line

1. The proven path is the one Mesa's own PRIME uses: B copies the image into a **linear VkBuffer whose memory is a
   dma-buf in system RAM (GTT)**, A imports the same dma-buf as a VkBuffer and copies it into the swapchain image.
   No CPU touches the pixels. Cost: two PCIe passes of the frame (B's link, then A's link).
2. True VRAM-to-VRAM peer-to-peer exists in amdgpu, but it is conditional (kernel config, ReBAR, no DCC flag on the
   buffer, exporter awake) and nobody in the consulted sources reports its throughput between two gaming cards. Treat
   it as an optimisation to probe for, never as a requirement.
3. Steady-state bandwidth is not the constraint for AFR (only every other frame crosses). **Added latency per B-frame
   is**: about 0.5 ms (1440p, 4 bytes/px, PCIe 5.0 x16 both) to about 5 ms (2160p, 4 bytes/px, PCIe 4.0 x8 both) for
   the two-pass path, and it doubles for 8 bytes/px formats. An x4 chipset slot makes 2160p unusable.
4. Ordering: binary semaphore on B exported as `SYNC_FD`, imported temporarily into a semaphore on A. RADV supports
   both ends. The export call can block (Mesa waits for the submit thread), so it must not run on an application
   thread without a bound.
5. The current test rig (lavapipe 25.0.7 in Docker Desktop) has **no** `VK_KHR_external_semaphore_fd`, **no**
   `VK_KHR_external_fence_fd`, **no** dma-buf export and no `/dev/udmabuf`. There the only working transports are
   `OPAQUE_FD` memory (memfd), host-pointer import, and a host-side wait relay. Stage 2 therefore needs a transport
   and a sync abstraction with at least two back ends each from day one.
6. One correction to `docs/DESIGN.md`: RADV does **not** accept `DMA_BUF` as a handle type on `VK_IMAGE_TILING_LINEAR`
   images (section 2.2).

## 2. Sharing memory between the two devices

### 2.1 What the spec allows across two physical devices

- [V] Handle-type compatibility: `OPAQUE_FD` memory requires `driverUUID` and `deviceUUID` to match; `DMA_BUF` and
  `HOST_ALLOCATION` have "No restriction" on both (`VkExternalMemoryHandleTypeFlagBits.html`, compatibility table).
  Two cards have different device UUIDs, so **`DMA_BUF` and `HOST_ALLOCATION` are the only in-spec memory handle types
  between A and B on real hardware**. `OPAQUE_FD` is in-spec only in same-device testing.
- [V] Import transfers ownership of the fd to the implementation; the same payload may be imported into several
  instances and several times (`VkImportMemoryFdInfoKHR.html`).
- [V] Host pointer import: "implementations may fail to import the same payload multiple times into a given physical
  device" (`VkImportMemoryHostPointerInfoEXT.html`). Relevant to same-device testing only.

### 2.2 What RADV exposes

- [V] Extensions: `KHR_external_memory_fd`, `EXT_external_memory_dma_buf`, `EXT_image_drm_format_modifier`,
  `EXT_queue_family_foreign` unconditional; `EXT_external_memory_host` when the kernel has userptr; `KHR_external_semaphore_fd`
  and `KHR_external_fence_fd` unconditional (`mesa:src/amd/vulkan/radv_physical_device.c:724-729, 875-877, 890, 927`).
- [V] **Buffers**: `OPAQUE_FD` and `DMA_BUF` are both exportable and importable and mutually compatible; no
  dedicated-only flag. `HOST_ALLOCATION` is import-only (`mesa:src/amd/vulkan/radv_formats.c:1558-1584`).
- [V] **Images**: `DMA_BUF` is accepted only when `tiling == VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT`; for any other
  tiling the external features are 0 and `vkGetPhysicalDeviceImageFormatProperties2` returns
  `VK_ERROR_FORMAT_NOT_SUPPORTED`. `OPAQUE_FD` is accepted for all tilings (dedicated-only unless LINEAR)
  (`mesa:src/amd/vulkan/radv_formats.c:1188-1203, 1318-1331`; identical in 25.0.7, `radv_formats.c:1099-1103`).
  Consequence: `DESIGN.md` "Add DMA_BUF to all buffers and to LINEAR images" is wrong for RADV images. A LINEAR-layout
  shared *image* must be created with `DRM_FORMAT_MODIFIER` tiling and modifier `DRM_FORMAT_MOD_LINEAR`.
- [V] Modifier images lose features: no DISJOINT, no host image transfer; DCC modifiers lose `STORAGE_IMAGE` in some
  cases (`mesa:src/amd/vulkan/radv_formats.c:646-689`).
- [V] Memory types (dedicated-VRAM card with full ReBAR): 0/1 VRAM `DEVICE_LOCAL` (no CPU access), 2 GTT write-combined
  `HOST_VISIBLE|HOST_COHERENT` (not device-local, not cached), 3/4 VRAM `DEVICE_LOCAL|HOST_VISIBLE|HOST_COHERENT`,
  5/6 GTT `HOST_VISIBLE|HOST_COHERENT|HOST_CACHED` (`mesa:src/amd/vulkan/radv_physical_device.c:518-577`; exact
  indices depend on which heaps exist).
- [V] Import ignores the capture/replay address and maps the BO at a fresh VA
  (`mesa:src/amd/vulkan/radv_device_memory.c:124-127`); already recorded in `DESIGN.md`. Irrelevant for the handover
  buffer (no BDA needed), so the dma-buf rung is available for it even though it is not for app memory.
- [V] Non-WSI allocations are created `AMDGPU_GEM_CREATE_EXPLICIT_SYNC`
  (`mesa:src/amd/vulkan/radv_device_memory.c:88-103`, `mesa:src/amd/vulkan/winsys/amdgpu/radv_amdgpu_bo.c:609-610`):
  B's own submits do not wait on anyone else's fences on that buffer.
- [V] On GFX12, RADV sets `RADEON_FLAG_GFX12_ALLOW_DCC` (kernel `AMDGPU_GEM_CREATE_GFX12_DCC`) on every VRAM,
  no-CPU-access allocation that is not an image with DCC disabled, i.e. **also on plain buffers in memory type 0**
  (`mesa:src/amd/vulkan/radv_device_memory.c:163-175`, `radv_amdgpu_bo.c:624-629`). This matters for P2P (2.4).

### 2.3 What the kernel does when amdgpu device A imports a dma-buf exported by amdgpu device B

- [V] The importer creates an SG-type BO limited to the GTT domain and attaches **dynamically** with
  `allow_peer2peer = true` (`linux:drivers/gpu/drm/amd/amdgpu/amdgpu_dma_buf.c:456-502, 586-589, 601-649`).
- [V] When the importer maps it, the exporter's BO is validated to **GTT (system pages)**, unless the attachment is
  peer-to-peer and the BO prefers VRAM, in which case VRAM is also allowed and the BO is marked CPU-access-required
  (`amdgpu_dma_buf.c:218-242`). In the GTT case the importer receives the system pages DMA-mapped for its own device
  (`:244-255`); in the VRAM case it receives bus addresses inside the exporter's BAR via `dma_map_resource`
  (`:257-268`, `linux:drivers/gpu/drm/amd/amdgpu/amdgpu_vram_mgr.c:715-731`).
- [V] The function comment states the baseline: "For now, simply pins it to the GTT domain, where it should be
  accessible by all DMA devices" (`amdgpu_dma_buf.c:210-212`). **Cross-card import without a CPU bounce therefore
  works by construction; the shared pages live in system RAM unless P2P engages.**
- [V] No ping-pong: once a BO has dma-buf attachments, the exporter's own command submission validates it to
  `allowed_domains` rather than pulling it back to its preferred VRAM
  (`linux:drivers/gpu/drm/amd/amdgpu/amdgpu_cs.c:847-866`).
- [V] The importer-side BO does not inherit `EXPLICIT_SYNC` (only USWC/coherent/uncached flags are copied,
  `amdgpu_dma_buf.c:468-474`), and amdgpu adds each submission's fence to every BO it uses as a WRITE fence
  (`amdgpu_cs.c:1361-1367`), with explicit-sync BOs skipping only the *wait* (`amdgpu_cs.c:1241-1242`).
  [I] So A's submission that reads the imported buffer will, as a side effect, wait for any B fence already attached
  to it. This is a backstop that depends on B's ioctl having happened first; it is not an ordering mechanism.
- [V] An exporter BO backed by userptr or created `VM_ALWAYS_VALID` cannot be exported (`amdgpu_dma_buf.c:429-431`).
  RADV sets always-valid only when neither export nor import is requested
  (`radv_device_memory.c:153-156`), so **the export intent must be declared at allocation**
  (`VkExportMemoryAllocateInfo`).
- [I] Because the pages end up in GTT anyway, allocating the handover buffer from a non-device-local type avoids one
  kernel migration at first use. This is exactly what Mesa does (2.5).

### 2.4 PCI peer-to-peer (VRAM to VRAM): status for two RX 9070 XT

Conditions for an attachment to stay peer-to-peer ([V] unless marked):

1. `CONFIG_PCI_P2PDMA=y`; otherwise `pci_p2pdma_distance()` is a stub returning -1
   (`linux:include/linux/pci-p2pdma.h:106-110, 160-164`) and amdgpu clears `peer2peer`
   (`amdgpu_dma_buf.c:100-102`).
2. The two cards share an upstream bridge, or the host bridge is acceptable. "Any AMD CPU whose family ID is Zen or
   newer supports p2pdma" through the root complex (`linux:drivers/pci/p2pdma.c:523-531, 796-801`). ACS redirect on
   the path degrades it to through-host-bridge mapping, not failure (`p2pdma.c:704-710`).
3. The BO must not carry `AMDGPU_GEM_CREATE_GFX12_DCC` on GC 12.x: "Disable peer-to-peer access for DCC-enabled VRAM
   surfaces on GFX12+ ... Fallback to system-memory path instead" (`amdgpu_dma_buf.c:88-98`). Upstream commit
   22a36e66 ("disable peer-to-peer access for DCC-enabled GC12 VRAM surfaces"), described as fixing data corruption in
   multi-GPU configurations; search results place it in 6.18 fixes and 6.12-stable [U for the exact releases].
   Combined with 2.2: **a RADV buffer in VRAM type 0 on a 9070 XT never gets P2P**; one in the host-visible VRAM
   types (3/4) has no DCC flag and can.
4. The exporter is runtime-active (`amdgpu_dma_buf.c:104-117`).
5. The BO must sit in CPU-visible VRAM (`AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED` is set on the P2P path,
   `amdgpu_dma_buf.c:233-237`). [I] Without full Resizable BAR that is the 256 MiB window.
6. On `master` there is no `CONFIG_DMABUF_MOVE_NOTIFY` any more and VRAM pinning depends only on every attachment
   being peer-to-peer (`linux:drivers/dma-buf/Kconfig`, `amdgpu_dma_buf.c:169-179`). [U] Older kernels gated VRAM
   pinning on that option (mailing-list patches of April 2025 and January 2026, seen only as search summaries);
   which release first drops it is not confirmed.

What is not known: [U] the throughput of one amdgpu GPU reading another's VRAM BAR, and whether any shipped desktop
configuration exercises it for graphics. The only users named in the code are RDMA NICs and XGMI/KFD compute
(`amdgpu_dma_buf.c:169-171, 258-260`). [I] If P2P is ever used, prefer the direction "A exports VRAM, B writes into
it": PCIe writes are posted, and data arriving through A's BAR is covered by the same flush path as CPU uploads,
whereas "A reads B's BAR" depends on read-side behaviour nobody documents.

Runtime detection: [I] there is no Vulkan-level indication. The layer can read the exporter's fdinfo
(`drm-memory-vram` vs `drm-memory-gtt`, already parsed for the HUD) before and after the first cross-device use, or
simply time the copy. Log it; do not branch correctness on it.

### 2.5 How Mesa's Vulkan WSI does PRIME (the reference implementation)

All [V], `mesa:src/vulkan/wsi/`:

- A buffer blit is forced whenever the presenting device is not the display device
  (`wsi_common_drm.c:910-922`).
- The swapchain image stays a normal device-local image with `TRANSFER_SRC` added (`wsi_common.c:3507-3509`). A
  separate **VkBuffer** of `stride * height` is created, stride = `width * cpp` aligned to 256 bytes
  (`WSI_PRIME_LINEAR_STRIDE_ALIGN`, `wsi_common_drm.c:856, 896-899`) and to
  `optimalBufferCopyRowPitchAlignment` (1 on RADV, `radv_physical_device.c:1951`), size aligned to 4096
  (`wsi_common.c:3497-3527`).
- The buffer is created with `VkExternalMemoryBufferCreateInfo{DMA_BUF}` and its memory exported as a dma-buf with a
  dedicated allocation (`wsi_common.c:3118-3196`, `wsi_common_drm.c:859-877`).
- **Memory type when the GPUs differ: any type that is *not* `DEVICE_LOCAL`** (`prime_select_buffer_memory_type`,
  `wsi_common_drm.c:555-561`; falls back to device-local only when every type is device-local,
  `wsi_common.c:3058-3095`). On RADV that selects GTT write-combined. Same code in 25.0.7 (`wsi_common_drm.c:472-478`).
- Per present: one pre-recorded command buffer does `vkCmdCopyImageToBuffer` and then releases the buffer to
  `VK_QUEUE_FAMILY_FOREIGN_EXT` (`wsi_common.c:3300-3327`).
- The dma-buf is advertised with `DRM_FORMAT_MOD_LINEAR` or no modifier (`wsi_common_drm.c:873-874`).
- RADV additionally maps WSI prime buffers uncached on the GPU side (`RADEON_FLAG_GL2_BYPASS` -> `AMDGPU_VM_MTYPE_UC`,
  `radv_device_memory.c:98-102`, `radv_amdgpu_bo.c:42-43`). That is keyed on the Mesa-private WSI allocate-info
  struct; a layer does not get it. [I] Contents are still correct once B's fence has signalled, as for any readback
  buffer; whether the cached mapping costs throughput is [U].

Take-away: the reference design is buffer-not-image, linear, system memory, one GPU copy on the producer, ownership
released to FOREIGN. WDB adds the mirror-image step on A (`vkCmdCopyBufferToImage` into the real swapchain image).

### 2.6 `VK_EXT_external_memory_host` as the shared system-memory bounce

- [V] RADV: import-only, alignment 4096 (`radv_physical_device.c:2118-2119`); the only valid memory type is the GTT
  **non-write-combined** one (`mesa:src/amd/vulkan/radv_device.c:59-84`); implemented as a userptr BO
  (`radv_device_memory.c:131-132`, `radv_amdgpu_bo.c:802-822`).
- [V] Kernel: with the anon-only flag, a userptr range backed by a file mapping is rejected
  (`linux:drivers/gpu/drm/amd/amdgpu/amdgpu_ttm.c:786-787`). [U] that libdrm always sets that flag (from memory, not
  re-read). Assume the memory must be anonymous (`mmap(MAP_ANONYMOUS)`), not memfd/shm.
- [I] Cost is the same two PCIe passes as the dma-buf GTT path, plus MMU-notifier bookkeeping and page pinning. It
  buys nothing over dma-buf on RADV and cannot use P2P. Its value is that it is the one zero-copy rung lavapipe also
  supports everywhere (section 4).

### 2.7 CPU bounce paths

- Map and `memcpy` between two separate staging buffers (B: GTT cached, A: GTT write-combined or host-visible VRAM):
  [I] adds one CPU pass at single-thread `memcpy` speed and **forces a host wait** for B's copy before the CPU may
  read, which removes any GPU-side pipelining. At an assumed 10 GB/s: 1.5 ms (1440p), 3.3 ms (2160p), double for
  8 bytes/px [U: the 10 GB/s figure is an assumption, not a measurement].
- Reading B's result through a write-combined mapping (GTT WC type 2, or VRAM through the BAR): reads from
  write-combined memory are treated as uncached and "really slow"
  (https://fgiesen.wordpress.com/2013/01/29/write-combining-is-not-your-friend/). [I] Tens of milliseconds per frame.
  If the CPU must read, the source must be the `HOST_CACHED` GTT type.

### 2.8 Other software

- KWin / linux-dmabuf v6 (2026-07-31,
  https://planet.kde.org/xavers-blog-2026-07-31-fixing-multi-gpu-performance-part-1/): [V] confirms that today's Mesa
  path "will not share the buffers on the GPU with the compositor, but actually create a copy in system memory", and
  that going both directions over one narrow link "completely kills performance" (RX 5700 XT eGPU, 5120x1440: vkcube
  55 -> 120 fps, Cyberpunk 27 -> 50 fps when the extra pass was removed). Lesson for WDB: count link passes, and never
  let a frame cross the same link twice.
- Lossless Scaling dual-GPU guide (Windows, community,
  https://sageinfinity.github.io/docs/Guides/DualGPUGuide): [V] "PCIe 3.0 x4: 1440p 230fps, 4k 60fps"; "PCIe 4.0 x4:
  1440p 320fps, 4k 165fps"; "PCIe 4.0 x8: 1440p 480fps and 4k 240fps"; "The limitation is the slowest slot of the
  two". [I] At 4 bytes/px those ceilings equal 3.4 / 2.0, 4.7 / 5.5 and 7.1 / 8.0 GB/s, i.e. 45-85 % of the raw link
  rate with one frame copy per rendered frame. That is a field check that the "raw x 0.85" planning figure below is
  the right order, and that x4 links are the practical failure case.
- lsfg-vk: [V] https://lsfg-vk.dev states dual-GPU support is "being worked on, and will be available in future
  releases"; the v2.0.0 notes show `gpu` as an unknown profile key. A fork reportedly improved dual-GPU use under KDE
  Wayland (secondary news source). [U] No primary description of its transfer path was reachable (source host
  returned 403), so it gives no usable precedent.

## 3. Cross-device ordering

### 3.1 Spec semantics of `SYNC_FD`

All [V]:

- Semaphores and fences: `SYNC_FD` has **copy** transference and **temporary** permanence only; import flags must
  contain `VK_SEMAPHORE_IMPORT_TEMPORARY_BIT` / `VK_FENCE_IMPORT_TEMPORARY_BIT`
  (`VkImportSemaphoreFdInfoKHR.html`, VUID 07307; `VkImportFenceFdInfoKHR.html`, VUID 07306).
- No UUID restriction for `SYNC_FD`; `OPAQUE_FD` semaphores require matching driver and device UUID
  (`VkExternalSemaphoreHandleTypeFlagBits.html`, compatibility table). Importers "must accept any type of sync or
  fence FD supported by the native system" (same page), so a fence fd from B's driver is valid input to A's.
- Export preconditions (`VkSemaphoreGetFdInfoKHR.html`): binary semaphore only (03253); "must be signaled, or have an
  associated semaphore signal operation pending execution" (01135); the signal operation **and everything it depends
  on must already be submitted** (03254); no queue may be waiting on it (01134); the handle type must have been in
  `VkExportSemaphoreCreateInfo::handleTypes` at creation (01132). Fences: 01454, same rule
  (`VkFenceGetFdInfoKHR.html`).
- Export has the side effect of a wait: the semaphore is reset (quoted in
  `mesa:src/vulkan/runtime/vk_semaphore.c:688-699`).
- `fd == -1` on import means "already signalled" and must succeed; implementations may return -1 on export of a
  signalled object (`VkImportSemaphoreFdInfoKHR.html`, `VkImportFenceFdInfoKHR.html`).
- A successful import takes ownership of the fd; each export creates a new fd the caller must close or re-import
  (`vkGetSemaphoreFdKHR.html`).
- Timeline semaphores cannot be exported or temporarily imported as `SYNC_FD` (03253, 03323).

### 3.2 What Mesa/RADV actually does

- [V] RADV's sync type is the DRM syncobj with opaque-fd and sync-file import/export
  (`mesa:src/vulkan/runtime/vk_drm_syncobj.c:681-684`, `radv_physical_device.c:2722-2735`).
- [V] `vkGetSemaphoreFdKHR(SYNC_FD)`: if the device supports threaded submit, Mesa first does
  `vk_sync_wait(..., VK_SYNC_WAIT_PENDING, UINT64_MAX)`, i.e. **blocks with no timeout until the submit thread has
  actually issued the signalling submission**, then exports, then resets the permanent payload
  (`mesa:src/vulkan/runtime/vk_semaphore.c:629-703`).
- [V] The kernel export fails with `-EINVAL` if the syncobj holds no fence
  (`linux:drivers/gpu/drm/drm_syncobj.c:759-790`), which is what the pending rule protects against.
- [I] Hazard: vkd3d-proton uses timeline semaphores with wait-before-signal, which is the case that turns on Mesa's
  submit thread. If the layer's handover submit on B is queued behind an application submit that is itself waiting
  for a not-yet-submitted signal, the export blocks until the application makes progress. Called on the application
  thread that is supposed to make that progress, it deadlocks. The spec's 03254 says the layer must not do this, but
  the layer cannot always know. Hence: export on a layer-owned thread, or only after a bounded host-side check that
  B's submit has been flushed.
- [V] Import of a negative fd is turned into an immediate signal by the common runtime
  (`mesa:src/vulkan/runtime/vk_sync.c:493-506`), so `-1` is safe on every Mesa driver.

### 3.3 Sync files, syncobjs, timelines

- [V] A sync file is a kernel fd for a `dma_fence`; it is device-independent. `DMA_BUF_IOCTL_EXPORT_SYNC_FILE` /
  `IMPORT_SYNC_FILE` exist to move fences in and out of a dma-buf's reservation object "for explicit-sync APIs such
  as Vulkan" (https://docs.kernel.org/driver-api/dma-buf.html).
- [V] Current kernels can export/import a sync file at a **timeline point** of a syncobj
  (`DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_TIMELINE`, `drm_syncobj.c:860-878, 892-905`). Vulkan does not expose this.
- [V] A syncobj fd is accepted by any DRM file (the only check is the file-ops type, `drm_syncobj.c:713`). [I] So an
  `OPAQUE_FD` timeline semaphore exported from B would in practice import on A under Mesa, giving a shared timeline.
  It violates the UUID rule in 3.1. Do not build on it.
- [I] Timeline semaphores remain the right tool *within* one device (the app's own, mirrored per device). The
  cross-device edge is necessarily a binary/sync-file hop per handover.

### 3.4 Recommended sequence per B-frame (inference, built from the above)

1. B (after the frame's last rendering submit on B's queue): submit `CopyImageToBuffer(B backbuffer -> shared buffer)`
   + release to `QUEUE_FAMILY_FOREIGN_EXT`, signalling binary semaphore `S_B` (created with
   `VkExportSemaphoreCreateInfo{SYNC_FD}`).
2. `fd = vkGetSemaphoreFdKHR(B, S_B, SYNC_FD)` (resets `S_B`; reuse it next frame).
3. `vkImportSemaphoreFdKHR(A, S_A, TEMPORARY, SYNC_FD, fd)` (consumes `fd`; `-1` is fine).
4. A: submit, waiting on `S_A` and the swapchain acquire semaphore: acquire from FOREIGN,
   `CopyBufferToImage(shared buffer -> swapchain image)`, transition to `PRESENT_SRC`; signal the semaphore the
   present waits on.
5. `vkQueuePresentKHR` on A.

Host relay fallback (no `SYNC_FD`, or policy): replace 2-3 with a sliced `vkWaitForFences` on B's submit fence on a
layer thread (invariant 8 applies unchanged), then submit step 4 without `S_A`. [I] Cost is one thread wake-up
(tens of microseconds) and the loss of kernel-side pipelining; both are small against the copy times in section 5.

All memory export/import happens once per swapchain (re)creation; per frame there are only two sync ioctls and a
close.

## 4. Lavapipe: exactly what is available

| Capability | trixie 25.0.7, Docker Desktop (the rig today) | 25.0.7 with `/dev/udmabuf` usable | Mesa >= 26.1 (verified at 26.1.2 and main) |
|---|---|---|---|
| `KHR_external_memory_fd`, `OPAQUE_FD` export+import (memfd) | yes | yes | yes |
| `EXT_external_memory_dma_buf` | advertised, **import only** | export + import (udmabuf over memfd) | same rule (needs udmabuf for export) |
| `EXT_image_drm_format_modifier` (LINEAR only) | **no** | yes | needs udmabuf |
| `EXT_external_memory_host` (alignment 4096, type 0) | yes | yes | yes |
| `KHR_external_semaphore_fd` / `KHR_external_fence_fd` | **not advertised** | advertised | **always advertised** |
| `SYNC_FD` export behaviour | n/a | `vkDeviceWaitIdle`, then a dup of an already-signalled dummy sync file | same; returns `-1` when no dummy sync file exists |
| `SYNC_FD` import | n/a | real sync file, waited with `sync_wait` | same; `-1` signals immediately |
| `KHR_timeline_semaphore`, `EXT_queue_family_foreign` | yes | yes | yes |

Evidence:

- [V] Run in the project image (`mesa-vulkan-drivers 25.0.7-2+deb13u1`, llvmpipe LLVM 19.1.7, kernel
  `7.0.12-linuxkit`): `/dev/udmabuf` absent, also with `--privileged`; `/proc/config.gz` shows
  `# CONFIG_UDMABUF is not set`, `# CONFIG_SW_SYNC is not set`, `# CONFIG_DMABUF_HEAPS is not set`,
  `CONFIG_SYNC_FILE=y`; no `/dev/dri`. `vulkaninfo` lists `VK_EXT_external_memory_dma_buf`,
  `VK_EXT_external_memory_host`, `VK_KHR_external_memory_fd`, `VK_EXT_queue_family_foreign`,
  `VK_KHR_timeline_semaphore` and **no** `VK_KHR_external_semaphore_fd`, `VK_KHR_external_fence_fd` or
  `VK_EXT_image_drm_format_modifier`. [I] With no udmabuf, no dma-heaps and no DRM node there is no way to obtain a
  dma-buf or a real sync file in that VM at all.
- [V] 25.0.7 gates the two sync-fd extensions on `caps.native_fence_fd`, which is true only if a dummy udmabuf could
  be created and `DMA_BUF_IOCTL_EXPORT_SYNC_FILE` works (`lvp_device.c:1289-1300`, `lp_screen.c:299-311`,
  `lp_fence.c:314-337` at tag 25.0.7).
- [V] Unconditional advertisement appears between `mesa-26.0.0` and `mesa-26.1.2` (checked 25.2.0, 25.3.0, 26.0.0:
  gated; 26.1.2 and main: table entry `= true`, `mesa:src/gallium/frontends/lavapipe/lvp_device.c:158-168`). Debian
  testing carries 26.1.2 (Debian tracker, via search).
- [V] Export always calls `vk_common_DeviceWaitIdle` first: "since we cannot properly support sync files from
  userspace ... wait for lavapipe to finish rendering, so that we can safely export a sync file that has already been
  signalled" (`mesa:src/gallium/frontends/lavapipe/lvp_pipe_sync.c:266-295`; `lp_fence.c:257-280`). **Lavapipe never
  produces a pending sync file.** A test that needs "A waits in the kernel for B" cannot be written against it; what
  can be tested is fd lifetime, the temporary-import rules, `-1`, and ordering by the blocking export.
- [V] Only binary semaphores are `SYNC_FD`-capable (`lvp_device.c:2939-2952`).
- [V] dma-buf export is a memfd wrapped by `UDMABUF_CREATE` (`mesa:src/gallium/drivers/llvmpipe/lp_texture.c:1440-1500`);
  `OPAQUE_FD` is a memfd with a driver-id check, valid between two lavapipe devices in one process
  (`lp_texture.c:1585-1600`); a host pointer is used directly (`lvp_device.c:2255-2262`). All three are plain shared
  CPU memory, so on lavapipe "transfer" is two CPU copies and timing says nothing about the real paths.
- [I] The blocking export also means a stalled B (`WDB_TEST_B_STALL`) hangs `vkGetSemaphoreFdKHR` with no timeout. On
  lavapipe the sync-fd back end must do the bounded host wait first and export afterwards.

## 5. Bandwidth and latency arithmetic

Frame payloads (stride already a multiple of 256 at both widths):

| Resolution | 4 bytes/px (RGBA8, BGRA8, A2B10G10R10) | 8 bytes/px (RGBA16F) |
|---|---|---|
| 2560x1440 | 14.75 MB (14.06 MiB) | 29.49 MB |
| 3840x2160 | 33.18 MB (31.64 MiB) | 66.36 MB |

Raw link rate per direction (128b/130b): PCIe 3.0 0.985 GB/s per lane, 4.0 1.969, 5.0 3.938 [V, standard figures;
the RX 9070 XT is PCIe 5.0 x16, AMD product page]. [I] Planning figure = raw x 0.85 for packet and flow-control
overhead at typical 256-byte max payload; the real copy rate of the GPU engines over the link is [U] and must be
measured.

Time for **one pass** of one frame, ms, raw / planning:

| Link | 1440p 4B | 1440p 8B | 2160p 4B | 2160p 8B |
|---|---|---|---|---|
| 3.0 x4 (3.94 GB/s) | 3.74 / 4.40 | 7.49 / 8.81 | 8.42 / 9.91 | 16.85 / 19.82 |
| 4.0 x4 (7.88) | 1.87 / 2.20 | 3.74 / 4.40 | 4.21 / 4.96 | 8.42 / 9.91 |
| 4.0 x8 (15.75) | 0.94 / 1.10 | 1.87 / 2.20 | 2.11 / 2.48 | 4.21 / 4.96 |
| 4.0 x16 or 5.0 x8 (31.5) | 0.47 / 0.55 | 0.94 / 1.10 | 1.05 / 1.24 | 2.11 / 2.48 |
| 5.0 x16 (63.0) | 0.23 / 0.28 | 0.47 / 0.55 | 0.53 / 0.62 | 1.05 / 1.24 |

Added latency per B-frame by path (A-frames pay nothing):

| Path | Passes | Added latency | Notes |
|---|---|---|---|
| P2P VRAM (if it engages) | 1 | one-pass time of the slower link | conditional, unmeasured (2.4) |
| Shared dma-buf in GTT, or shared host pointer | 2, serial | pass(B link) + pass(A link) | the default; no CPU copy |
| Two staging buffers + CPU `memcpy` | 2 + CPU | as above + `memcpy` (about 1.5 / 3.0 / 3.3 / 6.6 ms in the column order of the table above, at an assumed 10 GB/s) + host wait and wake-ups | lavapipe-style fallback only |
| CPU read through write-combined mapping | - | tens of ms | never |

Worked examples for the default two-pass path, planning figures: both cards 5.0 x16: 0.55 ms (1440p 4B), 1.24 ms
(2160p 4B), 2.5 ms (2160p 8B). Both 4.0 x8 (typical CPU-lane x8/x8 split): 2.2 ms, 5.0 ms, 9.9 ms. A at x16 and B in
a 4.0 x4 chipset slot: about 0.6 + 2.2 = 2.8 ms (1440p 4B), 1.2 + 5.0 = 6.2 ms (2160p 4B).

Steady-state load per link (handovers per second = output fps / 2):

| Payload | 60 fps | 120 fps | 165 fps | 240 fps |
|---|---|---|---|---|
| 1440p 4B | 0.44 GB/s | 0.88 | 1.22 | 1.77 |
| 2160p 4B | 1.00 | 1.99 | 2.74 | 3.98 |
| 2160p 8B | 1.99 | 3.98 | 5.47 | 7.96 |

[I] Reading: even 2160p at 240 fps uses a quarter of a 4.0 x8 link. The link is idle most of the time; the cost is
the latency of the burst. Because B-frames are late by the transfer time and A-frames are not, the transfer time
shows up directly as **frame-pacing error between odd and even frames** unless the layer delays A-frame presents by
the same amount (or measures and compensates). At 120 fps output (8.33 ms interval) a 5 ms transfer is 60 % of the
interval; a 0.55 ms transfer is 7 %.

System RAM is not the limit: the two passes are DMA to and from ordinary pages; [I] dual-channel DDR5 is several
times faster than a 4.0 x8 link.

## 6. Recommended transport ladder and probes

Memory transport, chosen once at device creation and logged (extends the existing `host_rung` idea, but for the
handover buffer only):

1. `dmabuf_gtt`: VkBuffer + `DMA_BUF`, exported from B from a non-device-local type, imported on A with the type
   from `vkGetMemoryFdPropertiesKHR` (`mesa:src/amd/vulkan/radv_device.c:2026-2040`). RADV default.
2. `dmabuf_p2p` (opt-in knob, later): same, but exported from a `DEVICE_LOCAL|HOST_VISIBLE` type so the DCC flag is
   absent; verify placement via fdinfo and by timing; fall back to 1.
3. `hostptr`: anonymous page-aligned memory imported on both devices. RADV fallback and lavapipe.
4. `opaque_fd`: same-device testing only (lavapipe without udmabuf).
5. `memcpy`: two private staging buffers and a CPU copy. Always available; the correctness oracle for the others.

Sync transport: `sync_fd` (RADV; lavapipe >= 26.1 or with udmabuf) or `relay` (host wait), chosen by
`vkGetPhysicalDeviceExternalSemaphoreProperties` for a binary semaphore with `SYNC_FD` on **both** devices.

Probes to add to the RADV kit before any game run (`wdb_smoke`): (a) export/import round trip of a frame-sized buffer
with a checksum, each rung; (b) per-rung copy time B->A at the swapchain resolution, logged as ms and GB/s, with the
negotiated link width and speed of both cards from sysfs (`current_link_speed`, `current_link_width`); (c) exporter
placement after first use (fdinfo) to report whether P2P engaged; (d) `SYNC_FD` export latency distribution.

## 7. Unverified

- Throughput of the actual GPU copies over PCIe on RX 9070 XT (image -> GTT buffer on B, GTT buffer -> image on A);
  all latency figures are link-rate arithmetic with an assumed 0.85 efficiency.
- Whether amdgpu P2P between two Navi 48 cards engages on the owner's kernel and board, and how fast one card reads
  or writes the other's VRAM BAR; no primary source reports it for graphics workloads.
- Exact kernel releases containing the GFX12 DCC P2P exclusion (search results: 6.18 fixes, 6.12-stable) and the
  removal of `CONFIG_DMABUF_MOVE_NOTIFY` (patches dated January 2026; present on master).
- Whether the owner's distro kernel has `CONFIG_PCI_P2PDMA=y`.
- That libdrm always sets the anon-only userptr flag (so host-pointer memory must be anonymous); the kernel check was
  read, the libdrm call site was not.
- Whether the absence of RADV's WSI-only uncached GPU mapping (`GL2_BYPASS`) on a layer-allocated GTT buffer costs
  throughput.
- Single-thread `memcpy` rate used for the CPU-bounce estimate (10 GB/s assumed).
- How lsfg-vk (or its forks) moves frames between two GPUs; the source repository was not reachable. The Lossless
  Scaling PCIe table is community guidance for Windows, and whether its fps figures are base or output frame rate is
  not stated.
- Debian testing's Mesa version (26.1.2) comes from a search summary of the Debian tracker, not from installing it.
- Whether Darktide under vkd3d-proton ever presents an 8 bytes/px (scRGB FP16) swapchain.

## Design consequences

Do:

- Do hand over through a **linear VkBuffer**, not a shared VkImage: `CopyImageToBuffer` on B, `CopyBufferToImage` on
  A. It is what Mesa's PRIME does, it avoids modifier negotiation entirely, and RADV buffers accept `DMA_BUF` without
  restrictions.
- Do allocate that buffer on the producer from a **non-`DEVICE_LOCAL`** memory type with
  `VkExportMemoryAllocateInfo{DMA_BUF}` and `VkExternalMemoryBufferCreateInfo{DMA_BUF}` set at creation; pick the
  consumer's memory type from `vkGetMemoryFdPropertiesKHR`.
- Do release/acquire the buffer with `VK_QUEUE_FAMILY_FOREIGN_EXT` ownership transfers on both sides.
- Do create the shared buffers once per swapchain (one per swapchain image or a small ring) and recreate them with
  the swapchain; per frame only sync fds move.
- Do add `TRANSFER_DST` to A's swapchain image usage at swapchain creation (alongside the HUD's `COLOR_ATTACHMENT`),
  after checking `supportedUsageFlags`; B's stand-in backbuffer needs `TRANSFER_SRC`.
- Do transfer the final presentable image in the swapchain format (4 bytes/px). If the game ever presents FP16, the
  transfer cost doubles; surface that in the HUD rather than hiding it.
- Do order A after B with a binary semaphore exported as `SYNC_FD` and imported with `TEMPORARY`; create the B
  semaphore with `VkExportSemaphoreCreateInfo{SYNC_FD}`; treat `-1` as valid; close or re-import every exported fd.
- Do make `vkGetSemaphoreFdKHR` bounded: call it from a layer-owned thread, or only after a sliced host-side check
  that B's submit has been issued. It blocks without a timeout in Mesa.
- Do implement the host relay first and keep it permanently: it is the only sync back end that runs on the current
  lavapipe rig, and it is the degrade path on RADV.
- Do build the transport as a ladder (`dmabuf_gtt`, `hostptr`, `opaque_fd`, `memcpy`) behind one interface, selected
  from capabilities, never from a mode knob; test `hostptr`, `opaque_fd` and `memcpy` on lavapipe.
- Do measure and log per-frame transfer time and compensate A-frame presentation for it; otherwise AFR produces
  alternating short/long frame intervals equal to the transfer time.
- Do make the go/no-go gate concrete: both cards on CPU lanes at 4.0 x8 or better for 1440p; 2160p needs 4.0 x16 /
  5.0 x8 or better on both to stay near 1 ms per pass. Read link width and speed from sysfs and log them.
- Do add a second lavapipe CI lane on Mesa >= 26.1 (e.g. `WDB_LAVAPIPE_BASE=debian:testing`) so the `SYNC_FD` code
  path runs (with `-1` fds) even on Docker Desktop; a Linux runner with `/dev/udmabuf` additionally exercises real
  fds and dma-buf export.

Don't:

- Don't put `DMA_BUF` in `VkExternalMemoryImageCreateInfo` for `VK_IMAGE_TILING_LINEAR` (or OPTIMAL) images on RADV:
  it is unsupported unless the tiling is `DRM_FORMAT_MODIFIER`. Fix the corresponding line in `DESIGN.md` ("Add
  DMA_BUF to all buffers and to LINEAR images").
- Don't use `OPAQUE_FD` memory or `OPAQUE_FD` semaphores between the two real cards; the UUIDs differ. Keep
  `OPAQUE_FD` strictly inside the same-device test topology.
- Don't depend on PCI P2P. Don't allocate the P2P candidate buffer from VRAM type 0 on GFX12 (DCC flag disables P2P;
  on kernels without commit 22a36e66 it risked corruption). Don't enable a P2P rung by default before it has been
  measured on the two-card rig.
- Don't read pixels on the CPU from write-combined memory (GTT WC or VRAM BAR); if a CPU copy is unavoidable, the
  source is the `HOST_CACHED` GTT type.
- Don't use the kernel's implicit dma-buf fence wait as the ordering mechanism; it exists on the importing side but
  depends on ioctl order.
- Don't export a timeline semaphore as `SYNC_FD` or share a timeline across the cards via `OPAQUE_FD`; the first is
  invalid, the second only works by accident of the kernel implementation.
- Don't call the `SYNC_FD` export on an application thread that may itself be needed to unblock B's queue
  (wait-before-signal), and don't call it on lavapipe while B may be stalled.
- Don't expect lavapipe to validate asynchronous cross-device waits or any throughput number; it only validates
  plumbing and ordering.
- Don't let a frame cross the same PCIe link twice (e.g. B -> RAM -> B's display path); count passes when designing
  any variant.
- Don't place card B in a chipset x4 slot for 2160p; one pass alone is about 5 ms.
