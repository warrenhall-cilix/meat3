# One NVIDIA RTX 5080, one card: what the layer is expected to do

Layer audit for the owner's second machine: one NVIDIA GeForce RTX 5080 on CachyOS (Arch-based), NVIDIA's proprietary driver
with the open kernel modules, KDE Plasma on Wayland with XWayland, Steam as a native package. The one-card kit runs there with
`WDB_TEST_SAME_DEVICE=1` (A and B are two `VkDevice`s of the one GPU), modes `mirror` and `afr`. Nothing of this project has ever
run on NVIDIA's driver. Written 2026-11-18 from the layer at `5edcdf6` plus this lane's changes (section 6). Nothing here ran on
NVIDIA hardware.

Tags: **[SRC n]** verified from source n below; **[CODE]** read in the layer source; **[TEST]** covered by a unit test added
here (`tests/unit/test_nvidia_rtx5080.cpp`, `test_mirror_route.cpp`); **[EXP]** an expectation, not verified.

Sources:
1. vulkan.gpuinfo.org report **52376**: "NVIDIA GeForce RTX 5080", driverVersion 615.78.8.0, driverInfo "615.78.08", api 1.4.351,
   Gentoo x86_64, Wayland surface (fetched 2026-11-18: `displayreport.php?id=52376`, `api/v3/getprofile.php?id=52376`). The newest
   of 26 Linux reports for the card; the other recent ones are drivers 610.x.
2. NVIDIA driver README, "Installed Components" (515.57): `libGLX_nvidia.so.0` and `libEGL_nvidia.so.0` can both be used as
   Vulkan ICDs; the ICD file references `libGLX_nvidia.so.0`, and `libEGL_nvidia.so.0` should be used where X11 client
   libraries are unavailable; an implicit layer file `nvidia_layers.json` is installed as well.
3. NVIDIA Xid documentation (docs.nvidia.com/deploy/xid-errors): kernel messages are found by grepping for `NVRM: Xid`; Xid 13
   is a graphics engine exception (usually the application), Xid 31 a GPU memory page fault (MMU).
4. Mesa `src/amd/vulkan/radv_buffer.c`: `radv_GetBufferOpaqueCaptureAddress` returns the buffer's device address (cited by the
   review of this lane; not re-fetched here).

## 1. The device as the layer will see it

| Fact | Value | Tag |
|---|---|---|
| Identity | vendor `0x10de`, device `0x2c02`, DISCRETE_GPU, driverID 4 (`VK_DRIVER_ID_NVIDIA_PROPRIETARY`), driverName `NVIDIA`, driverInfo `615.78.08`, conformance 1.4.3.3 | [SRC 1] |
| driverVersion packing | NVIDIA's 10.8.8.6 bits (615.78.8.0), not Mesa's 10.10.12: `driverVersion=0x...` alone is unreadable; the new `driver_ver=` field decodes it | [SRC 1] [TEST] |
| PCI / DRM | `VK_EXT_pci_bus_info` (0000:01:00.0 in the report) and `VK_EXT_physical_device_drm` (primary 226:0, render 226:128) are exposed | [SRC 1] |
| Memory heaps | heap 0: 17094934528 B, DEVICE_LOCAL; heap 1: 50408137728 B (system) | [SRC 1] |
| Memory types | heap 0: `DL`, `DL\|HV\|HC` (ReBAR over the whole VRAM); heap 1: none (flags 0), `HV\|HC`, `HV\|HC\|HCH`. Five types, **one** HOST_CACHED. Global indices are not in the report; NVIDIA's usual order is 0 none/h1, 1 DL/h0, 2 HV\|HC/h1, 3 HV\|HC\|HCH/h1, 4 DL\|HV\|HC/h0 | [SRC 1]; order [EXP] |
| Queue families | 0 G\|C\|T\|S x16; 1 T\|S x2; 2 C\|T\|S x8; 3 T\|S\|video decode x2; 4 T\|S\|video encode x2; 5 T\|S\|optical flow x1. Unlike RADV, the video and optical-flow families carry TRANSFER | [SRC 1] |
| Present support per family | not recorded in the report | unknown |
| Wayland surface | minImageCount 2, maxImageCount 8, supportedUsageFlags include TRANSFER_SRC and TRANSFER_DST; present modes FIFO, MAILBOX, IMMEDIATE (+1); 28 surface formats incl. A2R10G10B10 / A2B10G10R10 / R8G8B8A8 / B8G8R8A8 SRGB_NONLINEAR | [SRC 1] |
| Extensions the layer needs | `VK_KHR_external_memory_fd`, `VK_EXT_external_memory_dma_buf`, `VK_KHR_external_semaphore_fd`, `VK_EXT_external_memory_host` (minImportedHostPointerAlignment 4096), `VK_EXT_queue_family_foreign`, `VK_KHR_external_fence_fd`, timeline semaphores, bufferDeviceAddress **and bufferDeviceAddressCaptureReplay** | [SRC 1] |
| ICD objects | `libGLX_nvidia.so.0` (named by `nvidia_icd.json`) and `libEGL_nvidia.so.0` can both act as the ICD; the implicit layer `VK_LAYER_NV_optimus` is installed with the driver (also listed in report 52376) | [SRC 2] [SRC 1] |

