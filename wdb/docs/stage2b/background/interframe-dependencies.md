# Inter-frame dependencies in transparent AFR (WDB Stage 2)

Research angle: `interframe-dependencies`. Date: 2026-11-17. WDB tree read at `stage1` 46c7a4c (read-only).
vkd3d-proton read at master bfdb811c (files under `libs/vkd3d/`).

Tags: **[V]** = verified in a primary source cited next to it. **[I]** = my inference or model; treat as a
hypothesis until measured.

## 0. Bottom line

1. **No prior system solved this automatically.** NVIDIA and AMD driver AFR both defaulted to "track every
   resource, copy what looks stale", both documented that this default gives little or no scaling, and both
   depended on per-game profiles, application hints, or the application removing the dependency. D3D12 linked
   nodes and Vulkan device groups do not solve it either: they hand the problem to the application. [V, section 2]
2. **The drivers could see first use; this layer cannot.** D3D11 drivers saw every bind, so "first use of a
   resource in the frame" was observable. Under vkd3d-proton, shader reads go through a bindless descriptor heap
   and buffer device addresses, so the layer sees writes to attachments and copy destinations but not most reads,
   and not most compute (UAV) or BDA writes. [V for the mechanisms, I for the conclusion; section 1]
3. **Read position decides the speed-up, not only read existence.** A dependency written late in frame N and read
   late in frame N+1 (TAA history) costs only its transfer time. The same bytes read at the start of frame N+1
   serialise the two GPUs. A conservative "sync before anything that might read" policy therefore gives about
   1.0x or worse. [I, section 3]
4. **Consequence: Stage 2 must be optimistic, profile-driven and continuously verified**, with Stage 1 mirror as
   the always-correct fallback. One mechanism (per-resource version vectors and sync-before-read at submit time)
   covers every strategy; the strategies differ only in policy. [I, section 4]
5. **Do the measurement before the build.** A record-only "dependency recon" pass on the owner's single card can
   log the persistent set, its bytes per frame and the write positions for Darktide. That decides between AFR
   with history transfer, a fixed temporal tail on A, or no-go, before any cross-device execution code exists.
   [I, section 7]

## 1. What the layer can and cannot observe

These facts constrain every strategy below.

| Fact | Source | Consequence |
|---|---|---|
| A command buffer is recorded directly into two real command buffers, A then B, at record time. There is no layer-side command stream to replay later | [V] `src/layer/mirror/cmdbuf.cpp:238-248`; DESIGN.md:67 ("Stage 1 records the full variant only (the xfer variant comes in Stage 2)") | Per-pass device decisions cannot be made at record time, because frame ownership is only known at submit. Without a new encoder, the unit of device assignment is the whole command buffer |
| vkd3d-proton's default attachment load op is LOAD. A full-view `ClearRenderTargetView` is deferred and folded into `loadOp=CLEAR` (with an UNDEFINED source layout where it may alias). `DiscardResource` becomes `loadOp=DONT_CARE` or an UNDEFINED transition, and is implemented only for render targets and depth-stencil | [V] `command.c:5985-5993`, `15564-15635`, `5640-5670`, `5575-5602`, `17362-17385` | The D3D "clear before use" signal survives translation and is visible to the layer as CLEAR / DONT_CARE / UNDEFINED. There is no equivalent for UAV textures or buffers |
| D3D12 render pass `BeginningAccess` maps to CLEAR / DONT_CARE / LOAD; `renderArea` is the framebuffer extent | [V] `command.c:20333-20340`, `7309-7311` | A CLEAR or DONT_CARE load op covers the whole attachment; `renderArea` gives no sub-region information |
| `VK_IMAGE_USAGE_STORAGE_BIT` is set exactly when the D3D12 resource has `ALLOW_UNORDERED_ACCESS` | [V] `resource.c:968-969` | UAV-capable images are identifiable at creation |
| Every non-readback buffer gets storage, texel, vertex, index, indirect and device-address usage regardless of D3D12 flags. Readback buffers get `TRANSFER_DST \| STORAGE_BUFFER` plus device address | [V] `resource.c:214-252` | Buffer usage carries no write signal. Readback buffers can be written by compute, not only by copies |
| Buffers are suballocated from "global buffers" spanning a memory allocation | [V] `memory.c:2026-2028`, `881`; `resource.c:4507`, `4557` | Staleness must be tracked per byte range of a `VkBuffer`, never per buffer |
| D3D12 states map to layouts: RENDER_TARGET to COLOR_ATTACHMENT_OPTIMAL, UNORDERED_ACCESS to GENERAL, read states to the resource's common layout. On RADV depth-stencil is always GENERAL. With `VK_KHR_unified_image_layouts` every image is GENERAL | [V] `command.c:13260-13290`; `resource.c:430-453`, `459-490`, `1132-1139` | Layout transitions are a usable trace of D3D12 resource state for colour and UAV images, but only if unified layouts are hidden. WDB currently forwards the extension (`codegen/mirror_allow.txt:52`, marked "?") |
| WDB hides `VK_EXT_descriptor_buffer` and `VK_EXT_descriptor_heap`, so descriptor writes arrive as `vkUpdateDescriptorSets` / `VkCopyDescriptorSet` | [V] `codegen/ext_policy.txt:12-13`; DESIGN.md:256-257 | Descriptor contents are observable, as an upper bound on what a submit can read |
| vkd3d-proton's bindless heaps put SRVs and UAVs in one mutable binding; writability is per binding | [V] DESIGN.md:258-261 | Storage-image writes cannot be attributed to an image from descriptors alone |
| Shader writes through buffer device addresses are invisible to the layer | [V] DESIGN.md:266-268 (`bda_writes=unobservable`) | GPU-written buffers can go stale on the non-owner without the tracker knowing |
| The application's backbuffers are ordinary images allocated by vkd3d-proton. The real swapchain image is written by vkd3d-proton's own blit, using `vkCmdBlitImage` or a push descriptor | [V] `swapchain.c:817-825`, `2544`, `2578` | The final read of a frame is precisely observable. The present handover is an ordinary "stale resource read on A" case, not a special path |
| Non-inline queries (timestamps, pipeline statistics) are real `VkQueryPool` entries resolved with `vkCmdCopyQueryPoolResults(..., WAIT)`, possibly in a later command list. vkd3d-proton notes that reading a never-written query can cause instant device loss on AMD | [V] `command.c:5373`, `17902`; `resource.c:10813-10814` | Skipping a command buffer on one device can leave queries unwritten there; a later resolve on that device is a hang or device-loss hazard |
| Ray tracing extensions are hidden | [V] `codegen/ext_policy.txt:17-23` | Acceleration structures and RTXGI probe state are out of scope while that policy holds |
| vkd3d-proton reports one D3D12 node | [V] `device.c:4009-4014` | The game cannot run its own linked-node AFR path; nothing in the application helps |
| A submission worker thread per D3D12 queue performs the Vulkan submits, and a queue `Wait` blocks until the fence value has been submitted | [V] `command.c:26519`, `1001`, `25035` | [I] `vkQueueSubmit` call order across queues is consistent with data dependencies, so a tracker that processes submits in call order under one lock sees writers before readers. Needs confirmation on real logs |

