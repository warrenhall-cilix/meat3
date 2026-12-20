# vkd3d-proton frame structure as seen by a Vulkan layer (WDB Stage 2, AFR)

Angle: `vkd3d-frame-structure`. Date: 2026-11-17.

## 0. Sources and how to read this

Every statement is tagged **[V]** (read in a primary source, cited) or **[I]** (my inference from verified facts).

| Short name | What | Revision read |
|---|---|---|
| `vkd3d:` | vkd3d-proton, `libs/vkd3d/…` unless a path is given (github.com/HansKristian-Work/vkd3d-proton) | master `bfdb811c6d7c` (2026-11-17), shallow clone |
| `mesa:` | Mesa (gitlab.freedesktop.org/mesa/mesa), raw files from `main` | `01638af5` (2026-11-17) |
| `wdb:` | /Users/user/Desktop/ClaudeCode/wdb | working tree |

Version caveat: the vkd3d-proton that the owner's Proton ships is older than master. Three things below changed over releases and
must be confirmed from a Stage 0 log, not assumed: virtual (CPU-side) fences, the staggered-submit logic (2.14,
`vkd3d: CHANGELOG.md:304-306`), and forcing `GENERAL` layout under `VK_KHR_unified_image_layouts`.

## 1. Bottom line

1. **Present is asynchronous and happens on a vkd3d thread, not the game's.** `IDXGISwapChain::Present` only enqueues a callback on
   the D3D12 queue's submission thread; that thread acquires the swapchain image, blits the game's backbuffer into it, presents, and
   then signals a "frame complete" timeline with an empty submit. Acquire is at the *end* of the frame, so it is useless as a
   frame-begin marker. [V §4]
2. **The game's backbuffers are ordinary images.** The only place the real swapchain image is touched is one `vkCmdBlitImage`
   (or one fullscreen draw) recorded by vkd3d-proton immediately before the present. Its source image is the AFR handover object,
   and it is identified with certainty at record time. [V §4]
3. **A frame has an exact, layer-observable end marker that is 1:1 with DXGI `Present`**: the empty `vkQueueSubmit2` that signals
   the swapchain's `vk_complete_semaphore` with `present_count`. `vkQueuePresentKHR` is *not* 1:1 (0 to 4 per `Present`). [V §4, §8]
   *Correction (observed on v3.1, `vkd3d-on-wdb.md` section 4): the frame-complete signal is not a separate empty submit but an
   empty second batch (no command buffers, signals `vk_complete_semaphore`) inside the blit's `vkQueueSubmit2`, submitted
   before `vkQueuePresentKHR`. The boundary is the same; code must match on the batch, not on a whole empty submit.*
4. **Submits for one frame arrive from several threads on several `VkQueue`s**, and on RADV every D3D12 DIRECT queue shares the one
   graphics `VkQueue`. Ordering is exact only on the present queue's own submission thread; everything else has to be attributed
   through semaphore edges. [V §2, §3, §8]
5. **Ordinary `ID3D12Fence` objects have no Vulkan semaphore at all.** Each `VkQueue` has one `submission_timeline` that every
   command-buffer batch signals with the next integer; fences are resolved on the CPU by a worker that `vkWaitSemaphores` on it.
   Therefore every submit must signal on *both* devices in AFR, waits and counter reads must cover both, and
   `(submission_timeline, value)` is a ready-made unique submit id. [V §3]
6. **Frame pacing is decided by when the layer lets `vk_complete_semaphore` waits return.** With the default internal latency of 3,
   two GPU frames can be in flight (enough for two cards). If Darktide uses a waitable swapchain at latency 1, GPU frames never
   overlap and AFR yields nothing unless the layer answers that wait early. [V mechanics, I consequence, §4.3]
7. **What the layer cannot see is the real obstacle, not the frame boundary**: reads and UAV writes go through a bindless heap and
   raw buffer addresses. Per-image D3D12 state transitions *are* visible as per-image barriers; buffers are not. [V §6]

## 2. Threads and queues

### 2.1 Threads that call Vulkan [V]

| Thread (name) | Count | Vulkan calls it makes | Source |
|---|---|---|---|
| Game threads | n | record `vkCmd*` into command buffers; host-side calls (`vkUpdateDescriptorSets`, create/destroy, map); **no** `vkQueueSubmit2` except the memory-transfer flush below | `vkd3d: command.c:24047-24440` (ExecuteCommandLists only builds a list and enqueues), `24466-24506` |
| `vkd3d_queue` | one per `ID3D12CommandQueue` | all `vkQueueSubmit2` for that D3D12 queue, `vkQueueBindSparse`, and for the swapchain's queue: `vkAcquireNextImageKHR`, blit recording, `vkQueuePresentKHR`, swapchain create/destroy; CPU `vkWaitSemaphores` in some paths | `command.c:26519-26685` (name at `26534`) |
| `vkd3d_fence` | one per `ID3D12CommandQueue` | `vkWaitSemaphores(submission_timeline >= v, UINT64_MAX)` for every Signal and every ExecuteCommandLists; then signals D3D12 fences / Win32 events and releases command allocators on the CPU | `command.c:619-760`, `25959-25973` |
| `vkd3d-swapchain-sync` | one per swapchain | `vkWaitForPresent(2)KHR`, or without present-wait `vkWaitSemaphores(vk_complete_semaphore >= present_count, UINT64_MAX)`; then releases the frame-latency semaphores | `swapchain.c:3609-3723` |
| memory transfer thread | 1 | submits clears / `WriteToSubresource` copies to an internal compute queue | `memory.c:132-165`, `496-523` |