## 2. Step by step

### 2.1 Finding A and B, loading B's driver (`icd.cpp`, `policy.cpp select_gpu_a`)

| What | Expected on the RTX 5080 | Confidence | Basis |
|---|---|---|---|
| GPU A | Without `WDB_GPU_A`: the boot_vga PCI GPU matched by `VK_EXT_pci_bus_info` (vendor-neutral). If the machine also has an iGPU that drives the display, boot_vga is the iGPU and A would be the wrong device: the kit must pass `WDB_GPU_A` | high | [CODE] [SRC 1] |
| Finding the ICD | The layer never reads ICD manifests: it walks the objects already loaded in the process (`dl_iterate_phdr`) for ones exporting `vk_icdNegotiateLoaderICDInterfaceVersion` and `vk_icdGetInstanceProcAddr`, and takes a `RTLD_NOLOAD` reference. So `library_path` without a directory, the manifest's `api_version` and the search paths do not matter: the loader has already resolved `libGLX_nvidia.so.0` to a full path (`MIRROR_ICD path=/usr/lib/libGLX_nvidia.so.0`; inside pressure-vessel a path under `/usr/lib/pressure-vessel/overrides/` or `/run/host`) | high | [CODE]; export names [EXP] (not checked with `nm`) |
| Two NVIDIA ICD objects | When a process has loaded both `libGLX_nvidia` and `libEGL_nvidia`, both are brought up (different entry points, so no de-dup), both enumerate A, the first wins and the other is torn down: `icds_loaded=2`, harmless. A Proton game normally loads only the GLX one | high (logic) / medium (whether it happens) | [CODE] [TEST] [SRC 2] |
| Interface negotiation | The layer asks for version 7 and accepts >= 5 | high | [CODE]; NVIDIA's version [EXP] |
| B's private instance | A second `vkCreateInstance` on the same ICD in one process, no WSI extensions, no layers (so `VK_LAYER_NV_optimus` is not in B's path). The GLX object needs the X11 client libraries to be loadable (they are: the loader already loaded it), not an X connection | medium-high | [CODE] [SRC 2]; behaviour [EXP] |
| `VK_LAYER_NV_optimus` | Only in A's loader chain. On a single-GPU desktop without PRIME offload variables it changes nothing; with `__NV_PRIME_RENDER_OFFLOAD` it filters A's list, and the layer still selects A by BDF | medium | [SRC 2] [EXP] |
| Same-device B | `select_b` finds A's BDF among the private instance's devices (`b_how=same-device-bdf`), `compare_identity` = `ok` (same tables) | high | [CODE] [TEST] |
| Driver identity in the log | `MIRROR_ICD_DIAG device side=A\|B ... driverID=4 driverName="NVIDIA" driverInfo="615.78.08" mesa="-" driver_ver=615.78.8.0`; on a failed bring-up the `side=A` pair is now logged too | high | [CODE] [TEST] |
| Stub dispatch | The layer writes a trap pointer into the first word of B's dispatchable objects, as the loader writes its table pointer. NVIDIA must already tolerate that word being overwritten (the loader does it) | medium-high | [CODE] [EXP] |

### 2.2 Topology: the one decision that will differ most from RADV (`topology.cpp`)

The layer enables `bufferDeviceAddressCaptureReplay` on A and B wherever both support it (NVIDIA does, [SRC 1]), so the
replay probe runs for every API 1.2+ application. On RADV two devices of one card share one kernel VM (libdrm_amdgpu's per-node
dedup), B could not take A's address and the run was `SameShared`. **Whether two `VkDevice`s of one NVIDIA GPU share a GPU address
space is not known** [EXP]. Two outcomes, both handled:

| Probe result | Topology and what follows | Log |
|---|---|---|
| replay yes (each device its own address space; my weak expectation, about 60%) | `SameIso`; a BDA application (DXVK 2.x, vkd3d-proton, `wdb_smoke`) gets `b_exec=full` **without** `WDB_TEST_B_EXEC=full`; every DEVICE_ADDRESS allocation is replayed on B at A's address under the process-wide mutex, and host-visible ones are shadowed with uffd tracking. AFR is on for a vkd3d-proton game on one card for the first time. In the kit (which forces `full`) the visible difference is `topology=SameIso` and a real `bda` smoke scenario on B | `MIRROR_TOPOLOGY topology=SameIso ... bda_replay_b=yes vm_basis=replay ... b_exec=full` [TEST] |
| replay no (shared space) | as on RADV: `SameShared`, BDA apps `record_only`, `direct_a` | `replay=no/VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS` [TEST] |
| replay skipped (API 1.0 app such as vkcube) | `vm_isolated=unknown`, treated as shared | `vm_basis=none drm_heur=unknown` [TEST] |

The DRM fd heuristic (a new `/dev/dri` fd during B's bring-up = separate VM) assumed libdrm_amdgpu. NVIDIA reaches the GPU
through `/dev/nvidia*` and may open a render node for unrelated reasons, so before this lane's change an API 1.0 application could
be reported `SameIso` from the fd count alone. It is now `unknown` for every non-AMD driver (section 6).

**Measured on the RTX 5080 (driver 615.78.08, nv-dbg-pace lane, merged 2026-11-18): replay is `no`.** The two VkDevices of one
process share one GPU VA space (two processes do not). B's replay at A's live address answers `VK_ERROR_OUT_OF_DEVICE_MEMORY`
(the kernel logs one `NVRM: ... VA Space alloc failed` line), not RADV's `INVALID_OPAQUE_CAPTURE_ADDRESS`. The probe confirms it
by freeing A's block and replaying again: B then lands exactly on A's address, so the verdict is `no`, `vm_basis=replay`,
`SameShared` (`topology.h replay_confirm_verdict`; note ` confirm: A's block freed ... (A's live block held the range: one shared
VA space)`). The verdict is cached for the process, so later devices log `cached from this process's first probe:` and the
kernel line comes once per process. The DRM fd heuristic plays no part on NVIDIA either way: the replay probe decides. The
`yes` row above therefore does not happen on this driver; it stays for a future driver that gives separate address spaces.

Second-order risks of `SameIso` on NVIDIA [EXP]: B's own driver-internal allocations can occupy an address A later hands out, so a
replay can fail mid-run (`MIRROR_ASSERT BDA replay refused on B (address 0x...)`, then `b_exec=record_only` for the rest of the
device's life, and AFR stops executing B's work); and the per-application pairing replays the **memory** address only. On RADV a
buffer's address is its memory's plus the offset; if NVIDIA gives buffers their own capture address, B's buffer addresses would
differ silently. The replay probe now checks exactly that: besides the capture-replay buffer, it binds a plain buffer (no
capture flag, no buffer capture address, as the pairing creates the application's buffers) at offset 0 of the replayed memory on
B and logs its address as `b_plain_addr=`. Replay is `yes` only when both land on A's address (`a_addr`); a plain buffer that
lands elsewhere makes it `no` with `(a plain buffer on B's replayed memory lands elsewhere)`, so B never runs BDA work with
pointers that differ from A's (`topology.h replay_verdict`) [CODE] [TEST]. `buf_opaque=` (A's buffer-level capture value) is
logged for the record only: RADV returns the buffer's own device address there [SRC 4], so it is non-zero on a healthy run and
says nothing by itself.

### 2.3 Memory (`memory.h`, `memory.cpp`, `xfer_logic.h`)

| What | Expected | Confidence | Basis |
|---|---|---|---|
| Classification | Types 0 and 1 device, 2 (`HV\|HC`) and 4 (ReBAR) upload, 3 (`HV\|HC\|HCH`) readback; nothing refused. The same split as RADV's seven types, so invariants 18-20 hold unchanged | high (flags) / medium (indices) | [SRC 1] [TEST] |
| "HOST_CACHED on most host-visible types" | Not so on this driver: one cached type of three host-visible ones. The readback class and the P10 cached-source copy (AFR.md 16) apply to the same allocations as on RADV (D3D11 STAGING / D3D12 READBACK), at the same cost: one `memcpy` per listed range per submit with a B half. Were a future driver to mark the upload type cached, uploads would become readback class: A mapped directly, B's copy refreshed only for bytes that transfer commands read, so draws reading CPU-written cached memory in place would be stale on B (AFR.md 16.1) - correct for transfers, wrong for in-place reads, and visible in `MIRROR_MEM ... readback_allocs` | high | [SRC 1] [CODE] |
| Type 0 with no flags | Not host visible: class device, nothing copied | high | [TEST] |
| Budget | Both heaps halved in same-device mode (`MIRROR_BUDGET ... h0_size=8547467264 h1_size=25204068864`) | high | [TEST] |
| hostptr probe | Expected yes: `VK_EXT_external_memory_host` with 4096 alignment, a 64 KiB `posix_memalign` block imported on A and B | medium | [SRC 1] [EXP] |
| dmabuf probe | Unknown: it exports the first `HV\|HC` type (system memory) as DMA_BUF on A and imports it on B. NVIDIA exposes the extension, but whether a system-memory export imports into a second device of the same process is untested anywhere. A failure is clean: `probe name=dmabuf result=no/... note="export allocation on A failed"` (or `import on B failed`), then the hostptr rung | medium | [CODE] [EXP] |
| dmabuf ceiling side effect | When the dmabuf probe passes, every buffer and every LINEAR image is created with `VkExternalMemory*CreateInfo(DMA_BUF)` on both devices. On NVIDIA that may change the requirements the application sees (memoryTypeBits, alignment, a dedicated-allocation preference) for every buffer of the game. A refused create is retried without (`MIRROR_MEM a buffer could not be created with the dma-buf handle type ... retried without`) | medium risk | [CODE] [EXP]; design question 3 |
| Transport picks | dma-buf export Cached -> type 3, Wc -> 2; hostptr -> 3; memcpy staging B 3, A 2 | high (given the order) | [TEST] |
| Dirty tracking | uffd on the layer's own anonymous shadows, not on NVIDIA mappings; CachyOS kernels are far newer than the 6.7 that brought async write-protect, so `uffd_async` is expected | medium | [CODE] [EXP] |

### 2.4 Extensions and features (`codegen/mirror_allow.txt`, `ext_policy.txt`, `instance.cpp`)

Mirror and afr offer the application only the allow-list (fail closed): `vkEnumerateDeviceExtensionProperties` keeps only names the
allow-list marks visible, an extension the application enables anyway is dropped from both devices' create info
(`MIRROR_EXT_DROPPED ext=... reason=hidden_in_mirror_mode`), its commands get no entry point (`MIRROR_PROC_NULL ... why=gated` at
DEBUG) and its structs are stripped from B's chains (`MIRROR_DEVICE_CHAIN structure of unknown size dropped for device B`).
Extensions newer than the vendored vk.xml are not in the table and are hidden too. [CODE] [TEST]

No `VK_NV_*` / `VK_NVX_*` extension is on the allow-list [TEST]. Consequences [EXP]:

- **DXVK-NVAPI / Reflex**: `VK_NV_low_latency2` (and `VK_KHR_present_id`) hidden, so Reflex reports unsupported; the game runs
  without it. Not an A-only pass-through: the mirror has no such mode.
- **DLSS**: needs `VK_NVX_binary_import` and `VK_NVX_image_view_handle`; hidden, so DLSS is unavailable (options greyed or absent).
- **vkd3d-proton on NVIDIA**: prefers `VK_EXT_descriptor_buffer` (hidden: descriptor-set path), uses `VK_NV_device_generated_commands`
  for advanced ExecuteIndirect (hidden: its fallback, or failure for titles that need state-changing ExecuteIndirect), DXR
  (hidden by D5 on every driver), `VK_NV_shader_subgroup_partitioned` / raw access chains (hidden: slower shader paths).
- **DXVK**: nothing NV-specific is required; behaviour as on RADV.
- `VK_NV_device_diagnostic_checkpoints` / `diagnostics_config` (vkd3d breadcrumbs): hidden, so a device loss carries no
  NVIDIA-side breadcrumbs.

### 2.5 Queues and present (`afr_own_queue.h`, `device.cpp`, `afr_present*.cpp`)

| What | Expected | Confidence | Basis |
|---|---|---|---|
| A-queue mutex | Per application queue; 16 graphics queues change nothing (vkd3d-proton takes several) | high | [CODE] |
| Layer's own queue (`WDB_AFR_PRESENT_QUEUE=own`) | Family 2 (compute), a new info when the game leaves it unused, the game's last queue shared when it takes all eight; never a video or optical-flow family. `auto` stays `app` (ruling 22) | high (choice) | [TEST] |
| Its present support | Unknown: report 52376 does not record per-family present support. When family 2 cannot present the swapchain keeps the app's queue (`AFR_SWAPCHAIN ... present_queue=app present_queue_why=surface_unsupported`) | unknown | [CODE] |
| Same-family stand-in | A second queue of family 0 (`extra_index`, index 1), not the shared one RADV gets | high | [TEST] |
| Surface usage | TRANSFER_DST (the host handover) and TRANSFER_SRC are supported on NVIDIA's Wayland surface; XWayland (`wdb_smoke` windowed is xcb) expected the same | high (Wayland) / medium (xcb) | [SRC 1] [EXP] |
| Image count | min 2, max 8: the AFR depth raise fits | high | [SRC 1] [CODE] |
| Proxy layout | B's proxies are used in `PRESENT_SRC_KHR` as the application says (AFR.md A8; "RADV and lavapipe treat it as a read layout"). NVIDIA compresses colour targets; whether it treats a non-presentable image in `PRESENT_SRC_KHR` as plain readable is unknown. `exec=both` with `WDB_AFR_VERIFY=1` is what catches a wrong result | medium | [CODE] [EXP] |
| Fence / semaphore export | Not used: cross-device sync is a host relay; no SYNC_FD / OPAQUE_FD semaphore or fence handle is exported anywhere in the layer | high | [CODE] |

### 2.6 Transport self-test and GOT isolation (`xfer_select.cpp`, `isolate.cpp`)

- Transport (afr): prerequisites hold on paper (`VK_EXT_queue_family_foreign`, dma-buf, host memory, alignment 4096 [SRC 1]).
  Whether a DMA_BUF buffer is EXPORTABLE|IMPORTABLE for TRANSFER usage is a run-time query; the self-test then decides
  (`AFR_XFER_SELFTEST dev=D<n> rung=<r> handle=<h> result=<ok|fail> reason=... step=... vk=...` per rung tested, then
  `AFR_INIT ... transport=<dmabuf|hostptr|memcpy>`). Expected: hostptr at least, dmabuf unknown, memcpy always [EXP].
- GOT isolation (`WDB_TEST_ISOLATE=got`): declines cleanly. The scan looks only for `amdgpu_device_initialize(2)` relocations in the
  ICD object; `libGLX_nvidia` has none, so `MIRROR_ISOLATE mode=got result=fallback reason=no_slot` (ERROR), nothing is
  written, no `mprotect` is made [CODE] [TEST: `IsoFail::NoSlot` path]. The scan does read the object's program headers in memory
  and its section headers from the file. **But** the fallback forces `b_exec=record_only` even when the replay probe proved the
  two devices isolated (design question 1). The kit at 5edcdf6 treats every iso fallback as FAIL; the vendor-neutral kit (nv-kit
  branch, 90d33f8) does not request isolation off RADV: `kit_iso_gate` SKIPs the iso steps ("single-card isolation of device B
  is RADV specific"), so an archive from the merged kit shows SKIP, not this fallback [SRC: nv-kit branch].

### 2.7 HUD and logs

- HUD sources are amdgpu sysfs and DRM fdinfo; NVIDIA has neither (no `gpu_metrics`, no amdgpu fdinfo; the open modules expose no
  hwmon): one `HUD_SOURCE ... state=unavailable reason=...` per source and `src=fdinfo state=unavailable`; layer statistics only
  [CODE] [EXP].
- The log header's environment dump now also records `DXVK_*`, `__GL_*`, `__NV_*` and `__VK_LAYER_NV_*` (section 6).

### 2.8 Test programs

| Program | On NVIDIA | Basis |
|---|---|---|
| `wdb_smoke` | No vendor, Mesa or memory-index assumptions: types are chosen by flags, surface formats B8G8R8A8 / R8G8B8A8 (UNORM or SRGB) exist on NVIDIA [SRC 1]. The `bda` scenario is excluded on a shared VM only, so it runs on B if the topology is `SameIso`. `queries` (timestamp order across a render pass) and `timeline` failed on RADV with no layer at all; on NVIDIA their baseline is unknown: compare `smoke_plain` before reading a mirror failure | [CODE] [EXP] |
| `vkcheck`, `icd_bringup` | Vendor-neutral; `icd_bringup` prints the driver block | [CODE] |
| `present_probe` | Candidates are every non-graphics family with TRANSFER that reports present support; on NVIDIA up to five families could qualify (video and optical flow carry TRANSFER), each then gets a smaller share of the run's time budget. Expected: only family 2, if any, reports present support [EXP] | [CODE] [SRC 1] |
| `bda_probe`, `hostshare`, `p2p_bench` (`tools/common select_devices`) | Picked A as "boot_vga AMD GPU" else device index 0; now a boot_vga **discrete** GPU of any vendor comes before the index, never a boot_vga iGPU (section 6). On one card they need `--same-device` | [CODE] [TEST] |
| `xfer_probe` | Vendor-neutral protocol check | [CODE] |

## 3. Risks, most likely first

1. **The kit, not the layer**. With the kit at 5edcdf6 (AMD only) the stage scripts count only vendor `0x1002` GPUs, so on
   NVIDIA the inventory is empty, `WDB_GPU_A` is unset and the iso steps fail by construction: near certain. The NVIDIA archive is
   meant to come from the vendor-neutral kit (nv-kit branch, 90d33f8), which removes this risk: `kit_gpus.sh` counts every vendor,
   `facts.txt` carries `gpu_vendor=` and `gpu_driver=`, the iso steps are SKIPPED by `kit_iso_gate` and the other RADV-specific
   steps skip with their reason. In that archive look instead for a step that FAILs where its RADV twin passed, and read it with
   the sections below. `AMD_VULKAN_ICD=RADV` stays in the environment and is harmless. Which kit produced an archive: only the
   new one writes `gpu_driver=` to `facts.txt`.
2. **A different topology than RADV** (replay yes, `SameIso`): B executes BDA work on one card, so steps that were record-only on
   RADV (shadow + uffd, replay pairing, `bda` smoke) run for real for the first time. Likely. Not a failure in itself; it changes
   what the archive proves.
3. **Mid-run replay refusals on B** under `SameIso` (`MIRROR_ASSERT BDA replay refused on B`), turning B record-only. Medium.
4. **The dmabuf rung**: a failing probe (clean fallback) or, worse, a passing probe whose per-buffer DMA_BUF handle type changes the
   game's memory requirements. Medium.
5. **Smoke baseline differences** (`queries`, `timeline`) read as layer failures. Medium.
6. **Proxy layout / compression on B** giving wrong pixels under `exec=owner` (`AFR_VERIFY result=mismatch` under `exec=both`).
   Low-medium.
7. **Buffer addresses that do not follow the memory** on NVIDIA: a plain buffer on B's replayed memory lands away from A's address.
   No longer silent: the replay probe then says `no` (`b_plain_addr` differs from `a_addr`), so the topology is `SameShared` and
   BDA applications stay record-only on B. Low. A buffer bound at a non-zero offset is not probed (expected to follow the same
   rule).
8. **Second private NVIDIA instance in the game process** (inside pressure-vessel: the `/dev/nvidia*` nodes and the driver's
   libraries come from the host): bring-up fails with `instance_failed` / `vkEnumeratePhysicalDevices failed`. Low.
9. **Exit-time crashes** like the MangoHud abort on the RADV machine: unknown, the kit already runs its programs without MangoHud.

## 4. Reading the archive: what each failure looks like

| Area | Line(s) to grep | Healthy on NVIDIA | Failure signature |
|---|---|---|---|
| Driver identity | `MIRROR_ICD_DIAG device side=A` | `vendor=0x10de device=0x2c02 ... driverID=4 driverName="NVIDIA" driverInfo="615.xx.yy" mesa="-" driver_ver=615.xx.yy.0` | absent: the layer did not reach bring-up (check `MIRROR_INSTANCE`, `MIRROR_FALLBACK reason=gpu_a:...`) |
| ICD found | `MIRROR_ICD`, `MIRROR_ICD_DIAG icd`, `... candidate` | `path=/usr/lib/libGLX_nvidia.so.0 iface=5..7 selected=0:0 b_bdf=0000:01:00.0 match=ok` | `match=error:no_icd` (entry points not exported or not loaded), `match=error:no_matching_icd`, a `candidate ... skipped="vkCreateInstance failed: VkResult -3"` (B's private instance refused) |
| Same-device B | `MIRROR_ICD_DIAG icd ... b_how=` | `same-device-bdf` | `match=error:no_second_device` (no PCI info) |
| Topology | `MIRROR_TOPOLOGY` and `MIRROR_ICD_DIAG probe name=bda_replay` | either `SameIso ... vm_basis=replay` or `SameShared ... replay=no/VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS`; `drm_heur=unknown`, `conflict=0`; with replay yes, `b_addr` and `b_plain_addr` both equal `a_addr` (`buf_opaque` may be any value, non-zero on RADV) | `replay=unknown/VK_ERROR_OUT_OF_DEVICE_MEMORY` (probe could not allocate); `replay=no` with `note="... (a plain buffer on B's replayed memory lands elsewhere)"` (risk 7) |
| Replay at run time | `MIRROR_ASSERT BDA replay refused on B` | absent | present: B record-only from then on; AFR's later frames are A's only |
| Host rung | `MIRROR_TOPOLOGY host_rung= hostptr= dmabuf=`, `MIRROR_MEM_INIT`, `MIRROR_DIRTY` | `hostptr=yes/VK_SUCCESS`; `MIRROR_DIRTY backend=uffd_async` (or `backend=none reason=direct_a` when record-only) | `MIRROR_MEM host rung ... fell back to shadow (dmabuf_export_failed\|dmabuf_import_failed\|hostptr_import_failed)` per allocation; `MIRROR_MEM a buffer could not be created with the dma-buf handle type`; `MIRROR_DIRTY backend=none reason=acquire_failed` |
| Memory classes | `MIRROR_ICD_DIAG memtype`, `MIRROR_MEM_TOTAL` | 5 types, A=B; `refused_allocs=0`; readback allocations only in type 3 | `MIRROR_MEM_REFUSE`; `MIRROR_ASSERT readback/refused memory classified as` |
| Extensions | `MIRROR_EXT_DROPPED`, `MIRROR_DEVICE_CREATE internal_added=` | `internal_added=VK_KHR_external_memory,...,VK_EXT_external_memory_host[,VK_EXT_queue_family_foreign]` | a game that enabled a hidden NV extension: `MIRROR_EXT_DROPPED ext=VK_NV_low_latency2 ...` (WARN, expected with DXVK-NVAPI), then a game-side error if it insisted |
| B device creation | `MIRROR_FALLBACK reason=device_b:...` | absent | `device_b:device_failed vk=VK_ERROR_...`: B's `vkCreateDevice` refused A's create info |
| Isolation (only if requested) | `MIRROR_ISOLATE` | `result=fallback reason=no_slot` is the expected decline on NVIDIA (ERROR level by design) | anything with `slots=` > 0 would mean an amdgpu library in NVIDIA's object: report it |
| AFR | `AFR_INIT`, `AFR_XFER_SELFTEST`, `AFR_SWAPCHAIN`, `AFR_OFF`, `AFR_VERIFY`, `AFR_STATS` | `AFR_INIT state=on ... transport=<rung>`; `AFR_SWAPCHAIN ... present_queue=... present_queue_why=...` | `AFR_OFF reason=record_only` (shared VM and no forced full), `reason=usage` (TRANSFER_DST refused), `AFR_VERIFY result=mismatch` (risk 6) |
| Degrade | `MIRROR_B_DEGRADED`, `MIRROR_B_LOST`, `MIRROR_STATS b_failures=` | none | B lag or B failure: read the `reason=` |
| HUD | `HUD_SOURCE` | `state=unavailable` for every amdgpu source (expected) | - |
| Kernel | `dmesg` / journal | no `NVRM:` lines | `NVRM: Xid (PCI:0000:01:00): 13, ...` (graphics exception, usually a bad command stream), `31` (GPU page fault: a bad address, the first thing to suspect if B executes BDA work with wrong addresses), `109` / `119` (context-switch timeout / GSP RPC timeout: a hang) [SRC 3] |
| Other driver state | `nvidia-smi -q`, `/proc/driver/nvidia/version`, `/proc/driver/nvidia/gpus/<bdf>/information` | - | for the kit to collect [EXP] |

## 5. Not exercised here

Everything in sections 2-4 was reasoned from the source and report 52376, plus pure unit tests with the report's tables on macOS
and the Linux arm64 / lavapipe benches (which prove the software path unchanged, nothing about NVIDIA). Unknown until the owner's
run: the replay outcome, the dmabuf probe, present support per family, the proxy layout behaviour, the global memory-type order,
the smoke baseline, and whether NVIDIA's ICD object exports the two entry points the layer looks for under the names expected.

## 6. Changes made in this lane

- `MIRROR_ICD_DIAG device` gains `driver_ver=` (appended): `driverVersion` decoded with NVIDIA's packing for driverID 4 (or vendor
  `0x10de` without driver properties), Mesa's otherwise (`icd.h driver_version_string`). A failed bring-up now also logs A's
  `device` / `ids` pair after the `MIRROR_ICD ... match=error:` line. `docs/MIRROR_LOG_FORMAT.md` updated.
- The DRM fd heuristic applies only to AMD devices (`topology.h drm_heuristic(..., amdgpu)`, `drm_dedup_driver`): on NVIDIA it was
  able to declare two devices isolated from an unrelated `/dev/dri` fd when the replay probe did not run.
- The replay probe also binds a plain buffer on B's replayed memory and says `yes` only when its address (`b_plain_addr=`, appended
  to the note) equals A's (`topology.h replay_verdict`). `buf_opaque=` (A's buffer capture value) is appended for the record
  only: RADV returns the buffer's device address there, so it is non-zero on a healthy run.
