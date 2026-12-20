# AFR pacing, latency and prior art (WDB Stage 2 research)

Angle: frame pacing, render-ahead depth and latency, in-order presentation, hang handling, measurement, and prior
multi-GPU attempts. Written for the Stage 2 (`afr`) designer of WDB.

Evidence key used throughout:

- **[V]** verified by me in a primary source (file:line or URL given).
- **[S]** secondary source only (press article or search excerpt of a primary source I could not open).
- **[I]** my inference or derivation. Treat as a hypothesis to test.

Source snapshots read on 2026-11-17:

| Short name | Snapshot |
|---|---|
| vkd3d-proton | `HansKristian-Work/vkd3d-proton` master `bfdb811c6d7c` (`libs/vkd3d/swapchain.c`, `command.c`, `device.c`) |
| Mesa | `main` at `01638af585b5`, read through the GitHub mirror `chaotic-cx/mesa-mirror` (freedesktop GitLab blocks automated fetches) |
| Linux | `torvalds/linux` master `666539eecdf4` |
| Vulkan spec | `KhronosGroup/Vulkan-Docs` `f7de774cace1`, `chapters/VK_KHR_surface/wsi.adoc` |
| WDB | `/Users/user/Desktop/ClaudeCode/wdb` working tree (read-only) |

---

## 1. The findings that change the design

1. **The real present must be decoupled from the application's `vkQueuePresentKHR` call.** vkd3d-proton issues the
   acquire, the backbuffer blit and the present from its single queue-submission thread, in line with every other
   submit [V]. If the layer blocks in that call until device B finishes frame N, frame N+1 cannot reach device A and the
   two cards run in series.
2. **Nothing that depends on B may be submitted to A's graphics queue before B's fence has signalled on the CPU side.**
   The kernel scheduler holds an entity's whole queue behind the head job's unsignalled dependency [V], RADV has one
   graphics queue and one context per priority [V], and Mesa's present path itself submits on that queue [V]. A
   sync_fd wait placed in A's queue is therefore head-of-line blocking for frame N+1. The "host relay" is not only a
   fallback: a CPU-side wait on B's fence is the normal gate for the handover.
3. **vkd3d-proton's default frame latency (3) is exactly what two-GPU AFR needs; 2 is not enough, and a waitable
   swapchain at latency 1 serialises everything.** Both vendors state the "1+N frames" rule [V]. With `present_wait`
   hidden (WDB hides it), vkd3d-proton's throttle is a `vkWaitSemaphores` on a timeline signalled by an empty submit
   after each present [V], so the layer's completion semantics are the application's back-pressure.
4. **vkd3d-proton signals one monotonic timeline per queue on every submit** [V]. A timeline cannot report value k
   before k-1, so the application can never observe frame N+1 work as complete before frame N on the other card.
   Any CPU wait by the game on current-frame work stalls both cards. This is the classic SLI scaling killer and it
   is measurable today on one card.
5. **Present-side metering alone moves the stutter into animation time.** The fix has to feed back into when the
   application starts frames. The layer can do that with a delay-only rule (never signalling early), which is always
   legal.
6. **A frame-time overlay above WDB in the layer chain repeats the FRAPS mistake.** It sees the application's present
   calls, not the paced real presents. WDB must export release-time statistics itself.
7. **Every documented transparent AFR implementation depended on per-game profiles; every explicit one died of
   inter-frame dependencies plus engineering cost.** Scaling of +65-93% was achieved only where the engine was built
   AFR-clean. The maintainers of DXVK closed multi-GPU requests on exactly this ground [V].

---

## 2. Why alternating GPUs produces uneven frame intervals

### 2.1 What the sources say

- AMD (Scott Wasson, 2016): with AFR "the two GPUs can go out of sync", frames "can arrive at the display at almost
  the exact same time", example pattern 30 ms, 2 ms, 30 ms, 2 ms; pacing gives 16 ms throughout and "won't improve your
  FPS average" [V: https://www.kitguru.net/components/graphic-cards/luke-hill/exclusive-multi-gpu-dx12-frame-pacing-interview-with-amds-scott-wasson/].
- Microsoft's D3D12 linked-GPU sample states the target directly: "The ideal case being GPU1 starts rendering when
  GPU0 is 50% through it's rendering pass", and "Frame pacing is something that generally needs to be tuned for each
  application and is currently omitted from the samples" [V: https://learn.microsoft.com/en-us/samples/microsoft/directx-graphics-samples/d3d12-linked-gpu-sample-win32].