## 2. How earlier systems handled inter-frame dependencies

### 2.1 NVIDIA SLI (driver-level AFR)

Source: "SLI Best Practices", NVIDIA, 2011-02-15,
<http://developer.download.nvidia.com/whitepapers/2011/SLI_Best_Practices_2011_Feb.pdf> (pages cited), and
`nvapi_lite_sli.h`, <https://github.com/NVIDIA/nvapi/blob/main/nvapi_lite_sli.h>.

- **Replication.** All API resources are replicated in every GPU's memory; any CPU update of a GPU resource "will
  usually require the update to be broadcast" to the other GPUs. [V, p.5]
- **Default is correctness, with no scaling.** When AFR is forced without a profile, "the driver has to allow all
  inter-GPU synchronization and communication required to handle inter-frame dependencies ... This typically will
  lead to no SLI performance scaling." Applications without a profile ran in single-GPU compatibility mode.
  [V, p.4]
- **Render targets.** Render targets have no discard flag, so "the driver must preserve their contents across
  frames ... The driver's only option, however, is to copy the RT contents to all the other GPUs", which means
  large transfers and stalls ("GPU2 will stall waiting for GPU1 to update a shared RT"). [V, p.7]
- **Clear detection.** Clearing a render target (colour or depth) before use each frame makes the driver "assume
  that data does not need to be preserved and forego the need to copy". [V, p.7]
- **Stream-out and UAVs.** Same problem. A UAV clear removes the dependency. For stream-out buffers there is no
  clear, so "the only way ... is to get an SLI profile". [V, p.8]
- **Profiles.** Profiles "allow the driver to use heuristics to avoid certain forms of inter-GPU communication or
  CPU-GPU synchronization". Renaming the executable to `AFR-FriendlyD3D.exe` makes the driver skip all inter-GPU
  synchronisation, giving maximum scaling and possible artefacts. [V, p.4-5]