Details that matter:

- A `vkd3d_queue` thread drains a strict FIFO of `WAIT, SIGNAL, EXECUTE, BIND_SPARSE, CALLBACK, DRAIN, RESOURCE_RETAIN` items
  (`vkd3d_private.h:3765-3775`, `command.c:26540-26549`). `Present` is a `CALLBACK` item in the same FIFO as that queue's
  ExecuteCommandLists (`swapchain.c:1216`, `command.c:26439-26446`, `26660-26665`). So on the present queue's thread, "frame N's
  submits, then present N, then frame N+1's submits" is guaranteed.
- `VkQueue` access is serialised by a mutex per physical queue (`command.c:300-320`).
- ExecuteCommandLists first flushes pending memory clears **on the calling game thread**, which can issue a `vkQueueSubmit2` to
  the internal compute queue from a game thread (`command.c:24076`, `memory.c:496-523`), and adds a wait on that clear to the next
  submit of every queue (`memory.c:535`, `command.c:379-390`).
- Thread names are set with `SetThreadDescription` under Wine (`vkd3d: include/private/vkd3d_threads.h:262-282`). Whether that
  reaches the Linux `comm` name the layer can read is not verified; use thread ids, not names.

### 2.2 D3D12 queue to `VkQueue` mapping on RADV [V]

vkd3d-proton picks families by flags (`vkd3d: device.c:3015-3056`), creates at most 4 queues per family (`device.c:3079`), and
assigns each D3D12 queue to the `VkQueue` of its family with the fewest D3D12 queues on it (`command.c:3053-3073`). RADV's families
(`mesa: src/amd/vulkan/radv_physical_device.c:3030-3140`):

| D3D12 queue type | vkd3d family rule | RADV result |
|---|---|---|
| DIRECT | `GRAPHICS\|COMPUTE` | general family, **`queueCount = 1`** (`radv_physical_device.c:3066-3075`): every DIRECT queue shares one `VkQueue` |
| COMPUTE | `COMPUTE` without `GRAPHICS` | compute family, `queueCount` = number of kernel compute rings, capped at 4 by vkd3d |
| COPY | `TRANSFER` without `GRAPHICS\|COMPUTE`, else the COMPUTE family (`device.c:3044-3048`) | compute family, unless RADV's transfer queue is enabled by experimental flag or drirc (`radv_physical_device.c:110-126`) |
| internal (clears, uploads via `WriteToSubresource`) | COMPUTE family (`device.c:3050`, `memory.c:146-147`) | a compute queue |
| sparse | dedicated `SPARSE_BINDING` family if present | dedicated sparse family (`radv_physical_device.c:3129-3137`); WDB hides sparse (D8) |

- `VKD3D_CONFIG=single_queue` forces COMPUTE and COPY onto the graphics family with one queue (`device.c:3052-3056`, `3082-3083`;
  `vkd3d: README.md:210`). Each D3D12 queue keeps its own submission thread, so calls still interleave, but there is then exactly
  one `VkQueue` and one `submission_timeline`.
- When several D3D12 queues share a `VkQueue` and are active within 1 s of each other, vkd3d-proton switches to **staggered
  submission**: one `vkQueueSubmit2` per small group of command buffers with a CPU `vkWaitSemaphores` on the previous group in
  between (`command.c:25584-25648`, `25784-25806`, `25921-25935`), and resolves cross-queue fence waits on the CPU
  (`command.c:24648-24701`, `25051-25065`). Off with `VKD3D_CONFIG=no_staggered_submit`.
- lavapipe exposes one family with 2 queues (`mesa: src/gallium/frontends/lavapipe/lvp_device.c:1770-1779`, `LVP_NUM_QUEUES 2`),
  so a two-`VkQueue` scenario is testable there, a graphics-plus-compute-family one is not.

## 3. From D3D12 calls to Vulkan submits

### 3.1 ExecuteCommandLists [V]

- One D3D12 command list is **several** `VkCommandBuffer`s: one per "iteration" plus optional query-reset, post-indirect-barrier,
  fixup and cleanup buffers (`command.c:24104-24142`, `24261-24358`). They are allocated from the command allocator's pool and
  begun **without** `ONE_TIME_SUBMIT` unless a debug flag is set (`command.c:2177-2178`).
- One ExecuteCommandLists call normally becomes **one `vkQueueSubmit2` with one or two batches** (`command.c:25650-25975`):
  - optional batch 0: a vkd3d-owned "transition" command buffer (initial `UNDEFINED -> common layout` barriers and query-heap
    init for resources used for the first time), signalling a private timeline (`command.c:25717-25751`, `25410-25515`);
  - main batch: all command buffers of all lists, in order. Waits: the transition timeline, plus accumulated waits (below).
    Signals: `submission_timeline = ++count` (`command.c:25765-25769`), and on the last batch a **binary "serializing"
    semaphore** that the queue's next submit waits on (`command.c:25875-25881`, `24904-24912`). The binary semaphore exists only
    when the driver has no barrier command buffer, which includes RADV (`command.c:109-115`, `163`, `26736-26740`).