- PC Perspective's Frame Rating work (2013) showed why software timing missed it: FRAPS stamps at the present call
  ("this is where FRAPS gets its time stamps"), while the user sees `t_display`; "seeing smooth FRAPS numbers does not
  guarantee you will see smooth display". It defines stutter as "a variance level between t_game and t_display"
  [V: https://pcper.com/2013/03/frame-rating-dissected-full-details-on-capture-based-graphics-performance-testing/].
  Runts are "the thin bands of color in our captured video, that we have determined do not add to the animation";
  "observed FPS" removes runts and drops; frame variance compares each frame time "to the running average of the frame
  times of the previous 20 frames" [V: page 4 of the same article and
  https://pcper.com/2013/08/frame-rating-catalyst-13-8-brings-frame-pacing-to-amd/].
  Numeric runt thresholds (under 21 scan lines in Tom's Hardware's FCAT use; 20% of the mean of the previous 10 frames
  in PCPer's scripts) are [S].

### 2.2 Mechanism, in the terms a layer can act on [I]

Notation: `T` = GPU time of one frame on one card, `c` = CPU time the application and layer need per frame, `e_n` =
completion time of frame n, `X` = handover cost of a B-owned frame (copy to A).

When the pair is GPU-bound each card runs its frames back to back, so each card completes one frame every `T`. The
offset between the two cards' completion times is set by history and nothing restores it to `T/2`: the phase is
neutrally stable. With vkd3d-proton's throttle (section 4) frame n is submitted `c` after frame n-3 completes, which
gives

```
e_n = max(e_{n-3} + c, e_{n-2}) + T
```

Consequences of that recurrence:

- Successive completion gaps alternate `g, T-g, g, T-g ...` for any `g` in `[c, T-c]`. The short gap cannot fall below
  `c`, so the stutter is worst when the CPU is fast relative to the GPU, which is the regime where AFR pays.
- Throughput period is `max(T/2, c)`, so **expected AFR speed-up = min(2, T/c)** before handover cost. `c` includes
  the layer's own record-and-replay cost on the submission path. This is a go/no-go number that Stage 0 can produce on
  one card (section 10.4).
- B-owned frames always complete `X` later than an A-owned frame started at the same phase, so even perfectly
  staggered cards deliver `T/2 + X, T/2 - X` unless something equalises it.

---

## 3. How the vendors fixed it, and the limits of the fix

| Implementation | What is known | Evidence |
|---|---|---|
| NVIDIA SLI frame metering | Tracks the average interval between frames and delays the early flip; present since about the G80 generation; adds lag; hardware assisted | [S] (Tech Report 2011 via secondary excerpts; the original page is no longer served). PCPer calls it "SLI's hardware frame metering" [V: Frame Rating Dissected] |
| AMD Catalyst 13.8 beta (Aug 2013) | The driver "monitors the time it takes for each GPU to render a frame" and "inserts delays into the present calls when necessary to prevent very tightly timed frame renders"; "completely game engine independent"; on by default with a toggle; DX10/DX11 only at launch; no Eyefinity or tiled 4K | [V: https://pcper.com/2013/08/frame-rating-catalyst-13-8-brings-frame-pacing-to-amd/] |
| Same, limits | Single display up to 2560x1600; DX9 later | [S] |
| AMD DX12 pacing (2016) | Extended to DX12 titles that use AFR; "corrects the timing of displayed frames" | [V: KitGuru interview above] |
| AMD Radeon Settings | "Frame Pacing" is a per-profile switch next to "AMD CrossFire Mode" | [V: AMD CrossFire guide for Direct3D 11 applications, pp. 4, 7, https://gpuopen-librariesandsdks.github.io/doc/AMD-CrossFire-guide-for-Direct3D11-applications.pdf] |

Two lessons for WDB:

1. **The lever was the present call.** In D3D9/10/11 the driver owned the frame queue, so delaying a present also
   back-pressured the application. In WDB's stack the application's throttle is not the present call (section 4), so a
   delay there does not propagate by itself. [I]
2. **Metering the flip does not make animation smooth by itself.** PCPer's framing ("variance between t_game and
   t_display") and PresentMon's `MsAnimationError` ("The difference between the previous frame's CPU delta and display
   delta" [V: https://github.com/GameTechDev/PresentMon/blob/main/README-ConsoleApplication.md]) both describe the
   residual defect: if the game samples its clock at 2 ms / 30 ms spacing and the frames are shown at 16 / 16, motion
   judders. The pacer therefore has to even out frame starts, not only releases. [I]

---

## 4. Render-ahead depth, latency, and what the layer has to fake

### 4.1 What the vendors required

- NVIDIA: "By default, Direct3D allows buffering up to three frames' worth of work ... SLI configurations require this
  buffering of frames to achieve performance scaling in AFR mode." An application that stalls on an event query one
  frame later "prevents AFR scaling"; the rule is no stalling `GetData` on queries "issued less than N frames before
  (where N is the number of AFR Groups)". [V: NVIDIA, "SLI Best Practices", 2011-02-15, p. 6,
  https://developer.download.nvidia.com/whitepapers/2011/SLI_Best_Practices_2011_Feb.pdf]
- AMD: "SetMaximumFrameLatency can limit the number of queued frames and therefore the number of frames that can be
  processed in parallel ... it is recommended to set the number of frames that the system can queue to at least 1+N
  where N is the number of CrossFire GPUs." [V: AMD CrossFire guide, p. 9]
- Latency: NVIDIA: "input latency is the same on SLI AFR configurations as it is on single GPU configurations (each
  frame will take as long to be complete) ... if a typical frame takes 30 ms to render, in a 2-GPU AFR configuration
  with perfect scaling the latency between those frames is only 15 ms" [V: same, p. 6]. AMD/Firaxis, arguing for
  split-frame in Civilization: Beyond Earth: AFR costs "an extra frame of latency for each GPU past the first one" and
  has "worse response time than a single GPU capable of similar frame rates"
  [V: https://pcper.com/2014/10/civilization-beyond-earth-performance-maxwell-vs-hawaii-dx11-vs-mantle/].

Both statements are consistent [I]: AFR at 2x frame rate has the latency of the single card at 1x frame rate plus the
handover, because a frame still takes `T` to render. With the recurrence of section 2.2, a GPU-bound single card at
latency 3 shows about `3T` from frame start to completion; two-card AFR at latency 3 shows about `1.5T + X`. A single
card with an anti-lag style limiter shows about `c + T`. AFR cannot go below `c + T + X`.

### 4.2 What vkd3d-proton actually does at a present [V]

All line numbers are `libs/vkd3d/swapchain.c` at `bfdb811c6d7c` unless stated.

| Step | Thread | Evidence |
|---|---|---|
| `Present()` enqueues a callback on the D3D12 command queue ("Need to process this task in queue thread to deal with wait-before-signal") | game | 1213-1216; `command.c:26439-26446` |
| The queue worker runs submissions, signals and callbacks in order | queue worker | `command.c:26519`, cases at 26579, 26589, 26660 |
| In the callback: `vkAcquireNextImageKHR(..., UINT64_MAX, ...)` | queue worker | 2817 |
| Blit of the D3D12 backbuffer into the swapchain image: one `vkQueueSubmit2` that waits for the acquire semaphore and signals the binary release semaphore, an internal blit timeline and the queue's `submission_timeline` | queue worker | 2681-2722 |
| `vkQueuePresentKHR` waiting for the release semaphore | queue worker | 3022-3029, 3115 |
| An empty `vkQueueSubmit2` that signals `vk_complete_semaphore = present_count` | queue worker | 2366-2378, 3226 |
| A waiter thread releases the latency semaphores after either `vkWaitForPresent(2)KHR` or, without a present id, `vkWaitSemaphores` on `vk_complete_semaphore` | `vkd3d-swapchain-sync` | 3634-3662, 3686-3706 |
| The game thread blocks in `Present()` on the internal latency semaphore | game | 1227-1228, 1113-1117 |

Parameters:

- Internal latency is `DEFAULT_FRAME_LATENCY 3`, overridable with `VKD3D_SWAPCHAIN_LATENCY_FRAMES`; the semaphore
  starts at `latency - 1` (1586-1621). With 3, `Present(n)` returns when frame n-2 is complete, so two frames can be on
  GPUs while the third is recorded.
- A swapchain created with `DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT` starts the application-visible latency
  at 1 (1572-1583). The application then waits for frame n to complete before starting n+1 unless it raises
  `SetMaximumFrameLatency` (943-946).
- The present-wait path is used only for FIFO and FIFO_RELAXED and only when the driver exposes `present_wait`
  (3057-3063). WDB hides `VK_KHR_present_id`, `present_id2`, `present_wait`, `present_wait2`, `VK_AMD_anti_lag` and
  both `swapchain_maintenance1` extensions (`wdb/codegen/ext_policy.txt:30-36`), so vkd3d-proton logs "Implementation
  supports neither present_wait1 or present_wait2. Latency will increase." (1497-1498) and always throttles on
  `vk_complete_semaphore`.
- The comment at 3224 says the same semaphore tells the main thread "that it's safe to free user buffers"; it is
  drained before backbuffers are released (487, 506).
- Every submit on a D3D12 queue signals `++submission_timeline_count` on one per-queue timeline, and D3D12 fences are
  completed by waiting on that timeline (`command.c:24951-24956, 25085-25098, 25184-25205`).
- vkd3d-proton reports `GetNodeCount() == 1` and logs "Multi-adapter not supported" (`device.c:4009-4014, 4665`), so
  Darktide cannot engage a native D3D12 multi-GPU path. Only the layer can split work.

### 4.3 Consequences for acquire, present, fence and CPU-wait semantics

- **Acquire stays real and stays on A.** vkd3d-proton acquires immediately before the blit, so the layer never needs a
  virtual image index. What changes is how long an acquired image is held: from the application's present call until
  the layer's real present. The spec's forward-progress rule counts those as acquired: "vkAcquireNextImageKHR should
  not be called if the number of images that the application has currently acquired is greater than S-M"
  [V: wsi.adoc 7095-7118]. vkd3d-proton asks for `max(3, caps.minImageCount)` images (2227). With a deferred-present
  depth `D` the swapchain needs `S >= M + D`; otherwise the application's infinite-timeout acquire can block the queue
  worker and serialise the cards. [I]
- **Present returns before the frame is shown.** The spec allows this: "Calls to vkQueuePresentKHR may block, but must
  return in finite time", and "Exact presentation timing is controlled by the semantics of the presentation engine"
  [V: wsi.adoc 7465-7476]. The layer returns `VK_SUCCESS` for a queued frame and reports a later
  `VK_SUBOPTIMAL_KHR` / `VK_ERROR_OUT_OF_DATE_KHR` / `VK_ERROR_SURFACE_LOST_KHR` from the application's next present or
  acquire. vkd3d-proton recreates the swapchain and retries up to three times on those results (2997-3006, 3141-3151),
  so a one-call delay in reporting is tolerated. [I]
- **Completion is never signalled early; it may be signalled late.** Because of the single monotonic timeline, the
  application-visible completion of submission k is at the earliest the completion of every earlier submission on both
  cards. The layer must present that view anyway ("fences and host waits cover both", `wdb/docs/DESIGN.md:58`). Late
  signalling is always legal (a slower GPU would do the same), which makes it the safe pacing lever (section 9). [I]
- **One case would need a fake, and it should stay off by default.** If Darktide uses a waitable swapchain at
  latency 1, or waits on its own fence for the previous frame before submitting the next, AFR cannot overlap frames
  without the layer reporting a frame-latency token early. vkd3d-proton also uses that token as "safe to free user
  buffers", so an early token is only sound if every destroy and free on both cards is deferred until true idle. Decide
  this from logs, not in advance: vkd3d-proton prints "Enabling frame latency handles." (1574) when the flag is set. [I]
- **The kit must not lower `VKD3D_SWAPCHAIN_LATENCY_FRAMES`.** At 2, each card idles `c` per frame and scaling is capped
  at `2T/(T+c)` (derived from 1586-1621 and section 2.2). [I]

---

## 5. Presenting on A: what the Vulkan and driver layers allow

### 5.1 Head-of-line blocking on A's queue [V, composition is I]

- `drm_sched_entity_pop_job()` peeks the head job and returns NULL while that job has an unsignalled dependency
  (`drivers/gpu/drm/scheduler/sched_entity.c:534-550`). Jobs behind it in the same entity wait.
- RADV passes semaphore waits to the kernel as syncobj chunks (`radv_amdgpu_cs.c:1825-1828`), exposes one queue in the
  graphics family (`radv_physical_device.c:3066-3071`) and uses one kernel context per priority
  (`radv_queue.c:1970`).
- Mesa's `wsi_common_queue_present` performs its own submit on the present queue to "Wait on the semaphores from the
  client ... and signal the per-image semaphores/fences" (`wsi_common.c:2711-2715`), then hands the buffer to the
  window system without a CPU wait on hardware drivers (dma-buf sync file at 2903-2906, explicit-sync acquire point at
  2653-2665).

So a real present, or a handover copy, submitted to A while its semaphore still depends on B parks A's graphics queue
until B is done. On lavapipe it is worse: with `wsi->sw` the present calls `WaitForFences(..., ~0ull)`
(`wsi_common.c:2914-2917`), so a present issued before its dependency can signal blocks the calling thread outright.

### 5.2 Present modes and VRR

Spec definitions [V: https://docs.vulkan.org/refpages/latest/refpages/source/VkPresentModeKHR.html]: IMMEDIATE "does
not wait for a vertical blanking period ... may result in visible tearing"; MAILBOX keeps "an internal single-entry
queue" and "the new request replaces the existing entry"; FIFO appends and removes one request per vertical blank.

vkd3d-proton selects FIFO for `SyncInterval > 0`, otherwise IMMEDIATE, falling back to MAILBOX, then FIFO
(2200-2209). With `swapchain_maintenance1` hidden the mode is fixed per swapchain and a vsync toggle recreates it
(2342-2349).

| Mode on A | Effect of unpaced AFR [I] | What pacing must do [I] |
|---|---|---|
| IMMEDIATE | Bunched frames become runts: the earlier frame is on screen for a few scan lines | Enforce a minimum release gap |
| MAILBOX | The earlier of two bunched frames is replaced before it is shown: a dropped frame and wasted GPU work. At a 2 ms / 30 ms pattern the visible rate is the single-card rate | Enforce a minimum release gap; count releases closer than one refresh |
| FIFO, fixed refresh | Display intervals are quantised by the vertical blank, so the display looks even while game-time deltas are not (animation error). Back-pressure reaches the layer's present thread, not the application | Even out frame starts; propagate back-pressure through the depth bound; report "vsync-limited" when `1/refresh > I` |
| Any mode with VRR | The display follows the release times directly, so uneven gaps are shown as they are | Same as IMMEDIATE |

The layer cannot detect VRR through Vulkan, so the pacer must not depend on the mode: it always runs, and the mode
only changes which counters matter. [I]

### 5.3 The standard Vulkan model for this topology

`VK_KHR_device_group` defines `VK_DEVICE_GROUP_PRESENT_MODE_REMOTE_BIT_KHR`: "any physical device with a presentation
engine can present swapchain images from any physical device in its presentMask" [V: wsi.adoc 4703-4714]. That is
present-on-A with a driver-internal copy. Mesa reports every physical device as its own group
(`physicalDeviceCount = 1`, `src/vulkan/runtime/vk_instance.c:537-554`), so there is no driver path on RADV and the
layer must do the copy. Mesa does ship a cross-GPU handover every frame for PRIME offload: when the render and display
devices differ, the swapchain image is blitted to a linear dma-buf (`wsi_common_drm.c:880-916`). That is an existence
proof and a template for the B-to-A buffer format. [V for the code, I for the applicability]

Handover cost as a pacing term: NVIDIA measured 87.3 MB in 14.6 ms across PCIe 3.0 x8 and quotes about 80% of
7.875 GB/s as usable [V: https://developer.nvidia.com/explicit-multi-gpu-programming-directx-12-part-2]. Scaled
linearly [I]: a 2560x1440 RGBA8 image (14.7 MB) costs about 2.5 ms at 3.0 x8 and about 0.6 ms at 5.0 x8; 3840x2160
RGBA16F (66 MB) costs about 11 ms and about 2.8 ms. `X` therefore ranges from well under a millisecond to more than a
whole 120 Hz frame interval (8.3 ms), depending on format, resolution and link. It must be measured per frame, not
assumed.

---

## 6. In-order presentation when frames finish out of order

- "presentation requests sent to a particular queue are always performed in order" and "The processing of the
  presentation happens in issue order with other queue operations" [V: wsi.adoc 7465-7474]. If one layer thread issues
  every real present on one A queue in frame order, the order on screen is the frame order. No reorder buffer is needed
  in the driver.
- A light A-owned frame n+1 can be ready before B-owned frame n (B carries `X`). The layer holds n+1. [I]
- **Dropping a late frame does not help.** Frame n+2 runs on the same card as the late frame n, and frame n+1 usually
  consumes state that n produced, so the chain stalls within one frame whatever is shown. Showing n+1 without n would
  also require discarding n when it arrives. Strict order with no drop is simpler and loses nothing. [I]
- The application never sees out-of-order completion, because of the monotonic queue timeline (section 4.2). [V + I]

---

## 7. GPU hang or loss mid-frame

Facts:

- amdgpu's job timeout is 2000 ms for all queues by default ("By default(with no lockup_timeout settings), the timeout
  for all queues is 2000", `drivers/gpu/drm/amd/amdgpu/amdgpu_drv.c:361-371`) [V]. WDB's `WDB_B_LAG_MS` default is
  3000 and `WDB_WAIT_LIMIT_MS` 20000 (`wdb/src/common/config.cpp:68-69`) [V], so the kernel's verdict normally arrives
  first.
- After a reset RADV fails the next submit of an affected context with `VK_ERROR_DEVICE_LOST`, distinguishing
  innocent (`-ECANCELED`), soft-recovery guilty (`-ENODATA`) and hard-recovery guilty (`-ETIME`)
  (`radv_amdgpu_cs.c:1885-1896`) [V].
- vkd3d-proton treats `VK_ERROR_DEVICE_LOST` from any queue call as device removal and then "completes every fence to
  UINT64_MAX" (`command.c:508-535`; fault reporting at `swapchain.c:2724, 2994, 3125`) [V]. In practice the game
  exits. A B-side loss must therefore never reach the application as `DEVICE_LOST` under the `degrade` policy (D1).

What is specific to AFR [I]:

- When B is lost or stalls, frame n is on B only, its swapchain image is acquired and unpresented on A, and frame n+1
  on A may be waiting for state that n was to produce.
- **Recovery that is sound: replay frame n on A, then continue on A alone.** This needs the recorded command streams
  of every B-owned frame to be retained until that frame's handover completes. The inputs are still valid because the
  layer has not reported frame n complete, so a well-behaved D3D12 application has not recycled that frame's upload
  memory or allocators. Cost: one hitch of roughly `2T`.
- **Recovery that is not sound: skip frame n and carry on.** A lacks whatever n wrote (temporal history, exposure,
  GPU-simulated state). The result is at best a visible glitch and at worst persistent corruption.
- **Fallback when replay is not possible:** fill the acquired image with a copy of the last released frame, present
  it, then return `VK_ERROR_DEVICE_LOST` (policy `lost`). The application's own blit must not be run for that frame:
  A's copy of the D3D12 backbuffer holds an older frame and would show time running backwards.
- A lost A is terminal: the swapchain is on A. Release every pacer gate and report `DEVICE_LOST`.
- The present thread must never wait unbounded on B. Slice the wait (invariant 8 already uses 50 ms slices), stop
  metering once a frame is more than `2I` late, and hand over to the D1 policy at `WDB_B_LAG_MS`.
- When the pair degrades to A alone the pacer must switch off in the same step, or it will hold single-card frames
  against a two-card interval.

---

## 8. Prior art: what worked, what scaling, what killed it

| Attempt | Kind | What worked | Scaling | What limited or killed it | Evidence |
|---|---|---|---|---|---|
| NVIDIA SLI (D3D9-11) | Transparent, in driver, per-game profile | AFR with replicated resources; driver heuristics to skip inter-GPU copies | "typically ... no SLI performance scaling" when forced without a profile; near 2x only when the application is AFR-clean | Three pitfalls: "CPU boundedness, CPU-GPU synchronization and inter-frame dependencies"; uncleared render targets force copies and "GPU2 will stall waiting for GPU1" | [V: SLI Best Practices pp. 4-7] |
| NVIDIA, end of profiles | - | - | - | No new SLI profiles after 2021-01-01; RTX 3090 and later only with native in-game support; implicit SLI disabled on Ampere | [S: vendor notice quoted by press] |
| AMD CrossFire (D3D11) | Transparent, in driver, modes "AFR friendly" / "AFR compatible" | Driver tracks stale resources and copies peer to peer | "Excessive P2P copy of resources reduces performance and can lead to negative scaling" | "A P2P copy may involve the CPU on some chipsets, and will always stall all GPUs, therefore serializing the whole process" | [V: AMD CrossFire guide pp. 8-10] |
| DXVK | Requests for a translation layer to use Vulkan multi-GPU | - | - | Closed by the owner: "D3D11 isn't designed to support multiple GPUs ... If that was the case, SLI and Crossfire would work flawlessly in all games without requiring special driver support"; a collaborator: "most SLI stuff is a hack in the driver that needs to be done on a game by game basis" | [V: https://github.com/doitsujin/dxvk/issues/199, /617, /639] |
| vkd3d-proton | D3D12 on Vulkan | - | - | Reports one node; multi-adapter unimplemented. I found no maintainer discussion of AFR in the tracker | [V: `device.c:4009-4014, 4665`; issue search] |
| Ashes of the Singularity (DX12, 2015) | Explicit, unlinked multi-adapter AFR, mixed vendors | Engine built AFR-clean; secondary card's frames copied to the primary | Fury X + 980 Ti about +75% over one Fury X at 1440p; +64% with the 980 Ti as primary; later beta +31% to +65% | One title; card order mattered | [S: AnandTech figures via search excerpt; the site no longer serves the article] |
| Civilization: Beyond Earth (Mantle, 2014) | Explicit split-frame | Lower latency and smoother frame times than DX11 AFR | "If you don't see 70-100% GPU scaling, that is working as intended" | Chosen because AFR adds "an extra frame of latency for each GPU past the first"; API-specific | [V: PCPer 2014 article above] |
| Microsoft D3D12 linked-GPU sample | Explicit AFR with an affinity layer | Duplicate resources, run the same work, copy inter-frame dependencies ("a temporal AA dependency from frame N-1 needed for frame N") | "theoretical maximum" 2x | Inter-frame dependencies "add some overhead"; pacing left to the application | [V: Microsoft sample page] |
| NVIDIA "Explicit Multi-GPU Programming with DirectX 12" | Explicit AFR and "frame pipelining" | Pipelining avoids back-and-forth dependencies: "temporal techniques can be used without penalties" | 22 fps to 37 fps on 2x GTX 980 Ti at 4K (about +70%) | "Data transfer bandwidth between GPUs is very limited"; 87.3 MB took 14.6 ms; temporal techniques "create data dependencies between consecutive frames" | [V: https://developer.nvidia.com/explicit-multi-gpu-programming-directx-12 and part 2] |
| Strange Brigade (Vulkan and DX12) | Native multi-GPU, device groups on Vulkan | Engine designed for it | About 1.9x claimed by AMD on Vulkan; +90-93% in DX12 reviews | Required matched cards; one of very few Vulkan titles | [S] |
| Quake II RTX | `VK_KHR_device_group`, cvar `sli` | Splits the render width into per-device slices (`gpu_slice_width`): split-frame, not AFR | Not measured here | Needs a driver that exposes a multi-device group; Mesa does not | [V: https://github.com/NVIDIA/Q2RTX/blob/master/src/refresh/vkpt/main.c lines 301, 1002-1028] |
| Mesa PRIME offload | Render on one GPU, present on another, every frame | Linear dma-buf blit in WSI | Not a scaling technique | - | [V: `wsi_common_drm.c:880-916`] |

Reading across the table [I]:

- The handover of a finished frame to the display GPU is solved and cheap relative to the rest. It was never what
  killed AFR.
- The killers, in order: inter-frame GPU state (temporal AA and upscaler history, GPU-simulated state, cached shadow
  and lighting data), CPU-GPU sync points, CPU-bound titles, and the per-title engineering needed to manage the first
  two. A transparent layer has no profile and no application hints, so it inherits "compatible AFR" behaviour: correct
  but with copies proportional to the game's persistent state.
- Every transparent implementation shipped a "skip all synchronisation" switch (NVIDIA and AMD both honour the
  executable name `AFR-FriendlyD3D.exe` [V: SLI Best Practices p. 5; AMD guide p. 5]) to measure the scaling ceiling
  with artefacts allowed. That is a cheap and decisive experiment for WDB too.

---

## 9. Recommended pacing algorithm for present-on-A

All of this section is [I], built on the verified constraints above.

### 9.1 Structure

- **Frame**: the submissions between two application `vkQueuePresentKHR` calls on the present queue. Owner alternates.
- **Tail**: everything that touches A's swapchain image for a frame (handover copy for B-owned frames, the blit, the
  HUD pass, the real present). The tail of every frame is queued to a **layer present thread**; the application's call
  returns at once.
- **Ready**: the frame's final image is complete on A. The present thread learns this from a CPU-side wait (poll on a
  sync_fd or a fence), which also yields the timestamps the pacer needs.
- **Release**: the real `vkQueuePresentKHR` on A, issued only by the present thread, in frame order.

For a B-owned frame the present thread waits for B's fence on the CPU, then submits the A-side tail, then waits for
that, then paces, then presents. Nothing with a B dependency enters A's queue early (section 5.1).

### 9.2 Estimating the target interval

Per device `d`, per frame n owned by `d`:

```
service(n) = ready(n) - max(kick(n), ready(n-2))      # time the owner card spent, handover included for B
S_d        = EMA(service) with weight 1/8, outliers above 3x S_d clamped
I          = max(S_A, S_B) / 2                        # strict alternation is limited by the slower card
c_app      = EMA of the interval between application present calls
gpu_bound  = c_app < 1.1 * I  and  depth >= 1
```

`kick(n)` is when the layer forwarded the frame's first submit to its owner. Use `max(S_A, S_B)`, not a mean: frames
alternate strictly, so the pair's period is set by the slower side, and B is systematically slower by `X`.

### 9.3 Release rule (present thread)

```
target(n)  = release(n-1) + alpha * I                 # alpha = 0.90
release(n) = max(ready(n), min(target(n), ready(n) + hold_max))
hold_max   = I
```

Exceptions, each releasing at `ready(n)`:

- not `gpu_bound` (the CPU already spaces the frames);
- frame n+1 is also ready (holding would grow the queue);
- frame n was more than `2I` late, or the estimator has fewer than 8 samples (start-up, swapchain recreation, a scene
  cut);
- the pair has degraded to one card.

`alpha < 1` means the pacer never throttles throughput when its estimate is slightly high; the residual pattern is at
worst 45/55, against 6/94 for the vendors' 2 ms / 30 ms example.

### 9.4 Feeding back into frame starts (delay-only gate)

Without feedback the cards stay bunched and every second frame is held about `I` forever, with the animation error of
section 3. Add one rule:

> The application-visible completion of any sync point submitted after present n on the present queue is not reported
> before `release(n)`.

With vkd3d-proton this delays the frame-latency token (`vk_complete_semaphore`) and any D3D12 fence signalled after
`Present`. The game's next frame start then follows the paced release times, its submissions reach the cards evenly,
the cards' phases converge to half a period apart, and the holds in 9.3 shrink towards zero. The rule only ever delays,
so it cannot break lifetime assumptions. Every gate must also open on device loss, on swapchain destruction and on
`vkDeviceWaitIdle`, and gate waits must be sliced like every other layer wait.

Ship 9.3 first and 9.4 behind a knob; decide on 9.4 from the animation-error statistic (section 10), which shows
directly whether frame starts stay bunched.

### 9.5 Bounding queue depth

- `depth` = frames the application has presented that the layer has not released.
- Hard bound `D = 2` (one per card). When the application presents frame n while n-2 is unreleased, block that call
  until `release(n-2)`. vkd3d-proton's own latency of 3 normally keeps the application inside this bound, so the block
  is a safety net for other latency settings and for native Vulkan applications.
- At swapchain creation raise `minImageCount` to at least `caps.minImageCount + D` (clamped to `maxImageCount`), and
  lower `D` if the surface cannot provide the images. Log the result.
- Before the application destroys or replaces a swapchain, and on a deferred `OUT_OF_DATE`, flush: stop metering,
  release or discard every queued tail, then proceed.

### 9.6 Interaction with the HUD

The HUD draws "at the real present of device A" with one extra submit (`wdb/docs/HUD.md`, "The present path"). In
`afr` that hook belongs on the present thread, at release, not in the application's call. Its invariant H4
(non-blocking present path) then applies to the present thread.

---

## 10. Measuring success

### 10.1 Why the layer must export its own numbers

An overlay that hooks `vkQueuePresentKHR` above WDB in the layer chain timestamps the application's present calls.
Those are the frame boundaries, not the paced releases: it would report smooth pacing that is not on screen, or
stutter that is. That is the FRAPS-versus-capture discrepancy of 2013 [V for the history, I for the application].
A tool below WDB sees the real presents but only device A; B is created outside the loader chain
(`wdb/docs/DESIGN.md:53`).

### 10.2 Per-frame record (binary ring, optionally dumped to a file)

| Field | Meaning |
|---|---|
| `n`, `owner` | frame number, 0 = A, 1 = B |
| `t_boundary` | application's `vkQueuePresentKHR` call for this frame |
| `t_kick` | first submit of the frame forwarded to its owner |
| `t_gpu_done` | owner's last submit complete |
| `t_xfer_done` | handover copy complete on A (B-owned frames) |
| `t_ready` | final image complete on A |
| `t_release`, `t_release_ret` | real present call and return |
| `t_token` | when the post-present completion was reported to the application |
| `t_shown` | optional: from `VK_KHR_present_wait` or `VK_EXT_present_timing` used internally on A |
| `flags` | held, forced, late, replayed, repeated, depth-blocked |

`t_shown` is feasible because the layer can enable present-wait or present-timing on A for itself while hiding them
from the application; Mesa implements both in common WSI code (`wsi_common.c:2610-2636, 2675-2695`) [V]. Whether the
target window system supports them is not checked.

### 10.3 Aggregates, once per second (`AFR_STATS`, same style as `HUD_STATS`)

| Statistic | Definition | Reads as |
|---|---|---|
| `fps_release`, `fps_boundary` | from `t_release` and `t_boundary` | delivered and submitted rate |
| `ft_p50 / p95 / p99 / p999` | percentiles of `t_release(n) - t_release(n-1)`, overall and split by the owner of frame n | tail smoothness; a gap between `ft_*_a` and `ft_*_b` is the AFR signature |
| `alt` | `mean(|d_n - d_{n-1}|) / mean(d_n)` over release intervals | alternation index: 0 is even, 1.75 is the 2 ms / 30 ms pattern |
| `r1` | lag-1 autocorrelation of release intervals | strongly negative means odd/even alternation |
| `var20_p99` | p99 of `|d_n - mean(previous 20)|` | PCPer's frame-variance metric, for comparison with published charts |
| `anim_err_mean / p99` | `|(t_boundary(n) - t_boundary(n-1)) - (t_release(n) - t_release(n-1))|` | PresentMon's animation error; says whether 9.4 is needed |
| `hold_mean / p99`, `forced` | `t_release - t_ready`, and releases that skipped metering | latency the pacer adds |
| `depth_hist[0..3]`, `depth_blocks` | queue depth at each boundary; times the application was blocked | whether the application pipelines enough |
| `svc_a`, `svc_b` (EMA, p99) | section 9.2 | per-card frame cost |
| `xfer_ms`, `tail_ms` (p50, p99) | `t_xfer_done - t_gpu_done`, `t_ready - t_xfer_done` | handover cost `X` |
| `lat_p50 / p99` | `t_release - t_boundary`, split by owner | pipeline latency per card |
| `ooo` | frames ready before their predecessor | how often strict order costs time |
| `busy_a`, `busy_b` | sum of `service` per wall second per card; cross-check against fdinfo `drm-engine-gfx` and sysfs busy, which the HUD sampler already reads | both near 1 when GPU-bound means AFR is working; one near 0.5 means the pair is serialised |
| `c_app`, `I`, `gpu_bound` | section 9.2 | which regime the pacer thinks it is in |
| `runts`, `mailbox_overwrites` | releases closer than 1/4 of `I`; two releases inside one refresh (needs `t_shown` or the refresh rate) | FCAT-style counts |
| `late`, `replayed`, `repeated`, `degrade` | section 7 events | robustness |

The frame-owner strip already planned for the HUD (`hud::note_frame_owner`, `wdb/src/layer/hud/render.cpp:855`) should
colour each bar by owner and mark held frames.

### 10.4 Go/no-go numbers that need no second card

Measured in `recon` or `mirror` on one RX 9070 XT, GPU-bound scene:

1. **Pipelining depth**: histogram of (presents issued minus presents complete) at each present call. Sitting at 2
   means the game and vkd3d-proton let two frames overlap. Sitting at 1 means AFR cannot scale without the early-token
   fake of section 4.3.
2. **`T/c`**: `T` from the GPU-bound present interval at target settings, `c` from the present interval at the lowest
   resolution (CPU-bound) with the layer in the path. Predicted speed-up is `min(2, T/c)`.
3. **Sync points per frame**: count and blocked time of waits that complete only when the newest submission is done.
4. vkd3d-proton log lines: "Enabling frame latency handles." and "Ensure maximum latency of N frames".

### 10.5 Proposed acceptance thresholds for the two-card run [I, to be argued]

| Criterion | Threshold |
|---|---|
| Mean frame rate against pass-through on A, same scene | at least 1.5x |
| `ft_p99` against pass-through | improved by at least 1.3x |
| `alt` | at most 0.15 |
| `anim_err_p99` | at most 0.25 `I` |
| `hold_p99` | at most 0.5 `I` in steady state |
| `busy_a`, `busy_b` when `gpu_bound` | at least 0.85 each |
| `lat_p50` | at most pass-through latency plus `xfer_ms` p50 |
| `late`, `replayed`, `degrade` over a 30-minute session | 0 |

---

## 11. What lavapipe can and cannot show

- lavapipe's present waits for the image fence on the calling thread (`wsi_common.c:2914-2917`) [V], and A and B share
  the same CPU cores, so no timing result from the container says anything about scaling or stutter.
- The pacer should be a pure component (timestamps in, release decisions out) driven by synthetic traces in unit
  tests: bunched pairs, B slower by `X`, CPU-bound, a late frame, out-of-order readiness, a stalled B, estimator
  restart. This matches how `select_b_chaos` and the chaos decision are tested today. [I]
- Integration on lavapipe can still prove ordering, the depth bound, deferred result reporting, swapchain recreation
  with queued tails, and the absence of deadlock, using injected delays on B (`WDB_TEST_B_STALL` exists) to force
  out-of-order readiness. [I]

---

## Design consequences

Do:

1. Do return from the application's `vkQueuePresentKHR` immediately and issue the real present from one layer-owned
   present thread, in frame order, on one A queue.
2. Do gate every A-side operation that depends on B (handover copy, blit, real present) on a CPU-side wait for B's
   fence. Treat sync_fd inside A's queue as an optimisation to prove later, not as the baseline.
3. Do keep vkd3d-proton at its default latency of 3 frames, and make the kit refuse or warn on
   `VKD3D_SWAPCHAIN_LATENCY_FRAMES` below 3.
4. Do report completions to the application in strict queue order across both cards, and only ever late.
5. Do raise `minImageCount` by the deferred-present depth (2) at swapchain creation, and shrink the depth when the
   surface cannot supply the images.
6. Do run the pacer in every present mode: target interval `max(S_A, S_B) / 2`, release at
   `max(ready, min(previous release + 0.9 I, ready + I))`, with the listed bypasses.
7. Do add the delay-only completion gate (9.4) behind a knob, and decide on it from `anim_err`.
8. Do retain each B-owned frame's recorded command streams until its handover completes, so a lost or stalled B can be
   answered by replaying that frame on A.
9. Do export per-frame records and `AFR_STATS` from the layer, with release-time intervals split by owner, `alt`,
   `anim_err`, `hold`, depth, `svc_a/b`, `xfer_ms`, `busy_a/b`.
10. Do add the Stage 0 measurements of section 10.4 (pipelining depth, `T/c`, sync points, vkd3d-proton latency log
    lines) to the go/no-go gate before building Stage 2.
11. Do build a "skip all cross-card synchronisation" test switch early to measure the scaling ceiling, as both vendors
    did.
12. Do write the pacer as a pure, clock-injected component and test it on synthetic traces; use lavapipe only for
    ordering, bounds and deadlock.
13. Do move the HUD draw to the present thread at release time in `afr`.

Do not:

1. Do not block the vkd3d-proton queue thread on B: not in `vkQueuePresentKHR`, not in the blit submit, not in an
   acquire that waits for a deferred present.
2. Do not signal any fence, semaphore or frame-latency token early by default. Consider it only if logs show the game
   is serialised by a latency-1 waitable swapchain, and then only with every destroy deferred to true idle.
3. Do not drop or reorder a late frame. Hold its successor.
4. Do not let a B loss surface as `VK_ERROR_DEVICE_LOST` under the `degrade` policy, and do not continue on A by
   skipping the lost frame.
5. Do not run the application's blit for a frame whose owner was lost; A's copy of that backbuffer is older than the
   last frame shown.
6. Do not hold a ready frame longer than one target interval, and do not meter while CPU-bound, while the next frame
   is already ready, after a late frame, or after degrading to one card.
7. Do not judge AFR with a frame-time overlay that sits above WDB in the layer chain, and do not judge it by mean
   frame rate alone.
8. Do not draw timing conclusions from lavapipe.
9. Do not expect a driver-level remote present on RADV: Mesa exposes one device per group.

---

## Not verified in a primary source

- NVIDIA frame metering internals (average-interval tracking, G80 origin, added lag): Tech Report 2011, known to me
  only through secondary excerpts; the original URL returns 404.
- Catalyst 13.8 limits of 2560x1600 and the later DX9 / Eyefinity phases: press coverage only. AnandTech's "AMD Frame
  Pacing Explored" could not be opened (the site redirects to its forum).
- Ashes of the Singularity scaling figures (+75%, +64%, later +31% to +65%): AnandTech numbers via search excerpts.
- NVIDIA's end-of-SLI-profiles notice (2021-01-01, RTX 3090 native only): press quotations of the support article.
- Strange Brigade Vulkan and DX12 scaling (about 1.9x, +90-93%) and its use of device groups: press and vendor claims.
- Numeric runt thresholds (21 scan lines; 20% of the previous 10-frame mean): secondary.
- Whether Darktide uses a waitable swapchain, how many frames it lets overlap, and whether it waits on current-frame
  fences: unknown until Stage 0 logs exist.
- Wayland and X11 compositor behaviour when a committed buffer's fence is unsignalled (whether later commits queue
  behind it): not checked; the recommendation avoids depending on it.
- Mesa line numbers come from a GitHub mirror of `main`, not from freedesktop GitLab directly.
- The amdgpu 2000 ms timeout is from current mainline; the kernel on the target machine may differ (older kernels used
  a longer graphics timeout).
- An open-source multi-GPU Vulkan layer with an AFR mode ("mvgal") appeared in search results; its repository
  returned 404 and nothing about it is confirmed. I found no other open-source transparent AFR layer for Vulkan on
  Linux.
- PCIe link width and generation of the second slot on the target board, and therefore `X`: not known; the cost
  figures are scaled from NVIDIA's PCIe 3.0 x8 measurement.