- **Per-resource hints.** `NVAPI_D3D_SRH_SLI_APP_CONTROLLED_INTERFRAME_CONTENT_SYNC` (driver stops dirty tracking
  for the resource), `..._ASK_FOR_BROADCAST_USAGE` (driver tries to perform operations on the resource on all
  GPUs), `..._RESPECT_DRIVER_INTERFRAME_CONTENT_SYNC` (force the copy despite a profile's discard flags).
  `NvAPI_D3D_BeginResourceRendering` exists to "initiate early inter-frame synchronization", with flags
  `FORCE_DISCARD_CONTENT`, `FORCE_KEEP_CONTENT` and `MULTI_FRAME` ("If not specified then the driver assumes that
  content is used only on the next frame"). [V, `nvapi_lite_sli.h:141-168`, `180-209`]
- **Queries and readback.** Event or occlusion queries read back less than N frames after issue (N = AFR groups)
  stall the CPU and prevent scaling; SLI needs several frames buffered. [V, p.6]
- **TXAA.** NVIDIA's own temporal AA "introduces an inter frame dependency on the RGBA feedback surface, which
  could hinder SLI scaling in AFR mode"; the documented mitigation is to "use the NvAPI to manage a separate
  feedback buffer for each GPU". [V, <https://archive.docs.nvidia.com/gameworks/content/gameworkslibrary/postworks/product.html>]

The three NVAPI hints are exactly the three per-resource policies available to WDB: **discard** (do not sync),
**keep** (transfer), **broadcast** (execute the producer on every GPU). [I]

### 2.2 AMD CrossFire (driver-level AFR)

Source: "AMD CrossFire guide for Direct3D 11 applications",
<https://gpuopen-librariesandsdks.github.io/doc/AMD-CrossFire-guide-for-Direct3D11-applications.pdf> (pages cited),
and <https://gpuopen.com/learn/amd-crossfire-api>.

- **Modes.** "AFR friendly": multi-GPU, resource tracking disabled. "AFR compatible": tracking enabled. Default:
  profile if one exists, otherwise single GPU. "Optimize 1x1": tracked, but 1x1 render targets are rendered on
  each GPU and never transferred. [V, p.4]
- **Tracking.** "The driver does not know what resources need tracking. It therefore tracks all of them by
  default." [V, gpuopen.com page]
- **Staleness heuristics, verbatim.** "Heuristic 1: A resource that is updated before it gets used within a frame
  is not stale. Heuristic 2: Let N be the number of GPUs in the system. A resource that is updated for N frames in
  a row before it gets used is not stale." [V, p.10]
- **Temporal filtering breaks Heuristic 1**, in AMD's own words. The suggested application-side approximation:
  disable transfer and have "Frame N use resources computed in Frame N-M where M is the number of GPUs". [V, p.11]
- **Shadow cache.** A shadow map updated every 60 frames and used every frame is copied GPU to GPU; the fix is to
  repeat the update once per GPU so Heuristic 2 holds. [V, p.11]
- **Granularity.** Updating a subresource or a region marks the whole resource updated. With different frames
  updating different regions, Heuristic 2 declares the resource not stale and each GPU keeps a wrong half:
  "flickering and corruption". [V, p.11-12, Figure 3]
- **When the copy happens.** Staleness is checked at the first use of the resource in the frame; the copy is
  inserted at the end of the previous frame; "the copy will not start until the previous frame has completed and
  the copy will have to finish before the use". Hence "have the first reference to the resource as late in the
  frame as possible". [V, p.13]
- **Cost.** A P2P copy "may involve the CPU on some chipsets, and will always stall all GPUs, therefore
  serializing the whole process"; excess copies cause negative scaling. [V, p.9-10]
- **Mapping.** Mapping a resource stalls all GPUs and triggers a broadcast. [V, p.12]
- **Queries.** Read results at least N frames later; keep one query object per GPU; never limit queued frames with
  a query or a backbuffer lock. Queue depth should be at least 1+N frames. [V, p.9, p.14-15]
- **What the driver cannot do.** "For certain resources a transfer can be skipped without affecting the rendering
  but the driver cannot automatically detect such cases." The CrossFire API therefore let the application choose
  per resource: `AGS_AFR_TRANSFER_DISABLE`, `1STEP_P2P`, `2STEP_NO_BROADCAST`, `2STEP_WITH_BROADCAST`, with
  begin-access / end-writes / end-access notifications that scope the transfer and can name sub-regions.
  [V, p.16, p.18, p.20]

### 2.3 D3D12 linked nodes (explicit)

- One device, node masks. A resource has exactly one creation node and a visible-node mask. Cross-node sharing
  tier 1 allows only copies from other nodes; tier 2 allows shader access. Queues, lists and descriptor heaps
  belong to exactly one node. [V, <https://learn.microsoft.com/en-us/windows/win32/direct3d12/multi-engine>;
  <https://developer.nvidia.com/explicit-multi-gpu-programming-directx-12>]
- Microsoft's AFR recipe: duplicate all resources on both GPUs, and "Copy any inter-frame dependencies across the
  GPUs so that they are available when the next frame (that is, the other GPU) starts rendering", for example "a
  temporal AA dependency from frame N-1 needed for frame N". [V,
  <https://learn.microsoft.com/en-us/samples/microsoft/directx-graphics-samples/d3d12-linked-gpu-sample-win32>]
- The API contains no dependency tracking. The application names the dependencies and schedules the copies on a
  copy queue.

### 2.4 Vulkan device groups (explicit)

- A device group "can allocate memory across the subdevices, bind memory from one subdevice to a resource on
  another subdevice, record command buffers where some work executes on an arbitrary subset of the subdevices, and
  potentially present a swapchain image from one or more subdevices". [V,
  <https://docs.vulkan.org/refpages/latest/refpages/source/VK_KHR_device_group.html>]
- Peer memory: only `COPY_DST` is guaranteed; shader access to another device's instance (`GENERIC_SRC/DST`) is
  optional. [V, <https://docs.vulkan.org/refpages/latest/refpages/source/VkPeerMemoryFeatureFlagBits.html>]
- `VkDeviceGroupPresentInfoKHR` selects which device's instance of the swapchain image is presented; in REMOTE
  mode a device presents images from another device in its `presentMask`. [V,
  <https://docs.vulkan.org/refpages/latest/refpages/source/VkDeviceGroupPresentInfoKHR.html>,
  <https://docs.vulkan.org/refpages/latest/refpages/source/VkDeviceGroupPresentModeFlagBitsKHR.html>]
- Again no automatic inter-frame handling. The application sets a device mask per command and issues peer copies.
- [I] WDB Stage 2 is an emulation of device-group semantics over two unrelated devices: per-command-buffer device
  assignment stands in for the device mask, the sync copy for a peer-memory copy, and the backbuffer handover for
  REMOTE present. The difference is that WDB must infer what the application would have declared.

### 2.5 Why temporal techniques ended AFR in practice

- NVIDIA: "temporal techniques that create data dependencies between consecutive frames make it challenging to
  execute alternate frame rendering", the driver then needs hints (NVAPI, extra `Clear()` or `Discard()`), and
  "Data transfer bandwidth between GPUs is very limited and copying too much stuff can make the transfers the
  bottleneck". [V, <https://developer.nvidia.com/explicit-multi-gpu-programming-directx-12>]
- NVIDIA, part 2: "Too many inter-frame dependencies can kill the performance no matter whether AFR is done
  implicitly by driver or explicitly by application"; explicit control "doesn't increase PCIe bus transfer
  capacity". Measured on PCIe 3.0 x8: 87.3 MB took 14.6 ms (about 6 GB/s), which alone caps the frame rate near
  68 fps. Their preferred alternative was frame pipelining, where "temporal techniques do not cause additional
  transfers between GPUs". [V, <https://developer.nvidia.com/explicit-multi-gpu-programming-directx-12-part-2>]
- NVIDIA ended new SLI profiles on 2021-01-01 and required native integration for later GPUs. [Reported by
  several outlets quoting NVIDIA; the NVIDIA page itself was not fetched: see "Unverified".]
- [I] The mechanism, combining the above: every temporal effect adds a persistent, full-resolution, floating-point
  resource that is written every frame and never cleared. The cheap driver signals (clear, discard, "written
  before use") all say "persistent". The honest options are a per-frame copy over a narrow bus or a per-GPU
  history that is two frames old (NVIDIA's TXAA advice, AMD's N-M advice). The second needs the engine to
  reproject with two-frame motion; a driver or a layer cannot supply that.

### 2.6 Dependency classes and what was done about them

| Class | Driver AFR behaviour (verified above) | Explicit API practice | What a transparent layer can see |
|---|---|---|---|
| TAA / TSR / upscaler history | Copied each frame by default; a profile or app hint disables the copy and leaves a per-GPU history | Copy to the next GPU, or pipeline so that one GPU owns all temporal work | Raster TAA: attachment write with LOAD, or ping-pong pair. Compute upscalers (FSR 2 is compute): writes are UAV writes, visible only as a GENERAL-layout window |
| Previous depth, motion vectors, previous colour (SSR, HZB) | Same as any render target not cleared before use | Copy | The write is visible. The read is a bindless sample: invisible. The read often precedes the overwrite in the same image, which defeats "overwritten before use" |
| Exposure / luminance | AMD "Optimize 1x1": render on each GPU, never transfer | Recompute per GPU or accept lag | Tiny render targets or a CPU readback |
| Shadow caches, cached atlases | Copy, unless the app repeats the update once per GPU | Update on both nodes | Partial writes with LOAD into a large image |
| Virtual texture and streaming uploads | CPU updates broadcast to all GPUs | Upload to each node | Already solved in WDB: shadowed upload memory is identical on A and B; the upload copies must run on both |
| GPU particle and simulation state | Stream-out and UAV buffers copied unless a profile says otherwise | Run the simulation on both nodes or copy | Buffer writes by compute through descriptors or BDA: largely invisible |
| Occlusion queries, HZB feedback | Results belong to the GPU that ran them; read at least N frames later | Per-node query heaps | Query commands are visible; results are device-affine |
| Readbacks | Map stalls all GPUs and forces a sync | Read from the node that rendered | Copy destinations are visible; compute writes into readback buffers are not |
| Async compute | Not covered (D3D11 era) | Per-node queues, explicit fences | Separate Vulkan queue; ownership must be decided per submit |

## 3. A cost model for one dependency [I]

Let `t` be the GPU time of one frame on one card. Let a dependency `e` be written at fraction `w` of frame N and
first read at fraction `r` of frame N+1, with transfer time `x` (bytes divided by link throughput, plus latency).
Frames alternate between two cards. Each card needs `t` per frame it renders, and frame N+1 cannot pass point `r`
before frame N passed `w` and the transfer finished. The steady-state interval between consecutive frames is then

```
P = max( t/2 , max over e of ( (w_e - r_e) * t + x_e ) )        speed-up = t / P
```

Consequences:

- **TAA-like edge** (`w` about equal to `r`, both late): `P = max(t/2, x)`. History transfer is affordable when
  `x < t/2`.
- **Back edge** (written late, read early: previous colour for SSR, previous depth for culling at frame start):
  costs `(w - r) * t + x`. An edge with `w` near 1 and `r` near 0 gives `P = t + x`: slower than one card.
- **Unknown read position** must be treated as `r = 0`. For a history written at `w = 0.9`, that is
  `P = 0.9 t + x`: no gain. Read position is therefore worth the entire speed-up, and it is exactly what the layer
  cannot observe (section 1).
- AMD's driver behaved like `w = 1` for every edge (copy starts when the previous frame completes, p.13), which
  explains its sensitivity to first-use position.

Illustrative sizes at 2560x1440 presentation, 1707x960 render (FSR 2 Quality). Formats are from the FSR 2 README
resource tables (<https://github.com/GPUOpen-Effects/FidelityFX-FSR2/blob/master/README.md>); whether Darktide's
integration matches is not verified.

| Resource | Bytes |
|---|---|
| Backbuffer RGBA8, presentation | 14.7 MB |
| Upscaled colour history RGBA16F, presentation | 29.5 MB |
| Lock status RG16F, presentation | 14.7 MB |
| Luminance history RGBA8, render | 6.6 MB |
| Dilated motion vectors RG16F, render | 6.6 MB |
| Upscaler history total | about 57 MB per frame |

At NVIDIA's measured 6 GB/s that is about 9.6 ms per frame for history alone, so `P >= 9.6 ms` (104 fps ceiling)
even with perfect read-position knowledge. The real figure is whatever `p2p_bench` reports for this rig
(docs/RECON.md section 4).

## 4. Strategies for a transparent layer

### 4.0 One mechanism for all of them [I]

Keep, per image subresource and per buffer byte range:

- `L`: logical version, incremented at every write in application order;
- `v[A]`, `v[B]`: the version each device holds;
- class evidence (section 5.2), logical layout, and the layout each device actually has.

Rules, applied at `vkQueueSubmit` in call order under one tracker lock, using a per-command-buffer access summary
built at record time (section 5.1):

1. A command buffer executed on device `d` that **reads** R requires `v[d](R) == L(R)`; otherwise insert a sync
   copy from a device that has it, or apply the resource's policy.
2. A **full overwrite** on `d` sets `v[d] = ++L` with no precondition.
3. A **partial write or read-modify-write** is a read followed by a write.
4. A command buffer executed on both devices updates both.

The strategies are policies on top of this:

| Policy | Device assignment | Stale persistent resource |
|---|---|---|
| (c) mirror | every command buffer on both | never stale |
| (b) lazy sync | owner only | transfer before read |
| (a) replicate producers | owner, plus the non-owner for command buffers that produce persistent state | kept current by execution |
| (d) accept staleness | owner only | not transferred; each card keeps its own history |
| (e) fixed temporal tail | front of frame on the owner, tail always on A | temporal state never leaves A |
| (f) frame pipelining | front always on B, back always on A | no inter-frame cross-device edges except back edges |

Vulkan-level signals for "fully overwritten, previous content dead" [V for the semantics]:

- `loadOp` CLEAR or DONT_CARE with a render area covering the subresource ("the contents within the render area
  will be cleared" / "need not be preserved"),
  <https://docs.vulkan.org/refpages/latest/refpages/source/VkAttachmentLoadOp.html>;
- a transition from `VK_IMAGE_LAYOUT_UNDEFINED` ("will cause the contents of the image's memory to be
  undefined"), <https://docs.vulkan.org/refpages/latest/refpages/source/VkImageLayout.html>;
- a copy, blit, resolve or clear whose destination region covers the whole subresource;
- `storeOp` DONT_CARE at the end of a pass (content dead after the pass).

There is no such signal for compute-written images or for buffers, so those can never be *proven* transient.

### 4.1 (c) Execute every frame on both devices: the oracle

- **Tracking:** nothing beyond Stage 1.
- **Worst case:** at most 1.0x; in practice below, because of mirror overhead.
- **Role:** correctness reference and the fallback when a title has no verified profile. It is also the vendors'
  default: without a profile the application ran on one GPU (NVIDIA p.4, AMD p.4).
- **Verification it enables:** with identical cards and one driver, A's and B's output for the same frame should
  be bit-identical apart from reads of undefined memory and data races in shaders. Measure that noise floor first;
  every later comparison is judged against it. On lavapipe with one physical device the floor should be exactly
  zero.

### 4.2 (b) Per-resource last-writer tracking with lazy cross-device sync

- **Tracking at record time:** the full access summary of section 5.1. At submit: versions, sync-copy insertion,
  and a skeleton command buffer for the device that skips (section 5.3).
- **What works without heuristics:** the present handover (the blit's source is visible), attachments used with
  LOAD, copy sources, vertex / index / indirect buffers, and partial updates (rule 3 makes AMD's Figure 3 failure
  impossible by construction).
- **Worst cases:**
  - *Sound policy.* Every draw may read any stale image that has a descriptor in the bound heap. At the first
    draw of frame N+1 that is nearly every render target of frame N. Hundreds of megabytes per frame and `r = 0`
    for every edge: slower than one card.
  - *Optimistic policy.* Treat "overwritten before any visible read" as transient. This misclassifies images that
    are sampled before being re-rendered (previous colour, previous depth): silently stale input, one frame older
    than intended.
  - *Invisible writes.* Compute-written images without a layout trace, and BDA-written buffers, never raise `L`,
    so the tracker believes the non-owner is current when it is not.
  - *Large partially updated atlases.* Rule 3 forces the whole subresource across unless dirty regions are
    tracked. Use the union of scissor rectangles active at draws as the written region; `renderArea` is always the
    full framebuffer under vkd3d-proton (section 1).
- **Verification:** shadow AFR (section 6.1) with poison instead of stale data, plus the version-claim check
  (section 6.2).

### 4.3 (a) Everything on both devices, heavy present-only passes on the owner only

- **Idea:** the non-owner executes the command buffers that produce persistent state and skips those whose
  outputs die within the frame. This is NVIDIA's "broadcast" hint and AMD's "repeat the update once per GPU" and
  "Optimize 1x1".
- **Tracking at record time:** as (b), plus a per-command-buffer flag "writes a persistent-class resource" and the
  list of its inputs. At submit: replicate only if every input is current on the non-owner; otherwise fall back to
  transferring the outputs.
- **Where it is correct and cheap:** producers whose inputs are device-independent. Upload copies and mip
  generation (inputs are shadowed upload memory, identical on both), GPU simulation that reads only its own
  previous state and constants, shadow caches that depend only on geometry, small exposure chains.
- **Worst cases:**
  - *The closure of TAA history is the whole frame.* History is a function of the lit colour, so "run the
    persistent producers on both" degenerates to (c). (a) cannot handle temporal accumulation; those resources
    need (b), (d) or (e).
  - *Divergence.* A replicated producer that reads owner-only data (particles colliding with the depth buffer)
    runs on stale input on the non-owner. Each card then carries a self-consistent but different state, and the
    picture alternates between them at half the frame rate. This is silent unless verified.
  - *Cost.* If the replicated fraction of GPU time is `q`, the speed-up is at most `2 / (1 + q)`.
  - *Granularity.* With whole-command-buffer assignment, a command buffer mixing a cheap persistent pass with a
    heavy transient pass must be replicated whole or have its outputs transferred.
- **Verification:** in shadow AFR every replicated resource must be bit-identical on A and B at frame end
  (section 6.2). Divergence shows up there before it is visible.

### 4.4 (d) Accept staleness: per-device history

- **Idea:** do not sync selected persistent resources; each card accumulates its own history from its own frames.
  This is what `AFR-FriendlyD3D.exe`, "AFR friendly" mode, NVIDIA's TXAA advice and AMD's N-M advice amount to.
- **Tracking:** classification only.
- **Worst case [I]:** the engine still reprojects with one-frame motion vectors into a history that is two frames
  old, and each card sees only every other jitter sample. Expect ghosting in motion, reduced convergence, and
  flicker between two diverging histories. The vendors' version of this trick required the application to change
  its reprojection; a layer cannot.
- **Where it is acceptable:** slowly varying, low-impact state such as exposure, as an explicit per-resource entry
  in a title profile.
- **Verification:** cannot be bit-exact by definition. Only an error metric against the oracle (per-frame
  difference and a half-rate flicker measure) and human judgement.

### 4.5 (e) AFR front, fixed temporal tail on A [I]

- **Idea:** split each frame at one command-buffer boundary. The front (geometry, shadows, lighting) alternates
  between cards. The tail (upscaler or TAA, post-processing, UI, the swapchain blit) always runs on A. All history
  consumed by the tail stays on A, and the tail's inputs replace the backbuffer as the thing handed from B to A.
- **Why it fits this project:** the present is already pinned to A (DESIGN.md:60). With an upscaler the tail
  inputs are at render resolution (colour 13.1 MB, depth 6.6 MB, motion vectors 6.6 MB at the sizes above),
  comparable to the backbuffer transfer and far below the 57 MB of history that (b) moves every frame.
- **Tracking at record time:** as (b), plus identification of the cut and of the resources that cross it. A
  candidate cut marker when upscaling is active is the first pass whose target has the swapchain extent while
  earlier targets are smaller. This is a heuristic and needs oracle confirmation.
- **Worst cases:** A carries half the fronts plus every tail, so the speed-up is at most `1 / (0.5 (1 - s) + s)`
  for tail share `s` (1.74x at `s = 0.15`, 1.6x at `s = 0.25`). Temporal state inside the front (SSAO, SSR and
  volumetric histories, shadow caches) still alternates and still needs (a), (b) or (d). The crossing set suffers
  from the same invisible-read problem as (b).
- **Verification:** shadow AFR, with A's own front-plus-tail as the reference for the frames whose front ran on B.

### 4.6 (f) Frame pipelining [I, after NVIDIA part 2]

- **Idea:** B renders the first part of every frame, A the rest. No frame alternation, so temporal state never
  crosses cards except for back edges (a tail output read by the next frame's front).
- **Worst cases:** the crossing set moves every frame (NVIDIA's case: 87.3 MB, 14.6 ms, a 68 fps cap on PCIe 3.0
  x8). The speed-up is `1 / max(front, back)`, so it needs a cut near half the GPU time, which a layer can only
  place at a command-buffer boundary. Latency rises.
- **Tracking and verification:** as (e).

## 5. What must be tracked

### 5.1 Per-command-buffer access summary, built at record time

Built on the recording thread from arena memory (invariant 10), with no global lock. Order between command buffers
is unknown until submit, so the summary holds only what happens inside one command buffer.

| Event | Record |
|---|---|
| `vkCmdBeginRendering*`, `vkCmdBeginRenderPass*` | per attachment: image, subresource range, `loadOp`, `storeOp`, resolve target, whether the render area covers the subresource, suspend / resume flags. LOAD or a resuming pass is a read-modify-write; CLEAR or DONT_CARE over the full area is a full overwrite |
| Copy, blit, resolve, clear, fill, update | source ranges (visible reads); destination ranges and whether they cover the whole subresource |
| `vkCmdPipelineBarrier*` image transitions | old and new layout per subresource range. Old UNDEFINED is a discard. A transition to GENERAL on a STORAGE-capable image that is not always-GENERAL opens a UAV write window; the transition back closes it |
| `vkCmdSetScissor*` and draws | union of scissor rectangles while drawing into each attachment: the written region for dirty-rectangle tracking |
| Vertex, index, indirect and transform-feedback bindings | buffer byte ranges read, or written for transform feedback |
| Descriptor set binds and push descriptors | set identities, resolved against descriptor contents at submit; push descriptors name their images and buffers directly |
| Query reset / begin / end / timestamp / copy-results | pool and index ranges; copy-results is a read of query state and a write of a buffer range |
| `vkCmdExecuteCommands` | reference to the secondary's summary |
| Draw and dispatch counts, attachment area | cost hints; in profiling runs, layer-inserted timestamps at command-buffer boundaries give the positions `w` and `r` of section 3 |

Existing hooks to extend rather than duplicate: `gpu_write_image`, `gpu_write_xfb`, `shared_host`, `bound_sets`
and the `scope` directives (`codegen/mirror_overrides.txt:134-162`, `180-185`), and the storage read/write
reflection of WP11b (DESIGN.md:242-261).

### 5.2 Per-resource state and classification, updated at submit

- Versions `L`, `v[A]`, `v[B]`; last writer; frame of last full overwrite; bytes; dirty regions.
- Logical layout per subresource and the actual layout on each device.
- Class, learned over a sliding window of frames in the spirit of AMD's two heuristics:
  - **T (transient candidate):** in every frame in which it is touched, the first visible event is a full
    overwrite.
  - **P (persistent):** any frame whose first visible event is a LOAD use, a partial write, a copy-source use, a
    UAV window without a preceding discard, or no write at all while still referenced; also one half of a
    ping-pong pair (same extent and format, written on alternating frames; with two cards and aligned parity one
    card never writes it at all).
  - **U (unobservable):** GPU-written buffer ranges and always-GENERAL images. These default to P.
- Policy per resource: discard, transfer, replicate, tolerate. The default comes from the class and is overridden
  by a title profile.

### 5.3 Hazards created by skipping a command buffer on one device [I unless tagged]

- **Layouts.** The skipping device misses the transitions, so the application's next barrier names an `oldLayout`
  the device is not in. The skipping device needs a skeleton command buffer that moves every touched image from
  UNDEFINED to the command buffer's final logical layout. Discarding content there is harmless because it is stale
  already. A sync copy must likewise end in the logical layout.
- **Queries.** Timestamps and pipeline-statistics queries skipped on one device stay unwritten there; a later
  `vkCmdCopyQueryPoolResults(WAIT)` on that device can hang or lose the device ([V] `resource.c:10813-10814` for
  the AMD device-loss note). The skeleton must keep query state valid (resets, timestamps, empty begin/end pairs),
  and results must come from the device that executed the real work.
- **CPU-visible results.** Readback-class memory maps A directly and B's copy is private (DESIGN.md:215-217,
  invariant 18). For a frame executed only on B, every readback range B wrote must reach A's mapping before the
  application's fence or semaphore wait returns. Copy destinations are visible; compute writes into readback
  buffers are not, so diff mapped readback allocations on B at submit completion.
- **GPU timing feedback.** If the game drives dynamic resolution from GPU timestamps, skeleton timestamps on the
  skipping device are near zero. The value returned to the application must be the executing device's. Whether
  Darktide does this is unknown.
- **Async-compute and copy queues.** Ownership by wall-clock position relative to the present can put a producer
  and its consumer on different cards within one frame. Default such submits to both devices when their inputs are
  current on both; otherwise assign them to the current owner.
- **Multisampled persistent images.** They cannot go through image-to-buffer copies. Replicate their producers or
  refuse AFR for the title.
- **Frames in flight.** AFR needs the application to queue at least two frames (NVIDIA p.6; AMD p.9 recommends
  1+N). If Darktide under vkd3d-proton keeps fewer than two frames outstanding (docs/RECON.md section 5 measures
  this), no dependency strategy matters.

## 6. Automatic verification

### 6.1 Shadow AFR [I]

A executes every frame in full and presents: it is the reference, and the user sees a correct picture at one-card
speed. B behaves exactly as the AFR policy dictates: it skips A-owned frames (or runs their skeleton or replicated
subset), receives the transfers the policy schedules, and renders its own frames from that state. For each B-owned
frame, compare B's backbuffer with A's backbuffer for the same frame.

- Works on lavapipe with one physical device as both A and B, with an expected difference of exactly zero.
- Works on two real cards before any pacing or present-handover code exists.
- Tests the B side against a full reference; swap roles to test the A side.
- A first run with policy "transfer everything stale at frame start" must match exactly. That validates the
  mechanism (versions, copies, layouts) separately from the policy.

### 6.2 Make missed dependencies loud

- **Poison instead of stale.** In test mode, when the policy decides not to sync a resource, overwrite it on the
  skipping device with a recognisable pattern (NaN or saturated magenta). A one-frame-old history differs from the
  correct one by almost nothing in a static scene and would pass an image-difference threshold; poison does not.
- **Version-claim check.** At frame end in shadow mode, every resource the tracker claims is current on B must be
  bit-identical to A's copy (checksums computed per device). This catches invisible writes (compute and BDA) and
  diverged replicated producers long before the final image shows them.
- **Noise floor.** Run the same comparisons in plain mirror mode first. Anything non-zero there is undefined-read
  or race noise and sets the threshold for real hardware.

### 6.3 Profile discovery by fault injection [I]

Starting from the all-synced baseline, withhold one candidate at a time (poisoned), and keep the change if the
output and the version-claim check still pass over a scripted run. Then bisect the sync point of each remaining
dependency over submit positions to find its true read position `r`. The result is a per-title profile: resource
signature (format, extent, usage, creation order, debug name if present), policy, and latest safe sync point. This
automates what NVIDIA and AMD staff did by hand for each game. Profiles must be keyed to game build and settings,
since resolution, upscaler mode and quality presets change the resource set.

### 6.4 In production

Every K-th frame, execute on both devices and compare checksums of the backbuffer and the P-class set. A mismatch
drops the title to mirror or pass-through and logs the resource. This is the only defence against a game patch
invalidating a profile.

### 6.5 Synthetic scenarios for `wdb_smoke` (lavapipe CI)

Each has a known inter-frame structure, an expected tracker classification, and must match the both-devices run:

1. Ping-pong accumulation (raster TAA shape).
2. In-place accumulation with LOAD.
3. Compute accumulation through a storage image (upscaler shape).
4. Cache updated every K frames, read every frame (AMD's shadow example).
5. Single image sampled and then fully re-rendered in the next frame (previous-colour trap: the optimistic
   classifier must fail here, and the oracle must catch it).
6. Partial-region updates of one image by alternating frames (AMD Figure 3).
7. 1x1 exposure chain with CPU readback.
8. Simulation state in a buffer written through a device address (invisible write).
9. Timestamp query written in frame N and resolved in frame N+1.
10. Readback of a B-owned frame through a fence wait.
11. Producer on a second queue consumed by the graphics queue in the same frame.

## 7. Suggested order of work [I]

1. **Dependency recon, observe-only.** Add the access summary and the tracker to mirror mode with no change in
   execution. `record_only` B is enough, so this runs on the owner's single RX 9070 XT today. Log per frame: class
   of every GPU-written resource, bytes of the P and U sets, write positions from layer timestamps, candidate
   cuts, frames in flight. An offline tool evaluates section 3's bound for policies (b), (e) and (f).
2. **Go / no-go** on those numbers together with `p2p_bench`: if P-class bytes per frame divided by link
   throughput exceeds half the frame time, (b) cannot scale and (e) is the remaining candidate.
3. **Shadow AFR on lavapipe** with the scenarios of 6.5, starting from "transfer everything stale".
4. **Policies and discovery**, still in shadow mode.
5. Only then real alternation, pacing and the present path.

## 8. Design consequences

**Do**

- Do treat Stage 1 mirror as the permanent correctness fallback and the default for any title or settings
  combination without a verified profile.
- Do implement one mechanism (version vectors per image subresource and per buffer byte range, sync-before-read at
  submit time) and express replicate, transfer, discard and tolerate as per-resource policies on top of it.
- Do make the present handover an ordinary instance of that mechanism: the swapchain blit is pinned to A and its
  source image is a visible read.
- Do build the tracker in observe-only mode first and gate Stage 2 on its Darktide numbers: persistent bytes per
  frame, write positions, frames in flight.
- Do treat partial writes as read-modify-write, and track dirty regions from scissor rectangles for large atlases.
- Do hide `VK_KHR_unified_image_layouts` in afr mode (today `FORWARD ?` in `codegen/mirror_allow.txt:52`) so that
  layout transitions remain a trace of D3D12 resource states; it is the only write signal for compute-written
  images.
- Do keep `VK_EXT_descriptor_buffer`, `VK_EXT_descriptor_heap` and the ray tracing extensions hidden in afr mode.
- Do execute upload-sourced copies on both devices always; shadowed upload memory already makes their inputs
  identical.
- Do give the skipping device a skeleton command buffer that fixes image layouts and keeps query state valid.
- Do copy B-written readback ranges into A's mapping before releasing the application's wait on a B-owned frame.
- Do build shadow AFR, poison-on-skip and the version-claim check before any policy that skips work, and run the
  mirror-mode noise floor first.
- Do key profiles to game build, resolution and upscaler mode, and keep a periodic both-devices audit frame in
  production.
- Do evaluate the fixed temporal tail (4.5) against history transfer (4.2) on the recon data before committing to
  pure AFR; with an upscaler it moves fewer bytes and removes the largest inter-frame edge.

**Don't**

- Don't ship a sound-by-construction "sync everything that might be read" policy as the performance path: with
  bindless reads it serialises the cards.
- Don't rely on "overwritten before use" without the oracle: reads are invisible, and previous-colour and
  previous-depth patterns defeat it.
- Don't assume compute-written images or GPU-written buffers are transient or current: there is no discard signal
  for them and BDA writes are unobservable. Default them to persistent.
- Don't track staleness per `VkBuffer` (vkd3d-proton suballocates from global buffers) or per whole image (AMD's
  whole-resource granularity both over-transferred and corrupted).
- Don't replicate a producer whose inputs are not current on the non-owner; the two cards diverge silently.
- Don't expect replication to handle TAA or upscaler history: its dependency closure is the whole frame.
- Don't adopt per-device history (accept staleness) as a default; allow it only per resource in a profile.
- Don't skip a command buffer that writes queries on a device that will later resolve them with WAIT.
- Don't compare shadow-AFR output with an image threshold alone on static scenes; stale history hides there.
- Don't make per-pass device decisions at record time; ownership is known only at submit. Either accept
  command-buffer granularity or add a layer-side command encoder.

## 9. Unverified or open

- Darktide's engine internals (pass order, number of command lists per frame, whether descriptors are rewritten
  per draw or persistent, async compute use, dynamic resolution from GPU timestamps) are unknown. The feature list
  (FSR 2, DLSS, XeSS, ray-traced reflections and RTXGI) comes from press coverage, not a primary source.
- The FSR 2 resource sizes in section 3 follow the FSR 2 README; the version and settings Darktide uses were not
  checked.
- NVIDIA's 2021 end-of-profiles statement was read only through news reports quoting it.
- Unreal Engine's explicit AFR handling of temporal effects could not be confirmed in public documentation and is
  not used in this report.
- Whether RADV and lavapipe in the target Mesa versions expose `VK_KHR_unified_image_layouts` was not checked.
- The claim that `vkQueueSubmit` call order across vkd3d-proton queues respects data dependencies rests on reading
  two functions, not on a trace.
- The cost model of section 3 and every speed-up figure derived from it are a model, not a measurement.
- Bit-exact A/B determinism on two RX 9070 XT under RADV is expected but unmeasured.
- The cut heuristic for the fixed tail (first pass at swapchain extent) is untested.