- All rendering uses dynamic rendering; there is no `vkCmdBeginRenderPass` anywhere in `libs/vkd3d`. Suspend/resume across command
  buffers is a tiler-only workaround (`command.c:6041`, `8818`), not used on RADV.
- After the submit, the queue's `vkd3d_fence` worker waits on that submit's timeline value and only then lets the command
  allocators be reset (`command.c:25959-25973`). **A completed wait is vkd3d-proton's licence to reset pools and free resources.**

### 3.2 Fences [V]

- A non-shared `ID3D12Fence` has no Vulkan object: `timeline_semaphore` is "only used for shared semaphores"
  (`vkd3d_private.h:672-673`; asserts at `command.c:25025`, `25087`).
- `ID3D12CommandQueue::Signal(f, v)` on the submission thread: records `(this queue's submission_timeline, last submitted value)`
  as a pending update and asks the fence worker to wait for it (`command.c:25075-25113`). It may first issue an **empty
  `vkQueueSubmit2`** carrying pending waits and a `submission_timeline` signal (`command.c:24930-24971`, `26581`).
- `ID3D12CommandQueue::Wait(f, v)` on the submission thread (`command.c:25015-25073`, `1001-1101`):
  1. blocks on a CPU condition variable until a signal reaching `v` has been *submitted* (wait-before-signal is handled entirely
     on the CPU);
  2. if that signal was submitted on the same `VkQueue`: nothing reaches Vulkan, submission order is relied on
     (`command.c:1069-1081`);
  3. otherwise the wait becomes `(other queue's submission_timeline, value)`, either as a CPU `vkWaitSemaphores` on the submission
     thread (shared-queue case) or as a wait entry on that queue's **next** `vkQueueSubmit2` (`command.c:25066-25072`,
     `24825-24856`).
- Before a submit, waits whose counter has already been reached are **dropped** after a `vkGetSemaphoreCounterValue`
  (`command.c:24858-24883`).
- `ID3D12Fence::Signal` from the CPU and `GetCompletedValue` never reach Vulkan (`command.c:1500-1507`, `1163-1181`,
  `1392-1413`). `vkSignalSemaphore` is only used for shared (cross-process) fences (`command.c:1961-1978`).

Consequences:

- [I] `wdb: docs/DESIGN.md` "Deviations" says vkd3d-proton implements `ID3D12Fence::Signal` with `vkSignalSemaphore`. On master it
  does not. The flush-before-signal hook is still right for shared fences, and nothing is lost: a CPU signal can only release GPU
  work by letting a submission thread proceed to a `vkQueueSubmit2`, where the layer flushes anyway.
- [I] Cross-queue dependencies are visible to the layer as (a) timeline waits on another queue's `submission_timeline` in
  `pWaitSemaphoreInfos`, or (b) a `vkWaitSemaphores` on such a timeline by a `vkd3d_queue` thread just before its next submit.
  Same-`VkQueue` dependencies are visible only as call order.

### 3.3 All sites that submit [V]

`vkQueueSubmit2` is called from exactly these places (`grep` over `libs/vkd3d`): ExecuteCommandLists (`command.c:25899`, split
path `25551/25558`), pending-wait flush (`24961`), queue drain at teardown (`272`), shared-fence signal (`25179`, `25189`), external
queue release for interop (`26882`), memory transfer (`memory.c:523`), and the swapchain (`swapchain.c:398`, `2378`, `2722`).
`vkQueueSubmit` (v1) is never used. `vkQueueWaitIdle` appears only at swapchain destruction without `swapchain_maintenance1`
(`swapchain.c:1686-1692`) and at teardown.

## 4. The DXGI swapchain (`dxgi_vk_swap_chain`)

### 4.1 Objects [V]

- **User backbuffers**: `BufferCount` committed D3D12 render-target textures created through the normal resource path
  (`swapchain.c:753-782`, `784-849`); the game gets them from `GetBuffer` (`swapchain.c:694-701`) and renders into them like any
  other texture. The current index advances by one per `Present`, modulo `BufferCount` (`swapchain.c:1218`). They are reallocated
  on `ResizeBuffers` after waiting for outstanding blits (`swapchain.c:851-907`).
- **Real swapchain**: created lazily *inside the present callback* (`swapchain.c:2088-2340`): `minImageCount = max(3, caps.min)`
  (`2227`), usage `COLOR_ATTACHMENT | TRANSFER_DST` (`2219`), exclusive sharing, present mode FIFO for `SyncInterval > 0`, else
  IMMEDIATE, else MAILBOX, else FIFO (`2198-2211`). Without `swapchain_maintenance1` a vsync toggle recreates the swapchain
  (`2342-2352`). It is recreated on OUT_OF_DATE / SUBOPTIMAL, format or colour-space change.