- The log header's environment dump adds the `DXVK_`, `__GL_`, `__NV_`, `__VK_LAYER_NV_` prefixes.
- `tools/common select_devices` (bda_probe, hostshare, p2p_bench, present_probe): A falls back to a boot_vga discrete GPU of any
  vendor before the device index (`logic.h default_gpu_a`, tested in `tools/common/tests`); a boot_vga iGPU is never taken ahead
  of the index, which the loader fills discrete-first.
- Tests: `tests/unit/test_nvidia_rtx5080.cpp` (report 52376's identity, memory and queue tables: driver version decoding, ICD
  and B selection with two NVIDIA ICD objects, memory classes and budget, transport picks, own-queue choice, topology outcomes
  including the GOT decline); `test_mirror_route.cpp` (NVIDIA-only extensions hidden).

## 7. Open design questions for the lead

1. **GOT isolation on a non-amdgpu driver.** `finalise_iso` turns `no_slot` into `b_exec=record_only` even when the replay probe has
   just proved the two devices isolated. On NVIDIA (if replay says yes) `WDB_TEST_ISOLATE=got` makes things worse than not asking.
   Options: treat `no_slot` on a non-AMD driver as "not applicable" (state `noop`-like, keep the probes' verdict), or leave it and
   have the kit never request isolation off RADV.
2. **Buffer capture addresses.** The pairing replays memory addresses only. The probe now says `no` when a plain buffer on B lands
   away from A's address, which keeps such a driver record-only; to execute there instead, app buffers on B would
   need `VK_BUFFER_CREATE_DEVICE_ADDRESS_CAPTURE_REPLAY_BIT` plus `VkBufferOpaqueCaptureAddressCreateInfo` from A, or at least an
   assertion comparing A's and B's `vkGetBufferDeviceAddress` once per buffer under `SameIso` / `TwoCard`.
3. **The dmabuf ceiling's per-buffer handle type.** Adding DMA_BUF to every buffer on both devices is free on RADV but may change
   requirements on NVIDIA. Options: keep it and measure (`MIRROR_MEM` counts plus game frame rate with and without
   `WDB_TEST_MEM=no_shared`), or limit the handle type to what can end up shared.
4. **`SameIso` by default on one NVIDIA card.** If replay says yes, BDA games get `b_exec=full` on one card without any test knob,
   unlike RADV. Is that wanted for the one-card NVIDIA data point, or should the kit pin `WDB_TEST_B_EXEC` explicitly in every step
   so the two machines' archives compare like for like?
5. **A-only extensions.** Reflex (`VK_NV_low_latency2`) acts at present time, and presents are always on A. A third visibility
   class "A only" (enabled on A, stripped on B, commands to A only) would keep Reflex and could later serve DLSS's `VK_NVX_*`. Not
   built; the mirror has no such class today.
6. **The own present queue's premise** (ruling 22) was to be confirmed by the present probe on RADV; NVIDIA's family 2 present
   support is unknown. Should `kPremiseConfirmed` become a per-driver verdict?