- **Sync objects** (`swapchain.c:222-257`, `1627-1649`): two timelines, `vk_complete_semaphore` (value = `present_count`) and
  `vk_internal_blit_semaphore`; a ring of 16 binary acquire semaphores; one binary release semaphore per swapchain image; one blit
  command buffer per swapchain image index.

### 4.2 One `Present`, call by call [V]

Game thread, `dxgi_vk_swap_chain_Present` (`swapchain.c:1121-1241`): fill a request, `user.present_count++`, enqueue the callback
(`1216`), advance the backbuffer index (`1218`), then block on the internal frame-latency semaphore (`1227-1228`). No Vulkan call.

Present queue's `vkd3d_queue` thread, `dxgi_vk_swap_chain_present_callback` (`swapchain.c:3195-3242`), in this order:

| # | Vulkan calls | Source |
|---|---|---|
| 0 | empty `vkQueueSubmit2` if waits are pending | `command.c:26663`, `24930-24971` |
| 1 | only when needed: `vkQueueWaitIdle`, destroy and create swapchain, `vkGetSwapchainImagesKHR`, image views, blit pipeline | `swapchain.c:1667-1718`, `2088-2340` |
| 2 | `vkAcquireNextImageKHR(timeout = UINT64_MAX, binary semaphore, no fence)` | `swapchain.c:2788-2827` (`2817`) |
| 3 | CPU `vkWaitSemaphores` on the internal blit timeline for the last blit that used this image index; then `vkResetCommandBuffer` / `Begin` / barrier / **`vkCmdBlitImage(user backbuffer -> swapchain image, LINEAR)`** / barrier to `PRESENT_SRC` / `End` | `swapchain.c:2665-2675`, `2478-2549`, `2587-2610` |
| 4 | `vkQueueSubmit2`, **2 batches**: {wait acquire sem; blit cmd buffer; signal release sem}, {signal internal blit timeline; signal the queue's `submission_timeline`} | `swapchain.c:2681-2722` |
| 5 | `vkQueuePresentKHR(same VkQueue, wait release sem, 1 swapchain)`; with the extensions WDB hides, no `pNext` | `swapchain.c:3022-3029`, `3113-3117` |
| 6 | **empty `vkQueueSubmit2`: no waits, no command buffers, one signal `vk_complete_semaphore = present_count`** | `swapchain.c:2354-2379`, called at `3226` |
| 7 | hand the entry to `vkd3d-swapchain-sync` | `swapchain.c:3229`, `512-526` |

Variations:

- Step 3 uses `vkCmdBeginRendering` + push descriptor + a 3-vertex draw instead of the blit when the swapchain extent differs from
  the DXGI size under `DXGI_SCALING_NONE`, or when the backbuffer was never rendered (`swapchain.c:2462-2464`, `2550-2585`).
- Steps 1-5 are retried up to 3 more times on `OUT_OF_DATE` (`swapchain.c:3002-3006`, `3147-3151`) and skipped entirely when the
  surface is lost or no swapchain can be created (`2989-2991`, `3013-3014`). **Step 6 runs exactly once per `Present` in every
  case**; the source says so: "Guarantee a 1:1 ratio of Present() calls to increments here" (`swapchain.c:2364-2365`).
- The blit and present use the `VkQueue` of the D3D12 queue the swapchain was created on (`swapchain.c:1544`, `2679`, `3113`).
  On RADV that is the single graphics queue.

### 4.3 Frame latency and pacing [V mechanics]

- Internal semaphore: created with `latency - 1` permits, default latency 3, override `VKD3D_SWAPCHAIN_LATENCY_FRAMES=1..16`
  (`swapchain.c:1586-1625`). `Present` takes one permit after enqueueing (`1053-1119`); the sync thread returns one when a
  present is "complete" (`3705-3706`). So `Present(k)` returns once present `k-2` is complete: **two frames can be incomplete on
  the GPU while the CPU builds a third**.
- Application-visible waitable object (`DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT`): a second semaphore with
  `frame_latency = 1` permit initially (`swapchain.c:1572-1583`), raised by `SetMaximumFrameLatency` (`921-948`), released by the
  sync thread per completed present (`3686-3703`). vkd3d-proton logs `Enabling frame latency handles.` at INFO when the game uses
  it (`1574`); INFO lines are printed at the default log level (`vkd3d: libs/vkd3d-common/debug.c:40-46`, `96-97`).
- "Complete" is: with present-wait, `vkWaitForPresent(2)KHR`; without it (WDB hides it), the empty submit of step 6 completing,
  i.e. `vkWaitSemaphores(vk_complete_semaphore >= present_count)` on the sync thread (`swapchain.c:3634-3662`). (On v3.1 that
  "empty submit" is an empty batch inside the blit submit: see the correction under 1.3 and `vkd3d-on-wdb.md` section 4.) On RADV an empty
  batch's signals are tied to the last submission of that queue (`mesa: src/amd/vulkan/winsys/amdgpu/radv_amdgpu_cs.c:1188-1270`),
  so "complete" means "the blit of this present has finished on the GPU".
- [I] Therefore the layer, by deciding when that wait returns, decides how far the game runs ahead. For a frame rendered on B the
  correct moment is when its handover blit has finished on A. If the game uses the waitable object at latency 1, CPU frame `k+1`
  cannot start before GPU frame `k` is complete, the two cards never overlap, and the only cure inside the layer is to report
  completion one frame early for that one wait site (the sync thread is the only thread that waits on this semaphore with
  successive values; the same semaphore is also waited on for `ResizeBuffers` drains at `swapchain.c:485-488`, `506`, which must
  stay exact).
- Stingray itself keeps the simulation at most one frame ahead of the render thread ("make sure the simulation doesn't run more
  than one frame ahead of the renderer", https://bitsquid.blogspot.com/2017/02/stingray-renderer-walkthrough-6.html) [V]; that
  limit is on the CPU side and does not shorten the GPU queue.

## 5. Extensions and features vkd3d-proton needs or leans on

Hard requirements checked at device creation [V] (`vkd3d: device.c:2627-2666`): `samplerMirrorClampToEdge`, robustness2
(`robustBufferAccess2`, `robustImageAccess2`, `nullDescriptor`), `shaderDrawParameters`, push descriptors, maintenance5 and
maintenance6. Everything else is in the optional list (`device.c:63-183`).

| Area | What vkd3d-proton does [V] | Under WDB (`wdb: codegen/ext_policy.txt`, `mirror_allow.txt`) |
|---|---|---|
| Buffer device address | every buffer gets `SHADER_DEVICE_ADDRESS` (`resource.c:252`), allocations get `DEVICE_ADDRESS` (`memory.c:1544`, `2415`); root SRV/UAV always, and root CBV on AMD, are passed as raw addresses (`state.c:7796-7804`). It **turns `bufferDeviceAddressCaptureReplay` off** in the features it enables (`device.c:2543`) | the layer must enable capture/replay itself on both devices; the app will never ask |
| Descriptors | preference order: descriptor heap, descriptor buffer, mutable descriptor sets (`state.c:7751-7853`); without descriptor buffers it uses `VkDescriptorSet`s with `MUTABLE` bindings and typed/SSBO offset buffers (`7756-7792`, `7818-7822`) | heap and buffer hidden, so the descriptor-set path is taken; `vkUpdateDescriptorSets` / `VkCopyDescriptorSet` from game threads at any time |
| Rendering | dynamic rendering only; `KHR_unified_image_layouts` when offered forces **every image to `GENERAL`** (`resource.c:1126-1140`, `vkd3d_private.h:6310-6313`); RADV offers it on GFX11+ (`mesa: radv_physical_device.c:808`), lavapipe too (`lvp_device.c:230`) | listed `FORWARD # ?`: keep it (§6) |
| Present | `swapchain_maintenance1` (present fence, mode switch without recreation), `present_id/wait(2)`, `EXT_present_timing`, `KHR_present_mode_fifo_latest_ready` (`swapchain.c:1436-1523`, `3031-3111`) | all hidden or not allow-listed: fallback paths of §4 apply; `vkQueueWaitIdle` on swapchain destroy |
| Latency | `NV_low_latency2` (per-submit `VkLatencySubmissionPresentIdNV`, out-of-band queue); `AMD_anti_lag` through `IAmdExtAntiLagApi` (`device_vkd3d_ext.c:1532-1569`, `device.c:3762-3768`) | NV absent on AMD; anti-lag hidden, so the game's Anti-Lag 2 interface is not offered |
| Sparse | reserved resources through a dedicated sparse queue and `vkQueueBindSparse` on the submission thread (`command.c:26369`); tier 0 without the features (`device.c:8987-8997`) | hidden (D8) |
| External memory | `KHR_external_memory_win32` / `external_semaphore_win32` for shared resources and shared fences; `EXT_external_memory_host` for `OpenExistingHeapFromAddress` (`memory.c:1230-1233`, `heap.c:287-290`) | not offered to the app |
| Host image copy | not used (no reference in `libs/vkd3d`) | n/a |
| Ray tracing, DGC | optional (`device.c:71-75`, `115`) | hidden: Darktide's RT options cannot be enabled |

## 6. What the layer can and cannot see about resource use

- **Per-image state transitions are visible.** Every D3D12 `ResourceBarrier` transition on a texture adds a
  `VkImageMemoryBarrier2` for that image, with stage/access masks derived from the before and after D3D12 states, even when the
  Vulkan layout does not change (`command.c:14191-14225`, `13612-13685`, `13523-13537`). [V]
- **Buffers are not.** A buffer transition only widens one global `VkMemoryBarrier2` (`command.c:14227-14235`). [V]
- **Reads and UAV writes are not.** Shader access goes through the bindless heap (one big set bound once) and through raw
  addresses; `wdb: docs/DESIGN.md` already records the BDA blind spot. Attachments, transfer sources and destinations stay exact. [V]
- [I] So "which images does frame N write that frame N+1 reads" is answerable for images that change D3D12 state (render target
  to shader resource and back, the common case for history and shadow targets) and for attachments and copies, and is **not**
  answerable for images that stay in `UNORDERED_ACCESS` and for any buffer.
- **Layout divergence.** D3D12 states persist across frames. Without unified layouts they map to different Vulkan layouts
  (`command.c:13260-13305`), so a device that skips a frame's command buffers ends up with images in layouts vkd3d-proton no
  longer assumes. With unified layouts every image stays `GENERAL` after its first transition and this class of divergence
  disappears. [V mapping, I consequence]
- **One-shot initialisation.** The `UNDEFINED -> common` transition and query-heap init are emitted once per resource, in the
  transition batch of whichever submit first uses it (`command.c:25435-25457`). A device that skips that batch never gets it. [V]

## 7. Darktide

| Fact | Status | Source |
|---|---|---|
| D3D12 is the only render path in use ("DX12 is always used internally (DirectStorage enabled), DX11 flag ignored"; "no DX11 fallback available") | user reports, not Fatshark | https://forums.fatsharkgames.com/t/linux-proton-reproducible-dx12-renderer-deadlock-ri-wait-for-fence-present-frame/117965 ; https://github.com/HansKristian-Work/vkd3d-proton/issues/3072 |
| Engine threads: `main` (`Application::update` -> `RI::wait_for_fence`) and `renderer` (`RI::present_frame` -> `present_windows` -> `present`); a `d3d12_resource_context::dispatch` scope exists | [V] from the game's own stall dump quoted in the issue | vkd3d-proton issue #3072 |
| Swap chains are owned by the render thread; a texture streamer loads mips in and out by screen coverage | [V] for Stingray, [I] for Darktide | https://bitsquid.blogspot.com/2017/02/stingray-renderer-walkthrough-6.html |
| DLSS, Reflex, ray-traced reflections and RTXGI announced | [V] | https://www.nvidia.com/en-gb/geforce/news/warhammer-40k-darktide-dlss-reflex-ray-tracing |
| FSR 3.1 frame generation added in 1.5.0, defaulted on, reset to off in hotfix 1.5.4; XeSS available as an upscaler | search summaries of Fatshark notes, not read in full | https://forums.fatsharkgames.com/t/hotfix-51-1-5-4-patch-notes/100341 |
| Whether Darktide uses async compute, how many command queues it creates, `BufferCount`, waitable swapchain, per-frame fence waits | **unknown**; no public source found | Stage 0 recon |

What each means for AFR [I unless noted]:

- **Temporal AA and every temporal upscaler (TAA, FSR 2/3 upscaling, XeSS, DLSS)** read last frame's output and internal history.
  Under AFR that history was produced on the other card. This is the main per-frame cross-card dependency and is independent of
  how frames are delimited. FSR/XeSS internals are compute passes writing through UAVs, i.e. in the blind spot of §6 unless their
  images change state between passes.
- **Frame generation (FSR 3.1; DLSS FG is NVIDIA-only)** presents more than once per rendered frame and adds a second DIRECT
  queue and its own present/pacing threads; vkd3d-proton's own comment: "UI composition and presentation are submitted mid-frame
  without any explicit synchronization between the two graphics queues" (`command.c:25637-25642`) [V]. A per-present alternation
  is meaningless with it. It must be off.
- **Ray tracing**: unavailable because WDB hides the extensions.
- **Reflex / Anti-Lag 2**: not offered (NV extension absent, AMD extension hidden); no frame markers reach Vulkan.
- **Texture streaming and uploads** are continuous, not frame-local, and must land on both cards.

## 8. A layer-observable definition of "frame"

### 8.1 Objects the layer must learn (all recognisable from call shape) [V shapes, I procedure]

- `Qp`, `Tp`: the `VkQueue` and the thread of the first `vkQueuePresentKHR` for a swapchain. `Tp` is the `vkd3d_queue` thread of
  the D3D12 queue that owns the swapchain and never changes for that swapchain.
- `S_sub(Q)`: the timeline semaphore that command-buffer batches on `Q` signal with consecutive integers.
- `S_complete(sc)`: the timeline semaphore signalled by the empty submit that `Tp` issues right after `vkQueuePresentKHR`;
  values 1, 2, 3, ...
- The **present blit**: the command buffer in which a swapchain image is the destination of `vkCmdBlitImage` or a colour
  attachment. It is recorded on `Tp` immediately before its submit; its source image (or sampled view) is the frame's backbuffer.

### 8.2 Definition

- **Frame end `E(n)`** = the `vkQueueSubmit2` on `Qp` from `Tp` that signals `S_complete = n`. (Equivalent in the normal case:
  the present-blit submit followed by `vkQueuePresentKHR`. Use `E(n)` because it also exists when the present was skipped or
  retried.)
- **Frame `n`** = everything submitted between `E(n-1)` and `E(n)` *in `Tp`'s call order*, plus the work attributed to it by the
  rules below. The owner device of frame `n` must be fixed no later than `E(n-1)`.
- **Backbuffer of frame `n`** = the source image of the present blit that precedes `E(n)`.

### 8.3 Which submits belong to frame `n`

1. **Submits made by `Tp`**: exact. Frame = 1 + number of `E` events `Tp` has issued before the submit. This covers all
   ExecuteCommandLists of the swapchain's D3D12 queue (FIFO guarantee, §2.1).
2. **Submits made by another `vkd3d_queue` thread** (other DIRECT queues sharing `Qp`, COMPUTE and COPY queues): take the largest
   frame among its producers, where producers are found from
   - timeline waits in `pWaitSemaphoreInfos` on some `S_sub(Q')` with value `v`: the submit that signalled `v` on `Q'`;
   - a `vkWaitSemaphores` on some `S_sub(Q')` issued by the same thread since its previous submit (CPU-resolved wait).
   Ignore the binary serializing semaphore and vkd3d's own transition timeline; they only chain a queue to itself.
3. **Submits with no producer edge** ("unanchored": async work with no fence dependency, or a dependency on the same `VkQueue`
   that vkd3d-proton resolved by order alone): attribute to the frame counter read under the queue lock, and count them. These
   are the only submits whose frame can be wrong, by at most one, because vkd3d-proton allows frame `n+1` work on another thread
   to reach Vulkan before `Tp` gets to `E(n)`.
4. **Submits not made by a `vkd3d_queue` thread** (memory-transfer flush on a game thread or its own thread: `vkCmdFillBuffer`,
   `vkCmdCopyBufferToImage2` only) and the swapchain housekeeping submits: frame-less. They belong to both devices.

What this definition deliberately does not give: a command buffer is *recorded* before its frame is known (recording happens on
game threads at any time; the same closed list may legally be executed again), so the device choice exists only at submit time
and both variants must already be recorded.

## 9. vkd3d-proton behaviours that break "alternate the device per present"

1. **No frame-begin event.** Acquire happens after the frame's rendering (§4.2 step 2). Ownership has to be switched at `E(n-1)`.
2. **`vkQueuePresentKHR` count differs from frame count** (retries, skipped presents, frame generation). Count `E(n)`.
3. **Other threads run ahead of the present.** With latency 3 and one thread per D3D12 queue, a compute- or copy-queue submit of
   frame `n+1` can precede `E(n)`. A global "current device" flag flipped at present mis-assigns it (§8.3 rules 2-3).
4. **One graphics `VkQueue` for all DIRECT queues on RADV**, with staggering and CPU waits between groups when several are active.
   Submits of two D3D12 queues interleave on `Qp`; only `Tp`'s are ordered against the present.
5. **Every batch must signal on both devices.** `S_sub` values are consecutive and are what fences, allocator release, the blit
   ring and the pacing thread wait on. A device that receives nothing for a frame must still receive an equivalent signal-only
   batch, in the same order, including the binary serializing semaphore and the transition timeline. Timeline values cannot be
   signalled out of order, so a device's twin submits cannot be re-ordered relative to each other on one queue.
6. **Completion is trusted immediately.** When `vkWaitSemaphores` on `S_sub` returns, vkd3d-proton resets command pools, lets the
   game read back and reuse memory (§3.1). The wait must not return until the owning device has finished *and* anything the CPU
   will read is in the memory the application maps.
7. **`vkGetSemaphoreCounterValue` is used to delete waits** (`command.c:24858-24883`). If it reports the faster device, the wait
   is omitted from the twin submit on the slower one as well and ordering there is lost.
8. **Readback lives on the frame's owner.** Query results and readback copies of a B-rendered frame are written on B, while WDB
   maps A's memory for readback class (`wdb: docs/DESIGN.md` invariant 18). Correct for mirror, wrong for AFR.
9. **One-shot and persistent state inside frame submits**: initial transitions and query-heap init (once per resource), layout
   changes (without unified layouts), uploads and streaming copies inside ordinary command lists, memory clears on the internal
   queue. None of these are frame-local although they arrive inside a frame.
10. **History**: last frame's outputs are inputs of this frame (§7), and part of that traffic is invisible (§6).
11. **The present thread is also the render-submit thread.** `Tp` issues the blit submit and `vkQueuePresentKHR` synchronously and
    then continues with frame `n+1`'s submits. If the layer blocks `Tp` until B has finished frame `n`, or gates the blit on `Qp`
    behind a wait for B, A cannot start frame `n+1` until B has finished frame `n`. RADV chains submissions per (context, ring):
    an empty submit with waits folds them into the queue's syncobj and the next real submission waits on it
    (`mesa: radv_amdgpu_cs.c:1198-1243`, `1820-1837`), and all queues of one priority share one context
    (`mesa: src/amd/vulkan/radv_queue.c:1964-1970`) [V]. [I] The result is two cards running in phase and finishing frames in
    pairs: throughput may still double, frame pacing does not. Staggered pacing needs the handover (copy into the swapchain
    image and the present) to run outside `Qp`'s order, without touching the user backbuffer on A so it cannot conflict with
    frame `n+1`'s rendering.
12. **The blit command buffer is reused per swapchain image** after a CPU wait on the previous blit's timeline value
    (`swapchain.c:2665-2669`). If the layer ever defers the A-side blit submit, that wait must reflect the deferred submit, or
    vkd3d-proton resets a command buffer that is still pending.
13. **Backbuffer contents persist per index.** Index = present count mod `BufferCount` (§4.1). With an even `BufferCount` and
    strict alternation each buffer is always rendered by the same card; with an odd count it alternates. Only matters if the game
    loads a backbuffer instead of overwriting it.
14. **Pacing collapses at latency 1** (§4.3).

## 10. Facts to pull from a Stage 0 / Stage 1 log before fixing the design

| Question | Where it shows |
|---|---|
| vkd3d-proton version, and whether `KHR_unified_image_layouts` is enabled | enabled-extension list at `vkCreateDevice`; Proton log header |
| `Enabling frame latency handles.`, `Creating swapchain (W x H), BufferCount = n`, `Ensure maximum latency of n frames`, `Got n swapchain images`, `Enabling staggered submissions` | Proton log (`PROTON_LOG=1`), INFO lines of `swapchain.c:1574`, `3909`, `1613`, `2308`, `command.c:25709` |
| Number of distinct submitting threads per `VkQueue`; share of submits by non-`Tp` threads; share that is unanchored (§8.3 rule 3) | recon `SUBMIT`/`BATCH` lines with thread id and wait lists |
| Frames in flight: presents issued minus `S_complete` counter at each present (needs >= 2 at p50 for two cards to overlap) | recon `PRESENT ... outstanding` |
| Present blit shape (blit or draw), backbuffer format and extent equal to swapchain's | recon command trace on `Tp` |
| Whether any `vkSignalSemaphore` or `vkQueueSubmit` (v1) ever appears | recon stats (expected: none) |
| GPU time spent in submits on compute-family queues | timestamps or `gpu_metrics`, to decide whether running them on both cards is affordable |

## Design consequences

**Do**

1. Delimit frames by the empty `vkQueueSubmit2` on `Qp` that signals `S_complete` (one per DXGI `Present`); treat
   `vkQueuePresentKHR` as an action inside the frame, not as the counter.
2. Fix frame `n`'s owner at `E(n-1)`, and attribute submits per §8.3: exact for `Tp`, by `S_sub` wait edges for other
   `vkd3d_queue` threads, and treat unanchored and non-`vkd3d_queue`-thread submits as belonging to both devices. Log a counter
   for unanchored submits.
3. Identify the handover image from the present-blit command buffer at record time (destination is a swapchain image); do not
   guess it from size or format.
4. Give every app batch a twin on the non-owner device that carries all of its semaphore signals and waits in the same order
   (signal-only or reduced-content), including the serializing binary semaphore and the transition timeline.
5. Always execute on both devices: the transition batch (batch 0 of an ExecuteCommandLists submit), memory-transfer submits, and
   the upload and barrier content of frame command buffers (the planned "xfer" variant).
6. Make `vkWaitSemaphores` on a queue-signalled timeline return only when both devices have reached the value and any readback or
   handover data of that submit is in application-visible memory; make `vkGetSemaphoreCounterValue` return the minimum over devices.
7. Copy readback-class buffer ranges and query results written by a B-owned submit back to A's mapping before reporting that
   submit complete.
8. Keep `VK_KHR_unified_image_layouts` exposed (settle the `# ?` in `mirror_allow.txt`): it removes per-image layout divergence
   on the device that skips a frame. Without it, the non-owner must replay every image barrier.
9. Use the per-image barrier stream (D3D12 state transitions) plus attachments and copies as the detector for images written in
   frame `n` and used in frame `n+1`; treat images that stay in a storage-writable state and all buffers as unknown.
10. Let the `vkd3d-swapchain-sync` wait on `S_complete = n` return when frame `n`'s blit has finished on A; add a knob to return
    one frame early if the log shows `Enabling frame latency handles.` with latency 1.
11. Put vkd3d-proton's own knobs in the kit and test both ways: `VKD3D_SWAPCHAIN_LATENCY_FRAMES` (2 or 3),
    `VKD3D_CONFIG=single_queue,no_staggered_submit` (one `VkQueue`, one timeline, simplest attribution; costs async-compute overlap).
12. Add a `wdb_smoke` scenario shaped like §4.2 and §3: several submitting threads on two queues, consecutive `S_sub` signals,
    serializing binary semaphore, acquire at the end, blit from a plain image, empty `S_complete` submit, a separate thread
    waiting on it with `UINT64_MAX`, and a thread that waits before signal. lavapipe has two queues in one family, enough for this.
13. Require in the run book: frame generation off, ray tracing off (already hidden), an upscaler setting recorded per run.

**Don't**

1. Don't use `vkAcquireNextImageKHR` as a frame boundary or as the ownership switch; it happens after the frame is rendered.
2. Don't flip a global "current device" at `vkQueuePresentKHR` and apply it to whatever submit comes next on any thread.
3. Don't drop a submit on the non-owner device, and don't reorder a device's twin submits on one queue: `S_sub` values are
   consecutive and timeline values cannot go backwards.
4. Don't report a wait complete on A's state alone; vkd3d-proton resets command pools and the game reuses memory on that signal.
5. Don't block the `vkd3d_queue` thread (`Tp`) waiting for the other card, and don't assume a B-dependent wait placed on `Qp` is
   free: both hold back A's next frame and lock the two cards in phase.
6. Don't rely on descriptor writes or binds to learn what a draw or dispatch reads; the heap is bindless and root buffers are raw
   addresses.
7. Don't expect a Vulkan call for `ID3D12Fence::Signal` or for a same-queue `Wait`; neither produces one on current vkd3d-proton.
8. Don't assume the owner's Proton matches master: confirm virtual fences, staggered submit and unified layouts from the log
   before depending on them.
